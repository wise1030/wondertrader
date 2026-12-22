// Phase-0 regressions for OptionAsyncEventProcessor event integrity.
#include "core/OptionAsyncEventProcessor.h"
#include "IHftStraCtx.h"

#include <atomic>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

using namespace wt_option;

#define ASSERT_TRUE(x) do { \
    if (!(x)) { \
        std::cerr << "FAIL: " #x << std::endl; \
        std::exit(1); \
    } \
} while (0)

#define ASSERT_EQ(a, b) do { \
    auto _va = (a); auto _vb = (b); \
    if (!(_va == _vb)) { \
        std::cerr << "FAIL: " #a "=" << _va << " expected " << _vb << std::endl; \
        std::exit(1); \
    } \
} while (0)

static bool wait_until(const std::atomic<uint32_t>& value, uint32_t target) {
    for (int i = 0; i < 500; ++i) {
        if (value.load() >= target)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return value.load() >= target;
}

// Fairness (D) + timer reliability: the trader queue (timer included) is
// drained FIRST with a guaranteed quota (256 of 1024) in EVERY batch —
// a large MD backlog can no longer starve it, and the session-scheduling
// timer rides the trader queue so MD saturation can neither delay it past
// its window nor drop it.  Also covers the requeue path: a trader batch
// larger than the quota is requeued to the front and delivered exactly once.
void test_timer_survives_md_saturation_and_trader_requeue() {
    std::cout << "=== test_timer_survives_md_saturation_and_trader_requeue ===" << std::endl;

    OptionAsyncEventProcessor proc;
    std::atomic<uint32_t> timerCount{0};
    std::atomic<uint32_t> timerBatch{0};   // batch index at which the timer fired
    std::vector<uint32_t> tradeIds;
    std::mutex idsMtx;
    std::atomic<uint32_t> processedCount{0};

    AsyncCallbacks cbs;
    cbs.on_timer = [&](uint32_t, uint32_t) {
        timerBatch.store(processedCount.load() + 1);
        timerCount.fetch_add(1);
    };
    cbs.on_trade = [&](const std::string&, uint32_t id, bool, double, double) {
        std::lock_guard<std::mutex> lock(idsMtx);
        tradeIds.push_back(id);
    };
    cbs.on_batch_complete = [&]() { processedCount.fetch_add(1); };
    proc.setCallbacks(cbs);

    // Saturate the MD side BEFORE the worker starts: 5000 ticks in the
    // overflow buffer (production path: tick bursts fill ring + overflow).
    for (uint32_t i = 0; i < 5000; ++i) {
        auto tick = OptionAsyncEventProcessor::AsyncEvent::make_control();
        tick.type = OptionAsyncEventProcessor::AsyncEvent::Tick;
        tick.setCode("SHFE.cu2607");
        tick.tick.bid = 50000.0 + i;
        proc.push_md_overflow(std::move(tick));
    }

    proc.start();

    // One timer + 300 trades (300 > 256 quota → suffix requeued to front).
    // Pre-fix the timer shared the MD queue: it would land BEHIND all 5000
    // ticks (5+ batches of pure market data before the session-scheduling
    // heartbeat ran — enough to lose a 30s stop window under real load).
    proc.enqueue_timer(20261030, 900);
    for (uint32_t i = 0; i < 300; ++i)
        proc.enqueue_trade(1000 + i, "SHFE.ag2601", true, 1, 4000.0);

    for (int i = 0; i < 500; ++i) {
        if (tradeIds.size() >= 300 && timerCount.load() >= 1) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    ASSERT_TRUE(wait_until(timerCount, 1));
    // The timer is dispatched in the FIRST batch: the trader queue drains
    // before any MD event, and 301 trader events fit the 256-quota drain of
    // at most two batches even with a 5000-tick backlog.
    ASSERT_TRUE(timerBatch.load() <= 2);
    {
        std::lock_guard<std::mutex> lock(idsMtx);
        ASSERT_EQ(tradeIds.size(), 300u);
        std::vector<uint32_t> sorted(tradeIds);
        std::sort(sorted.begin(), sorted.end());
        // exactly once, no duplicates, no losses (ids are 1000..1299)
        for (uint32_t i = 0; i < 300; ++i)
            ASSERT_EQ(sorted[i], 1000 + i);
    }
    proc.stop();
    std::cout << "  PASS" << std::endl;
}

// Timers are control-class now (trader queue, never dropped) but the MD
// overflow must still stay bounded while retaining the newest tick per
// contract; fill it with ticks as production would.
//
// Perf note (2026-11-18): the fill used to be 65536 TICKS with distinct
// codes — push_md_overflow linear-scans the queue per tick for a same-code
// coalesce candidate, so that was O(n²) ≈ 2e9 string comparisons and this
// test alone took 4+ minutes in Debug.  Non-tick events take the O(1)
// capacity branch, so the queue is filled with Control events instead; the
// coalesce/evict/drop assertions below exercise the SAME Tick semantics
// (coalesce hit + no-coalesce evict) in milliseconds.
void test_md_overflow_coalesces_ticks_by_code() {
    std::cout << "=== test_md_overflow_coalesces_ticks_by_code ===" << std::endl;

    OptionAsyncEventProcessor proc;
    // 65535 non-tick fillers (O(1) capacity branch each) + one keeper TICK
    // at the end: the keeper exercises the "evict the oldest TICK" branch
    // when the first new tick overflows, and the two ag2601 pushes below
    // exercise the coalesce-hit branch.
    for (size_t i = 0; i < OptionAsyncEventProcessor::kMaxOverflow - 1; ++i) {
        auto t = OptionAsyncEventProcessor::AsyncEvent::make_control();
        t.type = OptionAsyncEventProcessor::AsyncEvent::Custom;   // non-tick filler
        t.setCode(("SHFE.fill" + std::to_string(i)).c_str());
        t.tick.bid = static_cast<double>(i);
        proc.push_md_overflow(std::move(t));
    }
    {
        auto keeper = OptionAsyncEventProcessor::AsyncEvent::make_control();
        keeper.type = OptionAsyncEventProcessor::AsyncEvent::Tick;
        keeper.setCode("SHFE.keeper");
        keeper.tick.bid = 999.0;
        proc.push_md_overflow(std::move(keeper));
    }

    ASSERT_EQ(proc._md_overflow.size(), OptionAsyncEventProcessor::kMaxOverflow);

    auto tick1 = OptionAsyncEventProcessor::AsyncEvent::make_control();
    tick1.type = OptionAsyncEventProcessor::AsyncEvent::Tick;
    tick1.setCode("SHFE.ag2601");
    tick1.tick.bid = 1.0;
    proc.push_md_overflow(std::move(tick1));
    ASSERT_EQ(proc._md_overflow.size(), OptionAsyncEventProcessor::kMaxOverflow);
    ASSERT_EQ(proc.queueDrops(), 1u);

    auto tick2 = OptionAsyncEventProcessor::AsyncEvent::make_control();
    tick2.type = OptionAsyncEventProcessor::AsyncEvent::Tick;
    tick2.setCode("SHFE.ag2601");
    tick2.tick.bid = 2.0;
    proc.push_md_overflow(std::move(tick2));
    ASSERT_EQ(proc._md_overflow.size(), OptionAsyncEventProcessor::kMaxOverflow);
    ASSERT_EQ(proc.queueDrops(), 1u);  // coalesced, not dropped

    bool found = false;
    for (const auto& ev : proc._md_overflow) {
        if (ev.type == OptionAsyncEventProcessor::AsyncEvent::Tick &&
            ev.getCode() == "SHFE.ag2601") {
            ASSERT_EQ(ev.tick.bid, 2.0);
            found = true;
        }
    }
    ASSERT_TRUE(found);
    std::cout << "  PASS" << std::endl;
}

// Trader events must retain enqueue order; position-before-trade reordering
// breaks PositionBook snapshot/fill bridging.
void test_trader_events_preserve_fifo_order() {
    std::cout << "=== test_trader_events_preserve_fifo_order ===" << std::endl;

    OptionAsyncEventProcessor proc;
    std::vector<int> order;
    std::atomic<uint32_t> done{0};

    AsyncCallbacks cbs;
    cbs.on_trade = [&](const std::string&, uint32_t, bool, double, double) {
        order.push_back(1);
        done.fetch_add(1);
    };
    cbs.on_position = [&](const std::string&, bool, double, double, double, double) {
        order.push_back(2);
        done.fetch_add(1);
    };
    proc.setCallbacks(cbs);
    proc.start();

    proc.enqueue_trade(1, "A", true, 1, 10.0);
    proc.enqueue_position("A", true, 0, 0, 1, 1);
    ASSERT_TRUE(wait_until(done, 2));
    proc.stop();

    ASSERT_EQ(order.size(), (size_t)2);
    ASSERT_EQ(order[0], 1);
    ASSERT_EQ(order[1], 2);
    std::cout << "  PASS" << std::endl;
}

// Hot STOP/control must wake a completely quiet worker.
void test_control_event_wakes_quiet_worker() {
    std::cout << "=== test_control_event_wakes_quiet_worker ===" << std::endl;

    OptionAsyncEventProcessor proc;
    std::atomic<uint32_t> batchCount{0};
    AsyncCallbacks cbs;
    cbs.on_batch_complete = [&]() { batchCount.fetch_add(1); };
    proc.setCallbacks(cbs);
    proc.start();

    proc.enqueue_control();
    ASSERT_TRUE(wait_until(batchCount, 1));
    proc.stop();
    ASSERT_EQ(batchCount.load(), 1u);
    std::cout << "  PASS" << std::endl;
}

// D: control events (session/channel/entrust) must NEVER be dropped on a
// full trader queue — push_trader bypasses the capacity gate for them.
// Regression: before the fix a channel_lost could be discarded at 65536+
// depth, leaving the strategy quoting on a dead channel.
void test_control_events_survive_full_queue() {
    std::cout << "=== test_control_events_survive_full_queue ===" << std::endl;

    OptionAsyncEventProcessor proc;
    std::atomic<uint32_t> channelCount{0}, entrustCount{0};
    AsyncCallbacks cbs;
    cbs.on_channel = [&](bool) { channelCount.fetch_add(1); };
    cbs.on_entrust = [&](uint32_t, bool, bool) { entrustCount.fetch_add(1); };
    proc.setCallbacks(cbs);

    // Fill the bounded trader queue with the worker STOPPED: trade events
    // saturate the 65536 cap and start failing, control events must not.
    for (size_t i = 0; i < OptionAsyncEventProcessor::kMaxTraderQueue; ++i)
        ASSERT_TRUE(proc.push_trader(OptionAsyncEventProcessor::AsyncEvent::make_trade(
            "SHFE.cu2607", 1000 + i, true, 1, 50000.0)));
    ASSERT_TRUE(!proc.push_trader(OptionAsyncEventProcessor::AsyncEvent::make_trade(
        "SHFE.cu2607", 9999, true, 1, 50000.0)));   // cap reached: trader event refused

    // Control events still accepted at max depth (worker not running yet).
    ASSERT_TRUE(proc.push_trader(OptionAsyncEventProcessor::AsyncEvent::make_channel(false)));
    ASSERT_TRUE(proc.push_trader(OptionAsyncEventProcessor::AsyncEvent::make_entrust(77, false, false)));
    ASSERT_TRUE(proc.push_trader(OptionAsyncEventProcessor::AsyncEvent::make_session(20260605, true)));

    // Now drain: worker processes everything FIFO.
    proc.start();
    for (int i = 0; i < 500; ++i) {
        if (channelCount.load() >= 1 && entrustCount.load() >= 1) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    ASSERT_EQ(channelCount.load(), 1u);
    ASSERT_EQ(entrustCount.load(), 1u);
    proc.stop();
    std::cout << "  PASS" << std::endl;
}

// D: events still queued when stop() runs must be dispatched, not
// discarded — losing a session end at teardown corrupts every per-session
// summary and attribution export.  push_trader bypasses the running check,
// so the queue can be loaded deterministically without starting the worker.
void test_shutdown_drains_trader_queue() {
    std::cout << "=== test_shutdown_drains_trader_queue ===" << std::endl;

    OptionAsyncEventProcessor proc;
    std::atomic<uint32_t> sessionEndCount{0};
    std::atomic<uint32_t> tradeCount{0};
    AsyncCallbacks cbs;
    cbs.on_session = [&](uint32_t, bool isBegin) { if (!isBegin) sessionEndCount.fetch_add(1); };
    cbs.on_trade = [&](const std::string&, uint32_t, bool, double, double) { tradeCount.fetch_add(1); };
    proc.setCallbacks(cbs);

    for (int i = 0; i < 3; ++i)
        ASSERT_TRUE(proc.push_trader(OptionAsyncEventProcessor::AsyncEvent::make_session(20260605, false)));
    ASSERT_TRUE(proc.push_trader(OptionAsyncEventProcessor::AsyncEvent::make_trade(
        "SHFE.cu2607", 42, true, 1, 50000.0)));

    proc.stop();   // worker never started: drain must still dispatch all 4
    ASSERT_EQ(sessionEndCount.load(), 3u);
    ASSERT_EQ(tradeCount.load(), 1u);
    std::cout << "  PASS" << std::endl;
}

// ---------------------------------------------------------------------------
// 2026-12-13: aepInline backtest-context RTTI guard + multi-producer safety.
// ---------------------------------------------------------------------------
namespace {
using namespace wtp;
class StubHftCtx : public wtp::IHftStraCtx {
public:
    StubHftCtx() : IHftStraCtx("stub") {}
    uint32_t id() override { return 1; }
    void on_init() override {}
    void on_tick(const char*, WTSTickData*) override {}
    void on_order_queue(const char*, WTSOrdQueData*) override {}
    void on_order_detail(const char*, WTSOrdDtlData*) override {}
    void on_transaction(const char*, WTSTransData*) override {}
    bool stra_cancel(uint32_t) override { return false; }
    OrderIDs stra_cancel(const char*, bool, double) override { return {}; }
    OrderIDs stra_buy(const char*, double, double, const char*, int, bool) override { return {}; }
    OrderIDs stra_sell(const char*, double, double, const char*, int, bool) override { return {}; }
    WTSCommodityInfo* stra_get_comminfo(const char*) override { return nullptr; }
    WTSKlineSlice* stra_get_bars(const char*, const char*, uint32_t) override { return nullptr; }
    WTSTickSlice* stra_get_ticks(const char*, uint32_t) override { return nullptr; }
    WTSOrdDtlSlice* stra_get_order_detail(const char*, uint32_t) override { return nullptr; }
    WTSOrdQueSlice* stra_get_order_queue(const char*, uint32_t) override { return nullptr; }
    WTSTransSlice* stra_get_transaction(const char*, uint32_t) override { return nullptr; }
    WTSTickData* stra_get_last_tick(const char*) override { return nullptr; }
    std::string stra_get_rawcode(const char*) override { return {}; }
    double stra_get_position(const char*, bool, int) override { return 0; }
    double stra_get_position_avgpx(const char*) override { return 0; }
    double stra_get_position_profit(const char*) override { return 0; }
    double stra_get_price(const char*) override { return 0; }
    double stra_get_undone(const char*) override { return 0; }
    uint32_t stra_get_date() override { return 20261213; }
    uint32_t stra_get_time() override { return 0; }
    uint32_t stra_get_secs() override { return 0; }
    void stra_sub_ticks(const char*) override {}
    void stra_sub_order_queues(const char*) override {}
    void stra_sub_order_details(const char*) override {}
    void stra_sub_transactions(const char*) override {}
    void stra_log_info(const char*) override {}
    void stra_log_debug(const char*) override {}
    void stra_log_error(const char*) override {}
};
} // namespace

namespace wtp { class LiveStubCtx : public StubHftCtx {}; }
class BacktestHftMockerStub : public StubHftCtx {};

void test_inline_context_guard_and_multi_producer() {
    std::cout << "=== test_inline_context_guard_and_multi_producer ===" << std::endl;
    wtp::LiveStubCtx live;
    BacktestHftMockerStub bt;
    ASSERT_TRUE(!OptionAsyncEventProcessor::isBacktestContext(nullptr));
    ASSERT_TRUE(!OptionAsyncEventProcessor::isBacktestContext(&live));
    ASSERT_TRUE(OptionAsyncEventProcessor::isBacktestContext(&bt));

    // Two producer threads driving inline mode concurrently: the internal
    // mutex must serialize drains so no event is lost or double-processed.
    OptionAsyncEventProcessor proc;
    proc.setInlineMode(true);
    std::atomic<uint32_t> trades{0};
    std::atomic<uint32_t> ticks{0};
    AsyncCallbacks cbs;
    cbs.on_trade = [&](const std::string&, uint32_t, bool, double, double) { trades.fetch_add(1); };
    cbs.on_tick = [&](const std::string&, const TickData&) { ticks.fetch_add(1); };
    proc.setCallbacks(cbs);
    proc.start();   // inline: no worker thread spawned

    auto producer = [&](uint32_t base) {
        for (uint32_t i = 0; i < 200; ++i) {
            proc.enqueue_trade(base + i, "SHFE.cu2607", true, 1.0, 70000.0);
            proc.enqueue_timer(20261213, 93000000 + i);
        }
    };
    std::thread t1(producer, 1000);
    std::thread t2(producer, 2000);
    t1.join();
    t2.join();
    proc.stop();
    ASSERT_EQ(trades.load(), 400u);
    std::cout << "  PASS" << std::endl;
}

// 阶段3（2026-12-20）：撤单被拒是控制类事件——必须原样投递到 worker，
// 不得因队列满而丢弃（丢了会让 OQM 的 in-flight 闩锁永远等不到处置）。
void test_cancel_reject_delivered_as_control_event() {
    std::cout << "=== test_cancel_reject_delivered_as_control_event ===" << std::endl;

    OptionAsyncEventProcessor proc;
    std::mutex mtx;
    std::vector<std::pair<uint32_t, int32_t>> seen;

    AsyncCallbacks cbs;
    cbs.on_cancel_reject = [&](uint32_t localid, int32_t rejectType) {
        std::lock_guard<std::mutex> lock(mtx);
        seen.emplace_back(localid, rejectType);
    };
    proc.setCallbacks(cbs);
    proc.start();

    // 三种类别都要原样送达（0=ALREADY_TERMINAL / 1=REJECTED_LIVE / 2=UNKNOWN）
    ASSERT_TRUE(proc.enqueue_cancel_reject(700, 0));
    ASSERT_TRUE(proc.enqueue_cancel_reject(701, 1));
    ASSERT_TRUE(proc.enqueue_cancel_reject(702, 2));

    for (int i = 0; i < 500; ++i) {
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (seen.size() >= 3) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    {
        std::lock_guard<std::mutex> lock(mtx);
        ASSERT_EQ(seen.size(), 3u);
        ASSERT_EQ(seen[0].first, 700u);
        ASSERT_EQ(seen[0].second, 0);
        ASSERT_EQ(seen[1].first, 701u);
        ASSERT_EQ(seen[1].second, 1);
        ASSERT_EQ(seen[2].first, 702u);
        ASSERT_EQ(seen[2].second, 2);
    }

    proc.stop();
    std::cout << "  PASS" << std::endl;
}

#include "quote/OptionRfqLedger.h"

void test_rfq_bounded_queue_and_ledger() {
    std::cout << "=== test_rfq_bounded_queue_and_ledger ===" << std::endl;
    {
        OptionAsyncEventProcessor proc;
        std::atomic<uint64_t> received{0};
        std::atomic<bool> blockWorker{true};
        AsyncCallbacks cbs;
        cbs.on_rfq = [&](const wtp::WTSRfqInfo&) {
            while (blockWorker.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            received.fetch_add(1);
        };
        proc.setCallbacks(cbs);
        proc.start();

        // 首条事件占住 worker，确保后续 4096 条确定性地填满有界队列
        wtp::WTSRfqInfo first{};
        std::snprintf(first.rfqId, sizeof(first.rfqId), "RFQ-FIRST");
        std::snprintf(first.stdCode, sizeof(first.stdCode), "SHFE.cu2701C70000");
        ASSERT_TRUE(proc.enqueue_rfq(first));
        std::this_thread::sleep_for(std::chrono::milliseconds(10));

        int accepted = 0;
        for (int i = 0; i < 4100; ++i) {
            wtp::WTSRfqInfo r{};
            std::snprintf(r.rfqId, sizeof(r.rfqId), "RFQ-%d", i);
            std::snprintf(r.stdCode, sizeof(r.stdCode), "SHFE.cu2701C70000");
            if (proc.enqueue_rfq(r)) ++accepted;
        }
        ASSERT_EQ(accepted, 4096);
        ASSERT_EQ(proc.rfqDrops(), 4u);   // 超出 4096 部分显式计数，绝不进入无界队列
        blockWorker = false;
        proc.stop();                      // stop 排空剩余 RFQ
        ASSERT_EQ(received.load(), 4097u);
    }
    {
        OptionRfqLedger ledger;
        wtp::WTSRfqInfo r{};
        std::snprintf(r.rfqId, sizeof(r.rfqId), "RFQ-SAME");
        std::snprintf(r.stdCode, sizeof(r.stdCode), "SHFE.cu2701C70000");
        std::string key;
        bool overflow = false;
        ASSERT_TRUE(ledger.onReceived(r, 20261221, 1000, &key, &overflow));
        ASSERT_TRUE(!ledger.onReceived(r, 20261221, 1001, &key, &overflow));   // 同键幂等
        ASSERT_TRUE(ledger.onReceived(r, 20261222, 1002, &key, &overflow));    // 跨日同号不丢
        std::snprintf(r.stdCode, sizeof(r.stdCode), "SHFE.cu2702C70000");
        ASSERT_TRUE(ledger.onReceived(r, 20261221, 1003, &key, &overflow));    // 跨合约同号不丢

        // 单合约 64 条上限
        OptionRfqLedger capLedger;
        for (int i = 0; i < 64; ++i) {
            wtp::WTSRfqInfo x{};
            std::snprintf(x.rfqId, sizeof(x.rfqId), "R-%d", i);
            std::snprintf(x.stdCode, sizeof(x.stdCode), "SHFE.cu2701C70000");
            ASSERT_TRUE(capLedger.onReceived(x, 20261221, 1000 + i));
        }
        wtp::WTSRfqInfo extra{};
        std::snprintf(extra.rfqId, sizeof(extra.rfqId), "R-OVER");
        std::snprintf(extra.stdCode, sizeof(extra.stdCode), "SHFE.cu2701C70000");
        ASSERT_TRUE(!capLedger.onReceived(extra, 20261221, 2000, &key, &overflow));
        ASSERT_TRUE(overflow);
        ASSERT_EQ(capLedger.overflowCount(), 1u);

        // 状态迁移：Quoted 保持活跃并关联 pairKey，Canceled 移入完成表并出队
        ASSERT_TRUE(ledger.find("20261221|SHFE.cu2701C70000|RFQ-SAME") != nullptr);
        ledger.find("20261221|SHFE.cu2701C70000|RFQ-SAME")->pairKey = 12345;
        ASSERT_EQ(ledger.keyByPair(12345), "20261221|SHFE.cu2701C70000|RFQ-SAME");
        ledger.transition("20261221|SHFE.cu2701C70000|RFQ-SAME", RfqState::Quoted, 1500);
        ASSERT_EQ(ledger.activeCount(), 3u);
        ledger.transition("20261221|SHFE.cu2701C70000|RFQ-SAME", RfqState::Canceled, 1600, "done");
        ASSERT_EQ(ledger.activeCount(), 2u);
        ASSERT_EQ(ledger.completedCount(), 1u);
        ASSERT_EQ(ledger.queueFor("SHFE.cu2701C70000")->size(), 1u);   // 仅移除已终态的 20261221 键，20261222 仍在队
        ASSERT_TRUE(!ledger.snapshot(200).empty());
    }
    std::cout << "  PASS" << std::endl;
}

void test_rfq_budget_and_metric_conservation() {
    std::cout << "=== test_rfq_budget_and_metric_conservation ===" << std::endl;
    OptionRfqLedger l;
    wtp::WTSRfqInfo r{};
    std::snprintf(r.rfqId, sizeof(r.rfqId), "RFQ-B1");
    std::snprintf(r.stdCode, sizeof(r.stdCode), "SHFE.cu2701C70000");
    std::string key;
    ASSERT_TRUE(l.onReceived(r, 20261222, 1000, &key, nullptr, 5000.0));
    ASSERT_EQ(l.receivedTotal(), 1u);

    // 加预算恰好一次
    ASSERT_TRUE(l.chargeBudget(key));
    ASSERT_TRUE(!l.chargeBudget(key));
    ASSERT_EQ(l.budgetChargedCount(), 1u);

    // Sending 不写 sentMs、不释放预算
    l.transition(key, RfqState::Sending, 1200, "prioritized");
    ASSERT_EQ(l.budgetChargedCount(), 1u);
    ASSERT_EQ(l.find(key)->sentMs, 0u);
    ASSERT_EQ(l.sentTotal(), 0u);

    // Quoted 写 sentMs 且释放切换中预算；重复 Quoted 不重复计数
    l.transition(key, RfqState::Quoted, 1300, "sent");
    ASSERT_EQ(l.budgetChargedCount(), 0u);
    ASSERT_EQ(l.sentTotal(), 1u);
    ASSERT_EQ(l.onTimeTotal(), 1u);
    l.transition(key, RfqState::Quoted, 1400, "dup");
    ASSERT_EQ(l.sentTotal(), 1u);

    // 终态不再重复扣减已释放的预算
    l.transition(key, RfqState::Canceled, 2000, "done");
    ASSERT_EQ(l.budgetChargedCount(), 0u);

    // releaseBudget 幂等
    wtp::WTSRfqInfo r2{};
    std::snprintf(r2.rfqId, sizeof(r2.rfqId), "RFQ-B2");
    std::snprintf(r2.stdCode, sizeof(r2.stdCode), "SHFE.cu2701C70000");
    std::string key2;
    l.onReceived(r2, 20261222, 2100, &key2);
    ASSERT_TRUE(l.chargeBudget(key2));
    ASSERT_EQ(l.budgetChargedCount(), 1u);
    ASSERT_TRUE(l.releaseBudget(key2));
    ASSERT_TRUE(!l.releaseBudget(key2));
    ASSERT_EQ(l.budgetChargedCount(), 0u);

    // resetBudgetTracking 清空全部占用；跨日重置当日计数器
    l.onReceived(r, 20261222, 3000, &key);   // 新 key? 同 key 已 terminal 在 completedKeys -> false，另用新号
    wtp::WTSRfqInfo r3{};
    std::snprintf(r3.rfqId, sizeof(r3.rfqId), "RFQ-B3");
    std::snprintf(r3.stdCode, sizeof(r3.stdCode), "SHFE.cu2701C70000");
    l.onReceived(r3, 20261222, 3100, &key);
    l.chargeBudget(key);
    ASSERT_EQ(l.budgetChargedCount(), 1u);
    l.resetBudgetTracking();
    ASSERT_EQ(l.budgetChargedCount(), 0u);
    l.rollDay(20261223);
    ASSERT_EQ(l.receivedTotal(), 0u);
    ASSERT_EQ(l.sentTotal(), 0u);

    // v6.3: CoveredByContinuous 终态——记 sentMs/sentTotal/onTimeTotal、释放预算、进完成环不滞留 _active、不计失败类计数
    wtp::WTSRfqInfo rc{};
    std::snprintf(rc.rfqId, sizeof(rc.rfqId), "RFQ-COV");
    std::snprintf(rc.stdCode, sizeof(rc.stdCode), "CFFEX.IO2606-C-4000");
    std::string covKey;
    const size_t activeBefore = l.activeCount();
    ASSERT_TRUE(l.onReceived(rc, 20261223, 5000, &covKey, nullptr, 5000.0));
    l.chargeBudget(covKey);
    ASSERT_EQ(l.budgetChargedCount(), 1u);
    l.transition(covKey, RfqState::CoveredByContinuous, 5300, "covered by continuous");
    ASSERT_EQ(l.coveredTotal(), 1u);
    ASSERT_EQ(l.sentTotal(), 1u);
    ASSERT_EQ(l.onTimeTotal(), 1u);
    ASSERT_EQ(l.budgetChargedCount(), 0u);
    ASSERT_EQ(l.activeCount(), activeBefore);
    ASSERT_TRUE(l.find(covKey) == nullptr);   // 终态已移出 _active
    ASSERT_TRUE(isRfqTerminalState(RfqState::CoveredByContinuous));
    l.transition(covKey, RfqState::CoveredByContinuous, 5400, "dup");
    ASSERT_EQ(l.coveredTotal(), 1u);
    ASSERT_EQ(l.sentTotal(), 1u);
    ASSERT_EQ(l.rejectedTotal(), 0u);
    ASSERT_EQ(l.expiredTotal(), 0u);
    ASSERT_EQ(l.blockedTotal(), 0u);
    l.rollDay(20261224);
    ASSERT_EQ(l.coveredTotal(), 0u);
    std::cout << "  PASS" << std::endl;
}

void test_rfq_not_starved_by_trader_flood() {
    std::cout << "=== test_rfq_not_starved_by_trader_flood ===" << std::endl;
    OptionAsyncEventProcessor proc;
    std::atomic<bool> gate{false};
    std::atomic<bool> blockEntered{false};
    std::atomic<uint64_t> traderSeen{0};
    std::atomic<uint64_t> rfqSeen{0};
    std::atomic<uint64_t> traderAtFullRfq{0};

    AsyncCallbacks cbs;
    cbs.on_trade = [&](const std::string&, uint32_t localid, bool, double, double) {
        if (localid == 999999u) {
            blockEntered.store(true, std::memory_order_release);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!gate.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return;
        }
        traderSeen.fetch_add(1, std::memory_order_relaxed);
    };
    std::vector<std::string> rfqOrder;
    cbs.on_rfq = [&](const wtp::WTSRfqInfo& r) {
        rfqOrder.emplace_back(r.rfqId);
        const uint64_t n = rfqSeen.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n == 128u)
            traderAtFullRfq.store(traderSeen.load(std::memory_order_relaxed), std::memory_order_relaxed);
    };
    proc.setCallbacks(cbs);
    proc.start();

    // 用首笔回调占住 worker，预置 4096 条 trader 积压 + 128 条 RFQ（确定性无竞态）
    proc.enqueue_trade(999999u, "SHFE.cu2701", true, 1.0, 1900.0);
    for (int i = 0; i < 2000 && !blockEntered.load(std::memory_order_acquire); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    ASSERT_TRUE(blockEntered.load(std::memory_order_acquire));

    for (uint32_t i = 1; i <= 4096u; ++i)
        proc.enqueue_trade(i, "SHFE.cu2701", true, 1.0, 1900.0);
    for (int i = 0; i < 128; ++i) {
        wtp::WTSRfqInfo r{};
        std::snprintf(r.rfqId, sizeof(r.rfqId), "RFQ-%d", i);
        std::snprintf(r.stdCode, sizeof(r.stdCode), "SHFE.cu2701C70000");
        ASSERT_TRUE(proc.enqueue_rfq(r));
    }

    gate.store(true, std::memory_order_release);
    // 等待 128 条 RFQ 全部被消费（旧实现需等 trader 积压降到 256 以下后才轮到 RFQ）
    for (int i = 0; i < 3000 && rfqSeen.load(std::memory_order_relaxed) < 128u; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

    proc.stop();   // stop 排空剩余队列并 join worker 后读取容器安全
    ASSERT_EQ(rfqSeen.load(), 128u);
    // 确定性验证：第 128 条 RFQ 到达时，已处理的 trader 事件不得超过 2 拍配额（2*256=512）。
    // 旧代码此处 >= 3841（需先把 4096 条 trader 排空到 <256 才轮到 RFQ）；新代码恰为 512。
    ASSERT_EQ(traderAtFullRfq.load(), 512u);
    ASSERT_EQ(rfqOrder.size(), 128u);
    for (int i = 0; i < 128; ++i) {
        char expected[32];
        std::snprintf(expected, sizeof(expected), "RFQ-%d", i);
        ASSERT_TRUE(rfqOrder[i] == expected);
    }
    std::cout << "  PASS" << std::endl;
}

int main() {
    std::cout << "========================================" << std::endl;
    std::cout << "WtOptionCore Async Event Processor Tests" << std::endl;
    std::cout << "========================================" << std::endl;

    test_timer_survives_md_saturation_and_trader_requeue();
    test_md_overflow_coalesces_ticks_by_code();
    test_trader_events_preserve_fifo_order();
    test_control_event_wakes_quiet_worker();
    test_control_events_survive_full_queue();
    test_shutdown_drains_trader_queue();
    test_inline_context_guard_and_multi_producer();
    test_cancel_reject_delivered_as_control_event();
    test_rfq_bounded_queue_and_ledger();
    test_rfq_budget_and_metric_conservation();
    test_rfq_not_starved_by_trader_flood();

    std::cout << "\nALL TESTS PASSED" << std::endl;
    return 0;
}
