/*!
 * \file SpreadArbitrageManager.h
 * \brief Main Manager for Cross-Term Spread Arbitrage System
 *
 * Coordinates all spread arbitrage components:
 *   - Spread calculation and monitoring
 *   - Strategy signal generation
 *   - Risk management
 *   - Order execution coordination
 *
 * Part of WtFutuCore - Futures High-Frequency Market Making Engine
 */
#pragma once

#include "arb/SpreadArbitrageTypes.h"
#include "arb/AsyncArbitrageExecutor.h" // F-core P1-4 阶段 2: asyncExecutor yaml 入口 (AsyncArbConfig)
#include "arb/SpreadCalculator.h"
#include "arb/SpreadRiskManager.h"
#include "arb/strategies/MeanReversionStrategy.h"
#include "arb/strategies/TrendFollowingStrategy.h"
#include "arb/strategies/PairsTradingStrategy.h"
#include "arb/strategies/StatisticalArbStrategy.h"
#include "arb/MarketMakingEnhancer.h"
#include "arb/CrossLegContext.h"
#include "../../Includes/FasterDefs.h"
#include <memory>
#include <mutex>
#include <unordered_set>
#include <unordered_map>
#include <vector>
#include <functional>
#include <atomic>

NS_WTP_BEGIN
class WTSTickData;
class WTSVariant;
NS_WTP_END

namespace futu
{

// Forward declaration: SpreadArbMgr uses Portfolio as SSOT for derived positions.
// Defined in FutuPortfolio.h; we only need the pointer type here.
class FutuPortfolio;

//==============================================================================
// Arbitrage Manager Configuration
//==============================================================================

struct SpreadArbitrageConfig
{
    // General settings
    bool enabled;               ///< Enable spread arbitrage
    bool enhance_market_making; ///< Enable MM enhancement

    // Strategy selection
    ArbitrageStrategy primary_strategy;

    // Portfolio settings
    double max_total_position; ///< Maximum total position
    uint32_t max_pairs;        ///< Maximum number of pairs

    // Signal settings
    double min_signal_confidence; ///< Minimum confidence for execution
    uint32_t signal_cooldown_ms;  ///< Cooldown between signals

    // Integration settings

    // A10: 开仓信号最低利润门槛 (ticks), 语义 = 2×(taker_spread+fee) - maker_rebate (见 ARB_SELF_CLOSE_DESIGN §4.4)
    // 经 setMinProfitThreshold 接线到 AsyncArbitrageExecutor (价格调整成本超过此阈值则拒单)
    double min_profit_threshold_ticks;

    // §20.9 批 3(2026-11-12): 原 assembler 硬编码魔数配置化 (默认=现值, 行为零变化)
    uint32_t in_flight_timeout_ms;       ///< B-3 in_flight 单超时 (yaml: inFlightTimeoutMs, 默认 120000)
    double   fallback_max_total_position;///< 配置文件加载失败时的兜底总仓位 (yaml: fallbackMaxTotalPosition, 默认 20.0)

    SpreadArbitrageConfig()
        : enabled(true), enhance_market_making(true),
          primary_strategy(ArbitrageStrategy::MEAN_REVERSION), max_total_position(50.0), max_pairs(10),
          min_signal_confidence(0.3), signal_cooldown_ms(1000),
          min_profit_threshold_ticks(1.0),
          in_flight_timeout_ms(120000), fallback_max_total_position(20.0)
    {}
};

//==============================================================================
// Strategy Instance
//==============================================================================

struct StrategyInstance
{
    std::string pair_id;
    ArbitrageStrategy strategy_type;

    /// 策略插件列表 (hybrid 模式可多个, 单策略模式取 front)
    /// 替代原先 4 个类型成员 + else-if 链, 新增策略无需改本结构
    std::vector<std::unique_ptr<ISpreadStrategy>> strategies;

