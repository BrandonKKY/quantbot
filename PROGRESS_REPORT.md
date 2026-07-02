# Universe Expansion — Progress Report

**Date:** 2026-06-13
**Objective:** Expand the trading universe from 4 ETFs to a diversified ~25-symbol
sector/factor universe and test whether the added cross-sectional dispersion
lifts **walk-forward per-trade Sharpe above 0.50** (honest 4-ETF baseline: 0.46).
**Headline verdict:** **REJECTED.** Expansion did not lift per-trade Sharpe — it
*lowered* it (WF 0.47 rotation / 0.37 trend, vs 0.60 baseline) while roughly
**doubling drawdown (40% vs 23%)** and losing money in all three crisis
sub-periods. No "Variant E" survives. The engineering tasks (deque, momentum
cache, concentration guard, exposed risk knobs) all landed and both regression
gates stayed bit-exact.

> Spec note resolved up front: `config.json`/Variant H is `entry_mode: trend`
> (each ETF traded independently — *no* cross-sectional ranking, *no* momentum
> loop). The dispersion hypothesis only has teeth in `entry_mode: rotation`
> (top-N ranking), which is also where the Task-3 momentum loop lives. So the
> primary test is **rotation top-6**; the literal "Variant H params" (trend) is
> reported as a secondary reading. Both fail.

---

## 1. Universe Construction

**Rules:** inception ≤ 2005-01-01 AND 60-day avg dollar volume > $500M. Strict
application → **20 included, 6 excluded.**

### Included (20)
| Symbol | Class | Inception | ADV60 ($M) |
|---|---|---|---|
| XLK | Equity sector | 1998-12-22 | 2,212 |
| XLV | Equity sector | 1998-12-22 | 1,614 |
| XLF | Equity sector | 1998-12-22 | 2,034 |
| XLY | Equity sector | 1998-12-22 | 985 |
| XLP | Equity sector | 1998-12-22 | 1,110 |
| XLE | Equity sector | 1998-12-22 | 2,637 |
| XLI | Equity sector | 1998-12-22 | 1,651 |
| XLB | Equity sector | 1998-12-22 | 622 |
| XLU | Equity sector | 1998-12-22 | 992 |
| SPY | Equity broad | 1993-01-29 | 44,594 |
| QQQ | Equity broad | 1999-03-10 | 31,391 |
| IWM | Equity broad | 2000-05-26 | 8,829 |
| MDY | Equity broad | 1995-05-04 | 515 |
| IJH | Equity broad | 2000-05-26 | 688 |
| EFA | International | 2001-08-27 | 1,721 |
| EEM | International | 2003-04-14 | 2,057 |
| GLD | Alternatives | 2004-11-18 | 3,890 |
| TLT | Alternatives | 2002-07-30 | 2,381 |
| IEF | Alternatives | 2002-07-30 | 859 |
| LQD | Alternatives | 2002-07-30 | 3,387 |

### Excluded (6)
| Symbol | Reason |
|---|---|
| XLRE | Inception 2015-10 — GICS real-estate sector didn't exist before 2015 |
| XLC | Inception 2018-06 — GICS comm-services sector didn't exist before 2018 |
| VEU | Inception 2007-03 — fails ≤2005 |
| HYG | Inception 2007-04 — fails ≤2005 |
| SLV | Inception 2006-04 — fails ≤2005 (by ~16 months) |
| IWB | 60-day ADV $462M — fails >$500M (also redundant with SPY large-cap) |

Final count 20 is one below the soft 22 floor; per the explicit "do not pad"
instruction, borderline fails were **not** added back. **No data gaps > 5
consecutive trading days** were found in any included symbol (all are continuous
daily ETF series). All series spot-checked (first/last bar sensible). The 20
symbols are listed in `config.json` under `universe_expanded` (the original
4-symbol `symbols` key is unchanged).

**Data note:** caches (`.bars`) were **not** regenerated — the backtester reads
these CSVs via its documented fallback path, and running `cachegen` would
overwrite `data_cache/universe_100.txt`, which anchors the separate $490B
rotation gate. 20 CSVs load once into shared `PreparedData` (one-time, fast).

---

## 2. Performance Fix

- **Deque fix:** `m_volEquitySeries` changed `std::vector` → `std::deque`; the
  daily `erase(begin())` (O(N) shift) is now `pop_front()` (O(1)). Active only
  under vol-targeting (off here), so behavior is unchanged.
