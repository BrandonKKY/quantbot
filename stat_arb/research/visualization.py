"""
research/visualization.py — diagnostic plots for the spread research.

Each function takes the relevant data plus a filename and writes a PNG to
research/plots/. Plots are saved (not shown) so the module runs headless inside
a notebook or a script.
"""

from __future__ import annotations

import os

import matplotlib
matplotlib.use("Agg")  # headless backend; we save files, never display
import matplotlib.pyplot as plt
import numpy as np
import pandas as pd
import seaborn as sns
from scipy import stats

sns.set_theme(style="whitegrid")

_HERE = os.path.dirname(os.path.abspath(__file__))
_PLOTS_DIR = os.path.join(_HERE, "plots")


def _path(filename: str) -> str:
    os.makedirs(_PLOTS_DIR, exist_ok=True)
    return os.path.join(_PLOTS_DIR, filename)


def _save(fig, filename: str) -> str:
    p = _path(filename)
    fig.tight_layout()
    fig.savefig(p, dpi=120)
    plt.close(fig)
    print(f"  saved {os.path.relpath(p, _HERE)}")
    return p


def plot_price_series(close_a, close_b, filename, label_a="SPY", label_b="QQQ"):
    fig, ax1 = plt.subplots(figsize=(12, 5))
    ax1.plot(close_a.index, close_a.values, color="#1f77b4", label=label_a)
    ax1.set_ylabel(f"{label_a} (adj close)", color="#1f77b4")
    ax1.tick_params(axis="y", labelcolor="#1f77b4")
    ax2 = ax1.twinx()
    ax2.plot(close_b.index, close_b.values, color="#d62728", label=label_b)
    ax2.set_ylabel(f"{label_b} (adj close)", color="#d62728")
    ax2.tick_params(axis="y", labelcolor="#d62728")
    ax2.grid(False)
    ax1.set_title(f"{label_a} vs {label_b} — Adjusted Close (2010–2026)")
    return _save(fig, filename)


def plot_spread(spread, filename):
    s = spread.dropna()
    mu, sd = s.mean(), s.std()
    fig, ax = plt.subplots(figsize=(12, 5))
    ax.plot(s.index, s.values, color="#333333", lw=0.8, label="log spread")
    ax.axhline(mu, color="black", ls="--", lw=1, label="mean")
    for k, a in [(1, 0.18), (2, 0.10)]:
        ax.axhspan(mu - k * sd, mu + k * sd, color="steelblue", alpha=a,
                   label=f"±{k} std")
    ax.set_title("SPY/QQQ Log Spread")
    ax.legend(loc="upper left", fontsize=8)
    return _save(fig, filename)


def plot_zscore(zscore, filename):
    z = zscore.dropna()
    fig, ax = plt.subplots(figsize=(12, 5))
    ax.plot(z.index, z.values, color="#444444", lw=0.7)
    for lvl in (0, 1, -1, 2, -2, 3, -3):
        ax.axhline(lvl, color="grey", ls=":" if abs(lvl) != 2 else "--",
                   lw=0.8)
    ax.axhspan(2, 3, color="red", alpha=0.12)
    ax.axhspan(-3, -2, color="red", alpha=0.12)
    ax.set_ylim(min(-4, z.min()), max(4, z.max()))
    ax.set_title("SPY/QQQ Spread Z-Score (60-day rolling) — ±2..±3 = entry zone")
    return _save(fig, filename)


def plot_rolling_hedge_ratio(rolling_hr, filename, static_hr=None):
    r = rolling_hr.dropna()
    fig, ax = plt.subplots(figsize=(12, 5))
    ax.plot(r.index, r.values, color="#2ca02c", lw=1.0, label="rolling hedge ratio")
    if static_hr is not None:
        ax.axhline(static_hr, color="black", ls="--", lw=1,
                   label=f"static = {static_hr:.3f}")
    ax.set_title("Rolling Hedge Ratio (252-day window) — stability check")
    ax.legend(loc="upper left", fontsize=8)
    return _save(fig, filename)


def plot_rolling_halflife(rolling_hl, filename):
    h = rolling_hl.dropna()
    fig, ax = plt.subplots(figsize=(12, 5))
    ax.plot(h.index, h.values, color="#9467bd", lw=1.0, label="rolling half-life")
    ax.axhspan(5, 30, color="green", alpha=0.12, label="tradeable band (5–30d)")
    ax.axhline(5, color="green", ls=":", lw=0.8)
    ax.axhline(30, color="green", ls=":", lw=0.8)
    ax.set_ylim(0, min(200, max(60, np.nanpercentile(h.values, 95) if len(h) else 60)))
    ax.set_title("Rolling Half-Life of Mean Reversion (days)")
    ax.legend(loc="upper right", fontsize=8)
    return _save(fig, filename)


def plot_zscore_distribution(zscore, filename):
    z = zscore.dropna().values
    fig, ax = plt.subplots(figsize=(10, 5))
    ax.hist(z, bins=80, density=True, color="#8888cc", alpha=0.7,
            label="z-score (empirical)")
    xs = np.linspace(min(-4, z.min()), max(4, z.max()), 400)
    ax.plot(xs, stats.norm.pdf(xs), color="black", lw=1.5,
            label="standard normal N(0,1)")
    ax.set_title("Z-Score Distribution vs Standard Normal")
    ax.legend(fontsize=9)
    return _save(fig, filename)
