/*!
 * \file FutuPortfolio.h
 * \brief Unified Portfolio Management for Futures Market Making
 *
 * Merged from: InventoryManager + FutuPortfolio
 *
 * Core responsibilities:
 *   - Track inventory across multiple contracts
 *   - Aggregate portfolio-level risk metrics (Delta, Exposure, P&L)
 *   - Compute quote skew based on inventory
 *   - Trigger auto-hedging when delta limits exceeded
 *
 * Performance: All operations are O(1) using hash maps
 */
#pragma once

#include <string>
#include <vector>
#include <cmath>
#include <cstdint>
#include <atomic>
#include <unordered_map>
#include "../../Includes/FasterDefs.h"
#include "infra/SpinLockGuard.h"
#include "../../Includes/WTSMarcos.h"
#include "../../WTSTools/WTSLogger.h"

NS_WTP_BEGIN
class WTSTickData;
NS_WTP_END

namespace futu
{

class SpreadArbitrageManager; // B5: 过冲保险丝回调目标 (前向声明)

/// Portfolio/inventory parameters
struct PortfolioParams
{
    double hedge_ratio;         ///< Fraction of delta to hedge (0.0-1.0, used by CloseoutExecutor)
    double portfolio_max_delta; ///< 组合级 Delta 软限制，用于 skew 调制（非硬限制）

    //==========================================================================
    // 风控硬限制（由 FutuRiskMonitor 读取，不属于组合管理范畴）
    //==========================================================================
    double max_exposure; ///< Maximum total exposure (硬限制)
    double max_loss;     ///< Maximum daily loss tolerance (硬限制)

    PortfolioParams() : hedge_ratio(1.0), portfolio_max_delta(50.0), max_exposure(35000000.0), max_loss(200000.0) {}
};

/// Per-contract state (unified from InventoryState + ContractState)
struct ContractState
{
    // perf#11: 热字段前置 — getTotalDelta/getTotalExposure 扫描只读
    // position/hedge_ratio/multiplier/last_price, 集中首 32 字节 (半 cache line),
    // 避免 code string (32B) 占首行导致每合约扫描拉 3 cache line
    double position;    ///< Net position (+ long, - short)
    double hedge_ratio; ///< Hedge ratio relative to anchor contract
    double multiplier;  ///< Contract multiplier
    double last_price;  ///< Latest mid/last price

    std::string code; ///< Standard code (e.g. "CFFEX.IF.2503")
    double tick_size; ///< Minimum tick size
    bool
        hedge_ratio_initialized; ///< 冷启动初始化标志：false=仍是默认 1.0，需要 on_tick 用纯货值比注入；true=已用货值比或 EMA β 初始化过

    // Position state
    double prev_position;  ///< Previous position for trade effect logging
    double unrealized_pnl; ///< Unrealized P&L
    double realized_pnl;   ///< Realized P&L (accumulated from closed positions)

    // UnifiedNetBook 影子簿：只记录、不参与风控/报价决策。
    // 权威来源为引擎本地净仓 + 引擎本地已实现/未实现 profit。
    double shadow_net = 0.0;
    double shadow_realized_pnl = 0.0;
    double shadow_unrealized_pnl = 0.0;
    /// F-core C(2026-09-17): realized 滞后事件计数 (引擎 realized 在成交回报后一拍才更新,
    ///   属"口径滞后"而非成本基不可信) —— 只做遥测, 不再驱动 shadow_stale/风控降级
    uint64_t realized_lag_events = 0;
    bool shadow_stale = false; ///< 影子簿或成本基不可信，风控应降级处理
    double day_open_unrealized = 0.0;       ///< 当日首次引擎浮盈锚点
    bool day_unrealized_anchor_valid = false;

