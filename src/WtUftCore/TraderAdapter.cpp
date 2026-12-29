/*!
 * \file TraderAdapter.cpp
 * \project	WonderTrader
 *
 * \author Wesley
 * \date 2020/03/30
 * 
 * \brief 
 */
#include "../Share/CodeHelper.hpp"
#include <charconv>
#include <cmath>
#include <thread>
#include "TraderAdapter.h"
#include "WtHelper.h"
#include "ITrdNotifySink.h"
#include "ActionPolicyMgr.h"

#include "../Includes/WTSError.hpp"
#include "../Includes/WTSVariant.hpp"
#include "../Includes/WTSTradeDef.hpp"
#include "../Includes/WTSSessionInfo.hpp"
#include "../Includes/WTSContractInfo.hpp"
#include "../Includes/IBaseDataMgr.h"
#include "../Includes/WTSRiskDef.hpp"

#include <atomic>

#include "../WTSTools/WTSLogger.h"
#include "../Share/TimeUtils.hpp"
#include "../Share/decimal.h"
#include "../Share/DLLHelper.hpp"
#include "../Share/StrUtil.hpp"

#include <exception>
#include <rapidjson/document.h>
#include <rapidjson/prettywriter.h>

namespace rj = rapidjson;
using namespace std;

// 撤单被拒契约（2026-12-20）：已见终态 localid 的有界记忆容量
static const size_t TERMINAL_MEMO_CAPACITY = 8192;
static const size_t REJECT_MEMO_CAPACITY = 65536;	//拒单去重窗口扩大至 65536, 降低长会话高单量下墓碑过早淘汰重发概率

inline uint32_t makeLocalOrderID()
{
	static std::atomic<uint32_t> _auto_order_id{ 0 };
	if (_auto_order_id == 0)
	{
		uint32_t curYear = TimeUtils::getCurDate() / 10000 * 10000 + 101;
		_auto_order_id = (uint32_t)((TimeUtils::getLocalTimeNow() - TimeUtils::makeTime(curYear, 0)) / 1000 * 50);
	}

	return _auto_order_id.fetch_add(1);
}

inline const char* formatAction(WTSDirectionType dType, WTSOffsetType oType)
{
	if(dType == WDT_LONG)
	{
		if (oType == WOT_OPEN)
			return "OL";
		else if (oType == WOT_CLOSE)
			return "CL";
		else
			return "CNL";
	}
	else
	{
		if (oType == WOT_OPEN)
			return "OS";
		else if (oType == WOT_CLOSE)
			return "CS";
		else
			return "CNS";
	}
}

TraderAdapter::TraderAdapter()
	: _id("")
	, _cfg(NULL)
	, _state(AS_NOTLOGIN)
	, _trader_api(NULL)
	, _orders(NULL)
	, _risk_mon_enabled(false)
	, _stat_map(NULL)
{
}


TraderAdapter::~TraderAdapter()
{
	// F2 + 复核加固: 析构调幂等 release() (借用 api 调用方契约: 须保证 api 存活至 adapter.release()/析构前, 或先显式 release 再销毁 api)
	release();
	if (_stat_map)
	{
		_stat_map->release();
		_stat_map = NULL;
	}
	if (_orders)
	{
		_orders->release(); // 复核 LSan 归因修正: 释放 onPushOrder/onRspOrders 懒创建的 _orders 容器 (原析构漏释放 _orders, 每触发懒创建实例泄漏 1 个 OrderMap 及其持有订单引用)
		_orders = NULL;
	}
}

bool TraderAdapter::initExt(const char* id, ITraderApi* api, IBaseDataMgr* bdMgr, ActionPolicyMgr* policyMgr)
{
	if (api == NULL || id == NULL)
		return false;
	_relState.store(0, std::memory_order_release);
	_owns_api = false; // 外部借用实例: release 不替所有者调 api->release()
	{
		std::lock_guard<std::mutex> statLk(_stat_map_mtx);
		if (_stat_map == NULL)
			_stat_map = TradeStatMap::create();
	}
	_policy_mgr = policyMgr;
	_bd_mgr = bdMgr;
	_id = id;

	_order_pattern = StrUtil::printf("wtp.%s", id);
	if (_order_pattern.size() > 52)
	{
		// usertag 共 64B: 52(前缀) + 1('.') + 10(最大 uint32 localid) + 1(NUL) = 64, 超限截断成员前缀本身保证生成与解析严格闭环一致
		_order_pattern.resize(52);
		WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "[{}] channel id too long, _order_pattern truncated to 52 chars for usertag round-trip", _id.c_str());
	}

	api->init(NULL);
	_trader_api = api;
	return true;
}

bool TraderAdapter::init(const char* id, WTSVariant* params, IBaseDataMgr* bdMgr, ActionPolicyMgr* policyMgr)
{
	if (params == NULL)
		return false;

	_relState.store(0, std::memory_order_release);
	_owns_api = false;
	{
		std::lock_guard<std::mutex> statLk(_stat_map_mtx);
		if (_stat_map == NULL)
			_stat_map = TradeStatMap::create();
	}
	_policy_mgr = policyMgr;
	_bd_mgr = bdMgr;
	_id = id ? id : "";

	_order_pattern = StrUtil::printf("wtp.%s", _id.c_str());
	if (_order_pattern.size() > 52)
		_order_pattern.resize(52);

	if (_cfg != NULL)
		return false;

	_cfg = params;
	_cfg->retain();

	//这里解析流量风控参数
	WTSVariant* cfgRisk = params->get("riskmon");
	if (cfgRisk)
	{
		if (cfgRisk->getBoolean("active"))
		{
			_risk_mon_enabled = true;

			WTSVariant* cfgPolicy = cfgRisk->get("policy");
			auto keys = cfgPolicy->memberNames();
			for (auto it = keys.begin(); it != keys.end(); it++)
			{
				const char* product = (*it).c_str();
				WTSVariant*	vProdItem = cfgPolicy->get(product);
				RiskParams& rParam = _risk_params_map[product];
				rParam._cancel_total_limits = vProdItem->getUInt32("cancel_total_limits");
				rParam._cancel_times_boundary = vProdItem->getUInt32("cancel_times_boundary");
				rParam._cancel_stat_timespan = vProdItem->getUInt32("cancel_stat_timespan");

				rParam._order_total_limits = vProdItem->getUInt32("order_total_limits");
				rParam._order_times_boundary = vProdItem->getUInt32("order_times_boundary");
				rParam._order_stat_timespan = vProdItem->getUInt32("order_stat_timespan");

				WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO, "[{}] Risk control rule {} of trading channel loaded", _id.c_str(), product);
			}

			auto it = _risk_params_map.find("default");
			if (it == _risk_params_map.end())
			{
				WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "[{}] Some instruments may not be monitored due to no default risk control rule of trading channel", _id.c_str());
			}
		}
		else
		{
			WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "[{}] Risk control rule of trading channel not activated", _id.c_str());
		}
	}
	else
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "[{}] No risk control rule setup of trading channel", _id.c_str());
	}

	if (params->getString("module").empty())
		return false;

	std::string module = DLLHelper::wrap_module(params->getCString("module"), "lib");;

	//先看工作目录下是否有交易模块
	std::string dllpath = WtHelper::getModulePath(module.c_str(), "traders", true);
	//如果没有,则再看模块目录,即dll同目录下
	if (!StdFile::exists(dllpath.c_str()))
		dllpath = WtHelper::getModulePath(module.c_str(), "traders", false);
	DllHandle hInst = DLLHelper::load_library(dllpath.c_str());
	if (hInst == NULL)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR, "[{}] Loading trading module %s failed", _id.c_str(), dllpath.c_str());
		return false;
	}
	else
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO, "[{}] Trader module {} loaded", _id.c_str(), dllpath.c_str());
	}

	FuncCreateTrader pFunCreateTrader = (FuncCreateTrader)DLLHelper::get_symbol(hInst, "createTrader");
	if (NULL == pFunCreateTrader)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_FATAL, "[{}] Entrance function createTrader not found", _id.c_str());
		return false;
	}

	_trader_api = pFunCreateTrader();
	_owns_api = (_trader_api != NULL);
	if (NULL == _trader_api)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_FATAL, "[{}] Creating trading api failed", _id.c_str());
		return false;
	}

	_remover = (FuncDeleteTrader)DLLHelper::get_symbol(hInst, "deleteTrader");

	if (!_trader_api->init(params))
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR, "[{}] Trader api init failed", _id.c_str());
		release(); // 初始化失败立即回收已创建实例与 _cfg retain
		return false;
	}

	return true;
}

bool TraderAdapter::run()
{
	if (_trader_api == NULL)
		return false;
	if (_relState.load(std::memory_order_acquire) != 2)
		_relState.store(0, std::memory_order_release);

	{
		std::lock_guard<std::mutex> statLk(_stat_map_mtx);
		if (_stat_map == NULL)
			_stat_map = TradeStatMap::create();
	}

	_trader_api->registerSpi(this);
	_state = AS_LOGINING; // F2: 先置状态再 connect (防 connect 同步触发回调时读到旧状态)
	_trader_api->connect();
	return true;
}

void TraderAdapter::release()
{
	// 复核修正 (P1-8b / P1-12): 三态原子状态机 (0 存活 / 1 释放中 / 2 释放完成), 保证任何线程的 release() 返回都意味着 teardown 与网关线程 join 已完成!
	int expected = 0;
	if (!_relState.compare_exchange_strong(expected, 1, std::memory_order_acq_rel))
	{
		while (_relState.load(std::memory_order_acquire) != 2)
			std::this_thread::yield(); // 另一线程正在释放: 不持任何锁自旋让出等待到状态 2, 杜绝并发双释放与提前返回击穿 Runner 停机屏障
		return;
	}

	// 本线程唯一获得 teardown 执行权, 全程不持 adapter 内部锁调用外部网关方法
	_state.store(AS_NOTLOGIN, std::memory_order_release);
	ITraderApi* api = _trader_api;
	if (api)
	{
		// 先 disconnect() (内部 join 完网关全部回调/worker 线程 -> 回调静默屏障成立), 再 registerSpi(NULL) (线程已停, 无 m_sink=NULL 窗口 TOCTOU)
		api->disconnect();
		api->registerSpi(NULL);
		if (_owns_api)
			api->release(); // 自有实例释放底层资源; 借用实例 (_owns_api=false) 不替外部所有者释放其 API 资源本体
	}
	_trader_api = nullptr;
	if (_cfg)
	{
		_cfg->release(); // 配对 init 中的 _cfg->retain()
		_cfg = nullptr;
	}
	_relState.store(2, std::memory_order_release);
}

double TraderAdapter::enumPosition(const char* stdCode /* = "" */)
{
	/*
	 *	By Wesley @ 2022.03.19
	 *	这里改成回调的方式
	 *	不然接口会设计得很复杂
	 */
	double ret = 0;
	bool bAll = (strlen(stdCode) == 0);
	// F-core v3.1 D(方案2): 锁内取快照, 锁外回调(sink 内可能反向进入 adapter)
	std::vector<std::pair<std::string, PosItem>> snapshot;
	{
		SpinLock lock(_mtx_pos);
		snapshot.reserve(_positions.size());
		for (auto it = _positions.begin(); it != _positions.end(); it++)
			snapshot.emplace_back(it->first, it->second);
	}
	const std::vector<ITrdNotifySink*> sinksSnap = snapshotSinks(); // 复核修正: 循环外只取一次快照, 消除 O(合约数) 次堆分配加锁
	for (auto it = snapshot.begin(); it != snapshot.end(); it++)
	{
		if (!bAll && strcmp(it->first.c_str(), stdCode) != 0)
			continue;

		const PosItem& pItem = it->second;
		for (auto sink : sinksSnap)
		{
			sink->on_position(stdCode, true, pItem.l_prevol, pItem.l_preavail, pItem.l_newvol, pItem.l_newavail, _trading_day);
			sink->on_position(stdCode, false, pItem.s_prevol, pItem.s_preavail, pItem.s_newvol, pItem.s_newavail, _trading_day);
		}
		ret += pItem.total_pos(true) + pItem.total_pos(false);
	}

	return ret;
}

double TraderAdapter::getPosition(const char* stdCode, bool bValidOnly, int32_t flag /* = 3 */)
{
	// F-core v3.1 D: 持仓账本跨线程串行化(短临界区)
	SpinLock lock(_mtx_pos);
	auto it = _positions.find(stdCode);
	if (it == _positions.end())
		return 0;

	double ret = 0;
	const PosItem& pItem = it->second;
	if(flag & 1)
	{
		if(bValidOnly)
			ret += (pItem.l_newavail + pItem.l_preavail);
		else
			ret += (pItem.l_newvol + pItem.l_prevol);
	}

	if (flag & 2)
	{
		if (bValidOnly)
			ret -= (pItem.s_newavail + pItem.s_preavail);
		else
			ret -= pItem.s_newvol + pItem.s_prevol;
	}
	return ret;
}

OrderMap* TraderAdapter::getOrders(const char* stdCode)
{
	if (_orders == NULL)
		return NULL;

	bool isAll = strlen(stdCode) == 0;

	SpinLock lock(_mtx_orders);
	OrderMap* ret = OrderMap::create();
	for (auto it = _orders->begin(); it != _orders->end(); it++)
	{
		uint32_t localid = it->first;
		WTSOrderInfo* ordInfo = (WTSOrderInfo*)it->second;

		if (isAll || strcmp(ordInfo->getCode(), stdCode) == 0)
			ret->add(localid, ordInfo);
	}
	return ret;
}

void TraderAdapter::updateUndone(const char* stdCode, double qty)
{
	// F-core v3.1 D: 未完成量跨线程串行化(短临界区)
	SpinLock lock(_mtx_pos);
	updateUndoneLocked(stdCode, qty);
}

// F-core v3.1 D: 加锁版本的裸更新(叶子函数, 不调用回调/API)
void TraderAdapter::updateUndoneLocked(const char* stdCode, double qty)
{
	_undone_qty[stdCode] += qty;
	if (_undone_qty[stdCode] < 0.0)
		_undone_qty[stdCode] = 0.0;
}

// F2: 按 localid 精确未完成台账 (须已持 _mtx_pos)
void TraderAdapter::reserveUndoneLocked(uint32_t localid, const char* stdCode, double qty)
{
	if (localid == 0 || localid == UINT32_MAX || !(qty > 0.0))
		return;
	const std::string key = (stdCode && *stdCode) ? stdCode : "";
	auto it = _undone_by_lid.find(localid);
	if (it != _undone_by_lid.end())
	{
		// 已存在同 localid 预留 (重放合并): 增量更新并同步 _undone_qty
		double delta = qty - it->second.second;
		it->second.second = qty;
		_undone_qty[it->second.first] += delta;
		if (_undone_qty[it->second.first] < 0.0) _undone_qty[it->second.first] = 0.0;
		return;
	}
	_undone_by_lid[localid] = std::make_pair(key, qty);
	_undone_qty[key] += qty;
}

double TraderAdapter::deductUndoneForOrderLocked(uint32_t localid, double max_qty)
{
	if (localid == 0 || localid == UINT32_MAX || !(max_qty > 0.0))
		return 0.0;
	auto it = _undone_by_lid.find(localid);
	if (it == _undone_by_lid.end())
		return 0.0; // 该单已无未结预留 (已终态/已回滚/非本进程账) -> 扣 0, 绝不双扣
	double ded = std::min(max_qty, it->second.second);
	if (ded <= 0.0)
		return 0.0;
	it->second.second -= ded;
	_undone_qty[it->second.first] -= ded;
	if (_undone_qty[it->second.first] < 1e-9)
		_undone_qty[it->second.first] = 0.0;
	if (it->second.second <= 1e-9)
		_undone_by_lid.erase(it); // 清零即删条目 -> 迟到撤单/重复终态/Z1 重推不会二次扣减
	return ded;
}

void TraderAdapter::reserveUndoneForOrder(uint32_t localid, const char* stdCode, double qty)
{
	SpinLock lk(_mtx_pos);
	reserveUndoneLocked(localid, stdCode, qty);
}

std::vector<ITrdNotifySink*> TraderAdapter::snapshotSinks() const
{
	std::vector<ITrdNotifySink*> out;
	snapshotOrCopySinks(out);
	return out;
}

void TraderAdapter::snapshotOrCopySinks(std::vector<ITrdNotifySink*>& out) const
{
	out.clear();
	std::lock_guard<std::mutex> lk(_sinks_mtx);
	out.reserve(_sinks.size());
	for (auto it = _sinks.begin(); it != _sinks.end(); ++it)
		out.push_back(*it);
}

