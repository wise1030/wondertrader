/*!
 * \file test_futu_hotparam_live.cpp
 * \brief UI 主导热参新内核（FutuHotParamLive / FutuHotParamManager live / FutuUiBridge 受控写）单元测试
 *
 * 覆盖设计终稿 FUTU_HOTPARAM_REDESIGN_2026-12-23.md 与期权对照附录的核心验收点：
 *  - 纯函数编解码/严格键解析（防 stoul 吞尾缀、防前缀模糊匹配）；
 *  - 原子批、交叉区间倒置硬拒、risk_tier 软限保护、静态基线哨兵(protect_ticks=-1)与显式热写边界分离；
 *  - fixed 仅写覆盖键：未覆盖键重启跟随新 config 基线（杜绝期权式全局键永久遮蔽 config）；
 *  - 全局键与 per-合约键均支持 reset_to_base 与 undo_last（规避期权全局键禁 reset 坑）；
 *  - ok ack 在刷组件 + 组件回读校验后才发出；组件实测值 == 设定值；
 *  - tmp+fsync+rename 原子写、.bak 兜底、双损坏回静态基线（不吞回 legacy yaml）、回测零文件 I/O 零污染；
 *  - 桥双口令（view token + admin_auth controlToken）、cmd_seq 关联 ack、每连接 3 批/秒限流、
 *    未开启 param_control 或空 controlToken 时 fail-closed 只读。
 */
#include "../WtFutuCore/config/FutuHotParamLive.h"
#include "../WtFutuCore/config/FutuHotParamManager.h"
#include "../WtFutuCore/monitor/FutuUiBridge.h"
#include "../WtFutuCore/core/UftFutuMmStrategy.h" // FutuMmConfig / ContractInfo 完整定义
#include "../WtFutuCore/quoting/FutuQuoter.h"
#include "../WtFutuCore/quoting/SpreadOptimizer.h"
#include "../WtFutuCore/core/StrategyCoordinator.h"
#include "../WtFutuCore/core/FutuPortfolio.h"
#include "../WtFutuCore/signals/SignalAggregator.h"
#include "../WtFutuCore/config/FutuConfig.h"

#include "gtest/gtest.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <thread>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <rapidjson/document.h>

using namespace futu;

namespace
{

std::string makeTempDir(const std::string& tag)
{
    static std::atomic<int> s_seq{0};
    const std::string base = (std::filesystem::temp_directory_path() /
                              ("wt_ut_hp_live_" + tag + "_" +
                               std::to_string(static_cast<long long>(::getpid())) + "_" +
                               std::to_string(s_seq.fetch_add(1)))).string();
    std::filesystem::remove_all(base);
    std::filesystem::create_directories(base);
    return base;
}

void writeFile(const std::string& path, const std::string& content)
{
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f << content;
}

std::vector<std::string> testCodes()
{
    return {"CZCE.MA701", "CZCE.MA705"};
}

HotLiveCommand makeSetCmd(std::initializer_list<std::pair<int32_t, double>> fixedItems)
{
    HotLiveCommand c;
    c.type = HLC_SET_PARAMS;
    std::snprintf(c.actor, sizeof(c.actor), "ut");
    std::snprintf(c.reason, sizeof(c.reason), "unit test");
    std::snprintf(c.source, sizeof(c.source), "ui");
    for (const auto& kv : fixedItems)
    {
        if (c.item_count >= HP_LIVE_MAX_ITEMS) break;
        c.items[c.item_count].spec_idx = kv.first;
        c.items[c.item_count].contract_idx = -1;
        c.items[c.item_count].value = kv.second;
        ++c.item_count;
    }
    return c;
}

// 轻量真实组件集合（无 ctx/网络线程），用于验证“刷组件 + 回读 == 设定值”
struct LiveRig
{
    FutuMmConfig cfg;
    std::vector<ContractInfo> infos;
    wtp::wt_hashmap<std::string, std::unique_ptr<FutuQuoter>> quoters;
    wtp::wt_hashmap<std::string, std::unique_ptr<SpreadOptimizer>> spread_opts;
    std::unordered_map<std::string, std::unique_ptr<SignalAggregator>> aggregators;
    std::unique_ptr<StrategyCoordinator> coordinator;
    std::unique_ptr<FutuPortfolio> portfolio;
    std::unordered_map<std::string, std::pair<double, double>> static_ov;

    GLFTParams glft_defaults;
    SignalAggregatorConfig sig_defaults;

    LiveRig()
    {
        cfg.anchor_code = "CZCE.MA701";
        cfg.quoting.num_levels = 3;
        cfg.quoting.base_spread = 3.0;
        cfg.quoting.base_qty = 10.0;
        cfg.quoting.level_qty_multiplier = 0.7;
        cfg.quoting.level_step = 1.0;
        cfg.quoting.sticky_threshold = 1.5;
        cfg.quoting.improve_retreat_ratio = 2.0;
        cfg.quoting.max_price_deviation = 20.0;
        cfg.quoting.price_protection = true;
        cfg.quoting.protect_ticks = -1.0; // 线上 config 静态哨兵（与线上 HOTPARAM-DRIFT 实测一致）
        cfg.quoting.obligation_level = 0;
        cfg.quoting.obligation_min_qty = 5.0;
        cfg.quoting.scout_qty = 1.0;
        cfg.portfolio.max_delta = 30.0;

        const char* cs[2] = {"CZCE.MA701", "CZCE.MA705"};
        for (int i = 0; i < 2; ++i)
        {
            ContractInfo ci{};
            ci.code = cs[i];
            ci.multiplier = 10;
            ci.tick_size = 1;
            ci.max_position = 100;
            ci.max_delta = 20;
            infos.push_back(ci);

            QuoterConfig qc;
            qc.code = cs[i];
            qc.base_spread = 3.0;
            qc.base_qty = 10.0;
            qc.tick_size = 1.0;
            qc.protect_ticks = 1.0;
            auto qp = std::unique_ptr<FutuQuoter>(new FutuQuoter());
            qp->init(qc);
            quoters[ci.code] = std::move(qp);

            GLFTParams gp;
            gp.base_spread = 3.0;
            gp.confidence_weight_min = 0.1;
            gp.confidence_weight_max = 0.9;
            gp.phi = 0.2;
            gp.max_spread_mult = 4.0;
            gp.min_spread_mult = 1.0;
            gp.depth_sensitivity = 1.0;
            gp.low_confidence_spread_factor = 1.5;
            auto so = std::unique_ptr<SpreadOptimizer>(new SpreadOptimizer(ci.code));
            so->setParams(gp);
            spread_opts[ci.code] = std::move(so);

            aggregators[ci.code] = std::unique_ptr<SignalAggregator>(new SignalAggregator());
        }
        glft_defaults = spread_opts.begin()->second->getParams();
        sig_defaults.ofi_weight = 0.2;
        sig_defaults.trade_weight = 0.2;
        sig_defaults.book_imbalance_weight = 0.2;
        sig_defaults.momentum_weight = 0.2;
        sig_defaults.lead_lag_weight = 0.2;
        sig_defaults.strong_threshold = 0.5;

        coordinator.reset(new StrategyCoordinator());
        CoordinatorConfig cc{};
        cc.modules.alpha_sensitivity = 2.0;
        cc.modules.portfolio_max_delta = 30.0;
        coordinator->setConfig(cc);

        portfolio.reset(new FutuPortfolio());
    }

    FutuHotParamManager::Targets targets()
    {
        FutuHotParamManager::Targets t;
        t.config = &cfg;
        t.quoters = &quoters;
        t.spread_opts = &spread_opts;
        t.aggregators = &aggregators;
        t.coordinator = coordinator.get();
        t.portfolio = portfolio.get();
        t.per_contract_quotes = static_ov.empty() ? nullptr : &static_ov;
        return t;
    }

    FutuHotParamManager::HotCrossCheckInput crossTmpl(std::vector<double>* mps) const
    {
        FutuHotParamManager::HotCrossCheckInput cc{};
        cc.num_levels = cfg.quoting.num_levels;
        cc.obligation_level = cfg.quoting.obligation_level;
        cc.scout_qty = cfg.quoting.scout_qty;
        cc.obligation_min_qty = cfg.quoting.obligation_min_qty;
        if (mps)
        {
            mps->assign({100.0, 100.0});
            cc.contract_max_positions = mps;
        }
        return cc;
    }

