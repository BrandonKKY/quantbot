#pragma once
//
// Config.hpp — Centralized, validated configuration loaded from config.json.
// Every tunable lives here; no magic numbers anywhere else in the codebase.
//
// API credentials resolve in two steps: config.json first, then environment
// variables APCA_API_KEY_ID / APCA_API_SECRET_KEY override if present, so
// secrets can stay out of files entirely. Backtests don't need credentials
// (loadFromFile with requireCredentials = false).
//

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

enum class StrategyMode { DAY_TRADING, SWING_TRADING };

inline StrategyMode strategyModeFromString(const std::string& s) {
    if (s == "DAY_TRADING")   return StrategyMode::DAY_TRADING;
    if (s == "SWING_TRADING") return StrategyMode::SWING_TRADING;
    throw std::runtime_error("config: unknown strategy_mode '" + s +
                             "' (expected DAY_TRADING or SWING_TRADING)");
}

inline const char* toString(StrategyMode m) {
    return m == StrategyMode::DAY_TRADING ? "DAY_TRADING" : "SWING_TRADING";
}

// How entries are generated:
//   CROSSOVER — enter only at the moment EMA(fast) crosses above EMA(slow).
//               Rare events; after any exit the system waits for the next
//               cross, so capital utilization is low. Very defensive.
//   TREND     — stay long WHENEVER EMA(fast) > EMA(slow) (plus filters);
//               re-enters after exits once the cooldown passes. The classic
//               high-utilization trend overlay.
//   ROTATION  — dual-momentum rotation (Antonacci-style): once per month,
//               rank the universe by trailing total return; hold the top N
//               that also beat the defensive asset's momentum (absolute
//               filter); route unfilled slots to the defensive asset, or
//               plain cash when even that is falling. No stops — the monthly
//               re-rank IS the exit.
enum class EntryMode { CROSSOVER, TREND, ROTATION };

inline EntryMode entryModeFromString(const std::string& s) {
    if (s == "crossover") return EntryMode::CROSSOVER;
    if (s == "trend")     return EntryMode::TREND;
    if (s == "rotation")  return EntryMode::ROTATION;
    throw std::runtime_error("config: unknown entry_mode '" + s +
                             "' (expected crossover, trend or rotation)");
}

// All percentages are expressed as fractions: 0.02 == 2%.
struct RiskParameters {
    double maxCapitalPerTradePct{0.10};   // max notional per position / equity
    double riskPerTradePct{0.01};         // equity fraction lost if stop is hit
    double maxPortfolioDrawdownPct{0.10}; // breach => liquidate everything
    double maxDailyLossPct{0.03};         // breach => no new trades today
    double stopLossPct{0.02};             // hard cap on stop distance / price
    double takeProfitPct{0.04};           // bracket take-profit target
    double atrStopMultiplier{2.0};        // stop distance = mult * ATR
    int    maxOpenPositions{5};
};

struct StrategyParameters {
    int         emaFastPeriod{9};
    int         emaSlowPeriod{21};
    int         atrPeriod{14};
    int         historyBars{300};   // bars fetched per symbol per tick
    std::string barTimeframe{"5Min"};
    double      minAtrPct{0.0};     // skip entries when ATR/price below this

    // Entry filters (each disabled by 0)
    int    trendEmaPeriod{200};     // regime filter: long only above this EMA
    int    adxPeriod{14};
    double minAdx{20.0};            // chop filter: skip entries when ADX below
    int    relVolPeriod{20};
    double minRelVol{0.0};          // volume filter: bar vol / avg vol must exceed

    // Exit management (each disabled by 0)
    double trailAtrMultiplier{2.5}; // chandelier trail: peakClose - mult*ATR
    int    timeStopBars{24};        // exit if not profitable after N bars
    int    flattenEodMinutes{0};    // close everything N minutes before the
                                    // bell (day trading); 0 = hold overnight

    EntryMode entryMode{EntryMode::CROSSOVER};
    int       reentryCooldownBars{5}; // bars to wait after an exit before the
                                      // same symbol may be re-entered (trend
                                      // mode whipsaw protection); 0 disables

