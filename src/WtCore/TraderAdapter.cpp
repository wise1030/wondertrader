/*!
 * \file TraderAdapter.cpp
 * \project	WonderTrader
 *
 * \author Wesley
 * \date 2020/03/30
 * 
 * \brief 
 */
#include "EventNotifier.h"
#include "WtLocalExecuter.h"
#include "TraderAdapter.h"
#include "ActionPolicyMgr.h"
#include "WtHelper.h"
#include "ITrdNotifySink.h"
#include "../Includes/RiskMonDefs.h"

#include <atomic>

#include "../WTSTools/WTSLogger.h"

#include "../Includes/WTSError.hpp"
#include "../Includes/WTSVariant.hpp"
#include "../Includes/WTSTradeDef.hpp"
#include "../Includes/WTSRiskDef.hpp"
#include "../Includes/WTSSessionInfo.hpp"
#include "../Includes/WTSContractInfo.hpp"
#include "../Includes/IBaseDataMgr.h"
#include "../Includes/WTSVersion.h"

#include "../Share/decimal.h"
#include "../Share/TimeUtils.hpp"
#include "../Share/CodeHelper.hpp"

#include <exception>
#include <algorithm>
#include <rapidjson/document.h>
#include <rapidjson/prettywriter.h>

namespace rj = rapidjson;

// 撤单被拒契约（2026-12-20）：已见终态 localid 的有界记忆容量
static const size_t TERMINAL_MEMO_CAPACITY = 8192;
// 询价通知（2026-12-21 P1）：RFQ 去重记忆与收件箱有界容量
static const size_t RFQ_MEMO_CAPACITY = 4096;

uint32_t makeLocalOrderID()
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

TraderAdapter::TraderAdapter(EventNotifier* caster /* = NULL */)
	: _id("")
	, _cfg(NULL)
	, _state(AS_NOTLOGIN)
	, _trader_api(NULL)
	, _orders(NULL)
	, _stat_map(NULL)
	, _risk_mon_enabled(false)
	, _save_data(false)
	, _notifier(caster)
	, _ignore_sefmatch(false)
{
}


TraderAdapter::~TraderAdapter()
{
	if (_stat_map)
		_stat_map->release();
}

bool TraderAdapter::init(const char* id, WTSVariant* params, IBaseDataMgr* bdMgr, ActionPolicyMgr* policyMgr)
{
	if (params == NULL)
		return false;

	_policy_mgr = policyMgr;
	_bd_mgr = bdMgr;
	_id = id;

	_order_pattern = fmt::format("otp.{}", id);

	if (_cfg != NULL)
		return false;

	_cfg = params;
	_cfg->retain();

	_ignore_sefmatch = _cfg->getBoolean("ignore_selfmatch");
	_save_data = _cfg->getBoolean("savedata");
	if (_save_data)
		initSaveData();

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

				// 2026-11-27: exclusion self-heal window (0 = legacy permanent)
				rParam._exclude_cooldown_sec = vProdItem->getUInt32("exclude_cooldown_sec");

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
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR, "[{}] Loading trading module {} failed", _id.c_str(), dllpath.c_str());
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
	if (NULL == _trader_api)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_FATAL, "[{}] Creating trading api failed", _id.c_str());
		return false;
	}

	_remover = (FuncDeleteTrader)DLLHelper::get_symbol(hInst, "deleteTrader");

	if (!_trader_api->init(params))
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR, "[{}] Entrance function deleteTrader not found", id);
		return false;
	}

	return true;
}

bool TraderAdapter::initExt(const char* id, ITraderApi* api, IBaseDataMgr* bdMgr, ActionPolicyMgr* policyMgr)
{
	if (api == NULL)
		return false;

	_policy_mgr = policyMgr;
	_bd_mgr = bdMgr;
	_id = id;

	_order_pattern = fmt::format("otp.{}", id);

	if (_cfg != NULL)
		return false;

	_save_data = true;
	if (_save_data)
		initSaveData();

	_trader_api = api;
	if (!_trader_api->init(NULL))
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR, "[{}] Trader initializing failed", id);
		return false;
	}

	return true;
}

void TraderAdapter::initSaveData()
{
	/*std::string folder = WtHelper::getOutputDir();
	folder += _name;
	folder += "//";*/
	std::stringstream ss;
	ss << WtHelper::getBaseDir() << "traders/" << _id << "//";
	std::string folder = ss.str();
	BoostFile::create_directories(folder.c_str());

	std::string filename = folder + "trades.csv";
	_trades_log.reset(new BoostFile());
	{
		bool isNewFile = !BoostFile::exists(filename.c_str());
		_trades_log->create_or_open_file(filename.c_str());
		if (isNewFile)
		{
			_trades_log->write_file("localid,date,time,code,action,volume,price,tradeid,orderid\n");
		}
		else
		{
			_trades_log->seek_to_end();
		}
	}

	filename = folder + "orders.csv";
	_orders_log.reset(new BoostFile());
	{
		bool isNewFile = !BoostFile::exists(filename.c_str());
		_orders_log->create_or_open_file(filename.c_str());
		if (isNewFile)
		{
			_orders_log->write_file("localid,date,inserttime,code,action,volume,traded,price,orderid,canceled,remark\n");
		}
		else
		{
			_orders_log->seek_to_end();
		}
	}

	_rt_data_file = folder + "rtdata.json";
}

void TraderAdapter::logTrade(uint32_t localid, const char* stdCode, WTSTradeInfo* trdInfo)
{
	if (_trades_log == NULL || trdInfo == NULL)
		return;

	_trades_log->write_file(fmt::format("{},{},{},{},{},{},{},{},{}\n",
		localid, trdInfo->getTradeDate(), trdInfo->getTradeTime(), stdCode,
		formatAction(trdInfo->getDirection(), trdInfo->getOffsetType()),
		trdInfo->getVolume(), trdInfo->getPrice(), trdInfo->getTradeID(), trdInfo->getRefOrder()));
}

void TraderAdapter::logOrder(uint32_t localid, const char* stdCode, WTSOrderInfo* ordInfo)
{
	if (_orders_log == NULL || ordInfo == NULL)
		return;

	_orders_log->write_file(fmt::format("{},{},{},{},{},{},{},{},{},{},{}\n",
		localid, ordInfo->getOrderDate(), ordInfo->getOrderTime(), stdCode,
		formatAction(ordInfo->getDirection(), ordInfo->getOffsetType()),
		ordInfo->getVolume(), ordInfo->getVolTraded(), ordInfo->getPrice(), 
		ordInfo->getOrderID(), ordInfo->getOrderState()==WOS_Canceled?"TRUE":"FALSE", ordInfo->getStateMsg()));
}

void TraderAdapter::saveData(WTSArray* ayFunds /* = NULL */)
{
	rj::Document root(rj::kObjectType);
	rj::Document::AllocatorType &allocator = root.GetAllocator();

	{//持仓数据保存
		rj::Value jPos(rj::kArrayType);
		/*
		//多仓数据
		double	l_newvol;
		double	l_newavail;
		double	l_prevol;
		double	l_preavail;

		//空仓数据
		double	s_newvol;
		double	s_newavail;
		double	s_prevol;
		double	s_preavail;
		 */

		for (auto it = _positions.begin(); it != _positions.end(); it++)
		{
			const char* stdCode = it->first.c_str();
			const PosItem& pInfo = it->second;

			rj::Value pItem(rj::kObjectType);
			pItem.AddMember("code", rj::Value(stdCode, allocator), allocator);

			rj::Value longItem(rj::kObjectType);
			longItem.AddMember("newvol", pInfo.l_newvol, allocator);
			longItem.AddMember("newavail", pInfo.l_newavail, allocator);
			longItem.AddMember("prevol", pInfo.l_prevol, allocator);
			longItem.AddMember("preavail", pInfo.l_preavail, allocator);
			pItem.AddMember("long", longItem, allocator);

			rj::Value shortItem(rj::kObjectType);
			shortItem.AddMember("newvol", pInfo.s_newvol, allocator);
			shortItem.AddMember("newavail", pInfo.s_newavail, allocator);
			shortItem.AddMember("prevol", pInfo.s_prevol, allocator);
			shortItem.AddMember("preavail", pInfo.s_preavail, allocator);
			pItem.AddMember("short", shortItem, allocator);

			jPos.PushBack(pItem, allocator);
		}

		root.AddMember("positions", jPos, allocator);
	}

	{//资金保存
		rj::Value jFunds(rj::kObjectType);

		if(ayFunds && ayFunds->size() > 0)
		{
			for(auto it = ayFunds->begin(); it != ayFunds->end(); it++)
			{
				WTSAccountInfo* fundInfo = (WTSAccountInfo*)(*it);
				rj::Value fItem(rj::kObjectType);
				fItem.AddMember("prebalance", fundInfo->getPreBalance(), allocator);
				fItem.AddMember("balance", fundInfo->getBalance(), allocator);
				fItem.AddMember("closeprofit", fundInfo->getCloseProfit(), allocator);
				fItem.AddMember("dynprofit", fundInfo->getDynProfit(), allocator);
				fItem.AddMember("margin", fundInfo->getMargin(), allocator);
				fItem.AddMember("fee", fundInfo->getCommission(), allocator);
				fItem.AddMember("available", fundInfo->getAvailable(), allocator);

				fItem.AddMember("deposit", fundInfo->getDeposit(), allocator);
				fItem.AddMember("withdraw", fundInfo->getWithdraw(), allocator);

				jFunds.AddMember(rj::Value(fundInfo->getCurrency(), allocator), fItem, allocator);
			}
		}

		root.AddMember("funds", jFunds, allocator);
	}

	{
		BoostFile bf;
		if (bf.create_new_file(_rt_data_file.c_str()))
		{
			rj::StringBuffer sb;
			rj::PrettyWriter<rj::StringBuffer> writer(sb);
			root.Accept(writer);
			bf.write_file(sb.GetString());
			bf.close_file();
		}
	}
}

const TraderAdapter::RiskParams* TraderAdapter::getRiskParams(const char* stdCode) const
{
	CodeHelper::CodeInfo cInfo = CodeHelper::extractStdCode(stdCode, NULL);
	std::string pid = cInfo.stdCommID();
	auto it = _risk_params_map.find(pid);
	if (it != _risk_params_map.end())
		return &it->second;

	it = _risk_params_map.find("default");
	return &it->second;
}

bool TraderAdapter::run()
{
	if (_trader_api == NULL)
		return false;

	if (_stat_map == NULL)
		_stat_map = TradeStatMap::create();

	_trader_api->registerSpi(this);

	_trader_api->connect();
	_state = AS_LOGINING;
	return true;
}

void TraderAdapter::release()
{
	if (_trader_api)
	{
		_trader_api->registerSpi(NULL);
		_trader_api->release();
	}
}

double TraderAdapter::getPosition(const char* stdCode, bool bValidOnly, int32_t flag /* = 3 */)
{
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

void TraderAdapter::enumPosition(FuncEnumChnlPosCallBack cb)
{
	for(auto& v : _positions)
	{
		const char* stdCode = v.first.c_str();
		const PosItem& pItem = v.second;
		if(decimal::gt(pItem.l_prevol + pItem.l_newvol, 0))
			cb(stdCode, true, pItem.l_prevol, pItem.l_preavail, pItem.l_newvol, pItem.l_newavail);
		if (decimal::gt(pItem.s_prevol + pItem.s_newvol, 0))
			cb(stdCode, false, pItem.s_prevol, pItem.s_preavail, pItem.s_newvol, pItem.s_newavail);
	}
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

uint32_t TraderAdapter::doEntrust(WTSEntrust* entrust)
{
	if (entrust == NULL || _trader_api == NULL)
		return UINT_MAX;

	WTSContractInfo* cInfo = entrust->getContractInfo();
	if (cInfo == NULL) cInfo = getContract(entrust->getCode());
	if (cInfo == NULL)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,
			"[{}] Order rejected: contract {} not found", _id.c_str(), entrust->getCode());
		return UINT_MAX;
	}

	_trader_api->makeEntrustID(entrust->getEntrustID(), 64);
	entrust->setCode(cInfo->getCode());
	entrust->setExchange(cInfo->getExchg());

	uint32_t localid = makeLocalOrderID();
	char* usertag = entrust->getUserTag();
	wt_strcpy(usertag, _order_pattern.c_str(), _order_pattern.size());
	usertag[_order_pattern.size()] =  '.';
	fmtutil::format_to(usertag + _order_pattern.size() + 1, "{}", localid);
	
	int32_t ret = _trader_api->orderInsert(entrust);
	if(ret < 0)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR, "[{}] Order placing failed: {}", _id.c_str(), ret);
		return UINT_MAX;
	}
	else
	{
		int64_t now = TimeUtils::getLocalTimeNow();
		_order_time_cache[entrust->getCode()].emplace_back(now);
	}
	return localid;
}