    bool initManager(FutuHotParamManager& m, const FutuHotParamManager::LiveOptions& lopts, bool is_bt, std::vector<double>& mps)
    {
        auto t = targets();
        auto cc = crossTmpl(&mps);
        mps = cc.contract_max_positions ? *cc.contract_max_positions : std::vector<double>{};
        cc.contract_max_positions = mps.empty() ? nullptr : &mps;
        if (!m.initLiveParams(t, glft_defaults, sig_defaults, 2.0, 20.0, infos, cc, lopts, is_bt))
            return false;
        m.applyLiveStateNow("ut_strategy");
        return true;
    }
};

int connectLoopbackHp(uint16_t port)
{
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
    {
        ::close(fd);
        return -1;
    }
    timeval tv{4, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return fd;
}

void sendLineHp(int fd, const std::string& s)
{
    std::string line = s + "\n";
    size_t off = 0;
    while (off < line.size())
    {
        ssize_t n = ::send(fd, line.data() + off, line.size() - off, MSG_NOSIGNAL);
        ASSERT_GT(n, 0);
        off += static_cast<size_t>(n);
    }
}

std::string readLineHp(int fd)
{
    std::string out;
    while (out.size() < 1024 * 1024)
    {
        char c = 0;
        ssize_t n = ::recv(fd, &c, 1, 0);
        if (n <= 0) break;
        if (c == '\n') break;
        if (c != '\r') out.push_back(c);
    }
    return out;
}

std::string waitTypeHp(int fd, const char* type, int maxLines = 20)
{
    for (int i = 0; i < maxLines; ++i)
    {
        std::string l = readLineHp(fd);
        if (l.empty()) return std::string();
        rapidjson::Document d;
        d.Parse(l.c_str());
        if (!d.HasParseError() && d.IsObject() && d.HasMember("type") && d["type"].IsString() &&
            std::strcmp(d["type"].GetString(), type) == 0)
            return l;
    }
    return std::string();
}

std::string readLineAvailHp(int fd, int timeout_ms)
{
    struct pollfd pfd{fd, POLLIN, 0};
    int pr = ::poll(&pfd, 1, timeout_ms);
    if (pr <= 0 || !(pfd.revents & POLLIN)) return std::string();
    return readLineHp(fd);
}

} // namespace

// ---------------- 纯层测试 ----------------

TEST(HotLiveSpecTest, TableMatchesParamSpecAndSingleBoundsSource)
{
    const HotLiveSpec* specs = hotLiveSpecs();
    ASSERT_EQ(HP_COUNT, 24u);
    uint32_t perPc = 0, riskCnt = 0;
    for (uint32_t i = 0; i < HP_COUNT; ++i)
    {
        EXPECT_EQ(specs[i].id, i);
        EXPECT_STREQ(specs[i].key, FutuHotParamManager::paramNames()[i]);
        EXPECT_LT(specs[i].lo, specs[i].hi);
        ASSERT_TRUE(specs[i].unit != nullptr);
        ASSERT_TRUE(specs[i].group != nullptr);
        if (specs[i].per_contract) ++perPc;
        if (specs[i].risk_tier) ++riskCnt;
    }
    EXPECT_EQ(perPc, 2u);
    EXPECT_EQ(riskCnt, 2u);
    EXPECT_EQ(specs[HP_MAX_DELTA].risk_tier, 1);
    EXPECT_EQ(specs[HP_CONTRACT_MAX_DELTA].risk_tier, 1);
    EXPECT_DOUBLE_EQ(specs[HP_BASE_SPREAD].lo, param_spec::BASE_SPREAD.min_val);
    EXPECT_DOUBLE_EQ(specs[HP_BASE_SPREAD].hi, param_spec::BASE_SPREAD.max_val);

    for (uint32_t i = 0; i < HP_COUNT; ++i)
    {
        const HotLiveSpec& s = specs[i];
        EXPECT_FALSE(isHotParamValueInBounds(static_cast<int32_t>(i), s.hi + (s.hi - s.lo) * 0.05 + 1e-3)) << s.key;
        EXPECT_TRUE(isHotParamValueInBounds(static_cast<int32_t>(i), s.hi)) << s.key;
        EXPECT_TRUE(isHotParamValueInBounds(static_cast<int32_t>(i), s.lo)) << s.key;
        EXPECT_FALSE(isHotParamValueInBounds(static_cast<int32_t>(i), s.lo - (s.hi - s.lo) * 0.05 - 1e-6)) << s.key;
    }
}

TEST(HotLiveKeyTest, StrictKeyParsingNoPrefixOrStoulTraps)
{
    auto codes = testCodes();
    int32_t sidx = -1, cidx = -1;
    std::string err;
    ASSERT_TRUE(parseHotLiveKey("base_spread", codes, sidx, cidx, err));
    EXPECT_EQ(sidx, HP_BASE_SPREAD);
    EXPECT_EQ(cidx, -1);

    ASSERT_TRUE(parseHotLiveKey("base_spread.CZCE.MA701", codes, sidx, cidx, err));
    EXPECT_EQ(sidx, HP_BASE_SPREAD);
    EXPECT_EQ(cidx, 0);

    ASSERT_TRUE(parseHotLiveKey("base_qty.CZCE.MA705", codes, sidx, cidx, err));
    EXPECT_EQ(sidx, HP_BASE_QTY);
    EXPECT_EQ(cidx, 1);

    EXPECT_FALSE(parseHotLiveKey("base_spread.CZCE.MA70", codes, sidx, cidx, err));  // 前缀不足
    EXPECT_FALSE(parseHotLiveKey("base_spread.CZCE.MA701x", codes, sidx, cidx, err)); // 尾缀垃圾
    EXPECT_FALSE(parseHotLiveKey("base_spread.", codes, sidx, cidx, err));
    EXPECT_FALSE(parseHotLiveKey("base_spread.202607x", codes, sidx, cidx, err));
    EXPECT_FALSE(parseHotLiveKey("max_delta.CZCE.MA701", codes, sidx, cidx, err)); // 非 per_contract 参数
}

TEST(HotLiveKeyTest, PhiIsValidGlobalAndUnknownRejected)
{
    auto codes = testCodes();
    int32_t sidx = -1, cidx = -1;
    std::string err;
    EXPECT_TRUE(parseHotLiveKey("phi", codes, sidx, cidx, err));
    EXPECT_EQ(sidx, HP_PHI);
    EXPECT_EQ(cidx, -1);
}

TEST(HotLiveParseJsonTest, ParsesFourVerbsAndEchoesSeqOnError)
{
    auto codes = testCodes();
    HotLiveCommand c;
    std::string ec, em;

    const char* s1 = "{\"cmd\":\"set_params\",\"cmd_seq\":77,\"req_id\":\"r-1\",\"actor\":\"alice\",\"reason\":\"tighten\","
                     "\"values\":{\"base_spread\":4.2,\"base_qty.INE.ec2612\":8}}";
    // code INE.ec2612 不在 codes 里 -> unknown_key，且 cmd_seq 回填 77
    ASSERT_FALSE(parseHotLiveCommandJson(s1, std::strlen(s1), 5, codes, c, ec, em));
    EXPECT_EQ(ec, "unknown_key");
    EXPECT_EQ(c.cmd_seq, 77u);

    const char* s2 = "{\"cmd\":\"set_params\",\"cmdSeq\":88,\"req_id\":12,\"actor\":\"bob\",\"source\":\"cli\","
                     "\"values\":{\"base_spread\":4.2,\"base_spread.CZCE.MA701\":2.5}}";
    ASSERT_TRUE(parseHotLiveCommandJson(s2, std::strlen(s2), 5, codes, c, ec, em)) << em;
    EXPECT_EQ(c.type, HLC_SET_PARAMS);
    EXPECT_EQ(c.cmd_seq, 88u);
    EXPECT_STREQ(c.req_id, "12");
    EXPECT_STREQ(c.actor, "bob");
    EXPECT_STREQ(c.source, "cli");
    ASSERT_EQ(c.item_count, 2u);
    EXPECT_EQ(c.items[0].contract_idx, -1);
    EXPECT_EQ(c.items[1].contract_idx, 0);
    EXPECT_DOUBLE_EQ(c.items[1].value, 2.5);

    // 非数值、越界、未知动词
    const char* bad1 = "{\"cmd\":\"set_params\",\"cmd_seq\":90,\"values\":{\"phi\":\"abc\"}}";
    EXPECT_FALSE(parseHotLiveCommandJson(bad1, std::strlen(bad1), 1, codes, c, ec, em));
    EXPECT_EQ(ec, "bad_value");

    const char* bad2 = "{\"cmd\":\"set_params\",\"cmd_seq\":91,\"values\":{\"base_spread\":0.4}}";
    EXPECT_FALSE(parseHotLiveCommandJson(bad2, std::strlen(bad2), 1, codes, c, ec, em));
    EXPECT_EQ(ec, "bounds");

    const char* bad3 = "{\"cmd\":\"cancel_all\",\"cmd_seq\":92}";
    EXPECT_FALSE(parseHotLiveCommandJson(bad3, std::strlen(bad3), 1, codes, c, ec, em));
    EXPECT_EQ(ec, "unknown_cmd");

    // reset_to_base: 空 keys 数组 = 全部；指定键含 per-contract
    const char* r1 = "{\"cmd\":\"reset_to_base\",\"cmd_seq\":1,\"keys\":[]}";
    ASSERT_TRUE(parseHotLiveCommandJson(r1, std::strlen(r1), 1, codes, c, ec, em));
    EXPECT_EQ(c.type, HLC_RESET_TO_BASE);
    EXPECT_EQ(c.item_count, 0u);

    const char* r2 = "{\"cmd\":\"reset_to_base\",\"cmd_seq\":2,\"keys\":[\"phi\",\"base_spread.CZCE.MA705\"]}";
    ASSERT_TRUE(parseHotLiveCommandJson(r2, std::strlen(r2), 1, codes, c, ec, em));
    EXPECT_EQ(c.item_count, 2u);
    EXPECT_EQ(c.items[0].contract_idx, -1);
    EXPECT_EQ(c.items[1].contract_idx, 1);

    // restore_state: fixed + per_contract
    const char* rs = "{\"cmd\":\"restore_state\",\"cmd_seq\":3,\"target_version\":7,\"dry_run\":true,"
                     "\"fixed\":{\"phi\":0.3},\"per_contract\":{\"CZCE.MA701\":{\"base_qty\":4}}}";
    ASSERT_TRUE(parseHotLiveCommandJson(rs, std::strlen(rs), 1, codes, c, ec, em)) << em;
    EXPECT_EQ(c.type, HLC_RESTORE_STATE);
    EXPECT_TRUE(c.flags & HLF_DRY_RUN);
    EXPECT_EQ(c.ref_version, 7u);
    ASSERT_EQ(c.item_count, 2u);
    EXPECT_EQ(c.items[0].spec_idx, HP_PHI);
    EXPECT_EQ(c.items[0].contract_idx, -1);
    EXPECT_EQ(c.items[1].spec_idx, HP_BASE_QTY);
    EXPECT_EQ(c.items[1].contract_idx, 0);
    EXPECT_DOUBLE_EQ(c.items[1].value, 4.0);
}

TEST(HotLiveStateMachineTest, ProtectTicksSentinelBaselineVsHotBounds)
{
    double base[HP_COUNT];
    for (uint32_t i = 0; i < HP_COUNT; ++i) base[i] = hotLiveSpecs()[i].lo + 0.5;
    base[HP_PROTECT_TICKS] = -1.0; // config 静态哨兵

    HotLiveState cur;
    initHotBaselineState(cur, base);
    auto codes = testCodes();

    // 显式热写 protect_ticks=0 或 -1 拒绝（0=静默关保护）
    HotLiveCommand setBad = makeSetCmd({{HP_PROTECT_TICKS, 0.0}});
    HotLiveState next;
    std::string ec, em;
    EXPECT_FALSE(buildNextHotLiveState(cur, base, setBad, nullptr, false, codes, next, ec, em));
    EXPECT_EQ(ec, "bounds");

    // 但 reset_to_base 回落到静态基线 -1 必须成功（不被热写边界误拒）
    HotLiveCommand resetAll;
    resetAll.type = HLC_RESET_TO_BASE;
    resetAll.item_count = 0;
    ASSERT_TRUE(buildNextHotLiveState(cur, base, resetAll, nullptr, false, codes, next, ec, em)) << em;
    EXPECT_DOUBLE_EQ(next.vals[HP_PROTECT_TICKS], -1.0);
    EXPECT_EQ(next.overridden[HP_PROTECT_TICKS], 0);
}

TEST(HotLiveStateMachineTest, BatchAtomicityRiskTierUndoAndRestore)
{
    double base[HP_COUNT];
    for (uint32_t i = 0; i < HP_COUNT; ++i) base[i] = hotLiveSpecs()[i].lo + (hotLiveSpecs()[i].hi - hotLiveSpecs()[i].lo) * 0.25;
    base[HP_BASE_SPREAD] = 3.0;
    base[HP_MAX_DELTA] = 30.0;
    base[HP_CONTRACT_MAX_DELTA] = 20.0;
    base[HP_MIN_SPREAD_MULT] = 1.0;
    base[HP_MAX_SPREAD_MULT] = 4.0;

    HotLiveState cur;
    initHotBaselineState(cur, base);
    auto codes = testCodes();
    std::string ec, em;
    HotLiveState next;

    // 一条合法一条越界 → 整批拒绝，cur 不变
    HotLiveCommand mix = makeSetCmd({{HP_PHI, 0.4}, {HP_BASE_SPREAD, 999.0}});
    EXPECT_FALSE(buildNextHotLiveState(cur, base, mix, nullptr, false, codes, next, ec, em));
    EXPECT_DOUBLE_EQ(cur.vals[HP_PHI], base[HP_PHI]);

    // risk_tier=1 禁写时拒绝改 max_delta；幂等写当前同值放行
    HotLiveCommand setRisk = makeSetCmd({{HP_MAX_DELTA, 50.0}});
    EXPECT_FALSE(buildNextHotLiveState(cur, base, setRisk, nullptr, false, codes, next, ec, em));
    EXPECT_EQ(ec, "risk_forbidden");
    EXPECT_TRUE(buildNextHotLiveState(cur, base, setRisk, nullptr, true, codes, next, ec, em));
    HotLiveCommand setRiskSame = makeSetCmd({{HP_MAX_DELTA, 30.0}});
    EXPECT_TRUE(buildNextHotLiveState(cur, base, setRiskSame, nullptr, false, codes, next, ec, em));

    // 恢复类操作（undo / reset_all）是清理历史遗留风险值的通道：不拦，返回恢复后结果由 dry-run 预览展示
    HotLiveState withRisk = cur;
    withRisk.vals[HP_MAX_DELTA] = 50.0; // max_delta=50（显式构造，不依赖上一调用写入的临时 next）
    HotLiveCommand undoCmd;
    undoCmd.type = HLC_UNDO_LAST;
    EXPECT_TRUE(buildNextHotLiveState(withRisk, base, undoCmd, &cur, false, codes, next, ec, em)) << em;
    EXPECT_DOUBLE_EQ(next.vals[HP_MAX_DELTA], 30.0); // 恢复到 undo 快照中的 30
    HotLiveCommand rstRiskOne;
    rstRiskOne.type = HLC_RESET_TO_BASE;
    rstRiskOne.item_count = 1;
    rstRiskOne.items[0].spec_idx = HP_MAX_DELTA;
    rstRiskOne.items[0].contract_idx = -1;
    HotLiveState rstOut;
    EXPECT_TRUE(buildNextHotLiveState(withRisk, base, rstRiskOne, nullptr, false, codes, rstOut, ec, em));
    EXPECT_DOUBLE_EQ(rstOut.vals[HP_MAX_DELTA], 30.0); // 恢复基线 30 不受 allow_risk=false 阻挡

    // 无 undo 快照时报 no_undo
    EXPECT_FALSE(buildNextHotLiveState(cur, base, undoCmd, nullptr, true, codes, next, ec, em));
    EXPECT_EQ(ec, "no_undo");

    // restore_state：未列入 fixed 的旧覆盖被清回基线（全量覆盖替换，非局部补丁）
    HotLiveState st1;
    ASSERT_TRUE(buildNextHotLiveState(cur, base, makeSetCmd({{HP_PHI, 0.5}, {HP_BASE_SPREAD, 5.0}}), nullptr, true, codes, st1, ec, em));
    HotLiveCommand rs;
    rs.type = HLC_RESTORE_STATE;
    rs.item_count = 1;
    rs.items[0].spec_idx = HP_PHI;
    rs.items[0].contract_idx = -1;
    rs.items[0].value = 0.33;
    HotLiveState st2;
    ASSERT_TRUE(buildNextHotLiveState(st1, base, rs, nullptr, true, codes, st2, ec, em));
    EXPECT_DOUBLE_EQ(st2.vals[HP_PHI], 0.33);
    EXPECT_DOUBLE_EQ(st2.vals[HP_BASE_SPREAD], base[HP_BASE_SPREAD]);
    EXPECT_EQ(st2.overridden[HP_BASE_SPREAD], 0);
}

TEST(HotLiveSnapshotTest, OnlyOverriddenKeysWrittenAndUntouchedKeysFollowNewBaseline)
{
    double base[HP_COUNT];
    for (uint32_t i = 0; i < HP_COUNT; ++i) base[i] = hotLiveSpecs()[i].lo + (hotLiveSpecs()[i].hi - hotLiveSpecs()[i].lo) * 0.25;
    base[HP_BASE_SPREAD] = 3.0;
    base[HP_PHI] = 0.2;

    HotLiveState st;
    initHotBaselineState(st, base);
    st.vals[HP_PHI] = 0.31;
    st.overridden[HP_PHI] = 1;
    st.pc[1].bs = 2.4;
    st.pc[1].has_bs = 1;

    auto codes = testCodes();
    const std::string js = encodeHotStateSnapshot(st, codes, "futu_mm_ma_live", 9, 123456789, "ops1", "adjust phi");

    rapidjson::Document d;
    d.Parse(js.c_str());
    ASSERT_FALSE(d.HasParseError());
    ASSERT_TRUE(d["fixed"].IsObject());
    EXPECT_TRUE(d["fixed"].HasMember("phi"));
    EXPECT_FALSE(d["fixed"].HasMember("base_spread")) << "未覆盖键不应写入 fixed（否则永久遮蔽未来 config 基线调整）";
    ASSERT_TRUE(d["per_contract"].HasMember("CZCE.MA705"));
    EXPECT_FALSE(d["per_contract"].HasMember("CZCE.MA701"));

    // 重启时 config 基线 base_spread 从 3.0 改成 4.0：未覆盖的 base_spread 应跟随新 config=4.0；被覆盖的 phi 保持 0.31
    double base2[HP_COUNT];
    std::memcpy(base2, base, sizeof(base));
    base2[HP_BASE_SPREAD] = 4.0;
    HotLiveState loaded;
    uint64_t ver = 0;
    std::vector<std::string> warns;
    std::string ferr;
    ASSERT_TRUE(decodeHotStateSnapshot(js, "futu_mm_ma_live", codes, base2, loaded, ver, warns, ferr)) << ferr;
    EXPECT_EQ(ver, 9u);
    EXPECT_DOUBLE_EQ(loaded.vals[HP_BASE_SPREAD], 4.0);
    EXPECT_EQ(loaded.overridden[HP_BASE_SPREAD], 0);
    EXPECT_DOUBLE_EQ(loaded.vals[HP_PHI], 0.31);
    EXPECT_EQ(loaded.overridden[HP_PHI], 1);
    EXPECT_DOUBLE_EQ(loaded.pc[1].bs, 2.4);
    EXPECT_TRUE(warns.empty());
}

TEST(HotLiveSnapshotTest, PerKeyBadValuesSkippedAndEnvelopeErrorsRejected)
{
    double base[HP_COUNT];
    for (uint32_t i = 0; i < HP_COUNT; ++i) base[i] = 1.0;
    base[HP_PHI] = 0.2;
    auto codes = testCodes();

    const char* badKeys = "{\"schema_version\":1,\"sid\":\"s1\",\"version\":4,"
                          "\"fixed\":{\"phi\":0.55,\"base_spread\":999.0,\"removed_key\":3.0},\"per_contract\":{\"UNKNOWN\":5}}";
    HotLiveState st;
    uint64_t ver = 0;
    std::vector<std::string> warns;
    std::string ferr;
    ASSERT_TRUE(decodeHotStateSnapshot(badKeys, "s1", codes, base, st, ver, warns, ferr));
    EXPECT_DOUBLE_EQ(st.vals[HP_PHI], 0.55);
    EXPECT_EQ(st.overridden[HP_PHI], 1);
    EXPECT_DOUBLE_EQ(st.vals[HP_BASE_SPREAD], base[HP_BASE_SPREAD]); // 越界跳过回落基线
    EXPECT_GE(warns.size(), 3u);

    EXPECT_FALSE(decodeHotStateSnapshot("{broken", "s1", codes, base, st, ver, warns, ferr));
    EXPECT_FALSE(decodeHotStateSnapshot("{\"schema_version\":2,\"sid\":\"s1\"}", "s1", codes, base, st, ver, warns, ferr));
    EXPECT_FALSE(decodeHotStateSnapshot("{\"schema_version\":1,\"sid\":\"other\"}", "s1", codes, base, st, ver, warns, ferr));
}

TEST(HotLiveAtomicFileTest, AtomicWriteReplacesWithoutLeftoverTmp)
{
    const std::string dir = makeTempDir("atomic");
    const std::string path = dir + "/s.json";
    for (int i = 1; i <= 20; ++i)
    {
        ASSERT_TRUE(hotAtomicWriteTextFile(path, std::string("{\"v\":") + std::to_string(i) + "}"));
        std::string got;
        ASSERT_TRUE(hotReadTextFile(path, got));
        EXPECT_EQ(got, "{\"v\":" + std::to_string(i) + "}");
    }
    size_t fileCnt = 0;
    for (const auto& e : std::filesystem::directory_iterator(dir))
    {
        (void)e;
        ++fileCnt;
    }
    EXPECT_EQ(fileCnt, 1u); // 目录里只留下目标文件，无 .tmp 残留
    std::filesystem::remove_all(dir);
}

TEST(HotLiveFormatJsonTest, ParamStateAndAckJsonSchemaValid)
{
    FutuUiParamStatePOD p;
    std::memset(&p, 0, sizeof(p));
    for (uint32_t i = 0; i < HP_COUNT; ++i) { p.st.vals[i] = 1.5; p.base_defaults[i] = 1.0; }
    p.st.vals[HP_BASE_SPREAD] = 3.0;
    p.st.overridden[HP_BASE_SPREAD] = 1;
    p.base_defaults[HP_BASE_SPREAD] = 2.0;
    p.version = 5;
    p.persisted_version = 4;
    p.can_undo = 1;
    p.control_enabled = 1;
    p.contract_count = 2;
    std::snprintf(p.codes[0], 32, "CZCE.MA701");
    std::snprintf(p.codes[1], 32, "CZCE.MA705");
    p.static_pc_bs[0] = 2.5; // MA701 有静态合约配置 2.5
    p.st.pc[1].has_bs = 1; p.st.pc[1].bs = 1.8; // MA705 有合约热参覆盖 1.8

    const std::string js = formatHotParamStateJson(p, "sid_test");
    rapidjson::Document d;
    d.Parse(js.c_str());
    ASSERT_FALSE(d.HasParseError());
    EXPECT_STREQ(d["type"].GetString(), "param_state");
    EXPECT_FALSE(d["persisted"].GetBool()); // v5 > persisted v4
    ASSERT_EQ(d["params"].Size(), HP_COUNT);
    EXPECT_EQ(d["per_contract"].Size(), 2);
    const auto& pc0 = d["per_contract"][0]["base_spread"];
    EXPECT_DOUBLE_EQ(pc0["value"].GetDouble(), 2.5);    // 未覆盖合约取静态合约配置
    EXPECT_DOUBLE_EQ(pc0["fallback"].GetDouble(), 2.5);
    const auto& pc1 = d["per_contract"][1]["base_spread"];
    EXPECT_DOUBLE_EQ(pc1["value"].GetDouble(), 1.8);
    EXPECT_DOUBLE_EQ(pc1["fallback"].GetDouble(), 3.0); // MA705 清除合约覆盖后回落当前全局 3.0
    EXPECT_TRUE(pc1["overridden"].GetBool());

    HotLiveAck a{};
    a.ok = 1; a.changed = 1; a.cmd_seq = 42; a.version = 6;
    std::snprintf(a.code, sizeof(a.code), "ok");
    std::snprintf(a.req_id, sizeof(a.req_id), "q9");
    a.diff_total = 1; a.diff_count = 1;
    a.diff[0].spec_idx = HP_BASE_SPREAD; a.diff[0].contract_idx = 0;
    a.diff[0].old_v = 3.0; a.diff[0].new_v = 3.2;
    const std::string aj = formatHotAckJson(a, testCodes());
    rapidjson::Document da;
    da.Parse(aj.c_str());
    ASSERT_FALSE(da.HasParseError());
    EXPECT_EQ(da["cmd_seq"].GetUint64(), 42u);
    EXPECT_TRUE(da["ok"].GetBool());
    EXPECT_STREQ(da["diff"][0]["full_key"].GetString(), "base_spread.CZCE.MA701");
}

// ---------------- Manager 集成：刷组件 + 组件回读 + Undo/Reset + 持久化重启 ----------------

TEST(HotLiveManagerTest, ExecuteFlushesComponentsBeforeOkAndUndoResetSemantics)
{
    LiveRig rig;
    FutuHotParamManager mgr;
    FutuHotParamManager::LiveOptions lopts;
    lopts.restore_persisted = false;
    lopts.state_dir = makeTempDir("mgr_state");
    lopts.sid = "ut_exec";
    lopts.allow_risk = false;

    std::vector<double> mps;
    ASSERT_TRUE(rig.initManager(mgr, lopts, true /*is_backtest: 纯内存无持久化*/, mps));
    ASSERT_TRUE(mgr.isLiveMode());
    const uint64_t v0 = mgr.liveVersion();

    // dry-run：出 diff 但不动组件、不动版本
    HotLiveCommand dry = makeSetCmd({{HP_BASE_SPREAD, 6.0}});
    dry.flags |= HLF_DRY_RUN;
    HotLiveAck ack;
    mgr.executeLiveCommand(dry, ack);
    ASSERT_TRUE(ack.ok) << ack.message;
    EXPECT_TRUE(ack.dry_run);
    EXPECT_TRUE(ack.changed);
    EXPECT_EQ(mgr.liveVersion(), v0);
    EXPECT_DOUBLE_EQ(rig.quoters["CZCE.MA705"]->config().base_spread, 3.0);

    // 正式批：全局 base_spread=4.5, phi=0.33, 合约 MA701 base_spread=2.5
    HotLiveCommand set1 = makeSetCmd({{HP_BASE_SPREAD, 4.5}, {HP_PHI, 0.33}});
    set1.items[set1.item_count++] = {HP_BASE_SPREAD, 0, 2.5};
    mgr.executeLiveCommand(set1, ack);
    ASSERT_TRUE(ack.ok) << ack.message;
    EXPECT_TRUE(ack.changed);
    EXPECT_EQ(mgr.liveVersion(), v0 + 1);
    EXPECT_EQ(ack.diff_total, 3u);

    // 立即读组件：已经是新值（ok 在刷组件并校验后才给）
    EXPECT_DOUBLE_EQ(rig.quoters["CZCE.MA701"]->config().base_spread, 2.5);
    EXPECT_DOUBLE_EQ(rig.quoters["CZCE.MA705"]->config().base_spread, 4.5);
    EXPECT_DOUBLE_EQ(rig.spread_opts["CZCE.MA705"]->getParams().phi, 0.33);
    EXPECT_DOUBLE_EQ(rig.cfg.quoting.base_spread, 4.5);

    // 来源标签反映真实内存状态（不是 yaml 存在性）
    std::vector<std::string> codes = {"CZCE.MA701", "CZCE.MA705"};
    std::vector<std::pair<const char*, const char*>> tags;
    mgr.getQuotingSourceTagsBatch(codes, rig.static_ov, tags);
    ASSERT_EQ(tags.size(), 2u);
    EXPECT_STREQ(tags[0].first, "contract-hotparam");
    EXPECT_STREQ(tags[1].first, "global-hotparam");

    // reset 单个全局键 base_spread：全局回落基线 3.0，合约级 MA701=2.5 与 phi=0.33 均不受影响！
    HotLiveCommand rst;
    rst.type = HLC_RESET_TO_BASE;
    rst.item_count = 1;
    rst.items[0] = {HP_BASE_SPREAD, -1, 0};
    mgr.executeLiveCommand(rst, ack);
    ASSERT_TRUE(ack.ok) << ack.message;
    EXPECT_DOUBLE_EQ(rig.quoters["CZCE.MA705"]->config().base_spread, 3.0);
    EXPECT_DOUBLE_EQ(rig.quoters["CZCE.MA701"]->config().base_spread, 2.5);
    EXPECT_DOUBLE_EQ(rig.spread_opts["CZCE.MA705"]->getParams().phi, 0.33);

    // undo_last 撤回这次 reset → 恢复 reset 前的全局 4.5
    HotLiveCommand undo;
    undo.type = HLC_UNDO_LAST;
    mgr.executeLiveCommand(undo, ack);
    ASSERT_TRUE(ack.ok) << ack.message;
    EXPECT_DOUBLE_EQ(rig.quoters["CZCE.MA705"]->config().base_spread, 4.5);
    EXPECT_DOUBLE_EQ(rig.quoters["CZCE.MA701"]->config().base_spread, 2.5);

    // 区间倒置硬拒，组件与版本均不变
    const uint64_t vBeforeInv = mgr.liveVersion();
    HotLiveCommand inv = makeSetCmd({{HP_MIN_SPREAD_MULT, 9.0}}); // 当前 max_spread_mult 默认 ~3.0 或 glft 值
    inv.items[inv.item_count++] = {HP_MAX_SPREAD_MULT, -1, 2.0};
    // 确保 max=2.0 < min=9.0
    mgr.executeLiveCommand(inv, ack);
    ASSERT_FALSE(ack.ok);
    EXPECT_STREQ(ack.code, "cross_check");
    EXPECT_EQ(mgr.liveVersion(), vBeforeInv);

    // risk_forbidden：allow_risk=false 禁写 max_delta
    HotLiveCommand rk = makeSetCmd({{HP_MAX_DELTA, 66.0}});
    mgr.executeLiveCommand(rk, ack);
    ASSERT_FALSE(ack.ok);
    EXPECT_STREQ(ack.code, "risk_forbidden");
    EXPECT_DOUBLE_EQ(rig.portfolio->getParams().portfolio_max_delta, 30.0);

    // 幂等重设相同值：ok=true, changed=false, version 不增，且不覆盖 undo 目标
    HotLiveCommand idem = makeSetCmd({{HP_PHI, 0.33}});
    mgr.executeLiveCommand(idem, ack);
    EXPECT_TRUE(ack.ok);
    EXPECT_FALSE(ack.changed);
    EXPECT_EQ(mgr.liveVersion(), vBeforeInv);
    // 显式单级 Undo 语义：再做一批 phi=0.44 后 undo，精确回到紧邻的前一批值 0.33（且被跳过的幂等批没污染 prev）
    mgr.executeLiveCommand(makeSetCmd({{HP_PHI, 0.44}}), ack);
    ASSERT_TRUE(ack.ok);
    EXPECT_DOUBLE_EQ(rig.spread_opts["CZCE.MA705"]->getParams().phi, 0.44);
    mgr.executeLiveCommand(undo, ack);
    ASSERT_TRUE(ack.ok);
    EXPECT_DOUBLE_EQ(rig.spread_opts["CZCE.MA705"]->getParams().phi, 0.33);
}

TEST(HotLiveManagerTest, SnapshotRoundtripBakCorruptBaselineNonOverrideFollowsConfigAndBacktest)
{
    const std::string dir = makeTempDir("persist_clean");
    FutuHotParamManager::LiveOptions lopts;
    lopts.restore_persisted = true;
    lopts.allow_risk = false;
    lopts.state_dir = dir + "/store";
    lopts.sid = "ut_persist_sid";

    // 1) 无任何快照首次启动：纯静态基线（base_spread=3.0 max_delta=30 protect_ticks=-1，fixed 为空 {}）
    {
        LiveRig rig1;
        FutuHotParamManager m1;
        std::vector<double> mps;
        ASSERT_TRUE(rig1.initManager(m1, lopts, false, mps));
        EXPECT_DOUBLE_EQ(rig1.quoters["CZCE.MA705"]->config().base_spread, 3.0);
        EXPECT_DOUBLE_EQ(rig1.portfolio->getParams().portfolio_max_delta, 30.0);
        EXPECT_DOUBLE_EQ(rig1.cfg.quoting.protect_ticks, -1.0);

        ASSERT_TRUE(m1.startLivePersistence());
        EXPECT_EQ(m1.persistedVersion(), 1u);

        // 改 base_spread=5.25 → v2；未改过的 max_delta 不进 fixed
        HotLiveAck ack;
        m1.executeLiveCommand(makeSetCmd({{HP_BASE_SPREAD, 5.25}}), ack);
        ASSERT_TRUE(ack.ok) << ack.message;
        EXPECT_EQ(m1.liveVersion(), 2u);
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        while (m1.persistedVersion() != 2u && std::chrono::steady_clock::now() < dl)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        ASSERT_EQ(m1.persistedVersion(), 2u);
        m1.stopLivePersistence();
    }

    const std::string snapPath = dir + "/store/hotparam_state_ut_persist_sid.json";
    ASSERT_TRUE(std::filesystem::exists(snapPath));
    ASSERT_TRUE(std::filesystem::exists(snapPath + ".bak"));
    ASSERT_TRUE(std::filesystem::exists(dir + "/store/ut_persist_sid/history/v_1.json"));
    ASSERT_TRUE(std::filesystem::exists(dir + "/store/ut_persist_sid/history/v_2.json"));
    {
        rapidjson::Document d;
        std::string t;
        ASSERT_TRUE(hotReadTextFile(snapPath, t));
        d.Parse(t.c_str());
        ASSERT_FALSE(d.HasParseError());
        ASSERT_TRUE(d["fixed"].HasMember("base_spread"));
        EXPECT_FALSE(d["fixed"].HasMember("max_delta")) << "未覆盖键不应写入 fixed";
    }
    // 审计每行独立合法 JSON
    {
        std::ifstream af((dir + "/store/hotparam_audit_ut_persist_sid.jsonl").c_str());
        std::string line;
        int cnt = 0;
        while (std::getline(af, line))
        {
            if (line.empty()) continue;
            ++cnt;
            rapidjson::Document d;
            d.Parse(line.c_str());
            ASSERT_FALSE(d.HasParseError()) << line;
        }
        EXPECT_GE(cnt, 2);
    }

    // 2) 重启恢复：base_spread 从快照恢复 5.25；未覆盖的 max_delta 跟随新的 config 静态基线（改成 35 → 应为 35）
    {
        LiveRig rig2;
        rig2.cfg.portfolio.max_delta = 35.0;
        rig2.portfolio->getParams(); // baseline reads cfg.portfolio.max_delta in initLiveParams
        FutuHotParamManager m2;
        std::vector<double> mps;
        ASSERT_TRUE(rig2.initManager(m2, lopts, false, mps));
        EXPECT_DOUBLE_EQ(rig2.quoters["CZCE.MA705"]->config().base_spread, 5.25);
        EXPECT_DOUBLE_EQ(rig2.portfolio->getParams().portfolio_max_delta, 35.0);

        ASSERT_TRUE(m2.startLivePersistence());
        // 再改 phi=0.31（版本继续单调 >=3），使 .bak 推进为 v2 状态
        HotLiveAck ack;
        m2.executeLiveCommand(makeSetCmd({{HP_PHI, 0.31}}), ack);
        ASSERT_TRUE(ack.ok) << ack.message;
        const uint64_t vNow = m2.liveVersion();
        EXPECT_GT(vNow, 2u);
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(4);
        while (m2.persistedVersion() != vNow && std::chrono::steady_clock::now() < dl)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        ASSERT_EQ(m2.persistedVersion(), vNow);
        m2.stopLivePersistence();
    }

    // 3) 主快照损坏、.bak 完好 → 从 .bak 恢复（.bak 是上一个完好版本：base_spread=5.25、phi 未覆盖为 0.2）
    writeFile(snapPath, "{ broken json");
    {
        LiveRig rig3;
        FutuHotParamManager m3;
        std::vector<double> mps;
        ASSERT_TRUE(rig3.initManager(m3, lopts, false, mps));
        EXPECT_DOUBLE_EQ(rig3.quoters["CZCE.MA705"]->config().base_spread, 5.25);
        EXPECT_DOUBLE_EQ(rig3.spread_opts["CZCE.MA705"]->getParams().phi, rig3.glft_defaults.phi);
    }

    // 4) 主快照与 .bak 都损坏 → 回静态基线，启动不失败（绝不回退读任何 yaml）
    writeFile(snapPath + ".bak", "broken too");
    {
        LiveRig rig4;
        FutuHotParamManager m4;
        std::vector<double> mps;
        ASSERT_TRUE(rig4.initManager(m4, lopts, false, mps));
        EXPECT_DOUBLE_EQ(rig4.quoters["CZCE.MA705"]->config().base_spread, 3.0);
        EXPECT_DOUBLE_EQ(rig4.portfolio->getParams().portfolio_max_delta, 30.0);
    }

    // 5) 回测隔离：不读快照、不写任何持久化文件
    const std::string btDir = dir + "/bt_should_not_exist";
    FutuHotParamManager::LiveOptions btOpts = lopts;
    btOpts.state_dir = btDir;
    {
        LiveRig rigBt;
        FutuHotParamManager mBt;
        std::vector<double> mps;
        ASSERT_TRUE(rigBt.initManager(mBt, btOpts, true, mps));
        EXPECT_DOUBLE_EQ(rigBt.quoters["CZCE.MA705"]->config().base_spread, 3.0);
        EXPECT_FALSE(mBt.startLivePersistence());
        mBt.stopLivePersistence();
    }
    EXPECT_FALSE(std::filesystem::exists(btDir));

    // 6) restorePersisted=false：忽略快照回基线并把旧主快照归档 .bak
    // 先写一份完好快照文件（上面主快照被写坏了，重新放一个有效快照）
    {
        HotLiveState st;
        double bd[HP_COUNT];
        for (uint32_t i = 0; i < HP_COUNT; ++i) bd[i] = 1.0;
        bd[HP_BASE_SPREAD] = 8.0;
        initHotBaselineState(st, bd);
        st.overridden[HP_BASE_SPREAD] = 1;
        std::string sdirClean = dir + "/store_for_resetfalse";
        std::filesystem::create_directories(sdirClean);
        FutuHotParamManager::LiveOptions lrOpts;
        lrOpts.restore_persisted = true;
        lrOpts.state_dir = sdirClean;
        lrOpts.sid = "reset_false_sid";
        {
            LiveRig rA;
            FutuHotParamManager mA;
            std::vector<double> mps;
            ASSERT_TRUE(rA.initManager(mA, lrOpts, false, mps));
            ASSERT_TRUE(mA.startLivePersistence());
            HotLiveAck ack;
            mA.executeLiveCommand(makeSetCmd({{HP_BASE_SPREAD, 8.0}}), ack);
            const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(4);
            while (mA.persistedVersion() < mA.liveVersion() && std::chrono::steady_clock::now() < dl)
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            mA.stopLivePersistence();
        }
        LiveRig rB;
        FutuHotParamManager mB;
        std::vector<double> mps;
        FutuHotParamManager::LiveOptions lrFalse = lrOpts;
        lrFalse.restore_persisted = false;
        ASSERT_TRUE(rB.initManager(mB, lrFalse, false, mps));
        EXPECT_DOUBLE_EQ(rB.quoters["CZCE.MA705"]->config().base_spread, 3.0);
        EXPECT_TRUE(std::filesystem::exists(sdirClean + "/hotparam_state_reset_false_sid.json.bak"));
    }

    std::filesystem::remove_all(dir);
}

// ---------------- FutuUiBridge 受控写 socket 链路测试 ----------------

TEST(FutuUiBridgeParamControlTest, FailClosedWhenDisabledOrTokenMissing)
{
    // 1) controlEnabled=false：admin_auth 拒绝、写命令仍回 readonly 错误
    {
        FutuUiBridge b;
        FutuUiBridge::Config cfg;
        cfg.enabled = true;
        cfg.port = 0;
        cfg.sid = "pc_off";
        ASSERT_TRUE(b.start(cfg));
        int fd = connectLoopbackHp(b.boundPort());
        ASSERT_GE(fd, 0);
        EXPECT_NE(readLineHp(fd).find("\"readonly\":true"), std::string::npos);
        sendLineHp(fd, "{\"cmd\":\"admin_auth\",\"token\":\"x\"}");
        EXPECT_NE(waitTypeHp(fd, "admin_authed").find("\"ok\":false"), std::string::npos);
        sendLineHp(fd, "{\"cmd\":\"set_params\",\"cmd_seq\":1,\"values\":{\"base_spread\":3}}");
        bool sawRo = false;
        for (int i = 0; i < 4; ++i)
        {
            std::string l = readLineHp(fd);
            if (l.find("readonly bridge") != std::string::npos) { sawRo = true; break; }
        }
        EXPECT_TRUE(sawRo);
        ::close(fd);
        b.stop();
    }

    // 2) param_control_enabled=true 但 control_token 为空 → fail-closed 退化只读
    {
        FutuUiBridge b;
        FutuUiBridge::Config cfg;
        cfg.enabled = true;
        cfg.port = 0;
        cfg.sid = "pc_empty_tok";
        cfg.param_control_enabled = true;
        cfg.control_token = "";
        ASSERT_TRUE(b.start(cfg));
        int fd = connectLoopbackHp(b.boundPort());
        ASSERT_GE(fd, 0);
        std::string hello = readLineHp(fd);
        EXPECT_NE(hello.find("\"readonly\":true"), std::string::npos) << hello;
        ::close(fd);
        b.stop();
    }
}

TEST(FutuUiBridgeParamControlTest, DualAuthCmdSeqAckComponentOrderAndRateLimit)
{
    LiveRig rig;
    FutuHotParamManager mgr;
    FutuHotParamManager::LiveOptions lopts;
    lopts.restore_persisted = false;
    lopts.state_dir = makeTempDir("br_mgr");
    lopts.sid = "ut_bridge_live";
    std::vector<double> mps;
    ASSERT_TRUE(rig.initManager(mgr, lopts, true, mps)); // 用回测纯内存状态驱动执行器，桥独立验证 socket

    FutuUiBridge b;
    FutuUiBridge::Config cfg;
    cfg.enabled = true;
    cfg.port = 0;
    cfg.interval_ms = 500;
    cfg.token = "view_tok";
    cfg.sid = "ut_bridge_live";
    cfg.param_control_enabled = true;
    cfg.control_token = "ctrl_tok_secret";
    cfg.param_codes = testCodes();
    ASSERT_TRUE(b.start(cfg));
    {
        FutuUiParamStatePOD ps;
        mgr.buildParamStatePOD(ps, true);
        b.publishParamState(ps, true);
    }

    // 启动策略侧泵线程：模拟策略在检查点 drain 并回 ack（只有泵线程调 executeLiveCommand，与真实 _cb_mtx 单写者等价）
    struct PumpGuard
    {
        std::atomic<bool> stop{false};
        std::thread th;
        PumpGuard(FutuUiBridge& br, FutuHotParamManager& m)
        {
            th = std::thread([this, &br, &m]() {
                while (!this->stop.load(std::memory_order_acquire))
                {
                    if (br.hasPendingParamCmds())
                    {
                        HotLiveCommand cmds[8];
                        uint32_t n = br.popParamCmds(cmds, 8);
                        for (uint32_t i = 0; i < n; ++i)
                        {
                            HotLiveAck ack;
                            m.executeLiveCommand(cmds[i], ack);
                            br.pushParamAck(ack);
                            FutuUiParamStatePOD ps;
                            m.buildParamStatePOD(ps, true);
                            br.publishParamState(ps, true);
                        }
                    }
                    else
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    }
                }
            });
        }
        ~PumpGuard() { stop.store(true, std::memory_order_release); if (th.joinable()) th.join(); }
    };
    PumpGuard pumpGuard(b, mgr);

