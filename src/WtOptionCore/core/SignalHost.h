/*!
 * \file SignalHost.h
 * \brief Alpha/risk signal + direction-predictor host (§3.1 decomposition
 *        step 4, framework-alignment-upgrade-plan-20261204).
 *
 * Extracted from HftOptionStrategy (setupSignals / setupPredictor /
 * publishDirectionForecast).  The host owns the direction predictor and the
 * forecast-publish throttle; signal loading is config-driven into the
 * CompositeOptionPricer.  Logic is verbatim the pre-extraction functions
 * (behavior-preserving).
 *
 * Anti-feedback (alpha-dimension-design-revision-20261204 §8.3): the
 * predictor is fed GLOBAL underlying prices only (never per-expiry
 * underlyings, option theo, quote center or own orders).
 */
#pragma once

#include "pricing/IPricerCapabilities.h"
#include "config/ConfigDiagnostics.h"
#include "config/ComponentSchemas.h"
#include "data/OptionGrid.h"
#include "pricing/PredictionEvaluator.h"
#include "Signals/DirectionPredictor.h"
#include "Signals/SignalFactory.h"

#include "WTSLogger.h"
#include "WTSVariant.hpp"

#include <cmath>
#include <memory>
#include <string>

namespace wt_option {

class SignalHost {
public:
    /// Load alpha/risk signals from `signals.alpha[]` / `signals.risk[]` into
    /// the pricer.  P1 rules (alpha-dimension-design-revision-20261204):
    /// an enabled-but-uncreatable signal under signals.strict (default true)
    /// degrades alpha EXPLICITLY to off (forceAlphaOff), never a silent
    /// fallback to legacy; an all-disabled section means alpha OFF.
    void setupSignals(wtp::WTSVariant* cfg, IStrategyPricer* pricer, ParseDiagnostics* diag = nullptr) {
        if (!pricer || !cfg) return;

        WTSVariant* sigCfg = cfg->get("signals");
        if (!sigCfg) {
            WTSLogger::log_by_cat("om_signal", LL_INFO,
                "No signals config (alpha.mode resolves per config; legacy wgt_* "
                "path stays available)");
            return;
        }

        ParseDiagnostics localDiag;
        if (!diag) diag = &localDiag;
        if (const auto* ks = schema::forSection("signals")) checkUnknownKeys(sigCfg, "signals", *ks, *diag);

        std::vector<IAlphaSignal::Ptr> alphaSignals;
        WTSVariant* alphaArr = sigCfg->get("alpha");
        if (alphaArr && alphaArr->isArray()) {
            const bool strict = sigCfg->has("strict") ? sigCfg->getBoolean("strict") : true;
            for (uint32_t i = 0; i < alphaArr->size(); i++) {
                WTSVariant* s = alphaArr->get(i);
                if (const auto* ks = schema::forSection("signals.alpha[]")) checkUnknownKeys(s, "signals.alpha[]", *ks, *diag);
                if (!s->getBoolean("enable")) continue;
                std::string type = s->getCString("type");
                auto sig = SignalFactory::instance().createAlpha(type);
                if (sig) {
                    sig->init(s->get("params"));
                    alphaSignals.push_back(sig);
                    WTSLogger::log_by_cat("om_signal", LL_INFO,
                        "Alpha signal loaded: {} weight={}", type, sig->getWeight());
                } else {
                    WTSLogger::log_by_cat("om_signal", LL_ERROR,
                        "Alpha signal NOT FOUND: {} — config asks for an enabled "
                        "signal that does not exist", type);
                    if (strict) {
                        // Explicit degrade to OFF; never fall back to legacy alpha.
                        alphaSignals.clear();
                        pricer->forceAlphaOff();
                        WTSLogger::log_by_cat("om_signal", LL_ERROR,
                            "Alpha degraded to OFF (signals.strict=true): refuse "
                            "to run with a partially-loaded signal set");
                        break;
                    }
                }
            }
            if (alphaSignals.empty()
                    && pricer->effectiveAlphaMode() == AlphaMode::Signals) {
                WTSLogger::log_by_cat("om_signal", LL_INFO,
                    "signals.alpha present but no signal enabled/loaded — alpha is OFF "
                    "(signals mode never falls back to legacy alpha)");
            }
        }

        std::vector<IRiskSignal::Ptr> riskSignals;
        WTSVariant* riskArr = sigCfg->get("risk");
        if (riskArr && riskArr->isArray()) {
            for (uint32_t i = 0; i < riskArr->size(); i++) {
                WTSVariant* s = riskArr->get(i);
                if (const auto* ks = schema::forSection("signals.risk[]")) checkUnknownKeys(s, "signals.risk[]", *ks, *diag);
                if (!s->getBoolean("enable")) continue;
                std::string type = s->getCString("type");
                auto sig = SignalFactory::instance().createRisk(type);
                if (sig) {
                    sig->init(s->get("params"));
                    riskSignals.push_back(sig);
                    WTSLogger::log_by_cat("om_signal", LL_INFO, "Risk signal loaded: {}", type);
                } else {
                    WTSLogger::log_by_cat("om_signal", LL_WARN,
                        "Risk signal not found: {}", type);
                }
            }
        }

        pricer->setAlphaSignals(std::move(alphaSignals));
        pricer->setRiskSignals(std::move(riskSignals));
    }

