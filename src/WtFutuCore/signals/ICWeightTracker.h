/*!
 * \file ICWeightTracker.h
 * \brief Adaptive signal weight framework — three-layer model
 *
 * Layer 1: Base logic weight (static, by trading logic)
 * Layer 2: Market regime adjustment (vol/trend/liquidity)
 * Layer 3: Online confidence adjustment (rolling IC + consistency)
 *
 * Core principle: IC low ≠ signal invalid. Low IC may be parameter mismatch.
 * Weight has floor (0.05) and cap (0.50) — never zero, never dominate.
 *
 * Part of WtFutuCore - Futures High-Frequency Market Making Engine
 */
#pragma once

#include <cstdint>
#include <cmath>
#include <algorithm>
#include <array>
#include <deque>
#include <vector>
#include "../../WTSTools/WTSLogger.h"

namespace futu
{

//==========================================================================
// Signal type for weight tracking
//==========================================================================
enum class WeightedSignalType : uint8_t
{
    OFI,
    TRADE_FLOW,
    BOOK_IMBALANCE,
    MOMENTUM,
    LEAD_LAG,
    COUNT // sentinel
};

//==========================================================================
// Market regime classification
//==========================================================================
struct MarketRegime
{
    enum class Vol : uint8_t
    {
        LOW,
        NORMAL,
        HIGH,
        EXTREME
    };
    enum class Trend : uint8_t
    {
        TRENDING,
        RANGING,
        MIXED
    };
    enum class Liquidity : uint8_t
    {
        DEEP,
        NORMAL,
        THIN
    };

    Vol vol = Vol::NORMAL;
    Trend trend = Trend::MIXED;
    Liquidity liquidity = Liquidity::NORMAL;

    /// Detect regime from available data
    static MarketRegime detect(double vol_percentile, double short_ma, double long_ma, double avg_depth)
    {
        MarketRegime r;

        // Volatility regime
        if (vol_percentile < 20)
            r.vol = Vol::LOW;
        else if (vol_percentile < 60)
            r.vol = Vol::NORMAL;
        else if (vol_percentile < 80)
            r.vol = Vol::HIGH;
        else
            r.vol = Vol::EXTREME;

        // Trend regime (MA ratio)
        if (long_ma > 0) {
            double ratio = std::abs(short_ma / long_ma - 1.0);
            r.trend = (ratio > 0.002) ? Trend::TRENDING : Trend::RANGING;
        }

        // Liquidity regime
        if (avg_depth > 50)
            r.liquidity = Liquidity::DEEP;
        else if (avg_depth > 10)
            r.liquidity = Liquidity::NORMAL;
        else
            r.liquidity = Liquidity::THIN;

        return r;
    }
};

namespace detail
{
/// P-5: 预分配固定容量的连续环形缓冲 — 逻辑顺序与 std::deque 完全一致 (front 在 index 0)。
/// 容量固定不扩容，满时 push_back 覆盖最旧并推进 head (等价于 deque push_back + 超限 pop_front)。
struct FixedRing
{
    std::vector<double> buf;
    size_t head = 0;
    size_t len = 0;
    size_t cap = 0;

    explicit FixedRing(size_t capacity = 0) : buf(capacity, 0.0), cap(capacity) {}

    size_t size() const noexcept { return len; }
    bool empty() const noexcept { return len == 0; }

    void clear() noexcept
    {
        head = 0;
        len = 0;
    }

    void push_back(double v) noexcept
    {
        if (cap == 0)
            return;
        if (len < cap) {
            size_t pos = head + len;
            if (pos >= cap)
                pos -= cap; // idx < cap => head + idx < 2*cap，一次减法即可
            buf[pos] = v;
            ++len;
        } else {
            buf[head] = v;
            head = (head + 1 == cap) ? 0 : head + 1;
        }
    }

    void pop_front() noexcept
    {
        if (len == 0)
            return;
        head = (head + 1 == cap) ? 0 : head + 1;
        --len;
    }

    double front() const noexcept { return buf[head]; }

    /// 逻辑下标 0..len-1（与 deque 顺序一致）
    double operator[](size_t idx) const noexcept
    {
        size_t pos = head + idx;
        if (pos >= cap)
            pos -= cap;
        return buf[pos];
    }
};
} // namespace detail

//==========================================================================
// Rolling IC tracker for one signal
//==========================================================================
struct RollingIC
{
    detail::FixedRing signal_history;
    detail::FixedRing return_history;
    uint32_t window;
    uint32_t horizon;
    std::deque<double> pending_signals; // signals waiting for future return
    double current_ic = 0.0;
    double current_ir = 0.0;
    uint32_t update_counter = 0;

