/*!
 * \file test_p0_assembler_guards.cpp
 * \brief 二次复核 P0 装配守卫回归: B-11/C3-01b (MM 开关单源 + quoter/spread_opt fail-closed)
 *        与 B-1/D1-02b (arb 三段腿解析前归一, 不丢 loadConfig 默认值/statistical 继承, 无孤儿 zscore 槽)。
 *
 * 全程离线: 使用记录型空 Mock IUftStraCtx (不连柜台/行情), 直接调用 FutuModuleAssembler::assemble
 * 或 FutuModuleAssembler::loadNormalizedArbConfig, 临时文件位于 /tmp 独立目录并在结束时清理。
 */
#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <unistd.h>

#include "../WtFutuCore/core/UftFutuMmStrategy.h"
#include "../WtFutuCore/core/FutuModuleAssembler.h"
#include "../WtFutuCore/core/StrategyCoordinator.h"
#include "../WtFutuCore/risk/FutuRiskMonitor.h"
#include "../WtFutuCore/config/FutuConfigAudit.h"
#include "../WtFutuCore/arb/SpreadArbitrageManager.h"
#include "../Includes/IUftStraCtx.h"
#include "../Includes/WTSVariant.hpp"

namespace
{

std::string makeUid(const char* prefix)
{
    static std::atomic<uint64_t> seq{1};
    return std::string(prefix) + "_" + std::to_string(::getpid()) + "_" + std::to_string(seq.fetch_add(1));
}

class TempDir
{
public:
    TempDir()
    {
        path_ = std::filesystem::temp_directory_path() / makeUid("wt_p0_e1");
        std::error_code ec;
        std::filesystem::create_directories(path_, ec);
    }
    ~TempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    std::string join(const std::string& name) const { return (path_ / name).string(); }

private:
    std::filesystem::path path_;
};

std::string writeFile(const std::string& path, const std::string& text)
{
    std::ofstream ofs(path, std::ios::out | std::ios::trunc);
    ofs << text;
    ofs.close();
    return path;
}

// 空实现离线 Mock (满足 IUftStraCtx 全部纯虚接口, 不产生真实委托/订阅)
class NullMockUftCtx : public wtp::IUftStraCtx
{
public:
    NullMockUftCtx() : wtp::IUftStraCtx("p0_e1_mock") {}

    uint32_t id() override { return 1; }
    void on_init() override {}
    void on_tick(const char*, wtp::WTSTickData*) override {}
    void on_order_queue(const char*, wtp::WTSOrdQueData*) override {}
    void on_order_detail(const char*, wtp::WTSOrdDtlData*) override {}
    void on_transaction(const char*, wtp::WTSTransData*) override {}

