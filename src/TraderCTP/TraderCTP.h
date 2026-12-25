#include <atomic>
/*!
 * \file TraderCTP.h
 * \project	WonderTrader
 *
 * \author Wesley
 * \date 2020/03/30
 * 
 * \brief 
 */
#pragma once

#include <string>
#include <queue>
#include <stdint.h>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../Includes/WTSTypes.h"
#include "../Includes/ITraderApi.h"
#include "../Includes/WTSCollection.hpp"

#include "../API/CTP6.3.15/ThostFtdcTraderApi.h"

#include "../Share/StdUtils.hpp"
#include "../Share/DLLHelper.hpp"
#include "../Share/WtKVCache.hpp"

USING_NS_WTP;

class CtpMdRfqSession;

class TraderCTP : public ITraderApi, public CThostFtdcTraderSpi
{
public:
	TraderCTP();
	virtual ~TraderCTP();

public:
	typedef enum
	{
		WS_NOTLOGIN,		//未登录
		WS_LOGINING,		//正在登录
		WS_LOGINED,			//已登录
		WS_LOGINFAILED,		//登录失败
		WS_CONFIRM_QRYED,
		WS_CONFIRMED,		//已确认
		WS_ALLREADY			//全部就绪
	} WrapperState;


private:

	int confirm();

	int queryConfirm();

	int authenticate();

	int doLogin();

	// v6.3: MD 询价订阅专用会话与统一询价上抛（TD/MD 共用 emitRfqInfo）
	void startMdRfqSession();
	void emitRfqInfo(const char* exchg, const char* instId, const char* sysId,
		const char* tradingDay, const char* source);

	//////////////////////////////////////////////////////////////////////////
	//ITraderApi接口
public:
	virtual bool init(WTSVariant* params) override;

	virtual void release() override;

	virtual void registerSpi(ITraderSpi *listener) override;

	virtual bool makeEntrustID(char* buffer, int length) override;

	virtual void connect() override;

	virtual void disconnect() override;

	virtual bool isConnected() override;

	virtual int login(const char* user, const char* pass, const char* productInfo) override;

	virtual int logout() override;

	virtual int orderInsert(WTSEntrust* eutrust) override;

	virtual int orderAction(WTSEntrustAction* action) override;

	virtual int quoteInsert(WTSEntrust* bidEntrust, WTSEntrust* askEntrust) override;

	virtual int quoteInsertRfq(WTSEntrust* bidEntrust, WTSEntrust* askEntrust, const char* rfqId) override;

	virtual int quoteAction(WTSEntrustAction* action) override;

	virtual int queryAccount() override;

	virtual int queryPositions() override;

	virtual int queryOrders() override;

	virtual int queryTrades() override;

	virtual int querySettlement(uint32_t uDate) override;


	//////////////////////////////////////////////////////////////////////////
	//CTP交易接口实现
public:
	virtual void OnFrontConnected() override;

	virtual void OnFrontDisconnected(int nReason) override;

	virtual void OnHeartBeatWarning(int nTimeLapse) override;

	virtual void OnRspAuthenticate(CThostFtdcRspAuthenticateField *pRspAuthenticateField, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast) override;

	virtual void OnRspUserLogin(CThostFtdcRspUserLoginField *pRspUserLogin, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast) override;

	virtual void OnRspUserLogout(CThostFtdcUserLogoutField *pUserLogout, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast) override;

	virtual void OnRspSettlementInfoConfirm(CThostFtdcSettlementInfoConfirmField *pSettlementInfoConfirm, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast) override;

	virtual void OnRspQrySettlementInfoConfirm(CThostFtdcSettlementInfoConfirmField *pSettlementInfoConfirm, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast) override;

	virtual void OnRspQryTradingAccount(CThostFtdcTradingAccountField *pTradingAccount, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast) override;

	virtual void OnRspOrderInsert(CThostFtdcInputOrderField *pInputOrder, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast) override;

	virtual void OnRspOrderAction(CThostFtdcInputOrderActionField *pInputOrderAction, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast) override;

	///阶段4（2026-12-20）：异步撤单错误回报（此前未覆写，基类空实现）
	virtual void OnErrRtnOrderAction(CThostFtdcOrderActionField *pOrderAction, CThostFtdcRspInfoField *pRspInfo) override;

	virtual void OnRspQryInvestorPosition(CThostFtdcInvestorPositionField *pInvestorPosition, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast) override;

	virtual void OnRspQrySettlementInfo(CThostFtdcSettlementInfoField *pSettlementInfo, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast) override;

	///请求查询成交响应
	virtual void OnRspQryTrade(CThostFtdcTradeField *pTrade, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast) override;

