/*!
 * \file test_cancel_reject_contract_uft.cpp
 * \project WonderTrader
 *
 * \brief 撤单被拒（cancel reject）契约的 UFT 适配器级单测（2026-12-20）
 *
 * 覆盖 src/WtUftCore/TraderAdapter.cpp 的 onTraderError -> handleCancelReject 通路。
 * 与 WtCore 版的差异：
 *   - usertag 前缀是 "wtp.{channelId}"（WtCore 是 "otp.{channelId}"）；
 *   - 新通路要求 _state == AS_ALLREADY，用例必须先把状态机推到位；
 *   - D6：Z1 终态对账逻辑原样保留并在本通路之后执行 —— 已终态的缓存单会被 Z1
 *     再重推一次 onPushOrder，缓存未命中时 Z1 只告警不合成终态；本用例把这些行为
 *     一并钉住，避免后续收敛 Z1 时无声改变可观测行为。
 *
 * 必须独立成目标（TestUnitsUft）：wtp::TraderAdapter 在 WtCore / WtUftCore 中同名
 * 但成员布局不同，且 makeLocalOrderID 一个是强符号一个是 inline，两者不能同链接。
 */
#include "gtest/gtest/gtest.h"

#include <boost/noncopyable.hpp>

#include "../WtUftCore/TraderAdapter.h"
#include "../WtUftCore/ITrdNotifySink.h"
#include "../Includes/IBaseDataMgr.h"
#include "../Includes/ITraderApi.h"
#include "../Includes/WTSContractInfo.hpp"
#include "../Includes/WTSError.hpp"
#include "../Includes/WTSTradeDef.hpp"

#include <cstring>
#include <string>
#include <vector>

using namespace wtp;

namespace
{
	const char* CHANNEL_ID = "crtestuft";
	const char* CODE = "IF2612";
	const char* EXCHG = "CFFEX";
	const char* PID = "IF";
	const char* EXPECTED_STDCODE = "CFFEX.IF2612";

	std::string tagOf(uint32_t localid)
	{
		return std::string("wtp.") + CHANNEL_ID + "." + std::to_string(localid);
	}

	class MockTraderApi : public ITraderApi
	{
	public:
		virtual bool init(WTSVariant* params) override { return true; }
		virtual void release() override {}
		virtual void registerSpi(ITraderSpi* listener) override { _spi = listener; }
		virtual void connect() override {}
		virtual void disconnect() override {}
		virtual bool isConnected() override { return true; }
		virtual int queryPositions() override { return 0; }
		virtual int queryOrders() override { return 0; }
		virtual int queryTrades() override { return 0; }
		virtual int queryAccount() override { return 0; }

		ITraderSpi* _spi = NULL;
	};

	class MockBaseDataMgr : public IBaseDataMgr
	{
	public:
		MockBaseDataMgr(WTSContractInfo* cInfo) : _cInfo(cInfo) {}

		virtual WTSCommodityInfo* getCommodity(const char* exchgpid) override { return NULL; }
		virtual WTSCommodityInfo* getCommodity(const char* exchg, const char* pid) override { return NULL; }

		virtual WTSContractInfo* getContract(const char* code, const char* exchg = "", uint32_t uDate = 0) override
		{
			if (_cInfo == NULL || code == NULL)
				return NULL;
			if (strcmp(code, _cInfo->getCode()) != 0)
				return NULL;
			if (exchg != NULL && exchg[0] != 0 && strcmp(exchg, _cInfo->getExchg()) != 0)
				return NULL;
			return _cInfo;
		}

		virtual WTSArray* getContracts(const char* exchg = "", uint32_t uDate = 0) override { return NULL; }

		virtual WTSSessionInfo* getSession(const char* sid) override { return NULL; }
		virtual WTSSessionInfo* getSessionByCode(const char* code, const char* exchg = "") override { return NULL; }
		virtual WTSArray* getAllSessions() override { return NULL; }

		virtual bool isHoliday(const char* pid, uint32_t uDate, bool isTpl = false) override { return false; }
		virtual uint32_t calcTradingDate(const char* stdPID, uint32_t uDate, uint32_t uTime, bool isSession = false) override { return uDate; }
		virtual uint64_t getBoundaryTime(const char* stdPID, uint32_t tDate, bool isSession = false, bool isStart = true) override { return 0; }

	private:
		WTSContractInfo* _cInfo;
	};

	struct RejectRecord
	{
		uint32_t			localid;
		std::string			stdCode;
		WTSCancelRejectType	type;
	};

	class RecordingSink : public ITrdNotifySink
	{
	public:
		virtual void on_trade(uint32_t localid, const char* stdCode, bool isLong, uint32_t offset, double vol, double price) override {}

		virtual void on_order(uint32_t localid, const char* stdCode, bool isLong, uint32_t offset, double totalQty, double leftQty, double price, bool isCanceled = false) override
		{
			++_orderPushes;
		}

		virtual void on_channel_ready(uint32_t tradingday) override { ++_channelReady; }
		virtual void on_channel_lost() override {}

		virtual void on_cancel_reject(uint32_t localid, const char* stdCode, WTSCancelRejectType type) override
		{
			RejectRecord rec;
			rec.localid = localid;
			rec.stdCode = (stdCode == NULL ? "" : stdCode);
			rec.type = type;
			_rejects.push_back(rec);
		}

		const std::vector<RejectRecord>& rejects() const { return _rejects; }
		int orderPushes() const { return _orderPushes; }
		int channelReady() const { return _channelReady; }

	private:
		std::vector<RejectRecord>	_rejects;
		int							_orderPushes = 0;
		int							_channelReady = 0;
	};

	class UftCancelRejectContractTest : public ::testing::Test
	{
	protected:
		virtual void SetUp() override
		{
			_comm = WTSCommodityInfo::create(PID, PID, EXCHG, "SD0930", "TPL");
			_comm->setCategory(CC_Future);
			_comm->setTradingMode(TM_Both);
			_comm->setVolScale(1);
			_comm->setPriceTick(0.2);

			_contract = WTSContractInfo::create(CODE, CODE, EXCHG, PID);
			_contract->setCommInfo(_comm);

			_bdMgr = new MockBaseDataMgr(_contract);
			_api = new MockTraderApi();
			_sink = new RecordingSink();

			_adapter = new TraderAdapter();
			ASSERT_TRUE(_adapter->initExt(CHANNEL_ID, _api, _bdMgr, NULL));
			_adapter->addSink(_sink);
			ASSERT_TRUE(_adapter->run());
		}

		virtual void TearDown() override
		{
			if (_adapter)
			{
				_adapter->release();
				delete _adapter;
				_adapter = NULL;
			}
			delete _sink;
			delete _api;
			delete _bdMgr;
			// _comm / _contract 有意不释放：适配器内部可能仍有引用
		}

		/*!
		 * \brief 把 UFT 适配器从 AS_LOGINING 推到 AS_ALLREADY。
		 *        新通路在 _state != AS_ALLREADY 时直接 return（WtUftCore/TraderAdapter.cpp:2318）。
		 */
		void driveToReady()
		{
			_adapter->onLoginResult(true, "ok", 20261221);
			_adapter->onRspPosition(NULL);
			_adapter->onRspOrders(NULL);
			_adapter->onRspTrades(NULL);
			_adapter->onRspAccount(NULL);
		}

		WTSOrderInfo* makeOrder(uint32_t localid, const char* orderID, WTSOrderState st)
		{
			WTSOrderInfo* ord = WTSOrderInfo::create();
			ord->setCode(CODE);
			ord->setExchange(EXCHG);
			ord->setContractInfo(_contract);
			ord->setUserTag(tagOf(localid).c_str());
			ord->setEntrustID(orderID);
			ord->setOrderID(orderID);
			ord->setStateMsg("unit-test");
			ord->setDirection(WDT_LONG);
			ord->setOffsetType(WOT_OPEN);
			ord->setOrderFlag(WOF_NOR);
			ord->setBusinessType(BT_CASH);
			ord->setNetDirection(true);
			ord->setVolume(1);
			ord->setVolTraded(0);
			ord->setVolLeft(1);
			ord->setPrice(4000);
			ord->setOrderDate(20261221);
			ord->setOrderTime(20261221100000);
			ord->setOrderState(st);
			return ord;
		}

		void pushOrder(uint32_t localid, const char* orderID, WTSOrderState st)
		{
			WTSOrderInfo* ord = makeOrder(localid, orderID, st);
			_adapter->onPushOrder(ord);
			ord->release();
		}

		WTSEntrustAction* makeAction(const char* usertag, const char* code = CODE, const char* exchg = EXCHG)
		{
			WTSEntrustAction* act = WTSEntrustAction::create(code, exchg);
			act->setUserTag(usertag);
			act->setActionFlag(WAF_CANCEL);
			return act;
		}

		void fireCancelReject(const char* usertag, const char* code = CODE, const char* exchg = EXCHG)
		{
			WTSError* err = WTSError::create(WEC_ORDERCANCEL, "unit-test cancel rejected");
			WTSEntrustAction* act = makeAction(usertag, code, exchg);
			_adapter->onTraderError(err, act);
			act->release();
			err->release();
		}

		const std::vector<RejectRecord>& rejects() const { return _sink->rejects(); }

