// ============================================================================
// WtQuoteProbe — CTP 原生双边报价 (ReqQuoteInsert) 全链路抓包诊断工具
// ============================================================================
// 目的: 在动 WtUftCore L0 实现前，验证 broker 是否真支持双边报价 + 抓取
//       OnRspQuoteInsert / OnRtnQuote / OnRtnOrder / OnRtnTrade 完整字段
//
// 流程:
//   1. 连接 trader front -> Authenticate -> Login -> SettlementConfirm
//   2. 查询合约 InstrumentField (要 PriceTick / 涨跌停)
//   3. 查询深度行情 (取 LastPrice 作基准)
//   4. ReqQuoteInsert(bid=last-20*tick, ask=last+20*tick, qty=1)
//   5. 等 30s 抓所有回调
//   6. ReqQuoteAction(撤单)
//   7. 等 5s 抓回调
//   8. 退出，生成 report
//
// 编译: g++ -std=c++17 -O0 -g -fPIC QuoteProbe.cpp \
//         -I../API/CTP6.3.15 -L../API/CTP6.3.15/linux \
//         -Wl,-rpath,. -lthosttraderapi_se -lpthread \
//         -o QuoteProbe
// ============================================================================

#include "ThostFtdcTraderApi.h"
#include "ProbeCheckOnly.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// ---------- 配置 ----------
struct ProbeConfig {
    std::string front     = "tcp://180.96.49.192:59205";
    std::string broker    = "4600";
    // 2026-12-21 P0 修正：移除硬编码凭据，仅从 QP_USER/QP_PASS/QP_APPID/QP_AUTHCODE 读取
    std::string user;
    std::string pass;
    std::string appid;
    std::string authcode;
    std::string instrument= "ag2606";   // 默认合约
    std::string exchange  = "SHFE";
    double      lastPrice = 0.0;        // QP_PRICE 仅主动模式使用；只读行情快照存于 SPI 锁内
    double      priceTick = 1.0;
    int         tickOffset= 20;         // bid/ask 偏移 tick 数
    int         qty       = 1;
    wt_probe::ProbeMode mode = wt_probe::ProbeMode::CheckOnly;  // 默认只读；--active 才进入主动模式
    int         listenSec = 10;         // --check-only 下行情就绪后监听 OnRtnForQuoteRsp 秒数
};

static ProbeConfig g_cfg;
static std::mutex   g_logMtx;
static std::ofstream g_logFile;

static void plog(const char* tag, const std::string& msg) {
    std::lock_guard<std::mutex> lk(g_logMtx);
    auto now = std::chrono::system_clock::now();
    auto t   = std::chrono::system_clock::to_time_t(now);
    auto ms  = std::chrono::duration_cast<std::chrono::milliseconds>(
                   now.time_since_epoch()).count() % 1000;
    char ts[32];
    std::tm tmv{};
    localtime_r(&t, &tmv);
    std::snprintf(ts, sizeof(ts), "%02d:%02d:%02d.%03d",
                  tmv.tm_hour, tmv.tm_min, tmv.tm_sec, (int)ms);
    std::fprintf(stdout, "[%s][%-22s] %s\n", ts, tag, msg.c_str());
    std::fflush(stdout);
    if (g_logFile.is_open()) {
        g_logFile << "[" << ts << "][" << tag << "] " << msg << "\n";
        g_logFile.flush();
    }
}

#define PLOG(tag, fmt, ...) do { \
    char buf[2048]; std::snprintf(buf, sizeof(buf), fmt, ##__VA_ARGS__); \
    plog(tag, buf); \
} while (0)

// ============================================================================
// SPI 实现
// ============================================================================
class QuoteProbeSpi : public CThostFtdcTraderSpi {
public:
    CThostFtdcTraderApi* m_api = nullptr;
    std::atomic<int> m_reqId{0};
    std::atomic<bool> m_logged{false};
    std::atomic<bool> m_settled{false};
    std::atomic<bool> m_instReady{false};
    std::atomic<bool> m_dmReady{false};
    std::atomic<bool> m_quoteSent{false};
    std::atomic<bool> m_done{false};
    int m_qryForQuoteRet = -999;

    int    m_frontId   = 0;
    int    m_sessionId = 0;
    char   m_orderRefBid[16] = {0};
    char   m_orderRefAsk[16] = {0};
    char   m_quoteSysID[32]  = {0};
    char   m_quoteExchgID[16]= {0};