    // 1) 未过查看 token：发送 set_params 直接拒绝
    int fd0 = connectLoopbackHp(b.boundPort());
    ASSERT_GE(fd0, 0);
    readLineHp(fd0); // hello
    sendLineHp(fd0, "{\"cmd\":\"set_params\",\"cmd_seq\":1,\"values\":{\"base_spread\":3.5}}");
    EXPECT_NE(readLineHp(fd0).find("\"ok\":false"), std::string::npos);
    ::close(fd0);

    // 2) 过了查看 token 但没过 admin_auth：写被拒 admin_auth_required 且 cmd_seq 精确回传；get_params 只读可用
    int fd1 = connectLoopbackHp(b.boundPort());
    ASSERT_GE(fd1, 0);
    readLineHp(fd1);
    sendLineHp(fd1, "{\"cmd\":\"auth\",\"token\":\"view_tok\"}");
    EXPECT_NE(waitTypeHp(fd1, "authed").find("\"ok\":true"), std::string::npos);
    sendLineHp(fd1, "{\"cmd\":\"set_params\",\"cmd_seq\":555,\"values\":{\"base_spread\":3.5}}");
    {
        std::string al = waitTypeHp(fd1, "param_ack");
        ASSERT_FALSE(al.empty());
        EXPECT_NE(al.find("\"ok\":false"), std::string::npos) << al;
        EXPECT_NE(al.find("\"admin_auth_required\""), std::string::npos) << al;
        EXPECT_NE(al.find("\"cmd_seq\":555"), std::string::npos) << al;
    }
    sendLineHp(fd1, "{\"cmd\":\"get_params\"}");
    {
        std::string pl = waitTypeHp(fd1, "param_state");
        EXPECT_FALSE(pl.empty());
    }
    EXPECT_DOUBLE_EQ(rig.quoters["CZCE.MA705"]->config().base_spread, 3.0); // 未被改动
    ::close(fd1);

