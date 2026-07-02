#pragma once
//
// RegimeClassifier.hpp — lightweight logistic regime classifier.
//
// NOT a trained deep model. It is a transparent logistic regression on the
// five oriented [0,1] regime features (RegimeFeatures.hpp):
//
//     S = Σ w_i · f_i           (weights normalized to sum 1  =>  S ∈ [0,1])
//     p = logistic( gain · (S − 0.5) + bias )
//     good regime  ⇔  p ≥ threshold
//
// Centering at S=0.5 makes the equal-weight default (0.2 each) a true neutral:
// when every feature reads "neutral" (0.5), S=0.5 and p=logistic(bias)=0.5 at
// bias 0, i.e. exactly on the fence. Weights are the only thing the offline
// optimizer tunes; gain/bias/threshold are fixed knobs.
//
// WHY THIS AND NOT A BLACK BOX. We cannot train on the backtest without
// look-ahead bias (the labels would be tomorrow's returns). Equal weights are
// an honest, bias-free prior; the optimizer searches weights on IN-SAMPLE data
// only and the held-out period is the sole arbiter. An interpretable linear
// model also lets us name the dominant feature on every regime flip, which a
// neural net could not.
//
// LOOK-AHEAD: classify() reads only the feature set, which is itself a function
// of bars up to and including the current one. Nothing here sees the future.
//

#include "Config.hpp"
#include "Logger.hpp"
#include "RegimeFeatures.hpp"

#include <array>
#include <cmath>
#include <string>

class RegimeClassifier {
public:
    struct Assessment {
        double      probability{1.0};   // P(good regime); 1.0 until warm/enabled
        std::string dominantFeature;    // feature moving the score most off-neutral
        bool        isGoodRegime{true}; // probability >= threshold
        bool        valid{false};       // false => features not warm yet
    };

    // `symbol` is for state-change logging only.
    RegimeClassifier(const StrategyParameters& sp, std::string symbol)
        : m_sp(sp), m_symbol(std::move(symbol)) {
        // Normalize weights once (sum to 1); fall back to equal weights if the
        // configured vector is degenerate (all zero / negative).
        double sum = 0.0;
        for (double w : m_sp.regimeWeights) sum += (w > 0.0 ? w : 0.0);
        if (sum <= 0.0) {
            m_w.fill(1.0 / regime::kFeatureCount);
        } else {
            for (int i = 0; i < regime::kFeatureCount; ++i)
                m_w[i] = (m_sp.regimeWeights[i] > 0.0 ? m_sp.regimeWeights[i] : 0.0) / sum;
        }
    }

    // Evaluate the current regime. When the feature set is not yet warm the
    // assessment is "good, p=1.0, invalid" so a not-warm regime never blocks
    // trading (fail-open — same philosophy as the rest of the system).
    Assessment classify(const regime::RegimeFeatureSet& fs) {
        Assessment a;
        if (!fs.valid()) {
            a.valid = false;
            return a; // p=1.0, good=true: never gate on incomplete data
        }
        const std::array<double, regime::kFeatureCount> f = fs.features();

        double score = 0.0;
        int    domIdx = 0;
        double domMag = -1.0;
        for (int i = 0; i < regime::kFeatureCount; ++i) {
            score += m_w[i] * f[i];
            const double contrib = std::fabs(m_w[i] * (f[i] - 0.5)); // off-neutral push
            if (contrib > domMag) { domMag = contrib; domIdx = i; }
        }
        a.probability    = regime::logistic(m_sp.regimeGain * (score - 0.5) + m_sp.regimeBias);
        a.isGoodRegime   = a.probability >= m_sp.regimeThreshold;
        a.dominantFeature = regime::featureName(domIdx);
        a.valid          = true;

        // Log only on a GOOD<->BAD transition, with the feature most
        // responsible for where the score sits.
        const int state = a.isGoodRegime ? 1 : 0;
        if (state != m_lastState) {
            if (Logger::instance().enabled(LogLevel::Info)) {
                logInfo("Regime " + m_symbol + ": " +
                        (m_lastState < 0 ? "init" : (m_lastState == 1 ? "GOOD" : "BAD")) +
                        " -> " + (state == 1 ? "GOOD" : "BAD") +
                        " (p=" + fmtNum(a.probability, 2) +
                        ", dominant=" + a.dominantFeature +
                        "=" + fmtNum(f[domIdx], 2) + ")");
            }
            m_lastState = state;
        }
        return a;
    }

    const std::array<double, regime::kFeatureCount>& weights() const { return m_w; }

private:
    const StrategyParameters&                 m_sp;
    std::string                               m_symbol;
    std::array<double, regime::kFeatureCount> m_w{};
    int                                       m_lastState{-1}; // -1 unknown, 0 bad, 1 good
};
