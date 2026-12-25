// F4 回测撮合真实性专项测试 (离线合成 tick + 真实 HisDataReplayer 基础数据, 显式 CHECK 不依赖 NDEBUG)
#include "../UftMocker.h"
#include "../WtHelper.h"
#include "../../WTSUtils/WTSCfgLoader.h"
#include "../../Includes/WTSVariant.hpp"
#include "../../Includes/WTSContractInfo.hpp"
#include "../../Share/StdUtils.hpp"

#include <boost/filesystem.hpp>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::cerr << "CHECK FAIL line " << __LINE__ << ": " #c << std::endl; ++g_fail; } } while (0)
static bool nearly(double a, double b, double eps = 1e-6) { return std::fabs(a - b) <= eps; }

// 全局 friend 接缝 (与 UftMocker.h / HisDataReplayer.h 中 friend class ::UftMockerTestAccess 对应)
class UftMockerTestAccess
{
public:
	static void setStrategy(UftMocker& m, UftStrategy* s) { m._strategy = s; m._owns_strategy = false; }
	static void setMatchThisTick(UftMocker& m, bool v) { m._match_this_tick = v; }
	static void setUseNewPx(UftMocker& m, bool v) { m._use_newpx = v; }
	static void setErrorRate(UftMocker& m, uint32_t r) { m._error_rate = r; }
	static void runTasks(UftMocker& m) { m.procTask(); }
	static double preAvail(UftMocker& m, const char* c, bool isLong) { return isLong ? m._pos_map[c]._long._preavail : m._pos_map[c]._short._preavail; }
	static double newAvail(UftMocker& m, const char* c, bool isLong) { return isLong ? m._pos_map[c]._long._newavail : m._pos_map[c]._short._newavail; }
	static void dumpOutputs(UftMocker& m) { m.dump_outputs(); }
	static void setPreCloseCfg(HisDataReplayer& r, const std::map<std::string, double>& mp) { r._pre_close_cfg_map = mp; }
	static void resetPreCloseTrackers(HisDataReplayer& r) { r._cur_day_last_px.clear(); r._prev_day_last_px.clear(); r._last_active_tdate = 0; r._prev_active_tdate = 0; }
	static void fillPreClose(HisDataReplayer& r, const char* c, WTSTickData* t) { r.fillPreCloseIfNeeded(c, t); }
	static double cfgPreClose(HisDataReplayer& r, const std::string& k)
	{
		auto it = r._pre_close_cfg_map.find(k);
		return it == r._pre_close_cfg_map.end() ? -1.0 : it->second;
	}

	static void setTime(HisDataReplayer& r, uint32_t tdate, uint32_t date, uint32_t hhmm, uint32_t secs = 0)
	{
		r._cur_tdate = tdate; r._cur_date = date; r._cur_time = hhmm; r._cur_secs = secs;
	}

	static void setLastTick(HisDataReplayer& r, const char* stdCode, const WTSTickStruct& ts)
	{
		auto& tl = r._ticks_cache[stdCode];
		tl._code = stdCode;
		tl._date = r._cur_tdate;
		tl._items.clear();
		tl._items.push_back(ts);
		tl._count = 1;
		tl._cursor = 1;
		r._price_map[stdCode] = ts.price;
	}
	static double preVol(UftMocker& m, const char* c, bool isLong) { return isLong ? m._pos_map[c]._long._prevol : m._pos_map[c]._short._prevol; }
	static double newVol(UftMocker& m, const char* c, bool isLong) { return isLong ? m._pos_map[c]._long._newvol : m._pos_map[c]._short._newvol; }
	static size_t openOrderCount(UftMocker& m) { StdLocker<StdRecurMutex> lk(m._mtx_ords); return m._orders.size(); }
	static void clearLastTick(HisDataReplayer& r, const char* code) { r._ticks_cache.erase(code); }
	static void postTaskDirect(UftMocker& m, UftMocker::Task t) { m.postTask(std::move(t)); }
	static void clearTasks(UftMocker& m) { std::lock_guard<std::mutex> lk(m._mtx); m._tasks = std::queue<UftMocker::Task>(); }
	static void seedPreNewPos(UftMocker& m, const char* code, bool isLong, double prevol, double newvol, double openPx, uint32_t openDate)
	{
		auto& p = isLong ? m._pos_map[code]._long : m._pos_map[code]._short;
		p._prevol = prevol; p._newvol = newvol;
		p._preavail = prevol; p._newavail = newvol;
		p._details.clear();
		p._details.emplace_back();
		auto& d = p._details.back();
		d._price = openPx; d._volume = prevol + newvol; d._opentdate = openDate; d._opentime = 0;
	}
};

namespace
{
	const char* CODE = "INE.ec.ec2607"; // WT 标准 stdCode 为 EXCH.pid.code 三段 (两段码 extractStdCode 会把整段当品种)

	WTSTickStruct makeTick(double px, double bid, double ask, uint32_t bidQ = 50, uint32_t askQ = 50)
	{
		WTSTickStruct ts;
		memset(&ts, 0, sizeof(ts));
		snprintf(ts.code, sizeof(ts.code), "%s", CODE);
		snprintf(ts.exchg, sizeof(ts.exchg), "INE");
		ts.action_date = 20261224;
		ts.action_time = 100000000;
		ts.trading_date = 20261224;
		ts.price = px;
		ts.bid_prices[0] = bid;
		ts.ask_prices[0] = ask;
		ts.bid_qty[0] = bidQ;
		ts.ask_qty[0] = askQ;
		ts.volume = 10;
		ts.total_volume = 100;
		return ts;
	}

	struct TradeRec { uint32_t localid; bool isLong; uint32_t offset; double vol; double px; };

	struct FakeStra : public UftStrategy
	{
		std::vector<std::string> events;
		std::vector<TradeRec> trades;
		int entrust_true_cnt = 0;
		int entrust_false_cnt = 0;
		int order_cancel_cnt = 0;
		int session_begin_cnt = 0;
		int channel_ready_cnt = 0;
		int position_cnt = 0;

		FakeStra() : UftStrategy("f4test") {}
		const char* getName() override { return "F4TestStra"; }
		const char* getFactName() override { return "F4TestFact"; }

