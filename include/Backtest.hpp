#pragma once
//
// Backtest.hpp — Historical simulation through the real trading pipeline.
//
// BacktestBroker implements the same ExecutionBroker interface the live bot
// uses, so TradingEngine/TradingStrategy/RiskManager run UNCHANGED against
// replayed bars. No HTTP, no OpenSSL — backtests run fully offline.
//
// Fill model (deliberately conservative, no lookahead):
//   * Orders queued during bar t fill at bar t+1's OPEN, plus slippage.
//   * Bracket stop-loss: triggers when bar.low <= stop; fills at the stop
//     (or at the open if the bar gapped through it), minus slippage.
//   * Bracket take-profit (limit): fills at the limit price or better,
//     no slippage. If stop and TP are both touched in one bar, the stop
//     wins — the pessimistic assumption.
//   * Bracket legs are treated as GTC (no DAY-expiry simulation).
//
// Limitations to keep in mind when reading results: bar-level simulation
// can't see intra-bar order of highs/lows, assumes full fills at the touch,
// and knows nothing about queue position or liquidity.
//

#include "Broker.hpp"
#include "Config.hpp"
#include "Types.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct TradeRecord {
    std::string symbol;
    std::string entryTime;
    std::string exitTime;
    double      qty{0.0};
    double      entryPrice{0.0};
    double      exitPrice{0.0};
    double      pnl{0.0};       // net of commissions on both legs
    std::string exitReason;
};

struct EquityPoint {
    std::string timestamp;
    double      equity{0.0};
};

struct BacktestMetrics {
    double initialEquity{0.0};
    double finalEquity{0.0};
    double totalReturnPct{0.0};
    double maxDrawdownPct{0.0};
    double sharpe{0.0};         // annualized, from per-bar equity-curve returns
    // Per-TRADE Sharpe: each closed trade's return is (exit/entry - 1) signed by
    // direction; annualized by sqrt(252 / avgHoldingDays). For a swing system
    // that holds positions many days, the bar-level number above inflates the
    // observation count (≈8,400 bars vs a few hundred trades) and therefore
    // overstates risk-adjusted quality; this is the more honest figure. Kept
    // ALONGSIDE the bar-level Sharpe, which remains the sweep's ranking key so
    // prior sweep/walk-forward numbers stay comparable.
    double perTradeSharpe{0.0};
    double avgHoldingDays{0.0}; // mean calendar days entry->exit across trades
    int    numTrades{0};
    int    wins{0};
    int    losses{0};
    double winRatePct{0.0};
    double profitFactor{0.0};   // negative value means "infinite" (no losses)
    double avgWin{0.0};
    double avgLoss{0.0};
    double expectancy{0.0};     // mean PnL per trade
    double totalOptionsIncome{0.0};   // NET synthetic covered-call cash (prem - forfeits)
    double optionsGrossPremium{0.0};  // gross premium collected
    double optionsForfeited{0.0};     // upside-cap forfeits (assignment losses)
    int    optionItmCycles{0};        // monthly cycles that finished ITM
    int    optionCyclesTotal{0};      // monthly cycles settled
    // Regime classifier telemetry (0 unless the classifier ran). Set by runOne
    // from the engine, not by computeMetrics (which has no engine handle).
    long long regimeBarsTotal{0};     // per-symbol-bar classifications
    long long regimeBarsGood{0};      // of which classified "good regime"
    long long regimeEntriesBlocked{0};// would-be entries the filter suppressed
    long concChecks{0};               // ticks with an open book (concentration denom)
    long concWarns{0};                // of which a sector exceeded 40% notional
};

// Immutable, shareable market data: sorted per-symbol series plus the merged
// trading timeline, built ONCE and shared read-only across any number of
// concurrent BacktestBroker instances (each broker keeps only its own
// cursors/positions). This is what makes the parallel sweep contention-free:
// the big data is const and shared; all mutable state is per-thread.
struct PreparedData {
    std::unordered_map<std::string, std::vector<Bar>> series; // sorted asc
    std::vector<std::string> timeline; // sorted union of all timestamps
    // Optional rotation fast path: atrSeries[sym][i] is the WINDOWED Wilder
    // ATR — exactly what inc::WilderATR(atrPeriod) yields after consuming
    // the trailing atrWindow bars of series[sym] ending at index i (the same
    // view getHistoricalBars returns), 0.0 while not yet valid. Windowed,
    // not full-history, on purpose: the seed decay makes the two differ
    // slightly, and matching the engine's windowed recompute keeps backtest
    // results bit-identical to what they were when recomputed per tick.
    // Empty map / zero fields = not precomputed.
    std::unordered_map<std::string, std::vector<double>> atrSeries;
    int atrPeriod{0};
    int atrWindow{0};
};

