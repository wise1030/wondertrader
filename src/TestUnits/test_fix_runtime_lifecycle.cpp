/*!
 * \file test_fix_runtime_lifecycle.cpp
 * \brief Wave 2-S: 策略壳 / FutuRuntimeOps / 装配 / 配置 loader 审计整改回归测试 (CORE-03/06/07/10c/11d/12c/13-6/14, D1-02/03/09, B4-03/05/07/11)
 *
 * 说明:
 *   - 所有交易上下文一律使用记录型 MockUftCtx (纯 IUftStraCtx 实现), 绝不连接任何真实交易柜台或真实 UftStraContext。
 *   - 通过 friend FutuMmLifecycleTestAccess 受控读写策略私有成员/调用私有方法; 生产路径零开销。
 *   - 所有自建临时目录均位于 std::filesystem::temp_directory_path()/wt_ut_w2s_<pid>_<seq>, 测试结束清理, 不往 src/ 写文件。
 *   - mock ctx 非 UftStraContext, 若测实盘(_is_backtest=false)逻辑直接调 FutuRuntimeOps 或显式设置 _is_backtest=false,
 *     不依赖 mock ctx 走 on_init 的 RTTI 分支。
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <poll.h>

#include "../WtFutuCore/core/UftFutuMmStrategy.h"
#include "../WtFutuCore/core/FutuRuntimeOps.h"
#include "../WtFutuCore/core/FutuModuleAssembler.h"
#include "../WtFutuCore/config/FutuConfigLoader.h"
#include "../WtFutuCore/config/FutuConfig.h"
#include "../WtFutuCore/config/FutuConfigAudit.h"
#include "../WtFutuCore/core/FutuEnginePort.h"
#include "../WtFutuCore/infra/FutuTime.h"
#include "../WtFutuCore/core/FutuPortfolio.h"
#include "../WtFutuCore/quoting/FutuQuoter.h"
#include "../WtFutuCore/risk/FutuRiskMonitor.h"
#include "../WtFutuCore/order/UnifiedOrderTracker.h"
#include "../WtFutuCore/monitor/PerformanceMonitor.h"
#include "../WtFutuCore/order/OrderRouter.h"
#include "../WtFutuCore/closeout/CloseoutExecutor.h"
#include "../WtFutuCore/closeout/CloseoutOrchestrator.h"
#include "../WtFutuCore/toxicity/SelfTradeCalibrator.h"
#include "../WtFutuCore/core/StrategyCoordinator.h"
#include "../WtFutuCore/arb/AsyncArbitrageExecutor.h"
#include "../WtFutuCore/arb/SpreadArbitrageManager.h"
#include "../WtFutuCore/signals/SignalAggregator.h"
#include "../WTSUtils/WTSCfgLoader.h"
#include "../Includes/IUftStraCtx.h"
#include "../Includes/WTSDataDef.hpp"
#include "../Includes/WTSContractInfo.hpp"
#include "../Includes/WTSSessionInfo.hpp"
#include "../Includes/ExecuteDefs.h"

namespace
{

const char* const kTestCode = "SHFE.ag2702";

std::string makeUniqueTestId(const char* prefix)
{
    static std::atomic<uint64_t> seq{1};
    return std::string(prefix) + "_" + std::to_string(::getpid()) + "_" + std::to_string(seq.fetch_add(1));
}

// ---------------- 记录型 Mock IUftStraCtx ----------------
class MockUftCtx : public wtp::IUftStraCtx
{
public:
    MockUftCtx() : wtp::IUftStraCtx("w2s_mock") {}

    uint32_t id() override { return 1; }
    void on_init() override {}
    void on_tick(const char*, wtp::WTSTickData*) override {}
    void on_order_queue(const char*, wtp::WTSOrdQueData*) override {}
    void on_order_detail(const char*, wtp::WTSOrdDtlData*) override {}
    void on_transaction(const char*, wtp::WTSTransData*) override {}

    uint32_t stra_get_date() override { return date; }
    uint32_t stra_get_time() override { return time_hhmm; }
    uint32_t stra_get_secs() override { return secs_ssmmm; }

    bool stra_cancel(uint32_t localid) override
    {
        cancel_ids.push_back(localid);
        ++cancel_calls;
        return cancel_ret;
    }
    wtp::OrderIDs stra_cancel_all(const char* stdCode) override
    {
        cancel_all_codes.push_back(stdCode ? stdCode : "");
        return cancel_all_ret;
    }

    wtp::OrderIDs stra_buy(const char* stdCode, double price, double qty, int = 0) override
    {
        ++buy_calls;
        buy_codes.push_back(stdCode ? stdCode : "");
        buy_prices.push_back(price);
        last_buy_qtys.push_back(qty);
        uint32_t lid = next_localid++;
        last_placed_buy_ids.push_back(lid);
        return wtp::OrderIDs{lid};
    }
    wtp::OrderIDs stra_sell(const char* stdCode, double price, double qty, int = 0) override
    {
        ++sell_calls;
        sell_codes.push_back(stdCode ? stdCode : "");
        sell_prices.push_back(price);
        last_sell_qtys.push_back(qty);
        uint32_t lid = next_localid++;
        last_placed_sell_ids.push_back(lid);
        return wtp::OrderIDs{lid};
    }
    uint32_t stra_enter_long(const char*, double, double, int = 0) override
    {
        ++enter_long_calls;
        return next_localid++;
    }
    uint32_t stra_enter_short(const char*, double, double, int = 0) override
    {
        ++enter_short_calls;
        return next_localid++;
    }
    uint32_t stra_exit_long(const char*, double, double, bool = false, int = 0) override
    {
        ++exit_long_calls;
        return next_localid++;
    }
    uint32_t stra_exit_short(const char*, double, double, bool = false, int = 0) override
    {
        ++exit_short_calls;
        return next_localid++;
    }

    int totalOrderApiCalls() const
    {
        return buy_calls + sell_calls + enter_long_calls + enter_short_calls + exit_long_calls + exit_short_calls;
    }

    wtp::WTSCommodityInfo* stra_get_comminfo(const char*) override { return comm_info; }
    wtp::WTSKlineSlice* stra_get_bars(const char*, const char*, uint32_t) override { return nullptr; }
    wtp::WTSTickSlice* stra_get_ticks(const char*, uint32_t) override { return nullptr; }
    wtp::WTSOrdDtlSlice* stra_get_order_detail(const char*, uint32_t) override { return nullptr; }
    wtp::WTSOrdQueSlice* stra_get_order_queue(const char*, uint32_t) override { return nullptr; }
    wtp::WTSTransSlice* stra_get_transaction(const char*, uint32_t) override { return nullptr; }
    wtp::WTSTickData* stra_get_last_tick(const char*) override { return nullptr; }
    double stra_get_position(const char*, bool = false, int32_t = 3) override { return local_pos; }
    double stra_enum_position(const char*) override { return local_pos; }
    double stra_get_local_position(const char* stdCode) override
    {
        auto it = local_pos_by_code.find(stdCode ? stdCode : "");
        return (it != local_pos_by_code.end()) ? it->second : local_pos;
    }
    double stra_get_price(const char*) override { return price; }
    double stra_get_undone(const char*) override { return 0.0; }

    void stra_sub_ticks(const char*) override { ++sub_ticks_count; }
    void stra_sub_order_queues(const char*) override {}
    void stra_sub_order_details(const char*) override {}
    void stra_sub_transactions(const char*) override {}
    void stra_log_info(const char*) override {}
    void stra_log_debug(const char*) override {}
    void stra_log_error(const char*) override {}

    uint32_t date = 20261223;
    uint32_t time_hhmm = 1458;
    uint32_t secs_ssmmm = 30000;
    bool cancel_ret = true;
    uint32_t next_localid = 5001;
    double local_pos = 0.0;
    double price = 100.0;
    std::map<std::string, double> local_pos_by_code;

    int buy_calls = 0;
    int sell_calls = 0;
    int enter_long_calls = 0;
    int enter_short_calls = 0;
    int exit_long_calls = 0;
    int exit_short_calls = 0;
    int cancel_calls = 0;
    int sub_ticks_count = 0;

    std::vector<uint32_t> cancel_ids;
    std::vector<uint32_t> last_placed_buy_ids;
    std::vector<uint32_t> last_placed_sell_ids;
    std::vector<std::string> buy_codes;
    std::vector<std::string> sell_codes;
    std::vector<double> buy_prices;
    std::vector<double> sell_prices;
    std::vector<double> last_buy_qtys;
    std::vector<double> last_sell_qtys;
    std::vector<std::string> cancel_all_codes;
    wtp::OrderIDs cancel_all_ret;
    wtp::WTSCommodityInfo* comm_info = nullptr;

    bool hasCancel(uint32_t localid) const
    {
        return std::find(cancel_ids.begin(), cancel_ids.end(), localid) != cancel_ids.end();
    }
};

// ---------------- 临时目录 RAII ----------------
class TempTestDir
{
public:
    TempTestDir()
    {
        static std::atomic<uint64_t> seq{1};
        path_ = std::filesystem::temp_directory_path() /
                ("wt_ut_w2s_" + std::to_string(::getpid()) + "_" + std::to_string(seq.fetch_add(1)));
        std::error_code ec;
        std::filesystem::create_directories(path_, ec);
    }
    ~TempTestDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    std::string str() const { return path_.string(); }
    std::string join(const std::string& name) const { return (path_ / name).string(); }

private:
    std::filesystem::path path_;
};

std::string writeTextFile(const std::string& path, const std::string& content)
{
    std::ofstream ofs(path.c_str(), std::ios::out | std::ios::trunc);
    ofs << content;
    ofs.close();
    return path;
}

wtp::WTSVariant* parseYamlText(const std::string& text)
{
    return WTSCfgLoader::load_from_content(text, true);
}

struct TickHolder
{
    wtp::WTSTickData* ptr = nullptr;
    explicit TickHolder(const char* code, double bid = 99.0, double ask = 101.0,
                        uint32_t actiontime = 145800000, uint32_t actiondate = 20261223, double vol = 10.0)
    {
        ptr = wtp::WTSTickData::create(code);
        auto& s = ptr->getTickStruct();
        s.bid_prices[0] = bid;
        s.ask_prices[0] = ask;
        s.bid_qty[0] = 10;
        s.ask_qty[0] = 10;
        s.price = (bid + ask) * 0.5;
        s.action_time = actiontime;
        s.action_date = actiondate;
        s.volume = vol;
        s.total_volume = vol;
    }
    ~TickHolder() { if (ptr) ptr->release(); }
    wtp::WTSTickData* get() const { return ptr; }
};

// ---------------- 极简 TCP 客户端辅助 (仅连本机回环 UI 测试桥, 非柜台) ----------------
struct FdGuard
{
    int fd = -1;
    ~FdGuard() { if (fd >= 0) ::close(fd); }
};

int connectLoopback(uint16_t port)
{
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

void sendLine(int fd, const std::string& s)
{
    std::string data = s + "\n";
    size_t sent = 0;
    while (sent < data.size()) {
        ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n <= 0)
            break;
        sent += static_cast<size_t>(n);
    }
}

bool readLineMatching(int fd, std::string& backlog, const std::string& needle, std::string& out_line, uint32_t timeout_ms)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (true) {
        // 先看 backlog 中是否有完整行
        size_t pos = 0;
        while (true) {
            size_t nl = backlog.find('\n', pos);
            if (nl == std::string::npos)
                break;
            std::string line = backlog.substr(pos, nl - pos);
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            pos = nl + 1;
            if (line.find(needle) != std::string::npos) {
                out_line = line;
                backlog.erase(0, pos);
                return true;
            }
        }
        if (pos > 0)
            backlog.erase(0, pos);

        auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
            return false;
        int remain_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        int pr = ::poll(&pfd, 1, remain_ms > 0 ? remain_ms : 1);
        if (pr <= 0)
            continue;
        char buf[8192];
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0)
            return false;
        backlog.append(buf, static_cast<size_t>(n));
    }
}

} // namespace

//==========================================================================
// friend 测试受控访问器 (与 UftFutuMmStrategy.h 中 friend struct 对应)
//==========================================================================

namespace futu
{

struct FutuMmLifecycleTestAccess
{
    static void setupMinimalRig(UftFutuMmStrategy& s, wtp::IUftStraCtx* ctx, bool create_coordinator = true)
    {
        s._main_ctx = ctx;
        s._contract_infos.clear();
        ContractInfo ci{};
        ci.code = kTestCode;
        ci.multiplier = 10.0;
        ci.tick_size = 1.0;
        ci.max_position = 50.0;
        ci.max_delta = 30.0;
        ci.close_time = 150000;
        ci.night_close_time = 0;
        s._contract_infos.push_back(ci);
        s._config.anchor_code = kTestCode;
        s._config.order_control.order_error_threshold = 3;

        s._risk_monitor = std::make_unique<FutuRiskMonitor>();
        s._order_tracker = std::make_unique<UnifiedOrderTracker>();
        s._order_router = std::make_unique<OrderRouter>();
        s._order_router->setOrderTracker(s._order_tracker.get());

        s._portfolio = std::make_unique<FutuPortfolio>();
        s._portfolio->addContract(kTestCode, 10.0, 1.0, 1.0, 50.0, 30.0, 0.0);

        s._performance_monitor = std::make_unique<PerformanceMonitor>();

        auto q = std::make_unique<FutuQuoter>();
        QuoterConfig qc;
        qc.code = kTestCode;
        qc.base_spread = 2.0;
        qc.base_qty = 5.0;
        qc.tick_size = 1.0;
        qc.price_protection = false;
        qc.quote_mode = QuoteMode::B1;
        q->init(qc);
        q->setOrderTracker(s._order_tracker.get());
        s._quoters[kTestCode] = std::move(q);

        if (create_coordinator)
            s._coordinator = std::make_unique<StrategyCoordinator>();

        s._closeout_executor = std::make_unique<CloseoutExecutor>();
        s._closeout_executor->setOrderRouter(s._order_router.get());
        s._closeout_executor->setOrderTracker(s._order_tracker.get());
        s._closeout_executor->setPortfolio(s._portfolio.get());
        s._closeout_executor->setRiskMonitor(s._risk_monitor.get());

        ApplicationDeps deps;
        deps.portfolio = s._portfolio.get();
        deps.order_tracker = s._order_tracker.get();
        deps.risk_monitor = s._risk_monitor.get();
        deps.order_router = s._order_router.get();
        deps.router = s._order_router.get();
        deps.trading_state = &s._trading_state;
        deps.quoters = &s._quoters;
        deps.executor = s._closeout_executor.get();
        deps.anchor_code = &s._config.anchor_code;
        deps.strategy_id = s.id();
        if (s._coordinator)
            deps.cfg = &s._coordinator->getConfig();
        s._arb_bridge.setDeps(deps);
        s._closeout_orch.setDeps(deps);
    }

    static std::unique_lock<std::recursive_mutex> lockCb(UftFutuMmStrategy& s)
    {
        return std::unique_lock<std::recursive_mutex>(s._cb_mtx);
    }
    static FutuMmConfig& config(UftFutuMmStrategy& s) { return s._config; }
    static void setBacktest(UftFutuMmStrategy& s, bool v) { s._is_backtest = v; s._config.is_backtest = v; }
    static bool isBacktest(UftFutuMmStrategy& s) { return s._is_backtest; }
    static void setMainCtx(UftFutuMmStrategy& s, wtp::IUftStraCtx* ctx) { s._main_ctx = ctx; }

    static FutuRiskMonitor* rm(UftFutuMmStrategy& s) { return s._risk_monitor.get(); }
    static FutuPortfolio* pf(UftFutuMmStrategy& s) { return s._portfolio.get(); }
    static UnifiedOrderTracker* tracker(UftFutuMmStrategy& s) { return s._order_tracker.get(); }
    static OrderRouter* router(UftFutuMmStrategy& s) { return s._order_router.get(); }
    static PerformanceMonitor* perf(UftFutuMmStrategy& s) { return s._performance_monitor.get(); }
    static CloseoutOrchestrator* closeoutOrch(UftFutuMmStrategy& s) { return &s._closeout_orch; }
    static CloseoutExecutor* closeoutExec(UftFutuMmStrategy& s) { return s._closeout_executor.get(); }
    static TradingState& ts(UftFutuMmStrategy& s) { return s._trading_state; }
    static StrategyCoordinator* coord(UftFutuMmStrategy& s) { return s._coordinator.get(); }
    static void setCoord(UftFutuMmStrategy& s, std::unique_ptr<StrategyCoordinator> c) { s._coordinator = std::move(c); }
    static FutuQuoter* quoter(UftFutuMmStrategy& s, const std::string& code) { return s._quoters[code].get(); }
    static FutuUiBridge& uiBridge(UftFutuMmStrategy& s) { return s._ui_bridge; }
    static FutuHotParamManager& hotMgr(UftFutuMmStrategy& s) { return s._hot_mgr; }
    static SelfTradeCalibrator* calibrator(UftFutuMmStrategy& s) { return s._self_trade_calibrator.get(); }

    static void setAsyncArb(UftFutuMmStrategy& s, std::unique_ptr<AsyncArbitrageExecutor> a) { s._async_arb = std::move(a); }
    static AsyncArbitrageExecutor* asyncArb(UftFutuMmStrategy& s) { return s._async_arb.get(); }
    static void setSpreadArbMgr(UftFutuMmStrategy& s, std::unique_ptr<SpreadArbitrageManager> m) { s._spread_arb_manager = std::move(m); }
    static SpreadArbitrageManager* spreadArbMgr(UftFutuMmStrategy& s) { return s._spread_arb_manager.get(); }

    static bool channelReady(UftFutuMmStrategy& s) { return s._channel_ready.load(); }
    static void setChannelReady(UftFutuMmStrategy& s, bool v) { s._channel_ready.store(v); }

    static uint32_t orderErrorCount(UftFutuMmStrategy& s) { return s._order_error_count.load(); }
    static void setOrderErrorCount(UftFutuMmStrategy& s, uint32_t v) { s._order_error_count.store(v); }
    static uint64_t pausedSince(UftFutuMmStrategy& s) { return s._quoting_paused_since.load(); }
    static void setExchangeTimeMs(UftFutuMmStrategy& s, uint64_t v) { s._exchange_time_ms.store(v); }
    static uint32_t errorStreak(UftFutuMmStrategy& s) { return s._error_pause_streak.load(); }
    static void setErrorStreak(UftFutuMmStrategy& s, uint32_t v) { s._error_pause_streak.store(v); }
    static void setLastOrderErrorSteadyMs(UftFutuMmStrategy& s, uint64_t v) { s._last_order_error_steady_ms.store(v); }

    static bool startupAborted(UftFutuMmStrategy& s) { return s._startup_aborted.load(); }
    static void setStartupAborted(UftFutuMmStrategy& s, bool v) { s._startup_aborted.store(v); }
    static bool initFailed(UftFutuMmStrategy& s) { return s._init_failed.load(); }
    static void setInitFailed(UftFutuMmStrategy& s, bool v) { s._init_failed.store(v); }
    static std::vector<ContractInfo>& contracts(UftFutuMmStrategy& s) { return s._contract_infos; }
    static void addSignalAggregator(UftFutuMmStrategy& s, const std::string& code, std::unique_ptr<SignalAggregator> a)
    {
        s._signal_aggregators[code] = std::move(a);
    }

    static bool initLiveHotForTest(UftFutuMmStrategy& s, const std::string& state_dir, bool is_backtest)
    {
        FutuHotParamManager::Targets t{};
        t.config = &s._config;
        t.quoters = &s._quoters;
        t.spread_opts = &s._spread_optimizers;
        t.aggregators = &s._signal_aggregators;
        t.coordinator = s._coordinator.get();
        t.portfolio = s._portfolio.get();
        t.per_contract_quotes = &s._per_contract_quotes;

        FutuHotParamManager::HotCrossCheckInput cc{};
        cc.num_levels = s._config.quoting.num_levels;
        cc.obligation_level = s._config.quoting.obligation_level;
        cc.scout_qty = s._config.quoting.scout_qty;
        cc.obligation_min_qty = s._config.quoting.obligation_min_qty;

        GLFTParams glft{};
        SignalAggregatorConfig sig{};
        FutuHotParamManager::LiveOptions lopts;
        lopts.restore_persisted = false;
        lopts.allow_risk = false;
        lopts.state_dir = state_dir;
        lopts.sid = s.id();
        return s._hot_mgr.initLiveParams(t, glft, sig, 2.0, 30.0, s._contract_infos, cc, lopts, is_backtest);
    }

    static bool shuttingDown(UftFutuMmStrategy& s) { return s._shutting_down.load(); }
    static void setShuttingDown(UftFutuMmStrategy& s, bool v) { s._shutting_down.store(v); }
    static bool timerJoinable(UftFutuMmStrategy& s) { return s._closeout_timer_thread.joinable(); }

    static void postCmd(UftFutuMmStrategy& s, UftFutuMmStrategy::PendingCommand::Type t, uint32_t tdate = 0,
                        double v = 0.0, const std::string& r = "")
    {
        s.postCommand(t, tdate, v, r);
    }
    static void drainCmd(UftFutuMmStrategy& s, wtp::IUftStraCtx* ctx, bool sess)
    {
        s.drainPendingCommands(ctx, sess);
    }
    static void setCmdExecuting(UftFutuMmStrategy& s, uint8_t v) { s._cmd_executing.store(v); }
    static bool cmdHasPending(UftFutuMmStrategy& s) { return s._cmd_has_pending.load(); }
    static size_t pendingCmdCount(UftFutuMmStrategy& s)
    {
        std::lock_guard<std::mutex> lk(s._cmd_mtx);
        return s._pending_cmds.size();
    }

    static bool hasRejectedId(UftFutuMmStrategy& s, uint32_t id) { return s._rejected_ids_set.count(id) > 0; }
    static bool consumeReject(UftFutuMmStrategy& s, uint32_t id) { return s.consumeRejectLocalId(id); }
    static size_t rejectedCount(UftFutuMmStrategy& s) { return s._rejected_ids_set.size(); }
    static void addRejectedId(UftFutuMmStrategy& s, uint32_t id) { s.recordRejectLocalId(id); }
    static size_t resweepCount(UftFutuMmStrategy& s) { return s._channel_cancel_resweep_ids.size(); }

    static void callHandleRiskAlert(UftFutuMmStrategy& s, const RiskAlert& a) { s.handleRiskAlert(a); }
    static void callAutoResume(UftFutuMmStrategy& s) { s.handleQuotingAutoResume(); }
    static void callDecay(UftFutuMmStrategy& s) { s.maybeDecayErrorQuotingState(); }
    static void callLeadLag(UftFutuMmStrategy& s, const char* code, wtp::WTSTickData* tick, double mid)
    {
        s.handleLeadLagPush(code, tick, mid);
    }
    static void callArbEmergencyExec(UftFutuMmStrategy& s, double v, const std::string& r, wtp::IUftStraCtx* ctx)
    {
        s.executeArbEmergencyLocked(v, r, ctx);
    }
};

} // namespace futu

using namespace futu;

namespace
{

struct W2SRuntimeLifecycle : ::testing::Test
{
    void SetUp() override
    {
        ConfigAudit::instance().reset();
    }
    void TearDown() override
    {
        ConfigAudit::instance().reset();
    }
};

std::string makeValidBaseConfigYaml(const std::string& code, const std::string& extra_top = "",
                                    const std::string& code_extra = "", const std::string& quoting_extra = "")
{
    return std::string("anchorCode: ") + code + "\n" +
           "isBacktest: true\n" +
           extra_top +
           "quoting:\n"
           "  numLevels: 1\n"
           "  baseSpread: 2.0\n" +
           (quoting_extra.empty() ? std::string("  baseQty: 5.0\n") : quoting_extra) +
           "  scoutQty: 1.0\n"
           "  obligationMinQty: 5.0\n"
           "  obligationLevel: 0\n"
           "contracts:\n"
           "  - code: " + code + "\n" +
           (code_extra.empty() ? std::string("    maxPosition: 50\n    maxDelta: 30\n") : code_extra);
}

} // namespace

//==========================================================================
// 1. 配置读取与规范化 (D1-02, C3-01, C3-05)
//==========================================================================

TEST_F(W2SRuntimeLifecycle, ConfigReadBoolHardened)
{
    const std::string y =
        "t: true\n"
        "f: false\n"
        "oneNum: 1\n"
        "zeroNum: 0\n"
        "oneStr: \"1\"\n"
        "zeroStr: \"0\"\n"
        "yesStr: yes\n"
        "noStr: no\n"
        "abc: \"abc\"\n"
        "nullV:\n"
        "emptyV: \"\"\n";
    wtp::WTSVariant* cfg = parseYamlText(y);
    ASSERT_NE(cfg, nullptr);
    EXPECT_TRUE(FutuConfig::readBool(cfg, "t", false));
    EXPECT_FALSE(FutuConfig::readBool(cfg, "f", true));
    EXPECT_TRUE(FutuConfig::readBool(cfg, "oneNum", false));
    EXPECT_FALSE(FutuConfig::readBool(cfg, "zeroNum", true));
    EXPECT_TRUE(FutuConfig::readBool(cfg, "oneStr", false));
    EXPECT_FALSE(FutuConfig::readBool(cfg, "zeroStr", true));
    EXPECT_TRUE(FutuConfig::readBool(cfg, "yesStr", false));
    EXPECT_FALSE(FutuConfig::readBool(cfg, "noStr", true));
    // 非法/空值/Null 一律回落 defVal
    EXPECT_TRUE(FutuConfig::readBool(cfg, "abc", true));
    EXPECT_FALSE(FutuConfig::readBool(cfg, "abc", false));
    EXPECT_TRUE(FutuConfig::readBool(cfg, "nullV", true));
    EXPECT_FALSE(FutuConfig::readBool(cfg, "nullV", false));
    EXPECT_TRUE(FutuConfig::readBool(cfg, "emptyV", true));
    EXPECT_TRUE(FutuConfig::readBool(cfg, "missing", true));
    EXPECT_FALSE(FutuConfig::readBool(cfg, "missing", false));
    EXPECT_TRUE(FutuConfig::readBool(nullptr, "t", true));
    cfg->release();

    // 显式数值/布尔类型 WTSVariant (非 YAML 字符串标量) 同样正确识别
    wtp::WTSVariant* obj = wtp::WTSVariant::createObject();
    obj->append("nOne", int32_t(1));
    obj->append("nZero", int32_t(0));
    obj->append("bTrue", true);
    obj->append("bFalse", false);
    EXPECT_TRUE(FutuConfig::readBool(obj, "nOne", false));
    EXPECT_FALSE(FutuConfig::readBool(obj, "nZero", true));
    EXPECT_TRUE(FutuConfig::readBool(obj, "bTrue", false));
    EXPECT_FALSE(FutuConfig::readBool(obj, "bFalse", true));
    obj->release();
}

TEST_F(W2SRuntimeLifecycle, ConfigReadUInt32Hardened)
{
    const std::string y =
        "oneNum: 1\n"
        "maxV: 4294967295\n"
        "negNum: -1\n"
        "negStr: \"-1\"\n"
        "abc: \"abc\"\n"
        "overflowStr: \"4294967296\"\n"
        "overflowNum: 4294967296\n"
        "fracReal: 10.6\n"
        "intReal: 10.0\n"
        "trailJunk: \"12abc\"\n"
        "nullV:\n"
        "emptyV: \"\"\n";
    wtp::WTSVariant* cfg = parseYamlText(y);
    ASSERT_NE(cfg, nullptr);
    EXPECT_EQ(FutuConfig::readUInt32(cfg, "oneNum", 77u), 1u);
    EXPECT_EQ(FutuConfig::readUInt32(cfg, "maxV", 77u), 4294967295u);
    EXPECT_EQ(FutuConfig::readUInt32(cfg, "negNum", 77u), 77u);
    EXPECT_EQ(FutuConfig::readUInt32(cfg, "negStr", 77u), 77u);
    EXPECT_EQ(FutuConfig::readUInt32(cfg, "abc", 77u), 77u);
    EXPECT_EQ(FutuConfig::readUInt32(cfg, "overflowStr", 77u), 77u);
    EXPECT_EQ(FutuConfig::readUInt32(cfg, "overflowNum", 77u), 77u);
    EXPECT_EQ(FutuConfig::readUInt32(cfg, "fracReal", 77u), 77u); // YAML 标量存为 VT_String "10.0" -> 非整数串拒收回落
    EXPECT_EQ(FutuConfig::readUInt32(cfg, "intReal", 77u), 77u);  // 字符串 "10.0" 非纯整数字符串 -> 回落 defVal
    EXPECT_EQ(FutuConfig::readUInt32(cfg, "trailJunk", 77u), 77u);
    EXPECT_EQ(FutuConfig::readUInt32(cfg, "nullV", 77u), 77u);
    EXPECT_EQ(FutuConfig::readUInt32(cfg, "emptyV", 77u), 77u);
    EXPECT_EQ(FutuConfig::readUInt32(cfg, "missing", 123u), 123u);
    cfg->release();

    // 显式数值类型 (VT_Real / VT_Int32 / VT_Uint64) 走数值范围与整数性校验
    wtp::WTSVariant* obj = wtp::WTSVariant::createObject();
    obj->append("realInt", 10.0);
    obj->append("realFrac", 10.6);
    obj->append("realNeg", -1.0);
    obj->append("intNeg", int32_t(-1));
    obj->append("intOk", int32_t(42));
    obj->append("u64Over", static_cast<uint64_t>(4294967296ULL));
    EXPECT_EQ(FutuConfig::readUInt32(obj, "realInt", 77u), 10u);
    EXPECT_EQ(FutuConfig::readUInt32(obj, "realFrac", 77u), 77u);
    EXPECT_EQ(FutuConfig::readUInt32(obj, "realNeg", 77u), 77u);
    EXPECT_EQ(FutuConfig::readUInt32(obj, "intNeg", 77u), 77u);
    EXPECT_EQ(FutuConfig::readUInt32(obj, "intOk", 77u), 42u);
    EXPECT_EQ(FutuConfig::readUInt32(obj, "u64Over", 77u), 77u);
    obj->release();
}

TEST_F(W2SRuntimeLifecycle, ConfigPerfLatencyNegativeNoWrapAndReadDoubleNaN)
{
    const std::string y = makeValidBaseConfigYaml(kTestCode) +
        "performance:\n"
        "  latencyThreshold: -50\n";
    wtp::WTSVariant* cfg = parseYamlText(y);
    ASSERT_NE(cfg, nullptr);
    FutuMmConfig mm;
    std::vector<ContractInfo> infos;
    ASSERT_TRUE(FutuConfigLoader::load(cfg, mm, infos, "w2s_lat"));
    EXPECT_EQ(mm.perf.monitor_latency_threshold, 100000u);
    cfg->release();

    const std::string y2 = makeValidBaseConfigYaml(kTestCode, "", "", "  baseQty: -3\n");
    wtp::WTSVariant* cfg2 = parseYamlText(y2);
    FutuMmConfig mm2;
    std::vector<ContractInfo> i2;
    EXPECT_FALSE(FutuConfigLoader::load(cfg2, mm2, i2, "w2s_neg_bq")); // 非正 baseQty 拒绝加载
    cfg2->release();
}

TEST_F(W2SRuntimeLifecycle, LoaderQuoteModeExplicitAAllowedAndInvalidCombosRejected)
{
    // 1) 显式 quoteMode: A 且手数/带宽满足 -> loader 正常放行并解析为 QuoteMode::A
    {
        const std::string y = makeValidBaseConfigYaml(kTestCode, "", "",
            "  baseQty: 5.0\n  useBilateralQuote: false\n  quoteMode: A\n  obligationMaxSpreadTicks: 10\n");
        wtp::WTSVariant* cfg = parseYamlText(y);
        ASSERT_NE(cfg, nullptr);
        FutuMmConfig mm;
        std::vector<ContractInfo> infos;
        ASSERT_TRUE(FutuConfigLoader::load(cfg, mm, infos, "w2s_qm_a")) << "显式 quoteMode: A 应被 loader 正常接受";
        EXPECT_EQ(mm.quoting.quote_mode, QuoteMode::A);
        cfg->release();
    }
    // 2) 缺省 quoteMode 键 -> 默认 B1 (无 legacy)
    {
        const std::string y = makeValidBaseConfigYaml(kTestCode);
        wtp::WTSVariant* cfg = parseYamlText(y);
        ASSERT_NE(cfg, nullptr);
        FutuMmConfig mm;
        std::vector<ContractInfo> infos;
        ASSERT_TRUE(FutuConfigLoader::load(cfg, mm, infos, "w2s_qm_def"));
        EXPECT_EQ(mm.quoting.quote_mode, QuoteMode::B1);
        cfg->release();
    }
    // 3) 非法 quoteMode 值 -> 拒绝
    {
        const std::string y = makeValidBaseConfigYaml(kTestCode, "", "", "  baseQty: 5.0\n  quoteMode: B3\n");
        wtp::WTSVariant* cfg = parseYamlText(y);
        ASSERT_NE(cfg, nullptr);
        FutuMmConfig mm;
        std::vector<ContractInfo> infos;
        EXPECT_FALSE(FutuConfigLoader::load(cfg, mm, infos, "w2s_qm_b3"));
        cfg->release();
    }
    // 4) v2.1: A 与 B2 同样允许开启 scoutEnabled (默认仍 false); scout 子参数校验三模式统一
    // 注: makeValidBaseConfigYaml 尾部固定带 scoutQty: 1.0, 需要自定义 scoutQty 时用 rfind 替换该行避免同键重复
    auto makeScoutYaml = [](const std::string& qmode, bool on, const std::string& extra_q,
                            const std::string& scout_qty_str = std::string()) {
        std::string y = makeValidBaseConfigYaml(kTestCode, "", "",
            "  baseQty: 5.0\n  quoteMode: " + qmode + "\n  scoutEnabled: " + std::string(on ? "true\n" : "false\n") + extra_q);
        if (!scout_qty_str.empty()) {
            const std::string tail_key = "  scoutQty: 1.0\n";
            const size_t pos = y.rfind(tail_key);
            EXPECT_NE(pos, std::string::npos);
            y.replace(pos, tail_key.size(), "  scoutQty: " + scout_qty_str + "\n");
        }
        return y;
    };
    for (const char* qm : {"A", "B1", "B2"}) {
        const std::string qmode(qm);
        {
            const std::string y = makeScoutYaml(qmode, true,
                "  scoutOffsetTicks: 0.0\n  scoutMoveCancelTicks: 2.5\n  scoutCancelBudgetRatio: 0.5\n", "2");
            wtp::WTSVariant* cfg = parseYamlText(y);
            ASSERT_NE(cfg, nullptr);
            FutuMmConfig mm;
            std::vector<ContractInfo> infos;
            ASSERT_TRUE(FutuConfigLoader::load(cfg, mm, infos, "w2s_qm_scout_on")) << "quoteMode=" << qm << " 应允许开启 scout";
            EXPECT_EQ(mm.quoting.quote_mode, qmode == "A" ? QuoteMode::A : (qmode == "B1" ? QuoteMode::B1 : QuoteMode::B2));
            EXPECT_TRUE(mm.quoting.scout_enabled);
            EXPECT_DOUBLE_EQ(mm.quoting.scout_qty, 2.0);
            EXPECT_DOUBLE_EQ(mm.quoting.scout_offset_ticks, 0.0);
            EXPECT_DOUBLE_EQ(mm.quoting.scout_move_cancel_ticks, 2.5);
            EXPECT_DOUBLE_EQ(mm.quoting.scout_cancel_budget_ratio, 0.5);
            cfg->release();
        }
        {
            const std::string y = makeScoutYaml(qmode, true, "  scoutMoveCancelTicks: 0\n");
            wtp::WTSVariant* cfg = parseYamlText(y);
            ASSERT_NE(cfg, nullptr);
            FutuMmConfig mm;
            std::vector<ContractInfo> infos;
            EXPECT_FALSE(FutuConfigLoader::load(cfg, mm, infos, "w2s_qm_scout_bad_move")) << "quoteMode=" << qm;
            cfg->release();
        }
        for (const std::string& bad_sq : {"6.0", "1.5", "0"}) {
            const std::string y = makeScoutYaml(qmode, true, "", bad_sq);
            wtp::WTSVariant* cfg = parseYamlText(y);
            ASSERT_NE(cfg, nullptr);
            FutuMmConfig mm;
            std::vector<ContractInfo> infos;
            EXPECT_FALSE(FutuConfigLoader::load(cfg, mm, infos, "w2s_qm_scout_bad_qty"))
                << "非法 scoutQty=" << bad_sq << " (>baseQty/非整数/<1) 应拒绝, quoteMode=" << qm;
            cfg->release();
        }
        {
            const std::string y = makeScoutYaml(qmode, false,
                "  scoutOffsetTicks: 0.0\n  scoutCancelBudgetRatio: 0.5\n  scoutMoveCancelTicks: 3.0\n");
            wtp::WTSVariant* cfg = parseYamlText(y);
            ASSERT_NE(cfg, nullptr);
            FutuMmConfig mm;
            std::vector<ContractInfo> infos;
            ASSERT_TRUE(FutuConfigLoader::load(cfg, mm, infos, "w2s_qm_scout_off_subkeys"));
            EXPECT_FALSE(mm.quoting.scout_enabled);
            cfg->release();
        }
    }
    // 4b) v2.1 退役死键不再触发拒绝加载 (含原超范围拒载的 obligTargetSpreadTicks=999 与历史 qtyDecayFactor:0.7)
    {
        const std::string y = makeValidBaseConfigYaml(kTestCode, "", "",
            "  baseQty: 5.0\n  quoteMode: B1\n  qtyDecayFactor: 0.7\n  obligTargetSpreadTicks: 999\n"
            "  scoutCancelOnFill: false\n  scoutEscalateMain: true\n");
        wtp::WTSVariant* cfg = parseYamlText(y);
        ASSERT_NE(cfg, nullptr);
        FutuMmConfig mm;
        std::vector<ContractInfo> infos;
        ASSERT_TRUE(FutuConfigLoader::load(cfg, mm, infos, "w2s_qm_retired_keys_no_reject"))
            << "退役死键即使带历史非法值也不得再拒绝加载";
        EXPECT_FALSE(mm.quoting.scout_enabled);
        cfg->release();
    }
    // 5) A/B1 显式 obligationMinQty > baseQty -> 拒绝 (防单档凑不够考核深度)
    {
        // 注: makeValidBaseConfigYaml 尾部固定带 obligationMinQty: 5.0, 故这里令 baseQty=4.0 < 5.0 触发强校验 (避免同键重复)
        const std::string y = makeValidBaseConfigYaml(kTestCode, "", "",
            "  baseQty: 4.0\n  quoteMode: B1\n");
        wtp::WTSVariant* cfg = parseYamlText(y);
        ASSERT_NE(cfg, nullptr);
        FutuMmConfig mm;
        std::vector<ContractInfo> infos;
        EXPECT_FALSE(FutuConfigLoader::load(cfg, mm, infos, "w2s_qm_qty_mismatch"));
        cfg->release();
    }
}

TEST_F(W2SRuntimeLifecycle, LoaderRejectsUseBilateralQuoteTrueEvenWithObligationZero)
{
    // 漏口回归: 旧校验仅拒绝 useBilateralQuote=true && obligationLevel!=0,
    // obligationLevel=0 配 true 会被放行; V3 改为无条件 fail-closed。
    {
        const std::string y = makeValidBaseConfigYaml(kTestCode, "", "", "  baseQty: 5.0\n  useBilateralQuote: true\n");
        wtp::WTSVariant* cfg = parseYamlText(y);
        ASSERT_NE(cfg, nullptr);
        FutuMmConfig mm;
        std::vector<ContractInfo> infos;
        EXPECT_FALSE(FutuConfigLoader::load(cfg, mm, infos, "w2s_bq_true_obl0")) << "useBilateralQuote=true (obligationLevel=0) 必须拒绝加载";
        cfg->release();
    }
    // 显式 false 正常放行
    {
        const std::string y = makeValidBaseConfigYaml(kTestCode, "", "", "  baseQty: 5.0\n  useBilateralQuote: false\n");
        wtp::WTSVariant* cfg = parseYamlText(y);
        ASSERT_NE(cfg, nullptr);
        FutuMmConfig mm;
        std::vector<ContractInfo> infos;
        EXPECT_TRUE(FutuConfigLoader::load(cfg, mm, infos, "w2s_bq_false")) << "useBilateralQuote=false 应正常通过 loader";
        EXPECT_FALSE(mm.quoting.use_bilateral_quote);
        cfg->release();
    }
}

TEST_F(W2SRuntimeLifecycle, NormalizeTwoSegCodeRules)
{
    std::string out;
    EXPECT_TRUE(FutuConfigLoader::normalizeTwoSegCode("INE.ec2701", out));
    EXPECT_EQ(out, "INE.ec2701"); // 字母大小写原样保留
    EXPECT_TRUE(FutuConfigLoader::normalizeTwoSegCode("CZCE.MA701", out));
    EXPECT_EQ(out, "CZCE.MA701");

    EXPECT_TRUE(FutuConfigLoader::normalizeTwoSegCode("SHFE.ao.ao2609", out));
    EXPECT_EQ(out, "SHFE.ao2609");
    EXPECT_TRUE(FutuConfigLoader::normalizeTwoSegCode("INE.ec.ec2607", out));
    EXPECT_EQ(out, "INE.ec2607");
    EXPECT_TRUE(FutuConfigLoader::normalizeTwoSegCode("SHFE.ag.ag2702", out));
    EXPECT_EQ(out, "SHFE.ag2702");
    EXPECT_TRUE(FutuConfigLoader::normalizeTwoSegCode("INE.ec.2607", out));
    EXPECT_EQ(out, "INE.ec2607"); // 末段纯数字的三段写法须拼回中间品种字母
    EXPECT_TRUE(FutuConfigLoader::normalizeTwoSegCode("SHFE.ag.2612", out));
    EXPECT_EQ(out, "SHFE.ag2612");

    // 非法: 裸码 / 空段 / >2 点 / 多空格空串
    EXPECT_FALSE(FutuConfigLoader::normalizeTwoSegCode("ao2609", out));
    EXPECT_FALSE(FutuConfigLoader::normalizeTwoSegCode("SHFE..ao2609", out));
    EXPECT_FALSE(FutuConfigLoader::normalizeTwoSegCode(".ao2609", out));
    EXPECT_FALSE(FutuConfigLoader::normalizeTwoSegCode("SHFE.", out));
    EXPECT_FALSE(FutuConfigLoader::normalizeTwoSegCode("SHFE.ag.ao.2609", out));
    EXPECT_FALSE(FutuConfigLoader::normalizeTwoSegCode("", out));
}

TEST_F(W2SRuntimeLifecycle, LoaderCodeNormalizeRejectBareAndMaxPosFallback)
{
    // 裸码 contracts.code 拒绝加载
    {
        wtp::WTSVariant* cfg = parseYamlText(makeValidBaseConfigYaml("ao2702", "", "    maxPosition: 50\n"));
        FutuMmConfig mm;
        std::vector<ContractInfo> infos;
        EXPECT_FALSE(FutuConfigLoader::load(cfg, mm, infos, "w2s_bare_c"));
        cfg->release();
    }
    // 裸码 anchorCode 拒绝加载
    {
        wtp::WTSVariant* cfg2 = parseYamlText("anchorCode: ao2702\ncontracts:\n  - code: SHFE.ao2702\n");
        FutuMmConfig mm2;
        std::vector<ContractInfo> infos2;
        EXPECT_FALSE(FutuConfigLoader::load(cfg2, mm2, infos2, "w2s_bare_a"));
        cfg2->release();
    }
    // 三段码归一化 + maxPosition 未配置 (-1 默认) 回退非零硬顶 + baseQty 小数 floor
    {
        std::string y = makeValidBaseConfigYaml("SHFE.ao.ao2609", "", "    maxDelta: 25\n    baseQty: 10.6\n", "  baseQty: 10.6\n");
        wtp::WTSVariant* cfg = parseYamlText(y);
        ASSERT_NE(cfg, nullptr);
        FutuMmConfig mm;
        std::vector<ContractInfo> infos;
        ASSERT_TRUE(FutuConfigLoader::load(cfg, mm, infos, "w2s_norm3"));
        EXPECT_EQ(mm.anchor_code, "SHFE.ao2609");
        ASSERT_EQ(infos.size(), 1u);
        EXPECT_EQ(infos[0].code, "SHFE.ao2609");
        EXPECT_GT(infos[0].max_position, 0.0); // 绝不静默变 0 (避免连带跳过 side_pause)
        EXPECT_DOUBLE_EQ(mm.quoting.base_qty, 10.0);   // 正小数 floor
        EXPECT_DOUBLE_EQ(infos[0].base_qty, 10.0);     // per-contract 正小数 floor
        cfg->release();
    }
}

TEST_F(W2SRuntimeLifecycle, ConfigAuditLargeArrayTruncationWarnOnly)
{
    std::string y = "contracts:\n";
    for (int i = 0; i < 40; ++i)
        y += "  - code: SHFE.ag2702\n";
    wtp::WTSVariant* cfg = parseYamlText(y);
    ASSERT_NE(cfg, nullptr);
    auto& audit = ConfigAudit::instance();
    audit.reset();
    audit.beginSource("w2s_large_arr.yaml", cfg);
    // 真实断言 ConfigAudit 只登记前 32 个数组元素: 第 35 个元素节点未登记 _node_source, noteRead 被忽略;
    // 第 0 个元素 noteRead 正常计入 contracts.code。仅断言非负/size_t 恒真会被本断言立即替代。
    wtp::WTSVariant* arr = cfg->get("contracts");
    ASSERT_NE(arr, nullptr);
    ASSERT_GE(arr->size(), 40u);
    audit.noteRead(arr->get(static_cast<uint32_t>(35)), "code");
    EXPECT_EQ(audit.readCount("w2s_large_arr.yaml"), 0u)
        << "超过 32 截断的数组元素未纳入审计跟踪, 其 noteRead 不应计为已读";
    audit.noteRead(arr->get(static_cast<uint32_t>(0)), "code");
    EXPECT_EQ(audit.readCount("w2s_large_arr.yaml"), 1u)
        << "前 32 个数组元素的 noteRead 必须正常计入 read (contracts.code)";
    cfg->release();
    audit.reset();
}

TEST_F(W2SRuntimeLifecycle, MonitorBridgeTradeTime14DigitsExact)
{
    const uint64_t wall_ms = 1766747881234ULL; // 固定 epoch ms, 用 localtime_r 独立算期望
    const std::time_t sec = static_cast<std::time_t>(wall_ms / 1000ULL);
    std::tm tmv{};
    ASSERT_NE(localtime_r(&sec, &tmv), nullptr);
    const uint64_t expect_hms = static_cast<uint64_t>(tmv.tm_hour * 10000 + tmv.tm_min * 100 + tmv.tm_sec);

    const uint64_t t = FutuRuntimeOps::buildMonitorTradeTime(20261223u, wall_ms);
    EXPECT_EQ(t, 20261223ULL * 1000000ULL + expect_hms);
    EXPECT_GE(t, 10000000000000ULL); // >= 10^13 -> 恰好 14 位十进制数
    EXPECT_LT(t, 100000000000000ULL); // < 10^14
    std::string s = std::to_string(t);
    EXPECT_EQ(s.size(), 14u);
    EXPECT_EQ(s.substr(0, 8), "20261223");
    // 秒、分字段落在合法范围内
    EXPECT_LT(t % 100ULL, 60ULL);
    EXPECT_LT((t / 100ULL) % 100ULL, 60ULL);
}

//==========================================================================
// 2. CORE-03 拒单 / 计数 / FIFO 伴生 / 退避试探恢复 / ACK
//==========================================================================

TEST_F(W2SRuntimeLifecycle, RejectThenLateCancelSingleCountNoCancelRateNoRequote)
{
    MockUftCtx ctx;
    const std::string sid = makeUniqueTestId("w2s_rej");
    UftFutuMmStrategy s(sid.c_str());
    FutuMmLifecycleTestAccess::setupMinimalRig(s, &ctx);
    FutuMmLifecycleTestAccess::setBacktest(s, false); // 走实盘分支以检验 companion 抑制 requote 与 recordCancel
    FutuMmLifecycleTestAccess::setExchangeTimeMs(s, 1000000ULL);
    FutuMmLifecycleTestAccess::setChannelReady(s, true);

    // 收紧撤单速率窗口到 1 (0 笔撤单时 checkRateLimits=true; 若有任何 recordCancel 则变 false)
    RateLimits rl = FutuMmLifecycleTestAccess::rm(s)->getRateLimits();
    rl.max_cancels_per_sec = 1;
    rl.max_orders_per_sec = 10000;
    rl.max_trades_per_sec = 10000;
    FutuMmLifecycleTestAccess::rm(s)->setRateLimits(rl);
    FutuMmLifecycleTestAccess::rm(s)->setCurrentTime(100000);

    // 让 quoter + tracker 跟踪一个 MM 买单 (用 quoter refresh 建立真实槽位与 tracker MM 记录)
    FutuQuoter* q = FutuMmLifecycleTestAccess::quoter(s, kTestCode);
    FutuQuoter::QuoteRequest req{};
    req.mid = 100.0;
    req.l0_bid_price = 99.0;
    req.l0_ask_price = 101.0;
    req.best_bid = 99.0;
    req.best_ask = 101.0;
    req.upper_limit = 200.0;
    req.lower_limit = 50.0;
    req.now = 1000000ULL;
    ASSERT_GT(q->refreshQuotes(&ctx, req), 0u);
    ASSERT_EQ(ctx.last_placed_buy_ids.size(), 1u);
    const uint32_t lid = ctx.last_placed_buy_ids[0];

    ctx.buy_calls = 0;
    ctx.sell_calls = 0;
    ctx.cancel_ids.clear();

    // 1) on_entrust(false) -> 只计 1 次错误
    s.on_entrust(lid, false, "some arbitrary broker message");
    EXPECT_EQ(FutuMmLifecycleTestAccess::orderErrorCount(s), 1u);
    EXPECT_TRUE(FutuMmLifecycleTestAccess::hasRejectedId(s, lid)); // 已进拒单 FIFO 集合
    EXPECT_FALSE(q->isMyOrder(lid)); // 拒单死槽已清

    // 2) 迟到 on_order(isCanceled=true) 同 localid -> 拒单伴生伪撤单终态
    s.on_order(&ctx, lid, kTestCode, true, 0, 5.0, 0.0, 99.0, true);
    EXPECT_EQ(FutuMmLifecycleTestAccess::orderErrorCount(s), 1u) << "迟到伪撤不得重复计入错误次数";
    EXPECT_FALSE(FutuMmLifecycleTestAccess::hasRejectedId(s, lid)) << "伴生识别后应从拒单集合消费移除";
    // 柜台对同一拒单重复推送第二条伪 isCanceled 终态: 已消费伴生窗口仍须识别, 不补挂/不重复计速率
    s.on_order(&ctx, lid, kTestCode, true, 0, 5.0, 0.0, 99.0, true);
    EXPECT_FALSE(FutuMmLifecycleTestAccess::consumeReject(s, 424242u)) << "未拒过的普通 localid 不得误判为拒单伴生";
    EXPECT_EQ(ctx.buy_calls, 0) << "拒单伴生不得触发任何回报线程补挂买单";
    EXPECT_EQ(ctx.sell_calls, 0) << "拒单伴生不得触发任何回报线程补挂卖单";
    EXPECT_TRUE(FutuMmLifecycleTestAccess::rm(s)->checkRateLimits()) << "撤单回报/伪撤绝不计入撤单速率窗口";

    // 确认无 CANCEL_TO_ACK 计时 (拒单伴生跳过)
    if (FutuMmLifecycleTestAccess::perf(s))
        EXPECT_EQ(FutuMmLifecycleTestAccess::perf(s)->getLatencyStats(LatencyType::CANCEL_TO_ACK).count, 0u);

    // 正向探针对照: 手动 recordCancelRequest 一次会让 checkRateLimits() 变 false (证明上面探针灵敏有效)
    FutuMmLifecycleTestAccess::rm(s)->recordCancelRequest();
    EXPECT_FALSE(FutuMmLifecycleTestAccess::rm(s)->checkRateLimits());
}

TEST_F(W2SRuntimeLifecycle, ErrorLatch1050RejectsPausedSinceUnchangedProbeAndStreakBackoff)
{
    MockUftCtx ctx;
    const std::string sid = makeUniqueTestId("w2s_streak");
    UftFutuMmStrategy s(sid.c_str());
    FutuMmLifecycleTestAccess::setupMinimalRig(s, &ctx, /*create_coordinator=*/false);
    FutuMmLifecycleTestAccess::setBacktest(s, true);

    const uint64_t t_enter = 2000000ULL;
    uint32_t next_lid = 100;
    // 先喂到 threshold=3 进 ERROR (前两次不到阈值不 pause)
    FutuMmLifecycleTestAccess::setExchangeTimeMs(s, t_enter - 50);
    s.on_entrust(next_lid++, false, "r1");
    EXPECT_EQ(FutuMmLifecycleTestAccess::ts(s).qphase.load(), QuotingPhase::NORMAL);
    FutuMmLifecycleTestAccess::setExchangeTimeMs(s, t_enter - 25);
    s.on_entrust(next_lid++, false, "r2");
    EXPECT_EQ(FutuMmLifecycleTestAccess::ts(s).qphase.load(), QuotingPhase::NORMAL);
    FutuMmLifecycleTestAccess::setExchangeTimeMs(s, t_enter);
    s.on_entrust(next_lid++, false, "r3");
    ASSERT_EQ(FutuMmLifecycleTestAccess::ts(s).qphase.load(), QuotingPhase::ERROR);
    const uint64_t first_paused_since = FutuMmLifecycleTestAccess::pausedSince(s);
    EXPECT_EQ(first_paused_since, t_enter);
    EXPECT_EQ(FutuMmLifecycleTestAccess::errorStreak(s), 1u);

    // 已在 ERROR 态下再灌 1050 笔拒单 (推进 replay 时钟) —— paused_since 完全不变, streak 不增
    for (int i = 0; i < 1050; ++i) {
        FutuMmLifecycleTestAccess::setExchangeTimeMs(s, t_enter + 1000ULL * static_cast<uint64_t>(i + 1));
        s.on_entrust(next_lid++, false, "storm");
    }
    EXPECT_EQ(FutuMmLifecycleTestAccess::pausedSince(s), first_paused_since) << "ERROR 闩锁期间绝不重刷退避起点顺延";
    EXPECT_EQ(FutuMmLifecycleTestAccess::ts(s).qphase.load(), QuotingPhase::ERROR);
    EXPECT_EQ(FutuMmLifecycleTestAccess::errorStreak(s), 1u);
    EXPECT_EQ(FutuMmLifecycleTestAccess::orderErrorCount(s), 3u + 1050u);

    // 手动把时钟拉回到 first_paused_since + 9500 (避免上面推进了 +1050s 时钟直接超退避)
    // streak=1 退避基准 10s: +9500ms 未到点不恢复
    FutuMmLifecycleTestAccess::setExchangeTimeMs(s, first_paused_since + 9500ULL);
    FutuMmLifecycleTestAccess::callAutoResume(s);
    EXPECT_EQ(FutuMmLifecycleTestAccess::ts(s).qphase.load(), QuotingPhase::ERROR);

    // +10500ms > 10s -> 试探恢复 NORMAL, count 变为 threshold-1 (=2), paused_since=0
    FutuMmLifecycleTestAccess::setExchangeTimeMs(s, first_paused_since + 10500ULL);
    FutuMmLifecycleTestAccess::callAutoResume(s);
    EXPECT_EQ(FutuMmLifecycleTestAccess::ts(s).qphase.load(), QuotingPhase::NORMAL);
    EXPECT_EQ(FutuMmLifecycleTestAccess::pausedSince(s), 0u);
    EXPECT_EQ(FutuMmLifecycleTestAccess::orderErrorCount(s), 2u) << "试探恢复 count 应重置为 threshold-1";

    // 试探期再被拒 1 笔 -> 立即重进 ERROR 且 streak=2
    FutuMmLifecycleTestAccess::setExchangeTimeMs(s, first_paused_since + 11000ULL);
    s.on_entrust(next_lid++, false, "probe reject");
    EXPECT_EQ(FutuMmLifecycleTestAccess::ts(s).qphase.load(), QuotingPhase::ERROR);
    EXPECT_EQ(FutuMmLifecycleTestAccess::errorStreak(s), 2u);

    // streak=2 退避 20s (+15s 不恢复, +21s 恢复)
    FutuMmLifecycleTestAccess::setExchangeTimeMs(s, first_paused_since + 11000ULL + 15000ULL);
    FutuMmLifecycleTestAccess::callAutoResume(s);
    EXPECT_EQ(FutuMmLifecycleTestAccess::ts(s).qphase.load(), QuotingPhase::ERROR) << "streak=2 退避应为 20s 而非 10s";
    FutuMmLifecycleTestAccess::setExchangeTimeMs(s, first_paused_since + 11000ULL + 21000ULL);
    FutuMmLifecycleTestAccess::callAutoResume(s);
    EXPECT_EQ(FutuMmLifecycleTestAccess::ts(s).qphase.load(), QuotingPhase::NORMAL);

    // 非 ERROR 正常报价持续 30s 无拒单 -> streak 与 count 清零 (用受控 last_error steady 时刻模拟)
    FutuMmLifecycleTestAccess::setLastOrderErrorSteadyMs(s, futu::steadyNowMs() - 31000ULL);
    FutuMmLifecycleTestAccess::callDecay(s);
    EXPECT_EQ(FutuMmLifecycleTestAccess::errorStreak(s), 0u);
    EXPECT_EQ(FutuMmLifecycleTestAccess::orderErrorCount(s), 0u);

    // 拒单 FIFO 有界 4096 环验证
    for (uint32_t i = 1; i <= 5000; ++i)
        FutuMmLifecycleTestAccess::addRejectedId(s, 100000u + i);
    EXPECT_EQ(FutuMmLifecycleTestAccess::rejectedCount(s), 4096u);
    EXPECT_FALSE(FutuMmLifecycleTestAccess::hasRejectedId(s, 100001u)); // 最旧已被挤出
    EXPECT_TRUE(FutuMmLifecycleTestAccess::hasRejectedId(s, 105000u));  // 最新在集合中
}

