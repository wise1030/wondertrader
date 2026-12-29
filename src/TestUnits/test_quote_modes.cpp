/*!
 * \file test_quote_modes.cpp
 * \brief A / B1 / B2 三主报价内核 + 可选 Scout 插件 + ObligationBand 纯函数 + 统计口径/retreat 掩码 回归测试
 *
 * 全用确定可控时钟与记录型 Mock IUftStraCtx, 不真睡、不连真实柜台。
 */
#include "gtest/gtest.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "../WtFutuCore/quoting/QuoteMode.h"
#include "../WtFutuCore/quoting/FutuQuoter.h"
#include "../WtFutuCore/order/UnifiedOrderTracker.h"
#include "../WtFutuCore/risk/FutuRiskMonitor.h"
#include "../WtFutuCore/toxicity/SelfTradeCalibrator.h"
#include "../WtFutuCore/quoting/BilateralQuoteStats.h"
#include "../Includes/IUftStraCtx.h"
#include "../Includes/WTSSessionInfo.hpp"
#include "../Includes/WTSDataDef.hpp"

using namespace futu;

namespace
{

class ModesMockCtx : public wtp::IUftStraCtx
{
public:
    ModesMockCtx() : wtp::IUftStraCtx("quote_modes_mock") {}

    uint32_t id() override { return 1; }
    void on_init() override {}
    void on_tick(const char*, wtp::WTSTickData*) override {}
    void on_order_queue(const char*, wtp::WTSOrdQueData*) override {}
    void on_order_detail(const char*, wtp::WTSOrdDtlData*) override {}
    void on_transaction(const char*, wtp::WTSTransData*) override {}

    uint32_t stra_get_date() override { return 20261227; }
    uint32_t stra_get_time() override { return 1000; }
    uint32_t stra_get_secs() override { return 0; }

    bool stra_cancel(uint32_t localid) override
    {
        ++cancel_calls;
        cancel_ids.push_back(localid);
        return cancel_return;
    }
    wtp::OrderIDs stra_cancel_all(const char*) override { return {}; }

    wtp::OrderIDs stra_buy(const char*, double price, double qty, int = 0) override
    {
        ++buy_calls;
        buy_qtys.push_back(qty);
        buy_prices.push_back(price);
        uint32_t lid = next_localid++;
        return {lid};
    }
    wtp::OrderIDs stra_sell(const char*, double price, double qty, int = 0) override
    {
        ++sell_calls;
        sell_qtys.push_back(qty);
        sell_prices.push_back(price);
        uint32_t lid = next_localid++;
        return {lid};
    }
    uint32_t stra_exit_long(const char*, double, double, bool = false, int = 0) override { return 0; }
    uint32_t stra_exit_short(const char*, double, double, bool = false, int = 0) override { return 0; }

    std::pair<uint32_t, uint32_t> stra_quote(const char*, double bp, double bq, double ap, double aq, const char* = "") override
    {
        ++quote_calls;
        quote_bid_prices.push_back(bp);
        quote_bid_qtys.push_back(bq);
        quote_ask_prices.push_back(ap);
        quote_ask_qtys.push_back(aq);
        std::pair<uint32_t, uint32_t> ids = scripted_quote_pairs.empty()
                                                ? std::make_pair(next_localid, next_localid + 1)
                                                : scripted_quote_pairs.front();
        if (!scripted_quote_pairs.empty())
            scripted_quote_pairs.erase(scripted_quote_pairs.begin());
        next_localid = std::max(next_localid, std::max(ids.first, ids.second) + 1);
        placed_quote_pairs.push_back(ids);
        return ids;
    }

