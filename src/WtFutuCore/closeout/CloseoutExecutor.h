/*!
 * \file CloseoutExecutor.h
 * \brief Closeout executor — default per-contract pure-position flatten + optional hedge-delta mode
 *
 * CORE-02 (2026-12-23):
 *   - 默认 (`hedge_delta_only=false`) 逐合约独立平仓到该合约 `target_position` (默认 0),
 *     全部合约 |position-target|<0.5 且无有效在途平仓单才 COMPLETED;
 *   - 所有平仓只走 `OrderRouter::submitExitLong` (平多=卖) / `submitExitShort` (平空=买),
 *     纯平仓 offset, 绝不发 WOT_OPEN / stra_buy / stra_sell;
 *   - 旧 anchor-delta 对冲代码仅在显式 `hedge_delta_only=true` 时启用 —— 只中和组合 delta
 *     会保留双腿, 绝不作为 flattenPosition 默认。
 *   - 所有超时/退避/静止窗内部统一 `steadyNowMs()` 单调时钟, 不依赖外部混杂 timestamp。
 */
#pragma once

#include <cstdint>
#include <cmath>
#include <cstring>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "../../Includes/FasterDefs.h"
#include "order/OrderRouter.h"
#include "risk/FutuRiskMonitor.h"
#include "infra/SpinLockGuard.h"

NS_WTP_BEGIN
class IUftStraCtx;
NS_WTP_END

namespace futu
{

class UnifiedOrderTracker;
class FutuPortfolio;
struct ContractState;

enum class PriceTier : uint8_t
{
    PASSIVE = 0,
    MID_PASSIVE = 1,
    AGGRESSIVE = 2,
    VERY_AGGRESSIVE = 3,
    SWEEP = 4,
};

struct ExecutionRound
{
    uint64_t submit_ts = 0;   ///< steady ms (单调域)
    double submitted_qty = 0;
    double filled_qty = 0;
    uint64_t fill_ts = 0;     ///< steady ms (单调域)
    uint64_t elapsed_ms = 0;
    PriceTier tier = PriceTier::PASSIVE;
};

struct MarketSnapshot
{
    double bid1 = 0;
    double ask1 = 0;
    double bid1_qty = 0;
    double ask1_qty = 0;
    double price_tick = 0;
    double upper_limit = 0;
    double lower_limit = 0;
    double last_price = 0;            ///< 参考最新价 (滑点地板/天花板 ref 兜底)
    double mid_price = 0;             ///< 参考中间价 (>0 优先作 ref)
    bool is_trading_session = true;   ///< 交易时段门: false 时只跟踪/超时清理在途, 不发新平仓单
    /// 信息展示字段: 统一为「当日线性 ms (0~86399999)」; Executor 内部差值一律用 steadyNowMs 不读它
    uint64_t timestamp_ms = 0;
};

struct CloseoutExecConfig
{
    uint32_t drain_timeout_ms = 3000;
    double depth_ratio_passive = 0.3;
    double depth_ratio_mid = 0.5;
    double depth_ratio_aggr = 0.8;
    uint32_t sweep_threshold_ms = 5000;
    uint32_t sweep_ticks = 3;
    bool use_fak = true;
    uint32_t max_batch_size = 20;       ///< 单笔批次手数上限 (默认 20)

    /// CORE-02: 显式 opt-in 才为 true —— 旧 anchor-delta 组合净额对冲 (只中和组合 delta 会保留双腿,
    /// 绝不作为 flattenPosition 默认)。false (默认) = 逐合约真平到 target_position。
    bool hedge_delta_only = false;

    /// V10-R7e/P1-2e: 仅 hedge_delta_only=true 旧对冲路径的 close-only 截断参数
    bool close_only = false;
    uint32_t settle_quiesce_ms = 200;   ///< 批次 inflight 归零后的结算静止窗 (ms, steady 域)
    double max_slip_ticks = 20.0;       ///< 最大滑点保护 tick 数: 卖价≥ref-N*tick, 买价≤ref+N*tick (默认 20)
    uint32_t inflight_timeout_ms = 5000;///< 单笔在途超时 (ms, steady 域, 默认 5s): 超时撤 CLOSEOUT 源并重估
    uint32_t retry_backoff_ms = 200;    ///< 无效 localid / rate / STP / reject 后的轮次退避 (ms, 默认 200)

