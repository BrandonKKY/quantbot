//
// backtest_main.cpp — CLI host for the offline simulator.
//
// Modes:
//   backtest <config> [--data DIR] [--synthetic N] [--verbose]
//       Single run: full report + CSV artifacts (equity curve, trade list).
//
//   backtest <config> --sweep N [--seed S] [--data DIR]
//       Variant sweep ("evolutionary" search done honestly): generates N
//       randomized parameter variants around the base config, runs every one
//       through the IDENTICAL TradingEngine the live bot uses, and reports
//       multiple-testing-aware significance. The more variants you try, the
//       higher the bar each must clear — otherwise the "best" variant is just
//       the luckiest, and selecting it is curve-fitting with extra steps.
//       A sweep's product is evidence of a robust PLATEAU, never a license
//       to deploy the single top row.
//
// Needs no API keys, no network, no OpenSSL.
//

#ifdef QB_USE_MIMALLOC
// Routes EVERY operator new/delete in this executable (std::string, vector
// growth, map nodes — the per-event allocations that serialized the sweep
// threads on the Windows process heap) through mimalloc's per-thread heaps.
// Must appear in exactly one translation unit of the target.
#include <mimalloc-new-delete.h>
#endif

#include "Backtest.hpp"
#include "Config.hpp"
#include "Logger.hpp"
#include "RiskManager.hpp"
#include "Strategy.hpp"
#include "TradingEngine.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

struct RunOutcome {
    BacktestMetrics          metrics;
    std::vector<TradeRecord> trades;
    std::vector<EquityPoint> equity;
    bool                     breakerTripped{false};
};

// One complete simulation through the shared TradingEngine pipeline.
// `data` is immutable and shared — safe across concurrent runOne calls.
RunOutcome runOne(const Config& cfg,
                  std::shared_ptr<const PreparedData> data,
                  bool verbose) {
    RunOutcome out;
    BacktestBroker  broker(cfg.backtest, std::move(data));
    TradingStrategy strategy(cfg);
    RiskManager     risk(cfg);
    TradingEngine   engine(cfg, broker, strategy, risk, verbose);

    while (broker.advance()) {
        if (engine.tick(broker.currentDate()) == TickStatus::LIQUIDATE) {
            out.breakerTripped = true;
            broker.closeAllPositions();
            broker.advance(); // give queued liquidations one bar to fill
            break;
        }
    }
    broker.finalize();
    out.trades  = broker.trades();
    out.equity  = broker.equityCurve();
    out.metrics = computeMetrics(out.equity, out.trades,
                                 barsPerYearFor(cfg.strategy.barTimeframe));
    out.metrics.totalOptionsIncome  = broker.optionsIncome();
    out.metrics.optionsGrossPremium = engine.optionsYield().grossPremium();
    out.metrics.optionsForfeited    = engine.optionsYield().forfeited();
    out.metrics.optionItmCycles     = engine.optionsYield().itmCycles();
    out.metrics.optionCyclesTotal   = engine.optionsYield().cyclesSettled();
    out.metrics.regimeBarsTotal      = engine.regimeBarsTotal();
    out.metrics.regimeBarsGood       = engine.regimeBarsGood();
    out.metrics.regimeEntriesBlocked = engine.regimeEntriesBlocked();
    out.metrics.concChecks           = risk.concentrationChecks();
    out.metrics.concWarns            = risk.concentrationWarnings();
    return out;
}

double yearsOf(const RunOutcome& r, const Config& cfg) {
    const double perYear = barsPerYearFor(cfg.strategy.barTimeframe);
    return perYear > 0.0 ? r.equity.size() / perYear : 0.0;
}

double cagrOf(const RunOutcome& r, const Config& cfg) {
    const double years = yearsOf(r, cfg);
    if (years <= 0.0 || r.metrics.initialEquity <= 0.0) return 0.0;
    return std::pow(r.metrics.finalEquity / r.metrics.initialEquity, 1.0 / years) -
           1.0;
}

// Upper-tail standard normal quantile via the classic asymptotic expansion.
// Within ~0.05 of exact for alpha <= 0.05 — fine for displaying hurdles.
double upperTailZ(double alpha) {
    if (alpha >= 0.5) return 0.0;
    const double u = -2.0 * std::log(alpha);
    return std::sqrt(u) -
           (std::log(u) + std::log(2.0 * 3.14159265358979)) / (2.0 * std::sqrt(u));
}

