/*!
 * \file PricerConfigLoader.h
 * \brief Component-owned config parsers (Phase A: extracted from
 *        HftOptionStrategy::setupPricer with zero behavior change).
 */
#pragma once

#include "pricing/CompositeOptionPricer.h"
#include "pricing/GammaScalpOptionPricer.h"
#include "OptionConfigLoader.h"
#include "ConfigDiagnostics.h"
#include "WTSVariant.hpp"

#include <string>

namespace wt_option {

struct CompositePricerParseResult {
    CompositeOptionPricerConfig copCfg;
    bool intensityEnable = false;
    double garchWeight = 0.0;
};

/// Parse OptionPricer2 (theoretical pricer + vol curve + fitter) config.
/// `pCfg0` = root `pricer:` node (or strategy root for legacy flat layout).
/// Outputs `volFitMode` ("async" default | "sync").
OptionPricer2Config parseOptionPricer2Config(
    WTSVariant* pCfg0, bool useParallelRoot,
    std::string& volFitMode, ParseDiagnostics& diag);

/// Parse CompositeOptionPricer config. `hasAlphaSignalsSection` is supplied
/// by the caller (signals.alpha array lives at strategy root).
CompositePricerParseResult parseCompositePricerConfig(
    WTSVariant* pCfg, bool useParallelRoot,
    const OptionConfigLoader::Values& loadValues,
    bool hasAlphaSignalsSection, ParseDiagnostics& diag);

/// Parse GammaScalp private config (`gammascalp:` node, may be null).
/// T2.2: `pathLabel` distinguishes the legacy `gammascalp:` section from the
/// self-contained `pricer: { type: gammascalp }` subtree in diagnostics.
GammaScalpConfig parseGammaScalpConfig(WTSVariant* gsCfgNode, ParseDiagnostics& diag,
                                       const std::string& pathLabel = "gammascalp");

} // namespace wt_option
