/*!
 * \file UftMocker.cpp
 * \project	WonderTrader
 *
 * \author Wesley
 * \date 2020/03/30
 * 
 * \brief 
 */
#include "UftMocker.h"
#include "WtHelper.h"

#include <stdarg.h>
#include <cmath>
#include <algorithm>

#include <boost/filesystem.hpp>

#include "../Includes/WTSVariant.hpp"
#include "../Includes/WTSContractInfo.hpp"
#include "../Share/decimal.h"
#include "../Share/TimeUtils.hpp"
#include "../Share/StrUtil.hpp"

#include "../WTSTools/WTSLogger.h"

extern uint32_t makeBtLocalOrderID();

const char* OFFSET_NAMES[] =
{
	"OPEN",
	"CLOSE",
	"CLOSET"
};


extern uint32_t genRand(uint32_t maxVal = 10000);

inline uint32_t makeUftCtxId()
{
	static std::atomic<uint32_t> _auto_context_id{ 7000 };
	return _auto_context_id.fetch_add(1);
}

UftMocker::UftMocker(HisDataReplayer* replayer, const char* name)
	: IUftStraCtx(name)
	, _replayer(replayer)
	, _strategy(NULL)
	, _use_newpx(false)
	, _error_rate(0)
	, _match_this_tick(false)
{
	_context_id = makeUftCtxId();
}


UftMocker::~UftMocker()
{
	// F4: 先清残留任务与挂单, 再在策略工厂存活期内删除策略实例 (成员 _factory 析构随后才销毁工厂与卸载模块)
	{
		std::lock_guard<std::mutex> lk(_mtx);
		_tasks = std::queue<Task>();
	}
	if (_strategy && _owns_strategy && _factory._fact)
		_factory._fact->deleteStrategy(_strategy);
	_strategy = NULL;
}


void UftMocker::procTask()
{
	// 非重入 FIFO 任务泵 + 复核加固:
	// 1) _proc_task_running 在 _mtx 锁内检查/置位 (消跨线程数据竞争);
	// 2) 异常路径必复位 _proc_task_running=false (原裸 bool 在 task() 抛异常时永久卡 true 导致任务泵永久失效);
	// 3) 单泵硬预算 100000 步, 防「撤单回调内无限重报 FAK」单拍死循环挂死回测; 超限保留剩余任务下轮泵继续处理 (不丢弃拒单)。
	{
		std::lock_guard<std::mutex> lk(_mtx);
		if (_proc_task_running)
			return;
		_proc_task_running = true;
	}

	try
	{
		size_t budget = 100000;
		while (budget-- > 0)
		{
			Task task;
			{
				std::lock_guard<std::mutex> lk(_mtx);
				if (_tasks.empty())
					break;
				task = std::move(_tasks.front());
				_tasks.pop();
			}
			if (task)
				task();
		}
		bool overBudget = false;
		{
			std::lock_guard<std::mutex> lk(_mtx);
			_proc_task_running = false;
			overBudget = !_tasks.empty();
		}
		if (overBudget)
			log_error("UftMocker procTask hit single-pump budget limit (100000), remaining tasks deferred to next pump to prevent infinite loop");
	}
	catch (...)
	{
		std::lock_guard<std::mutex> lk(_mtx);
		_proc_task_running = false;
		throw;
	}
}

void UftMocker::postTask(Task task)
{
	std::lock_guard<std::mutex> lk(_mtx);
	_tasks.push(std::move(task));
}

bool UftMocker::init_uft_factory(WTSVariant* cfg)
{
	if (cfg == NULL)
		return false;

	const char* module = cfg->getCString("module");
	
	_use_newpx = cfg->getBoolean("use_newpx");
	_error_rate = cfg->getUInt32("error_rate");
	_match_this_tick = cfg->getBoolean("match_this_tick");

	log_info("UFT match params: use_newpx-{}, error_rate-{}, match_this_tick-{}", _use_newpx, _error_rate, _match_this_tick);

	DllHandle hInst = DLLHelper::load_library(module);
	if (hInst == NULL)
		return false;

	FuncCreateUftStraFact creator = (FuncCreateUftStraFact)DLLHelper::get_symbol(hInst, "createStrategyFact");
	if (creator == NULL)
	{
		DLLHelper::free_library(hInst);
		return false;
	}

	_factory._module_inst = hInst;
	_factory._module_path = module;
	_factory._creator = creator;
	_factory._remover = (FuncDeleteUftStraFact)DLLHelper::get_symbol(hInst, "deleteStrategyFact");
	if (_factory._remover == NULL)
	{
		DLLHelper::free_library(hInst);
		_factory._module_inst = NULL;
		return false;
	}
	_factory._fact = _factory._creator();
	if (_factory._fact == NULL)
		return false;

	WTSVariant* cfgStra = cfg->get("strategy");
	if(cfgStra)
	{
		_strategy = _factory._fact->createStrategy(cfgStra->getCString("name"), "uft");
		if (_strategy == NULL)
			return false;
		_owns_strategy = true;
		_strategy->init(cfgStra->get("params"));
	}
	return true;
}

void UftMocker::handle_tick(const char* stdCode, WTSTickData* curTick, uint32_t pxType)
{
	on_tick(stdCode, curTick);
}

void UftMocker::handle_order_detail(const char* stdCode, WTSOrdDtlData* curOrdDtl)
{
	on_order_detail(stdCode, curOrdDtl);
}

void UftMocker::handle_order_queue(const char* stdCode, WTSOrdQueData* curOrdQue)
{
	on_order_queue(stdCode, curOrdQue);
}

void UftMocker::handle_transaction(const char* stdCode, WTSTransData* curTrans)
{
	on_transaction(stdCode, curTrans);
}

void UftMocker::handle_bar_close(const char* stdCode, const char* period, uint32_t times, WTSBarStruct* newBar)
{
	on_bar(stdCode, period, times, newBar);
}

void UftMocker::handle_init()
{
	// F4: 与实盘一致 —— 初始化阶段只触发 on_init; on_session_begin / 持仓回放 / on_channel_ready 在交易日 session_begin 依次触发
	on_init();
}

void UftMocker::handle_schedule(uint32_t uDate, uint32_t uTime)
{
	//on_schedule(uDate, uTime);
}

void UftMocker::handle_session_begin(uint32_t curTDate)
{
	on_session_begin(curTDate);
}

void UftMocker::handle_session_end(uint32_t curTDate)
{
	on_session_end(curTDate);
}

void UftMocker::handle_replay_done()
{
	dump_outputs();

	this->on_bactest_end();
}

void UftMocker::on_bar(const char* stdCode, const char* period, uint32_t times, WTSBarStruct* newBar)
{
	if (_strategy)
		_strategy->on_bar(this, stdCode, period, times, newBar);
}

namespace
{
	static inline bool uftValidLocalId(uint32_t id) { return id != 0u && id != UINT32_MAX; }

