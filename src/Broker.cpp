//
// Broker.cpp — All REST plumbing for the Alpaca-modeled execution layer.
// The only translation unit in the project that touches httplib / <windows.h>.
//

#include "Broker.hpp"
#include "Logger.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <functional>
#include <stdexcept>
#include <unordered_set>

using json = nlohmann::json;

namespace {

constexpr const char* kDataUrl = "https://data.alpaca.markets";

struct HttpResponse {
    int         status{0}; // 0 => transport-level failure (no HTTP response)
    std::string body;
};

httplib::Headers authHeaders(const Config& cfg) {
    return {
        {"APCA-API-KEY-ID",     cfg.apiKeyId},
        {"APCA-API-SECRET-KEY", cfg.apiSecretKey},
    };
}

// One self-contained request. A fresh client per call costs a TLS handshake,
// which is irrelevant at polling cadence and sidesteps stale keep-alive
// connections during long unattended runs.
HttpResponse request(const Config& cfg,
                     const std::string& method,
                     const std::string& baseUrl,
                     const std::string& path,
                     const std::string& body = "") {
    httplib::Client client(baseUrl);
    client.set_connection_timeout(5, 0);
    client.set_read_timeout(15, 0);
    client.set_write_timeout(15, 0);

    const httplib::Headers headers = authHeaders(cfg);
    httplib::Result res = [&]() -> httplib::Result {
        if (method == "POST")   return client.Post(path, headers, body, "application/json");
        if (method == "DELETE") return client.Delete(path, headers);
        return client.Get(path, headers);
    }();

    if (!res) {
        logError("HTTP " + method + " " + baseUrl + path +
                 " transport error: " + httplib::to_string(res.error()));
        return {};
    }
    return {res->status, res->body};
}

bool isSuccess(int status) { return status >= 200 && status < 300; }

double parseMoney(const json& j, const char* key) {
    // Alpaca encodes numeric fields as JSON strings ("105234.56").
    if (!j.contains(key) || j[key].is_null()) return 0.0;
    try {
        if (j[key].is_string()) return std::stod(j[key].get<std::string>());
        if (j[key].is_number()) return j[key].get<double>();
    } catch (...) {
    }
    return 0.0;
}

std::string isoTimestampDaysAgo(int days) {
    using namespace std::chrono;
    const auto t = system_clock::now() - hours(24LL * days);
    const std::time_t tt = system_clock::to_time_t(t);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &tt);
#else
    gmtime_r(&tt, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

// How far back `limit` bars of `timeframe` plausibly reach, padded generously
// for weekends/holidays. Used as the bars query's `start` anchor; combined
// with sort=desc the API then returns the most recent `limit` bars.
int lookbackDaysFor(const std::string& timeframe, int limit) {
    if (timeframe.find("Day") != std::string::npos) {
        return limit * 2 + 14;
    }
    int minutesPerBar = 1;
    try {
        if (timeframe.find("Hour") != std::string::npos)
            minutesPerBar = std::stoi(timeframe) * 60;
        else if (timeframe.find("Min") != std::string::npos)
            minutesPerBar = std::stoi(timeframe);
    } catch (...) {
    }
    const int tradingDays =
        static_cast<int>(std::ceil(static_cast<double>(limit) * minutesPerBar / 390.0));
    return std::max(5, tradingDays * 2 + 7);
}

// RFC-3339 ("2026-06-09T16:00:00.123-04:00", "...Z") -> UTC epoch seconds,
// or -1 on parse failure. Alpaca's clock endpoint uses offset timestamps.
std::time_t parseRfc3339(const std::string& s) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    if (std::sscanf(s.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d", &y, &mo, &d, &h, &mi, &se) != 6) {
        return -1;
    }
    std::size_t pos = 19; // past "YYYY-MM-DDTHH:MM:SS"
    if (pos < s.size() && s[pos] == '.') {
        ++pos;
        while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
    }
    long offsetSec = 0;
    if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) {
        int oh = 0, om = 0;
        const int sign = s[pos] == '-' ? -1 : 1;
        if (std::sscanf(s.c_str() + pos + 1, "%2d:%2d", &oh, &om) == 2) {
            offsetSec = sign * (oh * 3600L + om * 60L);
        }
    }
    std::tm tm{};
    tm.tm_year = y - 1900; tm.tm_mon = mo - 1; tm.tm_mday = d;
    tm.tm_hour = h;        tm.tm_min = mi;     tm.tm_sec  = se;
#ifdef _WIN32
    const std::time_t t = _mkgmtime(&tm);
#else
    const std::time_t t = timegm(&tm);
#endif
    return t == -1 ? -1 : t - offsetSec;
}

std::string qtyToString(double qty) {
    // Quantities are floored to whole shares by the RiskManager; brackets
    // require integral quantities anyway.
    return std::to_string(static_cast<long long>(qty));
}

} // namespace

