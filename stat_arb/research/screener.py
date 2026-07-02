"""
research/screener.py — multi-pair cointegration screener.

Runs the EXACT five-check pipeline from Day 2 (research/cointegration.py +
research/halflife.py) over a list of candidate pairs and returns one tidy
DataFrame, so we pick a pair on evidence instead of a prior. Day 2's lesson:
SPY/QQQ was a "reasonable" prior that failed 0/5 — never trust a pair you
haven't screened.

MULTIPLE-COMPARISONS DISCIPLINE (Bonferroni)
--------------------------------------------
Screening N pairs and keeping "the one with p < 0.05" is a data-snooping trap:
with N independent pairs you expect ~N*0.05 false positives by luck alone (screen
20 pairs and one will clear 0.05 even if NONE are truly cointegrated). We therefore
test each pair against the Bonferroni-corrected threshold

        alpha_corrected = 0.05 / N

so the family-wise false-positive rate stays ~5% across the whole screen. The
`cointegrated` column reflects this corrected gate (not raw 0.05); the raw
`eg_pvalue` is kept in the table so the correction is auditable. This mirrors the
Bonferroni hurdle the C++ side already uses for parameter sweeps.

The five checks (each contributes 1 to `checks_passed`):
  1. cointegrated            — Engle-Granger p < alpha_corrected
  2. hedge_ratio_stable      — rolling(252) hedge-ratio std < 0.15
  3. half_life_tradeable     — 5 <= OU half-life <= 30 days
  4. zscore_std_normal       — |rolling z-score std - 1.0| <= 0.25  (~1.0 expected)
  5. zscore_exceedance_normal— 3.0% <= share of |z|>2 <= 9.0%       (~4-8% expected)
"""

from __future__ import annotations

import numpy as np
import pandas as pd

from data import loader
from research import cointegration as ci
from research import halflife as hl

# --- check thresholds (single source of truth) ------------------------------
HEDGE_STD_MAX = 0.15        # rolling hedge-ratio std ceiling
HALF_LIFE_MIN, HALF_LIFE_MAX = 5.0, 30.0
ZSTD_TOL = 0.25            # |z std - 1.0| tolerance
ZEXC_MIN, ZEXC_MAX = 3.0, 9.0   # acceptable |z|>2 exceedance band (%), ~4-8% ideal
HEDGE_WINDOW = 252
ZSCORE_WINDOW = 60


def _verdict(checks_passed: int, cointegrated: bool) -> str:
    """PROCEED needs cointegration (corrected) AND >=4/5 checks; 3/5 is caution."""
    if cointegrated and checks_passed >= 4:
        return "PROCEED"
    if checks_passed >= 3:
        return "PROCEED WITH CAUTION"
    return "DO NOT PROCEED"


def _screen_one(ticker_a: str, ticker_b: str, start: str, end: str,
                alpha: float) -> dict:
    """Run the full five-check pipeline for a single pair against the
    Bonferroni-corrected cointegration threshold `alpha`."""
    df = loader.load_pair(ticker_a, ticker_b, start, end)
    a, b = df["close_a"], df["close_b"]

    # 1. Engle-Granger cointegration (log prices)
    eg = ci.engle_granger_test(a, b)
    eg_p = eg["p_value"]
    cointegrated = bool(eg_p < alpha)

    # 2. Hedge ratio: static + rolling stability
    static_hr = ci.compute_hedge_ratio(a, b)
    roll_hr = ci.compute_hedge_ratio(a, b, window=HEDGE_WINDOW)
    hr_roll_std = float(roll_hr.dropna().std())
    hedge_stable = bool(hr_roll_std < HEDGE_STD_MAX)

    # 3. Half-life of mean reversion (OU fit on the static-hedge spread)
    spread = ci.compute_spread(a, b, static_hr)
    hlr = hl.compute_halflife(spread)
    half_life = hlr["half_life_days"]
    hl_tradeable = bool(np.isfinite(half_life)
                        and HALF_LIFE_MIN <= half_life <= HALF_LIFE_MAX)

    # 4 & 5. Z-score shape (look-ahead safe via compute_zscore's internal shift)
    z = ci.compute_zscore(spread, window=ZSCORE_WINDOW).dropna()
    z_std = float(z.std())
    z_exc = float((z.abs() > 2).mean() * 100.0)
    z_std_ok = bool(abs(z_std - 1.0) <= ZSTD_TOL)
    z_exc_ok = bool(ZEXC_MIN <= z_exc <= ZEXC_MAX)

    checks_passed = int(sum([cointegrated, hedge_stable, hl_tradeable,
                             z_std_ok, z_exc_ok]))

    return {
        "pair": f"{ticker_a}/{ticker_b}",
        "eg_pvalue": eg_p,
        "cointegrated": cointegrated,
        "hedge_ratio_static": static_hr,
        "hedge_ratio_rolling_std": hr_roll_std,
        "hedge_ratio_stable": hedge_stable,
        "half_life_days": half_life,
        "half_life_tradeable": hl_tradeable,
        "zscore_std": z_std,
        "zscore_exceedance_pct": z_exc,
        "checks_passed": checks_passed,
        "verdict": _verdict(checks_passed, cointegrated),
    }


def screen_pairs(pair_list: list[tuple[str, str]], start: str,
                 end: str) -> pd.DataFrame:
    """Screen every (ticker_a, ticker_b) in `pair_list` through the five-check
    pipeline and return the results DataFrame (see module docstring for columns).

    The Engle-Granger threshold is Bonferroni-corrected to 0.05 / N where
    N = len(pair_list); a pair that fails to download/compute is recorded with
    verdict "ERROR" rather than aborting the whole screen.
    """
    n = len(pair_list)
    alpha = 0.05 / n if n > 0 else 0.05
    print("=" * 72)
    print(f"SCREENING {n} PAIRS  |  Bonferroni-corrected EG threshold: "
          f"p < 0.05/{n} = {alpha:.5f}")
    print("=" * 72)

    rows = []
    for ticker_a, ticker_b in pair_list:
        print(f"\n--- {ticker_a}/{ticker_b} " + "-" * (60 - len(ticker_a) - len(ticker_b)))
        try:
            rows.append(_screen_one(ticker_a, ticker_b, start, end, alpha))
        except Exception as exc:  # noqa: BLE001 — never let one pair kill the screen
            print(f"  ERROR screening {ticker_a}/{ticker_b}: {exc}")
            rows.append({
                "pair": f"{ticker_a}/{ticker_b}", "eg_pvalue": np.nan,
                "cointegrated": False, "hedge_ratio_static": np.nan,
                "hedge_ratio_rolling_std": np.nan, "hedge_ratio_stable": False,
                "half_life_days": np.nan, "half_life_tradeable": False,
                "zscore_std": np.nan, "zscore_exceedance_pct": np.nan,
                "checks_passed": 0, "verdict": "ERROR",
            })

    cols = ["pair", "eg_pvalue", "cointegrated", "hedge_ratio_static",
            "hedge_ratio_rolling_std", "hedge_ratio_stable", "half_life_days",
            "half_life_tradeable", "zscore_std", "zscore_exceedance_pct",
            "checks_passed", "verdict"]
    out = pd.DataFrame(rows, columns=cols)
    # Rank: most checks first, then most-significant cointegration first.
    out = out.sort_values(["checks_passed", "eg_pvalue"],
                          ascending=[False, True]).reset_index(drop=True)
    out.attrs["bonferroni_alpha"] = alpha
    out.attrs["n_pairs"] = n
    return out
