/*!
 * \file FutuHotParamManager.cpp
 * \brief 热更新参数管理器实现 (自 UftFutuMmStrategy 搬移, 逻辑零修改)
 */
#include "FutuHotParamManager.h"
#include "UftFutuMmStrategy.h"
#include "FutuQuoter.h"
#include "SpreadOptimizer.h"
#include "SignalAggregator.h"
#include "StrategyCoordinator.h"
#include "FutuPortfolio.h"
#include "FutuConfigAudit.h"          // F-core P1-4(2026-09-19): 配置读取审计
#include "FutuConfig.h"               // Item 3: param_spec 单一参数规格
#include "../WTSUtils/WTSCfgLoader.h" // F-core P1-4: hotparams.yaml 键集合审计
#include "../Includes/IUftStraCtx.h"
#include "../WTSTools/WTSLogger.h"
#include "../WTSUtils/WTSCfgLoader.h"
#include "../Includes/WTSVariant.hpp"

#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace futu
{

void FutuHotParamManager::registerParams(wtp::IUftStraCtx* ctx,
                                         const FutuMmConfig& _config,
                                         const GLFTParams& glft_defaults,
                                         const SignalAggregatorConfig& sig_defaults,
                                         double alpha_sensitivity,
                                         double contract_max_delta)
{
    // 报价基础参数
    HotParamEntry hot_defaults[] = {
        {"base_spread", _config.quoting.base_spread, nullptr},
        {"base_qty", _config.quoting.base_qty, nullptr},
        {"level_qty_multiplier", _config.quoting.level_qty_multiplier, nullptr},
        {"level_step", _config.quoting.level_step, nullptr},
        {"max_delta", _config.portfolio.max_delta, nullptr},
        {"alpha_sensitivity", alpha_sensitivity, nullptr},
        {"ofi_weight", sig_defaults.ofi_weight, nullptr},
        {"trade_weight", sig_defaults.trade_weight, nullptr},
        {"book_imbalance_weight", sig_defaults.book_imbalance_weight, nullptr},
        {"momentum_weight", sig_defaults.momentum_weight, nullptr},
        {"lead_lag_weight", sig_defaults.lead_lag_weight, nullptr},
        {"strong_threshold", sig_defaults.strong_threshold, nullptr},
        {"confidence_weight_min", glft_defaults.confidence_weight_min, nullptr},
        {"confidence_weight_max", glft_defaults.confidence_weight_max, nullptr},
        {"phi", glft_defaults.phi, nullptr},
        {"max_spread_mult", glft_defaults.max_spread_mult, nullptr},
        {"min_spread_mult", glft_defaults.min_spread_mult, nullptr},
        {"depth_sensitivity", glft_defaults.depth_sensitivity, nullptr},
        {"low_confidence_spread_factor", glft_defaults.low_confidence_spread_factor, nullptr},
        {"sticky_threshold", _config.quoting.sticky_threshold, nullptr},
        {"improve_retreat_ratio", _config.quoting.improve_retreat_ratio, nullptr},
        {"protect_ticks", _config.quoting.protect_ticks, nullptr},
        {"max_price_deviation", _config.quoting.max_price_deviation, nullptr},
        {"contract_max_delta", contract_max_delta, nullptr},
    };
    static_assert(sizeof(hot_defaults) / sizeof(hot_defaults[0]) == HP_COUNT, "hot_defaults size mismatch");

    for (uint32_t i = 0; i < HP_COUNT; i++) {
        _hot_params[i].name = hot_defaults[i].name;
        _hot_params[i].default_val = hot_defaults[i].default_val;
        _hot_params[i].ptr = ctx->sync_param(hot_defaults[i].name, hot_defaults[i].default_val);
    }

    // 注册参数监控（启用热更新检测）
    ctx->commit_param_watcher();
}

void FutuHotParamManager::applyAll(const Targets& t, const char* strategy_id)
{
    //============================================================
    // F-core P1-4 阶段 2(2026-09-19): 热参"注册即应用"覆盖自检
    //   背景: 注册表 (paramNames) 是稳态权威, 但应用点散落在 applyAll 各处;
    //   "注册了却没人应用"会让热更静默失效 (与 hotparams 死键同类缺陷, 只是方向相反)。
    //   做法: 局部 hotVal 包装记账本, 末尾核对每个 HP_* 是否都被取用一次。
    //   开销: 每次 applyAll 一次位掩码 OR (applyAll 仅由 watcher diff/参数更新触发, 极低频)。
    //============================================================
    uint32_t seen_mask = 0;
    auto hotVal = [&](HotParamIndex idx) -> double {
        if (static_cast<uint32_t>(idx) < 32u)
            seen_mask |= (1u << static_cast<uint32_t>(idx));
        return hotValRaw(idx);
    };

    //============================================================
    // 从共享内存读取更新后的参数值，同步到各模块
    //============================================================

    // Item 2: 汇总当前生效的 per-合约热参键快照与静态覆盖表
    std::unordered_map<std::string, std::pair<double, double>> hot_ov;
    for (const auto& sp : _per_hot_slots) {
        if (!sp->present.load(std::memory_order_acquire) || !sp->shmem)
            continue;
        double v = hotparam_load(sp->shmem);
        auto& pr = hot_ov[sp->code];
        if (sp->is_spread) pr.first = v; else pr.second = v;
    }
    std::unordered_map<std::string, std::pair<double, double>> static_ov;
    if (t.per_contract_quotes)
        static_ov = *t.per_contract_quotes;

    // 报价参数 → SpreadOptimizer
    for (auto& [code, optimizer] : *t.spread_opts) {
        if (!optimizer)
            continue;
        GLFTParams p = optimizer->getParams(); // Copy current params
        p.base_spread = resolveQuotingParams(static_ov, code, hot_ov, hotVal(HP_BASE_SPREAD), hotVal(HP_BASE_QTY)).first;
        p.confidence_weight_min = hotVal(HP_CONFIDENCE_WEIGHT_MIN);
        p.confidence_weight_max = hotVal(HP_CONFIDENCE_WEIGHT_MAX);
        p.phi = hotVal(HP_PHI);
        p.max_spread_mult = hotVal(HP_MAX_SPREAD_MULT);
        p.min_spread_mult = hotVal(HP_MIN_SPREAD_MULT);
        p.depth_sensitivity = hotVal(HP_DEPTH_SENSITIVITY);
        p.low_confidence_spread_factor = hotVal(HP_LOW_CONFIDENCE_SPREAD_FACTOR);
        optimizer->updateParams(p); // Thread-safe update (replaces const_cast)
    }

    // 报价数量参数 → FutuQuoter
    t.config->quoting.base_spread = hotVal(HP_BASE_SPREAD);
    t.config->quoting.base_qty = hotVal(HP_BASE_QTY);
    t.config->quoting.level_qty_multiplier = hotVal(HP_LEVEL_QTY_MULTIPLIER);
    t.config->quoting.level_step = hotVal(HP_LEVEL_STEP);

    for (auto& [code, quoter] : *t.quoters) {
        if (!quoter)
            continue;
        auto pq = resolveQuotingParams(static_ov, code, hot_ov, hotVal(HP_BASE_SPREAD), hotVal(HP_BASE_QTY));
        quoter->updateQuotingParams(pq.first,
                                    pq.second,
                                    t.config->quoting.level_qty_multiplier,
                                    t.config->quoting.level_step);
    }

    // Item 8: 每次应用 (启动首次与热更新) 打印每合约最终生效 baseSpread/baseQty 与精确来源
    for (const auto& kv : *t.quoters) {
        if (!kv.second) continue;
        const std::string& code = kv.first;
        auto it = hot_ov.find(code);
        bool hot_bs = (it != hot_ov.end() && it->second.first > 0);
        bool hot_bq = (it != hot_ov.end() && it->second.second > 0);
        auto st_it = static_ov.find(code);
        bool st_bs = (st_it != static_ov.end() && st_it->second.first > 0);
        bool st_bq = (st_it != static_ov.end() && st_it->second.second > 0);
        const char* src_bs = hot_bs ? "contract-hotparam" : (st_bs ? "contract-config" : (_global_hot_in_file_bs.load(std::memory_order_acquire) ? "global-hotparam" : "global-config"));
        const char* src_bq = hot_bq ? "contract-hotparam" : (st_bq ? "contract-config" : (_global_hot_in_file_bq.load(std::memory_order_acquire) ? "global-hotparam" : "global-config"));
        WTSLogger::info("FutuHotParam[{}] Effective {}: baseSpread={}({}) baseQty={}({})",
                        strategy_id ? strategy_id : "", code,
                        kv.second->config().base_spread, src_bs,
                        kv.second->config().base_qty, src_bq);
    }

    // Alpha权重 → SignalAggregator
    SignalAggregatorConfig sig_weights;
    sig_weights.ofi_weight = hotVal(HP_OFI_WEIGHT);
    sig_weights.trade_weight = hotVal(HP_TRADE_WEIGHT);
    sig_weights.book_imbalance_weight = hotVal(HP_BOOK_IMBALANCE_WEIGHT);
    sig_weights.momentum_weight = hotVal(HP_MOMENTUM_WEIGHT);
    sig_weights.lead_lag_weight = hotVal(HP_LEAD_LAG_WEIGHT);
    sig_weights.strong_threshold = hotVal(HP_STRONG_THRESHOLD);

    for (auto& [code, aggregator] : *t.aggregators) {
        if (aggregator)
            aggregator->updateWeights(sig_weights);
    }

    // Alpha灵敏度 → Coordinator
    if (t.coordinator) {
        t.coordinator->setAlphaSensitivity(hotVal(HP_ALPHA_SENSITIVITY));
    }

    // Delta软指标 → Portfolio
    if (t.portfolio) {
        PortfolioParams pp = t.portfolio->getParams(); // 拷贝
        pp.portfolio_max_delta = hotVal(HP_MAX_DELTA);
        t.portfolio->setParams(pp); // 通过非const方法写回
        // B2: 单合约 delta 软限热更新 (应用于全部合约; 差异化配置需重启)
        t.portfolio->setContractMaxDelta(hotVal(HP_CONTRACT_MAX_DELTA));
    }
    // 同步到 Coordinator (软风控 WIDEN_SPREAD 的 portfolio delta util 基准)
    if (t.coordinator) {
        t.coordinator->setPortfolioMaxDelta(hotVal(HP_MAX_DELTA));
    }

    // 报价粘性/保护参数 → FutuQuoter
    double new_sticky_threshold = hotVal(HP_STICKY_THRESHOLD);
    double new_improve_retreat_ratio = hotVal(HP_IMPROVE_RETREAT_RATIO);
    double new_protect_ticks = hotVal(HP_PROTECT_TICKS);
    double new_max_price_deviation = hotVal(HP_MAX_PRICE_DEVIATION);

    t.config->quoting.sticky_threshold = new_sticky_threshold;
    t.config->quoting.improve_retreat_ratio = new_improve_retreat_ratio;
    t.config->quoting.protect_ticks = new_protect_ticks;
    t.config->quoting.max_price_deviation = new_max_price_deviation;

    for (auto& [code, quoter] : *t.quoters) {
        if (!quoter)
            continue;
        quoter->updateStickyParams(new_sticky_threshold, new_improve_retreat_ratio);
        quoter->updateProtectionParams(t.config->quoting.price_protection, new_protect_ticks);
        quoter->updateMaxPriceDeviation(new_max_price_deviation);
    }

    //==========================================================================
    // 加固(2026-08-24): 交叉复查 (warn 级, 不阻断)。热参单键边界表只防单键越界,
    // 参数间关系(权重和/深度预估/软限vs硬顶/GLFT区间)此前仅在启动期校验一次,
    // 热更路径零复查。applyAll 触发频率极低(watcher diff 变更/on_params_updated),
    // portfolio 快照拷贝开销可接受。
    //==========================================================================
    {
        HotCrossCheckInput cc{};
        cc.ofi_weight = hotVal(HP_OFI_WEIGHT);
        cc.trade_weight = hotVal(HP_TRADE_WEIGHT);
        cc.book_imbalance_weight = hotVal(HP_BOOK_IMBALANCE_WEIGHT);
        cc.momentum_weight = hotVal(HP_MOMENTUM_WEIGHT);
        cc.lead_lag_weight = hotVal(HP_LEAD_LAG_WEIGHT);
        cc.base_qty = hotVal(HP_BASE_QTY);
        cc.level_qty_multiplier = hotVal(HP_LEVEL_QTY_MULTIPLIER);
        cc.num_levels = t.config->quoting.num_levels;
        cc.obligation_level = t.config->quoting.obligation_level;
        cc.scout_qty = t.config->quoting.scout_qty;
        cc.obligation_min_qty = t.config->quoting.obligation_min_qty;
        cc.portfolio_max_delta = hotVal(HP_MAX_DELTA);
        cc.contract_max_delta = hotVal(HP_CONTRACT_MAX_DELTA);
        cc.max_spread_mult = hotVal(HP_MAX_SPREAD_MULT);
        cc.min_spread_mult = hotVal(HP_MIN_SPREAD_MULT);
        cc.confidence_weight_min = hotVal(HP_CONFIDENCE_WEIGHT_MIN);
        cc.confidence_weight_max = hotVal(HP_CONFIDENCE_WEIGHT_MAX);

        std::vector<double> max_positions;
        if (t.portfolio) {
            for (const auto& cs : t.portfolio->getAllContractsSnapshot()) {
                if (cs.max_position > 0)
                    max_positions.push_back(cs.max_position);
            }
            cc.contract_max_positions = &max_positions;
        }

        for (const auto& msg : crossCheckIssues(cc))
            WTSLogger::warn("UftFutuMmStrategy[{}] [HOTPARAM-CHECK] {}", strategy_id, msg);
    }

    // F-core P1-4 阶段 2: 覆盖自检收尾 (未取用的已注册参数 = 热更静默失效, error 级暴露)
    //   必须放在 applyAll 最末 —— 本函数后段(粘性/保护参数、交叉复查)仍会取用热参。
    {
        static const char* const* names = paramNames();
        for (uint32_t i = 0; i < HP_COUNT; ++i) {
            if (seen_mask & (1u << i))
                continue;
            WTSLogger::error("[HOTPARAM] param '{}' (idx={}) registered but NEVER applied in applyAll "
                             "-- 热更对该参数静默失效, 请补应用点或从注册表移除",
                             names[i],
                             i);
        }
    }
}

void FutuHotParamManager::registerPerContractHotParams(wtp::IUftStraCtx* ctx, const std::vector<ContractInfo>& contract_infos)
{
    if (!ctx)
        return;
    _per_hot_slots.clear();
    for (const auto& ci : contract_infos) {
        const double def_bs = ci.base_spread > 0 ? ci.base_spread : 0.0;
        const double def_bq = ci.base_qty > 0 ? ci.base_qty : 0.0;
        {
            std::unique_ptr<PerContractHotSlot> slot = std::unique_ptr<PerContractHotSlot>(new PerContractHotSlot());
            slot->code = ci.code;
            slot->is_spread = true;
            slot->key = "base_spread." + ci.code;
            slot->shmem = ctx->sync_param(slot->key.c_str(), def_bs > 0 ? def_bs : 0.0);
            slot->present.store(false, std::memory_order_release);
            _per_hot_slots.push_back(std::move(slot));
        }
        {
            std::unique_ptr<PerContractHotSlot> slot = std::unique_ptr<PerContractHotSlot>(new PerContractHotSlot());
            slot->code = ci.code;
            slot->is_spread = false;
            slot->key = "base_qty." + ci.code;
            slot->shmem = ctx->sync_param(slot->key.c_str(), def_bq > 0 ? def_bq : 0.0);
            slot->present.store(false, std::memory_order_release);
            _per_hot_slots.push_back(std::move(slot));
        }
    }
    WTSLogger::info("FutuHotParamManager: registered {} per-contract hot slots (keys base_spread.<code> / base_qty.<code>)",
                    _per_hot_slots.size());
}

std::unordered_map<std::string, std::pair<double, double>> FutuHotParamManager::getActivePerContractHot() const
{
    std::unordered_map<std::string, std::pair<double, double>> out;
    for (const auto& sp : _per_hot_slots) {
        if (!sp->present.load(std::memory_order_acquire) || !sp->shmem)
            continue;
        double v = hotparam_load(sp->shmem);
        auto& pr = out[sp->code];
        if (sp->is_spread) pr.first = v; else pr.second = v;
    }
    return out;
}

void FutuHotParamManager::getQuotingSourceTagsBatch(
    const std::vector<std::string>& codes,
    const std::unordered_map<std::string, std::pair<double, double>>& static_ov,
    std::vector<std::pair<const char*, const char*>>& outTags) const
{
    outTags.clear();
    outTags.reserve(codes.size());
    auto hot = getActivePerContractHot(); // 每次发布只取一次快照，避免每合约每字段重复构 map
    const bool gbs = _global_hot_in_file_bs.load(std::memory_order_acquire);
    const bool gbq = _global_hot_in_file_bq.load(std::memory_order_acquire);
    for (const auto& code : codes)
    {
        const char* sbs = gbs ? "global-hotparam" : "global-config";
        const char* sbq = gbq ? "global-hotparam" : "global-config";
        auto hit = hot.find(code);
        auto sit = static_ov.find(code);
        bool hot_bs = (hit != hot.end() && hit->second.first > 0);
        bool hot_bq = (hit != hot.end() && hit->second.second > 0);
        bool st_bs = (sit != static_ov.end() && sit->second.first > 0);
        bool st_bq = (sit != static_ov.end() && sit->second.second > 0);
        if (hot_bs) sbs = "contract-hotparam"; else if (st_bs) sbs = "contract-config";
        if (hot_bq) sbq = "contract-hotparam"; else if (st_bq) sbq = "contract-config";
        outTags.emplace_back(sbs, sbq);
    }
}

std::string FutuHotParamManager::getQuotingSourceTag(
    const std::string& code, bool is_spread,
    const std::unordered_map<std::string, std::pair<double, double>>& static_ov) const
{
    auto hot = getActivePerContractHot();
    auto hit = hot.find(code);
    if (hit != hot.end() && (is_spread ? hit->second.first : hit->second.second) > 0)
        return "contract-hotparam";
    auto sit = static_ov.find(code);
    if (sit != static_ov.end() && (is_spread ? sit->second.first : sit->second.second) > 0)
        return "contract-config";
    bool in_file = is_spread ? _global_hot_in_file_bs.load(std::memory_order_acquire)
                             : _global_hot_in_file_bq.load(std::memory_order_acquire);
    return in_file ? "global-hotparam" : "global-config";
}


} // namespace futu