TEST_F(W2SRuntimeLifecycle, EntrustCleanupInRiskHaltedAndCloseoutRejectRelease)
{
    MockUftCtx ctx;
    const std::string sid = makeUniqueTestId("w2s_rh");
    UftFutuMmStrategy s(sid.c_str());
    FutuMmLifecycleTestAccess::setupMinimalRig(s, &ctx);
    FutuMmLifecycleTestAccess::setBacktest(s, false);
    FutuMmLifecycleTestAccess::ts(s).setQuotingPhase(QuotingPhase::RISK_HALTED);
    FutuMmLifecycleTestAccess::rm(s)->setCurrentTime(100000);

    // 建一个 MM 单槽位 (在 RISK_HALTED 前直接调 quoter refresh 或 tracker track; refreshQuotes 不看 qphase)
    FutuQuoter* q = FutuMmLifecycleTestAccess::quoter(s, kTestCode);
    FutuQuoter::QuoteRequest req{};
    req.mid = 100.0; req.l0_bid_price = 99.0; req.l0_ask_price = 101.0;
    req.best_bid = 99.0; req.best_ask = 101.0; req.upper_limit = 200.0; req.lower_limit = 50.0; req.now = 1000;
    // refreshQuotes 内部 cancelLevelOrders 不影响空槽
    ASSERT_GT(q->refreshQuotes(&ctx, req), 0u);
    ASSERT_EQ(ctx.last_placed_buy_ids.size(), 1u);
    const uint32_t mm_lid = ctx.last_placed_buy_ids[0];
    ASSERT_TRUE(q->isMyOrder(mm_lid));
    ASSERT_TRUE(FutuMmLifecycleTestAccess::tracker(s)->isTrackedMMOrder(mm_lid));

    // RISK_HALTED 下 onEntrust(false): 完成 quoter/tracker 清理, _order_error_count 不涨, qphase 仍 RISK_HALTED
    const uint32_t before_err = FutuMmLifecycleTestAccess::orderErrorCount(s);
    s.on_entrust(mm_lid, false, "rejected in risk halted");
    EXPECT_FALSE(q->isMyOrder(mm_lid)) << "RISK_HALTED 下 MM 拒单死槽必须清理";
    EXPECT_FALSE(FutuMmLifecycleTestAccess::tracker(s)->isTrackedMMOrder(mm_lid)) << "RISK_HALTED 下 tracker 死单必须清理";
    EXPECT_EQ(FutuMmLifecycleTestAccess::orderErrorCount(s), before_err);
    EXPECT_EQ(FutuMmLifecycleTestAccess::ts(s).qphase.load(), QuotingPhase::RISK_HALTED);

    // closeout 单: 经 OrderRouter 以 Source::CLOSEOUT 下 1 笔 (mock stra_buy 返回 localid 并记入 router active)
    ctx.buy_calls = 0;
    OrderSubmitResult co_res = FutuMmLifecycleTestAccess::router(s)->submitBuy(&ctx, kTestCode, 99.0, 2.0, Source::CLOSEOUT, 0);
    ASSERT_FALSE(co_res.localids.empty());
    const uint32_t co_lid = co_res.localids[0];
    EXPECT_TRUE(FutuMmLifecycleTestAccess::router(s)->isOrderFromSource(co_lid, Source::CLOSEOUT));
    const uint64_t rej_cnt_before = FutuMmLifecycleTestAccess::closeoutOrch(s)->getCloseoutEntrustRejectCount();
    const uint32_t router_active_before = FutuMmLifecycleTestAccess::router(s)->getActiveCountBySource(Source::CLOSEOUT);
    ASSERT_GE(router_active_before, 1u);

    s.on_entrust(co_lid, false, "closeout rejected in risk halted");
    EXPECT_EQ(FutuMmLifecycleTestAccess::closeoutOrch(s)->getCloseoutEntrustRejectCount(), rej_cnt_before + 1)
        << "closeout 拒单在 RISK_HALTED 下也必须调到 notifyEntrustFailed (来源在 finalizeOrder 前未被抹)";
    EXPECT_EQ(FutuMmLifecycleTestAccess::router(s)->getActiveCountBySource(Source::CLOSEOUT), router_active_before - 1)
        << "closeout 拒单后 router 在途应释放";
    EXPECT_EQ(FutuMmLifecycleTestAccess::orderErrorCount(s), before_err) << "closeout 拒单不污染 MM 错误计数";

    // 非 halt 状态下 closeout 拒单同样 notifyEntrustFailed 且不污染 MM 错误计数/不切 ERROR
    FutuMmLifecycleTestAccess::ts(s).resumeFromRisk(); // -> NORMAL
    ASSERT_EQ(FutuMmLifecycleTestAccess::ts(s).qphase.load(), QuotingPhase::NORMAL);
    OrderSubmitResult co_res2 = FutuMmLifecycleTestAccess::router(s)->submitBuy(&ctx, kTestCode, 99.0, 2.0, Source::CLOSEOUT, 0);
    ASSERT_FALSE(co_res2.localids.empty());
    const uint32_t co_lid2 = co_res2.localids[0];
    s.on_entrust(co_lid2, false, "closeout rejected while normal");
    EXPECT_EQ(FutuMmLifecycleTestAccess::closeoutOrch(s)->getCloseoutEntrustRejectCount(), rej_cnt_before + 2);
    EXPECT_EQ(FutuMmLifecycleTestAccess::orderErrorCount(s), before_err);
    EXPECT_EQ(FutuMmLifecycleTestAccess::ts(s).qphase.load(), QuotingPhase::NORMAL);
}

