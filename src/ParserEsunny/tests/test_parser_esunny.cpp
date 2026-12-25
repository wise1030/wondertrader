#include "../ParserEsunny.h"
#include "../../Includes/IBaseDataMgr.h"
#include "../../Includes/WTSDataDef.hpp"
#include "../../Includes/WTSContractInfo.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

// F3: Release 构建带 -DNDEBUG 会抹掉标准 assert(), 统一改用显式 CHECK 宏确保断言真实生效
static int g_checks_failed = 0;
#define CHECK(cond) do { \
	if (!(cond)) { \
		std::cerr << "CHECK FAILED at line " << __LINE__ << ": " #cond << std::endl; \
		++g_checks_failed; \
	} \
} while (0)
#define CHECK_EQ(a, b) do { \
	auto _va = (a); auto _vb = (b); \
	if (!(_va == _vb)) { \
		std::cerr << "CHECK_EQ FAILED at line " << __LINE__ << ": " #a " == " #b \
			<< " (" << _va << " vs " << _vb << ")" << std::endl; \
		++g_checks_failed; \
	} \
} while (0)

namespace
{

struct TickSnap
{
	std::string code;
	std::string exchg;
	double price = 0.0;
	double volume = 0.0;
	double totalVol = 0.0;
	uint32_t actionDate = 0;
	uint32_t actionTime = 0;
	uint32_t tradingDate = 0;
};

class FakeBaseDataMgr : public IBaseDataMgr
{
public:
	WTSCommodityInfo* commEc = nullptr;
	WTSCommodityInfo* commAo = nullptr;
	WTSCommodityInfo* commAp = nullptr;
	WTSContractInfo* ctEc = nullptr;
	WTSContractInfo* ctAo = nullptr;
	WTSContractInfo* ctAp = nullptr;

	mutable std::mutex mtx;
	std::vector<std::string> calcArgs; // "stdPID:uDate:uTime"

	FakeBaseDataMgr()
	{
		commEc = WTSCommodityInfo::create("ec", "ec", "INE", "TPL", "TPL");
		commEc->setVolScale(1); commEc->setCategory(CC_Future);
		ctEc = WTSContractInfo::create("ec2701", "ec2701", "INE", "ec");
		ctEc->setCommInfo(commEc);

		commAo = WTSCommodityInfo::create("ao", "ao", "SHFE", "TPL", "TPL");
		commAo->setVolScale(1); commAo->setCategory(CC_Future);
		ctAo = WTSContractInfo::create("ao2701", "ao2701", "SHFE", "ao");
		ctAo->setCommInfo(commAo);

		commAp = WTSCommodityInfo::create("AP", "AP", "CZCE", "TPL", "TPL");
		commAp->setVolScale(1); commAp->setCategory(CC_Future);
		ctAp = WTSContractInfo::create("AP610", "AP610", "CZCE", "AP");
		ctAp->setCommInfo(commAp);
	}

	~FakeBaseDataMgr()
	{
		ctEc->release(); ctAo->release(); ctAp->release();
		commEc->release(); commAo->release(); commAp->release();
	}

	WTSCommodityInfo* getCommodity(const char*) override { return nullptr; }
	WTSCommodityInfo* getCommodity(const char*, const char*) override { return nullptr; }
	WTSContractInfo* getContract(const char* code, const char* exchg = "", uint32_t = 0) override
	{
		if (!code) return nullptr;
		std::string c(code);
		if (c == "ec2701" || (c == "INE.ec2701")) return ctEc;
		if (c == "ao2701" || (c == "SHFE.ao2701")) return ctAo;
		if (c == "AP610" || (c == "CZCE.AP610")) return ctAp;
		(void)exchg;
		return nullptr;
	}
	WTSArray* getContracts(const char* = "", uint32_t = 0) override { return nullptr; }
	WTSSessionInfo* getSession(const char*) override { return nullptr; }
	WTSSessionInfo* getSessionByCode(const char*, const char* = "") override { return nullptr; }
	WTSArray* getAllSessions() override { return nullptr; }
	bool isHoliday(const char*, uint32_t, bool = false) override { return false; }
	uint32_t calcTradingDate(const char* stdPID, uint32_t uDate, uint32_t uTime, bool = false) override
	{
		{
			std::lock_guard<std::mutex> lk(mtx);
			calcArgs.push_back(std::string(stdPID ? stdPID : "") + ":" + std::to_string(uDate) + ":" + std::to_string(uTime));
		}
		// 模拟夜盘 >=20:00 归下一交易日, 直接验证传给日历的是行情日期与 HHMM 而非本机墙钟
		return (uTime >= 2000) ? (uDate + 1) : uDate;
	}
	uint64_t getBoundaryTime(const char*, uint32_t, bool = false, bool = true) override { return 0; }
};

class MockParserSpi : public IParserSpi
{
public:
	IBaseDataMgr* bd = nullptr;
	std::atomic<int> closeEvents{0};
	std::mutex mtx;
	std::vector<std::string> logs;
	std::vector<std::pair<WTSLogLevel, std::string>> levelLogs;
	std::vector<TickSnap> ticks;

