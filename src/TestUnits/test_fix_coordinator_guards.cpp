/*!
 * \file test_fix_coordinator_guards.cpp
 * \brief Wave 2-C StrategyCoordinator 协调主链 / 休市与补挂硬门 / 撤单维护解耦 / 停报相位不变量 回归测试
 *
 * 全部时钟注入确定可控 (setWallClockForTest / setSteadyClockForTest / setRequoteClockForTest + 显式业务 ms),
 * 不真睡、不依赖真实墙钟或外网; 老版 gtest 不使用 GTEST_SKIP。
 * 注意 handleCancelReject 保持两参签名 (供 S 两参调用点链接)。
 */
#include "gtest/gtest.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../WtFutuCore/StrategyCoordinator.h"
#include "../WtFutuCore/FutuPortfolio.h"
#include "../WtFutuCore/UnifiedOrderTracker.h"
#include "../WtFutuCore/FutuRiskMonitor.h"
#include "../WtFutuCore/OrderRouter.h"
#include "../WtFutuCore/FutuQuoter.h"
#include "../WtFutuCore/SpreadOptimizer.h"
#include "../WtFutuCore/CloseoutOrchestrator.h"
#include "../WtFutuCore/PerformanceMonitor.h"
#include "../WtFutuCore/ToxicFlowDetector.h"
#include "../WtFutuCore/FutuTime.h"
#include "../WtFutuCore/EventDispatcher.h"
#include "../WtFutuCore/TradingState.h"
#include "../WtFutuCore/OrderIdUtils.h"
#include "../WtFutuCore/signals/MarketDataContext.h"
#include "../WtFutuCore/signals/SignalAggregator.h"

#include "../Includes/IUftStraCtx.h"
#include "../Includes/WTSSessionInfo.hpp"
#include "../Includes/WTSDataDef.hpp"

using namespace futu;

namespace
{

struct PlacedOrder
{
    std::string code;
    double price = 0.0;
    double qty = 0.0;
    uint32_t localid = 0;
    bool is_bid = true;
};

class MockUftCtx : public wtp::IUftStraCtx
{
public:
    MockUftCtx() : wtp::IUftStraCtx("w2c_mock") {}

    uint32_t id() override { return 1; }
    void on_init() override {}
    void on_tick(const char*, wtp::WTSTickData*) override {}
    void on_order_queue(const char*, wtp::WTSOrdQueData*) override {}
    void on_order_detail(const char*, wtp::WTSOrdDtlData*) override {}
    void on_transaction(const char*, wtp::WTSTransData*) override {}

    uint32_t stra_get_date() override { return tdate; }
    uint32_t stra_get_time() override { return hms; }           // HHMM (4位)
    uint32_t stra_get_secs() override { return secs_ssmmm; }    // SSmmm

    bool stra_cancel(uint32_t localid) override
    {
        cancel_calls++;
        canceled_ids.push_back(localid);
        cancel_count_by_id[localid]++;
        if (cancel_ok)
            live_ids.erase(localid);
        return cancel_ok;
    }

    wtp::OrderIDs stra_cancel_all(const char* code) override
    {
        cancel_all_calls++;
        cancel_all_args.push_back(code ? code : "");
        return {};
    }

    wtp::OrderIDs stra_buy(const char* code, double price, double qty, int flag = 0) override
    {
        (void)flag;
        const std::string c = code ? code : "";
        uint32_t lid = next_localid++;
        buy_calls++;
        buy_calls_by_code[c]++;
        PlacedOrder po{c, price, qty, lid, true};
        placed.push_back(po);
        live_ids.insert(lid);
        return {lid};
    }

    wtp::OrderIDs stra_sell(const char* code, double price, double qty, int flag = 0) override
    {
        (void)flag;
        const std::string c = code ? code : "";
        uint32_t lid = next_localid++;
        sell_calls++;
        sell_calls_by_code[c]++;
        PlacedOrder po{c, price, qty, lid, false};
        placed.push_back(po);
        live_ids.insert(lid);
        return {lid};
    }

    uint32_t stra_enter_long(const char* code, double price, double qty, int flag = 0) override
    {
        (void)price; (void)qty; (void)flag;
        buy_calls_by_code[code ? code : ""]++;
        buy_calls++;
        return next_localid++;
    }
    uint32_t stra_enter_short(const char* code, double price, double qty, int flag = 0) override
    {
        (void)price; (void)qty; (void)flag;
        sell_calls_by_code[code ? code : ""]++;
        sell_calls++;
        return next_localid++;
    }
    uint32_t stra_exit_long(const char* code, double price, double qty, bool isToday = false, int flag = 0) override
    {
        (void)code; (void)price; (void)qty; (void)isToday; (void)flag;
        exit_calls++;
        return next_localid++;
    }
    uint32_t stra_exit_short(const char* code, double price, double qty, bool isToday = false, int flag = 0) override
    {
        (void)code; (void)price; (void)qty; (void)isToday; (void)flag;
        exit_calls++;
        return next_localid++;
    }

    wtp::WTSCommodityInfo* stra_get_comminfo(const char*) override { return nullptr; }
    wtp::WTSKlineSlice* stra_get_bars(const char*, const char*, uint32_t) override { return nullptr; }
    wtp::WTSTickSlice* stra_get_ticks(const char*, uint32_t) override { return nullptr; }
    wtp::WTSOrdDtlSlice* stra_get_order_detail(const char*, uint32_t) override { return nullptr; }
    wtp::WTSOrdQueSlice* stra_get_order_queue(const char*, uint32_t) override { return nullptr; }
    wtp::WTSTransSlice* stra_get_transaction(const char*, uint32_t) override { return nullptr; }
    wtp::WTSTickData* stra_get_last_tick(const char*) override { return nullptr; }

    double stra_get_position(const char*, bool = false, int32_t = 3) override { return 0.0; }
    double stra_enum_position(const char*) override { return 0.0; }
    double stra_get_local_position(const char*) override { return 0.0; }
    double stra_get_local_closeprofit(const char*) override { return 0.0; }
    double stra_get_local_posprofit(const char*) override { return 0.0; }
    double stra_get_price(const char*) override { return 0.0; }
    double stra_get_undone(const char*) override { return 0.0; }

    void stra_sub_ticks(const char*) override {}
    void stra_sub_order_queues(const char*) override {}
    void stra_sub_order_details(const char*) override {}
    void stra_sub_transactions(const char*) override {}
    void stra_log_info(const char*) override {}
    void stra_log_debug(const char*) override {}
    void stra_log_error(const char*) override {}

    int totalBuyCalls() const { return buy_calls; }
    int totalSellCalls() const { return sell_calls; }
    int buyCallsFor(const std::string& c) const
    {
        auto it = buy_calls_by_code.find(c);
        return it != buy_calls_by_code.end() ? it->second : 0;
    }
    int sellCallsFor(const std::string& c) const
    {
        auto it = sell_calls_by_code.find(c);
        return it != sell_calls_by_code.end() ? it->second : 0;
    }
    int totalOrderCalls() const { return buy_calls + sell_calls; }
    int cancelCountFor(uint32_t lid) const
    {
        auto it = cancel_count_by_id.find(lid);
        return it != cancel_count_by_id.end() ? it->second : 0;
    }

    uint32_t tdate = 20261223;
    uint32_t hms = 1000;          // HHMM
    uint32_t secs_ssmmm = 0;      // SSmmm
    uint32_t next_localid = 1001;

    bool cancel_ok = true;
    int cancel_calls = 0;
    int cancel_all_calls = 0;
    int buy_calls = 0;
    int sell_calls = 0;
    int exit_calls = 0;

    std::vector<uint32_t> canceled_ids;
    std::vector<std::string> cancel_all_args;
    std::vector<PlacedOrder> placed;
    std::unordered_map<uint32_t, int> cancel_count_by_id;
    std::unordered_map<std::string, int> buy_calls_by_code;
    std::unordered_map<std::string, int> sell_calls_by_code;
    std::unordered_set<uint32_t> live_ids;
};

// MockUftCtx 是否漏 override stra_get_local_closeprofit / posprofit —— 基类若为纯虚编译期会报错; 先确认头文件。
// (下方若基类无此二纯虚, 多 override 会编译报错 —— 见编译验证修正。)

wtp::WTSTickData* makeTick(const std::string& code, uint32_t actiontime, double bid, double ask,
                           double last = 0.0, double bid_qty = 100.0, double ask_qty = 100.0,
                           double vol = 0.0, double total_vol = 0.0)
{
    wtp::WTSTickStruct ts{};
    std::strncpy(ts.code, code.c_str(), sizeof(ts.code) - 1);
    ts.action_date = 20261223;
    ts.action_time = actiontime;
    ts.bid_prices[0] = bid;
    ts.ask_prices[0] = ask;
    ts.bid_qty[0] = bid_qty;
    ts.ask_qty[0] = ask_qty;
    ts.price = (last > 0.0) ? last : (bid + ask) * 0.5;
    ts.pre_close = 1000.0;
    ts.open = 1000.0;
    ts.upper_limit = 1200.0;
    ts.lower_limit = 800.0;
    ts.volume = vol;
    ts.total_volume = total_vol > 0.0 ? total_vol : vol;
    return wtp::WTSTickData::create(ts);
}

wtp::WTSSessionInfo* makeDaySess(bool with_night = false)
{
    wtp::WTSSessionInfo* s = wtp::WTSSessionInfo::create("FD0900", "FD0900", 0);
    s->addTradingSection(900, 1015);
    s->addTradingSection(1030, 1130);
    s->addTradingSection(1330, 1500);
    if (with_night)
        s->addTradingSection(2100, 2300);
    return s;
}

struct CoordRig
{
    MockUftCtx ctx;
    FutuPortfolio pf;
    UnifiedOrderTracker tracker;
    FutuRiskMonitor rm;
    OrderRouter router;
    TradingState ts;
    PerformanceMonitor perf;

    wtp::wt_hashmap<std::string, std::unique_ptr<FutuQuoter>> quoters;
    wtp::wt_hashmap<std::string, std::unique_ptr<SpreadOptimizer>> spread_opts;
    std::unordered_map<std::string, std::unique_ptr<MarketDataContext>> market_data;
    std::unordered_map<std::string, std::unique_ptr<SignalAggregator>> signal_aggregators;

    CoordinatorConfig cfg;
    std::string anchor;
    std::vector<std::string> codes;
    std::vector<wtp::WTSSessionInfo*> sessions;

    std::unique_ptr<ToxicFlowDetector> tox;
    std::unique_ptr<CloseoutOrchestrator> orch;

    // 可控时钟状态
    uint32_t wall_hhmm = 1000;
    uint32_t wall_sec = 0;
    uint64_t steady_ms = 1'000'000ULL;
    uint64_t requote_wall_ms = 1'700'000'000'000ULL;
    uint64_t seq_replay_ms = 0; // 最近一次喂 tick 的 replay ms

    StrategyCoordinator coord;

    explicit CoordRig(const std::vector<std::string>& codes_ = {"SHFE.ao2609"},
                      wtp::WTSSessionInfo* sess_template = nullptr,
                      uint32_t break_sec = 10)
        : codes(codes_)
    {
        anchor = codes.empty() ? "" : codes[0];
        cfg.use_market_making = true;
        cfg.use_spread_arbitrage = false;
        cfg.use_signal_aggregator = true;
        cfg.use_toxicity_detector = false;
        cfg.use_spread_optimizer = true;
        cfg.use_self_trade_prevention = false;
        cfg.closeout_minutes_before = 5;
        cfg.close_time = 150000;
        cfg.night_close_time = 2300;
        cfg.night_minutes_before = 5;
        cfg.closeout_flatten_position = true;
        cfg.section_break_seconds_before = break_sec;
        cfg.requote_after_fill_min_interval_ms = 500;
        cfg.cold_start_confidence = 0.1;
        cfg.perf_enabled = true;
        cfg.bilateral_stats_log_interval_sec = 0; // 测试不写 bilateral 周期统计

        UnifiedTrackerConfig tcfg;
        tcfg.pending_cancel_timeout_ms = 100; // 100ms 基线超时退避, 测试用业务时间推进触发
        tcfg.cancel_max_retries = 5;
        tcfg.max_age_ms = 60000;              // 60s STALE 年龄上限, 避免普通测试意外 STALE
        tracker.setConfig(tcfg);

        RateLimits rl = rm.getRateLimits();
        rl.max_orders_per_sec = 0; // 默认不限速, ORDER_RATE 专项测试自行配置
        rl.max_cancels_per_sec = 0;
        rl.max_trades_per_sec = 0;
        rm.setRateLimits(rl);

        CloseoutConfig cc;
        cc.minutes_before = 5;
        cc.night_close_time = 2300;
        cc.night_minutes_before = 5;
        rm.setCloseoutConfig(cc);

        for (const auto& code : codes) {
            pf.addContract(code, 10.0, 1.0, 1.0, 1000.0, 200.0, 0.0);
            pf.seedDayAnchor(code, 1000.0);
            pf.resetDailyPnl();

            QuoterConfig qc;
            qc.code = code;
            qc.num_levels = 1;
            qc.base_spread = 4.0;
            qc.tick_size = 1.0;
            qc.base_qty = 10.0;
            qc.level_step = 1.0;
            qc.level_qty_multiplier = 0.7;
            qc.price_protection = true;
            qc.protect_ticks = 1.0;
            qc.max_price_deviation = 50.0;
            qc.use_bilateral_quote = false;
            qc.min_valid_qty = 1.0;
            qc.obligation_level = 0;
            qc.obligation_min_qty = 5.0;

            auto q = std::make_unique<FutuQuoter>();
            q->init(qc);
            q->setOrderTracker(&tracker);
            quoters[code] = std::move(q);

            GLFTParams gp;
            gp.base_spread = 4.0;
            gp.tick_size = 1.0;
            gp.phi = 0.0;
            gp.vol_scale = 0.0;
            gp.depth_sensitivity = 0.0;
            gp.no_depth_spread_mult = 1.0;
            gp.max_spread_mult = 4.0;
            gp.min_spread_mult = 1.0;
            gp.low_confidence_threshold = 0.0;
            gp.portfolio_max_delta = 0.0; // r_p = 0, 隔离 r_c 便于测试
            gp.skew_hysteresis = 0.0;
            auto opt = std::make_unique<SpreadOptimizer>(code);
            opt->setParams(gp);
            spread_opts[code] = std::move(opt);

            auto book = std::make_unique<MarketDataContext>();
            book->setContract(code, 1.0, 5);
            market_data.emplace(code, std::move(book));

            SignalAggregatorConfig scfg;
            scfg.warmup_ticks = 2;
            scfg.use_book_imbalance = true;
            scfg.volatility_window = 20;
            auto agg = std::make_unique<SignalAggregator>(scfg);
            signal_aggregators.emplace(code, std::move(agg));

        }

        // 所有合约共享同一个 session 表指针 (生命周期由本 rig sessions 管理)
        wtp::WTSSessionInfo* shared_sess = sess_template ? sess_template : makeDaySess(true);
        sessions.push_back(shared_sess);
        for (const auto& code : codes)
            coord.setSessionInfo(code, shared_sess);

        // 注入可控时钟 (默认模拟实盘墙钟模式 —— 休市/时段测试主战场)
        coord.setWallClockForTest([this](uint32_t& hhmm, uint32_t& sec_in_min) {
            hhmm = wall_hhmm;
            sec_in_min = wall_sec;
        });
        coord.setSteadyClockForTest([this] { return steady_ms; });
        rm.setMonotonicClockForTest([this] { return steady_ms; }); // RM 频控滑窗与协调器共用同一可控单调时钟
        coord.setRequoteClockForTest([this] { return requote_wall_ms; });

        ApplicationDeps deps;
        deps.portfolio = &pf;
        deps.order_tracker = &tracker;
        deps.risk_monitor = &rm;
        deps.order_router = &router;
        deps.router = &router;
        deps.trading_state = &ts;
        deps.quoters = &quoters;
        deps.spread_opts = &spread_opts;
        deps.market_data = &market_data;
        deps.signal_aggregators = &signal_aggregators;
        deps.perf_monitor = &perf;
        deps.anchor_code = &anchor;
        deps.strategy_id = "w2c_test";

        if (tox) {
            deps.toxicity = tox.get();
        }

        // CloseoutOrchestrator (接 deps.cfg 指向 rig.cfg 成员, 生命周期稳定)
        ApplicationDeps odeps;
        odeps.portfolio = &pf;
        odeps.order_tracker = &tracker;
        odeps.risk_monitor = &rm;
        odeps.order_router = &router;
        odeps.trading_state = &ts;
        odeps.executor = nullptr;
        odeps.anchor_code = &anchor;
        odeps.cfg = &cfg;
        odeps.strategy_id = "w2c_test";
        odeps.cancel_all_quotes = [this](wtp::IUftStraCtx* c) {
            for (auto& kv : quoters) {
                if (kv.second)
                    kv.second->cancelAll(c);
            }
        };
        orch = std::make_unique<CloseoutOrchestrator>();
        orch->setDeps(odeps);
        deps.closeout_orch = orch.get();

        coord.setConfig(cfg);
        coord.wireDeps(deps);
        // wireDeps 拷贝的是 deps, 同步 _risk_coord 使用的 cfg/quote_chain 已由 wireDeps 内部处理
    }