TEST_F(W2SRuntimeLifecycle, RejectCompanionSkipsArbOnLegCancelledDifferential)
{
    MockUftCtx ctx;
    const std::string sid = makeUniqueTestId("w2s_legc");
    UftFutuMmStrategy s(sid.c_str());
    FutuMmLifecycleTestAccess::setupMinimalRig(s, &ctx, /*create_coordinator=*/false);
    FutuMmLifecycleTestAccess::setBacktest(s, true);
    FutuMmLifecycleTestAccess::setAsyncArb(s, std::make_unique<AsyncArbitrageExecutor>());

    OrderRouter* router = FutuMmLifecycleTestAccess::router(s);
    AsyncArbitrageExecutor* arb = FutuMmLifecycleTestAccess::asyncArb(s);

    // 建立两笔独立 pair 的另一腿 router 在途单 (若 onLegCancelled 被调用会 cancelByPair 撤掉它们)
    OrderSubmitResult otherA = router->submitBuy(&ctx, kTestCode, 99.0, 1.0, Source::ARBITRAGE, 0);
    OrderSubmitResult otherB = router->submitBuy(&ctx, kTestCode, 99.0, 1.0, Source::ARBITRAGE, 0);
    ASSERT_FALSE(otherA.localids.empty());
    ASSERT_FALSE(otherB.localids.empty());
    const uint32_t other_a_lid = otherA.localids[0];
    const uint32_t other_b_lid = otherB.localids[0];
    router->registerPairOrder(other_a_lid, "pairA", true);
    router->registerPairOrder(other_b_lid, "pairB", true);

    // 腿单 localid (在 tracker 登记 arb 单用于观察清理)
    const uint32_t leg_a = 910001;
    const uint32_t leg_b = 910002;
    FutuMmLifecycleTestAccess::tracker(s)->trackArbOrder(leg_a, kTestCode, 100.0, 5.0, 100.0, 1000, true);
    FutuMmLifecycleTestAccess::tracker(s)->trackArbOrder(leg_b, kTestCode, 100.0, 5.0, 100.0, 1000, true);
    arb->tagOrderPair(leg_a, "pairA");
    arb->tagOrderPair(leg_b, "pairB");

    ctx.cancel_ids.clear();

    // 非拒单伴生的普通 arb 腿撤成 -> 应触发 onLegCancelled -> 撤掉 pairB 的 other_b_lid (正向对照)
    FutuRuntimeOps::onOrderEvent(s, &ctx, leg_b, kTestCode, true, 0, 5.0, 5.0, 100.0, true);
    EXPECT_TRUE(ctx.hasCancel(other_b_lid)) << "正向对照: 非拒单伴生 arb 腿撤成应触发 onLegCancelled 撤同 pair 其它腿";
    EXPECT_FALSE(ctx.hasCancel(other_a_lid));

    ctx.cancel_ids.clear();
    // 把 leg_a 放入拒单 FIFO 伴生集合, 并同样挂上 pair tag -> 拒单伴生伪撤必须跳过 onLegCancelled
    FutuMmLifecycleTestAccess::addRejectedId(s, leg_a);
    FutuRuntimeOps::onOrderEvent(s, &ctx, leg_a, kTestCode, true, 0, 5.0, 5.0, 100.0, true);
    EXPECT_FALSE(ctx.hasCancel(other_a_lid)) << "拒单伴生伪撤绝不能重复触发 onLegCancelled 撤其它腿";
    EXPECT_FALSE(FutuMmLifecycleTestAccess::hasRejectedId(s, leg_a));
    std::string pair_out;
    EXPECT_FALSE(arb->consumePairTag(leg_a, pair_out)) << "pair tag 仍应幂等清掉不泄漏";
    EXPECT_FALSE(router->isOrderFromSource(leg_a, Source::CLOSEOUT));
}