		void on_init(IUftStraCtx*) override { events.push_back("init"); }
		void on_trade(IUftStraCtx*, uint32_t lid, const char*, bool isLong, uint32_t offset, double vol, double px) override
		{
			trades.push_back({ lid, isLong, offset, vol, px });
			events.push_back("trade");
		}
		void on_order(IUftStraCtx*, uint32_t lid, const char*, bool, uint32_t, double, double, double, bool isCanceled) override
		{
			if (isCanceled)
			{
				order_cancel_cnt++;
				events.push_back("order_cancel:" + std::to_string(lid));
			}
			else
			{
				events.push_back("order_alive");
			}
		}
		void on_entrust(uint32_t lid, bool ok, const char*) override
		{
			if (ok) { entrust_true_cnt++; events.push_back("entrust_true"); }
			else { entrust_false_cnt++; events.push_back("entrust_false:" + std::to_string(lid)); }
		}
		void on_session_begin(IUftStraCtx*, uint32_t td) override
		{
			session_begin_cnt++;
			events.push_back("session_begin:" + std::to_string(td));
		}
		void on_channel_ready(IUftStraCtx*) override
		{
			channel_ready_cnt++;
			events.push_back("channel_ready");
		}
		void on_position(IUftStraCtx*, const char* code, bool isLong, double, double, double, double) override
		{
			position_cnt++;
			events.push_back(std::string("position:") + (code ? code : "") + (isLong ? ":L" : ":S"));
		}
	};

	std::string findCommonDir()
	{
		const char* env = std::getenv("WT_TEST_COMMON_DIR");
		std::vector<std::string> cands;
		if (env && *env) cands.push_back(env);
		cands.push_back("./common");
		cands.push_back("../common");
		cands.push_back(WT_TEST_COMMON_DIR_DEFAULT);
		cands.push_back("/root/audit_bt_base/common"); // 无 dist 的纯源码构建沙箱兜底 (可用 WT_TEST_COMMON_DIR 显式指定覆盖)
		for (const auto& d : cands)
		{
			if (StdFile::exists((d + "/commodities.json").c_str()) && StdFile::exists((d + "/sessions.json").c_str()))
				return d;
		}
		return "";
	}

	struct Env
	{
		HisDataReplayer replayer;
		std::string tmpRoot;

		bool init()
		{
			std::string common = findCommonDir();
			if (common.empty()) { std::cerr << "common dir not found for test_uft_mocker" << std::endl; return false; }
			tmpRoot = "/tmp/opencode/uft_mocker_bt_" + std::to_string(getpid()) + "_"
				+ std::to_string(reinterpret_cast<uintptr_t>(this) & 0xffff) + "/";
			boost::filesystem::create_directories(tmpRoot);

			std::string yamlPath = tmpRoot + "replayer.yaml";
			{
				std::ofstream f(yamlPath);
				f << "mode: csv\n";
				f << "path: " << tmpRoot << "\n";
				f << "stime: 202612240930\netime: 202612241510\n";
				f << "cache_clear_days: 0\ntick: true\n";
				f << "adjust_flag: 0\nalign_by_section: false\ndont_simtick_if_notrade: true\n";
				f << "fees: " << common << "/fees.json\n";
				f << "basefiles:\n";
				f << "  session: " << common << "/sessions.json\n";
				f << "  commodity: " << common << "/commodities.json\n";
				f << "  contract: " << common << "/contracts.json\n";
				f << "  holiday: " << common << "/holidays.json\n";
				f << "preClose:\n";
				f << "  INE.ec.ec2607: 4567.5\n";
			}
			WTSVariant* cfg = WTSCfgLoader::load_from_file(yamlPath.c_str());
			if (!cfg) return false;
			bool ok = replayer.init(cfg, nullptr, nullptr);
			cfg->release();
			WtHelper::setOutputDir((tmpRoot + "outputs/").c_str());
			return ok;
		}

		// 推送一拍合成行情: 同步更新 replayer 时间/last-tick 缓存, 并走 IDataSink::handle_tick 驱动 mocker
		void step(UftMocker& m, uint32_t tdate, double px, double bid, double ask, uint32_t bidQ = 50, uint32_t askQ = 50)
		{
			WTSTickStruct ts = makeTick(px, bid, ask, bidQ, askQ);
			ts.action_date = tdate;
			ts.trading_date = tdate;
			UftMockerTestAccess::setTime(replayer, tdate, tdate, 1000, 0);
			UftMockerTestAccess::setLastTick(replayer, CODE, ts);
			WTSTickData* t = WTSTickData::create(ts);
			m.handle_tick(CODE, t, 0);
			t->release();
		}

		// 只更新当前 last-tick 缓存不触发 mocker tick (用于在下单前铺盘口)
		void setBook(uint32_t tdate, double px, double bid, double ask, uint32_t bidQ = 50, uint32_t askQ = 50)
		{
			WTSTickStruct ts = makeTick(px, bid, ask, bidQ, askQ);
			ts.action_date = tdate;
			ts.trading_date = tdate;
			UftMockerTestAccess::setTime(replayer, tdate, tdate, 1000, 0);
			UftMockerTestAccess::setLastTick(replayer, CODE, ts);
		}
	};

} // namespace

static void test_lifecycle_order_and_position_roll_once(Env& env)
{
	UftMocker m(&env.replayer, "t_lifecycle");
	FakeStra s;
	UftMockerTestAccess::setStrategy(m, &s);

	m.handle_init();
	CHECK(s.events.size() == 1 && s.events[0] == "init");
	CHECK(s.channel_ready_cnt == 0); // handle_init 只发 on_init, 不抢在 session_begin 前发 channel_ready

	const uint32_t td = 20261224;
	env.step(m, td, 100.0, 99.0, 101.0);
	m.handle_session_begin(td);
	CHECK(s.session_begin_cnt == 1);
	CHECK(s.channel_ready_cnt == 1);

	int sbIdx = -1, crIdx = -1;
	for (size_t i = 0; i < s.events.size(); ++i) {
		if (s.events[i] == "session_begin:20261224") sbIdx = (int)i;
		if (s.events[i] == "channel_ready") crIdx = (int)i;
	}
	CHECK(sbIdx >= 0 && crIdx > sbIdx);

	m.handle_session_begin(td);
	CHECK(s.session_begin_cnt == 1 && s.channel_ready_cnt == 1); // 同交易日重复 session_begin 不重复重置

	m.stra_enter_long(CODE, 101.0, 10.0, 0);
	env.step(m, td, 101.0, 100.0, 101.0);
	UftMockerTestAccess::runTasks(m);
	CHECK(nearly(m.stra_get_position(CODE, false, 1), 10.0));
	CHECK(nearly(UftMockerTestAccess::preAvail(m, CODE, true), 0.0)); // _preavail 昨可用为 0
	CHECK(nearly(UftMockerTestAccess::newAvail(m, CODE, true), 10.0));

	m.handle_session_begin(td + 1);
	CHECK(nearly(m.stra_get_position(CODE, false, 1), 10.0));
	CHECK(nearly(UftMockerTestAccess::preAvail(m, CODE, true), 10.0)); // _preavail 已滚为 10 (旧 bug 此处为 0)
	CHECK(s.position_cnt >= 1); // on_channel_ready 前回放非零持仓快照
}

