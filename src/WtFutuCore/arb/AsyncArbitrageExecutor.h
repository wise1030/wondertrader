/*!
 * \file AsyncArbitrageExecutor.h
 * \brief Asynchronous Arbitrage Execution Engine
 *
 * Runs arbitrage logic in a separate thread to minimize impact on
 * market-making latency. Uses lock-free queues for communication.
 *
 * Architecture:
 *   Main Thread (Quoting):
 *     1. on_tick() → Push tick data to queue (~50ns)
 *     2. on_tick() → Check order request queue and execute
 *
 *   Arb Thread:
 *     1. Process tick data, update spread calculators
 *     2. Generate signals, perform self-trade check
 *     3. Push order requests to result queue
 *
 * Part of WtFutuCore - Futures High-Frequency Market Making Engine
 */
#pragma once

#include "infra/LockFreeQueue.hpp"
#include "arb/SpreadArbitrageTypes.h"
#include "order/SelfTradePrevention.h"
#include "../../Includes/FasterDefs.h"
#include "infra/SpinLockGuard.h"
#include "infra/FutuTime.h"

#include <thread>
#include <atomic>
#include <mutex>               // F-core P0-A: 事件驱动等待
#include <condition_variable>  // F-core P0-A
#include <functional>
#include <memory>
#include <cstring>
#include <string>
#include <type_traits>
#include "../../Share/fmtlib.h"

NS_WTP_BEGIN
class IUftStraCtx;
NS_WTP_END

namespace futu
{

//==============================================================================
// A5: FixedString24 - trivially copyable string wrapper for SPSC queue payloads.
// Eliminates per-tick std::string construct/destruct in LockFreeQueue push/pop.
// Provides c_str()/empty()/operator=(string)/operator std::string() so all
// existing call sites work unchanged. FMT_FORMAT_AS registered below for fmt.
//==============================================================================
struct FixedString24
{
    char data[24];

    FixedString24() { data[0] = '\0'; }
    FixedString24(const std::string& s) { *this = s; }

    FixedString24& operator=(const std::string& s)
    {
        size_t n = s.size() < 23 ? s.size() : 23;
        std::memcpy(data, s.data(), n);
        data[n] = '\0';
        return *this;
    }

    operator std::string() const { return std::string(data); }
    const char* c_str() const { return data; }
    bool empty() const { return data[0] == '\0'; }
};
static_assert(std::is_trivially_copyable_v<FixedString24>, "FixedString24 must be trivially copyable");

class SpreadArbitrageManager;

//==============================================================================
// Tick Data for Arb Thread
//==============================================================================

struct ArbTickData
{
    FixedString24 code;  ///< A5: trivially copyable (was std::string)
    double price;
    uint64_t timestamp;
    double bid;  ///< 方案 B §20: 跨腿 mid 计算原料（0=调用方未提供, 消费方回退 last）
    double ask;
    uint32_t wall_hms = 0;   ///< ctx 墙钟 HHMMSS（bridge 注入, 0=未提供）
    uint32_t wall_date = 0;  ///< ctx 墙钟 yyyymmdd

    // V8-A1: multiplier 字段删除 (死参数 — bridge 恒传 1.0, 乘数由 pair 配置装配)
    ArbTickData() : price(0), timestamp(0), bid(0), ask(0) {}
    ArbTickData(const std::string& c, double p, uint64_t t, double b = 0, double a = 0,
                uint32_t hms = 0, uint32_t date = 0)
        : code(c), price(p), timestamp(t), bid(b), ask(a), wall_hms(hms), wall_date(date)
    {}
};
static_assert(std::is_trivially_copyable_v<ArbTickData>, "ArbTickData must be trivially copyable for SPSC queue");

//==============================================================================
// Order Request from Arb Thread
//==============================================================================

struct ArbOrderRequest
{
    FixedString24 pair_id; ///< A5: trivially copyable (was std::string)
    FixedString24 code;    ///< A5: trivially copyable (was std::string)
    bool is_buy;         ///< Direction
    double price;        ///< Order price
    double qty;          ///< Order quantity
    uint64_t timestamp;  ///< Request timestamp
    uint32_t request_id; ///< Unique request ID
    int order_flag;      ///< OrderFlag: 0=GFD 1=FAK 2=FOK (C0 execution_policy)
    bool is_close;       ///< 平仓单标记 (B3 主线程精判 + 对手价替换用)
    uint64_t enqueue_ms; ///< B-1: 入队单调时钟 ms (orderAgeNowMs 域, 队列驻留年龄门禁专用; 与 timestamp 业务时间解耦)

