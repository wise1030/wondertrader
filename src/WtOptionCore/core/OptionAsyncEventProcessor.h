/*!
 * \file OptionAsyncEventProcessor.h
 * \brief Async Event Processor for Option Market-Making
 *
 * P0-A fix: Double-queue architecture to fix SPSC multi-producer UB.
 * - _md_queue (SPSC): tick events from MD callback thread (single producer)
 * - _trader_queue (mutex vector): trade/order/position/session/channel/timer
 *   events from trader SPI / framework threads (multi-producer safe).
 *   The timer rides here deliberately: it is the session-scheduling
 *   heartbeat and must survive MD saturation (drained first, never dropped).
 *
 * Worker drains both queues into a unified batch, preserving the original
 * processing order: session → channel → position → trade → order → timer → tick.
 */
#pragma once

#include <atomic>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <vector>
#include <unordered_map>
#include <cstdint>
#include <string>
#include <string_view>
#include <functional>
#include <memory>

#include <boost/lockfree/spsc_queue.hpp>

#include "WTSMarcos.h"
#include "WTSRfqDef.hpp"

namespace wtp { class WTSTickData; class IHftStraCtx; }
using wtp::WTSTickData;

namespace wt_option {

struct TickData {
    double price = 0;
    double bid = 0;
    double ask = 0;
    double bidQty = 0;
    double askQty = 0;
    double preClose = 0;
    double preSettle = 0;   // P1 fix: exchange margin-mark basis (prev settle)
    double tradeVolume = 0;
    uint32_t actionTime = 0;
    uint64_t updateTime = 0;
    uint32_t expireDate = 0;   // B28: exact expiry YYYYMMDD (0 = unknown)
    double upperLimit = 0;     // R1: exchange price limit (0 = unknown)
    double lowerLimit = 0;     // R1: exchange price limit (0 = unknown)

    // P1 follow-up (五档深度): five-level book from WTSTickData.  Level 0 is
    // mirrored in bid/ask/bidQty/askQty above for backward compat; deeper
    // levels ride these arrays (num*Levels = valid count, 0..5).
    static constexpr int32_t DEPTH = 5;
    double bidPrices[DEPTH] = {};
    double askPrices[DEPTH] = {};
    double bidQtys[DEPTH] = {};
    double askQtys[DEPTH] = {};
    int32_t numBidLevels = 0;
    int32_t numAskLevels = 0;
};

struct SessionEvent {
    enum Type { Begin, End } type;
    uint32_t tdate = 0;
};

struct AsyncCallbacks {
    std::function<void()> on_tick_batch;
    std::function<void(const std::string& code, const TickData& tick)> on_tick;
    std::function<void(const std::string& code, uint32_t localid, bool isBuy, double vol, double price)> on_trade;
    std::function<void(const std::string& code, uint32_t localid, bool isBuy,
                       double totalQty, double leftQty, double price, bool isCanceled)> on_order;
    /// (curDate, secondsOfDay) — secondsOfDay is the ENQUEUE-time
    /// seconds-of-day carried in the payload (0..86399), NOT HHMM and NOT
    /// seconds read live at dispatch; scheduling decisions must be
    /// reproducible from the payload alone.
    std::function<void(uint32_t curDate, uint32_t secondsOfDay)> on_timer;
    std::function<void(uint32_t tdate, bool isBegin)> on_session;
    std::function<void(const std::string& code, bool isLong,
                       double prevol, double preavail,
                       double newvol, double newavail)> on_position;
    std::function<void(bool isReady)> on_channel;
    // P1-1: entrust failure has no terminal on_order — worker must clear the
    // OQM order state (and hedge/combo latches) on its own thread.
    std::function<void(uint32_t localid, bool success, bool permanent)> on_entrust;
    /// 阶段3（2026-12-20）：撤单被拒（cancel reject）。
    /// rejectType 取 wtp::WTSCancelRejectType 的值（0=ALREADY_TERMINAL /
    /// 1=REJECTED_LIVE / 2=UNKNOWN），由适配器按自身订单缓存判定，柜台无关。
    std::function<void(uint32_t localid, int32_t rejectType)> on_cancel_reject;
    /// P3: RFQ 询价（独立有界队列，worker 线程消费）
    std::function<void(const wtp::WTSRfqInfo&)> on_rfq;
    std::function<void()> on_batch_complete;
};

class OptionAsyncEventProcessor
{
public:
    OptionAsyncEventProcessor();
    ~OptionAsyncEventProcessor();

    void start();
    void stop();
    void setCallbacks(const AsyncCallbacks& cbs) { _cbs = cbs; }