		WTSCommodityInfo*	_comm = NULL;
		WTSContractInfo*		_contract = NULL;
		MockBaseDataMgr*		_bdMgr = NULL;
		MockTraderApi*		_api = NULL;
		RecordingSink*		_sink = NULL;
		TraderAdapter*		_adapter = NULL;
	};
}

//////////////////////////////////////////////////////////////////////////
// 状态机前置条件
//////////////////////////////////////////////////////////////////////////

// 通道未就绪（_state != AS_ALLREADY）时，新通路整条不生效
TEST_F(UftCancelRejectContractTest, NotReadyChannelIgnoresCancelReject)
{
	fireCancelReject(tagOf(2001).c_str());
	EXPECT_EQ(0u, rejects().size());
	EXPECT_EQ(0, _sink->channelReady());
}

TEST_F(UftCancelRejectContractTest, ChannelBecomesReady)
{
	driveToReady();
	EXPECT_EQ(1, _sink->channelReady());
}

//////////////////////////////////////////////////////////////////////////
// 分类：缓存命中
//////////////////////////////////////////////////////////////////////////

// 缓存未命中且从未见过该单 -> UNKNOWN；Z1 (c) 只告警、不合成终态、不重推
TEST_F(UftCancelRejectContractTest, UnknownWhenOrderNeverSeen)
{
	driveToReady();
	const int pushesBefore = _sink->orderPushes();

	fireCancelReject(tagOf(2002).c_str());

	ASSERT_EQ(1u, rejects().size());
	EXPECT_EQ(2002u, rejects()[0].localid);
	EXPECT_EQ(WCRT_UNKNOWN, rejects()[0].type);
	EXPECT_EQ(EXPECTED_STDCODE, rejects()[0].stdCode);
	EXPECT_EQ(pushesBefore, _sink->orderPushes());
}

// 缓存命中且非终态 -> REJECTED_LIVE；Z1 (b) 不做任何事
TEST_F(UftCancelRejectContractTest, RejectedLiveWhenCachedOrderNotTerminal)
{
	driveToReady();
	pushOrder(2003, "O2003", WOS_NotTraded_Queuing);
	const int pushesBefore = _sink->orderPushes();

	fireCancelReject(tagOf(2003).c_str());

	ASSERT_EQ(1u, rejects().size());
	EXPECT_EQ(WCRT_REJECTED_LIVE, rejects()[0].type);
	EXPECT_EQ(pushesBefore, _sink->orderPushes());
}

// 缓存命中且已全部成交 -> ALREADY_TERMINAL；D6：Z1 (a) 会原样重推一次
TEST_F(UftCancelRejectContractTest, AlreadyTerminalWhenCachedOrderAllTraded)
{
	driveToReady();
	pushOrder(2004, "O2004", WOS_AllTraded);
	const int pushesBefore = _sink->orderPushes();

	fireCancelReject(tagOf(2004).c_str());

	ASSERT_EQ(1u, rejects().size());
	EXPECT_EQ(WCRT_ALREADY_TERMINAL, rejects()[0].type);
	EXPECT_EQ(pushesBefore + 1, _sink->orderPushes());
}

// 首推即已撤销：终态单留在缓存里，分类走「缓存命中且已终态」分支
TEST_F(UftCancelRejectContractTest, AlreadyTerminalWhenCachedOrderCanceled)
{
	driveToReady();
	pushOrder(2005, "O2005", WOS_Canceled);

	fireCancelReject(tagOf(2005).c_str());

	ASSERT_EQ(1u, rejects().size());
	EXPECT_EQ(WCRT_ALREADY_TERMINAL, rejects()[0].type);
}

// 先活单后终态：终态单被移出 _orders，靠「已见终态记忆」判 ALREADY_TERMINAL；
// Z1 此时缓存未命中，走 (c) 只告警不重推
TEST_F(UftCancelRejectContractTest, AlreadyTerminalViaTerminalMemoAfterRemoval)
{
	driveToReady();
	pushOrder(2006, "O2006", WOS_NotTraded_Queuing);
	pushOrder(2006, "O2006", WOS_Canceled);
	const int pushesBefore = _sink->orderPushes();

	fireCancelReject(tagOf(2006).c_str());

	ASSERT_EQ(1u, rejects().size());
	EXPECT_EQ(WCRT_ALREADY_TERMINAL, rejects()[0].type);
	EXPECT_EQ(pushesBefore, _sink->orderPushes());
}

// D2：WOS_NotTraded_NotQueuing 不算终态
TEST_F(UftCancelRejectContractTest, NotQueuingStateIsNotTerminal)
{
	driveToReady();
	pushOrder(2007, "O2007", WOS_NotTraded_NotQueuing);

	fireCancelReject(tagOf(2007).c_str());

	ASSERT_EQ(1u, rejects().size());
	EXPECT_EQ(WCRT_REJECTED_LIVE, rejects()[0].type);
}

//////////////////////////////////////////////////////////////////////////
// 不合成终态 / D4
//////////////////////////////////////////////////////////////////////////

// 活单被拒不得升级为终态：两次被拒都必须是 REJECTED_LIVE
TEST_F(UftCancelRejectContractTest, NoSyntheticTerminalForLiveOrder)
{
	driveToReady();
	pushOrder(2008, "O2008", WOS_NotTraded_Queuing);

	fireCancelReject(tagOf(2008).c_str());
	fireCancelReject(tagOf(2008).c_str());

	ASSERT_EQ(2u, rejects().size());
	EXPECT_EQ(WCRT_REJECTED_LIVE, rejects()[0].type);
	EXPECT_EQ(WCRT_REJECTED_LIVE, rejects()[1].type);
}

// D4：不去重，重复上报原样重复到达下游
TEST_F(UftCancelRejectContractTest, DuplicateDeliveryIsForwardedTwice)
{
	driveToReady();
	pushOrder(2009, "O2009", WOS_NotTraded_Queuing);

	fireCancelReject(tagOf(2009).c_str());
	fireCancelReject(tagOf(2009).c_str());

	EXPECT_EQ(2u, rejects().size());
}

// 已见终态记忆有界（FIFO 淘汰）；容量对应 TERMINAL_MEMO_CAPACITY（8192）
TEST_F(UftCancelRejectContractTest, TerminalMemoIsBoundedAndEvictsOldest)
{
	driveToReady();
	pushOrder(1, "O-LIVE", WOS_NotTraded_Queuing);

	const uint32_t base = 60000;
	const uint32_t capacity = 8192;
	for (uint32_t i = 0; i <= capacity; i++)
	{
		uint32_t lid = base + i;
		std::string oid = "O" + std::to_string(lid);
		pushOrder(lid, oid.c_str(), WOS_Canceled);
	}

	fireCancelReject(tagOf(base).c_str());
	fireCancelReject(tagOf(base + 1).c_str());

	ASSERT_EQ(2u, rejects().size());
	EXPECT_EQ(base, rejects()[0].localid);
	EXPECT_EQ(WCRT_UNKNOWN, rejects()[0].type);
	EXPECT_EQ(base + 1, rejects()[1].localid);
	EXPECT_EQ(WCRT_ALREADY_TERMINAL, rejects()[1].type);
}

//////////////////////////////////////////////////////////////////////////
// usertag 校验
//////////////////////////////////////////////////////////////////////////

TEST_F(UftCancelRejectContractTest, IgnoresForeignChannelUsertag)
{
	driveToReady();
	fireCancelReject("wtp.other.2010");
	EXPECT_EQ(0u, rejects().size());
}

TEST_F(UftCancelRejectContractTest, IgnoresUsertagEqualToPattern)
{
	driveToReady();
	fireCancelReject("wtp.crtestuft");
	EXPECT_EQ(0u, rejects().size());
}

TEST_F(UftCancelRejectContractTest, IgnoresUsertagWithWrongSeparator)
{
	driveToReady();
	fireCancelReject("wtp.crtestuftX2011");
	EXPECT_EQ(0u, rejects().size());
}

TEST_F(UftCancelRejectContractTest, IgnoresZeroLocalId)
{
	driveToReady();
	fireCancelReject("wtp.crtestuft.0");
	EXPECT_EQ(0u, rejects().size());
}

//////////////////////////////////////////////////////////////////////////
// 入口守卫
//////////////////////////////////////////////////////////////////////////

TEST_F(UftCancelRejectContractTest, IgnoresNonCancelErrorCode)
{
	driveToReady();
	WTSError* err = WTSError::create(WEC_ORDERINSERT, "insert rejected");
	WTSEntrustAction* act = makeAction(tagOf(2012).c_str());
	_adapter->onTraderError(err, act);
	act->release();
	err->release();

	EXPECT_EQ(0u, rejects().size());
}

TEST_F(UftCancelRejectContractTest, IgnoresNullPayload)
{
	driveToReady();
	WTSError* err = WTSError::create(WEC_ORDERCANCEL, "cancel rejected");
	_adapter->onTraderError(err, NULL);
	err->release();

	EXPECT_EQ(0u, rejects().size());
}

TEST_F(UftCancelRejectContractTest, NullErrorDoesNotCrash)
{
	driveToReady();
	_adapter->onTraderError(NULL, NULL);
	EXPECT_EQ(0u, rejects().size());
}