    ~CoordRig()
    {
        for (auto* s : sessions) {
            if (s)
                s->release();
        }
        sessions.clear();
    }

    // 重新接线依赖 (用于测试中途注入 ToxicFlowDetector 等可选模块; 须在开始喂 tick 前调用)
    void rewire(ToxicFlowDetector* tox_ptr)
    {
        ApplicationDeps deps;
        deps.portfolio = &pf;
        deps.order_tracker = &tracker;
        deps.risk_monitor = &rm;
        deps.order_router = &router;
        deps.router = &router;
        deps.trading_state = &ts;
        deps.quoters = &quoters;
        deps.spread_opts = &spread_opts;
        deps.market_data = &market_data;
        deps.signal_aggregators = &signal_aggregators;
        deps.perf_monitor = &perf;
        deps.toxicity = tox_ptr;
        deps.anchor_code = &anchor;
        deps.strategy_id = "w2c_test";
        deps.closeout_orch = orch.get();
        coord.wireDeps(deps);
    }

    FutuQuoter* quoter(const std::string& code)
    {
        auto it = quoters.find(code);
        return it != quoters.end() ? it->second.get() : nullptr;
    }
    SpreadOptimizer* spreadOpt(const std::string& code)
    {
        auto it = spread_opts.find(code);
        return it != spread_opts.end() ? it->second.get() : nullptr;
    }
    SignalAggregator* aggregator(const std::string& code)
    {
        auto it = signal_aggregators.find(code);
        return it != signal_aggregators.end() ? it->second.get() : nullptr;
    }

    void setWall(uint32_t hhmm, uint32_t sec)
    {
        wall_hhmm = hhmm;
        wall_sec = sec;
    }

    void syncCtxTimeFromActiontime(uint32_t actiontime)
    {
        ctx.hms = futu::hhmmFromActionTime(actiontime);
        ctx.secs_ssmmm = actiontime % 100000u;
    }

    // 喂一笔 tick 走完整 processTick (同步引擎/RM/router 的 exchange 时钟, 与生产 on_tick 一致)
    ProcessingResult feed(const std::string& code, uint32_t actiontime, double bid, double ask,
                          double bid_qty = 100.0, double ask_qty = 100.0, bool sync_ctx = true,
                          double vol = 0.0, double total_vol = 0.0)
    {
        wtp::WTSTickData* t = makeTick(code, actiontime, bid, ask, 0.0, bid_qty, ask_qty, vol, total_vol);
        const uint64_t rms = futu::replayMsFromTick(t);
        if (sync_ctx)
            syncCtxTimeFromActiontime(actiontime);
        rm.setCurrentTime(rms);
        coord.setExchangeTime(rms);
        router.setNowMs(rms);
        seq_replay_ms = rms;
        ProcessingResult r = coord.processTick(&ctx, code.c_str(), t, rms, 0);
        t->release();
        return r;
    }
};

} // namespace

namespace
{

// 释放某合约 quoter 当前跟踪的所有订单槽位 (模拟撤成终态回报到达, 让槽位空出)
void ackCancelAllSlots(CoordRig& r, const std::string& code)
{
    FutuQuoter* q = r.quoter(code);
    if (!q)
        return;
    const std::vector<uint32_t> ids = r.tracker.getOrderIdsForContract(code);
    for (uint32_t id : ids)
        q->onOrder(id, true, 0.0, 1000, 0);
}

// 在 tracker 与 quoter 中构造一笔 pending_cancel 超时的 MM 单 (不经 quoter 槽位也可, 仅 tracker 维护路径)
uint32_t seedPendingTimeoutOrder(CoordRig& r, const std::string& code, uint64_t place_time, uint64_t cancel_time)
{
    uint32_t lid = r.ctx.next_localid++;
    r.tracker.trackMMOrder(lid, 0, code, 999.0, 5.0, 1000.0, place_time, true);
    r.tracker.markPendingCancel(lid, CancelReason::MANUAL, cancel_time);
    return lid;
}

// 驱动 tracker 重试耗尽升级为 zombie 并触发协调器 zombie 处置 (返回 zombie 订单 localid)
uint32_t driveOneZombieEscalation(CoordRig& r, const std::string& code, uint64_t t0)
{
    UnifiedTrackerConfig tcfg = r.tracker.getConfig();
    tcfg.pending_cancel_timeout_ms = 100;
    tcfg.cancel_max_retries = 1;
    r.tracker.setConfig(tcfg);

    const uint32_t lid = seedPendingTimeoutOrder(r, code, t0 - 1000, t0);

    TickContext tc;
    tc.code = code;
    tc.timestamp = t0 + 150; // 第 1 次超时 (elapsed 150 >= 100) -> 重试 #1
    tc.mid = 999.0;
    tc.tick_size = 1.0;
    r.coord.processAutoCancel(&r.ctx, tc);

    tc.timestamp = t0 + 400; // 第 2 次到期 (elapsed 280 >= 100<<1=200), retry_count=1 >= max=1 -> ZOMBIE
    r.coord.processAutoCancel(&r.ctx, tc);
    return lid;
}

// 在 TickContext 上直接构造可报价上下文供 processQuoting 单测调用
TickContext makeDirectQuoteContext(CoordRig& r, const std::string& code, wtp::WTSTickData* tick,
                                   double mid = 1000.0)
{
    TickContext tc;
    tc.code = code;
    tc.bid_px = mid - 1.0;
    tc.ask_px = mid + 1.0;
    tc.mid = mid;
    tc.last_px = mid;
    tc.tick_size = 1.0;
    tc.upper_limit = 1200.0;
    tc.lower_limit = 800.0;
    tc.timestamp = futu::linearMsOfDay(tick->actiontime());
    tc.actiontime = tick->actiontime();
    tc.time_hms = futu::hhmmFromActionTime(tick->actiontime());
    tc.secs_in_min = futu::secFromActionTime(tick->actiontime());
    tc.is_trading_session = true;
    tc.cs_valid = r.pf.getContractSnapshot(code, tc.cs);
    tc.quoter = r.quoter(code);
    tc.spread_opt = r.spreadOpt(code);
    tc.aggregator = r.aggregator(code);
    return tc;
}

uint32_t hhmmssmmmFromDayMs(uint64_t ms)
{
    const uint64_t h = ms / 3600000ULL; ms %= 3600000ULL;
    const uint64_t m = ms / 60000ULL; ms %= 60000ULL;
    const uint64_t s = ms / 1000ULL;
    const uint64_t rem = ms % 1000ULL;
    return static_cast<uint32_t>(h * 10000000ULL + m * 100000ULL + s * 1000ULL + rem);
}

ProcessingResult feedAtDayMs(CoordRig& r, const std::string& code, uint64_t day_ms,
                             double bid, double ask, double bq = 100.0, double aq = 100.0,
                             double vol = 0.0, double total_vol = 0.0)
{
    r.wall_hhmm = static_cast<uint32_t>((day_ms / 3600000ULL) * 100ULL + ((day_ms / 60000ULL) % 60ULL));
    r.wall_sec = static_cast<uint32_t>((day_ms / 1000ULL) % 60ULL);
    const uint32_t actiontime = hhmmssmmmFromDayMs(day_ms);
    return r.feed(code, actiontime, bid, ask, bq, aq, true, vol, total_vol);
}

constexpr uint64_t dayMsOf(uint64_t h, uint64_t m = 0, uint64_t s = 0, uint64_t ms = 0)
{
    return ((h * 60ULL + m) * 60ULL + s) * 1000ULL + ms;
}

} // namespace

//==============================================================================
// 1. CORE-01 休市边界与补挂硬门 (sectionBreakSecondsBefore = 10 / 30 / 60)
//==============================================================================

TEST(W2C_SECTION_BREAK, SecBefore10EntryThenRequoteAndTicksPlaceZeroOrders)
{
    CoordRig r({"SHFE.ao2609"}, makeDaySess(false), 10);
    const std::string code = "SHFE.ao2609";

    // 11:29:40 距 11:30 还有 20s (> 10s 窗口) → 未进 break, 正常挂出初始报价
    r.setWall(1129, 40);
    r.feed(code, 112940000, 999.0, 1001.0);
    ASSERT_FALSE(r.coord.isSectionBreakActive());
    ASSERT_GT(r.ctx.totalOrderCalls(), 0);
    const int buy0 = r.ctx.totalBuyCalls();
    const int sell0 = r.ctx.totalSellCalls();

    // 推进到 11:29:51 进入 break ([11:29:50, 11:30:00)) → 立即撤全部报价并停报
    r.setWall(1129, 51);
    const uint64_t early5_before = r.perf.getEarlyExitCount(5);
    r.feed(code, 112951000, 999.0, 1001.0);
    EXPECT_TRUE(r.coord.isSectionBreakActive());
    EXPECT_EQ(r.perf.getEarlyExitCount(5), early5_before + 1);

    // 连续注入多笔撤终态/成交触发的 requoteAfterFill (from_fill=true 与 false) 以及后续 break tick
    uint32_t ms_of_min = 52;
    for (int i = 0; i < 8; ++i) {
        r.setWall(1129, 52 + i);
        r.requote_wall_ms += 300; // requote 节流窗口也放行, 证明是休市硬门拦截而非节流拦截
        const uint64_t biz = r.seq_replay_ms + 1000ULL * (i + 1);
        EXPECT_FALSE(r.coord.requoteAfterFill(&r.ctx, code, biz, true));
        EXPECT_FALSE(r.coord.requoteAfterFill(&r.ctx, code, biz, false));
        r.feed(code, 112900000 + (52 + i) * 1000u, 999.0, 1001.0);
        (void)ms_of_min;
        EXPECT_TRUE(r.coord.isSectionBreakActive());
    }
    EXPECT_EQ(r.ctx.totalBuyCalls(), buy0);
    EXPECT_EQ(r.ctx.totalSellCalls(), sell0);
}

namespace
{
void runBreakEntryBoundaryScenario(uint32_t break_sec, uint32_t enter_mmss_hhmm, uint32_t enter_sec,
                                   uint32_t pre_sec_before)
{
    CoordRig r({"SHFE.ao2609"}, makeDaySess(false), break_sec);
    const std::string code = "SHFE.ao2609";

    // 窗口开始前 5s (11:30 - break_sec - 5) 不触发
    const uint32_t start_total_sec = (11u * 60u + 30u) * 60u - break_sec;
    const uint32_t pre_total_sec = start_total_sec - pre_sec_before;
    const uint32_t pre_hhmm = (pre_total_sec / 3600u) * 100u + ((pre_total_sec / 60u) % 60u);
    const uint32_t pre_sec = pre_total_sec % 60u;

    r.setWall(pre_hhmm, pre_sec);
    const uint32_t pre_action = pre_hhmm * 100000u + pre_sec * 1000u;
    r.feed(code, pre_action, 999.0, 1001.0);
    EXPECT_FALSE(r.coord.isSectionBreakActive()) << "break_sec=" << break_sec << " 提前进入 break";

    // 进入窗口后 1s (如 10s→11:29:51, 30s→11:29:31, 60s→11:29:01) 必触发
    r.setWall(enter_mmss_hhmm, enter_sec);
    const uint32_t enter_action = enter_mmss_hhmm * 100000u + enter_sec * 1000u;
    r.feed(code, enter_action, 999.0, 1001.0);
    ASSERT_TRUE(r.coord.isSectionBreakActive()) << "break_sec=" << break_sec << " 未按时进入 break";

    const int buy0 = r.ctx.totalBuyCalls();
    const int sell0 = r.ctx.totalSellCalls();
    for (int i = 0; i < 3; ++i) {
        r.requote_wall_ms += 500;
        EXPECT_FALSE(r.coord.requoteAfterFill(&r.ctx, code, r.seq_replay_ms + 1000ULL * (i + 1), true));
        r.feed(code, enter_action + 1000u * (i + 1), 999.0, 1001.0);
    }
    EXPECT_EQ(r.ctx.totalBuyCalls(), buy0);
    EXPECT_EQ(r.ctx.totalSellCalls(), sell0);
}
} // namespace

TEST(W2C_SECTION_BREAK, SecBefore30EntryBoundary) { runBreakEntryBoundaryScenario(30, 1129, 31, 5); }
TEST(W2C_SECTION_BREAK, SecBefore60EntryBoundary) { runBreakEntryBoundaryScenario(60, 1129, 1, 5); }

TEST(W2C_SECTION_BREAK, BreakActivePeriodicIdempotentRecancelAndNoResumeUntil1330)
{
    CoordRig r({"SHFE.ao2609"}, makeDaySess(false), 10);
    const std::string code = "SHFE.ao2609";

    r.setWall(1129, 40);
    r.feed(code, 112940000, 999.0, 1001.0);
    ASSERT_GT(r.ctx.totalOrderCalls(), 0);

    r.setWall(1129, 55);
    r.feed(code, 112955000, 999.0, 1001.0);
    ASSERT_TRUE(r.coord.isSectionBreakActive());

    // 清空首轮撤成槽位, 模拟 break 期间因「迟挂/撤拒残留」又在 quoter 槽内出现活单
    ackCancelAllSlots(r, code);
    FutuQuoter* q = r.quoter(code);
    const uint32_t stray_ids_before = r.ctx.next_localid;
    q->refreshQuotes(&r.ctx, FutuQuoter::QuoteRequest{
        1000.0, 996.0, 1004.0, 1.0, true, true, r.seq_replay_ms,
        1200.0, 800.0, 999.0, 1001.0, 1129, 56,
        RiskVerdict{}, StrategyInputs{}
    });
    // 若直接 refreshQuotes 因 min 检查未挂出, 兜底确认槽内确有单再测补撤
    bool has_stray = false;
    for (const auto& po : r.ctx.placed)
        if (po.localid >= stray_ids_before)
            has_stray = true;
    ASSERT_TRUE(has_stray) << "测试前提: break 中模拟的迟到/残留 MM 单已入槽";

    // 500ms 内推进 tick: 被节流不多发; 推进 steady > 500ms 后再次幂等 cancelAll 把残留单撤掉
    const int cancel0 = r.ctx.cancel_calls;
    r.steady_ms += 100; // < 500ms 节流窗
    r.feed(code, 112957000, 999.0, 1001.0);
    const int cancel_after_100ms = r.ctx.cancel_calls;

    r.steady_ms += 600; // 累计 +700ms > 500ms → 触发 break 活跃期补撤
    r.feed(code, 112958000, 999.0, 1001.0);
    EXPECT_GT(r.ctx.cancel_calls, cancel_after_100ms) << "break 活跃期超过 500ms 未做幂等补撤 (cancel0=" << cancel0 << ")";
    EXPECT_TRUE(r.coord.isSectionBreakActive());

    // 午休空隙 (12:00, 13:00) 仍视为 break 不报价; 到 13:30 午后开盘恢复正常可报价
    r.setWall(1200, 0);
    r.feed(code, 120000000, 999.0, 1001.0);
    EXPECT_TRUE(r.coord.isSectionBreakActive());
    r.setWall(1300, 0);
    r.feed(code, 130000000, 999.0, 1001.0);
    EXPECT_TRUE(r.coord.isSectionBreakActive());

    // 模拟 break 期间发出的撤单陆续收到 onOrder 终态回报清槽 (B+ 槽位在未收到终态前保留 id 防双单)
    ackCancelAllSlots(r, code);
    const int buy_before_1330 = r.ctx.totalBuyCalls();
    r.setWall(1330, 0);
    r.feed(code, 133000000, 999.0, 1001.0);
    EXPECT_FALSE(r.coord.isSectionBreakActive());
    EXPECT_GT(r.ctx.totalBuyCalls(), buy_before_1330) << "13:30 午休结束应恢复做市报价";
}

