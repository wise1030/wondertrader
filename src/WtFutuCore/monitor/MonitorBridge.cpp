/*!
 * \file MonitorBridge.cpp
 * \project    WtFutuCore
 *
 * \brief    监控数据桥实现 (异步落盘版, 契约见 MonitorBridge.h)
 */
#include "monitor/MonitorBridge.h"
#include "core/FutuPortfolio.h"

#include "../../Includes/IUftStraCtx.h"
#include "../../WtUftCore/WtHelper.h"
#include "../../WTSTools/WTSLogger.h"
#include "../../Share/StdUtils.hpp"

#include <rapidjson/document.h>
#include <rapidjson/prettywriter.h>
#include <rapidjson/stringbuffer.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <boost/filesystem.hpp>

namespace rj = rapidjson;

namespace futu
{

namespace
{
inline uint64_t steady_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

inline void copyStrN(char* dst, size_t cap, const char* src)
{
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = std::strlen(src);
    if (n >= cap) n = cap - 1;
    std::memcpy(dst, src, n);
    dst[n] = '\0';
}

bool write_file_atomic(const std::string& path, const char* content, size_t len)
{
    std::string tmp = path + ".tmp";
    FILE* fp = fopen(tmp.c_str(), "wb");
    if (fp == nullptr)
        return false;
    size_t wr = fwrite(content, 1, len, fp);
    fclose(fp);
    if (wr != len)
    {
        ::remove(tmp.c_str());
        return false;
    }
    return rename(tmp.c_str(), path.c_str()) == 0;
}
} // namespace

MonitorBridge::~MonitorBridge()
{
    stop();
}

void MonitorBridge::init(const char* straId, const FutuPortfolio* portfolio, const Config& cfg)
{
    stop();
    _stra_id = straId ? straId : "";
    _portfolio = portfolio;
    _cfg = cfg;

    std::string genDir = WtHelper::getOutputDir(); // .../generated/outputs/
    std::string straDir = genDir + _stra_id + "/";
    boost::filesystem::create_directories(straDir);
    _trade_csv_path = straDir + "trades.csv";

    std::string sdDir = WtHelper::getStraDataDir();
    _stradata_path = sdDir + _stra_id + ".json";

    _stop.store(false, std::memory_order_release);
    _last_flush_ms.store(0, std::memory_order_release);
    _trades.clear();
    _trades.reserve(1024);
    {
        std::lock_guard<std::mutex> lk(_mtx);
        _snap_pending = false;
        _funds_pending = false;
        _last_tdate = 0;
    }

    if (_cfg.enabled)
    {
        _writer = std::thread(&MonitorBridge::writerLoop, this);
        _thread_started = true;
        WTSLogger::info("MonitorBridge[{}] enabled (async writer thread), flush interval {}ms",
                        _stra_id.c_str(), _cfg.flush_interval_ms);
    }
}

void MonitorBridge::captureBook(uint32_t tdate, BookSnap& out) const
{
    std::memset(&out, 0, sizeof(out));
    out.tdate = tdate;
    if (!_portfolio) return;

    for (const auto& cs : _portfolio->getAllContractsSnapshot())
    {
        out.total_profit += cs.shadow_realized_pnl;
        out.total_dynprofit += cs.shadow_unrealized_pnl;

        double volume = std::abs(cs.shadow_net);
        if (volume == 0.0 || out.count >= MAX_SNAP_ITEMS)
            continue;

        PosSnap& p = out.items[out.count++];
        copyStrN(p.code, sizeof(p.code), cs.code.c_str());
        p.volume = volume;
        p.realized = cs.shadow_realized_pnl;
        p.unrealized = cs.shadow_unrealized_pnl;
        p.last_price = cs.last_price;
        p.is_long = (cs.shadow_net > 0);
    }
}

void MonitorBridge::maybeFlush(wtp::IUftStraCtx* ctx)
{
    if (!_cfg.enabled || _portfolio == nullptr || ctx == nullptr)
        return;

    uint64_t now = steady_ms();
    uint64_t last = _last_flush_ms.load(std::memory_order_relaxed);
    if (now - last < _cfg.flush_interval_ms)
        return;
    if (!_last_flush_ms.compare_exchange_weak(last, now, std::memory_order_relaxed))
        return;

    uint32_t tdate = ctx->stra_get_date();
    BookSnap tmp;
    captureBook(tdate, tmp);

    {
        std::lock_guard<std::mutex> lk(_mtx);
        _latest_snap = tmp;
        _snap_pending = true;
        if (tdate > 0) _last_tdate = tdate;
    }
    _cv.notify_one();
}

void MonitorBridge::onSessionEnd(wtp::IUftStraCtx* ctx, uint32_t uTDate)
{
    if (!_cfg.enabled || _portfolio == nullptr)
        return;

    // 2026-12-22: 原直接用 onSessionEnd 的 uTDate(前一日历日/会话日 20261222) 导致夜盘 23:00
    // 落盘 tdate 倒退为上一日。优先用当前 ctx->stra_get_date()，其次用最近一次 flush 记录的交易日。
    uint32_t tdate = uTDate;
    if (ctx && ctx->stra_get_date() > 0)
        tdate = ctx->stra_get_date();
    if (tdate == 0)
    {
        std::lock_guard<std::mutex> lk(_mtx);
        if (_last_tdate > 0) tdate = _last_tdate;
    }

    BookSnap tmp;
    captureBook(tdate, tmp);

    {
        std::lock_guard<std::mutex> lk(_mtx);
        _latest_snap = tmp;
        _snap_pending = true;
        _funds.tdate = tdate;
        _funds.closeprofit = tmp.total_profit;
        _funds.dynprofit = tmp.total_dynprofit;
        _funds.fees = 0.0;
        _funds_pending = true;
    }
    _cv.notify_one();
}

void MonitorBridge::appendTrade(const char* stdCode, bool isLong, bool isOpen, uint64_t curTime,
                                double price, double qty, const char* tag)
{
    if (!_cfg.enabled || stdCode == nullptr)
        return;

    TradeRec tr;
    copyStrN(tr.code, sizeof(tr.code), stdCode);
    copyStrN(tr.tag, sizeof(tr.tag), tag);
    tr.curTime = curTime;
    tr.price = price;
    tr.qty = qty;
    tr.isLong = isLong;
    tr.isOpen = isOpen;

    {
        std::lock_guard<std::mutex> lk(_mtx);
        if (_trades.size() >= MAX_QUEUED_TRADES)
        {
            // 极端磁盘卡死下防无限内存增长，不阻塞交易线程
            static thread_local uint64_t lastWarnMs = 0;
            uint64_t now = steady_ms();
            if (now - lastWarnMs > 5000)
            {
                lastWarnMs = now;
                WTSLogger::warn("MonitorBridge[{}] trade queue full ({}), dropping trade records",
                                _stra_id, _trades.size());
            }
            return;
        }
        _trades.push_back(tr);
    }
    _cv.notify_one();
}

void MonitorBridge::stop()
{
    if (!_thread_started)
        return;
    _stop.store(true, std::memory_order_release);
    _cv.notify_one();
    if (_writer.joinable())
        _writer.join();
    _thread_started = false;
}

void MonitorBridge::writerLoop()
{
    for (;;)
    {
        BookSnap snap;
        bool hasSnap = false;
        FundsRec funds;
        bool hasFunds = false;
        std::vector<TradeRec> batch;
        batch.reserve(1024); // 锁外预分配, swap 后 _trades 继续保有容量避免生产者分配

        {
            std::unique_lock<std::mutex> lk(_mtx);
            const uint32_t interval = _cfg.flush_interval_ms < 100 ? 100 : _cfg.flush_interval_ms;
            if (!_stop.load(std::memory_order_acquire))
            {
                _cv.wait_for(lk, std::chrono::milliseconds(interval), [this] {
                    return _stop.load(std::memory_order_acquire) || _snap_pending || _funds_pending || !_trades.empty();
                });
            }

            if (_snap_pending) { snap = _latest_snap; _snap_pending = false; hasSnap = true; }
            if (_funds_pending) { funds = _funds; _funds_pending = false; hasFunds = true; }
            if (!_trades.empty()) batch.swap(_trades);
        }

        if (!batch.empty()) writeTradesBatch(batch);
        if (hasSnap) writeBookJson(snap);
        if (hasFunds) appendFundsCsv(funds.tdate, funds.closeprofit, funds.dynprofit, funds.fees);

        if (_stop.load(std::memory_order_acquire))
        {
            std::lock_guard<std::mutex> lk(_mtx);
            if (!_snap_pending && !_funds_pending && _trades.empty())
                break;
        }
    }
}

void MonitorBridge::writeBookJson(const BookSnap& s)
{
    rj::Document root(rj::kObjectType);
    rj::Document::AllocatorType& allocator = root.GetAllocator();

    rj::Value jPos(rj::kArrayType);
    for (uint32_t i = 0; i < s.count; ++i)
    {
        const PosSnap& cs = s.items[i];
        rj::Value pItem(rj::kObjectType);
        pItem.AddMember("code", rj::Value(cs.code, allocator), allocator);
        pItem.AddMember("volume", cs.volume, allocator);
        pItem.AddMember("closeprofit", cs.realized, allocator);
        pItem.AddMember("dynprofit", cs.unrealized, allocator);
        pItem.AddMember("lastentertime", 0, allocator);
        pItem.AddMember("lastexittime", 0, allocator);
        pItem.AddMember("frozen", 0.0, allocator);
        pItem.AddMember("frozendate", 0, allocator);

        rj::Value details(rj::kArrayType);
        rj::Value dItem(rj::kObjectType);
        dItem.AddMember("long", cs.is_long, allocator);
        dItem.AddMember("price", cs.last_price, allocator);
        dItem.AddMember("maxprice", 0.0, allocator);
        dItem.AddMember("minprice", 0.0, allocator);
        dItem.AddMember("volume", cs.volume, allocator);
        dItem.AddMember("opentime", (uint64_t)0, allocator);
        dItem.AddMember("opentdate", s.tdate, allocator);
        dItem.AddMember("profit", cs.unrealized, allocator);
        dItem.AddMember("maxprofit", 0.0, allocator);
        dItem.AddMember("maxloss", 0.0, allocator);
        dItem.AddMember("opentag", "", allocator);
        dItem.AddMember("openbarno", 0, allocator);
        details.PushBack(dItem, allocator);
        pItem.AddMember("details", details, allocator);
        jPos.PushBack(pItem, allocator);
    }
    root.AddMember("positions", jPos, allocator);

    rj::Value jFund(rj::kObjectType);
    jFund.AddMember("total_profit", s.total_profit, allocator);
    jFund.AddMember("total_dynprofit", s.total_dynprofit, allocator);
    jFund.AddMember("total_fees", 0.0, allocator);
    jFund.AddMember("tdate", s.tdate, allocator);
    root.AddMember("fund", jFund, allocator);

    rj::StringBuffer sb;
    rj::PrettyWriter<rj::StringBuffer> writer(sb);
    root.Accept(writer);

    write_file_atomic(_stradata_path, sb.GetString(), sb.GetSize());
}

void MonitorBridge::writeTradesBatch(const std::vector<TradeRec>& batch)
{
    if (batch.empty() || _trade_csv_path.empty()) return;
    FILE* fp = fopen(_trade_csv_path.c_str(), "ab");
    if (!fp) return;

    // 检查是否空文件需写表头
    fseeko(fp, 0, SEEK_END);
    off_t sz = ftello(fp);
    if (sz == 0)
    {
        const char hdr[] = "code,time,direct,action,price,qty,tag,fee,barno\n";
        fwrite(hdr, 1, sizeof(hdr) - 1, fp);
    }

    std::string out;
    out.reserve(batch.size() * 64);
    char line[256];
    for (const auto& t : batch)
    {
        // curTime 由 appendTrade 入参透传 (原 MonSvr CSV 格式契约, 离线工具消费; 桥内不做二次时间换算)
        // direct=持仓方向 LONG/SHORT (保持原正确语义不取反), action=OPEN/CLOSE
        int n = std::snprintf(line, sizeof(line), "%s,%llu,%s,%s,%.10g,%.10g,%s,0,0\n",
                              t.code, (unsigned long long)t.curTime,
                              t.isLong ? "LONG" : "SHORT",
                              t.isOpen ? "OPEN" : "CLOSE",
                              t.price, t.qty, t.tag);
        if (n > 0)
            out.append(line, static_cast<size_t>(n < static_cast<int>(sizeof(line)) ? n : static_cast<int>(sizeof(line) - 1)));
    }
    if (!out.empty())
        fwrite(out.data(), 1, out.size(), fp);
    fclose(fp);
}

void MonitorBridge::appendFundsCsv(uint32_t tdate, double closeprofit, double dynprofit, double fees)
{
    if (_trade_csv_path.empty() || tdate == 0) return;
    std::string path = _trade_csv_path.substr(0, _trade_csv_path.find_last_of('/') + 1) + "funds.csv";

    FILE* fp = fopen(path.c_str(), "r");
    if (fp != nullptr)
    {
        char line[256] = {0};
        char last[256] = {0};
        while (fgets(line, sizeof(line), fp))
        {
            if (strlen(line) > 8) strcpy(last, line);
        }
        fclose(fp);
        if (static_cast<uint32_t>(atoi(last)) == tdate)
            return;
    }

    fp = fopen(path.c_str(), "a");
    if (!fp) return;
    double dynbalance = closeprofit + dynprofit - fees;
    fprintf(fp, "%u,%.2f,%.2f,%.2f,%.2f\n", tdate, closeprofit, dynprofit, dynbalance, fees);
    fclose(fp);
}

} // namespace futu