uint32_t TraderAdapter::parseLocalIdFromTag(const char* usertag) const
{
	if (!usertag || _order_pattern.empty())
		return 0;
	const size_t plen = _order_pattern.size();
	// 复核修正 (P1-2): 大小写敏感精确前缀匹配 (原 StrUtil::startsWith(..., true) 忽略大小写会让 id="ch"/"CH" 互抢对方订单/台账)
	if (strncmp(usertag, _order_pattern.c_str(), plen) != 0)
		return 0;
	const size_t slen = strlen(usertag);
	if (slen <= plen + 1 || usertag[plen] != '.')
		return 0; // 必须有 '.' 分隔符且后至少 1 位字符, 不读 NUL 之后内存

	const char* begin = usertag + plen + 1;
	const char* end = usertag + slen;
	uint32_t v = 0;
	// std::from_chars 拒绝前导空白、'+'、'-' 号与溢出, 且 ptr==end 强制无尾随垃圾 (拒绝 "123abc", "-18446744073709551615" 回绕成 1 等)
	auto res = std::from_chars(begin, end, v, 10);
	if (res.ec != std::errc() || res.ptr != end || res.ptr == begin || v == 0 || v == UINT32_MAX)
		return 0;
	return v;
}

bool TraderAdapter::markRejectNotifiedOnce(uint32_t localid)
{
	SpinLock lk(_mtx_reject);
	if (_reject_notified_ids.find(localid) != _reject_notified_ids.end())
		return false;
	_reject_notified_ids.insert(localid);
	_reject_notified_fifo.push_back(localid);
	while (_reject_notified_fifo.size() > REJECT_MEMO_CAPACITY)
	{
		uint32_t oldest = _reject_notified_fifo.front();
		_reject_notified_fifo.pop_front();
		_reject_notified_ids.erase(oldest);
	}
	return true;
}

bool TraderAdapter::isRejectNotified(uint32_t localid) const
{
	SpinLock lk(_mtx_reject);
	return _reject_notified_ids.find(localid) != _reject_notified_ids.end();
}

void TraderAdapter::notifyRejectEntrustOnce(uint32_t localid, const std::string& stdCode, double qty, bool isCloseOrder, const char* msg)
{
	// 复核修正 (P1-5a / P2-1): 幂等台账扣减与平仓冻结归还不放在一次性通知闸门之后!
	// 即使先到的骨架 Volume=0 只扣了 0, 后续携带真实成交量的 onRspEntrust 仍能补足扣清 (deductUndoneForOrderLocked 按 lid 封顶扣减天然幂等);
	// 平仓冻结归还用 silentMiss=true, 若 onPushOrder 已归还过则不重复累加 unmatched 监控计数也不触发多余 ledger miss 重查。
	double deducted = 0.0;
	{
		SpinLock lk(_mtx_pos);
		deducted = deductUndoneForOrderLocked(localid, qty);
	}
	bool releasedClose = false;
	if (isCloseOrder)
		releasedClose = releaseCloseAvail(localid, true);
	if (isCloseOrder && (deducted > 0.0 || releasedClose))
		requestPosRefresh("close reject");

	// on_entrust(false) 入 highQ 由统一发射器保证按 localid 恰好一次入队且先于伴生 on_order 执行完
	emitRejectEvents(localid, true, false, stdCode, msg, stdCode.c_str(), true, 0, 0.0, 0.0, 0.0, true);
}

void TraderAdapter::emitRejectEvents(uint32_t localid, bool withEntrust, bool withOrder,
	const std::string& stdCode, const char* entrustMsg, const char* orderCode,
	bool orderIsLong, uint32_t orderOffset, double orderTotalQty, double orderLeftQty, double orderPrice, bool orderCanceled)
{
	if (localid == 0 || localid == UINT32_MAX)
		return;

	{
		std::lock_guard<std::mutex> qLk(_rejectQmtx);
		// 锁序 _rejectQmtx -> SpinMutex _mtx_reject; 反向路径 isRejectNotified 只短暂拿 _mtx_reject 绝不拿 _rejectQmtx, 不构成 AB-BA。
		// 在同一把 _rejectQmtx 内原子完成「去重标记 + highQ 入队 + normalQ 入队」, 并发线程无法在 E:0 与 O:1 之间插入 drain 造成倒挂。
		const bool enqueueEntrust = withEntrust && markRejectNotifiedOnce(localid);
		if (enqueueEntrust)
		{
			const std::string codeCopy = stdCode;
			const std::string msgCopy = entrustMsg ? entrustMsg : "";
			_rejectHighQ.push_back([this, localid, codeCopy, msgCopy]() {
				for (auto sink : snapshotSinks())
				{
					if (sink)
						sink->on_entrust(localid, codeCopy.c_str(), false, msgCopy.c_str());
				}
			});
		}
		if (withOrder)
		{
			const std::string codeCopy = orderCode ? orderCode : "";
			_rejectNormalQ.push_back([this, localid, codeCopy, orderIsLong, orderOffset, orderTotalQty, orderLeftQty, orderPrice, orderCanceled]() {
				// 真正执行时才 snapshotSinks, 期间 removeSink 的 sink 不再收到残余推送
				for (auto sink : snapshotSinks())
				{
					if (sink)
						sink->on_order(localid, codeCopy.c_str(), orderIsLong, orderOffset, orderTotalQty, orderLeftQty, orderPrice, orderCanceled);
				}
			});
		}
	}
	drainRejectQueue();
}

void TraderAdapter::drainRejectQueue()
{
	{
		std::lock_guard<std::mutex> qLk(_rejectQmtx);
		if (_rejectDraining)
			return; // 已有 drainer 在跑 (或本线程正处于 sink 回调栈内重入): 任务已入队, 立即返回由 drainer 串行消费, 绝不自旋死等或递归调 sink
		_rejectDraining = true;
	}

	while (true)
	{
		std::function<void()> job;
		{
			std::lock_guard<std::mutex> qLk(_rejectQmtx);
			if (!_rejectHighQ.empty())
			{
				job = std::move(_rejectHighQ.front());
				_rejectHighQ.pop_front();
			}
			else if (!_rejectNormalQ.empty())
			{
				job = std::move(_rejectNormalQ.front());
				_rejectNormalQ.pop_front();
			}
			else
			{
				_rejectDraining = false;
				return;
			}
		}
		// 不持任何锁执行 sink 回调; 若 sink 抛异常捕获隔离, 保证后续已入队任务不被丢弃且 _rejectDraining 最终复位
		try
		{
			if (job)
				job();
		}
		catch (...)
		{
		}
	}
}

// F-core v3.1 D: 持仓快照(锁内拷贝) —— 下单拆分借它决策, 不持锁跨越发单
TraderAdapter::PosItem TraderAdapter::getPosSnapshot(const char* stdCode)
{
	SpinLock lock(_mtx_pos);
	auto it = _positions.find(stdCode);
	if (it == _positions.end())
		return PosItem();
	return it->second;
}

// F-core v3.2 修复: 在册集合登记(下单点调用, 发单线程) —— 短锁
void TraderAdapter::markKnownLocalId(uint32_t localid)
{
	SpinLock lock(_mtx_pos);
	_known_localids.insert(localid);
}

// F-core v3.2 修复: 在册集合查询(回报线程调用) —— 短锁
bool TraderAdapter::isKnownLocalId(uint32_t localid) const
{
	SpinLock lock(_mtx_pos);
	return _known_localids.find(localid) != _known_localids.end();
}

// F-core v3.2 E④(修订): 周期再基线 —— 由引擎 tick 入口驱动.
//   事件触发(拒单/钳制/miss)治不了"沉默的保守泄漏"(他源扣减等只降不升、永不产生拒单);
//   10min 周期重查让事件记账退化为"两次基线之间的优化". tick 入口在停报/无推送期间
//   同样生效(原 piggyback onPushOrder 恰在该场景失效).
//   requestPosRefresh 自带 10s 节流与 AS_ALLREADY 门, 此处只做 10min 节拍.
void TraderAdapter::onTickPiggyback()
{
	uint64_t now = TimeUtils::getLocalTimeNow();
	if (now - _pos_refresh_periodic_ms < 600000ULL)
		return;

	_pos_refresh_periodic_ms = now;
	requestPosRefresh("periodic(tick)");
}

namespace
{
	// 跟踪「正在本线程 orderInsert/quoteInsert 调用栈内」的 localid 及是否已产生过该单同步回调事件 (复核 P1-4 交叉象限)
	thread_local uint32_t tl_inserting_lid = 0;
	thread_local uint32_t tl_inserting_lid2 = 0; // 原生 quote 第二腿同步回报识别 (仅 doQuoteEntrust 期间非零)
	thread_local bool tl_insert_saw_event = false;

	// 统一合约解析: 支持 EXCH.CODE / EXCH.pid.CODE (含纯月份第三段修正与 CZCE) / 裸码, 产出权威 native code/exchg/ContractInfo 与规范 normKey
	bool resolveInstrumentInfo(IBaseDataMgr* bdMgr, const char* stdCode, WTSContractInfo*& cInfo, std::string& exchg, std::string& code, std::string& normKey)
	{
		cInfo = nullptr; exchg.clear(); code.clear(); normKey.clear();
		if (!stdCode || !*stdCode) return false;
		const std::string raw(stdCode);
		if (raw.front() == '.' || raw.back() == '.' || raw.find("..") != std::string::npos)
			return false;

		CodeHelper::CodeInfo ci = CodeHelper::extractStdCode(stdCode, nullptr);
		exchg = ci._exchg;
		code = ci._code;
		if (code.empty())
			code = raw;

		if (bdMgr)
		{
			std::vector<std::string> candCodes;
			auto addCand = [&candCodes](const std::string& c) { if (!c.empty() && std::find(candCodes.begin(), candCodes.end(), c) == candCodes.end()) candCodes.push_back(c); };
			addCand(code);
			auto allDigits = [](const std::string& s) { return !s.empty() && s.find_first_not_of("0123456789") == std::string::npos; };
			const std::string prod = ci._product;
			if (allDigits(code) && !prod.empty())
			{
				addCand(prod + code);
				if (code.size() >= 3)
					addCand(prod + code.substr(code.size() - 3));
			}
			const size_t ld = raw.rfind('.');
			if (ld != std::string::npos && ld + 1 < raw.size())
				addCand(raw.substr(ld + 1));

			for (const auto& cand : candCodes)
			{
				cInfo = bdMgr->getContract(cand.c_str(), exchg.c_str());
				if (cInfo == nullptr && !exchg.empty())
					cInfo = bdMgr->getContract(cand.c_str(), "");
				if (cInfo != nullptr)
					break;
			}
		}

		if (cInfo != nullptr)
		{
			const char* ce = cInfo->getExchg();
			const char* cc = cInfo->getCode();
			if (ce && *ce) exchg = ce;
			if (cc && *cc) code = cc;
			const char* fc = cInfo->getFullCode();
			normKey = (fc && *fc) ? std::string(fc) : (exchg.empty() ? code : exchg + "." + code);
		}
		else
		{
			if (code.empty()) return false;
			normKey = exchg.empty() ? code : (exchg + "." + code);
		}
		return true;
	}
}

std::string TraderAdapter::normalizeOrderKey(const char* stdCode)
{
	WTSContractInfo* cInfo = nullptr;
	std::string exchg, code, normKey;
	if (resolveInstrumentInfo(_bd_mgr, stdCode, cInfo, exchg, code, normKey))
		return normKey;
	return (stdCode && *stdCode) ? std::string(stdCode) : std::string();
}

uint32_t TraderAdapter::doEntrust(WTSEntrust* entrust, const char* stdCodeKey)
{
	ITraderApi* api = _trader_api;
	if (!entrust || !api)
		return UINT_MAX;

	const double qty = entrust->getVolume();
	const char* rawCodePtr = entrust->getCode();
	const std::string inputStd = (stdCodeKey && *stdCodeKey) ? std::string(stdCodeKey) : std::string(rawCodePtr ? rawCodePtr : "");

	WTSContractInfo* cInfo = nullptr;
	std::string exchgPart, codePart, normKey;
	if (!resolveInstrumentInfo(_bd_mgr, inputStd.c_str(), cInfo, exchgPart, codePart, normKey) || exchgPart.empty() || codePart.empty())
	{
		// 拒绝畸形串 (如 ".rb2505"/"SHFE.") 以及查不到交易所的裸码, 杜绝 ExchangeID="" 发往柜台或错误合约代码
		WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "[{}] Entrust rejected: unresolved or malformed instrument {}", _id.c_str(), inputStd.c_str());
		return UINT_MAX;
	}

	// 统一写回权威 native code/exchg/ContractInfo (解决裸码 ExchangeID 空、三段纯月份 code 错、CTPOpt ContractInfo 为空恒 -1)
	entrust->setExchange(exchgPart.c_str());
	entrust->setCode(codePart.c_str());
	if (cInfo)
		entrust->setContractInfo(cInfo);

	api->makeEntrustID(entrust->getEntrustID(), 64);

	uint32_t localid = makeLocalOrderID();
	char* usertag = entrust->getUserTag();
	// 复核修正: 不再用 {:.50} 截断前缀 (id>=47 字符时截断点与 _order_pattern.size() 不一致导致永远解析失败), 成员前缀已在 init 限定 <=52B
	fmtutil::format_to_n(usertag, 64, "{}.{}", _order_pattern, localid);

	// 同步回报重入安全: orderInsert 前完成在册登记 + 未完成台账预留 (键统一为 normKey, 与 onRspOrders/onRspPosition 的 fullCode 对齐) + 平仓预冻结
	markKnownLocalId(localid);
	reserveUndoneForOrder(localid, normKey.c_str(), qty);

	const bool isClose = (entrust->getOffsetType() != WOT_OPEN);
	const bool isPosLong = (entrust->getDirection() == WDT_LONG);
	const bool isToday = (entrust->getOffsetType() == WOT_CLOSETODAY);
	if (isClose)
		freezeCloseAvail(normKey.c_str(), isPosLong, isToday, qty, localid);

	const uint32_t prevInsertLid = tl_inserting_lid;
	const bool prevSawEvent = tl_insert_saw_event;
	tl_inserting_lid = localid;
	tl_insert_saw_event = false;
	int32_t ret = 0;
	try
	{
		ret = api->orderInsert(entrust);
	}
	catch (...)
	{
		tl_inserting_lid = prevInsertLid;
		tl_insert_saw_event = prevSawEvent;
		throw;
	}
	const bool sawEvent = tl_insert_saw_event;
	tl_inserting_lid = prevInsertLid;
	tl_insert_saw_event = prevSawEvent;

	if (ret < 0)
	{
		if (!sawEvent)
		{
			// 纯本地拒发无任何同步回报: 按台账回滚预留 undone 与未成交平仓冻结, 同步返回 UINT_MAX 哨兵 (调用方按返回值判失败, 不发异步 on_entrust)
			{
				SpinLock lk(_mtx_pos);
				deductUndoneForOrderLocked(localid, qty);
			}
			if (isClose)
				releaseCloseAvail(localid);
			WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR, "[{}] Order placing failed: {}", _id, ret);
			return UINT_MAX;
		}
		// 复核修正 (P1-4): orderInsert 期间已同步产生过该 localid 的成交/拒单/订单事件, 说明柜台已受理过该单!
		// 绝不能把 localid 藏成 UINT_MAX (否则 ctx registerOrder 不执行, 孤儿门内暂存的 false/成交 1s 后蒸发), 也绝不能回滚释放仍在场订单的冻结!
		// 台账已由同步回报按 lid 精确扣减, 此处返回真实 localid 让上层 registerOrder(localid) 立即回放孤儿门事件, 并触发一次持仓对账。
		WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
			"[{}] orderInsert returned {} AFTER synchronous callbacks for localid={}; returning real localid to close event attribution", _id, ret, localid);
		requestPosRefresh("insert ret<0 after callbacks");
		return localid;
	}
	return localid;
}

