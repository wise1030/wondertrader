/*!
 * \file test_quote_gateway_decoupling.cpp
 * \project WonderTrader
 *
 * \brief TraderAdapter 柜台解耦（CTP / Esunny 原生报价）一致性单测（2026-12-21，P1）
 *
 * 同一套参数化用例分别模拟：
 *   - CtpChildFlow：CTP 子单流（子单独立 OrderSysID + 子单 OnRtnOrder 状态）
 *   - EsunnyOfferFlow：Esunny Offer 合并流（共享 Offer.OrderId + 合成双腿 WTSOrderInfo）
 * 验证：
 *   1. 报价撤单被拒统一经 onTraderError(WEC_ORDERCANCEL, action) 或旧 onRspEntrust(WEC_ORDERCANCEL)
 *      汇入 handleQuoteCancelReject，按 QuotePairRecord 分类并通知 on_cancel_reject；
 *   2. 报价腿剩余量仅由 onPushOrder 累计 VolLeft 单源更新，_undone_qty 锁外差值同步，
 *      先状态后成交 / 先成交后状态 / 重复状态 / AllTraded 后 Canceled 均不重复扣减；
 *   3. 插入拒单每腿恰好回滚并通知一次；
 *   4. quoteRfq 在未覆写 quoteInsertRfq 时失败关闭（{0,0} 且零预占），覆写时透传 rfqId + BT_FORQUOTE；
 *   5. 移除 "FORCE" 魔法字符串；onRtnRfq 拷贝载荷并按 (channelId, rfqId) 去重。
 *
 * 注意：本目标链接 WtCore（不链接 WtUftCore，避免同名 wtp::TraderAdapter ODR 冲突）。
 * initExt 强制 savedata，在 CWD 下写 generated/traders/qd_*_{ctp,esunny}/，用例以独立 channelId 隔离。
 */
#include "gtest/gtest/gtest.h"

#include <boost/noncopyable.hpp>

#include "../WtCore/TraderAdapter.h"
#include "../WtCore/ITrdNotifySink.h"
#include "../Includes/IBaseDataMgr.h"
#include "../Includes/ITraderApi.h"
#include "../Includes/WTSContractInfo.hpp"
#include "../Includes/WTSError.hpp"
#include "../Includes/WTSTradeDef.hpp"
#include "../TraderEsunny/EsunnyQuoteState.h"

#include <atomic>
#include <cstring>
#include <string>
#include <vector>

using namespace wtp;

namespace
{
	const char* CODE = "IF2612";
	const char* EXCHG = "CFFEX";
	const char* PID = "IF";

	enum class GatewayStyle
	{
		CtpChildFlow,
		EsunnyOfferFlow
	};

	std::string styleName(GatewayStyle s)
	{
		return s == GatewayStyle::CtpChildFlow ? "ctp" : "esunny";
	}

	class MockQuoteTraderApi : public ITraderApi
	{
	public:
		explicit MockQuoteTraderApi(GatewayStyle style) : _style(style) {}

		virtual bool init(WTSVariant*) override { return true; }
		virtual void release() override {}
		virtual void registerSpi(ITraderSpi* listener) override { _spi = listener; }
		virtual void connect() override {}
		virtual void disconnect() override {}
		virtual bool isConnected() override { return true; }
		virtual int queryAccount() override { return 0; }
		virtual int queryPositions() override { return 0; }
		virtual int queryOrders() override { return 0; }
		virtual int queryTrades() override { return 0; }

		virtual bool makeEntrustID(char* buffer, int length) override
		{
			if (buffer == NULL || length <= 0)
				return false;
			std::snprintf(buffer, (size_t)length, "000001#0000000001#%06u", ++_refSeq);
			return true;
		}

		virtual int quoteInsert(WTSEntrust* bidEntrust, WTSEntrust* askEntrust) override
		{
			++quoteInsertCalls;
			if (failNextInsert)
			{
				failNextInsert = false;
				return -1;
			}
			if (bidEntrust == NULL || askEntrust == NULL)
				return -1;
			_entrustID = bidEntrust->getEntrustID();
			_bidTag = bidEntrust->getUserTag();
			_askTag = askEntrust->getUserTag();
			_bidQty = bidEntrust->getVolume();
			_askQty = askEntrust->getVolume();
			_bidPrice = bidEntrust->getPrice();
			_askPrice = askEntrust->getPrice();
			if (syncInsertRejectThenFail)
			{
				syncInsertRejectThenFail = false;
				emitInsertReject(_bidTag, true);
				emitInsertReject(_askTag, false);
				return -1;
			}
			return 0;
		}

		virtual int quoteInsertRfq(WTSEntrust* bidEntrust, WTSEntrust* askEntrust, const char* rfqId) override
		{
			if (!supportRfq)
				return ITraderApi::quoteInsertRfq(bidEntrust, askEntrust, rfqId);	// default -1
			++quoteInsertRfqCalls;
			_lastRfqId = (rfqId == NULL ? "" : rfqId);
			_rfqBidType = bidEntrust->getBusinessType();
			_rfqAskType = askEntrust->getBusinessType();
			return quoteInsert(bidEntrust, askEntrust);
		}

