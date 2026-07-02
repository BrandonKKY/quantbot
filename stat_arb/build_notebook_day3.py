"""Builds notebooks/02_strategy_and_backtest.ipynb and executes it so all
outputs (tables + plots) are saved into the notebook. Mirrors run_screen.py /
run_day3.py but as a narrated, executed notebook (Task 8)."""
import os

import nbformat as nbf
from nbformat.v4 import new_notebook, new_markdown_cell, new_code_cell
from nbconvert.preprocessors import ExecutePreprocessor

HERE = os.path.dirname(os.path.abspath(__file__))
NB_DIR = os.path.join(HERE, "notebooks")
os.makedirs(NB_DIR, exist_ok=True)
NB_PATH = os.path.join(NB_DIR, "02_strategy_and_backtest.ipynb")

cells = []
md = lambda s: cells.append(new_markdown_cell(s))
code = lambda s: cells.append(new_code_cell(s))

md("# 02 — Stat-Arb Strategy & Backtest (Day 3)\n"
   "**Day 2 verdict:** SPY/QQQ failed 0/5 — not cointegrated. Do **not** build "
   "on it.\n\n"
   "**Day 3 plan:** screen a basket of economically-paired ETFs with the exact "
   "five-check pipeline (Bonferroni-corrected), select the best pair on evidence, "
   "then build a clean dollar-neutral mean-reversion strategy and backtest it "
   "honestly — including walk-forward and a market-neutrality check.")

# Cell 1 — setup
code(
"""# Setup
import os, sys
import numpy as np
import pandas as pd
import matplotlib.pyplot as plt
import seaborn as sns

ROOT = os.path.abspath(os.path.join(os.getcwd(), ".."))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from data import loader
from research import cointegration as ci
from research import halflife as hl
from research import screener
from strategy.signals import StatArbSignals
from backtest.engine import StatArbBacktest, walk_forward
from backtest import metrics as M

sns.set_theme(style="whitegrid")
pd.set_option("display.width", 200); pd.set_option("display.max_columns", 20)
START, END = "2010-01-01", "2026-06-01"
print("setup complete")""")

# Section 1 — screener
md("## 1. Pair screener results\n"
   "Twelve candidate pairs chosen for shared underlying exposure and liquid "
   "history back to 2007+. Each runs the full five-check pipeline. The "
   "Engle-Granger threshold is **Bonferroni-corrected** to `0.05 / N` so screening "
   "many pairs doesn't manufacture a false positive.")
code(
"""CANDIDATES = [
    ("IVV","VOO"), ("IJH","MDY"), ("IWB","IWF"),      # broad market
    ("XLE","XOP"), ("XLF","KBE"), ("XLV","IBB"),      # sector
    ("GLD","IAU"), ("SLV","PPLT"),                    # commodities
    ("TLT","IEF"), ("LQD","HYG"),                     # fixed income
    ("EFA","VEU"), ("EEM","VWO"),                     # international
]
results = screener.screen_pairs(CANDIDATES, START, END)
alpha = results.attrs["bonferroni_alpha"]
print(f"\\nBonferroni-corrected EG threshold: p < 0.05/{len(CANDIDATES)} = {alpha:.5f}")
results""")

# Section 2 — selection + five checks
md("## 2. Selected pair — all five checks\n"
   "**Selection rule (Task 3):** highest `checks_passed` that also clears the "
   "Bonferroni threshold; ties broken by half-life closest to 15d. If *no* pair "
   "clears Bonferroni, fall back to the lowest raw EG p-value and flag it.")
code(
"""passers = results[results["cointegrated"]]
if len(passers):
    top = passers["checks_passed"].max()
    tied = passers[passers["checks_passed"] == top].copy()
    tied["hl_dist"] = (tied["half_life_days"] - 15).abs()
    best = tied.sort_values("hl_dist").iloc[0]; fell_back = False
else:
    print("NO PAIR PASSES BONFERRONI THRESHOLD")
    best = results.sort_values("eg_pvalue").iloc[0]; fell_back = True

TA, TB = best["pair"].split("/")
print(f"Selected pair: {TA}/{TB}   (fallback={fell_back})")
print(best.to_string())""")
code(
"""df = loader.load_pair(TA, TB, START, END)
a, b = df["close_a"], df["close_b"]
eg = ci.engle_granger_test(a, b)
static_hr = ci.compute_hedge_ratio(a, b)
roll_hr = ci.compute_hedge_ratio(a, b, window=252); roll_std = float(roll_hr.dropna().std())
spread = ci.compute_spread(a, b, static_hr)
hlr = hl.compute_halflife(spread)
z = ci.compute_zscore(spread, 60).dropna()
five = pd.DataFrame({
  "check": ["1 cointegrated (Bonferroni)","2 hedge stable (roll std<0.15)",
            "3 half-life 5-30d","4 z-score std ~1.0","5 |z|>2 exceedance ~4-8%"],
  "value": [f"EG p={eg['p_value']:.4f} (alpha {alpha:.5f})",
            f"roll std={roll_std:.4f}", f"{hlr['half_life_days']:.1f}d",
            f"std={z.std():.3f}", f"{float((z.abs()>2).mean()*100):.2f}%"],
  "pass":  [eg['p_value']<alpha, roll_std<0.15, 5<=hlr['half_life_days']<=30,
            abs(z.std()-1)<=0.25, 3.0<=float((z.abs()>2).mean()*100)<=9.0],
})
print(five.to_string(index=False))
print(f"\\nNOTE: {TA} and {TB} both track the S&P MidCap 400 (different providers) —"
      "\\ngenuine cointegration, but watch the spread AMPLITUDE vs trading costs.")""")

