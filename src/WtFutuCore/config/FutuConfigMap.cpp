/*!
 * \file FutuConfigMap.cpp
 * \brief 策略配置 → 协调器配置 唯一映射点实现 (F-core P1-4.1b)
 */
#include "config/FutuConfigMap.h"

#include "core/UftFutuMmStrategy.h"   // FutuMmConfig
#include "core/StrategyCoordinator.h" // CoordinatorConfig

namespace futu
{

size_t FutuConfigMap::applyStrategyOverrides(CoordinatorConfig& coord, const FutuMmConfig& cfg)
{
    size_t n = 0;

    // ---- closeout 时序/开关/重试 (策略层 config.yaml 为最终覆盖源) ----
    coord.closeout_minutes_before = cfg.closeout.minutes_before;
    ++n;
    coord.close_time = cfg.closeout.close_time;
    ++n;
    coord.closeout_flatten_position = cfg.closeout.flatten_position;
    ++n;
    coord.night_close_time = cfg.closeout.night_close_time;
    ++n;
    coord.night_minutes_before = cfg.closeout.night_minutes_before;
    ++n;
    // 2026-09-19③ 批次B: 重试参数入链 (RiskMonitor::CloseoutConfig 改由本链单点填充)
    coord.closeout_max_retries = cfg.closeout.max_retries;
    ++n;
    coord.closeout_retry_interval_ms = cfg.closeout.retry_interval_ms;
    ++n;

    // ---- PerformanceMonitor (P2: alertThrottleMs 属本节, 新增字段务必在此登记) ----
    coord.perf_monitor_latency_threshold = cfg.perf.monitor_latency_threshold;
    ++n;
    coord.perf_enabled = cfg.perf.enabled;
    ++n;
    coord.perf_log_interval = cfg.perf.log_interval;
    ++n;
    coord.perf_warn_threshold_ns = cfg.perf.warn_threshold_ns;
    ++n;
    coord.perf_critical_threshold_ns = cfg.perf.critical_threshold_ns;
    ++n;
    coord.perf_alert_throttle_ms = cfg.perf.alert_throttle_ms;
    ++n;

    return n;
}

} // namespace futu
