# QuantBot Runbook — your operating manual

Current configuration: **swing trading, daily bars, long-only trend following**
on SPY / QQQ / IWM / GLD, risking 0.5% of equity per trade, max 25% of equity
per position. The bot checks the market every 15 minutes during trading hours
and idles when the market is closed.

---

## 1. One-time setup (do these once, in order)

### 1a. OpenSSL — ✅ already done on this machine (2026-06-09)

FireDaemon OpenSSL (a full package **with development headers**) is
installed and the build links against it; HTTPS connectivity to Alpaca is
verified. Nothing to do here.

For reference, on a fresh machine:

```powershell
winget install FireDaemon.OpenSSL
```

(Runtime-only "Light" OpenSSL packages are NOT sufficient — no headers/libs.)
Then rebuild inside a *Developer Command Prompt for VS* (or after
`vcvars64.bat`):

```powershell
Remove-Item -Recurse -Force build
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

Verify: `.\build\quantbot.exe` should log HTTP `401 unauthorized` errors
(it's reaching the API; the keys are placeholders). That's progress.

### 1b. Create the Alpaca paper account

1. Sign up free at <https://alpaca.markets> — no deposit needed for paper.
2. In the dashboard, switch to **Paper** (toggle in the top-left).
3. Generate an **API Key ID** and **Secret Key** for the paper account.

### 1c. Store the keys as environment variables (persistently)

```powershell
setx APCA_API_KEY_ID "PK....your key id...."
setx APCA_API_SECRET_KEY "....your secret...."
```

`setx` makes them permanent but only for **new** terminals — close and
reopen your terminal afterwards. Never paste real keys into `config.json`;
the env vars override it automatically.

### 1d. Keep the PC awake

Settings → System → Power → set "Make my device sleep" to **Never** when
plugged in (or run `powercfg /change standby-timeout-ac 0`). A sleeping PC
pauses the bot — open positions stay protected by their server-side bracket
orders, but no new decisions happen.

---

## 2. Before paper trading: refresh data and re-run the backtest

Historical data lives in `data/<SYMBOL>.csv` (already populated through
June 2026). To run the backtest:

```powershell
.\build\backtest.exe config.json --data data
```

Read three numbers: **total return**, **max drawdown**, **profit factor**
(>1 means winners outweigh losers). The current configuration's 33-year
result is the baseline your paper trading should resemble: profit factor
~2.3, max drawdown ~6%, modest but steady gains. If you ever change a
parameter, re-run this first — never test ideas with real-time money,
even paper.

---

## 3. Start paper trading

From the project root:

```powershell
.\build\quantbot.exe
```

Leave the window open; logs stream there and to `logs/quantbot_YYYY-MM-DD.log`.

**Auto-start at logon (optional, recommended):** Task Scheduler → Create
Basic Task → "QuantBot" → trigger *When I log on* → start a program →
browse to `scripts\start_bot.bat`. That script sets the right working
directory automatically.

**To stop it:** press `Ctrl+C` (graceful — positions stay open under
bracket protection). **To liquidate everything instantly:** create an empty
file named `KILL_SWITCH` in the project root:

```powershell
New-Item KILL_SWITCH
```

Within one tick everything is cancelled and sold. Delete the file before
restarting (the bot refuses to start while it exists).

---

## 4. Your monitoring routine

### Daily (2 minutes)
- Is the process still running? Is today's log file growing?
- Glance at the last few lines: ticks should show `Market closed — idling`
  overnight and `Tick: equity=...` during market hours.
- Any `[ERROR]` lines? One-off HTTP errors are fine (it retries next tick);
  repeated errors every tick are not.

### Weekly (10 minutes)
- Open the Alpaca paper dashboard: do its positions match what the logs say?
- Search the week's logs for `TRADE` lines — every entry/exit with reasons.
- Note your equity number somewhere (a simple spreadsheet row per week).

### Monthly
- Compare your paper equity curve against the backtest's character: similar
  trade frequency (roughly 4–8 trades/month across 4 symbols), similar
  win/loss sizes. **Divergence from the backtest matters more than losses.**
  Losing months are normal; behaving differently than the simulation is not.

### What NOT to do
- Don't change parameters after a losing week. The edge, if there is one,
  includes the losses. Re-evaluate quarterly at most, and re-run the
  backtest + a walk-forward check before changing anything.

---

## 5. What to collect and send me for review

After 2–4 weeks of paper trading, gather:

1. `logs/quantbot_*.log` — all daily logs (or at least the `TRADE` and
   `ERROR` lines)
2. Your `config.json`
3. From the Alpaca paper dashboard: account equity history (Home → chart,
   a screenshot is fine) and the order history export if available
4. If you re-ran backtests: `logs/backtest_trades.csv` and
   `logs/backtest_equity.csv`

With those I can check fills against expectations, spot rejected/misbehaving
orders, compare live behavior to the simulation, and recommend parameter
changes with evidence instead of guesses.

---

## 6. Fire drill (do this once in week one)

While the bot is running with at least one open paper position:
create the `KILL_SWITCH` file and watch the logs. Confirm every position is
closed in the Alpaca dashboard within one tick. Delete the file. Now you
know the emergency stop works and how fast it is. Practicing this on paper
is the whole point of paper.

---

## 7. Troubleshooting

| Symptom | Meaning | Fix |
|---|---|---|
| `FATAL: Built without OpenSSL` | HTTPS support missing | Step 1a — install `FireDaemon.OpenSSL` (not a "Light" package), delete `build/`, rebuild |
| `401`/`403` in API responses | bad or missing keys | Step 1c; reopen terminal |
| `Skipping tick: account equity unavailable` repeatedly | network down or Alpaca outage | check internet; check status.alpaca.markets |
| `no market data this tick` | data feed hiccup or brand-new symbol | transient is fine; persistent → check symbol spelling |
| `DAILY CIRCUIT BREAKER ENGAGED` | day lost > 3% | by design — entries resume next trading day |
| `MAX PORTFOLIO DRAWDOWN BREACHED` + liquidation | equity fell 15% from peak | bot stopped itself; investigate before restarting |
| Refuses to start: `KILL_SWITCH file present` | leftover kill file | delete `KILL_SWITCH` |

---

## 8. The path to live (months away, no rush)

1. ≥ 4 weeks of paper with behavior matching the backtest
2. Kill-switch drill done; logs reviewed; no unexplained errors
3. Fund the live account with an amount whose **15% loss** you can shrug off
4. Set the **live** API keys via env vars, flip `"is_live": true`
5. First two weeks live: halve `risk_per_trade_pct` (0.0025), then restore
