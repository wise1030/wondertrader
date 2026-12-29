/*!
 * \file PerformanceMonitor.cpp
 * \brief High-Performance Latency and Throughput Monitoring Implementation
 */
#include "monitor/PerformanceMonitor.h"
#include "../../Share/TimeUtils.hpp"
#include "../../WTSTools/WTSLogger.h"
#include <algorithm>
#include <sstream>
#include <iomanip>

namespace futu
{

PerformanceMonitor::PerformanceMonitor() : _enabled(true), _start_time(Clock::now())
{
    // 预分配最大窗口容量, 后续 calculateStats 仅 resize 复用容量不再 malloc/free
    _stats_scratch.reserve(LATENCY_HISTORY_SIZE);
}

void PerformanceMonitor::recordTickToQuote(uint64_t latencyNs)
{
    if (!_enabled)
        return;

    _tick_to_quote_history.push(latencyNs);
    _online[0].add(latencyNs);
    if (_win_tick_to_quote.full())
        _win_tick_to_quote.pop();
    _win_tick_to_quote.push(latencyNs);
    _win_seq[0].fetch_add(1, std::memory_order_relaxed);
    _current_latency_ns[static_cast<int>(LatencyType::TICK_TO_QUOTE)].store(latencyNs, std::memory_order_relaxed);

    // H5: 改用 yaml 配置的 _latency_threshold_ns (此前硬编码 100000, yaml 调整无效)
    if (latencyNs > _latency_threshold_ns) {
        uint64_t now_ms = static_cast<uint64_t>(TimeUtils::getLocalTimeNow());
        // 防时钟回拨导致 now_ms - _last_sample_warn_ms 无符号下溢: 回拨时重新锚定时间基准
        if (_last_sample_warn_ms == 0 || now_ms < _last_sample_warn_ms ||
            now_ms - _last_sample_warn_ms >= _alert_throttle_ms) {
            _last_sample_warn_ms = now_ms;
            WTSLogger::warn("[PERF] High tick-to-quote latency: {} us (threshold={} us, throttled {}ms)",
                            latencyNs / 1000.0,
                            _latency_threshold_ns / 1000.0,
                            _alert_throttle_ms);
        }
    }
}

void PerformanceMonitor::recordOrderToAck(uint64_t latencyNs)
{
    if (!_enabled)
        return;

    _order_to_ack_history.push(latencyNs);
    _online[1].add(latencyNs);
    _current_latency_ns[static_cast<int>(LatencyType::ORDER_TO_ACK)].store(latencyNs, std::memory_order_relaxed);
}

void PerformanceMonitor::recordQuoteToFill(uint64_t latencyNs)
{
    if (!_enabled)
        return;

    _quote_to_fill_history.push(latencyNs);
    _online[2].add(latencyNs);
    _current_latency_ns[static_cast<int>(LatencyType::QUOTE_TO_FILL)].store(latencyNs, std::memory_order_relaxed);
}

void PerformanceMonitor::recordCancelToAck(uint64_t latencyNs)
{
    if (!_enabled)
        return;

    _cancel_to_ack_history.push(latencyNs);
    _online[3].add(latencyNs);
    _current_latency_ns[static_cast<int>(LatencyType::CANCEL_TO_ACK)].store(latencyNs, std::memory_order_relaxed);
}

void PerformanceMonitor::recordSignalToOrder(uint64_t latencyNs)
{
    if (!_enabled)
        return;

    _signal_to_order_history.push(latencyNs);
    _online[4].add(latencyNs);
    if (_win_signal_to_order.full())
        _win_signal_to_order.pop();
    _win_signal_to_order.push(latencyNs);
    _win_seq[1].fetch_add(1, std::memory_order_relaxed);
    _current_latency_ns[static_cast<int>(LatencyType::SIGNAL_TO_ORDER)].store(latencyNs, std::memory_order_relaxed);
}

void PerformanceMonitor::recordQuoteLockHold(uint64_t latencyNs)
{
    if (!_enabled)
        return;
    if (_quote_lock_hold_history.full())
        _quote_lock_hold_history.pop();
    _quote_lock_hold_history.push(latencyNs);
    _online[5].add(latencyNs);
}

void PerformanceMonitor::recordOrderCbWait(uint64_t latencyNs)
{
    if (!_enabled)
        return;
    if (_order_cb_wait_history.full())
        _order_cb_wait_history.pop();
    _order_cb_wait_history.push(latencyNs);
    _online[6].add(latencyNs);
}

void PerformanceMonitor::recordCbLockWait(uint64_t latencyNs)
{
    if (!_enabled)
        return;
    // 回调大锁等待本质上即 ORDER_CB_WAIT 口径, 复用既有通道/环/在线分位与摘要展示
    recordOrderCbWait(latencyNs);
    _cb_lock_wait_n.fetch_add(1, std::memory_order_relaxed);
    _cb_lock_wait_sum_ns.fetch_add(latencyNs, std::memory_order_relaxed);
}

void PerformanceMonitor::recordOnTickFull(uint64_t latencyNs)
{
    if (!_enabled)
        return;
    // 独立记录, 不喂 _win_signal_to_order 告警窗 (避免把 on_tick 全时长注入 FullChain p99 阈值误报)
    _on_tick_full_online.add(latencyNs);
    _on_tick_full_n.fetch_add(1, std::memory_order_relaxed);
    _on_tick_full_sum_ns.fetch_add(latencyNs, std::memory_order_relaxed);
    uint64_t prevMax = _on_tick_full_max_ns.load(std::memory_order_relaxed);
    while (latencyNs > prevMax &&
           !_on_tick_full_max_ns.compare_exchange_weak(prevMax, latencyNs, std::memory_order_relaxed)) {
    }
}

void PerformanceMonitor::recordEarlyExit(uint32_t reasonCode)
{
    // 定长原子数组: 0..14 一一对应, >=15 归入桶 15; 不受 _enabled 门控 (与吞吐量计数一致始终可观测)
    const uint32_t idx = reasonCode < EARLY_EXIT_REASON_BUCKETS - 1 ? reasonCode : (EARLY_EXIT_REASON_BUCKETS - 1);
    _early_exit_counts[idx].fetch_add(1, std::memory_order_relaxed);
}

uint64_t PerformanceMonitor::getEarlyExitCount(uint32_t reasonCode) const
{
    const uint32_t idx = reasonCode < EARLY_EXIT_REASON_BUCKETS - 1 ? reasonCode : (EARLY_EXIT_REASON_BUCKETS - 1);
    return _early_exit_counts[idx].load(std::memory_order_relaxed);
}

uint64_t PerformanceMonitor::getEarlyExitTotal() const
{
    uint64_t total = 0;
    for (uint32_t i = 0; i < EARLY_EXIT_REASON_BUCKETS; ++i)
        total += _early_exit_counts[i].load(std::memory_order_relaxed);
    return total;
}

void PerformanceMonitor::recordTickProcessed()
{
    _throughput.ticks_processed.fetch_add(1, std::memory_order_relaxed);
}

void PerformanceMonitor::recordOrderPlaced()
{
    _throughput.orders_placed.fetch_add(1, std::memory_order_relaxed);
}

void PerformanceMonitor::recordFillReceived()
{
    _throughput.fills_received.fetch_add(1, std::memory_order_relaxed);
}

void PerformanceMonitor::recordQuotePlaced()
{
    _throughput.quotes_placed.fetch_add(1, std::memory_order_relaxed);
}

void PerformanceMonitor::recordCancelSent()
{
    _throughput.cancels_sent.fetch_add(1, std::memory_order_relaxed);
}

LatencyStats PerformanceMonitor::calculateStats(const RingBuffer<uint64_t, LATENCY_HISTORY_SIZE>& history) const
{
    std::lock_guard<std::mutex> lock(_stats_mtx);
    return calculateStatsUnlocked(history);
}

LatencyStats PerformanceMonitor::calculateStatsUnlocked(const RingBuffer<uint64_t, LATENCY_HISTORY_SIZE>& history) const
{
    // 调用方须持 _stats_mtx。预分配 scratch 复用 + 原 std::sort + 原插值/方差公式逐字保留, 结果逐比特一致。
    LatencyStats stats;

    size_t size = history.size();
    if (size == 0)
        return stats;

    _stats_scratch.resize(size);
    auto& sorted_data = _stats_scratch;

    for (size_t i = 0; i < size; ++i) {
        uint64_t val = history[i];
        sorted_data[i] = val;
        stats.total_ns += val;

        if (val < stats.min_ns)
            stats.min_ns = val;
        if (val > stats.max_ns)
            stats.max_ns = val;
    }

    stats.count = size;
    stats.mean_ns = static_cast<double>(stats.total_ns) / size;

    // Sort for percentiles
    std::sort(sorted_data.begin(), sorted_data.end());

    // Calculate percentiles (原插值公式不变)
    auto percentile = [&sorted_data, size](double p) -> double {
        if (size == 1)
            return static_cast<double>(sorted_data[0]);
        double index = (p / 100.0) * (size - 1);
        size_t lower = static_cast<size_t>(std::floor(index));
        size_t upper = static_cast<size_t>(std::ceil(index));
        double frac = index - lower;
        return sorted_data[lower] * (1 - frac) + sorted_data[upper] * frac;
    };

    stats.p50_ns = percentile(50);
    stats.p90_ns = percentile(90);
    stats.p95_ns = percentile(95);
    stats.p99_ns = percentile(99);

    // Calculate standard deviation
    double variance = 0;
    for (uint64_t val : sorted_data) {
        double diff = static_cast<double>(val) - stats.mean_ns;
        variance += diff * diff;
    }
    stats.std_ns = std::sqrt(variance / size);

    return stats;
}

LatencyStats PerformanceMonitor::getWindowStatsCached(int channelIdx,
                                                       const RingBuffer<uint64_t, LATENCY_HISTORY_SIZE>& win) const
{
    std::lock_guard<std::mutex> lock(_stats_mtx);
    const uint64_t seq = _win_seq[channelIdx].load(std::memory_order_relaxed);
    if (_win_cache[channelIdx].valid && _win_cache[channelIdx].seq == seq)
        return _win_cache[channelIdx].stats; // 同拍 1s checkThresholds 与 60s 结窗之间无新样本 -> 直接复用

    LatencyStats stats = calculateStatsUnlocked(win);
    _win_cache[channelIdx].seq = seq;
    _win_cache[channelIdx].stats = stats;
    _win_cache[channelIdx].valid = true;
    return stats;
}

LatencyStats PerformanceMonitor::getLatencyStats(LatencyType type) const
{
    switch (type) {
    case LatencyType::TICK_TO_QUOTE:
        return calculateStats(_tick_to_quote_history);
    case LatencyType::ORDER_TO_ACK:
        return calculateStats(_order_to_ack_history);
    case LatencyType::QUOTE_TO_FILL:
        return calculateStats(_quote_to_fill_history);
    case LatencyType::CANCEL_TO_ACK:
        return calculateStats(_cancel_to_ack_history);
    case LatencyType::SIGNAL_TO_ORDER:
        return calculateStats(_signal_to_order_history);
    case LatencyType::QUOTE_LOCK_HOLD:
        return calculateStats(_quote_lock_hold_history);
    case LatencyType::ORDER_CB_WAIT:
        return calculateStats(_order_cb_wait_history);
    default:
        return LatencyStats();
    }
}

ThroughputStats PerformanceMonitor::getThroughputStats() const
{
    return _throughput;
}

void PerformanceMonitor::updatePerSecondCounters()
{
    uint64_t current_ticks = _throughput.ticks_processed.load(std::memory_order_relaxed);
    uint64_t current_quotes = _throughput.quotes_placed.load(std::memory_order_relaxed);
    uint64_t current_orders = _throughput.orders_placed.load(std::memory_order_relaxed);
    uint64_t current_cancels = _throughput.cancels_sent.load(std::memory_order_relaxed);
    uint64_t current_fills = _throughput.fills_received.load(std::memory_order_relaxed);

    uint64_t prev_ticks = _throughput.prev_cumulative_ticks.load(std::memory_order_relaxed);
    uint64_t prev_quotes = _throughput.prev_cumulative_quotes.load(std::memory_order_relaxed);
    uint64_t prev_orders = _throughput.prev_cumulative_orders.load(std::memory_order_relaxed);
    uint64_t prev_cancels = _throughput.prev_cumulative_cancels.load(std::memory_order_relaxed);
    uint64_t prev_fills = _throughput.prev_cumulative_fills.load(std::memory_order_relaxed);

    // 防 reset 并发或下溢产生 uint64 负差
    _throughput.last_second_ticks = current_ticks >= prev_ticks ? current_ticks - prev_ticks : 0;
    _throughput.last_second_quotes = current_quotes >= prev_quotes ? current_quotes - prev_quotes : 0;
    _throughput.last_second_orders = current_orders >= prev_orders ? current_orders - prev_orders : 0;
    _throughput.last_second_cancels = current_cancels >= prev_cancels ? current_cancels - prev_cancels : 0;
    _throughput.last_second_fills = current_fills >= prev_fills ? current_fills - prev_fills : 0;

    _throughput.prev_cumulative_ticks.store(current_ticks, std::memory_order_relaxed);
    _throughput.prev_cumulative_quotes.store(current_quotes, std::memory_order_relaxed);
    _throughput.prev_cumulative_orders.store(current_orders, std::memory_order_relaxed);
    _throughput.prev_cumulative_cancels.store(current_cancels, std::memory_order_relaxed);
    _throughput.prev_cumulative_fills.store(current_fills, std::memory_order_relaxed);
}

std::string PerformanceMonitor::getSummary() const
{
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2);