    // Always-in "flip" overlay for TREND mode (disabled by default). When on,
    // a SELL signal on a long FLIPS to short (instead of going to cash) and a
    // BUY signal on a short FLIPS to long. Stop-only (no take-profit) so the
    // position rides until the signal reverses or the ATR stop fires; short
    // stops sit ABOVE entry. Uses the NetPosition flip engine (single crossing
    // order). Off => the long-only trend path is byte-identical.
    bool trendFlipToShort{false};

    // ROTATION mode only
    int         rotationTopN{2};          // how many risk assets to hold
    int         rotationMomentumDays{252};// lookback for the momentum score
    std::string cashSymbol;               // defensive asset (e.g. "IEF");
                                          // must be listed in symbols;
                                          // empty = plain cash when defensive
    bool        rotationDailyAbsFilter{true}; // re-check the absolute-momentum
                                          // hurdle DAILY (same signal, higher
                                          // frequency) so a crash mid-month
                                          // exits without waiting for the
                                          // monthly re-rank

    // Cross-sectional extensions (each disabled by default so existing
    // rotation configs behave identically):
    bool   rotationRebalanceDaily{false}; // re-rank every NEW BAR instead of
                                          // once per calendar month
    double rotationMinAdx{0.0};           // chop filter on CANDIDACY: assets
                                          // with ADX(adx_period) below this
                                          // never enter the ranking. NOTE:
                                          // ADX measures trend strength, not
                                          // direction — a hard downtrend
                                          // passes; the momentum ranking is
                                          // what excludes it.
    double rotationAtrStopMult{0.0};      // volatility-adjusted stop on each
                                          // rotation entry: stop = close -
                                          // mult * ATR(atr_period). Lives
                                          // server-side in live trading.

    // Trend-quality screen: R² of a linear regression of LOG price on time
    // over the momentum window, computed at rebalance ticks only. Assets
    // whose trend is not smooth enough (R² below this) never enter the
    // ranking — long or short. 0 disables.
    double rotationMinRsq{0.0};

    // Bear-regime ABSOLUTE-RETURN branch: instead of parking the non-cash
    // slice in safe havens, SHORT the weakest-ranked assets (score < 0,
    // same ADX/R² screens), with the ATR stop mirrored ABOVE entry.
    // Requires regime_symbol. NOTE: the RiskDaemon is long-only — it will
    // not re-arm protection on short positions, so this flag is for
    // backtest research and must not be enabled on a live config until the
    // daemon learns buy-stops.
    bool regimeShortWeakest{false};

    // Inverse-volatility position sizing for rotation slots: weight each
    // selected pick proportionally to close/ATR (calmer asset = larger
    // slot, same dollar-volatility per slot), instead of equal weights.
    // The cash-fallback fraction is unaffected.
    bool rotationInverseVol{false};

    // Blended multi-window momentum (disabled unless BOTH are set):
    //   score = (1 - w2) * ROC(rotation_momentum_days) + w2 * ROC(days2)
    int    rotationBlendDays2{0};         // secondary lookback (e.g. 126)
    double rotationBlendWeight2{0.0};     // weight on the secondary window

    // Broad-market regime gate (disabled while regimeSymbol is empty).
    // Checked at REBALANCE time: when the regime symbol closes below its
    // SMA(regimeSmaDays), force regimeBearCashPct of equity to plain cash
    // and split the remainder across the safe-haven symbols that pass the
    // dual-momentum hurdle; if none qualify, hold 100% cash.
    std::string              regimeSymbol;          // e.g. "SPY"
    int                      regimeSmaDays{200};
    double                   regimeBearCashPct{0.5};
    std::vector<std::string> regimeSafeHavens;      // e.g. ["GLD"]

