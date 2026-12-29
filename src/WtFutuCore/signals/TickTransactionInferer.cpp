/*!
 * \file TickTransactionInferer.cpp
 * \brief Implementation of Tick-Level Transaction Inference
 */
#include "signals/TickTransactionInferer.h"
#include "infra/FutuTime.h"
#include "signals/ISignalSource.h" // kSignalGapGuardMs (V10-P2-4)
#include "../../Includes/WTSDataDef.hpp"
#include "../../Includes/WTSContractInfo.hpp"
#include "../../Share/TimeUtils.hpp"
#include <cmath>
#include <algorithm>

NS_WTP_BEGIN
class WTSTickData;
NS_WTP_END

namespace futu
{

//------------------------------------------------------------------------------
// Constructor
//------------------------------------------------------------------------------

TickTransactionInferer::TickTransactionInferer() : _large_volume(0), _total_volume(0) {}

//------------------------------------------------------------------------------
// Reset
//------------------------------------------------------------------------------

void TickTransactionInferer::reset()
{
    _prev_state = TickState();
    _inference_history.clear();
    resetAccumulation();
}

void TickTransactionInferer::resetAccumulation()
{
    _accumulated.reset();
    _large_volume = 0;
    _total_volume = 0;
}

//------------------------------------------------------------------------------
// Main Inference Logic
//------------------------------------------------------------------------------

InferredTransaction TickTransactionInferer::inferFromTick(wtp::WTSTickData* tick)
{
    if (!tick) {
        return InferredTransaction();
    }

    auto& tickStruct = tick->getTickStruct();

    return inferFromTick(tickStruct.bid_prices[0],
                         tickStruct.ask_prices[0],
                         tickStruct.bid_qty[0],
                         tickStruct.ask_qty[0],
                         tickStruct.price,
                         tickStruct.total_volume,
                         futu::linearMsOfDay(tickStruct.action_time)); // tick 边界一次转线性 ms
}

InferredTransaction TickTransactionInferer::inferFromTick(double bid_px,
                                                          double ask_px,
                                                          double bid_vol,
                                                          double ask_vol,
                                                          double last_price,
                                                          double last_vol,
                                                          uint64_t ts_ms)
{
    const uint64_t timestamp = ts_ms; // 契约: 当日线性毫秒
    InferredTransaction result;
    result.price = last_price;
    result.timestamp = timestamp;

    // First tick - no previous state to compare
    if (!_prev_state.initialized) {
        _prev_state.bid_px = bid_px;
        _prev_state.ask_px = ask_px;
        _prev_state.bid_vol = bid_vol;
        _prev_state.ask_vol = ask_vol;
        _prev_state.last_price = last_price;
        _prev_state.timestamp = timestamp;
        _prev_state.initialized = true;
        result.method = InferenceMethod::UNKNOWN;
        result.confidence = 0;
        return result;
    }

    // V10-P2-4: 跨间隙/跨日守卫 —— 休市重开或换日(ts_ms 为当日线性毫秒域,
    // 跨日回绕 ts<prev)的陈旧档位差分会把整档挂单量推断为一笔高置信"大单",
    // 污染 large_trade_ratio/trade 毒性通道。丢帧并重置 prev-state。
    {
        const bool forward_gap =
            (timestamp > _prev_state.timestamp && timestamp - _prev_state.timestamp > kSignalGapGuardMs);
        const bool day_rollover = (timestamp < _prev_state.timestamp);
        if (forward_gap || day_rollover) {
            _prev_state.bid_px = bid_px;
            _prev_state.ask_px = ask_px;
            _prev_state.bid_vol = bid_vol;
            _prev_state.ask_vol = ask_vol;
            _prev_state.last_price = last_price;
            _prev_state.timestamp = timestamp;
            if (day_rollover) {
                // 线性 ms 是当日内域，跨日回绕后昨日记录 timestamp 大于新 current_time，
                // 仅靠 oldest < window_start 永不淘汰 -> 跨日显式清空累计与窗口。
                _inference_history.clear();
                resetAccumulation();
            }
            result.method = InferenceMethod::UNKNOWN;
            result.confidence = 0;
            return result;
        }
    }

    // Calculate changes
    double bid_vol_change = _prev_state.bid_vol - bid_vol; // Positive = volume removed
    double ask_vol_change = _prev_state.ask_vol - ask_vol; // Positive = volume removed
    double price_change = last_price - _prev_state.last_price;

    // Detect method and direction
    result.method =
        detectMethod(bid_px, ask_px, _prev_state.bid_px, _prev_state.ask_px, last_price, _prev_state.last_price);

    // Calculate inferred volume
    result.volume = calculateInferredVolume(bid_vol,
                                            _prev_state.bid_vol,
                                            ask_vol,
                                            _prev_state.ask_vol,
                                            last_vol // Using total volume change would be better if available
    );

    // Calculate confidence
    result.confidence = calculateConfidence(result.method, bid_vol_change, ask_vol_change, price_change);

    // Determine direction based on method
    switch (result.method) {
    case InferenceMethod::ASK_DEPLETION:
        // Sell-side volume removed = aggressive buying
        result.is_buy_initiated = true;
        result.is_sell_initiated = false;
        break;

    case InferenceMethod::BID_DEPLETION:
        // Buy-side volume removed = aggressive selling
        result.is_buy_initiated = false;
        result.is_sell_initiated = true;
        break;

    case InferenceMethod::PRICE_UP:
    case InferenceMethod::SPREAD_CROSS_UP:
        // Price moved up = buy-initiated
        result.is_buy_initiated = true;
        result.is_sell_initiated = false;
        break;

    case InferenceMethod::PRICE_DOWN:
    case InferenceMethod::SPREAD_CROSS_DOWN:
        // Price moved down = sell-initiated
        result.is_buy_initiated = false;
        result.is_sell_initiated = true;
        break;

    case InferenceMethod::VOLUME_SURGE:
        // Large volume - need to infer from price direction
        if (price_change > 0) {
            result.is_buy_initiated = true;
            result.is_sell_initiated = false;
        } else if (price_change < 0) {
            result.is_buy_initiated = false;
            result.is_sell_initiated = true;
        }
        break;

    default:
        // UNKNOWN - cannot determine
        result.is_buy_initiated = false;
        result.is_sell_initiated = false;
        break;
    }

    // Update previous state
    _prev_state.bid_px = bid_px;
    _prev_state.ask_px = ask_px;
    _prev_state.bid_vol = bid_vol;
    _prev_state.ask_vol = ask_vol;
    _prev_state.last_price = last_price;
    _prev_state.timestamp = timestamp;

    // Update accumulation if we have a direction
    if (result.confidence >= _config.min_confidence) {
        updateAccumulation(result);
    }

    return result;
}

//------------------------------------------------------------------------------
// Method Detection
//------------------------------------------------------------------------------

InferenceMethod TickTransactionInferer::detectMethod(
    double bid_px, double ask_px, double prev_bid_px, double prev_ask_px, double last_price, double prev_last_price)
{
    double price_change = last_price - prev_last_price;
    double tick_size = (_config.tick_size > 0.0) ? _config.tick_size : 1.0;

    //==========================================================================
    // Lee-Ready 算法（优先级最高）
    // 1. 如果成交价 >= ask1，则为买方发起
    // 2. 如果成交价 <= bid1，则为卖方发起
    //==========================================================================

    // 价格在卖一价或之上 -> 买方发起
    if (last_price >= ask_px - tick_size * 0.1) {
        return InferenceMethod::SPREAD_CROSS_UP;
    }

    // 价格在买一价或之下 -> 卖方发起
    if (last_price <= bid_px + tick_size * 0.1) {
        return InferenceMethod::SPREAD_CROSS_DOWN;
    }

    //==========================================================================
    // 价格穿越价差（从一侧到另一侧）
    //==========================================================================
    if (prev_last_price > 0) {
        // 从买方穿越到卖方
        if (prev_last_price <= prev_ask_px && last_price > ask_px) {
            return InferenceMethod::SPREAD_CROSS_UP;
        }
        // 从卖方穿越到买方
        if (prev_last_price >= prev_bid_px && last_price < bid_px) {
            return InferenceMethod::SPREAD_CROSS_DOWN;
        }
    }

    //==========================================================================
    // Tick Rule: 价格变化方向
    //==========================================================================
    if (price_change > tick_size * 0.5) {
        return InferenceMethod::PRICE_UP;
    }
    if (price_change < -tick_size * 0.5) {
        return InferenceMethod::PRICE_DOWN;
    }

    //==========================================================================
    // 盘口消耗（价格不变时的备选方法）
    //==========================================================================
    // Bid 价格下移（新买一价）-> 卖方消耗
    if (bid_px < prev_bid_px - tick_size * 0.5) {
        return InferenceMethod::BID_DEPLETION;
    }

    // Ask 价格上移（新卖一价）-> 买方消耗
    if (ask_px > prev_ask_px + tick_size * 0.5) {
        return InferenceMethod::ASK_DEPLETION;
    }

    return InferenceMethod::UNKNOWN;
}

//------------------------------------------------------------------------------
// Confidence Calculation
//------------------------------------------------------------------------------

double TickTransactionInferer::calculateConfidence(InferenceMethod method,
                                                   double bid_vol_change,
                                                   double ask_vol_change,
                                                   double price_change)
{
    double confidence = 0.0;
    double tick_size = (_config.tick_size > 0.0) ? _config.tick_size : 1.0;

    switch (method) {
    case InferenceMethod::ASK_DEPLETION:
        // Higher volume depletion = higher confidence
        if (ask_vol_change > 0) {
            confidence = std::min(1.0, ask_vol_change / 100.0);
        }
        break;

    case InferenceMethod::BID_DEPLETION:
        if (bid_vol_change > 0) {
            confidence = std::min(1.0, bid_vol_change / 100.0);
        }
        break;

    case InferenceMethod::PRICE_UP:
    case InferenceMethod::PRICE_DOWN:
        // Larger price move = higher confidence
        {
            double abs_move = std::abs(price_change) / tick_size;
            confidence = std::min(1.0, abs_move / 2.0);
        }
        break;

    case InferenceMethod::SPREAD_CROSS_UP:
    case InferenceMethod::SPREAD_CROSS_DOWN:
        // Spread cross confidence should be volume-weighted.
        // 旧代码固定 0.9 — 在窄 spread + bid-ask bounce 下,
        // 小单在 ask/bid 成交也被高置信度判定为方向性,
        // 导致 TradeFlow IC=-0.83 (反向).
        // 修复: 用盘口消耗量缩放置信度.
        //   大单消耗 ask(>20手) → 高置信度(真实买方)
        //   小单在 ask(<=5手) → 低置信度(可能 bounce)
        {
            double max_depletion = std::max(bid_vol_change, ask_vol_change);
            if (max_depletion > 0) {
                // 量加权: 5 手以下 0.2, 20 手以上 0.9
                confidence = std::clamp(0.2 + max_depletion / 30.0, 0.2, 0.9);
            } else {
                // 无盘口消耗数据 → 保守低置信度
                confidence = 0.3;
            }
        }
        break;

    case InferenceMethod::VOLUME_SURGE:
        confidence = 0.6;
        break;

    default:
        confidence = 0.0;
        break;
    }

    // Boost confidence if both volume and price signals agree
    if (method == InferenceMethod::ASK_DEPLETION && price_change > 0) {
        confidence = std::min(1.0, confidence + 0.2);
    }
    if (method == InferenceMethod::BID_DEPLETION && price_change < 0) {
        confidence = std::min(1.0, confidence + 0.2);
    }

    return confidence;
}

//------------------------------------------------------------------------------
// Volume Calculation
//------------------------------------------------------------------------------

double TickTransactionInferer::calculateInferredVolume(
    double bid_vol, double prev_bid_vol, double ask_vol, double prev_ask_vol, double last_vol)
{
    // Calculate volume depleted from each side
    double bid_depletion = std::max(0.0, prev_bid_vol - bid_vol);
    double ask_depletion = std::max(0.0, prev_ask_vol - ask_vol);

    // Use the larger depletion as the inferred volume
    double inferred = std::max(bid_depletion, ask_depletion);

    // If both sides have depletion, take the sum (crossing trades)
    if (bid_depletion > 0 && ask_depletion > 0) {
        inferred = bid_depletion + ask_depletion;
    }

    // If we have total volume change, use that as an upper bound
    // Note: This requires maintaining prev_total_vol
    // For now, we use the inferred value directly

    return inferred;
}

//------------------------------------------------------------------------------
// Accumulation Update
//------------------------------------------------------------------------------

void TickTransactionInferer::updateAccumulation(const InferredTransaction& trans)
{
    // Prune old records first
    pruneHistory(trans.timestamp);

    // Calculate signed volume
    double signed_vol = trans.volume * trans.confidence;
    if (trans.is_sell_initiated) {
        signed_vol = -signed_vol;
    } else if (!trans.is_buy_initiated) {
        // No direction, skip
        return;
    }

    // Record to history
    InferenceRecord record;
    record.signed_volume = signed_vol;
    record.volume = trans.volume; // 原始量: _total/_large 桶按此对称增减 (V8-R3 泄漏修复)
    record.confidence = trans.confidence;
    record.is_large = trans.volume >= _config.large_trade_threshold;
    record.timestamp = trans.timestamp;
    // 12-06 U3-5: 容量满覆盖前对称扣减 —— RingBuffer 满时 push 静默覆盖最旧记录,
    // 原实现绕过 pruneHistory 的扣减路径: 突发行情 (窗口内 >256 条高置信推断) 时
    // 被覆盖记录的 buy/sell/large/total 量永不扣除 → imbalance/large_trade_ratio
    // 单调漂移并喂给 trade 毒性通道 (V8-R3 只修了时间路径, 漏了容量路径)。
    if (_inference_history.full()) {
        deductRecord(_inference_history.front());
        _inference_history.pop();
    }
    _inference_history.push(record);

    // Update accumulated stats
    if (trans.is_buy_initiated) {
        _accumulated.buy_volume += trans.volume * trans.confidence;
    } else {
        _accumulated.sell_volume += trans.volume * trans.confidence;
    }
    _accumulated.net_flow = _accumulated.buy_volume - _accumulated.sell_volume;
    _accumulated.tick_count++;

    // Update large trade tracking
    if (record.is_large) {
        _large_volume += trans.volume;
    }
    _total_volume += trans.volume;
}

//------------------------------------------------------------------------------
// History Pruning
//------------------------------------------------------------------------------

// 12-06 U3-5: 对称扣减辅助 —— pruneHistory (时间路径) 与 updateAccumulation
// (容量满覆盖路径) 共用, 保证两条移除路径的累计量扣减口径完全一致。
void TickTransactionInferer::deductRecord(const InferenceRecord& rec)
{
    double weighted = std::abs(rec.signed_volume);
    if (rec.signed_volume > 0) {
        _accumulated.buy_volume -= weighted;
    } else {
        _accumulated.sell_volume -= weighted;
    }
    if (rec.is_large) {
        _large_volume -= rec.volume;
    }
    _total_volume -= rec.volume;
}

void TickTransactionInferer::pruneHistory(uint64_t current_time)
{
    const uint64_t window_ms = _config.imbalance_window_ms;
    // 饱和减法: 小时间戳 (开盘后前 window_ms 内或线性小 mock) 不再 uint64 下溢误清空窗口
    const uint64_t window_start = (current_time > window_ms) ? (current_time - window_ms) : 0;

    // Remove old records
    while (!_inference_history.empty()) {
        const auto& oldest = _inference_history.front();
        if (oldest.timestamp < window_start) {
            // Subtract from accumulated stats
            // V8-R3: buy/sell 桶按 confidence 加权口径对称扣除 (与 add 一致);
            // _large/_total 桶按原始量扣除 -- 原 prune 对 total/large 扣
            // volume×confidence 而 add 加全量, 残留 (1-confidence)×volume 单调膨胀
            deductRecord(oldest);
            _inference_history.pop();
        } else {
            break;
        }
    }

    // Update imbalance ratio
    double total = _accumulated.buy_volume + _accumulated.sell_volume;
    if (total > 0) {
        _accumulated.imbalance_ratio = _accumulated.net_flow / total;
    } else {
        _accumulated.imbalance_ratio = 0;
    }

    _accumulated.window_start = window_start;
}

//------------------------------------------------------------------------------
// Analysis Results
//------------------------------------------------------------------------------

InferredTradeImbalance TickTransactionInferer::getInferredImbalance() const
{
    InferredTradeImbalance result;

    result.net_flow = _accumulated.net_flow;
    result.imbalance_ratio = _accumulated.imbalance_ratio;

    if (_total_volume > 0) {
        result.large_trade_ratio = _large_volume / _total_volume;
    }

    // Calculate average confidence
    if (!_inference_history.empty()) {
        double total_conf = 0;
        size_t count = 0;
        for (size_t i = 0; i < _inference_history.size(); ++i) {
            total_conf += _inference_history[i].confidence;
            count++;
        }
        result.confidence = total_conf / count;
    }

    result.timestamp = _prev_state.timestamp;

    return result;
}

AccumulatedFlowStats TickTransactionInferer::getFlowStats() const
{
    return _accumulated;
}

} // namespace futu
