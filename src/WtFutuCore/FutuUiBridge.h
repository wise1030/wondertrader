/*!
 * \file FutuUiBridge.h
 * \brief 期货做市 FutuConsole 只读实时 UI 桥（P1-Lite，2026-12-22）
 *
 * 设计来源: docs/design/FUTU_UI_DESIGN_2026-12-07.md 的修订落地（结合当前项目现实收敛）:
 *  - 只读优先：C++ 桥内不含任何命令队列/策略控制通道，物理上不可能由 UI 改变策略状态；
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
#include <memory>
#include <string>
#include <thread>
#include <vector>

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
    bool enqueueEvent(FutuUiEvent&& ev);
    bool dequeueEvent(FutuUiEvent& ev);
    void emitDiffEvents(const FutuUiSnapshotData& s);
    std::string makeHelloJson() const;

    Config _cfg;

    // SeqLock 快照槽（写者=策略回调工作线程；读者=IO 线程）
    mutable alignas(64) std::atomic<uint64_t> _seqLock{0};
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
        bool dead = false;
        uint64_t connect_ms = 0;
        std::string inbuf;
        std::string outbuf;
    };
    std::vector<Client> _clients; // 仅 IO 线程访问
    uint64_t _ioSnapSeq = 0;
    uint64_t _ioEvtSeq = 0;
};

} // namespace futu
