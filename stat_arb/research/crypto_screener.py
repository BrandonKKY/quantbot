"""
research/crypto_screener.py — multi-pair cointegration screener for HOURLY crypto.

This is the crypto analogue of research/screener.py. It REUSES the existing,
already-verified check functions unchanged:
  * research.cointegration — engle_granger_test, compute_hedge_ratio,
    compute_spread, compute_zscore (all operate on any price series)
  * research.halflife      — compute_halflife / compute_rolling_halflife

The OU half-life functions return the half-life in *bar units*; on hourly data a
"bar" is one hour, so compute_halflife(...)['half_life_days'] is actually a count
of HOURS here. We re-label it accordingly and apply crypto-appropriate bands.

Crypto-specific parameters (vs the daily-equity screener):
  * Half-life bands (hours):  TOO FAST <12 | TRADEABLE 12-168 (1wk) |
    SLOW 168-336 (2wk) | TOO SLOW >336
  * Rolling hedge-ratio window: 720 hours (~30 days)  [equity used 252 days]
  * Z-score window:             168 hours (1 week)     [equity used 60 days]
  * Hedge stability threshold:  unchanged, rolling std < 0.15

MULTIPLE-COMPARISONS DISCIPLINE (Bonferroni) — identical rationale to the equity
screener: testing N pairs at raw p<0.05 expects ~N*0.05 false positives by luck,
so we gate cointegration at alpha = 0.05 / N (family-wise error ~5%). The
`cointegrated` column reflects this corrected threshold; raw `eg_pvalue` is kept
so the correction stays auditable.

Output columns = screen_pairs() columns PLUS two crypto columns:
  half_life_hours (float), half_life_tradeable_crypto (bool).
"""

from __future__ import annotations

import numpy as np
import pandas as pd

from data import crypto_loader
from research import cointegration as ci
from research import halflife as hl

# --- crypto check thresholds (single source of truth) -----------------------
HEDGE_STD_MAX = 0.15
HL_MIN_HOURS, HL_MAX_HOURS = 12.0, 168.0      # tradeable band (hours)
HL_SLOW_MAX_HOURS = 336.0
ZSTD_TOL = 0.25
ZEXC_MIN, ZEXC_MAX = 3.0, 9.0
HEDGE_WINDOW = 720                            # 30 days of hourly bars
ZSCORE_WINDOW = 168                           # 1 week of hourly bars


def interpret_halflife_hours(hl_hours: float, lam: float) -> tuple[str, bool]:
    """(interpretation, is_tradeable) for an hourly-crypto half-life."""
    if not np.isfinite(hl_hours) or lam >= 0:
        return ("NOT MEAN REVERTING — lambda >= 0 (random walk / diverging)", False)
    if hl_hours < HL_MIN_HOURS:
        return (f"TOO FAST (<{HL_MIN_HOURS:.0f}h) — likely noise", False)
    if hl_hours <= HL_MAX_HOURS:
        return ("TRADEABLE — good mean reversion (12-168h)", True)
    if hl_hours <= HL_SLOW_MAX_HOURS:
        return ("SLOW (168-336h) — marginal, high holding cost", False)
    return (f"TOO SLOW (>{HL_SLOW_MAX_HOURS:.0f}h) — not mean reverting", False)


def _verdict(checks_passed: int, cointegrated: bool) -> str:
    if cointegrated and checks_passed >= 4:
        return "PROCEED"
    if checks_passed >= 3:
        return "PROCEED WITH CAUTION"
    return "DO NOT PROCEED"


def _label(symbol: str) -> str:
    """'BTC/USDT' -> 'BTC' for compact pair labels."""
    return symbol.split("/")[0]


