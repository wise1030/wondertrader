/*!
 * \file MonitorBridge.h
 * \project    WtFutuCore
 *
 * \brief    监控数据桥: 向 generated/stradata/{straId}.json 与 outputs/{straId}/trades.csv
 *            落地持仓/资金/成交流水快照 (原 MonSvr CSV/JSON 格式契约; FutuConsole 不消费, 仅供离线工具)。
 *
 * 2026-12-22 异步化改造 (降低策略热路径开销, 契约格式完全不变):
 * - 原实现: on_tick 到期在回调线程内做 RapidJSON PrettyWriter + fopen/write/rename;
 *           on_trade 逐笔在 TdSpi 线程 open/write/close 写 CSV —— 直接占用行情/交易回调时间。
 * - 现实现: 回调线程只做 ① 1Hz 一次的轻量 POD 快照拷贝投递 / ② 逐笔 POD 入队 push_back
 *           （无 JSON、无文件 IO、临界区仅微秒/纳秒级）; 独立 writer 线程负责序列化与写盘。
 * - 文件格式沿用原 MonSvr CSV/JSON 字段契约 (仅离线工具读取; 实时 UI 走 FutuUiBridge); stop() 排空队列并 join。
 */
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../../Includes/WTSMarcos.h"

NS_WTP_BEGIN
class IUftStraCtx;
NS_WTP_END

namespace futu
{

class FutuPortfolio;

class MonitorBridge
{
public:
    struct Config
    {
        bool enabled;               ///< 总开关 (默认关, 配置显式开)
        uint32_t flush_interval_ms; ///< 落盘节流间隔

        Config() : enabled(false), flush_interval_ms(1000) {}
    };

    MonitorBridge() = default;
    ~MonitorBridge();               ///< 自动调用 stop() (幂等)

    MonitorBridge(const MonitorBridge&) = delete;
    MonitorBridge& operator=(const MonitorBridge&) = delete;

    void init(const char* straId, const FutuPortfolio* portfolio, const Config& cfg);
    void maybeFlush(wtp::IUftStraCtx* ctx);
    void onSessionEnd(wtp::IUftStraCtx* ctx, uint32_t uTDate);
    /// @param isLong 持仓方向 (true=多 LONG, false=空 SHORT), 方向语义已核实绝不取反
    /// @param curTime 调用方 (FutuRuntimeOps) 传入的时间整数 (当前入参语义: date*10000 + stra_get_time()/100),
    ///                桥内原样透传落盘, 不做二次时区/时域换算
    void appendTrade(const char* stdCode, bool isLong, bool isOpen, uint64_t curTime,
                     double price, double qty, const char* tag);

    /// 停止后台写盘线程并同步排空剩余数据（进程/策略析构前安全调用，可重复调用）
    void stop();

private:
    static constexpr uint32_t MAX_SNAP_ITEMS = 32;
    static constexpr size_t MAX_QUEUED_TRADES = 100000;

    struct PosSnap
    {
        char code[32] = {};
        double volume = 0;
        double realized = 0;
        double unrealized = 0;
        double last_price = 0;
        bool is_long = true;
    };

    struct BookSnap
    {
        PosSnap items[MAX_SNAP_ITEMS];
        uint32_t count = 0;
        double total_profit = 0;
        double total_dynprofit = 0;
        uint32_t tdate = 0;
    };

    struct TradeRec
    {
        char code[32] = {};
        char tag[32] = {};
        uint64_t curTime = 0;
        double price = 0;
        double qty = 0;
        bool isLong = false;
        bool isOpen = false;
    };

    struct FundsRec
    {
        uint32_t tdate = 0;
        double closeprofit = 0;
        double dynprofit = 0;
        double fees = 0;
    };

    void captureBook(uint32_t tdate, BookSnap& out) const;
    void writerLoop();
    void writeBookJson(const BookSnap& s);
    void writeTradesBatch(const std::vector<TradeRec>& batch);
    void appendFundsCsv(uint32_t tdate, double closeprofit, double dynprofit, double fees);

private:
    const FutuPortfolio* _portfolio = nullptr;
    std::string _stra_id;
    std::string _stradata_path;
    std::string _trade_csv_path;
    Config _cfg;

    std::atomic<uint64_t> _last_flush_ms{0};
    std::atomic<bool> _stop{false};
    bool _thread_started = false;

    // 以下成员由 _mtx 保护（仅短暂拷贝/swap，写盘在锁外进行）
    std::mutex _mtx;
    std::condition_variable _cv;
    BookSnap _latest_snap;
    bool _snap_pending = false;
    std::vector<TradeRec> _trades;
    FundsRec _funds;
    bool _funds_pending = false;
    uint32_t _last_tdate = 0;

    std::thread _writer;
};

} // namespace futu
