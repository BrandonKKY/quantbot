"""
research/halflife.py — Ornstein-Uhlenbeck mean-reversion half-life.

Fit  d(spread)_t = lambda * spread_{t-1} + eps   by OLS.
A mean-reverting spread has lambda < 0; half_life = -ln(2) / lambda is the
expected time for a deviation to decay halfway back to the mean.
"""

from __future__ import annotations

import numpy as np
import pandas as pd
import statsmodels.api as sm


def _interpret(half_life: float, lam: float) -> tuple[str, bool]:
    """Return (interpretation, is_red_flag)."""
    if lam >= 0:
        return ("NOT MEAN REVERTING — lambda >= 0 (spread diverges/random walk)",
                True)
    if half_life < 5:
        return ("TOO FAST — likely noise", True)
    if half_life <= 30:
        return ("TRADEABLE — good mean reversion", False)
    if half_life <= 60:
        return ("SLOW — marginal, high holding cost", True)
    return ("TOO SLOW — not mean reverting", True)


def compute_halflife(spread: pd.Series) -> dict:
    """Point estimate of the OU half-life over the full spread series."""
    s = spread.dropna()
    lagged = s.shift(1)
    delta = s - lagged
    df = pd.concat([delta.rename("delta"), lagged.rename("lag")], axis=1).dropna()

    X = sm.add_constant(df["lag"].values)
    fit = sm.OLS(df["delta"].values, X).fit()
    lam = float(fit.params[1])
    r2 = float(fit.rsquared)
    half_life = float(-np.log(2) / lam) if lam < 0 else float("inf")

    interpretation, red = _interpret(half_life, lam)
    result = {
        "lambda_coefficient": lam,
        "half_life_days": half_life,
        "r_squared": r2,
        "interpretation": interpretation,
        "red_flag": red,
    }
    hl_str = f"{half_life:.1f}" if np.isfinite(half_life) else "inf"
    print(f"[Half-life]     lambda={lam:.5f}  half_life={hl_str} days  "
          f"R^2={r2:.4f}  -> {interpretation}"
          + ("   [RED FLAG]" if red else ""))
    return result


def compute_rolling_halflife(spread: pd.Series, window: int = 252) -> pd.Series:
    """Rolling OU half-life — shows whether mean reversion is stable or
    regime-dependent. Non-reverting windows (lambda >= 0) yield NaN."""
    s = spread.dropna()
    lagged = s.shift(1)
    delta = s - lagged
    out = pd.Series(index=s.index, dtype=float)

    lag_vals = lagged.values
    del_vals = delta.values
    for i in range(window, len(s)):
        y = del_vals[i - window + 1: i + 1]
        x = lag_vals[i - window + 1: i + 1]
        m = ~(np.isnan(x) | np.isnan(y))
        if m.sum() < window // 2:
            continue
        xb = x[m]
        yb = y[m]
        # OLS slope with intercept: cov/var
        xc = xb - xb.mean()
        denom = np.dot(xc, xc)
        if denom <= 0:
            continue
        lam = float(np.dot(xc, yb - yb.mean()) / denom)
        if lam < 0:
            out.iloc[i] = -np.log(2) / lam
    return out.rename("rolling_half_life")
