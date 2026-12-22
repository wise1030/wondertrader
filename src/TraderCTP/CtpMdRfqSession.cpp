#include "CtpMdRfqSession.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <unordered_set>

#include <boost/filesystem.hpp>

#include "CtpRfqRules.h"
#include "../Includes/WTSVersion.h"
#include "../Share/StrUtil.hpp"
#include "../Share/fmtlib.h"

using namespace wtp;

namespace {
CThostFtdcMdApi* createMdApiFromDll(DllHandle hLib, const std::string& flowPath)
{
    if (hLib == nullptr)
        return nullptr;
#ifdef _WIN32
#	ifdef _WIN64
    const char* creatorName = "?CreateFtdcMdApi@CThostFtdcMdApi@@SAPEAV1@PEBD_N1@Z";
#	else
    const char* creatorName = "?CreateFtdcMdApi@CThostFtdcMdApi@@SAPAV1@PBD_N1@Z";
#	endif
#else
    const char* creatorName = "_ZN15CThostFtdcMdApi15CreateFtdcMdApiEPKcbb";
#endif
    using CreatorFn = CThostFtdcMdApi* (*)(const char*, bool, bool);
    auto creator = reinterpret_cast<CreatorFn>(DLLHelper::get_symbol(hLib, creatorName));
    if (creator == nullptr)
        return nullptr;
    return creator(flowPath.c_str(), false, false);
}

std::string rspErrMsg(const CThostFtdcRspInfoField* info)
{
    if (info == nullptr)
        return "";
    return std::string(info->ErrorMsg, strnlen(info->ErrorMsg, sizeof(info->ErrorMsg)));
}
} // namespace

CtpMdRfqSession::CtpMdRfqSession(const CtpMdRfqSessionConfig& cfg)
    : m_cfg(cfg)
{
    if (m_cfg.exchanges.empty())
        m_cfg.exchanges = {"DCE", "CZCE"};
    m_cfg.batchSize = std::max(1, std::min(2000, m_cfg.batchSize));
    m_cfg.batchIntervalMs = std::max(0, m_cfg.batchIntervalMs);
    m_cfg.emptyListRetryMs = std::max(10, m_cfg.emptyListRetryMs);
    m_cfg.subRetryMax = std::max(0, m_cfg.subRetryMax);
    m_cfg.subRetryIntervalMs = std::max(0, m_cfg.subRetryIntervalMs);
    if (m_cfg.module.empty())
        m_cfg.module = "thostmduserapi_se";
}

CtpMdRfqSession::~CtpMdRfqSession()
{
    stop();
}

void CtpMdRfqSession::logMsg(wtp::WTSLogLevel ll, const std::string& msg) const
{
    if (m_cfg.log)
        m_cfg.log(ll, msg);
}

bool CtpMdRfqSession::init()
{
    if (m_api.load() != nullptr)
        return true;
    if (m_cfg.fronts.empty()) {
        logMsg(LL_WARN, "[CtpMdRfqSession] md_rfq_front is empty — MD RFQ session not started");
        return false;
    }

    std::string base = m_cfg.flowDir.empty() ? "CTPMdRfqFlow" : m_cfg.flowDir;
    std::stringstream ss;
    ss << StrUtil::standardisePath(base) << m_cfg.broker << "/" << m_cfg.user << "/";
    const std::string flowPath = StrUtil::standardisePath(ss.str());
    try {
        boost::filesystem::create_directories(flowPath);
    } catch (...) {
        logMsg(LL_ERROR, fmtutil::format("[CtpMdRfqSession] failed to create MD flow dir: {}", flowPath));
        return false;
    }

    CThostFtdcMdApi* api = nullptr;
    if (m_cfg.apiFactory) {
        api = m_cfg.apiFactory(flowPath);
    } else {
        const std::string dllpath = m_cfg.binDir + DLLHelper::wrap_module(m_cfg.module.c_str(), "");
        m_hMdLib = DLLHelper::load_library(dllpath.c_str());
        if (m_hMdLib == nullptr) {
            logMsg(LL_ERROR, fmtutil::format("[CtpMdRfqSession] failed to load MD module {}", dllpath));
            return false;
        }
        api = createMdApiFromDll(m_hMdLib, flowPath);
    }

    if (api == nullptr) {
        logMsg(LL_ERROR, "[CtpMdRfqSession] failed to create CThostFtdcMdApi instance");
        return false;
    }
    m_api.store(api, std::memory_order_release);
    api->RegisterSpi(this);
    for (const auto& front : m_cfg.fronts) {
        if (!front.empty())
            api->RegisterFront(const_cast<char*>(front.c_str()));
    }
    logMsg(LL_INFO, fmtutil::format("[CtpMdRfqSession] MD RFQ session initialized, fronts={}",
        m_cfg.fronts.size()));
    return true;
}