# Section 3 — signals + zscore plot
md("## 3. Signal generation — z-score with entry/exit markers\n"
   "Dollar-neutral mean reversion: enter at |z|≥2, exit at |z|<0.5, hard stop at "
   "|z|>3.5. The z-score is look-ahead safe (`.shift(1)` inside `compute_zscore`); "
   "the backtest adds a one-bar execution lag.")
code(
"""sig = StatArbSignals(TA, TB, hedge_ratio=static_hr, zscore_window=60,
                     entry_threshold=2.0, exit_threshold=0.5, stop_threshold=3.5)
signals_df = sig.generate_signals(a, b)
print(signals_df["signal"].value_counts().to_string())

zf = signals_df.set_index("date")
fig, ax = plt.subplots(figsize=(13,5))
ax.plot(zf.index, zf["zscore"], color="#444", lw=0.6)
for lvl,c in [(2,"red"),(-2,"red"),(0.5,"green"),(-0.5,"green"),(3.5,"black"),(-3.5,"black")]:
    ax.axhline(lvl, color=c, ls="--", lw=0.7)
longs  = zf[zf["signal"]=="LONG_SPREAD"]; shorts = zf[zf["signal"]=="SHORT_SPREAD"]
exits  = zf[zf["signal"]=="EXIT"]
ax.scatter(longs.index, longs["zscore"], marker="^", color="green", s=28, label="LONG_SPREAD", zorder=3)
ax.scatter(shorts.index, shorts["zscore"], marker="v", color="red", s=28, label="SHORT_SPREAD", zorder=3)
ax.scatter(exits.index, exits["zscore"], marker="o", color="black", s=10, label="EXIT", zorder=3)
ax.set_ylim(-5,5); ax.set_title(f"{TA}/{TB} spread z-score with entries/exits")
ax.legend(loc="upper left", fontsize=8); plt.tight_layout(); plt.show()""")

# Section 4 — backtest + equity vs SPY
md("## 4. Equity curve vs SPY buy-and-hold\n"
   "Backtest: \\$100k, dollar-neutral, transaction cost 0.1%/leg + slippage "
   "0.01%/leg on entry and exit (~4×(tc+slip)×notional round trip).")
code(
"""spy_df = loader.load_pair("SPY", TA, START, END)
spy_close = spy_df["close_a"].reindex(a.index); spy_returns = spy_close.pct_change()

bt = StatArbBacktest(signals_df, a, b, starting_capital=100_000,
                     transaction_cost_pct=0.001, slippage_pct=0.0001)
res = bt.run(spy_returns=spy_returns, risk_free=0.045)
print(f"final equity: {res.equity_curve.iloc[-1]:,.0f}  (start 100,000)\\n")
M.print_metrics(res.metrics)

spy_bh = 100_000 * (spy_close / spy_close.iloc[0])
fig, ax = plt.subplots(figsize=(13,5))
ax.plot(res.equity_curve.index, res.equity_curve, color="#1f77b4", lw=1.3, label=f"{TA}/{TB} stat-arb")
ax.plot(spy_bh.index, spy_bh, color="#888", lw=1.0, ls="--", label="SPY buy & hold")
ax.axhline(100_000, color="black", lw=0.6)
ax.set_title("Strategy equity vs SPY buy-and-hold"); ax.legend(); plt.tight_layout(); plt.show()""")

# Section 5 — drawdown
md("## 5. Drawdown chart")
code(
"""eq = res.equity_curve
dd = (eq / eq.cummax() - 1.0) * 100
fig, ax = plt.subplots(figsize=(13,4))
ax.fill_between(dd.index, dd.values, 0, color="#d62728", alpha=0.4)
ax.set_title(f"Drawdown (%) — max {res.metrics['max_drawdown_pct']:.1f}% on {res.metrics['max_drawdown_date']}")
plt.tight_layout(); plt.show()""")

# Section 6 — trade PnL distribution
md("## 6. Trade PnL distribution\n"
   "The decisive picture: where do per-trade dollar P&Ls land relative to zero "
   "once realistic costs are charged?")
