/*!
 * ile test_combo_residual.cpp
 * rief S0-4 回归单测：「组合单残腿」。
 *
 * 回放覆盖了组合单路径但全程零残腿事件（见
 * analysis/signal-coupling-review-and-replay-2026-12-12.md §7.2），因此用单测钉住。
 *
 * 历史：这两个用例最初是 characterization（断言缺陷行为）。S0-4 修复后断言已翻转：
 *   - Spread：leg1 已成交的量在 leg2 对冲发送失败后**必须**有反向平仓单
 *     （markFailed 原来只调 cancelAll，而 cancelAll 只撤未成交挂单）；
 *   - Simul：某腿发送失败后**立即停止**发后续腿、**自撤**已发出的腿、返回 PartialSend，
 *     而调用方（HftOptionStrategy.cpp）现在会保留该对象直到所有 id 终态。
 *
 * 组合单只依赖 ComboExecContext（ComboOrders.h:17-24），不需要 OptionGrid /
 * OrderGateway / IHftStraCtx，因此本文件是自包含的。
 */
#include "trading/ComboOrders.h"
#include "data/OptionData.h"

#include <iostream>
#include <cstdlib>
#include <string>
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

struct SentRec { std::string code; bool buy; double price; uint32_t qty; uint32_t id; };

// ---------------------------------------------------------------------------
// ① Spread：leg1 部分成交 + leg2 对冲发送失败（sendOrder 返回 0）。
// ---------------------------------------------------------------------------
void test_spread_residual_leg_is_unwound() {
    std::cout << "=== test_spread_residual_leg_is_unwound ===" << std::endl;

    std::vector<SentRec> sent;
    std::vector<uint32_t> canceled;
    uint32_t nextId = 100;

    ComboExecContext ctx;
    ctx.sendOrder = [&](const std::string& code, bool isBuy, double price, uint32_t qty)
                       -> uint32_t {
        // The hedge leg (L2) always fails to send; everything else succeeds.
        if (code == "L2") {
            sent.push_back({code, isBuy, price, qty, 0});
            return 0;
        }
        const uint32_t id = nextId++;
        sent.push_back({code, isBuy, price, qty, id});
        return id;
    };
    ctx.cancelOrder = [&](uint32_t id) { canceled.push_back(id); return true; };
    ctx.getTime = []() { return 0.0; };

    OptionInfo i1; i1.code = "L1";
    OptionInfo i2; i2.code = "L2";
    OptionData o1(i1);
    OptionData o2(i2);

    SpreadComboOrder combo("spread", 5, 0.5, &ctx);
    combo.setupLegs(&o1, /*leg1IsBuy*/ true, &o2, /*leg2IsBuy*/ false, 10.0, 20.0);
    ASSERT_TRUE(combo.sendOrders() == ComboOrder::SendResult::Success);
    ASSERT_EQ(sent.size(), 1u);
    const uint32_t leg1Id = sent[0].id;
    ASSERT_TRUE(leg1Id != 0);

    // leg1 partially fills 2 of 5 -> the combo tries to hedge 2 on leg2,
    // and that send fails (id == 0).
    ASSERT_TRUE(combo.onLegFill(leg1Id, 2));

    // FIXED: the 2 filled lots are flattened with a reverse L1 order.
    uint32_t unwindQty = 0;
    uint32_t unwindId = 0;
    for (const auto& s : sent) {
        if (s.code == "L1" && !s.buy) {      // leg1 was a BUY -> unwind is a SELL
            unwindQty = s.qty;
            unwindId = s.id;
        }
    }
    ASSERT_EQ(unwindQty, 2u);
    ASSERT_TRUE(unwindId != 0);
    ASSERT_TRUE(combo.isFailed());

    // The flatten order must keep the object alive until it is terminal, and
    // its fills/terminals must be routed back (not mistaken for a leg).
    ASSERT_TRUE(combo.hasOpenOrders());
    ASSERT_TRUE(combo.onLegFill(unwindId, 2));
    ASSERT_TRUE(combo.onLegTerminal(unwindId, true, 0));

    // A late hedge fill after the failure must re-run the flatten for the new
    // net exposure (idempotent: only the not-yet-unwound part is sent).
    const size_t sentBefore = sent.size();
    ASSERT_TRUE(combo.onLegFill(leg1Id, 1));   // leg1 fills 1 more (3 total)
    ASSERT_EQ(sent.size(), sentBefore + 1u);
    ASSERT_EQ(sent.back().code, std::string("L1"));
    ASSERT_TRUE(!sent.back().buy);
    ASSERT_EQ(sent.back().qty, 1u);

    std::cout << "  PASS (filled leg1 lots are flattened; late fills re-flatten)" << std::endl;
}

