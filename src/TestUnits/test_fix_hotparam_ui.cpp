/*!
 * \file test_fix_hotparam_ui.cpp
 * \brief Wave 1-H（CORE-13 / §4.5-1 / §4.6 / C3-06③ / C3-07）热参内核 + FutuUiBridge 确定性回归测试
 */
#include "gtest/gtest.h"

#include "../WtFutuCore/config/FutuHotParamManager.h"
#include "../WtFutuCore/config/FutuHotParamLive.h"
#include "../WtFutuCore/monitor/FutuUiBridge.h"
#include "../WtFutuCore/config/FutuConfig.h"
#include "../WtFutuCore/infra/FutuTime.h"
#include "../WtFutuCore/core/UftFutuMmStrategy.h" // FutuMmConfig / ContractInfo 完整定义
#include "../WtFutuCore/core/FutuPortfolio.h"
#include "../WtFutuCore/quoting/FutuQuoter.h"
#include "../WtFutuCore/quoting/SpreadOptimizer.h"
#include "../WtFutuCore/core/StrategyCoordinator.h"
#include "../WtFutuCore/signals/SignalAggregator.h"

#include <rapidjson/document.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace futu;

namespace
{

std::string makeHotTempDir(const std::string& tag)
{
    const auto base = std::filesystem::temp_directory_path() /
                      ("wt_ut_hot_" + std::to_string(static_cast<long long>(::getpid())) + "_" + tag);
    std::error_code ec;
    std::filesystem::remove_all(base, ec);
    std::filesystem::create_directories(base, ec);
    return base.string();
}

void removeHotTempDir(const std::string& dir)
{
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

void writeText(const std::string& path, const std::string& content)
{
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f << content;
}

HotLiveCommand makeSet(std::initializer_list<std::pair<int32_t, double>> items)
{
    HotLiveCommand c;
    c.type = HLC_SET_PARAMS;
    std::snprintf(c.actor, sizeof(c.actor), "ut_w1h");
    std::snprintf(c.reason, sizeof(c.reason), "unit test w1h");
    std::snprintf(c.source, sizeof(c.source), "ui");
    for (const auto& kv : items)
    {
        if (c.item_count >= HP_LIVE_MAX_ITEMS) break;
        c.items[c.item_count].spec_idx = kv.first;
        c.items[c.item_count].contract_idx = -1;
        c.items[c.item_count].value = kv.second;
        ++c.item_count;
    }
    return c;
}

HotLiveCommand makeResetAll()
{
    HotLiveCommand c;
    c.type = HLC_RESET_TO_BASE;
    c.item_count = 0;
    std::snprintf(c.actor, sizeof(c.actor), "ut_w1h");
    std::snprintf(c.reason, sizeof(c.reason), "reset to static baseline");
    std::snprintf(c.source, sizeof(c.source), "ui");
    return c;
}

struct HotRig
{
    FutuMmConfig cfg;
    std::vector<ContractInfo> infos;
    wtp::wt_hashmap<std::string, std::unique_ptr<FutuQuoter>> quoters;
    wtp::wt_hashmap<std::string, std::unique_ptr<SpreadOptimizer>> spread_opts;
    std::unordered_map<std::string, std::unique_ptr<SignalAggregator>> aggregators;
    std::unique_ptr<StrategyCoordinator> coordinator;
    std::unique_ptr<FutuPortfolio> portfolio;
    std::unordered_map<std::string, std::pair<double, double>> static_ov;
    std::vector<double> mps;
    GLFTParams glft_defaults;
    SignalAggregatorConfig sig_defaults;

    HotRig()
    {
        cfg.anchor_code = "CZCE.MA701";
        cfg.quoting.num_levels = 3;
        cfg.quoting.base_spread = 3.0;
        cfg.quoting.base_qty = 10.0;
        cfg.quoting.level_qty_multiplier = 0.8;
        cfg.quoting.level_step = 1.0;
        cfg.quoting.sticky_threshold = 1.5;
        cfg.quoting.improve_retreat_ratio = 2.0;
        cfg.quoting.max_price_deviation = 20.0;
        cfg.quoting.price_protection = true;
        cfg.quoting.protect_ticks = 1.0;
        cfg.quoting.obligation_level = 0;
        cfg.quoting.obligation_min_qty = 5.0;
        cfg.quoting.scout_qty = 1.0;
        cfg.portfolio.max_delta = 30.0;

        const char* cs[2] = {"CZCE.MA701", "CZCE.MA705"};
        const double cmd[2] = {12.0, 28.0}; // 差异化静态 maxDelta（非 anchor 28 != anchor 12）
        mps = {100.0, 100.0};
        for (int i = 0; i < 2; ++i)
        {
            ContractInfo ci{};
            ci.code = cs[i];
            ci.multiplier = 10;
            ci.tick_size = 1;
            ci.max_position = 100;
            ci.max_delta = cmd[i];
            infos.push_back(ci);

            QuoterConfig qc;
            qc.code = ci.code;
            qc.base_spread = 3.0;
            qc.base_qty = 10.0;
            qc.tick_size = 1.0;
            qc.protect_ticks = 1.0;
            auto qp = std::unique_ptr<FutuQuoter>(new FutuQuoter());
            qp->init(qc);
            quoters[ci.code] = std::move(qp);

            GLFTParams gp;
            gp.base_spread = 3.0;
            gp.portfolio_max_delta = 30.0;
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
        for (size_t i = 0; i < infos.size(); ++i)
            portfolio->addContract(infos[i].code, infos[i].multiplier, infos[i].tick_size, 1.0,
                                   infos[i].max_position, infos[i].max_delta, 0.0);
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

    FutuHotParamManager::HotCrossCheckInput crossTmpl()
    {
        FutuHotParamManager::HotCrossCheckInput cc{};
        cc.num_levels = cfg.quoting.num_levels;
        cc.obligation_level = cfg.quoting.obligation_level;
        cc.scout_qty = cfg.quoting.scout_qty;
        cc.obligation_min_qty = cfg.quoting.obligation_min_qty;
        cc.contract_max_positions = &mps;
        return cc;
    }

    bool initMgr(FutuHotParamManager& m, const FutuHotParamManager::LiveOptions& lopts, bool is_bt = true)
    {
        auto t = targets();
        auto cc = crossTmpl();
        if (!m.initLiveParams(t, glft_defaults, sig_defaults, 2.0, 12.0, infos, cc, lopts, is_bt))
            return false;
        return m.applyLiveStateNow("ut_w1h");
    }
};

double pcContractMaxDelta(FutuPortfolio& pf, const std::string& code)
{
    ContractState cs{};
    if (!pf.getContractSnapshot(code, cs)) return -1.0;
    return cs.contract_max_delta;
}

std::string snapshotJson(const std::string& sid, uint64_t ver, const std::string& fixedJson, const std::string& pcJson = "{}")
{
    return "{\"schema_version\":1,\"sid\":\"" + sid + "\",\"version\":" + std::to_string(ver) +
           ",\"updated_wall_ms\":1700000000000,\"last_actor\":\"ut\",\"last_reason\":\"fixture\",\"fixed\":" +
           fixedJson + ",\"per_contract\":" + pcJson + "}";
}

uint64_t steadyMsTest()
{
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

int connectLoopbackBridge(uint16_t port)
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
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return fd;
}

void sendJsonLineBridge(int fd, const std::string& s)
{
    const std::string line = s + "\n";
    size_t off = 0;
    while (off < line.size())
    {
        ssize_t n = ::send(fd, line.data() + off, line.size() - off, MSG_NOSIGNAL);
        if (n <= 0) break;
        off += static_cast<size_t>(n);
    }
}

struct ClientBuf
{
    int fd = -1;
    std::string buf;
    std::vector<std::string> backlog; // readOneType 读到但非目标类型的行暂存于此，不丢弃
};

void drainSocket(ClientBuf& c, std::vector<std::string>& outLines, int waitMs = 0)
{
    const uint64_t end = steadyMsTest() + static_cast<uint64_t>(waitMs);
    while (true)
    {
        char tmp[8192];
        ssize_t n = ::recv(c.fd, tmp, sizeof(tmp), MSG_DONTWAIT);
        if (n > 0)
        {
            c.buf.append(tmp, static_cast<size_t>(n));
            continue;
        }
        if (n == 0)
            break;
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            break;
        if (n == 0)
            break;
        if (waitMs == 0 || steadyMsTest() >= end)
            break;
        usleep(20000);
    }
    size_t pos;
    while ((pos = c.buf.find('\n')) != std::string::npos)
    {
        std::string line = c.buf.substr(0, pos);
        c.buf.erase(0, pos + 1);
        if (!line.empty()) outLines.push_back(line);
    }
}

std::string readOneType(ClientBuf& c, const char* type, int timeoutMs = 2000)
{
    const uint64_t end = steadyMsTest() + static_cast<uint64_t>(timeoutMs);
    auto scanVec = [&](std::vector<std::string>& vec) -> std::string {
        for (auto it = vec.begin(); it != vec.end(); ++it)
        {
            rapidjson::Document d;
            d.Parse(it->c_str(), it->size());
            if (!d.HasParseError() && d.IsObject() && d.HasMember("type") && d["type"].IsString() &&
                std::strcmp(d["type"].GetString(), type) == 0)
            {
                std::string found = *it;
                vec.erase(it);
                return found;
            }
        }
        return "";
    };
    while (steadyMsTest() < end)
    {
        std::string hit = scanVec(c.backlog);
        if (!hit.empty()) return hit;
        std::vector<std::string> lines;
        drainSocket(c, lines, 20);
        for (auto& l : lines) c.backlog.push_back(std::move(l));
    }
    return "";
}

int countMsgType(const std::vector<std::string>& lines, const char* type)
{
    int n = 0;
    for (const auto& l : lines)
    {
        rapidjson::Document d;
        d.Parse(l.c_str(), l.size());
        if (!d.HasParseError() && d.IsObject() && d.HasMember("type") && d["type"].IsString() &&
            std::strcmp(d["type"].GetString(), type) == 0)
            ++n;
    }
    return n;
}

bool hasAckSeq(const std::vector<std::string>& lines, uint64_t seq, bool wantOk)
{
    for (const auto& l : lines)
    {
        rapidjson::Document d;
        d.Parse(l.c_str(), l.size());
        if (!d.HasParseError() && d.IsObject() && d.HasMember("type") && d["type"].IsString() &&
            std::strcmp(d["type"].GetString(), "param_ack") == 0 &&
            d.HasMember("cmd_seq") && d["cmd_seq"].IsUint64() && d["cmd_seq"].GetUint64() == seq &&
            d.HasMember("ok") && d["ok"].IsBool() && d["ok"].GetBool() == wantOk)
            return true;
    }
    return false;
}

FutuUiSnapshotData makeBridgeSnap()
{
    FutuUiSnapshotData s;
    s.wall_ms = futu::wallNowMs();
    s.tdate = 20261223;
    std::snprintf(s.sid, sizeof(s.sid), "w1h_bridge");
    std::snprintf(s.anchor_code, sizeof(s.anchor_code), "CZCE.MA701");
    s.contract_count = 1;
    std::snprintf(s.contracts[0].code, sizeof(s.contracts[0].code), "CZCE.MA701");
    s.contracts[0].last_price = 3426.0;
    s.contracts[0].last_tick_wall_ms = s.wall_ms - 20;
    return s;
}

} // namespace

// ---------------------------------------------------------------------------
// 1. CORE-13-1 / CORE-13-3：bounds、base_qty 整数手 >=1、最小全宽硬交叉门
// ---------------------------------------------------------------------------

TEST(HotFixBounds, SpecBoundsAndBaseQtyIntegerLotsOnly)
{
    const HotLiveSpec* sp = hotLiveSpecs();
    EXPECT_DOUBLE_EQ(sp[HP_MIN_SPREAD_MULT].lo, 0.1);
    EXPECT_DOUBLE_EQ(sp[HP_MIN_SPREAD_MULT].hi, 100.0);
    EXPECT_DOUBLE_EQ(sp[HP_MAX_SPREAD_MULT].lo, 0.1);
    EXPECT_DOUBLE_EQ(sp[HP_MAX_SPREAD_MULT].hi, 100.0);
    EXPECT_DOUBLE_EQ(sp[HP_LEVEL_QTY_MULTIPLIER].lo, 0.1);
    EXPECT_DOUBLE_EQ(sp[HP_LEVEL_QTY_MULTIPLIER].hi, 10.0);
    EXPECT_DOUBLE_EQ(sp[HP_BASE_QTY].lo, 1.0);
    EXPECT_DOUBLE_EQ(sp[HP_BASE_QTY].hi, param_spec::BASE_QTY.max_val);

    EXPECT_FALSE(isHotParamValueInBounds(HP_BASE_QTY, 0.0));
    EXPECT_FALSE(isHotParamValueInBounds(HP_BASE_QTY, 0.5));
    EXPECT_FALSE(isHotParamValueInBounds(HP_BASE_QTY, 2.5));
    EXPECT_FALSE(isHotParamValueInBounds(HP_BASE_QTY, 101.0));
    EXPECT_TRUE(isHotParamValueInBounds(HP_BASE_QTY, 1.0));
    EXPECT_TRUE(isHotParamValueInBounds(HP_BASE_QTY, 25.0));
    EXPECT_FALSE(isHotParamValueInBounds(HP_MIN_SPREAD_MULT, 0.0));
    EXPECT_FALSE(isHotParamValueInBounds(HP_MIN_SPREAD_MULT, 0.09));
    EXPECT_TRUE(isHotParamValueInBounds(HP_MIN_SPREAD_MULT, 0.1));

    std::vector<std::string> codes = {"CZCE.MA701"};
    HotLiveCommand out;
    std::string ec, em;
    const char* badG = "{\"cmd\":\"set_params\",\"values\":{\"base_qty\":2.5}}";
    EXPECT_FALSE(parseHotLiveCommandJson(badG, std::strlen(badG), 1, codes, out, ec, em));
    EXPECT_EQ(ec, "bounds");
    EXPECT_NE(em.find("整数手"), std::string::npos) << em;

    const char* badPc = "{\"cmd\":\"set_params\",\"values\":{\"base_qty.CZCE.MA701\":0.5}}";
    EXPECT_FALSE(parseHotLiveCommandJson(badPc, std::strlen(badPc), 1, codes, out, ec, em));
    EXPECT_EQ(ec, "bounds");

    const char* okPc = "{\"cmd\":\"set_params\",\"values\":{\"base_qty.CZCE.MA701\":3}}";
    ASSERT_TRUE(parseHotLiveCommandJson(okPc, std::strlen(okPc), 1, codes, out, ec, em)) << em;
    ASSERT_EQ(out.item_count, 1u);
    EXPECT_EQ(out.items[0].contract_idx, 0);
}

TEST(HotFixBounds, MinSpreadZeroAndMinWidthCrossRejectedWithoutSideEffects)
{
    HotRig rig;
    FutuHotParamManager mgr;
    FutuHotParamManager::LiveOptions opts;
    opts.restore_persisted = false;
    ASSERT_TRUE(rig.initMgr(mgr, opts, true));

    HotLiveAck ack;
    mgr.executeLiveCommand(makeSet({{HP_MIN_SPREAD_MULT, 0.0}, {HP_MAX_SPREAD_MULT, 0.0}}), ack);
    ASSERT_FALSE(ack.ok);
    EXPECT_STREQ(ack.code, "bounds");

    mgr.executeLiveCommand(makeSet({{HP_MIN_SPREAD_MULT, 2.5}, {HP_MAX_SPREAD_MULT, 1.5}}), ack);
    ASSERT_FALSE(ack.ok);
    EXPECT_STREQ(ack.code, "cross_check");

    // base_spread=0.6 虽在 [0.5,20] bounds 内，但 0.6*1.0=0.6 < 1.0 tick 全宽 → 硬拒且组件不变
    mgr.executeLiveCommand(makeSet({{HP_BASE_SPREAD, 0.6}, {HP_MIN_SPREAD_MULT, 1.0}}), ack);
    ASSERT_FALSE(ack.ok) << ack.message;
    EXPECT_STREQ(ack.code, "cross_check");
    EXPECT_DOUBLE_EQ(rig.spread_opts["CZCE.MA701"]->getParams().base_spread, 3.0);

    // 边界恰好 1.0 tick 全宽放行
    mgr.executeLiveCommand(makeSet({{HP_BASE_SPREAD, 1.0}, {HP_MIN_SPREAD_MULT, 1.0}}), ack);
    ASSERT_TRUE(ack.ok) << ack.message;

    mgr.executeLiveCommand(makeSet({{HP_LEVEL_QTY_MULTIPLIER, 0.05}}), ack);
    ASSERT_FALSE(ack.ok);
    EXPECT_STREQ(ack.code, "bounds");
    mgr.executeLiveCommand(makeSet({{HP_LEVEL_QTY_MULTIPLIER, 10.5}}), ack);
    ASSERT_FALSE(ack.ok);
    EXPECT_STREQ(ack.code, "bounds");

    mgr.executeLiveCommand(makeSet({{HP_BASE_QTY, 3.5}}), ack);
    ASSERT_FALSE(ack.ok);
    EXPECT_STREQ(ack.code, "bounds");
    EXPECT_DOUBLE_EQ(rig.quoters["CZCE.MA701"]->config().base_qty, 10.0);

    HotLiveCommand pcBad;
    pcBad.type = HLC_SET_PARAMS;
    pcBad.item_count = 1;
    pcBad.items[0] = {HP_BASE_QTY, 1, 0.5};
    mgr.executeLiveCommand(pcBad, ack);
    ASSERT_FALSE(ack.ok);
    EXPECT_STREQ(ack.code, "bounds");
    EXPECT_DOUBLE_EQ(rig.quoters["CZCE.MA705"]->config().base_qty, 10.0);
}

// ---------------------------------------------------------------------------
// 2. CORE-13-2：allow_risk 按值变化门与启动快照硬校验
// ---------------------------------------------------------------------------

TEST(HotFixRiskGate, RiskChangePredicateAndRestoreSetBlocking)
{
    double base[HP_COUNT];
    for (uint32_t i = 0; i < HP_COUNT; ++i) base[i] = 10.0;
    base[HP_BASE_SPREAD] = 3.0;
    base[HP_MAX_DELTA] = 30.0;
    base[HP_CONTRACT_MAX_DELTA] = 20.0;
    base[HP_MIN_SPREAD_MULT] = 1.0;
    base[HP_MAX_SPREAD_MULT] = 4.0;
    base[HP_BASE_QTY] = 10.0;
    HotLiveState cur, withRisk;
    initHotBaselineState(cur, base);
    withRisk = cur;
    withRisk.vals[HP_MAX_DELTA] = 50.0;

    EXPECT_TRUE(hotLiveRiskChangeForbidden(cur, withRisk, HLC_SET_PARAMS, false));
    EXPECT_TRUE(hotLiveRiskChangeForbidden(cur, withRisk, HLC_RESTORE_STATE, false));
    EXPECT_TRUE(hotLiveRiskChangeForbidden(withRisk, cur, HLC_UNDO_LAST, false)); // undo 回退 risk 值同样拦截
    EXPECT_FALSE(hotLiveRiskChangeForbidden(cur, withRisk, HLC_RESET_TO_BASE, false)); // 唯一豁免
    EXPECT_FALSE(hotLiveRiskChangeForbidden(cur, withRisk, HLC_UNDO_LAST, true));
    EXPECT_FALSE(hotLiveRiskChangeForbidden(cur, cur, HLC_SET_PARAMS, false));

    HotRig rig;
    FutuHotParamManager mgr;
    FutuHotParamManager::LiveOptions opts;
    opts.restore_persisted = false;
    opts.allow_risk = false;
    ASSERT_TRUE(rig.initMgr(mgr, opts, true));
    const uint64_t v0 = mgr.liveVersion();
    HotLiveAck ack;

    HotLiveCommand rs;
    rs.type = HLC_RESTORE_STATE;
    rs.item_count = 1;
    rs.items[0] = {HP_MAX_DELTA, -1, 1e8};
    mgr.executeLiveCommand(rs, ack);
    ASSERT_FALSE(ack.ok);
    EXPECT_STREQ(ack.code, "risk_forbidden");
    EXPECT_EQ(mgr.liveVersion(), v0);
    EXPECT_DOUBLE_EQ(rig.portfolio->getParams().portfolio_max_delta, 30.0);

    // dry-run 预览 restore_state 改 risk 也如实拒绝，绝不误导用户预览通过
    rs.flags |= HLF_DRY_RUN;
    mgr.executeLiveCommand(rs, ack);
    ASSERT_FALSE(ack.ok);
    EXPECT_STREQ(ack.code, "risk_forbidden");

    HotLiveCommand rsNonRisk;
    rsNonRisk.type = HLC_RESTORE_STATE;
    rsNonRisk.item_count = 1;
    rsNonRisk.items[0] = {HP_PHI, -1, 0.33};
    mgr.executeLiveCommand(rsNonRisk, ack);
    ASSERT_TRUE(ack.ok) << ack.message;

    HotLiveCommand undo;
    undo.type = HLC_UNDO_LAST;
    mgr.executeLiveCommand(undo, ack);
    ASSERT_TRUE(ack.ok) << ack.message; // 非 risk 撤回正常放行

    mgr.executeLiveCommand(makeSet({{HP_MAX_DELTA, 88.0}}), ack);
    ASSERT_FALSE(ack.ok);
    EXPECT_STREQ(ack.code, "risk_forbidden");
    EXPECT_DOUBLE_EQ(rig.portfolio->getParams().portfolio_max_delta, 30.0);
}

TEST(HotFixRiskGate, ResetToBaseExemptConvergesRiskBackToBaseline)
{
    HotRig rig;
    FutuHotParamManager mgr;
    FutuHotParamManager::LiveOptions opts;
    opts.restore_persisted = false;
    opts.allow_risk = true; // 先允许进入非基线 risk 状态
    ASSERT_TRUE(rig.initMgr(mgr, opts, true));
    HotLiveAck ack;
    mgr.executeLiveCommand(makeSet({{HP_MAX_DELTA, 55.0}, {HP_CONTRACT_MAX_DELTA, 44.0}}), ack);
    ASSERT_TRUE(ack.ok) << ack.message;
    EXPECT_DOUBLE_EQ(rig.spread_opts["CZCE.MA701"]->getParams().portfolio_max_delta, 55.0);

    // 纯函数 buildNextHotLiveState 在 allow_risk=false 下也豁免 reset_to_base（严格收敛回基线）
    double base[HP_COUNT];
    for (uint32_t i = 0; i < HP_COUNT; ++i) base[i] = hotLiveSpecs()[i].lo + 1.0;
    base[HP_BASE_SPREAD] = 3.0;
    base[HP_MIN_SPREAD_MULT] = 1.0;
    base[HP_MAX_SPREAD_MULT] = 4.0;
    base[HP_MAX_DELTA] = 30.0;
    base[HP_CONTRACT_MAX_DELTA] = 20.0;
    base[HP_BASE_QTY] = 10.0;
    HotLiveState curPure, nextPure;
    initHotBaselineState(curPure, base);
    curPure.vals[HP_MAX_DELTA] = 99.0;
    curPure.overridden[HP_MAX_DELTA] = 1;
    std::vector<std::string> codes = {"CZCE.MA701", "CZCE.MA705"};
    std::string ec, em;
    HotLiveCommand rstOne;
    rstOne.type = HLC_RESET_TO_BASE;
    rstOne.item_count = 1;
    rstOne.items[0] = {HP_MAX_DELTA, -1, 0.0};
    ASSERT_TRUE(buildNextHotLiveState(curPure, base, rstOne, nullptr, false, codes, nextPure, ec, em)) << em;
    EXPECT_DOUBLE_EQ(nextPure.vals[HP_MAX_DELTA], 30.0);

    // 执行器 reset_to_base 后：risk 值回基线、GLFT 分母回基线、per-contract contract_max_delta 回各自静态值
    mgr.executeLiveCommand(makeResetAll(), ack);
    ASSERT_TRUE(ack.ok) << ack.message;
    EXPECT_DOUBLE_EQ(rig.portfolio->getParams().portfolio_max_delta, 30.0);
    EXPECT_DOUBLE_EQ(rig.spread_opts["CZCE.MA701"]->getParams().portfolio_max_delta, 30.0);
    EXPECT_DOUBLE_EQ(pcContractMaxDelta(*rig.portfolio, "CZCE.MA701"), 12.0);
    EXPECT_DOUBLE_EQ(pcContractMaxDelta(*rig.portfolio, "CZCE.MA705"), 28.0);
}

TEST(HotFixSnapshot, StartupRejectsRiskOverrideMainAndRecoversFromBak)
{
    const std::string dir = makeHotTempDir("snap_risk_bak");
    FutuHotParamManager::LiveOptions lopts;
    lopts.restore_persisted = true;
    lopts.allow_risk = false;
    lopts.state_dir = dir;
    lopts.sid = "w1h_snap_risk";

    // 主快照：非 risk 的 phi=0.4 + risk 覆盖 max_delta=80（allow_risk=false 越权）→ 整份拒绝，不部分应用 phi=0.4
    const std::string mainP = dir + "/hotparam_state_w1h_snap_risk.json";
    writeText(mainP, snapshotJson("w1h_snap_risk", 7, "{\"max_delta\":80.0,\"phi\":0.4}"));
    writeText(mainP + ".bak", snapshotJson("w1h_snap_risk", 5, "{\"phi\":0.33}"));

    HotRig rig;
    FutuHotParamManager mgr;
    ASSERT_TRUE(rig.initMgr(mgr, lopts, false));
    EXPECT_DOUBLE_EQ(rig.spread_opts["CZCE.MA701"]->getParams().phi, 0.33);
    EXPECT_DOUBLE_EQ(rig.portfolio->getParams().portfolio_max_delta, 30.0); // max_delta=80 未进组件
    EXPECT_DOUBLE_EQ(mgr.persistedVersion(), 0u); // 尚未启动持久化线程，只核对内存 version
    EXPECT_EQ(mgr.liveVersion(), 5u);

    // 主与 .bak 都含 risk 覆盖 → 整份回静态基线（phi=0.2、max_delta=30，且绝无覆盖标志残留）
    writeText(mainP + ".bak", snapshotJson("w1h_snap_risk", 6, "{\"contract_max_delta\":99.0}"));
    HotRig rig2;
    FutuHotParamManager mgr2;
    ASSERT_TRUE(rig2.initMgr(mgr2, lopts, false));
    EXPECT_DOUBLE_EQ(rig2.spread_opts["CZCE.MA701"]->getParams().phi, rig2.glft_defaults.phi);
    EXPECT_DOUBLE_EQ(rig2.portfolio->getParams().portfolio_max_delta, 30.0);
    FutuUiParamStatePOD pod{};
    mgr2.buildParamStatePOD(pod, false);
    for (uint32_t i = 0; i < HP_COUNT; ++i)
        EXPECT_EQ(pod.st.overridden[i], 0) << "key idx " << i;
    removeHotTempDir(dir);
}

TEST(HotFixSnapshot, StartupRejectsInvertedSubTickAndFractionalQtySnapshots)
{
    const std::string dir = makeHotTempDir("snap_cross");
    FutuHotParamManager::LiveOptions lopts;
    lopts.restore_persisted = true;
    lopts.allow_risk = false;
    lopts.state_dir = dir;
    lopts.sid = "w1h_snap_cross";
    const std::string mainP = dir + "/hotparam_state_w1h_snap_cross.json";

    // 主快照 min=2 > max=1（两者都在 [0.1,100] bounds 内！）；.bak base_spread=1.0*min=0.5 全宽 <1 tick → 双拒回基线
    writeText(mainP, snapshotJson("w1h_snap_cross", 3, "{\"min_spread_mult\":2.0,\"max_spread_mult\":1.0}"));
    writeText(mainP + ".bak", snapshotJson("w1h_snap_cross", 2, "{\"base_spread\":1.0,\"min_spread_mult\":0.5}"));
    {
        HotRig rig;
        FutuHotParamManager mgr;
        ASSERT_TRUE(rig.initMgr(mgr, lopts, false));
        GLFTParams p = rig.spread_opts["CZCE.MA701"]->getParams();
        EXPECT_LE(p.min_spread_mult, p.max_spread_mult);
        EXPECT_DOUBLE_EQ(p.min_spread_mult, 1.0);
        EXPECT_DOUBLE_EQ(p.max_spread_mult, 4.0);
        EXPECT_DOUBLE_EQ(rig.quoters["CZCE.MA701"]->config().base_spread, 3.0);
        EXPECT_EQ(mgr.liveVersion(), 1u);
    }

    // per_contract base_qty=2.5（bounds [1,100] 内但非整数）→ 整份拒绝；.bak 含 base_qty=1.0 合法 → 从 .bak 恢复
    writeText(mainP, snapshotJson("w1h_snap_cross", 9, "{\"phi\":0.5}", "{\"CZCE.MA701\":{\"base_qty\":2.5}}"));
    writeText(mainP + ".bak", snapshotJson("w1h_snap_cross", 4, "{\"base_qty\":6}"));
    {
        HotRig rig;
        FutuHotParamManager mgr;
        ASSERT_TRUE(rig.initMgr(mgr, lopts, false));
        EXPECT_DOUBLE_EQ(rig.quoters["CZCE.MA701"]->config().base_qty, 6.0);
        EXPECT_DOUBLE_EQ(rig.spread_opts["CZCE.MA701"]->getParams().phi, rig.glft_defaults.phi); // 未应用主快照 phi=0.5
        EXPECT_EQ(mgr.liveVersion(), 4u);
    }
    removeHotTempDir(dir);
}

// ---------------------------------------------------------------------------
// 3. CORE-13-4 / CORE-13-5：GLFT portfolio_max_delta 同步 + per-contract maxDelta 不被抹平
// ---------------------------------------------------------------------------

TEST(HotFixFlush, MaxDeltaSyncsGlftPortfolioMaxDeltaAndReadback)
{
    HotRig rig;
    FutuHotParamManager mgr;
    FutuHotParamManager::LiveOptions opts;
    opts.restore_persisted = false;
    opts.allow_risk = true;
    ASSERT_TRUE(rig.initMgr(mgr, opts, true));

    HotLiveAck ack;
    mgr.executeLiveCommand(makeSet({{HP_MAX_DELTA, 44.0}}), ack);
    ASSERT_TRUE(ack.ok) << ack.message;
    for (const auto& kv : rig.spread_opts)
        EXPECT_DOUBLE_EQ(kv.second->getParams().portfolio_max_delta, 44.0) << kv.first;
    EXPECT_DOUBLE_EQ(rig.portfolio->getParams().portfolio_max_delta, 44.0);
    EXPECT_DOUBLE_EQ(rig.coordinator->getConfig().modules.portfolio_max_delta, 44.0);
}

TEST(HotFixFlush, ContractMaxDeltaPreservesPerContractStaticDefaults)
{
    HotRig rig;
    FutuHotParamManager mgr;
    // init 之前注入一部分；另一部分由 initLiveParams 从 contract_infos 自动补齐
    mgr.setStaticContractMaxDelta({{"CZCE.MA701", 12.0}});
    FutuHotParamManager::LiveOptions opts;
    opts.restore_persisted = false;
    opts.allow_risk = true;
    ASSERT_TRUE(rig.initMgr(mgr, opts, true));

    // 未显式全局覆盖 contract_max_delta：各自静态差异化 12 / 28 保留，不被 anchor 12 一刀切
    EXPECT_DOUBLE_EQ(pcContractMaxDelta(*rig.portfolio, "CZCE.MA701"), 12.0);
    EXPECT_DOUBLE_EQ(pcContractMaxDelta(*rig.portfolio, "CZCE.MA705"), 28.0);

    // 显式全局热覆盖 contract_max_delta=35 → 统一应用到全部合约
    HotLiveAck ack;
    mgr.executeLiveCommand(makeSet({{HP_CONTRACT_MAX_DELTA, 35.0}}), ack);
    ASSERT_TRUE(ack.ok) << ack.message;
    EXPECT_DOUBLE_EQ(pcContractMaxDelta(*rig.portfolio, "CZCE.MA701"), 35.0);
    EXPECT_DOUBLE_EQ(pcContractMaxDelta(*rig.portfolio, "CZCE.MA705"), 35.0);

    // 恢复 contract_max_delta 基线（overridden=false）→ 逐合约恢复静态 12 / 28（不抖动，回读校验通过）
    HotLiveCommand rst;
    rst.type = HLC_RESET_TO_BASE;
    rst.item_count = 1;
    rst.items[0] = {HP_CONTRACT_MAX_DELTA, -1, 0.0};
    mgr.executeLiveCommand(rst, ack);
    ASSERT_TRUE(ack.ok) << ack.message;
    EXPECT_DOUBLE_EQ(pcContractMaxDelta(*rig.portfolio, "CZCE.MA701"), 12.0);
    EXPECT_DOUBLE_EQ(pcContractMaxDelta(*rig.portfolio, "CZCE.MA705"), 28.0);
}

// ---------------------------------------------------------------------------
// 4. CORE-13-6：diff 纳入 overridden 翻转、ref_version 乐观并发校验
// ---------------------------------------------------------------------------

TEST(HotFixCommand, DiffIncludesOverriddenFlipAndChangedConsistent)
{
    double base[HP_COUNT];
    for (uint32_t i = 0; i < HP_COUNT; ++i) base[i] = 1.0;
    base[HP_BASE_SPREAD] = 3.0;
    base[HP_BASE_QTY] = 10.0;
    HotLiveState cur, next;
    initHotBaselineState(cur, base);
    next = cur;
    next.overridden[HP_BASE_SPREAD] = 1; // 同值但 overridden 0→1

    HotLiveAck a{};
    buildHotStateDiff(cur, next, {}, {}, a);
    EXPECT_EQ(a.diff_total, 1u);
    ASSERT_EQ(a.diff_count, 1u);
    EXPECT_EQ(a.diff[0].spec_idx, HP_BASE_SPREAD);
    EXPECT_EQ(a.diff[0].was_overridden, 0);
    EXPECT_EQ(a.diff[0].now_overridden, 1);
    EXPECT_FALSE(cur == next);

    HotRig rig;
    FutuHotParamManager mgr;
    FutuHotParamManager::LiveOptions opts;
    opts.restore_persisted = false;
    ASSERT_TRUE(rig.initMgr(mgr, opts, true));
    HotLiveAck ack;
    mgr.executeLiveCommand(makeSet({{HP_BASE_SPREAD, 3.0}}), ack); // 值等于基线 3.0，但 overridden 翻转
    ASSERT_TRUE(ack.ok) << ack.message;
    EXPECT_TRUE(ack.changed);
    EXPECT_GE(ack.diff_total, 1u);

    HotLiveCommand rst;
    rst.type = HLC_RESET_TO_BASE;
    rst.item_count = 1;
    rst.items[0] = {HP_BASE_SPREAD, -1, 0};
    mgr.executeLiveCommand(rst, ack); // 3.0→3.0 但 overridden 1→0
    ASSERT_TRUE(ack.ok) << ack.message;
    EXPECT_TRUE(ack.changed);
    EXPECT_GE(ack.diff_total, 1u);
}

TEST(HotFixCommand, RefVersionConflictRejectedOnFormalExecutionOnly)
{
    HotRig rig;
    FutuHotParamManager mgr;
    FutuHotParamManager::LiveOptions opts;
    opts.restore_persisted = false;
    ASSERT_TRUE(rig.initMgr(mgr, opts, true));
    const uint64_t v0 = mgr.liveVersion();

    HotLiveAck ack;
    HotLiveCommand c1 = makeSet({{HP_PHI, 0.31}});
    c1.ref_version = v0; // 匹配当前版本
    mgr.executeLiveCommand(c1, ack);
    ASSERT_TRUE(ack.ok) << ack.message;
    EXPECT_EQ(mgr.liveVersion(), v0 + 1);

    // 陈旧 ref_version 正式提交 → version_conflict，状态/版本均不变
    HotLiveCommand stale = makeSet({{HP_PHI, 0.77}});
    stale.ref_version = v0;
    mgr.executeLiveCommand(stale, ack);
    ASSERT_FALSE(ack.ok);
    EXPECT_STREQ(ack.code, "version_conflict");
    EXPECT_DOUBLE_EQ(rig.spread_opts["CZCE.MA701"]->getParams().phi, 0.31);
    EXPECT_EQ(mgr.liveVersion(), v0 + 1);

    // dry-run 不拦截（预览总是允许）且不升版本
    stale.flags |= HLF_DRY_RUN;
    mgr.executeLiveCommand(stale, ack);
    ASSERT_TRUE(ack.ok) << ack.message;
    EXPECT_TRUE(ack.dry_run);
    EXPECT_EQ(mgr.liveVersion(), v0 + 1);

    // ref_version=0（旧调用方未携带）不拦截，保持向后兼容
    HotLiveCommand noRef = makeSet({{HP_PHI, 0.55}});
    noRef.ref_version = 0;
    mgr.executeLiveCommand(noRef, ack);
    ASSERT_TRUE(ack.ok) << ack.message;
    EXPECT_EQ(mgr.liveVersion(), v0 + 2);
}

// ---------------------------------------------------------------------------
// 5. §5.3 / C3-06③ / C3-07：resolveQuotingParams 委托生产逻辑、unique_ptr、alignas 与 wakeIo
// ---------------------------------------------------------------------------

TEST(HotFixCodeHygiene, ResolveQuotingParamsDelegatesToProductionEffectivePc)
{
    std::unordered_map<std::string, std::pair<double, double>> staticOv;
    staticOv["CZCE.MA701"] = {2.5, 5.0};
    staticOv["INE.ec2701"] = {0.0, 8.0}; // spread 未配置，仅 qty 配置

    struct Case { std::string code; std::pair<double, double> hot; bool hasBs; bool hasBq; };
    const std::vector<Case> cases = {
        {"CZCE.MA701", {2.2, 0.0}, true, false},
        {"INE.ec2701", {0.0, 0.0}, false, false},
        {"CZCE.MA705", {6.0, 12.0}, true, true},
    };
    for (const auto& c : cases)
    {
        std::unordered_map<std::string, std::pair<double, double>> hotOv;
        if (c.hasBs || c.hasBq)
            hotOv[c.code] = c.hot;
        auto got = FutuHotParamManager::resolveQuotingParams(staticOv, c.code, hotOv, 9.0, 10.0);

        HotLiveState st;
        std::memset(&st, 0, sizeof(st));
        st.vals[HP_BASE_SPREAD] = 9.0;
        st.vals[HP_BASE_QTY] = 10.0;
        st.pc[0].bs = c.hot.first;
        st.pc[0].has_bs = c.hasBs ? 1 : 0;
        st.pc[0].bq = c.hot.second;
        st.pc[0].has_bq = c.hasBq ? 1 : 0;
        const double expBs = effectivePcSpread(st, 0, c.code, staticOv);
        const double expBq = effectivePcQty(st, 0, c.code, staticOv);
        EXPECT_DOUBLE_EQ(got.first, expBs);
        EXPECT_DOUBLE_EQ(got.second, expBq);
    }

    // 显式四层优先级语义：合约热参 > 合约静态 > 全局生效值
    auto r1 = FutuHotParamManager::resolveQuotingParams(staticOv, "CZCE.MA701", {{"CZCE.MA701", {2.2, 0.0}}}, 9.0, 10.0);
    EXPECT_DOUBLE_EQ(r1.first, 2.2);
    EXPECT_DOUBLE_EQ(r1.second, 5.0);
    auto r2 = FutuHotParamManager::resolveQuotingParams(staticOv, "INE.ec2701", {{"INE.ec2701", {4.0, 7.0}}}, 9.0, 10.0);
    EXPECT_DOUBLE_EQ(r2.first, 4.0); // 热覆盖 spread 胜（即便静态 spread=0 未配）
    EXPECT_DOUBLE_EQ(r2.second, 7.0);
}

TEST(HotFixCodeHygiene, UniquePtrLiveReinitDtorPersistenceAndBridgeAlignAndWakeIo)
{
    const std::string dir = makeHotTempDir("uniq_live");
    {
        HotRig rig;
        FutuHotParamManager mgr; // 默认构造（不在头文件内联实例化不完整类型）
        FutuHotParamManager::LiveOptions lopts;
        lopts.restore_persisted = true;
        lopts.state_dir = dir;
        lopts.sid = "w1h_uniq";
        ASSERT_TRUE(rig.initMgr(mgr, lopts, false));
        ASSERT_TRUE(mgr.startLivePersistence());
        HotLiveAck ack;
        mgr.executeLiveCommand(makeSet({{HP_PHI, 0.28}}), ack);
        ASSERT_TRUE(ack.ok);
        // 同一实例重复 initLiveParams：先停旧持久化线程再重建 unique_ptr<LiveData>，无泄漏/悬垂
        ASSERT_TRUE(rig.initMgr(mgr, lopts, false));
        ASSERT_TRUE(mgr.isLiveMode());
        // 析构函数负责 stopLivePersistence() + unique_ptr 释放（不显式 stop）
    }
    removeHotTempDir(dir);

    EXPECT_EQ(alignof(FutuUiBridge) % 64u, 0u);
    EXPECT_EQ(sizeof(FutuUiBridge) % 64u, 0u);
    FutuUiBridge unstarted;
    unstarted.wakeIo(); // 未启动桥调用 wakeIo 必须安全空操作、不崩不抛
}

// ---------------------------------------------------------------------------
// 6. §4.6：C++ UI 桥 writer 角色冗余流量裁剪、控制帧照收、md_age_ms 实时增长
// ---------------------------------------------------------------------------

TEST(HotFixUiBridge, WriterSkipsSnapshotAndEventsButReceivesControlAndParamFrames)
{
    FutuUiBridge b;
    FutuUiBridge::Config cfg;
    cfg.enabled = true;
    cfg.port = 0;
    cfg.interval_ms = 500;
    cfg.token = "view_tok_w1h";
    cfg.sid = "w1h_bridge";
    cfg.param_control_enabled = true;
    cfg.control_token = "ctrl_tok_w1h";
    cfg.param_codes = {"CZCE.MA701"};
    ASSERT_TRUE(b.start(cfg));
    b.publishSnapshot(makeBridgeSnap());

    FutuUiParamStatePOD ps{};
    ps.version = 1;
    ps.persisted_version = 1;
    ps.contract_count = 1;
    ps.codes[0][0] = '\0';
    std::memcpy(ps.codes[0], "CZCE.MA701", 10);
    ps.st.vals[HP_BASE_SPREAD] = 3.0;
    for (uint32_t i = 0; i < HP_COUNT; ++i) ps.base_defaults[i] = 3.0;
    b.publishParamState(ps, true);

    ClientBuf writer{connectLoopbackBridge(b.boundPort()), {}};
    ClientBuf mon{connectLoopbackBridge(b.boundPort()), {}};
    ASSERT_GE(writer.fd, 0);
    ASSERT_GE(mon.fd, 0);

    // writer: auth 携带 role:"writer" → 不收 snapshot，但收 authed + param_state
    ASSERT_EQ(readOneType(writer, "hello").empty(), false);
    sendJsonLineBridge(writer.fd, "{\"cmd\":\"auth\",\"token\":\"view_tok_w1h\",\"role\":\"writer\"}");
    ASSERT_NE(readOneType(writer, "authed", 2000).find("\"ok\":true"), std::string::npos);
    ASSERT_FALSE(readOneType(writer, "param_state", 2000).empty());
    sendJsonLineBridge(writer.fd, "{\"cmd\":\"admin_auth\",\"token\":\"ctrl_tok_w1h\",\"want_market_data\":false}");
    ASSERT_NE(readOneType(writer, "admin_authed", 2000).find("\"ok\":true"), std::string::npos);

    // monitor: 常规 auth → 收 snapshot
    ASSERT_EQ(readOneType(mon, "hello").empty(), false);
    sendJsonLineBridge(mon.fd, "{\"cmd\":\"auth\",\"token\":\"view_tok_w1h\"}");
    ASSERT_NE(readOneType(mon, "authed", 2000).find("\"ok\":true"), std::string::npos);

    // 先安静排空 150ms 认证期残余帧，确保后续观察窗口只统计周期推送/事件流
    {
        std::vector<std::string> tmp;
        writer.backlog.clear();
        mon.backlog.clear();
        drainSocket(writer, tmp, 150);
        drainSocket(mon, tmp, 150);
    }

    std::vector<std::string> wLines, mLines;
    const uint64_t winEnd = steadyMsTest() + 1300; // 跨 >=2 个 500ms 周期
    bool pushedEv = false;
    while (steadyMsTest() < winEnd)
    {
        if (!pushedEv && steadyMsTest() + 900 >= winEnd)
        {
            b.pushEvent("trade", "CZCE.MA701", 1.0, 3420.0, "w1h test trade");
            pushedEv = true;
        }
        drainSocket(writer, wLines, 0);
        drainSocket(mon, mLines, 40);
    }
    EXPECT_GT(countMsgType(mLines, "snapshot"), 0) << "monitor 必须收到周期 snapshot";
    EXPECT_GT(countMsgType(mLines, "events"), 0) << "monitor 必须收到事件流";
    EXPECT_EQ(countMsgType(wLines, "snapshot"), 0) << "writer 不得收到周期 snapshot";
    EXPECT_EQ(countMsgType(wLines, "events"), 0) << "writer 不得收到 events 流";

    // writer 发写命令 → 正常入队并收到 param_ack 与新 param_state，仍不收 snapshot
    wLines.clear();
    sendJsonLineBridge(writer.fd, "{\"cmd\":\"set_params\",\"cmd_seq\":4242,\"dry_run\":true,\"values\":{\"phi\":0.25}}");
    HotLiveCommand popped[4];
    uint32_t nPop = 0;
    const uint64_t popEnd = steadyMsTest() + 2000;
    while (steadyMsTest() < popEnd && nPop == 0)
    {
        nPop = b.popParamCmds(popped, 4);
        if (!nPop) usleep(10000);
    }
    ASSERT_EQ(nPop, 1u);
    EXPECT_GT(popped[0].conn_id, 0u) << "弹出的命令必须携带有效源连接 conn_id 供路由回执";
    EXPECT_EQ(popped[0].cmd_seq, 4242u) << "弹出的命令必须保留客户端发来的 cmd_seq=4242";
    HotLiveAck ack{};
    ack.conn_id = popped[0].conn_id;
    ack.cmd_seq = popped[0].cmd_seq;
    ack.ok = 1;
    ack.dry_run = 1;
    ack.changed = 1;
    ack.wall_ms = futu::wallNowMs();
    std::snprintf(ack.code, sizeof(ack.code), "ok");
    b.pushParamAck(ack);
    ps.version = 2;
    b.publishParamState(ps, true);
    b.wakeIo(); // 公开非虚 wakeIo 显式唤醒

    const uint64_t ackEnd = steadyMsTest() + 2000;
    bool gotAck = false, gotStateV2 = false;
    while (steadyMsTest() < ackEnd && !(gotAck && gotStateV2))
    {
        std::vector<std::string> batch;
        drainSocket(writer, batch, 30);
        for (const auto& l : batch)
        {
            wLines.push_back(l);
            if (l.find("\"type\":\"param_ack\"") != std::string::npos) gotAck = gotAck || hasAckSeq({l}, 4242, true);
            if (l.find("\"type\":\"param_state\"") != std::string::npos && l.find("\"version\":2") != std::string::npos)
                gotStateV2 = true;
        }
    }
    EXPECT_TRUE(gotAck) << "writer 必须收到自己的 param_ack";
    EXPECT_TRUE(gotStateV2) << "writer 必须收到新 param_state 广播";
    EXPECT_EQ(countMsgType(wLines, "snapshot"), 0) << "整个过程中 writer 均不应收到 snapshot";

    ::close(writer.fd);
    ::close(mon.fd);
    b.stop();
}

TEST(HotFixUiBridge, PasswordlessBridgeWriterDeclaredAtAdminAuthOrSubscribe)
{
    FutuUiBridge b;
    FutuUiBridge::Config cfg;
    cfg.enabled = true;
    cfg.port = 0;
    cfg.interval_ms = 500;
    cfg.token = ""; // 免密桥
    cfg.sid = "w1h_bridge";
    cfg.param_control_enabled = true;
    cfg.control_token = "ctrl_tok_w1h";
    cfg.param_codes = {"CZCE.MA701"};
    ASSERT_TRUE(b.start(cfg));
    b.publishSnapshot(makeBridgeSnap());
    FutuUiParamStatePOD ps{};
    ps.version = 1;
    b.publishParamState(ps, true);

    // writer A：免密桥不发 auth（hello.auth_required=false），直接 admin_auth 带 want_market_data=false
    ClientBuf wa{connectLoopbackBridge(b.boundPort()), {}};
    ASSERT_GE(wa.fd, 0);
    ASSERT_NE(readOneType(wa, "hello", 2000).find("\"auth_required\":false"), std::string::npos);
    sendJsonLineBridge(wa.fd, "{\"cmd\":\"admin_auth\",\"token\":\"ctrl_tok_w1h\",\"want_market_data\":false}");
    ASSERT_NE(readOneType(wa, "admin_authed", 2000).find("\"ok\":true"), std::string::npos);
    ASSERT_FALSE(readOneType(wa, "param_state", 2000).empty());

    // writer B：先发 subscribe {role:"writer"} 声明角色，再 admin_auth
    ClientBuf wb{connectLoopbackBridge(b.boundPort()), {}};
    ASSERT_GE(wb.fd, 0);
    readOneType(wb, "hello", 2000);
    sendJsonLineBridge(wb.fd, "{\"cmd\":\"subscribe\",\"role\":\"writer\",\"want_market_data\":false}");
    ASSERT_NE(readOneType(wb, "subscribed", 2000).find("\"ok\":true"), std::string::npos);
    sendJsonLineBridge(wb.fd, "{\"cmd\":\"admin_auth\",\"token\":\"ctrl_tok_w1h\"}");
    ASSERT_NE(readOneType(wb, "admin_authed", 2000).find("\"ok\":true"), std::string::npos);

    {
        std::vector<std::string> tmp;
        wa.backlog.clear();
        wb.backlog.clear();
        drainSocket(wa, tmp, 120);
        drainSocket(wb, tmp, 120);
    }
    std::vector<std::string> la, lb;
    const uint64_t end = steadyMsTest() + 1100;
    while (steadyMsTest() < end)
    {
        drainSocket(wa, la, 0);
        drainSocket(wb, lb, 40);
    }
    EXPECT_EQ(countMsgType(la, "snapshot"), 0);
    EXPECT_EQ(countMsgType(lb, "snapshot"), 0);

    ::close(wa.fd);
    ::close(wb.fd);
    b.stop();
}

TEST(HotFixUiBridge, MdAgeMsUsesSerializationWallClockAndNeverUnderflows)
{
    FutuUiSnapshotData s = makeBridgeSnap();
    const uint64_t lastTick = futu::wallNowMs() - 50;
    s.wall_ms = lastTick - 5000; // 快照组装时刻故意设在 tick 之前（模拟旧快照冻结重发）
    s.contracts[0].last_tick_wall_ms = lastTick;

    auto parseAge = [](const std::string& js) -> int64_t {
        rapidjson::Document d;
        d.Parse(js.c_str(), js.size());
        EXPECT_FALSE(d.HasParseError());
        return d["contracts"][0]["md_age_ms"].GetInt64();
    };

    const int64_t age1 = parseAge(FutuUiBridge::snapshotToJson(s, 0, 1, 1));
    EXPECT_GE(age1, 0);
    usleep(150 * 1000); // 同一快照对象原样不动，仅时间流逝
    const int64_t age2 = parseAge(FutuUiBridge::snapshotToJson(s, 0, 2, 1));
    EXPECT_GT(age2, age1) << "md_age_ms 必须随序列化时刻增长，而非冻结在 s.wall_ms - last_tick";
    EXPECT_GE(age2 - age1, 100);

    // last_tick_wall_ms=0 → -1（无 tick）；未来时间戳（时钟微偏）→ >=0 绝不无符号下溢
    s.contracts[0].last_tick_wall_ms = 0;
    EXPECT_EQ(parseAge(FutuUiBridge::snapshotToJson(s, 0, 3, 1)), -1);
    s.contracts[0].last_tick_wall_ms = futu::wallNowMs() + 60000;
    EXPECT_GE(parseAge(FutuUiBridge::snapshotToJson(s, 0, 4, 1)), 0);
}