		virtual int quoteAction(WTSEntrustAction* action) override
		{
			++quoteActionCalls;
			_lastActionTag = (action != NULL && action->getUserTag() != NULL) ? action->getUserTag() : "<null>";
			_lastActionEntrustID = (action != NULL) ? action->getEntrustID() : "";
			if (realEsunnyState != nullptr)
			{
				// 与 TraderEsunny::quoteAction 完全一致的 AlreadyPending 返回契约
				auto req = realEsunnyState->beginCancel(_entrustID, ++_esunnyReqId, false);
				if (req.kind == esunny_quote::CancelBeginKind::Ready)
				{
					realEsunnyState->finishCancel(req.token, true);
					return 0;
				}
				return req.kind == esunny_quote::CancelBeginKind::AlreadyPending ? 1 : -1;
			}
			if (syncCancelRejectThenSucceed)
			{
				syncCancelRejectThenSucceed = false;
				emitCancelRejectViaTraderError(_bidTag);
				return 0;
			}
			return failNextCancel ? -1 : 0;
		}

		void emitOrderState(const std::string& tag, bool isBid, double totalQty,
			double tradedQty, double volLeft, WTSOrderState st, bool isError = false)
		{
			WTSOrderInfo* ord = WTSOrderInfo::create();
			ord->setCode(CODE);
			ord->setExchange(EXCHG);
			ord->setContractInfo(_contract);
			ord->setUserTag(tag.c_str());
			ord->setEntrustID(_entrustID.c_str());
			ord->setOrderID(isBid ? "B1001" : "A1001");
			ord->setStateMsg("mock-explicit");
			ord->setDirection(isBid ? WDT_LONG : WDT_SHORT);
			ord->setOffsetType(WOT_OPEN);
			ord->setOrderFlag(WOF_QUOTE);
			ord->setBusinessType(BT_CASH);
			ord->setNetDirection(true);
			ord->setVolume(totalQty);
			ord->setVolTraded(tradedQty);
			ord->setVolLeft(volLeft);
			ord->setPrice(isBid ? _bidPrice : _askPrice);
			ord->setOrderDate(20261221);
			ord->setOrderTime(20261221100000);
			ord->setOrderState(st);
			ord->setError(isError);
			_spi->onPushOrder(ord);
			ord->release();
		}

		void emitLiveLeg(uint32_t localid, const std::string& tag, bool isBid,
			double totalQty, double tradedQty, const char* sharedOfferId = NULL)
		{
			const std::string oid = sharedOfferId != NULL
				? sharedOfferId
				: (isBid ? "B1001" : "A1001");
			WTSOrderInfo* ord = WTSOrderInfo::create();
			ord->setCode(CODE);
			ord->setExchange(EXCHG);
			ord->setContractInfo(_contract);
			ord->setUserTag(tag.c_str());
			ord->setEntrustID(_entrustID.c_str());
			ord->setOrderID(oid.c_str());
			ord->setStateMsg("mock-live");
			ord->setDirection(isBid ? WDT_LONG : WDT_SHORT);
			ord->setOffsetType(WOT_OPEN);
			ord->setOrderFlag(WOF_QUOTE);
			ord->setBusinessType(BT_CASH);
			ord->setNetDirection(true);
			ord->setVolume(totalQty);
			ord->setVolTraded(tradedQty);
			ord->setVolLeft(totalQty - tradedQty);
			ord->setPrice(isBid ? _bidPrice : _askPrice);
			ord->setOrderDate(20261221);
			ord->setOrderTime(20261221100000);
			ord->setOrderState(tradedQty > 0 ? WOS_PartTraded_Queuing : WOS_NotTraded_Queuing);
			_spi->onPushOrder(ord);
			ord->release();
			(void)localid;
		}

		void emitTerminalLeg(const std::string& tag, bool isBid, double totalQty, double tradedQty, WTSOrderState st)
		{
			const std::string oid = _style == GatewayStyle::EsunnyOfferFlow
				? "90001" : (isBid ? "B1001" : "A1001");
			WTSOrderInfo* ord = WTSOrderInfo::create();
			ord->setCode(CODE);
			ord->setExchange(EXCHG);
			ord->setContractInfo(_contract);
			ord->setUserTag(tag.c_str());
			ord->setEntrustID(_entrustID.c_str());
			ord->setOrderID(oid.c_str());
			ord->setStateMsg("mock-terminal");
			ord->setDirection(isBid ? WDT_LONG : WDT_SHORT);
			ord->setOffsetType(WOT_OPEN);
			ord->setOrderFlag(WOF_QUOTE);
			ord->setBusinessType(BT_CASH);
			ord->setNetDirection(true);
			ord->setVolume(totalQty);
			ord->setVolTraded(tradedQty);
			ord->setVolLeft(st == WOS_AllTraded ? 0 : totalQty - tradedQty);
			ord->setPrice(isBid ? _bidPrice : _askPrice);
			ord->setOrderDate(20261221);
			ord->setOrderTime(20261221100000);
			ord->setOrderState(st);
			_spi->onPushOrder(ord);
			ord->release();
		}

