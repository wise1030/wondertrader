/*!
 * ile test_ctg_retry_closure.cpp
 * rief S0-9 回归单测：「重试缺口 / 静止批次 TTL」。
 *
 * 回放无法验证这条路径（cancel-ack 风暴被证明是仿真时钟伪影，见
 * analysis/signal-coupling-review-and-replay-2026-12-12.md §7.2），因此用单测钉住。
 *
 * 历史：这两个用例最初是 characterization（断言缺陷行为）。S0-9 修复后断言已翻转，
 * 现在它们是回归测试 —— 修复内容：
 *   1. ControllableTradingGrid::drainPendingQuotes 不再在 m_pendingQuotes 为空时早退，
 *      每批都跑维护通道（TTL + cancel-ack watchdog + 重试驱动）；
 *   2. OQM 新增 send-fail 闩（网关返回 id==0）：既无 on_order 也无 on_entrust 回调，
 *      原先 OTD 镜像声称该档已挂出、tracker 为空，check_markets 恒得 UT_NONE ⇒ 永久静止；
 *   3. TTL 通过 OQM::expireTtl() 单独驱动，**不**走 updateOrders 的 diff 路径 ——
 *      否则 TTL 撤单后 tracker 空、desired 未变，下一次 diff 会立刻重发（send→TTL→send 抖动）。
 */
#include "trading/ControllableTradingGrid.h"
#include "trading/OptionTradingGrid.h"
#include "data/OptionGrid.h"
#include "risk/OptionRisk.h"
#include "data/ExpiryData.h"
#include "trading/OrderGateway.h"
#include "quote/OptionQuoteManager.h"

#include <iostream>
#include <cstdlib>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

using namespace wt_option;

#define ASSERT_TRUE(a) do { \
    if (!(a)) { std::cerr << "FAIL: " #a " @line " << __LINE__ << std::endl; std::exit(1); } \
} while (0)
#define ASSERT_EQ(a, b) do { \
    if (!((a) == (b))) { std::cerr << "FAIL: " #a " == " #b " @line " << __LINE__ \
                  << std::endl; std::exit(1); } \
} while (0)

namespace {

/// Minimal futures-leg fixture mirroring tests/test_enhancements.cpp:1040.
struct Fixture {
    std::shared_ptr<OptionGrid> grid;
    std::shared_ptr<OptionRisk> risk;
    std::shared_ptr<OptionTradingGrid> otg;
    std::shared_ptr<ExpiryData> ed;
    std::shared_ptr<UnderlyingTradingData> utd;
    std::shared_ptr<OptionQuoteManager> qm;
    std::shared_ptr<OptionTraderContext> ctx;

    double now = 1000.0;
    uint32_t nextId = 1000;
    uint32_t submits = 0;
    uint32_t cancels = 0;
    bool failSubmits = false;          // simulate "new order send failed" (id == 0)
    bool deliverCancelAck = true;      // production delivers cancel acks back to the OQM
    bool localBlocked = false;         // deterministic local gate (channel/backoff)
    std::unordered_map<uint32_t, std::pair<bool, double>> idInfo;   // id -> (isBuy, qty)