// ---------------------------------------------------------------------------
// ② Simul：某腿发送失败 -> 立即停止、自撤已发出的腿、返回 PartialSend。
// ---------------------------------------------------------------------------
void test_simul_send_failure_stops_and_cancels() {
    std::cout << "=== test_simul_send_failure_stops_and_cancels ===" << std::endl;

    std::vector<SentRec> sent;
    std::vector<uint32_t> canceled;
    uint32_t nextId = 500;

    ComboExecContext ctx;
    ctx.sendOrder = [&](const std::string& code, bool isBuy, double price, uint32_t qty)
                       -> uint32_t {
        if (code == "B") {                      // the middle leg fails to send
            sent.push_back({code, isBuy, price, qty, 0});
            return 0;
        }
        const uint32_t id = nextId++;
        sent.push_back({code, isBuy, price, qty, id});
        return id;
    };
    ctx.cancelOrder = [&](uint32_t id) { canceled.push_back(id); return true; };
    ctx.getTime = []() { return 0.0; };

    std::vector<SimulComboOrder::LegInput> legs = {
        {"A", true,  1.0, 1},
        {"B", false, 2.0, 2},
        {"C", true,  3.0, 1},
    };
    SimulComboOrder combo("fly", legs, &ctx);
    const auto r = combo.sendOrders();

    // FIXED:
    //   - the loop stops at the failure (leg C is never sent);
    //   - the already-sent leg A is cancelled;
    //   - PartialSend tells the caller that ids exist on the venue.
    ASSERT_TRUE(r == ComboOrder::SendResult::PartialSend);
    ASSERT_EQ(sent.size(), 2u);
    ASSERT_EQ(sent[0].code, std::string("A"));
    ASSERT_EQ(sent[1].code, std::string("B"));
    ASSERT_EQ(canceled.size(), 1u);
    ASSERT_EQ(canceled[0], sent[0].id);
    ASSERT_TRUE(combo.isFailed());
    ASSERT_TRUE(!combo.isActive());

    // A leg that trades between the cancel request and its ack must be
    // flattened (cancel is not instantaneous).
    ASSERT_TRUE(combo.onLegFill(sent[0].id, 1));
    bool unwindSent = false;
    for (const auto& s : sent)
        if (s.code == "A" && !s.buy) unwindSent = true;
    ASSERT_TRUE(unwindSent);

    std::cout << "  PASS (partial send stops, self-cancels and unwinds)" << std::endl;
}