    explicit RollingIC(uint32_t w = 2000, uint32_t h = 5)
        : signal_history(w), return_history(w), window(w), horizon(h)
    {}

    void reset()
    {
        signal_history.clear();
        return_history.clear();
        pending_signals.clear(); // B4-02: 清空待配对信号，杜绝 reset 前后跨段配对污染 IC
        current_ic = 0.0;
        current_ir = 0.0;
        update_counter = 0;
    }

    /// Record a signal value (return will be filled later when horizon expires)
    void recordSignal(double signal_val)
    {
        pending_signals.push_back(signal_val);

        // When we have enough pending signals, pop oldest and pair with current return
        // Return is filled externally via recordReturn
    }

    /// Record the return for the oldest pending signal
    void recordReturn(double future_return)
    {
        if (pending_signals.empty())
            return;

        double sig = pending_signals.front();
        pending_signals.pop_front();

        if (std::abs(sig) < 1e-6)
            return; // skip zero signals

        signal_history.push_back(sig);
        return_history.push_back(future_return);

        if (signal_history.size() > window) {
            signal_history.pop_front();
            return_history.pop_front();
        }
    }

    /// Recalculate IC (call periodically, not every tick)
    void update()
    {
        if (signal_history.size() < 50)
            return;

        // Compute IC over full window
        double ic = computeCorr();

        // Compute IR: split window into segments, compute IC per segment
        constexpr uint32_t num_segments = 10;
        uint32_t seg_size = signal_history.size() / num_segments;
        if (seg_size < 10) {
            current_ic = ic;
            current_ir = 0.0;
            return;
        }

        // P-5: 栈上定长数组替代堆分配 vector（段数恒为 10）
        double segment_ics[num_segments];
        for (uint32_t s = 0; s < num_segments; s++) {
            uint32_t start = s * seg_size;
            uint32_t end = (s == num_segments - 1) ? signal_history.size() : start + seg_size;

            double seg_ic = computeCorrRange(start, end);
            segment_ics[s] = seg_ic;
        }

        double mean_ic = 0;
        for (uint32_t s = 0; s < num_segments; ++s) {
            double v = segment_ics[s];
            mean_ic += v;
        }
        mean_ic /= num_segments;

        double std_ic = 0;
        for (uint32_t s = 0; s < num_segments; ++s) {
            double v = segment_ics[s];
            std_ic += (v - mean_ic) * (v - mean_ic);
        }
        std_ic = std::sqrt(std_ic / num_segments);

        current_ic = ic;
        current_ir = (std_ic > 1e-6) ? mean_ic / std_ic : 0.0;
    }

private:
    double computeCorr() const { return computeCorrRange(0, signal_history.size()); }

    double computeCorrRange(size_t start, size_t end) const
    {
        // 浮点累加顺序严格保持逻辑下标 start..end-1 升序，与改动前 deque 逐比特一致
        if (end - start < 10)
            return 0;

        double ma = 0, mb = 0;
        size_t n = end - start;
        for (size_t i = start; i < end; i++) {
            ma += signal_history[i];
            mb += return_history[i];
        }
        ma /= n;
        mb /= n;

        double cov = 0, va = 0, vb = 0;
        for (size_t i = start; i < end; i++) {
            double da = signal_history[i] - ma;
            double db = return_history[i] - mb;
            cov += da * db;
            va += da * da;
            vb += db * db;
        }
        cov /= n;
        va /= n;
        vb /= n;

        if (va < 1e-12 || vb < 1e-12)
            return 0;
        return cov / (std::sqrt(va) * std::sqrt(vb));
    }
};

//==========================================================================
// Rolling scale tracker — normalize signal amplitudes to comparable range
// Uses rolling p95(|signal|) as scale factor, making all signals contribute
// proportionally to their weight, not their raw amplitude.
//==========================================================================
class RollingScaleTracker
{
    detail::FixedRing _abs_history;
    std::vector<double> _sorted_cache; // for percentile computation
    uint32_t _window;
    uint32_t _update_interval;
    uint32_t _tick_count = 0;
    double _cached_scale = 1.0;
    double _min_scale;
    double _percentile; // e.g. 0.95 for p95

public:
    explicit RollingScaleTracker(uint32_t window = 500,
                                 uint32_t update_interval = 20,
                                 double percentile = 0.95,
                                 double min_scale = 0.01)
        : _abs_history(window), _window(window), _update_interval(update_interval > 0 ? update_interval : 20),
          _min_scale(min_scale), _percentile(percentile)
    {}

