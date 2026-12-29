/*!
 * \file UftFutuMmStrategy.h
 * \brief GLFT+Alpha Market-Making Strategy as UFT Strategy
 *
 * 实现GLFT+Alpha做市框架：
 *   - GLFT模型：计算基础价差和库存偏移
 *   - Alpha预测：OFI + Trade Imbalance + Lead-Lag
 *   - 信号融合：Fair Value = Mid + η * α
 *   - 报价计算：P_bid = FairValue - δ/2 - Skew
 *               P_ask = FairValue + δ/2 - Skew
 *
 * 作为标准UFT策略运行，通过 WtUftRunner 启动
 */
#pragma once

#include "quoting/QuoteMode.h"

#include "../../Includes/UftStrategyDefs.h"
#include "../../Includes/FasterDefs.h"
#include "arb/SpreadArbitrageTypes.h"
#include "quoting/SpreadOptimizer.h"
#include "core/TradingState.h"
#include "risk/FutuRiskMonitor.h"
#include "config/FutuHotParamManager.h"
#include "risk/RiskLiquidator.h"
#include "infra/TdSpiOffload.h"
#include <atomic>  // C11: TdSpi log offload queue
#include "closeout/CloseoutOrchestrator.h"
#include "arb/ArbExecutionBridge.h"
#include "monitor/MonitorBridge.h"
#include "monitor/FutuUiBridge.h"
#include <string>
#include <vector>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <limits>
#include <unordered_set>
#include <unordered_map>

NS_WTP_BEGIN
class WTSVariant;
class WTSCommodityInfo;
class WTSSessionInfo;
class EventNotifier; // 前向声明: 仅指针成员, 策略头不再暴露引擎实现头
NS_WTP_END

namespace futu
{

// 业务模块
class FutuPortfolio;
class FutuQuoter;
class SpreadOptimizer;
class OrderRouter;

class MarketDataContext;
class FutuRiskMonitor;
class ToxicFlowDetector;
class CorrelationManager;
class PerformanceMonitor;
class PerformanceAnalyzer;

class SpreadArbitrageManager;
class SelfTradePrevention;
class StrategyCoordinator;
class SignalAggregator; // 新增：信号聚合器
class AsyncArbitrageExecutor;
class SpreadArbitrageManager;
class UnifiedOrderTracker;
class CloseoutExecutor;

struct RiskAlert; // R1: handleRiskAlert 参数前向声明 (定义在 SpreadRiskManager.h)

// 综合信号组件
class TickTransactionInferer;
class SelfTradeCalibrator;

// R3 v2: BilateralQuoteStats 已下放到 FutuQuoter 内部，本头文件不再前向声明

/// 合约信息缓存 (移到命名空间级, 供 FutuConfigLoader 填充)
struct ContractInfo
{
    std::string code;
    /// yaml 原始合约码备份 (D1-02/CORE-14: 实盘用两段 EXCH.CODE 供 TraderAdapter::getContract 切首点查合约;
    /// 回测 HisDataReplayer 的 CodeHelper::extractStdCode 需要中间段为 pid 的三段 EXCH.pid.CODE 查 session 且 mocker 按订阅原串匹配)。
    std::string raw_code;
    double multiplier;
    double tick_size;
    double max_position;       // 单合约最大持仓（硬限制）
    double max_delta;          // 单合约 Delta 软限制（用于单合约 skew 计算）
    double target_position;    // 单合约目标持仓 (默认0，超过时主动平仓)
    uint32_t close_time;       // 全天收盘时间 (HHMMSS格式，白盘收盘)
    uint32_t night_close_time; // 夜盘收盘时间 (HHMM格式，0=无夜盘，如230=02:30, 100=01:00, 2300=23:00)
    double base_spread = 0.0;  ///< 2026-12-22 per-合约覆盖: >0 时优先于全局热参与全局 quoting.baseSpread (0=未覆盖)
    double base_qty = 0.0;     ///< 2026-12-22 per-合约覆盖: >0 时优先于全局热参与全局 quoting.baseQty (0=未覆盖)
};

/// 期货做市策略配置
///
/// 注意：模块参数已移至独立配置文件管理：
///   - SpreadOptimizer, AlphaEngine, ToxicityDetector, MarketState, AutoCancel
///     参数在 coordinator.yaml 的 modules 节点
///   - SpreadArbitrage 参数在 spread_arbitrage.yaml
///   - SelfTradePrevention 参数在 coordinator.yaml 的 modules 节点
struct FutuMmConfig
{
    std::string anchor_code;
    std::string anchor_raw_code; ///< yaml anchorCode 原串备份 (按最终 RTTI is_backtest 模式选择两段/原串)
    std::string coordinator_config;
    std::string spread_arbitrage_config;
    bool is_backtest = false;