    // Portfolio volatility targeting (disabled by default; mode-agnostic —
    // applies to both trend and rotation). Scales NEW-ENTRY position size by
    //   exposure = clamp(volTargetAnnual / realizedVol, floor, cap)
    // where realizedVol is the annualized stdev of the portfolio's trailing
    // daily equity returns (daily stdev * sqrt(252)). cap = 1.0 keeps this a
    // pure DE-risking tool that never applies leverage. It scales ENTRY size
    // only: open positions are not resized mid-life, because the backtest
    // fill model closes a long lot on any SELL (no partial trims), and live
    // must behave identically to the backtest by construction. Smaller
    // entries during high-volatility regimes => lower drawdown.
    bool   volTargetEnabled{false};
    double volTargetAnnual{0.10};  // target annualized portfolio volatility
    int    volLookbackDays{30};    // trailing window for the realized-vol estimate
    double volTargetCap{1.0};      // max exposure multiplier (1.0 = no leverage)
    double volTargetFloor{0.1};    // min exposure: keep a core market stake

    // Synthetic covered-call income layer (backtest accounting only; disabled
    // by default). Accrues a daily premium on held long positions equal to
    //   notional * (premiumYield * 12) / 252
    // i.e. premiumYield is the MONTHLY premium as a fraction (0.01 = 1%/mo).
    // MODELING CAVEAT: this is GROSS premium with NO upside cap — a real
    // covered call forfeits gains above the strike, which is exactly the right
    // tail a trend system lives on. Treat the result as an optimistic upper
    // bound on covered-call alpha, not a deployable expectation.
    bool   optionsCcEnabled{false};
    double optionsCcDelta{0.30};        // target call delta (~OTM-ness); informational
    double optionsCcPremiumYield{0.0};  // MONTHLY premium as a fraction of notional

    // --- Regime classifier (RegimeFeatures.hpp + RegimeClassifier.hpp) ------
    // Multi-feature logistic regime filter. Two switches, both default OFF so a
    // config with no "regime_classifier" section is byte-for-byte the legacy
    // system (the 471,874.87 regression gate is untouched):
    //   regimeClassifierEnabled — construct + run + log the per-symbol classifier
    //   regimeFilterEnabled     — additionally GATE new ENTRIES on a bad regime
    //                             (exits are never gated; open positions ride out)
    bool   regimeClassifierEnabled{false};
    bool   regimeFilterEnabled{false};
    double regimeThreshold{0.5};   // p(good) >= threshold => trade
    double regimeGain{4.0};        // logistic gain applied to (score - 0.5)
    double regimeBias{0.0};        // logistic bias
    // Feature weights, normalized to sum 1 at use; equal by default (unbiased).
    // Order: trend_strength, trend_direction, vol_calm, momentum, breadth.
    std::array<double, 5> regimeWeights{{0.2, 0.2, 0.2, 0.2, 0.2}};
};

struct BacktestSettings {
    double      initialCash{100000.0};
    double      slippageBps{2.0};         // applied per side on market fills
    double      commissionPerShare{0.0};
    double      commissionPerTrade{0.0};  // flat fee per FILL (entry and exit
                                          // each pay it) — institutional
                                          // friction modeling
    std::string dataDir{"data"};          // CSVs named <SYMBOL>.csv
};

// Background reconciliation of server-side exits (RiskDaemon.hpp): Alpaca
// GTC orders die 90 days after submission, so long-held positions need
// their bracket legs proactively rotated or they end up unprotected.
struct RiskDaemonSettings {
    bool enabled{true};
    int  checkIntervalMinutes{30}; // cadence of the reconciliation pass
    int  renewBeforeDays{7};       // rotate legs expiring within this window
};

struct Config {
    std::vector<std::string> symbols;
    StrategyMode             mode{StrategyMode::SWING_TRADING};
    bool                     isLive{false}; // the paper/live master switch
    int                      pollIntervalSeconds{60};
    std::string              apiKeyId;
    std::string              apiSecretKey;
    RiskParameters           risk;
    StrategyParameters       strategy;
    BacktestSettings         backtest;
    RiskDaemonSettings       riskDaemon;

