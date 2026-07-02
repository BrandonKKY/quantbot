"""
strategy/carry_strategy.py — funding-rate CARRY signal generation (Day 6).

This is a YIELD strategy, not a spread trade. The position is delta-neutral
(long spot / short perp); revenue is the 8-hour funding payment collected while
funding is positive. We enter when smoothed funding is attractively positive and
exit when it fades or turns sharply negative.

Funding units: PERCENT per 8h (0.01 = 0.01%/8h ≈ 11% annualized), matching
data.basis_loader.load_full_funding_history.
"""

from __future__ import annotations

import numpy as np
import pandas as pd


class CarryStrategy:
    def __init__(self, entry_funding_threshold: float = 0.01,
                 exit_funding_threshold: float = 0.0,
                 lookback_periods: int = 3, min_hold_periods: int = 1):
        self.entry_threshold = float(entry_funding_threshold)
        self.exit_threshold = float(exit_funding_threshold)
        self.lookback = int(lookback_periods)
        self.min_hold = int(min_hold_periods)

    def generate_signals(self, basis_df: pd.DataFrame,
                         funding_df: pd.DataFrame) -> pd.DataFrame:
        """Return timestamp / funding_rate / avg_funding / signal / position.

        signal  : 'ENTER_CARRY' / 'EXIT_CARRY' / 'HOLD'
        position: 1 (in carry) / 0 (flat), decided at each 8h close. The backtest
                  applies a 1-period execution lag (hold position.shift(1)).

        LOOK-AHEAD PREVENTION (critical): avg_funding at period T must use only
        funding rates up to and including T-1 — the rate for period T is paid at
        the END of T, so it is not known when we decide at the start of T. We
        therefore .shift(1) the funding series BEFORE the rolling mean, so
        avg_funding[T] = mean(funding[T-lookback .. T-1]). Entering on avg_funding
        never peeks at the current period's own (future-settled) rate.
        """
        f = funding_df.copy()
        if "funding_rate" not in f.columns:
            raise ValueError("funding_df must have a 'funding_rate' column")
        fr = f["funding_rate"].astype(float)

        # look-ahead-safe smoothed funding (shift BEFORE rolling)
        avg_funding = fr.shift(1).rolling(self.lookback).mean()

        rates = fr.values
        avgs = avg_funding.values
        n = len(fr)
        signal = np.empty(n, dtype=object)
        position = np.zeros(n, dtype=int)

        pos = 0
        held = 0
        for t in range(n):
            a = avgs[t]
            r = rates[t]
            if not np.isfinite(a):           # warm-up: stay flat
                signal[t] = "HOLD"
                position[t] = 0
                pos, held = 0, 0
                continue

            if pos == 0:
                if a > self.entry_threshold:
                    pos, held = 1, 0
                    signal[t] = "ENTER_CARRY"
                else:
                    signal[t] = "HOLD"
            else:
                held += 1
                sharply_negative = r < -self.entry_threshold
                can_exit = held >= self.min_hold
                if can_exit and (a < self.exit_threshold or sharply_negative):
                    pos = 0
                    signal[t] = "EXIT_CARRY"
                    held = 0
                else:
                    signal[t] = "HOLD"
            position[t] = pos

        out = pd.DataFrame({
            "timestamp": fr.index,
            "funding_rate": rates,
            "avg_funding": avgs,
            "signal": signal,
            "position": position,
        })
        out.attrs.update(entry_threshold=self.entry_threshold,
                         exit_threshold=self.exit_threshold,
                         lookback_periods=self.lookback,
                         min_hold_periods=self.min_hold)
        return out
