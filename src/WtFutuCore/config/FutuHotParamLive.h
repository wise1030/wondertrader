/*!
 * \file FutuHotParamLive.h
 * \brief 期货热参新内核（UI 主导 · 单一执行器 + JSON 快照持久化）的纯数据结构与纯函数层
 *
 * 设计来源: docs/design/FUTU_HOTPARAM_REDESIGN_2026-12-23.md（终稿 + 期权对照附录 + tick-to-quote 附录）
 * 关键边界:
 *  - spec_idx 直接复用既有 HotParamIndex (0..HP_COUNT-1, 共 24 个固定参数)，无第二套枚举映射；
 *  - 本头文件内所有状态/命令/回执/快照视图结构均为纯定长 trivially-copyable POD，
 *    可安全 memcpy 进 SeqLock 槽或在栈上拷贝；锁内状态转移与校验不做 JSON 解析、不查 unordered_map、
 *    不做文件 I/O（交叉校验与错误提示会构造少量短生命周期 std::string，仅人工改参低频触发）；
 *  - JSON 编解码与键解析等带字符串/堆分配的工作全部封装为纯函数，只在 IO 线程、后台写盘线程
 *    或单测中调用（绝不在 tick 热路径调用）。
 */
#pragma once

#include <cstdint>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "config/FutuHotParamManager.h" // HotParamIndex / HP_COUNT

