"""
research/cointegration.py — cointegration tests, hedge ratio, spread, z-score.

Every test returns a clean dict (and prints a verdict); nothing here makes a
trading decision — it characterizes the relationship honestly.

Cointegration vs correlation: two series can be highly correlated (move together
day to day) yet NOT cointegrated (their spread trends instead of reverting).
Cointegration is the property a pairs trade actually needs.
"""

from __future__ import annotations

import numpy as np
import pandas as pd
import statsmodels.api as sm
from statsmodels.tsa.stattools import coint
from statsmodels.tsa.vector_ar.vecm import coint_johansen


def engle_granger_test(close_a: pd.Series, close_b: pd.Series) -> dict:
    """Engle-Granger two-step cointegration test on LOG prices.

    Verdict: COINTEGRATED if p < 0.05, WEAK if 0.05 <= p < 0.10,
    NOT_COINTEGRATED if p >= 0.10.
    """
    log_a = np.log(close_a.values)
    log_b = np.log(close_b.values)
    t_stat, p_value, crit = coint(log_a, log_b)
    if p_value < 0.05:
        verdict = "COINTEGRATED"
    elif p_value < 0.10:
        verdict = "WEAK"
    else:
        verdict = "NOT_COINTEGRATED"
    result = {
        "test": "engle_granger",
        "p_value": float(p_value),
        "test_statistic": float(t_stat),
        "critical_values": {"1%": float(crit[0]), "5%": float(crit[1]),
                            "10%": float(crit[2])},
        "verdict": verdict,
    }
    print(f"[Engle-Granger] t={t_stat:.3f}  p={p_value:.4f}  "
          f"crit(1/5/10%)={crit[0]:.2f}/{crit[1]:.2f}/{crit[2]:.2f}  "
          f"-> {verdict}")
    return result


def johansen_test(close_a: pd.Series, close_b: pd.Series) -> dict:
    """Johansen cointegration test (trace + max-eigen) as a cross-check.

    det_order=0 (constant in the cointegrating relation), k_ar_diff=1.
    Verdict from the r=0 trace statistic vs the 95% critical value.
    """
    mat = np.column_stack([np.log(close_a.values), np.log(close_b.values)])
    res = coint_johansen(mat, det_order=0, k_ar_diff=1)
    trace = res.lr1            # trace statistics [r=0, r<=1]
    max_eig = res.lr2          # max-eigenvalue statistics
    cvt = res.cvt              # trace crit values, columns 90/95/99
    cvm = res.cvm              # max-eigen crit values
    # r=0 row: is there at least one cointegrating vector?
    trace_reject_95 = bool(trace[0] > cvt[0, 1])
    maxeig_reject_95 = bool(max_eig[0] > cvm[0, 1])
    verdict = "COINTEGRATED" if (trace_reject_95 and maxeig_reject_95) else (
        "WEAK" if (trace_reject_95 or maxeig_reject_95) else "NOT_COINTEGRATED")
    result = {
        "test": "johansen",
        "trace_statistic": [float(x) for x in trace],
        "max_eigen_statistic": [float(x) for x in max_eig],
        "critical_values_90_95_99": {
            "trace_r0": [float(x) for x in cvt[0]],
            "maxeig_r0": [float(x) for x in cvm[0]],
        },
        "trace_reject_95": trace_reject_95,
        "maxeig_reject_95": maxeig_reject_95,
        "verdict": verdict,
    }
    print(f"[Johansen]      trace(r=0)={trace[0]:.2f} vs 95%={cvt[0,1]:.2f} "
          f"({'reject' if trace_reject_95 else 'fail'})  |  "
          f"maxeig(r=0)={max_eig[0]:.2f} vs 95%={cvm[0,1]:.2f} "
          f"({'reject' if maxeig_reject_95 else 'fail'})  -> {verdict}")
    return result


def compute_hedge_ratio(close_a: pd.Series, close_b: pd.Series,
                        window: int | None = None):
    """Static (float) or rolling (pd.Series) OLS hedge ratio on LOG prices.

    log(a) = alpha + beta * log(b);  beta is the hedge ratio.
    The OLS slope equals Cov(log_a, log_b) / Var(log_b) (intercept-independent),
    which is what the rolling path uses — robust and allocation-light.
    Warns if the rolling ratio std exceeds 0.15 (an unstable hedge = weak pair).
    """
    log_a = np.log(close_a)
    log_b = np.log(close_b)

    X = sm.add_constant(log_b.values)
    static_beta = float(sm.OLS(log_a.values, X).fit().params[1])

    if window is None:
        print(f"[Hedge ratio]   static beta = {static_beta:.4f}")
        return static_beta

    cov = log_a.rolling(window).cov(log_b)
    var = log_b.rolling(window).var()
    rolling_beta = (cov / var).rename("hedge_ratio")
    valid = rolling_beta.dropna()
    std = float(valid.std())
    print(f"[Hedge ratio]   static beta = {static_beta:.4f}")
    print(f"                rolling({window}) beta: mean={valid.mean():.4f} "
          f"std={std:.4f} min={valid.min():.4f} max={valid.max():.4f}")
    if std > 0.15:
        print(f"  WARNING: rolling hedge-ratio std {std:.4f} > 0.15 — "
              f"UNSTABLE hedge, weak/regime-dependent pair.")
    return rolling_beta


def compute_spread(close_a: pd.Series, close_b: pd.Series, hedge_ratio):
    """spread = log(close_a) - hedge_ratio * log(close_b).

    Accepts a float (static) or a pd.Series (rolling, aligned by index)."""
    log_a = np.log(close_a)
    log_b = np.log(close_b)
    if isinstance(hedge_ratio, pd.Series):
        spread = log_a - hedge_ratio.reindex(log_a.index) * log_b
    else:
        spread = log_a - float(hedge_ratio) * log_b
    return spread.rename("spread")


def compute_zscore(spread: pd.Series, window: int = 60) -> pd.Series:
    """Rolling z-score of the spread, LOOK-AHEAD SAFE.

    The z-score at time T must use only the distribution of the spread over
    [T-window, T-1] — it may NOT include spread[T] in its own mean/std. We
    enforce that by shifting the spread one bar BEFORE taking the rolling
    mean/std: after .shift(1), the window ending at T covers spread[T-window]
    .. spread[T-1]. The numerator then compares the *current* spread[T] against
    that strictly-past distribution. Without the .shift(1), spread[T] would leak
    into its own normalization (classic look-ahead bias).
    """
    shifted = spread.shift(1)
    mean = shifted.rolling(window).mean()
    std = shifted.rolling(window).std()
    z = (spread - mean) / std
    return z.rename("zscore")
