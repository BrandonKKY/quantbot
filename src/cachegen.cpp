//
// cachegen.cpp — Liquid-universe selector + binary bar-cache generator.
//
//   cachegen [--tickers FILE] [--data DIR] [--out DIR]
//            [--min-years 20] [--min-dollar-vol 20000000] [--max-n 100]
//
// For every nominated ticker with a CSV in --data:
//   * compute history length and trailing 30-bar average DOLLAR volume
//     (close x shares — the number that actually bounds slippage),
//   * write a binary QBARS1 cache to --out/<SYM>.bars,
//   * apply the liquidity/history filters.
// Output: --out/universe_100.txt = top --max-n equity passers ranked by
// dollar volume (ETFs cached but excluded from the equity universe), plus
// a full inclusion/exclusion report on stdout.
//
// Survivorship note, stamped here on purpose: this universe is built from
// TODAY'S surviving mega-caps. Backtests over it inherit survivorship bias
// (roughly +1.5-2%/yr of flattery). Results are usable for RELATIVE
// comparisons between strategies, not as absolute return forecasts.
//
// Completely offline; never touches the live trading path.
//

#include "Backtest.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <set>
#include <string>
#include <vector>

namespace {

// Cached if present, but never ranked into the equity universe.
const std::set<std::string> kNonEquity = {"SPY", "QQQ",    "IWM",   "GLD",  "EFA",
                                          "IEF", "BTCUSD", "LEV2X", "LEV3X"};

struct Candidate {
    std::string symbol;
    int         bars{0};
    double      years{0.0};
    double      avgDollarVol{0.0}; // trailing 30 bars
    bool        cached{false};
    std::string status;
};

long long dateToDays(const std::string& iso) {
    int y = 0, m = 0, d = 0;
    if (std::sscanf(iso.c_str(), "%4d-%2d-%2d", &y, &m, &d) != 3) return -1;
    y -= m <= 2;
    const long long era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153u * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<long long>(doe) - 719468;
}

} // namespace

