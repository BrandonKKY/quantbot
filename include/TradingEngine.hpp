#pragma once
//
// TradingEngine.hpp — The per-tick trading pipeline, shared verbatim between
// live trading (main.cpp) and backtesting (backtest_main.cpp). Whatever the
// backtest measured is exactly what the live bot will do.
//
// One tick:
//   equity -> RiskManager breakers -> positions
//     -> per symbol:
//          held?   exit management (trailing/time stop, crossover-down)
//          flat?   entry pipeline (strategy signal -> risk gate -> order)
//
// Exits deliberately bypass the RiskManager gate: a risk system may block
// new exposure, but it must never block reducing exposure.
//

#include "Broker.hpp"
#include "Config.hpp"
#include "IncrementalIndicators.hpp"
#include "Logger.hpp"
#include "OptionsYield.hpp"
#include "RegimeClassifier.hpp"
#include "RegimeFeatures.hpp"
#include "RiskManager.hpp"
#include "Strategy.hpp"
#include "Types.hpp"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

enum class TickStatus { OK, LIQUIDATE };

class TradingEngine {
public:
    TradingEngine(const Config& cfg,
                  ExecutionBroker& broker,
                  const TradingStrategy& strategy,
                  RiskManager& risk,
                  bool verbose)
        : m_cfg(cfg), m_broker(broker), m_strategy(strategy), m_risk(risk),
          m_verbose(verbose), m_optionsYield(cfg.strategy) {}