		void emitTrade(const std::string& tag, bool isBid, double vol, const char* tradeId)
		{
			WTSTradeInfo* trd = WTSTradeInfo::create(CODE, EXCHG);
			trd->setContractInfo(_contract);
			trd->setUserTag(tag.c_str());
			trd->setRefOrder("B1001");
			trd->setTradeID(tradeId);
			trd->setDirection(isBid ? WDT_LONG : WDT_SHORT);
			trd->setOffsetType(WOT_OPEN);
			trd->setVolume(vol);
			trd->setPrice(isBid ? _bidPrice : _askPrice);
			trd->setTradeDate(20261221);
			trd->setTradeTime(20261221100000000ULL);
			_spi->onPushTrade(trd);
			trd->release();
		}

		void emitCancelRejectViaTraderError(const std::string& tag)
		{
			WTSEntrustAction* act = WTSEntrustAction::create(CODE, EXCHG);
			act->setUserTag(tag.c_str());
			act->setActionFlag(WAF_CANCEL);
			WTSError* err = WTSError::create(WEC_ORDERCANCEL, "mock cancel rejected");
			_spi->onTraderError(err, act);
			err->release();
			act->release();
		}

		void emitCancelRejectViaRspEntrust(const std::string& tag, bool isBid)
		{
			WTSEntrust* ent = WTSEntrust::create(CODE, isBid ? _bidQty : _askQty,
				isBid ? _bidPrice : _askPrice, EXCHG);
			ent->setContractInfo(_contract);
			ent->setDirection(isBid ? WDT_LONG : WDT_SHORT);
			ent->setOffsetType(WOT_OPEN);
			ent->setOrderFlag(WOF_QUOTE);
			ent->setUserTag(tag.c_str());
			WTSError* err = WTSError::create(WEC_ORDERCANCEL, "mock legacy cancel rejected");
			_spi->onRspEntrust(ent, err);
			err->release();
			ent->release();
		}

		void emitInsertReject(const std::string& tag, bool isBid)
		{
			WTSEntrust* ent = WTSEntrust::create(CODE, isBid ? _bidQty : _askQty,
				isBid ? _bidPrice : _askPrice, EXCHG);
			ent->setContractInfo(_contract);
			ent->setDirection(isBid ? WDT_LONG : WDT_SHORT);
			ent->setOffsetType(WOT_OPEN);
			ent->setOrderFlag(WOF_QUOTE);
			ent->setUserTag(tag.c_str());
			WTSError* err = WTSError::create(WEC_ORDERINSERT, "mock insert rejected");
			_spi->onRspEntrust(ent, err);
			err->release();
			ent->release();
		}

		GatewayStyle	_style;
		WTSContractInfo* _contract = NULL;
		ITraderSpi*		_spi = NULL;
		uint32_t		_refSeq = 0;
		bool			supportRfq = false;
		bool			failNextInsert = false;
		bool			failNextCancel = false;
		bool			syncInsertRejectThenFail = false;
		bool			syncCancelRejectThenSucceed = false;
		esunny_quote::State* realEsunnyState = nullptr;
		uint32_t		_esunnyReqId = 0;
		int				quoteInsertCalls = 0;
		int				quoteInsertRfqCalls = 0;
		int				quoteActionCalls = 0;
		std::string		_lastActionTag;
		std::string		_lastActionEntrustID;
		std::string		_lastRfqId;
		WTSBusinessType	_rfqBidType = BT_CASH;
		WTSBusinessType	_rfqAskType = BT_CASH;
		std::string		_entrustID;
		std::string		_bidTag;
		std::string		_askTag;
		double			_bidQty = 0;
		double			_askQty = 0;
		double			_bidPrice = 0;
		double			_askPrice = 0;
	};

	class MockQuoteBaseDataMgr : public IBaseDataMgr
	{
	public:
		explicit MockQuoteBaseDataMgr(WTSContractInfo* cInfo) : _cInfo(cInfo) {}
		virtual WTSCommodityInfo* getCommodity(const char*) override { return NULL; }
		virtual WTSCommodityInfo* getCommodity(const char*, const char*) override { return NULL; }
		virtual WTSContractInfo* getContract(const char* code, const char* exchg = "", uint32_t = 0) override
		{
			if (_cInfo == NULL || code == NULL || strcmp(code, _cInfo->getCode()) != 0)
				return NULL;
			if (exchg != NULL && exchg[0] != 0 && strcmp(exchg, _cInfo->getExchg()) != 0)
				return NULL;
			return _cInfo;
		}
		virtual WTSArray* getContracts(const char* = "", uint32_t = 0) override { return NULL; }
		virtual WTSSessionInfo* getSession(const char*) override { return NULL; }
		virtual WTSSessionInfo* getSessionByCode(const char*, const char* = "") override { return NULL; }
		virtual WTSArray* getAllSessions() override { return NULL; }
		virtual bool isHoliday(const char*, uint32_t, bool = false) override { return false; }
		virtual uint32_t calcTradingDate(const char*, uint32_t uDate, uint32_t, bool = false) override { return uDate; }
		virtual uint64_t getBoundaryTime(const char*, uint32_t, bool = false, bool = true) override { return 0; }
	private:
		WTSContractInfo* _cInfo;
	};

