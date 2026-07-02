//
// indicator_verify.cpp — Parity + benchmark harness for the O(1) incremental
// indicator engine (IncrementalIndicators.hpp).
//
//   indverify [--cache data_cache/SPY.bars] [--csv data/SPY.csv]
//
// Two jobs, both mandatory before the incremental engine may ever be wired
// into the trading pipeline:
//
//   1. PARITY — run batch (Indicators.hpp) and incremental side by side over
//      the full series and report the maximum absolute difference at every
//      index where the batch value is valid. EMA/ATR/ADX replicate the batch
//      operation order exactly, so the expected difference is 0.0 (bit-equal),
//      not merely "small". SMA and RSI are checked against naive references
//      computed here.
//
//   2. BENCHMARK — measure the cost the live sweep actually pays today: a
//      full 300-bar window recomputation of EMA(20)+EMA(50)+EMA(200)+ATR(14)
//      +ADX(14) per step (what Strategy::evaluate does), against the same
//      five indicators advanced incrementally in O(1) per step.
//
// Exit code 0 = all parity checks passed; 1 = any failure.
//

#include "Backtest.hpp"
#include "Indicators.hpp"
#include "IncrementalIndicators.hpp"
#include "Logger.hpp"
#include "RegimeFeatures.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace {

struct ParityResult {
    const char* name;
    double      maxAbsDiff{0.0};
    long long   compared{0};
    bool        pass{false};
};

constexpr double kTolerance = 1e-9; // generous; EMA/ATR/ADX should print 0

// Naive reference SMA: full re-sum per index (no rolling state to drift).
std::vector<double> naiveSma(const std::vector<double>& v, int period) {
    std::vector<double> out(v.size(), 0.0);
    if (period <= 0 || v.size() < static_cast<std::size_t>(period)) return out;
    for (std::size_t i = period - 1; i < v.size(); ++i) {
        double s = 0.0;
        for (std::size_t k = i + 1 - period; k <= i; ++k) s += v[k];
        out[i] = s / period;
    }
    return out;
}

// Naive reference Wilder RSI, written independently of the incremental class.
std::vector<double> naiveRsi(const std::vector<double>& v, int period) {
    std::vector<double> out(v.size(), 0.0);
    if (period <= 0 || v.size() <= static_cast<std::size_t>(period)) return out;
    double avgGain = 0.0, avgLoss = 0.0;
    for (int i = 1; i <= period; ++i) {
        const double d = v[i] - v[i - 1];
        if (d > 0.0) avgGain += d; else avgLoss += -d;
    }
    avgGain /= period;
    avgLoss /= period;
    auto rsiOf = [](double g, double l) {
        return l <= 0.0 ? 100.0 : 100.0 - 100.0 / (1.0 + g / l);
    };
    out[period] = rsiOf(avgGain, avgLoss);
    for (std::size_t i = period + 1; i < v.size(); ++i) {
        const double d = v[i] - v[i - 1];
        const double gain = d > 0.0 ? d : 0.0;
        const double loss = d < 0.0 ? -d : 0.0;
        avgGain = (avgGain * (period - 1) + gain) / period;
        avgLoss = (avgLoss * (period - 1) + loss) / period;
        out[i] = rsiOf(avgGain, avgLoss);
    }
    return out;
}

// Sample standard deviation (n-1) of v[lo, hi) — two-pass reference.
double naiveStd(const std::vector<double>& v, std::size_t lo, std::size_t hi) {
    const std::size_t n = hi - lo;
    if (n < 2) return 0.0;
    double mean = 0.0;
    for (std::size_t i = lo; i < hi; ++i) mean += v[i];
    mean /= static_cast<double>(n);
    double ss = 0.0;
    for (std::size_t i = lo; i < hi; ++i) ss += (v[i] - mean) * (v[i] - mean);
    double var = ss / static_cast<double>(n - 1);
    if (var < 0.0) var = 0.0;
    return std::sqrt(var);
}

void report(ParityResult& r) {
    r.pass = r.maxAbsDiff <= kTolerance;
    std::printf("  %-28s %-6s maxAbsDiff=%.3e over %lld points%s\n",
                r.name, r.pass ? "PASS" : "FAIL", r.maxAbsDiff, r.compared,
                r.maxAbsDiff == 0.0 ? "  (bit-identical)" : "");
}

} // namespace