	void handleSymbolList(const WTSArray*) override {}
	void handleQuote(WTSTickData* t, uint32_t) override
	{
		if (!t) return;
		TickSnap s;
		s.code = t->code() ? t->code() : "";
		s.exchg = t->exchg() ? t->exchg() : "";
		s.price = t->price();
		s.volume = t->volume();
		s.totalVol = t->totalvolume();
		s.actionDate = t->actiondate();
		s.actionTime = t->actiontime();
		s.tradingDate = t->tradingdate();
		std::lock_guard<std::mutex> lk(mtx);
		ticks.push_back(s);
	}
	void handleParserLog(WTSLogLevel ll, const char* message) override
	{
		std::lock_guard<std::mutex> lk(mtx);
		logs.emplace_back(message ? message : "");
		levelLogs.emplace_back(ll, message ? message : "");
	}
	IBaseDataMgr* getBaseDataMgr() override { return bd; }
	void handleEvent(WTSParserEvent e, int32_t) override
	{
		if (e == WPE_Close) ++closeEvents;
	}
};

class FakeDstarApi : public DstarQuoteApi
{
public:
	std::atomic<int> subCalls{0};
	std::atomic<int> activeSubCalls{0};
	std::atomic<int> callsAfterDestroy{0};
	std::atomic<bool> destroyed{false};
	int subDelayMs = 0;

	mutable std::mutex mtx;
	std::vector<std::string> subscribed;
	std::vector<std::string> unsubscribed;
	std::vector<std::string> events;	//按时间顺序记录 SUB:/UNSUB: 事件用于验证「最后一次退订后绝不再订回」

	~FakeDstarApi() = default;

	int SetSpi(DstarQuoteSpi*) override { return 0; }
	bool SetHostAddress(const char*, unsigned short) override { return true; }
	void SetApiLogPath(const DstarApiPathType) override {}
	void SetCpuId(DstarApiCpuIdType) override {}
	void SetAutoRelogin(bool) override {}
	int Start() override { return 0; }
	int QryCommodity() override { return 0; }
	int QryContract() override { return 0; }
	int Subscribe(const char* c) override
	{
		if (destroyed.load()) ++callsAfterDestroy;
		++subCalls;
		++activeSubCalls;
		if (subDelayMs > 0)
			std::this_thread::sleep_for(std::chrono::milliseconds(subDelayMs));
		{
			std::lock_guard<std::mutex> lk(mtx);
			subscribed.push_back(c ? c : "");
			events.push_back(std::string("SUB:") + (c ? c : ""));
		}
		--activeSubCalls;
		return 0;
	}
	int UnSubscribe(const char* c) override
	{
		if (destroyed.load()) ++callsAfterDestroy;
		std::lock_guard<std::mutex> lk(mtx);
		unsubscribed.push_back(c ? c : "");
		events.push_back(std::string("UNSUB:") + (c ? c : ""));
		return 0;
	}

	bool hasSub(const std::string& s) const
	{
		std::lock_guard<std::mutex> lk(mtx);
		for (const auto& x : subscribed) if (x == s) return true;
		return false;
	}
	size_t subCount() const
	{
		std::lock_guard<std::mutex> lk(mtx);
		return subscribed.size();
	}
	bool hasUnsub(const std::string& s) const
	{
		std::lock_guard<std::mutex> lk(mtx);
		for (const auto& x : unsubscribed) if (x == s) return true;
		return false;
	}
};

static std::atomic<int> g_activeSubAtDestroy{ -1 };
static std::atomic<bool> g_destroyedFlag{ false };
static void fakeApiDestroyer(DstarQuoteApi* p)
{
	FakeDstarApi* f = static_cast<FakeDstarApi*>(p);
	g_activeSubAtDestroy.store(f->activeSubCalls.load());
	f->destroyed.store(true);
	g_destroyedFlag.store(true);
	delete f;
}

} // namespace

// F3 测试注入接缝 (与 ParserEsunny.h 中 friend class ::ParserEsunnyTestAccess 对应)
class ParserEsunnyTestAccess
{
public:
	static void configure(ParserEsunny& p, IBaseDataMgr* bd, bool isFuture, const std::string& commWhitelist)
	{
		p.m_pBaseDataMgr = bd;
		p.m_isFuture = isFuture;
		p.m_strCommodity = commWhitelist;
		p.m_bStopped.store(false, std::memory_order_release);
		p.m_bReady.store(false, std::memory_order_release);
	}

	static void injectApi(ParserEsunny& p, DstarQuoteApi* api)
	{
		std::lock_guard<std::mutex> lk(p.m_apiMtx);
		p.m_pUserAPI = api;
		p.m_funcDestroyer = &fakeApiDestroyer; // disconnect() 调用此销毁器释放堆上 FakeDstarApi
		p.m_funcCreator = nullptr;
		p.m_hInstYS = nullptr;
	}

