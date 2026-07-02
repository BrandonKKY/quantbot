//
// regime_optimizer.cpp — OFFLINE search for regime-classifier weights.
//
//   regime_optimizer <config> [--data DIR] [--cache DIR]
//                    [--holdout-years N] [--grid-step K]
//
// Searches a coarse simplex grid of the five regime feature weights and ranks
// each combination by its IN-SAMPLE per-trade Sharpe, with a Bonferroni hurdle
// across the number of combinations tried (the same multiple-testing discipline
// the parameter sweep uses). The single best weight set is emitted as a ready
// config.json snippet.
//
// LOOK-AHEAD PROTECTION (the whole reason this is a separate tool):
//   * The final `--holdout-years` of data are SLICED OFF and never touched by
//     the search. They are the only valid measure of the chosen weights and
//     are tested separately (backtest --walkforward on the same config).
//   * The tool REFUSES to run unless both the in-sample region and the holdout
//     are at least one year long.
//   * Weights are NOT a free parameter inside any walk-forward loop here: they
//     are chosen once, on in-sample data only, then frozen.
//
// This is a screen, not a license to deploy. A weight set that wins in-sample
// and then fails on the untouched holdout is overfitting — exactly what the
// held-out test is designed to expose.
//

#include "Backtest.hpp"
#include "Config.hpp"
#include "Logger.hpp"
#include "RiskManager.hpp"
#include "Strategy.hpp"
#include "TradingEngine.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

struct RunOutcome {
    std::vector<TradeRecord> trades;
    std::vector<EquityPoint> equity;
    bool                     breakerTripped{false};
};

// One simulation through the shared engine — same pipeline the live bot uses.
RunOutcome runOne(const Config& cfg, std::shared_ptr<const PreparedData> data) {
    RunOutcome out;
    BacktestBroker  broker(cfg.backtest, std::move(data));
    TradingStrategy strategy(cfg);
    RiskManager     risk(cfg);
    TradingEngine   engine(cfg, broker, strategy, risk, /*verbose=*/false);
    while (broker.advance()) {
        if (engine.tick(broker.currentDate()) == TickStatus::LIQUIDATE) {
            out.breakerTripped = true;
            broker.closeAllPositions();
            broker.advance();
            break;
        }
    }
    broker.finalize();
    out.trades = broker.trades();
    out.equity = broker.equityCurve();
    return out;
}

double upperTailZ(double alpha) {
    if (alpha >= 0.5) return 0.0;
    const double u = -2.0 * std::log(alpha);
    return std::sqrt(u) -
           (std::log(u) + std::log(2.0 * 3.14159265358979)) / (2.0 * std::sqrt(u));
}

std::vector<Bar> loadOne(const std::string& sym, const std::string& dataDir,
                         const std::string& cacheDir) {
    std::string stem = sym;
    std::replace(stem.begin(), stem.end(), '/', '_');
    const std::string cached = cacheDir + "/" + stem + ".bars";
    if (std::filesystem::exists(cached)) return loadBarsFromCache(cached);
    const std::string p = dataDir + "/" + stem + ".csv";
    if (!std::filesystem::exists(p))
        throw std::runtime_error("no data for " + sym + " (" + cached + " / " + p + ")");
    return loadBarsFromCsv(p);
}

// All 5-feature weight vectors on the simplex with `steps` units of 1/steps
// each (sum == 1). steps=5 -> 126 combos; steps=4 -> 70; steps=3 -> 35.
std::vector<std::array<double, 5>> simplexGrid(int steps) {
    std::vector<std::array<double, 5>> out;
    const double unit = 1.0 / static_cast<double>(steps);
    for (int a = 0; a <= steps; ++a)
        for (int b = 0; b + a <= steps; ++b)
            for (int c = 0; c + b + a <= steps; ++c)
                for (int d = 0; d + c + b + a <= steps; ++d) {
                    const int e = steps - a - b - c - d;
                    out.push_back({a * unit, b * unit, c * unit, d * unit, e * unit});
                }
    return out;
}

} // namespace

