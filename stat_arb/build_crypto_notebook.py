"""Builds notebooks/03_crypto_spread_research.ipynb (12 cells) and executes it so
all outputs (tables + plots) are saved into the notebook. Also writes the 7
required PNGs to research/crypto_plots/. Mirrors run_crypto_screen.py as a
narrated, executed notebook (Task 5)."""
import os

import nbformat as nbf
from nbformat.v4 import new_notebook, new_markdown_cell, new_code_cell
from nbconvert.preprocessors import ExecutePreprocessor

HERE = os.path.dirname(os.path.abspath(__file__))
NB_DIR = os.path.join(HERE, "notebooks")
os.makedirs(NB_DIR, exist_ok=True)
NB_PATH = os.path.join(NB_DIR, "03_crypto_spread_research.ipynb")

cells = []
md = lambda s: cells.append(new_markdown_cell(s))
code = lambda s: cells.append(new_code_cell(s))

md("# 03 — Crypto Pair Spread Research (Day 4)\n"
   "**Hypothesis:** crypto fixes what killed the equity book — real spread "
   "amplitude, native short selling, ~10× lower costs, 24/7 markets. **Test it "
   "honestly** with the exact five-check pipeline on HOURLY bars.\n\n"
   "**Data note:** Binance.com returns HTTP 451 from this location, so we use "
   "**Binance.US** (`binanceus`) via ccxt — same Binance spot family, native BNB, "
   "public OHLCV, ~0.10% taker fee. Per-symbol history starts at each coin's real "
   "Binance.US listing date.")

# Cell 1 — setup + plot helpers
code(
"""# Cell 1 — Setup, imports, plot helpers
import os, sys
import numpy as np
import pandas as pd
import matplotlib.pyplot as plt
import seaborn as sns
from scipy import stats
from statsmodels.tsa.stattools import adfuller

ROOT = os.path.abspath(os.path.join(os.getcwd(), ".."))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from data import crypto_loader
from research import cointegration as ci
from research import halflife as hl
from research import crypto_screener as cs

sns.set_theme(style="whitegrid")
PLOTS = os.path.join(ROOT, "research", "crypto_plots")
os.makedirs(PLOTS, exist_ok=True)
def savefig(fig, name):
    p = os.path.join(PLOTS, name); fig.tight_layout(); fig.savefig(p, dpi=120)
    print("saved", os.path.relpath(p, ROOT)); return p

# Crypto bands (hours) and windows
HEDGE_WIN, Z_WIN = cs.HEDGE_WINDOW, cs.ZSCORE_WINDOW   # 720h, 168h
print("setup complete | hedge window", HEDGE_WIN, "h | z window", Z_WIN, "h")""")

# Cell 2 — load BTC/ETH + price plot
md("## Cell 2 — Load BTC/ETH hourly data")
code(
"""A, B = "BTC/USDT", "ETH/USDT"
df = crypto_loader.load_crypto_pair(A, B, "1h", "2020-01-01", "2026-06-01")
a, b = df["close_a"], df["close_b"]
print("\\nfirst:", df.index[0], "| last:", df.index[-1], "| bars:", len(df))

# Plot 1 — BTC vs ETH price series (dual axis)
fig, ax1 = plt.subplots(figsize=(13,5))
ax1.plot(a.index, a.values, color="#f7931a", lw=0.7, label="BTC")
ax1.set_ylabel("BTC (USDT)", color="#f7931a"); ax1.tick_params(axis="y", labelcolor="#f7931a")
ax2 = ax1.twinx(); ax2.plot(b.index, b.values, color="#627eea", lw=0.7, label="ETH")
ax2.set_ylabel("ETH (USDT)", color="#627eea"); ax2.tick_params(axis="y", labelcolor="#627eea")
ax2.grid(False); ax1.set_title("BTC vs ETH — hourly close (2020-2026, Binance.US)")
savefig(fig, "01_btc_eth_prices.png"); plt.show()""")