void CtpMdRfqSession::start()
{
    CThostFtdcMdApi* api = m_api.load();
    if (api == nullptr || m_stopped.load())
        return;
    if (m_worker.joinable())
        return;
    m_worker = std::thread([this]() { workerLoop(); });
    api->Init();
}

void CtpMdRfqSession::stop()
{
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_stopped.store(true, std::memory_order_release);
        m_loggedIn = false;
        ++m_loginEpoch;
    }
    m_cv.notify_all();

    if (m_worker.joinable()) {
        if (m_worker.get_id() == std::this_thread::get_id())
            m_worker.detach();  // 防御：正常路径只会从外部线程 stop
        else
            m_worker.join();
    }

    CThostFtdcMdApi* api = m_api.load();
    if (api != nullptr) {
        api->RegisterSpi(nullptr);
        api->Release();
        m_api.store(nullptr, std::memory_order_release);
    }
}

void CtpMdRfqSession::reqUserLogin()
{
    CThostFtdcMdApi* api = m_api.load();
    if (api == nullptr || m_stopped.load(std::memory_order_acquire))
        return;

    CThostFtdcReqUserLoginField req;
    std::memset(&req, 0, sizeof(req));
    std::strncpy(req.BrokerID, m_cfg.broker.c_str(), sizeof(req.BrokerID) - 1);
    std::strncpy(req.UserID, m_cfg.user.c_str(), sizeof(req.UserID) - 1);
    std::strncpy(req.Password, m_cfg.pass.c_str(), sizeof(req.Password) - 1);
    std::strncpy(req.UserProductInfo, WT_PRODUCT, sizeof(req.UserProductInfo) - 1);
    const int reqId = ++m_reqId;
    const int ret = api->ReqUserLogin(&req, reqId);
    if (ret != 0)
        logMsg(LL_WARN, fmtutil::format("[CtpMdRfqSession] ReqUserLogin failed ret={}", ret));
}

void CtpMdRfqSession::OnFrontConnected()
{
    if (m_stopped.load(std::memory_order_acquire))
        return;
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_loggedIn = false;
        ++m_loginEpoch;
    }
    m_cv.notify_all();
    logMsg(LL_INFO, "[CtpMdRfqSession] MD front connected, logging in");
    reqUserLogin();
}

void CtpMdRfqSession::OnFrontDisconnected(int nReason)
{
    if (m_stopped.load(std::memory_order_acquire))
        return;
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_loggedIn = false;
        ++m_loginEpoch;
    }
    m_cv.notify_all();
    logMsg(LL_WARN, fmtutil::format("[CtpMdRfqSession] MD front disconnected, reason={}", nReason));
}

void CtpMdRfqSession::OnRspUserLogin(CThostFtdcRspUserLoginField* /*pRspUserLogin*/,
    CThostFtdcRspInfoField* pRspInfo, int /*nRequestID*/, bool /*bIsLast*/)
{
    if (m_stopped.load(std::memory_order_acquire))
        return;

    if (pRspInfo != nullptr && pRspInfo->ErrorID != 0) {
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            m_loggedIn = false;
            ++m_loginEpoch;
        }
        m_cv.notify_all();
        logMsg(LL_WARN, fmtutil::format("[CtpMdRfqSession] MD login failed ErrorID={} msg={}",
            pRspInfo->ErrorID, rspErrMsg(pRspInfo)));
        return;
    }

    uint32_t day = 0;
    CThostFtdcMdApi* api = m_api.load();
    if (api != nullptr) {
        const char* dayStr = api->GetTradingDay();
        if (dayStr != nullptr)
            day = static_cast<uint32_t>(std::strtoul(dayStr, nullptr, 10));
    }
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_tradingDay = day;
        m_loggedIn = true;
        ++m_loginEpoch;
    }
    m_cv.notify_all();
    logMsg(LL_INFO, fmtutil::format("[CtpMdRfqSession] MD RFQ session logined, tradingDay={}", day));
}