    double depthRatio(PriceTier tier) const
    {
        switch (tier) {
        case PriceTier::PASSIVE: return depth_ratio_passive;
        case PriceTier::MID_PASSIVE: return depth_ratio_mid;
        case PriceTier::AGGRESSIVE:
        case PriceTier::VERY_AGGRESSIVE: return depth_ratio_aggr;
        case PriceTier::SWEEP: return 1.0;
        }
        return depth_ratio_passive;
    }
};

class CloseoutExecutor
{
public:
    /// 单合约平仓任务状态 (per-contract 模式)
    struct ContractFlattenTask
    {
        std::string code;
        double target_position = 0.0;
        double remaining_qty = 0.0;       ///< 有符号下单方向剩余量: 正=需买平空, 负=需卖平多 (= target - position)
        double inflight_qty = 0.0;        ///< 当前该合约有效在途平仓委托量 (本地跟踪 + router 未终态保守值)
        uint64_t inflight_since_steady_ms = 0;
        uint32_t retry_count = 0;
        double sent_total_qty = 0.0;      ///< 累计实际有效发出的平仓手数
        uint64_t next_attempt_steady_ms = 0; ///< 下一次允许发单时刻 (退避)
        uint64_t settle_ready_steady_ms = 0; ///< inflight 归零后的静止窗截止时刻
        bool cover_today_prefer = true;   ///< CoverToday isToday 游标: 初始 true(今仓优先), 明确拒单/超时失败时切换 true/false
        bool cover_today_comm = false;    ///< commInfo->getCoverMode()==CM_CoverToday 缓存
        bool comm_info_checked = false;   ///< commInfo 是否已查询过
        bool comm_info_valid = false;     ///< commInfo 非空 (mock 返回空时记录并按 isToday=false)
        uint64_t last_warn_steady_ms = 0; ///< 限频日志时间戳
    };

    CloseoutExecutor();
    ~CloseoutExecutor() = default;

    void setOrderRouter(OrderRouter* router) { _router = router; }
    void setOrderTracker(UnifiedOrderTracker* tracker) { _tracker = tracker; }
    void setPortfolio(FutuPortfolio* portfolio) { _portfolio = portfolio; }
    void setRiskMonitor(FutuRiskMonitor* rm) { _risk_monitor = rm; }
    void setConfig(const CloseoutExecConfig& cfg) { _cfg = cfg; }
    const CloseoutExecConfig& getConfig() const { return _cfg; }

    /// 测试接缝 (非虚): 注入单调时钟函数, 传 nullptr/空恢复 steadyNowMs
    void setMonotonicClockForTest(std::function<uint64_t()> clock_fn);

    /// 回测统一回放时钟源 (报告遗留一-4, 非虚): 仅由装配层在回测模式注入; 优先级低于 setMonotonicClockForTest,
    /// 高于默认 steadyNowMs。内部全部 drain/settle/timeout/backoff 本就统一经 monotonicNowMs() 读取, 域内自洽。
    void setReplayClockSource(std::function<uint64_t()> clock_fn);

    void start(wtp::IUftStraCtx* ctx, const char* code, uint64_t close_time_ms, double hedge_ratio);
    void run(wtp::IUftStraCtx* ctx, const MarketSnapshot& snap);
    void reset();

    CloseoutSub getPhase() const { return _phase; }
    bool isIdle() const { return _phase == CloseoutSub::IDLE; }
    bool isCompleted() const { return _phase == CloseoutSub::COMPLETED; }
    bool isFailed() const { return _phase == CloseoutSub::FAILED; }
    bool isActive() const { return _phase != CloseoutSub::IDLE && _phase != CloseoutSub::COMPLETED; }