TEST_F(W2SRuntimeLifecycle, FirstMmOrderAckRecordsOrderToAckOnceAndClearsErrorCount)
{
    MockUftCtx ctx;
    const std::string sid = makeUniqueTestId("w2s_ack");
    UftFutuMmStrategy s(sid.c_str());
    FutuMmLifecycleTestAccess::setupMinimalRig(s, &ctx, /*create_coordinator=*/false);
    FutuMmLifecycleTestAccess::setBacktest(s, false);

    PerformanceMonitor* pm = FutuMmLifecycleTestAccess::perf(s);
    UnifiedOrderTracker* tr = FutuMmLifecycleTestAccess::tracker(s);
    const uint32_t lid = 920001;
    tr->trackMMOrder(lid, 0, kTestCode, 100.0, 5.0, 100.0, 12345, true);
    FutuMmLifecycleTestAccess::setOrderErrorCount(s, 7);

    // 首个正常 on_order (非拒伴生, isCanceled=false) -> 记一次 ORDER_TO_ACK 并清零错误计数
    FutuRuntimeOps::onOrderEvent(s, &ctx, lid, kTestCode, true, 0, 5.0, 5.0, 100.0, false);
    EXPECT_EQ(pm->getLatencyStats(LatencyType::ORDER_TO_ACK).count, 1u);
    EXPECT_GT(pm->getLatencyStats(LatencyType::ORDER_TO_ACK).min_ns, 0.0);
    EXPECT_LT(pm->getLatencyStats(LatencyType::ORDER_TO_ACK).max_ns, 10.0 * 1e9);
    EXPECT_EQ(FutuMmLifecycleTestAccess::orderErrorCount(s), 0u) << "正常 MM 回报应清零 _order_error_count";

    // 同 localid 再次回报不重复记 ORDER_TO_ACK
    FutuRuntimeOps::onOrderEvent(s, &ctx, lid, kTestCode, true, 0, 5.0, 4.0, 100.0, false);
    EXPECT_EQ(pm->getLatencyStats(LatencyType::ORDER_TO_ACK).count, 1u);
}