// 统一的双边 quote 入口, 与 doEntrust 对称
// 集中处理: 共享 entrustID 生成 / 共享 usertag 编码 / 调用 _trader_api->quoteInsert
// 完全不感知具体 broker 类型 (走 ITraderApi 抽象)
std::pair<uint32_t, uint32_t> TraderAdapter::doQuoteEntrust(WTSEntrust* bidEntrust, WTSEntrust* askEntrust, const char* stdCodeKey)
{
	ITraderApi* api = _trader_api;
	if (!bidEntrust || !askEntrust || !api)
		return {0, 0};

	// 1. 共享 quote 级 entrustID (供一次 quoteAction 撤整对; 与 broker 插件 quoteInsert 私有状态键一致)
	api->makeEntrustID(bidEntrust->getEntrustID(), 64);
	if (strlen(bidEntrust->getEntrustID()) == 0)
		return {0, 0};
	wt_strncpy_s(askEntrust->getEntrustID(), 64, bidEntrust->getEntrustID());

	// 2. 统一解析两腿合约
	const char* rawBid = bidEntrust->getCode();
	const char* rawAsk = askEntrust->getCode();
	const std::string bidInput = (stdCodeKey && *stdCodeKey) ? std::string(stdCodeKey) : std::string(rawBid ? rawBid : "");
	const std::string askInput = (rawAsk && rawAsk[0] && strchr(rawAsk, '.') != NULL) ? std::string(rawAsk) : bidInput;

	WTSContractInfo* bCInfo = nullptr;
	std::string bExchg, bCode, bNormKey, aExchg, aCode, aNormKey;
	WTSContractInfo* aCInfo = nullptr;
	if (!resolveInstrumentInfo(_bd_mgr, bidInput.c_str(), bCInfo, bExchg, bCode, bNormKey) || bExchg.empty() || bCode.empty() ||
		!resolveInstrumentInfo(_bd_mgr, askInput.c_str(), aCInfo, aExchg, aCode, aNormKey) || aExchg.empty() || aCode.empty())
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "[{}] Quote rejected: unresolved instrument {}/{}", _id.c_str(), bidInput.c_str(), askInput.c_str());
		return {0, 0};
	}
	bidEntrust->setExchange(bExchg.c_str());
	bidEntrust->setCode(bCode.c_str());
	if (bCInfo) bidEntrust->setContractInfo(bCInfo);
	askEntrust->setExchange(aExchg.c_str());
	askEntrust->setCode(aCode.c_str());
	if (aCInfo) askEntrust->setContractInfo(aCInfo);

	// 3. 两腿独立 localid + 各自独立 UserTag (回报侧 parseLocalIdFromTag 按腿各自还原 localid, 不再同号互覆)
	const uint32_t bidLid = makeLocalOrderID();
	const uint32_t askLid = makeLocalOrderID();
	if (bidLid == 0 || askLid == 0 || bidLid == UINT_MAX || askLid == UINT_MAX || bidLid == askLid)
		return {0, 0};
	fmtutil::format_to_n(bidEntrust->getUserTag(), 64, "{}.{}", _order_pattern, bidLid);
	fmtutil::format_to_n(askEntrust->getUserTag(), 64, "{}.{}", _order_pattern, askLid);

	// 4. 按各腿 localid 分别做在册登记与未完成台账预留 (同步回报重入安全)
	markKnownLocalId(bidLid);
	markKnownLocalId(askLid);
	reserveUndoneForOrder(bidLid, bNormKey.c_str(), bidEntrust->getVolume());
	reserveUndoneForOrder(askLid, aNormKey.c_str(), askEntrust->getVolume());

	UftQuotePairRec rec;
	rec.pairKey = bidLid;
	rec.bidLocalId = bidLid;
	rec.askLocalId = askLid;
	rec.stdCode = (bCInfo && strlen(bCInfo->getFullCode()) > 0) ? bCInfo->getFullCode() : bidInput;
	rec.code = bCode;
	rec.exchg = bExchg;
	rec.quoteEntrustID = bidEntrust->getEntrustID();
	{
		std::lock_guard<std::mutex> lk(_mtx_quotes);
		_quote_pairs_by_key[bidLid] = rec;
		_quote_pair_key_by_lid[bidLid] = bidLid;
		_quote_pair_key_by_lid[askLid] = bidLid;
		_quote_tracked_lids_cnt.store(_quote_pair_key_by_lid.size(), std::memory_order_relaxed);
	}

	const uint32_t prevInsertLid = tl_inserting_lid;
	const uint32_t prevInsertLid2 = tl_inserting_lid2;
	const bool prevSawEvent = tl_insert_saw_event;
	tl_inserting_lid = bidLid;
	tl_inserting_lid2 = askLid;
	tl_insert_saw_event = false;
	int32_t ret = 0;
	try
	{
		ret = api->quoteInsert(bidEntrust, askEntrust);
	}
	catch (...)
	{
		tl_inserting_lid = prevInsertLid;
		tl_inserting_lid2 = prevInsertLid2;
		tl_insert_saw_event = prevSawEvent;
		throw;
	}
	const bool sawEvent = tl_insert_saw_event;
	tl_inserting_lid = prevInsertLid;
	tl_inserting_lid2 = prevInsertLid2;
	tl_insert_saw_event = prevSawEvent;

	if (ret < 0)
	{
		if (!sawEvent)
		{
			// 纯本地拒发无同步回报: 双腿台账分别幂等回滚 (封顶扣减不会多扣), 清配对表, 返回 {0,0}
			{
				SpinLock lk(_mtx_pos);
				deductUndoneForOrderLocked(bidLid, bidEntrust->getVolume());
				deductUndoneForOrderLocked(askLid, askEntrust->getVolume());
			}
			{
				std::lock_guard<std::mutex> lk(_mtx_quotes);
				eraseQuotePairLocked(bidLid);
			}
			WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR, "[{}] Quote placing failed: {}", _id, ret);
			return {0, 0};
		}
		// 同步回报已到达: 保留配对记录供后续管理/撤单, 返回真实双腿 localid
		WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
			"[{}] quoteInsert returned {} AFTER synchronous callbacks for pair localids={}/{}, returning real localids", _id, ret, bidLid, askLid);
		return {bidLid, askLid};
	}
	return {bidLid, askLid};
}

bool TraderAdapter::lookupQuotePairKey(uint32_t localid, uint32_t& pairKeyOut) const
{
	if (_quote_tracked_lids_cnt.load(std::memory_order_relaxed) == 0)
		return false;
	std::lock_guard<std::mutex> lk(_mtx_quotes);
	auto it = _quote_pair_key_by_lid.find(localid);
	if (it == _quote_pair_key_by_lid.end())
		return false;
	pairKeyOut = it->second;
	return true;
}

void TraderAdapter::eraseQuotePairLocked(uint32_t pairKey)
{
	auto it = _quote_pairs_by_key.find(pairKey);
	if (it != _quote_pairs_by_key.end())
	{
		_quote_pair_key_by_lid.erase(it->second.bidLocalId);
		_quote_pair_key_by_lid.erase(it->second.askLocalId);
		_quote_pairs_by_key.erase(it);
	}
	_quote_tracked_lids_cnt.store(_quote_pair_key_by_lid.size(), std::memory_order_relaxed);
}

void TraderAdapter::updateQuotePairLegTerminal(uint32_t localid, bool terminal)
{
	if (!terminal || _quote_tracked_lids_cnt.load(std::memory_order_relaxed) == 0)
		return;
	std::lock_guard<std::mutex> lk(_mtx_quotes);
	auto kit = _quote_pair_key_by_lid.find(localid);
	if (kit == _quote_pair_key_by_lid.end())
		return;
	auto pit = _quote_pairs_by_key.find(kit->second);
	if (pit == _quote_pairs_by_key.end())
		return;
	if (pit->second.bidLocalId == localid)
		pit->second.bidTerminal = true;
	if (pit->second.askLocalId == localid)
		pit->second.askTerminal = true;
	if (pit->second.bidTerminal && pit->second.askTerminal)
		eraseQuotePairLocked(pit->first);
}

WTSContractInfo* TraderAdapter::getContract(const char* stdCode)
{
	if (!stdCode || !*stdCode || !_bd_mgr)
		return nullptr;
	WTSContractInfo* cInfo = nullptr;
	std::string exchg, code, normKey;
	resolveInstrumentInfo(_bd_mgr, stdCode, cInfo, exchg, code, normKey);
	return cInfo; // 内部已含权威合约匹配、裸码唯一兜底与三段码品种补全, 查不到返回 nullptr
}

bool TraderAdapter::doCancel(WTSOrderInfo* ordInfo)
{
	if (ordInfo == NULL || !ordInfo->isAlive())
		return false;

	WTSContractInfo* cInfo = ordInfo->getContractInfo();
	if(cInfo == NULL)
		cInfo = _bd_mgr->getContract(ordInfo->getCode(), ordInfo->getExchg());

	//撤单频率检查
	//if (_risk_mon_enabled && !checkCancelLimits(ordInfo->getCode()))
	//	return false;

	WTSEntrustAction* action = WTSEntrustAction::create(ordInfo->getCode(), cInfo->getExchg());
	action->setEntrustID(ordInfo->getEntrustID());
	action->setOrderID(ordInfo->getOrderID());
	int ret = _trader_api ? _trader_api->orderAction(action) : -1;
	bool isSent = (ret >= 0);
	action->release();
	return isSent;
}

bool TraderAdapter::cancel(uint32_t localid)
{
	// 原生 quote 腿绝不走普通 orderAction 撤单: 统一路由到 quoteAction 整对撤销
	uint32_t qpk = 0;
	if (lookupQuotePairKey(localid, qpk))
		return cancelQuote(localid);

	if (_orders == NULL || _orders->size() == 0)
		return false;

	WTSOrderInfo* ordInfo = NULL;
	{
		SpinLock lock(_mtx_orders);
		ordInfo = (WTSOrderInfo*)_orders->grab(localid);
		if (ordInfo == NULL)
			return false;
	}
	
	bool bRet = doCancel(ordInfo);

	//if(_risk_mon_enabled)
	//	_cancel_time_cache[ordInfo->getCode()].emplace_back(TimeUtils::getLocalTimeNow());

	ordInfo->release();

	return bRet;
}

OrderIDs TraderAdapter::cancelAll(const char* stdCode)
{
	OrderIDs ret;

	double actQty = 0;
	bool isAll = strlen(stdCode) == 0;

	// 先在不持 _orders 锁状态下快照 quote 腿集合与待撤配对首腿 id (锁外收集, 不与 _orders 迭代嵌套锁)
	wt_hashset<uint32_t> quote_lids_skip;
	std::vector<uint32_t> quote_pair_leaders;
	{
		std::lock_guard<std::mutex> lk(_mtx_quotes);
		for (const auto& kv : _quote_pairs_by_key) {
			const UftQuotePairRec& rec = kv.second;
			if (rec.bidTerminal && rec.askTerminal)
				continue;
			quote_lids_skip.insert(rec.bidLocalId);
			quote_lids_skip.insert(rec.askLocalId);
			if (isAll || rec.stdCode == stdCode)
				quote_pair_leaders.push_back(rec.bidLocalId);
		}
	}

	if (_orders != NULL && _orders->size() > 0)
	{
		for (auto it = _orders->begin(); it != _orders->end(); it++)
		{
			if (quote_lids_skip.count(it->first) > 0)
				continue; // quote 腿在下方按配对整对撤一次
			WTSOrderInfo* orderInfo = (WTSOrderInfo*)it->second;
			if(!orderInfo->isAlive())
				continue;

			WTSContractInfo* cInfo = orderInfo->getContractInfo();
			if (isAll || strcmp(stdCode, cInfo->getFullCode()) == 0)
			{
				if(doCancel(orderInfo))
				{
					ret.emplace_back(it->first);
					//if (_risk_mon_enabled)
					//	_cancel_time_cache[cInfo->getCode()].emplace_back(TimeUtils::getLocalTimeNow());
				}
			}
		}
	}

	// 原生 quote 配对整对撤 (含尚未产生子单回报而未入 _orders 的新报价对)
	for (uint32_t leadLid : quote_pair_leaders) {
		if (cancelQuote(leadLid))
			ret.emplace_back(leadLid);
	}
	return ret;
}

uint32_t TraderAdapter::getInfos(const char* stdCode)
{
	WTSTradeStateInfo* statInfo = (WTSTradeStateInfo*)_stat_map->get(stdCode);
	if (statInfo == NULL)
		return 0;

	return statInfo->infos();
}

// F-core(2026-09-04): 平仓可平量预扣/归还 (语义与 onPushOrder 首推送扣减/撤单归逐一对齐)
void TraderAdapter::deductCloseAvail(PosItem& pItem, bool isLong, bool isToday, double qty)
{
	double& newavail = isLong ? pItem.l_newavail : pItem.s_newavail;
	double& preavail = isLong ? pItem.l_preavail : pItem.s_preavail;
	if (isToday)
	{
		newavail -= min(newavail, qty);
	}
	else
	{
		double d = min(preavail, qty);
		preavail -= d;
		double left = qty - d;
		if (left > 0)
			newavail -= min(newavail, left);
	}
}

// F-core v3.1 C4(2026-09-11): 归还一律钳制, 防残余泄漏造成可用量无界膨胀(幻影);
// 返回 true = 发生钳制(说明账本与柜台发散, 调用方须告警)
bool TraderAdapter::restoreCloseAvail(PosItem& pItem, bool isLong, bool isToday, double qty)
{
	double& newavail = isLong ? pItem.l_newavail : pItem.s_newavail;
	double& preavail = isLong ? pItem.l_preavail : pItem.s_preavail;
	double  prevol   = isLong ? pItem.l_prevol   : pItem.s_prevol;
	double  newvol   = isLong ? pItem.l_newvol   : pItem.s_newvol;
	bool    clamped  = false;

	if (isToday)
	{
		newavail += qty;
		if (newavail > newvol)
		{
			newavail = newvol;
			clamped = true;
		}
	}
	else
	{
		preavail += qty;
		if (preavail > prevol)
		{
			newavail += (preavail - prevol);
			preavail = prevol;
			if (newavail > newvol)
			{
				newavail = newvol;
				clamped = true;
			}
		}
	}
	return clamped;
}

// F-core v3.1 C2: 平仓下单成功即预冻结(可用量 - 委托量) 并登记台账.
//   唯一冻结点在 closeLong/closeShort, 覆盖报价拆分路径与 stra_exit_* 直通道
void TraderAdapter::freezeCloseAvail(const char* stdCode, bool isLong, bool isToday, double qty, uint32_t localid)
{
	if (qty <= 0.0 || localid == UINT_MAX)
		return;

	// F-core v3.1 D: 持仓账本串行化(短临界区, 叶子函数)
	SpinLock lock(_mtx_pos);
	freezeCloseAvailLocked(stdCode, isLong, isToday, qty, localid);
}

// 加锁版本: 冻结登记 + 可用量扣减(调用方已持 _mtx_pos)
void TraderAdapter::freezeCloseAvailLocked(const char* stdCode, bool isLong, bool isToday, double qty, uint32_t localid)
{
	if (!_close_freeze.reserve(localid, stdCode, isLong, isToday, qty))
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
			"[{}] close freeze reserve FAILED (dup/invalid localid): {} localid={} qty={}",
			_id.c_str(), stdCode, localid, qty);
		return;
	}

	PosItem& pItem = _positions[stdCode];
	deductCloseAvail(pItem, isLong, isToday, qty);
}

// F-core v3.1 D: 他源/残留平仓单的可用量扣减(含打印), 短锁
void TraderAdapter::deductCloseAvailByCode(const char* stdCode, bool isLong, bool isToday, double qty)
{
	SpinLock lock(_mtx_pos);
	PosItem& pItem = _positions[stdCode];
	deductCloseAvail(pItem, isLong, isToday, qty);
	printPosition(stdCode, pItem);
}

// F-core v3.1 C3: 拒单/撤单按台账 exactly-once 归还.
//   未命中台账 = 重复推送/乱序回报/他源镜像单 -> 一律不归还(只计数), 幻影注入在结构上不可能
bool TraderAdapter::releaseCloseAvail(uint32_t localid, bool silentMiss)
{
	CloseFreezeLedger::Entry entry;
	double relQty = 0.0;
	if (!_close_freeze.release(localid, entry, relQty, !silentMiss))
	{
		// F-core v3.1 E: 终态事件未命中台账(重复推送/乱序/他源) -> 触发节流重查兜底; silentMiss 用于内部补偿释放已知已销账场景防监控噪声
		if (!silentMiss)
			requestPosRefresh("ledger miss");
		return false;
	}

	bool clamped = false;
	{
	SpinLock lock(_mtx_pos);
	if (relQty > 0.0)
	{
		PosItem& pItem = _positions[entry.stdCode];
		clamped = restoreCloseAvail(pItem, entry.isLong, entry.isToday, relQty);
		if (clamped)
			_close_freeze.noteClamp();
		printPosition(entry.stdCode.c_str(), pItem);
	}
	}
	if (clamped)
	{
		requestPosRefresh("restore clamp");
		WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
			"[{}] close avail restore CLAMPED (ledger/broker divergence): {} localid={} isLong={} isToday={} restore_qty={}",
			_id.c_str(), entry.stdCode.c_str(), localid, entry.isLong, entry.isToday, relQty);
	}
	return true;
}

