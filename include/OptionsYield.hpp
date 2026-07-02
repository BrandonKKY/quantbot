#pragma once
//
// OptionsYield.hpp — Synthetic covered-call overlay (backtest accounting).
//
// Models selling ~delta covered calls against held LONG positions, with BOTH
// sides of the trade:
//   (+) daily PREMIUM accrual:  notional * (monthlyYield * 12) / 252
//   (-) monthly CAP settlement: at each calendar-month roll, if the stock
//       finished above the call's strike, the excess (price - strike) * qty is
//       FORFEITED — the assignment loss a real covered call eats. This is the
//       cost the pure-premium model omitted; it is exactly the right tail a
//       trend strategy lives on.
//
// The call strike is set OTM at each cycle start from the target delta via a
// lognormal approximation:  K/S = exp( z * sigma_monthly ),  z = Phi^{-1}(1-d).
// A 30-delta one-month call lands ~2.5-3% OTM (sigma_monthly ~5% ≈ 17%/yr),
// matching market practice. sigma_monthly is a fixed strike-distance proxy
// (all symbols share it — a known simplification; high-vol names would really
// get wider strikes and richer premium).
//
// NET options income = gross premium - forfeits. That net is what hits cash,
// so the reported "option alpha" is already cap-adjusted.
//
// DOUBLE-COUNT / TRIM SAFETY: state is per-symbol and keyed off CURRENT
// holdings each day (idempotent per calendar day via m_lastDate). A partial
// trim shrinks tomorrow's notional and forfeit base automatically; a full
// close drops the cycle (no per-share ledger to desync). Mid-month exits get
// no forfeit — trend exits are stop/trend-break DOWN moves (call OTM, expires
// worthless), so "keep the premium, no assignment" is the realistic outcome.
//

#include "Config.hpp"

#include <cmath>
#include <string>
#include <unordered_map>

class OptionsYieldManager {
public:
    struct Holding { double qty{0.0}; double price{0.0}; };

    explicit OptionsYieldManager(const StrategyParameters& sp) : m_sp(sp) {
        const double z = invNormCdf(1.0 - clampDelta(m_sp.optionsCcDelta));
        m_otm = std::exp(z * kAssumedMonthlyVol) - 1.0;
        if (m_otm < 0.0) m_otm = 0.0;
    }

    double otmPct() const { return m_otm; }

    // One trading day. `held` = current long positions (symbol -> qty, current
    // price). Returns the NET cash delta (premium minus any roll-day forfeit);
    // may be negative. Idempotent per calendar day.
    double accrueDay(const std::unordered_map<std::string, Holding>& held,
                     const std::string& date) {
        if (!m_sp.optionsCcEnabled) return 0.0;
        if (date.empty() || date == m_lastDate) return 0.0;
        m_lastDate = date;
        const std::string month = date.substr(0, 7);
        const double dailyRate = (m_sp.optionsCcPremiumYield * 12.0) / 252.0;

        // Drop cycles for symbols no longer held (position exited with its call).
        for (auto it = m_cycleState.begin(); it != m_cycleState.end();) {
            if (held.find(it->first) == held.end()) it = m_cycleState.erase(it);
            else ++it;
        }

        double net = 0.0;
        for (const auto& kv : held) {
            const std::string& symbol = kv.first;
            const Holding& h = kv.second;
            if (h.qty <= 0.0 || h.price <= 0.0) continue;

            Cycle& cyc = m_cycleState[symbol]; // default on first sight
            if (!cyc.active) {
                cyc.active = true;
                cyc.month  = month;
                cyc.strike = h.price * (1.0 + m_otm);
            } else if (month != cyc.month) {
                // Monthly roll: settle the expiring call at the current price.
                const double forfeit = std::max(0.0, h.price - cyc.strike) * h.qty;
                net -= forfeit;
                m_forfeited += forfeit;
                ++m_cyclesSettled;
                if (forfeit > 0.0) ++m_itmCycles;
                cyc.month  = month;
                cyc.strike = h.price * (1.0 + m_otm);
            }
            const double premium = h.qty * h.price * dailyRate;
            net += premium;
            m_grossPremium += premium;
        }
        return net;
    }

    double grossPremium() const { return m_grossPremium; }
    double forfeited() const    { return m_forfeited; }
    int    cyclesSettled() const { return m_cyclesSettled; }
    int    itmCycles() const     { return m_itmCycles; }

private:
    struct Cycle {
        bool        active{false};
        std::string month;
        double      strike{0.0};
    };

    static double clampDelta(double d) {
        if (d < 0.01) return 0.01;
        if (d > 0.99) return 0.99;
        return d;
    }

    // Acklam's inverse normal CDF (|abs err| < 1.15e-9). Used once, at
    // construction, to turn the target delta into a strike distance.
    static double invNormCdf(double p) {
        static const double a[] = {-3.969683028665376e+01, 2.209460984245205e+02,
            -2.759285104469687e+02, 1.383577518672690e+02, -3.066479806614716e+01,
            2.506628277459239e+00};
        static const double b[] = {-5.447609879822406e+01, 1.615858368580409e+02,
            -1.556989798598866e+02, 6.680131188771972e+01, -1.328068155288572e+01};
        static const double c[] = {-7.784894002430293e-03, -3.223964580411365e-01,
            -2.400758277161838e+00, -2.549732539343734e+00, 4.374664141464968e+00,
            2.938163982698783e+00};
        static const double d[] = {7.784695709041462e-03, 3.224671290700398e-01,
            2.445134137142996e+00, 3.754408661907416e+00};
        const double plow = 0.02425, phigh = 1.0 - plow;
        if (p < plow) {
            const double q = std::sqrt(-2.0 * std::log(p));
            return (((((c[0]*q+c[1])*q+c[2])*q+c[3])*q+c[4])*q+c[5]) /
                   ((((d[0]*q+d[1])*q+d[2])*q+d[3])*q+1.0);
        } else if (p <= phigh) {
            const double q = p - 0.5, r = q * q;
            return (((((a[0]*r+a[1])*r+a[2])*r+a[3])*r+a[4])*r+a[5])*q /
                   (((((b[0]*r+b[1])*r+b[2])*r+b[3])*r+b[4])*r+1.0);
        }
        const double q = std::sqrt(-2.0 * std::log(1.0 - p));
        return -(((((c[0]*q+c[1])*q+c[2])*q+c[3])*q+c[4])*q+c[5]) /
                ((((d[0]*q+d[1])*q+d[2])*q+d[3])*q+1.0);
    }

    static constexpr double kAssumedMonthlyVol = 0.05; // strike-distance vol proxy

    const StrategyParameters& m_sp;
    double      m_otm{0.0};
    std::string m_lastDate;
    std::unordered_map<std::string, Cycle> m_cycleState;
    double m_grossPremium{0.0};
    double m_forfeited{0.0};
    int    m_cyclesSettled{0};
    int    m_itmCycles{0};
};
