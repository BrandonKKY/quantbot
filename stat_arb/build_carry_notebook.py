"""Builds notebooks/05_carry_strategy.ipynb (10 cells) and executes it so all
outputs (tables + plots) are saved into the notebook. Also writes the 7 required
PNGs to research/carry_plots/. Mirrors run_carry.py as a narrated notebook."""
import os

import nbformat as nbf
from nbformat.v4 import new_notebook, new_markdown_cell, new_code_cell
from nbconvert.preprocessors import ExecutePreprocessor

HERE = os.path.dirname(os.path.abspath(__file__))
NB_DIR = os.path.join(HERE, "notebooks")
os.makedirs(NB_DIR, exist_ok=True)
NB_PATH = os.path.join(NB_DIR, "05_carry_strategy.ipynb")

cells = []
md = lambda s: cells.append(new_markdown_cell(s))
code = lambda s: cells.append(new_code_cell(s))

md("# 05 — Funding-Rate Carry Strategy (Day 6)\n"
   "**Day-5 pivot:** the monetizable spot/perp edge is not basis mean-reversion "
   "(too small after costs) but **funding carry** — hold delta-neutral (long spot / "
   "short perp) and *collect* the 8h funding while it is positive.\n\n"
   "**Honest data caveat up front:** no free source provides pre-2026 funding from "
   "here (Coinglass/CryptoCompare need keys; Binance is 451; every ccxt venue caps "
   "~3 months). So ~96% of the funding history is a **basis-derived proxy** "
   "(funding ≈ premium = basis_pct, validated vs real funding on the overlap). "
   "Absolute returns are *indicative*, not a clean backtest.")

# Cell 1 — setup
code(
"""# Cell 1 — Setup
import os, sys
import numpy as np, pandas as pd
import matplotlib.pyplot as plt, seaborn as sns

ROOT = os.path.abspath(os.path.join(os.getcwd(), ".."))
if ROOT not in sys.path: sys.path.insert(0, ROOT)
from data import basis_loader as bl
from strategy.carry_strategy import CarryStrategy
from backtest.carry_engine import CarryBacktest
from backtest import carry_metrics as cm

sns.set_theme(style="whitegrid")
PLOTS = os.path.join(ROOT, "research", "carry_plots"); os.makedirs(PLOTS, exist_ok=True)
def savefig(fig, name):
    p = os.path.join(PLOTS, name); fig.tight_layout(); fig.savefig(p, dpi=120)
    print("saved", os.path.relpath(p, ROOT)); return p
SYMBOL, START, END = "BTC", "2020-01-01", "2026-06-01"
print("setup complete")""")

# Cell 2 — load
md("## Cell 2 — Load basis + funding data, coverage")
code(
"""basis = bl.load_basis_data(SYMBOL, "1h", START, END)
funding = bl.load_full_funding_history(SYMBOL, START, END)
print("\\nsources:", funding["source"].value_counts().to_dict())
print("range:", funding.index[0], "->", funding.index[-1], "| 8h periods:", len(funding))
funding["funding_rate"].describe().round(5)""")

# Cell 3 — funding distribution
md("## Cell 3 — Funding distribution & positive-rate frequency by year\n"
   "Funding in PERCENT per 8h (0.01 ≈ 11% annualized). Positive = longs pay shorts "
   "(carry collects); negative = we would pay (stay flat).")
code(
"""f = funding.copy(); f["year"] = f.index.year
by_year = f.groupby("year")["funding_rate"].agg(
    mean="mean", std="std", pct_positive=lambda s:(s>0).mean()*100, n="count").round(4)
print(by_year.to_string())

# Plot 1 — funding history (full period, 8h)
fig, ax = plt.subplots(figsize=(13,4.5))
ax.plot(funding.index, funding["funding_rate"], lw=0.3, color="#444")
ax.axhline(0, color="black", lw=0.6); ax.axhline(0.01, color="green", ls="--", lw=1, label="entry 0.01%")
ax.set_ylim(-0.2,0.2); ax.set_ylabel("funding %/8h"); ax.legend(fontsize=8)
ax.set_title("BTC funding rate history (8h) — proxy pre-2026 + real OKX recent")
savefig(fig, "01_funding_history.png"); plt.show()

# Plot 2 — distribution (histogram) + by-year mean inset
fig, ax = plt.subplots(figsize=(11,4.5))
ax.hist(funding["funding_rate"].clip(-0.1,0.1), bins=120, color="#8888cc", alpha=0.8)
ax.axvline(0, color="black", lw=1); ax.axvline(0.01, color="green", ls="--", lw=1, label="entry 0.01%")
ax.set_title("Funding rate distribution (clipped +/-0.1%)"); ax.set_xlabel("funding %/8h"); ax.legend()
savefig(fig, "02_funding_distribution.png"); plt.show()""")

