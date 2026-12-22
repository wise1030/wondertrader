/*!
 * \file test_rfq_v63_gateway.cpp
 * \brief v6.3 官方 SDK 勘误回归测试：
 *   1. CTP ForQuoteSysID 分交易所规则（DCE/CZCE 填、CFFEX 豁免、超长拒绝、可配置豁免集）；
 *   2. CTP MD SubscribeForQuoteRsp 专用会话（过滤/分批/流控重试/重连重订阅/回调透传/stop 幂等无死锁）；
 *   3. Esunny Direct 归一化（'B'->66、'S'->83、'N'/未知->0）。
 * 全部离线运行（Fake CThostFtdcMdApi 注入），不连接任何柜台。
 */
#include "gtest/gtest/gtest.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <boost/filesystem.hpp>

#include "../TraderCTP/CtpRfqRules.h"
#include "../TraderCTP/CtpMdRfqSession.h"
#include "../TraderEsunny/EsunnyRfqRules.h"

namespace {

bool waitFor(const std::function<bool()>& cond, int timeoutMs = 2000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        if (cond()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return cond();
}

struct LoginRec {
    std::string broker, user, pass;
    int reqId = 0;
};

struct MdFakeState {
    std::mutex mtx;
    CThostFtdcMdSpi* spi = nullptr;
    bool sawNullSpi = false;
    int initCount = 0;
    int releaseCount = 0;
    std::vector<std::string> registeredFronts;
    std::string tradingDay = "20261222";
    std::vector<LoginRec> logins;
    std::vector<std::vector<std::string>> okBatches;   // 返回 0 的订阅批次
    int subAttempts = 0;
    int failFirstNAttempts = 0;

    std::vector<std::string> allOkInstruments() const
    {
        std::vector<std::string> out;
        for (const auto& b : okBatches)
            out.insert(out.end(), b.begin(), b.end());
        return out;
    }

    std::vector<int> okBatchSizes() const
    {
        std::vector<int> out;
        for (const auto& b : okBatches) out.push_back(static_cast<int>(b.size()));
        return out;
    }
};

class FakeMdApi : public CThostFtdcMdApi
{
public:
    explicit FakeMdApi(std::shared_ptr<MdFakeState> st) : m_st(std::move(st)) {}
    ~FakeMdApi() = default;

    void Release() override
    {
        {
            std::lock_guard<std::mutex> lock(m_st->mtx);
            ++m_st->releaseCount;
        }
        delete this;
    }
    void Init() override
    {
        std::lock_guard<std::mutex> lock(m_st->mtx);
        ++m_st->initCount;
    }
    int Join() override { return 0; }
    const char* GetTradingDay() override
    {
        std::lock_guard<std::mutex> lock(m_st->mtx);
        return m_st->tradingDay.c_str();
    }
    void RegisterFront(char* pszFrontAddress) override
    {
        std::lock_guard<std::mutex> lock(m_st->mtx);
        if (pszFrontAddress) m_st->registeredFronts.emplace_back(pszFrontAddress);
    }
    void RegisterNameServer(char*) override {}
    void RegisterFensUserInfo(CThostFtdcFensUserInfoField*) override {}
    void RegisterSpi(CThostFtdcMdSpi* pSpi) override
    {
        std::lock_guard<std::mutex> lock(m_st->mtx);
        m_st->spi = pSpi;
        if (pSpi == nullptr) m_st->sawNullSpi = true;
    }
    int SubscribeMarketData(char*[], int) override { return 0; }
    int UnSubscribeMarketData(char*[], int) override { return 0; }
    int SubscribeForQuoteRsp(char* ppInstrumentID[], int nCount) override
    {
        std::lock_guard<std::mutex> lock(m_st->mtx);
        ++m_st->subAttempts;
        if (m_st->subAttempts <= m_st->failFirstNAttempts)
            return -2;   // 模拟 CTP 流控返回非零
        std::vector<std::string> batch;
        for (int i = 0; i < nCount; ++i)
            batch.emplace_back(ppInstrumentID[i] ? ppInstrumentID[i] : "");
        m_st->okBatches.push_back(std::move(batch));
        return 0;
    }
    int UnSubscribeForQuoteRsp(char*[], int) override { return 0; }
    int ReqUserLogin(CThostFtdcReqUserLoginField* pReq, int nRequestID) override
    {
        std::lock_guard<std::mutex> lock(m_st->mtx);
        LoginRec r;
        if (pReq) {
            r.broker = pReq->BrokerID;
            r.user = pReq->UserID;
            r.pass = pReq->Password;
        }
        r.reqId = nRequestID;
        m_st->logins.push_back(std::move(r));
        return 0;
    }
    int ReqUserLogout(CThostFtdcUserLogoutField*, int) override { return 0; }

private:
    std::shared_ptr<MdFakeState> m_st;
};

struct SessionHarness {
    std::shared_ptr<MdFakeState> st = std::make_shared<MdFakeState>();
    CtpMdRfqSessionConfig cfg;
    std::string flowRoot;
    std::vector<std::tuple<std::string, std::string, std::string, std::string>> rfqs;
    std::mutex rfqMtx;
    std::vector<std::string> queriedExchanges;
    std::vector<CtpMdRfqInstrument> contractPool;
    std::unique_ptr<CtpMdRfqSession> session;

    SessionHarness()
    {
        static std::atomic<int> seq{0};
        flowRoot = "/tmp/ctp_md_rfq_test_" + std::to_string(++seq) + "_"
            + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());

        cfg.fronts = {"tcp://127.0.0.1:41213"};
        cfg.broker = "9999";
        cfg.user = "mm_test";
        cfg.pass = "secret";
        cfg.flowDir = flowRoot;
        cfg.exchanges = {"DCE", "CZCE"};
        cfg.batchSize = 1000;
        cfg.batchIntervalMs = 2;
        cfg.emptyListRetryMs = 20;
        cfg.subRetryIntervalMs = 10;
        cfg.subRetryMax = 3;
        cfg.periodicResubscribeSec = 0;
        cfg.apiFactory = [s = st](const std::string&) -> CThostFtdcMdApi* {
            return new FakeMdApi(s);
        };
        cfg.listContracts = [this](const std::string& ex, uint32_t) {
            std::lock_guard<std::mutex> lock(rfqMtx);
            queriedExchanges.push_back(ex);
            std::vector<CtpMdRfqInstrument> out;
            for (const auto& c : contractPool) {
                if (c.exchg == ex) out.push_back(c);
            }
            return out;
        };
        cfg.onRfq = [this](const std::string& ex, const std::string& inst,
                          const std::string& sys, const std::string& day) {
            std::lock_guard<std::mutex> lock(rfqMtx);
            rfqs.emplace_back(ex, inst, sys, day);
        };
    }

    ~SessionHarness()
    {
        if (session) session->stop();
        session.reset();
        boost::system::error_code ec;
        boost::filesystem::remove_all(flowRoot, ec);
    }

    CThostFtdcMdSpi* spi()
    {
        std::lock_guard<std::mutex> lock(st->mtx);
        return st->spi;
    }

    void triggerConnectAndLogin()
    {
        CThostFtdcMdSpi* s = spi();
        EXPECT_NE(s, nullptr);
        if (!s) return;
        s->OnFrontConnected();
        CThostFtdcRspUserLoginField rsp{};
        CThostFtdcRspInfoField info{};
        s->OnRspUserLogin(&rsp, &info, 1, true);
    }
};

CtpMdRfqInstrument makeInst(const char* ex, const char* code, const char* prod, bool opt)
{
    CtpMdRfqInstrument i;
    i.exchg = ex; i.nativeCode = code; i.product = prod; i.isOption = opt;
    return i;
}

} // namespace

