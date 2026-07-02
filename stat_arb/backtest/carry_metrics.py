"""
backtest/carry_metrics.py — metrics for the funding-carry yield strategy (Day 6).

Crypto trades 24/7, so annualization uses 365 days (not 252) and 1095 8h periods.
"""

from __future__ import annotations

import numpy as np
import pandas as pd

DAYS_PER_YEAR = 365
PERIODS_PER_YEAR = 1095   # 3 funding periods/day * 365
RISK_FREE = 0.045


def _max_drawdown(equity: pd.Series):
    rm = equity.cummax()
    dd = equity / rm - 1.0
    return float(dd.min()), dd.idxmin()


def _longest_dd_days(equity: pd.Series) -> int:
    rm = equity.cummax()
    underwater = (equity < rm).values
    longest = run = 0
    for u in underwater:
        run = run + 1 if u else 0
        longest = max(longest, run)
    return int(longest)


def compute_carry_metrics(equity_daily: pd.Series, period_log: pd.DataFrame,
                          holding: np.ndarray, funding_rate: np.ndarray,
                          period_net_returns: np.ndarray, spot_close: pd.Series,
                          starting_capital: float, totals: dict,
                          risk_free: float = RISK_FREE) -> dict:
    """`totals` carries the engine's signed accruals: gross_funding (positive
    collection), funding_paid (negative, paid out), borrow, transaction."""
    eq = equity_daily.dropna()
    rets = eq.pct_change().dropna()
    years = max((eq.index[-1] - eq.index[0]).days / 365.25, 1e-9)

    total_return = float(eq.iloc[-1] / eq.iloc[0] - 1.0)
    ann_return = float((eq.iloc[-1] / eq.iloc[0]) ** (1.0 / years) - 1.0)

    rf_daily = (1.0 + risk_free) ** (1.0 / DAYS_PER_YEAR) - 1.0
    excess = rets - rf_daily
    sharpe = (float(excess.mean() / rets.std() * np.sqrt(DAYS_PER_YEAR))
              if rets.std() > 0 else np.nan)
    downside = rets[rets < 0]
    dstd = float(downside.std()) if len(downside) > 1 else np.nan
    sortino = (float(excess.mean() / dstd * np.sqrt(DAYS_PER_YEAR))
               if dstd and dstd > 0 else np.nan)
    max_dd, max_dd_date = _max_drawdown(eq)
    calmar = float(ann_return / abs(max_dd)) if max_dd < 0 else np.nan

    # cost / yield breakdown (as % of starting capital, and annualized)
    gross = totals["gross_funding"]
    paid = totals["funding_paid"]            # negative number
    borrow = totals["borrow"]
    txn = totals["transaction"]
    pct = lambda x: x / starting_capital * 100.0
    ann_gross_yield = pct(gross) / years

    # carry stats
    n_trades = int(len(period_log))
    deployed_mask = holding > 0
    pct_deployed = float(deployed_mask.mean() * 100.0)
    avg_hold = float(period_log["holding_periods"].mean()) if n_trades else np.nan
    avg_funding_hold = (float(funding_rate[deployed_mask].mean())
                        if deployed_mask.any() else np.nan)
    best_period = float(period_log["net_pnl"].max()) if n_trades else np.nan
    worst_period = float(period_log["net_pnl"].min()) if n_trades else np.nan

    # annualized 8h return while deployed vs flat
    pr = np.asarray(period_net_returns, dtype=float)
    dep_r = pr[deployed_mask]
    flat_r = pr[~deployed_mask]
    ann_when_deployed = (float((1 + np.nanmean(dep_r)) ** PERIODS_PER_YEAR - 1)
                         if dep_r.size else np.nan)
    ann_when_flat = (float((1 + np.nanmean(flat_r)) ** PERIODS_PER_YEAR - 1)
                     if flat_r.size else np.nan)

    # funding risk
    n_neg_funding = int((funding_rate < 0).sum())
    pct_neg_funding = float((funding_rate < 0).mean() * 100.0)
    worst_period_funding_pct = float(np.nanmin(funding_rate))

    # benchmarks
    btc_bh = float(spot_close.iloc[-1] / spot_close.iloc[0] - 1.0)
    btc_bh_ann = float((spot_close.iloc[-1] / spot_close.iloc[0]) ** (1 / years) - 1)
    cash_return = float((1 + risk_free) ** years - 1)

    # yearly net returns from equity
    yearly = {}
    for yr, grp in eq.groupby(eq.index.year):
        if len(grp) > 1:
            yearly[int(yr)] = float(grp.iloc[-1] / grp.iloc[0] - 1.0) * 100.0
    neg_year = any(v < 0 for v in yearly.values())

    # flags
    flags = []
    if ann_return < risk_free:
        flags.append(f"Annualized net {ann_return*100:.2f}% < risk-free 4.5% "
                     f"(worse than cash)")
    if max_dd < -0.20:
        flags.append(f"Max drawdown {max_dd*100:.1f}% worse than -20%")
    if pct_neg_funding > 30:
        flags.append(f"{pct_neg_funding:.0f}% of periods have negative funding "
                     f"(> 30%)")
    if neg_year:
        bad = [f"{y}:{v:.1f}%" for y, v in yearly.items() if v < 0]
        flags.append(f"Negative net return in calendar year(s): {', '.join(bad)}")

    return {
        "total_net_return_pct": total_return * 100,
        "annualized_net_return_pct": ann_return * 100,
        "annualized_gross_funding_yield_pct": ann_gross_yield,
        "cost_funding_paid_pct": pct(paid),
        "cost_borrow_pct": pct(-abs(borrow)),
        "cost_transaction_pct": pct(-abs(txn)),
        "sharpe": sharpe, "sortino": sortino, "calmar": calmar,
        "max_drawdown_pct": max_dd * 100,
        "max_drawdown_date": str(pd.Timestamp(max_dd_date).date()),
        "longest_drawdown_days": _longest_dd_days(eq),
        "n_negative_funding_periods": n_neg_funding,
        "pct_negative_funding_periods": pct_neg_funding,
        "worst_period_funding_pct": worst_period_funding_pct,
        "total_carry_periods": n_trades,
        "avg_hold_periods": avg_hold,
        "avg_funding_during_hold_pct": avg_funding_hold,
        "pct_time_deployed": pct_deployed,
        "best_carry_period_pnl": best_period,
        "worst_carry_period_pnl": worst_period,
        "annualized_return_when_deployed_pct": (ann_when_deployed * 100
                                                if np.isfinite(ann_when_deployed) else np.nan),
        "annualized_return_when_flat_pct": (ann_when_flat * 100
                                            if np.isfinite(ann_when_flat) else np.nan),
        "btc_buyhold_return_pct": btc_bh * 100,
        "btc_buyhold_annualized_pct": btc_bh_ann * 100,
        "cash_return_pct": cash_return * 100,
        "beats_cash": bool(ann_return > risk_free),
        "yearly_net_return_pct": yearly,
        "red_flags": flags,
        "risk_free_used": risk_free,
    }