    // 12-06 U3.1: 昨收盘价基准恒等式法 (用户裁定口径)
    //   day_pnl = (position×last_price − pos_bod×preclose)×multiplier + day_cashflow
    //   pos_bod: 交易日始持仓快照 (resetDailyPnl 时取样); day_cashflow: 今日
    //   买卖现金流累计 (onTradeFill, 已含乘数); preclose: 昨收盘价 (当日首个
    //   有效 tick 缓存, 全交易日不变 → 重启后首 tick 恢复, 无持久化锚)。
    //   anchor 不可得 (preclose/last_price 缺失) 时退化为镜像口径 (unrealized+realized)。
    double preclose = 0.0;                 ///< 昨收盘价 (当日首有效 tick 缓存)
    double pos_bod = 0.0;                   ///< 交易日始持仓 (BOD 快照)
    double day_cashflow = 0.0;              ///< 今日买卖现金流 (Σ卖−Σ买, ×multiplier)
    bool close_basis_anchor_valid = false; ///< preclose>0 且 pos_bod 已快照
    bool close_basis_missing_warned = false; ///< 昨收缺失退化告警 (每日每合约一次)

    // Market data (last_price 已前置, perf#11)
    double bid1; ///< Best bid
    double ask1; ///< Best ask

    // Other
    double daily_pnl;     ///< Daily P&L
    bool is_active;       ///< Whether actively quoting
    uint64_t last_update; ///< Last update timestamp

    // Per-contract limits (硬限制)
    double max_position;    ///< Max position for this contract (0 = no limit)
    double target_position; ///< Target position for this contract (default 0 = balanced)

    // Per-contract soft indicators (软指标)
    double contract_max_delta; ///< 单合约 delta 软限制，用于单合约 skew 计算 (0 = no limit)

    ContractState()
        : position(0), hedge_ratio(1.0), multiplier(1), last_price(0), code(), tick_size(1),
          hedge_ratio_initialized(false), prev_position(0), unrealized_pnl(0), realized_pnl(0),
          bid1(0), ask1(0), daily_pnl(0), is_active(true),
          last_update(0), max_position(0), target_position(0), contract_max_delta(0)
    {}

    /// Compute delta contribution (等效手数)
    /// 风险管理角度：delta 回归最纯粹的手数概念，避免乘数带来的失真
    inline double delta() const { return position * hedge_ratio; }
    /// Compute exposure (Exposure Cash) - 扣除目标持仓后的风险暴露
    /// 风险暴露 = |当前持仓 - 目标持仓| * 合约乘数 * 价格
    /// 目标持仓为 0 时退化为传统的 |position| * multiplier * price
    /// last_price<=0 时回退有效盘口中间价/单边报价估值, 不让持仓货值静默归零从 maxExposure 消失
    inline double exposure() const
    {
        double px = last_price;
        if (!(px > 0) || !std::isfinite(px)) {
            if (bid1 > 0 && ask1 > 0 && bid1 <= ask1 && std::isfinite(bid1) && std::isfinite(ask1))
                px = (bid1 + ask1) / 2.0;
            else if (bid1 > 0 && std::isfinite(bid1))
                px = bid1;
            else if (ask1 > 0 && std::isfinite(ask1))
                px = ask1;
        }
        if (!(px > 0) || !std::isfinite(px))
            return 0;
        // 扣除目标持仓后的风险暴露
        double excess_position = position - target_position;
        return std::abs(excess_position) * multiplier * px;
    }

    /// Check if position limit breached
    /// 注意：position恰好等于max_position时不算breach（合法持仓上限）
    inline bool isPositionLimitBreached() const { return max_position > 0 && std::abs(position) > max_position; }

};

/// Hedge action recommendation
/// Unified Portfolio Manager
class FutuPortfolio
{
public:
    FutuPortfolio();
    ~FutuPortfolio() {}

    //==========================================================================
    // Configuration
    //==========================================================================

    void setParams(const PortfolioParams& params) { _params = params; }
    const PortfolioParams& getParams() const { return _params; }

    void setAnchorContract(const std::string& code) { _anchor_code = code; }

    //==========================================================================
    // Contract Management
    //==========================================================================

