#pragma once
//
// RiskManager.hpp — The gatekeeper. No order reaches the broker without
// passing through evaluate(), and the manager can only ever REDUCE what the
// strategy asked for, never amplify it.
//
// Three independent layers of defense:
//   1. Per-trade:   volatility-based sizing — risk a fixed fraction of equity
//                   per trade, where the ATR-derived stop defines the risk.
//   2. Per-day:     daily circuit breaker — once equity drops max_daily_loss_pct
//                   below the day's starting equity, no new entries until the
//                   next trading day.
//   3. Per-account: portfolio drawdown — once equity drops
//                   max_portfolio_drawdown_pct below the session high-water
//                   mark, flag a full liquidation (main fires the kill switch).
//
// Position sizing math:
//   stopDistance = clamp(atrStopMultiplier * ATR,  0.1% * price,  stopLossPct * price)
//   qty          = floor( min( equity * riskPerTradePct / stopDistance,
//                              equity * maxCapitalPerTradePct / price ) )
// The first term holds dollar-risk constant across volatility regimes
// (volatile asset -> wider stop -> fewer shares); the second caps notional
// concentration in any single name.
//

#include "Config.hpp"
#include "Logger.hpp"
#include "Strategy.hpp"
#include "Types.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <unordered_map>

struct RiskDecision {
    bool        approved{false};
    bool        isExit{false}; // true => close the existing position instead of
                               // sending a new order (unwinds bracket legs too)
    Order       order{};
    std::string reason;
};

class RiskManager {
public:
    explicit RiskManager(const Config& cfg) : m_cfg(cfg) {}

    // Call once per tick, before evaluating any symbol.
    // Maintains the day anchor, the high-water mark, and both breakers.
    void onTick(double equity, const std::string& dateYYYYMMDD) {
        if (dateYYYYMMDD != m_currentDate) {
            m_currentDate    = dateYYYYMMDD;
            m_dayStartEquity = equity;
            m_dailyLockout   = false;
            // Guarded: this fires once per TRADING DAY, which in a backtest
            // means ~8,400 times per job — building the message (fmtNum's
            // ostringstream plus concatenations) when no sink would print it
            // was a measured slice of the sweep's allocator contention.
            if (Logger::instance().enabled(LogLevel::Info)) {
                logInfo("RiskManager: new trading day " + dateYYYYMMDD +
                        ", day-start equity = " + fmtNum(equity));
            }
        }
        m_highWaterMark = std::max(m_highWaterMark, equity);

        if (!m_dailyLockout && m_dayStartEquity > 0.0) {
            const double dayPnLPct = (equity - m_dayStartEquity) / m_dayStartEquity;
            if (dayPnLPct <= -m_cfg.risk.maxDailyLossPct) {
                m_dailyLockout = true;
                logError("RiskManager: DAILY CIRCUIT BREAKER ENGAGED — day PnL " +
                         fmtNum(dayPnLPct * 100.0) + "% breached -" +
                         fmtNum(m_cfg.risk.maxDailyLossPct * 100.0) +
                         "%. No new entries until the next trading day.");
            }
        }

        if (!m_liquidateAll && m_highWaterMark > 0.0) {
            const double drawdown = (m_highWaterMark - equity) / m_highWaterMark;
            if (drawdown >= m_cfg.risk.maxPortfolioDrawdownPct) {
                m_liquidateAll = true;
                logError("RiskManager: MAX PORTFOLIO DRAWDOWN BREACHED (" +
                         fmtNum(drawdown * 100.0) + "% from high-water mark " +
                         fmtNum(m_highWaterMark) + ") — requesting full liquidation.");
            }
        }
    }

    bool isLockedOut()        const { return m_dailyLockout; }
    bool shouldLiquidateAll() const { return m_liquidateAll; }

