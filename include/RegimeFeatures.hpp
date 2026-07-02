#pragma once
//
// RegimeFeatures.hpp — O(1) incremental market-regime feature engine.
//
// Same contract and shape as IncrementalIndicators.hpp: each feature is a
// small value type that consumes one Bar at a time in strict O(1) and exposes
// valid()/value(); RegimeFeatureSet bundles the five the classifier consumes.
// Fed the SAME trailing window Strategy::evaluate walks (one pass over the
// broker's history view), so live and backtest produce identical features by
// construction — no state is carried across ticks.
//
// FEATURE ORIENTATION (important). All five features are normalized to [0,1]
// and oriented so that HIGHER ALWAYS MEANS "better environment for a long-only
// trend system". That orientation is what makes the classifier's equal-weight
// (0.2 each) default an interpretable, unbiased neutral: every feature pushes
// the regime probability the same direction, so a plain average is "are
// conditions, on balance, trend-friendly?". The raw (un-oriented) values are
// also exposed for diagnostics/reporting.
//
//   [0] TREND_STRENGTH  ADX(14)               -> adx/50 clamped     (raw: ADX)
//   [1] TREND_DIRECTION (EMA50/EMA200 - 1)    -> logistic(20*x)     (raw: ratio-1)
//   [2] VOL_CALM        vol20 / vol252        -> logistic(-3*(r-1)) (raw: ratio)
//                       (ratio>1 = vol expanding = BAD; oriented = "calm")
//   [3] MOMENTUM        frac of last 20 bars closing up               (already [0,1])
//   [4] BREADTH         universe avg(close/EMA20 - 1); self if single -> logistic(20*x)
//
// LOOK-AHEAD: every value at bar i is a function of bars [0..i] only. There is
// no peeking forward anywhere; the rolling windows look strictly backward.
//
// PARITY: indicator_verify.cpp recomputes each feature with a naive O(N) batch
// reference and checks bit/▏ε agreement at every valid index (same discipline
// as the indicator engine).
//

#include "IncrementalIndicators.hpp"
#include "Types.hpp"

#include <array>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <vector>

namespace regime {

// Logistic squashing function, shared by the oriented-normalization maps.
inline double logistic(double x) { return 1.0 / (1.0 + std::exp(-x)); }

// Normalization gains (fixed, deterministic — NOT fit to data, so they add no
// look-ahead and no free parameters to the walk-forward). Chosen so a typical
// "neutral" reading maps near 0.5 and a clearly trend-friendly reading near
// 0.7-0.9. The optimizer tunes the per-feature WEIGHTS, never these.
inline constexpr double kAdxScale       = 50.0; // ADX 25 (trending) -> 0.5
inline constexpr double kDirectionGain  = 20.0; // EMA50 5% over EMA200 -> ~0.73
inline constexpr double kVolGain        = 3.0;  // vol ratio 1.5 -> ~0.18 (not calm)
inline constexpr double kBreadthGain    = 20.0; // 5% avg over EMA20 -> ~0.73

inline constexpr int kFeatureCount = 5;
enum Feature { TREND_STRENGTH = 0, TREND_DIRECTION = 1, VOL_CALM = 2,
               MOMENTUM = 3, BREADTH = 4 };

inline const char* featureName(int i) {
    switch (i) {
        case TREND_STRENGTH:  return "trend_strength";
        case TREND_DIRECTION: return "trend_direction";
        case VOL_CALM:        return "vol_calm";
        case MOMENTUM:        return "momentum";
        case BREADTH:         return "breadth";
        default:              return "?";
    }
}

// ---------------------------------------------------------------------------
// Rolling standard deviation of a stream — ring buffer + running sum/sumsq,
// O(1) per update. Periodic exact resync bounds float drift (same trick as
// inc::SMA). Used for realized volatility over the short/long windows.
// ---------------------------------------------------------------------------
class RollingStd {
public:
    explicit RollingStd(int period)
        : m_period(period > 1 ? static_cast<std::size_t>(period) : 2),
          m_ring(m_period, 0.0) {}

    void update(double x) {
        const double old = m_ring[m_head];
        m_ring[m_head] = x;
        m_sum  += x - old;
        m_sumsq += x * x - old * old;
        m_head = m_head + 1 == m_period ? 0 : m_head + 1;
        if (m_count < m_period) ++m_count;
        if (++m_sinceResync >= kResyncInterval) {
            m_sinceResync = 0;
            double s = 0.0, ss = 0.0;
            for (std::size_t i = 0; i < m_count; ++i) { s += m_ring[i]; ss += m_ring[i] * m_ring[i]; }
            m_sum = s; m_sumsq = ss;
        }
    }

    bool valid() const { return m_count >= m_period; }
    // Sample standard deviation (n-1), matching the project's other variance
    // estimates (computeMetrics, volExposureScalar).
    double value() const {
        assert(valid());
        const double n    = static_cast<double>(m_period);
        const double mean = m_sum / n;
        double var = (m_sumsq - n * mean * mean) / (n - 1.0);
        if (var < 0.0) var = 0.0; // guard tiny negative from cancellation
        return std::sqrt(var);
    }

private:
    static constexpr int kResyncInterval = 4096;
    std::size_t         m_period;
    std::vector<double> m_ring;
    std::size_t         m_head{0};
    std::size_t         m_count{0};
    double              m_sum{0.0};
    double              m_sumsq{0.0};
    int                 m_sinceResync{0};
};

// ---------------------------------------------------------------------------
// Rolling count of a 0/1 stream over the last `period` observations — the
// momentum-consistency engine (fraction of recent bars that closed up).
// ---------------------------------------------------------------------------
class RollingUpFraction {
public:
    explicit RollingUpFraction(int period)
        : m_period(period > 0 ? static_cast<std::size_t>(period) : 1),
          m_ring(m_period, 0) {}