TEST(W2C_SECTION_BREAK, FeedGap112945To113002WithLaggedCtxTimeNeverPenetrates)
{
    // 场景 A: sectionBreakSecondsBefore = 10 (break 硬门拦截)
    {
        CoordRig r({"SHFE.ao2609"}, makeDaySess(false), 10);
        const std::string code = "SHFE.ao2609";

        r.setWall(1129, 45);
        r.feed(code, 112945000, 999.0, 1001.0);
        ASSERT_GT(r.ctx.totalBuyCalls(), 0);
        ASSERT_FALSE(r.coord.isSectionBreakActive());

        // 断供 17s: 引擎 stra_get_time()/stra_get_secs() 冻结在最后一笔 11:29:45 (滞后), 墙钟与当前 tick actiontime 已到 11:30:02
        r.ctx.hms = 1129;
        r.ctx.secs_ssmmm = 45000;
        r.setWall(1130, 2);
        const int buy0 = r.ctx.totalBuyCalls();
        const int sell0 = r.ctx.totalSellCalls();
        r.feed(code, 113002000, 999.0, 1001.0, 100.0, 100.0, false /*sync_ctx=false 保持 ctx 时间冻结 11:29:45*/);

        EXPECT_EQ(r.ctx.hms, 1129u); // 验证测试前提: 引擎时间确实滞后冻结在 11:29
        EXPECT_EQ(r.ctx.totalBuyCalls(), buy0) << "11:30:02 拿滞后 11:29 穿透挂了买单!";
        EXPECT_EQ(r.ctx.totalSellCalls(), sell0) << "11:30:02 拿滞后 11:29 穿透挂了卖单!";
        EXPECT_TRUE(r.coord.isSectionBreakActive());
    }

    // 场景 B: sectionBreakSecondsBefore = 0 (break 关闭时 preCheck bStrict=true 仍拦截 1130 最后一分钟!)
    {
        CoordRig r({"SHFE.ao2609"}, makeDaySess(false), 0);
        const std::string code = "SHFE.ao2609";
        r.setWall(1129, 45);
        r.feed(code, 112945000, 999.0, 1001.0);
        const int buy0 = r.ctx.totalBuyCalls();
        const int sell0 = r.ctx.totalSellCalls();
        const uint64_t early6_before = r.perf.getEarlyExitCount(6);

        r.ctx.hms = 1129; // 滞后引擎时间 1129, 非严格 isInTradingTime(1129) 会误判交易中!
        r.ctx.secs_ssmmm = 45000;
        r.setWall(1130, 2);
        r.feed(code, 113002000, 999.0, 1001.0, 100.0, 100.0, false);

        EXPECT_EQ(r.ctx.totalBuyCalls(), buy0) << "preCheck 非严格 1129 覆盖穿透挂了买单!";
        EXPECT_EQ(r.ctx.totalSellCalls(), sell0);
        EXPECT_GT(r.perf.getEarlyExitCount(6), early6_before) << "应由严格时段 preCheck false 早退 (桶6)";
    }
}

TEST(W2C_SECTION_BREAK, RequoteBlockedInsideBreakEvenBeforeNextTickAndSessionResetClearsFlag)
{
    CoordRig r({"SHFE.ao2609"}, makeDaySess(false), 30);
    const std::string code = "SHFE.ao2609";

    r.setWall(1128, 40);
    r.feed(code, 112840000, 999.0, 1001.0);
    ASSERT_FALSE(r.coord.isSectionBreakActive());

    // 正向对照: 11:28:50 非休市非 break, 槽位清空后 requoteAfterFill 确实能补挂出单 (证明夹具可补挂, 非恒假测试)
    ackCancelAllSlots(r, code);
    r.setWall(1128, 50);
    r.requote_wall_ms += 1000;
    const int buy_pos_before = r.ctx.totalBuyCalls();
    EXPECT_TRUE(r.coord.requoteAfterFill(&r.ctx, code, r.seq_replay_ms + 10000, true));
    EXPECT_GT(r.ctx.totalBuyCalls(), buy_pos_before);

    // 11:29:35 (距 11:30 仅 25s < 30s): 尚无新 tick 到达, TdSpi 回调触发 requoteAfterFill ——
    // isInSectionBreakNow 按当前墙钟实时判 break, 不依赖 _section_break_active 已被某笔 tick 置位!
    ackCancelAllSlots(r, code);
    r.setWall(1129, 35);
    EXPECT_FALSE(r.coord.isSectionBreakActive()); // 首笔 break tick 尚未到达
    r.requote_wall_ms += 100000;                  // 节流窗口早已过
    const int buy_b_before = r.ctx.totalBuyCalls();
    const int sell_b_before = r.ctx.totalSellCalls();
    EXPECT_FALSE(r.coord.requoteAfterFill(&r.ctx, code, r.seq_replay_ms + 30000, true));
    EXPECT_FALSE(r.coord.requoteAfterFill(&r.ctx, code, r.seq_replay_ms + 30000, false));
    EXPECT_EQ(r.ctx.totalBuyCalls(), buy_b_before);
    EXPECT_EQ(r.ctx.totalSellCalls(), sell_b_before);

    // 一笔 tick 进入 break 后, resetSession 必须复位 _section_break_active
    r.setWall(1129, 40);
    r.feed(code, 112940000, 999.0, 1001.0);
    ASSERT_TRUE(r.coord.isSectionBreakActive());
    r.coord.resetSession();
    EXPECT_FALSE(r.coord.isSectionBreakActive()) << "resetSession 未复位 _section_break_active (跨 session 残留)";
}

//==============================================================================
// 2. CORE-01 requoteAfterFill closeout 硬门 (含 COMPLETED 到复位窗口)
//==============================================================================

TEST(W2C_REQUOTE_GATES, CloseoutActiveAndCompletedBlockRequoteUntilIdle)
{
    CoordRig r({"SHFE.ao2609"}, makeDaySess(false), 10);
    const std::string code = "SHFE.ao2609";

    r.setWall(1000, 0);
    r.feed(code, 100000000, 999.0, 1001.0);
    ackCancelAllSlots(r, code);

    // 正向对照: closeout IDLE 时 requoteAfterFill 可正常补挂
    r.requote_wall_ms += 10000;
    EXPECT_TRUE(r.coord.requoteAfterFill(&r.ctx, code, r.seq_replay_ms + 1000, true));
    ackCancelAllSlots(r, code);

    // 活跃平仓态 (DRAINING): isCloseoutActivelyFlattening=true, isCloseoutActiveForMmPause=true
    r.rm.markCloseoutTriggered(0);
    r.rm.markCloseoutDraining(0);
    EXPECT_TRUE(r.rm.isCloseoutActivelyFlattening());
    EXPECT_TRUE(r.rm.isCloseoutActiveForMmPause());
    int buy0 = r.ctx.totalBuyCalls(), sell0 = r.ctx.totalSellCalls();
    r.requote_wall_ms += 10000;
    EXPECT_FALSE(r.coord.requoteAfterFill(&r.ctx, code, r.seq_replay_ms + 2000, true));
    EXPECT_FALSE(r.coord.requoteAfterFill(&r.ctx, code, r.seq_replay_ms + 2000, false));
    EXPECT_EQ(r.ctx.totalBuyCalls(), buy0);
    EXPECT_EQ(r.ctx.totalSellCalls(), sell0);

    // COMPLETED 状态: isCloseoutActivelyFlattening=false 但 isCloseoutActiveForMmPause=true (非 IDLE 暂停窗口)
    r.rm.markCloseoutCompleted(0);
    EXPECT_FALSE(r.rm.isCloseoutActivelyFlattening());
    EXPECT_TRUE(r.rm.isCloseoutActiveForMmPause());
    r.ts.exitToQuoting(); // 即使 trading_state 已翻回 QUOTING, 非 IDLE closeout 门仍拦截 MM 补挂
    r.requote_wall_ms += 10000;
    EXPECT_FALSE(r.coord.requoteAfterFill(&r.ctx, code, r.seq_replay_ms + 3000, true));
    EXPECT_EQ(r.ctx.totalBuyCalls(), buy0);
    EXPECT_EQ(r.ctx.totalSellCalls(), sell0);

    // 复位回 IDLE 后补挂恢复 (证明拦截来自 closeout 门而非永久卡死)
    r.rm.resetCloseout(false);
    EXPECT_FALSE(r.rm.isCloseoutActiveForMmPause());
    r.requote_wall_ms += 10000;
    EXPECT_TRUE(r.coord.requoteAfterFill(&r.ctx, code, r.seq_replay_ms + 4000, true));
}

//==============================================================================
// 3. CORE-07 撤单维护前置解耦 (任何早退都不冻结撤单确认/重发与 zombie 维护)
//==============================================================================

TEST(W2C_CANCEL_MAINT, TimeoutRetryContinuesOnStage0CloseoutEarlyReturn)
{
    CoordRig r({"SHFE.ao2609"}, makeDaySess(false), 10);
    const std::string code = "SHFE.ao2609";

    r.setWall(1000, 0);
    r.feed(code, 100000000, 999.0, 1001.0);
    const uint64_t t0 = r.seq_replay_ms;

    // 先进入 closeout DRAINING → 后续每拍 Stage 0 processTrigger 返回 true 提前 return
    r.rm.markCloseoutTriggered(0);
    r.rm.markCloseoutDraining(0);

    const uint32_t lid = seedPendingTimeoutOrder(r, code, t0 - 10000, t0);
    const uint64_t e4_0 = r.perf.getEarlyExitCount(4);

    r.steady_ms += 10;
    r.feed(code, 100000250, 999.0, 1001.0); // now_ms = t0 + 250ms (> 100ms 超时) — Stage 0 早退
    EXPECT_GE(r.ctx.cancelCountFor(lid), 1) << "Stage 0 closeout 早退冻结了超时撤单重发";
    EXPECT_EQ(r.perf.getEarlyExitCount(4), e4_0 + 1);

    r.steady_ms += 1200; // 推进单调时钟过非报价态外层 1s 节流窗, 业务时钟也推进 2s 过指数退避
    r.feed(code, 100002000, 999.0, 1001.0);
    EXPECT_GE(r.ctx.cancelCountFor(lid), 2) << "closeout 持续早退期间后续维护节拍停摆";
    EXPECT_GE(r.perf.getEarlyExitCount(4), e4_0 + 2);
}

TEST(W2C_CANCEL_MAINT, TimeoutRetryContinuesOnSectionBreakEarlyReturn)
{
    CoordRig r({"SHFE.ao2609"}, makeDaySess(false), 10);
    const std::string code = "SHFE.ao2609";

    r.setWall(1129, 40);
    r.feed(code, 112940000, 999.0, 1001.0);
    const uint64_t t0 = r.seq_replay_ms;
    const uint32_t lid = seedPendingTimeoutOrder(r, code, t0 - 10000, t0);

    // 进入 break (11:29:55) 并连续推进 break 内 tick —— Stage 0.5 每拍 return true
    r.setWall(1129, 55);
    r.steady_ms += 50;
    r.feed(code, 112955100, 999.0, 1001.0); // t = 11:29:55.1
    const uint64_t t_break1 = r.seq_replay_ms;
    // 重新用 break 内业务时刻对齐 markPendingCancel 的 cancel_time 以确保退避基准准确
    r.tracker.clearPendingCancel(lid);
    r.tracker.markPendingCancel(lid, CancelReason::MANUAL, t_break1 - 300);

    r.steady_ms += 50;
    r.feed(code, 112955400, 999.0, 1001.0); // +0.3s > 100ms 超时, 仍处 break
    EXPECT_GE(r.ctx.cancelCountFor(lid), 1) << "break 早退期间超时撤单未重发";

    r.steady_ms += 1100;
    r.feed(code, 112957000, 999.0, 1001.0); // +1.6s > 200ms 退避, 仍在 break (11:29:57)
    EXPECT_GE(r.ctx.cancelCountFor(lid), 2) << "break 长窗口内撤单重试退避冻结";
    EXPECT_TRUE(r.coord.isSectionBreakActive());
}

TEST(W2C_CANCEL_MAINT, TimeoutRetryContinuesOnRiskHaltAndPreCheckEarlyReturns)
{
    // A) checkRisk false (qphase=RISK_HALTED) 早退: Stage 4 return, 维护仍跑
    {
        CoordRig r({"SHFE.ao2609"}, makeDaySess(false), 10);
        const std::string code = "SHFE.ao2609";
        r.setWall(1000, 0);
        r.feed(code, 100000000, 999.0, 1001.0);
        const uint64_t t0 = r.seq_replay_ms;
        const uint32_t lid = seedPendingTimeoutOrder(r, code, t0 - 5000, t0 - 500);

        // 置 RM 硬停 (IRREVERSIBLE 不会在同拍 checkAndRecover 自动恢复, 确保走 checkRisk false 早退且 qphase 保持 RISK_HALTED)
        r.rm.haltTrading(RiskCategory::IRREVERSIBLE, 0.0, false);
        r.ts.setQuotingPhase(QuotingPhase::RISK_HALTED);
        const uint64_t e7_0 = r.perf.getEarlyExitCount(7);
        r.steady_ms += 50;
        r.feed(code, 100001000, 999.0, 1001.0); // t0 + 1000ms
        EXPECT_GT(r.perf.getEarlyExitCount(7), e7_0) << "未走 checkRisk false 早退 (前提校验)";
        EXPECT_GE(r.ctx.cancelCountFor(lid), 1) << "checkRisk false 早退冻结了撤单超时重发";
    }

    // B) preCheck false (锁板/单边盘口 bid=0) 早退: 撤单维护仍跑
    {
        CoordRig r({"SHFE.ao2609"}, makeDaySess(false), 10);
        const std::string code = "SHFE.ao2609";
        r.setWall(1000, 0);
        r.feed(code, 100000000, 999.0, 1001.0);
        const uint64_t t0 = r.seq_replay_ms;
        const uint32_t lid = seedPendingTimeoutOrder(r, code, t0 - 5000, t0 - 500);

        const uint64_t e6_0 = r.perf.getEarlyExitCount(6);
        r.steady_ms += 50;
        r.feed(code, 100001000, 0.0, 1001.0); // bid1 = 0 → preCheck false
        EXPECT_GT(r.perf.getEarlyExitCount(6), e6_0);
        EXPECT_GE(r.ctx.cancelCountFor(lid), 1) << "preCheck false 早退冻结了撤单超时重发";
    }
}

