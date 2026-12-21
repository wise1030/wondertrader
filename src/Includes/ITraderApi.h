/*!
 * \file ITraderApi.h
 * \project	WonderTrader
 *
 * \author Wesley
 * \date 2020/03/30
 * 
 * \brief 交易通道对接接口定义文件
 */
#pragma once
#include <set>
#include <map>
#include <stdint.h>
#include <functional>
#include "WTSTypes.h"
#include "WTSRfqDef.hpp"

NS_WTP_BEGIN
class WTSVariant;
class WTSEntrust;
class WTSOrderInfo;
class WTSTradeInfo;
class WTSEntrustAction;
class WTSAccountInfo;
class WTSPositionItem;
class WTSContractInfo;
class WTSError;
class WTSTickData;
class WTSNotify;
class WTSArray;
class IBaseDataMgr;

typedef std::function<void()>	CommonExecuter;

#pragma region "Stock Trading API definations"
/*
 *	股票交易接口回调
 *	Added By Wesley @ 2020/05/06
 */
class IStkTraderSpi
{

};

/*
 *	股票交易接口
 *	Added By Wesley @ 2020/05/06
 *	预留起来以后使用,先把接口的相互框架搭建起来
 *	主要提供融资融券等股票特有接口
 */
class IStkTraderApi
{
};
#pragma endregion

#pragma region "Option Trading API definations"
/*
 *	期权交易接口回调
 *	Added By Wesley @ 2020/05/06
 */
class IOptTraderSpi
{
public:
	virtual void onRspEntrustOpt(WTSEntrust* entrust, WTSError *err) {}
	virtual void onRspOrdersOpt(const WTSArray* ayOrders) {}
	virtual void onPushOrderOpt(WTSOrderInfo* orderInfo) {}
};

/*
 *	期权交易接口
 *	Added By Wesley @ 2020/05/06
 *	预留起来以后使用,先把接口的相互框架搭建起来
 *	主要提供报价、行权等期权特有接口
 */
class IOptTraderApi
{
public:
	/*
	 *	下单接口
	 *	entrust 下单的具体数据结构
	 */
	virtual int orderInsertOpt(WTSEntrust* eutrust) { return -1; }

	/*
	 *	订单操作接口
	 *	action	操作的具体数据结构
	 */
	virtual int orderActionOpt(WTSEntrustAction* action) { return -1; }

	/*
	 *	查询期权订单
	 */
	virtual int	queryOrdersOpt(WTSBusinessType bType) { return -1; }
};
#pragma endregion


//委托回调接口
class ITraderSpi
{
public:
	/*
	 *	获取基础数据管理器
	 */
	virtual IBaseDataMgr*	getBaseDataMgr() = 0;

	/*
	 *	处理交易接口的日志
	 */
	virtual void handleTraderLog(WTSLogLevel ll, const char* message){}

	/*
	 *	获取股票交易接口Spi
	 */
	virtual IStkTraderSpi* getStkSpi(){ return NULL; }

	/*
	 *	获取期权交易接口Spi
	 */
	virtual IOptTraderSpi* getOptSpi(){ return NULL; }

public:
	/*
	 *	处理交易接口事件
	 */
	virtual void handleEvent(WTSTraderEvent e, int32_t ec) = 0;

	/*
	 *	登录回报
	 */
	virtual void onLoginResult(bool bSucc, const char* msg, uint32_t tradingdate) = 0;

	/*
	 *	注销回报
	 */
	virtual void onLogout(){}

	/*
	 *	委托回报
	 */
	virtual void onRspEntrust(WTSEntrust* entrust, WTSError *err){}

	/*
	 * 资金查询回报
	 */
	virtual void onRspAccount(WTSArray* ayAccounts) {}

	/*
	 *	持仓查询回报
	 */
	virtual void onRspPosition(const WTSArray* ayPositions){}

	/*
	 *	订单查询回报
	 */
	virtual void onRspOrders(const WTSArray* ayOrders){}

	/*
	 *	成交查询回报
	 */
	virtual void onRspTrades(const WTSArray* ayTrades){}

	/*
	 *	结算单查询回报
	 */
	virtual void onRspSettlementInfo(uint32_t uDate, const char* content){}

	/*
	 *	订单回报推送
	 */
	virtual void onPushOrder(WTSOrderInfo* orderInfo){}

	/*
	 *	成交回报推送
	 */
	virtual void onPushTrade(WTSTradeInfo* tradeRecord){}

