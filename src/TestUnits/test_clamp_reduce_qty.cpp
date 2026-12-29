/*!
 * \file test_clamp_reduce_qty.cpp
 * \brief P0-2: 减仓数量截断原语 clampReduceQty 与生产 RiskLiquidator::reduceContract 真实行为测试
 *
 * 2026-12-23 审计整改后的真实生产语义 (源码核实):
 *   1. `clampReduceQty(requested_qty, actual_position)` (RiskLiquidator.h):
 *        - `requested_qty <= 0` 或 `|actual_position| < 0.01` → 返回 `0`;
 *        - 否则返回 `min(requested_qty, |actual_position|)` —— 永远截到实际净持仓绝对值。
 *   2. `RiskLiquidator::reduceContract` 经 `deps.order_router` (真 OrderRouter) 走
 *      `submitExitLong` / `submitExitShort` -> `ctx->stra_exit_long` / `stra_exit_short`
 *      显式纯平仓 offset (WOT_CLOSE / WOT_CLOSETODAY), **不走带 AT_Open 尾规则的 stra_buy/stra_sell**:
 *        - 持仓 position > 0 (减多) 用 submitExitLong (内部 stra_exit_long = 卖平多, 价格取 bid1 回退 last/ask);
 *        - 持仓 position < 0 (平空) 用 submitExitShort (内部 stra_exit_short = 买平空, 价格取 ask1 回退 last/bid);
 *        - exec_qty = floor(clampReduceQty(qty, |pos|)), 对手价缺失回退 last_price/另一侧, 全部无效才 skip;
 *        - 被 rate_limited/self_trade_blocked/rejected 或返回无有效 localid (0/UINT_MAX) 时返回 0.0 不谎报手数。
 */

#include "../WtFutuCore/risk/RiskLiquidator.h"
#include "../WtFutuCore/order/OrderRouter.h"
#include "../WtFutuCore/order/OrderIdUtils.h"
#include "../Includes/IUftStraCtx.h"
#include "gtest/gtest/gtest.h"

#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

using namespace futu;

namespace
{

struct ExitCallRecord
{
    bool is_exit_long; // true = stra_exit_long (平多/卖), false = stra_exit_short (平空/买)
    std::string code;
    double price;
    double qty;
    bool is_today;
    int flag;
};

class RecordingUftCtx : public wtp::IUftStraCtx
{
public:
    explicit RecordingUftCtx() : wtp::IUftStraCtx("clamp_ut") {}

    uint32_t id() override { return 1; }
    void on_init() override {}
    void on_tick(const char*, wtp::WTSTickData*) override {}
    void on_order_queue(const char*, wtp::WTSOrdQueData*) override {}
    void on_order_detail(const char*, wtp::WTSOrdDtlData*) override {}
    void on_transaction(const char*, wtp::WTSTransData*) override {}

    uint32_t stra_get_date() override { return 20261223; }
    uint32_t stra_get_time() override { return 1458; }
    uint32_t stra_get_secs() override { return 0; }

    bool stra_cancel(uint32_t) override { return true; }
    wtp::OrderIDs stra_cancel_all(const char*) override { return {}; }

    wtp::OrderIDs stra_buy(const char*, double, double, int = 0) override
    {
        ++net_buy_calls;
        uint32_t id = next_id++;
        return {id};
    }
    wtp::OrderIDs stra_sell(const char*, double, double, int = 0) override
    {
        ++net_sell_calls;
        uint32_t id = next_id++;
        return {id};
    }
    uint32_t stra_enter_long(const char*, double, double, int = 0) override
    {
        ++net_buy_calls;
        return next_id++;
    }
    uint32_t stra_enter_short(const char*, double, double, int = 0) override
    {
        ++net_sell_calls;
        return next_id++;
    }
    uint32_t stra_exit_long(const char* code, double price, double qty, bool isToday = false, int flag = 0) override
    {
        exits.push_back({true, code ? code : "", price, qty, isToday, flag});
        return forced_exit_id != 0 ? forced_exit_id : next_id++;
    }
    uint32_t stra_exit_short(const char* code, double price, double qty, bool isToday = false, int flag = 0) override
    {
        exits.push_back({false, code ? code : "", price, qty, isToday, flag});
        return forced_exit_id != 0 ? forced_exit_id : next_id++;
    }

    wtp::WTSCommodityInfo* stra_get_comminfo(const char*) override { return nullptr; }
    wtp::WTSKlineSlice* stra_get_bars(const char*, const char*, uint32_t) override { return nullptr; }
    wtp::WTSTickSlice* stra_get_ticks(const char*, uint32_t) override { return nullptr; }
    wtp::WTSOrdDtlSlice* stra_get_order_detail(const char*, uint32_t) override { return nullptr; }
    wtp::WTSOrdQueSlice* stra_get_order_queue(const char*, uint32_t) override { return nullptr; }
    wtp::WTSTransSlice* stra_get_transaction(const char*, uint32_t) override { return nullptr; }
    wtp::WTSTickData* stra_get_last_tick(const char*) override { return nullptr; }
    double stra_get_position(const char*, bool = false, int32_t = 3) override { return 0.0; }
    double stra_enum_position(const char*) override { return 0.0; }
    double stra_get_local_position(const char*) override { return 0.0; }
    double stra_get_price(const char*) override { return 0.0; }
    double stra_get_undone(const char*) override { return 0.0; }