    // P0: --check-only 只读预检状态与硬门禁（回调线程与主线程通过 m_stateMtx 同步）
    wt_probe::ProbeCheckOnlyGuard m_guard{g_cfg.mode};
    std::mutex m_stateMtx;
    wt_probe::CheckOnlyReport m_report;
    std::atomic<int> m_qryForQuoteRows{0};
    std::atomic<uint64_t> m_tdForQuoteRspCount{0};
    std::atomic<bool> m_qryForQuoteSent{false};
    std::atomic<bool> m_loginFailed{false};
    std::chrono::steady_clock::time_point m_listenStart{};
    std::string m_tradingDay;
    double m_lastPrice = 0.0;
    double m_priceTick = 1.0;
    bool m_reportPrinted = false;
    bool m_instFound = false;

    int nextReqId() { return ++m_reqId; }

    void dumpCheckOnlyReport(int actualListenSec) {
        wt_probe::CheckOnlyReport snap;
        {
            std::lock_guard<std::mutex> lk(m_stateMtx);
            if (g_cfg.mode != wt_probe::ProbeMode::CheckOnly || m_reportPrinted) return;
            m_reportPrinted = true;
            m_report.gateway = "CTP";
            m_report.loginOk = m_logged.load();
            m_report.tradeDate = m_tradingDay;
            char acct[96];
            std::snprintf(acct, sizeof(acct), "FrontID=%d SessionID=%d", m_frontId, m_sessionId);
            m_report.accountOrFront = acct;
            m_report.instrument = g_cfg.instrument;
            m_report.exchange = g_cfg.exchange;
            m_report.instrumentFound = m_instFound;
            m_report.priceTick = m_priceTick;
            m_report.qryForQuoteRet = m_qryForQuoteRet;
            m_report.mutatingRequestsSent = 0;
            m_report.blockedMutatingAttempts = m_guard.blockedAttempts();
            m_report.listenSec = actualListenSec;
            snap = m_report;
        }
        snap.qryForQuoteRows = m_qryForQuoteRows.load();
        snap.tdForQuoteRspCount = m_tdForQuoteRspCount.load();
        const std::string txt = wt_probe::FormatCheckOnlyReport(snap);
        PLOG("CHECK-ONLY", "\n%s", txt.c_str());
    }

    void finishCheckOnly(int actualListenSec = 0) {
        if (g_cfg.mode != wt_probe::ProbeMode::CheckOnly || m_done.load()) return;
        dumpCheckOnlyReport(actualListenSec);
        m_done = true;
    }

    // ---------- 连接 / 认证 ----------
    void OnFrontConnected() override {
        PLOG("OnFrontConnected", "trader front connected, sending Authenticate");
        CThostFtdcReqAuthenticateField req{};
        wt_probe::CopyField(req.BrokerID, g_cfg.broker);
        wt_probe::CopyField(req.UserID,   g_cfg.user);
        wt_probe::CopyField(req.AppID,    g_cfg.appid);
        wt_probe::CopyField(req.AuthCode, g_cfg.authcode);
        int r = m_api->ReqAuthenticate(&req, nextReqId());
        PLOG("ReqAuthenticate", "sent ret=%d", r);
    }

    void OnFrontDisconnected(int reason) override {
        PLOG("OnFrontDisconnected", "reason=0x%x", reason);
    }

    void OnRspAuthenticate(CThostFtdcRspAuthenticateField* rsp,
                           CThostFtdcRspInfoField* info,
                           int rid, bool isLast) override {
        if (info && info->ErrorID != 0) {
            PLOG("OnRspAuthenticate", "ERROR id=%d msg=%s", info->ErrorID, info->ErrorMsg);
            if (g_cfg.mode == wt_probe::ProbeMode::CheckOnly) {
                m_loginFailed = true;
                m_done = true;
            }
            return;
        }
        PLOG("OnRspAuthenticate", "OK, sending Login");
        CThostFtdcReqUserLoginField req{};
        wt_probe::CopyField(req.BrokerID, g_cfg.broker);
        wt_probe::CopyField(req.UserID,   g_cfg.user);
        wt_probe::CopyField(req.Password, g_cfg.pass);
        int r = m_api->ReqUserLogin(&req, nextReqId());
        PLOG("ReqUserLogin", "sent ret=%d", r);
    }