std::unordered_map<std::string, std::vector<Bar>> loadData(const Config& cfg,
                                                           const std::string& dataDir,
                                                           const std::string& cacheDir,
                                                           int syntheticBars) {
    std::unordered_map<std::string, std::vector<Bar>> data;
    if (syntheticBars > 0) {
        std::cout << "=== SYNTHETIC DATA MODE: validates the pipeline, NOT real "
                     "edge ===\n";
        for (const auto& s : cfg.symbols) {
            data[s] =
                generateSyntheticBars(s, syntheticBars, cfg.strategy.barTimeframe, 42u);
        }
        return data;
    }
    for (const auto& s : cfg.symbols) {
        // The symbol IDENTITY stays exactly as configured ("BTC/USD") for the
        // engine, broker map keys, logs, and the live Alpaca API. Only the
        // on-disk FILE NAME is sanitized: a slash would otherwise be read as a
        // path separator (data/BTC/USD.csv). Equity tickers contain no slash,
        // so this rewrite is a no-op for them and the gates stay bit-identical.
        std::string fileStem = s;
        std::replace(fileStem.begin(), fileStem.end(), '/', '_');

        const std::string cached = cacheDir + "/" + fileStem + ".bars";
        if (std::filesystem::exists(cached)) {
            data[s] = loadBarsFromCache(cached); // binary cache, ~10x faster
            continue;
        }
        const std::string p = dataDir + "/" + fileStem + ".csv";
        if (!std::filesystem::exists(p)) {
            throw std::runtime_error(
                "no data for " + s + " (looked for " + cached + " and " + p +
                "; run cachegen, or use --synthetic N)");
        }
        data[s] = loadBarsFromCsv(p);
    }
    return data;
}

