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

#include "../Includes/UftStrategyDefs.h"
#include "../Includes/FasterDefs.h"
#include "SpreadArbitrageTypes.h"
#include "SpreadOptimizer.h"
#include "TradingState.h"
#include "FutuRiskMonitor.h"
#include "FutuHotParamManager.h"
#include "RiskLiquidator.h"
#include "TdSpiOffload.h"
#include <atomic>  // C11: TdSpi log offload queue
#include "CloseoutOrchestrator.h"
#include "ArbExecutionBridge.h"
#include "MonitorBridge.h"
#include "FutuUiBridge.h"
#include <string>
#include <vector>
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
        // v3 软风控参数
        double qty_decay_factor;
        double obligation_min_qty;
        double obligation_max_spread_ticks;
        // v7.2 scout 多层结构: 自由探测层(level<obligationLevel)居最优价小qty,
        //   义务层退居 obligationLevel 档大qty; scout 成交即撤同侧义务层
        uint32_t obligation_level;
        double scout_qty;
        Quoting()
            : num_levels(1), base_spread(2.0), base_qty(5.0), level_qty_multiplier(0.7), level_step(1.0),
              sticky_threshold(1.0), improve_retreat_ratio(2.0), max_price_deviation(20.0), price_protection(true),
              protect_ticks(1.0), use_bilateral_quote(false), qty_decay_factor(2.0), obligation_min_qty(10.0),
              obligation_max_spread_ticks(10.0), obligation_level(0),
              scout_qty(1.0)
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
        bool enabled;               ///< MonitorBridge 总开关 (WtMonSvr GUI 数据桥)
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

private:
    //==========================================================================
    // 内部方法
    //==========================================================================

    /// 初始化业务模块
    void initBusinessModules(wtp::IUftStraCtx* ctx);

    /// R1: 处理 SpreadArbitrageManager 的 RiskAlert 回调, 转发到 EventNotifier
    void handleRiskAlert(const RiskAlert& alert);

    /// 处理跨期价差套利信号

    /// 处理套利成交回报
    //==========================================================================
    // on_tick 子函数 (P2-1a: 从 on_tick 拆出)
    //==========================================================================

    /// 报价暂停条件恢复（ERROR 状态指数退避恢复）
    void handleQuotingAutoResume();

    /// 更新行情数据（markToMarket + correlation + hedge_ratio）
    void handleMarketDataUpdate(const char* stdCode, WTSTickData* tick, double mid);

    /// LeadLag 跨合约数据推送
    void handleLeadLagPush(const char* stdCode, WTSTickData* tick, double mid);

    /// Coordinator 主处理 + closeout 执行驱动
    void handleCoordinatorTick(IUftStraCtx* ctx, const char* stdCode, WTSTickData* tick, uint64_t now_ms = 0);

    /// M1/M2: 订单终结统一幂等清理 (拒单路径无 on_order 回调, router 活跃表/
    /// pair 映射与 tracker 订单会永久泄漏 -> closeout inflight 守卫卡死/util 虚高)。
    /// onOrderDone/untrackOrder 对不存在 id 均 no-op。
    void finalizeOrder(uint32_t localid);

