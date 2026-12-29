#include "gtest/gtest.h"
#include "../WtFutuCore/monitor/FutuUiBridge.h"
#include "../WtFutuCore/monitor/MonitorBridge.h"
#include "../WtFutuCore/core/FutuPortfolio.h"
#include "../WtUftCore/WtHelper.h"
#include <rapidjson/document.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace futu;

namespace
{

uint64_t nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

int connectLoopback(uint16_t port)
{
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
    {
        ::close(fd);
        return -1;
    }
    struct timeval tv {2, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return fd;
}

void sendLine(int fd, const std::string& s)
{
    std::string line = s + "\n";
    size_t off = 0;
    while (off < line.size())
    {
        ssize_t n = ::send(fd, line.data() + off, line.size() - off, MSG_NOSIGNAL);
        if (n <= 0) break;
        off += static_cast<size_t>(n);
    }
}

// 读取下一行 JSON（带 2.5s 截止时间），超时/断开返回空串
std::string readLine(int fd, uint64_t deadlineSteadyMs = 0)
{
    uint64_t dl = deadlineSteadyMs ? deadlineSteadyMs : (nowMs() + 2500);
    std::string line;
    char c = 0;
    while (nowMs() < dl)
    {
        ssize_t n = ::recv(fd, &c, 1, MSG_DONTWAIT);
        if (n == 1)
        {
            if (c == '\n') return line;
            line.push_back(c);
            continue;
        }
        if (n == 0) return line.empty() ? "" : line;
        usleep(2000);
    }
    return line.empty() ? "" : line;
}

std::string waitForType(int fd, const std::string& wantType, uint64_t timeoutMs = 3000)
{
    uint64_t dl = nowMs() + timeoutMs;
    while (nowMs() < dl)
    {
        std::string l = readLine(fd, dl);
        if (l.empty()) continue;
        rapidjson::Document d;
        d.Parse(l.c_str());
        if (!d.HasParseError() && d.IsObject() && d.HasMember("type") &&
            std::string(d["type"].GetString()) == wantType)
            return l;
    }
    return "";
}

FutuUiSnapshotData makeSnap(uint32_t qphaseVal = 0, double pnlVal = -123.5)
{
    FutuUiSnapshotData s;
    s.wall_ms = FutuUiBridge::wallMsNow();
    s.tdate = 20261223;
    std::snprintf(s.sid, sizeof(s.sid), "futu_mm_ma_live");
    std::snprintf(s.anchor_code, sizeof(s.anchor_code), "CZCE.MA701");
    s.phase = 0;
    s.qphase = static_cast<int>(qphaseVal);
    s.close_basis_valid = 1;
    s.daily_pnl = pnlVal;
    s.unrealized_pnl = pnlVal;
    s.total_delta = 1.0;
    s.max_loss = 50000.0;
    s.max_delta_soft = 30.0;
    s.contract_count = 1;
    std::snprintf(s.contracts[0].code, sizeof(s.contracts[0].code), "CZCE.MA701");
    s.contracts[0].last_price = 3426.5;
    s.contracts[0].bid1 = 3426.0;
    s.contracts[0].ask1 = 3427.0;
    s.contracts[0].preclose = 3410.0;
    s.contracts[0].tick_size = 1.0;
    s.contracts[0].base_spread = 2.5;
    s.contracts[0].base_qty = 4.0;
    std::snprintf(s.contracts[0].bs_src, sizeof(s.contracts[0].bs_src), "contract-hotparam");
    std::snprintf(s.contracts[0].bq_src, sizeof(s.contracts[0].bq_src), "contract-config");
    s.contracts[0].last_tick_wall_ms = s.wall_ms - 50;
    s.contracts[0].close_basis_ok = 1;
    s.contracts[0].is_active = 1;
    return s;
}

} // namespace

TEST(FutuUiBridgeTest, DisabledByDefaultIsNoopAndLockFreePath)
{
    FutuUiBridge b;
    EXPECT_FALSE(b.isEnabled());
    FutuUiSnapshotData s = makeSnap();
    b.publishSnapshot(s);
    b.pushTrade("CZCE.MA701", true, true, 3426.0, 1);
    EXPECT_FALSE(b.pushEvent("custom", "X", 1, 2, "noop"));
    FutuUiSnapshotData out;
    EXPECT_FALSE(b.readSnapshot(out));
    EXPECT_EQ(b.droppedEvents(), 0u);
}

TEST(FutuUiBridgeTest, SeqLockConcurrentReadNeverTorn)
{
    FutuUiBridge b;
    FutuUiBridge::Config cfg;
    cfg.enabled = true;
    cfg.port = 0; // 临时回环端口
    cfg.interval_ms = 500;
    cfg.sid = "t_seq";
    ASSERT_TRUE(b.start(cfg));
    ASSERT_NE(b.boundPort(), 0u);

    b.publishSnapshot(makeSnap(0, 1000.0));
    std::atomic<bool> stopReader{false};
    std::atomic<int> mismatches{0};
    std::thread reader([&]() {
        FutuUiSnapshotData out;
        int okCount = 0;
        while (!stopReader.load() && okCount < 3000)
        {
            if (b.readSnapshot(out))
            {
                ++okCount;
                // 每次发布将 daily_pnl 与 unrealized_pnl 设成同一标记值，撕裂读必然不等
                if (std::abs(out.daily_pnl - out.unrealized_pnl) > 1e-9)
                    mismatches.fetch_add(1);
            }
        }
    });
    for (int i = 0; i < 300; ++i)
    {
        double v = 1000.0 + i;
        FutuUiSnapshotData s = makeSnap(0, v);
        s.unrealized_pnl = v;
        b.publishSnapshot(s);
    }
    stopReader.store(true);
    reader.join();
    EXPECT_EQ(mismatches.load(), 0);

    // 校验枚举字符串映射
    EXPECT_STREQ(FutuUiBridge::qphaseStr(0), "NORMAL");
    EXPECT_STREQ(FutuUiBridge::qphaseStr(3), "ERROR");
    EXPECT_STREQ(FutuUiBridge::qphaseStr(4), "RISK_HALTED");
    EXPECT_STREQ(FutuUiBridge::closeoutStr(7), "RETRYING");
    EXPECT_STREQ(FutuUiBridge::phaseStr(1), "CLOSEOUT");

    b.stop();
    EXPECT_FALSE(b.isEnabled());
    b.stop(); // 幂等
}

TEST(FutuUiBridgeTest, SocketRoundTripReadonlyAndEvents)
{
    FutuUiBridge b;
    FutuUiBridge::Config cfg;
    cfg.enabled = true;
    cfg.port = 0;
    cfg.interval_ms = 500;
    cfg.sid = "futu_mm_test";
    ASSERT_TRUE(b.start(cfg));
    b.publishSnapshot(makeSnap());

    int fd = connectLoopback(b.boundPort());
    ASSERT_GE(fd, 0);

    std::string hello = readLine(fd);
    rapidjson::Document dh;
    dh.Parse(hello.c_str());
    ASSERT_FALSE(dh.HasParseError()) << hello;
    EXPECT_STREQ(dh["type"].GetString(), "hello");
    EXPECT_TRUE(dh["readonly"].GetBool());
    EXPECT_FALSE(dh["auth_required"].GetBool());

    sendLine(fd, "{\"cmd\":\"refresh\"}");
    std::string snap = waitForType(fd, "snapshot");
    rapidjson::Document ds;
    ds.Parse(snap.c_str());
    ASSERT_FALSE(ds.HasParseError()) << snap;
    EXPECT_STREQ(ds["sid"].GetString(), "futu_mm_ma_live");
    EXPECT_STREQ(ds["engine"]["qphase_str"].GetString(), "NORMAL");
    EXPECT_DOUBLE_EQ(ds["portfolio"]["daily_pnl"].GetDouble(), -123.5);
    ASSERT_EQ(ds["contracts"].Size(), 1u);
    EXPECT_STREQ(ds["contracts"][0]["base_spread_src"].GetString(), "contract-hotparam");
    EXPECT_DOUBLE_EQ(ds["contracts"][0]["base_qty"].GetDouble(), 4.0);
    EXPECT_GE(ds["contracts"][0]["md_age_ms"].GetInt(), 0);

    // 写命令必须被拒绝（物理只读桥）
    sendLine(fd, "{\"cmd\":\"set_param\",\"key\":\"base_spread\",\"value\":99}");
    bool gotReadonlyErr = false;
    for (int i = 0; i < 5; ++i)
    {
        std::string l = readLine(fd);
        if (l.find("readonly bridge") != std::string::npos) { gotReadonlyErr = true; break; }
    }
    EXPECT_TRUE(gotReadonlyErr);

    // 状态差分事件与成交流事件
    FutuUiSnapshotData s2 = makeSnap(1 /*TOXICITY*/);
    b.publishSnapshot(s2);
    b.pushTrade("CZCE.MA701", true, true, 3427.5, 2);

    bool sawPhase = false, sawTrade = false;
    uint64_t dl = nowMs() + 3000;
    while (nowMs() < dl && !(sawPhase && sawTrade))
    {
        std::string l = readLine(fd, dl);
        if (l.find("\"type\":\"events\"") == std::string::npos) continue;
        rapidjson::Document de;
        de.Parse(l.c_str());
        if (!de.IsObject() || !de.HasMember("items")) continue;
        const auto& arr = de["items"];
        for (rapidjson::SizeType i = 0; i < arr.Size(); ++i)
        {
            std::string et = arr[i]["etype"].GetString();
            if (et == "phase_change" && std::string(arr[i]["text"].GetString()) == "NORMAL->TOXICITY") sawPhase = true;
            if (et == "trade" && std::string(arr[i]["code"].GetString()) == "CZCE.MA701" &&
                arr[i]["v1"].GetDouble() == 2.0) sawTrade = true;
        }
    }
    EXPECT_TRUE(sawPhase);
    EXPECT_TRUE(sawTrade);

    sendLine(fd, "{\"cmd\":\"ping\"}");
    std::string pong = waitForType(fd, "pong", 2000);
    EXPECT_NE(pong.find("pong"), std::string::npos) << pong;

    ::close(fd);
    b.stop();
}

TEST(FutuUiBridgeTest, TokenAuthGateAndConcurrentProducerNonBlocking)
{
    FutuUiBridge b;
    FutuUiBridge::Config cfg;
    cfg.enabled = true;
    cfg.port = 0;
    cfg.token = "tok_secret_1";
    cfg.sid = "auth_test";
    ASSERT_TRUE(b.start(cfg));
    b.publishSnapshot(makeSnap());

    // 1) 错误 token 被拒
    int fd1 = connectLoopback(b.boundPort());
    ASSERT_GE(fd1, 0);
    readLine(fd1); // hello
    sendLine(fd1, "{\"cmd\":\"auth\",\"token\":\"bad\"}");
    std::string r1 = readLine(fd1);
    EXPECT_NE(r1.find("\"ok\":false"), std::string::npos) << r1;
    ::close(fd1);

    // 2) 并发生产者非阻塞压测：即便队列满也立即丢弃返回，绝不卡死
    uint64_t t0 = nowMs();
    std::vector<std::thread> pool;
    for (int k = 0; k < 4; ++k)
    {
        pool.emplace_back([&]() {
            for (int i = 0; i < 50000; ++i)
                b.pushEvent("stress", "CZCE.MA701", i, 1.0, "stress");
        });
    }
    for (auto& t : pool) t.join();
    uint64_t elapsed = nowMs() - t0;
    EXPECT_LT(elapsed, 3000u) << "lock-free ring enqueue must never block on full ring";

    // 3) 正确 token 认证后立刻收到快照
    int fd2 = connectLoopback(b.boundPort());
    ASSERT_GE(fd2, 0);
    readLine(fd2); // hello
    sendLine(fd2, std::string("{\"cmd\":\"auth\",\"token\":\"") + "tok_secret_1\"}");
    std::string authLine = readLine(fd2, nowMs() + 2000);
    EXPECT_NE(authLine.find("\"ok\":true"), std::string::npos) << authLine;
    std::string snap = waitForType(fd2, "snapshot", 3000);
    EXPECT_FALSE(snap.empty()) << "auth success should immediately deliver a snapshot";
    ::close(fd2);
    b.stop();
}

TEST(MonitorBridgeAsyncTest, OffloadsIoAndWritesCompatibleSchema)
{
    FutuPortfolio pf;
    pf.addContract("CZCE.MA701", 10.0, 1.0, 1.0, 100.0, 30.0, 0.0);
    pf.setShadowFromEngine("CZCE.MA701", 3.0, 100.0, 50.0);
    pf.markToMarket("CZCE.MA701", 3438.5);

    // 幂等清理上次运行的产物，保证重复执行不受历史 append 影响
    std::remove((std::string(WtHelper::getOutputDir()) + "test_async_mb_unit/trades.csv").c_str());
    std::remove((std::string(WtHelper::getOutputDir()) + "test_async_mb_unit/funds.csv").c_str());
    std::remove((std::string(WtHelper::getStraDataDir()) + "test_async_mb_unit.json").c_str());

    MonitorBridge mb;
    MonitorBridge::Config cfg;
    cfg.enabled = true;
    cfg.flush_interval_ms = 200;
    mb.init("test_async_mb_unit", &pf, cfg);

    // 连续追加 500 笔成交在调用线程上应只是入队（毫秒级），文件 IO 由后台完成
    uint64_t t0 = nowMs();
    for (int i = 0; i < 500; ++i)
        mb.appendTrade("CZCE.MA701", true, true, 202612222100ULL + i, 3438.5 + i, 1.0, "tag1");
    uint64_t producerElapsed = nowMs() - t0;
    EXPECT_LT(producerElapsed, 500u) << "appendTrade producer should not do synchronous file I/O";

    mb.onSessionEnd(nullptr, 20261222);
    mb.stop(); // 排空并 join
    mb.stop(); // 幂等

    // 校验 trades.csv 行数与数值契约
    std::string csvPath = std::string(WtHelper::getOutputDir()) + "test_async_mb_unit/trades.csv";
    std::ifstream cf(csvPath.c_str());
    ASSERT_TRUE(cf.good()) << csvPath;
    std::string content((std::istreambuf_iterator<char>(cf)), std::istreambuf_iterator<char>());
    std::istringstream iss(content);
    std::string line;
    int lines = 0;
    std::getline(iss, line);
    EXPECT_EQ(line, "code,time,direct,action,price,qty,tag,fee,barno");
    while (std::getline(iss, line)) if (!line.empty()) ++lines;
    EXPECT_EQ(lines, 500);

    // 校验 stradata JSON 契约字段
    std::string jsonPath = std::string(WtHelper::getStraDataDir()) + "test_async_mb_unit.json";
    std::ifstream jf(jsonPath.c_str());
    ASSERT_TRUE(jf.good()) << jsonPath;
    std::string js((std::istreambuf_iterator<char>(jf)), std::istreambuf_iterator<char>());
    rapidjson::Document d;
    d.Parse(js.c_str());
    ASSERT_FALSE(d.HasParseError()) << js;
    ASSERT_TRUE(d.HasMember("positions") && d["positions"].IsArray());
    ASSERT_EQ(d["positions"].Size(), 1u);
    EXPECT_STREQ(d["positions"][0]["code"].GetString(), "CZCE.MA701");
    EXPECT_DOUBLE_EQ(d["positions"][0]["volume"].GetDouble(), 3.0);
    ASSERT_TRUE(d["positions"][0]["details"].IsArray() && d["positions"][0]["details"].Size() == 1u);
    EXPECT_TRUE(d["positions"][0]["details"][0]["long"].GetBool());
    EXPECT_DOUBLE_EQ(d["positions"][0]["details"][0]["price"].GetDouble(), 3438.5);
    EXPECT_TRUE(d.HasMember("fund") && d["fund"].HasMember("total_profit"));
    EXPECT_EQ(d["fund"]["tdate"].GetUint(), 20261222u);
}

TEST(FutuUiBridgeTest, HotPathPublishCostBenchmark)
{
    // 离线测量 1Hz 发布单次成本与事件入队成本（无客户端连接时发布与有客户端时路径开销一致）
    FutuUiBridge b;
    FutuUiBridge::Config cfg;
    cfg.enabled = true;
    cfg.port = 0;
    cfg.sid = "bench";
    ASSERT_TRUE(b.start(cfg));

    // 预热
    FutuUiSnapshotData s = makeSnap();
    for (int i = 0; i < 1000; ++i) { s.wall_ms += 1; b.publishSnapshot(s); }

    const int N = 50000;
    uint64_t t0 = nowMs();
    for (int i = 0; i < N; ++i)
    {
        s.daily_pnl = -100.0 - i;
        s.unrealized_pnl = s.daily_pnl;
        b.publishSnapshot(s);
    }
    uint64_t pubMs = nowMs() - t0;

    uint64_t t1 = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    for (int i = 0; i < N; ++i)
        b.pushTrade("CZCE.MA701", true, true, 3426.0, 1.0);
    uint64_t pushNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count() - t1;

    double avgPubNs = static_cast<double>(pubMs) * 1e6 / N;
    double avgPushNs = static_cast<double>(pushNs) / N;
    std::printf("[ BENCH ] FutuUiBridge publishSnapshot avg=%.1f ns, pushTrade(含环形队列满丢弃) avg=%.1f ns\n",
                avgPubNs, avgPushNs);
    std::fflush(stdout);

    // 宽松上界防 CI 抖动（预算红线 ≤5000ns；实测通常数百 ns）
    EXPECT_LT(avgPubNs, 5000.0);
    EXPECT_LT(avgPushNs, 5000.0);
    b.stop();
}

#include "../WtFutuCore/config/FutuHotParamManager.h"

TEST(FutuUiBridgeReviewFixes, BatchSourceTagsMatchSingleCallAndNoHeapStringSemantics)
{
    FutuHotParamManager hpm; // 未 register 状态亦可测默认分支
    std::vector<std::string> codes = {"CZCE.MA701", "INE.ec2701", "CZCE.MA705"};
    std::unordered_map<std::string, std::pair<double, double>> staticOv;
    staticOv["CZCE.MA705"] = {2.0, 5.0};

    std::vector<std::pair<const char*, const char*>> tags;
    hpm.getQuotingSourceTagsBatch(codes, staticOv, tags);
    ASSERT_EQ(tags.size(), codes.size());
    for (size_t i = 0; i < codes.size(); ++i)
    {
        std::string oneS = hpm.getQuotingSourceTag(codes[i], true, staticOv);
        std::string oneQ = hpm.getQuotingSourceTag(codes[i], false, staticOv);
        EXPECT_EQ(oneS, std::string(tags[i].first));
        EXPECT_EQ(oneQ, std::string(tags[i].second));
        EXPECT_GT(std::strlen(tags[i].first), 0u); // 字面量非空且 NUL 结尾有效
    }
}

TEST(FutuUiBridgeReviewFixes, NoClientEventsCountedSeparatelyFromRingOverflow)
{
    FutuUiBridge b;
    FutuUiBridge::Config cfg;
    cfg.enabled = true;
    cfg.port = 0;
    cfg.sid = "nocli";
    ASSERT_TRUE(b.start(cfg));
    b.publishSnapshot(makeSnap());

    // 无客户端在线时推 5 个事件，IO 线程消费但不构造发送 → 计入 evt_no_client 而非 _dropped
    for (int i = 0; i < 5; ++i)
        b.pushEvent("custom", "CZCE.MA701", i, 0, "offline evt");

    uint64_t dl = nowMs() + 2000;
    while (b.noClientEvents() < 5 && nowMs() < dl)
        usleep(20000);

    EXPECT_EQ(b.noClientEvents(), 5u);
    EXPECT_EQ(b.droppedEvents(), 0u); // 环满丢弃仍为 0

    std::string js = FutuUiBridge::snapshotToJson(makeSnap(), b.droppedEvents(), 1, 0, b.noClientEvents());
    rapidjson::Document d;
    d.Parse(js.c_str());
    ASSERT_FALSE(d.HasParseError());
    EXPECT_EQ(d["ui_health"]["evt_no_client"].GetUint64(), 5u);
    EXPECT_EQ(d["ui_health"]["evt_dropped"].GetUint64(), 0u);
    b.stop();
}

TEST(FutuUiBridgeReviewFixes, IdleUnauthenticatedSocketReclaimedWithin6Seconds)
{
    FutuUiBridge b;
    FutuUiBridge::Config cfg;
    cfg.enabled = true;
    cfg.port = 0;
    cfg.token = "need_tok";
    cfg.sid = "idle_test";
    ASSERT_TRUE(b.start(cfg));
    b.publishSnapshot(makeSnap());

    // 连接后一言不发 → 桥应在约 5s 主动断开它（防占满 8 个名额）
    int fd = connectLoopback(b.boundPort());
    ASSERT_GE(fd, 0);
    readLine(fd, nowMs() + 1500); // hello
    uint64_t t0 = nowMs();
    bool closedByBridge = false;
    char c;
    while (nowMs() - t0 < 6500)
    {
        ssize_t n = ::recv(fd, &c, 1, MSG_DONTWAIT);
        if (n == 0) { closedByBridge = true; break; }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) { usleep(100000); continue; }
        // 忽略桥已发的其它字节，继续等 EOF
    }
    EXPECT_TRUE(closedByBridge) << "idle unauthenticated client must be closed by bridge";
    ::close(fd);

    // 回收槽位后正常带 token 客户端仍可连入
    int fd2 = connectLoopback(b.boundPort());
    ASSERT_GE(fd2, 0);
    readLine(fd2, nowMs() + 1500);
    sendLine(fd2, "{\"cmd\":\"auth\",\"token\":\"need_tok\"}");
    std::string authLine = readLine(fd2, nowMs() + 2000);
    EXPECT_NE(authLine.find("\"ok\":true"), std::string::npos) << authLine;
    ::close(fd2);
    b.stop();
}
