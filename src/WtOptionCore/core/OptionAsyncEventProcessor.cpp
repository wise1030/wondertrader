/*!
 * \file OptionAsyncEventProcessor.cpp
 * \brief Async Event Processor implementation (double-queue architecture)
 *
 * P0-A fix: MD events go to SPSC _md_queue (single producer),
 * trader events go to mutex-protected _trader_queue (multi-producer safe).
 */
#include "OptionAsyncEventProcessor.h"
#include "TimeUtils.hpp"
#include "WTSLogger.h"
#include "WTSDataDef.hpp"
#include "WTSContractInfo.hpp"
#include "IHftStraCtx.h"
#include <cstring>
#include <chrono>
#include <typeinfo>

namespace wt_option {

namespace {
// Same-thread re-entry flag for inline drains: a synchronous adapter callback
// inside dispatchEvents must return immediately and let the outer loop pick up
// the newly queued event (a non-recursive mutex alone would self-deadlock).
thread_local bool t_inInlineDrain = false;
} // namespace

//=============================================================================
// AsyncEvent factory methods
//=============================================================================
OptionAsyncEventProcessor::AsyncEvent OptionAsyncEventProcessor::AsyncEvent::make_tick(const char* stdCode, WTSTickData* t)
{
    AsyncEvent ev;
    ev.type = Tick;
    ev.setCode(stdCode);
    ev.tick.price = t->price();
    ev.tick.bid = t->bidprice(0);
    ev.tick.ask = t->askprice(0);
    ev.tick.bidQty = t->bidqty(0);
    ev.tick.askQty = t->askqty(0);
    ev.tick.preClose = t->preclose();
    ev.tick.preSettle = t->presettle();   // P1 fix
    ev.tick.tradeVolume = t->volume();
    ev.tick.actionTime = t->actiontime();
    // Epoch milliseconds are used only for market freshness checks; duration
    // logic uses OptionTimeService instead of this wall-clock value.
    ev.tick.updateTime = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    // B28: capture exact expiry date from contract info when available
    auto* ci = t->getContractInfo();
    ev.tick.expireDate = (ci && ci->getExpireDate() > 0) ? ci->getExpireDate() : 0;
    // R1: exchange price limits straight off the feed
    ev.tick.upperLimit = t->upperlimit();
    ev.tick.lowerLimit = t->lowerlimit();
    // P1 follow-up: five-level book — stop at the first empty level; the
    // CTP option feed normally carries level 1 only, deeper levels appear
    // on feeds/exchanges that publish them.
    for (int32_t i = 0; i < TickData::DEPTH; ++i) {
        const double bp = t->bidprice(i), ap = t->askprice(i);
        const double bq = t->bidqty(i),  aq = t->askqty(i);
        if (bp > 0 && bq > 0) {
            ev.tick.bidPrices[i] = bp; ev.tick.bidQtys[i] = bq;
            ev.tick.numBidLevels = i + 1;
        }
        if (ap > 0 && aq > 0) {
            ev.tick.askPrices[i] = ap; ev.tick.askQtys[i] = aq;
            ev.tick.numAskLevels = i + 1;
        }
    }
    return ev;
}

OptionAsyncEventProcessor::AsyncEvent OptionAsyncEventProcessor::AsyncEvent::make_timer(uint32_t d, uint32_t t) {
    AsyncEvent ev;
    ev.type = Timer;
    ev.timer.date = d;
    ev.timer.time = t;
    return ev;
}

OptionAsyncEventProcessor::AsyncEvent OptionAsyncEventProcessor::AsyncEvent::make_trade(const char* stdCode, uint32_t id, bool buy, double v, double p) {
    AsyncEvent ev;
    ev.type = Trade;
    ev.setCode(stdCode);
    ev.trade.localid = id;
    ev.trade.isBuy = buy;
    ev.trade.vol = v;
    ev.trade.price = p;
    return ev;
}

OptionAsyncEventProcessor::AsyncEvent OptionAsyncEventProcessor::AsyncEvent::make_order(const char* stdCode, uint32_t id, bool buy,
                                   double tq, double lq, double p, bool canc) {
    AsyncEvent ev;
    ev.type = Order;
    ev.setCode(stdCode);
    ev.order.localid = id;
    ev.order.isBuy = buy;
    ev.order.totalQty = tq;
    ev.order.leftQty = lq;
    ev.order.price = p;
    ev.order.isCanceled = canc;
    return ev;
}

OptionAsyncEventProcessor::AsyncEvent OptionAsyncEventProcessor::AsyncEvent::make_session(uint32_t tdate, bool isBegin) {
    AsyncEvent ev;
    ev.type = Session;
    ev.session.tdate = tdate;
    ev.session.isBegin = isBegin;
    return ev;
}

OptionAsyncEventProcessor::AsyncEvent OptionAsyncEventProcessor::AsyncEvent::make_position(const char* stdCode, bool isLong,
                                                                                             double prevol, double preavail,
                                                                                             double newvol, double newavail) {
    AsyncEvent ev;
    ev.type = Position;
    ev.setCode(stdCode);
    ev.position.isLong = isLong;
    ev.position.prevol = prevol;
    ev.position.preavail = preavail;
    ev.position.newvol = newvol;
    ev.position.newavail = newavail;
    return ev;
}

OptionAsyncEventProcessor::AsyncEvent OptionAsyncEventProcessor::AsyncEvent::make_channel(bool isReady) {
    AsyncEvent ev;
    ev.type = Channel;
    ev.channel.isReady = isReady;
    return ev;
}

OptionAsyncEventProcessor::AsyncEvent OptionAsyncEventProcessor::AsyncEvent::make_entrust(uint32_t localid, bool success, bool permanent) {
    AsyncEvent ev;
    ev.type = Entrust;
    ev.entrust.localid = localid;
    ev.entrust.success = success;
    ev.entrust.permanent = permanent;
    return ev;
}

OptionAsyncEventProcessor::AsyncEvent OptionAsyncEventProcessor::AsyncEvent::make_cancel_reject(uint32_t localid, int32_t rejectType) {
    AsyncEvent ev;
    ev.type = CancelReject;
    ev.cancelReject.localid = localid;
    ev.cancelReject.type = rejectType;
    return ev;
}

OptionAsyncEventProcessor::AsyncEvent OptionAsyncEventProcessor::AsyncEvent::make_rfq(const wtp::WTSRfqInfo& r) {
    AsyncEvent ev;
    ev.type = Rfq;
    ev.rfq = std::make_shared<wtp::WTSRfqInfo>(r);
    ev.setCode(r.stdCode);
    return ev;
}

OptionAsyncEventProcessor::AsyncEvent OptionAsyncEventProcessor::AsyncEvent::make_control() {
    AsyncEvent ev;
    ev.type = Custom;
    return ev;
}

//=============================================================================
// Constructor / Destructor
//=============================================================================
OptionAsyncEventProcessor::OptionAsyncEventProcessor()
    : _worker_running(false)
{
    _trader_queue.reserve(256);
}

OptionAsyncEventProcessor::~OptionAsyncEventProcessor()
{
    stop();
}

//=============================================================================
// Control
//=============================================================================
void OptionAsyncEventProcessor::start()
{
    _worker_running = true;
    if (_inline) {
        WTSLogger::log_by_cat("om_recovery", LL_WARN,
            "OptionAsyncEventProcessor started in INLINE mode — no worker "
            "thread, events drain synchronously on the producer thread "
            "(BACKTEST ONLY; production must keep the async worker)");
        return;
    }
    _worker = std::thread(&OptionAsyncEventProcessor::worker_loop, this);
    WTSLogger::log_by_cat("om_recovery", LL_INFO,
        "OptionAsyncEventProcessor started (double-queue: md_spsc + trader_mutex)");
}

void OptionAsyncEventProcessor::stop()
{
    _worker_running = false;
    _worker_cv.notify_all();
    {
        std::lock_guard<std::mutex> lock(_trader_mtx);
        _trader_cv.notify_all();
    }
    if (_worker.joinable()) _worker.join();

    // Shutdown drain: events still queued when the worker exits are real
    // facts (session ends, fills, entrust rejects) — processing them keeps
    // the strategy state consistent through teardown; the caller guarantees
    // callbacks are still valid (strategy teardown happens after stop()
    // returns).  Remaining MD ticks are market data whose consumers are
    // being torn down: drop them.
    std::vector<AsyncEvent> remaining;
    {
        std::lock_guard<std::mutex> lock(_trader_mtx);
        remaining.swap(_trader_queue);
        _trader_count.store(0, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> lock(_rfq_mtx);
        remaining.insert(remaining.end(), std::make_move_iterator(_rfq_queue.begin()),
                         std::make_move_iterator(_rfq_queue.end()));
        _rfq_queue.clear();
        _rfq_count.store(0, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> lock(_md_overflow_mtx);
        _md_overflow.clear();
    }
    AsyncEvent drop;
    while (_md_queue.pop(drop)) {}
    if (!remaining.empty()) {
        WTSLogger::log_by_cat("om_recovery", LL_INFO,
            "OptionAsyncEventProcessor: draining {} queued events at shutdown",
            remaining.size());
        dispatchEvents(remaining);
    }
    WTSLogger::log_by_cat("om_recovery", LL_INFO, "OptionAsyncEventProcessor stopped");
}

//=============================================================================
// MD thread producers (SPSC, single producer = MD callback thread)
//=============================================================================
void OptionAsyncEventProcessor::enqueue_tick(const char* stdCode, WTSTickData* newTick)
{
    if (!_worker_running) return;
    AsyncEvent ev = AsyncEvent::make_tick(stdCode, newTick);
    if (!_md_queue.push(ev)) {
        // Ring full -> bounded overflow.  Ticks are coalesced by code so a
        // slow worker retains the latest market for each contract.
        push_md_overflow(std::move(ev));
    }
    _total_events.fetch_add(1, std::memory_order_relaxed);
    _worker_cv.notify_one();
    if (_inline) drainInline();
}

void OptionAsyncEventProcessor::enqueue_timer(uint32_t curDate, uint32_t curTime)
{
    if (!_worker_running) return;
    // The timer is the session-scheduling heartbeat (B4 stop/resume,
    // close-flatten arming, margin/delta-hedge guards, vol-fit trigger).
    // It must NOT ride the MD SPSC ring: under tick saturation the ring and
    // overflow fill with ticks and the timer is delayed past its window or
    // dropped outright (observed: a whole session-stop window lost, QuoteDuty
    // 25.8% vs 100% run-to-run).  The trader queue is drained FIRST in every
    // batch with a guaranteed quota and never drops control-class events, so
    // the timer is always dispatched within one batch (~ms).  Source-side it
    // is already merged to 100ms by the strategy, so the mutex here costs
    // nothing.  Batch dispatch order is unchanged: dispatchEvents still runs
    // trader events first, then timers, then the deduped tick set.
    enqueue_trader_event(AsyncEvent::make_timer(curDate, curTime));
}

//=============================================================================
// Trader/main thread producers (mutex-protected, multi-producer safe)
//=============================================================================
void OptionAsyncEventProcessor::push_md_overflow(AsyncEvent&& ev)
{
    std::lock_guard<std::mutex> lock(_md_overflow_mtx);

    if (ev.type == AsyncEvent::Tick) {
        // Coalesce by contract so the overflow retains the newest market even
        // when the worker falls behind.
        for (auto& old : _md_overflow) {
            if (old.type == AsyncEvent::Tick && old.getCode() == ev.getCode()) {
                old.tick = ev.tick;
                return;
            }
        }

        if (_md_overflow.size() < kMaxOverflow) {
            _md_overflow.push_back(std::move(ev));
            return;
        }

        // Overflow full: prefer evicting the oldest tick; if none is present,
        // evict the oldest event so the newest market is still represented.
        auto it = _md_overflow.begin();
        for (; it != _md_overflow.end(); ++it) {
            if (it->type == AsyncEvent::Tick) break;
        }
        if (it == _md_overflow.end()) it = _md_overflow.begin();
        _md_overflow.erase(it);
        _md_overflow.push_back(std::move(ev));
        _queue_drops.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    if (_md_overflow.size() < kMaxOverflow) {
        _md_overflow.push_back(std::move(ev));
    } else {
        _queue_drops.fetch_add(1, std::memory_order_relaxed);
    }
}

bool OptionAsyncEventProcessor::push_trader(AsyncEvent&& ev)
{
    // D: control facts must survive a full queue — dropping a channel_lost
    // keeps quoting on a dead channel; dropping an entrust-reject leaves a
    // phantom order that blocks its price level forever.  They bypass the
    // capacity gate entirely (they are rare and tiny, so the queue only
    // exceeds the cap by their count).  Timer rides the same exemption: it
    // is the session-scheduling heartbeat (B4 stop/resume, close-flatten
    // arming, margin/hedge guards) — a dropped timer silently loses a
    // session-stop window or a close flatten.
    const bool isControl = ev.type == AsyncEvent::Session || ev.type == AsyncEvent::Channel
                           || ev.type == AsyncEvent::Entrust  || ev.type == AsyncEvent::Custom
                           || ev.type == AsyncEvent::Timer
                           || ev.type == AsyncEvent::CancelReject;

    std::unique_lock<std::mutex> lock(_trader_mtx);

    if (!isControl) {
        // Trade/order/position events are high-volume.  Block briefly instead
        // of silently dropping them; the queue is normally tiny and the
        // worker drains it every batch.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
        while (_trader_queue.size() >= kMaxTraderQueue
               && _worker_running.load(std::memory_order_acquire)) {
            if (!_trader_cv.wait_until(lock, deadline, [this]() {
                    return _trader_queue.size() < kMaxTraderQueue
                        || !_worker_running.load(std::memory_order_acquire);
                })) {
                break;
            }
        }

        if (_trader_queue.size() >= kMaxTraderQueue) {
            _queue_drops.fetch_add(1, std::memory_order_relaxed);
            WTSLogger::log_by_cat("om_recovery", LL_ERROR,
                "AEP trader queue full after backpressure wait; trader event dropped");
            return false;
        }
    }

    _trader_queue.push_back(std::move(ev));
    _trader_count.fetch_add(1, std::memory_order_release);
    return true;
}

bool OptionAsyncEventProcessor::enqueue_trader_event(AsyncEvent&& ev)
{
    if (!_worker_running.load(std::memory_order_acquire)) return false;
    if (!push_trader(std::move(ev))) return false;
    _total_events.fetch_add(1, std::memory_order_relaxed);
    _worker_cv.notify_one();
    if (_inline) drainInline();
    return true;
}

void OptionAsyncEventProcessor::enqueue_trade(uint32_t localid, const char* stdCode, bool isBuy, double vol, double price)
{
    enqueue_trader_event(AsyncEvent::make_trade(stdCode, localid, isBuy, vol, price));
}

void OptionAsyncEventProcessor::enqueue_order(uint32_t localid, const char* stdCode, bool isBuy,
                                                double totalQty, double leftQty, double price, bool isCanceled)
{
    enqueue_trader_event(AsyncEvent::make_order(stdCode, localid, isBuy, totalQty, leftQty, price, isCanceled));
}

bool OptionAsyncEventProcessor::enqueue_session(uint32_t tdate, bool isBegin)
{
    return enqueue_trader_event(AsyncEvent::make_session(tdate, isBegin));
}

void OptionAsyncEventProcessor::enqueue_position(const char* stdCode, bool isLong,
                                                  double prevol, double preavail,
                                                  double newvol, double newavail)
{
    enqueue_trader_event(AsyncEvent::make_position(stdCode, isLong, prevol, preavail, newvol, newavail));
}

bool OptionAsyncEventProcessor::enqueue_entrust(uint32_t localid, bool success, bool permanent)
{
    return enqueue_trader_event(AsyncEvent::make_entrust(localid, success, permanent));
}

bool OptionAsyncEventProcessor::enqueue_cancel_reject(uint32_t localid, int32_t rejectType)
{
    return enqueue_trader_event(AsyncEvent::make_cancel_reject(localid, rejectType));
}

bool OptionAsyncEventProcessor::enqueue_channel(bool isReady)
{
    return enqueue_trader_event(AsyncEvent::make_channel(isReady));
}

bool OptionAsyncEventProcessor::enqueue_rfq(const wtp::WTSRfqInfo& rfq)
{
    if (!_worker_running.load(std::memory_order_acquire)) return false;
    {
        std::lock_guard<std::mutex> lock(_rfq_mtx);
        if (_rfq_queue.size() >= kMaxRfqQueue) {
            _rfq_drops.fetch_add(1, std::memory_order_relaxed);
            static std::atomic<uint64_t> s_lastWarnMs{0};
            const uint64_t now = TimeUtils::getLocalTimeNow();
            uint64_t prev = s_lastWarnMs.load(std::memory_order_relaxed);
            if ((now > prev + 5000 || now < prev) &&
                s_lastWarnMs.compare_exchange_strong(prev, now)) {
                WTSLogger::log_by_cat("om_quote", LL_ERROR,
                    "AEP RFQ queue full ({}), RFQ dropped and audited (total drops={})",
                    kMaxRfqQueue, _rfq_drops.load(std::memory_order_relaxed));
            }
            return false;
        }
        _rfq_queue.push_back(AsyncEvent::make_rfq(rfq));
        _rfq_count.fetch_add(1, std::memory_order_release);
    }
    _total_events.fetch_add(1, std::memory_order_relaxed);
    _worker_cv.notify_one();
    if (_inline) drainInline();
    return true;
}

void OptionAsyncEventProcessor::enqueue_control()
{
    enqueue_trader_event(AsyncEvent::make_control());
}

//=============================================================================
// Helper: check if any queue has events
//=============================================================================
bool OptionAsyncEventProcessor::has_events() const
{
    // Check MD SPSC queue (lock-free read)
    if (!_md_queue.empty()) return true;
    // Check MD overflow (requires lock, but rare)
    // Check trader queue (requires lock)
    // We use try_lock to avoid blocking in the predicate;
    // if we can't get the lock, assume there might be events.
    return true;  // conservative: always return true to avoid missing events
}

//=============================================================================
// Worker loop — drain both queues into a unified batch
//
// D (fairness): trader/control events are drained FIRST with a guaranteed
// quota (kTraderBatchQuota of BATCH_CAPACITY) so a never-empty MD queue can
// no longer starve them.  MD events fill only the remaining slots.
//=============================================================================
void OptionAsyncEventProcessor::worker_loop()
{
    std::vector<AsyncEvent> events;
    events.reserve(256);

    while (_worker_running) {
        events.clear();

        // Wait for events (cv with 100us timeout as fallback)
        {
            std::unique_lock<std::mutex> lock(_worker_sleep_mtx);
            _worker_cv.wait_for(lock, std::chrono::microseconds(100), [this]() {
                return !_worker_running.load(std::memory_order_acquire)
                    || !_md_queue.empty()
                    || _trader_count.load(std::memory_order_acquire) > 0
                    || _rfq_count.load(std::memory_order_acquire) > 0;
            });
        }
        if (!_worker_running) break;

        // 1. Drain trader queue FIRST with the guaranteed quota.  Anything
        // beyond the quota is requeued to the FRONT (FIFO preserved).
        {
            std::vector<AsyncEvent> trader_batch;
            {
                std::lock_guard<std::mutex> lock(_trader_mtx);
                trader_batch.swap(_trader_queue);
                _trader_count.store(0, std::memory_order_release);
            }
            _trader_cv.notify_all();
            size_t firstUnprocessed = 0;
            for (; firstUnprocessed < trader_batch.size(); ++firstUnprocessed) {
                if (events.size() >= kTraderBatchQuota) {
                    std::lock_guard<std::mutex> lock(_trader_mtx);
                    _trader_queue.insert(_trader_queue.begin(),
                        std::make_move_iterator(trader_batch.begin() + firstUnprocessed),
                        std::make_move_iterator(trader_batch.end()));
                    _trader_count.fetch_add(trader_batch.size() - firstUnprocessed,
                                            std::memory_order_release);
                    break;
                }
                events.push_back(std::move(trader_batch[firstUnprocessed]));
            }
        }

        // 1b. Drain bounded RFQ queue with its OWN reserved quota (kRfqBatchQuota, FIFO preserved).
        // 复核修复：旧条件 events.size() < kTraderBatchQuota 在 trader 批次打满 256 时恒 false，
        // 导致 trader 积压 >=256 期间 RFQ 排空数为 0（MD 队列却照常流动），持续洪峰会把 RFQ
        // 饿到 4096 有界队列溢出丢弃。现在为 RFQ 独立预留 kRfqBatchQuota 槽位（256+64 << 1024），
        // trader 洪峰下 RFQ 每拍仍有确定吞吐，FIFO 顺序不变。
        if (_rfq_count.load(std::memory_order_acquire) > 0) {
            std::lock_guard<std::mutex> lock(_rfq_mtx);
            size_t consumed = 0;
            while (consumed < _rfq_queue.size() && consumed < kRfqBatchQuota
                   && events.size() < BATCH_CAPACITY) {
                events.push_back(std::move(_rfq_queue[consumed]));
                ++consumed;
            }
            if (consumed > 0) {
                _rfq_queue.erase(_rfq_queue.begin(), _rfq_queue.begin() + consumed);
                _rfq_count.store(_rfq_queue.size(), std::memory_order_release);
            }
        }

        // 2. Drain MD overflow (rare, under mutex).  Overflow events are
        // older than anything currently entering the SPSC ring, so preserving
        // this order prevents a stale overflow tick from overwriting a newer
        // ring tick during dedup.
        {
            std::lock_guard<std::mutex> lock(_md_overflow_mtx);
            size_t consumed = 0;
            for (; consumed < _md_overflow.size(); ++consumed) {
                if (events.size() >= BATCH_CAPACITY) break;
                events.push_back(std::move(_md_overflow[consumed]));
            }
            if (consumed == _md_overflow.size()) {
                _md_overflow.clear();
            } else {
                _md_overflow.erase(_md_overflow.begin(),
                                   _md_overflow.begin() + consumed);
            }
        }

        // 3. Drain MD SPSC queue with the slots remaining after the trader
        // quota (wait-free, no mutex).  Unconsumed ticks stay in the ring.
        while (events.size() < BATCH_CAPACITY) {
            bool got = _md_queue.consume_one([&events](AsyncEvent& ev) {
                events.push_back(std::move(ev));
            });
            if (!got) break;
        }

        if (events.empty()) continue;

        dispatchEvents(events);

        // Queue saturation monitor
        size_t queue_size = _md_queue.read_available();
        {
            std::lock_guard<std::mutex> lock(_md_overflow_mtx);
            queue_size += _md_overflow.size();
        }
        {
            std::lock_guard<std::mutex> lock(_trader_mtx);
            queue_size += _trader_queue.size();
        }
        {
            std::lock_guard<std::mutex> lock(_rfq_mtx);
            queue_size += _rfq_queue.size();
        }
        if (queue_size > 3200) {
            uint64_t now = TimeUtils::getLocalTimeNow();
            // TimeUtils::getLocalTimeNow() is milliseconds; throttle at 5s.
            const int64_t elapsed = static_cast<int64_t>(now) -
                                    static_cast<int64_t>(_last_warning_time);
            if (elapsed > 5000 || elapsed < -3600000) {
                WTSLogger::log_by_cat("om_recovery", LL_WARN,
                    "OPTION ASYNC QUEUE BOTTLENECK! size={}, drops={}",
                    queue_size, _queue_drops.load(std::memory_order_relaxed));
                _last_warning_time = now;
            }
        }
    }
}

//=============================================================================
// Inline drain (backtest-only).  Same batch composition + dispatch order as
// worker_loop, executed synchronously on the producer thread so the event is
// handled at exactly the simulation time it was produced.
//=============================================================================
bool OptionAsyncEventProcessor::isBacktestContext(const wtp::IHftStraCtx* ctx)
{
    if (!ctx) return false;
    // Itanium ABI (GCC/Clang): "9HftMocker"; MSVC: ".?AVHftMocker@@".
    // Live contexts live in namespace wtp (HftStraContext / UftStraContext).
    return std::string(typeid(*ctx).name()).find("HftMocker") != std::string::npos;
}

void OptionAsyncEventProcessor::drainInline()
{
    // 2026-12-13: serialize multi-producer callers (MD thread vs trader/timer
    // thread) while keeping same-thread re-entry lock-free via thread_local.
    if (t_inInlineDrain) return;   // re-entrant enqueue: the outer loop takes it
    std::lock_guard<std::mutex> inlineLock(_inline_mtx);
    t_inInlineDrain = true;
    struct DrainGuard {
        ~DrainGuard() { t_inInlineDrain = false; }
    } drainGuard;

    std::vector<AsyncEvent> events;
    events.reserve(64);
    for (;;) {
        events.clear();

        {
            std::lock_guard<std::mutex> lock(_trader_mtx);
            events.swap(_trader_queue);
            _trader_count.store(0, std::memory_order_release);
        }
        {
            std::lock_guard<std::mutex> lock(_rfq_mtx);
            events.insert(events.end(), std::make_move_iterator(_rfq_queue.begin()),
                          std::make_move_iterator(_rfq_queue.end()));
            _rfq_queue.clear();
            _rfq_count.store(0, std::memory_order_release);
        }
        {
            std::lock_guard<std::mutex> lock(_md_overflow_mtx);
            for (auto& ev : _md_overflow) events.push_back(std::move(ev));
            _md_overflow.clear();
        }
        while (_md_queue.consume_one([&events](AsyncEvent& ev) {
            events.push_back(std::move(ev));
        })) {}

        if (events.empty()) break;
        dispatchEvents(events);
        // A callback may have enqueued more events (e.g. an order callback
        // that triggers a hedge); loop until the queues are empty so the
        // drain point stays deterministic.
    }
}

//=============================================================================
// Shared batch dispatch — trader/control events in enqueue order, then
// timers, then the deduped tick set.  Never throws into the caller.
//=============================================================================
void OptionAsyncEventProcessor::dispatchEvents(std::vector<AsyncEvent>& events)
{
    try {
        // Trader/control events preserve enqueue/FIFO order.  Reordering
        // position before trade destroyed the controlled bridge between
        // broker snapshots and fills whenever both arrived in one batch.
        std::vector<AsyncEvent*> bk_trader, bk_timer;
        bool has_tick = false;
        for (auto& ev : events) {
            switch (ev.type) {
                case AsyncEvent::Session:
                case AsyncEvent::Channel:
                case AsyncEvent::Position:
                case AsyncEvent::Trade:
                case AsyncEvent::Order:
                case AsyncEvent::Entrust:
                case AsyncEvent::CancelReject:
                case AsyncEvent::Rfq:
                    bk_trader.push_back(&ev);
                    break;
                case AsyncEvent::Timer:
                    bk_timer.push_back(&ev);
                    break;
                case AsyncEvent::Tick:
                    has_tick = true;
                    break;
                default: break;
            }
        }
        for (auto* ev : bk_trader) {
            switch (ev->type) {
                case AsyncEvent::Session:
                    if (_cbs.on_session) _cbs.on_session(ev->session.tdate, ev->session.isBegin);
                    break;
                case AsyncEvent::Channel:
                    if (_cbs.on_channel) _cbs.on_channel(ev->channel.isReady);
                    break;
                case AsyncEvent::Position:
                    if (_cbs.on_position) _cbs.on_position(ev->getCode(), ev->position.isLong,
                                                            ev->position.prevol, ev->position.preavail,
                                                            ev->position.newvol, ev->position.newavail);
                    break;
                case AsyncEvent::Trade:
                    if (_cbs.on_trade) _cbs.on_trade(ev->getCode(), ev->trade.localid, ev->trade.isBuy, ev->trade.vol, ev->trade.price);
                    break;
                case AsyncEvent::Order:
                    if (_cbs.on_order) _cbs.on_order(ev->getCode(), ev->order.localid, ev->order.isBuy,
                                                     ev->order.totalQty, ev->order.leftQty, ev->order.price,
                                                     ev->order.isCanceled);
                    break;
                case AsyncEvent::Entrust:
                    if (_cbs.on_entrust) _cbs.on_entrust(ev->entrust.localid, ev->entrust.success, ev->entrust.permanent);
                    break;
                case AsyncEvent::CancelReject:
                    if (_cbs.on_cancel_reject) _cbs.on_cancel_reject(ev->cancelReject.localid, ev->cancelReject.type);
                    break;
                case AsyncEvent::Rfq:
                    if (_cbs.on_rfq && ev->rfq) _cbs.on_rfq(*ev->rfq);
                    break;
                default: break;
            }
        }
        for (auto* ev : bk_timer) if (_cbs.on_timer) _cbs.on_timer(ev->timer.date, ev->timer.time);

        if (has_tick) {
            // string_view key dedup by content
            std::unordered_map<std::string_view, const TickData*> active_ticks;
            active_ticks.reserve(64);
            for (auto& ev : events) {
                if (ev.type == AsyncEvent::Tick)
                    active_ticks[std::string_view(ev.code)] = &ev.tick;
            }
            if (_cbs.on_tick_batch) _cbs.on_tick_batch();

            for (auto& [code, tick] : active_ticks) {
                if (_cbs.on_tick) _cbs.on_tick(std::string(code), *tick);
            }
        }

        if (_cbs.on_batch_complete) _cbs.on_batch_complete();
    } catch (const std::exception& e) {
        WTSLogger::log_by_cat("om_recovery", LL_ERROR,
            "Async worker batch exception: {} (batch skipped)", e.what());
    } catch (...) {
        WTSLogger::log_by_cat("om_recovery", LL_ERROR,
            "Async worker unknown exception (batch skipped)");
    }
}

} // namespace wt_option
