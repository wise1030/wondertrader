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