void TraderAdapter::updateUndone(const char* stdCode, double qty, bool bOuput /* = false */)
{
	double& undone = _undone_qty[stdCode];
	double oldQty = undone;
	undone += qty;

	if (bOuput)
		WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO, "[{}] {} qty of undone order updated, {} -> {}", _id.c_str(), stdCode, oldQty, undone);
}

WTSContractInfo* TraderAdapter::getContract(const char* stdCode)
{
	CodeHelper::CodeInfo cInfo = CodeHelper::extractStdCode(stdCode, NULL);
	return _bd_mgr->getContract(cInfo._code, cInfo._exchg);
}

WTSCommodityInfo* TraderAdapter::getCommodify(const char* stdCode)
{
	CodeHelper::CodeInfo cInfo = CodeHelper::extractStdCode(stdCode, NULL);
	return _bd_mgr->getCommodity(cInfo._exchg, cInfo._product);
}

// 2026-11-27: exclusion self-heal — a contract excluded by the risk rules is
// re-admitted after RiskParams::_exclude_cooldown_sec (0 = legacy permanent
// exclusion).  The exclusion list used to be write-only, so one cancel storm
// (e.g. a gateway dropping cancel acks) disabled a contract — or the whole
// book — until the process restarted.
bool TraderAdapter::isExcluded(const char* stdCode) const
{
	auto it = _exclude_codes.find(stdCode);
	if (it == _exclude_codes.end())
		return false;

	const RiskParams* riskPara = getRiskParams(stdCode);
	const uint32_t cooldown = riskPara ? riskPara->_exclude_cooldown_sec : 0;
	if (cooldown > 0)
	{
		const uint64_t now = TimeUtils::getLocalTimeNow();
		if (now >= it->second + static_cast<uint64_t>(cooldown) * 1000)
		{
			_exclude_codes.erase(it);
			WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO,
				"[{}] {} exclusion cooldown {}s elapsed, re-admitted",
				_id.c_str(), stdCode, cooldown);
			return false;
		}
	}
	return true;
}

bool TraderAdapter::checkCancelLimits(const char* stdCode)
{
	if (!_risk_mon_enabled)
		return true;

	if (isExcluded(stdCode))
		return false;

	const RiskParams* riskPara = getRiskParams(stdCode);
	if (riskPara == NULL)
		return true;

	WTSTradeStateInfo* statInfo = (WTSTradeStateInfo*)_stat_map->get(stdCode);
	if (statInfo && riskPara->_cancel_total_limits != 0 && statInfo->total_cancels() >= riskPara->_cancel_total_limits )
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR, "[{}] {} cancel {} times totaly, beyond boundary {} times, adding to excluding list",
			_id.c_str(), stdCode, statInfo->total_cancels(), riskPara->_cancel_total_limits);
		_exclude_codes[stdCode] = TimeUtils::getLocalTimeNow();
		return false;
	}

	//撤单频率检查
	auto it = _cancel_time_cache.find(stdCode);
	if (it != _cancel_time_cache.end())
	{
		TimeCacheList& cache = (TimeCacheList&)it->second;
		uint32_t cnt = cache.size();
		if (cnt >= riskPara->_cancel_times_boundary)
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
				_exclude_codes[stdCode] = TimeUtils::getLocalTimeNow();
				return false;
			}

			//这里必须要清理一下, 没有特别好的办法
			//不然随着时间推移, vector长度会越来越长
			if(tit != cache.begin())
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

	if (isExcluded(stdCode))
		return false;

	return true;
}

