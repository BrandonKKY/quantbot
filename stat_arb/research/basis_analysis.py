"""
research/basis_analysis.py — spot/perp BASIS-specific analysis (Day 5).

Reuses research.halflife (OU half-life) unchanged; adds basis-specific
stationarity, amplitude-vs-cost, and funding-rate analyses. Does not modify
cointegration.py or halflife.py.

All analyses operate on the PERCENTAGE basis (basis_pct = (perp-spot)/spot*100),
the level-independent, mechanically-relevant series — the dollar basis is
dominated by BTC's price level rising from ~$7k to ~$70k and would look
non-stationary for the wrong reason. On hourly bars the OU half-life is a count
of HOURS.

Cost frame (Binance/OKX taker ~0.10%/leg): a round trip touches both legs on
entry and exit ≈ 0.40% total, so the minimum profitable one-way basis move is
~0.50%. The amplitude question is therefore: how often is |basis_pct| > 0.50%?
"""

from __future__ import annotations

import numpy as np
import pandas as pd
from statsmodels.tsa.stattools import adfuller

from research import halflife as hl

# cost frame
TAKER_FEE_PCT = 0.10          # per leg
ROUND_TRIP_COST_PCT = 0.40    # both legs, entry + exit
MIN_PROFITABLE_MOVE_PCT = 0.50
# crypto half-life bands (hours)
HL_MIN_HOURS, HL_MAX_HOURS = 12.0, 168.0
# amplitude verdict thresholds (% of hours with |basis|>0.5%)
AMP_TRADEABLE, AMP_MARGINAL = 5.0, 1.0


def analyze_basis_stationarity(basis_series: pd.Series) -> dict:
    """ADF test on the basis. A genuine spot/perp basis SHOULD be stationary
    (funding forces convergence); p > 0.05 is a WARNING that it is trending."""
    s = pd.Series(basis_series).dropna()
    stat, p, *_ = adfuller(s.values, autolag="AIC")
    is_stat = bool(p < 0.05)
    if p < 0.01:
        interp = "STRONGLY STATIONARY — mean-reverting as the funding mechanism predicts"
    elif p < 0.05:
        interp = "STATIONARY — mean-reverting (good)"
    elif p < 0.10:
        interp = "WEAK — borderline; reversion not clearly established"
    else:
        interp = "WARNING: NON-STATIONARY — basis may be trending, not reverting"
    return {"adf_statistic": float(stat), "p_value": float(p),
            "is_stationary": is_stat, "interpretation": interp}


def analyze_basis_distribution(basis_pct_series: pd.Series) -> dict:
    """Distribution + amplitude-vs-cost. Reports how often |basis_pct| clears
    0.1 / 0.3 / 0.5 / 1.0%, with 0.5% the minimum profitable move after costs."""
    s = pd.Series(basis_pct_series).dropna()
    a = s.abs()
    exc = {f"pct_time_abs_gt_{t}": float((a > t).mean() * 100.0)
           for t in (0.1, 0.3, 0.5, 1.0)}
    pct_exceed_cost = float((a > MIN_PROFITABLE_MOVE_PCT).mean() * 100.0)
    if pct_exceed_cost >= AMP_TRADEABLE:
        amp = "ENOUGH AMPLITUDE — basis clears cost often enough to trade"
    elif pct_exceed_cost >= AMP_MARGINAL:
        amp = "MARGINAL AMPLITUDE — clears cost rarely; thin opportunity"
    else:
        amp = "INSUFFICIENT AMPLITUDE — basis almost never clears cost"
    return {
        "mean": float(s.mean()), "std": float(s.std()),
        "skew": float(s.skew()), "kurtosis": float(s.kurtosis()),
        **exc,
        "min_profitable_move_pct": MIN_PROFITABLE_MOVE_PCT,
        "pct_time_exceeds_cost": pct_exceed_cost,
        "amplitude_interpretation": amp,
    }


