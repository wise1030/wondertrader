/*!
 * \file FutuUiBridge.h
 * \brief 期货做市 FutuConsole 桥（行情/持仓只读快照 + 受控热参写命令通道，写默认关闭）
 *
 * 设计来源: docs/design/FUTU_UI_DESIGN_2026-12-07.md 的修订落地（结合当前项目现实收敛）:
 *  - 默认只读：param_control_enabled=false（默认）时不接受任何写命令，一切写命令直接回 readonly 拒绝；
 *    显式开启热参写（params.hotparam.controlEnabled=true 且 controlToken 非空）后：
 *      IO 线程只做 admin_auth 校验 + JSON→POD 解析 + 有界队列（容量 32，满回 busy）+ 写限流（3 批/秒），
 *      绝不碰策略 _cb_mtx、绝不执行参数 apply；执行由策略在自己的 _cb_mtx 检查点完成后回 param_ack。
 *  - 热路径零锁零 IO：
 *      快照写入 = SeqLock 保护的一次 POD memcpy（≤16 合约，~3KB，~300ns，无 new/std::string）；
 *      事件上行 = Vyukov 有界无锁 MPMC 环形队列 tryEnqueue（满则丢弃并计数，绝不反压策略）；
 *  - 独立 IO 线程负责全部 TCP socket（仅 127.0.0.1 回环）与 RapidJSON 序列化，
 *    慢客户端仅触发丢帧合并或断开，永远不阻塞策略线程；
 *  - 默认关闭（params.ui.enabled=false）且回测强制不启动；关闭时回调尾仅一次布尔分支判断；
 *  - 端口仅绑 127.0.0.1，支持可选 token 认证；对端握手明确 readonly=true。
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "config/FutuHotParamLive.h"

namespace futu
{

static constexpr int UI_MAX_CONTRACTS = 16;

/// 快照合约条目 — 纯 POD（定长字符数组，无堆对象）
struct FutuUiContractItem
{
    char code[32] = {};
    double last_price = 0;
    double bid1 = 0;
    double ask1 = 0;
    double preclose = 0;
    double multiplier = 0;
    double tick_size = 0;

    double position = 0;      ///< 策略账本净仓（风控口径）
    double shadow_net = 0;    ///< 引擎本地净仓镜像（对账用）
    double pos_bod = 0;       ///< 重锚后的 BOD/恢复锚持仓
    double max_position = 0;  ///< 合约硬顶（0=不限）
    double daily_pnl = 0;
    double realized_pnl = 0;
    double unrealized_pnl = 0;

    double base_spread = 0;   ///< 当前生效 quoter base_spread
    double base_qty = 0;      ///< 当前生效 quoter base_qty
    char bs_src[24] = {};     ///< 来源标签 contract-hotparam/contract-config/global-hotparam/global-config
    char bq_src[24] = {};

    uint8_t close_basis_ok = 0; ///< pos_bod 已锚且 preclose > 0
    uint8_t shadow_stale = 0;
    uint8_t is_active = 0;
    uint64_t last_tick_wall_ms = 0; ///< 该合约最近一次 tick 到达的 epoch ms（0=从未收到）
};

/// 快照页载荷 — 纯 POD，可安全 memcpy 进 SeqLock 槽
struct FutuUiSnapshotData
{
    uint32_t version = 1;
    uint64_t wall_ms = 0;
    uint64_t tdate = 0;

    char sid[64] = {};
    char anchor_code[32] = {};

    int32_t phase = 0;        ///< MmPhase: 0=QUOTING, 1=CLOSEOUT
    int32_t qphase = 0;       ///< QuotingPhase: 0..4
    int32_t halt_category = 0;///< RiskCategory: 0=REVERSIBLE, 1=IRREVERSIBLE
    int32_t closeout_sub = 0; ///< CloseoutSub: 0..7
    uint8_t halted = 0;
    uint8_t close_basis_valid = 0; ///< 风控视角日亏锚是否可用 (!hasInvalidCloseBasis)
    uint8_t cost_basis_stale = 0;
    int32_t backlog_level = 0;

    double daily_pnl = 0;       ///< Σ cs.daily_pnl（与风控同源）
    double unrealized_pnl = 0;
    double total_delta = 0;
    double net_delta = 0;
    double gross_exposure = 0;
    double max_loss = 0;
    double max_delta_soft = 0;

    uint32_t contract_count = 0;
    uint64_t tick_count = 0;
    FutuUiContractItem contracts[UI_MAX_CONTRACTS];
};

static_assert(std::is_trivially_copyable<FutuUiSnapshotData>::value, "snapshot must be trivially copyable");

/// 实时事件（POD）
struct FutuUiEvent
{
    uint64_t seq = 0;         ///< 由 IO 线程顺序编号后下发
    uint64_t wall_ms = 0;
    char type[24] = {};       ///< trade / phase_change / halt_change / closeout / backlog / basis_change
    char code[32] = {};
    double v1 = 0;
    double v2 = 0;
    char text[128] = {};
};

static_assert(std::is_trivially_copyable<FutuUiEvent>::value, "event must be trivially copyable");

class FutuUiBridge
{
public:
    struct Config
    {
        bool enabled = false;          ///< 默认关：回测与未显式配置的生产环境零开销
        uint16_t port = 8721;          ///< 仅绑 127.0.0.1；0=临时端口（单测用）
        uint32_t interval_ms = 1000;   ///< 快照推送周期（500..5000ms）
        std::string token;             ///< 非空时客户端首帧须 {"cmd":"auth","token":"..."}
        std::string sid;
        // ---- 热参受控写扩展（默认全关；开启须 param_control_enabled=true 且 control_token 非空，否则 fail-closed 关闭） ----
        bool param_control_enabled = false;
        std::string control_token;     ///< admin_auth 独立写口令（与查看 token 隔离）
        std::vector<std::string> param_codes; ///< 当前策略合约代码表（IO 线程解析 base_spread.<code> 用，启动后只读）
    };

    FutuUiBridge() = default;
    ~FutuUiBridge();

    FutuUiBridge(const FutuUiBridge&) = delete;
    FutuUiBridge& operator=(const FutuUiBridge&) = delete;

    /// 仅初始化/启停线程（init/shutdown 阶段调用）；bind 失败返回 false 且桥保持禁用，不影响交易启动
    bool start(const Config& cfg);
    void stop(); // 幂等，join IO 线程

    /// 热路径极低开销判断（单个 atomic load）：仅在 start 成功且未 stop 时为 true
    bool isEnabled() const { return _running.load(std::memory_order_acquire); }

    uint16_t boundPort() const { return _boundPort; }

    /// 策略工作线程调用（建议 1Hz 节流后调用）：SeqLock 写入 POD 快照 + 状态差分生成低频事件
    void publishSnapshot(const FutuUiSnapshotData& snap);

    /// 任意策略回调线程调用：无锁有界入队（满则丢弃计数，绝不阻塞）
    bool pushEvent(const char* type, const char* code, double v1, double v2, const char* text);
    void pushTrade(const char* code, bool isLong, bool isOpen, double price, double qty);

    /// 测试/诊断读取：非阻塞拷贝当前稳定快照（SeqLock 重试，超时返回 false）
    bool readSnapshot(FutuUiSnapshotData& out) const;

    /// 纯函数序列化（IO 线程调用；单测直接验证 JSON schema）
    static std::string snapshotToJson(const FutuUiSnapshotData& s, uint64_t dropped, uint64_t snapSeq, int clients,
                                      uint64_t noClientEvts = 0);
    static std::string eventsToJson(const std::vector<FutuUiEvent>& evs);

    static uint64_t wallMsNow();
    static uint64_t steadyMsNow();

    uint64_t droppedEvents() const { return _dropped.load(std::memory_order_relaxed); }
    /// 无已认证客户端在线时被 IO 线程消费但未投递的事件数（区别于环满丢弃 _dropped）
    uint64_t noClientEvents() const { return _evtNoClient.load(std::memory_order_relaxed); }
    uint64_t coalescedSnapshots() const { return _coalesced.load(std::memory_order_relaxed); }
    uint64_t clientDrops() const { return _clientDrops.load(std::memory_order_relaxed); }
    uint64_t ackDropped() const { return _ackDropped.load(std::memory_order_relaxed); }

    // ---------------- 热参命令通道（策略侧接口） ----------------
    /// 热路径检查点用：单个原子 load；无待处理命令时绝不触碰任何 mutex
    bool hasPendingParamCmds() const { return _hasPendingCmd.load(std::memory_order_acquire); }

    /// 策略在 _cb_mtx 内 drain 调用：锁内 swap/弹出后同步维护 _hasPendingCmd，绝无丢失唤醒窗口
    uint32_t popParamCmds(HotLiveCommand* out, uint32_t max_n);

    /// 策略执行并组件回读校验完成后调用（ok 只代表已在组件生效）：入队回执并唤醒 IO 线程立即回包
    void pushParamAck(const HotLiveAck& ack);

    /// 策略侧发布 param_state POD（SeqLock 一次 memcpy；仅 version/persisted_version/can_undo 变化或 force 时写入；
    /// 写入成功时内部会顺手触发一次非阻塞 wakeIoThread）
    void publishParamState(const FutuUiParamStatePOD& st, bool force = false);
    bool readParamState(FutuUiParamStatePOD& out) const;

    /// 非阻塞唤醒 IO 线程（内部走非阻塞 wake pipe 写 1 字节；供 drain 先 publishParamState 再 pushParamAck 后显式调用）
    void wakeIo();

    // 枚举字符串化（公开供单测断言）
    static const char* phaseStr(int p);
    static const char* qphaseStr(int q);
    static const char* closeoutStr(int c);
    static const char* haltCategoryStr(int c);

private:
    // Vyukov 有界 MPMC 队列（容量 2 的幂），生产者零锁、满即丢弃
    struct EventCell
    {
        std::atomic<uint64_t> seq{0};
        FutuUiEvent ev;
    };
    static constexpr uint64_t RING_CAP = 1024;

    void ioLoop();
    void wakeIoThread();
    bool enqueueEvent(FutuUiEvent&& ev);
    bool dequeueEvent(FutuUiEvent& ev);
    void emitDiffEvents(const FutuUiSnapshotData& s);
    std::string makeHelloJson() const;

    Config _cfg;

    // SeqLock 快照槽（写者=策略回调工作线程；读者=IO 线程）
    alignas(64) mutable std::atomic<uint64_t> _seqLock{0};
    FutuUiSnapshotData _page;
    // 工作线程私有的上次发布副本（用于差分事件，不加锁）
    FutuUiSnapshotData _lastPub;
    bool _hasLastPub = false;

    // 无锁事件环（堆分配，桥禁用时零占用）
    std::unique_ptr<EventCell[]> _ring;
    alignas(64) std::atomic<uint64_t> _enqPos{0};
    alignas(64) std::atomic<uint64_t> _deqPos{0};

    std::atomic<uint64_t> _dropped{0};
    std::atomic<uint64_t> _evtNoClient{0};
    std::atomic<uint64_t> _coalesced{0};
    std::atomic<uint64_t> _clientDrops{0};

    // IO 线程状态
    std::atomic<bool> _running{false};
    std::atomic<bool> _stop{false};
    std::thread _io;
    int _listenFd = -1;
    int _wakeR = -1, _wakeW = -1;
    uint16_t _boundPort = 0;

    struct Client
    {
        int fd = -1;
        bool authed = false;
        bool admin_authed = false;    ///< 已通过 admin_auth(controlToken)
        bool want_market_data = true; ///< false=writer 角色连接：只收 param_state/param_ack/admin_authed 等控制帧，不收 snapshot/events
        bool dead = false;
        uint64_t connect_ms = 0;
        uint64_t conn_id = 0;         ///< 桥内单调连接号（回执精确路由到发起连接）
        double rate_tokens = 3.0;     ///< 非 dry-run 写令牌桶（容量 3，补充 3 枚/秒）
        uint64_t rate_last_ms = 0;
        std::string inbuf;
        std::string outbuf;
    };
    std::vector<Client> _clients; // 仅 IO 线程访问
    uint64_t _ioSnapSeq = 0;
    uint64_t _ioEvtSeq = 0;

    // 热参命令/回执队列（普通 mutex+deque；IO 线程绝不执行 apply）
    static constexpr size_t CMD_QUEUE_CAP = 32;
    static constexpr size_t ACK_QUEUE_CAP = 256;
    mutable std::mutex _cmd_mtx;
    std::deque<HotLiveCommand> _cmd_q;
    std::atomic<bool> _hasPendingCmd{false};
    std::mutex _ack_mtx;
    std::deque<HotLiveAck> _ack_q;
    std::atomic<uint64_t> _ackDropped{0};

    // param_state POD SeqLock 槽（写者=策略线程单写者，读者=IO 线程）
    alignas(64) mutable std::atomic<uint64_t> _paramSeq{0};
    FutuUiParamStatePOD _paramSlot;
    FutuUiParamStatePOD _lastParamPub; // 写者私有，仅策略线程访问
    bool _hasLastParamPub = false;
};

} // namespace futu