    /// Load the underlying-direction predictor from `predictor.
    /// underlying_direction` (default off).  Owns the predictor instance.
    void setupPredictor(wtp::WTSVariant* cfg) {
        if (!cfg) return;

        WTSVariant* predCfg = cfg->get("predictor");
        WTSVariant* udCfg = predCfg ? predCfg->get("underlying_direction") : nullptr;
        if (!udCfg) {
            WTSLogger::log_by_cat("om_signal", LL_INFO,
                "No predictor.underlying_direction config — AtmSig forecast slot "
                "stays empty (AtmSig alpha contributes 0)");
            return;
        }
        if (!udCfg->getBoolean("enable")) {
            WTSLogger::log_by_cat("om_signal", LL_INFO,
                "predictor.underlying_direction.enable=false — AtmSig forecast "
                "slot stays empty");
            return;
        }

        std::string type = udCfg->getCString("type");
        auto pred = createDirectionPredictor(type);
        if (!pred) {
            WTSLogger::log_by_cat("om_signal", LL_ERROR,
                "predictor.underlying_direction type '{}' not found — no "
                "forecast will be published (AtmSig alpha stays 0)", type);
            m_dirPredLoadError = std::string("unknown predictor type '") + type + "'";
            return;
        }
        // T4.1 (remediation): an init failure (bad model file, schema
        // mismatch, invalid params) must NOT be masked by a "loaded" log —
        // the instance is dropped and an explicit load_error state is kept
        // for the strategy/UI (T4.2 states).
        if (!pred->init(udCfg->get("params"))) {
            WTSLogger::log_by_cat("om_signal", LL_ERROR,
                "predictor.underlying_direction '{}' init FAILED (model file "
                "or params invalid) — forecast slot stays EMPTY (load_error), "
                "AtmSig alpha stays 0", type);
            m_dirPredLoadError = std::string("init failed for '") + type + "'";
            return;
        }
        m_dirPredLoadError.clear();
        m_dirPredictor = std::move(pred);
        WTSLogger::log_by_cat("om_signal", LL_INFO,
            "Direction predictor loaded: {} (forecast slot live; AtmSigSignal "
            "consumes it with its own max_pred_bps clamp)", type);
    }

    bool hasPredictor() const { return m_dirPredictor != nullptr; }
    DirectionPredictor::Ptr dirPredictor() const { return m_dirPredictor; }
    /// T4.1: empty = OK; non-empty = explicit load error ("load_error" state
    /// for T4.2 UI states / diagnostics).
    const std::string& dirPredictorLoadError() const { return m_dirPredLoadError; }

    /// §2.7 alpha 标定闭环: feed the direction predictor's forecasts to a
    /// PredictionEvaluator so ema_slope accuracy (hit rate / MAE) can be
    /// calibrated before the AtmSig gray release.  The evaluator resolves
    /// against the realized underlying price.
    void setPredictionEvaluator(PredictionEvaluator* pe) { m_predEval = pe; }

    /// Evaluator sampling interval (seconds; default 0.2s = 5 samples/s).
    /// Only throttles PredictionEvaluator recording — the grid forecast slot
    /// is still refreshed on every underlying tick.  <=0 samples every tick.
    void setEvalSampleIntervalSec(double v) { m_evalSampleIntervalSec = v; }

    /// Feed the predictor with the GLOBAL underlying price (tick path).
    void onUnderlyingTick(double nowSec, double price) {
        if (m_dirPredictor && price > 0)
            m_dirPredictor->onUnderlyingTick(nowSec, price);
    }

    /// Publish the bounded forecast into the grid's AtmSig slot (tick path).
    /// Even a zero/0-confidence forecast is published: it overwrites the slot
    /// and (with the horizon expiry) guarantees a stalled predictor can never
    /// leave a stale directional alpha in the quote center.
    void publishForecast(double nowSec, OptionGrid* grid) {
        if (!m_dirPredictor || !grid) return;

        const auto fc = m_dirPredictor->forecast(nowSec);
        grid->setAtmSigForecast(fc.expected_move_bps, nowSec, fc.horizon_sec);

        // §2.7: score the forecast (predictedForward = und * (1 + bps*1e-4))
        // against the realized underlying for the calibration report.
        // Throttled (default 200ms): a 30s-horizon forecast does not need a
        // new evaluator sample on every tick of a fast underlying feed.
        if (m_predEval && (m_evalSampleIntervalSec <= 0.0
                           || nowSec < m_lastEvalSampleSec
                           || nowSec - m_lastEvalSampleSec >= m_evalSampleIntervalSec)) {
            m_lastEvalSampleSec = nowSec;
            const double und = grid->getUnderlyingPrice();
            if (und > 0) {
                const double predictedForward = und * (1.0 + fc.expected_move_bps * 1e-4);
                m_predEval->onPrediction(predictedForward,
                                         fc.horizon_sec > 0 ? fc.horizon_sec : 30.0);
            }
        }

        if (nowSec - m_dirPredictorLastLogSec >= 30.0) {
            m_dirPredictorLastLogSec = nowSec;
            WTSLogger::log_by_cat("om_signal", LL_INFO,
                "DirPredictor: bps={} conf={} ready={} horizon={}s",
                fc.expected_move_bps, fc.confidence, fc.ready, fc.horizon_sec);
        }
    }

private:
    DirectionPredictorPtr m_dirPredictor;
    /// T4.1 (remediation): explicit predictor load state — empty when the
    /// predictor loaded OK, non-empty for load_error (kept even when the
    /// instance is dropped so the strategy/UI can surface it).
    std::string m_dirPredLoadError;
    double m_dirPredictorLastLogSec = -1e9;
    double m_evalSampleIntervalSec = 0.2;
    double m_lastEvalSampleSec = -1e9;
    PredictionEvaluator* m_predEval = nullptr;   // §2.7 (not owned)
};

} // namespace wt_option
