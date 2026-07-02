#pragma once
//
// IncrementalIndicators.hpp — O(1) stateful indicator engine.
//
// The batch functions in Indicators.hpp recompute an entire W-bar window on
// every evaluation: O(W) per step, which is what the per-tick sweep profile
// is made of. Each class here consumes one observation at a time and updates
// in strict O(1), holding only the recurrence state (plus one ring buffer of
// size W for the SMA, allocated once at construction — the update path never
// allocates).
//
// PARITY CONTRACT (enforced by the indverify harness): for every index where
// the batch implementation is valid, the incremental value is IDENTICAL —
// same seeding convention, same operation order, so the floating-point
// results match bit-for-bit, not approximately:
//   * EMA  — SMA-seeded at index period-1, then ema += (x - ema) * k
//   * ATR  — Wilder; seed = mean(TR[1..p]) at index p (TR[0] excluded,
//            matching indicators::atr), then atr = (atr*(p-1) + tr) / p
//   * ADX  — Wilder running sums seeded over [1..p], DX from index p,
//            ADX seeded as mean(DX[p..2p-1]) at index 2p-1
//   * RSI  — Wilder gains/losses (no batch counterpart; verified against a
//            naive reference inside indverify)
//   * SMA  — rolling sum over a ring buffer; drift-bounded by periodic exact
//            resummation (every kResyncInterval updates), since a pure
//            add/subtract rolling sum accumulates rounding error over
//            millions of updates
//
// Design notes:
//   * Non-polymorphic value types: no vtables, no virtual dispatch; each
//     update() inlines to a handful of flops. CRTP was considered and
//     rejected — there is no shared algorithm to factor, so a base class
//     would be pure ceremony.
//   * All state is a few contiguous doubles per instance; an array of
//     instances (one per symbol) is cache-line friendly by construction.
//   * valid() mirrors the batch warm-up rules exactly; consuming a value
//     before valid() is a caller bug, guarded by assert in debug builds.
//   * C++17, consistent with the rest of the codebase (the project pins
//     CMAKE_CXX_STANDARD 17; nothing here benefits from 20/23).
//
// Integration status: standalone + verified. Wiring into Strategy::evaluate
// is a separate, baseline-gated change (the hot path it replaces is the one
// the 471,874.87 regression number protects).
//

#include "Types.hpp"

#include <cassert>
#include <cmath>
#include <cstddef>
#include <vector>

namespace inc {

// ---------------------------------------------------------------------------
// Simple Moving Average — ring buffer + rolling sum, O(1) amortized.
// ---------------------------------------------------------------------------
class SMA {
public:
    explicit SMA(int period)
        : m_period(period > 0 ? static_cast<std::size_t>(period) : 1),
          m_ring(m_period, 0.0) {}

    void update(double x) {
        m_sum -= m_ring[m_head];
        m_ring[m_head] = x;
        m_sum += x;
        m_head = m_head + 1 == m_period ? 0 : m_head + 1;
        if (m_count < m_period) ++m_count;

        // A rolling +=/-= sum drifts: each pair of operations leaves an
        // O(eps*|x|) residue that never cancels exactly. Re-summing the ring
        // every kResyncInterval updates bounds the error at ~1e-12 relative
        // for double inputs while keeping the amortized cost O(1).
        if (++m_sinceResync >= kResyncInterval) {
            m_sinceResync = 0;
            double exact = 0.0;
            for (std::size_t i = 0; i < m_count; ++i) exact += m_ring[i];
            m_sum = exact;
        }
    }

    bool   valid() const { return m_count >= m_period; }
    double value() const {
        assert(valid());
        return m_sum / static_cast<double>(m_period);
    }

private:
    static constexpr int kResyncInterval = 4096;

    std::size_t         m_period;
    std::vector<double> m_ring;   // sized once at construction; never resized
    std::size_t         m_head{0};
    std::size_t         m_count{0};
    double              m_sum{0.0};
    int                 m_sinceResync{0};
};

// ---------------------------------------------------------------------------
// Exponential Moving Average — SMA-seeded, matching indicators::ema exactly.
// ---------------------------------------------------------------------------
class EMA {
public:
    explicit EMA(int period)
        : m_period(period > 0 ? period : 1),
          m_k(2.0 / (m_period + 1)) {}

