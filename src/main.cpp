//
// main.cpp — Wiring + the time-managed LIVE/PAPER execution loop.
//
// The per-tick trading logic lives in TradingEngine.hpp and is shared
// verbatim with the backtester (backtest_main.cpp), so backtested behavior
// is exactly what gets deployed.
//
// Safety mechanisms:
//   * Ctrl+C / SIGTERM      — graceful stop; open positions are left alone
//                             (their server-side bracket exits keep working).
//   * KILL_SWITCH file      — create a file named KILL_SWITCH in the working
//                             directory and, within one poll interval, every
//                             order is cancelled and every position
//                             liquidated at market.
//   * RiskManager drawdown  — breaching max_portfolio_drawdown_pct triggers
//                             the same liquidation automatically.
//

#include "Broker.hpp"
#include "Config.hpp"
#include "Logger.hpp"
#include "RiskDaemon.hpp"
#include "RiskManager.hpp"
#include "Strategy.hpp"
#include "TradingEngine.hpp"
#include "Types.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <ctime>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace {

std::atomic<bool> g_running{true};

void onSignal(int) {
    g_running = false; // async-signal-safe; the loop notices within ~200ms
}

constexpr const char* kKillSwitchFile = "KILL_SWITCH";

std::string todayDateString() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[16];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d", &tm);
    return buf;
}

// Emergency kill switch: cancel everything, then liquidate everything.
// Per-symbol closes first (with per-symbol logging), bulk close as backstop.
void emergencyKillSwitch(ExecutionBroker& broker) {
    logError("=== EMERGENCY KILL SWITCH ENGAGED — LIQUIDATING ALL POSITIONS ===");
    broker.cancelAllOrders();

    const auto positions = broker.getPositions();
    if (positions.empty()) {
        logInfo("Kill switch: no open positions reported.");
    }
    for (const auto& [symbol, pos] : positions) {
        logError("Kill switch: closing " + symbol + " qty=" + fmtNum(pos.quantity, 0) +
                 " uPnL=" + fmtNum(pos.unrealizedPnL));
        if (!broker.closePosition(symbol, "kill switch")) {
            logError("Kill switch: per-symbol close FAILED for " + symbol +
                     " — relying on bulk close-all.");
        }
    }
    broker.closeAllPositions();
    logError("=== KILL SWITCH COMPLETE — verify flat in the broker dashboard ===");
}

} // namespace

int main(int argc, char* argv[]) {
    try {
        const std::string configPath = argc > 1 ? argv[1] : "config.json";
        const Config cfg = Config::loadFromFile(configPath);

        std::filesystem::create_directories("logs");
        Logger::instance().open("logs/quantbot_" + todayDateString() + ".log");

        if (std::filesystem::exists(kKillSwitchFile)) {
            logError("Refusing to start: KILL_SWITCH file present. Delete '" +
                     std::string(kKillSwitchFile) + "' to allow startup.");
            return 1;
        }

        std::signal(SIGINT, onSignal);
        std::signal(SIGTERM, onSignal);

        logInfo("========================================================");
        logInfo("QuantBot starting | mode=" + std::string(toString(cfg.mode)) +
                " | env=" + (cfg.isLive ? "LIVE" : "PAPER") +
                " | symbols=" + std::to_string(cfg.symbols.size()) +
                " | tick=" + std::to_string(cfg.pollIntervalSeconds) + "s" +
                " | timeframe=" + cfg.strategy.barTimeframe);
        logInfo("========================================================");

        const std::unique_ptr<ExecutionBroker> broker = makeBroker(cfg);
        const TradingStrategy strategy(cfg);
        RiskManager risk(cfg);
        TradingEngine engine(cfg, *broker, strategy, risk, /*verbose=*/true);

        // Serializes broker access between this loop and the RiskDaemon:
        // both take it around their whole pass, so the daemon can never
        // re-bracket a position the engine is mid-way through closing.
        std::mutex brokerMutex;
        RiskDaemon daemon(*broker, cfg, brokerMutex);
        if (cfg.riskDaemon.enabled) daemon.start();

        const auto interval = std::chrono::seconds(cfg.pollIntervalSeconds);
        while (g_running) {
            const auto nextTick = std::chrono::steady_clock::now() + interval;
            try {
                const std::lock_guard<std::mutex> lock(brokerMutex);
                if (std::filesystem::exists(kKillSwitchFile)) {
                    logError("KILL_SWITCH file detected.");
                    emergencyKillSwitch(*broker);
                    break;
                }
                if (engine.tick(todayDateString()) == TickStatus::LIQUIDATE) {
                    emergencyKillSwitch(*broker);
                    break;
                }
            } catch (const std::exception& e) {
                // One bad tick (parse error, transient outage) must never
                // take down an unattended bot.
                logError(std::string("Tick failed: ") + e.what());
            }
            while (g_running && std::chrono::steady_clock::now() < nextTick) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
        }

        daemon.stop(); // joins the reconciliation thread before teardown
        logInfo("Shutdown requested — exiting. Open positions remain protected "
                "by their server-side bracket orders.");
        return 0;
    } catch (const std::exception& e) {
        logError(std::string("FATAL: ") + e.what());
        return 1;
    }
}