    static Config loadFromFile(const std::string& path, bool requireCredentials = true) {
        std::ifstream file(path);
        if (!file) {
            throw std::runtime_error("config: cannot open " + path);
        }
        const nlohmann::json j = nlohmann::json::parse(file);

        Config c;
        c.symbols = j.at("symbols").get<std::vector<std::string>>();
        c.mode    = strategyModeFromString(j.value("strategy_mode", "SWING_TRADING"));
        c.isLive  = j.value("is_live", false);

        // Mode-dependent defaults; the optional "strategy" block overrides them.
        StrategyParameters& sp = c.strategy;
        if (c.mode == StrategyMode::DAY_TRADING) {
            sp.emaFastPeriod = 9;   sp.emaSlowPeriod = 21;  sp.atrPeriod = 14;
            sp.historyBars   = 300; sp.barTimeframe  = "5Min";
            sp.minAtrPct     = 0.0005;
            sp.trendEmaPeriod = 200; sp.adxPeriod = 14; sp.minAdx = 20.0;
            sp.relVolPeriod   = 20;  sp.minRelVol = 0.0;
            sp.trailAtrMultiplier = 2.5; sp.timeStopBars = 24;
            sp.flattenEodMinutes = 10; // day traders go home flat
            c.pollIntervalSeconds = 60;
        } else {
            sp.emaFastPeriod = 20;  sp.emaSlowPeriod = 50;  sp.atrPeriod = 14;
            sp.historyBars   = 300; sp.barTimeframe  = "1Day";
            sp.minAtrPct     = 0.0;
            sp.trendEmaPeriod = 200; sp.adxPeriod = 14; sp.minAdx = 20.0;
            sp.relVolPeriod   = 20;  sp.minRelVol = 0.0;
            sp.trailAtrMultiplier = 3.0; sp.timeStopBars = 10;
            sp.flattenEodMinutes = 0; // swing positions hold overnight (GTC brackets)
            c.pollIntervalSeconds = 900;
        }
        c.pollIntervalSeconds = j.value("poll_interval_seconds", c.pollIntervalSeconds);

        if (j.contains("strategy")) {
            const auto& s = j.at("strategy");
            sp.emaFastPeriod  = s.value("ema_fast_period",  sp.emaFastPeriod);
            sp.emaSlowPeriod  = s.value("ema_slow_period",  sp.emaSlowPeriod);
            sp.atrPeriod      = s.value("atr_period",       sp.atrPeriod);
            sp.historyBars    = s.value("history_bars",     sp.historyBars);
            sp.barTimeframe   = s.value("bar_timeframe",    sp.barTimeframe);
            sp.minAtrPct      = s.value("min_atr_pct",      sp.minAtrPct);
            sp.trendEmaPeriod = s.value("trend_ema_period", sp.trendEmaPeriod);
            sp.adxPeriod      = s.value("adx_period",       sp.adxPeriod);
            sp.minAdx         = s.value("min_adx",          sp.minAdx);
            sp.relVolPeriod   = s.value("rel_vol_period",   sp.relVolPeriod);
            sp.minRelVol      = s.value("min_rel_vol",      sp.minRelVol);
            sp.trailAtrMultiplier = s.value("trail_atr_multiplier", sp.trailAtrMultiplier);
            sp.timeStopBars   = s.value("time_stop_bars",   sp.timeStopBars);
            sp.flattenEodMinutes = s.value("flatten_eod_minutes", sp.flattenEodMinutes);
            sp.entryMode      = entryModeFromString(s.value("entry_mode", "crossover"));
            sp.reentryCooldownBars = s.value("reentry_cooldown_bars", sp.reentryCooldownBars);
            sp.trendFlipToShort = s.value("trend_flip_to_short", sp.trendFlipToShort);
            sp.rotationTopN          = s.value("rotation_top_n",         sp.rotationTopN);
            sp.rotationMomentumDays  = s.value("rotation_momentum_days", sp.rotationMomentumDays);
            sp.cashSymbol            = s.value("cash_symbol",            sp.cashSymbol);
            sp.rotationDailyAbsFilter = s.value("rotation_daily_abs_filter",
                                                sp.rotationDailyAbsFilter);
            sp.rotationRebalanceDaily = s.value("rotation_rebalance_daily",
                                                sp.rotationRebalanceDaily);
            sp.rotationMinAdx        = s.value("rotation_min_adx",       sp.rotationMinAdx);
            sp.rotationAtrStopMult   = s.value("rotation_atr_stop_mult", sp.rotationAtrStopMult);
            sp.rotationInverseVol    = s.value("rotation_inverse_vol",   sp.rotationInverseVol);
            sp.rotationMinRsq        = s.value("rotation_min_rsq",       sp.rotationMinRsq);
            sp.regimeShortWeakest    = s.value("regime_short_weakest",   sp.regimeShortWeakest);
            sp.rotationBlendDays2    = s.value("rotation_blend_days_2",  sp.rotationBlendDays2);
            sp.rotationBlendWeight2  = s.value("rotation_blend_weight_2",
                                               sp.rotationBlendWeight2);
            sp.regimeSymbol          = s.value("regime_symbol",          sp.regimeSymbol);
            sp.regimeSmaDays         = s.value("regime_sma_days",        sp.regimeSmaDays);
            sp.regimeBearCashPct     = s.value("regime_bear_cash_pct",   sp.regimeBearCashPct);
            if (s.contains("regime_safe_havens")) {
                sp.regimeSafeHavens =
                    s.at("regime_safe_havens").get<std::vector<std::string>>();
            }
            // Volatility targeting (all optional; legacy configs without these
            // keys keep the safe defaults => behavior unchanged).
            sp.volTargetEnabled = s.value("vol_target_enabled", sp.volTargetEnabled);
            sp.volTargetAnnual  = s.value("vol_target_annual",  sp.volTargetAnnual);
            sp.volLookbackDays  = s.value("vol_lookback_days",  sp.volLookbackDays);
            sp.volTargetCap     = s.value("vol_target_cap",     sp.volTargetCap);
            sp.volTargetFloor   = s.value("vol_target_floor",   sp.volTargetFloor);
            sp.optionsCcEnabled      = s.value("options_cc_enabled",       sp.optionsCcEnabled);
            sp.optionsCcDelta        = s.value("options_cc_delta",         sp.optionsCcDelta);
            sp.optionsCcPremiumYield = s.value("options_cc_premium_yield", sp.optionsCcPremiumYield);
        }

        const auto& r = j.at("risk"); // risk limits are mandatory, no defaults
        c.risk.maxCapitalPerTradePct   = r.at("max_capital_per_trade_pct").get<double>();
        // Alias: max_position_pct_of_equity is the same notional cap, named for
        // the larger-universe configs; overrides the above when present so both
        // spellings work and a config using only the alias is valid.
        c.risk.maxCapitalPerTradePct   = r.value("max_position_pct_of_equity",
                                                  c.risk.maxCapitalPerTradePct);
        c.risk.riskPerTradePct         = r.at("risk_per_trade_pct").get<double>();
        c.risk.maxPortfolioDrawdownPct = r.at("max_portfolio_drawdown_pct").get<double>();
        c.risk.maxDailyLossPct         = r.at("max_daily_loss_pct").get<double>();
        c.risk.stopLossPct             = r.at("stop_loss_pct").get<double>();
        c.risk.takeProfitPct           = r.at("take_profit_pct").get<double>();
        c.risk.atrStopMultiplier       = r.value("atr_stop_multiplier", 2.0);
        c.risk.maxOpenPositions        = r.value("max_open_positions", 5);

        if (j.contains("backtest")) {
            const auto& b = j.at("backtest");
            c.backtest.initialCash       = b.value("initial_cash",         c.backtest.initialCash);
            c.backtest.slippageBps       = b.value("slippage_bps",         c.backtest.slippageBps);
            c.backtest.commissionPerShare = b.value("commission_per_share", c.backtest.commissionPerShare);
            c.backtest.commissionPerTrade = b.value("commission_per_trade", c.backtest.commissionPerTrade);
            c.backtest.dataDir           = b.value("data_dir",             c.backtest.dataDir);
        }

        if (j.contains("risk_daemon")) {
            const auto& d = j.at("risk_daemon");
            c.riskDaemon.enabled              = d.value("enabled",                c.riskDaemon.enabled);
            c.riskDaemon.checkIntervalMinutes = d.value("check_interval_minutes", c.riskDaemon.checkIntervalMinutes);
            c.riskDaemon.renewBeforeDays      = d.value("renew_before_days",      c.riskDaemon.renewBeforeDays);
        }

        // Regime classifier — a separate top-level section (parsed here, not in
        // the strategy block, so the existing strategy parser is untouched).
        // Absent => both switches stay false => legacy behavior, gate preserved.
        if (j.contains("regime_classifier")) {
            const auto& rc = j.at("regime_classifier");
            StrategyParameters& s2 = c.strategy;
            s2.regimeClassifierEnabled = rc.value("enabled",        s2.regimeClassifierEnabled);
            s2.regimeFilterEnabled     = rc.value("filter_enabled", s2.regimeFilterEnabled);
            s2.regimeThreshold         = rc.value("threshold",      s2.regimeThreshold);
            s2.regimeGain              = rc.value("gain",           s2.regimeGain);
            s2.regimeBias              = rc.value("bias",           s2.regimeBias);
            if (rc.contains("weights")) {
                const auto& w = rc.at("weights");
                s2.regimeWeights = {
                    w.value("trend_strength",  s2.regimeWeights[0]),
                    w.value("trend_direction", s2.regimeWeights[1]),
                    w.value("vol_calm",        s2.regimeWeights[2]),
                    w.value("momentum",        s2.regimeWeights[3]),
                    w.value("breadth",         s2.regimeWeights[4])};
            }
            // Gating implies the classifier must run.
            if (s2.regimeFilterEnabled) s2.regimeClassifierEnabled = true;
        }

        c.apiKeyId     = j.value("api_key_id", "");
        c.apiSecretKey = j.value("api_secret_key", "");
        if (const char* e = std::getenv("APCA_API_KEY_ID"))     c.apiKeyId = e;
        if (const char* e = std::getenv("APCA_API_SECRET_KEY")) c.apiSecretKey = e;

        c.validate(requireCredentials);
        return c;
    }

