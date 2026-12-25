#pragma once

#include "../Includes/WTSTypes.h"
#include "../Includes/ITraderApi.h"
#include "../Includes/WTSCollection.hpp"

#include "../Share/StdUtils.hpp"
#include "../Share/DLLHelper.hpp"
#include "../Share/WtKVCache.hpp"

#include "../API/API_V1.0.1.19/DstarTradeApi.h"
#include "../API/API_V1.0.1.19/DstarTradeApiStruct.h"

#include "UdpClient.h"
#include "EsunnyQuoteState.h"
#include "EsunnyOrderTracker.h"


#include <unordered_map>
#include <unordered_set>
#include <deque>
#include <queue>
#include <memory>
#include <mutex>
#include <atomic>
#include <condition_variable>
#include <algorithm>

USING_NS_WTP;

class TraderEsunny :public ITraderApi, public IDstarTradeSpi
{
public:
    TraderEsunny();
	virtual ~TraderEsunny();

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

	//ITraderApi接口
public:
	virtual bool init(WTSVariant* params) override;

	virtual void release() override;

	virtual void registerSpi(ITraderSpi* listener) override;

	virtual bool makeEntrustID(char* buffer, int length) override;


	virtual void connect() override;

	virtual void disconnect() override;

	virtual bool isConnected() override;

	virtual int login(const char* user, const char* pass, const char* productInfo) override;

	virtual int logout() override;

	virtual int orderInsert(WTSEntrust* eutrust) override;

	virtual int orderAction(WTSEntrustAction* action) override;

	virtual int quoteInsert(WTSEntrust* bidEntrust, WTSEntrust* askEntrust) override;

	// P3: RFQ 回应报价——将询价号按字符串原样拷贝至 EnquiryNo（严禁按整数解析）
	virtual int quoteInsertRfq(WTSEntrust* bidEntrust, WTSEntrust* askEntrust, const char* rfqId) override;

	virtual int quoteAction(WTSEntrustAction* action) override;

	virtual int queryAccount() override;

	virtual int queryPositions() override;

	virtual int queryOrders() override;

	virtual int queryTrades() override;

	virtual int querySettlement(uint32_t uDate) override;

    

	//启明星V10交易接口实现
public:
    ///客户端与接口通信连接断开
    virtual void OnFrontDisconnected() override;

    ///错误应答
    virtual void OnRspError(DstarApiErrorCodeType nErrorCode)  override;

    ///登录请求响应,错误码为0说明用户登录成功。
    virtual void OnRspUserLogin(const DstarApiRspLoginField* pRspUserLogin) override;

    // 密码修改应答
    virtual void OnRspPwdMod(const DstarApiRspPwdModField* pRspPwdModField) override;

    ///提交信息响应
    virtual void OnRspSubmitInfo(const DstarApiRspSubmitInfoField* pRspSubmitInfo) override;

    ///合约信息响应
    virtual void OnRspContract(const DstarApiContractField* pContract) override;

    ///组合合约信息响应
    virtual void OnRspCmbContract(const DstarApiCmbContractField* pCmbContract) override;

    ///席位信息响应
    virtual void OnRspSeat(const DstarApiSeatField* pSeat) override;

    ///手续费参数响应
    virtual void OnRspTrdFeeParam(const DstarApiTrdFeeParamField* pFeeParam) override;

    ///保证金参数响应
    virtual void OnRspTrdMarParam(const DstarApiTrdMarParamField* pMarParam) override;

    ///交易权限响应
    virtual void OnRspTradeRight(const DstarApiTradeRightField* pTradeRight) override;

    ///客户品种白名单响应
    virtual void OnRspAccountCommList(const DstarApiAccountCommListField* pAccountCommList) override;

    ///市场状态信息响应
    virtual void OnRspTrdExchangeState(const DstarApiTrdExchangeStateField* pTrdExchangeState) override;

    ///资金快照响应
    virtual void OnRspFund(const DstarApiFundField* pFund) override;

    ///昨持仓快照响应
    virtual void OnRspPrePosition(const DstarApiPrePositionField* pPrePosition) override;

    ///实时持仓快照响应
    virtual void OnRspPosition(const DstarApiPositionField* pPosition) override;

    ///委托响应
    virtual void OnRspOrder(const DstarApiOrderField* pOrder) override;

    ///报价响应
    virtual void OnRspOffer(const DstarApiOfferField* pOffer) override;

    ///成交响应
    virtual void OnRspMatch(const DstarApiMatchField* pMatch) override;

    ///出入金响应
    virtual void OnRspCashInOut(const DstarApiCashInOutField* pCashInOut) override;