# Cell 3 — ADF pre-check
md("## Cell 3 — Stationarity pre-check (ADF)\n"
   "Cointegration needs each individual log-price to be **non-stationary** "
   "(ADF p > 0.10). A stationary leg is a warning the premise is off.")
code(
"""for name, s in [("log(BTC)", np.log(a)), ("log(ETH)", np.log(b))]:
    p = adfuller(s.values, autolag="AIC")[1]
    tag = "STATIONARY  <-- WARNING" if p < 0.10 else "non-stationary (as required)"
    print(f"ADF {name}: p={p:.4f}  ->  {tag}")
corr = np.corrcoef(a.pct_change().dropna(), b.pct_change().dropna())[0,1]
print(f"\\nHourly-return correlation BTC/ETH: {corr:.4f}")
print("NOTE: high correlation is NOT cointegration.")""")

# Cell 4 — cointegration
md("## Cell 4 — Cointegration tests (Engle-Granger + Johansen)")
code(
"""eg = ci.engle_granger_test(a, b)
jo = ci.johansen_test(a, b)
print()
if eg["verdict"] == "NOT_COINTEGRATED" and jo["verdict"] == "NOT_COINTEGRATED":
    print("="*60); print("Both tests agree: NOT COINTEGRATED."); print("="*60)
else:
    print(f"EG={eg['verdict']}  Johansen={jo['verdict']}")""")

# Cell 5 — hedge ratio
md("## Cell 5 — Hedge ratio (static + rolling 720h)")
code(
"""static_hr = ci.compute_hedge_ratio(a, b)
roll_hr = ci.compute_hedge_ratio(a, b, window=HEDGE_WIN)
roll_std = float(roll_hr.dropna().std())
print(f"static={static_hr:.4f}  rolling(720h) std={roll_std:.4f}  "
      f"-> {'STABLE' if roll_std<0.15 else 'UNSTABLE (>0.15)'}")

# Plot 3 — rolling hedge ratio
r = roll_hr.dropna()
fig, ax = plt.subplots(figsize=(13,4.5))
ax.plot(r.index, r.values, color="#2ca02c", lw=0.9, label="rolling hedge (720h)")
ax.axhline(static_hr, color="black", ls="--", lw=1, label=f"static={static_hr:.3f}")
ax.set_title(f"BTC/ETH rolling hedge ratio (720h) — std {roll_std:.3f}")
ax.legend(fontsize=8); savefig(fig, "03_rolling_hedge.png"); plt.show()""")

# Cell 6 — spread + ADF + bands plot
md("## Cell 6 — Spread construction + ADF\n"
   "A cointegrated pair's spread (static hedge) is **stationary** (ADF p<0.05).")
code(
"""spread = ci.compute_spread(a, b, static_hr)
sp_p = adfuller(spread.dropna().values, autolag="AIC")[1]
print(f"ADF(spread): p={sp_p:.4f}  ->  "
      f"{'stationary (reverts)' if sp_p<0.05 else 'NON-stationary (does NOT revert)'}")

# Plot 2 — spread with +/-1 and +/-2 std bands
s = spread.dropna(); mu, sd = s.mean(), s.std()
fig, ax = plt.subplots(figsize=(13,5))
ax.plot(s.index, s.values, color="#333", lw=0.6, label="log spread")
ax.axhline(mu, color="black", ls="--", lw=1, label="mean")
for k,al in [(1,0.18),(2,0.10)]:
    ax.axhspan(mu-k*sd, mu+k*sd, color="steelblue", alpha=al, label=f"+/-{k} std")
ax.set_title("BTC/ETH log spread with +/-1, +/-2 std bands"); ax.legend(loc="upper left", fontsize=8)
savefig(fig, "02_spread_bands.png"); plt.show()""")

# Cell 7 — half-life
md("## Cell 7 — Half-life of mean reversion (hours)\n"
   "On hourly bars the OU half-life is in **hours**. Crypto tradeable band: "
   "**12-168h** (1 week). >336h = too slow.")