//////////////////////////////////////////////////////////////////////////
// 合约缺失（如 Esunny 撤单应答无合约字段）
//////////////////////////////////////////////////////////////////////////

TEST_F(UftCancelRejectContractTest, ReportsWithEmptyStdCodeWhenContractUnknown)
{
	driveToReady();
	fireCancelReject(tagOf(2013).c_str(), "NOSUCH", "XXXX");

	ASSERT_EQ(1u, rejects().size());
	EXPECT_EQ(2013u, rejects()[0].localid);
	EXPECT_EQ(WCRT_UNKNOWN, rejects()[0].type);
	EXPECT_TRUE(rejects()[0].stdCode.empty());
}

TEST_F(UftCancelRejectContractTest, ReportsWhenActionHasNoContractFields)
{
	driveToReady();
	fireCancelReject(tagOf(2014).c_str(), "", "");

	ASSERT_EQ(1u, rejects().size());
	EXPECT_EQ(2014u, rejects()[0].localid);
	EXPECT_TRUE(rejects()[0].stdCode.empty());
}

//////////////////////////////////////////////////////////////////////////
// F2 新增: TraderAdapter 账本/拒单契约 + 真 UftStraContext 先发后登回放与跨策略隔离契约测试
//////////////////////////////////////////////////////////////////////////

#include "../Includes/UftStrategyDefs.h"
#include "../WtUftCore/UftStraContext.h"
#include "../WtUftCore/WtUftEngine.h"
#include "../WtUftCore/WtHelper.h"
#include "../WtUftCore/ActionPolicyMgr.h"

#include <algorithm>
#include <functional>
#include <fstream>
#include <memory>
#include <unistd.h>

namespace
{
	struct F2MockApi : public MockTraderApi
	{
		std::function<int(WTSEntrust*, ITraderSpi*)> on_insert;
		int orderInsert(WTSEntrust* e) override
		{
			return on_insert ? on_insert(e, _spi) : 0;
		}
		int orderAction(WTSEntrustAction* a) override { (void)a; return 0; }
		bool makeEntrustID(char* buffer, int length) override
		{
			static int seq = 1000;
			snprintf(buffer, (size_t)length, "EID%u", ++seq);
			return true;
		}
	};

	struct F2SeqSink : public ITrdNotifySink
	{
		std::vector<std::string> evs;
		void on_trade(uint32_t localid, const char* stdCode, bool isLong, uint32_t offset, double vol, double price) override
		{
			(void)stdCode; (void)isLong; (void)offset; (void)price;
			evs.push_back("T:" + std::to_string(localid) + ":" + std::to_string((int)vol));
		}
		void on_order(uint32_t localid, const char* stdCode, bool isLong, uint32_t offset, double totalQty, double leftQty, double price, bool isCanceled = false) override
		{
			(void)stdCode; (void)isLong; (void)offset; (void)totalQty; (void)leftQty; (void)price;
			evs.push_back(std::string("O:") + (isCanceled ? "1:" : "0:") + std::to_string(localid));
		}
		void on_entrust(uint32_t localid, const char* stdCode, bool bSuccess, const char* message) override
		{
			(void)message; (void)stdCode;
			evs.push_back(std::string("E:") + (bSuccess ? "1:" : "0:") + std::to_string(localid));
		}
		void on_channel_ready(uint32_t tradingday) override { (void)tradingday; }
		void on_channel_lost() override {}
	};

	static WTSOrderInfo* makeF2OrderInfo(WTSContractInfo* cInfo, uint32_t localid, WTSOrderState st, bool isErr, double totalQty, double volTraded)
	{
		WTSOrderInfo* ord = WTSOrderInfo::create();
		ord->setCode(cInfo->getCode());
		ord->setExchange(cInfo->getExchg());
		ord->setContractInfo(cInfo);
		ord->setUserTag(tagOf(localid).c_str());
		ord->setOrderID(("ORD" + std::to_string(localid)).c_str());
		ord->setEntrustID(("EID" + std::to_string(localid)).c_str());
		ord->setDirection(WDT_LONG);
		ord->setOffsetType(WOT_OPEN);
		ord->setOrderFlag(WOF_NOR);
		ord->setVolume(totalQty);
		ord->setVolTraded(volTraded);
		ord->setVolLeft(totalQty - volTraded);
		ord->setPrice(4000.0);
		ord->setOrderState(st);
		ord->setError(isErr);
		ord->setStateMsg("f2-test");
		return ord;
	}

	struct F2FakeStra : public UftStrategy
	{
		int trade_calls = 0;
		double trade_vol_sum = 0.0;
		int entrust_false_calls = 0;
		int order_calls = 0;
		int ready_calls = 0;
		uint32_t last_trade_lid = 0;

		F2FakeStra() : UftStrategy("f2fake") {}
		const char* getName() override { return "F2FakeStra"; }
		const char* getFactName() override { return "F2FakeFact"; }

		void on_init(IUftStraCtx* ctx) override { (void)ctx; }
		void on_trade(IUftStraCtx* ctx, uint32_t localid, const char* stdCode, bool isLong, uint32_t offset, double vol, double price) override
		{
			(void)ctx; (void)stdCode; (void)isLong; (void)offset; (void)price;
			trade_calls++;
			trade_vol_sum += vol;
			last_trade_lid = localid;
		}
		void on_order(IUftStraCtx* ctx, uint32_t localid, const char* stdCode, bool isLong, uint32_t offset, double totalQty, double leftQty, double price, bool isCanceled) override
		{
			(void)ctx; (void)localid; (void)stdCode; (void)isLong; (void)offset; (void)totalQty; (void)leftQty; (void)price; (void)isCanceled;
			order_calls++;
		}
		void on_entrust(uint32_t localid, bool bSuccess, const char* message) override
		{
			(void)localid; (void)message;
			if (!bSuccess) entrust_false_calls++;
		}
		void on_channel_ready(IUftStraCtx* ctx) override { (void)ctx; ready_calls++; }
	};

	struct F2CtxRig
	{
		WTSCommodityInfo* comm = nullptr;
		WTSContractInfo* contract = nullptr;
		MockBaseDataMgr* bd = nullptr;
		F2MockApi* api = nullptr;
		TraderAdapter adapter;
		std::unique_ptr<WtUftEngine> engineA;
		std::unique_ptr<WtUftEngine> engineB;
		F2FakeStra straA;
		F2FakeStra straB;
		std::unique_ptr<UftStraContext> ctxA;
		std::unique_ptr<UftStraContext> ctxB;
		std::string tagA;
		std::string tagB;

		F2CtxRig()
		{
			comm = WTSCommodityInfo::create(PID, PID, EXCHG, "SD0930", "TPL");
			comm->setCategory(CC_Future);
			comm->setTradingMode(TM_Both);
			comm->setVolScale(1);
			comm->setPriceTick(0.2);
			contract = WTSContractInfo::create(CODE, CODE, EXCHG, PID);
			contract->setCommInfo(comm);

			bd = new MockBaseDataMgr(contract);
			api = new F2MockApi();
			EXPECT_TRUE(adapter.initExt(CHANNEL_ID, api, bd, nullptr));
			adapter.run();

			static uint32_t s_ctx_seq = 1;
			tagA = "f2ctxA_" + std::to_string(getpid()) + "_" + std::to_string(s_ctx_seq++);
			tagB = "f2ctxB_" + std::to_string(getpid()) + "_" + std::to_string(s_ctx_seq++);

			engineA.reset(new WtUftEngine());
			engineB.reset(new WtUftEngine());
			engineA->init(nullptr, bd, nullptr, nullptr);
			engineB->init(nullptr, bd, nullptr, nullptr);
		}

		~F2CtxRig()
		{
			ctxA.reset();
			ctxB.reset();
			engineA.reset();
			engineB.reset();
			adapter.release();
			delete api;
			delete bd;
			if (contract) { contract->release(); contract = nullptr; } // 测试夹具配对释放 create 对象 (setCommInfo 不 retain)
			if (comm) { comm->release(); comm = nullptr; }
		}

		void makeContexts()
		{
			ctxA.reset(new UftStraContext(engineA.get(), tagA.c_str()));
			ctxB.reset(new UftStraContext(engineB.get(), tagB.c_str()));
			ctxA->set_strategy(&straA);
			ctxB->set_strategy(&straB);
			ctxA->setTrader(&adapter);
			ctxB->setTrader(&adapter);
			adapter.addSink(ctxA.get());
			adapter.addSink(ctxB.get());
			ctxA->on_channel_ready(20261224);
			ctxB->on_channel_ready(20261224);
		}

		void pushTradeToAdapter(uint32_t localid, double vol, double price, ITraderSpi* spi)
		{
			WTSTradeInfo* trd = WTSTradeInfo::create(CODE, EXCHG);
			trd->setContractInfo(contract);
			trd->setDirection(WDT_LONG);
			trd->setOffsetType(WOT_OPEN);
			trd->setUserTag(tagOf(localid).c_str());
			trd->setVolume(vol);
			trd->setPrice(price);
			trd->setTradeDate(20261224);
			trd->setTradeID(("T" + std::to_string(localid) + "_" + std::to_string((int)(vol * 100)) + "_" + std::to_string(s_trd_seq++)).c_str());
			spi->onPushTrade(trd);
			trd->release();
		}
		static int s_trd_seq;
	};
	int F2CtxRig::s_trd_seq = 1;
}