	struct EntrustEvent
	{
		uint32_t	localid;
		bool		success;
		std::string	msg;
	};

	class RecordingQuoteSink : public ITrdNotifySink
	{
	public:
		virtual void on_trade(uint32_t localid, const char*, bool isBuy, double vol, double) override
		{
			TradeRec r{ localid, isBuy, vol };
			trades.push_back(r);
		}
		virtual void on_order(uint32_t localid, const char*, bool isBuy, double totalQty, double leftQty, double, bool isCanceled = false) override
		{
			OrderRec r{ localid, isBuy, totalQty, leftQty, isCanceled };
			orders.push_back(r);
		}
		virtual void on_channel_ready() override {}
		virtual void on_channel_lost() override {}
		virtual void on_entrust(uint32_t localid, const char*, bool bSuccess, const char* message) override
		{
			EntrustEvent e{ localid, bSuccess, message == NULL ? "" : message };
			entrusts.push_back(e);
		}
		virtual void on_cancel_reject(uint32_t localid, const char* stdCode, WTSCancelRejectType type) override
		{
			CancelRejectRec r{ localid, stdCode == NULL ? "" : stdCode, type };
			cancelRejects.push_back(r);
		}
		virtual void on_rfq(const WTSRfqInfo* rfq) override
		{
			if (rfq != NULL)
				rfqs.push_back(*rfq);	// 必须拷贝，栈上原对象随后被清零
		}

		struct TradeRec { uint32_t localid; bool isBuy; double vol; };
		struct OrderRec { uint32_t localid; bool isBuy; double totalQty; double leftQty; bool canceled; };
		struct CancelRejectRec { uint32_t localid; std::string stdCode; WTSCancelRejectType type; };

		std::vector<TradeRec>			trades;
		std::vector<OrderRec>			orders;
		std::vector<EntrustEvent>		entrusts;
		std::vector<CancelRejectRec>	cancelRejects;
		std::vector<WTSRfqInfo>			rfqs;
	};

	class QuoteGatewayDecouplingTest : public ::testing::TestWithParam<GatewayStyle>
	{
	protected:
		void SetUp() override
		{
			const std::string ch = std::string("qd_") + styleName(GetParam());
			_channelId = ch;
			_comm = WTSCommodityInfo::create(PID, PID, EXCHG, "SD0930", "TPL");
			_comm->setCategory(CC_Future);
			_comm->setTradingMode(TM_Both);
			_comm->setVolScale(1);
			_comm->setPriceTick(0.2);
			_comm->setSessionInfo(NULL);
			// SessionInfo 为 NULL：quote() 对无 session 的 mock 合约跳过 wall-clock 交易时段检查

			_contract = WTSContractInfo::create(CODE, CODE, EXCHG, PID);
			_contract->setCommInfo(_comm);

			_api = new MockQuoteTraderApi(GetParam());
			_api->_contract = _contract;
			_bdMgr = new MockQuoteBaseDataMgr(_contract);
			_sink = new RecordingQuoteSink();
			_adapter = new TraderAdapter();

			ASSERT_TRUE(_adapter->initExt(ch.c_str(), _api, _bdMgr, NULL));
			_adapter->addSink(_sink);
			ASSERT_TRUE(_adapter->run());

			// 按真实状态机推进到 AS_ALLREADY
			_adapter->onLoginResult(true, "ok", 20261221);
			_adapter->onRspPosition(NULL);
			_adapter->onRspOrders(NULL);
			_adapter->onRspTrades(NULL);
			_adapter->onRspAccount(NULL);
			ASSERT_TRUE(_adapter->isReady());
		}

		void TearDown() override
		{
			if (_adapter != NULL)
			{
				_adapter->release();
				delete _adapter;
				_adapter = NULL;
			}
			delete _sink;
			delete _api;
			delete _bdMgr;
			// _comm / _contract 有意不释放：适配器内部可能仍持有引用
		}

		std::pair<uint32_t, uint32_t> sendPair(double bidQty = 10, double askQty = 10)
		{
			auto ids = _adapter->quote(stdCode().c_str(), 3990.0, bidQty, 4010.0, askQty, 0, _contract);
			EXPECT_NE(ids.first, 0u);
			EXPECT_NE(ids.second, 0u);
			EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(stdCode().c_str()), 0.0);	// +bid - ask = 0
			return ids;
		}

		std::string stdCode() const { return std::string(EXCHG) + "." + CODE; }

		std::string _channelId;
		WTSCommodityInfo* _comm = NULL;
		WTSContractInfo* _contract = NULL;
		MockQuoteTraderApi* _api = NULL;
		MockQuoteBaseDataMgr* _bdMgr = NULL;
		RecordingQuoteSink* _sink = NULL;
		TraderAdapter* _adapter = NULL;
	};
}