int main(int argc, char* argv[]) {
    try {
        std::string tickerFile   = "scripts/liquid100_candidates.txt";
        std::string dataDir      = "data";
        std::string outDir       = "data_cache";
        double      minYears     = 20.0;
        double      minDollarVol = 2.0e7;
        int         maxN         = 100;

        for (int i = 1; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--tickers" && i + 1 < argc)             tickerFile = argv[++i];
            else if (a == "--data" && i + 1 < argc)           dataDir = argv[++i];
            else if (a == "--out" && i + 1 < argc)            outDir = argv[++i];
            else if (a == "--min-years" && i + 1 < argc)      minYears = std::stod(argv[++i]);
            else if (a == "--min-dollar-vol" && i + 1 < argc) minDollarVol = std::stod(argv[++i]);
            else if (a == "--max-n" && i + 1 < argc)          maxN = std::stoi(argv[++i]);
            else if (a == "--help") {
                std::cout << "usage: cachegen [--tickers FILE] [--data DIR] [--out DIR]\n"
                             "                [--min-years Y] [--min-dollar-vol $]"
                             " [--max-n N]\n";
                return 0;
            }
        }

        std::vector<std::string> tickers;
        {
            std::ifstream f(tickerFile);
            if (!f) throw std::runtime_error("cannot open ticker file " + tickerFile);
            std::string line;
            while (std::getline(f, line)) {
                while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                    line.pop_back();
                if (line.empty() || line[0] == '#') continue;
                tickers.push_back(line);
            }
        }
        std::filesystem::create_directories(outDir);

        std::vector<Candidate> all;
        for (const std::string& sym : tickers) {
            Candidate c;
            c.symbol = sym;
            const std::string csv = dataDir + "/" + sym + ".csv";
            if (!std::filesystem::exists(csv)) {
                c.status = "NO DATA (download failed/missing)";
                all.push_back(c);
                continue;
            }
            std::vector<Bar> bars;
            try {
                bars = loadBarsFromCsv(csv);
            } catch (const std::exception& e) {
                c.status = std::string("PARSE ERROR: ") + e.what();
                all.push_back(c);
                continue;
            }
            c.bars = static_cast<int>(bars.size());
            if (bars.size() < 60) {
                c.status = "TOO LITTLE DATA";
                all.push_back(c);
                continue;
            }
            const long long d0 = dateToDays(bars.front().timestamp.substr(0, 10));
            const long long d1 = dateToDays(bars.back().timestamp.substr(0, 10));
            c.years = (d1 > d0 && d0 >= 0) ? (d1 - d0) / 365.25 : 0.0;

            double dv = 0.0;
            const std::size_t lookback = std::min<std::size_t>(30, bars.size());
            for (std::size_t i = bars.size() - lookback; i < bars.size(); ++i) {
                dv += bars[i].close * static_cast<double>(bars[i].volume);
            }
            c.avgDollarVol = dv / lookback;

            writeBarsCache(outDir + "/" + sym + ".bars", bars);
            c.cached = true;

            const bool isEquity = kNonEquity.count(sym) == 0;
            if (!isEquity) {
                c.status = "CACHED (ETF/non-equity, not ranked)";
            } else if (c.years < minYears) {
                c.status = "EXCLUDED: history " + fmtNum(c.years, 1) + "y < " +
                           fmtNum(minYears, 0) + "y";
            } else if (c.avgDollarVol < minDollarVol) {
                c.status = "EXCLUDED: $vol " + fmtNum(c.avgDollarVol / 1e6, 1) +
                           "M < " + fmtNum(minDollarVol / 1e6, 0) + "M";
            } else {
                c.status = "PASS";
            }
            all.push_back(c);
        }

        std::vector<Candidate> passers;
        for (const Candidate& c : all) {
            if (c.status == "PASS") passers.push_back(c);
        }
        std::sort(passers.begin(), passers.end(),
                  [](const Candidate& a, const Candidate& b) {
                      return a.avgDollarVol > b.avgDollarVol;
                  });
        if (static_cast<int>(passers.size()) > maxN) passers.resize(maxN);

        {
            std::ofstream uni(outDir + "/universe_100.txt");
            for (const Candidate& c : passers) uni << c.symbol << "\n";
        }

        std::cout << "================== LIQUID UNIVERSE REPORT ==================\n";
        std::cout << " Nominated " << all.size() << "  |  cached "
                  << std::count_if(all.begin(), all.end(),
                                   [](const Candidate& c) { return c.cached; })
                  << "  |  universe " << passers.size() << " (top " << maxN
                  << " by 30-day dollar volume)\n";
        std::cout << " Filters: history >= " << fmtNum(minYears, 0)
                  << "y, avg dollar volume >= $" << fmtNum(minDollarVol / 1e6, 0)
                  << "M/day\n\n";
        std::cout << " " << std::left << std::setw(8) << "symbol" << std::right
                  << std::setw(7) << "bars" << std::setw(8) << "years"
                  << std::setw(12) << "$vol/day" << "   status\n";
        for (const Candidate& c : all) {
            std::cout << " " << std::left << std::setw(8) << c.symbol << std::right
                      << std::setw(7) << c.bars << std::setw(8) << fmtNum(c.years, 1)
                      << std::setw(11) << fmtNum(c.avgDollarVol / 1e6, 0) << "M   "
                      << c.status << "\n";
        }
        std::cout << "\n Universe file: " << outDir << "/universe_100.txt\n";
        std::cout << " SURVIVORSHIP NOTE: built from today's survivors — backtests\n"
                     " over this universe flatter absolute returns by ~1.5-2%/yr.\n"
                     " Use for relative strategy comparisons only.\n";
        std::cout << "============================================================\n";

        int missing = 0;
        for (const Candidate& c : all) {
            if (!c.cached) ++missing;
        }
        return missing > 0 ? 2 : 0;
    } catch (const std::exception& e) {
        std::cerr << "FATAL: " << e.what() << "\n";
        return 1;
    }
}