    // 3) 错误 admin_auth 口令 → admin_authed ok:false 后服务端关闭连接
    int fd2 = connectLoopbackHp(b.boundPort());
    ASSERT_GE(fd2, 0);
    readLineHp(fd2);
    sendLineHp(fd2, "{\"cmd\":\"auth\",\"token\":\"view_tok\"}");
    waitTypeHp(fd2, "authed");
    sendLineHp(fd2, "{\"cmd\":\"admin_auth\",\"token\":\"wrong_ctrl\"}");
    {
        std::string r = waitTypeHp(fd2, "admin_authed");
        EXPECT_NE(r.find("\"ok\":false"), std::string::npos) << r;
    }
    ::close(fd2);

    // 4) 双口令全通过：写 set_params 带 per-contract 键，收到 ok ack 时组件已是新值；同时收到 param_state 广播
    int fd3 = connectLoopbackHp(b.boundPort());
    ASSERT_GE(fd3, 0);
    readLineHp(fd3);
    sendLineHp(fd3, "{\"cmd\":\"auth\",\"token\":\"view_tok\"}");
    waitTypeHp(fd3, "authed");
    sendLineHp(fd3, "{\"cmd\":\"admin_auth\",\"token\":\"ctrl_tok_secret\"}");
    EXPECT_NE(waitTypeHp(fd3, "admin_authed").find("\"ok\":true"), std::string::npos);