    void record(double signal_val)
    {
        _abs_history.push_back(std::abs(signal_val));
        if (_abs_history.size() > _window) {
            _abs_history.pop_front();
        }
        _tick_count++;
    }

    /// Get current scale factor (updates periodically)
    double getScale()
    {
        if (_abs_history.size() < 20)
            return 1.0; // warmup: no scaling

        // 按 update_interval 节流 + 模零防御 (配置直灌 0 也不会 SIGFPE)
        const uint32_t interval = _update_interval > 0 ? _update_interval : 20;
        if (_tick_count % interval != 0) {
            return _cached_scale;
        }

        // Compute percentile of absolute values
        // nth_element 为 O(n), 替代 std::sort 的 O(n log n) — 分位数只需定位单个元素
        // 预分配 _sorted_cache 复用容量，按逻辑顺序 0..n-1 顺序填充 (与 deque 拷贝顺序一致)
        const size_t n = _abs_history.size();
        _sorted_cache.resize(n);
        for (size_t i = 0; i < n; ++i)
            _sorted_cache[i] = _abs_history[i];
        size_t idx = static_cast<size_t>(_percentile * _sorted_cache.size());
        if (idx >= _sorted_cache.size())
            idx = _sorted_cache.size() - 1;
        std::nth_element(_sorted_cache.begin(), _sorted_cache.begin() + idx, _sorted_cache.end());

        double scale = _sorted_cache[idx];
        _cached_scale = std::max(scale, _min_scale);
        return _cached_scale;
    }

    /// Normalize a signal value to [-1, 1] using current scale
    double normalize(double signal_val)
    {
        double scale = getScale();
        if (!(scale > 0.0) || !std::isfinite(scale))
            scale = 1.0;
        if (!std::isfinite(signal_val))
            return 0.0;
        return std::clamp(signal_val / scale, -1.0, 1.0);
    }

    void reset()
    {
        _abs_history.clear();
        _sorted_cache.clear();
        _cached_scale = 1.0;
        _tick_count = 0;
    }
};

//==========================================================================
// Adaptive weight framework
//==========================================================================
class AdaptiveWeightFramework
{
public:
    struct Config
    {
        // Layer 1: Base logic weights (by trading logic, not data fitting)
        // Book 权重提高: EC 窄 spread 做市中, 盘口不平衡是最直接的即时供需信号,
        // IC 实测最高(0.047), 理论上应高于 OFI(盘口薄时噪声大)
        double base_ofi;
        double base_trade;
        double base_book;
        double base_mom;
        double base_ll;

        // Weight bounds
        double weight_floor;
        double weight_cap;

        // IC tracking
        uint32_t ic_window;
        uint32_t ic_horizon;
        uint32_t ic_update_interval;

        // Regime factors (layer 2, trading-logic-driven)
        double ofi_thin_factor;
        double ofi_deep_factor;
        double trade_high_vol_factor;
        double trade_low_vol_factor;
        double mom_trending_factor;
        double mom_ranging_factor;
        double ll_cross_term_factor;
        double ll_single_factor;
        double book_deep_factor;
        double book_thin_factor;
        double book_normal_factor;

        // Layer 3: confidence mapping
        double ic_confidence_weight;
        double consistency_weight;

        // Layer 1: Base logic weights (平衡, 经多轮调优验证)
        // LL=0.20: IC 最高(0.09)但绝对值仍弱, 高权重放大 adverse
        // 各信号保持均衡, 由 IC tracker 动态调节
        Config()
            : base_ofi(0.25), base_trade(0.20), base_book(0.20), base_mom(0.15), base_ll(0.20), weight_floor(0.05),
              weight_cap(0.50), ic_window(2000), ic_horizon(5), ic_update_interval(50), ofi_thin_factor(0.5),
              ofi_deep_factor(1.5), trade_high_vol_factor(1.3), trade_low_vol_factor(0.7), mom_trending_factor(1.5),
              mom_ranging_factor(0.5), ll_cross_term_factor(1.5), ll_single_factor(0.3),
              // V8-A5: BOOK regime 因子去硬编码 (原 1.3/0.7 写死在 getRegimeFactor)
              book_deep_factor(1.3), book_thin_factor(0.7), book_normal_factor(1.0),
              ic_confidence_weight(0.5), consistency_weight(0.5)
        {}
    };