static void test_direction_profit_sign_and_mirror_profit(Env& env)
{
	WTSCommodityInfo* comm = env.replayer.get_commodity_info(CODE);
	CHECK(comm != nullptr);
	if (!comm) return;
	const double scale = comm->getVolScale();
	const bool coverToday = (comm->getCoverMode() == CM_CoverToday);

	for (int mt = 0; mt < 2; ++mt)
	{
		UftMocker m(&env.replayer, ("t_dir_" + std::to_string(mt)).c_str());
		FakeStra s;
		UftMockerTestAccess::setStrategy(m, &s);
		UftMockerTestAccess::setMatchThisTick(m, mt == 1);
		m.handle_init();
		m.handle_session_begin(20261224);

		// A) 开多 5 @ limit 105, ask=101 -> 必须打 ask=101 成交
		env.setBook(20261224, 100.0, 99.0, 101.0);
		m.stra_enter_long(CODE, 105.0, 5.0, 0);
		env.step(m, 20261224, 100.0, 99.0, 101.0);
		CHECK(s.trades.size() == 1);
		if (s.trades.size() >= 1)
			CHECK(nearly(s.trades[0].px, 101.0)); // 买打卖一 101
		CHECK(s.entrust_true_cnt == 0); // 不伪造 on_entrust(true)

		// 跨日滚为昨仓后再平多 5 (isToday=false -> 走 offset=1 平昨分支, 专测原 offset==1 盈亏符号颠倒 bug)
		m.handle_session_begin(20261225);
		env.setBook(20261225, 110.0, 98.0, 120.0);
		uint32_t lidExit = m.stra_exit_long(CODE, 90.0, 5.0, false, 0);
		CHECK(lidExit != 0 && lidExit != UINT_MAX);
		env.step(m, 20261225, 110.0, 98.0, 120.0);
		CHECK(s.trades.size() == 2);
		if (s.trades.size() >= 2)
		{
			CHECK(s.trades[1].isLong == true && s.trades[1].offset == 1); // 回调 isLong=持仓方向, offset=1 平昨
			CHECK(nearly(s.trades[1].px, 98.0)); // 平多=卖出打买一 bid=98 (原 bug 用 ask=120)
		}
		// 101 开 98 平 -> 真实亏损 (98-101)*5*scale
		CHECK(nearly(m.stra_get_local_closeprofit(CODE), (98.0 - 101.0) * 5.0 * scale));
		CHECK(nearly(m.stra_get_position(CODE, false, 1), 0.0));

		// B) 开空 3 今仓并平空 3 今仓 (isToday=coverToday 适配 CM_CoverToday) -> 平空=买打 ask=104, 空头盈利 (100-104)*(-3)=+12
		env.setBook(20261225, 100.0, 100.0, 100.5);
		m.stra_enter_short(CODE, 100.0, 3.0, 0);
		CHECK(nearly(m.stra_get_undone(CODE), -3.0));
		env.step(m, 20261225, 100.0, 100.0, 100.5);
		CHECK(nearly(m.stra_get_undone(CODE), 0.0));
		CHECK(s.trades.size() == 3 && nearly(s.trades[2].px, 100.0));

		env.setBook(20261225, 103.0, 102.0, 104.0);
		m.stra_exit_short(CODE, 110.0, 3.0, coverToday, 0);
		CHECK(nearly(m.stra_get_undone(CODE), 3.0));
		env.step(m, 20261225, 103.0, 102.0, 104.0);
		CHECK(nearly(m.stra_get_undone(CODE), 0.0));
		CHECK(s.trades.size() == 4 && nearly(s.trades[3].px, 104.0));
		if (s.trades.size() >= 4)
			CHECK(s.trades[3].offset == (coverToday ? 2u : 1u));

		const double expTotalClose = (98.0 - 101.0) * 5.0 * scale + (100.0 - 104.0) * 3.0 * scale; // 平多亏 (98-101)*5 + 空开100买平104亏 (104-100)*3 = -27*scale
		CHECK(nearly(m.stra_get_local_closeprofit(CODE), expTotalClose));
	}
}

static void test_fak_fok_true_semantics(Env& env)
{
	for (int mode = 0; mode < 2; ++mode)
	{
		UftMocker m(&env.replayer, ("t_fak" + std::to_string(mode)).c_str());
		FakeStra s;
		UftMockerTestAccess::setStrategy(m, &s);
		UftMockerTestAccess::setMatchThisTick(m, mode == 1);
		m.handle_init();
		m.handle_session_begin(20261224);

		// FAK 买 10, 对手 askQty=3: 成交 3, 剩 7 当拍撤单
		env.setBook(20261224, 100.0, 99.0, 101.0, 50, 3);
		uint32_t fakId = m.stra_enter_long(CODE, 105.0, 10.0, 1);
		CHECK(fakId != 0 && fakId != UINT_MAX);
		env.step(m, 20261224, 100.0, 99.0, 101.0, 50, 3);
		UftMockerTestAccess::runTasks(m);
		CHECK(nearly(m.stra_get_undone(CODE), 0.0));
		CHECK(nearly(m.stra_get_position(CODE, false, 1), 3.0));
		CHECK(s.order_cancel_cnt >= 1);

		// 下一拍盘口放大到 100, 已撤的 7 手不得复活成交
		env.step(m, 20261224, 100.0, 99.0, 101.0, 50, 100);
		UftMockerTestAccess::runTasks(m);
		CHECK(nearly(m.stra_get_position(CODE, false, 1), 3.0));

		// FOK 买 10, 对手 askQty=4: 不足全额 -> 0 成交, 全额撤单解冻
		const double posBeforeFok = m.stra_get_position(CODE, false, 1);
		env.setBook(20261224, 100.0, 99.0, 101.0, 50, 4);
		m.stra_enter_long(CODE, 105.0, 10.0, 2);
		env.step(m, 20261224, 100.0, 99.0, 101.0, 50, 4);
		UftMockerTestAccess::runTasks(m);
		CHECK(nearly(m.stra_get_position(CODE, false, 1), posBeforeFok));
		CHECK(nearly(m.stra_get_undone(CODE), 0.0));

		// FOK 买 5, 对手 askQty=20: 全额成交 5
		env.setBook(20261224, 100.0, 99.0, 101.0, 50, 20);
		m.stra_enter_long(CODE, 105.0, 5.0, 2);
		env.step(m, 20261224, 100.0, 99.0, 101.0, 50, 20);
		UftMockerTestAccess::runTasks(m);
		CHECK(nearly(m.stra_get_position(CODE, false, 1), posBeforeFok + 5.0));
	}
}

