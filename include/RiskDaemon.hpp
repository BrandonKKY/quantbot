#pragma once
//
// RiskDaemon.hpp — Defensive reconciliation worker for server-side exits.
//
// THE PROBLEM. The system's deepest safety property is that every position's
// stop-loss lives on the broker's servers, so protection survives crashes,
// reboots, and power loss. But Alpaca expires "GTC" orders 90 days after
// submission, and a trend system happily holds winners longer than that.
// When the legs expire, a position silently becomes unhedged — observed in
// the live logs as `expires_at` exactly 90 days out. Corporate actions and
// transient API failures can orphan legs the same way.
//
// THE FIX. A low-cadence background pass that cross-references open positions
// against working exit orders and repairs any divergence:
//
//   per long position:
//     no working stop leg              -> re-bracket  (orphaned position)
//     stop qty != position qty         -> re-bracket  (partial-fill drift)
//     legs expire within renew window  -> re-bracket  (proactive rotation)
//     market gapped through stop / TP  -> close at market (the exit the
//                                         server would have given us)
//
// Re-bracket = cancel the symbol's working orders, then submit a fresh OCO
// (take-profit limit + stop-loss) sized to the CURRENT position. Existing
// leg prices are preserved exactly when present — renewal must not move the
// stop. Only a fully orphaned position derives fresh prices, conservatively,
// from the average entry via the configured stop_loss_pct / take_profit_pct
// (an existential backstop does not need to be optimal, it needs to exist).
//
// CONCURRENCY — why a mutex and not "lock-free". The daemon's unit of work
// is a chain of REST calls measured in hundreds of milliseconds, fired once
// per ~30 minutes; the engine ticks once per 15 minutes. Contention is a few
// blocked milliseconds per hour, and what must be excluded is not a data
// race on a word of memory but an ORDERING race on broker state (engine
// closing a position while the daemon re-brackets it). The correct tool for
// mutual exclusion over multi-call critical sections is a mutex; atomics
// would protect the wrong thing. The shared mutex serializes the engine's
// tick and the daemon's pass; neither holds it while sleeping.
//
// KNOWN WINDOW, stated honestly: between cancelOrdersFor() and a FAILED
// placeExitBracket() the position is unprotected until the next pass (and
// the engine's software exits still apply). The submission is retried once
// with refreshed position state, and every subsequent pass retries again.
// This window is seconds long, occurs only on an API failure, and replaces
// a status quo where expired protection stayed silently absent FOREVER.
//

#include "Broker.hpp"
#include "Config.hpp"
#include "Logger.hpp"
#include "Types.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <ctime>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class RiskDaemon {
public:
    struct PassStats {
        int checked{0};    // long positions examined
        int healthy{0};    // fully protected, nothing to do
        int rebracketed{0};// fresh OCO submitted (orphan/drift/expiry)
        int enforced{0};   // gapped stop/TP -> closed at market
        int failures{0};   // repairs that did not stick this pass
    };

    // `brokerMutex` is the same mutex main() holds around engine.tick();
    // every broker call the daemon makes happens under it.
    RiskDaemon(ExecutionBroker& broker, const Config& cfg, std::mutex& brokerMutex)
        : m_broker(broker), m_cfg(cfg), m_brokerMutex(brokerMutex) {}

    ~RiskDaemon() { stop(); }

    RiskDaemon(const RiskDaemon&)            = delete;
    RiskDaemon& operator=(const RiskDaemon&) = delete;

    void start() {
        if (m_thread.joinable()) return;
        m_stop = false;
        m_thread = std::thread([this] { threadMain(); });
        logInfo("RiskDaemon: started (interval=" +
                std::to_string(m_cfg.riskDaemon.checkIntervalMinutes) +
                "min, renew brackets within " +
                std::to_string(m_cfg.riskDaemon.renewBeforeDays) +
                " days of GTC expiry)");
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lk(m_cvMutex);
            if (m_stop.exchange(true)) return;
        }
        m_cv.notify_all();
        if (m_thread.joinable()) m_thread.join();
        logInfo("RiskDaemon: stopped.");
    }

    // One full reconciliation pass. Public so it can be invoked synchronously
    // (tests, a future --reconcile-now CLI flag) as well as from the thread.
    PassStats runOnce() {
        logInfo("RiskDaemon: pass starting (acquiring broker lock)");
        std::lock_guard<std::mutex> lk(m_brokerMutex);
        logInfo("RiskDaemon: broker lock acquired");
        PassStats st;

        const auto positions = m_broker.getPositions();
        const std::time_t now = std::time(nullptr);

        for (const auto& [symbol, pos] : positions) {
            if (pos.quantity < 1.0) continue; // long-only system; dust ignored
            ++st.checked;
            reconcileOne(symbol, pos, now, st);
        }

        logInfo("RiskDaemon: pass complete — checked=" + std::to_string(st.checked) +
                " healthy=" + std::to_string(st.healthy) +
                " rebracketed=" + std::to_string(st.rebracketed) +
                " enforced=" + std::to_string(st.enforced) +
                " failures=" + std::to_string(st.failures));
        return st;
    }