    ///API准备就绪,用户只有收到此就绪通知时才能进行后续的操作
    ///@param nSerialId 数据快照对应的流号,如果依据快照数据计算,使用该流号之后的数据
    virtual void OnApiReady(const DstarApiSerialIdType nSerialId) override;

    ///UDP认证请求响应,错误码为0说明认证成功。
    virtual void OnRspUdpAuth(const DstarApiRspUdpAuthField* pRspUdpAuth) override;

    ///报单应答
    virtual void OnRspOrderInsert(const DstarApiRspOrderInsertField* pOrderInsert) override;

    ///报价应答
    virtual void OnRspOfferInsert(const DstarApiRspOfferInsertField* pOfferInsert) override;

    ///撤单应答
    virtual void OnRspOrderDelete(const DstarApiRspOrderDeleteField* pOrderDelete) override;

    ///最新请求号应答
    virtual void OnRspLastReqId(const DstaApiRspLastReqIdField* pLastReqId) override;

    // 密码修改通知（收到此通知后API会主动断开连接）
    virtual void OnRtnPwdMod(const DstarApiPwdModField* pPwdModField) override;

    ///委托通知 (撤单失败时返回委托通知,委托状态不变,包含撤单失败的错误码)
    virtual void OnRtnOrder(const DstarApiOrderField* pOrder) override;

    ///成交通知
    virtual void OnRtnMatch(const DstarApiMatchField* pMatch) override;

    ///出入金通知
    virtual void OnRtnCashInOut(const DstarApiCashInOutField* pCashInOut) override;

    ///报价通知 (撤单失败时返回报价通知,报价状态不变,包含撤单失败的错误码)
    virtual void OnRtnOffer(const DstarApiOfferField* pOffer) override;

    ///询价通知
    virtual void OnRtnEnquiry(const DstarApiEnquiryField* pEnquiry) override;

    ///市场状态通知
    virtual void OnRtnTrdExchangeState(const DstarApiTrdExchangeStateField* pTrdExchangeState) override;

    ///浮盈通知
    virtual void OnRtnPosiProfit(const DstarApiPosiProfitField* pPosiProfit) override;

    ///席位信息通知
    virtual void OnRtnSeat(const DstarApiSeatField* pSeat) override;

    ///交易权限通知 (当添加或者修改某个品种交易权限时，会推送此通知)
    virtual void OnRtnTradeRight(const DstarApiTradeRightField* pTradeRight) override;

    ///交易权限删除通知 (当删除某个品种交易权限时，会推送此通知)
    virtual void OnRtnTradeRightDel(const DstarApiTradeRightDelField* pTradeRightDel) override;

    ///实时持仓查询响应(当bLast为true时, pPosition有可能为NULL)
    virtual void OnRspQryPosition(const DstarApiPositionField* pPosition, bool bLast) override;

    ///资金查询响应
    virtual void OnRspQryFund(const DstarApiFundField* pFund) override;

    /*
public:
    //提交采集信息
    int SubmitSystemInfo();
    //报单
    void ReqOrderInsert(const DstarApiReqOrderInsertField* pOrder);
    //报价
    void ReqOfferInsert(const DstarApiReqOfferInsertField* pOffer);
    //新报价
    void ReqOfferInsertNew(const DstarApiReqOfferInsertNewField* pOffer);
    //撤单
    void ReqOrderDelete(const DstarApiReqOrderDeleteField* pOrder);
    //组合报单
    void ReqCmbOrderInsert(const DstarApiReqCmbOrderInsertField* pCmbOrder);
*/

private:
    void DoLogin();
    int doReqFundDirect();	//直连ReqQryFund(无网关5s节流), 用于首轮ready资金同步
    bool IsErrorRspInfo(const DstarApiRspLoginField* pRspInfo);
    int wrapPriceType(WTSPriceType priceType);
    int wrapDirectionType(WTSDirectionType dirType, WTSOffsetType offType);
    int wrapOffsetType(WTSOffsetType offType);
    int	wrapTimeCondition(WTSTimeCondition timeCond);
    int wrapActionFlag(WTSActionFlag actionFlag);

    WTSPriceType		wrapPriceType(DstarApiOrderTypeType priceType);
    WTSDirectionType	wrapDirectionType(DstarApiDirectType dirType, DstarApiOffsetType offType);
    //WTSDirectionType	wrapPosDirection(TThostFtdcPosiDirectionType dirType);
    WTSOffsetType		wrapOffsetType(DstarApiOffsetType offType);
    //WTSTimeCondition	wrapTimeCondition(TThostFtdcTimeConditionType timeCond);
    WTSOrderState		wrapOrderState(DstarApiOrderStateType orderState);