    /// Add a contract to the portfolio (O(1))
    void addContract(const std::string& code,
                     double multiplier,
                     double tickSize,
                     double hedgeRatio = 1.0,
                     double maxPosition = 0,
                     double maxDelta = 0,
                     double targetPosition = 0);

    /// Get contract state - O(1) lookup
    inline ContractState* getContract(const std::string& code)
    {
        RecursiveSpinGuard _g(_lock);
        auto it = _code_to_state.find(code);
        return (it != _code_to_state.end()) ? &_contracts[it->second] : nullptr;
    }

    inline const ContractState* getContract(const std::string& code) const
    {
        RecursiveSpinGuard _g(_lock);
        auto it = _code_to_state.find(code);
        return (it != _code_to_state.end()) ? &_contracts[it->second] : nullptr;
    }

    /// Get all contracts
    const std::vector<ContractState>& getAllContracts() const
    {
        RecursiveSpinGuard _g(_lock);
        return _contracts;
    }

    /// v7.6 阶段2: 锁内快照拷贝 — 替代裸指针/容器引用逃逸
    /// (裸指针 getContract/getAllContracts 仅限内部递归锁内与既有调用方过渡使用)
    bool getContractSnapshot(const std::string& code, ContractState& out) const
    {
        RecursiveSpinGuard _g(_lock);
        const ContractState* p = getContractLocked(code);
        if (!p)
            return false;
        out = *p;
        return true;
    }
    std::vector<ContractState> getAllContractsSnapshot() const
    {
        RecursiveSpinGuard _g(_lock);
        return _contracts;
    }
    /// A2: Iterate contracts without full-vector copy (lock held during callback).
    /// Use two-phase pattern: collect candidates in callback, act outside lock.
    template<typename Func>
    void forEachContractState(Func&& func) const
    {
        RecursiveSpinGuard _g(_lock);
        for (const auto& c : _contracts) {
            func(c);
        }
    }
    bool getPositionBreachedSnapshot(ContractState& out) const
    {
        RecursiveSpinGuard _g(_lock);
        if (const ContractState* p = getPositionBreachedContractLocked()) {
            out = *p;
            return true;
        }
        return false;
    }
    /// v7.1/v7.6: hedge_ratio 平滑更新 (MdSpi 每 tick; 原经裸指针直写, 收编为锁内方法。
    ///   沿用旧语义: 写后不置聚合脏标, 最晚下一 tick onTick 置脏后收敛)
    void smoothUpdateHedgeRatio(const std::string& code, double beta, long sample_count);

    /// B2(2026-08-24②): 单合约 delta 软限热更新 —— 应用到全部合约
    ///   (差异化 per-contract 配置需重启; 消费方 PreTradeDecision/computeInventoryStrategyInputs
    ///    经 ContractState 快照自动生效)
    void setContractMaxDelta(double v)
    {
        RecursiveSpinGuard _g(_lock);
        for (auto& c : _contracts)
            c.contract_max_delta = v;
    }

    /// 2026-12-23 (CORE-13): 按合约单写 delta 软限 —— 供启动/热参刷写保留各合约静态
    /// contracts[].maxDelta 差异化配置 (无显式全局热覆盖时不一刀切覆盖非 anchor 合约)。
    void setContractMaxDeltaForCode(const std::string& code, double v)
    {
        RecursiveSpinGuard _g(_lock);
        auto it = _code_to_state.find(code);
        if (it != _code_to_state.end() && it->second < _contracts.size())
            _contracts[it->second].contract_max_delta = v;
    }

    //==========================================================================
    // Market Data Updates
    //==========================================================================

    /// Update from tick (O(1))
    void onTick(const char* stdCode, wtp::WTSTickData* tick);

    /// Mark to market with last price
    void markToMarket(const std::string& code, double lastPrice);

    /// Update daily_pnl for a contract (daily_pnl = unrealized_pnl + realized_pnl)
    void updateDailyPnL(const std::string& code);