// When atrPeriod and atrWindow are both > 0, also precomputes each symbol's
// windowed ATR series (see PreparedData::atrSeries) once, so every broker
// sharing this data can serve precomputedAtr() lookups instead of letting
// the engine recompute the window per tick.
std::shared_ptr<const PreparedData>
prepareData(std::unordered_map<std::string, std::vector<Bar>> raw,
            int atrPeriod = 0, int atrWindow = 0);

// Civil-date arithmetic on ISO dates ("2004-03-01" + 365 -> "2005-03-01").
std::string addDaysToDate(const std::string& isoDate, int days);

// Date-bounded copy of prepared data (inclusive, YYYY-MM-DD prefixes).
// Walk-forward validation runs every in-sample and out-of-sample block
// through the IDENTICAL engine on one of these slices.
std::shared_ptr<const PreparedData> sliceData(const PreparedData& full,
                                              const std::string& fromDate,
                                              const std::string& toDate);

// CSV format: timestamp,open,high,low,close,volume — one bar per line,
// ISO-8601 timestamps (YYYY-MM-DD... prefix required), optional header row.
std::vector<Bar> loadBarsFromCsv(const std::string& path);

// Binary bar cache ("QBARS1"): packed column arrays with epoch-day
// timestamps — ~10x faster to load than CSV, no parsing ambiguity, and the
// on-disk layout is mmap-compatible (header + contiguous arrays). Written
// by the cachegen tool; endianness is native (same-machine cache).
void writeBarsCache(const std::string& path, const std::vector<Bar>& bars);
std::vector<Bar> loadBarsFromCache(const std::string& path);

// Regime-switching GBM series with session-aware timestamps. For validating
// the pipeline end-to-end — synthetic results say NOTHING about real edge.
std::vector<Bar> generateSyntheticBars(const std::string& symbol,
                                       int count,
                                       const std::string& timeframe,
                                       unsigned seed);

double barsPerYearFor(const std::string& timeframe);

BacktestMetrics computeMetrics(const std::vector<EquityPoint>& equityCurve,
                               const std::vector<TradeRecord>& trades,
                               double barsPerYear);

void writeTradesCsv(const std::string& path, const std::vector<TradeRecord>& trades);
void writeEquityCsv(const std::string& path, const std::vector<EquityPoint>& curve);

class BacktestBroker final : public ExecutionBroker {
public:
    // Preferred: share immutable prepared data across many brokers/threads.
    BacktestBroker(BacktestSettings settings,
                   std::shared_ptr<const PreparedData> data);

    // Convenience: single-use data (prepares it internally).
    BacktestBroker(BacktestSettings settings,
                   std::unordered_map<std::string, std::vector<Bar>> data);

    // --- ExecutionBroker interface (what the TradingEngine talks to) ---
    // The session clock always reads "open": supplied bars are session bars
    // already, and EOD-flatten simulation is out of scope for bar replay.
    MarketClock getMarketClock() override { return {true, 86400, true}; }
    double getAccountEquity() override;
    // Rebuilt lazily from m_lots only after a fill/exit mutates them (a few
    // node allocations per TRADE, none per tick). Deliberate contract change:
    // quantity and avgEntryPrice are authoritative; the price-mark fields
    // (currentPrice/marketValue/unrealizedPnL) are as-of-entry, because
    // nothing in the simulated pipeline consumes per-tick marks and
    // remarking them was pure per-tick allocation churn. Equity always comes
    // from getAccountEquity(), which marks to market correctly.
    const std::unordered_map<std::string, Position>& getPositions() override;
    bool placeOrder(const Order& order) override;
    // Zero-copy: a view straight into the shared immutable series.
    BarView getHistoricalBars(const std::string& symbol,
                              const std::string& timeframe,
                              int limit) override;
    // Serves PreparedData::atrSeries at the symbol's cursor when the
    // requested (period, window) match what prepareData baked in.
    double precomputedAtr(const std::string& symbol, int period,
                          int window) override;
    bool closePosition(const std::string& symbol,
                       const std::string& reason = "") override;
    bool closeAllPositions() override;
    bool cancelAllOrders() override;
    // Credits synthetic covered-call premium to cash and tallies it separately
    // so the options "alpha" can be reported apart from price-action PnL.
    void accrueExternalIncome(double amount) override;
    double optionsIncome() const { return m_optionsIncome; }
    std::string name() const override { return "BacktestBroker"; }