- **Momentum cache:** `MomentumCache` per symbol stores the last score keyed on
  the newest bar's timestamp; recompute only when the bar changes. **Note on
  the premise:** the momentum *score* was already O(1) (two array lookups, not a
  window loop) — the genuine O(window·symbols) cost in `rotationTick` is the
  ADX/ATR/R² recompute. The cache therefore helps the **live** path (≈26 intraday
  polls per daily bar reuse one score) and is **inert in the backtest** (each
  tick is a new bar → it recomputes to byte-identical values).
- **Assert behavior:** in debug builds (`NDEBUG` unset — this build), the
  cache-reuse branch re-derives the score and asserts it matches within 1e-9.
  Because the backtest never hits the reuse branch (new bar each tick), the
  assert is dormant there; it guards the live reuse path. Net: **both gates
  stayed bit-exact**, proving the optimizations changed no result.

---

## 3. Regression Gate — PASS (exact)

| Gate | Expected | Got |
|---|---|---|
| Trend 4-symbol final equity | 471,874.87 | **471,874.87** ✓ |
| Trend 4-symbol trades | 328 | **328** ✓ |
| Rotation universe_100 final | 490,511,624,146.48 | **490,511,624,146.48** ✓ |
| Rotation universe_100 trades | 1,257 | **1,257** ✓ |
| indverify / parttest / shorttest | pass | **all pass** ✓ |

---

## 4. Backtest Results (Steps A–E)

### Full-history single run (Step B) — 1993→2026
| Config | Final equity | Total ret | Sharpe (bar) | Sharpe (trade) | Max DD | Trades | PF |
|---|---|---|---|---|---|---|---|
| **Baseline Variant H** (4-sym trend) | 471,874.87 | +371.9% | 0.59 | **0.46** | 20.18% | 328 | 1.95 |
| Expanded **TREND** (20-sym) | — | **−1.25%** | 0.03 | −0.08 | 26.27% | 128 | 0.99 |
| Expanded **ROTATION** top-6 (20-sym) | 571,370.37 | +471.4% | 0.49 | **0.24** | 24.33% | 684 | 1.86 |

→ Expanded TREND **tripped the 25% drawdown breaker in 2002** (run terminated,
shown 1993–2002). Expanded ROTATION completed but its per-trade Sharpe (0.24) is
**half the baseline** despite a higher headline return — more trades, more
whipsaw, deeper drawdown.

### Walk-forward 5y IS / 1y OOS (Step C) — 28 OOS blocks, 1999→2026
| Config | WF Sharpe (bar) | WF Sharpe (trade) | Mean per-window trdSh | WF CAGR | WF Max DD | Loss windows | Breaker windows |
|---|---|---|---|---|---|---|---|
| **Baseline Variant H** | **0.63** | **0.60** | 0.48 | 5.60% | **22.63%** | 6/28 | 0 |
| Expanded ROTATION top-6 | 0.37 | 0.47 | 0.48 | 4.49% | **40.22%** | 7/28 | **2** (2000, 2010) |
| Expanded TREND | 0.35 | 0.37 | 0.40 | 3.20% | 35.02% | 6/28 | (per-block) |

**Per-window per-trade Sharpe (expanded rotation), selected:** 2000 −0.23 [breaker],
2001 −0.32, 2002 −0.03, 2008 −0.55, 2010 −1.19 [breaker], 2015 −0.16, 2018 −0.41;
strong years 2003 0.90, 2013 0.95, 2020 1.12. The 2026 block reads 4.08 — an
annualization artifact of a **2-trade, 5-month stub** (ignore). The mean of
per-window per-trade Sharpe (0.48) is inflated by these tiny-sample tails; the
stitched figure (0.47) and the bar-level (0.37) / 40% drawdown are the true read.

→ **The target (OOS per-trade Sharpe > 0.50) is missed: 0.47 rotation, 0.37
trend — both below the 0.46 baseline equivalent of 0.60.** Drawdown nearly
doubled. Two OOS years were breaker-killed.

### Parameter sweep (Step D) — 61 variants, in-sample, Bonferroni
- Bonferroni hurdle t > 3.17 (N=61). **Only 1/61 clears it** (topN=6/mom=244d/dailyAbs=N,
  t=3.3) — and its per-trade Sharpe is just **0.26**. **4/61 profitable; the rest
  BREAKER-KILLED** at the 25% limit. Base (top-6/252d) = bar 0.49 / per-trade 0.24,
  "naive only."
- **No Variant E:** nothing beats Variant H's 0.46 per-trade by >0.05 *and*
  passes Bonferroni *and* survives the breaker. The few high per-trade rows
  (≈0.45–0.72) are all breaker-killed small-N variants.

