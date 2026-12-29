/*!
 * \file PredictiveToxicity.h
 * \brief Predictive Toxicity Detection (VPIN, OFI, Alpha)
 *
 * Handles pre-trade toxicity signals:
 *   - VPIN (Volume-synchronized Probability of Informed Trading)
 *   - OFI (Order Flow Imbalance)
 *   - Alpha signals from SignalAggregator (via AlphaResult DTO)
 *
 * This is the "before the fact" toxicity - predicting adverse selection
 * before it happens based on market microstructure signals.
 *
 * Performance: Updated on every tick (high frequency)
 */
#pragma once

#include <string>
#include <vector>
#include <deque>
#include <cstdint>
#include <cmath>
#include <atomic>
#include <unordered_map>
#include "../../Includes/WTSMarcos.h"
#include "toxicity/AlphaTypes.h"

NS_WTP_BEGIN
class WTSTickData;
NS_WTP_END

namespace futu
{

/// Predictive toxicity configuration
struct PredictiveToxicityConfig
{
    double vpin_threshold;       ///< VPIN threshold for toxicity
    uint32_t vpin_window;        ///< Number of buckets for VPIN
    double vpin_bucket_size;     ///< Target volume per bucket (0=auto)
    double alpha_threshold;      ///< Alpha signal threshold
    double ofi_weight;           ///< Weight for OFI component (V8-T6: 通道内归一, 和=1)
    double trade_weight;         ///< Weight for trade imbalance component
    double vpin_weight;          ///< V8-T6: combined 中 VPIN 通道权重 (alpha 通道 = 1-w)
    double extreme_threshold;    ///< V8-R2: extreme 信号判定门槛 (单通道分数超此值才兜底;
                                 ///< 旧硬编码 0.6 低于 OFI 归一器设计的常态映射区 0.5-0.8, 恒触发)
    uint32_t min_warmup_buckets; ///< Minimum buckets before VPIN is reliable (warmup gate)
    /// CORE-06: VPIN/毒性分 shadow 观测开关 (默认 true)。true 时正常计算 VPIN/combined_score
    /// 与超阈统计供观测，但硬 is_toxic 恒 false 不硬停报；阈值完成标定后才可显式置 false。
    bool vpin_shadow_only;

    PredictiveToxicityConfig()
        : vpin_threshold(0.85), vpin_window(50), vpin_bucket_size(1000), alpha_threshold(0.7), ofi_weight(0.5),
          trade_weight(0.5), vpin_weight(0.5), extreme_threshold(0.9), min_warmup_buckets(5), vpin_shadow_only(true)
    {}
};

/// Predictive toxicity result
struct PredictiveToxicityResult
{
    double vpin;           ///< Current VPIN value (V8-T3: [0,1] 桶归一口径)
    double ofi_toxicity;   ///< OFI-based toxicity
    double trade_toxicity; ///< Trade imbalance toxicity
    double alpha_toxicity; ///< Combined alpha toxicity
    double combined_score; ///< Weighted combined score
    bool is_toxic;         ///< Exceeds threshold
    double extreme_signal; ///< Maximum extreme signal (> 0.9)
    bool vpin_ready;       ///< V8-T4: 桶数已达 warmup 门 (VPIN 通道有效)

    PredictiveToxicityResult()
        : vpin(0), ofi_toxicity(0), trade_toxicity(0), alpha_toxicity(0), combined_score(0), is_toxic(false),
          extreme_signal(0), vpin_ready(false)
    {}
};

/// Predictive Toxicity Detector
class PredictiveToxicity
{
public:
    PredictiveToxicity();
    ~PredictiveToxicity() = default;

    //==========================================================================
    // Configuration
    //==========================================================================

    void setConfig(const PredictiveToxicityConfig& cfg)
    {
        _cfg = cfg;
        _cache_dirty = true;
    }
    const PredictiveToxicityConfig& getConfig() const { return _cfg; }

    void setBucketSize(double bucket_size);

    //==========================================================================
    // Data Input
    //==========================================================================

    /// Update with alpha and trade imbalance signals
    void updateAlpha(const AlphaResult& alpha, const TradeImbalanceResult& tradeImb);

    /// Update VPIN with explicit trade data
    void onTrade(double price, double qty, bool isBuy, uint64_t timestamp);

    /// Update VPIN from tick snapshot (infers direction)
    void onTickVolume(const char* stdCode, const wtp::WTSTickData* tick);

    //==========================================================================
    // Analysis
    //==========================================================================

    /// Compute predictive toxicity
    PredictiveToxicityResult analyze() const;

    /// Quick toxicity score
    double getToxicityScore() const;

    //==========================================================================
    // Shadow / Observation Getters (真实计算值，不受 shadow 硬停屏蔽影响)
    //==========================================================================

    /// 当前真实滚动 VPIN (不受 warmup 门与 shadow 开关影响，供观测分布)
    double getObservedVpin() const { return _vpin; }
    double getVpin() const { return _vpin; }
    /// 真实计算的综合毒性分 combined_score (不受 shadow 硬停屏蔽影响)
    double getObservedToxicScore() const;
    /// 观测到原始毒性条件 (combined_score > alpha_threshold 或 ready VPIN > vpinThreshold)
    /// 成立的累计次数 (证明 shadow 下确实在算、只是不硬停)
    uint64_t getObservedAboveThresholdCount() const
    {
        return _observed_above_threshold_count.load(std::memory_order_relaxed);
    }
    double getObservedMaxVpin() const { return _observed_max_vpin.load(std::memory_order_relaxed); }
    double getObservedMaxToxicScore() const { return _observed_max_score.load(std::memory_order_relaxed); }

    //==========================================================================
    // State
    //==========================================================================

    bool hasData() const { return _has_alpha_data; }

    void reset();

private:
    PredictiveToxicityConfig _cfg;

    // Alpha data
    AlphaResult _latest_alpha;
    TradeImbalanceResult _latest_trade_imb;
    bool _has_alpha_data = false;

    // VPIN state
    struct VolumeBucket
    {
        double buy_volume{0};
        double sell_volume{0};
        double total_volume{0};
        uint64_t start_time{0};
        uint64_t end_time{0};
    };

    struct LastTickInfo
    {
        double bid_px{0};
        double ask_px{0};
        // 12-06 U5-A2: total_volume 死字段已删 (braced-init 写入后全仓零读者)
    };

    double _bucket_size{0};
    std::deque<VolumeBucket> _buckets;
    VolumeBucket _current_bucket;
    double _vpin{0};
    std::deque<double> _order_imbalances;
    std::unordered_map<std::string, LastTickInfo> _last_ticks;

    // CORE-06: totalvolume() 差分基线按合约隔离 (ToxicFlowDetector 单实例可接收多合约 onTickVolume)
    struct TotalVolumeBaseline
    {
        uint64_t total_vol{0};
        uint32_t actiondate{0};
        bool valid{false};
    };
    std::unordered_map<std::string, TotalVolumeBaseline> _volume_baselines;

    // Shadow 观测统计
    mutable std::atomic<uint64_t> _observed_above_threshold_count{0};
    mutable std::atomic<double> _observed_max_vpin{0.0};
    mutable std::atomic<double> _observed_max_score{0.0};

    // Cached result
    mutable PredictiveToxicityResult _cached_result;
    mutable bool _cache_dirty = true;

    void updateCache() const;
};

} // namespace futu
