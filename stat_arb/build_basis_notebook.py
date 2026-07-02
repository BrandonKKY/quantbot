"""Builds notebooks/04_basis_research.ipynb (11 cells) and executes it so all
outputs (tables + plots) are saved into the notebook. Also writes the 7 required
PNGs to research/basis_plots/. Mirrors run_basis.py as a narrated notebook."""
import os

import nbformat as nbf
from nbformat.v4 import new_notebook, new_markdown_cell, new_code_cell
from nbconvert.preprocessors import ExecutePreprocessor

HERE = os.path.dirname(os.path.abspath(__file__))
NB_DIR = os.path.join(HERE, "notebooks")
os.makedirs(NB_DIR, exist_ok=True)
NB_PATH = os.path.join(NB_DIR, "04_basis_research.ipynb")

cells = []
md = lambda s: cells.append(new_markdown_cell(s))
code = lambda s: cells.append(new_code_cell(s))

md("# 04 — Spot/Perp Basis Research (Day 5)\n"
   "**Hypothesis:** the spot/perp **basis** is structurally different from "
   "Days 2-4. It mean-reverts by *mechanical design* — the 8-hour funding payment "
   "forces the perp toward spot — so reversion is enforced by the settlement "
   "mechanism, not a fragile statistical relationship.\n\n"
   "**Data note:** Binance.US is spot-only and Bybit is geo-blocked here, so the "
   "perp comes from **OKX**. Crucially we use **same-venue OKX spot vs OKX perp** "
   "(the basis the funding mechanism actually arbitrages); binanceus spot is kept "
   "only as a flagged cross-exchange comparison.")

# Cell 1 — setup
code(
"""# Cell 1 — Setup, imports, plot helper
import os, sys
import numpy as np, pandas as pd
import matplotlib.pyplot as plt, seaborn as sns
from scipy import stats

ROOT = os.path.abspath(os.path.join(os.getcwd(), ".."))
if ROOT not in sys.path: sys.path.insert(0, ROOT)
from data import basis_loader as bl
from research import basis_analysis as ba
from research import cointegration as ci

sns.set_theme(style="whitegrid")
PLOTS = os.path.join(ROOT, "research", "basis_plots"); os.makedirs(PLOTS, exist_ok=True)
def savefig(fig, name):
    p = os.path.join(PLOTS, name); fig.tight_layout(); fig.savefig(p, dpi=120)
    print("saved", os.path.relpath(p, ROOT)); return p
START, END = "2020-01-01", "2026-06-01"
print("setup complete")""")

# Cell 2 — load BTC
md("## Cell 2 — Load BTC basis data")
code(
"""btc = bl.load_basis_data("BTC", "1h", START, END)
btc_fund = bl.load_funding_rates("BTC", START, END)
print("\\nfirst:", btc.index[0], "| last:", btc.index[-1], "| bars:", len(btc))
btc[["spot_close","perp_close","basis","basis_pct","log_basis"]].describe().round(4)""")
code(
"""# Plot 1 — spot vs perp (they overlap almost perfectly — that IS the story)
fig, ax = plt.subplots(figsize=(13,5))
ax.plot(btc.index, btc["spot_close"], color="#f7931a", lw=0.7, label="BTC spot (OKX)")
ax.plot(btc.index, btc["perp_close"], color="#3333aa", lw=0.5, ls="--", label="BTC perp (OKX)")
ax.set_yscale("log"); ax.set_title("BTC spot vs perp — visually identical (basis is tiny)")
ax.legend(); savefig(fig, "01_btc_spot_perp.png"); plt.show()""")

# Cell 3 — stationarity
md("## Cell 3 — Basis stationarity (ADF)\n"
   "Unlike raw prices, a genuine funding-anchored basis should be **stationary**.")
code(
"""st = ba.analyze_basis_stationarity(btc["basis_pct"])
print(f"ADF stat={st['adf_statistic']:.3f}  p={st['p_value']:.3g}  "
      f"stationary={st['is_stationary']}")
print(st["interpretation"])""")