code(
"""res_hl = hl.compute_halflife(spread)
hl_hours = res_hl["half_life_days"]   # bar-count == hours on 1h data
interp, tradeable = cs.interpret_halflife_hours(hl_hours, res_hl["lambda_coefficient"])
print(f"half-life = {hl_hours:.1f} hours ({hl_hours/24:.1f} days)  R^2={res_hl['r_squared']:.4f}")
print(f"interpretation: {interp}")

roll_hl = hl.compute_rolling_halflife(spread, window=HEDGE_WIN).dropna()
in_band = float(((roll_hl>=12)&(roll_hl<=168)).mean()*100) if len(roll_hl) else 0.0
print(f"rolling(720h) half-life: median={roll_hl.median():.0f}h, {in_band:.1f}% in 12-168h band")

# Plot 4 — rolling half-life with tradeable band
fig, ax = plt.subplots(figsize=(13,4.5))
ax.plot(roll_hl.index, roll_hl.values, color="#9467bd", lw=0.8, label="rolling half-life (h)")
ax.axhspan(12, 168, color="green", alpha=0.12, label="tradeable 12-168h")
ax.set_ylim(0, np.nanpercentile(roll_hl.values, 95) if len(roll_hl) else 300)
ax.set_title("BTC/ETH rolling half-life (hours)"); ax.legend(fontsize=8)
savefig(fig, "04_rolling_halflife.png"); plt.show()""")

# Cell 8 — z-score
md("## Cell 8 — Z-score (168h / 1-week window, look-ahead safe)")
code(
"""z = ci.compute_zscore(spread, window=Z_WIN); zc = z.dropna()
ex2, ex3 = (zc.abs()>2).mean()*100, (zc.abs()>3).mean()*100
print(f"z obs={len(zc)}  std={zc.std():.3f} (vs 1.0)  |z|>2={ex2:.2f}% (vs ~4.6%)  "
      f"|z|>3={ex3:.2f}% (vs ~0.27%)  skew={stats.skew(zc):.3f}")

# Plot 5 — z-score with entry/exit lines
fig, ax = plt.subplots(figsize=(13,4.5))
ax.plot(zc.index, zc.values, color="#444", lw=0.5)
for lvl,c in [(2,"red"),(-2,"red"),(0.5,"green"),(-0.5,"green"),(3.5,"black"),(-3.5,"black")]:
    ax.axhline(lvl, color=c, ls="--", lw=0.7)
ax.set_ylim(-6,6); ax.set_title("BTC/ETH z-score (168h) — entry +/-2, exit +/-0.5, stop +/-3.5")
savefig(fig, "05_zscore.png"); plt.show()

# Plot 6 — z-score distribution vs normal
fig, ax = plt.subplots(figsize=(11,4.5))
ax.hist(zc.values, bins=80, density=True, color="#8888cc", alpha=0.7, label="z (empirical)")
xs = np.linspace(-6,6,400); ax.plot(xs, stats.norm.pdf(xs), color="black", lw=1.5, label="N(0,1)")
ax.set_title(f"BTC/ETH z-score distribution vs normal (std={zc.std():.2f})"); ax.legend()
savefig(fig, "06_zscore_dist.png"); plt.show()""")

# Cell 9 — scorecard
md("## Cell 9 — Stability scorecard (BTC/ETH)")
code(
"""checks = []
def chk(q, ans, ev): checks.append(ans=="YES"); print(f"{ans:9s} | {q}\\n            -> {ev}")
chk("1. Cointegrated (EG & Johansen)?", "YES" if (eg['verdict']=="COINTEGRATED" and jo['verdict']=="COINTEGRATED") else "NO",
    f"EG p={eg['p_value']:.3f} ({eg['verdict']}); Johansen {jo['verdict']}")
chk("2. Hedge ratio stable (roll std<0.15)?", "YES" if roll_std<0.15 else "NO", f"std={roll_std:.3f}")
chk("3. Half-life tradeable (12-168h)?", "YES" if tradeable else "NO", f"{hl_hours:.0f}h ({interp})")
chk("4. Z-score std ~1.0?", "YES" if abs(zc.std()-1)<=0.25 else "NO", f"std={zc.std():.2f}")
chk("5. |z|>2 exceedance ~4-8%?", "YES" if 3<=ex2<=9 else "NO", f"{ex2:.1f}%")
print(f"\\nBTC/ETH score: {sum(checks)}/5")""")