    //==========================================================================
    // CORE-07/08 终态回报释放接口 (供 Wave 2 S 在 onEntrust(false) / onOrderEvent 调用)
    //==========================================================================
    /// 释放/更新 Executor 本地在途计数 (非虚公开, 内部自旋锁保护跨 Md/Td 线程调用):
    ///   - isCancelOrReject=true: 该 localid 已终态撤单或拒单 → 立即从本地 inflight 移除并标记 released,
    ///     不再计入未跟踪 router 在途; 同时标记 next settle 静止窗。
    ///   - isCancelOrReject=false: 非终态成交/持仓更新回报 → leftQtyHint 为该单剩余未成交手数;
    ///     leftQtyHint<=0 视为全成终态移除, 否则收缩 left_qty 并刷新进度时间戳。
    void notifyOrderTerminal(uint32_t localid, double leftQtyHint, bool isCancelOrReject, bool isReject = false);
    /// AGENTS/装配便利包装: isDone=true 立即释放终态; false 仅刷新该单存活进度时间戳
    void notifyCloseoutOrderEvent(uint32_t localid, bool isDone);

    bool isTrackedOrder(uint32_t localid) const;
    bool wasSelfCancelledOrder(uint32_t localid) const;
    double getTrackedInflightQty(const std::string& code = "") const;
    size_t getTrackedInflightCount() const;
    ContractFlattenTask getFlattenTask(const std::string& code) const;

    /// 受滑点地板/天花板保护的平仓限价计算 (纯函数, 公开供单测):
    ///   卖平 (is_buy_close=false): 至少触对手价 bid1 并向下追价, 但不低于 ref - max_slip_ticks*tick;
    ///   买平 (is_buy_close=true):  至少触对手价 ask1 并向上追价, 但不高于 ref + max_slip_ticks*tick;
    ///   ref = 有效 mid(bid/ask) > 0 时取 mid, 否则取 last_price。
    double computeProtectedExitPrice(bool is_buy_close, double bid1, double ask1, double last_price,
                                     double tick_size, double extra_chase_ticks = 0.0,
                                     double upper_limit = 0.0, double lower_limit = 0.0) const;

private:
    struct TrackedCloseOrder
    {
        uint32_t localid = 0;
        std::string code;
        double qty = 0.0;
        double left_qty = 0.0;
        bool is_buy = false;        ///< true=买平空(submitExitShort), false=卖平多(submitExitLong)
        bool is_today = false;
        bool hedge_mode = false;    ///< 是否 hedge_delta_only 旧对冲路径发出
        uint64_t submit_steady_ms = 0;
        uint64_t last_progress_steady_ms = 0;
        bool seen_in_router = false;
    };

    bool handleDraining(wtp::IUftStraCtx* ctx, const MarketSnapshot& snap);
    void handleAssessing(wtp::IUftStraCtx* ctx, const MarketSnapshot& snap);
    void handleExecuting(wtp::IUftStraCtx* ctx, const MarketSnapshot& snap);

    void handlePerContractAssess(wtp::IUftStraCtx* ctx);
    void handlePerContractExecuting(wtp::IUftStraCtx* ctx, const MarketSnapshot& snap);
    void ensurePerContractTasks();
    void reconcileInflight(wtp::IUftStraCtx* ctx, uint64_t now_steady);
    void computeInflightByContract(std::unordered_map<std::string, double>& buy_qty,
                                   std::unordered_map<std::string, double>& sell_qty) const;
    bool allContractsAtTarget() const;
    void refreshTaskInflightFields(uint64_t now_steady);
    void markTaskSettleWindow(const std::string& code, uint64_t now_steady);
    double sumTrackedLeftQty() const;
    void syncLegacyInflightFromTracked();
    void failExecutor(const char* reason);

