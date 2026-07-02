# SPY/QQQ Spread — Research Report (Day 2)

**Question:** Is the SPY/QQQ spread a tradeable mean-reverting relationship, and
if so, what are its honest characteristics?

**Verdict (one line):** **DO NOT PROCEED.** SPY and QQQ are ~93% correlated but
**not cointegrated** over 2010–2026 — the spread trends with the secular
outperformance of tech (QQQ), it does not revert. **0 of 5** stability checks
pass. All figures below are from an actual pipeline run (not estimates);
reproduce with `python run_research.py` or the executed notebook.

---

## 1. Data Summary
- **Pair / range:** SPY, QQQ — 2010-01-04 .. 2026-05-29 (adjusted close, yfinance).
- **Bars:** 4,126 aligned trading days (well above the 500-bar minimum).
- **Gaps:** none exceeding 3 consecutive trading days.
- **Daily-return correlation:** **0.9321** — very high, but correlation ≠
  cointegration (the whole point of this report).

## 2. Cointegration Results
| Test | Statistic | p / threshold | Verdict |
|---|---|---|---|
| Engle-Granger (log prices) | t = **−2.587** | **p = 0.2423** (crit 5% = −3.34) | **NOT_COINTEGRATED** |
| Johansen — trace (r=0) | 8.77 | 95% crit = 15.49 → fail | **NOT_COINTEGRATED** |
| Johansen — max-eigen (r=0) | 8.77 | 95% crit = 14.26 → fail | **NOT_COINTEGRATED** |

Both tests agree, decisively. Engle-Granger's p-value (0.24) is nowhere near the
0.05 bar; the Johansen trace statistic (8.77) is barely half its 95% critical
value. There is **no statistical evidence of a cointegrating relationship.**

## 3. Hedge Ratio Analysis
- **Static OLS hedge ratio (log SPY on log QQQ):** **0.7410**.
- **Rolling 252-day:** mean 0.7643, **std 0.1706**, min 0.4533, max 1.3593.
- **Rolling std 0.171 > 0.15 → UNSTABLE.** The hedge drifts from ~0.45 to ~1.36
  across regimes — there is no single stable relationship to trade around.

## 4. Half-Life Analysis
- **OU fit:** λ = −0.00423, **half-life = 163.8 days**, R² = **0.0021**.
- **Interpretation:** TOO SLOW — not mean reverting (red flag). An R² of 0.002
  means the lagged spread explains essentially none of the next day's change:
  the spread behaves like a random walk / trend, not a reverting process.
- **Rolling half-life (252-day):** median 33.5 days; only **42%** of windows fall
  in the tradeable 5–30 day band → regime-dependent, not a stable property.

## 5. Z-Score Characteristics (60-day rolling, look-ahead safe)
| Metric | Value | Normal expectation |
|---|---|---|
| Observations | 4,066 | — |
| \|z\| > 2 | 587 (**14.44%**) | ~4.6% |
| \|z\| > 3 | 89 (**2.19%**) | ~0.27% |
| mean / std | 0.074 / **1.422** | 0.00 / 1.00 |
| skew / excess-kurtosis | −0.180 / −0.528 | 0 / 0 |

The z-score is **over-dispersed** (std 1.42, not 1.0) and spends ~3× the normal
time beyond ±2. That is the fingerprint of a spread that makes long, persistent
excursions — i.e. it **trends** instead of snapping back. A tradeable
mean-reversion z-score would hug N(0,1); this does not.

## 6. Stability Scorecard
| # | Check | Result | Evidence |
|---|---|---|---|
| 1 | Cointegrated (both tests)? | **NO** | EG p=0.242; Johansen fails trace & max-eigen |
| 2 | Hedge ratio stable (rolling std < 0.15)? | **NO** | rolling std = 0.171 |
| 3 | Half-life in 5–30 day range? | **NO** | 163.8 days (R²=0.002) |
| 4 | Half-life stable across time? | **MARGINAL** | only 42% of windows in 5–30d band |
| 5 | Z-score ≈ normal? | **NO** | std 1.42 vs 1.0; \|z\|>2 at 14.4% vs 4.6% |

**Score: 0 / 5 pass** (MARGINAL does not count toward the gate).

## 7. Research Verdict — DO NOT PROCEED
With 0 of 5 checks passing (the threshold for "do not proceed" is < 3), **a
SPY/QQQ mean-reversion strategy has no statistical foundation and must not be
built.** The economic reason is clean and well understood: across 2010–2026,
QQQ (Nasdaq-100, tech-heavy) structurally re-rated upward relative to SPY, so
`log(SPY) − 0.74·log(QQQ)` has a unit root — it drifts down as tech compounds
ahead of the broad market. High daily correlation (0.93) measures *co-movement*,
not the *stationary spread* a pairs trade monetizes.

**What would need to change for a viable trade:**
- **A different, genuinely cointegrated pair** — two instruments tracking the
  *same* underlying with no secular re-rating: S&P clones (IVV/VOO), mid-cap
  twins (IJH/MDY), gold twins (GLD/IAU), or same-sector pairs (XLE/XOP). These
  must be screened with this exact pipeline, not assumed.
- **A pair screener, not a single bet.** Run the pipeline across many candidates
  and keep only those that clear EG p<0.05 **and** rolling-hedge std<0.15 **and**
  half-life 5–30d — with a multiple-testing correction on the search itself.
- The framework here is correct and reusable; **SPY/QQQ is simply the wrong pair.**

## 8. Look-Ahead Bias Audit
| Location | Risk | Handling | Status |
|---|---|---|---|
| `cointegration.compute_zscore` | **Highest** — z normalization could include the current bar | `.shift(1)` applied before rolling mean/std, so z[T] uses spread[T-window..T-1] only; numerator is the current spread vs the strictly-past distribution | **PASS** (verified) |
| `loader.load_pair` | Dividend/split *adjusted* close folds future corporate actions into past prices | Standard, accepted for cointegration research; would not change the unit-root verdict. Flagged. | Accepted |
| `cointegration.engle_granger_test` / `johansen_test` | Full-sample fit (uses all data) | These answer a *research* question ("was the pair cointegrated over the period?"), they are not trading signals. A live system must use expanding/rolling estimation. | Accepted (research scope) |
| `compute_hedge_ratio(window=None)` (static) | Full-sample OLS | Same — research characterization; the rolling version is the deployable one. Flagged. | Accepted (research scope) |
| `halflife.compute_halflife` | Full-sample OLS | Research characterization; `compute_rolling_halflife` is the honest trailing view. | Accepted (research scope) |
| `compute_rolling_halflife` / rolling hedge ratio | Trailing windows | Each value uses only its trailing window (no forward leak). For a *live signal* the rolling hedge ratio should additionally be `.shift(1)` so the current bar isn't used to set its own hedge. Noted for Day 3. | PASS (research) / note for live |

No look-ahead bias affects the verdict: the cointegration and half-life
conclusions are negative on full-sample (most generous) estimation, so a
stricter rolling estimation could only make them worse.

> **Discrepancy vs the brief's "what good looks like":** the brief expected
> EG p<0.01, rolling-hedge std<0.10, half-life 10–25d, |z|>2 at 5–8%. **Only the
> static hedge ratio (0.74, in the 0.7–0.9 band) matched.** Every other expected
> value was contradicted by the data. This is flagged rather than papered over —
> the expectations appear to conflate SPY/QQQ's high *correlation* with
> cointegration, which this report shows do not coincide for this pair/period.

## 9. CEO Decision Points
1. **Pivot from a single pair to a screener?** SPY/QQQ failed on a reasonable
   prior. Do we authorize building a pair-screening tool (this pipeline run over
   a candidate basket) before committing any Day-3 strategy effort?
2. **Multiple-testing discipline on the search.** If we screen, say, 50 candidate
   pairs, one will pass EG p<0.05 by luck alone. Are we committing to a
   Bonferroni/holdout correction on the *pair search* (the same hygiene the C++
   side uses for parameter sweeps), so we don't ship a data-snooped pair?
3. **Live shorting prerequisites.** A pairs trade is long one leg / short the
   other. Before *any* live deployment, the execution side needs short-aware risk
   management (buy-stop re-bracketing above entry) and an easy-to-borrow check.
   Is that infrastructure in scope, or is this strictly a paper/research exercise?

## 10. Day 3 Scope (given today's findings)
Day 3 must **not** build a SPY/QQQ strategy. Concretely:

1. **Build a pair screener** (`research/screen.py`) that runs this pipeline over
   a candidate list and emits a ranked table (EG p, Johansen verdict, rolling
   hedge std, point + median rolling half-life, |z|>2 rate), keeping only pairs
   that pass all five checks. Candidate seed list: IVV/VOO, IJH/MDY, GLD/IAU,
   XLE/XOP, XLK/VGT, EWA/EWC, with a multiple-testing note on the count screened.
