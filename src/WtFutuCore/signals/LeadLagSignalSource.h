/*!
 * \file LeadLagSignalSource.h
 * \brief Lead-Lag Signal Source
 *
 * Detects predictive signals from lead contracts:
 *   - Cross-contract correlation
 *   - Time-lagged price movements
 *
 * Used for pairs trading and cross-market arbitrage.
 */
#pragma once

#include "signals/ISignalSource.h"
#include "signals/MarketDataContext.h"
#include "../../Share/RingBuffer.hpp"
#include "infra/FutuTime.h"
#include <cmath>
#include <algorithm>
#include <unordered_map>

namespace futu
{

//==============================================================================
// Lead Contract Info
//==============================================================================

struct LeadContractInfo
{
    std::string code;
    double correlation; // Correlation with current contract
    double last_mid;
    double mid_change;
    uint64_t last_timestamp;

    LeadContractInfo() : correlation(0), last_mid(0), mid_change(0), last_timestamp(0) {}
};

//==============================================================================
// Lead-Lag Signal Source
//==============================================================================

class LeadLagSignalSource : public ISignalSource
{
public:
    struct Config
    {
        uint32_t window; ///< Mid-change smoothing window size
        double weight;
        double scale_factor; ///< Signal scale factor (tanh input multiplier)
                             ///< bps scaling. EC mid~3700, 1 tick(0.5)=1.35bps
                             ///< scale=3000: tanh(1.35×0.3)=0.37 (moderate, 不饱和)
                             ///< scale=10000: tanh(1.35×0.3)=0.87 (偏饱和)

        // V8-S6: lag_ms 安慰剂键删除 — 从未实现 (没有任何时间偏移逻辑消费它),
        // 保留会给人"领先滞后延迟可调"的错觉。真正的时延语义归 R4b 信号重设计。
        // alpha 时效老化: 超龄 last-value 置 invalid。
        // 安全语义: 0 或缺省均采用安全默认 3000ms (不再等于永不超时)，防 anchor 断供陈旧 LL 参与 alpha。
        uint32_t max_age_ms;
        Config() : window(50), weight(0.3), scale_factor(3000.0), max_age_ms(3000) {}
    };

    // V8-S2: _current_mid/_current_timestamp 原未初始化即被读 (calculateSignal
    // 在首帧 update() 之前被 updateLeadContract 调用时触发 UB)
    explicit LeadLagSignalSource(const Config& cfg = Config())
        : _cfg(cfg), _enabled(true), _cumulative_signal(0), _current_mid(0), _current_timestamp(0)
    {}

    //==========================================================================
    // ISignalSource Interface
    //==========================================================================

    const std::string& name() const override
    {
        static std::string n = "LeadLag";
        return n;
    }

    SignalType type() const override { return SignalType::LEAD_LAG; }

    void update(const MarketDataContext& book) override
    {
        // Lead-lag requires external updates from lead contracts
        // This method just stores current contract's mid
        _current_mid = book.getMidPrice();
        _current_timestamp = book.getTimestamp(); // MarketDataContext 已保证当日线性 ms

        // alpha 时效老化 —— LL 是唯一持久化 last-value 的通道,
        //   anchor 长时间无 tick 时旧 alpha 会持续参与加权。超龄置 invalid,
        //   下次 updateLeadContract→calculateSignal 自愈恢复 valid。
        //   max_age_ms==0 时回落安全默认 3000ms (0 不再表示关闭超时)。
        const uint32_t max_age = effectiveMaxAgeMs();
        if (_result.valid && _result.timestamp > 0 && _current_timestamp > _result.timestamp &&
            (_current_timestamp - _result.timestamp) > static_cast<uint64_t>(max_age))
        {
            _result.valid = false;
        }

        // LL 持久化: 非 anchor tick 保留上次 calculateSignal 的结果
        // 原: result 保持上次的 valid/alpha (calculateSignal 只在 updateLeadContract 调)
        // 这是正确的行为 — result 不在 update() 里重置
        // 但 _ctx.alpha.lead_lag_component 在 computeAlpha 里每次会清零 (_ctx.alpha = AlphaSignalResult())
        // 所以需要在 computeAlpha 里对 LL 做特殊处理: 如果 result.valid, 就用上次的值

        // 不需要在这里改什么, result 保持上次值是正确的
        // 问题在 computeAlpha 里 _ctx.alpha.lead_lag_component 的赋值
        // 已在 SignalAggregator computeAlpha 的 LL 分支修复
    }

    const SignalResult& result() const override { return _result; }

    double getAlphaValue() const override { return _result.alpha; }

    bool enabled() const override { return _enabled; }
    void setEnabled(bool e) override { _enabled = e; }

    void reset() override
    {
        _lead_contracts.clear();
        _mid_change_histories.clear();
        _cumulative_signal = 0;
        _current_mid = 0;
        _current_timestamp = 0;
        _result = AlphaSignalResult();
    }

    /// Set configuration
    void setConfig(const Config& cfg) { _cfg = cfg; }

    //==========================================================================
    // Lead Contract Management
    //==========================================================================

    /// Add a lead contract
    void addLeadContract(const std::string& code, double correlation = 1.0)
    {
        _lead_contracts[code] = LeadContractInfo();
        _lead_contracts[code].code = code;
        _lead_contracts[code].correlation = correlation;
    }