	// F4: 归一合约比较 (支持 EXCH.CODE / EXCH.pid.CODE / 裸 CODE 匹配, 修复 stra_cancel_all 三段码/两段码失配与空串非全撤)
	static bool uftCodeMatches(const char* ordCode, const char* query)
	{
		if (!ordCode || !query)
			return false;
		if (query[0] == '\0')
			return true; // 空串 = 全部
		if (strcmp(ordCode, query) == 0)
			return true;
		auto splitParts = [](const char* s, std::string& exchg, std::string& pid, std::string& bare) {
			std::string str(s);
			size_t fd = str.find('.');
			size_t ld = str.rfind('.');
			pid.clear();
			if (fd == std::string::npos || fd == 0) { exchg.clear(); bare = str; }
			else
			{
				exchg = str.substr(0, fd);
				bare = str.substr(ld + 1);
				if (ld > fd) pid = str.substr(fd + 1, ld - fd - 1);
			}
		};
		std::string e1, p1, b1, e2, p2, b2;
		splitParts(ordCode, e1, p1, b1);
		splitParts(query, e2, p2, b2);
		if (b1 != b2)
			return false;
		// 复核修正: 两串都是三段码时须同时匹配中间品种段, 防 SHFE.rb.2510 与 SHFE.ag.2510 末段纯数字月份相同而跨品种误匹配
		if (!p1.empty() && !p2.empty() && p1 != p2)
			return false;
		return (e1.empty() || e2.empty() || e1 == e2);
	}
}

void UftMocker::on_tick(const char* stdCode, WTSTickData* newTick)
{
	if (!newTick)
		return;
	{
		StdLocker<StdRecurMutex> lk(_mtx_control);
		_price_map[stdCode] = newTick->price();
		update_dyn_profit(stdCode, newTick);

		// procOrder 内部自行按 key 安全管理终态移除与解冻, 外层只遍历下单时快照的 localid 列表 (绝不持 map 迭代器/引用跨回调)
		auto matchExistingOrders = [this]() {
			OrderIDs ids;
			{
				StdLocker<StdRecurMutex> lock(_mtx_ords);
				ids.reserve(_orders.size());
				for (auto it = _orders.begin(); it != _orders.end(); ++it)
					ids.emplace_back(it->first);
			}
			for (uint32_t localid : ids)
				procOrder(localid);
		};

		//如果开启了同tick撮合，则先触发策略的ontick，再处理订单
		//如果没开启同tick撮合，则先处理订单，再触发策略的ontick
		if(_match_this_tick)
		{
			on_tick_updated(stdCode, newTick);
			// procTask 先执行本 tick 产生的撤单与 FAK/FOK 立即撮合任务, 再撮合其余在场 GFD 订单
			procTask();
			matchExistingOrders();
		}
		else
		{
			// 非同拍撮合: 只撮合本 tick 之前已在场的 GFD 订单 (先快照 id, 回调内新单不在本快照内)
			matchExistingOrders();
			on_tick_updated(stdCode, newTick);
			// 撮合/撤单/FAK 任务在策略 on_tick 发单函数返回后执行 (OrderRouter 已完成 localid 登记, 绝无先发后登丢回调)
			procTask();
		}
	}
}

void UftMocker::on_tick_updated(const char* stdCode, WTSTickData* newTick)
{
	auto it = _tick_subs.find(stdCode);
	if (it == _tick_subs.end())
		return;

	if (_strategy)
		_strategy->on_tick(this, stdCode, newTick);
}

void UftMocker::on_order_queue(const char* stdCode, WTSOrdQueData* newOrdQue)
{
	on_ordque_updated(stdCode, newOrdQue);
}

void UftMocker::on_ordque_updated(const char* stdCode, WTSOrdQueData* newOrdQue)
{
	if (_strategy)
		_strategy->on_order_queue(this, stdCode, newOrdQue);
}

void UftMocker::on_order_detail(const char* stdCode, WTSOrdDtlData* newOrdDtl)
{
	on_orddtl_updated(stdCode, newOrdDtl);
}

void UftMocker::on_orddtl_updated(const char* stdCode, WTSOrdDtlData* newOrdDtl)
{
	if (_strategy)
		_strategy->on_order_detail(this, stdCode, newOrdDtl);
}

void UftMocker::on_transaction(const char* stdCode, WTSTransData* newTrans)
{
	on_trans_updated(stdCode, newTrans);
}

void UftMocker::on_trans_updated(const char* stdCode, WTSTransData* newTrans)
{
	if (_strategy)
		_strategy->on_transaction(this, stdCode, newTrans);
}

uint32_t UftMocker::id()
{
	return _context_id;
}

void UftMocker::on_init()
{
	if (_strategy)
		_strategy->on_init(this);
}

void UftMocker::on_session_begin(uint32_t curTDate)
{
	// 复核修正 (P1-6 / P2-4): 仓位今昨滚动按交易日去重, 策略 session 回调按 begin/end 严格配对, 两者解耦:
	// - 同交易日重复 begin (如任务回放路径) 不重复滚仓位, 也不吞配对回调导致策略停在 CLOSEOUT;
	// - 跨日清理旧挂单时对每个存活单发 cancelOrderNow 终态回调 (绝不静默 _orders.clear() 让 quoter/router 留僵尸单),
	//   随后先 procTask 排空残余异步任务 (含未发出的异步拒单 on_entrust(false), 绝不丢弃任务队列)。
	const bool sameOpenSession = (_session_open && curTDate == _active_session_tdate);
	if (_session_open && !sameOpenSession)
		on_session_end(_active_session_tdate); // 开启新交易日前先收尾上一未闭合 session (兼容未显式 end 直接 begin(新日) 的序列)

	if (!_has_rolled || curTDate != _last_rolled_tdate)
	{
		_has_rolled = true;
		_last_rolled_tdate = curTDate;

		// 1) 快照当前全部未成交单并逐单撤成终态 (先 erase 后发回调由 cancelOrderNow 保证, 不持锁跨回调)
		std::vector<uint32_t> openIds;
		{
			StdLocker<StdRecurMutex> lock(_mtx_ords);
			openIds.reserve(_orders.size());
			for (const auto& kv : _orders)
				openIds.push_back(kv.first);
		}
		for (uint32_t id : openIds)
			cancelOrderNow(id);

		// 2) 排空队列里残余任务 (使已入队的异步拒单 on_entrust(false) 真实发出, 不静默蒸发)
		procTask();

		// 3) 无条件今昨滚动 (含 T+1/非 T+1, 清理完旧挂单后可用量重置一致)
		for (auto& it : _pos_map)
		{
			PosItem* items[2] = { &it.second._long, &it.second._short };
			for (PosItem* p : items)
			{
				p->_prevol += p->_newvol;
				p->_newvol = 0;
				p->_preavail = p->_prevol;
				p->_newavail = 0;
			}
		}
	}

	// 4) 生命周期顺序对齐实盘: 同一未闭合 session 重复 begin 不重复回调策略 (与既有 test_lifecycle 契约一致), 跨日或 session_end 后重开则正常下发
	if (!sameOpenSession && _strategy)
	{
		_strategy->on_session_begin(this, curTDate);

		struct PosSnap { std::string code; bool isLong; double prevol, preavail, newvol, newavail; };
		std::vector<PosSnap> snaps;
		for (const auto& kv : _pos_map)
		{
			if (kv.second._long.volume() > 1e-9)
				snaps.push_back({ kv.first, true, kv.second._long._prevol, kv.second._long._preavail, kv.second._long._newvol, kv.second._long._newavail });
			if (kv.second._short.volume() > 1e-9)
				snaps.push_back({ kv.first, false, kv.second._short._prevol, kv.second._short._preavail, kv.second._short._newvol, kv.second._short._newavail });
		}
		for (const auto& s : snaps)
			_strategy->on_position(this, s.code.c_str(), s.isLong, s.prevol, s.preavail, s.newvol, s.newavail);

		on_channel_ready();
	}
	if (!sameOpenSession)
	{
		_session_open = true;
		_active_session_tdate = curTDate;
	}
}

