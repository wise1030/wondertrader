/*!
 * \file FutuHotParamLive.cpp
 * \brief 热参纯数据/纯编解码实现（无策略实例、无 socket、无组件依赖，全部可独立单测）
 */
#include "config/FutuHotParamLive.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <unistd.h>

#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include "config/FutuConfig.h" // param_spec::BASE_SPREAD / BASE_QTY

namespace rj = rapidjson;

namespace futu
{

namespace
{

const HotLiveSpec kHotLiveSpecs[HP_COUNT] = {
    /* HP_BASE_SPREAD */                 {HP_BASE_SPREAD, "base_spread", param_spec::BASE_SPREAD.min_val, param_spec::BASE_SPREAD.max_val, "ticks", "报价基础", 1, 0},
    /* HP_BASE_QTY */                    {HP_BASE_QTY, "base_qty", 1.0, param_spec::BASE_QTY.max_val, "手", "报价基础", 1, 0},
    /* HP_LEVEL_QTY_MULTIPLIER */        {HP_LEVEL_QTY_MULTIPLIER, "level_qty_multiplier", 0.1, 10.0, "倍率", "报价基础", 0, 0},
    /* HP_LEVEL_STEP */                  {HP_LEVEL_STEP, "level_step", 1e-6, 100.0, "ticks", "报价基础", 0, 0},
    /* HP_MAX_DELTA */                   {HP_MAX_DELTA, "max_delta", 1e-6, 1e8, "手", "敞口软限", 0, 1},
    /* HP_ALPHA_SENSITIVITY */           {HP_ALPHA_SENSITIVITY, "alpha_sensitivity", 0.0, 1000.0, "", "信号权重", 0, 0},
    /* HP_OFI_WEIGHT */                  {HP_OFI_WEIGHT, "ofi_weight", 0.0, 10.0, "", "信号权重", 0, 0},
    /* HP_TRADE_WEIGHT */                {HP_TRADE_WEIGHT, "trade_weight", 0.0, 10.0, "", "信号权重", 0, 0},
    /* HP_BOOK_IMBALANCE_WEIGHT */       {HP_BOOK_IMBALANCE_WEIGHT, "book_imbalance_weight", 0.0, 10.0, "", "信号权重", 0, 0},
    /* HP_MOMENTUM_WEIGHT */             {HP_MOMENTUM_WEIGHT, "momentum_weight", 0.0, 10.0, "", "信号权重", 0, 0},
    /* HP_LEAD_LAG_WEIGHT */             {HP_LEAD_LAG_WEIGHT, "lead_lag_weight", 0.0, 10.0, "", "信号权重", 0, 0},
    /* HP_STRONG_THRESHOLD */            {HP_STRONG_THRESHOLD, "strong_threshold", 0.0, 1.0, "", "信号权重", 0, 0},
    /* HP_CONFIDENCE_WEIGHT_MIN */       {HP_CONFIDENCE_WEIGHT_MIN, "confidence_weight_min", 0.0, 1.0, "", "GLFT 波动模型", 0, 0},
    /* HP_CONFIDENCE_WEIGHT_MAX */       {HP_CONFIDENCE_WEIGHT_MAX, "confidence_weight_max", 0.0, 1.0, "", "GLFT 波动模型", 0, 0},
    /* HP_PHI */                         {HP_PHI, "phi", 0.01, 2.0, "", "GLFT 波动模型", 0, 0},
    /* HP_MAX_SPREAD_MULT */             {HP_MAX_SPREAD_MULT, "max_spread_mult", 0.1, 100.0, "倍", "GLFT 波动模型", 0, 0},
    /* HP_MIN_SPREAD_MULT */             {HP_MIN_SPREAD_MULT, "min_spread_mult", 0.1, 100.0, "倍", "GLFT 波动模型", 0, 0},
    /* HP_DEPTH_SENSITIVITY */           {HP_DEPTH_SENSITIVITY, "depth_sensitivity", 0.0, 1000.0, "", "GLFT 波动模型", 0, 0},
    /* HP_LOW_CONFIDENCE_SPREAD_FACTOR */{HP_LOW_CONFIDENCE_SPREAD_FACTOR, "low_confidence_spread_factor", 0.0, 100.0, "倍", "GLFT 波动模型", 0, 0},
    /* HP_STICKY_THRESHOLD */            {HP_STICKY_THRESHOLD, "sticky_threshold", 0.01, 10.0, "ticks", "报价保护与粘性", 0, 0},
    /* HP_IMPROVE_RETREAT_RATIO */       {HP_IMPROVE_RETREAT_RATIO, "improve_retreat_ratio", 0.0, 1000.0, "比值", "报价保护与粘性", 0, 0},
    /* HP_PROTECT_TICKS */               {HP_PROTECT_TICKS, "protect_ticks", 0.5, 10000.0, "ticks", "报价保护与粘性", 0, 0},
    /* HP_MAX_PRICE_DEVIATION */         {HP_MAX_PRICE_DEVIATION, "max_price_deviation", 0.0, 1000000.0, "ticks", "报价保护与粘性", 0, 0},
    /* HP_CONTRACT_MAX_DELTA */          {HP_CONTRACT_MAX_DELTA, "contract_max_delta", 1e-6, 1e8, "手", "敞口软限", 0, 1},
};
static_assert(sizeof(kHotLiveSpecs) / sizeof(kHotLiveSpecs[0]) == HP_COUNT, "hot live spec table size mismatch");

inline double safeD(double v) { return std::isfinite(v) ? v : 0.0; }

void copyCStr(char* dst, size_t cap, const char* src)
{
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = std::strlen(src);
    if (n >= cap) n = cap - 1;
    std::memcpy(dst, src, n);
    dst[n] = '\0';
}

void writeK(rj::Writer<rj::StringBuffer>& w, const char* k) { w.Key(k); }

bool findFixedSpecByKey(const char* key, size_t len, int32_t& out_idx)
{
    for (uint32_t i = 0; i < HP_COUNT; ++i)
    {
        const size_t kl = std::strlen(kHotLiveSpecs[i].key);
        if (kl == len && std::memcmp(kHotLiveSpecs[i].key, key, len) == 0)
        {
            out_idx = static_cast<int32_t>(i);
            return true;
        }
    }
    return false;
}

bool validFixedIdxAndPc(int32_t sidx, int32_t cidx, size_t codes_size, bool check_pc_arity, std::string& ec, std::string& em)
{
    if (sidx < 0 || sidx >= static_cast<int32_t>(HP_COUNT))
    {
        ec = "bad_key";
        em = "spec_idx out of range";
        return false;
    }
    if (cidx < -1 || (cidx >= 0 && (static_cast<uint32_t>(cidx) >= HP_LIVE_MAX_CONTRACTS || static_cast<size_t>(cidx) >= codes_size)))
    {
        ec = "bad_key";
        em = "contract_idx out of range for current strategy contracts";
        return false;
    }
    if (cidx >= 0 && !kHotLiveSpecs[sidx].per_contract && check_pc_arity)
    {
        ec = "bad_key";
        em = std::string("param '") + kHotLiveSpecs[sidx].key + "' does not support per-contract override";
        return false;
    }
    return true;
}

std::string itemDisplayKey(int32_t sidx, int32_t cidx, const std::vector<std::string>& codes)
{
    if (sidx < 0 || sidx >= static_cast<int32_t>(HP_COUNT)) return "<invalid>";
    std::string k = kHotLiveSpecs[sidx].key;
    if (cidx >= 0 && static_cast<size_t>(cidx) < codes.size()) k += "." + codes[cidx];
    return k;
}

std::string makeHotBoundsErrMsg(int32_t sidx, const std::string& label, double v)
{
    const HotLiveSpec& sp = kHotLiveSpecs[sidx];
    char b[224];
    if (sidx == HP_BASE_QTY && std::isfinite(v) && v >= sp.lo && v <= sp.hi)
    {
        std::snprintf(b, sizeof(b), "%s=%.10g invalid: base_qty 必须为 >=1 的整数手（拒绝小数手，防止柜台截断成 0 手或账实不符）",
                      label.c_str(), v);
        return b;
    }
    std::snprintf(b, sizeof(b), "%s=%.10g out of range [%.10g, %.10g]", label.c_str(), v, sp.lo, sp.hi);
    return b;
}

bool applyOneSetItem(HotLiveState& s, const HotLiveItem& it, const std::vector<std::string>& codes, std::string& ec, std::string& em)
{
    if (!validFixedIdxAndPc(it.spec_idx, it.contract_idx, codes.size(), true, ec, em))
        return false;
    if (!isHotParamValueInBounds(it.spec_idx, it.value))
    {
        ec = "bounds";
        em = makeHotBoundsErrMsg(it.spec_idx, itemDisplayKey(it.spec_idx, it.contract_idx, codes), it.value);
        return false;
    }
    if (it.contract_idx < 0)
    {
        s.vals[it.spec_idx] = it.value;
        s.overridden[it.spec_idx] = 1;
    }
    else
    {
        HotPcSlot& slot = s.pc[it.contract_idx];
        if (it.spec_idx == HP_BASE_SPREAD) { slot.bs = it.value; slot.has_bs = 1; }
        else { slot.bq = it.value; slot.has_bq = 1; }
    }
    return true;
}

void appendDiff(HotLiveAck& ack, const HotDiffEntry& e)
{
    ++ack.diff_total;
    if (ack.diff_count < HP_LIVE_ACK_MAX_DIFF)
        ack.diff[ack.diff_count++] = e;
    else
        ack.diff_truncated = 1;
}

} // namespace

const HotLiveSpec* hotLiveSpecs() { return kHotLiveSpecs; }

const char* hotLiveGroupOrder(size_t idx)
{
    static const char* groups[] = {"报价基础", "报价保护与粘性", "信号权重", "GLFT 波动模型", "敞口软限"};
    if (idx >= sizeof(groups) / sizeof(groups[0])) return nullptr;
    return groups[idx];
}

bool isHotParamValueInBounds(int32_t spec_idx, double v)
{
    if (spec_idx < 0 || spec_idx >= static_cast<int32_t>(HP_COUNT)) return false;
    const HotLiveSpec& sp = kHotLiveSpecs[spec_idx];
    if (!std::isfinite(v) || v < sp.lo || v > sp.hi) return false;
    // base_qty（全局与 per-contract 共用同一 spec_idx）必须是 >=1 整数手：拒绝小数手/0手
    if (spec_idx == HP_BASE_QTY && std::floor(v) != v) return false;
    return true;
}

const char* hotLiveActionStr(uint32_t cmd_type)
{
    switch (cmd_type)
    {
        case HLC_SET_PARAMS: return "set_params";
        case HLC_RESET_TO_BASE: return "reset_to_base";
        case HLC_UNDO_LAST: return "undo_last";
        case HLC_RESTORE_STATE: return "restore_state";
        default: return "init";
    }
}

void initHotBaselineState(HotLiveState& st, const double* base_defaults)
{
    std::memset(&st, 0, sizeof(st));
    if (base_defaults)
        std::memcpy(st.vals, base_defaults, sizeof(double) * HP_COUNT);
}

bool operator==(const HotLiveState& a, const HotLiveState& b)
{
    for (uint32_t i = 0; i < HP_COUNT; ++i)
        if (a.vals[i] != b.vals[i] || a.overridden[i] != b.overridden[i])
            return false;
    for (uint32_t i = 0; i < HP_LIVE_MAX_CONTRACTS; ++i)
    {
        if (a.pc[i].has_bs != b.pc[i].has_bs || a.pc[i].has_bq != b.pc[i].has_bq ||
            a.pc[i].bs != b.pc[i].bs || a.pc[i].bq != b.pc[i].bq)
            return false;
    }
    return true;
}

int32_t findHotCodeIndex(const std::vector<std::string>& codes, const std::string& code)
{
    for (size_t i = 0; i < codes.size() && i < HP_LIVE_MAX_CONTRACTS; ++i)
        if (codes[i] == code)
            return static_cast<int32_t>(i);
    return -1;
}

bool parseHotLiveKey(const std::string& key,
                     const std::vector<std::string>& codes,
                     int32_t& out_spec_idx,
                     int32_t& out_contract_idx,
                     std::string& out_err)
{
    out_spec_idx = -1;
    out_contract_idx = -1;
    if (key.empty() || key.size() > 96)
    {
        out_err = "empty or overlong parameter key";
        return false;
    }
    int32_t sidx = -1;
    if (findFixedSpecByKey(key.data(), key.size(), sidx))
    {
        out_spec_idx = sidx;
        out_contract_idx = -1;
        return true;
    }
    // per-合约形式: "<base_key>.<code>"，第一个 '.' 前是固定键名，后面整体是合约代码（如 CZCE.MA701）
    const size_t dot = key.find('.');
    if (dot != std::string::npos)
    {
        int32_t hs = -1;
        if (findFixedSpecByKey(key.data(), dot, hs) && kHotLiveSpecs[hs].per_contract)
        {
            const std::string code = key.substr(dot + 1);
            const int32_t cidx = findHotCodeIndex(codes, code);
            if (cidx < 0)
            {
                out_err = "unknown contract in key '" + key + "' (not in strategy contracts)";
                return false;
            }
            out_spec_idx = hs;
            out_contract_idx = cidx;
            return true;
        }
    }
    out_err = "unknown parameter key '" + key + "'";
    return false;
}

double effectivePcSpread(const HotLiveState& st, int32_t cidx, const std::string& code,
                         const std::unordered_map<std::string, std::pair<double, double>>& static_ov)
{
    double bs = st.vals[HP_BASE_SPREAD];
    auto sit = static_ov.find(code);
    if (sit != static_ov.end() && sit->second.first > 0)
        bs = sit->second.first;
    if (cidx >= 0 && static_cast<uint32_t>(cidx) < HP_LIVE_MAX_CONTRACTS && st.pc[cidx].has_bs && st.pc[cidx].bs > 0)
        bs = st.pc[cidx].bs;
    return bs;
}

double effectivePcQty(const HotLiveState& st, int32_t cidx, const std::string& code,
                      const std::unordered_map<std::string, std::pair<double, double>>& static_ov)
{
    double bq = st.vals[HP_BASE_QTY];
    auto sit = static_ov.find(code);
    if (sit != static_ov.end() && sit->second.second > 0)
        bq = sit->second.second;
    if (cidx >= 0 && static_cast<uint32_t>(cidx) < HP_LIVE_MAX_CONTRACTS && st.pc[cidx].has_bq && st.pc[cidx].bq > 0)
        bq = st.pc[cidx].bq;
    return bq;
}

bool buildNextHotLiveState(const HotLiveState& cur,
                           const double* base_defaults,
                           const HotLiveCommand& cmd,
                           const HotLiveState* undo_state,
                           bool allow_risk,
                           const std::vector<std::string>& codes,
                           HotLiveState& next,
                           std::string& err_code,
                           std::string& err_msg)
{
    err_code.clear();
    err_msg.clear();
    if (cmd.item_count > HP_LIVE_MAX_ITEMS)
    {
        err_code = "too_many_items";
        err_msg = "batch item count exceeds limit";
        return false;
    }
    const size_t csz = codes.size();

    switch (cmd.type)
    {
        case HLC_SET_PARAMS:
        {
            if (cmd.item_count == 0)
            {
                err_code = "empty_batch";
                err_msg = "set_params requires non-empty values";
                return false;
            }
            next = cur;
            for (uint32_t i = 0; i < cmd.item_count; ++i)
            {
                if (!applyOneSetItem(next, cmd.items[i], codes, err_code, err_msg))
                    return false;
            }
            break;
        }
        case HLC_RESET_TO_BASE:
        {
            next = cur;
            if (cmd.item_count == 0)
            {
                initHotBaselineState(next, base_defaults);
            }
            else
            {
                for (uint32_t i = 0; i < cmd.item_count; ++i)
                {
                    const HotLiveItem& it = cmd.items[i];
                    if (!validFixedIdxAndPc(it.spec_idx, it.contract_idx, csz, true, err_code, err_msg))
                        return false;
                    if (it.contract_idx < 0)
                    {
                        next.vals[it.spec_idx] = base_defaults[it.spec_idx];
                        next.overridden[it.spec_idx] = 0;
                    }
                    else
                    {
                        HotPcSlot& slot = next.pc[it.contract_idx];
                        if (it.spec_idx == HP_BASE_SPREAD) { slot.bs = 0; slot.has_bs = 0; }
                        else { slot.bq = 0; slot.has_bq = 0; }
                    }
                }
            }
            break;
        }
        case HLC_UNDO_LAST:
        {
            if (!undo_state)
            {
                err_code = "no_undo";
                err_msg = "no previous applied batch to undo";
                return false;
            }
            next = *undo_state;
            break;
        }
        case HLC_RESTORE_STATE:
        {
            initHotBaselineState(next, base_defaults);
            for (uint32_t i = 0; i < cmd.item_count; ++i)
            {
                if (!applyOneSetItem(next, cmd.items[i], codes, err_code, err_msg))
                    return false;
            }
            break;
        }
        default:
        {
            err_code = "bad_cmd";
            err_msg = "unsupported hot param command type";
            return false;
        }
    }

    // 只校验显式覆盖值的边界（静态基线可能含合法配置哨兵如 protect_ticks=-1，不得因基线值误拒 reset/undo）
    for (uint32_t i = 0; i < HP_COUNT; ++i)
    {
        const double v = next.vals[i];
        if (!std::isfinite(v))
        {
            err_code = "bounds";
            err_msg = std::string("non-finite value for ") + kHotLiveSpecs[i].key;
            return false;
        }
        if (next.overridden[i] && !isHotParamValueInBounds(static_cast<int32_t>(i), v))
        {
            err_code = "bounds";
            err_msg = makeHotBoundsErrMsg(static_cast<int32_t>(i), kHotLiveSpecs[i].key, v);
            return false;
        }
    }
    for (size_t c = 0; c < csz && c < HP_LIVE_MAX_CONTRACTS; ++c)
    {
        if (next.pc[c].has_bs && !isHotParamValueInBounds(HP_BASE_SPREAD, next.pc[c].bs))
        {
            err_code = "bounds";
            err_msg = makeHotBoundsErrMsg(HP_BASE_SPREAD, itemDisplayKey(HP_BASE_SPREAD, static_cast<int32_t>(c), codes), next.pc[c].bs);
            return false;
        }
        if (next.pc[c].has_bq && !isHotParamValueInBounds(HP_BASE_QTY, next.pc[c].bq))
        {
            err_code = "bounds";
            err_msg = makeHotBoundsErrMsg(HP_BASE_QTY, itemDisplayKey(HP_BASE_QTY, static_cast<int32_t>(c), codes), next.pc[c].bq);
            return false;
        }
    }

    // risk_tier=1 敞口敏感保护（allowRiskHotUpdate）：
    // - set_params / restore_state：任何 risk_tier 键值变化且 !allow_risk 一律拒绝（幂等不变放行）；
    // - reset_to_base：唯一豁免（严格收敛回静态基线，由 executeLiveCommand 打 WARN 审计）；
    // - undo_last：纯状态转移函数保留预览能力（兼容既有纯函数契约），生产唯一执行器 executeLiveCommand 用同一谓词拦截。
    if (cmd.type != HLC_UNDO_LAST && hotLiveRiskChangeForbidden(cur, next, cmd.type, allow_risk))
    {
        for (uint32_t i = 0; i < HP_COUNT; ++i)
        {
            if (kHotLiveSpecs[i].risk_tier && next.vals[i] != cur.vals[i])
            {
                err_code = "risk_forbidden";
                err_msg = std::string("param '") + kHotLiveSpecs[i].key +
                          "' is risk-sensitive (risk_tier=1); enable params.hotparam.allowRiskHotUpdate to modify";
                return false;
            }
        }
    }
    return true;
}

bool hotLiveRiskChangeForbidden(const HotLiveState& cur,
                                const HotLiveState& next,
                                uint32_t cmd_type,
                                bool allow_risk)
{
    if (allow_risk || cmd_type == HLC_RESET_TO_BASE) return false;
    for (uint32_t i = 0; i < HP_COUNT; ++i)
    {
        if (kHotLiveSpecs[i].risk_tier && next.vals[i] != cur.vals[i])
            return true;
    }
    return false;
}

bool checkHotLiveHardGates(const HotLiveState& st,
                           std::string& err_code,
                           std::string& err_msg)
{
    err_code.clear();
    err_msg.clear();
    for (uint32_t i = 0; i < HP_COUNT; ++i)
    {
        const double v = st.vals[i];
        if (!std::isfinite(v))
        {
            err_code = "bounds";
            err_msg = std::string("non-finite value for ") + kHotLiveSpecs[i].key;
            return false;
        }
        if (st.overridden[i] && !isHotParamValueInBounds(static_cast<int32_t>(i), v))
        {
            err_code = "bounds";
            err_msg = makeHotBoundsErrMsg(static_cast<int32_t>(i), kHotLiveSpecs[i].key, v);
            return false;
        }
    }
    for (uint32_t c = 0; c < HP_LIVE_MAX_CONTRACTS; ++c)
    {
        if (st.pc[c].has_bs && !isHotParamValueInBounds(HP_BASE_SPREAD, st.pc[c].bs))
        {
            err_code = "bounds";
            err_msg = makeHotBoundsErrMsg(HP_BASE_SPREAD, std::string("base_spread[pc=") + std::to_string(c) + "]", st.pc[c].bs);
            return false;
        }
        if (st.pc[c].has_bq && !isHotParamValueInBounds(HP_BASE_QTY, st.pc[c].bq))
        {
            err_code = "bounds";
            err_msg = makeHotBoundsErrMsg(HP_BASE_QTY, std::string("base_qty[pc=") + std::to_string(c) + "]", st.pc[c].bq);
            return false;
        }
    }

    // 硬交叉门（与 executeLiveCommand 共用本函数，快照恢复同样执行，防止 lo>hi 进入 std::clamp 触发 UB）
    if (st.vals[HP_MIN_SPREAD_MULT] > st.vals[HP_MAX_SPREAD_MULT])
    {
        err_code = "cross_check";
        err_msg = "min_spread_mult > max_spread_mult (GLFT spread clamp inversion)";
        return false;
    }
    const double fullWidth = st.vals[HP_BASE_SPREAD] * st.vals[HP_MIN_SPREAD_MULT];
    if (!std::isfinite(fullWidth) || fullWidth + 1e-9 < 1.0)
    {
        err_code = "cross_check";
        char b[224];
        std::snprintf(b, sizeof(b),
                      "base_spread * min_spread_mult = %.10g < 1.0 tick: minimum full spread width must be >= 1 tick (base_spread=%.10g, min_spread_mult=%.10g)",
                      fullWidth, st.vals[HP_BASE_SPREAD], st.vals[HP_MIN_SPREAD_MULT]);
        err_msg = b;
        return false;
    }
    if (st.vals[HP_CONFIDENCE_WEIGHT_MIN] > st.vals[HP_CONFIDENCE_WEIGHT_MAX])
    {
        err_code = "cross_check";
        err_msg = "confidence_weight_min > confidence_weight_max (weight interpolation inversion)";
        return false;
    }
    return true;
}

void buildHotStateDiff(const HotLiveState& cur,
                       const HotLiveState& next,
                       const std::unordered_map<std::string, std::pair<double, double>>& static_ov,
                       const std::vector<std::string>& codes,
                       HotLiveAck& ack)
{
    ack.diff_total = 0;
    ack.diff_count = 0;
    ack.diff_truncated = 0;
    for (uint32_t i = 0; i < HP_COUNT; ++i)
    {
        if (cur.vals[i] != next.vals[i] || cur.overridden[i] != next.overridden[i])
        {
            HotDiffEntry e;
            e.spec_idx = static_cast<int32_t>(i);
            e.contract_idx = -1;
            e.old_v = cur.vals[i];
            e.new_v = next.vals[i];
            e.was_overridden = cur.overridden[i];
            e.now_overridden = next.overridden[i];
            appendDiff(ack, e);
        }
    }
    const size_t cn = std::min<size_t>(codes.size(), HP_LIVE_MAX_CONTRACTS);
    for (size_t c = 0; c < cn; ++c)
    {
        const int32_t ci = static_cast<int32_t>(c);
        const bool bsChanged = (cur.pc[c].has_bs != next.pc[c].has_bs ||
                                (cur.pc[c].has_bs && cur.pc[c].bs != next.pc[c].bs));
        if (bsChanged)
        {
            HotDiffEntry e;
            e.spec_idx = HP_BASE_SPREAD;
            e.contract_idx = ci;
            e.old_v = effectivePcSpread(cur, ci, codes[c], static_ov);
            e.new_v = effectivePcSpread(next, ci, codes[c], static_ov);
            e.was_overridden = cur.pc[c].has_bs;
            e.now_overridden = next.pc[c].has_bs;
            appendDiff(ack, e);
        }
        const bool bqChanged = (cur.pc[c].has_bq != next.pc[c].has_bq ||
                                (cur.pc[c].has_bq && cur.pc[c].bq != next.pc[c].bq));
        if (bqChanged)
        {
            HotDiffEntry e;
            e.spec_idx = HP_BASE_QTY;
            e.contract_idx = ci;
            e.old_v = effectivePcQty(cur, ci, codes[c], static_ov);
            e.new_v = effectivePcQty(next, ci, codes[c], static_ov);
            e.was_overridden = cur.pc[c].has_bq;
            e.now_overridden = next.pc[c].has_bq;
            appendDiff(ack, e);
        }
    }
}

std::string encodeHotStateSnapshot(const HotLiveState& st,
                                  const std::vector<std::string>& codes,
                                  const char* sid,
                                  uint64_t version,
                                  uint64_t wall_ms,
                                  const char* last_actor,
                                  const char* last_reason)
{
    rj::StringBuffer sb;
    rj::Writer<rj::StringBuffer> w(sb);
    w.StartObject();
    writeK(w, "schema_version"); w.Int(1);
    writeK(w, "sid"); w.String(sid ? sid : "");
    writeK(w, "version"); w.Uint64(version);
    writeK(w, "updated_wall_ms"); w.Uint64(wall_ms);
    writeK(w, "last_actor"); w.String(last_actor ? last_actor : "");
    writeK(w, "last_reason"); w.String(last_reason ? last_reason : "");

    writeK(w, "fixed");
    w.StartObject();
    for (uint32_t i = 0; i < HP_COUNT; ++i)
    {
        if (!st.overridden[i]) continue;
        writeK(w, kHotLiveSpecs[i].key);
        w.Double(safeD(st.vals[i]));
    }
    w.EndObject();

    writeK(w, "per_contract");
    w.StartObject();
    const size_t cn = std::min<size_t>(codes.size(), HP_LIVE_MAX_CONTRACTS);
    for (size_t c = 0; c < cn; ++c)
    {
        if (!st.pc[c].has_bs && !st.pc[c].has_bq) continue;
        w.Key(codes[c].c_str(), static_cast<rj::SizeType>(codes[c].size()));
        w.StartObject();
        if (st.pc[c].has_bs) { writeK(w, "base_spread"); w.Double(safeD(st.pc[c].bs)); }
        if (st.pc[c].has_bq) { writeK(w, "base_qty"); w.Double(safeD(st.pc[c].bq)); }
        w.EndObject();
    }
    w.EndObject();
    w.EndObject();
    return std::string(sb.GetString(), sb.GetSize());
}

bool decodeHotStateSnapshot(const std::string& text,
                            const std::string& expected_sid,
                            const std::vector<std::string>& codes,
                            const double* base_defaults,
                            HotLiveState& out_st,
                            uint64_t& out_version,
                            std::vector<std::string>& warnings,
                            std::string& fatal_err)
{
    warnings.clear();
    fatal_err.clear();
    rj::Document d;
    d.Parse(text.c_str(), text.size());
    if (d.HasParseError() || !d.IsObject())
    {
        fatal_err = "snapshot is not valid JSON object";
        return false;
    }
    if (!d.HasMember("schema_version") || !d["schema_version"].IsInt() || d["schema_version"].GetInt() != 1)
    {
        fatal_err = "unsupported or missing schema_version (expect 1)";
        return false;
    }
    if (!d.HasMember("sid") || !d["sid"].IsString())
    {
        fatal_err = "missing or invalid sid in snapshot";
        return false;
    }
    const std::string sid = d["sid"].GetString();
    if (!expected_sid.empty() && sid != expected_sid)
    {
        fatal_err = "snapshot sid mismatch: file sid=" + sid + " expected=" + expected_sid;
        return false;
    }
    out_version = 1;
    if (d.HasMember("version") && d["version"].IsUint64())
        out_version = d["version"].GetUint64();
    else if (d.HasMember("version") && d["version"].IsUint())
        out_version = d["version"].GetUint();
    if (out_version == 0) out_version = 1;

    initHotBaselineState(out_st, base_defaults);

    if (d.HasMember("fixed"))
    {
        if (!d["fixed"].IsObject())
        {
            warnings.push_back("snapshot 'fixed' is not an object; skipped");
        }
        else
        {
            for (auto it = d["fixed"].MemberBegin(); it != d["fixed"].MemberEnd(); ++it)
            {
                const char* kn = it->name.GetString();
                const size_t klen = it->name.GetStringLength();
                int32_t sidx = -1;
                if (!findFixedSpecByKey(kn, klen, sidx))
                {
                    warnings.push_back(std::string("snapshot fixed key '") + std::string(kn, klen) + "' not in registry; skipped");
                    continue;
                }
                if (!it->value.IsNumber())
                {
                    warnings.push_back(std::string("snapshot fixed key '") + kn + "' not numeric; skipped");
                    continue;
                }
                const double v = it->value.GetDouble();
                if (!isHotParamValueInBounds(sidx, v))
                {
                    warnings.emplace_back("snapshot fixed '" +
                                          makeHotBoundsErrMsg(sidx, std::string(kn, klen), v) + "'; skipped");
                    continue;
                }
                out_st.vals[sidx] = v;
                out_st.overridden[sidx] = 1;
            }
        }
    }

    if (d.HasMember("per_contract"))
    {
        if (!d["per_contract"].IsObject())
        {
            warnings.push_back("snapshot 'per_contract' is not an object; skipped");
        }
        else
        {
            for (auto it = d["per_contract"].MemberBegin(); it != d["per_contract"].MemberEnd(); ++it)
            {
                const std::string code(it->name.GetString(), it->name.GetStringLength());
                const int32_t cidx = findHotCodeIndex(codes, code);
                if (cidx < 0)
                {
                    warnings.push_back("snapshot per_contract code '" + code + "' not in current contracts; skipped");
                    continue;
                }
                if (!it->value.IsObject())
                {
                    warnings.push_back("snapshot per_contract entry for '" + code + "' is not object; skipped");
                    continue;
                }
                const rj::Value& obj = it->value;
                struct PcField { const char* k; int32_t sidx; bool is_bs; };
                static const PcField fields[2] = {
                    {"base_spread", HP_BASE_SPREAD, true},
                    {"base_qty", HP_BASE_QTY, false},
                };
                for (const auto& f : fields)
                {
                    if (!obj.HasMember(f.k)) continue;
                    const rj::Value& fv = obj[f.k];
                    const double v = fv.IsNumber() ? fv.GetDouble() : 0.0;
                    if (!fv.IsNumber() || !isHotParamValueInBounds(f.sidx, v))
                    {
                        warnings.emplace_back("snapshot per_contract invalid: " +
                                              makeHotBoundsErrMsg(f.sidx, std::string(f.k) + "." + code, fv.IsNumber() ? v : -1.0) +
                                              "; skipped");
                        continue;
                    }
                    if (f.is_bs) { out_st.pc[cidx].bs = v; out_st.pc[cidx].has_bs = 1; }
                    else { out_st.pc[cidx].bq = v; out_st.pc[cidx].has_bq = 1; }
                }
            }
        }
    }
    return true;
}

std::string formatHotAckJson(const HotLiveAck& ack, const std::vector<std::string>& codes)
{
    rj::StringBuffer sb;
    rj::Writer<rj::StringBuffer> w(sb);
    w.StartObject();
    writeK(w, "type"); w.String("param_ack");
    writeK(w, "cmd_seq"); w.Uint64(ack.cmd_seq);
    writeK(w, "req_id"); w.String(ack.req_id);
    writeK(w, "ok"); w.Bool(ack.ok != 0);
    writeK(w, "dry_run"); w.Bool(ack.dry_run != 0);
    writeK(w, "changed"); w.Bool(ack.changed != 0);
    writeK(w, "code"); w.String(ack.code);
    writeK(w, "message"); w.String(ack.message);
    writeK(w, "version"); w.Uint64(ack.version);
    writeK(w, "ts"); w.Uint64(ack.wall_ms);
    writeK(w, "apply_us"); w.Double(safeD(ack.apply_us));
    writeK(w, "diff_total"); w.Uint64(ack.diff_total);
    writeK(w, "diff_truncated"); w.Bool(ack.diff_truncated != 0);
    writeK(w, "diff");
    w.StartArray();
    for (uint32_t i = 0; i < ack.diff_count && i < HP_LIVE_ACK_MAX_DIFF; ++i)
    {
        const HotDiffEntry& e = ack.diff[i];
        w.StartObject();
        if (e.spec_idx >= 0 && e.spec_idx < static_cast<int32_t>(HP_COUNT))
        {
            writeK(w, "key"); w.String(kHotLiveSpecs[e.spec_idx].key);
            writeK(w, "param"); w.String(kHotLiveSpecs[e.spec_idx].key);
            if (e.contract_idx >= 0 && static_cast<size_t>(e.contract_idx) < codes.size())
            {
                writeK(w, "code"); w.String(codes[e.contract_idx].c_str());
                writeK(w, "full_key"); w.String((std::string(kHotLiveSpecs[e.spec_idx].key) + "." + codes[e.contract_idx]).c_str());
            }
            else
            {
                writeK(w, "full_key"); w.String(kHotLiveSpecs[e.spec_idx].key);
            }
        }
        writeK(w, "old"); w.Double(safeD(e.old_v));
        writeK(w, "new"); w.Double(safeD(e.new_v));
        writeK(w, "was_overridden"); w.Bool(e.was_overridden != 0);
        writeK(w, "overridden"); w.Bool(e.now_overridden != 0);
        w.EndObject();
    }
    w.EndArray();
    writeK(w, "warnings");
    w.StartArray();
    for (uint32_t i = 0; i < ack.warn_count && i < HP_LIVE_MAX_WARNS; ++i)
        w.String(ack.warnings[i]);
    w.EndArray();
    w.EndObject();
    return std::string(sb.GetString(), sb.GetSize());
}

std::string formatHotParamStateJson(const FutuUiParamStatePOD& p, const char* sid)
{
    rj::StringBuffer sb;
    rj::Writer<rj::StringBuffer> w(sb);
    w.StartObject();
    writeK(w, "type"); w.String("param_state");
    writeK(w, "sid"); w.String(sid ? sid : "");
    writeK(w, "version"); w.Uint64(p.version);
    writeK(w, "persisted_version"); w.Uint64(p.persisted_version);
    writeK(w, "persisted"); w.Bool(p.persisted_version >= p.version);
    writeK(w, "ts"); w.Uint64(p.wall_ms);
    writeK(w, "can_undo"); w.Bool(p.can_undo != 0);
    writeK(w, "undo_is_redo"); w.Bool(p.undo_is_redo != 0);
    writeK(w, "allow_risk"); w.Bool(p.allow_risk != 0);
    writeK(w, "control_enabled"); w.Bool(p.control_enabled != 0);
    writeK(w, "last_apply_us"); w.Double(safeD(p.last_apply_us));
    writeK(w, "max_apply_us"); w.Double(safeD(p.max_apply_us));

    writeK(w, "params");
    w.StartArray();
    for (uint32_t i = 0; i < HP_COUNT; ++i)
    {
        const HotLiveSpec& sp = kHotLiveSpecs[i];
        w.StartObject();
        writeK(w, "id"); w.Uint(sp.id);
        writeK(w, "key"); w.String(sp.key);
        writeK(w, "value"); w.Double(safeD(p.st.vals[i]));
        writeK(w, "base"); w.Double(safeD(p.base_defaults[i]));
        writeK(w, "overridden"); w.Bool(p.st.overridden[i] != 0);
        writeK(w, "lo"); w.Double(sp.lo);
        writeK(w, "hi"); w.Double(sp.hi);
        writeK(w, "unit"); w.String(sp.unit);
        writeK(w, "group"); w.String(sp.group);
        writeK(w, "risk_tier"); w.Int(sp.risk_tier);
        writeK(w, "per_contract"); w.Int(sp.per_contract);
        w.EndObject();
    }
    w.EndArray();

    writeK(w, "per_contract");
    w.StartArray();
    const uint32_t cn = std::min<uint32_t>(p.contract_count, HP_LIVE_MAX_CONTRACTS);
    for (uint32_t c = 0; c < cn; ++c)
    {
        w.StartObject();
        writeK(w, "code"); w.String(p.codes[c]);
        writeK(w, "base_spread");
        w.StartObject();
        {
            const double stc = p.static_pc_bs[c];
            const double glob = p.st.vals[HP_BASE_SPREAD];
            const double val = (p.st.pc[c].has_bs && p.st.pc[c].bs > 0) ? p.st.pc[c].bs : (stc > 0 ? stc : glob);
            const double fallback = (stc > 0) ? stc : glob; // 清除该合约覆盖后的回落值（含当前全局生效值）
            const double sbase = (stc > 0) ? stc : p.base_defaults[HP_BASE_SPREAD];
            writeK(w, "value"); w.Double(safeD(val));
            writeK(w, "fallback"); w.Double(safeD(fallback));
            writeK(w, "static_base"); w.Double(safeD(sbase));
            writeK(w, "global_value"); w.Double(safeD(glob));
            writeK(w, "overridden"); w.Bool(p.st.pc[c].has_bs != 0);
        }
        w.EndObject();
        writeK(w, "base_qty");
        w.StartObject();
        {
            const double stc = p.static_pc_bq[c];
            const double glob = p.st.vals[HP_BASE_QTY];
            const double val = (p.st.pc[c].has_bq && p.st.pc[c].bq > 0) ? p.st.pc[c].bq : (stc > 0 ? stc : glob);
            const double fallback = (stc > 0) ? stc : glob;
            const double sbase = (stc > 0) ? stc : p.base_defaults[HP_BASE_QTY];
            writeK(w, "value"); w.Double(safeD(val));
            writeK(w, "fallback"); w.Double(safeD(fallback));
            writeK(w, "static_base"); w.Double(safeD(sbase));
            writeK(w, "global_value"); w.Double(safeD(glob));
            writeK(w, "overridden"); w.Bool(p.st.pc[c].has_bq != 0);
        }
        w.EndObject();
        w.EndObject();
    }
    w.EndArray();
    w.EndObject();
    return std::string(sb.GetString(), sb.GetSize());
}

std::string formatHotAuditJsonLine(const HotPersistJob& job,
                                  const std::vector<std::string>& codes,
                                  uint32_t type)
{
    rj::StringBuffer sb;
    rj::Writer<rj::StringBuffer> w(sb);
    w.StartObject();
    writeK(w, "ts"); w.Uint64(job.wall_ms);
    writeK(w, "version"); w.Uint64(job.version);
    writeK(w, "action"); w.String(hotLiveActionStr(type));
    writeK(w, "by"); w.String(job.source[0] ? job.source : "ui");
    writeK(w, "actor"); w.String(job.actor);
    writeK(w, "reason"); w.String(job.reason);
    if (job.ref_version > 0) { writeK(w, "ref_version"); w.Uint64(job.ref_version); }
    writeK(w, "diff_total"); w.Uint64(job.diff_total);
    writeK(w, "diff");
    w.StartArray();
    for (uint32_t i = 0; i < job.diff_count && i < HP_LIVE_ACK_MAX_DIFF; ++i)
    {
        const HotDiffEntry& e = job.diff[i];
        w.StartObject();
        if (e.spec_idx >= 0 && e.spec_idx < static_cast<int32_t>(HP_COUNT))
        {
            std::string fk = itemDisplayKey(e.spec_idx, e.contract_idx, codes);
            writeK(w, "key"); w.String(fk.c_str());
        }
        writeK(w, "old"); w.Double(safeD(e.old_v));
        writeK(w, "new"); w.Double(safeD(e.new_v));
        w.EndObject();
    }
    w.EndArray();
    w.EndObject();
    return std::string(sb.GetString(), sb.GetSize());
}

bool hotReadTextFile(const std::string& path, std::string& out, size_t max_bytes)
{
    out.clear();
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f.is_open()) return false;
    const std::streamsize sz = f.tellg();
    if (sz < 0 || static_cast<size_t>(sz) > max_bytes) return false;
    f.seekg(0, std::ios::beg);
    std::string buf(static_cast<size_t>(sz), '\0');
    if (sz > 0 && !f.read(&buf[0], sz)) return false;
    out.swap(buf);
    return true;
}