    // date is YYYY-MM-DD: wall-clock for live, bar timestamp for backtests.
    TickStatus tick(const std::string& date) {
        // Session gate. Fail OPEN on an invalid clock: a clock outage must
        // never block exits, and a genuinely closed market is harmless to
        // process (no new bars => no new crossovers).
        const MarketClock clock = m_broker.getMarketClock();
        if (clock.valid && !clock.isOpen) {
            if (!m_closedLogged) {
                logInfo("Market closed — idling until the next session.");
                m_closedLogged = true;
            }
            return TickStatus::OK;
        }
        m_closedLogged = false;

        const double equity = m_broker.getAccountEquity();
        if (equity <= 0.0) {
            logWarn("Skipping tick: account equity unavailable.");
            return TickStatus::OK;
        }

        // Volatility-target sampling: one portfolio equity mark per NEW day.
        // `date` advances per bar in the backtest and once per session live,
        // so the realized-vol estimate is computed from an identical daily
        // series in both. Completely inert when vol targeting is disabled.
        if (m_cfg.strategy.volTargetEnabled && date != m_lastVolSampleDate) {
            m_lastVolSampleDate = date;
            m_volEquitySeries.push_back(equity);
            const std::size_t keep =
                static_cast<std::size_t>(m_cfg.strategy.volLookbackDays) + 2;
            // std::deque: pop_front is O(1) (the old std::vector::erase(begin())
            // shifted the whole buffer each day — O(N) per sample).
            if (m_volEquitySeries.size() > keep) m_volEquitySeries.pop_front();
        }

        m_risk.onTick(equity, date);
        if (m_risk.shouldLiquidateAll()) return TickStatus::LIQUIDATE;

        // Pointer, not copy: getPositions() returns a reference to broker-
        // owned storage (refreshed by each call), so "refetching" after a
        // trade is re-aiming the pointer. The per-tick map copy this used to
        // make was a measured allocator-contention source across sweep
        // threads. Iterators/finds are never held across a broker call.
        const std::unordered_map<std::string, Position>* positions =
            &m_broker.getPositions();

        // Drop trade state for positions that no longer exist (bracket leg
        // filled server-side, manual close in the broker dashboard, ...).
        for (auto it = m_states.begin(); it != m_states.end();) {
            const auto p = positions->find(it->first);
            if (p == positions->end() || p->second.quantity <= 0.0) {
                it = m_states.erase(it);
            } else {
                ++it;
            }
        }
        // Mirror the cleanup for the vol-trim reference map so a position that
        // exited (bracket fill, trim-to-zero) drops its stale full-size entry.
        if (m_cfg.strategy.volTargetEnabled && !m_volFullShares.empty()) {
            for (auto it = m_volFullShares.begin(); it != m_volFullShares.end();) {
                const auto p = positions->find(it->first);
                if (p == positions->end() || p->second.quantity <= 0.0)
                    it = m_volFullShares.erase(it);
                else
                    ++it;
            }
        }

        // Concentration monitor (warns only, changes no order — so the gate
        // stays bit-exact). One snapshot of the current book per tick, all modes.
        m_risk.checkConcentration(*positions);

        if (m_verbose) {
            logInfo("Tick: equity=" + fmtNum(equity) +
                    " open_positions=" + std::to_string(positions->size()) +
                    (m_risk.isLockedOut() ? " [DAILY LOCKOUT — exits only]" : ""));
        }

        // Synthetic covered-call overlay on positions held into this day,
        // settled ONCE per calendar day from the current holdings snapshot
        // (partial trims/closes adjust it automatically — no per-share ledger
        // to double-count). NET of the monthly upside cap, so the figure can
        // be negative on a capped roll. Backtest-only: live brokers no-op.
        if (m_cfg.strategy.optionsCcEnabled) {
            std::unordered_map<std::string, OptionsYieldManager::Holding> held;
            for (const auto& kv : *positions) {
                if (kv.second.quantity <= 0.0) continue;
                // Current market price for the cap test: last bar at the cursor
                // (zero-copy view in the backtest). Falls back to entry if the
                // symbol has no bar this step.
                const BarView b = m_broker.getHistoricalBars(
                    kv.first, m_cfg.strategy.barTimeframe, 1);
                const double px =
                    b.empty() ? kv.second.avgEntryPrice : b.back().close;
                held[kv.first] = {kv.second.quantity, px};
            }
            const double net = m_optionsYield.accrueDay(held, date);
            if (net != 0.0) {
                m_broker.accrueExternalIncome(net);
                if (m_verbose)
                    logInfo("Options CC: net premium " + fmtNum(net) +
                            " for " + date);
            }
            // positions pointer may have been re-aimed by getHistoricalBars on
            // a live broker; in the backtest it is untouched, but re-aim to be
            // safe before the strategy logic runs.
            positions = &m_broker.getPositions();
        }

        // ROTATION mode replaces the per-symbol signal pipeline entirely:
        // monthly dual-momentum re-rank + continuous reconciliation.
        if (m_cfg.strategy.entryMode == EntryMode::ROTATION) {
            rotationTick(equity);
            return TickStatus::OK;
        }

        // End-of-day flatten (day-trading mode): go home flat instead of
        // holding overnight gaps, and take no new entries this close to the
        // bell.
        const int flattenMin = m_cfg.strategy.flattenEodMinutes;
        if (flattenMin > 0 && clock.valid && clock.secondsToClose >= 0 &&
            clock.secondsToClose <= static_cast<long long>(flattenMin) * 60) {
            if (!positions->empty()) {
                logTrade("End-of-day flatten: closing " +
                         std::to_string(positions->size()) +
                         " position(s) before the close.");
                // Symbols copied first: closePosition refreshes the broker's
                // position storage that `positions` points into.
                std::vector<std::string> toFlatten;
                toFlatten.reserve(positions->size());
                for (const auto& kv : *positions) toFlatten.push_back(kv.first);
                for (const std::string& sym : toFlatten) {
                    m_broker.closePosition(sym, "end-of-day flatten");
                }
                m_states.clear();
            }
            return TickStatus::OK;
        }

        // Regime-classifier pre-pass (opt-in; entirely skipped — zero overhead,
        // zero behavior change — when the classifier is disabled, which is the
        // regression-gate path). Build each symbol's regime feature set over its
        // window, accumulate the universe breadth proxy (average close/EMA20-1),
        // then inject that single market-wide breadth into every symbol's set so
        // each classifier sees identical breadth. Views are consumed immediately
        // (fed into the feature set) and never retained across the next fetch.
        std::unordered_map<std::string, regime::RegimeFeatureSet> regimeFeats;
        if (m_cfg.strategy.regimeClassifierEnabled) {
            double breadthSum = 0.0;
            int    breadthCnt = 0;
            for (const std::string& symbol : m_cfg.symbols) {
                const BarView bars = m_broker.getHistoricalBars(
                    symbol, m_cfg.strategy.barTimeframe, m_cfg.strategy.historyBars);
                if (bars.empty()) continue;
                regime::RegimeFeatureSet& f =
                    regimeFeats.try_emplace(symbol).first->second;
                for (std::size_t k = 0; k < bars.size(); ++k) f.update(bars[k]);
                if (f.valid()) { breadthSum += f.rawBreadth(); ++breadthCnt; }
            }
            const double universeBreadth =
                breadthCnt > 0 ? breadthSum / breadthCnt : 0.0;
            for (auto& kv : regimeFeats) kv.second.setExternalBreadth(universeBreadth);
        }

        for (const std::string& symbol : m_cfg.symbols) {
            const BarView bars = m_broker.getHistoricalBars(
                symbol, m_cfg.strategy.barTimeframe, m_cfg.strategy.historyBars);
            if (bars.empty()) {
                if (m_verbose) logWarn(symbol + ": no market data this tick.");
                continue;
            }

            // Per-symbol regime assessment (opt-in). The gate stays default-
            // constructed (enabled=false) unless the classifier is on, so
            // evaluate() is byte-identical to the pre-regime path otherwise.
            // gate.enabled tracks regimeFilterEnabled: with the classifier on
            // but the filter off, the classifier still runs and logs regime
            // transitions, but never blocks an entry.
            RegimeGate gate;
            if (m_cfg.strategy.regimeClassifierEnabled) {
                const auto fit = regimeFeats.find(symbol);
                if (fit != regimeFeats.end()) {
                    RegimeClassifier& clf =
                        m_regimeClassifiers
                            .try_emplace(symbol, m_cfg.strategy, symbol)
                            .first->second;
                    const RegimeClassifier::Assessment a = clf.classify(fit->second);
                    gate.enabled     = m_cfg.strategy.regimeFilterEnabled;
                    gate.good        = a.isGoodRegime;
                    gate.probability = a.probability;
                    if (a.valid) {
                        ++m_regimeBarsTotal;
                        if (a.isGoodRegime) ++m_regimeBarsGood;
                    }
                }
            }

            // Reference into the strategy's thread-local result — valid
            // until the next evaluate() call, which only happens on the
            // next iteration of this loop.
            const StrategyResult& s = m_strategy.evaluate(bars, gate);
            // Telemetry: a would-be entry the regime gate turned into a HOLD.
            // The REGIME_FILTER reason is only ever set on a bullish crossover
            // that passed every prior check, so this counts true blocked entries.
            if (gate.enabled && s.signal == Signal::HOLD &&
                s.reason.rfind("REGIME_FILTER", 0) == 0)
                ++m_regimeEntriesBlocked;

            // Advance this symbol's re-entry cooldown by one whenever a NEW
            // bar has printed (tick count != bar count when polling fast).
            const auto cdIt = m_cooldowns.find(symbol);
            if (cdIt != m_cooldowns.end() &&
                cdIt->second.lastBarTimestamp != s.lastBarTimestamp) {
                cdIt->second.lastBarTimestamp = s.lastBarTimestamp;
                if (--cdIt->second.barsLeft <= 0) m_cooldowns.erase(cdIt);
            }

            if (m_verbose) {
                logInfo(symbol + " | close=" + fmtNum(s.lastClose) +
                        " emaFast=" + fmtNum(s.emaFast) +
                        " emaSlow=" + fmtNum(s.emaSlow) +
                        " trendEma=" + fmtNum(s.trendEma) +
                        " atr=" + fmtNum(s.atr, 4) +
                        " adx=" + fmtNum(s.adx, 1) +
                        " -> " + toString(s.signal) + " (" + s.reason + ")");
            }

            // Always-in "flip" overlay: replaces the long-only entry/exit
            // pipeline for this symbol entirely. Off => the code below runs
            // unchanged (the trend regression gate is unaffected).
            if (m_cfg.strategy.trendFlipToShort) {
                whsHandleSymbol(symbol, s, equity, positions);
                continue;
            }

            const auto pIt = positions->find(symbol);
            const bool held = pIt != positions->end() && pIt->second.quantity > 0.0;

            if (held) {
                TradeState& ts = m_states[symbol];
                if (ts.entryPrice <= 0.0) {
                    // Restart (or fill we never saw): rebuild approximately
                    // from broker data; the trail re-anchors from here.
                    ts.entryPrice       = pIt->second.avgEntryPrice;
                    ts.highestClose     = std::max(ts.entryPrice, s.lastClose);
                    ts.lastBarTimestamp = s.lastBarTimestamp;
                    logInfo(symbol + ": rebuilt trade state from broker (entry=" +
                            fmtNum(ts.entryPrice) + ")");
                }

                const ExitDecision x = m_strategy.evaluateExit(s, ts);
                const bool signalExit = s.signal == Signal::SELL;
                if (x.exit || signalExit) {
                    const std::string reason = x.exit ? x.reason : s.reason;
                    logTrade(symbol + ": EXIT — " + reason);
                    if (m_broker.closePosition(symbol, reason)) {
                        m_states.erase(symbol);
                        m_volFullShares.erase(symbol); // no-op when vol target off
                        if (m_cfg.strategy.reentryCooldownBars > 0) {
                            m_cooldowns[symbol] =
                                Cooldown{m_cfg.strategy.reentryCooldownBars,
                                         s.lastBarTimestamp};
                        }
                        positions = &m_broker.getPositions();
                    } else {
                        logError(symbol + ": position close FAILED.");
                    }
                } else if (m_cfg.strategy.volTargetEnabled) {
                    // Mid-life volatility trim (the partial-trim engine's
                    // consumer): desired = floor(unscaled target * exposure_now).
                    // When realized vol rises, exposure falls, desired drops
                    // below the held size, and we SELL the difference — a true
                    // partial close, leaving the rest (and its bracket) intact.
                    // Trim-only: a recovering exposure never re-adds (no stacking
                    // on a long). A 10% band stops small daily drift from churning.
                    const auto fsIt = m_volFullShares.find(symbol);
                    if (fsIt != m_volFullShares.end()) {
                        const double exposure = volExposureScalar();
                        const double desired  = std::floor(fsIt->second * exposure);
                        const double heldQty  = pIt->second.quantity;
                        if (desired < heldQty && heldQty - desired >= 1.0 &&
                            heldQty > desired * 1.10) {
                            Order trim;
                            trim.symbol   = symbol;
                            trim.quantity = heldQty - desired;
                            trim.side     = OrderSide::SELL;
                            trim.type     = OrderType::MARKET;
                            trim.tif      = TimeInForce::DAY;
                            logTrade(symbol + ": vol-target TRIM " +
                                     fmtNum(trim.quantity, 0) + " (held " +
                                     fmtNum(heldQty, 0) + " -> " + fmtNum(desired, 0) +
                                     ", exposure " + fmtNum(exposure, 3) + ")");
                            if (m_broker.placeOrder(trim))
                                positions = &m_broker.getPositions();
                        }
                    }
                }
                continue; // never stack an entry on a symbol we already hold
            }

            if (s.signal != Signal::BUY) continue;

            if (m_cooldowns.count(symbol) != 0) {
                if (m_verbose)
                    logInfo(symbol + ": re-entry cooldown active (" +
                            std::to_string(m_cooldowns[symbol].barsLeft) +
                            " bars left)");
                continue;
            }

            const RiskDecision d = m_risk.evaluate(symbol, s, equity, *positions);
            if (!d.approved) {
                if (m_verbose)
                    logInfo(symbol + ": RiskManager rejected BUY — " + d.reason);
                continue;
            }
            Order order = d.order;
            const double fullShares = std::floor(d.order.quantity); // unscaled target
            // Volatility target scales the ENTRY quantity only. The stop/TP in
            // the order are PRICE levels, untouched, so the bracket stays
            // correctly sized to the smaller quantity. When disabled (or while
            // warming up), exposure is 1.0 and `order` is byte-for-byte d.order
            // — the trend regression gate is therefore unaffected.
            if (m_cfg.strategy.volTargetEnabled) {
                const double exposure = volExposureScalar();
                if (exposure < 1.0) {
                    order.quantity = std::floor(order.quantity * exposure);
                    if (order.quantity < 1.0) {
                        if (m_verbose)
                            logInfo(symbol + ": vol-target shrank size below one "
                                    "share — skipping entry");
                        continue;
                    }
                }
            }
            logTrade(symbol + ": " + d.reason);
            if (m_broker.placeOrder(order)) {
                TradeState ts;
                ts.entryPrice       = s.lastClose; // approx; real fill may differ
                ts.highestClose     = s.lastClose;
                ts.lastBarTimestamp = s.lastBarTimestamp;
                m_states[symbol] = ts;
                // Reference for mid-life vol trims: the UNSCALED target, so
                // desired-size = floor(fullShares * exposure) re-derives cleanly
                // every bar regardless of the entry-time exposure.
                if (m_cfg.strategy.volTargetEnabled)
                    m_volFullShares[symbol] = fullShares;
                positions = &m_broker.getPositions(); // later symbols see new exposure
            } else {
                logError(symbol + ": order submission FAILED — see payload above.");
            }
        }
        return TickStatus::OK;
    }