// F-core v3.1 E(2026-09-12): 平仓异常 -> 节流重查持仓再基线(自愈兜底).
//   触发: ① 平仓单被拒 ② 台账归还未命中(unmatched) ③ 归还被钳制(clamped)
//   动作: >=10s 才真正发起 queryPositions; 回包由 onRspPosition 按 C6 规则重放
//         (柜台净值 - 在途台账量, 再钳制), 恒为保守方向, 绝不放大可平量
//   不做: 降级重报(平今被拒改开仓重发)、错误码解析
void TraderAdapter::requestPosRefresh(const char* reason)
{
	ITraderApi* api = _trader_api;
	if (api == NULL || _state.load(std::memory_order_acquire) != AS_ALLREADY)
		return;

	uint64_t now = TimeUtils::getLocalTimeNow();
	uint32_t curCount = 0, curSkipped = 0;
	{
		std::lock_guard<std::mutex> prLk(_posRefreshMtx);
		if (_pos_refresh_last_ms.load(std::memory_order_relaxed) != 0 && now - _pos_refresh_last_ms.load(std::memory_order_relaxed) < 10000ULL)
		{
			curSkipped = _pos_refresh_skipped.fetch_add(1, std::memory_order_relaxed) + 1;
			return;
		}
		_pos_refresh_last_ms.store(now, std::memory_order_relaxed);
		curCount = _pos_refresh_count.fetch_add(1, std::memory_order_relaxed) + 1;
		curSkipped = _pos_refresh_skipped.load(std::memory_order_relaxed);
	}
	WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
		"[{}] position re-query triggered by {} (count={}, skipped={})",
		_id.c_str(), reason ? reason : "unknown", curCount, curSkipped);
	if (_trader_api == api)
		api->queryPositions();
}

OrderIDs TraderAdapter::buy(const char* stdCode, double price, double qty, int flag, bool bForceClose, WTSContractInfo* cInfo /* = NULL */)
{
	OrderIDs ret;
	if (qty == 0)
		return ret;
	{
		std::lock_guard<std::mutex> statLk(_stat_map_mtx);
		if (_stat_map == NULL)
			_stat_map = TradeStatMap::create();
	}

	//if(_risk_mon_enabled && !checkOrderLimits(stdCode))
	//{
	//	WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "{} is forbidden to trade", stdCode);
	//	return ret;
	//}

	if (cInfo == NULL) cInfo = getContract(stdCode);
	if (cInfo == NULL || cInfo->getCommInfo() == NULL)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR, "[{}] buy/sell invalid contract code: {}", _id.c_str(), stdCode ? stdCode : "");
		return ret;
	}
	WTSCommodityInfo* commInfo = cInfo->getCommInfo();

	// WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG, "[{}] Buying {} of quantity {}", _id.c_str(), stdCode, qty);

	// F-core v3.1 D(方案2): 拆分只读快照, 不持锁跨越发单
	PosItem pItem;
	WTSTradeStateInfo* statInfo = (WTSTradeStateInfo*)_stat_map->get(stdCode);
	if (statInfo == NULL)
	{
		statInfo = WTSTradeStateInfo::create(stdCode);
		_stat_map->add(stdCode, statInfo, false);
	}
	TradeStatInfo& statItem = statInfo->statInfo();
	static const ActionRuleGroup s_empty_policy_rules;
	const ActionRuleGroup& ruleGP = _policy_mgr ? _policy_mgr->getActionRules(commInfo->getFullPid()) : s_empty_policy_rules;

	double left = qty;

	double unitQty = (price == 0.0) ? cInfo->getMaxMktVol() : cInfo->getMaxLmtVol();
	if (decimal::eq(unitQty, 0))
		unitQty = DBL_MAX;

	for (auto it = ruleGP.begin(); it != ruleGP.end(); it++)
	{
		pItem = getPosSnapshot(stdCode);	// 每条 rule 取最新快照(前序 rule 的预冻结可见)
		const ActionRule& curRule = (*it);
		if (curRule._atype == AT_Open && !bForceClose)
		{
			//先检查是否已经到了限额
			//买入开仓, 即开多仓
			double maxQty = left;

			if (curRule._limit_l != 0)
			{
				if (statItem.l_openvol >= curRule._limit_l)
				{
					WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "[{}] {} long position opened today is up to limit {}", _id.c_str(), stdCode, curRule._limit_l);
					continue;
				}
				else
				{
					maxQty = min(maxQty, curRule._limit_l - statItem.l_openvol);
				}
			}

			if (curRule._limit != 0)
			{
				if (statItem.l_openvol + statItem.s_openvol >= curRule._limit)
				{
					WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "[{}] {} position opened today is up to limit {}", _id.c_str(), stdCode, curRule._limit);
					continue;
				}
				else
				{
					maxQty = min(maxQty, curRule._limit - statItem.l_openvol - statItem.s_openvol);
				}
			}

			//这里还要考虑单笔最大委托数量
			double leftQty = maxQty;
			for (;;)
			{
				double curQty = min(leftQty, unitQty);
				uint32_t localid = openLong(stdCode, price, curQty, flag);
				if (localid != 0 && localid != UINT_MAX) ret.emplace_back(localid);

				leftQty -= curQty;

				if (decimal::eq(leftQty, 0))
					break;
			}

			left -= maxQty;

			WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG,
				"[{}] Signal of buying {} of quantity {} triggered: Opening long of quantity {}", _id.c_str(), stdCode, qty, maxQty);
		}
		else if (curRule._atype == AT_CloseToday)
		{
			double maxQty = 0;
			//如果要区分平昨平今的品种, 则只读取可平今仓即可
			//如果不区分平昨平今的品种, 则读取全部可平, 因为读取可拼今仓也没意义
			if (commInfo->getCoverMode() == CM_CoverToday)
				maxQty = min(left, pItem.s_newavail);	//先看看可平今仓
			else
				maxQty = min(left, pItem.avail_pos(false));


			//如果要检查净今仓，但是昨仓不为0，则跳过该条规则
			if (!bForceClose && curRule._pure && !decimal::eq(pItem.s_prevol, 0.0))
			{
				WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
					"[{}] Closing new short position of {} skipped because of non-zero pre short position", _id.c_str(), stdCode);
				continue;
			}

			//这里还要考虑单笔最大委托数量
			//if (maxQty > 0)
			if (decimal::gt(maxQty, 0))
			{
				double leftQty = maxQty;
				for (;;)
				{
					double curQty = min(leftQty, unitQty);
					uint32_t localid = closeShort(stdCode, price, curQty, (commInfo->getCoverMode() == CM_CoverToday), flag);//如果不支持平今, 则直接下平仓标记即可
					if (localid != 0 && localid != UINT_MAX) ret.emplace_back(localid);


					leftQty -= curQty;

					//if (leftQty == 0)
					if (decimal::eq(leftQty, 0))
						break;
				}
				left -= maxQty;

				if (commInfo->getCoverMode() == CM_CoverToday)
				{
					WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG,
						"[{}] Signal of buying {} of quantity {} triggered: Closing new short of quantity {}", _id.c_str(), stdCode, qty, maxQty);
				}
				else
				{
					WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG,
						"[{}] Signal of buying {} of quantity {} triggered: Closing short of quantity {}", _id.c_str(), stdCode, qty, maxQty);
				}
			}

		}
		else if (curRule._atype == AT_CloseYestoday)
		{
			//平昨比较简单, 因为不需要区分标记
			double maxQty = min(left, pItem.s_preavail);

			//如果要检查净昨仓，但是今仓不为0，则跳过该条规则
			if (!bForceClose && curRule._pure && !decimal::eq(pItem.s_newvol, 0.0))
			{
				WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
					"[{}] Closing pre short position of {} skipped because of non-zero new short position", _id.c_str(), stdCode);
				continue;
			}

			//这里还要考虑单笔最大委托数量
			//if (maxQty > 0)
			if (decimal::gt(maxQty, 0))
			{
				double leftQty = maxQty;
				for (;;)
				{
					double curQty = min(leftQty, unitQty);
					uint32_t localid = closeShort(stdCode, price, curQty, false, flag);//如果不支持平今, 则直接下平仓标记即可
					if (localid != 0 && localid != UINT_MAX) ret.emplace_back(localid);


					leftQty -= curQty;

					//if (leftQty == 0)
					if (decimal::eq(leftQty, 0))
						break;
				}

				left -= maxQty;

				if (commInfo->getCoverMode() == CM_CoverToday)
				{
					WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG,
						"[{}] Signal of buying {} of quantity {} triggered: Closing old short of quantity {}", _id.c_str(), stdCode, qty, maxQty);
				}
				else
				{
					WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG,
						"[{}] Signal of buying {} of quantity {} triggered: Closing short of quantity {}", _id.c_str(), stdCode, qty, maxQty);
				}
			}
		}
		else if (curRule._atype == AT_Close)
		{
			//如果只是平仓, 则分情况处理
			//如果区分平昨平今, 则要先平昨再平今
			//如果不区分平昨平今, 则统一平仓
			if (commInfo->getCoverMode() != CM_CoverToday)
			{
				double maxQty = min(pItem.avail_pos(false), left);

				//if (maxQty > 0)
				if (decimal::gt(maxQty, 0))
				{
					double leftQty = maxQty;
					for (;;)
					{
						double curQty = min(leftQty, unitQty);
						uint32_t localid = closeShort(stdCode, price, curQty, false, flag);
						if (localid != 0 && localid != UINT_MAX) ret.emplace_back(localid);


						leftQty -= curQty;

						//if (leftQty == 0)
						if (decimal::eq(leftQty, 0))
							break;
					}
					left -= maxQty;

					WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG,
						"[{}] Signal of buying {} of quantity {} triggered: Closing short of quantity {}", _id.c_str(), stdCode, qty, maxQty);
				}
			}
			else
			{
				//if (pItem.s_preavail > 0)
				if (decimal::gt(pItem.s_preavail, 0))
				{
					//先将可平昨仓平仓
					double maxQty = min(pItem.s_preavail, qty);
					double leftQty = maxQty;
					for (;;)
					{
						double curQty = min(leftQty, unitQty);
						uint32_t localid = closeShort(stdCode, price, curQty, false, flag);
						if (localid != 0 && localid != UINT_MAX) ret.emplace_back(localid);


						leftQty -= curQty;

						//if (leftQty == 0)
						if (decimal::eq(leftQty, 0))
							break;
					}
					left -= maxQty;

					WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG,
						"[{}] Signal of buying {} of quantity {} triggered: Closing old short of quantity {}", _id.c_str(), stdCode, qty, maxQty);
				}

				//if (left > 0 && pItem.s_newavail > 0)
				if (decimal::gt(left, 0) && decimal::gt(pItem.s_newavail, 0))
				{
					//再将可平今仓平仓
					//TODO: 这里还有一个控制, 就是强制锁今仓的话, 这段逻辑就跳过去了
					double maxQty = min(pItem.s_newavail, left);
					double leftQty = maxQty;
					for (;;)
					{
						double curQty = min(leftQty, unitQty);
						uint32_t localid = closeShort(stdCode, price, curQty, true, flag);
						if (localid != 0 && localid != UINT_MAX) ret.emplace_back(localid);


						leftQty -= curQty;

						//if (leftQty == 0)
						if (decimal::eq(leftQty, 0))
							break;
					}
					left -= maxQty;

					WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG,
						"[{}] Signal of buying {} of quantity {} triggered: Closing new short of quantity {}", _id.c_str(), stdCode, qty, maxQty);
				}
			}
		}

		if (left == 0)
			break;
	}

	if (left > 0)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,
			"[{}] Signal of buying {} of quantity {} left quantity of {} not triggered", _id.c_str(), stdCode, qty, left);
	}

	return ret;
}

OrderIDs TraderAdapter::sell(const char* stdCode, double price, double qty, int flag, bool bForceClose, WTSContractInfo* cInfo /* = NULL */)
{
	OrderIDs ret;
	if (qty == 0)
		return ret;
	{
		std::lock_guard<std::mutex> statLk(_stat_map_mtx);
		if (_stat_map == NULL)
			_stat_map = TradeStatMap::create();
	}

	//if (_risk_mon_enabled && !checkOrderLimits(stdCode))
	//{
	//	WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "{} is forbidden to trade", stdCode);
	//	return ret;
	//}

	if (cInfo == NULL) cInfo = getContract(stdCode);
	if (cInfo == NULL || cInfo->getCommInfo() == NULL)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR, "[{}] buy/sell invalid contract code: {}", _id.c_str(), stdCode ? stdCode : "");
		return ret;
	}
	WTSCommodityInfo* commInfo = cInfo->getCommInfo();

	// F-core v3.1 D(方案2): 拆分只读快照, 不持锁跨越发单
	PosItem pItem;
	WTSTradeStateInfo* statInfo = (WTSTradeStateInfo*)_stat_map->get(stdCode);
	if (statInfo == NULL)
	{
		statInfo = WTSTradeStateInfo::create(stdCode);
		_stat_map->add(stdCode, statInfo, false);
	}
	TradeStatInfo& statItem = statInfo->statInfo();

	static const ActionRuleGroup s_empty_policy_rules;
	const ActionRuleGroup& ruleGP = _policy_mgr ? _policy_mgr->getActionRules(commInfo->getFullPid()) : s_empty_policy_rules;

	double left = qty;

	double unitQty = (price == 0.0) ? cInfo->getMaxMktVol() : cInfo->getMaxLmtVol();
	if (decimal::eq(unitQty, 0))
		unitQty = DBL_MAX;

	for (auto it = ruleGP.begin(); it != ruleGP.end(); it++)
	{
		pItem = getPosSnapshot(stdCode);	// 每条 rule 取最新快照(前序 rule 的预冻结可见)
		const ActionRule& curRule = (*it);
		if (curRule._atype == AT_Open && !bForceClose)
		{
			//先检查是否已经到了限额
			//买入开仓, 即开多仓
			double maxQty = left;

			if (curRule._limit_s != 0)
			{
				if (statItem.s_openvol >= curRule._limit_s)
				{
					WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "[{}] {} short position opened today is up to limit {}", _id.c_str(), stdCode, curRule._limit_l);
					continue;
				}
				else
				{
					maxQty = min(maxQty, curRule._limit_s - statItem.s_openvol);
				}
			}

			if (curRule._limit != 0)
			{
				if (statItem.l_openvol + statItem.s_openvol >= curRule._limit)
				{
					WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "[{}] {} position opened today is up to limit {}", _id.c_str(), stdCode, curRule._limit);
					continue;
				}
				else
				{
					maxQty = min(maxQty, curRule._limit - statItem.l_openvol - statItem.s_openvol);
				}
			}

			//这里还要考虑单笔最大委托数量
			double leftQty = maxQty;
			for (;;)
			{
				double curQty = min(leftQty, unitQty);
				uint32_t localid = openShort(stdCode, price, curQty, flag);
				if (localid != 0 && localid != UINT_MAX) ret.emplace_back(localid);

				leftQty -= curQty;

				if (decimal::eq(leftQty, 0))
					break;
			}

			left -= maxQty;

			WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG,
				"[{}] Signal of selling {} of quantity {} triggered: Opening short of quantity {}", _id.c_str(), stdCode, qty, maxQty);
		}
		else if (curRule._atype == AT_CloseToday)
		{
			double maxQty = 0;
			//如果要区分平昨平今的品种, 则只读取可平今仓即可
			//如果不区分平昨平今的品种, 则读取全部可平, 因为读取可平今仓也没意义
			if (commInfo->getCoverMode() == CM_CoverToday)
				maxQty = min(left, pItem.l_newavail);	//先看看可平今仓
			else
				maxQty = min(left, pItem.avail_pos(true));

			//如果要检查净今仓，但是昨仓不为0，则跳过该条规则
			if (!bForceClose && curRule._pure && !decimal::eq(pItem.l_prevol, 0.0))
			{
				WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
					"[{}] Closing new long position of {} skipped because of non-zero pre long position", _id.c_str(), stdCode);
				continue;
			}

			//这里还要考虑单笔最大委托数量
			if (decimal::gt(maxQty, 0))
			{
				double leftQty = maxQty;
				for (;;)
				{
					double curQty = min(leftQty, unitQty);
					uint32_t localid = closeLong(stdCode, price, curQty, (commInfo->getCoverMode() == CM_CoverToday), flag);//如果不支持平今, 则直接下平仓标记即可
					if (localid != 0 && localid != UINT_MAX) ret.emplace_back(localid);


					leftQty -= curQty;

					if (decimal::eq(leftQty, 0))
						break;
				}
				left -= maxQty;

				if (commInfo->getCoverMode() == CM_CoverToday)
				{
					WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG,
						"[{}] Signal of selling {} of quantity {} triggered: Closing new long of quantity {}", _id.c_str(), stdCode, qty, maxQty);
				}
				else
				{
					WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG,
						"[{}] Signal of selling {} of quantity {} triggered: Closing long of quantity {}", _id.c_str(), stdCode, qty, maxQty);
				}
			}

		}
		else if (curRule._atype == AT_CloseYestoday)
		{
			//平昨比较简单, 因为不需要区分标记
			double maxQty = min(left, pItem.l_preavail);

			//如果要检查净昨仓，但是今仓不为0，则跳过该条规则
			if (!bForceClose && curRule._pure && !decimal::eq(pItem.l_newvol, 0.0))
			{
				WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
					"[{}] Closing pre long position of {} skipped because of non-zero new long position", _id.c_str(), stdCode);
				continue;
			}

			//这里还要考虑单笔最大委托数量
			if (decimal::gt(maxQty, 0))
			{
				double leftQty = maxQty;
				for (;;)
				{
					double curQty = min(leftQty, unitQty);
					uint32_t localid = closeLong(stdCode, price, curQty, false, flag);//如果不支持平今, 则直接下平仓标记即可
					if (localid != 0 && localid != UINT_MAX) ret.emplace_back(localid);


					leftQty -= curQty;

					if (decimal::eq(leftQty, 0))
						break;
				}
				left -= maxQty;

				if (commInfo->getCoverMode() == CM_CoverToday)
				{
					WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG,
						"[{}] Signal of selling {} of quantity {} triggered: Closing old long of quantity {}", _id.c_str(), stdCode, qty, maxQty);
				}
				else
				{
					WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG,
						"[{}] Signal of selling {} of quantity {} triggered: Closing long of quantity {}", _id.c_str(), stdCode, qty, maxQty);
				}
			}
		}
		else if (curRule._atype == AT_Close)
		{
			//如果只是平仓, 则分情况处理
			//如果区分平昨平今, 则要先平昨再平今
			//如果不区分平昨平今, 则统一平仓
			if (commInfo->getCoverMode() != CM_CoverToday)
			{
				double maxQty = min(pItem.avail_pos(true), left);	//不区分平昨平今, 则读取全部可平量
				if (decimal::gt(maxQty, 0))
				{
					double leftQty = maxQty;
					for (;;)
					{
						double curQty = min(leftQty, unitQty);
						uint32_t localid = closeLong(stdCode, price, curQty, false, flag);
						if (localid != 0 && localid != UINT_MAX) ret.emplace_back(localid);


						leftQty -= curQty;

						if (decimal::eq(leftQty, 0))
							break;
					}
					left -= maxQty;

					WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG,
						"[{}] Signal of selling {} of quantity {} triggered: Closing long of quantity {}", _id.c_str(), stdCode, qty, maxQty);
				}

			}
			else
			{
				if (decimal::gt(left, 0) && decimal::gt(pItem.l_preavail, 0))
				{
					//先将可平昨仓平仓
					double maxQty = min(pItem.l_preavail, qty);
					if (decimal::gt(maxQty, 0))
					{
						double leftQty = maxQty;
						for (;;)
						{
							double curQty = min(leftQty, unitQty);
							uint32_t localid = closeLong(stdCode, price, curQty, false, flag);
							if (localid != 0 && localid != UINT_MAX) ret.emplace_back(localid);


							leftQty -= curQty;

							if (decimal::eq(leftQty, 0))
								break;
						}
						left -= maxQty;

						WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG,
							"[{}] Signal of selling {} of quantity {} triggered: Closing old long of quantity {}", _id.c_str(), stdCode, qty, maxQty);
					}

				}

				if (decimal::gt(left, 0) && decimal::gt(pItem.l_newavail, 0))
				{
					//再将可平今仓平仓
					//TODO: 这里还有一个控制, 就是强制锁今仓的话, 这段逻辑就跳过去了
					double maxQty = min(pItem.l_newavail, left);
					if (decimal::gt(maxQty, 0))
					{
						double leftQty = maxQty;
						for (;;)
						{
							double curQty = min(leftQty, unitQty);
							uint32_t localid = closeLong(stdCode, price, curQty, true, flag);
							if (localid != 0 && localid != UINT_MAX) ret.emplace_back(localid);


							leftQty -= curQty;

							if (decimal::eq(leftQty, 0))
								break;
						}
						left -= maxQty;

						WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG,
							"[{}] Signal of selling {} of quantity {} triggered: Closing new long of quantity {}", _id.c_str(), stdCode, qty, maxQty);
					}

				}
			}
		}

		if (left == 0)
			break;
	}

	if (left > 0)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,
			"[{}] Signal of buying {} of quantity {} left quantity of {} not triggered", _id.c_str(), stdCode, qty, left);
	}

	return ret;
}