    void update(double x) {
        ++m_n;
        if (m_n < m_period) {           // accumulating the seed window
            m_seedSum += x;
            return;
        }
        if (m_n == m_period) {          // seed: SMA of the first `period` values,
            m_seedSum += x;             // summed in arrival order — identical
            m_value = m_seedSum / m_period; // op sequence to the batch loop
            return;
        }
        m_value = (x - m_value) * m_k + m_value;
    }

    bool   valid() const { return m_n >= m_period; }
    double value() const {
        assert(valid());
        return m_value;
    }

private:
    int    m_period;
    double m_k;
    long long m_n{0};
    double m_seedSum{0.0};
    double m_value{0.0};
};

// ---------------------------------------------------------------------------
// Wilder ATR — seed = mean(TR[1..p]); TR[0] (= high-low) is deliberately
// excluded from the seed, matching indicators::atr.
// ---------------------------------------------------------------------------
class WilderATR {
public:
    explicit WilderATR(int period) : m_period(period > 0 ? period : 1) {}

    void update(double high, double low, double close) {
        if (m_n == 0) {                 // first bar: no previous close, its TR
            m_prevClose = close;        // never enters the seed
            ++m_n;
            return;
        }
        const double hl = high - low;
        const double hc = std::fabs(high - m_prevClose);
        const double lc = std::fabs(low - m_prevClose);
        const double tr = hl > hc ? (hl > lc ? hl : lc) : (hc > lc ? hc : lc);
        m_prevClose = close;
        ++m_n;

        if (m_n <= m_period) {          // bars 1..p-1 accumulate the seed
            m_seedSum += tr;
            return;
        }
        if (m_n == m_period + 1) {      // bar p completes and seeds it
            m_seedSum += tr;
            m_atr = m_seedSum / m_period;
            return;
        }
        m_atr = (m_atr * (m_period - 1) + tr) / m_period;
    }

    void update(const Bar& b) { update(b.high, b.low, b.close); }

    bool   valid() const { return m_n >= m_period + 1; }
    double value() const {
        assert(valid());
        return m_atr;
    }

private:
    int       m_period;
    long long m_n{0};
    double    m_prevClose{0.0};
    double    m_seedSum{0.0};
    double    m_atr{0.0};
};

// ---------------------------------------------------------------------------
// Wilder RSI — smoothed average gain / average loss over closes.
// 100 when avgLoss is exactly zero (monotonic rise through the window).
// ---------------------------------------------------------------------------
class RSI {
public:
    explicit RSI(int period) : m_period(period > 0 ? period : 1) {}

    void update(double close) {
        if (m_n == 0) {
            m_prevClose = close;
            ++m_n;
            return;
        }
        const double delta = close - m_prevClose;
        const double gain  = delta > 0.0 ? delta : 0.0;
        const double loss  = delta < 0.0 ? -delta : 0.0;
        m_prevClose = close;
        ++m_n;

        if (m_n <= m_period) {          // deltas 1..p-1 accumulate seeds
            m_gainSum += gain;
            m_lossSum += loss;
            return;
        }
        if (m_n == m_period + 1) {      // delta p completes the seed averages
            m_gainSum += gain;
            m_lossSum += loss;
            m_avgGain = m_gainSum / m_period;
            m_avgLoss = m_lossSum / m_period;
            return;
        }
        m_avgGain = (m_avgGain * (m_period - 1) + gain) / m_period;
        m_avgLoss = (m_avgLoss * (m_period - 1) + loss) / m_period;
    }

    bool   valid() const { return m_n >= m_period + 1; }
    double value() const {
        assert(valid());
        if (m_avgLoss <= 0.0) return 100.0;
        const double rs = m_avgGain / m_avgLoss;
        return 100.0 - 100.0 / (1.0 + rs);
    }

private:
    int       m_period;
    long long m_n{0};
    double    m_prevClose{0.0};
    double    m_gainSum{0.0};
    double    m_lossSum{0.0};
    double    m_avgGain{0.0};
    double    m_avgLoss{0.0};
};

// ---------------------------------------------------------------------------
// Wilder ADX — replicates indicators::adx state-for-state: running smoothed
// TR / +DM / -DM seeded over bars [1..p], DX defined from bar p, ADX seeded
// as the mean of DX[p..2p-1] at bar 2p-1, Wilder-smoothed afterwards.
// ---------------------------------------------------------------------------
class ADX {
public:
    explicit ADX(int period) : m_period(period > 0 ? period : 1) {}

