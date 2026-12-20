#include "StrategyComposer.h"

namespace wt_option {

PricerBuildResult StrategyComposer::buildPricer(
    const std::shared_ptr<ComponentCatalog>& catalog,
    OptionGrid* grid, std::shared_ptr<OptionRisk> risk,
    WTSVariant* cfgRoot, WTSVariant* pCfg, bool useParallelRoot,
    const OptionConfigLoader::Values& loadValues,
    bool hasAlphaSignalsSection, WTSVariant* gsCfgNode,
        ParseDiagnostics& diag,
        GammaScalpOptionPricer::OrderSender hedgeSender,
        GammaScalpOptionPricer::TimeProvider timeProvider,
        const std::vector<uint32_t>& enabledExpiries)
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
    res.optionPricer2Config = p2cfg;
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
        // T2.2 (remediation): gamma config source resolution — legacy top-level
        // `gammascalp:` wins when both are present (explicit priority; the
        // deprecated warn below marks it), otherwise the self-contained
        // `pricer: { type: gammascalp, ... }` subtree carries the same keys.
        WTSVariant* gsSource = gsCfgNode;
        std::string gammaPath = "gammascalp";
        if (!gsSource && pCfg && pCfg != cfgRoot) {
            gsSource = pCfg;
            gammaPath = "pricer";
        }
        res.gsCfg = parseGammaScalpConfig(gsSource, diag, gammaPath);
        if (!gsSource)
            diag.warn("pricer.type 'gammascalp' but no gammascalp config section "
                      "(legacy 'gammascalp:' or pricer-subtree keys) — pricer will "
                      "run on struct defaults and stay inert");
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

    // GammaScalp-specific wiring lives in the composer — strategy never
    // downcasts to a concrete pricer class.
    if (auto gs = std::dynamic_pointer_cast<GammaScalpOptionPricer>(res.bundle.compute)) {
        if (hedgeSender) gs->setOrderSender(std::move(hedgeSender));
        if (timeProvider) gs->setTimeProvider(std::move(timeProvider));
        gs->setFillPriceProvider([](const std::string&, bool) -> double { return 0; });
        // T2.1 (remediation): restore per-expiry config delivery (dropped in
        // Step 2). Only enabled expiries receive the config — same semantics
        // as the pre-composer wiring. Residual (checklist 17.2 A3): fill-price
        // provider is still a null stub; first-expiry-only hedging unchanged.
        for (uint32_t exp : enabledExpiries)
            gs->setExpiryConfig(exp, res.gsCfg);
        res.onOrderTerminal = [gs](uint32_t localid) { gs->onOrderTerminal(localid); };
    }
    return res;
}

// ============================================================================
// Phase C: scanners + signals assembly
// ============================================================================
StrategyComposer::ScannerBuildResult StrategyComposer::buildScanners(
    const std::shared_ptr<ComponentCatalog>& catalog,
    WTSVariant* cfgRoot, ParseDiagnostics& diag)
{
    ScannerBuildResult res;
    if (!cfgRoot) return res;

    if (WTSVariant* tCfg = cfgRoot->get("scannerThrottle")) {
        if (const auto* ks = schema::forSection("scannerThrottle")) checkUnknownKeys(tCfg, "scannerThrottle", *ks, diag);
        res.throttle.cooldownSec = tCfg->has("cooldownSec") ? tCfg->getDouble("cooldownSec") : 5.0;
        res.throttle.refireGrowth = tCfg->has("refireGrowth") ? tCfg->getDouble("refireGrowth") : 0.25;
        res.throttle.maxActiveCombos = tCfg->has("maxActiveCombos") ? tCfg->getInt32("maxActiveCombos") : 3;
        res.throttle.comboTimeoutSec = tCfg->has("comboTimeoutMs")
            ? tCfg->getDouble("comboTimeoutMs") / 1000.0 : 0.130;
        res.throttle.comboUnwindOnFail = tCfg->has("comboUnwindOnFail")
            ? tCfg->getBoolean("comboUnwindOnFail") : true;
    }

    WTSVariant* scannersCfg = cfgRoot->get("scanners");
    if (!scannersCfg || !scannersCfg->isArray()) return res;

    for (uint32_t i = 0; i < scannersCfg->size(); i++) {
        WTSVariant* sCfg = scannersCfg->get(i);
        if (!sCfg) continue;
        if (sCfg->has("enable") && !sCfg->getBoolean("enable")) {
            ++res.skippedDisabled;
            continue;   // B09 fix: was inverted
        }
        std::string type = sCfg->getCString("type");
        auto config = parseScannerConfig(sCfg, diag);
        auto scanner = catalog->createScanner(type, config);
        if (scanner) {
            scanner->setEnabled(config.enabled);
            for (const auto& [exp, ov] : config.expiryOverrides)
                scanner->setExpiryEnabled(exp, ov.enabled);
            res.scanners.push_back(scanner);
            WTSLogger::log_by_cat("om_signal", LL_INFO,
                "Scanner loaded: {} type={}", config.name, type);
        } else {
            WTSLogger::log_by_cat("om_signal", LL_ERROR,
                "Scanner NOT FOUND: {} (scanner factory has no registered types — "
                "scanner subsystem is currently DISABLED, config ignored)", type);
        }
    }
    return res;
}

void StrategyComposer::buildSignals(IStrategyPricer* pricer, SignalHost& host,
                                    WTSVariant* cfgRoot, ParseDiagnostics& diag)
{
    host.setupSignals(cfgRoot, pricer, &diag);
}

} // namespace wt_option