    // Read-only access to the covered-call accrual state (gross premium,
    // forfeits, ITM cycle counts) so the backtest report can decompose it.
    const OptionsYieldManager& optionsYield() const { return m_optionsYield; }

    // Regime telemetry (0 unless the classifier ran). barsGood/barsTotal are
    // per-symbol-bar classifications (the "% time in good regime" numerator/
    // denominator); entriesBlocked is would-be entries the filter suppressed.
    long long regimeBarsTotal() const      { return m_regimeBarsTotal; }
    long long regimeBarsGood() const       { return m_regimeBarsGood; }
    long long regimeEntriesBlocked() const { return m_regimeEntriesBlocked; }

private:
    struct RotationSnap {
        double      score{0.0};   // momentum score (single or blended ROC)
        double      close{0.0};
        double      adx{0.0};     // ADX(adx_period), 0 when filter disabled
        double      atr{0.0};     // ATR(atr_period), 0 when stops disabled
        double      regimeSma{0.0};  // regime symbol only
        double      rsq{0.0};     // trend-quality R², rebalance ticks only
        bool        hasRsq{false};
        bool        hasRegimeSma{false};
        bool        hasScore{false};
        std::string lastBarTimestamp;
    };

    // R² of a linear regression of log(close) on bar index over the trailing
    // `window` bars. Pure scalar running sums — zero allocations; the x-side
    // sums have closed forms since x is just 0..n-1. Direction-agnostic by
    // construction (a smooth downtrend scores as high as a smooth uptrend),
    // which is exactly what the short side needs.
    static double trendRSquared(BarView bars, int window) {
        const std::size_t n = static_cast<std::size_t>(window);
        if (window < 3 || bars.size() < n) return 0.0;
        const std::size_t begin = bars.size() - n;
        const double dn  = static_cast<double>(n);
        const double sx  = dn * (dn - 1.0) / 2.0;
        const double sxx = (dn - 1.0) * dn * (2.0 * dn - 1.0) / 6.0;
        double sy = 0.0, syy = 0.0, sxy = 0.0;
        for (std::size_t i = 0; i < n; ++i) {
            const double c = bars[begin + i].close;
            if (c <= 0.0) return 0.0;
            const double y = std::log(c);
            sy  += y;
            syy += y * y;
            sxy += static_cast<double>(i) * y;
        }
        const double num  = dn * sxy - sx * sy;
        const double denX = dn * sxx - sx * sx;
        const double denY = dn * syy - sy * sy;
        if (denX <= 0.0 || denY <= 1e-18) return 0.0;
        return (num * num) / (denX * denY);
    }