bool hotAtomicWriteTextFile(const std::string& path, const std::string& content)
{
    static std::atomic<uint64_t> s_seq{0};
    const std::string tmp = path + ".tmp." + std::to_string(static_cast<long long>(::getpid())) +
                            "." + std::to_string(s_seq.fetch_add(1, std::memory_order_relaxed));
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0640);
    if (fd < 0) return false;

    size_t off = 0;
    bool ok = true;
    while (off < content.size())
    {
        ssize_t n = ::write(fd, content.data() + off, content.size() - off);
        if (n > 0) { off += static_cast<size_t>(n); continue; }
        if (n < 0 && errno == EINTR) continue;
        ok = false;
        break;
    }
    if (ok && ::fsync(fd) != 0) ok = false;
    if (::close(fd) != 0) ok = false;
    if (!ok)
    {
        ::unlink(tmp.c_str());
        return false;
    }
    if (::rename(tmp.c_str(), path.c_str()) != 0)
    {
        ::unlink(tmp.c_str());
        return false;
    }

    // 持久化目录项（best-effort，失败不回滚已完成的原子替换）
    const size_t slash = path.find_last_of('/');
    const std::string dir = (slash == std::string::npos) ? "." : path.substr(0, slash);
    const int dfd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd >= 0)
    {
        ::fsync(dfd);
        ::close(dfd);
    }
    return true;
}


