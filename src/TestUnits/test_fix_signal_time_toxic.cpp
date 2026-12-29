/*!
 * \file test_fix_signal_time_toxic.cpp
 * \brief Wave 1-T 五维审计整改回归测试
 *   - CORE-11b: HHMMSSmmm 跨分钟第 1 拍信号坍缩修复（tick 边界一次转线性 ms，组件契约=线性 ms）
 *   - CORE-06:  VPIN totalvolume 差分、权重不稀释、shadow 默认不硬停、LeadLag 超龄与 gap 失效
 *   - B4-02:    在线权重 reset 清空 pending IC、OFI 跨真间隙清累计
 *   - B4-04:    SelfTradeCalibrator per-code tick_size 退价、minSamples=0 NaN 防护
 *   - C3-02/C3-05: 模零/除零守卫、整数手取整、ThetaGrid strtod 严格解析
 *   - P-5:      IC/Scale 连续定容环形数组 3000 tick 逐比特一致与非 IC 拍开销基准
 */

#include <gtest/gtest.h>

#include "../WtFutuCore/signals/MarketDataContext.h"
#include "../WtFutuCore/signals/OFISignalSource.h"
#include "../WtFutuCore/signals/MomentumSignalSource.h"
#include "../WtFutuCore/signals/VolatilitySignalSource.h"
#include "../WtFutuCore/signals/LeadLagSignalSource.h"
#include "../WtFutuCore/signals/SignalAggregator.h"
#include "../WtFutuCore/signals/ICWeightTracker.h"
#include "../WtFutuCore/signals/TickTransactionInferer.h"
#include "../WtFutuCore/toxicity/PredictiveToxicity.h"
#include "../WtFutuCore/toxicity/ToxicFlowDetector.h"
#include "../WtFutuCore/toxicity/SelfTradeCalibrator.h"
#include "../WtFutuCore/quoting/QuoteMode.h"
#include "../WtFutuCore/arb/CrossLegContext.h"
#include "../WtFutuCore/arb/strategies/MeanReversionStrategy.h"
#include "../WtFutuCore/arb/strategies/StatisticalArbStrategy.h"
#include "../WtFutuCore/arb/strategies/TrendFollowingStrategy.h"
#include "../WtFutuCore/arb/strategies/PairsTradingStrategy.h"
#include "../WtFutuCore/arb/strategies/ThetaGridStrategy.h"
#include "../WtFutuCore/arb/SpreadCalculator.h"
#include "../WtFutuCore/infra/FutuTime.h"
#include "../WTSUtils/WTSCfgLoader.h"
#include "../Includes/WTSDataDef.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>
#include <unordered_map>
#include <vector>
#include <unistd.h>

using namespace futu;

namespace
{

// HHMMSSmmm -> 当日线性 ms 逆变换（仅测试构造用）：保证小线性 mock 值往返精确
uint32_t toActionTime(uint64_t linear_ms)
{
    const uint32_t ms = static_cast<uint32_t>(linear_ms % 1000ULL);
    const uint64_t total_s = linear_ms / 1000ULL;
    const uint32_t ss = static_cast<uint32_t>(total_s % 60ULL);
    const uint32_t mm = static_cast<uint32_t>((total_s / 60ULL) % 60ULL);
    const uint32_t hh = static_cast<uint32_t>(total_s / 3600ULL);
    return hh * 10000000u + mm * 100000u + ss * 1000u + ms;
}

struct TickDeleter
{
    void operator()(wtp::WTSTickData* p) const
    {
        if (p)
            p->release();
    }
};
using TickPtr = std::unique_ptr<wtp::WTSTickData, TickDeleter>;

TickPtr makeTick(const std::string& code,
                 double bid,
                 double ask,
                 double bid_qty,
                 double ask_qty,
                 double price,
                 uint32_t action_time,
                 double volume = 0.0,
                 double total_volume = 0.0,
                 uint32_t action_date = 20261223)
{
    TickPtr t(wtp::WTSTickData::create(code.c_str()));
    auto& s = t->getTickStruct();
    s.bid_prices[0] = bid;
    s.ask_prices[0] = ask;
    s.bid_qty[0] = bid_qty;
    s.ask_qty[0] = ask_qty;
    s.price = price;
    s.action_time = action_time;
    s.action_date = action_date;
    s.volume = volume;
    s.total_volume = total_volume;
    return t;
}

bool sameBits(double a, double b)
{
    return std::memcmp(&a, &b, sizeof(double)) == 0;
}

// 确定性 xorshift64 PRNG
struct Rng
{
    uint64_t s = 0x9E3779B97F4A7C15ULL;
    uint64_t nextU64()
    {
        uint64_t x = s;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        s = x;
        return x * 0x2545F4914F6CDD1DULL;
    }
    // [-1, 1) 均匀伪随机
    double uniSigned() { return static_cast<double>(nextU64() >> 11) * (1.0 / 9007199254740992.0) * 2.0 - 1.0; }
};

// 临时目录 + CWD 切换 RAII（均在 temp_directory_path() 下，带 PID，析构逆序先恢复 CWD 再删目录）
struct TempDirGuard
{
    std::filesystem::path dir;
    TempDirGuard()
    {
        dir = std::filesystem::temp_directory_path() /
              ("w1t_sig_" + std::to_string(static_cast<long long>(getpid())) + "_" +
               std::to_string(reinterpret_cast<uintptr_t>(this)));
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
    }
    ~TempDirGuard() { std::filesystem::remove_all(dir); }
};

struct CwdGuard
{
    std::filesystem::path old_path;
    explicit CwdGuard(const std::filesystem::path& target) : old_path(std::filesystem::current_path())
    {
        std::filesystem::current_path(target);
    }
    ~CwdGuard() { std::filesystem::current_path(old_path); }
};

//==============================================================================
// 独立原算法参照（std::deque 版本，表达式逐字复制自改动前 ICWeightTracker.h）
//==============================================================================

struct RefRollingIC
{
    std::deque<double> signal_history;
    std::deque<double> return_history;
    uint32_t window;
    uint32_t horizon;
    std::deque<double> pending_signals;
    double current_ic = 0.0;
    double current_ir = 0.0;
    uint32_t update_counter = 0;

    explicit RefRollingIC(uint32_t w = 2000, uint32_t h = 5) : window(w), horizon(h) {}

    void recordSignal(double signal_val) { pending_signals.push_back(signal_val); }

    void recordReturn(double future_return)
    {
        if (pending_signals.empty())
            return;

        double sig = pending_signals.front();
        pending_signals.pop_front();

        if (std::abs(sig) < 1e-6)
            return;

        signal_history.push_back(sig);
        return_history.push_back(future_return);

        if (signal_history.size() > window) {
            signal_history.pop_front();
            return_history.pop_front();
        }
    }

    void update()
    {
        if (signal_history.size() < 50)
            return;

        double ic = computeCorr();

        uint32_t num_segments = 10;
        uint32_t seg_size = signal_history.size() / num_segments;
        if (seg_size < 10) {
            current_ic = ic;
            current_ir = 0.0;
            return;
        }

        std::vector<double> segment_ics;
        for (uint32_t s = 0; s < num_segments; s++) {
            uint32_t start = s * seg_size;
            uint32_t end = (s == num_segments - 1) ? signal_history.size() : start + seg_size;

            double seg_ic = computeCorrRange(start, end);
            segment_ics.push_back(seg_ic);
        }

        double mean_ic = 0;
        for (double v : segment_ics)
            mean_ic += v;
        mean_ic /= segment_ics.size();

        double std_ic = 0;
        for (double v : segment_ics)
            std_ic += (v - mean_ic) * (v - mean_ic);
        std_ic = std::sqrt(std_ic / segment_ics.size());

        current_ic = ic;
        current_ir = (std_ic > 1e-6) ? mean_ic / std_ic : 0.0;
    }

private:
    double computeCorr() const { return computeCorrRange(0, signal_history.size()); }