TEST(CtpRfqV63Rules, ForQuoteSysIdPerExchange)
{
    const std::unordered_set<std::string> defOmit = {"CFFEX"};
    // DCE/CZCE 应填：原样写入 wire
    EXPECT_EQ(ctp_rfq::wireForQuoteSysId("DCE", "FQ123", defOmit), "FQ123");
    EXPECT_EQ(ctp_rfq::wireForQuoteSysId("czce", "FQ124", defOmit), "FQ124");   // 大小写不敏感
    EXPECT_EQ(ctp_rfq::wireForQuoteSysId("SHFE", "FQ125", defOmit), "FQ125");
    // CFFEX 豁免：wire 留空
    EXPECT_EQ(ctp_rfq::wireForQuoteSysId("CFFEX", "FQ126", defOmit), "");
    EXPECT_TRUE(ctp_rfq::omitsForQuoteSysId("cffex", defOmit));
    // 空/超长一律不写入 wire
    EXPECT_EQ(ctp_rfq::wireForQuoteSysId("DCE", "", defOmit), "");
    EXPECT_EQ(ctp_rfq::wireForQuoteSysId("DCE", std::string(21, 'X'), defOmit), "");
    EXPECT_EQ(ctp_rfq::wireForQuoteSysId("DCE", std::string(20, 'Y'), defOmit), std::string(20, 'Y'));

    // 自定义豁免集可扩展（如 Probe 确认后扩展），也可清空
    const auto custom = ctp_rfq::toUpperSet(ctp_rfq::splitList("CFFEX, SHFE"));
    EXPECT_EQ(ctp_rfq::wireForQuoteSysId("SHFE", "FQ125", custom), "");
    const std::unordered_set<std::string> none;
    EXPECT_EQ(ctp_rfq::wireForQuoteSysId("CFFEX", "FQ126", none), "FQ126");
}

