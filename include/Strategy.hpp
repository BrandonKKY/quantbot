#pragma once
//
// Strategy.hpp — Alpha module. Pure function of market data -> Signal.
//
// Entry: EMA(fast)/EMA(slow) crossover gated by a stack of filters, each
// independently disableable via config (set the parameter to 0):
//   1. price confirmation — close must be above the slow EMA
//   2. regime filter      — close must be above EMA(trend_ema_period); keeps
//                           the system long-only-with-the-tide
//   3. chop filter        — ADX must exceed min_adx; crossovers in a ranging
//                           market are where this class of system bleeds
//   4. volatility floor   — ATR/price above min_atr_pct (dead tape = noise)
//   5. volume filter      — bar volume / avg volume above min_rel_vol
//
// Exit (evaluateExit, called only while a position is open):
//   * crossover-down (the classic signal exit, via Signal::SELL)
//   * ATR trailing stop  — chandelier: peak close since entry - mult*ATR;
//     ratchets up only, lets winners run instead of capping them at the TP
//   * time stop          — trade not profitable after N bars ties up capital
// The server-side bracket (stop-loss/take-profit) remains as disaster
// protection in live trading; these exits usually fire first.
//
// The class is stateless between calls except for the caller-owned TradeState.
//

#include "Config.hpp"
#include "IncrementalIndicators.hpp"
#include "Types.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

// Everything the strategy concluded this tick — consumed by the RiskManager
// (for sizing off ATR) and by the logger (full audit trail of the math).
struct StrategyResult {
    Signal      signal{Signal::HOLD};
    double      lastClose{0.0};
    double      emaFast{0.0};
    double      emaSlow{0.0};
    double      atr{0.0};
    double      adx{0.0};
    double      trendEma{0.0};
    double      relVol{0.0};
    std::string lastBarTimestamp;
    std::string reason;
};

struct ExitDecision {
    bool        exit{false};
    std::string reason;
};

// Regime-filter input to evaluate(). Default = disabled, which makes evaluate()
// byte-for-byte identical to the pre-regime code path (the 471,874.87 gate).
// The engine fills this in per symbol from the RegimeClassifier; it gates
// ENTRIES only (see where it is consumed — strictly inside the bullish-entry
// filter stack, after every exit path has already returned).
struct RegimeGate {
    bool   enabled{false};     // is the filter active (gate entries)?
    bool   good{true};         // is the current regime classified "good"?
    double probability{1.0};   // P(good regime), for the skip reason string
};

class TradingStrategy {
public:
    explicit TradingStrategy(const Config& cfg) : m_cfg(cfg) {}