	virtual void OnRspQryOrder(CThostFtdcOrderField *pOrder, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast) override;

	virtual void OnRspQuoteInsert(CThostFtdcInputQuoteField *pInputQuote, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast) override;

	virtual void OnRspQuoteAction(CThostFtdcInputQuoteActionField *pInputQuoteAction, CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast) override;

	virtual void OnRspError(CThostFtdcRspInfoField *pRspInfo, int nRequestID, bool bIsLast) override;

	virtual void OnRtnOrder(CThostFtdcOrderField *pOrder) override;

	virtual void OnRtnTrade(CThostFtdcTradeField *pTrade) override;

	virtual void OnRtnQuote(CThostFtdcQuoteField *pQuote) override;

	// P4.1: CTP TD 直推询价通知（若柜台 TD 下发则直接接入；MD 路由待交易时段对比确认）
	virtual void OnRtnForQuoteRsp(CThostFtdcForQuoteRspField *pForQuoteRsp) override;

	virtual void OnErrRtnOrderInsert(CThostFtdcInputOrderField *pInputOrder, CThostFtdcRspInfoField *pRspInfo) override;

	virtual void OnErrRtnQuoteInsert(CThostFtdcInputQuoteField *pInputQuote, CThostFtdcRspInfoField *pRspInfo) override;

	virtual void OnErrRtnQuoteAction(CThostFtdcQuoteActionField *pQuoteAction, CThostFtdcRspInfoField *pRspInfo) override;

	virtual void OnRtnInstrumentStatus(CThostFtdcInstrumentStatusField *pInstrumentStatus) override;

private:
	/*
	*	检查错误信息
	*/
	bool IsErrorRspInfo(CThostFtdcRspInfoField *pRspInfo);

	int wrapPriceType(WTSPriceType priceType, bool isCFFEX = false);
	int wrapDirectionType(WTSDirectionType dirType, WTSOffsetType offType);
	int wrapOffsetType(WTSOffsetType offType);
	int	wrapTimeCondition(WTSTimeCondition timeCond);
	int wrapActionFlag(WTSActionFlag actionFlag);

	WTSPriceType		wrapPriceType(TThostFtdcOrderPriceTypeType priceType);
	WTSDirectionType	wrapDirectionType(TThostFtdcDirectionType dirType, TThostFtdcOffsetFlagType offType);
	WTSDirectionType	wrapPosDirection(TThostFtdcPosiDirectionType dirType);
	WTSOffsetType		wrapOffsetType(TThostFtdcOffsetFlagType offType);
	WTSTimeCondition	wrapTimeCondition(TThostFtdcTimeConditionType timeCond);
	WTSOrderState		wrapOrderState(TThostFtdcOrderStatusType orderState);

	WTSOrderInfo*	makeOrderInfo(CThostFtdcOrderField* orderField);
	WTSEntrust*		makeEntrust(CThostFtdcInputOrderField *entrustField);
	WTSEntrustAction*	makeAction(CThostFtdcInputOrderActionField *entrustField);
	WTSEntrustAction*	makeAction(CThostFtdcOrderActionField *actionField);
	void				reportCancelReject(WTSEntrustAction* action, int errorID, const char* errMsg, const char* channel);
	WTSError*		makeError(CThostFtdcRspInfoField* rspInfo, WTSErroCode ec = WEC_NONE);
	WTSTradeInfo*	makeTradeInfo(CThostFtdcTradeField *tradeField);

	struct QuoteLegState
	{
		WTSContractInfo*	contract = NULL;
		WTSDirectionType	direction = WDT_LONG;
		WTSOffsetType		offset = WOT_OPEN;
		double				price = 0;
		double				qty = 0;
		std::string			userTag;
		bool				rejectNotified = false;
	};

	struct QuoteState
	{
		std::string		key;
		uint32_t		quoteRef = 0;
		uint32_t		frontID = 0;
		uint32_t		sessionID = 0;
		uint32_t		bidRef = 0;
		uint32_t		askRef = 0;
		std::string		quoteSysID;
		std::string		bidSysID;
		std::string		askSysID;
		std::string		rfqId;			// P4.1: RFQ 回应 ForQuoteSysID（回声核验）
		QuoteLegState	bid;
		QuoteLegState	ask;
		bool			cancelRejectNotified = false;	// P2: 同一撤单尝试的三通道拒单去重
	};