# Cell 10 — full screener + heatmap
md("## Cell 10 — Screener results — all 8 pairs\n"
   "Full five-check pipeline on every candidate, **Bonferroni-corrected** "
   "EG threshold (0.05 / N).")
code(
"""PAIRS = [("BTC/USDT","ETH/USDT"),("ETH/USDT","SOL/USDT"),("ETH/USDT","AVAX/USDT"),
         ("BTC/USDT","LTC/USDT"),("BTC/USDT","BCH/USDT"),("ETH/USDT","LINK/USDT"),
         ("SOL/USDT","AVAX/USDT"),("BNB/USDT","ETH/USDT")]
results = cs.screen_crypto_pairs(PAIRS, "1h", "2020-01-01", "2026-06-01")
alpha = results.attrs["bonferroni_alpha"]
print(f"\\nBonferroni alpha = 0.05/{len(PAIRS)} = {alpha:.5f}")
results[["pair","eg_pvalue","cointegrated","hedge_ratio_rolling_std",
         "hedge_ratio_stable","half_life_hours","half_life_tradeable_crypto",
         "zscore_std","zscore_exceedance_pct","checks_passed","verdict"]]""")
code(
"""# Plot 7 — screener heatmap (pairs x 5 checks)
chk_cols = ["cointegrated","hedge_ratio_stable","half_life_tradeable_crypto"]
M = results.copy()
M["zstd_ok"] = (M["zscore_std"]-1).abs() <= 0.25
M["zexc_ok"] = (M["zscore_exceedance_pct"]>=3) & (M["zscore_exceedance_pct"]<=9)
grid = M[chk_cols+["zstd_ok","zexc_ok"]].astype(int).values
fig, ax = plt.subplots(figsize=(9, 0.6*len(M)+1.5))
ax.imshow(grid, cmap="RdYlGn", vmin=0, vmax=1, aspect="auto")
ax.set_xticks(range(5)); ax.set_xticklabels(["coint\\n(Bonf)","hedge\\nstable","half-life\\n12-168h","z std\\n~1","|z|>2\\n4-8%"], fontsize=8)
ax.set_yticks(range(len(M))); ax.set_yticklabels(M["pair"], fontsize=9)
for i in range(len(M)):
    for j in range(5):
        ax.text(j, i, "Y" if grid[i,j] else "N", ha="center", va="center",
                color="black", fontsize=9)
ax.set_title("Crypto screener — five checks per pair (green=pass)")
savefig(fig, "07_screener_heatmap.png"); plt.show()""")

# Cell 11 — selected pair
md("## Cell 11 — Selected pair (Task 4 logic)\n"
   "Highest `checks_passed` that clears Bonferroni; tiebreak half-life closest "
   "to 72h. If none clear Bonferroni → lowest raw EG p-value (flagged).")