    ArbOrderRequest() : is_buy(true), price(0), qty(0), timestamp(0), request_id(0), order_flag(0), is_close(false),
                        enqueue_ms(0) {}
};
static_assert(std::is_trivially_copyable_v<ArbOrderRequest>, "ArbOrderRequest must be trivially copyable for SPSC queue");

//==============================================================================
// Position Sync Data
//==============================================================================

struct ArbPositionSync
{
    std::string pair_id;
    std::string code;
    double position; ///< Position after trade
    double unrealized_pnl;
    uint64_t timestamp;
};

//==============================================================================
// Async Arbitrage Executor Configuration
//==============================================================================

struct AsyncArbConfig
{
    /// F-core P0-A(2026-09-18): 空闲等待模式
    ///   EVENT(0, 默认) = 条件变量事件驱动 —— 空闲近零 CPU
    ///   SPIN(1)        = 旧自适应自旋 (1000×pause + 1000×sched_yield + 50us sleep)
    ///                    实测该环占满 1 核且 80% 为内核态 (sched_yield 约 2 万次/秒)
    enum WaitMode : uint32_t
    {
        WAIT_EVENT = 0,
        WAIT_SPIN = 1
    };

    uint32_t tick_queue_size;        ///< Tick queue size (power of 2)
    uint32_t order_queue_size;       ///< Order queue size (power of 2)
    uint32_t signal_interval_us;     ///< Signal generation interval (microseconds)
    uint32_t max_wait_us;            ///< Max wait time for condition variable (microseconds)
    uint32_t ticks_per_signal;       ///< Generate signal every N ticks
    uint32_t wait_mode;              ///< F-core P0-A: 0=EVENT(默认) 1=SPIN(旧行为)
    std::atomic<bool> enabled{true}; ///< atomic — arb线程读, 主线程写(setConfig)

    AsyncArbConfig()
        : tick_queue_size(1024), order_queue_size(256), signal_interval_us(5000) // 5ms 信号检查间隔
          ,
          max_wait_us(10000) // 10ms 最大等待
          ,
          ticks_per_signal(5) // 每5个tick检查一次信号
          ,
          wait_mode(WAIT_EVENT) // F-core P0-A: 默认事件驱动
    {}

    // copy/move需特殊处理atomic字段
    AsyncArbConfig(const AsyncArbConfig& other)
        : tick_queue_size(other.tick_queue_size), order_queue_size(other.order_queue_size),
          signal_interval_us(other.signal_interval_us), max_wait_us(other.max_wait_us),
          ticks_per_signal(other.ticks_per_signal), wait_mode(other.wait_mode),
          enabled(other.enabled.load())
    {}

    AsyncArbConfig& operator=(const AsyncArbConfig& other)
    {
        tick_queue_size = other.tick_queue_size;
        order_queue_size = other.order_queue_size;
        signal_interval_us = other.signal_interval_us;
        max_wait_us = other.max_wait_us;
        ticks_per_signal = other.ticks_per_signal;
        wait_mode = other.wait_mode;
        enabled.store(other.enabled.load());
        return *this;
    }
};

//==============================================================================
// Async Arbitrage Executor
//==============================================================================

class AsyncArbitrageExecutor
{
public:
    using OrderCallback = std::function<void(const ArbOrderRequest&)>;

    AsyncArbitrageExecutor();
    ~AsyncArbitrageExecutor();