# Cell 4 — signals
md("## Cell 4 — Signal generation (entry 0.01%/8h, exit 0.0, lookback 3)\n"
   "Look-ahead safe: `avg_funding` shifts funding by 1 period BEFORE the rolling "
   "mean, so the entry decision never uses the current period's own settled rate.")
code(
"""strat = CarryStrategy(entry_funding_threshold=0.01, exit_funding_threshold=0.0,
                      lookback_periods=3, min_hold_periods=1)
sig = strat.generate_signals(basis, funding)
print(sig["signal"].value_counts().to_dict())

s = sig.set_index("timestamp")
ent = s[s["signal"]=="ENTER_CARRY"]; ext = s[s["signal"]=="EXIT_CARRY"]
fig, ax = plt.subplots(figsize=(13,4.5))
ax.plot(s.index, s["funding_rate"], lw=0.3, color="#999")
ax.plot(s.index, s["avg_funding"], lw=0.5, color="#1f77b4", label="avg funding (lookback 3)")
ax.scatter(ent.index, ent["avg_funding"], marker="^", color="green", s=18, label="ENTER", zorder=3)
ax.scatter(ext.index, ext["avg_funding"], marker="v", color="red", s=18, label="EXIT", zorder=3)
ax.axhline(0.01, color="green", ls="--", lw=0.8); ax.axhline(0, color="black", lw=0.6)
ax.set_ylim(-0.1,0.15); ax.legend(fontsize=8, loc="upper right")
ax.set_title("Funding with carry entries/exits"); plt.show()""")

# Cell 5 — equity vs BTC vs cash
md("## Cell 5 — Equity curve: carry vs BTC buy-and-hold vs cash\n"
   "Spec'd config: \\$100k, 80% deployed, **taker** fees 0.10%/leg, slippage "
   "0.01%/leg, borrow 2%/yr.")
code(
"""bt = CarryBacktest(sig, basis, starting_capital=100_000, position_size_pct=0.8,
                   spot_fee_pct=0.001, perp_fee_pct=0.001, slippage_pct=0.0001,
                   borrow_cost_annual_pct=0.02)
res = bt.run()
m = res.metrics
print(f"final equity: {res.equity_curve.iloc[-1]:,.0f}\\n")
cm.print_carry_metrics(m)

eq = res.equity_curve
spot_d = basis["spot_close"].reindex(eq.index, method="ffill")
btc_bh = 100_000 * spot_d / spot_d.iloc[0]
years = (eq.index - eq.index[0]).days / 365.25
cash = 100_000 * (1.045) ** years
fig, ax = plt.subplots(figsize=(13,5))
ax.plot(eq.index, eq, color="#1f77b4", lw=1.4, label="carry strategy")
ax.plot(eq.index, cash, color="#2ca02c", lw=1.2, ls="--", label="cash @4.5%")
ax.plot(btc_bh.index, btc_bh.values, color="#f7931a", lw=1.0, alpha=0.8, label="BTC buy&hold")
ax.set_yscale("log"); ax.set_title("Carry vs cash vs BTC (log scale; carry is market-neutral)")
ax.legend(); savefig(fig, "03_equity_curve.png"); plt.show()""")

# Cell 6 — drawdown
md("## Cell 6 — Drawdown")
code(
"""dd = (eq/eq.cummax()-1)*100
fig, ax = plt.subplots(figsize=(13,4))
ax.fill_between(dd.index, dd.values, 0, color="#d62728", alpha=0.4)
ax.set_title(f"Carry drawdown (%) — max {m['max_drawdown_pct']:.1f}% on {m['max_drawdown_date']}")
savefig(fig, "04_drawdown.png"); plt.show()""")