void CtpMdRfqSession::OnRspUserLogout(CThostFtdcUserLogoutField* /*pUserLogout*/,
    CThostFtdcRspInfoField* /*pRspInfo*/, int /*nRequestID*/, bool /*bIsLast*/)
{
    if (m_stopped.load(std::memory_order_acquire))
        return;
    {
        std::lock_guard<std::mutex> lock(m_mtx);
        m_loggedIn = false;
        ++m_loginEpoch;
    }
    m_cv.notify_all();
}

void CtpMdRfqSession::OnRspSubForQuoteRsp(CThostFtdcSpecificInstrumentField* pSpecificInstrument,
    CThostFtdcRspInfoField* pRspInfo, int /*nRequestID*/, bool /*bIsLast*/)
{
    if (m_stopped.load(std::memory_order_acquire))
        return;
    if (pRspInfo != nullptr && pRspInfo->ErrorID != 0) {
        const std::string inst = pSpecificInstrument != nullptr
            ? std::string(pSpecificInstrument->InstrumentID,
                strnlen(pSpecificInstrument->InstrumentID, sizeof(pSpecificInstrument->InstrumentID)))
            : std::string();
        logMsg(LL_WARN, fmtutil::format(
            "[CtpMdRfqSession] SubscribeForQuoteRsp error inst={} ErrorID={} msg={}",
            inst, pRspInfo->ErrorID, rspErrMsg(pRspInfo)));
    }
}

void CtpMdRfqSession::OnRspError(CThostFtdcRspInfoField* pRspInfo, int /*nRequestID*/, bool /*bIsLast*/)
{
    if (m_stopped.load(std::memory_order_acquire) || pRspInfo == nullptr || pRspInfo->ErrorID == 0)
        return;
    logMsg(LL_WARN, fmtutil::format("[CtpMdRfqSession] MD OnRspError ErrorID={} msg={}",
        pRspInfo->ErrorID, rspErrMsg(pRspInfo)));
}

void CtpMdRfqSession::OnRtnForQuoteRsp(CThostFtdcForQuoteRspField* pForQuoteRsp)
{
    if (m_stopped.load(std::memory_order_acquire) || pForQuoteRsp == nullptr || !m_cfg.onRfq)
        return;

    const std::string sysId(pForQuoteRsp->ForQuoteSysID,
        strnlen(pForQuoteRsp->ForQuoteSysID, sizeof(pForQuoteRsp->ForQuoteSysID)));
    const std::string instId(pForQuoteRsp->InstrumentID,
        strnlen(pForQuoteRsp->InstrumentID, sizeof(pForQuoteRsp->InstrumentID)));
    const std::string exchg(pForQuoteRsp->ExchangeID,
        strnlen(pForQuoteRsp->ExchangeID, sizeof(pForQuoteRsp->ExchangeID)));
    const std::string day(pForQuoteRsp->TradingDay,
        strnlen(pForQuoteRsp->TradingDay, sizeof(pForQuoteRsp->TradingDay)));
    if (sysId.empty() || instId.empty())
        return;

    m_cfg.onRfq(exchg, instId, sysId, day);
}

std::vector<std::string> CtpMdRfqSession::collectInstruments(uint32_t tradingDay) const
{
    std::vector<std::string> explicitNorm =
        ctp_rfq::normalizeExplicitInstruments(m_cfg.explicitInstruments);
    if (!explicitNorm.empty())
        return explicitNorm;

    std::vector<std::string> out;
    if (!m_cfg.listContracts)
        return out;

    std::unordered_set<std::string> seen;
    const std::unordered_set<std::string> prodSet = ctp_rfq::toUpperSet(m_cfg.products);
    for (const auto& ex : m_cfg.exchanges) {
        const std::string exTrim = ctp_rfq::trimCopy(ex);
        if (exTrim.empty())
            continue;
        std::vector<CtpMdRfqInstrument> items = m_cfg.listContracts(exTrim, tradingDay);
        for (const auto& item : items) {
            const std::string native = ctp_rfq::stripExchangePrefix(item.nativeCode);
            if (native.empty())
                continue;
            const std::string& useEx = item.exchg.empty() ? exTrim : item.exchg;
            if (!ctp_rfq::passesSubscriptionFilter(useEx, item.product, item.isOption,
                    m_cfg.optionsOnly, prodSet))
                continue;
            if (seen.insert(native).second)
                out.push_back(native);
        }
    }
    return out;
}