    explicit Fixture(double timeInForceMs, uint32_t maxSendFailRetries = 5) {
        grid = std::make_shared<OptionGrid>("TEST", "TEST.UNDER", nullptr, nullptr);
        risk = std::make_shared<OptionRisk>(grid);
        otg  = std::make_shared<OptionTradingGrid>(grid);
        otg->setPositionRisk(risk);

        OptionQuoteManager::Config cfg;
        cfg.max_side_orders = 5;
        cfg.enable_quote_api = false;                       // single-order path
        cfg.quote_style = OptionQuoteManager::Config::QS_BUYSELL;
        cfg.time_in_force_ms = timeInForceMs;
        cfg.send_fail_max_retries = maxSendFailRetries;
        otg->setFutureOQMConfig(cfg);
        otg->setTimeFn([this]() { return now; });
        otg->setSendBlockedFn([this](const std::string&, OptionQuoteManager::SendKind) { return localBlocked; });

        OrderGateway::Handlers handlers;
        handlers.submitQuote = [&](const std::string&, double, uint32_t, double, uint32_t) {
            return std::make_pair(0u, 0u);
        };
        handlers.submitOrder = [&](const std::string&, bool isBuy, double, uint32_t qty) {
            ++submits;
            if (failSubmits) return std::vector<uint32_t>{};   // send failure -> id == 0
            const uint32_t id = nextId++;
            idInfo[id] = {isBuy, static_cast<double>(qty)};
            return std::vector<uint32_t>{id};
        };
        handlers.cancelOrder = [&](uint32_t id) {
            ++cancels;
            auto it = idInfo.find(id);
            if (deliverCancelAck && it != idInfo.end() && qm)
                qm->onOrderStatusChange(id, it->second.first, it->second.second, 0, 0.0, true);
            return true;
        };
        handlers.cancelAll = [](const std::string&) { return CancelSweepResult{}; };
        otg->setOrderGateway(std::make_shared<OrderGateway>(handlers));

        ed = std::make_shared<ExpiryData>(202612, "TEST");
        ed->setHedgeCode("TEST.HEDGE");
        otg->onAddExpiry(ed);
        utd = otg->getUnderlyingTradingData("TEST.HEDGE");
        ASSERT_TRUE(utd != nullptr);
        ASSERT_TRUE(utd->getQuoteManager() != nullptr);
        qm = utd->getQuoteManager();

        ctx = std::make_shared<OptionTraderContext>();
        ctx->enabled = true;
        ctx->getTimeFn = [this]() { return now; };

        utd->setActive(true);
    }

