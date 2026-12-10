#include "StrategyComposer.h"

namespace wt_option {

PricerBuildResult StrategyComposer::buildPricer(
    const std::shared_ptr<ComponentCatalog>& catalog,
    OptionGrid* grid, std::shared_ptr<OptionRisk> risk,
    WTSVariant* cfgRoot, WTSVariant* pCfg, bool useParallelRoot,
    const OptionConfigLoader::Values& loadValues,
    bool hasAlphaSignalsSection, WTSVariant* gsCfgNode,
    ParseDiagnostics& diag)
{
    PricerBuildResult res;
    if (!pCfg) pCfg = cfgRoot;

    // --- Resolve pricer type: new { type: ... } first, legacy pricerType next ---
    std::string pricerType = "composite_mm";
    if (pCfg && pCfg != cfgRoot && pCfg->has("type")) {
        pricerType = pCfg->getCString("type");
        if (cfgRoot && cfgRoot->has("pricerType"))
            diag.warnDeprecated("strategy", "pricerType", "pricer.type (both set; pricer.type wins)");
    } else if (cfgRoot && cfgRoot->has("pricerType")) {
        pricerType = cfgRoot->getCString("pricerType");
        diag.warnDeprecated("strategy", "pricerType", "pricer.type");
    } else {
        diag.warnDeprecated("strategy", "(missing pricer.type)", "pricer.type (defaulting to composite_mm)");
    }
    if (pricerType == "gammascalp" && gsCfgNode) {
        diag.warnDeprecated("strategy", "gammascalp:", "pricer: { type: gammascalp, ... }");
    }
    res.pricerType = pricerType;

    // --- Shared theoretical pricer + fitter config ---
    std::string volFitMode = "async";
    auto p2cfg = parseOptionPricer2Config(pCfg, useParallelRoot, volFitMode, diag);
    res.volFitMode = volFitMode;
    res.blackPricer = std::make_shared<OptionPricer2>(p2cfg, grid, risk.get());

    double fitInterval = 60.0;
    if (WTSVariant* bcCfg = pCfg ? pCfg->get("blackCalc") : nullptr) {
        if (WTSVariant* vcCfg = bcCfg->get("volCurve")) {
            if (vcCfg->has("fitter") && vcCfg->get("fitter")->has("period"))
                fitInterval = vcCfg->get("fitter")->getDouble("period");
        }
    }

    PricerCreateInput in;
    in.grid = grid;
    in.risk = risk;
    in.blackPricer = res.blackPricer;
    in.fitInterval = fitInterval;

    if (pricerType == "gammascalp") {
        res.gsCfg = parseGammaScalpConfig(gsCfgNode, diag);
    } else {
        if (pricerType != "composite_mm" && !catalog->hasPricer(pricerType)) {
            diag.warn("pricer.type '" + pricerType + "' unknown — falling back to composite_mm");
            pricerType = "composite_mm";
            res.pricerType = pricerType;
        }
        res.copRes = parseCompositePricerConfig(
            pCfg, useParallelRoot, loadValues, hasAlphaSignalsSection, diag);
        in.copCfg = res.copRes.copCfg;
    }

    res.bundle.compute = catalog->createPricer(pricerType, in);
    // Narrow capability views — null when the concrete pricer is not MM-style.
    res.bundle.mmDriver   = std::dynamic_pointer_cast<IStrategyPricer>(res.bundle.compute);
    res.bundle.paramsSink = std::dynamic_pointer_cast<IExpiryParamsSink>(res.bundle.compute);
    res.bundle.panicLatch = std::dynamic_pointer_cast<IPanicLatchControl>(res.bundle.compute);
    return res;
}

} // namespace wt_option