    // Non-copyable
    AsyncArbitrageExecutor(const AsyncArbitrageExecutor&) = delete;
    AsyncArbitrageExecutor& operator=(const AsyncArbitrageExecutor&) = delete;

    //==========================================================================
    // Configuration
    //==========================================================================

    void setConfig(const AsyncArbConfig& config) { _config = config; }
    const AsyncArbConfig& getConfig() const { return _config; }

    /// V8-R4/A5: replay 时钟注入 (策略每 tick 调用, _exchange_time_ms×1000) --
    /// 回测墙钟与模拟时间 1:N 漂移, TIMEOUT_EXIT/maxDivergenceTime/orphan 超时
    /// 用墙钟在回测中永不触发; live 时 replay=交易所时间语义不变
    void setReplayNowUs(uint64_t us) { _replay_now_us.store(us, std::memory_order_relaxed); }

    /// 直接开关套利 (避免 getConfig→改副本→setConfig 的整 struct atomic 拷贝).
    /// 用于 channel_lost 停套利 / channel_ready 恢复等高频联动.
    void setEnabled(bool enabled) { _config.enabled.store(enabled, std::memory_order_release); }
    bool isEnabled() const { return _config.enabled.load(std::memory_order_acquire); }

    void setArbitrageManager(SpreadArbitrageManager* manager) { _arb_manager = manager; }
    void setSelfTradePrevention(SelfTradePrevention* stp) { _stp = stp; }

    //==========================================================================
    // Scheme B-3: Order → Pair Tagging
    //
    // When the main thread submits an arb order via OrderRouter, it tags the
    // returned localid(s) with the pair_id here. on_trade then calls
    // consumePairTag(localid) to identify arb fills and route them to
    // SpreadArbMgr::onArbOrderFilled for in-flight tracking.
    //
    // Both methods are called from the MAIN thread only (processPendingOrders
    // callback and on_trade). No cross-thread access — no lock needed.
    //==========================================================================

    /// Tag a localid as belonging to a spread pair (called after OrderRouter submit).
    /// Multiple localids can map to the same pair_id (e.g. close-today + open-yesterday).
    void tagOrderPair(uint32_t localid, const std::string& pair_id);

    /// On fill, look up which pair this localid belongs to.
    /// Returns true if it is an arb order; writes pair_id to out_pair_id.
    /// Tag is RETAINED (not consumed) — supports partial fills.
    /// Cleanup happens on order finalize (full fill / cancel), see onOrderFinalized.
    bool consumePairTag(uint32_t localid, std::string& out_pair_id) const;

    /// Erase the tag (called when order is terminal: fully filled or cancelled).
    void onOrderFinalized(uint32_t localid);

    //==========================================================================
    // Callbacks
    //==========================================================================


    //==========================================================================
    // Control
    //==========================================================================

    /// Start the arb thread
    void start();

    /// Stop the arb thread
    void stop();

    /// Check if running
    bool isRunning() const { return _running.load(std::memory_order_acquire); }

    //==========================================================================
    // Main Thread Interface
    //==========================================================================

    /// Push tick data (called from main thread, non-blocking)
    bool pushTick(const std::string& code, double price, uint64_t timestamp, double bid = 0, double ask = 0,
                  uint32_t wall_hms = 0, uint32_t wall_date = 0);

    /// 非虚公开辅助 (装配/测试接缝): 向主线程待执行订单队列投递一条 ArbOrderRequest
    /// B-1: 入队时统一盖单调年龄时钟戳，与 bridge 侧年龄比较严格同一时钟源
    bool enqueueOrderRequest(ArbOrderRequest req)
    {
        req.enqueue_ms = orderAgeNowMs();
        return _order_queue->tryPush(req);
    }