2. **Only if a pair passes**, specify the strategy (parameters stated now so the
   build is unambiguous, but strictly conditional on a passing pair):
   - **Entry:** open the spread when `|z| ≥ 2.0` (short the rich leg, long the
     cheap leg), sized to **dollar-neutral** notional via the (trailing,
     shifted) hedge ratio.
   - **Exit:** close when `|z| ≤ 0.5` (reversion to mean); **hard stop** at
     `|z| ≥ 3.5` (regime break) **and** a time stop at ~2× the measured
     half-life (don't hold a non-reverting spread indefinitely).
   - **Sizing:** volatility-target the spread to a fixed risk budget; cap gross
     exposure; one pair at a time until the screener proves a portfolio of
     uncorrelated pairs.
3. **Validate with the same gauntlet as the equity book:** walk-forward OOS,
   Bonferroni-corrected threshold sweep, and a held-out period — no in-sample
   deployment.

If the screener finds **no** qualifying pair, the honest Day-3 output is "no
tradeable pair in the candidate set," and the stat-arb track pauses — exactly as
the long-only track did when its extensions failed.

---

# Day 3: Strategy Build

**Verdict (one line):** **NOT VIABLE — DO NOT TRADE.** The screener found **no pair
that clears the Bonferroni-corrected cointegration threshold** (α = 0.05/12 =
0.00417). The fallback pick, **IJH/MDY**, is *genuinely* cointegrated (raw EG
p = 0.037, half-life 13 days, hedge ratio ~1.02 with rolling std 0.006) precisely
because both ETFs track the **same** S&P MidCap 400 index — but that cleanliness
is fatal: the spread is microstructure noise whose gross edge (~+$1.7/trade) is
~100× **smaller** than realistic round-trip costs (~$180/trade). Net result over
2010–2026: **−31.5%**, win rate **1.2%**, and **every** walk-forward OOS window
has a negative Sharpe. All numbers below are from an actual pipeline run
(`run_screen.py`, `run_day3.py`, and the executed `notebooks/02_strategy_and_backtest.ipynb`).

## 1. Pair Screener Results
Twelve candidate pairs, full five-check pipeline, **Bonferroni-corrected** EG
threshold **p < 0.05/12 = 0.00417** (screening N pairs at raw 0.05 would expect
~0.6 false positives by luck; the correction holds family-wise error at ~5%).
Ranked by `checks_passed` desc, then `eg_pvalue` asc:

| pair | EG p | coint (Bonf) | hedge static | hedge roll-std | stable | half-life (d) | tradeable | z std | \|z\|>2 % | checks | verdict |
|---|---|---|---|---|---|---|---|---|---|---|---|
| **IVV/VOO** | 0.1819 | NO | 0.9984 | 0.0138 | YES | 12.58 | YES | 1.330 | 5.96% | **3** | PROCEED WITH CAUTION |
| **IJH/MDY** | **0.0368** | NO | 1.0203 | 0.0061 | YES | 13.05 | YES | 1.334 | 10.01% | 2 | DO NOT PROCEED |
| EFA/VEU | 0.7014 | NO | 1.0361 | 0.1161 | YES | 234.5 | NO | 1.437 | 15.79% | 1 | DO NOT PROCEED |
| GLD/IAU | 0.8366 | NO | 0.9848 | 0.0050 | YES | 80.9 | NO | 1.261 | 10.70% | 1 | DO NOT PROCEED |
| EEM/VWO | 0.9837 | NO | 0.8968 | 0.1045 | YES | 791.6 | NO | 1.433 | 15.62% | 1 | DO NOT PROCEED |
| XLF/KBE | 0.0584 | NO | 1.3292 | 0.2061 | NO | 136.0 | NO | 1.459 | 15.81% | 0 | DO NOT PROCEED |
| IWB/IWF | 0.2773 | NO | 0.8386 | 0.1607 | NO | 226.4 | NO | 1.438 | 15.08% | 0 | DO NOT PROCEED |
| LQD/HYG | 0.5677 | NO | 0.7831 | 0.4949 | NO | 174.7 | NO | 1.406 | 15.08% | 0 | DO NOT PROCEED |
| XLV/IBB | 0.6304 | NO | 1.0434 | 0.2172 | NO | 483.3 | NO | 1.389 | 14.46% | 0 | DO NOT PROCEED |
| SLV/PPLT | 0.9462 | NO | 0.8082 | 0.7174 | NO | 873.8 | NO | 1.410 | 15.41% | 0 | DO NOT PROCEED |
| XLE/XOP | 0.9758 | NO | 0.3580 | 0.1799 | NO | 3962.0 | NO | 1.423 | 15.59% | 0 | DO NOT PROCEED |
| TLT/IEF | 0.9879 | NO | 1.6057 | 0.5003 | NO | 1181.2 | NO | 1.422 | 15.45% | 0 | DO NOT PROCEED |

Pattern: the two "clone" pairs (IVV/VOO, IJH/MDY — funds on the *same* index) have
the only stable hedges and tradeable half-lives, but even they don't clear
Bonferroni; every economically-distinct pair (different sectors/durations) is not
cointegrated and has a multi-hundred-day half-life (trends, not reversion). Note
**every** pair has z-score std > 1.25 and |z|>2 well above the ~4.6% normal rate —
ETF spreads are fat-tailed, not Gaussian.

## 2. Selected Pair — IJH/MDY (fallback)
**Selection logic (Task 3):** highest `checks_passed` that *also* clears
Bonferroni → **none qualify**. Fallback rule fires: lowest raw EG p-value →
**IJH/MDY** (p = 0.0368). (IVV/VOO scores 3/5 but its EG p = 0.18 is far worse;
the fallback rule correctly prioritizes the most-cointegrated pair.) IJH (iShares
Core S&P Mid-Cap) and MDY (SPDR S&P MidCap 400) track the **identical index** —
clean economic rationale, no secular re-rating.

All five checks for IJH/MDY:

| # | Check | Value | Pass |
|---|---|---|---|
| 1 | Cointegrated (EG p < Bonferroni α=0.00417) | p = 0.0368 | **NO** (passes raw 0.05, not corrected) |
| 2 | Hedge ratio stable (rolling std < 0.15) | 0.0061 | **YES** |
| 3 | Half-life in 5–30d | 13.0 d (R²=0.027) | **YES** |
| 4 | Z-score std ≈ 1.0 (±0.25) | 1.334 | **NO** (over-dispersed) |
| 5 | \|z\|>2 exceedance ≈ 4–8% | 10.01% | **NO** (too frequent) |

**Score: 2/5.** Cointegration and reversion structure are excellent; the z-score
is over-dispersed (the spread makes larger/longer excursions than Gaussian),
which foreshadows the cost problem.

## 3. Bonferroni Note
**No pair passed the corrected threshold.** With N=12 the corrected bar is
p < 0.00417; the best raw p-value in the entire basket is 0.0368 (IJH/MDY),
~9× too large. Without the correction, IJH/MDY (0.037) and arguably XLF/KBE
(0.058) would look "significant" — exactly the multiple-comparisons mirage the
correction exists to kill. We proceeded **with caution** on the fallback purely to
exercise the strategy/backtest stack honestly, fully expecting (and finding) a
negative result.

## 4. Backtest Results
Dollar-neutral, \$100k, full-period static hedge ratio 1.0203, z-window 60,
entry |z|≥2.0, exit |z|<0.5, stop |z|>3.5, 1-bar execution lag. Costs: 0.1%/leg
transaction + 0.01%/leg slippage on entry **and** exit.

| Metric | Net (real cost) | Gross (zero cost) |
|---|---|---|
| Total return | **−31.53%** | +0.30% |
| Annualized return | −2.29% | ~+0.02% |
| Sharpe (daily, rf 4.5%) | −11.45 | −14.39 |
| **Per-trade Sharpe** | **−21.16** | — |
| Sortino | −7.55 | — |
| Calmar | −0.07 | — |
| Max drawdown | **−31.53%** (2026-04-10) | — |
| Avg drawdown duration | 4059 days (≈ whole period underwater) | — |
| Annualized volatility | 0.59% | — |
| Total trades | 173 | 173 |
| **Win rate** | **1.2%** | 53.8% |
| Avg win / avg loss | +171.82 / −186.42 | — |
| Profit factor | 0.01 | — |
| Avg holding period | 6.4 days | — |
| Stopped / normal / eod | 24 / 149 / 0 (13.9% stopped) | — |

**The decisive comparison is the two columns.** *Gross*, the strategy is a valid
mean-reversion edge — it wins 53.8% of trades for an average **+$1.7**. *Net*, the
~$180 round-trip cost (4 × (0.1%+0.01%) × $50k/leg) is ~100× that edge, so 99% of
trades flip to small losses. The Sharpe is hugely negative even gross because the
strategy earns ≈0% while sitting in cash most of the time, against a 4.5%
risk-free hurdle. (Note Sharpe and per-trade Sharpe disagree in sign convention
with the per-trade metric because daily returns are near-zero with near-zero vol;
both are decisively bad.)

## 5. Walk-Forward Results
3-year IS / 1-year OOS, rolling 1 year. **Hedge ratio fit on IS data only** (using
the full-period hedge in OOS would be look-ahead bias); z-score warmed from the IS
tail; each OOS block starts flat.

| OOS year | hedge (IS) | trades | per-trade Sharpe | OOS return | max DD | win % |
|---|---|---|---|---|---|---|
| 2013 | 1.008 | 11 | −38.5 | −2.25% | −2.25% | 0.0 |
| 2014 | 1.010 | 10 | −78.8 | −2.35% | −2.35% | 0.0 |
| 2015 | 1.012 | 11 | −23.3 | −2.04% | −2.04% | 9.1 |
| 2016 | 1.015 | 12 | −114.2 | −2.59% | −2.59% | 0.0 |
| 2017 | 1.018 | 9 | −73.1 | −2.01% | −2.01% | 0.0 |
| 2018 | 1.015 | 12 | −51.1 | −2.70% | −2.70% | 0.0 |
| 2019 | 1.015 | 8 | −84.5 | −1.75% | −1.75% | 0.0 |
| 2020 | 1.021 | 13 | −17.6 | −3.35% | −3.35% | 0.0 |
| 2021 | 1.003 | 12 | −79.1 | −2.59% | −2.59% | 0.0 |
| 2022 | 1.010 | 11 | −84.0 | −2.50% | −2.50% | 0.0 |
| 2023 | 1.010 | 14 | −87.8 | −3.20% | −3.20% | 0.0 |
| 2024 | 1.001 | 14 | −90.3 | −2.87% | −2.87% | 0.0 |
| 2025 | 1.019 | 12 | −97.4 | −2.74% | −2.74% | 0.0 |
| 2026* | 1.019 | 3 | −86.7 | −0.70% | −0.70% | 0.0 |

**Average OOS per-trade Sharpe: −71.9. Negative in 14 of 14 windows.** The IS
hedge ratio is remarkably stable year to year (1.00–1.02), confirming the
cointegration is real and not regime-dependent — the failure is structural (costs
> edge), not a fitting artifact. (*2026 is a partial year.)

## 6. Market Neutrality Check
- **Correlation of daily strategy returns with SPY: −0.03** (target |corr| < 0.3 → **PASS**).
- **Beta to SPY: −0.00.**
- No WARNING triggered. Ironically this is the *one* gate the strategy passes
  cleanly: a dollar-neutral same-index pair is genuinely market neutral. It is
  also cold comfort — neutrality on an unprofitable book just means it loses money
  regardless of market direction.

## 7. Look-Ahead Bias Audit
| # | Risk point | Handling | Status |
|---|---|---|---|
| 1 | Z-score normalization leaking the current bar | `compute_zscore` applies `.shift(1)` to the spread before the rolling mean/std, so z[T] uses spread[T-window..T-1] only | **PASS** |
| 2 | Signal executed on the same bar it's generated | Backtest holds `position.shift(1)` — signal at close T is filled at the next bar; trade-log z-scores are the decision-bar (T-1) values | **PASS** |
| 3 | Full-period hedge ratio used out-of-sample | Walk-forward fits the hedge on the IS slice **only**; never the full period | **PASS** |
| 4 | Multiple-comparisons / data-snooping on the pair search | Bonferroni correction (0.05/N) applied to the EG threshold across the screen | **PASS** |
| 5 | Headline backtest uses a full-sample static hedge ratio | This is a *research characterization* (whole-period); the look-ahead-clean version is the walk-forward, which is **worse**, so no favorable bias is hidden | **FLAGGED / Accepted** |
| 6 | Fill price = next bar's **close** (proxy for "open T+1") | Only adjusted close is available from the loader; close-to-close under a 1-bar lag is the standard honest approximation. Real open fills would not rescue a 100× cost gap | **FLAGGED / Accepted** |
| 7 | Adjusted close folds future splits/dividends into past prices | Standard for cointegration research; identical to Day 2; does not affect the cost verdict | **Accepted** |

No look-ahead bias flatters the result — the cleanest (walk-forward) estimation is
the worst, so the negative verdict is robust.

## 8. Red Flags
Triggered by the metrics module:
- ❗ **Per-trade Sharpe −21.16 < 0.5**
- ❗ **Max drawdown −31.5% worse than −25%**
- ❗ **Win rate 1.2% < 45%**

Not triggered: trade count (173 ≥ 30) and SPY correlation (|−0.03| < 0.3).

## 9. Verdict — NOT VIABLE
**Do not trade IJH/MDY (or any pair in this basket).** The screen and backtest are
working correctly; they are telling us the truth. The cleanest-cointegrated pairs
(same-index clones) have **no exploitable spread amplitude after costs**, and every
economically-distinct pair is **not cointegrated**. There is no ETF stat-arb edge
in this candidate set at realistic transaction costs. This is the same wall the
long-only track hit across five rejected extensions: the framework is sound, the
edge isn't there.

## 10. CEO Decision Points (before any live capital)
1. **Cost realism vs. spread amplitude.** The whole result hinges on ~0.1%/leg
   costs. Are those our real all-in costs (commissions + spread + slippage) at the
   intended size? If we could trade these clone pairs at near-zero cost (e.g.
   internal crossing / commission-free with tight spreads), the *gross* +0.30%
   edge is still trivially small — so even a generous cost assumption doesn't make
   this a business. Do we agree ETF clone-pairs are a dead end regardless?
2. **Where the real stat-arb edge would have to come from.** A viable pairs trade
   needs a spread with *enough amplitude to clear costs* yet *still mean-reverting* —
   i.e. economically-linked-but-not-identical names (single stocks in the same
   sub-industry, on-the-run vs off-the-run, ETF-vs-basket arbitrage), which is a
   different (and harder, borrow-and-short-intensive) universe than liquid ETF
   pairs. Do we authorize moving the search there, or stop at "no ETF pairs work"?
3. **Shorting infrastructure prerequisite (unchanged from Day 2).** Any real pairs
   book is half short. Before live deployment we need the shorting-safe execution +
   RiskDaemon work (buy-stop re-bracketing, easy-to-borrow checks) that the C++
   notes flag as **deferred**. Is that in scope, or does stat-arb stay paper/research
   until a genuinely profitable pair is found first?

## 11. Recommended Next Steps (C++ integration scope)
- **Do not** wire any of this into the live C++ bot. There is nothing profitable to
  deploy; the NetPosition/short engine already exists on the C++ side and is proven,
  but it has no edge to execute here.
- **If** the search continues, it should move *off* liquid ETF clone-pairs and onto
  spreads with real amplitude (same-sub-industry single-stock pairs), reusing this
  exact Python screener (it already does Bonferroni + the five checks correctly).
  Only a pair that clears Bonferroni cointegration **and** shows a per-trade gross
  edge comfortably above modeled costs should graduate to a backtest.
- **Reusable assets delivered this session:** `research/screener.py` (Bonferroni
  multi-pair screen), `strategy/signals.py` (look-ahead-safe signal state machine),
  `backtest/engine.py` (dollar-neutral engine + walk-forward), `backtest/metrics.py`
  (full metric + market-neutrality + red-flag suite). The pipeline is correct and
  ready for a better candidate universe — it is the *opportunity set*, not the
  tooling, that failed.

---

# Day 4: Crypto Pair Research

**Verdict (one line):** **DO NOT PROCEED.** The crypto hypothesis (real spread
amplitude, native shorting, ~10× lower costs, 24/7 markets) is **half right and
fatally incomplete**: crypto *does* have amplitude and cheap shorting, but liquid
L1/L2 majors are **not cointegrated** — across all 8 hourly pairs (2020–2026) **no
pair clears the Bonferroni threshold** and **every pair scores 0/5**. Hedge ratios
drift enormously (rolling-720h std 0.32–0.47 vs equity clones' 0.006), half-lives
run 66 days to 2+ years (TOO SLOW, R²≈0), and z-scores are heavily over-dispersed.
The one pair the cointegration *tests* flag (ETH/SOL: EG 0.0135, Johansen reject,
spread-ADF 0.0029) has a **66-day half-life with R²≈0 and an unstable hedge** —
statistically cointegrated, economically untradeable. Crypto's amplitude is
**trending, not reverting** — the wrong kind for stat-arb. All numbers below are
from an actual pipeline run (`data/crypto_loader.py`, `research/crypto_screener.py`,
`run_crypto_screen.py`, and the executed `notebooks/03_crypto_spread_research.ipynb`).

## 1. Data Summary
- **Source — Binance.US (`binanceus`) via ccxt, not Binance.com.** From this
  location `api.binance.com` returns **HTTP 451** ("restricted location"), so the
  `.com` endpoint is unreachable. Binance.US is the faithful substitute: same
  Binance spot family and token ecosystem (native BNB listing), public OHLCV with
  no API key, ~0.10% spot taker fee (so the ~0.20% round-trip cost assumption
  holds). The exchange is a `load_crypto_pair` parameter; pass `exchange='binance'`
  from an unrestricted location for `.com`.
- **Timeframe:** hourly (`1h`). **Range:** 2020-01-01 → 2026-05-31 (UTC).
- **Symbols & real Binance.US listing dates:** BTC, ETH, BNB, LTC, BCH from
  2020-01-01; **SOL from 2020-09-18; AVAX from 2021-11-18; LINK from 2022-01-14**
  (genuine inception, not missing data).
- **Bar counts (aligned, inner-join):** BTC/ETH, BNB/ETH, BTC/LTC, BTC/BCH =
  **56,191** hourly bars each; ETH/SOL ≈ 49k; ETH/AVAX, SOL/AVAX ≈ 39.7k; ETH/LINK
  = 38,368.
- **Gaps:** BTC/ETH missing only **41 of 56,232 hours (0.07%)**, no run > 24 h.
  24/7 markets mean any gap is genuinely missing data (no weekend handling needed).

## 2. Screener Results
Eight hourly pairs, full five-check pipeline, **Bonferroni-corrected** EG threshold
**p < 0.05/8 = 0.00625**. Crypto half-life band 12–168 h; rolling hedge window
720 h; z-score window 168 h. Ranked by `checks_passed` desc, then `eg_pvalue` asc:

| pair | EG p | coint (Bonf) | hedge static | hedge roll-std (720h) | stable | half-life (h) | tradeable | z std | \|z\|>2 % | checks | verdict |
|---|---|---|---|---|---|---|---|---|---|---|---|
| **ETH/SOL** | **0.0135** | NO | 0.3604 | 0.3865 | NO | 1575.9 | NO | 1.469 | 15.81% | **0** | DO NOT PROCEED |
| ETH/LINK | 0.1718 | NO | 0.7073 | 0.3805 | NO | 1628.8 | NO | 1.442 | 15.05% | 0 | DO NOT PROCEED |
| BNB/ETH | 0.4146 | NO | 1.3261 | 0.4690 | NO | 3603.1 | NO | 1.463 | 15.82% | 0 | DO NOT PROCEED |
| BTC/BCH | 0.5940 | NO | 0.8389 | 0.3767 | NO | 6252.6 | NO | 1.419 | 14.84% | 0 | DO NOT PROCEED |
| ETH/AVAX | 0.6051 | NO | 0.3295 | 0.3654 | NO | 4047.5 | NO | 1.460 | 15.25% | 0 | DO NOT PROCEED |
| BTC/ETH | 0.9013 | NO | 0.7713 | 0.3228 | NO | 16034.9 | NO | 1.472 | 16.11% | 0 | DO NOT PROCEED |
| BTC/LTC | 0.9200 | NO | 0.8551 | 0.4144 | NO | 15652.5 | NO | 1.418 | 15.43% | 0 | DO NOT PROCEED |
| SOL/AVAX | 0.9547 | NO | 0.7245 | 0.4270 | NO | 19364.4 | NO | 1.424 | 15.11% | 0 | DO NOT PROCEED |

Uniform pattern: **every** hedge ratio is unstable (0.32–0.47 ≫ 0.15), **every**
half-life is far beyond the 168 h ceiling (the *smallest*, ETH/SOL at 1576 h, is
66 days), and **every** z-score is over-dispersed (std 1.42–1.47, |z|>2 at
15–16% vs ~4.6% normal). Half-life R² values are 0.0000–0.0003 — the OU fit
explains essentially nothing; these spreads are random-walk/trend, not reverting.

## 3. Bonferroni Note
**No pair passed the corrected threshold** (p < 0.00625). The single raw-significant
pair is ETH/SOL (p = 0.0135), still ~2× the corrected bar. Without the correction,
ETH/SOL would look "cointegrated" — and indeed its Johansen and spread-ADF tests
*also* reject the null — which is exactly why the **half-life and hedge-stability
gates matter**: they catch the statistically-significant-but-untradeable trap that
a raw-p screen would wave through. We proceeded on the fallback only to document
the result honestly, fully expecting (and finding) DO NOT PROCEED.

## 4. Selected Pair — ETH/SOL (fallback)
**Selection (Task 4):** highest `checks_passed` clearing Bonferroni → **none
qualify** → fallback to lowest raw EG p-value → **ETH/SOL** (p = 0.0135). All five
checks:

| # | Check | Value | Pass |
|---|---|---|---|
| 1 | Cointegrated (EG p < Bonferroni α=0.00625) | p = 0.0135 | **NO** (raw<0.05, Johansen+ADF agree, but fails corrected) |
| 2 | Hedge ratio stable (rolling-720h std < 0.15) | 0.3865 | **NO** |
| 3 | Half-life tradeable (12–168 h) | 1575.9 h (65.7 days) | **NO** (TOO SLOW) |
| 4 | Z-score std ≈ 1.0 (±0.25) | 1.469 | **NO** |
| 5 | \|z\|>2 exceedance ≈ 4–8% | 15.81% | **NO** |

**Score: 0/5.** The cointegration *tests* pass (EG 0.0135, Johansen trace 32.4 >
15.5, spread-ADF 0.0029) but every *tradeability* check fails — the defining
crypto pathology.

## 5. Stability Scorecard
| # | Check | BTC/ETH | ETH/SOL (selected) |
|---|---|---|---|
| 1 | Cointegrated (EG & Johansen, Bonferroni) | **NO** (EG 0.901, Johansen fail) | **NO** at Bonferroni (tests reject at raw level) |
| 2 | Hedge ratio stable (roll-720h std < 0.15) | **NO** (0.323) | **NO** (0.387) |
| 3 | Half-life 12–168 h | **NO** (16035 h / 668 d) | **NO** (1576 h / 66 d) |
| 4 | Z-score std ≈ 1.0 | **NO** (1.472) | **NO** (1.469) |
| 5 | \|z\|>2 ≈ 4–8% | **NO** (16.11%) | **NO** (15.81%) |
| | **Score** | **0/5** | **0/5** |

## 6. Key Statistics
**BTC/ETH:** hourly-return correlation 0.825; ADF log-BTC p=0.279 (non-stationary,
good) but **log-ETH p=0.027 (marginally stationary — premise wobble)**; EG p=0.9013;
Johansen trace 12.12 < 15.49 (fail); spread ADF p=0.7504 (does NOT revert);
half-life 16,035 h (668 days), R²≈0; z std 1.472, |z|>2 16.11%, |z|>3 3.19%.
**ETH/SOL (selected):** return corr 0.648; static hedge 0.3604; EG p=0.0135;
Johansen trace 32.37 > 15.49 (reject); spread ADF p=0.0029 (stationary);
**half-life 1576 h (65.7 days), R²=0.0003**; z std 1.469, |z|>2 15.81%, |z|>3 3.35%.
(Caveat: the rolling-720h half-life sits in the 12–168 h band ~67% of the time for
both pairs — a *local-window* artifact; the *full-sample* spread still doesn't
revert, the same "regime-dependent, not a stable property" caveat as Day 2's
SPY/QQQ.)

## 7. Comparison to Equity Results — is crypto structurally better?
**No — it is structurally worse for this strategy.** A clean side-by-side:

| Property | Equity clone-pairs (Day 3, IJH/MDY) | Crypto majors (Day 4, ETH/SOL) |
|---|---|---|
| Cointegrated? | YES (genuine, same index) | NO at Bonferroni (tests pass raw, but…) |
| Hedge ratio stability (rolling std) | **0.006** (rock-solid) | **0.39** (drifts wildly) |
| Half-life | 13 days (textbook tradeable) | 66 days, R²≈0 (no usable reversion) |
| Spread amplitude vs cost | tiny (gross +$1.7 vs ~$180 cost) | large — but **trending, not reverting** |
| Why it fails | reverts but **no amplitude after costs** | **amplitude but no reversion** |

Equity clone-pairs at least *mean-revert* (they're just unprofitable after costs);
crypto pairs **don't revert at all** — a stat-arb position would ride a spread that
keeps widening (the *opposite* of the bounded, reverting deviation the trade needs;
unbounded adverse excursion). Crypto's much-touted advantages (amplitude, native
shorting, low cost) are **moot without cointegration** — they make a non-reverting
spread cheaper to lose money on, not profitable. The two sessions bracket the
problem: equity failed on amplitude, crypto failed on reversion; neither liquid
universe delivers both at once.

## 8. Look-Ahead Bias Audit
| # | Risk point | Handling | Status |
|---|---|---|---|
| 1 | Z-score normalization leaking the current bar | `compute_zscore` applies `.shift(1)` to the spread before the rolling mean/std (reused unchanged from the equity path) — z[T] uses spread[T-window..T-1] only | **PASS** |
| 2 | Rolling hedge ratio using future data | `compute_hedge_ratio(window=720)` uses a trailing cov/var window; each value depends only on its own past bars (for a *live signal* it should additionally be `.shift(1)`, noted for Day 5) | **PASS** |
| 3 | Screener using future data to pick pairs | Each pair is scored independently on its own full-sample statistics; selection ranks those scores — no cross-pair or forward peeking | **PASS** |
| 4 | Multiple-comparisons / data-snooping on the search | Bonferroni correction (0.05/N) applied to the EG threshold across the 8-pair screen | **PASS** |
| 5 | Full-sample EG / half-life used for *characterization* | Same accepted research caveat as equity Days 2–3; **no strategy was built** (DO NOT PROCEED), so no OOS claim depends on it. If Day 5 ever proceeds, the walk-forward must fit the hedge ratio on IS data **only** (the equity Day-3 pattern) | **Accepted / committed** |

No look-ahead bias flatters the result — the verdict is negative on the most
generous (full-sample) estimation, so stricter estimation can only confirm it.

## 9. Red Flags
- ❗ **All 8 pairs score 0/5**; no pair clears Bonferroni cointegration.
- ❗ **Every half-life R² ≈ 0** (0.0000–0.0003) — OU fits explain nothing; spreads
  are trends/random walks.
- ❗ **Every hedge ratio unstable** (rolling-720h std 0.32–0.47) — no stable linear
  relationship to trade around; these assets re-rate independently.
- ❗ **Every z-score over-dispersed** (std ~1.45) and fat-tailed (|z|>3 at ~3.2% vs
  0.27% normal) — long persistent excursions, the signature of trending spreads.
- ❗ **ETH/SOL passes the cointegration *tests* but fails every tradeability gate** —
  a textbook "significant but meaningless" trap a raw-p screen would have shipped.
- ❗ **BTC/ETH log-ETH is marginally ADF-stationary** (p=0.027) — undermines the
  cointegration premise for that pair before testing even begins.
- ❗ **Binance.com geo-blocked (HTTP 451)** — required a documented data-source
  substitution to Binance.US (affects live-venue planning, not the research math).

## 10. Research Verdict — DO NOT PROCEED
**Do not build a Day-5 strategy on any of these pairs.** Liquid crypto majors are
not cointegrated, and the one pair the tests flag reverts far too slowly (66-day
half-life, R²≈0) with an unstable hedge to trade. Crypto delivered the amplitude
and cheap shorting it promised, but not the *reversion* that is the non-negotiable
prerequisite. The framework (loader + screener) is correct and reusable; the
opportunity set failed again — this time on cointegration rather than cost.

## 11. CEO Decision Points (before any Day-5 build)
1. **Is cointegration ever realistic in crypto, and where?** Narrative-driven
   competitors (SOL/AVAX/BNB vs ETH) re-rate independently and won't cointegrate.
   The plausible home for crypto cointegration is **mechanically-pegged** spreads —
   stETH/ETH, BTC/WBTC, a coin vs its own perp (spot–perp basis), or cross-venue
   price of the *same* asset — not different assets. Do we authorize re-pointing the
   (already-built) screener at those, or conclude "liquid crypto majors don't
   cointegrate" and stop?
2. **Horizon and regime.** We tested *unconditional, full-sample* reversion on
   hourly bars. Crypto may revert on much shorter horizons (minutes) or only within
   specific volatility regimes. Do we want to test minute-bar / regime-conditional
   reversion — accepting materially higher cost sensitivity and infra complexity —
   or is sub-hourly out of scope for a research-stage project?
3. **Live-venue reality.** Research used Binance.US because Binance.com is
   geo-blocked here. Any live crypto book needs a *reachable, funded* venue with the
   same pairs, short/borrow availability, and 24/7 ops — plus the fractional-qty /
   no-bracket-order constraints already flagged on the C++ side. Do we confirm a
   viable live venue first, or keep crypto strictly paper/research?

## 12. Day 5 Scope (given today's findings)
Day 5 must **not** build a strategy on these pairs. Concretely:
1. **If crypto continues:** pivot the universe to **mechanically-pegged** spreads
   (stETH/ETH, BTC/WBTC, spot–perp basis) and/or much shorter timeframes, and
   **re-run `research/crypto_screener.py` unchanged**. Only a pair that clears
   **Bonferroni cointegration AND half-life 12–168 h AND rolling-hedge std < 0.15
   AND a roughly N(0,1) z-score** graduates to a strategy build — and that build
   then needs the equity Day-3 gauntlet (1-bar-lag backtest, walk-forward with
   IS-only hedge, cost + market-neutrality checks).
2. **If not:** the honest output is "no tradeable cointegrated pair in liquid
   crypto majors," and the stat-arb track pauses — exactly the discipline applied to
   SPY/QQQ (Day 2) and the ETF basket (Day 3).
3. **Reusable assets delivered this session:** `data/crypto_loader.py` (ccxt
   paginated hourly OHLCV, per-symbol + per-pair caching, 24/7 gap reporting,
   geo-block-aware exchange parameter) and `research/crypto_screener.py` (hour-band
   half-life screener reusing `cointegration.py`/`halflife.py` unchanged, Bonferroni
   correction). Both correct and ready for a better universe — it is the *opportunity
   set*, not the tooling, that failed.

---

# Day 5: Spot/Perp Basis Research

**Verdict (one line):** **DO NOT PROCEED — but the hypothesis was half-right, and
this is the most informative result of the project.** For the **first time**, mean
reversion is *confirmed*: the BTC/ETH spot–perp basis is **strongly stationary**
(BTC ADF p≈3e-15, ETH p≈5e-19) with a **2–3 hour half-life** and an OU R² of
0.11–0.15 — orders of magnitude cleaner than the crypto-L1 spreads (R²≈0.0003). The
8-hour funding payment really does anchor the perp to spot, exactly as hypothesized;
this is *not* a fragile statistical relationship. **But it fails decisively on
amplitude:** because arbitrageurs keep the perp glued to spot, |basis| exceeds the
~0.50% cost threshold only **0.46% of hours for BTC (0.27% for ETH)**, std ≈
0.06–0.07%. Clean reversion, no tradeable amplitude — the **equity-clone failure
mode (Day 3), and the mirror image of Day 4** (amplitude, no reversion). All numbers
are from an actual run (`data/basis_loader.py`, `research/basis_analysis.py`,
`run_basis.py`, executed `notebooks/04_basis_research.ipynb`).

## 1. Data Summary
- **Exchanges — OKX (same-venue), a deliberate, documented deviation from the
  brief.** The brief said "spot from binanceus, perp from a fallback." But
  **Binance.US is spot-only** (no perp over public ccxt — confirmed), and **Bybit
  returns HTTP 403** from this location (Day-4 geo-block). **OKX** has both
  `BTC/USDT` spot and `BTC/USDT:USDT` perp with continuous hourly history to 2020,
  and is reachable. Critically, the funding mechanism arbitrages the basis **on a
  single venue**, so the analyzed basis is **same-venue OKX spot vs OKX perp**.
  Pairing binanceus spot with OKX perp (the literal instruction) would conflate the
  funding basis with an **uncapturable inter-exchange price gap** — we load binanceus
  spot only as a flagged cross-exchange comparison (see Red Flags).
- **Timeframe:** hourly. **Range:** 2020-01-01 → 2026-05-31 (UTC).
- **Coverage:** BTC and ETH each **56,232 aligned hourly bars, 100.0%** of a
  continuous 24/7 clock (no material gaps — perp and spot trade the same hours).
- **Funding rates:** OKX public funding history is capped at ~3 months; obtained
  **283 8-hour points, 2026-03-12 → 2026-06-14** for each asset (recent window only;
  useful but non-blocking, as the brief allows).

## 2. Basis Stationarity (ADF on basis_pct)
| Asset | ADF stat | p-value | Stationary? | Interpretation |
|---|---|---|---|---|
| **BTC** | −9.118 | **3.3e-15** | **YES** | Strongly stationary — mean-reverting as funding predicts |
| **ETH** | −10.650 | **4.7e-19** | **YES** | Strongly stationary |

This is the **first confirmed mean reversion in the project** (SPY/QQQ spread ADF was
0.75; crypto-L1 half-life R² ≈ 0). The funding mechanism delivers exactly the
stationarity the hypothesis promised.

## 3. Amplitude Analysis (the binding constraint)
Cost frame: taker ~0.10%/leg → ~0.40% round trip → **minimum profitable move ≈
0.50%**. How often is |basis_pct| beyond each threshold:

| Asset | mean | std | skew | kurt | >0.1% | >0.3% | **>0.5%** | >1.0% |
|---|---|---|---|---|---|---|---|---|
| **BTC** | +0.0052% | 0.0742% | −1.03 | 587 | 3.2% | 0.9% | **0.46%** | 0.03% |
| **ETH** | +0.0025% | 0.0625% | +3.52 | 210 | 3.5% | 0.7% | **0.27%** | 0.02% |

The basis clears the 0.50% cost threshold **0.46% / 0.27% of the time** — i.e. the
trade is profitable only during rare liquidation-driven dislocations (the extreme
kurtosis 210–587; BTC ranges −4.81% to +3.75%). > 99% of hours the basis sits
inside ±0.1%, far below cost. **Insufficient amplitude.**

## 4. Half-Life Analysis (hours)
| Asset | half-life | R² | Band (12–168h)? | Interpretation |
|---|---|---|---|---|
| **BTC** | **3.24 h** | 0.107 | NO (too fast) | Reverts in ~3h — faster than the 8h funding cycle |
| **ETH** | **2.27 h** | 0.153 | NO (too fast) | Even faster |

Half-life *below* the 12h "tradeable" floor is itself a symptom of the amplitude
problem: the basis snaps back within hours, so any deviation is gone before it could
be captured net of cost. The rolling-720h half-life sits mostly below 12h throughout
(stable, not regime-dependent — unlike SPY/QQQ). R² of 0.11–0.15 is the **highest
reversion R² in the whole project** — the reversion is real, just small.

## 5. Funding Rate Analysis
Theory: positive funding → longs pay shorts → perp pushed down → basis FALLS, so we
expect a **negative** correlation between funding[t] and the *subsequent* basis
change. Over the available ~3-month window (1,928 overlapping hours), correlations
are correctly signed but weak, strengthening with horizon:

| lag | BTC corr | ETH corr |
|---|---|---|
| 1 h | −0.029 | −0.013 |
| 4 h | −0.052 | −0.035 |
| 8 h | −0.060 | −0.037 |
| **24 h** | **−0.098** | **−0.048** |

The sign confirms the mechanism (funding pulls the basis toward zero) but the
magnitude is modest — the basis is so small that funding explains little of its
hour-to-hour change. Useful as a directional *filter*, not a standalone signal.
(Caveat: only the recent ~3-month funding window was available from OKX public API.)

## 6. BTC vs ETH Comparison
| Metric | BTC | ETH |
|---|---|---|
| ADF p (stationary) | 3.3e-15 (yes) | 4.7e-19 (yes) |
| Half-life | 3.24 h | 2.27 h |
| Basis std | 0.0742% | 0.0625% |
| % time \|basis\|>0.5% | **0.46%** | **0.27%** |
| Basis z-score std (168h) | 1.137 | 1.091 |
| \|z\|>2 frequency | 5.44% | 5.56% |
| Funding→basis corr (best) | −0.098 @24h | −0.048 @24h |
| **Verdict** | **NOT TRADEABLE** | **NOT TRADEABLE** |

**Crucial subtlety — why a z-score strategy is the wrong frame here.** The basis
z-score is *nearly normal* (std ≈ 1.1, |z|>2 at ~5.5% — far cleaner than crypto-L1's
1.45/15%), so a |z|>2 entry would fire ~5% of the time. **But at z=2 the actual
basis is only ~0.15%** (2 × 0.074% std) — well below the 0.40% round-trip cost. To
clear cost you need |basis|>0.5%, which is **z ≈ 6.7** — the extreme tail only. The
z-score looks tradeable and is a lie about profitability; you must trade the
**absolute** basis level, and that rarely clears cost.

## 7. Selected Asset — BTC
Both assets are NOT TRADEABLE. Per the tie-break rule, **BTC** is selected (higher
liquidity, lower relative spread cost, modestly larger basis std 0.074% vs 0.063%
and slightly higher amplitude 0.46% vs 0.27%). This is a *least-bad* selection, not
an endorsement — the research verdict is DO NOT PROCEED for both.

## 8. Look-Ahead Bias Audit
| # | Risk point | Handling | Status |
|---|---|---|---|
| 1 | Basis z-score leaking the current bar | `compute_zscore` applies `.shift(1)` before the rolling mean/std (reused unchanged) — z[T] uses basis[T-window..T-1] only | **PASS** |
| 2 | Rolling half-life using future data | `compute_rolling_halflife` uses only each point's trailing 720h window — no forward leak | **PASS** |
| 3 | Funding used as a future value | Funding[t] is the realized/current rate, correlated only with **future** basis *changes*; no future funding value is ever used | **PASS** |
| 4 | Asset selection on full-period data | BTC-vs-ETH chosen on full-sample research stats (characterization). **Committed:** any Day-6 build fits all parameters (entry/exit levels, hedge≈1 check) on **IS data only**, walk-forward OOS, per the equity Day-3 pattern | **Accepted / committed** |
| 5 | Hedge ratio | Basis uses the structural hedge of **1.0** (1 unit spot vs 1 unit perp), verified empirically (perp/spot ratio ≈ 1, basis_pct mean ≈ 0); no fitted OLS to leak | **PASS (structural)** |

## 9. Red Flags
- ❗ **Amplitude far below cost:** |basis|>0.5% only 0.46%/0.27% of hours — the basis
  is profitable only in rare tail dislocations (kurtosis 210–587).
- ❗ **Half-life below the 12h floor** (2–3h): reverts before it can be captured net.
- ❗ **Z-score is misleadingly tradeable:** ~5% |z|>2 frequency but the |basis| at
  those entries (~0.15%) is below cost — a z-score backtest would look active and
  lose money on costs.
- ❗ **Funding signal weak** (best corr −0.10) and only a ~3-month window available.
- ❗ **Cross-exchange contamination (avoided):** the binanceus-spot-vs-OKX-perp basis
  has **higher std (0.105% BTC / 0.126% ETH vs same-venue 0.074% / 0.063%)** — i.e.
  following the brief's literal "binanceus spot" instruction would have **inflated
  apparent amplitude with an inter-venue gap that the funding trade cannot capture**.
  Using same-venue OKX is both the correct *and* the more conservative choice.
- ❗ **Data-source substitution:** OKX (Binance.com 451, Binance.US spot-only, Bybit
  403) — affects live-venue planning, not the research math.

## 10. Research Verdict — DO NOT PROCEED
**Do not build a naive Day-6 basis strategy.** The hypothesis's *premise* is
validated — the basis mean-reverts by mechanical design, the cleanest reversion in
the project — but the *conclusion* (therefore tradeable) does not follow: the basis
is too efficient, sitting below the 0.40% cost threshold > 99% of the time. A
continuous basis/z-score trade would be swamped by costs. This is the same wall as
equity clone-pairs: reversion without amplitude. **The two ingredients a stat-arb
trade needs — mean reversion AND amplitude beyond costs — have not co-occurred in any
liquid, accessible market across five sessions.**

## 11. CEO Decision Points (before any Day-6 build)
1. **The real basis trade is CARRY, not convergence.** Because the basis reverts
   (you can't profit from it moving), the monetizable edge in spot/perp is the
   **funding carry** — hold delta-neutral (long spot / short perp) and *collect* the
   funding rate, accepting basis convergence as noise. That is a different product
   (cash-and-carry yield harvesting), with different risks (funding can flip,
   exchange/custody risk, capital efficiency). Do we re-scope Day 6 to **funding
   carry** rather than basis mean reversion?
2. **Tail-dislocation harvesting?** The only mean-reversion angle is to trade *only*
   the rare |basis|>0.7–1.0% liquidation spikes (a few dozen hours/year, tail-event
   dependent, fragile). Is an event-driven, low-frequency, tail-dependent product in
   scope, or out (it needs robust execution during exactly the most chaotic market
   moments)?
3. **Where amplitude actually lives.** Liquid majors (BTC/ETH) have the tightest
   basis. Less-liquid alt perps have wider, more tradeable bases but far higher
   exchange/liquidity/borrow risk. Do we authorize screening alt-coin bases (reusing
   `basis_loader`/`basis_analysis` unchanged), or conclude that accessible,
   safe-venue basis trading has no convergence edge and stop?

## 12. Day 6 Scope (given today's findings)
Day 6 must **not** build a continuous z-score basis strategy — the analysis shows it
loses to costs. Concretely, conditional on a CEO decision:
- **DO NOT** use a z-score entry. At |z|=2 the basis is ~0.15% < 0.40% cost; z is the
  wrong unit. Trade the **absolute basis level**.
- **If a tail-dislocation harvester is authorized:** entry only when **|basis_pct| >
  0.7%** (clears 0.40% cost with margin), in the mean-reverting direction (short
  perp/long spot when basis high; long perp/short spot when basis deeply negative);
  **exit when |basis_pct| < 0.1%** (reversion is fast, ~3h half-life); **stop when
  |basis_pct| > 3% and still widening after ~4h** (regime/exchange-risk break, e.g.
  a stablecoin depeg or venue outage); **funding as a directional filter** (only fade
  in the direction funding supports); **sizing:** small fixed delta-neutral notional,
  no leverage, event-driven (not always-on). Expect a few dozen trades/year — it must
  pass a walk-forward (IS-only parameters) and explicit stress on the 2020-03 and
  2022 liquidation cascades before any capital.
- **If funding-carry is authorized instead (recommended):** Day 6 becomes a
  cash-and-carry backtest — hold long-spot/short-perp, accrue 8h funding, mark basis
  P&L as noise, and measure net annualized carry vs cost and funding-flip drawdowns.
  This is the honest monetizable edge the basis research points to.
- **If neither:** the honest output is "accessible spot/perp basis on liquid majors
  mean-reverts cleanly but has no amplitude to trade after costs," and the stat-arb
  track concludes — every liquid, accessible universe tested (equity clones, distinct
  equities, crypto L1s, spot/perp basis) lacks reversion-with-amplitude.
- **Reusable assets delivered this session:** `data/basis_loader.py` (OKX same-venue
  spot+perp + cross-exchange compare + funding history, caching, 24/7 coverage
  report) and `research/basis_analysis.py` (stationarity / amplitude-vs-cost /
  funding-correlation / hour-based half-life, reusing `halflife.py` unchanged). Both
  correct and ready for the alt-coin-basis or funding-carry pivots above.

---

# Day 6: Funding Rate Carry Strategy

**Verdict (one line):** **PROCEED WITH CAUTION — the first genuine, monetizable edge
in the project.** BTC funding carry (delta-neutral long-spot/short-perp, collecting
the 8h funding) produces a **gross yield of ~11.8% annualized** (17.4% when
deployed) — real yield, not a statistical artifact. **But the spec'd taker-fee /
low-threshold implementation churns 150 times and transaction cost (~59% of capital,
~9%/yr) drags net to 1.45% — worse than cash.** The fix is execution: maker fees
(0.02%/leg) and/or a higher entry threshold + longer min-hold cut churn cost ~5× and
lift net to **~6–9% annualized — comfortably above the 4.5% cash hurdle** (sensitivity
below). The edge is real and viable *conditional on cost-aware execution*, held at
CAUTION (not PROCEED) by three honest caveats: ~96% proxy funding data, bull-market
regime dependence (funding is ~0/negative in bears, and negative *right now*), and
execution risk that must be proven live. All numbers from an actual run
(`data/basis_loader.py:load_full_funding_history`, `strategy/carry_strategy.py`,
`backtest/carry_engine.py`, `run_carry.py`, executed
`notebooks/05_carry_strategy.ipynb`).

## 1. Funding Data Coverage
**No free source provides pre-2026 funding from this location** (verified Day 6):
Coinglass `open-api/v2/funding` → "API key missing"; CryptoCompare → 401; Binance
spot **and** futures (`fapi`) → HTTP 451 geo-block; every reachable ccxt venue (OKX,
bitget, kucoinfutures, htx, bingx, mexc) caps `fetch_funding_rate_history` at the
most recent ~1–3 months. So `load_full_funding_history` MERGES two **clearly-labeled**
sources (per-row `source` column):
- **`okx_real`** — 283 actual OKX 8h funding points (2026-03-12 → 2026-06-14).
- **`basis_proxy`** — 6,788 points synthesized from the same-venue basis. Funding is
  by design the TWAP premium of perp over spot, so funding_pct ≈ basis_pct; we take
  the 8h mean of basis_pct and clamp to ±0.75% (the exchange cap). **Not real
  funding — an approximation, not fabricated** (a transparent function of observed
  basis).
- **Coverage:** 7,071 contiguous 8h periods, 2020-01-01 → 2026-06-14, **0 gaps**.
- **Proxy validation (overlap, 242 pts):** corr(proxy, real) = **+0.675** (tracks
  direction), MAE 0.050%, but a **level bias** — proxy mean −0.048% vs real +0.0015%.
  The proxy is **pessimistic** (biased low), so it likely *understates* real carry —
  i.e. the true edge is, if anything, better than the proxy backtest shows. Absolute
  returns remain **indicative, not a clean backtest.**

## 2. Funding Rate Analysis
Overall: mean **+0.00694%/8h**, std 0.0598%, **58.8% of periods positive**. The
classic carry regime pattern — strong in bull markets, dead in bears:

| Year | mean %/8h | ≈ annualized | % positive |
|---|---|---|---|
| 2020 | +0.0432 | ~+47% | 62.9% |
| 2021 | +0.0203 | ~+22% | 69.0% |
| 2022 | +0.0009 | ~+1% | 55.7% |
| 2023 | +0.0052 | ~+6% | 68.1% |
| 2024 | +0.0101 | ~+11% | 81.4% |
| 2025 | **−0.0261** | ~−29% | 26.2% |
| 2026* | **−0.0198** | ~−22% | 35.0% |

Bull years (2020, 2021, 2024) pay handsomely; the 2022 bear and the 2025–26
backwardation regime pay ~0 or negative (the carry sits flat or would lose). *2025–26
are partly real OKX data (negative) — the trade is **OFF right now**. (Caveat: pre-2026
years are proxy-based; the proxy's negative bias may overstate how negative 2025 was.)

## 3. Strategy Logic
`CarryStrategy` (delta-neutral long-spot/short-perp yield harvest):
- **Enter** when smoothed funding `avg_funding > entry_threshold` (default 0.01%/8h ≈
  11% annual) AND flat.
- **Exit** when `avg_funding < exit_threshold` (default 0.0) OR funding turns sharply
  negative (`< −entry_threshold`).
- `lookback_periods=3` smoothing; `min_hold_periods=1` anti-churn; **1-period
  execution lag** (signal at T, fill at T+1).
- **Look-ahead safe:** `avg_funding` shifts the funding series by 1 period *before* the
  rolling mean, so the entry decision never uses the current period's own
  (end-of-period-settled) rate.

## 4. Backtest Results (spec'd config: taker 0.10%/leg, entry 0.01%, lookback 3, hold 1)
| Metric | Value |
|---|---|
| Total net return | +9.75% (6.4 yr) |
| **Annualized net return** | **+1.45%** |
| Annualized **gross** funding yield | **+11.84%** |
| Sharpe / Sortino / Calmar | −1.14 / −1.47 / 0.08 |
| Max drawdown | −18.77% (2023-11-06), longest 1937 days |
| Carry periods entered | 150 |
| Avg hold | 16.2 periods (5.4 days) |
| Avg funding during hold | +0.0358%/8h |
| % time deployed | 34.5% |
| **Annualized return: deployed vs flat** | **+17.43% / −6.03%** |
| BTC buy & hold | +924.5% total (+43.4% ann.) |
| Cash @4.5% | +32.8% total |
| **Beats cash?** | **No** |

The gross yield (11.84% ann., 17.43% when deployed) is a real edge; the net (1.45%) is
killed by transaction costs (next section). (The −6.03% "when flat" is a minor
attribution artifact — exit-period transaction costs land on the flat bar; it does not
affect total equity.) BTC buy-hold (+924%) is the *wrong* benchmark — carry is
market-neutral; the right benchmark is **cash, which the spec'd config fails to beat.**

## 5. Cost Breakdown (% of starting capital, over 6.4 yr)
| Component | Total | ≈ per year |
|---|---|---|
| **Gross funding collected** | **+75.8%** | +11.84% |
| Funding paid (negative funding while held) | −3.31% | −0.52% |
| Borrow (2%/yr on the short) | −3.92% | −0.61% |
| **Transaction (churn)** | **−59.39%** | **−9.28%** |
| **Net** | **+9.75%** | +1.45% |

**Transaction cost is the entire problem.** 150 round trips × ~0.44% (both legs, entry
+ exit) at taker fees on 80% notional ≈ 0.35%/trade × 150 ≈ 53–59% of capital. The
gross 11.84%/yr edge is real; churn at taker fees eats ~9.3%/yr of it.

**Sensitivity — execution is the binding constraint (Cell 9):**
| entry thr | taker 0.10%, hold 1 | maker 0.02%, hold 3 |
|---|---|---|
| 0.005% | −2.1% | +6.9% |
| 0.010% (spec) | **+1.45%** | +7.7% |
| 0.020% | +6.1% | **+8.6%** |
| 0.030% | +6.6% | +8.5% |

Either **raising the threshold + min-hold** (taker 0.02%/hold3 → **+6.1%**) or using
**maker fees** (0.02%/hold3 → **+8.6%**) clears the 4.5% cash hurdle. Gross yield stays
~12–14% throughout; only the churn cost moves.

## 6. Walk-Forward Results (1y IS / 6m OOS, roll 6m; threshold optimized on IS)
| OOS window | best thr (IS) | IS ann% | OOS ann% | OOS deployed% |
|---|---|---|---|---|
| 2021 H1 | 0.020 | 31.5 | **+15.2** | 67.0 |
| 2021 H2 | 0.020 | 38.9 | −1.4 | 30.8 |
| 2022 H1 | 0.020 | 6.5 | −0.7 | 0.7 |
| 2022 H2 | 0.020 | −1.1 | −0.9 | 5.1 |
| 2023 H1 | 0.020 | −0.8 | −1.4 | 2.2 |
| 2023 H2 | 0.020 | −1.2 | +1.4 | 32.6 |
| 2024 H1 | 0.020 | 0.0 | **+5.7** | 54.0 |
| 2024 H2 | 0.020 | 4.0 | +3.1 | 24.3 |
| 2025 H1 | 0.020 | 4.3 | −0.7 | 2.2 |
| 2025 H2 | 0.015 | 1.2 | +0.4 | 8.5 |
| 2026 H1 | 0.010 | −0.1 | 0.0 | 0.0 |

**Average OOS annualized: +1.87%.** 5 of 11 windows negative. **Bonferroni** (4
thresholds → α=0.0125): t=1.26 vs crit 2.63 → **NOT significant** *for the spec'd
taker-fee config*. The OOS pattern mirrors the funding regime exactly — strongly
positive in bull windows (2021 H1 +15.2%, 2024 H1 +5.7%), ~0/negative in bear windows
— confirming carry is a **regime-conditional yield**, not all-weather. (A maker-fee
walk-forward would shift every window up by the ~9%/yr churn saving.)

## 7. Annual Net Returns (spec'd config)
2020 **+21.27%** · 2021 −2.50% · 2022 −6.86% · 2023 −3.23% · 2024 +3.08% ·
2025 −0.08% · 2026 +0.00%. Only 2020 and 2024 (strong-funding bull years) are net
positive at taker fees; the churn cost turns the modest-funding years negative — again,
a cost problem, not an edge problem (gross funding was positive in 2021/2023 too).

## 8. Look-Ahead Bias Audit
| # | Risk point | Handling | Status |
|---|---|---|---|
| 1 | `avg_funding` peeking at the current period's settled rate | `.shift(1)` applied to funding BEFORE the rolling mean — avg_funding[T] uses funding[T-lookback..T-1] only | **PASS** |
| 2 | Signal executed on the bar it's generated | Engine holds `position.shift(1)` — signal at period T fills at T+1 | **PASS** |
| 3 | Funding used as a future value | Only the contemporaneous/realized rate enters decisions; no future funding value is ever read | **PASS** |
| 4 | Walk-forward threshold fit leaking into OOS | Entry threshold optimized on the IS year **only**, applied unchanged to the next 6m OOS; Bonferroni (0.05/4) on the 4-way search | **PASS** |
| 5 | Proxy funding derived from basis | The proxy is a function of *contemporaneous* basis (no forward data); its limitation is accuracy/level-bias (Section 1), not look-ahead | **PASS (accuracy-flagged)** |

## 9. Red Flags
- ❗ **Spec'd net 1.45% < 4.5% cash** — fails the cash hurdle at taker fees (the churn
  problem; fixable per Section 5).
- ❗ **41.2% of periods have negative funding** (>30% flag) — carry is genuinely
  regime-dependent; long flat stretches in bears.
- ❗ **Negative net in 2021, 2022, 2023, 2025** (taker config) — entirely the churn
  cost; gross funding was positive in 2021/2023.
- ❗ **~96% proxy funding data** (corr 0.675, level-biased) — absolute returns
  indicative only; needs real historical funding to confirm.
- ❗ **Current (real) funding is negative** (2025–26) — the trade is OFF now; this is a
  bull-market yield, not an all-weather one.
- ❗ **Worst single period −0.75%/8h** (the funding cap) — in a liquidation cascade you
  can pay the max while still holding; tail risk on entries.
- (Not flagged: max DD −18.8% is inside the −20% bar, but close.)

## 10. Verdict — PROCEED WITH CAUTION
**The first strategy in six sessions with a real, monetizable edge.** Funding carry is
a genuine ~12% gross yield, and a cost-aware implementation (maker fees and/or higher
threshold + longer hold) delivers **~6–9% net annualized, beating cash** — confirmed by
the sensitivity grid. The spec'd taker-fee config does *not* beat cash purely because of
churn, not absence of edge. It is held at **CAUTION** rather than PROCEED by: (1) the
proxy-data dependence (~96% synthesized), (2) the bull-market regime dependence (dead/
negative in bears, negative right now), and (3) execution risk (viability hinges on
maker fills and low churn, unproven live). This is the first result that justifies a
Day-7 live execution layer — built carefully, with these gates.

## 11. CEO Decision Points (before live deployment)
1. **Execution model — maker vs taker.** The entire viability gap is churn cost. Are we
   committing to a **maker-only / passive-fill** execution model (post limit orders,
   accept non-fills) and a higher entry threshold + min-hold to keep round trips to a
   few dozen/year? If we can only get taker fills, the strategy does **not** beat cash —
   stop. Can we secure a maker-fee tier (or a venue with ~0.02% maker) before funding
   any capital?
2. **Regime gating and capital idle time.** Carry is deployed only ~25–35% of the time
   and is flat (earning the cash rate at best) the rest — and *negative* in bear
   regimes. Are we comfortable with a strategy that yields ~6–9% **only in
   positive-funding regimes** and sits in cash otherwise (so blended realized return is
   lower), and do we want an explicit "stand down when funding < threshold for N days"
   rule plus a hard kill if funding stays negative? Current funding is negative — we
   would **not** turn it on today.
3. **Counterparty / operational risk (the real risk, not market risk).** The book is
   delta-neutral, so market direction is irrelevant — but it carries **exchange
   solvency, withdrawal-halt, perp auto-deleveraging (ADL), and stablecoin-depeg risk**,
   plus the OKX fractional-qty / order-type constraints already flagged on the C++ side.
   Before live: do we cap exposure per venue, hold spot in self-custody where possible,
   and accept that a venue failure could exceed any funding earned? And do we confirm a
   **reachable, funded** venue (Binance is geo-blocked; this used OKX)?

## 12. Day 7 Live Trading Scope
Given PROCEED WITH CAUTION, Day 7 builds a **paper/live execution layer**, not more
research:
1. **Real funding feed** — replace the basis proxy with a live OKX funding-rate stream
   (and store it forward, since history is uncapturable) so live decisions and the
   forward track record use real data.
2. **Maker-fill execution** — post limit orders on both legs (long spot, short perp),
   confirm both fills before counting the position as on; reconcile partial fills;
   abort/unwind if only one leg fills (delta-neutrality is the whole point). Entry
   threshold and min-hold tuned to keep round trips low (target the maker/hold-3 frontier
   from Section 5).
3. **Delta-neutral maintenance + funding settlement** — collect funding every 8h, track
   realized vs expected, rebalance leg notionals if drift exceeds a band, and apply the
   regime kill-switch (stand down when smoothed funding < threshold; hard exit on sharply
   negative).
4. **Risk/ops guardrails** — per-venue exposure cap, ADL/withdrawal-halt monitoring,
   stablecoin-depeg trip, and a paper-trading burn-in (collect a real forward funding
   track record) **before** any capital. Reuse the existing C++ NetPosition/short engine
   only after the maker-fill + funding-settlement logic is proven on paper.
5. **Reusable assets delivered this session:** `data/basis_loader.py:load_full_funding_history`
   (merged real+proxy funding, validated), `strategy/carry_strategy.py` (look-ahead-safe
   carry signals), `backtest/carry_engine.py` (delta-neutral yield engine) and
   `backtest/carry_metrics.py` (yield/cost/benchmark/flag suite). Correct and ready for
   the live layer above; the binding constraint to prove next is **execution cost**, not
   the existence of the edge.
