//
// trade_auditor.cpp — Offline live-vs-backtest drift auditor.
//
//   auditor [config.json] [--logs DIR] [--data DIR] [--variants N] [--seed S]
//
// Reads the live bot's daily logs (logs/quantbot_*.log), reconstructs the
// live equity curve and trade events, regenerates the backtest baseline
// (base config + N sweep variants) through the IDENTICAL TradingEngine, and
// reports whether live behavior is statistically consistent with backtest
// expectations.
//
// Honesty contract:
//   * Tests are computed on the live EQUITY CURVE (returns, drawdown) plus
//     trade rates/durations. Live per-trade win rate is NOT computed — exits
//     fill server-side and the bot does not yet reconcile fills, so any
//     win-rate number here would be fiction.
//   * Below minimum sample sizes the tool says "no verdict yet" instead of
//     printing meaningless p-values. One green day proves nothing; one red
//     day proves nothing either.
//
// Completely offline: no network, no OpenSSL, never touches the live path.
//

#include "Backtest.hpp"
#include "Config.hpp"
#include "Logger.hpp"
#include "RiskManager.hpp"
#include "Strategy.hpp"
#include "TradingEngine.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

// Minimum live samples before a statistical verdict is allowed.
constexpr int kMinDaysForReturnTest = 20;
constexpr int kMinDaysForVolCheck   = 10;
constexpr int kMinClosedForRateTest = 5;

// ---------------------------------------------------------------------------
// Small math helpers
// ---------------------------------------------------------------------------

// Howard Hinnant's days-from-civil; lets us diff ISO dates in days.
long long daysFromCivil(int y, int m, int d) {
    y -= m <= 2;
    const long long era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153u * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<long long>(doe) - 719468;
}

long long dateToDays(const std::string& iso) {
    int y = 0, m = 0, d = 0;
    if (std::sscanf(iso.c_str(), "%4d-%2d-%2d", &y, &m, &d) != 3) return -1;
    return daysFromCivil(y, m, d);
}

// One-sided lower-tail p-value, P(Z <= z), for a standard normal.
double lowerTailP(double z) { return 0.5 * std::erfc(-z / std::sqrt(2.0)); }

struct Stats {
    double mean{0.0};
    double sd{0.0};
    int    n{0};
};

Stats statsOf(const std::vector<double>& v) {
    Stats s;
    s.n = static_cast<int>(v.size());
    if (s.n == 0) return s;
    for (const double x : v) s.mean += x;
    s.mean /= s.n;
    if (s.n > 1) {
        double var = 0.0;
        for (const double x : v) var += (x - s.mean) * (x - s.mean);
        s.sd = std::sqrt(var / (s.n - 1));
    }
    return s;
}

// ---------------------------------------------------------------------------
// Live log ingestion
// ---------------------------------------------------------------------------

struct LiveRecord {
    std::map<std::string, double> dailyCloseEquity; // date -> last equity tick
    double firstEquity{0.0};
    double lastEquity{0.0};
    double peakEquity{0.0};
    double maxDrawdownPct{0.0};   // across every tick seen
    double currentDrawdownPct{0.0};
    int    entries{0};
    int    exits{0};
    bool   killSwitchSeen{false};
    std::vector<double> closedHoldingDays;
    std::unordered_map<std::string, std::vector<std::string>> openEntryDates;
};

std::string symbolOfTradeLine(const std::string& line, std::size_t bracketEnd) {
    // "... [TRADE] SPY: BUY approved ..." -> "SPY"
    const std::size_t start = bracketEnd;
    const std::size_t colon = line.find(':', start);
    if (colon == std::string::npos) return {};
    std::string sym = line.substr(start, colon - start);
    if (sym.empty() || sym.size() > 12 || sym.find(' ') != std::string::npos) return {};
    return sym;
}