    // Portfolio volatility-target exposure multiplier in [floor, cap]:
    //   exposure = clamp(volTargetAnnual / realizedVol, floor, cap)
    // realizedVol = stdev of the trailing daily equity returns * sqrt(252).
    // Returns 1.0 (no scaling) while the lookback window is still filling or
    // when equity is flat (e.g. fully in cash). O(window) recompute on the
    // ring buffer — called at most once per tick, numerically safer than an
    // incremental running variance. Per-engine-instance state: each sweep
    // thread owns its own TradingEngine, so there is nothing shared to lock.
    double volExposureScalar() const {
        const StrategyParameters& sp = m_cfg.strategy;
        const std::size_t need = static_cast<std::size_t>(sp.volLookbackDays) + 1;
        if (m_volEquitySeries.size() < need) return 1.0; // warm-up: unscaled
        const std::size_t n     = m_volEquitySeries.size();
        const std::size_t begin = n - need; // exactly volLookbackDays returns
        double sum = 0.0;
        int    cnt = 0;
        for (std::size_t i = begin + 1; i < n; ++i) {
            const double prev = m_volEquitySeries[i - 1];
            if (prev > 0.0) { sum += m_volEquitySeries[i] / prev - 1.0; ++cnt; }
        }
        if (cnt < 2) return 1.0;
        const double mean = sum / cnt;
        double ss = 0.0;
        for (std::size_t i = begin + 1; i < n; ++i) {
            const double prev = m_volEquitySeries[i - 1];
            if (prev <= 0.0) continue;
            const double r = m_volEquitySeries[i] / prev - 1.0;
            ss += (r - mean) * (r - mean);
        }
        const double annualVol = std::sqrt(ss / (cnt - 1)) * std::sqrt(252.0);
        if (annualVol <= 1e-9) return 1.0; // flat equity: nothing to de-risk
        return std::clamp(sp.volTargetAnnual / annualVol,
                          sp.volTargetFloor, sp.volTargetCap);
    }

    // Always-in flip handler (trend_flip_to_short). The signal sets the TARGET
    // direction (BUY=long, SELL=short, HOLD=keep); when the current stance
    // disagrees we open from flat or FLIP through zero in a single crossing
    // order. Stop-only (no TP) so the position rides until the signal reverses
    // or the ATR stop fires; the short stop sits ABOVE entry. Sizing reuses the
    // RiskManager's volatility helpers so longs and shorts are sized alike.
    void whsHandleSymbol(const std::string& symbol, const StrategyResult& s,
                         double equity,
                         const std::unordered_map<std::string, Position>*& positions) {
        if (s.signal == Signal::HOLD) return; // keep the current stance
        const auto pIt = positions->find(symbol);
        const double curQty = pIt != positions->end() ? pIt->second.quantity : 0.0;
        const bool isLong  = curQty > 0.0;
        const bool isShort = curQty < 0.0;
        const bool wantLong = s.signal == Signal::BUY;
        if (isLong && wantLong)  return; // already aligned long
        if (isShort && !wantLong) return; // already aligned short

        // Daily breaker: reduce risk, never add it — flatten to cash, no flip.
        if (m_risk.isLockedOut()) {
            if ((isLong || isShort) &&
                m_broker.closePosition(symbol, "WHS: daily lockout -> flat")) {
                positions = &m_broker.getPositions();
            }
            return;
        }

        const double qty      = m_risk.computeQuantity(equity, s.lastClose, s.atr);
        const double stopDist = m_risk.stopDistance(s.lastClose, s.atr);
        if (qty < 1.0 || stopDist <= 0.0) return;

        Order o;
        o.symbol = symbol;
        o.type   = OrderType::MARKET;
        o.tif    = m_cfg.mode == StrategyMode::SWING_TRADING ? TimeInForce::GTC
                                                             : TimeInForce::DAY;
        if (wantLong) {
            o.side          = OrderSide::BUY;
            // Flip covers the whole short and opens `qty` long in one crossing.
            o.quantity      = isShort ? std::fabs(curQty) + qty : qty;
            o.stopLossPrice = std::round((s.lastClose - stopDist) * 100.0) / 100.0;
        } else {
            o.side          = OrderSide::SELL;
            o.quantity      = isLong ? curQty + qty : qty; // close long + open short
            o.stopLossPrice = std::round((s.lastClose + stopDist) * 100.0) / 100.0; // ABOVE
        }
        if (o.stopLossPrice <= 0.0) return;
        logTrade(symbol + ": WHS " +
                 std::string(wantLong ? "LONG" : "SHORT") +
                 (isLong || isShort ? " (FLIP)" : " (entry)") +
                 " qty=" + fmtNum(o.quantity, 0) + " stop=" + fmtNum(o.stopLossPrice));
        if (m_broker.placeOrder(o)) positions = &m_broker.getPositions();
    }