TEST_P(QuoteGatewayDecouplingTest, CancelRejectLiveViaTraderErrorReleasesLatchAndNotifies)
{
	const auto ids = sendPair();
	_api->emitLiveLeg(ids.first, _api->_bidTag, true, 10, 0,
		GetParam() == GatewayStyle::EsunnyOfferFlow ? "90001" : NULL);
	_api->emitLiveLeg(ids.second, _api->_askTag, false, 10, 0,
		GetParam() == GatewayStyle::EsunnyOfferFlow ? "90001" : NULL);

	ASSERT_TRUE(_adapter->cancel(ids.first));
	EXPECT_EQ(_api->quoteActionCalls, 1);
	EXPECT_NE(_api->_lastActionTag, "FORCE");	// P1: 移除 FORCE 魔法字符串
	EXPECT_FALSE(_adapter->cancel(ids.first));	// 同一在途 attempt 去重
	EXPECT_EQ(_api->quoteActionCalls, 1);

	_api->emitCancelRejectViaTraderError(_api->_bidTag);
	ASSERT_EQ(_sink->cancelRejects.size(), 1u);
	EXPECT_EQ(_sink->cancelRejects[0].localid, ids.first);
	EXPECT_EQ(_sink->cancelRejects[0].stdCode, stdCode());
	EXPECT_EQ(_sink->cancelRejects[0].type, WCRT_REJECTED_LIVE);
	EXPECT_TRUE(_sink->entrusts.empty());	// 撤单被拒不得触发 on_entrust(false)

	ASSERT_TRUE(_adapter->cancel(ids.first));	// 闩锁已释放，允许新一次尝试
	EXPECT_EQ(_api->quoteActionCalls, 2);
}

TEST_P(QuoteGatewayDecouplingTest, LegacyRspEntrustCancelRejectAlsoNotifiesOQM)
{
	const auto ids = sendPair();
	ASSERT_TRUE(_adapter->cancel(ids.first));
	EXPECT_EQ(_api->quoteActionCalls, 1);

	_api->emitCancelRejectViaRspEntrust(_api->_bidTag, true);
	ASSERT_EQ(_sink->cancelRejects.size(), 1u);
	EXPECT_EQ(_sink->cancelRejects[0].type, WCRT_REJECTED_LIVE);
	EXPECT_TRUE(_sink->entrusts.empty());

	ASSERT_TRUE(_adapter->cancel(ids.first));
	EXPECT_EQ(_api->quoteActionCalls, 2);
}

TEST_P(QuoteGatewayDecouplingTest, CancelRejectAfterBothLegsTerminalResolvesAlreadyTerminal)
{
	const auto ids = sendPair();
	_api->emitTerminalLeg(_api->_bidTag, true, 10, 0, WOS_Canceled);
	_api->emitTerminalLeg(_api->_askTag, false, 10, 0, WOS_Canceled);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(stdCode().c_str()), 0.0);

	_api->emitCancelRejectViaTraderError(_api->_bidTag);
	ASSERT_EQ(_sink->cancelRejects.size(), 1u);
	EXPECT_EQ(_sink->cancelRejects[0].type, WCRT_ALREADY_TERMINAL);
}

TEST_P(QuoteGatewayDecouplingTest, RemainingSingleWriterNoDoubleSubtractAndUndoneSync)
{
	const auto ids = sendPair(10, 10);
	const std::string sc = stdCode();

	// 1) 先状态后成交：状态已含累计成交 4，随后成交回报不得再次扣减
	_api->emitLiveLeg(ids.first, _api->_bidTag, true, 10, 4,
		GetParam() == GatewayStyle::EsunnyOfferFlow ? "90001" : NULL);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(sc.c_str()), -4.0);
	_api->emitTrade(_api->_bidTag, true, 4, "T001");
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(sc.c_str()), -4.0);
	ASSERT_EQ(_sink->trades.size(), 1u);
	EXPECT_EQ(_sink->trades[0].localid, ids.first);

	// 重复状态推送：差值为 0，幂等
	_api->emitLiveLeg(ids.first, _api->_bidTag, true, 10, 4,
		GetParam() == GatewayStyle::EsunnyOfferFlow ? "90001" : NULL);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(sc.c_str()), -4.0);

	// 2) 先成交后状态：成交回报不提前改 _undone_qty，状态到达后按累计 VolLeft 一次性同步
	_api->emitTrade(_api->_askTag, false, 3, "T002");
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(sc.c_str()), -4.0);
	_api->emitLiveLeg(ids.second, _api->_askTag, false, 10, 3,
		GetParam() == GatewayStyle::EsunnyOfferFlow ? "90001" : NULL);
	// _undone_qty 为带符号净未完成量 = +bidRemaining - askRemaining = +6 - 7 = -1
	// （卖腿从 -10 变为 -7，差值 +3，故 -4 + 3 = -1）
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(sc.c_str()), -1.0);

	// 3) 撤单终态与重复终态：恰好回滚一次
	_api->emitTerminalLeg(_api->_bidTag, true, 10, 4, WOS_Canceled);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(sc.c_str()), -7.0);
	_api->emitTerminalLeg(_api->_bidTag, true, 10, 4, WOS_Canceled);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(sc.c_str()), -7.0);

	_api->emitTerminalLeg(_api->_askTag, false, 10, 3, WOS_Canceled);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(sc.c_str()), 0.0);
}

