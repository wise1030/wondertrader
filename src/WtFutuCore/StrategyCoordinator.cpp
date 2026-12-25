/*!
* \file StrategyCoordinator.cpp
* \brief Strategy Coordinator Implementation
*
* Complete tick processing pipeline - replaces inline on_tick logic.
*/

#include "StrategyCoordinator.h"
#include "CloseoutOrchestrator.h"  // 19.34: Stage0 触发决策调用
#include "OrderApiGuard.h"
#include "FutuConfigAudit.h" // F-core P1-4(2026-09-19): 配置读取审计
#include "HaltGate.h"       // F-core P1-6 阶段 2: 报价门禁统一求值
#include "FutuPortfolio.h"
#include "FutuQuoter.h"
#include "FutuRiskMonitor.h"
#include "ToxicFlowDetector.h"
#include "UnifiedOrderTracker.h"
#include "CorrelationManager.h"

#include "SpreadOptimizer.h"
#include "MarketDataContext.h"
#include "SelfTradeCalibrator.h"
#include "PerformanceMonitor.h"
#include "RiskLiquidator.h"
#include "TscClock.h"
#include "SignalAggregator.h"         // 新增：信号聚合器
#include "OrderRouter.h"              // 新增：统一下单路由器
#include "SpreadArbitrageManager.h"   // B2/B6: 平仓 intent / 聚合 z-score
#include "FutuConfig.h"               // 统一配置读取静态接口 (readBool/readUInt32)
#include "FutuTime.h"                 // 墙钟/线性时间/steady 时钟单一工具源
#include "../WTSUtils/WTSCfgLoader.h" // YAML 加载器
#include "../Includes/IUftStraCtx.h"
#include "../Share/TimeUtils.hpp"
#include "../Includes/WTSVariant.hpp"
#include "../Includes/WTSDataDef.hpp"
#include "../Includes/WTSSessionInfo.hpp"
#include "../WTSTools/WTSLogger.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#include "HotLogGate.h" // F-core P0-B: 热路径日志闸门

namespace futu
{

namespace
{
/// §20.8-B3: 闩锁持续超此值未解除 → 一次性 ERROR 诊断 (挂起单号清单)。
constexpr uint64_t ZOMBIE_LATCH_ESCALATE_MS = 300000;

/// CORE-07-6: zombie 超过 maxHoldMs 后的温和重探间隔 (30s) 与持续告警间隔 (60s)。
constexpr uint64_t ZOMBIE_GENTLE_REPROBE_MS = 30000;
constexpr uint64_t ZOMBIE_PERSISTENT_ALERT_INTERVAL_MS = 60000;

/// 非报价态撤单维护外层节拍 (1s steady; tracker/router 内部各自超时/退避判断, 绝不冻结)。
constexpr uint64_t CANCEL_MAINT_NON_QUOTING_INTERVAL_MS = 1000;
/// break 活跃期幂等补撤节流 (500ms steady)。
constexpr uint64_t SECTION_BREAK_RECANCEL_INTERVAL_MS = 500;
/// quoter reconcileSlotsWithTracker 节流 (1s steady)。
constexpr uint64_t SLOT_RECONCILE_INTERVAL_MS = 1000;
/// 停报合约存量撤单节流 (500ms steady)。
constexpr uint64_t PAUSE_CODE_RECANCEL_INTERVAL_MS = 500;
/// handleCancelReject REJECTED_LIVE 同一 localid 即时重撤最小间隔 (200ms 防自激风暴)。
constexpr uint64_t CANCEL_REJECT_RETRY_MIN_INTERVAL_MS = 200;

struct BilateralSeed
{
    uint64_t bil = 0;
    uint64_t ses = 0;
    uint64_t smp = 0;
    uint32_t sw = 0;
    double avg = 0.0;
    uint64_t inv[5] = {0, 0, 0, 0, 0};
    bool valid = false;
};

std::string makeBilateralFilePath(const std::string& dir, uint32_t tdate)
{
    return dir + "/bilateral_stats_" + std::to_string(tdate) + ".log";
}

void ensureBilateralDir(const std::string& dir)
{
    if (dir.empty())
        return;
    ::mkdir(dir.c_str(), 0755);
}

void appendBilateralLine(const std::string& dir, uint32_t tdate, const std::string& line)
{
    if (line.empty() || tdate == 0)
        return;

    ensureBilateralDir(dir);
    std::string path = makeBilateralFilePath(dir, tdate);
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0)
    {
        // M1 修复(2026-12-07): 写侧静默失败会使次日无 seed 文件 → 静默重新累计(读侧日志无法暴露)。
        // 60s 限频防磁盘满场景刷屏。
        static std::atomic<uint64_t> s_last_write_warn_ms{0};
        uint64_t now_ms = (uint64_t)TimeUtils::getLocalTimeNow();
        uint64_t last = s_last_write_warn_ms.load(std::memory_order_relaxed);
        if (now_ms - last > 60000 &&
            s_last_write_warn_ms.compare_exchange_strong(last, now_ms, std::memory_order_relaxed))
        {
            WTSLogger::warn("bilateral stats append failed (open errno={}), seed file may be missing next day", errno);
        }
        return;
    }

    std::string out = line;
    out.push_back('\n');
    ssize_t n = ::write(fd, out.data(), out.size());
    if (n != (ssize_t)out.size())
    {
        static std::atomic<uint64_t> s_last_short_warn_ms{0};
        uint64_t now_ms = (uint64_t)TimeUtils::getLocalTimeNow();
        uint64_t last = s_last_short_warn_ms.load(std::memory_order_relaxed);
        if (now_ms - last > 60000 &&
            s_last_short_warn_ms.compare_exchange_strong(last, now_ms, std::memory_order_relaxed))
        {
            WTSLogger::warn("bilateral stats append short-write ({}/{} bytes), seed data may be incomplete", n, out.size());
        }
    }
    (void)::close(fd);
}

std::unordered_map<std::string, std::string> loadLastBilateralLines(const std::string& dir, uint32_t tdate)
{
    std::unordered_map<std::string, std::string> result;
    if (tdate == 0)
        return result;

    std::ifstream in(makeBilateralFilePath(dir, tdate));
    if (!in.is_open())
        return result;

    std::string line;
    while (std::getline(in, line)) {
        if (line.empty())
            continue;
        auto code_pos = line.find(" code=");
        if (code_pos == std::string::npos)
            continue;
        size_t start = code_pos + 6;
        size_t end = line.find(' ', start);
        if (end == std::string::npos)
            end = line.size();
        result[line.substr(start, end - start)] = line;
    }
    return result;
}

BilateralSeed parseBilateralLine(const std::string& line)
{
    BilateralSeed seed;
    unsigned long long bil = 0, ses = 0, smp = 0;
    unsigned long long inv0 = 0, inv1 = 0, inv2 = 0, inv3 = 0, inv4 = 0;
    unsigned int sw = 0;
    double avg = 0.0;
    int n = std::sscanf(line.c_str(),
                        "ts=%*u:%*u type=%*s code=%*s bil=%llu ses=%llu ratio=%*f avg=%lf smp=%llu sw=%u inv=%llu,%llu,%llu,%llu,%llu",
                        &bil,
                        &ses,
                        &avg,
                        &smp,
                        &sw,
                        &inv0,
                        &inv1,
                        &inv2,
                        &inv3,
                        &inv4);
    seed.bil = bil;
    seed.ses = ses;
    seed.smp = smp;
    seed.sw = sw;
    seed.avg = avg;
    seed.inv[0] = inv0;
    seed.inv[1] = inv1;
    seed.inv[2] = inv2;
    seed.inv[3] = inv3;
    seed.inv[4] = inv4;
    seed.valid = (n == 10);
    return seed;
}
} // namespace

StrategyCoordinator::StrategyCoordinator() : _tick_count(0), _portfolio_ctx_dirty(true) {}

StrategyCoordinator::~StrategyCoordinator()
{
    // 智能指针自动清理
}

//==========================================================================
// Configuration Loading
//==========================================================================

bool StrategyCoordinator::loadConfig(const std::string& config_file)
{
    // 使用 WTSCfgLoader 加载 YAML 配置文件
    wtp::WTSVariant* cfg = WTSCfgLoader::load_from_file(config_file);
    if (!cfg) {
        WTSLogger::error("StrategyCoordinator: failed to load config file '{}'", config_file);
        return false;
    }

    // 获取 coordinator 节点
    wtp::WTSVariant* coordinator = cfg->get("coordinator");
    if (!coordinator) {
        // 尝试直接使用根节点（兼容无 coordinator 包裹的配置）
        WTSLogger::warn("StrategyCoordinator: no 'coordinator' section in '{}', using root", config_file);
        coordinator = cfg;
    }

    _loaded_from = config_file;  // 19.36: 审计源名=实际路径
    // 调用 loadConfigFromVariant 解析配置
    loadConfigFromVariant(coordinator);

    WTSLogger::info("StrategyCoordinator: loaded from '{}' (signal_aggregator={})",
                    config_file,
                    _cfg.use_signal_aggregator ? "ON" : "OFF");

    return true;
}

void StrategyCoordinator::loadConfigFromVariant(wtp::WTSVariant* cfg)
{
    if (!cfg)
        return;

    // F-core P1-4(2026-09-19): 登记 coordinator.yaml 源 (键路径展开 + 读取记账;
    //   读取经下方局部 readX 助手自动记账), 供启动期 [CONFIG-AUDIT] 报告。
    ConfigAudit::instance().beginSource(_loaded_from.empty() ? "coordinator.yaml" : _loaded_from, cfg);  // 19.36: 源名=实际路径, 双策略分源

    _cfg._raw_variant = cfg;

    // Helper functions (readBool/readUInt32 统一走 FutuConfig 静态接口 —— 内部已含 ConfigAudit::noteRead
    // 与字符串/数值标量加固语义; 消除此处私有 lambda 的 asBoolean("1")=false / 负值强转口径分叉)
    // P0 统一读取器: 改走 FutuConfig::readDouble (内部已含 noteRead 与 VT_Null/isInvalidScalar 回落 defVal、
    // 字符串全串 strtod 校验 —— 原私有 lambda 对 YAML 留空 VT_Null 返回 asDouble()=0.0 会静默关掉 taker 减仓等阈值)。
    auto readDouble = [](wtp::WTSVariant* v, const char* key, double defVal) -> double {
        return FutuConfig::readDouble(v, key, defVal);
    };
    auto readString = [](wtp::WTSVariant* v, const char* key, const char* defVal) -> std::string {
        if (!v)
            return defVal ? defVal : "";
        ConfigAudit::instance().noteRead(v, key); // F-core P1-4: 审计
        wtp::WTSVariant* node = v->get(key);
        return node ? node->asCString() : (defVal ? defVal : "");
    };

    // =====================================================================
    // 策略级开关 (coordinator 根级, 唯一权威位置, 不依赖 modules 节点存在)
    // =====================================================================
    _cfg.use_market_making = FutuConfig::readBool(cfg, "useMarketMaking", _cfg.use_market_making);
    _cfg.use_spread_arbitrage = FutuConfig::readBool(cfg, "useSpreadArbitrage", _cfg.use_spread_arbitrage);
    _cfg.use_signal_aggregator = FutuConfig::readBool(cfg, "use_signal_aggregator", _cfg.use_signal_aggregator);

    // F-core P1-6 阶段 2(2026-09-19): 报价门禁模式 (根级 haltGate.mode: legacy|union|bits)
    //   缺省 legacy = 与切换前逐比特一致; union = 既有标志 ∪ 原因位图 (只可能多停);
    //   bits = 仅原因位图 (阶段 4 删旧标志后的目标态)。激活前需影子期 halt_shadow 归零。
    if (wtp::WTSVariant* hg = cfg->get("haltGate"))
    {
        ConfigAudit::instance().noteRead(hg, "mode"); // F-core P1-4: 读取记账 (防审计误报 unknown)
        HaltGateMode m = HaltGate::mode();
        const char* mode_str = hg->getCString("mode");
        if (mode_str != nullptr && HaltGate::parseMode(mode_str, m))
            HaltGate::setMode(m);
        else if (mode_str != nullptr)
            WTSLogger::warn("[HALT-GATE] unknown haltGate.mode '{}' (legacy|union|bits), keeping {}",
                            mode_str,
                            HaltGate::modeName(HaltGate::mode()));
    }
    WTSLogger::info("[HALT-GATE] quoting gate mode = {}", HaltGate::modeName(HaltGate::mode()));

    // §20.9 批 3: OrderRouter 分源限速 (默认=历史硬编码值; 未配置时行为与批前逐比特一致)
    if (wtp::WTSVariant* or_node = cfg->get("orderRouter"))
    {
        ConfigAudit::instance().noteRead(or_node, "arbRatePerSec");
        ConfigAudit::instance().noteRead(or_node, "hedgeRatePerSec");
        ConfigAudit::instance().noteRead(or_node, "closeoutRatePerSec");
        ConfigAudit::instance().noteRead(or_node, "windowMs");
        _cfg.router_arb_rate_per_sec = FutuConfig::readUInt32(or_node, "arbRatePerSec", _cfg.router_arb_rate_per_sec);
        _cfg.router_hedge_rate_per_sec = FutuConfig::readUInt32(or_node, "hedgeRatePerSec", _cfg.router_hedge_rate_per_sec);
        _cfg.router_closeout_rate_per_sec = FutuConfig::readUInt32(or_node, "closeoutRatePerSec", _cfg.router_closeout_rate_per_sec);
        _cfg.router_rate_window_ms = FutuConfig::readUInt32(or_node, "windowMs", _cfg.router_rate_window_ms);
    }

    // Read modules section (modules.<name>.enabled 是模块级开关的唯一权威位置)
    wtp::WTSVariant* modules = cfg->get("modules");
    if (modules) {
        // 模块级开关: 只读 modules.<name>.enabled, 不再 fallback 到 use_xxx 扁平键
        auto readModuleEnabled = [&](const char* name, bool defVal) -> bool {
            wtp::WTSVariant* mod = modules->get(name);
            if (mod) {
                return FutuConfig::readBool(mod, "enabled", defVal);
            }
            return defVal;
        };

        // Map module names to config flags (market making modules)
        // 注：use_alpha_engine 和 use_market_state 已移除，由 SignalAggregator 内部管理
        _cfg.use_toxicity_detector = readModuleEnabled("toxicityDetector", _cfg.use_toxicity_detector);
        // spreadOptimizer 是策略核心，恒启用（不再提供 enabled 开关）
        _cfg.use_self_trade_prevention = readModuleEnabled("selfTradePrevention", _cfg.use_self_trade_prevention);

        // If market making is disabled, disable all MM-specific modules
        if (!_cfg.use_market_making) {
            _cfg.use_toxicity_detector = false;
            _cfg.use_spread_optimizer = false;
            WTSLogger::info("Market making disabled, MM modules deactivated");
        }

        // 新架构依赖 MarketDataContext 作为数据源，由 SignalAggregator 内部管理
        if (_cfg.use_signal_aggregator) {
            WTSLogger::info("SignalAggregator enabled: MarketDataContext auto-enabled as data source");
        }
    }

    // Read pipeline section
    wtp::WTSVariant* pipeline = cfg->get("pipeline");
    if (pipeline) {
        _cfg.param_update_interval = FutuConfig::readUInt32(pipeline, "paramUpdateInterval", _cfg.param_update_interval);
        // 除零保护: param_update_interval 用于每 tick 取模, 配 0 会 SIGFPE
        if (_cfg.param_update_interval == 0)
            _cfg.param_update_interval = 1;
        _cfg.modules.alpha_sensitivity = readDouble(pipeline, "alphaSensitivity", _cfg.modules.alpha_sensitivity);
    }

    // closeout/perf params are propagated from config.yaml via FutuMmConfig, not read here

    // signal_pipeline section removed - weights not used in current implementation

    // Read module parameters (for strategy to create modules)
    if (modules) {
        // ToxicityDetector parameters (cooloff_ms 仍需保留，其余已迁移到 fromVariant)
        wtp::WTSVariant* toxicity = modules->get("toxicityDetector");
        if (toxicity) {
            _cfg.modules.toxicity_cooloff_ms = FutuConfig::readUInt32(toxicity, "cooloffMs", _cfg.modules.toxicity_cooloff_ms);
        }

        // SpreadOptimizer 参数: 已迁移到 GLFTParams::fromVariant (V8-R6/P3 清理空壳 if 块)
        // alphaSensitivity 仍需保留在 ModuleParams 中
        // MarketState: 无消费者，已删除

        // AutoCancel parameters
        wtp::WTSVariant* autoCancel = modules->get("autoCancel");
        if (autoCancel) {
            _cfg.modules.auto_cancel_max_age_ms =
                FutuConfig::readUInt32(autoCancel, "maxAgeMs", _cfg.modules.auto_cancel_max_age_ms);
            // B1: 新键 staleExtensionTicks (原 priceDeviation 键删除——其消费者为死接口)
            _cfg.modules.stale_extension_ticks =
                readDouble(autoCancel, "staleExtensionTicks", _cfg.modules.stale_extension_ticks);
            _cfg.modules.cancel_retry_interval_ms =
                FutuConfig::readUInt32(autoCancel, "cancelRetryIntervalMs", _cfg.modules.cancel_retry_interval_ms);
            _cfg.modules.cancel_max_retries =
                FutuConfig::readUInt32(autoCancel, "cancelMaxRetries", _cfg.modules.cancel_max_retries);
        }

        // F-core Z3/S1(2026-09-15): zombie 闩锁生命周期 + hr 慢化窗口
        if (wtp::WTSVariant* zl = modules->get("zombieLatch"))
        {
            _cfg.modules.zombie_latch_reprobe_ms =
                FutuConfig::readUInt32(zl, "reprobeMs", _cfg.modules.zombie_latch_reprobe_ms);
            _cfg.modules.zombie_latch_telemetry_ms =
                FutuConfig::readUInt32(zl, "telemetryMs", _cfg.modules.zombie_latch_telemetry_ms);
            // F-core B2(2026-09-16): 闩锁续期封顶 (0 = 不封顶, 保持旧行为)
            _cfg.modules.zombie_latch_max_hold_ms =
                FutuConfig::readUInt32(zl, "maxHoldMs", _cfg.modules.zombie_latch_max_hold_ms);
        }
        if (wtp::WTSVariant* sd = modules->get("skewDriver"))
        {
            _cfg.modules.hr_slow_window_ms =
                FutuConfig::readUInt32(sd, "hrSlowWindowMs", _cfg.modules.hr_slow_window_ms);
        }

        // SelfTradePrevention: 已迁移到 StpConfig::fromVariant


        // CorrelationManager: 已迁移到 CorrelationConfig::fromVariant

        // SignalAggregator: 已迁移到 SignalAggregatorConfig::fromVariant
    }

    // v7.1 taker 紧急减仓参数
    _cfg.taker_reduce_threshold = readDouble(cfg, "takerReduceThreshold", _cfg.taker_reduce_threshold);
    _cfg.taker_reduce_target_util = readDouble(cfg, "takerReduceTargetUtil", _cfg.taker_reduce_target_util);
    _cfg.taker_reduce_cooldown_ms = FutuConfig::readUInt32(cfg, "takerReduceCooldownMs", _cfg.taker_reduce_cooldown_ms);

    // 12-06 U5-B3: PerformanceAnalyzer 强信号阈值 (工厂经 CoordinatorConfig 消费)
    _cfg.analyzer_strong_alpha_threshold =
        readDouble(cfg, "analyzerStrongAlphaThreshold", _cfg.analyzer_strong_alpha_threshold);

    // v7.1 成交后立即重挂参数
    _cfg.requote_after_fill_min_interval_ms =
        FutuConfig::readUInt32(cfg, "requoteAfterFillMinIntervalMs", _cfg.requote_after_fill_min_interval_ms);

    // v7.9 session 休息段参数 (秒级; 新键 sectionBreakSecondsBefore 优先,
    // 旧键 sectionBreakMinutesBefore 按 min*60 兼容转换)
    if (cfg->has("sectionBreakSecondsBefore")) {
        _cfg.section_break_seconds_before = FutuConfig::readUInt32(cfg, "sectionBreakSecondsBefore", _cfg.section_break_seconds_before);
    } else if (cfg->has("sectionBreakMinutesBefore")) {
        _cfg.section_break_seconds_before = FutuConfig::readUInt32(cfg, "sectionBreakMinutesBefore", 0) * 60;
    }

    // 双边统计输出链路
    _cfg.bilateral_stats_log_interval_sec =
        FutuConfig::readUInt32(cfg, "bilateralStatsLogIntervalSec", _cfg.bilateral_stats_log_interval_sec);
    _cfg.bilateral_stats_log_dir =
        readString(cfg, "bilateralStatsLogDir", _cfg.bilateral_stats_log_dir.c_str());

    syncPhaseConfig();

    WTSLogger::info("StrategyCoordinator: loaded config from variant (toxicity={}, perf={})",
                    _cfg.use_toxicity_detector,
                    _cfg.perf_enabled);
}