    // Dual-momentum rotation. Decisions are made once per calendar month
    // (detected from bar timestamps, so backtest and live agree); the
    // position reconciliation runs EVERY tick, which makes the engine
    // self-healing after restarts, partial fills, or rejected orders.
    void rotationTick(double equity) {
        const StrategyParameters& sp = m_cfg.strategy;
        const bool wantAdx = sp.rotationMinAdx > 0.0;
        const bool wantAtr = sp.rotationAtrStopMult > 0.0 || sp.rotationInverseVol;
        std::unordered_map<std::string, RotationSnap> snaps;
        std::string newestMonth;
        std::string newestDay;

        for (const std::string& symbol : m_cfg.symbols) {
            const BarView bars = m_broker.getHistoricalBars(
                symbol, sp.barTimeframe, sp.historyBars);
            if (bars.empty()) continue;
            RotationSnap snap;
            snap.close            = bars.back().close;
            snap.lastBarTimestamp = bars.back().timestamp;

            // Momentum score (base ROC + optional blended shorter window). It is
            // a pure function of THIS symbol's bars, so within one bar it cannot
            // change — the MomentumCache returns the stored value when the
            // newest bar is unchanged (the win is live intraday polls, ~26/bar
            // on 15-min polling of daily bars). In the backtest each tick is a
            // new bar, so this recomputes every tick to byte-identical values —
            // pure optimization, no logic change. Debug builds re-derive and
            // assert the cached score matches within 1e-9.
            auto computeScore = [&](double& outScore, bool& outHas) {
                outScore = 0.0;
                outHas   = false;
                const std::size_t need =
                    static_cast<std::size_t>(sp.rotationMomentumDays);
                if (bars.size() > need) {
                    const double then = bars[bars.size() - 1 - need].close;
                    if (then > 0.0) {
                        outScore = bars.back().close / then - 1.0;
                        outHas   = true;
                    }
                }
                const bool blendOn =
                    sp.rotationBlendDays2 > 0 && sp.rotationBlendWeight2 > 0.0;
                if (blendOn && outHas) {
                    const std::size_t need2 =
                        static_cast<std::size_t>(sp.rotationBlendDays2);
                    if (bars.size() > need2) {
                        const double then2 = bars[bars.size() - 1 - need2].close;
                        if (then2 > 0.0) {
                            const double roc2 = bars.back().close / then2 - 1.0;
                            const double w2   = sp.rotationBlendWeight2;
                            outScore = (1.0 - w2) * outScore + w2 * roc2;
                        }
                    }
                }
            };
            MomentumCache& mc = m_momCache[symbol];
            if (mc.valid && mc.barTs == snap.lastBarTimestamp) {
                snap.score    = mc.score;
                snap.hasScore = mc.hasScore;
#ifndef NDEBUG
                double cs = 0.0; bool ch = false;
                computeScore(cs, ch);
                assert(ch == mc.hasScore &&
                       (!ch || std::fabs(cs - mc.score) < 1e-9) &&
                       "MomentumCache diverged from recompute");
#endif
            } else {
                computeScore(snap.score, snap.hasScore);
                mc.barTs    = snap.lastBarTimestamp;
                mc.score    = snap.score;
                mc.hasScore = snap.hasScore;
                mc.valid    = true;
            }
            // Trend-quality R²: only meaningful at rank time, so it is
            // computed ONLY on prospective rebalance ticks (the symbol's
            // newest bar opens a new period) — ~1/21 of monthly-mode ticks
            // instead of every tick. A symbol with no fresh bar on the
            // rebalance day carries no R² and fails the screen, which is
            // the conservative outcome for a stale series.
            if (sp.rotationMinRsq > 0.0 && snap.hasScore &&
                snap.lastBarTimestamp.size() >= 10) {
                const bool rebalanceTick =
                    sp.rotationRebalanceDaily
                        ? snap.lastBarTimestamp.substr(0, 10) != m_lastRotationDay
                        : snap.lastBarTimestamp.substr(0, 7) != m_lastRotationMonth;
                if (rebalanceTick) {
                    snap.rsq    = trendRSquared(bars, sp.rotationMomentumDays);
                    snap.hasRsq = true;
                }
            }
            // Regime gate input: SMA of the regime proxy over its window.
            if (!sp.regimeSymbol.empty() && symbol == sp.regimeSymbol) {
                inc::SMA smaI(sp.regimeSmaDays);
                for (const Bar& b : bars) smaI.update(b.close);
                if (smaI.valid()) {
                    snap.regimeSma    = smaI.value();
                    snap.hasRegimeSma = true;
                }
            }
            // Cross-sectional inputs, computed over the same trailing window
            // the rest of the system uses (windowed on purpose: live fetches
            // the identical window, so live and backtest agree exactly).
            // ATR first asks the broker for the precomputed windowed value
            // (PreparedData bakes it in once per sweep; recomputing it here
            // per variant per tick was the dominant rotation-sweep cost).
            // Live brokers return negative = unavailable, keeping the inline
            // recompute as the live path.
            if (wantAdx || wantAtr) {
                double preAtr = -1.0;
                if (wantAtr) {
                    preAtr = m_broker.precomputedAtr(symbol, sp.atrPeriod,
                                                     sp.historyBars);
                    if (preAtr >= 0.0) snap.atr = preAtr;
                }
                const bool needAtrLoop = wantAtr && preAtr < 0.0;
                if (wantAdx || needAtrLoop) {
                    inc::ADX       adxI(sp.adxPeriod);
                    inc::WilderATR atrI(sp.atrPeriod);
                    for (const Bar& b : bars) {
                        if (wantAdx) adxI.update(b);
                        if (needAtrLoop) atrI.update(b);
                    }
                    if (wantAdx && adxI.valid()) snap.adx = adxI.value();
                    if (needAtrLoop && atrI.valid()) snap.atr = atrI.value();
                }
            }

            // Advance this symbol's re-entry cooldown on each NEW bar (same
            // idempotent pattern as the trend loop).
            const auto cdIt = m_cooldowns.find(symbol);
            if (cdIt != m_cooldowns.end() &&
                cdIt->second.lastBarTimestamp != snap.lastBarTimestamp) {
                cdIt->second.lastBarTimestamp = snap.lastBarTimestamp;
                if (--cdIt->second.barsLeft <= 0) m_cooldowns.erase(cdIt);
            }

            if (bars.back().timestamp.size() >= 10) {
                const std::string day = bars.back().timestamp.substr(0, 10);
                if (day > newestDay) newestDay = day;
            }
            if (bars.back().timestamp.size() >= 7) {
                const std::string month = bars.back().timestamp.substr(0, 7);
                if (month > newestMonth) newestMonth = month;
            }
            snaps[symbol] = std::move(snap);
        }
        if (snaps.empty()) return;

        // Stop-fire detection: a symbol we bought that vanished WITHOUT an
        // engine-side close means its server-side ATR stop (or bracket leg)
        // filled. Start its re-entry cooldown — without this, a stopped-out
        // asset that is still top-N by 90-day momentum (ADX is directionless
        // and won't exclude it) would be re-bought at the very next
        // reconcile, looping buy/stop/buy through the whole drawdown.
        {
            const auto& positions = m_broker.getPositions();
            for (auto it = m_rotationOwned.begin(); it != m_rotationOwned.end();) {
                const auto p = positions.find(*it);
                if (p == positions.end() || std::fabs(p->second.quantity) < 1.0) {
                    logTrade(*it + ": rotation position closed server-side "
                             "(stop fired) — cooldown engaged");
                    const auto snapIt = snaps.find(*it);
                    if (sp.reentryCooldownBars > 0 && snapIt != snaps.end()) {
                        m_cooldowns[*it] = Cooldown{sp.reentryCooldownBars,
                                                    snapIt->second.lastBarTimestamp};
                    }
                    it = m_rotationOwned.erase(it);
                } else {
                    ++it;
                }
            }
        }

        // Re-rank cadence: every new bar in daily mode, calendar-month
        // boundaries otherwise. Both keyed off BAR timestamps so backtest
        // and live make identical decisions. The regime gate is evaluated at
        // the same rebalance instant, per spec — not intra-period.
        if (sp.rotationRebalanceDaily) {
            if (!newestDay.empty() && newestDay != m_lastRotationDay) {
                m_lastRotationDay = newestDay;
                updateRegime(snaps, newestDay);
                selectPicks(snaps, newestDay);
            }
        } else if (!newestMonth.empty() && newestMonth != m_lastRotationMonth) {
            m_lastRotationMonth = newestMonth;
            updateRegime(snaps, newestMonth);
            selectPicks(snaps, newestMonth);
        }
        buildDailyTargets(snaps);
        // Volatility target: scale every target weight by the exposure scalar
        // (<= 1.0, so each pick opens smaller and the freed fraction stays in
        // cash). Entry-size only — reconcile's "already positioned" path does
        // not resize a live holding, by design: the backtest fill model closes
        // a long lot on any SELL, so partial trims are not simulatable, and
        // live must match the backtest. Disabled => weights untouched (the
        // rotation regression gate is unaffected).
        if (sp.volTargetEnabled) {
            const double exposure = volExposureScalar();
            if (exposure < 1.0) {
                for (auto& kv : m_targetWeights) kv.second *= exposure;
                if (m_verbose)
                    logInfo("Vol-target: exposure=" + fmtNum(exposure, 3) +
                            " (scaling rotation weights)");
            }
        }
        reconcileRotation(equity, snaps);
    }

