/*!
 * \file OrderRouter.h
 * \brief Unified Order Router for non-MM order sources (Arbitrage, Hedge, Closeout)
 *
 * Design principle:
 *   - MM (market making) orders go through FutuQuoter directly → ctx API (zero overhead)
 *   - Non-MM orders (arb/hedge/closeout) go through OrderRouter for:
 *     1. Self-trade prevention against MM active orders
 *     2. Per-source rate limiting
 *     3. Priority-based routing (closeout > hedge > arb)
 *     4. Unified order tracking and audit trail
 *
 * Latency budget: < 500ns per order on hot path
 *   - RateCounter check: ~5ns (inline arithmetic)
 *   - Self-trade check: ~50-200ns (hash lookup + small vector scan)
 *   - ActiveOrderInfo record: ~100ns (pre-allocated, no heap alloc on steady state)
 *
 * Part of WtFutuCore - Futures High-Frequency Market Making Engine
 */
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>
#include "../../Includes/FasterDefs.h"
#include "infra/SpinLockGuard.h"
#include "order/OrderIdUtils.h"
#include "../../Includes/ExecuteDefs.h"
#include "order/OrderTypes.h"   // B6: Source, OrderSubmitResult (extracted)
#include "order/IOrderSink.h"     // B6: OrderRouter implements IOrderSink
#include "monitor/PerformanceMonitor.h" // 19.28: PERF 计数

NS_WTP_BEGIN
class IUftStraCtx;
NS_WTP_END

namespace futu
{

class UnifiedOrderTracker;

/// Rate counter for per-source throttling (cache-friendly, inline)
struct RateCounter
{
    uint32_t count = 0;        ///< Orders in current window
    uint64_t window_start = 0; ///< Window start timestamp (ms)
    uint32_t limit = 0;        ///< Max orders per window (0 = unlimited)
    uint32_t window_ms = 1000; ///< Window duration in ms

    __attribute__((always_inline)) inline bool check(uint64_t now_ms)
    {
        if (limit == 0)
            return true;
        // window_ms==0 防御: 不能每次检查都清零 count 导致限速桶永久不累积
        const uint32_t wms = (window_ms > 0) ? window_ms : 1000u;
        if (now_ms - window_start >= wms) {
            count = 0;
            window_start = now_ms;
        }
        return count < limit;
    }

    __attribute__((always_inline)) inline void increment() { ++count; }
};

/// Active order tracking info (lightweight, uses string_view for code)
struct ActiveOrderInfo
{
    uint32_t localid = 0;              ///< Local order ID
    std::string code;                  ///< Standard contract code (owned, for safety)
    bool is_buy = true;                ///< Buy/sell direction
    double qty = 0;                    ///< Order quantity
    double price = 0;                  ///< Order price
    Source source = Source::ARBITRAGE; ///< Order source
    uint64_t submit_ts = 0;            ///< Submit timestamp (ms)
    // Track pending cancel state to avoid counting cancelled orders as active
    // in self-trade checks. Without this, cancelAllBySource sends cancel but the order
    // remains in _active_orders until onOrderDone, so self-trade check may block new orders
    // that conflict with a cancelling (but not yet cancelled) order.
    bool pending_cancel = false;
    /// V10-P1-2b: pending_cancel 标记时刻 (replay ms) —— 供 getActiveCountBySource
    /// 的"撤单确认宽限期"计数使用 (撤单可能被静默吞掉, 撤出后短窗内单子仍假定存活).
    uint64_t pending_cancel_ts = 0;
    /// V10-R7e/P2-14: 撤单重发次数 / 升级告警已发标志 (zombie 语义)
    uint8_t cancel_retries = 0;
    bool cancel_escalated = false; ///< 仅表示「已发过升级告警」, 绝不表示放弃撤单
    /// CORE-07: 撤单节流时间戳 (与 pending_cancel_ts 同一内部时钟域)
    uint64_t last_cancel_attempt_ts = 0;  ///< 最近一次尝试发送撤单的时刻 (watchdog ≥10s 节流)
    uint64_t next_cancel_attempt_ts = 0;  ///< stra_cancel 同步 false 后的短退避门槛
    uint64_t last_escalated_alert_ts = 0; ///< 最近一次 zombie 告警时刻 (60s 告警限频)
};

/// Order submission result
/// Unified Order Router (for non-MM sources only)
///
/// Routes orders from arbitrage, hedging, and closeout sources with:
///   - Priority-based routing
///   - Per-source rate limiting
///   - Self-trade prevention against MM active orders
///
/// Thread safety: NOT thread-safe. Must be called from the main thread only
/// (same as FutuQuoter and IUftStraCtx).
class OrderRouter : public IOrderSink
{
public:
    OrderRouter();
    ~OrderRouter() = default;