// ---------------------------------------------------------------------------
// ③ 2026-12-13 hardening: cross-leg late fill AFTER an unwind was already sent
//    must NOT leave a naked residual (the 12-12 cross-leg formula missed this).
// ---------------------------------------------------------------------------
void test_spread_cross_leg_late_fill_after_unwind() {
    std::cout << "=== test_spread_cross_leg_late_fill_after_unwind ===" << std::endl;

    std::vector<SentRec> sent;
    uint32_t nextId = 700;
    double nowSec = 10.0;
    ComboExecContext ctx;
    ctx.sendOrder = [&](const std::string& code, bool isBuy, double price, uint32_t qty) -> uint32_t {
        const uint32_t id = nextId++;
        sent.push_back({code, isBuy, price, qty, id});
        return id;
    };
    ctx.cancelOrder = [](uint32_t) { return true; };
    ctx.getTime = [&]() { return nowSec; };

    OptionInfo i1; i1.code = "L1";
    OptionInfo i2; i2.code = "L2";
    OptionData o1(i1), o2(i2);

    SpreadComboOrder combo("spread", 5, 0.5, &ctx);
    combo.setupLegs(&o1, true, &o2, false, 10.0, 20.0);
    ASSERT_TRUE(combo.sendOrders() == ComboOrder::SendResult::Success);
    const uint32_t leg1Id = sent[0].id;

    // leg1 fills 5 -> hedge 5 sent on L2.
    ASSERT_TRUE(combo.onLegFill(leg1Id, 5));
    const uint32_t leg2Id = sent.back().id;
    ASSERT_EQ(sent.back().qty, 5u);

    // L2 fills only 2, then is cancelled -> combo fails and flattens BOTH legs
    // independently (SELL 5 L1 + BUY 2 L2 already in flight).
    ASSERT_TRUE(combo.onLegFill(leg2Id, 2));
    const size_t beforeFail = sent.size();
    ASSERT_TRUE(combo.onLegTerminal(leg2Id, true, 3));
    ASSERT_TRUE(combo.isFailed());
    ASSERT_EQ(sent.size(), beforeFail + 2u);   // flatten L1 (5) + flatten L2 (2)
    const SentRec uwL1 = sent[beforeFail];
    const SentRec uwL2 = sent[beforeFail + 1];
    ASSERT_TRUE(!uwL1.buy && uwL1.qty == 5u);
    ASSERT_TRUE(uwL2.buy && uwL2.qty == 2u);

    // Late fill on L2 BEFORE its cancel ack: net L2 is now -4 while only 2 BUY
    // are in flight -> must send 2 MORE BUY L2 (12-12 formula sent 0).
    const size_t beforeLate = sent.size();
    ASSERT_TRUE(combo.onLegFill(leg2Id, 2));
    ASSERT_EQ(sent.size(), beforeLate + 1u);
    ASSERT_EQ(sent.back().code, std::string("L2"));
    ASSERT_TRUE(sent.back().buy);
    ASSERT_EQ(sent.back().qty, 2u);

    // Complete all flatten fills -> both legs must be exactly flat.
    ASSERT_TRUE(combo.onLegFill(uwL1.id, 5));
    ASSERT_TRUE(combo.onLegFill(uwL2.id, 2));
    ASSERT_TRUE(combo.onLegFill(sent.back().id, 2));
    ASSERT_TRUE(combo.onLegTerminal(uwL1.id, true, 0));
    ASSERT_TRUE(combo.onLegTerminal(uwL2.id, true, 0));
    ASSERT_TRUE(combo.onLegTerminal(sent.back().id, true, 0));
    ASSERT_TRUE(!combo.hasOpenOrders());

    std::cout << "  PASS (late sibling fill re-flattened; both legs end flat)" << std::endl;
}