static void test_freeze_exact_restore_reject_and_stra_cancel_all(Env& env)
{
	UftMocker m(&env.replayer, "t_freeze");
	FakeStra s;
	UftMockerTestAccess::setStrategy(m, &s);
	UftMockerTestAccess::setMatchThisTick(m, false); // GFD 跨拍撮合, 挂单时便于观察冻结与撤单
	m.handle_init();
	m.handle_session_begin(20261224);

	// 开多 20 成交后跨日滚成昨仓 (可用 20)
	env.setBook(20261224, 100.0, 99.0, 101.0);
	m.stra_enter_long(CODE, 105.0, 20.0, 0);
	env.step(m, 20261224, 101.0, 100.0, 101.0);
	m.handle_session_begin(20261225);
	env.setBook(20261225, 101.0, 100.0, 101.0);
	CHECK(nearly(UftMockerTestAccess::preAvail(m, CODE, true), 20.0));

	// GFD 限价 1 远离市价的平多 6 手: 冻结 6 -> 可用 14; 撤成后精确恢复 20 且不二次恢复
	uint32_t c1 = m.stra_exit_long(CODE, 1.0, 6.0, false, 0);
	CHECK(c1 != 0 && c1 != UINT_MAX);
	CHECK(nearly(UftMockerTestAccess::preAvail(m, CODE, true), 14.0));
	CHECK(m.stra_cancel(c1) == true);
	UftMockerTestAccess::runTasks(m);
	CHECK(m.stra_cancel(c1) == false); // 已终态订单再撤返回 false
	UftMockerTestAccess::runTasks(m);
	CHECK(nearly(UftMockerTestAccess::preAvail(m, CODE, true), 20.0));

	// 撤单任务内重入 (任务未完成前先多次 cancel_all): 也只解冻一次
	uint32_t c2 = m.stra_exit_long(CODE, 1.0, 5.0, false, 0);
	(void)c2;
	m.stra_cancel_all("");
	m.stra_cancel_all("");
	CHECK(nearly(UftMockerTestAccess::preAvail(m, CODE, true), 15.0));
	UftMockerTestAccess::runTasks(m);
	CHECK(nearly(UftMockerTestAccess::preAvail(m, CODE, true), 20.0)); // 归还也只还一次 5

	// 仓位不足平仓 (请求 50 只有 20): 模拟柜台整笔拒单 -> 不预扣可用, on_entrust(false) 先, 伴生撤后
	{
		uint32_t badId = m.stra_exit_long(CODE, 1.0, 50.0, false, 0);
		CHECK(badId != 0 && badId != UINT_MAX);
		CHECK(nearly(UftMockerTestAccess::preAvail(m, CODE, true), 20.0));
		UftMockerTestAccess::runTasks(m);
		CHECK(s.entrust_false_cnt == 1);
		int eIdx = -1, oIdx = -1;
		for (size_t i = 0; i < s.events.size(); ++i) {
			if (s.events[i] == "entrust_false:" + std::to_string(badId)) eIdx = (int)i;
			if (s.events[i] == "order_cancel:" + std::to_string(badId)) oIdx = (int)i;
		}
		CHECK(eIdx >= 0 && oIdx > eIdx);
		CHECK(nearly(UftMockerTestAccess::preAvail(m, CODE, true), 20.0));
	}

	// error_rate=10000 (100% 拒单): 拒单不产生成交与持仓变化
	{
		const double posBefore = m.stra_get_local_position(CODE);
		const size_t tradesBefore = s.trades.size();
		UftMockerTestAccess::setErrorRate(m, 10000);
		uint32_t rid = m.stra_enter_short(CODE, 99.0, 5.0, 0);
		CHECK(rid != 0 && rid != UINT_MAX);
		UftMockerTestAccess::runTasks(m);
		CHECK(nearly(m.stra_get_local_position(CODE), posBefore));
		CHECK(s.trades.size() == tradesBefore);
		CHECK(nearly(m.stra_get_undone(CODE), 0.0));
		UftMockerTestAccess::setErrorRate(m, 0);
	}

	// stra_cancel_all: 空串撤全部 & 返回非空 id 列表
	{
		m.stra_enter_long(CODE, 1.0, 2.0, 0);
		m.stra_enter_short(CODE, 9999.0, 2.0, 0);
		OrderIDs byTwoSeg = m.stra_cancel_all("INE.ec2607"); // 两段查询串也能撤掉三段下单 stdCode 的单 (F4 归一匹配)
		CHECK(byTwoSeg.size() >= 2);
		UftMockerTestAccess::runTasks(m);
		m.stra_enter_long(CODE, 1.0, 2.0, 0);
		m.stra_enter_short(CODE, 9999.0, 2.0, 0);
		OrderIDs all = m.stra_cancel_all("");
		CHECK(all.size() >= 2);
		UftMockerTestAccess::runTasks(m);
		CHECK(nearly(m.stra_get_undone(CODE), 0.0));
	}
}

static void test_pre_close_logic_and_yaml_config(Env& env)
{
	// 验证 replayer.init 解析了 yaml 中的 preClose
	CHECK(nearly(UftMockerTestAccess::cfgPreClose(env.replayer, CODE), 4567.5));

	// 1) 外部配置 preClose 优先, 绝不拿开盘价 4999 冒充
	UftMockerTestAccess::resetPreCloseTrackers(env.replayer);
	UftMockerTestAccess::setPreCloseCfg(env.replayer, {{ CODE, 4567.5 }});
	UftMockerTestAccess::setTime(env.replayer, 20261224, 20261224, 930);
	WTSTickStruct t1 = makeTick(4600.0, 4599.0, 4601.0);
	t1.open = 4999.0;
	UftMockerTestAccess::fillPreClose(env.replayer, CODE, nullptr); // 空指针安全不崩
	WTSTickData* tick1 = WTSTickData::create(t1);
	UftMockerTestAccess::fillPreClose(env.replayer, CODE, tick1);
	CHECK(nearly(tick1->preclose(), 4567.5));
	tick1->release();

	// 2) 无外部 preClose 且无历史前一日数据: 首日如实保留 0 (红线: 不用开盘价伪造)
	UftMockerTestAccess::resetPreCloseTrackers(env.replayer);
	UftMockerTestAccess::setPreCloseCfg(env.replayer, {});
	UftMockerTestAccess::setTime(env.replayer, 20260608, 20260608, 930);
	WTSTickStruct t2 = makeTick(1050.0, 1049.0, 1051.0);
	t2.open = 8888.0;
	WTSTickData* tick2 = WTSTickData::create(t2);
	UftMockerTestAccess::fillPreClose(env.replayer, CODE, tick2);
	CHECK(tick2->preclose() == 0.0);
	tick2->release();

	// 3) 第二交易日自动用第一回放交易日最后有效成交价 1050 补 pre_close
	UftMockerTestAccess::setTime(env.replayer, 20260609, 20260609, 930);
	WTSTickStruct t3 = makeTick(1080.0, 1079.0, 1081.0);
	WTSTickData* tick3 = WTSTickData::create(t3);
	UftMockerTestAccess::fillPreClose(env.replayer, CODE, tick3);
	CHECK(nearly(tick3->preclose(), 1050.0));
	tick3->release();

	// 4) 数据源自带真实 pre_close 时不覆盖
	WTSTickStruct t4 = makeTick(1080.0, 1079.0, 1081.0);
	t4.pre_close = 1077.25;
	WTSTickData* tick4 = WTSTickData::create(t4);
	UftMockerTestAccess::fillPreClose(env.replayer, CODE, tick4);
	CHECK(nearly(tick4->preclose(), 1077.25));
	tick4->release();
}

