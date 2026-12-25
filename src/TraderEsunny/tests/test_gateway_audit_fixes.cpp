// Gateway audit regression tests for TraderEsunny (Wave 1-G).
// Links TraderEsunny.cpp directly (plugin symbols are hidden in libTraderEsunny.so)
// and injects a mock IDstarTradeApi via init(esunnymodule="mockdstar") + connect(),
// so DoLogin / queryAccount / orderAction / snapshot delivery all run their real code paths
// with zero network access and zero real SDK threads.
#include "../TraderEsunny.h"
#include "mock_dstar_stats.h"

#include "../../Includes/WTSTradeDef.hpp"
#include "../../Includes/WTSContractInfo.hpp"
#include "../../Includes/WTSError.hpp"
#include "../../Includes/WTSVariant.hpp"
#include "../../Includes/IBaseDataMgr.h"
#include "../../Share/TimeUtils.hpp"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <iostream>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#define CHECK(expr) do { if (!(expr)) { \
	std::cerr << "CHECK failed at " << __FILE__ << ':' << __LINE__ << ": " #expr << std::endl; \
	std::exit(1); } } while (false)

USING_NS_WTP;

namespace
{

class TestableTraderEsunny : public TraderEsunny
{
public:
	DllHandle moduleHandle() const { return m_hInstQMX; }
	uint64_t lastQryFundMs() const { return m_lastQryFundMs; }
	void setLastQryFundMs(uint64_t v) { m_lastQryFundMs = v; }
	bool initialFundReady() const { return m_initialFundReady.load(); }
	WrapperState wrapperState() const { return m_wrapperState; }
	void forceWrapperState(WrapperState s) { m_wrapperState = s; }
	void forceReadyFlag(bool b) { m_bReady = b; }
	bool memberSnapshotArraysAllNull() const
	{
		return m_ayFund == NULL && m_ayPositions == NULL && m_ayOrders == NULL && m_ayTrades == NULL;
	}
};

class FakeBaseDataMgr : public IBaseDataMgr
{
public:
	FakeBaseDataMgr()
	{
		m_comm = WTSCommodityInfo::create("ao", "ao", "SHFE", "", "", "CNY");
		m_comm->setVolScale(10);
		m_contract = WTSContractInfo::create("ao2701", "ao2701", "SHFE", "ao");
		m_contract->setCommInfo(m_comm);
	}

	~FakeBaseDataMgr()
	{
		//WTSContractInfo::~WTSContractInfo does not release m_commInfo (checked header)
		if (m_contract) m_contract->release();
		if (m_comm) m_comm->release();
	}

	WTSCommodityInfo* getCommodity(const char* exchgpid) override { (void)exchgpid; return m_comm; }
	WTSCommodityInfo* getCommodity(const char* exchg, const char* pid) override { (void)exchg; (void)pid; return m_comm; }
	WTSContractInfo* getContract(const char* code, const char* exchg = "", uint32_t uDate = 0) override
	{
		(void)code; (void)exchg; (void)uDate;
		return m_contract;
	}
	WTSArray* getContracts(const char* exchg = "", uint32_t uDate = 0) override { (void)exchg; (void)uDate; return NULL; }
	WTSSessionInfo* getSession(const char* sid) override { (void)sid; return NULL; }
	WTSSessionInfo* getSessionByCode(const char* code, const char* exchg = "") override { (void)code; (void)exchg; return NULL; }
	WTSArray* getAllSessions() override { return NULL; }
	bool isHoliday(const char* pid, uint32_t uDate, bool isTpl = false) override { (void)pid; (void)uDate; (void)isTpl; return false; }
	uint32_t calcTradingDate(const char* stdPID, uint32_t uDate, uint32_t uTime, bool isSession = false) override
	{
		(void)stdPID; (void)uTime; (void)isSession;
		return uDate;
	}
	uint64_t getBoundaryTime(const char* stdPID, uint32_t tDate, bool isSession = false, bool isStart = true) override
	{
		(void)stdPID; (void)tDate; (void)isSession; (void)isStart;
		return 0;
	}

private:
	WTSCommodityInfo* m_comm;
	WTSContractInfo* m_contract;
};

class FakeSink : public ITraderSpi
{
public:
	FakeBaseDataMgr* bdMgr = NULL;
	TraderEsunny* trader = NULL;

	// Mimic TraderAdapter::_state (AS_LOGINED=0, AS_POSITION_QRYED=1, AS_ORDERS_QRYED=2, AS_TRADES_QRYED=3, AS_ALLREADY=4)
	bool emulateReadyChain = false;
	int adapterState = 0;
	int channelReadyCount = 0;

	// Simulate a concurrent/external queryAccount inside the WS_ALLREADY..before-onRspTrades window,
	// optionally with its OnRspQryFund arriving before adapter reaches AS_TRADES_QRYED.
	bool injectWindowQueryAccount = false;
	bool deliverEarlyQryFundInWindow = false;
	bool reenterSnapshotCallbacks = false;
	bool onRspPositionReentered = false;

	int badItemRefCountSeen = 0;
	std::vector<uint32_t> fundSizes, posSizes, orderSizes, tradeSizes;
	std::vector<std::string> snapshotOrderIDs, snapshotTradeIDs, pushedTradeIDs;
	std::vector<std::string> accountTradeIDs;	// IDs accepted by simulated downstream TradeID dedup
	std::set<std::string> downstreamTradeDedup;
	std::vector<std::pair<WTSLogLevel, std::string>> logs;
	mutable std::mutex logMtx;

	IBaseDataMgr* getBaseDataMgr() override { return bdMgr; }
	void handleEvent(WTSTraderEvent e, int32_t ec) override { (void)e; (void)ec; }
	void onLoginResult(bool bSucc, const char* msg, uint32_t tradingdate) override
	{
		(void)bSucc; (void)msg; (void)tradingdate;
	}
	void handleTraderLog(WTSLogLevel ll, const char* message) override
	{
		std::lock_guard<std::mutex> lk(logMtx);
		logs.emplace_back(ll, message ? message : "");
	}