void StrategyCoordinator::syncPhaseConfig()
{
    // 5A-1: 同步会话阶段判定配置 — 2026-09-19③ 批次B: SessionPhaseManager 改持 _cfg 指针
    //       (原 SessionPhaseConfig 打包为同值第三副本, 已消除); loadConfig/setConfig 后各调一次
    _phase_mgr.configure(_cfg);
}


void StrategyCoordinator::wireDeps(const CoordinatorDeps& deps)
{
    // B7: Set all dependency pointers in one call
    _portfolio = deps.portfolio;
    _order_tracker = deps.order_tracker;
    _risk_monitor = deps.risk_monitor;
    _order_router = deps.order_router;
    _trading_state = deps.trading_state;
    _quoters = deps.quoters;
    _spread_opts = deps.spread_opts;
    _market_data = deps.market_data;
    _signal_aggregators = deps.signal_aggregators;
    _toxicity = deps.toxicity;
    _perf_monitor = deps.perf_monitor;
    _self_trade_calibrator = deps.self_trade_calibrator;
    _correlation_manager = deps.correlation_manager;
    _arb_executor = deps.arb_executor;
    _arb_manager = deps.arb_manager;
    _closeout_orch = deps.closeout_orch;

    // 19.33: 子组件统一收 ApplicationDeps 切片。cancel_all_quotes 由 coordinator
    // 填充 (捕获 this); flush_bilateral_stats 同源 —— 函数字段的自然属主在
    // coordinator (私有方法), 故此处拷贝一份再填函数字段后下发, 指针字段仍
    // 全部来自 assembler 单一填充源。
    ApplicationDeps sub_deps = deps;
    sub_deps.cfg = &_cfg;
    sub_deps.quote_chain = &_quote_chain;
    sub_deps.cancel_all_quotes = [this](wtp::IUftStraCtx* ctx) {
        if (_quoters) {
            for (auto& [code, q] : *_quoters) { if (q) q->cancelAll(ctx); }
        }
    };
    sub_deps.flush_bilateral_stats = [this](wtp::IUftStraCtx* ctx, uint32_t hhmm, uint32_t secs) {
        flushBilateralStats(ctx, hhmm, secs);
    };
    sub_deps.quoting_paused_since = _resume_quoting_paused_since;
    sub_deps.order_error_count = _resume_order_error_count;
    _risk_coord.setDeps(sub_deps);
    _wired_deps = sub_deps;  // 19.34: 存储填充后聚合, CloseoutOrchestrator 经 wiredDeps() 接线

    // C12: pre-populate atomic _last_mid from _quoters
    initLastMid();
}

bool StrategyCoordinator::validateDeps() const
{
    uint32_t errors = 0;
    auto require = [this, &errors](const void* p, const char* name) {
        if (!p) { WTSLogger::error("[COORDINATOR] B7: required dependency missing: {}", name); errors++; }
    };
    require(_portfolio, "portfolio");
    require(_order_tracker, "order_tracker");
    require(_risk_monitor, "risk_monitor");
    require(_order_router, "order_router");
    require(_trading_state, "trading_state");
    if (_cfg.use_market_making) {
        require(_quoters, "quoters (MM enabled)");
        require(_spread_opts, "spread_opts (MM enabled)");
        require(_market_data, "market_data (MM enabled)");
        require(_signal_aggregators, "signal_aggregators (MM enabled)");
    }
    if (errors > 0)
        WTSLogger::error("[COORDINATOR] B7: {} required dependencies MISSING", errors);
    else
        WTSLogger::info("[COORDINATOR] B7: dependency check passed (0 missing)");
    return errors == 0;
}

void StrategyCoordinator::initLastMid()
{
    if (!_quoters) return;
    for (auto& [code, quoter] : *_quoters) {
        _last_mid[code] = std::make_unique<MidSlot>();
    }
    WTSLogger::info("[COORDINATOR] C12: _last_mid pre-populated with {} contracts (atomic MidSlot)", _last_mid.size());
}

void StrategyCoordinator::initialize()
{
    WTSLogger::info("StrategyCoordinator: initialized (perf={})", _cfg.perf_enabled);
}

//==========================================================================
// Clock / Session helpers (CORE-01 / CORE-11d)
//==========================================================================

bool StrategyCoordinator::useLiveWallClock() const
{
    if (_wallclock_hms_test)
        return true; // 测试注入墙钟时视为实盘墙钟模式
    if (_bt_mode_override >= 0)
        return _bt_mode_override == 0;
    // 生产装配 (FutuModuleAssembler) 仅在 !_is_backtest 时注入 _wallclock_hhmm:
    //   非空 = 实盘墙钟模式; 空 = 回测 tick 时间模式 (保订单序列可复现)
    return _wallclock_hhmm != nullptr;
}

uint64_t StrategyCoordinator::maintSteadyNowMs() const
{
    if (_test_steady_ms)
        return _test_steady_ms(); // 单测显式注入恒最高优先
    if (_replay_clock_mode) {
        // 报告遗留一-4: 回测维护节流/非报价 1s 节拍/补撤节流统一走纯回放业务时钟 (首拍前为 0, 调用点均有 0/回退保护)
        if (_last_tick_biz_ms > 0)
            return _last_tick_biz_ms;
        return _last_exchange_time_ms;
    }
    return futu::steadyNowMs();
}

uint64_t StrategyCoordinator::requoteWallNowMs() const
{
    if (_test_requote_wall_ms)
        return _test_requote_wall_ms(); // 单测显式注入恒最高优先
    if (_replay_clock_mode) {
        if (_last_tick_biz_ms > 0)
            return _last_tick_biz_ms;
        if (_last_exchange_time_ms > 0)
            return _last_exchange_time_ms;
    }
    return static_cast<uint64_t>(TimeUtils::getLocalTimeNow());
}

void StrategyCoordinator::currentSessionTime(wtp::IUftStraCtx* ctx, uint32_t actiontime,
                                             uint32_t& out_hhmm, uint32_t& out_sec) const
{
    if (_wallclock_hms_test) {
        _wallclock_hms_test(out_hhmm, out_sec);
        if (out_hhmm >= 10000)
            out_hhmm /= 100;
        if (out_sec > 59)
            out_sec = 59;
        return;
    }

    if (useLiveWallClock()) {
        // 实盘优先当前真实墙钟: 断供 17s 后即使引擎 _cur_time 冻结在 11:29:45, 墙钟已到 11:30:02
        uint32_t w_hhmm = 0, ssmmm = 0;
        futu::wallHhmmSecNow(w_hhmm, ssmmm); // localtime_r 内部实现, 不 stat /etc/localtime
        out_hhmm = w_hhmm;
        // 注意单位复核: wallHhmmSecNow 第二参返回的是 ssmmm (sec*1000+ms), 而
        // SessionPhaseManager::inSectionBreak 第三参期望分钟内秒 0..59 —— 此处显式 /1000 换算!
        out_sec = std::min<uint32_t>(ssmmm / 1000, 59);
        // setLiveWallclock 显式注入了与系统墙钟不同的自定义 HHMM (单测伪时钟) 时尊重注入值
        if (_wallclock_hhmm) {
            uint32_t custom_hm = _wallclock_hhmm();
            if (custom_hm >= 10000)
                custom_hm /= 100;
            if (custom_hm != out_hhmm) {
                out_hhmm = custom_hm;
                out_sec = 0;
            }
        }
        return;
    }

    // 回测: 用当前 tick actiontime (HHMMSSmmm) 换算 HHMM + 秒内秒 0..59, 保证回放可复现
    if (actiontime > 0) {
        out_hhmm = futu::hhmmFromActionTime(actiontime);
        out_sec = std::min<uint32_t>(futu::secFromActionTime(actiontime), 59);
    } else if (ctx) {
        uint32_t t = ctx->stra_get_time();
        out_hhmm = (t >= 10000) ? t / 100 : t;
        uint32_t s = ctx->stra_get_secs() / 1000; // stra_get_secs 为 SSmmm
        out_sec = (s < 60) ? s : 0;
    } else {
        out_hhmm = 0;
        out_sec = 0;
    }
}

bool StrategyCoordinator::isHhmmOrderable(const std::string& code, uint32_t hhmm) const
{
    wtp::WTSSessionInfo* sessInfo = _phase_mgr.getSession(code);
    if (!sessInfo)
        return true; // 无 session 信息时默认允许 (兼容口径)
    if (hhmm >= 10000)
        hhmm /= 100;
    // bStrict=true: 每节最后一分钟 (如 1130/1500) 整分钟不属于挂单交易时间; 同时排除集合竞价撮合分钟
    return sessInfo->isInTradingTime(hhmm, true) && !sessInfo->isInAuctionTime(hhmm);
}

bool StrategyCoordinator::isInSectionBreakNow(wtp::IUftStraCtx* ctx, const std::string& code, uint32_t actiontime) const
{
    if (_cfg.section_break_seconds_before == 0)
        return false;
    if (!_phase_mgr.getSession(code))
        return false;
    uint32_t hhmm = 0, sec = 0;
    currentSessionTime(ctx, actiontime, hhmm, sec);
    return _phase_mgr.inSectionBreak(code, hhmm, sec);
}

bool StrategyCoordinator::canQuoteForCode(const std::string& code) const
{
    if (!_trading_state)
        return false;
    if (_trading_state->phase.load(std::memory_order_acquire) != MmPhase::QUOTING)
        return false;
    const QuotingPhase q = _trading_state->qphase.load(std::memory_order_acquire);
    if (q == QuotingPhase::RISK_HALTED || q == QuotingPhase::ERROR)
        return false;
    if (_risk_monitor && _risk_monitor->isTradingHalted())
        return false;
    // 按合约 zombie 闩锁拦截 (retainZombieHalts 在重连同步后保留存活 zombie 合约闩锁, 即使全局 resume 也不对该合约报价)
    if (_risk_monitor && _risk_monitor->isZombieHalted(code))
        return false;

    // §6.4: 按合约停报 —— 集合非空时只拦截集合内合约 (策略级 qphase 镜像不被兄弟合约翻回 NORMAL,
    //       但也不株连未暂停合约的正常报价); 集合为空而 qphase 仍处 MARKET/TOXICITY (外部直接切入) 则按全局停报处理。
    const bool market_paused = (_market_pause_codes.count(code) > 0) ||
                               (_market_pause_codes.empty() && q == QuotingPhase::MARKET);
    const bool toxic_paused = (_toxic_pause_codes.count(code) > 0) ||
                              (_toxic_pause_codes.empty() && q == QuotingPhase::TOXICITY);
    return !(market_paused || toxic_paused);
}

void StrategyCoordinator::tryConsumeCloseoutResume()
{
    if (_closeout_orch && _closeout_orch->consumeSessionResumeReady() &&
        _risk_monitor && !_risk_monitor->isTradingHalted() && _trading_state) {
        _trading_state->exitToQuoting();
        WTSLogger::info("[CLOSEOUT] consumed session resume ready -> exitToQuoting");
    }
}

void StrategyCoordinator::sampleHaltShadow(uint64_t now_ms)
{
    if (_last_halt_shadow_ms != 0 && now_ms >= _last_halt_shadow_ms && now_ms - _last_halt_shadow_ms < 60000)
        return;
    _last_halt_shadow_ms = now_ms;

    uint64_t legacy = 0;
    if (_risk_monitor) {
        if (_risk_monitor->isTradingHalted())
            legacy |= HaltReasons::bitOf(HR_RISK_HALT);
        if (_risk_monitor->isQuotingPaused())
            legacy |= HaltReasons::bitOf(HR_QUOTING_PAUSED);
        if (_risk_monitor->isLongBlocked())
            legacy |= HaltReasons::bitOf(HR_LONG_BLOCKED);
        if (_risk_monitor->isShortBlocked())
            legacy |= HaltReasons::bitOf(HR_SHORT_BLOCKED);
    }
    if (_order_tracker && !_order_tracker->getAliveZombieContracts().empty())
        legacy |= HaltReasons::bitOf(HR_ZOMBIE_LATCH);
    if (_trading_state) {
        switch (_trading_state->qphase.load(std::memory_order_acquire)) {
        case QuotingPhase::RISK_HALTED: legacy |= HaltReasons::bitOf(HR_QPHASE_RISK); break;
        case QuotingPhase::ERROR: legacy |= HaltReasons::bitOf(HR_QPHASE_ERROR); break;
        case QuotingPhase::TOXICITY: legacy |= HaltReasons::bitOf(HR_QPHASE_TOXICITY); break;
        case QuotingPhase::MARKET: legacy |= HaltReasons::bitOf(HR_QPHASE_MARKET); break;
        default: break;
        }
    }
    if (_risk_coord.isRateBreachActive())
        legacy |= HaltReasons::bitOf(HR_RATE_BREACH);

    const uint64_t bits = _haltBits();
    if (bits != legacy) {
        ++_halt_shadow_mismatch;
        if (bits != _last_halt_shadow_bits || legacy != _last_halt_shadow_legacy) {
            WTSLogger::warn("[P1-6-HALT-SHADOW] bits={} legacy={} (mismatch #{}) -- "
                            "原因位图与既有标志不一致, 影子期需归零后再切换读点",
                            HaltReasons::describe(bits),
                            HaltReasons::describe(legacy),
                            _halt_shadow_mismatch);
        }
    }
    _last_halt_shadow_bits = bits;
    _last_halt_shadow_legacy = legacy;
}