    StrategyInstance() = default;
    StrategyInstance(StrategyInstance&&) = default;
    StrategyInstance& operator=(StrategyInstance&&) = default;
};

//==============================================================================
// Signal Callback Types
//==============================================================================

/// Callback for spread signals
using SpreadSignalCallback = std::function<void(const SpreadSignal&)>;

/// Callback for risk alerts
using RiskAlertCallback = std::function<void(const RiskAlert&)>;

/// Callback for quoting adjustments

//==============================================================================
// Spread Arbitrage Manager
//==============================================================================

class SpreadArbitrageManager
{
public:
    SpreadArbitrageManager();
    ~SpreadArbitrageManager() = default;

    //==========================================================================
    // Configuration
    //==========================================================================

    void setConfig(const SpreadArbitrageConfig& config)
    {
        _config = config;
        _enabled_atomic.store(config.enabled, std::memory_order_release);
        _halt_new_signals.store(!config.enabled, std::memory_order_release);
    }

    void setRiskConfig(const SpreadRiskConfig& cfg)
    {
        _risk_config = cfg;
        if (_risk_manager)
            _risk_manager->setConfig(cfg);
    }

    /// v7.1: 注入 replay 时钟 (overshoot 冷却等跨线程时间判定统一基准;
    /// 回测墙钟冷却随机器速度漂移 → 不可复现). atomic 因 arb 线程读.
    void setNowMs(uint64_t ms) { _now_ms.store(ms, std::memory_order_relaxed); }
    const SpreadArbitrageConfig& getConfig() const { return _config; }

    /// F-core P1-4 阶段 2(2026-09-19): 异步套利执行器配置 (权威 = spread_arbitrage.yaml `asyncExecutor` 节;
    ///   缺省时保持 AsyncArbConfig 编译期默认 ⇒ 行为不变)。此前该配置无 yaml 入口 (已知无入口键)。
    const AsyncArbConfig& asyncExecutorConfig() const { return _async_exec_cfg; }

    /// Load configuration from YAML file
    /// @param config_file Path to spread_arbitrage.yaml
    /// @return true if successful, false otherwise
    bool loadConfig(const std::string& config_file);

    /// B-1 / D1-02b: 从已加载 (可预先归一化 pair leg1/leg2) 的 YAML 根 variant 解析配置。
    /// 与 loadConfig 共用唯一解析主体 (默认值 / statistical 全局默认继承 / pair_id 逐字一致)。
    /// 不接管 root 所有权 (调用方负责 release)。
    /// @param root 含 spread_arbitrage 节的 YAML 根节点
    /// @param source_path 源路径标签 (审计源名 spread_arbitrage.yaml[<source_path>] 与日志用)
    bool loadConfigVariant(wtp::WTSVariant* root, const std::string& source_path = std::string());

    /// Set expiry date callback for risk manager
    void setExpiryDateCallback(ExpiryDateCallback callback);

    /// Set current trading date for expiry calculation
    void setCurrentDate(uint32_t current_date);

    //==========================================================================
    // Spread Pair Management
    //==========================================================================

    /// Add a spread pair for trading
    bool addSpreadPair(const SpreadPairConfig& pair_config);

    /// Remove a spread pair
    void removeSpreadPair(const std::string& pair_id);

    /// Get all configured pairs
    std::vector<std::string> getSpreadPairs() const;

    //==========================================================================
    // Data Input
    //==========================================================================

    /// Process incoming tick
    /// V8-A1: 乘数死参数删除 — 乘数是合约静态属性, 由 pair 配置经
    /// setLegMultipliers 装配进 calculator, 不应逐 tick 传递。
    void onTick(const std::string& code, double price, uint64_t timestamp, double bid = 0, double ask = 0,
                uint32_t wall_hms = 0, uint32_t wall_date = 0);

    //==========================================================================
    // Signal Generation
    //==========================================================================

    /// Generate signals for all pairs
    std::vector<SpreadSignal> generateSignals(uint64_t current_time);