namespace
{

bool readJsonU64(const rj::Value& v, uint64_t& out)
{
    if (v.IsUint64()) { out = v.GetUint64(); return true; }
    if (v.IsUint()) { out = v.GetUint(); return true; }
    if (v.IsInt64() && v.GetInt64() >= 0) { out = static_cast<uint64_t>(v.GetInt64()); return true; }
    if (v.IsInt() && v.GetInt() >= 0) { out = static_cast<uint64_t>(v.GetInt()); return true; }
    return false;
}

void fillReqIdFromJson(const rj::Document& d, char* dst, size_t cap)
{
    dst[0] = '\0';
    if (!d.HasMember("req_id")) return;
    const rj::Value& v = d["req_id"];
    if (v.IsString())
    {
        copyCStr(dst, cap, v.GetString());
    }
    else if (v.IsUint64())
    {
        std::snprintf(dst, cap, "%llu", static_cast<unsigned long long>(v.GetUint64()));
    }
    else if (v.IsInt64())
    {
        std::snprintf(dst, cap, "%lld", static_cast<long long>(v.GetInt64()));
    }
}

bool parseNumericField(const rj::Value& obj, const char* field, int32_t sidx,
                       std::vector<HotLiveItem>& items, std::string& ec, std::string& em)
{
    if (!obj.HasMember(field)) return true;
    const rj::Value& fv = obj[field];
    if (!fv.IsNumber())
    {
        ec = "bad_value";
        em = std::string("field '") + field + "' must be numeric";
        return false;
    }
    const double v = fv.GetDouble();
    if (!isHotParamValueInBounds(sidx, v))
    {
        ec = "bounds";
        em = makeHotBoundsErrMsg(sidx, field, v);
        return false;
    }
    if (items.size() >= HP_LIVE_MAX_ITEMS)
    {
        ec = "too_many_items";
        em = "too many items in one batch";
        return false;
    }
    HotLiveItem it;
    it.spec_idx = sidx;
    it.contract_idx = -1;
    it.value = v;
    items.push_back(it);
    return true;
}

} // namespace