    void stra_sub_ticks(const char*) override {}
    void stra_sub_order_queues(const char*) override {}
    void stra_sub_order_details(const char*) override {}
    void stra_sub_transactions(const char*) override {}
    void stra_log_info(const char*) override {}
    void stra_log_debug(const char*) override {}
    void stra_log_error(const char*) override {}

    uint32_t next_id = 50001;
    uint32_t forced_exit_id = 0;
    int net_buy_calls = 0;
    int net_sell_calls = 0;
    std::vector<ExitCallRecord> exits;
};

struct LiqRig
{
    FutuPortfolio pf;
    OrderRouter router;
    RecordingUftCtx ctx;
    ApplicationDeps deps;
    RiskLiquidator liq;

    LiqRig()
    {
        pf.addContract("CZCE.MA701", 10.0, 1.0, 1.0, 100.0, 100.0, 0.0);
        deps.portfolio = &pf;
        deps.order_router = &router;
        deps.router = &router;
        liq.setDeps(deps);
    }

    void setQuote(double pos, double last, double bid, double ask)
    {
        ContractState* cs = pf.getContract("CZCE.MA701");
        cs->position = pos;
        cs->last_price = last;
        cs->bid1 = bid;
        cs->ask1 = ask;
    }
};

} // namespace

// === 生产 clampReduceQty 原语边界测试 (全部直接调生产函数) ===

TEST(test_clamp_reduce_qty, zero_requested_returns_zero)
{
    EXPECT_DOUBLE_EQ(clampReduceQty(0.0, 100.0), 0.0);
    EXPECT_DOUBLE_EQ(clampReduceQty(-5.0, 100.0), 0.0);
}

TEST(test_clamp_reduce_qty, zero_position_returns_zero)
{
    EXPECT_DOUBLE_EQ(clampReduceQty(10.0, 0.0), 0.0);
    EXPECT_DOUBLE_EQ(clampReduceQty(10.0, 0.005), 0.0);
    EXPECT_DOUBLE_EQ(clampReduceQty(10.0, -0.009), 0.0);
}

TEST(test_clamp_reduce_qty, request_within_position)
{
    EXPECT_DOUBLE_EQ(clampReduceQty(30.0, 50.0), 30.0);
    EXPECT_DOUBLE_EQ(clampReduceQty(30.0, -50.0), 30.0);
}

TEST(test_clamp_reduce_qty, request_exceeds_position_clamps)
{
    EXPECT_DOUBLE_EQ(clampReduceQty(49.0, 36.0), 36.0);
    EXPECT_DOUBLE_EQ(clampReduceQty(100.0, -25.0), 25.0);
}

TEST(test_clamp_reduce_qty, exact_match)
{
    EXPECT_DOUBLE_EQ(clampReduceQty(50.0, 50.0), 50.0);
    EXPECT_DOUBLE_EQ(clampReduceQty(1.0, -1.0), 1.0);
}

TEST(test_clamp_reduce_qty, fractional_position)
{
    EXPECT_NEAR(clampReduceQty(10.0, 7.5), 7.5, 1e-9);
    EXPECT_NEAR(clampReduceQty(3.0, 7.5), 3.0, 1e-9);
}

// === 真实生产路径验证 (真 OrderRouter + 真 stra_exit_* 纯平仓接口, 不走 AT_Open) ===

TEST(test_clamp_reduce_qty, risk_liquidator_long_clamps_to_position_at_bid_pure_exit)
{
    LiqRig rig;
    rig.setQuote(50.0, 3400.0, 3399.0, 3401.0);

    // 请求平 100 > 实际持仓 50: 截到 50, 只发一次 stra_exit_long @ bid1=3399, 绝不走 stra_sell(AT_Open)
    const double sent = rig.liq.reduceContract(&rig.ctx, "CZCE.MA701", 100.0, 1, "ut");
    EXPECT_DOUBLE_EQ(sent, 50.0);
    ASSERT_EQ(rig.ctx.exits.size(), 1u);
    EXPECT_TRUE(rig.ctx.exits[0].is_exit_long);
    EXPECT_DOUBLE_EQ(rig.ctx.exits[0].qty, 50.0);
    EXPECT_DOUBLE_EQ(rig.ctx.exits[0].price, 3399.0);
    EXPECT_EQ(rig.ctx.exits[0].flag, 1);
    EXPECT_EQ(rig.ctx.net_sell_calls, 0) << "减仓绝不允许调用带 AT_Open 的 stra_sell";
    EXPECT_EQ(rig.ctx.net_buy_calls, 0);
}

