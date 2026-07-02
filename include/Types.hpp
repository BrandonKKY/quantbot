#pragma once
//
// Types.hpp — Plain data types shared across every module.
// Deliberately dependency-free: only the C++ standard library.
//

#include <cstdint>
#include <iomanip>
#include <sstream>
#include <string>

// ---------------------------------------------------------------------------
// Strategy output. The strategy NEVER talks to the broker directly; it only
// emits one of these, and the RiskManager decides what (if anything) to do.
// ---------------------------------------------------------------------------
enum class Signal      : std::uint8_t{ BUY, SELL, HOLD };

enum class OrderSide   : std::uint8_t{ BUY, SELL };
enum class OrderType   : std::uint8_t{ MARKET, LIMIT };
enum class TimeInForce : std::uint8_t{ DAY, GTC };

// One OHLCV candle, the atomic unit of market data fed to the strategy.
struct Bar {
    std::string   timestamp;   // ISO-8601, as returned by the data API
    double        open{0.0};
    double        high{0.0};
    double        low{0.0};
    double        close{0.0};
    std::uint64_t volume{0};
};

// Non-owning, read-only window over a contiguous run of bars (a C++17-era
// span). This is what brokers hand to strategies: the backtest broker
// returns views straight into its immutable series (zero copies in the
// simulation hot path); the live broker returns a view over an internal
// buffer that is valid only until its next getHistoricalBars call — no
// caller retains views across calls.
struct BarView {
    const Bar*  ptr{nullptr};
    std::size_t count{0};

    bool        empty() const { return count == 0; }
    std::size_t size() const { return count; }
    const Bar&  operator[](std::size_t i) const { return ptr[i]; }
    const Bar&  back() const { return ptr[count - 1]; }
    const Bar*  begin() const { return ptr; }
    const Bar*  end() const { return ptr + count; }
};

// A fully-specified order request handed to the ExecutionBroker.
// If both stopLossPrice and takeProfitPrice are set on a BUY, the broker
// submits a bracket order so the exits live server-side (they keep working
// even if this process dies — a key safety property for low-maintenance bots).
struct Order {
    std::string symbol;
    double      quantity{0.0};
    OrderSide   side{OrderSide::BUY};
    OrderType   type{OrderType::MARKET};
    TimeInForce tif{TimeInForce::DAY};
    double      limitPrice{0.0};      // only used when type == LIMIT
    double      stopLossPrice{0.0};   // bracket leg, 0 = none
    double      takeProfitPrice{0.0}; // bracket leg, 0 = none
};

// Bot-side state for one open trade, used by the exit logic (trailing stop /
// time stop). Rebuilt approximately from broker data after a restart.
struct TradeState {
    double      entryPrice{0.0};
    double      highestClose{0.0}; // peak close since entry (trail anchor)
    int         barsHeld{0};
    std::string lastBarTimestamp;  // guards against double-counting a bar
                                   // when the poll interval < bar timeframe
};

// An open position as reported by the broker.
struct Position {
    std::string symbol;
    double      quantity{0.0};       // negative = short
    double      avgEntryPrice{0.0};
    double      currentPrice{0.0};
    double      marketValue{0.0};
    double      unrealizedPnL{0.0};
};

inline const char* toString(Signal s) {
    switch (s) {
        case Signal::BUY:  return "BUY";
        case Signal::SELL: return "SELL";
        default:           return "HOLD";
    }
}

inline const char* toString(OrderSide s) {
    return s == OrderSide::BUY ? "buy" : "sell";
}

// Fixed-precision number formatting for logs and API payloads.
inline std::string fmtNum(double v, int precision = 2) {
    std::ostringstream os;
    os << std::fixed << std::setprecision(precision) << v;
    return os.str();
}