# Cell 4 — distribution / amplitude
md("## Cell 4 — Basis amplitude vs cost\n"
   "Taker ~0.10%/leg → ~0.40% round trip → **minimum profitable move ≈ 0.50%**. "
   "How often does |basis| clear that?")
code(
"""di = ba.analyze_basis_distribution(btc["basis_pct"])
print(f"mean={di['mean']:+.4f}%  std={di['std']:.4f}%  skew={di['skew']:.2f}  kurt={di['kurtosis']:.0f}")
for t in ["0.1","0.3","0.5","1.0"]:
    print(f"  |basis| > {t}% : {di['pct_time_abs_gt_'+t]:.2f}% of hours")
print(f"=> exceeds 0.50% cost threshold {di['pct_time_exceeds_cost']:.2f}% of the time")
print("  ", di["amplitude_interpretation"])

# Plot 2 — basis % over time with +/-0.5% threshold lines
fig, ax = plt.subplots(figsize=(13,5))
ax.plot(btc.index, btc["basis_pct"], color="#444", lw=0.4)
for lvl in (0.5,-0.5): ax.axhline(lvl, color="red", ls="--", lw=1)
ax.axhline(0, color="black", lw=0.6)
ax.set_ylim(-1.5,1.5); ax.set_ylabel("basis %")
ax.set_title("BTC basis % over time (+/-0.5% = cost threshold) — almost always inside")
savefig(fig, "02_btc_basis_pct.png"); plt.show()""")

# Cell 5 — half-life
md("## Cell 5 — Half-life of basis reversion (hours)")
code(
"""hlr = ba.compute_basis_halflife(btc["basis_pct"])
print(f"half-life = {hlr['half_life_hours']:.2f} hours  R^2={hlr['r_squared']:.4f}")
print(" ", hlr["hours_interpretation"])
roll = ba.compute_rolling_basis_halflife(btc["basis_pct"], window=720).dropna()
print(f"rolling(720h) median = {roll.median():.1f}h")

# Plot 3 — rolling half-life with tradeable band
fig, ax = plt.subplots(figsize=(13,4.5))
ax.plot(roll.index, roll.values, color="#9467bd", lw=0.7, label="rolling half-life (h)")
ax.axhspan(12,168, color="green", alpha=0.12, label="tradeable 12-168h")
ax.set_ylim(0, np.nanpercentile(roll.values, 95))
ax.set_title("BTC basis rolling half-life (hours) — mostly BELOW 12h (very fast)")
ax.legend(fontsize=8); savefig(fig, "03_btc_rolling_halflife.png"); plt.show()""")

# Cell 6 — funding
md("## Cell 6 — Funding-rate analysis\n"
   "Funding theory: positive funding → longs pay shorts → perp pushed down → basis "
   "should FALL. Expect a **negative** funding→future-basis-change correlation. "
   "(OKX public funding history is capped at ~3 months — recent window only.)")
code(
"""fn = ba.analyze_funding_rate_correlation(btc["basis_pct"], btc_fund)
if fn.get("available"):
    print("overlap:", fn["funding_window"], f"({fn['overlap_hours']}h)")
    for lag, c in fn["correlations_by_lag"].items():
        print(f"  funding vs basis change +{lag}h: corr={c:+.3f}")
    print(" ", fn["interpretation"])

    # Plot 5 — funding vs subsequent basis change (best lag)
    f = btc_fund["funding_rate"].reindex(btc.index, method="ffill")
    lag = fn["best_lag_hours"]; chg = btc["basis_pct"].shift(-lag) - btc["basis_pct"]
    d = pd.concat([f.rename("funding"), chg.rename("chg")], axis=1).dropna()
    fig, ax = plt.subplots(figsize=(7,6))
    ax.scatter(d["funding"]*100, d["chg"], s=4, alpha=0.3, color="#1f77b4")
    ax.axhline(0, color="grey", lw=0.6); ax.axvline(0, color="grey", lw=0.6)
    ax.set_xlabel("funding rate (%/8h)"); ax.set_ylabel(f"basis change next {lag}h (%)")
    ax.set_title(f"BTC funding vs subsequent basis change (corr {fn['best_correlation']:+.2f})")
    savefig(fig, "05_btc_funding_scatter.png"); plt.show()
else:
    print("Funding unavailable:", fn["interpretation"])""")

