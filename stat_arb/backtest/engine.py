"""
backtest/engine.py — vectorized dollar-neutral stat-arb backtest.

StatArbBacktest takes the signals DataFrame (from strategy.signals) plus the two
close series and simulates a dollar-neutral pairs book:

  * Each entry sizes BOTH legs to (current equity)/2 of notional — gross exposure
    = equity, no leverage. Long-spread = long A / short B; short-spread = the
    mirror.
  * One-bar execution lag: the position decided at the close of bar T
    (signals.position[T]) is HELD during bar T+1. We implement this by holding
    position.shift(1); fills happen at the next bar's close (the closest proxy to
    an "open T+1" fill available from adjusted-close data — flagged in the audit).
  * Costs: (transaction_cost_pct + slippage_pct) charged on EACH leg's notional at
    BOTH entry and exit, i.e. a round trip costs ~4*(tc+slip)*notional_per_leg.

run() returns a BacktestResult (equity_curve, trade_log, metrics).
"""

from __future__ import annotations

from dataclasses import dataclass

import numpy as np
import pandas as pd

from backtest import metrics as _metrics
from research import cointegration as ci
from strategy.signals import StatArbSignals


@dataclass
class BacktestResult:
    equity_curve: pd.Series
    trade_log: pd.DataFrame
    metrics: dict