void UftMocker::on_session_end(uint32_t curTDate)
{
	if (!_session_open)
		return;
	_session_open = false; // 先置未开启防回调内重入 session_end 死循环

	// 复核修正 (P1-6): 先让策略执行 on_session_end (内部 quoter->cancelAll / 收盘平仓 FAK 等会向任务队列 postTask),
	// 再 procTask 把这些撤单/FAK/拒单任务真正执行完并回调策略终态, 最后才落盘 CSV! (原顺序先 procTask 后 on_session_end 导致收盘动作滞留跨日丢弃)
	if (_strategy)
		_strategy->on_session_end(this, curTDate);
	procTask();

	// 汇总当前持仓浮动盈亏写入资金统计, 修 funds.csv positionprofit 列恒 0 的问题
	double totalDynProfit = 0.0;
	for (auto& kv : _pos_map)
		totalDynProfit += kv.second._long._dynprofit + kv.second._short._dynprofit;
	_fund_info._total_dynprofit = totalDynProfit;

	uint32_t curDate = curTDate;

	for (auto it = _pos_map.begin(); it != _pos_map.end(); it++)
	{
		const char* stdCode = it->first.c_str();
		const PosInfo& pInfo = it->second;

		if (!decimal::eq(pInfo._long.volume(), 0.0))
			_pos_logs << fmt::format("{},{},LONG,{},{:.2f},{:.2f}\n", curTDate, stdCode, pInfo._long.volume(), pInfo._long._closeprofit, pInfo._long._dynprofit);

		if (!decimal::eq(pInfo._short.volume(), 0.0))
			_pos_logs << fmt::format("{},{},SHORT,{},{:.2f},{:.2f}\n", curTDate, stdCode, pInfo._short.volume(), pInfo._short._closeprofit, pInfo._short._dynprofit);
	}

	_fund_logs << fmt::format("{},{:.2f},{:.2f},{:.2f},{:.2f}\n", curDate,
		_fund_info._total_profit, _fund_info._total_dynprofit,
		_fund_info._total_profit + _fund_info._total_dynprofit - _fund_info._total_fees, _fund_info._total_fees);
}

double UftMocker::stra_get_undone(const char* stdCode)
{
	if (!stdCode || !*stdCode)
		return 0.0;
	double ret = 0;
	StdLocker<StdRecurMutex> lock(_mtx_ords);
	for (auto it = _orders.begin(); it != _orders.end(); it++)
	{
		const OrderInfo& ordInfo = it->second;
		if (uftCodeMatches(ordInfo._code, stdCode)) // 复核修正: 与 stra_cancel_all 统一归一匹配口径
		{
			// F4: 修复 `ordInfo._left * ordInfo._isLong ? 1 : -1` 优先级 bug (原表达式按 bool 每单只加 ±1);
			// 且按真实买卖方向判正负 (平多 _isLong=true 实为卖出应计负), 遵循 IUftStraCtx「买正卖负」契约
			const bool isBuyOrder = (ordInfo._isLong == (ordInfo._offset == 0));
			ret += ordInfo._left * (isBuyOrder ? 1.0 : -1.0);
		}
	}

	return ret;
}

bool UftMocker::stra_cancel(uint32_t localid)
{
	if (!uftValidLocalId(localid))
		return false;
	{
		StdLocker<StdRecurMutex> lock(_mtx_ords);
		if (_orders.find(localid) == _orders.end())
			return false; // F4: 未知/已终结 localid 如实返回 false (原恒返回 true)
	}
	// 撤单任务幂等: cancelOrderNow 内部先查 _orders, 只有真正撤掉的那次才解冻并发撤单终态回调
	postTask([this, localid]() { cancelOrderNow(localid); });
	return true;
}

OrderIDs UftMocker::stra_cancel_all(const char* stdCode)
{
	OrderIDs ret;
	{
		StdLocker<StdRecurMutex> lock(_mtx_ords);
		for (auto it = _orders.begin(); it != _orders.end(); it++)
		{
			const OrderInfo& ordInfo = it->second;
			if (uftCodeMatches(ordInfo._code, stdCode))
				ret.emplace_back(it->first);
		}
	}
	for (uint32_t id : ret)
		stra_cancel(id); // postTask 内部去重幂等, 重复撤同一 id 不会重复解冻
	return ret;
}

bool UftMocker::cancelOrderNow(uint32_t localid)
{
	OrderInfo ord;
	{
		StdLocker<StdRecurMutex> lock(_mtx_ords);
		auto it = _orders.find(localid);
		if (it == _orders.end())
			return false;
		ord = it->second;
		// 先从订单簿移除再发回调 —— 回调内策略若再调 stra_cancel/stra_cancel_all 查询本 id 已不在场, 绝无迭代器/引用跨回调失效
		_orders.erase(it);
	}

	if (ord._offset != 0)
	{
		PosItem& pItem = ord._isLong ? _pos_map[ord._code]._long : _pos_map[ord._code]._short;
		pItem._preavail = std::min(pItem._prevol, pItem._preavail + ord._frozen_pre);
		pItem._newavail = std::min(pItem._newvol, pItem._newavail + ord._frozen_new);
	}

	const std::string codeCopy(ord._code);
	log_debug("Order {} canceled, action: {} {} @ {}({})", ord._localid, OFFSET_NAMES[ord._offset], ord._isLong ? "long" : "short", ord._total, ord._left);
	// 与实盘 onPushOrder 一致: leftQty 传未成交剩余手数 (isCanceled=true 标志撤成终态)
	on_order(localid, codeCopy.c_str(), ord._isLong, ord._offset, ord._total, ord._left, ord._price, true);
	return true;
}