    /// 新交易日重置所有合约的日内 PnL (realized/unrealized/daily)。
    /// 持仓与均价保留(隔夜持仓的浮盈从当日开盘价重新累计由 markToMarket 负责)。
    void resetDailyPnl();
    /// 2026-12-22 紧急修复: 本地持仓从 position.membin 恢复完成后重锚 pos_bod。
    /// 此前 onSessionBegin(resetDailyPnl) 早于 membin 持仓加载, 把 pos_bod 快照为 0,
    /// 导致 intraday 重启后 daily_pnl = (pos - 0)*last*mult 退化为"持仓全额市值"假亏损!
    void reanchorPosBodAfterSync();
    /// B4-01: 带交易日日期版本 (YYYYMMDD); 每个 tdate 只首次重锚 pos_bod, 当日后续重连只恢复锚有效并重算 daily_pnl
    void reanchorPosBodAfterSync(uint32_t tdate);
    /// 标记当前处于启动持仓恢复前 (session begin 后、onChannelReady 持仓同步前), 期间 pos_bod 锚未就绪
    void markPositionRestorePending();

    /// 12-06 U3.1: 昨收盘价播种 (tick 首价缓存/测试/外部源共用; 幂等, 仅未缓存时写)
    void seedDayAnchor(const std::string& code, double preclose);

    //==========================================================================
    // Position Updates
    //==========================================================================

    /// Update position (O(1))
    void onPositionUpdate(const char* stdCode, double newPos);

    /// Update position with average cost
    void updatePosition(const std::string& code, double position, double avgCost = 0);

    /// v7.1: offset 标志驱动的分向成本簿记账 (替代净额推断)
    /// @param is_long_side 交易的方向属性: true=多头侧(OPEN买/CLOSE卖), false=空头侧
    /// @param offset 0=OPEN, 1=CLOSE, 2=CLOSETODAY (TraderAdapter WOT 枚举值)
    void onTradeFill(const std::string& code, bool is_long_side, int offset, double vol, double price);

    /// v7.1: 引擎净持仓真值再同步 (防漏单漂移); 保留主导侧成本, 缺失侧清零
    void resyncPosition(const std::string& code, double engine_net);

    /// UnifiedNetBook 影子簿：从引擎 profit 镜像
    void setShadowFromEngine(const std::string& code,
                             double engine_net,
                             double engine_realized,
                             double engine_unrealized);
    void markShadowStale(const std::string& code);
    /// B4-01: 仅在显式完整重同步确认账本一致时清除 shadow_stale (普通单笔成交不得乐观清除)
    void resolveShadowStale(const std::string& code);
    /// 兼容旧签名; 普通成交路径调用方 (S Wave 2) 应移除调用, 改用完整重同步处 resolveShadowStale
    void clearShadowStale(const std::string& code);
    /// F-core C(2026-09-17): 记录一次 realized 口径滞后事件 (仅计数, 不置 stale)
    void noteRealizedLag(const std::string& code);
    /// 累计 realized 滞后事件数 (巡检 KPI 用)
    uint64_t getRealizedLagEvents() const { return _realized_lag_total.load(std::memory_order_relaxed); }
    /// §20.9 批 4: 累计 shadow-book divergence (markShadowStale) 事件数 (巡检 KPI 用)
    uint64_t getShadowStaleEvents() const { return _shadow_stale_total.load(std::memory_order_relaxed); }
    bool hasStaleCostBasis() const;

    /// H1c(2026-12-07 复核): 昨收基准有效性暴露 —— 任一合约 pos_bod 已快照但 preclose
    /// 仍缺失(通道未填 PreClose 字段)时返回 true。日亏熔断消费 daily_pnl 前检查,
    /// 不可信时降级 REVERSIBLE (对齐 hasStaleCostBasis/cost_basis_stale 既有模式)。
    bool hasInvalidCloseBasis() const;
    /// 2026-12-22: 供 CLOSE_BASIS_MISSING 告警专用判定 —— 要求 last_price>0
    /// (真实行情已到达仍无昨收才报错, 盘前无行情快照不早报); 与强平降级判定解耦。
    bool hasMissingCloseBasisWithPrice() const;
    double getShadowNet(const std::string& code) const;
    double getShadowRealizedPnl(const std::string& code) const;

