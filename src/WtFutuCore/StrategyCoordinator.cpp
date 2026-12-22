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
/// stdCode ("SHFE.ao.ao2609" 三段式) -> fullCode ("SHFE.ao2609" 两段式).
/// live TraderAdapter::cancelAll 用 getFullCode() 匹配入参 (框架坑, 见 AGENTS.md
/// 已知外部限制); 已是两段式或无点的输入原样返回。
std::string stdCodeToFullCode(const std::string& stdCode)
{
    auto p1 = stdCode.find('.');
    auto p2 = stdCode.rfind('.');
    if (p1 == std::string::npos || p2 == p1)
        return stdCode;
    return stdCode.substr(0, p1 + 1) + stdCode.substr(p2 + 1);
}

/// §20.8-B1: 闩锁计时用 steady_clock —— 开盘洪峰 MdSpi 积压时 tc.timestamp
/// (exchange 时间) 滞后墙钟可达分钟级, 以其计量 held 会灌水失真 (10-22 09:02
/// 实证: 置位 3 秒后 EXCEEDED 报 held=136s)。
uint64_t latchSteadyNowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

/// §20.8-B3: 闩锁持续超此值未解除 → 一次性 ERROR 升级 + 可操作诊断 (挂起单号)。
constexpr uint64_t ZOMBIE_LATCH_ESCALATE_MS = 300000;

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

    // Helper functions
    auto readBool = [](wtp::WTSVariant* v, const char* key, bool defVal) -> bool {
        if (!v)
            return defVal;
        ConfigAudit::instance().noteRead(v, key); // F-core P1-4: 审计
        wtp::WTSVariant* node = v->get(key);
        return node ? node->asBoolean() : defVal;
    };
    auto readUInt32 = [](wtp::WTSVariant* v, const char* key, uint32_t defVal) -> uint32_t {
        if (!v)
            return defVal;
        ConfigAudit::instance().noteRead(v, key); // F-core P1-4: 审计
        wtp::WTSVariant* node = v->get(key);
        return node ? (uint32_t)node->asInt64() : defVal;
    };
    auto readDouble = [](wtp::WTSVariant* v, const char* key, double defVal) -> double {
        if (!v)
            return defVal;
        ConfigAudit::instance().noteRead(v, key); // F-core P1-4: 审计
        wtp::WTSVariant* node = v->get(key);
        // V10-P2-18: 字符串标量全串 strtod + finite 守卫 (".nan"→atof→0.0 静默穿透);
        // 数值标量 finite 守卫 (NaN 穿透旧双向范围比较)
        if (!node)
            return defVal;
        if (node->type() == wtp::WTSVariant::VT_String)
        {
            const char* s = node->asCString();
            char* end = nullptr;
            double sv = std::strtod(s, &end);
            return (end != s && *end == '\0' && std::isfinite(sv)) ? sv : defVal;
        }
        double val = node->asDouble();
        return std::isfinite(val) ? val : defVal;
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
    _cfg.use_market_making = readBool(cfg, "useMarketMaking", _cfg.use_market_making);
    _cfg.use_spread_arbitrage = readBool(cfg, "useSpreadArbitrage", _cfg.use_spread_arbitrage);
    _cfg.use_signal_aggregator = readBool(cfg, "use_signal_aggregator", _cfg.use_signal_aggregator);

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
        _cfg.router_arb_rate_per_sec = readUInt32(or_node, "arbRatePerSec", _cfg.router_arb_rate_per_sec);
        _cfg.router_hedge_rate_per_sec = readUInt32(or_node, "hedgeRatePerSec", _cfg.router_hedge_rate_per_sec);
        _cfg.router_closeout_rate_per_sec = readUInt32(or_node, "closeoutRatePerSec", _cfg.router_closeout_rate_per_sec);
        _cfg.router_rate_window_ms = readUInt32(or_node, "windowMs", _cfg.router_rate_window_ms);
    }

    // Read modules section (modules.<name>.enabled 是模块级开关的唯一权威位置)
    wtp::WTSVariant* modules = cfg->get("modules");
    if (modules) {
        // 模块级开关: 只读 modules.<name>.enabled, 不再 fallback 到 use_xxx 扁平键
        auto readModuleEnabled = [&](const char* name, bool defVal) -> bool {
            wtp::WTSVariant* mod = modules->get(name);
            if (mod) {
                return readBool(mod, "enabled", defVal);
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
        _cfg.param_update_interval = readUInt32(pipeline, "paramUpdateInterval", _cfg.param_update_interval);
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
            _cfg.modules.toxicity_cooloff_ms = readUInt32(toxicity, "cooloffMs", _cfg.modules.toxicity_cooloff_ms);
        }

        // SpreadOptimizer 参数: 已迁移到 GLFTParams::fromVariant (V8-R6/P3 清理空壳 if 块)
        // alphaSensitivity 仍需保留在 ModuleParams 中
        // MarketState: 无消费者，已删除

        // AutoCancel parameters
        wtp::WTSVariant* autoCancel = modules->get("autoCancel");
        if (autoCancel) {
            _cfg.modules.auto_cancel_max_age_ms =
                readUInt32(autoCancel, "maxAgeMs", _cfg.modules.auto_cancel_max_age_ms);
            // B1: 新键 staleExtensionTicks (原 priceDeviation 键删除——其消费者为死接口)
            _cfg.modules.stale_extension_ticks =
                readDouble(autoCancel, "staleExtensionTicks", _cfg.modules.stale_extension_ticks);
            _cfg.modules.cancel_retry_interval_ms =
                readUInt32(autoCancel, "cancelRetryIntervalMs", _cfg.modules.cancel_retry_interval_ms);
            _cfg.modules.cancel_max_retries =
                readUInt32(autoCancel, "cancelMaxRetries", _cfg.modules.cancel_max_retries);
        }

        // F-core Z3/S1(2026-09-15): zombie 闩锁生命周期 + hr 慢化窗口
        if (wtp::WTSVariant* zl = modules->get("zombieLatch"))
        {
            _cfg.modules.zombie_latch_reprobe_ms =
                readUInt32(zl, "reprobeMs", _cfg.modules.zombie_latch_reprobe_ms);
            _cfg.modules.zombie_latch_telemetry_ms =
                readUInt32(zl, "telemetryMs", _cfg.modules.zombie_latch_telemetry_ms);
            // F-core B2(2026-09-16): 闩锁续期封顶 (0 = 不封顶, 保持旧行为)
            _cfg.modules.zombie_latch_max_hold_ms =
                readUInt32(zl, "maxHoldMs", _cfg.modules.zombie_latch_max_hold_ms);
        }
        if (wtp::WTSVariant* sd = modules->get("skewDriver"))
        {
            _cfg.modules.hr_slow_window_ms =
                readUInt32(sd, "hrSlowWindowMs", _cfg.modules.hr_slow_window_ms);
        }

        // SelfTradePrevention: 已迁移到 StpConfig::fromVariant


        // CorrelationManager: 已迁移到 CorrelationConfig::fromVariant

        // SignalAggregator: 已迁移到 SignalAggregatorConfig::fromVariant
    }

    // v7.1 taker 紧急减仓参数
    _cfg.taker_reduce_threshold = readDouble(cfg, "takerReduceThreshold", _cfg.taker_reduce_threshold);
    _cfg.taker_reduce_target_util = readDouble(cfg, "takerReduceTargetUtil", _cfg.taker_reduce_target_util);
    _cfg.taker_reduce_cooldown_ms = readUInt32(cfg, "takerReduceCooldownMs", _cfg.taker_reduce_cooldown_ms);

    // 12-06 U5-B3: PerformanceAnalyzer 强信号阈值 (工厂经 CoordinatorConfig 消费)
    _cfg.analyzer_strong_alpha_threshold =
        readDouble(cfg, "analyzerStrongAlphaThreshold", _cfg.analyzer_strong_alpha_threshold);

    // v7.1 成交后立即重挂参数
    _cfg.requote_after_fill_min_interval_ms =
        readUInt32(cfg, "requoteAfterFillMinIntervalMs", _cfg.requote_after_fill_min_interval_ms);

    // v7.9 session 休息段参数 (秒级; 新键 sectionBreakSecondsBefore 优先,
    // 旧键 sectionBreakMinutesBefore 按 min*60 兼容转换)
    if (cfg->has("sectionBreakSecondsBefore")) {
        _cfg.section_break_seconds_before = readUInt32(cfg, "sectionBreakSecondsBefore", _cfg.section_break_seconds_before);
    } else if (cfg->has("sectionBreakMinutesBefore")) {
        _cfg.section_break_seconds_before = readUInt32(cfg, "sectionBreakMinutesBefore", 0) * 60;
    }

    // 双边统计输出链路
    _cfg.bilateral_stats_log_interval_sec =
        readUInt32(cfg, "bilateralStatsLogIntervalSec", _cfg.bilateral_stats_log_interval_sec);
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
// Main Entry Point
//==========================================================================

ProcessingResult StrategyCoordinator::processTick(
    wtp::IUftStraCtx* ctx, const char* stdCode, wtp::WTSTickData* tick, uint64_t now_ms, uint64_t tsc_tick0)
{
    ProcessingResult result;

    // F5: 计时门控 — perf 关闭时零 chrono 开销 (vDSO ~20-25ns/次 ×2)
    const bool perf_on = (_perf_monitor && _cfg.perf_enabled);
    std::chrono::high_resolution_clock::time_point start_time;
    if (perf_on)
        start_time = std::chrono::high_resolution_clock::now();

    // Build tick context
    TickContext tc;
    tc.code = stdCode;
    tc.time_hms = ctx->stra_get_time();
    tc.date = ctx->stra_get_date();
    tc.secs_in_min = ctx->stra_get_secs() / 1000; // §20.7-S3: 每 tick 一次, 全链复用
    // 毫秒时间戳(epoch), 用于冷却期/closeout 等计算.
    // now_ms 由调用方(on_tick)注入时复用, 避免每 tick 重复读墙钟.
    tc.timestamp = (now_ms > 0) ? now_ms : TimeUtils::getLocalTimeNow();

    // V10-R8-c(1): 挂单面时段语义须在 Stage 0 (closeout) 即可用 —— tc 为每 tick
    // 栈上新建, is_trading_session 此前仅由报价阶段 preCheck 赋值 (默认 false),
    // 而 closeout 活跃期 Stage 0 提前 return 使 preCheck 永不执行, CloseoutTrigger
    // 的 FAILED 重试门恒假 -> FAILED 永不重试 (2026-08-31 实证: CLOSEOUT_RETRYING
    // 历史全零, 收盘平仓首笔零成交即死锁, 仓位过夜)。语义与 preCheck/isOrderSubmissionAllowed
    // 同源: 交易时段内 且 非集合竞价撮合分钟; 无 session 信息时 true (兼容口径)。
    tc.is_trading_session = isOrderSubmissionAllowed(ctx, stdCode);

    // v7.7 性能#1: 本 tick 唯一一次合约快照, 后续 Stage (preCheck/quoting) 复用
    if (_portfolio)
        tc.cs_valid = _portfolio->getContractSnapshot(tc.code, tc.cs);

    // Stage 0: Closeout 触发决策 (19.34: Trigger 并入 Orchestrator, 经注入指针调用)
    if (_closeout_orch && _closeout_orch->processTrigger(ctx, tc)) {
        result.closeout_executed = true;
        result.processed = true;
        // T2: closeout 窗口不再是风控盲区 — 活跃平仓态下仍跑硬风控 (仅跳报价):
        //   强平过程中若日亏击穿/CRITICAL, HALT_TRADING 立即介入
        //   (FORCE FLAT 与 closeout 目标一致); executor 侧由 isTradingHalted 门收尾。
        if (_cfg.use_market_making && _risk_monitor && _portfolio) {
            CloseoutSub cs = _risk_monitor->getCloseoutSub();
            if (cs == CloseoutSub::DRAINING || cs == CloseoutSub::ASSESSING || cs == CloseoutSub::EXECUTING ||
                cs == CloseoutSub::RETRYING) {
                tc.total_delta = _portfolio->getTotalDelta(); // FORCE FLAT qty 需要
                _risk_coord.checkRisk(ctx, tc, _toxic_pause_active);
            }
        }
        return result;
    }

    // 双边统计输出链路
    if (_cfg.use_market_making && _cfg.bilateral_stats_log_interval_sec > 0 && _backlog_ladder.level == 0)
        logBilateralStatsPeriodic(ctx, tc);

    // Stage 0.5: v7.1 session 休息段 (每节收盘前 N 分钟暂停; 最后一节归 closeout)
    if (processSectionBreak(ctx, tc)) {
        result.processed = true;
        return result;
    }

    // Stage 1: Pre-check (always needed)
    if (!preCheck(ctx, tc, tick)) {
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

    // Bug C: 夜盘 closeout 完成后, 报价暂停到夜盘收盘(每日开盘前)才恢复.
    // closeout 在 nightMinutesBefore 前完成, 此刻夜盘未收; on_session_begin 不在日盘
    // 开盘触发(仅进程启动), 故恢复点放此. 首个 >= night_close_time 的 tick 恢复报价.
    // V8-R6/P2-1: 补 _risk_monitor 空指针守卫 (与同函数其他分支防御风格一致)
    if (_cfg.night_close_time > 0 && _trading_state && _trading_state->isCloseoutActive() && _risk_monitor &&
        _risk_monitor->getCloseoutSubInfo().night_closeout_done &&
        ((tc.time_hms >= 10000) ? (tc.time_hms / 100) : tc.time_hms) >= _cfg.night_close_time) {
        _trading_state->exitToQuoting();
        WTSLogger::info("[CLOSEOUT] Night session ended (now >= {}), resuming quoting for day session",
                        _cfg.night_close_time);
    }

    _event_dispatcher.dispatch(CoordinatorEvent::TickReceived);  // C10: fire at processTick entry

    // ===== Market Making Pipeline =====
    if (_cfg.use_market_making) {
        // Stage 3: Update signals (MM only)
        updateSignals(ctx, tc, tick);

        // Stage 4: Check risk
        if (!_risk_coord.checkRisk(ctx, tc, _toxic_pause_active)) {
            // BLOCK_SIDE / HALT 时仍执行 taker 减仓 - 减仓是恢复正常的关键手段.
            // 旧逻辑 HALT 时跳过 checkTakerReduce 是反的: 恰恰 HALT 时最需要强平减仓
            // (13:50 HALT 后 TAKER_REDUCE 不复燃, 持仓任由 requote 放大). requote 路径
            // 已独立拦截 HALT(见 requoteAfterFill), 此处只管主动减仓.
            _risk_coord.checkTakerReduce(ctx, _last_exchange_time_ms);
            result.processed = true;
            return result;
        }

        // Stage 5: Process auto-cancel (先撤旧单,再报新单)
        result.order_canceled = processAutoCancel(ctx, tc);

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

    // Record to performance monitor (F5: 门控, 含 chrono 计时本身)
    if (perf_on) {
        auto end_time = std::chrono::high_resolution_clock::now();
        result.processing_time_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(end_time - start_time).count();
        _perf_monitor->recordTickToQuote(result.processing_time_ns);
        _perf_monitor->recordTickProcessed();

        // P0: on_tick 入口 → 主流水线结束 全链路延迟 (rdtsc, 含策略层 preamble
        //   markToMarket/correlation; 语义存 SIGNAL_TO_ORDER 通道)
        if (tsc_tick0 > 0) {
            _perf_monitor->recordSignalToOrder(TscClock::toNs(TscClock::now() - tsc_tick0));
        }

        // P0-4: 每秒更新一次性能统计 + 阈值告警 (V8-R3: warn/critical 接线)
        if (tc.timestamp - _last_perf_ms >= 1000) {
            _perf_monitor->updatePerSecondCounters();
            _perf_monitor->checkThresholds(tc.timestamp);
            _last_perf_ms = tc.timestamp;
        }

        // P0: 每 60s 输出延迟摘要 (p50/p90/p99; getLatencyStats 排序 16K 元素,
        //   低频调用可接受)
        if (tc.timestamp - _last_summary_ms >= 60000) {
            WTSLogger::info("[PERF] {}", _perf_monitor->getSummary());
            _last_summary_ms = tc.timestamp;
            // F-core P2(2026-09-17): 汇总即结窗 —— 告警判定样本改为"最近一个汇总周期"
            //   (原按 16384 样本累计环判定, 越线后每秒重复打印且午休不衰减, 09-17 达 15448 行/日)
            _perf_monitor->evaluateAndResetWindow();
        }

        // F-core P2(2026-09-17): 5min 健康巡检行 —— 窗口 p99 + 超限 EPISODE 计数 + 影子簿 realized 滞后计数
        // §20.9 批 4: 追加 shadowstale= (净仓漂移 divergence 计数 —— 观测"有检测无动作"的半面)
        if (tc.timestamp - _last_kpi_ms >= 300000) {
            uint64_t reallag = _portfolio ? _portfolio->getRealizedLagEvents() : 0;
            uint64_t shadowstale = _portfolio ? _portfolio->getShadowStaleEvents() : 0;
            WTSLogger::info("[PERF] kpi {} reallag={} shadowstale={} hotlog={}/{} halt_shadow={}",
                            _perf_monitor->formatKpi(),
                            reallag >= _last_reallag ? (reallag - _last_reallag) : reallag,
                            shadowstale >= _last_shadowstale ? (shadowstale - _last_shadowstale) : shadowstale,
                            HotLogGate::emitted(),
                            HotLogGate::skipped(),
                            _halt_shadow_mismatch);
            WTSLogger::info("[PERF] halt-gate {}", HaltGate::statusLine(_haltBits())); // §20.9 批 1: 实例位图
            // 19.26 F3③: 恢复闸拒绝观测入 KPI (2026-09-24 停摆实证: 恢复被拒完全黑盒)
            if (_risk_monitor) {
                WTSLogger::info("[PERF] recovery-gate rejects={} last=[{}]",
                                _risk_monitor->getRecoveryRejectCount(),
                                _risk_monitor->getLastRecoveryRejectReason());
            }
            _last_reallag = reallag;
            _last_shadowstale = shadowstale;
            _last_kpi_ms = tc.timestamp;
        }

        //==========================================================================
        // F-core P1-6 阶段 1(2026-09-19): halt 原因位图**影子对比** (行为零变更)
        //   既有标志仍是唯一门禁来源; 此处按 1min 节拍比较"legacy 标志集合"与
        //   "原因位图", 任何不一致计入 _halt_shadow_mismatch(入 KPI) 并 WARN 一次(状态变化时)。
        //   影子期 ≥3 交易日零不一致 → 才进入阶段 2(把门禁读点切到位图)。
        //==========================================================================
        if (tc.timestamp - _last_halt_shadow_ms >= 60000) {
            _last_halt_shadow_ms = tc.timestamp;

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
            if (!_order_tracker->getAliveZombieContracts().empty())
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

            const uint64_t bits = _haltBits(); // §20.9 批 1: 本策略实例位图 (原进程级 static raw())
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
    }

    return result;
}

//==========================================================================
// Stage 0.5: Session Section Break (v7.1)
//   每节收盘前 N 分钟: 撤全部报价 + arb 在途单, 暂停报价/套利;
//   下一节首 tick 自动恢复。每日最后一节跳过 (closeout 状态机处理)。
//   例 EC(FD0900): 10:15/11:30 休息段, 15:00 归 closeout。
//==========================================================================

void StrategyCoordinator::onCloseoutTimer(wtp::IUftStraCtx* ctx, uint64_t now_ms)
{
    // 2026-12-22: 定时器兜底 —— 无 tick 时推进 closeout 状态机/追价 (内部 IDLE/COMPLETED 早退)。
    // is_trading_session 与 tick 路径同源(isOrderSubmissionAllowed, 内部已用 _wallclock_hhmm
    // 墙钟解决休市时钟冻结问题), 杜绝收盘/休市期间空耗重试配额。
    bool sess_ok = true;
    if (_quoters && !_quoters->empty())
        sess_ok = isOrderSubmissionAllowed(ctx, _quoters->begin()->first.c_str());
    if (_closeout_orch)
        _closeout_orch->onTimer(ctx, now_ms, sess_ok);
}

bool StrategyCoordinator::processSectionBreak(wtp::IUftStraCtx* ctx, TickContext& tc)
{
    if (_cfg.section_break_seconds_before == 0)
        return false;

    // 5A-1: 窗口判定统一走 SessionPhaseManager; sess 指针取回缓存进 TickContext
    //   (F7: preCheck 复用; v7.7 A4: tc 改非 const 引用, 消除 const_cast)
    wtp::WTSSessionInfo* sess = _phase_mgr.getSession(tc.code);
    tc.session = sess;
    if (!sess)
        return false;

    // 当前分钟 (stra_get_time 返回 HHMM(4位), 兼容 HHMMSS)
    uint32_t cur_hhmm = (tc.time_hms >= 10000) ? tc.time_hms / 100 : tc.time_hms;

    // v7.9: 秒级窗口 — 当前秒内毫秒 (secs_in_min = 入口缓存的分钟内秒, §20.7-S3)
    uint32_t secs_in_min = tc.secs_in_min;
    bool in_break = _phase_mgr.inSectionBreak(tc.code, tc.time_hms, secs_in_min);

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
        }
        return true; // 休息段内: 跳过 MM pipeline (报价/对冲/taker)
    }

    // 休息段结束 → 恢复
    if (_section_break_active) {
        _section_break_active = false;
        bool arb_resumed = false;
        if (_arb_executor) {
            // B2 fix: RISK_HALTED 时不复活 arb - 由 checkRisk 恢复路径
            // (resumeFromRisk + enabled=true) 在风险正常化后统一复活,
            // 避免 break 期间触发的风控 halt 被此处绕过
            if (!HaltGate::blocked(isTradingHalted(), _haltBits())) { // §20.9 批 1: 实例位图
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
    // V10-R8-b: 挂单面时段语义单一出口 = 交易时段内 且 非集合竞价撮合分钟。
    // 无 session 信息时保持旧行为 true (与 preCheck 兼容口径一致)。
    wtp::WTSSessionInfo* sessInfo = _phase_mgr.getSession(code);
    if (!sessInfo)
        return true;
    // V10-R9: 实盘必须用本地墙钟 —— ctx->stra_get_time() 取自最后 tick, 休市
    // (小节休市/收盘后) 无 tick 时冻结在最后一分钟, 会把整个休市窗口判为可交易
    // (2026-09-01 10:15-10:30 回调风暴根因之一: 冻结在 1015 → 休市全程判可交易)。
    // 回测不注入 _wallclock_hhmm → 保持 tick 钟以保复现性 (FutuModuleAssembler
    // 仅在 !_is_backtest 时注入)。
    uint32_t cur_hm = _wallclock_hhmm ? _wallclock_hhmm() : ctx->stra_get_time();
    // V10-R9: bStrict —— 每节最后一分钟 (如 1015) 整分钟不属于交易时间: 分钟级
    // HHMM 判定下 10:15:00-59 全部命中 1015 误判为交易中; 该分钟实际已收盘,
    // 排除它损失零交易时间 (白盘末分钟 1014/1129/1459 不受影响)。
    return sessInfo->isInTradingTime(cur_hm, true) && !sessInfo->isInAuctionTime(cur_hm);
}

bool StrategyCoordinator::preCheck(wtp::IUftStraCtx* ctx, TickContext& tc, wtp::WTSTickData* tick)
{
    if (!tick) {
        return false;
    }

    if (_risk_monitor && _risk_monitor->isCloseoutTriggered()) {
        return false;
    }

    // V10-R9: 逐 tick 频控熔断 —— checkRateLimits 此前零调用者 (死代码, 风暴中
    // ORDER_RATE 永不触发)。超限暂停本轮报价处理, 复牌/窗口修剪后自动恢复。
    if (_risk_monitor && !_risk_monitor->checkRateLimits())
        return false;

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

    // 真正的交易时段检查（修复休市期间报价问题）
    // F7: 优先复用 processSectionBreak 缓存的 session 指针, 未缓存再查 manager
    wtp::WTSSessionInfo* sessInfo = tc.session;
    if (!sessInfo)
        sessInfo = _phase_mgr.getSession(tc.code);
    if (sessInfo) {
        // stra_get_time() 全栈约定返回 HHMM(4位), 不是 HHMMSS(6位)
        // 之前 /100 → HH, 把 23:14 误判成 00:23, 导致回测全 skip
        // F6: 复用 tc.time_hms (processTick 入口已 stra_get_time, 消除重复跨 DSO 虚调用)
        uint32_t currentTime = tc.time_hms; // HHMM 格式
        // V10-R8-b: 集合竞价撮合分钟排除 —— 框架按设计把竞价分钟视为交易时间
        // (isInTradingTime 内部 timeToMinutes 对 isInAuctionTime 直接返回 0, 用于
        // 行情/状态机对齐), 但交易所撮合分钟不接受连续竞价报单 (SHFE"当前状态禁止
        // 报单")。错位导致 08-28 盘前 20:59 一分钟 44,304 单 (738/s) 风暴, 撮合
        // 分钟精确落在 auction=[2059,2100)。挂单面语义 = 交易时段内 且 非竞价撮合分钟。
        tc.is_trading_session =
            sessInfo->isInTradingTime(currentTime) && !sessInfo->isInAuctionTime(currentTime);

        if (!tc.is_trading_session) {
            WTSLogger::debug(
                "StrategyCoordinator: {} not in trading session at {:04d}, skipping", tc.code, currentTime);
        }
    } else {
        // 无 session 信息，默认允许交易（兼容旧行为）
        tc.is_trading_session = true;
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

    // 3. 更新市场状态暂停标志
    // 使用TradingState方法
    // P1-6/U1: enter 用 setQuotingPhase (会被 RISK_HALTED 校验拒绝, 安全),
    //         exit 用 tryResumeFrom(MARKET) (仅 qphase==MARKET 时翻 NORMAL,
    //         避免在 HALT/ERROR/TOXICITY 期间被误翻).
    // V8-R6/P2-2 边沿触发 + V10-R10: 统一 pause-active 标志 —— 仅进入任一暂停的
    // 首 tick 撤一次全单, 两源皆消复位。
    // V10-R10 毒性门 (单层语义): _toxic_pause_active 由 Step7 每 tick 重算
    // (use_toxicity_detector && now < resume_time; resume_time = 最后一次 is_toxic
    // tick + cooloffMs 恢复保持期)。开关关闭 → 恒 false, 毒性对系统零影响。
    // 相位优先级: 同 tick 双源同触发时 TOXICITY 后置入胜出 (setQuotingPhase 允许
    // MARKET→TOXICITY 自由转移), 恢复路径各自 tryResumeFrom(expected) 精确匹配,
    // 不互翻。toxic_pause_entered = 本 tick 相位实际进入结果 (局部量)。
    bool toxic_pause_now = _toxic_pause_active;
    bool toxic_pause_entered = false;
    if (toxic_pause_now) {
        if (_trading_state)
            _trading_state->setQuotingPhase(QuotingPhase::TOXICITY);
        toxic_pause_entered = (_trading_state && _trading_state->qphase == QuotingPhase::TOXICITY);
    } else {
        toxic_pause_entered = false;
        if (_trading_state)
            _trading_state->tryResumeFrom(QuotingPhase::TOXICITY);
    }

    // 市场状态门 (V10-R10: shouldPause() 收窄为 market_state.should_pause, 毒性不再经过)
    bool market_pause_now = false;
    if (sig_ctx.shouldPause()) {
        if (_trading_state)
            _trading_state->setQuotingPhase(QuotingPhase::MARKET);
        market_pause_now = (_trading_state && _trading_state->qphase == QuotingPhase::MARKET);
    } else {
        if (_trading_state)
            _trading_state->tryResumeFrom(QuotingPhase::MARKET);
    }

    // DIAG: 限频诊断日志, 统一标注暂停源 (5s 节流, replay 时钟)
    if ((market_pause_now || toxic_pause_entered) && tc.timestamp - _last_pause_diag_ms > 5000) {
        WTSLogger::warn("[DIAG] {} pause active: market={} toxicity={} "
                        "vol_tier={} realized_vol={:.6f} vol_percentile={:.1f}",
                        tc.code,
                        market_pause_now,
                        toxic_pause_entered,
                        (int)sig_ctx.volatility.vol_tier,
                        sig_ctx.volatility.realized_vol,
                        sig_ctx.volatility.vol_percentile);
        _last_pause_diag_ms = tc.timestamp;
    }

    bool any_pause_now = market_pause_now || toxic_pause_entered;
    if (any_pause_now && !_pause_cancel_active && tc.quoter) {
        tc.quoter->cancelAll(ctx);
    }
    _pause_cancel_active = any_pause_now;

    // V10-R11 Step-1: episode 观测 (零行为影响) — 相位实际进入/退出 TOXICITY 的边沿
    // 记 episode 边界 (warn 级生产可见), 供离线覆盖率归因与 markout 有效性分析
    if (toxic_pause_entered && !_toxic_episode_open) {
        _toxic_episode_open = true;
        _toxic_episode_start_ms = tc.timestamp;
        _toxic_episode_peak = 0.0;
        WTSLogger::warn("[TOXIC-EPISODE] {} enter", tc.code);
    } else if (!toxic_pause_entered && _toxic_episode_open) {
        _toxic_episode_open = false;
        WTSLogger::warn("[TOXIC-EPISODE] exit duration={}ms peak={:.3f}",
                        tc.timestamp - _toxic_episode_start_ms, _toxic_episode_peak);
        _toxic_episode_peak = 0.0;
    }

    // 4. 更新毒性检测器 (使用 SignalContext 的信号)
    if (_cfg.use_toxicity_detector && _toxicity && sig_ctx.alpha.valid) {
        AlphaResult alpha_res;
        alpha_res.alpha = sig_ctx.alpha.alpha;
        // V8-T1: ofi_component 在 slot 中已算好 (SignalAggregator.h lambda),
        // 漏填曾导致 OFI 通道恒 0 — 检测内核保留该搬运 (V10-R10 起仅喂分数, 无方向消费)
        alpha_res.ofi_component = sig_ctx.alpha.ofi_component;
        alpha_res.is_strong_signal = sig_ctx.alpha.is_strong_signal;
        alpha_res.timestamp = sig_ctx.timestamp;

        TradeImbalanceResult trade_res;
        trade_res.net_flow = sig_ctx.trade_flow.net_flow;
        trade_res.imbalance_ratio = sig_ctx.trade_flow.net_flow_normalized;
        // V8-T7: large_trade_ratio 此前漏填恒 0, trade_toxicity 被 0.5 因子压半
        // (0.5+0.5×0 -> 0.5), 大单主导的毒性流被低估
        trade_res.large_trade_ratio = sig_ctx.trade_flow.large_trade_ratio;

        _toxicity->updateMarketAlpha(alpha_res, trade_res);
    }

    // 6. 更新 self trade calibrator
    // 12-06 U3.5: 积压降级 L1 跳过 (非必要 stage; 报价/风控链不受影响)
    if (_self_trade_calibrator && _backlog_ladder.level < 1) {
        _self_trade_calibrator->onTick(tc.code, tc.mid, tc.timestamp);
    }

    // 7. 毒性检测 (V10-R10 单层语义: 检测即双边暂停, 相位翻转在 updateSignals 头部门)
    //    resume-hold: 最后一次 is_toxic tick 后保持 cooloffMs 暂停, 阈值震荡不抖动;
    //    _toxic_pause_active 供同 tick 后续(checkRisk 已过)与下一 tick gates/checkRisk 消费;
    //    开关关闭或模块缺失 → 不更新, 恒 false
    if (_cfg.use_toxicity_detector && _toxicity) {
        _toxicity->onTickVolume(tc.code.c_str(), tick);

        ToxicityMetrics tox = _toxicity->analyze();

        // 每tick输出毒性分数（debug级别）— 降采样: 每 50 tick 一次,
        // 热路径上避免每 tick fmt 格式化开销
        // 12-06 U3.5: 积压降级 L1 跳过 debug 采样 (非必要)
        if ((_tick_count % 50) == 0 && _backlog_ladder.level == 0) {
            // F-core P0-B(2026-09-18): 热日志闸门 (与既有 1/50 降采样叠加)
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

        // V10-R11 Step-1: episode peak 逐 tick 跟踪 (episode 期间最大分数)
        if (_toxic_episode_open && tox.toxic_score > _toxic_episode_peak)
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
    // F-core P1-6 阶段 2(2026-09-19): 门禁统一求值 —— legacy(默认) = 与切换前逐比特一致;
    //   union/bits 模式下原因位图参与判定 (见 HaltGate.h 的模式表与已知差异说明)
    if (HaltGate::blocked(!_trading_state || !_trading_state->canQuote(), _haltBits())) { // §20.9 批 1
        return false;
    }

    if (!_quoters || !_portfolio)
        return false;

    if (!tc.quoter)
        return false;

    //==========================================================================
    // 0.5 冷启动保护：信号源未热身时使用 maxSpreadMult 保守报价
    //==========================================================================
    bool cold_start = false;
    if (tc.aggregator) {
        const SignalContext& sc = tc.aggregator->getContext();
        if (!sc.alpha.valid ||
            sc.alpha.confidence < _cfg.modules.alpha_sensitivity * _cfg.modules.cold_start_confidence_factor) {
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
            // F-core S1(2026-09-15): skew driver 纯化 —— hr 逐 tick 价格重算使
            //   delta() 随行情抖动(翻转-成交相关仅 0-9%), skew 驱动改纯手数口径;
            //   hr_slow = 当前 hedge_ratio 的 5min EMA (首个 tick 播种, Md 单写)
            p_ctx.contract_position_util = cs->position / cs->contract_max_delta;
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
    // 其 _cfg.base_spread 接收热参更新(hotparams)与配置装配, 是 spread_opt 之外最贴近主路径的
    // 量纲一致来源(tick 倍数); 末级 2.0 与 QuoterConfig 缺省一致, 仅 spread_opt 与 quoter 双缺失
    // (use_market_making=false, 报价链路不跑)时可达, 纯防御。
    double fallback_spread = tc.spread_opt ? tc.spread_opt->getParams().base_spread
                                           : (tc.quoter ? tc.quoter->config().base_spread : 2.0);
    double l0_bid = tc.mid - fallback_spread * tc.tick_size;
    double l0_ask = tc.mid + fallback_spread * tc.tick_size;

    if (tc.spread_opt && sig_ctx) {
        double contractDelta = cs ? cs->delta() : 0.0;

        GLFTResult res =
            tc.spread_opt->computeOptimalQuote(tc.mid, contractDelta, *sig_ctx, _cfg.modules.alpha_sensitivity, &p_ctx);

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
    // allow 初始化: 使用TradingState查询方法 (毒性/ARB/LIMIT 抑制在此基础上叠加)
    qs.allow_bid = _trading_state ? _trading_state->canBuy() : true;
    qs.allow_ask = _trading_state ? _trading_state->canSell() : true;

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

bool StrategyCoordinator::processAutoCancel(wtp::IUftStraCtx* ctx, const TickContext& tc)
{
    if (!_order_tracker)
        return false;

    double tick_size = tc.tick_size > 0 ? tc.tick_size : 1.0;

    const auto& actions = _order_tracker->checkAutoCancel(
        tc.code, tc.timestamp, tc.mid, tick_size, false);

    //==========================================================================
    // B+: zombie 升级处置 — 告警 + 该合约 halt 闩锁 + stra_cancel_all(fullCode) 兜底.
    // 注意框架坑: live TraderAdapter::cancelAll 用 getFullCode()("SHFE.ao2609" 两段式)
    // 匹配入参, 传 stdCode("SHFE.ao.ao2609" 三段式)永不匹配且静默全不撤 — 必须转
    // fullCode (回测 mocker 用 stdCode 匹配, 行为不一致, 见 AGENTS.md 已知外部限制).
    //==========================================================================
    const auto& zcodes = _order_tracker->getZombieEscalations();
    const uint64_t latch_steady_now = latchSteadyNowMs();
    for (const auto& zcode : zcodes) {
        std::string fc = stdCodeToFullCode(zcode);
        WTSLogger::error("[RISK] {} ZOMBIE: cancel retries exhausted -> halt contract quoting + engine cancelAll({})",
                         zcode,
                         fc);
        // §20.8-B1: 新闩锁段判定必须在 setZombieHalt 之前取样 —— 本帧之前
        //   已 halt = 同段续期 (保持单调原点); 否则 = 新段 (原点重置, 防自愈后
        //   短时间内再触发时 EXCEEDED 继承陈旧起点瞬时误触发, 10-22 实证)。
        const bool was_halted = (_risk_monitor != NULL && _risk_monitor->isZombieHalted(zcode));
        if (_risk_monitor)
            _risk_monitor->setZombieHalt(zcode);
        // F-core Z3(2026-09-15): _zombie_latch_ms 仅作重探倒计时 (每段重置)
        _zombie_latch_ms.emplace(zcode, tc.timestamp);
        // §20.8-B1: 计时原点收编 ZombieLatchPolicy (steady 时钟)
        _zombie_latch_policy.arm(zcode, was_halted, latch_steady_now);
        orderApiCall([&] { return ctx->stra_cancel_all(fc.c_str()); });
    }

    // B+ 修复(P2-3): zombie 闩锁自动恢复 -- 兜底 cancelAll 杀掉 zombie 且回报清账后
    // (存活 zombie 合约集合不再含该合约, tracker 每次 checkAutoCancel 刷新),
    // 释放该合约的 halt 闩锁; 无断连场景 (流控吞单) 无需等通道重连/重启。
    if (_risk_monitor)
        _risk_monitor->retainZombieHalts(_order_tracker->getAliveZombieContracts());

    // F-core Z3a+Z3c(2026-09-15): 闩锁持有期遥测 + 限时 cancelAll 重探 (bounded 恢复)
    //   2026-09-15 13:30 双合约闩锁 88min 停报实证: insert 丢失类 zombie 永无终态回报,
    //   retainZombieHalts 永不释放 -> 需要 (a) 每 telemetryMs 一次持有期打点 (可观测),
    //   (b) 每 reprobeMs 重发一次 stra_cancel_all (对 insert-lost 无害, 对迟到的
    //   可撤单是二次消解机会)。释放后清 _zombie_latch_ms。
    if (!_zombie_latch_ms.empty())
    {
        const uint64_t steady_now = latchSteadyNowMs();
        for (auto it = _zombie_latch_ms.begin(); it != _zombie_latch_ms.end();)
        {
            const std::string& code = it->first;
            if (_risk_monitor == NULL || !_risk_monitor->isZombieHalted(code))
            {
                _zombie_latch_policy.lift(code);
                it = _zombie_latch_ms.erase(it);
                continue;
            }
            // F-core B1/B2(2026-09-16): held_total = 自首次置位的单调持有 (封顶用);
            //   held_reprobe = 自上次重探的间隔 (重探调度用)。此前二者混用一个变量,
            //   导致重探把"持有时间"重置, 遥测退回 15s/30s 且停报时长无上界
            //   (2026-09-16 14:13 双合约 136s 停报实证)。
            // §20.8-B1(2026-11-02): held_total 改用 steady 时钟的"本次连续持有"
            //   (ZombieLatchPolicy), 抗 MdSpi 积压导致的 exchange-time 滞后灌水
            //   (10-22 09:02 实证); held_reprobe 维持 tick 时间调度不变。
            uint64_t held_total = _zombie_latch_policy.heldMs(code, steady_now);
            uint64_t held_reprobe = tc.timestamp > it->second ? tc.timestamp - it->second : 0;

            const bool capped = (_cfg.modules.zombie_latch_max_hold_ms > 0 &&
                                 held_total >= (uint64_t)_cfg.modules.zombie_latch_max_hold_ms);
            if (capped)
            {
                // 停止 reprobe 风暴 (撤单风暴本身会新造 ZOMBIE 并续期闩锁), 保持停报不放开;
                //   恢复仍由 retainZombieHalts 的 zombie 清账路径驱动, 告警每闩锁一次。
                if (_zombie_latch_policy.markCapped(code))
                {
                    std::string fc = stdCodeToFullCode(code);
                    WTSLogger::error("[RISK] {} zombie latch EXCEEDED maxHold {}ms (held {}ms) -> "
                                     "reprobe storm halted, quoting stays halted until cancel ack/terminal "
                                     "clears (engine cancelAll({}) not resent)",
                                     code,
                                     _cfg.modules.zombie_latch_max_hold_ms,
                                     held_total,
                                     fc);
                }
            }
            else if (_cfg.modules.zombie_latch_reprobe_ms > 0 &&
                     held_reprobe >= (uint64_t)_cfg.modules.zombie_latch_reprobe_ms)
            {
                std::string fc = stdCodeToFullCode(code);
                WTSLogger::warn("[RISK] {} zombie latch holding {}ms -> re-probe cancelAll({})",
                                code, held_total, fc);
                orderApiCall([&] { return ctx->stra_cancel_all(fc.c_str()); });
                it->second = tc.timestamp; // 重置计时, 下一个 reprobe 周期再探
            }

            // §20.8-B3: 长闩锁升级 — 持续 >5min 未解除, 一次性 ERROR + 可操作诊断
            //   (挂起 zombie 单号清单), 原仅 telemetry 日志无主动通知。
            if (held_total >= ZOMBIE_LATCH_ESCALATE_MS && _zombie_latch_policy.markEscalated(code))
            {
                std::string zorders;
                if (_order_tracker) {
                    const auto ids = _order_tracker->getZombieOrderIds(code);
                    for (size_t k = 0; k < ids.size(); ++k) {
                        zorders += (k ? "," : "");
                        zorders += ids[k];
                    }
                }
                WTSLogger::error("[RISK] {} zombie latch PERSISTENT for {}ms (>={}ms) — contract quoting "
                                 "STILL halted; pending zombie orders: [{}]. 处置: 核对上述单柜台状态/"
                                 "撤单回报, 确认无活单后重启释放",
                                 code, held_total, (uint64_t)ZOMBIE_LATCH_ESCALATE_MS, zorders);
            }
            ++it;
        }
        if (!_zombie_latch_ms.empty() && tc.timestamp >= _last_zombie_tele_ms &&
            (uint64_t)_cfg.modules.zombie_latch_telemetry_ms > 0 &&
            tc.timestamp - _last_zombie_tele_ms >= (uint64_t)_cfg.modules.zombie_latch_telemetry_ms)
        {
            uint64_t oldest = UINT64_MAX;
            for (const auto& kv : _zombie_latch_ms)
            {
                oldest = std::min(oldest, _zombie_latch_policy.heldMs(kv.first, steady_now));
            }
            WTSLogger::warn("[RISK] zombie latch telemetry: {} contract(s) halted, oldest holding {}ms",
                            _zombie_latch_ms.size(), oldest == UINT64_MAX ? 0 : oldest);
            _last_zombie_tele_ms = tc.timestamp;
        }
    }

    // V10-R7e/P2-14: Router 撤单侧 B+ 化 —— 非做市单 (arb/hedge/closeout) 的
    // pending_cancel 超宽限未终态时重发撤单 (tracker 的 B+ 重试只覆盖 MM 单);
    // 3 次后 error 升级一次, 与 MM zombie 语义对齐。静默撤单失败在回测 mocker
    // 不可复现, 靠本重试+通道恢复对账兜底。
    if (_order_router)
        _order_router->escalateStaleCancels(ctx, tc.timestamp);

    if (!actions.empty()) {
        for (const auto& action : actions) {
            // B+: STALE 等动作 tracker 在发出时已标记 pendingCancel(含撤单时刻);
            // TIMEOUT 重试动作本就在 pendingCancel 态 — 均直接发撤单即可。
            orderApiCall([&] { return ctx->stra_cancel(action.order_id); });
        }
        return true;
    }

    return !zcodes.empty();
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
    // from_fill=false: B+ 撤单终态回报触发的事件驱动补挂 — 不是成交, 不发 FillReceived
    if (from_fill)
        _event_dispatcher.dispatch(CoordinatorEvent::FillReceived); // C10: fire at fill entry
    if (!ctx || !_quoters)
        return false;
    if (_cfg.requote_after_fill_min_interval_ms == 0)
        return false;
    // 报价状态门 + 风控 HALT 显式拦截: 合并为一个 legacy 条件后交 HaltGate 求值
    //   (haltTrading() 只置 _trading_halted, 不联动 qphase=RISK_HALTED, 故 canQuote() 仍 true
    //    -> 旧实现 HALT 期间仍重挂(13:50 后 943 笔成交绕过风控), 故显式拦截必须保留)
    const bool legacy_blocked = (!_trading_state || !_trading_state->canQuote()) ||
                                (_risk_monitor != nullptr && _risk_monitor->isTradingHalted());
    if (HaltGate::blocked(legacy_blocked, _haltBits())) // §20.9 批 1: 实例位图
        return false;

    // V10-R8-b: 时段/竞价撮合分钟禁止补挂 —— 事件驱动补挂绕过 preCheck; 与时段门
    // 同源 (20:59 风暴中该路径 29,534 次活跃), 顺带封堵小节休市窗口的撤终态补挂
    // (休市重挂的存量单在开盘即遭逆向选择)。
    // V10-R9: 实盘墙钟注入后休市窗口(含秒级边界)被本门彻底封死 —— 2026-09-01 风暴
    // 中本门因 ctx 时间冻结在 1015 而全程放行。
    if (!isOrderSubmissionAllowed(ctx, code.c_str()))
        return false;

    // V10-R9: 提交入口频控熔断 —— checkRateLimits 此前零调用者 (死代码, 风暴中
    // ORDER_RATE 永不触发)。事件驱动补挂逐调用检查, 超限静默跳过本轮补挂
    // (tick 路径由 preCheck 逐 tick 检查; 休市期 _current_time 冻结 → 窗口不修剪
    // → 持续拦截, 复牌后自动恢复 —— 恰为期望方向)。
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

    // 限频防 churn (密集成交时合并重挂)
    // V10-R9: 时钟改本地墙钟 + 谓词改单向窗口。旧实现 now_ms 源自 _exchange_time_ms
    // (tick 钟, FutuRuntimeOps:944), 休市无 tick 时冻结; 旧判定 `now_ms > last &&`
    // 在等值时钟下恒假 → 200ms 节流被静默绕过 (2026-09-01 10:15 风暴放大器)。
    // requoteAfterFill 调用点均为实盘路径 (回测由下一 tick processQuoting 补挂),
    // 墙钟恒前进 → 节流恒有效; 判定语义见 requoteThrottleAllow (单测锁定)。
    if (!requoteThrottleAllow(_last_requote_ms[code], TimeUtils::getLocalTimeNow(),
                              _cfg.requote_after_fill_min_interval_ms))
        return false;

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
    if (decision.risk.side_pause_bid || decision.risk.side_pause_ask) {
        WTSLogger::warn("[RISK] {} requoteAfterFill skipped: side fill breaker pause active (bid={} ask={})",
                        code,
                        decision.risk.side_pause_bid,
                        decision.risk.side_pause_ask);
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
            ctx->stra_get_time(), ctx->stra_get_secs() / 1000 % 60,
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
    // 夜盘 21:00-23:59 归属次一交易日；00:00 后 wall 日期已天然等于交易日期
    return (hhmm >= 2100) ? TimeUtils::getNextDate(wallDate) : wallDate;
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

} // namespace futu