uint32_t UftMocker::placeOrder(const char* stdCode, double price, double qty, bool isPosLong, uint32_t offsetHint, bool isToday, int flag)
{
	if (!stdCode || !*stdCode || !std::isfinite(qty) || !std::isfinite(price) || decimal::le(qty, 0))
	{
		log_error("Entrust error: invalid code/qty ({}, {})", stdCode ? stdCode : "", qty);
		return UINT_MAX; // 与实盘 TraderAdapter::doEntrust 本地校验失败返回 UINT_MAX 对齐
	}

	WTSCommodityInfo* commInfo = _replayer->get_commodity_info(stdCode);
	if (commInfo == NULL)
	{
		log_error("Cannot find corresponding commodity info of {}", stdCode);
		return UINT_MAX;
	}

	const uint32_t normFlag = (flag < 0) ? 0u : (uint32_t)flag; // 0-GFD, 1-FAK, 2-FOK
	uint32_t offset = 0;
	if (offsetHint != 0)
		offset = (commInfo->getCoverMode() == CM_CoverToday && isToday) ? 2u : 1u;

	const uint32_t localid = makeBtLocalOrderID();
	const std::string codeCopy(stdCode);

	auto postAsyncReject = [&](const char* reason) {
		// 模拟柜台异步拒单 (与实盘一致: on_entrust(false) 先到, 伴生 on_order(isCanceled=true) 后到, 且 leftQty=未成交量):
		// 通过 postTask 延后到本 tick 任务泵执行 —— 此时 placeOrder 已返回 localid, 策略 OrderRouter 已完成 track 登记, 拒单链完整闭环!
		const double q0 = qty, p0 = price;
		const uint32_t off0 = offset;
		postTask([this, localid, codeCopy, isPosLong, off0, q0, p0, reasonStr = std::string(reason)]() {
			on_entrust(localid, codeCopy.c_str(), false, reasonStr.c_str());
			on_order(localid, codeCopy.c_str(), isPosLong, off0, q0, q0, p0, true);
		});
	};

	// error_rate 在下单受理时只掷骰一次 (原在 procOrder 每 tick 重掷导致活单每拍都有概率暴毙)
	if (_error_rate > 0 && genRand(10000) < _error_rate)
	{
		log_info("Simulated broker reject for order {} ({})", localid, stdCode);
		postAsyncReject("simulated reject by error_rate");
		return localid;
	}

	double frozenPre = 0.0, frozenNew = 0.0;
	if (offset != 0)
	{
		// 平仓冻结前校验可平量: 不足则模拟柜台「仓位不足整笔拒单」(不部分冻结、不留半截仓)
		PosItem& pItem = isPosLong ? _pos_map[stdCode]._long : _pos_map[stdCode]._short;
		if (commInfo->getCoverMode() != CM_CoverToday)
		{
			if (decimal::lt(pItem.valid(), qty))
			{
				log_error("Entrust error: no enough available position (req {}, valid {})", qty, pItem.valid());
				postAsyncReject("insufficient position");
				return localid;
			}
			// 非 CM_CoverToday 先冻今可用再冻昨可用? 原实现先冻 preavail 再冻 newavail; 但非 CoverToday 下 offset=1 撮合先平 prevol, 冻结桶须与 update_position 扣仓顺序一致!
			// update_position(offset=1) 先扣 _prevol 再扣 _newvol, 故冻结也必须先冻 _preavail 再冻 _newavail 才能逐笔对齐 frozen=vol-avail:
			frozenPre = std::min(qty, pItem._preavail);
			frozenNew = qty - frozenPre;
			pItem._preavail = std::max(0.0, pItem._preavail - frozenPre);
			pItem._newavail = std::max(0.0, pItem._newavail - frozenNew);
		}
		else
		{
			if (isToday)
			{
				if (decimal::lt(pItem._newavail, qty))
				{
					log_error("Entrust error: no enough available new position (req {}, avail {})", qty, pItem._newavail);
					postAsyncReject("insufficient today position");
					return localid;
				}
				frozenNew = qty;
				pItem._newavail = std::max(0.0, pItem._newavail - qty);
			}
			else
			{
				if (decimal::lt(pItem._preavail, qty))
				{
					log_error("Entrust error: no enough available old position (req {}, avail {})", qty, pItem._preavail);
					postAsyncReject("insufficient old position");
					return localid;
				}
				frozenPre = qty;
				pItem._preavail = std::max(0.0, pItem._preavail - qty);
			}
		}
	}

	OrderInfo order;
	order._localid = localid;
	wt_strncpy_s(order._code, sizeof(order._code), stdCode);
	order._isLong = isPosLong;
	order._offset = offset;
	order._price = price;
	order._total = qty;
	order._left = qty;
	order._flag = normFlag;
	order._frozen_pre = frozenPre;
	order._frozen_new = frozenNew;

	{
		StdLocker<StdRecurMutex> lock(_mtx_ords);
		_orders[localid] = order;
	}

	// F4: 与实盘框架一致 —— 回测不再伪造 on_entrust(true) (实盘 TraderAdapter 从不发 on_entrust(true));
	// FAK/FOK 必须通过 postTask 在本拍策略回调返回后「立即撮合、当拍定终态」, 绝不跨拍留成 GFD!
	if (normFlag == 1 || normFlag == 2)
	{
		postTask([this, localid]() { procOrder(localid); });
	}

	return localid;
}

OrderIDs UftMocker::stra_buy(const char* stdCode, double price, double qty, int flag /* = 0 */)
{
	WTSCommodityInfo* commInfo = _replayer->get_commodity_info(stdCode);
	if (commInfo == NULL || decimal::le(qty, 0))
	{
		log_error("Entrust error: invalid buy code {} qty {}", stdCode ? stdCode : "", qty);
		return OrderIDs();
	}

	OrderIDs ids;
	auto addIfValid = [&ids](uint32_t id) { if (uftValidLocalId(id)) ids.emplace_back(id); };

	// 先平空头 (传递调用方 flag: 支持 FAK/FOK 强平)
	PosItem& pShort = _pos_map[stdCode]._short;
	double left = qty;
	if (decimal::gt(pShort.valid(), 0.0))
	{
		if (commInfo->getCoverMode() != CM_CoverToday)
		{
			double maxQty = std::min(left, pShort.valid());
			if (decimal::gt(maxQty, 0.0))
			{
				addIfValid(stra_exit_short(stdCode, price, maxQty, false, flag));
				left -= maxQty;
			}
		}
		else
		{
			double maxQty = std::min(left, pShort._preavail);
			if (decimal::gt(maxQty, 0.0))
			{
				addIfValid(stra_exit_short(stdCode, price, maxQty, false, flag));
				left -= maxQty;
			}
			maxQty = std::min(left, pShort._newavail);
			if (decimal::gt(maxQty, 0.0))
			{
				addIfValid(stra_exit_short(stdCode, price, maxQty, true, flag));
				left -= maxQty;
			}
		}
	}

	if (decimal::gt(left, 0.0))
		addIfValid(stra_enter_long(stdCode, price, left, flag));

	return ids;
}