    struct Portfolio
    {
        double max_delta;
        double hedge_ratio;
        Portfolio() : max_delta(50.0), hedge_ratio(1.0) {}
    } portfolio;

    struct Quoting
    {
        uint32_t num_levels;
        double base_spread;
        double base_qty;
        double level_qty_multiplier;
        double level_step;
        double sticky_threshold;
        double improve_retreat_ratio;
        double max_price_deviation;
        bool price_protection;
        double protect_ticks;
        bool use_bilateral_quote;
        double obligation_min_qty;
        double obligation_max_spread_ticks;
        // 已废弃兼容读取键 (仅保留解析与 ConfigAudit/HotParam 交叉上下文兼容; 新三模式内核不消费 obligation_level 混排角色)
        uint32_t obligation_level;
        double scout_qty; // scout 插件开启时的探测单手数 (固定整数手, 不衰减)

        // ---- 三主模式内核配置 ----
        QuoteMode quote_mode;                  // A=原生quote义务, B1=普通单义务(默认), B2=自由高频

        // ---- 可选 scout 探测插件 (A/B1/B2 均可选开启, 默认关闭; 成交强制连带撤主单) ----
        bool scout_enabled;
        double scout_offset_ticks;
        double scout_move_cancel_ticks;
        double scout_cancel_budget_ratio;

        // ---- 模式 A 报价对节奏保护 ----
        uint32_t quote_min_interval_ms;        // 两对新 quote 最小发单间隔 (ms)
        uint32_t quote_cancel_retry_ms;        // CancelPending 状态撤单重试间隔 (ms)

        Quoting()
            : num_levels(1), base_spread(2.0), base_qty(5.0), level_qty_multiplier(0.7), level_step(1.0),
              sticky_threshold(1.0), improve_retreat_ratio(2.0), max_price_deviation(20.0), price_protection(true),
              protect_ticks(1.0), use_bilateral_quote(false), obligation_min_qty(10.0),
              obligation_max_spread_ticks(10.0), obligation_level(0), scout_qty(1.0),
              quote_mode(QuoteMode::B1),
              scout_enabled(false), scout_offset_ticks(1.0), scout_move_cancel_ticks(2.0),
              scout_cancel_budget_ratio(0.6),
              quote_min_interval_ms(200), quote_cancel_retry_ms(500)
        {}
    } quoting;

    struct Risk
    {
        double max_exposure;
        double max_daily_loss;

        /// 频率/速率/仓位/delta 阈值 — 单一来源 (与 FutuRiskMonitor::RateLimits 共用)
        RiskRateLimits rate_limits;

        /// 恢复参数 — 2026-09-19③ 批次D: 复用 RecoveryConfig 类型 (仿 rate_limits 模式),
        /// assembler 整体拷贝注入 RiskMonitor, 消除 7 字段手拷与双默认值表
        RecoveryConfig recovery;

        Risk() : max_exposure(35000000.0), max_daily_loss(-200000.0) {}
    } risk;