    // Bars must be in chronological order (oldest first), newest bar last.
    // The view is consumed within this call; nothing is retained.
    //
    // Returns a reference to a thread-local result that is OVERWRITTEN by
    // the next evaluate() call on the same thread — consume it within the
    // tick, never retain it (the same contract as getHistoricalBars' view).
    // Rationale: returning by value heap-allocated the two result strings on
    // every call (~33k calls per sweep job), and per-thread reuse lets the
    // string assignments recycle existing capacity — the hot loop allocates
    // nothing after each worker thread's first call.
    const StrategyResult& evaluate(BarView bars, const RegimeGate& regime = {}) const {
        static thread_local StrategyResult tls;
        StrategyResult& r = tls;
        r.signal   = Signal::HOLD;
        r.lastClose = r.emaFast = r.emaSlow = 0.0;
        r.atr = r.adx = r.trendEma = r.relVol = 0.0;
        r.lastBarTimestamp.clear(); // clear() keeps capacity — no realloc
        r.reason.clear();
        const StrategyParameters& sp = m_cfg.strategy;

        const std::size_t need = static_cast<std::size_t>(m_cfg.requiredHistoryBars());
        if (bars.size() < need) {
            r.reason = "insufficient history (" + std::to_string(bars.size()) +
                       " bars, need " + std::to_string(need) + ")";
            return r;
        }

        // Fused single pass: every indicator advances its O(1) incremental
        // state over the SAME trailing window the batch version consumed
        // ("historical warm-up window"). Because each inc:: class replicates
        // the batch operation order exactly (proven bit-identical by the
        // indverify harness), the values at the final bar — the only ones
        // this function ever consumed — are bit-equal to the old six-vector
        // recompute, with zero heap allocations and one pass over the bars
        // instead of six.
        const std::size_t i = bars.size() - 1;
        const bool wantTrend = sp.trendEmaPeriod > 0;
        const bool wantAdx   = sp.minAdx > 0.0;

        inc::EMA       emaF(sp.emaFastPeriod);
        inc::EMA       emaS(sp.emaSlowPeriod);
        inc::EMA       emaT(wantTrend ? sp.trendEmaPeriod : 1);
        inc::WilderATR atrI(sp.atrPeriod);
        inc::ADX       adxI(sp.adxPeriod);

        double fastPrev = 0.0, slowPrev = 0.0;
        bool   prevValid = false;
        for (std::size_t k = 0; k < bars.size(); ++k) {
            if (k == i && emaF.valid() && emaS.valid()) {
                fastPrev  = emaF.value(); // fast[i-1]/slow[i-1] for the
                slowPrev  = emaS.value(); // crossover test, captured before
                prevValid = true;         // the final bar updates the state
            }
            const Bar& b = bars[k];
            emaF.update(b.close);
            emaS.update(b.close);
            if (wantTrend) emaT.update(b.close);
            atrI.update(b);
            if (wantAdx) adxI.update(b);
        }

        if (!emaF.valid() || !emaS.valid() || !atrI.valid() || !prevValid) {
            r.reason = "indicator warm-up";
            return r;
        }

        r.lastClose        = bars[i].close;
        r.emaFast          = emaF.value();
        r.emaSlow          = emaS.value();
        r.atr              = atrI.value();
        r.lastBarTimestamp = bars[i].timestamp;

        if (wantTrend && emaT.valid()) r.trendEma = emaT.value();
        if (wantAdx && adxI.valid())   r.adx      = adxI.value();
        if (sp.minRelVol > 0.0 && sp.relVolPeriod > 0) {
            double avgVol = 0.0;
            for (std::size_t k = i - sp.relVolPeriod; k < i; ++k)
                avgVol += static_cast<double>(bars[k].volume);
            avgVol /= sp.relVolPeriod;
            r.relVol = avgVol > 0.0 ? static_cast<double>(bars[i].volume) / avgVol : 0.0;
        }

        if (r.lastClose <= 0.0) {
            r.reason = "bad last close";
            return r;
        }

        const bool crossedUp   = fastPrev <= slowPrev && r.emaFast > r.emaSlow;
        const bool crossedDown = fastPrev >= slowPrev && r.emaFast < r.emaSlow;
        const bool trendMode   = sp.entryMode == EntryMode::TREND;

        // CROSSOVER mode trades the cross EVENT; TREND mode trades the STATE
        // (long whenever fast > slow), which re-enters after exits and keeps
        // capital deployed for the whole length of an uptrend.
        const bool exitSignal  = trendMode ? r.emaFast < r.emaSlow : crossedDown;
        const bool entrySignal = trendMode ? r.emaFast > r.emaSlow : crossedUp;

        if (exitSignal) {
            r.signal = Signal::SELL;
            r.reason = trendMode
                           ? "EMA" + std::to_string(sp.emaFastPeriod) + " below EMA" +
                                 std::to_string(sp.emaSlowPeriod) + " (trend over)"
                           : "EMA" + std::to_string(sp.emaFastPeriod) +
                                 " crossed below EMA" + std::to_string(sp.emaSlowPeriod);
            return r;
        }
        if (!entrySignal) {
            r.reason = trendMode ? "no uptrend (fast EMA <= slow EMA)" : "no crossover";
            return r;
        }

        // Bullish crossover: run the filter stack. The first failing filter is
        // recorded so the logs explain every skipped entry. The regime filter
        // is the FIRST gate (only when enabled): every exit path has already
        // returned above, so this can never suppress an exit — entries only.
        // When regime.enabled is false (the default) this branch is skipped and
        // the chain below is byte-for-byte the pre-regime code.
        if (regime.enabled && !regime.good) {
            r.reason = "REGIME_FILTER: bad regime (p=" +
                       fmtNum(regime.probability, 2) + ")";
        } else if (r.lastClose <= r.emaSlow) {
            r.reason = "crossover without price confirmation (close <= slow EMA)";
        } else if (sp.minAtrPct > 0.0 && r.atr < r.lastClose * sp.minAtrPct) {
            r.reason = "volatility floor: ATR " + fmtNum(r.atr, 4) + " < " +
                       fmtNum(r.lastClose * sp.minAtrPct, 4);
        } else if (sp.trendEmaPeriod > 0 && r.lastClose <= r.trendEma) {
            r.reason = "regime filter: close below trend EMA(" +
                       std::to_string(sp.trendEmaPeriod) + ") " + fmtNum(r.trendEma);
        } else if (sp.minAdx > 0.0 && r.adx < sp.minAdx) {
            r.reason = "chop filter: ADX " + fmtNum(r.adx, 1) + " < " + fmtNum(sp.minAdx, 1);
        } else if (sp.minRelVol > 0.0 && r.relVol < sp.minRelVol) {
            r.reason = "volume filter: relVol " + fmtNum(r.relVol) + " < " +
                       fmtNum(sp.minRelVol);
        } else {
            r.signal = Signal::BUY;
            r.reason = "EMA" + std::to_string(sp.emaFastPeriod) + ">EMA" +
                       std::to_string(sp.emaSlowPeriod) +
                       (trendMode ? " uptrend" : " crossover") + ", all filters passed";
        }
        return r;
    }

    // Exit management for an open long. Mutates the caller-owned TradeState
    // (bar counting + trail anchor); the lastBarTimestamp guard makes this
    // idempotent when the live loop polls faster than bars close.
    ExitDecision evaluateExit(const StrategyResult& s, TradeState& t) const {
        ExitDecision d;
        const StrategyParameters& sp = m_cfg.strategy;

        if (s.lastBarTimestamp != t.lastBarTimestamp) {
            t.lastBarTimestamp = s.lastBarTimestamp;
            t.barsHeld += 1;
            t.highestClose = std::max(t.highestClose, s.lastClose);
        }

        if (sp.trailAtrMultiplier > 0.0 && s.atr > 0.0) {
            const double trail = t.highestClose - sp.trailAtrMultiplier * s.atr;
            if (s.lastClose < trail) {
                d.exit   = true;
                d.reason = "trailing stop: close " + fmtNum(s.lastClose) + " < " +
                           fmtNum(trail) + " (peak " + fmtNum(t.highestClose) +
                           " - " + fmtNum(sp.trailAtrMultiplier, 1) + "*ATR)";
                return d;
            }
        }
        if (sp.timeStopBars > 0 && t.barsHeld >= sp.timeStopBars &&
            s.lastClose <= t.entryPrice) {
            d.exit   = true;
            d.reason = "time stop: " + std::to_string(t.barsHeld) +
                       " bars without profit (entry " + fmtNum(t.entryPrice) + ")";
        }
        return d;
    }

private:
    const Config& m_cfg;
};
