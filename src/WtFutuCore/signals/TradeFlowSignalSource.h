/*!
 * \file TradeFlowSignalSource.h
 * \brief Trade Flow Signal Source
 *
 * Analyzes trade flow from order book data:
 *   - Net trade flow (buy - sell)
 *   - Trade imbalance ratio [-1, 1]
 *   - Large trade ratio
 *   - Average trade size
 *
 * Uses data from MarketDataContext as single source.
 */
#pragma once

#include "signals/ISignalSource.h"
#include "signals/MarketDataContext.h"
#include <cmath>
#include <algorithm>

namespace futu
{

//==============================================================================
// Trade Flow Signal Source
//==============================================================================

class TradeFlowSignalSource : public ISignalSource
{
public:
    struct Config
    {
        uint32_t window;              ///< Trade history window
        double large_trade_threshold; ///< Large trade threshold

        Config() : window(100), large_trade_threshold(50.0) {}
    };

    explicit TradeFlowSignalSource(const Config& cfg = Config())
        : _cfg(cfg), _enabled(true)
    {}

    //==========================================================================
    // ISignalSource Interface
    //==========================================================================

    const std::string& name() const override
    {
        static std::string n = "TradeFlow";
        return n;
    }

    SignalType type() const override { return SignalType::TRADE_FLOW; }

    void update(const MarketDataContext& book) override
    {
        // M2-A 修复(2026-12-07): 删除 onTrade() SSOT 死分支 —— 该方法全库无调用者(设计后未接线),
        // _trade_count 恒 0, "双路径"实为单路径; 市场成交流的权威实现在
        // MarketDataContext::TradeFlowTracker (onTickInference 推断 + onTransaction 逐笔)。
        // 唯一路径: TradeFlowAnalysis + 显著性门(recent_trades>3)。
        auto flow = book.getTradeFlowAnalysis();
        _result.net_flow = flow.net_flow;
        _result.buy_volume = flow.buy_pressure * std::abs(flow.net_flow);
        _result.sell_volume = flow.sell_pressure * std::abs(flow.net_flow);
        _result.large_trade_ratio = flow.large_trade_ratio;
        _result.avg_trade_size = flow.avg_trade_size;
        // 优先用 TradeFlowTracker 计算的统计显著性归一化
        // (比 buy_pressure/sell_pressure 比值更不易饱和)
        _result.net_flow_normalized = flow.net_flow_normalized;
        // V10-P2-5: 无成交统计显著性门 (n>3, 与 getAnalysis 的显著性门一致) ——
        // TradeFlowAnalysis 构造默认 buy=sell_pressure=0.5, 零成交也满置信参与
        // 加权, 清淡期系统性稀释 alpha 并污染方向一致性度量
        _result.confidence = (flow.buy_pressure + flow.sell_pressure > 0) ? 1.0 : 0.5;
        _result.valid = (flow.recent_trades > 3);
        _result.timestamp = book.getTimestamp();
    }

    const SignalResult& result() const override { return _result; }

    bool enabled() const override { return _enabled; }
    void setEnabled(bool e) override { _enabled = e; }

    void reset() override
    {
        _result = TradeFlowSignalResult();
    }

    /// Set configuration
    void setConfig(const Config& cfg) { _cfg = cfg; }

    //==========================================================================
    // Additional Accessors
    //==========================================================================

    double getNetFlow() const { return _result.net_flow; }
    double getNormalizedFlow() const { return _result.net_flow_normalized; }
    double getLargeTradeRatio() const { return _result.large_trade_ratio; }

private:
    Config _cfg;
    bool _enabled;
    TradeFlowSignalResult _result;

};

} // namespace futu
