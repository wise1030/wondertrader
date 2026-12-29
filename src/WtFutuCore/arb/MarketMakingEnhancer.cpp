/*!
 * \file MarketMakingEnhancer.cpp
 * \brief Market Making Enhancement Strategy Implementation
 */
#include "arb/MarketMakingEnhancer.h"
#include <cmath>
#include <algorithm>

namespace futu
{

MarketMakingEnhancer::MarketMakingEnhancer() : _last_decay_time(0) {}

QuotingAdjustment
MarketMakingEnhancer::calculateAdjustment(const SpreadState& state, const SpreadSignal& signal, uint64_t current_time)
{
    QuotingAdjustment adj;

    // Apply decay first
    applyDecay(current_time);

    // Check confidence threshold (NaN/Inf 置信度防御)
    if (!std::isfinite(signal.confidence) || signal.confidence < _config.min_signal_confidence) {
        adj.confidence = 0;
        return adj;
    }

    double zscore = state.zscore;
    double abs_z = std::abs(zscore);

    // Calculate skew adjustment
    double skew_adj = calculateSkewAdjustment(zscore, signal.confidence);

    // Calculate spread multiplier
    double spread_mult = calculateSpreadMultiplier(zscore, signal.confidence);

    // Check for suppression
    adj.suppress_bid = shouldSuppressBid(zscore);
    adj.suppress_ask = shouldSuppressAsk(zscore);

    // Apply signal weight
    adj.bid_skew_adjustment = skew_adj * _config.signal_weight;
    adj.ask_skew_adjustment = -skew_adj * _config.signal_weight;
    adj.spread_multiplier = spread_mult;
    adj.confidence = signal.confidence;

    return adj;
}

QuotingState
MarketMakingEnhancer::applySignal(const SpreadState& state, const SpreadSignal& signal, uint64_t current_time)
{
    QuotingAdjustment adj = calculateAdjustment(state, signal, current_time);

    // Update quoting state
    _quoting_state.bid_skew += adj.bid_skew_adjustment;
    _quoting_state.ask_skew += adj.ask_skew_adjustment;
    _quoting_state.spread_multiplier = adj.spread_multiplier;
    _quoting_state.suppress_bid = adj.suppress_bid;
    _quoting_state.suppress_ask = adj.suppress_ask;

    // Clamp values
    if (!std::isfinite(_quoting_state.bid_skew))
        _quoting_state.bid_skew = 0.0;
    if (!std::isfinite(_quoting_state.ask_skew))
        _quoting_state.ask_skew = 0.0;
    if (!std::isfinite(_quoting_state.spread_multiplier))
        _quoting_state.spread_multiplier = 1.0;

    _quoting_state.bid_skew =
        std::max(-_config.max_skew_adjustment, std::min(_config.max_skew_adjustment, _quoting_state.bid_skew));
    _quoting_state.ask_skew =
        std::max(-_config.max_skew_adjustment, std::min(_config.max_skew_adjustment, _quoting_state.ask_skew));
    _quoting_state.spread_multiplier = std::min(_quoting_state.spread_multiplier, _config.max_spread_multiplier);

    _quoting_state.last_adjustment = adj.bid_skew_adjustment;
    _quoting_state.last_adjustment_time = current_time;

    _adjustment_history.push(adj.bid_skew_adjustment);

    return _quoting_state;
}

double MarketMakingEnhancer::calculateSkewAdjustment(double zscore, double confidence) const
{
    if (!std::isfinite(zscore))
        return 0.0;
    if (!std::isfinite(confidence))
        confidence = 0.0;

    double abs_z = std::abs(zscore);

    // Only adjust if above threshold
    if (abs_z < _config.skew_z_threshold)
        return 0;

    // Linear scaling based on Z-Score
    double excess = abs_z - _config.skew_z_threshold;
    double max_excess = _config.pause_z_threshold - _config.skew_z_threshold;

    double adjustment = 0.0;
    if (!std::isfinite(max_excess) || max_excess <= 1e-9) {
        // C3-02: pause_z <= skew_z 或相等时无有效线性区间 -> 直接取饱和 skew 上限, 不除 0/负值
        adjustment = _config.max_skew_adjustment;
    } else {
        adjustment = (excess / max_excess) * _config.max_skew_adjustment;
    }
    adjustment *= confidence;
    if (!std::isfinite(adjustment))
        adjustment = 0.0;

    // Sign based on Z-Score direction
    return (zscore > 0) ? -adjustment : adjustment;
}

double MarketMakingEnhancer::calculateSpreadMultiplier(double zscore, double confidence) const
{
    if (!std::isfinite(zscore))
        return 1.0;
    if (!std::isfinite(confidence))
        confidence = 0.0;

    double abs_z = std::abs(zscore);

    // Only widen if above threshold
    if (abs_z < _config.widen_z_threshold)
        return 1.0;

    // Calculate widening factor
    double excess = abs_z - _config.widen_z_threshold;
    double max_excess = _config.pause_z_threshold - _config.widen_z_threshold;

    double widening = 1.0;
    if (!std::isfinite(max_excess) || max_excess <= 1e-9) {
        // C3-02: 退化区间兜底取 max_spread_multiplier, 不除 0/负值
        widening = _config.max_spread_multiplier;
    } else {
        widening = 1.0 + (excess / max_excess) * (_config.max_spread_multiplier - 1.0);
    }
    widening = 1.0 + (widening - 1.0) * confidence;

    if (!std::isfinite(widening))
        widening = 1.0;
    const double maxMult = (std::isfinite(_config.max_spread_multiplier) && _config.max_spread_multiplier >= 1.0)
                               ? _config.max_spread_multiplier
                               : 1.0;
    return std::min(std::max(1.0, widening), maxMult);
}

bool MarketMakingEnhancer::shouldSuppressBid(double zscore) const
{
    // Suppress bid when spread is very high (expect spread to decrease)
    return zscore > _config.pause_z_threshold;
}

bool MarketMakingEnhancer::shouldSuppressAsk(double zscore) const
{
    // Suppress ask when spread is very low (expect spread to increase)
    return zscore < -_config.pause_z_threshold;
}

void MarketMakingEnhancer::applyDecay(uint64_t current_time)
{
    if (_config.decay_interval_ms == 0) {
        _last_decay_time = current_time; // 防除 0
        return;
    }
    if (_last_decay_time == 0 || current_time < _last_decay_time) {
        _last_decay_time = current_time;
        return;
    }

    uint64_t elapsed = current_time - _last_decay_time;
    if (elapsed < _config.decay_interval_ms)
        return;

    // Apply decay
    uint32_t decay_steps = elapsed / _config.decay_interval_ms;
    double decay_factor = std::pow(_config.adjustment_decay, decay_steps);

    _quoting_state.bid_skew *= decay_factor;
    _quoting_state.ask_skew *= decay_factor;

    // B10 fix: suppress is z-score-driven (set in calculateAdjustment), NOT skew-driven.
    // Decaying skew must not clear suppress — z-score may still be elevated.
    // suppress flags are recalculated each tick in calculateAdjustment().

    _last_decay_time = current_time;
}

void MarketMakingEnhancer::reset()
{
    _quoting_state = QuotingState();
    _adjustment_history.clear();
    _last_decay_time = 0;
}

} // namespace futu