    /// Generate signal for specific pair
    SpreadSignal generateSignal(const std::string& pair_id, uint64_t current_time);

    //==========================================================================
    // Market Making Integration
    //==========================================================================

    /// Get quoting adjustment for a pair
    QuotingAdjustment getQuotingAdjustment(const std::string& pair_id, uint64_t current_time);

    /// Check if should pause quoting

    //==========================================================================
    // Position Management
    //==========================================================================

    /// Update position for a pair
    void updatePosition(const std::string& pair_id, double leg1_pos, double leg2_pos, double unrealized_pnl);

    /// 从注入的 Portfolio(SSOT) 回填所有 pair 的腿持仓 → spread_position。
    /// 每 tick 调用一次(processSpreadArbitrage), 使策略的退出/止损分支与
    /// 风控仓位检查能读到真实仓位。旧代码 updatePosition 无调用者,
    /// spread_position 恒 0, 全部退出/止损分支为死代码.
    void refreshPositionsFromPortfolio();

    /// Get current state for a pair
    SpreadState getSpreadState(const std::string& pair_id) const;

    /// Get all pair states
    std::vector<SpreadState> getAllStates() const;

    //==========================================================================
    // Scheme B-3: Portfolio-Derived Spread Monitoring
    //==========================================================================

    /// Inject Portfolio pointer (SSOT for all positions, MM + ARB combined).
    /// Must be called once at init, before any generateSignal call.
    /// Portfolio must outlive SpreadArbitrageManager.
    void setPortfolio(const FutuPortfolio* portfolio) { _portfolio_ptr = portfolio; }


    /// 测试接缝: calculator 配置直注 (生产路径走 loadConfig 内部直配;
    /// 19.33-cleanup 曾判冗余删除, test_v8_r4b 依赖此口配置 min_samples, 恢复并标注)
    void setCalculatorConfig(const SpreadCalculatorConfig& config);

    /// Callback when an arb order fills (called from UftFutuMmStrategy::on_trade
    /// after consumePairTag identifies the order as an arb order).
    /// Decrements in_flight_qty for the pair. Idempotent on partial fills.
    /// @param pair_id Spread pair id (from consumePairTag)
    /// @param filled_qty Filled quantity (absolute, single-leg fill)
    void onArbOrderFilled(const std::string& pair_id, double filled_qty);

    /// 信号在执行器侧被丢弃(未提交任何订单)时释放 in_flight。
    /// B-3 门在信号通过时即置 in_flight; 若执行器因 confidence 过滤/调价超限/
    /// 队列满而丢弃, 不回收则该 pair 卡死至超时(60s+), 期间完全禁发.
    /// V8-A3: is_close 指定释放通道 (close 信号丢弃只清 close_in_flight,
    /// 不再无差别清零双闸门)
    void onArbSignalDropped(const std::string& pair_id, bool is_close);

    /// V8-A3: 撤单事件专用 — 只释放实际在途 (>0.5) 的通道
    void onArbLegCancelled(const std::string& pair_id);

    /// Configure in-flight timeout in milliseconds. Defaults to 60000 (60 seconds).
    /// Once elapsed, in_flight_qty is forcibly reset (defense against stuck orders
    /// that never deliver a fill callback).
    ///
    /// NOTE: applyB3Gate compares this against `current_time` which
    /// AsyncArbitrageExecutor derives from std::chrono::high_resolution_clock.
    /// Units MUST match — both are milliseconds.
    void setInFlightTimeoutMs(uint64_t milliseconds) { _in_flight_timeout_ms = milliseconds; }

    //==========================================================================
    // Risk Management
    // (V8-R3: getRiskSummary/getActiveAlerts/canOpenPosition 转发死接口已删;
    //  V10-R13(C1/C2): SpreadRiskManager::canOpenPosition 包装接口已随前置盲探针
    //  移除而删除, 开仓闸门改走 checkPositionLimits(pair_id, signedOpenQty(...)))