//==========================================================================
// Main Entry Point
//==========================================================================

ProcessingResult StrategyCoordinator::processTick(
    wtp::IUftStraCtx* ctx, const char* stdCode, wtp::WTSTickData* tick, uint64_t now_ms, uint64_t tsc_tick0)
{
    ProcessingResult result;
    if (!ctx || !tick || !stdCode)
        return result;

    // P0: t2q 计时统一 CLOCK_MONOTONIC (steadyNowNs 非 high_resolution_clock/CLOCK_REALTIME 防 NTP 回拨 uint64 溢出);
    //     并挂 RAII 收尾 guard 保证 Stage0/break/preCheck/checkRisk 任意早退返回也执行周期结窗与 KPI 输出。
    const bool perf_on = (_perf_monitor && _cfg.perf_enabled);
    const uint64_t perf_start_steady_ns = perf_on ? futu::steadyNowNs() : 0;
    bool perf_completed_normally = false;
    auto perf_epilogue_guard = std::unique_ptr<void, std::function<void(void*)>>(
        reinterpret_cast<void*>(1),
        [this, &result, perf_start_steady_ns, &perf_completed_normally, tsc_tick0](void*) {
            finishProcessTickPerf(perf_start_steady_ns, perf_completed_normally, result, tsc_tick0);
        });

    // Build tick context
    TickContext tc;
    tc.code = stdCode;
    tc.date = ctx->stra_get_date();
    tc.actiontime = tick->actiontime();
    // 毫秒时间戳(epoch/replay), 用于冷却期/信号/closeout retry 等业务时钟; 不参与时段/休市 HHMM 判定
    tc.timestamp = (now_ms > 0) ? now_ms
                               : ((_replay_clock_mode && _last_exchange_time_ms > 0)
                                      ? _last_exchange_time_ms
                                      : static_cast<uint64_t>(TimeUtils::getLocalTimeNow()));
    _last_uft_ctx = ctx; // 缓存非拥有 ctx 供 handleCancelReject 即时重撤
    _last_tick_actiontime = tc.actiontime;
    _last_tick_biz_ms = tc.timestamp;
    _last_tick_biz_steady_ms = maintSteadyNowMs();

    // CORE-01 / CORE-11d: 时段/休市/closeout 判定用当前真实 HHMM 与秒内秒 (实盘墙钟 / 回测当前 tick actiontime),
    // 不再用滞后一拍的 stra_get_time()/stra_get_secs()。tc.time_hms 保持 HHMM 4位口径。
    uint32_t sess_hhmm = 0, sess_sec = 0;
    currentSessionTime(ctx, tc.actiontime, sess_hhmm, sess_sec);
    tc.time_hms = sess_hhmm;
    tc.secs_in_min = sess_sec;

    // V10-R8-c(1) / CORE-01: 挂单面时段语义须在 Stage 0 (closeout) 即可用 —— 交易时段内 (bStrict=true)
    // 且非集合竞价撮合分钟; 无 session 信息时 true。与 preCheck/isOrderSubmissionAllowed 严格同源。
    tc.is_trading_session = isHhmmOrderable(tc.code, sess_hhmm);

    // v7.7 性能#1: 本 tick 唯一一次合约快照, 后续 Stage (preCheck/quoting) 复用
    if (_portfolio)
        tc.cs_valid = _portfolio->getContractSnapshot(tc.code, tc.cs);

    // CORE-07: 撤单维护前置解耦 —— 在 Stage 0 closeout / Stage 0.5 break / preCheck / checkRisk 所有早退之前执行。
    // 正常报价态每拍执行 (含本合约 STALE); 非报价态内部按 1s steady 节拍执行超时重发/zombie 维护/槽位收敛。
    const double top_bid = tick->bidprice(0);
    const double top_ask = tick->askprice(0);
    const double top_mid = (std::isfinite(top_bid) && std::isfinite(top_ask) && top_bid > 0.0 && top_ask > 0.0)
                               ? (top_bid + top_ask) * 0.5
                               : 0.0;
    const double top_tick_size = (tc.cs_valid && tc.cs.tick_size > 0.0) ? tc.cs.tick_size : 1.0;
    const bool normal_quoting_state =
        !_section_break_active &&
        !isInSectionBreakNow(ctx, tc.code, tc.actiontime) &&
        !(_risk_monitor && _risk_monitor->isCloseoutActiveForMmPause()) &&
        (_trading_state && _trading_state->canQuote());
    _last_maint_canceled = false;
    processCancelMaintenance(ctx, tc.timestamp, normal_quoting_state, tc.code, top_mid, top_tick_size);

    // §4.3: halt_shadow 纯观测采样移到早退之前 (break/halt/closeout/preCheck 早退 tick 也被影子对比覆盖)
    if (perf_on)
        sampleHaltShadow(tc.timestamp);

    // CORE-11d: 跨 section 复位恢复信号在 Stage 0 早退之前消费, 确保白盘 COMPLETED → 21:00 夜盘必能恢复相位
    tryConsumeCloseoutResume();

    // Stage 0: Closeout 触发决策 (19.34: Trigger 并入 Orchestrator, 经注入指针调用)
    if (_closeout_orch && _closeout_orch->processTrigger(ctx, tc)) {
        if (_perf_monitor)
            _perf_monitor->recordEarlyExit(4); // P-7 桶4: Stage0 closeout 早退
        result.closeout_executed = true;
        result.processed = true;
        // T2: closeout 窗口不再是风控盲区 — 活跃平仓态下仍跑全量硬风控 (仅跳报价);
        //     其余早退子态 (TRIGGERED/FAILED/COMPLETED 等) 跑公共硬闸监控与 IRREVERSIBLE 持续强平驱动, 二者每拍互斥不重复执行。
        bool ran_full_check_risk = false;
        if (_cfg.use_market_making && _risk_monitor && _portfolio) {
            CloseoutSub cs = _risk_monitor->getCloseoutSub();
            if (cs == CloseoutSub::DRAINING || cs == CloseoutSub::ASSESSING || cs == CloseoutSub::EXECUTING ||
                cs == CloseoutSub::RETRYING) {
                tc.total_delta = _portfolio->getTotalDelta();
                _risk_coord.checkRisk(ctx, tc, _toxic_pause_active);
                ran_full_check_risk = true;
            }
        }
        if (!ran_full_check_risk && _risk_monitor)
            _risk_coord.monitorHardGatesAnyState(ctx, tc);
        return result;
    }
    // processTrigger 本拍若刚完成跨 section 复位并返回 false, 当场消费恢复信号 (幂等双保险且不留残标志到下一拍)
    tryConsumeCloseoutResume();

    // 双边统计输出链路
    if (_cfg.use_market_making && _cfg.bilateral_stats_log_interval_sec > 0 && _backlog_ladder.level == 0)
        logBilateralStatsPeriodic(ctx, tc);

    // Stage 0.5: v7.1 session 休息段 (每节收盘前 N 秒 + 节间空隙暂停; 最后一节归 closeout)
    if (processSectionBreak(ctx, tc)) {
        if (_perf_monitor)
            _perf_monitor->recordEarlyExit(5); // P-7 桶5: section break 早退
        if (_risk_monitor)
            _risk_coord.monitorHardGatesAnyState(ctx, tc);
        result.processed = true;
        return result;
    }

    // Stage 1: Pre-check (always needed)
    if (!preCheck(ctx, tc, tick)) {
        if (_perf_monitor)
            _perf_monitor->recordEarlyExit(6); // P-7 桶6: preCheck false 早退
        if (_risk_monitor)
            _risk_coord.monitorHardGatesAnyState(ctx, tc);
        return result;
    }

    // 一次性解析本合约组件指针, 后续各 Stage 复用 (消除重复字符串哈希查找)
    if (_signal_aggregators) {
        auto it = _signal_aggregators->find(tc.code);
        if (it != _signal_aggregators->end())
            tc.aggregator = it->second.get();
    }
    if (_market_data) {
        auto it = _market_data->find(tc.code);
        if (it != _market_data->end())
            tc.book = it->second.get();
    }
    if (_quoters) {
        auto it = _quoters->find(tc.code);
        if (it != _quoters->end())
            tc.quoter = it->second.get();
    }
    if (_spread_opts) {
        auto it = _spread_opts->find(tc.code);
        if (it != _spread_opts->end())
            tc.spread_opt = it->second.get();
    }

    // Stage 2: Update market data (always needed)
    updateMarketData(ctx, tc, tick);

    // 原 "Bug C night_closeout_done && hhmm >= night_close_time" 恢复死锁块已删除 (CORE-11d):
    // 夜盘 COMPLETED 恢复由 CloseoutOrchestrator 在次日白盘 09:00 section reset + consumeSessionResumeReady 驱动,
    // 绝不在 23:00 收盘点恢复夜盘报价; 跨 section 恢复由上方前置 tryConsumeCloseoutResume 与 processTrigger 消费保证。

    _event_dispatcher.dispatch(CoordinatorEvent::TickReceived);  // C10: fire at processTick entry

    // ===== Market Making Pipeline =====
    if (_cfg.use_market_making) {
        // Stage 3: Update signals (MM only)
        updateSignals(ctx, tc, tick);

        // Stage 4: Check risk
        if (!_risk_coord.checkRisk(ctx, tc, _toxic_pause_active)) {
            if (_perf_monitor)
                _perf_monitor->recordEarlyExit(7); // P-7 桶7: checkRisk false 早退
            // BLOCK_SIDE / HALT 时仍执行 taker 减仓 - 减仓是恢复正常的关键手段;
            // 撤单维护已在函数前部执行, 本早退不会冻结撤单确认/重发与 zombie 释放。
            _risk_coord.checkTakerReduce(ctx, _last_exchange_time_ms);
            result.processed = true;
            return result;
        }

        // Stage 5: 撤单维护已在函数前部 processCancelMaintenance 单点执行, 此处仅回填本拍维护结果 (不重复消费缓冲)
        result.order_canceled = _last_maint_canceled;

        // Stage 5.5: v7.1 taker 紧急减仓 (穿仓主动吃单; 报价不停, 与之并行)
        _risk_coord.checkTakerReduce(ctx, _last_exchange_time_ms);

        // Stage 6: Process quoting (MM core)
        result.quote_placed = processQuoting(ctx, tc, tick);
    }

    // ===== Arbitrage Pipeline =====
    // Note: Arbitrage processing is handled by UftFutuMmStrategy::processSpreadArbitrage
    // when use_spread_arbitrage is enabled

    // Stage 7.5: Position reduction removed — skew+clamp handles inventory reduction via quote offset
    // (attemptPositionReduction used 3-tick cross-spread which was too costly;
    //  enhanced skew with clamp+scale now drives ask to mid for natural reduction)

    // (V8-R3: Stage 8 adaptiveParam 空占位已删除)

    result.processed = true;
    _tick_count++;

    perf_completed_normally = true; // RAII epilogue 据此只把正常完成路径计入 t2q/throughput 样本
    return result;
}

void StrategyCoordinator::finishProcessTickPerf(uint64_t start_steady_ns, bool completed_normally,
                                                ProcessingResult& result, uint64_t tsc_tick0)
{
    const bool perf_on = (_perf_monitor && _cfg.perf_enabled);
    if (!perf_on)
        return;

    // 单调时钟差 (带回拨保护与异常大值 >5s 过滤, 杜绝 CLOCK_REALTIME 回拨负值转 uint64 变成 584 年脏样本)
    const uint64_t end_steady_ns = futu::steadyNowNs();
    const uint64_t elapsed_ns = (end_steady_ns >= start_steady_ns) ? (end_steady_ns - start_steady_ns) : 0;

    if (completed_normally) {
        result.processing_time_ns = elapsed_ns;
        if (elapsed_ns > 0 && elapsed_ns < 5ULL * 1000000000ULL) {
            _perf_monitor->recordTickToQuote(elapsed_ns);
            _perf_monitor->recordTickProcessed();
            if (tsc_tick0 > 0)
                _perf_monitor->recordSignalToOrder(TscClock::toNs(TscClock::now() - tsc_tick0));
        }
    }

    // P0: 1s/60s/5min 结窗与 KPI 输出改由单调推进的 steady 时钟节拍驱动, 且在所有早退路径同样执行 ——
    // 休市/halt/closeout 持续早退时窗口仍按期 evaluateAndResetWindow 衰减关闭, 不再残留休市前旧样本跨时段污染 p99。
    const uint64_t now_steady_ms = maintSteadyNowMs();
    if (_last_perf_ms == 0 || now_steady_ms < _last_perf_ms || now_steady_ms - _last_perf_ms >= 1000) {
        _perf_monitor->updatePerSecondCounters();
        _perf_monitor->checkThresholds(now_steady_ms);
        _last_perf_ms = now_steady_ms;
    }

    if (_last_summary_ms == 0 || now_steady_ms < _last_summary_ms || now_steady_ms - _last_summary_ms >= 60000) {
        WTSLogger::info("[PERF] {}", _perf_monitor->getSummary());
        _last_summary_ms = now_steady_ms;
        _perf_monitor->evaluateAndResetWindow();
    }

    if (_last_kpi_ms == 0 || now_steady_ms < _last_kpi_ms || now_steady_ms - _last_kpi_ms >= 300000) {
        uint64_t reallag = _portfolio ? _portfolio->getRealizedLagEvents() : 0;
        uint64_t shadowstale = _portfolio ? _portfolio->getShadowStaleEvents() : 0;
        WTSLogger::info("[PERF] kpi {} reallag={} shadowstale={} hotlog={}/{} halt_shadow={}",
                        _perf_monitor->formatKpi(),
                        reallag >= _last_reallag ? (reallag - _last_reallag) : reallag,
                        shadowstale >= _last_shadowstale ? (shadowstale - _last_shadowstale) : shadowstale,
                        HotLogGate::emitted(),
                        HotLogGate::skipped(),
                        _halt_shadow_mismatch);
        WTSLogger::info("[PERF] halt-gate {}", HaltGate::statusLine(_haltBits()));
        if (_risk_monitor) {
            WTSLogger::info("[PERF] recovery-gate rejects={} last=[{}]",
                            _risk_monitor->getRecoveryRejectCount(),
                            _risk_monitor->getLastRecoveryRejectReason());
        }
        _last_reallag = reallag;
        _last_shadowstale = shadowstale;
        _last_kpi_ms = now_steady_ms;
    }
}

//==========================================================================
// Stage 0.5: Session Section Break (v7.1)
//   每节收盘前 N 分钟: 撤全部报价 + arb 在途单, 暂停报价/套利;
//   下一节首 tick 自动恢复。每日最后一节跳过 (closeout 状态机处理)。
//   例 EC(FD0900): 10:15/11:30 休息段, 15:00 归 closeout。
//==========================================================================