TEST(W2C_CANCEL_MAINT, ZombieHaltReleasedDuringHaltAndRouterEscalationRuns)
{
    // P0 补强: 用三段下单原串 INE.ec.ec2607 —— 旧 stdCodeToFullCode 会把它改写成两段 (对两段输入旧测试不敏感)
    CoordRig r({"INE.ec.ec2607"}, makeDaySess(false), 10);
    const std::string code = "INE.ec.ec2607";

    r.setWall(1000, 0);
    r.feed(code, 100000000, 999.0, 1001.0);
    const uint64_t t0 = r.seq_replay_ms;

    // 1) 触发一笔 MM zombie 升级: setZombieHalt 与 stra_cancel_all(下单原码 ci.code) 都执行
    const uint32_t zlid = driveOneZombieEscalation(r, code, t0 + 1000);
    EXPECT_TRUE(r.rm.isZombieHalted(code));
    UnifiedOrderInfo oi;
    ASSERT_TRUE(r.tracker.getOrderInfoCopy(zlid, oi));
    EXPECT_TRUE(oi.isZombie());
    ASSERT_GT(r.ctx.cancel_all_calls, 0);
    EXPECT_EQ(r.ctx.cancel_all_args.back(), code) << "stra_cancel_all 必须传下单登记原串, 不改写/不传空串";
    EXPECT_FALSE(r.ctx.cancel_all_args.back().empty());

    // 2) zombie 单迟到终态终于清账 (tracker untrack + quoter 槽清理), 但策略处于 RISK_HALTED 早退态
    r.tracker.untrackOrder(zlid);
    r.rm.haltTrading(RiskCategory::IRREVERSIBLE, 0.0, false);
    r.ts.setQuotingPhase(QuotingPhase::RISK_HALTED);
    r.steady_ms += 2000; // 过非报价态外层 1s 维护节流窗
    r.feed(code, 100010000, 999.0, 1001.0); // t0 + 10s
    EXPECT_FALSE(r.rm.isZombieHalted(code)) << "RISK_HALTED 早退期间 retainZombieHalts 释放停摆!";
    EXPECT_EQ(r.ts.qphase.load(), QuotingPhase::RISK_HALTED); // 释放 zombie 闩锁不等于解除风控 RISK_HALTED
}

TEST(W2C_CANCEL_MAINT, ZombieHaltReleasedDuringSectionBreakAndRouterStaleCancelsEscalate)
{
    CoordRig r({"SHFE.ao2609"}, makeDaySess(false), 10);
    const std::string code = "SHFE.ao2609";

    r.setWall(1129, 40);
    r.feed(code, 112940000, 999.0, 1001.0);
    const uint64_t t0 = r.seq_replay_ms;

    const uint32_t zlid = driveOneZombieEscalation(r, code, t0 + 1000);
    ASSERT_TRUE(r.rm.isZombieHalted(code));

    // 提交一笔 router ARBITRAGE 单并发起撤单 (标记 pending_cancel), 模拟后续断供超时无人重发
    auto sub = r.router.submitSell(&r.ctx, code.c_str(), 1005.0, 2.0, Source::ARBITRAGE);
    ASSERT_FALSE(sub.localids.empty());
    const uint32_t router_lid = sub.localids[0];
    r.router.cancelOrder(&r.ctx, router_lid);
    const int router_cancel0 = r.ctx.cancelCountFor(router_lid);

    // zombie 在 router/tick 推进前清掉, 随后进入 break 早退态
    r.tracker.untrackOrder(zlid);

    // 进入 break (11:29:55), 并在 break 内推进 >2s 使 router pending_cancel 超宽限期
    r.setWall(1129, 55);
    r.steady_ms += 50;
    r.feed(code, 112955100, 999.0, 1001.0);
    r.steady_ms += 4000; // 过外层 1s 维护节流
    // 注意 feed 会用 actiontime 更新 router.setNowMs(replayMs) —— 构造与上次 tick 间隔 >2.5s 的 tick actiontime
    r.feed(code, 112958000, 999.0, 1001.0); // 11:29:58, 距上一 tick 11:29:55.1 已 2.9s (>2s 宽限)

    EXPECT_TRUE(r.coord.isSectionBreakActive());
    EXPECT_FALSE(r.rm.isZombieHalted(code)) << "break 早退期间 retainZombieHalts 释放停摆!";
    EXPECT_GT(r.ctx.cancelCountFor(router_lid), router_cancel0)
        << "break 早退期间 OrderRouter::escalateStaleCancels 未运行 (router 超宽限撤单未重发)";
}

TEST(W2C_CANCEL_MAINT, ReconcileSlotsWithTrackerConvergesTrackerMissDuringHaltAndRequotingResumes)
{
    CoordRig r({"SHFE.ao2609"}, makeDaySess(false), 10);
    const std::string code = "SHFE.ao2609";

    r.setWall(1000, 0);
    r.feed(code, 100000000, 999.0, 1001.0);
    FutuQuoter* q = r.quoter(code);
    ASSERT_TRUE(q != nullptr);

    // 找出买方槽位订单 id: 模拟成交全成后先 untrackOrder 但 on_order 终态回报丢失 (槽位仍留 id)
    uint32_t orphan_id = 0;
    for (const auto& po : r.ctx.placed) {
        if (po.code == code && po.is_bid) {
            orphan_id = po.localid;
            break;
        }
    }
    ASSERT_NE(orphan_id, 0u);
    ASSERT_TRUE(q->isMyOrder(orphan_id)) << "测试前提: 孤儿 id 在 quoter 槽位映射内";
    r.tracker.untrackOrder(orphan_id);
    UnifiedOrderInfo tmp_oi;
    EXPECT_FALSE(r.tracker.getOrderInfoCopy(orphan_id, tmp_oi));

    // 将 quoter 收敛宽限期置 0 (O 的 reconcile 用真实 steady 计量 missAge, grace=0 即第二轮即刻收敛),
    // 再用 C 的 steady 时钟推进控制 C 侧 1s reconcile 节流, 全程不真睡。
    q->setReconcileGraceMs(0);

    // 置于 RISK_HALTED (不进入 processQuoting), 分三轮维护 (pass1 记 miss + 防御撤, pass2/3 清孤儿槽)
    r.ts.setQuotingPhase(QuotingPhase::RISK_HALTED);
    r.steady_ms += 2000;
    r.feed(code, 100003000, 999.0, 1001.0);
    EXPECT_TRUE(q->isMyOrder(orphan_id)) << "首轮仅记录 miss 并宽限观察, 不应立即删活槽";

    r.steady_ms += 2000;
    r.feed(code, 100006000, 999.0, 1001.0);
    r.steady_ms += 2000;
    r.feed(code, 100009000, 999.0, 1001.0);

    EXPECT_FALSE(q->isMyOrder(orphan_id)) << "halt 期间 tracker-miss 孤儿槽未被 reconcileSlotsWithTracker 收敛 (档位永久 wedge)";

    // 收敛后清掉其它槽位并恢复正常报价, 该档位可重新挂出新单 (破除 wedge 后可重挂)
    ackCancelAllSlots(r, code);
    r.ts.setQuotingPhase(QuotingPhase::NORMAL);
    r.steady_ms += 2000;
    const int buy_before = r.ctx.buyCallsFor(code);
    r.setWall(1000, 10);
    r.feed(code, 100010000, 999.0, 1001.0);
    EXPECT_GT(r.ctx.buyCallsFor(code), buy_before) << "tracker-miss 槽收敛后仍无法重新挂单";
}

//==============================================================================
// 4. CORE-07-6 zombie PERSISTENT 温和重探与周期告警 (不再 maxHold 后静默停几小时)
//==============================================================================

TEST(W2C_ZOMBIE_PERSISTENT, GentleReprobeEvery30sAndAlertOnEnterThenEvery60s)
{
    CoordRig r({"SHFE.ao2609"}, makeDaySess(false), 10);
    const std::string code = "SHFE.ao2609";

    std::vector<std::pair<std::string, std::string>> alerts;
    r.rm.setAlertBridgeSink([&alerts](const std::string& t, const std::string& d) {
        alerts.emplace_back(t, d);
    });

    // 把 maxHoldMs 设为 5s 便于测试, reprobeMs 设 1s (封顶前), telemetryMs 设 0 关闭无关遥测干扰
    CoordinatorConfig cfg = r.coord.getConfig();
    cfg.modules.zombie_latch_max_hold_ms = 5000;
    cfg.modules.zombie_latch_reprobe_ms = 1000;
    cfg.modules.zombie_latch_telemetry_ms = 0;
    r.coord.setConfig(cfg);

    r.setWall(1000, 0);
    r.feed(code, 100000000, 999.0, 1001.0);
    const uint64_t t0 = r.seq_replay_ms;

    // 以维护函数驱动 zombie 升级: 记录置位时刻的 steady 基准
    const uint64_t st_arm = r.steady_ms;
    const uint32_t zlid = driveOneZombieEscalation(r, code, t0 + 1000);
    ASSERT_TRUE(r.rm.isZombieHalted(code));
    const int ca_after_escalate = r.ctx.cancel_all_calls;

    // 阶段 1: held_total 未达 maxHold (5s) — 按 reprobeMs (1s) 正常重探, 不发 ZOMBIE_PERSISTENT
    r.steady_ms = st_arm + 1000; // 注意 driveOneZombieEscalation 内部第二次 processAutoCancel 把 it->second 置为 arm 时的 now_steady
    // 直接对齐当前 latch 计时基准: 先推进到 st_arm + 2000 (>1s reprobe 间隔)
    r.steady_ms = st_arm + 2000;
    r.feed(code, 100003000, 999.0, 1001.0);
    EXPECT_GT(r.ctx.cancel_all_calls, ca_after_escalate) << "maxHold 前正常 reprobe 失效";
    for (const auto& a : alerts)
        EXPECT_NE(a.first, "ZOMBIE_PERSISTENT");

    // 阶段 2: 推进 steady 至超过 maxHold (st_arm + 10000ms > 5000ms), 进入 capped 持续态
    r.steady_ms = st_arm + 10000;
    r.feed(code, 100011000, 999.0, 1001.0);
    EXPECT_TRUE(r.rm.isZombieHalted(code)) << "存活 zombie 未清账不应释放闩锁";

    int persistent_alerts_1 = 0;
    for (const auto& a : alerts) {
        if (a.first == "ZOMBIE_PERSISTENT") {
            ++persistent_alerts_1;
            EXPECT_NE(a.second.find(code), std::string::npos) << "告警详情需带合约码: " << a.second;
            EXPECT_NE(a.second.find("held_sec="), std::string::npos) << "告警详情需带持续秒数: " << a.second;
        }
    }
    EXPECT_EQ(persistent_alerts_1, 1) << "首次进入 maxHold 持续态应发一次 ZOMBIE_PERSISTENT 告警";
    const int ca_at_cap = r.ctx.cancel_all_calls;

    // 阶段 3: 进入 capped 后仅过 20s (<30s 温和重探间隔, <60s 告警间隔) — 不重复告警也不重探风暴
    r.steady_ms += 20000;
    r.feed(code, 100031000, 999.0, 1001.0);
    EXPECT_EQ(r.ctx.cancel_all_calls, ca_at_cap) << "capped 态 30s 内不应出现重探风暴";
    int pc_cnt = 0;
    for (const auto& a : alerts)
        if (a.first == "ZOMBIE_PERSISTENT") ++pc_cnt;
    EXPECT_EQ(pc_cnt, 1);

    // 阶段 4: 再过 10s (距 capped 累计 30s) → 温和重探触发一次 stra_cancel_all, 告警尚未到 60s 不重复
    r.steady_ms += 10000;
    r.feed(code, 100041000, 999.0, 1001.0);
    EXPECT_GT(r.ctx.cancel_all_calls, ca_at_cap) << "超过 maxHold 后未按 30s 间隔温和重探 (旧实现永久停探!)";
    const int ca_after_reprobe1 = r.ctx.cancel_all_calls;
    pc_cnt = 0;
    for (const auto& a : alerts)
        if (a.first == "ZOMBIE_PERSISTENT") ++pc_cnt;
    EXPECT_EQ(pc_cnt, 1) << "60s 内告警不应重复刷屏";

    // 阶段 5: 再过 30s (距上次告警累计 60s) → 再次温和重探 + 第 2 次 ZOMBIE_PERSISTENT 告警
    r.steady_ms += 30000;
    r.feed(code, 100071000, 999.0, 1001.0);
    EXPECT_GT(r.ctx.cancel_all_calls, ca_after_reprobe1) << "capped 态 30s 周期温和重探未持续运行";
    pc_cnt = 0;
    for (const auto& a : alerts)
        if (a.first == "ZOMBIE_PERSISTENT") ++pc_cnt;
    EXPECT_EQ(pc_cnt, 2) << "60s 周期持续告警未发送";
    EXPECT_TRUE(r.rm.isZombieHalted(code));
    UnifiedOrderInfo zoi;
    ASSERT_TRUE(r.tracker.getOrderInfoCopy(zlid, zoi)); // zombie 单仍在 tracker 存活核实
    EXPECT_TRUE(zoi.isZombie());
}

//==============================================================================
// 5. handleCancelReject (两参签名, 供 S 在 _cb_mtx 内两参调用)
//==============================================================================

TEST(W2C_CANCEL_REJECT, RejectedLiveClearsPendingAndImmediatelyRecancelsOneByCachedCtx)
{
    CoordRig r({"SHFE.ao2609"}, makeDaySess(false), 10);
    const std::string code = "SHFE.ao2609";

    // 先跑一笔 tick 让 StrategyCoordinator 缓存 _last_uft_ctx = &r.ctx
    r.setWall(1000, 0);
    r.feed(code, 100000000, 999.0, 1001.0);

    const uint32_t lid = seedPendingTimeoutOrder(r, code, r.seq_replay_ms - 1000, r.seq_replay_ms - 100);
    UnifiedOrderInfo before;
    ASSERT_TRUE(r.tracker.getOrderInfoCopy(lid, before));
    ASSERT_TRUE(before.isPendingCancel());
    const int c0 = r.ctx.cancelCountFor(lid);

    // 显式以两参成员函数指针调用 —— 编译与链接双重锁定两参 mangled 符号 (与 S 的两参调用完全一致)
    void (StrategyCoordinator::*rejectFn)(uint32_t, WTSCancelRejectType) = &StrategyCoordinator::handleCancelReject;
    (r.coord.*rejectFn)(lid, WCRT_REJECTED_LIVE);

    UnifiedOrderInfo after;
    ASSERT_TRUE(r.tracker.getOrderInfoCopy(lid, after));
    EXPECT_FALSE(after.isPendingCancel()) << "REJECTED_LIVE 未清 tracker pending_cancel 闩锁";
    EXPECT_EQ(r.ctx.cancelCountFor(lid), c0 + 1) << "REJECTED_LIVE 未立即对该 localid 发起一次重撤 (期望 +1)";

    // 同一 localid 200ms 内再次 REJECTED_LIVE 被短退避保护 (防自激风暴), 其他 localid 不受影响
    const int c1 = r.ctx.cancelCountFor(lid);
    (r.coord.*rejectFn)(lid, WCRT_REJECTED_LIVE);
    EXPECT_EQ(r.ctx.cancelCountFor(lid), c1) << "同一单 200ms 内立即重撤缺少节流保护";
}

TEST(W2C_CANCEL_REJECT, RejectedLiveWithoutCachedCtxStillClearsPendingSafely)
{
    CoordRig r({"SHFE.ao2609"}, makeDaySess(false), 10);
    // 未跑过任何 tick → _last_uft_ctx == nullptr, 只清闩锁不崩溃不乱发撤
    const uint32_t lid = seedPendingTimeoutOrder(r, "SHFE.ao2609", 1000, 1100);
    const int c0 = r.ctx.cancelCountFor(lid);
    r.coord.handleCancelReject(lid, WCRT_REJECTED_LIVE);
    UnifiedOrderInfo oi;
    ASSERT_TRUE(r.tracker.getOrderInfoCopy(lid, oi));
    EXPECT_FALSE(oi.isPendingCancel());
    EXPECT_EQ(r.ctx.cancelCountFor(lid), c0);
}