def print_carry_metrics(m: dict) -> None:
    f = lambda x, p=2, s="": (f"{x:.{p}f}{s}" if isinstance(x, (int, float))
                              and not (isinstance(x, float) and np.isnan(x)) else "—")
    print("PERFORMANCE")
    print(f"  Total net return        : {f(m['total_net_return_pct'],2,'%')}")
    print(f"  Annualized net return   : {f(m['annualized_net_return_pct'],2,'%')}")
    print(f"  Ann. gross funding yield: {f(m['annualized_gross_funding_yield_pct'],2,'%')}")
    print(f"  Sharpe / Sortino / Calmar: {f(m['sharpe'])} / {f(m['sortino'])} / {f(m['calmar'])}")
    print("COSTS (% of starting capital, total)")
    print(f"  Funding paid (neg)      : {f(m['cost_funding_paid_pct'],3,'%')}")
    print(f"  Borrow                  : {f(m['cost_borrow_pct'],3,'%')}")
    print(f"  Transaction             : {f(m['cost_transaction_pct'],3,'%')}")
    print("RISK")
    print(f"  Max drawdown            : {f(m['max_drawdown_pct'],2,'%')} on {m['max_drawdown_date']}")
    print(f"  Longest drawdown        : {m['longest_drawdown_days']} days")
    print(f"  Negative-funding periods: {m['n_negative_funding_periods']} "
          f"({f(m['pct_negative_funding_periods'],1,'%')})")
    print(f"  Worst period funding    : {f(m['worst_period_funding_pct'],4,'%')}/8h")
    print("CARRY STATS")
    print(f"  Carry periods entered   : {m['total_carry_periods']}")
    print(f"  Avg hold                : {f(m['avg_hold_periods'],1)} periods "
          f"({f(m['avg_hold_periods']*8/24,1) if not np.isnan(m['avg_hold_periods']) else '—'} days)")
    print(f"  Avg funding during hold : {f(m['avg_funding_during_hold_pct'],4,'%')}/8h")
    print(f"  % time deployed         : {f(m['pct_time_deployed'],1,'%')}")
    print(f"  Ann. return deployed/flat: {f(m['annualized_return_when_deployed_pct'],2,'%')} / "
          f"{f(m['annualized_return_when_flat_pct'],2,'%')}")
    print("BENCHMARKS")
    print(f"  BTC buy & hold          : {f(m['btc_buyhold_return_pct'],1,'%')} total "
          f"({f(m['btc_buyhold_annualized_pct'],1,'%')} ann.)")
    print(f"  Cash @4.5%              : {f(m['cash_return_pct'],1,'%')} total")
    print(f"  Beats cash?             : {m['beats_cash']}")
    print("YEARLY NET RETURN")
    for y, v in m["yearly_net_return_pct"].items():
        print(f"    {y}: {v:+.2f}%")
    if m["red_flags"]:
        print("RED FLAGS")
        for fl in m["red_flags"]:
            print(f"  ! {fl}")
    else:
        print("RED FLAGS: none")