    /// B-1: 队列驻留年龄时钟（默认 CLOCK_MONOTONIC steadyNowMs，不受 NTP 回拨与回测 replay 跳变影响）。
    /// 生产者写 enqueue_ms 与 ArbExecutionBridge 年龄门比较均调用本方法，严格同域。
    uint64_t orderAgeNowMs() const
    {
        if (_order_age_clock_for_test)
            return _order_age_clock_for_test();
        return steadyNowMs();
    }
    /// 测试专用：注入可控单调时钟（须在单线程测试环境于 enqueue 前设置）。
    void setOrderAgeClockForTest(std::function<uint64_t()> fn) { _order_age_clock_for_test = std::move(fn); }

    /// Get pending orders (called from main thread)
    /// @param callback Function to call for each order
    /// @return Number of orders processed
    size_t processPendingOrders(OrderCallback callback);

    /// Update MM orders for self-trade prevention
    void updateMMOrders(const std::string& code,
                        const std::vector<ActiveOrder>& buy_orders,
                        const std::vector<ActiveOrder>& sell_orders);

    /// Update tick size for a contract (for self-trade price adjustment)
    void updateTickSize(const std::string& code, double tickSize);

    /// Set minimum profit threshold for arbitrage (reject if below)
    void setMinProfitThreshold(double threshold) { _min_profit_threshold.store(threshold, std::memory_order_relaxed); }

    /// F-core P1-4 阶段 2(2026-09-19): 单一来源读取 —— 利润门槛的权威是
    ///   spread_arbitrage.yaml (`SpreadArbitrageManager::_config.min_profit_threshold_ticks`)。
    ///   此前 assembly 期把值拷贝进本类原子成员, 形成第二份状态 (manager 侧变更不会传导)。
    ///   现在改为优先实时读 manager (getConfig 返回 const 引用, 无锁无拷贝);
    ///   manager 未接线时回退到 assembly 注入值 (保持既有行为与单测可用性)。
    /// 实现放 .cpp (此处 SpreadArbitrageManager 仅有前向声明)
    double minProfitThreshold() const;

    //==========================================================================
    // Orphan Leg Auto-Hedge (Main Thread Interface)
    //==========================================================================

    //==========================================================================
    // Orphan leg tracking for auto-hedge (dual-queue for SPSC safety)
    //==========================================================================
    struct OrphanLeg
    {
        std::string pair_id;
        uint32_t leg1_req_id;
        std::string leg1_code;
        std::string leg2_code;
        bool leg1_is_buy;
        double leg1_qty;
        double leg1_price;
        uint64_t timestamp; ///< V8-R4/A5: replay 时钟 µs (墙钟仅首帧前兜底)
        // delta_ratio用于动态调整对冲超时
        // = abs(current_delta / max_delta), 0表示无delta限制
        double delta_ratio = 0.0;
        // V8-A2: 对冲目标量 = 计划 leg2 量 (已含 leg ratio; 旧口径恒 leg1_qty,
        // ratio!=1 时对冲错量); 0 = 未设置, 回落 leg1_qty
        double hedge_qty = 0.0;
        // V8-A2: 对冲失败重试簿记 (旧实现 fire-and-forget, 拒绝/限流仅日志)
        uint32_t retry_count = 0;
        uint64_t last_attempt = 0; ///< replay µs, 0=未尝试过
    };

    /// C3-03: 显式标签日志格式化纯函数 (生产 WTSLogger 与单测共用同一实现, 杜绝占位/实参错位)
    static std::string formatAsyncArbSignalLog(const std::string& pair_id,
                                              bool leg1_is_buy, const std::string& leg1_code,
                                              double leg1_qty, double leg1_price,
                                              bool leg2_is_buy, const std::string& leg2_code,
                                              double leg2_qty, double leg2_price);
    static std::string formatOrphanLegLog(const char* tag, const OrphanLeg& leg, int64_t age_ms, uint64_t limit_ms);