bool parseHotLiveCommandJson(const char* json, size_t len,
                             uint64_t conn_id,
                             const std::vector<std::string>& codes,
                             HotLiveCommand& out,
                             std::string& err_code,
                             std::string& err_msg)
{
    out = HotLiveCommand{};
    out.conn_id = conn_id;
    copyCStr(out.actor, sizeof(out.actor), "unknown");
    copyCStr(out.source, sizeof(out.source), "ui");
    err_code.clear();
    err_msg.clear();

    rj::Document d;
    d.Parse(json, len);
    if (d.HasParseError() || !d.IsObject())
    {
        err_code = "bad_request";
        err_msg = "command is not a valid JSON object";
        return false;
    }

    if (d.HasMember("cmd_seq"))
    {
        uint64_t cs = 0;
        if (readJsonU64(d["cmd_seq"], cs)) out.cmd_seq = cs;
    }
    else if (d.HasMember("cmdSeq"))
    {
        uint64_t cs = 0;
        if (readJsonU64(d["cmdSeq"], cs)) out.cmd_seq = cs;
    }
    fillReqIdFromJson(d, out.req_id, sizeof(out.req_id));
    if (d.HasMember("actor") && d["actor"].IsString() && d["actor"].GetString()[0] != '\0')
        copyCStr(out.actor, sizeof(out.actor), d["actor"].GetString());
    if (d.HasMember("reason") && d["reason"].IsString())
        copyCStr(out.reason, sizeof(out.reason), d["reason"].GetString());
    if (d.HasMember("source") && d["source"].IsString())
        copyCStr(out.source, sizeof(out.source), d["source"].GetString());
    if (d.HasMember("dry_run") && d["dry_run"].IsBool() && d["dry_run"].GetBool())
        out.flags |= HLF_DRY_RUN;
    if (d.HasMember("ref_version"))
    {
        uint64_t rv = 0;
        if (readJsonU64(d["ref_version"], rv)) out.ref_version = rv;
    }
    else if (d.HasMember("target_version"))
    {
        uint64_t rv = 0;
        if (readJsonU64(d["target_version"], rv)) out.ref_version = rv;
    }

    if (!d.HasMember("cmd") || !d["cmd"].IsString())
    {
        err_code = "unknown_cmd";
        err_msg = "missing cmd verb";
        return false;
    }
    const std::string verb = d["cmd"].GetString();

    std::vector<HotLiveItem> items;
    items.reserve(16);

    if (verb == "set_params")
    {
        out.type = HLC_SET_PARAMS;
        if (!d.HasMember("values") || !d["values"].IsObject())
        {
            err_code = "bad_request";
            err_msg = "set_params requires 'values' object";
            return false;
        }
        for (auto it = d["values"].MemberBegin(); it != d["values"].MemberEnd(); ++it)
        {
            const std::string key(it->name.GetString(), it->name.GetStringLength());
            int32_t sidx = -1, cidx = -1;
            std::string kerr;
            if (!parseHotLiveKey(key, codes, sidx, cidx, kerr))
            {
                err_code = "unknown_key";
                err_msg = kerr;
                return false;
            }
            if (!it->value.IsNumber())
            {
                err_code = "bad_value";
                err_msg = "value for '" + key + "' must be numeric";
                return false;
            }
            const double v = it->value.GetDouble();
            if (!isHotParamValueInBounds(sidx, v))
            {
                err_code = "bounds";
                err_msg = makeHotBoundsErrMsg(sidx, key, v);
                return false;
            }
            if (items.size() >= HP_LIVE_MAX_ITEMS)
            {
                err_code = "too_many_items";
                err_msg = "too many items in one batch";
                return false;
            }
            HotLiveItem hi;
            hi.spec_idx = sidx;
            hi.contract_idx = cidx;
            hi.value = v;
            items.push_back(hi);
        }
        if (items.empty())
        {
            err_code = "empty_batch";
            err_msg = "set_params 'values' must not be empty";
            return false;
        }
    }
    else if (verb == "reset_to_base")
    {
        out.type = HLC_RESET_TO_BASE;
        if (d.HasMember("keys") && !d["keys"].IsNull())
        {
            if (!d["keys"].IsArray())
            {
                err_code = "bad_request";
                err_msg = "reset_to_base 'keys' must be an array of strings (empty array = all)";
                return false;
            }
            for (auto it = d["keys"].Begin(); it != d["keys"].End(); ++it)
            {
                if (!it->IsString())
                {
                    err_code = "bad_request";
                    err_msg = "reset_to_base keys must all be strings";
                    return false;
                }
                const std::string key(it->GetString(), it->GetStringLength());
                int32_t sidx = -1, cidx = -1;
                std::string kerr;
                if (!parseHotLiveKey(key, codes, sidx, cidx, kerr))
                {
                    err_code = "unknown_key";
                    err_msg = kerr;
                    return false;
                }
                if (items.size() >= HP_LIVE_MAX_ITEMS)
                {
                    err_code = "too_many_items";
                    err_msg = "too many keys in reset_to_base";
                    return false;
                }
                HotLiveItem hi;
                hi.spec_idx = sidx;
                hi.contract_idx = cidx;
                hi.value = 0.0;
                items.push_back(hi);
            }
        }
    }
    else if (verb == "undo_last")
    {
        out.type = HLC_UNDO_LAST;
    }
    else if (verb == "restore_state")
    {
        out.type = HLC_RESTORE_STATE;
        if (d.HasMember("fixed") && !d["fixed"].IsNull())
        {
            if (!d["fixed"].IsObject())
            {
                err_code = "bad_request";
                err_msg = "restore_state 'fixed' must be an object";
                return false;
            }
            for (auto it = d["fixed"].MemberBegin(); it != d["fixed"].MemberEnd(); ++it)
            {
                const std::string key(it->name.GetString(), it->name.GetStringLength());
                int32_t sidx = -1, cidx = -1;
                std::string kerr;
                if (!parseHotLiveKey(key, codes, sidx, cidx, kerr))
                {
                    err_code = "unknown_key";
                    err_msg = kerr;
                    return false;
                }
                if (cidx != -1)
                {
                    err_code = "bad_key";
                    err_msg = "restore_state 'fixed' entries must be global parameter keys without contract suffix";
                    return false;
                }
                HotLiveItem tmpIt;
                tmpIt.spec_idx = sidx;
                tmpIt.contract_idx = -1;
                tmpIt.value = it->value.IsNumber() ? it->value.GetDouble() : 0.0;
                if (!it->value.IsNumber() || !isHotParamValueInBounds(sidx, tmpIt.value))
                {
                    err_code = "bounds";
                    err_msg = it->value.IsNumber()
                        ? makeHotBoundsErrMsg(sidx, key, tmpIt.value)
                        : ("restore_state fixed value missing or non-numeric for '" + key + "'");
                    return false;
                }
                if (items.size() >= HP_LIVE_MAX_ITEMS)
                {
                    err_code = "too_many_items";
                    err_msg = "too many items in restore_state";
                    return false;
                }
                items.push_back(tmpIt);
            }
        }
        if (d.HasMember("per_contract") && !d["per_contract"].IsNull())
        {
            if (!d["per_contract"].IsObject())
            {
                err_code = "bad_request";
                err_msg = "restore_state 'per_contract' must be an object";
                return false;
            }
            for (auto it = d["per_contract"].MemberBegin(); it != d["per_contract"].MemberEnd(); ++it)
            {
                const std::string code(it->name.GetString(), it->name.GetStringLength());
                const int32_t cidx = findHotCodeIndex(codes, code);
                if (cidx < 0)
                {
                    err_code = "unknown_key";
                    err_msg = "restore_state unknown contract '" + code + "'";
                    return false;
                }
                if (!it->value.IsObject())
                {
                    err_code = "bad_request";
                    err_msg = "restore_state per_contract entry for '" + code + "' must be an object";
                    return false;
                }
                size_t startIdx = items.size();
                if (!parseNumericField(it->value, "base_spread", HP_BASE_SPREAD, items, err_code, err_msg) ||
                    !parseNumericField(it->value, "base_qty", HP_BASE_QTY, items, err_code, err_msg))
                    return false;
                for (size_t k = startIdx; k < items.size(); ++k)
                    items[k].contract_idx = cidx;
            }
        }
    }
    else
    {
        err_code = "unknown_cmd";
        err_msg = "unrecognized hot param command verb";
        return false;
    }

    out.item_count = static_cast<uint32_t>(items.size());
    for (uint32_t i = 0; i < out.item_count && i < HP_LIVE_MAX_ITEMS; ++i)
        out.items[i] = items[i];
    return true;
}