class StatArbBacktest:
    def __init__(self, signals_df: pd.DataFrame, close_a: pd.Series,
                 close_b: pd.Series, starting_capital: float = 100_000,
                 transaction_cost_pct: float = 0.001,
                 slippage_pct: float = 0.0001):
        self.signals = signals_df.reset_index(drop=True)
        self.close_a = close_a
        self.close_b = close_b
        self.starting_capital = float(starting_capital)
        self.tc = float(transaction_cost_pct)
        self.slip = float(slippage_pct)
        self.cost_rate = self.tc + self.slip  # per leg, per side

    def run(self, spy_returns: pd.Series | None = None,
            risk_free: float = 0.045) -> BacktestResult:
        s = self.signals
        dates = pd.to_datetime(s["date"]).values
        idx = pd.DatetimeIndex(s["date"])

        pa = self.close_a.reindex(idx).values.astype(float)
        pb = self.close_b.reindex(idx).values.astype(float)
        zscore = s["zscore"].values
        stop_threshold = self.signals.attrs.get("stop_threshold", None)

        # One-bar execution lag: hold yesterday's target position today.
        target = s["position"].values
        holding = np.zeros_like(target)
        holding[1:] = target[:-1]

        n = len(s)
        equity = self.starting_capital
        eq_curve = np.empty(n, dtype=float)

        sh_a = 0.0   # signed shares currently held in leg A
        sh_b = 0.0   # signed shares currently held in leg B
        trades = []
        # open-trade bookkeeping
        ent_i = ent_pa = ent_pb = ent_z = ent_cost = ent_sh_a = ent_sh_b = None

        for t in range(n):
            prev_h = holding[t - 1] if t > 0 else 0
            h = holding[t]

            # 1) mark existing position to market over [t-1, t]
            if t > 0 and (sh_a != 0.0 or sh_b != 0.0):
                equity += sh_a * (pa[t] - pa[t - 1]) + sh_b * (pb[t] - pb[t - 1])

            # 2) handle a position change at this bar (fill at this bar's close)
            if h != prev_h:
                # close any existing position first
                if prev_h != 0 and (sh_a != 0.0 or sh_b != 0.0):
                    exit_cost = self.cost_rate * (abs(sh_a) * pa[t]
                                                  + abs(sh_b) * pb[t])
                    equity -= exit_cost
                    leg_a_pnl = sh_a * (pa[t] - ent_pa)
                    leg_b_pnl = sh_b * (pb[t] - ent_pb)
                    total_pnl = leg_a_pnl + leg_b_pnl - ent_cost - exit_cost
                    # Trade-log z-scores are the DECISION-bar z (bar t-1), i.e. the
                    # z that actually triggered the fill at bar t under the 1-bar
                    # lag — not the post-fill z. A stop is the close that the state
                    # machine made because |z| breached stop_threshold; otherwise
                    # it is a normal mean-reversion exit (|z| < exit_threshold).
                    exit_z = zscore[t - 1] if t >= 1 else zscore[t]
                    if stop_threshold is not None:
                        reason = "stop" if abs(exit_z) > stop_threshold else "exit"
                    else:
                        reason = "stop" if abs(exit_z) > abs(ent_z) else "exit"
                    trades.append({
                        "entry_date": pd.Timestamp(dates[ent_i]),
                        "exit_date": pd.Timestamp(dates[t]),
                        "entry_zscore": float(ent_z),
                        "exit_zscore": float(exit_z),
                        "exit_reason": reason,
                        "leg_a_pnl": float(leg_a_pnl),
                        "leg_b_pnl": float(leg_b_pnl),
                        "total_pnl": float(total_pnl),
                        "holding_days": int(t - ent_i),
                    })
                    sh_a = sh_b = 0.0

                # open a new position (dollar-neutral, equity/2 per leg)
                if h != 0:
                    notional = equity / 2.0
                    # long-spread (h=1): long A, short B; short-spread mirrors it
                    sh_a = (notional / pa[t]) * (1.0 if h == 1 else -1.0)
                    sh_b = (notional / pb[t]) * (-1.0 if h == 1 else 1.0)
                    ent_cost = self.cost_rate * (abs(sh_a) * pa[t]
                                                 + abs(sh_b) * pb[t])
                    equity -= ent_cost
                    ent_i, ent_pa, ent_pb = t, pa[t], pb[t]
                    # decision-bar z (bar t-1) that triggered this entry fill
                    ent_z = zscore[t - 1] if t >= 1 else zscore[t]

            eq_curve[t] = equity

        # force-close any position still open at the end of the data
        if sh_a != 0.0 or sh_b != 0.0:
            t = n - 1
            exit_cost = self.cost_rate * (abs(sh_a) * pa[t] + abs(sh_b) * pb[t])
            equity -= exit_cost
            leg_a_pnl = sh_a * (pa[t] - ent_pa)
            leg_b_pnl = sh_b * (pb[t] - ent_pb)
            total_pnl = leg_a_pnl + leg_b_pnl - ent_cost - exit_cost
            trades.append({
                "entry_date": pd.Timestamp(dates[ent_i]),
                "exit_date": pd.Timestamp(dates[t]),
                "entry_zscore": float(ent_z),
                "exit_zscore": float(zscore[t]),
                "exit_reason": "eod",
                "leg_a_pnl": float(leg_a_pnl),
                "leg_b_pnl": float(leg_b_pnl),
                "total_pnl": float(total_pnl),
                "holding_days": int(t - ent_i),
            })
            eq_curve[t] = equity

        equity_curve = pd.Series(eq_curve, index=idx, name="equity")
        trade_log = pd.DataFrame(trades, columns=[
            "entry_date", "exit_date", "entry_zscore", "exit_zscore",
            "exit_reason", "leg_a_pnl", "leg_b_pnl", "total_pnl", "holding_days"])

        m = _metrics.compute_metrics(equity_curve, trade_log,
                                     self.starting_capital,
                                     spy_returns=spy_returns,
                                     risk_free=risk_free)
        return BacktestResult(equity_curve=equity_curve, trade_log=trade_log,
                              metrics=m)