uint32_t TraderAdapter::openLong(const char* stdCode, double price, double qty, int flag /* = 0 */)
{
	//if (_risk_mon_enabled && !checkOrderLimits(stdCode))
	//{
	//	WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "{} is forbidden to trade", stdCode);
	//	return 0;
	//}

	WTSEntrust* entrust = WTSEntrust::create(stdCode, qty, price);
	if(price == 0.0)
	{
		entrust->setPriceType(WPT_ANYPRICE);
	}
	else
	{
		entrust->setPriceType(WPT_LIMITPRICE);
	}
	entrust->setOrderFlag((WTSOrderFlag)(WOF_NOR + flag));

	entrust->setDirection(WDT_LONG);
	entrust->setOffsetType(WOT_OPEN);

	// F2: 未完成量预留在 doEntrust 内拿到 localid 后原子登记 (此处不再重复 +qty)

	uint32_t ret = doEntrust(entrust, stdCode);
	entrust->release();
	return ret;
}

std::pair<uint32_t, uint32_t> TraderAdapter::quote(const char* stdCode, double bidPrice, double bidQty,
                                                       double askPrice, double askQty, int flag /* = 0 */)
{
	// 原生 quote 必须双腿同时正手数有效价 (无单腿/零手数表示)
	if (!(bidQty >= 1.0 && askQty >= 1.0 && bidPrice > 0.0 && askPrice > 0.0) ||
	    !std::isfinite(bidQty) || !std::isfinite(askQty) || !std::isfinite(bidPrice) || !std::isfinite(askPrice))
		return {0, 0};

	WTSContractInfo* cInfo = getContract(stdCode);
	if (cInfo == NULL)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,
			"[{}] Quote contract not found: {}", _id, stdCode);
		return {0, 0};
	}

	// 买腿
	WTSEntrust* bidEntrust = WTSEntrust::create(stdCode, bidQty, bidPrice);
	bidEntrust->setPriceType(WPT_LIMITPRICE);
	bidEntrust->setOrderFlag(WOF_QUOTE);   // broker 中立通用枚举
	bidEntrust->setDirection(WDT_LONG);
	bidEntrust->setOffsetType(WOT_OPEN);
	bidEntrust->setContractInfo(cInfo);

	// 卖腿
	WTSEntrust* askEntrust = WTSEntrust::create(stdCode, askQty, askPrice);
	askEntrust->setPriceType(WPT_LIMITPRICE);
	askEntrust->setOrderFlag(WOF_QUOTE);
	askEntrust->setDirection(WDT_SHORT);
	askEntrust->setOffsetType(WOT_OPEN);
	askEntrust->setContractInfo(cInfo);

	// 双腿独立 localid 在 doQuoteEntrust 内分别预留 undone 台账, 此处不再重复 updateUndone
	std::pair<uint32_t, uint32_t> ids = doQuoteEntrust(bidEntrust, askEntrust, stdCode);

	bidEntrust->release();
	askEntrust->release();
	return ids;
}

bool TraderAdapter::cancelQuote(uint32_t localid)
{
	// 原生配对表路径: 使用配对共享 quoteEntrustID 一次 quoteAction 撤整对,
	// 不依赖单腿终态后可能被 _orders 移除的活单记录 (支持子单 OrderId 未回报前的网关层撤单重试)。
	{
		UftQuotePairRec rec;
		bool found = false;
		{
			std::lock_guard<std::mutex> lk(_mtx_quotes);
			auto kit = _quote_pair_key_by_lid.find(localid);
			if (kit != _quote_pair_key_by_lid.end()) {
				auto pit = _quote_pairs_by_key.find(kit->second);
				if (pit != _quote_pairs_by_key.end()) {
					rec = pit->second;
					found = true;
				}
			}
		}
		if (found) {
			if ((rec.bidTerminal && rec.askTerminal) || _trader_api == NULL)
				return false;
			WTSEntrustAction* action = WTSEntrustAction::create(rec.code.c_str(), rec.exchg.c_str());
			if (action == NULL)
				return false;
			action->setEntrustID(rec.quoteEntrustID.c_str());
			action->setActionFlag(WAF_CANCEL);
			action->setBusinessType(BT_CASH);
			action->setUserTag("");
			int qret = _trader_api->quoteAction(action);
			action->release();
			return (qret >= 0);
		}
	}

	// 非本进程配对表内的 localid: 回退原有按 _orders 查找逻辑
	if (_orders == NULL || _orders->size() == 0)
		return false;
	if (_trader_api == NULL)
		return false;

	WTSOrderInfo* ordInfo = NULL;
	{
		SpinLock lock(_mtx_orders);
		ordInfo = (WTSOrderInfo*)_orders->grab(localid);
		if (ordInfo == NULL)
			return false;
	}

	if (!ordInfo->isAlive())
	{
		ordInfo->release();
		return false;
	}

	WTSContractInfo* cInfo = ordInfo->getContractInfo();
	if (cInfo == NULL)
		cInfo = _bd_mgr->getContract(ordInfo->getCode(), ordInfo->getExchg());

	WTSEntrustAction* action = WTSEntrustAction::create(ordInfo->getCode(), cInfo->getExchg());
	action->setEntrustID(ordInfo->getEntrustID());
	action->setOrderID(ordInfo->getOrderID());

	// 走 ITraderApi::quoteAction 抽象, broker 适配层据 OrderFlag/上下文路由到 ReqQuoteAction
	int ret = _trader_api ? _trader_api->quoteAction(action) : -1;
	action->release();
	ordInfo->release();
	return (ret >= 0);
}

void TraderAdapter::onPushQuote(WTSEntrust* quoteInfo)
{
	// quote 状态推送的通用入口, 不感知 broker 来源
	// 本轮 L0 仅记录日志; P7 phase 再扩 IUftStraCtx::on_quote_update 回调
	if (quoteInfo == NULL)
		return;
	WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO,
		"[{}] Quote pushed: {}.{} entrustID={} bid={}@{} ask={}@{}",
		_id, quoteInfo->getExchg(), quoteInfo->getCode(),
		quoteInfo->getEntrustID(),
		quoteInfo->getVolume(), quoteInfo->getPrice(),
		quoteInfo->getVolume(), quoteInfo->getPrice());
}

uint32_t TraderAdapter::openShort(const char* stdCode, double price, double qty, int flag/* = 0*/)
{
	//if (_risk_mon_enabled && !checkOrderLimits(stdCode))
	//{
	//	WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "{} is forbidden to trade", stdCode);
	//	return 0;
	//}

	WTSEntrust* entrust = WTSEntrust::create(stdCode, qty, price);
	if (price == 0.0)
	{
		entrust->setPriceType(WPT_ANYPRICE);
	}
	else
	{
		entrust->setPriceType(WPT_LIMITPRICE);
	}
	entrust->setOrderFlag((WTSOrderFlag)(WOF_NOR + flag));

	entrust->setDirection(WDT_SHORT);
	entrust->setOffsetType(WOT_OPEN);

	// F2: 未完成量预留在 doEntrust 内拿到 localid 后原子登记 (此处不再重复 +qty)

	uint32_t ret = doEntrust(entrust, stdCode);
	entrust->release();
	return ret;
}

uint32_t TraderAdapter::closeLong(const char* stdCode, double price, double qty, bool isToday /* = false */, int flag/* = 0*/)
{
	//if (_risk_mon_enabled && !checkOrderLimits(stdCode))
	//{
	//	WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "{} is forbidden to trade", stdCode);
	//	return 0;
	//}

	WTSEntrust* entrust = WTSEntrust::create(stdCode, qty, price);
	if (price == 0.0)
	{
		entrust->setPriceType(WPT_ANYPRICE);
	}
	else
	{
		entrust->setPriceType(WPT_LIMITPRICE);
	}
	entrust->setOrderFlag((WTSOrderFlag)(WOF_NOR + flag));

	entrust->setDirection(WDT_LONG);
	entrust->setOffsetType(isToday ? WOT_CLOSETODAY : WOT_CLOSE);

	// F2: 未完成量预留在 doEntrust 内拿到 localid 后原子登记 (此处不再重复 +qty)

	uint32_t ret = doEntrust(entrust, stdCode);
	// F2: 平仓预冻结已前移至 doEntrust 内 orderInsert 之前完成 (防同步拒单先释放后冻结竞态)
	entrust->release();
	return ret;
}

uint32_t TraderAdapter::closeShort(const char* stdCode, double price, double qty, bool isToday /* = false */, int flag/* = 0*/)
{
	//if (_risk_mon_enabled && !checkOrderLimits(stdCode))
	//{
	//	WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "{} is forbidden to trade", stdCode);
	//	return 0;
	//}

	WTSEntrust* entrust = WTSEntrust::create(stdCode, qty, price);
	if (price == 0.0)
	{
		entrust->setPriceType(WPT_ANYPRICE);
	}
	else
	{
		entrust->setPriceType(WPT_LIMITPRICE);
	}
	entrust->setOrderFlag((WTSOrderFlag)(WOF_NOR + flag));

	entrust->setDirection(WDT_SHORT);
	entrust->setOffsetType(isToday ? WOT_CLOSETODAY : WOT_CLOSE);

	// F2: 未完成量预留在 doEntrust 内拿到 localid 后原子登记 (此处不再重复 +qty)

	uint32_t ret = doEntrust(entrust, stdCode);
	// F2: 平仓预冻结已前移至 doEntrust 内 orderInsert 之前完成
	entrust->release();
	return ret;
}


#pragma region "ITraderSpi接口"
void TraderAdapter::handleEvent(WTSTraderEvent e, int32_t ec)
{
	if(e == WTE_Connect)
	{
		if(ec == 0)
		{
			_state = AS_LOGINING; // F2: 重连进入登录态, 避免重连期间 _state 停留 AS_ALLREADY
			if (_cfg != NULL && _trader_api != NULL)
				_trader_api->login(_cfg->getCString("user"), _cfg->getCString("pass"), _cfg->getCString("product"));
			else
				WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "[{}] Skip login on WTE_Connect: channel config (_cfg) is null (initExt mode)", _id.c_str());
		}
		else
		{
			WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,"[{}] Trading channel connecting failed: {}", _id.c_str(), ec);
		}
	}
	else if(e == WTE_Close)
	{
		_state = AS_NOTLOGIN; // F2: 断连即更新状态, 防 _state 残留 AS_ALLREADY 让依赖就绪态的查询/Z1 误跑
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,"[{}] Trading channel disconnected: {}", _id.c_str(), ec);
		for (auto sink : snapshotSinks())
			if (sink) sink->on_channel_lost();
	}
}

void TraderAdapter::onLoginResult(bool bSucc, const char* msg, uint32_t tradingdate)
{
	if(!bSucc)
	{
		_state = AS_LOGINFAILED;
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,"[{}] Trader login failed: {}", _id.c_str(), msg);
	}
	else
	{
		_state = AS_LOGINED;
		WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO,"[{}] Trader login succeed, trading date: {}", _id.c_str(), tradingdate);
		_trading_day = tradingdate;
		if (_trader_api)
			_trader_api->queryPositions();	//查持仓
	}
}

void TraderAdapter::onLogout()
{
	_state = AS_NOTLOGIN;
}

void TraderAdapter::onRspEntrust(WTSEntrust* entrust, WTSError *err)
{
	if (!entrust || !err || err->getErrorCode() == WEC_NONE)
		return;

	WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR, "{}", err->getMessage() ? err->getMessage() : "");

	// F2: 合约解析兜底 (CTP OnErrRtn 回显可能 ExchangeID 为空导致精确 exchg 查不到 -> 再按纯代码查一次)
	WTSContractInfo* cInfo = _bd_mgr ? _bd_mgr->getContract(entrust->getCode(), entrust->getExchg()) : nullptr;
	if (cInfo == NULL && _bd_mgr)
		cInfo = _bd_mgr->getContract(entrust->getCode(), "");

	// F2: usertag 严格解析本通道 localid (非本通道单既不扣账也不通知)
	uint32_t localid = parseLocalIdFromTag(entrust->getUserTag());
	if (localid == 0)
		return;
	if (tl_inserting_lid != 0 && localid == tl_inserting_lid)
		tl_insert_saw_event = true;

	std::string stdCode = cInfo ? std::string(cInfo->getFullCode()) : std::string(entrust->getCode());
	// 台账里若已有该 localid 记录, 优先用台账记录的原下单 key 对齐
	{
		SpinLock lk(_mtx_pos);
		auto it = _undone_by_lid.find(localid);
		if (it != _undone_by_lid.end() && !it->second.first.empty())
			stdCode = it->second.first;
	}

	bool isOpen = (entrust->getOffsetType() == WOT_OPEN);
	bool isToday = (entrust->getOffsetType() == WOT_CLOSETODAY);
	bool isLong = (entrust->getDirection() == WDT_LONG);
	double qty = entrust->getVolume();
	std::string action = isOpen ? "open " : (isToday ? "closetoday " : "close ");
	action += isLong ? "long" : "short";

	WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,
		"[{}] Order placing failed: {}, instrument: {}, action: {}, qty: {}",
		_id.c_str(), err->getMessage() ? err->getMessage() : "", entrust->getCode(), action.c_str(), qty);

	// F2: 按 localid 恰好一次发 on_entrust(false), 不再用「全合约 undone==0」伪去重吞掉真实拒单或重复上报
	notifyRejectEntrustOnce(localid, stdCode, qty, !isOpen, err->getMessage());
}