bool CtpMdRfqSession::waitInterruptible(int ms, uint64_t epoch)
{
    std::unique_lock<std::mutex> lock(m_mtx);
    if (ms > 0) {
        m_cv.wait_for(lock, std::chrono::milliseconds(ms), [this, epoch]() {
            return m_stopped.load() || !m_loggedIn || m_loginEpoch != epoch;
        });
    }
    return !m_stopped.load() && m_loggedIn && m_loginEpoch == epoch;
}

void CtpMdRfqSession::workerLoop()
{
    while (!m_stopped.load(std::memory_order_acquire)) {
        uint32_t day = 0;
        uint64_t epoch = 0;
        {
            std::unique_lock<std::mutex> lock(m_mtx);
            m_cv.wait(lock, [this]() { return m_stopped.load() || m_loggedIn; });
            if (m_stopped.load())
                return;
            day = m_tradingDay;
            epoch = m_loginEpoch;
        }

        std::vector<std::string> instruments = collectInstruments(day);
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            if (m_stopped.load())
                return;
            if (!m_loggedIn || m_loginEpoch != epoch)
                continue;
        }

        if (instruments.empty()) {
            // 基础数据尚未就绪：短暂等待后重试（不报错、不空转）
            (void)waitInterruptible(m_cfg.emptyListRetryMs, epoch);
            continue;
        }

        size_t okBatches = 0, failedBatches = 0;
        bool aborted = false;
        const size_t batchSize = static_cast<size_t>(m_cfg.batchSize);
        for (size_t pos = 0; pos < instruments.size(); ) {
            {
                std::lock_guard<std::mutex> lock(m_mtx);
                if (m_stopped.load())
                    return;
                if (!m_loggedIn || m_loginEpoch != epoch) {
                    aborted = true;
                    break;
                }
            }

            const size_t n = std::min(batchSize, instruments.size() - pos);
            std::vector<std::string> batchStrings(instruments.begin() + pos,
                instruments.begin() + pos + n);
            std::vector<char*> ptrs(n, nullptr);
            for (size_t i = 0; i < n; ++i)
                ptrs[i] = const_cast<char*>(batchStrings[i].c_str());

            CThostFtdcMdApi* api = m_api.load();
            if (api == nullptr) {
                aborted = true;
                break;
            }

            int ret = api->SubscribeForQuoteRsp(ptrs.data(), static_cast<int>(n));
            int retries = 0;
            while (ret != 0 && retries < m_cfg.subRetryMax) {
                ++retries;
                if (!waitInterruptible(m_cfg.subRetryIntervalMs, epoch)) {
                    aborted = true;
                    break;
                }
                api = m_api.load();
                if (api == nullptr) {
                    aborted = true;
                    break;
                }
                ret = api->SubscribeForQuoteRsp(ptrs.data(), static_cast<int>(n));
            }
            if (aborted)
                break;

            if (ret != 0) {
                ++failedBatches;
                logMsg(LL_WARN, fmtutil::format(
                    "[CtpMdRfqSession] SubscribeForQuoteRsp batch failed after {} retries, first={}, ret={}",
                    retries, batchStrings.front(), ret));
            } else {
                ++okBatches;
            }

            pos += n;
            if (pos < instruments.size()) {
                if (!waitInterruptible(m_cfg.batchIntervalMs, epoch)) {
                    aborted = true;
                    break;
                }
            }
        }

        if (aborted)
            continue;

        logMsg(failedBatches > 0 ? LL_WARN : LL_INFO,
            fmtutil::format("[CtpMdRfqSession] RFQ subscription pass done: {} instruments, {} batches ok, {} failed",
                instruments.size(), okBatches, failedBatches));

        std::unique_lock<std::mutex> lock(m_mtx);
        if (m_stopped.load())
            return;
        if (m_cfg.periodicResubscribeSec > 0) {
            m_cv.wait_for(lock, std::chrono::seconds(m_cfg.periodicResubscribeSec), [this, epoch]() {
                return m_stopped.load() || !m_loggedIn || m_loginEpoch != epoch;
            });
        } else {
            m_cv.wait(lock, [this, epoch]() {
                return m_stopped.load() || !m_loggedIn || m_loginEpoch != epoch;
            });
        }
    }
}