TEST_P(QuoteGatewayDecouplingTest, AllTradedThenCanceledDoesNotDoubleRollback)
{
	const auto ids = sendPair(10, 10);
	const std::string sc = stdCode();

	_api->emitTerminalLeg(_api->_bidTag, true, 10, 10, WOS_AllTraded);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(sc.c_str()), -10.0);
	_api->emitTerminalLeg(_api->_bidTag, true, 10, 10, WOS_Canceled);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(sc.c_str()), -10.0);

	_api->emitTerminalLeg(_api->_askTag, false, 10, 0, WOS_Canceled);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(sc.c_str()), 0.0);
}

TEST_P(QuoteGatewayDecouplingTest, InsertRejectRollsBackEachLegExactlyOnce)
{
	const auto ids = sendPair(10, 10);
	const std::string sc = stdCode();

	_api->emitInsertReject(_api->_bidTag, true);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(sc.c_str()), -10.0);
	ASSERT_EQ(_sink->entrusts.size(), 1u);
	EXPECT_EQ(_sink->entrusts[0].localid, ids.first);
	EXPECT_FALSE(_sink->entrusts[0].success);

	_api->emitInsertReject(_api->_bidTag, true);	// 重复拒单不重复回滚/通知
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(sc.c_str()), -10.0);
	EXPECT_EQ(_sink->entrusts.size(), 1u);

	_api->emitInsertReject(_api->_askTag, false);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(sc.c_str()), 0.0);
	ASSERT_EQ(_sink->entrusts.size(), 2u);
	EXPECT_EQ(_sink->entrusts[1].localid, ids.second);
}

TEST_P(QuoteGatewayDecouplingTest, SyncQuoteFailureRestoresReservations)
{
	_api->failNextInsert = true;
	auto ids = _adapter->quote(stdCode().c_str(), 3990.0, 10, 4010.0, 10, 0, _contract);
	EXPECT_EQ(ids.first, 0u);
	EXPECT_EQ(ids.second, 0u);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(stdCode().c_str()), 0.0);
}

TEST_P(QuoteGatewayDecouplingTest, QuoteRfqFailsClosedWhenGatewayDoesNotOverride)
{
	_api->supportRfq = false;
	auto ids = _adapter->quoteRfq(stdCode().c_str(), 3990.0, 10, 4010.0, 10, "RFQ20261221001", _contract);
	EXPECT_EQ(ids.first, 0u);
	EXPECT_EQ(ids.second, 0u);
	EXPECT_EQ(_api->quoteInsertRfqCalls, 0);
	EXPECT_EQ(_api->quoteInsertCalls, 0);	// 默认 -1，绝不退化为无询价号报价
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(stdCode().c_str()), 0.0);

	auto emptyIds = _adapter->quoteRfq(stdCode().c_str(), 3990.0, 10, 4010.0, 10, "", _contract);
	EXPECT_EQ(emptyIds.first, 0u);
	EXPECT_EQ(emptyIds.second, 0u);
}

TEST_P(QuoteGatewayDecouplingTest, QuoteRfqPassesTokenAndBusinessTypeWhenSupported)
{
	_api->supportRfq = true;
	auto ids = _adapter->quoteRfq(stdCode().c_str(), 3990.0, 10, 4010.0, 10, "RFQ20261221001", _contract);
	EXPECT_NE(ids.first, 0u);
	EXPECT_NE(ids.second, 0u);
	EXPECT_EQ(_api->quoteInsertRfqCalls, 1);
	EXPECT_EQ(_api->_lastRfqId, "RFQ20261221001");
	EXPECT_EQ(_api->_rfqBidType, BT_FORQUOTE);
	EXPECT_EQ(_api->_rfqAskType, BT_FORQUOTE);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(stdCode().c_str()), 0.0);
}

TEST_P(QuoteGatewayDecouplingTest, OnRtnRfqCopiesPayloadAndDedups)
{
	WTSRfqInfo rfq{};
	std::snprintf(rfq.rfqId, sizeof(rfq.rfqId), "RFQ-001");
	std::snprintf(rfq.stdCode, sizeof(rfq.stdCode), "%s", stdCode().c_str());
	rfq.direct = 'B';
	rfq.recvMs = 123456789;

	_adapter->onRtnRfq(&rfq);
	std::memset(&rfq, 0, sizeof(rfq));	// 回调返回后原栈对象失效，sink 必须持有拷贝

	_adapter->onRtnRfq(&rfq);	// 空载荷忽略
	WTSRfqInfo dup{};
	std::snprintf(dup.rfqId, sizeof(dup.rfqId), "RFQ-001");
	std::snprintf(dup.stdCode, sizeof(dup.stdCode), "%s", stdCode().c_str());
	_adapter->onRtnRfq(&dup);	// 同 (channelId, rfqId) 去重

	ASSERT_EQ(_sink->rfqs.size(), 1u);
	EXPECT_STREQ(_sink->rfqs[0].rfqId, "RFQ-001");
	EXPECT_STREQ(_sink->rfqs[0].stdCode, stdCode().c_str());
	EXPECT_EQ(_sink->rfqs[0].direct, 'B');
	EXPECT_STREQ(_sink->rfqs[0].channelId, _channelId.c_str());
}