void TraderAdapter::onRspAccount(WTSArray* ayAccounts)
{
	if(_state == AS_TRADES_QRYED)
	{
		_state = AS_ALLREADY;

		WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO, "[{}] Trading channel ready", _id.c_str());
		for (auto sink : snapshotSinks())
			if (sink) sink->on_channel_ready(_trading_day);
	}
}

void TraderAdapter::onRspPosition(const WTSArray* ayPositions)
{
	if (ayPositions && ayPositions->size() > 0)
	{
		for (auto it = ayPositions->begin(); it != ayPositions->end(); it++)
		{
			WTSPositionItem* pItem = (WTSPositionItem*)(*it);
			WTSContractInfo* cInfo = _bd_mgr->getContract(pItem->getCode(), pItem->getExchg());
			if (cInfo == NULL)
				continue;

			std::string stdCode = cInfo->getFullCode();

			// F-core v3.1 D: 短锁写入本合约持仓(重基线)
			SpinLock lockPos(_mtx_pos);
			PosItem& pos = _positions[stdCode];
			// F-core v3.1 C6: 柜台 avail 是"查询处理时刻"的净值(已含当时在途冻结).
			//   本进程台账中仍在途的平仓单必须再扣一次, 否则快照回包会把下单时点的
			//   预冻结抹掉(查询在途期间的预扣丢失) -> 超量平仓窗口. 方向恒为保守:
			//   在途单终态(撤/拒)时由台账归还, 恰好抵回.
			if (pItem->getDirection() == WDT_LONG)
			{
				pos.l_newvol = pItem->getNewPosition();
				pos.l_prevol = pItem->getPrePosition();
				pos.l_newavail = std::max(0.0, std::min(
					pItem->getAvailNewPos() - _close_freeze.pendingQty(stdCode, true, 0), pos.l_newvol));
				pos.l_preavail = std::max(0.0, std::min(
					pItem->getAvailPrePos() - _close_freeze.pendingQty(stdCode, true, 1), pos.l_prevol));
			}
			else
			{
				pos.s_newvol = pItem->getNewPosition();
				pos.s_prevol = pItem->getPrePosition();
				pos.s_newavail = std::max(0.0, std::min(
					pItem->getAvailNewPos() - _close_freeze.pendingQty(stdCode, false, 0), pos.s_newvol));
				pos.s_preavail = std::max(0.0, std::min(
					pItem->getAvailPrePos() - _close_freeze.pendingQty(stdCode, false, 1), pos.s_prevol));
			}
		}

		// F-core v3.1 D(方案2): 锁内快照 -> 锁外回调(sink 可能反向进入 adapter)
		std::vector<std::pair<std::string, PosItem>> posSnapshot;
		{
			SpinLock lockPos(_mtx_pos);
			posSnapshot.reserve(_positions.size());
			for (auto it = _positions.begin(); it != _positions.end(); it++)
				posSnapshot.emplace_back(it->first, it->second);
		}
		const std::vector<ITrdNotifySink*> posSinksSnap = snapshotSinks();
		for (auto it = posSnapshot.begin(); it != posSnapshot.end(); it++)
		{
			const char* stdCode = it->first.c_str();
			const PosItem& pItem = it->second;
			printPosition(stdCode, pItem);
			for (auto sink : posSinksSnap)
			{
				sink->on_position(stdCode, true, pItem.l_prevol, pItem.l_preavail, pItem.l_newvol, pItem.l_newavail, _trading_day);
				sink->on_position(stdCode, false, pItem.s_prevol, pItem.s_preavail, pItem.s_newvol, pItem.s_newavail, _trading_day);
			}
		}
	}

	WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO,"[{}] Position data updated", _id.c_str());

	// F-core v3.1 C7: 平仓预冻结台账巡检计数(冻结/归还/全成交/未命中/钳制)
	{
		auto st = _close_freeze.stats();
		WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO,
			"[{}] close-freeze ledger: live={} reserved={} released={} filled_out={} unmatched={} clamped={} released_qty={} rebaseline={} rebaseline_skipped={}",
			_id.c_str(), _close_freeze.size(), st.reserved, st.released, st.filled_out,
			st.unmatched, st.clamped, st.released_qty, _pos_refresh_count.load(), _pos_refresh_skipped.load());
	}

	if (_state == AS_LOGINED)
	{
		_state = AS_POSITION_QRYED;

		if (_trader_api)
			_trader_api->queryOrders();
	}
}

void TraderAdapter::onRspOrders(const WTSArray* ayOrders)
{
	if (ayOrders)
	{
		if (_orders == NULL)
			_orders = OrderMap::create();

		// 复核修正 (P1-11): 先在锁外把回放存活单预构建到本地临时台账, 循环结束后在一个短临界区内一次性原子替换成员台账,
		// 彻底消除原「先 clear 再逐笔跨锁 reserve/seed」过程中 _undone 半空窗口内实时成交/撤单查不到 lid 扣 0 的问题。
		wt_hashmap<uint32_t, std::pair<std::string, double>> tmpUndoneByLid;
		wt_hashmap<std::string, double> tmpUndoneQty;
		std::vector<std::pair<uint32_t, CloseFreezeLedger::Entry>> tmpFreezeEntries;
		auto addLocalUndone = [](wt_hashmap<uint32_t, std::pair<std::string, double>>& mByLid, wt_hashmap<std::string, double>& mQty, uint32_t lid, const std::string& k, double q) {
			if (lid == 0 || lid == UINT32_MAX || !(q > 0.0)) return;
			auto it = mByLid.find(lid);
			if (it != mByLid.end())
			{
				double delta = q - it->second.second;
				it->second.second = q;
				mQty[it->second.first] += delta;
				if (mQty[it->second.first] < 0.0) mQty[it->second.first] = 0.0;
				return;
			}
			mByLid[lid] = std::make_pair(k, q);
			mQty[k] += q;
		};

		for (auto it = ayOrders->begin(); it != ayOrders->end(); it++)
		{
			WTSOrderInfo* orderInfo = (WTSOrderInfo*)(*it);
			if (orderInfo == NULL)
				continue;

			WTSContractInfo* cInfo = _bd_mgr ? _bd_mgr->getContract(orderInfo->getCode(), orderInfo->getExchg()) : NULL;
			if (cInfo == NULL)
				continue;

			bool isBuy = (orderInfo->getDirection() == WDT_LONG && orderInfo->getOffsetType() == WOT_OPEN) || (orderInfo->getDirection() == WDT_SHORT && orderInfo->getOffsetType() != WOT_OPEN);

			std::string stdCode = cInfo->getFullCode();

			_orderids.insert(orderInfo->getOrderID());		

			//更新统计信息
			WTSTradeStateInfo* statInfo = (WTSTradeStateInfo*)_stat_map->get(stdCode.c_str());
			if (statInfo == NULL)
			{
				statInfo = WTSTradeStateInfo::create(stdCode.c_str());
				_stat_map->add(stdCode, statInfo, false);
			}
			TradeStatInfo& statItem = statInfo->statInfo();
			statItem._infos++;	//无论什么状态，挂单信息量+1
			if (isBuy)
			{
				statItem.b_orders++;
				statItem.b_ordqty += orderInfo->getVolume();

				if (orderInfo->isError())
				{
					statItem.b_wrongs++;
					statItem.b_wrongqty += orderInfo->getVolume() - orderInfo->getVolTraded();
				}
				else if (orderInfo->getOrderState() == WOS_Canceled)
				{
					if (orderInfo->getOrderFlag() == WOF_NOR || orderInfo->getOrderFlag() == WOF_QUOTE)
					{
						statItem.b_cancels++;
						statItem.b_canclqty += orderInfo->getVolume() - orderInfo->getVolTraded();
					}
					else
					{
						statItem.b_auto_cancels++;
						statItem.b_auto_canclqty += orderInfo->getVolume() - orderInfo->getVolTraded();
					}

					//撤单信息量+1
					statItem._infos++;
				}

			}
			else
			{
				statItem.s_orders++;
				statItem.s_ordqty += orderInfo->getVolume();

				if (orderInfo->isError())
				{
					statItem.s_wrongs++;
					statItem.s_wrongqty += orderInfo->getVolume() - orderInfo->getVolTraded();
				}
				else if (orderInfo->getOrderState() == WOS_Canceled)
				{
					if (orderInfo->getOrderFlag() == WOF_NOR || orderInfo->getOrderFlag() == WOF_QUOTE)
					{
						statItem.s_cancels++;
						statItem.s_canclqty += orderInfo->getVolume() - orderInfo->getVolTraded();
					}
					else
					{
						statItem.s_auto_cancels++;
						statItem.s_auto_canclqty += orderInfo->getVolume() - orderInfo->getVolTraded();
					}

					//撤单信息量+1
					statItem._infos++;
				}
			}

			if (!orderInfo->isAlive())
				continue;

			if (!StrUtil::startsWith(orderInfo->getUserTag(), _order_pattern.c_str(), false))
				continue;;

			uint32_t localid = parseLocalIdFromTag(orderInfo->getUserTag());
			if (localid == 0)
				continue;

			// F-core v3.1 C5/C6: 存活平仓单台账播种
			//   (其冻结已含在登录持仓查询的 avail 净值中 -> 视同已预扣)
			// v3.2-P1: 此处不再写入 _known_localids —— 登录回放单非本进程所下,
			//   其成交属幽灵/残留成交, 必须保留 ORPHAN FILL 告警能力;
			//   C5 own 判定由台账播种条目覆盖, 不受影响
			if (orderInfo->getOffsetType() != WOT_OPEN)
			{
				CloseFreezeLedger::Entry fe;
				fe.stdCode = stdCode;
				fe.qty = orderInfo->getVolLeft();
				fe.traded = 0.0;
				fe.isLong = (orderInfo->getDirection() == WDT_LONG);
				fe.isToday = (orderInfo->getOffsetType() == WOT_CLOSETODAY);
				tmpFreezeEntries.emplace_back(localid, fe);
			}

			{
				SpinLock lock(_mtx_orders);
				_orders->add(localid, orderInfo);
			}

			// F-core v3.1 D / F2: 按 localid 台账登记回放存活单的未完成量 (后续成交/撤单按同一台账封顶扣减)
			addLocalUndone(tmpUndoneByLid, tmpUndoneQty, localid, stdCode, orderInfo->getVolLeft());
		}

		// 复核修正: 单个短临界区一次性原子替换 _undone_by_lid / _undone_qty / _close_freeze 三张表 (锁序 _mtx_pos -> _close_freeze._mtx 与既有 noteClamp 一致)
		{
			SpinLock lockPos(_mtx_pos);
			_undone_by_lid.swap(tmpUndoneByLid);
			_undone_qty.swap(tmpUndoneQty);
			_close_freeze.replaceAll(tmpFreezeEntries);
		}

		// F-core v3.1 D: 锁内快照, 锁外打印
		std::vector<std::pair<std::string, double>> undoneSnapshot;
		{
			SpinLock lockPos(_mtx_pos);
			undoneSnapshot.reserve(_undone_qty.size());
			for (auto it = _undone_qty.begin(); it != _undone_qty.end(); it++)
				undoneSnapshot.emplace_back(it->first, it->second);
		}
		for (auto it = undoneSnapshot.begin(); it != undoneSnapshot.end(); it++)
		{
			const char* stdCode = it->first.c_str();
			const double& curQty = it->second;

			WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO, 
				"[{}]{} undone quantity {}", _id.c_str(), stdCode, curQty);
		}
	}

	if (_state == AS_POSITION_QRYED)
	{
		_state = AS_ORDERS_QRYED;

		if (_trader_api) _trader_api->queryTrades();
	}
}

void TraderAdapter::printPosition(const char* code, const PosItem& pItem)
{
	WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG, "[{}] {} position updated, long:{}[{}]|{}[{}], short:{}[{}]|{}[{}]",
		_id.c_str(), code, pItem.l_prevol, pItem.l_preavail, pItem.l_newvol, pItem.l_newavail, 
		pItem.s_prevol, pItem.s_preavail, pItem.s_newvol, pItem.s_newavail);
}

void TraderAdapter::onRspTrades(const WTSArray* ayTrades)
{
	if (ayTrades)
	{
		for (auto it = ayTrades->begin(); it != ayTrades->end(); it++)
		{
			WTSTradeInfo* tInfo = (WTSTradeInfo*)(*it);

			WTSContractInfo* cInfo = tInfo->getContractInfo();
			if (cInfo == NULL)
				continue;

			const char* stdCode = cInfo->getFullCode();

			WTSTradeStateInfo* statInfo = (WTSTradeStateInfo*)_stat_map->get(stdCode);
			if (statInfo == NULL)
			{
				statInfo = WTSTradeStateInfo::create(stdCode);
				_stat_map->add(stdCode, statInfo, false);
			}
			TradeStatInfo& statItem = statInfo->statInfo();

			bool isLong = (tInfo->getDirection() == WDT_LONG);
			bool isOpen = (tInfo->getOffsetType() == WOT_OPEN);
			bool isCloseT = (tInfo->getOffsetType() == WOT_CLOSETODAY);
			double qty = tInfo->getVolume();

			if (isLong)
			{
				if (isOpen)
					statItem.l_openvol += qty;
				else if (isCloseT)
					statItem.l_closetvol += qty;
				else
					statItem.l_closevol += qty;
			}
			else
			{
				if (isOpen)
					statItem.s_openvol += qty;
				else if (isCloseT)
					statItem.s_closetvol += qty;
				else
					statItem.s_closevol += qty;
			}
		}

		for (auto it = _stat_map->begin(); it != _stat_map->end(); it++)
		{
			const char* stdCode = it->first.c_str();
			WTSTradeStateInfo* pItem = (WTSTradeStateInfo*)it->second;
			WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO,
				"[{}] {} action stats updated, long opened: {}, long closed: {}, new long closed: {}, short opened: {}, short closed: {}, new short closed: {}",
				_id.c_str(), stdCode, pItem->open_volume_long(), pItem->close_volume_long(), pItem->closet_volume_long(),
				pItem->open_volume_short(), pItem->close_volume_short(), pItem->closet_volume_short());
		}
	}

	if (_state == AS_ORDERS_QRYED)
	{
		_state = AS_TRADES_QRYED;

		if (_trader_api) _trader_api->queryAccount();
	}
}

inline const char* stateToName(WTSOrderState woState)
{
	if (woState == WOS_AllTraded)
		return "AllTrd";
	else if (woState == WOS_PartTraded_NotQueuing || woState == WOS_PartTraded_Queuing)
		return "PrtTrd";
	else if (woState == WOS_NotTraded_NotQueuing || woState == WOS_NotTraded_Queuing)
		return "UnTrd";
	else if (woState == WOS_Canceled)
		return "Cncld";
	else if (woState == WOS_Submitting)
		return "Smtting";
	else if (woState == WOS_Nottouched)
		return "UnSmt";
	else
		return "Error";
}

