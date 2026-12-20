/*!
 * \file test_cancel_reject_contract.cpp
 * \project WonderTrader
 *
 * \brief 撤单被拒（cancel reject）契约的适配器级单测（2026-12-20）
 *
 * 覆盖 src/WtCore/TraderAdapter.cpp 的 onTraderError -> handleCancelReject 通路：
 *   - 分类只依据适配器自身订单缓存与「已见终态 localid 记忆」，柜台无关；
 *   - D2 终态集合 = {WOS_AllTraded, WOS_Canceled}，WOS_NotTraded_NotQueuing 不算终态；
 *   - 不合成终态、不做 onPushOrder 重推；
 *   - D4 不去重，重复上报必须原样重复到达下游；
 *   - usertag 必须是 "otp.{channelId}.{localid}"，长度与分隔符都要校验。
 *
 * 注意：本用例直接驱动 TraderAdapter，不经过真实柜台；网关侧（CTP/Mini/Opt/Esunny）
 * 的行为不在本用例覆盖范围内。
 *
 * initExt 会强制开启 savedata，initSaveData 会在 CWD 下写 generated/traders/{id}/
 * 的 trades.csv / orders.csv —— 这是框架既有行为，用例使用独立 channelId 隔离。
 */
#include "gtest/gtest/gtest.h"

// TraderAdapter.h 末尾的 TraderAdapterMgr 依赖 boost::noncopyable，
// WtCore 自身的 TU 靠传递包含拿到，这里显式补上。
#include <boost/noncopyable.hpp>

