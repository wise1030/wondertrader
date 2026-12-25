/*!
 * \file FutuHotParamManager.cpp
 * \brief 期货做市热参数管理器（UI 命令内核 + JSON 快照持久化实现）
 *
 * 说明：原 hotparams.yaml watcher / sync_param 共享内存 / yaml 热参解析已全部移除。
 * 仅保留纯静态 crossCheckIssues 交叉校验、四层优先级纯函数与 live 内核。
 */
#include "FutuHotParamManager.h"
#include "FutuHotParamLive.h"
#include "UftFutuMmStrategy.h"
#include "FutuQuoter.h"
#include "SpreadOptimizer.h"
#include "SignalAggregator.h"
#include "StrategyCoordinator.h"
#include "FutuPortfolio.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

#include "../WTSTools/WTSLogger.h"

namespace futu
{

struct FutuHotParamManager::LiveData
{
    bool is_backtest = false;
    bool allow_risk = false;
    uint64_t version = 1;
    HotLiveState cur;
    HotLiveState prev;
    bool has_prev = false;
    bool last_was_undo = false; // 上一批是否为 undo（供 UI 显示 Undo/Redo 按钮）
    double base_defaults[HP_COUNT]{};

    std::string sid;
    std::string state_dir;
    std::string state_path;
    std::string audit_path;
    std::string history_dir;
    char last_actor[64] = {};
    char last_reason[256] = {};

    std::vector<std::string> codes;
    std::unordered_map<std::string, std::pair<double, double>> static_ov;
    std::map<std::string, double> static_contract_max_delta; // 当前实例生效的静态 per-contract maxDelta 表（合约 infos 默认 + setStaticContractMaxDelta 覆盖）

    FutuHotParamManager::Targets targets{};
    FutuHotParamManager::HotCrossCheckInput cc_tmpl{};
    std::vector<double> cc_max_positions;

    std::atomic<double> last_apply_us{0.0};
    std::atomic<double> max_apply_us{0.0};
    std::atomic<uint64_t> persisted_version{0};