TEST(test_clamp_reduce_qty, risk_liquidator_short_clamps_to_position_at_ask_pure_exit)
{
    LiqRig rig;
    rig.setQuote(-50.0, 3400.0, 3399.0, 3401.0);

    EXPECT_DOUBLE_EQ(rig.liq.reduceContract(&rig.ctx, "CZCE.MA701", 100.0, 1, "ut"), 50.0);
    ASSERT_EQ(rig.ctx.exits.size(), 1u);
    EXPECT_FALSE(rig.ctx.exits[0].is_exit_long);
    EXPECT_DOUBLE_EQ(rig.ctx.exits[0].qty, 50.0);
    EXPECT_DOUBLE_EQ(rig.ctx.exits[0].price, 3401.0);

    rig.ctx.exits.clear();
    EXPECT_DOUBLE_EQ(rig.liq.reduceContract(&rig.ctx, "CZCE.MA701", 20.0, 1, "ut"), 20.0);
    ASSERT_EQ(rig.ctx.exits.size(), 1u);
    EXPECT_DOUBLE_EQ(rig.ctx.exits[0].qty, 20.0);
    EXPECT_EQ(rig.ctx.net_buy_calls, 0) << "平空绝不允许调用带 AT_Open 的 stra_buy";
}

TEST(test_clamp_reduce_qty, risk_liquidator_price_fallback_and_all_invalid_skip)
{
    LiqRig rig;
    rig.setQuote(0.005, 3400.0, 3399.0, 3401.0); // < 1 手视为不足整手减仓
    EXPECT_DOUBLE_EQ(rig.liq.reduceContract(&rig.ctx, "CZCE.MA701", 10.0, 1, "ut"), 0.0);
    EXPECT_TRUE(rig.ctx.exits.empty());

    // bid1 缺失但 last_price 有效: 回退 last_price 发单 (修复 last<=0 误拒与单边盘口卡死)
    rig.setQuote(30.0, 3400.0, 0.0, 3401.0);
    EXPECT_DOUBLE_EQ(rig.liq.reduceContract(&rig.ctx, "CZCE.MA701", 10.0, 1, "ut"), 10.0);
    ASSERT_EQ(rig.ctx.exits.size(), 1u);
    EXPECT_DOUBLE_EQ(rig.ctx.exits[0].price, 3400.0);

    // 盘口与 last 全部无效才真正跳过
    rig.ctx.exits.clear();
    rig.setQuote(30.0, 0.0, 0.0, 0.0);
    EXPECT_DOUBLE_EQ(rig.liq.reduceContract(&rig.ctx, "CZCE.MA701", 10.0, 1, "ut"), 0.0);
    EXPECT_TRUE(rig.ctx.exits.empty());

    // last_price=0 但盘口 bid1 有效仍应发单 (盘口有效即可定价)
    rig.setQuote(30.0, 0.0, 3398.0, 3402.0);
    EXPECT_DOUBLE_EQ(rig.liq.reduceContract(&rig.ctx, "CZCE.MA701", 10.0, 1, "ut"), 10.0);
    ASSERT_EQ(rig.ctx.exits.size(), 1u);
    EXPECT_DOUBLE_EQ(rig.ctx.exits[0].price, 3398.0);
}

TEST(test_clamp_reduce_qty, risk_liquidator_invalid_localid_returns_zero_not_lie)
{
    LiqRig rig;
    rig.setQuote(50.0, 3400.0, 3399.0, 3401.0);

    rig.ctx.forced_exit_id = UINT32_MAX; // 框架同步拒发哨兵: 发单失败必须返回 0 而非谎报计划量
    EXPECT_DOUBLE_EQ(rig.liq.reduceContract(&rig.ctx, "CZCE.MA701", 10.0, 1, "ut"), 0.0);

    rig.ctx.forced_exit_id = 0; // forced_exit_id==0 时 mock 回退自增有效 id; 测 0 需直接模拟
    struct ZeroCtx : public RecordingUftCtx
    {
        uint32_t stra_exit_long(const char*, double, double, bool = false, int = 0) override { return 0; }
    } zctx;
    EXPECT_DOUBLE_EQ(rig.liq.reduceContract(&zctx, "CZCE.MA701", 10.0, 1, "ut"), 0.0);
}

TEST(test_clamp_reduce_qty, taker_reduce_scenario)
{
    double pos = 669.0;
    double max_pos = 30.0;
    double target_util = 0.8;
    double target = max_pos * target_util;
    double qty = std::floor(std::abs(pos) - target);
    double clamped = clampReduceQty(qty, pos);

    EXPECT_DOUBLE_EQ(qty, 645.0);
    EXPECT_DOUBLE_EQ(clamped, 645.0);
    EXPECT_DOUBLE_EQ(clampReduceQty(clamped + 100.0, pos), 669.0);
}

TEST(test_clamp_reduce_qty, taker_reduce_near_flat)
{
    double pos = 30.0;
    double target = 30.0 * 0.8;
    double qty = std::floor(std::abs(pos) - target);
    double clamped = clampReduceQty(qty, pos);

    EXPECT_DOUBLE_EQ(clamped, 6.0);
}
