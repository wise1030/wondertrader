/*!
 * \file PredictiveToxicity.cpp
 * \brief Predictive Toxicity Detection Implementation
 */

#include "toxicity/PredictiveToxicity.h"
#include "infra/FutuTime.h"
#include "../../Includes/WTSDataDef.hpp"
#include <algorithm>
#include <cmath>

namespace futu
{

namespace
{
void storeMaxAtomic(std::atomic<double>& slot, double v)
{
    if (!std::isfinite(v))
        return;
    double cur = slot.load(std::memory_order_relaxed);
    while (v > cur && !slot.compare_exchange_weak(cur, v, std::memory_order_relaxed)) {
    }
}
} // namespace

PredictiveToxicity::PredictiveToxicity() : _has_alpha_data(false), _cache_dirty(true) {}

//------------------------------------------------------------------------------
// Configuration
//------------------------------------------------------------------------------

void PredictiveToxicity::setBucketSize(double bucket_size)
{
    _bucket_size = bucket_size > 0 ? bucket_size : _cfg.vpin_bucket_size;
}

//------------------------------------------------------------------------------
// Data Input
//------------------------------------------------------------------------------

void PredictiveToxicity::updateAlpha(const AlphaResult& alpha, const TradeImbalanceResult& tradeImb)
{
    _latest_alpha = alpha;
    _latest_trade_imb = tradeImb;
    _has_alpha_data = true;
    _cache_dirty = true;
}

//------------------------------------------------------------------------------
// VPIN Analysis
//------------------------------------------------------------------------------

void PredictiveToxicity::onTrade(double price, double qty, bool isBuy, uint64_t timestamp)
{
    if (_bucket_size <= 0)
        return;

    if (isBuy) {
        _current_bucket.buy_volume += qty;
    } else {
        _current_bucket.sell_volume += qty;
    }
    _current_bucket.total_volume += qty;
    _current_bucket.end_time = timestamp;

    if (_current_bucket.start_time == 0) {
        _current_bucket.start_time = timestamp;
    }

    // Check if bucket is full
    if (_current_bucket.total_volume >= _bucket_size) {
        // 12-06 U3-5: 经典 VPIN 桶余量结转 —— 原实现关桶后整体重置
        // (_current_bucket = VolumeBucket()), 溢单超出桶量的部分被丢弃,
        // 与上方注释"余量保留带入下桶"直接矛盾: 桶边界漂移、大单聚集信号弱化。
        // 现按经典口径把溢单在桶边界拆分: 闭桶恰好 bucket_size, 余量按买卖
        // 方向比例结转到新桶。
        double excess = _current_bucket.total_volume - _bucket_size;
        double buy_ratio = (_current_bucket.total_volume > 0)
                               ? (_current_bucket.buy_volume / _current_bucket.total_volume)
                               : 0.0;
        double carry_buy = excess * buy_ratio;
        double carry_sell = excess - carry_buy;
        double closed_buy = _current_bucket.buy_volume - carry_buy;
        double closed_sell = _current_bucket.sell_volume - carry_sell;

        // V8-T3: 桶内 imbalance 按实际桶量归一到 [0,1] (经典 VPIN 口径)。
        // 原实现 push |buy-sell| 原始量、分母用 bucket_size -- 单边流时
        // imbalance 可超桶量 (如 1200/1000), VPIN 无界 (>1.0) 且系统性高估。
        double imbalance = std::abs(closed_buy - closed_sell);
        double normalized_imbalance = (imbalance > 0) ? (imbalance / _bucket_size) : 0.0;
        _order_imbalances.push_back(normalized_imbalance);

        // Maintain fixed window
        if (_order_imbalances.size() > _cfg.vpin_window) {
            _order_imbalances.pop_front();
        }

        // Calculate VPIN: window 内归一 imbalance 均值, 严格有界 [0,1]
        double sum_imbalance = 0;
        for (double imb : _order_imbalances) {
            sum_imbalance += imb;
        }

        if (!_order_imbalances.empty()) {
            _vpin = sum_imbalance / _order_imbalances.size();
        }

        // Save closed bucket (恰好 bucket_size 口径) and reset with carry-over
        VolumeBucket closed;
        closed.buy_volume = closed_buy;
        closed.sell_volume = closed_sell;
        closed.total_volume = _bucket_size;
        closed.start_time = _current_bucket.start_time;
        closed.end_time = timestamp;
        _buckets.push_back(closed);
        if (_buckets.size() > _cfg.vpin_window) {
            _buckets.pop_front();
        }

        _current_bucket = VolumeBucket();
        _current_bucket.start_time = timestamp;
        _current_bucket.end_time = timestamp;
        _current_bucket.buy_volume = carry_buy;
        _current_bucket.sell_volume = carry_sell;
        _current_bucket.total_volume = excess;

        _cache_dirty = true;
    }
}

void PredictiveToxicity::onTickVolume(const char* stdCode, const wtp::WTSTickData* tick)
{
    if (!tick)
        return;

    // 即使当前量无效也先维护 totalvolume 基线（防跨日/基线过期后一次性把累计量当单帧增量）
    const std::string code_key =
        (stdCode && *stdCode) ? std::string(stdCode) : std::string(tick->code() ? tick->code() : "");
    const double tv_raw = tick->totalvolume();
    const uint64_t tv = (tv_raw > 0.0 && std::isfinite(tv_raw)) ? static_cast<uint64_t>(tv_raw) : 0;
    const uint32_t adate = tick->actiondate();
    auto& base = _volume_baselines[code_key];
    const bool date_changed = (base.actiondate != 0 && adate != 0 && adate != base.actiondate);

    double qty = tick->volume();
    if (qty > 0.0 && std::isfinite(qty)) {
        // volume() 优先，同时把 totalvolume() 基线推进到本帧
        if (date_changed || tv > 0) {
            base.total_vol = tv;
            base.actiondate = adate;
            base.valid = (tv > 0);
        }
    } else {
        // CORE-06: Esunny 等通道 tick volume() 恒 0，用 totalvolume() 差分恢复每拍成交量
        if (date_changed)
            base.valid = false;
        if (tv == 0) {
            if (adate != 0)
                base.actiondate = adate;
            _last_ticks[code_key] = {tick->bidprice(0), tick->askprice(0)}; // 维护盘口基准供首笔成交判向
            return;
        }
        double delta_qty = 0.0;
        if (base.valid && !date_changed && tv >= base.total_vol) {
            delta_qty = static_cast<double>(tv - base.total_vol);
        }
        // 无论增量是否有效都推进基线：总量回落/清零绝不 uint 下溢，从当前 tv 重新起步
        base.total_vol = tv;
        base.actiondate = adate;
        base.valid = true;
        qty = delta_qty;
        if (!(qty > 0.0)) {
            _last_ticks[code_key] = {tick->bidprice(0), tick->askprice(0)};
            return;
        }
    }

    if (_bucket_size <= 0) {
        setBucketSize(_cfg.vpin_bucket_size);
        if (_bucket_size <= 0)
            return;
    }

    double price = tick->price();
    uint64_t timestamp = futu::linearMsOfDay(tick->actiontime());

    // Infer trade direction
    bool isBuy = true;
    auto it = _last_ticks.find(code_key);
    if (it != _last_ticks.end()) {
        const LastTickInfo& last = it->second;
        double last_mid = (last.bid_px + last.ask_px) / 2.0;
        double current_mid = (tick->bidprice(0) + tick->askprice(0)) / 2.0;

        if (price >= tick->askprice(0)) {
            isBuy = true;
        } else if (price <= tick->bidprice(0)) {
            isBuy = false;
        } else if (current_mid > last_mid) {
            isBuy = true;
        } else if (current_mid < last_mid) {
            isBuy = false;
        } else {
            onTrade(price, qty / 2.0, true, timestamp);
            onTrade(price, qty / 2.0, false, timestamp);
            _last_ticks[code_key] = {tick->bidprice(0), tick->askprice(0)};
            return;
        }
    }

    onTrade(price, qty, isBuy, timestamp);
    _last_ticks[code_key] = {tick->bidprice(0), tick->askprice(0)};
}

//------------------------------------------------------------------------------
// Cache Update
//------------------------------------------------------------------------------

void PredictiveToxicity::updateCache() const
{
    if (!_cache_dirty)
        return;

    _cached_result = PredictiveToxicityResult();

    // Warmup gate
    // 冷启动 _buckets 累积不足时 VPIN 噪声极大(单 bucket 就能算出非零值),
    // 导致 is_toxic 抖动锁死策略。要求至少 min_warmup_buckets 个完整桶后才启用 VPIN。
    // 期间 vpin=0, 但 alpha 通道(OFI/Trade/extreme)仍然生效 — 旧代码在此提前 return,
    // 与下方注释矛盾, 预热期形成保护真空.
    const uint32_t min_warmup = (_cfg.min_warmup_buckets > 0) ? _cfg.min_warmup_buckets : 5;
    const bool vpin_ready = (_buckets.size() >= min_warmup);
    _cached_result.vpin_ready = vpin_ready;
    _cached_result.vpin = vpin_ready ? _vpin : 0.0;

    if (_has_alpha_data) {
        // OFI toxicity
        _cached_result.ofi_toxicity = std::abs(_latest_alpha.ofi_component);

        // Trade imbalance toxicity
        _cached_result.trade_toxicity =
            std::abs(_latest_trade_imb.imbalance_ratio) * (0.5 + 0.5 * _latest_trade_imb.large_trade_ratio);

        // Combined alpha toxicity
        // V8-T6: ofi/trade 权重由 ToxicFlowDetector::setParams 归一化 (和=1),
        // alpha_toxicity 严格有界 [0,1] (此前 0.3+0.3 上限 0.6, 尺度失真)
        _cached_result.alpha_toxicity =
            _cfg.ofi_weight * _cached_result.ofi_toxicity + _cfg.trade_weight * _cached_result.trade_toxicity;

        // Check for extreme signals (V8-R2: 阈值可配置, 默认 0.9 --
        // 旧硬编码 0.6 低于 OFI 归一器设计的常态映射区 (tanh 0.5-0.8),
        // 使 extreme 兜底成为常态触发路径)
        if (_cached_result.ofi_toxicity > _cfg.extreme_threshold
            || _cached_result.trade_toxicity > _cfg.extreme_threshold) {
            _cached_result.extreme_signal = std::max(_cached_result.ofi_toxicity, _cached_result.trade_toxicity);
        }
    }

    // Combined score: weighted combination of VPIN and alpha (not max)
    // V8-T6: vpin/alpha 通道权重可配置 (vpin_weight), 归一化 (和=1)
    double vpin_w = _cfg.vpin_weight;
    if (!(vpin_w >= 0.0 && vpin_w <= 1.0))
        vpin_w = 0.5;
    if (vpin_ready) {
        // VPIN ready 时保持原权重公式逐字不变
        _cached_result.combined_score = vpin_w * _cached_result.vpin + (1.0 - vpin_w) * _cached_result.alpha_toxicity;
    } else {
        // !vpin_ready 时不再乘 0 稀释 alpha 通道：w_alpha/(w_alpha) * alpha = alpha（w_alpha<=0 防除 0）
        const double alpha_w = 1.0 - vpin_w;
        _cached_result.combined_score = (alpha_w > 0.0 && std::isfinite(alpha_w))
                                            ? (alpha_w / alpha_w) * _cached_result.alpha_toxicity
                                            : _cached_result.alpha_toxicity;
    }
    if (!std::isfinite(_cached_result.combined_score))
        _cached_result.combined_score = 0.0;

    // 注意: extreme_signal 不在此叠加 — 由 ToxicFlowDetector 门面在 realized 加权后
    // 统一叠加, 避免双重放大(本类内部叠加一次 + 门面再叠加一次).

    // Shadow 观测统计：始终记录真实计算分布与超阈次数，供诊断验证 shadow 在算而非停用
    storeMaxAtomic(_observed_max_vpin, _vpin);
    storeMaxAtomic(_observed_max_score, _cached_result.combined_score);
    const bool raw_above = _cached_result.combined_score > _cfg.alpha_threshold ||
                           (vpin_ready && _cached_result.vpin > _cfg.vpin_threshold);
    if (raw_above)
        _observed_above_threshold_count.fetch_add(1, std::memory_order_relaxed);

    // Is toxic? vpin_shadow_only=true (默认) 下不输出任何毒性硬停报；阈值标定完成后显式置 false 才启用。
    _cached_result.is_toxic = _cfg.vpin_shadow_only ? false : raw_above;

    // V10-R10: toxic_side 已随单边抑制链路一并删除 — 毒性响应统一为
    // "检测即双边暂停"（StrategyCoordinator TOXICITY 相位），方向语义不再存在

    _cache_dirty = false;
}

//------------------------------------------------------------------------------
// Analysis
//------------------------------------------------------------------------------

PredictiveToxicityResult PredictiveToxicity::analyze() const
{
    updateCache();
    return _cached_result;
}

double PredictiveToxicity::getToxicityScore() const
{
    updateCache();
    return _cached_result.combined_score;
}

double PredictiveToxicity::getObservedToxicScore() const
{
    updateCache();
    return _cached_result.combined_score;
}

//------------------------------------------------------------------------------
// Reset
//------------------------------------------------------------------------------

void PredictiveToxicity::reset()
{
    _has_alpha_data = false;
    _cache_dirty = true;
    _cached_result = PredictiveToxicityResult();

    _buckets.clear();
    _order_imbalances.clear();
    _current_bucket = VolumeBucket();
    _vpin = 0.0;
    _last_ticks.clear();
    _volume_baselines.clear();
    _observed_above_threshold_count.store(0, std::memory_order_relaxed);
    _observed_max_vpin.store(0.0, std::memory_order_relaxed);
    _observed_max_score.store(0.0, std::memory_order_relaxed);
}

} // namespace futu
