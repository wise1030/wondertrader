/*!
 * \file DirectionPredictor.h
 * \brief Underlying-direction model layer (P3,
 *        analysis/alpha-dimension-design-revision-20261204.md §8).
 *
 * The predictor is a MODEL component, deliberately separate from the alpha
 * signal: HftOptionStrategy owns one instance, feeds it UNDERLYING prices
 * only, and pushes the bounded forecast into OptionGrid's forecast slot.
 * AtmSigSignal then converts the forecast to ΔF and the pricer multiplies
 * by the leg delta.
 *
 * Anti-feedback rules (§8.3): the predictor must never see the alpha-adjusted
 * quote center, our own quotes/fills, or option theo — only underlying
 * market data.
 *
 * Forecasts are explicit-unit (bps of the underlying), bounded, confidence
 * gated, warmup gated and horizon-expiring.  The strategy writes the forecast
 * into the grid slot every underlying tick; when the predictor is not ready /
 * not confident / stale it pushes 0, and the slot independently expires after
 * horizon_sec, so a stalled feed can never leave a stale directional alpha
 * in the quote center.
 */
#pragma once

#include "ISignal.h"
#include <functional>
#include <memory>
#include <string>

namespace wt_option {

struct DirectionForecast {
    /// Expected underlying move over the forecast horizon, in bps. Bounded.
    double expected_move_bps = 0.0;
    /// 0..1 significance of the signal vs its own noise estimate.
    double confidence = 0.0;
    /// Forecast validity window (seconds); the slot expires after it.
    double horizon_sec = 0.0;
    /// Warmup complete and data fresh.
    bool ready = false;
};

class DirectionPredictor {
public:
    using Ptr = std::shared_ptr<DirectionPredictor>;
    virtual ~DirectionPredictor() = default;

    virtual const std::string& getName() const = 0;
    virtual bool init(wtp::WTSVariant* cfg) = 0;

    /// Underlying market data input (last price). Timestamps are the
    /// strategy's seconds-of-day clock (same source as SignalContext.time).
    virtual void onUnderlyingTick(double nowSec, double price) = 0;

    /// Current forecast; pure read over internal state.
    virtual DirectionForecast forecast(double nowSec) const = 0;

    /// Ops diagnostics (AlphaDiag / tests): model's smoothed signal and its
    /// noise-scale estimate, both in bps. 0 when the model has no data yet.
    virtual double diagSignalBps() const { return 0.0; }
    virtual double diagNoiseBps() const { return 0.0; }

    using Creator = std::function<std::shared_ptr<DirectionPredictor>()>;
    /// Extensible predictor registry (2026-12-10): new models register one
    /// line instead of editing a hardcoded if-chain.  Config still selects
    /// by `predictor.underlying_direction.type` + `params`.
    static void registerType(const std::string& type, Creator creator);
    static std::shared_ptr<DirectionPredictor> create(const std::string& type);
};

using DirectionPredictorPtr = std::shared_ptr<DirectionPredictor>;

/// Factory: "ema_slope" (default), "linear_combo" (config-driven multi-factor
/// dot-product model, quantbox BaseModel::predict analog). Returns nullptr
/// for unknown types — the strategy treats that as a config error.
DirectionPredictorPtr createDirectionPredictor(const std::string& type);

} // namespace wt_option