TEST(CtpRfqV63Rules, InstrumentAndSubscriptionFilters)
{
    const auto exSet = ctp_rfq::toUpperSet(ctp_rfq::splitList(" dce, CZCE ; dce "));
    EXPECT_EQ(exSet.size(), 2u);
    EXPECT_TRUE(exSet.count("DCE") && exSet.count("CZCE"));

    const auto norm = ctp_rfq::normalizeExplicitInstruments(
        {"DCE.m2605-C-3000", "m2605-C-3100, DCE.m2605-C-3000", " CZCE.AP610C14000 "});
    ASSERT_EQ(norm.size(), 3u);
    EXPECT_EQ(norm[0], "m2605-C-3000");
    EXPECT_EQ(norm[1], "m2605-C-3100");
    EXPECT_EQ(norm[2], "AP610C14000");

    const auto prodSet = ctp_rfq::toUpperSet(ctp_rfq::splitList("m, CZCE.AP"));
    EXPECT_TRUE(ctp_rfq::passesSubscriptionFilter("DCE", "m", true, true, prodSet));
    EXPECT_TRUE(ctp_rfq::passesSubscriptionFilter("DCE", "M", true, true, prodSet));
    EXPECT_TRUE(ctp_rfq::passesSubscriptionFilter("CZCE", "AP", true, true, prodSet));
    EXPECT_FALSE(ctp_rfq::passesSubscriptionFilter("DCE", "c", true, true, prodSet));   // 品种不在白名单
    EXPECT_FALSE(ctp_rfq::passesSubscriptionFilter("SHFE", "cu", true, true, prodSet)); // 交易所+品种均不匹配
    const auto emptyProd = ctp_rfq::toUpperSet({});
    EXPECT_FALSE(ctp_rfq::passesSubscriptionFilter("CZCE", "AP", false, true, emptyProd));   // optionsOnly 拒期货
    EXPECT_TRUE(ctp_rfq::passesSubscriptionFilter("CZCE", "AP", true, true, emptyProd));
}

TEST(EsunnyRfqV63Rules, DirectNormalization)
{
    EXPECT_EQ(esunny_rfq::normalizeRfqDirect('B'), 66);
    EXPECT_EQ(esunny_rfq::normalizeRfqDirect('S'), 83);
    EXPECT_EQ(esunny_rfq::normalizeRfqDirect('N'), 0);    // DSTAR_API_DIRECT_ALL -> 0=双边
    EXPECT_EQ(esunny_rfq::normalizeRfqDirect('\0'), 0);
    EXPECT_EQ(esunny_rfq::normalizeRfqDirect('X'), 0);
    EXPECT_EQ(esunny_rfq::normalizeRfqDirect('b'), 66);
    EXPECT_EQ(esunny_rfq::normalizeRfqDirect('s'), 83);
}