int main(int argc, char* argv[]) {
    Logger::instance().setConsoleQuiet(true);

    std::string cachePath = "data_cache/SPY.bars";
    std::string csvPath   = "data/SPY.csv";
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--cache" && i + 1 < argc) cachePath = argv[++i];
        else if (a == "--csv" && i + 1 < argc) csvPath = argv[++i];
    }

    std::vector<Bar> bars;
    std::string source;
    if (std::filesystem::exists(cachePath)) {
        bars = loadBarsFromCache(cachePath);
        source = cachePath;
    } else if (std::filesystem::exists(csvPath)) {
        bars = loadBarsFromCsv(csvPath);
        source = csvPath;
    } else {
        bars = generateSyntheticBars("SYN", 20000, "1Day", 42);
        source = "synthetic (no cache/CSV found — parity still valid, "
                 "benchmark less representative)";
    }
    std::printf("indverify: %zu bars from %s\n\n", bars.size(), source.c_str());
    if (bars.size() < 1000) {
        std::printf("FAIL: need at least 1000 bars for a meaningful check.\n");
        return 1;
    }

    std::vector<double> closes;
    closes.reserve(bars.size());
    for (const Bar& b : bars) closes.push_back(b.close);
    const BarView view{bars.data(), bars.size()};

    // ----------------------------------------------------------------- parity
    std::printf("PARITY (batch reference vs incremental, full series)\n");

    const int emaPeriods[] = {20, 50, 200};
    bool allPass = true;

    for (const int p : emaPeriods) {
        const auto batch = indicators::ema(closes, p);
        inc::EMA e(p);
        ParityResult r{p == 20 ? "EMA(20)" : p == 50 ? "EMA(50)" : "EMA(200)"};
        for (std::size_t i = 0; i < closes.size(); ++i) {
            e.update(closes[i]);
            if (!batch.empty() && i >= static_cast<std::size_t>(p - 1) && e.valid()) {
                r.maxAbsDiff = std::max(r.maxAbsDiff, std::fabs(batch[i] - e.value()));
                ++r.compared;
            }
        }
        report(r);
        allPass = allPass && r.pass;
    }

    {
        const int p = 14;
        const auto batch = indicators::atr(view, p);
        inc::WilderATR a(p);
        ParityResult r{"ATR(14) Wilder"};
        for (std::size_t i = 0; i < bars.size(); ++i) {
            a.update(bars[i]);
            if (!batch.empty() && i >= static_cast<std::size_t>(p) && a.valid()) {
                r.maxAbsDiff = std::max(r.maxAbsDiff, std::fabs(batch[i] - a.value()));
                ++r.compared;
            }
        }
        report(r);
        allPass = allPass && r.pass;
    }

    {
        const int p = 14;
        const auto batch = indicators::adx(view, p);
        inc::ADX x(p);
        ParityResult r{"ADX(14) Wilder"};
        for (std::size_t i = 0; i < bars.size(); ++i) {
            x.update(bars[i]);
            if (!batch.empty() && i >= static_cast<std::size_t>(2 * p - 1) && x.valid()) {
                r.maxAbsDiff = std::max(r.maxAbsDiff, std::fabs(batch[i] - x.value()));
                ++r.compared;
            }
        }
        report(r);
        allPass = allPass && r.pass;
    }

    {
        const int p = 20;
        const auto ref = naiveSma(closes, p);
        inc::SMA s(p);
        ParityResult r{"SMA(20) rolling+resync"};
        for (std::size_t i = 0; i < closes.size(); ++i) {
            s.update(closes[i]);
            if (i >= static_cast<std::size_t>(p - 1) && s.valid()) {
                r.maxAbsDiff = std::max(r.maxAbsDiff, std::fabs(ref[i] - s.value()));
                ++r.compared;
            }
        }
        report(r);
        allPass = allPass && r.pass;
    }

    {
        const int p = 14;
        const auto ref = naiveRsi(closes, p);
        inc::RSI rsi(p);
        ParityResult r{"RSI(14) Wilder"};
        for (std::size_t i = 0; i < closes.size(); ++i) {
            rsi.update(closes[i]);
            if (i >= static_cast<std::size_t>(p) && rsi.valid()) {
                r.maxAbsDiff = std::max(r.maxAbsDiff, std::fabs(ref[i] - rsi.value()));
                ++r.compared;
            }
        }
        report(r);
        allPass = allPass && r.pass;
    }

    // ------------------------------------------------- regime feature parity
    // RegimeFeatureSet (RegimeFeatures.hpp) advanced O(1) vs naive O(N) batch
    // references for each of the five oriented [0,1] features. EMA/ADX legs are
    // bit-identical (they reuse the proven incremental classes via the batch
    // refs); vol legs agree to float epsilon (rolling vs two-pass std).
    {
        const auto e50  = indicators::ema(closes, 50);
        const auto e200 = indicators::ema(closes, 200);
        const auto e20  = indicators::ema(closes, 20);
        const auto adxB = indicators::adx(view, 14);
        std::vector<double> rets(bars.size(), 0.0);
        for (std::size_t i = 1; i < bars.size(); ++i)
            rets[i] = bars[i].close / bars[i - 1].close - 1.0;

        regime::RegimeFeatureSet fs; // default windows: 14,50,200,20,252,20,20
        ParityResult rTS{"Regime f0 trend_strength"};
        ParityResult rTD{"Regime f1 trend_direction"};
        ParityResult rVC{"Regime f2 vol_calm"};
        ParityResult rMO{"Regime f3 momentum"};
        ParityResult rBR{"Regime f4 breadth"};
        for (std::size_t i = 0; i < bars.size(); ++i) {
            fs.update(bars[i]);
            if (!fs.valid()) continue;
            const double bTS = std::min(1.0, std::max(0.0, adxB[i] / regime::kAdxScale));
            const double bTD = regime::logistic(
                regime::kDirectionGain * (e50[i] / e200[i] - 1.0));
            const double vol20  = naiveStd(rets, i - 19, i + 1);
            const double vol252 = naiveStd(rets, i - 251, i + 1);
            const double ratio  = vol252 > 0.0 ? vol20 / vol252 : 1.0;
            const double bVC = regime::logistic(-regime::kVolGain * (ratio - 1.0));
            int up = 0;
            for (std::size_t k = i - 19; k <= i; ++k)
                if (bars[k].close > bars[k].open) ++up;
            const double bMO = static_cast<double>(up) / 20.0;
            const double bBR = regime::logistic(
                regime::kBreadthGain * (bars[i].close / e20[i] - 1.0));

            const auto f = fs.features();
            rTS.maxAbsDiff = std::max(rTS.maxAbsDiff, std::fabs(f[0] - bTS)); ++rTS.compared;
            rTD.maxAbsDiff = std::max(rTD.maxAbsDiff, std::fabs(f[1] - bTD)); ++rTD.compared;
            rVC.maxAbsDiff = std::max(rVC.maxAbsDiff, std::fabs(f[2] - bVC)); ++rVC.compared;
            rMO.maxAbsDiff = std::max(rMO.maxAbsDiff, std::fabs(f[3] - bMO)); ++rMO.compared;
            rBR.maxAbsDiff = std::max(rBR.maxAbsDiff, std::fabs(f[4] - bBR)); ++rBR.compared;
        }
        std::printf("\nREGIME FEATURE PARITY (incremental vs naive batch)\n");
        report(rTS); report(rTD); report(rVC); report(rMO); report(rBR);
        allPass = allPass && rTS.pass && rTD.pass && rVC.pass && rMO.pass && rBR.pass;
    }

    // -------------------------------------------------------------- benchmark
    // Reproduce the cost Strategy::evaluate pays per tick today: recompute
    // EMA(20)+EMA(50)+EMA(200)+ATR(14)+ADX(14) over a trailing 300-bar window.
    std::printf("\nBENCHMARK (per-step indicator cost, window W=300)\n");
    const std::size_t W = 300;
    const std::size_t steps = std::min<std::size_t>(bars.size() - W, 5000);
    using clk = std::chrono::steady_clock;

    double sinkBatch = 0.0;
    const auto t0 = clk::now();
    {
        std::vector<double> wCloses(W);
        for (std::size_t s = 0; s < steps; ++s) {
            const std::size_t begin = s; // sliding window [begin, begin+W)
            for (std::size_t k = 0; k < W; ++k) wCloses[k] = closes[begin + k];
            const BarView wView{bars.data() + begin, W};
            const auto f = indicators::ema(wCloses, 20);
            const auto sl = indicators::ema(wCloses, 50);
            const auto tr = indicators::ema(wCloses, 200);
            const auto at = indicators::atr(wView, 14);
            const auto ax = indicators::adx(wView, 14);
            sinkBatch += f.back() + sl.back() + tr.back() + at.back() + ax.back();
        }
    }
    const auto t1 = clk::now();

    double sinkInc = 0.0;
    const auto t2 = clk::now();
    {
        inc::SymbolIndicators si(20, 50, 200, 14, 14);
        for (std::size_t i = 0; i < W + steps; ++i) {
            si.update(bars[i]);
            if (i >= W) {
                sinkInc += si.emaFast.value() + si.emaSlow.value() +
                           si.emaTrend.value() + si.atr.value() + si.adx.value();
            }
        }
    }
    const auto t3 = clk::now();

    const double nsBatch =
        std::chrono::duration<double, std::nano>(t1 - t0).count() / steps;
    const double nsInc =
        std::chrono::duration<double, std::nano>(t3 - t2).count() / steps;
    std::printf("  batch window recompute : %10.0f ns/step\n", nsBatch);
    std::printf("  incremental O(1)       : %10.0f ns/step\n", nsInc);
    std::printf("  speedup                : %10.1fx\n", nsBatch / nsInc);
    // The sinks stop the optimizer from deleting either loop; printing them
    // (at full noise) also documents that both paths computed real values.
    std::printf("  (checksums: batch=%.6e inc=%.6e)\n", sinkBatch, sinkInc);

    std::printf("\n%s\n", allPass ? "ALL PARITY CHECKS PASSED"
                                  : "PARITY FAILURE — DO NOT INTEGRATE");
    return allPass ? 0 : 1;
}