bool TraderAdapter::checkOrderLimits(const char* stdCode)
{
	if (!_risk_mon_enabled)
		return true;

	if (isExcluded(stdCode))
		return false;

	const RiskParams* riskPara = getRiskParams(stdCode);
	if (riskPara == NULL)
		return true;

	WTSTradeStateInfo* statInfo = (WTSTradeStateInfo*)_stat_map->get(stdCode);
	if (statInfo && riskPara->_order_total_limits != 0 && statInfo->total_orders() >= riskPara->_order_total_limits)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR, "[{}] {} entrust {} times totally, beyond boundary {} times, adding to excluding list",
			_id.c_str(), stdCode, statInfo->total_orders(), riskPara->_order_total_limits);
		_exclude_codes[stdCode] = TimeUtils::getLocalTimeNow();
		return false;
	}

	//撤单频率检查
	auto it = _order_time_cache.find(stdCode);
	if (it != _order_time_cache.end())
	{
		TimeCacheList& cache = (TimeCacheList&)it->second;
		uint32_t cnt = cache.size();
		if (cnt >= riskPara->_order_times_boundary)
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
				_exclude_codes[stdCode] = TimeUtils::getLocalTimeNow();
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

OrderIDs TraderAdapter::buy(const char* stdCode, double price, double qty, int flag, bool bForceClose, WTSContractInfo* cInfo /* = NULL */)
{
	OrderIDs ret;
	if (qty == 0)
		return ret;

	if (isSelfMatched(stdCode))
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,
			"[{0}] Instructions on {1} are forbidden: {1} is in self matches", _id.c_str(), stdCode);
		return ret;
	}

	if(cInfo == NULL) cInfo = getContract(stdCode);
	WTSCommodityInfo* commInfo = cInfo->getCommInfo();
	WTSSessionInfo* sInfo = commInfo->getSessionInfo();

	if (!sInfo->isInTradingTime(WtHelper::getTime(), true))
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,
			"[{}] Buying {} of quantity {}, {:04d} not in trading time", _id.c_str(), stdCode, qty, WtHelper::getTime());
		return ret;
	}


	WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO, "[{}] Buying {} of quantity {}", _id.c_str(), stdCode, qty);

	updateUndone(stdCode, qty, true);

	const PosItem& pItem = _positions[stdCode];
	WTSTradeStateInfo* statInfo = (WTSTradeStateInfo*)_stat_map->get(stdCode);
	if (statInfo == NULL)
	{
		statInfo = WTSTradeStateInfo::create(stdCode);
		_stat_map->add(stdCode, statInfo, false);
	}
	TradeStatInfo& statItem = statInfo->statInfo();

	const ActionRuleGroup& ruleGP = _policy_mgr->getActionRules(commInfo->getFullPid());

	double left = qty;

	double unitQty = (price == 0.0) ? cInfo->getMaxMktVol() : cInfo->getMaxLmtVol();
	if (decimal::eq(unitQty, 0))
		unitQty = DBL_MAX;

	for (auto it = ruleGP.begin(); it != ruleGP.end(); it++)
	{
		const ActionRule& curRule = (*it);
		if(curRule._atype == AT_Open && !bForceClose)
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
				uint32_t localid = openLong(stdCode, price, curQty, flag, cInfo);
				ret.emplace_back(localid);

				leftQty -= curQty;

				if (decimal::eq(leftQty, 0))
					break;
			}			

			left -= maxQty;

			WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO, 
				"[{}] Signal of buying {} of quantity {} triggered: Opening long of quantity {}", _id.c_str(), stdCode, qty, maxQty);
		}
		else if(curRule._atype == AT_CloseToday)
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
					uint32_t localid = closeShort(stdCode, price, curQty, (commInfo->getCoverMode() == CM_CoverToday), flag, cInfo);//如果不支持平今, 则直接下平仓标记即可
					ret.emplace_back(localid);

					leftQty -= curQty;

					//if (leftQty == 0)
					if (decimal::eq(leftQty, 0))
						break;
				}
				left -= maxQty;

				if (commInfo->getCoverMode() == CM_CoverToday)
				{
					WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO, 
						"[{}] Signal of buying {} of quantity {} triggered: Closing new short of quantity {}", _id.c_str(), stdCode, qty, maxQty);
				}
				else
				{
					WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO, 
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
					uint32_t localid = closeShort(stdCode, price, curQty, false, flag, cInfo);//如果不支持平今, 则直接下平仓标记即可
					ret.emplace_back(localid);

					leftQty -= curQty;

					//if (leftQty == 0)
					if (decimal::eq(leftQty, 0))
						break;
				}

				left -= maxQty;

				if (commInfo->getCoverMode() == CM_CoverToday)
				{
					WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO, 
						"[{}] Signal of buying {} of quantity {} triggered: Closing old short of quantity {}", _id.c_str(), stdCode, qty, maxQty);
				}
				else
				{
					WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO,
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
						uint32_t localid = closeShort(stdCode, price, curQty, false, flag, cInfo);
						ret.emplace_back(localid);

						leftQty -= curQty;

						//if (leftQty == 0)
						if (decimal::eq(leftQty, 0))
							break;
					}
					left -= maxQty;

					WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO,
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
						uint32_t localid = closeShort(stdCode, price, curQty, false, flag, cInfo);
						ret.emplace_back(localid);

						leftQty -= curQty;

						//if (leftQty == 0)
						if (decimal::eq(leftQty, 0))
							break;
					}
					left -= maxQty;

					WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO,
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
						uint32_t localid = closeShort(stdCode, price, curQty, true, flag, cInfo);
						ret.emplace_back(localid);

						leftQty -= curQty;

						//if (leftQty == 0)
						if (decimal::eq(leftQty, 0))
							break;
					}
					left -= maxQty;

					WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO,
						"[{}] Signal of buying {} of quantity {} triggered: Closing new short of quantity {}", _id.c_str(), stdCode, qty, maxQty);
				}
			}
		}

		if(left == 0)
			break;
	}

	if(left > 0)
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

	if(isSelfMatched(stdCode))
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,
			"[{0}] Instructions on {1} are forbidden: {1} is in self matches", _id.c_str(), stdCode);
		return ret;
	}

	if (cInfo == NULL) cInfo = getContract(stdCode);
	WTSCommodityInfo* commInfo = cInfo->getCommInfo();
	WTSSessionInfo* sInfo = commInfo->getSessionInfo();

	if(!sInfo->isInTradingTime(WtHelper::getTime(), true))
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR, 
			"[{}] Selling {} of quantity {}, {:04d} not in trading time", _id.c_str(), stdCode, qty, WtHelper::getTime());
		return ret;
	}

	WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO, "[{}] Selling {} of quantity {}", _id.c_str(), stdCode, qty);

	updateUndone(stdCode, -qty, true);

	const PosItem& pItem = _positions[stdCode];	
	WTSTradeStateInfo* statInfo = (WTSTradeStateInfo*)_stat_map->get(stdCode);
	if (statInfo == NULL)
	{
		statInfo = WTSTradeStateInfo::create(stdCode);
		_stat_map->add(stdCode, statInfo, false);
	}
	TradeStatInfo& statItem = statInfo->statInfo();

	const ActionRuleGroup& ruleGP = _policy_mgr->getActionRules(commInfo->getFullPid());

	double left = qty;

	double unitQty = (price == 0.0) ? cInfo->getMaxMktVol() : cInfo->getMaxLmtVol();
	if (decimal::eq(unitQty, 0))
		unitQty = DBL_MAX;

	for (auto it = ruleGP.begin(); it != ruleGP.end(); it++)
	{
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
				uint32_t localid = openShort(stdCode, price, curQty, flag, cInfo);
				ret.emplace_back(localid);

				leftQty -= curQty;

				if (decimal::eq(leftQty, 0))
					break;
			}

			left -= maxQty;

			WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO,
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
			if(decimal::gt(maxQty, 0))
			{
				double leftQty = maxQty;
				for (;;)
				{
					double curQty = min(leftQty, unitQty);
					uint32_t localid = closeLong(stdCode, price, curQty, (commInfo->getCoverMode() == CM_CoverToday), flag, cInfo);//如果不支持平今, 则直接下平仓标记即可
					ret.emplace_back(localid);

					leftQty -= curQty;

					if (decimal::eq(leftQty, 0))
						break;
				}
				left -= maxQty;

				if (commInfo->getCoverMode() == CM_CoverToday)
				{
					WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO,
						"[{}] Signal of selling {} of quantity {} triggered: Closing new long of quantity {}", _id.c_str(), stdCode, qty, maxQty);
				}
				else
				{
					WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO,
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
			if(decimal::gt(maxQty, 0))
			{
				double leftQty = maxQty;
				for (;;)
				{
					double curQty = min(leftQty, unitQty);
					uint32_t localid = closeLong(stdCode, price, curQty, false, flag, cInfo);//如果不支持平今, 则直接下平仓标记即可
					ret.emplace_back(localid);

					leftQty -= curQty;

					if (decimal::eq(leftQty, 0))
						break;
				}
				left -= maxQty;

				if (commInfo->getCoverMode() == CM_CoverToday)
				{
					WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO,
						"[{}] Signal of selling {} of quantity {} triggered: Closing old long of quantity {}", _id.c_str(), stdCode, qty, maxQty);
				}
				else
				{
					WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO,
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
				if(decimal::gt(maxQty, 0))
				{
					double leftQty = maxQty;
					for (;;)
					{
						double curQty = min(leftQty, unitQty);
						uint32_t localid = closeLong(stdCode, price, curQty, false, flag, cInfo);
						ret.emplace_back(localid);

						leftQty -= curQty;

						if (decimal::eq(leftQty, 0))
							break;
					}
					left -= maxQty;

					WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO,
						"[{}] Signal of selling {} of quantity {} triggered: Closing long of quantity {}", _id.c_str(), stdCode, qty, maxQty);
				}
				
			}
			else
			{
				if (decimal::gt(left, 0) && decimal::gt(pItem.l_preavail, 0))
				{
					//先将可平昨仓平仓
					double maxQty = min(pItem.l_preavail, qty);
					if(decimal::gt(maxQty, 0))
					{
						double leftQty = maxQty;
						for (;;)
						{
							double curQty = min(leftQty, unitQty);
							uint32_t localid = closeLong(stdCode, price, curQty, false, flag, cInfo);
							ret.emplace_back(localid);

							leftQty -= curQty;

							if (decimal::eq(leftQty, 0))
								break;
						}
						left -= maxQty;

						WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO,
							"[{}] Signal of selling {} of quantity {} triggered: Closing old long of quantity {}", _id.c_str(), stdCode, qty, maxQty);
					}
					
				}

				if (decimal::gt(left, 0) && decimal::gt(pItem.l_newavail, 0))
				{
					//再将可平今仓平仓
					//TODO: 这里还有一个控制, 就是强制锁今仓的话, 这段逻辑就跳过去了
					double maxQty = min(pItem.l_newavail, left);
					if(decimal::gt(maxQty, 0))
					{
						double leftQty = maxQty;
						for (;;)
						{
							double curQty = min(leftQty, unitQty);
							uint32_t localid = closeLong(stdCode, price, curQty, true, flag, cInfo);
							ret.emplace_back(localid);

							leftQty -= curQty;

							if (decimal::eq(leftQty, 0))
								break;
						}
						left -= maxQty;

						WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO,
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

bool TraderAdapter::doCancel(WTSOrderInfo* ordInfo)
{
	if (ordInfo == NULL || !ordInfo->isAlive())
		return false;

	WTSContractInfo* cInfo = ordInfo->getContractInfo();
	WTSCommodityInfo* commInfo = cInfo->getCommInfo();
	std::string stdCode;
	if (commInfo->getCategoty() == CC_FutOption || commInfo->getCategoty() == CC_SpotOption)
		stdCode = CodeHelper::rawFutOptCodeToStdCode(cInfo->getCode(), cInfo->getExchg());
	else if (CodeHelper::isMonthlyCode(cInfo->getCode()))//如果是分月合约
		stdCode = CodeHelper::rawMonthCodeToStdCode(cInfo->getCode(), cInfo->getExchg());
	else
		stdCode = CodeHelper::rawFlatCodeToStdCode(cInfo->getCode(), cInfo->getExchg(), cInfo->getProduct());
	//撤单频率检查
	if (!checkCancelLimits(stdCode.c_str()))
		return false;

	WTSEntrustAction* action = WTSEntrustAction::create(ordInfo->getCode(), cInfo->getExchg());
	action->setEntrustID(ordInfo->getEntrustID());
	action->setOrderID(ordInfo->getOrderID());
	int ret = _trader_api->orderAction(action);
	bool isSent = (ret >= 0);
	action->release();
	return isSent;
}

bool TraderAdapter::isQuoteLocalId(uint32_t localid, uint64_t* pairKey /* = NULL */) const
{
	SpinLock lock(_mtx_quotes);
	auto it = _quoteLegs.find(localid);
	if (it == _quoteLegs.end())
		return false;
	if (pairKey)
		*pairKey = it->second;
	return true;
}

/*
 *	报价腿剩余量单源更新（2026-12-21 P1）：
 *	- 仅由 onPushOrder 的柜台累计 VolLeft / 终态驱动，onPushTrade 不再重复扣减；
 *	- _mtx_quotes 内原子更新 remaining/terminal 并计算带符号差值，
 *	  释放锁后再调用 updateUndone（与 quote() 锁纪律一致，严禁持锁日志 IO）；
 *	- 重复状态推送差值为 0，天然幂等；AllTraded(VolLeft=0) 先于 Canceled 到达时也不会二次回滚。
 */
void TraderAdapter::applyQuoteLegRemaining(uint32_t localid, double newRemaining, bool terminal)
{
	double undoDelta = 0;
	bool warnZeroLive = false;
	std::string stdCode;
	{
		SpinLock lock(_mtx_quotes);
		auto leg = _quoteLegs.find(localid);
		if (leg == _quoteLegs.end())
			return;
		auto pair = _quotePairs.find(leg->second);
		if (pair == _quotePairs.end())
			return;
		QuotePairRecord& record = pair->second;
		const bool isBid = (localid == record.bidLocalId);
		double& rem = isBid ? record.bidRemaining : record.askRemaining;
		bool& term = isBid ? record.bidTerminal : record.askTerminal;
		bool& rolledBack = isBid ? record.bidRolledBack : record.askRolledBack;

		const double sign = isBid ? 1.0 : -1.0;
		const double oldOpen = (!term && !rolledBack) ? rem : 0.0;
		const double clamped = std::max(0.0, newRemaining);
		// P1.1: 仅显式终态（或已回滚）才终结该腿；非终态回报 VolLeft=0（含默认构造
		// 的 Submitting / NotQueuing）只按差值同步，不得永久置 rolledBack 导致无法恢复。
		const bool newTerm = terminal || rolledBack;
		const double newOpen = newTerm ? 0.0 : clamped;
		if (!newTerm && clamped <= 0.0)
			warnZeroLive = true;

		rem = clamped;
		term = newTerm;
		if (newTerm)
		{
			rolledBack = true;
			++record.cancelGen;	// 终态使在途旧请求失效
		}
		if (record.bidTerminal && record.askTerminal)
			record.cancelInFlight = false;

		undoDelta = sign * (newOpen - oldOpen);
		stdCode = record.stdCode;
	}
	if (!stdCode.empty() && !decimal::eq(undoDelta, 0))
		updateUndone(stdCode.c_str(), undoDelta, true);
	if (warnZeroLive)
		WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
			"[{}] Quote leg {} reported VolLeft=0 in non-terminal state; keeping leg alive", _id.c_str(), localid);
}

void TraderAdapter::rollbackQuoteLeg(uint32_t localid, double /*remaining*/)
{
	applyQuoteLegRemaining(localid, 0.0, true);
}

bool TraderAdapter::isQuoteCancelInFlight(uint32_t localid)
{
	SpinLock lock(_mtx_quotes);
	auto leg = _quoteLegs.find(localid);
	if (leg == _quoteLegs.end())
		return false;
	auto pair = _quotePairs.find(leg->second);
	if (pair == _quotePairs.end())
		return false;
	const QuotePairRecord& record = pair->second;
	if (record.bidTerminal && record.askTerminal)
		return false;
	return record.cancelInFlight;
}

bool TraderAdapter::doQuoteCancel(uint64_t pairKey, bool forceAttempt)
{
	QuotePairRecord record;
	{
		SpinLock lock(_mtx_quotes);
		auto it = _quotePairs.find(pairKey);
		if (it == _quotePairs.end())
			return false;
		record = it->second;
		if (record.bidTerminal && record.askTerminal)
			return false;
		// Multiple entry points collapse to one in-flight attempt. A watchdog
		// or CancelRejected retry explicitly opens the next attempt.
		if (record.cancelInFlight && !forceAttempt)
			return false;
	}

	if (_trader_api == NULL || !checkCancelLimits(record.stdCode.c_str()))
		return false;

	// P1.1: 锁内预登记在途与状态代次，防止并发入口穿透及锁外调用期间的 ABA 覆写。
	uint64_t gen = 0;
	{
		SpinLock lock(_mtx_quotes);
		auto it = _quotePairs.find(pairKey);
		if (it == _quotePairs.end() || (it->second.bidTerminal && it->second.askTerminal))
			return false;
		if (it->second.cancelInFlight && !forceAttempt)
			return false;
		it->second.cancelInFlight = true;
		gen = ++it->second.cancelGen;
	}

	WTSEntrustAction* action = WTSEntrustAction::create(
		record.contract ? record.contract->getCode() : record.stdCode.c_str(),
		record.contract ? record.contract->getExchg() : "");
	action->setEntrustID(record.quoteEntrustID.c_str());
	// No child OrderSysID here. The plugin resolves QuoteSysID/OrderId from
	// its private quote state keyed by the pair entrust id.
	// 不恢复 "FORCE"：AlreadyPending 保持双层在途闩锁，丢终态由 OQM 收敛到保守冻结。
	action->setUserTag("");
	action->setBusinessType(record.isRfqResponse ? BT_FORQUOTE : BT_CASH);
	action->setActionFlag(WAF_CANCEL);
	const int32_t ret = _trader_api->quoteAction(action);
	action->release();
	const bool sent = (ret == 0);
	bool countPhysical = false;
	{
		SpinLock lock(_mtx_quotes);
		auto it = _quotePairs.find(pairKey);
		if (it != _quotePairs.end() && it->second.cancelGen == gen)
		{
			if (ret == 0)
			{
				it->second.cancelInFlight = true;
				++it->second.cancelAttempt;
				countPhysical = true;
			}
			else if (ret == 1)
			{
				// AlreadyPending：物理撤单此前已在途，保持闩锁，不计新物理发送。
				it->second.cancelInFlight = true;
			}
			else
			{
				it->second.cancelInFlight = false;
			}
		}
	}
	if (countPhysical)
		_cancel_time_cache[record.contract ? record.contract->getCode() : record.stdCode]
			.emplace_back(TimeUtils::getLocalTimeNow());
	return sent;
}

bool TraderAdapter::cancel(uint32_t localid)
{
	uint64_t pairKey = 0;
	if (isQuoteLocalId(localid, &pairKey))
		return doQuoteCancel(pairKey, false);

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

	_cancel_time_cache[ordInfo->getCode()].emplace_back(TimeUtils::getLocalTimeNow());

	ordInfo->release();

	return bRet;
}

std::pair<uint32_t, uint32_t> TraderAdapter::quote(const char* stdCode, double bidPrice, double bidQty, double askPrice, double askQty, int flag, WTSContractInfo* cInfo /* = NULL */)
{
	return submitQuotePair(stdCode, bidPrice, bidQty, askPrice, askQty, cInfo, NULL);
}

std::pair<uint32_t, uint32_t> TraderAdapter::quoteRfq(const char* stdCode, double bidPrice, double bidQty, double askPrice, double askQty, const char* rfqId, WTSContractInfo* cInfo /* = NULL */)
{
	// P1.1: QuotePairRecord::rfqId 为 char[64]，wt_strcpy 默认不限长，入口必须拒绝超长令牌。
	if (rfqId == NULL || rfqId[0] == '\0' || strnlen(rfqId, sizeof(QuotePairRecord::rfqId)) >= sizeof(QuotePairRecord::rfqId))
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,
			"[{}] RFQ quote rejected: empty or oversized rfqId (max {}) for {}", _id.c_str(), sizeof(QuotePairRecord::rfqId) - 1, stdCode);
		return {0, 0};
	}
	return submitQuotePair(stdCode, bidPrice, bidQty, askPrice, askQty, cInfo, rfqId);
}