    oss << "=== Performance Summary ===\n";

    auto printCh = [&oss](const char* label, const OnlineQuantiles& q, double div, const char* unit) {
        if (q.count() > 0) {
            oss << label;
            oss << "mean=" << q.mean() / div << unit << ", ";
            oss << "p99=" << q.p99() / div << unit << ", ";
            oss << "max=" << q.max() / div << unit << " ";
            oss << "(n=" << q.count() << ")\n";
        }
    };

    printCh("Tick-to-Quote: ", _online[static_cast<int>(LatencyType::TICK_TO_QUOTE)], 1000.0, "us");
    printCh("Order-to-Ack:  ", _online[static_cast<int>(LatencyType::ORDER_TO_ACK)], 1000.0, "us");
    printCh("Cancel-to-Ack: ", _online[static_cast<int>(LatencyType::CANCEL_TO_ACK)], 1000.0, "us");
    printCh("QuoteLockHold: ", _online[static_cast<int>(LatencyType::QUOTE_LOCK_HOLD)], 1000.0, "us");
    printCh("OrderCbWait:   ", _online[static_cast<int>(LatencyType::ORDER_CB_WAIT)], 1000.0, "us");
    printCh("Tick-FullChain: ", _online[static_cast<int>(LatencyType::SIGNAL_TO_ORDER)], 1000.0, "us");
    printCh("Quote-to-Fill: ", _online[static_cast<int>(LatencyType::QUOTE_TO_FILL)], 1000000.0, "ms");
    // P-7: on_tick 全时长 (含早退) 独立行, 有样本才打印 (无样本/reset 后不出现)
    printCh("OnTickFull: ", _on_tick_full_online, 1000.0, "us");