    double computeCorrRange(size_t start, size_t end) const
    {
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

class RefScaleTracker
{
    std::deque<double> _abs_history;
    std::vector<double> _sorted_cache;
    uint32_t _window;
    uint32_t _update_interval;
    uint32_t _tick_count = 0;
    double _cached_scale = 1.0;
    double _min_scale;
    double _percentile;

public:
    explicit RefScaleTracker(uint32_t window = 500,
                             uint32_t update_interval = 20,
                             double percentile = 0.95,
                             double min_scale = 0.01)
        : _window(window), _update_interval(update_interval), _min_scale(min_scale), _percentile(percentile)
    {}

    void record(double signal_val)
    {
        _abs_history.push_back(std::abs(signal_val));
        if (_abs_history.size() > _window) {
            _abs_history.pop_front();
        }
        _tick_count++;
    }

    double getScale()
    {
        if (_abs_history.size() < 20)
            return 1.0;

        if (_tick_count % _update_interval != 0) {
            return _cached_scale;
        }

        _sorted_cache.assign(_abs_history.begin(), _abs_history.end());
        size_t idx = static_cast<size_t>(_percentile * _sorted_cache.size());
        if (idx >= _sorted_cache.size())
            idx = _sorted_cache.size() - 1;
        std::nth_element(_sorted_cache.begin(), _sorted_cache.begin() + idx, _sorted_cache.end());

        double scale = _sorted_cache[idx];
        _cached_scale = std::max(scale, _min_scale);
        return _cached_scale;
    }

    double normalize(double signal_val)
    {
        double scale = getScale();
        return std::clamp(signal_val / scale, -1.0, 1.0);
    }
};

// 原 AdaptiveWeightFramework 参照（含原 unordered_map<RollingIC> 遍历与固定 entries 求和）
class RefWeightFramework
{
public:
    using Config = AdaptiveWeightFramework::Config;

    explicit RefWeightFramework(const Config& cfg = Config()) : _cfg(cfg)
    {
        for (uint8_t i = 0; i < static_cast<uint8_t>(WeightedSignalType::COUNT); i++) {
            _ic_trackers[static_cast<WeightedSignalType>(i)] = RefRollingIC(cfg.ic_window, cfg.ic_horizon);
        }
    }

    bool processTick(const double slot_vals[5],
                     const bool enabled[5],
                     double mid,
                     double vol_percentile,
                     double avg_depth,
                     bool is_cross_term,
                     std::array<double, static_cast<size_t>(WeightedSignalType::COUNT)>& out_weights)
    {
        _tick_counter++;
        for (uint8_t i = 0; i < 5; i++) {
            if (enabled[i])
                _ic_trackers[static_cast<WeightedSignalType>(i)].recordSignal(slot_vals[i]);
        }

        const uint32_t ic_horizon = _cfg.ic_horizon;
        _mid_history_for_ic.push_back(mid);
        if (_mid_history_for_ic.size() > static_cast<size_t>(ic_horizon) + 1)
            _mid_history_for_ic.pop_front();
        if (_tick_counter > ic_horizon && _mid_history_for_ic.size() > ic_horizon) {
            double future_return = mid - _mid_history_for_ic.front();
            for (auto& kv : _ic_trackers)
                kv.second.recordReturn(future_return);
        }

        if (_tick_counter % _cfg.ic_update_interval == 0) {
            for (auto& kv : _ic_trackers)
                kv.second.update();
        }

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

    double getIC(WeightedSignalType type) const { return _ic_trackers.at(type).current_ic; }
    double getIR(WeightedSignalType type) const { return _ic_trackers.at(type).current_ir; }

private:
    Config _cfg;
    std::unordered_map<WeightedSignalType, RefRollingIC> _ic_trackers;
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

        std::array<double, static_cast<size_t>(WeightedSignalType::COUNT)> weights{};
        double raw_sum = 0;

        for (int i = 0; i < 5; i++) {
            if (!enabled[i])
                continue;
            auto type = entries[i].type;
            double w_base = entries[i].base_weight;
            double regime_factor = getRegimeFactor(type, regime, is_cross_term);
            double ir = _ic_trackers[type].current_ir;
            double ic_factor = 1.0 + std::tanh(ir * 2.0);
            ic_factor = std::max(0.3, std::min(2.0, ic_factor));
            double signal_sign = (entries[i].signal_val > 0) ? 1.0 : -1.0;
            double consistency_boost = 1.0;
            if (weighted_direction != 0.0) {
                double majority_sign = (weighted_direction > 0) ? 1.0 : -1.0;
                consistency_boost = (signal_sign == majority_sign && std::abs(entries[i].signal_val) > 0.01)
                                        ? (0.8 + 0.4 * consistency)
                                        : (1.2 - 0.4 * consistency);
            }
            double w = w_base * regime_factor * ic_factor * consistency_boost;
            w = std::max(_cfg.weight_floor, w);
            weights[static_cast<size_t>(type)] = w;
            raw_sum += w;
        }

        if (raw_sum > 0) {
            for (auto& w : weights) {
                w /= raw_sum;
            }
        }
        for (auto& w : weights) {
            w = std::min(_cfg.weight_cap, w);
        }
        return weights;
    }
};

} // namespace

//==============================================================================
// 1. CORE-11b 信号链时间线性化
//==============================================================================

TEST(FixSigTime, CrossMinuteRealActionTimeDoesNotTriggerGap)
{
    // linearMsOfDay 基础事实核验
    EXPECT_EQ(futu::linearMsOfDay(112959900u), 41399900ULL);
    EXPECT_EQ(futu::linearMsOfDay(113000100u), 41400100ULL);
    EXPECT_EQ(futu::linearMsOfDay(113000100u) - futu::linearMsOfDay(112959900u), 200ULL);

    MarketDataContext book;
    book.setContract("INE.ec2611", 0.2);
    book.setLargeTradeThreshold(50.0);

    OFISignalSource ofi;
    MomentumSignalSource mom;
    RealizedVolSignalSource vol;
    vol.setWindowSize(20);

    // 从 11:29:54.500 起每 500ms 一拍：到 11:29:59.500 已有 10 个价格 (9 个收益，动量已 valid)
    uint32_t t = 112954500u; // 11:29:54.500
    int step = 0;
    for (; t <= 112959500u; ) {
        const double mid = 3700.0 + 0.4 * step; // 每拍变动确保非零收益
        auto tick = makeTick("INE.ec2611", mid - 0.1, mid + 0.1, 30 + (step % 3), 40 - (step % 3), mid, t);
        book.onTick(tick.get());
        ofi.update(book);
        mom.update(book);
        vol.update(book);
        ++step;
        // 到最后一拍 112959500 停，否则继续按 500ms
        if (t == 112959500u)
            break;
        const uint32_t hhmm = t / 100000u;
        uint32_t ssms = t % 100000u + 500u;
        t = hhmm * 100000u + ssms; // 54.5 -> 55.0 ... 59.5 均未跨分
    }
    ASSERT_TRUE(mom.result().valid) << "11:29:59.500 动量应已就绪";
    ASSERT_TRUE(ofi.result().valid) << "11:29:59.500 OFI 应已就绪";
    ASSERT_TRUE(vol.getVolatility().valid) << "11:29:59.500 波动率应已就绪";

    // 跨分钟第 1 拍：11:30:00.100（真实仅差 600ms，压缩整数差 40600ms）
    {
        const double mid = 3700.0 + 0.4 * step + 0.3;
        auto tick = makeTick("INE.ec2611", mid - 0.1, mid + 0.1, 35, 31, mid, 113000100u);
        book.onTick(tick.get());
        EXPECT_EQ(book.getTimestamp(), futu::linearMsOfDay(113000100u));
        ofi.update(book);
        mom.update(book);
        vol.update(book);
        EXPECT_TRUE(ofi.result().valid) << "跨分钟 11:29:59.5→11:30:00.1 不得触发 OFI 5s gap 丢帧";
        EXPECT_TRUE(mom.result().valid) << "跨分钟第 1 拍动量不得被假 gap 置 invalid";
        EXPECT_TRUE(vol.getVolatility().valid) << "跨分钟第 1 拍波动率不得被假 gap 置 invalid";
        EXPECT_EQ(mom.result().timestamp, 41400100ULL);
    }

    // 真间隙对照：11:29:50.000 → 11:29:56.000 真实差 6s > 5s 必须触发 gap
    OFISignalSource ofi2;
    MomentumSignalSource mom2;
    {
        auto t1 = makeTick("INE.ec2611", 100.0, 100.2, 10, 10, 100.1, 112950000u);
        book.onTick(t1.get());
        ofi2.update(book);
        auto t2 = makeTick("INE.ec2611", 100.0, 100.2, 10, 2, 100.2, 112950500u);
        book.onTick(t2.get());
        ofi2.update(book);
        ASSERT_TRUE(ofi2.result().valid);
        auto t3 = makeTick("INE.ec2611", 100.0, 100.2, 10, 1, 100.2, 112956000u);
        book.onTick(t3.get());
        EXPECT_EQ(book.getTimestamp() - futu::linearMsOfDay(112950500u), 5500ULL);
        ofi2.update(book);
        EXPECT_FALSE(ofi2.result().valid) << "真实 5.5s 间隙必须触发 gap 丢帧";
        EXPECT_EQ(futu::linearMsOfDay(112956000u) - futu::linearMsOfDay(112950000u), 6000ULL);
    }
}

TEST(FixSigTime, TradeFlowWindowDoesNotCollapseAcrossMinute)
{
    MarketDataContext book;
    book.setContract("INE.ec2611", 0.2);
    book.setLargeTradeThreshold(50.0);

    // prime 11:29:59.000, last=ask 触发 SPREAD_CROSS_UP，ask 消耗 -> 买方发起高置信推断
    {
        auto t0 = makeTick("INE.ec2611", 100.0, 100.2, 50, 100, 100.2, 112959000u);
        book.onTick(t0.get());
        EXPECT_EQ(book.getTradeFlowAnalysis().recent_trades, 0);
    }
    // 11:29:59.900: ask 100→80, 推断成交 vol=20
    {
        auto t1 = makeTick("INE.ec2611", 100.0, 100.2, 50, 80, 100.2, 112959900u);
        book.onTick(t1.get());
        ASSERT_EQ(book.getTradeFlowAnalysis().recent_trades, 1);
    }
    // 11:30:00.100: 距上一条推断仅 200ms（修复前压缩差 40200ms 会把上一条错误驱逐，recent_trades 变 1）
    {
        auto t2 = makeTick("INE.ec2611", 100.0, 100.2, 50, 60, 100.2, 113000100u);
        book.onTick(t2.get());
        EXPECT_EQ(book.getTradeFlowAnalysis().recent_trades, 2)
            << "跨分钟仅 200ms，5s TradeFlow 窗旧记录不得被驱逐";
        EXPECT_GT(book.getTradeFlowAnalysis().net_flow, 0.0);
    }
    // 11:30:04.950: 距 t2(11:30:00.100) 4.85s < 5s（inferer 接受），距 t1(11:29:59.900) 5.05s > 5s（t1 过期）
    // → t1 被时间窗淘汰、t2 与当前 t3 保留 = 2 条（验证线性时间窗按真实毫秒精确裁剪）
    {
        auto t3 = makeTick("INE.ec2611", 100.0, 100.2, 50, 40, 100.2, 113004950u);
        book.onTick(t3.get());
        EXPECT_EQ(book.getTradeFlowAnalysis().recent_trades, 2) << "超 5s 的 t1 过期淘汰，未超时的 t2 与 t3 保留";
    }
}

TEST(FixSigTime, TickInfererTickOverloadLinearizesAndMockLinearContractPreserved)
{
    TickTransactionInferer inf;
    // 经 WTSTickData 入口（压缩 actiontime）11:29:59.900 → 11:30:00.100 仅 200ms 不拒帧
    {
        auto t0 = makeTick("INE.ec2611", 100.0, 100.2, 50, 50, 100.1, 112959900u);
        auto r0 = inf.inferFromTick(t0.get());
        EXPECT_EQ(r0.timestamp, futu::linearMsOfDay(112959900u));
    }
    {
        auto t1 = makeTick("INE.ec2611", 100.0, 100.2, 50, 30, 100.1, 113000100u);
        auto r1 = inf.inferFromTick(t1.get());
        EXPECT_EQ(r1.timestamp, 41400100ULL);
        EXPECT_GT(r1.volume, 0.0) << "跨分钟 200ms 真实间隔不得在 inferer 内触发 5s gap 拒帧";
        EXPECT_GT(r1.confidence, 0.0);
    }

    // 小线性 mock 兼容：1000→1050→1100 间隔 50ms（且 0..59.999s 内 actiontime 编码数值恰等于线性 ms）
    EXPECT_EQ(futu::linearMsOfDay(1000u), 1000ULL);
    EXPECT_EQ(futu::linearMsOfDay(1050u), 1050ULL);
    TickTransactionInferer mock_inf;
    auto m0 = mock_inf.inferFromTick(100.0, 100.2, 50, 50, 100.1, 0, 1000);
    EXPECT_EQ(m0.confidence, 0.0);
    auto m1 = mock_inf.inferFromTick(100.0, 100.2, 50, 40, 100.1, 0, 1050);
    EXPECT_GT(m1.confidence, 0.0) << "50ms 间隔的线性 mock 不得被判为跨间隙";
    EXPECT_EQ(m1.timestamp, 1050ULL);

    // 小时间戳 pruneHistory 饱和减法守卫：current_time < window_ms 不下溢清空全部
    TickTransactionInferer small_inf;
    TickInfererConfig scfg;
    scfg.imbalance_window_ms = 5000;
    scfg.tick_size = 0.2; // 与 0.2 价差匹配，避免默认 1.0 tick_size 带宽覆盖整个价差
    small_inf.setConfig(scfg);
    small_inf.inferFromTick(100.0, 100.2, 50, 50, 100.2, 0, 10);
    auto s1 = small_inf.inferFromTick(100.0, 100.2, 50, 30, 100.2, 0, 20);
    ASSERT_GT(s1.confidence, 0.0);
    EXPECT_GT(small_inf.getFlowStats().buy_volume, 0.0) << "current_time=20 < window=5000 不得下溢误剪记录";
}

TEST(FixSigTime, CrossLegContextLinearContractAndActionTimeWrapper)
{
    CrossLegContext::Config cfg;
    cfg.smooth_window = 20;
    cfg.compare_window_ms = 5000;
    cfg.co_move_window_ms = 5000;
    cfg.max_age_ms = 0; // CrossLeg 该参数保留 0=关闭时龄语义，本用例专测窗口/间隙
    cfg.gap_guard_ms = 5000;

    // A. 显式包装 onLegActionTime 接收真实压缩 actiontime 跨分钟
    CrossLegContext ctx(cfg);
    ctx.setLegs("A", "B");
    // 11:29:59.600 双腿基准
    ctx.onLegActionTime("A", 100.0, 112959600u);
    ctx.onLegActionTime("B", 100.0, 112959600u);
    // 11:30:00.000 (真实 +400ms): leg1 +10, leg2 +5，同时跨越分钟
    ctx.onLegActionTime("A", 110.0, 113000000u);
    ctx.onLegActionTime("B", 105.0, 113000000u);
    // 触发一次 recompute（B 在 +400ms 后再来一笔 B 微动）
    ctx.onLegActionTime("B", 105.0, 113000100u);
    const auto& out = ctx.output();
    EXPECT_EQ(out.ts, futu::linearMsOfDay(113000100u));
    // 若跨分钟触发 gap 清窗，abs1 变 0 → lag_ratio 回落默认 1.0；未清窗则 abs2/abs1 ≈ 0.5
    EXPECT_GT(out.lag_ratio, 0.1);
    EXPECT_LT(out.lag_ratio, 0.9);

    // B. 直接 onTick 线性 ms 契约（与 Mock 1000/1050/1100 一致）与真 6s gap 清空
    CrossLegContext ctx2(cfg);
    ctx2.setLegs("A", "B");
    ctx2.onTick("A", 100.0, 1000);
    ctx2.onTick("B", 100.0, 1000);
    ctx2.onTick("A", 110.0, 1050);
    ctx2.onTick("B", 105.0, 1100);
    EXPECT_EQ(ctx2.output().ts, 1100ULL);
    EXPECT_GT(ctx2.output().lag_ratio, 0.1);
    EXPECT_LT(ctx2.output().lag_ratio, 0.9);
    // 真 gap +10s
    ctx2.onTick("A", 120.0, 11100);
    EXPECT_EQ(ctx2.output().lag_ratio, 1.0);
    EXPECT_EQ(ctx2.output().co_move, -1);

    // C. max_age_ms 超龄保护
    CrossLegContext::Config age_cfg;
    age_cfg.max_age_ms = 1000;
    CrossLegContext ctx3(age_cfg);
    ctx3.setLegs("A", "B");
    ctx3.onTick("A", 100.0, 10000);
    ctx3.onTick("B", 100.0, 10000);
    ctx3.onTick("A", 101.0, 10500);
    ctx3.onTick("B", 101.0, 10500);
    ctx3.onTick("A", 102.0, 12000); // leg2 已 1500ms 未更新 > 1000ms
    EXPECT_EQ(ctx3.output().lag_ratio, 1.0);
    EXPECT_EQ(ctx3.output().co_move, -1);
}

//==============================================================================
// 2. CORE-06 VPIN 量源/权重/shadow 与 LeadLag
//==============================================================================

TEST(ToxicShadow, VpinTotalVolumeDiffClosesBucketsAndObservesWithoutHardStop)
{
    PredictiveToxicity pt;
    PredictiveToxicityConfig cfg;
    cfg.vpin_bucket_size = 100;
    cfg.min_warmup_buckets = 3;
    cfg.vpin_window = 10;
    cfg.vpin_threshold = 0.5;
    cfg.alpha_threshold = 0.2;
    EXPECT_TRUE(cfg.vpin_shadow_only) << "vpin_shadow_only 默认必须 true";
    pt.setConfig(cfg);
    pt.setBucketSize(100);

    double tv = 10000.0;
    // 第 0 拍建立 totalvolume 基线（不把开盘累计量计入桶）
    {
        auto t0 = makeTick("INE.ec2611", 99.5, 100.0, 50, 50, 100.0, 93000000u, 0.0, tv);
        pt.onTickVolume("INE.ec2611", t0.get());
    }
    // volume() 恒 0, totalvolume() 每拍 +60，价格=ask 全买 -> 每桶 imbalance=1.0，VPIN 收敛到 1.0
    for (int i = 1; i <= 20; ++i) {
        tv += 60.0;
        const uint32_t at = 93000000u + static_cast<uint32_t>(i) * 1000u; // 09:30:01.000 ... 均合法 HHMMSSmmm
        auto t = makeTick("INE.ec2611", 99.5, 100.0, 50, 50, 100.0, at, 0.0, tv);
        pt.onTickVolume("INE.ec2611", t.get());
    }

    PredictiveToxicityResult res = pt.analyze();
    EXPECT_TRUE(res.vpin_ready);
    EXPECT_NEAR(res.vpin, 1.0, 1e-9);
    EXPECT_NEAR(pt.getObservedVpin(), 1.0, 1e-9);
    EXPECT_NEAR(pt.getVpin(), 1.0, 1e-9);
    EXPECT_GT(pt.getObservedToxicScore(), cfg.alpha_threshold) << "真实综合分不被 shadow 归零";
    EXPECT_GT(pt.getObservedMaxVpin(), 0.99);
    EXPECT_GT(pt.getObservedAboveThresholdCount(), 0u) << "shadow 下确实在算且超阈计数增长，只是不硬停";
    EXPECT_FALSE(res.is_toxic) << "vpin_shadow_only=true 时 VPIN 超阈不得硬停";

    // 显式关闭 shadow 后允许按阈值触发
    cfg.vpin_shadow_only = false;
    pt.setConfig(cfg);
    EXPECT_TRUE(pt.analyze().is_toxic) << "vpin_shadow_only=false 时超阈正常触发";
}

TEST(ToxicShadow, CombinedScoreNotDilutedWhenVpinNotReady)
{
    PredictiveToxicity pt;
    PredictiveToxicityConfig cfg;
    cfg.vpin_weight = 0.5;
    cfg.min_warmup_buckets = 5;
    cfg.alpha_threshold = 0.6;
    cfg.ofi_weight = 1.0;
    cfg.trade_weight = 0.0;
    cfg.vpin_shadow_only = false; // 先验证权重公式本身触发能力
    pt.setConfig(cfg);

    AlphaResult alpha;
    alpha.ofi_component = 0.8;
    TradeImbalanceResult trade;
    trade.imbalance_ratio = 0.0;
    trade.large_trade_ratio = 0.0;
    pt.updateAlpha(alpha, trade);

    PredictiveToxicityResult res = pt.analyze();
    EXPECT_FALSE(res.vpin_ready);
    EXPECT_DOUBLE_EQ(res.alpha_toxicity, 0.8);
    EXPECT_DOUBLE_EQ(res.combined_score, 0.8) << "!vpin_ready 时不得乘 (1-vpin_weight) 把 alpha 稀释一半";
    EXPECT_TRUE(res.is_toxic) << "0.8 > 0.6 未被稀释故触发（旧代码 0.4 < 0.6 漏触发）";

    // w_alpha = 0 边界不除零、仍返回 alpha
    cfg.vpin_weight = 1.0;
    cfg.vpin_shadow_only = true;
    pt.setConfig(cfg);
    res = pt.analyze();
    EXPECT_FALSE(res.vpin_ready);
    EXPECT_TRUE(std::isfinite(res.combined_score));
    EXPECT_DOUBLE_EQ(res.combined_score, 0.8);
    EXPECT_FALSE(res.is_toxic);
}

TEST(ToxicShadow, TotalVolumeRollbackDateResetAndPerCodeIsolation)
{
    // A. 总量回落无 uint 下溢、跨日重置基线
    PredictiveToxicity pt;
    PredictiveToxicityConfig cfg;
    cfg.vpin_bucket_size = 100;
    cfg.min_warmup_buckets = 2;
    cfg.vpin_window = 10;
    pt.setConfig(cfg);
    pt.setBucketSize(100);

    uint32_t seq = 0;
    auto feed = [&](const char* code, double tv, uint32_t date) {
        ++seq;
        auto t = makeTick(code, 99.5, 100.0, 50, 50, 100.0, 90000000u + seq * 1000u, 0.0, tv, date);
        pt.onTickVolume(code, t.get());
    };

    feed("C.A", 1000.0, 20261223); // 基线 1000
    feed("C.A", 1080.0, 20261223); // +80 买 -> 当前桶 80
    feed("C.A", 1010.0, 20261223); // 总量回落 1080→1010：必须 delta=0 且基线推进到 1010
    EXPECT_FALSE(pt.analyze().vpin_ready) << "总量回落不得 uint 下溢伪造巨量成交闭桶";
    feed("C.A", 1020.0, 20261223); // 从 1010 起 +10 → 桶 90，仍未闭桶
    EXPECT_FALSE(pt.analyze().vpin_ready) << "回落后基线应为 1010（+10 后 90 未达 100 桶）";
    feed("C.A", 1035.0, 20261223); // +15 → 桶 105 闭第 1 桶，余量 5 结转
    ASSERT_FALSE(pt.analyze().vpin_ready); // 仅 1 桶 < warmup 2
    EXPECT_NEAR(pt.getObservedVpin(), 1.0, 1e-9);

    // 跨交易日且总量远低于昨日：重置基线，本拍不产增量
    feed("C.A", 50.0, 20261224);  // 新日基线 50，当前桶仍为结转 5
    feed("C.A", 110.0, 20261224); // +60 → 当前桶 65，仍未闭第 2 桶
    EXPECT_FALSE(pt.analyze().vpin_ready) << "跨日首拍不得把旧总量差或结转前量误闭桶";
    feed("C.A", 145.0, 20261224); // +35 → 65+35=100 闭第 2 桶
    EXPECT_TRUE(pt.analyze().vpin_ready);

    // B. 多合约共享实例：各合约 totalvolume 基线隔离
    PredictiveToxicity multi;
    PredictiveToxicityConfig mcfg;
    mcfg.vpin_bucket_size = 50;
    mcfg.min_warmup_buckets = 2;
    mcfg.vpin_window = 10;
    multi.setConfig(mcfg);
    multi.setBucketSize(50);

    double tv1 = 1000.0, tv2 = 5000.0;
    // 基线初始化拍（各自不产增量）
    {
        auto a0 = makeTick("C.1", 99.5, 100.0, 50, 50, 100.0, 90000000u, 0.0, tv1);
        auto b0 = makeTick("C.2", 99.5, 100.0, 50, 50, 99.5, 90001000u, 0.0, tv2); // price=bid → C.2 卖向
        multi.onTickVolume("C.1", a0.get());
        multi.onTickVolume("C.2", b0.get());
        EXPECT_FALSE(multi.analyze().vpin_ready) << "基线初始化拍不产增量";
    }
    // 两轮各 C.1 +30 买 / C.2 +20 卖 = 每桶恰好 50 量 (30 买 + 20 卖)
    for (int step = 1; step <= 2; ++step) {
        tv1 += 30.0;
        tv2 += 20.0;
        auto a = makeTick("C.1", 99.5, 100.0, 50, 50, 100.0, 90000000u + step * 200000u, 0.0, tv1);
        auto b = makeTick("C.2", 99.5, 100.0, 50, 50, 99.5, 90001000u + step * 200000u, 0.0, tv2);
        multi.onTickVolume("C.1", a.get());
        multi.onTickVolume("C.2", b.get());
        if (step == 1) {
            EXPECT_FALSE(multi.analyze().vpin_ready)
                << "两合约基线必须各自独立（若共享单一基线，C.2 的 5000 会一次灌出巨量桶）";
        }
    }
    EXPECT_TRUE(multi.analyze().vpin_ready) << "两轮各 +30/+20 应恰好闭满第 2 桶";
    EXPECT_NEAR(multi.getObservedVpin(), 0.2, 1e-9) << "每桶 30 买 + 20 卖 imbalance=10/50=0.2";
}

TEST(ToxicShadow, FacadeAndYamlVpinShadowOnlyConfig)
{
    wtp::WTSVariant* v_def = WTSCfgLoader::load_from_content("vpinThreshold: 0.6\n", true);
    ASSERT_NE(v_def, nullptr);
    ToxicityParams p_def = ToxicityParams::fromVariant(v_def);
    v_def->release();
    EXPECT_TRUE(p_def.vpin_shadow_only) << "yaml 缺省 vpinShadowOnly 默认 true";

    wtp::WTSVariant* v_off = WTSCfgLoader::load_from_content("vpinThreshold: 0.6\nvpinShadowOnly: false\n", true);
    ASSERT_NE(v_off, nullptr);
    ToxicityParams p_off = ToxicityParams::fromVariant(v_off);
    v_off->release();
    EXPECT_FALSE(p_off.vpin_shadow_only) << "yaml vpinShadowOnly:false 显式覆盖";

    ToxicFlowDetector det;
    p_def.adverse_threshold = 0.1;
    p_def.vpin_threshold = 0.1;
    p_def.self_trade_weight = 0.0;
    det.setParams(p_def);

    AlphaResult a;
    a.ofi_component = 0.9;
    a.alpha = 0.9;
    TradeImbalanceResult tr;
    tr.imbalance_ratio = 0.8;
    tr.large_trade_ratio = 0.5;
    det.updateMarketAlpha(a, tr);
    det.setBucketSize(100);
    for (int i = 1; i <= 8; ++i)
        det.onTrade(100.0, 100.0, i % 2 == 1, 1000 + i * 100);

    ToxicityMetrics m = det.analyze();
    EXPECT_GT(m.toxic_score, 0.1) << "门面 toxic_score 保留真实计算值";
    EXPECT_FALSE(m.is_toxic) << "门面 shadow=true 不输出 is_toxic 硬停";
    EXPECT_GT(det.getObservedToxicScore(), 0.1);
    EXPECT_GT(det.getObservedAboveThresholdCount(), 0u);
    EXPECT_GE(det.getObservedVpin(), 0.0);

    det.setParams(p_off);
    EXPECT_TRUE(det.analyze().is_toxic) << "vpinShadowOnly=false 恢复阈值触发";
}

TEST(LeadLagAndReset, LeadLagGapInvalidatesAndZeroMaxAgeUses3000)
{
    EXPECT_EQ(LeadLagSignalSource::Config().max_age_ms, 3000u);

    // max_age_ms=0 采用安全默认 3000ms（0 不再等于永不超时）
    LeadLagSignalSource::Config cfg;
    cfg.max_age_ms = 0;
    LeadLagSignalSource ll(cfg);
    ll.addLeadContract("anchor", 1.0);

    ll.updateLeadContract("anchor", 100.0, 10000);
    ll.updateLeadContract("anchor", 101.0, 10200); // +1% mid_change * 3000 -> alpha > 0
    ASSERT_TRUE(ll.result().valid);
    EXPECT_GT(ll.getAlphaValue(), 0.0);
    EXPECT_EQ(ll.result().timestamp, 10200ULL);

    MarketDataContext book;
    book.setContract("FOLLOW", 0.2);
    auto feedBookAt = [&](uint64_t linear_ms) {
        auto t = makeTick("FOLLOW", 99.9, 100.1, 10, 10, 100.0, toActionTime(linear_ms));
        book.onTick(t.get());
        ll.update(book);
    };

    feedBookAt(12500); // 距 anchor 最后样本 10200 仅 2300ms < 3000 -> 仍有效
    EXPECT_TRUE(ll.result().valid);
    feedBookAt(13600); // 距 10200 已 3400ms > 3000 -> 超龄失效
    EXPECT_FALSE(ll.result().valid) << "max_age_ms=0 必须按安全默认 3000ms 超时，不得永不超时";

    // 恢复 valid 后跨真 gap：立即 _result.valid=false，不再残留旧 last-value 有效位
    ll.updateLeadContract("anchor", 101.0, 13700); // 与上帧 anchor ts=10200 差 3500ms < 5000 -> 正常差分恢复
    ASSERT_TRUE(ll.result().valid);
    ll.updateLeadContract("anchor", 105.0, 13700 + 8000); // +8s > 5000ms 真间隙
    EXPECT_FALSE(ll.result().valid) << "跨真间隙清历史时必须同步清 _result.valid";

    // SignalAggregator 层面确认 invalid LL 分量不进入 alpha 加权
    SignalAggregatorConfig scfg;
    scfg.use_volatility = true;
    scfg.use_lead_lag = true;
    scfg.lead_lag_max_age_ms = 0; // 同样回落 3000ms
    SignalAggregator agg(scfg);
    agg.addLeadContract("anchor", 1.0);
    agg.updateLeadContract("anchor", 100.0, 10000);
    agg.updateLeadContract("anchor", 101.0, 10200);
    agg.updateLeadContract("anchor", 103.0, 20000); // +9.8s gap
    auto t = makeTick("FOLLOW", 99.9, 100.1, 10, 10, 100.0, toActionTime(20000));
    book.onTick(t.get());
    const SignalContext& ctx = agg.update(book);
    EXPECT_DOUBLE_EQ(ctx.alpha.lead_lag_component, 0.0) << "gap 后 LL invalid，不得把旧 alpha 注入合成";
}

//==============================================================================
// 3. B4-02 在线权重 reset 与 OFI 跨真间隙残留
//==============================================================================

TEST(LeadLagAndReset, ResetClearsPendingICAndPreservesConfig)
{
    // RollingIC 直接验证：reset 后 pending_signals 清空，后续 recordReturn 不与旧信号配对
    RollingIC ric(100, 5);
    for (int i = 1; i <= 8; ++i)
        ric.recordSignal(static_cast<double>(i)); // 8 个 pending，0 个已配对
    ASSERT_EQ(ric.pending_signals.size(), 8u);
    ric.reset();
    EXPECT_TRUE(ric.pending_signals.empty());
    EXPECT_EQ(ric.signal_history.size(), 0u);
    for (int i = 0; i < 10; ++i)
        ric.recordReturn(10.0 + i); // 若无清空，这些收益会与前 8 个旧 pending 信号配对入 history
    EXPECT_EQ(ric.signal_history.size(), 0u) << "reset 后前 10 笔收益绝不与 reset 前 pending 信号配对";

    // AdaptiveWeightFramework 完整 reset：清 pending + IC 历史，保留配置权重
    AdaptiveWeightFramework::Config wcfg;
    wcfg.base_ofi = 0.31;
    wcfg.ic_window = 80;
    wcfg.ic_horizon = 5;
    wcfg.ic_update_interval = 10;
    AdaptiveWeightFramework fw(wcfg);
    for (int i = 0; i < 60; ++i) {
        fw.recordSignal(WeightedSignalType::OFI, (i % 2 == 0) ? 1.0 : -1.0);
        fw.recordReturn((i % 3 == 0) ? 1.0 : -1.0);
    }
    fw.updateIC();
    fw.reset();
    for (int i = 0; i < 20; ++i)
        fw.recordReturn(50.0); // reset 前 pending 已清空 -> 不应产生任何新 history
    fw.updateIC();
    EXPECT_DOUBLE_EQ(fw.getIC(WeightedSignalType::OFI), 0.0);
    EXPECT_DOUBLE_EQ(fw.getIR(WeightedSignalType::OFI), 0.0);
    EXPECT_DOUBLE_EQ(fw.getConfig().base_ofi, 0.31);

    // SignalAggregator::reset 现在调完整 reset()：tick 计数、就绪状态、信号源与 IC 簿记全部归零
    SignalAggregatorConfig scfg;
    scfg.use_ofi = true;
    scfg.use_momentum = true;
    scfg.warmup_ticks = 5;
    scfg.ic_update_interval = 10;
    SignalAggregator agg(scfg);
    MarketDataContext book;
    book.setContract("INE.ec2611", 0.2);
    for (int i = 0; i < 12; ++i) {
        const double mid = 100.0 + 0.2 * (i % 5);
        auto t = makeTick("INE.ec2611", mid - 0.1, mid + 0.1, 10 + i, 20, mid, 90000000u + i * 500u);
        book.onTick(t.get());
        agg.update(book);
    }
    EXPECT_TRUE(agg.is_ready());
    agg.reset();
    EXPECT_FALSE(agg.is_ready()) << "reset 后 warmup 计数与信号源必须归零";
    EXPECT_EQ(agg.getContext().timestamp, 0ULL);
    EXPECT_DOUBLE_EQ(agg.getContext().mid_price, 0.0);
}

TEST(LeadLagAndReset, OfiTrueGapClearsCumulativeOfi)
{
    MarketDataContext book;
    book.setContract("INE.ec2611", 0.2);
    OFISignalSource ofi;

    // 午休前连续正 OFI 累积（ask 大量撤离）
    auto t0 = makeTick("INE.ec2611", 100.0, 100.2, 10, 100, 100.1, 112959000u);
    book.onTick(t0.get());
    ofi.update(book);
    for (int i = 1; i <= 10; ++i) {
        auto t = makeTick("INE.ec2611", 100.0, 100.2, 10, 100.0 - i * 5, 100.1, 112959000u + i * 300u);
        book.onTick(t.get());
        ofi.update(book);
    }
    ASSERT_TRUE(ofi.result().valid);
    ASSERT_GT(ofi.getCumulativeOFI(), 0.0);
    const double pre_gap_cum = ofi.getCumulativeOFI();
    EXPECT_GT(pre_gap_cum, 20.0);

    // 真跨午休间隙（11:29:57.000 → 11:30:05.000? 用 11:30:15.000 确保间隔 >5s）
    // 构造线性 ms 增量 20000ms 的 actiontime，避免跨越后分钟位手算出错
    const uint64_t base_linear = futu::linearMsOfDay(112959000u) + 10 * 300ULL;
    const uint64_t gap_linear = base_linear + 20000ULL;
    auto tg = makeTick("INE.ec2611", 100.0, 100.2, 10, 5, 100.1, toActionTime(gap_linear));
    book.onTick(tg.get());
    ofi.update(book);
    EXPECT_FALSE(ofi.result().valid);
    EXPECT_DOUBLE_EQ(ofi.getCumulativeOFI(), 0.0) << "真间隙帧必须清空累计 OFI 余额";
    EXPECT_DOUBLE_EQ(ofi.getCumulativeOFI(), 0.0);
    EXPECT_DOUBLE_EQ(static_cast<const OFISignalResult&>(ofi.result()).cumulative_ofi, 0.0);

    // 重新武装帧（+500ms）：prev 对齐新盘口
    auto t_rearm = makeTick("INE.ec2611", 100.0, 100.2, 10, 5, 100.1, toActionTime(gap_linear + 500ULL));
    book.onTick(t_rearm.get());
    ofi.update(book);

    // 间隙后首个有效差分：ask 量 5→7 增加 2 -> 本拍 OFI = -2；累计必须恰为 -2 而非 pre_gap_cum - 2
    auto t_next = makeTick("INE.ec2611", 100.0, 100.2, 10, 7, 100.1, toActionTime(gap_linear + 1000ULL));
    book.onTick(t_next.get());
    ofi.update(book);
    ASSERT_TRUE(ofi.result().valid);
    EXPECT_DOUBLE_EQ(ofi.getCumulativeOFI(), -2.0)
        << "午休后累计 OFI 不得混入午休前的累计余额";
}

//==============================================================================
// 4. B4-04 SelfTradeCalibrator per-code tick_size 与 minSamples=0
//==============================================================================

TEST(SelfTradePerCode, EcVsMaTickSizeRetreatAndAdverseMove)
{
    SelfTradeCalibrator cal;
    SelfTradeCalibratorConfig cfg;
    cfg.tick_size = 1.0; // 全局默认 1.0
    cal.setConfig(cfg);

    cal.setContractTickSize("INE.ec2611", 0.5);
    cal.setContractTickSize("CZCE.MA601", 1.0);
    // 无效 tickSize 忽略，不覆盖已有合法值
    cal.setContractTickSize("INE.ec2611", 0.0);
    cal.setContractTickSize("INE.ec2611", -0.5);
    cal.setContractTickSize("INE.ec2611", std::numeric_limits<double>::quiet_NaN());

    EXPECT_DOUBLE_EQ(cal.getContractTickSize("INE.ec2611"), 0.5);
    EXPECT_DOUBLE_EQ(cal.getContractTickSize("CZCE.MA601"), 1.0);
    EXPECT_DOUBLE_EQ(cal.getContractTickSize("CZCE.MA_fallback"), 1.0) << "未配置 code 回退默认 tick_size";

    // v2.0: retreat 硬边界由 Quoter/内钳按本合约 tick_size 计算 —— EC 3 tick*0.5=1.5 元, MA 3 tick*1=3 元
    ObligationBandInput ec_in;
    ec_in.tick_size = 0.5; ec_in.best_bid = 95.0; ec_in.best_ask = 105.0;
    ec_in.lower_limit = 1.0; ec_in.upper_limit = 200.0;
    ec_in.price_protection = false; ec_in.protect_ticks = -1.0;
    ec_in.raw_bid = 100.0; ec_in.raw_ask = 200.0;
    ec_in.bid_retreat_active = true; ec_in.bid_retreat_price = 100.0 - 3.0 * 0.5; // 98.5
    ec_in.ask_retreat_active = true; ec_in.ask_retreat_price = 200.0 + 3.0 * 0.5; // 201.5 超出上界测试单独看买侧
    ec_in.ask_retreat_active = false;
    long long lo_t = 0, hi_t = 0; double out_p = 0.0;
    ASSERT_TRUE(solveSingleLegBounds(ec_in, true, lo_t, hi_t, out_p));
    EXPECT_DOUBLE_EQ(out_p, 98.5) << "EC 3 tick * 0.5 = 1.5 元退幅, 不得算成 3 元";
    EXPECT_DOUBLE_EQ(static_cast<double>(hi_t) * 0.5, 98.5);

    ObligationBandInput ma_in = ec_in;
    ma_in.tick_size = 1.0; ma_in.best_bid = 90.0; ma_in.best_ask = 105.0;
    ma_in.raw_bid = 100.0;
    ma_in.bid_retreat_price = 100.0 - 3.0 * 1.0; // 97.0
    ASSERT_TRUE(solveSingleLegBounds(ma_in, true, lo_t, hi_t, out_p));
    EXPECT_DOUBLE_EQ(out_p, 97.0) << "MA tick=1 退幅保持 3 元";

    // move_ticks 内部计算同样按 per-code tick_size：EC 跌 0.6 元 = 1.2 tick（逆向），MA 跌 0.6 元 = 0.6 tick（非逆向）
    SelfTradeCalibrator cal2;
    SelfTradeCalibratorConfig c2;
    c2.tick_size = 1.0;
    c2.toxicity_window_ms = 1000;
    c2.move_threshold_ticks = 1.0;
    c2.min_samples = 1;
    cal2.setConfig(c2);
    cal2.setContractTickSize("INE.ec2611", 0.5);

    cal2.recordFill("INE.ec2611", 100.0, 1.0, true, 100.0, 0.5, 10000);
    cal2.onTick("INE.ec2611", 99.4, 10600); // elapsed=600 ∈ [500,1000], move=-0.6 元 = -1.2 EC tick
    EXPECT_DOUBLE_EQ(cal2.getCalibration("INE.ec2611").toxicity_level, 1.0);

    cal2.recordFill("CZCE.MA601", 100.0, 1.0, true, 100.0, 1.0, 10000);
    cal2.onTick("CZCE.MA601", 99.4, 10600); // move=-0.6 元 = -0.6 MA tick
    EXPECT_DOUBLE_EQ(cal2.getCalibration("CZCE.MA601").toxicity_level, 0.0);
}

TEST(SelfTradePerCode, MinSamplesZeroNoNaNAndFromVariantClamp)
{
    wtp::WTSVariant* v = WTSCfgLoader::load_from_content("minSamples: 0\n", true);
    ASSERT_NE(v, nullptr);
    SelfTradeCalibratorConfig vc = SelfTradeCalibratorConfig::fromVariant(v);
    v->release();
    EXPECT_GT(vc.min_samples, 0u);

    SelfTradeCalibrator cal;
    SelfTradeCalibratorConfig cfg;
    cfg.min_samples = 0; // 直灌 setConfig 也须收敛
    cfg.toxicity_window_ms = 1000; // 成熟窗 [500,1000] ms
    cal.setConfig(cfg);
    EXPECT_GT(cal.getConfig().min_samples, 0u);

    cal.recordFill("INE.ec2611", 100.0, 1.0, true, 100.0, 0.5, 10000);
    cal.onTick("INE.ec2611", 99.4, 10600); // 仅 1 个有效样本
    CalibrationResult r = cal.getCalibration("INE.ec2611");
    EXPECT_TRUE(std::isfinite(r.confidence));
    EXPECT_TRUE(std::isfinite(r.toxicity_level));
    EXPECT_TRUE(std::isfinite(r.direction_bias));
    EXPECT_EQ(r.sample_size, 1.0);
    EXPECT_NEAR(r.confidence, 0.2, 1e-9) << "minSamples 回落 5：1 样本置信度 1/5=0.2，不得 0/(0*2)=NaN 变 1.0";
    EXPECT_NE(r.confidence, 1.0);

    // NaN current_mid 输入：所有对外分数保持有限，绝不 NaN
    SelfTradeCalibrator cal_nan;
    cal_nan.setConfig(cfg);
    cal_nan.recordFill("INE.ec2611", 100.0, 1.0, true, 100.0, 0.5, 10000);
    cal_nan.onTick("INE.ec2611", std::numeric_limits<double>::quiet_NaN(), 10600);
    CalibrationResult rn = cal_nan.getCalibration("INE.ec2611");
    EXPECT_TRUE(std::isfinite(rn.confidence));
    EXPECT_TRUE(std::isfinite(rn.toxicity_level));
    EXPECT_TRUE(std::isfinite(rn.direction_bias));
    EXPECT_GE(rn.confidence, 0.0);
    EXPECT_LE(rn.confidence, 1.0);
}

//==============================================================================
// 5. C3-02 / C3-05 除零模零、整数手、atof 守卫
//==============================================================================

TEST(Guardrails, ZeroModuloIntervalsNeverSIGFPE)
{
    // RollingScaleTracker update_interval=0 直灌
    RollingScaleTracker st(100, 0);
    for (int i = 0; i < 500; ++i) {
        st.record(0.5 + 0.01 * (i % 13));
        const double s = st.getScale();
        const double n = st.normalize(s);
        EXPECT_TRUE(std::isfinite(s));
        EXPECT_TRUE(std::isfinite(n));
    }

    // AdaptiveWeightFramework ic_update_interval=0 直灌
    AdaptiveWeightFramework::Config wcfg;
    wcfg.ic_update_interval = 0;
    AdaptiveWeightFramework fw(wcfg);
    double vals[5] = {0.2, -0.1, 0.3, 0.05, -0.02};
    bool en[5] = {true, true, true, true, true};
    std::array<double, static_cast<size_t>(WeightedSignalType::COUNT)> w{};
    for (int i = 0; i < 300; ++i) {
        EXPECT_TRUE(fw.processTick(vals, en, 3700.0 + i * 0.2, 50.0, 500.0, false, w));
    }
    for (double x : w)
        EXPECT_TRUE(std::isfinite(x));

    // SignalAggregatorConfig 经 fromVariant 与 setConfig 双路径 0 收敛
    wtp::WTSVariant* v = WTSCfgLoader::load_from_content(
        "signals:\n  lead_lag:\n    window: 50\n    maxAgeMs: 0\n"
        "model:\n  type: linear\n  rollingInterval: 0\n  icUpdateInterval: 0\n",
        true);
    ASSERT_NE(v, nullptr);
    SignalAggregatorConfig scfg = SignalAggregatorConfig::fromVariant(v);
    v->release();
    EXPECT_EQ(scfg.rolling_interval, 20u);
    EXPECT_EQ(scfg.ic_update_interval, 50u);

    scfg.use_ofi = true;
    SignalAggregator agg(scfg);
    MarketDataContext book;
    book.setContract("INE.ec2611", 0.5);
    for (int i = 0; i < 160; ++i) {
        const double mid = 3700.0 + 0.5 * (i % 7);
        auto t = makeTick("INE.ec2611", mid - 0.25, mid + 0.25, 20 + i, 30, mid, 90000000u + i * 500u);
        book.onTick(t.get());
        agg.update(book);
    }
    EXPECT_TRUE(std::isfinite(agg.getContext().alpha.alpha));
}

TEST(Guardrails, MeanReversionZeroEntryZAndIntegerLots)
{
    MeanReversionStrategy mr;
    MeanReversionConfig cfg;
    cfg.entry_z_threshold = 0.0; // 除零配置
    cfg.base_qty = 3.7;
    mr.setConfig(cfg);

    SpreadState st;
    st.is_active = true;
    st.zscore = 5.0;
    st.spread_position = 0.0;
    SpreadSignal s = mr.generateSignal(st, 1000);
    EXPECT_EQ(s.type, SpreadSignalType::NONE) << "entry_z_threshold=0 不发信号";
    EXPECT_TRUE(std::isfinite(s.suggested_size));
    EXPECT_DOUBLE_EQ(mr.calculatePositionSize(5.0), 0.0);

    cfg.entry_z_threshold = -1.0;
    mr.setConfig(cfg);
    st.zscore = -5.0;
    s = mr.generateSignal(st, 1100);
    EXPECT_EQ(s.type, SpreadSignalType::NONE);
    st.zscore = std::numeric_limits<double>::quiet_NaN();
    s = mr.generateSignal(st, 1200);
    EXPECT_EQ(s.type, SpreadSignalType::NONE);

    // 正常阈值：calculatePositionSize 与开仓/加仓信号均为整数手且 >=1 才发
    cfg.entry_z_threshold = 2.0;
    cfg.base_qty = 3.7;
    mr.setConfig(cfg);
    EXPECT_DOUBLE_EQ(mr.calculatePositionSize(2.0), 3.0) << "floor(3.7*1.0)=3 整数手";
    EXPECT_DOUBLE_EQ(mr.calculatePositionSize(20.0), 5.0) << "3.7*(1+0.5*1)=5.55 → floor 5（再受 max_position 限）";
    st.zscore = 2.5;
    s = mr.generateSignal(st, 2000);
    ASSERT_EQ(s.type, SpreadSignalType::OPEN_SHORT_SPREAD);
    EXPECT_DOUBLE_EQ(s.suggested_size, std::floor(s.suggested_size));
    EXPECT_GE(s.suggested_size, 1.0);

    // 加仓分支 ×0.5 后也取整，且不足 1 手时不发单
    cfg.base_qty = 1.0;
    mr.setConfig(cfg);
    st.spread_position = 2.0;
    st.zscore = -2.0; // ratio=1.0 → size=1.0，add 原始 1.0*0.5=0.5 手 -> floor 0 -> 不发
    s = mr.generateSignal(st, 2100);
    EXPECT_EQ(s.type, SpreadSignalType::NONE) << "加仓不足 1 手不得发出 0.5 小数手信号";
    EXPECT_DOUBLE_EQ(s.suggested_size, 0.0);

    cfg.base_qty = 3.7; // 加仓 3.7*0.5=1.85 → floor 1 手
    mr.setConfig(cfg);
    s = mr.generateSignal(st, 2200);
    ASSERT_EQ(s.type, SpreadSignalType::OPEN_LONG_SPREAD);
    EXPECT_DOUBLE_EQ(s.suggested_size, 1.0);
}

TEST(Guardrails, StatTrendPairsIntegerLotsAndZeroDivSafe)
{
    // StatisticalArbStrategy
    StatisticalArbConfig scfg;
    scfg.min_samples = 10;
    scfg.entry_threshold = 0.1;
    scfg.base_qty = 3.7;
    StatisticalArbStrategy sa;
    sa.setConfig(scfg);
    SpreadState st;
    st.is_active = true;
    st.zscore = 8.0;
    st.spread_std = 1.0;
    st.correlation = 0.8;
    for (int i = 0; i < 20; ++i)
        sa.updateState(st, 1000 + i);
    SpreadSignal s = sa.generateSignal(st, 2000);
    ASSERT_TRUE(s.type == SpreadSignalType::OPEN_SHORT_SPREAD || s.type == SpreadSignalType::OPEN_LONG_SPREAD);
    EXPECT_DOUBLE_EQ(s.suggested_size, std::floor(s.suggested_size));
    EXPECT_GE(s.suggested_size, 1.0);
    EXPECT_TRUE(std::isfinite(s.confidence));

    scfg.base_qty = 0.2; // 小 base_qty 导致不足 1 手 -> 上层不发
    sa.setConfig(scfg);
    sa.reset();
    for (int i = 0; i < 20; ++i)
        sa.updateState(st, 1000 + i);
    s = sa.generateSignal(st, 2000);
    if (s.type == SpreadSignalType::OPEN_SHORT_SPREAD || s.type == SpreadSignalType::OPEN_LONG_SPREAD)
        EXPECT_GE(s.suggested_size, 1.0);
    else
        EXPECT_DOUBLE_EQ(s.suggested_size, 0.0);

    // TrendFollowingStrategy
    TrendFollowingConfig tcfg;
    tcfg.fast_ma_period = 3;
    tcfg.slow_ma_period = 5;
    tcfg.confirmation_bars = 1;
    tcfg.min_trend_strength = 0.0001;
    tcfg.base_qty = 2.7;
    TrendFollowingStrategy tf;
    tf.setConfig(tcfg);
    for (int i = 0; i < 60; ++i) {
        st.current_spread = 10.0 + i * 0.5;
        tf.updateSpread(st.current_spread, 1000 + i);
    }
    s = tf.generateSignal(st, 2000);
    ASSERT_EQ(s.type, SpreadSignalType::OPEN_LONG_SPREAD);
    EXPECT_DOUBLE_EQ(s.suggested_size, std::floor(s.suggested_size));
    EXPECT_GE(s.suggested_size, 1.0);

    tcfg.min_trend_strength = 0.0; // 原除零配置：不得产生 NaN 信号
    tf.setConfig(tcfg);
    s = tf.generateSignal(st, 2100);
    EXPECT_TRUE(std::isfinite(s.confidence));
    EXPECT_TRUE(std::isfinite(s.suggested_size));

    // PairsTradingStrategy 零 entry_z_threshold 守卫
    PairsTradingStrategy pairs;
    PairsTradingConfig pcfg;
    pcfg.entry_z_threshold = 0.0;
    pcfg.min_samples = 10;
    pairs.setConfig(pcfg);
    for (int i = 0; i < 150; ++i)
        pairs.updatePrices(100.0 + i * 0.1, 90.0 + i * 0.09, 1000 + i * 100);
    st.current_spread = 5.0;
    s = pairs.generateSignal(st, 20000);
    EXPECT_EQ(s.type, SpreadSignalType::NONE);
    EXPECT_TRUE(std::isfinite(s.confidence));
    EXPECT_TRUE(std::isfinite(s.suggested_size));

    // SpreadCalculator min_samples=0 单样本除零守卫
    SpreadCalculator calc;
    SpreadCalculatorConfig cc;
    cc.min_samples = 0;
    calc.setConfig(cc);
    calc.onLeg1Tick(100.0, 1000);
    calc.onLeg2Tick(90.0, 1000);
    EXPECT_TRUE(std::isfinite(calc.calculateCorrelation()));
    EXPECT_TRUE(std::isfinite(calc.calculateBeta()));
    EXPECT_TRUE(std::isfinite(calc.getZScore()));
}

TEST(Guardrails, ThetaGridStrictStrtodRejectsInfNanAndTrailingJunk)
{
    TempDirGuard tmp;
    std::filesystem::create_directories(tmp.dir / "generated" / "outputs");
    CwdGuard cwd(tmp.dir); // 声明在策略之前 → 析构晚于策略，策略内相对路径全部落在临时目录内

    const std::string pair_id = "ut_theta_pid" + std::to_string(static_cast<long long>(getpid()));
    const std::filesystem::path csv_path =
        tmp.dir / "generated" / "outputs" / ("theta_grid_" + pair_id + "_lambda.csv");
    {
        std::ofstream f(csv_path);
        f << "date,q80,q90,n\n";
        f << "20261216,inf,1.0,10\n";       // inf：旧 atof 会放行 inf 污染 lambda
        f << "20261217,nan,1.0,10\n";        // NaN
        f << "20261218,0.25junk,1.0,10\n";   // 半截解析垃圾后缀：旧 atof 会取 0.25
        f << "20261219,garbage,1.0,10\n";    // 非数值
        f << "20261220,1.5,1.0,10\n";        // 唯一合法行：q80=1.5
    }

    SpreadPairConfig pcfg;
    pcfg.pair_id = pair_id;
    pcfg.leg1_code = "INE.ec2611";
    pcfg.leg2_code = "INE.ec2612";
    pcfg.grid.shadow = false;
    pcfg.grid.ema_period = 10000; // 极大 EMA 周期让基线几乎不动，theta 可精确预期
    pcfg.grid.no_new_after = 145000;
    pcfg.grid.force_flat_at = 145500;

    ThetaGridStrategy strat;
    strat.configure(pcfg);

    SpreadState st;
    st.pair_id = pair_id;
    st.leg1_code = "INE.ec2611";
    st.leg2_code = "INE.ec2612";
    st.is_active = true;
    st.leg1_price = 100.0;
    st.leg2_price = 100.0;
    st.leg1_bid = 99.5;
    st.leg1_ask = 100.5;
    st.leg2_bid = 99.5;
    st.leg2_ask = 100.5;
    st.cross_lag_ratio = 0.0; // 满足 ll_ok
    st.cross_co_move = 0;     // 非 stale(-1) 非信息型(1)
    st.cross_lead_dir = 1.0;
    st.wall_hms = 100000;     // 10:00 允许开仓
    st.wall_date = 20261223;

    // 播种 EMA=100 并跨越日切初始化（首拍 generateSignal 置 _ema_day 且清 _ema_valid，需再 update 一次）
    st.current_spread = 100.0;
    strat.update(st, 95950000u);
    (void)strat.generateSignal(st, 1000000000ULL);
    strat.update(st, 95951000u);
    (void)strat.generateSignal(st, 1000001000ULL);
    st.leg1_bid = 99.5;

    // |theta| ≈ 1.2 < λ=1.5：若 0.25junk/inf 混入缓存，λ 会被拉低到 <1.2 而误触发入场
    st.current_spread = 101.2;
    st.leg1_price = 101.2;
    strat.update(st, 95952000u);
    SpreadSignal s_small = strat.generateSignal(st, 1000002000ULL);
    EXPECT_EQ(s_small.type, SpreadSignalType::NONE)
        << "脏行(inf/0.25junk)不得进入 _daily_q_cache，λ 应等于唯一合法值 1.5";

    // |theta| ≈ 1.7 > 1.5：合法行正常生效触发入场
    st.current_spread = 101.7;
    st.leg1_price = 101.7;
    strat.update(st, 95953000u);
    SpreadSignal s_big = strat.generateSignal(st, 1000003000ULL);
    EXPECT_EQ(s_big.type, SpreadSignalType::OPEN_SHORT_SPREAD)
        << "λ 应保持 1.5，theta≈1.7 正常触带（且证明上面 NONE 不是因为 λ 无穷大）";
}

//==============================================================================
// 6. P-5 逐比特等价验证与非 IC 拍性能基准
//==============================================================================

TEST(PerfP5, BitExactRollingICAndScale3000Ticks)
{
    // A. RollingIC 独立参照：window=233（非 10 整数倍，频繁回绕），h=7，3000 拍
    {
        RollingIC opt(233, 7);
        RefRollingIC ref(233, 7);
        Rng rng;
        double prev_ret = 0.0;
        size_t bit_checks = 0;
        for (int tick = 1; tick <= 3000; ++tick) {
            double sig = rng.uniSigned();
            if (tick % 17 == 0)
                sig = 0.0; // 覆盖 <1e-6 零信号跳过分支
            else if (tick % 31 == 0)
                sig = 0.5e-6; // 恰好小于 1e-6 阈值附近

            opt.recordSignal(sig);
            ref.recordSignal(sig);

            // 构造与信号滞后相关但含噪的未来收益，覆盖 regime 切换与相位边界
            const double future_ret = 0.35 * sig + 0.65 * prev_ret + 0.6 * rng.uniSigned() +
                                      (tick > 1500 ? 0.2 : -0.1);
            prev_ret = future_ret;
            opt.recordReturn(future_ret);
            ref.recordReturn(future_ret);

            // 每 10 拍调用一次 update（同时覆盖 20、50 及其余相位边界）
            if (tick % 10 == 0 || tick == 3000) {
                opt.update();
                ref.update();
                ASSERT_TRUE(sameBits(opt.current_ic, ref.current_ic))
                    << "IC 非逐比特一致 @tick=" << tick << " opt=" << opt.current_ic << " ref=" << ref.current_ic;
                ASSERT_TRUE(sameBits(opt.current_ir, ref.current_ir))
                    << "IR 非逐比特一致 @tick=" << tick << " opt=" << opt.current_ir << " ref=" << ref.current_ir;
                bit_checks += 2;
            }
            ASSERT_EQ(opt.signal_history.size(), ref.signal_history.size());
            ASSERT_EQ(opt.return_history.size(), ref.return_history.size());
            ASSERT_EQ(opt.pending_signals.size(), ref.pending_signals.size());
            if (tick % 25 == 0) {
                // 回绕后逻辑顺序与 deque 逐一相等
                for (size_t i = 0; i < opt.signal_history.size(); ++i) {
                    ASSERT_TRUE(sameBits(opt.signal_history[i], ref.signal_history[i])) << "ring 逻辑序错位 @" << i;
                    ASSERT_TRUE(sameBits(opt.return_history[i], ref.return_history[i]));
                }
            }
        }
        ASSERT_GT(bit_checks, 500u);
    }

    // B. RollingScaleTracker 独立参照：默认 500/20 与非 2 幂 37/7 两组参数 3000 拍，逐拍 == / memcmp
    for (auto params : {std::array<uint32_t, 2>{500, 20}, std::array<uint32_t, 2>{37, 7}}) {
        RollingScaleTracker opt(params[0], params[1], 0.95, 0.01);
        RefScaleTracker ref(params[0], params[1], 0.95, 0.01);
        Rng rng;
        size_t exact_eq = 0;
        for (int tick = 1; tick <= 3000; ++tick) {
            const double raw = (tick % 13 == 0) ? 0.0 : rng.uniSigned() * (tick < 1000 ? 0.02 : 0.8);
            opt.record(raw);
            ref.record(raw);
            const double so = opt.getScale();
            const double sr = ref.getScale();
            ASSERT_TRUE(sameBits(so, sr)) << "scale 非逐比特一致 @tick=" << tick << " w=" << params[0];
            ASSERT_EQ(so, sr);
            ++exact_eq;
        }
        ASSERT_EQ(exact_eq, 3000u);
    }
}

TEST(PerfP5, BitExactAdaptiveWeights3000TicksWithMapBaseline)
{
    AdaptiveWeightFramework::Config cfg;
    cfg.ic_window = 260;
    cfg.ic_horizon = 5;
    cfg.ic_update_interval = 50; // 50 拍相位
    // 同步对比 RollingScaleTracker 20 拍相位（在下方合并循环覆盖）
    AdaptiveWeightFramework opt(cfg);
    RefWeightFramework ref(cfg); // 原 std::unordered_map 迭代顺序基线

    RollingScaleTracker scale_opt(500, 20); // 20 拍相位
    RefScaleTracker scale_ref(500, 20);

    Rng rng;
    bool enabled[5] = {true, true, true, true, true};
    size_t memcmp_exact_weights = 0;
    double max_weight_abs_diff = 0.0;

    for (int tick = 1; tick <= 3000; ++tick) {
        double slot_vals[5];
        for (int i = 0; i < 5; ++i) {
            slot_vals[i] = 0.6 * rng.uniSigned(); // 独立伪随机
            if (tick % (37 + i) == 0)
                slot_vals[i] = 0.0; // 覆盖 consistency 零方向/弱信号分支
        }
        slot_vals[1] = 0.5 * slot_vals[0] + 0.5 * rng.uniSigned();
        // 周期切换 enabled 掩码（模拟信号偶发无效）并覆盖 is_cross_term 两种状态
        bool en[5];
        for (int i = 0; i < 5; ++i)
            en[i] = enabled[i] && ((tick / 173 + i) % 11 != 0);

        const double mid = 3700.0 + 50.0 * std::sin(tick * 0.037) + rng.uniSigned() * 2.0;
        const double vol_pct = 30.0 + 60.0 * std::fabs(std::sin(tick * 0.013));
        const double depth = 20.0 + 60.0 * std::fabs(std::cos(tick * 0.021));
        const bool cross = (tick / 500) % 2 == 0;

        std::array<double, static_cast<size_t>(WeightedSignalType::COUNT)> wo{}, wr{};
        opt.processTick(slot_vals, en, mid, vol_pct, depth, cross, wo);
        ref.processTick(slot_vals, en, mid, vol_pct, depth, cross, wr);

        for (size_t i = 0; i < wo.size(); ++i) {
            const double d = std::abs(wo[i] - wr[i]);
            max_weight_abs_diff = std::max(max_weight_abs_diff, d);
            ASSERT_TRUE(sameBits(wo[i], wr[i])) << "权重与 unordered_map 原参照非逐比特一致 @" << tick << " idx=" << i;
            ASSERT_EQ(wo[i], wr[i]);
            if (sameBits(wo[i], wr[i]))
                ++memcmp_exact_weights;
        }
        for (int i = 0; i < 5; ++i) {
            const auto wt = static_cast<WeightedSignalType>(i);
            ASSERT_TRUE(sameBits(opt.getIC(wt), ref.getIC(wt)));
            ASSERT_TRUE(sameBits(opt.getIR(wt), ref.getIR(wt)));
        }

        // 20 拍相位 scale 同步逐拍比较
        // 20 拍相位 scale 同步逐拍比较
        const double combined = slot_vals[0] + slot_vals[1];
        scale_opt.record(combined);
        scale_ref.record(combined);
        ASSERT_TRUE(sameBits(scale_opt.getScale(), scale_ref.getScale())) << "20 拍相位 scale 差异 @" << tick;
    }
    ASSERT_EQ(memcmp_exact_weights, 3000u * 5u);
    EXPECT_DOUBLE_EQ(max_weight_abs_diff, 0.0) << "目标权重 abs diff == 0";
}

TEST(PerfP5, NonIcTickOverheadBenchmark)
{
    // 非 IC/非重算拍：record + 非间隔拍 getScale（立即返回缓存值）与 IC recordReturn 历史入环
    // 两者都做满窗稳态预热后计时；取 7 轮最小值抗调度抖动。
    constexpr int kWarmup = 600;
    constexpr int kTicksPerRound = 400000;
    constexpr int kRounds = 7;
    constexpr uint32_t kWindow = 500;
    constexpr uint32_t kInterval = 50;

    double sink = 0.0;
    int64_t opt_best_ns = 0;
    int64_t ref_best_ns = 0;

    // 纯非 IC 拍（严格排除重算相位）：仅统计 _tick_count % interval != 0 的拍
    auto measureNonIcTicks = [&](auto& tracker, int64_t& best_ns) {
        best_ns = std::numeric_limits<int64_t>::max();
        for (int r = 0; r < kRounds; ++r) {
            std::decay_t<decltype(tracker)> local(kWindow, kInterval, 0.95, 0.01);
            for (int i = 0; i < kWarmup; ++i)
                local.record(0.3 + 0.01 * (i % 7));
            // 预热后 _tick_count = kWarmup = 600 (600 % 50 == 0，下一拍 601 为非重算拍)
            const auto t0 = std::chrono::steady_clock::now();
            int non_ic_done = 0;
            int i = 0;
            while (non_ic_done < kTicksPerRound) {
                ++i;
                local.record(0.3 + 0.001 * (i % 97));
                // 仅非重算拍才调用 getScale（与实盘「非 IC 拍不做 IC 计算」语义一致）
                if (i % static_cast<int>(kInterval) != 0) {
                    sink += local.getScale();
                    ++non_ic_done;
                }
            }
            const auto t1 = std::chrono::steady_clock::now();
            const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
            if (ns < best_ns)
                best_ns = ns;
        }
    };

    RefScaleTracker ref_proto(kWindow, kInterval);
    RollingScaleTracker opt_proto(kWindow, kInterval);
    measureNonIcTicks(ref_proto, ref_best_ns);
    measureNonIcTicks(opt_proto, opt_best_ns);

    std::cout << "\n[P-5 BENCH] non-IC ticks=" << kTicksPerRound
              << " deque_ref_best_ns=" << ref_best_ns << " fixed_ring_best_ns=" << opt_best_ns
              << " speedup=" << (static_cast<double>(ref_best_ns) / static_cast<double>(std::max<int64_t>(opt_best_ns, 1)))
              << "x (sink=" << sink << ")\n" << std::flush;

    ASSERT_GT(opt_best_ns, 0);
    ASSERT_GT(ref_best_ns, 0);
    EXPECT_LT(opt_best_ns, ref_best_ns) << "非 IC 拍 FixedRing 耗时必须低于 deque 参照";
}