// ---------------------------------------------------------------------------
// AlpacaBrokerBase
// ---------------------------------------------------------------------------

AlpacaBrokerBase::AlpacaBrokerBase(const Config& cfg,
                                   std::string tradingBaseUrl,
                                   std::string label)
    : m_cfg(cfg), m_tradingUrl(std::move(tradingBaseUrl)), m_label(std::move(label)) {
#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
    throw std::runtime_error(
        "Built without OpenSSL: HTTPS is unavailable so no broker API can be "
        "reached. Install an OpenSSL package WITH development headers (e.g. "
        "winget install FireDaemon.OpenSSL — runtime-only 'Light' packages "
        "are not enough), then delete the build directory and re-run CMake.");
#endif
    logInfo(m_label + " initialized, trading endpoint: " + m_tradingUrl);
}

MarketClock AlpacaBrokerBase::getMarketClock() {
    MarketClock clock;
    const HttpResponse res = request(m_cfg, "GET", m_tradingUrl, "/v2/clock");
    if (!isSuccess(res.status)) {
        logWarn("GET /v2/clock failed [" + std::to_string(res.status) + "] " + res.body);
        return clock; // valid=false -> callers fail open
    }
    const json j = json::parse(res.body, nullptr, false);
    if (j.is_discarded()) return clock;

    clock.isOpen = j.value("is_open", false);
    const std::time_t now  = parseRfc3339(j.value("timestamp", ""));
    const std::time_t next = parseRfc3339(j.value("next_close", ""));
    if (now > 0 && next > 0 && next >= now) {
        clock.secondsToClose = static_cast<long long>(next - now);
    }
    clock.valid = true;
    return clock;
}

double AlpacaBrokerBase::getAccountEquity() {
    const HttpResponse res = request(m_cfg, "GET", m_tradingUrl, "/v2/account");
    if (!isSuccess(res.status)) {
        logError("GET /v2/account failed [" + std::to_string(res.status) + "] " + res.body);
        return -1.0;
    }
    const json j = json::parse(res.body, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded()) {
        logError("GET /v2/account returned unparseable body: " + res.body);
        return -1.0;
    }
    const double equity = parseMoney(j, "equity");
    logInfo("GET /v2/account -> equity=" + fmtNum(equity) +
            " buying_power=" + fmtNum(parseMoney(j, "buying_power")));
    return equity > 0.0 ? equity : -1.0;
}

const std::unordered_map<std::string, Position>& AlpacaBrokerBase::getPositions() {
    m_positionsBuffer.clear(); // keeps the bucket array; only nodes turn over
    const HttpResponse res = request(m_cfg, "GET", m_tradingUrl, "/v2/positions");
    if (!isSuccess(res.status)) {
        logError("GET /v2/positions failed [" + std::to_string(res.status) + "] " + res.body);
        return m_positionsBuffer;
    }
    const json j = json::parse(res.body, nullptr, false);
    if (j.is_discarded() || !j.is_array()) {
        logError("GET /v2/positions returned unparseable body: " + res.body);
        return m_positionsBuffer;
    }
    for (const auto& p : j) {
        Position pos;
        pos.symbol        = p.value("symbol", "");
        pos.quantity      = parseMoney(p, "qty");
        pos.avgEntryPrice = parseMoney(p, "avg_entry_price");
        pos.currentPrice  = parseMoney(p, "current_price");
        pos.marketValue   = parseMoney(p, "market_value");
        pos.unrealizedPnL = parseMoney(p, "unrealized_pl");
        if (!pos.symbol.empty()) m_positionsBuffer.emplace(pos.symbol, std::move(pos));
    }
    return m_positionsBuffer;
}