private:
    // What the working orders say about one position's protection.
    struct Protection {
        double      stopQty{0.0};   // total qty covered by sell stop legs
        double      stopPrice{0.0}; // from the largest stop leg
        double      tpPrice{0.0};   // from the largest sell limit leg
        std::time_t soonestExpiry{-1};
        std::time_t oldestSubmit{-1};
    };

    static constexpr long long kSecPerDay      = 86400;
    static constexpr int       kGtcLifetimeDays = 90; // Alpaca's GTC ceiling

    void threadMain() {
        // Short initial delay so the startup tick (which may rebuild trade
        // state) completes before the first reconciliation pass.
        if (interruptibleSleep(std::chrono::seconds(15))) return;
        for (;;) {
            try {
                runOnce();
            } catch (const std::exception& e) {
                // The daemon must never die quietly: it IS the safety net.
                logError(std::string("RiskDaemon: pass threw: ") + e.what());
            }
            if (interruptibleSleep(std::chrono::minutes(
                    m_cfg.riskDaemon.checkIntervalMinutes))) {
                return;
            }
        }
    }

    // True = stop requested; wakes immediately on stop() instead of dozing
    // out the interval (keeps Ctrl+C shutdown prompt).
    template <typename Duration>
    bool interruptibleSleep(Duration d) {
        std::unique_lock<std::mutex> lk(m_cvMutex);
        return m_cv.wait_for(lk, d, [this] { return m_stop.load(); });
    }

    void reconcileOne(const std::string& symbol, const Position& pos,
                      std::time_t now, PassStats& st) {
        const Protection p = surveyProtection(symbol);

        const bool hasStop  = p.stopQty > 0.0;
        const bool qtySync  = std::fabs(p.stopQty - pos.quantity) < 0.5;
        const bool expiring = isExpiring(p, now);

        if (hasStop && qtySync && !expiring) {
            ++st.healthy;
            return;
        }

        // --- Decide target exit prices --------------------------------
        // Preserve existing leg prices exactly (renewal must not move the
        // stop); derive from entry only when fully orphaned.
        double sl = p.stopPrice;
        double tp = p.tpPrice;
        if (sl <= 0.0) sl = round2(pos.avgEntryPrice * (1.0 - m_cfg.risk.stopLossPct));
        if (tp <= 0.0) tp = round2(pos.avgEntryPrice * (1.0 + m_cfg.risk.takeProfitPct));

        const char* why = !hasStop ? "no working stop leg (orphaned)"
                          : !qtySync ? "stop qty out of sync with position"
                                     : "GTC legs inside the renewal window";
        logWarn("RiskDaemon: " + symbol + " needs repair — " + why +
                " (pos qty=" + fmtNum(pos.quantity, 0) +
                ", stop qty=" + fmtNum(p.stopQty, 0) +
                ", SL=" + fmtNum(sl) + ", TP=" + fmtNum(tp) + ")");

        // --- Gap enforcement -------------------------------------------
        // If price already gapped through either exit while protection was
        // down, submitting that exit now would be wrong (a sell limit below
        // market fills immediately; a sell stop above market is rejected).
        // The position gets the exit the server-side leg would have given
        // it: a market close.
        const double px = pos.currentPrice;
        if (px > 0.0 && px <= sl) {
            logError("RiskDaemon: " + symbol + " is BELOW its stop (" +
                     fmtNum(px) + " <= " + fmtNum(sl) +
                     ") with protection down — enforcing stop at market.");
            if (m_broker.closePosition(symbol, "RiskDaemon: stop enforcement"))
                ++st.enforced;
            else
                ++st.failures;
            return;
        }
        if (px > 0.0 && px >= tp) {
            logTrade("RiskDaemon: " + symbol + " is above its take-profit (" +
                     fmtNum(px) + " >= " + fmtNum(tp) +
                     ") with protection down — realizing it at market.");
            if (m_broker.closePosition(symbol, "RiskDaemon: take-profit enforcement"))
                ++st.enforced;
            else
                ++st.failures;
            return;
        }

        // --- Re-bracket -------------------------------------------------
        if (!m_broker.cancelOrdersFor(symbol)) {
            logError("RiskDaemon: " + symbol +
                     " — could not clear working orders; deferring repair to "
                     "the next pass (old legs left untouched).");
            ++st.failures;
            return;
        }

        double qty = std::floor(pos.quantity);
        if (m_broker.placeExitBracket(symbol, qty, sl, tp)) {
            ++st.rebracketed;
            return;
        }

        // One retry with refreshed state: a leg may have filled between the
        // snapshot and the cancel, changing (or flattening) the position.
        const auto fresh = m_broker.getPositions();
        const auto it = fresh.find(symbol);
        if (it == fresh.end() || it->second.quantity < 1.0) {
            logInfo("RiskDaemon: " + symbol +
                    " position vanished mid-repair (a leg filled) — done.");
            return;
        }
        qty = std::floor(it->second.quantity);
        if (m_broker.placeExitBracket(symbol, qty, sl, tp)) {
            ++st.rebracketed;
            return;
        }
        logError("RiskDaemon: " + symbol + " RE-BRACKET FAILED TWICE — "
                 "position is unprotected until the next pass (" +
                 std::to_string(m_cfg.riskDaemon.checkIntervalMinutes) +
                 " min). Software exits remain active.");
        ++st.failures;
    }

    Protection surveyProtection(const std::string& symbol) {
        Protection p;
        double bestStopQty = 0.0, bestTpQty = 0.0;
        for (const OpenOrderInfo& o : m_broker.getOpenOrders(symbol)) {
            if (!o.isSell) continue; // the entry order itself, if still open
            const bool isStop  = o.type == "stop" || o.type == "stop_limit";
            const bool isLimit = o.type == "limit";
            if (isStop) {
                p.stopQty += o.qty;
                if (o.qty > bestStopQty && o.stopPrice > 0.0) {
                    bestStopQty = o.qty;
                    p.stopPrice = o.stopPrice;
                }
            } else if (isLimit && o.qty > bestTpQty && o.limitPrice > 0.0) {
                bestTpQty = o.qty;
                p.tpPrice = o.limitPrice;
            }
            if (o.expiresAt > 0 &&
                (p.soonestExpiry < 0 || o.expiresAt < p.soonestExpiry)) {
                p.soonestExpiry = o.expiresAt;
            }
            if (o.submittedAt > 0 &&
                (p.oldestSubmit < 0 || o.submittedAt < p.oldestSubmit)) {
                p.oldestSubmit = o.submittedAt;
            }
        }
        return p;
    }

    bool isExpiring(const Protection& p, std::time_t now) const {
        const long long renewSec =
            static_cast<long long>(m_cfg.riskDaemon.renewBeforeDays) * kSecPerDay;
        if (p.soonestExpiry > 0) {
            return p.soonestExpiry - now <= renewSec;
        }
        if (p.oldestSubmit > 0) {
            // Broker omitted expires_at: fall back to age vs the documented
            // 90-day GTC lifetime.
            const long long age = now - p.oldestSubmit;
            return age >= (kGtcLifetimeDays * kSecPerDay - renewSec);
        }
        // Neither timestamp available — do not churn orders on no evidence.
        return false;
    }

    static double round2(double v) { return std::round(v * 100.0) / 100.0; }

    ExecutionBroker& m_broker;
    const Config&    m_cfg;
    std::mutex&      m_brokerMutex; // shared with the engine tick in main()

    std::thread             m_thread;
    std::atomic<bool>       m_stop{false};
    std::mutex              m_cvMutex;
    std::condition_variable m_cv;
};
