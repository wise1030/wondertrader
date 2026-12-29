/*!
 * \file test_hot_param_hardening.cpp
 * \brief 热参边界规格（hotLiveSpecs 单一来源）与 crossCheckIssues 交叉校验单元测试
 *
 * 原 yaml 文件解析/漂移摘要测试随旧 yaml watcher 方案删除；当前边界与交叉校验全部由 live 执行器复用。
 */
#include "../WtFutuCore/config/FutuHotParamManager.h"
#include "../WtFutuCore/config/FutuHotParamLive.h"
#include "../WtFutuCore/config/FutuConfig.h"
#include "gtest/gtest.h"

#include <limits>
#include <string>
#include <vector>

using namespace futu;

namespace
{
FutuHotParamManager::HotCrossCheckInput makeDefaultInput()
{
    FutuHotParamManager::HotCrossCheckInput in{};
    in.ofi_weight = 0.35;
    in.trade_weight = 0.25;
    in.book_imbalance_weight = 0.20;
    in.momentum_weight = 0.15;
    in.lead_lag_weight = 0.05;
    in.base_qty = 10.0;
    in.level_qty_multiplier = 0.7;
    in.num_levels = 2;
    in.obligation_level = 1;
    in.scout_qty = 1.0;
    in.obligation_min_qty = 10.0;
    in.portfolio_max_delta = 30.0;
    in.contract_max_delta = 30.0;
    in.contract_max_positions = nullptr;
    in.max_spread_mult = 3.0;
    in.min_spread_mult = 1.0;
    in.confidence_weight_min = 0.3;
    in.confidence_weight_max = 1.0;
    return in;
}
} // namespace

TEST(HotParamBounds, BaseSpreadAlignedWithParamSpec)
{
    EXPECT_DOUBLE_EQ(hotLiveSpecs()[HP_BASE_SPREAD].lo, param_spec::BASE_SPREAD.min_val);
    EXPECT_DOUBLE_EQ(hotLiveSpecs()[HP_BASE_SPREAD].hi, param_spec::BASE_SPREAD.max_val);
    EXPECT_FALSE(isHotParamValueInBounds(HP_BASE_SPREAD, 30.0));
    EXPECT_FALSE(isHotParamValueInBounds(HP_BASE_SPREAD, 0.4));
    EXPECT_TRUE(isHotParamValueInBounds(HP_BASE_SPREAD, 3.5));
    EXPECT_TRUE(isHotParamValueInBounds(HP_BASE_SPREAD, 0.5));
    EXPECT_TRUE(isHotParamValueInBounds(HP_BASE_SPREAD, 20.0));
}

TEST(HotParamBounds, ProtectTicksRejectsZeroAndSubHalfTick)
{
    EXPECT_FALSE(isHotParamValueInBounds(HP_PROTECT_TICKS, 0.0));
    EXPECT_FALSE(isHotParamValueInBounds(HP_PROTECT_TICKS, 0.4));
    EXPECT_TRUE(isHotParamValueInBounds(HP_PROTECT_TICKS, 0.5));
    EXPECT_TRUE(isHotParamValueInBounds(HP_PROTECT_TICKS, 1.0));
}

TEST(HotParamBounds, StickyThresholdRejectsZero)
{
    EXPECT_FALSE(isHotParamValueInBounds(HP_STICKY_THRESHOLD, 0.0));
    EXPECT_FALSE(isHotParamValueInBounds(HP_STICKY_THRESHOLD, 0.005));
    EXPECT_TRUE(isHotParamValueInBounds(HP_STICKY_THRESHOLD, 0.01));
    EXPECT_TRUE(isHotParamValueInBounds(HP_STICKY_THRESHOLD, 5.0));
}

TEST(HotParamBounds, PhiDomainCoversFullValidatorRange)
{
    EXPECT_FALSE(isHotParamValueInBounds(HP_PHI, 0.005));
    EXPECT_TRUE(isHotParamValueInBounds(HP_PHI, 0.01));
    EXPECT_TRUE(isHotParamValueInBounds(HP_PHI, 1.5));
    EXPECT_TRUE(isHotParamValueInBounds(HP_PHI, 2.0));
    EXPECT_FALSE(isHotParamValueInBounds(HP_PHI, 2.5));
}

TEST(HotParamBounds, MaxDeltaRejectsZeroAndHuge)
{
    EXPECT_FALSE(isHotParamValueInBounds(HP_MAX_DELTA, 0.0));
    EXPECT_FALSE(isHotParamValueInBounds(HP_MAX_DELTA, -5.0));
    EXPECT_FALSE(isHotParamValueInBounds(HP_MAX_DELTA, 1e9));
    EXPECT_TRUE(isHotParamValueInBounds(HP_MAX_DELTA, 30.0));
}