    uint32_t stra_get_date() override { return 20261224; }
    uint32_t stra_get_time() override { return 1458; }
    uint32_t stra_get_secs() override { return 30000; }
    bool stra_cancel(uint32_t) override { return true; }
    wtp::OrderIDs stra_cancel_all(const char*) override { return wtp::OrderIDs{}; }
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
    double stra_get_price(const char*) override { return 100.0; }
    double stra_get_undone(const char*) override { return 0.0; }
    void stra_sub_ticks(const char*) override {}
    void stra_sub_order_queues(const char*) override {}
    void stra_sub_order_details(const char*) override {}
    void stra_sub_transactions(const char*) override {}
    void stra_log_info(const char*) override {}
    void stra_log_debug(const char*) override {}
    void stra_log_error(const char*) override {}
};

void expectThetaGridEq(const futu::ThetaGridConfig& a, const futu::ThetaGridConfig& b)
{
    EXPECT_EQ(a.shadow, b.shadow);
    EXPECT_DOUBLE_EQ(a.ema_period, b.ema_period);
    EXPECT_EQ(a.lambda_quantile_pct, b.lambda_quantile_pct);
    EXPECT_EQ(a.lambda_lookback_days, b.lambda_lookback_days);
    EXPECT_DOUBLE_EQ(a.band_exit_ratio, b.band_exit_ratio);
    EXPECT_DOUBLE_EQ(a.stop_loss_ratio, b.stop_loss_ratio);
    EXPECT_DOUBLE_EQ(a.death_ratio, b.death_ratio);
    EXPECT_EQ(a.death_hold_ms, b.death_hold_ms);
    EXPECT_DOUBLE_EQ(a.grid_lot, b.grid_lot);
    EXPECT_EQ(a.max_grids, b.max_grids);
    EXPECT_DOUBLE_EQ(a.entry_max_slippage, b.entry_max_slippage);
    EXPECT_DOUBLE_EQ(a.lag_ratio_max, b.lag_ratio_max);
    EXPECT_EQ(a.no_new_after, b.no_new_after);
    EXPECT_EQ(a.force_flat_at, b.force_flat_at);
    EXPECT_EQ(a.shadow_log_interval_ms, b.shadow_log_interval_ms);
}

void expectPairConfigEq(const futu::SpreadPairConfig& a, const futu::SpreadPairConfig& b)
{
    EXPECT_EQ(a.pair_id, b.pair_id);
    EXPECT_EQ(a.leg1_code, b.leg1_code);
    EXPECT_EQ(a.leg2_code, b.leg2_code);
    EXPECT_EQ(a.spread_type, b.spread_type);
    EXPECT_DOUBLE_EQ(a.leg1_multiplier, b.leg1_multiplier);
    EXPECT_DOUBLE_EQ(a.leg2_multiplier, b.leg2_multiplier);
    EXPECT_DOUBLE_EQ(a.leg1_ratio, b.leg1_ratio);
    EXPECT_DOUBLE_EQ(a.leg2_ratio, b.leg2_ratio);
    EXPECT_DOUBLE_EQ(a.entry_z_threshold, b.entry_z_threshold);
    EXPECT_DOUBLE_EQ(a.exit_z_threshold, b.exit_z_threshold);
    EXPECT_DOUBLE_EQ(a.stop_loss_z, b.stop_loss_z);
    EXPECT_EQ(a.trend_ma_fast, b.trend_ma_fast);
    EXPECT_EQ(a.trend_ma_slow, b.trend_ma_slow);
    EXPECT_DOUBLE_EQ(a.min_trend_strength, b.min_trend_strength);
    EXPECT_DOUBLE_EQ(a.stop_loss_pct, b.stop_loss_pct);
    EXPECT_EQ(a.max_trend_bars, b.max_trend_bars);
    EXPECT_DOUBLE_EQ(a.add_safety_ratio, b.add_safety_ratio);
    EXPECT_DOUBLE_EQ(a.max_spread_position, b.max_spread_position);
    EXPECT_DOUBLE_EQ(a.max_single_leg, b.max_single_leg);
    EXPECT_EQ(a.lookback_window, b.lookback_window);
    EXPECT_EQ(a.convergence_timeout, b.convergence_timeout);
    EXPECT_EQ(a.expiry_threshold, b.expiry_threshold);
    EXPECT_EQ(a.primary_strategy, b.primary_strategy);
    EXPECT_EQ(a.use_hybrid, b.use_hybrid);
    expectThetaGridEq(a.grid, b.grid);
    EXPECT_EQ(a.enhance_quoting, b.enhance_quoting);
    EXPECT_DOUBLE_EQ(a.pause_z_threshold, b.pause_z_threshold);
    EXPECT_DOUBLE_EQ(a.widen_z_threshold, b.widen_z_threshold);
}

} // namespace

namespace futu
{

// 只转发到 FutuModuleAssembler 私有静态成员函数 (后者作为 UftFutuMmStrategy 的 friend 访问私有字段)
struct P0AssemblerTestAccess
{
    static void setup(UftFutuMmStrategy& s, const std::string& coord, const std::string& arb,
                      const std::vector<std::string>& codes)
    {
        FutuModuleAssembler::testSetupForAssemble(s, coord, arb, codes);
    }
    static bool aborted(const UftFutuMmStrategy& s) { return FutuModuleAssembler::testStartupAborted(s); }
    static bool mm(const UftFutuMmStrategy& s) { return FutuModuleAssembler::testModuleMarketMaking(s); }
    static bool arb(const UftFutuMmStrategy& s) { return FutuModuleAssembler::testModuleSpreadArb(s); }
    static size_t quoters(const UftFutuMmStrategy& s) { return FutuModuleAssembler::testQuoterCount(s); }
    static size_t spreadOpts(const UftFutuMmStrategy& s) { return FutuModuleAssembler::testSpreadOptimizerCount(s); }
    static StrategyCoordinator* coord(UftFutuMmStrategy& s) { return FutuModuleAssembler::testCoordinator(s); }
    static SpreadArbitrageManager* arbMgr(UftFutuMmStrategy& s) { return FutuModuleAssembler::testArbManager(s); }
};

} // namespace futu