std::pair<uint32_t, uint32_t> TraderAdapter::submitQuotePair(const char* stdCode, double bidPrice, double bidQty, double askPrice, double askQty, WTSContractInfo* cInfo, const char* rfqId)
{
	const bool isRfq = (rfqId != NULL && rfqId[0] != '\0');
	if (bidQty <= 0 || askQty <= 0 || bidPrice <= 0 || askPrice <= 0)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,
			"[{}] Quote rejected: {} requires two positive legs", _id.c_str(), stdCode);
		return {0, 0};
	}
	if (_trader_api == NULL || !isReady())
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,
			"[{}] Quote rejected: trading channel not ready", _id.c_str());
		return {0, 0};
	}

	if (cInfo == NULL) cInfo = getContract(stdCode);
	if (cInfo == NULL)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,
			"[{}] Quote rejected: contract {} not found", _id.c_str(), stdCode);
		return {0, 0};
	}
	WTSCommodityInfo* commInfo = cInfo->getCommInfo();
	WTSSessionInfo* sInfo = commInfo ? commInfo->getSessionInfo() : NULL;
	if (isSelfMatched(stdCode) || (sInfo && !sInfo->isInTradingTime(WtHelper::getTime(), true)))
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,
			"[{}] Quote rejected: {} self-match lock or trading session", _id.c_str(), stdCode);
		return {0, 0};
	}

	WTSEntrust* bidEntrust = WTSEntrust::create(stdCode, bidQty, bidPrice, cInfo->getExchg());
	bidEntrust->setDirection(WDT_LONG);
	bidEntrust->setOffsetType(WOT_OPEN);
	bidEntrust->setPriceType(WPT_LIMITPRICE);
	bidEntrust->setOrderFlag(WOF_QUOTE);
	bidEntrust->setContractInfo(cInfo);

	WTSEntrust* askEntrust = WTSEntrust::create(stdCode, askQty, askPrice, cInfo->getExchg());
	askEntrust->setDirection(WDT_SHORT);
	askEntrust->setOffsetType(WOT_OPEN);
	askEntrust->setPriceType(WPT_LIMITPRICE);
	askEntrust->setOrderFlag(WOF_QUOTE);
	askEntrust->setContractInfo(cInfo);

	if (isRfq)
	{
		bidEntrust->setBusinessType(BT_FORQUOTE);
		askEntrust->setBusinessType(BT_FORQUOTE);
	}

	// QuoteRef comes from the framework entrust id. Bid/AskOrderRef are SDK
	// specific and assigned inside the trader plugin before its API request.
	if (!_trader_api->makeEntrustID(bidEntrust->getEntrustID(), 64))
	{
		bidEntrust->release();
		askEntrust->release();
		return {0, 0};
	}
	wt_strcpy(askEntrust->getEntrustID(), bidEntrust->getEntrustID());

	// Allocate bid first: strategy-side setUserTag relies on ascending ids.
	const uint32_t bidLocalId = makeLocalOrderID();
	const uint32_t askLocalId = makeLocalOrderID();
	auto writeTag = [this](WTSEntrust* entrust, uint32_t localid) {
		char* usertag = entrust->getUserTag();
		wt_strcpy(usertag, _order_pattern.c_str(), _order_pattern.size());
		usertag[_order_pattern.size()] = '.';
		fmtutil::format_to(usertag + _order_pattern.size() + 1, "{}", localid);
	};
	writeTag(bidEntrust, bidLocalId);
	writeTag(askEntrust, askLocalId);

	QuotePairRecord record;
	record.pairKey = bidLocalId;
	record.stdCode = stdCode;
	record.quoteEntrustID = bidEntrust->getEntrustID();
	record.contract = cInfo;
	record.bidLocalId = bidLocalId;
	record.askLocalId = askLocalId;
	record.bidRemaining = bidQty;
	record.askRemaining = askQty;
	record.isRfqResponse = isRfq;
	if (isRfq)
		wt_strcpy(record.rfqId, rfqId, sizeof(record.rfqId) - 1);

	// Pair state and net undone reservation precede the API call so a fast
	// callback can be attributed and a synchronous failure can be rolled back.
	{
		SpinLock lock(_mtx_quotes);
		_quotePairs[record.pairKey] = record;
		_quoteLegs[bidLocalId] = record.pairKey;
		_quoteLegs[askLocalId] = record.pairKey;
	}
	updateUndone(stdCode, bidQty, true);
	updateUndone(stdCode, -askQty, true);

	// RFQ 回应走 quoteInsertRfq（默认 -1 失败关闭），连续报价走 quoteInsert
	const int32_t ret = isRfq
		? _trader_api->quoteInsertRfq(bidEntrust, askEntrust, rfqId)
		: _trader_api->quoteInsert(bidEntrust, askEntrust);
	bidEntrust->release();
	askEntrust->release();
	if (ret < 0)
	{
		// P1.1: 若同步调用期间已触发拒单/终态回调，该腿已由 rollbackQuoteLeg 回滚，
		// 此处仅回滚尚未回滚的腿，杜绝非等量报价或同合约多活单下的双重回滚。
		bool bidRolled = false;
		bool askRolled = false;
		{
			SpinLock lock(_mtx_quotes);
			auto it = _quotePairs.find(record.pairKey);
			if (it != _quotePairs.end())
			{
				bidRolled = it->second.bidRolledBack;
				askRolled = it->second.askRolledBack;
			}
			_quotePairs.erase(record.pairKey);
			_quoteLegs.erase(bidLocalId);
			_quoteLegs.erase(askLocalId);
		}
		if (!bidRolled)
			updateUndone(stdCode, -bidQty, true);
		if (!askRolled)
			updateUndone(stdCode, askQty, true);
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,
			"[{}] {} placing failed: {}", _id.c_str(), isRfq ? "RFQ quote" : "Quote", ret);
		return {0, 0};
	}

	_order_time_cache[cInfo->getCode()].emplace_back(TimeUtils::getLocalTimeNow());
	return {bidLocalId, askLocalId};
}

bool TraderAdapter::cancelQuote(uint32_t localid)
{
	uint64_t pairKey = 0;
	if (!isQuoteLocalId(localid, &pairKey))
		return cancel(localid);   // ordinary retry is a new attempt by definition
	// Explicit NEW attempt: used only by the pair watchdog / CancelRejected
	// retry, never by duplicate ordinary cancel entry points.
	return doQuoteCancel(pairKey, true);
}

void TraderAdapter::onPushQuote(WTSEntrust* quoteInfo)
{
	// Log or forward to sinks
}

OrderIDs TraderAdapter::cancelAll(const char* stdCode)
{
	OrderIDs ret;
	const bool isAll = strlen(stdCode) == 0;

	// Ordinary orders: copy ids first so quote lookups and API calls never run
	// while holding the order-map lock.
	std::vector<uint32_t> ordinaryIds;
	if (_orders != NULL && _orders->size() > 0)
	{
		SpinLock lock(_mtx_orders);
		for (auto it = _orders->begin(); it != _orders->end(); it++)
		{
			WTSOrderInfo* orderInfo = (WTSOrderInfo*)it->second;
			if (orderInfo == NULL || !orderInfo->isAlive())
				continue;
			WTSContractInfo* cInfo = orderInfo->getContractInfo();
			if (!isAll && (cInfo == NULL || strcmp(stdCode, cInfo->getFullCode()) != 0))
				continue;
			if (isQuoteLocalId(it->first))
				continue;   // quote legs are handled once per pair below
			ordinaryIds.emplace_back(it->first);
		}
	}
	for (uint32_t localid : ordinaryIds)
	{
		if (cancel(localid))
			ret.emplace_back(localid);
	}

	// Quote pairs: one physical quoteAction per pair. Every call is a NEW sweep
	// attempt; only pairs actually sent contribute BOTH affected leg ids.
	std::vector<uint64_t> pairKeys;
	{
		SpinLock lock(_mtx_quotes);
		for (const auto& item : _quotePairs) {
			const QuotePairRecord& record = item.second;
			if (record.bidTerminal && record.askTerminal)
				continue;
			if (!isAll && record.stdCode != stdCode)
				continue;
			pairKeys.emplace_back(item.first);
		}
	}
	for (uint64_t pairKey : pairKeys)
	{
		QuotePairRecord record;
		{
			SpinLock lock(_mtx_quotes);
			auto it = _quotePairs.find(pairKey);
			if (it == _quotePairs.end())
				continue;
			record = it->second;
		}
		if (!doQuoteCancel(pairKey, true))
		{
			// P1.1: AlreadyPending 不计入本次物理发送列表（避免虚增 requestCount），
			// 但保持 cancelInFlight=true 并显式留痕，由 OQM 在途查询继续阻塞/冻结。
			if (isQuoteCancelInFlight(record.bidLocalId))
				WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
					"[{}] cancelAll: quote pair {} on {} still in-flight (AlreadyPending), kept blocking",
					_id.c_str(), pairKey, record.stdCode.c_str());
			continue;
		}
		ret.emplace_back(record.bidLocalId);
		ret.emplace_back(record.askLocalId);
	}
	return ret;
}

OrderIDs TraderAdapter::cancel(const char* stdCode, bool isBuy, double qty /* = 0 */)
{
	CodeHelper::CodeInfo cInfo = CodeHelper::extractStdCode(stdCode, NULL);

	OrderIDs ret;

	double actQty = 0;
	bool isAll = strlen(stdCode) == 0;
	if (_orders != NULL && _orders->size() > 0)
	{
		for (auto it = _orders->begin(); it != _orders->end(); it++)
		{
			WTSOrderInfo* orderInfo = (WTSOrderInfo*)it->second;
			if(!orderInfo->isAlive() || isQuoteLocalId(it->first))
				continue;

			bool bBuy = (orderInfo->getDirection() == WDT_LONG && orderInfo->getOffsetType() == WOT_OPEN) || (orderInfo->getDirection() == WDT_SHORT && orderInfo->getOffsetType() != WOT_OPEN);
			if(bBuy != isBuy)
				continue;

			if (isAll || strcmp(orderInfo->getCode(), cInfo._code) == 0)
			{
				if(doCancel(orderInfo))
				{
					actQty += orderInfo->getVolLeft();
					ret.emplace_back(it->first);
					//_cancel_time_cache[orderInfo->getCode()].emplace_back(TimeUtils::getLocalTimeNow());
				}
			}

			if (!decimal::eq(qty, 0) && decimal::ge(actQty, qty))
				break;
		}
	}

	return ret;
}