    void update(double high, double low, double close) {
        if (m_n == 0) {
            m_prevHigh = high; m_prevLow = low; m_prevClose = close;
            ++m_n;
            return;
        }
        const double upMove   = high - m_prevHigh;
        const double downMove = m_prevLow - low;
        const double pdm = (upMove > downMove && upMove > 0.0) ? upMove : 0.0;
        const double mdm = (downMove > upMove && downMove > 0.0) ? downMove : 0.0;
        const double hl = high - low;
        const double hc = std::fabs(high - m_prevClose);
        const double lc = std::fabs(low - m_prevClose);
        const double tr = hl > hc ? (hl > lc ? hl : lc) : (hc > lc ? hc : lc);
        m_prevHigh = high; m_prevLow = low; m_prevClose = close;
        ++m_n;
        const long long i = m_n - 1;    // bar index, matching the batch loop

        if (i < m_period) {             // i in [1, p): accumulate raw sums
            m_smTR += tr; m_smP += pdm; m_smM += mdm;
            return;
        }
        if (i == m_period) {            // i == p: sums complete, first DX
            m_smTR += tr; m_smP += pdm; m_smM += mdm;
        } else {                        // i > p: Wilder sum update
            m_smTR = m_smTR - m_smTR / m_period + tr;
            m_smP  = m_smP  - m_smP  / m_period + pdm;
            m_smM  = m_smM  - m_smM  / m_period + mdm;
        }
        const double dx = dxOf(m_smTR, m_smP, m_smM);

        if (i < 2 * m_period - 1) {     // DX[p..2p-2] accumulate the ADX seed
            m_dxSum += dx;
            return;
        }
        if (i == 2 * m_period - 1) {    // DX[2p-1] completes the seed
            m_dxSum += dx;
            m_adx = m_dxSum / m_period;
            return;
        }
        m_adx = (m_adx * (m_period - 1) + dx) / m_period;
    }

    void update(const Bar& b) { update(b.high, b.low, b.close); }

    bool   valid() const { return m_n >= 2 * m_period; } // bar index >= 2p-1
    double value() const {
        assert(valid());
        return m_adx;
    }

private:
    static double dxOf(double smTR, double smP, double smM) {
        if (smTR <= 0.0) return 0.0;
        const double diP = 100.0 * smP / smTR;
        const double diM = 100.0 * smM / smTR;
        const double sum = diP + diM;
        return sum <= 0.0 ? 0.0 : 100.0 * std::fabs(diP - diM) / sum;
    }

    int       m_period;
    long long m_n{0};
    double    m_prevHigh{0.0};
    double    m_prevLow{0.0};
    double    m_prevClose{0.0};
    double    m_smTR{0.0};
    double    m_smP{0.0};
    double    m_smM{0.0};
    double    m_dxSum{0.0};
    double    m_adx{0.0};
};

// ---------------------------------------------------------------------------
// Convenience bundle: every indicator the TradingStrategy consumes, advanced
// by one Bar in O(1). One instance per symbol; an array of these is the
// drop-in replacement for the per-tick batch recomputation.
// ---------------------------------------------------------------------------
struct SymbolIndicators {
    EMA       emaFast;
    EMA       emaSlow;
    EMA       emaTrend;
    WilderATR atr;
    ADX       adx;

    SymbolIndicators(int fastP, int slowP, int trendP, int atrP, int adxP)
        : emaFast(fastP), emaSlow(slowP), emaTrend(trendP > 0 ? trendP : 1),
          atr(atrP), adx(adxP) {}

    void update(const Bar& b) {
        emaFast.update(b.close);
        emaSlow.update(b.close);
        emaTrend.update(b.close);
        atr.update(b);
        adx.update(b);
    }
};

} // namespace inc
