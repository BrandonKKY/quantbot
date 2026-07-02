"""
strategy/signals.py — stat-arb spread signal generation.

A mean-reversion pairs strategy on a (look-ahead-safe) rolling z-score of the
log spread:

    spread_t = log(A_t) - hedge_ratio * log(B_t)
    z_t      = (spread_t - mean_{t-window..t-1}) / std_{t-window..t-1}

  * LONG_SPREAD  (long A, short B)  when z < -entry_threshold   (spread cheap)
  * SHORT_SPREAD (short A, long B)  when z > +entry_threshold   (spread rich)
  * EXIT         when |z| < exit_threshold                       (reverted)
  * STOP         when |z| > stop_threshold                       (regime break)

Only one position at a time. Signals are emitted at the CLOSE of bar T and are
meant to be executed on bar T+1 (the backtest applies that one-bar lag) — see the
look-ahead note below.
"""

from __future__ import annotations

import numpy as np
import pandas as pd

from research import cointegration as ci


class StatArbSignals:
    """Generate spread / z-score / signal / position columns for a pair."""

    def __init__(self, ticker_a: str, ticker_b: str, hedge_ratio: float,
                 zscore_window: int = 60, entry_threshold: float = 2.0,
                 exit_threshold: float = 0.5, stop_threshold: float = 3.5):
        self.ticker_a = ticker_a
        self.ticker_b = ticker_b
        self.hedge_ratio = float(hedge_ratio)
        self.zscore_window = int(zscore_window)
        self.entry_threshold = float(entry_threshold)
        self.exit_threshold = float(exit_threshold)
        self.stop_threshold = float(stop_threshold)

    def generate_signals(self, close_a: pd.Series,
                         close_b: pd.Series) -> pd.DataFrame:
        """Return a DataFrame indexed by date with columns:
        date, spread, zscore, signal, position.

        signal  : "LONG_SPREAD" / "SHORT_SPREAD" / "EXIT" / "HOLD"
        position: 1 (long spread) / -1 (short spread) / 0 (flat), as decided at
                  the close of each bar. The backtest executes this with a
                  one-bar lag, so position[T] is *held during* bar T+1.

        LOOK-AHEAD PREVENTION (critical): the z-score uses
        research.cointegration.compute_zscore, which shifts the spread by one bar
        BEFORE computing the rolling mean/std (the same .shift(1) pattern verified
        in Day 2). So z_T normalizes the CURRENT spread against the strictly-past
        distribution spread[T-window .. T-1]; the current bar never leaks into its
        own normalization. The remaining one-bar execution lag (signal at close T,
        fill at T+1) is enforced in the backtest engine, not here.
        """
        # Align both legs to a common index before doing anything.
        a, b = close_a.align(close_b, join="inner")
        spread = ci.compute_spread(a, b, self.hedge_ratio)
        zscore = ci.compute_zscore(spread, window=self.zscore_window)
        signal, position = self.walk_zscore(zscore.values)
        out = pd.DataFrame({
            "date": spread.index,
            "spread": spread.values,
            "zscore": zscore.values,
            "signal": signal,
            "position": position,
        })
        # Carry thresholds so the backtest can classify exits (stop vs normal)
        # against the true stop level using the decision-bar z-score.
        out.attrs.update(entry_threshold=self.entry_threshold,
                         exit_threshold=self.exit_threshold,
                         stop_threshold=self.stop_threshold)
        return out

    def walk_zscore(self, z: np.ndarray):
        """Run the entry/exit/stop state machine over a z-score array, starting
        FLAT. Returns (signal[object], position[int]). Reused by walk-forward so
        every OOS block starts flat with a warmed-up (IS-fed) z-score."""
        n = len(z)
        signal = np.empty(n, dtype=object)
        position = np.zeros(n, dtype=int)
        pos = 0
        for t in range(n):
            zt = z[t]
            if not np.isfinite(zt):
                # Warm-up (window not yet filled) — stay flat, emit HOLD.
                signal[t] = "HOLD"
                position[t] = 0
                pos = 0
                continue
            if pos == 0:
                if zt < -self.entry_threshold:
                    pos = 1
                    signal[t] = "LONG_SPREAD"
                elif zt > self.entry_threshold:
                    pos = -1
                    signal[t] = "SHORT_SPREAD"
                else:
                    signal[t] = "HOLD"
            else:
                # In a position: stop dominates (regime break), then mean-revert exit.
                if abs(zt) > self.stop_threshold or abs(zt) < self.exit_threshold:
                    pos = 0
                    signal[t] = "EXIT"   # backtest classifies stop vs normal by |z|
                else:
                    signal[t] = "HOLD"
            position[t] = pos
        return signal, position