    // Minimum history needed so every enabled indicator is out of warm-up.
    int requiredHistoryBars() const {
        int need = std::max(strategy.emaSlowPeriod, strategy.atrPeriod);
        if (strategy.trendEmaPeriod > 0) need = std::max(need, strategy.trendEmaPeriod);
        if (strategy.minAdx > 0.0)       need = std::max(need, 2 * strategy.adxPeriod + 1);
        if (strategy.minRelVol > 0.0)    need = std::max(need, strategy.relVolPeriod + 1);
        if (strategy.entryMode == EntryMode::ROTATION) {
            need = std::max(need, strategy.rotationMomentumDays);
            if (strategy.rotationMinAdx > 0.0)
                need = std::max(need, 2 * strategy.adxPeriod + 1);
            if (strategy.rotationAtrStopMult > 0.0)
                need = std::max(need, strategy.atrPeriod + 1);
            if (strategy.rotationBlendDays2 > 0)
                need = std::max(need, strategy.rotationBlendDays2);
            if (!strategy.regimeSymbol.empty())
                need = std::max(need, strategy.regimeSmaDays);
        }
        // NOTE: the regime classifier deliberately does NOT widen this value.
        // requiredHistoryBars() feeds the strategy's signal warm-up gate, and
        // the regime feature set warming later than the strategy indicators
        // must not delay (and thereby alter) entry/exit signals — that would
        // break the bit-exact baseline even with the filter off. The regime
        // window requirement is enforced separately in validate() against
        // history_bars, and RegimeFeatureSet::valid() fails open until warm.
        return need + 2;
    }

