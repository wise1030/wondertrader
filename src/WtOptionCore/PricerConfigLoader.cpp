#include "PricerConfigLoader.h"
#include "ComponentSchemas.h"
#include "Signals/AlphaMode.h"
#include "WTSLogger.h"

namespace wt_option {

// ============================================================================
// OptionPricer2 (theoretical pricer + vol curve + fitter)
// ============================================================================
OptionPricer2Config parseOptionPricer2Config(
    WTSVariant* pCfg0, bool useParallelRoot,
    std::string& volFitMode, ParseDiagnostics& diag)
{
    OptionPricer2Config p2cfg;
    volFitMode = "async";
    p2cfg.enable_fitter = false;
    p2cfg.use_parallel_for = useParallelRoot;

    if (!pCfg0) return p2cfg;


    WTSVariant* bcCfg0 = pCfg0->get("blackCalc");
    if (bcCfg0) {
        if (const auto* ks = schema::forSection("pricer.blackCalc")) checkUnknownKeys(bcCfg0, "pricer.blackCalc", *ks, diag);
        WTSVariant* vcCfg0 = bcCfg0->get("volCurve");
        if (vcCfg0) {
            if (const auto* ks = schema::forSection("pricer.blackCalc.volCurve")) checkUnknownKeys(vcCfg0, "pricer.blackCalc.volCurve", *ks, diag);
            if (WTSVariant* fitterCfg = vcCfg0->get("fitter")) {
                if (const auto* ks = schema::forSection("pricer.blackCalc.volCurve.fitter")) checkUnknownKeys(fitterCfg, "pricer.blackCalc.volCurve.fitter", *ks, diag);
                if (fitterCfg->has("mode")) {
                    std::string m = fitterCfg->getCString("mode");
                    if (m == "async" || m == "sync") {
                        volFitMode = m;
                        p2cfg.enable_fitter = (m == "sync");
                    } else {
                        WTSLogger::log_by_cat("om_fit", LL_WARN,
                            "pricer.blackCalc.volCurve.fitter.mode '{}' invalid (use async|sync), defaulting to async",
                            m);
                    }
                }
                p2cfg.vol_fitting_start_time = fitterCfg->has("start_time")
                    ? fitterCfg->getDouble("start_time") : 0.0;
                p2cfg.vol_fitting_end_time = fitterCfg->has("end_time")
                    ? fitterCfg->getDouble("end_time") : 86400.0;
                p2cfg.vol_fitting_period = fitterCfg->has("period")
                    ? fitterCfg->getDouble("period") : 60.0;
                p2cfg.vol_fitting_decay_window = fitterCfg->has("decay_window")
                    ? fitterCfg->getDouble("decay_window") : 300.0;
                p2cfg.vol_fitting_threshold = fitterCfg->has("threshold")
                    ? fitterCfg->getDouble("threshold") : 0.0;
                p2cfg.vol_fitting_point_count = fitterCfg->has("point_count")
                    ? fitterCfg->getInt32("point_count") : 15;
                p2cfg.vol_fitting_to_all_expiries = fitterCfg->has("fit_all_expiries")
                    ? fitterCfg->getBoolean("fit_all_expiries") : false;
                p2cfg.atm_reanchor_period = fitterCfg->has("atm_reanchor_period")
                    ? fitterCfg->getDouble("atm_reanchor_period") : 300.0;
                p2cfg.atm_reanchor_max_step = fitterCfg->has("atm_reanchor_max_step")
                    ? fitterCfg->getDouble("atm_reanchor_max_step") : 0.05;
                if (WTSVariant* threshCfg = fitterCfg->get("good_points_thresh")) {
                    if (threshCfg->isArray()) {
                        for (uint32_t i = 0; i < threshCfg->size(); i++) {
                            WTSVariant* item = threshCfg->get(i);
                            if (item && item->has("days") && item->has("thresh")) {
                                if (const auto* ks = schema::forSection("pricer.blackCalc.volCurve.fitter.good_points_thresh[]")) checkUnknownKeys(item, "good_points_thresh", *ks, diag);
                                p2cfg.vol_fitting_good_points_thresh[item->getInt32("days")] =
                                    item->getDouble("thresh");
                            }
                        }
                        for (const auto& [days, thresh] : p2cfg.vol_fitting_good_points_thresh) {
                            if (thresh > p2cfg.vol_fitting_point_count) {
                                WTSLogger::log_by_cat("om_fit", LL_WARN,
                                    "VolFitter: good_points_thresh[{}d]={} > point_count={} — "
                                    "readiness bar above the fit window (legal, likely unintended)",
                                    days, thresh, p2cfg.vol_fitting_point_count);
                            }
                        }
                    }
                }
            }
        }
    }
    p2cfg.trace_level = pCfg0->has("trace_level")
        ? pCfg0->getInt32("trace_level") : 0;
    p2cfg.fast_use_gamma_correction = pCfg0->has("fast_use_gamma_correction")
        ? pCfg0->getBoolean("fast_use_gamma_correction") : true;
    p2cfg.fast_full_reprice_forward_step = pCfg0->has("fast_full_reprice_forward_step")
        ? pCfg0->getDouble("fast_full_reprice_forward_step") : 0.0;

    if (bcCfg0) {
        if (WTSVariant* vc = bcCfg0->get("volCurve")) {
            if (vc->has("type")) {
                std::string t = vc->getCString("type");
                if (wt_option::isValidMainCurveType(t))
                    p2cfg.volcurve_type = t;
                else
                    WTSLogger::log_by_cat("om_fit", LL_WARN,
                        "pricer.blackCalc.volCurve.type '{}' invalid (use gvv|power)", t);
            }
            p2cfg.volcurve_beta = vc->has("beta") ? vc->getDouble("beta") : 0.0;
            p2cfg.volcurve_alpha_dn = vc->has("alpha_dn") ? vc->getDouble("alpha_dn") : -1.0;
            p2cfg.volcurve_alpha_up = vc->has("alpha_up") ? vc->getDouble("alpha_up") : -1.0;
            if (vc->has("curve2_type")) {
                std::string t = vc->getCString("curve2_type");
                if (wt_option::isValidCurve2Type(t))
                    p2cfg.curve2_type = t;
                else
                    WTSLogger::log_by_cat("om_fit", LL_WARN,
                        "pricer.blackCalc.volCurve.curve2_type '{}' invalid (use linear)", t);
            }
            p2cfg.volcurve_startup_confirm_versions =
                vc->has("startup_confirm_versions")
                    ? vc->getInt32("startup_confirm_versions") : 2;
            p2cfg.volcurve_max_age =
                vc->has("max_age") ? vc->getDouble("max_age") : 900.0;
        }
    }
    return p2cfg;
}

// ============================================================================
// CompositeOptionPricer
// ============================================================================
CompositePricerParseResult parseCompositePricerConfig(
    WTSVariant* pCfg, bool useParallelRoot,
    const OptionConfigLoader::Values& loadValues,
    bool hasAlphaSignalsSection, ParseDiagnostics& diag)
{
    CompositePricerParseResult res;
    auto& copCfg = res.copCfg;
    if (!pCfg) return res;

    // Single authority: CompositeOptionPricer owns the pricer: section keys
    if (const auto* ks = schema::forSection("pricer"))
        checkUnknownKeys(pCfg, "pricer", *ks, diag);

    copCfg.slow_compute_interval = loadValues.slowComputeInterval;
    copCfg.slow_compute_underlying_driven = loadValues.slowComputeUnderlyingDriven;
    copCfg.slow_compute_move_threshold = loadValues.slowComputeMoveThreshold;

    // T1.5 D3 (remediation): schema accepted these keys but the loader never
    // read them — config intent silently differed from the struct defaults.
    // Defaults below match CompositeOptionPricerConfig so absence keeps
    // behavior identical.
    copCfg.use_cross_expiry_corr = pCfg->has("use_cross_expiry_corr")
        ? pCfg->getBoolean("use_cross_expiry_corr") : true;
    copCfg.trade_shock_interval = pCfg->has("trade_shock_interval")
        ? pCfg->getDouble("trade_shock_interval") : 60.0;
    copCfg.panic_blackout_interval = pCfg->has("panic_blackout_interval")
        ? pCfg->getDouble("panic_blackout_interval") : 300.0;

    copCfg.wgt_vegaflow = pCfg->has("wgt_vegaflow") ? pCfg->getDouble("wgt_vegaflow") :
        (pCfg->has("alpha") ? pCfg->get("alpha")->getDouble("wgt_vegaflow") : 0.0);
    copCfg.wgt_frontfut_skew = pCfg->has("wgt_frontfut_skew") ? pCfg->getDouble("wgt_frontfut_skew") :
        (pCfg->has("alpha") ? pCfg->get("alpha")->getDouble("wgt_frontfut_skew") : 0.0);
    copCfg.wgt_deltaflow = pCfg->has("wgt_deltaflow") ? pCfg->getDouble("wgt_deltaflow") :
        (pCfg->has("alpha") ? pCfg->get("alpha")->getDouble("wgt_deltaflow") : 0.0);
    copCfg.wgt_atmsig = pCfg->has("wgt_atmsig") ? pCfg->getDouble("wgt_atmsig") :
        (pCfg->has("alpha") ? pCfg->get("alpha")->getDouble("wgt_atmsig") : 0.0);
    copCfg.wgt_rollema = pCfg->has("wgt_rollema") ? pCfg->getDouble("wgt_rollema") :
        (pCfg->has("alpha") ? pCfg->get("alpha")->getDouble("wgt_rollema") : 0.0);
    copCfg.wgt_exp_ddelta = pCfg->has("wgt_exp_ddelta") ? pCfg->getDouble("wgt_exp_ddelta") :
        (pCfg->has("alpha") ? pCfg->get("alpha")->getDouble("wgt_exp_ddelta") : 0.0);
    res.intensityEnable = pCfg->has("intensity_enable") ? pCfg->getBoolean("intensity_enable") : false;

    WTSVariant* alphaCfg = pCfg->has("alpha") ? pCfg->get("alpha") : nullptr;
    int modeInt = 0;
    bool explicitMode = false;
    if (alphaCfg) {
        if (const auto* ks = schema::forSection("pricer.alpha")) checkUnknownKeys(alphaCfg, "pricer.alpha", *ks, diag);
        if (alphaCfg->has("mode")) {
            auto am = wt_option::AlphaMode::Off;
            if (wt_option::parseAlphaMode(alphaCfg->getCString("mode"), am)) {
                modeInt = static_cast<int>(am);
                explicitMode = true;
            } else {
                WTSLogger::log_by_cat("om_fit", LL_ERROR,
                    "alpha.mode '{}' is not off|signals|legacy — treating as off",
                    alphaCfg->getCString("mode"));
                modeInt = static_cast<int>(wt_option::AlphaMode::Off);
                explicitMode = true;
            }
        }
    } else {
        modeInt = static_cast<int>(
            wt_option::resolveAlphaMode(0, hasAlphaSignalsSection));
    }

    if (wt_option::resolveAlphaMode(modeInt, hasAlphaSignalsSection)
            == wt_option::AlphaMode::Legacy && hasAlphaSignalsSection) {
        WTSLogger::log_by_cat("om_fit", LL_WARN,
            "alpha.mode=legacy while a signals.alpha section exists — "
            "signal weights are ignored and the hardcoded fallback "
            "alpha (top-level wgt_*) drives the quote center");
    }
    if (!explicitMode) {
        WTSLogger::log_by_cat("om_fit", LL_WARN,
            "alpha.mode not set — resolved to {} ({}); set alpha.mode "
            "explicitly (off|signals|legacy)",
            wt_option::alphaModeName(wt_option::resolveAlphaMode(modeInt, hasAlphaSignalsSection)),
            hasAlphaSignalsSection ? "signals.alpha section found" : "no signals.alpha section");
    }
    copCfg.alpha_mode = modeInt;

    if (alphaCfg) {
        if (WTSVariant* caps = alphaCfg->get("caps")) {
            if (const auto* ks = schema::forSection("pricer.alpha.caps")) checkUnknownKeys(caps, "pricer.alpha.caps", *ks, diag);
            copCfg.alpha_cap_vega_price  = caps->getDouble("vega_max_price");
            copCfg.alpha_cap_delta_price = caps->getDouble("delta_max_price");
            copCfg.alpha_cap_total_price = caps->getDouble("total_max_price");
        }
    }
    WTSLogger::log_by_cat("om_fit", LL_INFO,
        "Alpha mode: {} (caps price vega={} delta={} total={})",
        wt_option::alphaModeName(wt_option::resolveAlphaMode(modeInt, hasAlphaSignalsSection)),
        copCfg.alpha_cap_vega_price, copCfg.alpha_cap_delta_price,
        copCfg.alpha_cap_total_price);

    if (WTSVariant* qCfg = pCfg->get("quoting"))
        if (const auto* ks = schema::forSection("pricer.quoting")) checkUnknownKeys(qCfg, "pricer.quoting", *ks, diag);
    copCfg.sticky_base = pCfg->has("sticky_base") ? pCfg->getDouble("sticky_base") :
        (pCfg->has("quoting") ? pCfg->get("quoting")->getDouble("sticky_base") : 0.5);
    copCfg.improve_retreat_ratio = pCfg->has("improve_retreat_ratio") ? pCfg->getDouble("improve_retreat_ratio") :
        (pCfg->has("quoting") ? pCfg->get("quoting")->getDouble("improve_retreat_ratio") : 3.0);

    copCfg.hedge_ratio_delta = pCfg->has("hedge_ratio_delta") ? pCfg->getDouble("hedge_ratio_delta") : 0.0;
    copCfg.hedge_ratio_vega  = pCfg->has("hedge_ratio_vega")  ? pCfg->getDouble("hedge_ratio_vega")  : 0.0;
    copCfg.lambda_vega_decay = pCfg->has("lambda_vega_decay") ? pCfg->getDouble("lambda_vega_decay") : 0.0;
    copCfg.lambda_vega_wing  = pCfg->has("lambda_vega_wing")  ? pCfg->getDouble("lambda_vega_wing")  : 0.0;

    copCfg.risk_prem_opt     = pCfg->has("risk_prem_opt") ? pCfg->getDouble("risk_prem_opt") : 0.0;
    copCfg.risk_prem_vega    = pCfg->has("risk_prem_vega") ? pCfg->getDouble("risk_prem_vega") : 0.0;
    copCfg.risk_shift_distort_delta = pCfg->has("risk_shift_distort_delta") ? pCfg->getDouble("risk_shift_distort_delta") : 0.0;
    copCfg.risk_shift_max_delta     = pCfg->has("risk_shift_max_delta") ? pCfg->getDouble("risk_shift_max_delta") : 0.0;
    copCfg.risk_shift_distort_vega  = pCfg->has("risk_shift_distort_vega") ? pCfg->getDouble("risk_shift_distort_vega") : 0.0;
    copCfg.risk_shift_max_vega      = pCfg->has("risk_shift_max_vega") ? pCfg->getDouble("risk_shift_max_vega") : 0.0;
    copCfg.risk_shift_distort_vega_vol = pCfg->has("risk_shift_distort_vega_vol") ? pCfg->getDouble("risk_shift_distort_vega_vol") : 0.0;
    copCfg.risk_shift_max_vega_vol     = pCfg->has("risk_shift_max_vega_vol") ? pCfg->getDouble("risk_shift_max_vega_vol") : 0.0;
    copCfg.risk_shrink_start = pCfg->has("risk_shrink_start") ? pCfg->getDouble("risk_shrink_start") : 1.0;
    // N4 (2026-12-12): hard upper bound on the risk-signal widen factor that
    // multiplies our_cost (0/absent = the 5.0 default in the config struct).
    copCfg.risk_widen_max = pCfg->has("risk_widen_max") ? pCfg->getDouble("risk_widen_max") : 5.0;
    copCfg.enable_teenie_pricing = pCfg->has("enable_teenie_pricing") ? pCfg->getBoolean("enable_teenie_pricing") : false;
    copCfg.min_market_depth_qty = pCfg->has("min_market_depth_qty") ? pCfg->getDouble("min_market_depth_qty") : 0.0;

    res.garchWeight = pCfg->has("garch_weight") ? pCfg->getDouble("garch_weight") : 0.0;
    if (res.garchWeight > 0) {
        WTSLogger::log_by_cat("om_fit", LL_INFO,
            "GARCH-lite ATM-vol anchor enabled (weight={})", res.garchWeight);
    }

    if (WTSVariant* bcCfg = pCfg->get("blackCalc")) {
        if (WTSVariant* vcCfg = bcCfg->get("volCurve")) {
            copCfg.volcurve_weight = vcCfg->has("volcurve_weight")
                ? vcCfg->getDouble("volcurve_weight") : 0.0;
        }
    }
    (void)useParallelRoot;   // consumed by parseOptionPricer2Config
    return res;
}

// ============================================================================
// GammaScalpOptionPricer
// ============================================================================
GammaScalpConfig parseGammaScalpConfig(WTSVariant* gsCfgNode, ParseDiagnostics& diag,
                                       const std::string& pathLabel)
{
    GammaScalpConfig gsCfg;
    if (!gsCfgNode) return gsCfg;
    if (const auto* ks = schema::forSection("gammascalp")) checkUnknownKeys(gsCfgNode, pathLabel, *ks, diag);
    gsCfg.enable = gsCfgNode->has("enable") ? gsCfgNode->getBoolean("enable") : true;
    gsCfg.targetGamma = gsCfgNode->has("targetGamma") ? gsCfgNode->getDouble("targetGamma") : 1000.0;
    gsCfg.hedgeThresholdRisk = gsCfgNode->has("hedgeThresholdRisk") ? gsCfgNode->getDouble("hedgeThresholdRisk") : 10.0;
    gsCfg.transactionCost = gsCfgNode->has("transactionCost") ? gsCfgNode->getDouble("transactionCost") : 0.0005;
    gsCfg.impliedVolatility = gsCfgNode->has("impliedVolatility") ? gsCfgNode->getDouble("impliedVolatility") : 0.20;
    gsCfg.maxOrderSize = gsCfgNode->has("maxOrderSize") ? gsCfgNode->getInt32("maxOrderSize") : 10;
    gsCfg.deltaMin = gsCfgNode->has("deltaMin") ? gsCfgNode->getDouble("deltaMin") : 0.1;
    gsCfg.deltaMax = gsCfgNode->has("deltaMax") ? gsCfgNode->getDouble("deltaMax") : 0.9;
    gsCfg.spreadFut = gsCfgNode->has("spreadFut") ? gsCfgNode->getDouble("spreadFut") : 0.0002;
    gsCfg.spreadVol = gsCfgNode->has("spreadVol") ? gsCfgNode->getDouble("spreadVol") : 0.005;
    gsCfg.minSpread = gsCfgNode->has("minSpread") ? gsCfgNode->getDouble("minSpread") : 0.0005;
    gsCfg.shockTicks = gsCfgNode->has("shockTicks") ? gsCfgNode->getInt32("shockTicks") : 2;
    return gsCfg;
}

} // namespace wt_option