    struct Closeout
    {
        uint32_t minutes_before; // 全天收盘前N分钟触发平仓
        bool flatten_position;
        uint32_t max_retries;
        uint32_t retry_interval_ms;
        uint32_t close_time;           // 全天收盘时间 (HHMMSS格式，白盘收盘)
        uint32_t night_close_time;     // 夜盘收盘时间 (HHMM格式，0=无夜盘)
        uint32_t night_minutes_before; // 夜盘收盘前N分钟触发平仓 (默认同minutes_before)
        // CloseoutExecutor 参数
        uint32_t drain_timeout_ms;   // Phase1 drain 超时
        double depth_ratio_passive;  // 被动档深度比例
        double depth_ratio_mid;      // 中间档深度比例
        double depth_ratio_aggr;     // 主动档深度比例
        uint32_t sweep_threshold_ms; // 距收盘多少ms进入SWEEP
        uint32_t sweep_ticks;        // SWEEP档越过对手价tick数
        bool use_fak;                // 是否使用FAK下单
        bool close_only;             // V10-R7e/P1-2e: close-only 模式 (remaining 截到 anchor 实际仓位, 不翻向开仓)
        // CORE-02/§6.5: CloseoutExecConfig 执行参数 (config.yaml closeout.* 可选覆盖, 默认与 CloseoutExecConfig 一致)
        bool hedge_delta_only = false;
        uint32_t max_batch_size = 20;
        uint32_t settle_quiesce_ms = 200;
        double max_slip_ticks = 20.0;
        uint32_t inflight_timeout_ms = 5000;
        uint32_t retry_backoff_ms = 200;
        Closeout()
            : minutes_before(5), flatten_position(true), max_retries(3), retry_interval_ms(5000), close_time(150000),
              night_close_time(0), night_minutes_before(5), drain_timeout_ms(3000), depth_ratio_passive(0.3),
              depth_ratio_mid(0.5), depth_ratio_aggr(0.8), sweep_threshold_ms(5000), sweep_ticks(3), use_fak(true),
              close_only(false)
        {}
    } closeout;

    struct Perf
    {
        uint64_t monitor_latency_threshold;
        bool enabled;
        uint32_t log_interval;
        uint32_t warn_threshold_ns;
        uint32_t critical_threshold_ns;
        // F-core P2(2026-09-17): 同通道告警日志限频 (ms, 默认 5min; 0=不限频)
        uint32_t alert_throttle_ms;
        Perf()
            : monitor_latency_threshold(100000), enabled(true), log_interval(1000), warn_threshold_ns(10000),
              critical_threshold_ns(50000), alert_throttle_ms(300000)
        {}
    } perf;

    // F-core P0-B(2026-09-18): 热路径日志闸门配置 (config.yaml 的 logging 段)
    //   热路径 [QUOTE]/[STICKY]/[REQUOTE]/[TOXIC]/[SIGNAL_DECOMP] 默认 1/10 采样,
    //   仅决定是否落日志, 不改变交易语义。
    struct Logging
    {
        bool hot_quote_enabled;
        uint32_t hot_quote_sample_every;
        Logging() : hot_quote_enabled(true), hot_quote_sample_every(10) {}
    } logging;

    struct Modules
    {
        bool use_spread_optimizer;
        bool use_toxicity_detector;
        bool use_performance_monitor;
        bool use_performance_analyzer;
        bool use_market_making;
        bool use_spread_arbitrage;
        bool use_async_arb_thread; // true=启动独立arb线程(实盘), false=主线程同步执行(回测)
        bool use_self_trade_prevention; ///< 自成交防护开关（唯一权威: coordinator.yaml modules.selfTradePrevention.enabled）
        Modules()
            : use_spread_optimizer(true), use_toxicity_detector(true),
              use_performance_monitor(false), use_performance_analyzer(false), use_market_making(true),
              use_spread_arbitrage(false), use_async_arb_thread(true), use_self_trade_prevention(true)
        {}
    } modules;

