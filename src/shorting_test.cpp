//
// shorting_test.cpp — State-machine + PnL proof for the short/cover/flip engine.
//
// Drives BacktestBroker directly (no strategy, no network) to prove the
// NetPosition matching engine:
//   A) Short 100 @ 100, BUY_TO_COVER 100 @ 90   -> +1000 profit
//   B) Short 100 @ 100, BUY_TO_COVER 100 @ 110  -> -1000 loss
//   C) Short 100 @ 100, BUY 200 @ 105 -> covers 100 (-500) AND FLIPS to LONG 100
//      @ 105; then close that long @ 115 -> +1000; net realized +500.
//
// The flip case is the double-count guard: PnL must be realized only on the
// covered 100 (against the short basis), and the new long 100 must start fresh
// at the crossing price — never overlapping.
//
// Exit 0 = all checks passed, 1 = a failure.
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
    std::printf("[%s] %-46s got=%.4f want=%.4f\n", tag, what.c_str(), got, want);
}

Bar mk(const std::string& ts, double o) {
    Bar b; b.timestamp = ts; b.open = o; b.high = o + 5.0; b.low = o - 5.0;
    b.close = o; b.volume = 1'000'000; return b;
}
Order ord(const std::string& sym, double qty, OrderSide side) {
    Order o; o.symbol = sym; o.quantity = qty; o.side = side;
    o.type = OrderType::MARKET; o.tif = TimeInForce::DAY; return o;
}

BacktestSettings cleanSettings() {
    BacktestSettings st;
    st.initialCash = 100000.0;
    st.slippageBps = 0.0;            // exact fills at the open
    st.commissionPerShare = 0.0;
    st.commissionPerTrade = 0.0;
    return st;
}

double posQty(BacktestBroker& b, const std::string& s) {
    const auto& p = b.getPositions();
    return p.count(s) ? p.at(s).quantity : 0.0;
}

// Short 100 @100 then cover 100 @coverPrice. Expected PnL = (100 - cover)*100.
void runCover(double coverPrice, const char* label) {
    std::printf("\n================ %s ================\n", label);
    const std::string S = "TST";
    std::unordered_map<std::string, std::vector<Bar>> data;
    data[S] = { mk("2020-01-01", 100.0),   // warm-up
                mk("2020-01-02", 100.0),    // short entry @100
                mk("2020-01-03", coverPrice), // cover
                mk("2020-01-04", coverPrice) };
    BacktestBroker b(cleanSettings(), std::move(data));

    b.advance();                                 // bar0
    b.placeOrder(ord(S, 100, OrderSide::SELL));  // SELL_SHORT
    b.advance();                                 // bar1: short fills @100
    check(std::fabs(posQty(b, S) - (-100.0)) < 1e-9, "net position after SELL_SHORT 100",
          posQty(b, S), -100.0);

    b.placeOrder(ord(S, 100, OrderSide::BUY));   // BUY_TO_COVER
    b.advance();                                 // bar2: cover fills @coverPrice
    check(b.getPositions().count(S) == 0, "flat after BUY_TO_COVER", 0.0, 0.0);

    const double expected = (100.0 - coverPrice) * 100.0;
    const auto& tr = b.trades();
    check(tr.size() == 1, "one exit record", (double)tr.size(), 1.0);
    const double pnl = tr.empty() ? 0.0 : tr.back().pnl;
    check(std::fabs(pnl - expected) < 1e-6, "cover PnL", pnl, expected);
    const double cashDelta = b.getAccountEquity() - 100000.0;
    check(std::fabs(cashDelta - expected) < 1e-6, "realized cash == PnL", cashDelta, expected);
}

// Short 100 @100, BUY 200 @105 -> cover 100 (-500) + FLIP to long 100 @105;
// then close the long @115 (+1000). Net realized +500, no double-count.
void runFlip() {
    std::printf("\n================ CASE C: FLIP short->long ================\n");
    const std::string S = "TST";
    std::unordered_map<std::string, std::vector<Bar>> data;
    data[S] = { mk("2020-01-01", 100.0),  // warm-up
                mk("2020-01-02", 100.0),  // short entry @100
                mk("2020-01-03", 105.0),  // BUY 200 -> cover 100 + flip long 100 @105
                mk("2020-01-04", 115.0),  // close long @115
                mk("2020-01-05", 115.0) };
    BacktestBroker b(cleanSettings(), std::move(data));

    b.advance();                                 // bar0
    b.placeOrder(ord(S, 100, OrderSide::SELL));  // short 100
    b.advance();                                 // bar1: @100
    check(std::fabs(posQty(b, S) - (-100.0)) < 1e-9, "short 100 established", posQty(b, S), -100.0);

    b.placeOrder(ord(S, 200, OrderSide::BUY));   // cover 100 + flip to long 100
    b.advance();                                 // bar2: @105
    check(std::fabs(posQty(b, S) - 100.0) < 1e-9, "flipped to LONG 100", posQty(b, S), 100.0);
    const auto& pos = b.getPositions();
    const double entry = pos.count(S) ? pos.at(S).avgEntryPrice : 0.0;
    check(std::fabs(entry - 105.0) < 1e-9, "new long basis = crossing price", entry, 105.0);
    check(b.trades().size() == 1, "exactly one realized (cover) record so far",
          (double)b.trades().size(), 1.0);
    const double coverPnl = b.trades().empty() ? 0.0 : b.trades().back().pnl;
    check(std::fabs(coverPnl - (-500.0)) < 1e-6, "cover leg PnL (only the covered 100)", coverPnl, -500.0);

    b.closePosition(S, "close long");            // flatten the flipped long
    b.advance();                                 // bar3: @115
    check(b.getPositions().count(S) == 0, "flat after closing long", 0.0, 0.0);

    double sumPnl = 0.0; for (const auto& t : b.trades()) sumPnl += t.pnl;
    check(std::fabs(sumPnl - 500.0) < 1e-6, "total realized PnL (-500 + 1000)", sumPnl, 500.0);
    const double cashDelta = b.getAccountEquity() - 100000.0;
    check(std::fabs(cashDelta - 500.0) < 1e-6, "realized cash == summed PnL (no double-count)",
          cashDelta, 500.0);
}

} // namespace

int main() {
    std::printf("Short / cover / flip matching-engine proof\n");
    runCover(90.0,  "CASE A: cover at a PROFIT (90)");
    runCover(110.0, "CASE B: cover at a LOSS (110)");
    runFlip();

    std::printf("\n==================================================\n");
    if (g_failures == 0) { std::printf("ALL CHECKS PASSED — short/cover/flip accounted exactly.\n"); return 0; }
    std::printf("%d CHECK(S) FAILED.\n", g_failures);
    return 1;
}