    bool stra_cancel_quote(uint32_t localid) override
    {
        ++cancel_quote_calls;
        cancel_quote_ids.push_back(localid);
        return cancel_quote_return;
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
    double stra_get_local_closeprofit(const char*) override { return 0.0; }
    double stra_get_local_posprofit(const char*) override { return 0.0; }
    double stra_get_price(const char*) override { return 0.0; }
    double stra_get_undone(const char*) override { return 0.0; }
    void stra_sub_ticks(const char*) override {}
    void stra_sub_order_queues(const char*) override {}
    void stra_sub_order_details(const char*) override {}
    void stra_sub_transactions(const char*) override {}
    void stra_log_info(const char*) override {}
    void stra_log_debug(const char*) override {}
    void stra_log_error(const char*) override {}

    uint32_t next_localid = 5000;
    std::vector<double> buy_qtys, sell_qtys, buy_prices, sell_prices;
    std::vector<uint32_t> cancel_ids, cancel_quote_ids;
    std::vector<double> quote_bid_prices, quote_bid_qtys, quote_ask_prices, quote_ask_qtys;
    std::vector<std::pair<uint32_t, uint32_t>> scripted_quote_pairs, placed_quote_pairs;
    int buy_calls = 0, sell_calls = 0, cancel_calls = 0, quote_calls = 0, cancel_quote_calls = 0;
    bool cancel_return = true, cancel_quote_return = true;
};

FutuQuoter::QuoteRequest makeReq(uint64_t now, double mid = 100.0, double l0b = 99.0, double l0a = 101.0,
                                 double bb = 99.0, double ba = 101.0)
{
    FutuQuoter::QuoteRequest r{};
    r.mid = mid;
    r.l0_bid_price = l0b;
    r.l0_ask_price = l0a;
    r.allow_bid = true;
    r.allow_ask = true;
    r.now = now;
    r.upper_limit = 130.0;
    r.lower_limit = 70.0;
    r.best_bid = bb;
    r.best_ask = ba;
    r.uTime = 1000;
    r.sec_in_min = 0;
    return r;
}

QuoterConfig baseModeCfg(QuoteMode m)
{
    QuoterConfig c;
    c.code = "SHFE.rb2612";
    c.quote_mode = m;
    c.base_qty = 10.0;
    c.tick_size = 1.0;
    c.base_spread = 2.0;
    c.min_valid_qty = 5.0;
    c.obligation_min_qty = 5.0;
    c.obligation_max_spread_ticks = 10.0;
    c.price_protection = true;
    c.protect_ticks = 1.0;
    c.max_price_deviation = 20.0;
    c.scout_qty = 1.0;
    return c;
}

bool parseLiveElCovInv(const std::string& line, uint64_t& el, double& cov, std::vector<uint64_t>& inv5)
{
    unsigned long long e = 0;
    double cv = 0.0;
    unsigned int sw = 0;
    unsigned long long i0 = 0, i1 = 0, i2 = 0, i3 = 0, i4 = 0;
    const int m = std::sscanf(line.c_str(),
                              "ts=%*u:%*u type=%*s code=%*s bil=%*llu ses=%*llu ratio=%*f el=%llu cov=%lf "
                              "avg=%*f w0=%*f smp=%*llu sw=%u inv=%llu,%llu,%llu,%llu,%llu",
                              &e, &cv, &sw, &i0, &i1, &i2, &i3, &i4);
    if (m != 8)
        return false;
    el = static_cast<uint64_t>(e);
    cov = cv;
    inv5 = {static_cast<uint64_t>(i0), static_cast<uint64_t>(i1), static_cast<uint64_t>(i2),
            static_cast<uint64_t>(i3), static_cast<uint64_t>(i4)};
    return true;
}

} // namespace

TEST(QuoteModeAndBand, ModeParseStrictAndDefaultB1Enum)
{
    QuoteMode m = QuoteMode::B2;
    EXPECT_TRUE(parseQuoteModeString("A", m));
    EXPECT_EQ(m, QuoteMode::A);
    EXPECT_TRUE(parseQuoteModeString(" B1 ", m));
    EXPECT_EQ(m, QuoteMode::B1);
    EXPECT_TRUE(parseQuoteModeString("B2", m));
    EXPECT_EQ(m, QuoteMode::B2);
    EXPECT_FALSE(parseQuoteModeString("legacy", m)) << "不保留 legacy 分支";
    EXPECT_FALSE(parseQuoteModeString("b1", m)) << "大小写精确 (配置只接受 A/B1/B2)";
    EXPECT_FALSE(parseQuoteModeString("", m));
    EXPECT_STREQ(quoteModeName(QuoteMode::B1), "B1");
}

TEST(QuoteModeAndBand, TeenieStrictPtEffRelaxationAndWidthRiskVerified)
{
    ObligationBandInput in;
    in.mid = 100; in.tick_size = 1; in.best_bid = 99; in.best_ask = 101;
    in.upper_limit = 130; in.lower_limit = 70;
    in.max_spread_ticks = 10;
    in.protect_ticks = 1.0; in.price_protection = true;

    in.raw_bid = 98; in.raw_ask = 102;
    auto r0 = computeObligationBand(in);
    ASSERT_TRUE(r0.valid);
    EXPECT_DOUBLE_EQ(r0.bid, 98.0);
    EXPECT_DOUBLE_EQ(r0.ask, 102.0);
    EXPECT_EQ(r0.used_pt_ticks, 1);
    EXPECT_FALSE(r0.pt_relaxed);

    in.best_bid = 94; in.best_ask = 106; in.mid = 100; in.raw_bid = 90; in.raw_ask = 110;
    auto r_m12 = computeObligationBand(in);
    ASSERT_TRUE(r_m12.valid);
    EXPECT_DOUBLE_EQ(r_m12.bid, 95.0);
    EXPECT_DOUBLE_EQ(r_m12.ask, 105.0);
    EXPECT_EQ(r_m12.used_pt_ticks, 1);
    EXPECT_FALSE(r_m12.pt_relaxed) << "pt=1 已能满足 W_max 时绝不放宽 pt";

    in.best_bid = 94; in.best_ask = 107; in.mid = 100; in.raw_bid = 90; in.raw_ask = 111;
    auto r_m13 = computeObligationBand(in);
    ASSERT_TRUE(r_m13.valid);
    EXPECT_DOUBLE_EQ(r_m13.bid, 96.0); // v2.0 中心保持优先: (96,105) 报价中心精确=100.5 (raw 中心), 宽度 9<=10; 旧顺序挤压给 (95,105)
    EXPECT_DOUBLE_EQ(r_m13.ask, 105.0);
    EXPECT_EQ(r_m13.used_pt_ticks, 2);
    EXPECT_TRUE(r_m13.pt_relaxed);
    EXPECT_LE(r_m13.bid, in.best_bid + 2.0 + 1e-9);
    EXPECT_GE(r_m13.ask, in.best_ask - 2.0 - 1e-9);

    in.best_bid = 92; in.best_ask = 108; in.mid = 100; in.raw_bid = 90; in.raw_ask = 111;
    EXPECT_FALSE(computeObligationBand(in).valid) << "pt_max=2 仍满足不了 W_max=10 时必须返回 invalid 触发宽度风控";

    in.max_spread_ticks = 20;
    auto r_m16_w20 = computeObligationBand(in);
    ASSERT_TRUE(r_m16_w20.valid);
    EXPECT_DOUBLE_EQ(r_m16_w20.bid, 91.0); // raw=(90,111) 中心 100.5: (91,110) 使 b+a=201 精确贴 raw 中心且宽 19<=20
    EXPECT_DOUBLE_EQ(r_m16_w20.ask, 110.0);
    EXPECT_EQ(r_m16_w20.used_pt_ticks, 1);

    in.max_spread_ticks = 10; in.price_protection = false;
    auto r_off = computeObligationBand(in);
    ASSERT_TRUE(r_off.valid);
    EXPECT_EQ(r_off.used_pt_ticks, -1);
    EXPECT_DOUBLE_EQ(r_off.bid, 96.0); // raw=(90,111) 中心 100.5, w_max=10: (96,105) cerr=0 最优, 宽 9<=10
    EXPECT_DOUBLE_EQ(r_off.ask, 105.0);
    in.price_protection = true; in.protect_ticks = -1.0;
    auto r_sentinel = computeObligationBand(in);
    ASSERT_TRUE(r_sentinel.valid);
    EXPECT_EQ(r_sentinel.used_pt_ticks, -1);

    in.protect_ticks = 1.0; in.best_bid = 100; in.best_ask = 100;
    EXPECT_FALSE(computeObligationBand(in).valid);
    in.best_bid = 0; in.best_ask = 101;
    EXPECT_FALSE(computeObligationBand(in).valid);
}

TEST(QuoteModeAndBand, FuzzMatchesIndependentBruteForcePtEffAndInvariants)
{
    auto bruteMinPt = [](const ObligationBandInput& f, bool& anyValid) -> long long {
        anyValid = false;
        const double t = f.tick_size;
        long long lo_t = std::max(1LL, static_cast<long long>(std::ceil(f.lower_limit / t - 1e-9)));
        long long hi_t = static_cast<long long>(std::floor(f.upper_limit / t + 1e-9));
        long long Bb = static_cast<long long>(std::floor(f.best_bid / t + 1e-9));
        long long Ba = static_cast<long long>(std::ceil(f.best_ask / t - 1e-9));
        long long B_hi = std::min(hi_t, Ba - 1);
        long long A_lo = std::max(lo_t, Bb + 1);
        long long w_max = static_cast<long long>(std::llround(f.max_spread_ticks));
        bool teenie = f.price_protection && f.protect_ticks >= 0.0;
        long long pt_base = teenie ? std::max(0LL, static_cast<long long>(std::llround(f.protect_ticks))) : 0;
        long long pt_cap = std::max(2LL, w_max / 4);
        if (teenie && pt_cap < pt_base) pt_cap = pt_base;

        auto feasible = [&](long long pt) -> bool {
            long long bcap = (pt >= 0) ? std::min(B_hi, Bb + pt) : B_hi;
            long long afloor = (pt >= 0) ? std::max(A_lo, Ba - pt) : A_lo;
            for (long long b = std::max(lo_t, afloor - w_max); b <= std::min(bcap, hi_t); ++b) {
                long long amin = std::max(afloor, b + 1);
                long long amax = std::min(hi_t, b + w_max);
                if (amin <= amax) return true;
            }
            return false;
        };
        if (!teenie) {
            anyValid = feasible(-1);
            return -1;
        }
        for (long long pt = pt_base; pt <= pt_cap; ++pt) {
            if (feasible(pt)) { anyValid = true; return pt; }
        }
        return -1;
    };

    uint64_t seed = 987654321ULL;
    auto nextRand = [&]() { seed = seed * 6364136223846793005ULL + 1442695040888963407ULL; return seed; };
    int valid_count = 0, invalid_count = 0;
    for (int it = 0; it < 8000; ++it) {
        ObligationBandInput f;
        f.tick_size = (it % 3 == 0) ? 0.5 : ((it % 3 == 1) ? 1.0 : 0.25);
        const long long Bb_ticks = 400 + static_cast<long long>(nextRand() % 200);
        const long long M_ticks = 1 + static_cast<long long>(nextRand() % 30);
        f.best_bid = Bb_ticks * f.tick_size;
        f.best_ask = (Bb_ticks + M_ticks) * f.tick_size;
        f.mid = f.best_bid + (f.best_ask - f.best_bid) * 0.5;
        f.upper_limit = f.best_ask + 60.0;
        f.lower_limit = std::max(1.0, f.best_bid - 60.0);
        f.max_spread_ticks = 2 + static_cast<long long>(nextRand() % 24);
        f.protect_ticks = (it % 7 == 0) ? -1.0 : static_cast<double>((it % 4));
        f.price_protection = (it % 5 != 0);
        f.raw_bid = f.best_bid + static_cast<long long>(nextRand() % 60) * f.tick_size - 30.0 * f.tick_size;
        f.raw_ask = f.best_ask + static_cast<long long>(nextRand() % 60) * f.tick_size - 30.0 * f.tick_size;

        const auto r = computeObligationBand(f);
        bool exp_valid = false;
        const long long exp_pt = bruteMinPt(f, exp_valid);
        ASSERT_EQ(r.valid, exp_valid) << "iter=" << it;
        if (r.valid) {
            ++valid_count;
            const double spread_t = (r.ask - r.bid) / f.tick_size;
            ASSERT_LT(r.bid, r.ask);
            ASSERT_GE(spread_t, 1.0 - 1e-6);
            ASSERT_LE(spread_t, f.max_spread_ticks + 1e-5);
            ASSERT_LE(r.bid, f.best_ask - f.tick_size + 1e-6);
            ASSERT_GE(r.ask, f.best_bid + f.tick_size - 1e-6);
            if (f.price_protection && f.protect_ticks >= 0.0) {
                ASSERT_EQ(r.used_pt_ticks, exp_pt);
                ASSERT_GE(r.used_pt_ticks, static_cast<long long>(std::llround(f.protect_ticks)));
                ASSERT_LE(r.bid, f.best_bid + r.used_pt_ticks * f.tick_size + 1e-6);
                ASSERT_GE(r.ask, f.best_ask - r.used_pt_ticks * f.tick_size - 1e-6);
            } else {
                EXPECT_EQ(r.used_pt_ticks, -1);
            }
        } else {
            ++invalid_count;
            EXPECT_FALSE(exp_valid);
        }
    }
    EXPECT_GT(valid_count, 3000);
    EXPECT_GT(invalid_count, 100);
}

TEST(BilateralStatsV2, MonotonicAccrualFlushKeepsCumulativeAndRiskSeparated)
{
    WTSSessionInfo* sess = WTSSessionInfo::create("QM_SESS", "QM_SESS", 0);
    ASSERT_NE(sess, nullptr);
    sess->addTradingSection(900, 930); // 30 min = 1800s

    BilateralStatsConfig bcfg;
    bcfg.min_valid_qty = 5.0;
    bcfg.bilateral_stats_max_spread_ticks = 10.0;
    BilateralQuoteStats stats;
    stats.setConfig(bcfg);
    ASSERT_TRUE(stats.setSessionInfo(sess, "SHFE.test"));

    ValidQuoteSnapshot good;
    good.has_valid_bid = true; good.has_valid_ask = true;
    good.weighted_bid_price = 99.0; good.weighted_ask_price = 101.0;
    good.best_bid_price = 99.0; good.best_ask_price = 101.0;
    good.tick_size = 1.0;

    ValidQuoteSnapshot bad = good;
    bad.has_valid_bid = false; bad.weighted_bid_price = 0.0;

    stats.update(good, 900, 0, false);
    stats.update(good, 900, 10, false); // +10s 双边
    stats.update(good, 900, 10, false); // 同秒重复不双计不丢时长
    EXPECT_EQ(stats.getResult().total_bilateral_time_sec, 10u);

    const std::string secLine = stats.flushSection(900, 10);
    EXPECT_NE(secLine.find("el=10 "), std::string::npos) << secLine;
    EXPECT_NE(secLine.find("cov=1.000000"), std::string::npos) << secLine;
    // flush 后全 session 分子不归零, 双边状态连续
    EXPECT_EQ(stats.getResult().total_bilateral_time_sec, 10u) << "flush 清零分子导致 ratio 重置的旧 bug 已修复";

    stats.update(bad, 900, 20, false); // t=20: 上一状态(双边)再计 10s -> 20s; 本拍转为非双边, inv+1
    stats.update(bad, 900, 40, true);  // t=40: 上一非豁免非双边段不计分子; 本拍进风控豁免(不增 inv)
    stats.update(bad, 901, 0, true);   // t=60: 风控豁免段累计 20s
    stats.update(good, 901, 10, false); // t=70: 再累计 10s 风控 -> 共 30s; 本拍恢复双边
    stats.update(good, 901, 20, false);// t=80: 上一拍(70->80 本拍前状态为双边)累加 10s 双边 -> 总双边 30s

    const auto r = stats.getResult();
    EXPECT_EQ(r.total_bilateral_time_sec, 30u);
    EXPECT_DOUBLE_EQ(r.bilateral_ratio, 30.0 / 1800.0);
    EXPECT_EQ(stats.getRiskPauseTimeSec(), 30u) << "t=40->60 (20s) + t=60->70 (10s) 风控豁免段累计应为 30s";

    uint64_t el = 0;
    double cov = -1;
    std::vector<uint64_t> inv5;
    ASSERT_TRUE(parseLiveElCovInv(stats.formatLiveString(901, 30), el, cov, inv5));
    uint64_t inv_sum = 0;
    for (uint64_t x : inv5) inv_sum += x;
    EXPECT_EQ(inv_sum, 1u) << "只有 t=20 那一次非豁免不合格样本计入 inv; 风控豁免段的不合格快照绝不污染 inv";
    EXPECT_LE(cov, 1.0 + 1e-12) << "cov 永不超 1";

    sess->release();
}

TEST(SelfTradeCalibratorPureToxicity, RecordFillRecordsHistoryAndKeepsPerCodeTickWithoutRetreat)
{
    SelfTradeCalibrator cal;
    SelfTradeCalibratorConfig cfg = cal.getConfig();
    cfg.tick_size = 1.0;
    cfg.toxicity_window_ms = 5000;
    cal.setConfig(cfg);
    cal.setContractTickSize("SHFE.rb2612", 1.0);
    EXPECT_DOUBLE_EQ(cal.getContractTickSize("SHFE.rb2612"), 1.0);

    // v2.0: recordFill 纯 7 参 (无掩码参) — 所有方向成交都进 fill_history 供毒性校准, 不触碰退锚
    cal.recordFill("SHFE.rb2612", 100.0, 2.0, true, 100.0, 2.0, 10000ULL);
    cal.recordFill("SHFE.rb2612", 101.0, 1.0, false, 101.0, 2.0, 10100ULL);
    cal.onTick("SHFE.rb2612", 102.0, 10800ULL);
    EXPECT_GE(cal.getSampleCount("SHFE.rb2612"), 1u);
}

TEST(B1ObligationKernel, InnerClampFullLotsHysteresisRiskStopBPlusAndHotParam)
{
    UnifiedOrderTracker tracker;
    UnifiedTrackerConfig tc;
    tc.max_age_ms = 600000;
    tracker.setConfig(tc);

    FutuQuoter q;
    auto cfg = baseModeCfg(QuoteMode::B1);
    cfg.base_qty = 10.0;
    cfg.min_valid_qty = 8.0;
    cfg.obligation_min_qty = 8.0;
    cfg.max_price_deviation = 4.0; // 故意设小: 证明 B1 超 maxPriceDeviation 也不清手数而是内钳
    q.init(cfg);
    q.setOrderTracker(&tracker);
    ModesMockCtx ctx;

    // 深退 l0_bid=80 (离 mid 20t), strategy.long_delta_util=0.8 -> B1 仍满 10 手内钳挂双边
    auto r1 = makeReq(100000ULL, 100.0, 80.0, 103.0, 99.0, 101.0);
    r1.strategy.long_delta_util = 0.8;
    EXPECT_EQ(q.refreshQuotes(&ctx, r1), 2u);
    ASSERT_EQ(ctx.buy_qtys.size(), 1u);
    ASSERT_EQ(ctx.sell_qtys.size(), 1u);
    EXPECT_DOUBLE_EQ(ctx.buy_qtys[0], 10.0);
    EXPECT_DOUBLE_EQ(ctx.sell_qtys[0], 10.0);
    const double b0 = ctx.buy_prices[0], a0 = ctx.sell_prices[0];
    ASSERT_LT(b0, a0);
    EXPECT_LE((a0 - b0) / 1.0, 10.0 + 1e-6) << "B1 新发全宽 <= 考核上限 W_max=10 (不硬压到窄目标 6)";
    EXPECT_LE(b0, 99.0 + 1.0 + 1e-6) << "严格执行 teenie 买侧上限 best_bid + pt_eff(1) = 100";
    EXPECT_GE(a0, 101.0 - 1.0 - 1e-6) << "严格执行 teenie 卖侧下限 best_ask - pt_eff(1) = 100";

    // 双阈值滞回: 盘口小漂移 1 跳仍在保有裕度内 -> 不撤不重挂!
    const int buy0 = ctx.buy_calls, sell0 = ctx.sell_calls, cancel0 = ctx.cancel_calls;
    EXPECT_EQ(q.refreshQuotes(&ctx, makeReq(100010ULL, 99.8, 79.8, 102.8, 98.8, 100.8)), 0u);
    EXPECT_EQ(ctx.buy_calls, buy0) << "滞回窗口内不得因理想点微动撤旧重挂";
    EXPECT_EQ(ctx.sell_calls, sell0);
    EXPECT_EQ(ctx.cancel_calls, cancel0);

    // 行情大幅跑动: l0 跳到 120 附近, 当前内钳目标带中心上移超漂移裕度 -> 触发撤旧重挂, 但仍满手数内钳
    auto r_drift = makeReq(100020ULL, 120.0, 119.0, 121.0, 119.0, 121.0);
    q.refreshQuotes(&ctx, r_drift);
    EXPECT_GT(ctx.cancel_calls, cancel0) << "陈旧报价偏离目标带后应撤旧重挂";

    // B+ 撤成前槽位未空, 不得叠挂新单
    const int buy_after_cancel = ctx.buy_calls;
    q.refreshQuotes(&ctx, makeReq(100030ULL, 120.0, 119.0, 121.0, 119.0, 121.0));
    EXPECT_EQ(ctx.buy_calls, buy_after_cancel) << "撤单未确认前 B+ 槽位非空, 禁止叠挂新买";

    // 模拟所有已撤买腿/卖腿终态回报到达 -> 槽位释放后再挂
    for (uint32_t lid : ctx.cancel_ids)
        q.onOrder(lid, true, 0.0, 0, 0);
    q.refreshQuotes(&ctx, makeReq(100040ULL, 120.0, 119.0, 121.0, 119.0, 121.0));
    EXPECT_GT(ctx.buy_calls, buy_after_cancel) << "撤成回报清槽后恢复正常补挂";

    // 热参 base_qty 实时生效: 清槽后热改 base_qty=13, 下次挂出 13 手 (而非构造快照 10)
    const auto ids_now = tracker.getOrderIdsForContract(cfg.code);
    for (uint32_t id : ids_now)
        q.onOrder(id, true, 0.0, 0, 0);
    q.updateQuotingParams(2.0, 13.0);
    q.refreshQuotes(&ctx, makeReq(100060ULL, 120.0, 119.0, 121.0, 119.0, 121.0));
    ASSERT_FALSE(ctx.buy_qtys.empty());
    EXPECT_DOUBLE_EQ(ctx.buy_qtys.back(), 13.0) << "B1 必须运行时读 _cfg.base_qty 响应热参";

    // 保守风控甲: allow_bid=false 触发风险抑制, 不强行内钳满挂新买
    const int buy_before_risk = ctx.buy_calls;
    auto rr = makeReq(100070ULL, 120.0, 119.0, 121.0, 119.0, 121.0);
    rr.allow_bid = false;
    q.refreshQuotes(&ctx, rr);
    EXPECT_EQ(ctx.buy_calls, buy_before_risk);
}

TEST(B2FreeSingleKernel, SameBaseQtyAsB1SingleLegAllowedAndNoWMaxPairCap)
{
    // A) B2 与 B1 同手数 (满 base_qty, 不受 util 衰减/层乘数影响), 且允许全宽 > W_max
    {
        UnifiedOrderTracker tracker;
        FutuQuoter q;
        auto cfg = baseModeCfg(QuoteMode::B2);
        cfg.base_qty = 4.0;
        cfg.min_valid_qty = 1.0;
        cfg.obligation_min_qty = 1.0;
        cfg.price_protection = false;
        q.init(cfg);
        q.setOrderTracker(&tracker);
        ModesMockCtx ctx;

        auto r = makeReq(100000ULL, 100.0, 90.0, 110.0, 99.0, 101.0); // l0 全宽 20t > W_max=10
        r.strategy.long_delta_util = 0.95; // 故意设高 util: v2.0 B2 手数不随 util 衰减
        EXPECT_EQ(q.refreshQuotes(&ctx, r), 2u);
        ASSERT_EQ(ctx.buy_qtys.size(), 1u) << "B2 不再挂多层梯子";
        ASSERT_EQ(ctx.sell_qtys.size(), 1u);
        EXPECT_DOUBLE_EQ(ctx.buy_qtys[0], 4.0);
        EXPECT_DOUBLE_EQ(ctx.sell_qtys[0], 4.0);
        EXPECT_GT((ctx.sell_prices[0] - ctx.buy_prices[0]) / cfg.tick_size, cfg.obligation_max_spread_ticks)
            << "B2 无 W_max 成对联考, 允许价差大于 W_max";

        // B1 对照: 同一组宽 raw 配窄 W_max 时 B1 必须装入 <= W_max
        UnifiedOrderTracker bt;
        FutuQuoter b1q;
        auto b1cfg = cfg; b1cfg.quote_mode = QuoteMode::B1; b1cfg.obligation_max_spread_ticks = 10.0;
        b1q.init(b1cfg); b1q.setOrderTracker(&bt);
        ModesMockCtx bctx;
        EXPECT_EQ(b1q.refreshQuotes(&bctx, r), 2u);
        ASSERT_EQ(bctx.buy_qtys.size(), 1u);
        ASSERT_LE((bctx.sell_prices[0] - bctx.buy_prices[0]) / cfg.tick_size, 10.0 + 1e-6);
    }

    // B) B2 单腿区间因 retreat 冲突为空时: 只停卖腿, 买腿照常挂出 (与 B1 双停不同)
    {
        UnifiedOrderTracker tracker;
        FutuQuoter q;
        auto cfg = baseModeCfg(QuoteMode::B2);
        cfg.base_qty = 4.0;
        cfg.min_valid_qty = 1.0;
        cfg.obligation_min_qty = 1.0;
        cfg.price_protection = false;
        q.init(cfg);
        q.setOrderTracker(&tracker);
        ModesMockCtx ctx;

        ASSERT_EQ(q.refreshQuotes(&ctx, makeReq(100000ULL, 100.0, 99.0, 101.0, 99.0, 101.0)), 2u);
        uint32_t ask_lid = 0;
        for (uint32_t id : tracker.getMMSellOrderIds(cfg.code)) {
            UnifiedOrderInfo oi;
            if (tracker.getOrderInfoCopy(id, oi) && !oi.isPendingCancel()) ask_lid = id;
        }
        ASSERT_NE(ask_lid, 0u);

        // 退幅 30 跳且 upper_limit=130: 卖价 ~101 + 30 = 131 > 涨停上界 130 -> 卖腿合法区间为空, 买腿区间正常
        q.setMainRetreatParams(30.0, 5000);
        q.onTrade(ask_lid, 1.0, ctx.sell_prices.back(), 1000, 0);
        std::vector<uint32_t> uniq = ctx.cancel_ids;
        std::sort(uniq.begin(), uniq.end()); uniq.erase(std::unique(uniq.begin(), uniq.end()), uniq.end());
        for (uint32_t id : uniq)
            q.onOrder(id, true, 0.0, 1000, 0);

        const int buys_before = ctx.buy_calls, sells_before = ctx.sell_calls;
        auto r2 = makeReq(100100ULL, 100.0, 99.0, 101.0, 99.0, 101.0);
        r2.upper_limit = 130.0; r2.lower_limit = 70.0;
        q.refreshQuotes(&ctx, r2);
        EXPECT_EQ(ctx.buy_calls, buys_before + 1) << "B2 买腿独立合规 -> 买腿挂出";
        EXPECT_EQ(ctx.sell_calls, sells_before) << "B2 卖腿 retreat 区间越界 -> 只停卖腿, 不拖累买腿";
        EXPECT_DOUBLE_EQ(ctx.buy_qtys.back(), 4.0) << "B2 单腿手数仍等于 B1 同源 q_ob";
    }
}

TEST(NativeQuoteModeAKernel, PairLifecycleHysteresisCancelConfirmAndOneLegTerminal)
{
    FutuQuoter q;
    auto cfg = baseModeCfg(QuoteMode::A);
    cfg.base_qty = 6.0;
    cfg.min_valid_qty = 5.0;
    cfg.obligation_min_qty = 5.0;
    cfg.quote_min_interval_ms = 200;
    cfg.quote_cancel_retry_ms = 500;
    q.init(cfg);
    // 故意不挂 UnifiedOrderTracker: 证明模式 A 报价对不依赖普通 MM tracker 池也能完整生命周期闭环
    ModesMockCtx ctx;

    // 1) 首次挂原生报价对: 走 stra_quote 不走 stra_buy/stra_sell, 双腿等量 6 手
    EXPECT_EQ(q.refreshQuotes(&ctx, makeReq(1000000ULL, 100.0, 99.0, 101.0, 99.0, 101.0)), 2u);
    ASSERT_EQ(ctx.placed_quote_pairs.size(), 1u);
    EXPECT_EQ(ctx.buy_calls, 0);
    EXPECT_EQ(ctx.sell_calls, 0);
    ASSERT_EQ(ctx.quote_bid_qtys.size(), 1u);
    EXPECT_DOUBLE_EQ(ctx.quote_bid_qtys[0], 6.0);
    EXPECT_DOUBLE_EQ(ctx.quote_ask_qtys[0], 6.0);
    const uint32_t b1 = ctx.placed_quote_pairs[0].first, a1 = ctx.placed_quote_pairs[0].second;
    EXPECT_TRUE(q.isMyOrder(b1));
    EXPECT_TRUE(q.isMyOrder(a1));

    // 2) 滞回保有: 盘口微动, 不撤不发新对
    EXPECT_EQ(q.refreshQuotes(&ctx, makeReq(1000010ULL, 100.5, 99.5, 101.5, 99.5, 101.5)), 0u);
    EXPECT_EQ(ctx.quote_calls, 1);
    EXPECT_EQ(ctx.cancel_quote_calls, 0);

    // 3) 行情大幅跳动 mid=130: 触发整对撤 (传买腿 ID 撤整对), 撤成前绝不发新对
    q.refreshQuotes(&ctx, makeReq(1000030ULL, 130.0, 129.0, 131.0, 129.0, 131.0));
    EXPECT_EQ(ctx.cancel_quote_calls, 1u);
    EXPECT_EQ(ctx.cancel_quote_ids.back(), b1) << "按 stra_cancel_quote 契约传买腿 localid 整对撤";
    EXPECT_EQ(ctx.quote_calls, 1u);

    // 4) 未确认终态且未超 retry 间隔 -> 不重发撤也不挂新; 超 retry 间隔但仍未撤成 -> 重试撤仍不挂新
    q.refreshQuotes(&ctx, makeReq(1000100ULL, 130.0, 129.0, 131.0, 129.0, 131.0));
    EXPECT_EQ(ctx.cancel_quote_calls, 1u) << "retry_ms=500 内合并撤单请求";
    q.refreshQuotes(&ctx, makeReq(1000600ULL, 130.0, 129.0, 131.0, 129.0, 131.0));
    EXPECT_EQ(ctx.cancel_quote_calls, 2u) << "超 retry_ms 未撤成自动节流重试撤";
    EXPECT_EQ(ctx.quote_calls, 1u) << "撤成确认前绝不叠挂新报价对";

    // 5) 买腿撤成但卖腿未回报 -> 仍处 CANCEL_PENDING 不挂新; 卖腿也撤成才回 IDLE 挂新对
    q.onOrder(b1, true, 0.0, 0, 0);
    EXPECT_EQ(q.refreshQuotes(&ctx, makeReq(1001200ULL, 130.0, 129.0, 131.0, 129.0, 131.0)), 0u);
    EXPECT_EQ(ctx.quote_calls, 1u) << "仅一腿终态确认前不得发新报价对";
    q.onOrder(a1, true, 0.0, 0, 0);
    EXPECT_EQ(q.refreshQuotes(&ctx, makeReq(1001300ULL, 130.0, 129.0, 131.0, 129.0, 131.0)), 2u);
    ASSERT_EQ(ctx.placed_quote_pairs.size(), 2u);
    const uint32_t b2 = ctx.placed_quote_pairs[1].first, a2 = ctx.placed_quote_pairs[1].second;
    EXPECT_GT(ctx.quote_bid_prices.back(), 120.0) << "新对挂在新行情 130 附近而非陈旧 100";
    EXPECT_LT(ctx.quote_bid_prices.back(), ctx.quote_ask_prices.back());

    // 6) WORKING 中买腿单独全成/终态而卖腿仍在场 -> onOrder 内立即撤剩余整对 (防单边裸腿)
    const int cq_before = ctx.cancel_quote_calls;
    q.onOrder(b2, false, 0.0, 0, 0); // 买腿 leftQty=0 全成终态 (非撤单 isCanceled=false)
    EXPECT_GT(ctx.cancel_quote_calls, cq_before) << "一腿全成而另一腿在场须立即撤剩余腿所在整对";
    // 撤成后(期间多次小间隔调用也不立即叠挂)
    q.onOrder(a2, true, 0.0, 0, 0);
    EXPECT_EQ(q.refreshQuotes(&ctx, makeReq(1001310ULL, 130.0, 129.0, 131.0, 129.0, 131.0)), 0u);
}

TEST(ScoutPlugin, IndependentDepthFastCancelBudgetSelfTradeAndDefaultNoEscalate)
{
    // 场景 A: 预算超限时 scout 不发但主义务照发
    {
        UnifiedOrderTracker tracker;
        FutuQuoter q;
        auto cfg = baseModeCfg(QuoteMode::B1);
        cfg.scout_enabled = true;
        cfg.scout_qty = 2.0;
        cfg.scout_offset_ticks = 0.0; // scout 贴盘口最优价探测, 不与主義务价重叠
        cfg.scout_cancel_budget_ratio = 0.5;
        q.init(cfg);
        q.setOrderTracker(&tracker);
        double fake_usage = 0.9; // > 0.5 预算
        q.setCancelWindowUsageFn([&]() { return fake_usage; });
        ModesMockCtx ctx;

        q.refreshQuotes(&ctx, makeReq(100000ULL, 100.0, 97.0, 103.0, 99.0, 101.0));
        // 主義务每边 10 手照挂; scout 因预算超限不新发 -> 买/卖各只有 1 笔 (10 手主单), 无 2 手 scout 单
        ASSERT_EQ(ctx.buy_qtys.size(), 1u);
        ASSERT_EQ(ctx.sell_qtys.size(), 1u);
        EXPECT_DOUBLE_EQ(ctx.buy_qtys[0], 10.0);
        EXPECT_DOUBLE_EQ(ctx.sell_qtys[0], 10.0);
        EXPECT_EQ(ctx.cancel_calls, 0) << "预算节流只拦新发 scout, 绝不延迟撤单";

        // 预算回落后 -> scout 正常挂入 (2 手小手数), 且 B1 主義务统计不被 scout 价格污染
        fake_usage = 0.0;
        q.refreshQuotes(&ctx, makeReq(100500ULL, 100.0, 97.0, 103.0, 99.0, 101.0));
        bool saw_scout_buy = false, saw_scout_sell = false;
        uint32_t scout_bid_lid = 0, scout_ask_lid = 0;
        for (size_t i = 0; i < ctx.buy_qtys.size(); ++i)
            if (ctx.buy_qtys[i] == 2.0) saw_scout_buy = true;
        for (size_t i = 0; i < ctx.sell_qtys.size(); ++i)
            if (ctx.sell_qtys[i] == 2.0) saw_scout_sell = true;
        EXPECT_TRUE(saw_scout_buy);
        EXPECT_TRUE(saw_scout_sell);

        // 从 tracker 找出 scout 单 (level_index == 200)
        for (uint32_t id : tracker.getOrderIdsForContract(cfg.code)) {
            UnifiedOrderInfo oi;
            if (tracker.getOrderInfoCopy(id, oi) && oi.level_index == 200u) {
                if (oi.isBid()) scout_bid_lid = id;
                else scout_ask_lid = id;
                EXPECT_DOUBLE_EQ(oi.qty, 2.0);
            }
        }
        ASSERT_NE(scout_bid_lid, 0u);
        ASSERT_NE(scout_ask_lid, 0u);

        const ValidQuoteSnapshot snap = q.getValidQuoteSnapshot();
        ASSERT_TRUE(snap.has_valid_bid && snap.has_valid_ask);
        // scout 买价高于主义务买价, 若混入加权会拉高 weighted_bid_price; B1 只取主義务价 -> 等于主義务 L 价
        double main_bid_order_px = 0.0, main_ask_order_px = 0.0, scout_bid_order_px = 0.0;
        for (uint32_t id : tracker.getOrderIdsForContract(cfg.code)) {
            UnifiedOrderInfo oi;
            if (!tracker.getOrderInfoCopy(id, oi) || oi.isPendingCancel())
                continue;
            if (oi.level_index == 200u) {
                if (oi.isBid()) scout_bid_order_px = oi.price;
            } else {
                if (oi.isBid()) main_bid_order_px = oi.price;
                else main_ask_order_px = oi.price;
            }
        }
        ASSERT_GT(main_bid_order_px, 0.0);
        ASSERT_GT(main_ask_order_px, main_bid_order_px);
        EXPECT_GT(scout_bid_order_px, main_bid_order_px) << "scout 挂在主義务买价更靠前的位置探测";
        EXPECT_LT(scout_bid_order_px, main_ask_order_px) << "scout 价格严格夹在主義务买卖内部防自成交";
        EXPECT_DOUBLE_EQ(snap.weighted_bid_price, main_bid_order_px) << "B1 统计只含主義务价, 不含 scout 价";

        // scout 快撤不受预算与间隔延迟: 即便预算爆表(0.99)且距上次挂入仅 30ms (<100ms), 盘口下跌 5t 仍立即撤 scout
        fake_usage = 0.99;
        ctx.cancel_ids.clear();
        q.refreshQuotes(&ctx, makeReq(100530ULL, 95.0, 94.0, 96.0, 94.0, 96.0));
        bool scout_canceled = false;
        for (uint32_t cid : ctx.cancel_ids)
            if (cid == scout_bid_lid || cid == scout_ask_lid) scout_canceled = true;
        EXPECT_TRUE(scout_canceled) << "盘口逆向移动超阈值时 scout 快撤绝不被预算/间隔卡住";
    }
}

TEST(ScoutPlugin, ScoutFillForceCancelsMainPairEvenWhenEscalateConfigFalse)
{
    UnifiedOrderTracker tracker;
    FutuQuoter q;
    auto cfg = baseModeCfg(QuoteMode::B1);
    cfg.scout_enabled = true;
    cfg.scout_qty = 1.0;
    cfg.scout_offset_ticks = 0.0;
    q.init(cfg);
    q.setOrderTracker(&tracker);
    q.setCancelWindowUsageFn([]() { return 0.0; });
    ModesMockCtx ctx;

    q.refreshQuotes(&ctx, makeReq(100000ULL, 100.0, 97.0, 103.0, 99.0, 101.0));
    uint32_t scout_buy_id = 0, scout_sell_id = 0, main_bid_id = 0, main_ask_id = 0;
    for (uint32_t id : tracker.getOrderIdsForContract(cfg.code)) {
        UnifiedOrderInfo oi;
        if (!tracker.getOrderInfoCopy(id, oi))
            continue;
        if (oi.level_index == 200u) {
            if (oi.isBid()) scout_buy_id = id; else scout_sell_id = id;
        } else {
            if (oi.isBid()) main_bid_id = id; else main_ask_id = id;
        }
    }
    ASSERT_NE(scout_buy_id, 0u);
    ASSERT_NE(scout_sell_id, 0u);
    ASSERT_NE(main_bid_id, 0u);
    ASSERT_NE(main_ask_id, 0u);

    ctx.cancel_ids.clear();
    const int buy_c0 = ctx.buy_calls, sell_c0 = ctx.sell_calls;
    EXPECT_TRUE(q.onTrade(scout_buy_id, 1.0, 100.0, 1000, 0)) << "v2.1: scout 成交由统一 onTrade 一次查表识别并处理";

    auto has_cancel = [&](uint32_t id) {
        return std::find(ctx.cancel_ids.begin(), ctx.cancel_ids.end(), id) != ctx.cancel_ids.end();
    };
    EXPECT_TRUE(has_cancel(scout_sell_id)) << "快撤全部剩余 scout";
    EXPECT_TRUE(has_cancel(main_bid_id)) << "v2.0/v2.1 契约: scout 成交必须连带撤掉主做市报单 (买腿)";
    EXPECT_TRUE(has_cancel(main_ask_id)) << "v2.0/v2.1 契约: scout 成交必须连带撤掉主做市报单 (卖腿)";
    EXPECT_EQ(ctx.buy_calls, buy_c0);
    EXPECT_EQ(ctx.sell_calls, sell_c0) << "成交回报线程绝不重挂主报价, 留待下一 tick processQuoting";

    ctx.cancel_ids.clear();
    EXPECT_FALSE(q.onTrade(424242u, 1.0, 100.0, 1000, 0)) << "非本 quoter 陌生 localid 返回 false 且不动作";
    EXPECT_TRUE(ctx.cancel_ids.empty());
}

TEST(RiskMonitorPureRead, CancelWindowUsageRatioHasNoSideEffectsOnWindow)
{
    FutuRiskMonitor rm;
    RateLimits rl = rm.getRateLimits();
    rl.max_cancels_per_sec = 10;
    rl.max_orders_per_sec = 100;
    rl.max_trades_per_sec = 100;
    rm.setRateLimits(rl);

    for (int i = 0; i < 4; ++i)
        rm.recordCancelRequest();
    const double u1 = rm.getCancelWindowUsageRatio();
    EXPECT_NEAR(u1, 0.4, 1e-6);
    for (int i = 0; i < 20; ++i)
        EXPECT_NEAR(rm.getCancelWindowUsageRatio(), u1, 1e-6) << "纯读查询不得修改窗口/剪窗导致计数变化";

    // max_cancels_per_sec = 0 (不限频) -> 返回 0
    rl.max_cancels_per_sec = 0;
    rm.setRateLimits(rl);
    EXPECT_DOUBLE_EQ(rm.getCancelWindowUsageRatio(), 0.0);
}


TEST(B1FillRetreatKernel, PartialFillCancelsWholePairEvenWhenRemainingDepthStillMeetsMin)
{
    UnifiedOrderTracker tracker;
    UnifiedTrackerConfig tc;
    tc.max_age_ms = 600000;
    tracker.setConfig(tc);

    FutuQuoter q;
    auto cfg = baseModeCfg(QuoteMode::B1);
    cfg.base_qty = 6.0;
    cfg.min_valid_qty = 5.0; // 剩余 5 手仍满足深度阈值: 验证是"成交即撤"而不是"掉深度才撤"
    cfg.obligation_min_qty = 5.0;
    q.init(cfg);
    q.setOrderTracker(&tracker);
    ModesMockCtx ctx;

    EXPECT_EQ(q.refreshQuotes(&ctx, makeReq(100000ULL, 100.0, 99.0, 101.0, 99.0, 101.0)), 2u);
    ASSERT_EQ(ctx.buy_qtys.size(), 1u);
    ASSERT_EQ(ctx.sell_qtys.size(), 1u);

    uint32_t bid_lid = 0, ask_lid = 0;
    for (uint32_t id : tracker.getOrderIdsForContract(cfg.code)) {
        UnifiedOrderInfo oi;
        if (tracker.getOrderInfoCopy(id, oi)) {
            if (oi.isBid()) bid_lid = id; else ask_lid = id;
        }
    }
    ASSERT_NE(bid_lid, 0u);
    ASSERT_NE(ask_lid, 0u);

    q.onTrade(bid_lid, 1.0, ctx.buy_prices[0], 1000, 0);
    bool canceled_bid = false, canceled_ask = false;
    for (uint32_t cid : ctx.cancel_ids) {
        if (cid == bid_lid) canceled_bid = true;
        if (cid == ask_lid) canceled_ask = true;
    }
    EXPECT_TRUE(canceled_bid);
    EXPECT_TRUE(canceled_ask) << "拍板规则: 部分成交整对撤, 兄弟腿剩余单也立即撤";

    const int buy_after_cancel = ctx.buy_calls, sell_after_cancel = ctx.sell_calls;
    EXPECT_EQ(q.refreshQuotes(&ctx, makeReq(100020ULL, 100.0, 99.0, 101.0, 99.0, 101.0)), 0u);
    EXPECT_EQ(ctx.buy_calls, buy_after_cancel);
    EXPECT_EQ(ctx.sell_calls, sell_after_cancel);

    q.onOrder(bid_lid, true, 0.0, 1000, 0);
    q.onOrder(ask_lid, true, 0.0, 1000, 0);

    auto r_new = makeReq(100100ULL, 100.2, 99.2, 101.2, 99.2, 101.2);
    r_new.strategy.long_delta_util = 0.7;
    r_new.strategy.short_delta_util = 0.0;
    q.refreshQuotes(&ctx, r_new);
    ASSERT_GT(ctx.buy_calls, buy_after_cancel);
    ASSERT_GT(ctx.sell_calls, sell_after_cancel);
    EXPECT_DOUBLE_EQ(ctx.buy_qtys.back(), 6.0);
    EXPECT_DOUBLE_EQ(ctx.sell_qtys.back(), 6.0);
}

TEST(B1FillRetreatKernel, ScoutFillEscalatesMainWithoutWritingMainRetreatAnchor)
{
    UnifiedOrderTracker tracker;
    FutuQuoter q;
    auto cfg = baseModeCfg(QuoteMode::B1);
    cfg.scout_enabled = true;
    cfg.scout_qty = 1.0;
    cfg.scout_offset_ticks = 0.0;
    q.init(cfg);
    q.setOrderTracker(&tracker);
    q.setMainRetreatParams(2.0, 5000); // 若误写主锚, 96.0 scout 成交价会得出买上限 94.0
    q.setCancelWindowUsageFn([]() { return 0.0; });
    ModesMockCtx ctx;

    q.refreshQuotes(&ctx, makeReq(100000ULL, 100.0, 97.0, 103.0, 99.0, 101.0));
    uint32_t scout_lid = 0, main_bid_lid = 0;
    for (uint32_t id : tracker.getOrderIdsForContract(cfg.code)) {
        UnifiedOrderInfo oi;
        if (!tracker.getOrderInfoCopy(id, oi)) continue;
        if (oi.level_index == 200u && oi.isBid()) scout_lid = id;
        if (oi.level_index != 200u && oi.isBid()) main_bid_lid = id;
    }
    ASSERT_NE(scout_lid, 0u);
    ASSERT_NE(main_bid_lid, 0u);
    ctx.cancel_ids.clear();

    EXPECT_TRUE(q.onTrade(scout_lid, 1.0, 96.0, 1000, 0));
    EXPECT_TRUE(std::find(ctx.cancel_ids.begin(), ctx.cancel_ids.end(), main_bid_lid) != ctx.cancel_ids.end())
        << "v2.1 统一 onTrade 内 scout 成交强制连带撤主義务对";

    // 撤成清槽后下一拍重算: 主买价不受 scout 成交价 retreat 上限 (97.0) 约束
    const uint32_t max_lid = ctx.next_localid;
    for (uint32_t lid = 5000; lid < max_lid; ++lid)
        q.onOrder(lid, true, 0.0, 1000, 0);
    ctx.cancel_ids.clear();
    q.refreshQuotes(&ctx, makeReq(100100ULL, 100.0, 97.0, 103.0, 99.0, 101.0));

    double main_bid_after = 0.0;
    for (uint32_t id : tracker.getMMBuyOrderIds(cfg.code)) {
        UnifiedOrderInfo oi;
        if (tracker.getOrderInfoCopy(id, oi) && oi.level_index != 200u && !oi.isPendingCancel())
            main_bid_after = oi.price;
    }
    ASSERT_GT(main_bid_after, 0.0);
    EXPECT_GT(main_bid_after, 94.0 + 1e-6) << "scout 成交不写主 retreat 锚: 若误写 96-2=94 买上限主买价会被压到 94 (无锚价应为 97)";
}

TEST(B1WidthRiskKernel, WidthRiskSelectAKeepsCompliantRestingOrdersAndSendsNothingNew)
{
    UnifiedOrderTracker tracker;
    UnifiedTrackerConfig tc;
    tc.max_age_ms = 600000;
    tracker.setConfig(tc);

    FutuQuoter q;
    auto cfg = baseModeCfg(QuoteMode::B1);
    cfg.obligation_max_spread_ticks = 10.0;
    cfg.protect_ticks = 1.0;
    cfg.min_valid_qty = 5.0;
    q.init(cfg);
    q.setOrderTracker(&tracker);
    ModesMockCtx ctx;

    q.refreshQuotes(&ctx, makeReq(100000ULL, 100.0, 99.0, 101.0, 99.0, 101.0));
    ASSERT_EQ(ctx.buy_qtys.size(), 1u);
    ASSERT_EQ(ctx.sell_qtys.size(), 1u);

    const int buy0 = ctx.buy_calls, sell0 = ctx.sell_calls;
    ctx.cancel_ids.clear();
    EXPECT_EQ(q.refreshQuotes(&ctx, makeReq(100100ULL, 100.0, 85.0, 115.0, 85.0, 115.0)), 0u)
        << "宽度风控下绝不发出任何新报单";
    EXPECT_EQ(ctx.buy_calls, buy0);
    EXPECT_EQ(ctx.sell_calls, sell0);
    EXPECT_TRUE(ctx.cancel_ids.empty()) << "选 A: 宽度风控时不得撤掉场上存量报价单, 保留挂着";

    FutuQuoter q2;
    q2.init(cfg);
    q2.setOrderTracker(&tracker);
    ModesMockCtx ctx2;
    EXPECT_EQ(q2.refreshQuotes(&ctx2, makeReq(100000ULL, 100.0, 80.0, 120.0, 80.0, 120.0)), 0u);
    EXPECT_EQ(ctx2.buy_calls, 0);
    EXPECT_EQ(ctx2.sell_calls, 0);
}

TEST(NativeQuoteModeAKernel, PartialFillOnTradeImmediatelyCancelsWholePair)
{
    FutuQuoter q;
    auto cfg = baseModeCfg(QuoteMode::A);
    cfg.base_qty = 6.0;
    cfg.min_valid_qty = 5.0;
    cfg.quote_min_interval_ms = 100;
    q.init(cfg);
    ModesMockCtx ctx;

    EXPECT_EQ(q.refreshQuotes(&ctx, makeReq(1000000ULL, 100.0, 99.0, 101.0, 99.0, 101.0)), 2u);
    ASSERT_EQ(ctx.placed_quote_pairs.size(), 1u);
    const uint32_t b1 = ctx.placed_quote_pairs[0].first, a1 = ctx.placed_quote_pairs[0].second;

    q.onTrade(b1, 1.0, 99.0, 1000, 0);
    EXPECT_EQ(ctx.cancel_quote_calls, 1u) << "模式 A 部分成交也立即整对撤剩余防逆向";
    EXPECT_EQ(ctx.cancel_quote_ids.back(), b1);

    EXPECT_EQ(q.refreshQuotes(&ctx, makeReq(1002000ULL, 100.0, 99.0, 101.0, 99.0, 101.0)), 0u);
    EXPECT_EQ(ctx.quote_calls, 1);
    q.onOrder(b1, true, 0.0, 0, 0);
    q.onOrder(a1, true, 0.0, 0, 0);
    EXPECT_EQ(q.refreshQuotes(&ctx, makeReq(1003000ULL, 100.0, 99.0, 101.0, 99.0, 101.0)), 2u);
    EXPECT_EQ(ctx.quote_calls, 2);
}

namespace
{
ObligationBandInput makeCleanBandIn(double t = 1.0, long long w_max = 10, double pt = 1.0)
{
    ObligationBandInput in;
    in.tick_size = t;
    in.mid = 500 * t;
    in.best_bid = 499 * t;
    in.best_ask = 501 * t;
    in.upper_limit = 600 * t;
    in.lower_limit = 400 * t;
    in.max_spread_ticks = static_cast<double>(w_max);
    in.protect_ticks = pt;
    in.price_protection = (pt >= 0.0);
    in.raw_bid = 498 * t;
    in.raw_ask = 502 * t;
    return in;
}
} // namespace

TEST(ObligationBandRetreatHard, FuzzExactMatchBruteForceValidPtAndOptimalPlacement)
{
    auto floorT = [](double p, double t) -> long long { return static_cast<long long>(std::floor(p / t + 1e-9)); };
    auto ceilT = [](double p, double t) -> long long { return static_cast<long long>(std::ceil(p / t - 1e-9)); };
    auto absLL = [](long long v) -> long long { return v < 0 ? -v : v; };

    uint64_t seed = 20261227ULL;
    auto rnd = [&]() { seed = seed * 6364136223846793005ULL + 1442695040888963407ULL; return seed; };

    int valid_cnt = 0, invalid_cnt = 0, retreat_caused_invalid = 0;
    const int kIters = 20000;
    for (int it = 0; it < kIters; ++it) {
        const double t = (it % 3 == 0) ? 0.25 : ((it % 3 == 1) ? 0.5 : 1.0);
        ObligationBandInput in;
        const long long Bb_ticks = 400 + static_cast<long long>(rnd() % 100);
        const long long sm_t = (it % 50 == 0) ? 0 : (1 + static_cast<long long>(rnd() % 26));
        in.tick_size = t;
        in.best_bid = static_cast<double>(Bb_ticks) * t;
        in.best_ask = static_cast<double>(Bb_ticks + sm_t) * t;
        in.mid = (in.best_bid + in.best_ask) * 0.5;
        in.upper_limit = in.best_ask + 60 * t;
        in.lower_limit = in.best_bid - 60 * t;
        in.max_spread_ticks = static_cast<double>(2 + rnd() % 22); // W_max in [2, 23]
        in.price_protection = (it % 6 != 0);
        in.protect_ticks = in.price_protection ? static_cast<double>(rnd() % 4) : -1.0;
        in.raw_bid = in.best_bid + static_cast<long long>(rnd() % 50 - 25) * t;
        in.raw_ask = in.best_ask + static_cast<long long>(rnd() % 50 - 25) * t;
        in.bid_retreat_active = (rnd() % 2 == 0);
        in.ask_retreat_active = (rnd() % 2 == 0);
        in.bid_retreat_price = in.best_bid + static_cast<long long>(rnd() % 25 - 20) * t;
        in.ask_retreat_price = in.best_ask + static_cast<long long>(rnd() % 25 - 15) * t;

        // Independent brute force reference (also checks counterfactual without retreat for cause count)
        auto bruteSolve = [&](const ObligationBandInput& f, bool with_retreat,
                             bool& out_valid, long long& out_pt, long long& out_b, long long& out_a) {
            out_valid = false; out_pt = -1; out_b = 0; out_a = 0;
            const double t = f.tick_size;
            const long long lo_lim = (f.lower_limit > 0.0) ? std::max(1LL, ceilT(f.lower_limit, t)) : 1LL;
            const long long hi_lim = (f.upper_limit > 0.0) ? floorT(f.upper_limit, t) : 1000000000LL;
            const long long Bb = floorT(f.best_bid, t);
            const long long Ba = ceilT(f.best_ask, t);
            if (Bb <= 0 || Ba <= Bb) return;
            const long long B_hi_h = std::min(hi_lim, Ba - 1);
            const long long A_lo_h = std::max(lo_lim, Bb + 1);
            if (lo_lim > B_hi_h || A_lo_h > hi_lim) return;
            const long long w_max = static_cast<long long>(std::llround(f.max_spread_ticks));
            if (w_max < 1) return;
            const bool teenie = f.price_protection && f.protect_ticks >= 0.0;
            const long long pt_base = teenie ? std::max(0LL, static_cast<long long>(std::llround(f.protect_ticks))) : 0;
            long long pt_cap = std::max(2LL, w_max / 4);
            if (teenie && pt_cap < pt_base) pt_cap = pt_base;
            const long long rb = floorT(f.raw_bid, t), ra = ceilT(f.raw_ask, t);

            std::vector<long long> pts;
            if (!teenie) pts.push_back(-1);
            else for (long long p = pt_base; p <= pt_cap; ++p) pts.push_back(p);

            for (long long pt : pts) {
                long long b_cap = (pt >= 0) ? std::min(B_hi_h, Bb + pt) : B_hi_h;
                long long a_floor = (pt >= 0) ? std::max(A_lo_h, Ba - pt) : A_lo_h;
                if (with_retreat) {
                    if (f.bid_retreat_active && f.bid_retreat_price > 0.0)
                        b_cap = std::min(b_cap, floorT(f.bid_retreat_price, t));
                    if (f.ask_retreat_active && f.ask_retreat_price > 0.0)
                        a_floor = std::max(a_floor, ceilT(f.ask_retreat_price, t));
                }
                const long long b_min = std::max(lo_lim, a_floor - w_max);
                const long long b_max = std::min(b_cap, hi_lim - 1);
                bool found = false;
                long long bb_b = 0, bb_a = 0, bc = 0, bw = 0;
                for (long long b = b_min; b <= b_max; ++b) {
                    const long long L = std::max(a_floor, b + 1);
                    const long long U = std::min(hi_lim, b + w_max);
                    for (long long a = L; a <= U; ++a) {
                        const long long cerr = absLL((b + a) - (rb + ra));
                        const long long w_des = std::min(w_max, std::max(1LL, ra - rb));
                        const long long werr = absLL((a - b) - w_des);
                        if (!found || cerr < bc || (cerr == bc && (werr < bw || (werr == bw && b < bb_b)))) {
                            found = true; bb_b = b; bb_a = a; bc = cerr; bw = werr;
                        }
                    }
                }
                if (found) {
                    out_valid = true; out_pt = pt; out_b = bb_b; out_a = bb_a;
                    return; // 首个可行 pt 即最小必要 pt_eff
                }
            }
        };

        bool bv = false, bv_nr = false;
        long long bpt = 0, bb = 0, ba = 0, npt = 0, nb = 0, na = 0;
        bruteSolve(in, true, bv, bpt, bb, ba);
        bruteSolve(in, false, bv_nr, npt, nb, na);

        const ObligationBandResult r = computeObligationBand(in);
        ASSERT_EQ(r.valid, bv) << "iter=" << it << " valid mismatch vs brute force";
        if (r.valid) {
            ++valid_cnt;
            EXPECT_EQ(r.used_pt_ticks, bpt) << "iter=" << it << " pt_eff mismatch";
            EXPECT_DOUBLE_EQ(r.bid, static_cast<double>(bb) * t) << "iter=" << it;
            EXPECT_DOUBLE_EQ(r.ask, static_cast<double>(ba) * t) << "iter=" << it;
            if (in.bid_retreat_active)
                EXPECT_LE(r.bid, in.bid_retreat_price + 1e-9);
            if (in.ask_retreat_active)
                EXPECT_GE(r.ask, in.ask_retreat_price - 1e-9);
        } else {
            ++invalid_cnt;
            if (bv_nr) ++retreat_caused_invalid;
        }
    }
    EXPECT_GT(valid_cnt, 4000);
    EXPECT_GT(invalid_cnt, 200);
    EXPECT_GT(retreat_caused_invalid, 100) << "fuzz 须覆盖到『无 retreat 本可行、叠加 retreat 后超 W_max 暂停』的场景";
}

TEST(ObligationBandRetreatHard, NonActiveRetreatKeepsExactOriginalFeasibilityAndPt)
{
    // retreat 不激活时, valid 与最小 pt_eff 与原顺序钳制版完全等价 (独立暴力核对)
    ObligationBandInput in = makeCleanBandIn(0.5, 10, 1.0);
    in.bid_retreat_active = false;
    in.ask_retreat_active = false;
    const auto r = computeObligationBand(in);
    ASSERT_TRUE(r.valid);
    EXPECT_EQ(r.used_pt_ticks, 1);
    EXPECT_LE(r.bid, in.best_bid + r.used_pt_ticks * in.tick_size + 1e-9);
    EXPECT_GE(r.ask, in.best_ask - r.used_pt_ticks * in.tick_size - 1e-9);
}

TEST(MainRetreatKernel, BuyFillPauseEarlyRecoveryAndExpiryClearResume)
{
    UnifiedOrderTracker tracker;
    UnifiedTrackerConfig tc; tc.max_age_ms = 600000; tracker.setConfig(tc);
    FutuQuoter q;
    auto cfg = baseModeCfg(QuoteMode::B1);
    cfg.base_qty = 5.0; cfg.min_valid_qty = 1.0; cfg.obligation_min_qty = 1.0;
    cfg.protect_ticks = 1.0; cfg.obligation_max_spread_ticks = 10.0; // pt_base=1, pt_cap=2, W_max=10
    q.init(cfg);
    q.setOrderTracker(&tracker);
    q.setMainRetreatParams(3.0, 5000); // 退后 3 ticks, 保持 5000ms
    ModesMockCtx ctx;

    auto ack_all_cancels = [&]() {
        std::vector<uint32_t> u = ctx.cancel_ids;
        std::sort(u.begin(), u.end()); u.erase(std::unique(u.begin(), u.end()), u.end());
        for (uint32_t id : u)
            q.onOrder(id, true, 0.0, 1000, 0);
        ctx.cancel_ids.clear();
    };

    ASSERT_EQ(q.refreshQuotes(&ctx, makeReq(100000ULL, 100.0, 99.0, 101.0, 99.0, 101.0)), 2u);
    const uint32_t bid1 = tracker.getMMBuyOrderIds(cfg.code).at(0);
    const double fill_px1 = ctx.buy_prices.back();
    const double r_bid1 = std::floor(fill_px1 - 3.0 + 1e-6);

    // 主买成交: 写买 retreat 上限并整对撤 (回调不发新单)
    const int buy_c0 = ctx.buy_calls, sell_c0 = ctx.sell_calls;
    q.onTrade(bid1, 1.0, fill_px1, 1000, 0);
    EXPECT_EQ(ctx.buy_calls, buy_c0);
    EXPECT_EQ(ctx.sell_calls, sell_c0) << "成交回报线程只撤不发新单";
    ack_all_cancels();

    // 行情上跳 (bb=110, ba=111) 导致 teenie 卖下限 ~111 与买 retreat 上限 ~96 间距 > W_max=10:
    // 下一 tick 检验不符合 -> 暂停双边报单 (即使槽位已空也不发新单)
    EXPECT_EQ(q.refreshQuotes(&ctx, makeReq(100100ULL, 110.5, 110.0, 111.0, 110.0, 111.0)), 0u) << "retreat 超宽触发暂停双边报单";
    EXPECT_EQ(ctx.buy_calls, buy_c0);
    EXPECT_EQ(ctx.sell_calls, sell_c0);

    // retreat 尚未到期 (t=100200 < 105000), 盘口回落使检验再次符合 -> 下一 tick 恢复报单且严守 retreat 上限
    EXPECT_EQ(q.refreshQuotes(&ctx, makeReq(100200ULL, 98.0, 97.0, 99.0, 97.0, 99.0)), 2u)
        << "下一 tick 重算检验符合即恢复报单 (无需干等 T 到期)";
    EXPECT_LE(ctx.buy_prices.back(), r_bid1 + 1e-6) << "恢复后的买报价仍严格遵守 retreat 上限";
    EXPECT_DOUBLE_EQ(ctx.buy_qtys.back(), 5.0);

    // 再次触发买成交写新锚并整对撤; 之后持续超宽 -> 到期前暂停, T 到期清空最新成交价后自动恢复
    uint32_t bid2 = 0;
    for (uint32_t id : tracker.getMMBuyOrderIds(cfg.code)) {
        UnifiedOrderInfo oi;
        if (tracker.getOrderInfoCopy(id, oi) && !oi.isPendingCancel()) bid2 = id;
    }
    ASSERT_NE(bid2, 0u);
    const double fill_px2 = ctx.buy_prices.back();
    const double r_bid2 = std::floor(fill_px2 - 3.0 + 1e-6);
    q.onTrade(bid2, 1.0, fill_px2, 1000, 0); // onTrade now 取 _last_quote_now_ms=100200 -> until=105200
    ack_all_cancels();
    const int b_before_p2 = ctx.buy_calls;
    EXPECT_EQ(q.refreshQuotes(&ctx, makeReq(100300ULL, 110.5, 110.0, 111.0, 110.0, 111.0)), 0u) << "仍处冷却期且超宽, 继续暂停";
    EXPECT_EQ(ctx.buy_calls, b_before_p2);

    // T 到期 (now=106000 > 105200): 清空最新成交价不再检验 -> 同一上跳盘口立即恢复报单且买价突破旧 retreat 上限
    EXPECT_EQ(q.refreshQuotes(&ctx, makeReq(106000ULL, 110.5, 110.0, 111.0, 110.0, 111.0)), 2u)
        << "冷却到期清空最新成交价后不再检验 retreat, 自动恢复报单";
    EXPECT_GT(ctx.buy_prices.back(), r_bid2 + 1e-6);
}

TEST(MainRetreatKernel, SellFloorIndependentAndBuySellAnchorsDoNotClobber)
{
    UnifiedOrderTracker tracker;
    FutuQuoter q;
    auto cfg = baseModeCfg(QuoteMode::B1);
    cfg.base_qty = 5.0; cfg.min_valid_qty = 1.0; cfg.obligation_min_qty = 1.0;
    q.init(cfg);
    q.setOrderTracker(&tracker);
    q.setMainRetreatParams(2.0, 4000);
    ModesMockCtx ctx;

    ASSERT_EQ(q.refreshQuotes(&ctx, makeReq(100000ULL, 100.0, 99.0, 101.0, 99.0, 101.0)), 2u);
    const uint32_t ask1 = tracker.getMMSellOrderIds(cfg.code).at(0);
    q.onTrade(ask1, 1.0, 101.0, 1000, 0); // 卖 retreat 下限 = 101 + 2 = 103

    std::vector<uint32_t> u = ctx.cancel_ids;
    std::sort(u.begin(), u.end()); u.erase(std::unique(u.begin(), u.end()), u.end());
    for (uint32_t id : u) q.onOrder(id, true, 0.0, 1000, 0);
    ctx.cancel_ids.clear();

    // 正常盘口重挂: 卖价必须 >= 103; 买价不受卖锚影响
    ASSERT_EQ(q.refreshQuotes(&ctx, makeReq(100100ULL, 100.0, 99.0, 101.0, 99.0, 101.0)), 2u);
    EXPECT_GE(ctx.sell_prices.back(), 103.0 - 1e-6) << "卖成交后该方向卖价退后 N 跳下限检验生效";

    uint32_t bid2 = 0;
    for (uint32_t id : tracker.getMMBuyOrderIds(cfg.code)) {
        UnifiedOrderInfo oi;
        if (tracker.getOrderInfoCopy(id, oi) && !oi.isPendingCancel()) bid2 = id;
    }
    ASSERT_NE(bid2, 0u);
    q.onTrade(bid2, 1.0, 97.0, 1000, 0); // 买 retreat 上限 = 95, 不得清掉已有卖锚 103
    u = ctx.cancel_ids;
    std::sort(u.begin(), u.end()); u.erase(std::unique(u.begin(), u.end()), u.end());
    for (uint32_t id : u) q.onOrder(id, true, 0.0, 1000, 0);

    // 盘口 bb=97, ba=99: 买区间上限 min(98, 95)=95, 卖区间下限 max(98, 103)=103 -> 可行且两侧各自守硬边界
    EXPECT_EQ(q.refreshQuotes(&ctx, makeReq(100200ULL, 98.0, 97.0, 99.0, 97.0, 99.0)), 2u);
    EXPECT_LE(ctx.buy_prices.back(), 95.0 + 1e-6) << "买锚独立生效";
    EXPECT_GE(ctx.sell_prices.back(), 103.0 - 1e-6) << "买成交不清除未到期卖锚";
}

TEST(MainRetreatKernel, ModeANativePairAlsoEnforcesRetreatHardBound)
{
    FutuQuoter q;
    auto cfg = baseModeCfg(QuoteMode::A);
    cfg.base_qty = 6.0; cfg.min_valid_qty = 1.0; cfg.obligation_min_qty = 1.0;
    cfg.quote_min_interval_ms = 10; cfg.quote_cancel_retry_ms = 10;
    q.init(cfg);
    q.setMainRetreatParams(2.0, 5000);
    ModesMockCtx ctx;

    ASSERT_EQ(q.refreshQuotes(&ctx, makeReq(1000000ULL, 100.0, 99.0, 101.0, 99.0, 101.0)), 2u);
    const uint32_t b1 = ctx.placed_quote_pairs[0].first, a1 = ctx.placed_quote_pairs[0].second;
    const double bp = ctx.quote_bid_prices.back();
    q.onTrade(b1, 1.0, bp, 1000, 0); // 买腿 retreat 上限 = bp - 2
    q.onOrder(b1, true, 0.0, 0, 0);
    q.onOrder(a1, true, 0.0, 0, 0);

    EXPECT_EQ(q.refreshQuotes(&ctx, makeReq(1000100ULL, 100.0, 99.0, 101.0, 99.0, 101.0)), 2u);
    EXPECT_LE(ctx.quote_bid_prices.back(), (bp - 2.0) + 1e-6) << "A 原生报价对同样执行 retreat 硬业务检验";
}

TEST(BilateralStatsCallback, OrderCallbackDoesNotClearRiskExemptState)
{
    WTSSessionInfo* sess = WTSSessionInfo::create("QM_CB_SESS", "QM_CB_SESS", 0);
    ASSERT_NE(sess, nullptr);
    sess->addTradingSection(900, 930);

    UnifiedOrderTracker tracker;
    UnifiedTrackerConfig tc; tc.max_age_ms = 600000; tracker.setConfig(tc);
    FutuQuoter q;
    auto cfg = baseModeCfg(QuoteMode::B1);
    cfg.min_valid_qty = 5.0;
    q.init(cfg);
    q.setOrderTracker(&tracker);
    ASSERT_TRUE(q.initBilateralStats(sess));

    ModesMockCtx ctx;
    auto r0 = makeReq(100000ULL, 100.0, 99.0, 101.0, 99.0, 101.0);
    r0.uTime = 900; r0.sec_in_min = 0;
    ASSERT_EQ(q.refreshQuotes(&ctx, r0), 2u);

    // t=5s 进入风控豁免停报窗口
    q.recordRiskExemptSample(900, 5);
    // t=10s 来一张非终态 onOrder 回报 (修复前此处会硬编码 risk_exempt=false 覆盖停报状态)
    const uint32_t bid_lid = tracker.getMMBuyOrderIds(cfg.code).at(0);
    q.onOrder(bid_lid, false, 10.0, 900, 10);
    // t=20s 豁免采样结算: t=5->10 (5s) + t=10->20 (10s) 应全部计入 riskp
    q.recordRiskExemptSample(900, 20);
    EXPECT_EQ(q.getBilateralStats().getRiskPauseTimeSec(), 15u)
        << "onOrder 回调采样不得把风控豁免窗口翻成非豁免桶";

    sess->release();
}

namespace
{
// 按 localid 顺序回传撤成终态, 释放本 mock 内全部已发单槽位 (localid 从 ModesMockCtx 初值 5000 连续递增)
void ackAllMockSlots(FutuQuoter& q, const ModesMockCtx& ctx)
{
    const uint32_t max_lid = ctx.next_localid;
    for (uint32_t lid = 5000; lid < max_lid; ++lid)
        q.onOrder(lid, true, 0.0, 1000, 0);
}

double findLiveMainOrderPrice(UnifiedOrderTracker& tracker, const std::string& code, bool isBid, uint8_t excludeLevel)
{
    for (uint32_t id : tracker.getOrderIdsForContract(code)) {
        UnifiedOrderInfo oi;
        if (tracker.getOrderInfoCopy(id, oi) && oi.level_index != excludeLevel && oi.isBid() == isBid && !oi.isPendingCancel())
            return oi.price;
    }
    return 0.0;
}
} // namespace

TEST(OutOfOrderFillRoute, TerminalOrderBeforeMainTradeStillWritesRetreatAndCancelsSiblingB1AndB2)
{
    for (QuoteMode mode : {QuoteMode::B1, QuoteMode::B2}) {
        UnifiedOrderTracker tracker;
        FutuQuoter q;
        auto cfg = baseModeCfg(mode);
        cfg.base_qty = 5.0; cfg.min_valid_qty = 1.0; cfg.obligation_min_qty = 1.0;
        cfg.price_protection = false;
        q.init(cfg);
        q.setOrderTracker(&tracker);
        q.setMainRetreatParams(3.0, 5000); // 买成交 95.0 -> 买 retreat 硬上限 92.0 (远低于无锚时 99)
        ModesMockCtx ctx;

        ASSERT_EQ(q.refreshQuotes(&ctx, makeReq(100000ULL, 100.0, 99.0, 101.0, 98.0, 102.0)), 2u);
        uint32_t bid_lid = 0, ask_lid = 0;
        for (uint32_t id : tracker.getOrderIdsForContract(cfg.code)) {
            UnifiedOrderInfo oi;
            if (tracker.getOrderInfoCopy(id, oi)) {
                if (oi.isBid()) bid_lid = id; else ask_lid = id;
            }
        }
        ASSERT_NE(bid_lid, 0u);
        ASSERT_NE(ask_lid, 0u);
        ASSERT_NEAR(ctx.buy_prices.back(), 99.0, 0.5) << "测试前提: 无 retreat 锚时主买价远离 92";

        // 实盘乱序: 终态 onOrder(left=0) 先到 -> 活动映射删除、isMyOrder=false; 随后 onTrade 才到
        q.onOrder(bid_lid, true, 0.0, 1000, 0);
        ASSERT_FALSE(q.isMyOrder(bid_lid)) << "复现前提: 终态 onOrder 后旧 isMyOrder 已为 false";
        ctx.cancel_ids.clear();
        const int buy_c0 = ctx.buy_calls, sell_c0 = ctx.sell_calls;

        EXPECT_TRUE(q.onTrade(bid_lid, 2.0, 95.0, 1000, 0)) << "乱序迟到的主腿成交仍须被识别处理";
        EXPECT_TRUE(std::find(ctx.cancel_ids.begin(), ctx.cancel_ids.end(), ask_lid) != ctx.cancel_ids.end())
            << "乱序下兄弟腿剩余单仍被整对撤";
        EXPECT_EQ(ctx.buy_calls, buy_c0);
        EXPECT_EQ(ctx.sell_calls, sell_c0) << "成交回报线程绝不发新报价单";

        ackAllMockSlots(q, ctx);
        ctx.cancel_ids.clear();
        (void)q.refreshQuotes(&ctx, makeReq(100200ULL, 100.0, 99.0, 101.0, 98.0, 102.0));
        const double new_bid = findLiveMainOrderPrice(tracker, cfg.code, true, 200);
        ASSERT_GT(new_bid, 0.0);
        EXPECT_LE(new_bid, 92.0 + 1e-6) << "乱序成交后写入了买 retreat 锚 (95 - 3 = 92), 新买价严守上限";
    }
}

TEST(OutOfOrderFillRoute, LateSecondFillAfterCancelAckOnlyRefreshesAnchorWithoutDuplicateCancel)
{
    UnifiedOrderTracker tracker;
    FutuQuoter q;
    auto cfg = baseModeCfg(QuoteMode::B1);
    cfg.base_qty = 5.0; cfg.min_valid_qty = 1.0; cfg.obligation_min_qty = 1.0;
    cfg.price_protection = false;
    cfg.obligation_max_spread_ticks = 20.0; // 放宽 W_max 使 90 成交退后 3 跳(87) 与卖防穿下限(99) 间距 12 <= 20 可装下
    q.init(cfg);
    q.setOrderTracker(&tracker);
    q.setMainRetreatParams(3.0, 5000);
    ModesMockCtx ctx;

    ASSERT_EQ(q.refreshQuotes(&ctx, makeReq(100000ULL, 100.0, 99.0, 101.0, 98.0, 102.0)), 2u);
    uint32_t bid_lid = 0, ask_lid = 0;
    for (uint32_t id : tracker.getOrderIdsForContract(cfg.code)) {
        UnifiedOrderInfo oi;
        if (tracker.getOrderInfoCopy(id, oi)) {
            if (oi.isBid()) bid_lid = id; else ask_lid = id;
        }
    }

    // 首笔部分成交触发整对撤
    ASSERT_TRUE(q.onTrade(bid_lid, 1.0, 95.0, 1000, 0));
    const size_t cancels_after_first = ctx.cancel_ids.size();
    EXPECT_GT(cancels_after_first, 0u);

    // 两腿先后收到撤成/终态回报清槽 (含发撤在途期间已成交部分的终态回报)
    q.onOrder(ask_lid, true, 0.0, 1000, 0);
    q.onOrder(bid_lid, true, 0.0, 1000, 0);
    ASSERT_FALSE(q.isMyOrder(bid_lid));
    ctx.cancel_ids.clear();

    // 迟到第二笔成交回报 (同一订单多笔成交语义): 仍刷新本方向 retreat 锚, 但不重复物理发撤已撤光单
    EXPECT_TRUE(q.onTrade(bid_lid, 1.0, 90.0, 1000, 0));
    EXPECT_TRUE(ctx.cancel_ids.empty()) << "槽内已无活单时迟到成交绝不产生重复物理撤单请求";

    ackAllMockSlots(q, ctx);
    EXPECT_EQ(q.refreshQuotes(&ctx, makeReq(100200ULL, 100.0, 99.0, 101.0, 98.0, 102.0)), 2u);
    const double new_bid = findLiveMainOrderPrice(tracker, cfg.code, true, 200);
    ASSERT_GT(new_bid, 0.0);
    EXPECT_LE(new_bid, 87.0 + 1e-6) << "最新一笔迟到成交价 90 刷新了主 retreat 锚 (90-3=87)";
}

TEST(OutOfOrderFillRoute, OutOfOrderScoutFillStillCancelsRemainingScoutAndMainPair)
{
    UnifiedOrderTracker tracker;
    FutuQuoter q;
    auto cfg = baseModeCfg(QuoteMode::B1);
    cfg.scout_enabled = true;
    cfg.scout_qty = 1.0;
    cfg.scout_offset_ticks = 0.0;
    q.init(cfg);
    q.setOrderTracker(&tracker);
    q.setCancelWindowUsageFn([]() { return 0.0; });
    ModesMockCtx ctx;

    q.refreshQuotes(&ctx, makeReq(100000ULL, 100.0, 97.0, 103.0, 99.0, 101.0));
    uint32_t sb = 0, ss = 0, mb = 0, ma = 0;
    for (uint32_t id : tracker.getOrderIdsForContract(cfg.code)) {
        UnifiedOrderInfo oi;
        if (!tracker.getOrderInfoCopy(id, oi)) continue;
        if (oi.level_index == 200u) { if (oi.isBid()) sb = id; else ss = id; }
        else { if (oi.isBid()) mb = id; else ma = id; }
    }
    ASSERT_NE(sb, 0u); ASSERT_NE(ss, 0u); ASSERT_NE(mb, 0u); ASSERT_NE(ma, 0u);

    // 乱序: scout 买腿先收到终态撤单回报清槽 (如外部撤单与成交交叉), 随后收到 scout 成交回报
    q.onOrder(sb, true, 0.0, 1000, 0);
    ASSERT_FALSE(q.isMyOrder(sb));
    ctx.cancel_ids.clear();

    EXPECT_TRUE(q.onTrade(sb, 1.0, 99.0, 1000, 0)) << "终态 onOrder 后的迟到 scout 成交仍识别为 scout 而非漏接";
    auto has_c = [&](uint32_t id) {
        return std::find(ctx.cancel_ids.begin(), ctx.cancel_ids.end(), id) != ctx.cancel_ids.end();
    };
    EXPECT_TRUE(has_c(ss)) << "剩余 scout 快撤";
    EXPECT_TRUE(has_c(mb) && has_c(ma)) << "scout 成交强制连带整对撤主做市剩余双腿";
}

TEST(OutOfOrderFillRoute, UnknownOrderIgnoredAndModeALateOldPairFillStillWritesAnchorAndCancelsNewPair)
{
    // A) 陌生单号不归属任何 Quoter -> onTrade 返回 false 零副作用
    {
        UnifiedOrderTracker tracker;
        FutuQuoter q;
        auto cfg = baseModeCfg(QuoteMode::B1);
        q.init(cfg);
        q.setOrderTracker(&tracker);
        ModesMockCtx ctx;
        ASSERT_EQ(q.refreshQuotes(&ctx, makeReq(100000ULL)), 2u);
        ctx.cancel_ids.clear();
        const int bc = ctx.buy_calls, sc = ctx.sell_calls;
        EXPECT_FALSE(q.onTrade(999999u, 1.0, 99.0, 1000, 0));
        EXPECT_TRUE(ctx.cancel_ids.empty());
        EXPECT_EQ(ctx.buy_calls, bc);
        EXPECT_EQ(ctx.sell_calls, sc);
    }

    // B) 模式 A 旧对已终态且下一对已挂出 (_nq_tracked_lids 已换成新对): 旧对迟到 onTrade 仍按发单方向写锚并撤当前对
    {
        UnifiedOrderTracker tracker;
        FutuQuoter q;
        auto cfg = baseModeCfg(QuoteMode::A);
        cfg.base_qty = 5.0; cfg.min_valid_qty = 5.0; cfg.obligation_min_qty = 5.0;
        cfg.obligation_max_spread_ticks = 10.0;
        cfg.quote_min_interval_ms = 0;
        q.init(cfg);
        q.setOrderTracker(&tracker);
        q.setMainRetreatParams(3.0, 5000);
        ModesMockCtx ctx;

        const auto r0 = makeReq(100000ULL, 100.0, 99.0, 101.0, 99.0, 101.0);
        ASSERT_EQ(q.refreshQuotes(&ctx, r0), 2u);
        ASSERT_EQ(ctx.placed_quote_pairs.size(), 1u);
        const uint32_t old_bid = ctx.placed_quote_pairs[0].first;
        const uint32_t old_ask = ctx.placed_quote_pairs[0].second;
        const double old_bid_px = ctx.quote_bid_prices[0];

        // 旧对双腿终态回报 -> IDLE
        q.onOrder(old_bid, true, 0.0, 1000, 0);
        q.onOrder(old_ask, true, 0.0, 1000, 0);
        ASSERT_EQ(q.refreshQuotes(&ctx, makeReq(101000ULL, 100.0, 99.0, 101.0, 99.0, 101.0)), 2u);
        ASSERT_EQ(ctx.placed_quote_pairs.size(), 2u);
        const uint32_t new_bid = ctx.placed_quote_pairs[1].first;
        const uint32_t new_ask = ctx.placed_quote_pairs[1].second;
        ASSERT_FALSE(q.isMyOrder(old_bid)) << "复现前提: _nq_tracked_lids 已被新对覆盖, 旧腿不在 isMyOrder 中";
        ASSERT_TRUE(q.isMyOrder(new_bid));

        // 旧对买腿迟到成交回报: 必须识别为买腿 (不能误用当前 _nq_bid_lid 比较), 写买 retreat 锚并撤当前在场新对
        const int cq0 = ctx.cancel_quote_calls;
        EXPECT_TRUE(q.onTrade(old_bid, 1.0, old_bid_px, 1000, 0));
        EXPECT_GT(ctx.cancel_quote_calls, cq0) << "旧对迟到成交仍连带撤当前在场原生报价对防风险敞口";

        // 当前对撤成 -> IDLE -> 下一 tick 重算: 新买价须 <= old_bid_px - 3 (买 retreat 上限)
        q.onOrder(new_bid, true, 0.0, 1000, 0);
        q.onOrder(new_ask, true, 0.0, 1000, 0);
        ASSERT_EQ(q.refreshQuotes(&ctx, makeReq(102000ULL, 100.0, 99.0, 101.0, 99.0, 101.0)), 2u);
        const double latest_bid_px = ctx.quote_bid_prices.back();
        const double cap = std::floor(old_bid_px - 3.0 + 1e-6);
        EXPECT_LE(latest_bid_px, cap + 1e-6) << "旧对迟到买成交按买方向写锚, 当前新对买价严守 retreat 上限";
        EXPECT_LT(cap, old_bid_px - 1.0) << "测试前提: retreat 上限显著低于旧买价, 断言非恒真";
    }
}

TEST(ScoutModeOpenV21, ModeAScoutEnvelopeFillEscalationAndRiskSuppression)
{
    UnifiedOrderTracker tracker;
    FutuQuoter q;
    auto cfg = baseModeCfg(QuoteMode::A);
    cfg.base_qty = 5.0; cfg.min_valid_qty = 5.0; cfg.obligation_min_qty = 5.0;
    cfg.obligation_max_spread_ticks = 10.0;
    cfg.quote_min_interval_ms = 0;
    cfg.price_protection = false;
    cfg.scout_enabled = true;
    cfg.scout_qty = 1.0;
    cfg.scout_offset_ticks = 0.0;
    cfg.scout_move_cancel_ticks = 2.0;
    cfg.scout_cancel_budget_ratio = 0.6;
    q.init(cfg);
    q.setOrderTracker(&tracker);
    q.setCancelWindowUsageFn([]() { return 0.0; });
    ModesMockCtx ctx;

    auto req = makeReq(100000ULL, 101.0, 100.0, 102.0, 99.0, 103.0);
    ASSERT_EQ(q.refreshQuotes(&ctx, req), 2u);
    ASSERT_EQ(ctx.placed_quote_pairs.size(), 1u);
    const double native_bid = ctx.quote_bid_prices.back();
    const double native_ask = ctx.quote_ask_prices.back();
    ASSERT_GT(native_ask, native_bid);

    uint32_t sb = 0, ss = 0;
    double sb_px = 0, ss_px = 0;
    for (uint32_t id : tracker.getOrderIdsForContract(cfg.code)) {
        UnifiedOrderInfo oi;
        if (!tracker.getOrderInfoCopy(id, oi) || oi.level_index != 200u) continue;
        EXPECT_DOUBLE_EQ(oi.qty, 1.0);
        if (oi.isBid()) { sb = id; sb_px = oi.price; } else { ss = id; ss_px = oi.price; }
        // 显式包络防自成交: scout 买价严格低于原生对卖一与市场卖一, scout 卖价严格高于原生对买一与市场买一
        if (oi.isBid()) {
            EXPECT_LT(oi.price, native_ask);
            EXPECT_LE(oi.price, req.best_ask - cfg.tick_size + 1e-6);
        } else {
            EXPECT_GT(oi.price, native_bid);
            EXPECT_GE(oi.price, req.best_bid + cfg.tick_size - 1e-6);
        }
    }
    ASSERT_NE(sb, 0u) << "A 模式 scout 买小单已挂入";
    ASSERT_NE(ss, 0u) << "A 模式 scout 卖小单已挂入";

    // scout 成交: 连带撤原生 A 报价对 + 快撤剩余 scout, 不写主 retreat 锚
    ctx.cancel_ids.clear();
    const int cq0 = ctx.cancel_quote_calls;
    EXPECT_TRUE(q.onTrade(sb, 1.0, sb_px, 1000, 0));
    EXPECT_GT(ctx.cancel_quote_calls, cq0) << "A 模式 scout 成交强制连带撤原生报价对";
    EXPECT_TRUE(std::find(ctx.cancel_ids.begin(), ctx.cancel_ids.end(), ss) != ctx.cancel_ids.end())
        << "A 模式 scout 成交快撤剩余 scout";
    (void)sb_px; (void)ss_px;

    // 重新恢复一对 A + scout 后测试 A 风控/allow 抑制时 scout 一并撤净
    ackAllMockSlots(q, ctx);
    ctx.cancel_ids.clear();
    ASSERT_EQ(q.refreshQuotes(&ctx, makeReq(110000ULL, 101.0, 100.0, 102.0, 99.0, 103.0)), 2u);
    uint32_t ss2 = 0;
    for (uint32_t id : tracker.getOrderIdsForContract(cfg.code)) {
        UnifiedOrderInfo oi;
        if (tracker.getOrderInfoCopy(id, oi) && oi.level_index == 200u && !oi.isBid())
            ss2 = id;
    }
    ASSERT_NE(ss2, 0u);
    ctx.cancel_ids.clear();
    auto blocked = makeReq(111000ULL, 101.0, 100.0, 102.0, 99.0, 103.0);
    blocked.allow_bid = false;
    EXPECT_EQ(q.refreshQuotes(&ctx, blocked), 0u);
    EXPECT_TRUE(std::find(ctx.cancel_ids.begin(), ctx.cancel_ids.end(), ss2) != ctx.cancel_ids.end())
        << "A 模式风控抑制停报时 scout 同步撤净不留探测单";

    // 默认关闭契约: A/B2 缺省 scout_enabled=false 时绝不发 scout
    for (QuoteMode m : {QuoteMode::A, QuoteMode::B2, QuoteMode::B1}) {
        UnifiedOrderTracker t2;
        FutuQuoter q2;
        auto c2 = baseModeCfg(m);
        c2.scout_enabled = false;
        q2.init(c2);
        q2.setOrderTracker(&t2);
        ModesMockCtx ctx2;
        (void)q2.refreshQuotes(&ctx2, makeReq(100000ULL, 101.0, 100.0, 102.0, 99.0, 103.0));
        for (uint32_t id : t2.getOrderIdsForContract(c2.code)) {
            UnifiedOrderInfo oi;
            if (t2.getOrderInfoCopy(id, oi))
                EXPECT_NE(oi.level_index, 200u) << "scout 默认关闭不得挂 scout 单";
        }
    }
}

TEST(ScoutModeOpenV21, ModeB2ScoutPlacesAndFillForceCancelsMainLegs)
{
    UnifiedOrderTracker tracker;
    FutuQuoter q;
    auto cfg = baseModeCfg(QuoteMode::B2);
    cfg.base_qty = 5.0; cfg.min_valid_qty = 1.0; cfg.obligation_min_qty = 1.0;
    cfg.price_protection = false;
    cfg.scout_enabled = true;
    cfg.scout_qty = 1.0;
    cfg.scout_offset_ticks = 0.0;
    q.init(cfg);
    q.setOrderTracker(&tracker);
    q.setCancelWindowUsageFn([]() { return 0.0; });
    ModesMockCtx ctx;

    (void)q.refreshQuotes(&ctx, makeReq(100000ULL, 100.0, 99.0, 101.0, 98.0, 102.0));
    uint32_t sb = 0, ss = 0, mb = 0, ma = 0;
    for (uint32_t id : tracker.getOrderIdsForContract(cfg.code)) {
        UnifiedOrderInfo oi;
        if (!tracker.getOrderInfoCopy(id, oi)) continue;
        if (oi.level_index == 200u) { if (oi.isBid()) sb = id; else ss = id; }
        else { if (oi.isBid()) mb = id; else ma = id; }
    }
    ASSERT_NE(sb, 0u); ASSERT_NE(ss, 0u);
    ASSERT_NE(mb, 0u); ASSERT_NE(ma, 0u);

    ctx.cancel_ids.clear();
    EXPECT_TRUE(q.onTrade(ss, 1.0, 102.0, 1000, 0));
    auto has_c = [&](uint32_t id) {
        return std::find(ctx.cancel_ids.begin(), ctx.cancel_ids.end(), id) != ctx.cancel_ids.end();
    };
    EXPECT_TRUE(has_c(sb)) << "B2 scout 成交快撤剩余 scout";
    EXPECT_TRUE(has_c(mb) && has_c(ma)) << "B2 scout 成交连带撤主做市剩余双腿";
}