    /// Update lead contract price
    /// @param ts_ms 当日线性毫秒 (调用方若持 tick->actiontime() HHMMSSmmm，须在调用边界先用
    ///              futu::linearMsOfDay 转换；组件内部不猜测格式，直接用线性 ms 做间隙/超龄差分)
    void updateLeadContract(const std::string& code, double mid, uint64_t ts_ms)
    {
        if (!(mid > 0.0) || !std::isfinite(mid))
            return;

        auto it = _lead_contracts.find(code);
        if (it == _lead_contracts.end())
            return;

        LeadContractInfo& info = it->second;

        // V10-P2-4: 跨间隙守卫 —— 休市/开板首帧的 prev-mid 差分是伪跳变
        // (多小时陈旧 last_mid vs 当前 mid)。重置该 lead 的 prev-state 与
        // mid_change 历史, 本帧不产信号; 下一帧起恢复正常差分。
        if (info.last_mid > 0 && info.last_timestamp != 0 && ts_ms > info.last_timestamp &&
            ts_ms - info.last_timestamp > kSignalGapGuardMs)
        {
            info.last_mid = mid;
            info.last_timestamp = ts_ms;
            info.mid_change = 0.0; // 清陈旧 mid_change，避免其它 lead 触发 calculateSignal 时混入
            auto hist_it = _mid_change_histories.find(code);
            if (hist_it != _mid_change_histories.end())
                hist_it->second.clear();
            // 同步失效对外结果：直到后续 anchor 新样本成功差分更新才恢复 valid
            _result.valid = false;
            _result.timestamp = ts_ms;
            return;
        }

        if (info.last_mid > 0) {
            double mid_change = (mid - info.last_mid) / info.last_mid;

            // 新增RingBuffer存储mid_change历史，计算窗口内加权平均
            // 原代码仅存储单次mid_change，window 配置未使用。
            // 单次mid_change噪声大，容易被单笔大单或瞬时波动误导。
            // 现在用RingBuffer存储最近window次mid_change，计算加权平均：
            //   越新的数据权重越大(线性衰减)，越旧的数据权重越小。
            auto& history = _mid_change_histories[code];
            history.push(mid_change);

            // Compute weighted average of mid_change history
            double weighted_sum = 0;
            double weight_sum = 0;
            size_t n = history.size();
            for (size_t i = 0; i < n; ++i) {
                // Linear decay: newest gets weight n, oldest gets weight 1
                double w = static_cast<double>(i + 1);
                weighted_sum += history[i] * w;
                weight_sum += w;
            }
            info.mid_change = (weight_sum > 0) ? (weighted_sum / weight_sum) : 0.0;
        }

        info.last_mid = mid;
        info.last_timestamp = ts_ms;

        // Recalculate signal (anchor 新样本到达才恢复 valid)
        calculateSignal(ts_ms);
    }

    /// 显式接收 HHMMSSmmm 压缩时间的便利入口 (内部转当日线性 ms 后走统一入口)
    void updateLeadContractActionTime(const std::string& code, double mid, uint32_t actiontime)
    {
        updateLeadContract(code, mid, futu::linearMsOfDay(actiontime));
    }

    //==========================================================================
    // Signal Access
    //==========================================================================

    /// Get lead-lag signal [-1, 1]
    double getSignal() const { return _result.alpha; }

    /// Get lead-lag component (for alpha aggregation)
    double getComponent() const { return _result.lead_lag_component; }

private:
    Config _cfg;
    bool _enabled;
    AlphaSignalResult _result;

    std::unordered_map<std::string, LeadContractInfo> _lead_contracts;

    // RingBuffer存储mid_change历史，用于窗口内加权平均
    using MidChangeHistory = RingBuffer<double, 64>; // power of 2 for optimal performance
    std::unordered_map<std::string, MidChangeHistory> _mid_change_histories;

    double _cumulative_signal;
    double _current_mid;
    uint64_t _current_timestamp;

    static constexpr uint32_t kDefaultMaxAgeMs = 3000;

    uint32_t effectiveMaxAgeMs() const
    {
        return _cfg.max_age_ms > 0 ? _cfg.max_age_ms : kDefaultMaxAgeMs;
    }

    void calculateSignal(uint64_t ts_ms)
    {
        double total_signal = 0;
        double total_weight = 0;

        for (const auto& [code, info] : _lead_contracts) {
            double weight = std::abs(info.correlation);
            // Scale mid_change (ratio) by configurable factor
            // Old: × 100 (too weak for high-priced contracts like EC)
            // New: × scale_factor (default 3000, 见 Config 注释的饱和分析)
            total_signal += info.mid_change * weight * _cfg.scale_factor;
            total_weight += weight;
        }

        if (total_weight > 0) {
            total_signal /= total_weight;
        }

        // Normalize to [-1, 1]
        _result.lead_lag_component = std::tanh(total_signal);
        _result.alpha = _result.lead_lag_component; // For standalone use
        _result.valid = true;
        _result.timestamp = ts_ms; // anchor 样本线性 ms 时刻，供与 book.getTimestamp() 同域比较超龄
    }
};

} // namespace futu
