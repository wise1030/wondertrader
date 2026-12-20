/*!
 * \file IPricerCapabilities.h
 * \brief Value objects + narrow capability interfaces for strategy pricers.
 *
 * Phase A introduced the value objects (ExpiryParams / CompositeHotParams).
 * Phase B introduces the three narrow capability interfaces so
 * HftOptionStrategy drops all direct CompositeOptionPricer calls WITHOUT
 * a god interface (quantbox's IOptionPricer has 29 virtuals — we keep
 * strongly-typed configs and split by actual call domain).
 */
#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "IOptionPricer.h"
#include "data/IOptionGridListener.h"
#include "Signals/AlphaMode.h"
#include "Signals/ISignal.h"

namespace wt_option {

struct OrderStub;
using OrderStubPtr = std::shared_ptr<OrderStub>;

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

// ---------------------------------------------------------------------------
// Narrow capability interfaces (Phase B)
// ---------------------------------------------------------------------------

/// ① Strategy drive loop & signal host (8 methods total).
struct IStrategyPricer : public IOptionPricer, public OptionGridListener {
    virtual void setTime(double t) = 0;
    virtual void setMarketTime(uint64_t nowMs, uint64_t staleTimeoutMs) = 0;
    virtual const std::vector<IAlphaSignal::Ptr>& getAlphaSignals() const = 0;
    virtual const std::vector<IRiskSignal::Ptr>& getRiskSignals() const = 0;
    virtual void triggerOnFill(const OrderStubPtr& order, double fill_px, uint32_t fill_qty) = 0;
    virtual double riskTolDelta() const = 0;
    virtual AlphaMode effectiveAlphaMode() const = 0;
    virtual void setIntensityMultiplier(uint32_t exp, double m) = 0;
    virtual void applyHotParams(const CompositeHotParams& p) = 0;
    virtual void forceAlphaOff() = 0;
    virtual void setAlphaSignals(std::vector<IAlphaSignal::Ptr> sigs) = 0;
    virtual void setRiskSignals(std::vector<IRiskSignal::Ptr> sigs) = 0;
};

/// ② Per-expiry parameter push (2 methods).
struct IExpiryParamsSink {
    virtual ~IExpiryParamsSink() = default;
    virtual void applyExpiryParams(uint32_t exp, const ExpiryParams& p, bool createIfMissing) = 0;
    virtual void setExpiryEnabled(uint32_t exp, bool enable) = 0;
    virtual void setGvvWeightPerExpiry(uint32_t exp, double w) = 0;
};

/// ③ Risk panic-latch control (1 method).
struct IPanicLatchControl {
    virtual ~IPanicLatchControl() = default;
    virtual void clearPanicLatch() = 0;
};

/// Composition product handed back by StrategyComposer.
struct PricerBundle {
    std::shared_ptr<IOptionPricer>      compute;      // every pricer type has this
    std::shared_ptr<IStrategyPricer>    mmDriver;     // MM-style pricers only (null for gammascalp)
    std::shared_ptr<IExpiryParamsSink>  paramsSink;   // may be null
    std::shared_ptr<IPanicLatchControl> panicLatch;   // may be null
};

} // namespace wt_option