    //==========================================================================
    // Configuration
    //==========================================================================

    /// Set the order tracker for MM order access (self-trade prevention)
    void setOrderTracker(UnifiedOrderTracker* tracker) { _mm_tracker = tracker; }

    /// 19.28: PERF 计数接线 (optional, may be nullptr)
    void setPerformanceMonitor(PerformanceMonitor* m) { _perf = m; }

    /// B4-07: 实际发出撤单请求成功回调 (装配接 RM recordCancelRequest, 非虚内联 setter)
    void setCancelRequestHook(std::function<void()> fn) { _cancel_req_hook = std::move(fn); }

    /// Set rate limit for a specific source
    void setRateLimit(Source src, uint32_t limit, uint32_t window_ms = 1000);

    //==========================================================================
    // Order Submission (non-MM only)
    //==========================================================================

    /// Submit a buy order (enter long) through the router
    /// @param ctx     UFT strategy context
    /// @param code    Standard contract code
    /// @param price   Order price
    /// @param qty     Order quantity
    /// @param src     Order source for priority/rate-limiting
    /// @param flag    Order flag: 0-normal, 1-fak, 2-fok
    /// @return Submit result with localids and blocking info
    OrderSubmitResult
    submitBuy(wtp::IUftStraCtx* ctx, const char* code, double price, double qty, Source src, int flag = 0) override;

    /// Submit a sell order (enter short) through the router
    OrderSubmitResult
    submitSell(wtp::IUftStraCtx* ctx, const char* code, double price, double qty, Source src, int flag = 0) override;

    /// Submit a close-long order (exit long) through the router
    OrderSubmitResult submitExitLong(
        wtp::IUftStraCtx* ctx, const char* code, double price, double qty, bool isToday, Source src, int flag = 0);

    /// Submit a close-short order (exit short) through the router
    OrderSubmitResult submitExitShort(
        wtp::IUftStraCtx* ctx, const char* code, double price, double qty, bool isToday, Source src, int flag = 0);

    /// Cancel a specific order by local ID
    void cancelOrder(wtp::IUftStraCtx* ctx, uint32_t localid);

    /// 撤单被拒(REJECTED_LIVE)时复位 router 内该单的 pending_cancel/cancel_escalated 与重试计数,
    /// 使其可被下一轮 escalateStaleCancels 立即重新撤单 (不改 tracker 槽位, 由调用方配合 tracker clearPendingCancel)。
    void resetPendingCancelForRetry(uint32_t localid);

    /// Cancel all orders from a specific source
    void cancelAllBySource(wtp::IUftStraCtx* ctx, Source src) override;

    //==========================================================================
    // A7: Per-pair cancel (套利 pair 粒度撤单)
    //==========================================================================

    /// 注册套利单 → pair 映射 (ArbExecutionBridge 在 tagOrderPair 时同步调用).
    /// 支持一个 pair 多组活跃订单 (MeanReversion 加仓场景).
    /// V10-P2-10: is_close 登记 —— cancelByPair 通道过滤的依据
    void registerPairOrder(uint32_t localid, const std::string& pair_id, bool is_close = false);

    /// 撤指定 pair 的全部活跃订单 (含历史加仓组).
    /// 替代单腿失败时的 cancelAllBySource(ARBITRAGE) — 避免误撤其它 pair 的在途单.
    /// @param channel V10-P2-10: 0=全部/1=仅 open 族/2=仅 close 族 (IOrderSink 默认 0)
    /// @return 实际发出撤单请求的数量
    size_t cancelByPair(wtp::IUftStraCtx* ctx, const std::string& pair_id, int channel = 0) override;

