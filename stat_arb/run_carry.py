"""Headless driver for Day 6: load full funding, run the carry backtest + metrics,
and a 1y-IS / 6m-OOS walk-forward with Bonferroni-corrected threshold selection.
Mirrors the notebook."""
import os
import sys

import numpy as np
import pandas as pd
from scipy import stats

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from data import basis_loader as bl                 # noqa: E402
from strategy.carry_strategy import CarryStrategy    # noqa: E402
from backtest.carry_engine import CarryBacktest      # noqa: E402
from backtest import carry_metrics as cm             # noqa: E402

pd.set_option("display.width", 200)
SYMBOL, START, END = "BTC", "2020-01-01", "2026-06-01"
THRESHOLDS = [0.005, 0.010, 0.015, 0.020]   # % per 8h, for walk-forward search


def build():
    basis = bl.load_basis_data(SYMBOL, "1h", START, END)
    funding = bl.load_full_funding_history(SYMBOL, START, END)
    return basis, funding


def backtest(basis, funding, entry_thr=0.01, **kw):
    sig = CarryStrategy(entry_funding_threshold=entry_thr, exit_funding_threshold=0.0,
                        lookback_periods=3, min_hold_periods=1).generate_signals(
        basis, funding)
    bt = CarryBacktest(sig, basis, starting_capital=100_000, position_size_pct=0.8,
                       spot_fee_pct=0.001, perp_fee_pct=0.001, slippage_pct=0.0001,
                       borrow_cost_annual_pct=0.02, **kw)
    return sig, bt.run()


def walk_forward(basis, funding):
    """1y IS / 6m OOS, roll 6m. Optimize entry threshold on IS (best annualized
    net return), apply to OOS. Bonferroni: 4 thresholds -> alpha = 0.05/4."""
    fidx = funding.index
    rows = []
    y0 = fidx[0].year
    start = pd.Timestamp(f"{y0}-01-01")
    while True:
        is_a = start
        is_b = start + pd.DateOffset(years=1)
        oos_b = is_b + pd.DateOffset(months=6)
        if is_b >= fidx[-1]:
            break
        f_is = funding[(fidx >= is_a) & (fidx < is_b)]
        f_oos = funding[(fidx >= is_b) & (fidx < oos_b)]
        if len(f_is) < 200 or len(f_oos) < 100:
            start += pd.DateOffset(months=6)
            continue
        # optimize threshold on IS
        best_thr, best_is = THRESHOLDS[0], -1e9
        for thr in THRESHOLDS:
            _, r = backtest(basis, f_is, entry_thr=thr)
            v = r.metrics["annualized_net_return_pct"]
            if np.isfinite(v) and v > best_is:
                best_is, best_thr = v, thr
        # apply to OOS
        _, r_oos = backtest(basis, f_oos, entry_thr=best_thr)
        rows.append({
            "oos_start": str(is_b.date()), "oos_end": str(oos_b.date()),
            "best_thr": best_thr, "is_ann_%": best_is,
            "oos_ann_%": r_oos.metrics["annualized_net_return_pct"],
            "oos_deployed_%": r_oos.metrics["pct_time_deployed"],
        })
        start += pd.DateOffset(months=6)
    wf = pd.DataFrame(rows)
    oos = wf["oos_ann_%"].dropna().values
    mean_oos = float(np.mean(oos)) if len(oos) else np.nan
    # Bonferroni-corrected significance of mean OOS return > 0
    alpha = 0.05 / len(THRESHOLDS)
    if len(oos) > 1 and np.std(oos, ddof=1) > 0:
        tstat = float(np.mean(oos) / (np.std(oos, ddof=1) / np.sqrt(len(oos))))
        crit = float(stats.t.ppf(1 - alpha, len(oos) - 1))
        sig = tstat > crit
    else:
        tstat = crit = np.nan
        sig = False
    return wf, mean_oos, alpha, tstat, crit, sig


def main():
    print("=" * 72)
    print("DAY 6 — FUNDING CARRY STRATEGY (BTC, OKX)")
    print("=" * 72)
    basis, funding = build()
    src = funding["source"].value_counts().to_dict()
    print(f"\nfunding sources: {src}  (basis_proxy = synthesized, see report)")

    print("\n--- Full-period backtest (entry 0.01%/8h, exit 0.0, lookback 3) ---")
    sig, res = backtest(basis, funding, entry_thr=0.01)
    counts = sig["signal"].value_counts().to_dict()
    print(f"signals: {counts}")
    print(f"final equity: {res.equity_curve.iloc[-1]:,.0f}  (start 100,000)\n")
    cm.print_carry_metrics(res.metrics)

    if len(res.period_log):
        print(f"\n--- Period log (first 6 of {len(res.period_log)}) ---")
        pl = res.period_log.copy()
        pl["entry_date"] = pl["entry_date"].dt.date
        pl["exit_date"] = pl["exit_date"].dt.date
        for c in ["entry_funding_rate", "avg_funding_during_hold",
                  "gross_funding_collected", "net_pnl"]:
            pl[c] = pl[c].map(lambda x: f"{x:.3f}")
        print(pl[["entry_date", "exit_date", "entry_funding_rate",
                  "avg_funding_during_hold", "gross_funding_collected", "net_pnl",
                  "holding_periods", "exit_reason"]].head(6).to_string(index=False))

    print("\n" + "=" * 72)
    print("WALK-FORWARD (1y IS / 6m OOS, roll 6m; threshold optimized on IS)")
    print("=" * 72)
    wf, mean_oos, alpha, tstat, crit, sig_ok = walk_forward(basis, funding)
    w = wf.copy()
    for c in ["is_ann_%", "oos_ann_%", "oos_deployed_%"]:
        w[c] = w[c].map(lambda x: f"{x:.2f}" if pd.notna(x) else "—")
    print(w.to_string(index=False))
    print(f"\n  Average OOS annualized return: {mean_oos:.2f}%")
    neg = wf[wf["oos_ann_%"] < 0]["oos_start"].tolist()
    print(f"  Negative OOS windows: {neg if neg else 'none'}")
    print(f"  Bonferroni alpha (4 thresholds): {alpha:.4f}  | "
          f"t={tstat:.2f} vs crit={crit:.2f} -> "
          f"{'SIGNIFICANT' if sig_ok else 'NOT significant'}")

    here = os.path.dirname(os.path.abspath(__file__))
    res.equity_curve.to_csv(os.path.join(here, "carry_equity.csv"))
    res.period_log.to_csv(os.path.join(here, "carry_periods.csv"), index=False)
    wf.to_csv(os.path.join(here, "carry_walkforward.csv"), index=False)
    print("\nsaved carry_equity.csv, carry_periods.csv, carry_walkforward.csv")


if __name__ == "__main__":
    main()