OrderIDs UftMocker::stra_sell(const char* stdCode, double price, double qty, int flag /* = 0 */)
{
	WTSCommodityInfo* commInfo = _replayer->get_commodity_info(stdCode);
	if (commInfo == NULL || decimal::le(qty, 0))
	{
		log_error("Entrust error: invalid sell code {} qty {}", stdCode ? stdCode : "", qty);
		return OrderIDs();
	}

	OrderIDs ids;
	auto addIfValid = [&ids](uint32_t id) { if (uftValidLocalId(id)) ids.emplace_back(id); };

	// 先平多头 (传递调用方 flag)
	PosItem& pLong = _pos_map[stdCode]._long;
	double left = qty;
	if (decimal::gt(pLong.valid(), 0.0))
	{
		if (commInfo->getCoverMode() != CM_CoverToday)
		{
			double maxQty = std::min(left, pLong.valid());
			if (decimal::gt(maxQty, 0.0))
			{
				addIfValid(stra_exit_long(stdCode, price, maxQty, false, flag));
				left -= maxQty;
			}
		}
		else
		{
			double maxQty = std::min(left, pLong._preavail);
			if (decimal::gt(maxQty, 0.0))
			{
				addIfValid(stra_exit_long(stdCode, price, maxQty, false, flag));
				left -= maxQty;
			}
			maxQty = std::min(left, pLong._newavail);
			if (decimal::gt(maxQty, 0.0))
			{
				addIfValid(stra_exit_long(stdCode, price, maxQty, true, flag));
				left -= maxQty;
			}
		}
	}

	if (decimal::gt(left, 0.0))
		addIfValid(stra_enter_short(stdCode, price, left, flag));

	return ids;
}

std::pair<uint32_t, uint32_t> UftMocker::stra_quote(const char* stdCode, double bidPrice, double bidQty,
								double askPrice, double askQty, const char* userTag)
{
	// 回测占位：以 stra_buy + stra_sell 模拟报价，仅用于撮合与持仓核对
	// 优先获取一支 localID，若第二腿失败则回撤第一腿

	uint32_t bidId = 0, askId = 0;

	// 先下买单
	OrderIDs bidIds = stra_buy(stdCode, bidPrice, bidQty, 0);
	if (bidIds.empty())
	{
		log_error("[UftMocker] Quote bid leg failed: {} @ {} x {}", stdCode, bidPrice, bidQty);
		return {0, 0};
	}
	bidId = bidIds.back();

	// 再下卖单
	OrderIDs askIds = stra_sell(stdCode, askPrice, askQty, 0);
	if (askIds.empty())
	{
		log_error("[UftMocker] Quote ask leg failed: {} @ {} x {}", stdCode, askPrice, askQty);
		// 卖单失败回撤买单
		stra_cancel(bidId);
		return {0, 0};
	}
	askId = askIds.back();

	{
		// 复核修正 (P2-5): stra_buy/stra_sell 先平后开可能拆出多张子单, 把两腿全部子单 id 关联到报价首/末 id 上供 stra_cancel_quote 全撤
		StdLocker<StdRecurMutex> lock(_mtx_ords);
		std::vector<uint32_t> allLegs = bidIds;
		allLegs.insert(allLegs.end(), askIds.begin(), askIds.end());
		_quote_legs[bidId] = allLegs;
		_quote_legs[askId] = allLegs;
	}

	return {bidId, askId};
}

bool UftMocker::stra_cancel_quote(uint32_t localid)
{
	std::vector<uint32_t> legs;
	{
		StdLocker<StdRecurMutex> lock(_mtx_ords);
		auto it = _quote_legs.find(localid);
		if (it != _quote_legs.end())
			legs = it->second;
	}
	if (legs.empty())
		return stra_cancel(localid);
	for (uint32_t id : legs)
		stra_cancel(id);
	return true;
}

uint32_t UftMocker::stra_enter_long(const char* stdCode, double price, double qty, int flag /* = 0 */)
{
	return placeOrder(stdCode, price, qty, true, 0, false, flag);
}

uint32_t UftMocker::stra_enter_short(const char* stdCode, double price, double qty, int flag /* = 0 */)
{
	return placeOrder(stdCode, price, qty, false, 0, false, flag);
}

uint32_t UftMocker::stra_exit_long(const char* stdCode, double price, double qty, bool isToday /* = false */, int flag /* = 0 */)
{
	return placeOrder(stdCode, price, qty, true, 1, isToday, flag);
}

uint32_t UftMocker::stra_exit_short(const char* stdCode, double price, double qty, bool isToday /* = false */, int flag /* = 0 */)
{
	return placeOrder(stdCode, price, qty, false, 1, isToday, flag);
}

void UftMocker::on_order(uint32_t localid, const char* stdCode, bool isLong, uint32_t offset, double totalQty, double leftQty, double price, bool isCanceled)
{
	if(_strategy)
		_strategy->on_order(this, localid, stdCode, isLong, offset, totalQty, leftQty, price, isCanceled);
}

void UftMocker::on_trade(uint32_t localid, const char* stdCode, bool isLong, uint32_t offset, double vol, double price)
{
	doTradeInternal(localid, stdCode, isLong, offset, vol, price, -1.0, -1.0);
}

void UftMocker::doTradeInternal(uint32_t localid, const char* stdCode, bool isLong, uint32_t offset, double vol, double price, double preUse, double newUse)
{
	update_position(stdCode, isLong, offset, vol, price, preUse, newUse);
	if (_strategy)
		_strategy->on_trade(this, localid, stdCode, isLong, offset, vol, price);
}

void UftMocker::on_entrust(uint32_t localid, const char* stdCode, bool bSuccess, const char* message)
{
	if (_strategy)
		_strategy->on_entrust(localid, bSuccess, message);
}

void UftMocker::on_channel_ready()
{
	if (_strategy)
		_strategy->on_channel_ready(this);
}

void UftMocker::update_dyn_profit(const char* stdCode, WTSTickData* newTick)
{
	auto it = _pos_map.find(stdCode);
	if (it != _pos_map.end())
	{
		WTSCommodityInfo* commInfo = _replayer->get_commodity_info(stdCode);
		PosInfo& pInfo = (PosInfo&)it->second;
		{
			bool isLong = true;
			PosItem& pItem = pInfo._long;
			if (pItem.volume() == 0)
				pItem._dynprofit = 0;
			else
			{
				double price = isLong ? newTick->bidprice(0) : newTick->askprice(0);
				if (price <= 0.0) price = newTick->price(); // 复核修正: K线模拟tick盘口为0时回退最新价, 防浮盈算成 -openPx 巨额假亏损
				double dynprofit = 0;
				for (auto pit = pItem._details.begin(); pit != pItem._details.end(); pit++)
				{

					DetailInfo& dInfo = *pit;
					dInfo._profit = dInfo._volume*(price - dInfo._price)*commInfo->getVolScale();
					if (dInfo._profit > 0)
						dInfo._max_profit = max(dInfo._profit, dInfo._max_profit);
					else if (dInfo._profit < 0)
						dInfo._max_loss = min(dInfo._profit, dInfo._max_loss);

					dynprofit += dInfo._profit;
				}

				pItem._dynprofit = dynprofit;
			}
		}

		{
			bool isLong = false;
			PosItem& pItem = pInfo._short;
			if (pItem.volume() == 0)
				pItem._dynprofit = 0;
			else
			{
				double price = isLong ? newTick->bidprice(0) : newTick->askprice(0);
				if (price <= 0.0) price = newTick->price(); // 复核修正: K线模拟tick盘口为0时回退最新价, 防浮盈算成 -openPx 巨额假亏损
				double dynprofit = 0;
				for (auto pit = pItem._details.begin(); pit != pItem._details.end(); pit++)
				{

					DetailInfo& dInfo = *pit;
					dInfo._profit = dInfo._volume*(dInfo._price - price)*commInfo->getVolScale();
					if (dInfo._profit > 0)
						dInfo._max_profit = max(dInfo._profit, dInfo._max_profit);
					else if (dInfo._profit < 0)
						dInfo._max_loss = min(dInfo._profit, dInfo._max_loss);

					dynprofit += dInfo._profit;
				}

				pItem._dynprofit = dynprofit;
			}
		}
	}
}