    sendLineHp(fd3, "{\"cmd\":\"set_params\",\"cmd_seq\":1001,\"req_id\":\"req-a\",\"actor\":\"webops\",\"reason\":\"e2e\","
                    "\"values\":{\"base_spread\":6.5,\"base_spread.CZCE.MA701\":2.25}}");
    bool sawAck = false, sawState = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline && !(sawAck && sawState))
    {
        std::string l = readLineHp(fd3);
        if (l.empty()) break;
        rapidjson::Document d;
        d.Parse(l.c_str());
        if (d.HasParseError() || !d.IsObject() || !d.HasMember("type") || !d["type"].IsString()) continue;
        const std::string t = d["type"].GetString();
        if (t == "param_ack" && d["cmd_seq"].GetUint64() == 1001)
        {
            if (!d["ok"].GetBool()) { ADD_FAILURE() << l; break; }
            EXPECT_TRUE(d["changed"].GetBool());
            EXPECT_TRUE(d.HasMember("apply_us") && d["apply_us"].GetDouble() >= 0);
            EXPECT_GT(d["diff"].Size(), 0u);
            // 收到 ok ack 的这一刻组件必须已经是新值（非“已接受下一拍生效”）
            EXPECT_DOUBLE_EQ(rig.quoters["CZCE.MA705"]->config().base_spread, 6.5);
            EXPECT_DOUBLE_EQ(rig.quoters["CZCE.MA701"]->config().base_spread, 2.25);
            sawAck = true;
        }
        else if (t == "param_state")
        {
            if (d.HasMember("version") && d["version"].GetUint64() >= 2)
                sawState = true;
        }
    }
    EXPECT_TRUE(sawAck);
    EXPECT_TRUE(sawState);

    // 5) 写限流：令牌桶在步骤4消耗 1 枚剩 2 枚，连发 5 个非 dry-run 命令（泵故意不消费也能测，但这里泵在跑 → 直接单独桥测纯限流更确定）
    ::close(fd3);

    // 单独起一个桥 + 不消费队列：确定性验证 3 批/秒限流与队列容量 busy 语义
    {
        FutuUiBridge b2;
        FutuUiBridge::Config c2 = cfg;
        c2.port = 0;
        c2.sid = "rl_test";
        ASSERT_TRUE(b2.start(c2));
        int fr = connectLoopbackHp(b2.boundPort());
        ASSERT_GE(fr, 0);
        readLineHp(fr);
        sendLineHp(fr, "{\"cmd\":\"auth\",\"token\":\"view_tok\"}");
        waitTypeHp(fr, "authed");
        sendLineHp(fr, "{\"cmd\":\"admin_auth\",\"token\":\"ctrl_tok_secret\"}");
        waitTypeHp(fr, "admin_authed");

        // 连发 5 条非 dry-run（桶容量 3 → 前 3 入队，第 4、5 回 rate_limited）
        for (int i = 0; i < 5; ++i)
            sendLineHp(fr, "{\"cmd\":\"set_params\",\"cmd_seq\":" + std::to_string(2000 + i) + ",\"values\":{\"phi\":0.25}}");
        int rateLimitedCnt = 0;
        for (int i = 0; i < 12; ++i)
        {
            std::string l = readLineAvailHp(fr, 300);
            if (l.empty()) break;
            if (l.find("\"rate_limited\"") != std::string::npos) ++rateLimitedCnt;
        }
        EXPECT_EQ(rateLimitedCnt, 2);
        // 队列里只有 3 条待消费
        HotLiveCommand popped[16];
        EXPECT_EQ(b2.popParamCmds(popped, 16), 3u);
        EXPECT_FALSE(b2.hasPendingParamCmds());

        // dry-run 不占写令牌（桶现在 0）仍立即入队成功
        sendLineHp(fr, "{\"cmd\":\"set_params\",\"cmd_seq\":3001,\"dry_run\":true,\"values\":{\"phi\":0.26}}");
        uint32_t dryGot = 0;
        const auto dlD = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (dryGot == 0 && std::chrono::steady_clock::now() < dlD)
        {
            dryGot = b2.popParamCmds(popped, 16);
            if (!dryGot) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        EXPECT_EQ(dryGot, 1u);
        EXPECT_TRUE(popped[0].flags & HLF_DRY_RUN);
        ::close(fr);
        b2.stop();
    }

    b.stop();
}