private:
    FutuMmConfig _config;

    /// 5A-3: 模块装配器 (initBusinessModules 外移, 引用别名绑定下列成员)
    friend class FutuModuleAssembler;
    /// 5A-3: 运行时事件处理 (on_trade/on_channel_ready 外移)
    friend class FutuRuntimeOps;

    //==========================================================================
    // 业务模块实例
    //==========================================================================

    /// 组合风险管理（持仓、Delta、倾斜、对冲）
    std::unique_ptr<FutuPortfolio> _portfolio;

    /// 相关性管理器 (全局多合约)
    std::unique_ptr<CorrelationManager> _correlation_manager;

    /// 多档位报价引擎（每合约一个）
    wtp::wt_hashmap<std::string, std::unique_ptr<FutuQuoter>> _quoters;

    /// GLFT价差优化器（每合约一个）
    wtp::wt_hashmap<std::string, std::unique_ptr<SpreadOptimizer>> _spread_optimizers;

    /// 统一订单跟踪器 (FutuQuoter, AutoCancelPolicy, SelfTradePrevention 共享)
    std::unique_ptr<UnifiedOrderTracker> _order_tracker;

    /// 策略协调器 (核心处理流水线)
    std::unique_ptr<StrategyCoordinator> _coordinator;

    std::unordered_map<std::string, std::unique_ptr<MarketDataContext>> _market_data;

    /// 信号聚合器 (新信号架构)
    std::unordered_map<std::string, std::unique_ptr<SignalAggregator>> _signal_aggregators;

    /// 风险监控
    std::unique_ptr<FutuRiskMonitor> _risk_monitor;

    /// R1: EventNotifier 指针 (WtUftRunner 注入; RiskMonitor 直达 + ArbManager 回调转发)
    wtp::EventNotifier* _event_notifier = nullptr;

    // 2026-08-26: arb 告警节流 —— 持续态 WARNING (如相关性破裂) 由 arb 评估循环
    // 每 tick 触发一次, 2026-08-26 实测单日 3.4 万行刷爆日志且监控失效。
    // 按 pair+type 键控 60s 节流; CRITICAL/EMERGENCY 不节流 (实时性优先)。
    // 回调来源: live=arb 线程 / sync 模式=策略线程, 自旋锁保护。
    std::unordered_map<std::string, int64_t> _arb_alert_last_ms;
    std::atomic_flag _arb_alert_lock = ATOMIC_FLAG_INIT;

    /// 收盘平仓编排器 (closeout 驱动职责, 架构重构 C3)
    CloseoutOrchestrator _closeout_orch;

    /// 渐进式收盘对冲执行器 (urgency-driven)
    std::unique_ptr<CloseoutExecutor> _closeout_executor;

    /// 毒性检测器 (VPIN)
    std::unique_ptr<ToxicFlowDetector> _toxicity_detector;

    //==========================================================================
    // 综合信号组件 (for markets without L2 transaction data)
    //==========================================================================

    /// 自身成交校准器
    std::unique_ptr<SelfTradeCalibrator> _self_trade_calibrator;
    //==========================================================================
    // 性能监控
    //==========================================================================

    /// 性能监控
    std::unique_ptr<PerformanceMonitor> _performance_monitor;

    /// 绩效分析器
    std::unique_ptr<PerformanceAnalyzer> _perf_analyzer;

    /// 监控数据桥 (WtMonSvr GUI: stradata/funds.csv 异步落盘, 默认关)
    MonitorBridge _mon_bridge;

    /// FutuConsole 只读实时 UI 桥 (127.0.0.1 JSON Lines, 默认关; 独立线程无命令通道)
    FutuUiBridge _ui_bridge;

    /// 跨期价差套利管理器
    std::unique_ptr<SpreadArbitrageManager> _spread_arb_manager;

    /// 自成交防护模块
    std::unique_ptr<SelfTradePrevention> _stp;

    /// 统一下单路由器 (套利/对冲/平仓)
    std::unique_ptr<OrderRouter> _order_router;

    /// 异步套利执行器
    std::unique_ptr<AsyncArbitrageExecutor> _async_arb;

    /// 套利执行桥 (套利下单编排/残腿对冲/快照同步, 架构重构 C4)
    ArbExecutionBridge _arb_bridge;

    //==========================================================================
    // V8-R6/WS-E: 罕见重操作命令化 (channel/session 跨模块序列)
    //   发布-单飞消费模型: 回调入口只 post + drain(自旋标志快速路径);
    //   大锁基线下 post 后同回调内 claim 必然成功 => 行为与旧内联逐比特一致
    //   (§20.7: none 双模式已退役, FUTU_CB_LOCK_BIG 宏删除, 大锁无条件化)。
    //   V8-R6 收官修订(属主域拆分):
    //   - Channel 类命令属 Td 域 (触达的 _violations_buf 等均为 Td 专属/自锁状态):
    //     发布者即 TdSpi 线程, 允许自 drain => 行情静默期无滞留;
    //     Td 检查点 (on_trade/on_order/on_entrust) 兜底。
    //   - Session 类命令属 Md 域 (onSessionBegin/End 触达 coordinator resetSession/
    //     quote_chain 等 Md 属主无锁状态): 由 on_tick (Md) 检查点消费 ——
    //     session 切换后必有 tick 流入, 无静默期滞留。
    struct PendingCommand
    {
        enum class Type : uint8_t
        {
            ChannelReady,
            ChannelLost,
            SessionBegin,
            SessionEnd
        };
        Type type;
        uint32_t uTDate;
    };
    void postCommand(PendingCommand::Type type, uint32_t uTDate);
    /// session_domain=true 只消费 Session 类命令 (Md 检查点); false 只消费
    /// Channel 类 (Td 检查点/发布者自 drain)。他域命令留队, 由属主检查点消费。
    void drainPendingCommands(wtp::IUftStraCtx* ctx, bool session_domain);

    std::mutex _cmd_mtx;
    std::vector<PendingCommand> _pending_cmds;         // 仅 _cmd_mtx 内触碰
    std::atomic<bool> _cmd_has_pending{false};          // 快速路径标志 (release/acquire)
    std::atomic<uint8_t> _cmd_executing{0};             // 单飞 claim

    std::vector<RiskViolation> _violations_buf; // 风控违规复用缓冲 (严格 TdSpi 专属: processTradeFill/onEntrust;
                                                //   V8-R6 收官: onChannelReady 恢复序列已改局部缓冲 ——
                                                //   拆大锁后该序列可能由 MdSpi 检查点 drain 执行。
                                                //   coordinator 有独立成员供 MdSpi checkRisk, 双缓冲零共享)

    //==========================================================================
    // 辅助数据
    //==========================================================================

    // 合约信息缓存 (ContractInfo 已移至命名空间级)
    std::vector<ContractInfo> _contract_infos;

    // 当前 tick 中间价缓存 (v7.6: init 定码预填, 值原子; MdSpi 写/TdSpi 读,
    //   init 后 map 结构不可变 — unordered_dense rehash 需移动元素, 原子值不可移动
    //   故用 unique_ptr 包装)
    struct MidSlot
    {
        std::atomic<double> v{0.0};
    };
    // V8-R4: _last_mid 副本已删, 单一属主 StrategyCoordinator (getLastMid)

    // v7.4 P0-2: 回调串行化锁 — 框架源码核实实盘回调非单线程:
    //   on_tick 系列=CTP MdSpi 线程, on_trade/on_order/on_entrust=CTP TdSpi
    //   线程, on_session_end(盘中)=RtTicker 定时线程, 均同步直达策略无队列。
    //   回测单线程, 此锁恒无竞争 ~20ns; 实盘竞争仅发生在成交/ tick 同时刻。
    //   recursive: 防回调路径嵌套(如实盘 on_trade 内 stra_buy 的同步回执)。
    //
    // V8-R4/P0-3: FUTU_CALLBACK_LOCK=0 细粒度开关已删 (≥6 处假无锁, 生产恒用
    // 大锁; 细粒度化需先建跨线程写点清单逐项加锁 -- 见 DIAGNOSTIC_REPORT_V8(已归档 docs/archive/)
    std::recursive_mutex _cb_mtx;

    // P0-1 (v7.4): 统一强平/减仓原语 (无状态, setDeps 即用)
    RiskLiquidator _liquidator;

    // C11: SPSC queue for deferring TdSpi fill-path logs to tick path
    TdSpiLogQueue _tdspi_log_queue;
    std::atomic<uint64_t> _tdspi_logs_dropped{0};  // C11: queue-full drop counter
    void drainTdSpiLogs();

    // 交易时段信息缓存（初始化时一次性缓存，避免每次 tick 重复查询）
    struct SessionCache
    {
        wtp::WTSCommodityInfo* commInfo;
        wtp::WTSSessionInfo* sessInfo;

        SessionCache() : commInfo(nullptr), sessInfo(nullptr) {}
        SessionCache(wtp::WTSCommodityInfo* c, wtp::WTSSessionInfo* s) : commInfo(c), sessInfo(s) {}
    };
    wtp::wt_hashmap<std::string, SessionCache> _session_cache;

    // PortfolioContext 缓存（避免每tick分配）
    mutable std::atomic<bool> _portfolio_ctx_dirty{true}; // v7.6: MdSpi/TdSpi 双写

    // 运行状态 (v7.6: 全部原子化 — MdSpi/TdSpi 跨线程读写)
    std::atomic<bool> _channel_ready{false};
    uint64_t _channel_lost_since_ms{0};     ///< 19.26 F1: 通道未就绪起点(墙钟ms), onChannelLost 写入
    uint64_t _last_channel_dark_warn_ms{0}; ///< 19.26 F1: dark 告警节流时间戳
    std::atomic<bool> _price_stale{false}; ///< P1-4: 价格过期标志（channel恢复后到首tick之间）
    TradingState _trading_state;           // 统一交易状态（替代5个bool）

    // 保存ctx指针，供on_entrust等无ctx回调使用
    IUftStraCtx* _main_ctx = nullptr;

    // 风险控制状态（由 FutuRiskMonitor 管理）
    // V8-R6 收官: _blocked_contracts 已删除 —— 写-only 死字段 (全项目仅 3 处
    // clear()、零读者), ticker/Td/channel 三线程并发 clear 在拆大锁后是形式 UB,
    // 删除优于加锁。封锁语义由 TradingState long_blocked/short_blocked 承担。

    // 下单错误处理（统一处理所有下单错误）
    std::atomic<uint32_t> _order_error_count{0}; // 连续下单错误计数 (v7.6 原子)
    // order_error_threshold: use _config.order_control.order_error_threshold directly
    std::atomic<uint64_t> _quoting_paused_since{0}; // ERROR qphase 开始时间戳(ms)，0=未暂停

    // 收盘前平仓状态 (now managed by FutuRiskMonitor state machine)

    // 参数调优计数器
    uint32_t _tick_count; // Tick计数器
    std::atomic<uint64_t> _ui_next_pub_ms{0};         ///< 下次快照节流 steady ms（原子：定时器无锁预读 + _cb_mtx 内更新）
    std::atomic<uint64_t> _ui_last_tick_steady_ms{0}; ///< 最近一次 tick 的 steady ms（供静默期兜底心跳门控）
    uint64_t _ui_last_tick_wall_ms[UI_MAX_CONTRACTS] = {}; ///< 各合约最近 tick epoch ms（索引=_contract_infos 下标）
    uint64_t _trade_log_count = 0; // 12-06 U2-6: 成交采样计数 (原 FutuRuntimeOps 函数级
                                   // static, ao/ec 双实例共享导致采样口径失真, 收编为成员)
    std::atomic<uint64_t> _exchange_time_ms{
        0}; // v7.1: 最近 tick 的 replay 时间 (actiondate/actiontime 推出, 跨日单调; 节流统一时间基准)
            // v7.6 原子: MdSpi 每 tick 写, TdSpi 读 (quote→fill 延迟/recordFill/untrack)
    // 12-06 U3.5: 积压检测 offset 最小滤波基准 (墙钟−replay; min=无积压基准,
    // session begin 重置; 仅 on_tick/_cb_mtx 内读写)
    int64_t _backlog_offset_min_ms = std::numeric_limits<int64_t>::max();
    uint64_t _tsc_tick0 = 0;         // P0: on_tick 入口 rdtsc (perf monitor 启用时), tick-to-quote 全链路测量
    bool _is_backtest = false;       // 回测标志: on_trade 中只撤不挂(避免 _orders 迭代器失效)
    uint32_t _param_update_interval; // 参数更新间隔(ticks)

    //==========================================================================
    // 热更新参数（运行时可修改，无需重启）
    // 仅包含直接影响报价价格计算的参数
    // 仓位管理/风控/对冲等参数需重启生效
    //==========================================================================
    // 热更新参数 (已拆分至 FutuHotParamManager, 架构重构 C2)
    //==========================================================================
    FutuHotParamManager _hot_mgr;
    // 2026-12-22: 显式 per-合约报价覆盖表 (code -> (base_spread, base_qty), 仅收录 >0 的显式配置项)
    // 生命周期随策略, 供 FutuHotParamManager::Targets 指针引用
    std::unordered_map<std::string, std::pair<double, double>> _per_contract_quotes;

    // 2026-12-22: closeout 定时器兜底 (修正版) —— 不走 _pending_cmds 队列, timer 线程
    // 以 try_lock 获取回调大锁 _cb_mtx 后直接执行 (与 on_tick/on_order/on_trade 严格串行,
    // 队列零堆积, 行情与订单双静默期也 100% 执行)。
    std::atomic<bool> _closeout_timer_stop{false};
    std::thread _closeout_timer_thread;
    std::atomic<wtp::IUftStraCtx*> _timer_ctx{nullptr};
    std::atomic<uint64_t> _last_tick_wall_ms{0}; // 心跳门控: 最近一次真实 on_tick 的墙钟(epoch ms)
    void closeoutTimerLoop();
};

} // namespace futu