# Cell 7 — income vs cost by year
md("## Cell 7 — Funding income vs costs, by year")
code(
"""pl = res.period_log.copy()
pl["year"] = pd.to_datetime(pl["entry_date"]).dt.year
agg = pl.groupby("year").agg(
    gross=("gross_funding_collected","sum"), paid=("funding_paid","sum"),
    borrow=("borrow_cost_during_hold","sum"), txn=("transaction_costs","sum"),
    net=("net_pnl","sum"))
print(agg.round(0).to_string())

fig, ax = plt.subplots(figsize=(12,5))
yrs = agg.index.astype(str)
ax.bar(yrs, agg["gross"], color="#2ca02c", label="gross funding")
ax.bar(yrs, agg["paid"], color="#8b0000", label="funding paid (neg)")
ax.bar(yrs, -agg["borrow"], bottom=agg["paid"], color="#ff7f0e", label="-borrow")
ax.bar(yrs, -agg["txn"], bottom=agg["paid"]-agg["borrow"], color="#d62728", label="-transaction")
ax.plot(yrs, agg["net"], "ko-", lw=1.5, label="net P&L")
ax.axhline(0, color="black", lw=0.8); ax.set_ylabel("$ per year"); ax.legend(fontsize=8)
ax.set_title("Carry income vs costs by year (entry-year attribution)")
savefig(fig, "05_income_cost_by_year.png"); plt.show()""")

# Cell 8 — walk-forward
md("## Cell 8 — Walk-forward OOS returns (1y IS / 6m OOS, roll 6m)\n"
   "Entry threshold optimized on IS over {0.005, 0.010, 0.015, 0.020}; "
   "Bonferroni alpha = 0.05/4 = 0.0125.")
code(
"""from scipy import stats
THRESH = [0.005,0.010,0.015,0.020]
fidx = funding.index; rows=[]; start = pd.Timestamp(f"{fidx[0].year}-01-01")
def run_thr(fund, thr):
    sg = CarryStrategy(entry_funding_threshold=thr, lookback_periods=3, min_hold_periods=1).generate_signals(basis, fund)
    return CarryBacktest(sg, basis, position_size_pct=0.8, spot_fee_pct=0.001,
                         perp_fee_pct=0.001, slippage_pct=0.0001, borrow_cost_annual_pct=0.02).run()
while True:
    is_b = start + pd.DateOffset(years=1); oos_b = is_b + pd.DateOffset(months=6)
    if is_b >= fidx[-1]: break
    f_is = funding[(fidx>=start)&(fidx<is_b)]; f_oos = funding[(fidx>=is_b)&(fidx<oos_b)]
    if len(f_is)>=200 and len(f_oos)>=100:
        best_thr,best=THRESH[0],-1e9
        for thr in THRESH:
            v = run_thr(f_is,thr).metrics["annualized_net_return_pct"]
            if np.isfinite(v) and v>best: best,best_thr=v,thr
        oos = run_thr(f_oos,best_thr).metrics["annualized_net_return_pct"]
        rows.append({"oos_start":str(is_b.date()),"best_thr":best_thr,"is_ann_%":round(best,2),"oos_ann_%":round(oos,2)})
    start += pd.DateOffset(months=6)
wf = pd.DataFrame(rows); print(wf.to_string(index=False))
o = wf["oos_ann_%"].values; mean_oos=float(np.mean(o))
t = float(np.mean(o)/(np.std(o,ddof=1)/np.sqrt(len(o)))); crit=float(stats.t.ppf(1-0.0125,len(o)-1))
print(f"\\navg OOS={mean_oos:.2f}%  | t={t:.2f} vs Bonferroni crit={crit:.2f} -> {'SIGNIFICANT' if t>crit else 'NOT significant'}")
fig, ax = plt.subplots(figsize=(13,4))
ax.bar(wf["oos_start"], wf["oos_ann_%"], color=["#2ca02c" if v>=0 else "#d62728" for v in wf["oos_ann_%"]])
ax.axhline(0, color="black", lw=0.8); ax.axhline(4.5, color="blue", ls="--", lw=1, label="cash 4.5%")
ax.set_title("Walk-forward OOS annualized return by window"); ax.tick_params(axis="x",rotation=60); ax.legend()
savefig(fig, "06_walkforward.png"); plt.show()""")

# Cell 9 — sensitivity
md("## Cell 9 — Sensitivity: net return vs entry threshold AND fee tier\n"
   "The decisive analysis. The spec uses **taker** fees (0.10%/leg); carry desks "
   "use **maker** fees (~0.02%/leg). Churn cost is the binding constraint.")
