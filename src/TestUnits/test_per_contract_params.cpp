#include "gtest/gtest/gtest.h"
#include "../WtFutuCore/config/FutuConfigLoader.h"
#include "../WtFutuCore/config/FutuConfig.h"
#include "../WtFutuCore/config/FutuHotParamManager.h"
#include "../WtFutuCore/config/FutuConfigAudit.h"
#include "../WTSUtils/WTSCfgLoader.h"
#include <cstdio>
#include <fstream>
#include <filesystem>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif
#include <string>
#include <unordered_map>
#include <vector>

using namespace futu;

namespace
{
std::string makeCfg(const std::string& c1Extra, const std::string& c2Extra, const std::string& qOverride = "")
{
    std::string baseQ = qOverride.empty()
        ? std::string("  baseSpread: 9.0\n  baseQty: 10.0\n")
        : qOverride;
    return std::string(
        "anchorCode: INE.ec2701\n"
        "isBacktest: true\n"
        "quoting:\n"
        "  numLevels: 2\n") + baseQ +
        "  scoutQty: 1.0\n"
        "  obligationMinQty: 10.0\n"
        "  obligationLevel: 0\n" +
        "contracts:\n" +
        "  - code: CZCE.MA701\n" + c1Extra + "\n" +
        "  - code: INE.ec2701\n" + c2Extra + "\n";
}

wtp::WTSVariant* parseY(const std::string& s)
{
    return WTSCfgLoader::load_from_content(s, true);
}
} // namespace

TEST(per_contract_quotes, LoaderParsesExplicitOverridesAndDefaults)
{
    ConfigAudit::instance().reset();
    wtp::WTSVariant* cfg = parseY(makeCfg("    baseSpread: 2.5\n    baseQty: 4.0", ""));
    ASSERT_NE(cfg, nullptr);
    FutuMmConfig mmCfg;
    std::vector<ContractInfo> infos;
    ASSERT_TRUE(FutuConfigLoader::load(cfg, mmCfg, infos, "test_pc_1"));
    ASSERT_EQ(infos.size(), 2u);
    EXPECT_DOUBLE_EQ(infos[0].base_spread, 2.5);
    EXPECT_DOUBLE_EQ(infos[0].base_qty, 4.0);
    EXPECT_DOUBLE_EQ(infos[1].base_spread, 0.0);
    EXPECT_DOUBLE_EQ(infos[1].base_qty, 0.0);
    cfg->release();
    ConfigAudit::instance().reset();
}

TEST(per_contract_quotes, OutOfRangeOverrideIgnored)
{
    ConfigAudit::instance().reset();
    // 0.3 < param_spec 下界 0.5 -> 忽略回退; -1.5 也忽略
    wtp::WTSVariant* cfg = parseY(makeCfg("    baseSpread: 0.3\n    baseQty: -2", "    baseSpread: -1.5"));
    ASSERT_NE(cfg, nullptr);
    FutuMmConfig mmCfg;
    std::vector<ContractInfo> infos;
    ASSERT_TRUE(FutuConfigLoader::load(cfg, mmCfg, infos, "test_pc_neg"));
    EXPECT_DOUBLE_EQ(infos[0].base_spread, 0.0);
    EXPECT_DOUBLE_EQ(infos[0].base_qty, 0.0);
    EXPECT_DOUBLE_EQ(infos[1].base_spread, 0.0);
    cfg->release();
    ConfigAudit::instance().reset();
}

// Item 3: loader 与热参边界一致 (0.5 通过, 0.49 拒绝)
TEST(per_contract_quotes, UnifiedBaseSpreadBounds)
{
    ConfigAudit::instance().reset();
    EXPECT_FALSE(param_spec::inRange(0.49, param_spec::BASE_SPREAD));
    EXPECT_TRUE(param_spec::inRange(0.5, param_spec::BASE_SPREAD));
    EXPECT_TRUE(param_spec::inRange(20.0, param_spec::BASE_SPREAD));
    EXPECT_FALSE(param_spec::inRange(20.1, param_spec::BASE_SPREAD));

    wtp::WTSVariant* ok = parseY(makeCfg("", "", "  baseSpread: 0.5\n  baseQty: 10.0\n"));
    FutuMmConfig m1;
    std::vector<ContractInfo> i1;
    ASSERT_TRUE(FutuConfigLoader::load(ok, m1, i1, "test_bound_ok"));
    EXPECT_DOUBLE_EQ(m1.quoting.base_spread, 0.5);
    ok->release();

    wtp::WTSVariant* bad = parseY(makeCfg("", "", "  baseSpread: 0.3\n  baseQty: 10.0\n"));
    FutuMmConfig m2;
    std::vector<ContractInfo> i2;
    EXPECT_FALSE(FutuConfigLoader::load(bad, m2, i2, "test_bound_bad"));
    bad->release();
    ConfigAudit::instance().reset();
}