std::vector<std::string> readUniverseFile(const std::string& path) {
    std::ifstream f(path);
    if (!f) throw std::runtime_error("cannot open universe file " + path);
    std::vector<std::string> out;
    std::string line;
    while (std::getline(f, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        if (!line.empty() && line[0] != '#') out.push_back(line);
    }
    if (out.empty()) throw std::runtime_error("universe file is empty: " + path);
    return out;
}

void printSingleRunReport(const Config& cfg, const RunOutcome& r) {
    const BacktestMetrics& m = r.metrics;
    std::cout << "\n===================== BACKTEST REPORT =====================\n";
    if (!r.equity.empty()) {
        std::cout << " Period          " << r.equity.front().timestamp.substr(0, 10)
                  << " .. " << r.equity.back().timestamp.substr(0, 10) << "  ("
                  << r.equity.size() << " bars)\n";
    }
    std::cout << " Mode            " << toString(cfg.mode) << "  ["
              << cfg.strategy.barTimeframe << "]\n";
    std::cout << " Initial equity  " << fmtNum(m.initialEquity) << "\n";
    std::cout << " Final equity    " << fmtNum(m.finalEquity) << "\n";
    std::cout << " Total return    " << fmtNum(m.totalReturnPct) << " %\n";
    std::cout << " Max drawdown    " << fmtNum(m.maxDrawdownPct) << " %\n";
    std::cout << " Sharpe (bar-level) " << fmtNum(m.sharpe) << "\n";
    std::cout << " Sharpe (per-trade) " << fmtNum(m.perTradeSharpe)
              << "   (avg hold " << fmtNum(m.avgHoldingDays, 1) << " days)\n";
    std::cout << " Trades          " << m.numTrades << "  (" << m.wins << "W / "
              << m.losses << "L, win rate " << fmtNum(m.winRatePct) << " %)\n";
    if (m.profitFactor < 0.0) {
        std::cout << " Profit factor   inf (no losing trades)\n";
    } else {
        std::cout << " Profit factor   " << fmtNum(m.profitFactor) << "\n";
    }
    std::cout << " Avg win / loss  " << fmtNum(m.avgWin) << " / " << fmtNum(m.avgLoss)
              << "\n";
    std::cout << " Expectancy      " << fmtNum(m.expectancy) << " per trade\n";
    if (m.optionsGrossPremium > 0.0 || m.totalOptionsIncome != 0.0) {
        // Cap-adjusted decomposition: NET option alpha = gross premium minus
        // the monthly upside-cap forfeits; trend alpha is the rest of the gain.
        const double priceAlpha = (m.finalEquity - m.initialEquity) - m.totalOptionsIncome;
        const double itmPct = m.optionCyclesTotal > 0
            ? 100.0 * m.optionItmCycles / m.optionCyclesTotal : 0.0;
        std::cout << " Option NET alpha " << fmtNum(m.totalOptionsIncome)
                  << "  (gross " << fmtNum(m.optionsGrossPremium)
                  << " - cap forfeits " << fmtNum(m.optionsForfeited) << ")\n";
        std::cout << " Trend alpha      " << fmtNum(priceAlpha)
                  << "  (price-action P&L, ex-options)\n";
        std::cout << " Calls ITM        " << m.optionItmCycles << " / "
                  << m.optionCyclesTotal << " monthly cycles ("
                  << fmtNum(itmPct, 1) << " % capped upside)\n";
    }

    if (m.regimeBarsTotal > 0) {
        const double goodPct = 100.0 * static_cast<double>(m.regimeBarsGood) /
                               static_cast<double>(m.regimeBarsTotal);
        std::cout << " Regime          " << fmtNum(goodPct, 1)
                  << " % of symbol-bars classified GOOD ("
                  << m.regimeBarsGood << "/" << m.regimeBarsTotal << ")\n";
        std::cout << " Regime filtered " << m.regimeEntriesBlocked
                  << " would-be entries blocked by bad regime\n";
    }
    if (m.concChecks > 0) {
        const double pct = 100.0 * static_cast<double>(m.concWarns) /
                           static_cast<double>(m.concChecks);
        std::cout << " Concentration   sector >40% of notional on "
                  << m.concWarns << "/" << m.concChecks << " book-days ("
                  << fmtNum(pct, 1) << " %)\n";
    }

    std::map<std::string, std::pair<int, double>> bySymbol;
    std::map<std::string, std::pair<int, double>> byReason;
    for (const TradeRecord& t : r.trades) {
        bySymbol[t.symbol].first += 1;
        bySymbol[t.symbol].second += t.pnl;
        std::string reason = t.exitReason;
        if (reason == "signal exit") reason = "signal (EMA cross-down)";
        byReason[reason].first += 1;
        byReason[reason].second += t.pnl;
    }
    std::cout << "\n Per symbol:\n";
    for (const auto& kv : bySymbol) {
        std::cout << "   " << std::left << std::setw(8) << kv.first << std::right
                  << " trades=" << std::setw(4) << kv.second.first
                  << "  pnl=" << fmtNum(kv.second.second) << "\n";
    }
    std::cout << "\n Exit reasons:\n";
    for (const auto& kv : byReason) {
        std::cout << "   " << std::left << std::setw(16) << kv.first << std::right
                  << " count=" << std::setw(4) << kv.second.first
                  << "  pnl=" << fmtNum(kv.second.second) << "\n";
    }
    std::cout << "============================================================\n";

    writeTradesCsv("logs/backtest_trades.csv", r.trades);
    writeEquityCsv("logs/backtest_equity.csv", r.equity);
    std::cout << "Artifacts: logs/backtest_trades.csv, logs/backtest_equity.csv, "
                 "logs/backtest.log\n";
    if (r.breakerTripped) {
        std::cout << "NOTE: run was terminated early by the portfolio drawdown "
                     "breaker.\n";
    }
}

// ---------------------------------------------------------------------------
// Sweep mode
// ---------------------------------------------------------------------------

std::string describeVariant(const Config& v) {
    std::ostringstream os;
    const StrategyParameters& sp = v.strategy;
    if (sp.entryMode == EntryMode::ROTATION) {
        os << "topN=" << sp.rotationTopN << " mom=" << sp.rotationMomentumDays
           << "d dailyAbs=" << (sp.rotationDailyAbsFilter ? "Y" : "N");
    } else {
        os << "ema=" << sp.emaFastPeriod << "/" << sp.emaSlowPeriod
           << " trend=" << sp.trendEmaPeriod
           << " atrStop=" << fmtNum(v.risk.atrStopMultiplier, 1)
           << " risk=" << fmtNum(v.risk.riskPerTradePct * 100.0, 1) << "%"
           << " cd=" << sp.reentryCooldownBars;
    }
    return os.str();
}

// Randomized neighbor of the base config. Ranges are deliberately WIDE so the
// sweep probes the whole neighborhood, not just flattering corners.
Config makeVariant(const Config& base, std::mt19937& rng) {
    Config v = base;
    StrategyParameters& sp = v.strategy;
    if (sp.entryMode == EntryMode::ROTATION) {
        // Widened for larger universes: a 20-ETF book wants to explore deeper
        // top-N than the old 4-6 symbol range allowed. Variants with topN >
        // symbol count are rejected by validate() and skipped (small universes
        // simply see fewer valid variants — no behavior change for them).
        sp.rotationTopN         = std::uniform_int_distribution<int>(2, 8)(rng);
        sp.rotationMomentumDays = std::uniform_int_distribution<int>(90, 294)(rng);
        sp.rotationDailyAbsFilter =
            std::uniform_int_distribution<int>(0, 1)(rng) == 1;
    } else {
        sp.emaFastPeriod = std::uniform_int_distribution<int>(10, 30)(rng);
        sp.emaSlowPeriod =
            sp.emaFastPeriod + std::uniform_int_distribution<int>(15, 50)(rng);
        static const int trendChoices[] = {100, 150, 200, 250};
        sp.trendEmaPeriod = trendChoices[std::uniform_int_distribution<int>(0, 3)(rng)];
        v.risk.atrStopMultiplier =
            std::uniform_real_distribution<double>(3.0, 6.0)(rng);
        v.risk.riskPerTradePct =
            std::uniform_real_distribution<double>(0.015, 0.03)(rng);
        sp.reentryCooldownBars = std::uniform_int_distribution<int>(3, 10)(rng);
    }
    return v;
}

int runSweep(const Config& base,
             const std::shared_ptr<const PreparedData>& data,
             int count, unsigned seed) {
    struct Row {
        std::string label;
        double      cagr{0.0};
        double      maxDD{0.0};
        double      sharpe{0.0};   // bar-level — the ranking key (unchanged)
        double      ptSharpe{0.0}; // per-trade — reported alongside, not ranked on
        double      tstat{0.0};
        int         trades{0};
        bool        tripped{false};
        bool        isBase{false};
    };

    // Variants are generated SEQUENTIALLY (deterministic for a given seed),
    // then executed in parallel. Each job's mutable state is its own; the
    // bar data is shared immutable — no locks anywhere in the hot path.
    std::mt19937 rng(seed);
    std::vector<Config> jobs;
    int invalid = 0;
    jobs.push_back(base); // index 0 = the base config itself
    for (int i = 0; i < count; ++i) {
        Config v = makeVariant(base, rng);
        try {
            v.validate(false);
        } catch (const std::exception&) {
            ++invalid;
            continue;
        }
        jobs.push_back(std::move(v));
    }
    if (jobs.empty()) {
        std::cerr << "sweep: no valid variants generated\n";
        return 1;
    }

    const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    const unsigned nThreads =
        static_cast<unsigned>(std::min<std::size_t>(jobs.size(), hw));
    std::cout << "Sweeping " << jobs.size() << " variants (seed " << seed << ") on "
              << nThreads << " threads...\n";

    const auto t0 = std::chrono::steady_clock::now();
    std::vector<Row> rows(jobs.size());
    std::atomic<std::size_t> nextJob{0};
    auto worker = [&]() {
        for (;;) {
            const std::size_t i = nextJob.fetch_add(1);
            if (i >= jobs.size()) return;
            const RunOutcome r = runOne(jobs[i], data, /*verbose=*/false);
            Row row;
            row.label   = describeVariant(jobs[i]);
            row.cagr    = cagrOf(r, jobs[i]) * 100.0;
            row.maxDD   = r.metrics.maxDrawdownPct;
            row.sharpe  = r.metrics.sharpe;
            row.ptSharpe = r.metrics.perTradeSharpe;
            row.tstat   = r.metrics.sharpe * std::sqrt(yearsOf(r, jobs[i]));
            row.trades  = r.metrics.numTrades;
            row.tripped = r.breakerTripped;
            row.isBase  = i == 0;
            rows[i] = std::move(row);
        }
    };
    std::vector<std::thread> pool;
    pool.reserve(nThreads);
    for (unsigned t = 0; t < nThreads; ++t) pool.emplace_back(worker);
    for (std::thread& t : pool) t.join();
    const double wallSec =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::cout << "Sweep wall time: " << fmtNum(wallSec, 1) << " s\n";

    const int    n              = static_cast<int>(rows.size());
    const double naiveHurdle    = upperTailZ(0.05);
    const double adjustedHurdle = upperTailZ(0.05 / n); // Bonferroni

    std::vector<std::size_t> order(rows.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&rows](std::size_t a, std::size_t b) {
        return rows[a].sharpe > rows[b].sharpe;
    });

    std::vector<double> cagrs;
    int profitable = 0, survivors = 0;
    for (const Row& r : rows) {
        cagrs.push_back(r.cagr);
        if (r.cagr > 0.0 && !r.tripped) ++profitable;
        if (r.tstat > adjustedHurdle && !r.tripped) ++survivors;
    }
    std::sort(cagrs.begin(), cagrs.end());
    const double medianCagr = cagrs[cagrs.size() / 2];
    const double q1 = cagrs[cagrs.size() / 4];
    const double q3 = cagrs[(cagrs.size() * 3) / 4];

    std::cout << "\n===================== PARAMETER SWEEP =====================\n"
              << " Variants run    " << n << "  (+" << invalid
              << " invalid skipped)\n"
              << " Hurdles         naive t > " << fmtNum(naiveHurdle)
              << "   |   multiple-testing (Bonferroni, N=" << n << ") t > "
              << fmtNum(adjustedHurdle) << "\n"
              << "                 t = Sharpe x sqrt(years). Assumes ~normal\n"
              << "                 returns; fat tails make the true bars higher.\n"
              << "                 Treat as a screen, never as proof.\n\n";

    std::cout << " " << std::left << std::setw(44) << "parameters" << std::right
              << std::setw(7) << "CAGR%" << std::setw(8) << "maxDD%" << std::setw(8)
              << "barSh" << std::setw(8) << "trdSh" << std::setw(6) << "t"
              << std::setw(8) << "trades" << "  verdict\n";
    for (const std::size_t idx : order) {
        const Row& r = rows[idx];
        std::string verdict;
        if (r.tripped)                     verdict = "BREAKER-KILLED";
        else if (r.tstat > adjustedHurdle) verdict = "survives N-adj";
        else if (r.tstat > naiveHurdle)    verdict = "naive only";
        else                               verdict = "noise";
        std::cout << " " << std::left << std::setw(44)
                  << (r.label + (r.isBase ? " [BASE]" : "")) << std::right
                  << std::setw(7) << fmtNum(r.cagr, 1) << std::setw(8)
                  << fmtNum(r.maxDD, 1) << std::setw(8) << fmtNum(r.sharpe)
                  << std::setw(8) << fmtNum(r.ptSharpe) << std::setw(6)
                  << fmtNum(r.tstat, 1) << std::setw(8) << r.trades
                  << "  " << verdict << "\n";
    }

    std::cout << "\n Plateau check   median CAGR " << fmtNum(medianCagr, 1)
              << "%,  IQR [" << fmtNum(q1, 1) << "%, " << fmtNum(q3, 1) << "%],  "
              << profitable << "/" << n << " profitable,  " << survivors << "/" << n
              << " clear the adjusted bar\n"
              << "\n HONESTY NOTE: every number above is in-sample. A wide\n"
              << " profitable plateau is evidence of robustness; one standout\n"
              << " row is evidence of luck. Never deploy the top row — deploy\n"
              << " near the middle of a surviving plateau, then validate on\n"
              << " data this sweep has never seen.\n"
              << "============================================================\n";
    return 0;
}