namespace futu
{

static constexpr uint32_t HP_LIVE_MAX_CONTRACTS = 64;
static constexpr uint32_t HP_LIVE_MAX_ITEMS = 128;      // 单批最多 24 全局 + 2*合约 覆盖，128 绰绰有余
static constexpr uint32_t HP_LIVE_ACK_MAX_DIFF = 64;    // ack 内联 diff 上限（超出以 diff_total/diff_truncated 如实标注）
static constexpr uint32_t HP_LIVE_MAX_WARNS = 4;

/// 参数描述（融合设计附录借鉴的 ParamDesc：范围/单位/分组/per-合约/risk 分级 + 纯函数编解码）
struct HotLiveSpec
{
    uint32_t id;            ///< 等于 HotParamIndex
    const char* key;        ///< 固定键名，如 "base_spread"
    double lo;              ///< 热参允许下界（闭区间；base_qty 收紧为 >=1.0 且须为整数手）
    double hi;              ///< 允许上界
    const char* unit;       ///< 展示单位
    const char* group;      ///< UI 分组名
    uint8_t per_contract;   ///< 1 = 允许 "<key>.<code>"（仅 base_spread / base_qty）
    uint8_t risk_tier;      ///< 1 = 敞口敏感参数（默认禁 UI/CLI 写，受 allowRiskHotUpdate 门控）
};

const HotLiveSpec* hotLiveSpecs();
const char* hotLiveGroupOrder(size_t idx); // UI 分组展示顺序辅助（见 cpp）

/// 单个合约的 per-合约热参覆盖（由合同 ordinal 索引，未覆盖字段 has_*=0）
struct HotPcSlot
{
    double bs = 0;
    double bq = 0;
    uint8_t has_bs = 0;
    uint8_t has_bq = 0;
};

/// 完整热参内存权威状态（纯 POD）
struct HotLiveState
{
    double vals[HP_COUNT];              ///< 当前生效固定键值（未覆盖键等于启动静态基线）
    uint8_t overridden[HP_COUNT];       ///< 是否为显式覆盖（用于快照 fixed 段与基线徽标）
    HotPcSlot pc[HP_LIVE_MAX_CONTRACTS];
};

bool operator==(const HotLiveState& a, const HotLiveState& b);
inline bool operator!=(const HotLiveState& a, const HotLiveState& b) { return !(a == b); }

static_assert(std::is_trivially_copyable<HotLiveState>::value, "HotLiveState must be trivially copyable");

struct HotLiveItem
{
    int32_t spec_idx = -1;      ///< [0, HP_COUNT)
    int32_t contract_idx = -1;  ///< -1=全局固定键；>=0=合约 ordinal（仅 per_contract=1 的键合法）
    double value = 0;           ///< 目标值（ResetToBase 忽略此字段）
};

static_assert(std::is_trivially_copyable<HotLiveItem>::value, "HotLiveItem must be trivially copyable");

enum HotLiveCmdType : uint32_t
{
    HLC_NONE = 0,
    HLC_SET_PARAMS = 1,     ///< 原子批设置指定键
    HLC_RESET_TO_BASE = 2,  ///< 回落静态基线（item_count==0 表示全部；>0 表示指定键）
    HLC_UNDO_LAST = 3,      ///< 撤回上一批正式变更（恢复 prev 的全部值与覆盖标志）
    HLC_RESTORE_STATE = 4,  ///< 全量覆盖替换（先清空覆盖回基线，再应用 items；供回滚到指定版本/导入状态包）
};

static constexpr uint32_t HLF_DRY_RUN = 1u; // 只预演出 diff 与告警，不改内存/组件/版本/快照

struct HotLiveCommand
{
    uint32_t type = HLC_NONE;
    uint32_t flags = 0;
    uint64_t conn_id = 0;       ///< 发起连接的桥内连接序号（回执路由用，非跨连接全局身份）
    uint64_t cmd_seq = 0;       ///< 调用方关联序号（middleware Future / CLI 匹配回执）
    uint64_t ref_version = 0;   ///< 辅助溯源信息（如 rollback 来源版本号）
    char req_id[64] = {};
    char actor[64] = {};
    char reason[256] = {};
    char source[16] = {};       ///< "ui" | "cli" | "preset" | "import" | "rollback"（默认 "ui"）
    uint32_t item_count = 0;
    HotLiveItem items[HP_LIVE_MAX_ITEMS];
};

static_assert(std::is_trivially_copyable<HotLiveCommand>::value, "HotLiveCommand must be trivially copyable");

struct HotDiffEntry
{
    int32_t spec_idx = -1;
    int32_t contract_idx = -1;  ///< -1=全局键；>=0=该合约 per-合约项（old_v/new_v 为该合约实际生效值）
    double old_v = 0;
    double new_v = 0;
    uint8_t was_overridden = 0;
    uint8_t now_overridden = 0;
};

struct HotLiveAck
{
    uint64_t conn_id = 0;
    uint64_t cmd_seq = 0;
    uint64_t version = 0;
    uint64_t wall_ms = 0;
    double apply_us = 0;        ///< 本批锁内 执行+刷组件+组件回读校验 实测耗时（µs）
    uint32_t diff_total = 0;
    uint32_t diff_count = 0;
    uint8_t ok = 0;
    uint8_t dry_run = 0;
    uint8_t changed = 0;
    uint8_t diff_truncated = 0;
    char code[48] = {};         ///< "ok"/"bounds"/"cross_check"/"risk_forbidden"/"no_undo"/"busy"/"rate_limited"/...
    char message[256] = {};
    char req_id[64] = {};
    HotDiffEntry diff[HP_LIVE_ACK_MAX_DIFF];
    uint32_t warn_count = 0;
    char warnings[HP_LIVE_MAX_WARNS][192];
};

static_assert(std::is_trivially_copyable<HotLiveAck>::value, "HotLiveAck must be trivially copyable");

/// 后台写盘任务（纯 POD，由执行器在锁内投递，后台线程做全部 JSON/格式化/磁盘 I/O）
struct HotPersistJob
{
    HotLiveState state;
    uint64_t version = 0;
    uint64_t wall_ms = 0;
    uint64_t ref_version = 0;
    uint32_t type = 0;
    uint32_t diff_total = 0;
    uint32_t diff_count = 0;
    char actor[64] = {};
    char reason[256] = {};
    char source[16] = {};
    HotDiffEntry diff[HP_LIVE_ACK_MAX_DIFF];
};

static_assert(std::is_trivially_copyable<HotPersistJob>::value, "HotPersistJob must be trivially copyable");

/// UI param_state 消息源数据（SeqLock 在策略线程写一次 memcpy，IO 线程读取后格式化 JSON）
struct FutuUiParamStatePOD
{
    uint64_t version = 0;
    uint64_t persisted_version = 0;
    uint64_t wall_ms = 0;
    double last_apply_us = 0;
    double max_apply_us = 0;
    uint8_t can_undo = 0;
    uint8_t undo_is_redo = 0;      ///< true 表示上一次操作是 Undo，再按同一按钮相当于 Redo 回到撤回前
    uint8_t allow_risk = 0;
    uint8_t control_enabled = 0;
    HotLiveState st;
    double base_defaults[HP_COUNT]; ///< 固定键静态基线（config / coordinator 启动默认值）
    double static_pc_bs[HP_LIVE_MAX_CONTRACTS]; ///< 合约静态配置 baseSpread（未配置/未>0 为 0）
    double static_pc_bq[HP_LIVE_MAX_CONTRACTS]; ///< 合约静态配置 baseQty（未配置/未>0 为 0）
    uint32_t contract_count = 0;
    char codes[HP_LIVE_MAX_CONTRACTS][32];
};

static_assert(std::is_trivially_copyable<FutuUiParamStatePOD>::value, "FutuUiParamStatePOD must be trivially copyable");

// ---------------- 纯状态与键解析函数（无 I/O） ----------------

void initHotBaselineState(HotLiveState& st, const double* base_defaults);

int32_t findHotCodeIndex(const std::vector<std::string>& codes, const std::string& code);

/// 严格解析 "base_spread" 或 "base_spread.CZCE.MA701"：
/// 按第一个 '.' 分割前缀与合约代码（兼容合约代码自带 '.' 如 CZCE.MA701），合约代码必须与 codes 精确匹配。
bool parseHotLiveKey(const std::string& key,
                     const std::vector<std::string>& codes,
                     int32_t& out_spec_idx,
                     int32_t& out_contract_idx,
                     std::string& out_err);

double effectivePcSpread(const HotLiveState& st, int32_t cidx, const std::string& code,
                         const std::unordered_map<std::string, std::pair<double, double>>& static_ov);
double effectivePcQty(const HotLiveState& st, int32_t cidx, const std::string& code,
                      const std::unordered_map<std::string, std::pair<double, double>>& static_ov);

/// 纯状态转移（不改 cur；失败返回 false 并填 err_code/err_msg，next 不被使用）
/// @param undo_state HLC_UNDO_LAST 时的上一批快照（nullptr 且 undo 则返回 no_undo）
/// @param allow_risk false 时拒绝会改变 risk_tier=1 参数值的 set_params / restore_state（reset_to_base 豁免；
///                   生产唯一执行器 executeLiveCommand 对 undo_last 改 risk_tier 值同样拦截，仅 reset_to_base 豁免并记 WARN）
bool buildNextHotLiveState(const HotLiveState& cur,
                           const double* base_defaults,
                           const HotLiveCommand& cmd,
                           const HotLiveState* undo_state,
                           bool allow_risk,
                           const std::vector<std::string>& codes,
                           HotLiveState& next,
                           std::string& err_code,
                           std::string& err_msg);

/// allow_risk 按值变化判定的纯谓词：allow_risk=false 且非 reset_to_base 时，任一 risk_tier=1 键值 next != cur 即返回 true。
/// buildNextHotLiveState（非 undo 类）与生产唯一执行器 executeLiveCommand（全部命令类型，含 undo_last）共用本判定。
bool hotLiveRiskChangeForbidden(const HotLiveState& cur,
                                const HotLiveState& next,
                                uint32_t cmd_type,
                                bool allow_risk);

/// 执行前/快照恢复共用的硬门：显式覆盖键逐键 bounds（含 base_qty 整数手 >=1，per-contract 同检）
/// + 硬交叉门（min_spread_mult <= max_spread_mult、base_spread * min_spread_mult >= 1.0 tick、
/// confidence_weight_min <= confidence_weight_max）。非覆盖静态基线不做 bounds 检查（兼容配置哨兵）。
/// executeLiveCommand 与 initLiveParams 快照恢复均调用本函数，口径完全一致，杜绝 std::clamp(lo>hi) UB。
bool checkHotLiveHardGates(const HotLiveState& st,
                           std::string& err_code,
                           std::string& err_msg);

/// 计算 cur -> next 的差异写入 ack.diff（effective 口径；超出内联上限设置 diff_truncated）
void buildHotStateDiff(const HotLiveState& cur,
                       const HotLiveState& next,
                       const std::unordered_map<std::string, std::pair<double, double>>& static_ov,
                       const std::vector<std::string>& codes,
                       HotLiveAck& ack);

// ---------------- 纯 JSON 编解码与文件原子读写 ----------------

/// 快照编码（fixed 仅写显式覆盖键 overridden[i]=1，未覆盖键留空以跟随 config 基线演进 —— 防期权式全局键永久遮蔽）
std::string encodeHotStateSnapshot(const HotLiveState& st,
                                  const std::vector<std::string>& codes,
                                  const char* sid,
                                  uint64_t version,
                                  uint64_t wall_ms,
                                  const char* last_actor,
                                  const char* last_reason);

/// 快照解码：envelope 非法（非 JSON / schema_version!=1 / sid 不匹配）返回 false 并填 fatal_err；
/// 单键未知/越界/非数值只跳过该键并追加 warnings（不让一个坏键拖垮全部恢复），未覆盖键取 base_defaults。
bool decodeHotStateSnapshot(const std::string& text,
                            const std::string& expected_sid,
                            const std::vector<std::string>& codes,
                            const double* base_defaults,
                            HotLiveState& out_st,
                            uint64_t& out_version,
                            std::vector<std::string>& warnings,
                            std::string& fatal_err);

std::string formatHotAckJson(const HotLiveAck& ack, const std::vector<std::string>& codes);
std::string formatHotParamStateJson(const FutuUiParamStatePOD& p, const char* sid);
std::string formatHotAuditJsonLine(const HotPersistJob& job,
                                  const std::vector<std::string>& codes,
                                  uint32_t type);

bool hotReadTextFile(const std::string& path, std::string& out, size_t max_bytes = 4 * 1024 * 1024);
bool hotAtomicWriteTextFile(const std::string& path, const std::string& content);

const char* hotLiveActionStr(uint32_t cmd_type);
bool isHotParamValueInBounds(int32_t spec_idx, double v);
/// 纯函数：合并/清理 ui_bridges.json（按 sid 去重、按传入存活检查剔除死进程条目），返回最新 JSON 文本（IO 线程/启动期调用）
std::string upsertUiBridgeRegistryJson(const std::string& existing_text,
                                       const char* sid, uint16_t port, int pid, const char* anchor_code,
                                       bool (*is_pid_alive)(int));

/// IO 线程纯函数解析 JSON 命令行为 POD 命令（支持 set_params / reset_to_base / undo_last / restore_state）。
/// 失败返回 false 并填 err_code/err_msg；out.cmd_seq / out.req_id 在失败时仍尽力回填以便回执关联。
/// 只识别上述 4 个动词，其它动词返回 false 且 err_code="unknown_cmd"。
bool parseHotLiveCommandJson(const char* json, size_t len,
                             uint64_t conn_id,
                             const std::vector<std::string>& codes,
                             HotLiveCommand& out,
                             std::string& err_code,
                             std::string& err_msg);

} // namespace futu