TEST(F2UftAdapterContract, RejectOnceOrderGuaranteedAndNoDoubleUndoneDeduction)
{
	WTSCommodityInfo* comm = WTSCommodityInfo::create(PID, PID, EXCHG, "SD0930", "TPL");
	comm->setCategory(CC_Future); comm->setTradingMode(TM_Both); comm->setVolScale(1);
	WTSContractInfo* cInfo = WTSContractInfo::create(CODE, CODE, EXCHG, PID);
	cInfo->setCommInfo(comm);
	MockBaseDataMgr bd(cInfo);
	F2MockApi api;
	F2SeqSink sink;
	TraderAdapter adapter;
	ASSERT_TRUE(adapter.initExt(CHANNEL_ID, &api, &bd, nullptr));
	adapter.addSink(&sink);
	ASSERT_TRUE(adapter.run());
	adapter.onLoginResult(true, "ok", 20261224);
	adapter.onRspPosition(nullptr);
	adapter.onRspOrders(nullptr);
	adapter.onRspTrades(nullptr);
	adapter.onRspAccount(nullptr);

	std::string fullCode = EXPECTED_STDCODE;
	api.on_insert = [](WTSEntrust* e, ITraderSpi* spi) -> int { (void)e; (void)spi; return 0; };

	// 1) Esunny 顺序: onRspEntrust 先, onPushOrder(isError) 后, 并重复推两次
	uint32_t lid1 = adapter.openLong(fullCode.c_str(), 4000.0, 10.0, 0);
	ASSERT_NE(UINT_MAX, lid1);
	ASSERT_GT(lid1, 0u);
	EXPECT_DOUBLE_EQ(10.0, adapter.getUndoneQty(fullCode.c_str()));

	WTSEntrust* ent1 = WTSEntrust::create(CODE, 10.0, 4000.0, EXCHG);
	ent1->setOffsetType(WOT_OPEN);
	ent1->setUserTag(tagOf(lid1).c_str());
	WTSError* err1 = WTSError::create(WEC_ORDERINSERT, "insert rejected");
	adapter.onRspEntrust(ent1, err1);
	WTSOrderInfo* ord1 = makeF2OrderInfo(cInfo, lid1, WOS_Canceled, true, 10.0, 0.0);
	adapter.onPushOrder(ord1);
	adapter.onRspEntrust(ent1, err1);
	adapter.onPushOrder(ord1);

	int false_cnt1 = 0, order_cnt1 = 0, first_e_idx = -1, first_o_idx = -1;
	for (size_t i = 0; i < sink.evs.size(); ++i) {
		if (sink.evs[i] == "E:0:" + std::to_string(lid1)) { if (first_e_idx < 0) first_e_idx = (int)i; ++false_cnt1; }
		if (sink.evs[i] == "O:1:" + std::to_string(lid1)) { if (first_o_idx < 0) first_o_idx = (int)i; ++order_cnt1; }
	}
	EXPECT_EQ(1, false_cnt1);
	EXPECT_GE(order_cnt1, 1);
	EXPECT_EQ(0, first_e_idx);
	EXPECT_LT(first_e_idx, first_o_idx);
	EXPECT_DOUBLE_EQ(0.0, adapter.getUndoneQty(fullCode.c_str()));

	// 2) 乱序: onPushOrder(isError WOS_Canceled) 比 onRspEntrust 先到, 仍须 false 在前恰好一次
	sink.evs.clear();
	uint32_t lid2 = adapter.openLong(fullCode.c_str(), 4001.0, 5.0, 0);
	ASSERT_NE(UINT_MAX, lid2);
	EXPECT_DOUBLE_EQ(5.0, adapter.getUndoneQty(fullCode.c_str()));
	WTSOrderInfo* ord2 = makeF2OrderInfo(cInfo, lid2, WOS_Canceled, true, 5.0, 0.0);
	adapter.onPushOrder(ord2);
	WTSEntrust* ent2 = WTSEntrust::create(CODE, 5.0, 4001.0, EXCHG);
	ent2->setOffsetType(WOT_OPEN);
	ent2->setUserTag(tagOf(lid2).c_str());
	adapter.onRspEntrust(ent2, err1);

	ASSERT_EQ(2u, sink.evs.size());
	EXPECT_EQ("E:0:" + std::to_string(lid2), sink.evs[0]);
	EXPECT_EQ("O:1:" + std::to_string(lid2), sink.evs[1]);
	EXPECT_DOUBLE_EQ(0.0, adapter.getUndoneQty(fullCode.c_str()));

	// 3) 同合约两笔在途单, 拒掉一笔后另一笔 undone 保留且不被伪去重误判
	sink.evs.clear();
	uint32_t lidA = adapter.openLong(fullCode.c_str(), 4000.0, 3.0, 0);
	uint32_t lidB = adapter.openLong(fullCode.c_str(), 4000.0, 7.0, 0);
	(void)lidB;
	EXPECT_DOUBLE_EQ(10.0, adapter.getUndoneQty(fullCode.c_str()));
	WTSEntrust* entA = WTSEntrust::create(CODE, 3.0, 4000.0, EXCHG);
	entA->setOffsetType(WOT_OPEN);
	entA->setUserTag(tagOf(lidA).c_str());
	adapter.onRspEntrust(entA, err1);
	adapter.onRspEntrust(entA, err1);
	EXPECT_DOUBLE_EQ(7.0, adapter.getUndoneQty(fullCode.c_str()));
	ASSERT_EQ(1u, sink.evs.size());
	EXPECT_EQ("E:0:" + std::to_string(lidA), sink.evs[0]);

	err1->release();
	ent1->release();
	ent2->release();
	entA->release();
	ord1->release();
	ord2->release();
	adapter.release();
	comm->release();
	cInfo->release();
}

TEST(F2UftAdapterContract, SyncInsertFailureRollsBackAndNoGhostUintMax)
{
	WTSCommodityInfo* comm = WTSCommodityInfo::create(PID, PID, EXCHG, "SD0930", "TPL");
	comm->setCategory(CC_Future); comm->setTradingMode(TM_Both); comm->setVolScale(1);
	WTSContractInfo* cInfo = WTSContractInfo::create(CODE, CODE, EXCHG, PID);
	cInfo->setCommInfo(comm);
	MockBaseDataMgr bd(cInfo);
	F2MockApi api;
	F2SeqSink sink;
	ActionPolicyMgr policyMgr;
	std::string policy_file = "/tmp/opencode/f2_test_policy_" + std::to_string(getpid()) + ".yaml";
	{
		std::ofstream pf(policy_file);
		pf << "default:\n  order:\n    - action: open\n    - action: close\n";
	}
	ASSERT_TRUE(policyMgr.init(policy_file.c_str()));
	std::remove(policy_file.c_str());
	TraderAdapter adapter;
	ASSERT_TRUE(adapter.initExt(CHANNEL_ID, &api, &bd, &policyMgr));
	adapter.addSink(&sink);
	ASSERT_TRUE(adapter.run());

	api.on_insert = [](WTSEntrust* e, ITraderSpi* spi) -> int { (void)e; (void)spi; return -2; };

	std::string fullCode = EXPECTED_STDCODE;
	uint32_t lid = adapter.openLong(fullCode.c_str(), 4000.0, 10.0, 0);
	EXPECT_EQ(UINT_MAX, lid);
	EXPECT_DOUBLE_EQ(0.0, adapter.getUndoneQty(fullCode.c_str()));

	OrderIDs ids = adapter.buy(fullCode.c_str(), 4000.0, 5.0, 0, false, nullptr);
	for (uint32_t id : ids)
		EXPECT_NE(UINT_MAX, id);
	EXPECT_TRUE(ids.empty());
	EXPECT_DOUBLE_EQ(0.0, adapter.getUndoneQty(fullCode.c_str()));

	OrderIDs ids_bare = adapter.buy("NO_SUCH_BARE_CODE", 4000.0, 1.0, 0, false, nullptr);
	EXPECT_TRUE(ids_bare.empty());

	// _policy_mgr 为空时 buy/sell 也不崩且不乱发单
	TraderAdapter adapter_no_policy;
	ASSERT_TRUE(adapter_no_policy.initExt("f2nopol", &api, &bd, nullptr));
	EXPECT_TRUE(adapter_no_policy.buy(fullCode.c_str(), 4000.0, 5.0, 0, false, nullptr).empty());
	adapter_no_policy.release();

	adapter.release();
	comm->release();
	cInfo->release();
}