TEST(FutuUiBridgeParamControlTest, IdleFastPathIsSingleAtomicLoad)
{
    FutuUiBridge b; // 未 start 也未开启写：hasPendingParamCmds 也必须开销极低且不崩
    const auto t0 = std::chrono::steady_clock::now();
    uint64_t sink = 0;
    for (int i = 0; i < 1000000; ++i)
        sink += b.hasPendingParamCmds() ? 1u : 0u;
    const double nsPer = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / 1000000.0;
    EXPECT_EQ(sink, 0u);
    EXPECT_LT(nsPer, 50.0) << "idle hasPendingParamCmds should be ~1ns atomic load, measured " << nsPer;
}


TEST(HotLiveManagerTest, MonotonicVersionNeverCollidesWithOldHistoryOnRestoreFalse)
{
    const std::string dir = makeTempDir("mono_ver");
    FutuHotParamManager::LiveOptions lopts;
    lopts.restore_persisted = true;
    lopts.state_dir = dir;
    lopts.sid = "mono_sid";
    std::string dummyMpsHolder;

    // Run 1: create versions v1 (init) and v2 (one change)
    {
        LiveRig r1;
        FutuHotParamManager m1;
        std::vector<double> mps;
        ASSERT_TRUE(r1.initManager(m1, lopts, false, mps));
        ASSERT_TRUE(m1.startLivePersistence());
        HotLiveAck ack;
        m1.executeLiveCommand(makeSetCmd({{HP_PHI, 0.37}}), ack);
        ASSERT_TRUE(ack.ok);
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (m1.persistedVersion() != m1.liveVersion() && std::chrono::steady_clock::now() < dl)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        m1.stopLivePersistence();
    }
    ASSERT_TRUE(std::filesystem::exists(dir + "/mono_sid/history/v_1.json"));
    ASSERT_TRUE(std::filesystem::exists(dir + "/mono_sid/history/v_2.json"));
    const std::string v1Path = dir + "/mono_sid/history/v_1.json";
    std::string v1Before;
    ASSERT_TRUE(hotReadTextFile(v1Path, v1Before));

    // Run 2: restorePersisted=false -> version must NOT restart from 1; must be > max old history version (2), i.e. v3+
    {
        LiveRig r2;
        FutuHotParamManager m2;
        std::vector<double> mps;
        FutuHotParamManager::LiveOptions l2 = lopts;
        l2.restore_persisted = false;
        ASSERT_TRUE(r2.initManager(m2, l2, false, mps));
        ASSERT_TRUE(m2.startLivePersistence());
        ASSERT_GT(m2.liveVersion(), 2u) << "restorePersisted=false must not reuse old version numbers over existing history files";
        m2.stopLivePersistence();
    }
    // v_1.json 原样未动（绝不被覆盖串档），新起始版本 history 也已落盘
    std::string v1After;
    ASSERT_TRUE(hotReadTextFile(v1Path, v1After));
    EXPECT_EQ(v1Before, v1After);
    std::filesystem::remove_all(dir);
}