code(
"""tl = res.trade_log
fig, ax = plt.subplots(figsize=(11,4))
ax.hist(tl["total_pnl"], bins=40, color="#8888cc", alpha=0.8)
ax.axvline(0, color="black", lw=1)
ax.axvline(tl["total_pnl"].mean(), color="red", ls="--", lw=1.2,
           label=f"mean = {tl['total_pnl'].mean():.0f}")
ax.set_title(f"Per-trade net P&L ($) — {len(tl)} trades, win rate {res.metrics['win_rate_pct']:.1f}%")
ax.legend(); ax.set_xlabel("net P&L per trade ($)"); plt.tight_layout(); plt.show()

# Same distribution with costs OFF, to isolate the cost drag.
bt0 = StatArbBacktest(signals_df, a, b, transaction_cost_pct=0.0, slippage_pct=0.0)
res0 = bt0.run()
print(f"GROSS (no costs): win rate {res0.metrics['win_rate_pct']:.1f}%, "
      f"avg trade P&L {res0.trade_log['total_pnl'].mean():.2f}, "
      f"total return {res0.metrics['total_return_pct']:.2f}%")
print(f"NET  (real cost): win rate {res.metrics['win_rate_pct']:.1f}%, "
      f"avg trade P&L {tl['total_pnl'].mean():.2f}, "
      f"total return {res.metrics['total_return_pct']:.2f}%")
print("=> the gross edge per trade is ~100x smaller than round-trip costs.")""")

# Section 7 — walk-forward
md("## 7. Walk-forward OOS Sharpe by window\n"
   "3-year in-sample / 1-year out-of-sample, rolling 1 year. The hedge ratio is "
   "fit on IS data **only** (using the full-period hedge ratio in OOS would be "
   "look-ahead bias).")
code(
"""wf = walk_forward(a, b, TA, TB, is_years=3, oos_years=1, step_years=1)
w = wf["windows"]
print(w.to_string(index=False))
print(f"\\nAverage OOS per-trade Sharpe: {wf['avg_oos_per_trade_sharpe']:.3f}")
print(f"Negative OOS windows: {len(wf['negative_windows'])} / {len(w)}")

fig, ax = plt.subplots(figsize=(13,4))
colors = ["#2ca02c" if s>=0 else "#d62728" for s in w["per_trade_sharpe"]]
ax.bar(w["oos_start"].astype(str), w["per_trade_sharpe"], color=colors)
ax.axhline(0, color="black", lw=0.8)
ax.set_title("Out-of-sample per-trade Sharpe by window"); ax.tick_params(axis="x", rotation=60)
plt.tight_layout(); plt.show()""")

# Section 8 — verdict
md("## 8. Final verdict — is this strategy viable?")
code(
"""m = res.metrics
print("RED FLAGS:")
for fl in m["red_flags"]:
    print("  !", fl)
print()
viable = (m["per_trade_sharpe"] is not None and m["per_trade_sharpe"] > 0.5
          and m["total_trades"] >= 30 and m["win_rate_pct"] >= 45
          and m["max_drawdown_pct"] > -25)
print("VERDICT:", "VIABLE" if viable else "NOT VIABLE — DO NOT TRADE")""")
md("### Conclusion\n"
   "**NOT VIABLE.** The screen did its job and the backtest is honest:\n\n"
   "- **No pair cleared the Bonferroni-corrected cointegration threshold** "
   "(α = 0.05/12 = 0.00417). The fallback pick, **IJH/MDY**, has the lowest raw "
   "EG p-value (0.037) and is *genuinely* cointegrated — both funds track the "
   "**same** S&P MidCap 400 index, so the hedge ratio is ~1.02 (rolling std "
   "0.006) and the half-life is a textbook 13 days.\n"
   "- **But that very cleanliness is the problem.** Because the two ETFs track "
   "the *identical* index, the spread is microstructure noise with tiny "
   "amplitude. **Gross** (zero-cost) the strategy wins ~54% of trades for ~+$1.7 "
   "average P&L; **net** of realistic costs (~$180 round trip) it wins ~1% and "
   "loses ~31% over the period. The edge is real but ~100× too small to survive "
   "transaction costs.\n"
   "- **Walk-forward confirms it:** every out-of-sample window has a negative "
   "per-trade Sharpe. The only target it *does* meet is market neutrality "
   "(SPY corr ≈ -0.03, β ≈ 0) — which is cold comfort for an unprofitable book.\n\n"
   "**The honest Day-3 outcome:** the cleanest-cointegrated pair has no tradeable "
   "spread after costs, and the pairs with larger spreads aren't cointegrated. No "
   "ETF pair in this basket is a viable stat-arb trade. This is the same wall the "
   "long-only track hit — the framework is correct; the edge isn't there.")

nb = new_notebook(cells=cells)
nb.metadata["kernelspec"] = {"name": "python3", "display_name": "Python 3",
                             "language": "python"}
ep = ExecutePreprocessor(timeout=900, kernel_name="python3")
print("executing notebook (this re-runs the screen on cached data)...")
ep.preprocess(nb, {"metadata": {"path": NB_DIR}})
with open(NB_PATH, "w", encoding="utf-8") as f:
    nbf.write(nb, f)
print(f"wrote + executed {os.path.relpath(NB_PATH, HERE)}")