int main(int argc, char* argv[]) {
    try {
        std::string configPath = "config.json";
        std::string dataDir;
        std::string cacheDir   = "data_cache";
        int         holdoutYrs = 3;
        int         gridStep   = 5;
        for (int i = 1; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--data" && i + 1 < argc)              dataDir = argv[++i];
            else if (a == "--cache" && i + 1 < argc)        cacheDir = argv[++i];
            else if (a == "--holdout-years" && i + 1 < argc) holdoutYrs = std::stoi(argv[++i]);
            else if (a == "--grid-step" && i + 1 < argc)    gridStep = std::stoi(argv[++i]);
            else                                            configPath = a;
        }
        Logger::instance().setConsoleQuiet(true);

        Config cfg = Config::loadFromFile(configPath, /*requireCredentials=*/false);
        // Force the classifier ON for the search regardless of the file's
        // switches; the FILTER must be on or the weights would not bind.
        cfg.strategy.regimeClassifierEnabled = true;
        cfg.strategy.regimeFilterEnabled     = true;
        if (dataDir.empty()) dataDir = cfg.backtest.dataDir;

        // ---- load + split off the untouchable holdout ----------------------
        std::unordered_map<std::string, std::vector<Bar>> raw;
        for (const auto& s : cfg.symbols) raw[s] = loadOne(s, dataDir, cacheDir);
        const auto full = prepareData(std::move(raw));
        const std::string dataStart = full->timeline.front().substr(0, 10);
        const std::string dataEnd   = full->timeline.back().substr(0, 10);
        const std::string holdoutStart = addDaysToDate(dataEnd, -holdoutYrs * 365);
        const std::string isEnd        = addDaysToDate(holdoutStart, -1);

        // Refuse unless both sides are >= 1 year.
        if (holdoutStart <= addDaysToDate(dataStart, 365) ||
            holdoutYrs < 1) {
            std::cerr << "regime_optimizer: REFUSING — need >= 1y in-sample AND "
                         ">= 1y holdout. data " << dataStart << ".." << dataEnd
                      << ", holdout-years " << holdoutYrs << "\n";
            return 1;
        }
        const auto isData = sliceData(*full, dataStart, isEnd);
        const double isYears = isData->timeline.size() / 252.0;

        std::cout << "================ REGIME WEIGHT OPTIMIZER ================\n"
                  << " data            " << dataStart << " .. " << dataEnd << "\n"
                  << " IN-SAMPLE       " << dataStart << " .. " << isEnd
                  << "  (~" << fmtNum(isYears, 1) << "y, search runs here)\n"
                  << " HOLDOUT (kept)  " << holdoutStart << " .. " << dataEnd
                  << "  (~" << holdoutYrs << "y, NEVER touched by the search)\n";

        // ---- the grid ------------------------------------------------------
        std::vector<std::array<double, 5>> grid = simplexGrid(gridStep);
        std::cout << " grid            " << grid.size() << " weight combos (step 1/"
                  << gridStep << ")\n" << std::flush;

        struct Row {
            std::array<double, 5> w{};
            double ptSharpe{0.0};
            double barSharpe{0.0};
            double maxDD{0.0};
            int    trades{0};
            bool   tripped{false};
        };
        std::vector<Row> rows(grid.size());
        std::atomic<std::size_t> next{0};
        const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
        const double barsPerYear = barsPerYearFor(cfg.strategy.barTimeframe);
        const auto t0 = std::chrono::steady_clock::now();
        auto worker = [&]() {
            for (;;) {
                const std::size_t i = next.fetch_add(1);
                if (i >= grid.size()) return;
                Config v = cfg;
                v.strategy.regimeWeights = grid[i];
                const RunOutcome r = runOne(v, isData);
                const BacktestMetrics m =
                    computeMetrics(r.equity, r.trades, barsPerYear);
                Row row;
                row.w        = grid[i];
                row.ptSharpe = m.perTradeSharpe;
                row.barSharpe = m.sharpe;
                row.maxDD    = m.maxDrawdownPct;
                row.trades   = m.numTrades;
                row.tripped  = r.breakerTripped;
                rows[i] = row;
            }
        };
        std::vector<std::thread> pool;
        const unsigned nT = static_cast<unsigned>(std::min<std::size_t>(grid.size(), hw));
        for (unsigned t = 0; t < nT; ++t) pool.emplace_back(worker);
        for (auto& t : pool) t.join();
        const double wall =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

        // ---- rank by IN-SAMPLE per-trade Sharpe ----------------------------
        std::vector<std::size_t> order(rows.size());
        for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            return rows[a].ptSharpe > rows[b].ptSharpe;
        });

        const int    n        = static_cast<int>(rows.size());
        const double adjHurdle = upperTailZ(0.05 / n); // Bonferroni across combos
        std::cout << " search wall     " << fmtNum(wall, 1) << " s\n"
                  << " Bonferroni      t > " << fmtNum(adjHurdle)
                  << " to clear N=" << n << " combos  (t = ptSharpe*sqrt("
                  << fmtNum(isYears, 1) << "y))\n\n"
                  << " rank  weights[TS,TD,VC,MO,BR]            "
                  << "IS_ptSh  IS_barSh  maxDD%  trades  verdict\n";
        for (int k = 0; k < 10 && k < n; ++k) {
            const Row& r = rows[order[k]];
            const double t = r.ptSharpe * std::sqrt(isYears);
            std::ostringstream ws;
            ws << "[" << fmtNum(r.w[0],2) << "," << fmtNum(r.w[1],2) << ","
               << fmtNum(r.w[2],2) << "," << fmtNum(r.w[3],2) << ","
               << fmtNum(r.w[4],2) << "]";
            std::cout << "  " << std::left << std::setw(4) << (k + 1)
                      << std::setw(36) << ws.str() << std::right
                      << std::setw(7) << fmtNum(r.ptSharpe)
                      << std::setw(9) << fmtNum(r.barSharpe)
                      << std::setw(8) << fmtNum(r.maxDD, 1)
                      << std::setw(8) << r.trades << "   "
                      << (r.tripped ? "BREAKER" : (t > adjHurdle ? "clears N-adj" : "noise"))
                      << "\n";
        }

        // Equal-weight reference, wherever it landed.
        for (std::size_t i = 0; i < rows.size(); ++i) {
            bool eq = true;
            for (double w : rows[i].w) if (std::fabs(w - 0.2) > 1e-9) { eq = false; break; }
            if (eq) {
                int rank = 1;
                for (std::size_t j = 0; j < order.size(); ++j)
                    if (order[j] == i) { rank = static_cast<int>(j) + 1; break; }
                std::cout << "\n equal-weight baseline ranks #" << rank << "/" << n
                          << "  (IS ptSharpe " << fmtNum(rows[i].ptSharpe) << ")\n";
                break;
            }
        }

        const Row& best = rows[order[0]];
        std::cout << "\n----------------------------------------------------------\n"
                  << " BEST IN-SAMPLE weights -> config.json snippet:\n\n"
                  << "  \"regime_classifier\": {\n"
                  << "    \"enabled\": true,\n    \"filter_enabled\": true,\n"
                  << "    \"threshold\": " << fmtNum(cfg.strategy.regimeThreshold, 2)
                  << ", \"gain\": " << fmtNum(cfg.strategy.regimeGain, 2)
                  << ", \"bias\": " << fmtNum(cfg.strategy.regimeBias, 2) << ",\n"
                  << "    \"weights\": {\n"
                  << "      \"trend_strength\": "  << fmtNum(best.w[0], 2) << ",\n"
                  << "      \"trend_direction\": " << fmtNum(best.w[1], 2) << ",\n"
                  << "      \"vol_calm\": "        << fmtNum(best.w[2], 2) << ",\n"
                  << "      \"momentum\": "        << fmtNum(best.w[3], 2) << ",\n"
                  << "      \"breadth\": "         << fmtNum(best.w[4], 2) << "\n"
                  << "    }\n  }\n\n"
                  << " *** WEIGHTS OPTIMIZED ON IS DATA ONLY — OOS PERFORMANCE IS\n"
                  << " *** THE ONLY VALID MEASURE. Test these on the untouched\n"
                  << " *** holdout (" << holdoutStart << " .. " << dataEnd
                  << ") before believing anything above:\n"
                  << " ***   backtest <config-with-these-weights> --walkforward 5 1\n"
                  << "==========================================================\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FATAL: " << e.what() << "\n";
        return 1;
    }
}