    /// V10-R13(C1/C2): 开仓类信号 → 带符号下单量 (纯函数, 可测)。
    /// OPEN_LONG_SPREAD=+qty / OPEN_SHORT_SPREAD=-qty (空头方向投影);
    /// 其余类型 (CLOSE/STOP_LOSS/TIMEOUT/REBALANCE/None 等) 返回 0 = 减险或无效,
    /// 不受仓位上限门控 —— "越超限越不许止损" 的反模式根除。
    static double signedOpenQty(SpreadSignalType type, double qty)
    {
        if (type == SpreadSignalType::OPEN_LONG_SPREAD)
            return qty;
        if (type == SpreadSignalType::OPEN_SHORT_SPREAD)
            return -qty;
        return 0.0;
    }

    //==========================================================================
    // Callbacks
    //==========================================================================

    void setSignalCallback(SpreadSignalCallback callback) { _signal_callback = callback; }
    void setAlertCallback(RiskAlertCallback callback)
    {
        std::lock_guard<std::mutex> lk(_alert_cb_mtx);
        _alert_callback = std::move(callback);
    }

    //==========================================================================
    // Management
    //==========================================================================

    void reset();
    /// enable: 恢复信号与主开关; disable: 停新开仓信号与行情驱动, 但 generateSignals/processSignals
    /// 仍持续计算组合 PnL 止损与 drawdown 监控 (不再掐断风控监控本身)。
    void enable()
    {
        _enabled_atomic.store(true, std::memory_order_release);
        _halt_new_signals.store(false, std::memory_order_release);
        _config.enabled = true;
    }
    void disable()
    {
        _enabled_atomic.store(false, std::memory_order_release);
        _halt_new_signals.store(true, std::memory_order_release);
        _config.enabled = false;
    }
    bool isEnabled() const { return _enabled_atomic.load(std::memory_order_acquire); }

    /// 只跑组合 PnL/drawdown 止损更新与风险告警回调 (不产生新开仓信号); 供 hedge/executor 禁用期持续风控监控
    void updateRiskMonitoringOnly();
    /// 组合 STOP_LOSS 告警是否仍在触发区间 (供 RiskMonitor 恢复额外门判断是否已触发源消除)
    bool hasActivePortfolioStopLossAlert() const;

    size_t getPairCount() const { return _strategies.size(); }

    /// 只读观测 (测试/诊断用): pair 配置与 z-score 缓存槽一致性核验, 不新增成员/虚函数
    const SpreadPairConfig* getPairConfig(const std::string& pair_id) const
    {
        auto it = _pair_configs.find(pair_id);
        return it != _pair_configs.end() ? &it->second : nullptr;
    }
    size_t getPairZscoreCacheSize() const { return _pair_zscore_cache.size(); }
    size_t getPairZscoreIndexCount() const { return _pair_zscore_idx.size(); }

private:
    //==========================================================================
    // Internal Methods
    //==========================================================================

    void initializeStrategy(StrategyInstance& instance, const SpreadPairConfig& config);
    void dispatchSignal(const SpreadSignal& signal);
    void checkRiskAlerts();
    void updateRiskMonitoringInternal();

    //==========================================================================
    // Configuration
    //==========================================================================

    SpreadArbitrageConfig _config;
    std::atomic<bool> _enabled_atomic{true};      ///< C3-06: 跨线程原子开关 (enable/disable/isEnabled 权威读)
    std::atomic<bool> _halt_new_signals{false};   ///< CORE-12c: 只抑制新开仓信号, 风险 drawdown 监控继续运行
    AsyncArbConfig _async_exec_cfg; ///< P1-4 阶段 2: asyncExecutor 节 (默认 = 编译期默认)
    SpreadCalculatorConfig _calc_config;
    SpreadRiskConfig _risk_config;
    MmEnhancerConfig _mm_config;