    void setDesired(double bid, double ask) {
        utd->ourMarket().clear();
        if (bid > 0) utd->ourMarket().setBid(bid, 1);
        if (ask > 0) utd->ourMarket().setAsk(ask, 1);
    }
};

// ---------------------------------------------------------------------------
// ① 撤单成功 + 新单发送失败 ⇒ 下一批（静止批次）必须补单。
// ---------------------------------------------------------------------------
void test_quiescent_batch_resends_after_send_failure() {
    std::cout << "=== test_quiescent_batch_resends_after_send_failure ===" << std::endl;
    Fixture f(0.0);                       // TIF off: isolate the retry/quiescence path
    ControllableTradingGrid ctg(f.grid, f.ctx);
    ctg.setOTG(f.otg.get());

    // t0: quote bid 99 / ask 101 -> two resting orders.
    f.setDesired(99.0, 101.0);
    ctg.refresh();
    ctg.drainPendingQuotes();
    ASSERT_EQ(f.submits, 2u);
    ASSERT_EQ(f.cancels, 0u);

    // t1: re-quote at 100 / 102 while the NEW order send fails (id == 0).
    //     The old orders are cancelled and acked; nothing is tracked for the
    //     new prices.
    f.failSubmits = true;
    f.setDesired(100.0, 102.0);
    ctg.refresh();
    ctg.drainPendingQuotes();
    ASSERT_TRUE(f.cancels >= 2u);          // old bid + ask cancelled
    const uint32_t submitsAfterT1 = f.submits;

    // Root-cause evidence (still true after the fix): the OTD mirror believes
    // the new prices are live, while the OQM tracker (exchange-side truth) is
    // empty.  That divergence is exactly why check_markets stays silent.
    ASSERT_TRUE(!f.utd->getCurrentMarket().getBestBid().empty());   // mirror = requested
    ASSERT_TRUE(f.qm->getCurrentMarket().getBestBid().empty());     // tracker = reality
    ASSERT_TRUE(f.qm->isSendFailPending());                         // S0-9 latch armed

    // t2: desired unchanged -> check_markets(mirror) == UT_NONE -> quiescent
    //     batch.  The maintenance pass must still re-drive the contract once
    //     the 400ms send-fail backoff has elapsed.
    f.now += 5.0;
    ctg.refresh();
    ctg.drainPendingQuotes();

    // FIXED: both sides are re-sent (the sends still fail in this fixture, so
    // the latch re-arms — what matters is that the level is retried at all).
    ASSERT_EQ(f.submits, submitsAfterT1 + 2u);

    std::cout << "  PASS (quiescent batch retries the unrealized level)" << std::endl;
}

// ---------------------------------------------------------------------------
// ② 静止批次必须执行 TTL，且不得把 TTL 撤掉的档位重新发出去。
// ---------------------------------------------------------------------------
void test_quiescent_batch_runs_ttl() {
    std::cout << "=== test_quiescent_batch_runs_ttl ===" << std::endl;
    Fixture f(1000.0);                    // TIF 1s -> the TTL block sends cancels
    ControllableTradingGrid ctg(f.grid, f.ctx);
    ctg.setOTG(f.otg.get());

    f.setDesired(99.0, 101.0);
    ctg.refresh();
    ctg.drainPendingQuotes();
    ASSERT_EQ(f.submits, 2u);
    ASSERT_EQ(f.cancels, 0u);

    // Time passes beyond the TIF window; desired is unchanged, so the batch is
    // quiescent — the maintenance pass must still expire the TTL.
    f.now += 2.0;
    ctg.refresh();
    ctg.drainPendingQuotes();

    // FIXED: the TTL block ran (driven via OQM::expireTtl, not updateOrders).
    ASSERT_EQ(f.cancels, 2u);

    // ... and it must NOT have re-sent the level it just pulled: the
    // maintenance pass is cancel-only, so a diffing drive would have turned
    // TTL into send -> TTL-cancel -> send churn.
    ASSERT_EQ(f.submits, 2u);

    std::cout << "  PASS (quiescent batch expires TTL without re-sending)" << std::endl;
}

// ---------------------------------------------------------------------------
// ③ 2026-12-13 S0-9 hardening: deterministic local blocks never arm the
//    400ms retry latch; transient failures stop at send_fail_max_retries and
//    regain budget only when the desired market changes.
// ---------------------------------------------------------------------------
void test_send_fail_local_block_and_retry_cap() {
    std::cout << "=== test_send_fail_local_block_and_retry_cap ===" << std::endl;

    // (a) Local deterministic block AFTER a successful cancel: old orders are
    //     cancelled (txns>0 -> OTD mirror updated to 100/102), new sends are
    //     locally blocked (id==0).  Quiescent maintenance must NOT arm the
    //     send-fail latch or re-drive the blocked level.
    {
        Fixture f(0.0);
        ControllableTradingGrid ctg(f.grid, f.ctx);
        ctg.setOTG(f.otg.get());
        f.setDesired(99.0, 101.0);
        ctg.refresh();
        ctg.drainPendingQuotes();
        ASSERT_EQ(f.submits, 2u);

        f.localBlocked = true;
        f.failSubmits = true;
        f.setDesired(100.0, 102.0);
        ctg.refresh();
        ctg.drainPendingQuotes();
        ASSERT_TRUE(!f.qm->isSendFailPending());
        const uint32_t n0 = f.submits;

        f.now += 5.0;
        ctg.refresh();
        ctg.drainPendingQuotes();
        ASSERT_EQ(f.submits, n0);   // maintenance pass did NOT re-drive
    }

    // (b) Transient failure with max_retries=2: initial try + 2 retries -> stop.
    {
        Fixture f(0.0, 2);
        ControllableTradingGrid ctg(f.grid, f.ctx);
        ctg.setOTG(f.otg.get());
        f.failSubmits = true;
        f.setDesired(99.0, 101.0);
        ctg.refresh();
        ctg.drainPendingQuotes();          // initial fail -> streak 1
        ASSERT_TRUE(f.qm->isSendFailPending());

        f.now += 1.0;
        ctg.refresh(); ctg.drainPendingQuotes();   // retry 1 -> streak 2
        ASSERT_TRUE(f.qm->isSendFailPending());

        f.now += 2.0;
        ctg.refresh(); ctg.drainPendingQuotes();   // retry 2 -> streak 3 > 2 -> stop
        ASSERT_TRUE(!f.qm->isSendFailPending());
        const uint32_t stopped = f.submits;

        f.now += 10.0;
        ctg.refresh(); ctg.drainPendingQuotes();
        ASSERT_EQ(f.submits, stopped);     // paused until desired changes

        f.setDesired(100.0, 102.0);        // fresh quote -> fresh budget
        ctg.refresh(); ctg.drainPendingQuotes();
        ASSERT_TRUE(f.submits > stopped);
    }

    std::cout << "  PASS (local block skipped; retry capped and reset on new quote)" << std::endl;
}

} // namespace

int main() {
    test_quiescent_batch_resends_after_send_failure();
    test_quiescent_batch_runs_ttl();
    test_send_fail_local_block_and_retry_cap();
    std::cout << "ALL ctg-retry-closure tests PASSED" << std::endl;
    return 0;
}