TEST(W2C_CANCEL_REJECT, AlreadyTerminalNeverCancelsAndUnknownKeepsPending)
{
    CoordRig r({"SHFE.ao2609"}, makeDaySess(false), 10);
    const std::string code = "SHFE.ao2609";
    r.setWall(1000, 0);
    r.feed(code, 100000000, 999.0, 1001.0);

    // ALREADY_TERMINAL: 不发撤, 清 pending 使其退出超时重试, 且不 untrack (保留记录等 on_order 对账)
    const uint32_t lid_term = seedPendingTimeoutOrder(r, code, r.seq_replay_ms - 1000, r.seq_replay_ms - 100);
    const uint32_t lid_unk = seedPendingTimeoutOrder(r, code, r.seq_replay_ms - 1000, r.seq_replay_ms - 100);
    const int term_c0 = r.ctx.cancelCountFor(lid_term);
    const int unk_c0 = r.ctx.cancelCountFor(lid_unk);

    r.coord.handleCancelReject(lid_term, WCRT_ALREADY_TERMINAL);
    UnifiedOrderInfo t_after;
    ASSERT_TRUE(r.tracker.getOrderInfoCopy(lid_term, t_after));
    EXPECT_EQ(r.ctx.cancelCountFor(lid_term), term_c0) << "ALREADY_TERMINAL 盲目发了 stra_cancel";
    EXPECT_FALSE(t_after.isPendingCancel()) << "ALREADY_TERMINAL 应清本地 pending 停止超时重试";

    // ALREADY_TERMINAL 的单在后续维护中也不被 tracker 超时重发 (已不在 _pending_cancel_slots)
    TickContext tc_m;
    tc_m.code = code;
    tc_m.mid = 1000.0;
    tc_m.tick_size = 1.0;
    tc_m.timestamp = r.seq_replay_ms + 60000; // 推进 60s 业务时间
    r.coord.processAutoCancel(&r.ctx, tc_m);
    EXPECT_EQ(r.ctx.cancelCountFor(lid_term), term_c0) << "ALREADY_TERMINAL 单在后续维护中被超时重试重发";

    // UNKNOWN: 不改 pending 状态、不打断现有退避重试
    // (注: 上方推进 60s 的中间维护已使 lid_unk 自然超时重试过一次, 这里以当前计数为基准断言 handleCancelReject 本身不再加发)
    const int unk_before_reject = r.ctx.cancelCountFor(lid_unk);
    r.coord.handleCancelReject(lid_unk, WCRT_UNKNOWN);
    UnifiedOrderInfo u_after;
    ASSERT_TRUE(r.tracker.getOrderInfoCopy(lid_unk, u_after));
    EXPECT_TRUE(u_after.isPendingCancel()) << "WCRT_UNKNOWN 不应改变 pending 状态";
    EXPECT_EQ(r.ctx.cancelCountFor(lid_unk), unk_before_reject);

    // 原有超时退避仍自然推进 (重置 cancel_time 到已知基准后推进超过退避间隔必触发原重试链)
    const uint64_t cur_cancel_time = u_after.cancel_time;
    (void)unk_c0;
    tc_m.timestamp = (cur_cancel_time > 0 ? cur_cancel_time : tc_m.timestamp) + 5000;
    r.coord.processAutoCancel(&r.ctx, tc_m);
    EXPECT_GT(r.ctx.cancelCountFor(lid_unk), unk_before_reject) << "WCRT_UNKNOWN 干扰了原有超时重试链";
}

//==============================================================================
// 6. B4-06 preCheck 频控不截胡 checkRisk 与撤单维护
//==============================================================================

TEST(W2C_ORDER_RATE, PreCheckDoesNotEarlyReturnAndCheckRiskOrderRateReachesR8a)
{
    CoordRig r({"SHFE.ao2609"}, makeDaySess(false), 10);
    const std::string code = "SHFE.ao2609";

    RateLimits rl = r.rm.getRateLimits();
    rl.max_orders_per_sec = 5;
    rl.max_cancels_per_sec = 0;
    rl.max_trades_per_sec = 0;
    rl.order_rate_pause_ms = 1000; // R8-a 持续超限 1000ms → ERROR + 全撤
    r.rm.setRateLimits(rl);

    // 1) 直接调 preCheck 验证不再因 checkRateLimits=false 提前 return false
    r.setWall(1000, 0);
    wtp::WTSTickData* t = makeTick(code, 100000000, 999.0, 1001.0);
    TickContext tc;
    tc.code = code;
    tc.actiontime = 100000000;
    tc.time_hms = 1000;
    tc.cs_valid = r.pf.getContractSnapshot(code, tc.cs);
    r.rm.setCurrentTime(1000000ULL);
    r.rm.recordOrders(5);
    ASSERT_FALSE(r.rm.checkRateLimits()); // 5 >= max(5) 频控确实超限
    const bool pre_ok = r.coord.preCheck(&r.ctx, tc, t);
    t->release();
    EXPECT_TRUE(pre_ok) << "preCheck 仍因频控提前 return false 截胡后续风控!";
    EXPECT_TRUE(tc.rate_limit_exceeded) << "preCheck 应置 rate_limit_exceeded 供 processQuoting 停发新单";

    // 2) 完整 processTick: 第一拍 ORDER_RATE 超限到达 checkRisk 激活 rate_breach, 但常规限频停发新 MM 单
    r.ts.reset();

    wtp::WTSTickData* t1 = makeTick(code, 100001000, 999.0, 1001.0);
    // 用显式业务时钟 now_ms = 2'000'000 驱动 tc.timestamp 以精确控制 R8-a 持续时长判定;
    // RM 频控滑窗用单调时钟 (r.steady_ms), 先推进单调时钟 >1s 再剪窗, 确保旧窗被真实修剪
    r.steady_ms += 1500;
    r.rm.setCurrentTime(2'000'000ULL);
    r.coord.setExchangeTime(2'000'000ULL);
    r.router.setNowMs(2'000'000ULL);
    r.rm.checkRateLimits(); // 单调时钟 cutoff 修剪掉步骤 1 在 1.5s 前的旧样本
    r.rm.recordOrders(5);   // 当前窗口恰好 5 笔, >= max(5)

    ProcessingResult pr1 = r.coord.processTick(&r.ctx, code.c_str(), t1, 2'000'000ULL, 0);
    t1->release();
    (void)pr1;
    EXPECT_TRUE(r.coord.isRateBreachActiveForTest()) << "checkRisk 内 ORDER_RATE 路径未到达 (被 preCheck 截胡或不可达)";
    EXPECT_EQ(r.ts.errorOrigin(), TradingState::ERR_ORIGIN_NONE)
        << "ORDER_RATE 初始超限未进 ERROR, errorOrigin 应为 NONE (不污染拒单来源)";

    const int buy_at_breach1 = r.ctx.totalBuyCalls();
    EXPECT_FALSE(r.ts.qphase == QuotingPhase::ERROR) << "首次超限不应立即跳 ERROR (须持续超 orderRatePauseMs)";

    // 3) 推进 1.2s (> order_rate_pause_ms=1000) 且保持滑窗内持续有订单 → R8-a 触发 ERROR + 全撤
    //    同时塞一笔 tracker pending 超时单验证频控处置期间撤单维护继续运行
    const uint64_t t2_biz = 2'001'200ULL;
    const uint32_t maint_lid = r.ctx.next_localid++;
    r.tracker.trackMMOrder(maint_lid, 0, code, 999.0, 5.0, 1000.0, t2_biz - 10000, true);
    r.tracker.markPendingCancel(maint_lid, CancelReason::MANUAL, t2_biz - 1000);

    r.steady_ms += 1200;         // 先推进单调时钟 (同时过维护外层 1s 节流窗)
    r.rm.setCurrentTime(t2_biz);
    r.rm.checkRateLimits();      // 滑窗 cutoff = steady_ms - 1000 → 修剪掉上一窗口旧样本
    r.rm.recordOrders(6);        // 新窗口内再灌 6 笔 (>=5), ORDER_RATE violation 持续成立

    wtp::WTSTickData* t2 = makeTick(code, 100002200, 999.0, 1001.0);
    r.coord.setExchangeTime(t2_biz);
    r.router.setNowMs(t2_biz);
    r.coord.processTick(&r.ctx, code.c_str(), t2, t2_biz, 0);
    t2->release();

    EXPECT_EQ(r.ts.qphase.load(), QuotingPhase::ERROR) << "ORDER_RATE 持续超 orderRatePauseMs 未触发 R8-a ERROR 暂停";
    EXPECT_GE(r.ctx.cancelCountFor(maint_lid), 1) << "ORDER_RATE/R8-a 处置期间撤单维护未运行";
}

//==============================================================================
// 7. CORE-13.1 / §6.1 / B4-05: pause_quoting、cold_start 解耦、r_c delta、fallback 半宽
//==============================================================================

TEST(W2C_QUOTING_INVARIANTS, PauseQuotingResultCancelsExistingAndSkipsNewOrders) {
    CoordRig r({"SHFE.ao2609"}, makeDaySess(false), 10);
    const std::string code = "SHFE.ao2609";

    r.setWall(1000, 0);
    r.feed(code, 100000000, 999.0, 1001.0);
    ASSERT_GT(r.ctx.totalBuyCalls(), 0);
    ASSERT_GT(r.ctx.totalSellCalls(), 0);

    // 构造 SpreadOptimizer pause_quoting=true (runaway 比例条件: spread_mult >= max_spread_mult * ratio)
    // 同时 shouldPause() 为 false (盘口平稳无 EXTREME 波动), 确保是消费 res.pause_quoting 本身
    GLFTParams gp = r.spreadOpt(code)->getParams();
    gp.pause_spread_mult_ratio = 0.1; // max_spread_mult=4 → 阈值 0.4, spread_mult(>=1) 恒 >= 0.4 → pause_quoting=true
    r.spreadOpt(code)->setParams(gp);

    const int buy0 = r.ctx.totalBuyCalls();
    const int sell0 = r.ctx.totalSellCalls();
    const int cancel0 = r.ctx.cancel_calls;

    // 盘口微移使 quoter sideNeed 若放开必然想换单; 若正确消费 pause_quoting 则 0 新单且存量被撤
    r.setWall(1000, 1);
    r.feed(code, 100001000, 1000.0, 1002.0);

    EXPECT_EQ(r.ctx.totalBuyCalls(), buy0) << "pause_quoting=true 仍挂了新买单";
    EXPECT_EQ(r.ctx.totalSellCalls(), sell0) << "pause_quoting=true 仍挂了新卖单";
    EXPECT_GT(r.ctx.cancel_calls, cancel0) << "pause_quoting=true 未撤该合约已有存量 MM 单";
}

namespace
{
// 用独立干净的 SignalAggregator 探测某组盘口量下的 (alpha.valid, confidence), 避免滚动状态耦合
bool probeAlphaConfidence(const SignalAggregatorConfig& scfg, double bid_qty, double ask_qty,
                          bool& valid_out, double& conf_out)
{
    SignalAggregator agg(scfg);
    MarketDataContext book;
    book.setContract("SHFE.ao2609", 1.0, 5);
    valid_out = false;
    conf_out = 0.0;
    for (int i = 0; i < 5; ++i) {
        wtp::WTSTickData* t = makeTick("SHFE.ao2609", 100000000 + (uint32_t)i * 500,
                                       999.0, 1001.0, 1000.0, bid_qty, ask_qty);
        book.onTick(t);
        const SignalContext& sc = agg.update(book);
        t->release();
        valid_out = sc.alpha.valid;
        conf_out = sc.alpha.confidence;
        if (valid_out)
            return true; // 首个 alpha 有效帧即返回
    }
    return valid_out;
}

bool findRatioForConfidenceWindow(const SignalAggregatorConfig& scfg, double lo, double hi,
                                  double& out_bq, double& out_aq, double& out_conf)
{
    // 确定性网格搜索盘口买卖量不对称度
    const double ratios[] = {0.001, 0.002, 0.005, 0.01, 0.02, 0.03, 0.05, 0.08, 0.1, 0.15, 0.2, 0.3,
                             0.4, 0.5, 0.65, 0.8, 0.9, 0.95};
    for (double ratio : ratios) {
        double bq = 100.0 * ratio;
        double aq = 100.0 * (2.0 - ratio); // ratio<1 时 bid<ask, 比值变化覆盖多空
        if (ratio >= 1.0) { bq = 100.0 * ratio; aq = 100.0; }
        bool valid = false;
        double conf = 0.0;
        probeAlphaConfidence(scfg, bq, aq, valid, conf);
        if (valid && conf >= lo && conf <= hi) {
            out_bq = bq;
            out_aq = aq;
            out_conf = conf;
            return true;
        }
    }
    // 额外定向扫描 ratio (0.01..0.99 及 1..50)
    for (int k = 1; k <= 200; ++k) {
        double ratio = (k <= 100) ? (k * 0.01) : ((k - 100) * 0.5);
        double bq = 100.0;
        double aq = 100.0 * ratio;
        bool valid = false;
        double conf = 0.0;
        probeAlphaConfidence(scfg, bq, aq, valid, conf);
        if (valid && conf >= lo && conf <= hi) {
            out_bq = bq;
            out_aq = aq;
            out_conf = conf;
            return true;
        }
    }
    return false;
}
} // namespace

TEST(W2C_QUOTING_INVARIANTS, ColdStartConfidenceDecoupledFromAlphaSensitivityHighAlphaSens)
{
    CoordRig r({"SHFE.ao2609"}, makeDaySess(false), 10);
    const std::string code = "SHFE.ao2609";

    SignalAggregatorConfig scfg;
    scfg.warmup_ticks = 1;
    scfg.use_book_imbalance = true;
    scfg.volatility_window = 20;

    double bq = 0, aq = 0, conf = 0;
    ASSERT_TRUE(findRatioForConfidenceWindow(scfg, 0.15, 0.95, bq, aq, conf))
        << "未找到 confidence 落在 (0.15, 0.95) 的盘口组合";

    r.signal_aggregators[code] = std::make_unique<SignalAggregator>(scfg);

    CoordinatorConfig cfg = r.coord.getConfig();
    cfg.modules.alpha_sensitivity = 200.0; // 旧公式阈值 = 200 * 0.005 = 1.0 → confidence<1 恒 cold_start!
    cfg.cold_start_confidence = 0.1;       // 新阈值独立无量纲 0.1
    r.coord.setConfig(cfg);

    r.setWall(1000, 0);
    r.feed(code, 100000000, 999.0, 1001.0, bq, aq);

    auto* agg = r.aggregator(code);
    ASSERT_NE(agg, nullptr);
    const auto& ac = agg->getContext().alpha;
    ASSERT_TRUE(ac.valid);
    ASSERT_GT(ac.confidence, 0.1);
    ASSERT_LT(ac.confidence, 1.0) << "测试前提需 confidence<1 才能区分旧阈值 1.0 与新阈值 0.1";
    EXPECT_FALSE(r.coord.getLastColdStartForTest(code))
        << "alpha_sensitivity=200 但 cold_start_confidence=0.1 时仍误判永久 cold_start (未解耦)";

    // 阈值非法防御: cold_start_confidence=1.5 (>1) 回退默认 0.1, 同样不误判
    cfg.cold_start_confidence = 1.5;
    r.coord.setConfig(cfg);
    r.setWall(1000, 1);
    r.feed(code, 100001000, 999.0, 1001.0, bq, aq);
    EXPECT_FALSE(r.coord.getLastColdStartForTest(code)) << "cold_start_confidence 越界未回退默认 0.1";
}