TEST(F2UftAdapterContract, SyncRejectInsideOrderInsertKeepsLedgerConsistent)
{
	WTSCommodityInfo* comm = WTSCommodityInfo::create(PID, PID, EXCHG, "SD0930", "TPL");
	comm->setCategory(CC_Future); comm->setTradingMode(TM_Both); comm->setVolScale(1);
	WTSContractInfo* cInfo = WTSContractInfo::create(CODE, CODE, EXCHG, PID);
	cInfo->setCommInfo(comm);
	MockBaseDataMgr bd(cInfo);
	F2MockApi api;
	F2SeqSink sink;
	TraderAdapter adapter;
	ASSERT_TRUE(adapter.initExt(CHANNEL_ID, &api, &bd, nullptr));
	adapter.addSink(&sink);
	ASSERT_TRUE(adapter.run());

	// 在 orderInsert 内部同步先推成交 2 手再推拒单/撤单: 验证 ① markKnownLocalId 前置后同步成交不被当 ORPHAN 漏掉 ② undone 扣账精确
	api.on_insert = [&](WTSEntrust* e, ITraderSpi* spi) -> int {
		const char* tag = e->getUserTag();
		const char* dot = strrchr(tag, '.');
		uint32_t lid = (uint32_t)strtoul(dot + 1, nullptr, 10);
		// 先发 3 手成交 (同步在 orderInsert 内!)
		WTSTradeInfo* trd = WTSTradeInfo::create(CODE, EXCHG);
		trd->setContractInfo(cInfo);
		trd->setDirection(WDT_LONG);
		trd->setOffsetType(WOT_OPEN);
		trd->setUserTag(tag);
		trd->setVolume(3.0);
		trd->setPrice(4000.0);
		trd->setTradeDate(20261224);
		trd->setTradeID(("SYNCT_" + std::to_string(lid)).c_str());
		spi->onPushTrade(trd);
		trd->release();

		// 再推剩余 5 手的拒单错误应答
		WTSEntrust* copy_e = WTSEntrust::create(CODE, e->getVolume(), e->getPrice(), EXCHG);
		copy_e->setUserTag(tag);
		copy_e->setOffsetType(WOT_OPEN);
		WTSError* err = WTSError::create(WEC_ORDERINSERT, "sync partial reject");
		spi->onRspEntrust(copy_e, err);
		err->release();
		WTSOrderInfo* ord = makeF2OrderInfo(cInfo, lid, WOS_Canceled, true, e->getVolume(), 3.0);
		spi->onPushOrder(ord);
		ord->release();
		copy_e->release();
		return 0;
	};

	std::string fullCode = EXPECTED_STDCODE;
	uint32_t lid = adapter.openLong(fullCode.c_str(), 4000.0, 8.0, 0);
	ASSERT_NE(UINT_MAX, lid);
	EXPECT_DOUBLE_EQ(0.0, adapter.getUndoneQty(fullCode.c_str()));
	// on_entrust(false) 恰好 1 次且位于该单第一条伴生撤之前; 且成交事件已在回调前触发 (顺序 T -> E:0 -> O:1)
	int t_idx = -1, e_idx = -1, o_idx = -1, e_cnt = 0;
	for (size_t i = 0; i < sink.evs.size(); ++i) {
		if (sink.evs[i].rfind("T:", 0) == 0) t_idx = (int)i;
		if (sink.evs[i] == "E:0:" + std::to_string(lid)) { if (e_idx < 0) e_idx = (int)i; ++e_cnt; }
		if (sink.evs[i] == "O:1:" + std::to_string(lid) && o_idx < 0) o_idx = (int)i;
	}
	EXPECT_EQ(1, e_cnt);
	EXPECT_GE(t_idx, 0);
	EXPECT_GT(e_idx, t_idx);
	EXPECT_GT(o_idx, e_idx);

	adapter.release();
	comm->release();
	cInfo->release();
}

TEST(F2UftContextContract, PreRegisterCallbacksReplayedWithPositionsAndStrategyIsolation)
{
	F2CtxRig rig;
	rig.makeContexts();
	EXPECT_DOUBLE_EQ(0.0, rig.ctxA->stra_get_local_position(EXPECTED_STDCODE));

	rig.api->on_insert = [&](WTSEntrust* e, ITraderSpi* spi) -> int {
		const char* tag = e->getUserTag();
		const char* dot = strrchr(tag, '.');
		uint32_t lid = (uint32_t)strtoul(dot + 1, nullptr, 10);
		rig.pushTradeToAdapter(lid, 5.0, 4000.0, spi);
		return 0;
	};

	uint32_t lidA = rig.ctxA->stra_enter_long(EXPECTED_STDCODE, 4000.0, 5.0, 0);
	ASSERT_GT(lidA, 0u);
	EXPECT_EQ(lidA, rig.straA.last_trade_lid);
	EXPECT_EQ(1, rig.straA.trade_calls);
	EXPECT_DOUBLE_EQ(5.0, rig.straA.trade_vol_sum);
	EXPECT_DOUBLE_EQ(5.0, rig.ctxA->stra_get_local_position(EXPECTED_STDCODE));

	EXPECT_EQ(0, rig.straB.trade_calls);
	EXPECT_DOUBLE_EQ(0.0, rig.ctxB->stra_get_local_position(EXPECTED_STDCODE));

	rig.api->on_insert = [&](WTSEntrust* e, ITraderSpi* spi) -> int {
		const char* tag = e->getUserTag();
		WTSEntrust* ce = WTSEntrust::create(CODE, e->getVolume(), e->getPrice(), EXCHG);
		ce->setUserTag(tag);
		ce->setOffsetType(WOT_OPEN);
		WTSError* err = WTSError::create(WEC_ORDERINSERT, "async reject before register");
		spi->onRspEntrust(ce, err);
		err->release();
		ce->release();
		return 0;
	};

	uint32_t lid2 = rig.ctxA->stra_enter_long(EXPECTED_STDCODE, 4000.0, 2.0, 0);
	EXPECT_GT(lid2, 0u);
	EXPECT_EQ(1, rig.straA.entrust_false_calls);
	EXPECT_EQ(0, rig.straB.entrust_false_calls);
}

TEST(F2UftContextContract, StrangerEventsNeverLeakAndCrossDayReconnectKeepsPositionsInPlace)
{
	F2CtxRig rig;
	rig.makeContexts();

	rig.pushTradeToAdapter(987654321u, 3.0, 4000.0, &rig.adapter);
	EXPECT_EQ(0, rig.straA.trade_calls);
	EXPECT_EQ(0, rig.straB.trade_calls);

	rig.api->on_insert = [](WTSEntrust* e, ITraderSpi* spi) -> int { (void)e; (void)spi; return 0; };
	uint32_t lid = rig.ctxA->stra_enter_long(EXPECTED_STDCODE, 4000.0, 6.0, 0);
	ASSERT_GT(lid, 0u);
	rig.pushTradeToAdapter(lid, 6.0, 4001.0, &rig.adapter);
	EXPECT_DOUBLE_EQ(6.0, rig.ctxA->stra_get_local_position(EXPECTED_STDCODE));

	rig.ctxA->on_channel_ready(20261225);
	EXPECT_DOUBLE_EQ(6.0, rig.ctxA->stra_get_local_position(EXPECTED_STDCODE));
	rig.ctxA->on_channel_ready(20261226);
	EXPECT_DOUBLE_EQ(6.0, rig.ctxA->stra_get_local_position(EXPECTED_STDCODE));
}


// ============================================================================
// 全面复核新增回归测试: 拒单并发严格先序/恰好一次/幂等台账先扣/重入安全、ret<0 交叉象限、
// usertag 严格解析与超长 id 闭环、isError 非 Canceled 终态、并发 release 完成屏障
// ============================================================================
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>

namespace
{
	struct RevSeqSink : public ITrdNotifySink
	{
		std::mutex m;
		std::vector<std::string> evs; // "E"=on_entrust(false), "O"=on_order(isCanceled=true), "o"=on_order(isCanceled=false)
		uint32_t watchLid = 0;
		void on_trade(uint32_t, const char*, bool, uint32_t, double, double) override {}
		void on_order(uint32_t lid, const char*, bool, uint32_t, double, double, double, bool isCanceled = false) override
		{
			(void)watchLid;
			std::lock_guard<std::mutex> lk(m);
			evs.push_back(isCanceled ? "O" : "o");
		}
		void on_entrust(uint32_t, const char*, bool ok, const char*) override
		{
			if (!ok)
			{
				std::lock_guard<std::mutex> lk(m);
				evs.push_back("E");
			}
		}
		void on_channel_ready(uint32_t) override {}
		void on_channel_lost() override {}
	};

	void assertEntrustBeforeOrderOnce(RevSeqSink& s, uint32_t /*lid*/)
	{
		std::lock_guard<std::mutex> lk(s.m);
		int eCnt = 0, oCnt = 0, firstO = -1;
		for (size_t i = 0; i < s.evs.size(); ++i)
		{
			if (s.evs[i] == "E") { ++eCnt; EXPECT_EQ(-1, firstO) << "E arrived AFTER an O at index " << i; }
			else if (s.evs[i] == "O" && firstO < 0) firstO = (int)i;
		}
		oCnt = 0;
		for (auto& x : s.evs) if (x == "O" || x == "o") ++oCnt;
		EXPECT_EQ(1, eCnt) << "on_entrust(false) must be emitted exactly once";
		EXPECT_GE(oCnt, 1) << "companion on_order should be emitted";
	}
}

