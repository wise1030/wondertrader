/*!
 * \file SideFillBreaker.h
 * \brief 同侧连续成交熔断器（风控层，按合约独立计数）
 *
 * 背景: 2026-08-12 夜盘 21:51:54-21:52:02，ao2610 上 20 笔同向买单在 ~6 秒内
 * 全部成交（"Closing old short" 买入循环），策略簿记 delta 11→49、净仓 2→42，
 * 触发 HALT_QUOTING。skew/retreat 属策略层软控制，拦不住主动买入循环；
 * 本熔断器是风控层硬闸门：某合约同侧成交达到阈值 → 暂停该合约报价
 * （调用方撤单 + 拒挂），到期自动恢复。
 *
 * 语义（B4-09 2026-12-23 起改为手数口径）:
 *   - 按合约独立维护状态: ao2609 与 ao2610 的计数/窗口/暂停互不影响;
 *   - 反侧成交打断当前同侧连续序列（连续 = 严格同向）;
 *   - 窗口（windowMs）内同向加仓「成交手数」累计达到阈值触发（不再按回报笔数:
 *     拆成 5 笔 2 手的同一笔挂单不重复误伤，单笔 50 手扫货也不会漏掉）;
 *   - 窗口内未达阈值 → 累计手数随窗口过期清零;
 *   - 触发后手数清零，暂停 pauseMs，到期自动恢复;
 *   - 暂停期内不累计手数，避免恢复后立即再触发。
 *   - 阈值优先级与禁用: max_window_qty > 0 时用 max_window_qty 作手数阈值,
 *     否则用 max_consecutive_same_side 作手数阈值; 两者皆 0 (或 limit 非有限正数)
 *     时完全禁用 (不累计、不触发、isPaused 恒 false)。
 *
 * 线程安全: onFill（TD 成交回调线程）、setConfig/config 与 isPaused（MD 报价线程）
 * 跨线程调用，内部统一用 _flag 自旋锁保护配置与状态表。
 */
#pragma once

#include <atomic>
#include <cmath>
#include <cstdint>
#include <string>
#include <unordered_map>
#include "infra/SpinLockGuard.h"

namespace futu
{

/// 熔断器配置（默认值: 5 手 / 3s 窗口 / 5s 暂停；旧语义为 5 笔）
struct SideFillBreakerConfig
{
    uint32_t max_consecutive_same_side = 5; ///< 同侧成交触发手数阈值 (字段名兼容保留; 与 max_window_qty 皆 0 时禁用)
    uint32_t window_ms = 3000;              ///< 连续计数窗口 (ms)
    uint32_t pause_ms = 5000;               ///< 触发后暂停该合约报价时长 (ms)
    double max_window_qty = 0.0;            ///< 可选独立手数阈值 (>0 时优先; 0=用 max_consecutive_same_side 手; 两者皆 0=禁用)
};

/// 单合约熔断状态（同向手数累计）
struct SideBreakerState
{
    double bid_count = 0.0;       ///< 窗口内累计买入成交手数（字段名兼容保留，语义为手数）
    double ask_count = 0.0;       ///< 窗口内累计卖出成交手数
    uint64_t bid_window_start_ms = 0;
    uint64_t ask_window_start_ms = 0;
    uint64_t pause_until_ms = 0;  ///< 暂停到期时间 (0 = 未暂停)
};

/// 同侧成交手数熔断器：按合约独立计数，触发后暂停该合约报价，到期自动恢复。
class SideFillBreaker
{
public:
    explicit SideFillBreaker(const SideFillBreakerConfig& cfg = SideFillBreakerConfig{}) : _cfg(cfg) {}

    void setConfig(const SideFillBreakerConfig& cfg)
    {
        SpinLockGuard _g(_flag);
        _cfg = cfg;
        const double limit = effectiveLimitLocked();
        if (!(limit > 0.0) || !std::isfinite(limit))
            _states.clear(); // 完全禁用时清掉旧暂停/残留计数, 避免禁用后 isPaused 仍受旧 pause_until 影响
    }

    SideFillBreakerConfig config() const
    {
        SpinLockGuard _g(_flag);
        return _cfg;
    }

    /// 记录一笔成交；返回 true 表示本次触发了熔断（调用方应立即撤单并暂停报价）。
    /// qty = 本笔成交手数（默认 1.0 兼容旧 4 参调用方；S 在 Wave 2 传真实成交手数 vol）。
    /// adds_inventory=false (减仓方向的成交: 持多时卖出/持空时买入) 只打断反侧
    /// 连续序列, 不累计熔断。limit <= 0 或非有限值时完全禁用 (不累计)。
    bool onFill(const std::string& code, bool is_buy, uint64_t now_ms,
                bool adds_inventory = true, double qty = 1.0)
    {
        SpinLockGuard _g(_flag);
        const double limit = effectiveLimitLocked();
        if (!(limit > 0.0) || !std::isfinite(limit) || _cfg.pause_ms == 0)
            return false; // 0/负/NaN/Inf 阈值或 0 暂停时长 = 完全禁用, 在触碰 _states 前直接返回
        if (!(qty > 0.0) || !std::isfinite(qty))
            return false; // 0/负/NaN/Inf 手数不累计

        auto& st = _states[code];

        // 暂停到期自动恢复（清零计数与窗口）
        if (st.pause_until_ms > 0) {
            if (now_ms < st.pause_until_ms)
                return false; // 暂停期内不累计
            st = SideBreakerState{};
        }

        // 反侧成交打断当前同侧连续序列（严格同向才算连续）
        if (is_buy) {
            st.ask_count = 0;
            st.ask_window_start_ms = 0;
        } else {
            st.bid_count = 0;
            st.bid_window_start_ms = 0;
        }

        // 减仓方向的成交不累计熔断 (反侧打断逻辑仍执行)
        if (!adds_inventory)
            return false;

        double& count = is_buy ? st.bid_count : st.ask_count;
        uint64_t& window_start = is_buy ? st.bid_window_start_ms : st.ask_window_start_ms;
        if (window_start == 0 || now_ms < window_start || now_ms - window_start > _cfg.window_ms) {
            count = 0;
            window_start = now_ms;
        }
        count += qty;

        if (count >= limit) {
            st.pause_until_ms = now_ms + _cfg.pause_ms;
            st.bid_count = 0;
            st.ask_count = 0;
            st.bid_window_start_ms = 0;
            st.ask_window_start_ms = 0;
            return true;
        }
        return false;
    }

    /// 该合约当前是否处于熔断暂停（合约级双边暂停，到期自动恢复）
    bool isPaused(const std::string& code, uint64_t now_ms) const
    {
        SpinLockGuard _g(_flag);
        const double limit = effectiveLimitLocked();
        if (!(limit > 0.0) || !std::isfinite(limit))
            return false; // 0=禁用时不保留任何残留暂停
        auto it = _states.find(code);
        return it != _states.end() && it->second.pause_until_ms > 0 && now_ms < it->second.pause_until_ms;
    }

    /// 清空全部状态（策略重启/交易日切换时调用）
    void clear()
    {
        SpinLockGuard _g(_flag);
        _states.clear();
    }

private:
    double effectiveLimitLocked() const
    {
        return _cfg.max_window_qty > 0.0
                   ? _cfg.max_window_qty
                   : static_cast<double>(_cfg.max_consecutive_same_side);
    }

    SideFillBreakerConfig _cfg; // 受 _flag 保护
    mutable std::atomic_flag _flag = ATOMIC_FLAG_INIT;
    std::unordered_map<std::string, SideBreakerState> _states;
};

} // namespace futu
