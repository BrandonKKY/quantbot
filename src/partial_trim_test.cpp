//
// partial_trim_test.cpp — Synthetic proof for the partial-trim fill model.
//
// Drives BacktestBroker directly (no strategy, no network) through the exact
// scenario from the engineering blueprint:
//
//     buy 100  ->  sell 50 at a profit  ->  sell the last 50 at a loss
//
// and proves two things the regression gates can't isolate:
//   (1) a partial SELL reduces the position instead of flattening it, and the
//       remaining lot keeps its original entry price;
//   (2) the per-slice PnL sums EXACTLY to the realized cash change — with and
//       without commissions — i.e. no float drift and no double-counted fees.
//
// Exit code 0 = all checks passed, 1 = a check failed.
//

#include "Backtest.hpp"
#include "Config.hpp"
#include "Types.hpp"

#include <cmath>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

int g_failures = 0;

void check(bool cond, const std::string& what, double got, double want) {
    const char* tag = cond ? "  ok  " : "FAIL  ";
    if (!cond) ++g_failures;
    std::printf("[%s] %-44s got=%.6f want=%.6f\n", tag, what.c_str(), got, want);
}

Bar mk(const std::string& ts, double o) {
    Bar b;
    b.timestamp = ts;
    b.open = o; b.high = o + 5.0; b.low = o - 5.0; b.close = o;
    b.volume = 1'000'000;
    return b;
}

Order sell(const std::string& sym, double qty) {
    Order o;
    o.symbol = sym;
    o.quantity = qty;
    o.side = OrderSide::SELL;
    o.type = OrderType::MARKET;
    o.tif = TimeInForce::DAY;
    return o; // no stop/TP — brackets never fire in this test
}

Order buy(const std::string& sym, double qty) {
    Order o = sell(sym, qty);
    o.side = OrderSide::BUY;
    return o;
}

// Runs the buy-100 / sell-50 / sell-50 sequence and returns whether the
// realized-cash invariant held. `cps`/`cpt` inject friction to exercise the
// (slice/entryQty) entry-fee allocation.
bool runScenario(double cps, double cpt, const char* label) {
    std::printf("\n================ %s ================\n", label);
    const std::string SYM = "TEST";

    // Bars: warm-up, entry, profitable trim, losing close, spare (equity mark).
    std::unordered_map<std::string, std::vector<Bar>> data;
    data[SYM] = {
        mk("2020-01-01", 100.0), // bar0: warm-up, nothing fills here
        mk("2020-01-02", 100.0), // bar1: BUY 100 fills @100
        mk("2020-01-03", 115.0), // bar2: SELL 50  fills @115  (+profit)
        mk("2020-01-04",  92.0), // bar3: SELL 50  fills @92   (-loss)
        mk("2020-01-05",  92.0), // bar4: spare
    };

    BacktestSettings st;
    st.initialCash        = 100000.0;
    st.slippageBps        = 0.0;  // exact fills at the open => clean arithmetic
    st.commissionPerShare = cps;
    st.commissionPerTrade = cpt;

    BacktestBroker broker(st, std::move(data));

    broker.advance();                 // -> bar0
    broker.placeOrder(buy(SYM, 100)); // queued
    broker.advance();                 // -> bar1: entry fills @100

    const double qtyAfterEntry = broker.getPositions().count(SYM)
                                     ? broker.getPositions().at(SYM).quantity : 0.0;
    check(std::fabs(qtyAfterEntry - 100.0) < 1e-9, "position after BUY 100",
          qtyAfterEntry, 100.0);

    broker.placeOrder(sell(SYM, 50)); // partial trim
    broker.advance();                 // -> bar2: SELL 50 fills @115

    const double qtyAfterTrim = broker.getPositions().count(SYM)
                                    ? broker.getPositions().at(SYM).quantity : 0.0;
    check(std::fabs(qtyAfterTrim - 50.0) < 1e-9, "position after partial SELL 50",
          qtyAfterTrim, 50.0);
    const double entryAfterTrim = broker.getPositions().count(SYM)
                                      ? broker.getPositions().at(SYM).avgEntryPrice : 0.0;
    check(std::fabs(entryAfterTrim - 100.0) < 1e-9,
          "remaining lot keeps entry price", entryAfterTrim, 100.0);

    broker.placeOrder(sell(SYM, 50)); // close the remainder
    broker.advance();                 // -> bar3: SELL 50 fills @92

    const bool flat = broker.getPositions().count(SYM) == 0;
    check(flat, "position flat after final SELL 50", flat ? 1.0 : 0.0, 1.0);

    const auto& trades = broker.trades();
    check(trades.size() == 2, "two exit records (one per slice)",
          static_cast<double>(trades.size()), 2.0);

    double sumPnl = 0.0;
    for (std::size_t i = 0; i < trades.size(); ++i) {
        const TradeRecord& t = trades[i];
        sumPnl += t.pnl;
        std::printf("    slice %zu: qty=%.0f entry=%.2f exit=%.2f pnl=%.4f (%s)\n",
                    i, t.qty, t.entryPrice, t.exitPrice, t.pnl, t.exitReason.c_str());
    }

    // THE invariant: summed slice PnL == realized cash change. Holds with and
    // without friction because each exit fill pays one flat fee and the single
    // entry flat fee is split across slices by share fraction.
    const double finalEquity = broker.getAccountEquity(); // flat => pure cash
    const double cashDelta    = finalEquity - st.initialCash;
    check(std::fabs(sumPnl - cashDelta) < 1e-9,
          "sum(slice PnL) == realized cash change", sumPnl, cashDelta);

    return g_failures == 0;
}

} // namespace

int main() {
    std::printf("Partial-trim fill-model proof (buy 100 / sell 50 + / sell 50 -)\n");
    runScenario(0.0,  0.0,  "CASE 1: no friction");
    runScenario(0.01, 1.0,  "CASE 2: with friction (cps=0.01/sh, cpt=1.0/fill)");

    std::printf("\n==================================================\n");
    if (g_failures == 0) {
        std::printf("ALL CHECKS PASSED — partial trims accounted exactly.\n");
        return 0;
    }
    std::printf("%d CHECK(S) FAILED.\n", g_failures);
    return 1;
}