    // Coarse asset class for the concentration monitor. Static, allocation-free
    // after first call. Unknown symbols map to "OTHER".
    static const std::string& sectorOf(const std::string& sym) {
        static const std::unordered_map<std::string, std::string> m = {
            {"XLK","EQUITY_SECTOR"},{"XLV","EQUITY_SECTOR"},{"XLF","EQUITY_SECTOR"},
            {"XLY","EQUITY_SECTOR"},{"XLP","EQUITY_SECTOR"},{"XLE","EQUITY_SECTOR"},
            {"XLI","EQUITY_SECTOR"},{"XLB","EQUITY_SECTOR"},{"XLU","EQUITY_SECTOR"},
            {"XLRE","EQUITY_SECTOR"},{"XLC","EQUITY_SECTOR"},
            {"SPY","EQUITY_BROAD"},{"QQQ","EQUITY_BROAD"},{"IWM","EQUITY_BROAD"},
            {"MDY","EQUITY_BROAD"},{"IJH","EQUITY_BROAD"},{"IWB","EQUITY_BROAD"},
            {"EFA","INTL"},{"EEM","INTL"},{"VEU","INTL"},
            {"GLD","ALTERNATIVES"},{"SLV","ALTERNATIVES"},{"TLT","ALTERNATIVES"},
            {"IEF","ALTERNATIVES"},{"LQD","ALTERNATIVES"},{"HYG","ALTERNATIVES"}};
        static const std::string other = "OTHER";
        const auto it = m.find(sym);
        return it == m.end() ? other : it->second;
    }

    // Concentration MONITOR (warns, never blocks — "reduce never amplify" is
    // about sizing, and this changes no order). Once per tick with the current
    // book: if any one sector exceeds 40% of open notional, log a WARNING.
    // Counters feed the report's systematic-over-concentration red-flag check.
    void checkConcentration(const std::unordered_map<std::string, Position>& positions) {
        std::unordered_map<std::string, double> sector;
        double total = 0.0;
        for (const auto& kv : positions) {
            const double px = kv.second.currentPrice > 0.0 ? kv.second.currentPrice
                                                           : kv.second.avgEntryPrice;
            const double notional = std::fabs(kv.second.quantity) * px;
            if (notional <= 0.0) continue;
            sector[sectorOf(kv.first)] += notional;
            total += notional;
        }
        if (total <= 0.0) return;        // no book this tick — not a sample
        ++m_concChecks;
        double maxFrac = 0.0;
        const std::string* maxSec = nullptr;
        for (const auto& s : sector) {
            const double frac = s.second / total;
            if (frac > maxFrac) { maxFrac = frac; maxSec = &s.first; }
        }
        if (maxFrac > 0.40 && maxSec) {
            ++m_concWarns;
            if (Logger::instance().enabled(LogLevel::Warn))
                logWarn("RiskManager: concentration — " + *maxSec + " is " +
                        fmtNum(maxFrac * 100.0, 1) + "% of open notional (>40%)");
        }
    }
    long concentrationChecks() const   { return m_concChecks; }
    long concentrationWarnings() const { return m_concWarns; }

    // Effective stop distance per share: ATR-based, hard-capped by stopLossPct
    // of price (max tolerable loss per share) and floored at 0.1% of price so
    // a near-zero ATR can never produce an absurdly large quantity.
    double stopDistance(double price, double atr) const {
        double d = m_cfg.risk.atrStopMultiplier * atr;
        if (d <= 0.0) d = price * m_cfg.risk.stopLossPct;
        d = std::min(d, price * m_cfg.risk.stopLossPct);
        d = std::max(d, price * 0.001);
        return d;
    }

    // Whole-share quantity (brackets require integral qty on most brokers).
    double computeQuantity(double equity, double price, double atr) const {
        if (price <= 0.0 || equity <= 0.0) return 0.0;
        const double stop    = stopDistance(price, atr);
        const double riskQty = equity * m_cfg.risk.riskPerTradePct / stop;
        const double capQty  = equity * m_cfg.risk.maxCapitalPerTradePct / price;
        return std::floor(std::max(0.0, std::min(riskQty, capQty)));
    }