bool UftMocker::procOrder(uint32_t localid)
{
	OrderInfo ord;
	{
		StdLocker<StdRecurMutex> lock(_mtx_ords);
		auto it = _orders.find(localid);
		if (it == _orders.end())
			return false;
		ord = it->second; // 全程只持值拷贝快照, 绝不持 _orders 元素引用跨 on_trade/on_order 回调
	}

	// 真实买卖方向 = 持仓方向 _isLong 与 开平 _offset 共同决定: 开多/平空为买, 平多/开空为卖
	const bool isBuyOrder = (ord._isLong == (ord._offset == 0));

	WTSTickData* curTick = stra_get_last_tick(ord._code);
	if (curTick == NULL)
	{
		// 复核修正 (P1-4): 合约当日尚未出 tick / 当日 tick 已回放完时 stra_get_last_tick 返回 NULL,
		// FAK/FOK 仍必须当拍终结撤单解冻, 绝不在此提前 return 而跨拍留存退化成 GFD!
		if (ord._flag == 1 || ord._flag == 2)
			return cancelOrderNow(localid);
		return false;
	}

	// 立即把 tick 标量取出并当场 release
	const double lastPx = curTick->price();
	const double askPx = curTick->askprice(0);
	const double bidPx = curTick->bidprice(0);
	const double askQty = curTick->askqty(0);
	const double bidQty = curTick->bidqty(0);
	curTick->release();

	const double curPx = _use_newpx ? lastPx : (isBuyOrder ? askPx : bidPx);
	const double orderQty = isBuyOrder ? askQty : bidQty;

	bool canMatch = !decimal::eq(curPx, 0.0) && !decimal::eq(orderQty, 0.0);
	if (canMatch && !decimal::eq(ord._price, 0.0))
	{
		if (isBuyOrder && decimal::gt(curPx, ord._price))
			canMatch = false;
		if (!isBuyOrder && decimal::lt(curPx, ord._price))
			canMatch = false;
	}

	double fillQty = canMatch ? std::min(orderQty, ord._left) : 0.0;
	if (decimal::le(fillQty, 0.0))
		fillQty = 0.0;

	// FOK (flag=2): 只有能当拍全额成交才成交; 否则立即全额撤单解冻, 一手不成交
	if (ord._flag == 2 && (fillQty == 0.0 || decimal::lt(fillQty, ord._left)))
	{
		return cancelOrderNow(localid);
	}

	if (decimal::gt(fillQty, 0.0))
	{
		const std::string codeCopy(ord._code);
		const uint32_t offsetCopy = ord._offset;
		const bool posLongCopy = ord._isLong;
		const double totalCopy = ord._total, pxCopy = ord._price;

		double newLeft = 0.0;
		double updPreUse = -1.0, updNewUse = -1.0;
		{
			StdLocker<StdRecurMutex> lock(_mtx_ords);
			auto it = _orders.find(localid);
			if (it == _orders.end())
				return false;
			OrderInfo& liveOrd = it->second;
			liveOrd._left -= fillQty;
			if (decimal::lt(liveOrd._left, 0.0)) liveOrd._left = 0.0;
			// 同步核减本单冻结台账: 用本单台账算出的同一对 (preUse,newUse) 同时扣桶, 维持 _preavail = _prevol - sum(open frozen_pre) 不变量
			double preUse = std::min(liveOrd._frozen_pre, fillQty);
			double newUse = std::min(liveOrd._frozen_new, fillQty - preUse);
			liveOrd._frozen_pre = std::max(0.0, liveOrd._frozen_pre - preUse);
			liveOrd._frozen_new = std::max(0.0, liveOrd._frozen_new - newUse);
			if (offsetCopy == 1)
			{
				updPreUse = preUse;
				updNewUse = newUse;
			}
			newLeft = liveOrd._left;
		}

		// 先发成交回报 (内部按同一 preUse/newUse 扣 _prevol/_newvol 并更新盈亏), 再发 on_order 状态更新
		doTradeInternal(localid, codeCopy.c_str(), posLongCopy, offsetCopy, fillQty, curPx, updPreUse, updNewUse);
		on_order(localid, codeCopy.c_str(), posLongCopy, offsetCopy, totalCopy, newLeft, pxCopy, false);

		if (decimal::eq(newLeft, 0.0))
		{
			StdLocker<StdRecurMutex> lock(_mtx_ords);
			auto it = _orders.find(localid);
			if (it != _orders.end())
			{
				// 复核加固 (P2-5): decimal epsilon 把极小残余未成交当全成删单时, 剩余冻结先精确归还再删, 防残余冻结泄漏
				if (it->second._offset != 0 && (it->second._frozen_pre > 0.0 || it->second._frozen_new > 0.0))
				{
					PosItem& pItem = it->second._isLong ? _pos_map[it->second._code]._long : _pos_map[it->second._code]._short;
					pItem._preavail = std::min(pItem._prevol, pItem._preavail + it->second._frozen_pre);
					pItem._newavail = std::min(pItem._newvol, pItem._newavail + it->second._frozen_new);
				}
				_orders.erase(it);
			}
			return true;
		}
	}

	// FAK (flag=1): 无论部分成交还是 0 成交, 剩余未成交部分当拍立即撤单解冻, 绝不跨 tick 留存
	if (ord._flag == 1)
	{
		return cancelOrderNow(localid);
	}

	return false;
}

WTSCommodityInfo* UftMocker::stra_get_comminfo(const char* stdCode)
{
	return _replayer->get_commodity_info(stdCode);
}

WTSKlineSlice* UftMocker::stra_get_bars(const char* stdCode, const char* period, uint32_t count)
{
	thread_local static char basePeriod[2] = { 0 };
	basePeriod[0] = period[0];
	uint32_t times = 1;
	if (strlen(period) > 1)
		times = strtoul(period + 1, NULL, 10);

	return _replayer->get_kline_slice(stdCode, basePeriod, count, times);
}

WTSTickSlice* UftMocker::stra_get_ticks(const char* stdCode, uint32_t count)
{
	return _replayer->get_tick_slice(stdCode, count);
}

WTSOrdQueSlice* UftMocker::stra_get_order_queue(const char* stdCode, uint32_t count)
{
	return _replayer->get_order_queue_slice(stdCode, count);
}