code(
"""passers = results[results["cointegrated"]]
if len(passers):
    top = passers["checks_passed"].max(); tied = passers[passers["checks_passed"]==top].copy()
    tied["d"]=(tied["half_life_hours"]-72).abs(); best=tied.sort_values("d").iloc[0]; fb=False
else:
    print("NO PAIR PASSES BONFERRONI THRESHOLD"); best=results.sort_values("eg_pvalue").iloc[0]; fb=True
print(f"Selected: {best['pair']}  (fallback={fb})\\n")
print(best[["pair","eg_pvalue","cointegrated","hedge_ratio_static",
            "hedge_ratio_rolling_std","hedge_ratio_stable","half_life_hours",
            "half_life_tradeable_crypto","zscore_std","zscore_exceedance_pct",
            "checks_passed","verdict"]].to_string())

# Winner (ETH/SOL) differs from BTC/ETH — repeat the cointegration story on it.
sa, sb = "ETH/USDT", "SOL/USDT"
d2 = crypto_loader.load_crypto_pair(sa, sb, "1h", "2020-01-01", "2026-06-01")
a2, b2 = d2["close_a"], d2["close_b"]
eg2 = ci.engle_granger_test(a2, b2); jo2 = ci.johansen_test(a2, b2)
hr2 = ci.compute_hedge_ratio(a2, b2); sp2 = ci.compute_spread(a2, b2, hr2)
print(f"\\nETH/SOL spread ADF p={adfuller(sp2.dropna().values, autolag='AIC')[1]:.4f}")
hl2 = hl.compute_halflife(sp2)
print(f"ETH/SOL half-life={hl2['half_life_days']:.0f}h ({hl2['half_life_days']/24:.0f} days), R^2={hl2['r_squared']:.4f}")
print("NOTE: EG/Johansen/spread-ADF all flag cointegration, yet the half-life is "
      "~66 DAYS with R^2~0 and the hedge ratio is unstable -> NOT tradeable.")""")

# Cell 12 — verdict
md("## Cell 12 — Research verdict")
code(
"""n_pass = int(results["checks_passed"].max())
any_bonf = bool(results["cointegrated"].any())
print(f"Best pair checks_passed: {n_pass}/5   any pair clears Bonferroni: {any_bonf}")
verdict = "DO NOT PROCEED" if (n_pass < 3 or not any_bonf) else (
          "PROCEED" if n_pass>=4 else "PROCEED WITH CAUTION")
print("VERDICT:", verdict)""")
md("### Conclusion — DO NOT PROCEED\n"
   "Crypto **does** deliver real spread amplitude, native shorting and lower "
   "costs — but it **fails the prerequisite the equity book at least sometimes "
   "had: cointegration / mean reversion.** Across all 8 hourly pairs (2020-2026):\n\n"
   "- **No pair clears the Bonferroni threshold** (α = 0.05/8 = 0.00625); best raw "
   "EG p = 0.0135 (ETH/SOL).\n"
   "- **Every pair scores 0/5.** Hedge ratios are wildly unstable (rolling 720h "
   "std 0.32-0.47, all ≫0.15), half-lives are enormous (66 days to 2+ years → too "
   "slow), and z-scores are heavily over-dispersed (std ~1.45, |z|>2 at 15-16% vs "
   "~4.6%).\n"
   "- **The one pair the tests flag as cointegrated — ETH/SOL** (EG 0.0135, "
   "Johansen reject, spread-ADF 0.0029) — has a **66-day half-life with R²≈0** and "
   "an unstable hedge: statistically cointegrated, economically untradeable.\n\n"
   "**Why:** crypto L1s have idiosyncratic multi-year narratives (SOL, AVAX, BNB "
   "re-rate independently of ETH). The spread's large amplitude is **trending**, "
   "not **reverting** — exactly the wrong kind of amplitude for stat-arb. This is "
   "structurally **worse** than equity clone-pairs: those reverted but had no "
   "amplitude after costs; crypto has amplitude but no reversion (the spread runs "
   "away from you). **Do not build a Day-5 strategy on this foundation.**")

nb = new_notebook(cells=cells)
nb.metadata["kernelspec"] = {"name": "python3", "display_name": "Python 3", "language": "python"}
ep = ExecutePreprocessor(timeout=1200, kernel_name="python3")
print("executing crypto notebook (cached data)...")
ep.preprocess(nb, {"metadata": {"path": NB_DIR}})
with open(NB_PATH, "w", encoding="utf-8") as f:
    nbf.write(nb, f)
print(f"wrote + executed {os.path.relpath(NB_PATH, HERE)}")