TEST(ReviewTraderAdapter, ConcurrentRejectStrictOrderExactlyOnceAcrossSinks)
{
	WTSCommodityInfo* comm = WTSCommodityInfo::create(PID, PID, EXCHG, "SD0930", "TPL");
	comm->setCategory(CC_Future); comm->setTradingMode(TM_Both); comm->setVolScale(1);
	WTSContractInfo* cInfo = WTSContractInfo::create(CODE, CODE, EXCHG, PID);
	cInfo->setCommInfo(comm);
	MockBaseDataMgr bd(cInfo);
	std::string fullCode = EXPECTED_STDCODE;

	// 200 轮并发交错压测: onRspEntrust 与两路 onPushOrder 并发到达
	for (int round = 0; round < 200; ++round)
	{
		F2MockApi api;
		TraderAdapter adapter;
		ASSERT_TRUE(adapter.initExt(CHANNEL_ID, &api, &bd, nullptr));
		RevSeqSink s1, s2;
		adapter.addSink(&s1);
		adapter.addSink(&s2);
		ASSERT_TRUE(adapter.run());
		api.on_insert = [](WTSEntrust*, ITraderSpi*) -> int { return 0; };

		uint32_t lid = adapter.openLong(fullCode.c_str(), 4000.0, 10.0, 0);
		ASSERT_GT(lid, 0u);

		WTSEntrust* ent = WTSEntrust::create(CODE, 10.0, 4000.0, EXCHG);
		ent->setOffsetType(WOT_OPEN);
		ent->setUserTag(tagOf(lid).c_str());
		WTSError* err = WTSError::create(WEC_ORDERINSERT, "concurrent reject {}");
		WTSOrderInfo* ord = makeF2OrderInfo(cInfo, lid, WOS_Canceled, true, 10.0, 0.0);

		std::thread t1([&]() { adapter.onRspEntrust(ent, err); });
		std::thread t2([&]() { adapter.onPushOrder(ord); });
		std::thread t3([&]() { adapter.onRspEntrust(ent, err); });
		std::thread t4([&]() { adapter.onPushOrder(ord); });
		t1.join(); t2.join(); t3.join(); t4.join();

		assertEntrustBeforeOrderOnce(s1, lid);
		assertEntrustBeforeOrderOnce(s2, lid);
		EXPECT_DOUBLE_EQ(0.0, adapter.getUndoneQty(fullCode.c_str()));

		err->release();
		ent->release();
		ord->release();
		adapter.release();
	}

	// Volume=0 拒单骨架先扣 0, 真实量 onRspEntrust 后到必须补足扣清 (原 once 闸门在扣减之前导致 undone 残留 10)
	{
		F2MockApi api;
		TraderAdapter adapter;
		ASSERT_TRUE(adapter.initExt(CHANNEL_ID, &api, &bd, nullptr));
		RevSeqSink s1;
		adapter.addSink(&s1);
		ASSERT_TRUE(adapter.run());
		api.on_insert = [](WTSEntrust*, ITraderSpi*) -> int { return 0; };
		uint32_t lid = adapter.openLong(fullCode.c_str(), 4000.0, 10.0, 0);
		WTSOrderInfo* skeleton = makeF2OrderInfo(cInfo, lid, WOS_Canceled, true, 0.0, 0.0); // Volume=0 骨架
		adapter.onPushOrder(skeleton);
		EXPECT_DOUBLE_EQ(10.0, adapter.getUndoneQty(fullCode.c_str())) << "skeleton Volume=0 should deduct 0";

		WTSEntrust* realEnt = WTSEntrust::create(CODE, 10.0, 4000.0, EXCHG);
		realEnt->setOffsetType(WOT_OPEN);
		realEnt->setUserTag(tagOf(lid).c_str());
		WTSError* err = WTSError::create(WEC_ORDERINSERT, "real reject");
		adapter.onRspEntrust(realEnt, err);
		adapter.onRspEntrust(realEnt, err); // 重复拒单不重复发 E
		EXPECT_DOUBLE_EQ(0.0, adapter.getUndoneQty(fullCode.c_str())) << "subsequent real onRspEntrust must top-up deduct ledger";
		assertEntrustBeforeOrderOnce(s1, lid);
		err->release(); realEnt->release(); skeleton->release();
		adapter.release();
	}

	comm->release();
	cInfo->release();
}

namespace
{
	struct ReentrantSink : public ITrdNotifySink
	{
		TraderAdapter* adapter = nullptr;
		WTSOrderInfo* pushBack = nullptr;
		std::vector<std::string> evs;
		bool pushed = false;

		void on_trade(uint32_t, const char*, bool, uint32_t, double, double) override {}
		void on_order(uint32_t, const char*, bool, uint32_t, double, double, double, bool isCanceled = false) override
		{
			if (isCanceled) evs.push_back("O");
		}
		void on_entrust(uint32_t, const char*, bool ok, const char*) override
		{
			if (ok) return;
			evs.push_back("E");
			if (!pushed && adapter && pushBack)
			{
				pushed = true;
				adapter->onPushOrder(pushBack); // 同线程在 on_entrust 回调栈内重入推送伴生撤!
			}
		}
		void on_channel_ready(uint32_t) override {}
		void on_channel_lost() override {}
	};
}

TEST(ReviewTraderAdapter, ReentrantOnEntrustDoesNotDeadlockAndKeepsOrder)
{
	WTSCommodityInfo* comm = WTSCommodityInfo::create(PID, PID, EXCHG, "SD0930", "TPL");
	comm->setCategory(CC_Future); comm->setTradingMode(TM_Both); comm->setVolScale(1);
	WTSContractInfo* cInfo = WTSContractInfo::create(CODE, CODE, EXCHG, PID);
	cInfo->setCommInfo(comm);
	MockBaseDataMgr bd(cInfo);
	F2MockApi api;
	TraderAdapter adapter;
	ASSERT_TRUE(adapter.initExt(CHANNEL_ID, &api, &bd, nullptr));
	api.on_insert = [](WTSEntrust*, ITraderSpi*) -> int { return 0; };

	ReentrantSink rs;
	rs.adapter = &adapter;
	adapter.addSink(&rs);
	ASSERT_TRUE(adapter.run());

	uint32_t lid = adapter.openLong(EXPECTED_STDCODE, 4000.0, 6.0, 0);
	rs.pushBack = makeF2OrderInfo(cInfo, lid, WOS_Canceled, true, 6.0, 0.0);
	adapter.onPushOrder(rs.pushBack);

	// 若实现持锁跨回调或用 condvar 等已发状态, 这里必自死锁挂死 (外部 timeout 兜底); 正常应得到严格 ["E", "O"]
	// E 恰好 1 次在最前; onPushOrder 共被调用 2 次 (外层 + 回调内重入), 按原契约每次转发 1 次伴生 O 共 2 个 O 均排在 E 后
	ASSERT_EQ(3u, rs.evs.size());
	EXPECT_EQ("E", rs.evs[0]);
	EXPECT_EQ("O", rs.evs[1]);
	EXPECT_EQ("O", rs.evs[2]);
	EXPECT_DOUBLE_EQ(0.0, adapter.getUndoneQty(EXPECTED_STDCODE));

	rs.pushBack->release();
	adapter.release();
	comm->release();
	cInfo->release();
}

TEST(ReviewTraderAdapter, IsErrorNonCanceledStateTerminatesAndClearsLedger)
{
	WTSCommodityInfo* comm = WTSCommodityInfo::create(PID, PID, EXCHG, "SD0930", "TPL");
	comm->setCategory(CC_Future); comm->setTradingMode(TM_Both); comm->setVolScale(1);
	WTSContractInfo* cInfo = WTSContractInfo::create(CODE, CODE, EXCHG, PID);
	cInfo->setCommInfo(comm);
	MockBaseDataMgr bd(cInfo);
	F2MockApi api;
	TraderAdapter adapter;
	ASSERT_TRUE(adapter.initExt(CHANNEL_ID, &api, &bd, nullptr));
	RevSeqSink s;
	adapter.addSink(&s);
	ASSERT_TRUE(adapter.run());
	api.on_insert = [](WTSEntrust*, ITraderSpi*) -> int { return 0; };

	uint32_t lid = adapter.openLong(EXPECTED_STDCODE, 4000.0, 4.0, 0);
	WTSOrderInfo* ord = makeF2OrderInfo(cInfo, lid, WOS_Submitting, true, 4.0, 0.0); // isError=true 但 state=Submitting
	adapter.onPushOrder(ord);

	// 应收到 1 次 E 与 1 次 isCanceled=true 的 O (不允许 isCanceled=false 的 "o" 假挂单推送)
	ASSERT_EQ(2u, s.evs.size());
	EXPECT_EQ("E", s.evs[0]);
	EXPECT_EQ("O", s.evs[1]);
	EXPECT_DOUBLE_EQ(0.0, adapter.getUndoneQty(EXPECTED_STDCODE));

	ord->release();
	adapter.release();
	comm->release();
	cInfo->release();
}