    struct OrderControl
    {
        uint32_t order_error_threshold;
        uint32_t max_orders;
        double max_pending_per_side; ///< Per-side max pending qty (0=disabled). When exceeded, drain that side.
        OrderControl()
            : order_error_threshold(10), max_orders(32), max_pending_per_side(30.0)
        {}
    } order_control;

    struct Monitor
    {
        bool enabled;               ///< MonitorBridge 总开关 (原 MonSvr 格式契约，仅供离线工具（FutuConsole 不读）)
        uint32_t flush_interval_ms; ///< stradata 落盘节流间隔
        Monitor() : enabled(false), flush_interval_ms(1000) {}
    } monitor;

    struct Ui
    {
        bool enabled;               ///< FutuConsole 桥开关 (params.ui.enabled, 默认开, 回测强制关)
        uint16_t port;              ///< 仅绑 127.0.0.1 端口 (MA 建议 8721, EC 建议 8722, 与期权 8710 错开)
        uint32_t interval_ms;       ///< 快照推送周期 ms (默认 1000, 夹取 500..5000)
        std::string token;          ///< 可选桥 token (空=回环免密; 中间件统一鉴权对外)
        Ui() : enabled(true), port(0), interval_ms(1000), token("") {} // 默认开桥且 port=0 自动分配（回测强制不开）
    } ui;

    struct HotParam
    {
        bool controlEnabled;         ///< params.hotparam.controlEnabled (默认 false，桥写热参总开关，fail-closed)
        bool restorePersisted;       ///< params.hotparam.restorePersisted (默认 true，重启从 JSON 快照恢复)
        bool allowRiskHotUpdate;     ///< params.hotparam.allowRiskHotUpdate (默认 false，禁 set_params 直写 risk_tier=1)
        std::string stateDir;        ///< params.hotparam.stateDir (默认 generated/param_store)
        std::string controlToken;    ///< params.hotparam.controlToken (桥 admin_auth 独立写口令，与查看 token 隔离)
        HotParam() : controlEnabled(false), restorePersisted(true),
                     allowRiskHotUpdate(false), stateDir("generated/param_store"), controlToken("") {}
    } hotparam;
};

/// 期货做市策略 - 作为 UFT 策略运行
class UftFutuMmStrategy : public UftStrategy
{
public:
    UftFutuMmStrategy(const char* id);
    virtual ~UftFutuMmStrategy();

    virtual const char* getName() override { return "FutuMM"; }
    virtual const char* getFactName() override { return "FutuStraFact"; }

    virtual bool init(WTSVariant* cfg) override;

    //==========================================================================
    // UFT 策略回调
    //==========================================================================

    virtual void on_init(IUftStraCtx* ctx) override;
    virtual void on_session_begin(IUftStraCtx* ctx, uint32_t uTDate) override;
    virtual void on_session_end(IUftStraCtx* ctx, uint32_t uTDate) override;

    virtual void on_tick(IUftStraCtx* ctx, const char* stdCode, WTSTickData* newTick) override;

    /// FutuUiBridge 1Hz 节流快照组装（仅桥启用时调用，在 on_tick _cb_mtx 内执行）
    void publishUiSnapshotIfDue(wtp::IUftStraCtx* ctx, uint64_t nowSteadyMs);
    void publishParamStateToBridge(bool force = false);   ///< 调用方在 _cb_mtx 内（桥未启用/非 live 直接返回）
    void drainLiveHotParamsLocked();                     ///< 调用方必须持有 _cb_mtx：drain 桥命令→执行→回执
    virtual void on_order_queue(IUftStraCtx* ctx, const char* stdCode, WTSOrdQueData* newOrdQue) override;
    virtual void on_order_detail(IUftStraCtx* ctx, const char* stdCode, WTSOrdDtlData* newOrdDtl) override;
    virtual void on_transaction(IUftStraCtx* ctx, const char* stdCode, WTSTransData* newTrans) override;