// ---------------------------------------------------------------------------
// Walk-forward validation
//
// The honest version of "does this strategy work": parameters are chosen
// using ONLY data available at the time (rolling in-sample window), then
// trade the following unseen period; repeat, stepping forward; stitch the
// out-of-sample segments into one equity curve. If the stitched curve's
// quality collapses relative to the static full-period fit, the static
// number was curve-fitting. Notes on semantics:
//   * Each OOS block starts FLAT (block-boundary liquidation) with a fresh
//     RiskManager high-water mark — slightly pessimistic on re-entry costs,
//     slightly lenient on the drawdown breaker across block boundaries.
//   * Selection rule is mechanical: highest in-sample Sharpe among variants
//     that did not trip the breaker; ties/none -> the base config.
// ---------------------------------------------------------------------------

std::vector<EquityPoint> trimCurve(const std::vector<EquityPoint>& c,
                                   const std::string& fromDate) {
    std::vector<EquityPoint> out;
    for (const auto& p : c) {
        if (p.timestamp.substr(0, 10) >= fromDate) out.push_back(p);
    }
    return out;
}

double cagrPctOf(const std::vector<EquityPoint>& curve) {
    if (curve.size() < 2 || curve.front().equity <= 0.0) return 0.0;
    const double years = static_cast<double>(curve.size() - 1) / 252.0;
    if (years <= 0.0) return 0.0;
    return (std::pow(curve.back().equity / curve.front().equity, 1.0 / years) -
            1.0) * 100.0;
}