namespace futu
{

int32_t FutuHotParamManager::syncFromFile(const char* filepath)
{
    std::vector<std::pair<uint32_t, double>> parsed;
    std::vector<std::pair<size_t, double>> dyn_parsed;
    bool hbs = false, hbq = false;
    if (!parseHotParamFile(filepath, parsed, &_per_hot_slots, &dyn_parsed, &hbs, &hbq))
        return -1;

    uint32_t updated = 0;
    for (const auto& kv : parsed)
    {
        double* ptr = _hot_params[kv.first].ptr;
        if (!ptr)
            continue;
        // 值比对: 无变化不写不计数 (mtime 秒粒度导致的重复 sync / 同秒二次修改
        // 天然去重, watcher 每轮全量 parse+diff 也因此零写入)
        // 12-06 U3.4: 8B 原子读写 (tick 线程 hotValRaw 并发读, plain double UB 消除)
        const double cur = hotparam_load(ptr);
        if (cur != kv.second)
        {
            WTSLogger::info("FutuHotParamManager: hot param '{}' {} -> {}",
                            _hot_params[kv.first].name,
                            cur,
                            kv.second);
            hotparam_store(ptr, kv.second);
            updated++;
        }
    }

    _global_hot_in_file_bs.store(hbs, std::memory_order_release);
    _global_hot_in_file_bq.store(hbq, std::memory_order_release);

    // Item 2: per-合约热参键同步 —— 文件内存在且合法则更新值并置 present=true;
    // 文件中移除则 present=false (回退 per-合约静态/全局热参), 值或存在性变化均触发 apply
    bool dyn_dirty = false;
    if (!_per_hot_slots.empty()) {
        std::vector<bool> valid_flags(_per_hot_slots.size(), false);
        for (const auto& kv : dyn_parsed) {
            size_t idx = kv.first;
            if (idx >= _per_hot_slots.size()) continue;
            valid_flags[idx] = true;
            PerContractHotSlot* slot = _per_hot_slots[idx].get();
            const double cur = hotparam_load(slot->shmem);
            if (cur != kv.second) {
                WTSLogger::info("FutuHotParamManager: hot param '{}' {} -> {}", slot->key, cur, kv.second);
                hotparam_store(slot->shmem, kv.second);
                dyn_dirty = true;
            }
        }
        for (size_t i = 0; i < _per_hot_slots.size(); i++) {
            PerContractHotSlot* slot = _per_hot_slots[i].get();
            bool old_present = slot->present.load(std::memory_order_acquire);
            if (old_present != valid_flags[i]) {
                slot->present.store(valid_flags[i], std::memory_order_release);
                dyn_dirty = true;
            }
        }
    }

    // V8-P0-1: 只置脏标志, applyAll 由 on_tick 在 _cb_mtx 内执行
    if (updated > 0 || dyn_dirty)
        _pending_apply.store(true, std::memory_order_release);

    return static_cast<int32_t>(updated);
}

bool FutuHotParamManager::parseHotParamFile(const char* filepath, std::vector<std::pair<uint32_t, double>>& out,
                                            const std::vector<std::unique_ptr<PerContractHotSlot>>* slots,
                                            std::vector<std::pair<size_t, double>>* dyn_out,
                                            bool* has_bs, bool* has_bq)
{
    out.clear();
    if (dyn_out) dyn_out->clear();
    WTSVariant* cfg = WTSCfgLoader::load_from_file(filepath);
    if (!cfg)
    {
        WTSLogger::error("FutuHotParamManager: failed to load {}", filepath);
        return false;
    }

    // V8-P0-1: 24 参数边界表(R10/R14 后) -- 越界/NaN 拒收 (此前 "abc"->0.0、负值照单全收)
    // V10-R10: toxicity_spread_factor 移除 (毒性加宽链路删除)
    // 加固(2026-08-24): 收紧至与 FutuConfigLoader error 级 / FutuConfigValidator 同口径 --
    //   此前 base_spread{0,1000}/base_qty{0,1e5}/level_step{0,1000}/max_delta{0,1e6} 均宽于
    //   loader 拒启范围, protect_ticks/sticky_threshold 允许 0 (静默关软保护/churn 风暴)。
    //   原则: loader error 级 -> 热路径拒收; warn 口径保持宽松, 交给 applyAll 后交叉复查。
    struct Bounds
    {
        double lo;
        double hi;
    };
    static const Bounds bounds[HP_COUNT] = {
        /* base_spread */ {param_spec::BASE_SPREAD.min_val, param_spec::BASE_SPREAD.max_val}, // param_spec 单一来源 (Item 3)
        /* base_qty */ {param_spec::BASE_QTY.min_val, param_spec::BASE_QTY.max_val},           // param_spec 单一来源
        /* level_qty_multiplier */ {0.0, 1000.0}, // 宽松: loader warn [0.1,1.0] 走交叉复查
        /* level_step */ {1e-6, 100.0},         // loader error (0,100]
        /* max_delta */ {1e-6, 1e8},            // loader error (0,1e8]; 0=静默关组合 skew+WIDEN 分母
        /* alpha_sensitivity */ {0.0, 1000.0},
        /* ofi_weight */ {0.0, 10.0},           // 和≈1.0 由交叉复查 warn
        /* trade_weight */ {0.0, 10.0},
        /* book_imbalance_weight */ {0.0, 10.0},
        /* momentum_weight */ {0.0, 10.0},
        /* lead_lag_weight */ {0.0, 10.0},
        /* strong_threshold */ {0.0, 1.0},
        /* confidence_weight_min */ {0.0, 1.0},
        /* confidence_weight_max */ {0.0, 1.0},
        /* phi */ {0.01, 2.0},                  // validator checkRange [0.01,2] (原上界 1.0 过紧)
        /* max_spread_mult */ {0.0, 100.0},
        /* min_spread_mult */ {0.0, 100.0},
        /* depth_sensitivity */ {0.0, 1000.0},
        /* low_confidence_spread_factor */ {0.0, 100.0},
        /* sticky_threshold */ {0.01, 10.0},    // loader warn (0,10]; 0=每 tick 重挂 churn 风暴防呆
        /* improve_retreat_ratio */ {0.0, 1000.0},
        /* protect_ticks */ {0.5, 10000.0},     // <半 tick 无意义; 0=静默关价格软保护(关闭走 price_protection 开关)
        /* max_price_deviation */ {0.0, 1000000.0},
        /* contract_max_delta */ {1e-6, 1e8},   // B2: 同 max_delta 口径 (loader error (0,1e8]; 0=静默关单合约 skew/义务/穿越)
    };
    static_assert(sizeof(bounds) / sizeof(bounds[0]) == HP_COUNT, "bounds table size mismatch");

    auto parseNumeric = [](const char* raw, double& val) -> bool {
        if (!raw || !*raw) return false;
        char* end = nullptr;
        errno = 0;
        double v = std::strtod(raw, &end);
        if (end != raw && *end == '\0' && errno != ERANGE) { val = v; return true; }
        return false;
    };
    auto inBounds = [](double val, const Bounds& b) -> bool { return (val >= b.lo && val <= b.hi); };

    const char* const* names = paramNames();
    for (uint32_t i = 0; i < HP_COUNT; i++)
    {
        const char* key = names[i];
        if (!cfg->has(key))
            continue;
        double val = 0;
        if (!parseNumeric(cfg->getCString(key), val)) {
            WTSLogger::warn("FutuHotParamManager: '{}' non-numeric value, skipped", key);
            continue;
        }
        const Bounds& b = bounds[i];
        if (!inBounds(val, b)) {
            WTSLogger::warn("FutuHotParamManager: '{}'={} out of range [{},{}], skipped", key, val, b.lo, b.hi);
            continue;
        }
        out.emplace_back(i, val);
    }
    if (has_bs) *has_bs = cfg->has(names[HP_BASE_SPREAD]);
    if (has_bq) *has_bq = cfg->has(names[HP_BASE_QTY]);

    // Item 2: per-合约热参键 (base_spread.<code> / base_qty.<code>) —— 与固定键同一精度与边界校验
    if (dyn_out && slots && !slots->empty()) {
        for (size_t idx = 0; idx < slots->size(); idx++) {
            const PerContractHotSlot* slot = (*slots)[idx].get();
            if (!cfg->has(slot->key.c_str()))
                continue;
            double val = 0;
            if (!parseNumeric(cfg->getCString(slot->key.c_str()), val)) {
                WTSLogger::warn("FutuHotParamManager: '{}' non-numeric value, skipped", slot->key);
                continue;
            }
            const Bounds b = slot->is_spread
                ? Bounds{param_spec::BASE_SPREAD.min_val, param_spec::BASE_SPREAD.max_val}
                : Bounds{param_spec::BASE_QTY.min_val, param_spec::BASE_QTY.max_val};
            if (!inBounds(val, b)) {
                WTSLogger::warn("FutuHotParamManager: '{}'={} out of range [{},{}], skipped", slot->key, val, b.lo, b.hi);
                continue;
            }
            dyn_out->emplace_back(idx, val);
        }
    }

    cfg->release();
    return true;
}

} // namespace futu

