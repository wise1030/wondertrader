/*!
 * \file RiskLimitsConfig.h
 * \brief 风控限速/仓位阈值配置的单一来源 (消除 UftFutuMmStrategy::Risk 与
 *        FutuRiskMonitor::RateLimits 的重复定义)
 *
 * 字段默认值以 FutuConfigLoader 的实际生效值为准 (历史上有两套默认值,
 * 装配器最终以 _config.risk 覆盖, 故此处收敛为有效默认).
 */
#pragma once

#include <cmath>
#include <cstdint>
#include "config/FutuConfig.h"

namespace futu
{

/// 频率/速率/仓位/delta 阈值 (风险监控与策略配置共用)
struct RiskRateLimits
{
    uint32_t max_orders_per_sec;
    uint32_t max_cancels_per_sec;
    uint32_t max_trades_per_sec;
    double max_delta_change_per_sec;
    uint32_t delta_rate_window_sec;
    uint32_t delta_rate_cooldown_ms;

    // 分级响应阈值
    double position_breach_pause_threshold;
    double delta_critical_mult;
    double delta_warning_mult;
    double position_warning_l1;
    double position_warning_l2;
    double position_hard_block_ratio; ///< block_add 阈值比率 (2026-08-19 起为 delta 口径:
                                      ///< |delta| >= contract_max_delta×ratio; 键名保留兼容)
    uint32_t widen_threshold;

    // 同侧窗口加仓手数熔断 (per-contract side fill breaker, B4-09/B-13 手数口径):
    //   side_breaker_max_window_qty (yaml sideBreakerMaxWindowQty) > 0 时优先作手数阈值;
    //   否则用 max_consecutive_same_side (yaml maxConsecutiveSameSide, 字段名历史兼容) 作手数阈值;
    //   两者皆 0 时完全禁用熔断。
    uint32_t max_consecutive_same_side;
    double side_breaker_max_window_qty = 0.0;
    uint32_t same_side_window_ms;
    uint32_t same_side_pause_ms;

    // V10-R8-a: ORDER_RATE 持续违规 → ERROR 单轨暂停的持续时间阈值 (ms)。
    // 场景: 盘前/非交易时段交易所拒单循环 (SHFE"当前状态禁止报单"走 cancel 通道,
    // 不触发 on_entrust 错误计数 → 既有 ERROR 熔断盲区), 08-28 实测 20:59 一分钟
    // 44,304 单 (738/s)。0=禁用该护栏。
    uint32_t order_rate_pause_ms;

    RiskRateLimits()
        : max_orders_per_sec(50), max_cancels_per_sec(30), max_trades_per_sec(20), max_delta_change_per_sec(3.0),
          delta_rate_window_sec(2), delta_rate_cooldown_ms(15000), position_breach_pause_threshold(1.2),
          delta_critical_mult(1.5), delta_warning_mult(0.8), position_warning_l1(0.8), position_warning_l2(0.9),
          position_hard_block_ratio(1.0), widen_threshold(1), max_consecutive_same_side(5), same_side_window_ms(3000),
          same_side_pause_ms(5000), order_rate_pause_ms(3000)
    {}

    static RiskRateLimits fromVariant(wtp::WTSVariant* v)
    {
        RiskRateLimits r;
        r.max_orders_per_sec = FutuConfig::readUInt32(v, "maxOrdersPerSec", 50);
        r.max_cancels_per_sec = FutuConfig::readUInt32(v, "maxCancelsPerSec", 30);
        r.max_trades_per_sec = FutuConfig::readUInt32(v, "maxTradesPerSec", 20);
        r.max_delta_change_per_sec = FutuConfig::readDouble(v, "maxDeltaChangePerSec", 3.0);
        r.delta_rate_window_sec = FutuConfig::readUInt32(v, "deltaRateWindowSec", 2);
        r.delta_rate_cooldown_ms = FutuConfig::readUInt32(v, "deltaRateCooldownMs", 15000);
        r.position_breach_pause_threshold = FutuConfig::readDouble(v, "positionBreachPauseThreshold", 1.2);
        r.delta_critical_mult = FutuConfig::readDouble(v, "deltaCriticalMult", 1.5);
        r.delta_warning_mult = FutuConfig::readDouble(v, "deltaWarningMult", 0.8);
        r.position_warning_l1 = FutuConfig::readDouble(v, "positionWarningL1", 0.8);
        r.position_warning_l2 = FutuConfig::readDouble(v, "positionWarningL2", 0.9);
        r.position_hard_block_ratio = FutuConfig::readDouble(v, "positionHardBlockRatio", 1.0);
        r.widen_threshold = FutuConfig::readUInt32(v, "widenThreshold", 1);
        r.max_consecutive_same_side = FutuConfig::readUInt32(v, "maxConsecutiveSameSide", 5);
        const double sb_max_qty = FutuConfig::readDouble(v, "sideBreakerMaxWindowQty", 0.0);
        r.side_breaker_max_window_qty = (std::isfinite(sb_max_qty) && sb_max_qty >= 0.0) ? sb_max_qty : 0.0;
        r.same_side_window_ms = FutuConfig::readUInt32(v, "sameSideWindowMs", 3000);
        r.same_side_pause_ms = FutuConfig::readUInt32(v, "sameSidePauseMs", 5000);
        r.order_rate_pause_ms = FutuConfig::readUInt32(v, "orderRatePauseMs", 3000);
        return r;
    }
};

} // namespace futu