    virtual void on_trade(IUftStraCtx* ctx,
                          uint32_t localid,
                          const char* stdCode,
                          bool isLong,
                          uint32_t offset,
                          double vol,
                          double price) override;
    virtual void on_order(IUftStraCtx* ctx,
                          uint32_t localid,
                          const char* stdCode,
                          bool isLong,
                          uint32_t offset,
                          double totalQty,
                          double leftQty,
                          double price,
                          bool isCanceled) override;
    virtual void on_position(IUftStraCtx* ctx,
                             const char* stdCode,
                             bool isLong,
                             double prevol,
                             double preavail,
                             double newvol,
                             double newavail) override;

    virtual void on_channel_ready(IUftStraCtx* ctx) override;
    virtual void on_channel_lost(IUftStraCtx* ctx) override;

    /// 报单回报回调 - 处理报单错误（如保证金不足）
    virtual void on_entrust(uint32_t localid, bool bSuccess, const char* message) override;

    /// 撤单被拒回调 (CORE-06: UftStraContext 直接同步调用, 策略内自行持 _cb_mtx 后转 coordinator 按框架枚举分派)
    virtual void on_cancel_reject(uint32_t localid, WTSCancelRejectType type) override;

    /// 参数热更新回调
    virtual void on_params_updated() override;

    //==========================================================================
    // R1: 告警通道注入 (WtUftRunner 注入 EventNotifier;
    //   RiskMonitor 直达, ArbManager 经本策略层 handleRiskAlert 转发)
    //==========================================================================
    void setEventNotifier(wtp::EventNotifier* notifier);

    //==========================================================================
    // §20.4 测试钩子 (2026-10-21): 单测直达 private handleRiskAlert 及
    // 停机/报价门禁状态的受控观测通道。生产路径零调用、零开销。
    //==========================================================================
    /// 注入一笔 EMERGENCY 级 RiskAlert (等价 arb 线程回调), 走完整处置链
    void testInjectEmergencyAlert(double drawdown, double threshold);
    /// 观测: RiskMonitor 全局停机标志
    bool testIsTradingHalted() const;
    /// 观测: 报价门禁 (TradingState.qphase 驱动)
    bool testCanQuote() const;
    /// B-4 测试钩子 (非虚, 零虚表变化, 生产零调用): 设置/读取价格过期标志与访问内部 MM quoter 容器
    void testSetPriceStaleForTest(bool v) { _price_stale.store(v, std::memory_order_release); }
    bool testIsPriceStaleForTest() const { return _price_stale.load(std::memory_order_acquire); }
    wtp::wt_hashmap<std::string, std::unique_ptr<FutuQuoter>>& testQuotersForTest() { return _quoters; }

private:
    //==========================================================================
    // 内部方法
    //==========================================================================

    /// 初始化业务模块
    void initBusinessModules(wtp::IUftStraCtx* ctx);

    /// R1: 处理 SpreadArbitrageManager 的 RiskAlert 回调, 转发到 EventNotifier
    void handleRiskAlert(const RiskAlert& alert);

    /// CORE-12c: ARB EMERGENCY 命令在 _cb_mtx 域内的完整处置体 (drainPendingCommands 调用)
    void executeArbEmergencyLocked(double alert_value, const std::string& reason, wtp::IUftStraCtx* ctx);
    /// CORE-12c: 触发源消除且非 IRREVERSIBLE halt 时恢复 arb manager (与 RiskResume 链配合)
    void syncArbManagerWithHaltRecovery();

    /// 报价暂停条件恢复（ERROR 状态指数退避恢复 + 试探恢复）
    void handleQuotingAutoResume();
    /// 非 ERROR 正常报价持续 30s 无拒单后清零熔断轮数与错误计数
    void maybeDecayErrorQuotingState();