namespace futu
{

//==========================================================================
// 加固 (2026-08-24): 交叉复查 + 启动漂移摘要
//==========================================================================

std::vector<std::string> FutuHotParamManager::crossCheckIssues(const HotCrossCheckInput& in)
{
    std::vector<std::string> issues;
    char buf[256];

    // 1. 五路权重和 (validateSignalWeights 口径: 偏离 1.0 超 ±0.1)
    const double wsum = in.ofi_weight + in.trade_weight + in.book_imbalance_weight +
                        in.momentum_weight + in.lead_lag_weight;
    if (!(wsum >= 0.9 && wsum <= 1.1))
    {
        snprintf(buf, sizeof(buf), "signal weights sum to %.3f, expected ~1.0 (alpha 刻度与一致性口径偏移)", wsum);
        issues.emplace_back(buf);
    }

    // 2. 全侧满挂总深度 (与 FutuConfigLoader 同公式): base_qty/level_qty_multiplier 可热变,
    //    层数结构不变但深度可能跌破义务阈值
    double full_side_depth = 0;
    for (uint32_t l = 0; l < in.num_levels; ++l) {
        if (l < in.obligation_level) {
            full_side_depth += in.scout_qty;
        } else if (l == in.obligation_level) {
            full_side_depth += in.base_qty;
        } else {
            double qty = in.base_qty;
            for (uint32_t k = 0; k < l; ++k)
                qty *= in.level_qty_multiplier;
            if (qty < 1.0)
                qty = 1.0;
            full_side_depth += qty;
        }
    }
    if (full_side_depth + 1e-9 < in.obligation_min_qty) {
        snprintf(buf,
                 sizeof(buf),
                 "full-side depth %.2f < obligationMinQty %.2f: 当前挂单结构可能无法满足交易所总深度义务",
                 full_side_depth,
                 in.obligation_min_qty);
        issues.emplace_back(buf);
    }

    // 3. 组合软限 vs 合约硬顶 (2026-08-19 delta/position 语义边界口径)
    if (in.contract_max_positions) {
        for (size_t i = 0; i < in.contract_max_positions->size(); ++i) {
            const double mp = (*in.contract_max_positions)[i];
            if (mp > 0 && in.portfolio_max_delta > mp) {
                snprintf(buf,
                         sizeof(buf),
                         "portfolio_max_delta(%.0f) > contract maxPosition(%.0f): 策略软限高于风控硬顶, "
                         "调节到达前即被硬停",
                         in.portfolio_max_delta,
                         mp);
                issues.emplace_back(buf);
                break; // 同一问题一次告警即可
            }
        }
    }

    // 3b. 单合约软限 vs 硬顶 (B2 热参数; 同 3 的语义边界口径)
    if (in.contract_max_positions) {
        for (size_t i = 0; i < in.contract_max_positions->size(); ++i) {
            const double mp = (*in.contract_max_positions)[i];
            if (mp > 0 && in.contract_max_delta > mp) {
                snprintf(buf,
                         sizeof(buf),
                         "contract_max_delta(%.0f) > contract maxPosition(%.0f): 单合约软限高于风控硬顶, "
                         "调节到达前即被硬停",
                         in.contract_max_delta,
                         mp);
                issues.emplace_back(buf);
                break;
            }
        }
    }

    // 4. GLFT spread clamp 区间倒置
    if (in.min_spread_mult > in.max_spread_mult) {
        snprintf(buf,
                 sizeof(buf),
                 "min_spread_mult(%.2f) > max_spread_mult(%.2f): GLFT spread clamp 区间倒置",
                 in.min_spread_mult,
                 in.max_spread_mult);
        issues.emplace_back(buf);
    }

    // 5. 公允价置信度权重插值反向
    if (in.confidence_weight_min > in.confidence_weight_max) {
        snprintf(buf,
                 sizeof(buf),
                 "confidence_weight_min(%.2f) > confidence_weight_max(%.2f): 公允价置信度权重插值反向",
                 in.confidence_weight_min,
                 in.confidence_weight_max);
        issues.emplace_back(buf);
    }

    return issues;
}

int32_t FutuHotParamManager::collectDriftLines(
    const char* filepath, const double* default_vals, std::vector<std::string>& out_lines)
{
    out_lines.clear();
    std::vector<std::pair<uint32_t, double>> parsed;
    if (!parseHotParamFile(filepath, parsed))
        return -1;

    const char* const* names = paramNames();
    uint32_t drifted = 0;
    for (const auto& kv : parsed) {
        if (kv.first >= HP_COUNT)
            continue;
        // 与 syncFromFile 值比对同精度口径: 完全相等视为无漂移
        if (default_vals[kv.first] == kv.second)
            continue;
        char buf[256];
        snprintf(buf, sizeof(buf), "'%s' config_default=%.4f hotparams=%.4f", names[kv.first], default_vals[kv.first], kv.second);
        out_lines.emplace_back(buf);
        drifted++;
    }
    return static_cast<int32_t>(drifted);
}

void FutuHotParamManager::logDriftSummary(const char* filepath, const char* strategy_id) const
{
    double defaults[HP_COUNT];
    for (uint32_t i = 0; i < HP_COUNT; i++)
        defaults[i] = _hot_params[i].default_val;

    // F-core P1-4(2026-09-19): hotparams.yaml 读取审计 —— 复用既有 drift 检测之上,
    //   额外识别"文件里写了但未注册"的键 (注册表 paramNames() 为权威读取集合)。
    //   复用既有 [HOTPARAM-DRIFT] 机制, 不重建漂移检测。
    if (wtp::WTSVariant* hp_root = WTSCfgLoader::load_from_file(filepath))
    {
        auto& audit = ConfigAudit::instance();
        // 19.36: 源名用实际文件路径 —— 双策略时 hotparams_ao/ec.yaml 审计分源不互 merge
        audit.beginSource(filepath, hp_root);
        const char* const* names = paramNames();
        for (uint32_t i = 0; i < HP_COUNT; ++i)
            audit.noteReadPath(filepath, names[i]);
        for (const auto& sp : _per_hot_slots) {
            // Item 2: 仅文件内存在的键记已读 —— 未配置的可选 per-合约键不应产生 READ-MISSING
            if (hp_root->has(sp->key.c_str()))
                audit.noteReadPath(filepath, sp->key);
        }
        hp_root->release();
    }

    std::vector<std::string> lines;
    const int32_t n = collectDriftLines(filepath, defaults, lines);
    if (n < 0) {
        WTSLogger::info("UftFutuMmStrategy[{}] hot params drift check: '{}' not loadable, hot params keep config/coordinator values",
                        strategy_id,
                        filepath);
        return;
    }
    if (n == 0) {
        WTSLogger::info("UftFutuMmStrategy[{}] hot params drift check passed (0/{} drifted from config/coordinator)",
                        strategy_id,
                        static_cast<uint32_t>(HP_COUNT));
        return;
    }
    for (const auto& line : lines)
        WTSLogger::warn("UftFutuMmStrategy[{}] [HOTPARAM-DRIFT] {}", strategy_id, line);
    WTSLogger::warn("UftFutuMmStrategy[{}] {} hot param(s) differ from config/coordinator -- hot file wins on live after first sync "
                    "(回测不加载热参, 差异键=回测/实盘行为分叉点)",
                    strategy_id,
                    n);
}

} // namespace futu
