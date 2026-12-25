/*!
 * \file SelfTradeCalibrator.cpp
 * \brief Implementation of Self-Trade Calibration (Optimized with RingBuffer)
 */
#include "SelfTradeCalibrator.h"
#include <cmath>
#include <algorithm>

namespace futu
{

//------------------------------------------------------------------------------
// Constructor
//------------------------------------------------------------------------------

SelfTradeCalibrator::SelfTradeCalibrator() {}

//------------------------------------------------------------------------------
// Configuration
//------------------------------------------------------------------------------

void SelfTradeCalibrator::setConfig(const SelfTradeCalibratorConfig& config)
{
    RecursiveSpinGuard _g(_lock);
    _config = config;
    if (_config.min_samples == 0)
        _config.min_samples = 5; // B4-04: 配置直灌 minSamples=0 同样回落默认 5
    if (!(_config.tick_size > 0.0) || !std::isfinite(_config.tick_size))
        _config.tick_size = 1.0;
    if (!(_config.retreat_ticks >= 0.0) || !std::isfinite(_config.retreat_ticks))
        _config.retreat_ticks = 2.0;
    for (auto it = _contract_states.begin(); it != _contract_states.end(); ++it)
        it->second.cache_dirty = true;
}

void SelfTradeCalibrator::setTickSize(double tickSize)
{
    if (!(tickSize > 0.0) || !std::isfinite(tickSize))
        return;
    RecursiveSpinGuard _g(_lock);
    _config.tick_size = tickSize;
    for (auto it = _contract_states.begin(); it != _contract_states.end(); ++it)
        it->second.cache_dirty = true;
}

void SelfTradeCalibrator::setContractTickSize(const std::string& code, double tickSize)
{
    if (code.empty() || !(tickSize > 0.0) || !std::isfinite(tickSize))
        return;
    RecursiveSpinGuard _g(_lock);
    _code_tick_sizes[code] = tickSize;
    auto it = _contract_states.find(code);
    if (it != _contract_states.end())
        it->second.cache_dirty = true;
}

double SelfTradeCalibrator::getContractTickSize(const std::string& code) const
{
    RecursiveSpinGuard _g(_lock);
    return tickSizeForCode(code);
}

double SelfTradeCalibrator::tickSizeForCode(const std::string& code) const
{
    auto it = _code_tick_sizes.find(code);
    if (it != _code_tick_sizes.end() && it->second > 0.0 && std::isfinite(it->second))
        return it->second;
    return (_config.tick_size > 0.0 && std::isfinite(_config.tick_size)) ? _config.tick_size : 1.0;
}

//------------------------------------------------------------------------------
// Reset
//------------------------------------------------------------------------------

void SelfTradeCalibrator::reset()
{
    RecursiveSpinGuard _g(_lock); // V8-R6 收官
    _contract_states.clear();
    _retreat_states.clear();
}



void SelfTradeCalibrator::decayCalibration(const std::string& code, uint64_t current_time, uint64_t decay_window_ms)
{
    RecursiveSpinGuard _g(_lock); // V8-R6 收官
    auto it = _contract_states.find(code);
    if (it == _contract_states.end())
        return;

    auto& state = it->second;

    // If no fills, nothing to decay
    if (state.fill_history.empty())
        return;

    // 时间戳格式: date * 1000000 + time * 100 + secs
    // 其中 secs 格式为 SSMMM (秒*1000 + 毫秒)
    // 对于同一天内的比较，可以直接比较时间戳差值
    // decay_window_ms 是毫秒，需要转换

    // 计算截止时间
    // 注意：这个简单的减法只在同一天内有效
    // 对于跨天的情况，fill 会被自然淘汰（因为 RingBuffer 容量有限）
    uint64_t cutoff_time = 0;
    if (current_time > decay_window_ms) {
        cutoff_time = current_time - decay_window_ms;
    }

    // 创建新的缓冲区，只保留最近的 fills
    RingBuffer<SelfFillRecord, 128> recent_fills;
    uint32_t removed_count = 0;

    for (const auto& fill : state.fill_history) {
        if (fill.fill_time >= cutoff_time) {
            recent_fills.push(fill);
        } else {
            removed_count++;
        }
    }

    // 如果有 fills 被移除，更新状态
    if (removed_count > 0) {
        state.fill_history = recent_fills;
        state.cache_dirty = true;

        // 如果所有 fills 都被移除，重置缓存
        if (state.fill_history.empty()) {
            state.cached_result = CalibrationResult();
            state.cache_dirty = false;
        }
    }
}

//------------------------------------------------------------------------------
// Data Input
//------------------------------------------------------------------------------

void SelfTradeCalibrator::recordFill(
    const std::string& code, double price, double qty, bool is_buy, double mid_price, double spread, uint64_t timestamp)
{
    RecursiveSpinGuard _g(_lock); // V8-R6 收官 (TdSpi 写入点)
    SelfFillRecord record;
    record.code = code;
    record.fill_time = timestamp;
    record.fill_price = price;
    record.fill_qty = qty;
    record.is_buy = is_buy;
    record.mid_at_fill = mid_price;
    record.spread_at_fill = spread;
    record.analysis_time = timestamp;

    // Get or create contract state
    auto& state = _contract_states[code];

    // Add to history (RingBuffer auto-manages size)
    state.fill_history.push(record);

    // Update last fill price for retreat mechanism (atomic, 跨线程)
    auto& rs = _retreat_states[code];
    if (is_buy) {
        rs.buy_price.store(price, std::memory_order_relaxed);
        rs.buy_time.store(timestamp, std::memory_order_relaxed);
    } else {
        rs.sell_price.store(price, std::memory_order_relaxed);
        rs.sell_time.store(timestamp, std::memory_order_relaxed);
    }

    // Mark cache as dirty
    state.cache_dirty = true;
}

void SelfTradeCalibrator::onTick(const std::string& code, double mid_price, uint64_t timestamp)
{
    RecursiveSpinGuard _g(_lock); // V8-R6 收官 (MdSpi 写入点)
    // Get or create contract state
    auto& state = _contract_states[code];

    // Update current market state
    state.mid_price = mid_price;
    state.timestamp = timestamp;

    // Analyze existing fills for toxicity
    analyzeFills(code);

    // Prune old fills (time-based)
    pruneHistory(code, timestamp);
}

//------------------------------------------------------------------------------
// Analysis
//------------------------------------------------------------------------------

void SelfTradeCalibrator::analyzeFills(const std::string& code) const
{
    auto it = _contract_states.find(code);
    if (it == _contract_states.end()) {
        return;
    }

    auto& state = it->second;

    // Skip if cache is clean
    if (!state.cache_dirty && state.cached_result.sample_size > 0) {
        return;
    }

    // Check if we have fills
    if (state.fill_history.empty()) {
        state.cached_result = CalibrationResult();
        state.cache_dirty = false;
        return;
    }

    double current_mid = state.mid_price;
    uint64_t current_time = state.timestamp;

    // Calculate statistics by iterating through RingBuffer
    CalibrationResult result;
    double total_adverse_move = 0;
    const double code_tick_size = tickSizeForCode(code); // B4-04: per-code tick_size (受外层 _lock 保护)
    uint32_t adverse_count = 0;
    uint32_t buy_count = 0;
    uint32_t sell_count = 0;
    uint32_t buy_adverse = 0;
    uint32_t sell_adverse = 0;
    uint32_t total_count = 0;

    // Iterate through RingBuffer using range-based for loop
    for (const auto& fill : state.fill_history) {
        // 12-06 U3-5: 无符号下溢守卫 —— Td(recordFill) 与 Md(onTick→analyzeFills)
        // 时钟同源 replay 但事件到达次序不保证: fill_time 可能新于 current_time,
        // 原裸减法下溢 → elapsed≈1.8e19 → 未成熟 fill 立即入分析 (样本污染/窗口错位)
        if (fill.fill_time > current_time)
            continue;
        // Check if enough time has passed for analysis
        uint64_t elapsed = current_time - fill.fill_time;
        if (elapsed < _config.toxicity_window_ms / 2) {
            continue; // Not enough time for meaningful analysis
        }
        // 12-06 U3.6: 评估上限 —— 出窗 fill 不再参与。原实现只设成熟下界
        // (win/2) 无上限, 保留期 10× 窗 → 一笔 5 分钟前的成交其 was_adverse 随
        // 行情回摆来回翻转, toxicity_level 实际测"自成交后累计漂移"而非
        // "窗口内逆向选择"。评估窗收敛为 [win/2, win]。
        if (elapsed > _config.toxicity_window_ms)
            continue;

        total_count++;

        // Check for adverse selection
        bool is_adverse = checkAdverse(fill, current_mid);

        if (is_adverse) {
            adverse_count++;
            double move = current_mid - fill.mid_at_fill;
            double move_ticks = move / code_tick_size;
            total_adverse_move += std::abs(move_ticks);

            if (fill.is_buy) {
                buy_adverse++;
            } else {
                sell_adverse++;
            }
        }

        if (fill.is_buy) {
            buy_count++;
        } else {
            sell_count++;
        }
    }

    result.sample_size = static_cast<double>(total_count);

    // Calculate adverse ratios
    if (buy_count > 0) {
        result.buy_adverse_ratio = static_cast<double>(buy_adverse) / buy_count;
    }
    if (sell_count > 0) {
        result.sell_adverse_ratio = static_cast<double>(sell_adverse) / sell_count;
    }

    // Calculate overall toxicity
    if (total_count > 0) {
        result.toxicity_level = static_cast<double>(adverse_count) / total_count;
    }

    // B4-04: 所有 std::min/std::max 前先 isfinite 清洗 NaN，NaN 输入保守归 0
    if (!std::isfinite(result.buy_adverse_ratio))
        result.buy_adverse_ratio = 0.0;
    if (!std::isfinite(result.sell_adverse_ratio))
        result.sell_adverse_ratio = 0.0;
    if (!std::isfinite(result.toxicity_level))
        result.toxicity_level = 0.0;

    // Calculate direction bias
    // Positive = we're getting adverse on buys (market moving against us after buying)
    // Negative = we're getting adverse on sells (market moving against us after selling)
    result.direction_bias = result.buy_adverse_ratio - result.sell_adverse_ratio;

    // Determine high toxicity
    result.high_toxicity = result.toxicity_level > _config.adverse_threshold;

    // Determine recommended side
    if (result.buy_adverse_ratio > _config.adverse_threshold &&
        result.sell_adverse_ratio <= _config.adverse_threshold) {
        // Buys are toxic, recommend sell side
        result.recommended_side = -1;
    } else if (result.sell_adverse_ratio > _config.adverse_threshold &&
               result.buy_adverse_ratio <= _config.adverse_threshold) {
        // Sells are toxic, recommend buy side
        result.recommended_side = 1;
    } else {
        result.recommended_side = 0;
    }

    // Calculate confidence (min_samples 恒 >=1，绝不出现 0/(0*2) NaN → std::min(1.0, NaN)=1.0)
    const double min_samples = static_cast<double>(_config.min_samples > 0 ? _config.min_samples : 5);
    if (!std::isfinite(result.sample_size) || result.sample_size < 0.0) {
        result.confidence = 0.0;
    } else if (result.sample_size >= min_samples) {
        result.confidence = result.sample_size / (min_samples * 2.0);
    } else {
        result.confidence = result.sample_size / min_samples;
    }
    if (!std::isfinite(result.confidence))
        result.confidence = 0.0;
    result.confidence = std::max(0.0, std::min(1.0, result.confidence));
    if (!std::isfinite(result.direction_bias))
        result.direction_bias = 0.0;

    // Cache result
    state.cached_result = result;
    state.cache_dirty = false;
}

bool SelfTradeCalibrator::checkAdverse(const SelfFillRecord& fill, double current_mid) const
{
    double move = current_mid - fill.mid_at_fill;
    const double ts = tickSizeForCode(fill.code.empty() ? std::string() : fill.code);
    double move_ticks = move / ts;
    if (!std::isfinite(move_ticks))
        return false;

    // For buys: adverse if price went down after we bought
    // For sells: adverse if price went up after we sold
    if (fill.is_buy) {
        return move_ticks < -_config.move_threshold_ticks;
    } else {
        return move_ticks > _config.move_threshold_ticks;
    }
}

void SelfTradeCalibrator::pruneHistory(const std::string& code, uint64_t current_time)
{
    auto it = _contract_states.find(code);
    if (it == _contract_states.end()) {
        return;
    }

    auto& state = it->second;

    if (_config.toxicity_window_ms <= 0)
        return;

    // Calculate cutoff time: keep fills within 2x the toxicity window
    // 12-06 U3.6: 保留期 10× → 2× —— 评估窗收敛为 [win/2, win] 后, 超窗 fill
    // 不再参与统计, 保留 10× 纯属遍历浪费 (且是 was_adverse 翻转漂移的载体)
    uint64_t cutoff = 0;
    uint64_t window = static_cast<uint64_t>(_config.toxicity_window_ms) * 2;
    if (current_time > window) {
        cutoff = current_time - window;
    }

    // Remove expired fills from the front of the RingBuffer
    // Since fills are pushed in time order, expired ones are at the front
    while (!state.fill_history.empty()) {
        if (state.fill_history.front().fill_time < cutoff) {
            state.fill_history.pop();
            state.cache_dirty = true;
        } else {
            break; // Remaining fills are still within window
        }
    }

    // If all fills were pruned, reset the cached result
    if (state.fill_history.empty()) {
        state.cached_result = CalibrationResult();
        state.cache_dirty = false;
    }
}

//------------------------------------------------------------------------------
// Results
//------------------------------------------------------------------------------

CalibrationResult SelfTradeCalibrator::getCalibration(const std::string& code) const
{
    RecursiveSpinGuard _g(_lock); // V8-R6 收官 (TdSpi 读取点, 递归锁支持 analyzeFills 重入)
    auto it = _contract_states.find(code);
    if (it == _contract_states.end()) {
        return CalibrationResult();
    }

    auto& state = it->second;

    // Re-analyze if cache is dirty or missing
    if (state.cache_dirty || state.cached_result.sample_size == 0) {
        analyzeFills(code);
    }

    return state.cached_result;
}


double SelfTradeCalibrator::getToxicityScore(const std::string& code) const
{
    return getCalibration(code).toxicity_level;
}


//------------------------------------------------------------------------------
// Statistics
//------------------------------------------------------------------------------


uint32_t SelfTradeCalibrator::getSampleCount(const std::string& code) const
{
    RecursiveSpinGuard _g(_lock); // V8-R6 收官
    auto it = _contract_states.find(code);
    if (it != _contract_states.end()) {
        return static_cast<uint32_t>(it->second.fill_history.size());
    }
    return 0;
}

//------------------------------------------------------------------------------
// Fill Retreat
//------------------------------------------------------------------------------

FillRetreat SelfTradeCalibrator::getFillRetreat(const std::string& code, uint64_t current_time)
{
    RecursiveSpinGuard _g(_lock); // V8-R6 收官 (Md+Td 双调用点: PolicyChain / requoteAfterFill)
    FillRetreat retreat;

    auto it = _retreat_states.find(code);
    if (it == _retreat_states.end()) {
        return retreat;
    }

    auto& rs = it->second;
    const double ts = tickSizeForCode(code); // B4-04: per-code tick_size (EC 0.5 不再用全局 1.0 放大成 6 tick)
    double retreat_ticks = std::isfinite(_config.retreat_ticks) ? _config.retreat_ticks : 2.0;
    retreat_ticks = std::max(0.0, std::min(retreat_ticks, 1e6));
    // 向上对齐到整数 tick 数，使价格偏移量恰为 tick_size 整数倍
    const double aligned_ticks = std::ceil(retreat_ticks - 1e-9);
    double retreat_price_offset = aligned_ticks * ts;
    if (!std::isfinite(retreat_price_offset))
        return retreat;
    uint64_t now_ms = current_time; // 已是 epoch ms (统一于 recordFill 入口)

    double last_buy_price = rs.buy_price.load(std::memory_order_relaxed);
    uint64_t last_buy_time = rs.buy_time.load(std::memory_order_relaxed);
    if (last_buy_price > 0 && _config.retreat_cooldown_ms > 0) {
        uint64_t fill_ms = last_buy_time;
        if (now_ms >= fill_ms) {
            uint64_t elapsed_ms = now_ms - fill_ms;
            if (elapsed_ms < _config.retreat_cooldown_ms) {
                retreat.bid_retreat_price = last_buy_price - retreat_price_offset;
                retreat.bid_retreat_active = true;
            } else {
                // 冷却期到期: 显式清除最近成交记录（下一次成交重新起算）
                rs.buy_price.store(0.0, std::memory_order_relaxed);
                rs.buy_time.store(0, std::memory_order_relaxed);
            }
        }
    }

    double last_sell_price = rs.sell_price.load(std::memory_order_relaxed);
    uint64_t last_sell_time = rs.sell_time.load(std::memory_order_relaxed);
    if (last_sell_price > 0 && _config.retreat_cooldown_ms > 0) {
        uint64_t fill_ms = last_sell_time;
        if (now_ms >= fill_ms) {
            uint64_t elapsed_ms = now_ms - fill_ms;
            if (elapsed_ms < _config.retreat_cooldown_ms) {
                retreat.ask_retreat_price = last_sell_price + retreat_price_offset;
                retreat.ask_retreat_active = true;
            } else {
                rs.sell_price.store(0.0, std::memory_order_relaxed);
                rs.sell_time.store(0, std::memory_order_relaxed);
            }
        }
    }

    return retreat;
}

} // namespace futu