TEST(W2C_QUOTING_INVARIANTS, ColdStartConfidenceLowThresholdAndInvalidAlphaGate)
{
    CoordRig r({"SHFE.ao2609"}, makeDaySess(false), 10);
    const std::string code = "SHFE.ao2609";

    SignalAggregatorConfig scfg;
    scfg.warmup_ticks = 1;
    scfg.use_book_imbalance = true;
    scfg.volatility_window = 20;

    double bq = 0, aq = 0, conf = 0;
    ASSERT_TRUE(findRatioForConfidenceWindow(scfg, 0.005, 0.08, bq, aq, conf))
        << "未找到低 confidence (0.005..0.08) 的盘口组合";
    r.signal_aggregators[code] = std::make_unique<SignalAggregator>(scfg);

    CoordinatorConfig cfg = r.coord.getConfig();
    cfg.modules.alpha_sensitivity = 0.5; // 旧阈值 = 0.5 * 0.005 = 0.0025 (< conf 0.005..0.08, 旧判不 cold!)
    cfg.cold_start_confidence = 0.1;     // 新阈值 0.1 → 本拍应判 cold_start
    r.coord.setConfig(cfg);

    r.setWall(1000, 0);
    r.feed(code, 100000000, 999.0, 1001.0, bq, aq);
    ASSERT_TRUE(r.aggregator(code)->getContext().alpha.valid);
    double c_actual = r.aggregator(code)->getContext().alpha.confidence;
    ASSERT_GT(c_actual, 0.0025);
    ASSERT_LT(c_actual, 0.1);
    EXPECT_TRUE(r.coord.getLastColdStartForTest(code)) << "confidence < 0.1 应触发 cold_start";

    // alpha 未就绪 (!valid) 时无论 alpha_sensitivity 多小都 cold_start
    SignalAggregatorConfig scfg_warm = scfg;
    scfg_warm.warmup_ticks = 500;
    r.signal_aggregators[code] = std::make_unique<SignalAggregator>(scfg_warm);
    cfg.modules.alpha_sensitivity = 0.0001;
    r.coord.setConfig(cfg);
    r.feed(code, 100002000, 999.0, 1001.0, bq, aq);
    ASSERT_FALSE(r.aggregator(code)->getContext().alpha.valid);
    EXPECT_TRUE(r.coord.getLastColdStartForTest(code)) << "!alpha.valid 时应冷启动保护";
}

TEST(W2C_QUOTING_INVARIANTS, SkewRCUsesContractDeltaOverSoftDeltaLimit)
{
    const std::string code = "SHFE.ao2609";
    CoordRig rA({code}, makeDaySess(false), 10);
    CoordRig rB({code}, makeDaySess(false), 10);

    for (CoordRig* r : {&rA, &rB}) {
        GLFTParams gp = r->spreadOpt(code)->getParams();
        gp.base_spread = 8.0;
        gp.tick_size = 1.0;
        gp.phi = 0.0;
        gp.vol_scale = 0.0;
        gp.depth_sensitivity = 0.0;
        gp.no_depth_spread_mult = 1.0;
        gp.portfolio_max_delta = 0.0;    // r_p = 0 → driver 完全由 r_c 决定
        gp.contract_skew_weight = 1.0;
        gp.skew_tick_max = 4.0;
        gp.skew_hysteresis = 0.0;
        gp.delta_skew_power = 1.0;
        r->spreadOpt(code)->setParams(gp);

        CoordinatorConfig cfg = r->coord.getConfig();
        cfg.cold_start_confidence = 0.01;
        r->coord.setConfig(cfg);

        // 两个 rig 完全一致的市场盘口 (bid_qty/ask_qty 一致使 alpha/confidence 一致)
        r->setWall(1000, 0);
        r->feed(code, 100000000, 999.0, 1001.0, 300.0, 100.0);
    }

    // rA: position=10, hr=2 → delta=20 → r_c = 20/40 = 0.5
    // rB: position=10, hr=1 → delta=10 → r_c = 10/40 = 0.25
    // 若分子仍为 position(10) 则两者 r_c 相同 (0.25), 中心偏移一致
    ContractState* csA = rA.pf.getContract(code);
    ContractState* csB = rB.pf.getContract(code);
    ASSERT_NE(csA, nullptr);
    ASSERT_NE(csB, nullptr);
    csA->position = 10.0; csA->hedge_ratio = 2.0; csA->contract_max_delta = 40.0;
    csB->position = 10.0; csB->hedge_ratio = 1.0; csB->contract_max_delta = 40.0;

    rA.setWall(1000, 1);
    rB.setWall(1000, 1);
    rA.feed(code, 100001000, 999.0, 1001.0, 300.0, 100.0);
    rB.feed(code, 100001000, 999.0, 1001.0, 300.0, 100.0);

    double bA = 0, aA = 0, mA = 0, bB = 0, aB = 0, mB = 0;
    ASSERT_FALSE(rA.coord.getLastColdStartForTest(code)) << "rA 处于 cold_start 会干扰 r_c 价差断言";
    ASSERT_FALSE(rB.coord.getLastColdStartForTest(code)) << "rB 处于 cold_start 会干扰 r_c 价差断言";
    ASSERT_TRUE(rA.coord.getCachedQuoteForTest(code, bA, aA, mA));
    ASSERT_TRUE(rB.coord.getCachedQuoteForTest(code, bB, aB, mB));
    const double cA = (bA + aA) * 0.5;
    const double cB = (bB + aB) * 0.5;
    // 多头库存 → skew 下移报价中心; delta 更大 (r_c=0.5 vs 0.25) 的 rA 中心应比 rB 更低约 1 tick
    EXPECT_LT(cA, cB - 0.5) << "r_c 未随 cs->delta()=position*hr 增大而下移: centerA=" << cA << " centerB=" << cB;
    EXPECT_NEAR((cB - cA), 1.0, 0.05) << "r_c=0.5 vs 0.25 对应量化 skew 档位 -2 vs -1 ticks, 期望中心差 ~1 tick";
}

TEST(W2C_QUOTING_INVARIANTS, NullSignalContextFallbackUsesHalfBaseSpreadNotFullWidth)
{
    const std::string code = "SHFE.ao2609";
    CoordRig r({code}, makeDaySess(false), 10);

    GLFTParams gp = r.spreadOpt(code)->getParams();
    gp.base_spread = 8.0; // 全宽 8 ticks → 半宽 4 ticks
    gp.tick_size = 1.0;
    r.spreadOpt(code)->setParams(gp);

    r.setWall(1000, 0);
    wtp::WTSTickData* tick = makeTick(code, 100000000, 999.0, 1001.0);
    TickContext tc = makeDirectQuoteContext(r, code, tick, 1000.0);
    tc.aggregator = nullptr; // sig_ctx == nullptr → 退化兜底分支

    const bool ok = r.coord.processQuoting(&r.ctx, tc, tick);
    tick->release();
    ASSERT_TRUE(ok);

    double l0_bid = 0, l0_ask = 0, mult = 0;
    ASSERT_TRUE(r.coord.getCachedQuoteForTest(code, l0_bid, l0_ask, mult));
    EXPECT_DOUBLE_EQ(l0_bid, 996.0) << "fallback bid 应为 mid - (base_spread/2)*tick";
    EXPECT_DOUBLE_EQ(l0_ask, 1004.0) << "fallback ask 应为 mid + (base_spread/2)*tick";
    EXPECT_DOUBLE_EQ(l0_ask - l0_bid, 8.0) << "fallback 全宽应等于 base_spread (旧实现翻倍成 16)";
}

//==============================================================================
// 8. §6.4 TOXICITY / MARKET 按合约停报集合与毒性首拍即时相位
//==============================================================================

TEST(W2C_PAUSE_PHASES, MarketPausePerCodeSetSurvivesSiblingNormalTickAndCancelsOnlyAPosition)
{
    const std::string codeA = "SHFE.ao2609";
    const std::string codeB = "SHFE.ao2610";
    CoordRig r({codeA, codeB}, makeDaySess(false), 10);

    uint64_t ms = dayMsOf(10, 0, 0);

    // 阶段 1: A、B 均在平稳盘口正常做市
    for (int i = 0; i < 3; ++i, ms += 500) {
        feedAtDayMs(r, codeA, ms, 999.0, 1001.0);
        feedAtDayMs(r, codeB, ms, 999.0, 1001.0);
    }
    ASSERT_GT(r.ctx.buyCallsFor(codeA), 0);
    ASSERT_GT(r.ctx.buyCallsFor(codeB), 0);
    ASSERT_FALSE(r.coord.isMarketPauseCodeForTest(codeA));

    // 阶段 2: A 合约价格剧烈跳动 → realized_vol 超 vol_extreme → A 进入 _market_pause_codes
    bool a_paused = false;
    for (int i = 0; i < 20 && !a_paused; ++i, ms += 500) {
        const double mid = (i % 2 == 0) ? 1000.0 : 1020.0;
        feedAtDayMs(r, codeA, ms, mid - 1.0, mid + 1.0);
        a_paused = r.coord.isMarketPauseCodeForTest(codeA);
    }
    ASSERT_TRUE(a_paused) << "A 极端波动未触发 shouldPause 进入 _market_pause_codes";
    EXPECT_EQ(r.ts.qphase.load(), QuotingPhase::MARKET);
    // A 存量 MM 单已被 cancelAll 发出撤单并标记 pendingCancel (验证真实撤单请求与 tracker pending 状态)
    const auto a_order_ids = r.tracker.getOrderIdsForContract(codeA);
    ASSERT_FALSE(a_order_ids.empty());
    int a_pending_cnt = 0;
    for (uint32_t id : a_order_ids) {
        UnifiedOrderInfo aoi;
        if (r.tracker.getOrderInfoCopy(id, aoi) && aoi.isPendingCancel())
            ++a_pending_cnt;
    }
    EXPECT_EQ(a_pending_cnt, static_cast<int>(a_order_ids.size())) << "A 进入 MARKET 停报后存量 MM 单未被撤 (未进 pendingCancel)";
    EXPECT_GT(r.ctx.canceled_ids.size(), 0u);

    // A 持续极端波动: A 不挂任何新单
    const int buy_a0 = r.ctx.buyCallsFor(codeA);
    const int sell_a0 = r.ctx.sellCallsFor(codeA);
    for (int i = 0; i < 4; ++i, ms += 500) {
        const double mid = (i % 2 == 0) ? 1000.0 : 1020.0;
        feedAtDayMs(r, codeA, ms, mid - 1.0, mid + 1.0);
        EXPECT_FALSE(r.coord.requoteAfterFill(&r.ctx, codeA, r.seq_replay_ms + 1000ULL * (i + 1), true));
    }
    EXPECT_EQ(r.ctx.buyCallsFor(codeA), buy_a0);
    EXPECT_EQ(r.ctx.sellCallsFor(codeA), sell_a0);

    // 阶段 3: B 合约 normal tick —— 只移除 B 自己, _market_pause_codes 里 A 仍在, qphase 镜像不被翻回 NORMAL!
    for (int i = 0; i < 3; ++i, ms += 500) {
        feedAtDayMs(r, codeB, ms, 999.0, 1001.0);
        ASSERT_TRUE(r.coord.isMarketPauseCodeForTest(codeA)) << "B 的 normal tick 把 A 从 MARKET 暂停集合抹掉!";
        ASSERT_EQ(r.ts.qphase.load(), QuotingPhase::MARKET) << "策略级 qphase 镜像被 B 的正常 tick 覆盖回 NORMAL";
    }
    EXPECT_FALSE(r.coord.isMarketPauseCodeForTest(codeB));

    // B 未触发暂停 → 不株连 B: 清空 B 槽位后 B 的 normal tick 能正常挂新单
    ackCancelAllSlots(r, codeB);
    const int buy_b_before = r.ctx.buyCallsFor(codeB);
    ms += 500;
    feedAtDayMs(r, codeB, ms, 999.0, 1001.0);
    EXPECT_GT(r.ctx.buyCallsFor(codeB), buy_b_before) << "A 的 MARKET 暂停株连了未暂停合约 B 的正常报价";

    // B 正常后 A 到达新 tick 但仍剧烈波动 → A 依然不挂新单 (未被 B 恢复报价)
    const int buy_a1 = r.ctx.buyCallsFor(codeA);
    ms += 500;
    feedAtDayMs(r, codeA, ms, 999.0, 1021.0); // 继续大幅跳动
    EXPECT_EQ(r.ctx.buyCallsFor(codeA), buy_a1);
    EXPECT_TRUE(r.coord.isMarketPauseCodeForTest(codeA));

    // 阶段 4: A 恢复平稳连续报价窗口 → 集合清空后 qphase 回 NORMAL, A 恢复做市
    for (int i = 0; i < 60 && r.coord.isMarketPauseCodeForTest(codeA); ++i, ms += 500) {
        feedAtDayMs(r, codeA, ms, 999.0, 1001.0); // 恒价 flat, 波动率窗口清零回 NORMAL
    }
    EXPECT_FALSE(r.coord.isMarketPauseCodeForTest(codeA)) << "A 波动平息后仍未移出 _market_pause_codes";
    EXPECT_EQ(r.ts.qphase.load(), QuotingPhase::NORMAL) << "暂停集合清空后 qphase 未恢复 NORMAL";

    ackCancelAllSlots(r, codeA);
    const int buy_a_resume = r.ctx.buyCallsFor(codeA);
    ms += 500;
    feedAtDayMs(r, codeA, ms, 999.0, 1001.0);
    EXPECT_GT(r.ctx.buyCallsFor(codeA), buy_a_resume) << "集合清空后 A 未恢复新报价";

    // 额外校验 resetSession 清空按合约暂停集合
    r.coord.resetSession();
    EXPECT_FALSE(r.coord.isMarketPauseCodeForTest(codeA));
    EXPECT_FALSE(r.coord.isToxicPauseCodeForTest(codeA));
}

TEST(W2C_PAUSE_PHASES, ToxicityFirstActivationTickEntersPhaseImmediatelyNotOneTickLate)
{
    const std::string code = "SHFE.ao2609";
    CoordRig r({code}, makeDaySess(false), 10);

    // 开启硬停 (vpin_shadow_only=false) 并放低阈值以便确定性触发
    auto tox = std::make_unique<ToxicFlowDetector>();
    ToxicityParams tp;
    tp.vpin_shadow_only = false;
    tp.vpin_weight = 1.0;
    tp.vpin_bucket_size = 1.0;      // 1 手一桶
    tp.vpin_min_warmup_buckets = 1; // 1 桶即热身
    tp.vpin_threshold = 0.05;
    tp.adverse_threshold = 0.05;
    tox->setParams(tp);
    r.coord.setConfig(r.coord.getConfig()); // 同步
    CoordinatorConfig cfg = r.coord.getConfig();
    cfg.use_toxicity_detector = true;
    cfg.modules.toxicity_cooloff_ms = 10000;
    r.coord.setConfig(cfg);
    r.rewire(tox.get());

    // alpha.valid 需在首拍即可能成立以喂 updateMarketAlpha: warmup=1
    SignalAggregatorConfig scfg;
    scfg.warmup_ticks = 1;
    scfg.use_book_imbalance = true;
    scfg.volatility_window = 50;
    r.signal_aggregators[code] = std::make_unique<SignalAggregator>(scfg);

    uint64_t ms = dayMsOf(10, 0, 0);
    double total_vol = 0.0;
    int first_toxic_tick = -1;
    double price = 1000.0;
    for (int i = 0; i < 40 && first_toxic_tick < 0; ++i, ms += 200) {
        // 持续单边买量推升 (价格小步上推避免跨休市间隔守卫, 量增量使 VPIN 单边失衡)
        price += 0.2;
        total_vol += 20.0;
        const double bid = std::floor(price * 5.0) / 5.0 - 1.0;
        const double ask = bid + 2.0;
        const int buy0 = r.ctx.totalBuyCalls();
        const int sell0 = r.ctx.totalSellCalls();
        feedAtDayMs(r, code, ms, bid, ask, 100.0, 100.0, 20.0, total_vol);

        if (r.coord.isToxicPauseActiveForTest()) {
            first_toxic_tick = i;
            // 本拍刚算出 _toxic_pause_active=true, 相位与合约集合必须在同一拍生效 (不允许晚一拍裸报价)
            EXPECT_TRUE(r.coord.isToxicPauseCodeForTest(code))
                << "毒性首次激活拍未立即将本合约加入 _toxic_pause_codes (滞后一拍)";
            EXPECT_EQ(r.ts.qphase.load(), QuotingPhase::TOXICITY)
                << "毒性首次激活拍 qphase 未立即切到 TOXICITY (仍用上一拍旧 _toxic_pause_active)";
            // 本拍 phase=TOXICITY 在 Stage 6 processQuoting 前完成 → 本拍不发新 MM 单
            EXPECT_EQ(r.ctx.totalBuyCalls(), buy0);
            EXPECT_EQ(r.ctx.totalSellCalls(), sell0);
        }
    }
    ASSERT_GE(first_toxic_tick, 0) << "测试前提: 40 拍内毒性检测未激活 is_toxic (调整合成行情)";
}