// Item 4: 单位显式键 > camelCase > snake_case 别名
TEST(per_contract_quotes, UnitExplicitAndAliasKeys)
{
    ConfigAudit::instance().reset();
    std::string y = makeCfg("", "");
    // 注入 ticks 后缀键与 snake_case 键混合
    std::string mixed = "anchorCode: CZCE.MA701\nisBacktest: true\nquoting:\n"
                        "  numLevels: 2\n  baseSpreadTicks: 5.0\n  base_spread: 8.0\n"
                        "  baseQtyLots: 6.0\n  baseQty: 11.0\n"
                        "  scoutQty: 1.0\n  obligationMinQty: 5.0\n  obligationLevel: 0\n"
                        "contracts:\n  - code: CZCE.MA701\n";
    wtp::WTSVariant* cfg = parseY(mixed);
    ASSERT_NE(cfg, nullptr);
    FutuMmConfig mm;
    std::vector<ContractInfo> infos;
    ASSERT_TRUE(FutuConfigLoader::load(cfg, mm, infos, "test_alias"));
    EXPECT_DOUBLE_EQ(mm.quoting.base_spread, 5.0); // ticks 后缀优先于 snake_case
    EXPECT_DOUBLE_EQ(mm.quoting.base_qty, 6.0);    // baseQtyLots 优先于 baseQty
    cfg->release();
    ConfigAudit::instance().reset();
}

// Item 2: 四级优先级 per-合约热参 > per-合约静态 > 全局热参
TEST(per_contract_quotes, FourLevelPriorityChain)
{
    std::unordered_map<std::string, std::pair<double, double>> staticOv;
    staticOv["CZCE.MA701"] = {3.0, 5.0};
    std::unordered_map<std::string, std::pair<double, double>> hotOv;
    hotOv["CZCE.MA701"] = {2.2, 0.0}; // 热参只覆盖 baseSpread

    auto r1 = FutuHotParamManager::resolveQuotingParams(staticOv, "CZCE.MA701", hotOv, 9.0, 10.0);
    EXPECT_DOUBLE_EQ(r1.first, 2.2);  // 热参键胜出
    EXPECT_DOUBLE_EQ(r1.second, 5.0); // 静态胜出 (热参未覆盖该字段)

    auto r2 = FutuHotParamManager::resolveQuotingParams(staticOv, "INE.ec2701", hotOv, 9.0, 10.0);
    EXPECT_DOUBLE_EQ(r2.first, 9.0);  // 未配置合约走全局热参
    EXPECT_DOUBLE_EQ(r2.second, 10.0);
}

// Item 5: baseParamsFile C++ 层 defaults 合并 (override 胜 base, 未覆盖键继承 base)
TEST(per_contract_quotes, BaseParamsFileMerge)
{
    ConfigAudit::instance().reset();
#ifdef _WIN32
    const long pid = static_cast<long>(_getpid());
#else
    const long pid = static_cast<long>(::getpid());
#endif
    const std::string basePath = (std::filesystem::temp_directory_path() /
                                  ("wt_ut_per_contract_params_" + std::to_string(pid) + "_base.yaml")).string();
    {
        std::ofstream f(basePath.c_str());
        f << "quoting:\n  numLevels: 2\n  baseSpread: 7.5\n  baseQty: 12.0\n"
             "  scoutQty: 1.0\n  obligationMinQty: 12.0\n  obligationLevel: 0\n";
    }
    std::string y = makeCfg("    baseSpread: 2.5", "");
    // 在 contracts 前插入 baseParamsFile
    std::string mergedY = "anchorCode: CZCE.MA701\nisBacktest: true\nbaseParamsFile: " + basePath + "\n" +
                          "quoting:\n  baseSpread: 4.5\n"
                          "contracts:\n  - code: CZCE.MA701\n    baseSpread: 2.5\n";
    // 注意 merge 时 override 的 quoting 只有 baseSpread, base 的 numLevels/scoutQty 等递归保留
    wtp::WTSVariant* cfg = parseY(mergedY);
    ASSERT_NE(cfg, nullptr);
    FutuMmConfig mm;
    std::vector<ContractInfo> infos;
    ASSERT_TRUE(FutuConfigLoader::load(cfg, mm, infos, "test_merge"));
    EXPECT_DOUBLE_EQ(mm.quoting.base_spread, 4.5); // strategy override 胜出
    EXPECT_DOUBLE_EQ(mm.quoting.base_qty, 12.0);   // 从 baseParamsFile 继承 (未被 10 默认覆盖)
    ASSERT_EQ(infos.size(), 1u);
    EXPECT_DOUBLE_EQ(infos[0].base_spread, 2.5);
    cfg->release();
    ::remove(basePath.c_str());
    ConfigAudit::instance().reset();
}