    static constexpr size_t kTrackerCount = static_cast<size_t>(WeightedSignalType::COUNT);

    explicit AdaptiveWeightFramework(const Config& cfg = Config()) : _cfg(cfg)
    {
        if (_cfg.ic_update_interval == 0)
            _cfg.ic_update_interval = 50; // C3-02: 模零守卫默认回落 50
        // Initialize IC trackers for each signal (定长数组替代 unordered_map)
        for (size_t i = 0; i < kTrackerCount; ++i) {
            _ic_trackers[i] = RollingIC(_cfg.ic_window, _cfg.ic_horizon);
        }
    }

    /// Record signal value for IC tracking (call every tick)
    void recordSignal(WeightedSignalType type, double signal_val)
    {
        if (auto* t = trackerPtr(type))
            t->recordSignal(signal_val);
    }

    /// Record future return to complete IC pairing (call `horizon` ticks later)
    void recordReturn(double future_return)
    {
        for (auto& tracker : _ic_trackers) {
            tracker.recordReturn(future_return);
        }
    }

    /// Periodic IC update (call every ic_update_interval ticks)
    void updateIC()
    {
        for (auto& tracker : _ic_trackers) {
            tracker.update();
        }
    }

    /// Compute dynamic weights given current market regime and signal values
    /// \param regime Current market regime
    /// \param signal_values Current signal values [OFI, Trade, Book, Mom, LL]
    /// \param is_cross_term Whether this is a cross-term contract (affects LeadLag)
    /// \param enabled V8-A5: 实际装配的信号掩码 — 禁用信号 w=0 且不进归一化
    ///        分母 (旧实现固定 5 路归一, 禁用信号摊薄分母, cap-after-normalize
    ///        语义与调试权重占比失真)
    /// \return Normalized weights indexed by WeightedSignalType, summing to 1.0
    ///         (array 替代 unordered_map: 消除每 tick 5 节点堆分配, perf#2/#6)
    std::array<double, static_cast<size_t>(WeightedSignalType::COUNT)>
    computeWeights(const MarketRegime& regime, const double signal_values[5], bool is_cross_term, const bool enabled[5])
    {
        struct SignalEntry
        {
            WeightedSignalType type;
            double base_weight;
            double signal_val;
        };

        SignalEntry entries[5] = {
            {WeightedSignalType::OFI, _cfg.base_ofi, signal_values[0]},
            {WeightedSignalType::TRADE_FLOW, _cfg.base_trade, signal_values[1]},
            {WeightedSignalType::BOOK_IMBALANCE, _cfg.base_book, signal_values[2]},
            {WeightedSignalType::MOMENTUM, _cfg.base_mom, signal_values[3]},
            {WeightedSignalType::LEAD_LAG, _cfg.base_ll, signal_values[4]},
        };

        // Compute consistency (how many signals agree in direction)
        double weighted_direction = 0;
        double total_w = 0;
        for (int i = 0; i < 5; i++) {
            if (!enabled[i])
                continue;
            double s = entries[i].signal_val;
            if (std::abs(s) > 0.01) {
                double sign = (s > 0) ? 1.0 : -1.0;
                weighted_direction += sign * entries[i].base_weight;
                total_w += entries[i].base_weight;
            }
        }
        double consistency = (total_w > 0) ? std::abs(weighted_direction / total_w) : 0.5;

        // Compute final weight for each signal
        std::array<double, static_cast<size_t>(WeightedSignalType::COUNT)> weights{};
        double raw_sum = 0;

        for (int i = 0; i < 5; i++) {
            if (!enabled[i])
                continue; // V8-A5: weights[] 零初始化, 禁用项保持 0 不进分母
            auto type = entries[i].type;
            double w_base = entries[i].base_weight;

            // Layer 2: Market regime adjustment
            double regime_factor = getRegimeFactor(type, regime, is_cross_term);

            // Layer 3: Online confidence adjustment
            const RollingIC* ic_tracker = trackerPtr(type);
            double ir = ic_tracker ? ic_tracker->current_ir : 0.0;
            // IR → confidence factor: IR=0 → 1.0(中性, 不升不降), IR>1 → ~2.0, IR<-1 → floor 0.3
            // 旧公式 0.3+1.7*(0.5+0.5*tanh(ir*2)): IR=0 → 1.15 (无数据新信号免费升权 15%)
            double ic_factor = 1.0 + std::tanh(ir * 2.0);
            ic_factor = std::max(0.3, std::min(2.0, ic_factor));

            // Consistency boost: if this signal agrees with majority, boost
            // V10-P3-2: weighted_direction==0 (全部弱信号/中性) 时显式中立 (factor 1.0)
            // —— 旧实现 majority_sign 恒取 -1, 把零方向下的全部信号判成"反对多数"
            double signal_sign = (entries[i].signal_val > 0) ? 1.0 : -1.0;
            double consistency_boost = 1.0;
            if (weighted_direction != 0.0) {
                double majority_sign = (weighted_direction > 0) ? 1.0 : -1.0;
                consistency_boost = (signal_sign == majority_sign && std::abs(entries[i].signal_val) > 0.01)
                                        ? (0.8 + 0.4 * consistency)  // [0.8, 1.2]
                                        : (1.2 - 0.4 * consistency); // [0.8, 1.2]
            }

            // Combine layers
            double w = w_base * regime_factor * ic_factor * consistency_boost;

            // Apply floor only (cap is applied AFTER normalization to prevent breach)
            w = std::max(_cfg.weight_floor, w);

            weights[static_cast<size_t>(type)] = w;
            raw_sum += w;
        }

        // Normalize to sum=1
        if (raw_sum > 0) {
            for (auto& w : weights) {
                w /= raw_sum;
            }
        }

        // Apply cap AFTER normalization — 在归一化前施加 cap 无效:
        // [0.50, 0.05×4] 归一化后首权重 = 0.50/0.70 = 0.714 > cap.
        // 归一化后施加 cap 可能使 sum < 1.0, 但 alpha 用 Σ(w·s)/Σw 比值计算, 不受影响.
        for (auto& w : weights) {
            w = std::min(_cfg.weight_cap, w);
        }

        return weights;
    }