using futu::FutuModuleAssembler;
using futu::P0AssemblerTestAccess;
using futu::SpreadArbitrageManager;
using futu::SpreadPairConfig;
using futu::UftFutuMmStrategy;

class P0AssemblerGuards : public ::testing::Test
{
protected:
    void SetUp() override { futu::ConfigAudit::instance().reset(); }
    void TearDown() override { futu::ConfigAudit::instance().reset(); }
};

TEST_F(P0AssemblerGuards, MarketMakingNumericOneMatchesTrueAndCoordinatorSingleSource)
{
    NullMockUftCtx ctx;
    TempDir tmp;
    const std::vector<std::string> codes = {"SHFE.ag2702", "SHFE.ag2706"};

    // useMarketMaking 数字 1 / 字符串 "true" / 布尔 true / "on" / yes 必须全部一致且与 coordinator 同源
    const std::vector<std::string> true_tokens = {"1", "\"true\"", "true", "\"on\"", "yes"};
    for (size_t i = 0; i < true_tokens.size(); ++i) {
        SCOPED_TRACE(true_tokens[i]);
        const std::string coord_path = writeFile(tmp.join("coord_true_" + std::to_string(i) + ".yaml"),
            "coordinator:\n"
            "  useMarketMaking: " + true_tokens[i] + "\n"
            "  useSpreadArbitrage: false\n"
            "  useAsyncArbThread: false\n"
            "  usePerformanceMonitor: false\n"
            "  usePerformanceAnalyzer: false\n"
            "  use_signal_aggregator: true\n");

        UftFutuMmStrategy s(makeUid("p0_mm1").c_str());
        P0AssemblerTestAccess::setup(s, coord_path, "", codes);
        FutuModuleAssembler::assemble(s, &ctx);

        ASSERT_NE(P0AssemblerTestAccess::coord(s), nullptr);
        EXPECT_TRUE(P0AssemblerTestAccess::coord(s)->getConfig().use_market_making);
        EXPECT_TRUE(P0AssemblerTestAccess::mm(s)) << "assembler _config.modules 必须与 coordinator 开关一致";
        EXPECT_FALSE(P0AssemblerTestAccess::arb(s));
        EXPECT_FALSE(P0AssemblerTestAccess::aborted(s));
        EXPECT_FALSE(s.testIsTradingHalted());
        EXPECT_EQ(P0AssemblerTestAccess::quoters(s), codes.size());
        EXPECT_EQ(P0AssemblerTestAccess::spreadOpts(s), codes.size());
    }

    // 对照: 显式关闭 MM 时也不应建 quoter, 且不是装配失败
    for (const std::string& tok : {std::string("0"), std::string("\"off\""), std::string("false")}) {
        SCOPED_TRACE(tok);
        const std::string coord_path = writeFile(tmp.join("coord_false_" + tok + ".yaml"),
            "coordinator:\n  useMarketMaking: " + tok + "\n  useSpreadArbitrage: false\n  use_signal_aggregator: true\n");
        UftFutuMmStrategy s(makeUid("p0_mm0").c_str());
        P0AssemblerTestAccess::setup(s, coord_path, "", codes);
        FutuModuleAssembler::assemble(s, &ctx);
        EXPECT_FALSE(P0AssemblerTestAccess::mm(s));
        EXPECT_EQ(P0AssemblerTestAccess::coord(s)->getConfig().use_market_making,
                  P0AssemblerTestAccess::mm(s));
        EXPECT_EQ(P0AssemblerTestAccess::quoters(s), 0u);
        EXPECT_EQ(P0AssemblerTestAccess::spreadOpts(s), 0u);
        EXPECT_FALSE(P0AssemblerTestAccess::aborted(s));
    }
}

