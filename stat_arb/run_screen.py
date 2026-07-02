"""Headless driver for Task 2/3: screen the candidate basket, print the ranked
table, and select the best pair per the Day-3 rules."""
import os
import sys

import pandas as pd

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from research import screener  # noqa: E402

pd.set_option("display.width", 200)
pd.set_option("display.max_columns", 20)

CANDIDATES = [
    # Broad market
    ("IVV", "VOO"), ("IJH", "MDY"), ("IWB", "IWF"),
    # Sector
    ("XLE", "XOP"), ("XLF", "KBE"), ("XLV", "IBB"),
    # Commodities
    ("GLD", "IAU"), ("SLV", "PPLT"),
    # Fixed income
    ("TLT", "IEF"), ("LQD", "HYG"),
    # International
    ("EFA", "VEU"), ("EEM", "VWO"),
]

START, END = "2010-01-01", "2026-06-01"


def select_best(results: pd.DataFrame):
    """Task 3 selection: highest checks_passed that also passes Bonferroni
    cointegration; ties broken by half-life closest to 15d. If none pass
    Bonferroni, fall back to lowest raw EG p-value and flag it."""
    passers = results[results["cointegrated"]].copy()
    if len(passers):
        top = passers["checks_passed"].max()
        tied = passers[passers["checks_passed"] == top].copy()
        tied["hl_dist"] = (tied["half_life_days"] - 15.0).abs()
        best = tied.sort_values("hl_dist").iloc[0]
        return best, False
    # No pair clears the corrected threshold.
    fallback = results.sort_values("eg_pvalue").iloc[0]
    return fallback, True


if __name__ == "__main__":
    results = screener.screen_pairs(CANDIDATES, START, END)

    print("\n" + "=" * 72)
    print("RANKED SCREENER RESULTS (checks_passed desc, eg_pvalue asc)")
    print("=" * 72)
    show = results.copy()
    for c in ["eg_pvalue", "hedge_ratio_static", "hedge_ratio_rolling_std",
              "half_life_days", "zscore_std", "zscore_exceedance_pct"]:
        show[c] = show[c].map(lambda x: f"{x:.4f}" if pd.notna(x) else "—")
    print(show.to_string(index=False))

    alpha = results.attrs["bonferroni_alpha"]
    best, fell_back = select_best(results)
    print("\n" + "=" * 72)
    if fell_back:
        print("NO PAIR PASSES BONFERRONI THRESHOLD")
        print(f"  (corrected alpha = {alpha:.5f}; no pair's EG p-value beats it)")
        print(f"  FALLBACK to lowest raw EG p-value — PROCEED WITH CAUTION.")
    else:
        print(f"SELECTED PAIR (passes Bonferroni alpha={alpha:.5f})")
    print("=" * 72)
    print(f"  pair                  : {best['pair']}")
    print(f"  eg_pvalue             : {best['eg_pvalue']:.5f}  "
          f"(corrected threshold {alpha:.5f})")
    print(f"  cointegrated          : {best['cointegrated']}")
    print(f"  hedge_ratio_static    : {best['hedge_ratio_static']:.4f}")
    print(f"  hedge_ratio_roll_std  : {best['hedge_ratio_rolling_std']:.4f}  "
          f"(stable={best['hedge_ratio_stable']})")
    print(f"  half_life_days        : {best['half_life_days']:.2f}  "
          f"(tradeable={best['half_life_tradeable']})")
    print(f"  zscore_std            : {best['zscore_std']:.4f}")
    print(f"  zscore_exceedance_pct : {best['zscore_exceedance_pct']:.2f}%")
    print(f"  checks_passed         : {best['checks_passed']}/5")
    print(f"  verdict               : {best['verdict']}")

    # Persist for the strategy/backtest driver so we don't re-screen.
    out_csv = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                           "screener_results.csv")
    results.to_csv(out_csv, index=False)
    print(f"\nsaved {os.path.relpath(out_csv)}")