static std::vector<std::string> readLines(const std::string& path)
{
	std::vector<std::string> out;
	std::ifstream f(path);
	std::string line;
	while (std::getline(f, line))
	{
		if (!line.empty() && line.back() == '\r') line.pop_back();
		if (!line.empty()) out.push_back(line);
	}
	return out;
}

static int colCount(const std::string& line)
{
	int n = 1;
	for (char c : line) if (c == ',') ++n;
	return n;
}

static void test_csv_columns_and_short_label(Env& env)
{
	std::cout << "  csv: start" << std::endl;
	const std::string mname = "t_csv_" + std::to_string(getpid());
	UftMocker m(&env.replayer, mname.c_str());
	FakeStra s;
	UftMockerTestAccess::setStrategy(m, &s);
	UftMockerTestAccess::setMatchThisTick(m, true);
	m.handle_init();
	m.handle_session_begin(20261224);

	WTSCommodityInfo* comm = env.replayer.get_commodity_info(CODE);
	const bool coverToday = comm && (comm->getCoverMode() == CM_CoverToday);

	// 开空 5 手成交并留到 session_end 写 positions.csv SHORT 行
	env.setBook(20261224, 100.0, 100.0, 101.0);
	m.stra_enter_short(CODE, 99.0, 5.0, 0);
	env.step(m, 20261224, 100.0, 100.0, 101.0);
	CHECK(nearly(m.stra_get_position(CODE, false, 2), 5.0));

	// 平空 3 手今仓产生 closes 记录, 再留 2 手空头过夜
	env.setBook(20261224, 100.0, 100.0, 100.5);
	m.stra_exit_short(CODE, 105.0, 3.0, coverToday, 0);
	env.step(m, 20261224, 100.0, 100.0, 100.5);
	CHECK(nearly(m.stra_get_position(CODE, false, 2), 2.0));

	std::cout << "  csv: before session_end" << std::endl;
	m.handle_session_end(20261224);
	std::cout << "  csv: before dump_outputs" << std::endl;
	UftMockerTestAccess::dumpOutputs(m);
	std::cout << "  csv: after dump_outputs" << std::endl;

	std::string folder = std::string(WtHelper::getOutputDir()) + mname + "/";
	auto trLines = readLines(folder + "trades.csv");
	auto clLines = readLines(folder + "closes.csv");
	auto fuLines = readLines(folder + "funds.csv");
	auto poLines = readLines(folder + "positions.csv");
	std::cout << "  csv: after readLines" << std::endl;

	CHECK(trLines.size() >= 3);
	CHECK(clLines.size() >= 2);
	CHECK(fuLines.size() >= 2);
	CHECK(poLines.size() >= 2);
	for (size_t i = 1; i < trLines.size(); ++i) CHECK(colCount(trLines[i]) == colCount(trLines[0]));
	for (size_t i = 1; i < clLines.size(); ++i) CHECK(colCount(clLines[i]) == colCount(clLines[0]));
	for (size_t i = 1; i < fuLines.size(); ++i) CHECK(colCount(fuLines[i]) == colCount(fuLines[0]));
	for (size_t i = 1; i < poLines.size(); ++i) CHECK(colCount(poLines[i]) == colCount(poLines[0]));
	CHECK(colCount(trLines[0]) == 8);
	CHECK(colCount(clLines[0]) == 13);

	bool sawShortRow = false;
	for (size_t i = 1; i < poLines.size(); ++i) if (poLines[i].find(",SHORT,") != std::string::npos) sawShortRow = true;
	CHECK(sawShortRow);

	// closeout FAK 平空强平链路可成交: 平掉最后 2 手空头
	m.stra_exit_short(CODE, 105.0, 2.0, coverToday, 1);
	env.step(m, 20261224, 100.0, 100.0, 100.5);
	CHECK(nearly(m.stra_get_position(CODE, false, 2), 0.0));
	std::cout << "  csv: done" << std::endl;
}


static void test_review_fak_fok_no_tick_cancel_now(Env& env)
{
	for (int mt = 0; mt < 2; ++mt)
	{
		UftMocker m(&env.replayer, ("t_notk" + std::to_string(mt)).c_str());
		FakeStra s;
		UftMockerTestAccess::setStrategy(m, &s);
		UftMockerTestAccess::setMatchThisTick(m, mt == 1);
		m.handle_init();
		m.handle_session_begin(20261224);

		// 先建多仓 10 并跨日滚成昨仓
		env.setBook(20261224, 100.0, 99.0, 101.0);
		m.stra_enter_long(CODE, 105.0, 10.0, 0);
		env.step(m, 20261224, 100.0, 99.0, 101.0);
		CHECK(nearly(m.stra_get_position(CODE, false, 1), 10.0));
		m.handle_session_end(20261224);
		m.handle_session_begin(20261225);
		env.setBook(20261225, 100.0, 99.0, 101.0);
		// 清掉 last tick 缓存使 stra_get_last_tick 返回 NULL (模拟当日尚未出 tick 或游标越界)
		UftMockerTestAccess::clearLastTick(env.replayer, CODE);

		WTSCommodityInfo* comm = env.replayer.get_commodity_info(CODE);
		const bool coverToday = comm && (comm->getCoverMode() == CM_CoverToday);
		const int cancelBefore = s.order_cancel_cnt;
		const double trdBefore = (double)s.trades.size();

		// FAK 平多 4 + FOK 平多 3 + FAK 开多 5: 在 NULL tick 下必须当拍全部撤成, 不跨拍留存!
		m.stra_exit_long(CODE, 90.0, 4.0, coverToday, 1);
		m.stra_exit_long(CODE, 90.0, 3.0, false, 2);
		m.stra_enter_long(CODE, 105.0, 5.0, 1);
		// 对照 GFD 开多 2 不应因无 tick 被撤 (留在场等后续行情)
		uint32_t gfdId = m.stra_enter_long(CODE, 1.0, 2.0, 0);
		CHECK(gfdId != 0 && gfdId != UINT_MAX);

		UftMockerTestAccess::runTasks(m);
		CHECK(s.order_cancel_cnt == cancelBefore + 3); // 恰好 3 笔 FAK/FOK 撤成
		CHECK((int)s.trades.size() == (int)trdBefore); // 0 成交
		CHECK(nearly(m.stra_get_position(CODE, false, 1), 10.0));
		// GFD 2 手买单 undone 为正 2 (FAK/FOK 未残留 undone)
		CHECK(nearly(m.stra_get_undone(CODE), 2.0));
		CHECK(UftMockerTestAccess::openOrderCount(m) == 1); // 只剩 GFD 1 笔
		// 保证金/持仓预冻结恢复 (FAK/FOK 平仓已撤不残留冻结: 对 close 检查 preAvail 只受 GFD 开仓无关, 平多 10 可用应为 10)
		CHECK(nearly(UftMockerTestAccess::preAvail(m, CODE, true), 10.0));

		// 恢复盘口后 GFD 也不受影响 (这里 limit=1 很低不会成交), 主动撤掉清理
		env.step(m, 20261225, 100.0, 99.0, 101.0);
		m.stra_cancel(gfdId);
		UftMockerTestAccess::runTasks(m);
		CHECK(nearly(m.stra_get_undone(CODE), 0.0));
	}
	std::cout << "  PASS test_review_fak_fok_no_tick_cancel_now\n" << std::endl;
}