    //==========================================================================
    // B5: 过冲保险丝 (ARB_SELF_CLOSE_DESIGN v2.1)
    //   sign-flip (+N → -M) 且该 leg 有活跃 arb 平仓 intent 时触发.
    //   无 intent 的 flip 是 MM 正常做市行为, 不报 (hasActiveCloseIntent 内含
    //   "leg 属于某 pair" 判定, 无需另查 isLegInActivePair).
    //==========================================================================
    void setArbManager(SpreadArbitrageManager* mgr) { _arb_manager = mgr; }

private:
    /// sign-flip 检测 (onPositionUpdate / updatePosition 两入口共用, .cpp 实现)
    void checkOvershootSignFlip(const char* code, double prev, double now);
    SpreadArbitrageManager* _arb_manager = nullptr;

public:
    //==========================================================================
    // Portfolio Risk Metrics (inline, no allocation)
    //==========================================================================

    /// Total portfolio delta (原始持仓 delta)
    /// NOT thread-safe: must be called from the same thread as onTick/onPositionUpdate
    inline double getTotalDelta() const
    {
        RecursiveSpinGuard _g(_lock);
        refreshAggregatesLocked();
        return _agg_total_delta;
    }

    /// Total portfolio delta 扣除目标持仓后的净 delta
    /// 用于 skew 计算和风险暴露评估
    inline double getNetDelta() const
    {
        RecursiveSpinGuard _g(_lock);
        refreshAggregatesLocked();
        return _agg_net_delta;
    }

    /// Total absolute exposure (扣除目标持仓，考虑多空对冲)
    /// 计算逻辑：分开统计多头暴露和空头暴露，取较大值
    /// 原因：多空方向相反可以相互对冲，净暴露风险更小
    inline double getTotalExposure() const
    {
        RecursiveSpinGuard _g(_lock);
        refreshAggregatesLocked();
        return std::max(_agg_long_exposure, _agg_short_exposure);
    }

    // 新增毛暴露计算，跨品种多空不能简单对冲
    // getTotalExposure取max低估了跨品种风险(如rb多头+I空头，品种不同无法对冲)
    // getTotalGrossExposure返回sum(long+short)，用于更严格的风控检查
    inline double getTotalGrossExposure() const
    {
        RecursiveSpinGuard _g(_lock);
        refreshAggregatesLocked();
        return _agg_gross_exposure;
    }

    /// Total unrealized P&L
    inline double getTotalUnrealizedPnL() const
    {
        RecursiveSpinGuard _g(_lock);
        refreshAggregatesLocked();
        return _agg_unrealized_pnl;
    }

    /// Total daily P&L
    inline double getTotalPnL() const
    {
        RecursiveSpinGuard _g(_lock);
        refreshAggregatesLocked();
        return _agg_total_pnl;
    }

    /// §20.7-S1: 单次取锁返回全部聚合快照 — 风控链路一次调用替代多次独立取锁
    ///   (每 tick 锁进出 6-10 次 → 1 次)。值与逐 getter 完全一致: 同一
    ///   refreshAggregates 脏缓存, 且大锁基线下调用期间无人可置脏。
    struct AggregateSnapshot
    {
        double total_delta;
        double net_delta;
        double total_exposure; // max(long, short)
        double gross_exposure;
        double unrealized_pnl;
        double total_pnl;
    };

    inline AggregateSnapshot getAggregates() const
    {
        RecursiveSpinGuard _g(_lock);
        refreshAggregatesLocked();
        return {_agg_total_delta,
                _agg_net_delta,
                std::max(_agg_long_exposure, _agg_short_exposure),
                _agg_gross_exposure,
                _agg_unrealized_pnl,
                _agg_total_pnl};
    }

    /// Get position for specific contract - O(1)
    inline double getPosition(const std::string& code) const
    {
        RecursiveSpinGuard _g(_lock);
        const ContractState* cs = getContractLocked(code);
        return cs ? cs->position : 0;
    }