TEST_P(QuoteGatewayDecouplingTest, QuoteRfqRejectsOversizedToken)
{
	_api->supportRfq = true;
	const std::string id63(63, 'R');
	auto okIds = _adapter->quoteRfq(stdCode().c_str(), 3990.0, 10, 4010.0, 6, id63.c_str(), _contract);
	ASSERT_NE(okIds.first, 0u);
	_api->emitTerminalLeg(_api->_bidTag, true, 10, 0, WOS_Canceled);
	_api->emitTerminalLeg(_api->_askTag, false, 6, 0, WOS_Canceled);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(stdCode().c_str()), 0.0);
	EXPECT_EQ(_api->quoteInsertRfqCalls, 1);

	const std::string id64(64, 'R');
	auto bad64 = _adapter->quoteRfq(stdCode().c_str(), 3990.0, 10, 4010.0, 6, id64.c_str(), _contract);
	EXPECT_EQ(bad64.first, 0u);
	EXPECT_EQ(bad64.second, 0u);
	const std::string id1024(1024, 'R');
	auto bad1024 = _adapter->quoteRfq(stdCode().c_str(), 3990.0, 10, 4010.0, 6, id1024.c_str(), _contract);
	EXPECT_EQ(bad1024.first, 0u);
	EXPECT_EQ(_api->quoteInsertRfqCalls, 1);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(stdCode().c_str()), 0.0);
}

TEST_P(QuoteGatewayDecouplingTest, RfqDedupIncludesContractAndTradingDay)
{
	WTSRfqInfo rfq{};
	std::snprintf(rfq.rfqId, sizeof(rfq.rfqId), "RFQ-DAY-1");
	std::snprintf(rfq.stdCode, sizeof(rfq.stdCode), "%s", stdCode().c_str());
	_adapter->onRtnRfq(&rfq);
	_adapter->onRtnRfq(&rfq);	// 同日同合约同号去重
	ASSERT_EQ(_sink->rfqs.size(), 1u);

	WTSRfqInfo otherCode = rfq;
	std::snprintf(otherCode.stdCode, sizeof(otherCode.stdCode), "CFFEX.IF2701");
	_adapter->onRtnRfq(&otherCode);	// 同号不同合约不得误杀（未知合约审计透传）
	EXPECT_EQ(_sink->rfqs.size(), 2u);

	_adapter->onLoginResult(true, "ok", 20261222);	// 跨交易日重置去重记忆
	_adapter->onRtnRfq(&rfq);
	EXPECT_EQ(_sink->rfqs.size(), 3u);
}

TEST_P(QuoteGatewayDecouplingTest, NonTerminalZeroVolLeftKeepsLegAliveAndAllTradedTerminates)
{
	const auto ids = _adapter->quote(stdCode().c_str(), 3990.0, 10, 4010.0, 6, 0, _contract);
	ASSERT_NE(ids.first, 0u);
	ASSERT_NE(ids.second, 0u);
	const std::string sc = stdCode();
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(sc.c_str()), 4.0);

	// 非终态 '4'（NotTraded_NotQueuing）即使 VolLeft=0 也不得永久误杀该腿
	_api->emitOrderState(_api->_bidTag, true, 10, 0, 0.0, WOS_NotTraded_NotQueuing);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(sc.c_str()), -6.0);
	EXPECT_FALSE(_adapter->isQuoteCancelInFlight(ids.first));	// 未发撤单，且腿未被误终结

	// 后续真实在途回报到达，预占必须可恢复
	_api->emitOrderState(_api->_bidTag, true, 10, 0, 10.0, WOS_NotTraded_Queuing);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(sc.c_str()), 4.0);

	// AllTraded 即使网关误填 VolLeft>0 也必须终结并清零该腿
	_api->emitOrderState(_api->_bidTag, true, 10, 10, 10.0, WOS_AllTraded);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(sc.c_str()), -6.0);
	_api->emitTerminalLeg(_api->_askTag, false, 6, 0, WOS_Canceled);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(sc.c_str()), 0.0);
}

TEST_P(QuoteGatewayDecouplingTest, SyncInsertRejectThenFailRollsBackExactlyOnce)
{
	_api->syncInsertRejectThenFail = true;
	// 非等量 10/6：若同步拒单回调与 ret<0 分支各回滚一次，净未完成量会错为 -4
	auto ids = _adapter->quote(stdCode().c_str(), 3990.0, 10, 4010.0, 6, 0, _contract);
	EXPECT_EQ(ids.first, 0u);
	EXPECT_EQ(ids.second, 0u);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(stdCode().c_str()), 0.0);
	EXPECT_EQ(_sink->entrusts.size(), 2u);
}