def analyze_funding_rate_correlation(basis_series: pd.Series,
                                     funding_series: pd.Series | None) -> dict:
    """Correlation between the (contemporaneous) funding rate and the SUBSEQUENT
    basis change over lags of 1/4/8/24 hours.

    Funding theory: a positive funding rate makes longs pay shorts, pushing the
    perp DOWN toward spot, so the basis should FALL afterward -> we expect a
    NEGATIVE correlation between funding[t] and (basis[t+lag] - basis[t]).

    Look-ahead safe: funding[t] is known at time t (it is the current/realized
    rate); we only correlate it with FUTURE basis changes — never future funding.
    """
    if funding_series is None or len(funding_series) == 0:
        return {"available": False,
                "interpretation": "Funding data unavailable — analysis skipped."}
    # accept either a Series or the loader's single-column DataFrame
    if isinstance(funding_series, pd.DataFrame):
        funding_series = funding_series["funding_rate"]
    basis = pd.Series(basis_series).dropna()
    # funding posts every 8h; hold each rate constant until the next post
    f = pd.Series(funding_series).reindex(basis.index, method="ffill")
    df = pd.concat([basis.rename("basis"), f.rename("funding")], axis=1).dropna()
    if len(df) < 50:
        return {"available": False,
                "interpretation": f"Only {len(df)} overlapping hours — too few."}
    lags = [1, 4, 8, 24]
    corrs = {}
    for lag in lags:
        fwd_change = df["basis"].shift(-lag) - df["basis"]
        pair = pd.concat([df["funding"], fwd_change], axis=1).dropna()
        corrs[lag] = (float(pair.iloc[:, 0].corr(pair.iloc[:, 1]))
                      if len(pair) > 10 else np.nan)
    valid = {k: v for k, v in corrs.items() if v is not None and not np.isnan(v)}
    best_lag = min(valid, key=lambda k: valid[k]) if valid else None  # most negative
    best = valid.get(best_lag, np.nan) if best_lag else np.nan
    if best_lag is None:
        interp = "Could not compute correlation."
    elif best < -0.2:
        interp = (f"Funding PREDICTS reversion: corr {best:.2f} at {best_lag}h "
                  f"(positive funding -> basis falls, as theory says).")
    elif best < -0.05:
        interp = (f"Weak predictive signal: corr {best:.2f} at {best_lag}h "
                  f"(right sign, modest strength).")
    else:
        interp = (f"No usable funding->basis predictive signal (best corr "
                  f"{best:.2f} at {best_lag}h).")
    return {"available": True, "overlap_hours": int(len(df)),
            "funding_window": f"{df.index[0]} .. {df.index[-1]}",
            "correlations_by_lag": corrs, "lags_tested": lags,
            "best_lag_hours": best_lag, "best_correlation": best,
            "interpretation": interp}


def compute_basis_halflife(basis_series: pd.Series) -> dict:
    """OU half-life of the basis (reuses halflife.compute_halflife). On hourly
    data the bar-count result IS hours; we relabel and judge against 12-168h."""
    res = hl.compute_halflife(pd.Series(basis_series).dropna())
    hl_hours = res["half_life_days"]   # bar-count == hours on 1h bars
    lam = res["lambda_coefficient"]
    if lam >= 0 or not np.isfinite(hl_hours):
        interp, tradeable = ("NOT MEAN REVERTING (lambda>=0)", False)
    elif hl_hours < HL_MIN_HOURS:
        interp, tradeable = (f"TOO FAST (<{HL_MIN_HOURS:.0f}h) — likely noise", False)
    elif hl_hours <= HL_MAX_HOURS:
        interp, tradeable = ("TRADEABLE (12-168h) — good reversion speed", True)
    elif hl_hours <= 336:
        interp, tradeable = ("SLOW (168-336h) — marginal hold cost", False)
    else:
        interp, tradeable = (f"TOO SLOW (>{336:.0f}h)", False)
    return {**res, "half_life_hours": float(hl_hours),
            "half_life_tradeable": tradeable, "hours_interpretation": interp}


def compute_rolling_basis_halflife(basis_series: pd.Series,
                                   window: int = 720) -> pd.Series:
    """Rolling OU half-life in hours (reuses halflife.compute_rolling_halflife;
    720h ~ 30 days). Each value uses only its trailing window (no forward leak)."""
    return hl.compute_rolling_halflife(pd.Series(basis_series).dropna(),
                                       window=window).rename("rolling_half_life_h")


def summarize_basis(symbol: str, basis_df: pd.DataFrame,
                    funding_df: pd.Series | None = None) -> dict:
    """Run the full Task-3 analysis on one asset's basis and assign a verdict.
    Uses basis_pct as the analyzed series (level-independent, %-denominated)."""
    bp = basis_df["basis_pct"]
    stat = analyze_basis_stationarity(bp)
    dist = analyze_basis_distribution(bp)
    hlr = compute_basis_halflife(bp)
    fr = (funding_df["funding_rate"] if isinstance(funding_df, pd.DataFrame)
          else funding_df)
    fund = analyze_funding_rate_correlation(bp, fr)

    # Verdict: need stationarity AND tradeable half-life AND enough amplitude.
    amp = dist["pct_time_exceeds_cost"]
    if stat["is_stationary"] and hlr["half_life_tradeable"] and amp >= AMP_TRADEABLE:
        verdict = "TRADEABLE"
    elif stat["is_stationary"] and (hlr["half_life_tradeable"] or amp >= AMP_MARGINAL):
        verdict = "MARGINAL"
    else:
        verdict = "NOT TRADEABLE"

    return {"symbol": symbol, "stationarity": stat, "distribution": dist,
            "halflife": hlr, "funding": fund,
            "amplitude_pct_exceeds_cost": amp, "verdict": verdict}
