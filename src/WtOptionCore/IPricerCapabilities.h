/*!
 * \file IPricerCapabilities.h
 * \brief Value objects + narrow capability interfaces for strategy pricers.
 *
 * Phase A introduces the value objects (ExpiryParams / CompositeHotParams)
 * so HftOptionStrategy's hot-param replay pushes ONE cohesive struct instead
 * of ~18 fragmented setters (zero behavior change).
 * Phase B adds the three narrow capability interfaces so the strategy drops
 * all 40 direct CompositeOptionPricer calls without a god interface.
 */
#pragma once

#include <cstdint>
#include <vector>

namespace wt_option {

/// Per-expiry risk / quoting parameters (config baseline + hot overrides
/// already merged by the caller).
struct ExpiryParams {
    double deltaMin = 0.0, deltaMax = 1.0;
    double sprdFwd = 0.0, sprdAtm = 0.0, sprdCorr = 0.0, sprdFut = 0.0;
    int32_t maxQsize = 0;
    int32_t maxPosStk = 0, maxPosOpt = 0, maxPosFut = 0;
    int32_t minQuoteQty = 0;
    bool autoClose = false;
    int32_t closePosThresh = 1;
    double targDelta = 0.0, targVega = 0.0;
};

/// Global hot-updatable quoting/risk-shift/alpha-fallback parameters.
struct CompositeHotParams {
    bool hasLegacyAlphaWeights = false;
    double wgtVegaflow = 0.0, wgtFrontfutSkew = 0.0, wgtDeltaflow = 0.0;
    double wgtAtmsig = 0.0, wgtRollema = 0.0;

    double gvvWeightDefault = 0.0;
    double stickyBase = 0.5;
    double improveRetreatRatio = 3.0;
    int32_t tradeShockTicks = 2;

    double riskShiftDistortDelta = 0.0, riskShiftMaxDelta = 0.0;
    double riskShiftDistortVega = 0.0, riskShiftMaxVega = 0.0;
    double riskShrinkStart = 1.0;
    double riskShiftDistortVegaVol = 0.0, riskShiftMaxVegaVol = 0.0;
};

} // namespace wt_option