void StrategyCoordinator::onCloseoutTimer(wtp::IUftStraCtx* ctx, uint64_t now_ms)
{
    if (!ctx)
        return;
    _last_uft_ctx = ctx;

    // CORE-07: 定时器兜底同步推进撤单维护 —— 行情长静默无 tick 时超时撤单重发/zombie 温和重探与释放也不冻结。
    // 业务时钟与 quoter place_time/cancel_time 同域: 最近 tick 业务基准 + steady 推进量 (无基准回退传入 now_ms)。
    const uint64_t st_now = maintSteadyNowMs();
    uint64_t biz_now = now_ms;
    if (_replay_clock_mode) {
        // 回测回放模式: 不做 steady 推进外推, 直接用纯回放业务时钟
        if (_last_exchange_time_ms > 0)
            biz_now = _last_exchange_time_ms;
        else if (_last_tick_biz_ms > 0)
            biz_now = _last_tick_biz_ms;
        else
            biz_now = 0;
    } else if (_last_tick_biz_ms > 0 && st_now >= _last_tick_biz_steady_ms) {
        biz_now = _last_tick_biz_ms + (st_now - _last_tick_biz_steady_ms);
    }
    // timer 兜底走非报价维护节拍 (1s steady 外层节流, 不做报价优化 STALE —— 休市/静默期无新鲜 mid 绝不判 STALE);
    // 正常报价态每拍 tick 路径已以 allow_stale=true 执行高频维护。
    processCancelMaintenance(ctx, biz_now, false /*allow_stale*/, std::string(), 0.0, 1.0);

    // 2026-12-22: 定时器兜底 —— 无 tick 时推进 closeout 状态机/追价 (内部 IDLE/COMPLETED 早退)。
    bool sess_ok = true;
    if (_quoters && !_quoters->empty())
        sess_ok = isOrderSubmissionAllowed(ctx, _quoters->begin()->first.c_str());
    if (_closeout_orch) {
        _closeout_orch->onTimer(ctx, now_ms, sess_ok);
        tryConsumeCloseoutResume();
    }
}

bool StrategyCoordinator::processSectionBreak(wtp::IUftStraCtx* ctx, TickContext& tc)
{
    if (_cfg.section_break_seconds_before == 0) {
        _section_break_active = false;
        _last_break_cancel_steady_ms = 0;
        return false;
    }

    // 5A-1: 窗口判定统一走 SessionPhaseManager; sess 指针取回缓存进 TickContext
    wtp::WTSSessionInfo* sess = _phase_mgr.getSession(tc.code);
    tc.session = sess;
    if (!sess)
        return false;

    // CORE-01: 用当前真实墙钟 (实盘) 或当前 tick actiontime (回测) 判 inSectionBreak,
    // 不用滞后一拍的 tc.time_hms/tc.secs_in_min —— 消除 11:29:45 后断供 17s、11:30:02 tick 仍拿 11:29:45
    // 判未进 break 穿透挂新单的自产残留单路径。
    const uint32_t actiontime = (tc.actiontime > 0) ? tc.actiontime : _last_tick_actiontime;
    uint32_t cur_hhmm = 0, secs_in_min = 0;
    currentSessionTime(ctx, actiontime, cur_hhmm, secs_in_min);
    tc.time_hms = cur_hhmm;
    tc.secs_in_min = secs_in_min; // 分钟内秒 0..59 (inSectionBreak 第三参期望单位即 0..59, 非 ssmmm!)

    const bool in_break = _phase_mgr.inSectionBreak(tc.code, cur_hhmm, secs_in_min);

    if (in_break) {
        if (!_section_break_active) {
            _section_break_active = true;
            WTSLogger::info("[SECTION_BREAK] {} entering break window at {} ({}s before section end), cancel all + "
                            "pause quoting/arb",
                            tc.code,
                            cur_hhmm,
                            _cfg.section_break_seconds_before);
            // 撤全部做市报价
            if (_quoters) {
                for (auto& [code, quoter] : *_quoters) {
                    if (quoter)
                        quoter->cancelAll(ctx);
                }
            }
            flushBilateralStats(ctx, cur_hhmm, secs_in_min);
            // 撤 arb/hedge 在途单 + 停 arb 信号执行
            if (_order_router) {
                _order_router->cancelAllBySource(ctx, Source::ARBITRAGE);
                _order_router->cancelAllBySource(ctx, Source::HEDGING);
            }
            if (_arb_executor) {
                AsyncArbConfig arbCfg = _arb_executor->getConfig();
                arbCfg.enabled.store(false);
                _arb_executor->setConfig(arbCfg);
            }
            _last_break_cancel_steady_ms = maintSteadyNowMs();
        } else {
            // CORE-01 break 活跃期幂等补撤 (500ms steady 节流):
            // 覆盖休市前撤单被拒(REJECTED_LIVE 清闩锁后单仍在场)/静默吞撤/迟到的补挂单。
            // quoter->cancelAll 内部 B+ tryMarkPendingCancel 去重, 已 pending 的槽位不会重发, 天然幂等;
            // router cancelAllBySource 同样只对 !pending_cancel 的在途单发撤。休市中绝不恢复任何 MM 补挂。
            const uint64_t st_now = maintSteadyNowMs();
            if (_last_break_cancel_steady_ms == 0 || st_now < _last_break_cancel_steady_ms ||
                st_now - _last_break_cancel_steady_ms >= SECTION_BREAK_RECANCEL_INTERVAL_MS) {
                _last_break_cancel_steady_ms = st_now;
                if (_quoters) {
                    for (auto& [code, quoter] : *_quoters) {
                        if (quoter)
                            quoter->cancelAll(ctx);
                    }
                }
                if (_order_router) {
                    // router 非 closeout 在途源 (CLOSEOUT 平仓单不在休市窗口误撤)
                    _order_router->cancelAllBySource(ctx, Source::ARBITRAGE);
                    _order_router->cancelAllBySource(ctx, Source::HEDGING);
                    _order_router->cancelAllBySource(ctx, Source::RISK_REDUCE);
                }
            }
        }
        return true; // 休息段内: 跳过 MM pipeline (报价/对冲/taker)
    }

    // 休息段结束 (含节间空隙结束, 如 13:30 午后开盘) → 恢复
    if (_section_break_active) {
        _section_break_active = false;
        _last_break_cancel_steady_ms = 0;
        bool arb_resumed = false;
        if (_arb_executor) {
            // B2 fix: RISK_HALTED 时不复活 arb - 由 checkRisk 恢复路径统一复活
            if (!HaltGate::blocked(isTradingHalted(), _haltBits())) {
                AsyncArbConfig arbCfg = _arb_executor->getConfig();
                arbCfg.enabled.store(true);
                _arb_executor->setConfig(arbCfg);
                arb_resumed = true;
            }
        }
        WTSLogger::info("[SECTION_BREAK] {} break window ended at {}, resuming quoting{}",
                        tc.code,
                        cur_hhmm,
                        arb_resumed ? "/arb" : " (arb deferred: risk halted)");
    }
    return false;
}

//==========================================================================
// Stage 0: Closeout State Machine
//==========================================================================

//==========================================================================
// Stage 1: Pre-check
//==========================================================================

bool StrategyCoordinator::isOrderSubmissionAllowed(wtp::IUftStraCtx* ctx, const char* code)
{
    // V10-R8-b / CORE-01: 挂单面时段语义单一出口 = 严格交易时段 (bStrict=true) 且非集合竞价撮合分钟。
    // 时钟源: 实盘 currentSessionTime → futu::wallHhmmSecNow (localtime_r, 不走 getCurMin 的 /etc/localtime stat,
    // 也不受 ctx->stra_get_time 断供冻结影响); 回测 → tick actiontime。
    uint32_t hhmm = 0, sec = 0;
    currentSessionTime(ctx, _last_tick_actiontime, hhmm, sec);
    return isHhmmOrderable(code ? code : "", hhmm);
}

bool StrategyCoordinator::preCheck(wtp::IUftStraCtx* ctx, TickContext& tc, wtp::WTSTickData* tick)
{
    if (!tick) {
        return false;
    }

    if (_risk_monitor && _risk_monitor->isCloseoutTriggered()) {
        return false;
    }

    // B4-06: preCheck 不再因频控超限提前 return false 截胡 checkRisk 与撤单维护!
    // 改为只读记录 tc.rate_limit_exceeded:
    //   - 后续 Stage 4 checkRisk 仍能收到 checkRiskLimits 的 ORDER_RATE (orders >= max, max>0) violation,
    //     R8-a 持续超 order_rate_pause_ms → ERROR + 全撤 + HR_RATE_BREACH 链路保持可达;
    //   - 常规限频的"停发新单"效果由 processQuoting 入口检查 tc.rate_limit_exceeded 实现;
    //   - 旧单不遗忘 (撤单维护 processCancelMaintenance 已在 processTick 早退前执行)。
    tc.rate_limit_exceeded = (_risk_monitor && !_risk_monitor->checkRateLimits());

    // Extract prices
    tc.bid_px = tick->bidprice(0);
    tc.ask_px = tick->askprice(0);
    tc.last_px = tick->price(); // L0 触板判定用最新成交价 (无成交时段=0, 由 LimitPricePolicy 守卫)

    // nan/inf tick 防御 — IEEE754 下 nan<=0 == false,会绕过 <=0 校验
    // 历史教训: EC 数据存在 ts=0859... 预开盘 nan tick 污染 SpreadCalculator 的 leg_history,
    // 进而 calculateBeta()=nan → hedge_ratio=nan → delta()=position*nan=nan,蔓延全局
    if (!std::isfinite(tc.bid_px) || !std::isfinite(tc.ask_px)) {
        if ((++_nan_tick_cnt & 0xFFF) == 1) { // 每 4096 次打一条,避免日志洪水
            WTSLogger::warn("StrategyCoordinator: {} non-finite tick bid={} ask={} (cnt={}), skipping",
                            tc.code,
                            tc.bid_px,
                            tc.ask_px,
                            _nan_tick_cnt);
        }
        return false;
    }

    if (tc.bid_px <= 0 || tc.ask_px <= 0) {
        // 锁板单边盘口: 报价循环跳过, L0 触板撤单不会执行 -> 存量单残留。
        // 已知边角: 开盘/跳空即锁板时无前置触板 tick, 残留单挂板价队列,
        // 开板回落时可能被逆选择成交。此处仅告警 (严格撤单需 Quoter 级 cancelAll 入口)。
        // 注: tc.upper/lower_limit 与 tc.tick_size 在本分支之后才填充,
        //     直接读 tick, 且用精确比较 (成交价不可能越过板价)。
        double ul = tick->upperlimit(), ll = tick->lowerlimit();
        if (tc.last_px > 0 && ((ul > 0 && tc.last_px >= ul) || (ll > 0 && tc.last_px <= ll))) {
            if ((++_limit_skip_cnt & 0xFF) == 1) { // 每 256 次打一条,避免日志洪水
                WTSLogger::warn("StrategyCoordinator: {} one-sided book at limit (last={} ul={} ll={}), "
                                "quote cycle skipped, residual orders may remain (cnt={})",
                                tc.code, tc.last_px, ul, ll, _limit_skip_cnt);
            }
        }
        return false;
    }

    tc.mid = (tc.bid_px + tc.ask_px) / 2.0;

    // P0-2: 填充涨跌停价到 TickContext
    tc.upper_limit = tick->upperlimit();
    tc.lower_limit = tick->lowerlimit();

    // Get tick size from portfolio (v7.7: 复用 tc.cs 快照)
    if (_portfolio) {
        if (tc.cs_valid) {
            tc.tick_size = tc.cs.tick_size;
        }
    }

    // tick_size=0保护 — 合约信息缺失时除零会导致报价计算崩溃
    if (tc.tick_size <= 0) {
        WTSLogger::warn("StrategyCoordinator: {} tick_size=0 (contract info missing), skipping tick", tc.code);
        return false;
    }

    // 真正的交易时段检查 (CORE-01: 删除原用滞后 tc.time_hms + 非严格 isInTradingTime(bStrict=false)
    // 覆盖 tc.is_trading_session 的代码 —— 非严格默认把 1130/1500 最后一分钟算交易中, 与入口正确值分叉)。
    // 统一用与 isOrderSubmissionAllowed 同源的当前 HHMM + bStrict=true + 竞价撮合分钟排除。
    uint32_t cur_hhmm = 0, cur_sec = 0;
    currentSessionTime(ctx, (tick->actiontime() > 0) ? tick->actiontime() : tc.actiontime, cur_hhmm, cur_sec);
    tc.is_trading_session = isHhmmOrderable(tc.code, cur_hhmm);
    if (!tc.is_trading_session) {
        WTSLogger::debug("StrategyCoordinator: {} not in strict trading session at {:04d}, skipping",
                         tc.code, cur_hhmm);
    }

    return tc.is_trading_session;
}

//==========================================================================
// Stage 2: Update Market Data
//==========================================================================

void StrategyCoordinator::updateMarketData(wtp::IUftStraCtx* ctx, TickContext& tc, wtp::WTSTickData* tick)
{
    // Update portfolio (position and prices)
    if (_portfolio) {
        _portfolio->onTick(tc.code.c_str(), tick);
        _portfolio->setShadowFromEngine(tc.code,
                                        ctx->stra_get_local_position(tc.code.c_str()),
                                        ctx->stra_get_local_closeprofit(tc.code.c_str()),
                                        ctx->stra_get_local_posprofit(tc.code.c_str()));
        auto mid_it = _last_mid.find(tc.code);
        if (mid_it != _last_mid.end() && mid_it->second)
            mid_it->second->v.store(tc.mid, std::memory_order_relaxed);

        // §20.7-S1: 单次取锁取全部聚合 (原 delta/exposure 两次独立取锁)
        const auto _agg_snap = _portfolio->getAggregates();
        _global_portfolio_ctx.total_delta = _agg_snap.total_delta;
        _global_portfolio_ctx.total_exposure = _agg_snap.total_exposure;
        _global_portfolio_ctx.related.clear();
        _portfolio_ctx_dirty = false;

        // perf#4: 单 tick 内复用 (processTick 期间持仓不变), 后续 Stage 免重复 O(n) 扫描
        tc.total_delta = _global_portfolio_ctx.total_delta;
        tc.total_exposure = _global_portfolio_ctx.total_exposure;

        // A2 fix: publish atomic PnL snapshot for arb thread (lock-free on x86-64)
        _portfolio->publishPnLSnapshot();
    }
}

//==========================================================================
// Stage 3: Update Signals
//==========================================================================