    //==========================================================================
    // Risk Limits
    //==========================================================================

    /// Get the first contract that breached its POSITION limit (持仓手数限制，硬指标)
    inline const ContractState* getPositionBreachedContract() const
    {
        RecursiveSpinGuard _g(_lock);
        for (const auto& c : _contracts) {
            if (c.isPositionLimitBreached())
                return &c;
        }
        return nullptr;
    }

    /// Get position reduction quantity to bring position within limit
    /// @return 正数表示需要卖出，负数表示需要买入，0表示无需平仓
    /// 注意：返回类型为 double，避免 int32_t 截断和溢出风险
    inline double getPositionReductionToLimit(const ContractState& c) const
    {
        if (!c.isPositionLimitBreached())
            return 0;

        double pos = c.position; // 保持 double，不截断
        double max_pos = c.max_position;

        if (pos > max_pos) {
            // 多头超限，需要卖出
            return pos - max_pos;
        } else if (pos < -max_pos) {
            // 空头超限，需要买入（返回负数）
            return pos + max_pos;
        }
        return 0;
    }

    //==========================================================================
    // Tiered Risk Response (分级响应机制)
    //==========================================================================

    /// Portfolio delta utilization (原始持仓 delta, 全链路单一口径)
    /// 2026-08-19 语义边界原则: portfolio delta 统一原始口径 (与组合 skew 的 getTotalDelta 对齐);
    /// 净口径 (扣 target) 仅限 closeout "距目标偏离量" 语义使用 getNetDelta(), 不用于利用率.
    /// 用于组合级 skew 激进度计算、风险分级与对冲决策
    inline double getRawPortfolioDeltaUtilization() const
    {
        if (_params.portfolio_max_delta <= 0)
            return 0;
        return std::abs(getTotalDelta()) / _params.portfolio_max_delta;
    }

    // V8-R3: shouldPauseQuoting/shouldReduceQuoting 死接口已删 (零调用者)

    //==========================================================================
    // Hedging
    //==========================================================================

    //==========================================================================
    // PnL Snapshot for cross-thread access (arb thread)
    // Main thread publishes via publishPnLSnapshot(), arb thread reads via
    // getSnapshot*(). Atomic<double> on x86-64 is lock-free (~10ns).
    //==========================================================================
    void publishPnLSnapshot()
    {
        RecursiveSpinGuard _g(_lock);
        refreshAggregatesLocked();
        _snapshot_unrealized_pnl.store(_agg_unrealized_pnl, std::memory_order_relaxed);
        _snapshot_total_pnl.store(_agg_total_pnl, std::memory_order_relaxed);
    }
    double getSnapshotUnrealizedPnL() const { return _snapshot_unrealized_pnl.load(std::memory_order_relaxed); }
    double getSnapshotTotalPnL() const { return _snapshot_total_pnl.load(std::memory_order_relaxed); }

private:
    // v7.6 阶段2: 递归自旋锁 — 公开方法统一守卫 (MdSpi 行情写/TdSpi 成交写;
    //   递归: getter→getContract→refreshAggregates 等嵌套调用)
    mutable RecursiveSpinLock _lock;

    PortfolioParams _params;
    std::string _anchor_code;
    /// F-core C(2026-09-17): realized 滞后事件累计 (无锁读写, 仅遥测)
    std::atomic<uint64_t> _realized_lag_total{0};
    /// §20.9 批 4: shadow-book divergence 事件累计 (与 realized_lag 同口径入 KPI)
    std::atomic<uint64_t> _shadow_stale_total{0};

    std::vector<ContractState> _contracts;