# Cell 7 — z-score
md("## Cell 7 — Basis z-score (168h window, look-ahead safe)")
code(
"""z = ci.compute_zscore(btc["basis_pct"], window=168); zc = z.dropna()
ex2 = (zc.abs()>2).mean()*100
print(f"z std={zc.std():.3f}  |z|>2={ex2:.2f}%  (look-ahead safe via compute_zscore .shift(1))")
fig, ax = plt.subplots(figsize=(13,4.5))
ax.plot(zc.index, zc.values, color="#444", lw=0.4)
for lvl,c in [(2,"red"),(-2,"red"),(0.5,"green"),(-0.5,"green"),(3.5,"black"),(-3.5,"black")]:
    ax.axhline(lvl, color=c, ls="--", lw=0.7)
ax.set_ylim(-6,6); ax.set_title("BTC basis z-score (168h) — entry +/-2, exit +/-0.5, stop +/-3.5")
savefig(fig, "04_btc_zscore.png"); plt.show()""")

# Cell 8 — ETH
md("## Cell 8 — ETH basis (repeat key checks)")
code(
"""eth = bl.load_basis_data("ETH", "1h", START, END)
eth_st = ba.analyze_basis_stationarity(eth["basis_pct"])
eth_di = ba.analyze_basis_distribution(eth["basis_pct"])
eth_hl = ba.compute_basis_halflife(eth["basis_pct"])
print(f"ETH ADF p={eth_st['p_value']:.3g} ({'stationary' if eth_st['is_stationary'] else 'NON-stat'})")
print(f"ETH |basis|>0.5%: {eth_di['pct_time_exceeds_cost']:.2f}%  std={eth_di['std']:.4f}%")
print(f"ETH half-life: {eth_hl['half_life_hours']:.2f}h -> {eth_hl['hours_interpretation']}")

# Plot 6 — ETH basis % over time
fig, ax = plt.subplots(figsize=(13,4.5))
ax.plot(eth.index, eth["basis_pct"], color="#627eea", lw=0.4)
for lvl in (0.5,-0.5): ax.axhline(lvl, color="red", ls="--", lw=1)
ax.axhline(0, color="black", lw=0.6); ax.set_ylim(-1.5,1.5); ax.set_ylabel("basis %")
ax.set_title("ETH basis % over time (+/-0.5% threshold)")
savefig(fig, "06_eth_basis_pct.png"); plt.show()""")

# Cell 9 — comparison
md("## Cell 9 — BTC vs ETH basis comparison")
code(
"""btc_s = ba.summarize_basis("BTC", btc, btc_fund)
eth_s = ba.summarize_basis("ETH", eth, None)
comp = pd.DataFrame([
  {"asset":"BTC","adf_p":btc_s['stationarity']['p_value'],"half_life_h":btc_s['halflife']['half_life_hours'],
   "basis_std_%":btc_s['distribution']['std'],"%time>0.5%":btc_s['distribution']['pct_time_exceeds_cost'],
   "verdict":btc_s['verdict']},
  {"asset":"ETH","adf_p":eth_s['stationarity']['p_value'],"half_life_h":eth_s['halflife']['half_life_hours'],
   "basis_std_%":eth_s['distribution']['std'],"%time>0.5%":eth_s['distribution']['pct_time_exceeds_cost'],
   "verdict":eth_s['verdict']},
])
print(comp.to_string(index=False))

# Plot 7 — BTC vs ETH basis distributions side by side
fig, axes = plt.subplots(1,2, figsize=(13,4.5), sharey=True)
for ax, dfx, name, col in [(axes[0],btc,"BTC","#f7931a"),(axes[1],eth,"ETH","#627eea")]:
    ax.hist(dfx["basis_pct"].clip(-1,1), bins=120, color=col, alpha=0.8)
    for lvl in (0.5,-0.5): ax.axvline(lvl, color="red", ls="--", lw=1)
    ax.set_title(f"{name} basis % distribution"); ax.set_xlabel("basis %")
axes[0].set_ylabel("hours"); fig.suptitle("BTC vs ETH basis — both hug 0, rarely clear +/-0.5%")
savefig(fig, "07_btc_eth_compare.png"); plt.show()""")