    // Statistical sub-strategy default parameters (from config file)
    // A9: 作为 pair 级参数的默认值来源 (pair 级未配置时回落), 键名与 spread_arbitrage.yaml 对齐
    double _default_mr_entry_threshold = 2.0;
    double _default_mr_exit_threshold = 0.5;
    double _default_mr_stop_loss_z = 4.0;
    double _default_mr_add_safety_ratio = 0.75;
    double _default_tf_stop_loss_pct = 0.02;
    uint32_t _default_tf_max_trend_bars = 50;

    //==========================================================================
    // Components
    //==========================================================================

    std::unique_ptr<SpreadCalculatorManager> _calculator_manager;
    std::unique_ptr<SpreadRiskManager> _risk_manager;
    std::unique_ptr<MarketMakingEnhancer> _mm_enhancer;

    //==========================================================================
    // Strategy Instances
    //==========================================================================

    wtp::wt_hashmap<std::string, StrategyInstance> _strategies;
    wtp::wt_hashmap<std::string, SpreadPairConfig> _pair_configs;

    //==========================================================================
    // Position Tracking
    //==========================================================================

    wtp::wt_hashmap<std::string, SpreadState> _pair_states; ///< Spread state per pair
    // alignas(64)+填充: 主/arb 线程高频争用, 隔离缓存行防 false sharing
    alignas(64) mutable std::atomic_flag _pair_states_spin = ATOMIC_FLAG_INIT; ///< Protects _pair_states
    char _pair_states_spin_pad[64]{};

    //==========================================================================
    // Signal State
    //==========================================================================

    wtp::wt_hashmap<std::string, uint64_t> _last_signal_time;
    wtp::wt_hashmap<std::string, SpreadSignal> _last_signals;

    //==========================================================================
    // Callbacks
    //==========================================================================

    SpreadSignalCallback _signal_callback;
    RiskAlertCallback _alert_callback; // 读写受 _alert_cb_mtx 保护 (回调在 _pair_states_spin 锁外执行)
    mutable std::mutex _alert_cb_mtx;
    std::unordered_map<std::string, uint64_t> _alert_last_emit_steady_ms;
    std::unordered_set<std::string> _active_emergency_keys; // EMERGENCY 边沿闩锁: 持续越限不重复刷, 消除后自动 rearm

    //==========================================================================
    // Scheme B-3: Portfolio-Derived Arb State
    //==========================================================================

    /// Pure helper: derive spread position from Portfolio (signed).
    /// Returns 0 when either leg is empty, legs co-directional, or matched < min_unit.
    /// Sign: +1 = long spread (leg1 long, leg2 short), -1 = short spread.
    /// Caller must hold no locks; this only reads portfolio (NOT thread-safe with
    /// concurrent portfolio writes — must be called from reader thread).
    double computeDerivedSpread(const SpreadPairConfig& cfg) const;

    /// Pure helper: derive arb intent from z-score (with hysteresis).
    /// Hysteresis band: exit_z < |z| < entry_z → keep prev intent.

    /// B-3 gate: takes raw signal from strategy, applies portfolio-derived
    /// dedup + size adjustment + in-flight check. Returns possibly-modified
    /// signal (type=NONE if suppressed, or with adjusted suggested_size).
    /// Side effects: updates _pair_arb_states (intent, in_flight tracking).
    SpreadSignal applyB3Gate(const std::string& pair_id, const SpreadSignal& raw, uint64_t current_time);

    /// Portfolio SSOT pointer (injected via setPortfolio).
    /// Nullable: if null, B-3 logic falls back to legacy generateSignal path.
    const FutuPortfolio* _portfolio_ptr{nullptr};

    /// 跨腿上下文（arb 线程 onTick 驱动，与策略同线程同前提；§20 迁移v2 —
    /// pair 级基础模块, 任意插件经 SpreadState.cross_* 通用消费）
    CrossLegContext _cross_leg_ctx;