// ---------------------------------------------------------------------------
// ④ 2026-12-13 hardening: rejected / timed-out flatten releases in-flight qty
//    and re-prices off the live touch, bounded by kMaxUnwindReprices.
// ---------------------------------------------------------------------------
void test_unwind_reject_and_timeout_reprice() {
    std::cout << "=== test_unwind_reject_and_timeout_reprice ===" << std::endl;

    std::vector<SentRec> sent;
    std::vector<uint32_t> canceled;
    uint32_t nextId = 900;
    double nowSec = 100.0;
    ComboExecContext ctx;
    ctx.sendOrder = [&](const std::string& code, bool isBuy, double price, uint32_t qty) -> uint32_t {
        if (code == "L2") return 0;   // hedge send fails
        const uint32_t id = nextId++;
        sent.push_back({code, isBuy, price, qty, id});
        return id;
    };
    ctx.cancelOrder = [&](uint32_t id) { canceled.push_back(id); return true; };
    ctx.getTime = [&]() { return nowSec; };
    ctx.getUnwindPrice = [](const std::string&, bool isBuy, double) -> double {
        return isBuy ? 101.0 : 99.0;   // live touch
    };

    OptionInfo i1; i1.code = "L1";
    OptionInfo i2; i2.code = "L2";
    OptionData o1(i1), o2(i2);

    SpreadComboOrder combo("spread", 5, 0.5, &ctx);
    combo.setUnwindTimeoutSec(2.0);
    combo.setupLegs(&o1, true, &o2, false, 10.0, 20.0);
    ASSERT_TRUE(combo.sendOrders() == ComboOrder::SendResult::Success);
    const uint32_t leg1Id = sent[0].id;
    ASSERT_TRUE(combo.onLegFill(leg1Id, 2));

    // Unwind #1 priced off live bid (99.0), rejected with 2 left -> immediate re-price.
    const SentRec uw1 = sent.back();
    ASSERT_EQ(uw1.price, 99.0);
    const size_t n1 = sent.size();
    ASSERT_TRUE(combo.onLegTerminal(uw1.id, true, 2));
    ASSERT_EQ(sent.size(), n1 + 1u);
    const SentRec uw2 = sent.back();

    // Unwind #2 rests > 2s -> checkUnwindTimeout cancels it; terminal re-prices (#3).
    nowSec += 2.1;
    ASSERT_TRUE(combo.checkUnwindTimeout());
    ASSERT_EQ(canceled.back(), uw2.id);
    const size_t n2 = sent.size();
    ASSERT_TRUE(combo.onLegTerminal(uw2.id, true, 2));
    ASSERT_EQ(sent.size(), n2 + 1u);

    // Exhaust the remaining reprice budget (#4, #5): #5 is the last order sent.
    for (int k = 0; k < 2; ++k) {
        const SentRec cur = sent.back();
        ASSERT_TRUE(combo.onLegTerminal(cur.id, true, 2));
    }
    const size_t capped = sent.size();
    const uint32_t lastLiveId = sent.back().id;
    ASSERT_TRUE(combo.onLegTerminal(lastLiveId, true, 2));   // processed, budget exhausted
    ASSERT_EQ(sent.size(), capped);   // no #6 -> no infinite loop
    ASSERT_TRUE(!combo.onLegTerminal(lastLiveId, true, 2));  // already terminal

    std::cout << "  PASS (reject/timeout release in-flight and reprice; capped)" << std::endl;
}

// ---------------------------------------------------------------------------
// ⑤ 2026-12-13 hardening: Simul fallback unwind applies 1-tick aggression.
// ---------------------------------------------------------------------------
void test_simul_unwind_tick_aggression() {
    std::cout << "=== test_simul_unwind_tick_aggression ===" << std::endl;
    std::vector<SentRec> sent;
    uint32_t nextId = 1100;
    ComboExecContext ctx;
    ctx.sendOrder = [&](const std::string& code, bool isBuy, double price, uint32_t qty) -> uint32_t {
        if (code == "B") return 0;
        const uint32_t id = nextId++;
        sent.push_back({code, isBuy, price, qty, id});
        return id;
    };
    ctx.cancelOrder = [](uint32_t) { return true; };
    ctx.getTime = []() { return 1.0; };

    SimulComboOrder combo("fly", {{"A", true, 10.0, 1, 0.5}, {"B", false, 20.0, 1, 0.5}}, &ctx);
    ASSERT_TRUE(combo.sendOrders() == ComboOrder::SendResult::PartialSend);
    const uint32_t legA = sent[0].id;
    ASSERT_TRUE(combo.onLegFill(legA, 1));
    ASSERT_EQ(sent.back().code, std::string("A"));
    ASSERT_TRUE(!sent.back().buy);
    ASSERT_EQ(sent.back().price, 9.5);   // 10.0 - 1 tick (0.5), not raw 10.0

    std::cout << "  PASS (Simul fallback unwind improves by 1 tick)" << std::endl;
}

} // namespace

int main() {
    test_spread_residual_leg_is_unwound();
    test_simul_send_failure_stops_and_cancels();
    test_spread_cross_leg_late_fill_after_unwind();
    test_unwind_reject_and_timeout_reprice();
    test_simul_unwind_tick_aggression();
    std::cout << "ALL combo-residual tests PASSED" << std::endl;
    return 0;
}