uint32_t TraderAdapter::openLong(const char* stdCode, double price, double qty, int flag, WTSContractInfo* cInfo /* = NULL */)
{
	WTSEntrust* entrust = WTSEntrust::create(stdCode, qty, price);
	entrust->setContractInfo(cInfo == NULL ? getContract(stdCode) : cInfo);
	if(decimal::eq(price, 0.0))
		entrust->setPriceType(WPT_ANYPRICE);
	else
		entrust->setPriceType(WPT_LIMITPRICE);
	entrust->setOrderFlag((WTSOrderFlag)(WOF_NOR + flag));

	entrust->setDirection(WDT_LONG);
	entrust->setOffsetType(WOT_OPEN);

	uint32_t ret = doEntrust(entrust);
	entrust->release();
	return ret;
}

uint32_t TraderAdapter::openShort(const char* stdCode, double price, double qty, int flag, WTSContractInfo* cInfo /* = NULL */)
{
	WTSEntrust* entrust = WTSEntrust::create(stdCode, qty, price);
	entrust->setContractInfo(cInfo == NULL ? getContract(stdCode) : cInfo);
	if (decimal::eq(price, 0.0))
		entrust->setPriceType(WPT_ANYPRICE);
	else
		entrust->setPriceType(WPT_LIMITPRICE);
	entrust->setOrderFlag((WTSOrderFlag)(WOF_NOR + flag));

	entrust->setDirection(WDT_SHORT);
	entrust->setOffsetType(WOT_OPEN);

	uint32_t ret = doEntrust(entrust);
	entrust->release();
	return ret;
}

uint32_t TraderAdapter::closeLong(const char* stdCode, double price, double qty, bool isToday, int flag, WTSContractInfo* cInfo /* = NULL */)
{
	WTSEntrust* entrust = WTSEntrust::create(stdCode, qty, price);
	entrust->setContractInfo(cInfo == NULL ? getContract(stdCode) : cInfo);
	if (decimal::eq(price, 0.0))
		entrust->setPriceType(WPT_ANYPRICE);
	else
		entrust->setPriceType(WPT_LIMITPRICE);
	entrust->setOrderFlag((WTSOrderFlag)(WOF_NOR + flag));

	entrust->setDirection(WDT_LONG);
	entrust->setOffsetType(isToday ? WOT_CLOSETODAY : WOT_CLOSE);

	uint32_t ret = doEntrust(entrust);
	entrust->release();
	// ② (live-pressure-test) reserve-on-place: shrink the closeable qty the
	// moment the close leaves, not on the first order push.
	if (ret != 0)
		reserveClose(stdCode, true, isToday, qty, ret);
	return ret;
}

uint32_t TraderAdapter::closeShort(const char* stdCode, double price, double qty, bool isToday, int flag, WTSContractInfo* cInfo /* = NULL */)
{
	WTSEntrust* entrust = WTSEntrust::create(stdCode, qty, price);
	entrust->setContractInfo(cInfo == NULL ? getContract(stdCode) : cInfo);
	if (decimal::eq(price, 0.0))
		entrust->setPriceType(WPT_ANYPRICE);
	else
		entrust->setPriceType(WPT_LIMITPRICE);
	entrust->setOrderFlag((WTSOrderFlag)(WOF_NOR + flag));

	entrust->setDirection(WDT_SHORT);
	entrust->setOffsetType(isToday ? WOT_CLOSETODAY : WOT_CLOSE);

	uint32_t ret = doEntrust(entrust);
	entrust->release();
	// ② (live-pressure-test) reserve-on-place, mirror of closeLong.
	if (ret != 0)
		reserveClose(stdCode, false, isToday, qty, ret);
	return ret;
}


// ============================================================================
// ② (live-pressure-test) closeable-qty reservation — analysis/
// live-pressure-test-review-20261130.md ②. The AT_Close rules capped the
// close by s_newavail/s_preavail, but that qty only shrank on the FIRST
// order push; wait_for_cancels=false lets the OQM fire several quote closes
// on the same position inside that window, over-drawing closeable qty and
// triggering CTP(50) storms (117 unique rejects on 11-30). Reserve at
// placement, restore on entrust-failure / first-push-cancel; fills consume.
// ============================================================================
void TraderAdapter::reserveClose(const char* stdCode, bool isLong, bool isToday, double qty, uint32_t localid)
{
	PosItem& pItem = _positions[stdCode];
	CloseReserve r;
	r.code = stdCode;
	r.isLong = isLong;
	r.isToday = isToday;

	double left = qty;
	double& newAvail = isLong ? pItem.l_newavail : pItem.s_newavail;
	double& preAvail = isLong ? pItem.l_preavail : pItem.s_preavail;
	if (isToday)
	{
		r.qtyNew = min(newAvail, left);
		newAvail -= r.qtyNew;
	}
	else
	{
		// mirror the push-time cascade: pre first, spill to new
		r.qtyPre = min(preAvail, left);
		preAvail -= r.qtyPre;
		left -= r.qtyPre;
		if (left > 0)
		{
			r.qtyNew = min(newAvail, left);
			newAvail -= r.qtyNew;
		}
	}

	if (localid != 0)
		_closeReserved[localid] = r;
}

void TraderAdapter::restoreCloseReservation(uint32_t localid)
{
	auto it = _closeReserved.find(localid);
	if (it == _closeReserved.end())
		return;

	const CloseReserve& r = it->second;
	PosItem& pItem = _positions[r.code.c_str()];
	if (r.isLong)
	{
		pItem.l_newavail += r.qtyNew;
		pItem.l_preavail += r.qtyPre;
	}
	else
	{
		pItem.s_newavail += r.qtyNew;
		pItem.s_preavail += r.qtyPre;
	}
	_closeReserved.erase(it);
}

#pragma region "ITraderSpi接口"
void TraderAdapter::handleEvent(WTSTraderEvent e, int32_t ec)
{
	if(e == WTE_Connect)
	{
		if(ec == 0)
		{
			_trader_api->login(_cfg->getCString("user"), _cfg->getCString("pass"), WT_PRODUCT);
		}
		else
		{
			WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,"[{}] Trading channel connecting failed: {}", _id.c_str(), ec);
		}
	}
	else if(e == WTE_Close)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,"[{}] Trading channel disconnected: {}", _id.c_str(), ec);
		for (auto sink : _sinks)
			sink->on_channel_lost();
	}
}

void TraderAdapter::onLoginResult(bool bSucc, const char* msg, uint32_t tradingdate)
{
	if(!bSucc)
	{
		_state = AS_LOGINFAILED;
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,"[{}] Trader login failed: {}", _id.c_str(), msg);

		if (_notifier)
			_notifier->notify(id(), fmt::format("login failed: {}", msg).c_str());
	}
	else
	{
		_state = AS_LOGINED;
		WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO,"[{}] Trader login succeed, trading date: {}", _id.c_str(), tradingdate);
		// P1.1: 跨交易日清理 RFQ 去重记忆，防止交易所/柜台次日重置询价号导致静默丢单。
		if (_trading_day != tradingdate)
		{
			{
				SpinLock lock(_mtx_rfq);
				_rfq_seen.clear();
				_rfq_fifo.clear();
			}
			{
				SpinLock lock(_mtx_trade_dedup);
				_trade_seen.clear();
				_trade_fifo.clear();
			}
		}
		_trading_day = tradingdate;
		_trader_api->queryPositions();	//查持仓
	}
}

void TraderAdapter::onLogout()
{
	
}

void TraderAdapter::onRspEntrust(WTSEntrust* entrust, WTSError *err)
{
	if (err && err->getErrorCode() != WEC_NONE)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR, err->getMessage());
		WTSContractInfo* cInfo = entrust->getContractInfo();
		if (cInfo == NULL || cInfo->getCommInfo() == NULL)
		{
			WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,
				"[{}] Order placing failed without contract info: {}", _id.c_str(), err->getMessage());
			return;
		}
		WTSCommodityInfo* commInfo = cInfo->getCommInfo();
		std::string stdCode;
		if (commInfo->getCategoty() == CC_FutOption || commInfo->getCategoty() == CC_SpotOption)
			stdCode = CodeHelper::rawFutOptCodeToStdCode(cInfo->getCode(), cInfo->getExchg());
		else if (CodeHelper::isMonthlyCode(cInfo->getCode()))//如果是分月合约
			stdCode = CodeHelper::rawMonthCodeToStdCode(cInfo->getCode(), cInfo->getExchg());
		else
			stdCode = CodeHelper::rawFlatCodeToStdCode(cInfo->getCode(), cInfo->getExchg(), cInfo->getProduct());

		bool isLong = (entrust->getDirection() == WDT_LONG);
		bool isToday = (entrust->getOffsetType() == WOT_CLOSETODAY);
		bool isOpen = (entrust->getOffsetType() == WOT_OPEN);
		double qty = entrust->getVolume();

		std::string action;
		if (isOpen)
			action = "open ";
		else if (isToday)
			action = "closetoday ";
		else
			action = "close ";
		action += isLong ? "long" : "short";

		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR, 
			"[{}] Order placing failed: {}, instrument: {}, action: {}, qty: {}", _id.c_str(), err->getMessage(), entrust->getCode(), action.c_str(), qty);

		// Native quote errors reuse the existing SPI entry. Quote legs use
		// their PairRecord for exactly-once rollback/notification and never
		// consult the aggregate _undone_qty value (an equal pair is zero).
		if (StrUtil::startsWith(entrust->getUserTag(), _order_pattern.c_str(), true))
		{
			char* quoteTag = (char*)entrust->getUserTag();
			quoteTag += _order_pattern.size() + 1;
			const uint32_t quoteLocalId = strtoul(quoteTag, NULL, 10);
			uint64_t pairKey = 0;
			if (isQuoteLocalId(quoteLocalId, &pairKey))
			{
				if (err->getErrorCode() == WEC_ORDERCANCEL)
				{
					// A rejected cancel opens the next attempt; it is never an
					// insert rejection and must not reach on_entrust(false).
					// 2026-12-21 P1: 统一汇入 handleQuoteCancelReject，按 PairRecord 分类并通知 OQM
					handleQuoteCancelReject(quoteLocalId, pairKey);
					return;
				}

				double remaining = 0;
				bool notify = false;
				{
					SpinLock lock(_mtx_quotes);
					auto pair = _quotePairs.find(pairKey);
					if (pair == _quotePairs.end())
						return;
					QuotePairRecord& record = pair->second;
					const bool isBid = quoteLocalId == record.bidLocalId;
					remaining = isBid ? record.bidRemaining : record.askRemaining;
					bool& notified = isBid ? record.bidRejectNotified : record.askRejectNotified;
					if (!notified) {
						notified = true;
						notify = true;
					}
				}
				if (notify)
				{
					// Emit only AFTER this leg's remaining reservation was
					// rolled back. OQM starts pair retry after both legs reach
					// their logical terminal.
					rollbackQuoteLeg(quoteLocalId, remaining);
					for (auto sink : _sinks)
						sink->on_entrust(quoteLocalId, stdCode.c_str(), false, err->getMessage());
					if (_notifier)
						_notifier->notify(id(), fmt::format(" Quote placing failed: {}", err->getMessage()).c_str());
				}
				return;
			}
		}

		//如果下单失败, 要更新未完成数量
		//实盘中发现错误单有时候会推送两次
		//所以这里加一个检查未完成单的逻辑
		//如果有错单，正常情况下未完成单一定不为0
		//如果未完成订单为0，则说明这一次是重复通知，则不再处理了
		double oldQty = _undone_qty[stdCode];
		if (decimal::eq(oldQty, 0))
			return;

		bool isBuy = (isLong&&isOpen) || (!isLong && !isOpen);
		updateUndone(stdCode.c_str(), qty * (isBuy ? -1 : 1), true);

		if (strlen(entrust->getUserTag()) > 0)
		{
			char* userTag = (char*)entrust->getUserTag();
			userTag += _order_pattern.size() + 1;
			uint32_t localid = strtoul(userTag, NULL, 10);

			// ② (live-pressure-test): the order never reached the exchange —
			// hand its placement-time reservation back.
			restoreCloseReservation(localid);

			for(auto sink : _sinks)
				sink->on_entrust(localid, stdCode.c_str(), false, err->getMessage());

			if (_notifier)
				_notifier->notify(id(), fmt::format(" Order placing failed: {}", err->getMessage()).c_str());
		}
		else
		{
			WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
				"[{}] Outter Order placing failed: {}, instrument: {}, action: {}, qty: {}", _id.c_str(), err->getMessage(), entrust->getCode(), action.c_str(), qty);
		}
	}
}