    WTSError* makeError(const DstarApiOrderField* rspInfo, WTSErroCode ec = WEC_NONE);
    WTSError* makeErrorInfo(WTSErroCode errCode, const char* msg);
    bool notifyQuoteLegReject(const esunny_quote::QuotePairSnapshot& snapshot,
                              char direct, const char* message);
    void handleQuoteOffer(const DstarApiOfferField* pOffer, esunny_quote::OfferEventSource source);
    void dispatchQuoteEvent(const esunny_quote::QuoteEvent& event,
                            const esunny_quote::QuotePairSnapshot& snapshot,
                            char orderState, uint32_t errCode,
                            const DstarApiOfferField* pOffer = nullptr);
    void pushQuoteLegOrders(const esunny_quote::QuoteEvent& event,
                            const esunny_quote::QuotePairSnapshot& snapshot,
                            char orderState, uint32_t errCode,
                            const DstarApiOfferField* pOffer);
    void reportQuoteCancelReject(const esunny_quote::QuotePairSnapshot& snapshot,
                                 uint64_t orderId, uint32_t errCode, const char* channel);
    bool isDuplicateTrade(uint32_t tradeDate, const std::string& exchg, uint64_t matchId);
    int quoteInsertImpl(WTSEntrust* bidEntrust, WTSEntrust* askEntrust, const char* rfqId);

    // 原始委托摘要: OnRspOrderInsert/OnRspOrderDelete 应答不含合约与方向字段,
    // 下单时按 Reference 缓存, 应答/回报到达后绑定 OrderId, 用于还原 WTSEntrust 与补全 action。
    struct PendingEntrust
    {
        std::string code;
        std::string exchg;
        std::string userTag;
        std::string entrustID;
        WTSDirectionType direction = WDT_LONG;
        WTSOffsetType offsetType = WOT_OPEN;
        double volume = 0;
        double price = 0;
        int64_t orderRef = 0;
        int64_t orderId = 0;
    };
    void rememberPendingEntrust(const PendingEntrust& info);
    void bindPendingOrderId(int64_t orderId, int64_t orderRef);
    bool lookupPendingEntrust(int64_t orderRef, int64_t orderId, PendingEntrust& out);
    WTSEntrust* makeEntrustFromPending(const PendingEntrust& info);
    void reportCancelReject(WTSEntrustAction* action, uint32_t errCode, const char* channel, bool isQuoteLeg);

    WTSOrderInfo* makeOrderInfo(const DstarApiOrderField* orderField);
    WTSEntrust*		makeEntrust(const DstarApiOrderField* entrustField);
    WTSTradeInfo* makeTradeInfo(const DstarApiMatchField* tradeField);
    WTSPositionItem* makePositionItem(const DstarApiPositionField* position_info, WTSDirectionType dType);
    //void	generateEntrustID(char* buffer, uint32_t orderRef);

    //void			generateEntrustID(char* buffer, uint32_t frontid, uint32_t sessionid, uint32_t orderRef);
    //bool			extractEntrustID(const char* entrustid, uint32_t& frontid, uint32_t& sessionid, uint32_t& orderRef);
    void			generateEntrustID(char* buffer, uint32_t accountIndex, uint32_t udpAuthCode, uint32_t orderRef);
    bool			extractEntrustID(const char* entrustid, uint32_t& accountIndex, uint32_t& udpAuthCode, uint32_t& orderRef);

    //提交采集信息
    int SubmitSystemInfo();
    //UDP认证
    void UdpAuth();
    //DstarApiAuthCodeType GetUdpAuthCode();

    //交易所推导: 由合约快照(ExchangeId单字符)映射为CTP风格交易所代码, 未命中返回空串(严禁回退CZCE)
    std::string getExchangeOf(const char* contractNo);
    //易盛合约代码(快照全大写AO2701) -> 框架代码(CZCE大写AP610/其余小写ao2701)
    std::string toFrameworkCode(const char* esunnyCode, const std::string& exchg);
    //框架代码 -> 易盛合约代码(统一大写)
    static std::string toEsunnyCode(const char* frameworkCode);

protected:
    ITraderSpi* m_Sink;
    IBaseDataMgr* m_bdMgr;

protected:
    //bool	extractEntrustID(const char* entrustid, uint32_t& orderRef);

    //int getContractIdx() { return m_nContractIdx; }
    //合约索引查询: 未命中返回-1并告警(不再静默返回0)
    int getContractIdx(std::string contractNo);

    DstarApiAccountIndexType GetAccountIndex() { return m_LoginInfo.AccountIndex; };
    //DstarApiAuthCodeType GetUdpAuthCode() { return m_LoginInfo.UdpAuthCode; };
    int GetUdpAuthCode() { return m_LoginInfo.UdpAuthCode; };