    // Bear when the regime proxy closes below its SMA at rebalance time.
    // Fails toward the PREVIOUS regime if the proxy has no data this tick
    // (a data hiccup must not flip the whole book).
    void updateRegime(const std::unordered_map<std::string, RotationSnap>& snaps,
                      const std::string& period) {
        const StrategyParameters& sp = m_cfg.strategy;
        if (sp.regimeSymbol.empty()) return;
        const auto it = snaps.find(sp.regimeSymbol);
        if (it == snaps.end() || !it->second.hasRegimeSma) return;
        const bool bear = it->second.close < it->second.regimeSma;
        if (bear != m_bearRegime) {
            m_bearRegime = bear;
            logTrade("Regime " + period + ": " + sp.regimeSymbol + " " +
                     fmtNum(it->second.close) + (bear ? " < " : " >= ") +
                     "SMA" + std::to_string(sp.regimeSmaDays) + " " +
                     fmtNum(it->second.regimeSma) +
                     (bear ? " -> BEAR (defensive allocation)" : " -> BULL"));
        }
    }

    // The absolute-momentum hurdle a risk asset must clear: beat BOTH zero
    // and the defensive asset's trailing return (dual momentum).
    static double cashHurdle(const StrategyParameters& sp,
                             const std::unordered_map<std::string, RotationSnap>& snaps,
                             bool& cashInvestable) {
        double cashScore = 0.0;
        cashInvestable   = false;
        const auto it = snaps.find(sp.cashSymbol);
        if (!sp.cashSymbol.empty() && it != snaps.end() && it->second.hasScore) {
            cashScore      = it->second.score;
            cashInvestable = cashScore > 0.0;
        }
        return cashScore;
    }

    // Rank-time selection: WHICH risk assets deserve the slots. Cadence is
    // the caller's concern (monthly or every bar); the ranking itself is
    // pure cross-section: chop filter -> dual-momentum hurdle -> sort by
    // trailing return -> take the top N.
    void selectPicks(const std::unordered_map<std::string, RotationSnap>& snaps,
                     const std::string& period) {
        const StrategyParameters& sp = m_cfg.strategy;
        bool cashInvestable = false;
        const double cashScore = cashHurdle(sp, snaps, cashInvestable);

        std::vector<std::pair<std::string, double>> ranked;   // long candidates
        std::vector<std::pair<std::string, double>> rankedSh; // short candidates
        const bool wantShorts =
            sp.regimeShortWeakest && m_bearRegime && !sp.regimeSymbol.empty();
        for (const auto& entry : snaps) {
            if (entry.first == sp.cashSymbol || !entry.second.hasScore) continue;
            // Utility symbols never take a momentum slot: the defensive
            // asset is the fallback, the regime proxy is an input, and safe
            // havens are allocated only by the bear branch.
            if (entry.first == sp.regimeSymbol) continue;
            if (std::find(sp.regimeSafeHavens.begin(), sp.regimeSafeHavens.end(),
                          entry.first) != sp.regimeSafeHavens.end()) {
                continue;
            }
            // Chop filter: an asset that isn't trending (by ADX) is not a
            // candidate, however good its trailing return looks.
            if (sp.rotationMinAdx > 0.0 && entry.second.adx < sp.rotationMinAdx) {
                continue;
            }
            // Trend-quality screen: rough, whipsawing series are excluded —
            // both sides; R² is direction-agnostic, so a smooth downtrend
            // is a valid SHORT candidate and an invalid long one.
            if (sp.rotationMinRsq > 0.0 &&
                (!entry.second.hasRsq || entry.second.rsq < sp.rotationMinRsq)) {
                continue;
            }
            if (entry.second.score > std::max(0.0, cashScore)) {
                ranked.emplace_back(entry.first, entry.second.score);
            }
            // Short candidacy: falling in ABSOLUTE terms (score < 0), the
            // mirror of the long-side hurdle.
            if (wantShorts && entry.second.score < 0.0) {
                rankedSh.emplace_back(entry.first, entry.second.score);
            }
        }
        std::sort(ranked.begin(), ranked.end(),
                  [](const std::pair<std::string, double>& a,
                     const std::pair<std::string, double>& b) {
                      return a.second > b.second;
                  });
        std::sort(rankedSh.begin(), rankedSh.end(),
                  [](const std::pair<std::string, double>& a,
                     const std::pair<std::string, double>& b) {
                      return a.second < b.second; // weakest first
                  });

        std::vector<std::string> picks;
        std::string summary;
        for (std::size_t i = 0;
             i < ranked.size() && i < static_cast<std::size_t>(sp.rotationTopN); ++i) {
            picks.push_back(ranked[i].first);
            summary += ranked[i].first + "(" + fmtNum(ranked[i].second * 100.0, 1) + "%) ";
        }
        m_shortPicks.clear();
        if (wantShorts) {
            std::string shortSummary;
            for (std::size_t i = 0;
                 i < rankedSh.size() && i < static_cast<std::size_t>(sp.rotationTopN);
                 ++i) {
                m_shortPicks.push_back(rankedSh[i].first);
                shortSummary += rankedSh[i].first + "(" +
                                fmtNum(rankedSh[i].second * 100.0, 1) + "%) ";
            }
            logTrade("Rotation " + period + ": SHORT picks -> " +
                     (shortSummary.empty() ? "none (cash only)" : shortSummary));
        }
        // In daily mode an unchanged ranking is the common case — only a
        // CHANGED pick list is worth a log line (and a reconcile diff).
        if (picks != m_monthlyPicks) {
            if (summary.empty()) summary = "none (defensive)";
            logTrade("Rotation " + period + ": picks -> " + summary);
            m_monthlyPicks = std::move(picks);
        }
    }