    //==========================================================================
    // Active order query (per-source)
    //==========================================================================

    /// Number of active (not yet finalized) orders submitted with a given source.
    /// Used by executors like CloseoutExecutor to gate "previous batch settled"
    /// without polluting the MM order tracker.
    /// Counts are maintained via recordActiveOrder / onOrderDone — only orders
    /// that went through this router are counted. Direct ctx->stra_* calls are
    /// invisible here.
    ///
    /// V10-P1-2b: @param now_ms 非 0 时启用"撤单确认宽限期"口径 —— pending_cancel
    /// 单在标记后 PENDING_CANCEL_GRACE_MS 内仍计入活跃数 (B+ 已实证引擎 doCancel
    /// 同步失败会被静默吞掉, 撤出即归零会让 closeout 结算门禁提前打开 → 代际重叠
    /// 下单); 超过宽限期视为已消失 (防撤单 ack 丢失时门禁无限卡死)。
    /// 默认 0 = 维持旧口径: pending_cancel 一律不计 (自成交检查等调用方零变化)。
    /// CORE-07 时钟域: pending_cancel_ts 使用内部时钟 (_now_ms>0 时为 _now_ms, 否则本地 epoch ms)。
    /// 查询按源未完成的活跃单数。pending_cancel 宽限期内保守计入 (默认始终启用, 防撤单 ack 延迟期代际重叠)。
    /// 宽限比较内部统一用 clockNowMsLocked() (与 pending_cancel_ts 同域: _now_ms>0 用 _now_ms, 否则本地 epoch ms);
    /// now_ms 参数仅为兼容旧签名保留, 不参与计算 (杜绝外部传 ms-of-day 或 0 造成时钟域错配/宽限失效)。
    uint32_t getActiveCountBySource(Source src, uint64_t now_ms = 0) const;

    /// 撤单确认宽限期 (ms): closeout 结算/DRAIN 门禁的 pending_cancel 计数窗口。
    static constexpr uint64_t PENDING_CANCEL_GRACE_MS = 2000;
    /// CORE-07: stra_cancel 同步返回 false 的短退避 / 超 max_retries 后持续守护间隔 / 告警限频
    static constexpr uint64_t CANCEL_FAILURE_BACKOFF_MS = 500;
    static constexpr uint64_t CANCEL_WATCHDOG_INTERVAL_MS = 10000;
    static constexpr uint64_t CANCEL_ESCALATED_ALERT_INTERVAL_MS = 60000;

    /// CORE-07: 撤单侧 B+ 化 —— pending_cancel 超宽限期未终态的条目重发撤单。
    /// 每次检查 ctx->stra_cancel 返回 bool: false 不计成功重试、不刷 pending_cancel_ts, 仅设短退避;
    /// 达到 max_retries 后不永久放弃, 进入 ≥10s 间隔降频持续守护, 告警每 60s 限频一条, 永不停止撤单。
    /// @return 本次 stra_cancel 同步返回 true 的重发笔数
    size_t escalateStaleCancels(wtp::IUftStraCtx* ctx, uint64_t now_ms, uint8_t max_retries = 3);

    /// B4-08 / B5 STP CANCEL_MM_FIRST 回调: (ctx, code, isBidSide)。
    /// isBidSide=true 表示撤该合约买方 MM 报价, false 表示撤卖方 MM 报价。
    /// 回调在 OrderRouter 释放 _lock 之后调用, 允许回调内安全访问 quoter/router/tracker。
    void setMmCancelRequestHook(std::function<void(wtp::IUftStraCtx*, const std::string&, bool)> fn);

    //==========================================================================
    // Self-Trade Prevention
    //==========================================================================

    /// Check if an order would result in a self-trade against MM orders
    /// @param code   Standard contract code
    /// @param is_buy Proposed order direction
    /// @param price  Proposed order price
    /// @return true if self-trade detected (order should be blocked)
    bool checkSelfTrade(const char* code, bool is_buy, double price) const;

    //==========================================================================
    // Order lifecycle
    //==========================================================================