    const uint64_t eeTotal = getEarlyExitTotal();
    if (eeTotal > 0) {
        oss << "EarlyExit: total=" << eeTotal << "\n";
    }

    // Throughput
    auto tp = getThroughputStats();
    oss << "Throughput: ";
    oss << "ticks=" << tp.last_second_ticks.load(std::memory_order_relaxed) << "/s, ";
    oss << "quotes=" << tp.last_second_quotes.load(std::memory_order_relaxed) << "/s, ";
    oss << "orders=" << tp.last_second_orders.load(std::memory_order_relaxed) << "/s, ";
    oss << "cancels=" << tp.last_second_cancels.load(std::memory_order_relaxed) << "/s, ";
    oss << "fills=" << tp.last_second_fills.load(std::memory_order_relaxed) << "/s\n";

    oss << "Cumulative: ";
    oss << "ticks=" << tp.ticks_processed.load(std::memory_order_relaxed) << ", ";
    oss << "quotes=" << tp.quotes_placed.load(std::memory_order_relaxed) << ", ";
    oss << "fills=" << tp.fills_received.load(std::memory_order_relaxed) << "\n";

    return oss.str();
}

void PerformanceMonitor::reset()
{
    _tick_to_quote_history.clear();
    _order_to_ack_history.clear();
    _quote_to_fill_history.clear();
    _cancel_to_ack_history.clear();
    _signal_to_order_history.clear();
    _quote_lock_hold_history.clear();
    _order_cb_wait_history.clear();
    _last_win_p99_ns[0] = _last_win_p99_ns[1] = 0.0;
    _last_win_count[0] = _last_win_count[1] = 0;
    _last_threshold_log_ms = 0;
    _last_sample_warn_ms = 0;
    for (auto& q : _online)
        q.reset();
    _win_tick_to_quote.clear();
    _win_signal_to_order.clear();
    _last_alert_ms[0] = _last_alert_ms[1] = 0;
    _crit_episodes[0] = _crit_episodes[1] = 0;
    _warn_episodes[0] = _warn_episodes[1] = 0;
    _max_p99_ns[0] = _max_p99_ns[1] = 0.0;

    // P-7 新指标复位 (保留 _strategy_tag, 策略标识跨日切有效)
    _on_tick_full_online.reset();
    _cb_lock_wait_n.store(0, std::memory_order_relaxed);
    _cb_lock_wait_sum_ns.store(0, std::memory_order_relaxed);
    _on_tick_full_n.store(0, std::memory_order_relaxed);
    _on_tick_full_sum_ns.store(0, std::memory_order_relaxed);
    _on_tick_full_max_ns.store(0, std::memory_order_relaxed);
    for (auto& c : _early_exit_counts)
        c.store(0, std::memory_order_relaxed);

    {
        std::lock_guard<std::mutex> lock(_stats_mtx);
        _win_seq[0].fetch_add(1, std::memory_order_relaxed);
        _win_seq[1].fetch_add(1, std::memory_order_relaxed);
        _win_cache[0].valid = false;
        _win_cache[1].valid = false;
    }

    for (int i = 0; i < 5; ++i) {
        _current_latency_ns[i].store(0, std::memory_order_relaxed);
    }

    _throughput.reset();
    _start_time = Clock::now();
}

