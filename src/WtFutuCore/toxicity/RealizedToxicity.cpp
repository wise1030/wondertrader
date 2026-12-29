/*!
 * \file RealizedToxicity.cpp
 * \brief Realized Toxicity Detection Implementation
 */

#include "toxicity/RealizedToxicity.h"
#include "signals/MarketDataContext.h"
#include <cmath>

namespace futu
{

RealizedToxicity::RealizedToxicity() : _has_calibration_data(false), _cache_dirty(true) {}

//------------------------------------------------------------------------------
// Data Input
//------------------------------------------------------------------------------

void RealizedToxicity::onCalibration(const CalibrationResult& calibration)
{
    RecursiveSpinGuard _g(_lock); // 12-06 U2-2: TdSpi 写侧收编
    _latest_calibration = calibration;
    _has_calibration_data = true;
    _cache_dirty = true;
}

//------------------------------------------------------------------------------
// Cache Update
//------------------------------------------------------------------------------

void RealizedToxicity::updateCache() const
{
    RecursiveSpinGuard _g(_lock); // 12-06 U2-2: MdSpi 读侧收编 (与 onCalibration 同一把锁)
    if (!_cache_dirty)
        return;

    _cached_result = RealizedToxicityResult();

    if (_has_calibration_data) {
        _cached_result.adverse_ratio = _latest_calibration.toxicity_level;
        _cached_result.total_fills = static_cast<uint32_t>(_latest_calibration.sample_size);
        _cached_result.adverse_fills =
            static_cast<uint32_t>(_latest_calibration.sample_size * _latest_calibration.toxicity_level);
        _cached_result.avg_adverse_move = _latest_calibration.toxicity_level * 2.0;
        _cached_result.direction_bias = _latest_calibration.direction_bias;

        // Confidence based on sample size
        if (_latest_calibration.sample_size >= _cfg.min_samples) {
            double sample_confidence = std::min(1.0, _latest_calibration.sample_size / 10.0);
            _cached_result.confidence = sample_confidence * _latest_calibration.confidence;
        }

        // Decayed score: apply time decay (V8-T2: 删除内部 ×_cfg.weight --
        // 加权是门面 ToxicFlowDetector 的职责 (realized_weight),
        // 内外双重相乘使有效权重 = self_trade_weight² = 0.16, realized 通道被稀释 2.5 倍)
        if (_cached_result.confidence > 0) {
            _cached_result.decayed_score = _cached_result.adverse_ratio * _cached_result.confidence;
        }
    }

    _cache_dirty = false;
}

//------------------------------------------------------------------------------
// Analysis
//------------------------------------------------------------------------------

RealizedToxicityResult RealizedToxicity::analyze() const
{
    updateCache();
    return _cached_result;
}

double RealizedToxicity::getToxicityScore() const
{
    updateCache();
    return _cached_result.decayed_score;
}

//------------------------------------------------------------------------------
// Reset
//------------------------------------------------------------------------------

void RealizedToxicity::reset()
{
    RecursiveSpinGuard _g(_lock); // 12-06 U2-2
    _has_calibration_data = false;
    _cache_dirty = true;
    _cached_result = RealizedToxicityResult();
}

} // namespace futu