def _screen_one(symbol_a: str, symbol_b: str, timeframe: str, start: str,
                end: str, exchange: str, alpha: float) -> dict:
    df = crypto_loader.load_crypto_pair(symbol_a, symbol_b, timeframe=timeframe,
                                        start=start, end=end, exchange=exchange)
    a, b = df["close_a"], df["close_b"]

    # 1. Engle-Granger cointegration (log prices) vs Bonferroni-corrected alpha
    eg = ci.engle_granger_test(a, b)
    eg_p = eg["p_value"]
    cointegrated = bool(eg_p < alpha)

    # 2. Hedge ratio: static + rolling(720h) stability
    static_hr = ci.compute_hedge_ratio(a, b)
    roll_hr = ci.compute_hedge_ratio(a, b, window=HEDGE_WINDOW)
    hr_roll_std = float(roll_hr.dropna().std())
    hedge_stable = bool(hr_roll_std < HEDGE_STD_MAX)

    # 3. Half-life (OU on hourly spread -> bar count == hours)
    spread = ci.compute_spread(a, b, static_hr)
    hlr = hl.compute_halflife(spread)
    hl_hours = hlr["half_life_days"]            # bar-count == hours on 1h data
    lam = hlr["lambda_coefficient"]
    _, hl_tradeable = interpret_halflife_hours(hl_hours, lam)

    # 4 & 5. Z-score shape (168h window; look-ahead safe via compute_zscore shift)
    z = ci.compute_zscore(spread, window=ZSCORE_WINDOW).dropna()
    z_std = float(z.std())
    z_exc = float((z.abs() > 2).mean() * 100.0)
    z_std_ok = bool(abs(z_std - 1.0) <= ZSTD_TOL)
    z_exc_ok = bool(ZEXC_MIN <= z_exc <= ZEXC_MAX)

    checks_passed = int(sum([cointegrated, hedge_stable, hl_tradeable,
                             z_std_ok, z_exc_ok]))

    return {
        "pair": f"{_label(symbol_a)}/{_label(symbol_b)}",
        "eg_pvalue": eg_p,
        "cointegrated": cointegrated,
        "hedge_ratio_static": static_hr,
        "hedge_ratio_rolling_std": hr_roll_std,
        "hedge_ratio_stable": hedge_stable,
        # half_life_days kept for column-parity with the equity screener
        # (hours/24); the crypto decision uses half_life_tradeable below.
        "half_life_days": hl_hours / 24.0 if np.isfinite(hl_hours) else hl_hours,
        "half_life_tradeable": hl_tradeable,
        "zscore_std": z_std,
        "zscore_exceedance_pct": z_exc,
        "checks_passed": checks_passed,
        "verdict": _verdict(checks_passed, cointegrated),
        # crypto-specific columns
        "half_life_hours": hl_hours,
        "half_life_tradeable_crypto": hl_tradeable,
    }


def screen_crypto_pairs(pair_list: list[tuple[str, str]], timeframe: str = "1h",
                        start: str = "2020-01-01", end: str = "2026-06-01",
                        exchange: str = "binanceus") -> pd.DataFrame:
    """Screen every (symbol_a, symbol_b) through the five-check pipeline on hourly
    data and return the results DataFrame. EG threshold is Bonferroni-corrected to
    0.05 / N (N = len(pair_list)); a pair that fails to load/compute is recorded
    with verdict 'ERROR' rather than aborting the screen.
    """
    n = len(pair_list)
    alpha = 0.05 / n if n > 0 else 0.05
    print("=" * 72)
    print(f"CRYPTO SCREEN: {n} pairs | {timeframe} | {exchange} | "
          f"Bonferroni EG threshold p < 0.05/{n} = {alpha:.5f}")
    print("=" * 72)

    rows = []
    for symbol_a, symbol_b in pair_list:
        print(f"\n--- {_label(symbol_a)}/{_label(symbol_b)} ---")
        try:
            rows.append(_screen_one(symbol_a, symbol_b, timeframe, start, end,
                                    exchange, alpha))
        except Exception as exc:  # noqa: BLE001 — one bad pair must not kill all
            print(f"  ERROR screening {symbol_a}/{symbol_b}: {exc}")
            rows.append({
                "pair": f"{_label(symbol_a)}/{_label(symbol_b)}",
                "eg_pvalue": np.nan, "cointegrated": False,
                "hedge_ratio_static": np.nan, "hedge_ratio_rolling_std": np.nan,
                "hedge_ratio_stable": False, "half_life_days": np.nan,
                "half_life_tradeable": False, "zscore_std": np.nan,
                "zscore_exceedance_pct": np.nan, "checks_passed": 0,
                "verdict": "ERROR", "half_life_hours": np.nan,
                "half_life_tradeable_crypto": False,
            })

    cols = ["pair", "eg_pvalue", "cointegrated", "hedge_ratio_static",
            "hedge_ratio_rolling_std", "hedge_ratio_stable", "half_life_days",
            "half_life_tradeable", "zscore_std", "zscore_exceedance_pct",
            "checks_passed", "verdict", "half_life_hours",
            "half_life_tradeable_crypto"]
    out = pd.DataFrame(rows, columns=cols)
    out = out.sort_values(["checks_passed", "eg_pvalue"],
                          ascending=[False, True]).reset_index(drop=True)
    out.attrs["bonferroni_alpha"] = alpha
    out.attrs["n_pairs"] = n
    return out