void TraderAdapter::onRspAccount(WTSArray* ayAccounts)
{
	if (_save_data)
	{
		saveData(ayAccounts);
	}

	if(ayAccounts)
	{
		//通知所有监听接口
		for (auto sink : _sinks)
		{
			for (uint32_t idx = 0; idx < ayAccounts->size(); idx++)
			{
				WTSAccountInfo* fundInfo = (WTSAccountInfo*)ayAccounts->at(idx);
				sink->on_account(fundInfo->getCurrency(), fundInfo->getPreBalance(), fundInfo->getBalance(), fundInfo->getBalance() + fundInfo->getDynProfit(), fundInfo->getAvailable(),
					fundInfo->getCloseProfit(), fundInfo->getDynProfit(), fundInfo->getMargin(), fundInfo->getCommission(), fundInfo->getDeposit(), fundInfo->getWithdraw());
			}
		}
	}

	if(_state == AS_TRADES_QRYED)
	{
		_state = AS_ALLREADY;

		WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO, "[{}] Trading channel ready", _id.c_str());
		for (auto& sink : _sinks)
			sink->on_channel_ready();
	}
}

void TraderAdapter::onRspPosition(const WTSArray* ayPositions)
{
	if (ayPositions && ayPositions->size() > 0)
	{
		for (auto it = ayPositions->begin(); it != ayPositions->end(); it++)
		{
			WTSPositionItem* pItem = (WTSPositionItem*)(*it);
			WTSContractInfo* cInfo = pItem->getContractInfo();
			if (cInfo == NULL)
				continue;

			WTSCommodityInfo* commInfo = cInfo->getCommInfo();
			std::string stdCode;
			if (commInfo->getCategoty() == CC_FutOption || commInfo->getCategoty() == CC_SpotOption)
				stdCode = CodeHelper::rawFutOptCodeToStdCode(cInfo->getCode(), cInfo->getExchg());
			else if (CodeHelper::isMonthlyCode(cInfo->getCode()))//如果是分月合约
				stdCode = CodeHelper::rawMonthCodeToStdCode(cInfo->getCode(), cInfo->getExchg());
			else
				stdCode = CodeHelper::rawFlatCodeToStdCode(cInfo->getCode(), cInfo->getExchg(), cInfo->getProduct());
			PosItem& pos = _positions[stdCode];
			if (pItem->getDirection() == WDT_LONG)
			{
				pos.l_newavail = pItem->getAvailNewPos();
				pos.l_newvol = pItem->getNewPosition();
				pos.l_preavail = pItem->getAvailPrePos();
				pos.l_prevol = pItem->getPrePosition();
			}
			else
			{
				pos.s_newavail = pItem->getAvailNewPos();
				pos.s_newvol = pItem->getNewPosition();
				pos.s_preavail = pItem->getAvailPrePos();
				pos.s_prevol = pItem->getPrePosition();
			}
		}

		for (auto it = _positions.begin(); it != _positions.end(); it++)
		{
			const char* stdCode = it->first.c_str();
			const PosItem& pItem = it->second;
			printPosition(stdCode, pItem);
			for (auto sink : _sinks)
			{
				sink->on_position(stdCode, true, pItem.l_prevol, pItem.l_preavail, pItem.l_newvol, pItem.l_newavail, _trading_day);
				sink->on_position(stdCode, false, pItem.s_prevol, pItem.s_preavail, pItem.s_newvol, pItem.s_newavail, _trading_day);
			}
		}
	}

	// ② (live-pressure-test): the broker snapshot is authoritative (its
	// availability already excludes frozen pending closes) — drop stale
	// reservations so later cancel add-backs don't inflate the book.
	_closeReserved.clear();
	WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO,"[{}] Position data updated", _id.c_str());

	if (_state == AS_LOGINED)
	{
		_state = AS_POSITION_QRYED;

		_trader_api->queryOrders();
	}
}

void TraderAdapter::onRspOrders(const WTSArray* ayOrders)
{
	if (ayOrders)
	{
		if (_orders == NULL)
			_orders = OrderMap::create();

		_undone_qty.clear();

		for (auto it = ayOrders->begin(); it != ayOrders->end(); it++)
		{
			WTSOrderInfo* orderInfo = (WTSOrderInfo*)(*it);
			if (orderInfo == NULL)
				continue;

			WTSContractInfo* cInfo = orderInfo->getContractInfo();
			if (cInfo == NULL)
				continue;

			bool isBuy = (orderInfo->getDirection() == WDT_LONG && orderInfo->getOffsetType() == WOT_OPEN) || (orderInfo->getDirection() == WDT_SHORT && orderInfo->getOffsetType() != WOT_OPEN);

			WTSCommodityInfo* commInfo = cInfo->getCommInfo();
			std::string stdCode;
			if (commInfo->getCategoty() == CC_FutOption || commInfo->getCategoty() == CC_SpotOption)
				stdCode = CodeHelper::rawFutOptCodeToStdCode(cInfo->getCode(), cInfo->getExchg());
			else if (CodeHelper::isMonthlyCode(cInfo->getCode()))//如果是分月合约
				stdCode = CodeHelper::rawMonthCodeToStdCode(cInfo->getCode(), cInfo->getExchg());
			else
				stdCode = CodeHelper::rawFlatCodeToStdCode(cInfo->getCode(), cInfo->getExchg(), cInfo->getProduct());

			_orderids.insert(orderInfo->getOrderID());

			// 2026-11-27 (risk-stat口径): onRspOrders replays the WHOLE trading
			// day's order history at login — including orders placed by a
			// previous process.  Accumulating those into _stat_map made a
			// restarted process "inherit" the old process's cancel counts
			// (observed 2026-11-27: fresh process excluded every contract at
			// the 470 cancel_total_limits on its first risk check).  Replay is
			// for order-map/undone recovery only; the per-contract risk
			// statistics count THIS process's own actions (doCancel /
			// doEntrust paths).

			if (!orderInfo->isAlive())
				continue;

			if (!StrUtil::startsWith(orderInfo->getUserTag(), _order_pattern.c_str(), true))
				continue;;

			char* userTag = (char*)orderInfo->getUserTag();
			userTag += _order_pattern.size() + 1;
			uint32_t localid = strtoul(userTag, NULL, 10);

			{
				SpinLock lock(_mtx_orders);
				_orders->add(localid, orderInfo);
			}

			double& curQty = _undone_qty[stdCode];
			curQty += orderInfo->getVolLeft()*(isBuy ? 1 : -1);
		}

		for (auto it = _undone_qty.begin(); it != _undone_qty.end(); it++)
		{
			const char* stdCode = it->first.c_str();
			const double& curQty = _undone_qty[stdCode];

			WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO, 
				"[{}]{} undone quantity {}", _id.c_str(), stdCode, curQty);
		}
	}

	if (_state == AS_POSITION_QRYED)
	{
		_state = AS_ORDERS_QRYED;

		_trader_api->queryTrades();
	}
}

void TraderAdapter::printPosition(const char* code, const PosItem& pItem)
{
	WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO, "[{}] {} position updated, long:{}[{}]|{}[{}], short:{}[{}]|{}[{}]",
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

			WTSCommodityInfo* commInfo = cInfo->getCommInfo();
			std::string stdCode;
			if (commInfo->getCategoty() == CC_Future)
				stdCode = CodeHelper::rawMonthCodeToStdCode(cInfo->getCode(), cInfo->getExchg());
			else if (commInfo->getCategoty() == CC_FutOption || commInfo->getCategoty() == CC_SpotOption)
				stdCode = CodeHelper::rawFutOptCodeToStdCode(cInfo->getCode(), cInfo->getExchg());
			else if (commInfo->getCategoty() == CC_Stock)
				stdCode = CodeHelper::rawFlatCodeToStdCode(cInfo->getCode(), cInfo->getExchg(), cInfo->getProduct());
			else
				stdCode = CodeHelper::rawFlatCodeToStdCode(cInfo->getCode(), cInfo->getExchg(), commInfo->getProduct());

			WTSTradeStateInfo* statInfo = (WTSTradeStateInfo*)_stat_map->get(stdCode.c_str());
			if(statInfo == NULL)
			{
				statInfo = WTSTradeStateInfo::create(stdCode.c_str());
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

			checkSelfMatch(stdCode.c_str(), tInfo);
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

		_trader_api->queryAccount();
	}
}

bool TraderAdapter::checkSelfMatch(const char* stdCode, WTSTradeInfo* tInfo)
{
	if (tInfo == NULL)
		return false;

	const char* tid = tInfo->getTradeID();
	const char* refid = tInfo->getRefOrder();

	auto it = _trade_refs.find(tid);
	if (it != _trade_refs.end())
	{
		/*
		 *	By Wesley @ 2022.03.07
		 *	如果成交单号已经存在，则检查关联订单号是否相同
		 */
		const std::string& oid = it->second;
		if (oid.compare(refid) != 0)
		{
			//同一个成交单的关联订单ID不同，这一定是自成交了
			WTSLogger::log_dyn("trader", _id.c_str(), LL_FATAL, 
				"[{0}] Self matching detected on {1}!!! Instructions on {1} will be forbidden!!!", _id.c_str(), stdCode);
			_self_matches.insert(stdCode);
			return true;
		}
		else
		{
			//关联订单一样，说明是重复推送，不用管了
		}
	}
	else
	{
		_trade_refs[tid] = refid;
	}

	return false;
}