    // 后台写盘线程状态
    std::thread thread;
    std::mutex mtx;
    std::condition_variable cv;
    std::deque<HotPersistJob> queue;
    bool stop = false;
    bool started = false;
    std::string last_good_snap;
};

namespace
{

constexpr size_t kLiveQueueCap = 512;

uint64_t liveWallMsNow()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
}

void copyBounded(char* dst, size_t cap, const char* src)
{
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = std::strlen(src);
    if (n >= cap) n = cap - 1;
    std::memcpy(dst, src, n);
    dst[n] = '\0';
}

uint64_t maxHistoryVersionOnDisk(const std::string& dir)
{
    std::error_code ec;
    if (dir.empty() || !std::filesystem::exists(dir, ec)) return 0;
    uint64_t best = 0;
    for (const auto& de : std::filesystem::directory_iterator(dir, ec))
    {
        if (ec) break;
        const std::string fn = de.path().filename().string();
        if (fn.size() < 8 || fn.compare(0, 2, "v_") != 0 || fn.compare(fn.size() - 5, 5, ".json") != 0)
            continue;
        const std::string num = fn.substr(2, fn.size() - 7);
        if (num.empty() || num.find_first_not_of("0123456789") != std::string::npos) continue;
        const uint64_t v = static_cast<uint64_t>(std::strtoull(num.c_str(), nullptr, 10));
        if (v > best) best = v;
    }
    return best;
}

std::string sanitizeSidForFile(const std::string& sid)
{
    std::string out;
    out.reserve(sid.size());
    for (char c : sid)
        out.push_back((std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-') ? c : '_');
    return out.empty() ? std::string("default") : out;
}


void rotateAuditFileIfNeeded(const std::string& path)
{
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return;
    const auto sz = std::filesystem::file_size(path, ec);
    if (ec || sz < 10ULL * 1024ULL * 1024ULL) return;
    std::filesystem::remove(path + ".5", ec);
    for (int i = 4; i >= 1; --i)
    {
        std::filesystem::rename(path + "." + std::to_string(i), path + "." + std::to_string(i + 1), ec);
        ec.clear();
    }
    std::filesystem::rename(path, path + ".1", ec);
}

void pruneHistoryDir(const std::string& dir, size_t keep)
{
    std::error_code ec;
    std::vector<std::pair<uint64_t, std::string>> items;
    for (const auto& de : std::filesystem::directory_iterator(dir, ec))
    {
        if (ec) break;
        const std::string fn = de.path().filename().string();
        if (fn.size() < 8 || fn.compare(0, 2, "v_") != 0 || fn.compare(fn.size() - 5, 5, ".json") != 0)
            continue;
        const std::string num = fn.substr(2, fn.size() - 7);
        if (num.empty() || num.find_first_not_of("0123456789") != std::string::npos) continue;
        items.emplace_back(static_cast<uint64_t>(std::strtoull(num.c_str(), nullptr, 10)), de.path().string());
    }
    if (items.size() <= keep) return;
    std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    const size_t drop = items.size() - keep;
    for (size_t i = 0; i < drop; ++i)
    {
        std::filesystem::remove(items[i].second, ec);
        ec.clear();
    }
}

bool nearEq(double a, double b)
{
    if (!std::isfinite(a) || !std::isfinite(b)) return false;
    return std::fabs(a - b) <= 1e-9;
}

std::string verifyLiveOnComponents(const FutuHotParamManager::Targets& t,
                                   const HotLiveState& st,
                                   const std::vector<std::string>& codes,
                                   const std::unordered_map<std::string, std::pair<double, double>>& static_ov,
                                   const std::map<std::string, double>& static_cmd)
{
    char b[192];
    if (!t.config)
        return "targets.config is null";

    if (t.config->quoting.base_spread != st.vals[HP_BASE_SPREAD] ||
        t.config->quoting.base_qty != st.vals[HP_BASE_QTY] ||
        t.config->quoting.level_qty_multiplier != st.vals[HP_LEVEL_QTY_MULTIPLIER] ||
        t.config->quoting.level_step != st.vals[HP_LEVEL_STEP] ||
        t.config->quoting.sticky_threshold != st.vals[HP_STICKY_THRESHOLD] ||
        t.config->quoting.improve_retreat_ratio != st.vals[HP_IMPROVE_RETREAT_RATIO] ||
        t.config->quoting.protect_ticks != st.vals[HP_PROTECT_TICKS] ||
        t.config->quoting.max_price_deviation != st.vals[HP_MAX_PRICE_DEVIATION])
    {
        return "FutuMmConfig.quoting master fields mismatch after flush";
    }

    if (t.spread_opts)
    {
        for (const auto& kv : *t.spread_opts)
        {
            if (!kv.second) continue;
            const int32_t ci = findHotCodeIndex(codes, kv.first);
            const double exp_bs = effectivePcSpread(st, ci, kv.first, static_ov);
            GLFTParams p = kv.second->getParams();
            if (!nearEq(p.base_spread, exp_bs) ||
                !nearEq(p.portfolio_max_delta, st.vals[HP_MAX_DELTA]) ||
                !nearEq(p.confidence_weight_min, st.vals[HP_CONFIDENCE_WEIGHT_MIN]) ||
                !nearEq(p.confidence_weight_max, st.vals[HP_CONFIDENCE_WEIGHT_MAX]) ||
                !nearEq(p.phi, st.vals[HP_PHI]) ||
                !nearEq(p.max_spread_mult, st.vals[HP_MAX_SPREAD_MULT]) ||
                !nearEq(p.min_spread_mult, st.vals[HP_MIN_SPREAD_MULT]) ||
                !nearEq(p.depth_sensitivity, st.vals[HP_DEPTH_SENSITIVITY]) ||
                !nearEq(p.low_confidence_spread_factor, st.vals[HP_LOW_CONFIDENCE_SPREAD_FACTOR]))
            {
                std::snprintf(b, sizeof(b), "SpreadOptimizer[%s] params readback mismatch", kv.first.c_str());
                return b;
            }
        }
    }

    if (t.quoters)
    {
        for (const auto& kv : *t.quoters)
        {
            if (!kv.second) continue;
            const int32_t ci = findHotCodeIndex(codes, kv.first);
            const double exp_bs = effectivePcSpread(st, ci, kv.first, static_ov);
            const double exp_bq = effectivePcQty(st, ci, kv.first, static_ov);
            const QuoterConfig& q = kv.second->config();
            if (!nearEq(q.base_spread, exp_bs) || !nearEq(q.base_qty, exp_bq) ||
                !nearEq(q.level_qty_multiplier, st.vals[HP_LEVEL_QTY_MULTIPLIER]) ||
                !nearEq(q.level_step, st.vals[HP_LEVEL_STEP]) ||
                !nearEq(q.sticky_threshold, st.vals[HP_STICKY_THRESHOLD]) ||
                !nearEq(q.improve_retreat_ratio, st.vals[HP_IMPROVE_RETREAT_RATIO]) ||
                !nearEq(q.protect_ticks, st.vals[HP_PROTECT_TICKS]) ||
                !nearEq(q.max_price_deviation, st.vals[HP_MAX_PRICE_DEVIATION]))
            {
                std::snprintf(b, sizeof(b), "FutuQuoter[%s] params readback mismatch", kv.first.c_str());
                return b;
            }
        }
    }

    if (t.aggregators)
    {
        for (const auto& kv : *t.aggregators)
        {
            if (!kv.second) continue;
            const SignalAggregatorConfig& sc = kv.second->getConfig();
            if (!nearEq(sc.ofi_weight, st.vals[HP_OFI_WEIGHT]) ||
                !nearEq(sc.trade_weight, st.vals[HP_TRADE_WEIGHT]) ||
                !nearEq(sc.book_imbalance_weight, st.vals[HP_BOOK_IMBALANCE_WEIGHT]) ||
                !nearEq(sc.momentum_weight, st.vals[HP_MOMENTUM_WEIGHT]) ||
                !nearEq(sc.lead_lag_weight, st.vals[HP_LEAD_LAG_WEIGHT]) ||
                !nearEq(sc.strong_threshold, st.vals[HP_STRONG_THRESHOLD]))
            {
                std::snprintf(b, sizeof(b), "SignalAggregator[%s] weights readback mismatch", kv.first.c_str());
                return b;
            }
        }
    }

    if (t.coordinator)
    {
        const CoordinatorConfig& cc = t.coordinator->getConfig();
        if (!nearEq(cc.modules.alpha_sensitivity, st.vals[HP_ALPHA_SENSITIVITY]) ||
            !nearEq(cc.modules.portfolio_max_delta, st.vals[HP_MAX_DELTA]))
            return "StrategyCoordinator readback mismatch";
    }

    if (t.portfolio)
    {
        if (!nearEq(t.portfolio->getParams().portfolio_max_delta, st.vals[HP_MAX_DELTA]))
            return "FutuPortfolio portfolio_max_delta readback mismatch";
        const std::vector<ContractState> csnap = t.portfolio->getAllContractsSnapshot();
        for (const auto& cs : csnap)
        {
            if (st.overridden[HP_CONTRACT_MAX_DELTA])
            {
                if (!nearEq(cs.contract_max_delta, st.vals[HP_CONTRACT_MAX_DELTA]))
                    return "FutuPortfolio global-overridden contract_max_delta readback mismatch";
            }
            else
            {
                auto it = static_cmd.find(cs.code);
                if (it != static_cmd.end())
                {
                    if (!nearEq(cs.contract_max_delta, it->second))
                        return "FutuPortfolio static per-contract max_delta readback mismatch";
                }
                else if (findHotCodeIndex(codes, cs.code) >= 0 &&
                         !nearEq(cs.contract_max_delta, st.vals[HP_CONTRACT_MAX_DELTA]))
                {
                    return "FutuPortfolio fallback anchor contract_max_delta readback mismatch";
                }
            }
        }
    }

    return std::string();
}

FutuHotParamManager::HotCrossCheckInput makeLiveCrossCheck(const FutuHotParamManager::HotCrossCheckInput& tmpl,
                                      const HotLiveState& st)
{
    FutuHotParamManager::HotCrossCheckInput cc = tmpl;
    cc.ofi_weight = st.vals[HP_OFI_WEIGHT];
    cc.trade_weight = st.vals[HP_TRADE_WEIGHT];
    cc.book_imbalance_weight = st.vals[HP_BOOK_IMBALANCE_WEIGHT];
    cc.momentum_weight = st.vals[HP_MOMENTUM_WEIGHT];
    cc.lead_lag_weight = st.vals[HP_LEAD_LAG_WEIGHT];
    cc.base_qty = st.vals[HP_BASE_QTY];
    cc.level_qty_multiplier = st.vals[HP_LEVEL_QTY_MULTIPLIER];
    cc.portfolio_max_delta = st.vals[HP_MAX_DELTA];
    cc.contract_max_delta = st.vals[HP_CONTRACT_MAX_DELTA];
    cc.max_spread_mult = st.vals[HP_MAX_SPREAD_MULT];
    cc.min_spread_mult = st.vals[HP_MIN_SPREAD_MULT];
    cc.confidence_weight_min = st.vals[HP_CONFIDENCE_WEIGHT_MIN];
    cc.confidence_weight_max = st.vals[HP_CONFIDENCE_WEIGHT_MAX];
    return cc;
}

} // namespace

std::pair<double, double> FutuHotParamManager::resolveQuotingParams(
    const std::unordered_map<std::string, std::pair<double, double>>& static_ov,
    const std::string& code,
    const std::unordered_map<std::string, std::pair<double, double>>& hot_ov,
    double global_base_spread, double global_base_qty)
{
    // 直接委托生产 effectivePcSpread/effectivePcQty：per合约热参 > per合约静态 > 全局生效值
    HotLiveState st;
    std::memset(&st, 0, sizeof(st));
    st.vals[HP_BASE_SPREAD] = global_base_spread;
    st.vals[HP_BASE_QTY] = global_base_qty;
    auto hit = hot_ov.find(code);
    if (hit != hot_ov.end())
    {
        if (hit->second.first > 0) { st.pc[0].bs = hit->second.first; st.pc[0].has_bs = 1; }
        if (hit->second.second > 0) { st.pc[0].bq = hit->second.second; st.pc[0].has_bq = 1; }
    }
    return {effectivePcSpread(st, 0, code, static_ov),
            effectivePcQty(st, 0, code, static_ov)};
}

void FutuHotParamManager::setStaticContractMaxDelta(const std::map<std::string, double>& m)
{
    for (const auto& kv : m)
    {
        if (!kv.first.empty() && std::isfinite(kv.second) && kv.second > 0)
        {
            _static_contract_max_delta[kv.first] = kv.second;
            if (_live)
                _live->static_contract_max_delta[kv.first] = kv.second;
        }
    }
}

bool FutuHotParamManager::initLiveParams(const Targets& targets,
                                         const GLFTParams& glft_defaults,
                                         const SignalAggregatorConfig& sig_defaults,
                                         double alpha_sensitivity,
                                         double contract_max_delta,
                                         const std::vector<ContractInfo>& contract_infos,
                                         const HotCrossCheckInput& cross_check_template,
                                         const LiveOptions& opts,
                                         bool is_backtest)
{
    stopLivePersistence();
    _live.reset();
    if (!targets.config)
    {
        WTSLogger::error("FutuHotParamManager: initLiveParams requires non-null targets.config");
        return false;
    }

    _live.reset(new LiveData());
    LiveData& ld = *_live;
    ld.is_backtest = is_backtest;
    ld.allow_risk = opts.allow_risk;
    ld.sid = opts.sid.empty() ? "default" : opts.sid;
    const std::string fsid = sanitizeSidForFile(ld.sid);
    ld.state_dir = opts.state_dir.empty() ? "generated/param_store" : opts.state_dir;
    while (!ld.state_dir.empty() && ld.state_dir.back() == '/') ld.state_dir.pop_back();
    ld.state_path = ld.state_dir + "/hotparam_state_" + fsid + ".json";
    ld.audit_path = ld.state_dir + "/hotparam_audit_" + fsid + ".jsonl";
    ld.history_dir = ld.state_dir + "/" + fsid + "/history";
    const uint64_t diskMaxHistVer = maxHistoryVersionOnDisk(ld.history_dir);

    ld.targets = targets;
    ld.targets.per_contract_quotes = nullptr;
    if (targets.per_contract_quotes)
        ld.static_ov = *targets.per_contract_quotes;
    ld.cc_max_positions = (cross_check_template.contract_max_positions) ? *cross_check_template.contract_max_positions
                                                                        : std::vector<double>{};
    ld.cc_tmpl = cross_check_template;
    ld.cc_tmpl.contract_max_positions = ld.cc_max_positions.empty() ? nullptr : &ld.cc_max_positions;

    // 静态基线取自 config/coordinator 启动默认（绝不读共享内存，不读任何热参 yaml）
    struct TmpDef { const char* name; double val; };
    const TmpDef tmpDefs[HP_COUNT] = {
        {"base_spread", targets.config->quoting.base_spread},
        {"base_qty", targets.config->quoting.base_qty},
        {"level_qty_multiplier", targets.config->quoting.level_qty_multiplier},
        {"level_step", targets.config->quoting.level_step},
        {"max_delta", targets.config->portfolio.max_delta},
        {"alpha_sensitivity", alpha_sensitivity},
        {"ofi_weight", sig_defaults.ofi_weight},
        {"trade_weight", sig_defaults.trade_weight},
        {"book_imbalance_weight", sig_defaults.book_imbalance_weight},
        {"momentum_weight", sig_defaults.momentum_weight},
        {"lead_lag_weight", sig_defaults.lead_lag_weight},
        {"strong_threshold", sig_defaults.strong_threshold},
        {"confidence_weight_min", glft_defaults.confidence_weight_min},
        {"confidence_weight_max", glft_defaults.confidence_weight_max},
        {"phi", glft_defaults.phi},
        {"max_spread_mult", glft_defaults.max_spread_mult},
        {"min_spread_mult", glft_defaults.min_spread_mult},
        {"depth_sensitivity", glft_defaults.depth_sensitivity},
        {"low_confidence_spread_factor", glft_defaults.low_confidence_spread_factor},
        {"sticky_threshold", targets.config->quoting.sticky_threshold},
        {"improve_retreat_ratio", targets.config->quoting.improve_retreat_ratio},
        {"protect_ticks", targets.config->quoting.protect_ticks},
        {"max_price_deviation", targets.config->quoting.max_price_deviation},
        {"contract_max_delta", contract_max_delta},
    };
    static_assert(sizeof(tmpDefs) / sizeof(tmpDefs[0]) == HP_COUNT, "hot default count mismatch");
    for (uint32_t i = 0; i < HP_COUNT; ++i)
        ld.base_defaults[i] = tmpDefs[i].val;

    ld.static_contract_max_delta.clear();
    for (const auto& ci : contract_infos)
    {
        if (ld.codes.size() >= HP_LIVE_MAX_CONTRACTS)
            break;
        ld.codes.push_back(ci.code);
        if (ci.max_delta > 0 && std::isfinite(ci.max_delta))
            ld.static_contract_max_delta[ci.code] = ci.max_delta;
    }
    // 显式经 setStaticContractMaxDelta 注入的值优先于 contract_infos 默认（支持 init 前或 init 后注入）
    for (const auto& kv : _static_contract_max_delta)
        ld.static_contract_max_delta[kv.first] = kv.second;

    initHotBaselineState(ld.cur, ld.base_defaults);
    copyBounded(ld.last_actor, sizeof(ld.last_actor), "init");
    copyBounded(ld.last_reason, sizeof(ld.last_reason), "static config baseline");

    if (is_backtest)
    {
        WTSLogger::info("UftFutuMmStrategy[{}] hotparam live kernel: BACKTEST pure static baseline (no snapshot, no persistence)",
                        ld.sid);
        return true;
    }

    bool restored = false;
    bool sawAnySnapshotFile = false;
    if (opts.restore_persisted)
    {
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            const std::string p = (attempt == 0) ? ld.state_path : (ld.state_path + ".bak");
            std::string text;
            if (!hotReadTextFile(p, text))
                continue;
            sawAnySnapshotFile = true;
            HotLiveState cand;
            uint64_t ver = 1;
            std::vector<std::string> warns;
            std::string ferr;
            if (!decodeHotStateSnapshot(text, ld.sid, ld.codes, ld.base_defaults, cand, ver, warns, ferr))
            {
                WTSLogger::warn("UftFutuMmStrategy[{}] hotparam snapshot '{}' invalid: {} (try next)", ld.sid, p, ferr);
                continue;
            }

            // 启动快照硬校验（在赋给 ld.cur / 刷组件之前完成，绝不先 applyLiveStateNow 再 WARN）：
            // 1) !allow_risk 时整份拒绝含 risk_tier 显式覆盖的快照（主文件不过尝试 .bak，.bak 也不行回静态基线）；
            // 2) 与 executeLiveCommand 完全相同的逐键 bounds + base_qty 整数门 + 硬交叉门（checkHotLiveHardGates）。
            bool gateOk = true;
            std::string gateCode, gateMsg;
            // 值级解码告警（越界/非整数 base_qty/非数值/非对象字段被 decode 跳过）也视为整份快照不合格：
            // 不允许把「剔掉坏键后的半份快照」当作有效快照恢复（与 executeLiveCommand 整批原子拒绝一致）。
            for (const auto& w : warns)
            {
                if (w.find("out of range") != std::string::npos ||
                    w.find("整数手") != std::string::npos ||
                    w.find("not numeric") != std::string::npos ||
                    w.find("is not object") != std::string::npos ||
                    w.find("not an object") != std::string::npos)
                {
                    gateOk = false;
                    gateCode = "bounds";
                    gateMsg = "snapshot contains invalid parameter value(s): " + w;
                    break;
                }
            }
            if (gateOk && !ld.allow_risk)
            {
                for (uint32_t i = 0; i < HP_COUNT; ++i)
                {
                    if (hotLiveSpecs()[i].risk_tier && cand.overridden[i])
                    {
                        gateOk = false;
                        gateCode = "risk_forbidden";
                        gateMsg = std::string("snapshot overrides risk_tier param '") + hotLiveSpecs()[i].key +
                                  "' while allowRiskHotUpdate=false";
                        break;
                    }
                }
            }
            if (gateOk)
                gateOk = checkHotLiveHardGates(cand, gateCode, gateMsg);
            if (!gateOk)
            {
                WTSLogger::warn("UftFutuMmStrategy[{}] hotparam snapshot '{}' rejected by startup hard gates [{}]: {} (try next)",
                                ld.sid, p, gateCode, gateMsg);
                continue;
            }

            ld.cur = cand;
            ld.version = (ver > 0) ? ver : 1;
            restored = true;
            ld.last_good_snap = text;
            if (attempt == 1)
                WTSLogger::warn("UftFutuMmStrategy[{}] hotparam main snapshot unreadable; recovered from .bak", ld.sid);
            for (const auto& w : warns)
                WTSLogger::warn("UftFutuMmStrategy[{}] snapshot replay warning: {}", ld.sid, w);
            break;
        }
        if (restored)
        {
            copyBounded(ld.last_actor, sizeof(ld.last_actor), "snapshot");
            copyBounded(ld.last_reason, sizeof(ld.last_reason), "restored from persisted JSON snapshot");
        }
        else if (sawAnySnapshotFile)
        {
            WTSLogger::error("UftFutuMmStrategy[{}] no valid hotparam snapshot candidate (main/.bak both unreadable or rejected); "
                             "falling back to static config baseline without applying rejected values", ld.sid);
        }
    }
    else
    {
        std::error_code ec;
        if (std::filesystem::exists(ld.state_path, ec))
            std::filesystem::rename(ld.state_path, ld.state_path + ".bak", ec);
        copyBounded(ld.last_actor, sizeof(ld.last_actor), "config");
        copyBounded(ld.last_reason, sizeof(ld.last_reason), "restorePersisted=false -> static baseline");
    }

    // 版本单调铁律：恢复时不低于磁盘最大 history 版本；未恢复且有旧 history 时从 max+1 起算
    if (restored)
    {
        if (ld.version < diskMaxHistVer) ld.version = diskMaxHistVer;
    }
    else
    {
        if (diskMaxHistVer > 0) ld.version = diskMaxHistVer + 1;
        else if (ld.version == 0) ld.version = 1;
    }

    uint32_t ovCnt = 0;
    for (uint32_t i = 0; i < HP_COUNT; ++i)
    {
        if (!ld.cur.overridden[i]) continue;
        ++ovCnt;
        WTSLogger::info("UftFutuMmStrategy[{}] [HOTPARAM-OVERLAY] {} = {} (config baseline {})",
                        ld.sid, hotLiveSpecs()[i].key, ld.cur.vals[i], ld.base_defaults[i]);
    }
    for (size_t c = 0; c < ld.codes.size(); ++c)
    {
        if (ld.cur.pc[c].has_bs)
            WTSLogger::info("UftFutuMmStrategy[{}] [HOTPARAM-OVERLAY] base_spread.{} = {}", ld.sid, ld.codes[c], ld.cur.pc[c].bs);
        if (ld.cur.pc[c].has_bq)
            WTSLogger::info("UftFutuMmStrategy[{}] [HOTPARAM-OVERLAY] base_qty.{} = {}", ld.sid, ld.codes[c], ld.cur.pc[c].bq);
    }
    WTSLogger::info("UftFutuMmStrategy[{}] hotparam kernel ready: version={} restored_from_snapshot={} overlaid_fixed={} snapshot={} "
                    "restorePersisted={} allowRiskHotUpdate={}",
                    ld.sid, ld.version, restored, ovCnt, ld.state_path, opts.restore_persisted, opts.allow_risk);
    return true;
}

FutuHotParamManager::FutuHotParamManager() = default;

FutuHotParamManager::~FutuHotParamManager()
{
    stopLivePersistence();
}

bool FutuHotParamManager::isLiveMode() const
{
    return _live != nullptr;
}

uint64_t FutuHotParamManager::liveVersion() const
{
    return _live ? _live->version : 0;
}

uint64_t FutuHotParamManager::persistedVersion() const
{
    return _live ? _live->persisted_version.load(std::memory_order_acquire) : 0;
}

void FutuHotParamManager::flushLiveStateToComponents(const HotLiveState& st, bool log_per_contract, const char* strategy_id) const
{
    if (!_live) return;
    const LiveData& ld = *_live;
    const Targets& t = ld.targets;
    uint32_t seen_mask = 0;
    auto sv = [&](HotParamIndex idx) -> double {
        const uint32_t u = static_cast<uint32_t>(idx);
        if (u < 32u) seen_mask |= (1u << u);
        return st.vals[u];
    };

    // 24 个固定值在循环外一次性读入局部变量（与组件容器是否为空无关）
    const double vBaseSpread = sv(HP_BASE_SPREAD);
    const double vBaseQty = sv(HP_BASE_QTY);
    const double vLevelQtyMult = sv(HP_LEVEL_QTY_MULTIPLIER);
    const double vLevelStep = sv(HP_LEVEL_STEP);
    const double vMaxDelta = sv(HP_MAX_DELTA);
    const double vAlphaSens = sv(HP_ALPHA_SENSITIVITY);
    const double vOfiW = sv(HP_OFI_WEIGHT);
    const double vTradeW = sv(HP_TRADE_WEIGHT);
    const double vBookW = sv(HP_BOOK_IMBALANCE_WEIGHT);
    const double vMomW = sv(HP_MOMENTUM_WEIGHT);
    const double vLeadW = sv(HP_LEAD_LAG_WEIGHT);
    const double vStrongTh = sv(HP_STRONG_THRESHOLD);
    const double vConfMin = sv(HP_CONFIDENCE_WEIGHT_MIN);
    const double vConfMax = sv(HP_CONFIDENCE_WEIGHT_MAX);
    const double vPhi = sv(HP_PHI);
    const double vMaxSprMult = sv(HP_MAX_SPREAD_MULT);
    const double vMinSprMult = sv(HP_MIN_SPREAD_MULT);
    const double vDepthSens = sv(HP_DEPTH_SENSITIVITY);
    const double vLowConfFac = sv(HP_LOW_CONFIDENCE_SPREAD_FACTOR);
    const double vSticky = sv(HP_STICKY_THRESHOLD);
    const double vIrr = sv(HP_IMPROVE_RETREAT_RATIO);
    const double vProtect = sv(HP_PROTECT_TICKS);
    const double vMaxDev = sv(HP_MAX_PRICE_DEVIATION);
    const double vContractMaxDelta = sv(HP_CONTRACT_MAX_DELTA);

    // 报价与 GLFT 参数 → SpreadOptimizer（每个 optimizer 一次 SeqLock updateParams）
    if (t.spread_opts)
    {
        for (auto& kv : *t.spread_opts)
        {
            if (!kv.second) continue;
            const int32_t ci = findHotCodeIndex(ld.codes, kv.first);
            GLFTParams p = kv.second->getParams();
            p.base_spread = effectivePcSpread(st, ci, kv.first, ld.static_ov);
            p.portfolio_max_delta = vMaxDelta;
            p.confidence_weight_min = vConfMin;
            p.confidence_weight_max = vConfMax;
            p.phi = vPhi;
            p.max_spread_mult = vMaxSprMult;
            p.min_spread_mult = vMinSprMult;
            p.depth_sensitivity = vDepthSens;
            p.low_confidence_spread_factor = vLowConfFac;
            kv.second->updateParams(p);
        }
    }

    // 报价数量与档位参数 → config master + FutuQuoter（每个 quoter 一次 updateQuotingParams）
    t.config->quoting.base_spread = vBaseSpread;
    t.config->quoting.base_qty = vBaseQty;
    t.config->quoting.level_qty_multiplier = vLevelQtyMult;
    t.config->quoting.level_step = vLevelStep;

    if (t.quoters)
    {
        for (auto& kv : *t.quoters)
        {
            if (!kv.second) continue;
            const int32_t ci = findHotCodeIndex(ld.codes, kv.first);
            const double bs = effectivePcSpread(st, ci, kv.first, ld.static_ov);
            const double bq = effectivePcQty(st, ci, kv.first, ld.static_ov);
            kv.second->updateQuotingParams(bs, bq, vLevelQtyMult, vLevelStep);
        }
    }

    if (log_per_contract && t.quoters)
    {
        for (const auto& kv : *t.quoters)
        {
            if (!kv.second) continue;
            WTSLogger::info("FutuHotParam[{}] Effective {}: baseSpread={} baseQty={}",
                            strategy_id ? strategy_id : ld.sid.c_str(), kv.first,
                            kv.second->config().base_spread, kv.second->config().base_qty);
        }
    }

    // Alpha 权重 → SignalAggregator（整组一次 updateWeights，内部穿透 weight framework）
    SignalAggregatorConfig sig_weights;
    sig_weights.ofi_weight = vOfiW;
    sig_weights.trade_weight = vTradeW;
    sig_weights.book_imbalance_weight = vBookW;
    sig_weights.momentum_weight = vMomW;
    sig_weights.lead_lag_weight = vLeadW;
    sig_weights.strong_threshold = vStrongTh;
    if (t.aggregators)
    {
        for (auto& kv : *t.aggregators)
            if (kv.second) kv.second->updateWeights(sig_weights);
    }

    // Alpha 灵敏度 / delta 软限 → Coordinator & Portfolio
    if (t.coordinator)
        t.coordinator->setAlphaSensitivity(vAlphaSens);
    if (t.portfolio)
    {
        PortfolioParams pp = t.portfolio->getParams();
        pp.portfolio_max_delta = vMaxDelta;
        t.portfolio->setParams(pp);
        if (st.overridden[HP_CONTRACT_MAX_DELTA])
        {
            // 只有显式全局热覆盖 contract_max_delta 时才一刀切应用到全部合约（直接分支，不先抹平再恢复）
            t.portfolio->setContractMaxDelta(vContractMaxDelta);
        }
        else
        {
            // 未显式全局热覆盖：逐合约恢复各自静态 ci.max_delta（来自 setStaticContractMaxDelta / contract_infos）
            for (const auto& kv : ld.static_contract_max_delta)
                t.portfolio->setContractMaxDeltaForCode(kv.first, kv.second);
            for (const auto& code : ld.codes)
            {
                if (ld.static_contract_max_delta.find(code) == ld.static_contract_max_delta.end())
                    t.portfolio->setContractMaxDeltaForCode(code, vContractMaxDelta);
            }
        }
    }
    if (t.coordinator)
        t.coordinator->setPortfolioMaxDelta(vMaxDelta);

    // 粘性/保护参数 → FutuQuoter
    t.config->quoting.sticky_threshold = vSticky;
    t.config->quoting.improve_retreat_ratio = vIrr;
    t.config->quoting.protect_ticks = vProtect;
    t.config->quoting.max_price_deviation = vMaxDev;
    if (t.quoters)
    {
        for (auto& kv : *t.quoters)
        {
            if (!kv.second) continue;
            kv.second->updateStickyParams(vSticky, vIrr);
            kv.second->updateProtectionParams(t.config->quoting.price_protection, vProtect);
            kv.second->updateMaxPriceDeviation(vMaxDev);
        }
    }

    // “注册即应用”自检：24 个参数全部已在循环外经 sv 取用
    static const char* const* names = paramNames();
    for (uint32_t i = 0; i < HP_COUNT; ++i)
    {
        if (!(seen_mask & (1u << i)))
            WTSLogger::error("[HOTPARAM-LIVE] param '{}' (idx={}) NEVER applied in flushLiveStateToComponents",
                             names[i], i);
    }
}

bool FutuHotParamManager::applyLiveStateNow(const char* strategy_id)
{
    if (!_live) return false;
    flushLiveStateToComponents(_live->cur, true, strategy_id);
    const HotCrossCheckInput cc = makeLiveCrossCheck(_live->cc_tmpl, _live->cur);
    for (const auto& m : crossCheckIssues(cc))
        WTSLogger::warn("UftFutuMmStrategy[{}] [HOTPARAM-CHECK] {}", _live->sid, m);
    return true;
}

void FutuHotParamManager::stopLivePersistence()
{
    if (!_live) return;
    LiveData& ld = *_live;
    {
        std::lock_guard<std::mutex> lk(ld.mtx);
        if (!ld.started)
            return;
        ld.stop = true;
        ld.cv.notify_all();
    }
    if (ld.thread.joinable())
        ld.thread.join();
    std::lock_guard<std::mutex> lk(ld.mtx);
    ld.started = false;
}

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

void FutuHotParamManager::executeLiveCommand(const HotLiveCommand& cmd, HotLiveAck& ack)
{
    const auto t0 = std::chrono::steady_clock::now();
    const uint64_t startWallMs = liveWallMsNow();
    HotLiveAck tmp{};
    ack = tmp;
    ack.conn_id = cmd.conn_id;
    ack.cmd_seq = cmd.cmd_seq;
    ack.wall_ms = startWallMs;
    copyBounded(ack.req_id, sizeof(ack.req_id), cmd.req_id);

    auto finish = [&](bool ok, const char* code, const char* msg) {
        ack.ok = ok ? 1 : 0;
        copyBounded(ack.code, sizeof(ack.code), code);
        copyBounded(ack.message, sizeof(ack.message), msg);
        if (_live)
        {
            ack.version = _live->version;
            const double us = std::chrono::duration<double, std::micro>(
                std::chrono::steady_clock::now() - t0).count();
            ack.apply_us = us;
            _live->last_apply_us.store(us, std::memory_order_relaxed);
            double prevMax = _live->max_apply_us.load(std::memory_order_relaxed);
            while (us > prevMax && !_live->max_apply_us.compare_exchange_weak(prevMax, us, std::memory_order_relaxed)) {}
        }
    };

    if (!isLiveMode() || !_live || !_live->targets.config)
    {
        finish(false, "not_initialized", "live hot param kernel not initialized");
        return;
    }
    LiveData& ld = *_live;

    HotLiveState next;
    std::string ec, em;
    if (!buildNextHotLiveState(ld.cur, ld.base_defaults, cmd,
                               ld.has_prev ? &ld.prev : nullptr, ld.allow_risk, ld.codes, next, ec, em))
    {
        finish(false, ec.c_str(), em.c_str());
        return;
    }

    // allow_risk 按值变化门（所有命令类型统一经过本执行器）：
    // 除 reset_to_base（严格收敛回静态基线，豁免但打 WARN 审计）外，set_params / restore_state / undo_last
    // 只要改动任一 risk_tier 键值且 !allow_risk 一律拒绝（dry-run 预览也如实返回该拒绝，绝不应用状态变更）。
    if (hotLiveRiskChangeForbidden(ld.cur, next, cmd.type, ld.allow_risk))
    {
        for (uint32_t i = 0; i < HP_COUNT; ++i)
        {
            if (hotLiveSpecs()[i].risk_tier && next.vals[i] != ld.cur.vals[i])
            {
                const std::string m = std::string("param '") + hotLiveSpecs()[i].key +
                    "' is risk-sensitive (risk_tier=1): value change via " + hotLiveActionStr(cmd.type) +
                    " is forbidden when allowRiskHotUpdate=false (only reset_to_base to static baseline is exempt)";
                finish(false, "risk_forbidden", m.c_str());
                return;
            }
        }
    }

    // 硬门（逐键 bounds/base_qty 整数手 + 最小全宽/min<=max/conf_min<=conf_max）→ 整批硬拒；
    // 其余量纲/深度/权重偏离只告警不硬拦（C1 分级护栏）。与 initLiveParams 快照恢复共用 checkHotLiveHardGates。
    if (!checkHotLiveHardGates(next, ec, em))
    {
        finish(false, ec.c_str(), em.c_str());
        return;
    }

    HotCrossCheckInput cc = makeLiveCrossCheck(ld.cc_tmpl, next);
    cc.contract_max_positions = ld.cc_max_positions.empty() ? nullptr : &ld.cc_max_positions;
    const std::vector<std::string> issues = crossCheckIssues(cc);
    for (const auto& s : issues)
    {
        if (ack.warn_count < HP_LIVE_MAX_WARNS)
            copyBounded(ack.warnings[ack.warn_count++], sizeof(ack.warnings[0]), s.c_str());
    }

    bool resetTouchesRisk = false;
    if (cmd.type == HLC_RESET_TO_BASE)
    {
        for (uint32_t i = 0; i < HP_COUNT; ++i)
        {
            if (hotLiveSpecs()[i].risk_tier && next.vals[i] != ld.cur.vals[i])
            {
                resetTouchesRisk = true;
                if (ack.warn_count < HP_LIVE_MAX_WARNS)
                    copyBounded(ack.warnings[ack.warn_count++], sizeof(ack.warnings[0]),
                                (std::string("reset_to_base converges risk_tier '") + hotLiveSpecs()[i].key +
                                 "' back to static baseline (allow_risk exempt, audited)").c_str());
            }
        }
    }

    buildHotStateDiff(ld.cur, next, ld.static_ov, ld.codes, ack);
    const bool changed = (ld.cur != next);

    if (cmd.flags & HLF_DRY_RUN)
    {
        ack.dry_run = 1;
        ack.changed = changed ? 1 : 0;
        finish(true, "ok", changed ? "dry-run preview (not applied)" : "dry-run: values identical to current");
        return;
    }

    // 乐观版本 CAS：正式提交携带预览时的 version（ref_version>0），与当前不一致说明预览后已被其它入口修改
    if (cmd.ref_version > 0 && cmd.ref_version != ld.version)
    {
        char vb[224];
        std::snprintf(vb, sizeof(vb), "version_conflict: ref_version=%llu != current version=%llu (re-preview before confirming)",
                      static_cast<unsigned long long>(cmd.ref_version), static_cast<unsigned long long>(ld.version));
        finish(false, "version_conflict", vb);
        return;
    }

    if (!changed)
    {
        // 幂等无变化：不刷组件、不动 Undo 快照、不增版本、不写盘
        ack.changed = 0;
        finish(true, "ok", "no change");
        return;
    }

    if (resetTouchesRisk)
    {
        WTSLogger::warn("UftFutuMmStrategy[{}] [HOTPARAM-RISK-RESET] reset_to_base converges risk_tier value(s) back to static baseline "
                        "while allow_risk=false (exempt audited action): actor='{}' reason='{}'",
                        ld.sid, cmd.actor, cmd.reason);
    }

    const HotLiveState oldLive = ld.cur;
    ld.cur = next;
    flushLiveStateToComponents(ld.cur, false, ld.sid.c_str());

    const std::string verr = verifyLiveOnComponents(ld.targets, ld.cur, ld.codes, ld.static_ov, ld.static_contract_max_delta);
    if (!verr.empty())
    {
        // 组件回读不一致 → 立即回滚内存与组件到旧值；Undo 快照保持不动（不覆盖真正的上一批）
        ld.cur = oldLive;
        flushLiveStateToComponents(ld.cur, false, ld.sid.c_str());
        WTSLogger::error("UftFutuMmStrategy[{}] [HOTPARAM-LIVE] apply verification failed, rolled back: {}",
                         ld.sid, verr);
        finish(false, "apply_verify_failed", verr.c_str());
        return;
    }

    ld.prev = oldLive;
    ld.has_prev = true;
    ld.last_was_undo = (cmd.type == HLC_UNDO_LAST);
    ++ld.version;
    ack.changed = 1;
    ack.dry_run = 0;
    copyBounded(ld.last_actor, sizeof(ld.last_actor), cmd.actor[0] ? cmd.actor : "unknown");
    copyBounded(ld.last_reason, sizeof(ld.last_reason), cmd.reason);

    // 投递后台写盘任务（纯 POD 拷贝入队，锁内零文件 I/O）
    {
        HotPersistJob job{};
        job.state = ld.cur;
        job.version = ld.version;
        job.wall_ms = startWallMs;
        job.ref_version = cmd.ref_version;
        job.type = cmd.type;
        job.diff_total = ack.diff_total;
        job.diff_count = ack.diff_count;
        if (ack.diff_count)
            std::memcpy(job.diff, ack.diff, sizeof(HotDiffEntry) * ack.diff_count);
        copyBounded(job.actor, sizeof(job.actor), cmd.actor[0] ? cmd.actor : "unknown");
        copyBounded(job.reason, sizeof(job.reason), cmd.reason);
        copyBounded(job.source, sizeof(job.source), cmd.source[0] ? cmd.source : "ui");

        std::lock_guard<std::mutex> lk(ld.mtx);
        if (ld.started)
        {
            while (ld.queue.size() >= kLiveQueueCap)
                ld.queue.pop_front(); // 极端积压丢弃最旧保最新快照，写盘线程仍会写最新状态
            ld.queue.push_back(job);
        }
        ld.cv.notify_one();
    }

    WTSLogger::info("UftFutuMmStrategy[{}] [HOTPARAM-LIVE] applied v{} action={} actor={} by={} reason='{}' diff_total={} (component-verified)",
                    ld.sid, ld.version, hotLiveActionStr(cmd.type), cmd.actor, cmd.source, cmd.reason, ack.diff_total);
    for (uint32_t i = 0; i < ack.warn_count; ++i)
        WTSLogger::warn("UftFutuMmStrategy[{}] [HOTPARAM-CHECK] {}", ld.sid, ack.warnings[i]);

    finish(true, "ok", "applied and verified on components");
}
void FutuHotParamManager::buildParamStatePOD(FutuUiParamStatePOD& out, bool control_enabled) const
{
    std::memset(&out, 0, sizeof(out));
    if (!_live) return;
    const LiveData& ld = *_live;
    out.version = ld.version;
    out.persisted_version = ld.persisted_version.load(std::memory_order_acquire);
    out.wall_ms = liveWallMsNow();
    out.can_undo = ld.has_prev ? 1 : 0;
    out.undo_is_redo = (ld.has_prev && ld.last_was_undo) ? 1 : 0;
    out.allow_risk = ld.allow_risk ? 1 : 0;
    out.control_enabled = control_enabled ? 1 : 0;
    out.last_apply_us = ld.last_apply_us.load(std::memory_order_relaxed);
    out.max_apply_us = ld.max_apply_us.load(std::memory_order_relaxed);
    out.st = ld.cur;
    std::memcpy(out.base_defaults, ld.base_defaults, sizeof(double) * HP_COUNT);
    const size_t cn = std::min<size_t>(ld.codes.size(), HP_LIVE_MAX_CONTRACTS);
    out.contract_count = static_cast<uint32_t>(cn);
    for (size_t c = 0; c < cn; ++c)
    {
        copyBounded(out.codes[c], sizeof(out.codes[c]), ld.codes[c].c_str());
        auto sit = ld.static_ov.find(ld.codes[c]);
        out.static_pc_bs[c] = (sit != ld.static_ov.end() && sit->second.first > 0) ? sit->second.first : 0.0;
        out.static_pc_bq[c] = (sit != ld.static_ov.end() && sit->second.second > 0) ? sit->second.second : 0.0;
    }
}
bool FutuHotParamManager::startLivePersistence()
{
    if (!_live || _live->is_backtest)
        return false;
    LiveData& ld = *_live;
    {
        std::lock_guard<std::mutex> lk(ld.mtx);
        if (ld.started)
            return true;
    }

    std::error_code ec;
    std::filesystem::create_directories(ld.history_dir, ec);
    if (ec)
    {
        WTSLogger::error("UftFutuMmStrategy[{}] hotparam persistence create state dir '{}' failed: {}",
                         ld.sid, ld.history_dir, ec.message());
        return false;
    }

    // 启动同步写初始主快照 + 初始版本 history（若尚未有归档）+ .bak 完好副本，保证写盘线程启动前磁盘已一致
    const uint64_t nowMs = liveWallMsNow();
    const std::string mainJson = encodeHotStateSnapshot(ld.cur, ld.codes, ld.sid.c_str(),
                                                        ld.version, nowMs, ld.last_actor, ld.last_reason);
    const bool ok = hotAtomicWriteTextFile(ld.state_path, mainJson);
    if (ok)
    {
        ld.last_good_snap = mainJson;
        hotAtomicWriteTextFile(ld.state_path + ".bak", mainJson);
        ld.persisted_version.store(ld.version, std::memory_order_release);
    }
    else
    {
        WTSLogger::error("UftFutuMmStrategy[{}] initial hotparam snapshot write to '{}' failed (errno={} {}) -- background loop will retry",
                         ld.sid, ld.state_path, errno, std::strerror(errno));
    }

    const std::string initHistPath = ld.history_dir + "/v_" + std::to_string(ld.version) + ".json";
    {
        std::error_code ecH;
        if (!std::filesystem::exists(initHistPath, ecH))
            hotAtomicWriteTextFile(initHistPath, mainJson);
    }

    // 启动来源审计一行
    {
        HotPersistJob initJob{};
        initJob.state = ld.cur;
        initJob.version = ld.version;
        initJob.wall_ms = nowMs;
        initJob.type = 0;
        copyBounded(initJob.actor, sizeof(initJob.actor), ld.last_actor);
        copyBounded(initJob.reason, sizeof(initJob.reason), ld.last_reason);
        copyBounded(initJob.source, sizeof(initJob.source), "session");
        rotateAuditFileIfNeeded(ld.audit_path);
        std::ofstream out(ld.audit_path, std::ios::app | std::ios::binary);
        if (out.is_open())
        {
            const std::string line = formatHotAuditJsonLine(initJob, ld.codes, 0);
            out.write(line.data(), static_cast<std::streamsize>(line.size()));
            out.put('\n');
        }
    }

    {
        std::lock_guard<std::mutex> lk(ld.mtx);
        ld.stop = false;
        ld.started = true;
    }
    ld.thread = std::thread(&FutuHotParamManager::livePersistenceLoop, this);
    return true;
}

void FutuHotParamManager::livePersistenceLoop()
{
    LiveData& ld = *_live;
    std::string lastGoodSnap = ld.last_good_snap;
    HotPersistJob latestJob{};
    latestJob.state = ld.cur;
    latestJob.version = ld.version;
    latestJob.wall_ms = liveWallMsNow();
    copyBounded(latestJob.actor, sizeof(latestJob.actor), ld.last_actor);
    copyBounded(latestJob.reason, sizeof(latestJob.reason), ld.last_reason);
    bool hasLatest = (ld.persisted_version.load(std::memory_order_acquire) < ld.version);
    bool needRetryMain = hasLatest;
    uint64_t lastFailLogMs = 0;

    auto writeMainSnapshot = [&](const HotPersistJob& job) -> bool {
        if (job.version < ld.persisted_version.load(std::memory_order_acquire))
            return true; // 已有更新版本落盘，绝不回写旧版本
        const std::string mainJson = encodeHotStateSnapshot(job.state, ld.codes, ld.sid.c_str(),
                                                            job.version, job.wall_ms, job.actor, job.reason);
        if (!lastGoodSnap.empty())
            hotAtomicWriteTextFile(ld.state_path + ".bak", lastGoodSnap);
        if (hotAtomicWriteTextFile(ld.state_path, mainJson))
        {
            std::error_code ecB;
            if (!std::filesystem::exists(ld.state_path + ".bak", ecB))
                hotAtomicWriteTextFile(ld.state_path + ".bak", mainJson);
            lastGoodSnap = mainJson;
            ld.persisted_version.store(job.version, std::memory_order_release);
            return true;
        }
        return false;
    };

    while (true)
    {
        std::deque<HotPersistJob> batch;
        {
            std::unique_lock<std::mutex> lk(ld.mtx);
            auto pred = [&]() { return ld.stop || !ld.queue.empty(); };
            if (needRetryMain && !ld.stop)
                ld.cv.wait_for(lk, std::chrono::seconds(2), pred); // 未落盘时每 2s 自动重试
            else
                ld.cv.wait(lk, pred);
            if (ld.queue.empty() && ld.stop)
                break;
            batch.swap(ld.queue);
        }

        try
        {
            if (!batch.empty())
            {
                // 审计流水：每批只追加一次（重试主快照绝不重复写审计）
                rotateAuditFileIfNeeded(ld.audit_path);
                std::ofstream auditOut(ld.audit_path, std::ios::app | std::ios::binary);
                std::string auditBuf;
                auditBuf.reserve(batch.size() * 320);
                for (const auto& j : batch)
                {
                    auditBuf += formatHotAuditJsonLine(j, ld.codes, j.type);
                    auditBuf.push_back('\n');
                }
                if (auditOut.is_open() && !auditBuf.empty())
                {
                    auditOut.write(auditBuf.data(), static_cast<std::streamsize>(auditBuf.size()));
                    auditOut.flush();
                }

                // history：按版本写各自归档文件（已存在的版本不覆盖）
                for (const auto& j : batch)
                {
                    const std::string histPath = ld.history_dir + "/v_" + std::to_string(j.version) + ".json";
                    std::error_code ecH;
                    if (!std::filesystem::exists(histPath, ecH))
                    {
                        const std::string histJson = encodeHotStateSnapshot(j.state, ld.codes, ld.sid.c_str(),
                                                                            j.version, j.wall_ms, j.actor, j.reason);
                        hotAtomicWriteTextFile(histPath, histJson);
                    }
                }
                pruneHistoryDir(ld.history_dir, 50);

                latestJob = batch.back();
                hasLatest = true;
            }

            if (hasLatest)
            {
                if (writeMainSnapshot(latestJob))
                {
                    needRetryMain = false;
                }
                else
                {
                    needRetryMain = true;
                    const uint64_t nowM = liveWallMsNow();
                    if (nowM - lastFailLogMs > 10000) // 失败告警 10s 节流（重试仍每 2s 静默进行）
                    {
                        lastFailLogMs = nowM;
                        WTSLogger::error("UftFutuMmStrategy[{}] failed to atomically write hotparam snapshot {} (will auto-retry every 2s; persisted={} < version={})",
                                         ld.sid, ld.state_path, ld.persisted_version.load(), latestJob.version);
                    }
                }
            }
        }
        catch (const std::exception& e)
        {
            WTSLogger::error("UftFutuMmStrategy[{}] persistence loop exception: {}", ld.sid, e.what());
        }
        catch (...)
        {
            WTSLogger::error("UftFutuMmStrategy[{}] persistence loop unknown exception", ld.sid);
        }
    }

    // 停机前排空后兜底再试一次最新未落盘状态（best-effort，不阻塞退出）
    if (hasLatest && ld.persisted_version.load(std::memory_order_acquire) < latestJob.version)
        writeMainSnapshot(latestJob);
}

void FutuHotParamManager::getQuotingSourceTagsBatch(
    const std::vector<std::string>& codes,
    const std::unordered_map<std::string, std::pair<double, double>>& static_ov,
    std::vector<std::pair<const char*, const char*>>& outTags) const
{
    outTags.clear();
    outTags.reserve(codes.size());
    if (_live)
    {
        const HotLiveState& st = _live->cur;
        for (const auto& code : codes)
        {
            const int32_t cidx = findHotCodeIndex(_live->codes, code);
            const bool hot_bs = (cidx >= 0 && st.pc[cidx].has_bs && st.pc[cidx].bs > 0);
            const bool hot_bq = (cidx >= 0 && st.pc[cidx].has_bq && st.pc[cidx].bq > 0);
            auto sit = static_ov.find(code);
            const bool st_bs = (sit != static_ov.end() && sit->second.first > 0);
            const bool st_bq = (sit != static_ov.end() && sit->second.second > 0);
            const char* sbs = hot_bs ? "contract-hotparam" : (st_bs ? "contract-config" : (st.overridden[HP_BASE_SPREAD] ? "global-hotparam" : "global-config"));
            const char* sbq = hot_bq ? "contract-hotparam" : (st_bq ? "contract-config" : (st.overridden[HP_BASE_QTY] ? "global-hotparam" : "global-config"));
            outTags.emplace_back(sbs, sbq);
        }
        return;
    }
    for (size_t i = 0; i < codes.size(); ++i)
        outTags.emplace_back("global-config", "global-config");
}

std::string FutuHotParamManager::getQuotingSourceTag(
    const std::string& code, bool is_spread,
    const std::unordered_map<std::string, std::pair<double, double>>& static_ov) const
{
    if (_live)
    {
        const int32_t cidx = findHotCodeIndex(_live->codes, code);
        const HotLiveState& st = _live->cur;
        if (is_spread)
        {
            if (cidx >= 0 && st.pc[cidx].has_bs && st.pc[cidx].bs > 0) return "contract-hotparam";
            auto sit = static_ov.find(code);
            if (sit != static_ov.end() && sit->second.first > 0) return "contract-config";
            return st.overridden[HP_BASE_SPREAD] ? "global-hotparam" : "global-config";
        }
        if (cidx >= 0 && st.pc[cidx].has_bq && st.pc[cidx].bq > 0) return "contract-hotparam";
        auto sit = static_ov.find(code);
        if (sit != static_ov.end() && sit->second.second > 0) return "contract-config";
        return st.overridden[HP_BASE_QTY] ? "global-hotparam" : "global-config";
    }
    return "global-config";
}

const char* const* FutuHotParamManager::paramNames()
{
    // 名字直接来自 hotLiveSpecs() 单一规格表（静态初始化一次，返回字符串字面量指针）
    struct Holder
    {
        const char* arr[HP_COUNT];
        Holder() { for (uint32_t i = 0; i < HP_COUNT; ++i) arr[i] = hotLiveSpecs()[i].key; }
    };
    static const Holder holder; // C++11 局部静态初始化线程安全、仅一次
    return holder.arr;
}

} // namespace futu
