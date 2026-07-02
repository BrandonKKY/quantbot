//
// Backtest.cpp — Offline simulation: data loading, fill modeling, metrics.
//

#include "Backtest.hpp"
#include "IncrementalIndicators.hpp"
#include "Logger.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <numeric>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>

namespace {

std::string formatUtc(std::time_t t) {
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[24];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

int weekdayOf(std::time_t t) {
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    return tm.tm_wday;
}

// Howard Hinnant's civil-date algorithms: ISO date <-> days since 1970-01-01.
long long daysFromCivil(int y, int m, int d) {
    y -= m <= 2;
    const long long era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153u * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<long long>(doe) - 719468;
}

void civilFromDays(long long z, int& y, int& m, int& d) {
    z += 719468;
    const long long era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const long long yy = static_cast<long long>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
    m = static_cast<int>(mp + (mp < 10 ? 3 : -9));
    y = static_cast<int>(yy + (m <= 2));
}

constexpr char kCacheMagic[8] = {'Q', 'B', 'A', 'R', 'S', '1', '\0', '\0'};

} // namespace

std::string addDaysToDate(const std::string& isoDate, int days) {
    int y = 0, m = 0, d = 0;
    if (std::sscanf(isoDate.c_str(), "%4d-%2d-%2d", &y, &m, &d) != 3) {
        throw std::runtime_error("addDaysToDate: bad date '" + isoDate + "'");
    }
    civilFromDays(daysFromCivil(y, m, d) + days, y, m, d);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", y, m, d);
    return buf;
}

std::shared_ptr<const PreparedData> sliceData(const PreparedData& full,
                                              const std::string& fromDate,
                                              const std::string& toDate) {
    // Delegates to prepareData so a slice is a first-class PreparedData:
    // sorted series, rebuilt timeline, and — when the source had them —
    // freshly baked windowed ATR columns (they are window-relative, so the
    // source's columns cannot simply be copied across a different start).
    std::unordered_map<std::string, std::vector<Bar>> raw;
    for (const auto& kv : full.series) {
        std::vector<Bar> bars;
        for (const Bar& b : kv.second) {
            const std::string day = b.timestamp.substr(0, 10);
            if (day >= fromDate && day <= toDate) bars.push_back(b);
        }
        if (!bars.empty()) raw.emplace(kv.first, std::move(bars));
    }
    return prepareData(std::move(raw), full.atrPeriod, full.atrWindow);
}

// ---------------------------------------------------------------------------
// Data sources
// ---------------------------------------------------------------------------

std::vector<Bar> loadBarsFromCsv(const std::string& path) {
    std::ifstream file(path);
    if (!file) throw std::runtime_error("backtest: cannot open CSV " + path);

    std::vector<Bar> bars;
    std::string line;
    int lineNo = 0;
    while (std::getline(file, line)) {
        ++lineNo;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        // Header row: first field doesn't start with a digit ("Date,Open,..."
        // from Stooq, "timestamp,open,..." from Alpaca exports, etc.)
        if (lineNo == 1 && !std::isdigit(static_cast<unsigned char>(line[0]))) continue;

        std::vector<std::string> fields;
        std::stringstream ss(line);
        std::string field;
        while (std::getline(ss, field, ',')) fields.push_back(field);
        if (fields.size() < 6) {
            throw std::runtime_error("backtest: " + path + " line " +
                                     std::to_string(lineNo) +
                                     ": expected timestamp,open,high,low,close,volume");
        }
        Bar b;
        b.timestamp = fields[0];
        if (b.timestamp.size() < 10 || b.timestamp[4] != '-' || b.timestamp[7] != '-') {
            throw std::runtime_error("backtest: " + path + " line " +
                                     std::to_string(lineNo) +
                                     ": timestamp must start with YYYY-MM-DD");
        }
        try {
            b.open   = std::stod(fields[1]);
            b.high   = std::stod(fields[2]);
            b.low    = std::stod(fields[3]);
            b.close  = std::stod(fields[4]);
            b.volume = static_cast<std::uint64_t>(std::stod(fields[5]));
        } catch (const std::exception&) {
            throw std::runtime_error("backtest: " + path + " line " +
                                     std::to_string(lineNo) + ": numeric parse error");
        }
        bars.push_back(std::move(b));
    }
    std::sort(bars.begin(), bars.end(),
              [](const Bar& a, const Bar& b) { return a.timestamp < b.timestamp; });
    return bars;
}

void writeBarsCache(const std::string& path, const std::vector<Bar>& bars) {
    std::ofstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cache: cannot write " + path);

    const std::uint32_t count = static_cast<std::uint32_t>(bars.size());
    std::vector<std::int32_t> days(count);
    std::vector<double> o(count), h(count), l(count), c(count), v(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        int yy = 0, mm = 0, dd = 0;
        if (std::sscanf(bars[i].timestamp.c_str(), "%4d-%2d-%2d", &yy, &mm, &dd) != 3) {
            throw std::runtime_error("cache: bad timestamp '" + bars[i].timestamp +
                                     "' in " + path);
        }
        days[i] = static_cast<std::int32_t>(daysFromCivil(yy, mm, dd));
        o[i] = bars[i].open;
        h[i] = bars[i].high;
        l[i] = bars[i].low;
        c[i] = bars[i].close;
        v[i] = static_cast<double>(bars[i].volume);
    }
    f.write(kCacheMagic, sizeof(kCacheMagic));
    f.write(reinterpret_cast<const char*>(&count), sizeof(count));
    auto writeArr = [&f](const void* p, std::size_t bytes) {
        f.write(reinterpret_cast<const char*>(p), static_cast<std::streamsize>(bytes));
    };
    writeArr(days.data(), count * sizeof(std::int32_t));
    writeArr(o.data(), count * sizeof(double));
    writeArr(h.data(), count * sizeof(double));
    writeArr(l.data(), count * sizeof(double));
    writeArr(c.data(), count * sizeof(double));
    writeArr(v.data(), count * sizeof(double));
    if (!f) throw std::runtime_error("cache: short write to " + path);
}

std::vector<Bar> loadBarsFromCache(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cache: cannot open " + path);

    char magic[8] = {};
    std::uint32_t count = 0;
    f.read(magic, sizeof(magic));
    f.read(reinterpret_cast<char*>(&count), sizeof(count));
    if (!f || std::memcmp(magic, kCacheMagic, sizeof(magic)) != 0) {
        throw std::runtime_error("cache: bad header in " + path);
    }
    std::vector<std::int32_t> days(count);
    std::vector<double> o(count), h(count), l(count), c(count), v(count);
    auto readArr = [&f, &path](void* p, std::size_t bytes) {
        f.read(reinterpret_cast<char*>(p), static_cast<std::streamsize>(bytes));
        if (!f) throw std::runtime_error("cache: truncated file " + path);
    };
    readArr(days.data(), count * sizeof(std::int32_t));
    readArr(o.data(), count * sizeof(double));
    readArr(h.data(), count * sizeof(double));
    readArr(l.data(), count * sizeof(double));
    readArr(c.data(), count * sizeof(double));
    readArr(v.data(), count * sizeof(double));

    std::vector<Bar> bars;
    bars.reserve(count);
    char buf[16];
    for (std::uint32_t i = 0; i < count; ++i) {
        int yy = 0, mm = 0, dd = 0;
        civilFromDays(days[i], yy, mm, dd);
        std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", yy, mm, dd);
        Bar b;
        b.timestamp = buf;
        b.open   = o[i];
        b.high   = h[i];
        b.low    = l[i];
        b.close  = c[i];
        b.volume = static_cast<std::uint64_t>(v[i]);
        bars.push_back(std::move(b));
    }
    return bars;
}

std::vector<Bar> generateSyntheticBars(const std::string& symbol,
                                       int count,
                                       const std::string& timeframe,
                                       unsigned seed) {
    std::mt19937 rng(seed ^ static_cast<unsigned>(
                                std::hash<std::string>{}(symbol) & 0xffffffffu));
    std::normal_distribution<double>       z(0.0, 1.0);
    std::uniform_int_distribution<int>     regimeLenDist(150, 400);
    std::uniform_real_distribution<double> volDist(0.006, 0.020);     // daily vol
    std::uniform_real_distribution<double> driftDist(-0.0012, 0.0016); // daily drift
    std::uniform_real_distribution<double> p0Dist(30.0, 300.0);

    const bool intraday = timeframe.find("Day") == std::string::npos;
    int stepMin = 5;
    if (intraday) {
        try {
            stepMin = timeframe.find("Hour") != std::string::npos
                          ? std::stoi(timeframe) * 60
                          : std::stoi(timeframe);
        } catch (...) {
            stepMin = 5;
        }
    }
    // Scale daily-magnitude regimes down to per-bar magnitude.
    const double volScale   = intraday ? std::sqrt(stepMin / 390.0) : 1.0;
    const double driftScale = intraday ? stepMin / 390.0 : 1.0;

    // Session-aware timestamps (09:30-16:00 UTC-ish grid, weekends skipped)
    // so the RiskManager's daily circuit breaker sees realistic day buckets.
    std::time_t day = 1514764800; // 2018-01-01 00:00 UTC
    int minuteOfDay = 570;        // 09:30
    auto nextTimestamp = [&]() {
        while (weekdayOf(day) == 0 || weekdayOf(day) == 6) day += 86400;
        const std::string s =
            formatUtc(intraday ? day + minuteOfDay * 60 : day + 21 * 3600);
        if (intraday) {
            minuteOfDay += stepMin;
            if (minuteOfDay >= 960) { // past 16:00 -> next session
                minuteOfDay = 570;
                day += 86400;
            }
        } else {
            day += 86400;
        }
        return s;
    };

    double price  = p0Dist(rng);
    double vol    = volDist(rng) * volScale;
    double drift  = driftDist(rng) * driftScale;
    int regimeLeft = regimeLenDist(rng);

    std::vector<Bar> bars;
    bars.reserve(static_cast<std::size_t>(std::max(0, count)));
    for (int i = 0; i < count; ++i) {
        if (--regimeLeft <= 0) {
            regimeLeft = regimeLenDist(rng);
            vol   = volDist(rng) * volScale;
            drift = driftDist(rng) * driftScale;
        }
        const double prevClose = price;
        price = std::max(1.0, prevClose * std::exp(drift + vol * z(rng)));

        Bar b;
        b.timestamp = nextTimestamp();
        b.open      = prevClose * (1.0 + 0.2 * vol * z(rng));
        b.close     = price;
        const double hi = std::max(b.open, b.close);
        const double lo = std::min(b.open, b.close);
        b.high   = hi * (1.0 + std::fabs(0.5 * vol * z(rng)));
        b.low    = lo * (1.0 - std::fabs(0.5 * vol * z(rng)));
        b.volume = static_cast<std::uint64_t>(8.0e5 * std::exp(0.4 * z(rng))) + 1000;
        bars.push_back(std::move(b));
    }
    return bars;
}

double barsPerYearFor(const std::string& timeframe) {
    if (timeframe.find("Day") != std::string::npos) return 252.0;
    try {
        if (timeframe.find("Hour") != std::string::npos)
            return 252.0 * 390.0 / (std::stoi(timeframe) * 60.0);
        if (timeframe.find("Min") != std::string::npos)
            return 252.0 * 390.0 / std::stoi(timeframe);
    } catch (...) {
    }
    return 252.0;
}

// ---------------------------------------------------------------------------
// BacktestBroker
// ---------------------------------------------------------------------------

std::shared_ptr<const PreparedData>
prepareData(std::unordered_map<std::string, std::vector<Bar>> raw,
            int atrPeriod, int atrWindow) {
    auto prepared = std::make_shared<PreparedData>();
    std::set<std::string> stamps; // ISO-8601 strings sort chronologically
    for (auto& entry : raw) {
        std::vector<Bar> bars = std::move(entry.second);
        std::sort(bars.begin(), bars.end(),
                  [](const Bar& a, const Bar& b) { return a.timestamp < b.timestamp; });
        for (const Bar& b : bars) stamps.insert(b.timestamp);
        prepared->series.emplace(entry.first, std::move(bars));
    }
    prepared->timeline.assign(stamps.begin(), stamps.end());
    if (prepared->timeline.empty()) {
        throw std::runtime_error("backtest: no bars supplied");
    }

    if (atrPeriod > 0 && atrWindow > 0) {
        prepared->atrPeriod = atrPeriod;
        prepared->atrWindow = atrWindow;
        const std::size_t window = static_cast<std::size_t>(atrWindow);
        for (const auto& entry : prepared->series) {
            const std::vector<Bar>& bars = entry.second;
            std::vector<double> atr(bars.size(), 0.0);
            // Index i must reproduce the engine's windowed recompute EXACTLY:
            // a fresh WilderATR fed the trailing `window` bars ending at i.
            // While the window is still filling that prefix is one shared
            // incremental pass; once full, every index needs its own pass —
            // the seed bars differ, and that seed difference is precisely
            // why a single full-history series would not be bit-identical.
            inc::WilderATR grow(atrPeriod);
            const std::size_t prefixEnd = std::min(bars.size(), window);
            for (std::size_t i = 0; i < prefixEnd; ++i) {
                grow.update(bars[i]);
                if (grow.valid()) atr[i] = grow.value();
            }
            for (std::size_t i = window; i < bars.size(); ++i) {
                inc::WilderATR a(atrPeriod);
                for (std::size_t j = i + 1 - window; j <= i; ++j) a.update(bars[j]);
                if (a.valid()) atr[i] = a.value();
            }
            prepared->atrSeries.emplace(entry.first, std::move(atr));
        }
    }
    return prepared;
}

BacktestBroker::BacktestBroker(BacktestSettings settings,
                               std::shared_ptr<const PreparedData> data)
    : m_settings(std::move(settings)), m_cash(m_settings.initialCash),
      m_data(std::move(data)) {
    if (!m_data || m_data->timeline.empty()) {
        throw std::runtime_error("backtest: no bars supplied");
    }
    for (const auto& entry : m_data->series) {
        SymbolSeries s;
        s.bars = &entry.second;
        m_series.emplace(entry.first, s);
    }
    m_equity.reserve(m_data->timeline.size());
}

BacktestBroker::BacktestBroker(BacktestSettings settings,
                               std::unordered_map<std::string, std::vector<Bar>> data)
    : BacktestBroker(std::move(settings), prepareData(std::move(data))) {}

bool BacktestBroker::advance() {
    if (m_started) {
        ++m_step;
    } else {
        m_started = true;
        m_step = 0;
    }
    const std::vector<std::string>& timeline = m_data->timeline;
    if (m_step >= timeline.size()) return false;
    const std::string& now = timeline[m_step];

    // Sorted-merge cursor advance: timeline and every series are sorted, so
    // each cursor moves monotonically forward by comparison — no hash
    // lookups. The <= also swallows duplicate timestamps in dirty data
    // instead of stalling on them.
    for (auto& entry : m_series) {
        SymbolSeries& s = entry.second;
        auto next = static_cast<std::size_t>(s.cur + 1);
        while (next < s.bars->size() && (*s.bars)[next].timestamp <= now) {
            s.cur = static_cast<std::ptrdiff_t>(next);
            ++next;
        }
    }

    // 1) Fill orders queued last tick, at this bar's open (no lookahead).
    // Closes fill before entries so rotation-style "sell A, buy B the same
    // bar" has the sale proceeds available for the purchase.
    for (int pass = 0; pass < 2; ++pass) {
        const bool fillCloses = pass == 0;
        for (auto it = m_pending.begin(); it != m_pending.end();) {
            if (it->second.isClose != fillCloses) {
                ++it;
                continue;
            }
            const auto& series = m_series.at(it->first);
            const bool freshBar =
                series.cur >= 0 &&
                (*series.bars)[static_cast<std::size_t>(series.cur)].timestamp == now;
            if (!freshBar) {
                ++it; // symbol has no bar at this timestamp; fill at its next bar
                continue;
            }
            executeFill(it->second, (*series.bars)[static_cast<std::size_t>(series.cur)]);
            it = m_pending.erase(it);
        }
    }

    // 2) Bracket exits on fresh bars (includes the entry bar itself).
    for (auto it = m_lots.begin(); it != m_lots.end();) {
        const auto& series = m_series.at(it->first);
        const bool freshBar =
            series.cur >= 0 &&
            (*series.bars)[static_cast<std::size_t>(series.cur)].timestamp == now;
        const bool closed =
            freshBar &&
            processBracket(it->first, it->second,
                           (*series.bars)[static_cast<std::size_t>(series.cur)]);
        if (closed) m_posDirty = true;
        it = closed ? m_lots.erase(it) : std::next(it);
    }

    m_equity.push_back({now, getAccountEquity()});
    return true;
}

std::string BacktestBroker::currentDate() const {
    if (m_step >= m_data->timeline.size()) return "";
    return m_data->timeline[m_step].substr(0, 10);
}

void BacktestBroker::finalize() {
    for (const auto& entry : m_lots) {
        const auto& series = m_series.at(entry.first);
        const Bar& last = series.bars->back();
        recordExit(entry.first, entry.second, entry.second.qty, last.close,
                   last.timestamp, "end-of-data");
    }
    m_lots.clear();
    m_pending.clear();
    m_posDirty = true;
}

double BacktestBroker::lastClose(const std::string& symbol, double fallback) const {
    const auto it = m_series.find(symbol);
    if (it == m_series.end() || it->second.cur < 0) return fallback;
    return (*it->second.bars)[static_cast<std::size_t>(it->second.cur)].close;
}

double BacktestBroker::getAccountEquity() {
    double equity = m_cash;
    for (const auto& entry : m_lots) {
        equity += entry.second.qty * lastClose(entry.first, entry.second.entryPrice);
    }
    return equity;
}

void BacktestBroker::accrueExternalIncome(double amount) {
    // Synthetic covered-call NET cash flow (premium minus the monthly upside-cap
    // forfeit): lands in cash so it flows into the equity curve and every
    // downstream metric, and is tallied separately so the report can split
    // "option alpha" from "trend alpha". Can be negative on a capped roll.
    m_cash          += amount;
    m_optionsIncome += amount;
}

const std::unordered_map<std::string, Position>& BacktestBroker::getPositions() {
    if (m_posDirty) {
        m_posCache.clear(); // bucket array survives; nodes turn over per trade
        for (const auto& entry : m_lots) {
            Position p;
            p.symbol        = entry.first;
            p.quantity      = entry.second.qty;
            p.avgEntryPrice = entry.second.entryPrice;
            // As-of-entry marks (see header contract): the simulated pipeline
            // reads only quantity/avgEntryPrice, and equity marks to market
            // through getAccountEquity() independently of this cache.
            p.currentPrice  = entry.second.entryPrice;
            p.marketValue   = p.quantity * p.currentPrice;
            p.unrealizedPnL = 0.0;
            m_posCache.emplace(entry.first, std::move(p));
        }
        m_posDirty = false;
    }
    return m_posCache;
}

bool BacktestBroker::placeOrder(const Order& order) {
    if (m_pending.count(order.symbol) != 0) {
        logWarn("[backtest] " + order.symbol + ": order rejected, one already pending");
        return false;
    }
    // NetPosition state machine. Same-direction orders never stack (the engine
    // holds at most one lot per symbol). An OPPOSITE-direction order reduces /
    // closes the held lot and, if its size exceeds the lot, FLIPS through zero
    // to the other side (executeFill). With no lot it is a fresh entry
    // (BUY = long, SELL = short).
    const auto lotIt = m_lots.find(order.symbol);
    const bool hasLot   = lotIt != m_lots.end();
    const bool lotLong  = hasLot && lotIt->second.qty > 0.0;
    const bool lotShort = hasLot && lotIt->second.qty < 0.0;
    if (order.side == OrderSide::SELL && lotShort) return false; // stacking short
    if (order.side == OrderSide::BUY  && lotLong)  return false; // stacking long
    PendingOrder p;
    p.order   = order;
    p.isClose = (order.side == OrderSide::SELL && lotLong) ||  // close/flip a long
                (order.side == OrderSide::BUY  && lotShort);   // cover/flip a short
    if (p.isClose) p.reason = "signal exit";
    m_pending.emplace(order.symbol, std::move(p));
    if (Logger::instance().enabled(LogLevel::Trade)) {
        logTrade("[backtest] queued " + std::string(toString(order.side)) + " " +
                 fmtNum(order.quantity, 0) + " " + order.symbol +
                 " SL=" + fmtNum(order.stopLossPrice) +
                 " TP=" + fmtNum(order.takeProfitPrice));
    }
    return true;
}

BarView BacktestBroker::getHistoricalBars(const std::string& symbol,
                                          const std::string& /*timeframe*/,
                                          int limit) {
    // The timeframe is whatever granularity the supplied data has. The view
    // points straight into the shared immutable series — zero copies; this
    // single change removed the simulation loop's dominant cost.
    const auto it = m_series.find(symbol);
    if (it == m_series.end() || it->second.cur < 0 || limit <= 0) return {};
    const std::vector<Bar>& bars = *it->second.bars;
    const std::size_t end   = static_cast<std::size_t>(it->second.cur) + 1;
    const std::size_t begin = end > static_cast<std::size_t>(limit)
                                  ? end - static_cast<std::size_t>(limit)
                                  : 0;
    return {bars.data() + begin, end - begin};
}

double BacktestBroker::precomputedAtr(const std::string& symbol, int period,
                                      int window) {
    // atrPeriod is 0 when nothing was precomputed, so any real request
    // (period > 0) falls through to the engine's inline recompute.
    if (period != m_data->atrPeriod || window != m_data->atrWindow) return -1.0;
    const auto a = m_data->atrSeries.find(symbol);
    if (a == m_data->atrSeries.end()) return -1.0;
    const auto it = m_series.find(symbol);
    if (it == m_series.end() || it->second.cur < 0) return -1.0;
    return a->second[static_cast<std::size_t>(it->second.cur)];
}

bool BacktestBroker::closePosition(const std::string& symbol, const std::string& reason) {
    const auto p = m_pending.find(symbol);
    if (p != m_pending.end()) {
        if (p->second.isClose) return true; // already closing — idempotent
        m_pending.erase(p);                 // cancel the unfilled entry
    }
    if (m_lots.count(symbol) == 0) return true; // nothing to close
    PendingOrder po;
    po.isClose      = true;
    po.reason       = reason.empty() ? "close" : reason;
    po.order.symbol = symbol;
    po.order.side   = OrderSide::SELL;
    m_pending[symbol] = std::move(po);
    return true;
}

bool BacktestBroker::closeAllPositions() {
    std::vector<std::string> symbols;
    symbols.reserve(m_lots.size());
    for (const auto& entry : m_lots) symbols.push_back(entry.first);
    for (const auto& s : symbols) closePosition(s, "close-all");
    return true;
}

bool BacktestBroker::cancelAllOrders() {
    for (auto it = m_pending.begin(); it != m_pending.end();) {
        it = it->second.isClose ? std::next(it) : m_pending.erase(it);
    }
    return true;
}

void BacktestBroker::executeFill(const PendingOrder& p, const Bar& bar) {
    const double slip = m_settings.slippageBps / 10000.0;
    const std::string& symbol = p.order.symbol;

    if (p.isClose) {
        const auto it = m_lots.find(symbol);
        if (it == m_lots.end()) return; // bracket beat us to it — fine
        OpenLot& lot = it->second;
        // Slippage works against the closer: a long close SELLS below the
        // open, a short cover BUYS above it.
        const double sign = lot.qty >= 0.0 ? -1.0 : 1.0;
        const double px   = bar.open * (1.0 + sign * slip);
        // Partial trim vs full close. A close order carries an explicit qty
        // only when the engine wants to REDUCE (not flatten) the position;
        // closePosition() leaves order.quantity at 0 => full exit, and a qty
        // at/above the held size is also a full exit. The full path is
        // byte-identical to before: closeQtySigned == lot.qty, then erase —
        // which is why the no-trim baselines stay bit-exact.
        const double held    = std::fabs(lot.qty);
        const double wantQty = std::floor(p.order.quantity);
        // closePosition() sends qty 0 => full flatten; an explicit qty below the
        // held size is a partial reduce; at/above it fully closes; STRICTLY
        // above it FLIPS through zero. The no-trim, no-flip baselines are
        // byte-identical (closeQtySigned == lot.qty, then erase, remainder 0).
        const bool   flatten = wantQty <= 0.0;
        const bool   partial = !flatten && wantQty >= 1.0 && wantQty < held;
        const double closeAbs       = partial ? wantQty : held;
        const double closeQtySigned = lot.qty >= 0.0 ? closeAbs : -closeAbs;

        recordExit(symbol, lot, closeQtySigned, px, bar.timestamp, p.reason);
        if (partial) {
            lot.qty -= closeQtySigned;            // toward zero; entry/stop/TP intact
            lot.realizedPnl += m_trades.back().pnl; // accrue the slice just recorded
            m_posDirty = true;
            return;
        }
        m_lots.erase(it); // full cover/close
        m_posDirty = true;

        // FLIP: the order crossed zero. Open a fresh lot of the EXCESS on the
        // incoming side at this same fill price, with a clean basis. PnL was
        // realized ONLY on the covered slice above; this leg carries zero
        // history — so the crossing price is the boundary and nothing is
        // double-counted.
        const double remainder = (!flatten && wantQty > held) ? (wantQty - held) : 0.0;
        if (remainder >= 1.0) {
            const bool newShort = p.order.side == OrderSide::SELL; // SELL flips long->short
            if (newShort)
                m_cash += remainder * px - remainder * m_settings.commissionPerShare;
            else
                m_cash -= remainder * px + remainder * m_settings.commissionPerShare;
            m_cash -= m_settings.commissionPerTrade; // the opening half is its own fill
            OpenLot nl;
            nl.qty        = newShort ? -remainder : remainder;
            nl.entryPrice = px;
            nl.entryTime  = bar.timestamp;
            nl.stopPrice  = p.order.stopLossPrice;
            nl.tpPrice    = p.order.takeProfitPrice;
            nl.entryQty   = remainder;
            m_lots[symbol] = std::move(nl);
            if (Logger::instance().enabled(LogLevel::Trade)) {
                logTrade(std::string("[backtest] FLIP -> ") +
                         (newShort ? "SHORT " : "LONG ") + symbol + " qty=" +
                         fmtNum(remainder, 0) + " @" + fmtNum(px));
            }
        }
        return;
    }

    const bool isShort = p.order.side == OrderSide::SELL;
    // Slippage against the opener: long entries buy above the open, short
    // entries sell below it.
    const double px = bar.open * (1.0 + (isShort ? -slip : slip));
    double qty = std::floor(p.order.quantity);
    const double costPerShare = px + m_settings.commissionPerShare;
    // Longs are capped by cash; shorts are cash-collateralized — notional
    // may not exceed available cash (no margin modeling, deliberately).
    if (qty * costPerShare > m_cash) {
        qty = std::floor(m_cash / costPerShare); // sized off close, filled at open
    }
    if (qty < 1.0) {
        logWarn("[backtest] " + symbol + ": entry skipped, insufficient cash");
        return;
    }
    if (isShort) {
        m_cash += qty * px - qty * m_settings.commissionPerShare;
    } else {
        m_cash -= qty * costPerShare;
    }
    m_cash -= m_settings.commissionPerTrade; // flat fee per fill

    OpenLot lot;
    lot.qty        = isShort ? -qty : qty;
    lot.entryPrice = px;
    lot.entryTime  = bar.timestamp;
    lot.stopPrice  = p.order.stopLossPrice;
    lot.tpPrice    = p.order.takeProfitPrice;
    lot.entryQty   = qty; // original size, fixed for the lot's life (trim math)
    m_lots[symbol] = std::move(lot);
    m_posDirty = true;
    if (Logger::instance().enabled(LogLevel::Trade)) {
        logTrade(std::string("[backtest] ") + (isShort ? "SHORT ENTRY " : "ENTRY ") +
                 symbol + " qty=" + fmtNum(qty, 0) +
                 " @" + fmtNum(px) + " (" + bar.timestamp + ")");
    }
}

bool BacktestBroker::processBracket(const std::string& symbol, const OpenLot& lot,
                                    const Bar& bar) {
    const double slip = m_settings.slippageBps / 10000.0;
    if (lot.qty < 0.0) {
        // Short lot: the protective stop is a BUY stop above entry (triggers
        // on bar.high), the take-profit a buy limit below (bar.low). Same
        // pessimism as the long side: stop wins when both touch.
        if (lot.stopPrice > 0.0 && bar.high >= lot.stopPrice) {
            const double base = bar.open >= lot.stopPrice ? bar.open : lot.stopPrice;
            recordExit(symbol, lot, lot.qty, base * (1.0 + slip), bar.timestamp,
                       "stop-loss");
            return true;
        }
        if (lot.tpPrice > 0.0 && bar.low <= lot.tpPrice) {
            recordExit(symbol, lot, lot.qty, std::min(bar.open, lot.tpPrice),
                       bar.timestamp, "take-profit");
            return true;
        }
        return false;
    }
    if (lot.stopPrice > 0.0 && bar.low <= lot.stopPrice) {
        // Stop market order: fills at the stop, or at the open on a gap down.
        const double base = bar.open <= lot.stopPrice ? bar.open : lot.stopPrice;
        recordExit(symbol, lot, lot.qty, base * (1.0 - slip), bar.timestamp,
                   "stop-loss");
        return true;
    }
    if (lot.tpPrice > 0.0 && bar.high >= lot.tpPrice) {
        // Limit order: fills at the limit price or better, no slippage.
        recordExit(symbol, lot, lot.qty, std::max(bar.open, lot.tpPrice),
                   bar.timestamp, "take-profit");
        return true;
    }
    return false;
}

void BacktestBroker::recordExit(const std::string& symbol, const OpenLot& lot,
                                double closeQtySigned, double exitPrice,
                                const std::string& exitTime,
                                const std::string& reason) {
    // Sign-correct for both directions: closing a long ADDS qty*price,
    // covering a short SUBTRACTS it (qty is negative). Commissions always
    // cost money, hence fabs — with the old `* lot.qty` form a short's
    // commission would have CREDITED the account.
    //
    // `closeQtySigned` is the slice being closed (same sign as the lot); for a
    // full close it equals lot.qty and every term below collapses to the
    // original full-lot formula EXACTLY (entryFeeShare == 1), so a backtest
    // that never trims is bit-for-bit unchanged.
    const double absQty = std::fabs(closeQtySigned);
    m_cash += closeQtySigned * exitPrice - absQty * m_settings.commissionPerShare -
              m_settings.commissionPerTrade;

    // Per-slice PnL straight from the price difference (no fraction-of-total
    // allocation => no float drift). The ONE entry flat-fee is split across
    // slices by share fraction so the slices sum to a single entry fill plus
    // one exit fill per trim. entryQty defaults to |slice| for any lot created
    // before this field existed, keeping entryFeeShare == 1 (full-close math).
    const double entryQty      = lot.entryQty > 0.0 ? lot.entryQty : absQty;
    const double entryFeeShare = absQty / entryQty;

    TradeRecord t;
    t.symbol     = symbol;
    t.entryTime  = lot.entryTime;
    t.exitTime   = exitTime;
    t.qty        = closeQtySigned;
    t.entryPrice = lot.entryPrice;
    t.exitPrice  = exitPrice;
    t.pnl = (exitPrice - lot.entryPrice) * closeQtySigned -
            2.0 * m_settings.commissionPerShare * absQty -
            m_settings.commissionPerTrade -                       // this exit fill
            entryFeeShare * m_settings.commissionPerTrade;        // share of entry fill
    t.exitReason = reason;
    if (Logger::instance().enabled(LogLevel::Trade)) {
        logTrade("[backtest] EXIT " + symbol + " qty=" + fmtNum(closeQtySigned, 0) +
                 " @" + fmtNum(exitPrice) + " pnl=" + fmtNum(t.pnl) + " (" + reason + ")");
    }
    m_trades.push_back(std::move(t));
}

// ---------------------------------------------------------------------------
// Metrics & reports
// ---------------------------------------------------------------------------

BacktestMetrics computeMetrics(const std::vector<EquityPoint>& equityCurve,
                               const std::vector<TradeRecord>& trades,
                               double barsPerYear) {
    BacktestMetrics m;
    if (equityCurve.empty()) return m;

    m.initialEquity = equityCurve.front().equity;
    m.finalEquity   = equityCurve.back().equity;
    if (m.initialEquity > 0.0)
        m.totalReturnPct = (m.finalEquity / m.initialEquity - 1.0) * 100.0;

    double peak = m.initialEquity, maxDD = 0.0;
    std::vector<double> returns;
    returns.reserve(equityCurve.size());
    for (std::size_t i = 0; i < equityCurve.size(); ++i) {
        peak = std::max(peak, equityCurve[i].equity);
        if (peak > 0.0)
            maxDD = std::max(maxDD, (peak - equityCurve[i].equity) / peak);
        if (i > 0 && equityCurve[i - 1].equity > 0.0)
            returns.push_back(equityCurve[i].equity / equityCurve[i - 1].equity - 1.0);
    }
    m.maxDrawdownPct = maxDD * 100.0;

    if (returns.size() > 1) {
        const double mean =
            std::accumulate(returns.begin(), returns.end(), 0.0) / returns.size();
        double var = 0.0;
        for (const double r : returns) var += (r - mean) * (r - mean);
        var /= static_cast<double>(returns.size() - 1);
        const double sd = std::sqrt(var);
        if (sd > 0.0) m.sharpe = mean / sd * std::sqrt(barsPerYear);
    }

    m.numTrades = static_cast<int>(trades.size());
    double grossWin = 0.0, grossLoss = 0.0, totalPnl = 0.0;
    for (const TradeRecord& t : trades) {
        totalPnl += t.pnl;
        if (t.pnl > 0.0) {
            ++m.wins;
            grossWin += t.pnl;
        } else {
            ++m.losses;
            grossLoss += -t.pnl;
        }
    }
    if (m.numTrades > 0) {
        m.winRatePct = 100.0 * m.wins / m.numTrades;
        m.expectancy = totalPnl / m.numTrades;
    }
    if (m.wins > 0)   m.avgWin  = grossWin / m.wins;
    if (m.losses > 0) m.avgLoss = grossLoss / m.losses;
    m.profitFactor =
        grossLoss > 0.0 ? grossWin / grossLoss : (grossWin > 0.0 ? -1.0 : 0.0);

    // --- Per-trade Sharpe (honest observation count) -----------------------
    // Treat each closed trade as one observation. Return is price-based and
    // direction-correct: (exit/entry - 1) * sign(qty), so a profitable short
    // (price fell) reads positive. Annualize by the average holding period:
    // sqrt(252 / avgHoldingDays) converts the per-trade stdev to an annual one,
    // matching the bar-level number's sqrt(barsPerYear) convention. Risk-free
    // rate is 0, identical to the bar-level Sharpe above. Calendar days are used
    // for the holding period (TradeRecord carries dates, not bar counts); for a
    // daily-bar system the calendar/trading-day gap is a mild, documented
    // approximation that very slightly lowers the annualization factor.
    auto isoToDays = [](const std::string& ts) -> long long {
        int y = 0, mo = 0, d = 0;
        if (ts.size() < 10 ||
            std::sscanf(ts.c_str(), "%4d-%2d-%2d", &y, &mo, &d) != 3)
            return -1;
        return daysFromCivil(y, mo, d);
    };
    std::vector<double> tradeRets;
    tradeRets.reserve(trades.size());
    double holdSum = 0.0;
    long long holdCount = 0;
    for (const TradeRecord& t : trades) {
        if (t.entryPrice <= 0.0 || t.qty == 0.0) continue;
        const double dir = t.qty >= 0.0 ? 1.0 : -1.0;
        tradeRets.push_back((t.exitPrice / t.entryPrice - 1.0) * dir);
        const long long e = isoToDays(t.entryTime);
        const long long x = isoToDays(t.exitTime);
        if (e >= 0 && x >= 0) {
            holdSum += std::max(1.0, static_cast<double>(x - e)); // floor at 1 day
            ++holdCount;
        }
    }
    if (holdCount > 0) m.avgHoldingDays = holdSum / static_cast<double>(holdCount);
    if (tradeRets.size() > 1 && m.avgHoldingDays > 0.0) {
        const double mean =
            std::accumulate(tradeRets.begin(), tradeRets.end(), 0.0) /
            tradeRets.size();
        double var = 0.0;
        for (const double r : tradeRets) var += (r - mean) * (r - mean);
        var /= static_cast<double>(tradeRets.size() - 1);
        const double sd = std::sqrt(var);
        if (sd > 0.0)
            m.perTradeSharpe = mean / sd * std::sqrt(252.0 / m.avgHoldingDays);
    }
    return m;
}

void writeTradesCsv(const std::string& path, const std::vector<TradeRecord>& trades) {
    std::ofstream f(path);
    if (!f) {
        logError("backtest: cannot write " + path);
        return;
    }
    f << "symbol,entry_time,entry_price,exit_time,exit_price,qty,pnl,exit_reason\n";
    for (const TradeRecord& t : trades) {
        f << t.symbol << ',' << t.entryTime << ',' << fmtNum(t.entryPrice, 4) << ','
          << t.exitTime << ',' << fmtNum(t.exitPrice, 4) << ',' << fmtNum(t.qty, 0)
          << ',' << fmtNum(t.pnl, 2) << ',' << t.exitReason << '\n';
    }
}

void writeEquityCsv(const std::string& path, const std::vector<EquityPoint>& curve) {
    std::ofstream f(path);
    if (!f) {
        logError("backtest: cannot write " + path);
        return;
    }
    f << "timestamp,equity\n";
    for (const EquityPoint& p : curve) {
        f << p.timestamp << ',' << fmtNum(p.equity, 2) << '\n';
    }
}