    /// Per-pair arb state (intent + in-flight tracking).
    wtp::wt_hashmap<std::string, PairArbState> _pair_arb_states;
    alignas(64) mutable std::atomic_flag _pair_arb_spin = ATOMIC_FLAG_INIT;
    char _pair_arb_spin_pad[64]{};

    /// perf#1: lock-free z-score 缓存 — arb 线程在 _pair_states_spin 内写入,
    /// 主线程 getPairZscore/getAggregateZscore 免锁读取, 消除每 tick
    /// K 次 spinlock 竞争 (arb onTick 持锁 ~1µs 穿越 pair 循环+虚调用).
    /// unique_ptr 包装: atomic 不可移动, addSpreadPair 运行时增 pair 时
    /// vector 扩容保持指针稳定. 注册后 _pair_zscore_idx 只读, 并发读安全.
    std::vector<std::unique_ptr<std::atomic<double>>> _pair_zscore_cache;
    wtp::wt_hashmap<std::string, size_t> _pair_zscore_idx;

    /// Pairs whose in_flight timed out and need cleanup (cancel pending legs).
    /// UftFutuMmStrategy polls this via popTimedOutPairs() each tick.
    /// V10-P2-10: 携带通道标记 (true=close 族 / false=open 族) —— 供 cancelByPair
    /// 通道过滤, 消除 open 超时误撤在飞 close 止损单 (双通道并发场景)。
    std::vector<std::pair<std::string, bool>> _timed_out_pairs;

    /// In-flight timeout in milliseconds. After this, in_flight_qty is forcibly
    /// reset. Default: 60 seconds (60000 ms). Compared against `current_time`
    /// passed to applyB3Gate. Units MUST match.
    uint64_t _in_flight_timeout_ms{60000ULL};

    //==========================================================================
    // C0: 分级平仓配置 (arb_close yaml 节点加载, 默认 enabled=false = 纯 B-3)
    //==========================================================================
    ArbCloseConfig _arb_close_cfg;

    //==========================================================================
    // B1: ArbIntent 实时通道 (arb 线程写, 主线程读)
    //==========================================================================
public:
    struct CloseIntent
    {
        std::string pair_id;
        int direction = 0; ///< +1 = 平多 spread (卖leg1买leg2), -1 = 平空
        double qty = 0;
        uint64_t set_time = 0; ///< ms
    };
    /// 平仓信号通过 B-3 门时设置 (applyB3Gate 内, arb 线程)
    void setActiveCloseIntent(const std::string& pair_id, int direction, double qty, uint64_t now_ms);
    /// 成交完毕/超时/拒单/撤单时清理
    void clearActiveCloseIntent(const std::string& pair_id);
    /// 该合约是否有活跃平仓 intent (经 1:N 映射, any-match; 主线程读)
    bool hasActiveCloseIntent(const std::string& leg_code) const;
    /// 该合约的平仓方向: 0=无, +1=arb 正在买该 leg, -1=arb 正在卖该 leg (B2 协同用),
    /// kArbCloseConflict=多个活跃 intent 方向冲突 (1:N 场景, 消费方应双侧抑制)
    static constexpr int kArbCloseConflict = 2;
    int getArbCloseDirection(const std::string& leg_code) const;

    //==========================================================================
    // B5: 过冲保险丝 (事后兜底)
    //==========================================================================
    /// Portfolio sign-flip 检测回调 (主线程, onPositionUpdate 链上).
    /// 撤该 pair 单由 bridge 经 popOvershootPairs 轮询执行 (与 in_flight 超时同模式).
    void onOvershootDetected(const std::string& leg_code);
    /// 该合约是否属于任何套利 pair 的腿
    bool isLegInActivePair(const std::string& code) const;
    /// pair 是否在过冲冷却期 (applyB3Gate 检查, 冷却期抑制一切信号)
    bool isInOvershootCooldown(const std::string& pair_id) const;
    /// 弹出待撤单的过冲 pair (bridge 每 tick 轮询)
    bool popOvershootPairs(std::vector<std::string>& out_pairs);