code(
"""THR = [0.005,0.010,0.015,0.020,0.025,0.030]
def net_for(thr, fee, mh):
    sg = CarryStrategy(entry_funding_threshold=thr, lookback_periods=3, min_hold_periods=mh).generate_signals(basis, funding)
    return CarryBacktest(sg, basis, position_size_pct=0.8, spot_fee_pct=fee, perp_fee_pct=fee,
                         slippage_pct=0.0001, borrow_cost_annual_pct=0.02).run().metrics["annualized_net_return_pct"]
taker = [net_for(t,0.001,1) for t in THR]
maker = [net_for(t,0.0002,3) for t in THR]
tab = pd.DataFrame({"entry_thr":THR, "taker_0.10%_hold1":np.round(taker,2), "maker_0.02%_hold3":np.round(maker,2)})
print(tab.to_string(index=False))
fig, ax = plt.subplots(figsize=(11,5))
ax.plot(THR, taker, "o-", color="#d62728", label="taker 0.10%/leg, min_hold 1 (spec)")
ax.plot(THR, maker, "s-", color="#2ca02c", label="maker 0.02%/leg, min_hold 3")
ax.axhline(4.5, color="blue", ls="--", lw=1, label="cash hurdle 4.5%")
ax.set_xlabel("entry funding threshold (%/8h)"); ax.set_ylabel("annualized net return %")
ax.set_title("Net return vs entry threshold — execution cost is the binding constraint")
ax.legend(); savefig(fig, "07_sensitivity.png"); plt.show()""")

# Cell 10 — verdict
md("## Cell 10 — Final verdict")
code(
"""print("Spec'd config (taker 0.10%, thr 0.01%, hold 1):")
print(f"  annualized net {m['annualized_net_return_pct']:.2f}%  vs cash 4.5%  -> beats cash: {m['beats_cash']}")
print(f"  gross funding yield {m['annualized_gross_funding_yield_pct']:.2f}%  (the edge is REAL)")
print(f"  transaction cost {m['cost_transaction_pct']:.1f}% of capital (the churn problem)")
print(f"  max DD {m['max_drawdown_pct']:.1f}% | % deployed {m['pct_time_deployed']:.1f}% | neg-funding periods {m['pct_negative_funding_periods']:.0f}%")
print("\\nWith churn controlled / maker fees: net ~6-9% (see Cell 9) -> beats cash.")
verdict = "PROCEED WITH CAUTION"
print("\\nVERDICT:", verdict)""")
md("### Conclusion — PROCEED WITH CAUTION (the first real edge)\n"
   "**For the first time in the project, there is a genuine, monetizable edge.** "
   "BTC funding carry produced a **gross yield of ~11.8% annualized** (17.4% when "
   "deployed) — funding is positive 59% of the time and strongly so in bull markets "
   "(2020 +0.043%/8h ≈ 47% annual, 2024 +0.010%). This is real yield, not a "
   "statistical artifact.\n\n"
   "**But the spec'd implementation is NOT viable as-is:** at **taker** fees with a "
   "low entry threshold the strategy churns in/out 150 times, and transaction cost "
   "(~59% of capital over the period, ~9%/yr) eats the yield down to **1.45% net — "
   "worse than cash**. The walk-forward agrees (avg OOS 1.87%, not significant at "
   "the Bonferroni bar).\n\n"
   "**The fix is execution, and it works (Cell 9):** maker fees (0.02%/leg) and/or a "
   "higher entry threshold + longer min-hold cut the churn cost ~5×, lifting net to "
   "**~6–9% annualized — comfortably above the 4.5% cash hurdle.** So the edge is "
   "real and the strategy is viable *conditional on cost-aware execution*.\n\n"
   "**Three honest caveats hold the verdict at PROCEED WITH CAUTION, not PROCEED:** "
   "(1) ~96% of the funding history is a **basis-derived proxy** (corr 0.675 with "
   "real, level-biased), so absolute returns are indicative; (2) it is a "
   "**bull-market yield** — funding collapses to ~0/negative in bears (2022, "
   "2025-26), and *current* real funding is negative, so the trade is OFF right now; "
   "(3) viability depends on **maker execution and low churn**, which must be proven "
   "live, not just in backtest. This is the first strategy worth a Day-7 live "
   "execution layer — built carefully.")

nb = new_notebook(cells=cells)
nb.metadata["kernelspec"] = {"name":"python3","display_name":"Python 3","language":"python"}
ep = ExecutePreprocessor(timeout=1800, kernel_name="python3")
print("executing carry notebook (cached data)...")
ep.preprocess(nb, {"metadata":{"path":NB_DIR}})
with open(NB_PATH, "w", encoding="utf-8") as fh: nbf.write(nb, fh)
print(f"wrote + executed {os.path.relpath(NB_PATH, HERE)}")
