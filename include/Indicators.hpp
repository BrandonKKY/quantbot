#pragma once
//
// Indicators.hpp — Pure indicator math over Bar series. No I/O, no state.
// All functions return a vector aligned 1:1 with the input bars; entries
// inside the warm-up window are left as 0 and must not be consumed.
//

#include "Types.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace indicators {

// Exponential Moving Average.
// Seeded with the SMA of the first `period` values (the standard convention),
// then EMA_t = (value_t - EMA_{t-1}) * k + EMA_{t-1}, k = 2 / (period + 1).
// Valid from index period-1.
inline std::vector<double> ema(const std::vector<double>& values, int period) {
    std::vector<double> out;
    if (period <= 0 || values.size() < static_cast<std::size_t>(period)) return out;

    out.assign(values.size(), 0.0);
    double seed = 0.0;
    for (int i = 0; i < period; ++i) seed += values[i];
    out[period - 1] = seed / period;

    const double k = 2.0 / (period + 1);
    for (std::size_t i = period; i < values.size(); ++i) {
        out[i] = (values[i] - out[i - 1]) * k + out[i - 1];
    }
    return out;
}

// Average True Range with Wilder smoothing.
//   TR_t  = max(high-low, |high-prevClose|, |low-prevClose|)
//   ATR_p = SMA(TR, period)                              (seed)
//   ATR_t = (ATR_{t-1} * (period-1) + TR_t) / period     (afterwards)
// Valid from index period.
inline std::vector<double> atr(BarView bars, int period) {
    std::vector<double> out;
    if (period <= 0 || bars.size() <= static_cast<std::size_t>(period)) return out;

    std::vector<double> tr(bars.size(), 0.0);
    tr[0] = bars[0].high - bars[0].low;
    for (std::size_t i = 1; i < bars.size(); ++i) {
        const double hl = bars[i].high - bars[i].low;
        const double hc = std::fabs(bars[i].high - bars[i - 1].close);
        const double lc = std::fabs(bars[i].low  - bars[i - 1].close);
        tr[i] = std::max({hl, hc, lc});
    }

    out.assign(bars.size(), 0.0);
    double seed = 0.0;
    for (int i = 1; i <= period; ++i) seed += tr[i];
    out[period] = seed / period;
    for (std::size_t i = period + 1; i < bars.size(); ++i) {
        out[i] = (out[i - 1] * (period - 1) + tr[i]) / period;
    }
    return out;
}

// Average Directional Index (Wilder). Measures trend STRENGTH (0..100)
// regardless of direction; readings below ~20 indicate a ranging market
// where crossover systems whipsaw. Valid from index 2*period - 1; callers
// should supply at least 2*period + 1 bars.
inline std::vector<double> adx(BarView bars, int period) {
    std::vector<double> out;
    const std::size_t n = bars.size();
    if (period <= 0 || n < static_cast<std::size_t>(2 * period + 1)) return out;

    std::vector<double> tr(n, 0.0), pdm(n, 0.0), mdm(n, 0.0);
    for (std::size_t i = 1; i < n; ++i) {
        const double upMove   = bars[i].high - bars[i - 1].high;
        const double downMove = bars[i - 1].low - bars[i].low;
        pdm[i] = (upMove > downMove && upMove > 0.0) ? upMove : 0.0;
        mdm[i] = (downMove > upMove && downMove > 0.0) ? downMove : 0.0;
        tr[i] = std::max({bars[i].high - bars[i].low,
                          std::fabs(bars[i].high - bars[i - 1].close),
                          std::fabs(bars[i].low  - bars[i - 1].close)});
    }

    auto dxOf = [](double smTR, double smP, double smM) {
        if (smTR <= 0.0) return 0.0;
        const double diP = 100.0 * smP / smTR;
        const double diM = 100.0 * smM / smTR;
        const double sum = diP + diM;
        return sum <= 0.0 ? 0.0 : 100.0 * std::fabs(diP - diM) / sum;
    };

    // Wilder running sums: sm_t = sm_{t-1} - sm_{t-1}/period + x_t
    std::vector<double> dx(n, 0.0);
    double smTR = 0.0, smP = 0.0, smM = 0.0;
    for (int i = 1; i <= period; ++i) { smTR += tr[i]; smP += pdm[i]; smM += mdm[i]; }
    dx[period] = dxOf(smTR, smP, smM);
    for (std::size_t i = period + 1; i < n; ++i) {
        smTR = smTR - smTR / period + tr[i];
        smP  = smP  - smP  / period + pdm[i];
        smM  = smM  - smM  / period + mdm[i];
        dx[i] = dxOf(smTR, smP, smM);
    }

    out.assign(n, 0.0);
    double seed = 0.0;
    for (int i = period; i < 2 * period; ++i) seed += dx[i];
    out[2 * period - 1] = seed / period;
    for (std::size_t i = 2 * period; i < n; ++i) {
        out[i] = (out[i - 1] * (period - 1) + dx[i]) / period;
    }
    return out;
}

} // namespace indicators