    void OnRspUserLogin(CThostFtdcRspUserLoginField* rsp,
                        CThostFtdcRspInfoField* info,
                        int rid, bool isLast) override {
        if (info && info->ErrorID != 0) {
            PLOG("OnRspUserLogin", "ERROR id=%d msg=%s", info->ErrorID, info->ErrorMsg);
            if (g_cfg.mode == wt_probe::ProbeMode::CheckOnly) {
                m_loginFailed = true;
                m_done = true;
            }
            return;
        }
        {
            std::lock_guard<std::mutex> lk(m_stateMtx);
            m_frontId   = rsp->FrontID;
            m_sessionId = rsp->SessionID;
            m_tradingDay = rsp->TradingDay;
            // 结算单确认属于柜台会话状态写入，显式记录到报告（独立账号/授权窗口执行）
            m_report.settlementConfirmSent = true;
        }
        PLOG("OnRspUserLogin", "OK FrontID=%d SessionID=%d MaxOrderRef=%s TradingDay=%s",
             rsp->FrontID, rsp->SessionID, rsp->MaxOrderRef, rsp->TradingDay);
        m_logged = true;

        CThostFtdcSettlementInfoConfirmField req{};
        wt_probe::CopyField(req.BrokerID,   g_cfg.broker);
        wt_probe::CopyField(req.InvestorID, g_cfg.user);
        int r = m_api->ReqSettlementInfoConfirm(&req, nextReqId());
        PLOG("ReqSettlementConfirm", "session handshake write, sent ret=%d", r);
    }

    void OnRspSettlementInfoConfirm(CThostFtdcSettlementInfoConfirmField* rsp,
                                    CThostFtdcRspInfoField* info,
                                    int rid, bool isLast) override {
        if (info && info->ErrorID != 0) {
            PLOG("OnRspSettlementConfirm", "ERROR id=%d msg=%s", info->ErrorID, info->ErrorMsg);
        } else {
            PLOG("OnRspSettlementConfirm", "OK");
        }
        m_settled = true;
        CThostFtdcQryInstrumentField req{};
        wt_probe::CopyField(req.InstrumentID, g_cfg.instrument);
        wt_probe::CopyField(req.ExchangeID,   g_cfg.exchange);
        int r = m_api->ReqQryInstrument(&req, nextReqId());
        PLOG("ReqQryInstrument", "sent ret=%d code=%s", r, g_cfg.instrument.c_str());
    }

    void OnRspQryInstrument(CThostFtdcInstrumentField* rsp,
                            CThostFtdcRspInfoField* info,
                            int rid, bool isLast) override {
        if (rsp) {
            {
                std::lock_guard<std::mutex> lk(m_stateMtx);
                m_instFound = true;
                m_priceTick = rsp->PriceTick;
                m_report.volumeMultiple = rsp->VolumeMultiple;
            }
            PLOG("OnRspQryInstrument",
                 "code=%s exch=%s tick=%.4f MaxLimitOrderVol=%d volMult=%d",
                 rsp->InstrumentID, rsp->ExchangeID, rsp->PriceTick,
                 rsp->MaxLimitOrderVolume, rsp->VolumeMultiple);
        }
        if (isLast) {
            m_instReady = true;
            CThostFtdcQryDepthMarketDataField req{};
            wt_probe::CopyField(req.InstrumentID, g_cfg.instrument);
            int r = m_api->ReqQryDepthMarketData(&req, nextReqId());
            PLOG("ReqQryDepthMarketData", "sent ret=%d", r);
        }
    }