    // Daily: decide WHETHER each pick stays invested (absolute momentum,
    // re-checked every bar when rotation_daily_abs_filter is on — same
    // signal as the monthly decision, zero additional parameters). Slots not
    // held by a risk asset go to the defensive asset if it is itself rising.
    void buildDailyTargets(
        const std::unordered_map<std::string, RotationSnap>& snaps) {
        const StrategyParameters& sp = m_cfg.strategy;
        bool cashInvestable = false;
        const double cashScore = cashHurdle(sp, snaps, cashInvestable);

        m_targetWeights.clear();

        // Bear-regime override (the "panic switch"): regimeBearCashPct of
        // equity stays as PLAIN CASH (no order — cash is the position), and
        // the remainder is split equally across safe havens that pass the
        // same dual-momentum hurdle as everything else. No qualifying haven
        // means 100% cash for the period. Normal targets resume the first
        // rebalance after the proxy recovers its SMA.
        if (!sp.regimeSymbol.empty() && m_bearRegime) {
            // Absolute-return branch: the non-cash slice SHORTS the weakest
            // ranked names (negative target weight = short). The daily
            // absolute filter mirror keeps a short on only while the asset
            // is still falling (score < 0) — a bear-market rally squeeze
            // covers it without waiting for the next rebalance.
            if (sp.regimeShortWeakest) {
                std::vector<const std::string*> active;
                for (const std::string& s : m_shortPicks) {
                    const auto it = snaps.find(s);
                    if (it == snaps.end()) continue;
                    const bool stillFalling =
                        !sp.rotationDailyAbsFilter ||
                        (it->second.hasScore && it->second.score < 0.0);
                    if (stillFalling) active.push_back(&s);
                }
                if (!active.empty()) {
                    const double w =
                        -(1.0 - sp.regimeBearCashPct) / active.size();
                    for (const std::string* s : active) m_targetWeights[*s] = w;
                }
                return; // remainder stays in plain cash
            }
            std::vector<const std::string*> qualified;
            for (const std::string& h : sp.regimeSafeHavens) {
                const auto it = snaps.find(h);
                if (it != snaps.end() && it->second.hasScore &&
                    it->second.score > std::max(0.0, cashScore)) {
                    qualified.push_back(&h);
                }
            }
            if (!qualified.empty()) {
                const double w =
                    (1.0 - sp.regimeBearCashPct) / qualified.size();
                for (const std::string* h : qualified) m_targetWeights[*h] = w;
            }
            return;
        }
        const double slotWeight = 1.0 / sp.rotationTopN;
        std::vector<const RotationSnap*> passing;
        std::vector<const std::string*>  passingNames;
        int unfilled = sp.rotationTopN;
        for (const std::string& symbol : m_monthlyPicks) {
            const auto it = snaps.find(symbol);
            if (it == snaps.end()) continue;
            const bool pass =
                !sp.rotationDailyAbsFilter ||
                (it->second.hasScore && it->second.score > std::max(0.0, cashScore));
            if (pass) {
                passing.push_back(&it->second);
                passingNames.push_back(&symbol);
                --unfilled;
            }
        }

        // Risk budget for the passing picks is the same either way; inverse
        // volatility only changes how it is SPLIT: weight_i ∝ close_i/ATR_i,
        // so every slot carries roughly equal dollar volatility. Falls back
        // to equal weights if any pick lacks an ATR (warm-up edge).
        const double riskBudget = slotWeight * static_cast<double>(passing.size());
        bool invVolOk = sp.rotationInverseVol && !passing.empty();
        double invVolSum = 0.0;
        if (invVolOk) {
            for (const RotationSnap* s : passing) {
                if (s->atr <= 0.0 || s->close <= 0.0) { invVolOk = false; break; }
                invVolSum += s->close / s->atr;
            }
        }
        for (std::size_t i = 0; i < passing.size(); ++i) {
            const double w = invVolOk && invVolSum > 0.0
                                 ? riskBudget * (passing[i]->close / passing[i]->atr) /
                                       invVolSum
                                 : slotWeight;
            m_targetWeights[*passingNames[i]] += w;
        }
        if (unfilled > 0 && cashInvestable) {
            m_targetWeights[sp.cashSymbol] += slotWeight * unfilled;
        }
    }