    /// Called when an order is filled or cancelled — removes from active tracking
    void onOrderDone(uint32_t localid);

    /// v7.1: 注入 replay 时钟 (限速滑窗/活动时间戳统一时间基准;
    /// 回测墙钟限速随机器速度漂移 → 订单序列不可复现). 0=回退墙钟.
    void setNowMs(uint64_t ms)
    {
        RecursiveSpinGuard _g(_lock);
        _now_ms = ms;
    }

    /// 查询订单来源 (须在 onOrderDone 移除之前调用)
    bool isOrderFromSource(uint32_t localid, Source src) const
    {
        RecursiveSpinGuard _g(_lock);
        auto it = _order_source_map.find(localid);
        return it != _order_source_map.end() && it->second == src;
    }

    //==========================================================================
    // Accessors
    //==========================================================================

    /// Get all active orders for a given source
    std::vector<ActiveOrderInfo> getActiveOrders(Source src) const;

    /// Get all orders for a given source INCLUDING pending_cancel (非 pending 过滤版)。
    /// 用途: closeout 判断「本方主动撤单 vs 柜台拒单」时, 主动撤单同样计入已发总量,
    /// 避免 pending_cancel 期间查 total_qty=0 误判 zero_fill_reject 烧 retry。
    std::vector<ActiveOrderInfo> getAllOrdersBySourceIncludingPending(Source src) const;

    /// Get total active order count across all sources
    size_t totalActiveOrders() const;

private:
    std::function<void()> _cancel_req_hook; // B4-07: 发撤请求计数钩子

    /// Internal: check rate limit and record
    __attribute__((always_inline)) inline bool checkRateLimit(Source src, uint64_t now_ms)
    {
        auto key = static_cast<int>(src);
        auto it = _rate_counters.find(key);
        if (it == _rate_counters.end())
            return true;
        if (!it->second.check(now_ms))
            return false;
        it->second.increment();
        return true;
    }

    /// Internal: record active order
    void recordActiveOrder(
        uint32_t localid, const char* code, bool is_buy, double price, double qty, Source src, uint64_t now_ms);

    /// 内部时钟域当前毫秒 (与 pending_cancel_ts 写入同源; 须持 _lock 调用)
    uint64_t clockNowMsLocked() const;

    /// STP 冲突检查 (须持 _lock 调用; RISK_REDUCE/CLOSEOUT 紧急减仓源额外保守纳入 pendingCancel MM 单)
    bool checkSelfTradeForSource(const char* code, bool is_buy, double price, Source src) const;

    /// Per-source rate counters (pre-allocated for 3 sources)
    // v7.6 阶段2: 递归自旋锁 — MdSpi(下单/注册) vs TdSpi(onOrderDone) 双线程
    mutable RecursiveSpinLock _lock;

    wtp::wt_hashmap<int, RateCounter> _rate_counters;

    /// Per-source active order lists (pre-allocated vectors)
    wtp::wt_hashmap<int, std::vector<ActiveOrderInfo>> _active_orders;

    /// Global localid → source mapping for fast lookup on order done
    wtp::wt_hashmap<uint32_t, Source> _order_source_map;

    /// A7: localid → pair_id 映射 (cancelByPair 用, onOrderDone 时清理)
    wtp::wt_hashmap<uint32_t, std::string> _oid_to_pair;

    /// V10-P2-10: localid → is_close 映射 (cancelByPair 通道过滤依据, 同步清理)
    wtp::wt_hashmap<uint32_t, bool> _oid_to_pair_close;

    /// MM order tracker reference (for self-trade prevention)
    UnifiedOrderTracker* _mm_tracker = nullptr;

    /// v7.1: replay 时钟 (策略每 tick 注入; 0=回退墙钟)
    uint64_t _now_ms = 0;

    /// 19.28: PERF 计数 (optional)
    PerformanceMonitor* _perf = nullptr;

    /// B4-08 STP CANCEL_MM_FIRST: 减仓/平仓源自成交冲突时请求先撤本方指定侧 MM 单 (锁外调用)
    std::function<void(wtp::IUftStraCtx*, const std::string&, bool)> _mm_cancel_hook;
};

} // namespace futu
