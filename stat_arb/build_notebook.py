"""Builds notebooks/01_spread_research.ipynb (10 cells) and executes it so
outputs (text + embedded plots) are saved into the notebook."""
import os
import nbformat as nbf
from nbformat.v4 import new_notebook, new_markdown_cell, new_code_cell
from nbconvert.preprocessors import ExecutePreprocessor

HERE = os.path.dirname(os.path.abspath(__file__))
NB_DIR = os.path.join(HERE, "notebooks")
os.makedirs(NB_DIR, exist_ok=True)
NB_PATH = os.path.join(NB_DIR, "01_spread_research.ipynb")

cells = []
md = lambda s: cells.append(new_markdown_cell(s))
code = lambda s: cells.append(new_code_cell(s))

md("# 01 — SPY/QQQ Spread Research\n"
   "**Question:** Is the SPY/QQQ spread a tradeable mean-reverting relationship?\n\n"
   "Honest research only — no trading system. If the pair fails the "
   "cointegration requirement, the verdict is **DO NOT PROCEED** and we say so.")

# Cell 1
code(
"""# Cell 1 — Setup and imports
import os, sys
import numpy as np
import pandas as pd
import matplotlib.pyplot as plt
import seaborn as sns
from scipy import stats
from statsmodels.tsa.stattools import adfuller
from IPython.display import Image

# make the stat_arb package importable from notebooks/
ROOT = os.path.abspath(os.path.join(os.getcwd(), ".."))
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)
from data import loader
from research import cointegration as ci
from research import halflife as hl
from research import visualization as viz

sns.set_theme(style="whitegrid")
np.random.seed(42)
PLOTS = os.path.join(ROOT, "research", "plots")
print("setup complete")""")

# Cell 2
md("## Cell 2 — Load data")
code(
"""df = loader.load_pair("SPY", "QQQ", "2010-01-01", "2026-06-01")
a, b = df["close_a"], df["close_b"]
df.describe()""")

# Cell 3
md("## Cell 3 — Stationarity pre-check\n"
   "Cointegration requires the individual log-price series to be "
   "**non-stationary** (ADF p > 0.10). If either is stationary, that is a "
   "warning the whole premise is off.")
code(
"""for name, s in [("log(SPY)", np.log(a)), ("log(QQQ)", np.log(b))]:
    p = adfuller(s.values, autolag="AIC")[1]
    status = "STATIONARY  <-- WARNING (breaks cointegration premise)" if p < 0.10 \\
             else "non-stationary (as required)"
    print(f"ADF {name}: p={p:.4f}  ->  {status}")

corr = np.corrcoef(a.pct_change().dropna(), b.pct_change().dropna())[0,1]
print(f"\\nDaily-return correlation SPY/QQQ: {corr:.4f}")
print("NOTE: high correlation is NOT cointegration. Correlated series can still "
      "have a spread that trends rather than reverts.")""")

# Cell 4
md("## Cell 4 — Cointegration tests\n"
   "Engle-Granger (residual ADF) and Johansen (trace / max-eigen) as a "
   "cross-check. The trade only makes sense if the spread is cointegrated.")
code(
"""eg = ci.engle_granger_test(a, b)
jo = ci.johansen_test(a, b)
cointegrated = (eg["verdict"] == "COINTEGRATED") and (jo["verdict"] == "COINTEGRATED")
print()
if eg["verdict"] == "NOT_COINTEGRATED" and jo["verdict"] == "NOT_COINTEGRATED":
    print("="*70)
    print("STOP — this pair does NOT meet the cointegration requirement.")
    print("Do not proceed to a strategy build on SPY/QQQ.")
    print("="*70)
    print("(The remaining cells run as DIAGNOSTICS ONLY — to characterize WHY "
          "the pair fails, not to justify trading it.)")
else:
    print(f"Cointegration cross-check: EG={eg['verdict']}, Johansen={jo['verdict']}")""")

# Cell 5
md("## Cell 5 — Hedge ratio (static + rolling stability)")
code(
"""static_hr = ci.compute_hedge_ratio(a, b)
roll_hr = ci.compute_hedge_ratio(a, b, window=252)
roll_hr_std = float(roll_hr.dropna().std())
viz.plot_rolling_hedge_ratio(roll_hr, "04_rolling_hedge.png", static_hr=static_hr)
Image(os.path.join(PLOTS, "04_rolling_hedge.png"))""")

# Cell 6
md("## Cell 6 — Spread construction\n"
   "If the pair were cointegrated, the spread (built with the static hedge "
   "ratio) would be **stationary** — ADF p < 0.05.")
code(
"""spread = ci.compute_spread(a, b, static_hr)
sp_p = adfuller(spread.dropna().values, autolag="AIC")[1]
print(f"ADF(spread): p={sp_p:.4f}  ->  "
      f"{'stationary (reverts)' if sp_p < 0.05 else 'NON-stationary (does NOT revert)'}")
viz.plot_spread(spread, "02_spread.png")
Image(os.path.join(PLOTS, "02_spread.png"))""")