    /// Callback for orphan leg hedge orders
    /// @param code     Contract code to hedge (leg2_code)
    /// @param is_buy   Hedge direction (opposite of leg1)
    /// @param qty      Hedge quantity (计划 leg2 量, 已含 ratio)
    /// @param urgent   True if timeout exceeded → force market order
    /// @return V8-A2: true=对冲单已受理; false=拒绝/限流/无盘口价 → 调用方
    ///         保留 leg 有限重试。定价权全部在回调方 (leg2 盘口快照),
    ///         不再接受 executor 的 leg1 价兜底。
    // 19.30-A1: 回调增 pair_id — 桥侧登记对冲单进成交核验簿记
    // (_arb_hedge_on_fill), 受理≠成交(FAK 零成交曾致残腿簿记漂移)
    using OrphanHedgeCallback =
        std::function<bool(const std::string& pair_id, const std::string& code, bool is_buy, double qty, bool urgent)>;

    /// Process orphan legs and generate hedge orders (called from main thread)
    /// @param callback  Called for each orphan leg that needs hedging
    /// @param timeout_ms  Grace period before forcing aggressive hedge (default 5000ms)
    /// @param force_ms   Force market-order deadline (default 30000ms)
    /// @param current_delta_ratio  Current portfolio delta ratio (abs(delta)/max_delta), 0=no limit
    /// @return Number of orphan legs processed
    size_t processOrphanLegs(OrphanHedgeCallback callback,
                             uint64_t timeout_ms = 5000,
                             uint64_t force_ms = 30000,
                             double current_delta_ratio = 0.0);

    /// 登记孤儿腿 (arb 线程 → 主线程 SPSC 队列入口)。
    /// executeSignal 腿 2 push 失败路径与测试共用。
    bool enqueueOrphanLeg(const OrphanLeg& leg) { return _orphan_legs_from_arb.tryPush(leg); }

    /// deferred 孤儿腿数量 (V8-A2 重试逻辑的测试/诊断钩子)
    size_t orphanLegsDeferredCount() const { return _orphan_legs_deferred.size(); }

    //==========================================================================
    // Statistics
    //==========================================================================

    size_t ticksQueued() const { return _tick_queue->size(); }
    size_t ordersPending() const { return _order_queue->size(); }
    uint64_t signalsGenerated() const { return _signals_generated.load(); }
    uint64_t ordersExecuted() const { return _orders_executed.load(); }

private:
    std::atomic<uint64_t> _replay_now_us{0}; ///< V8-R4/A5: 0=未注入(首帧前), 兜底墙钟
    std::function<uint64_t()> _order_age_clock_for_test; ///< B-1: 单测注入年龄时钟（默认空=steadyNowMs）
    //==========================================================================
    // Arb Thread
    //==========================================================================

    void arbThreadFunc();
    void processTick(const ArbTickData& tick);
    void processSignals(uint64_t current_time);
    void executeSignal(const SpreadSignal& signal);

    //==========================================================================
    // Configuration
    //==========================================================================

    AsyncArbConfig _config;

    //==========================================================================
    // Components
    //==========================================================================

    SpreadArbitrageManager* _arb_manager;
    SelfTradePrevention* _stp;

    //==========================================================================
    // Queues
    //==========================================================================

    // Tick data queue (main thread → arb thread)
    using TickQueue = LockFreeQueue<ArbTickData, 1024>;
    std::unique_ptr<TickQueue> _tick_queue;

    // Order request queue (arb thread → main thread)
    using OrderQueue = LockFreeQueue<ArbOrderRequest, 256>;
    std::unique_ptr<OrderQueue> _order_queue;


    // Queue from arb thread → main thread (SPSC: arb pushes, main pops)
    // 人工核对 LockFreeQueue.hpp (位于 src/WtFutuCore/, 非本组独占清单故不改该头):
    //   tryPush placement new 构造, tryPop move 赋值后显式 ~T() 析构, 队列析构 drain tryPop 配对释放,
    //   含 std::string 的 OrphanLeg 生命周期配对正确; -Wstringop-overflow 为 GCC 对 char 数组下标偏移的告警。
    LockFreeQueue<OrphanLeg, 64> _orphan_legs_from_arb;

    // Deferred legs (main-thread-only, no contention)
    std::vector<OrphanLeg> _orphan_legs_deferred;