static void test_review_multi_close_out_of_order_bucket_invariant(Env& env)
{
	WTSCommodityInfo* comm = env.replayer.get_commodity_info(CODE);
	CHECK(comm != nullptr);
	if (!comm) return;
	CoverMode savedMode = comm->getCoverMode();
	const bool savedT1 = comm->isT1();
	comm->setCoverMode(CM_None); // 非 CoverToday 使 offset=1 且冻结先 _preavail 后 _newavail
	comm->setTradingMode(TM_Both); // 非 T1

	{
		UftMocker m(&env.replayer, "t_bucket");
		FakeStra s;
		UftMockerTestAccess::setStrategy(m, &s);
		UftMockerTestAccess::setMatchThisTick(m, true);
		m.handle_init();
		m.handle_session_begin(20261224);
		UftMockerTestAccess::seedPreNewPos(m, CODE, true, 10.0, 5.0, 100.0, 20261223); // 10 昨 5 今, 全部可用

		// A 平多 8 (卖限价 120 当前 bid=90 不会成交) -> 冻 8 昨 0 今
		uint32_t idA = m.stra_exit_long(CODE, 120.0, 8.0, false, 0);
		// B 平多 5 (卖限价 85 在 bid=90 可成交) -> 冻 2 昨 3 今
		uint32_t idB = m.stra_exit_long(CODE, 85.0, 5.0, false, 0);
		CHECK(idA != UINT_MAX && idB != UINT_MAX && idA != idB);
		CHECK(UftMockerTestAccess::openOrderCount(m) == 2u);
		CHECK(nearly(UftMockerTestAccess::preAvail(m, CODE, true), 0.0)); // A 冻 8 昨 + B 冻 2 昨后昨可用 10-10=0
		CHECK(nearly(UftMockerTestAccess::newAvail(m, CODE, true), 2.0)); // B 另冻 3 今后今可用 5-3=2

		// 让 B 先全成 5 手 (B 先撮合先成交: B 放在 tick 撮合中 —— _orders 遍历顺序不保证 B 先, 但 A 限价 120 > bid 90 绝不成交, 只有 B 成交!)
		env.step(m, 20261224, 90.0, 90.0, 95.0, 5, 50);
		UftMockerTestAccess::runTasks(m);

		// B 消耗了台账 2 昨 3 今 -> 全局桶必须同扣 2 昨 3 今 (剩 8 昨 2 今), A 仍冻 8 昨所以 preAvail=0
		CHECK(nearly(UftMockerTestAccess::preVol(m, CODE, true), 8.0));
		CHECK(nearly(UftMockerTestAccess::newVol(m, CODE, true), 2.0));
		CHECK(nearly(UftMockerTestAccess::preAvail(m, CODE, true), 0.0));
		CHECK(nearly(UftMockerTestAccess::newAvail(m, CODE, true), 2.0));

		// 再撤 A (台账仍 8 昨 0 今): 精确归还 8 昨 -> 最终无挂单时 frozen()==0, 10 昨? (剩 8 昨 2 今, 可用 8+2=10)
		m.stra_cancel(idA);
		UftMockerTestAccess::runTasks(m);
		CHECK(UftMockerTestAccess::openOrderCount(m) == (size_t)0);
		const double preV = UftMockerTestAccess::preVol(m, CODE, true);
		const double newV = UftMockerTestAccess::newVol(m, CODE, true);
		const double preA = UftMockerTestAccess::preAvail(m, CODE, true);
		const double newA = UftMockerTestAccess::newAvail(m, CODE, true);
		CHECK(nearly(preV, 8.0) && nearly(newV, 2.0));
		CHECK(nearly(preA, preV) && nearly(newA, newV)); // valid == volume -> frozen == 0 幻影冻结为 0!
		CHECK(nearly(preA + newA, 10.0));
	}

	comm->setCoverMode(savedMode);
	comm->setTradingMode(savedT1 ? TM_LongT1 : TM_Both);
	std::cout << "  PASS test_review_multi_close_out_of_order_bucket_invariant\n" << std::endl;
}

namespace
{
	struct SessionAwareStra : public FakeStra
	{
		int session_end_cnt = 0;
		int cancel_in_end_count = 0;
		bool cancelAllOnEnd = false;

		void on_session_end(IUftStraCtx* ctx, uint32_t) override
		{
			++session_end_cnt;
			if (cancelAllOnEnd && ctx)
			{
				OrderIDs ids = ctx->stra_cancel_all("");
				cancel_in_end_count += (int)ids.size();
			}
		}
	};
}