TEST_F(W2SRuntimeLifecycle, AckDedupAcrossBacktestEntrustTrueAndOnOrderAndCancelToAckSteady)
{
    MockUftCtx ctx;
    const std::string sid = makeUniqueTestId("w2s_ack2");
    UftFutuMmStrategy s(sid.c_str());
    FutuMmLifecycleTestAccess::setupMinimalRig(s, &ctx, /*create_coordinator=*/false);
    FutuMmLifecycleTestAccess::setBacktest(s, true);

    PerformanceMonitor* pm = FutuMmLifecycleTestAccess::perf(s);
    UnifiedOrderTracker* tr = FutuMmLifecycleTestAccess::tracker(s);
    const uint32_t lid1 = 921001;
    tr->trackMMOrder(lid1, 0, kTestCode, 100.0, 5.0, 100.0, 1000, true);

    // 回测 mocker 若既发 on_entrust(true) 又发 on_order -> 每单只记一次 ORDER_TO_ACK
    s.on_entrust(lid1, true, "");
    FutuRuntimeOps::onOrderEvent(s, &ctx, lid1, kTestCode, true, 0, 5.0, 5.0, 100.0, false);
    EXPECT_EQ(pm->getLatencyStats(LatencyType::ORDER_TO_ACK).count, 1u);

    // CANCEL_TO_ACK 用单调 cancel_steady_ns: markPendingCancel 后真撤终态记一次; FAK 自动撤 (cancel_steady_ns=0) 不记
    RateLimits rl = FutuMmLifecycleTestAccess::rm(s)->getRateLimits();
    rl.max_cancels_per_sec = 1;
    FutuMmLifecycleTestAccess::rm(s)->setRateLimits(rl);
    FutuMmLifecycleTestAccess::rm(s)->setCurrentTime(100000);

    const uint32_t lid_c = 922001;
    tr->trackMMOrder(lid_c, 0, kTestCode, 100.0, 5.0, 100.0, 1000, true);
    tr->markPendingCancel(lid_c, CancelReason::MANUAL);
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    FutuRuntimeOps::onOrderEvent(s, &ctx, lid_c, kTestCode, true, 0, 5.0, 0.0, 100.0, true);
    EXPECT_EQ(pm->getLatencyStats(LatencyType::CANCEL_TO_ACK).count, 1u);
    EXPECT_GT(pm->getLatencyStats(LatencyType::CANCEL_TO_ACK).min_ns, 0.0);
    EXPECT_LT(pm->getLatencyStats(LatencyType::CANCEL_TO_ACK).max_ns, 60.0 * 1e9);
    EXPECT_TRUE(FutuMmLifecycleTestAccess::rm(s)->checkRateLimits()) << "收到 isCanceled 回报绝不调 recordCancel";

    // 非本方发撤的 isCanceled (无 cancel_steady_ns) 不记 CANCEL_TO_ACK
    const uint32_t lid_fak = 922002;
    tr->trackMMOrder(lid_fak, 0, kTestCode, 100.0, 5.0, 100.0, 1000, true);
    FutuRuntimeOps::onOrderEvent(s, &ctx, lid_fak, kTestCode, true, 0, 5.0, 0.0, 100.0, true);
    EXPECT_EQ(pm->getLatencyStats(LatencyType::CANCEL_TO_ACK).count, 1u);
}

TEST_F(W2SRuntimeLifecycle, QuoteToFillUsesMonotonicPlaceSteadyNs)
{
    MockUftCtx ctx;
    ctx.local_pos = 5.0; // 买 5 手后引擎本地净仓 = 5
    const std::string sid = makeUniqueTestId("w2s_q2f");
    UftFutuMmStrategy s(sid.c_str());
    FutuMmLifecycleTestAccess::setupMinimalRig(s, &ctx, /*create_coordinator=*/false);
    FutuMmLifecycleTestAccess::setBacktest(s, true);

    PerformanceMonitor* pm = FutuMmLifecycleTestAccess::perf(s);
    UnifiedOrderTracker* tr = FutuMmLifecycleTestAccess::tracker(s);
    const uint32_t lid = 923001;
    tr->trackMMOrder(lid, 0, kTestCode, 100.0, 5.0, 100.0, 1, true);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));

    FutuRuntimeOps::processTradeFill(s, &ctx, lid, kTestCode, true, /*offset=*/0, /*vol=*/5.0, /*price=*/100.0);
    EXPECT_EQ(pm->getLatencyStats(LatencyType::QUOTE_TO_FILL).count, 1u);
    EXPECT_GT(pm->getLatencyStats(LatencyType::QUOTE_TO_FILL).min_ns, 0.0);
    EXPECT_LT(pm->getLatencyStats(LatencyType::QUOTE_TO_FILL).max_ns, 300.0 * 1e9);
}

TEST_F(W2SRuntimeLifecycle, CancelRejectLocksAndDelegatesToCoordinatorOnly)
{
    using BaseFn = decltype(&UftStrategy::on_cancel_reject);
    // 基类成员函数指针可直接以派生类对象调用 (覆写签名完全匹配基类虚槽)
    static_assert(std::is_invocable<BaseFn, UftFutuMmStrategy*, uint32_t, decltype(std::declval<wtp::WTSCancelRejectType>())>::value,
                  "on_cancel_reject signature must match base virtual slot");
    (void)sizeof(BaseFn);

    MockUftCtx ctx;
    const std::string sid = makeUniqueTestId("w2s_crej");
    UftFutuMmStrategy s(sid.c_str());
    FutuMmLifecycleTestAccess::setupMinimalRig(s, &ctx, /*create_coordinator=*/true);

    // 直接调用 (不预持锁) -> 函数内部自行获取 _cb_mtx, 不崩、不改错误计数、不记撤单
    RateLimits rl = FutuMmLifecycleTestAccess::rm(s)->getRateLimits();
    rl.max_cancels_per_sec = 1;
    FutuMmLifecycleTestAccess::rm(s)->setRateLimits(rl);
    FutuMmLifecycleTestAccess::rm(s)->setCurrentTime(100000);

    // P0 补强: 接入真实 coordinator wireDeps 并种入同一 localid 同时存在于 Tracker 与 Router 的 pending_cancel 单,
    // 验证 on_cancel_reject 确实委托 handleCancelReject 生效 (若改成空函数体, 下面清闩锁/重撤/限速计数断言全部失败)。
    UnifiedOrderTracker* tr = FutuMmLifecycleTestAccess::tracker(s);
    OrderRouter* rt = FutuMmLifecycleTestAccess::router(s);
    {
        ApplicationDeps deps;
        deps.portfolio = FutuMmLifecycleTestAccess::pf(s);
        deps.order_tracker = tr;
        deps.risk_monitor = FutuMmLifecycleTestAccess::rm(s);
        deps.order_router = rt;
        deps.router = rt;
        deps.trading_state = &FutuMmLifecycleTestAccess::ts(s);
        deps.anchor_code = &FutuMmLifecycleTestAccess::config(s).anchor_code;
        FutuMmLifecycleTestAccess::coord(s)->wireDeps(deps);
        // onCloseoutTimer 入口无条件缓存 _last_uft_ctx (不依赖 requote 间隔/报价门配置), 供 REJECTED_LIVE 立即重撤使用
        FutuMmLifecycleTestAccess::coord(s)->onCloseoutTimer(&ctx, 1000);
    }

    auto res_r = rt->submitBuy(&ctx, kTestCode, 100.0, 2.0, Source::ARBITRAGE);
    ASSERT_EQ(res_r.localids.size(), 1u);
    const uint32_t lid = res_r.localids[0];
    tr->trackMMOrder(lid, 0, kTestCode, 100.0, 2.0, 100.0, 1000, true);
    ASSERT_TRUE(tr->tryMarkPendingCancel(lid, CancelReason::TIMEOUT, 1000));
    rt->cancelOrder(&ctx, lid); // Router 侧同 localid 也标记 pending_cancel

    UnifiedOrderInfo oi_before;
    ASSERT_TRUE(tr->getOrderInfoCopy(lid, oi_before));
    ASSERT_TRUE(oi_before.isPendingCancel());
    ctx.cancel_ids.clear();

    s.on_cancel_reject(lid, WCRT_REJECTED_LIVE);
    UnifiedOrderInfo oi_after;
    ASSERT_TRUE(tr->getOrderInfoCopy(lid, oi_after));
    EXPECT_FALSE(oi_after.isPendingCancel()) << "委托 handleCancelReject 必须真实清掉 tracker pending_cancel";
    EXPECT_EQ(std::count(ctx.cancel_ids.begin(), ctx.cancel_ids.end(), lid), 1)
        << "REJECTED_LIVE 必须立即对该 localid 恰好重撤一次";

    bool found_in_router = false;
    bool router_pending_cleared = false;
    for (const auto& ao : rt->getAllOrdersBySourceIncludingPending(Source::ARBITRAGE)) {
        if (ao.localid == lid) {
            found_in_router = true;
            router_pending_cleared = !ao.pending_cancel;
        }
    }
    EXPECT_TRUE(found_in_router);
    EXPECT_TRUE(router_pending_cleared) << "委托 handleCancelReject 必须同步复位同一 localid 的 Router pending_cancel";

    EXPECT_EQ(FutuMmLifecycleTestAccess::orderErrorCount(s), 0u) << "撤拒委托处理不增加报单错误计数";
    EXPECT_FALSE(FutuMmLifecycleTestAccess::rm(s)->checkRateLimits())
        << "handleCancelReject 立即重撤 1 次已计入 RM 撤单请求速率 (limit=1 达阈)";

    // 已持 _cb_mtx 递归进入也不死锁
    {
        auto lk = FutuMmLifecycleTestAccess::lockCb(s);
        s.on_cancel_reject(12346, WCRT_ALREADY_TERMINAL);
        s.on_cancel_reject(12347, WCRT_UNKNOWN);
    }

    // 经基类指针 vtable 分发同样进入覆写实现
    UftStrategy* ub = &s;
    ub->on_cancel_reject(12349, WCRT_REJECTED_LIVE);
    EXPECT_EQ(FutuMmLifecycleTestAccess::orderErrorCount(s), 0u);

    // _shutting_down 早退 (种入新 pending 单验证确实未被处理而保留 pending, 不是只看不变的计数)
    const uint32_t lid_sd = 70002;
    tr->trackMMOrder(lid_sd, 0, kTestCode, 101.0, 3.0, 101.0, 1000, false);
    ASSERT_TRUE(tr->tryMarkPendingCancel(lid_sd, CancelReason::TIMEOUT, 1000));
    FutuMmLifecycleTestAccess::setShuttingDown(s, true);
    ctx.cancel_ids.clear();
    s.on_cancel_reject(lid_sd, WCRT_REJECTED_LIVE);
    UnifiedOrderInfo oi_sd;
    ASSERT_TRUE(tr->getOrderInfoCopy(lid_sd, oi_sd));
    EXPECT_TRUE(oi_sd.isPendingCancel()) << "_shutting_down=true 时回调必须早退不处理撤拒";
    EXPECT_TRUE(ctx.cancel_ids.empty()) << "_shutting_down=true 时绝不可发出即时重撤 stra_cancel";
    EXPECT_EQ(FutuMmLifecycleTestAccess::orderErrorCount(s), 0u);
}

//==========================================================================
// 3. CORE-07 通道 zombie / ChannelLost timer 兜底 drain
//==========================================================================

TEST_F(W2SRuntimeLifecycle, OnChannelReadyCancelFalseKeepsSlotsAndTrueRecordsRequest)
{
    MockUftCtx ctx;
    ctx.local_pos = 0.0;
    const std::string sid = makeUniqueTestId("w2s_zomb");
    UftFutuMmStrategy s(sid.c_str());
    FutuMmLifecycleTestAccess::setupMinimalRig(s, &ctx, /*create_coordinator=*/true);
    FutuMmLifecycleTestAccess::setBacktest(s, true); // 回测不触发非回测补挂

    RateLimits rl = FutuMmLifecycleTestAccess::rm(s)->getRateLimits();
    // P0 新口径: stra_cancel 请求无论同步 true/false 均计撤单请求速率。设 limit=2 做两步法严格验证:
    // 第 1 次 false 后 count=1 (<2 未超限, 若 false 未计数则第 2 次后 count=1 也不会超限); 第 2 次后 count>=2 触发超限。
    rl.max_cancels_per_sec = 2;
    FutuMmLifecycleTestAccess::rm(s)->setRateLimits(rl);
    FutuMmLifecycleTestAccess::rm(s)->setCurrentTime(100000);

    // 放入一个 MM 单进 quoter 槽与 tracker
    FutuQuoter* q = FutuMmLifecycleTestAccess::quoter(s, kTestCode);
    FutuQuoter::QuoteRequest req{};
    req.mid = 100.0; req.l0_bid_price = 99.0; req.l0_ask_price = 101.0;
    req.best_bid = 99.0; req.best_ask = 101.0; req.upper_limit = 200.0; req.lower_limit = 50.0; req.now = 1000;
    ASSERT_GT(q->refreshQuotes(&ctx, req), 0u);
    const uint32_t lid = ctx.last_placed_buy_ids[0];

    // 标记 tracker 该单为 IS_ZOMBIE (并处于 pending cancel)
    FutuMmLifecycleTestAccess::tracker(s)->markPendingCancel(lid, CancelReason::TIMEOUT);
    UnifiedOrderInfo* oi_mut = FutuMmLifecycleTestAccess::tracker(s)->getOrderByOrderId(lid);
    ASSERT_NE(oi_mut, nullptr);
    oi_mut->setZombie();

    // 1) mock stra_cancel 同步返回 false -> 不强清 quoter 槽、不 untrack tracker、记重撤表;
    //    P0 请求速率口径: 本次撤单尝试已计入滑窗 (count=1 < limit=2 故 checkRateLimits 仍 true)
    ctx.cancel_ret = false;
    ctx.cancel_ids.clear();
    s.on_channel_ready(&ctx);
    EXPECT_TRUE(ctx.hasCancel(lid)) << "onChannelReady 应对 zombie id 补发 stra_cancel";
    EXPECT_TRUE(q->isMyOrder(lid)) << "stra_cancel 返回 false 时绝不能强清 quoter 槽位";
    EXPECT_NE(FutuMmLifecycleTestAccess::tracker(s)->getOrderByOrderId(lid), nullptr)
        << "不得先 untrack tracker 活单造成无人管孤儿单";
    EXPECT_GE(FutuMmLifecycleTestAccess::resweepCount(s), 1u);
    EXPECT_TRUE(FutuMmLifecycleTestAccess::rm(s)->checkRateLimits())
        << "第 1 次撤单尝试计入窗口后 count=1 仍小于 limit=2";

    // 2) 第二次 channel ready (或重撤), mock stra_cancel 返回 true -> 标记撤单已发出、记 recordCancelRequest,
    //    但仍保留槽位等真实撤成终态 (不伪造 quoter->onOrder(true))
    ctx.cancel_ret = true;
    ctx.cancel_ids.clear();
    s.on_channel_ready(&ctx);
    EXPECT_TRUE(ctx.hasCancel(lid));
    EXPECT_FALSE(FutuMmLifecycleTestAccess::rm(s)->checkRateLimits())
        << "第 2 次撤单尝试后窗口累计 count>=2 达 limit=2 (同时证明第 1 次同步 false 已被计入请求速率)";
    EXPECT_TRUE(q->isMyOrder(lid)) << "即使 stra_cancel 同步 true 也应等真实终态回调清槽, 不伪造 onOrder(true)";

    // 3) 真实撤成终态回调到达 -> 槽位与 tracker 正常清理
    s.on_order(&ctx, lid, kTestCode, true, 0, 5.0, 0.0, 99.0, true);
    EXPECT_FALSE(q->isMyOrder(lid)) << "真实撤成终态必须清掉槽位 (闭环无泄漏)";
    UnifiedOrderInfo oi_after;
    EXPECT_FALSE(FutuMmLifecycleTestAccess::tracker(s)->getOrderInfoCopy(lid, oi_after));
}

TEST_F(W2SRuntimeLifecycle, ChannelLostQueuedDuringBusyDrainByTimerFallbackLockDomain)
{
    MockUftCtx ctx;
    const std::string sid = makeUniqueTestId("w2s_clost");
    UftFutuMmStrategy s(sid.c_str());
    FutuMmLifecycleTestAccess::setupMinimalRig(s, &ctx, /*create_coordinator=*/false);
    FutuMmLifecycleTestAccess::setBacktest(s, true);
    FutuMmLifecycleTestAccess::setChannelReady(s, true);

    // 先让 quoter 挂上一笔 MM 单供 ChannelLost cancelAll 撤
    FutuQuoter* q = FutuMmLifecycleTestAccess::quoter(s, kTestCode);
    FutuQuoter::QuoteRequest req{};
    req.mid = 100.0; req.l0_bid_price = 99.0; req.l0_ask_price = 101.0;
    req.best_bid = 99.0; req.best_ask = 101.0; req.upper_limit = 200.0; req.lower_limit = 50.0; req.now = 1000;
    ASSERT_GT(q->refreshQuotes(&ctx, req), 0u);
    const uint32_t mm_lid = ctx.last_placed_buy_ids[0];

    // 模拟 Td 检查点正占住 _cmd_executing 单飞标志 (例如某 Td 回调正在执行长序列)
    FutuMmLifecycleTestAccess::setCmdExecuting(s, 1);
    s.on_channel_lost(&ctx); // post 入队 + drain 因 _cmd_executing!=0 立即返回
    EXPECT_EQ(FutuMmLifecycleTestAccess::pendingCmdCount(s), 1u);
    EXPECT_TRUE(FutuMmLifecycleTestAccess::channelReady(s)) << "被 _cmd_executing 占用时命令尚未执行";

    // Td 释放 _cmd_executing, 此后再无新 Td 回调、无新 on_channel_lost —— 仅触发 timer 兜底逻辑
    FutuMmLifecycleTestAccess::setCmdExecuting(s, 0);
    EXPECT_EQ(ctx.cancel_ids.size(), 0u);

    // closeoutTimerLoop 在 try_lock(_cb_mtx) 成功后调用 drainPendingCommands(ctx, false) 的等价动作:
    {
        auto lk = FutuMmLifecycleTestAccess::lockCb(s);
        FutuMmLifecycleTestAccess::drainCmd(s, &ctx, /*session_domain=*/false);
    }

    EXPECT_FALSE(FutuMmLifecycleTestAccess::channelReady(s)) << "timer 兜底 drain 必须执行 ChannelLost 将 _channel_ready 置 false";
    EXPECT_EQ(FutuMmLifecycleTestAccess::ts(s).qphase.load(), QuotingPhase::RISK_HALTED);
    EXPECT_TRUE(FutuMmLifecycleTestAccess::rm(s)->isTradingHalted()) << "ChannelLost 必须 halt 风控";
    EXPECT_TRUE(ctx.hasCancel(mm_lid)) << "ChannelLost 必须发出 MM 撤单请求";
    EXPECT_EQ(FutuMmLifecycleTestAccess::pendingCmdCount(s), 0u);
    EXPECT_FALSE(FutuMmLifecycleTestAccess::cmdHasPending(s));
}

//==========================================================================
// 4. 生命周期 / 析构 / 静态 owner 表 / B4-11 onSessionEnd 可恢复暂停
//==========================================================================

