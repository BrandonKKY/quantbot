"""
backtest/carry_engine.py — funding-carry yield backtest (Day 6).

Different from StatArbBacktest: revenue is funding YIELD collected on a
delta-neutral (long spot / short perp) position, not spread P&L. Because the book
is delta-neutral by construction, BTC's direction is irrelevant and we model P&L
as funding accrual minus borrow and transaction costs (basis-convergence mark is
mean-zero noise on a delta-neutral book and is excluded, per the Day-5 finding /
the brief's revenue model).

Funding units: PERCENT per 8h (income fraction = funding_rate / 100).
Crypto trades 24/7: 3 funding periods/day, 1095/year.
"""

from __future__ import annotations

from dataclasses import dataclass

import numpy as np
import pandas as pd

from backtest import carry_metrics as _cm


@dataclass
class CarryResult:
    equity_curve: pd.Series      # daily portfolio value
    period_log: pd.DataFrame     # one row per carry period
    metrics: dict


class CarryBacktest:
    def __init__(self, signals_df: pd.DataFrame, basis_df: pd.DataFrame,
                 starting_capital: float = 100_000, position_size_pct: float = 0.8,
                 spot_fee_pct: float = 0.001, perp_fee_pct: float = 0.001,
                 slippage_pct: float = 0.0001,
                 borrow_cost_annual_pct: float = 0.02):
        self.signals = signals_df.reset_index(drop=True)
        self.basis = basis_df
        self.cap = float(starting_capital)
        self.size = float(position_size_pct)
        self.spot_fee = float(spot_fee_pct)
        self.perp_fee = float(perp_fee_pct)
        self.slip = float(slippage_pct)
        self.borrow_annual = float(borrow_cost_annual_pct)
        # round-trip txn rate across BOTH legs (spot+perp), one side:
        self._entry_cost_rate = (self.spot_fee + self.slip) + (self.perp_fee + self.slip)
        self._borrow_per_period = self.borrow_annual / 365.0 / 3.0  # 8h slice

    def run(self, risk_free: float = 0.045) -> CarryResult:
        s = self.signals
        idx = pd.DatetimeIndex(pd.to_datetime(s["timestamp"]))
        funding = s["funding_rate"].values.astype(float)        # percent / 8h
        avg_funding = s["avg_funding"].values.astype(float)
        entry_thr = self.signals.attrs.get("entry_threshold", 0.01)

        # 1-period execution lag: hold last period's target position now
        target = s["position"].values
        holding = np.zeros_like(target)
        holding[1:] = target[:-1]

        # spot price aligned to the funding grid (for the BTC benchmark)
        spot = self.basis["spot_close"].reindex(idx).ffill()

        n = len(s)
        equity = self.cap
        eq_8h = np.empty(n, dtype=float)
        period_net_ret = np.zeros(n, dtype=float)   # per-8h net return on equity

        cum_gross = cum_paid = cum_borrow = cum_txn = 0.0
        trades = []
        # open-trade bookkeeping
        ent_i = ent_notional = ent_fund = None
        gross_in_trade = paid_in_trade = borrow_in_trade = txn_in_trade = 0.0
        fund_sum = 0.0

        notional = 0.0
        for t in range(n):
            prev_h = holding[t - 1] if t > 0 else 0
            h = holding[t]
            eq_before = equity
            period_income = 0.0

            # entry transition (fill at this period)
            if h == 1 and prev_h == 0:
                notional = self.size * equity
                tc = self._entry_cost_rate * notional
                equity -= tc
                cum_txn += tc
                ent_i, ent_notional, ent_fund = t, notional, funding[t]
                gross_in_trade = paid_in_trade = borrow_in_trade = 0.0
                txn_in_trade = tc
                fund_sum = 0.0

            # accrue funding + borrow while holding (this period)
            if h == 1:
                income = notional * funding[t] / 100.0   # percent -> fraction
                borrow = notional * self._borrow_per_period
                equity += income - borrow
                period_income += income - borrow
                cum_borrow += borrow
                borrow_in_trade += borrow
                fund_sum += funding[t]
                if income >= 0:
                    cum_gross += income
                    gross_in_trade += income
                else:
                    cum_paid += income           # negative
                    paid_in_trade += income

            # exit transition (close at this period)
            if h == 0 and prev_h == 1:
                tc = self._entry_cost_rate * notional
                equity -= tc
                cum_txn += tc
                txn_in_trade += tc
                period_income -= tc
                # classify exit reason from the decision bar (t-1)
                dec = avg_funding[t - 1] if t >= 1 else avg_funding[t]
                dec_rate = funding[t - 1] if t >= 1 else funding[t]
                reason = ("NEGATIVE_FUNDING" if dec_rate < -entry_thr
                          else "LOW_FUNDING")
                hold_periods = t - ent_i
                trades.append({
                    "entry_date": idx[ent_i], "exit_date": idx[t],
                    "entry_funding_rate": float(ent_fund),
                    "avg_funding_during_hold": float(fund_sum / max(hold_periods, 1)),
                    "gross_funding_collected": float(gross_in_trade),
                    "funding_paid": float(paid_in_trade),
                    "borrow_cost_during_hold": float(borrow_in_trade),
                    "transaction_costs": float(txn_in_trade),
                    "net_pnl": float(gross_in_trade + paid_in_trade
                                     - borrow_in_trade - txn_in_trade),
                    "holding_periods": int(hold_periods),
                    "exit_reason": reason,
                })
                notional = 0.0

            eq_8h[t] = equity
            period_net_ret[t] = (equity - eq_before) / eq_before if eq_before else 0.0

        # force-close a position open at the end of data
        if holding[-1] == 1 and ent_i is not None:
            t = n - 1
            tc = self._entry_cost_rate * notional
            equity -= tc
            cum_txn += tc
            txn_in_trade += tc
            hold_periods = t - ent_i + 1
            trades.append({
                "entry_date": idx[ent_i], "exit_date": idx[t],
                "entry_funding_rate": float(ent_fund),
                "avg_funding_during_hold": float(fund_sum / max(hold_periods, 1)),
                "gross_funding_collected": float(gross_in_trade),
                "funding_paid": float(paid_in_trade),
                "borrow_cost_during_hold": float(borrow_in_trade),
                "transaction_costs": float(txn_in_trade),
                "net_pnl": float(gross_in_trade + paid_in_trade
                                 - borrow_in_trade - txn_in_trade),
                "holding_periods": int(hold_periods),
                "exit_reason": "END_OF_DATA",
            })
            eq_8h[t] = equity

        equity_8h = pd.Series(eq_8h, index=idx, name="equity")
        equity_daily = equity_8h.resample("1D").last().dropna()
        period_log = pd.DataFrame(trades, columns=[
            "entry_date", "exit_date", "entry_funding_rate",
            "avg_funding_during_hold", "gross_funding_collected", "funding_paid",
            "borrow_cost_during_hold", "transaction_costs", "net_pnl",
            "holding_periods", "exit_reason"])

        totals = {"gross_funding": cum_gross, "funding_paid": cum_paid,
                  "borrow": cum_borrow, "transaction": cum_txn}
        metrics = _cm.compute_carry_metrics(
            equity_daily, period_log, holding, funding, period_net_ret,
            spot, self.cap, totals, risk_free=risk_free)
        return CarryResult(equity_curve=equity_daily, period_log=period_log,
                           metrics=metrics)
