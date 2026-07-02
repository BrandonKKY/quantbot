"""Headless driver for Task 3: full basis analysis on BTC and ETH, verdict each,
asset selection for Day 6. Mirrors the notebook."""
import os
import sys

import pandas as pd

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from data import basis_loader as bl            # noqa: E402
from research import basis_analysis as ba       # noqa: E402

pd.set_option("display.width", 200)
START, END = "2020-01-01", "2026-06-01"


def report_one(symbol: str) -> dict:
    print("\n" + "=" * 72)
    print(f"BASIS ANALYSIS — {symbol}")
    print("=" * 72)
    df = bl.load_basis_data(symbol, "1h", START, END)
    fund = bl.load_funding_rates(symbol, START, END)
    s = ba.summarize_basis(symbol, df, fund)

    st, di, hlr, fn = s["stationarity"], s["distribution"], s["halflife"], s["funding"]
    print(f"\n  1) ADF stationarity : stat={st['adf_statistic']:.3f} "
          f"p={st['p_value']:.4g} -> {st['interpretation']}")
    print(f"  2) Amplitude        : |basis|>0.5% {di['pct_time_exceeds_cost']:.2f}% "
          f"of hours (need ~0.40% round-trip cost cleared)")
    print(f"       |basis|>0.1/0.3/0.5/1.0%: "
          f"{di['pct_time_abs_gt_0.1']:.1f}/{di['pct_time_abs_gt_0.3']:.1f}/"
          f"{di['pct_time_abs_gt_0.5']:.2f}/{di['pct_time_abs_gt_1.0']:.2f}%")
    print(f"       basis_pct mean={di['mean']:+.4f}% std={di['std']:.4f}% "
          f"skew={di['skew']:.2f} kurt={di['kurtosis']:.1f}  -> {di['amplitude_interpretation']}")
    print(f"  3) Half-life        : {hlr['half_life_hours']:.1f}h "
          f"(R^2={hlr['r_squared']:.4f}) -> {hlr['hours_interpretation']}")
    print(f"  4) Funding corr     : ", end="")
    if fn.get("available"):
        print(f"best {fn['best_correlation']:.3f} at {fn['best_lag_hours']}h "
              f"({fn['overlap_hours']}h overlap) -> {fn['interpretation']}")
    else:
        print(fn["interpretation"])
    print(f"  5) VERDICT          : {s['verdict']}")
    return s


def main():
    res = {sym: report_one(sym) for sym in ("BTC", "ETH")}

    print("\n" + "=" * 72)
    print("BTC vs ETH BASIS COMPARISON")
    print("=" * 72)
    rows = []
    for sym, s in res.items():
        rows.append({
            "asset": sym,
            "adf_p": s["stationarity"]["p_value"],
            "stationary": s["stationarity"]["is_stationary"],
            "half_life_h": s["halflife"]["half_life_hours"],
            "hl_tradeable": s["halflife"]["half_life_tradeable"],
            "basis_std_pct": s["distribution"]["std"],
            "pct>0.5%": s["distribution"]["pct_time_exceeds_cost"],
            "fund_corr": (s["funding"].get("best_correlation")
                          if s["funding"].get("available") else None),
            "verdict": s["verdict"],
        })
    comp = pd.DataFrame(rows)
    print(comp.to_string(index=False))

    # Selection: prefer a TRADEABLE asset; if both equal, prefer BTC (liquidity).
    order = {"TRADEABLE": 0, "MARGINAL": 1, "NOT TRADEABLE": 2}
    comp["rank"] = comp["verdict"].map(order)
    best = comp.sort_values(["rank", "asset"]).iloc[0]   # BTC before ETH on ties
    print("\n" + "=" * 72)
    print(f"SELECTED ASSET FOR DAY 6: {best['asset']}  (verdict: {best['verdict']})")
    if best["verdict"] == "NOT TRADEABLE":
        print("  NOTE: selected as the LEAST-BAD; basis research verdict is "
              "DO NOT PROCEED — amplitude below cost. See report.")
    print("=" * 72)

    here = os.path.dirname(os.path.abspath(__file__))
    comp.drop(columns="rank").to_csv(os.path.join(here, "basis_results.csv"),
                                     index=False)
    print("saved basis_results.csv")


if __name__ == "__main__":
    main()