    /// 更新行情数据（markToMarket + correlation + hedge_ratio）
    void handleMarketDataUpdate(const char* stdCode, WTSTickData* tick, double mid);

    /// 行情积压阶梯更新 (从 on_tick 抽取以便受控单测): 实盘按真实墙钟-replay offset 最小滤波;
    /// 回测为同步回放无队列积压, 恒保持 backlog=0 (不读真实时钟触发降级)。
    void updateBacklogGauge();

    /// LeadLag 跨合约数据推送
    void handleLeadLagPush(const char* stdCode, WTSTickData* tick, double mid);

    /// Coordinator 主处理 + closeout 执行驱动
    void handleCoordinatorTick(IUftStraCtx* ctx, const char* stdCode, WTSTickData* tick, uint64_t now_ms = 0);

    /// M1/M2: 订单终结统一幂等清理 (拒单路径无 on_order 回调, router 活跃表/
    /// pair 映射与 tracker 订单会永久泄漏 -> closeout inflight 守卫卡死/util 虚高)。
    /// onOrderDone/untrackOrder 对不存在 id 均 no-op。
    void finalizeOrder(uint32_t localid);

    /// §4.5-2: 静态合约 owner 表只移除 owner==本实例 id() 的条目
    void releaseOwnedContractOwners();

    /// CORE-09: 向 FutuUiBridge 推送 risk_alert 事件 (code=alertType, text 带 sid= 前缀); 无锁有界队列, 线程安全
    void pushRiskAlertToBridge(const std::string& alert_type, const std::string& detail);

    /// CORE-03: 拒单 localid 伴生识别与首 ack 去重 (_cb_mtx 内调用)
    void recordRejectLocalId(uint32_t localid);
    bool consumeRejectLocalId(uint32_t localid); // 非破坏性查询近 4096 拒单 localid (识别重复伪撤)

private:
    friend class FutuModuleAssembler;
    friend class FutuRuntimeOps;
    /// 单元测试受控观测/装配通道 (仅测试二进制定义, 生产零调用)
    friend struct FutuMmLifecycleTestAccess;
    /// 回测时钟与首拍 preclose 单测受控观测通道 (仅测试二进制定义, 生产零调用)
    friend struct FutuBtClockTestAccess;

    //==========================================================================
    // 成员声明顺序契约 (§4.4 C++ 逆序析构: 先声明者后析构, 后声明者先析构!)
    //   1) 本组 (_cb_mtx / 停机标志 / _trading_state / _config / _hot_mgr / 运行时状态) 最先声明、最后析构,
    //      保证所有引用它们的组件析构时锁与状态对象仍然存活;
    //   2) _risk_monitor / _portfolio / _order_tracker / _order_router / _spread_arb_manager 等核心属主居中;
    //   3) 桥/执行器/编排器/协调器后声明 -> 先析构; 其中 _async_arb 声明在 _arb_bridge / _order_router /
    //      _spread_arb_manager 之后 -> _async_arb 最先析构 (成员析构期 stop+join 先于上述被引用对象销毁)。
    //==========================================================================

    // ---- 1. 锁、生命周期标志、共享状态与热参内核 (最后析构) ----
    std::recursive_mutex _cb_mtx; // 回调串行化大锁, 保留不拆
    std::atomic<bool> _shutting_down{false};
    std::atomic<bool> _startup_aborted{false};
    std::atomic<bool> _init_failed{false};

    FutuMmConfig _config;

    struct SessionCache
    {
        wtp::WTSCommodityInfo* commInfo;
        wtp::WTSSessionInfo* sessInfo;

        SessionCache() : commInfo(nullptr), sessInfo(nullptr) {}
        SessionCache(wtp::WTSCommodityInfo* c, wtp::WTSSessionInfo* s) : commInfo(c), sessInfo(s) {}
    };
    wtp::wt_hashmap<std::string, SessionCache> _session_cache;
    std::vector<ContractInfo> _contract_infos;