def walk_forward(close_a: pd.Series, close_b: pd.Series, ticker_a: str,
                 ticker_b: str, is_years: int = 3, oos_years: int = 1,
                 step_years: int = 1, zscore_window: int = 60,
                 entry_threshold: float = 2.0, exit_threshold: float = 0.5,
                 stop_threshold: float = 3.5, starting_capital: float = 100_000,
                 transaction_cost_pct: float = 0.001,
                 slippage_pct: float = 0.0001) -> dict:
    """Rolling walk-forward: `is_years` in-sample / `oos_years` out-of-sample,
    advancing `step_years` each window.

    LOOK-AHEAD DISCIPLINE: the hedge ratio is fit on the IS slice ONLY (never the
    full period). The z-score for the OOS block is computed over IS+OOS so it is
    warmed up, then sliced to OOS; the state machine restarts FLAT for each OOS
    block (StatArbSignals.walk_zscore). Per-trade Sharpe is reported per OOS
    window; any negative window is flagged.
    """
    a, b = close_a.align(close_b, join="inner")
    idx = a.index
    start_year = idx[0].year
    end_year = idx[-1].year

    windows = []
    yr = start_year
    while True:
        is_start = pd.Timestamp(f"{yr}-01-01")
        oos_start = pd.Timestamp(f"{yr + is_years}-01-01")
        oos_end = pd.Timestamp(f"{yr + is_years + oos_years}-01-01")
        if oos_start.year > end_year:
            break
        # require a non-trivial OOS slice
        if (idx >= oos_start).sum() < 30:
            break
        windows.append((is_start, oos_start, oos_end))
        yr += step_years

    sig = StatArbSignals(ticker_a, ticker_b, hedge_ratio=0.0,
                         zscore_window=zscore_window,
                         entry_threshold=entry_threshold,
                         exit_threshold=exit_threshold,
                         stop_threshold=stop_threshold)

    rows = []
    for is_start, oos_start, oos_end in windows:
        is_mask = (idx >= is_start) & (idx < oos_start)
        full_mask = (idx >= is_start) & (idx < oos_end)
        oos_mask = (idx >= oos_start) & (idx < oos_end)
        if is_mask.sum() < zscore_window + 60 or oos_mask.sum() < 30:
            continue

        # 1) hedge ratio from IS data ONLY
        hedge = ci.compute_hedge_ratio(a[is_mask], b[is_mask])  # static float
        # 2) spread + warmed z-score over IS+OOS using the IS hedge ratio
        spread_full = ci.compute_spread(a[full_mask], b[full_mask], hedge)
        z_full = ci.compute_zscore(spread_full, window=zscore_window)
        # 3) slice to OOS and run the state machine fresh (start flat)
        z_oos = z_full[z_full.index >= oos_start]
        sig.hedge_ratio = float(hedge)
        signal, position = sig.walk_zscore(z_oos.values)
        sig_df = pd.DataFrame({
            "date": z_oos.index,
            "spread": spread_full.reindex(z_oos.index).values,
            "zscore": z_oos.values,
            "signal": signal,
            "position": position,
        })
        sig_df.attrs.update(entry_threshold=entry_threshold,
                            exit_threshold=exit_threshold,
                            stop_threshold=stop_threshold)
        # 4) backtest the OOS block in isolation
        bt = StatArbBacktest(sig_df, a, b, starting_capital=starting_capital,
                             transaction_cost_pct=transaction_cost_pct,
                             slippage_pct=slippage_pct)
        res = bt.run()
        m = res.metrics
        rows.append({
            "oos_start": str(oos_start.date()),
            "oos_end": str(oos_end.date()),
            "hedge_ratio_is": float(hedge),
            "n_trades": m["total_trades"],
            "per_trade_sharpe": m["per_trade_sharpe"],
            "total_return_pct": m["total_return_pct"],
            "max_drawdown_pct": m["max_drawdown_pct"],
            "win_rate_pct": m["win_rate_pct"],
        })

    wf = pd.DataFrame(rows)
    valid = wf["per_trade_sharpe"].dropna()
    avg_sharpe = float(valid.mean()) if len(valid) else float("nan")
    neg_windows = wf[wf["per_trade_sharpe"] < 0]["oos_start"].tolist()
    return {"windows": wf, "avg_oos_per_trade_sharpe": avg_sharpe,
            "negative_windows": neg_windows}