---

## 5. Stress Test Results (Step E)

Each window includes a warm-up lead so the crisis is actually traded; the crisis
drawdown is captured. **Expanded rotation is worse than baseline on every axis in
every crisis:**

| Crisis | Variant H (4-sym) | Expanded rotation (20-sym) |
|---|---|---|
| **Dot-com** (1999–2003) | **+9.80%**, DD 20.18%, trdSh **0.35** | −3.00%, DD 23.24%, trdSh −0.03 |
| **GFC** (2006-06→2009) | **+8.50%**, DD 16.64%, trdSh **0.28** | −6.28%, DD 19.05%, trdSh −0.18 |
| **Rate shock** (2021–2023) | −3.04%, DD 18.97%, trdSh −0.11 | −8.00%, DD 19.26%, trdSh −0.24 |

→ Variant H *made money* through dot-com and the GFC (defensive trend-following
sits out crashes); the expanded rotation *lost* money in all three. The
"diversification from more symbols" thesis fails exactly where it was supposed to
help — because long-only books de-risk into the same crises together.

---

## 6. Red Flags (honest accounting — multiple triggered)

| Red flag | Status |
|---|---|
| OOS per-trade Sharpe < 0.40 | Not at the stitched level (0.47), but trend WF is 0.37 ⚠️ |
| Max drawdown > 35% in a full-period run | **TRIGGERED** — rotation WF 40.22%; trend WF 35.02% |
| Expanded TREND tripped the breaker (full run) | **TRIGGERED** — terminated 2002 |
| ≥2 breaker-killed OOS windows | **TRIGGERED** — rotation 2000 & 2010 |
| Concentration > 40% on > 20% of book-days | **TRIGGERED** — 93.4% of book-days (top-6 piles into the EQUITY_SECTOR bucket) |
| Per-trade target 0.50 met | **MISSED** — 0.47 rotation, 0.37 trend |
| < 50 trades / insufficient sample | Not triggered (807 WF trades) |
| Regression gate broken | Not triggered — both gates exact |

---

## 7. Verdict

**Expanding the universe did NOT lift per-trade Sharpe above 0.50, and there is
no Variant E worth naming.** Walk-forward per-trade Sharpe fell to 0.47 (rotation)
/ 0.37 (trend) from the 0.60 baseline equivalent; full-period per-trade dropped
to 0.24; drawdown nearly doubled to 40%; and the strategy lost money in all three
historical crises while the 4-ETF baseline made money in two of them. This is the
**fifth** consecutive alpha extension to pass engineering and fail walk-forward,
and it fails for the now-familiar structural reason: a long-only book cannot turn
cross-sectional breadth into crisis diversification — in a real risk-off event
every sleeve falls together, so more symbols add whipsaw, stop-out churn, and
sector concentration (93% of days) rather than smoother returns. The added
dispersion helped the *headline return* (+471% vs +372%) but not *risk-adjusted
quality*, which is the only thing that matters.

---

## 8. CEO Decision Points

1. **Deploy the expanded universe?** No. It is strictly worse risk-adjusted than
   the 4-ETF Variant H, with double the drawdown and crisis losses. Keep Variant H.
2. **Is per-trade Sharpe > 0.50 reachable at all on long-only ETF trend/momentum?**
   Five sessions of extensions (vol-target, covered calls, managed futures, regime
   ML, universe expansion) all say no. The honest ceiling on this box is ≈0.46–0.60
   per-trade at ~20% drawdown. Decide whether that ceiling is acceptable as the
   product.
3. **If 0.50+ is required, do we change the *opportunity set* rather than the
   universe size?** The one genuinely untested frontier is **market-neutral**
   (cointegrated pairs / stat-arb on the proven NetPosition engine), where
   shorting cancels the market drift that defeats every long-only extension.

---

## 9. Recommended Next Steps

1. **Stop adding long-only complexity.** The marginal experiments are exhausted;
   each adds engineering surface without lifting the clean-OOS number.
2. **Accept Variant H as the product and paper-trade it** (the stated goal:
   low-maintenance, modest gains, ~6%/yr at ~20% DD) — or
3. **Build the market-neutral pairs sleeve** as the next real experiment: select
   cointegrated ETF pairs (e.g. IJH/MDY, EFA/VEU, LQD/HYG), trade the spread
   long/short on the NetPosition engine, and put it through this exact
   walk-forward + stress gauntlet. This is the only path that structurally
   escapes the "everything de-risks together" wall.