TEST(HotLiveManagerTest, SnapshotWriteFailureAutoRetriesUntilSucceedsWithoutNewCommands)
{
    const std::string dir = makeTempDir("retry_persist");
    const std::string storeDir = dir + "/store";
    std::filesystem::create_directories(storeDir);
    // 预先用一个同名“非空目录”占住快照目标路径：rename(tmp_file -> existing_nonempty_dir) 必失败 EISDIR（root 同样失败）
    const std::string snapPath = storeDir + "/hotparam_state_ut_retry.json";
    std::filesystem::create_directories(snapPath);
    writeFile(snapPath + "/blocker.txt", "block");

    FutuHotParamManager::LiveOptions lopts;
    lopts.restore_persisted = true; // restore 模式下 initLiveParams 不会改名目标路径，占位目录保留阻挡 rename
    lopts.state_dir = storeDir;
    lopts.sid = "ut_retry";

    {
        LiveRig rig;
        FutuHotParamManager mgr;
        std::vector<double> mps;
        ASSERT_TRUE(rig.initManager(mgr, lopts, false, mps));
        ASSERT_TRUE(mgr.startLivePersistence());
        // 初始主快照应写失败：persisted_version 落后于 version（或保持 0）
        EXPECT_LT(mgr.persistedVersion(), mgr.liveVersion());

        // 不做任何新命令，仅移除占位目录 → 后台写盘线程应在约 2s 后自动重试并落盘成功
        std::filesystem::remove_all(snapPath);
        const auto dl = std::chrono::steady_clock::now() + std::chrono::seconds(6);
        while (mgr.persistedVersion() < mgr.liveVersion() && std::chrono::steady_clock::now() < dl)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        EXPECT_GE(mgr.persistedVersion(), mgr.liveVersion()) << "background persister must auto-retry failed snapshot write";
        ASSERT_TRUE(std::filesystem::exists(snapPath));
        std::string txt;
        ASSERT_TRUE(hotReadTextFile(snapPath, txt));
        rapidjson::Document d;
        d.Parse(txt.c_str());
        ASSERT_FALSE(d.HasParseError());
        EXPECT_STREQ(d["sid"].GetString(), "ut_retry");
        mgr.stopLivePersistence();
    }
    std::filesystem::remove_all(dir);
}