    /// Backtest-only deterministic mode (signal-coupling-review §8.2.7).
    /// When enabled, start() spawns NO worker thread and every enqueue drains
    /// synchronously on the PRODUCER thread, so an event is handled at exactly
    /// the simulation time it was produced.  The async worker instead handles
    /// events at whatever sim time the thread happens to wake up at, which is
    /// the structural source of replay non-determinism (order timestamps,
    /// fill sets, and therefore every A/B comparison).
    /// MUST stay off in production: it removes the MD/trader decoupling that
    /// keeps the tick callback thread non-blocking.
    void setInlineMode(bool b) { _inline = b; }
    bool inlineMode() const { return _inline; }

    /// 2026-12-13 hard guard: true ONLY for the backtest mocker context
    /// (HftMocker in WtBtCore).  Detected via polymorphic RTTI name so no
    /// WtBtCore link dependency or framework IHftStraCtx ABI change is needed
    /// (unlike sync_param, which also returns nullptr in live deployments
    /// without share_domain).  Live contexts (wtp::HftStraContext /
    /// UftStraContext) return false.
    static bool isBacktestContext(const wtp::IHftStraCtx* ctx);

    // MD thread producers (single-producer SPSC)
    void enqueue_tick(const char* stdCode, WTSTickData* newTick);
    void enqueue_timer(uint32_t curDate, uint32_t curTime);

    // Trader/main thread producers (multi-producer, mutex-protected)
    void enqueue_trade(uint32_t localid, const char* stdCode, bool isBuy, double vol, double price);
    void enqueue_order(uint32_t localid, const char* stdCode, bool isBuy,
                       double totalQty, double leftQty, double price, bool isCanceled);
    /// Control events (D): return false ONLY when the worker is not running.
    /// Unlike trade/order/position they are NEVER dropped on a full queue —
    /// a lost channel_lost / entrust-reject silently corrupts trading state.
    bool enqueue_session(uint32_t tdate, bool isBegin);
    void enqueue_position(const char* stdCode, bool isLong,
                          double prevol, double preavail,
                          double newvol, double newavail);
    /// Control events (D): return false ONLY when the worker is not running.
    /// Unlike trade/order/position they are NEVER dropped on a full queue —
    /// a lost channel_lost / entrust-reject silently corrupts trading state.
    bool enqueue_channel(bool isReady);
    // P1-1: entrust failure (trader thread) — worker clears OQM phantom order.
    bool enqueue_entrust(uint32_t localid, bool success, bool permanent = false);
    /// 阶段3（2026-12-20）：撤单被拒（trader 线程）。控制类事件，永不丢弃。
    bool enqueue_cancel_reject(uint32_t localid, int32_t rejectType);
    /// P3: RFQ 独立有界队列（容量 4096，每批配额 64）。队列满时计数并节流告警，返回 false，
    /// 绝不复用无界绕过的 isControl 通道导致内存无界增长。
    bool enqueue_rfq(const wtp::WTSRfqInfo& rfq);
    uint64_t rfqDrops() const { return _rfq_drops.load(std::memory_order_relaxed); }
    /// Reliable worker wakeup for hot control commands.  Unlike MD ticks this
    /// event must not be coalesced or dropped; it only drives on_batch_complete.
    void enqueue_control();

    uint64_t totalEvents() const { return _total_events.load(std::memory_order_relaxed); }
    uint64_t queueDrops() const { return _queue_drops.load(std::memory_order_relaxed); }
    /// Observability for the session-end metrics line (audit 2026-11-13 v2
    /// T0-3): queue integrity must be a continuously MEASURED quantity, not
    /// a one-time design argument. Depths are instantaneous snapshots.
    size_t mdOverflowDepth() {
        std::lock_guard<std::mutex> lock(_md_overflow_mtx);
        return _md_overflow.size();
    }
    size_t traderDepth() {
        std::lock_guard<std::mutex> lock(_trader_mtx);
        return _trader_queue.size();
    }

public:
    // AsyncEvent is public so factory methods can be defined in .cpp
    struct AsyncEvent {
        enum Type { Tick, Timer, Trade, Order, Session, Position, Channel, Entrust, CancelReject, Rfq, Custom } type;
        uint32_t optId;

        TickData tick;
        struct { uint32_t date; uint32_t time; } timer;
        struct { uint32_t localid; bool isBuy; double vol; double price; } trade;
        struct { uint32_t localid; bool isBuy; double totalQty; double leftQty; double price; bool isCanceled; } order;
        struct { bool isBegin; uint32_t tdate; } session;
        struct { bool isLong; double prevol; double preavail; double newvol; double newavail; } position;
        struct { bool isReady; } channel;
        struct { uint32_t localid; bool success; bool permanent; } entrust;
        struct { uint32_t localid; int32_t type; } cancelReject;
        // P3: shared_ptr 避免 184B 载荷膨胀所有 Tick/Trade 事件（worker 超限重排为 O(N²) 搬移）
        std::shared_ptr<wtp::WTSRfqInfo> rfq;
        char code[32];