    //==========================================================================
    // Thread
    //==========================================================================

    std::thread _arb_thread;
    std::atomic<bool> _running;
    std::atomic<bool> _stop_requested;

    // Flag for tick notification
    std::atomic<bool> _tick_available;

    // F-core P0-A(2026-09-18): 事件驱动等待原语 (wait_mode=EVENT 时使用)
    //   与 _tick_available 配合: 置位后 notify_one() 唤醒 arb 线程;
    //   谓词仍以 _tick_available/_stop_requested 为准 (避免丢唤醒)。
    std::mutex _wait_mtx;
    std::condition_variable _wait_cv;
    std::atomic<bool> _waiting{false}; ///< 消费者是否正进入/处于条件变量等待 (pushTick 按需 notify 门控)

    //==========================================================================
    // State (for arb thread)
    //==========================================================================

    // MM order state copy for self-trade check (using atomic_flag as spinlock)
    // alignas(64)+填充: 主线程写快照 / arb线程读 高频争用, 隔离缓存行防 false sharing
    alignas(64) std::atomic_flag _mm_orders_spin = ATOMIC_FLAG_INIT;
    char _mm_orders_spin_pad[64]{};
    // P7: 自成交检查只需全局 最高买价/最低卖价 标量 (arb买→min_sell, arb卖→max_buy,
    // 与按 arb_price 过滤等价: 全局 min/max 即为约束边界). updateMMOrders 预计算,
    // executeSignal O(1) 读取, 消除原 O(n) vector 拷贝(锁内) + O(n) 线性扫描(锁内).
    wtp::wt_hashmap<std::string, double> _mm_max_buy;  ///< code → 最高 MM 买价 (0=无)
    wtp::wt_hashmap<std::string, double> _mm_min_sell; ///< code → 最低 MM 卖价 (0=无)

    // Tick sizes for price adjustment (using atomic_flag as spinlock)
    alignas(64) std::atomic_flag _tick_size_spin = ATOMIC_FLAG_INIT;
    char _tick_size_spin_pad[64]{};
    wtp::wt_hashmap<std::string, double> _tick_sizes;
    std::atomic<uint64_t> _last_ticksize_drop_ms{0}; ///< H2: tick_size 缺失丢信号限频告警戳
    std::atomic<double> _min_profit_threshold{0.0}; // Minimum profit threshold in ticks (主线程写, arb线程读)

    // Tick counter for signal generation
    std::atomic<uint32_t> _tick_count;

    // Last signal time
    uint64_t _last_signal_time;
    std::atomic<uint32_t> _next_request_id;

    //==========================================================================
    // Statistics
    //==========================================================================

    std::atomic<uint64_t> _signals_generated;
    std::atomic<uint64_t> _orders_executed;

    //==========================================================================
    // Callbacks
    //==========================================================================


    //==========================================================================
    // Scheme B-3: Order → Pair Tagging Map
    //
    // localid → pair_id. Main thread only (no lock).
    // Lifetime: written in tagOrderPair (after OrderRouter submit),
    //   read in consumePairTag (in on_trade), erased in onOrderFinalized.
    //==========================================================================
    wtp::wt_hashmap<uint32_t, std::string> _oid_to_pair;
    // V8-R6 收官审计: P0-3 时代"main-thread-only 无需锁"的注释与事实不符 ——
    // tagOrderPair 写于 MdSpi(bridge.onTick), consumePairTag/onOrderFinalized
    // 读删于 TdSpi(on_trade/on_order)。大锁时代被 _cb_mtx 掩盖; 切 none 即竞态。
    mutable RecursiveSpinLock _oid_pair_lock;
};

} // namespace futu

// A5: Register FixedString24 with fmt (converts via operator std::string)
// Must be inside namespace fmt - FMT_FORMAT_AS uses unqualified 'formatter'
namespace fmt {
FMT_FORMAT_AS(futu::FixedString24, std::string);
}  // namespace fmt