TEST(ReviewTraderAdapter, StrictUserTagParseAndLongChannelIdRoundTrip)
{
	WTSCommodityInfo* comm = WTSCommodityInfo::create(PID, PID, EXCHG, "SD0930", "TPL");
	comm->setCategory(CC_Future); comm->setTradingMode(TM_Both); comm->setVolScale(1);
	WTSContractInfo* cInfo = WTSContractInfo::create(CODE, CODE, EXCHG, PID);
	cInfo->setCommInfo(comm);
	MockBaseDataMgr bd(cInfo);
	F2MockApi api;

	// A) 畸形数字后缀一律不冒名认领 localid
	{
		TraderAdapter adapter;
		ASSERT_TRUE(adapter.initExt("StrictCh", &api, &bd, nullptr));
		RevSeqSink s;
		adapter.addSink(&s);
		ASSERT_TRUE(adapter.run());
		api.on_insert = [](WTSEntrust*, ITraderSpi*) -> int { return 0; };
		uint32_t lid = adapter.openLong(EXPECTED_STDCODE, 4000.0, 5.0, 0);

		std::string base = "wtp.StrictCh." + std::to_string(lid);
		const char* suffixes[] = { "abc", " 123", "+123", "-1", "-18446744073709551615", "123.4", " " };
		std::vector<std::string> badTags;
		badTags.push_back(base + "abc");
		badTags.push_back(base + " ");
		badTags.push_back("wtp.StrictCh. 123");
		badTags.push_back("wtp.StrictCh.+123");
		badTags.push_back("wtp.StrictCh.-18446744073709551615"); // strtoul 取模本会得到 1
		badTags.push_back("wtp.StrictCh.4294967297");           // 截断 uint32 回绕成 1
		badTags.push_back("wtp.strictch." + std::to_string(lid)); // 大小写不一致不得互抢

		for (auto& t : badTags)
		{
			WTSOrderInfo* o = makeF2OrderInfo(cInfo, lid, WOS_Canceled, false, 5.0, 0.0);
			o->setUserTag(t.c_str());
			adapter.onPushOrder(o);
			o->release();
		}
		// 全部应被 parseLocalIdFromTag 拒绝 -> 不应有任何 on_order 回调且原预留 undone=5 不变
		EXPECT_TRUE(s.evs.empty()) << "malformed/case-mismatched usertags must not be claimed";
		EXPECT_DOUBLE_EQ(5.0, adapter.getUndoneQty(EXPECTED_STDCODE));
		(void)base; (void)suffixes; (void)lid;
		adapter.release();
	}

	// B) 超长 channel id (>=47 字符): usertag 生成与解析使用同一成员前缀闭环, 推送 onPushOrder 正常认领
	{
		const std::string longId(60, 'L');
		TraderAdapter adapter;
		ASSERT_TRUE(adapter.initExt(longId.c_str(), &api, &bd, nullptr));
		RevSeqSink s;
		adapter.addSink(&s);
		ASSERT_TRUE(adapter.run());
		api.on_insert = [](WTSEntrust*, ITraderSpi*) -> int { return 0; };
		uint32_t lid = adapter.openLong(EXPECTED_STDCODE, 4000.0, 7.0, 0);
		EXPECT_DOUBLE_EQ(7.0, adapter.getUndoneQty(EXPECTED_STDCODE));

		std::string pat = ("wtp." + longId).substr(0, 52);
		std::string tag = pat + "." + std::to_string(lid);
		WTSOrderInfo* o = makeF2OrderInfo(cInfo, lid, WOS_Canceled, false, 7.0, 0.0);
		o->setUserTag(tag.c_str());
		adapter.onPushOrder(o); // 正常撤单 -> 扣减 undone 并发 on_order
		EXPECT_EQ(1u, s.evs.size());
		EXPECT_EQ("O", s.evs[0]); // 非拒单正常撤单 (isCanceled=true): 直接转发 1 次 on_order(isCanceled=true)
		o->release();
		adapter.release();
	}

	comm->release();
	cInfo->release();
}

namespace
{
	struct SlowDiscApi : public F2MockApi
	{
		std::atomic<int> discCalls{0};
		std::atomic<bool> discDone{false};
		void disconnect() override
		{
			discCalls.fetch_add(1);
			std::this_thread::sleep_for(std::chrono::milliseconds(40));
			discDone.store(true, std::memory_order_release);
		}
	};
}

TEST(ReviewTraderAdapter, ConcurrentReleaseWaitsForTeardownBarrier)
{
	WTSCommodityInfo* comm = WTSCommodityInfo::create(PID, PID, EXCHG, "SD0930", "TPL");
	WTSContractInfo* cInfo = WTSContractInfo::create(CODE, CODE, EXCHG, PID);
	cInfo->setCommInfo(comm);
	MockBaseDataMgr bd(cInfo);
	SlowDiscApi api;
	TraderAdapter adapter;
	ASSERT_TRUE(adapter.initExt(CHANNEL_ID, &api, &bd, nullptr));
	ASSERT_TRUE(adapter.run());

	std::vector<std::thread> ths;
	std::atomic<int> returnedEarlyWhileNotDone{0};
	for (int i = 0; i < 8; ++i)
	{
		ths.emplace_back([&]() {
			adapter.release();
			if (!api.discDone.load(std::memory_order_acquire))
				returnedEarlyWhileNotDone.fetch_add(1);
		});
	}
	for (auto& t : ths) t.join();
	EXPECT_EQ(0, returnedEarlyWhileNotDone.load()) << "release() must not return before in-progress teardown completes";
	EXPECT_EQ(1, api.discCalls.load()) << "teardown must execute exactly once";
	adapter.release(); // 第 4 次调用幂等早退
	EXPECT_EQ(1, api.discCalls.load());

	comm->release();
	cInfo->release();
}

TEST(ReviewTraderAdapter, InsertRetNegAfterSyncCallbacksReturnsRealLocalidAndKeepsLedger)
{
	WTSCommodityInfo* comm = WTSCommodityInfo::create(PID, PID, EXCHG, "SD0930", "TPL");
	comm->setCategory(CC_Future); comm->setTradingMode(TM_Both); comm->setVolScale(1);
	WTSContractInfo* cInfo = WTSContractInfo::create(CODE, CODE, EXCHG, PID);
	cInfo->setCommInfo(comm);
	MockBaseDataMgr bd(cInfo);
	F2MockApi api;

	// A) orderInsert 内同步推拒单 on_entrust(false), 随后返回 ret=-2 -> 返回真实 localid, 经 UftStraContext registerOrder 回放让策略收到 false!

	{
		F2CtxRig rig;
		rig.makeContexts();
		// rig.api 是 F2MockApi* (成员指针)
		rig.api->on_insert = [](WTSEntrust* e, ITraderSpi* spi) -> int {
			WTSEntrust* copyE = WTSEntrust::create(CODE, e->getVolume(), e->getPrice(), EXCHG);
			copyE->setUserTag(e->getUserTag());
			copyE->setOffsetType(WOT_OPEN);
			WTSError* err = WTSError::create(WEC_ORDERINSERT, "sync reject then ret<0");
			spi->onRspEntrust(copyE, err);
			err->release();
			copyE->release();
			return -2; // 非标准网关: 已同步回调却又返回 <0
		};
		uint32_t lidA = rig.ctxA->stra_enter_long(EXPECTED_STDCODE, 4000.0, 8.0, 0); // stra_buy 走 ActionPolicy 规则 (rig 无 policy 不发单), stra_enter_long 直发并内部 registerOrder
		EXPECT_NE(UINT_MAX, lidA) << "must return real localid so ctx registerOrder replays orphan reject";
		EXPECT_NE(0u, lidA);
		EXPECT_EQ(1, rig.straA.entrust_false_calls) << "strategy must receive the on_entrust(false) that arrived inside orderInsert";
		EXPECT_EQ(0, rig.straB.entrust_false_calls) << "cross-strategy isolation preserved";
		EXPECT_DOUBLE_EQ(0.0, rig.adapter.getUndoneQty(EXPECTED_STDCODE));
	}

	// B) orderInsert 内同步成交 3 手后返回 ret=-2: 不能全量回滚剩余 5 手 undone (剩余单仍在场!), 必须返回真实 localid 且保留剩余台账
	{
		TraderAdapter adapter;
		ASSERT_TRUE(adapter.initExt(CHANNEL_ID, &api, &bd, nullptr));
		RevSeqSink s;
		adapter.addSink(&s);
		ASSERT_TRUE(adapter.run());

		uint32_t expectedLid = 0;
		api.on_insert = [&](WTSEntrust* e, ITraderSpi* spi) -> int {
			const char* dotp = strrchr(e->getUserTag(), '.'); uint32_t lid = dotp ? (uint32_t)strtoul(dotp + 1, nullptr, 10) : 0u;
			expectedLid = lid;
			WTSTradeInfo* trd = WTSTradeInfo::create(CODE, EXCHG);
			trd->setContractInfo(cInfo);
			trd->setDirection(WDT_LONG);
			trd->setOffsetType(WOT_OPEN);
			trd->setUserTag(e->getUserTag());
			trd->setVolume(3.0);
			trd->setPrice(4000.0);
			trd->setTradeDate(20261224);
			trd->setTradeID(("RETCB_" + std::to_string(lid)).c_str());
			spi->onPushTrade(trd);
			trd->release();
			return -2;
		};
		uint32_t retLid = adapter.openLong(EXPECTED_STDCODE, 4000.0, 8.0, 0);
		EXPECT_EQ(expectedLid, retLid);
		EXPECT_NE(UINT_MAX, retLid);
		EXPECT_DOUBLE_EQ(5.0, adapter.getUndoneQty(EXPECTED_STDCODE)) << "unfilled 5 lots still live -> undone must stay 5, not rolled back to 0";

		// 随后剩余 5 手撤单到达 -> 台账精确清零
		WTSOrderInfo* cancelOrd = makeF2OrderInfo(cInfo, retLid, WOS_Canceled, false, 8.0, 3.0);
		adapter.onPushOrder(cancelOrd);
		EXPECT_DOUBLE_EQ(0.0, adapter.getUndoneQty(EXPECTED_STDCODE));
		cancelOrd->release();
		adapter.release();
	}

	comm->release();
	cInfo->release();
}


