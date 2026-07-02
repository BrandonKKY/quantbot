#pragma once
//
// Broker.hpp — Polymorphic execution layer.
//
//   ExecutionBroker (abstract)
//        └── AlpacaBrokerBase      (all REST plumbing, shared)
//              ├── PaperTradingBroker  -> https://paper-api.alpaca.markets
//              └── LiveTradingBroker   -> https://api.alpaca.markets
//
// Endpoints are modeled on the Alpaca Trading & Market Data v2 REST APIs.
// Paper and live are byte-identical protocols on different hosts, so the
// derived classes only pin the base URL (and the live one announces itself
// loudly at startup). makeBroker() is the factory keyed off config.isLive.
//
// Deliberate design choice: nothing HTTP-related (httplib, <windows.h>)
// appears in this header. All network code lives in Broker.cpp, so the rest
// of the codebase stays free of platform header pollution.
//

#include "Config.hpp"
#include "Types.hpp"

#include <ctime>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

// Market session state, modeled on Alpaca's /v2/clock.
struct MarketClock {
    bool      isOpen{false};
    long long secondsToClose{-1}; // < 0 = unknown
    bool      valid{false};       // false = fetch failed; callers fail OPEN
                                  // (a clock outage must never block exits)
};

// One open (working) order as reported by the broker — bracket exit legs
// included. Consumed by the RiskDaemon to detect positions whose server-side
// protection is missing, undersized, or about to expire (Alpaca GTC orders
// silently die 90 days after submission).
struct OpenOrderInfo {
    std::string id;
    std::string symbol;
    bool        isSell{false};
    std::string type;            // "limit", "stop", "stop_limit", ...
    double      qty{0.0};
    double      limitPrice{0.0}; // 0 = not a limit order
    double      stopPrice{0.0};  // 0 = not a stop order
    std::time_t submittedAt{-1}; // UTC epoch seconds; -1 = unknown
    std::time_t expiresAt{-1};   // UTC epoch seconds; -1 = unknown
};

class ExecutionBroker {
public:
    virtual ~ExecutionBroker() = default;

    virtual MarketClock getMarketClock() = 0;

    // Returns current account equity, or a negative value on failure
    // (callers must treat <= 0 as "skip this tick", never as real equity).
    virtual double getAccountEquity() = 0;

    // Read-only view of open positions, valid until the next call on this
    // broker. Returned by reference: the backtest engine queries this every
    // simulated tick, and returning the map by value (bucket array + one
    // node per position, copied and destroyed ~17k times per sweep job) was
    // a measured source of allocator contention across sweep threads.
    // Callers that need a stable snapshot across further broker calls
    // (RiskDaemon, kill switch) copy it explicitly at the call site.
    virtual const std::unordered_map<std::string, Position>& getPositions() = 0;

    virtual bool placeOrder(const Order& order) = 0;

    // Chronological (oldest-first) OHLCV history; empty view on failure.
    // The view is valid only until the next getHistoricalBars call on this
    // broker — consume it immediately, never retain it.
    virtual BarView getHistoricalBars(const std::string& symbol,
                                      const std::string& timeframe,
                                      int limit) = 0;

    // Backtest-only fast path: the windowed Wilder ATR(period) over the
    // trailing `window` bars ending at the symbol's current bar — exactly
    // what feeding getHistoricalBars(symbol, ..., window) through
    // inc::WilderATR(period) yields, but precomputed once into the shared
    // PreparedData instead of recomputed per sweep variant per tick.
    // Negative = unavailable (live brokers, parameter mismatch): the caller
    // must compute from its fetched window itself. 0.0 = window too short
    // for a valid ATR yet (same as the recompute's !valid() case).
    virtual double precomputedAtr(const std::string& symbol, int period,
                                  int window) {
        (void)symbol; (void)period; (void)window;
        return -1.0;
    }

    // Cancels the symbol's open orders (bracket legs included), then
    // liquidates the position at market. The reason is for audit logging
    // and trade analytics only.
    virtual bool closePosition(const std::string& symbol,
                               const std::string& reason = "") = 0;

    virtual bool closeAllPositions() = 0;
    virtual bool cancelAllOrders() = 0;

    // Credits synthetic external income (e.g. simulated covered-call premium)
    // to the account's cash for backtest accounting. No-op for live brokers:
    // real option premium arrives as real fills, never as a synthesized
    // number, so this must never fabricate cash in a live account.
    virtual void accrueExternalIncome(double /*amount*/) {}

    // --- Order-book introspection & standalone exit placement ------------
    // Live-broker concepts with safe defaults: the backtest broker manages
    // its bracket exits internally and reports no working orders, so the
    // RiskDaemon (the only consumer) is naturally inert in simulation.

    // Every working order for `symbol` (bracket legs included).
    virtual std::vector<OpenOrderInfo> getOpenOrders(const std::string& symbol) {
        (void)symbol;
        return {};
    }

    // Cancels all working orders for `symbol` WITHOUT touching the position.
    virtual bool cancelOrdersFor(const std::string& symbol) {
        (void)symbol;
        return false;
    }

    // Attaches a fresh OCO exit pair (take-profit limit + stop-loss) to an
    // EXISTING long position. Used to re-arm protection after the original
    // bracket legs expired or drifted out of sync with the position size.
    virtual bool placeExitBracket(const std::string& symbol, double qty,
                                  double stopPrice, double takeProfitPrice) {
        (void)symbol; (void)qty; (void)stopPrice; (void)takeProfitPrice;
        return false;
    }

    virtual std::string name() const = 0;
};

class AlpacaBrokerBase : public ExecutionBroker {
public:
    AlpacaBrokerBase(const Config& cfg, std::string tradingBaseUrl, std::string label);

    MarketClock getMarketClock() override;
    double getAccountEquity() override;
    const std::unordered_map<std::string, Position>& getPositions() override;
    bool placeOrder(const Order& order) override;
    BarView getHistoricalBars(const std::string& symbol,
                              const std::string& timeframe,
                              int limit) override;
    bool closePosition(const std::string& symbol,
                       const std::string& reason = "") override;
    bool closeAllPositions() override;
    bool cancelAllOrders() override;
    std::vector<OpenOrderInfo> getOpenOrders(const std::string& symbol) override;
    bool cancelOrdersFor(const std::string& symbol) override;
    bool placeExitBracket(const std::string& symbol, double qty,
                          double stopPrice, double takeProfitPrice) override;
    std::string name() const override { return m_label; }

protected:
    const Config& m_cfg;
    std::string   m_tradingUrl;
    std::string   m_label;

private:
    // Backing storage for the view returned by getHistoricalBars; reused
    // across calls (hence the view's "consume immediately" contract).
    std::vector<Bar> m_barBuffer;
    // Backing storage for getPositions(); refreshed from REST on each call.
    std::unordered_map<std::string, Position> m_positionsBuffer;
};

class PaperTradingBroker final : public AlpacaBrokerBase {
public:
    explicit PaperTradingBroker(const Config& cfg);
};

class LiveTradingBroker final : public AlpacaBrokerBase {
public:
    explicit LiveTradingBroker(const Config& cfg);
};

// Factory: the single place where config.isLive selects the environment.
std::unique_ptr<ExecutionBroker> makeBroker(const Config& cfg);