    // --- Simulation driver (what backtest_main talks to) ---
    // Steps to the next timestamp: fills pending orders at the new bar's
    // open, processes bracket exits, records the equity curve.
    // Returns false when the timeline is exhausted.
    bool advance();
    std::string currentDate() const; // YYYY-MM-DD of the current step
    // Closes anything still open at the final bar ("end-of-data").
    void finalize();

    const std::vector<TradeRecord>& trades() const { return m_trades; }
    const std::vector<EquityPoint>& equityCurve() const { return m_equity; }
    std::size_t totalSteps() const { return m_data ? m_data->timeline.size() : 0; }

private:
    // Bars are sorted and the merged timeline is the sorted union of every
    // series' timestamps, so each cursor advances by simple comparison
    // against the current step — a sorted-merge join, no hash lookups. The
    // bars themselves live in the shared immutable PreparedData; only the
    // cursor belongs to this broker instance.
    struct SymbolSeries {
        const std::vector<Bar>* bars{nullptr}; // borrowed from PreparedData
        std::ptrdiff_t cur{-1}; // index of the latest bar at/before current step
    };
    struct OpenLot {
        double      qty{0.0};        // current (signed) shares; shrinks on trims
        double      entryPrice{0.0};
        std::string entryTime;
        double      stopPrice{0.0};
        double      tpPrice{0.0};
        // Partial-trim support: the ORIGINAL entry size (never mutated) lets a
        // partial close allocate the single entry flat-fee by share fraction
        // (q/entryQty); cumulative realized PnL accrues across trims for audit.
        double      entryQty{0.0};   // |shares| at entry, fixed for the lot's life
        double      realizedPnl{0.0};// sum of slice PnLs closed so far
    };
    struct PendingOrder {
        Order       order;
        bool        isClose{false};
        std::string reason;
    };

    void   executeFill(const PendingOrder& p, const Bar& bar);
    bool   processBracket(const std::string& symbol, const OpenLot& lot, const Bar& bar);
    // Records the close of `closeQtySigned` shares (same sign as the lot) at
    // exitPrice. For a full close pass lot.qty; for a partial trim pass the
    // (signed) slice. PnL is computed per-slice from the price difference so
    // multiple trims sum exactly (no float drift); the single entry flat-fee
    // is allocated by share fraction (|slice| / lot.entryQty).
    void   recordExit(const std::string& symbol, const OpenLot& lot,
                      double closeQtySigned, double exitPrice,
                      const std::string& exitTime, const std::string& reason);
    double lastClose(const std::string& symbol, double fallback) const;

    BacktestSettings m_settings;
    double           m_cash;

    std::shared_ptr<const PreparedData> m_data; // keepalive for the views
    std::unordered_map<std::string, SymbolSeries> m_series;
    std::size_t              m_step{0};
    bool                     m_started{false};

    std::unordered_map<std::string, OpenLot>      m_lots;
    std::unordered_map<std::string, PendingOrder> m_pending; // one per symbol
    std::vector<TradeRecord> m_trades;
    std::vector<EquityPoint> m_equity;

    // getPositions() cache: valid while m_posDirty is false. Every code path
    // that mutates m_lots must set m_posDirty (executeFill, the bracket-exit
    // sweep in advance(), finalize()).
    std::unordered_map<std::string, Position> m_posCache;
    bool m_posDirty{true};

    double m_optionsIncome{0.0}; // cumulative synthetic covered-call premium
};