TEST_F(P0AssemblerGuards, MarketMakingEnabledWithEmptyQuotableContractsFailsClosed)
{
    NullMockUftCtx ctx;
    TempDir tmp;
    const std::string coord_path = writeFile(tmp.join("coord_mm_num1.yaml"),
        "coordinator:\n"
        "  useMarketMaking: 1\n"
        "  useSpreadArbitrage: false\n"
        "  use_signal_aggregator: true\n");

    // 场景: 最终 MM 开关为 true, 但装配输入合约表为空 -> 建不出任何 quoter / spread_optimizer -> 统一 fail-closed
    {
        UftFutuMmStrategy s(makeUid("p0_mmempty").c_str());
        P0AssemblerTestAccess::setup(s, coord_path, "", {});
        FutuModuleAssembler::assemble(s, &ctx);

        ASSERT_NE(P0AssemblerTestAccess::coord(s), nullptr);
        EXPECT_TRUE(P0AssemblerTestAccess::coord(s)->getConfig().use_market_making);
        EXPECT_TRUE(P0AssemblerTestAccess::mm(s));
        EXPECT_EQ(P0AssemblerTestAccess::quoters(s), 0u);
        EXPECT_EQ(P0AssemblerTestAccess::spreadOpts(s), 0u);
        EXPECT_TRUE(P0AssemblerTestAccess::aborted(s)) << "MM=true 但 quoters 为空必须置 _startup_aborted";
        EXPECT_TRUE(s.testIsTradingHalted()) << "统一 fail-closed 尾部必须硬停 RiskMonitor";
        EXPECT_FALSE(s.testCanQuote()) << "统一 fail-closed 尾部必须将报价相位置 RISK_HALTED";
    }

    // 对照: 同一 coord yaml (数字 1), 合约表非空则正常建 quoter 且不中止
    {
        UftFutuMmStrategy s(makeUid("p0_mmok").c_str());
        P0AssemblerTestAccess::setup(s, coord_path, "", {"SHFE.ag2702"});
        FutuModuleAssembler::assemble(s, &ctx);
        EXPECT_FALSE(P0AssemblerTestAccess::aborted(s));
        EXPECT_TRUE(P0AssemblerTestAccess::mm(s));
        EXPECT_EQ(P0AssemblerTestAccess::quoters(s), 1u);
    }
}

namespace
{

std::string makeArbYaml(const std::string& l1, const std::string& l2,
                        const std::string& l1b, const std::string& l2b,
                        const std::string& l1c, const std::string& l2c)
{
    // ec_pair/ag_pair 故意省略 maxPosition 与 entryZScore/stopLossZ/stopLossPct/addSafetyRatio,
    // 验证 loader maxPosition=10.0 与 statistical 全局默认继承; override_pair 验证 pair 显式覆盖仍优先。
    return std::string("spread_arbitrage:\n") +
        "  enabled: true\n"
        "  primaryStrategy: mean_reversion\n"
        "  maxPairs: 10\n"
        "  maxTotalPosition: 42.0\n"
        "  statistical:\n"
        "    meanReversion:\n"
        "      entryZThreshold: 1.85\n"
        "      exitZThreshold: 0.41\n"
        "      stopLossZ: 2.7\n"
        "      addSafetyRatio: 0.65\n"
        "    trendFollowing:\n"
        "      stopLossPct: 0.033\n"
        "      maxTrendBars: 66\n"
        "  pairs:\n" +
        "    - id: ec_pair\n      leg1: \"" + l1 + "\"\n      leg2: \"" + l2 + "\"\n      ratio: 1.25\n" +
        "    - id: ag_pair\n      leg1: \"" + l1b + "\"\n      leg2: \"" + l2b + "\"\n"
        "      grid:\n        shadow: false\n        gridLot: 2.5\n" +
        "    - id: override_pair\n      leg1: \"" + l1c + "\"\n      leg2: \"" + l2c + "\"\n"
        "      maxPosition: 33.0\n      stopLossZ: 5.5\n      entryZScore: 2.25\n";
}

} // namespace