std::string upsertUiBridgeRegistryJson(const std::string& existing_text,
                                       const char* sid, uint16_t port, int pid, const char* anchor_code,
                                       bool (*is_pid_alive)(int))
{
    rj::Document d;
    if (!existing_text.empty())
        d.Parse(existing_text.c_str(), existing_text.size());
    if (existing_text.empty() || d.HasParseError() || !d.IsObject() || !d.HasMember("strategies") || !d["strategies"].IsArray())
    {
        d.SetObject();
        d.RemoveAllMembers();
        d.AddMember("version", 1, d.GetAllocator());
        rj::Value arr(rj::kArrayType);
        d.AddMember("strategies", arr, d.GetAllocator());
    }

    // 收集现有合法且存活、且非当前 sid/port 冲突的条目（拷贝到 std::vector 避免 Document 重分配后迭代器失效）
    struct Ent { std::string sid; uint32_t port; int pid; std::string anchor; };
    std::vector<Ent> keep;
    const rj::Value& arr = d["strategies"];
    for (rj::SizeType i = 0; i < arr.Size(); ++i)
    {
        const rj::Value& it = arr[i];
        if (!it.IsObject() || !it.HasMember("sid") || !it["sid"].IsString() ||
            !it.HasMember("port") || !it["port"].IsUint() || !it.HasMember("pid") || !it["pid"].IsInt())
            continue;
        const std::string esid = it["sid"].GetString();
        const uint32_t eport = it["port"].GetUint();
        const int epid = it["pid"].GetInt();
        if (esid == (sid ? sid : "") || static_cast<int>(eport) == static_cast<int>(port))
            continue;
        if (epid <= 0 || (is_pid_alive && !is_pid_alive(epid)))
            continue;
        Ent e;
        e.sid = esid; e.port = eport; e.pid = epid;
        if (it.HasMember("anchor_code") && it["anchor_code"].IsString())
            e.anchor = it["anchor_code"].GetString();
        keep.push_back(e);
    }
    {
        Ent self_e{sid ? sid : "", port, pid, anchor_code ? anchor_code : ""};
        keep.push_back(self_e);
    }

    rj::Document out;
    out.SetObject();
    out.AddMember("version", 1, out.GetAllocator());
    rj::Value newArr(rj::kArrayType);
    for (const auto& e : keep)
    {
        rj::Value obj(rj::kObjectType);
        rj::Value jsid; jsid.SetString(e.sid.c_str(), static_cast<rj::SizeType>(e.sid.size()), out.GetAllocator());
        rj::Value janchor; janchor.SetString(e.anchor.c_str(), static_cast<rj::SizeType>(e.anchor.size()), out.GetAllocator());
        obj.AddMember("sid", jsid, out.GetAllocator());
        obj.AddMember("port", e.port, out.GetAllocator());
        obj.AddMember("pid", e.pid, out.GetAllocator());
        obj.AddMember("anchor_code", janchor, out.GetAllocator());
        newArr.PushBack(obj, out.GetAllocator());
    }
    out.AddMember("strategies", newArr, out.GetAllocator());

    rj::StringBuffer sb;
    rj::Writer<rj::StringBuffer> w(sb);
    out.Accept(w);
    return std::string(sb.GetString(), sb.GetSize());
}


} // namespace futu