int runWalkForward(const Config& base,
                   const std::shared_ptr<const PreparedData>& full,
                   int isYears, int oosYears, int nVariants, unsigned seed) {
    if (full->timeline.size() < 2) {
        std::cerr << "walk-forward: no data\n";
        return 1;
    }
    const std::string dataStart = full->timeline.front().substr(0, 10);
    const std::string dataEnd   = full->timeline.back().substr(0, 10);
    // Calendar lead so every indicator (momentum 252, regime SMA 200, ATR)
    // is fully warmed before the block's first decision bar.
    const int warmupCalDays = 500;

    struct BlockRow {
        std::string oosFrom, oosTo, label;
        double      isSharpe{0.0}, oosCagr{0.0}, oosSharpe{0.0}, oosPtSharpe{0.0};
        int         oosTrades{0};
        bool        oosTripped{false};
    };
    std::vector<BlockRow>    rowsOut;
    std::vector<EquityPoint> stitched;
    std::vector<TradeRecord> oosTrades;
    double chain = base.backtest.initialCash;

    const std::string firstIsStart = addDaysToDate(dataStart, warmupCalDays);
    const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
    std::cout << "Walk-forward: IS " << isYears << "y -> OOS " << oosYears
              << "y (stepping " << oosYears << "y), " << nVariants
              << " candidates/block, seed " << seed << "\n"
              << " data " << dataStart << " .. " << dataEnd << "\n\n";

    const auto t0 = std::chrono::steady_clock::now();
    for (int k = 0;; ++k) {
        const std::string isFrom = addDaysToDate(
            firstIsStart, k * oosYears * 365);
        const std::string isTo    = addDaysToDate(isFrom, isYears * 365 - 1);
        const std::string oosFrom = addDaysToDate(isTo, 1);
        std::string oosTo         = addDaysToDate(oosFrom, oosYears * 365 - 1);
        if (oosFrom >= dataEnd) break;
        if (oosTo > dataEnd) oosTo = dataEnd;

        // --- in-sample: pick the best candidate on data ending at isTo ----
        const auto isSlice =
            sliceData(*full, addDaysToDate(isFrom, -warmupCalDays), isTo);
        if (isSlice->timeline.empty()) continue;

        std::mt19937 rng(seed + static_cast<unsigned>(k) * 7919u);
        std::vector<Config> jobs;
        jobs.push_back(base);
        for (int i = 0; i < nVariants; ++i) {
            Config v = makeVariant(base, rng);
            try {
                v.validate(false);
            } catch (const std::exception&) {
                continue;
            }
            jobs.push_back(std::move(v));
        }

        std::vector<double> isSharpe(jobs.size(), -1e9);
        std::vector<char>   isTripped(jobs.size(), 0);
        std::atomic<std::size_t> next{0};
        auto worker = [&]() {
            for (;;) {
                const std::size_t i = next.fetch_add(1);
                if (i >= jobs.size()) return;
                const RunOutcome r = runOne(jobs[i], isSlice, false);
                const auto trimmed = trimCurve(r.equity, isFrom);
                if (trimmed.size() > 20) {
                    isSharpe[i] = computeMetrics(trimmed, {}, 252.0).sharpe;
                }
                isTripped[i] = r.breakerTripped ? 1 : 0;
            }
        };
        std::vector<std::thread> pool;
        const unsigned nT =
            static_cast<unsigned>(std::min<std::size_t>(jobs.size(), hw));
        pool.reserve(nT);
        for (unsigned t = 0; t < nT; ++t) pool.emplace_back(worker);
        for (std::thread& t : pool) t.join();

        std::size_t best = 0;
        double bestSharpe = -1e9;
        for (std::size_t i = 0; i < jobs.size(); ++i) {
            if (isTripped[i]) continue;
            if (isSharpe[i] > bestSharpe) {
                bestSharpe = isSharpe[i];
                best = i;
            }
        }
        if (bestSharpe <= -1e9) { // every candidate tripped in-sample
            best = 0;
            bestSharpe = isSharpe[0];
        }

        // --- out-of-sample: blind test of the locked parameters ----------
        const auto oosSlice =
            sliceData(*full, addDaysToDate(oosFrom, -warmupCalDays), oosTo);
        const RunOutcome oos = runOne(jobs[best], oosSlice, false);
        const auto seg = trimCurve(oos.equity, oosFrom);
        if (seg.size() < 2) continue;

        // Per-window trades (exit inside the OOS block) -> per-window per-trade
        // Sharpe, the metric the validation target is stated in. Per-window
        // samples are small (flag in the report), but the stitched figure below
        // is the headline.
        std::vector<TradeRecord> blockTrades;
        for (const auto& t : oos.trades)
            if (t.exitTime.substr(0, 10) >= oosFrom) blockTrades.push_back(t);
        const BacktestMetrics bm = computeMetrics(seg, blockTrades, 252.0);

        BlockRow row;
        row.oosFrom     = oosFrom;
        row.oosTo       = oosTo;
        row.label       = describeVariant(jobs[best]);
        row.isSharpe    = bestSharpe;
        row.oosCagr     = cagrPctOf(seg);
        row.oosSharpe   = bm.sharpe;
        row.oosPtSharpe = bm.perTradeSharpe;
        row.oosTrades   = bm.numTrades;
        row.oosTripped  = oos.breakerTripped;
        rowsOut.push_back(row);

        const double scale = chain / seg.front().equity;
        for (const auto& p : seg) {
            stitched.push_back({p.timestamp, p.equity * scale});
        }
        chain = stitched.back().equity;
        for (const auto& t : blockTrades) oosTrades.push_back(t);

        std::cout << " " << oosFrom.substr(0, 4) << " OOS  "
                  << std::left << std::setw(30) << row.label << std::right
                  << " IS " << fmtNum(row.isSharpe, 2)
                  << " -> CAGR " << std::setw(6) << fmtNum(row.oosCagr, 1)
                  << "% barSh " << fmtNum(row.oosSharpe, 2)
                  << " trdSh " << fmtNum(row.oosPtSharpe, 2)
                  << " (" << std::setw(3) << row.oosTrades << "tr)"
                  << (row.oosPtSharpe < 0.0 ? " <LOSS" : "")
                  << (row.oosTripped ? " [BREAKER]" : "") << "\n";
    }

    if (rowsOut.empty() || stitched.size() < 40) {
        std::cerr << "walk-forward: not enough data for even one block\n";
        return 1;
    }
    const double wfWallSec =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
            .count();

    // --- stitched out-of-sample curve --------------------------------------
    const BacktestMetrics wf = computeMetrics(stitched, oosTrades, 252.0);
    double meanIsSharpe = 0.0, meanOosPtSharpe = 0.0;
    int    lossWindows = 0;
    for (const auto& r : rowsOut) {
        meanIsSharpe    += r.isSharpe;
        meanOosPtSharpe += r.oosPtSharpe;
        if (r.oosPtSharpe < 0.0) ++lossWindows;
    }
    meanIsSharpe    /= static_cast<double>(rowsOut.size());
    meanOosPtSharpe /= static_cast<double>(rowsOut.size());

    // --- static reference: base config, locked once, over the SAME span ----
    const std::string spanFrom = rowsOut.front().oosFrom;
    const std::string spanTo   = rowsOut.back().oosTo;
    const auto staticSlice =
        sliceData(*full, addDaysToDate(spanFrom, -warmupCalDays), spanTo);
    const RunOutcome st = runOne(base, staticSlice, false);
    const auto stCurve = trimCurve(st.equity, spanFrom);
    const BacktestMetrics stM = computeMetrics(stCurve, st.trades, 252.0);

    writeEquityCsv("logs/walkforward_equity.csv", stitched);
    std::cout << "\n================== WALK-FORWARD SUMMARY ==================\n"
              << " OOS span        " << spanFrom << " .. " << spanTo << "  ("
              << rowsOut.size() << " blocks, " << stitched.size() << " bars, "
              << fmtNum(wfWallSec, 1) << " s compute)\n"
              << " WF CAGR         " << fmtNum(cagrPctOf(stitched), 2) << " %\n"
              << " WF max drawdown " << fmtNum(wf.maxDrawdownPct, 2) << " %\n"
              << " WF Sharpe (bar) " << fmtNum(wf.sharpe, 2) << "\n"
              << " WF Sharpe (trade) " << fmtNum(wf.perTradeSharpe, 2)
              << "   (avg hold " << fmtNum(wf.avgHoldingDays, 1) << " d)\n"
              << " Mean per-window trdSharpe " << fmtNum(meanOosPtSharpe, 2)
              << "  (" << lossWindows << "/" << rowsOut.size()
              << " windows loss-making)\n"
              << " WF trades       " << wf.numTrades
              << "  (win rate " << fmtNum(wf.winRatePct, 1) << " %)\n"
              << "-----------------------------------------------------------\n"
              << " Static same span: CAGR " << fmtNum(cagrPctOf(stCurve), 2)
              << " %,  maxDD " << fmtNum(stM.maxDrawdownPct, 2)
              << " %,  Sharpe(bar) " << fmtNum(stM.sharpe, 2)
              << ",  Sharpe(trade) " << fmtNum(stM.perTradeSharpe, 2)
              << (st.breakerTripped ? "  [BREAKER]" : "") << "\n"
              << " Degradation: mean in-sample Sharpe of chosen variants "
              << fmtNum(meanIsSharpe, 2) << " -> stitched OOS Sharpe "
              << fmtNum(wf.sharpe, 2) << "\n"
              << " Artifacts: logs/walkforward_equity.csv\n"
              << "===========================================================\n";
    return 0;
}

