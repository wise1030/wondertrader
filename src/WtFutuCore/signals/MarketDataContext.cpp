/*!
 * \file MarketDataContext.cpp
 * \brief Order Book Depth Analysis Implementation
 */
#include "signals/MarketDataContext.h"
#include "infra/FutuTime.h"
#include "../../Includes/WTSDataDef.hpp"
#include <algorithm>
#include <numeric>

namespace futu
{

//==============================================================================
// OrderBookStateTracker Implementation
//==============================================================================

OrderBookStateTracker::OrderBookStateTracker() : _tick_size(0.2), _depth_levels(5)
{
    _snapshot.bids.reserve(10);
    _snapshot.asks.reserve(10);
}

void OrderBookStateTracker::setContract(const std::string& code, double tickSize, uint32_t depthLevels)
{
    _code = code;
    _tick_size = tickSize;
    _depth_levels = depthLevels;
    _snapshot.code = code;
}

void OrderBookStateTracker::onTick(wtp::WTSTickData* tick)
{
    if (!tick)
        return;

    // CORE-11b: 在 tick 边界一次把 HHMMSSmmm 转为当日线性毫秒，下游信号源/窗口全部在线性域差分
    _snapshot.timestamp = futu::linearMsOfDay(tick->actiontime());
    _snapshot.bids.clear();
    _snapshot.asks.clear();

    // Extract bid levels
    for (uint32_t i = 0; i < _depth_levels && i < 10; i++) {
        BookLevel level;
        level.price = tick->bidprice(i);
        level.volume = tick->bidqty(i);
        if (level.price > 0 && level.volume > 0)
            _snapshot.bids.push_back(level);
    }

    // Extract ask levels
    for (uint32_t i = 0; i < _depth_levels && i < 10; i++) {
        BookLevel level;
        level.price = tick->askprice(i);
        level.volume = tick->askqty(i);
        if (level.price > 0 && level.volume > 0)
            _snapshot.asks.push_back(level);
    }

    updateDerivedMetrics();
}

void OrderBookStateTracker::updateDerivedMetrics()
{
    // V8-S3: 单边盘口(锁板)时 mid/spread 清零而非保留上一双边时刻陈旧值 --
    // 与策略层 C1 "mid=0 下游跳过" 语义对齐。此前锁板期间 RealizedVol 推 0 收益
    // 使波动率坍缩 -> vol_tier 误判, 动量/IC 被陈旧 mid 污染。
    // 消费方已具备 mid<=0 守卫 (VolatilitySignalSource/MomentumSignalSource 等)
    if (!_snapshot.bids.empty() && !_snapshot.asks.empty()) {
        _snapshot.mid_price = (_snapshot.bids[0].price + _snapshot.asks[0].price) / 2.0;
        _snapshot.spread = _snapshot.asks[0].price - _snapshot.bids[0].price;
    } else {
        _snapshot.mid_price = 0.0;
        _snapshot.spread = 0.0;
    }

    // Calculate total depth
    _snapshot.bid_depth = 0;
    for (const auto& level : _snapshot.bids)
        _snapshot.bid_depth += level.volume;

    _snapshot.ask_depth = 0;
    for (const auto& level : _snapshot.asks)
        _snapshot.ask_depth += level.volume;

    // Calculate imbalance
    _snapshot.imbalance = calculateImbalance();
    _snapshot.depth_imbalance = calculateDepthImbalance();
}

double OrderBookStateTracker::calculateImbalance() const
{
    if (_snapshot.bid_depth + _snapshot.ask_depth == 0)
        return 0;

    return (_snapshot.bid_depth - _snapshot.ask_depth) / (_snapshot.bid_depth + _snapshot.ask_depth);
}

double OrderBookStateTracker::calculateDepthImbalance() const
{
    if (!(_tick_size > 0.0) || !std::isfinite(_tick_size))
        return 0;

    // Weight by price distance from mid
    double weighted_bid = 0, weighted_ask = 0;

    for (const auto& level : _snapshot.bids) {
        double distance = (_snapshot.mid_price - level.price) / _tick_size;
        if (distance > 0)
            weighted_bid += level.volume / distance;
    }

    for (const auto& level : _snapshot.asks) {
        double distance = (level.price - _snapshot.mid_price) / _tick_size;
        if (distance > 0)
            weighted_ask += level.volume / distance;
    }

    if (weighted_bid + weighted_ask == 0)
        return 0;

    return (weighted_bid - weighted_ask) / (weighted_bid + weighted_ask);
}

void OrderBookStateTracker::reset()
{
    _snapshot = OrderBookSnapshot();
}

//==============================================================================
// TradeFlowTracker Implementation
//==============================================================================

TradeFlowTracker::TradeFlowTracker()
    : _large_trade_threshold(10.0), _window_size(100), _window_ms(5000), _trade_sizes_idx(0), _trade_sizes_sum(0.0),
      _net_trade_flow(0), _large_trade_volume(0), _total_trade_volume(0), _history_size(100)
{
    _trade_sizes.reserve(_history_size);
}

void TradeFlowTracker::setConfig(double tickSize, double largeTradeThreshold)
{
    _large_trade_threshold = largeTradeThreshold;

    TickInfererConfig infer_cfg;
    infer_cfg.tick_size = tickSize;
    infer_cfg.large_trade_threshold = largeTradeThreshold;
    infer_cfg.min_confidence = 0.3;
    _tick_inferer.setConfig(infer_cfg);
}

void TradeFlowTracker::onTickInference(wtp::WTSTickData* tick, double tickSize)
{
    if (!tick)
        return;

    // 经 WTSTickData 重载在边界统一把 action_time 转线性 ms，rec.timestamp 与 inferer 内部同为线性域
    InferredTransaction inferred = _tick_inferer.inferFromTick(tick);

    // 默认推断置信度阈值为 0.3
    if (inferred.confidence >= 0.3 && inferred.volume > 0) {
        double signed_flow = inferred.is_buy_initiated ? inferred.volume : -inferred.volume;
        bool is_large = inferred.volume > _large_trade_threshold;

        // 记录到滑窗
        InferenceRecord rec;
        rec.signed_flow = signed_flow;
        rec.volume = inferred.volume;
        rec.is_large = is_large;
        rec.timestamp = static_cast<uint64_t>(inferred.timestamp);
        _inference_window.push_back(rec);

        // 累加
        _net_trade_flow += signed_flow;
        _total_trade_volume += inferred.volume;

        if (is_large) {
            _large_trade_volume += inferred.volume;
        }

        // 滑窗衰减: 移除超过时间窗口或数量窗口的旧记录
        // 修复: 原代码无衰减, net_trade_flow 在整个 session 单调累积,
        // 在趋势行情中导致 TradeFlow IC=-0.83 (系统性反向).
        while (!_inference_window.empty()) {
            const auto& front = _inference_window.front();
            bool too_old =
                (rec.timestamp < front.timestamp || rec.timestamp - front.timestamp > _window_ms);
            bool too_many = (_inference_window.size() > _window_size);
            if (too_old || too_many) {
                _net_trade_flow -= front.signed_flow;
                _total_trade_volume -= front.volume;
                if (front.is_large) {
                    _large_trade_volume -= front.volume;
                }
                _inference_window.pop_front();
            } else {
                break;
            }
        }

        // 记录成交大小
        if (_trade_sizes.size() < _history_size) {
            _trade_sizes.push_back(inferred.volume);
            _trade_sizes_sum += inferred.volume;
        } else {
            _trade_sizes_sum = _trade_sizes_sum - _trade_sizes[_trade_sizes_idx] + inferred.volume;
            _trade_sizes[_trade_sizes_idx] = inferred.volume;
            _trade_sizes_idx = (_trade_sizes_idx + 1) % _history_size;
        }
    }
}

void TradeFlowTracker::onTransaction(wtp::WTSTransData* data)
{
    if (!data)
        return;

    // Update trade flow - access struct members via getTransStruct()
    const auto& trans = data->getTransStruct();
    double qty = static_cast<double>(trans.volume);

    // Determine trade direction from side field
    bool isBuy = (trans.side == BDT_Buy);

    double signed_qty = isBuy ? qty : -qty;
    bool is_large = qty > _large_trade_threshold;

    // 与 onTickInference 相同的滑窗衰减 — 旧代码直接累加从不衰减,
    // 在整个 session 单调漂移(与 TradeFlow IC=-0.83 同根因),
    // 且与 tick 推断通道混用同一组累积器导致口径不一致.
    InferenceRecord rec;
    rec.signed_flow = signed_qty;
    rec.volume = qty;
    rec.is_large = is_large;
    rec.timestamp = futu::linearMsOfDay(trans.action_time);
    _inference_window.push_back(rec);

    _net_trade_flow += signed_qty;
    _total_trade_volume += qty;
    if (is_large) {
        _large_trade_volume += qty;
    }

    // 滑窗衰减: 移除超过时间窗口或数量窗口的旧记录
    while (!_inference_window.empty()) {
        const auto& front = _inference_window.front();
        bool too_old = (rec.timestamp < front.timestamp || rec.timestamp - front.timestamp > _window_ms);
        bool too_many = (_inference_window.size() > _window_size);
        if (too_old || too_many) {
            _net_trade_flow -= front.signed_flow;
            _total_trade_volume -= front.volume;
            if (front.is_large) {
                _large_trade_volume -= front.volume;
            }
            _inference_window.pop_front();
        } else {
            break;
        }
    }

    // Track trade sizes with vector ring buffer
    if (_trade_sizes.size() < _history_size) {
        _trade_sizes.push_back(qty);
        _trade_sizes_sum += qty;
    } else {
        _trade_sizes_sum = _trade_sizes_sum - _trade_sizes[_trade_sizes_idx] + qty;
        _trade_sizes[_trade_sizes_idx] = qty;
        _trade_sizes_idx = (_trade_sizes_idx + 1) % _history_size;
    }
}

TradeFlowAnalysis TradeFlowTracker::getAnalysis() const
{
    TradeFlowAnalysis flow;

    flow.net_flow = _net_trade_flow;

    if (_total_trade_volume > 0) {
        flow.buy_pressure = (_total_trade_volume + _net_trade_flow) / (2 * _total_trade_volume);
        flow.sell_pressure = 1.0 - flow.buy_pressure;
        flow.large_trade_ratio = _large_trade_volume / _total_trade_volume;
    }

    if (!_trade_sizes.empty()) {
        flow.avg_trade_size = _trade_sizes_sum / _trade_sizes.size();
    }

    // 统计显著性归一化: 用净流相对于随机波动的 t-statistic
    // 原 buy_pressure/sell_pressure 比值在方向一致时饱和到 ±1.
    // 新: net_flow / (avg_size × sqrt(n)) 衡量方向不平衡的统计显著性
    //   n = 滑窗内推断数 (_inference_window.size())
    //   少量大单全同向: net_flow大, n小 → 显著性可能高 (合理)
    //   大量成交混合方向: net_flow小, n大 → 显著性低 (合理)
    //   tanh 压缩到 [-1,1], p95 约 ±0.7 (不饱和)
    size_t n = _inference_window.size();
    flow.recent_trades = static_cast<int>(n); // V10-P2-5
    if (n > 3 && flow.avg_trade_size > 0) {
        double sqrt_n = std::sqrt(static_cast<double>(n));
        double significance = _net_trade_flow / (flow.avg_trade_size * sqrt_n);
        flow.net_flow_normalized = std::tanh(significance / 3.0);
    }

    return flow;
}

void TradeFlowTracker::reset()
{
    _trade_sizes.clear();
    _trade_sizes_idx = 0;
    _trade_sizes_sum = 0.0;
    _net_trade_flow = 0;
    _large_trade_volume = 0;
    _total_trade_volume = 0;
    _inference_window.clear();

    _tick_inferer.reset();
}

} // namespace futu