	bool			resolveQuoteLeg(uint32_t frontID, uint32_t sessionID, uint32_t orderRef,
									const char* orderSysID, QuoteState** state, QuoteLegState** leg);
	bool			resolveQuoteLeg(uint32_t frontID, uint32_t sessionID, uint32_t orderRef,
									const char* orderSysID, const QuoteState** state, const QuoteLegState** leg) const;
	QuoteState*		findQuoteState(uint32_t frontID, uint32_t sessionID, uint32_t quoteRef);
	QuoteState*		findQuoteStateByRef(uint32_t quoteRef);
	WTSEntrust*		makeQuoteLegEntrust(const QuoteState& state, const QuoteLegState& leg);
	int				quoteInsertImpl(WTSEntrust* bidEntrust, WTSEntrust* askEntrust, const char* rfqId);
	void			notifyQuoteReject(uint32_t quoteRef, CThostFtdcRspInfoField* rspInfo);
	void			notifyQuoteCancelError(uint32_t frontID, uint32_t sessionID, uint32_t quoteRef,
										  CThostFtdcRspInfoField* rspInfo);
	void			eraseQuoteState(const std::string& key, uint32_t quoteRef, uint32_t bidRef, uint32_t askRef);
	void			clearQuoteStates();

	void			generateEntrustID(char* buffer, uint32_t frontid, uint32_t sessionid, uint32_t orderRef);
	bool			extractEntrustID(const char* entrustid, uint32_t &frontid, uint32_t &sessionid, uint32_t &orderRef);

	uint32_t		genRequestID();

protected:
	std::string		m_strBroker;
	std::vector<std::string> m_strFront;

	std::string		m_strUser;
	std::string		m_strPass;

	std::string		m_strAppID;
	std::string		m_strAuthCode;

	std::string		m_strProdInfo;

	bool			m_bQuickStart;

	std::string		m_strTag;

	std::string		m_strSettleInfo;

	std::string		m_strUserName;
	std::string		m_strFlowDir;

	ITraderSpi*		m_sink;
	uint64_t		m_uLastQryTime;

	uint32_t					m_lDate;
	uint32_t					m_frontID;		//前置编号
	uint32_t					m_sessionID;	//会话编号
	std::atomic<uint32_t>		m_orderRef;		//报单引用

	WrapperState				m_wrapperState;

	CThostFtdcTraderApi*		m_pUserAPI;
	std::atomic<uint32_t>		m_iRequestID;

	typedef WTSHashMap<std::string> PositionMap;
	PositionMap*				m_mapPosition;
	WTSArray*					m_ayTrades;
	WTSArray*					m_ayOrders;
	WTSArray*					m_ayPosDetail;

	IBaseDataMgr*				m_bdMgr;

	typedef std::queue<CommonExecuter>	QueryQue;
	QueryQue				m_queQuery;
	std::atomic<bool>			m_bInQuery;
	StdUniqueMutex			m_mtxQuery;
	uint64_t				m_lastQryTime;

	std::atomic<bool>			m_bStopped;
	StdThreadPtr m_thrdWorker;
	StdUniqueMutex m_lifecycleMtx;	//复核加固: 串行化 connect/disconnect/release, 防并发重复 Release/join
	StdThreadPtr			m_thrdPosQry;

	std::string		m_strModule;
	DllHandle		m_hInstCTP;
	typedef CThostFtdcTraderApi* (*CTPCreator)(const char *);
	CTPCreator		m_funcCreator;

	//委托单标记缓存器
	WtKVCache		m_eidCache;
	//订单标记缓存器
	WtKVCache		m_oidCache;

	// SDK-private quote maps. These are never exposed through ITraderApi or
	// WTSEntrust. A 0/0 child lookup is resolved ONLY when the OrderRef maps
	// to exactly one live quote state; ambiguity is reported as unknown.
	mutable std::mutex	m_mtxQuote;

	std::unordered_map<std::string, QuoteState>	m_quoteStates;
	std::unordered_map<uint32_t, std::vector<std::string>> m_quoteRefs;

	// v6.3: CTP MD 询价订阅专用会话（默认关闭；独立于 TD SPI 与 ParserCTP，不走 Parser 路由）
	bool					m_mdRfqEnabled = false;
	std::vector<std::string>	m_mdRfqFronts;
	std::string				m_mdRfqModule = "thostmduserapi_se";
	std::vector<std::string>	m_mdRfqExchanges;
	std::vector<std::string>	m_mdRfqProducts;
	std::vector<std::string>	m_mdRfqInstruments;
	bool					m_mdRfqOptionsOnly = false;
	int						m_mdRfqBatchSize = 1000;
	int						m_mdRfqBatchIntervalMs = 1000;
	int						m_mdRfqPeriodicSec = 300;
	std::unique_ptr<CtpMdRfqSession> m_mdRfqSession;

	// v6.3: 豁免在 wire 上填写 ForQuoteSysID 的交易所（默认 CFFEX；CTP 指南 p.45）
	std::unordered_set<std::string> m_rfqOmitForQuoteSysIdExchg{ "CFFEX" };
};