    /// Get current IC for a signal (for logging/debugging)
    double getIC(WeightedSignalType type) const
    {
        const RollingIC* t = trackerPtr(type);
        return t ? t->current_ic : 0;
    }

    double getIR(WeightedSignalType type) const
    {
        const RollingIC* t = trackerPtr(type);
        return t ? t->current_ir : 0;
    }

    const Config& getConfig() const { return _cfg; }

    /// V8-S1/S2: 每 tick 统一入口 — IC 簿记 + regime 检测 + 动态权重。
    /// IC/regime 是权重框架的内部簿记与 Layer2 输入, 此前长在外层
    /// SignalAggregator (S7: Layer2 输入与权重框架层次耦合)。逐语句搬迁,
    /// 同序同值, 零行为变化。
    /// @return true = out_weights 已更新
    bool processTick(const double slot_vals[5],
                     const bool enabled[5],
                     double mid,
                     double vol_percentile,
                     double avg_depth,
                     bool is_cross_term,
                     std::array<double, static_cast<size_t>(WeightedSignalType::COUNT)>& out_weights)
    {
        _tick_counter++;
        // 记录信号值用于 IC 跟踪 (仅装配信号; 未就绪槽位值为 0, 与原语义一致)
        for (uint8_t i = 0; i < 5; i++) {
            if (enabled[i])
                recordSignal(static_cast<WeightedSignalType>(i), slot_vals[i]);
        }

        // 记录 horizon-tick 前的信号对应的未来回报
        // 口径: future_return = mid[t] - mid[t-horizon]
        const uint32_t ic_horizon = _cfg.ic_horizon;
        _mid_history_for_ic.push_back(mid);
        if (_mid_history_for_ic.size() > static_cast<size_t>(ic_horizon) + 1)
            _mid_history_for_ic.pop_front();
        if (_tick_counter > ic_horizon && _mid_history_for_ic.size() > ic_horizon) {
            double future_return = mid - _mid_history_for_ic.front();
            recordReturn(future_return);
        }

        // 定期更新 IC (C3-02: 除数恒 >0 防御 SIGFPE)
        const uint64_t ic_interval = _cfg.ic_update_interval > 0 ? _cfg.ic_update_interval : 50;
        if (_tick_counter % ic_interval == 0)
            updateIC();

        // Regime trend 检测: 短/长窗口 mid 滚动均值 (O(1))
        _mid_ma_short.push_back(mid);
        _ma_short_sum += mid;
        if (_mid_ma_short.size() > MA_SHORT_WINDOW) {
            _ma_short_sum -= _mid_ma_short.front();
            _mid_ma_short.pop_front();
        }
        _mid_ma_long.push_back(mid);
        _ma_long_sum += mid;
        if (_mid_ma_long.size() > MA_LONG_WINDOW) {
            _ma_long_sum -= _mid_ma_long.front();
            _mid_ma_long.pop_front();
        }
        double short_ma = _ma_short_sum / _mid_ma_short.size();
        double long_ma = _ma_long_sum / _mid_ma_long.size();
        auto regime = MarketRegime::detect(vol_percentile, short_ma, long_ma, avg_depth);
        out_weights = computeWeights(regime, slot_vals, is_cross_term, enabled);
        return true;
    }

