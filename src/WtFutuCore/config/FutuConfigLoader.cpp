/*!
 * \file FutuConfigLoader.cpp
 * \brief 策略配置加载器实现 (自 UftFutuMmStrategy::init 搬移, 逻辑零修改)
 */
#include "config/FutuConfigLoader.h"
#include "config/FutuConfig.h"
#include "config/FutuConfigAudit.h" // F-core P1-4(2026-09-19): 配置读取审计
#include "../../WTSTools/WTSLogger.h"
#include "../../WTSUtils/WTSCfgLoader.h"
#include <string>
#include <vector>
#include <algorithm>
#include <cmath>

namespace futu
{

bool FutuConfigLoader::normalizeTwoSegCode(const std::string& in, std::string& out)
{
    size_t b = 0, e = in.size();
    while (b < e && (in[b] == ' ' || in[b] == '\t'))
        ++b;
    while (e > b && (in[e - 1] == ' ' || in[e - 1] == '\t'))
        --e;
    const std::string s = in.substr(b, e - b);

    const size_t firstDot = s.find('.');
    if (firstDot == std::string::npos)
    {
        WTSLogger::fatal("FutuConfigLoader: invalid contract code '{}' (bare code without exchange dot, expect EXCH.CODE)",
                         in);
        return false;
    }
    const size_t lastDot = s.rfind('.');
    const size_t dotCount = static_cast<size_t>(std::count(s.begin(), s.end(), '.'));
    if (dotCount == 1)
    {
        const std::string exch = s.substr(0, firstDot);
        const std::string code = s.substr(firstDot + 1);
        if (exch.empty() || code.empty())
        {
            WTSLogger::fatal("FutuConfigLoader: invalid two-seg contract code '{}' (empty exchange or contract segment)",
                             in);
            return false;
        }
        out = exch + "." + code;
        return true;
    }
    if (dotCount == 2)
    {
        const std::string exch = s.substr(0, firstDot);
        const std::string seg2 = s.substr(firstDot + 1, lastDot - firstDot - 1);
        const std::string code = s.substr(lastDot + 1);
        if (exch.empty() || seg2.empty() || code.empty())
        {
            WTSLogger::fatal("FutuConfigLoader: invalid three-seg contract code '{}' (empty segment)", in);
            return false;
        }
        // 兼容两种常见三段写法: EXCH.product.CODE (INE.ec.ec2607, 末段已含品种字母) 与 EXCH.product.NUM (INE.ec.2607, 末段纯数字)。
        // 末段以数字开头时必须把中间品种字母段拼回, 否则会错误产出无品种前缀的合约 (如 INE.2607)。
        const std::string bare = (code[0] >= '0' && code[0] <= '9') ? (seg2 + code) : code;
        out = exch + "." + bare;
        WTSLogger::warn("FutuConfigLoader: contract code '{}' normalized by strategy loader to two-seg '{}'", in, out);
        return true;
    }

    WTSLogger::fatal("FutuConfigLoader: invalid contract code '{}' ({} dots, expect EXCH.CODE or EXCH.product.CODE)",
                     in,
                     dotCount);
    return false;
}

namespace
{
static wtp::WTSVariant* deepCopyObj(const wtp::WTSVariant* v);
static wtp::WTSVariant* deepCopyArr(const wtp::WTSVariant* v);

static void appendChildCopy(wtp::WTSVariant* parent, const char* key, const wtp::WTSVariant* child)
{
    if (!parent || !child) return;
    if (child->type() == wtp::WTSVariant::VT_Object) {
        wtp::WTSVariant* sub = deepCopyObj(child);
        parent->append(key, sub, false);
    } else if (child->type() == wtp::WTSVariant::VT_Array) {
        wtp::WTSVariant* sub = deepCopyArr(child);
        parent->append(key, sub, false);
    } else {
        // 公开 append(name, str): 与 yaml_to_variant 完全相同的字符串标量存储
        parent->append(key, child->asString().c_str());
    }
}

static wtp::WTSVariant* deepCopyObj(const wtp::WTSVariant* v)
{
    wtp::WTSVariant* obj = wtp::WTSVariant::createObject();
    if (!v) return obj;
    for (const auto& k : v->memberNames())
        appendChildCopy(obj, k.c_str(), v->get(k.c_str()));
    return obj;
}

static wtp::WTSVariant* deepCopyArr(const wtp::WTSVariant* v)
{
    wtp::WTSVariant* arr = wtp::WTSVariant::createArray();
    if (!v) return arr;
    for (uint32_t i = 0; i < v->size(); i++) {
        const wtp::WTSVariant* c = v->get(i);
        if (!c) continue;
        if (c->type() == wtp::WTSVariant::VT_Object) {
            wtp::WTSVariant* sub = deepCopyObj(c);
            arr->append(sub, false);
        } else if (c->type() == wtp::WTSVariant::VT_Array) {
            wtp::WTSVariant* sub = deepCopyArr(c);
            arr->append(sub, false);
        } else {
            arr->append(c->asString().c_str());
        }
    }
    return arr;
}

// Item 5: C++ 层 defaults 合并 (对象递归合并, 数组/标量整体覆盖, 同名键只 append 一次)
static wtp::WTSVariant* mergeVariants(const wtp::WTSVariant* base, const wtp::WTSVariant* over)
{
    if (!base) return over && over->type() == wtp::WTSVariant::VT_Object ? deepCopyObj(over) : deepCopyArr(over);
    if (!over) return base->type() == wtp::WTSVariant::VT_Object ? deepCopyObj(base) : deepCopyArr(base);
    if (base->type() != wtp::WTSVariant::VT_Object || over->type() != wtp::WTSVariant::VT_Object) {
        return over->type() == wtp::WTSVariant::VT_Object ? deepCopyObj(over) : deepCopyArr(over);
    }

    wtp::WTSVariant* out = wtp::WTSVariant::createObject();
    for (const auto& k : base->memberNames()) {
        const wtp::WTSVariant* bc = base->get(k.c_str());
        const wtp::WTSVariant* oc = over->has(k.c_str()) ? over->get(k.c_str()) : nullptr;
        if (oc && bc && bc->type() == wtp::WTSVariant::VT_Object && oc->type() == wtp::WTSVariant::VT_Object) {
            wtp::WTSVariant* mc = mergeVariants(bc, oc);
            out->append(k.c_str(), mc, false);
        } else {
            appendChildCopy(out, k.c_str(), oc ? oc : bc);
        }
    }
    for (const auto& k : over->memberNames()) {
        if (!base->has(k.c_str()))
            appendChildCopy(out, k.c_str(), over->get(k.c_str()));
    }
    return out;
}

// Item 4: 单位显式后缀键 > camelCase 主键 > snake_case 兼容别名 (仅对存在键调 readDouble 防误报 READ-MISSING)
static double readNamedDouble(wtp::WTSVariant* cfg, const char* ticksKey, const char* camelKey, const char* snakeKey, double defVal)
{
    if (ticksKey && cfg->has(ticksKey))
        return FutuConfig::readDouble(cfg, ticksKey, defVal);
    if (camelKey && cfg->has(camelKey))
        return FutuConfig::readDouble(cfg, camelKey, defVal);
    if (snakeKey && cfg->has(snakeKey)) {
        WTSLogger::warn("FutuConfigLoader: deprecated snake_case key '{}' used, prefer '{}'", snakeKey, camelKey);
        return FutuConfig::readDouble(cfg, snakeKey, defVal);
    }
    return defVal;
}
} // namespace

bool FutuConfigLoader::load(wtp::WTSVariant* cfg,
                            FutuMmConfig& _config,
                            std::vector<ContractInfo>& _contract_infos,
                            const char* id)
{
    if (!cfg) {
        WTSLogger::error("UftFutuMmStrategy[{}] null config passed to FutuConfigLoader::load", id ? id : "");
        return false;
    }
    // 局部别名 (避免 using 声明在非类作用域的编译问题)
    auto readDouble = [](wtp::WTSVariant* v, const char* k, double d) { return FutuConfig::readDouble(v, k, d); };
    auto readUInt32 = [](wtp::WTSVariant* v, const char* k, uint32_t d) { return FutuConfig::readUInt32(v, k, d); };
    auto readBool = [](wtp::WTSVariant* v, const char* k, bool d) { return FutuConfig::readBool(v, k, d); };
    auto readString = [](wtp::WTSVariant* v, const char* k, const char* d) -> std::string {
        return FutuConfig::readString(v, k, d);
    };

    //------------------------------------------------------------
    // 读取合约配置
    //------------------------------------------------------------
    // F-core P1-4: 登记本源并开始记账 (键路径由 ConfigAudit 展开; 读取经 FutuConfig 助手自动记账)
    // Item 5: 支持 params.baseParamsFile 外部公共参数模板 (C++ 层合并, 不依赖 YAML << 语法;
    // 本策略 params 中的同名键覆盖公共模板), 消除多策略公共块复制漂移。
    wtp::WTSVariant* merged_owner = nullptr;
    struct MergeGuard {
        wtp::WTSVariant*& p;
        ~MergeGuard() { if (p) p->release(); }
    } mguard{merged_owner};
    if (cfg->has("baseParamsFile")) {
        const char* bf = cfg->getCString("baseParamsFile");
        wtp::WTSVariant* base = (bf && *bf) ? WTSCfgLoader::load_from_file(bf) : nullptr;
        if (!base) {
            WTSLogger::error("UftFutuMmStrategy[{}] baseParamsFile '{}' load failed", id, bf ? bf : "");
            return false;
        }
        merged_owner = mergeVariants(base, cfg);
        base->release();
        cfg = merged_owner;
    }

    // Item 6: 审计源名按策略 id 唯一化 (避免多策略共用 "config.yaml" 导致按源关闭串扰)
    const std::string audit_src = std::string("config.yaml@") + (id ? id : "unknown");
    ConfigAudit::instance().beginSource(audit_src, cfg);
    if (cfg->has("baseParamsFile"))
        ConfigAudit::instance().noteRead(cfg, "baseParamsFile");

    // B4-03: use_signal_aggregator=false 属危险假开关 (legacy 信号架构已删除, false 会暗关 MARKET/TOXICITY 风控相位),
    // 权威入口在 coordinator.yaml (assembler 亦 fail-closed 拒绝), 此处拒绝 config.yaml 中同名/驼峰假开关。
    if ((cfg->has("use_signal_aggregator") && !readBool(cfg, "use_signal_aggregator", true)) ||
        (cfg->has("useSignalAggregator") && !readBool(cfg, "useSignalAggregator", true)))
    {
        WTSLogger::fatal("UftFutuMmStrategy[{}] use_signal_aggregator/useSignalAggregator=false is forbidden "
                         "(legacy signal architecture removed) -> fail-closed",
                         id);
        return false;
    }

    _config.is_backtest = readBool(cfg, "isBacktest", false);
    const char* rawAnchor = cfg->getCString("anchorCode");
    _config.anchor_raw_code = rawAnchor ? rawAnchor : "";
    _config.anchor_code = _config.anchor_raw_code;
    ConfigAudit::instance().noteRead(cfg, "anchorCode"); // getCString 直读, 手动记账
    if (!_config.anchor_code.empty()) {
        std::string norm_anchor;
        if (!FutuConfigLoader::normalizeTwoSegCode(_config.anchor_code, norm_anchor))
            return false;
        _config.anchor_code = norm_anchor;
    }

    //------------------------------------------------------------
    // 读取配置文件路径
    //------------------------------------------------------------
    {
        _config.coordinator_config = readString(cfg, "coordinatorConfig", "");
        _config.spread_arbitrage_config = readString(cfg, "spreadArbitrageConfig", "");
    }

    // 读取合约列表
    // multiplier 和 tickSize 为可选参数，如未配置则从基础数据管理模块自动获取
    WTSVariant* cfgContracts = cfg->get("contracts");
    if (cfgContracts && cfgContracts->type() == WTSVariant::VT_Array) {
        for (uint32_t i = 0; i < cfgContracts->size(); i++) {
            WTSVariant* cfgItem = cfgContracts->get(i);
            if (!cfgItem || cfgItem->type() != WTSVariant::VT_Object) {
                WTSLogger::fatal("UftFutuMmStrategy[{}] contracts[{}] is not an object -> refusing to load", id, i);
                return false;
            }

            ContractInfo ci;
            const char* rawCode = cfgItem->getCString("code");
            const std::string codeStr = rawCode ? rawCode : "";
            ConfigAudit::instance().noteRead(cfgItem, "code"); // getCString 直读, 手动记账
            ci.raw_code = codeStr; // 原串备份供 on_init RTTI 定回测模式后恢复; loader 默认输出规范化两段码并拒绝裸码
            ci.code = codeStr;
            if (codeStr.empty() || !FutuConfigLoader::normalizeTwoSegCode(codeStr, ci.code)) {
                WTSLogger::fatal("UftFutuMmStrategy[{}] contracts[{}] has missing/invalid code '{}' -> refusing to load",
                                 id, i, codeStr);
                return false;
            }
            // multiplier 和 tickSize 可选，-1 表示未配置，后续从基础数据模块获取
            ci.multiplier = readDouble(cfgItem, "multiplier", -1.0);
            ci.tick_size = readDouble(cfgItem, "tickSize", -1.0);
            // 单合约限制，-1 表示未配置，使用全局默认值
            ci.max_position = readDouble(cfgItem, "maxPosition", -1.0);
            ci.max_delta = readDouble(cfgItem, "maxDelta", -1.0);
            if (!std::isfinite(ci.max_position) || ci.max_position <= 0.0) {
                // §4.5-3: 未配置/-1 绝不静默变 0 (max_position<=0 会让 RiskMonitor 跳过持仓硬顶与 side_pause 熔断查询)。
                const double fallback = (std::isfinite(ci.max_delta) && ci.max_delta > 0.0)
                                            ? std::floor(std::max(ci.max_delta * 2.0, 50.0))
                                            : 50.0;
                WTSLogger::warn("UftFutuMmStrategy[{}] contract {} maxPosition={} unset/<=0 -> fallback non-zero hard cap {}",
                                id, ci.code, ci.max_position, fallback);
                ci.max_position = fallback;
            }
            // 单合约目标持仓，默认0（平衡），超过时报价倾向于减仓
            ci.target_position = readDouble(cfgItem, "targetPosition", 0.0);
            ci.base_spread = readNamedDouble(cfgItem, "baseSpreadTicks", "baseSpread", "base_spread", 0.0);
            ci.base_qty = readNamedDouble(cfgItem, "baseQtyLots", "baseQty", "base_qty", 0.0);
            if (ci.base_spread != 0.0 && !param_spec::inRange(ci.base_spread, param_spec::BASE_SPREAD)) {
                WTSLogger::warn("UftFutuMmStrategy[{}] contract {} per-contract baseSpread={} out of [0.5,20], ignored",
                                id, ci.code, ci.base_spread);
                ci.base_spread = 0.0;
            }
            if (ci.base_qty > 0.0 && std::isfinite(ci.base_qty) && std::floor(ci.base_qty) != ci.base_qty) {
                const double orig_qty = ci.base_qty;
                ci.base_qty = std::floor(ci.base_qty);
                WTSLogger::warn("UftFutuMmStrategy[{}] contract {} per-contract baseQty={} fractional -> truncated to integer {} lots",
                                id, ci.code, orig_qty, ci.base_qty);
            }
            if (ci.base_qty != 0.0 && (ci.base_qty < 1.0 || !param_spec::inRange(ci.base_qty, param_spec::BASE_QTY))) {
                WTSLogger::warn("UftFutuMmStrategy[{}] contract {} per-contract baseQty={} out of [1,100] integer, ignored",
                                id, ci.code, ci.base_qty);
                ci.base_qty = 0.0;
            }
            // 初始本地持仓: 非零时同步覆盖local_net (用于单策略账户管理遗留持仓)

            _contract_infos.push_back(ci);
        }
    }

    // V8-R6: 启动 fail-fast — 旧实现 contracts 缺失/类型错静默通过, 策略零合约
    // 空跑; anchorCode 不校验 (空值导致 LeadLag/closeout 时间推导全部失效)。
    if (_contract_infos.empty()) {
        WTSLogger::error("UftFutuMmStrategy[{}] contracts missing/empty/not-an-array in config, refusing to start", id);
        return false;
    }
    if (_config.anchor_code.empty()) {
        WTSLogger::error("UftFutuMmStrategy[{}] anchorCode empty in config, refusing to start", id);
        return false;
    }
    {
        bool anchor_found = false;
        for (const auto& ci : _contract_infos) {
            if (ci.code == _config.anchor_code) {
                anchor_found = true;
                break;
            }
        }
        if (!anchor_found) {
            WTSLogger::error("UftFutuMmStrategy[{}] anchorCode {} not in contracts list, refusing to start",
                             id,
                             _config.anchor_code);
            return false;
        }
    }

    //------------------------------------------------------------
    // 读取 Delta 软指标参数（用于 skew 和对冲决策，不触发风控）
    //------------------------------------------------------------
    WTSVariant* cfgRisk = cfg->get("risk");
    if (cfgRisk) {
        _config.risk.max_exposure = readDouble(cfgRisk, "maxExposure", 35000000.0);
        _config.risk.max_daily_loss = readDouble(cfgRisk, "maxDailyLoss", -200000.0);
    }

    //------------------------------------------------------------
    // 读取报价参数（嵌套在 quoting 节点下）
    //------------------------------------------------------------
    WTSVariant* cfgQuoting = cfg->get("quoting");
    if (cfgQuoting) {
        _config.quoting.num_levels = readUInt32(cfgQuoting, "numLevels", 1);
        // Item 4: 支持显式单位键 baseSpreadTicks/baseQtyLots (tick 数 / 手数) 与 snake_case 别名
        _config.quoting.base_spread = readNamedDouble(cfgQuoting, "baseSpreadTicks", "baseSpread", "base_spread", 2.0);
        _config.quoting.base_qty = readNamedDouble(cfgQuoting, "baseQtyLots", "baseQty", "base_qty", 5.0);
        _config.quoting.level_qty_multiplier = readDouble(cfgQuoting, "levelQtyMultiplier", 0.7);
        _config.quoting.level_step = readDouble(cfgQuoting, "levelStep", 1.0);
        _config.quoting.sticky_threshold = readDouble(cfgQuoting, "stickyThreshold", 1.0);
        _config.quoting.improve_retreat_ratio = readDouble(cfgQuoting, "improveRetreatRatio", 2.0);
        _config.quoting.max_price_deviation = readDouble(cfgQuoting, "maxPriceDeviation", 20.0);
        _config.quoting.use_bilateral_quote = readBool(cfgQuoting, "useBilateralQuote", false);
        _config.quoting.price_protection = readBool(cfgQuoting, "priceProtection", true);
        _config.quoting.protect_ticks = readDouble(cfgQuoting, "protectTicks", 1.0);
        _config.quoting.obligation_min_qty = readDouble(cfgQuoting, "obligationMinQty", 10.0);
        _config.quoting.obligation_max_spread_ticks = readDouble(cfgQuoting, "obligationMaxSpreadTicks", 10.0);
        // 旧 obligationLevel 键保留解析记账 (兼容审计/映射表), 新内核不再按档位选义务
        _config.quoting.obligation_level = readUInt32(cfgQuoting, "obligationLevel", 0);
        _config.quoting.scout_qty = readDouble(cfgQuoting, "scoutQty", 1.0);

        // 三主模式显式选择 (缺省 B1, 无 legacy 分支): 只接受 A / B1 / B2
        const std::string qmode_str = readString(cfgQuoting, "quoteMode", "B1");
        QuoteMode qm = QuoteMode::B1;
        if (!parseQuoteModeString(qmode_str, qm)) {
            WTSLogger::error("UftFutuMmStrategy[{}] invalid quoteMode '{}': expected \"A\", \"B1\" or \"B2\" (case-sensitive)", id, qmode_str);
            return false;
        }
        _config.quoting.quote_mode = qm;

        // v2.1: scout 子参数与原生报价节奏参数无条件读取 (scoutEnabled=false 或 B1/B2 下 yaml 含这些子键也不触发 unknown)
        _config.quoting.scout_enabled = readBool(cfgQuoting, "scoutEnabled", false);
        _config.quoting.scout_offset_ticks = readDouble(cfgQuoting, "scoutOffsetTicks", 1.0);
        _config.quoting.scout_move_cancel_ticks = readDouble(cfgQuoting, "scoutMoveCancelTicks", 2.0);
        _config.quoting.scout_cancel_budget_ratio = readDouble(cfgQuoting, "scoutCancelBudgetRatio", 0.6);
        _config.quoting.quote_min_interval_ms = readUInt32(cfgQuoting, "quoteMinIntervalMs", 200);
        _config.quoting.quote_cancel_retry_ms = readUInt32(cfgQuoting, "quoteCancelRetryMs", 500);
    }

    //------------------------------------------------------------
    // 读取组合管理参数（嵌套在 portfolio 节点下）
    //------------------------------------------------------------
    WTSVariant* cfgPortfolio = cfg->get("portfolio");
    if (cfgPortfolio) {
        _config.portfolio.max_delta = readDouble(cfgPortfolio, "maxDelta", 50.0);
        _config.portfolio.hedge_ratio = readDouble(cfgPortfolio, "hedgeRatio", 1.0);
    }

    // 下单错误处理参数（统一处理所有下单错误）
    _config.order_control.order_error_threshold = readUInt32(cfg, "orderErrorThreshold", 10);
    _config.order_control.max_orders = readUInt32(cfg, "maxOrders", 32);
    _config.order_control.max_pending_per_side = readDouble(cfg, "maxPendingPerSide", 30.0);

    // 收盘前平仓参数（嵌套在 closeout 节点下）
    WTSVariant* cfgCloseout = cfg->get("closeout");
    if (cfgCloseout) {
        _config.closeout.minutes_before = readUInt32(cfgCloseout, "minutesBefore", 5);
        _config.closeout.flatten_position = readBool(cfgCloseout, "flattenPosition", true);
        _config.closeout.max_retries = readUInt32(cfgCloseout, "maxRetries", 3);
        _config.closeout.retry_interval_ms = readUInt32(cfgCloseout, "retryIntervalMs", 5000);
        _config.closeout.night_minutes_before =
            readUInt32(cfgCloseout, "nightMinutesBefore", _config.closeout.minutes_before);
        // CloseoutExecutor 参数
        _config.closeout.drain_timeout_ms = readUInt32(cfgCloseout, "drainTimeoutMs", 3000);
        _config.closeout.depth_ratio_passive = readDouble(cfgCloseout, "depthRatioPassive", 0.3);
        _config.closeout.depth_ratio_mid = readDouble(cfgCloseout, "depthRatioMid", 0.5);
        _config.closeout.depth_ratio_aggr = readDouble(cfgCloseout, "depthRatioAggressive", 0.8);
        _config.closeout.sweep_threshold_ms = readUInt32(cfgCloseout, "sweepThresholdMs", 5000);
        _config.closeout.sweep_ticks = readUInt32(cfgCloseout, "sweepTicks", 3);
        _config.closeout.use_fak = readBool(cfgCloseout, "useFak", true);
        _config.closeout.close_only = readBool(cfgCloseout, "closeOnly", false); // V10-R7e/P1-2e
        // CORE-02/§6.5: CloseoutExecConfig 可选执行参数 (config.yaml closeout.*)
        _config.closeout.hedge_delta_only = readBool(cfgCloseout, "hedgeDeltaOnly", false);
        _config.closeout.max_batch_size = readUInt32(cfgCloseout, "maxBatchSize", 20);
        if (_config.closeout.max_batch_size == 0)
            _config.closeout.max_batch_size = 20;
        _config.closeout.settle_quiesce_ms = readUInt32(cfgCloseout, "settleQuiesceMs", 200);
        _config.closeout.max_slip_ticks = readDouble(cfgCloseout, "maxSlipTicks", 20.0);
        if (!std::isfinite(_config.closeout.max_slip_ticks) || _config.closeout.max_slip_ticks <= 0.0) {
            WTSLogger::warn("UftFutuMmStrategy[{}] invalid closeout.maxSlipTicks={}, fallback to 20.0",
                            id, _config.closeout.max_slip_ticks);
            _config.closeout.max_slip_ticks = 20.0;
        }
        _config.closeout.inflight_timeout_ms = readUInt32(cfgCloseout, "inflightTimeoutMs", 5000);
        if (_config.closeout.inflight_timeout_ms == 0)
            _config.closeout.inflight_timeout_ms = 5000;
        _config.closeout.retry_backoff_ms = readUInt32(cfgCloseout, "retryBackoffMs", 200);
    }
    _config.closeout.close_time = 150000;  // 默认值，on_init 中会从 anchor_code 更新
    _config.closeout.night_close_time = 0; // 默认无夜盘，on_init 中会从 anchor_code 更新

    //------------------------------------------------------------
    // 模块开关统一由 coordinator.yaml 管理(唯一权威来源):
    //   5 个策略级开关 + use_signal_aggregator + useHedging 写在 coordinator 根级;
    //   2 个模块级开关(toxicityDetector/spreadOptimizer; adaptiveParam 已于 V8-R3 整体删除) 写在
    //   coordinator 的 modules.<name>.enabled 子键.
    // config.yaml 不再承载任何开关, 避免多源错配.
    // 字段初值见 UftFutuMmStrategy.h::Modules 构造函数(仅作 coordinator
    // 缺失该键时的编译期默认, 不构成"第二处配置").
    //------------------------------------------------------------

    //------------------------------------------------------------
    // 读取 FutuRiskMonitor 参数（嵌套在 risk.frequency 节点下）
    //------------------------------------------------------------
    if (cfgRisk) {
        WTSVariant* cfgFrequency = cfgRisk->get("frequency");
        if (cfgFrequency) {
            // 频率/速率/仓位/delta 阈值: 单一来源 (RiskRateLimits, 见 RiskLimitsConfig.h)
            _config.risk.rate_limits = RiskRateLimits::fromVariant(cfgFrequency);
            _config.risk.recovery.cooldown_ms = readUInt32(cfgFrequency, "cooldownMs", 30000);
            _config.risk.recovery.check_interval_ms = readUInt32(cfgFrequency, "checkIntervalMs", 5000);
            _config.risk.recovery.recovery_threshold = readDouble(cfgFrequency, "recoveryThreshold", 0.8);
            _config.risk.recovery.max_recovery_count = readUInt32(cfgFrequency, "maxRecoveryCount", 3);
            _config.risk.recovery.pnl_recovery_ratio = readDouble(cfgFrequency, "pnlRecoveryRatio", 0.5);
            _config.risk.recovery.max_loss_for_recovery = readDouble(cfgFrequency, "maxLossForRecovery", 0);
            _config.risk.recovery.auto_clear_irreversible_on_reset =
                readBool(cfgFrequency, "autoClearIrreversibleOnReset", false);
        }
    }

    //------------------------------------------------------------
    // 读取 PerformanceMonitor 参数（嵌套在 performance 节点下）
    //------------------------------------------------------------
    WTSVariant* cfgPerformance = cfg->get("performance");
    if (cfgPerformance) {
        {
            // C3-01: 先取 double 判 finite/非负/合理上限再强转 uint64 (负 double 旧强转变 1.8e19)
            double lat_ns = readDouble(cfgPerformance, "latencyThreshold", 100000.0);
            if (!std::isfinite(lat_ns) || lat_ns < 0.0 || lat_ns > 1e12) {
                WTSLogger::warn("UftFutuMmStrategy[{}] invalid performance.latencyThreshold={}, fallback to 100000",
                                id, lat_ns);
                lat_ns = 100000.0;
            }
            _config.perf.monitor_latency_threshold = static_cast<uint64_t>(lat_ns);
        }
        _config.perf.enabled = readBool(cfgPerformance, "enabled", true);
        _config.perf.log_interval = readUInt32(cfgPerformance, "logInterval", 1000);
        _config.perf.warn_threshold_ns = readUInt32(cfgPerformance, "warnThresholdNs", 10000);
        _config.perf.critical_threshold_ns = readUInt32(cfgPerformance, "criticalThresholdNs", 50000);
        // F-core P2(2026-09-17): 告警日志限频 (默认 5min)
        _config.perf.alert_throttle_ms = readUInt32(cfgPerformance, "alertThrottleMs", 300000);
    }

    //------------------------------------------------------------
    // F-core P0-B(2026-09-18): 热路径日志闸门 (logging 段)
    //   背景: 2026-09-17 单日 Runner 日志 342,544 行 / 47MB, debug 占 86.6%,
    //   热路径 [QUOTE]/[STICKY]/[REQUOTE]/[TOXIC]/[SIGNAL_DECOMP] ≈166k 行/日。
    //   默认 enabled=true + sampleEvery=10 (保留 1/10 样本); 仅影响日志, 不影响交易语义。
    //------------------------------------------------------------
    if (WTSVariant* cfgLogging = cfg->get("logging"))
    {
        _config.logging.hot_quote_enabled = readBool(cfgLogging, "hotQuoteEnabled", true);
        _config.logging.hot_quote_sample_every = readUInt32(cfgLogging, "hotQuoteSampleEvery", 10);
    }

    //------------------------------------------------------------
    // 注意：以下模块参数已移至独立配置文件:
    //   - SpreadArbitrage -> spread_arbitrage.yaml
    //   - SelfTradePrevention -> coordinator.yaml modules
    //   - AsyncExecutor -> spread_arbitrage.yaml
    //------------------------------------------------------------

    //------------------------------------------------------------
    // 参数边界校验（不影响运行时延迟）
    //------------------------------------------------------------
    {
        // Delta 软指标参数校验（用于 skew 和对冲决策，不触发风控）
        if (_config.portfolio.max_delta <= 0 || _config.portfolio.max_delta > 100000000) {
            WTSLogger::error(
                "UftFutuMmStrategy[{}] invalid maxDelta: {}, expected (0, 100000000]", id, _config.portfolio.max_delta);
            return false;
        }
        if (_config.risk.max_exposure <= 0) {
            WTSLogger::error(
                "UftFutuMmStrategy[{}] invalid maxExposure: {}, expected > 0", id, _config.risk.max_exposure);
            return false;
        }

        // 报价参数校验
        if (_config.quoting.num_levels == 0 || _config.quoting.num_levels > 10) {
            WTSLogger::error(
                "UftFutuMmStrategy[{}] invalid numLevels: {}, expected [1, 10]", id, _config.quoting.num_levels);
            return false;
        }
        if (_config.quoting.level_step <= 0 || _config.quoting.level_step > 100.0) {
            WTSLogger::error("UftFutuMmStrategy[{}] invalid levelStep: {}, expected (0, 100] (<=0 会破坏价格阶梯, "
                             "内层价格不再优于外层)",
                             id,
                             _config.quoting.level_step);
            return false;
        }
        // 原 obligationLevel 混排已彻底移除 (无 legacy 分支): 旧键只保留上面解析记账, 不再参与模式/档位分发
        if (cfgQuoting && cfgQuoting->has("obligationLevel")) {
            WTSLogger::warn("UftFutuMmStrategy[{}] obligationLevel 已废弃忽略: 报价模式由 quoteMode (A/B1/B2, 缺省B1) 决定", id);
        }
        // useBilateralQuote 旧布尔键已废弃: 保留读取记账, 配 true 仍 fail-closed 并引导改用显式 quoteMode: A
        if (_config.quoting.use_bilateral_quote) {
            WTSLogger::error("UftFutuMmStrategy[{}] useBilateralQuote=true 已废弃 (旧 Path A 已删除): 原生报价请设 useBilateralQuote=false 并显式配置 quoteMode: \"A\"", id);
            return false;
        }
        // Item 3: 与热参 bounds/交叉校验共用 param_spec 单一规格 ([0.5, 20] 与 (0, 100])
        if (!param_spec::inRange(_config.quoting.base_spread, param_spec::BASE_SPREAD)) {
            WTSLogger::error(
                "UftFutuMmStrategy[{}] invalid baseSpread: {}, expected [0.5, 20] (param_spec)", id, _config.quoting.base_spread);
            return false;
        }
        if (!std::isfinite(_config.quoting.base_qty) || _config.quoting.base_qty < 1.0) {
            WTSLogger::error(
                "UftFutuMmStrategy[{}] invalid baseQty: {}, expected >= 1 integer lots", id, _config.quoting.base_qty);
            return false;
        }
        if (std::floor(_config.quoting.base_qty) != _config.quoting.base_qty) {
            WTSLogger::warn("UftFutuMmStrategy[{}] global baseQty={} fractional -> truncated to integer {} lots",
                            id, _config.quoting.base_qty, std::floor(_config.quoting.base_qty));
            _config.quoting.base_qty = std::floor(_config.quoting.base_qty);
        }
        if (!param_spec::inRange(_config.quoting.base_qty, param_spec::BASE_QTY)) {
            WTSLogger::error(
                "UftFutuMmStrategy[{}] invalid baseQty: {}, expected [1, 100] integer (param_spec)", id, _config.quoting.base_qty);
            return false;
        }
        if (_config.quoting.obligation_min_qty <= 0) {
            WTSLogger::error("UftFutuMmStrategy[{}] invalid obligationMinQty: {}, expected > 0",
                             id,
                             _config.quoting.obligation_min_qty);
            return false;
        }
        const QuoteMode qm = _config.quoting.quote_mode;
        if (qm == QuoteMode::B2) {
            // v2.0: B2 主报价单层、手数与 B1 同源, 仅允许单腿独立准入; v2.1 起同样支持可选 scout
            const double q_main = std::max(1.0, std::round(_config.quoting.base_qty));
            WTSLogger::info("UftFutuMmStrategy[{}] quoteMode=B2 单层自由做市 (每腿主手数={:.0f}手, 允许单腿, 无 W_max 成对联考)", id, q_main);
        } else {
            // 未显式配置 obligationMinQty 的极简/省略配置: 阈值默认收敛到不超过单档义务手数, 避免默认值 10 误伤 baseQty=5 配置
            if (!cfgQuoting || !cfgQuoting->has("obligationMinQty"))
                _config.quoting.obligation_min_qty = std::min(_config.quoting.base_qty, _config.quoting.obligation_min_qty);
            // A / B1 义务模式 (显式配了 obligationMinQty 时强校验): 单档义务手数 baseQty 必须能独自满足考核最小深度
            if (_config.quoting.base_qty + 1e-9 < _config.quoting.obligation_min_qty) {
                WTSLogger::error("UftFutuMmStrategy[{}] {} 义务模式要求 baseQty({}) >= obligationMinQty({}): "
                                 "单档满额报单量不得低于考核最小手数",
                                 id, quoteModeName(qm), _config.quoting.base_qty, _config.quoting.obligation_min_qty);
                return false;
            }
            if (!std::isfinite(_config.quoting.obligation_max_spread_ticks) ||
                _config.quoting.obligation_max_spread_ticks < 2.0) {
                WTSLogger::error("UftFutuMmStrategy[{}] {} 义务模式要求 obligationMaxSpreadTicks >= 2 (当前 {}), 以留出内钳滞回空间",
                                 id, quoteModeName(qm), _config.quoting.obligation_max_spread_ticks);
                return false;
            }
        }
        // v2.1: scout 参数校验对 A/B1/B2 统一生效 (默认 scoutEnabled=false 全关闭)
        if (_config.quoting.scout_enabled) {
            if (!std::isfinite(_config.quoting.scout_qty) || _config.quoting.scout_qty < 1.0 ||
                std::floor(_config.quoting.scout_qty) != _config.quoting.scout_qty ||
                _config.quoting.scout_qty > _config.quoting.base_qty) {
                WTSLogger::error("UftFutuMmStrategy[{}] scoutQty={} 非法: 须为整数 [1, baseQty={}]", id, _config.quoting.scout_qty, _config.quoting.base_qty);
                return false;
            }
            if (!std::isfinite(_config.quoting.scout_offset_ticks) || _config.quoting.scout_offset_ticks < 0.0 ||
                !std::isfinite(_config.quoting.scout_move_cancel_ticks) || _config.quoting.scout_move_cancel_ticks <= 0.0 ||
                !std::isfinite(_config.quoting.scout_cancel_budget_ratio) || _config.quoting.scout_cancel_budget_ratio <= 0.0 ||
                _config.quoting.scout_cancel_budget_ratio > 1.0) {
                WTSLogger::error("UftFutuMmStrategy[{}] scout 参数越界 (scoutOffsetTicks>=0, scoutMoveCancelTicks>0, 0<scoutCancelBudgetRatio<=1)", id);
                return false;
            }
        }

        if (_config.quoting.level_qty_multiplier < 0.1 || _config.quoting.level_qty_multiplier > 1.0) {
            WTSLogger::warn("UftFutuMmStrategy[{}] levelQtyMultiplier={} out of typical range [0.1, 1.0]",
                            id,
                            _config.quoting.level_qty_multiplier);
        }

        if (_config.portfolio.hedge_ratio < 0 || _config.portfolio.hedge_ratio > 1.0) {
            WTSLogger::error(
                "UftFutuMmStrategy[{}] invalid hedgeRatio: {}, expected [0, 1]", id, _config.portfolio.hedge_ratio);
            return false;
        }

        // P1优化: Sticky 和价格验证参数校验
        if (_config.quoting.sticky_threshold <= 0 || _config.quoting.sticky_threshold > 10.0) {
            WTSLogger::warn("UftFutuMmStrategy[{}] stickyThreshold={} out of typical range (0, 10]",
                            id,
                            _config.quoting.sticky_threshold);
        }
        if (_config.quoting.max_price_deviation < 0 || _config.quoting.max_price_deviation > 100.0) {
            WTSLogger::warn("UftFutuMmStrategy[{}] maxPriceDeviation={} out of typical range [0, 100]",
                            id,
                            _config.quoting.max_price_deviation);
        }

        // 注意：Alpha 参数校验已移至 coordinator.yaml 加载时
        // 注意：SpreadArbitrage 参数校验已移至 spread_arbitrage.yaml 加载时

        // 流控参数校验
        if (_config.risk.rate_limits.max_orders_per_sec == 0 || _config.risk.rate_limits.max_orders_per_sec > 500) {
            WTSLogger::error("UftFutuMmStrategy[{}] invalid maxOrdersPerSec: {}, expected [1, 500]",
                             id,
                             _config.risk.rate_limits.max_orders_per_sec);
            return false;
        }

        WTSLogger::info("UftFutuMmStrategy[{}] parameter validation passed", id);
    }

    // 注意：业务模块初始化移到 on_init 中，以便从基础数据管理模块获取合约参数

    //------------------------------------------------------------
    // MonitorBridge (原 MonSvr 格式契约，仅供离线工具（FutuConsole 不读）) — 可选, 默认关
    //------------------------------------------------------------
    {
        WTSVariant* cfgMon = cfg->get("monitor");
        if (cfgMon) {
            _config.monitor.enabled = readBool(cfgMon, "enabled", false);
            _config.monitor.flush_interval_ms = readUInt32(cfgMon, "flushIntervalMs", 1000);
        }
    }

    //------------------------------------------------------------
    // FutuUiBridge (FutuConsole 桥) — 默认关, 回测强制关
    //------------------------------------------------------------
    {
        _config.ui.enabled = true; // 默认开启监控桥（回测强制关）；显式 ui.enabled:false 才关单策略桥
        _config.ui.port = 0;       // 未显式配置 ui.port 时默认 0 = OS 分配空闲回环端口（多品种不撞端口）
        WTSVariant* cfgUi = cfg->get("ui");
        if (cfgUi) {

            _config.ui.enabled = readBool(cfgUi, "enabled", true);
            uint32_t p = readUInt32(cfgUi, "port", 0);
            _config.ui.port = static_cast<uint16_t>(p <= 65535 ? p : 0);
            _config.ui.interval_ms = readUInt32(cfgUi, "intervalMs", 1000);
            if (_config.ui.interval_ms < 500) _config.ui.interval_ms = 500;
            if (_config.ui.interval_ms > 5000) _config.ui.interval_ms = 5000;
            _config.ui.token = FutuConfig::readString(cfgUi, "token", "");
        }
    }

    //------------------------------------------------------------
    // 热参内核配置 (params.hotparam)：controlEnabled / restorePersisted / allowRiskHotUpdate / stateDir / controlToken
    //------------------------------------------------------------
    {
        WTSVariant* cfgHp = cfg->get("hotparam");
        if (cfgHp) {
            _config.hotparam.controlEnabled = readBool(cfgHp, "controlEnabled", false);
            _config.hotparam.restorePersisted = readBool(cfgHp, "restorePersisted", true);
            _config.hotparam.allowRiskHotUpdate = readBool(cfgHp, "allowRiskHotUpdate", false);
            _config.hotparam.stateDir = FutuConfig::readString(cfgHp, "stateDir", "generated/param_store");
            if (_config.hotparam.stateDir.empty())
            _config.hotparam.stateDir = "generated/param_store";
            _config.hotparam.controlToken = FutuConfig::readString(cfgHp, "controlToken", "");
        }
    }

    return true;
}

} // namespace futu