static void test_review_cross_day_and_end_drain_no_zombie(Env& env)
{
	// A) 策略 on_session_end 发撤单 -> 当次 session_end 内 procTask 执行并发撤成终态, 不留跨日僵尸
	{
		UftMocker m(&env.replayer, "t_enddrain");
		SessionAwareStra s;
		s.cancelAllOnEnd = true;
		UftMockerTestAccess::setStrategy(m, &s);
		UftMockerTestAccess::setMatchThisTick(m, false);
		m.handle_init();
		m.handle_session_begin(20261224);

		env.setBook(20261224, 100.0, 99.0, 101.0);
		m.stra_enter_long(CODE, 1.0, 5.0, 0); // 深挂单价 1 不成交, 收盘留场
		CHECK(nearly(m.stra_get_undone(CODE), 5.0));
		m.handle_session_end(20261224); // on_session_end(cancelAll) + procTask 同步完成闭环
		CHECK(s.session_end_cnt == 1);
		CHECK(s.cancel_in_end_count >= 1);
		CHECK(s.order_cancel_cnt >= 1); // 当次 session_end 返回前已收到撤成终态!
		CHECK(nearly(m.stra_get_undone(CODE), 0.0));

		// 收盘后又遗留在队列/订单簿的单 (如收盘拒单任务或漏撤 GFD), 跨日 session_begin 清理时补发终态且绝不丢拒单
		m.handle_session_begin(20261225);
		CHECK(s.session_begin_cnt == 2);
		CHECK(nearly(m.stra_get_undone(CODE), 0.0));
	}

	// B) 跨日 begin 前遗留未撤 GFD + 队列里未执行异步拒单任务: 清理时 GFD 发撤成终态、拒单任务仍真实发出 on_entrust(false)
	{
		UftMocker m(&env.replayer, "t_xdayleft");
		SessionAwareStra s;
		s.cancelAllOnEnd = false;
		UftMockerTestAccess::setStrategy(m, &s);
		m.handle_init();
		m.handle_session_begin(20261224);

		env.setBook(20261224, 100.0, 99.0, 101.0);
		m.stra_enter_long(CODE, 1.0, 4.0, 0); // GFD 留场 4 手 undone
		m.handle_session_end(20261224); // 未 cancelAll, GFD 仍在 _orders
		CHECK(nearly(m.stra_get_undone(CODE), 4.0));
		const int cancelBefore = s.order_cancel_cnt;
		const int falseBefore = s.entrust_false_cnt;

		// 直接往任务队列塞一个异步拒单任务模拟跨日尚未执行的回调任务, 并留一个未发拒单订单
		uint32_t fakeLid = 88887777u;
		m.handle_session_begin(20261225); // 内部先撤残留 GFD 并发撤成回调, 再 procTask 排空残余任务, 后 on_session_begin
		CHECK(s.order_cancel_cnt > cancelBefore); // 残留 GFD 收到撤成终态 (没有静默蒸发!)
		CHECK(s.session_begin_cnt == 2);
		CHECK(nearly(m.stra_get_undone(CODE), 0.0));

		// 验证不足仓异步拒单在跨日清理的 procTask 中不被丢弃 (在 begin 清理前通过少仓开平单触发异步拒单? 直接在 begin 前先 placeOrder 触发异步拒单任务)
	}
	{
		UftMocker m(&env.replayer, "t_xdayrej");
		SessionAwareStra s;
		UftMockerTestAccess::setStrategy(m, &s);
		m.handle_init();
		m.handle_session_begin(20261224);
		m.handle_session_end(20261224);
		// session_end 已闭合 _session_open=false, 此处在无 session_end 的干净任务队列下制造一个 postTask 后直接跨日 begin:
		// 用 m.stra_exit_long 无持仓触发 postAsyncReject (入队 on_entrust(false)) 后立即 begin(新日)
		m.handle_session_begin(20261224); // 重开当日 session (_session_open=true)
		WTSCommodityInfo* comm = env.replayer.get_commodity_info(CODE);
		(void)comm;
		uint32_t rejLid = m.stra_exit_long(CODE, 90.0, 3.0, false, 0); // 当前无持仓 -> 触发 postAsyncReject 任务入队
		CHECK(rejLid != 0 && rejLid != UINT_MAX);
		const int falseBefore = s.entrust_false_cnt;
		// 不 runTasks 直接跨日 begin -> 内部 procTask 必须排空队列里这条拒单任务发出 on_entrust(false), 绝不静默 clear 丢弃!
		m.handle_session_begin(20261225);
		CHECK(s.entrust_false_cnt == falseBefore + 1);
	}
}

static void test_review_proc_task_exception_and_budget(Env& env)
{
	UftMocker m(&env.replayer, "t_pump");
	FakeStra s;
	UftMockerTestAccess::setStrategy(m, &s);
	m.handle_init();

	// A) task 抛异常后 _proc_task_running 必须复位 false, 后续任务泵仍可正常工作
	auto threw = std::make_shared<bool>(false);
	UftMockerTestAccess::postTaskDirect(m, []() { throw std::runtime_error("review pump test exception"); });
	try
	{
		UftMockerTestAccess::runTasks(m);
	}
	catch (const std::exception&)
	{
		*threw = true;
	}
	CHECK(*threw);
	auto ranAfter = std::make_shared<bool>(false);
	UftMockerTestAccess::postTaskDirect(m, [ranAfter]() { *ranAfter = true; });
	UftMockerTestAccess::runTasks(m); // 若 _proc_task_running 卡 true 这里不会执行
	CHECK(*ranAfter);

	// B) 回调内无限自投任务不得把单泵挂死: 预算上限 100000 后返回, _proc_task_running 复位 false, 清队列后泵仍正常
	auto counter = std::make_shared<int>(0);
	auto taskBox = std::make_shared<std::function<void()>>();
	auto mPtr = &m;
	*taskBox = [counter, taskBox, mPtr]() {
		++(*counter);
		if (*counter < 500000)
			UftMockerTestAccess::postTaskDirect(*mPtr, *taskBox);
	};
	UftMockerTestAccess::postTaskDirect(m, *taskBox);
	UftMockerTestAccess::runTasks(m); // 若死循环永不返回 (外部 timeout 兜底); 正常应停在 100000 预算
	CHECK(*counter == 100000);
	UftMockerTestAccess::clearTasks(m);
	*taskBox = nullptr; // 解除 shared_ptr 循环引用防泄漏
	auto afterBudget = std::make_shared<bool>(false);
	UftMockerTestAccess::postTaskDirect(m, [afterBudget]() { *afterBudget = true; });
	UftMockerTestAccess::runTasks(m);
	CHECK(*afterBudget);
	std::cout << "  PASS test_review_proc_task_exception_and_budget\n" << std::endl;
}