TEST_F(P0AssemblerGuards, ArbNormalizedLegsPreserveDefaultsStatisticalInheritanceAndNoExtraZscoreSlots)
{
    TempDir tmp;
    const std::string three_yaml = writeFile(tmp.join("arb_three.yaml"),
        makeArbYaml("INE.ec.ec2701", "INE.ec.2612",
                    "SHFE.ag.ag2702", "SHFE.ag.ag2706",
                    "INE.ec.ec2607", "INE.ec.2609"));
    const std::string two_yaml = writeFile(tmp.join("arb_two.yaml"),
        makeArbYaml("INE.ec2701", "INE.ec2612",
                    "SHFE.ag2702", "SHFE.ag2706",
                    "INE.ec2607", "INE.ec2609"));

    SpreadArbitrageManager norm_mgr;
    ASSERT_TRUE(FutuModuleAssembler::loadNormalizedArbConfig(norm_mgr, three_yaml));
    ASSERT_TRUE(norm_mgr.isEnabled());
    ASSERT_EQ(norm_mgr.getPairCount(), 3u);
    // 旧 remove+add 重建会让被归一 pair 的 _pair_zscore_idx 残留旧映射且 cache 多一个废弃槽
    EXPECT_EQ(norm_mgr.getPairZscoreIndexCount(), 3u);
    EXPECT_EQ(norm_mgr.getPairZscoreCacheSize(), 3u);
    EXPECT_EQ(norm_mgr.getPairZscoreIndexCount(), norm_mgr.getPairCount());

    SpreadArbitrageManager two_mgr;
    ASSERT_TRUE(two_mgr.loadConfig(two_yaml));
    ASSERT_EQ(two_mgr.getPairCount(), 3u);

    const std::vector<std::string> pids = {"ec_pair", "ag_pair", "override_pair"};
    for (const auto& pid : pids) {
        SCOPED_TRACE(pid);
        const SpreadPairConfig* a = norm_mgr.getPairConfig(pid);
        const SpreadPairConfig* b = two_mgr.getPairConfig(pid);
        ASSERT_NE(a, nullptr);
        ASSERT_NE(b, nullptr);
        expectPairConfigEq(*a, *b);
    }

    const SpreadPairConfig* ec = norm_mgr.getPairConfig("ec_pair");
    ASSERT_NE(ec, nullptr);
    EXPECT_EQ(ec->leg1_code, "INE.ec2701");
    EXPECT_EQ(ec->leg2_code, "INE.ec2612");
    EXPECT_DOUBLE_EQ(ec->max_spread_position, 10.0) << "loader 默认 maxPosition=10.0 (不是结构体默认 20.0)";
    EXPECT_DOUBLE_EQ(ec->stop_loss_z, 2.7) << "应继承 statistical.meanReversion.stopLossZ=2.7 (不是编译默认 4.0)";
    EXPECT_DOUBLE_EQ(ec->entry_z_threshold, 1.85);
    EXPECT_DOUBLE_EQ(ec->exit_z_threshold, 0.41);
    EXPECT_DOUBLE_EQ(ec->stop_loss_pct, 0.033);
    EXPECT_EQ(ec->max_trend_bars, 66u);
    EXPECT_DOUBLE_EQ(ec->add_safety_ratio, 0.65);
    EXPECT_DOUBLE_EQ(ec->leg1_ratio, 1.25);

    const SpreadPairConfig* ov = norm_mgr.getPairConfig("override_pair");
    ASSERT_NE(ov, nullptr);
    EXPECT_EQ(ov->leg1_code, "INE.ec2607");
    EXPECT_EQ(ov->leg2_code, "INE.ec2609");
    EXPECT_DOUBLE_EQ(ov->max_spread_position, 33.0);
    EXPECT_DOUBLE_EQ(ov->stop_loss_z, 5.5);
    EXPECT_DOUBLE_EQ(ov->entry_z_threshold, 2.25);
    EXPECT_DOUBLE_EQ(ov->stop_loss_pct, 0.033) << "未显式配置的 stopLossPct 仍继承 statistical.trendFollowing 默认";

    // 非法裸码腿: 预归一返回 false, 且不产生半解析 pair
    const std::string bad_yaml = writeFile(tmp.join("arb_bad.yaml"),
        "spread_arbitrage:\n  enabled: true\n  pairs:\n"
        "    - id: bad_p\n      leg1: \"ec2701\"\n      leg2: \"INE.ec2612\"\n");
    SpreadArbitrageManager bad_mgr;
    EXPECT_FALSE(FutuModuleAssembler::loadNormalizedArbConfig(bad_mgr, bad_yaml));
    EXPECT_EQ(bad_mgr.getPairCount(), 0u);
}