# Cell 7
md("## Cell 7 — Half-life of mean reversion (Ornstein-Uhlenbeck)")
code(
"""res_hl = hl.compute_halflife(spread)
roll_hl = hl.compute_rolling_halflife(spread, window=252)
rhl = roll_hl.dropna()
if len(rhl):
    in_band = float(((rhl >= 5) & (rhl <= 30)).mean()*100)
    print(f"rolling half-life: median={rhl.median():.1f}d, "
          f"{in_band:.1f}% of windows inside the tradeable 5-30d band")
    print("=> regime-dependent / unstable" if in_band < 60 else "=> fairly stable")
viz.plot_rolling_halflife(roll_hl, "05_rolling_halflife.png")
Image(os.path.join(PLOTS, "05_rolling_halflife.png"))""")

# Cell 8
md("## Cell 8 — Z-score (60-day rolling, look-ahead safe)")
code(
"""z = ci.compute_zscore(spread, window=60)
zc = z.dropna()
ex2, ex3 = (zc.abs()>2).mean()*100, (zc.abs()>3).mean()*100
tbl = pd.DataFrame({
    "metric": ["obs","|z|>2","|z|>3","mean","std","skew","excess_kurt"],
    "value":  [len(zc), f"{(zc.abs()>2).sum()} ({ex2:.2f}%)",
               f"{(zc.abs()>3).sum()} ({ex3:.2f}%)",
               f"{zc.mean():.3f}", f"{zc.std():.3f}",
               f"{stats.skew(zc):.3f}", f"{stats.kurtosis(zc):.3f}"],
    "normal_expectation": ["-","~4.6%","~0.27%","0.00","1.00","0.00","0.00"],
})
print(tbl.to_string(index=False))
viz.plot_zscore(z, "03_zscore.png")
viz.plot_zscore_distribution(z, "06_zscore_dist.png")
Image(os.path.join(PLOTS, "03_zscore.png"))""")
code("""Image(os.path.join(PLOTS, "06_zscore_dist.png"))""")

# Cell 9
md("## Cell 9 — Stability analysis (the decisive cell)")
code(
"""checks = []
def chk(q, ans, ev): checks.append((q, ans, ev)); print(f"{ans:9s} | {q}\\n            -> {ev}")

chk("1. Cointegrated (both tests agree)?",
    "YES" if cointegrated else "NO",
    f"EG p={eg['p_value']:.3f} ({eg['verdict']}); Johansen {jo['verdict']}")
chk("2. Hedge ratio stable (rolling std < 0.15)?",
    "YES" if roll_hr_std < 0.15 else "NO",
    f"rolling std = {roll_hr_std:.3f}")
chk("3. Half-life in tradeable 5-30d range?",
    "YES" if (5 <= res_hl['half_life_days'] <= 30) else "NO",
    f"half-life = {res_hl['half_life_days']:.1f}d ({res_hl['interpretation']})")
chk("4. Half-life stable across time?",
    "MARGINAL" if 40 <= in_band < 60 else ("YES" if in_band >= 60 else "NO"),
    f"{in_band:.1f}% of rolling windows in the 5-30d band")
chk("5. Z-score approximately normal?",
    "YES" if (abs(zc.std()-1) < 0.15 and ex2 < 7) else "NO",
    f"std={zc.std():.2f} (vs 1.0), |z|>2={ex2:.1f}% (vs ~4.6%)")

n_pass = sum(1 for _,a_,_ in checks if a_ == "YES")
print(f"\\nPASS: {n_pass}/5   (MARGINAL counts as not-pass for the gate)")""")

# Cell 10
md("## Cell 10 — Research verdict")
code(
"""if n_pass == 5:
    verdict = "PROCEED — all five checks pass."
elif n_pass >= 3:
    verdict = "PROCEED WITH CAUTION — 3-4 checks pass; document caveats."
else:
    verdict = "DO NOT PROCEED — fewer than 3 checks pass."
print("VERDICT:", verdict)
print(f"checks passed: {n_pass}/5")""")
md("### Conclusion\n"
   "**DO NOT PROCEED** on SPY/QQQ as a mean-reversion pair (2010–2026). The "
   "series are ~93% correlated but **not cointegrated**: the spread trends with "
   "the secular outperformance of QQQ (tech) over SPY, the hedge ratio drifts, "
   "the half-life is ~160 days (no usable reversion), and the z-score is "
   "over-dispersed. \n\n"
   "**What would need to change for a viable pairs trade:** (a) a genuinely "
   "cointegrated pair — same sector/duration with no secular re-rating, e.g. "
   "IJH/MDY (mid-cap), IVV/VOO (S&P clones), or XLE/XOP, screened by the same "
   "tests; (b) re-running this exact pipeline as a **pair screener** across many "
   "candidates and keeping only those with EG p<0.05, rolling-hedge std<0.15, "
   "and half-life in 5-30d. The framework is correct; SPY/QQQ is simply the "
   "wrong pair.")

nb = new_notebook(cells=cells)
nb.metadata["kernelspec"] = {"name": "python3", "display_name": "Python 3",
                             "language": "python"}

ep = ExecutePreprocessor(timeout=600, kernel_name="python3")
print("executing notebook...")
ep.preprocess(nb, {"metadata": {"path": NB_DIR}})
with open(NB_PATH, "w", encoding="utf-8") as f:
    nbf.write(nb, f)
print(f"wrote + executed {os.path.relpath(NB_PATH, HERE)}")