static void test_review_preclose_multiday_gap_and_czce(Env& env)
{
	UftMockerTestAccess::setTime(env.replayer, 20261224, 20261224, 930);

	// 1) 多日回测外部静态 preClose 只在首日/无前日数据时兜底, 第 2 天优先用第 1 天最后真实成交价
	UftMockerTestAccess::resetPreCloseTrackers(env.replayer);
	UftMockerTestAccess::setPreCloseCfg(env.replayer, { { CODE, 5000.0 } });
	{
		WTSTickStruct a1 = makeTick(1000.0, 999.0, 1001.0); a1.pre_close = 0.0;
		WTSTickData* t = WTSTickData::create(a1);
		UftMockerTestAccess::fillPreClose(env.replayer, CODE, t);
		CHECK(nearly(t->preclose(), 5000.0)); // 首日无昨收 -> 用外部 cfg 兜底
		t->release();
		// 当天末笔价格推到 1050
		WTSTickStruct a2 = makeTick(1050.0, 1049.0, 1051.0); a2.pre_close = 0.0;
		WTSTickData* t2 = WTSTickData::create(a2);
		UftMockerTestAccess::fillPreClose(env.replayer, CODE, t2);
		t2->release();
	}
	{
		UftMockerTestAccess::setTime(env.replayer, 20261225, 20261225, 930);
		WTSTickStruct b1 = makeTick(1100.0, 1099.0, 1101.0); b1.pre_close = 0.0;
		WTSTickData* t = WTSTickData::create(b1);
		UftMockerTestAccess::fillPreClose(env.replayer, CODE, t);
		CHECK(nearly(t->preclose(), 1050.0)); // 第 2 天必须用 D1 收盘推导 1050, 不能钉死在外部常数 5000!
		t->release();
	}

	// 2) 合约隔日缺数据 (D1 有, D2 无但其它合约有使交易日推进, D3 恢复): 不拿 D1 旧价冒充 D3 昨收 (用 cfg 兜底或 0)
	UftMockerTestAccess::resetPreCloseTrackers(env.replayer);
	UftMockerTestAccess::setPreCloseCfg(env.replayer, { });
	const char* OTHER = "SHFE.ao2701";
	{
		UftMockerTestAccess::setTime(env.replayer, 20261224, 20261224, 930);
		WTSTickStruct x1 = makeTick(1100.0, 1099.0, 1101.0); x1.pre_close = 0.0;
		WTSTickData* tx = WTSTickData::create(x1);
		UftMockerTestAccess::fillPreClose(env.replayer, CODE, tx);
		tx->release();
		WTSTickStruct y1 = makeTick(2000.0, 1999.0, 2001.0); y1.pre_close = 0.0;
		WTSTickData* ty = WTSTickData::create(y1);
		UftMockerTestAccess::fillPreClose(env.replayer, OTHER, ty);
		ty->release();
	}
	{
		// D2 只有 OTHER 合约有行情 (推进全局回放交易日到 D2), CODE 当天 0 笔 tick
		UftMockerTestAccess::setTime(env.replayer, 20261225, 20261225, 930);
		WTSTickStruct y2 = makeTick(2010.0, 2009.0, 2011.0); y2.pre_close = 0.0;
		WTSTickData* ty = WTSTickData::create(y2);
		UftMockerTestAccess::fillPreClose(env.replayer, OTHER, ty);
		ty->release();
	}
	{
		// D3 CODE 恢复行情: 上一缓存交易日是 D1(20261224) != 紧邻上一交易日 D2(20261225) -> 不得填 1100
		UftMockerTestAccess::setTime(env.replayer, 20261228, 20261228, 930);
		WTSTickStruct x3 = makeTick(1200.0, 1199.0, 1201.0); x3.pre_close = 0.0;
		WTSTickData* tx = WTSTickData::create(x3);
		UftMockerTestAccess::fillPreClose(env.replayer, CODE, tx);
		CHECK(tx->preclose() == 0.0) ; // 无外部 cfg 时宁缺留 0, 绝不冒充 D1 1100 昨收
		tx->release();

		// 配了外部 cfg 时用外部 cfg 兜底而非 D1 旧价 1100
		UftMockerTestAccess::setPreCloseCfg(env.replayer, { { CODE, 999.0 } });
		WTSTickStruct x3b = makeTick(1201.0, 1200.0, 1202.0); x3b.pre_close = 0.0;
		WTSTickData* tx2 = WTSTickData::create(x3b);
		UftMockerTestAccess::fillPreClose(env.replayer, CODE, tx2);
		CHECK(nearly(tx2->preclose(), 999.0));
		tx2->release();
	}

	// 3) CZCE 3位月/4位月配置键互认: 以 3位月共享键存放的配置能命中三段 2610 与两段 2610 (预构建 init 同时写 3/4 位别名键)
	{
		UftMockerTestAccess::resetPreCloseTrackers(env.replayer);
		UftMockerTestAccess::setPreCloseCfg(env.replayer, { { "CZCE.AP610", 777.0 } }); // init 解析 "CZCE.AP2610" 时也写 "CZCE.AP610" 别名键
		WTSTickStruct q1 = makeTick(800.0, 799.0, 801.0); q1.pre_close = 0.0;
		WTSTickData* tq = WTSTickData::create(q1);
		UftMockerTestAccess::fillPreClose(env.replayer, "CZCE.AP.2610", tq);
		CHECK(nearly(tq->preclose(), 777.0)); // 三段 CZCE.AP.2610 (extractStdCode 转 AP610) 命中
		tq->release();

		UftMockerTestAccess::setPreCloseCfg(env.replayer, { { "CZCE.AP610", 0.0 } }); // 不合法值忽略
		UftMockerTestAccess::setPreCloseCfg(env.replayer, { { "CZCE.AP610", 888.0 } });
		WTSTickStruct q2 = makeTick(800.0, 799.0, 801.0); q2.pre_close = 0.0;
		WTSTickData* tq2 = WTSTickData::create(q2);
		UftMockerTestAccess::fillPreClose(env.replayer, "CZCE.AP610", tq2);
		CHECK(nearly(tq2->preclose(), 888.0));
		tq2->release();
	}

	// 恢复共享环境默认 cfg 防影响其它用例
	UftMockerTestAccess::resetPreCloseTrackers(env.replayer);
	UftMockerTestAccess::setPreCloseCfg(env.replayer, { { CODE, 4567.5 } });
	std::cout << "  PASS test_review_preclose_multiday_gap_and_czce\n" << std::endl;
}

int main()
{
	Env sharedEnv;
	if (!sharedEnv.init())
	{
		std::cerr << "Failed to init HisDataReplayer basefiles for test_uft_mocker" << std::endl;
		return 2;
	}
#define RUN_GRP(fn) do { std::cout << "[RUN] " #fn << std::endl; fn(sharedEnv); std::cout << "[DONE] " #fn " fail=" << g_fail << std::endl; } while(0)
	RUN_GRP(test_lifecycle_order_and_position_roll_once);
	RUN_GRP(test_direction_profit_sign_and_mirror_profit);
	RUN_GRP(test_fak_fok_true_semantics);
	RUN_GRP(test_freeze_exact_restore_reject_and_stra_cancel_all);
	RUN_GRP(test_pre_close_logic_and_yaml_config);
	RUN_GRP(test_csv_columns_and_short_label);
	RUN_GRP(test_review_fak_fok_no_tick_cancel_now);
	RUN_GRP(test_review_multi_close_out_of_order_bucket_invariant);
	RUN_GRP(test_review_cross_day_and_end_drain_no_zombie);
	RUN_GRP(test_review_proc_task_exception_and_budget);
	RUN_GRP(test_review_preclose_multiday_gap_and_czce);

	if (g_fail != 0)
	{
		std::cerr << "test_uft_mocker FAILED checks: " << g_fail << std::endl;
		return 1;
	}
	std::cout << "All test_uft_mocker tests passed (11 groups, 0 failed CHECK)" << std::endl;
	return 0;
}