void printUsage() {
    std::cout
        << "Usage: backtest [config.json] [--data DIR] [--cache DIR] [--synthetic N]\n"
        << "                [--universe FILE] [--sweep N [--seed S]] [--verbose]\n"
        << "                [--walkforward IS_YEARS OOS_YEARS [--wf-variants N]]\n"
        << "                [--enable-rsquared] [--enable-shorting] [--apply-friction]\n"
        << "  --data DIR      load DIR/<SYMBOL>.csv per configured symbol\n"
        << "  --cache DIR     prefer DIR/<SYMBOL>.bars binary caches (default data_cache)\n"
        << "  --universe FILE override config symbols with FILE's ticker list\n"
        << "                  (rotation cash_symbol is appended automatically)\n"
        << "  --synthetic N   generate N synthetic bars per symbol instead\n"
        << "  --sweep N       run N randomized parameter variants + significance,\n"
        << "                  parallelized across hardware threads\n"
        << "  --seed S        RNG seed for --sweep (default 42, reproducible)\n"
        << "  --verbose       stream per-bar engine logs to the console\n";
}

} // namespace

int main(int argc, char* argv[]) {
    try {
        std::string configPath = "config.json";
        std::string dataDir;
        std::string cacheDir = "data_cache";
        std::string universeFile;
        int      syntheticBars = 0;
        std::string fromDate, toDate;   // optional date-range slice (YYYY-MM-DD)
        int      sweepCount    = 0;
        int      wfIsYears     = 0;
        int      wfOosYears    = 0;
        int      wfVariants    = 32;
        unsigned sweepSeed     = 42;
        bool     verbose       = false;
        bool     enableRsq      = false;
        bool     enableShorting = false;
        bool     applyFriction  = false;

        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--synthetic" && i + 1 < argc) {
                syntheticBars = std::stoi(argv[++i]);
            } else if (arg == "--from" && i + 1 < argc) {
                fromDate = argv[++i];
            } else if (arg == "--to" && i + 1 < argc) {
                toDate = argv[++i];
            } else if (arg == "--data" && i + 1 < argc) {
                dataDir = argv[++i];
            } else if (arg == "--cache" && i + 1 < argc) {
                cacheDir = argv[++i];
            } else if (arg == "--universe" && i + 1 < argc) {
                universeFile = argv[++i];
            } else if (arg == "--sweep" && i + 1 < argc) {
                sweepCount = std::stoi(argv[++i]);
            } else if (arg == "--walkforward" && i + 2 < argc) {
                wfIsYears  = std::stoi(argv[++i]);
                wfOosYears = std::stoi(argv[++i]);
            } else if (arg == "--wf-variants" && i + 1 < argc) {
                wfVariants = std::stoi(argv[++i]);
            } else if (arg == "--enable-rsquared") {
                enableRsq = true;
            } else if (arg == "--enable-shorting") {
                enableShorting = true;
            } else if (arg == "--apply-friction") {
                applyFriction = true;
            } else if (arg == "--seed" && i + 1 < argc) {
                sweepSeed = static_cast<unsigned>(std::stoul(argv[++i]));
            } else if (arg == "--verbose") {
                verbose = true;
            } else if (arg == "--help" || arg == "-h") {
                printUsage();
                return 0;
            } else {
                configPath = arg;
            }
        }

        Config cfg = Config::loadFromFile(configPath, /*requireCredentials=*/false);
        if (!universeFile.empty()) {
            cfg.symbols = readUniverseFile(universeFile);
            // Utility symbols the strategy needs beyond the ranked universe:
            // defensive asset, regime proxy, safe havens.
            auto ensureSymbol = [&cfg](const std::string& s) {
                if (!s.empty() &&
                    std::find(cfg.symbols.begin(), cfg.symbols.end(), s) ==
                        cfg.symbols.end()) {
                    cfg.symbols.push_back(s);
                }
            };
            if (cfg.strategy.entryMode == EntryMode::ROTATION) {
                ensureSymbol(cfg.strategy.cashSymbol);
                ensureSymbol(cfg.strategy.regimeSymbol);
                for (const std::string& h : cfg.strategy.regimeSafeHavens) {
                    ensureSymbol(h);
                }
            }
            cfg.validate(false);
        }

        // CLI feature flags layer on top of the loaded config — defaults are
        // all off, so the regression gates run the config EXACTLY as written.
        if (enableRsq) {
            cfg.strategy.rotationMinRsq = 0.35;
            std::cout << "[flag] --enable-rsquared: trend-quality screen ON "
                         "(min R^2 0.35 over "
                      << cfg.strategy.rotationMomentumDays << "d log-price fit)\n";
        }
        if (enableShorting) {
            cfg.strategy.regimeShortWeakest = true;
            std::cout << "[flag] --enable-shorting: bear regime shorts the "
                         "weakest ranked names (research only — the RiskDaemon "
                         "is long-only and must not babysit live shorts)\n";
        }
        if (applyFriction) {
            cfg.backtest.slippageBps        = 5.0;
            cfg.backtest.commissionPerTrade = 1.0;
            std::cout << "[flag] --apply-friction: slippage 5.0 bps/side, "
                         "$1.00 flat per fill (plus any per-share commission)\n";
        }
        if (enableRsq || enableShorting) cfg.validate(false);
        std::filesystem::create_directories("logs");
        // Sweep mode: leave the log file CLOSED. Each variant would emit
        // ~9,000 lines (RiskManager's daily anchor plus every simulated
        // trade), interleaved across 25 threads — unreadable as an audit
        // trail, and the per-line flush under the global Logger mutex
        // serialized the whole "parallel" sweep (measured: jobs scaled
        // linearly, ~145 ms each, regardless of thread count). Single runs
        // keep the full log artifact; errors print to console either way.
        if (sweepCount <= 0) {
            Logger::instance().open("logs/backtest.log");
        }
        Logger::instance().setConsoleQuiet(!verbose);
        if (dataDir.empty()) dataDir = cfg.backtest.dataDir;

        const auto t0 = std::chrono::steady_clock::now();
        auto raw = loadData(cfg, dataDir, cacheDir, syntheticBars);
        std::size_t totalBars = 0;
        for (const auto& kv : raw) totalBars += kv.second.size();
        // Rotation ATR stops consume a windowed ATR per symbol per tick with
        // identical inputs across every sweep variant (bars shared, period
        // and window fixed by makeVariant) — bake the series in once.
        const bool rotAtr = cfg.strategy.entryMode == EntryMode::ROTATION &&
                            cfg.strategy.rotationAtrStopMult > 0.0;
        std::shared_ptr<const PreparedData> data =
            prepareData(std::move(raw),
                        rotAtr ? cfg.strategy.atrPeriod : 0,
                        rotAtr ? cfg.strategy.historyBars : 0);
        // Optional date-range slice (research/holdout testing). Default off, so
        // a plain run still spans the full series and the regression gate is
        // untouched. Includes any warm-up lead the caller leaves in the range.
        if (!fromDate.empty() || !toDate.empty()) {
            const std::string f =
                fromDate.empty() ? data->timeline.front().substr(0, 10) : fromDate;
            const std::string t =
                toDate.empty() ? data->timeline.back().substr(0, 10) : toDate;
            data = sliceData(*data, f, t);
            std::cout << "Date slice: " << f << " .. " << t << "  ("
                      << data->timeline.size() << " steps)\n";
        }
        const double loadSec =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
                .count();
        std::cout << "Loaded " << data->series.size() << " symbols, " << totalBars
                  << " bars, " << data->timeline.size() << " timeline steps in "
                  << fmtNum(loadSec, 1) << " s\n";

        if (wfIsYears > 0 && wfOosYears > 0) {
            return runWalkForward(cfg, data, wfIsYears, wfOosYears,
                                  wfVariants, sweepSeed);
        }
        if (sweepCount > 0) {
            return runSweep(cfg, data, sweepCount, sweepSeed);
        }

        const RunOutcome r = runOne(cfg, data, verbose);
        printSingleRunReport(cfg, r);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FATAL: " << e.what() << "\n";
        return 1;
    }
}