TEST(HotParamBounds, NonFiniteAndBadIndexRejected)
{
    const double nanV = std::numeric_limits<double>::quiet_NaN();
    const double infV = std::numeric_limits<double>::infinity();
    EXPECT_FALSE(isHotParamValueInBounds(HP_PHI, nanV));
    EXPECT_FALSE(isHotParamValueInBounds(HP_PHI, infV));
    EXPECT_FALSE(isHotParamValueInBounds(HP_PHI, -infV));
    EXPECT_FALSE(isHotParamValueInBounds(-1, 0.5));
    EXPECT_FALSE(isHotParamValueInBounds(HP_COUNT, 0.5));
}
TEST(HotParamBounds, LevelStepAndBaseQtyLoaderRanges)
{
    EXPECT_FALSE(isHotParamValueInBounds(HP_LEVEL_STEP, 0.0));
    EXPECT_FALSE(isHotParamValueInBounds(HP_LEVEL_STEP, 200.0));
    EXPECT_TRUE(isHotParamValueInBounds(HP_LEVEL_STEP, 1.0));
    EXPECT_DOUBLE_EQ(hotLiveSpecs()[HP_BASE_QTY].hi, param_spec::BASE_QTY.max_val);
    EXPECT_FALSE(isHotParamValueInBounds(HP_BASE_QTY, 150.0));
    EXPECT_FALSE(isHotParamValueInBounds(HP_BASE_QTY, 0.0));
    EXPECT_TRUE(isHotParamValueInBounds(HP_BASE_QTY, 10.0));
}

TEST(HotParamBounds, ContractMaxDeltaSameAsPortfolioDelta)
{
    EXPECT_FALSE(isHotParamValueInBounds(HP_CONTRACT_MAX_DELTA, 0.0));
    EXPECT_FALSE(isHotParamValueInBounds(HP_CONTRACT_MAX_DELTA, 1e9));
    EXPECT_TRUE(isHotParamValueInBounds(HP_CONTRACT_MAX_DELTA, 30.0));
    EXPECT_DOUBLE_EQ(hotLiveSpecs()[HP_CONTRACT_MAX_DELTA].hi, hotLiveSpecs()[HP_MAX_DELTA].hi);
    EXPECT_DOUBLE_EQ(hotLiveSpecs()[HP_CONTRACT_MAX_DELTA].lo, hotLiveSpecs()[HP_MAX_DELTA].lo);
}

//==========================================================================
// crossCheckIssues 交叉复查检查项（当前 live 内核继续使用）
//==========================================================================

TEST(HotParamCrossCheck, DefaultConfigPassesClean)
{
    auto issues = FutuHotParamManager::crossCheckIssues(makeDefaultInput());
    EXPECT_TRUE(issues.empty()) << (issues.empty() ? "" : issues[0]);
}

TEST(HotParamCrossCheck, DetectsWeightSumDrift)
{
    auto in = makeDefaultInput();
    in.ofi_weight = 0.15; // sum = 0.8, 偏离 >0.1
    auto issues = FutuHotParamManager::crossCheckIssues(in);
    ASSERT_EQ(issues.size(), 1u);
    EXPECT_NE(issues[0].find("weights sum"), std::string::npos);
}

TEST(HotParamCrossCheck, DetectsInsufficientSideDepth)
{
    auto in = makeDefaultInput();
    in.base_qty = 4.0; // v2.1 单层主手数口径: main depth = round(base_qty) = 4 < obligationMinQty(10)
    in.num_levels = 5;              // 废弃层数/层乘数/scout 不再虚增主腿深度
    in.level_qty_multiplier = 0.95;
    in.scout_qty = 5.0;
    auto issues = FutuHotParamManager::crossCheckIssues(in);
    ASSERT_EQ(issues.size(), 1u);
    EXPECT_NE(issues[0].find("single-leg main depth"), std::string::npos);
}

TEST(HotParamCrossCheck, DetectsSoftLimitAboveHardCap)
{
    auto in = makeDefaultInput();
    std::vector<double> positions = {50.0, 60.0};
    in.contract_max_positions = &positions;
    in.portfolio_max_delta = 80.0; // > 任一合约 maxPosition
    auto issues = FutuHotParamManager::crossCheckIssues(in);
    ASSERT_EQ(issues.size(), 1u);
    EXPECT_NE(issues[0].find("portfolio_max_delta"), std::string::npos);

    // 恰好等于硬顶不算违规 (严格大于): 全部合约 maxPosition ≥ 软限时通过
    positions.clear();
    positions.push_back(60.0);
    in.portfolio_max_delta = 60.0;
    issues = FutuHotParamManager::crossCheckIssues(in);
    EXPECT_TRUE(issues.empty());

    // 未提供合约硬顶列表 (null): 跳过该检查
    in.portfolio_max_delta = 999.0;
    in.contract_max_positions = nullptr;
    issues = FutuHotParamManager::crossCheckIssues(in);
    EXPECT_TRUE(issues.empty());
}

TEST(HotParamCrossCheck, DetectsGlftIntervalInversions)
{
    auto in = makeDefaultInput();
    in.min_spread_mult = 4.0; // > max_spread_mult(3.0)
    auto issues = FutuHotParamManager::crossCheckIssues(in);
    ASSERT_EQ(issues.size(), 1u);
    EXPECT_NE(issues[0].find("clamp"), std::string::npos);

    in = makeDefaultInput();
    in.confidence_weight_min = 0.3;
    in.confidence_weight_max = 0.2; // min > max 反向
    issues = FutuHotParamManager::crossCheckIssues(in);
    ASSERT_EQ(issues.size(), 1u);
    EXPECT_NE(issues[0].find("插值反向"), std::string::npos);
}

TEST(HotParamCrossCheck, AggregatesMultipleIssues)
{
    auto in = makeDefaultInput();
    in.ofi_weight = 10.0;      // sum=10.75 偏离
    in.min_spread_mult = 5.0;  // 区间倒置
    auto issues = FutuHotParamManager::crossCheckIssues(in);
    EXPECT_EQ(issues.size(), 2u);
}