# Cell 10 — selection
md("## Cell 10 — Asset selection")
code(
"""order = {"TRADEABLE":0,"MARGINAL":1,"NOT TRADEABLE":2}
cands = [("BTC",btc_s),("ETH",eth_s)]
cands.sort(key=lambda kv: (order[kv[1]['verdict']], 0 if kv[0]=="BTC" else 1))
sel, sels = cands[0]
print(f"Selected: {sel}  (verdict {sels['verdict']})")
print("Rationale: both verdicts equal -> prefer BTC (higher liquidity, lower "
      "relative spread cost). But note the verdict is NOT TRADEABLE for both.")""")

# Cell 11 — verdict
md("## Cell 11 — Research verdict")
code(
"""print("BTC verdict:", btc_s['verdict'], "| ETH verdict:", eth_s['verdict'])
final = "DO NOT PROCEED" if btc_s['verdict']=="NOT TRADEABLE" else (
        "PROCEED" if btc_s['verdict']=="TRADEABLE" else "PROCEED WITH CAUTION")
print("RESEARCH VERDICT:", final)""")
md("### Conclusion — DO NOT PROCEED (but the hypothesis was half-right)\n"
   "**For the first time in this project, mean reversion is CONFIRMED.** The "
   "spot/perp basis is **strongly stationary** (BTC ADF p≈3e-15, ETH p≈5e-19) with "
   "a **2-3 hour half-life** and an OU R² of 0.11-0.15 — orders of magnitude "
   "cleaner than the crypto-L1 spreads (R²≈0.0003). The funding mechanism really "
   "does anchor the perp to spot, exactly as hypothesized — this is *not* a "
   "fragile statistical relationship.\n\n"
   "**But it fails on amplitude, decisively.** Because arbitrageurs keep the perp "
   "glued to spot, |basis| exceeds the ~0.50% cost threshold only **0.46% of hours "
   "for BTC (0.27% for ETH)** — std ≈ 0.06-0.07%. The basis is profitable to trade "
   "only during rare liquidation-driven dislocations (kurtosis 200-590), i.e. a few "
   "dozen hours per year dominated by a handful of tail events. A continuous "
   "basis-threshold strategy would be swamped by the 0.40% round-trip cost > 99% of "
   "the time.\n\n"
   "**This is the equity-clone failure mode (clean reversion, no amplitude) — the "
   "mirror image of Day 4 (amplitude, no reversion).** Across five sessions the two "
   "ingredients a stat-arb trade needs — *mean reversion* AND *amplitude beyond "
   "costs* — have never co-occurred in a liquid, accessible market. **Do not build "
   "a naive Day-6 basis strategy.** The only conceivable angle is a narrow "
   "tail-dislocation harvester (enter only when |basis| > ~0.7-1.0%), which is a "
   "different, event-driven, fragile product flagged for the CEO decision.")

nb = new_notebook(cells=cells)
nb.metadata["kernelspec"] = {"name":"python3","display_name":"Python 3","language":"python"}
ep = ExecutePreprocessor(timeout=1200, kernel_name="python3")
print("executing basis notebook (cached data)...")
ep.preprocess(nb, {"metadata":{"path":NB_DIR}})
with open(NB_PATH, "w", encoding="utf-8") as f: nbf.write(nb, f)
print(f"wrote + executed {os.path.relpath(NB_PATH, HERE)}")
