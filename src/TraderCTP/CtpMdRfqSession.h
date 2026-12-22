/*!
 * \file CtpMdRfqSession.h
 * \brief CTP MD 询价订阅专用会话（D/C 商所等 MD 下发询价通道）
 *
 * 设计要点：
 *  - 独立于 TraderCTP 的 TD SPI（避免双继承 CThostFtdcMdSpi/TraderSpi 回调同名冲突）；
 *  - 独立于 ParserCTP 的 MD 实例与 .con 流目录（避免流文件冲突，同时可在 HFT/UFT 任意
 *    持有 TraderCTP 的场景直接把询价上抛到本 Trader 的 ITraderSpi::onRtnRfq）；
 *  - 默认不创建（由 TraderCTP 参数 md_rfq_enabled=true 且 md_rfq_front 非空才启动）；
 *  - 不调用 m_sink->onLoginResult/handleEvent，绝不污染 TD 登录与通道状态；
 *  - 分批限速订阅（默认 1 批/秒）、支持订阅流控重试、重连自动重订阅、空合约列表延迟重试、
 *    定期重订阅覆盖盘中新上市合约；stop() 幂等、条件变量即时唤醒、无锁外 Release 死锁。
 */
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../API/CTP6.3.15/ThostFtdcMdApi.h"
#include "../Includes/WTSTypes.h"
#include "../Share/DLLHelper.hpp"

struct CtpMdRfqInstrument
{
    std::string nativeCode;   // 柜台原生合约代码（如 m2605-C-3000、AP610C...）
    std::string exchg;        // 交易所代码
    std::string product;      // 品种代码（用于 md_rfq_products 过滤）
    bool        isOption = false;
};

struct CtpMdRfqSessionConfig
{
    std::vector<std::string> fronts;            // MD 前置地址列表
    std::string broker;
    std::string user;
    std::string pass;
    std::string flowDir;                        // 独立流目录（建议 <TD flow>/md_rfq/）
    std::string binDir;                         // 可执行文件 bin 目录（由调用方经 getBinDir() 传入，避免重复包含 ModuleHelper.hpp）
    std::string module = "thostmduserapi_se";   // MD API 动态库名

    std::vector<std::string> exchanges;         // 枚举订阅的交易所（默认 DCE/CZCE）
    std::vector<std::string> products;          // 品种过滤（空 = 不过滤；支持 "m" 或 "DCE.m"）
    std::vector<std::string> explicitInstruments;   // 显式原生合约列表（非空时替代交易所枚举）
    bool optionsOnly = false;                   // 仅订阅期权合约

    int batchSize = 1000;                       // 单批合约数 [1, 2000]
    int batchIntervalMs = 1000;                 // 批次间隔 ms（默认 1s 遵守 CTP 流控）
    int emptyListRetryMs = 2000;                // 合约列表为空时重试间隔 ms
    int subRetryMax = 3;                        // 单批订阅返回非 0 时的最大额外重试次数
    int subRetryIntervalMs = 1000;              // 单批订阅流控重试间隔 ms
    int periodicResubscribeSec = 300;           // 周期重订阅秒数（0=关闭，仅重连时重订阅）

    // 合约枚举来源（生产由 TraderCTP 注入 m_bdMgr->getContracts；允许返回空列表）
    std::function<std::vector<CtpMdRfqInstrument>(const std::string& exchg, uint32_t tradingDay)> listContracts;
    // MD 收到询价回调（所有字段已拷贝为独立字符串，可跨回调生命周期保存）
    std::function<void(const std::string& exchg, const std::string& instId,
        const std::string& forQuoteSysId, const std::string& tradingDay)> onRfq;
    // 日志回调
    std::function<void(wtp::WTSLogLevel ll, const std::string& msg)> log;
    // 测试注入工厂；为空时通过 DLLHelper 加载 module 并调用 CreateFtdcMdApi
    std::function<CThostFtdcMdApi*(const std::string& flowPath)> apiFactory;
};

class CtpMdRfqSession : public CThostFtdcMdSpi
{
public:
    explicit CtpMdRfqSession(const CtpMdRfqSessionConfig& cfg);
    ~CtpMdRfqSession();

    bool init();
    void start();
    void stop();    // 幂等

    bool isLoggedIn() const
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        return m_loggedIn;
    }

    // CThostFtdcMdSpi
    void OnFrontConnected() override;
    void OnFrontDisconnected(int nReason) override;
    void OnRspUserLogin(CThostFtdcRspUserLoginField* pRspUserLogin,
        CThostFtdcRspInfoField* pRspInfo, int nRequestID, bool bIsLast) override;
    void OnRspUserLogout(CThostFtdcUserLogoutField* pUserLogout,
        CThostFtdcRspInfoField* pRspInfo, int nRequestID, bool bIsLast) override;
    void OnRspSubForQuoteRsp(CThostFtdcSpecificInstrumentField* pSpecificInstrument,
        CThostFtdcRspInfoField* pRspInfo, int nRequestID, bool bIsLast) override;
    void OnRspError(CThostFtdcRspInfoField* pRspInfo, int nRequestID, bool bIsLast) override;
    void OnRtnForQuoteRsp(CThostFtdcForQuoteRspField* pForQuoteRsp) override;

private:
    void workerLoop();
    void reqUserLogin();
    std::vector<std::string> collectInstruments(uint32_t tradingDay) const;
    void logMsg(wtp::WTSLogLevel ll, const std::string& msg) const;
    bool waitInterruptible(int ms, uint64_t epoch);  // true=继续（超时唤醒且会话有效）；false=停止/重连

    CtpMdRfqSessionConfig m_cfg;

    mutable std::mutex m_mtx;
    std::condition_variable m_cv;
    std::atomic<bool> m_stopped{false};
    bool m_loggedIn = false;
    uint64_t m_loginEpoch = 0;
    uint32_t m_tradingDay = 0;
    int m_reqId = 0;                    // 仅 MD SPI 回调线程（OnFrontConnected）递增

    std::atomic<CThostFtdcMdApi*> m_api{nullptr};   // 仅 init 创建、stop 释放；持锁外调用 API
    DllHandle m_hMdLib = nullptr;
    std::thread m_worker;
};