    struct MidSlot
    {
        std::atomic<double> v{0.0};
    };

    // V8-R6 命令队列控制块 (声明靠前 -> 晚于组件析构; post 端只短暂持 _cmd_mtx, 不碰 _cb_mtx)
    struct PendingCommand
    {
        enum class Type : uint8_t
        {
            ChannelReady,
            ChannelLost,
            SessionBegin,
            SessionEnd,
            ArbEmergency
        };
        Type type;
        uint32_t uTDate = 0;
        double alert_value = 0.0;
        std::string reason;
    };
    void postCommand(PendingCommand::Type type, uint32_t uTDate, double alert_value = 0.0, const std::string& reason = std::string());
    void drainPendingCommands(wtp::IUftStraCtx* ctx, bool session_domain);

    std::mutex _cmd_mtx;
    std::vector<PendingCommand> _pending_cmds;
    std::atomic<bool> _cmd_has_pending{false};
    std::atomic<uint8_t> _cmd_executing{0};

    TradingState _trading_state;
    std::unordered_map<std::string, std::pair<double, double>> _per_contract_quotes;
    FutuHotParamManager _hot_mgr;

    // 运行状态 (原子量为主; 非原子字段仅在 _cb_mtx 内读写)
    std::atomic<bool> _channel_ready{false};
    uint64_t _channel_lost_since_ms{0};
    uint64_t _last_channel_dark_warn_ms{0};
    std::atomic<bool> _price_stale{false};
    IUftStraCtx* _main_ctx = nullptr;
    std::atomic<uint32_t> _session_tdate{0};

    std::atomic<uint32_t> _order_error_count{0};
    std::atomic<uint64_t> _quoting_paused_since{0};
    std::atomic<uint32_t> _error_pause_streak{0};         ///< 连续进入 ERROR 的熔断轮数 (退避指数基准)
    std::atomic<uint64_t> _last_order_error_steady_ms{0}; ///< 最近一次拒单的时钟戳 (默认 steady ms; _error_decay_replay_clock 下为回放 ms)
    bool _error_decay_replay_clock = false; ///< 装配层回测模式置 true: 30s 无错衰减写读统一用 _exchange_time_ms 回放域 (实盘恒 false)
    std::atomic<bool> _arb_disabled_by_emergency{false};  ///< arb manager/executor 是否被 EMERGENCY 禁用

    std::vector<RiskViolation> _violations_buf;
    TdSpiLogQueue _tdspi_log_queue;
    std::atomic<uint64_t> _tdspi_logs_dropped{0};
    void drainTdSpiLogs();

    std::atomic<bool> _portfolio_ctx_dirty{true};
    uint32_t _tick_count{0};
    uint32_t _param_update_interval{100};
    std::atomic<uint64_t> _ui_next_pub_ms{0};
    std::atomic<uint64_t> _ui_last_pub_steady_ms{0}; ///< 最近一次快照实际成功发布的 steady ms (快照防冻结)
    std::atomic<uint64_t> _ui_last_tick_steady_ms{0};
    uint64_t _ui_last_tick_wall_ms[UI_MAX_CONTRACTS] = {};
    uint64_t _trade_log_count = 0;
    std::atomic<uint64_t> _exchange_time_ms{0};
    int64_t _backlog_offset_min_ms = std::numeric_limits<int64_t>::max();
    uint64_t _tsc_tick0 = 0;
    bool _is_backtest = false;

    std::atomic<bool> _closeout_timer_stop{false};
    std::thread _closeout_timer_thread;               // 析构函数体内先 join, 成员析构时恒非 joinable
    std::atomic<wtp::IUftStraCtx*> _timer_ctx{nullptr};
    std::atomic<uint64_t> _last_tick_wall_ms{0};
    bool _closeout_failed_final_alerted = false;      // 仅 _cb_mtx 内访问 (timer 兜底告警边沿)