4. **Operational:** two `quantbot.exe` paper instances are still running
   (PIDs 21824, 68524) — resolve the duplicate before any live funding.

---

## Build & Test Status
- Both regression gates **bit-exact** (471,874.87/328 ; 490,511,624,146.48/1257).
- `indverify` / `parttest` / `shorttest`: **all pass.**
- Engineering deliverables (deque, momentum cache + assert, concentration guard,
  `max_position_pct_of_equity`, `--from/--to`, per-window WF per-trade Sharpe,
  widened rotation sweep range) all landed; gates preserved throughout.

---

## Session: GitHub Polish

Documentation-only pass to make the repository recruiter-ready. **No `.cpp`,
`.hpp`, `CMakeLists.txt`, or `config.json` logic was changed.**

### 1. Files created / modified
- **README.md** — overwritten with a recruiter-facing README: header + badges,
  what-it-is, ASCII architecture diagram (labelled arrows), key technical
  features, an honest 5-experiment results table, the Variant H config card,
  full project structure, build/run steps (PowerShell + `_build.bat`), the
  three safety layers, honest limitations, MIT license.
- **RESEARCH_LOG.md** — new. ~800-word narrative memo: one paragraph per
  experiment (vol-targeting, covered calls, managed futures, ML regime,
  universe expansion) + "What the Pattern Tells Us" (the long-only ceiling and
  why market-neutral is the structural escape).
- **CONTRIBUTING.md** — new. Verification suite, the bit-exact regression-gate
  merge blocker, the PowerShell build requirement, and the OOS research-hygiene
  rule.
- **.gitignore** — rewritten. The previous file ignored `data/` (which would
  have excluded the entire research dataset); the new one tracks `data/*.csv`,
  `config.json`, and `universe_100.txt` while ignoring build artifacts,
  `*.bars` caches, credentials, logs, `KILL_SWITCH`, `*.zip`, and the stray
  OpenSSL installer.
- **PROGRESS_REPORT.md** — this section appended (history preserved).

Note: README/RESEARCH_LOG source the three pre-regime experiments' figures from
the project memory + prior reports, because this `PROGRESS_REPORT.md` currently
holds only the latest (universe-expansion) session — earlier sessions overwrote
it. The earlier figures were reported on their actual verdict metric (bar-level
Sharpe / correlation / net-alpha), since per-trade Sharpe did not exist yet; no
numbers were invented.

### 2. Notes for the next session (stat-arb build)
- The recommended next experiment is a **market-neutral pairs / stat-arb**
  sleeve — the one direction with a structural reason to beat the long-only
  ceiling (the short leg cancels market drift). The `shorttest`-proven
  NetPosition engine already supports long/short/flip; candidate cointegrated
  ETF pairs to screen: IJH/MDY, EFA/VEU, LQD/HYG, SPY/IWB.
- It must clear the **same gauntlet**: bit-exact gate when flagged off,
  walk-forward OOS, Bonferroni-corrected sweep, holdout for any fitted spread
  parameters. Before any *live* short, two pieces are still unbuilt: RiskDaemon
  short-awareness (buy-stop re-bracket above entry) and an Alpaca easy-to-borrow
  check.

### 3. Should be fixed before the repo goes public (flagged, not fixed)
- **Stray binary blobs in the repo root:** `Win64OpenSSL_Light-4_0_1.exe`
  (an installer) and `backup_pre_refactor.zip` (a backup). Both are now in
  `.gitignore`, but if already committed they must be removed from history
  (`git rm --cached`, or `git filter-repo` if they were ever pushed).
- **Repo size:** ~180 CSVs in `data/` plus `data_h1/` and `data_h2/` split-half
  copies. Fine for research, heavy for a public clone — consider Git LFS, or
  pruning to the ~24 symbols actually referenced by the configs, or a
  `scripts/download_universe.ps1` "fetch data" step instead of committing it.
- **`config.json` should be double-checked** to confirm `api_key_id` /
  `api_secret_key` are still the literal placeholders (`"YOUR_ALPACA_KEY_ID"`)
  before the first push — never a real key.
- **Two `quantbot.exe` paper instances** were observed running during the build
  (PIDs 21824, 68524). Operational, not a repo issue, but two instances on one
  account can double-submit orders — resolve before any live funding.
- **`RUNBOOK.md` quotes older numbers** (e.g. "profit factor ~2.3, max drawdown
  ~6%") that predate the current Variant H figures (PF 1.95, DD 20.2%). Worth a
  consistency pass so the runbook and README agree before going public.