void StrategyCoordinator::updateSignals(wtp::IUftStraCtx* ctx, const TickContext& tc, wtp::WTSTickData* tick)
{
    //==========================================================================
    // 错误处理：SignalAggregator 未初始化
    // 新架构默认启用，此分支仅在初始化失败时执行
    //==========================================================================
    if (!_signal_aggregators || !_market_data) {
        WTSLogger::error("StrategyCoordinator: SignalAggregator not initialized, skipping signal update");
        return;
    }

    // 1. 更新 MarketDataContext（唯一数据源）— 复用 processTick 入口解析的指针
    MarketDataContext* book = tc.book;
    if (!book) {
        auto book_it = _market_data->find(tc.code);
        if (book_it == _market_data->end() || !book_it->second) {
            return;
        }
        book = book_it->second.get();
    }
    book->onTick(tick);

    // 2. 使用 SignalAggregator 聚合所有信号 — 复用入口解析的指针
    SignalAggregator* aggregator = tc.aggregator;
    if (!aggregator) {
        auto agg_it = _signal_aggregators->find(tc.code);
        if (agg_it == _signal_aggregators->end() || !agg_it->second) {
            return;
        }
        aggregator = agg_it->second.get();
    }

    const SignalContext& sig_ctx = aggregator->update(*book);

    //==========================================================================
    // §6.4 / CORE-13: 先算本拍毒性结果再切相位 (消除旧实现头部门读上一拍 _toxic_pause_active、
    // Step7 末尾才算新值导致毒性首 tick 裸报价一轮的滞后一拍盲区)。
    // 保持原 Step4 → Step6 → Step7 的数据输入相对顺序不变。
    //==========================================================================
    // 4. 更新毒性检测器 (使用 SignalContext 的信号)
    if (_cfg.use_toxicity_detector && _toxicity && sig_ctx.alpha.valid) {
        AlphaResult alpha_res;
        alpha_res.alpha = sig_ctx.alpha.alpha;
        alpha_res.ofi_component = sig_ctx.alpha.ofi_component;
        alpha_res.is_strong_signal = sig_ctx.alpha.is_strong_signal;
        alpha_res.timestamp = sig_ctx.timestamp;

        TradeImbalanceResult trade_res;
        trade_res.net_flow = sig_ctx.trade_flow.net_flow;
        trade_res.imbalance_ratio = sig_ctx.trade_flow.net_flow_normalized;
        trade_res.large_trade_ratio = sig_ctx.trade_flow.large_trade_ratio;

        _toxicity->updateMarketAlpha(alpha_res, trade_res);
    }

    // 6. 更新 self trade calibrator (保持在毒性 analyze 之前, 与原 Step6→Step7 顺序一致)
    if (_self_trade_calibrator && _backlog_ladder.level < 1) {
        _self_trade_calibrator->onTick(tc.code, tc.mid, tc.timestamp);
    }

    // 7. 本拍毒性检测与 _toxic_pause_active 计算
    ToxicityMetrics tox;
    bool tox_analyzed = false;
    if (_cfg.use_toxicity_detector && _toxicity) {
        _toxicity->onTickVolume(tc.code.c_str(), tick);
        tox = _toxicity->analyze();
        tox_analyzed = true;

        if ((_tick_count % 50) == 0 && _backlog_ladder.level == 0) {
            if (futu::HotLogGate::hit()) {
                WTSLogger::debug("[TOXIC] {} score={:.4f} vpin={:.4f} is_toxic={}",
                                 tc.code,
                                 tox.toxic_score,
                                 tox.predictive_toxicity,
                                 tox.is_toxic);
            }
        }

        if (tox.is_toxic)
            _toxic_resume_time = tc.timestamp + _cfg.modules.toxicity_cooloff_ms;
        _toxic_pause_active = (tc.timestamp < _toxic_resume_time);
    } else {
        // 开关关闭或模块缺失 → 恒 false (注释承诺语义落实, 热关开关不残留上一拍 true)
        _toxic_pause_active = false;
        _toxic_resume_time = 0;
    }

    //==========================================================================
    // 按合约维护 MARKET / TOXICITY 暂停集合 (§6.4, 消除单布尔跨合约互踩):
    //   - A 合约 shouldPause()/toxic → 只把 A 加入集合; B 正常 tick 只从集合移除 B 自己的 code;
    //   - 策略级 qphase 对外镜像由集合聚合: 集合非空保持 MARKET/TOXICITY, 绝不被 B 的 normal tick
    //     tryResumeFrom(MARKET) 翻回 NORMAL 抹掉 A 的暂停;
    //   - 按合约停报、按合约撤该合约存量 MM 单 (每合约 500ms steady 节流幂等 cancelAll, 不再靠单一全局
    //     _pause_cancel_active 边沿只撤当前合约), 不株连未暂停合约的正常报价 (processQuoting/requote 按集合拦截)。
    //==========================================================================
    if (sig_ctx.shouldPause())
        _market_pause_codes.insert(tc.code);
    else
        _market_pause_codes.erase(tc.code);

    if (_toxic_pause_active)
        _toxic_pause_codes.insert(tc.code);
    else
        _toxic_pause_codes.erase(tc.code);

    bool toxic_pause_entered = false;
    bool market_pause_now = false;
    if (_trading_state) {
        if (!_toxic_pause_codes.empty()) {
            // TOXICITY 优先 (setQuotingPhase 对 RISK_HALTED 有 CAS 守卫不会抢占风控硬停)
            _trading_state->setQuotingPhase(QuotingPhase::TOXICITY);
        } else if (!_market_pause_codes.empty()) {
            _trading_state->setQuotingPhase(QuotingPhase::MARKET);
        } else {
            // 两集合皆空才尝试回 NORMAL (tryResumeFrom 精确匹配, 不会误翻 RISK_HALTED/ERROR)
            _trading_state->tryResumeFrom(QuotingPhase::TOXICITY);
            _trading_state->tryResumeFrom(QuotingPhase::MARKET);
        }
        toxic_pause_entered = (_trading_state->qphase == QuotingPhase::TOXICITY);
        market_pause_now = (_trading_state->qphase == QuotingPhase::MARKET);
    }

    const bool code_paused_now = (_market_pause_codes.count(tc.code) > 0) ||
                                 (_toxic_pause_codes.count(tc.code) > 0);
    if (code_paused_now && tc.quoter) {
        const uint64_t st_now = maintSteadyNowMs();
        auto it = _pause_cancel_steady_ms.find(tc.code);
        if (it == _pause_cancel_steady_ms.end() || st_now < it->second ||
            st_now - it->second >= PAUSE_CODE_RECANCEL_INTERVAL_MS) {
            tc.quoter->cancelAll(ctx); // B+ tryMarkPendingCancel 幂等去重
            _pause_cancel_steady_ms[tc.code] = st_now;
        }
    }
    _pause_cancel_active = code_paused_now; // 兼容镜像 (观测用, 不再作全局撤单边沿门)

    // DIAG: 限频诊断日志, 统一标注暂停源 (5s 节流, 业务时钟带回拨保护)
    if ((code_paused_now || market_pause_now || toxic_pause_entered) &&
        (_last_pause_diag_ms == 0 || tc.timestamp < _last_pause_diag_ms || tc.timestamp - _last_pause_diag_ms > 5000)) {
        WTSLogger::warn("[DIAG] {} pause active: market_code={} toxicity_active={} qphase_market={} qphase_tox={} "
                        "vol_tier={} realized_vol={:.6f} vol_percentile={:.1f} market_set={} toxic_set={}",
                        tc.code,
                        _market_pause_codes.count(tc.code) > 0,
                        _toxic_pause_active,
                        market_pause_now,
                        toxic_pause_entered,
                        (int)sig_ctx.volatility.vol_tier,
                        sig_ctx.volatility.realized_vol,
                        sig_ctx.volatility.vol_percentile,
                        _market_pause_codes.size(),
                        _toxic_pause_codes.size());
        _last_pause_diag_ms = tc.timestamp;
    }

    // V10-R11 Step-1: episode 观测 — 相位实际进入/退出 TOXICITY 的边沿
    if (toxic_pause_entered && !_toxic_episode_open) {
        _toxic_episode_open = true;
        _toxic_episode_start_ms = tc.timestamp;
        _toxic_episode_peak = tox_analyzed ? tox.toxic_score : 0.0;
        WTSLogger::warn("[TOXIC-EPISODE] {} enter", tc.code);
    } else if (!toxic_pause_entered && _toxic_episode_open) {
        _toxic_episode_open = false;
        WTSLogger::warn("[TOXIC-EPISODE] exit duration={}ms peak={:.3f}",
                        tc.timestamp - _toxic_episode_start_ms, _toxic_episode_peak);
        _toxic_episode_peak = 0.0;
    } else if (_toxic_episode_open && tox_analyzed && tox.toxic_score > _toxic_episode_peak) {
        _toxic_episode_peak = tox.toxic_score;
    }
}

//==========================================================================
// Stage 4: Check Risk Limits
//==========================================================================

//==========================================================================
// Stage 5: Process Quoting
//==========================================================================

bool StrategyCoordinator::processQuoting(wtp::IUftStraCtx* ctx, TickContext& tc, wtp::WTSTickData* tick)
{
    if (!tick)
        return false;
    // CORE-01: 休市硬门 (即便外部直接调用 processQuoting 也绝不穿透发新 MM 单)
    if (_section_break_active || isInSectionBreakNow(ctx, tc.code, tick->actiontime() > 0 ? tick->actiontime() : tc.actiontime))
        return false;

    // closeout 活跃/COMPLETED 等跨 section 复位前窗口一律不挂 MM 新单
    if (_risk_monitor && (_risk_monitor->isCloseoutActivelyFlattening() || _risk_monitor->isCloseoutActiveForMmPause()))
        return false;

    // B4-06: 常规限频停发新单 (checkRisk 已在 Stage 4 先行执行, ORDER_RATE 与 R8-a 未被截胡)
    if (tc.rate_limit_exceeded)
        return false;

    // F-core P1-6 阶段 2: 门禁统一求值 —— 按合约停报语义 (canQuoteForCode: 集合内合约/全局 MARKET/TOXICITY
    // 才拦截, 兄弟合约的 qphase 镜像不误伤未暂停合约的正常报价)
    if (HaltGate::blocked(!canQuoteForCode(tc.code), _haltBits())) {
        return false;
    }

    if (!_quoters || !_portfolio)
        return false;

    if (!tc.quoter)
        return false;

    // 显式 per-code 停报集合防御 (冗余于 canQuoteForCode, 防未来镜像逻辑改动漏拦)
    if (_market_pause_codes.count(tc.code) > 0 || _toxic_pause_codes.count(tc.code) > 0) {
        tc.quoter->cancelAll(ctx);
        return false;
    }

    //==========================================================================
    // 0.5 冷启动保护：信号源未热身时使用 maxSpreadMult 保守报价
    // B4-05: 阈值改用独立无量纲 _cfg.cold_start_confidence (默认 0.1, 带 (0,1) 合法性防御),
    //        彻底与 alpha_sensitivity 解耦 (热调 alpha_sensitivity=200 不再使阈值变 1.0 永久 cold_start)。
    //==========================================================================
    bool cold_start = false;
    const double cs_conf_thresh = (_cfg.cold_start_confidence > 0.0 && _cfg.cold_start_confidence < 1.0)
                                      ? _cfg.cold_start_confidence
                                      : 0.1;
    if (tc.aggregator) {
        const SignalContext& sc = tc.aggregator->getContext();
        if (!sc.alpha.valid || sc.alpha.confidence < cs_conf_thresh) {
            cold_start = true;
        }
    }

    //==========================================================================
    // 1. 获取市场信号上下文 (Alpha, Volatility Tier)
    //==========================================================================
    double alpha = 0.0;
    const SignalContext* sig_ctx = nullptr;
    if (tc.aggregator) {
        sig_ctx = &(tc.aggregator->getContext());
        alpha = sig_ctx->alpha.valid ? sig_ctx->alpha.alpha : 0.0;
    }

    //==========================================================================
    // 2. 准备组合上下文 (从全局缓存构建单合约特定部分)
    //==========================================================================
    PortfolioContext p_ctx = _global_portfolio_ctx;

    const ContractState* cs = tc.cs_valid ? &tc.cs : nullptr; // v7.7: 复用 preCheck 快照
    if (cs) {
        p_ctx.current_multiplier = cs->multiplier;
        p_ctx.current_hedge_ratio = cs->hedge_ratio;
        p_ctx.current_price = tc.mid;
        p_ctx.contract_max_delta = cs->contract_max_delta;
    }

    //==========================================================================
    // 2.5 v3/v7.1 软风控前置: 统一 delta 利用率口径 (2026-08-19 语义边界原则)
    //   (delta+同向pending×hr)/contract_max_delta — skew 归一化注入 + quoter qty衰减/义务 共用
    //   maxPosition 仅用于风控硬闸门 (checkHardPositionRisk 内 halt_quoting)
    //==========================================================================
    PreTradeDecision decision;
    if (_risk_monitor) {
        // A3: 优先复用 TickContext.cs (preCheck 入口已快照), 消除重复递归锁+拷贝
        decision = tc.cs_valid
            ? _risk_monitor->checkPreTradePosition(tc.cs, _order_tracker, tc.timestamp)
            : _risk_monitor->checkPreTradePosition(tc.code, _portfolio, _order_tracker, tc.timestamp);
        // v7.8: rate-limit HALT_QUOTING logs to enter/exit transitions only
        if (cs && cs->max_position > 0) {
            bool& last_halted = _halt_quoting_state[tc.code];
            if (decision.risk.halt_quoting && !last_halted) {
                // 2026-08-26: halt_quoting 有两个触发源 (zombie 撤单闩锁 / maxPosition
                // 硬闸门), 原日志一律打印 "exceeds maxPosition" 造成误诊 (如 net -9
                // "exceeds" 60)。日志显式标注触发源, 数值原样输出供核对。
                const char* trigger = _risk_monitor->isZombieHalted(tc.code)
                                          ? "zombie-cancel-latch"
                                          : "maxPosition";
                WTSLogger::error("[RISK] {} HALT_QUOTING [{}]: net position {:.0f} (maxPosition {:.0f}) "
                                 "-> ALL quoting paused for this contract (risk control)",
                                 tc.code,
                                 trigger,
                                 cs->position,
                                 cs->max_position);
            } else if (!decision.risk.halt_quoting && last_halted) {
                WTSLogger::info("[RISK] {} HALT_QUOTING lifted: net position {:.0f} (maxPosition {:.0f}) "
                                "-> quoting resumed",
                                tc.code,
                                cs->position,
                                cs->max_position);
            }
            last_halted = decision.risk.halt_quoting;
        }

        // v7.1: 带符号 delta 利用率注入 skew (正=多 负=空, 取较大侧)
        //   —— projected 口径 (含同向 pending×hr), 消费方 = force_obligation/qty 衰减
        if (cs && cs->contract_max_delta > 0) {
            p_ctx.contract_delta_util = (decision.strategy.long_delta_util >= decision.strategy.short_delta_util)
                                            ? decision.strategy.long_delta_util
                                            : -decision.strategy.short_delta_util;
            p_ctx.contract_delta_util_valid = true;
            // C2(2026-08-24②): skew 改用已实现口径 (不含 pending 投影) ——
            //   语义原则: skew 响应已实现库存, 义务/数量响应前瞻库存(含在途);
            //   穿越授权同步收紧 (主动减仓不被未成交挂单预授权)
            p_ctx.contract_realized_delta_util = cs->delta() / cs->contract_max_delta;
            p_ctx.contract_realized_delta_util_valid = true;
            // §6.1 (行为修正写明): r_c (contract_position_util) 分子由纯手数 position 改为合约 delta
            //   cs->delta() = position * hedge_ratio (AGENTS §2 「策略逻辑全部环节只用 delta」裁定;
            //   hr=1 默认未初始化时与 position 数值完全一致)。分母仍用 contract_max_delta 软限 (绝不用 maxPosition)。
            const double cs_delta_now = cs->delta();
            p_ctx.contract_position_util = (std::isfinite(cs_delta_now) ? cs_delta_now : cs->position) /
                                           cs->contract_max_delta;
            p_ctx.contract_position_util_valid = true;
            {
                double hr_now = cs->hedge_ratio;
                if (hr_now > 0 && std::isfinite(hr_now))
                {
                    auto it = _hr_slow.find(tc.code);
                    if (it == _hr_slow.end())
                    {
                        _hr_slow.emplace(tc.code, hr_now);
                        _hr_slow_last_ms[tc.code] = tc.timestamp;
                    }
                    else
                    {
                        uint64_t& last = _hr_slow_last_ms[tc.code];
                        double dt = (tc.timestamp > last) ? double(tc.timestamp - last) : 0.0;
                        double alpha = std::min(1.0, dt / std::max(1.0, (double)_cfg.modules.hr_slow_window_ms));
                        it->second += (hr_now - it->second) * alpha;
                        last = tc.timestamp;
                    }
                }
                // 纯化组合 delta: Σ position_c × hr_slow_c (本策略合约集合)
                double tot = 0.0;
                if (_quoters)
                {
                    for (const auto& kv : *_quoters)
                    {
                        const ContractState* pcs = _portfolio ? _portfolio->getContract(kv.first) : NULL;
                        if (pcs == NULL)
                            continue;
                        auto hit = _hr_slow.find(kv.first);
                        double hr = (hit != _hr_slow.end()) ? hit->second : pcs->hedge_ratio;
                        tot += pcs->position * hr;
                    }
                }
                p_ctx.total_delta_skew = tot;
            }
        }
    }

    //==========================================================================
    // 3. 使用 SpreadOptimizer 计算动态 Skew 和价差倍数
    //==========================================================================
    double skew = 0.0;
    double spread_mult = 1.0;
    // spreadOptimizer 恒启用；仅在信号上下文缺失(sig_ctx==null)时退化为对称报价。
    // 退化价差使用配置 base_spread（来自恒存在的 SpreadOptimizer），不再硬编码 2.0。
    // M5 修复(2026-12-07 复核): 兜底价差改用 quoter 配置值 —— 硬编码 2.0 在 spread_opt 条件化时
    // (如未来提供 enabled 开关)即成错参照。quoter 与 spread_opt 同源按 _contract_infos 构建,
    // 其 _cfg.base_spread 接收 live 热参内核更新与配置装配, 是 spread_opt 之外最贴近主路径的
    // 量纲一致来源(tick 倍数); 末级 2.0 与 QuoterConfig 缺省一致, 仅 spread_opt 与 quoter 双缺失
    // (use_market_making=false, 报价链路不跑)时可达, 纯防御。
    double fallback_spread = tc.spread_opt ? tc.spread_opt->getParams().base_spread
                                           : (tc.quoter ? tc.quoter->config().base_spread : 2.0);
    if (!std::isfinite(fallback_spread) || fallback_spread < 0.0)
        fallback_spread = 2.0;
    // §6.1: base_spread 在 SpreadOptimizer 为全宽口径 (half = base_spread/2, 见 SpreadOptimizer.cpp half_spread_price),
    // 退化兜底也必须取半宽 half = base_spread*0.5, 消除旧 mid ∓ base_spread*tick 把全宽当半宽导致价差瞬间翻倍。
    const double fallback_half_spread = fallback_spread * 0.5;
    double l0_bid = tc.mid - fallback_half_spread * tc.tick_size;
    double l0_ask = tc.mid + fallback_half_spread * tc.tick_size;

    if (tc.spread_opt && sig_ctx) {
        double contractDelta = cs ? cs->delta() : 0.0;

        GLFTResult res =
            tc.spread_opt->computeOptimalQuote(tc.mid, contractDelta, *sig_ctx, _cfg.modules.alpha_sensitivity, &p_ctx);

        // CORE-13.1-1: 消费 SpreadOptimizer 的 pause_quoting (交叉/runaway spread/shouldPause 等):
        // 不为该合约挂新单, 幂等撤该合约已有存量 MM 单防自成交/风险带, 然后本轮该合约不报价
        // (返回 false 交上层处理后续合约, 不中断其它正常合约报价)。
        if (res.pause_quoting) {
            _pause_quoting_codes.insert(tc.code); // 供 Td 撤成事件补挂 requoteAfterFill 拦截, 防撤后补回振荡
            if (tc.quoter)
                tc.quoter->cancelAll(ctx);
            if (futu::HotLogGate::hit()) {
                WTSLogger::warn("[QUOTING] {} SpreadOptimizer pause_quoting=true -> cancel MM quotes and skip new orders",
                                tc.code);
            }
            return false;
        }
        _pause_quoting_codes.erase(tc.code); // 恢复正常报价时清除事件补挂保护标记

        skew = res.inventory_skew;
        spread_mult = res.spread_mult;
        l0_bid = res.bid_price;
        l0_ask = res.ask_price;
    }

    //==========================================================================
    // 3.1-3.3 报价决策链 (5A-2 QuotePolicyChain)
    //   执行顺序与旧内联实现严格一致:
    //   RiskWiden(软风控倍数) → ArbCloseSync(B2抑制+B6观测) → Toxicity(毒性冷却)
    //   → LimitPrice(涨跌停L1/L2/L3) → ColdStart(冷启动保守重算) → FillRetreat(成交后退)
    //==========================================================================
    QuotePolicyContext pctx;
    pctx.code = tc.code;
    pctx.mid = tc.mid;
    pctx.tick_size = tc.tick_size;
    pctx.upper_limit = tc.upper_limit;
    pctx.lower_limit = tc.lower_limit;
    pctx.last_price = tc.last_px;
    pctx.timestamp = tc.timestamp;
    pctx.cold_start = cold_start;
    pctx.spread_opt = tc.spread_opt;
    pctx.arb_manager = _arb_manager;
    pctx.calibrator = _self_trade_calibrator;

    QuoteState qs;
    qs.skew = skew;
    qs.spread_mult = spread_mult;
    qs.l0_bid = l0_bid;
    qs.l0_ask = l0_ask;
    // allow 初始化: 按合约可报价口径 (不被兄弟合约的 MARKET/TOXICITY qphase 镜像株连) + 方向软禁
    const bool code_can_quote = canQuoteForCode(tc.code);
    qs.allow_bid = code_can_quote && (_trading_state ? !_trading_state->long_blocked.load(std::memory_order_acquire) : true);
    qs.allow_ask = code_can_quote && (_trading_state ? !_trading_state->short_blocked.load(std::memory_order_acquire) : true);

    _quote_chain.run(pctx, qs);

    skew = qs.skew;
    spread_mult = qs.spread_mult;
    l0_bid = qs.l0_bid;
    l0_ask = qs.l0_ask;
    bool allow_bid = qs.allow_bid;
    bool allow_ask = qs.allow_ask;

    //==========================================================================
    // 4. 执行报价发布
    //==========================================================================
    // Pending drain: per-side pending 超限 -> 撤该侧旧单 + 该侧 allow=false
    if (decision.risk.pending_drain_bid || decision.risk.pending_drain_ask) {
        if (decision.risk.pending_drain_bid) {
            tc.quoter->cancelSide(ctx, true);
            allow_bid = false;
        }
        if (decision.risk.pending_drain_ask) {
            tc.quoter->cancelSide(ctx, false);
            allow_ask = false;
        }
        WTSLogger::debug("[DRAIN] {} bid_drain={} ask_drain={} -> cancel+skip drained side",
                         tc.code,
                         decision.risk.pending_drain_bid,
                         decision.risk.pending_drain_ask);
    }

    // v7.1: 缓存最终报价参数, 供 requoteAfterFill 成交后立即重挂使用
    {
        RecursiveSpinGuard _g(_last_quote_lock);
        CachedQuote& cq = _last_quote_params[tc.code];
        cq.mid = tc.mid;
        cq.l0_bid = l0_bid;
        cq.l0_ask = l0_ask;
        cq.spread_mult = spread_mult;
        cq.allow_bid = allow_bid;
        cq.allow_ask = allow_ask;
        cq.decision = decision;
        cq.upper_limit = tick->upperlimit();
        cq.lower_limit = tick->lowerlimit();
        cq.best_bid = tick->bidprice(0);
        cq.best_ask = tick->askprice(0);
        cq.timestamp = tc.timestamp;
        cq.cold_start = cold_start;
        cq.valid = true;
    }

    // V8-P0-2: MM 报单计入 ORDER_RATE 频控 -- 此前 recordOrder 仅 taker/arb
    // 调用, 最高频的 MM 报单路径零计数, 频控对其失明; refreshQuotes 返回值
    // 为本轮实际挂单数 (handleObligation/Flexible/Bilateral 全部汇聚于此)
    {
        // V10-R7e/WS-F: refreshQuotes 持锁时长埋点 (Md 单写; 去大锁验收判据,
        // 含锁内穿越 stra_* 发单的全程 —— 拆锁后此锁变为真实竞争点)
        // 12-06 U2-7: 非 invariant TSC 环境停用 rdtsc 埋点
        uint64_t _ql_t0 = futu::TscClock::calibrated() ? futu::TscClock::now() : 0;
        // R15-b: 传 uTime/sec 供 quoter tick 驱动双边统计
        uint32_t orders_placed = tc.quoter->refreshQuotes(ctx, FutuQuoter::QuoteRequest{
            tc.mid, l0_bid, l0_ask, spread_mult, allow_bid, allow_ask,
            tc.timestamp, tick->upperlimit(), tick->lowerlimit(),
            tick->bidprice(0), tick->askprice(0),
            tc.time_hms, tc.secs_in_min % 60,
            decision.risk, decision.strategy
        });
        if (_perf_monitor && _ql_t0 > 0)
            _perf_monitor->recordQuoteLockHold(futu::TscClock::toNs(futu::TscClock::now() - _ql_t0));
        if (orders_placed > 0 && _risk_monitor)
            _risk_monitor->recordOrders(orders_placed);
    }

    return true;
}
//==========================================================================
// Stage 6: Process Auto-cancel
//==========================================================================