// Item 6: ConfigAudit 按源独立关闭 —— 第一个源 report 关闭后, 后加载的源仍完整审计
TEST(per_contract_quotes, ConfigAuditPerSourceClose)
{
    ConfigAudit::instance().reset();
    wtp::WTSVariant* r1 = parseY("anchorCode: a\nstrayA: 1\n");
    wtp::WTSVariant* r2 = parseY("anchorCode: b\nstrayB: 2\n");
    ASSERT_NE(r1, nullptr);
    ASSERT_NE(r2, nullptr);

    ConfigAudit::instance().beginSource("srcA.yaml", r1);
    ConfigAudit::instance().noteRead(r1, "anchorCode");
    ConfigAudit::instance().report("first"); // 报告 srcA, 只关闭 srcA

    // srcA 关闭后再来的读取应忽略, srcB 新源正常读取
    ConfigAudit::instance().noteRead(r1, "strayA"); // 应被忽略
    ConfigAudit::instance().beginSource("srcB.yaml", r2);
    ConfigAudit::instance().noteRead(r2, "anchorCode"); // strayB 未读 → srcB 应报 1 个 unknown

    auto uB = ConfigAudit::instance().unknownList("srcB.yaml");
    ASSERT_EQ(uB.size(), 1u);
    EXPECT_NE(uB[0].find("strayB"), std::string::npos) << uB[0];

    auto uA = ConfigAudit::instance().unknownList("srcA.yaml");
    EXPECT_EQ(uA.size(), 1u); // strayA 仍 unknown (report 后只读查询不丢)

    ConfigAudit::instance().report("second"); // 只报告未报告过的 srcB, 返回其 unknown 数=1
    ConfigAudit::instance().report("third");  // 已全部报告 → 返回 0

    r1->release();
    r2->release();
    ConfigAudit::instance().reset();
}

#include "../WtFutuCore/core/FutuPortfolio.h"

// 2026-12-22 实盘事故回归: intraday 重启 pos_bod 在 membin 加载前被快照为 0, 把持仓全额市值当今日亏损强平
TEST(per_contract_quotes, PosBodReanchorAfterMembinRestore)
{
    FutuPortfolio pf;
    pf.addContract("CZCE.MA701", 10.0, 1.0, 1.0, 100.0, 30.0, 0.0);
    pf.resetDailyPnl();              // session begin 时 position 还是 0 → pos_bod=0
    pf.markPositionRestorePending(); // 实盘 onSessionBegin 显式标记恢复待完成

    // membin 恢复本地空仓 -2 (未重锚前 anchor_valid=false, 必须触发 close_basis_invalid 降级)
    pf.setShadowFromEngine("CZCE.MA701", -2.0, 0.0, 0.0);
    EXPECT_TRUE(pf.hasInvalidCloseBasis());

    // onChannelReady 同步完成: pos_bod 重锚为 -2 (而非 0), preclose 尚未到时仍视为不可信
    pf.reanchorPosBodAfterSync();
    EXPECT_TRUE(pf.hasInvalidCloseBasis());

    // 昨收到位, last=3438, preclose=3410 → 日亏应为持仓隔夜变动 -560, 而非 -2*3438*10 = -68,760 全额市值
    pf.seedDayAnchor("CZCE.MA701", 3410.0);
    pf.markToMarket("CZCE.MA701", 3438.0);
    EXPECT_FALSE(pf.hasInvalidCloseBasis());
    EXPECT_NEAR(pf.getTotalPnL(), -560.0, 1e-6);
}
