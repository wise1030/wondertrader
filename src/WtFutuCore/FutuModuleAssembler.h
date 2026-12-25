/*!
 * \file FutuModuleAssembler.h
 * \brief 5A-3 (v7.5): 业务模块装配器
 *
 * 从 UftFutuMmStrategy 剥离的模块创建/配置/依赖注入逻辑
 * (原 initBusinessModules)。friend 访问策略私有成员。
 */
#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace wtp
{
class IUftStraCtx;
}

namespace futu
{

class UftFutuMmStrategy;
class SpreadArbitrageManager;
class StrategyCoordinator;

class FutuModuleAssembler
{
public:
    /// 创建并接线全部业务模块 (coordinator/portfolio/quoter/risk/arb/...)
    static void assemble(UftFutuMmStrategy& s, wtp::IUftStraCtx* ctx);

    /// 合约信息加载 (session 缓存/收盘时间推导/乘数tick回填, 须在 assemble 前)
    static void loadContractInfos(UftFutuMmStrategy& s, wtp::IUftStraCtx* ctx);

    /// B-1 / D1-02b: 先把 pair leg1/leg2 在 variant 内归一化为两段码, 再走唯一 loadConfigVariant 解析主体,
    /// 完整保留 maxPosition=10 默认与 statistical.* 全局默认继承 (非法腿码返回 false, 不修改 mgr 配置)。
    static bool loadNormalizedArbConfig(SpreadArbitrageManager& mgr, const std::string& arb_cfg_path);

private:
    // P0 装配守卫单测受控观测通道 (仅 test_p0_assembler_guards.cpp 调用, 生产零调用; 不新增数据成员)
    friend struct P0AssemblerTestAccess;
    static void testSetupForAssemble(UftFutuMmStrategy& s, const std::string& coord_path,
                                     const std::string& arb_path,
                                     const std::vector<std::string>& codes);
    static bool testStartupAborted(const UftFutuMmStrategy& s);
    static bool testModuleMarketMaking(const UftFutuMmStrategy& s);
    static bool testModuleSpreadArb(const UftFutuMmStrategy& s);
    static size_t testQuoterCount(const UftFutuMmStrategy& s);
    static size_t testSpreadOptimizerCount(const UftFutuMmStrategy& s);
    static StrategyCoordinator* testCoordinator(UftFutuMmStrategy& s);
    static SpreadArbitrageManager* testArbManager(UftFutuMmStrategy& s);
};

} // namespace futu