    // The gate. Converts an approved BUY into a bracket order (entry + server-
    // side stop-loss + take-profit) and an approved SELL into a position close.
    RiskDecision evaluate(const std::string& symbol,
                          const StrategyResult& s,
                          double equity,
                          const std::unordered_map<std::string, Position>& positions) const {
        RiskDecision d;

        if (m_liquidateAll) {
            d.reason = "liquidation mode active (max drawdown breached)";
            return d;
        }
        if (m_dailyLockout && s.signal == Signal::BUY) {
            d.reason = "daily circuit breaker engaged — entries blocked";
            return d;
        }

        const auto it      = positions.find(symbol);
        const bool hasLong = it != positions.end() && it->second.quantity > 0.0;

        if (s.signal == Signal::BUY) {
            if (hasLong) {
                d.reason = "already long " + symbol + " — duplicate entry blocked";
                return d;
            }
            if (static_cast<int>(positions.size()) >= m_cfg.risk.maxOpenPositions) {
                d.reason = "max open positions (" +
                           std::to_string(m_cfg.risk.maxOpenPositions) + ") reached";
                return d;
            }
            const double qty = computeQuantity(equity, s.lastClose, s.atr);
            if (qty < 1.0) {
                d.reason = "computed quantity < 1 share (equity/volatility too small)";
                return d;
            }

            Order o;
            o.symbol   = symbol;
            o.quantity = qty;
            o.side     = OrderSide::BUY;
            o.type     = OrderType::MARKET;
            // Swing positions are held overnight: DAY bracket legs would
            // expire at the close and leave the position unprotected.
            o.tif      = m_cfg.mode == StrategyMode::SWING_TRADING ? TimeInForce::GTC
                                                                   : TimeInForce::DAY;
            o.stopLossPrice   = round2(s.lastClose - stopDistance(s.lastClose, s.atr));
            o.takeProfitPrice = round2(s.lastClose * (1.0 + m_cfg.risk.takeProfitPct));
            if (o.stopLossPrice <= 0.0 || o.stopLossPrice >= s.lastClose ||
                o.takeProfitPrice <= s.lastClose) {
                d.reason = "degenerate bracket prices — entry blocked";
                return d;
            }

            d.approved = true;
            d.order    = o;
            d.reason   = "BUY approved: qty=" + fmtNum(qty, 0) +
                         " (risk " + fmtNum(equity * m_cfg.risk.riskPerTradePct) +
                         " over stop distance " + fmtNum(stopDistance(s.lastClose, s.atr)) +
                         "), SL=" + fmtNum(o.stopLossPrice) +
                         ", TP=" + fmtNum(o.takeProfitPrice);
            return d;
        }

        if (s.signal == Signal::SELL) {
            if (!hasLong) {
                d.reason = "no open long in " + symbol + " — short selling disabled";
                return d;
            }
            Order o;
            o.symbol   = symbol;
            o.quantity = it->second.quantity;
            o.side     = OrderSide::SELL;
            o.type     = OrderType::MARKET;

            d.approved = true;
            d.isExit   = true; // broker closes the position + cancels bracket legs
            d.order    = o;
            d.reason   = "SELL approved: closing long of " +
                         fmtNum(it->second.quantity, 0) + " " + symbol;
            return d;
        }

        d.reason = "HOLD";
        return d;
    }

private:
    static double round2(double v) { return std::round(v * 100.0) / 100.0; }

    const Config& m_cfg;
    std::string   m_currentDate;
    double        m_dayStartEquity{0.0};
    double        m_highWaterMark{0.0};
    bool          m_dailyLockout{false};
    bool          m_liquidateAll{false};
    long          m_concChecks{0};   // ticks with an open book (concentration denom)
    long          m_concWarns{0};    // of which a sector exceeded 40%
};
