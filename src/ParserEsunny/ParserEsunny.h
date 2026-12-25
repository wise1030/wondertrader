#pragma once

#include "../Includes/IParserApi.h"
#include <unordered_map>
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
#include <vector>
//using namespace std;


NS_WTP_BEGIN
class WTSTickData;
NS_WTP_END

USING_NS_WTP;

class ParserEsunnyTestAccess;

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

    std::atomic<bool>		m_bStopped;
    bool                m_isFuture;
    int                 m_cpuId = -1;	//绑核配置(<0不绑定)

    std::atomic<bool>   m_bReady;	//实例成员(原static跨实例共享, 多行情通道时互相干扰)
    std::thread         m_subThread;	// F3: 成员线程可 join (替代局部 detach 线程防析构 UAF)
    CodeSet             m_pendingSubs;	// mtx保护: 待订阅集合 (worker 锁内 swap 批次, 原子闭合漏订阅竞态)
    bool                m_subTimeoutLogged = false;	// mtx保护: 等待 OnApiReady 超时告警只打一次节流
    uint64_t            m_lastDiscLogMs = 0;	//断连日志/WPE_Close节流(非交易时段自动重连防抖)

private:
    struct VolBaseline { uint64_t total = 0; uint32_t tradingDate = 0; bool valid = false; };
    std::mutex m_volMtx;	// 保护 m_volBaselines (不跨下游 handleQuote 持锁)
    std::unordered_map<std::string, VolBaseline> m_volBaselines;
    friend class ::ParserEsunnyTestAccess; // F3 测试注入接缝 (非虚不改变虚表)
    std::mutex mtx;
    std::condition_variable cv;
    std::mutex m_apiMtx;	//串行化 m_pUserAPI 的 Subscribe/UnSubscribe 与 disconnect 销毁, 防UAF
    std::mutex m_lifecycleMtx;	//复核加固: 串行化 init/disconnect 生命周期, 防并发双 join/重复销毁/库句柄竞争

    void cleanupResourcesLocked(); //要求已持有 m_lifecycleMtx (供 init 失败回收复用, 不重入锁)
    static bool parseQuoteTimestamp(const char* raw, size_t rawLen, uint32_t& outDate, uint32_t& outTime, uint32_t& outHhmm);

   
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