LiveRecord ingestLogs(const std::string& logsDir) {
    LiveRecord rec;
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(logsDir)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("quantbot_", 0) == 0 && entry.path().extension() == ".log") {
            files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end()); // quantbot_YYYY-MM-DD.log sorts by date

    for (const auto& file : files) {
        std::ifstream in(file);
        std::string line;
        while (std::getline(in, line)) {
            if (line.size() < 24) continue;
            const std::string date = line.substr(0, 10);

            const std::size_t tick = line.find("Tick: equity=");
            if (tick != std::string::npos) {
                const std::size_t v = tick + 13;
                const double equity = std::strtod(line.c_str() + v, nullptr);
                if (equity > 0.0) {
                    if (rec.firstEquity <= 0.0) rec.firstEquity = equity;
                    rec.lastEquity = equity;
                    rec.peakEquity = std::max(rec.peakEquity, equity);
                    if (rec.peakEquity > 0.0) {
                        const double dd =
                            (rec.peakEquity - equity) / rec.peakEquity * 100.0;
                        rec.maxDrawdownPct     = std::max(rec.maxDrawdownPct, dd);
                        rec.currentDrawdownPct = dd;
                    }
                    rec.dailyCloseEquity[date] = equity;
                }
                continue;
            }

            const std::size_t br = line.find("] ");
            if (br == std::string::npos) continue;
            const std::size_t payload = br + 2;

            if (line.find("BUY approved", payload) != std::string::npos ||
                line.find("rotation BUY qty", payload) != std::string::npos) {
                const std::string sym = symbolOfTradeLine(line, payload);
                if (!sym.empty()) {
                    ++rec.entries;
                    rec.openEntryDates[sym].push_back(date);
                }
                continue;
            }
            if (line.find(": EXIT", payload) != std::string::npos) {
                const std::string sym = symbolOfTradeLine(line, payload);
                if (!sym.empty()) {
                    ++rec.exits;
                    auto& q = rec.openEntryDates[sym];
                    if (!q.empty()) {
                        const long long e0 = dateToDays(q.front());
                        const long long e1 = dateToDays(date);
                        if (e0 >= 0 && e1 >= e0) {
                            rec.closedHoldingDays.push_back(
                                static_cast<double>(e1 - e0));
                        }
                        q.erase(q.begin());
                    }
                }
                continue;
            }
            if (line.find("KILL SWITCH ENGAGED") != std::string::npos) {
                rec.killSwitchSeen = true;
            }
        }
    }
    return rec;
}

std::vector<double> dailyReturnsOf(const std::map<std::string, double>& closes) {
    std::vector<double> r;
    double prev = 0.0;
    for (const auto& kv : closes) {
        if (prev > 0.0) r.push_back(kv.second / prev - 1.0);
        prev = kv.second;
    }
    return r;
}

// ---------------------------------------------------------------------------
// Backtest baseline
// ---------------------------------------------------------------------------

struct BaselineRun {
    BacktestMetrics metrics;
    double cagrPct{0.0};
    Stats  dailyReturns;
    double tradesPerYear{0.0};
    double avgHoldingDays{0.0};
    bool   tripped{false};
};