void TraderAdapter::onPushOrder(WTSOrderInfo* orderInfo)
{
	if (orderInfo == NULL)
		return;

	WTSContractInfo* cInfo = _bd_mgr->getContract(orderInfo->getCode(), orderInfo->getExchg());
	if (cInfo == NULL)
		return;

	std::string stdCode = cInfo->getFullCode();

	bool isBuy = (orderInfo->getDirection() == WDT_LONG && orderInfo->getOffsetType() == WOT_OPEN) || (orderInfo->getDirection() == WDT_SHORT && orderInfo->getOffsetType() != WOT_OPEN);

	WTSTradeStateInfo* statInfo = (WTSTradeStateInfo*)_stat_map->get(stdCode.c_str());
	if (statInfo == NULL)
	{
		statInfo = WTSTradeStateInfo::create(stdCode.c_str());
		_stat_map->add(stdCode, statInfo, false);
	}
	TradeStatInfo& statItem = statInfo->statInfo();

	//撤销的话, 要更新统计数据
	if (orderInfo->getOrderState() == WOS_Canceled)
	{
		statItem._infos++;	//撤单成功信息量+1
		if (isBuy)
		{
			if (orderInfo->isError())//错单要和撤单区分开
			{
				statItem.b_wrongs++;
				statItem.b_wrongqty += orderInfo->getVolume() - orderInfo->getVolTraded();
			}
			else
			{
				//只有普通订单的撤单才计入统计 (含做市报价撤单)
				if(orderInfo->getOrderFlag() == WOF_NOR || orderInfo->getOrderFlag() == WOF_QUOTE)
				{
					statItem.b_cancels++;
					statItem.b_canclqty += orderInfo->getVolume() - orderInfo->getVolTraded();
				}
				else
				{
					statItem.b_auto_cancels++;
					statItem.b_auto_canclqty += orderInfo->getVolume() - orderInfo->getVolTraded();
				}
			}
		}
		else
		{
			if (orderInfo->isError())//错单要和撤单区分开
			{
				statItem.s_wrongs++;
				statItem.s_wrongqty += orderInfo->getVolume() - orderInfo->getVolTraded();
			}
			else
			{
				if (orderInfo->getOrderFlag() == WOF_NOR || orderInfo->getOrderFlag() == WOF_QUOTE)
				{
					statItem.s_cancels++;
					statItem.s_canclqty += orderInfo->getVolume() - orderInfo->getVolTraded();
				}
				else
				{
					statItem.s_auto_cancels++;
					statItem.s_auto_canclqty += orderInfo->getVolume() - orderInfo->getVolTraded();
				}
			}
		}
	}


	WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG,"[{}] Order notified, instrument: {}, usertag: {}, state: {}", _id.c_str(), stdCode.c_str(), orderInfo->getUserTag(), stateToName(orderInfo->getOrderState()));

	// 本通道 userTag -> localid (一次解析, 供台账归还与"在册集合"共用)
	uint32_t localid = parseLocalIdFromTag(orderInfo->getUserTag());
	if (localid != 0 && ((tl_inserting_lid != 0 && localid == tl_inserting_lid) || (tl_inserting_lid2 != 0 && localid == tl_inserting_lid2)))
		tl_insert_saw_event = true;
	if (localid != 0 && _quote_tracked_lids_cnt.load(std::memory_order_relaxed) > 0) {
		const WTSOrderState qst = orderInfo->getOrderState();
		updateQuotePairLegTerminal(localid, qst == WOS_AllTraded || qst == WOS_Canceled || orderInfo->isError());
	}

	//如果订单撤销, 并且是wt的订单, 则要先更新未完成数量
	if (orderInfo->getOrderState() == WOS_Canceled && StrUtil::startsWith(orderInfo->getUserTag(), _order_pattern.c_str(), false))
	{
		//撤单的时候, 要更新未完成
		bool isLong = (orderInfo->getDirection() == WDT_LONG);
		bool isOpen = (orderInfo->getOffsetType() == WOT_OPEN);
		bool isToday = (orderInfo->getOffsetType() == WOT_CLOSETODAY);
		double qty = orderInfo->getVolume() - orderInfo->getVolTraded();

		bool isBuy = (isLong&&isOpen) || (!isLong&&!isOpen);
		//double oldQty = _undone_qty[stdCode];
		//double newQty = oldQty - qty*(isBuy ? 1 : -1);
		//_undone_qty[stdCode] = newQty;
		//WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO, "[{}] {} qty of undone order updated, {} -> {}", _id.c_str(), stdCode.c_str(), oldQty, newQty);
		{
			SpinLock lk(_mtx_pos);
			deductUndoneForOrderLocked(localid, qty); // F2: 按 localid 台账幂等扣减 (拒单已扣过/重复撤单/Z1 重推均扣 0)
		}

		WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG, "[{}] Order {} of {} canceled:{}, action: {}, leftqty: {}",
			_id.c_str(), orderInfo->getUserTag(), stdCode.c_str(), orderInfo->getStateMsg(),
			formatAction(orderInfo->getDirection(), orderInfo->getOffsetType()), qty);
	}

	//先检查该订单是不是第一次推送过来
	//如果是第一次推送过来, 则要根据开平更新可平
	if (strlen(orderInfo->getOrderID()) > 0)
	{
		auto it = _orderids.find(orderInfo->getOrderID());
		if (it == _orderids.end())
		{
			//先把订单号缓存起来, 防止重复处理
			_orderids.insert(orderInfo->getOrderID());
			statItem._infos++;	//下单成功信息量+1

			//只有平仓需要更新可平
			if (orderInfo->getOffsetType() != WOT_OPEN)
			{
				//const char* code = stdCode.c_str();
				bool isLong = (orderInfo->getDirection() == WDT_LONG);
				bool isToday = (orderInfo->getOffsetType() == WOT_CLOSETODAY);
				double qty = orderInfo->getVolume();

				// F-core v3.1 C5: own 判定改以"本进程在册集合/平仓台账"为准 —— usertag
				//   前缀在跨进程场景会误判(上一实例残留单/同账户镜像推送).
				//   own 单: 下单时已预冻结 -> 首推送跳过扣减(防重复扣);
				//   非在册单(盘前遗留/他源): 保持原扣减逻辑(保守方向) + 节流告警
				bool ownOrder = (localid != 0)
					&& (_close_freeze.contains(localid)
						|| isKnownLocalId(localid));
				if (!ownOrder)
				{
					// F-core v3.1 D: 短锁内扣减(helper 自持锁)
					deductCloseAvailByCode(stdCode.c_str(), isLong, isToday, qty);

					// 出现即意味着"本通道收到了非本进程报出的平仓单": 残留幽灵单或
					//   他源镜像推送. 保守按扣减处理, 并节流(60s)告警以便追查
					static uint64_t s_last_foreign_log_ms = 0;
					uint64_t now_ms = TimeUtils::getLocalTimeNow();
					if (now_ms > s_last_foreign_log_ms + 60000)
					{
						s_last_foreign_log_ms = now_ms;
						WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
							"[{}] FOREIGN close push (not placed by this process, deducted conservatively): {} localid={} qty={}",
							_id.c_str(), stdCode.c_str(), localid, qty);
					}
				}
				else if (orderInfo->getOrderState() == WOS_Canceled)
				{
					// F-core v3.1 C3: 接受推送丢失、首见即撤单终态 -> 按台账 exactly-once 归还
					// (柜台确曾冻结后释放); 未命中台账不归还
					if (localid == 0 || !releaseCloseAvail(localid))
					{
						WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
							"[{}] close freeze release MISS (first-push canceled, unmatched): {} localid={} qty={}",
							_id.c_str(), stdCode.c_str(), localid, qty - orderInfo->getVolTraded());
					}
				}
			}
		}
		else if (orderInfo->getOrderState() == WOS_Canceled && orderInfo->getOffsetType() != WOT_OPEN)
		{
			// F-core v3.1 C3: 重复推送中的撤单终态 -> 同上, 统一按台账归还
			//   (原内联归还算术无钳制、无幂等, 是幻影注入的第二条路径, 已废弃)
			if (localid == 0 || !releaseCloseAvail(localid))
			{
				WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
					"[{}] close freeze release MISS (repeat-push canceled, unmatched): {} localid={} qty={}",
					_id.c_str(), stdCode.c_str(), localid,
					orderInfo->getVolume() - orderInfo->getVolTraded());
			}
		}
	}

	// R15-c/v3.2-P1: 本进程所下订单仅由 doEntrust/doQuoteEntrust 登记在册集合.
	//   此处(任意推送)不再写入 —— 推送侧写入会让幽灵单(非本进程所下)混入在册集合,
	//   使其后续成交不再触发 ORPHAN FILL 告警(告警对该首要场景哑火)

	// 撤单被拒契约（2026-12-20）：记录本通道已见终态的单号（显式状态集合，
	// 不用 isAlive()——它把撤单被拒也当成非活单）。
	if (localid != 0)
	{
		WTSOrderState st = orderInfo->getOrderState();
		if (st == WOS_AllTraded || st == WOS_Canceled)
			markTerminal(localid);
	}

	//如果是wt发出去的单子则需要更新内部数据
	if(localid != 0)
	{
		{
			SpinLock lock(_mtx_orders);
			if (!orderInfo->isAlive() && _orders)
			{
				_orders->remove(localid);
			}
			else
			{
				if (_orders == NULL)
					_orders = OrderMap::create();

				_orders->add(localid, orderInfo);
			}
		}
		

		uint32_t offset;
		if (orderInfo->getOffsetType() == WOT_OPEN)
			offset = 0;
		else if (orderInfo->getOffsetType() == WOT_CLOSE)
			offset = 1;
		else
			offset = 2;

		// F2: 若该单为拒单终态但尚未发过 on_entrust(false) (如柜台乱序先推 OnRtnOrder FAIL 后推错误应答),
		// 必须先发 on_entrust(false) 再发伴生 on_order(isCanceled=true) —— 保证策略拒单伴生识别与 closeout 重试链严格按序闭合
		const bool is_cancel = (orderInfo->getOrderState() == WOS_Canceled);
		// 复核修正 (P1-5b): isError()==true 但 state 非 WOS_Canceled (如 CTP InsertRejected + OrderStatus='a' 映射 WOS_Submitting) 也属拒单终态
		// (isAlive() 已判 false 并从 _orders 移除), 必须发 on_entrust(false) 且伴生终态推送带 isCanceled=true, 杜绝「策略收到未撤挂单但内部已删」幽灵单!
		const bool isRejectLike = orderInfo->isError() || (is_cancel && isRejectNotified(localid));
		if (isRejectLike)
		{
			const bool isOpenOrd = (orderInfo->getOffsetType() == WOT_OPEN);
			{
				SpinLock lk(_mtx_pos);
				deductUndoneForOrderLocked(localid, orderInfo->getVolume() - orderInfo->getVolTraded()); // 幂等封顶补扣, 防先 Volume=0 骨架锁死额度
			}
			if (!isOpenOrd)
				releaseCloseAvail(localid, true);

			// 同锁原子入队 on_entrust(false) (若首次) 与伴生 on_order 到 normalQ, 由单 drainer 严格先 E 后 O 串行发出; 返回前不重复走下方普通 on_order
			emitRejectEvents(localid, true, true, stdCode, orderInfo->getStateMsg(), stdCode.c_str(),
				orderInfo->getDirection() == WDT_LONG, offset, orderInfo->getVolume(), orderInfo->getVolLeft(), orderInfo->getPrice(),
				(is_cancel || orderInfo->isError()));
			return;
		}

		//通知所有监听接口 (保持原有 on_order 通知次数/语义不变)
		for (auto sink : snapshotSinks())
		{
			if (sink)
				sink->on_order(localid, stdCode.c_str(), orderInfo->getDirection()==WDT_LONG, offset,
					orderInfo->getVolume(), orderInfo->getVolLeft(), orderInfo->getPrice(), is_cancel);
		}
	}
}

void TraderAdapter::onPushTrade(WTSTradeInfo* tradeRecord)
{
	WTSContractInfo* cInfo = tradeRecord->getContractInfo();
	cInfo = _bd_mgr->getContract(tradeRecord->getCode(), tradeRecord->getExchg());
	if (cInfo == NULL)
		return;

	WTSCommodityInfo* commInfo = cInfo->getCommInfo();

	bool isLong = (tradeRecord->getDirection() == WDT_LONG);
	bool isOpen = (tradeRecord->getOffsetType() == WOT_OPEN);
	bool isBuy = (tradeRecord->getDirection() == WDT_LONG && tradeRecord->getOffsetType() == WOT_OPEN) || (tradeRecord->getDirection() == WDT_SHORT && tradeRecord->getOffsetType() != WOT_OPEN);

	std::string stdCode = cInfo->getFullCode();

	// 2026-10-18: 实时成交去重。key 带交易日+交易所，避免跨交易所 TradeID
	// 碰撞；交易日切换清空。空 TradeID 跳过，不阻塞正常入账。
	{
		const char* tradeId = tradeRecord->getTradeID();
		if (tradeId && tradeId[0] != '\0') {
			uint32_t tradeDate = tradeRecord->getTradeDate();
			if (tradeDate == 0) tradeDate = _trading_day;
			if (tradeDate != _trade_dedup_date) {
				_trade_dedup.clear();
				_trade_dedup_date = tradeDate;
			}
			const std::string dk = TradeIdDedup::makeKey(tradeDate, tradeRecord->getExchg(), tradeId);
			if (_trade_dedup.seen(dk)) {
				WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG,
					"[{}] DUPLICATE TRADE suppressed: tradeid={}, exchange={}, date={}",
					_id.c_str(), tradeId, tradeRecord->getExchg(), tradeDate);
				return;
			}
		}
	}

	WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG,
		"[{}] Trade notified, instrument: {}, usertag: {}, trdqty: {}, trdprice: {}", 
			_id.c_str(), stdCode.c_str(), tradeRecord->getUserTag(), tradeRecord->getVolume(), tradeRecord->getPrice());

	//如果是自己的订单，则更新未完成单
	uint32_t localid = parseLocalIdFromTag(tradeRecord->getUserTag());
	if (localid != 0)
	{
		if ((tl_inserting_lid != 0 && localid == tl_inserting_lid) || (tl_inserting_lid2 != 0 && localid == tl_inserting_lid2))
			tl_insert_saw_event = true;

		// R15-c(2026-09-10): 孤儿成交告警 —— usertag 匹配本通道但 localid 不在本进程
		// 历史在册集合 = 幽灵/残留单成交 (如节末撤单 ack 丢失后隔夜存续、次日竞价成交)。
		// 此类成交引擎/策略账本均无法归因, 是账本漂移的第一现场, 必须显式暴露。
		// 09-08/09-10 实证: 隔夜残留单竞价成交 10 手, 本地账本静默, 漂移 ~16 手。
		if (!isKnownLocalId(localid))
		{
			WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
				"[{}] ORPHAN FILL: trade localid {} not tracked by this process (ghost/leftover order filled, "
				"ledger drift expected) - instrument: {}, usertag: {}, trdqty: {}, trdprice: {}, dir={}, off={}",
				_id.c_str(), localid, stdCode.c_str(), tradeRecord->getUserTag(),
				tradeRecord->getVolume(), tradeRecord->getPrice(),
				isLong ? "BUY" : "SELL", isOpen ? "OPEN" : "CLOSE");
		}

		// 2026-10-18: 未知 localid 的成交不扣账户 undone（原逻辑无条件扣减，
		// 会把幽灵成交注入未完成量）；真正本进程订单才扣。
		// F2: 按 localid 台账扣减 (非本进程账不在台账内自然扣 0, 防乱序/重推重复扣)
		{
			SpinLock lk(_mtx_pos);
			deductUndoneForOrderLocked(localid, tradeRecord->getVolume());
		}

		// F-core v3.1 C3: 成交只累计"不可归还量"(撤单归还 qty-traded); 全成交由台账销账
		_close_freeze.onTrade(localid, tradeRecord->getVolume());
	}

	// F-core v3.1 D: 短锁内更新持仓/可用量(锁外再做 sink 回调)
	double vol = tradeRecord->getVolume();
	{
	SpinLock lockPos(_mtx_pos);
	PosItem& pItem = _positions[stdCode];
	WTSTradeStateInfo* statInfo = (WTSTradeStateInfo*)_stat_map->get(stdCode.c_str());
	if (statInfo == NULL)
	{
		statInfo = WTSTradeStateInfo::create(stdCode.c_str());
		_stat_map->add(stdCode, statInfo, false);
	}

	if(isLong)
	{
		if (isOpen)
		{
			pItem.l_newvol += vol;

			if(!commInfo->isT1())	//如果不是T1，则更新可用持仓
				pItem.l_newavail += vol;
		}
		else if (tradeRecord->getOffsetType() == WOT_CLOSETODAY)
		{
			pItem.l_newvol -= vol;
		}
		else
		{
			double left = vol;
			double maxVol = min(left, pItem.l_prevol);
			pItem.l_prevol -= maxVol;
			left -= maxVol;
			pItem.l_newvol -= left;
		}
	}
	else
	{
		if (isOpen)
		{
			pItem.s_newvol += vol;
			if (!commInfo->isT1())	//如果不是T1，则更新可用持仓
				pItem.s_newavail += vol;
		}
		else if (tradeRecord->getOffsetType() == WOT_CLOSETODAY)
		{
			pItem.s_newvol -= vol;
		}
		else
		{
			double left = vol;
			double maxVol = min(left, pItem.s_prevol);
			pItem.s_prevol -= maxVol;
			left -= maxVol;
			pItem.s_newvol -= left;
		}
	}

	printPosition(stdCode.c_str(), pItem);
	}


	uint32_t offset;
	if (tradeRecord->getOffsetType() == WOT_OPEN)
		offset = 0;
	else if (tradeRecord->getOffsetType() == WOT_CLOSE)
		offset = 1;
	else
		offset = 2;
	for (auto sink : snapshotSinks())
		sink->on_trade(localid, stdCode.c_str(), isLong, offset, vol, tradeRecord->getPrice());

	if (_trader_api) _trader_api->queryAccount();
}

