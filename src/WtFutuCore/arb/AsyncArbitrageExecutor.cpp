/*!
 * \file AsyncArbitrageExecutor.cpp
 * \brief Asynchronous Arbitrage Execution Engine Implementation
 */
#include "arb/AsyncArbitrageExecutor.h"
#include "arb/SpreadArbitrageManager.h"
#include "../../WTSTools/WTSLogger.h"
#include "../../Share/fmtlib.h"
#include "infra/SpinLockGuard.h"

#include <chrono>
#include <thread>

namespace {
// V8-R4/A5: replay 时钟优先 (µs), 首帧前兜底墙钟
uint64_t arbNowUs(const std::atomic<uint64_t>& replay_us)
{
    uint64_t r = replay_us.load(std::memory_order_relaxed);
    if (r > 0)
        return r;
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                     std::chrono::high_resolution_clock::now().time_since_epoch())
                                     .count());
}
} // namespace

namespace futu
{

//==============================================================================
// Construction
//==============================================================================

AsyncArbitrageExecutor::AsyncArbitrageExecutor()
    : _arb_manager(nullptr), _stp(nullptr), _tick_queue(std::make_unique<TickQueue>()),
      _order_queue(std::make_unique<OrderQueue>()), _running(false), _stop_requested(false), _tick_available(false), _waiting(false),
      _tick_count(0), _last_signal_time(0), _next_request_id(1), _signals_generated(0), _orders_executed(0)
{}

AsyncArbitrageExecutor::~AsyncArbitrageExecutor()
{
    stop();
}

//==============================================================================
// Control
//==============================================================================

// F-core P1-4 阶段 2(2026-09-19): 利润门槛单一来源读取
//   权威 = spread_arbitrage.yaml (`SpreadArbitrageManager::_config.min_profit_threshold_ticks`)。
//   此前 assembly 期把值拷贝进本类原子成员, 形成第二份状态 (manager 侧变更不传导)。
//   现在优先实时读 manager (getConfig 返回 const 引用, 无锁无拷贝);
//   manager 未接线时回退到 assembly 注入值 (保持既有行为与单测可用性)。
double AsyncArbitrageExecutor::minProfitThreshold() const
{
    return _arb_manager ? _arb_manager->getConfig().min_profit_threshold_ticks
                        : _min_profit_threshold.load(std::memory_order_relaxed);
}

void AsyncArbitrageExecutor::start()
{
    if (_running.load(std::memory_order_acquire))
        return;

    _stop_requested.store(false, std::memory_order_release);
    _arb_thread = std::thread(&AsyncArbitrageExecutor::arbThreadFunc, this);
    _running.store(true, std::memory_order_release);

    WTSLogger::info("AsyncArbitrageExecutor started");
}

void AsyncArbitrageExecutor::stop()
{
    if (!_running.load(std::memory_order_acquire))
        return;

    _stop_requested.store(true, std::memory_order_release);

    // 唤醒线程以便快速退出
    _tick_available.store(true, std::memory_order_release);
    _wait_cv.notify_all(); // F-core P0-A: 事件驱动模式下立即唤醒

    if (_arb_thread.joinable()) {
        _arb_thread.join();
    }

    _running.store(false, std::memory_order_release);

    WTSLogger::info(
        "AsyncArbitrageExecutor stopped, signals={}, orders={}", _signals_generated.load(), _orders_executed.load());
}

//==============================================================================
// Main Thread Interface
//==============================================================================

bool AsyncArbitrageExecutor::pushTick(const std::string& code, double price, uint64_t timestamp, double bid, double ask,
                                      uint32_t wall_hms, uint32_t wall_date)
{
    ArbTickData tick(code, price, timestamp, bid, ask, wall_hms, wall_date);

    // 回测模式: 同步执行 (不开 arb 线程, 避免 data race)
    // 实盘模式: push 到队列由 arb 线程异步处理
    if (!_running.load(std::memory_order_acquire)) {
        // 回测: 直接同步处理 (不开 arb 线程, 避免 data race)
        processTick(tick);

        // V8-R4/A5: 回测同步路径用 replay 时钟 (墙钟下 TIMEOUT_EXIT 不可复现)
        uint64_t current_time = arbNowUs(_replay_now_us);
        processSignals(current_time);
        return true;
    }

    bool success = _tick_queue->tryPush(tick);

    if (success) {
        // 增加tick计数
        _tick_count.fetch_add(1, std::memory_order_relaxed);

        // 唤醒套利线程 (busy polling 将检测到此标志; 事件驱动模式按需 notify 减少跨核 futex 抖动)
        _tick_available.store(true, std::memory_order_release);
        // §4.4: 仅消费者已进入等待或队列深度超小批量阈值时 notify_one;
        // 未 notify 时消费者 ≤5ms wait_for 兜底 + wait_for 前置谓词复查 _tick_available, 绝不丢唤醒。
        if (_waiting.load(std::memory_order_acquire) || _tick_queue->size() > 32)
            _wait_cv.notify_one();
    }

    return success;
}

size_t AsyncArbitrageExecutor::processPendingOrders(OrderCallback callback)
{
    size_t count = 0;

    ArbOrderRequest order;
    while (_order_queue->tryPop(order)) {
        // Wrap callback in try-catch to prevent one exception
        // from blocking processing of subsequent orders in the queue
        try {
            callback(order);
            ++count;
        } catch (const std::exception& e) {
            WTSLogger::error("AsyncArb: order callback exception for pair={}, "
                             "code={}, price={}, qty={}: {}",
                             order.pair_id,
                             order.code,
                             order.price,
                             order.qty,
                             e.what());
            // Still count as executed (order was popped from queue)
            ++count;
        } catch (...) {
            WTSLogger::error(
                "AsyncArb: order callback unknown exception for pair={}, code={}", order.pair_id, order.code);
            ++count;
        }
        _orders_executed.fetch_add(1, std::memory_order_relaxed);
    }

    return count;
}

void AsyncArbitrageExecutor::updateMMOrders(const std::string& code,
                                            const std::vector<ActiveOrder>& buy_orders,
                                            const std::vector<ActiveOrder>& sell_orders)
{
    // P7: 预计算全局 最高买价/最低卖价 标量, 不再存储整个 vector.
    // 空 vector → 擦除条目, 避免残留陈旧 min/max.
    double max_buy = 0;
    for (const auto& o : buy_orders)
        if (o.price > max_buy)
            max_buy = o.price;
    double min_sell = std::numeric_limits<double>::max();
    for (const auto& o : sell_orders)
        if (o.price > 0 && o.price < min_sell)
            min_sell = o.price;

    SpinLockGuard lock(_mm_orders_spin);
    if (max_buy > 0)
        _mm_max_buy[code] = max_buy;
    else
        _mm_max_buy.erase(code);
    if (min_sell < std::numeric_limits<double>::max())
        _mm_min_sell[code] = min_sell;
    else
        _mm_min_sell.erase(code);
}

void AsyncArbitrageExecutor::updateTickSize(const std::string& code, double tickSize)
{
    SpinLockGuard lock(_tick_size_spin);
    _tick_sizes[code] = tickSize;
}

//==============================================================================
// Scheme B-3: Order → Pair Tagging
//
// All three methods are MAIN-THREAD only (called from processPendingOrders
// callback and on_trade). No locks needed.
//==============================================================================

void AsyncArbitrageExecutor::tagOrderPair(uint32_t localid, const std::string& pair_id)
{
    RecursiveSpinGuard _g(_oid_pair_lock); // V8-R6: Md 写/Td 读跨线程收编
    if (pair_id.empty())
        return;
    _oid_to_pair[localid] = pair_id;
}

bool AsyncArbitrageExecutor::consumePairTag(uint32_t localid, std::string& out_pair_id) const
{
    RecursiveSpinGuard _g(_oid_pair_lock);
    auto it = _oid_to_pair.find(localid);
    if (it == _oid_to_pair.end())
        return false;
    out_pair_id = it->second;
    return true;
}

void AsyncArbitrageExecutor::onOrderFinalized(uint32_t localid)
{
    RecursiveSpinGuard _g(_oid_pair_lock);
    _oid_to_pair.erase(localid);
}

//==============================================================================
// Arb Thread
//==============================================================================

void AsyncArbitrageExecutor::arbThreadFunc()
{
    WTSLogger::info("AsyncArbitrageExecutor thread started (condition variable mode)");

    uint64_t last_process_time = 0;
    uint32_t tick_counter = 0;
    uint32_t consecutive_errors = 0; // C6 fix: 连续异常计数, ≤3 重试, >3 才禁用
    const uint32_t signal_interval_us = _config.signal_interval_us;
    const uint32_t ticks_per_signal = _config.ticks_per_signal;
    const uint32_t max_wait_us = _config.max_wait_us;

    while (!_stop_requested.load(std::memory_order_acquire)) {
        // ================================================================
        // F-core P0-A(2026-09-18): 空闲等待 —— 默认事件驱动, 可选保留旧自旋环。
        //   旧环 = 1000×_mm_pause + 1000×sched_yield + sleep(50us) 循环: 实测单线程
        //   5352 CPU-s / 6368s 墙钟 (84% 核), 其中 80% 为内核态 (sched_yield ~2 万次/秒),
        //   而策略实际 tick 仅 ~3/s —— 属与行情无关的刚性消耗, 且与行情线程争抢 CPU。
        //   事件驱动后空闲近零 CPU; 语义不变 (唤醒后仍 popAll 全量处理 + 同一时间轴触发信号)。
        // ================================================================
        if (_config.wait_mode == AsyncArbConfig::WAIT_SPIN) {
            uint32_t spin_count = 0;
            while (!_tick_available.load(std::memory_order_acquire) &&
                   !_stop_requested.load(std::memory_order_acquire))
            {
                if (spin_count < 1000) {
#if defined(__i386__) || defined(__x86_64__) || defined(_M_IX86) || defined(_M_X64)
                    _mm_pause();
#endif
                    spin_count++;
                } else if (spin_count < 2000) {
                    std::this_thread::yield();
                    spin_count++;
                } else {
                    std::this_thread::sleep_for(std::chrono::microseconds(50));
                    spin_count = 0;
                }
            }
        } else {
            // 事件驱动: 等 pushTick 的 notify, 上限 = min(距下次时间轴信号, max_wait_us)。
            //   时间上限保证即使无 tick 也能按 signal_interval_us 触发时间轴信号检查。
            std::unique_lock<std::mutex> lk(_wait_mtx);
            if (!_tick_available.load(std::memory_order_acquire) &&
                !_stop_requested.load(std::memory_order_acquire))
            {
                uint64_t wait_us = _config.max_wait_us > 0 ? _config.max_wait_us : 10000;
                if (_config.signal_interval_us > 0) {
                    const uint64_t now_us = arbNowUs(_replay_now_us);
                    const uint64_t since = (last_process_time > 0 && now_us > last_process_time)
                                               ? (now_us - last_process_time)
                                               : 0;
                    const uint64_t remain = (since < _config.signal_interval_us)
                                                ? (_config.signal_interval_us - since)
                                                : 0;
                    if (remain > 0 && remain < wait_us)
                        wait_us = remain;
                }
                // ≤5ms 兜底超时: 即使 pushTick 在 _waiting 翻转窗口未发 notify, 最迟 5ms 后醒来查队列
                if (wait_us > 5000)
                    wait_us = 5000;
                _waiting.store(true, std::memory_order_release);
                _wait_cv.wait_for(
                    lk,
                    std::chrono::microseconds(wait_us),
                    [this] {
                        return _tick_available.load(std::memory_order_acquire) ||
                               _stop_requested.load(std::memory_order_acquire);
                    });
                _waiting.store(false, std::memory_order_release);
            } else {
                _waiting.store(false, std::memory_order_release);
            }
        }

        // 重置标志
        _tick_available.store(false, std::memory_order_release);

        // ================================================================
        // 异常兜底: 任何处理异常都不能让 arb 线程退出 (主线程仍 pushTick,
        // 线程一死队列塞满后无声丢信号). 异常时禁用套利 + 告警, 保线程存活
        // 以便 _stop_requested 干净关闭.
        // ================================================================
        try {
            // ================================================================
            // 处理所有待处理的 tick 数据
            // ================================================================
            size_t ticks_processed = _tick_queue->popAll([this](const ArbTickData& tick) { processTick(tick); });

            tick_counter += static_cast<uint32_t>(ticks_processed);

            // ================================================================
            // 获取当前时间
            // ================================================================
            uint64_t current_time = arbNowUs(_replay_now_us);

            // ================================================================
            // 生成信号条件：
            // 1. 累计 tick 数达到阈值，或
            // 2. 时间间隔达到阈值
            // ================================================================
            bool should_generate = false;

            if (tick_counter >= ticks_per_signal) {
                should_generate = true;
                tick_counter = 0;
            } else if (current_time - last_process_time >= signal_interval_us) {
                should_generate = true;
            }

            if (should_generate && !_stop_requested.load(std::memory_order_acquire)) {
                processSignals(current_time);
                last_process_time = current_time;
            }
            consecutive_errors = 0; // C6 fix: 本轮处理成功, 清零重试计数
        } catch (const std::exception& e) {
            // C6 fix: 瞬态异常(单笔坏 tick 等)不再永久杀死套利 — 连续 >3 次才禁用
            ++consecutive_errors;
            if (consecutive_errors <= 3) {
                WTSLogger::error("AsyncArb thread exception ({}/3): {} — retrying", consecutive_errors, e.what());
            } else {
                WTSLogger::error("AsyncArb thread exception persistent ({} consecutive): {} — disabling arbitrage",
                                 consecutive_errors,
                                 e.what());
                _config.enabled.store(false, std::memory_order_release);
            }
        } catch (...) {
            ++consecutive_errors;
            if (consecutive_errors <= 3) {
                WTSLogger::error("AsyncArb thread unknown exception ({}/3) — retrying", consecutive_errors);
            } else {
                WTSLogger::error("AsyncArb thread unknown exception persistent — disabling arbitrage");
                _config.enabled.store(false, std::memory_order_release);
            }
        }
    }

    WTSLogger::info("AsyncArbitrageExecutor thread exiting");
}

void AsyncArbitrageExecutor::processTick(const ArbTickData& tick)
{
    if (!_arb_manager)
        return;

    // Update arbitrage manager with tick data (含 bid/ask → 跨腿 mid)
    _arb_manager->onTick(tick.code, tick.price, tick.timestamp, tick.bid, tick.ask, tick.wall_hms, tick.wall_date);
}

void AsyncArbitrageExecutor::processSignals(uint64_t current_time)
{
    if (!_arb_manager)
        return;
    if (!_config.enabled.load(std::memory_order_relaxed)) {
        // CORE-12c: executor 被 halt 禁用新单时, 组合 PnL 止损与回撤监控仍继续跑
        _arb_manager->updateRiskMonitoringOnly();
        return;
    }

    // Generate signals
    auto signals = _arb_manager->generateSignals(current_time);

    for (const auto& signal : signals) {
        // V8-R3: 双层置信度阈值统一 -- 原硬编码 0.5 与 Manager 放行阈
        // min_signal_confidence(0.3) 不一致, [0.3,0.5) 信号每 arb 周期
        // 空转"生成->过闸->丢弃->释放"; 统一读 Manager 同一配置
        double min_conf = _arb_manager ? _arb_manager->getConfig().min_signal_confidence : 0.5;
        // 注意: OPEN 类信号在 B-3 门已置 in_flight; 被 confidence 过滤丢弃时必须释放,
        // 否则 pair 卡死至 60s 超时. 用 >= 保留最弱有效信号.
        if (signal.confidence >= min_conf) {
            executeSignal(signal);
            _signals_generated.fetch_add(1, std::memory_order_relaxed);
        } else {
            // B7 fix: 无论 OPEN 还是 CLOSE, 低 confidence 丢弃时都必须释放 in_flight,
            // 否则 STOP_LOSS/TIMEOUT 等 CLOSE 信号 confidence<0.5 时会卡 5s 超时.
            _arb_manager->onArbSignalDropped(signal.pair_id, is_close_signal(signal.type)); // V8-A3: 按通道
        }
    }
}

void AsyncArbitrageExecutor::executeSignal(const SpreadSignal& signal)
{
    // V8-A7 注记: 平仓方向判定共 3 处实现 (此处信号映射 /
    // ArbExecutionBridge B3 仓位校验 / SpreadArbitrageManager::getArbCloseDirection
    // intent 查询), 语义各异有意保留 — 合并需统一三处时点仓位快照口径,
    // 属 arb 灰度开启后的结构项, 修改任一处理查另两处。
    // Determine buy/sell direction
    bool leg1_is_buy;
    if (signal.type == SpreadSignalType::OPEN_LONG_SPREAD || signal.type == SpreadSignalType::CLOSE_SHORT_SPREAD) {
        leg1_is_buy = true;
    } else if (signal.type == SpreadSignalType::OPEN_SHORT_SPREAD ||
               signal.type == SpreadSignalType::CLOSE_LONG_SPREAD) {
        leg1_is_buy = false;
    } else {
        // STOP_LOSS / TIMEOUT_EXIT: 方向由当前价差持仓符号决定 —
        // 旧代码硬编码按"平多价差"(卖leg1买leg2)处理, 对空头价差止损=加仓.
        // 多头价差平仓 = 卖 leg1; 空头价差平仓 = 买 leg1.
        auto st = _arb_manager->getSpreadState(signal.pair_id);
        // A5: 零持仓时无法确定平仓方向, 降级 NONE 防止误开仓 (止损单错向=新开仓)
        if (st.spread_position == 0.0) {
            WTSLogger::warn("Arb[{}]: close/stop signal with zero spread_position, degraded to NONE", signal.pair_id);
            _arb_manager->onArbSignalDropped(signal.pair_id, is_close_signal(signal.type)); // V8-A3: 按通道
            return;
        }
        leg1_is_buy = (st.spread_position < 0);
    }
    bool leg2_is_buy = !leg1_is_buy;

    double leg1_price = signal.leg1_price;
    double leg2_price = signal.leg2_price;
    double leg1_qty = signal.leg1_qty > 0 ? signal.leg1_qty : signal.suggested_size;
    double leg2_qty = signal.leg2_qty > 0 ? signal.leg2_qty : signal.suggested_size;

    // Get tick sizes for price adjustment
    // H2 修复(2026-12-07 复核): 缺省 0.2 删除 —— 历史事故模式残留
    // (assembler:491 实证: 0.2 缺省曾造成 depth_imbalance 2.5 倍偏差, MarketDataContext 层已修, 此处同类漏网)。
    // 未注册(合约信息 tick_size<=0 被 assembler:684 门控跳过)时错误档位下的对冲/止损委托
    // = 错价格真金白银, 必须 fail-fast: 丢弃信号 + 限频 ERROR (数据缺陷不自愈, defer 无意义)。
    double leg1_tick_size = 0.0;
    double leg2_tick_size = 0.0;
    {
        SpinLockGuard lock(_tick_size_spin);
        auto it1 = _tick_sizes.find(signal.leg1_code);
        if (it1 != _tick_sizes.end())
            leg1_tick_size = it1->second;
        auto it2 = _tick_sizes.find(signal.leg2_code);
        if (it2 != _tick_sizes.end())
            leg2_tick_size = it2->second;
    }
    if (leg1_tick_size <= 0 || leg2_tick_size <= 0)
    {
        uint64_t now_ms = arbNowUs(_replay_now_us) / 1000;
        uint64_t last = _last_ticksize_drop_ms.load(std::memory_order_relaxed);
        if (now_ms - last > 60000 &&
            _last_ticksize_drop_ms.compare_exchange_strong(last, now_ms, std::memory_order_relaxed))
        {
            WTSLogger::error("[ARB] signal dropped: tick_size unregistered (leg1={} leg2={}), "
                             "check contract info tick_size; signals keep dropping until fixed",
                             signal.leg1_code, signal.leg2_code);
        }
        _arb_manager->onArbSignalDropped(signal.pair_id, is_close_signal(signal.type)); // 释放 in_flight 防 pair 卡死
        return;
    }

    // Store original prices for profit recalculation
    double orig_leg1_price = leg1_price;
    double orig_leg2_price = leg2_price;
    bool price_adjusted = false;

    // C0: 平仓单执行策略 (STOP_LOSS → FAK 对手价; TIMEOUT → GFD mid)
    // V10-P2-9: 前移到自成交改价之前 —— FAK 止损单的被动退价会退到自家 MM quote
    // 后面, FAK 立即杀单 → 止损零成交, z 仍极端则周期重复空转 (做市场景两腿同时被
    // 双边报价, 命中边界是常态)。FAK 改 pay-through: 越过我方 quote 一个 tick 仍保
    // 立即成交, 且利润门槛复核链(下放)继续把真实成本超阈的信号拒掉。
    // 19.30-A2: TIMEOUT_EXIT 持续超时升级 — timeout_policy.timeout_ms 原系死配置
    // (无运行时消费者, 实行为 5s 挂撤循环); 现由 Manager 按 pair 计时,
    // 超时后升级 FAK 对手价 (复用 STOP_LOSS 链), 恢复升级追价的承诺语义.
    bool is_close = is_close_signal(signal.type);
    int order_flag = 0;
    if (is_close && _arb_manager) {
        if (signal.type == SpreadSignalType::TIMEOUT_EXIT) {
            order_flag = _arb_manager->timeoutExitOrderFlag(signal.pair_id, arbNowUs(_replay_now_us) / 1000);
        } else {
            order_flag = _arb_manager->getArbCloseConfig().policy_for(signal.type).order_flag;
        }
    } else if (!is_close && signal.source == ArbitrageStrategy::THETA_GRID) {
        // 方案 B (立项 §20): θ 网格入场一律 FAK —— 腿价已在信号侧按
        // entry_max_slippage 封顶（限价=最差可接受价，吃不到即弃格，不追价）
        order_flag = 1;
    }
    const bool is_fak = (order_flag == 1);

    // Self-trade check (P7: O(1) 预计算标量 — 全局 min_sell/max_buy 即约束边界,
    // 与原"扫全部订单取最严格价"等价, 消除锁内 O(n) 线性扫描).
    {
        SpinLockGuard lock(_mm_orders_spin);

        // Check leg1
        if (leg1_is_buy) {
            auto it = _mm_min_sell.find(signal.leg1_code);
            if (it != _mm_min_sell.end() && it->second > 0 && it->second <= leg1_price) {
                leg1_price = is_fak ? (it->second + leg1_tick_size) : (it->second - leg1_tick_size);
                price_adjusted = true;
                WTSLogger::warn("Self-trade risk on {} BUY, {} price from {} to {}",
                                signal.leg1_code,
                                is_fak ? "pay-through" : "adjusted",
                                orig_leg1_price,
                                leg1_price);
            }
        } else {
            auto it = _mm_max_buy.find(signal.leg1_code);
            if (it != _mm_max_buy.end() && it->second > 0 && it->second >= leg1_price) {
                leg1_price = is_fak ? (it->second - leg1_tick_size) : (it->second + leg1_tick_size);
                price_adjusted = true;
                WTSLogger::warn("Self-trade risk on {} SELL, {} price from {} to {}",
                                signal.leg1_code,
                                is_fak ? "pay-through" : "adjusted",
                                orig_leg1_price,
                                leg1_price);
            }
        }

        // Check leg2 (same logic)
        if (leg2_is_buy) {
            auto it = _mm_min_sell.find(signal.leg2_code);
            if (it != _mm_min_sell.end() && it->second > 0 && it->second <= leg2_price) {
                leg2_price = is_fak ? (it->second + leg2_tick_size) : (it->second - leg2_tick_size);
                price_adjusted = true;
                WTSLogger::warn("Self-trade risk on {} BUY, {} price from {} to {}",
                                signal.leg2_code,
                                is_fak ? "pay-through" : "adjusted",
                                orig_leg2_price,
                                leg2_price);
            }
        } else {
            auto it = _mm_max_buy.find(signal.leg2_code);
            if (it != _mm_max_buy.end() && it->second > 0 && it->second >= leg2_price) {
                leg2_price = is_fak ? (it->second - leg2_tick_size) : (it->second + leg2_tick_size);
                price_adjusted = true;
                WTSLogger::warn("Self-trade risk on {} SELL, {} price from {} to {}",
                                signal.leg2_code,
                                is_fak ? "pay-through" : "adjusted",
                                orig_leg2_price,
                                leg2_price);
            }
        }
    }

    // If price was adjusted, recalculate profit and check threshold
    if (price_adjusted && minProfitThreshold() > 0) {
        // Calculate spread impact from price adjustment
        // For LONG_SPREAD: buy leg1, sell leg2
        //   Profit change = (leg2_price - orig_leg2) - (leg1_price - orig_leg1)
        // For SHORT_SPREAD: sell leg1, buy leg2
        //   Profit change = (leg1_price - orig_leg1) - (leg2_price - orig_leg2)
        // V8-A1: 原短价差分支第二项为 + 号 (两腿损失互抵成差值 b-a 而非 -(a+b)),
        // 真实损失超阈的止损/平仓单被放行, 净有利单可能被误拒; 注释公式同步修正

        double price_impact_leg1 = leg1_price - orig_leg1_price;
        double price_impact_leg2 = leg2_price - orig_leg2_price;

        // Spread impact (negative means profit reduced)
        double spread_impact = 0;
        if (leg1_is_buy) {
            // Long spread: paying more for leg1 (bad), getting less for leg2 (bad)
            spread_impact = -(price_impact_leg1) - (leg2_is_buy ? price_impact_leg2 : -price_impact_leg2);
        } else {
            // Short spread: getting less for leg1 (bad), paying more for leg2 (bad)
            spread_impact = price_impact_leg1 - (leg2_is_buy ? price_impact_leg2 : -price_impact_leg2);
        }

        // Convert to ticks (using average tick size)
        double avg_tick_size = (leg1_tick_size + leg2_tick_size) / 2.0;
        double spread_impact_ticks = spread_impact / avg_tick_size;

        // If spread impact exceeds minimum profit threshold, reject signal
        if (-spread_impact_ticks > minProfitThreshold()) {
            WTSLogger::warn("Arb signal REJECTED: price adjustment would cost {:.2f} ticks > threshold {:.2f}",
                            -spread_impact_ticks,
                            minProfitThreshold());
            _arb_manager->onArbSignalDropped(signal.pair_id, is_close_signal(signal.type)); // 释放 B-3 in_flight (V8-A3: 按通道)
            return;
        }

        WTSLogger::info("Arb signal adjusted: spread impact = {:.2f} ticks", spread_impact_ticks);
    }

    // Create order requests
    uint32_t req_id = _next_request_id.fetch_add(2, std::memory_order_relaxed);

    // C0: is_close/order_flag 已前移到自成交改价块之前 (V10-P2-9, FAK 越价语义)

    // Leg 1 order
    ArbOrderRequest order1;
    order1.pair_id = signal.pair_id;
    order1.code = signal.leg1_code;
    order1.is_buy = leg1_is_buy;
    order1.price = leg1_price;
    order1.qty = leg1_qty;
    order1.timestamp = signal.timestamp;
    order1.request_id = req_id;
    order1.order_flag = order_flag;
    order1.is_close = is_close;

    // Leg 2 order
    ArbOrderRequest order2;
    order2.pair_id = signal.pair_id;
    order2.code = signal.leg2_code;
    order2.is_buy = leg2_is_buy;
    order2.price = leg2_price;
    order2.qty = leg2_qty;
    order2.timestamp = signal.timestamp;
    order2.request_id = req_id + 1; // 同一对两腿使用连续ID
    order2.order_flag = order_flag;
    order2.is_close = is_close;

    // B-1: 两腿统一盖入队单调时钟戳（同一时钟源、同一时刻），供 bridge 队列驻留年龄门禁判定
    const uint64_t enq_ms = orderAgeNowMs();
    order1.enqueue_ms = enq_ms;
    order2.enqueue_ms = enq_ms;

    // 原子提交：先检查队列是否有足够空间放两腿
    const size_t needed_slots = 2;
    const size_t available = _order_queue->capacity() - _order_queue->size();

    if (available < needed_slots) {
        WTSLogger::warn("AsyncArb signal DROPPED: order queue full "
                        "(need={}, avail={}), pair={}",
                        needed_slots,
                        available,
                        signal.pair_id);
        _arb_manager->onArbSignalDropped(signal.pair_id, is_close_signal(signal.type)); // 释放 B-3 in_flight (V8-A3: 按通道)
        return;                                           // 两腿都不提交，避免单腿风险
    }

    // 先push第一腿
    bool push1 = _order_queue->tryPush(order1);
    if (!push1) {
        WTSLogger::error("AsyncArb: leg1 push failed after pre-check! pair={}", signal.pair_id);
        _arb_manager->onArbSignalDropped(signal.pair_id, is_close_signal(signal.type)); // 释放 B-3 in_flight (V8-A3: 按通道)
        return;                                           // 第一腿失败，不提交第二腿
    }

    // 再push第二腿
    bool push2 = _order_queue->tryPush(order2);
    if (!push2) {
        // 极端情况：预检通过但第二腿push失败
        // 第一腿已在队列中无法撤回，记录严重告警
        WTSLogger::error("AsyncArb CRITICAL: leg2 push failed after leg1 "
                         "succeeded! pair={}, leg1_req_id={}",
                         signal.pair_id,
                         req_id);

        // 记录单腿敞口，供processPendingOrders检测并自动对冲
        // Arb线程push到_from_arb队列(SPSC安全)，主线程pop
        // 传入delta_ratio=0(arb线程无法获取portfolio delta，主线程回调时补充)
        if (!_orphan_legs_from_arb.tryPush({signal.pair_id,
                                            req_id,
                                            signal.leg1_code,
                                            signal.leg2_code,
                                            leg1_is_buy,
                                            leg1_qty,
                                            leg1_price,
                                            arbNowUs(_replay_now_us),
                                            0.0,
                                            leg2_qty})) { // V8-A2: 对冲量=计划 leg2 量 (含 ratio)
            WTSLogger::error("AsyncArb CRITICAL: orphan queue FULL (64), "
                             "leg1 exposed! pair={}, leg1={}",
                             signal.pair_id,
                             signal.leg1_code);
            _arb_manager->onArbSignalDropped(signal.pair_id, is_close_signal(signal.type)); // V8-A3: 按通道
        } else {
            WTSLogger::warn("AsyncArb: orphan leg recorded for auto-hedge, "
                            "pair={}, leg1={}",
                            signal.pair_id,
                            signal.leg1_code);
        }
    }

    WTSLogger::debug("{}", formatAsyncArbSignalLog(signal.pair_id,
                                                   leg1_is_buy, signal.leg1_code, leg1_qty, leg1_price,
                                                   leg2_is_buy, signal.leg2_code, leg2_qty, leg2_price));
}

std::string AsyncArbitrageExecutor::formatAsyncArbSignalLog(const std::string& pair_id,
                                                             bool leg1_is_buy, const std::string& leg1_code,
                                                             double leg1_qty, double leg1_price,
                                                             bool leg2_is_buy, const std::string& leg2_code,
                                                             double leg2_qty, double leg2_price)
{
    // 9 标签占位 ↔ 9 实参严格同序: side/code 分离, qty/price 各自对位
    return fmt::format("AsyncArb signal: pair={} side1={} leg1={} qty1={} price1={} side2={} leg2={} qty2={} price2={}",
                       pair_id,
                       leg1_is_buy ? "BUY" : "SELL", leg1_code, leg1_qty, leg1_price,
                       leg2_is_buy ? "BUY" : "SELL", leg2_code, leg2_qty, leg2_price);
}

std::string AsyncArbitrageExecutor::formatOrphanLegLog(const char* tag, const OrphanLeg& leg,
                                                       int64_t age_ms, uint64_t limit_ms)
{
    // 10 标签占位 ↔ 10 实参严格同序: 显式 hedge_leg2 输出真实对冲合约 leg2_code (旧版被 fmt 丢弃)
    return fmt::format("OrphanLeg {}: pair={} side={} leg1={} qty={} price={} age_ms={} limit_ms={} ratio={} hedge_leg2={}",
                       tag ? tag : "?", leg.pair_id,
                       leg.leg1_is_buy ? "BUY" : "SELL", leg.leg1_code, leg.leg1_qty, leg.leg1_price,
                       age_ms, limit_ms, leg.delta_ratio, leg.leg2_code);
}

//==============================================================================
// Orphan Leg Auto-Hedge
//==============================================================================

size_t AsyncArbitrageExecutor::processOrphanLegs(OrphanHedgeCallback callback,
                                                 uint64_t timeout_ms,
                                                 uint64_t force_ms,
                                                 double current_delta_ratio)
{
    size_t processed = 0;
    uint64_t now = arbNowUs(_replay_now_us); // V8-R4/A5: replay µs

    // Dual-queue SPSC-safe design:
    // 1. Pop all new orphan legs from arb thread (SPSC queue)
    // 2. Merge with existing deferred legs
    // 3. Process all: hedge if timeout, defer if not
    // This avoids the old bug where main thread tryPush back into SPSC queue
    // violated single-consumer invariant.

    OrphanLeg orphan;
    while (_orphan_legs_from_arb.tryPop(orphan)) {
        // arb线程无法获取portfolio delta，主线程传入current_delta_ratio
        if (orphan.delta_ratio == 0.0 && current_delta_ratio > 0.0) {
            orphan.delta_ratio = current_delta_ratio;
        }
        _orphan_legs_deferred.push_back(std::move(orphan));
    }

    // Process all deferred legs
    std::vector<OrphanLeg> still_deferred;
    // V8-A2: 对冲失败有限重试 — 旧实现 fire-and-forget (拒绝/限流/无盘口价
    // 仅日志, leg 一次性移出 deferred, 裸腿仅剩超时兜底)。现回调返回受理状态,
    // 失败保留重试 (500ms 节流, 3 次上限后 error 放弃, 残余敞口交对账)。
    constexpr uint32_t MAX_HEDGE_RETRY = 3;
    constexpr uint64_t RETRY_INTERVAL_US = 500000; // 500ms
    auto tryHedge = [&](OrphanLeg& leg, bool urgent) -> bool {
        if (leg.last_attempt != 0 && now > leg.last_attempt && now - leg.last_attempt < RETRY_INTERVAL_US) {
            still_deferred.push_back(std::move(leg)); // 节流中, 本轮不尝试
            return false;
        }
        leg.last_attempt = now;
        // 对冲量 = 计划 leg2 量 (含 ratio), 价格由回调方取 leg2 盘口快照
        double hedge_qty = leg.hedge_qty > 0 ? leg.hedge_qty : leg.leg1_qty;
        if (callback(leg.pair_id, leg.leg2_code, !leg.leg1_is_buy, hedge_qty, urgent))
            return true;
        leg.retry_count++;
        if (leg.retry_count > MAX_HEDGE_RETRY) {
            WTSLogger::error("OrphanLeg hedge GIVEUP: pair={}, leg2={}, retries exceeded ({}), "
                             "residual exposure left to reconciliation",
                             leg.pair_id,
                             leg.leg2_code,
                             leg.retry_count);
            return true; // 丢弃 (有界放弃), 调用方视为已处理
        }
        WTSLogger::warn("OrphanLeg hedge RETRY {}/{}: pair={}, leg2={}",
                        leg.retry_count,
                        MAX_HEDGE_RETRY,
                        leg.pair_id,
                        leg.leg2_code);
        still_deferred.push_back(std::move(leg));
        return false;
    };
    for (auto& leg : _orphan_legs_deferred) {
        int64_t age_ms = (now > leg.timestamp) ? static_cast<int64_t>((now - leg.timestamp) / 1000) : 0;

        // 根据delta_ratio动态调整超时
        // delta_ratio越高(接近或超过max_delta)，超时越短，对冲越积极
        // delta_ratio=0: 无delta限制，使用原始超时
        // delta_ratio>=1.0: 已超delta限制，立即强制对冲
        uint64_t effective_timeout = timeout_ms;
        uint64_t effective_force = force_ms;
        if (leg.delta_ratio > 0) {
            if (leg.delta_ratio >= 1.0) {
                // 已超delta限制: 立即强制对冲
                effective_timeout = 0;
                effective_force = 0;
            } else {
                // delta_ratio在(0,1): 线性缩短超时
                // ratio=0.5时timeout减半, ratio=0.8时timeout只剩20%
                double shrink = 1.0 - leg.delta_ratio;
                effective_timeout = static_cast<uint64_t>(timeout_ms * shrink);
                effective_force = static_cast<uint64_t>(force_ms * shrink);
                // 最低保证1秒grace period
                if (effective_timeout < 1000)
                    effective_timeout = 1000;
                if (effective_force < 2000)
                    effective_force = 2000;
            }
        }

        if (age_ms >= static_cast<int64_t>(effective_force)) {
            // Level 3: 超过force_ms → 强制市价对冲（最紧急）
            WTSLogger::error("{}", formatOrphanLegLog("URGENT", leg, age_ms, effective_force));

            if (tryHedge(leg, /*urgent=*/true))
                ++processed;
        } else if (age_ms >= static_cast<int64_t>(effective_timeout)) {
            // Level 2: 超过timeout_ms → 对手价对冲（积极减仓）
            WTSLogger::warn("{}", formatOrphanLegLog("HEDGE", leg, age_ms, effective_timeout));

            if (tryHedge(leg, /*urgent=*/false))
                ++processed;
        } else {
            // Level 1: 未超时 → 保留等待（给leg2重试机会）
            WTSLogger::debug("{}", formatOrphanLegLog("DEFERRED", leg, age_ms, effective_timeout));
            still_deferred.push_back(std::move(leg));
        }
    }

    // Swap: keep only still-deferred legs for next call
    _orphan_legs_deferred = std::move(still_deferred);

    return processed;
}

} // namespace futu