namespace
{
	struct UftQuotePairMockApi : public F2MockApi
	{
		int quoteInsertCalls = 0;
		int quoteActionCalls = 0;
		int orderActionCalls = 0;
		int insertResult = 0;
		int eidSeq = 0;
		std::string bidTag, askTag, quoteEid, lastCancelEid, lastCancelCode, lastCancelExchg;
		double lastBidQty = 0.0, lastAskQty = 0.0;

		bool makeEntrustID(char* buffer, int length) override
		{
			if (!buffer || length <= 0)
				return false;
			snprintf(buffer, static_cast<size_t>(length), "QREF%06d", ++eidSeq);
			return true;
		}

		int orderAction(WTSEntrustAction* a) override
		{
			++orderActionCalls;
			return F2MockApi::orderAction(a);
		}

		int quoteInsert(WTSEntrust* b, WTSEntrust* a) override
		{
			++quoteInsertCalls;
			if (!b || !a)
				return -1;
			bidTag = b->getUserTag();
			askTag = a->getUserTag();
			quoteEid = b->getEntrustID();
			lastBidQty = b->getVolume();
			lastAskQty = a->getVolume();
			return insertResult;
		}

		int quoteAction(WTSEntrustAction* act) override
		{
			++quoteActionCalls;
			if (act) {
				lastCancelEid = act->getEntrustID();
				lastCancelCode = act->getCode();
				lastCancelExchg = act->getExchg();
			}
			return 0;
		}
	};

	struct UftQuoteSink : public ITrdNotifySink
	{
		std::vector<uint32_t> order_lids;
		void on_trade(uint32_t, const char*, bool, uint32_t, double, double) override {}
		void on_order(uint32_t localid, const char*, bool, uint32_t, double, double, double, bool) override
		{
			order_lids.push_back(localid);
		}
		void on_entrust(uint32_t, const char*, bool, const char*) override {}
		void on_channel_ready(uint32_t) override {}
		void on_channel_lost() override {}
	};

	static void pushUftQuoteLeg(TraderAdapter& adapter, WTSContractInfo* cInfo, const std::string& tag,
		WTSOrderState st, bool longDir, double qty, double traded, const char* oid)
	{
		WTSOrderInfo* o = WTSOrderInfo::create();
		o->setContractInfo(cInfo);
		o->setCode(cInfo->getCode());
		o->setExchange(cInfo->getExchg());
		o->setUserTag(tag.c_str());
		o->setOrderID(oid);
		o->setOrderFlag(WOF_QUOTE);
		o->setDirection(longDir ? WDT_LONG : WDT_SHORT);
		o->setOffsetType(WOT_OPEN);
		o->setPriceType(WPT_LIMITPRICE);
		o->setPrice(longDir ? 3990.0 : 4010.0);
		o->setVolume(qty);
		o->setVolTraded(traded);
		o->setVolLeft(qty - traded);
		o->setOrderState(st);
		adapter.onPushOrder(o);
		o->release();
	}
}

TEST(UftQuotePairContract, DistinctLegIdsAndCancelWorksAfterSiblingLegTerminal)
{
	WTSCommodityInfo* comm = WTSCommodityInfo::create(PID, PID, EXCHG, "SD0930", "TPL");
	comm->setCategory(CC_Future); comm->setTradingMode(TM_Both); comm->setVolScale(1);
	WTSContractInfo* cInfo = WTSContractInfo::create(CODE, CODE, EXCHG, PID);
	cInfo->setCommInfo(comm);
	MockBaseDataMgr bd(cInfo);
	UftQuotePairMockApi api;
	UftQuoteSink sink;
	TraderAdapter adapter;
	ASSERT_TRUE(adapter.initExt(CHANNEL_ID, &api, &bd, nullptr));
	adapter.addSink(&sink);
	ASSERT_TRUE(adapter.run());
	adapter.onLoginResult(true, "ok", 20261224);
	adapter.onRspPosition(nullptr);
	adapter.onRspOrders(nullptr);
	adapter.onRspTrades(nullptr);
	adapter.onRspAccount(nullptr);

	const std::pair<uint32_t, uint32_t> ids = adapter.quote(EXPECTED_STDCODE, 3990.0, 5.0, 4010.0, 5.0);
	ASSERT_GT(ids.first, 0u);
	ASSERT_GT(ids.second, 0u);
	EXPECT_NE(ids.first, ids.second) << "买卖腿必须分配两个不同 localid";
	EXPECT_NE(api.bidTag, api.askTag) << "买卖腿必须有各自不同的 UserTag (供回报 parseLocalIdFromTag 区分)";
	EXPECT_FALSE(api.quoteEid.empty());
	EXPECT_DOUBLE_EQ(10.0, adapter.getUndoneQty(EXPECTED_STDCODE)) << "双腿各 5 手分别预留 -> 合计未完成 10 手";

	pushUftQuoteLeg(adapter, cInfo, api.bidTag, WOS_NotTraded_Queuing, true, 5.0, 0.0, "Q100#B");
	pushUftQuoteLeg(adapter, cInfo, api.askTag, WOS_NotTraded_Queuing, false, 5.0, 0.0, "Q100#S");
	ASSERT_EQ(sink.order_lids.size(), 2u);
	EXPECT_EQ(sink.order_lids[0], ids.first);
	EXPECT_EQ(sink.order_lids[1], ids.second);

	// 买腿全成终态 -> 从 _orders 移除; 此时整对撤单仍须通过配对表发出 quoteAction
	pushUftQuoteLeg(adapter, cInfo, api.bidTag, WOS_AllTraded, true, 5.0, 5.0, "Q100#B");
	const int beforeQ = api.quoteActionCalls;
	EXPECT_TRUE(adapter.cancelQuote(ids.first));
	EXPECT_EQ(api.quoteActionCalls, beforeQ + 1) << "买腿终态后撤报价对必须仍能发出 quoteAction";
	EXPECT_EQ(api.lastCancelEid, api.quoteEid);
	EXPECT_EQ(api.orderActionCalls, 0);

	// 普通 cancel 落在 quote 腿 localid 上也路由到 cancelQuote (绝不走 orderAction)
	EXPECT_TRUE(adapter.cancel(ids.second));
	EXPECT_EQ(api.orderActionCalls, 0);
	EXPECT_EQ(api.quoteActionCalls, beforeQ + 2);

	// cancelAll 对同一配对只发一次整对撤单
	const int beforeAllQ = api.quoteActionCalls;
	const auto cancelled = adapter.cancelAll(EXPECTED_STDCODE);
	EXPECT_EQ(api.quoteActionCalls, beforeAllQ + 1) << "cancelAll 对一对双边 quote 只撤一次";
	EXPECT_EQ(cancelled.size(), 1u);
	EXPECT_EQ(api.orderActionCalls, 0);

	// 卖腿也终态后配对清理 -> 后续 cancelQuote 幂等 false
	pushUftQuoteLeg(adapter, cInfo, api.askTag, WOS_Canceled, false, 5.0, 0.0, "Q100#S");
	const int afterTerminalQ = api.quoteActionCalls;
	EXPECT_FALSE(adapter.cancelQuote(ids.first));
	EXPECT_EQ(api.quoteActionCalls, afterTerminalQ);
	adapter.release();
}

TEST(UftQuotePairContract, LocalInsertFailureReturnsZeroPairAndRollsBackBothLegUndone)
{
	WTSCommodityInfo* comm = WTSCommodityInfo::create(PID, PID, EXCHG, "SD0930", "TPL");
	comm->setCategory(CC_Future); comm->setTradingMode(TM_Both); comm->setVolScale(1);
	WTSContractInfo* cInfo = WTSContractInfo::create(CODE, CODE, EXCHG, PID);
	cInfo->setCommInfo(comm);
	MockBaseDataMgr bd(cInfo);
	UftQuotePairMockApi api;
	TraderAdapter adapter;
	ASSERT_TRUE(adapter.initExt(CHANNEL_ID, &api, &bd, nullptr));
	ASSERT_TRUE(adapter.run());

	api.insertResult = -1;
	const auto ids = adapter.quote(EXPECTED_STDCODE, 3990.0, 7.0, 4010.0, 7.0);
	EXPECT_EQ(ids.first, 0u);
	EXPECT_EQ(ids.second, 0u);
	EXPECT_DOUBLE_EQ(0.0, adapter.getUndoneQty(EXPECTED_STDCODE)) << "同步拒发回滚后双腿 undone 预留必须归零";

	api.insertResult = 0;
	const auto ids2 = adapter.quote(EXPECTED_STDCODE, 3990.0, 7.0, 4010.0, 7.0);
	EXPECT_NE(ids2.first, 0u);
	EXPECT_NE(ids2.first, ids2.second);
	EXPECT_DOUBLE_EQ(api.lastBidQty, api.lastAskQty);
	adapter.release();
}