    void update(bool up) {
        m_sum -= m_ring[m_head];
        m_ring[m_head] = up ? 1 : 0;
        m_sum += m_ring[m_head];
        m_head = m_head + 1 == m_period ? 0 : m_head + 1;
        if (m_count < m_period) ++m_count;
    }

    bool   valid() const { return m_count >= m_period; }
    double value() const {
        assert(valid());
        return static_cast<double>(m_sum) / static_cast<double>(m_period);
    }

private:
    std::size_t      m_period;
    std::vector<int> m_ring;
    std::size_t      m_head{0};
    std::size_t      m_count{0};
    int              m_sum{0};
};

// ---------------------------------------------------------------------------
// RegimeFeatureSet — advance one Bar at a time; read the oriented [0,1]
// feature vector once valid(). Default windows match the spec (ADX 14,
// EMA 50/200, vol 20/252, momentum 20, breadth EMA 20).
// ---------------------------------------------------------------------------
class RegimeFeatureSet {
public:
    RegimeFeatureSet(int adxP = 14, int emaFastP = 50, int emaSlowP = 200,
                     int volShortP = 20, int volLongP = 252,
                     int momentumP = 20, int breadthEmaP = 20)
        : m_adx(adxP), m_emaFast(emaFastP), m_emaSlow(emaSlowP),
          m_emaBreadth(breadthEmaP),
          m_volShort(volShortP), m_volLong(volLongP), m_momentum(momentumP) {}

    void update(const Bar& b) {
        m_adx.update(b);
        m_emaFast.update(b.close);
        m_emaSlow.update(b.close);
        m_emaBreadth.update(b.close);
        m_momentum.update(b.close > b.open);
        if (m_hasPrevClose && m_prevClose > 0.0) {
            const double r = b.close / m_prevClose - 1.0;
            m_volShort.update(r);
            m_volLong.update(r);
        }
        m_prevClose    = b.close;
        m_hasPrevClose = true;
        m_lastClose    = b.close;
    }

    // External (universe-wide) breadth override. When unset, the breadth
    // feature falls back to this symbol's own (close/EMA20 - 1).
    void setExternalBreadth(double avgCloseOverEma20MinusOne) {
        m_externalBreadth    = avgCloseOverEma20MinusOne;
        m_hasExternalBreadth = true;
    }

    // Valid only when EVERY component is warm (binding constraint: vol252,
    // which needs 252 returns => 253 bars).
    bool valid() const {
        return m_adx.valid() && m_emaFast.valid() && m_emaSlow.valid() &&
               m_emaBreadth.valid() && m_volShort.valid() && m_volLong.valid() &&
               m_momentum.valid();
    }

    // ----- raw (un-oriented) diagnostics -----
    double rawAdx() const           { return m_adx.value(); }
    double rawDirection() const     { return m_emaFast.value() / m_emaSlow.value() - 1.0; }
    double rawVolRatio() const {
        const double lo = m_volLong.value();
        return lo > 0.0 ? m_volShort.value() / lo : 1.0;
    }
    double rawMomentum() const      { return m_momentum.value(); }
    double rawBreadth() const {
        if (m_hasExternalBreadth) return m_externalBreadth;
        const double e = m_emaBreadth.value();
        return e > 0.0 ? m_lastClose / e - 1.0 : 0.0;
    }

    // ----- oriented [0,1] features (higher = more trend-friendly) -----
    double fTrendStrength() const {
        double v = m_adx.value() / kAdxScale;
        return v < 0.0 ? 0.0 : (v > 1.0 ? 1.0 : v);
    }
    double fTrendDirection() const { return logistic(kDirectionGain * rawDirection()); }
    double fVolCalm() const         { return logistic(-kVolGain * (rawVolRatio() - 1.0)); }
    double fMomentum() const        { return m_momentum.value(); }
    double fBreadth() const         { return logistic(kBreadthGain * rawBreadth()); }

    std::array<double, kFeatureCount> features() const {
        assert(valid());
        return {fTrendStrength(), fTrendDirection(), fVolCalm(), fMomentum(),
                fBreadth()};
    }

private:
    inc::ADX          m_adx;
    inc::EMA          m_emaFast;    // EMA(50)
    inc::EMA          m_emaSlow;    // EMA(200)
    inc::EMA          m_emaBreadth; // EMA(20), self-breadth fallback
    RollingStd        m_volShort;   // vol(20)
    RollingStd        m_volLong;    // vol(252)
    RollingUpFraction m_momentum;   // up-bar fraction(20)

    double m_prevClose{0.0};
    bool   m_hasPrevClose{false};
    double m_lastClose{0.0};
    double m_externalBreadth{0.0};
    bool   m_hasExternalBreadth{false};
};

} // namespace regime
