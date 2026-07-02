"""Headless driver for Tasks 4-7 on the selected pair (IJH/MDY): build signals,
backtest, full metrics, and walk-forward. Prints every number the Day-3 report
needs. Mirrors the notebook."""
import os
import sys

import numpy as np
import pandas as pd

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from data import loader                       # noqa: E402
from research import cointegration as ci      # noqa: E402
from strategy.signals import StatArbSignals   # noqa: E402
from backtest.engine import StatArbBacktest, walk_forward  # noqa: E402
from backtest import metrics as M             # noqa: E402

pd.set_option("display.width", 200)
pd.set_option("display.max_columns", 20)

TA, TB = "IJH", "MDY"          # selected pair (mid-cap twins, S&P MidCap 400)
START, END = "2010-01-01", "2026-06-01"


def main():
    print("=" * 72)
    print(f"DAY 3 STRATEGY + BACKTEST — {TA}/{TB}")
    print("=" * 72)
    df = loader.load_pair(TA, TB, START, END)
    a, b = df["close_a"], df["close_b"]

    # SPY for the market-neutrality check, aligned to the pair's calendar.
    spy_df = loader.load_pair("SPY", TA, START, END)
    spy_close = spy_df["close_a"].reindex(a.index)
    spy_returns = spy_close.pct_change()

    # --- selected-pair five checks (full period) ---------------------------
    print("\n--- Selected pair: five checks (full period) ---")
    eg = ci.engle_granger_test(a, b)
    static_hr = ci.compute_hedge_ratio(a, b)
    roll_hr = ci.compute_hedge_ratio(a, b, window=252)
    roll_std = float(roll_hr.dropna().std())
    spread = ci.compute_spread(a, b, static_hr)
    from research import halflife as hl
    hlr = hl.compute_halflife(spread)
    z = ci.compute_zscore(spread, 60).dropna()
    print(f"  EG p={eg['p_value']:.4f} | hedge static={static_hr:.4f} "
          f"roll_std={roll_std:.4f} | half-life={hlr['half_life_days']:.1f}d | "
          f"z std={z.std():.3f} |z|>2={float((z.abs()>2).mean()*100):.2f}%")

    # --- Task 4/5: signals + backtest --------------------------------------
    print("\n--- Signals (entry=2.0, exit=0.5, stop=3.5, zwin=60) ---")
    sig = StatArbSignals(TA, TB, hedge_ratio=static_hr, zscore_window=60,
                         entry_threshold=2.0, exit_threshold=0.5,
                         stop_threshold=3.5)
    signals_df = sig.generate_signals(a, b)
    counts = signals_df["signal"].value_counts().to_dict()
    print(f"  signal counts: {counts}")
    print(f"  bars in-position: {(signals_df['position'] != 0).sum()} / "
          f"{len(signals_df)}")

    print("\n--- Backtest (100k, tc=0.1%, slip=0.01% per leg per side) ---")
    bt = StatArbBacktest(signals_df, a, b, starting_capital=100_000,
                         transaction_cost_pct=0.001, slippage_pct=0.0001)
    res = bt.run(spy_returns=spy_returns, risk_free=0.045)

    print(f"  final equity: {res.equity_curve.iloc[-1]:,.0f}  "
          f"(start 100,000)")
    print()
    M.print_metrics(res.metrics)

    print("\n--- Trade log (first 8 of "
          f"{len(res.trade_log)}) ---")
    if len(res.trade_log):
        tl = res.trade_log.copy()
        tl["entry_date"] = tl["entry_date"].dt.date
        tl["exit_date"] = tl["exit_date"].dt.date
        for c in ["entry_zscore", "exit_zscore", "leg_a_pnl", "leg_b_pnl",
                  "total_pnl"]:
            tl[c] = tl[c].map(lambda x: f"{x:.2f}")
        print(tl.head(8).to_string(index=False))

    # --- Task 7: walk-forward ----------------------------------------------
    print("\n" + "=" * 72)
    print("WALK-FORWARD (3y IS / 1y OOS, roll 1y; hedge ratio from IS only)")
    print("=" * 72)
    wf = walk_forward(a, b, TA, TB, is_years=3, oos_years=1, step_years=1,
                      zscore_window=60, entry_threshold=2.0, exit_threshold=0.5,
                      stop_threshold=3.5, starting_capital=100_000,
                      transaction_cost_pct=0.001, slippage_pct=0.0001)
    w = wf["windows"].copy()
    for c in ["hedge_ratio_is", "per_trade_sharpe", "total_return_pct",
              "max_drawdown_pct", "win_rate_pct"]:
        w[c] = w[c].map(lambda x: f"{x:.3f}" if pd.notna(x) else "—")
    print(w.to_string(index=False))
    print(f"\n  Average OOS per-trade Sharpe: "
          f"{wf['avg_oos_per_trade_sharpe']:.3f}")
    if wf["negative_windows"]:
        print(f"  NEGATIVE OOS windows: {wf['negative_windows']}")
    else:
        print("  No OOS window had a negative per-trade Sharpe.")

    # Persist artifacts for the report/notebook.
    here = os.path.dirname(os.path.abspath(__file__))
    res.equity_curve.to_csv(os.path.join(here, "bt_equity.csv"))
    res.trade_log.to_csv(os.path.join(here, "bt_trades.csv"), index=False)
    wf["windows"].to_csv(os.path.join(here, "bt_walkforward.csv"), index=False)
    print("\nsaved bt_equity.csv, bt_trades.csv, bt_walkforward.csv")


if __name__ == "__main__":
    main()
