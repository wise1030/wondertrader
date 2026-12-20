#pragma once

#include "../Includes/IParserApi.h"
#include "../Share/DLLHelper.hpp"
//#include "./TapQuote/TapQuoteAPI.h"
#include "../API/API_V1.0.1.19/DstarQuoteApi.h"
#include "../API/API_V1.0.1.19/DstarQuoteApiStruct.h"
#include "../API/API_V1.0.1.19/DstarQuoteApiError.h"
#include <map>
#include <string>
#include <cstring>
#include <cstdio>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
//using namespace std;


NS_WTP_BEGIN
class WTSTickData;
NS_WTP_END

USING_NS_WTP;

class ParserEsunny : public IParserApi, public DstarQuoteSpi
{
public:
    ParserEsunny();
    virtual ~ParserEsunny();

public:
    enum LoginStatus
    {
        LS_NOTLOGIN,
        LS_LOGINING,
        LS_LOGINED
    };

    //IQuoteParser 接口
public:
    virtual bool init(WTSVariant* config) override;

    virtual void release() override;

    virtual bool connect() override;

    virtual bool disconnect() override;

    virtual bool isConnected() override;

    virtual void subscribe(const CodeSet& vecSymbols) override;

    virtual void unsubscribe(const CodeSet& vecSymbols) override;

    virtual void registerSpi(IParserSpi* listener) override;
    


public:
    virtual void OnApiReady();
    virtual void OnDisconnect(int reasonCode);
    virtual void OnError(int reasonCode);
    virtual void OnRspCommodity(const DstarQuoteApiCommodityData* buf, bool isLast);
    virtual void OnRspContract(const char* buf, bool isLast);
    virtual void OnRtnQuote(const DstarApiQuoteData* info);

    // 将框架合约代码拆为品种与月份(按首个数字切分, 兼容 DCE 单字母品种 a2701/m2705 与双字母 ec2701/MA701)
    static bool splitContractCode(const std::string& rawCode, std::string& product, std::string& month);


private:
    /*
     *	发送登录请求
     */

    void DoLogin();
    /*
     *	订阅品种行情
     */
    void DoSubscribeMD();

    //void reconnect();

private:
    uint32_t			m_uTradingDate;
    LoginStatus			m_loginState;
    DstarQuoteApi*      m_pUserAPI;
    bool				m_bReconnect;

    std::string			m_strHost;
    int					m_nPort;
    std::string         m_strLogPath;
    std::string         m_strCommodity;


    CodeSet				m_filterSubs;
    CodeSet				m_setComms;

    bool				m_bStopped;
    bool                m_isFuture;
    int                 m_cpuId = -1;	//绑核配置(<0不绑定)

    std::atomic<bool>   m_bReady;	//实例成员(原static跨实例共享, 多行情通道时互相干扰)
    bool                m_subscribing = false;	//mtx保护: 合并OnApiReady等待期间的重复subscribe调用
    uint64_t            m_lastDiscLogMs = 0;	//断连日志/WPE_Close节流(非交易时段自动重连防抖)

private:
    std::mutex mtx;
    std::condition_variable cv;
    std::mutex m_apiMtx;	//串行化 m_pUserAPI 的 Subscribe/UnSubscribe 与 disconnect 销毁, 防UAF

   
private:
    IParserSpi* m_Sink;
    IBaseDataMgr* m_pBaseDataMgr;

    DllHandle		m_hInstYS;
    typedef DstarQuoteApi* (*YSCreator)();
	typedef void (*YSDestroyer)(DstarQuoteApi*);
	typedef const char* (*YSGetApiVersion)();
    YSCreator		m_funcCreator;
    YSDestroyer     m_funcDestroyer;
	YSGetApiVersion m_funcGetApiVersion;

    //const char* GetApiVersion();

};
