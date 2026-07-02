"""Headless driver for Tasks 3/4: screen the crypto basket, print the ranked
table, and select the best pair per the Day-4 rules."""
import os
import sys

import pandas as pd

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from research import crypto_screener as cs  # noqa: E402

pd.set_option("display.width", 220)
pd.set_option("display.max_columns", 20)

PAIRS = [
    # Layer-1 competitors
    ("BTC/USDT", "ETH/USDT"),
    ("ETH/USDT", "SOL/USDT"),
    ("ETH/USDT", "AVAX/USDT"),
    ("BTC/USDT", "LTC/USDT"),
    ("BTC/USDT", "BCH/USDT"),
    # DeFi / infrastructure
    ("ETH/USDT", "LINK/USDT"),
    ("SOL/USDT", "AVAX/USDT"),
    ("BNB/USDT", "ETH/USDT"),
]
START, END, TF = "2020-01-01", "2026-06-01", "1h"


def select_best(results: pd.DataFrame):
    """Task 4 selection: highest checks_passed that also clears Bonferroni
    cointegration; ties broken by half-life closest to 72h. If none clear
    Bonferroni, fall back to lowest raw EG p-value and flag it."""
    passers = results[results["cointegrated"]].copy()
    if len(passers):
        top = passers["checks_passed"].max()
        tied = passers[passers["checks_passed"] == top].copy()
        tied["hl_dist"] = (tied["half_life_hours"] - 72.0).abs()
        return tied.sort_values("hl_dist").iloc[0], False
    return results.sort_values("eg_pvalue").iloc[0], True


if __name__ == "__main__":
    results = cs.screen_crypto_pairs(PAIRS, timeframe=TF, start=START, end=END)
    alpha = results.attrs["bonferroni_alpha"]

    print("\n" + "=" * 72)
    print("RANKED CRYPTO SCREENER RESULTS (checks_passed desc, eg_pvalue asc)")
    print("=" * 72)
    show = results.copy()
    for c in ["eg_pvalue", "hedge_ratio_static", "hedge_ratio_rolling_std",
              "half_life_hours", "zscore_std", "zscore_exceedance_pct"]:
        show[c] = show[c].map(lambda x: f"{x:.4f}" if pd.notna(x) else "—")
    cols = ["pair", "eg_pvalue", "cointegrated", "hedge_ratio_static",
            "hedge_ratio_rolling_std", "hedge_ratio_stable", "half_life_hours",
            "half_life_tradeable_crypto", "zscore_std", "zscore_exceedance_pct",
            "checks_passed", "verdict"]
    print(show[cols].to_string(index=False))

    best, fell_back = select_best(results)
    print("\n" + "=" * 72)
    if fell_back:
        print("NO PAIR PASSES BONFERRONI THRESHOLD")
        print(f"  (corrected alpha = {alpha:.5f}; no pair's EG p beats it)")
        print("  FALLBACK to lowest raw EG p-value — PROCEED WITH CAUTION.")
    else:
        print(f"SELECTED PAIR (passes Bonferroni alpha={alpha:.5f})")
    print("=" * 72)
    print(f"  pair                       : {best['pair']}")
    print(f"  eg_pvalue                  : {best['eg_pvalue']:.6f}  "
          f"(corrected threshold {alpha:.5f})")
    print(f"  cointegrated (Bonferroni)  : {best['cointegrated']}")
    print(f"  hedge_ratio_static         : {best['hedge_ratio_static']:.4f}")
    print(f"  hedge_ratio_rolling_std    : {best['hedge_ratio_rolling_std']:.4f}  "
          f"(stable={best['hedge_ratio_stable']})")
    print(f"  half_life_hours            : {best['half_life_hours']:.2f}  "
          f"(tradeable={best['half_life_tradeable_crypto']})")
    print(f"  zscore_std                 : {best['zscore_std']:.4f}")
    print(f"  zscore_exceedance_pct      : {best['zscore_exceedance_pct']:.2f}%")
    print(f"  checks_passed              : {best['checks_passed']}/5")
    print(f"  verdict                    : {best['verdict']}")

    out_csv = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                           "crypto_screener_results.csv")
    results.to_csv(out_csv, index=False)
    print(f"\nsaved {os.path.relpath(out_csv)}")