	/*
	 *	交易接口错误回报
	 *	撤单被拒（cancel reject）统一走本回调，约定如下（2026-12-20）：
	 *	@err		撤单被拒时错误码必须是 WEC_ORDERCANCEL
	 *	@pData		撤单被拒时必须非空，且是 WTSEntrustAction*；其 getUserTag() 必须是
	 *			WT 自己的 usertag（"otp.{channelId}.{localid}"），网关负责从自己的
	 *			ref / orderID 映射回 usertag；映射不出来则只写网关日志、不要上报
	 *	柜台原始错误码 / 错误文本 / 柜台单号由网关自己写日志；适配器不解析错误文本，
	 *	处置只依据自身订单缓存（柜台无关）
	 *	幂等：同一次撤单请求可能从多个柜台回调重复到达，允许重复上报，下游必须容忍
	 */
	virtual void onTraderError(WTSError* err, void* pData = NULL){}

	/*
	 *	报价回报推送
	 */
	virtual void onPushQuote(WTSEntrust* quoteInfo){}

	/*
	 *	合约状态推送
	 */
	virtual void onPushInstrumentStatus(const char* exchg, const char* code, WTSTradeStatus state) {}

	/*
	 *	询价通知（RFQ，2026-12-21 P1）
	 *	@rfq	询价载荷（含柜台原始询价号 rfqId、stdCode、direct、recvMs、channelId）
	 *	指针仅在同步回调期间有效，接收方必须拷贝；默认空实现不影响未接入策略
	 */
	virtual void onRtnRfq(const WTSRfqInfo* rfq){}
};

//下单接口管理接口
class ITraderApi
{
public:
	virtual ~ITraderApi(){}

	virtual IStkTraderApi* getStkTrader() { return NULL; }
	virtual IOptTraderApi* getOptTrader() { return NULL; }

public:
	/*
	 *	初始化解析管理器
	 */
	virtual bool init(WTSVariant *params) { return false; }

	/*
	 *	释放解析管理器
	 */
	virtual void release(){}

	/*
	 *	注册回调接口
	 */
	virtual void registerSpi(ITraderSpi *listener) {}


	//////////////////////////////////////////////////////////////////////////
	//业务逻辑接口

	/*
	 *	连接服务器
	 */
	virtual void connect() {}

	/*
	 *	断开连接
	 */
	virtual void disconnect() {}

	virtual bool isConnected() { return false; }

	/*
	 *	生成委托单号
	 */
	virtual bool makeEntrustID(char* buffer, int length){ return false; }

	/*
	 *	登录接口
	 */
	virtual int login(const char* user, const char* pass, const char* productInfo) { return -1; }

	/*
	 *	注销接口
	 */
	virtual int logout() { return -1; }

	/*
	 *	下单接口
	 *	entrust 下单的具体数据结构
	 */
	virtual int orderInsert(WTSEntrust* eutrust) { return -1; }

	/*
	 *	订单操作接口
	 *	action	操作的具体数据结构
	 */
	virtual int orderAction(WTSEntrustAction* action) { return -1; }

	/*
	 *	做市商双边报价插入接口
	 */
	virtual int quoteInsert(WTSEntrust* bidEntrust, WTSEntrust* askEntrust) { return -1; }

	/*
	 *	做市商双边报价操作接口 (撤改)
	 */
	/*
	 *	报价撤销
	 *	@return		0=本次物理撤单已发送；1=AlreadyPending（此前撤单仍在途，本次未重复发送）；
	 *				<0=同步失败（未进入在途）。适配器据 1 保持双层在途闩锁，丢终态时保守冻结。
	 */
	virtual int quoteAction(WTSEntrustAction* action) { return -1; }

	/*
	 *	查询账户信息
	 */
	virtual int queryAccount() { return -1; }

	/*
	 *	查询持仓信息
	 */
	virtual int queryPositions() { return -1; }

	/*
	 *	查询所有订单
	 */
	virtual int queryOrders() { return -1; }

	/*
	 *	查询成交明细
	 */
	virtual int	queryTrades() { return -1; }

	/*
	 *	查询结算单
	 */
	virtual int querySettlement(uint32_t uDate){ return 0; }

	/*
	 *	询价回应报价插入（RFQ Response，2026-12-21 P1）
	 *	@bidEntrust / @askEntrust	双边回应报价（BusinessType = BT_FORQUOTE）
	 *	@rfqId						柜台原始询价号（CTP ForQuoteSysID / Esunny EnquiryNo）
	 *	默认失败关闭（return -1）：未显式覆写并验证的柜台不得发出无询价号的假回应
	 */
	virtual int quoteInsertRfq(WTSEntrust* /*bidEntrust*/, WTSEntrust* /*askEntrust*/, const char* /*rfqId*/)
	{ return -1; }

};

NS_WTP_END

//获取IDataMgr的函数指针类型
typedef wtp::ITraderApi* (*FuncCreateTrader)();
typedef void(*FuncDeleteTrader)(wtp::ITraderApi* &trader);