TEST_F(W2SRuntimeLifecycle, StaticOwnerTableExactPerInstanceCleanupAcrossRounds)
{
    MockUftCtx ctx;
    const std::string yaml = makeValidBaseConfigYaml("SHFE.ag2702");
    wtp::WTSVariant* cfg = parseYamlText(yaml);
    ASSERT_NE(cfg, nullptr);

    // 实例 A 持有合约
    {
        UftFutuMmStrategy a(makeUniqueTestId("w2s_ownA").c_str());
        ASSERT_TRUE(a.init(cfg));
        // 实例 B 不同 id 同合约 -> DUPLICATE 拒绝且 _init_failed=true
        {
            UftFutuMmStrategy b(makeUniqueTestId("w2s_ownB").c_str());
            EXPECT_FALSE(b.init(cfg));
            EXPECT_TRUE(FutuMmLifecycleTestAccess::initFailed(b));
            // B 失败后 on_init fail-closed 自救 (不订阅、不启动 timer)
            b.on_init(&ctx);
            EXPECT_TRUE(FutuMmLifecycleTestAccess::startupAborted(b));
            EXPECT_FALSE(FutuMmLifecycleTestAccess::timerJoinable(b));
            EXPECT_EQ(ctx.sub_ticks_count, 0);
            // B 析构后不应误删 A 的 owner 条目
        }
        // 验证 A 的 owner 条目仍在: 第三个不同 id 实例仍被拒绝
        {
            UftFutuMmStrategy c(makeUniqueTestId("w2s_ownC").c_str());
            EXPECT_FALSE(c.init(cfg)) << "B 的失败清理绝不能误删仍存活的 A 的 owner 登记";
        }
    }
    // A 已析构 -> 其 owner 条目已精确移除, 同合约不同 id 连续 3 轮创建-初始化-销毁不再误报 DUPLICATE
    for (int round = 0; round < 3; ++round) {
        UftFutuMmStrategy d(makeUniqueTestId("w2s_ownD").c_str());
        EXPECT_TRUE(d.init(cfg)) << "第 " << round << " 轮同合约新实例不应因静态表残留误报 DUPLICATE";
    }

    cfg->release();
}

TEST_F(W2SRuntimeLifecycle, OnInitInitFailedSelfRescueAndHalfAssemblyFailClosed)
{
    MockUftCtx ctx;
    // 1) init 因非法合约码失败后, 即使框架继续调 on_init 也立即 fail-closed 中止
    {
        wtp::WTSVariant* cfg = parseYamlText(makeValidBaseConfigYaml("bare_code_2702", "", "    maxPosition: 50\n"));
        ASSERT_NE(cfg, nullptr);
        UftFutuMmStrategy s(makeUniqueTestId("w2s_ifail").c_str());
        EXPECT_FALSE(s.init(cfg));
        EXPECT_TRUE(FutuMmLifecycleTestAccess::initFailed(s));
        s.on_init(&ctx);
        EXPECT_TRUE(FutuMmLifecycleTestAccess::startupAborted(s));
        EXPECT_FALSE(FutuMmLifecycleTestAccess::timerJoinable(s));
        EXPECT_EQ(ctx.sub_ticks_count, 0);
        EXPECT_FALSE(s.testCanQuote());
        TickHolder th(kTestCode);
        s.on_tick(&ctx, kTestCode, th.get());
        EXPECT_EQ(ctx.totalOrderApiCalls(), 0);
        cfg->release();
    }

    // 2) 关键组件半装配缺失 (未装配 coordinator/router 且非 _init_failed) 且 _startup_aborted 时 on_tick 早退
    {
        UftFutuMmStrategy s2(makeUniqueTestId("w2s_half").c_str());
        FutuMmLifecycleTestAccess::setStartupAborted(s2, true);
        FutuMmLifecycleTestAccess::setMainCtx(s2, &ctx); // 直接通过公开回调入口检查早退
        TickHolder th(kTestCode);
        s2.on_tick(&ctx, kTestCode, th.get());
        s2.on_trade(&ctx, 123, kTestCode, true, 0, 1.0, 100.0);
        EXPECT_EQ(ctx.totalOrderApiCalls(), 0);
    }
}

TEST_F(W2SRuntimeLifecycle, OnInitBacktestHostRttiForcesBacktestNoTimerIsolatedHotDir)
{
    TempTestDir tmp;
    MockUftCtx ctx;
    const std::string coord_path = writeTextFile(tmp.join("coord_ok.yaml"),
        "coordinator:\n"
        "  useMarketMaking: true\n"
        "  useSpreadArbitrage: false\n"
        "  useAsyncArbThread: false\n"
        "  use_signal_aggregator: true\n");

    // yaml 故意漏配/错配 isBacktest: false (模拟回测配置忘改), mock ctx 非 UftStraContext -> 必须纠正为 true
    std::string yml = makeValidBaseConfigYaml(kTestCode);
    yml = "anchorCode: " + std::string(kTestCode) + "\nisBacktest: false\n" +
          "coordinatorConfig: \"" + coord_path + "\"\n" +
          "hotparam:\n  stateDir: \"" + tmp.join("live_param_store") + "\"\n" +
          yml.substr(yml.find("quoting:\n"));
    wtp::WTSVariant* cfg = parseYamlText(yml);
    ASSERT_NE(cfg, nullptr);

    const std::string sid = makeUniqueTestId("w2s_bthost");
    {
        UftFutuMmStrategy s(sid.c_str());
        ASSERT_TRUE(s.init(cfg));
        EXPECT_FALSE(FutuMmLifecycleTestAccess::isBacktest(s)); // yaml 写的是 false
        s.on_init(&ctx);

        EXPECT_TRUE(FutuMmLifecycleTestAccess::isBacktest(s)) << "非 UftStraContext 宿主必须强制 _is_backtest=true";
        EXPECT_TRUE(FutuMmLifecycleTestAccess::config(s).is_backtest);
        EXPECT_FALSE(FutuMmLifecycleTestAccess::timerJoinable(s)) << "回测宿主绝不启动墙钟 closeout timer 线程";
        EXPECT_FALSE(FutuMmLifecycleTestAccess::startupAborted(s)) << "正常装配不应中止启动 (startup_aborted)";

        const std::string sd = FutuMmLifecycleTestAccess::config(s).hotparam.stateDir;
        ASSERT_GE(sd.size(), 3u);
        EXPECT_EQ(sd.substr(sd.size() - 3), "_bt") << "回测热参 stateDir 必须指向 _bt 隔离目录";
        EXPECT_EQ(sd, tmp.join("live_param_store") + "_bt");
        const std::string live_snap = tmp.join("live_param_store") + "/hotparam_state_" + sid + ".json";
        EXPECT_FALSE(std::filesystem::exists(live_snap)) << "回测绝不写实盘热参快照文件";

        // 回测 __channel_ready 默认 false (mock on_channel_ready 未触发) 时 on_tick 安全早退且 bucket1 计数 +1
        PerformanceMonitor* pm = FutuMmLifecycleTestAccess::perf(s);
        uint64_t early_before = pm ? pm->getEarlyExitCount(1) : 0;
        TickHolder th(kTestCode);
        s.on_tick(&ctx, kTestCode, th.get());
        EXPECT_EQ(ctx.totalOrderApiCalls(), 0);
        if (pm)
            EXPECT_EQ(pm->getEarlyExitCount(1), early_before + 1);
        // pm 为 nullptr 时 (usePerformanceMonitor 默认 false) 也不崩
    } // 析构安全退出 (timer 未启动, joinable=false, 桥未启动)
    cfg->release();

    // RTTI 辅助函数对 mock 与 nullptr 都判非实盘宿主
    EXPECT_FALSE(futu::isLiveEngineContext(&ctx));
    EXPECT_FALSE(futu::isLiveEngineContext(nullptr));

    // wallHhmmNow 等价于 localtime_r HHMM (且与 getCurMin()/100 值等价)
    std::time_t now_sec = std::time(nullptr);
    std::tm tmv{};
    ASSERT_NE(localtime_r(&now_sec, &tmv), nullptr);
    EXPECT_EQ(futu::wallHhmmNow(), static_cast<uint32_t>(tmv.tm_hour * 100 + tmv.tm_min));
}

TEST_F(W2SRuntimeLifecycle, SessionBeginBacktestAndLiveRestorePendingAndChannelSyncClearsStale)
{
    // A. 回测 onSessionBegin 不置 pos_restore_pending: seed preclose 后 hasInvalidCloseBasis 立即 false
    {
        MockUftCtx ctx;
        UftFutuMmStrategy s(makeUniqueTestId("w2s_sb_bt").c_str());
        FutuMmLifecycleTestAccess::setupMinimalRig(s, &ctx, false);
        FutuMmLifecycleTestAccess::setBacktest(s, true);
        FutuMmLifecycleTestAccess::pf(s)->onPositionUpdate(kTestCode, 4.0);
        FutuRuntimeOps::onSessionBegin(s, &ctx, 20261223u);
        FutuMmLifecycleTestAccess::pf(s)->seedDayAnchor(kTestCode, 100.0);
        EXPECT_FALSE(FutuMmLifecycleTestAccess::pf(s)->hasInvalidCloseBasis())
            << "回测 session begin 后不得把 _pos_restore_pending 永久卡 true";
    }

    // B. 实盘口径 onSessionBegin 置 restore pending; 直到 onChannelReady 完整同步后才恢复锚有效并清 shadow_stale
    {
        MockUftCtx ctx;
        ctx.local_pos = 3.0;
        UftFutuMmStrategy s(makeUniqueTestId("w2s_sb_live").c_str());
        FutuMmLifecycleTestAccess::setupMinimalRig(s, &ctx, true);
        FutuMmLifecycleTestAccess::setBacktest(s, false);

        FutuRuntimeOps::onSessionBegin(s, &ctx, 20261223u);
        FutuMmLifecycleTestAccess::pf(s)->seedDayAnchor(kTestCode, 100.0);
        EXPECT_TRUE(FutuMmLifecycleTestAccess::pf(s)->hasInvalidCloseBasis())
            << "实盘恢复窗口未同步前 (session begin 置 pending) 日亏锚应不可用";

        FutuMmLifecycleTestAccess::pf(s)->markShadowStale(kTestCode);
        EXPECT_TRUE(FutuMmLifecycleTestAccess::pf(s)->hasStaleCostBasis());

        FutuRuntimeOps::onChannelReady(s, &ctx);
        EXPECT_FALSE(FutuMmLifecycleTestAccess::pf(s)->hasInvalidCloseBasis())
            << "onChannelReady 完整同步+重锚后 pending 必须解除, pos_bod 锚有效";
        EXPECT_FALSE(FutuMmLifecycleTestAccess::pf(s)->hasStaleCostBasis())
            << "完整持仓重同步核对一致后必须 resolveShadowStale";

        // pos_bod 已重锚为 3 (不是 0) —— 通过快照验证
        ContractState cs{};
        ASSERT_TRUE(FutuMmLifecycleTestAccess::pf(s)->getContractSnapshot(kTestCode, cs));
        EXPECT_DOUBLE_EQ(cs.pos_bod, 3.0);
        EXPECT_DOUBLE_EQ(cs.position, 3.0);
    }
}

TEST_F(W2SRuntimeLifecycle, ProcessTradeFillDoesNotClearShadowStaleOptimistically)
{
    MockUftCtx ctx;
    ctx.local_pos = 5.0;
    UftFutuMmStrategy s(makeUniqueTestId("w2s_sstale").c_str());
    FutuMmLifecycleTestAccess::setupMinimalRig(s, &ctx, false);
    FutuMmLifecycleTestAccess::setBacktest(s, true);

    FutuMmLifecycleTestAccess::pf(s)->markShadowStale(kTestCode);
    ASSERT_TRUE(FutuMmLifecycleTestAccess::pf(s)->hasStaleCostBasis());
    // 一笔正常无漂移成交 (cs_before.position=0, expected_pre = local_net(5) - vol(5) = 0 -> net_drift=false)
    FutuRuntimeOps::processTradeFill(s, &ctx, 99001, kTestCode, true, 0, 5.0, 100.0);
    EXPECT_TRUE(FutuMmLifecycleTestAccess::pf(s)->hasStaleCostBasis())
        << "普通单笔无漂移成交不得乐观 clearShadowStale (只在完整重同步处清除)";
}

TEST_F(W2SRuntimeLifecycle, OnSessionEndNoJoinUnderCbLockAndArbRecoversOnNextSession)
{
    MockUftCtx ctx;
    UftFutuMmStrategy s(makeUniqueTestId("w2s_se").c_str());
    FutuMmLifecycleTestAccess::setupMinimalRig(s, &ctx, /*create_coordinator=*/false);
    FutuMmLifecycleTestAccess::setBacktest(s, true);

    auto arb = std::make_unique<AsyncArbitrageExecutor>();
    arb->start(); // 真实启动 arb 线程 (_arb_manager=nullptr, 线程只在 cv 上等待/空转, 不碰策略)
    ASSERT_TRUE(arb->isRunning());
    arb->setEnabled(true);
    FutuMmLifecycleTestAccess::setAsyncArb(s, std::move(arb));
    FutuMmLifecycleTestAccess::config(s).modules.use_async_arb_thread = true;

    {
        // 在 _cb_mtx 内调用 onSessionEnd: 旧代码 _async_arb->stop() 含 join 在此可能死锁且杀死线程;
        // 新代码只 setEnabled(false) 立即返回, 线程仍存活可复活。
        auto lk = FutuMmLifecycleTestAccess::lockCb(s);
        FutuRuntimeOps::onSessionEnd(s, &ctx, 20261223u);
        EXPECT_TRUE(FutuMmLifecycleTestAccess::asyncArb(s)->isRunning())
            << "onSessionEnd 绝不可 stop/join 杀死 arb 线程 (线程应继续存活以便后续 session 恢复)";
        EXPECT_FALSE(FutuMmLifecycleTestAccess::asyncArb(s)->isEnabled())
            << "onSessionEnd 在锁内只做可恢复 setEnabled(false)";
        EXPECT_FALSE(s.testCanQuote());

        // 同一锁内随后新 session begin: 无需重新 start 即可恢复 enabled 与报价相位
        FutuRuntimeOps::onSessionBegin(s, &ctx, 20261224u);
        EXPECT_TRUE(FutuMmLifecycleTestAccess::asyncArb(s)->isRunning());
        EXPECT_TRUE(FutuMmLifecycleTestAccess::asyncArb(s)->isEnabled())
            << "线程未被 join 死亡, 下一 session setEnabled(true) 正常复活 (修复 B4-11)";
        EXPECT_TRUE(s.testCanQuote());
    } // 释放 _cb_mtx 后由测试显式停 arb 线程 (不持锁 join), 析构再 stop 幂等安全
    FutuMmLifecycleTestAccess::asyncArb(s)->stop();
    EXPECT_FALSE(FutuMmLifecycleTestAccess::asyncArb(s)->isRunning());
}

TEST_F(W2SRuntimeLifecycle, ShuttingDownEarlyExitsCallbacksAndRecordsBucket0)
{
    MockUftCtx ctx;
    UftFutuMmStrategy s(makeUniqueTestId("w2s_sd").c_str());
    FutuMmLifecycleTestAccess::setupMinimalRig(s, &ctx, true);
    FutuMmLifecycleTestAccess::setBacktest(s, false);
    FutuMmLifecycleTestAccess::setChannelReady(s, true);

    PerformanceMonitor* pm = FutuMmLifecycleTestAccess::perf(s);
    const uint64_t e0_before = pm->getEarlyExitCount(0);

    FutuMmLifecycleTestAccess::setShuttingDown(s, true);
    TickHolder th(kTestCode);
    s.on_tick(&ctx, kTestCode, th.get());
    EXPECT_EQ(pm->getEarlyExitCount(0), e0_before + 1u) << "shutting_down 壳层早退记录桶 0";
    s.on_entrust(777, false, "shutdown reject");
    s.on_order(&ctx, 777, kTestCode, true, 0, 5.0, 0.0, 100.0, true);
    s.on_trade(&ctx, 777, kTestCode, true, 0, 1.0, 100.0);
    s.on_position(&ctx, kTestCode, true, 1.0, 1.0, 1.0, 1.0);
    s.on_session_begin(&ctx, 20261223u);
    s.on_session_end(&ctx, 20261223u);
    s.on_channel_ready(&ctx);
    s.on_channel_lost(&ctx);
    s.on_cancel_reject(777, WCRT_REJECTED_LIVE);
    s.on_params_updated();

    EXPECT_EQ(FutuMmLifecycleTestAccess::orderErrorCount(s), 0u);
    EXPECT_TRUE(FutuMmLifecycleTestAccess::channelReady(s)) << "停机态下回调全部早退不执行任何业务动作";
    EXPECT_EQ(ctx.totalOrderApiCalls(), 0);
    EXPECT_EQ(ctx.cancel_ids.size(), 0u);
}

//==========================================================================
// 5. 装配 fail-closed (use_signal_aggregator=false, model.type 非法) 与装配接线小项
//==========================================================================