    //void UdpAuth();


protected:
    std::string			m_strHost;
    int					m_nPort;

    std::string              m_FrontIP;
    int                      m_FrontPort;
    std::string              m_strAccountNo;   //账号
    std::string              m_strPassWord;    //密码
    std::string              m_strAppId;       //APP ID
    std::string              m_strLicenseNo;   //软件授权号
    std::string              m_strLogPath;     //日志路径

    uint32_t					m_accountIndex;		
    uint32_t					m_udpAuthCode;	

    std::atomic<uint32_t>		m_orderRef;		//报单引用
    std::atomic<uint32_t>       client_reqid;
    std::atomic<uint32_t>       client_sequenceid;
    std::atomic<uint32_t>       m_orderID;
    int                         m_nContractIdx; //合约索引

    std::string		m_strFlowDir;
    std::string		m_strBroker;

    typedef std::queue<CommonExecuter>	QueryQue;
    uint64_t				m_lastQryTime;
    uint64_t				m_lastQryFundMs = 0;	//ReqQryFund节流戳(>=5s)
    // 首轮资金同步是否已完成(收到ReqQryFund应答并已投递onRspAccount后置true); 期间禁用5s节流
    std::atomic<bool> m_initialFundReady{false};
    uint64_t				m_lastQryPosMs = 0;		//ReqQryPosition节流戳(>=5s)
    uint32_t			m_uDate;
    uint32_t					m_lDate;
    std::unordered_map<std::string, int>m_contractIndex;
    std::unordered_map<std::string, std::string>m_mapContractExchg;	//ContractNo->交易所代码(由OnRspContract建立)
    EsunnyOrderTracker		m_orderTracker;	//报单失败通知与终态推送去重(SDK无关,有界FIFO)
    std::mutex				m_pendingMtx;
    std::unordered_map<int64_t, PendingEntrust>	m_pendingByRef;
    std::unordered_map<int64_t, int64_t>	m_orderIdToRef;
    std::deque<int64_t>			m_pendingFifo;
    std::unordered_map<std::string, DstarApiPrePositionField>m_mapPrePos;	//昨持仓快照(BOD权威源,U3.1日亏锚定可用)

    uint32_t				m_seatIndex = 1;	//席位索引(0=轮询,非0=指定; 配置seatindex)

     WTSArray* m_ayTrades;
     WTSArray* m_ayOrders;
     WTSArray* m_ayPositions;
     WTSArray* m_ayFund;
     WTSArray* m_ayQryPositions;	//按需持仓查询应答数组(与快照数组隔离)

     typedef WTSHashMap<std::string> PositionMap;
     PositionMap* m_mapPosition;

protected:
    IDstarTradeApi* m_pUserAPI;
    DstarApiRspLoginField   m_LoginInfo;
    DstarApiReqLoginField m_LoginReq;

    WrapperState				m_wrapperState;
    

    bool m_bReady;
    bool m_isUdpAuth;
    bool m_bUdpMode;

protected:
    std::string		m_strModule;
    DllHandle		m_hInstQMX;
    typedef IDstarTradeApi* (*QMXCreator)();
	typedef void (*QMXDestroyer)(IDstarTradeApi*);
   
    QMXCreator		m_funcCreator;
	QMXDestroyer    m_funcDestroyer;

    //委托单标记缓存器
    WtKVCache		m_eidCache;
    //订单标记缓存器
    WtKVCache		m_oidCache;

    // SDK-private native quote state. Reference is int64 (-1 means none), the
    // report OrderId and child Direct/OrderId mappings never leave the plugin.
    esunny_quote::State m_quoteState;

    // Bounded FIFO dedup for realtime OnRtnMatch (TradingDay, Exchange, MatchId).
    static constexpr size_t TRADE_DEDUP_CAPACITY = 8192;
    std::mutex				m_tradeDedupMtx;
    std::unordered_set<std::string>	m_tradeSeen;
    std::deque<std::string>		m_tradeFifo;


private:
    std::mutex mtx;
    std::condition_variable cv;

    // API线程绑核与运行模式(非虚私有成员, 不改vtable): 缺省-1/-1/-1安全值
    int m_cpuId = -1;
    int m_logCpuId = -1;
    int m_runMode = -1;

    // Init快照收集阶段标志与快照数组互斥锁: 防止跨轮/运行期残留累积及并发append/swap UAF
    std::atomic<bool> m_collectingInitSnapshot{false};
    std::mutex m_snapMtx;

    std::unique_ptr<TUdpClient>client_Ptr;


};
