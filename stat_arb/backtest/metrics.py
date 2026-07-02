"""
backtest/metrics.py — performance, risk, trade and market-neutrality metrics.

compute_metrics(equity_curve, trade_log, starting_capital, spy_returns, ...)
returns a flat dict consumed by the report and the notebook. Every number is
computed from the realized equity curve / trade log — nothing is annualized by a
shortcut that hides the sample size.
"""

from __future__ import annotations

import numpy as np
import pandas as pd

TRADING_DAYS = 252


def _max_drawdown(equity: pd.Series):
    """Return (max_drawdown_pct as a negative fraction, date_of_trough)."""
    running_max = equity.cummax()
    dd = equity / running_max - 1.0
    trough = dd.idxmin()
    return float(dd.min()), trough


def _avg_drawdown_duration(equity: pd.Series) -> float:
    """Average length (in bars) of underwater stretches (equity below prior peak)."""
    running_max = equity.cummax()
    underwater = (equity < running_max).values
    durations = []
    run = 0
    for u in underwater:
        if u:
            run += 1
        elif run > 0:
            durations.append(run)
            run = 0
    if run > 0:
        durations.append(run)
    return float(np.mean(durations)) if durations else 0.0


def compute_metrics(equity_curve: pd.Series, trade_log: pd.DataFrame,
                    starting_capital: float, spy_returns: pd.Series | None = None,
                    risk_free: float = 0.045) -> dict:
    """Compute the full Day-3 metric set. `spy_returns` is a daily-return Series
    (aligned by date) used for the market-neutrality check; pass None to skip it.
    """
    eq = equity_curve.dropna()
    rets = eq.pct_change().dropna()
    n_days = len(eq)
    years = n_days / TRADING_DAYS if n_days else np.nan

    # --- Performance ---------------------------------------------------------
    total_return = float(eq.iloc[-1] / eq.iloc[0] - 1.0) if n_days else np.nan
    ann_return = (float((eq.iloc[-1] / eq.iloc[0]) ** (1.0 / years) - 1.0)
                  if years and years > 0 else np.nan)

    rf_daily = (1.0 + risk_free) ** (1.0 / TRADING_DAYS) - 1.0
    excess = rets - rf_daily
    vol_daily = float(rets.std())
    ann_vol = vol_daily * np.sqrt(TRADING_DAYS)
    sharpe = (float(excess.mean() / rets.std() * np.sqrt(TRADING_DAYS))
              if rets.std() > 0 else np.nan)

    downside = rets[rets < 0]
    downside_std = float(downside.std()) if len(downside) > 1 else np.nan
    sortino = (float(excess.mean() / downside_std * np.sqrt(TRADING_DAYS))
               if downside_std and downside_std > 0 else np.nan)

    max_dd, max_dd_date = _max_drawdown(eq)
    calmar = (float(ann_return / abs(max_dd))
              if max_dd < 0 and not np.isnan(ann_return) else np.nan)
    avg_dd_dur = _avg_drawdown_duration(eq)

    # --- Trade statistics ----------------------------------------------------
    tl = trade_log
    n_trades = int(len(tl))
    if n_trades:
        pnl = tl["total_pnl"]
        wins = pnl[pnl > 0]
        losses = pnl[pnl < 0]
        win_rate = float((pnl > 0).mean() * 100.0)
        avg_win = float(wins.mean()) if len(wins) else 0.0
        avg_loss = float(losses.mean()) if len(losses) else 0.0
        profit_factor = (float(wins.sum() / abs(losses.sum()))
                         if losses.sum() != 0 else np.inf)
        avg_hold = float(tl["holding_days"].mean())
        n_stopped = int((tl["exit_reason"] == "stop").sum())
        n_normal = int((tl["exit_reason"] == "exit").sum())
        n_eod = int((tl["exit_reason"] == "eod").sum())
        pct_stopped = float(n_stopped / n_trades * 100.0)

        # Per-trade Sharpe: trade returns as a fraction of starting capital
        # (positions are ~full-capital dollar-neutral), annualized by the average
        # holding period -> sqrt(252 / avg_hold) trades-per-year scaling.
        trade_rets = (pnl / starting_capital).values
        if len(trade_rets) > 1 and np.std(trade_rets, ddof=1) > 0 and avg_hold > 0:
            per_trade_sharpe = float(
                np.mean(trade_rets) / np.std(trade_rets, ddof=1)
                * np.sqrt(TRADING_DAYS / avg_hold))
        else:
            per_trade_sharpe = np.nan
    else:
        win_rate = avg_win = avg_loss = avg_hold = pct_stopped = np.nan
        profit_factor = per_trade_sharpe = np.nan
        n_stopped = n_normal = n_eod = 0

    # --- Market neutrality ---------------------------------------------------
    spy_corr = spy_beta = np.nan
    if spy_returns is not None and len(rets) > 2:
        aligned = pd.concat([rets.rename("strat"),
                             spy_returns.rename("spy")], axis=1).dropna()
        if len(aligned) > 2 and aligned["spy"].std() > 0:
            spy_corr = float(aligned["strat"].corr(aligned["spy"]))
            spy_beta = float(np.cov(aligned["strat"], aligned["spy"])[0, 1]
                             / np.var(aligned["spy"]))

    # --- Red-flag checks -----------------------------------------------------
    flags = []
    if not np.isnan(per_trade_sharpe) and per_trade_sharpe < 0.5:
        flags.append(f"Per-trade Sharpe {per_trade_sharpe:.2f} < 0.5")
    if max_dd < -0.25:
        flags.append(f"Max drawdown {max_dd*100:.1f}% worse than -25%")
    if not np.isnan(win_rate) and win_rate < 45:
        flags.append(f"Win rate {win_rate:.1f}% < 45%")
    if n_trades < 30:
        flags.append(f"Only {n_trades} trades (< 30) — thin sample")
    if not np.isnan(spy_corr) and abs(spy_corr) > 0.3:
        flags.append(f"|SPY correlation| {abs(spy_corr):.2f} > 0.3 — NOT market neutral")

    return {
        # performance
        "total_return_pct": total_return * 100.0 if not np.isnan(total_return) else np.nan,
        "annualized_return_pct": ann_return * 100.0 if not np.isnan(ann_return) else np.nan,
        "sharpe": sharpe,
        "per_trade_sharpe": per_trade_sharpe,
        "sortino": sortino,
        "calmar": calmar,
        # risk
        "max_drawdown_pct": max_dd * 100.0,
        "max_drawdown_date": str(pd.Timestamp(max_dd_date).date()) if n_days else None,
        "avg_drawdown_duration_days": avg_dd_dur,
        "annualized_vol_pct": ann_vol * 100.0,
        # trades
        "total_trades": n_trades,
        "win_rate_pct": win_rate,
        "avg_win": avg_win,
        "avg_loss": avg_loss,
        "profit_factor": profit_factor,
        "avg_holding_days": avg_hold,
        "trades_stopped": n_stopped,
        "trades_exited_normal": n_normal,
        "trades_eod_closed": n_eod,
        "pct_stopped": pct_stopped,
        # market neutrality
        "spy_correlation": spy_corr,
        "spy_beta": spy_beta,
        # flags
        "red_flags": flags,
        "risk_free_used": risk_free,
    }