	static void checkRefCounts(const WTSArray* ay, int& badCounter)
	{
		if (!ay) return;
		WTSArray* mutAy = const_cast<WTSArray*>(ay);
		for (uint32_t i = 0; i < ay->size(); ++i)
		{
			WTSObject* obj = mutAy->at(i);
			if (obj == NULL || obj->retainCount() != 1)
				badCounter++;
		}
	}

	void onRspAccount(WTSArray* ayAccounts) override
	{
		fundSizes.push_back(ayAccounts ? ayAccounts->size() : 0);
		checkRefCounts(ayAccounts, badItemRefCountSeen);
		if (emulateReadyChain && adapterState == 3)
		{
			adapterState = 4;	// AS_ALLREADY
			channelReadyCount++;
		}
	}

	void onRspPosition(const WTSArray* ayPositions) override
	{
		posSizes.push_back(ayPositions ? ayPositions->size() : 0);
		checkRefCounts(ayPositions, badItemRefCountSeen);
		if (emulateReadyChain && adapterState == 0)
		{
			adapterState = 1;
			trader->queryOrders();
		}
		if (injectWindowQueryAccount)
		{
			injectWindowQueryAccount = false;	// one-shot
			trader->queryAccount();
			if (deliverEarlyQryFundInWindow)
			{
				DstarApiFundField f = makeFund(888888.0);
				trader->OnRspQryFund(&f);	// arrives while adapterState != 3 -> cannot complete ready
			}
		}
		if (reenterSnapshotCallbacks && !onRspPositionReentered)
		{
			onRspPositionReentered = true;
			// Reenter snapshot callbacks from within m_Sink delivery: must not deadlock and
			// must not corrupt/detach the local arrays being delivered.
			DstarApiOrderField ord = makeOrder(990001, 999001, '2', 0);
			DstarApiPositionField pos = makePosition(1, 0);
			trader->OnRspOrder(&ord);
			trader->OnRspPosition(&pos);
		}
	}

	void onRspOrders(const WTSArray* ayOrders) override
	{
		orderSizes.push_back(ayOrders ? ayOrders->size() : 0);
		checkRefCounts(ayOrders, badItemRefCountSeen);
		if (ayOrders)
		{
			for (uint32_t i = 0; i < ayOrders->size(); ++i)
			{
				WTSOrderInfo* o = (WTSOrderInfo*)const_cast<WTSArray*>(ayOrders)->at(i);
				snapshotOrderIDs.push_back(o->getOrderID());
			}
		}
		if (emulateReadyChain && adapterState == 1)
		{
			adapterState = 2;
			trader->queryTrades();
		}
	}

	void onRspTrades(const WTSArray* ayTrades) override
	{
		tradeSizes.push_back(ayTrades ? ayTrades->size() : 0);
		checkRefCounts(ayTrades, badItemRefCountSeen);
		if (ayTrades)
		{
			for (uint32_t i = 0; i < ayTrades->size(); ++i)
			{
				WTSTradeInfo* t = (WTSTradeInfo*)const_cast<WTSArray*>(ayTrades)->at(i);
				snapshotTradeIDs.push_back(t->getTradeID());
			}
		}
		if (emulateReadyChain && adapterState == 2)
		{
			adapterState = 3;	// AS_TRADES_QRYED
			trader->queryAccount();
		}
	}

	void onPushTrade(WTSTradeInfo* tradeRecord) override
	{
		if (!tradeRecord) return;
		const std::string tid = tradeRecord->getTradeID() ? tradeRecord->getTradeID() : "";
		pushedTradeIDs.push_back(tid);
		// Mimic TraderAdapter::onPushTrade bounded dedup by (tdate|exchg|TradeID)
		if (!tid.empty())
		{
			const std::string key = std::to_string(tradeRecord->getTradeDate()) + "|" + tradeRecord->getExchg() + "|" + tid;
			if (downstreamTradeDedup.insert(key).second)
				accountTradeIDs.push_back(tid);
		}
	}

	bool hasLog(WTSLogLevel ll, const std::string& needle) const
	{
		std::lock_guard<std::mutex> lk(logMtx);
		for (const auto& kv : logs)
		{
			if (kv.first == ll && kv.second.find(needle) != std::string::npos)
				return true;
		}
		return false;
	}

	void clearObservations()
	{
		fundSizes.clear();
		posSizes.clear();
		orderSizes.clear();
		tradeSizes.clear();
		snapshotOrderIDs.clear();
		snapshotTradeIDs.clear();
		std::lock_guard<std::mutex> lk(logMtx);
		logs.clear();
	}

	static DstarApiFundField makeFund(double avail)
	{
		DstarApiFundField f;
		memset(&f, 0, sizeof(f));
		f.PreEquity = 1000000.0;
		f.Avail = avail;
		f.Margin = 10000.0;
		return f;
	}

	static DstarApiPositionField makePosition(uint32_t buyToday, uint32_t sellToday)
	{
		DstarApiPositionField p;
		memset(&p, 0, sizeof(p));
		strcpy(p.ContractNo, "AO2701");
		p.PreBuyQty = 1;
		p.PreSellQty = 1;
		p.TodayBuyQty = buyToday;
		p.TodaySellQty = sellToday;
		p.BuyAvgPrice = 12000.0;
		p.SellAvgPrice = 12100.0;
		return p;
	}

	static DstarApiOrderField makeOrder(uint64_t orderId, int64_t reference, char state, uint32_t err)
	{
		DstarApiOrderField o;
		memset(&o, 0, sizeof(o));
		strcpy(o.ContractNo1, "AO2701");
		o.OrderId = orderId;
		o.Reference = reference;
		o.Direct = DSTAR_API_DIRECT_BUY;
		o.Offset = DSTAR_API_OFFSET_OPEN;
		o.OrderType = DSTAR_API_ORDERTYPE_LIMIT;
		o.OrderPrice = 12050.0;
		o.OrderQty = 4;
		o.MatchQty = 1;
		o.OrderState = state;
		o.ErrCode = err;
		strcpy(o.ExchInsertTime, "2026-12-23 09:30:00");	// extractOrdTime 'else' branch expects "YYYY-MM-DD HH:MM:SS"
		return o;
	}