WTSOrdDtlSlice* UftMocker::stra_get_order_detail(const char* stdCode, uint32_t count)
{
	return _replayer->get_order_detail_slice(stdCode, count);
}

WTSTransSlice* UftMocker::stra_get_transaction(const char* stdCode, uint32_t count)
{
	return _replayer->get_transaction_slice(stdCode, count);
}

WTSTickData* UftMocker::stra_get_last_tick(const char* stdCode)
{
	return _replayer->get_last_tick(stdCode);
}

double UftMocker::stra_get_position(const char* stdCode, bool bOnlyValid /* = false */, int32_t iFlag /* = 3 */)
{
	if (!stdCode) return 0.0;
	auto it = _pos_map.find(stdCode);
	if (it == _pos_map.end()) return 0.0;
	const PosInfo& posInfo = it->second;
	if (iFlag == 1)
		return bOnlyValid ? posInfo._long.valid() : posInfo._long.volume();
	else if (iFlag == 2)
		return bOnlyValid ? posInfo._short.valid() : posInfo._short.volume();
	else
		return bOnlyValid ? (posInfo._long.valid() - posInfo._short.valid()) : (posInfo._long.volume() - posInfo._short.volume());
}

double UftMocker::stra_get_local_position(const char* stdCode)
{
	return stra_get_position(stdCode, false, 3);
}

double UftMocker::stra_get_local_posprofit(const char* stdCode)
{
	if (!stdCode) return 0.0;
	auto it = _pos_map.find(stdCode);
	return (it == _pos_map.end()) ? 0.0 : it->second.dynprofit();
}

double UftMocker::stra_get_local_closeprofit(const char* stdCode)
{
	if (!stdCode) return 0.0;
	auto it = _pos_map.find(stdCode);
	return (it == _pos_map.end()) ? 0.0 : it->second.closeprofit();
}

double UftMocker::stra_enum_position(const char* stdCode)
{
	const bool bAll = (!stdCode || strlen(stdCode) == 0);
	double ret = 0;
	if (!_strategy)
		return ret;

	struct PosSnap { std::string code; double prevol, preavail, newvol, newavail; bool isLong; };
	std::vector<PosSnap> snaps;
	for (auto it = _pos_map.begin(); it != _pos_map.end(); ++it)
	{
		if (!bAll && strcmp(it->first.c_str(), stdCode) != 0)
			continue;
		const PosInfo& pInfo = it->second;
		if (pInfo._long.volume() > 1e-9)
			snaps.push_back({ it->first, pInfo._long._prevol, pInfo._long._preavail, pInfo._long._newvol, pInfo._long._newavail, true });
		if (pInfo._short.volume() > 1e-9)
			snaps.push_back({ it->first, pInfo._short._prevol, pInfo._short._preavail, pInfo._short._newvol, pInfo._short._newavail, false });
		ret += pInfo._long.volume() + pInfo._short.volume();
	}

	// F4: 传真实合约键 it->first (原误传函数入参 stdCode, 全量枚举时给策略传空合约码!), 且快照后锁外回调
	for (const auto& s : snaps)
		_strategy->on_position(this, s.code.c_str(), s.isLong, s.prevol, s.preavail, s.newvol, s.newavail);
	return ret;
}

double UftMocker::stra_get_price(const char* stdCode)
{
	return _replayer->get_cur_price(stdCode);
}

uint32_t UftMocker::stra_get_date()
{
	return _replayer->get_date();
}

uint32_t UftMocker::stra_get_time()
{
	return _replayer->get_raw_time();
}

uint32_t UftMocker::stra_get_secs()
{
	return _replayer->get_secs();
}

void UftMocker::stra_sub_ticks(const char* stdCode)
{
	/*
	 *	By Wesley @ 2022.03.01
	 *	主动订阅tick会在本地记一下
	 *	tick数据回调的时候先检查一下
	 */
	_tick_subs.insert(stdCode);

	_replayer->sub_tick(_context_id, stdCode);
}

void UftMocker::stra_sub_order_queues(const char* stdCode)
{
	_replayer->sub_order_queue(_context_id, stdCode);
}

void UftMocker::stra_sub_order_details(const char* stdCode)
{
	_replayer->sub_order_detail(_context_id, stdCode);
}

void UftMocker::stra_sub_transactions(const char* stdCode)
{
	_replayer->sub_transaction(_context_id, stdCode);
}

void UftMocker::stra_log_info(const char* message)
{
	WTSLogger::log_dyn_raw("strategy", _name.c_str(), LL_INFO, message);
}

void UftMocker::stra_log_debug(const char* message)
{
	WTSLogger::log_dyn_raw("strategy", _name.c_str(), LL_DEBUG, message);
}

void UftMocker::stra_log_error(const char* message)
{
	WTSLogger::log_dyn_raw("strategy", _name.c_str(), LL_ERROR, message);
}


void UftMocker::dump_outputs()
{
	std::string folder = WtHelper::getOutputDir();
	folder += _name;
	folder += "/";
	boost::filesystem::create_directories(folder.c_str());

	std::string filename = folder + "trades.csv";
	std::string content = "code,time,direct,action,price,qty,fee,usertag\n";
	content += _trade_logs.str();
	StdFile::write_file_content(filename.c_str(), (void*)content.c_str(), content.size());

	filename = folder + "closes.csv";
	content = "code,direct,opentime,openprice,closetime,closeprice,qty,profit,maxprofit,maxloss,totalprofit,entertag,exittag\n";
	content += _close_logs.str();
	StdFile::write_file_content(filename.c_str(), (void*)content.c_str(), content.size());


	filename = folder + "funds.csv";
	content = "date,closeprofit,positionprofit,dynbalance,fee\n";
	content += _fund_logs.str();
	StdFile::write_file_content(filename.c_str(), (void*)content.c_str(), content.size());

	filename = folder + "positions.csv";
	content = "date,code,direct,volume,closeprofit,dynprofit\n";
	if (!_pos_logs.str().empty()) content += _pos_logs.str();
	StdFile::write_file_content(filename.c_str(), (void*)content.c_str(), content.size());
}

void UftMocker::log_trade(const char* stdCode, bool isLong, uint32_t offset, uint64_t curTime, double price, double qty, double fee)
{
	// F4: 表头为 code,time,direct,action,price,qty,fee,usertag 共 8 列, 补末尾 usertag 空列逗号 (原只有 7 列)
	_trade_logs << stdCode << "," << curTime << "," << (isLong ? "LONG" : "SHORT") << "," << OFFSET_NAMES[offset]
		<< "," << price << "," << qty << "," << fee << ",\n";
}

void UftMocker::log_close(const char* stdCode, bool isLong, uint64_t openTime, double openpx, uint64_t closeTime, double closepx, double qty, double profit, double maxprofit, double maxloss,
	double totalprofit /* = 0 */)
{
	// F4: 表头共 13 列 (...entertag,exittag), 补齐末尾 2 个空 tag 列 (原只有 11 列)
	_close_logs << stdCode << "," << (isLong ? "LONG" : "SHORT") << "," << openTime << "," << openpx
		<< "," << closeTime << "," << closepx << "," << qty << "," << profit << "," << maxprofit << "," << maxloss << ","
		<< totalprofit << ",,\n";
}