    /// O(1) contract lookup map (stores index, not pointer, to avoid dangling pointer on vector resize)
    bool _pos_sync_done = true; ///< 默认 true 保持 resetDailyPnl 既有直调契约; 实盘 onSessionBegin 显式置 false
    bool _pos_restore_pending = false; ///< 实盘启动持仓恢复窗口标志 (onSessionBegin 置 true, 持仓同步后清除)
    uint32_t _last_bod_reanchor_tdate = 0; ///< B4-01: 当日已完成 pos_bod 重锚的日期戳 (每交易日只重锚一次)
    std::unordered_map<std::string, uint64_t> _last_dirty_book_warn_ms; ///< 脏盘口过滤 WARN 限频 (受 _lock 保护)
    wtp::wt_hashmap<std::string, size_t> _code_to_state;

    std::atomic<double> _snapshot_unrealized_pnl{0};
    std::atomic<double> _snapshot_total_pnl{0};

    // F4: 聚合值缓存 — 原每 tick 8-10 次 O(n合约) 全扫描 (TotalDelta/NetDelta/
    //   Exposure×2/PnL×2/DeltaUtilization), 合并为单次 pass + dirty 标记。
    //   所有内部 mutator (onTick/markToMarket/onTradeFill/updatePosition/
    //   resync/reset 等) 置脏; onTick 每 tick 触发 => 缓存每 tick 至多重算一次,
    //   同一 tick 内 10 次 getter 调用共享一次扫描。
    //   注意: hedge_ratio 存在经 getContract() 指针的外部直写 (策略层平滑更新),
    //   该写不置脏, 影响最晚下一 tick 的 onTick 置脏后收敛 (可接受)。
    mutable bool _agg_dirty = true;
    mutable double _agg_total_delta = 0;
    mutable double _agg_net_delta = 0;
    mutable double _agg_long_exposure = 0;
    mutable double _agg_short_exposure = 0;
    mutable double _agg_gross_exposure = 0;
    mutable double _agg_unrealized_pnl = 0;
    mutable double _agg_total_pnl = 0;

    // P-4: 以下私有 ...Locked 助手调用前提均为已持 _lock (入口只加一次锁, 不重复构造临时 string)
    ContractState* getContractLocked(const std::string& code)
    {
        auto it = _code_to_state.find(code);
        return (it != _code_to_state.end()) ? &_contracts[it->second] : nullptr;
    }
    const ContractState* getContractLocked(const std::string& code) const
    {
        auto it = _code_to_state.find(code);
        return (it != _code_to_state.end()) ? &_contracts[it->second] : nullptr;
    }
    /// const char* 无堆分配查找 (onTick 热路径不构造临时 std::string)
    ContractState* getContractCStringLocked(const char* code)
    {
        if (!code)
            return nullptr;
        for (auto& c : _contracts) {
            if (c.code == code)
                return &c;
        }
        return nullptr;
    }
    const ContractState* getPositionBreachedContractLocked() const
    {
        for (const auto& c : _contracts) {
            if (c.isPositionLimitBreached())
                return &c;
        }
        return nullptr;
    }
    void updateDailyPnLLocked(const std::string& code);
    void updateDailyPnLForStateLocked(ContractState& cs);
    void checkOvershootSignFlipLocked(const char* code, double prev, double now);
    static uint32_t localWallDateYmd();

    inline void markAggregatesDirty() { _agg_dirty = true; }

    inline void refreshAggregatesLocked() const
    {
        if (!_agg_dirty)
            return;
        double td = 0, nd = 0, lx = 0, sx = 0, gx = 0, up = 0, tp = 0;
        for (const auto& c : _contracts) {
            td += c.delta();
            double excess_pos = c.position - c.target_position;
            nd += excess_pos * c.hedge_ratio;
            double exp = c.exposure();
            gx += exp;
            if (excess_pos > 0)
                lx += exp;
            else if (excess_pos < 0)
                sx += exp;
            up += c.unrealized_pnl;
            tp += c.daily_pnl;
        }
        _agg_total_delta = td;
        _agg_net_delta = nd;
        _agg_long_exposure = lx;
        _agg_short_exposure = sx;
        _agg_gross_exposure = gx;
        _agg_unrealized_pnl = up;
        _agg_total_pnl = tp;
        _agg_dirty = false;
    }
};

} // namespace futu