	static bool isFilterSub(ParserEsunny& p, const std::string& sym)
	{
		std::lock_guard<std::mutex> lk(p.mtx);
		return p.m_filterSubs.find(sym) != p.m_filterSubs.end();
	}
	static bool parseTs(const char* ts, uint32_t& d, uint32_t& t, uint32_t& hhmm)
	{
		return ParserEsunny::parseQuoteTimestamp(ts, ts ? strlen(ts) : 0, d, t, hhmm);
	}
	static bool isStopped(ParserEsunny& p) { return p.m_bStopped.load(std::memory_order_acquire); }
	static bool workerJoinable(ParserEsunny& p) { std::lock_guard<std::mutex> lk(p.mtx); return p.m_subThread.joinable(); }
	static size_t pendingCount(ParserEsunny& p) { std::lock_guard<std::mutex> lk(p.mtx); return p.m_pendingSubs.size(); }
	static void setReadyOnly(ParserEsunny& p, bool v) { p.m_bReady.store(v, std::memory_order_release); }
	static DstarQuoteApi* detachApiNoDelete(ParserEsunny& p)
	{
		std::lock_guard<std::mutex> lk(p.m_apiMtx);
		DstarQuoteApi* r = p.m_pUserAPI;
		p.m_pUserAPI = nullptr;
		return r;
	}
};