        AsyncEvent() : type(Custom), optId(UINT32_MAX) { code[0] = '\0'; }

        void setCode(const char* s) {
            strncpy(code, s ? s : "", 31);
            code[31] = '\0';
        }
        std::string getCode() const { return code; }

        static AsyncEvent make_tick(const char* stdCode, WTSTickData* t);
        static AsyncEvent make_timer(uint32_t d, uint32_t t);
        static AsyncEvent make_trade(const char* stdCode, uint32_t id, bool buy, double v, double p);
        static AsyncEvent make_order(const char* stdCode, uint32_t id, bool buy,
                                      double tq, double lq, double p, bool canc);
    static AsyncEvent make_session(uint32_t tdate, bool isBegin);
    static AsyncEvent make_position(const char* stdCode, bool isLong,
                                    double prevol, double preavail,
                                    double newvol, double newavail);
    static AsyncEvent make_channel(bool isReady);
        static AsyncEvent make_entrust(uint32_t localid, bool success, bool permanent);
        static AsyncEvent make_cancel_reject(uint32_t localid, int32_t rejectType);
        static AsyncEvent make_rfq(const wtp::WTSRfqInfo& r);
        static AsyncEvent make_control();
    };

    // === MD queue: SPSC (single producer = MD thread) ===
    static constexpr size_t QUEUE_CAPACITY = 4096;
    // Fairness (D): trader/control events get a guaranteed share of every
    // batch.  Previously MD events filled all 1024 slots first, so under
    // sustained tick pressure the trader queue starved PERMANENTLY (session
    // ends never processed, combos never saw their fills).  256 of 1024.
    static constexpr size_t BATCH_CAPACITY = 1024;
    static constexpr size_t kTraderBatchQuota = 256;
    mutable boost::lockfree::spsc_queue<AsyncEvent, boost::lockfree::capacity<QUEUE_CAPACITY>> _md_queue;

    // MD overflow fallback (rare: ring full)
    std::mutex _md_overflow_mtx;
    std::vector<AsyncEvent> _md_overflow;
    static constexpr size_t kMaxOverflow = 65536;
    static constexpr size_t kMaxTraderQueue = 65536;
    bool push_trader(AsyncEvent&& ev);
    void push_md_overflow(AsyncEvent&& ev);
    bool enqueue_trader_event(AsyncEvent&& ev);

    // === Trader queue: mutex-protected (multi-producer safe) ===
    // Trader events (trade/order/position/session/channel) are ~100-500/s,
    // negligible compared to tick ~10000/s. Mutex contention is near-zero.
    std::mutex _trader_mtx;
    std::condition_variable _trader_cv;  // producers wait during rare full-queue backpressure
    mutable std::vector<AsyncEvent> _trader_queue;
    // Atomic mirror of _trader_queue.size(), updated while holding _trader_mtx.
    // The CV predicate reads this counter instead of touching the vector.
    std::atomic<size_t> _trader_count{0};

    // P3: RFQ 独立有界队列（多生产者安全；不复用 isControl 无界绕过）
    static constexpr size_t kMaxRfqQueue = 4096;
    static constexpr size_t kRfqBatchQuota = 64;
    std::mutex _rfq_mtx;
    std::vector<AsyncEvent> _rfq_queue;
    std::atomic<size_t> _rfq_count{0};
    std::atomic<uint64_t> _rfq_drops{0};

    // Inline (backtest) mode — no worker thread, synchronous drain.
    bool _inline = false;
    std::mutex _inline_mtx;   // serializes multi-producer callers; protects SPSC ring

    // Worker thread
    std::thread _worker;
    std::atomic<bool> _worker_running;
    std::condition_variable _worker_cv;
    std::mutex _worker_sleep_mtx;  // mutex for cv wait only (not for queue access)

    // Statistics
    std::atomic<uint64_t> _queue_drops{0};
    std::atomic<uint64_t> _total_events{0};
    uint64_t _last_warning_time{0};

    // Callbacks
    AsyncCallbacks _cbs;

    // Worker loop
    void worker_loop();

    /// Shared batch dispatch (callbacks + dedup).  Used by worker_loop and by
    /// the shutdown drain so both paths behave identically.
    void dispatchEvents(std::vector<AsyncEvent>& events);

    /// Inline-mode drain: same batch composition and dispatch order as
    /// worker_loop (trader FIFO -> overflow -> MD ring), executed on the
    /// calling thread.  Re-entrant enqueues (a callback that enqueues) are
    /// picked up by the outer loop instead of recursing.
    void drainInline();

    // Helper: check if any queue has events
    bool has_events() const;
};

using OptionAsyncEventProcessorPtr = std::shared_ptr<OptionAsyncEventProcessor>;

} // namespace wt_option