    // CORE-03: 拒单伴生识别与首 ack 去重集合 (均只在 _cb_mtx 内访问)
    std::deque<uint32_t> _rejected_ids_fifo;
    std::unordered_set<uint32_t> _rejected_ids_set;
    // 已消费的拒单伴生 localid 有界窗口 (不污染 _rejected_ids_set 消费即清的契约, 专门识别第二次及以后的重复伪撤回调)
    std::deque<uint32_t> _consumed_reject_ids_fifo;
    std::unordered_set<uint32_t> _consumed_reject_ids_set;
    std::deque<uint32_t> _ack_ids_fifo;
    std::unordered_set<uint32_t> _ack_ids_set;

    // CORE-07: 通道恢复 zombie 撤单同步失败后保留 tracker/quoter 槽位并持续补撤的 id 清单 (_cb_mtx 内)
    std::vector<uint32_t> _channel_cancel_resweep_ids;
    uint64_t _last_cancel_resweep_steady_ms{0};

    void closeoutTimerLoop();

    // ---- 2. 核心风险/账本/跟踪/监控属主 ----
    std::unique_ptr<FutuRiskMonitor> _risk_monitor;
    std::unique_ptr<FutuPortfolio> _portfolio;
    std::unique_ptr<UnifiedOrderTracker> _order_tracker;
    std::unique_ptr<PerformanceMonitor> _performance_monitor;
    std::unique_ptr<PerformanceAnalyzer> _perf_analyzer;
    std::unique_ptr<CorrelationManager> _correlation_manager;
    std::unique_ptr<SelfTradeCalibrator> _self_trade_calibrator;
    std::unique_ptr<ToxicFlowDetector> _toxicity_detector;

    wtp::EventNotifier* _event_notifier = nullptr;
    std::unordered_map<std::string, int64_t> _arb_alert_last_ms;
    std::atomic_flag _arb_alert_lock = ATOMIC_FLAG_INIT;

    // ---- 3. 引用第 1/2 组指针的业务模块 (声明在第 1/2 组之后 -> 先于第 1/2 组析构) ----
    std::unique_ptr<OrderRouter> _order_router;
    wtp::wt_hashmap<std::string, std::unique_ptr<FutuQuoter>> _quoters;
    wtp::wt_hashmap<std::string, std::unique_ptr<SpreadOptimizer>> _spread_optimizers;
    std::unique_ptr<SpreadArbitrageManager> _spread_arb_manager;
    std::unique_ptr<CloseoutExecutor> _closeout_executor;
    std::unique_ptr<SelfTradePrevention> _stp;
    std::unordered_map<std::string, std::unique_ptr<MarketDataContext>> _market_data;
    std::unordered_map<std::string, std::unique_ptr<SignalAggregator>> _signal_aggregators;

    // ---- 4. 桥 / 执行器 / 编排器 / 协调器 (声明在后 -> 先析构) ----
    ArbExecutionBridge _arb_bridge;                    // 声明在 _async_arb 之前 -> 晚于 _async_arb 析构
    std::unique_ptr<AsyncArbitrageExecutor> _async_arb;  // 声明在 _arb_bridge/_order_router/_spread_arb_manager 之后 -> 先析构
    RiskLiquidator _liquidator;
    CloseoutOrchestrator _closeout_orch;
    std::unique_ptr<StrategyCoordinator> _coordinator;

    /// 监控数据桥 (原 MonSvr 格式契约，仅供离线工具（FutuConsole 不读）; 先于 _portfolio 析构)
    MonitorBridge _mon_bridge;
    /// FutuConsole 只读实时 UI 桥 (127.0.0.1 JSON Lines; 先于 _risk_monitor 析构, sink 已先断开)
    FutuUiBridge _ui_bridge;
};

} // namespace futu