def print_metrics(m: dict) -> None:
    """Pretty-print the metric dict with the required WARNING lines."""
    def f(x, p=2, suf=""):
        return f"{x:.{p}f}{suf}" if isinstance(x, (int, float)) and not (
            isinstance(x, float) and np.isnan(x)) else "—"

    print("PERFORMANCE")
    print(f"  Total return            : {f(m['total_return_pct'], 2, '%')}")
    print(f"  Annualized return       : {f(m['annualized_return_pct'], 2, '%')}")
    print(f"  Sharpe (daily, rf={m['risk_free_used']:.1%}) : {f(m['sharpe'])}")
    print(f"  Per-trade Sharpe        : {f(m['per_trade_sharpe'])}")
    print(f"  Sortino                 : {f(m['sortino'])}")
    print(f"  Calmar                  : {f(m['calmar'])}")
    print("RISK")
    print(f"  Max drawdown            : {f(m['max_drawdown_pct'], 2, '%')} "
          f"on {m['max_drawdown_date']}")
    print(f"  Avg drawdown duration   : {f(m['avg_drawdown_duration_days'], 1)} days")
    print(f"  Annualized volatility   : {f(m['annualized_vol_pct'], 2, '%')}")
    print("TRADES")
    print(f"  Total trades            : {m['total_trades']}")
    print(f"  Win rate                : {f(m['win_rate_pct'], 1, '%')}")
    print(f"  Avg win / avg loss      : {f(m['avg_win'])} / {f(m['avg_loss'])}")
    print(f"  Profit factor           : {f(m['profit_factor'])}")
    print(f"  Avg holding period      : {f(m['avg_holding_days'], 1)} days")
    print(f"  Stopped / normal / eod  : {m['trades_stopped']} / "
          f"{m['trades_exited_normal']} / {m['trades_eod_closed']} "
          f"({f(m['pct_stopped'], 1, '%')} stopped)")
    print("MARKET NEUTRALITY")
    print(f"  Corr with SPY returns   : {f(m['spy_correlation'])}")
    print(f"  Beta to SPY             : {f(m['spy_beta'])}")
    if not np.isnan(m["spy_correlation"]) and abs(m["spy_correlation"]) > 0.3:
        print(f"  *** WARNING: |SPY correlation| {abs(m['spy_correlation']):.2f} "
              f"> 0.3 — NOT genuinely market neutral ***")
    if m["red_flags"]:
        print("RED FLAGS")
        for fl in m["red_flags"]:
            print(f"  ! {fl}")
    else:
        print("RED FLAGS: none")