std::string StrategyCoordinator::resolveOrderCodeForCancelAll(const std::string& code) const
{
    // CORE-14 / D1-02: stra_cancel_all 传下单登记的 ci.code 原串 (即 quoter->_cfg.code = tracker order.code),
    // 不做 stdCodeToFullCode 改写 —— live UftStraContext::stra_cancel_all 按 _order_codes[localid] == stdCode
    // 精确匹配 (原串来自 stra_buy/sell 入参), 回测 mocker 同理; 且绝不传空串 "" (mocker "" 非全撤、live "" 全 ctx 全撤)。
    if (code.empty())
        return std::string();
    if (_quoters) {
        auto it = _quoters->find(code);
        if (it != _quoters->end() && it->second)
            return it->second->config().code;
    }
    return code;
}

void StrategyCoordinator::processCancelMaintenance(wtp::IUftStraCtx* ctx, uint64_t now_ms,
                                                   bool allow_stale, const std::string& stale_code,
                                                   double stale_mid, double stale_tick_size,
                                                   bool force_run)
{
    if (!ctx)
        return;
    _last_uft_ctx = ctx;

    const uint64_t now_steady = maintSteadyNowMs();

    // 1) quoter 槽位与 tracker 一致性收敛 (1s steady 节流, 所有态均做, 不受 break/halt/closeout 早退影响):
    //    收敛 processTradeFill 先 untrack 但终态 on_order 丢失留下的 order_ids tracker-miss 槽, 破除永久 wedge。
    if (_quoters && (_last_slot_reconcile_steady_ms == 0 || now_steady < _last_slot_reconcile_steady_ms ||
                     now_steady - _last_slot_reconcile_steady_ms >= SLOT_RECONCILE_INTERVAL_MS)) {
        _last_slot_reconcile_steady_ms = now_steady;
        for (auto& kv : *_quoters) {
            if (kv.second)
                kv.second->reconcileSlotsWithTracker(ctx);
        }
    }

    // 2) 外层维护节拍: 正常报价态接近原 processAutoCancel 每拍节奏 (且做报价优化 STALE 检查);
    //    非报价态 (break/halt/closeout 早退) 节流到每 1s steady 一次轻量维护, tracker/router 内部各自超时退避。
    //    steady 时钟不受行情断供/replay 冻结影响, 长静默也持续推进。
    //    注: _last_cancel_maint_steady_ms 只记录非报价态维护时刻 (正常报价态不写/归零),
    //        使正常→非报价切换后的首轮非报价维护立即执行, 不被切换前正常拍的节拍时间戳推迟最多 1s。
    const uint64_t outer_interval_ms = (force_run || allow_stale) ? 0 : CANCEL_MAINT_NON_QUOTING_INTERVAL_MS;
    if (!force_run && outer_interval_ms > 0) {
        if (_last_cancel_maint_steady_ms != 0 && now_steady >= _last_cancel_maint_steady_ms &&
            now_steady - _last_cancel_maint_steady_ms < outer_interval_ms) {
            return;
        }
        _last_cancel_maint_steady_ms = now_steady;
    } else if (outer_interval_ms == 0) {
        _last_cancel_maint_steady_ms = 0;
    }

    _last_maint_canceled = false;
    const uint64_t biz_now = now_ms > 0 ? now_ms
                                       : (_last_tick_biz_ms > 0 ? _last_tick_biz_ms
                                                               : (_replay_clock_mode ? _last_exchange_time_ms
                                                                                    : futu::wallNowMs()));
    bool canceled_any = false;

    // 3) MM tracker: 超时撤单重发 + zombie 升级/存活集合刷新 (所有态必做);
    //    报价优化 STALE 只在正常路径对当前合约用其真实 mid 做 (非报价态绝不跨合约误用单一 mid 判 STALE)。
    if (_order_tracker) {
        const bool do_stale = allow_stale && !stale_code.empty() && stale_mid > 0.0 && stale_tick_size > 0.0;
        // 不做 STALE 时传含 '#' 的不可能合约码 (非空 → checkAutoCancel 只查 _active_by_code 该键且 miss = 0 次 STALE,
        // 而 _pending_cancel_slots 全量 MM 超时重试与 zombie 扫描与 code 参数无关, 照常执行!)。
        const std::string ac_code = do_stale ? stale_code : std::string("#__maint_no_stale__#");
        const double ac_mid = do_stale ? stale_mid : 0.0;
        const double ac_ts = do_stale ? stale_tick_size : 1.0;

        // 单次 checkAutoCancel 当场消费全部输出 —— _actions_buf/_zombie_codes_buf/_zombie_alive_buf
        // 均为单次调用复用缓冲, 绝不提前空跑一次再调一次才消费!
        const auto& actions_ref = _order_tracker->checkAutoCancel(ac_code, biz_now, ac_mid, ac_ts, false);
        std::vector<CancelAction> actions(actions_ref.begin(), actions_ref.end());
        const auto& zc_ref = _order_tracker->getZombieEscalations();
        std::vector<std::string> zcodes(zc_ref.begin(), zc_ref.end());
        const auto& alive_ref = _order_tracker->getAliveZombieContracts();
        std::vector<std::string> alive_zombies(alive_ref.begin(), alive_ref.end());

        // B+: zombie 升级处置 — 告警 + 该合约 halt 闩锁 + stra_cancel_all(下单原码) 兜底
        for (const auto& zcode : zcodes) {
            const std::string orig_code = resolveOrderCodeForCancelAll(zcode);
            WTSLogger::error("[RISK] {} ZOMBIE: cancel retries exhausted -> halt contract quoting + engine stra_cancel_all({})",
                             zcode, orig_code);
            // §20.8-B1: 新闩锁段判定在 setZombieHalt 之前取样 (同段续期保持单调原点)
            const bool was_halted = (_risk_monitor != nullptr && _risk_monitor->isZombieHalted(zcode));
            if (_risk_monitor)
                _risk_monitor->setZombieHalt(zcode);
            _zombie_latch_ms[zcode] = now_steady; // 最近重探时刻 (steady 域)
            if (!was_halted)
                _zombie_persist_alert_ms.erase(zcode); // 新闩锁段重置持续告警计时
            _zombie_latch_policy.arm(zcode, was_halted, now_steady);
            if (!orig_code.empty()) {
                orderApiCall([&] { return ctx->stra_cancel_all(orig_code.c_str()); });
                if (_risk_monitor)
                    _risk_monitor->recordCancelRequest();
            }
        }

        // B+ 修复(P2-3) + CORE-07: zombie 闩锁释放逻辑在维护函数中始终执行 (不因 break/halt/closeout 早退停摆)。
        if (_risk_monitor)
            _risk_monitor->retainZombieHalts(alive_zombies);

        // 闩锁持有期遥测 + 限时/温和重探 + 持续告警
        if (!_zombie_latch_ms.empty()) {
            for (auto it = _zombie_latch_ms.begin(); it != _zombie_latch_ms.end();) {
                const std::string& code = it->first;
                if (_risk_monitor == NULL || !_risk_monitor->isZombieHalted(code)) {
                    _zombie_latch_policy.lift(code);
                    _zombie_persist_alert_ms.erase(code);
                    it = _zombie_latch_ms.erase(it);
                    continue;
                }
                const uint64_t held_total = _zombie_latch_policy.heldMs(code, now_steady);
                const uint64_t held_reprobe = (now_steady > it->second) ? (now_steady - it->second) : 0;
                const bool still_alive_zombie =
                    (std::find(alive_zombies.begin(), alive_zombies.end(), code) != alive_zombies.end());

                const bool capped = (_cfg.modules.zombie_latch_max_hold_ms > 0 &&
                                     held_total >= (uint64_t)_cfg.modules.zombie_latch_max_hold_ms);
                if (capped) {
                    // CORE-07-6: 超过 maxHoldMs 不再永久停探 —— 保持每 30s 一次温和重探/核实,
                    // 首次进入持续态及之后每 60s 发 ZOMBIE_PERSISTENT 可见告警 (不再静默停几小时)。
                    if (_zombie_latch_policy.markCapped(code)) {
                        WTSLogger::error("[RISK] {} zombie latch EXCEEDED maxHold {}ms (held {}ms) -> "
                                         "gentle 30s reprobe + 60s ZOMBIE_PERSISTENT alert mode",
                                         code,
                                         _cfg.modules.zombie_latch_max_hold_ms,
                                         held_total);
                    }
                    if (still_alive_zombie && held_reprobe >= ZOMBIE_GENTLE_REPROBE_MS) {
                        const std::string orig_code = resolveOrderCodeForCancelAll(code);
                        if (!orig_code.empty()) {
                            WTSLogger::warn("[RISK] {} zombie latch PERSISTENT held={}ms -> gentle reprobe stra_cancel_all({})",
                                            code, held_total, orig_code);
                            orderApiCall([&] { return ctx->stra_cancel_all(orig_code.c_str()); });
                            if (_risk_monitor)
                                _risk_monitor->recordCancelRequest();
                        }
                        it->second = now_steady;
                    }
                    const auto ait = _zombie_persist_alert_ms.find(code);
                    if (ait == _zombie_persist_alert_ms.end() || now_steady < ait->second ||
                        now_steady - ait->second >= ZOMBIE_PERSISTENT_ALERT_INTERVAL_MS) {
                        std::string zorders;
                        const auto ids = _order_tracker->getZombieOrderIds(code);
                        for (size_t k = 0; k < ids.size(); ++k) {
                            zorders += (k ? "," : "");
                            zorders += ids[k];
                        }
                        std::string msg = std::string("contract=") + code +
                                          " held_sec=" + std::to_string(held_total / 1000ULL) +
                                          " held_ms=" + std::to_string(held_total) +
                                          " max_hold_ms=" + std::to_string(_cfg.modules.zombie_latch_max_hold_ms) +
                                          " pending_zombie_orders=[" + zorders + "]" +
                                          " gentle_reprobe_30s_active";
                        // 注: broadcastAlert 为 RM 私有, 公开入口 broadcastRiskAlert 同样走 emitAlertSink/Notifier 外送
                        if (_risk_monitor)
                            _risk_monitor->broadcastRiskAlert("ZOMBIE_PERSISTENT", msg);
                        _zombie_persist_alert_ms[code] = now_steady;
                    }
                } else if (_cfg.modules.zombie_latch_reprobe_ms > 0 &&
                           held_reprobe >= (uint64_t)_cfg.modules.zombie_latch_reprobe_ms) {
                    const std::string orig_code = resolveOrderCodeForCancelAll(code);
                    WTSLogger::warn("[RISK] {} zombie latch holding {}ms -> re-probe stra_cancel_all({})",
                                    code, held_total, orig_code);
                    if (!orig_code.empty()) {
                        orderApiCall([&] { return ctx->stra_cancel_all(orig_code.c_str()); });
                        if (_risk_monitor)
                            _risk_monitor->recordCancelRequest();
                    }
                    it->second = now_steady;
                }

                // §20.8-B3 一次性长闩锁诊断 (带挂起单号清单; 处置说明更新为后台持续重探与对账而非只能重启)
                if (held_total >= ZOMBIE_LATCH_ESCALATE_MS && _zombie_latch_policy.markEscalated(code)) {
                    std::string zorders;
                    const auto ids = _order_tracker->getZombieOrderIds(code);
                    for (size_t k = 0; k < ids.size(); ++k) {
                        zorders += (k ? "," : "");
                        zorders += ids[k];
                    }
                    WTSLogger::error("[RISK] {} zombie latch PERSISTENT for {}ms (>={}ms) — contract quoting "
                                     "still halted; 30s gentle reprobe ongoing, zombie orders: [{}]. "
                                     "处置: 核对这些单柜台状态, 清理后由 retainZombieHalts 自动释放闩锁",
                                     code, held_total, (uint64_t)ZOMBIE_LATCH_ESCALATE_MS, zorders);
                }
                ++it;
            }
            if (!_zombie_latch_ms.empty() &&
                (uint64_t)_cfg.modules.zombie_latch_telemetry_ms > 0 &&
                (_last_zombie_tele_ms == 0 || now_steady < _last_zombie_tele_ms ||
                 now_steady - _last_zombie_tele_ms >= (uint64_t)_cfg.modules.zombie_latch_telemetry_ms)) {
                uint64_t oldest = UINT64_MAX;
                for (const auto& kv : _zombie_latch_ms) {
                    oldest = std::min(oldest, _zombie_latch_policy.heldMs(kv.first, now_steady));
                }
                WTSLogger::warn("[RISK] zombie latch telemetry: {} contract(s) halted, oldest holding {}ms",
                                _zombie_latch_ms.size(), oldest == UINT64_MAX ? 0 : oldest);
                _last_zombie_tele_ms = now_steady;
            }
        }

        // 当场发送本拍 checkAutoCancel 产出的撤单动作 (TIMEOUT 重试; 正常态含 STALE)
        for (const auto& action : actions) {
            orderApiCall([&] { return ctx->stra_cancel(action.order_id); });
            if (_risk_monitor)
                _risk_monitor->recordCancelRequest(); // 请求尝试 (含同步 false) 均计入撤单请求窗口
        }
        if (!actions.empty() || !zcodes.empty())
            canceled_any = true;
    }

    // V10-R7e/P2-14 + CORE-07: Router 非 MM 单 (arb/hedge/closeout) 撤单超时升级/永不放弃托管 ——
    // O 已改 escalateStaleCancels 永不放弃, 内部 pending_cancel_ts / next_cancel_attempt_ts 退避防狂轰。
    if (_order_router) {
        const size_t resent = _order_router->escalateStaleCancels(ctx, biz_now);
        if (resent > 0)
            canceled_any = true;
    }

    _last_maint_canceled = canceled_any;
}