TEST(CtpMdRfqSessionTest, FiltersBatchesSubscribesAndForwardsRfq)
{
    SessionHarness h;
    h.contractPool = {
        makeInst("DCE", "m2605-C-3000", "m", true),
        makeInst("DCE", "m2605-P-3000", "m", true),
        makeInst("DCE", "m2605-C-3100", "m", true),
        makeInst("DCE", "m2605", "m", false),          // 期货：optionsOnly=true 排除
        makeInst("CZCE", "AP610C14000", "AP", true),   // 品种 AP：白名单 m 排除
    };
    h.cfg.products = {"m"};
    h.cfg.optionsOnly = true;
    h.cfg.batchSize = 2;   // 3 个目标合约 -> 2 + 1 两批
    h.cfg.periodicResubscribeSec = 0;

    h.session.reset(new CtpMdRfqSession(h.cfg));
    ASSERT_TRUE(h.session->init());
    h.session->start();

    // 未登录前不订阅
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    {
        std::lock_guard<std::mutex> lock(h.st->mtx);
        EXPECT_EQ(h.st->subAttempts, 0);
    }

    CThostFtdcMdSpi* spi = h.spi();
    ASSERT_NE(spi, nullptr);
    spi->OnFrontConnected();
    {
        std::lock_guard<std::mutex> lock(h.st->mtx);
        ASSERT_EQ(h.st->logins.size(), 1u);
        EXPECT_EQ(h.st->logins[0].broker, "9999");
        EXPECT_EQ(h.st->logins[0].user, "mm_test");
        EXPECT_EQ(h.st->logins[0].pass, "secret");
        EXPECT_FALSE(h.st->registeredFronts.empty());
    }

    CThostFtdcRspUserLoginField rsp{};
    CThostFtdcRspInfoField info{};
    spi->OnRspUserLogin(&rsp, &info, 1, true);

    ASSERT_TRUE(waitFor([&]() {
        std::lock_guard<std::mutex> lock(h.st->mtx);
        return h.st->okBatches.size() >= 2;
    }));
    {
        std::lock_guard<std::mutex> lock(h.st->mtx);
        EXPECT_EQ(h.st->okBatchSizes(), std::vector<int>({2, 1}));
        const auto all = h.st->allOkInstruments();
        EXPECT_EQ(std::set<std::string>(all.begin(), all.end()),
            std::set<std::string>({"m2605-C-3000", "m2605-P-3000", "m2605-C-3100"}));
    }

    // MD 收到询价回调 → 原样透传四个字段
    CThostFtdcForQuoteRspField fqr{};
    std::strncpy(fqr.ExchangeID, "DCE", sizeof(fqr.ExchangeID) - 1);
    std::strncpy(fqr.InstrumentID, "m2605-C-3000", sizeof(fqr.InstrumentID) - 1);
    std::strncpy(fqr.ForQuoteSysID, "FQ-00012345", sizeof(fqr.ForQuoteSysID) - 1);
    std::strncpy(fqr.TradingDay, "20261222", sizeof(fqr.TradingDay) - 1);
    spi->OnRtnForQuoteRsp(&fqr);

    {
        std::lock_guard<std::mutex> lock(h.rfqMtx);
        ASSERT_EQ(h.rfqs.size(), 1u);
        EXPECT_EQ(std::get<0>(h.rfqs[0]), "DCE");
        EXPECT_EQ(std::get<1>(h.rfqs[0]), "m2605-C-3000");
        EXPECT_EQ(std::get<2>(h.rfqs[0]), "FQ-00012345");
        EXPECT_EQ(std::get<3>(h.rfqs[0]), "20261222");
        // 只枚举了配置的交易所 DCE/CZCE
        for (const auto& q : h.queriedExchanges)
            EXPECT_TRUE(q == "DCE" || q == "CZCE");
    }

    h.session->stop();
    h.session->stop();   // 幂等
    {
        std::lock_guard<std::mutex> lock(h.st->mtx);
        EXPECT_EQ(h.st->releaseCount, 1);
        EXPECT_TRUE(h.st->sawNullSpi);
    }
}