TEST_F(P0AssemblerGuards, FullAssemblerArbPathUsesPreNormalizedSingleLoader)
{
    NullMockUftCtx ctx;
    TempDir tmp;
    const std::string coord_path = writeFile(tmp.join("coord_mm_arb.yaml"),
        "coordinator:\n"
        "  useMarketMaking: true\n"
        "  useSpreadArbitrage: true\n"
        "  useAsyncArbThread: false\n"
        "  use_signal_aggregator: true\n");
    const std::string arb_path = writeFile(tmp.join("arb_asm_three.yaml"),
        makeArbYaml("INE.ec.ec2701", "INE.ec.ec2612",
                    "SHFE.ag.ag2702", "SHFE.ag.ag2706",
                    "INE.ec.2607", "INE.ec.2610"));

    UftFutuMmStrategy s(makeUid("p0_arbasm").c_str());
    P0AssemblerTestAccess::setup(s, coord_path, arb_path, {"INE.ec2701", "INE.ec2612", "SHFE.ag2702"});
    FutuModuleAssembler::assemble(s, &ctx);

    ASSERT_FALSE(P0AssemblerTestAccess::aborted(s));
    EXPECT_TRUE(P0AssemblerTestAccess::mm(s));
    EXPECT_TRUE(P0AssemblerTestAccess::arb(s));
    EXPECT_EQ(P0AssemblerTestAccess::quoters(s), 3u);

    SpreadArbitrageManager* mgr = P0AssemblerTestAccess::arbMgr(s);
    ASSERT_NE(mgr, nullptr);
    EXPECT_TRUE(mgr->isEnabled());
    EXPECT_EQ(mgr->getPairCount(), 3u);
    EXPECT_EQ(mgr->getPairZscoreIndexCount(), 3u);
    EXPECT_EQ(mgr->getPairZscoreCacheSize(), 3u);

    const SpreadPairConfig* ec = mgr->getPairConfig("ec_pair");
    ASSERT_NE(ec, nullptr);
    EXPECT_EQ(ec->leg1_code, "INE.ec2701");
    EXPECT_EQ(ec->leg2_code, "INE.ec2612");
    EXPECT_DOUBLE_EQ(ec->max_spread_position, 10.0);
    EXPECT_DOUBLE_EQ(ec->stop_loss_z, 2.7);
    EXPECT_DOUBLE_EQ(ec->entry_z_threshold, 1.85);

    const SpreadPairConfig* ov = mgr->getPairConfig("override_pair");
    ASSERT_NE(ov, nullptr);
    EXPECT_EQ(ov->leg1_code, "INE.ec2607");
    EXPECT_EQ(ov->leg2_code, "INE.ec2610");

    // assembler 装配路径非法腿码 -> 仅关套利 (arb fail-closed), 不杀正常做市主策略 (与既有契约一致)
    const std::string bad_arb = writeFile(tmp.join("arb_asm_bad.yaml"),
        "spread_arbitrage:\n  enabled: true\n  pairs:\n"
        "    - id: bad_p\n      leg1: \"INE.ec.ec2701\"\n      leg2: \"bad_leg\"\n");
    UftFutuMmStrategy s_bad(makeUid("p0_arbbad").c_str());
    P0AssemblerTestAccess::setup(s_bad, coord_path, bad_arb, {"INE.ec2701"});
    FutuModuleAssembler::assemble(s_bad, &ctx);
    SpreadArbitrageManager* bm = P0AssemblerTestAccess::arbMgr(s_bad);
    ASSERT_NE(bm, nullptr);
    EXPECT_FALSE(bm->isEnabled());
    EXPECT_FALSE(bm->getConfig().enabled);
    EXPECT_FALSE(P0AssemblerTestAccess::aborted(s_bad));
}