void UftMocker::update_position(const char* stdCode, bool isLong, uint32_t offset, double qty, double price /* = 0.0 */, double preUseOverride /* = -1.0 */, double newUseOverride /* = -1.0 */)
{
	PosItem& pItem = isLong ? _pos_map[stdCode]._long : _pos_map[stdCode]._short;

	//先确定成交价格
	double curPx = price;
	if (decimal::eq(price, 0.0))
		curPx = _price_map[stdCode];

	const char* pos_dir = isLong ? "long" : "short";

	//获取时间
	uint64_t curTm = (uint64_t)_replayer->get_date() * 1000000000 + (uint64_t)_replayer->get_min_time()*100000 + _replayer->get_secs();
	uint32_t curTDate = _replayer->get_trading_date();

	WTSCommodityInfo* commInfo = _replayer->get_commodity_info(stdCode);
	if (commInfo == NULL)
		return;

	const double volScale = commInfo->getVolScale();
	const double trdPx = curPx;

	if (offset == 0)
	{
		//开仓: 增加持仓明细; T+1 品种今仓冻结不增可用, 非 T+1 今仓立即可用
		pItem._newvol += qty;
		if (!commInfo->isT1())
			pItem._newavail += qty;
		else
			log_debug("{} position of {} frozen up to {}", pos_dir, stdCode, pItem.frozen());

		DetailInfo dInfo;
		dInfo._price = trdPx;
		dInfo._volume = qty;
		dInfo._opentime = curTm;
		dInfo._opentdate = curTDate;
		pItem._details.emplace_back(dInfo);

		double fee = _replayer->calc_fee(stdCode, trdPx, qty, 0);
		_fund_info._total_fees += fee;
		log_trade(stdCode, isLong, 0, curTm, trdPx, qty, fee);
	}
	else if (offset == 1 || offset == 2)
	{
		// offset==1 平仓(非平今标记) / offset==2 平今:
		// 统一清理已平完的 _details (原 erase(begin, eit) / erase(sit, eit) 既漏删最后一个零量节点又可能误删区间节点)
		double totalVol = (offset == 1) ? pItem.volume() : pItem._newvol;
		if (decimal::gt(qty, totalVol))
		{
			log_error("Close position overflow: requested {} but avail_vol={}, clamped to {}", qty, totalVol, totalVol);
			qty = std::max(0.0, totalVol);
		}
		if (decimal::le(qty, 0.0))
			return;

		if (offset == 1)
		{
			if (preUseOverride >= 0.0)
			{
				// 复核修正 (P1-5): 多平仓单冻结配比不同且乱序成交时, 必须用本单台账算出的同一对 (preUse,newUse) 扣全局桶,
				// 不能在全局 _prevol 上另算 min(_prevol, qty) —— 否则 B 冻 2昨3今成交 5 却扣 5昨, 撤 A 后产生无挂单却存在的幻影冻结!
				const double preUse = std::max(0.0, preUseOverride);
				const double newUse = (newUseOverride >= 0.0) ? std::max(0.0, newUseOverride) : std::max(0.0, qty - preUse);
				pItem._prevol = std::max(0.0, pItem._prevol - preUse);
				pItem._newvol = std::max(0.0, pItem._newvol - newUse);
			}
			else
			{
				double maxQty = std::min(pItem._prevol, qty);
				pItem._prevol -= maxQty;
				pItem._newvol -= (qty - maxQty);
				if (decimal::lt(pItem._prevol, 0.0)) pItem._prevol = 0.0;
				if (decimal::lt(pItem._newvol, 0.0)) pItem._newvol = 0.0;
			}
		}
		else
		{
			pItem._newvol -= qty;
			if (decimal::lt(pItem._newvol, 0.0)) pItem._newvol = 0.0;
		}

		double left = qty;
		for (auto it = pItem._details.begin(); it != pItem._details.end() && left > 1e-9; ++it)
		{
			DetailInfo& dInfo = *it;
			if (dInfo._volume <= 1e-9)
				continue;
			if (offset == 2 && dInfo._opentdate != curTDate)
				continue; // 平今只平今仓明细

			double maxQty = std::min(dInfo._volume, left);
			if (decimal::le(maxQty, 0.0))
				continue;

			double maxProf = dInfo._max_profit * maxQty / dInfo._volume;
			double maxLoss = dInfo._max_loss * maxQty / dInfo._volume;

			// F4: 平仓盈亏符号修正 —— 平多(isLong=true) 盈亏 = (平仓价-开仓价)*qty*scale, 平空 = (开仓价-平仓价)*qty*scale!
			// 原 offset==1 写成 `if (isLong) profit *= -1` 把平多盈亏正负完全颠倒 (做多高平反而亏钱)!
			double profit = (trdPx - dInfo._price) * maxQty * volScale;
			if (!isLong)
				profit *= -1;
			pItem._closeprofit += profit;

			const double oldVol = dInfo._volume;
			dInfo._volume -= maxQty;
			left -= maxQty;

			dInfo._profit = (oldVol > 0) ? (dInfo._profit * dInfo._volume / oldVol) : 0.0;
			dInfo._max_profit = (oldVol > 0) ? (dInfo._max_profit * dInfo._volume / oldVol) : 0.0;
			dInfo._max_loss = (oldVol > 0) ? (dInfo._max_loss * dInfo._volume / oldVol) : 0.0;

			_fund_info._total_profit += profit;
			uint32_t closeFeeOffset = (dInfo._opentdate == curTDate) ? 2 : 1;
			double fee = _replayer->calc_fee(stdCode, trdPx, maxQty, closeFeeOffset);
			_fund_info._total_fees += fee;

			// log_trade 的 isLong 参数: 原实现传持仓方向 isLong (平多为 LONG 与 close 表 direct 列对应); 保持与既有日志口径一致
			log_trade(stdCode, isLong, offset, curTm, trdPx, maxQty, fee); // 复核修正: trades.csv action 与 on_trade 回调 offset 口径一致 (费率仍按明细开仓日计算), 不混出 CLOSE/CLOSET
			log_close(stdCode, isLong, dInfo._opentime, dInfo._price, curTm, trdPx, maxQty, profit, maxProf, maxLoss, pItem._closeprofit);
		}

		// 清除所有已平完的明细 (volume≈0), 无遗漏也无误删
		pItem._details.erase(
			std::remove_if(pItem._details.begin(), pItem._details.end(), [](const DetailInfo& d) { return d._volume <= 1e-9; }),
			pItem._details.end());
	}

	log_info("[{:04d}.{:05d}] {} position of {} updated: {} {} to {}", _replayer->get_min_time(), _replayer->get_secs(), pos_dir, stdCode, OFFSET_NAMES[offset], qty, pItem.volume());

	double dynprofit = 0;
	for (const DetailInfo& dInfo : pItem._details)
		dynprofit += dInfo._profit;
	pItem._dynprofit = dynprofit;
}