namespace
{

static CodeSet makeCodes(std::initializer_list<const char*> items)
{
	CodeSet cs;
	for (const char* it : items) cs.insert(std::string(it));
	return cs;
}

DstarApiQuoteData makeQuote(const char* qContract, const char* ts, uint32_t totalQty, double lastPx = 4000.0)
{
	DstarApiQuoteData q;
	memset(&q, 0, sizeof(q));
	snprintf(q.QContractNo, sizeof(q.QContractNo), "%s", qContract);
	snprintf(q.QDateTimeStamp, sizeof(q.QDateTimeStamp), "%s", ts);
	q.QTotalQty = totalQty;
	q.QLastPrice = lastPx;
	q.QBidPrice1 = lastPx - 0.2;
	q.QAskPrice1 = lastPx + 0.2;
	q.QBidQty1 = 10;
	q.QAskQty1 = 12;
	return q;
}

template<typename Pred>
bool waitUntil(Pred pred, int timeoutMs = 3000)
{
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
	while (std::chrono::steady_clock::now() < deadline)
	{
		if (pred()) return true;
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	return pred();
}

void test_split_contract_code()
{
	std::string prod, month;
	CHECK(ParserEsunny::splitContractCode("a2701", prod, month));
	CHECK(prod == "a" && month == "2701");
	CHECK(ParserEsunny::splitContractCode("m2705", prod, month));
	CHECK(prod == "m" && month == "2705");
	CHECK(ParserEsunny::splitContractCode("ec2701", prod, month));
	CHECK(prod == "ec" && month == "2701");
	CHECK(ParserEsunny::splitContractCode("MA701", prod, month));
	CHECK(prod == "MA" && month == "701");
	CHECK(!ParserEsunny::splitContractCode("2701", prod, month));
	CHECK(!ParserEsunny::splitContractCode("", prod, month));
	CHECK(!ParserEsunny::splitContractCode("MA", prod, month));
	std::cout << "  PASS test_split_contract_code" << std::endl;
}

void test_disconnect_before_ready_does_not_spam_close_event()
{
	ParserEsunny parser;
	MockParserSpi spi;
	parser.registerSpi(&spi);
	FakeDstarApi* api = new FakeDstarApi();
	ParserEsunnyTestAccess::injectApi(parser, api);

	CHECK(!parser.isConnected());
	for (int i = 0; i < 50; ++i)
		parser.OnDisconnect(-1);

	CHECK(spi.closeEvents.load() == 0);
	CHECK(spi.logs.size() == 1);
	CHECK(!parser.isConnected());

	parser.OnApiReady();
	CHECK(parser.isConnected());
	parser.OnDisconnect(-1);
	CHECK(!parser.isConnected());
	CHECK(spi.closeEvents.load() == 1);

	parser.disconnect();
	CHECK(!parser.isConnected());
	std::cout << "  PASS test_disconnect_before_ready_does_not_spam_close_event" << std::endl;
}

void test_volume_increment_trading_date_and_code_mapping()
{
	ParserEsunny parser;
	FakeBaseDataMgr bd;
	MockParserSpi spi;
	spi.bd = &bd;
	parser.registerSpi(&spi);
	ParserEsunnyTestAccess::configure(parser, &bd, true, "ec|ao|AP");

	struct Step { const char* qc; const char* ts; uint32_t total; double expVol; const char* expCode; uint32_t expTd; };
	const Step steps[] = {
		{ "INE|F|ec|2701", "2026-12-24 09:00:00.500", 100, 0.0,  "ec2701", 20261224 }, // 首帧只建基线
		{ "INE|F|ec|2701", "2026-12-24 09:00:01.500", 135, 35.0, "ec2701", 20261224 }, // 正常差值
		{ "INE|F|ec|2701", "2026-12-24 09:00:02.500", 135, 0.0,  "ec2701", 20261224 }, // 零增量
		{ "INE|F|ec|2701", "2026-12-24 09:00:03.500", 120, 0.0,  "ec2701", 20261224 }, // 累计回落重基线, 不给 120 假尖峰
		{ "INE|F|ec|2701", "2026-12-24 09:00:04.500", 125, 5.0,  "ec2701", 20261224 }, // 重基线后恢复差值
		{ "SHF|F|ao|2701", "2026-12-24 09:00:05.500", 50,  0.0,  "ao2701", 20261224 }, // 另一合约独立基线 + 非 ZCE 品种小写
		{ "SHF|F|ao|2701", "2026-12-24 09:00:06.500", 62,  12.0, "ao2701", 20261224 },
		{ "ZCE|F|AP|610",  "2026-12-24 09:00:07.500", 10,  0.0,  "AP610",  20261224 }, // ZCE 品种保持大写
		{ "INE|F|ec|2701", "2026-12-24 09:00:08.500", 130, 5.0,  "ec2701", 20261224 }, // ec 基线不受其它合约干扰
		{ "INE|F|ec|2701", "2026-12-24 21:05:03.500", 300, 0.0,  "ec2701", 20261225 }, // 新夜盘开市 trading_date 变为下一交易日 -> 新基线
		{ "INE|F|ec|2701", "2026-12-24 21:05:04.500", 317, 17.0, "ec2701", 20261225 },
		{ "INE|F|ec|2701", "2026-12-24 23:59:59.500", 330, 13.0, "ec2701", 20261225 }, // 夜盘尾盘同交易日
		{ "INE|F|ec|2701", "2026-12-25 00:00:01.500", 345, 15.0, "ec2701", 20261225 }, // 跨自然日零点但 trading_date 不变 -> 累计量连续差值 15
	};

	for (const auto& st : steps)
	{
		DstarApiQuoteData q = makeQuote(st.qc, st.ts, st.total);
		parser.OnRtnQuote(&q);
	}

	const size_t NSTEP = sizeof(steps) / sizeof(steps[0]);
	CHECK_EQ(bd.calcArgs.size(), NSTEP);
	size_t idx = 0;
	for (const auto& st : steps)
	{
		if (idx >= spi.ticks.size()) break;
		const TickSnap& t = spi.ticks[idx];
		if (!(t.volume == st.expVol)) {
			std::cerr << "volume mismatch at idx " << idx << ": got " << t.volume << " expected " << st.expVol << std::endl;
			++g_checks_failed;
		}
		CHECK(t.code == st.expCode);
		CHECK(t.tradingDate == st.expTd);
		++idx;
	}
	CHECK_EQ(spi.ticks.size(), sizeof(steps) / sizeof(steps[0]));
	if (!spi.ticks.empty())
	{
		CHECK_EQ(spi.ticks[0].actionDate, 20261224u);
		CHECK_EQ(spi.ticks[0].actionTime, 90000500u); // HHMMSSmmm = 090000500 -> strtoul 90000500
		CHECK_EQ(spi.ticks[0].totalVol, 100.0);
		CHECK_EQ(spi.ticks[0].exchg, "INE");
	}

	// 验证 calcTradingDate 收到的是行情日期与 HHMM (2105) 而非本机墙钟小时
	bool sawNightHhmm = false;
	for (const auto& s : bd.calcArgs)
		if (s == "INE.ec:20261224:2105") sawNightHhmm = true;
	CHECK(sawNightHhmm);

	// 异常帧: 未知合约 / 短串 / 无空格时间戳不崩且合法帧增量连续
	DstarApiQuoteData qBad = makeQuote("INE|F|unknown|2701", "2026-12-24 21:06:00.000", 999);
	parser.OnRtnQuote(&qBad);
	DstarApiQuoteData qShort = makeQuote("X", "2026-12-24 21:06:00.000", 999);
	parser.OnRtnQuote(&qShort);
	CHECK_EQ(spi.ticks.size(), sizeof(steps) / sizeof(steps[0]));

	DstarApiQuoteData qNoSpace = makeQuote("INE|F|ec|2701", "2026-12-24", 350);
	parser.OnRtnQuote(&qNoSpace);
	CHECK_EQ(spi.ticks.size(), sizeof(steps) / sizeof(steps[0]) + 1);
	if (spi.ticks.size() > sizeof(steps) / sizeof(steps[0]))
		CHECK(spi.ticks.back().totalVol == 350.0);
		CHECK(spi.ticks.back().volume >= 0.0); // 无空格时间戳回退本机日期不崩溃且 volume 非负

	parser.disconnect();
	std::cout << "  PASS test_volume_increment_trading_date_and_code_mapping" << std::endl;
}

void test_whitelist_skip_emits_summary_warn()
{
	ParserEsunny parser;
	FakeBaseDataMgr bd;
	MockParserSpi spi;
	spi.bd = &bd;
	parser.registerSpi(&spi);
	ParserEsunnyTestAccess::configure(parser, &bd, true, "ec"); // 白名单只有 ec, ao 会被跳过

	FakeDstarApi* api = new FakeDstarApi();
	ParserEsunnyTestAccess::injectApi(parser, api);

	parser.subscribe(makeCodes({ "INE.ec2701", "INE.ao2701" }));
	parser.OnApiReady();

	CHECK(waitUntil([&]() {
		std::lock_guard<std::mutex> lk(spi.mtx);
		for (const auto& lv : spi.levelLogs)
			if (lv.first == LL_WARN && lv.second.find("skipped by commodity whitelist") != std::string::npos)
				return true;
		return false;
	}));

	CHECK(api->hasSub("INE|F|EC|2701"));
	CHECK(!api->hasSub("SHF|F|AO|2701"));
	{
		std::lock_guard<std::mutex> lk(spi.mtx);
		bool foundAo = false;
		for (const auto& lv : spi.levelLogs)
			if (lv.first == LL_WARN && lv.second.find("skipped by commodity whitelist") != std::string::npos && lv.second.find("INE.ao2701") != std::string::npos)
				foundAo = true;
		CHECK(foundAo);
	}

	parser.disconnect();
	CHECK(g_destroyedFlag.load());
	std::cout << "  PASS test_whitelist_skip_emits_summary_warn" << std::endl;
}

void test_pending_before_ready_and_lost_wakeup_barrier()
{
	// A) ready 之前就 subscribe: 保留 pending 不丢, OnApiReady 后全部订阅
	{
		ParserEsunny parser;
		FakeBaseDataMgr bd;
		MockParserSpi spi;
		spi.bd = &bd;
		parser.registerSpi(&spi);
		ParserEsunnyTestAccess::configure(parser, &bd, true, "ec");
		FakeDstarApi* api = new FakeDstarApi();
		ParserEsunnyTestAccess::injectApi(parser, api);

		parser.subscribe(makeCodes({ "INE.ec2701", "INE.ec2702" }));
		std::this_thread::sleep_for(std::chrono::milliseconds(60));
		CHECK_EQ(api->subCount(), 0u); // 未 OnApiReady 前不得盲订
		parser.OnApiReady();
		CHECK(waitUntil([&]() { return api->subCount() == 2; }));
		CHECK(api->hasSub("INE|F|EC|2701"));
		CHECK(api->hasSub("INE|F|EC|2702"));
		parser.disconnect();
	}

	// B) 多轮并发 subscribe 与 OnApiReady 交错屏障: 任何时序交错都不得漏掉一笔订阅 (lost-wakeup 回归)
	for (int round = 0; round < 12; ++round)
	{
		ParserEsunny parser;
		FakeBaseDataMgr bd;
		MockParserSpi spi;
		spi.bd = &bd;
		parser.registerSpi(&spi);
		ParserEsunnyTestAccess::configure(parser, &bd, true, "ec");
		FakeDstarApi* api = new FakeDstarApi();
		ParserEsunnyTestAccess::injectApi(parser, api);

		const int N = 120;
		std::atomic<bool> start{false};
		std::thread producer([&]() {
			while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
			for (int i = 0; i < N; ++i)
			{
				char buf[32];
				snprintf(buf, sizeof(buf), "INE.ec%04d", 2700 + i);
				parser.subscribe(makeCodes({ buf }));
				if ((i % 7) == 0) std::this_thread::sleep_for(std::chrono::microseconds(50));
			}
		});

		std::this_thread::sleep_for(std::chrono::microseconds(100 + round * 230));
		start.store(true, std::memory_order_release);
		std::this_thread::sleep_for(std::chrono::microseconds((round * 37) % 900));
		parser.OnApiReady(); // 与 producer 并发交错触发 ready
		producer.join();

		const bool all_sub_ok = waitUntil([&]() { return api->subCount() == (size_t)N; }, 4000);
		CHECK(all_sub_ok); // 若漏唤醒此处 4s 超时并失败
		if (api->subCount() != (size_t)N)
		{
			std::cerr << "Lost-wakeup round " << round << " got " << api->subCount() << " expected " << N << std::endl;
			++g_checks_failed;
		}

		// C) disconnect 必须在 <1s 内唤醒并 join 阻塞在 cv 上的 worker (证明不再等 60s)
		const auto t0 = std::chrono::steady_clock::now();
		parser.disconnect();
		const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
		CHECK(elapsedMs < 1000);
	}
	std::cout << "  PASS test_pending_before_ready_and_lost_wakeup_barrier" << std::endl;
}

void test_unsubscribe_not_resubscribed_and_disconnect_joins_before_destroy()
{
	ParserEsunny parser;
	FakeBaseDataMgr bd;
	MockParserSpi spi;
	spi.bd = &bd;
	parser.registerSpi(&spi);
	ParserEsunnyTestAccess::configure(parser, &bd, true, "ec");
	FakeDstarApi* api = new FakeDstarApi();
	ParserEsunnyTestAccess::injectApi(parser, api);
	parser.OnApiReady();

	parser.subscribe(makeCodes({ "INE.ec2701", "INE.ec2702" }));
	CHECK(waitUntil([&]() { return api->subCount() == 2; }));

	parser.unsubscribe(makeCodes({ "INE.ec2701" }));
	CHECK(api->hasUnsub("INE|F|EC|2701"));
	CHECK(!ParserEsunnyTestAccess::isFilterSub(parser, "INE.ec2701"));
	CHECK(ParserEsunnyTestAccess::isFilterSub(parser, "INE.ec2702"));

	// 再次 subscribe 其它合约 / 重复 subscribe 原合约触发 worker 活动, 已退订合约不得被悄悄重订 (m_filterSubs 不残留)
	parser.subscribe(makeCodes({ "INE.ec2703" }));
	CHECK(waitUntil([&]() { return api->subCount() == 3; }));
	std::this_thread::sleep_for(std::chrono::milliseconds(50));
	CHECK_EQ(api->subCount(), 3u);
	{
		std::lock_guard<std::mutex> lk(api->mtx);
		int cnt2701 = 0, cnt2702 = 0, cnt2703 = 0;
		for (const auto& s : api->subscribed) {
			if (s == "INE|F|EC|2701") ++cnt2701;
			if (s == "INE|F|EC|2702") ++cnt2702;
			if (s == "INE|F|EC|2703") ++cnt2703;
		}
		CHECK_EQ(cnt2701, 1); // 2701 只在最初订过 1 次, 退订后从未重订
		CHECK_EQ(cnt2702, 1);
		CHECK_EQ(cnt2703, 1);
	}

	// disconnect 时让 worker 正在慢速 Subscribe 循环中: 验证先停止并 join 完 worker 才销毁 API, 且销毁后 0 次 Subscribe
	api->subDelayMs = 20;
	for (int i = 0; i < 20; ++i)
	{
		char buf[32]; snprintf(buf, sizeof(buf), "INE.ec%04d", 3100 + i);
		parser.subscribe(makeCodes({ buf }));
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(25)); // 确保 worker 已进入慢速批次处理中
	parser.disconnect();
	CHECK(g_destroyedFlag.load());
	CHECK_EQ(g_activeSubAtDestroy.load(), 0); // 销毁器被调用时 worker 已 join, 无任何正在执行的 Subscribe (api 随后释放, 不再解引用)
	std::cout << "  PASS test_unsubscribe_not_resubscribed_and_disconnect_joins_before_destroy" << std::endl;
}


void test_review_late_on_api_ready_during_disconnect_no_hang()
{
	ParserEsunny parser;
	FakeBaseDataMgr bd;
	MockParserSpi spi;
	spi.bd = &bd;
	parser.registerSpi(&spi);
	ParserEsunnyTestAccess::configure(parser, &bd, true, "ec");
	FakeDstarApi* api = new FakeDstarApi();
	ParserEsunnyTestAccess::injectApi(parser, api);
	parser.OnApiReady();

	CodeSet cs;
	for (int i = 0; i < 40; ++i)
	{
		char b[32]; snprintf(b, sizeof(b), "INE.ec%04d", 2701 + i);
		cs.insert(b);
	}
	api->subDelayMs = 15; // 慢 Subscribe 拉长 disconnect 窗口
	parser.subscribe(cs);
	std::this_thread::sleep_for(std::chrono::milliseconds(20)); // worker 已进入慢批次

	// 后台线程持续注入迟到 OnApiReady (模拟 SDK SetAutoRelogin 回调在 join 期间触发)
	std::atomic<bool> stopReady{false};
	std::thread readyThread([&]() {
		while (!stopReady.load())
		{
			parser.OnApiReady();
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
	});

	const auto t0 = std::chrono::steady_clock::now();
	parser.disconnect(); // 若 OnApiReady 把 m_bStopped 翻回 false, 此处 join 将永久卡死 (外部 timeout 兜底 + 耗时断言双重验证)
	const auto t1 = std::chrono::steady_clock::now();
	stopReady.store(true);
	readyThread.join();

	const double elapsedMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
	CHECK(elapsedMs < 5000.0);
	CHECK(ParserEsunnyTestAccess::isStopped(parser));
	CHECK(!ParserEsunnyTestAccess::workerJoinable(parser)); // worker 已 join 退出
	CHECK(!parser.isConnected());
	CHECK(g_destroyedFlag.load());
	std::cout << "  PASS test_review_late_on_api_ready_during_disconnect_no_hang (disconnect took " << (int)elapsedMs << " ms)\n" << std::endl;
}

void test_review_unsubscribe_subscribe_race_no_resubscribe()
{
	const std::string targetSub = "INE|F|EC|2755"; // 对应 INE.ec2755
	for (int round = 0; round < 30; ++round)
	{
		ParserEsunny parser;
		FakeBaseDataMgr bd;
		MockParserSpi spi;
		spi.bd = &bd;
		parser.registerSpi(&spi);
		ParserEsunnyTestAccess::configure(parser, &bd, true, "ec");
		FakeDstarApi* api = new FakeDstarApi();
		ParserEsunnyTestAccess::injectApi(parser, api);
		parser.OnApiReady();
		api->subDelayMs = 1;

		CodeSet batch;
		for (int i = 0; i < 60; ++i)
		{
			char b[32]; snprintf(b, sizeof(b), "INE.ec%04d", 2701 + i);
			batch.insert(b);
		}
		std::thread tSub([&]() { parser.subscribe(batch); });
		std::this_thread::sleep_for(std::chrono::milliseconds(3)); // worker 已 swap 大 batch 正在逐个处理

		CodeSet targetSet; targetSet.insert("INE.ec2755");
		parser.unsubscribe(targetSet); // 在 worker 处理批次期间并发退订目标合约
		tSub.join();

		// unsubscribe 返回后, 任何后续 Subscribe 都必须在 m_apiMtx 下先查 m_filterSubs —— 绝不能在最后一次 UNSUB 之后出现目标 SUB!
		std::this_thread::sleep_for(std::chrono::milliseconds(30));
		{
			std::lock_guard<std::mutex> lk(api->mtx);
			int lastUnsubIdx = -1;
			for (size_t i = 0; i < api->events.size(); ++i)
				if (api->events[i] == "UNSUB:" + targetSub) lastUnsubIdx = (int)i;
			CHECK(lastUnsubIdx >= 0);
			for (size_t i = (size_t)(lastUnsubIdx + 1); i < api->events.size(); ++i)
			{
				if (api->events[i] == "SUB:" + targetSub)
				{
					CHECK(false && "target contract re-subscribed AFTER UnSubscribe completed!");
					break;
				}
			}
		}
		parser.disconnect();
	}
	std::cout << "  PASS test_review_unsubscribe_subscribe_race_no_resubscribe (30 rounds)\n" << std::endl;
}

void test_review_disconnect_requeue_and_recovery()
{
	// A) 批次中途 OnDisconnect (m_bReady=false): 未处理合约重灌 pending, 掉线期间不盲订, 重连 OnApiReady 后全部补订成功
	{
		ParserEsunny parser;
		FakeBaseDataMgr bd;
		MockParserSpi spi;
		spi.bd = &bd;
		parser.registerSpi(&spi);
		ParserEsunnyTestAccess::configure(parser, &bd, true, "ec");
		FakeDstarApi* api = new FakeDstarApi();
		ParserEsunnyTestAccess::injectApi(parser, api);
		parser.OnApiReady();
		api->subDelayMs = 10;

		CodeSet batch;
		for (int i = 0; i < 40; ++i)
		{
			char b[32]; snprintf(b, sizeof(b), "INE.ec%04d", 2801 + i);
			batch.insert(b);
		}
		parser.subscribe(batch);
		CHECK(waitUntil([&]() { return api->subCount() >= 2; }, 2000));
		parser.OnDisconnect(-1); // 模拟盘中掉线 -> m_bReady=false

		std::this_thread::sleep_for(std::chrono::milliseconds(80));
		const size_t subCountWhenOffline = api->subCount();
		std::this_thread::sleep_for(std::chrono::milliseconds(250));
		CHECK_EQ(api->subCount(), subCountWhenOffline); // 掉线期间不得继续盲订后续合约!
		const size_t pendOffline = ParserEsunnyTestAccess::pendingCount(parser);
		CHECK(pendOffline > 0);

		// 重连恢复: OnApiReady 后把 pending 全部订上, 40 个合约一个不少全部到 SDK
		parser.OnApiReady();
		auto uniqueSubCount = [&]() {
			std::lock_guard<std::mutex> lk(api->mtx);
			std::set<std::string> uniq(api->subscribed.begin(), api->subscribed.end());
			return uniq.size();
		};
		CHECK(waitUntil([&]() { return uniqueSubCount() == 40; }, 5000));
		CHECK_EQ(uniqueSubCount(), 40u);
		CHECK_EQ(ParserEsunnyTestAccess::pendingCount(parser), (size_t)0);
		parser.disconnect();
	}

	// B) API 对象空但 m_bReady 残留 true: 批次 abort 全部重灌 pending 不丢失, 且有退避不忙旋, 注入新 API 后全部补订成功
	{
		ParserEsunny parser;
		FakeBaseDataMgr bd;
		MockParserSpi spi;
		spi.bd = &bd;
		parser.registerSpi(&spi);
		ParserEsunnyTestAccess::configure(parser, &bd, true, "ec");
		FakeDstarApi* oldApi = new FakeDstarApi();
		ParserEsunnyTestAccess::injectApi(parser, oldApi);

		CodeSet batch;
		for (int i = 0; i < 20; ++i)
		{
			char b[32]; snprintf(b, sizeof(b), "INE.ec%04d", 2901 + i);
			batch.insert(b);
		}
		parser.subscribe(batch); // 此时 m_bReady=false, pending=20, worker 在 cv 上睡
		CHECK_EQ(ParserEsunnyTestAccess::pendingCount(parser), (size_t)20);

		// 摘除 API 置空 (不销毁, 留测试持有后手动 delete), 再强行把 m_bReady 置 true 唤醒 worker 触发 API null abort
		DstarQuoteApi* detached = ParserEsunnyTestAccess::detachApiNoDelete(parser);
		ParserEsunnyTestAccess::setReadyOnly(parser, true);
		parser.subscribe(CodeSet()); // notify_all 唤醒 worker

		CHECK(waitUntil([&]() { return ParserEsunnyTestAccess::pendingCount(parser) == 20; }, 1000));
		std::this_thread::sleep_for(std::chrono::milliseconds(450)); // 观察重灌+退避循环稳定, pending 不丢
		CHECK_EQ(ParserEsunnyTestAccess::pendingCount(parser), (size_t)20);
		CHECK(!ParserEsunnyTestAccess::isStopped(parser));
		CHECK(ParserEsunnyTestAccess::workerJoinable(parser)); // worker 仍存活未退出

		delete static_cast<FakeDstarApi*>(detached);
		FakeDstarApi* api2 = new FakeDstarApi();
		ParserEsunnyTestAccess::injectApi(parser, api2);
		parser.OnApiReady();
		CHECK(waitUntil([&]() { return api2->subCount() == 20; }, 5000));
		CHECK_EQ(api2->subCount(), 20u); // 20 个合约全部补订成功且未重复
		CHECK_EQ(ParserEsunnyTestAccess::pendingCount(parser), (size_t)0);
		(void)oldApi;
		parser.disconnect();
	}

	std::cout << "  PASS test_review_disconnect_requeue_and_recovery\n" << std::endl;
}

void test_review_strict_timestamp_and_reconnect_volume_baseline()
{
	uint32_t d = 0, t = 0, hhmm = 0;
	CHECK(ParserEsunnyTestAccess::parseTs("2026-12-24 21:05:03.5", d, t, hhmm));
	CHECK_EQ(d, 20261224u); CHECK_EQ(t, 210503500u); CHECK_EQ(hhmm, 2105u); // 1位毫秒右补零成 500ms, HHMM 精确 2105 非 21!
	CHECK(ParserEsunnyTestAccess::parseTs("2026-12-24 21:05:03.50", d, t, hhmm));
	CHECK_EQ(t, 210503500u);
	CHECK(ParserEsunnyTestAccess::parseTs("2026-12-24 21:05:03", d, t, hhmm));
	CHECK_EQ(t, 210503000u);
	CHECK(ParserEsunnyTestAccess::parseTs("2026-12-24 21:05:03.5000", d, t, hhmm));
	CHECK_EQ(t, 210503500u);

	const char* badTs[] = {
		"2026-1-5 09:00:00.000",   // 非补零月日
		"2026-13-01 09:00:00.000", // 非法月
		"2026-12-24 25:00:00.000", // 非法小时
		"2026-12-24 21:05:03.abc", // 非数字毫秒
		"2026-12-24 09:00:00.12x", // 毫秒夹非数字
		"garbage", ""
	};
	for (const char* b : badTs)
	{
		d = t = hhmm = 0;
		CHECK(!ParserEsunnyTestAccess::parseTs(b, d, t, hhmm));
	}

	// 端到端 OnRtnQuote 验证 action_time 规范 9 位与喂给 calcTradingDate 的 HHMM
	{
		ParserEsunny parser;
		FakeBaseDataMgr bd;
		MockParserSpi spi;
		spi.bd = &bd;
		parser.registerSpi(&spi);
		ParserEsunnyTestAccess::configure(parser, &bd, true, "ec");

		DstarApiQuoteData q1 = makeQuote("INE|F|ec|2701", "2026-12-24 21:05:03.5", 100);
		parser.OnRtnQuote(&q1);
		CHECK_EQ(spi.ticks.size(), (size_t)1);
		CHECK_EQ(spi.ticks[0].actionTime, 210503500u);
		CHECK_EQ(spi.ticks[0].tradingDate, 20261225u); // 21:05 (>=2000) 夜盘归下一交易日 20261225 (原 .5 错算成 00:21 会归 20261224!)
		CHECK_EQ(spi.ticks[0].volume, 0.0);

		DstarApiQuoteData q2 = makeQuote("INE|F|ec|2701", "2026-12-24 21:05:04.5", 135);
		parser.OnRtnQuote(&q2);
		CHECK_EQ(spi.ticks.back().volume, 35.0); // 同 trading_date 连续差分 135-100=35 (中间 trading_date 未乱跳重置基线)

		// 断线清空基线: 重连首帧即使累计量从 135 跳到 999 也给增量 0, 下一帧恢复差分 11, 不注入断线期 864 假量尖峰!
		parser.OnDisconnect(-1);
		DstarApiQuoteData q3 = makeQuote("INE|F|ec|2701", "2026-12-24 21:10:00.000", 999);
		parser.OnRtnQuote(&q3);
		CHECK_EQ(spi.ticks.back().volume, 0.0);
		DstarApiQuoteData q4 = makeQuote("INE|F|ec|2701", "2026-12-24 21:10:01.000", 1010);
		parser.OnRtnQuote(&q4);
		CHECK_EQ(spi.ticks.back().volume, 11.0);

		// 非补零日期整体回退本机时间, action_date 不会是 202615, action_time 规范
		DstarApiQuoteData qBad = makeQuote("INE|F|ec|2701", "2026-1-5 09:00:00.000", 1020);
		parser.OnRtnQuote(&qBad);
		CHECK(spi.ticks.back().actionDate != 202615u);
		CHECK(spi.ticks.back().actionDate >= 20260101u);
		parser.disconnect();
	}

	std::cout << "  PASS test_review_strict_timestamp_and_reconnect_volume_baseline\n" << std::endl;
}

} // namespace

int main()
{
	std::cout << "ParserEsunny tests (F3 CHECK-enabled):" << std::endl;
	test_split_contract_code();
	test_disconnect_before_ready_does_not_spam_close_event();
	test_volume_increment_trading_date_and_code_mapping();
	test_whitelist_skip_emits_summary_warn();
	test_pending_before_ready_and_lost_wakeup_barrier();
	test_unsubscribe_not_resubscribed_and_disconnect_joins_before_destroy();
	test_review_late_on_api_ready_during_disconnect_no_hang();
	test_review_unsubscribe_subscribe_race_no_resubscribe();
	test_review_disconnect_requeue_and_recovery();
	test_review_strict_timestamp_and_reconnect_volume_baseline();
	if (g_checks_failed != 0)
	{
		std::cerr << "FAILED checks: " << g_checks_failed << std::endl;
		return 1;
	}
	std::cout << "All ParserEsunny tests passed" << std::endl;
	return 0;
}