bool StrategyCoordinator::processAutoCancel(wtp::IUftStraCtx* ctx, const TickContext& tc)
{
    // 单一事实源 (CORE-07): 所有撤单确认/重试/zombie 维护只在 processCancelMaintenance 一处实现。
    // processTick 正常路径已在早退前调用过维护, 本公开入口保留供外部直接调用时委托同一实现 (不重复维护两遍)。
    const bool normal_q = !_section_break_active &&
                          (_trading_state && _trading_state->canQuote()) &&
                          !(_risk_monitor && _risk_monitor->isCloseoutActiveForMmPause());
    processCancelMaintenance(ctx, tc.timestamp, normal_q, tc.code, tc.mid,
                             tc.tick_size > 0 ? tc.tick_size : 1.0, true /*force_run*/);
    return _last_maint_canceled;
}

//==========================================================================
// Stage 4.5: v7.1 Taker 紧急减仓
//   合约 util ≥ taker_reduce_threshold (默认1.3) 时, FAK 对手价主动平掉
//   (|pos| - target×maxPos) 超出部分。应对"大量成交突然穿仓"场景:
//   被动减仓(skew穿越)回归太慢时主动吃单, 报价永不停(做市义务不受影响)。
//==========================================================================

//==========================================================================
// v7.1: 成交后立即重挂 (做市义务恢复)
//   单边成交把该侧挂单深度侵蚀到 min_valid_qty 以下 → 双边义务不满足 →
//   立即撤剩余单 + 按最近 tick 参数重新挂单, 不再等下一个 tick。
//   obligation 路径 (obligation level) 本身即"先撤残留再双边下单",
//   天然满足"撤剩余单重新挂单"语义。
//==========================================================================

//==========================================================================
// V10-R9: 补挂限频判定 (独立纯函数, 单测锁定语义)
//   单向窗口: now < last+interval → 拦截。等值时钟 (休市无 tick 的回调风暴)、
//   时钟回拨均拦截 (保守方向); 旧判定 `now_ms > last &&` 在等值时钟下恒假,
//   节流被静默绕过 —— 2026-09-01 10:15 风暴放大器根因之一。
//==========================================================================
bool StrategyCoordinator::requoteThrottleAllow(uint64_t& last, uint64_t now_ms, uint32_t interval_ms)
{
    if (interval_ms == 0)
        return true; // 0=禁用
    if (last > 0 && now_ms < last + interval_ms)
        return false;
    last = now_ms;
    return true;
}

bool StrategyCoordinator::requoteAfterFill(wtp::IUftStraCtx* ctx, const std::string& code, uint64_t now_ms, bool from_fill)
{
    if (!ctx || !_quoters)
        return false;
    if (_cfg.requote_after_fill_min_interval_ms == 0)
        return false;

    _last_uft_ctx = ctx; // 顺带刷新 handleCancelReject 可用的 ctx 缓存

    // CORE-01 入口硬门 1: 休市/节间 break —— 不仅看 _section_break_active 标志 (防首 tick 前/标志切换窗),
    // 还用与 processSectionBreak 同一 helper 按当前墙钟 (实盘) / tick 时间 (回测) 实时判 inSectionBreak。
    if (_section_break_active ||
        isInSectionBreakNow(ctx, code, _last_tick_actiontime)) {
        return false;
    }
    // P0 / 1A② / 1E①: 本合约 SpreadOptimizer 处于 pause_quoting 或有未清 zombie 闩锁时不做事件补挂
    if (_pause_quoting_codes.count(code) > 0 ||
        (_risk_monitor && _risk_monitor->isZombieHalted(code))) {
        return false;
    }

    // CORE-01 入口硬门 2: closeout 活跃平仓态 (isCloseoutActivelyFlattening) 或非 IDLE 的跨 section 暂停窗口
    // (isCloseoutActiveForMmPause 含 COMPLETED/FAILED — 白盘完成到 21:00 复位窗口内绝不补任何 MM 新单)。
    if (_risk_monitor && (_risk_monitor->isCloseoutActivelyFlattening() || _risk_monitor->isCloseoutActiveForMmPause())) {
        return false;
    }

    // §7.4 P-8 / §6.7-1: 节流只读预检前移 (在 isOrderSubmissionAllowed 的 localtime / checkRateLimits /
    // getValidQuoteSnapshot / _last_quote_lock 拷贝等重活之前直接短路; 只读查询绝不写 last)。
    // 时钟域与 commit 处完全一致: requoteWallNowMs() (默认本地墙钟 epoch ms, 与 _last_requote_ms 同域比较)。
    const uint32_t interval_ms = _cfg.requote_after_fill_min_interval_ms;
    const uint64_t peek_now_ms = requoteWallNowMs();
    {
        auto lit = _last_requote_ms.find(code);
        const uint64_t last_ms = (lit != _last_requote_ms.end()) ? lit->second : 0;
        if (interval_ms > 0 && last_ms > 0 && peek_now_ms < last_ms + interval_ms) {
            return false;
        }
    }

    // from_fill=false: B+ 撤单终态回报触发的事件驱动补挂 — 不是成交, 不发 FillReceived
    if (from_fill)
        _event_dispatcher.dispatch(CoordinatorEvent::FillReceived); // C10: fire at fill entry

    // 报价状态门 (按合约停报感知, 不被兄弟合约 MARKET/TOXICITY 镜像误伤) + 风控 HALT 显式拦截交 HaltGate 求值
    const bool legacy_blocked = !canQuoteForCode(code) ||
                                (_risk_monitor != nullptr && _risk_monitor->isTradingHalted());
    if (HaltGate::blocked(legacy_blocked, _haltBits()))
        return false;

    // V10-R8-b: 时段/竞价撮合分钟禁止补挂 —— 事件驱动补挂绕过 preCheck; 与时段门同源 (bStrict=true + 当前墙钟)。
    if (!isOrderSubmissionAllowed(ctx, code.c_str()))
        return false;

    // 提交入口频控熔断 (仅拦补挂发单, 不拦撤单维护 —— 撤单维护在 processTick/onCloseoutTimer 独立运行)
    if (_risk_monitor && !_risk_monitor->checkRateLimits())
        return false;

    auto it = _quoters->find(code);
    if (it == _quoters->end() || !it->second)
        return false;
    FutuQuoter* quoter = it->second.get();

    // 义务检查: 双边深度是否仍满足 min_valid_qty; 满足则无需动作
    ValidQuoteSnapshot snap = quoter->getValidQuoteSnapshot();
    if (snap.has_valid_bid && snap.has_valid_ask)
        return false;

    // v7.6: 锁内取快照, 释放锁后再 refreshQuotes (防与 quoter 锁嵌套)
    CachedQuote q;
    {
        RecursiveSpinGuard _g(_last_quote_lock);
        auto qit = _last_quote_params.find(code);
        if (qit == _last_quote_params.end() || !qit->second.valid)
            return false;
        q = qit->second;
    }

    // ===== [FIX] 成交后按最新价重算报价+数量, 并作用 retreat =====
    // 旧实现直接用缓存 q.l0_bid/q.l0_ask (上一 processQuoting tick、本次成交前的价格)
    // 重挂, 绕过 QuotePolicyChain/FillRetreatPolicy -> 旧价即挂即成交 -> 死循环
    // (11:01 ao2610 ~500手/90s)。改为: (1) 最新 mid 重算 l0_bid/l0_ask;
    // (2) 重跑 checkPreTradePosition 刷 util/hard_block/obligation(数量据此重算);
    // (3) getFillRetreat 与新算报价比较, 取更保守价(退价防立即再成交)。

    // (1) 最新 mid (行情可能已动, 不用缓存旧 mid); 按 mid 平移重算, 保留原 spread/skew 结构
    double latest_mid = q.mid;
    auto mid_it = _last_mid.find(code);
    if (mid_it != _last_mid.end() && mid_it->second) {
        double cached = mid_it->second->v.load(std::memory_order_relaxed);
        if (cached > 0)
            latest_mid = cached;
    }
    double mid_delta = latest_mid - q.mid;
    double new_l0_bid = q.l0_bid + mid_delta;
    double new_l0_ask = q.l0_ask + mid_delta;

    // (2) 重跑 pre-trade 风控: 成交后持仓已变, util/hard_block/obligation 必须刷新(数量据此重算)
    PreTradeDecision decision = q.decision;
    bool allow_bid = q.allow_bid;
    bool allow_ask = q.allow_ask;
    if (_risk_monitor && _portfolio && _order_tracker) {
        decision = _risk_monitor->checkPreTradePosition(code, _portfolio, _order_tracker, now_ms);
        // pending_drain 覆盖 allow (与 processQuoting 的 drain 逻辑一致)
        if (decision.risk.pending_drain_bid)
            allow_bid = false;
        if (decision.risk.pending_drain_ask)
            allow_ask = false;
    }

    // 风控: 同侧连续成交熔断暂停期不重挂（防止 fill→requote→fill 循环）。
    // 暂停期过后 verdict 自动失效, 报价随下一 tick / 后续成交恢复。
    if (decision.risk.halt_quoting) {
        return false;
    }
    if (decision.risk.side_pause_bid || decision.risk.side_pause_ask) {
        // 节流日志 (每 1s steady 至多一条), 防止暂停期高频成交/撤单事件在 _cb_mtx 内刷 WARN
        const uint64_t sw_now = maintSteadyNowMs();
        auto wit = _side_pause_warn_steady_ms.find(code);
        if (wit == _side_pause_warn_steady_ms.end() || sw_now < wit->second || sw_now - wit->second >= 1000) {
            _side_pause_warn_steady_ms[code] = sw_now;
            WTSLogger::warn("[RISK] {} requoteAfterFill skipped: side fill breaker pause active (bid={} ask={})",
                            code,
                            decision.risk.side_pause_bid,
                            decision.risk.side_pause_ask);
        }
        return false;
    }

    // (3) 作用 retreat: 与新算报价比较, 取更保守价
    //     买单成交 -> bid <= 成交价-retreat_ticks; 卖单成交 -> ask >= 成交价+retreat_ticks
    //     (getFillRetreat 返回价已 on-tick: 内部 retreat_ticks*tick_size)
    bool retreat_bid_active = false;
    bool retreat_ask_active = false;
    bool retreat_bid_applied = false;
    bool retreat_ask_applied = false;
    if (_self_trade_calibrator) {
        FillRetreat retreat = _self_trade_calibrator->getFillRetreat(code, now_ms);
        retreat_bid_active = retreat.bid_retreat_active;
        retreat_ask_active = retreat.ask_retreat_active;
        if (retreat.bid_retreat_active && new_l0_bid > retreat.bid_retreat_price) {
            new_l0_bid = retreat.bid_retreat_price;
            retreat_bid_applied = true;
        }
        if (retreat.ask_retreat_active && new_l0_ask < retreat.ask_retreat_price) {
            new_l0_ask = retreat.ask_retreat_price;
            retreat_ask_applied = true;
        }
    }

    // F-core P0-B(2026-09-18): 热路径日志闸门 (默认 1/10 采样; 原 ≈7.4k 行/日)
    if (futu::HotLogGate::hit()) {
        WTSLogger::debug("[REQUOTE] {} fill eroded obligation depth (bid_valid={} ask_valid={}), "
                     "re-quoting: fresh mid={:.2f} (cached={:.2f}) delta={:.2f} -> bid={:.2f} ask={:.2f}, "
                     "retreat bidActive={}/bidApplied={} askActive={}/askApplied={}, "
                     "util L={:.2f}/S={:.2f} hardB={}/hardA={}",
                     code,
                     snap.has_valid_bid,
                     snap.has_valid_ask,
                     latest_mid,
                     q.mid,
                     mid_delta,
                     new_l0_bid,
                     new_l0_ask,
                     retreat_bid_active,
                     retreat_bid_applied,
                     retreat_ask_active,
                     retreat_ask_applied,
                     decision.strategy.long_delta_util,
                     decision.strategy.short_delta_util,
                     decision.strategy.block_add_long,
                     decision.strategy.block_add_short);
    }

    // V8-R6/P2-6: best_bid/ask 用最新盘口刷新 (缓存值来自上一 quote tick, 成交后
    // 盘口已动 —— 对手价保护/价格保护基于陈旧 best 会错位)。upper/lower 保留缓存:
    // 期货涨跌停价盘内不变 (V8 复核裁定)。
    uint32_t q_u_hhmm = 0, q_sec_in_min = 0;
    currentSessionTime(ctx, _last_tick_actiontime, q_u_hhmm, q_sec_in_min);
    double fresh_best_bid = q.best_bid;
    double fresh_best_ask = q.best_ask;
    if (_portfolio) {
        ContractState cs_buf;
        if (_portfolio->getContractSnapshot(code, cs_buf)) {
            if (cs_buf.bid1 > 0)
                fresh_best_bid = cs_buf.bid1;
            if (cs_buf.ask1 > 0)
                fresh_best_ask = cs_buf.ask1;
        }
    }

    // V8-P0-2: requoteAfterFill 补挂单同样计入频控 (实盘跑 TdSpi 事件驱动,
    // 批量接口内部自旋锁保证多线程计数安全)
    {
        // V10-R7e/WS-F: 持锁时长埋点 (TdSpi 事件驱动补挂路径)
        // 12-06 U2-7: 非 invariant TSC 环境停用 rdtsc 埋点
        uint64_t _ql_t0 = futu::TscClock::calibrated() ? futu::TscClock::now() : 0;
        uint32_t orders_placed = quoter->refreshQuotes(ctx, FutuQuoter::QuoteRequest{
            latest_mid, new_l0_bid, new_l0_ask, q.spread_mult, allow_bid, allow_ask,
            // V10-P2-1: 用新鲜 replay 时钟 now_ms 作新单 place_time 基准 —— 原传
            // q.timestamp(CachedQuote 缓存的上一报价 tick 时刻), 安静盘口数分钟后
            // 触发的事件驱动补挂会把新单标成"数分钟前下单"→下一 tick 即判 STALE
            // 撤单→终态再触发补挂, 形成挂撤 churn 循环 (虚增撤单率+撞 CTP 流控)。
            now_ms, q.upper_limit, q.lower_limit, fresh_best_bid, fresh_best_ask,
            q_u_hhmm, q_sec_in_min,
            decision.risk, decision.strategy
        });
        if (_perf_monitor && _ql_t0 > 0)
            _perf_monitor->recordQuoteLockHold(futu::TscClock::toNs(futu::TscClock::now() - _ql_t0));
        if (orders_placed > 0 && _risk_monitor)
            _risk_monitor->recordOrders(orders_placed);
        // §6.7-1 peek + commit: 只有本轮实际挂出了有效新单 (orders_placed > 0) 才写 _last_requote_ms 消耗节流窗口;
        // B+ 槽位被 pending 占满 / 槽未释放挂不出新单时不烧额度, 槽位一空即可立即补挂, 不拉长缺腿窗口。
        if (orders_placed > 0) {
            _last_requote_ms[code] = requoteWallNowMs();
            return true;
        }
    }
    return false;
}