#include "../WtCore/TraderAdapter.h"
#include "../WtCore/ITrdNotifySink.h"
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
	const char* CHANNEL_ID = "crtest";
	const char* CODE = "IF2612";
	const char* EXCHG = "CFFEX";
	const char* PID = "IF";

	std::string tagOf(uint32_t localid)
	{
		return std::string("otp.") + CHANNEL_ID + "." + std::to_string(localid);
	}

	/*!
	 * \brief ITraderApi 全部方法都有默认实现，mock 只需覆写用到的几个。
	 */
	class MockTraderApi : public ITraderApi
	{
	public:
		virtual bool init(WTSVariant* params) override { return true; }
		virtual void release() override {}
		virtual void registerSpi(ITraderSpi* listener) override { _spi = listener; }
		virtual void connect() override {}
		virtual void disconnect() override {}
		virtual bool isConnected() override { return true; }
		virtual int queryAccount() override { return 0; }

		ITraderSpi* _spi = NULL;
	};

	/*!
	 * \brief 基础数据管理器：只按 code/exchg 精确匹配返回唯一合约，其余一律 NULL。
	 */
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

	/*!
	 * \brief 记录下游收到的回调；on_cancel_reject 是 additive 默认空实现，这里覆写。
	 */
	class RecordingSink : public ITrdNotifySink
	{
	public:
		virtual void on_trade(uint32_t localid, const char* stdCode, bool isBuy, double vol, double price) override {}

		virtual void on_order(uint32_t localid, const char* stdCode, bool isBuy, double totalQty, double leftQty, double price, bool isCanceled = false) override
		{
			++_orderPushes;
		}

		virtual void on_channel_ready() override {}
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

	private:
		std::vector<RejectRecord>	_rejects;
		int							_orderPushes = 0;
	};

	class CancelRejectContractTest : public ::testing::Test
	{
	protected:
		virtual void SetUp() override
		{
			// WTSCommodityInfo 的多数成员没有默认初始化，必须显式设置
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
			// run() 建 _stat_map 并注册 SPI；onPushOrder 依赖 _stat_map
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
		 * \brief 构造一张已带 usertag 的订单；WTSOrderInfo 的字符数组未做零初始化，必须全部显式赋值。
		 */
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
// 分类：缓存命中
//////////////////////////////////////////////////////////////////////////

// 缓存未命中且从未见过该单 -> UNKNOWN，绝不合成终态
TEST_F(CancelRejectContractTest, UnknownWhenOrderNeverSeen)
{
	fireCancelReject(tagOf(9001).c_str());

	ASSERT_EQ(1u, rejects().size());
	EXPECT_EQ(9001u, rejects()[0].localid);
	EXPECT_EQ(WCRT_UNKNOWN, rejects()[0].type);
	EXPECT_FALSE(rejects()[0].stdCode.empty());
}

// 缓存命中且非终态 -> REJECTED_LIVE（保守：本地未见终态，一律按可能仍在场）
TEST_F(CancelRejectContractTest, RejectedLiveWhenCachedOrderNotTerminal)
{
	pushOrder(1002, "O1002", WOS_NotTraded_Queuing);

	fireCancelReject(tagOf(1002).c_str());

	ASSERT_EQ(1u, rejects().size());
	EXPECT_EQ(1002u, rejects()[0].localid);
	EXPECT_EQ(WCRT_REJECTED_LIVE, rejects()[0].type);
}

// 缓存命中且已全部成交 -> ALREADY_TERMINAL
TEST_F(CancelRejectContractTest, AlreadyTerminalWhenCachedOrderAllTraded)
{
	pushOrder(1003, "O1003", WOS_AllTraded);

	fireCancelReject(tagOf(1003).c_str());

	ASSERT_EQ(1u, rejects().size());
	EXPECT_EQ(WCRT_ALREADY_TERMINAL, rejects()[0].type);
}

// 首推即已撤销：此时 _orders 尚未创建，终态单会被留在缓存里，
// 分类走「缓存命中且已终态」分支（与 AllTraded 分支互相独立，必须单独覆盖）
TEST_F(CancelRejectContractTest, AlreadyTerminalWhenCachedOrderCanceled)
{
	pushOrder(1013, "O1013", WOS_Canceled);

	fireCancelReject(tagOf(1013).c_str());

	ASSERT_EQ(1u, rejects().size());
	EXPECT_EQ(1013u, rejects()[0].localid);
	EXPECT_EQ(WCRT_ALREADY_TERMINAL, rejects()[0].type);
}

// 先活单后终态：终态单会从 _orders 移除，靠「已见终态记忆」仍判 ALREADY_TERMINAL
TEST_F(CancelRejectContractTest, AlreadyTerminalViaTerminalMemoAfterRemoval)
{
	pushOrder(1004, "O1004", WOS_NotTraded_Queuing);
	pushOrder(1004, "O1004", WOS_Canceled);

	fireCancelReject(tagOf(1004).c_str());

	ASSERT_EQ(1u, rejects().size());
	EXPECT_EQ(1004u, rejects()[0].localid);
	EXPECT_EQ(WCRT_ALREADY_TERMINAL, rejects()[0].type);
}

// D2：WOS_NotTraded_NotQueuing 不算终态，必须判 REJECTED_LIVE
TEST_F(CancelRejectContractTest, NotQueuingStateIsNotTerminal)
{
	pushOrder(1005, "O1005", WOS_NotTraded_NotQueuing);

	fireCancelReject(tagOf(1005).c_str());

	ASSERT_EQ(1u, rejects().size());
	EXPECT_EQ(WCRT_REJECTED_LIVE, rejects()[0].type);
}

//////////////////////////////////////////////////////////////////////////
// 不合成终态、不重推
//////////////////////////////////////////////////////////////////////////

// 撤单被拒不得重推订单，也不得把活单升级为终态
TEST_F(CancelRejectContractTest, NoSyntheticTerminalAndNoOrderRepush)
{
	pushOrder(1006, "O1006", WOS_NotTraded_Queuing);
	const int pushesBefore = _sink->orderPushes();

	fireCancelReject(tagOf(1006).c_str());

	EXPECT_EQ(pushesBefore, _sink->orderPushes());
	ASSERT_EQ(1u, rejects().size());
	EXPECT_EQ(WCRT_REJECTED_LIVE, rejects()[0].type);

	// 若上一次被拒被错误地记成终态，第二次就会退化成 ALREADY_TERMINAL
	fireCancelReject(tagOf(1006).c_str());
	ASSERT_EQ(2u, rejects().size());
	EXPECT_EQ(WCRT_REJECTED_LIVE, rejects()[1].type);
}

//////////////////////////////////////////////////////////////////////////
// D4：不去重，仅容忍重复
//////////////////////////////////////////////////////////////////////////

TEST_F(CancelRejectContractTest, DuplicateDeliveryIsForwardedTwice)
{
	pushOrder(1007, "O1007", WOS_NotTraded_Queuing);

	fireCancelReject(tagOf(1007).c_str());
	fireCancelReject(tagOf(1007).c_str());

	ASSERT_EQ(2u, rejects().size());
	EXPECT_EQ(WCRT_REJECTED_LIVE, rejects()[0].type);
	EXPECT_EQ(WCRT_REJECTED_LIVE, rejects()[1].type);
}

//////////////////////////////////////////////////////////////////////////
// 已见终态记忆必须有界（FIFO 淘汰）
//////////////////////////////////////////////////////////////////////////

// 容量对应 src/WtCore/TraderAdapter.cpp 的 TERMINAL_MEMO_CAPACITY（8192）。
// 改动该常量时本用例需要同步调整。
TEST_F(CancelRejectContractTest, TerminalMemoIsBoundedAndEvictsOldest)
{
	// 先放一张活单，保证 _orders 已创建；此后终态单会从 _orders 移除，
	// 分类只能依赖「已见终态记忆」。
	pushOrder(1, "O-LIVE", WOS_NotTraded_Queuing);

	const uint32_t base = 50000;
	const uint32_t capacity = 8192;
	for (uint32_t i = 0; i <= capacity; i++)
	{
		uint32_t lid = base + i;
		std::string oid = "O" + std::to_string(lid);
		pushOrder(lid, oid.c_str(), WOS_Canceled);
	}

	// 最早的 base 已被 FIFO 淘汰 -> 只能 UNKNOWN
	fireCancelReject(tagOf(base).c_str());
	// base+1 仍在记忆内 -> ALREADY_TERMINAL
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

// 其他通道的 usertag 不属于本通道，不得上报
TEST_F(CancelRejectContractTest, IgnoresForeignChannelUsertag)
{
	fireCancelReject("otp.other.1008");
	EXPECT_EQ(0u, rejects().size());
}

// usertag 恰好等于 pattern：长度校验必须挡住越界读
TEST_F(CancelRejectContractTest, IgnoresUsertagEqualToPattern)
{
	fireCancelReject("otp.crtest");
	EXPECT_EQ(0u, rejects().size());
}

// 分隔符不是 "."：不得把后面当 localid 解析
TEST_F(CancelRejectContractTest, IgnoresUsertagWithWrongSeparator)
{
	fireCancelReject("otp.crtestX1009");
	EXPECT_EQ(0u, rejects().size());
}

// localid 解析为 0：不上报
TEST_F(CancelRejectContractTest, IgnoresZeroLocalId)
{
	fireCancelReject("otp.crtest.0");
	EXPECT_EQ(0u, rejects().size());
}

//////////////////////////////////////////////////////////////////////////
// 入口守卫
//////////////////////////////////////////////////////////////////////////

// 非撤单错误码不得走契约路径
TEST_F(CancelRejectContractTest, IgnoresNonCancelErrorCode)
{
	WTSError* err = WTSError::create(WEC_ORDERINSERT, "insert rejected");
	WTSEntrustAction* act = makeAction(tagOf(1010).c_str());
	_adapter->onTraderError(err, act);
	act->release();
	err->release();

	EXPECT_EQ(0u, rejects().size());
}

// pData 为空：撤单错误但没有 action，不上报
TEST_F(CancelRejectContractTest, IgnoresNullPayload)
{
	WTSError* err = WTSError::create(WEC_ORDERCANCEL, "cancel rejected");
	_adapter->onTraderError(err, NULL);
	err->release();

	EXPECT_EQ(0u, rejects().size());
}

// err 为 NULL：既有实现会解引用 err->getMessage()，已补判空，这里做回归
TEST_F(CancelRejectContractTest, NullErrorDoesNotCrash)
{
	_adapter->onTraderError(NULL, NULL);
	EXPECT_EQ(0u, rejects().size());
}

//////////////////////////////////////////////////////////////////////////
// 合约缺失（如 Esunny 撤单应答无合约字段）
//////////////////////////////////////////////////////////////////////////

TEST_F(CancelRejectContractTest, ReportsWithEmptyStdCodeWhenContractUnknown)
{
	fireCancelReject(tagOf(1011).c_str(), "NOSUCH", "XXXX");

	ASSERT_EQ(1u, rejects().size());
	EXPECT_EQ(1011u, rejects()[0].localid);
	EXPECT_EQ(WCRT_UNKNOWN, rejects()[0].type);
	EXPECT_TRUE(rejects()[0].stdCode.empty());
}

// 撤单应答的 code/exchg 为空串（Esunny 形态）时也不丢事件
TEST_F(CancelRejectContractTest, ReportsWhenActionHasNoContractFields)
{
	fireCancelReject(tagOf(1012).c_str(), "", "");

	ASSERT_EQ(1u, rejects().size());
	EXPECT_EQ(1012u, rejects()[0].localid);
	EXPECT_TRUE(rejects()[0].stdCode.empty());
}