    uint64_t monotonicNowMs() const;
    double computeUrgency(uint64_t now_ms) const;
    PriceTier selectTier(double urgency, uint32_t time_left_ms) const;
    double calcBatchQty(double remaining, PriceTier tier, double bid1_qty, double ask1_qty) const;
    double computePrice(PriceTier tier, bool is_buy, double bid, double ask, double tick) const;
    double estimateFillRate(uint64_t now_ms) const;
    uint32_t computeTimeLeftMs(uint64_t now_steady_ms) const;

    /// 旧 hedge_delta_only 路径对冲下单 (显式 opt-in 专用); @return 实际有效发出手数
    double submitHedgeOrder(wtp::IUftStraCtx* ctx, bool is_buy, double price, double qty);
    void updateRoundFill(uint64_t now_steady_ms);
    void applyCloseOnlyCap(wtp::IUftStraCtx* ctx, double& remaining);
    void complete();

    OrderRouter* _router = nullptr;
    UnifiedOrderTracker* _tracker = nullptr;
    FutuPortfolio* _portfolio = nullptr;
    FutuRiskMonitor* _risk_monitor = nullptr;
    CloseoutExecConfig _cfg;

    CloseoutSub _phase = CloseoutSub::IDLE;
    char _code[32] = {};
    uint64_t _close_time_ms = 0;             ///< 配置收盘时刻 ms-of-day
    uint64_t _close_time_steady_deadline = 0; ///< 换算到 steady 域的截止时刻 (所有 time_left 差值同域)
    double _hedge_ratio = 1.0;

    double _remaining = 0;
    double _total_to_hedge = 0;
    double _initial_total_to_flat = 0;
    double _total_filled = 0;
    double _inflight_qty = 0;
    uint64_t _settle_quiet_since = 0;        ///< steady ms (0=未处于归零静止窗)
    bool _drain_cancel_sent = false;
    uint64_t _drain_force_deadline = 0;      ///< steady ms

    uint64_t _start_ts = 0;                  ///< steady ms
    uint64_t _drain_start_ts = 0;            ///< steady ms
    uint64_t _next_attempt_steady_ms = 0;    ///< legacy 退避时刻
    bool _sweep_done = false;

    double _prev_round_pos = 0;
    uint64_t _prev_round_ts = 0;             ///< steady ms
    PriceTier _prev_round_tier = PriceTier::PASSIVE;
    double _prev_round_qty = 0;

    std::vector<ExecutionRound> _rounds;
    uint32_t _consecutive_zero_fills = 0;

    // 线程安全锁: run/start/reset 与 notifyOrderTerminal (Td 回调) 共享 _tracked_orders/_tasks
    mutable RecursiveSpinLock _io_lock;
    std::unordered_map<std::string, ContractFlattenTask> _tasks;
    std::unordered_set<uint32_t> _reject_cursor_flipped_ids; ///< 拒单游标翻转一次性去重 (防 on_entrust(false) 与伴生伪撤双翻抵消)
    std::unordered_map<uint32_t, TrackedCloseOrder> _tracked_orders;
    std::unordered_set<uint32_t> _released_ids;          ///< 已确认终态, 忽略 router 残留项
    std::unordered_set<uint32_t> _self_cancelled_ids;    ///< 本方超时主动撤过的 id (Orchestrator 区分 self_canceled)
    std::unordered_map<uint32_t, uint64_t> _cancel_grace_deadline; ///< 超时撤单后 steady 域宽限截止时间
    std::function<uint64_t()> _clock_fn;                 ///< 测试时钟注入, 受 _clock_mtx 保护
    std::function<uint64_t()> _replay_clock_fn;          ///< 回测装配回放时钟注入, 受 _clock_mtx 保护 (实盘恒空)
    mutable std::mutex _clock_mtx;
    double _per_contract_last_abs_sum = -1.0;            ///< 上轮残仓绝对差合计 (判零成交追价用)

    /// 单元测试受控观测通道 (仅测试二进制定义, 生产零调用)
    friend struct FutuBtClockTestAccess;
};

} // namespace futu