//==========================================================================
// Stage 7.5: Position Reduction — REMOVED
// Replaced by enhanced skew (clamp + inventory_skew_gain, delta 口径) which drives
// ask to mid for natural passive reduction, avoiding 3-tick cross-spread cost.
//==========================================================================

//==========================================================================
// Stage 8: Update Adaptive Parameters
//==========================================================================


//==========================================================================
// Reset
//==========================================================================

void StrategyCoordinator::resetSession()
{
    // P1-1: reset() replaces old resume() — resets to QUOTING+NORMAL
    if (_trading_state) {
        _trading_state->reset();
    }
    _tick_count = 0;
    _toxic_resume_time = 0;      // V10-R10: 毒性 resume-hold 跨会话复位
    _toxic_pause_active = false;
    // V10-R11: 会话切换时未闭合 episode 收尾 (session_reset 标记, 防日志悬空)
    if (_toxic_episode_open) {
        _toxic_episode_open = false;
        WTSLogger::warn("[TOXIC-EPISODE] exit session_reset peak={:.3f}", _toxic_episode_peak);
        _toxic_episode_peak = 0.0;
    }
    _pause_cancel_active = false; // V8-R6 收官: 边沿触发标志跨会话复位
    // CORE-01 / §6.4: session 切换复位休市状态与按合约停报集合/节流计时 (修 _section_break_active 跨 session 残留)
    _section_break_active = false;
    _last_break_cancel_steady_ms = 0;
    _toxic_pause_codes.clear();
    _market_pause_codes.clear();
    _pause_quoting_codes.clear();
    _side_pause_warn_steady_ms.clear();
    _pause_cancel_steady_ms.clear();
    _last_cancel_maint_steady_ms = 0;
    _last_slot_reconcile_steady_ms = 0;
    _last_requote_ms.clear();
    for (auto& [code, slot] : _last_mid) { if (slot) slot->v.store(0.0, std::memory_order_relaxed); }

    // V10-P2-4: 信号栈会话复位接线 —— 此前本函数运行期零调用方, aggregator/
    // market_data/toxicity 的 reset() 生产路径不可达, 差分类估计器跨 session
    // 残留 (配合各源 update 入口的跨间隙守卫构成两层防线)。
    if (_signal_aggregators) {
        for (auto& [code, agg] : *_signal_aggregators) {
            if (agg)
                agg->reset();
        }
    }
    if (_market_data) {
        for (auto& [code, md] : *_market_data) {
            if (md)
                md->reset();
        }
    }
    if (_toxicity)
        _toxicity->reset();
}

void StrategyCoordinator::resetDaily()
{
    resetSession();
    if (_risk_monitor) {
        _risk_monitor->resetDaily();
    }
}

uint32_t StrategyCoordinator::tradingDateOf(uint32_t wallDate, uint32_t hhmm)
{
    if (wallDate == 0)
        return 0;
    // 夜盘晚间(20:00 起, 使 20:40 启动 seed 与 21:00 后 flush 落在同一归属日, 消除 seed 读当日文件/flush 写次日文件断档)
    // 归次一交易日；00:00 后 wall 日期已天然等于交易日期；结果跳过周六/周日(周五夜盘落周一, 非法定节假日日历近似)。
    uint32_t d = (hhmm >= 2000) ? TimeUtils::getNextDate(wallDate) : wallDate;
    auto weekday_sun0 = [](uint32_t ymd) -> int {
        const int y = static_cast<int>(ymd / 10000u);
        const unsigned m = (ymd / 100u) % 100u;
        const unsigned dd = ymd % 100u;
        const int64_t days = futu::civilDaysFromYmd(y, m, dd); // 1970-01-01 为周四 (weekday=4)
        int w = static_cast<int>((days + 4) % 7);
        return w < 0 ? w + 7 : w; // 0=周日, 6=周六
    };
    for (int guard = 0; guard < 7; ++guard) {
        const int w = weekday_sun0(d);
        if (w != 0 && w != 6)
            break;
        d = TimeUtils::getNextDate(d);
    }
    return d;
}

void StrategyCoordinator::flushBilateralStats(wtp::IUftStraCtx* ctx, uint32_t hhmm, uint32_t secs)
{
    if (!ctx || !_quoters)
        return;

    // 白盘/夜盘统一 flush：夜盘 closeout(00:55) 与 section-break(00:59:50) 双行
    // 增量≈0 互为确认，无过滤需求
    uint32_t tdate = tradingDateOf(ctx->stra_get_date(), hhmm);
    if (tdate == 0)
        return;

    for (auto& [code, quoter] : *_quoters) {
        if (!quoter)
            continue;
        auto& stats = quoter->getBilateralStats();
        if (!stats.hasSessionInfo())
            continue;

        std::string line = stats.flushSection(hhmm, secs);
        if (!line.empty()) {
            WTSLogger::info("[BILATERAL_STATS] {}", line);
            appendBilateralLine(_cfg.bilateral_stats_log_dir, tdate, line);
        }
    }

    // V8-R6/R6-b: 定点(安静期)排空周期行积压 —— 移出 tick 热路径的补偿写入
    // F-core D2(2026-09-16): 统一走 flushBilateralIoBacklog(); 另有周期采点排空 (见下)
    if (!_bilateral_io_backlog.empty()) {
        size_t n = _bilateral_io_backlog.size();
        flushBilateralIoBacklog();
        WTSLogger::info("[BILATERAL_STATS] flushed {} periodic lines at section boundary", n);
    }
}

// F-core D2(2026-09-16): 段内周期行不落盘的原设计只在段末排空 —— 进程被杀即丢
//   整段证据 (2026-09-16 实测文件 10:10 -> 13:30 断档, 10:30-11:15 随死锁进程丢失)。
//   现改为周期采点 (每 bilateral_stats_log_interval_sec, 默认 5min) 也排空一次:
//   每 5min 至多 2 次 open+write+close (~几十 us), 相对该点已有的 WTSLogger::info
//   同量级, 不构成 tick 热路径负担; 换来的是一段完整可审计的覆盖率时间序列。
void StrategyCoordinator::flushBilateralIoBacklog()
{
    if (_bilateral_io_backlog.empty())
        return;

    for (const auto& [bdate, bline] : _bilateral_io_backlog)
        appendBilateralLine(_cfg.bilateral_stats_log_dir, bdate, bline);
    _bilateral_io_backlog.clear();
}

void StrategyCoordinator::logBilateralStatsPeriodic(wtp::IUftStraCtx* ctx, const TickContext& tc)
{
    if (!ctx || !_quoters || _cfg.bilateral_stats_log_interval_sec == 0)
        return;

    auto qit = _quoters->find(tc.code);
    if (qit == _quoters->end() || !qit->second)
        return;

    auto& stats = qit->second->getBilateralStats();
    if (!stats.hasSessionInfo())
        return;

    uint64_t now_ms = tc.timestamp > 0 ? tc.timestamp : TimeUtils::getLocalTimeNow();
    uint64_t& last = _last_bilateral_log_ms[tc.code];
    uint64_t interval_ms = static_cast<uint64_t>(_cfg.bilateral_stats_log_interval_sec) * 1000;

    // 19.26 F3②: 统计沉默 watchdog —— 同一交易节内超过 3 个周期未刷新即告警。
    // 覆盖"tick 在跑但统计路径卡死"的盲区(13:30 统计沉默曾掩盖停摆); 管道整体停摆
    // (无 tick)由外部 channel_watchdog 覆盖。必须同节判定: 跨节(午休/隔夜/回测跳段)
    // 的 gap 是正常断档, 非卡死; 否则每次小节恢复首 tick 误报。
    int sec_idx = _phase_mgr.sectionIndex(tc.code, tc.time_hms);
    if (last > 0 && now_ms > last && now_ms - last > interval_ms * 3 &&
        sec_idx >= 0 && sec_idx == _last_bilateral_section[tc.code]) {
        uint64_t wall = TimeUtils::getLocalTimeNow();
        if (wall - _last_bilateral_silence_warn_ms > 600000) {
            _last_bilateral_silence_warn_ms = wall;
            WTSLogger::warn("[BILATERAL_STATS] {} silent for {}s in section {} (interval={}s) — stats path may be stuck",
                            tc.code,
                            (now_ms - last) / 1000,
                            sec_idx,
                            _cfg.bilateral_stats_log_interval_sec);
        }
    }
    if (sec_idx >= 0)
        _last_bilateral_section[tc.code] = sec_idx;

    if (last > 0 && now_ms > last && now_ms - last < interval_ms)
        return;

    uint32_t cur_hhmm = (tc.time_hms >= 10000) ? tc.time_hms / 100 : tc.time_hms;
    uint32_t secs_in_min = tc.secs_in_min; // §20.7-S3: 复用入口缓存
    std::string line = stats.formatLiveString(cur_hhmm, secs_in_min);
    if (line.empty())
        return;

    last = now_ms;
    WTSLogger::info("[BILATERAL_STATS] {}", line);
    // V8-R6/R6-b: 文件写入改内存积压 (定点排空), 控制台日志保持周期实时
    _bilateral_io_backlog.emplace_back(tradingDateOf(tc.date, cur_hhmm), line);
    // F-core D2(2026-09-16): 周期采点即排空 (本函数已被 5min 节流, 此行每 5min 至多一次)
    flushBilateralIoBacklog();
}

void StrategyCoordinator::seedBilateralStatsFromFile(uint32_t tdate)
{
    if (!_quoters || tdate == 0)
        return;

    auto last_lines = loadLastBilateralLines(_cfg.bilateral_stats_log_dir, tdate);
    // M1 修复(2026-12-07): 三种分支显式日志 —— 原全静默, "续算 vs 从零累计"两种统计基线
    // 切换不可观测(读数与历史可比性随重启状态变化而无从追溯)。
    if (last_lines.empty())
    {
        WTSLogger::info("[BILATERAL] seed file not found for tdate={}, bilateral stats start fresh (no restart resume)",
                        tdate);
        return;
    }

    uint32_t seeded = 0, parse_failed = 0, missing = 0;
    for (auto& [code, quoter] : *_quoters) {
        if (!quoter)
            continue;
        auto it = last_lines.find(code);
        if (it == last_lines.end())
        {
            missing++;
            continue;
        }

        BilateralSeed seed = parseBilateralLine(it->second);
        if (!seed.valid)
        {
            parse_failed++;
            WTSLogger::warn("[BILATERAL] seed line parse failed for {}, skipped (fresh accumulate)", code);
            continue;
        }
        quoter->getBilateralStats().seedFrom(seed.bil, seed.ses, seed.avg, seed.smp, seed.sw, seed.inv);
        seeded++;
    }
    WTSLogger::info("[BILATERAL] seed resumed: {}/{} contracts seeded (missing={}, parse_failed={})",
                    seeded, _quoters->size(), missing, parse_failed);
}

void StrategyCoordinator::handleCancelReject(uint32_t localid, WTSCancelRejectType type)
{
    // 调用方约定 (S 的 on_cancel_reject) 已在策略 _cb_mtx 内: 本函数不再重复锁 _cb_mtx;
    // 操作的 tracker / router / RM 内部各有自旋锁保护。严格保持两参签名不变 (mangled name 供 S 两参调用链接)。
    // 全程只按框架枚举 WTSCancelRejectType 分发, 绝不解析柜台错误码或错误文本。
    const uint64_t now_steady = maintSteadyNowMs();
    const bool valid_id = (localid != 0 && localid != UINT32_MAX);

    switch (type) {
    case WCRT_REJECTED_LIVE:
        // 撤被拒但单可能仍在场: 释放 tracker pending 闩锁 + 复位 router pending/重试计数, 并立即安全重撤一次。
        if (valid_id) {
            if (_order_tracker)
                _order_tracker->clearPendingCancel(localid);
            if (_order_router)
                _order_router->resetPendingCancelForRetry(localid);

            // 用 processTick/onCloseoutTimer/requoteAfterFill 缓存的非拥有 ctx 即时重撤一单;
            // 同一 localid 200ms 节流保护防止「重撤→再拒→立刻再重撤」零间隔自激风暴 (不同 localid 互不阻断)。
            wtp::IUftStraCtx* rctx = _last_uft_ctx;
            if (rctx) {
                if (_reject_retry_steady_ms.size() > 8192)
                    _reject_retry_steady_ms.clear();
                uint64_t& last_retry_ms = _reject_retry_steady_ms[localid];
                const bool throttled = (last_retry_ms != 0 && now_steady >= last_retry_ms &&
                                        now_steady - last_retry_ms < CANCEL_REJECT_RETRY_MIN_INTERVAL_MS);
                if (!throttled) {
                    last_retry_ms = now_steady;
                    const bool ok = orderApiCall([&] { return rctx->stra_cancel(localid); });
                    if (_risk_monitor)
                        _risk_monitor->recordCancelRequest();
                    WTSLogger::info("[CANCEL-REJECT] REJECTED_LIVE localid={} -> cleared pending latch, immediate re-cancel "
                                    "sent (ok={})", localid, ok);
                }
            } else {
                WTSLogger::warn("[CANCEL-REJECT] REJECTED_LIVE localid={} -> cleared pending latch (no ctx cached yet, "
                                "next maintenance/quoter pass will retry)", localid);
            }
        }
        break;

    case WCRT_ALREADY_TERMINAL:
        // 柜台明确该单已终态/不存在: 绝不盲目重撤。
        // 清 tracker pending 标志使其退出 _pending_cancel_slots 超时重试循环, 但不 untrack (保留订单记录供
        // 随后到达的 on_order 终态回调正常收尾/清理 quoter 槽位; 非 miss 故 reconcileSlotsWithTracker 也不会防御补撤)。
        // router 侧清 pending_cancel 与退避时间戳 (resetPendingCancelForRetry) 使 escalateStaleCancels 不再重撤此 id。
        if (valid_id) {
            if (_order_tracker)
                _order_tracker->clearPendingCancel(localid);
            if (_order_router)
                _order_router->resetPendingCancelForRetry(localid);
        }
        WTSLogger::info("[CANCEL-REJECT] ALREADY_TERMINAL localid={} -> stop local cancel retries, await on_order "
                        "reconciliation (no stra_cancel sent)", localid);
        break;

    case WCRT_UNKNOWN:
    default:
        // 无法判定: 不改任何 pending 状态, 不打断现有退避重试, 只打限频 WARN (10s 一次)
        if (_last_unknown_rej_log_steady_ms == 0 || now_steady < _last_unknown_rej_log_steady_ms ||
            now_steady - _last_unknown_rej_log_steady_ms >= 10000ULL) {
            _last_unknown_rej_log_steady_ms = now_steady;
            WTSLogger::warn("[CANCEL-REJECT] UNKNOWN localid={} type={} -> keep pending/backoff unchanged",
                            localid, static_cast<int>(type));
        }
        break;
    }
}

} // namespace futu