    //==========================================================================
    // B6: 一合约多 pair 聚合查询 (1:N 映射)
    //==========================================================================
    /// 单 pair 当前 z-score (无该 pair 返回 0)
    double getPairZscore(const std::string& pair_id) const;
    /// 该合约所属全部 pair 的聚合 z-score (|z| 最大者, 响应最强信号)
    double getAggregateZscore(const std::string& leg_code) const;

    /// B6: leg 适配版 getQuotingAdjustment (取该 leg 首个 pair; 观测模式用)
    QuotingAdjustment getQuotingAdjustmentForLeg(const std::string& leg_code, uint64_t now_ms);

    //==========================================================================
    // C0 配置访问
    //==========================================================================
    const ArbCloseConfig& getArbCloseConfig() const { return _arb_close_cfg; }

    /// 19.30-A2: TIMEOUT_EXIT 超时升级 — 返回本笔应使用的 order_flag。
    /// 首笔记录计时, 持续超时 >= timeout_policy.timeout_ms 后升级为止损档
    /// (FAK 对手价, 复用 STOP_LOSS 执行链); 持仓归零自动复位。
    int timeoutExitOrderFlag(const std::string& pair_id, uint64_t now_ms);

    /// V10-P2-6: 失败腿下单量 → 对侧腿计划对冲手数换算 (pair ratio 折算)。
    /// 同步 hedge-on-fill 的封顶量此前直接用失败腿自身手数, ratio≠1 时对侧
    /// 对冲量错配 (r1=1,r2=3 例: leg1 10 手失败 → leg2 成交 30 手只能回补 10)。
    /// @param pair_id   pair 标识
    /// @param leg_code  失败腿合约代码
    /// @param leg_qty   失败腿下单量
    /// @param out_qty   [out] 对侧腿计划对冲手数
    /// @return true=换算成功; false=未知 pair/腿或 ratio 非法 (调用方回退 leg_qty)
    bool convertLegQtyToOpposite(
        const std::string& pair_id, const std::string& leg_code, double leg_qty, double& out_qty) const;

private:
    /// B1: pair_id → 活跃平仓 intent (spin lock 保护, 跨线程)
    wtp::wt_hashmap<std::string, CloseIntent> _active_close_intents;
    alignas(64) mutable std::atomic_flag _intent_spin = ATOMIC_FLAG_INIT;
    std::atomic<size_t> _active_close_intent_count{0}; // 非空 fast-path 免锁计数 (受 _intent_spin 写端同步)
    char _intent_spin_pad[64]{};

    /// B5: pair_id → 冷却截止时刻 (ms, epoch)
    wtp::wt_hashmap<std::string, uint64_t> _overshoot_cooldowns;

    /// v7.1: replay 时钟 (策略每 tick 注入; 0=回退墙钟; 跨线程 atomic)
    std::atomic<uint64_t> _now_ms{0};
    /// B5: 待撤单的过冲 pair (bridge 轮询)
    std::vector<std::string> _overshoot_pairs;

public:
    /// Pop pairs whose in_flight timed out (for external cancel cleanup).
    /// Returns true if any pairs were written to out_pairs.
    bool popTimedOutPairs(std::vector<std::pair<std::string, bool>>& out_pairs)
    {
        while (_pair_arb_spin.test_and_set(std::memory_order_acquire)) {
        }
        if (_timed_out_pairs.empty()) {
            _pair_arb_spin.clear(std::memory_order_release);
            return false;
        }
        out_pairs = std::move(_timed_out_pairs);
        _timed_out_pairs.clear();
        _pair_arb_spin.clear(std::memory_order_release);
        return true;
    }
};

} // namespace futu