TEST_F(W2SRuntimeLifecycle, UseSignalAggregatorFalseBothSpellingsRejectedFailClosed)
{
    for (const char* key : {"use_signal_aggregator", "useSignalAggregator"}) {
        TempTestDir tmp;
        MockUftCtx ctx;
        const std::string coord_path = writeTextFile(tmp.join("coord.yaml"),
            std::string("coordinator:\n"
                        "  useMarketMaking: true\n"
                        "  useSpreadArbitrage: false\n"
                        "  ") + key + ": false\n");

        const std::string code = (std::string("SHFE.") + (key[0] == 'u' ? "ag2702" : "ag2704"));
        std::string yml = "anchorCode: " + code + "\ncoordinatorConfig: \"" + coord_path + "\"\ncontracts:\n  - code: " + code +
                          "\n    maxPosition: 50\n    maxDelta: 30\n";
        wtp::WTSVariant* cfg = parseYamlText(yml);
        ASSERT_NE(cfg, nullptr);

        UftFutuMmStrategy s(makeUniqueTestId("w2s_usa").c_str());
        ASSERT_TRUE(s.init(cfg));
        s.on_init(&ctx);

        EXPECT_TRUE(FutuMmLifecycleTestAccess::startupAborted(s)) << key << "=false 必须触发 _startup_aborted";
        EXPECT_TRUE(FutuMmLifecycleTestAccess::rm(s)->isTradingHalted()) << "装配失败必须硬停风控";
        EXPECT_FALSE(s.testCanQuote());
        EXPECT_FALSE(FutuMmLifecycleTestAccess::timerJoinable(s));
        EXPECT_EQ(ctx.sub_ticks_count, 0) << "启动失败绝不能订阅行情开启报价链路";
        EXPECT_FALSE(FutuMmLifecycleTestAccess::hotMgr(s).isLiveMode());

        TickHolder th(code.c_str());
        s.on_tick(&ctx, code.c_str(), th.get());
        EXPECT_EQ(ctx.totalOrderApiCalls(), 0) << "半装配/中止态绝不发出任何委托";
        cfg->release();
    }
}

TEST_F(W2SRuntimeLifecycle, UnsupportedSignalModelTypeUnifiedFailClosedTail)
{
    TempTestDir tmp;
    MockUftCtx ctx;
    const std::string coord_path = writeTextFile(tmp.join("coord.yaml"),
        "coordinator:\n"
        "  useMarketMaking: true\n"
        "  useSpreadArbitrage: false\n"
        "  use_signal_aggregator: true\n"
        "  modules:\n"
        "    signalAggregator:\n"
        "      model:\n"
        "        type: totally_unknown_model_xyz\n");

    std::string yml = makeValidBaseConfigYaml(kTestCode) ;
    yml = "anchorCode: " + std::string(kTestCode) + "\ncoordinatorConfig: \"" + coord_path + "\"\n" + yml.substr(yml.find("contracts:\n"));
    wtp::WTSVariant* cfg = parseYamlText(yml);
    ASSERT_NE(cfg, nullptr);

    UftFutuMmStrategy s(makeUniqueTestId("w2s_mt").c_str());
    ASSERT_TRUE(s.init(cfg));
    s.on_init(&ctx);

    EXPECT_TRUE(FutuMmLifecycleTestAccess::startupAborted(s)) << "model.type 不支持必须 _startup_aborted=true (走统一尾部)";
    EXPECT_NE(FutuMmLifecycleTestAccess::coord(s), nullptr);
    EXPECT_NE(FutuMmLifecycleTestAccess::rm(s), nullptr);
    EXPECT_TRUE(FutuMmLifecycleTestAccess::rm(s)->isTradingHalted());
    EXPECT_FALSE(FutuMmLifecycleTestAccess::timerJoinable(s));
    EXPECT_EQ(ctx.sub_ticks_count, 0);

    TickHolder th(kTestCode);
    s.on_tick(&ctx, kTestCode, th.get());
    EXPECT_EQ(ctx.totalOrderApiCalls(), 0);
    cfg->release();
}

TEST_F(W2SRuntimeLifecycle, SpreadArbLoadFailDisablesArbAndLegCodesNormalized)
{
    TempTestDir tmp;
    MockUftCtx ctx;

    // 1) spread_arbitrage.yaml 不存在 -> loadConfig false -> arb_cfg.enabled=false (绝不默认开套利)
    {
        UftFutuMmStrategy s(makeUniqueTestId("w2s_arbf").c_str());
        FutuMmLifecycleTestAccess::config(s).anchor_code = kTestCode;
        FutuMmLifecycleTestAccess::config(s).spread_arbitrage_config = tmp.join("nonexistent_arb.yaml");
#ifdef WT_FUTU_AUTHORITY_CONFIG_DIR
        FutuMmLifecycleTestAccess::config(s).coordinator_config = std::string(WT_FUTU_AUTHORITY_CONFIG_DIR) + "coordinator.yaml";
#else
        FutuMmLifecycleTestAccess::config(s).coordinator_config = "src/WtFutuCore/config/coordinator.yaml";
#endif
        ContractInfo ci{};
        ci.code = kTestCode; ci.multiplier = 10.0; ci.tick_size = 1.0; ci.max_position = 50.0; ci.max_delta = 30.0;
        FutuMmLifecycleTestAccess::contracts(s) = {ci};
        FutuMmLifecycleTestAccess::setBacktest(s, true);
        FutuModuleAssembler::assemble(s, &ctx);
        ASSERT_NE(FutuMmLifecycleTestAccess::spreadArbMgr(s), nullptr);
        EXPECT_FALSE(FutuMmLifecycleTestAccess::spreadArbMgr(s)->getConfig().enabled)
            << "spread_arbitrage 加载失败兜底 enabled 必须为 false";
        EXPECT_FALSE(FutuMmLifecycleTestAccess::spreadArbMgr(s)->isEnabled());
        EXPECT_FALSE(FutuMmLifecycleTestAccess::startupAborted(s)) << "套利子系统失败仅关套利不杀做市主策略";
    }

    // 2) arb leg 三段码归一化 -> pair 存两段码; 裸码非法腿 -> 关闭套利 fail-closed
    const std::string arb_ok_yaml = tmp.join("arb_ok.yaml");
    writeTextFile(arb_ok_yaml,
        "spread_arbitrage:\n"
        "  enabled: true\n"
        "  maxPairs: 5\n"
        "  pairs:\n"
        "    - id: \"norm_pair1\"\n"
        "      leg1: \"SHFE.ag.ag2702\"\n"
        "      leg2: \"SHFE.ag.ag2706\"\n"
        "      ratio: 1.0\n");
    {
        UftFutuMmStrategy s(makeUniqueTestId("w2s_arbn").c_str());
        FutuMmLifecycleTestAccess::config(s).anchor_code = kTestCode;
        ContractInfo ci{};
        ci.code = kTestCode; ci.multiplier = 10.0; ci.tick_size = 1.0; ci.max_position = 50.0; ci.max_delta = 30.0;
        FutuMmLifecycleTestAccess::contracts(s) = {ci};
        FutuMmLifecycleTestAccess::config(s).coordinator_config =
#ifdef WT_FUTU_AUTHORITY_CONFIG_DIR
            std::string(WT_FUTU_AUTHORITY_CONFIG_DIR) + "coordinator.yaml";
#else
            "src/WtFutuCore/config/coordinator.yaml";
#endif
        FutuMmLifecycleTestAccess::config(s).spread_arbitrage_config = arb_ok_yaml;
        FutuMmLifecycleTestAccess::setBacktest(s, true);
        FutuModuleAssembler::assemble(s, &ctx);
        ASSERT_NE(FutuMmLifecycleTestAccess::spreadArbMgr(s), nullptr);
        auto st = FutuMmLifecycleTestAccess::spreadArbMgr(s)->getSpreadState("norm_pair1");
        EXPECT_EQ(st.leg1_code, "SHFE.ag2702") << "arb leg1 三段码必须归一化为两段码后存入";
        EXPECT_EQ(st.leg2_code, "SHFE.ag2706");
    }

    const std::string arb_bad_leg_yaml = tmp.join("arb_bad_leg.yaml");
    writeTextFile(arb_bad_leg_yaml,
        "spread_arbitrage:\n"
        "  enabled: true\n"
        "  pairs:\n"
        "    - id: \"bad_leg_pair\"\n"
        "      leg1: \"ag2702\"\n"
        "      leg2: \"SHFE.ag2706\"\n");
    {
        UftFutuMmStrategy s(makeUniqueTestId("w2s_arbb").c_str());
        FutuMmLifecycleTestAccess::config(s).anchor_code = kTestCode;
        ContractInfo ci{};
        ci.code = kTestCode; ci.multiplier = 10.0; ci.tick_size = 1.0; ci.max_position = 50.0; ci.max_delta = 30.0;
        FutuMmLifecycleTestAccess::contracts(s) = {ci};
        FutuMmLifecycleTestAccess::config(s).coordinator_config =
#ifdef WT_FUTU_AUTHORITY_CONFIG_DIR
            std::string(WT_FUTU_AUTHORITY_CONFIG_DIR) + "coordinator.yaml";
#else
            "src/WtFutuCore/config/coordinator.yaml";
#endif
        FutuMmLifecycleTestAccess::config(s).spread_arbitrage_config = arb_bad_leg_yaml;
        FutuMmLifecycleTestAccess::setBacktest(s, true);
        FutuModuleAssembler::assemble(s, &ctx);
        ASSERT_NE(FutuMmLifecycleTestAccess::spreadArbMgr(s), nullptr);
        EXPECT_FALSE(FutuMmLifecycleTestAccess::spreadArbMgr(s)->isEnabled()) << "非法裸码腿必须 fail-closed 关套利";
    }
}

TEST_F(W2SRuntimeLifecycle, AssemblerColdStartCloseoutTickSizesDayCloseAndPerfTag)
{
    TempTestDir tmp;
    MockUftCtx ctx;
    const std::string coord_path = writeTextFile(tmp.join("coord.yaml"),
        "coordinator:\n"
        "  useMarketMaking: true\n"
        "  useSpreadArbitrage: false\n"
        "  usePerformanceMonitor: true\n"
        "  use_signal_aggregator: true\n"
        "  coldStartConfidence: 0.25\n");

    // 构造 mock 品种 session: 夜盘 2100-2300 故意放在数组最后, 白盘最大收盘仍是 1500
    wtp::WTSSessionInfo* sess = wtp::WTSSessionInfo::create("w2s_ag_sess", "ag", 0);
    ASSERT_NE(sess, nullptr);
    sess->addTradingSection(900, 1015);
    sess->addTradingSection(1030, 1500);
    sess->addTradingSection(2100, 2300);
    wtp::WTSCommodityInfo* comm = wtp::WTSCommodityInfo::create("ag", "ag", "SHFE", "w2s_ag_sess", "w2s_tpl");
    ASSERT_NE(comm, nullptr);
    comm->setSessionInfo(sess);
    comm->setVolScale(15);
    comm->setPriceTick(1.0);
    ctx.comm_info = comm;

    std::string yml = "anchorCode: SHFE.ag2702\ncoordinatorConfig: \"" + coord_path + "\"\n"
        "quoting:\n  numLevels: 1\n  baseSpread: 2.0\n  baseQty: 5.0\n  scoutQty: 1.0\n  obligationMinQty: 5.0\n  obligationLevel: 0\n"
        "closeout:\n"
        "  maxBatchSize: 12\n"
        "  settleQuiesceMs: 150\n"
        "  maxSlipTicks: -3\n"
        "  inflightTimeoutMs: 4500\n"
        "contracts:\n"
        "  - code: SHFE.ag2702\n    multiplier: 15\n    tickSize: 1.0\n    maxPosition: 50\n    maxDelta: 30\n"
        "  - code: INE.ec.ec2702\n    multiplier: 100\n    tickSize: 0.5\n    maxPosition: 40\n    maxDelta: 20\n";
    wtp::WTSVariant* cfg = parseYamlText(yml);
    ASSERT_NE(cfg, nullptr);

    UftFutuMmStrategy s(makeUniqueTestId("w2s_asm").c_str());
    ASSERT_TRUE(s.init(cfg));
    FutuModuleAssembler::loadContractInfos(s, &ctx);

    // 白盘 closeTime 必须为 150000 (不被数组最后的夜盘 2300 覆盖)
    EXPECT_EQ(FutuMmLifecycleTestAccess::contracts(s)[0].close_time, 150000u);
    EXPECT_EQ(FutuMmLifecycleTestAccess::config(s).closeout.close_time, 150000u);
    // loader 已归一化三段合约码
    EXPECT_EQ(FutuMmLifecycleTestAccess::contracts(s)[1].code, "INE.ec2702");

    FutuMmLifecycleTestAccess::setBacktest(s, true);
    FutuModuleAssembler::assemble(s, &ctx);

    ASSERT_NE(FutuMmLifecycleTestAccess::coord(s), nullptr);
    EXPECT_DOUBLE_EQ(FutuMmLifecycleTestAccess::coord(s)->getConfig().cold_start_confidence, 0.25);

    CloseoutExecutor* ce = FutuMmLifecycleTestAccess::closeoutExec(s);
    ASSERT_NE(ce, nullptr);
    EXPECT_FALSE(ce->getConfig().hedge_delta_only) << "hedge_delta_only 默认必须 false";
    EXPECT_EQ(ce->getConfig().max_batch_size, 12u);
    EXPECT_EQ(ce->getConfig().settle_quiesce_ms, 150u);
    EXPECT_DOUBLE_EQ(ce->getConfig().max_slip_ticks, 20.0) << "非法负 maxSlipTicks 必须回落 >0 的默认 20.0";
    EXPECT_EQ(ce->getConfig().inflight_timeout_ms, 4500u);

    SelfTradeCalibrator* cal = FutuMmLifecycleTestAccess::calibrator(s);
    ASSERT_NE(cal, nullptr);
    EXPECT_DOUBLE_EQ(cal->getContractTickSize("SHFE.ag2702"), 1.0);
    EXPECT_DOUBLE_EQ(cal->getContractTickSize("INE.ec2702"), 0.5) << "per-code tick_size 必须逐合约注册 (EC 0.5 不被 anchor 1.0 覆盖)";

    PerformanceMonitor* pm = FutuMmLifecycleTestAccess::perf(s);
    ASSERT_NE(pm, nullptr);
    EXPECT_EQ(pm->getStrategyTag(), s.id()) << "performance_monitor 必须设置 strategy tag 供 KPI 行区分 sid";

    // MM cancel request hook 方向: 构造 MM bid/ask 槽位, submitSell 冲突 -> 撤买方; submitBuy 冲突 -> 撤卖方
    OrderRouter* router = FutuMmLifecycleTestAccess::router(s);
    ASSERT_NE(router, nullptr);
    FutuQuoter* q = FutuMmLifecycleTestAccess::quoter(s, "SHFE.ag2702");
    ASSERT_NE(q, nullptr);
    // 清掉之前 assemble 里 tracker 上限默认 max_orders 等影响, 直接用 router tracker 配置确保 stp_enabled=true
    UnifiedTrackerConfig tc = FutuMmLifecycleTestAccess::tracker(s)->getConfig();
    tc.stp_enabled = true;
    FutuMmLifecycleTestAccess::tracker(s)->setConfig(tc);

    FutuQuoter::QuoteRequest req{};
    req.mid = 100.0; req.l0_bid_price = 99.0; req.l0_ask_price = 101.0;
    req.best_bid = 99.0; req.best_ask = 101.0; req.upper_limit = 200.0; req.lower_limit = 50.0; req.now = 1000;
    q->refreshQuotes(&ctx, req);
    ASSERT_EQ(ctx.last_placed_buy_ids.size(), 1u);
    ASSERT_EQ(ctx.last_placed_sell_ids.size(), 1u);
    const uint32_t bid_lid = ctx.last_placed_buy_ids[0];
    const uint32_t ask_lid = ctx.last_placed_sell_ids[0];

    ctx.cancel_ids.clear();
    ctx.cancel_ret = true;
    router->submitSell(&ctx, "SHFE.ag2702", 90.0, 1.0, Source::CLOSEOUT, 0); // 拟卖撞 MM bid -> isBidSide=true 撤买侧
    EXPECT_TRUE(ctx.hasCancel(bid_lid)) << "CANCEL_MM_FIRST 卖冲突必须撤买方 MM 单";
    EXPECT_FALSE(ctx.hasCancel(ask_lid)) << "卖冲突不得误撤卖方 MM 单";

    ctx.cancel_ids.clear();
    router->submitBuy(&ctx, "SHFE.ag2702", 110.0, 1.0, Source::CLOSEOUT, 0); // 拟买撞 MM ask -> isBidSide=false 撤卖侧
    EXPECT_TRUE(ctx.hasCancel(ask_lid)) << "CANCEL_MM_FIRST 买冲突必须撤卖方 MM 单";
    EXPECT_FALSE(ctx.hasCancel(bid_lid));

    FutuMmLifecycleTestAccess::setStartupAborted(s, false); // 析构前状态整洁 (析构自身安全清理)
    comm->setSessionInfo(nullptr);
    comm->release();
    sess->release();
    cfg->release();
}

//==========================================================================
// 6. CORE-12c ARB EMERGENCY 收敛 _cb_mtx 域 + 恢复额外门 + risk_alert 桥事件
//==========================================================================