BaselineRun runBaseline(const Config& cfg,
                        std::unordered_map<std::string, std::vector<Bar>> data) {
    BaselineRun out;
    BacktestBroker  broker(cfg.backtest, std::move(data));
    TradingStrategy strategy(cfg);
    RiskManager     risk(cfg);
    TradingEngine   engine(cfg, broker, strategy, risk, /*verbose=*/false);
    while (broker.advance()) {
        if (engine.tick(broker.currentDate()) == TickStatus::LIQUIDATE) {
            out.tripped = true;
            broker.closeAllPositions();
            broker.advance();
            break;
        }
    }
    broker.finalize();

    const auto& equity = broker.equityCurve();
    const auto& trades = broker.trades();
    out.metrics = computeMetrics(equity, trades,
                                 barsPerYearFor(cfg.strategy.barTimeframe));

    std::vector<double> rets;
    rets.reserve(equity.size());
    for (std::size_t i = 1; i < equity.size(); ++i) {
        if (equity[i - 1].equity > 0.0) {
            rets.push_back(equity[i].equity / equity[i - 1].equity - 1.0);
        }
    }
    out.dailyReturns = statsOf(rets);

    const double years =
        equity.size() / std::max(1.0, barsPerYearFor(cfg.strategy.barTimeframe));
    if (years > 0.0 && out.metrics.initialEquity > 0.0) {
        out.cagrPct = (std::pow(out.metrics.finalEquity / out.metrics.initialEquity,
                                1.0 / years) -
                       1.0) *
                      100.0;
        out.tradesPerYear = trades.size() / years;
    }
    double holdSum = 0.0;
    int    holdN   = 0;
    for (const TradeRecord& t : trades) {
        const long long a = dateToDays(t.entryTime.substr(0, 10));
        const long long b = dateToDays(t.exitTime.substr(0, 10));
        if (a >= 0 && b >= a) {
            holdSum += static_cast<double>(b - a);
            ++holdN;
        }
    }
    if (holdN > 0) out.avgHoldingDays = holdSum / holdN;
    return out;
}

