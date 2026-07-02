"""Driver: run the full SPY/QQQ spread research pipeline and print every number
the report needs. (Mirrors the notebook; kept for headless verification.)"""
import os, sys
import numpy as np
import pandas as pd
from scipy import stats
from statsmodels.tsa.stattools import adfuller

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from data import loader
from research import cointegration as ci
from research import halflife as hl
from research import visualization as viz

print("="*72)
df = loader.load_pair("SPY", "QQQ", "2010-01-01", "2026-06-01")
a, b = df["close_a"], df["close_b"]

print("\n--- Cell 3: ADF on individual log series (expect NON-stationary) ---")
for name, s in [("log(SPY)", np.log(a)), ("log(QQQ)", np.log(b))]:
    p = adfuller(s.values, autolag="AIC")[1]
    tag = "stationary (WARNING!)" if p < 0.10 else "non-stationary (good)"
    print(f"  ADF {name}: p={p:.4f}  -> {tag}")
corr = np.corrcoef(a.pct_change().dropna(), b.pct_change().dropna())[0, 1]
print(f"  daily-return correlation SPY/QQQ: {corr:.4f}")

print("\n--- Cell 4: cointegration ---")
eg = ci.engle_granger_test(a, b)
jo = ci.johansen_test(a, b)

print("\n--- Cell 5: hedge ratio ---")
static_hr = ci.compute_hedge_ratio(a, b)
roll_hr = ci.compute_hedge_ratio(a, b, window=252)
roll_hr_std = float(roll_hr.dropna().std())

print("\n--- Cell 6: spread + ADF ---")
spread = ci.compute_spread(a, b, static_hr)
sp_adf_p = adfuller(spread.dropna().values, autolag="AIC")[1]
print(f"  ADF(spread): p={sp_adf_p:.4f}  -> "
      f"{'stationary (mean-reverting)' if sp_adf_p < 0.05 else 'NON-stationary (does NOT revert)'}")

print("\n--- Cell 7: half-life ---")
hlr = hl.compute_halflife(spread)
roll_hl = hl.compute_rolling_halflife(spread, window=252)
rhl = roll_hl.dropna()
if len(rhl):
    in_band = float(((rhl >= 5) & (rhl <= 30)).mean() * 100)
    print(f"  rolling half-life: valid {len(rhl)} pts, median={rhl.median():.1f}d, "
          f"{in_band:.1f}% of time in 5-30d band")
else:
    in_band = 0.0
    print("  rolling half-life: no mean-reverting windows found")

print("\n--- Cell 8: z-score ---")
z = ci.compute_zscore(spread, window=60)
zc = z.dropna()
n = len(zc)
ex2 = float((zc.abs() > 2).mean() * 100)
ex3 = float((zc.abs() > 3).mean() * 100)
print(f"  z obs={n}  |z|>2: {(zc.abs()>2).sum()} ({ex2:.2f}%)  "
      f"|z|>3: {(zc.abs()>3).sum()} ({ex3:.2f}%)")
print(f"  z mean={zc.mean():.3f} std={zc.std():.3f} "
      f"skew={stats.skew(zc):.3f} excess_kurt={stats.kurtosis(zc):.3f}")
print(f"  (normal expects |z|>2 ~4.6%, |z|>3 ~0.27%)")

print("\n--- plots ---")
viz.plot_price_series(a, b, "01_prices.png")
viz.plot_spread(spread, "02_spread.png")
viz.plot_zscore(z, "03_zscore.png")
viz.plot_rolling_hedge_ratio(roll_hr, "04_rolling_hedge.png", static_hr=static_hr)
viz.plot_rolling_halflife(roll_hl, "05_rolling_halflife.png")
viz.plot_zscore_distribution(z, "06_zscore_dist.png")

print("\n" + "="*72)
print("SCORECARD INPUTS:")
print(f"  cointegrated(EG):  {eg['verdict']} (p={eg['p_value']:.4f})")
print(f"  cointegrated(Joh): {jo['verdict']}")
print(f"  spread ADF p:      {sp_adf_p:.4f}")
print(f"  hedge stable:      rolling std={roll_hr_std:.4f} (bar 0.15)")
print(f"  half-life:         {hlr['half_life_days']:.1f}d ({hlr['interpretation']})")
print(f"  half-life in-band: {in_band:.1f}% of rolling windows")
print(f"  z |z|>2:           {ex2:.2f}%   z std={zc.std():.3f}")
print("="*72)