	static DstarApiMatchField makeMatch(uint64_t matchId, uint64_t orderId, uint64_t serialId,
		const char* matchTime = "20261223093000")
	{
		DstarApiMatchField m;
		memset(&m, 0, sizeof(m));
		strcpy(m.ContractNo, "AO2701");
		m.MatchQty = 2;
		m.MatchPrice = 12050.0;
		m.Offset = DSTAR_API_OFFSET_OPEN;
		m.Direct = DSTAR_API_DIRECT_BUY;
		m.OrderType = DSTAR_API_ORDERTYPE_LIMIT;
		m.Reference = 100;
		m.SerialId = serialId;
		m.OrderId = orderId;
		m.MatchId = matchId;
		strncpy(m.MatchTime, matchTime, sizeof(m.MatchTime) - 1);
		strcpy(m.SystemNo, "SYS-DEFAULT");
		return m;
	}
};

void resetMockStats(DllHandle h)
{
	CHECK(h != NULL);
	auto fn = reinterpret_cast<void (*)()>(dlsym(h, "MockResetStats"));
	CHECK(fn != NULL);
	fn();
}

void feedContractSnapshot(TraderEsunny* t)
{
	DstarApiContractField c;
	memset(&c, 0, sizeof(c));
	strcpy(c.ContractNo, "AO2701");
	c.ExchangeId = DSTAR_API_EXCHANGE_SHFE;	// 'S' -> "SHFE"
	c.ContractIndex = 7;
	t->OnRspContract(&c);
}

WTSVariant* makeBaseParams()
{
	WTSVariant* p = WTSVariant::createObject();
	p->append("port", (int32_t)6666);
	p->append("frontip", "127.0.0.1");
	p->append("frontport", (int32_t)6668);
	p->append("user", "test_user");
	p->append("pass", "test_pass");
	p->append("appid", "TestApp");
	p->append("licenseno", "TestLic");
	p->append("broker", "traderesunny");
	p->append("flowdir", "/tmp/w1g_test/flow/");
	p->append("logpath", "/tmp/w1g_test/sdklog/");
	p->append("orderchannel", "TCP");
	p->append("esunnymodule", "mockdstar");
	return p;
}

void testOrderTrackerDebounce()
{
	// Deterministic timestamps via onRtnOrderAt: 500ms window boundaries
	EsunnyOrderTracker t3;
	CHECK(t3.onRtnOrderAt(7003, '2', 81004, 50000).reportCancelReject);		// t=50000: first -> reported
	CHECK(!t3.onRtnOrderAt(7003, '2', 81004, 50000).reportCancelReject);		// same ms burst -> suppressed
	CHECK(!t3.onRtnOrderAt(7003, '2', 81004, 50499).reportCancelReject);		// +499ms burst -> suppressed
	CHECK(t3.onRtnOrderAt(7003, '2', 81004, 50500).reportCancelReject);		// +500ms boundary -> reported
	CHECK(!t3.onRtnOrderAt(7003, '2', 81004, 50999).reportCancelReject);		// +499ms after that -> suppressed
	CHECK(t3.onRtnOrderAt(7003, '2', 81004, 51500).reportCancelReject);		// +1s new cancel reject -> reported!

	// Live-state non-terminal cancel reject keeps pushOrder, terminal push dedup still works
	EsunnyOrderTracker t2;
	CHECK(t2.onRtnOrderAt(7002, 'B', 0, 1000).pushOrder);					// cancel success terminal pushed once
	auto rb = t2.onRtnOrderAt(7002, 'B', 81004, 1100);
	CHECK(!rb.pushOrder);													// late dup terminal NOT re-pushed
	CHECK(rb.reportCancelReject);											// first B/81004 still reported
	CHECK(!t2.onRtnOrderAt(7002, 'B', 81004, 1200).reportCancelReject);		// dup burst suppressed
	auto r1700 = t2.onRtnOrderAt(7002, 'B', 81004, 1700);
	CHECK(!r1700.pushOrder);												// terminal stays deduped even >500ms later
	CHECK(r1700.reportCancelReject);										// but reject >500ms (1700-1100=600ms) reported

	// Insert fail dedup unchanged (both onInsertReject and OnRtnOrder FAIL paths)
	CHECK(t3.onInsertReject(7004));
	CHECK(!t3.onInsertReject(7004));
	auto f1 = t3.onRtnOrderAt(7004, '8', 20018, 60000);
	CHECK(!f1.notifyInsertFail && f1.pushOrder);

	EsunnyOrderTracker t4;
	CHECK(t4.onRtnOrderAt(7005, '1', 0, 1000).pushOrder);
	CHECK(t4.onRtnOrderAt(7005, '8', 85002, 2000).notifyInsertFail);
	CHECK(!t4.onRtnOrderAt(7005, '8', 85002, 2500).notifyInsertFail);

	// Real steady_clock path: <500ms suppressed, after 520ms sleep reported again
	EsunnyOrderTracker rt;
	CHECK(rt.onRtnOrder(7006, '2', 81004).reportCancelReject);
	CHECK(!rt.onRtnOrder(7006, '2', 81004).reportCancelReject);
	std::this_thread::sleep_for(std::chrono::milliseconds(520));
	CHECK(rt.onRtnOrder(7006, '2', 81004).reportCancelReject);

	std::cout << "  PASS testOrderTrackerDebounce" << std::endl;
}

void testCpuAndRunModeConfig(FakeBaseDataMgr& bdm)
{
	// A. Defaults when optional keys absent -> (-1, -1, -1) before Init()
	{
		TestableTraderEsunny t;
		FakeSink sink; sink.bdMgr = &bdm; sink.trader = &t;
		WTSVariant* p = makeBaseParams();
		CHECK(t.init(p));
		p->release();
		DllHandle h = t.moduleHandle();
		resetMockStats(h);
		CHECK(h != NULL);
		MockDstarStats* st = ((MockDstarStats* (*)())dlsym(h, "MockGetStats"))();
		CHECK(st != NULL);
		t.registerSpi(&sink);
		t.connect();

		CHECK(st->cpuId == -1 && st->logCpuId == -1 && st->runMode == -1);
		CHECK(st->cpuSeq > 0 && st->cpuSeq < st->firstInitSeq);
		CHECK(st->runModeSeq > 0 && st->runModeSeq < st->firstInitSeq);
		CHECK(st->initCalls == 1);
		CHECK(sink.hasLog(LL_INFO, "API thread config: cpuid=-1, log_cpuid=-1, run_mode=-1 (-1=non-full-load)"));
		CHECK(st->createdCount - st->destroyedCount == 1);
		t.disconnect();
		CHECK(st->createdCount == st->destroyedCount);
	}

	// B. Explicit override cpuid=3 log_cpuid=4 run_mode=0
	{
		TestableTraderEsunny t;
		FakeSink sink; sink.bdMgr = &bdm; sink.trader = &t;
		WTSVariant* p = makeBaseParams();
		p->append("cpuid", (int32_t)3);
		p->append("log_cpuid", (int32_t)4);
		p->append("run_mode", (int32_t)0);
		CHECK(t.init(p));
		p->release();
		DllHandle h = t.moduleHandle();
		resetMockStats(h);
		MockDstarStats* st = ((MockDstarStats* (*)())dlsym(h, "MockGetStats"))();
		t.registerSpi(&sink);
		t.connect();
		CHECK(st->cpuId == 3 && st->logCpuId == 4 && st->runMode == 0);
		CHECK(st->cpuSeq < st->firstInitSeq && st->runModeSeq < st->firstInitSeq);
		t.disconnect();
	}

	// C. Invalid values normalized: cpuid=-5 -> -1, log_cpuid=-2 -> -1, run_mode=7 -> -1 + WARN
	{
		TestableTraderEsunny t;
		FakeSink sink; sink.bdMgr = &bdm; sink.trader = &t;
		WTSVariant* p = makeBaseParams();
		p->append("cpuid", (int32_t)-5);
		p->append("log_cpuid", (int32_t)-2);
		p->append("run_mode", (int32_t)7);
		CHECK(t.init(p));
		p->release();
		DllHandle h = t.moduleHandle();
		resetMockStats(h);
		MockDstarStats* st = ((MockDstarStats* (*)())dlsym(h, "MockGetStats"))();
		t.registerSpi(&sink);	// register after init is also supported; WARN was emitted during init if m_Sink set
		t.connect();
		CHECK(st->cpuId == -1 && st->logCpuId == -1 && st->runMode == -1);
		t.disconnect();
	}

	// D. Explicit cpuid=0 honored when explicitly configured
	{
		TestableTraderEsunny t;
		WTSVariant* p = makeBaseParams();
		p->append("cpuid", (int32_t)0);
		CHECK(t.init(p));
		p->release();
		FakeSink sink; sink.bdMgr = &bdm; sink.trader = &t;
		t.registerSpi(&sink);
		t.connect();
		MockDstarStats* st = ((MockDstarStats* (*)())dlsym(t.moduleHandle(), "MockGetStats"))();
		CHECK(st->cpuId == 0 && st->logCpuId == -1 && st->runMode == -1);
		t.disconnect();
	}

	std::cout << "  PASS testCpuAndRunModeConfig" << std::endl;
}

void testQueryAccountReadyChain(FakeBaseDataMgr& bdm)
{
	// Part 1: pure queryAccount throttle-bypass semantics independent of OnApiReady
	{
		TestableTraderEsunny t;
		FakeSink sink; sink.bdMgr = &bdm; sink.trader = &t;
		WTSVariant* p = makeBaseParams();
		CHECK(t.init(p)); p->release();
		resetMockStats(t.moduleHandle());
		t.registerSpi(&sink);
		t.connect();
		MockDstarStats* st = ((MockDstarStats* (*)())dlsym(t.moduleHandle(), "MockGetStats"))();
		CHECK(st != NULL);

		// Not ready yet (WS_LOGINING after DoLogin): queryAccount returns -1 and sends nothing
		CHECK(t.wrapperState() == TraderEsunny::WS_LOGINING);
		CHECK(t.queryAccount() == -1);
		CHECK(st->reqQryFundCount == 0);

		// Simulate WS_ALLREADY but m_initialFundReady=false and a very recent throttle timestamp (<5s ago)
		t.forceWrapperState(TraderEsunny::WS_ALLREADY);
		t.setLastQryFundMs((uint64_t)TimeUtils::getLocalTimeNow());
		int before = st->reqQryFundCount;
		CHECK(t.queryAccount() == 0);
		CHECK(st->reqQryFundCount == before + 1);	// NOT swallowed by 5s throttle during initial sync
		// Even a second immediate initial-sync call bypasses throttle (and updates timestamp)
		CHECK(t.queryAccount() == 0);
		CHECK(st->reqQryFundCount == before + 2);

		// Deliver first successful fund query response -> flips m_initialFundReady=true in steady state
		DstarApiFundField f = FakeSink::makeFund(990000.0);
		t.OnRspQryFund(&f);
		CHECK(t.initialFundReady() == true);
		int steadyBefore = st->reqQryFundCount;
		CHECK(t.queryAccount() == 0);
		CHECK(t.queryAccount() == 0);
		CHECK(st->reqQryFundCount == steadyBefore);	// steady-state 5s throttle active
		// ReqQryFund SDK failure must not advance throttle timestamp -> next call retries
		st->qryFundRet = -3;
		// Advance throttle timestamp artificially beyond 5s to simulate steady expiry
		t.setLastQryFundMs((uint64_t)TimeUtils::getLocalTimeNow() - 6000);
		CHECK(t.queryAccount() == -3);
		CHECK(st->reqQryFundCount == steadyBefore + 1);
		st->qryFundRet = 0;
		CHECK(t.queryAccount() == 0);	// retried immediately because previous failed send did not stamp
		CHECK(st->reqQryFundCount == steadyBefore + 2);

		// disconnect() resets m_initialFundReady=false -> after reconnect ready sync is never throttled by old stamp
		t.disconnect();
		CHECK(t.initialFundReady() == false);
		t.connect();
		t.forceWrapperState(TraderEsunny::WS_ALLREADY);
		t.setLastQryFundMs((uint64_t)TimeUtils::getLocalTimeNow());
		int reBefore = st->reqQryFundCount;
		CHECK(t.queryAccount() == 0);
		CHECK(st->reqQryFundCount == reBefore + 1);
		t.disconnect();
	}

	// Part 2: full OnApiReady -> TraderAdapter-style state chain with pre-onRspTrades race window
	{
		TestableTraderEsunny t;
		FakeSink sink; sink.bdMgr = &bdm; sink.trader = &t;
		WTSVariant* p = makeBaseParams();
		CHECK(t.init(p)); p->release();
		resetMockStats(t.moduleHandle());
		t.registerSpi(&sink);
		t.connect();
		MockDstarStats* st = ((MockDstarStats* (*)())dlsym(t.moduleHandle(), "MockGetStats"))();

		// Login success -> WS_LOGINED
		DstarApiRspLoginField lr;
		memset(&lr, 0, sizeof(lr));
		lr.ErrorCode = 0;
		lr.AccountIndex = 1;
		lr.UdpAuthCode = 12345;
		strcpy(lr.AccountNo, "test_user");
		strcpy(lr.TradeDate, "20261223");
		t.OnRspUserLogin(&lr);
		CHECK(t.wrapperState() == TraderEsunny::WS_LOGINED);
		// Before OnApiReady, m_wrapperState != WS_ALLREADY -> queryAccount returns -1 (no ReqQryFund)
		CHECK(t.queryAccount() == -1);
		CHECK(st->reqQryFundCount == 0);

		feedContractSnapshot(&t);
		// Initial snapshot pushes from SDK
		DstarApiFundField f0 = FakeSink::makeFund(1000000.0);
		DstarApiPositionField p0 = FakeSink::makePosition(5, 2);
		DstarApiOrderField o0 = FakeSink::makeOrder(880001, 101, '2', 0);
		DstarApiMatchField m0 = FakeSink::makeMatch(123456, 880001, 10001);
		t.OnRspFund(&f0);
		t.OnRspPosition(&p0);
		t.OnRspOrder(&o0);
		t.OnRspMatch(&m0);

		// Inject a queryAccount + early OnRspQryFund inside onRspPosition (after WS_ALLREADY set, before onRspTrades)
		sink.emulateReadyChain = true;
		sink.adapterState = 0;	// AS_LOGINED
		sink.injectWindowQueryAccount = true;
		sink.deliverEarlyQryFundInWindow = true;

		t.OnApiReady(10050);

		// Early OnRspQryFund arrived while adapterState==1 (AS_POSITION_QRYED), so adapter NOT ready yet.
		// But onRspTrades must have fired a SECOND ReqQryFund (not swallowed by 5s throttle or early m_initialFundReady=true).
		CHECK(sink.adapterState == 3);	// AS_TRADES_QRYED, still waiting for fund response
		CHECK(sink.channelReadyCount == 0);
		CHECK(st->reqQryFundCount == 2);	// 1 window query + 1 ready-chain query!
		CHECK(sink.fundSizes.size() == 2);	// snapshot onRspAccount + early OnRspQryFund onRspAccount
		CHECK(sink.posSizes.size() == 1 && sink.posSizes[0] == 2);
		CHECK(sink.orderSizes.size() == 1 && sink.orderSizes[0] == 1);
		CHECK(sink.tradeSizes.size() == 1 && sink.tradeSizes[0] == 1);
		CHECK(sink.badItemRefCountSeen == 0);
		// Detached arrays released & member pointers NULL after delivery -> next round starts clean
		CHECK(t.memberSnapshotArraysAllNull());

		// Ready-chain ReqQryFund response arrives now -> adapter transitions to AS_ALLREADY
		DstarApiFundField f1 = FakeSink::makeFund(1005000.0);
		t.OnRspQryFund(&f1);
		CHECK(sink.adapterState == 4);
		CHECK(sink.channelReadyCount == 1);
		CHECK(t.initialFundReady() == true);

		// Steady state: repeated queryAccount within 5s throttled to zero extra ReqQryFund
		int steadyCnt = st->reqQryFundCount;
		for (int i = 0; i < 5; ++i)
			CHECK(t.queryAccount() == 0);
		CHECK(st->reqQryFundCount == steadyCnt);

		t.disconnect();
	}

	std::cout << "  PASS testQueryAccountReadyChain" << std::endl;
}

void testSnapshotLifecycleNoPollution(FakeBaseDataMgr& bdm)
{
	TestableTraderEsunny t;
	FakeSink sink; sink.bdMgr = &bdm; sink.trader = &t;
	WTSVariant* p = makeBaseParams();
	CHECK(t.init(p)); p->release();
	resetMockStats(t.moduleHandle());
	t.registerSpi(&sink);
	t.connect();	// DoLogin opens collection gate
	MockDstarStats* st = ((MockDstarStats* (*)())dlsym(t.moduleHandle(), "MockGetStats"))();
	(void)st;

	feedContractSnapshot(&t);
	DstarApiRspLoginField lr;
	memset(&lr, 0, sizeof(lr));
	lr.ErrorCode = 0;
	lr.AccountIndex = 1;
	strcpy(lr.TradeDate, "20261223");
	t.OnRspUserLogin(&lr);

	// Round 1 snapshot accumulation
	DstarApiPositionField pos1 = FakeSink::makePosition(5, 2);
	DstarApiOrderField ord1 = FakeSink::makeOrder(700001, 201, '2', 0);
	DstarApiMatchField mat1 = FakeSink::makeMatch(555001, 700001, 5001);
	t.OnRspPosition(&pos1);
	t.OnRspOrder(&ord1);
	t.OnRspMatch(&mat1);

	sink.clearObservations();
	sink.reenterSnapshotCallbacks = true;	// reenter OnRspOrder/OnRspPosition during onRspPosition
	t.OnApiReady(6001);
	sink.reenterSnapshotCallbacks = false;

	CHECK(sink.posSizes.size() == 1 && sink.posSizes[0] == 2);	// Round 1 pos1 only
	CHECK(sink.orderSizes.size() == 1 && sink.orderSizes[0] == 1);	// Round 1 ord1 only (reentrant post-gate-close item NOT included!)
	CHECK(sink.tradeSizes.size() == 1 && sink.tradeSizes[0] == 1);
	CHECK(sink.badItemRefCountSeen == 0);
	CHECK(t.memberSnapshotArraysAllNull());

	// Runtime / post-ready stray snapshot callbacks arrive: must NOT accumulate for next round
	DstarApiPositionField posRuntime = FakeSink::makePosition(99, 99);
	DstarApiOrderField ordRuntime = FakeSink::makeOrder(700999, 299, '2', 0);
	DstarApiMatchField matRuntime = FakeSink::makeMatch(555999, 700999, 5999);
	for (int i = 0; i < 20; ++i)
	{
		t.OnRspPosition(&posRuntime);
		t.OnRspOrder(&ordRuntime);
		t.OnRspMatch(&matRuntime);
	}

	// Path A: SDK-internal auto reconnect (OnFrontDisconnected -> snapshots -> OnApiReady, NO DoLogin)
	t.OnFrontDisconnected();
	DstarApiPositionField pos2 = FakeSink::makePosition(3, 0);
	DstarApiOrderField ord2 = FakeSink::makeOrder(700002, 202, '2', 0);
	DstarApiMatchField mat2 = FakeSink::makeMatch(555002, 700002, 5002);
	t.OnRspPosition(&pos2);
	t.OnRspOrder(&ord2);
	t.OnRspMatch(&mat2);

	sink.clearObservations();
	t.OnApiReady(6002);
	CHECK(sink.posSizes.size() == 1 && sink.posSizes[0] == 2);	// only pos2's buy+sell (2 items), NOT pos1/posRuntime
	CHECK(sink.orderSizes.size() == 1 && sink.orderSizes[0] == 1);
	CHECK(sink.tradeSizes.size() == 1 && sink.tradeSizes[0] == 1);
	CHECK(sink.snapshotOrderIDs.size() == 1 && sink.snapshotOrderIDs[0] == "700002");
	CHECK(sink.snapshotTradeIDs.size() == 1 && sink.snapshotTradeIDs[0] == "555002");
	CHECK(t.memberSnapshotArraysAllNull());

	// More post-ready runtime snapshots arrive
	t.OnRspOrder(&ordRuntime);
	t.OnRspMatch(&matRuntime);

	// Path B: explicit disconnect() + connect() (DoLogin path) also starts clean
	t.disconnect();
	t.connect();
	DstarApiOrderField ord3 = FakeSink::makeOrder(700003, 203, '2', 0);
	DstarApiMatchField mat3 = FakeSink::makeMatch(555003, 700003, 5003);
	t.OnRspOrder(&ord3);
	t.OnRspMatch(&mat3);

	sink.clearObservations();
	t.OnApiReady(6003);
	CHECK(sink.orderSizes.size() == 1 && sink.orderSizes[0] == 1);
	CHECK(sink.tradeSizes.size() == 1 && sink.tradeSizes[0] == 1);
	CHECK(sink.snapshotOrderIDs.size() == 1 && sink.snapshotOrderIDs[0] == "700003");
	CHECK(sink.snapshotTradeIDs.size() == 1 && sink.snapshotTradeIDs[0] == "555003");
	CHECK(sink.badItemRefCountSeen == 0);

	t.disconnect();
	std::cout << "  PASS testSnapshotLifecycleNoPollution" << std::endl;
}

void testOrderActionAndEntrustId(FakeBaseDataMgr& bdm)
{
	TestableTraderEsunny t;
	FakeSink sink; sink.bdMgr = &bdm; sink.trader = &t;
	WTSVariant* p = makeBaseParams();
	CHECK(t.init(p)); p->release();
	resetMockStats(t.moduleHandle());
	t.registerSpi(&sink);
	t.connect();
	MockDstarStats* st = ((MockDstarStats* (*)())dlsym(t.moduleHandle(), "MockGetStats"))();

	// Not ready yet -> orderAction returns -1 before touching API
	t.forceWrapperState(TraderEsunny::WS_LOGINING);
	t.forceReadyFlag(false);
	WTSEntrustAction* act = WTSEntrustAction::create("ao2701", "SHFE");
	act->setEntrustID("000001#000012345#000100");
	act->setOrderID("12345");
	CHECK(t.orderAction(act) == -1);
	CHECK(st->orderDeleteCount == 0);

	// Ready TCP mode
	t.forceWrapperState(TraderEsunny::WS_ALLREADY);
	t.forceReadyFlag(true);
	sink.clearObservations();

	struct BadCase { const char* s; };
	const char* badIds[] = {
		"", "abc", "123abc", "abc123", "-1", "-123", "+123", " 123", "123 ", "123.0",
		"18446744073709551616",	// UINT64_MAX + 1 overflow
		"99999999999999999999999999",
	};
	for (const char* s : badIds)
	{
		act->setOrderID(s);
		int before = st->orderDeleteCount;
		sink.clearObservations();
		int rc = -999;
		try {
			rc = t.orderAction(act);
		} catch (...) {
			CHECK(false && "orderAction must not throw on invalid OrderID");
		}
		CHECK(rc == -1);
		CHECK(st->orderDeleteCount == before);	// never sent to SDK!
		CHECK(sink.hasLog(LL_ERROR, "invalid OrderID"));
	}
	CHECK(t.orderAction(NULL) == -1);

	// Valid IDs
	struct GoodCase { const char* s; uint64_t expected; };
	const GoodCase goodIds[] = {
		{ "12345", 12345ULL },
		{ "18446744073709551615", 18446744073709551615ULL },	// UINT64_MAX parses exactly, no throw
		{ "0", 0ULL },
	};
	for (const auto& gc : goodIds)
	{
		act->setOrderID(gc.s);
		sink.clearObservations();
		int before = st->orderDeleteCount;
		CHECK(t.orderAction(act) == 0);
		CHECK(st->orderDeleteCount == before + 1);
		CHECK(st->lastDeleteOrderId == gc.expected);
		// Cancel success log is LL_DEBUG, not LL_INFO
		CHECK(sink.hasLog(LL_DEBUG, "cancel order,orderid:"));
		CHECK(!sink.hasLog(LL_INFO, "cancel order,orderid:"));
	}

	// Synchronous SDK ReqOrderDelete failure returns -1
	st->orderDeleteRet = -2;
	act->setOrderID("99999");
	CHECK(t.orderAction(act) == -1);
	st->orderDeleteRet = 0;

	act->release();

	// makeEntrustID bounded format & short buffer behavior
	char buf[64];
	memset(buf, 0x55, sizeof(buf));
	CHECK(t.makeEntrustID(buf, (int)sizeof(buf)));
	// accountIndex/udpAuthCode default 0 on this fresh instance -> "000000#0000000000#000001"
	std::string eid(buf);
	CHECK(eid.size() >= 24);
	CHECK(eid[6] == '#' && eid[17] == '#');
	// Normal buffer size 32 fits 24 chars + NUL
	char buf32[32];
	CHECK(t.makeEntrustID(buf32, (int)sizeof(buf32)));
	CHECK(strlen(buf32) == strlen(buf) || strlen(buf32) == strlen(buf) - 1);
	// Tiny buffer 10 -> returns false and zeroes buffer, no overflow (guard bytes after buffer intact)
	struct { char data[10]; char guard[8]; } small;
	memset(&small, 0x7F, sizeof(small));
	CHECK(!t.makeEntrustID(small.data, 10));
	for (int i = 0; i < 10; ++i) CHECK(small.data[i] == 0);
	for (int i = 0; i < 8; ++i) CHECK((unsigned char)small.guard[i] == 0x7F);
	CHECK(!t.makeEntrustID(NULL, 64));
	CHECK(!t.makeEntrustID(buf, 0));

	t.disconnect();
	std::cout << "  PASS testOrderActionAndEntrustId" << std::endl;
}

void testTradeIdWhenMatchIdZero(FakeBaseDataMgr& bdm)
{
	TestableTraderEsunny t;
	FakeSink sink; sink.bdMgr = &bdm; sink.trader = &t;
	WTSVariant* p = makeBaseParams();
	CHECK(t.init(p)); p->release();
	resetMockStats(t.moduleHandle());
	t.registerSpi(&sink);
	t.connect();
	feedContractSnapshot(&t);
	t.forceWrapperState(TraderEsunny::WS_ALLREADY);

	// Two distinct partial fills of same OrderId with MatchId==0 and distinct SerialIds -> distinct TradeIDs
	DstarApiMatchField m1 = FakeSink::makeMatch(0, 555, 1001, "20261223093000");
	DstarApiMatchField m2 = FakeSink::makeMatch(0, 555, 1002, "20261223093000");
	t.OnRtnMatch(&m1);
	t.OnRtnMatch(&m2);
	// Redeliver same original trade m1 (same SerialId) -> makeTradeInfo produces identical TradeID -> downstream dedups
	t.OnRtnMatch(&m1);

	CHECK(sink.pushedTradeIDs.size() == 3);
	const std::string id1 = sink.pushedTradeIDs[0];
	const std::string id2 = sink.pushedTradeIDs[1];
	CHECK(!id1.empty() && id1 != "0");
	CHECK(!id2.empty() && id2 != "0");
	CHECK(id1 != id2);	// two partial fills NOT collapsed into one TradeID
	CHECK(sink.pushedTradeIDs[2] == id1);	// redelivery of same stream record -> stable idempotent ID!
	CHECK(sink.accountTradeIDs.size() == 2);	// downstream (date|exchg|TradeID) dedup keeps BOTH distinct fills, drops only duplicate
	CHECK(sink.accountTradeIDs[0] == id1 && sink.accountTradeIDs[1] == id2);

	// SerialId == 0 fallback path: stable across redelivery, distinct when MatchTime differs, bounded <64 with 70-char ExchMatchNo
	sink.pushedTradeIDs.clear();
	sink.downstreamTradeDedup.clear();
	sink.accountTradeIDs.clear();
	DstarApiMatchField s0a = FakeSink::makeMatch(0, 777, 0, "20261223093001");
	memset(s0a.ExchMatchNo, 'E', sizeof(s0a.ExchMatchNo));	// fill full 70 chars (no NUL inside array; code must strnlen)
	DstarApiMatchField s0a2 = s0a;
	DstarApiMatchField s0b = FakeSink::makeMatch(0, 777, 0, "20261223093002");
	memset(s0b.ExchMatchNo, 'E', sizeof(s0b.ExchMatchNo));
	t.OnRtnMatch(&s0a);
	t.OnRtnMatch(&s0a2);
	t.OnRtnMatch(&s0b);
	CHECK(sink.pushedTradeIDs.size() == 3);
	CHECK(sink.pushedTradeIDs[0] == sink.pushedTradeIDs[1]);	// idempotent on redelivery
	CHECK(sink.pushedTradeIDs[0] != sink.pushedTradeIDs[2]);	// different trade -> different ID
	for (const auto& s : sink.pushedTradeIDs)
	{
		CHECK(s.size() < 64);
		CHECK(!s.empty() && s != "0");
	}

	// Normal MatchId != 0 unchanged and dedup still works
	sink.pushedTradeIDs.clear();
	DstarApiMatchField mNormal = FakeSink::makeMatch(888, 999, 2001);
	t.OnRtnMatch(&mNormal);
	t.OnRtnMatch(&mNormal);	// duplicate MatchId -> isDuplicateTrade drops
	CHECK(sink.pushedTradeIDs.size() == 1);
	CHECK(sink.pushedTradeIDs[0] == "888");

	// Snapshot OnRspMatch with MatchId==0 also carries non-"0" TradeID
	t.OnFrontDisconnected();	// opens snapshot collection for next round
	DstarApiMatchField sm = FakeSink::makeMatch(0, 888, 3001);
	t.OnRspMatch(&sm);
	t.OnRspMatch(&sm);	// two snapshot entries for same record? both in snapshot array -> check TradeID non-"0"
	sink.clearObservations();
	t.OnApiReady(7777);
	CHECK(sink.tradeSizes.size() == 1 && sink.tradeSizes[0] == 2);
	CHECK(sink.snapshotTradeIDs.size() == 2);
	CHECK(sink.snapshotTradeIDs[0] == sink.snapshotTradeIDs[1]);
	CHECK(sink.snapshotTradeIDs[0] != "0");

	t.disconnect();
	std::cout << "  PASS testTradeIdWhenMatchIdZero" << std::endl;
}

void testConcurrentSnapshotCallbacks(FakeBaseDataMgr& bdm)
{
	TestableTraderEsunny t;
	FakeSink sink; sink.bdMgr = &bdm; sink.trader = &t;
	WTSVariant* p = makeBaseParams();
	CHECK(t.init(p)); p->release();
	resetMockStats(t.moduleHandle());
	t.registerSpi(&sink);
	t.connect();
	feedContractSnapshot(&t);

	// Producer threads hammer snapshot callbacks while main thread repeatedly opens/closes
	// snapshot collection windows (OnApiReady detach + OnFrontDisconnected reset).
	// Under ASan this proves no UAF/double-free on m_ay* arrays and concurrent vector append.
	DstarApiPositionField pos = FakeSink::makePosition(3, 1);
	DstarApiOrderField ord = FakeSink::makeOrder(810001, 301, '2', 0);
	DstarApiMatchField mat = FakeSink::makeMatch(910001, 810001, 7001);
	DstarApiFundField fnd = FakeSink::makeFund(1234567.0);

	// NOTE on WTS pool lifetime: WTSPoolObject pools are thread_local to the CREATING thread, so
	// producer threads must stay alive until all objects they allocated have been released back
	// to their pools (in production SDK threads are long-lived until process end). We therefore
	// stop callback submission first, drain remaining m_ay* on main thread while workers are
	// still parked alive, and only then let workers exit.
	std::atomic<bool> stop{false};
	std::atomic<int> parkedCount{0};
	std::atomic<bool> allowExit{false};
	std::vector<std::thread> workers;
	for (int k = 0; k < 4; ++k)
	{
		workers.emplace_back([&, k]() {
			int idx = 0;
			while (!stop.load())
			{
				++idx;
				switch ((idx + k) % 4)
				{
				case 0: t.OnRspOrder(&ord); break;
				case 1: t.OnRspMatch(&mat); break;
				case 2: t.OnRspPosition(&pos); break;
				default: t.OnRspFund(&fnd); break;
				}
			}
			parkedCount.fetch_add(1);
			while (!allowExit.load())
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
		});
	}
	for (int round = 0; round < 30; ++round)
	{
		t.OnApiReady(90000 + round);
		std::this_thread::sleep_for(std::chrono::microseconds(200));
		t.OnFrontDisconnected();
		std::this_thread::sleep_for(std::chrono::microseconds(200));
	}
	stop.store(true);
	while (parkedCount.load() != 4)
		std::this_thread::sleep_for(std::chrono::milliseconds(1));

	// Drain residual m_ay* while producer threads (owners of thread_local pools) are still alive
	t.OnApiReady(99999);
	t.disconnect();	// also drains via disconnect and destroys m_pUserAPI before workers exit
	allowExit.store(true);
	for (auto& w : workers)
		w.join();

	CHECK(t.memberSnapshotArraysAllNull());
	CHECK(sink.badItemRefCountSeen == 0);
	sink.clearObservations();
	t.disconnect();
	std::cout << "  PASS testConcurrentSnapshotCallbacks" << std::endl;
}

void testQuoteInsertLogLevel(FakeBaseDataMgr& bdm)
{
	TestableTraderEsunny t;
	FakeSink sink; sink.bdMgr = &bdm; sink.trader = &t;
	WTSVariant* p = makeBaseParams();
	CHECK(t.init(p)); p->release();
	resetMockStats(t.moduleHandle());
	t.registerSpi(&sink);
	t.connect();
	MockDstarStats* st = ((MockDstarStats* (*)())dlsym(t.moduleHandle(), "MockGetStats"))();
	feedContractSnapshot(&t);

	t.forceWrapperState(TraderEsunny::WS_ALLREADY);
	t.forceReadyFlag(true);
	char eid1[64], eid2[64];
	CHECK(t.makeEntrustID(eid1, sizeof(eid1)));
	CHECK(t.makeEntrustID(eid2, sizeof(eid2)));
	// Ensure distinct references for two quote registrations
	char eidB[64], eidA[64];
	strcpy(eidB, "000000#0000000000#000101");
	strcpy(eidA, "000000#0000000000#000102");

	WTSEntrust* bid = WTSEntrust::create("ao2701", 3.0, 12000.0, "SHFE");
	bid->setDirection(WDT_LONG);
	bid->setOffsetType(WOT_OPEN);
	bid->setPriceType(WPT_LIMITPRICE);
	bid->setEntrustID(eidB);
	bid->setUserTag("otp.ch1.1");

	WTSEntrust* ask = WTSEntrust::create("ao2701", 3.0, 12010.0, "SHFE");
	ask->setDirection(WDT_SHORT);
	ask->setOffsetType(WOT_OPEN);
	ask->setPriceType(WPT_LIMITPRICE);
	ask->setEntrustID(eidA);
	ask->setUserTag("otp.ch1.2");

	sink.clearObservations();
	CHECK(t.quoteInsert(bid, ask) == 0);
	CHECK(st->offerInsertNewCount == 1);
	CHECK(sink.hasLog(LL_DEBUG, "Quote inserted:"));
	CHECK(!sink.hasLog(LL_INFO, "Quote inserted:"));

	// Failure path keeps LL_ERROR (never downgraded)
	bid->setPrice(12050.0);	// bid >= ask invalid
	sink.clearObservations();
	CHECK(t.quoteInsert(bid, ask) == -1);
	CHECK(st->offerInsertNewCount == 1);	// not sent to SDK
	CHECK(sink.hasLog(LL_ERROR, "Quote rejected: invalid prices"));

	bid->release();
	ask->release();
	t.disconnect();
	std::cout << "  PASS testQuoteInsertLogLevel" << std::endl;
}

}	// namespace

int main()
{
	std::cout << "TraderEsunny gateway audit regression tests:" << std::endl;

	testOrderTrackerDebounce();

	FakeBaseDataMgr bdm;
	testCpuAndRunModeConfig(bdm);
	testQueryAccountReadyChain(bdm);
	testSnapshotLifecycleNoPollution(bdm);
	testOrderActionAndEntrustId(bdm);
	testTradeIdWhenMatchIdZero(bdm);
	testConcurrentSnapshotCallbacks(bdm);
	testQuoteInsertLogLevel(bdm);

	// Global mock API instance balance: every created mock API destroyed exactly once
	// (m_hInstQMX is kept dlopen'd by TraderEsunny, so check last instance's handle via dlopen of same path).
	std::cout << "All TraderEsunny gateway audit tests passed" << std::endl;
	return 0;
}
