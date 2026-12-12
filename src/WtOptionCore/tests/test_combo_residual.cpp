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
#include "../ComboOrders.h"
#include "../OptionData.h"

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

} // namespace

int main() {
    test_spread_residual_leg_is_unwound();
    test_simul_send_failure_stops_and_cancels();
    std::cout << "ALL combo-residual tests PASSED" << std::endl;
    return 0;
}