    void validate(bool requireCredentials) const {
        if (symbols.empty())
            throw std::runtime_error("config: 'symbols' must not be empty");
        if (requireCredentials && (apiKeyId.empty() || apiSecretKey.empty()))
            throw std::runtime_error(
                "config: missing API credentials (set api_key_id/api_secret_key in "
                "config.json or env vars APCA_API_KEY_ID / APCA_API_SECRET_KEY)");
        if (strategy.emaFastPeriod >= strategy.emaSlowPeriod)
            throw std::runtime_error("config: ema_fast_period must be < ema_slow_period");
        if (strategy.historyBars < requiredHistoryBars())
            throw std::runtime_error(
                "config: history_bars (" + std::to_string(strategy.historyBars) +
                ") too small for indicator warm-up; need >= " +
                std::to_string(requiredHistoryBars()));
        if (pollIntervalSeconds < 5)
            throw std::runtime_error("config: poll_interval_seconds must be >= 5");

        auto inUnit = [](double v) { return v > 0.0 && v <= 1.0; };
        if (!inUnit(risk.maxCapitalPerTradePct) || !inUnit(risk.riskPerTradePct) ||
            !inUnit(risk.maxPortfolioDrawdownPct) || !inUnit(risk.maxDailyLossPct) ||
            !inUnit(risk.stopLossPct) || !inUnit(risk.takeProfitPct))
            throw std::runtime_error(
                "config: risk percentages must be fractions in (0, 1], e.g. 0.02 for 2%");
        if (risk.atrStopMultiplier <= 0.0)
            throw std::runtime_error("config: atr_stop_multiplier must be > 0");
        if (risk.maxOpenPositions < 1)
            throw std::runtime_error("config: max_open_positions must be >= 1");
        if (strategy.minAdx < 0.0 || strategy.minAdx > 100.0)
            throw std::runtime_error("config: min_adx must be in [0, 100]");
        if (strategy.trailAtrMultiplier < 0.0 || strategy.timeStopBars < 0 ||
            strategy.trendEmaPeriod < 0 || strategy.minRelVol < 0.0 ||
            strategy.flattenEodMinutes < 0 || strategy.reentryCooldownBars < 0)
            throw std::runtime_error("config: filter/exit parameters must be >= 0");
        if (backtest.initialCash <= 0.0 || backtest.slippageBps < 0.0 ||
            backtest.commissionPerShare < 0.0 || backtest.commissionPerTrade < 0.0)
            throw std::runtime_error("config: invalid backtest settings");
        if (strategy.rotationMinRsq < 0.0 || strategy.rotationMinRsq >= 1.0)
            throw std::runtime_error("config: rotation_min_rsq must be in [0, 1)");
        if (strategy.regimeShortWeakest && strategy.regimeSymbol.empty())
            throw std::runtime_error(
                "config: regime_short_weakest requires regime_symbol");
        if (riskDaemon.checkIntervalMinutes < 1)
            throw std::runtime_error(
                "config: risk_daemon.check_interval_minutes must be >= 1");
        if (riskDaemon.renewBeforeDays < 1 || riskDaemon.renewBeforeDays > 45)
            throw std::runtime_error(
                "config: risk_daemon.renew_before_days must be in [1, 45] "
                "(must be well inside Alpaca's 90-day GTC lifetime)");

        // Vol targeting: ranges only matter when the feature is on, but a
        // typo'd value should fail loudly rather than silently disabling it.
        if (strategy.volTargetEnabled) {
            if (strategy.volTargetAnnual <= 0.0)
                throw std::runtime_error("config: vol_target_annual must be > 0");
            if (strategy.volLookbackDays < 2)
                throw std::runtime_error("config: vol_lookback_days must be >= 2");
            if (strategy.volTargetCap <= 0.0)
                throw std::runtime_error("config: vol_target_cap must be > 0");
            if (strategy.volTargetFloor < 0.0 ||
                strategy.volTargetFloor > strategy.volTargetCap)
                throw std::runtime_error(
                    "config: vol_target_floor must be in [0, vol_target_cap]");
        }

        if (strategy.trendFlipToShort && strategy.entryMode != EntryMode::TREND)
            throw std::runtime_error(
                "config: trend_flip_to_short requires entry_mode = trend");

        // Regime classifier: ranges only matter when it is on, but a typo'd
        // value should fail loudly rather than silently mis-gate.
        if (strategy.regimeClassifierEnabled) {
            if (strategy.regimeThreshold <= 0.0 || strategy.regimeThreshold >= 1.0)
                throw std::runtime_error("config: regime threshold must be in (0, 1)");
            if (strategy.regimeGain <= 0.0)
                throw std::runtime_error("config: regime gain must be > 0");
            double wsum = 0.0;
            for (double w : strategy.regimeWeights) {
                if (w < 0.0)
                    throw std::runtime_error("config: regime weights must be >= 0");
                wsum += w;
            }
            if (wsum <= 0.0)
                throw std::runtime_error("config: regime weights must not be all zero");
            // The 252-day realized-vol window is the binding constraint: the
            // feature set is never valid (filter never engages) unless the
            // fetched history covers 252 returns => 253 bars.
            if (strategy.historyBars < 253)
                throw std::runtime_error(
                    "config: regime classifier needs history_bars >= 253 "
                    "(252-day realized-vol window)");
        }

        if (strategy.optionsCcEnabled) {
            if (strategy.optionsCcPremiumYield < 0.0 ||
                strategy.optionsCcPremiumYield > 0.5)
                throw std::runtime_error(
                    "config: options_cc_premium_yield must be in [0, 0.5] "
                    "(monthly fraction; 0.01 = 1%/mo)");
            if (strategy.optionsCcDelta <= 0.0 || strategy.optionsCcDelta >= 1.0)
                throw std::runtime_error(
                    "config: options_cc_delta must be in (0, 1)");
        }

        if (strategy.entryMode == EntryMode::ROTATION) {
            if (strategy.rotationTopN < 1 ||
                strategy.rotationTopN > static_cast<int>(symbols.size()))
                throw std::runtime_error("config: rotation_top_n out of range");
            if (strategy.rotationMomentumDays < 20)
                throw std::runtime_error("config: rotation_momentum_days must be >= 20");
            if (strategy.barTimeframe.find("Day") == std::string::npos)
                throw std::runtime_error("config: rotation mode requires a daily bar_timeframe");
            if (!strategy.cashSymbol.empty() &&
                std::find(symbols.begin(), symbols.end(), strategy.cashSymbol) ==
                    symbols.end())
                throw std::runtime_error(
                    "config: cash_symbol must also be listed in 'symbols'");
            if (strategy.rotationMinAdx < 0.0 || strategy.rotationMinAdx > 100.0)
                throw std::runtime_error("config: rotation_min_adx must be in [0, 100]");
            if (strategy.rotationAtrStopMult < 0.0)
                throw std::runtime_error("config: rotation_atr_stop_mult must be >= 0");
            if (strategy.rotationBlendDays2 < 0 ||
                (strategy.rotationBlendDays2 > 0 && strategy.rotationBlendDays2 < 20))
                throw std::runtime_error(
                    "config: rotation_blend_days_2 must be 0 (off) or >= 20");
            if (strategy.rotationBlendWeight2 < 0.0 || strategy.rotationBlendWeight2 >= 1.0)
                throw std::runtime_error(
                    "config: rotation_blend_weight_2 must be in [0, 1)");
            if (!strategy.regimeSymbol.empty()) {
                if (strategy.regimeSmaDays < 20)
                    throw std::runtime_error("config: regime_sma_days must be >= 20");
                if (strategy.regimeBearCashPct < 0.0 || strategy.regimeBearCashPct > 1.0)
                    throw std::runtime_error(
                        "config: regime_bear_cash_pct must be in [0, 1]");
                if (std::find(symbols.begin(), symbols.end(), strategy.regimeSymbol) ==
                    symbols.end())
                    throw std::runtime_error(
                        "config: regime_symbol must also be listed in 'symbols'");
                for (const std::string& h : strategy.regimeSafeHavens) {
                    if (std::find(symbols.begin(), symbols.end(), h) == symbols.end())
                        throw std::runtime_error(
                            "config: regime safe haven '" + h +
                            "' must also be listed in 'symbols'");
                }
            }
        }
    }
};