//==============================================================================
// 9. §5.3 EventDispatcher 热路径短路
//==============================================================================

TEST(W2C_EVENTS_AND_SHADOW, EventDispatcherEmptyNoOpAndSubscribedDeliveryWorks)
{
    EventDispatcher ed;
    EXPECT_FALSE(ed.hasListeners());
    for (int i = 0; i < 10000; ++i) {
        ed.dispatch(CoordinatorEvent::TickReceived);
        ed.dispatch(CoordinatorEvent::FillReceived);
    }

    int tick_n = 0, fill_n = 0;
    ed.subscribe([&](CoordinatorEvent e) {
        if (e == CoordinatorEvent::TickReceived) ++tick_n;
        if (e == CoordinatorEvent::FillReceived) ++fill_n;
    });
    EXPECT_TRUE(ed.hasListeners());
    ed.dispatch(CoordinatorEvent::TickReceived);
    ed.dispatch(CoordinatorEvent::FillReceived);
    ed.dispatch(CoordinatorEvent::FillReceived);
    EXPECT_EQ(tick_n, 1);
    EXPECT_EQ(fill_n, 2);

    int second_n = 0;
    ed.subscribe([&](CoordinatorEvent) { ++second_n; });
    ed.dispatch(CoordinatorEvent::TickReceived);
    EXPECT_EQ(tick_n, 2);
    EXPECT_EQ(second_n, 1);

    // 协调器内置 eventDispatcher 正常投递不破
    CoordRig r({"SHFE.ao2609"}, makeDaySess(false), 10);
    int coord_ticks = 0;
    r.coord.eventDispatcher().subscribe([&](CoordinatorEvent e) {
        if (e == CoordinatorEvent::TickReceived) ++coord_ticks;
    });
    r.setWall(1000, 0);
    r.feed("SHFE.ao2609", 100000000, 999.0, 1001.0);
    EXPECT_EQ(coord_ticks, 1);
}

//==============================================================================
// 10. CORE-11d closeout 跨 section 相位解锁 (替代旧 night_closeout_done 死锁块)
//==============================================================================

TEST(W2C_CLOSEOUT_RESUME, DayCloseoutCompletedResumesAtNight2100AndConsumesResumeSignal)
{
    const std::string code = "SHFE.ao2609"; // rig 默认 session 含 (2100,2300) 夜盘节
    CoordRig r({code}, makeDaySess(true), 10);

    CloseoutConfig cc;
    cc.minutes_before = 5;
    cc.night_close_time = 2300;
    cc.night_minutes_before = 5;
    r.rm.setCloseoutConfig(cc);

    r.ts.enterCloseout();

    // 14:56 触发白盘 closeout 并完成 (COMPLETED, 非夜盘)
    ASSERT_TRUE(r.rm.checkCloseout(145600, 150000));
    r.rm.markCloseoutDraining(0);
    r.rm.markCloseoutCompleted(0);
    ASSERT_EQ(r.rm.getCloseoutSub(), CloseoutSub::COMPLETED);
    ASSERT_FALSE(r.rm.getCloseoutSubInfo().is_night_closeout);

    // 14:59 tick → Stage 0 早退不报价, 保持 COMPLETED
    feedAtDayMs(r, code, dayMsOf(14, 59, 0), 999.0, 1001.0);
    EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::COMPLETED);
    const uint64_t e4_1459 = r.perf.getEarlyExitCount(4);
    EXPECT_GE(e4_1459, 1ULL);

    // 推进到 21:00 夜盘新交易 section → processTrigger 内部跨 section reset 并置 resume_ready,
    // C 在 Stage 0 前/后消费信号且 _trading_state 恢复 QUOTING+NORMAL, 不被 Stage 0 早退挡死。
    feedAtDayMs(r, code, dayMsOf(21, 0, 0), 999.0, 1001.0);
    EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::IDLE) << "21:00 夜盘开盘窗 closeout 未跨 section 复位 IDLE";
    EXPECT_EQ(r.ts.phase.load(), MmPhase::QUOTING) << "21:00 恢复后 _trading_state.phase 未回 QUOTING";
    EXPECT_EQ(r.ts.qphase.load(), QuotingPhase::NORMAL);
    EXPECT_EQ(r.perf.getEarlyExitCount(4), e4_1459) << "21:00 恢复拍仍被 Stage 0 早退挡住 (phase 恢复被阻断)";
    EXPECT_FALSE(r.orch->consumeSessionResumeReady()) << "C 未消费 session_resume_ready (残留到后续拍会误清相位)";

    // 下一拍 21:00:01 正常连续交易, 报价流水线恢复运行
    feedAtDayMs(r, code, dayMsOf(21, 0, 1), 999.0, 1001.0);
    EXPECT_EQ(r.perf.getEarlyExitCount(4), e4_1459);
    EXPECT_FALSE(r.coord.isSectionBreakActive());
    EXPECT_TRUE(r.rm.getCloseoutSub() == CloseoutSub::IDLE);
    EXPECT_TRUE(r.ts.canQuote()) << "21:00 恢复后 canQuote() 应为 true";
}

TEST(W2C_CLOSEOUT_RESUME, NightCloseoutCompletedHoldsAt2305AndResumesOnlyAtNextDay0900)
{
    const std::string code = "SHFE.ao2609";
    CoordRig r({code}, makeDaySess(true), 10);

    CloseoutConfig cc;
    cc.minutes_before = 5;
    cc.night_close_time = 2300;
    cc.night_minutes_before = 5;
    r.rm.setCloseoutConfig(cc);

    r.ts.enterCloseout();
    ASSERT_TRUE(r.rm.checkCloseout(2255, 150000));
    r.rm.markCloseoutDraining(0);
    r.rm.markCloseoutCompleted(0);
    ASSERT_EQ(r.rm.getCloseoutSub(), CloseoutSub::COMPLETED);
    ASSERT_TRUE(r.rm.getCloseoutSubInfo().is_night_closeout);

    // 23:05 (旧 night_close_time=23:00 已过!): 旧死锁块 `hhmm >= night_close_time` 语义会在收盘点恢复,
    // 新逻辑必须保持夜盘 COMPLETED 不报价直到次日白盘 09:00 section。
    feedAtDayMs(r, code, dayMsOf(23, 5, 0), 999.0, 1001.0);
    EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::COMPLETED) << "23:05 夜盘 closeout 被错误提前 reset";
    EXPECT_EQ(r.ts.phase.load(), MmPhase::CLOSEOUT) << "23:05 收盘点后 _trading_state 被错误恢复为 QUOTING";

    r.requote_wall_ms += 100000;
    ackCancelAllSlots(r, code);
    const int buy0 = r.ctx.totalBuyCalls();
    EXPECT_FALSE(r.coord.requoteAfterFill(&r.ctx, code, r.seq_replay_ms + 5000, true));
    EXPECT_EQ(r.ctx.totalBuyCalls(), buy0);

    // 次日 09:00 白盘开盘窗 → reset + exitToQuoting + 恢复报价流水线
    feedAtDayMs(r, code, dayMsOf(9, 0, 0), 999.0, 1001.0);
    EXPECT_EQ(r.rm.getCloseoutSub(), CloseoutSub::IDLE) << "次日 09:00 夜盘 closeout 未复位 IDLE";
    EXPECT_EQ(r.ts.phase.load(), MmPhase::QUOTING);
    EXPECT_EQ(r.ts.qphase.load(), QuotingPhase::NORMAL);
    EXPECT_FALSE(r.orch->consumeSessionResumeReady()) << "恢复信号未被 C 及时消费";
}

//==============================================================================
// 11. §7.4 P-8 / §6.7-1 requoteAfterFill 节流额度不空耗与只读预检短路
//==============================================================================

TEST(W2C_REQUOTE_THROTTLE, SlotsOccupiedNoPlacementDoesNotBurnWindowAndCommitOnlyOnOrdersPlaced)
{
    const std::string code = "SHFE.ao2609";
    CoordRig r({code}, makeDaySess(false), 10);

    CoordinatorConfig cfg = r.coord.getConfig();
    cfg.requote_after_fill_min_interval_ms = 500;
    r.coord.setConfig(cfg);

    r.setWall(1000, 0);
    r.feed(code, 100000000, 999.0, 1001.0);
    FutuQuoter* q = r.quoter(code);
    ASSERT_NE(q, nullptr);
    ASSERT_GT(r.ctx.totalBuyCalls(), 0);
    ASSERT_GT(r.ctx.totalSellCalls(), 0);

    // 让全部槽位处于 B+ pending_cancel 且槽内 order_ids 非空, 同时 level.qty 重算为 0 (快照无效 → 会进入 refreshQuotes):
    // 1) cancelAll 标记 pending (B+ 保留 order_ids 至终态 on_order); 2) 发非终态 onOrder 触发 recomputeLevelQty 排除 pending
    q->cancelAll(&r.ctx);
    uint32_t first_bid = 0, first_ask = 0;
    for (const auto& po : r.ctx.placed) {
        if (po.code != code) continue;
        if (po.is_bid && first_bid == 0) first_bid = po.localid;
        if (!po.is_bid && first_ask == 0) first_ask = po.localid;
    }
    ASSERT_NE(first_bid, 0u);
    ASSERT_NE(first_ask, 0u);
    q->onOrder(first_bid, false, 10.0, 1000, 0);
    q->onOrder(first_ask, false, 10.0, 1000, 0);

    const ValidQuoteSnapshot snap_before = q->getValidQuoteSnapshot();
    ASSERT_FALSE(snap_before.has_valid_bid && snap_before.has_valid_ask) << "测试前提: pending 槽有效深度已不满足义务";
    ASSERT_TRUE(q->isMyOrder(first_bid)) << "测试前提: B+ pending 槽位 order_ids 仍占住未释放";

    const uint64_t W0 = 1'800'000'000'000ULL;
    r.requote_wall_ms = W0;
    EXPECT_EQ(r.coord.getLastRequoteMsForTest(code), 0u);

    // 第一次: 槽位被 B+ pending 占满, refreshQuotes 挂不出新单 (orders_placed=0) → 不消耗节流窗口
    EXPECT_FALSE(r.coord.requoteAfterFill(&r.ctx, code, r.seq_replay_ms + 1000, true));
    EXPECT_EQ(r.coord.getLastRequoteMsForTest(code), 0u) << "未挂出新单却提前写了 _last_requote_ms (空耗节流窗口)";

    // 连续密集事件回调也不空耗
    r.requote_wall_ms = W0 + 50;
    EXPECT_FALSE(r.coord.requoteAfterFill(&r.ctx, code, r.seq_replay_ms + 1050, true));
    EXPECT_EQ(r.coord.getLastRequoteMsForTest(code), 0u);

    // 仅过 50ms (远未到 500ms 窗口) 槽位一旦释放立即能补挂成功 —— 无需再等 500ms!
    ackCancelAllSlots(r, code);
    EXPECT_TRUE(r.coord.requoteAfterFill(&r.ctx, code, r.seq_replay_ms + 1100, true))
        << "先前挂不出单的调用白烧了节流额度, 槽位释放后仍被 500ms 窗口拦住";
    const uint64_t committed = W0 + 50;
    EXPECT_EQ(r.coord.getLastRequoteMsForTest(code), committed) << "成功挂出新单后应 commit 当前节流墙钟";

    // 正常挂出后的窗口内 (last + 499ms) 再次触发: 只读短路直接 return false, 不写 _last_requote_ms, 不发新单
    ackCancelAllSlots(r, code);
    r.requote_wall_ms = committed + 499;
    const int buy_t0 = r.ctx.totalBuyCalls();
    const int sell_t0 = r.ctx.totalSellCalls();
    EXPECT_FALSE(r.coord.requoteAfterFill(&r.ctx, code, r.seq_replay_ms + 2000, true));
    EXPECT_EQ(r.ctx.totalBuyCalls(), buy_t0);
    EXPECT_EQ(r.ctx.totalSellCalls(), sell_t0);
    EXPECT_EQ(r.coord.getLastRequoteMsForTest(code), committed) << "只读预检短路修改了 _last_requote_ms";

    // 到达窗口右边界 (last + 500ms): 放行且成功挂出后再 commit
    r.requote_wall_ms = committed + 500;
    EXPECT_TRUE(r.coord.requoteAfterFill(&r.ctx, code, r.seq_replay_ms + 3000, true));
    EXPECT_EQ(r.coord.getLastRequoteMsForTest(code), committed + 500);
}











//==============================================================================
// 12. V3 终稿门禁纯化: 唯一 evaluateQuoteGate 行为、4 处明示差异与防自锁回归
//==============================================================================

TEST(QuoteGateV3, ZombieGateCancelsExistingMMOrdersInProcessQuotingAndIsolatesSibling)
{
    const std::string codeA = "SHFE.ao2609";
    const std::string codeB = "SHFE.ao2610";
    CoordRig r({codeA, codeB}, makeDaySess(false), 10);

    const uint64_t t0 = dayMsOf(10, 0, 0);
    feedAtDayMs(r, codeA, t0, 999.0, 1001.0);
    feedAtDayMs(r, codeB, t0 + 100, 999.0, 1001.0);
    ASSERT_GT(r.ctx.buyCallsFor(codeA), 0) << "测试前提: A 正常报价已挂出 MM 单";

    // 收集 A 当前非 pending 的活跃 MM 单
    std::vector<uint32_t> liveA;
    for (uint32_t id : r.tracker.getOrderIdsForContract(codeA)) {
        UnifiedOrderInfo oi;
        if (r.tracker.getOrderInfoCopy(id, oi) && oi.isActive() && !oi.isPendingCancel())
            liveA.push_back(id);
    }
    ASSERT_FALSE(liveA.empty());

    r.rm.setZombieHalt(codeA);

    // 按合约隔离: A zombie 停报+撤单, 健康兄弟 B 的 gate 仍放行
    const QuoteGateResult ga = r.coord.evaluateQuoteGate(codeA);
    EXPECT_FALSE(ga.can_quote);
    EXPECT_TRUE(ga.cancel_mm);
    EXPECT_EQ(ga.reason, QuoteBlockReason::ZombieHalt);
    EXPECT_TRUE(r.coord.evaluateQuoteGate(codeB).can_quote);

    r.setWall(1000, 0);
    wtp::WTSTickData* tick = makeTick(codeA, 100000000, 999.0, 1001.0);
    TickContext tc = makeDirectQuoteContext(r, codeA, tick, 1000.0);
    const int buy_before = r.ctx.buyCallsFor(codeA);
    const bool ok = r.coord.processQuoting(&r.ctx, tc, tick);
    tick->release();

    EXPECT_FALSE(ok);
    EXPECT_EQ(r.ctx.buyCallsFor(codeA), buy_before) << "zombie 早退不得发新 MM 单";
    // 明示差异①: zombie 入口早退不再漏撤, cancelAll 对非 pending 存量 MM 单真实发出 stra_cancel
    for (uint32_t id : liveA) {
        EXPECT_GE(r.ctx.cancelCountFor(id), 1) << "zombie 存量 MM 单未收到撤单请求 localid=" << id;
    }
}