// Same neighborhood generator the sweep uses (kept in sync by convention).
Config makeVariant(const Config& base, std::mt19937& rng) {
    Config v = base;
    StrategyParameters& sp = v.strategy;
    if (sp.entryMode == EntryMode::ROTATION) {
        sp.rotationTopN         = std::uniform_int_distribution<int>(1, 3)(rng);
        sp.rotationMomentumDays = std::uniform_int_distribution<int>(105, 294)(rng);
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

} // namespace

int main(int argc, char* argv[]) {
    try {
        std::string configPath = "config.json";
        std::string logsDir    = "logs";
        std::string dataDir;
        int      variants = 24;
        unsigned seed     = 42;

        for (int i = 1; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--logs" && i + 1 < argc)          logsDir = argv[++i];
            else if (a == "--data" && i + 1 < argc)     dataDir = argv[++i];
            else if (a == "--variants" && i + 1 < argc) variants = std::stoi(argv[++i]);
            else if (a == "--seed" && i + 1 < argc)     seed = static_cast<unsigned>(std::stoul(argv[++i]));
            else if (a == "--help") {
                std::cout << "usage: auditor [config.json] [--logs DIR] [--data DIR]"
                             " [--variants N] [--seed S]\n";
                return 0;
            } else {
                configPath = a;
            }
        }

        const Config cfg =
            Config::loadFromFile(configPath, /*requireCredentials=*/false);
        Logger::instance().setConsoleQuiet(true); // engine noise stays out of the report
        if (dataDir.empty()) dataDir = cfg.backtest.dataDir;

        // ---- live side --------------------------------------------------
        const LiveRecord live = ingestLogs(logsDir);
        if (live.dailyCloseEquity.empty()) {
            std::cerr << "auditor: no 'Tick: equity=' lines found in " << logsDir
                      << "/quantbot_*.log — has the bot run during market hours?\n";
            return 1;
        }
        const int liveDays = static_cast<int>(live.dailyCloseEquity.size());
        const std::vector<double> liveRets = dailyReturnsOf(live.dailyCloseEquity);
        const Stats liveStats = statsOf(liveRets);
        const std::string firstDay = live.dailyCloseEquity.begin()->first;
        const std::string lastDay  = live.dailyCloseEquity.rbegin()->first;
        const double elapsedYears =
            std::max(1.0, static_cast<double>(dateToDays(lastDay) -
                                              dateToDays(firstDay) + 1)) /
            365.25;

        // ---- baseline side ----------------------------------------------
        std::unordered_map<std::string, std::vector<Bar>> data;
        for (const auto& s : cfg.symbols) {
            const std::string p = dataDir + "/" + s + ".csv";
            if (!std::filesystem::exists(p)) {
                throw std::runtime_error("missing data file " + p);
            }
            data[s] = loadBarsFromCsv(p);
        }
        std::cerr << "Building baseline (base + " << variants << " variants) ";
        const BaselineRun base = runBaseline(cfg, data);
        std::vector<double> plateauCagr;
        std::mt19937 rng(seed);
        for (int i = 0; i < variants; ++i) {
            Config v = makeVariant(cfg, rng);
            try {
                v.validate(false);
            } catch (const std::exception&) {
                continue;
            }
            const BaselineRun r = runBaseline(v, data);
            if (!r.tripped) plateauCagr.push_back(r.cagrPct);
            std::cerr << "." << std::flush;
        }
        std::cerr << "\n";
        std::sort(plateauCagr.begin(), plateauCagr.end());

        // ---- tests -------------------------------------------------------
        // (1) Drawdown breach: live worst DD must stay inside backtest worst.
        const bool ddBreach = live.maxDrawdownPct > base.metrics.maxDrawdownPct;

        // (2) Mean daily return Z-test (one-sided: has live decayed BELOW the
        //     backtest mean?). Uses the backtest sd as the population sd.
        double zRet = 0.0, pRet = -1.0;
        const bool retTestValid =
            liveStats.n >= kMinDaysForReturnTest && base.dailyReturns.sd > 0.0;
        if (retTestValid) {
            zRet = (liveStats.mean - base.dailyReturns.mean) /
                   (base.dailyReturns.sd / std::sqrt(static_cast<double>(liveStats.n)));
            pRet = lowerTailP(zRet);
        }

        // (3) Volatility sanity: live daily sd vs baseline daily sd.
        const bool volCheckValid = liveStats.n >= kMinDaysForVolCheck;
        const double volRatio =
            base.dailyReturns.sd > 0.0 ? liveStats.sd / base.dailyReturns.sd : 0.0;

        // (4) Closed-trade rate vs baseline (Poisson approximation). Entries
        //     are excluded on purpose: day-one position establishment is a
        //     burst by design.
        const double expectedClosed = base.tradesPerYear * elapsedYears;
        double zRate = 0.0;
        const bool rateTestValid = live.exits >= kMinClosedForRateTest ||
                                   expectedClosed >= kMinClosedForRateTest;
        if (expectedClosed > 0.0) {
            zRate = (live.exits - expectedClosed) / std::sqrt(expectedClosed);
        }

        const Stats liveHold = statsOf(live.closedHoldingDays);

        // ---- verdict ------------------------------------------------------
        std::string health;
        std::string why;
        if (ddBreach) {
            health = "SYSTEM HEALTH: REGIME DRIFT DETECTED";
            why    = "live drawdown exceeds the backtest's 33-year worst case";
        } else if (live.killSwitchSeen) {
            health = "SYSTEM HEALTH: REGIME DRIFT DETECTED";
            why    = "kill switch engaged in live logs — manual review required";
        } else if (retTestValid && pRet >= 0.0 && pRet < 0.05) {
            health = "SYSTEM HEALTH: REGIME DRIFT DETECTED";
            why    = "live mean return significantly below backtest (p < 0.05)";
        } else if (rateTestValid && std::fabs(zRate) > 3.0) {
            health = "SYSTEM HEALTH: REGIME DRIFT DETECTED";
            why    = "live trade frequency far outside backtest expectation";
        } else if (!retTestValid) {
            health = "SYSTEM HEALTH: ACCUMULATING BASELINE";
            why    = "no statistical verdict yet (" + std::to_string(liveStats.n) +
                     "/" + std::to_string(kMinDaysForReturnTest) +
                     " live return-days); mechanical checks all pass";
        } else {
            health = "SYSTEM HEALTH: NORMAL";
            why    = "live behavior consistent with the backtest plateau";
        }

        // ---- report -------------------------------------------------------
        std::cout << "\n================== QUANTBOT TRADE AUDITOR ==================\n";
        std::cout << " Live (paper) period   " << firstDay << " .. " << lastDay
                  << "  (" << liveDays << " trading day"
                  << (liveDays == 1 ? "" : "s") << ")\n";
        std::cout << " Live equity           " << fmtNum(live.firstEquity) << " -> "
                  << fmtNum(live.lastEquity) << "  ("
                  << fmtNum((live.firstEquity > 0.0
                                 ? (live.lastEquity / live.firstEquity - 1.0) * 100.0
                                 : 0.0),
                            2)
                  << " %)\n";
        std::cout << " Live drawdown         current " << fmtNum(live.currentDrawdownPct, 1)
                  << " %   worst " << fmtNum(live.maxDrawdownPct, 1)
                  << " %   backtest worst " << fmtNum(base.metrics.maxDrawdownPct, 1)
                  << " %   [" << (ddBreach ? "BREACH" : "OK") << "]\n";
        std::cout << " Trade events          " << live.entries << " entries / "
                  << live.exits << " exits  (open carried: "
                  << live.entries - live.exits << ")\n";
        std::cout << " Closed-trade rate     " << live.exits << " observed vs "
                  << fmtNum(expectedClosed, 1) << " expected ("
                  << fmtNum(base.tradesPerYear, 1) << "/yr)   "
                  << (rateTestValid ? ("z=" + fmtNum(zRate, 1))
                                    : std::string("[n too small]"))
                  << "\n";
        std::cout << " Avg holding (closed)  "
                  << (liveHold.n > 0 ? fmtNum(liveHold.mean, 1) + " days"
                                     : std::string("n/a"))
                  << " vs backtest " << fmtNum(base.avgHoldingDays, 1) << " days\n";

        std::cout << "--- Baseline (base config + " << variants << " variants, seed "
                  << seed << ") ---\n";
        if (!plateauCagr.empty()) {
            std::cout << " Plateau CAGR          median "
                      << fmtNum(plateauCagr[plateauCagr.size() / 2], 1) << " %   IQR ["
                      << fmtNum(plateauCagr[plateauCagr.size() / 4], 1) << " %, "
                      << fmtNum(plateauCagr[(plateauCagr.size() * 3) / 4], 1)
                      << " %]  (" << plateauCagr.size() << " surviving variants)\n";
        }
        std::cout << " Base daily return     mean "
                  << fmtNum(base.dailyReturns.mean * 100.0, 3) << " %   sd "
                  << fmtNum(base.dailyReturns.sd * 100.0, 2) << " %   (CAGR "
                  << fmtNum(base.cagrPct, 1) << " %)\n";

        std::cout << "--- Statistical drift tests ---\n";
        if (retTestValid) {
            std::cout << " Mean-return Z-test    z=" << fmtNum(zRet, 2)
                      << "   one-sided p=" << fmtNum(pRet, 3)
                      << (pRet < 0.05 ? "   [DECAY FLAGGED]" : "   [PASS]") << "\n";
        } else {
            std::cout << " Mean-return Z-test    needs >= " << kMinDaysForReturnTest
                      << " live return-days (have " << liveStats.n << ")   p=n/a\n";
        }
        if (volCheckValid) {
            std::cout << " Volatility ratio      live sd / backtest sd = "
                      << fmtNum(volRatio, 2)
                      << (volRatio > 2.0 ? "   [ELEVATED]" : "   [PASS]") << "\n";
        } else {
            std::cout << " Volatility ratio      needs >= " << kMinDaysForVolCheck
                      << " live return-days (have " << liveStats.n << ")\n";
        }
        std::cout << " Drawdown breach       live worst "
                  << fmtNum(live.maxDrawdownPct, 1) << " % vs backtest worst "
                  << fmtNum(base.metrics.maxDrawdownPct, 1) << " %   ["
                  << (ddBreach ? "FAIL" : "PASS") << "]\n";

        std::cout << "============================================================\n "
                  << health << "\n (" << why << ")\n"
                  << "============================================================\n";
        return ddBreach ? 2 : 0;
    } catch (const std::exception& e) {
        std::cerr << "FATAL: " << e.what() << "\n";
        return 1;
    }
}