void TraderAdapter::onTraderError(WTSError* err, void* pData /* = NULL */)
{
	if(err)
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,"[{}] Error of trading channel occured: {}", _id.c_str(), err->getMessage());

	// F-core Z1(2026-09-15): 撤单错误应答 -> 订单终态对账, 根治 zombie 闩锁来源.
	//   CTP "报单已全成交或已撤销,不能再撤"/"报单不存在" 类撤单错误是订单终态的权威
	//   证据, 但框架此前仅透传 WTSError 而丢失终态推送, tracker 的 pending_cancel
	//   条目永远等不到回报 -> zombie 升级 -> 闩锁(2026-09-15 13:30 双合约 88min 停报
	//   实证). 分三种情形(仅在 _state==AS_ALLREADY 且带 action 时处理):
	//   a) 本地缓存命中且已终态: 原样重推, 唤醒 tracker 对账(语义无损, 统计或有重复计数)
	//   b) 缓存命中但非终态: 跳过 -- 订单可能在场, 属流控等瞬时错误, 交给既有重试链
	//   c) 缓存未命中(insert 丢失, 交易所无此单): 用 action 的 usertag(TraderCTP
	//      makeAction 已从 eidCache 回填)合成 WOS_Canceled 骨架终态推送, 强制清账;
	//      direction/price 未知取默认值, stateMsg 标注 cancel-err-resolved 供审计.
	//      从未有回报 => 交易所无此单 => 无敞口风险.
	if (err == NULL || err->getErrorCode() != WEC_ORDERCANCEL || pData == NULL || _state != AS_ALLREADY)
		return;

	// 撤单被拒统一处置（柜台无关）：先按本适配器缓存分类并转发 sink，
	// 再走下面的 Z1 终态对账 —— Z1 行为与日志保持不变，Z1 的输入不再丢失。
	// 2026-12-22: 捕获处置类别 —— 已由终态记忆判为 ALREADY_TERMINAL 的撤单被拒,
	// Z1 侧不再重复打 CANCEL-UNCONFIRMED WARN (双写去重, 12-21 实测 312 条/日冗余)。
	const WTSCancelRejectType reject_resolved = handleCancelReject((WTSEntrustAction*)pData);

	WTSEntrustAction* action = (WTSEntrustAction*)pData;
	const char* usertag = action->getUserTag();
	const uint32_t localid = parseLocalIdFromTag(usertag);
	if (localid == 0)
		return;

	WTSContractInfo* cInfo = _bd_mgr ? _bd_mgr->getContract(action->getCode(), action->getExchg()) : NULL;
	if (cInfo == NULL)
		return;
	std::string stdCode = cInfo->getFullCode();

	// 短锁查找(grab 引用计数), 锁外走 onPushOrder 既有管线 —— 与 cancel() 同模式;
	//   ⚠️ 严禁在此临界区内调用 getOrders()(其内部自取 _mtx_orders, 不可重入
	//   SpinLock 递归加锁 = 2026-09-16 11:16 死锁事故, P1 同款教训)
	WTSOrderInfo* cached = NULL;
	{
		SpinLock lock(_mtx_orders);
		if (_orders != NULL)
			cached = (WTSOrderInfo*)_orders->grab(localid);
	}

	if (cached != NULL)
	{
		WTSOrderState st = cached->getOrderState();
		if (st == WOS_AllTraded || st == WOS_Canceled)
		{
			// (a) 已终态: 原样重推
			WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
				"[{}] cancel-error resolved: re-pushing terminal order {} (state={})",
				_id.c_str(), usertag, stateToName(st));
			onPushOrder(cached);
		}
		else
		{
			// (b) 非终态: 订单可能在场, 不合成, 交给重试链
			WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG,
				"[{}] cancel-error on live order {}, left to retry chain",
				_id.c_str(), usertag);
		}
		cached->release();
		return;
	}

	// (c) 缓存未命中: 不能断言交易所没有该单。旧逻辑合成 volume=0 的
	// WOS_Canceled 假终态（"insert lost, no exchange record"），真实活单
	// 之后成交时会被当成"已知"而静默漂移。改为 UNCONFIRMED 告警，交给
	// 交易所回报/重试链确认；宁可多等一次终态，不伪造终态。
	// 2026-12-22: 双写去重 —— handleCancelReject 已按 8192 有界终态记忆判为
	// ALREADY_TERMINAL 的(撤单重复应答/迟到推送), 此处降级 DEBUG, 不再刷 WARN。
	if (reject_resolved == WCRT_ALREADY_TERMINAL)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG,
			"[{}] cancel-error on terminal-seen order {} (already classified by reject contract), no-op",
			_id.c_str(), usertag);
		return;
	}
	WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
		"[{}] CANCEL-UNCONFIRMED: cancel error for {} but order cache miss; "
		"NOT synthesizing terminal (await exchange/order query/retry)",
		_id.c_str(), usertag);
}

void TraderAdapter::markTerminal(uint32_t localid)
{
	SpinLock lock(_mtx_terminal);
	if (_terminal_localids.find(localid) != _terminal_localids.end())
		return;

	_terminal_localids.insert(localid);
	_terminal_fifo.push_back(localid);
	while (_terminal_fifo.size() > TERMINAL_MEMO_CAPACITY)
	{
		uint32_t oldest = _terminal_fifo.front();
		_terminal_fifo.pop_front();
		_terminal_localids.erase(oldest);
	}
}

bool TraderAdapter::isTerminalSeen(uint32_t localid) const
{
	SpinLock lock(_mtx_terminal);
	return _terminal_localids.find(localid) != _terminal_localids.end();
}

/*
 *	撤单被拒（cancel reject）—— 柜台无关判定（由 onTraderError 统一入口调用，与 Z1 并存）
 *	处置只依据本适配器自己的订单缓存与已见终态记忆；适配器不解析柜台错误文本，
 *	更不得据此把「可能仍在场」升级为「已终态」。Z1 逻辑本轮不动。
 */
WTSCancelRejectType TraderAdapter::handleCancelReject(WTSEntrustAction* action)
{
	if (action == NULL)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "[{}] Cancel rejected without action payload, ignored", _id.c_str());
		return WCRT_UNKNOWN;
	}

	const char* usertag = action->getUserTag();
	if (usertag == NULL || !StrUtil::startsWith(usertag, _order_pattern.c_str(), true))
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "[{}] Cancel rejected for an order not placed by this channel, ignored", _id.c_str());
		return WCRT_UNKNOWN;
	}

	// usertag 必须是 pattern + "." + localid：长度与分隔符都要校验，
	// 否则 usertag 恰好等于 pattern 时会读到 NUL 之后一位（越界读）。
	// 注：Z1（onTraderError 里的既有分支）按 D6 保持不动，此处只加固新通路。
	// 复核修正: 复用 from_chars 严格解析器, 拒绝 "-1"/"4294967297"(截 uint32 回绕成 1)/"123abc" 等伪 localid
	const uint32_t localid = parseLocalIdFromTag(usertag);
	if (localid == 0)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "[{}] Cancel rejected with malformed/unparsable usertag {}, ignored", _id.c_str(), usertag ? usertag : "");
		return WCRT_UNKNOWN;
	}

	// 网关可能给不出合约（例如 Esunny 的撤单应答结构里没有合约字段）：
	// 不因此丢事件，stdCode 传空串，下游只依赖 localid + 处置类别。
	std::string stdCode;
	WTSContractInfo* cInfo = _bd_mgr ? _bd_mgr->getContract(action->getCode(), action->getExchg()) : NULL;
	if (cInfo == NULL)
		WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
			"[{}] Cancel rejected for localid {} but contract not found, reporting with empty stdCode",
			_id.c_str(), localid);
	else
		stdCode = cInfo->getFullCode();

	// 短锁取引用计数，锁外处理（回调发生在网关回报线程，不得阻塞、不得递归取锁）
	WTSOrderInfo* cached = NULL;
	{
		SpinLock lock(_mtx_orders);
		if (_orders != NULL)
			cached = (WTSOrderInfo*)_orders->grab(localid);
	}

	WTSCancelRejectType resolved = WCRT_UNKNOWN;
	if (cached != NULL)
	{
		WTSOrderState st = cached->getOrderState();
		if (st == WOS_AllTraded || st == WOS_Canceled)
		{
			resolved = WCRT_ALREADY_TERMINAL;
		}
		else
		{
			// 保守：本地未见终态，一律按「可能仍在场」
			resolved = WCRT_REJECTED_LIVE;
		}
		cached->release();
	}
	else if (isTerminalSeen(localid))
	{
		resolved = WCRT_ALREADY_TERMINAL;
	}
	else
	{
		// 绝不合成终态，只告警
		resolved = WCRT_UNKNOWN;
	}

	WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO,
		"[{}] Cancel rejected for {} ({}): resolved type {}",
		_id.c_str(), usertag, stdCode.c_str(), (int)resolved);

	for (auto sink : snapshotSinks())
		sink->on_cancel_reject(localid, stdCode.c_str(), resolved);

	return resolved;
}

IBaseDataMgr* TraderAdapter::getBaseDataMgr()
{
	return _bd_mgr;
}

void TraderAdapter::handleTraderLog(WTSLogLevel ll, const char* message)
{
	WTSLogger::log_dyn_raw("trader", _id.c_str(), ll, message);
}

bool TraderAdapter::checkCancelLimits(const char* stdCode)
{
	if (_exclude_codes.find(stdCode) != _exclude_codes.end())
		return false;

	const RiskParams* riskPara = getRiskParams(stdCode);
	if (riskPara == NULL)
		return true;

	WTSTradeStateInfo* statInfo = (WTSTradeStateInfo*)_stat_map->get(stdCode);
	if (statInfo && riskPara->_cancel_total_limits != 0 && statInfo->total_cancels() >= riskPara->_cancel_total_limits)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR, "[{}] {} cancel {} times totaly, beyond boundary {} times, adding to excluding list",
			_id.c_str(), stdCode, statInfo->total_cancels(), riskPara->_cancel_total_limits);
		_exclude_codes.insert(stdCode);
		return false;
	}

	//撤单频率检查
	auto it = _cancel_time_cache.find(stdCode);
	if (it != _cancel_time_cache.end())
	{
		TimeCacheList& cache = (TimeCacheList&)it->second;
		uint32_t cnt = cache.size();
		if (riskPara->_cancel_times_boundary != 0 && cnt >= riskPara->_cancel_times_boundary)
		{
			uint64_t eTime = cache[cnt - 1];
			uint64_t sTime = eTime - riskPara->_cancel_stat_timespan * 1000;
			auto tit = std::lower_bound(cache.begin(), cache.end(), sTime);
			auto sIdx = tit - cache.begin();
			auto times = cnt - sIdx - 1;
			if (times > riskPara->_cancel_times_boundary)
			{
				WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR, "[{}] {} cancel {} times within {} seconds, beyond boundary {} times, adding to excluding list",
					_id.c_str(), stdCode, times, riskPara->_cancel_stat_timespan, riskPara->_cancel_times_boundary);
				_exclude_codes.insert(stdCode);
				return false;
			}

			//这里必须要清理一下, 没有特别好的办法
			//不然随着时间推移, vector长度会越来越长
			if (tit != cache.begin())
			{
				cache.erase(cache.begin(), tit);
			}
		}
	}

	return true;
}

bool TraderAdapter::isTradeEnabled(const char* stdCode) const
{
	if (!_risk_mon_enabled)
		return true;

	if (_exclude_codes.find(stdCode) != _exclude_codes.end())
		return false;

	return true;
}

bool TraderAdapter::checkOrderLimits(const char* stdCode)
{
	if (_exclude_codes.find(stdCode) != _exclude_codes.end())
		return false;

	const RiskParams* riskPara = getRiskParams(stdCode);
	if (riskPara == NULL)
		return true;

	WTSTradeStateInfo* statInfo = (WTSTradeStateInfo*)_stat_map->get(stdCode);
	if (statInfo && riskPara->_order_total_limits != 0 && statInfo->total_orders() >= riskPara->_order_total_limits)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR, "[{}] {} entrust {} times totally, beyond boundary {} times, adding to excluding list",
			_id.c_str(), stdCode, statInfo->total_orders(), riskPara->_order_total_limits);
		_exclude_codes.insert(stdCode);
		return false;
	}

	//撤单频率检查
	auto it = _order_time_cache.find(stdCode);
	if (it != _order_time_cache.end())
	{
		TimeCacheList& cache = (TimeCacheList&)it->second;
		uint32_t cnt = cache.size();
		if (riskPara->_order_times_boundary != 0 && cnt >= riskPara->_order_times_boundary)
		{
			uint64_t eTime = cache[cnt - 1];
			uint64_t sTime = eTime - riskPara->_order_stat_timespan * 1000;
			auto tit = std::lower_bound(cache.begin(), cache.end(), sTime);
			auto sIdx = tit - cache.begin();
			auto times = cnt - sIdx - 1;
			if (times > riskPara->_order_times_boundary)
			{
				WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR, "[{}] {} entrust {} times within {} seconds, beyond boundary {} times, adding to excluding list",
					_id.c_str(), stdCode, times, riskPara->_order_stat_timespan, riskPara->_order_times_boundary);
				_exclude_codes.insert(stdCode);
				return false;
			}

			//这里必须要清理一下, 没有特别好的办法
			//不然随着时间推移, vector长度会越来越长
			if (tit != cache.begin())
			{
				cache.erase(cache.begin(), tit);
			}
		}
	}

	return true;
}

const TraderAdapter::RiskParams* TraderAdapter::getRiskParams(const char* stdCode)
{
	auto itDef = _risk_params_map.find("default");
	if (stdCode && *stdCode)
	{
		CodeHelper::CodeInfo ci = CodeHelper::extractStdCode(stdCode, nullptr);
		std::string exchg = ci._exchg;
		std::string code = ci._code;
		// 提取品种字母段 (ec2607->ec, IF2612->IF), 先按文档配置格式 "EXCH.pid" (如 CFFEX.IF) 查, 再兼容纯 pid 键 ("IF")
		size_t digitPos = std::string::npos;
		for (size_t i = 0; i < code.size(); ++i) { if (code[i] >= '0' && code[i] <= '9') { digitPos = i; break; } }
		std::string pid = (digitPos != std::string::npos && digitPos > 0) ? code.substr(0, digitPos) : code;
		if (!exchg.empty() && !pid.empty())
		{
			auto it1 = _risk_params_map.find(exchg + "." + pid);
			if (it1 != _risk_params_map.end()) return &it1->second;
		}
		if (!pid.empty())
		{
			auto it2 = _risk_params_map.find(pid);
			if (it2 != _risk_params_map.end()) return &it2->second;
		}
	}
	// 复核修正 (P2-2): 缺 default 规则时返回 nullptr (checkOrderLimits/checkCancelLimits 原本就有 if (riskPara==NULL) return true 契约),
	// 不返回全 0 参数 (全 0 times_boundary=0 会在 cnt==0 时读 cache[cnt-1]=cache[SIZE_MAX] 越界!)
	if (itDef != _risk_params_map.end())
		return &itDef->second;
	return nullptr;
}

#pragma endregion "ITraderSpi接口"


//////////////////////////////////////////////////////////////////////////
//TraderAdapterMgr
bool TraderAdapterMgr::addAdapter(const char* tname, TraderAdapterPtr& adapter)
{
	if (adapter == NULL || strlen(tname) == 0)
		return false;

	auto it = _adapters.find(tname);
	if(it != _adapters.end())
	{
		WTSLogger::error("Same name of trading channels: {}", tname);
		return false;
	}

	_adapters[tname] = adapter;

	return true;
}

TraderAdapterPtr TraderAdapterMgr::getAdapter(const char* tname)
{
	auto it = _adapters.find(tname);
	if (it != _adapters.end())
	{
		return it->second;
	}

	return TraderAdapterPtr();
}

void TraderAdapterMgr::run()
{
	for (auto it = _adapters.begin(); it != _adapters.end(); it++)
	{
		it->second->run();
	}

	WTSLogger::info("{} trading channels started", _adapters.size());
}

void TraderAdapterMgr::release()
{
	for (auto it = _adapters.begin(); it != _adapters.end(); it++)
	{
		it->second->release();
	}

	_adapters.clear();
}