TEST(CtpMdRfqSessionTest, ExplicitInstrumentsAndFlowControlRetry)
{
    SessionHarness h;
    h.cfg.explicitInstruments = {"DCE.m2605-C-3000", "m2605-C-3100, DCE.m2605-C-3000"};
    h.st->failFirstNAttempts = 2;   // 前两次订阅返回 -2 流控，第三次成功

    h.session.reset(new CtpMdRfqSession(h.cfg));
    ASSERT_TRUE(h.session->init());
    h.session->start();
    h.triggerConnectAndLogin();

    ASSERT_TRUE(waitFor([&]() {
        std::lock_guard<std::mutex> lock(h.st->mtx);
        return h.st->okBatches.size() >= 1;
    }));
    {
        std::lock_guard<std::mutex> lock(h.st->mtx);
        EXPECT_EQ(h.st->subAttempts, 3);
        const auto all = h.st->allOkInstruments();
        EXPECT_EQ(all, std::vector<std::string>({"m2605-C-3000", "m2605-C-3100"}));
    }
    {
        // 显式合约列表优先，不调用交易所合约枚举
        std::lock_guard<std::mutex> lock(h.rfqMtx);
        EXPECT_TRUE(h.queriedExchanges.empty());
    }

    // 断线重连后自动重新订阅（epoch 更新，不依赖旧订阅残留）
    CThostFtdcMdSpi* spi = h.spi();
    ASSERT_NE(spi, nullptr);
    spi->OnFrontDisconnected(4097);
    spi->OnFrontConnected();
    CThostFtdcRspUserLoginField rsp{};
    CThostFtdcRspInfoField info{};
    spi->OnRspUserLogin(&rsp, &info, 2, true);

    ASSERT_TRUE(waitFor([&]() {
        std::lock_guard<std::mutex> lock(h.st->mtx);
        return h.st->okBatches.size() >= 2;
    }));
    {
        std::lock_guard<std::mutex> lock(h.st->mtx);
        EXPECT_GE(h.st->logins.size(), 2u);
    }

    // 长批次间隔下 stop() 必须即时唤醒并退出
    h.session->stop();
}

TEST(CtpMdRfqSessionTest, LateBaseDataRetrySubscribesOnceAvailable)
{
    SessionHarness h;
    h.cfg.batchIntervalMs = 10;
    h.cfg.emptyListRetryMs = 20;
    h.contractPool = {};   // 先模拟基础数据未就绪

    h.session.reset(new CtpMdRfqSession(h.cfg));
    ASSERT_TRUE(h.session->init());
    h.session->start();
    h.triggerConnectAndLogin();

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    {
        std::lock_guard<std::mutex> lock(h.st->mtx);
        EXPECT_EQ(h.st->subAttempts, 0);
    }
    {
        std::lock_guard<std::mutex> lock(h.rfqMtx);
        h.contractPool.push_back(makeInst("CZCE", "CF607C14000", "CF", true));
        h.contractPool.push_back(makeInst("CZCE", "CF607C14200", "CF", true));
    }
    ASSERT_TRUE(waitFor([&]() {
        std::lock_guard<std::mutex> lock(h.st->mtx);
        return h.st->allOkInstruments().size() >= 2;
    }, 3000));
    h.session->stop();
}

TEST(CtpMdRfqSessionTest, StopInterruptsLongBatchInterval)
{
    SessionHarness h;
    h.cfg.batchSize = 1;
    h.cfg.batchIntervalMs = 60000;   // 长批次间隔：stop 必须打断而不是等 60 秒
    h.contractPool = {
        makeInst("DCE", "m2605-C-3000", "m", true),
        makeInst("DCE", "m2605-C-3100", "m", true),
        makeInst("DCE", "m2605-C-3200", "m", true),
    };

    h.session.reset(new CtpMdRfqSession(h.cfg));
    ASSERT_TRUE(h.session->init());
    h.session->start();
    h.triggerConnectAndLogin();

    // 第 1 批已发出，worker 进入 60s 批间休眠
    ASSERT_TRUE(waitFor([&]() {
        std::lock_guard<std::mutex> lock(h.st->mtx);
        return h.st->allOkInstruments().size() == 1;
    }, 2000));

    const auto t0 = std::chrono::steady_clock::now();
    h.session->stop();
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    EXPECT_LT(elapsedMs, 1000);
    {
        std::lock_guard<std::mutex> lock(h.st->mtx);
        EXPECT_EQ(h.st->allOkInstruments().size(), 1u);   // stop 后不再发后续批次
    }
}