inline const char* stateToName(WTSOrderState woState)
{
	if (woState == WOS_AllTraded)
		return "AllTrd";
	else if (woState == WOS_PartTraded_NotQueuing || woState == WOS_PartTraded_Queuing)
		return "PrtTrd";
	else if (woState == WOS_NotTraded_Queuing)
		return "UnTrd";
	else if (woState == WOS_Canceled || woState == WOS_NotTraded_NotQueuing)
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


	WTSContractInfo* cInfo = orderInfo->getContractInfo();
	if (cInfo == NULL)
		return;

	WTSCommodityInfo* commInfo = cInfo->getCommInfo();
	std::string stdCode;
	if (commInfo->getCategoty() == CC_FutOption || commInfo->getCategoty() == CC_SpotOption)
		stdCode = CodeHelper::rawFutOptCodeToStdCode(cInfo->getCode(), cInfo->getExchg());
	else if (CodeHelper::isMonthlyCode(cInfo->getCode()))//如果是分月合约
		stdCode = CodeHelper::rawMonthCodeToStdCode(cInfo->getCode(), cInfo->getExchg());
	else
		stdCode = CodeHelper::rawFlatCodeToStdCode(cInfo->getCode(), cInfo->getExchg(), cInfo->getProduct());

	bool isBuy = (orderInfo->getDirection() == WDT_LONG && orderInfo->getOffsetType() == WOT_OPEN) || (orderInfo->getDirection() == WDT_SHORT && orderInfo->getOffsetType() != WOT_OPEN);

	// P2: 提前解析 localid，供报价腿首开去重键隔离使用
	uint32_t localid = 0;
	if (StrUtil::startsWith(orderInfo->getUserTag(), _order_pattern.c_str(), true))
	{
		char* userTag = (char*)orderInfo->getUserTag();
		userTag += _order_pattern.size() + 1;
		localid = strtoul(userTag, NULL, 10);
	}
	
	//撤销的话, 要更新统计数据
	if (orderInfo->getOrderState() == WOS_Canceled)
	{
		WTSTradeStateInfo* statInfo = (WTSTradeStateInfo*)_stat_map->get(stdCode.c_str());
		if (statInfo == NULL)
		{
			statInfo = WTSTradeStateInfo::create(stdCode.c_str());
			_stat_map->add(stdCode, statInfo, false);
		}
		TradeStatInfo& statItem = statInfo->statInfo();
		if(isBuy)
		{
			if (orderInfo->isError())//错单要和撤单区分开
			{
				statItem.b_wrongs++;
				statItem.b_wrongqty += orderInfo->getVolume() - orderInfo->getVolTraded();
			}
			else
			{
				//只有普通订单的撤单才计入统计
				if (orderInfo->getOrderFlag() == WOF_NOR)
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
				//只有普通订单的撤单才计入统计
				if (orderInfo->getOrderFlag() == WOF_NOR)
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

	WTSLogger::log_dyn("trader", _id.c_str(), LL_DEBUG, "[{}] Order notified, instrument: {}, usertag: {}, state: {}", _id.c_str(), stdCode.c_str(), orderInfo->getUserTag(), stateToName(orderInfo->getOrderState()));

	//先检查该订单是不是第一次推送过来
	//如果是第一次推送过来, 则要根据开平更新可平
	if (strlen(orderInfo->getOrderID()) > 0)
	{
		// P2: 报价腿按 localid 隔离首开去重键，防止 Esunny 合成双腿共享 Offer.OrderId 时
		// 第二腿被误判为重复推送而漏计买卖统计或平仓冻结；普通单保持按 OrderID 去重。
		const std::string dedupKey = (orderInfo->getOrderFlag() == WOF_QUOTE && localid != 0)
			? (std::string(orderInfo->getOrderID()) + "@Q" + std::to_string(localid))
			: std::string(orderInfo->getOrderID());
		auto it = _orderids.find(dedupKey);
		if (it == _orderids.end())
		{
			//先把订单号缓存起来, 防止重复处理
			_orderids.insert(dedupKey);

			WTSTradeStateInfo* statInfo = (WTSTradeStateInfo*)_stat_map->get(stdCode.c_str());
			if (statInfo == NULL)
			{
				statInfo = WTSTradeStateInfo::create(stdCode.c_str());
				_stat_map->add(stdCode, statInfo, false);
			}
			TradeStatInfo& statItem = statInfo->statInfo();
			if (isBuy)
			{
				statItem.b_orders++;
				statItem.b_ordqty += orderInfo->getVolume();
			}
			else
			{
				statItem.s_orders++;
				statItem.s_ordqty += orderInfo->getVolume();
			}

			//只有平仓需要更新可平
			if (orderInfo->getOffsetType() != WOT_OPEN)
			{
				//const char* code = stdCode.c_str();
				bool isLong = (orderInfo->getDirection() == WDT_LONG);
				bool isToday = (orderInfo->getOffsetType() == WOT_CLOSETODAY);
				double qty = orderInfo->getVolume();

				PosItem& pItem = _positions[stdCode];

				// ② (live-pressure-test): reserve-on-place already shrank the
				// closeable qty when this order left — skip the push-time
				// decrement and consume (or hand back) the reservation.
				uint32_t reservedLid = 0;
				bool wasReserved = false;
				{
					const char* ut = orderInfo->getUserTag();
					if (ut && StrUtil::startsWith(ut, _order_pattern.c_str(), true))
					{
						reservedLid = strtoul(const_cast<char*>(ut) + _order_pattern.size() + 1, NULL, 10);
						wasReserved = _closeReserved.find(reservedLid) != _closeReserved.end();
					}
				}
				if (wasReserved)
				{
					if (orderInfo->getOrderState() == WOS_Canceled)
					{
						// first push already terminal — hand the reserved qty back
						restoreCloseReservation(reservedLid);
					}
					else
					{
						_closeReserved.erase(reservedLid);   // consume
					}
					printPosition(stdCode.c_str(), pItem);
				}
				else if (isLong)	//平多
				{
					if (isToday)
					{
						pItem.l_newavail -= min(pItem.l_newavail, qty);	//如果是平今, 则只需要更新可平今仓
					}
					else
					{
						double left = qty;

						//如果是平仓, 则先更新可平昨仓, 还有剩余, 再更新可平今仓
						//如果品种区分平昨平今, 也按照这个流程, 因为平昨的总数量不可能超出昨仓
						double maxQty = min(pItem.l_preavail, qty);
						pItem.l_preavail -= maxQty;
						pItem.l_preavail = max(pItem.l_preavail, 0.0);
						left -= maxQty;

						if (left > 0)
						{
							pItem.l_newavail -= min(pItem.l_newavail, left);
							pItem.l_newavail = max(pItem.l_newavail, 0.0);
						}
					}
				}
				else //平空
				{
					if (isToday)
					{
						pItem.s_newavail -= min(pItem.s_newavail, qty);
					}
					else
					{
						double left = qty;

						double maxQty = min(pItem.s_preavail, qty);
						pItem.s_preavail -= maxQty;
						pItem.s_preavail = max(pItem.s_preavail, 0.0);
						left -= maxQty;

						if (left > 0)
						{
							pItem.s_newavail -= min(pItem.s_newavail, left);
							pItem.s_newavail = max(pItem.s_newavail, 0.0);
						}
					}
				}
				printPosition(stdCode.c_str(), pItem);
			}
		}
		else if (orderInfo->getOrderState() == WOS_Canceled && orderInfo->getOffsetType() != WOT_OPEN)
		{
			// ② (live-pressure-test): consume any placement-time reservation —
			// the legacy add-back below already restores the qty.
			{
				const char* ut = orderInfo->getUserTag();
				if (ut && StrUtil::startsWith(ut, _order_pattern.c_str(), true))
				{
					const uint32_t lid = strtoul(const_cast<char*>(ut) + _order_pattern.size() + 1, NULL, 10);
					_closeReserved.erase(lid);
				}
			}
			//如果订单不是第一次推送, 且撤销了, 则要更新可平量
			//const char* code = orderInfo->getCode();
			bool isLong = (orderInfo->getDirection() == WDT_LONG);
			bool isToday = (orderInfo->getOffsetType() == WOT_CLOSETODAY);
			double qty = orderInfo->getVolume() - orderInfo->getVolTraded();

			PosItem& pItem = _positions[stdCode];
			if (isLong)	//平多
			{
				if (isToday)
				{
					pItem.l_newavail += qty;	//如果是平今, 则只需要更新可平今仓
				}
				else
				{
					pItem.l_preavail += qty;
					if (pItem.l_preavail > pItem.l_prevol)
					{
						pItem.l_newavail += (pItem.l_preavail - pItem.l_prevol);
						pItem.l_preavail = pItem.l_prevol;
					}
				}
			}
			else //平空
			{
				if (isToday)
				{
					pItem.s_newavail += qty;
				}
				else
				{
					pItem.s_preavail += qty;
					if (pItem.s_preavail > pItem.s_prevol)
					{
						pItem.s_newavail += (pItem.s_preavail - pItem.s_prevol);
						pItem.s_preavail = pItem.s_prevol;
					}
				}
			}
			printPosition(stdCode.c_str(), pItem);
		}
	}

	

	//先看看是不是wt发出去的单子
	if (localid != 0)
	{
		//如果订单撤销, 并且是wt的订单, 则要先更新未完成数量
		if (orderInfo->getOrderState() == WOS_Canceled )
		{
			//撤单的时候, 要更新未完成
			bool isLong = (orderInfo->getDirection() == WDT_LONG);
			bool isOpen = (orderInfo->getOffsetType() == WOT_OPEN);
			bool isToday = (orderInfo->getOffsetType() == WOT_CLOSETODAY);
			double qty = orderInfo->getVolume() - orderInfo->getVolTraded();

			bool isBuy = (isLong&&isOpen) || (!isLong && !isOpen);

			if (isQuoteLocalId(localid))
			{
				// Pair leg: exactly-once rollback through the PairRecord. A
				// quote-level reject may have rolled this leg back already.
				rollbackQuoteLeg(localid, qty);
			}
			else
			{
				updateUndone(stdCode.c_str(), qty*(isBuy ? -1 : 1), true);
			}

			WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO, "[{}] Order {} of {} canceled:{}, action: {}, leftqty: {}",
				_id.c_str(), orderInfo->getUserTag(), stdCode.c_str(), orderInfo->getStateMsg(),
				formatAction(orderInfo->getDirection(), orderInfo->getOffsetType()), qty);
		}
		else if (isQuoteLocalId(localid))
		{
			// P1.1: 显式终态（AllTraded / 错单）强制终结并回滚；其余活态仅按累计 VolLeft
			// 差值同步，避免非终态 VolLeft=0 被永久误杀。
			if (orderInfo->getOrderState() == WOS_AllTraded || orderInfo->isError())
				applyQuoteLegRemaining(localid, 0.0, true);
			else
				applyQuoteLegRemaining(localid, orderInfo->getVolLeft(), false);
		}
	}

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

		//通知所有监听接口
		for (auto sink : _sinks)
			sink->on_order(localid, stdCode.c_str(), isBuy, orderInfo->getVolume(), orderInfo->getVolLeft(), orderInfo->getPrice(), orderInfo->getOrderState() == WOS_Canceled);
	}

	//不管是不是内部订单,订单结束了,都要写到日志里
	if (_save_data && !orderInfo->isAlive())
	{
		logOrder(localid, stdCode.c_str(), orderInfo);
	}

	if (_notifier)
		_notifier->notify(id(), localid, stdCode.c_str(), orderInfo);
}

void TraderAdapter::onPushTrade(WTSTradeInfo* tradeRecord)
{
	if (tradeRecord == NULL)
		return;
	WTSContractInfo* cInfo = tradeRecord->getContractInfo();
	if (cInfo == NULL)
		return;

	// P2: 实时成交按 (TradingDay, Exchange, TradeID) 有界去重，防止柜台重复推送双记持仓/PnL。
	// 空 TradeID 跳过去重；登录快照 onRspTrades 不经过本入口，不受影响。
	const char* tradeId = tradeRecord->getTradeID();
	if (tradeId != NULL && tradeId[0] != '\0')
	{
		const uint32_t tdate = tradeRecord->getTradeDate() ? tradeRecord->getTradeDate() : _trading_day;
		const std::string key = std::to_string(tdate) + "|" + cInfo->getExchg() + "|" + tradeId;
		{
			SpinLock lock(_mtx_trade_dedup);
			if (_trade_seen.find(key) != _trade_seen.end())
			{
				WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
					"[{}] Duplicate realtime trade ignored: {} {}", _id.c_str(), cInfo->getExchg(), tradeId);
				return;
			}
			if (_trade_fifo.size() >= 8192)
			{
				_trade_seen.erase(_trade_fifo.front());
				_trade_fifo.pop_front();
			}
			_trade_seen.insert(key);
			_trade_fifo.push_back(key);
		}
	}

	bool isLong = (tradeRecord->getDirection() == WDT_LONG);
	bool isOpen = (tradeRecord->getOffsetType() == WOT_OPEN);
	bool isBuy = (tradeRecord->getDirection() == WDT_LONG && tradeRecord->getOffsetType() == WOT_OPEN) || (tradeRecord->getDirection() == WDT_SHORT && tradeRecord->getOffsetType() != WOT_OPEN);

	WTSCommodityInfo* commInfo = cInfo->getCommInfo();
	std::string stdCode;
	if (commInfo->getCategoty() == CC_Future)
		stdCode = CodeHelper::rawMonthCodeToStdCode(cInfo->getCode(), cInfo->getExchg());
	else if (commInfo->getCategoty() == CC_FutOption || commInfo->getCategoty() == CC_SpotOption)
		stdCode = CodeHelper::rawFutOptCodeToStdCode(cInfo->getCode(), cInfo->getExchg());
	else if (commInfo->getCategoty() == CC_Stock)
		stdCode = CodeHelper::rawFlatCodeToStdCode(cInfo->getCode(), cInfo->getExchg(), cInfo->getProduct());
	else
		stdCode = CodeHelper::rawFlatCodeToStdCode(cInfo->getCode(), cInfo->getExchg(), commInfo->getProduct());

	WTSLogger::log_dyn("trader", _id.c_str(), LL_INFO, 
		"[{}] Trade notified, instrument: {}, usertag: {}, trdqty: {}, trdprice: {}", 
			_id.c_str(), stdCode.c_str(), tradeRecord->getUserTag(), tradeRecord->getVolume(), tradeRecord->getPrice());

	PosItem& pItem = _positions[stdCode];
	WTSTradeStateInfo* statInfo = (WTSTradeStateInfo*)_stat_map->get(stdCode.c_str());
	if (statInfo == NULL)
	{
		statInfo = WTSTradeStateInfo::create(stdCode.c_str());
		_stat_map->add(stdCode, statInfo, false);
	}

	TradeStatInfo& statItem = statInfo->statInfo();
	double vol = tradeRecord->getVolume();
	if(isLong)
	{
		if (isOpen)
		{
			pItem.l_newvol += vol;

			if(!commInfo->isT1())	//如果不是T1，则更新可用持仓
				pItem.l_newavail += vol;

			statItem.l_openvol += vol;
		}
		else if (tradeRecord->getOffsetType() == WOT_CLOSETODAY)
		{
			pItem.l_newvol -= vol;

			statItem.l_closevol += vol;
		}
		else
		{
			double left = vol;
			double maxVol = min(left, pItem.l_prevol);
			pItem.l_prevol -= maxVol;
			left -= maxVol;
			pItem.l_newvol -= left;

			statItem.l_closevol += vol;
		}
	}
	else
	{
		if (isOpen)
		{
			pItem.s_newvol += vol;
			if (!commInfo->isT1())	//如果不是T1，则更新可用持仓
				pItem.s_newavail += vol;

			statItem.s_openvol += vol;
		}
		else if (tradeRecord->getOffsetType() == WOT_CLOSETODAY)
		{
			pItem.s_newvol -= vol;

			statItem.s_closevol += vol;
		}
		else
		{
			double left = vol;
			double maxVol = min(left, pItem.s_prevol);
			pItem.s_prevol -= maxVol;
			left -= maxVol;
			pItem.s_newvol -= left;

			statItem.s_closevol += vol;
		}
	}

	printPosition(stdCode.c_str(), pItem);

	//如果是自己的订单，则更新未完成单
	uint32_t localid = 0;
	if (StrUtil::startsWith(tradeRecord->getUserTag(), _order_pattern.c_str(), true))
	{
		char* userTag = (char*)tradeRecord->getUserTag();
		userTag += _order_pattern.size() + 1;
		localid = strtoul(userTag, NULL, 10);

		// 2026-12-21 P1: 报价腿剩余量与 _undone_qty 仅由 onPushOrder 的柜台累计 VolLeft
		// 单源更新（带符号差值、锁外调用），此处不再 relative 扣减，避免先状态后成交时双扣。
		if (!isQuoteLocalId(localid))
			updateUndone(stdCode.c_str(), vol*(isBuy ? -1 : 1), true);
	}

	for (auto sink : _sinks)
		sink->on_trade(localid, stdCode.c_str(), isBuy, vol, tradeRecord->getPrice());

	if (_save_data)
	{
		logTrade(localid, stdCode.c_str(), tradeRecord);
	}

	checkSelfMatch(stdCode.c_str(), tradeRecord);

	if (_notifier)
		_notifier->notify(id(), localid, stdCode.c_str(), tradeRecord);

	_trader_api->queryAccount();
}