// 辅助: 仅终态清掉 ask 槽位, 保留非 pending 的活跃 bid 单, 使深度门 !(has_valid_bid && has_valid_ask) 通过
// 同时 quoter 里仍有真实非 pending bid 单可供 cancelAll 发出 stra_cancel 观测。
static std::vector<uint32_t> keepLiveBidOnly(CoordRig& r, const std::string& code)
{
    FutuQuoter* q = r.quoter(code);
    std::vector<uint32_t> ask_ids;
    for (const auto& po : r.ctx.placed) {
        if (po.code == code && !po.is_bid) {
            UnifiedOrderInfo oi;
            if (r.tracker.getOrderInfoCopy(po.localid, oi) && oi.isActive() && !oi.isPendingCancel())
                ask_ids.push_back(po.localid);
        }
    }
    for (uint32_t id : ask_ids)
        q->onOrder(id, true, 0.0, 1000, 0);

    std::vector<uint32_t> live_bids;
    for (const auto& po : r.ctx.placed) {
        if (po.code != code || !po.is_bid)
            continue;
        UnifiedOrderInfo oi;
        if (r.tracker.getOrderInfoCopy(po.localid, oi) && oi.isActive() && !oi.isPendingCancel())
            live_bids.push_back(po.localid);
    }
    return live_bids;
}

TEST(QuoteGateV3, RequoteAfterFillCancelsExistingQuotesOnMaxPositionHaltQuoting)
{
    const std::string code = "SHFE.ao2609";
    CoordRig r({code}, makeDaySess(false), 10);

    r.setWall(1000, 0);
    r.feed(code, 100000000, 999.0, 1001.0);
    std::vector<uint32_t> bids = keepLiveBidOnly(r, code);
    ASSERT_FALSE(bids.empty());
    const ValidQuoteSnapshot snap = r.quoter(code)->getValidQuoteSnapshot();
    ASSERT_FALSE(snap.has_valid_bid && snap.has_valid_ask) << "测试前提: 深度快照未满足双边, 可越过深度门进入风控分支";

    ContractState cs;
    ASSERT_TRUE(r.pf.getContractSnapshot(code, cs));
    ASSERT_GT(cs.max_position, 0.0);
    r.pf.updatePosition(code, cs.max_position + 20.0, 1000.0); // 净仓超 maxPosition -> halt_quoting

    r.setWall(1000, 5);
    r.requote_wall_ms += 100000;
    const int buy0 = r.ctx.totalBuyCalls();
    const int sell0 = r.ctx.totalSellCalls();
    std::vector<int> cancel_before;
    for (uint32_t id : bids) cancel_before.push_back(r.ctx.cancelCountFor(id));

    const bool ok = r.coord.requoteAfterFill(&r.ctx, code, r.seq_replay_ms + 10000, true);
    EXPECT_FALSE(ok);
    EXPECT_EQ(r.ctx.totalBuyCalls(), buy0);
    EXPECT_EQ(r.ctx.totalSellCalls(), sell0);
    // 明示差异②a: 事件补挂遇到 maxPosition halt_quoting 除 return false 外立即撤存量 MM 单
    int canceled_cnt = 0;
    for (size_t i = 0; i < bids.size(); ++i) {
        if (r.ctx.cancelCountFor(bids[i]) > cancel_before[i])
            ++canceled_cnt;
    }
    EXPECT_GT(canceled_cnt, 0) << "maxPosition halt_quoting 事件补挂分支未对存量 MM 单执行 cancelAll";
}

TEST(QuoteGateV3, RequoteAfterFillCancelsExistingQuotesOnSideFillBreakerPause)
{
    const std::string code = "SHFE.ao2609";
    CoordRig r({code}, makeDaySess(false), 10);

    r.setWall(1000, 0);
    r.feed(code, 100000000, 999.0, 1001.0);
    std::vector<uint32_t> bids = keepLiveBidOnly(r, code);
    ASSERT_FALSE(bids.empty());

    RateLimits rl = r.rm.getRateLimits();
    rl.max_consecutive_same_side = 2; // 2 手即触发
    rl.side_breaker_max_window_qty = 0.0;
    rl.same_side_window_ms = 60000;
    rl.same_side_pause_ms = 60000;
    r.rm.setRateLimits(rl);

    const uint64_t t_fill = r.seq_replay_ms + 1000;
    ASSERT_TRUE(r.rm.onSideFill(code, true, t_fill, true, 2.0)) << "测试前提: 同侧 2 手成交已触发熔断暂停";
    ASSERT_TRUE(r.rm.isPaused(code, t_fill + 10));

    r.setWall(1000, 5);
    r.requote_wall_ms += 100000;
    const int buy0 = r.ctx.totalBuyCalls();
    const int sell0 = r.ctx.totalSellCalls();

    const bool ok = r.coord.requoteAfterFill(&r.ctx, code, t_fill + 10, true);
    EXPECT_FALSE(ok);
    EXPECT_EQ(r.ctx.totalBuyCalls(), buy0);
    EXPECT_EQ(r.ctx.totalSellCalls(), sell0);
    int canceled_cnt = 0;
    for (uint32_t id : bids) {
        if (r.ctx.cancelCountFor(id) >= 1)
            ++canceled_cnt;
    }
    EXPECT_GT(canceled_cnt, 0) << "side_pause 事件补挂分支未对存量 MM 单执行 cancelAll";
}

TEST(QuoteGateV3, MarketPauseOnADoesNotDisableStaleMaintenanceOnHealthyB)
{
    const std::string codeA = "SHFE.ao2609";
    const std::string codeB = "SHFE.ao2610";
    CoordRig r({codeA, codeB}, makeDaySess(false), 10);

    UnifiedTrackerConfig tcfg = r.tracker.getConfig();
    tcfg.max_orders = 200;
    tcfg.max_age_ms = 1000;
    tcfg.stale_extension_ticks = 5.0;
    r.tracker.setConfig(tcfg);

    uint64_t ms = dayMsOf(10, 0, 0);
    for (int i = 0; i < 3; ++i, ms += 500) {
        feedAtDayMs(r, codeA, ms, 999.0, 1001.0);
        feedAtDayMs(r, codeB, ms, 999.0, 1001.0);
    }
    bool a_paused = false;
    for (int i = 0; i < 20 && !a_paused; ++i, ms += 500) {
        const double mid = (i % 2 == 0) ? 1000.0 : 1020.0;
        feedAtDayMs(r, codeA, ms, mid - 1.0, mid + 1.0);
        a_paused = r.coord.isMarketPauseCodeForTest(codeA);
    }
    ASSERT_TRUE(a_paused);
    ASSERT_EQ(r.ts.qphase.load(), QuotingPhase::MARKET) << "测试前提: A 暂停期间策略级 qphase 镜像处于 MARKET";

    // 门禁本身按合约隔离: 集合非空只拦集合内 A, 不株连 B
    EXPECT_FALSE(r.coord.evaluateQuoteGate(codeA).can_quote);
    EXPECT_EQ(r.coord.evaluateQuoteGate(codeA).reason, QuoteBlockReason::MarketPause);
    EXPECT_TRUE(r.coord.evaluateQuoteGate(codeB).can_quote);

    // 在 B 上种一笔老化且价格偏离较大的非 pending MM 单 (place_price=900, mid=1000 偏 100 ticks > 5)
    const uint64_t place_t = ms - 5000;
    const uint32_t lidB = r.ctx.next_localid++;
    r.tracker.trackMMOrder(lidB, 0, codeB, 900.0, 1.0, 900.0, place_t, true);

    TickContext tcB;
    tcB.code = codeB;
    tcB.mid = 1000.0;
    tcB.tick_size = 1.0;
    tcB.timestamp = place_t + 5000;

    // 明示差异③: processAutoCancel 计算的 normal_q 对 B 应为 true → STALE 撤单正常执行, 不被 A 的 MARKET 镜像关闭
    r.coord.processAutoCancel(&r.ctx, tcB);
    UnifiedOrderInfo oi;
    ASSERT_TRUE(r.tracker.getOrderInfoCopy(lidB, oi));
    EXPECT_TRUE(oi.isPendingCancel() || r.ctx.cancelCountFor(lidB) > 0)
        << "健康 B 的 STALE 撤单被兄弟 A 的全局 MARKET qphase 镜像株连关闭";
}

TEST(QuoteGateV3, PauseQuotingCodesNeverEntersEntryGatePreventingSelfLock)
{
    const std::string code = "SHFE.ao2609";
    CoordRig r({code}, makeDaySess(false), 10);
    r.setWall(1000, 0);

    wtp::WTSTickData* t1 = makeTick(code, 100000000, 999.0, 1001.0);
    TickContext tc1 = makeDirectQuoteContext(r, code, t1, 1000.0);
    ASSERT_TRUE(r.coord.processQuoting(&r.ctx, tc1, t1));
    t1->release();

    // 迫使 SpreadOptimizer 输出 pause_quoting=true (spread_mult 恒 >= max*ratio)
    GLFTParams gp = r.spreadOpt(code)->getParams();
    const double saved_ratio = gp.pause_spread_mult_ratio;
    gp.pause_spread_mult_ratio = 0.0001;
    r.spreadOpt(code)->setParams(gp);

    wtp::WTSTickData* t2 = makeTick(code, 100001000, 999.0, 1001.0);
    TickContext tc2 = makeDirectQuoteContext(r, code, t2, 1000.0);
    const bool paused_ok = r.coord.processQuoting(&r.ctx, tc2, t2);
    t2->release();
    EXPECT_FALSE(paused_ok) << "测试前提: SpreadOptimizer pause_quoting=true 已触发并写入 _pause_quoting_codes";

    // 事件补挂仍受 _pause_quoting_codes 原位拦截 (即使槽位已清空也不补挂)
    ackCancelAllSlots(r, code);
    r.requote_wall_ms += 100000;
    r.setWall(1000, 2);
    const int buy_paused = r.ctx.totalBuyCalls();
    EXPECT_FALSE(r.coord.requoteAfterFill(&r.ctx, code, r.seq_replay_ms + 5000, true));
    EXPECT_EQ(r.ctx.totalBuyCalls(), buy_paused);

    // 核心防自锁断言: _pause_quoting_codes 绝不在 tick 入口 gate 内, 下一拍 gate 仍放行 SpreadOptimizer 重算!
    EXPECT_TRUE(r.coord.evaluateQuoteGate(code).can_quote);
    gp.pause_spread_mult_ratio = saved_ratio;
    r.spreadOpt(code)->setParams(gp);

    r.setWall(1000, 3);
    wtp::WTSTickData* t3 = makeTick(code, 100002000, 999.0, 1001.0);
    TickContext tc3 = makeDirectQuoteContext(r, code, t3, 1000.0);
    const bool recovered_ok = r.coord.processQuoting(&r.ctx, tc3, t3);
    t3->release();
    EXPECT_TRUE(recovered_ok) << "_pause_quoting_codes 泄漏进 tick 入口 gate 导致自锁永久停报!";
    EXPECT_GT(r.ctx.totalBuyCalls(), buy_paused) << "恢复后 processQuoting 未重新挂出 MM 单";

    // 确认 :1637 erase 已执行, 事件补挂不再被 _pause_quoting_codes 拦
    ackCancelAllSlots(r, code);
    r.requote_wall_ms += 100000;
    EXPECT_TRUE(r.coord.requoteAfterFill(&r.ctx, code, r.seq_replay_ms + 20000, true));
}

TEST(QuoteGateV3, QuotingPausedEntersGateAndExitPathsRemainUnblockedUnderFullHalt)
{
    const std::string code = "SHFE.ao2609";
    CoordRig r({code}, makeDaySess(false), 10);
    r.setWall(1000, 0);
    r.feed(code, 100000000, 999.0, 1001.0);

    // _quoting_paused 进入统一门禁 (明示差异④)
    r.rm.pauseQuoting();
    const QuoteGateResult gp = r.coord.evaluateQuoteGate(code);
    EXPECT_FALSE(gp.can_quote);
    EXPECT_EQ(gp.reason, QuoteBlockReason::QuotingPaused);
    EXPECT_FALSE(gp.cancel_mm) << "quoting_paused 只停新不越权撤存量 (撤单归原 owner)";

    wtp::WTSTickData* tick = makeTick(code, 100001000, 999.0, 1001.0);
    TickContext tc = makeDirectQuoteContext(r, code, tick, 1000.0);
    const int buy0 = r.ctx.totalBuyCalls();
    EXPECT_FALSE(r.coord.processQuoting(&r.ctx, tc, tick));
    EXPECT_EQ(r.ctx.totalBuyCalls(), buy0);
    tick->release();

    r.rm.resumeQuoting();
    EXPECT_TRUE(r.coord.evaluateQuoteGate(code).can_quote);

    // 红线保护: RISK_HALTED + RM halt + closeout 下 gate 全停 MM, 但纯平仓通道永不被卡死
    r.ts.setQuotingPhase(QuotingPhase::RISK_HALTED);
    r.rm.haltTrading(RiskCategory::REVERSIBLE, 0.0);
    r.rm.markCloseoutTriggered(1000);
    ASSERT_FALSE(r.coord.evaluateQuoteGate(code).can_quote);
    ASSERT_EQ(r.coord.evaluateQuoteGate(code).reason, QuoteBlockReason::RiskHalt);

    const int exit0 = r.ctx.exit_calls;
    auto r1 = r.router.submitExitLong(&r.ctx, code.c_str(), 1010.0, 1.0, false, Source::CLOSEOUT);
    auto r2 = r.router.submitExitShort(&r.ctx, code.c_str(), 990.0, 1.0, false, Source::CLOSEOUT);
    EXPECT_FALSE(r1.rejected);
    EXPECT_FALSE(r2.rejected);
    EXPECT_FALSE(r1.rate_limited);
    EXPECT_FALSE(r2.rate_limited);
    EXPECT_EQ(r.ctx.exit_calls, exit0 + 2) << "纯平仓 submitExitLong/Short 被 MM 报价门禁拦截 (红线违背)";
}

TEST(QuoteGateV3, EvaluateQuoteGateRepeatedCallsHaveZeroSideEffects)
{
    const std::string code = "SHFE.ao2609";
    CoordRig r({code}, makeDaySess(false), 10);
    r.setWall(1000, 0);
    r.feed(code, 100000000, 999.0, 1001.0);

    const uint64_t warn0 = r.rm.getStrategyCapWarnCount();
    const uint64_t drain_warn0 = r.rm.getPendingDrainWarnCount();
    const uint64_t rec_rej0 = r.rm.getRecoveryRejectCount();
    const int cancel0 = r.ctx.cancel_calls;
    const int buy0 = r.ctx.totalBuyCalls();
    const int sell0 = r.ctx.totalSellCalls();
    const QuotingPhase qp0 = r.ts.qphase.load();

    for (int i = 0; i < 500; ++i) {
        const QuoteGateResult g = r.coord.evaluateQuoteGate(code);
        EXPECT_TRUE(g.can_quote);
        EXPECT_EQ(g.reason, QuoteBlockReason::None);
    }
    r.rm.haltTrading(RiskCategory::REVERSIBLE, 0.0);
    for (int i = 0; i < 500; ++i) {
        EXPECT_FALSE(r.coord.evaluateQuoteGate(code).can_quote);
    }

    EXPECT_EQ(r.rm.getStrategyCapWarnCount(), warn0);
    EXPECT_EQ(r.rm.getPendingDrainWarnCount(), drain_warn0);
    EXPECT_EQ(r.rm.getRecoveryRejectCount(), rec_rej0) << "门禁调用不得触碰 canRecover 的恢复闸拒绝计数";
    EXPECT_EQ(r.ctx.cancel_calls, cancel0) << "纯求值不得发撤单";
    EXPECT_EQ(r.ctx.totalBuyCalls(), buy0);
    EXPECT_EQ(r.ctx.totalSellCalls(), sell0);
    EXPECT_EQ(r.ts.qphase.load(), qp0);
    EXPECT_EQ(r.ts.errorOrigin(), TradingState::ERR_ORIGIN_NONE);
}