    /// V8-S1/S2: 清空 tick 簿记 (Aggregator reset 时调用)
    void resetTickState()
    {
        _tick_counter = 0;
        _mid_history_for_ic.clear();
        _mid_ma_short.clear();
        _mid_ma_long.clear();
        _ma_short_sum = 0.0;
        _ma_long_sum = 0.0;
    }

    /// 热更新 Layer1 基础权重 — SignalAggregator::updateWeights 调用,
    /// 旧代码只改 SignalAggregatorConfig, 框架内 base 权重不同步 → 热更新无效.
    void updateBaseWeights(double ofi, double trade, double book, double mom, double ll)
    {
        _cfg.base_ofi = ofi;
        _cfg.base_trade = trade;
        _cfg.base_book = book;
        _cfg.base_mom = mom;
        _cfg.base_ll = ll;
    }

    /// 完整重置: 清空各 tracker 的 pending_signals/历史 IC 与 tick 簿记，保留 _cfg 配置权重
    void reset()
    {
        for (auto& tracker : _ic_trackers) {
            tracker.reset();
        }
        resetTickState();
    }

private:
    static constexpr size_t kCountSentinel = static_cast<size_t>(WeightedSignalType::COUNT);

    RollingIC* trackerPtr(WeightedSignalType type) noexcept
    {
        const size_t idx = static_cast<size_t>(type);
        return idx < kCountSentinel ? &_ic_trackers[idx] : nullptr;
    }

    const RollingIC* trackerPtr(WeightedSignalType type) const noexcept
    {
        const size_t idx = static_cast<size_t>(type);
        return idx < kCountSentinel ? &_ic_trackers[idx] : nullptr;
    }

    Config _cfg;
    std::array<RollingIC, kTrackerCount> _ic_trackers;

    // V8-S1/S2: 每 tick 簿记状态 (自 SignalAggregator 迁入)
    uint64_t _tick_counter = 0;
    std::deque<double> _mid_history_for_ic;
    std::deque<double> _mid_ma_short;
    std::deque<double> _mid_ma_long;
    double _ma_short_sum = 0.0;
    double _ma_long_sum = 0.0;
    static constexpr size_t MA_SHORT_WINDOW = 20;
    static constexpr size_t MA_LONG_WINDOW = 60;

    double getRegimeFactor(WeightedSignalType type, const MarketRegime& regime, bool is_cross_term) const
    {
        switch (type) {
        case WeightedSignalType::OFI:
            if (regime.liquidity == MarketRegime::Liquidity::THIN)
                return _cfg.ofi_thin_factor;
            if (regime.liquidity == MarketRegime::Liquidity::DEEP)
                return _cfg.ofi_deep_factor;
            return 1.0;

        case WeightedSignalType::TRADE_FLOW:
            if (regime.vol == MarketRegime::Vol::HIGH || regime.vol == MarketRegime::Vol::EXTREME)
                return _cfg.trade_high_vol_factor;
            if (regime.vol == MarketRegime::Vol::LOW)
                return _cfg.trade_low_vol_factor;
            return 1.0;

        case WeightedSignalType::BOOK_IMBALANCE:
            // Book 在深流动性时更可靠(挂单真实), 薄流动性时易被撤单干扰
            if (regime.liquidity == MarketRegime::Liquidity::DEEP)
                return _cfg.book_deep_factor;
            if (regime.liquidity == MarketRegime::Liquidity::THIN)
                return _cfg.book_thin_factor;
            return _cfg.book_normal_factor;

        case WeightedSignalType::MOMENTUM:
            if (regime.trend == MarketRegime::Trend::TRENDING)
                return _cfg.mom_trending_factor;
            if (regime.trend == MarketRegime::Trend::RANGING)
                return _cfg.mom_ranging_factor;
            return 1.0;

        case WeightedSignalType::LEAD_LAG:
            return is_cross_term ? _cfg.ll_cross_term_factor : _cfg.ll_single_factor;

        default:
            return 1.0;
        }
    }
};

} // namespace futu