bool AlpacaBrokerBase::placeOrder(const Order& order) {
    json body = {
        {"symbol",        order.symbol},
        {"qty",           qtyToString(order.quantity)},
        {"side",          toString(order.side)},
        {"type",          order.type == OrderType::MARKET ? "market" : "limit"},
        {"time_in_force", order.tif == TimeInForce::DAY ? "day" : "gtc"},
    };
    if (order.type == OrderType::LIMIT) {
        body["limit_price"] = fmtNum(order.limitPrice);
    }
    // Entries carry their exits server-side: a bracket order keeps protecting
    // the position even if this process is killed.
    if (order.side == OrderSide::BUY &&
        order.stopLossPrice > 0.0 && order.takeProfitPrice > 0.0) {
        body["order_class"] = "bracket";
        body["take_profit"] = {{"limit_price", fmtNum(order.takeProfitPrice)}};
        body["stop_loss"]   = {{"stop_price", fmtNum(order.stopLossPrice)}};
    } else if (order.stopLossPrice > 0.0) {
        // Stop-only protection (rotation entries: the re-rank is the profit
        // exit, so there is no take-profit leg): OTO attaches the stop as a
        // child order that activates when the entry fills. Works for both
        // sides — for a SELL (short) entry the child is a buy-stop above.
        body["order_class"] = "oto";
        body["stop_loss"]   = {{"stop_price", fmtNum(order.stopLossPrice)}};
    }

    const HttpResponse res = request(m_cfg, "POST", m_tradingUrl, "/v2/orders", body.dump());
    logTrade("POST /v2/orders " + body.dump() +
             " -> [" + std::to_string(res.status) + "] " + res.body);
    return isSuccess(res.status);
}

BarView AlpacaBrokerBase::getHistoricalBars(const std::string& symbol,
                                            const std::string& timeframe,
                                            int limit) {
    m_barBuffer.clear();
    // sort=desc + start anchor => the newest `limit` bars; reversed below so
    // callers always receive chronological order.
    const std::string path =
        "/v2/stocks/" + symbol + "/bars?timeframe=" + timeframe +
        "&limit=" + std::to_string(limit) +
        "&start=" + isoTimestampDaysAgo(lookbackDaysFor(timeframe, limit)) +
        "&adjustment=split&feed=iex&sort=desc";

    const HttpResponse res = request(m_cfg, "GET", kDataUrl, path);
    if (!isSuccess(res.status)) {
        logError("GET " + path + " failed [" + std::to_string(res.status) + "] " + res.body);
        return {};
    }
    const json j = json::parse(res.body, nullptr, false);
    if (j.is_discarded() || !j.contains("bars") || !j["bars"].is_array()) {
        logWarn("No bars for " + symbol + ": " + res.body);
        return {};
    }

    m_barBuffer.reserve(j["bars"].size());
    for (const auto& b : j["bars"]) {
        Bar bar;
        bar.timestamp = b.value("t", "");
        bar.open      = b.value("o", 0.0);
        bar.high      = b.value("h", 0.0);
        bar.low       = b.value("l", 0.0);
        bar.close     = b.value("c", 0.0);
        bar.volume    = b.value("v", static_cast<std::uint64_t>(0));
        m_barBuffer.push_back(bar);
    }
    std::reverse(m_barBuffer.begin(), m_barBuffer.end());
    return {m_barBuffer.data(), m_barBuffer.size()};
}

std::vector<OpenOrderInfo> AlpacaBrokerBase::getOpenOrders(const std::string& symbol) {
    std::vector<OpenOrderInfo> out;
    // nested=true returns bracket children inside their parent's "legs";
    // depending on lifecycle state Alpaca can also surface legs as top-level
    // entries, so both shapes are parsed and de-duplicated by order id.
    const HttpResponse res = request(
        m_cfg, "GET", m_tradingUrl,
        "/v2/orders?status=open&nested=true&symbols=" + symbol);
    if (!isSuccess(res.status)) {
        logError("GET /v2/orders failed for " + symbol + " [" +
                 std::to_string(res.status) + "] " + res.body);
        return out;
    }
    const json j = json::parse(res.body, nullptr, false);
    if (j.is_discarded() || !j.is_array()) {
        logError("GET /v2/orders returned unparseable body: " + res.body);
        return out;
    }

    std::unordered_set<std::string> seen;
    const std::function<void(const json&)> collect = [&](const json& o) {
        if (!o.is_object()) return;
        OpenOrderInfo info;
        info.id = o.value("id", "");
        if (info.id.empty() || !seen.insert(info.id).second) return;
        info.symbol      = o.value("symbol", "");
        info.isSell      = o.value("side", "") == "sell";
        info.type        = o.value("type", "");
        info.qty         = parseMoney(o, "qty");
        info.limitPrice  = parseMoney(o, "limit_price");
        info.stopPrice   = parseMoney(o, "stop_price");
        info.submittedAt = parseRfc3339(o.value("submitted_at", ""));
        info.expiresAt   = parseRfc3339(o.value("expires_at", ""));
        out.push_back(std::move(info));
        if (o.contains("legs") && o["legs"].is_array()) {
            for (const auto& leg : o["legs"]) collect(leg);
        }
    };
    for (const auto& o : j) collect(o);
    return out;
}

