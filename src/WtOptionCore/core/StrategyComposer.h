/*!
 * \file StrategyComposer.h
 * \brief Composition root for strategy components (Phase B).
 *
 * Owns the pricer object-graph assembly that used to live inline in
 * HftOptionStrategy::setupPricer: pricer config parsing, OptionPricer2
 * creation, ComponentCatalog dispatch, fit interval wiring, and the
 * `{ type: ... }` self-describing subtree (with legacy compatibility).
 */
#pragma once

#include "ComponentCatalog.h"
#include "config/PricerConfigLoader.h"
#include "Scanners/ScannerConfigLoader.h"
#include "SignalHost.h"
#include "config/ConfigDiagnostics.h"
#include "pricing/IPricerCapabilities.h"
#include "data/OptionGrid.h"
#include "risk/OptionRisk.h"
#include "WTSVariant.hpp"

#include <memory>
#include <string>
#include <vector>

namespace wt_option {

struct PricerBuildResult {
    PricerBundle bundle;
    OptionPricer2Ptr blackPricer;
    OptionPricer2Config optionPricer2Config;   // value copy for strategy-side forward/fitter setup
    std::function<void(uint32_t)> onOrderTerminal;   // non-null only for pricers needing terminal events
    std::string volFitMode = "async";
    CompositePricerParseResult copRes;
    GammaScalpConfig gsCfg;
    std::string pricerType = "composite_mm";
};

class StrategyComposer {
public:
    /// Build the pricer object graph from the strategy config.
    /// `gsCfgNode` = legacy top-level `gammascalp:` section (compatibility
    /// shim; warns deprecated when pricer.type=gammascalp).
    /// `enabledExpiries` = expiries with ec.enable=true — T2.1 (remediation):
    /// the composer delivers the gamma config to every enabled expiry via
    /// setExpiryConfig (Step-2 regression: delivery was dropped, gamma quotes
    /// stayed empty because m_expiryConfigs was always empty).
    static PricerBuildResult buildPricer(
        const std::shared_ptr<ComponentCatalog>& catalog,
        OptionGrid* grid, std::shared_ptr<OptionRisk> risk,
        WTSVariant* cfgRoot, WTSVariant* pCfg, bool useParallelRoot,
        const OptionConfigLoader::Values& loadValues,
        bool hasAlphaSignalsSection, WTSVariant* gsCfgNode,
        ParseDiagnostics& diag,
        GammaScalpOptionPricer::OrderSender hedgeSender = nullptr,
        GammaScalpOptionPricer::TimeProvider timeProvider = nullptr,
        const std::vector<uint32_t>& enabledExpiries = {});

    struct ScannerThrottleParams {
        double cooldownSec = 5.0;
        double refireGrowth = 0.25;
        int32_t maxActiveCombos = 3;
        double comboTimeoutSec = 0.130;
        bool comboUnwindOnFail = true;    // false = alert-only (pre-S0-4 behavior)
    };

    struct ScannerBuildResult {
        ScannerThrottleParams throttle;
        std::vector<IScanModulePtr> scanners;
        int skippedDisabled = 0;
    };

    /// Parse `scannerThrottle:` + instantiate every enabled entry in
    /// `scanners:` through the instance catalog (caller wires CTG/listeners).
    static ScannerBuildResult buildScanners(
        const std::shared_ptr<ComponentCatalog>& catalog,
        WTSVariant* cfgRoot, ParseDiagnostics& diag);

    /// Signal assembly (delegates per-signal `init(params)` to SignalHost).
    static void buildSignals(IStrategyPricer* pricer, SignalHost& host,
                             WTSVariant* cfgRoot, ParseDiagnostics& diag);
};

} // namespace wt_option