bool PerformanceMonitor::checkThresholds(uint64_t now_ms)
{
    if (!_enabled)
        return false;
    if (now_ms < _last_threshold_log_ms || now_ms - _last_threshold_log_ms < _log_interval_ms)
        return false;
    _last_threshold_log_ms = now_ms;

    bool has_critical = false;
    const char* names[] = {"TickToQuote", "FullChain"};

    for (int i = 0; i < 2; i++) {
        // P-7: 先判窗口 size < 100 再取统计/排序 —— 与排序后 stats.count < 100 输出严格等价, 省掉稀疏窗排序
        const size_t winSize = (i == 0) ? _win_tick_to_quote.size() : _win_signal_to_order.size();
        if (winSize < 100)
            continue;

        auto stats = (i == 0) ? getWindowStatsCached(0, _win_tick_to_quote)
                              : getWindowStatsCached(1, _win_signal_to_order);
        if (stats.count < 100)
            continue;

        const bool over_critical = stats.p99_ns > static_cast<double>(_critical_threshold_ns);
        const bool over_warn = !over_critical && stats.p99_ns > static_cast<double>(_warn_threshold_ns);
        if (!over_critical && !over_warn)
            continue;

        if (over_critical)
            has_critical = true;

        if (_alert_throttle_ms > 0 && _last_alert_ms[i] != 0 && now_ms >= _last_alert_ms[i] &&
            now_ms - _last_alert_ms[i] < static_cast<uint64_t>(_alert_throttle_ms))
            continue;
        _last_alert_ms[i] = now_ms;

        if (over_critical) {
            WTSLogger::error("[PERF] {} window p99={:.1f}us exceeds CRITICAL threshold ({}us)",
                             names[i],
                             stats.p99_ns / 1000.0,
                             _critical_threshold_ns / 1000.0);
        } else {
            WTSLogger::warn("[PERF] {} window p99={:.1f}us exceeds warn threshold ({}us)",
                            names[i],
                            stats.p99_ns / 1000.0,
                            _warn_threshold_ns / 1000.0);
        }
    }
    return has_critical;
}