    void OnRspQryDepthMarketData(CThostFtdcDepthMarketDataField* rsp,
                                 CThostFtdcRspInfoField* info,
                                 int rid, bool isLast) override {
        if (rsp) {
            {
                std::lock_guard<std::mutex> lk(m_stateMtx);
                m_lastPrice = rsp->LastPrice;
                m_report.limitUp = rsp->UpperLimitPrice;
                m_report.limitDown = rsp->LowerLimitPrice;
            }
            PLOG("OnRspQryDepthMarketData",
                 "code=%s LastPrice=%.2f Bid1=%.2f Ask1=%.2f UpLimit=%.2f DnLimit=%.2f",
                 rsp->InstrumentID, rsp->LastPrice, rsp->BidPrice1, rsp->AskPrice1,
                 rsp->UpperLimitPrice, rsp->LowerLimitPrice);
        }
        if (isLast) {
            m_dmReady = true;
            if (g_cfg.mode == wt_probe::ProbeMode::CheckOnly) {
                // 只读预检：仅查询 TD 询价并标记监听起点，由主线程统一计时，不派生 detached 线程
                CThostFtdcQryForQuoteField qry{};
                wt_probe::CopyField(qry.BrokerID, g_cfg.broker);
                wt_probe::CopyField(qry.InvestorID, g_cfg.user);
                wt_probe::CopyField(qry.InstrumentID, g_cfg.instrument);
                wt_probe::CopyField(qry.ExchangeID, g_cfg.exchange);
                const int ret = m_api->ReqQryForQuote(&qry, nextReqId());
                {
                    std::lock_guard<std::mutex> lk(m_stateMtx);
                    m_qryForQuoteRet = ret;
                }
                PLOG("ReqQryForQuote", "CHECK-ONLY read-only query ret=%d", ret);
                m_listenStart = std::chrono::steady_clock::now();
                m_qryForQuoteSent = true;
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            const char* mode = std::getenv("QP_MODE");
            if (mode && std::string(mode) == "order") {
                sendOrder();
            } else {
                sendQuote();
            }
        }
    }

    // ---------- P0: TD 询价查询应答与询价推送观测（只读） ----------
    void OnRspQryForQuote(CThostFtdcForQuoteField* rsp,
                          CThostFtdcRspInfoField* info,
                          int rid, bool isLast) override {
        if (info && info->ErrorID != 0) {
            PLOG("OnRspQryForQuote", "ERROR id=%d msg=%s", info->ErrorID, info->ErrorMsg);
        } else if (rsp) {
            ++m_qryForQuoteRows;
            PLOG("OnRspQryForQuote", "code=%s ForQuoteRef=%s Status=%c Date=%s Time=%s",
                 rsp->InstrumentID, rsp->ForQuoteRef, rsp->ForQuoteStatus, rsp->InsertDate, rsp->InsertTime);
        }
        (void)rid; (void)isLast;
    }

    void OnRtnForQuoteRsp(CThostFtdcForQuoteRspField* rsp) override {
        if (!rsp) return;
        ++m_tdForQuoteRspCount;
        PLOG("OnRtnForQuoteRsp", "TD channel RFQ: code=%s.%s ForQuoteSysID=%s Time=%s ActionDay=%s",
             rsp->ExchangeID, rsp->InstrumentID, rsp->ForQuoteSysID, rsp->ForQuoteTime, rsp->ActionDay);
    }

    // ---------- 普通限价单 (ReqOrderInsert) ----------
    // 用来对比交易角色: Quote 路径需要 SHFE 做市商角色, Order 路径只需要普通投机交易角色
    void sendOrder() {
        if (!m_guard.Check(wt_probe::MutatingVerb::OrderInsert)) {
            PLOG("CHECK-ONLY", "BLOCKED ReqOrderInsert in --check-only mode");
            finishCheckOnly(0);
            return;
        }
        if (m_quoteSent) return;
        double lastPrice = 0.0, priceTick = 1.0;
        {
            std::lock_guard<std::mutex> lk(m_stateMtx);
            lastPrice = m_lastPrice;
            priceTick = m_priceTick;
        }
        if (lastPrice <= 0) {
            PLOG("sendOrder", "ERROR: lastPrice=0, abort");
            m_done = true;
            return;
        }
        double bidPrice = lastPrice - g_cfg.tickOffset * priceTick;

        CThostFtdcInputOrderField req{};
        wt_probe::CopyField(req.BrokerID,    g_cfg.broker);
        wt_probe::CopyField(req.InvestorID,  g_cfg.user);
        wt_probe::CopyField(req.UserID,      g_cfg.user);
        wt_probe::CopyField(req.InstrumentID,g_cfg.instrument);
        wt_probe::CopyField(req.ExchangeID,  g_cfg.exchange);

        int oref = nextReqId() + 2000;
        std::snprintf(req.OrderRef, sizeof(req.OrderRef), "%d", oref);
        std::snprintf(m_orderRefBid, sizeof(m_orderRefBid), "%d", oref);

        req.OrderPriceType    = THOST_FTDC_OPT_LimitPrice;
        req.Direction         = THOST_FTDC_D_Buy;
        req.CombOffsetFlag[0] = THOST_FTDC_OF_Open;
        req.CombHedgeFlag[0]  = THOST_FTDC_HF_Speculation;
        req.LimitPrice        = bidPrice;
        req.VolumeTotalOriginal = g_cfg.qty;
        req.TimeCondition     = THOST_FTDC_TC_GFD;
        req.VolumeCondition   = THOST_FTDC_VC_AV;
        req.MinVolume         = 1;
        req.ContingentCondition = THOST_FTDC_CC_Immediately;
        req.ForceCloseReason  = THOST_FTDC_FCC_NotForceClose;
        req.IsAutoSuspend     = 0;

        PLOG("ReqOrderInsert",
             "code=%s OrderRef=%s BUY %d@%.2f (last=%.2f tick=%.4f off=%d)",
             g_cfg.instrument.c_str(), req.OrderRef,
             req.VolumeTotalOriginal, req.LimitPrice,
             lastPrice, priceTick, g_cfg.tickOffset);

        int r = m_api->ReqOrderInsert(&req, nextReqId());
        PLOG("ReqOrderInsert", "API ret=%d", r);
        m_quoteSent = true;

        // 5 秒后结束 (普通单不撤, 看回报状态就行)
        std::thread([this]() {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            m_done = true;
        }).detach();
    }

    // ---------- 双边报价插入 ----------
    void sendQuote() {
        if (!m_guard.Check(wt_probe::MutatingVerb::QuoteInsert)) {
            PLOG("CHECK-ONLY", "BLOCKED ReqQuoteInsert in --check-only mode");
            finishCheckOnly(0);
            return;
        }
        if (m_quoteSent) return;
        double lastPrice = 0.0, priceTick = 1.0;
        {
            std::lock_guard<std::mutex> lk(m_stateMtx);
            lastPrice = m_lastPrice;
            priceTick = m_priceTick;
        }
        if (lastPrice <= 0) {
            PLOG("sendQuote", "ERROR: lastPrice=0, abort");
            m_done = true;
            return;
        }

        double bidPrice = lastPrice - g_cfg.tickOffset * priceTick;
        double askPrice = lastPrice + g_cfg.tickOffset * priceTick;

        CThostFtdcInputQuoteField req{};
        wt_probe::CopyField(req.BrokerID,   g_cfg.broker);
        wt_probe::CopyField(req.InvestorID, g_cfg.user);
        wt_probe::CopyField(req.UserID,     g_cfg.user);
        wt_probe::CopyField(req.InstrumentID, g_cfg.instrument);
        wt_probe::CopyField(req.ExchangeID,   g_cfg.exchange);

        int qref = nextReqId() + 1000;  // 远离 reqid
        std::snprintf(req.QuoteRef, sizeof(req.QuoteRef), "%d", qref);
        std::snprintf(m_orderRefBid, sizeof(m_orderRefBid), "%d", qref);
        std::snprintf(m_orderRefAsk, sizeof(m_orderRefAsk), "%d", qref);

        req.BidPrice  = bidPrice;
        req.BidVolume = g_cfg.qty;
        req.BidOffsetFlag = THOST_FTDC_OF_Open;
        req.BidHedgeFlag  = THOST_FTDC_HF_Speculation;

        req.AskPrice  = askPrice;
        req.AskVolume = g_cfg.qty;
        req.AskOffsetFlag = THOST_FTDC_OF_Open;
        req.AskHedgeFlag  = THOST_FTDC_HF_Speculation;

        PLOG("ReqQuoteInsert",
             "code=%s QuoteRef=%s BID %d@%.2f ASK %d@%.2f (last=%.2f tick=%.4f off=%d)",
             g_cfg.instrument.c_str(), req.QuoteRef,
             req.BidVolume, req.BidPrice, req.AskVolume, req.AskPrice,
             lastPrice, priceTick, g_cfg.tickOffset);

        int r = m_api->ReqQuoteInsert(&req, nextReqId());
        PLOG("ReqQuoteInsert", "API ret=%d", r);
        m_quoteSent = true;

        // 30 秒后撤单
        std::thread([this]() {
            std::this_thread::sleep_for(std::chrono::seconds(30));
            sendQuoteAction();
        }).detach();
    }

    // ---------- 双边报价撤单 ----------
    void sendQuoteAction() {
        if (!m_guard.Check(wt_probe::MutatingVerb::QuoteAction)) {
            PLOG("CHECK-ONLY", "BLOCKED ReqQuoteAction in --check-only mode");
            finishCheckOnly(0);
            return;
        }
        if (m_quoteSysID[0] == 0) {
            PLOG("sendQuoteAction", "WARN: QuoteSysID not yet captured, retry in 2s");
            std::this_thread::sleep_for(std::chrono::seconds(2));
            if (m_quoteSysID[0] == 0) {
                PLOG("sendQuoteAction", "ERROR: still no QuoteSysID, skip cancel");
                std::this_thread::sleep_for(std::chrono::seconds(5));
                m_done = true;
                return;
            }
        }
        CThostFtdcInputQuoteActionField req{};
        wt_probe::CopyField(req.BrokerID,   g_cfg.broker);
        wt_probe::CopyField(req.InvestorID, g_cfg.user);
        wt_probe::CopyField(req.UserID,     g_cfg.user);
        wt_probe::CopyField(req.InstrumentID, g_cfg.instrument);
        wt_probe::CopyField(req.ExchangeID,   m_quoteExchgID[0] ? std::string(m_quoteExchgID) : g_cfg.exchange);
        wt_probe::CopyField(req.QuoteSysID,   std::string(m_quoteSysID));
        req.ActionFlag = THOST_FTDC_AF_Delete;
        {
            std::lock_guard<std::mutex> lk(m_stateMtx);
            req.FrontID    = m_frontId;
            req.SessionID  = m_sessionId;
        }
        wt_probe::CopyField(req.QuoteRef,   std::string(m_orderRefBid));

        PLOG("ReqQuoteAction", "cancel QuoteSysID=%s exch=%s",
             req.QuoteSysID, req.ExchangeID);
        int r = m_api->ReqQuoteAction(&req, nextReqId());
        PLOG("ReqQuoteAction", "API ret=%d", r);

        std::thread([this]() {
            std::this_thread::sleep_for(std::chrono::seconds(5));
            m_done = true;
        }).detach();
    }

    // ---------- 双边报价回报 ----------
    void OnRspQuoteInsert(CThostFtdcInputQuoteField* rsp,
                          CThostFtdcRspInfoField* info,
                          int rid, bool isLast) override {
        if (info && info->ErrorID != 0) {
            PLOG("OnRspQuoteInsert",
                 "REJECTED id=%d msg=%s QuoteRef=%s code=%s",
                 info->ErrorID, info->ErrorMsg,
                 rsp ? rsp->QuoteRef : "?", rsp ? rsp->InstrumentID : "?");
        } else {
            PLOG("OnRspQuoteInsert", "OK QuoteRef=%s rid=%d isLast=%d",
                 rsp ? rsp->QuoteRef : "?", rid, isLast);
        }
    }

    void OnErrRtnQuoteInsert(CThostFtdcInputQuoteField* rsp,
                             CThostFtdcRspInfoField* info) override {
        PLOG("OnErrRtnQuoteInsert",
             "id=%d msg=%s QuoteRef=%s code=%s",
             info ? info->ErrorID : 0,
             info ? info->ErrorMsg : "?",
             rsp ? rsp->QuoteRef : "?", rsp ? rsp->InstrumentID : "?");
    }

    void OnRtnQuote(CThostFtdcQuoteField* q) override {
        if (!q) return;
        // 捕获 QuoteSysID 用于撤单
        if (m_quoteSysID[0] == 0 && q->QuoteSysID[0] != 0) {
            wt_probe::CopyField(m_quoteSysID, wt_probe::SdkText(q->QuoteSysID, sizeof(q->QuoteSysID)));
            wt_probe::CopyField(m_quoteExchgID, wt_probe::SdkText(q->ExchangeID, sizeof(q->ExchangeID)));
        }
        PLOG("OnRtnQuote",
             "code=%s QuoteRef=%s SysID=%s Status=%c(%s) StatusMsg='%s' "
             "BID %d@%.2f BidOrdSysID=%s Ask %d@%.2f AskOrdSysID=%s "
             "Front=%d Session=%d InsTime=%s CnclTime=%s",
             q->InstrumentID, q->QuoteRef, q->QuoteSysID,
             q->QuoteStatus, quoteStatusName(q->QuoteStatus),
             q->StatusMsg,
             q->BidVolume, q->BidPrice, q->BidOrderSysID,
             q->AskVolume, q->AskPrice, q->AskOrderSysID,
             q->FrontID, q->SessionID, q->InsertTime, q->CancelTime);
    }

    void OnRspQuoteAction(CThostFtdcInputQuoteActionField* rsp,
                          CThostFtdcRspInfoField* info,
                          int rid, bool isLast) override {
        if (info && info->ErrorID != 0) {
            PLOG("OnRspQuoteAction", "REJECTED id=%d msg=%s",
                 info->ErrorID, info->ErrorMsg);
        } else {
            PLOG("OnRspQuoteAction", "OK rid=%d isLast=%d", rid, isLast);
        }
    }

    void OnErrRtnQuoteAction(CThostFtdcQuoteActionField* rsp,
                             CThostFtdcRspInfoField* info) override {
        PLOG("OnErrRtnQuoteAction", "id=%d msg=%s",
             info ? info->ErrorID : 0, info ? info->ErrorMsg : "?");
    }

    // ---------- 关联订单回报 (quote 拆出来的 bid/ask order) ----------
    void OnRtnOrder(CThostFtdcOrderField* o) override {
        if (!o) return;
        // SubmitStatus 是 "前置/交易所是否接受订单" 的关键字段
        // OrderSubmitStatus: '0'已提交 '1'撤单已提交 '2'修改已提交 '3'已接受 '4'报单已拒绝 '5'撤单已拒绝
        // StatusMsg / GTDDate / SequenceNo: 交易所或前置带回的拒绝原因
        PLOG("OnRtnOrder",
             "code=%s OrdRef=%s SysID=%s ExchOrdID=%s Dir=%c "
             "Status=%c(%s) SubmitStatus=%c StatusMsg='%s' "
             "Price=%.2f Vol=%d Traded=%d Remain=%d "
             "Source=%c Type=%c Front=%d Sess=%d InsTime=%s CnclTime=%s",
             o->InstrumentID, o->OrderRef, o->OrderSysID,
             o->ExchangeID,
             o->Direction,
             o->OrderStatus, orderStatusName(o->OrderStatus),
             o->OrderSubmitStatus,
             o->StatusMsg,
             o->LimitPrice, o->VolumeTotalOriginal, o->VolumeTraded, o->VolumeTotal,
             o->OrderSource, o->OrderType,
             o->FrontID, o->SessionID,
             o->InsertTime, o->CancelTime);
    }

    void OnErrRtnOrderInsert(CThostFtdcInputOrderField* o,
                             CThostFtdcRspInfoField* info) override {
        PLOG("OnErrRtnOrderInsert",
             "id=%d msg='%s' code=%s OrdRef=%s Price=%.2f Vol=%d",
             info ? info->ErrorID : 0,
             info ? info->ErrorMsg : "?",
             o ? o->InstrumentID : "?",
             o ? o->OrderRef : "?",
             o ? o->LimitPrice : 0.0,
             o ? o->VolumeTotalOriginal : 0);
    }

    void OnRtnTrade(CThostFtdcTradeField* t) override {
        if (!t) return;
        PLOG("OnRtnTrade",
             "code=%s OrdRef=%s OrdSysID=%s TradeID=%s Dir=%c Price=%.2f Vol=%d "
             "OffsetFlag=%c TradeTime=%s TradeSource=%c",
             t->InstrumentID, t->OrderRef, t->OrderSysID, t->TradeID,
             t->Direction, t->Price, t->Volume,
             t->OffsetFlag, t->TradeTime, t->TradeSource);
    }

    void OnRspError(CThostFtdcRspInfoField* info, int rid, bool isLast) override {
        PLOG("OnRspError", "id=%d msg=%s rid=%d",
             info ? info->ErrorID : 0, info ? info->ErrorMsg : "?", rid);
    }

    static const char* quoteStatusName(char s) {
        switch (s) {
            case '0': return "AllTraded";
            case '1': return "PartTradedQueueing";
            case '3': return "Unknown";
            case '4': return "NotTouched";
            case '5': return "Canceled";
            default:  return "?";
        }
    }
    static const char* orderStatusName(char s) {
        switch (s) {
            case '0': return "AllTraded";
            case '1': return "PartTradedQueueing";
            case '2': return "PartTradedNotQueueing";
            case '3': return "NoTradeQueueing";
            case '4': return "NoTradeNotQueueing";
            case '5': return "Canceled";
            case 'a': return "Unknown";
            default:  return "?";
        }
    }
};

// ============================================================================
// main（WT_PROBE_TEST_NO_MAIN 下由 Mock SPI 测试直接复用 QuoteProbeSpi）
// ============================================================================
#ifndef WT_PROBE_TEST_NO_MAIN
static void printUsage(const char* prog) {
    std::fprintf(stderr,
        "Usage:\n"
        "  QP_USER=<acct> QP_PASS=<pwd> QP_APPID=<appid> QP_AUTHCODE=<auth> \\\n"
        "    %s [--check-only] [--listen-sec N] [instrument exchange [tickOffset]]\n"
        "  %s --active [instrument exchange [tickOffset]]   (主动报价/报单，需显式指定)\n"
        "Options:\n"
        "  --check-only     只读预检（默认）：登录、查询合约/行情/询价，绝不发送报单/撤单/报价/询价请求\n"
        "  --active         主动诊断模式（发单/报价/撤单），必须显式指定\n"
        "  --listen-sec N   --check-only 下行情就绪后监听 OnRtnForQuoteRsp 秒数（默认 10）\n"
        "  --help           显示本帮助\n"
        "Env: QP_FRONT, QP_BROKER, QP_USER, QP_PASS, QP_APPID, QP_AUTHCODE\n"
        "     (active only: QP_MODE=order|quote, QP_QTY, QP_PRICE, QP_TICK)\n",
        prog, prog);
}

int main(int argc, char** argv) {
    std::vector<std::string> positional;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--check-only") {
            g_cfg.mode = wt_probe::ProbeMode::CheckOnly;
        } else if (arg == "--active") {
            g_cfg.mode = wt_probe::ProbeMode::ActiveProbe;
        } else if (arg == "--listen-sec" && i + 1 < argc) {
            g_cfg.listenSec = std::max(1, std::atoi(argv[++i]));
        } else if (arg == "--help" || arg == "-h") {
            printUsage(argv[0]);
            return 0;
        } else if (!arg.empty() && arg[0] == '-') {
            std::fprintf(stderr, "ERROR: unknown option '%s' (fail-closed)\n", arg.c_str());
            printUsage(argv[0]);
            return 2;
        } else {
            positional.push_back(arg);
        }
    }
    if (positional.size() > 3) {
        std::fprintf(stderr, "ERROR: too many positional args; credentials must come from env, never argv\n");
        printUsage(argv[0]);
        return 2;
    }
    if (positional.size() >= 1) g_cfg.instrument = positional[0];
    if (positional.size() >= 2) g_cfg.exchange   = positional[1];
    if (positional.size() >= 3) g_cfg.tickOffset = std::atoi(positional[2].c_str());
    if (const char* q = std::getenv("QP_QTY"))  g_cfg.qty = std::max(1, std::atoi(q));
    if (const char* e = std::getenv("QP_PRICE")) g_cfg.lastPrice = std::atof(e);
    if (const char* e = std::getenv("QP_TICK"))  g_cfg.priceTick = std::atof(e);
    if (const char* e = std::getenv("QP_FRONT"))    g_cfg.front    = e;
    if (const char* e = std::getenv("QP_BROKER"))   g_cfg.broker   = e;
    if (const char* e = std::getenv("QP_USER"))     g_cfg.user     = e;
    if (const char* e = std::getenv("QP_PASS"))     g_cfg.pass     = e;
    if (const char* e = std::getenv("QP_APPID"))    g_cfg.appid    = e;
    if (const char* e = std::getenv("QP_AUTHCODE")) g_cfg.authcode = e;

    if (g_cfg.user.empty() || g_cfg.pass.empty()) {
        std::fprintf(stderr, "ERROR: QP_USER and QP_PASS env are required (no hardcoded credentials)\n");
        return 2;
    }

    char fname[64];
    auto t = std::time(nullptr);
    std::tm tmv{};
    localtime_r(&t, &tmv);
    std::snprintf(fname, sizeof(fname), "quote_probe_%04d%02d%02d_%02d%02d%02d.log",
                  tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                  tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    g_logFile.open(fname);

    PLOG("main", "=== QuoteProbe start (%s) ===",
         g_cfg.mode == wt_probe::ProbeMode::CheckOnly ? "CHECK-ONLY" : "ACTIVE");
    PLOG("main", "front=%s broker=%s user=<set> credential_source=env",
         g_cfg.front.c_str(), g_cfg.broker.c_str());
    PLOG("main", "instrument=%s exchange=%s tickOffset=%d qty=%d",
         g_cfg.instrument.c_str(), g_cfg.exchange.c_str(),
         g_cfg.tickOffset, g_cfg.qty);
    PLOG("main", "log=%s", fname);

    std::system("mkdir -p ./QuoteProbeFlow");

    CThostFtdcTraderApi* api = CThostFtdcTraderApi::CreateFtdcTraderApi("./QuoteProbeFlow/");
    QuoteProbeSpi spi;
    spi.m_api = api;
    spi.m_lastPrice = g_cfg.lastPrice;
    spi.m_priceTick = g_cfg.priceTick;

    api->RegisterSpi(&spi);
    api->SubscribePrivateTopic(THOST_TERT_QUICK);
    api->SubscribePublicTopic(THOST_TERT_QUICK);
    api->RegisterFront(const_cast<char*>(g_cfg.front.c_str()));
    api->Init();

    // 主线程统一计时：登录/查询超时 30s；行情就绪后监听 listenSec（不再被 90s 硬上限截断）
    const auto start = std::chrono::steady_clock::now();
    int actualListen = 0;
    while (!spi.m_done.load()) {
        const auto now = std::chrono::steady_clock::now();
        const int elapsed = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(now - start).count());
        if (g_cfg.mode == wt_probe::ProbeMode::CheckOnly && spi.m_qryForQuoteSent.load()) {
            actualListen = static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(now - spi.m_listenStart).count());
            if (actualListen >= g_cfg.listenSec) {
                spi.finishCheckOnly(actualListen);
                break;
            }
        } else if (elapsed >= 30) {
            PLOG("main", "TIMEOUT after %ds before listen window", elapsed);
            spi.m_loginFailed = !spi.m_logged.load();
            spi.finishCheckOnly(0);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    const int rc = (spi.m_logged.load() && !spi.m_loginFailed.load()) ? 0 : 1;
    PLOG("main", "=== QuoteProbe end rc=%d, log=%s ===", rc, fname);
    api->RegisterSpi(nullptr);
    // api->Release();  // CTP 6.3.15 释放有时挂起, 直接 exit
    g_logFile.close();
    std::_Exit(rc);
}
#endif // WT_PROBE_TEST_NO_MAIN