    void reconcileRotation(double equity,
                           const std::unordered_map<std::string, RotationSnap>& snaps) {
        const StrategyParameters& sp = m_cfg.strategy;
        // Same pointer discipline as tick(): broker-owned storage, re-aimed
        // after every order instead of copied every tick.
        const std::unordered_map<std::string, Position>* positions =
            &m_broker.getPositions();

        // Closes first: anything held that is no longer a target, or whose
        // SIGN no longer matches its target (long held, short wanted, or
        // vice versa — regime flips produce these). Freeing capital before
        // opening new exposure keeps the account unleveraged mid-rotation.
        std::vector<std::string> toClose;
        for (const auto& pos : *positions) {
            const double q = pos.second.quantity;
            if (std::fabs(q) < 1.0) continue;
            const auto t = m_targetWeights.find(pos.first);
            const bool keep =
                t != m_targetWeights.end() && ((q > 0.0) == (t->second > 0.0));
            if (!keep) toClose.push_back(pos.first);
        }
        for (const std::string& symbol : toClose) {
            logTrade(symbol + ": EXIT — rotation: dropped from targets");
            if (m_broker.closePosition(symbol, "rotation: dropped from targets")) {
                m_rotationOwned.erase(symbol); // engine-side close, no cooldown
                positions = &m_broker.getPositions();
            } else {
                logError(symbol + ": rotation close FAILED.");
            }
        }

        if (m_risk.isLockedOut()) return; // exits done; no new buying today

        for (const auto& target : m_targetWeights) {
            const double w = target.second;
            const bool   isShort = w < 0.0;
            const auto held = positions->find(target.first);
            if (held != positions->end() &&
                std::fabs(held->second.quantity) >= 1.0 &&
                ((held->second.quantity > 0.0) == !isShort)) {
                continue; // already positioned in the right direction
            }
            if (m_cooldowns.count(target.first) != 0) {
                if (m_verbose)
                    logInfo(target.first + ": rotation re-entry cooldown active");
                continue; // recently stopped out — sit out the cooldown
            }
            const auto snapIt = snaps.find(target.first);
            if (snapIt == snaps.end() || snapIt->second.close <= 0.0) continue;
            // 0.5% headroom so slippage on the fill can't overdraw the slot.
            const double qty = std::floor(
                std::fabs(w) * equity * 0.995 / snapIt->second.close);
            if (qty < 1.0) {
                if (m_verbose)
                    logWarn(target.first + ": rotation slot too small for one share");
                continue;
            }
            Order o;
            o.symbol   = target.first;
            o.quantity = qty;
            o.side     = isShort ? OrderSide::SELL : OrderSide::BUY;
            o.type     = OrderType::MARKET;
            o.tif      = TimeInForce::DAY;
            // Volatility-adjusted stop: scaled to THIS asset's ATR rather
            // than a flat percentage. Mirrored ABOVE entry for shorts (a
            // buy-stop). Server-side in live trading (OTO child order);
            // simulated by the bracket model in backtests. The defensive
            // asset is exempt — stopping out of the safe harbor defeats
            // its purpose.
            if (sp.rotationAtrStopMult > 0.0 && snapIt->second.atr > 0.0 &&
                target.first != sp.cashSymbol) {
                const double dist = sp.rotationAtrStopMult * snapIt->second.atr;
                const double stop = isShort ? snapIt->second.close + dist
                                            : snapIt->second.close - dist;
                if (stop > 0.0) {
                    o.stopLossPrice = std::round(stop * 100.0) / 100.0;
                    o.tif           = TimeInForce::GTC; // the stop must outlive today
                }
            }
            logTrade(target.first + ": rotation " +
                     std::string(isShort ? "SHORT" : "BUY") + " qty=" + fmtNum(qty, 0) +
                     " (target weight " + fmtNum(w * 100.0, 0) + "%" +
                     (o.stopLossPrice > 0.0 ? ", stop " + fmtNum(o.stopLossPrice) : "") +
                     ")");
            if (m_broker.placeOrder(o)) {
                m_rotationOwned.insert(target.first);
                positions = &m_broker.getPositions();
            } else {
                logError(target.first + ": rotation order FAILED.");
            }
        }
    }

    const Config&          m_cfg;
    ExecutionBroker&       m_broker;
    const TradingStrategy& m_strategy;
    RiskManager&           m_risk;
    bool                   m_verbose;
    bool                   m_closedLogged{false};
    OptionsYieldManager    m_optionsYield; // synthetic covered-call accrual

    struct Cooldown {
        int         barsLeft{0};
        std::string lastBarTimestamp;
    };

    // Per-symbol momentum-score cache (see rotationTick). Keyed on the symbol's
    // newest bar timestamp; reused while that bar is unchanged.
    struct MomentumCache {
        std::string barTs;
        double      score{0.0};
        bool        hasScore{false};
        bool        valid{false};
    };

    std::unordered_map<std::string, TradeState> m_states;
    std::unordered_map<std::string, Cooldown>   m_cooldowns;
    std::unordered_map<std::string, MomentumCache> m_momCache; // rotation score cache
    // Per-symbol regime classifiers — persist across ticks so GOOD<->BAD
    // transition logging works. Lazily constructed; stays empty (and the whole
    // regime subsystem inert) unless strategy.regimeClassifierEnabled.
    std::unordered_map<std::string, RegimeClassifier> m_regimeClassifiers;
    long long m_regimeBarsTotal{0};
    long long m_regimeBarsGood{0};
    long long m_regimeEntriesBlocked{0};
    // Volatility-target state: trailing per-day portfolio equity marks and the
    // date of the last sample (so we record one mark per new day). Only ever
    // touched when strategy.volTargetEnabled is true.
    std::deque<double>                          m_volEquitySeries;
    std::string                                 m_lastVolSampleDate;
    // Unscaled (exposure-1.0) target share count per held trend position, set
    // at entry; mid-life trims size to floor(fullShares * exposure_now).
    std::unordered_map<std::string, double>     m_volFullShares;
    std::vector<std::string>                    m_monthlyPicks;
    std::vector<std::string>                    m_shortPicks; // bear+shorting only
    std::unordered_map<std::string, double>     m_targetWeights;
    std::string                                 m_lastRotationMonth;
    std::string                                 m_lastRotationDay;
    bool                                        m_bearRegime{false};
    // Symbols this engine bought in rotation mode. A member of this set
    // missing from broker positions = a server-side stop fill (vs. our own
    // closePosition, which erases it here first) — that distinction drives
    // the stop-fire cooldown.
    std::unordered_set<std::string>             m_rotationOwned;
};