void TraderAdapter::onTraderError(WTSError* err, void* pData /* = NULL */)
{
	if(err)
		WTSLogger::log_dyn("trader", _id.c_str(), LL_ERROR,"[{}] Error of trading channel occured: {}", _id.c_str(), err->getMessage());

	// 2026-12-20：原实现在 err 可能为 NULL 时仍解引用 err->getMessage()（既有空指针风险），
	// 这里补判空，避免网关以 onTraderError(NULL, ...) 通知时崩溃。
	if (_notifier && err)
		_notifier->notify(id(), fmt::format("Trading channel error: {}", err->getMessage()).c_str());

	// 撤单被拒（cancel reject）统一处置：柜台无关。
	// 网关只需保证 err 码为 WEC_ORDERCANCEL、pData 是带 usertag 的 WTSEntrustAction；
	// 适配器不解析柜台错误文本，处置只依据自身订单缓存与已见终态记忆。
	if (err == NULL || err->getErrorCode() != WEC_ORDERCANCEL || pData == NULL)
		return;

	handleCancelReject((WTSEntrustAction*)pData);
}

/*
 *	报价腿撤单被拒统一处置（2026-12-21 P1，CTP / Esunny 共用）：
 *	直接依据 QuotePairRecord 双腿终态分类，清除在途闩锁并通知下游 on_cancel_reject，
 *	不落入普通单 _orders 未命中的 UNKNOWN 分支。
 */
void TraderAdapter::handleQuoteCancelReject(uint32_t localid, uint64_t pairKey)
{
	std::string stdCode;
	bool bothTerminal = false;
	{
		SpinLock lock(_mtx_quotes);
		auto it = _quotePairs.find(pairKey);
		if (it == _quotePairs.end())
			return;
		QuotePairRecord& record = it->second;
		record.cancelInFlight = false;
		++record.cancelGen;	// P1.1: 拒单使锁外尚未返回的旧 attempt 失效
		bothTerminal = record.bidTerminal && record.askTerminal;
		stdCode = record.stdCode;
	}

	const WTSCancelRejectType resolved = bothTerminal ? WCRT_ALREADY_TERMINAL : WCRT_REJECTED_LIVE;
	WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
		"[{}] Quote cancel rejected for localid {} ({}): resolved type {}",
		_id.c_str(), localid, stdCode.c_str(), (int)resolved);

	for (auto sink : _sinks)
		sink->on_cancel_reject(localid, stdCode.c_str(), resolved);
}

/*
 *	询价通知（RFQ，2026-12-21 P1）：
 *	拷贝载荷、按 (channelId, rfqId) 有界去重，锁外转发给下游 sink（下游仅拷贝入队）。
 */
void TraderAdapter::onRtnRfq(const WTSRfqInfo* rfq)
{
	if (rfq == NULL || rfq->rfqId[0] == '\0' || rfq->stdCode[0] == '\0')
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
			"[{}] RFQ ignored: null payload or empty rfqId/stdCode", _id.c_str());
		return;
	}

	WTSRfqInfo copy = *rfq;
	copy.rfqId[sizeof(copy.rfqId) - 1] = '\0';
	copy.stdCode[sizeof(copy.stdCode) - 1] = '\0';
	copy.channelId[sizeof(copy.channelId) - 1] = '\0';
	if (copy.channelId[0] == '\0')
		wt_strcpy(copy.channelId, _id.c_str(), std::min(_id.size(), sizeof(copy.channelId) - 1));
	if (copy.recvMs == 0)
		copy.recvMs = (uint64_t)TimeUtils::getLocalTimeNow();

	// P1.1: 去重键纳入交易日与合约（_rfq_seen 在 onLoginResult 跨日清理），
	// 防止不同合约或次日重置的同号询价被误杀；移除只写不读的 _rfq_inbox 死缓冲。
	const std::string key = std::string(copy.channelId) + "|" + std::to_string(_trading_day)
		+ "|" + copy.stdCode + "|" + copy.rfqId;
	{
		SpinLock lock(_mtx_rfq);
		if (_rfq_seen.find(key) != _rfq_seen.end())
			return;
		if (_rfq_fifo.size() >= RFQ_MEMO_CAPACITY)
		{
			_rfq_seen.erase(_rfq_fifo.front());
			_rfq_fifo.pop_front();
		}
		_rfq_seen.insert(key);
		_rfq_fifo.push_back(key);
	}

	const bool knownContract = (getContract(copy.stdCode) != NULL);
	WTSLogger::log_dyn("trader", _id.c_str(), knownContract ? LL_INFO : LL_WARN,
		"[{}] RFQ received: id={} code={} direct={} day={} known={}",
		_id.c_str(), copy.rfqId, copy.stdCode, copy.direct, _trading_day, knownContract);

	for (auto sink : _sinks)
		sink->on_rfq(&copy);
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
 *	撤单被拒（cancel reject）—— 柜台无关判定（由 onTraderError 统一入口调用）
 *	处置只依据本适配器自己的订单缓存与已见终态记忆；适配器不解析柜台错误文本，
 *	更不得据此把「可能仍在场」升级为「已终态」。
 *	不做 onPushOrder 重推：onPushOrder 对 WOS_Canceled 会累加统计、对非首推撤单会
 *	再次调整可平量，不是幂等操作；而终态记忆命中意味着下游已收到过那次终态推送。
 */
void TraderAdapter::handleCancelReject(WTSEntrustAction* action)
{
	if (action == NULL)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "[{}] Cancel rejected without action payload, ignored", _id.c_str());
		return;
	}

	const char* usertag = action->getUserTag();
	if (usertag == NULL || !StrUtil::startsWith(usertag, _order_pattern.c_str(), true))
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "[{}] Cancel rejected for an order not placed by this channel, ignored", _id.c_str());
		return;
	}

	// usertag 必须是 pattern + "." + localid：长度与分隔符都要校验，
	// 否则 usertag 恰好等于 pattern 时会读到 NUL 之后一位（越界读）。
	if (strlen(usertag) <= _order_pattern.size() || usertag[_order_pattern.size()] != '.')
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "[{}] Cancel rejected with malformed usertag {}, ignored", _id.c_str(), usertag);
		return;
	}

	uint32_t localid = strtoul(usertag + _order_pattern.size() + 1, NULL, 10);
	if (localid == 0)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN, "[{}] Cancel rejected with unparsable usertag {}, ignored", _id.c_str(), usertag);
		return;
	}

	// 2026-12-21 P1: 报价腿撤单被拒走 QuotePairRecord 归一化入口（柜台无关）
	uint64_t quotePairKey = 0;
	if (isQuoteLocalId(localid, &quotePairKey))
	{
		handleQuoteCancelReject(localid, quotePairKey);
		return;
	}

	// 网关可能给不出合约（例如 Esunny 的撤单应答结构里没有合约字段）：
	// 不因此丢事件，stdCode 传空串，下游只依赖 localid + 处置类别。
	std::string stdCode;
	WTSContractInfo* cInfo = _bd_mgr->getContract(action->getCode(), action->getExchg());
	if (cInfo == NULL)
	{
		WTSLogger::log_dyn("trader", _id.c_str(), LL_WARN,
			"[{}] Cancel rejected for localid {} but contract not found, reporting with empty stdCode",
			_id.c_str(), localid);
	}
	else
	{
		WTSCommodityInfo* commInfo = cInfo->getCommInfo();
		if (commInfo->getCategoty() == CC_FutOption || commInfo->getCategoty() == CC_SpotOption)
			stdCode = CodeHelper::rawFutOptCodeToStdCode(cInfo->getCode(), cInfo->getExchg());
		else if (CodeHelper::isMonthlyCode(cInfo->getCode()))
			stdCode = CodeHelper::rawMonthCodeToStdCode(cInfo->getCode(), cInfo->getExchg());
		else
			stdCode = CodeHelper::rawFlatCodeToStdCode(cInfo->getCode(), cInfo->getExchg(), cInfo->getProduct());
	}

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

	for (auto sink : _sinks)
		sink->on_cancel_reject(localid, stdCode.c_str(), resolved);
}

IBaseDataMgr* TraderAdapter::getBaseDataMgr()
{
	return _bd_mgr;
}

void TraderAdapter::handleTraderLog(WTSLogLevel ll, const char* message)
{
	WTSLogger::log_dyn_raw("trader", _id.c_str(), ll, message);
}

void TraderAdapter::queryFund()
{
	if (_state != AS_ALLREADY)
		return;

	_trader_api->queryAccount();
}

#pragma endregion "ITraderSpi接口"


//////////////////////////////////////////////////////////////////////////
//CTPWrapperMgr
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

void TraderAdapterMgr::refresh_funds()
{
	for (auto it = _adapters.begin(); it != _adapters.end(); it++)
	{
		it->second->queryFund();
	}
}