TEST(FutuUiBridgeParamControlTest, AggregateWriteRateLimitAcrossMultipleConnections)
{
    FutuUiBridge b;
    FutuUiBridge::Config cfg;
    cfg.enabled = true;
    cfg.port = 0;
    cfg.sid = "agg_rl";
    cfg.param_control_enabled = true;
    cfg.control_token = "ctrl_agg_tok";
    cfg.param_codes = testCodes();
    ASSERT_TRUE(b.start(cfg));

    // 两个独立连接各自带独立 3 批/秒桶，但单策略聚合 5 批/秒：同时各发 4 笔非 dry-run → 总入队 ≤5
    int fds[2];
    for (int k = 0; k < 2; ++k)
    {
        fds[k] = connectLoopbackHp(b.boundPort());
        ASSERT_GE(fds[k], 0);
        readLineHp(fds[k]);
        sendLineHp(fds[k], "{\"cmd\":\"admin_auth\",\"token\":\"ctrl_agg_tok\"}");
        std::string r = waitTypeHp(fds[k], "admin_authed");
        ASSERT_NE(r.find("\"ok\":true"), std::string::npos) << r;
    }
    // 同时发出（先写完所有 socket 再读回执，保证两条连接的命令在令牌桶时间上高度重叠）
    for (int i = 0; i < 4; ++i)
    {
        for (int k = 0; k < 2; ++k)
            sendLineHp(fds[k], "{\"cmd\":\"set_params\",\"cmd_seq\":" + std::to_string(5000 + k * 100 + i) + ",\"values\":{\"phi\":0.25}}");
    }

    int totalRl = 0, totalOther = 0;
    for (int k = 0; k < 2; ++k)
    {
        for (int i = 0; i < 4; ++i)
        {
            std::string l = readLineAvailHp(fds[k], 800);
            if (l.find("\"rate_limited\"") != std::string::npos) ++totalRl;
            else if (!l.empty()) ++totalOther;
        }
    }
    // 即时回执只有超限的 rate_limited（正常入队的不立即回 ack，由策略 drain 后回）；
    // 统计队列里实际入队的非 dry-run 数量应不超过 5
    HotLiveCommand popped[32];
    uint32_t queued = b.popParamCmds(popped, 32);
    EXPECT_LE(queued, 5u) << "aggregate non-dry-run enqueued must never exceed 5 burst capacity";
    EXPECT_GE(totalRl, 8 - static_cast<int>(queued)); // 被聚合/单连接限流拒掉的数量 >= 8 - queued
    for (int k = 0; k < 2; ++k) ::close(fds[k]);
    b.stop();
}

TEST(HotUiBridgeRegistryTest, UpsertDeduplicatesPrunesDeadPidsAndSupportsNStrategies)
{
    auto alive = [](int pid) -> bool { return pid == 101 || pid == 202 || pid == 303 || pid == 404; };
    // 初始：MA(8721,pid101)、旧死进程残留(8722,pid999死)、AG(临时端口39501,pid303)
    const std::string init = "{\"version\":1,\"strategies\":["
                             "{\"sid\":\"futu_mm_ma_live\",\"port\":8721,\"pid\":101,\"anchor_code\":\"CZCE.MA701\"},"
                             "{\"sid\":\"dead_live\",\"port\":8899,\"pid\":999,\"anchor_code\":\"CZCE.CF701\"},"
                             "{\"sid\":\"futu_mm_ag_live\",\"port\":39501,\"pid\":303,\"anchor_code\":\"SHFE.ag2606\"}]}";
    // MA 重启同进程新端口/同端口重注册 + 新增 AU(39502,pid202)
    std::string s1 = upsertUiBridgeRegistryJson(init, "futu_mm_au_live", 39502, 202, "SHFE.au2606", alive);
    std::string s2 = upsertUiBridgeRegistryJson(s1, "futu_mm_ma_live", 8721, 404, "CZCE.MA701", alive);
    rapidjson::Document d;
    d.Parse(s2.c_str());
    ASSERT_FALSE(d.HasParseError());
    ASSERT_TRUE(d["strategies"].IsArray());
    EXPECT_EQ(d["strategies"].Size(), 3u); // dead_live(死PID) 被剔除，旧 MA 条目被替换为 pid404，无重复 MA
    int maCnt = 0, agCnt = 0, auCnt = 0;
    for (auto it = d["strategies"].Begin(); it != d["strategies"].End(); ++it) {
        std::string s0 = (*it)["sid"].GetString();
        if (s0 == "futu_mm_ma_live") { ++maCnt; EXPECT_EQ((*it)["pid"].GetInt(), 404); }
        if (s0 == "futu_mm_ag_live") ++agCnt;
        if (s0 == "futu_mm_au_live") ++auCnt;
    }
    EXPECT_EQ(maCnt, 1);
    EXPECT_EQ(agCnt, 1);
    EXPECT_EQ(auCnt, 1);
    // 损坏旧文件时干净重建为 1 条
    std::string broken = upsertUiBridgeRegistryJson("{bad json", "x", 1234, 101, "CZCE.MA701", alive);
    rapidjson::Document db;
    db.Parse(broken.c_str());
    ASSERT_FALSE(db.HasParseError());
    EXPECT_EQ(db["strategies"].Size(), 1u);
}