bool AlpacaBrokerBase::cancelOrdersFor(const std::string& symbol) {
    bool allCancelled = true;
    for (const OpenOrderInfo& o : getOpenOrders(symbol)) {
        const HttpResponse del =
            request(m_cfg, "DELETE", m_tradingUrl, "/v2/orders/" + o.id);
        logTrade("DELETE /v2/orders/" + o.id + " (" + symbol + ") -> [" +
                 std::to_string(del.status) + "] " + del.body);
        // 404/422 mean the order already reached a terminal state (filled or
        // cancelled server-side between our snapshot and this call) — that is
        // success for our purposes: the order is no longer working.
        if (!isSuccess(del.status) && del.status != 404 && del.status != 422) {
            allCancelled = false;
        }
    }
    return allCancelled;
}

bool AlpacaBrokerBase::placeExitBracket(const std::string& symbol, double qty,
                                        double stopPrice, double takeProfitPrice) {
    // Alpaca OCO: the primary order is the take-profit limit; stop_loss is
    // the linked leg. Either fill cancels the other. GTC so the protection
    // outlives this process (subject to the 90-day GTC lifetime, which is
    // exactly what the RiskDaemon rotates ahead of).
    const json body = {
        {"symbol",        symbol},
        {"qty",           qtyToString(qty)},
        {"side",          "sell"},
        {"type",          "limit"},
        {"time_in_force", "gtc"},
        {"order_class",   "oco"},
        // Alpaca rejects OCO with a top-level limit_price (40010001):
        // both exit prices go in their leg objects.
        {"take_profit",   {{"limit_price", fmtNum(takeProfitPrice)}}},
        {"stop_loss",     {{"stop_price", fmtNum(stopPrice)}}},
    };
    const HttpResponse res =
        request(m_cfg, "POST", m_tradingUrl, "/v2/orders", body.dump());
    logTrade("POST /v2/orders (OCO re-bracket) " + body.dump() +
             " -> [" + std::to_string(res.status) + "] " + res.body);
    return isSuccess(res.status);
}

bool AlpacaBrokerBase::closePosition(const std::string& symbol,
                                     const std::string& reason) {
    if (!reason.empty()) logTrade("Closing " + symbol + " — " + reason);
    // Bracket legs hold the shares; they must be cancelled first or the
    // liquidation is rejected for insufficient available quantity.
    cancelOrdersFor(symbol);
    const HttpResponse res =
        request(m_cfg, "DELETE", m_tradingUrl, "/v2/positions/" + symbol);
    logTrade("DELETE /v2/positions/" + symbol + " -> [" +
             std::to_string(res.status) + "] " + res.body);
    return isSuccess(res.status);
}

bool AlpacaBrokerBase::closeAllPositions() {
    const HttpResponse res =
        request(m_cfg, "DELETE", m_tradingUrl, "/v2/positions?cancel_orders=true");
    logTrade("DELETE /v2/positions?cancel_orders=true -> [" +
             std::to_string(res.status) + "] " + res.body);
    // 207 Multi-Status is the documented success code for bulk liquidation.
    return isSuccess(res.status) || res.status == 207;
}

bool AlpacaBrokerBase::cancelAllOrders() {
    const HttpResponse res = request(m_cfg, "DELETE", m_tradingUrl, "/v2/orders");
    logTrade("DELETE /v2/orders -> [" + std::to_string(res.status) + "] " + res.body);
    return isSuccess(res.status) || res.status == 207;
}

// ---------------------------------------------------------------------------
// Concrete brokers + factory
// ---------------------------------------------------------------------------

PaperTradingBroker::PaperTradingBroker(const Config& cfg)
    : AlpacaBrokerBase(cfg, "https://paper-api.alpaca.markets", "PaperTradingBroker") {
    logInfo("PAPER trading session: simulated fills, no real capital at risk.");
}

LiveTradingBroker::LiveTradingBroker(const Config& cfg)
    : AlpacaBrokerBase(cfg, "https://api.alpaca.markets", "LiveTradingBroker") {
    logWarn("==============================================================");
    logWarn("  LIVE TRADING SESSION — ORDERS WILL USE REAL CAPITAL");
    logWarn("==============================================================");
}

std::unique_ptr<ExecutionBroker> makeBroker(const Config& cfg) {
    if (cfg.isLive) {
        return std::make_unique<LiveTradingBroker>(cfg);
    }
    return std::make_unique<PaperTradingBroker>(cfg);
}