void PerformanceMonitor::evaluateAndResetWindow()
{
    if (!_enabled)
        return;

    for (int i = 0; i < 2; i++) {
        // 复用同拍 checkThresholds 已算好的窗口统计缓存 (若窗口有新增样本缓存自动失效重算)
        auto stats = (i == 0) ? getWindowStatsCached(0, _win_tick_to_quote)
                              : getWindowStatsCached(1, _win_signal_to_order);
        _last_win_p99_ns[i] = stats.count > 0 ? stats.p99_ns : 0.0;
        _last_win_count[i] = static_cast<uint32_t>(stats.count);
        if (stats.count >= 100) {
            const double p99 = stats.p99_ns;
            if (p99 > _max_p99_ns[i])
                _max_p99_ns[i] = p99;
            if (p99 > static_cast<double>(_critical_threshold_ns))
                ++_crit_episodes[i];
            else if (p99 > static_cast<double>(_warn_threshold_ns))
                ++_warn_episodes[i];
        }
    }

    _win_tick_to_quote.clear();
    _win_signal_to_order.clear();
    _win_seq[0].fetch_add(1, std::memory_order_relaxed);
    _win_seq[1].fetch_add(1, std::memory_order_relaxed);
}

std::string PerformanceMonitor::formatKpi() const
{
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(1);
    // F-core P2: 报"最近已结窗"的读数; P-7: FullChain 窗口无样本 (如非 invariant TSC 停埋点) 显示 n/a 而非 0.0us
    oss << "t2q_p99=" << (_last_win_p99_ns[0] / 1000.0) << "us fc_p99=";
    if (_last_win_count[1] == 0)
        oss << "n/a";
    else
        oss << (_last_win_p99_ns[1] / 1000.0) << "us";
    oss << " n=" << _last_win_count[0] << "/" << _last_win_count[1]
        << " crit_ep=" << _crit_episodes[0] << "/" << _crit_episodes[1]
        << " warn_ep=" << _warn_episodes[0] << "/" << _warn_episodes[1]
        << " max_p99=" << (_max_p99_ns[0] / 1000.0) << "/" << (_max_p99_ns[1] / 1000.0) << "us";

    const uint64_t cbN = _cb_lock_wait_n.load(std::memory_order_relaxed);
    if (cbN > 0) {
        const uint64_t cbSum = _cb_lock_wait_sum_ns.load(std::memory_order_relaxed);
        oss << " cb_wait_avg=" << (static_cast<double>(cbSum) / cbN / 1000.0) << "us cb_wait_n=" << cbN;
    }
    const uint64_t tfN = _on_tick_full_n.load(std::memory_order_relaxed);
    if (tfN > 0) {
        const uint64_t tfSum = _on_tick_full_sum_ns.load(std::memory_order_relaxed);
        oss << " tick_full_avg=" << (static_cast<double>(tfSum) / tfN / 1000.0)
            << "us tick_full_max=" << (_on_tick_full_max_ns.load(std::memory_order_relaxed) / 1000.0) << "us";
    }
    const uint64_t eeTotal = getEarlyExitTotal();
    if (eeTotal > 0)
        oss << " early_exit=" << eeTotal;

    // 默认 _strategy_tag 为空时保持原 KPI 格式完全不变; 非空才追加 sid=<tag>
    if (!_strategy_tag.empty())
        oss << " sid=" << _strategy_tag;
    return oss.str();
}

} // namespace futu