TEST_P(QuoteGatewayDecouplingTest, SyncCancelRejectInsideQuoteActionNotOverwritten)
{
	const auto ids = sendPair(10, 10);
	_api->syncCancelRejectThenSucceed = true;
	ASSERT_TRUE(_adapter->cancel(ids.first));
	ASSERT_EQ(_sink->cancelRejects.size(), 1u);
	// 同步拒单已递增 cancelGen，quoteAction 返回 0 后不得把闩锁覆写回 true
	EXPECT_FALSE(_adapter->isQuoteCancelInFlight(ids.first));
	_api->emitTerminalLeg(_api->_bidTag, true, 10, 0, WOS_Canceled);
	_api->emitTerminalLeg(_api->_askTag, false, 10, 0, WOS_Canceled);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(stdCode().c_str()), 0.0);
}

TEST_P(QuoteGatewayDecouplingTest, RealEsunnyStateAlreadyPendingKeepsAdapterLatch)
{
	const auto ids = sendPair(10, 10);
	esunny_quote::QuotePair def;
	def.reference = 777001;
	def.clientReqId = 11;
	def.entrustId = _api->_entrustID;
	def.code = CODE;
	def.exchange = EXCHG;
	def.buy.direct = esunny_quote::DIRECT_BUY;
	def.buy.direction = 1;
	def.buy.offset = 1;
	def.buy.price = 3990.0;
	def.buy.quantity = 10;
	def.buy.userTag = _api->_bidTag;
	def.sell.direct = esunny_quote::DIRECT_SELL;
	def.sell.direction = 2;
	def.sell.offset = 1;
	def.sell.price = 4010.0;
	def.sell.quantity = 10;
	def.sell.userTag = _api->_askTag;

	esunny_quote::State state;
	ASSERT_TRUE(state.registerQuote(def));
	state.onInsertAck(777001, 11, 555001, 0);
	_api->realEsunnyState = &state;

	ASSERT_TRUE(_adapter->cancel(ids.first));
	EXPECT_TRUE(state.isCancelInFlight(777001));
	EXPECT_FALSE(_adapter->cancel(ids.first));		// 普通入口去重
	EXPECT_FALSE(_adapter->cancelQuote(ids.first));	// 显式重试命中 AlreadyPending（返回 false 但未新发）
	EXPECT_TRUE(_adapter->isQuoteCancelInFlight(ids.first));
	EXPECT_EQ(_api->quoteActionCalls, 2);

	esunny_quote::QuotePairSnapshot snap;
	ASSERT_TRUE(state.snapshot(777001, snap));
	EXPECT_EQ(snap.sentCancelAttempts, 1u);		// 未强制重发

	state.onOffer(777001, 555001, 0, esunny_quote::OfferStatus::Canceled, 0, 0);
	_api->emitTerminalLeg(_api->_bidTag, true, 10, 0, WOS_Canceled);
	_api->emitTerminalLeg(_api->_askTag, false, 10, 0, WOS_Canceled);
	EXPECT_FALSE(_adapter->isQuoteCancelInFlight(ids.first));
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(stdCode().c_str()), 0.0);
}

TEST_P(QuoteGatewayDecouplingTest, RealtimeTradeDedupPreventsDoublePosition)
{
	const auto ids = sendPair(10, 10);
	const std::string sc = stdCode();
	// 框架既有 rawMonthCodeToStdCode 持仓键格式为 EXCHG.PID.MONTH（不在 P2 改动）
	const std::string posKey = "CFFEX.IF.2612";

	_api->emitTrade(_api->_bidTag, true, 4, "DUP-T001");
	EXPECT_DOUBLE_EQ(_adapter->getPosition(posKey.c_str(), false, 1), 4.0);
	ASSERT_EQ(_sink->trades.size(), 1u);

	_api->emitTrade(_api->_bidTag, true, 4, "DUP-T001");	// 重复实时成交回报必须忽略
	EXPECT_DOUBLE_EQ(_adapter->getPosition(posKey.c_str(), false, 1), 4.0);
	EXPECT_EQ(_sink->trades.size(), 1u);

	_api->emitTrade(_api->_bidTag, true, 2, "DUP-T002");	// 新 TradeID 正常入账
	EXPECT_DOUBLE_EQ(_adapter->getPosition(posKey.c_str(), false, 1), 6.0);
	EXPECT_EQ(_sink->trades.size(), 2u);

	_adapter->onLoginResult(true, "ok", 20261222);			// 跨交易日清理去重记忆
	_api->emitTrade(_api->_bidTag, true, 1, "DUP-T001");
	EXPECT_DOUBLE_EQ(_adapter->getPosition(posKey.c_str(), false, 1), 7.0);
	EXPECT_EQ(_sink->trades.size(), 3u);

	_api->emitTerminalLeg(_api->_bidTag, true, 10, 7, WOS_Canceled);
	_api->emitTerminalLeg(_api->_askTag, false, 10, 0, WOS_Canceled);
	EXPECT_DOUBLE_EQ(_adapter->getUndoneQty(sc.c_str()), 0.0);
}

INSTANTIATE_TEST_CASE_P(
	CtpAndEsunny,
	QuoteGatewayDecouplingTest,
	::testing::Values(GatewayStyle::CtpChildFlow, GatewayStyle::EsunnyOfferFlow));