TEST_F(W2SRuntimeLifecycle, ArbEmergencyConvergesToCommandQueueAndBasisAndIrrevRules)
{
    // A. arb 线程调用 handleRiskAlert 只投递命令, 不立即裸写 halt; _cb_mtx 域 drain 后执行完整链且豁免 CLOSEOUT
    {
        MockUftCtx ctx;
        UftFutuMmStrategy s(makeUniqueTestId("w2s_emg1").c_str());
        FutuMmLifecycleTestAccess::setupMinimalRig(s, &ctx, /*create_coordinator=*/false);
        FutuMmLifecycleTestAccess::setBacktest(s, true);
        FutuMmLifecycleTestAccess::pf(s)->seedDayAnchor(kTestCode, 100.0); // preclose>0 -> close basis valid
        FutuMmLifecycleTestAccess::pf(s)->reanchorPosBodAfterSync(20261223u);
        ASSERT_FALSE(FutuMmLifecycleTestAccess::pf(s)->hasInvalidCloseBasis());

        // router 下 1 笔 ARBITRAGE 在途 + 1 笔 CLOSEOUT 在途
        OrderSubmitResult arb_o = FutuMmLifecycleTestAccess::router(s)->submitBuy(&ctx, kTestCode, 99.0, 1.0, Source::ARBITRAGE, 0);
        OrderSubmitResult co_o = FutuMmLifecycleTestAccess::router(s)->submitBuy(&ctx, kTestCode, 99.0, 1.0, Source::CLOSEOUT, 0);
        ASSERT_FALSE(arb_o.localids.empty());
        ASSERT_FALSE(co_o.localids.empty());
        ctx.cancel_ids.clear();

        FutuMmLifecycleTestAccess::setAsyncArb(s, std::make_unique<AsyncArbitrageExecutor>());
        FutuMmLifecycleTestAccess::setSpreadArbMgr(s, std::make_unique<SpreadArbitrageManager>());
        FutuMmLifecycleTestAccess::asyncArb(s)->setEnabled(true);

        RiskAlert alert{};
        alert.level = RiskAlert::Level::EMERGENCY;
        alert.pair_id = "pairX";
        alert.value = 123456.0;
        alert.threshold = 100000.0;
        alert.message = "unit test emg";
        FutuMmLifecycleTestAccess::callHandleRiskAlert(s, alert);

        // 关键断言: arb 线程上下文的 handleRiskAlert 返回时还没改 halt 状态 (只入队了命令)
        EXPECT_FALSE(FutuMmLifecycleTestAccess::rm(s)->isTradingHalted())
            << "handleRiskAlert 不在 arb 线程多步裸写 halt, 必须投递命令到 _cb_mtx 域执行";
        EXPECT_TRUE(FutuMmLifecycleTestAccess::cmdHasPending(s));
        EXPECT_EQ(FutuMmLifecycleTestAccess::pendingCmdCount(s), 1u);

        // timer / Td 检查点兜底 drain (持 _cb_mtx) -> 执行完整处置链
        {
            auto lk = FutuMmLifecycleTestAccess::lockCb(s);
            FutuMmLifecycleTestAccess::drainCmd(s, &ctx, /*session_domain=*/false);
        }
        EXPECT_TRUE(FutuMmLifecycleTestAccess::rm(s)->isTradingHalted());
        EXPECT_EQ(FutuMmLifecycleTestAccess::rm(s)->getHaltCategory(), RiskCategory::IRREVERSIBLE);
        EXPECT_FALSE(s.testCanQuote());
        EXPECT_TRUE(ctx.hasCancel(arb_o.localids[0])) << "必须撤 router ARBITRAGE 非 closeout 在途单";
        EXPECT_FALSE(ctx.hasCancel(co_o.localids[0])) << "必须豁免 CLOSEOUT 源在途平仓单";
        EXPECT_FALSE(FutuMmLifecycleTestAccess::asyncArb(s)->isEnabled()) << "必须停用 async_arb 新信号";
        EXPECT_FALSE(FutuMmLifecycleTestAccess::spreadArbMgr(s)->isEnabled()) << "必须 disable spread_arb_manager";
        EXPECT_EQ(FutuMmLifecycleTestAccess::pendingCmdCount(s), 0u);
    }

    // B. close basis 无效降级 REVERSIBLE; 已 IRREVERSIBLE 再执行 ArbEmergency 不重复降级
    {
        MockUftCtx ctx;
        UftFutuMmStrategy s(makeUniqueTestId("w2s_emg2").c_str());
        FutuMmLifecycleTestAccess::setupMinimalRig(s, &ctx, /*create_coordinator=*/false);
        // preclose=0 (且未 reanchor) -> hasInvalidCloseBasis=true
        ASSERT_TRUE(FutuMmLifecycleTestAccess::pf(s)->hasInvalidCloseBasis());

        FutuMmLifecycleTestAccess::callArbEmergencyExec(s, 50000.0, "basis invalid emg", &ctx);
        EXPECT_TRUE(FutuMmLifecycleTestAccess::rm(s)->isTradingHalted());
        EXPECT_EQ(FutuMmLifecycleTestAccess::rm(s)->getHaltCategory(), RiskCategory::REVERSIBLE)
            << "close-basis 缺失时 EMERGENCY 降级 REVERSIBLE";

        // 手动升为 IRREVERSIBLE 后, 即使 basis_invalid 再触发也绝不降级
        FutuMmLifecycleTestAccess::rm(s)->haltTrading(RiskCategory::IRREVERSIBLE, -999.0);
        ASSERT_EQ(FutuMmLifecycleTestAccess::rm(s)->getHaltCategory(), RiskCategory::IRREVERSIBLE);
        FutuMmLifecycleTestAccess::callArbEmergencyExec(s, 60000.0, "second emg with invalid basis", &ctx);
        EXPECT_EQ(FutuMmLifecycleTestAccess::rm(s)->getHaltCategory(), RiskCategory::IRREVERSIBLE)
            << "已 IRREVERSIBLE halt 不重复降级为 REVERSIBLE";
    }
}

namespace
{

// 辅助: 往套接字读若干行直到满足谓词或超时
template <typename Pred>
bool readUntilPred(int fd, std::string& backlog, Pred pred, uint32_t timeout_ms, std::string& out_line)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (true) {
        size_t pos = 0;
        while (true) {
            size_t nl = backlog.find('\n', pos);
            if (nl == std::string::npos)
                break;
            std::string line = backlog.substr(pos, nl - pos);
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            pos = nl + 1;
            if (pred(line)) {
                out_line = line;
                backlog.erase(0, pos);
                return true;
            }
        }
        if (pos > 0)
            backlog.erase(0, pos);
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline)
            return false;
        int remain_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        if (::poll(&pfd, 1, remain_ms > 0 ? remain_ms : 1) <= 0)
            continue;
        char buf[8192];
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0)
            return false;
        backlog.append(buf, static_cast<size_t>(n));
    }
}

} // namespace

TEST_F(W2SRuntimeLifecycle, DrainLiveHotParamsPublishesNewStateBeforeAck)
{
    TempTestDir tmp;
    MockUftCtx ctx;
    const std::string sid = makeUniqueTestId("w2s_hpdrain");
    UftFutuMmStrategy s(sid.c_str());
    FutuMmLifecycleTestAccess::setupMinimalRig(s, &ctx, /*create_coordinator=*/false);
    FutuMmLifecycleTestAccess::setBacktest(s, false);
    FutuMmLifecycleTestAccess::config(s).hotparam.controlEnabled = true;
    FutuMmLifecycleTestAccess::config(s).hotparam.controlToken = "ctrl_tok";
    FutuMmLifecycleTestAccess::config(s).hotparam.stateDir = tmp.join("hp_state");

    // 初始化 live 热参内核 (is_backtest=false, 不启动后台写盘线程, 目录为测试临时目录)
    FutuHotParamManager& hm = FutuMmLifecycleTestAccess::hotMgr(s);
    ASSERT_TRUE(FutuMmLifecycleTestAccess::initLiveHotForTest(s, tmp.join("hp_state"), /*is_backtest=*/false));
    ASSERT_TRUE(hm.isLiveMode());

    FutuUiBridge& br = FutuMmLifecycleTestAccess::uiBridge(s);
    FutuUiBridge::Config bcfg;
    bcfg.enabled = true;
    bcfg.port = 0;
    bcfg.interval_ms = 5000;
    bcfg.token = "view_tok";
    bcfg.sid = sid;
    bcfg.param_control_enabled = true;
    bcfg.control_token = "ctrl_tok";
    bcfg.param_codes = {kTestCode};
    ASSERT_TRUE(br.start(bcfg));
    FdGuard sock{connectLoopback(br.boundPort())};
    ASSERT_GE(sock.fd, 0);

    std::string backlog, line;
    ASSERT_TRUE(readLineMatching(sock.fd, backlog, "\"type\":\"hello\"", line, 2000));
    sendLine(sock.fd, "{\"cmd\":\"auth\",\"token\":\"view_tok\",\"role\":\"writer\"}");
    ASSERT_TRUE(readLineMatching(sock.fd, backlog, "\"type\":\"authed\"", line, 2000));
    ASSERT_NE(line.find("\"ok\":true"), std::string::npos) << line;

    sendLine(sock.fd, "{\"cmd\":\"admin_auth\",\"token\":\"ctrl_tok\",\"want_market_data\":false}");
    ASSERT_TRUE(readLineMatching(sock.fd, backlog, "\"type\":\"admin_authed\"", line, 2000));
    ASSERT_NE(line.find("\"ok\":true"), std::string::npos) << line;

    const uint64_t ver0 = hm.liveVersion();
    sendLine(sock.fd, "{\"cmd\":\"set_params\",\"cmd_seq\":777001,\"values\":{\"base_spread\":3.5}}");

    // 等桥 IO 线程把命令入队
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
    while (!br.hasPendingParamCmds() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    ASSERT_TRUE(br.hasPendingParamCmds()) << "桥应在 2s 内收到 set_params 入队";

    // 在 _cb_mtx 内执行 drainLiveHotParamsLocked
    {
        auto lk = FutuMmLifecycleTestAccess::lockCb(s);
        s.drainLiveHotParamsLocked();
    }

    // 核心断言 (同步返回时立刻检查桥内 SeqLock 槽, 不等 IO 线程):
    //   param_state 槽必须已刷到新 version 与新 base_spread 值 (在 pushParamAck 之前已发布)。
    const uint64_t ver1 = hm.liveVersion();
    EXPECT_GT(ver1, ver0) << "合法 set_params 执行后 live version 必须递增";
    FutuUiParamStatePOD ps{};
    ASSERT_TRUE(br.readParamState(ps));
    EXPECT_EQ(ps.version, ver1) << "drain 返回时 param_state 槽 version 已是新版本 (先于 ack)";
    EXPECT_DOUBLE_EQ(ps.st.vals[HP_BASE_SPREAD], 3.5);

    // 验证 IO 线程确实收到回执 param_ack 且 ack.version 与已发布 param_state version 完全一致
    std::string ack_line;
    ASSERT_TRUE(readUntilPred(sock.fd, backlog, [](const std::string& l) {
        return l.find("\"type\":\"param_ack\"") != std::string::npos &&
               l.find("\"cmd_seq\":777001") != std::string::npos;
    }, 2000, ack_line));
    EXPECT_NE(ack_line.find("\"ok\":true"), std::string::npos) << ack_line;
    EXPECT_NE(ack_line.find("\"version\":" + std::to_string(ver1)), std::string::npos)
        << "ack 的 version 必须与已发布的 param_state 一致: " << ack_line;

    ::close(sock.fd);
    sock.fd = -1;
    br.stop();
    hm.stopLivePersistence();
}

TEST_F(W2SRuntimeLifecycle, RiskAlertBridgeSinkPushesRiskAlertWithExpectedKeysAndFailedFinal)
{
    TempTestDir tmp;
    MockUftCtx ctx;
    const std::string coord_path = writeTextFile(tmp.join("coord_sink.yaml"),
        "coordinator:\n"
        "  useMarketMaking: true\n"
        "  useSpreadArbitrage: false\n"
        "  use_signal_aggregator: true\n");

    std::string yml = "anchorCode: " + std::string(kTestCode) + "\ncoordinatorConfig: \"" + coord_path + "\"\n" +
                      "contracts:\n  - code: " + kTestCode + "\n    maxPosition: 50\n    maxDelta: 30\n";
    wtp::WTSVariant* cfg = parseYamlText(yml);
    ASSERT_NE(cfg, nullptr);

    {
        UftFutuMmStrategy s(makeUniqueTestId("w2s_rsalert").c_str());
        ASSERT_TRUE(s.init(cfg));
        FutuMmLifecycleTestAccess::setBacktest(s, true);
        FutuModuleAssembler::loadContractInfos(s, &ctx);
        FutuModuleAssembler::assemble(s, &ctx);
        ASSERT_FALSE(FutuMmLifecycleTestAccess::startupAborted(s));

        FutuUiBridge& br = FutuMmLifecycleTestAccess::uiBridge(s);
        FutuUiBridge::Config bcfg;
        bcfg.enabled = true;
        bcfg.port = 0;
        bcfg.interval_ms = 5000;
        bcfg.token = "view_tok";
        bcfg.sid = s.id();
        ASSERT_TRUE(br.start(bcfg));

        {
            FdGuard sock{connectLoopback(br.boundPort())};
            ASSERT_GE(sock.fd, 0);
            std::string backlog, line;
            ASSERT_TRUE(readLineMatching(sock.fd, backlog, "\"type\":\"hello\"", line, 2000));
            sendLine(sock.fd, "{\"cmd\":\"auth\",\"token\":\"view_tok\",\"want_market_data\":true}");
            ASSERT_TRUE(readLineMatching(sock.fd, backlog, "\"type\":\"authed\"", line, 2000));
            ASSERT_NE(line.find("\"ok\":true"), std::string::npos) << line;

            // R 的 FutuRiskMonitor 在 closeout 终态失败时调 broadcastAlert("CLOSEOUT_FAILED_FINAL", msg) ->
            // 内部 emitAlertSink(alertType, message) 触发我们装配的 sink; 此处走 broadcastRiskAlert (公开同 sink 出口)
            FutuMmLifecycleTestAccess::rm(s)->broadcastRiskAlert("CLOSEOUT_FAILED_FINAL", "retries exhausted manual intervention");
            br.wakeIo();

            std::string ev_line;
            ASSERT_TRUE(readUntilPred(sock.fd, backlog, [](const std::string& l) {
                return l.find("\"etype\":\"risk_alert\"") != std::string::npos &&
                       l.find("\"code\":\"CLOSEOUT_FAILED_FINAL\"") != std::string::npos;
            }, 3000, ev_line)) << "应收到前端可识别的 etype=risk_alert 且 code=CLOSEOUT_FAILED_FINAL 的桥事件";

            EXPECT_NE(ev_line.find("\"text\""), std::string::npos);
            EXPECT_NE(ev_line.find("CLOSEOUT_FAILED_FINAL"), std::string::npos);
            const std::string sid_needle = std::string("sid=") + s.id();
            EXPECT_NE(ev_line.find(sid_needle), std::string::npos) << "text 中必须带 sid= 前缀供前端归属策略: " << ev_line;

            ::close(sock.fd);
            sock.fd = -1;
        }
        br.stop();
        FutuMmLifecycleTestAccess::rm(s)->setAlertBridgeSink({});
    }
    cfg->release();
}

TEST_F(W2SRuntimeLifecycle, LeadLagPushRunsWithZeroVolumeAndFiltersNonAnchor)
{
    MockUftCtx ctx;
    UftFutuMmStrategy s(makeUniqueTestId("w2s_ll").c_str());
    FutuMmLifecycleTestAccess::setupMinimalRig(s, &ctx, false);
    FutuMmLifecycleTestAccess::config(s).anchor_code = kTestCode;

    SignalAggregatorConfig scfg;
    scfg.use_lead_lag = true;
    auto agg = std::make_unique<SignalAggregator>(scfg);
    agg->addLeadContract(kTestCode, 1.0);
    FutuMmLifecycleTestAccess::addSignalAggregator(s, "SHFE.ec2702", std::move(agg)); // 非 anchor 聚合器接收 anchor 推送

    // 用持有裸指针的新观测实例经 addSignalAggregator 注册进策略 map, 再用真实策略入口 handleLeadLagPush 驱动并读 alpha。
    SignalAggregatorConfig scfg3;
    scfg3.use_lead_lag = true;
    auto agg_obs = std::make_unique<SignalAggregator>(scfg3);
    agg_obs->addLeadContract(kTestCode, 1.0);
    SignalAggregator* obs = agg_obs.get();
    FutuMmLifecycleTestAccess::addSignalAggregator(s, "SHFE.ec2703", std::move(agg_obs));

    MarketDataContext md_obs;
    md_obs.setContract(kTestCode, 1.0, 5);
    auto read_ll_via_public_update = [&](wtp::WTSTickData* book_tick) -> double {
        MarketDataContext m;
        m.setContract(kTestCode, 1.0, 5);
        m.onTick(book_tick);
        return obs->update(m).alpha.lead_lag_component;
    };

    TickHolder th_zero_vol1(kTestCode, 99.0, 101.0, 100000500, 20261223, /*vol=*/0.0);
    TickHolder th_zero_vol2(kTestCode, 99.6, 101.4, 100001500, 20261223, /*vol=*/0.0); // +1s, 远小于 5s gap

    // 无样本前经公开 update 计算 LL 分量为 0
    EXPECT_DOUBLE_EQ(read_ll_via_public_update(th_zero_vol1.get()), 0.0);

    // 1) volume=0 的 anchor 两次差分推送: 若旧 volume>0 门仍在, LL 永远无有效样本, alpha 恒 0
    FutuMmLifecycleTestAccess::callLeadLag(s, kTestCode, th_zero_vol1.get(), 100.0);
    FutuMmLifecycleTestAccess::callLeadLag(s, kTestCode, th_zero_vol2.get(), 100.8);
    // 注意 book 时间戳用最后一次推送同刻 (100001500) 防 LL update() 超龄判 invalid
    TickHolder th_book_now(kTestCode, 99.6, 101.4, 100001500, 20261223, 0.0);
    const double ll_after_vol0 = read_ll_via_public_update(th_book_now.get());
    EXPECT_NE(ll_after_vol0, 0.0) << "volume=0 的 anchor 线性毫秒推送必须真实进入 LeadLag 产生非零信号分量";

    // 2) 非 anchor stdCode 过滤: 传入非 anchor code 与大偏差 mid, 若不拦截会污染 anchor lead 样本使 alpha 改变
    FutuMmLifecycleTestAccess::callLeadLag(s, "SHFE.other2702", th_zero_vol1.get(), 50.0);
    EXPECT_NEAR(read_ll_via_public_update(th_book_now.get()), ll_after_vol0, 1e-12)
        << "非 anchor code 入参必须被 handleLeadLagPush 过滤, 不得污染 LeadLag 样本/alpha";

    // 3) 空 tick 指针安全 no-op
    FutuMmLifecycleTestAccess::callLeadLag(s, kTestCode, nullptr, 100.5);
    EXPECT_NEAR(read_ll_via_public_update(th_book_now.get()), ll_after_vol0, 1e-12);
}


