#include <fstream>
#include <type_traits>
#include <atomic>
/*!
 * \file HftStraContext.cpp
 * \project	WonderTrader
 *
 * \author Wesley
 * \date 2020/03/30
 * 
 * \brief 
 */
#include "UftStraContext.h"
#include <chrono>
#include <mutex>
#include <boost/filesystem.hpp>
#include "WtUftEngine.h"
#include "TraderAdapter.h"
#include "WtHelper.h"
#include "ShareManager.h"

#include "../Includes/UftStrategyDefs.h"
#include "../Includes/WTSContractInfo.hpp"
#include "../Includes/IBaseDataMgr.h"
#include "../Includes/WTSContractInfo.hpp"
#include "../Includes/WTSVariant.hpp"

#include <utility>  // for std::pair

#include "../Share/decimal.h"
#include "../Share/TimeUtils.hpp"

#include "../WTSTools/WTSLogger.h"
#include "../WTSUtils/WTSCfgLoader.h"

static const uint32_t DATA_SIZE_STEP = 200000;

namespace
{
	inline uint64_t ctxSteadyNowMs()
	{
		return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
	}

	inline void logMembinFullOnce(const char* blk_name)
	{
		static std::atomic<uint64_t> s_last_log_ms{0};
		uint64_t now_ms = ctxSteadyNowMs();
		uint64_t last = s_last_log_ms.load(std::memory_order_relaxed);
		if (now_ms - last > 60000ULL && s_last_log_ms.compare_exchange_strong(last, now_ms))
			WTSLogger::error("[UftStraContext] membin {} full or unmapped -> skip mmap write (in-memory position still updated)", blk_name ? blk_name : "?");
	}

	struct VariantRelGuard
	{
		WTSVariant* p;
		explicit VariantRelGuard(WTSVariant* v) : p(v) {}
		~VariantRelGuard() { if (p) p->release(); }
	};
}	//做市场景单日订单量可达数万，预留20万容量

USING_NS_WTP;

inline uint32_t makeUftCtxId()
{
	static std::atomic<uint32_t> _auto_context_id{ 6000 };
	return _auto_context_id.fetch_add(1);
}

UftStraContext::UftStraContext(WtUftEngine* engine, const char* name)
	: IUftStraCtx(name)
	, _engine(engine)
	, _trader(NULL)
	, _tradingday(0)
	, _strategy(NULL)
	, _local_data_loaded_once(false)
{
	_context_id = makeUftCtxId();
}


UftStraContext::~UftStraContext()
{
	// F2: 析构时从 TraderAdapter 摘除自身 sink, 防悬挂 ctx* 残留
	if (_trader)
	{
		_trader->removeSink(this);
		_trader = nullptr;
	}
}

void UftStraContext::setTrader(TraderAdapter* trader)
{
	_trader = trader;
}

void UftStraContext::detachForShutdown()
{
	// F5: 供 WtUftEngine::clearContexts 在 TraderAdapter 对象仍存活时调用, 先 removeSink 再清裸指针
	if (_trader)
	{
		_trader->removeSink(this);
		_trader = nullptr;
	}
	_strategy = nullptr;
	setEventNotifier(nullptr);
}

void UftStraContext::on_init()
{
	if (_strategy)
		_strategy->on_init(this);
}


void UftStraContext::on_tick(const char* stdCode, WTSTickData* newTick)
{
	{
		std::lock_guard<std::recursive_mutex> pos_lk(_pos_mtx);
	if (!newTick || !newTick->getContractInfo() || !newTick->getContractInfo()->getCommInfo())
	{
		// 空 tick/合约信息直接跳到策略前返回 (保护解引用)
	}
	else
	{
	auto it = _positions.find(stdCode);
	if(it != _positions.end())
	{
		WTSCommodityInfo* commInfo = newTick->getContractInfo()->getCommInfo();
		uint32_t volscale = commInfo->getVolScale();
		PosInfo& pInfo = it->second;

		for(auto i = pInfo._valid_idx; i < pInfo._details.size(); i++)
		{
			auto& ds = pInfo._details[i];
			if (ds->_volume == 0)
				ds->_position_profit = 0;
			else
				ds->_position_profit = (newTick->price() - ds->_open_price)*ds->_volume*volscale*(ds->_direct == 0 ? 1 : -1);
		}

		if (decimal::gt(pInfo._volume, 0.0))
			pInfo._dynprofit = newTick->price()*pInfo._volume*volscale - pInfo._opencost;
		else if (decimal::lt(pInfo._volume, 0.0))
			pInfo._dynprofit = newTick->price()*pInfo._volume*volscale + pInfo._opencost;
		else
			pInfo._dynprofit = 0;
	}
	} // else end
	} // _pos_mtx scope end

	if (_strategy)
		_strategy->on_tick(this, stdCode, newTick);
}

void UftStraContext::on_order_queue(const char* stdCode, WTSOrdQueData* newOrdQue)
{
	if (_strategy)
		_strategy->on_order_queue(this, stdCode, newOrdQue);
}

void UftStraContext::on_order_detail(const char* stdCode, WTSOrdDtlData* newOrdDtl)
{
	if (_strategy)
		_strategy->on_order_detail(this, stdCode, newOrdDtl);
}

void UftStraContext::on_transaction(const char* stdCode, WTSTransData* newTrans)
{
	if (_strategy)
		_strategy->on_transaction(this, stdCode, newTrans);
}

void UftStraContext::on_bar(const char* code, const char* period, uint32_t times, WTSBarStruct* newBar)
{
	if (_strategy)
		_strategy->on_bar(this, code, period, times, newBar);
}

void UftStraContext::on_trade(uint32_t localid, const char* stdCode, bool isLong, uint32_t offset, double vol, double price)
{
	if (!is_my_order(localid))
	{
		OrphanEvt ev;
		ev.kind = OrphanKind::Trade;
		ev.steady_ms = ctxSteadyNowMs();
		ev.stdCode = stdCode ? stdCode : "";
		ev.isLong = isLong; ev.offset = offset; ev.totalQty = vol; ev.price = price;
		if (handleOrphanGate(localid, ev))
			return;
	}

	WTSContractInfo* cInfo = _engine->get_contract_info(stdCode);
	if (cInfo == nullptr)
	{
		WTSLogger::error("UftStraContext[{}] on_trade: contract info not found for {}", _name, stdCode);
		return;
	}

	WTSCommodityInfo* commInfo = cInfo->getCommInfo();
	if (commInfo == nullptr)
	{
		WTSLogger::error("UftStraContext[{}] on_trade: commodity info not found for {}", _name, stdCode);
		return;
	}

	uint32_t volscale = commInfo->getVolScale();

	{
		std::lock_guard<std::recursive_mutex> pos_lk(_pos_mtx);
	PosInfo& pItem = _positions[stdCode];

	uint64_t now = TimeUtils::getLocalTimeNow();

	/*
	 *	By Wesley
	 *	这里要考虑多个策略在相同合约上开相反头寸的情况，开仓可能变成平仓，所以本地持仓只能是净头寸持仓
	 */
	bool isBuy = (isLong && offset==0) || (!isLong && offset!=0);

	if(isBuy)
	{
		double unhandle = vol;

		//买入的时候，如果有空头，就先平空
		if(decimal::lt(pItem._volume, 0))
		{
			double thisQty = min(abs(pItem._volume), vol);

			pItem._volume += thisQty;
			unhandle -= thisQty;

			double left = thisQty;
			for (uint32_t idx = pItem._valid_idx; idx < pItem._details.size(); idx++)
			{
				uft::DetailStruct* pDS = pItem._details[idx];
				//只有索引递增，才递进，不递增就不递进
				if (decimal::eq(pDS->_volume, 0.0) && (idx == pItem._valid_idx + 1))
				{
					pItem._valid_idx++;
					continue;
				}

				//只平空头
				if (pDS->_direct != 1)
				{
					continue;
				}

				if(decimal::eq(left, 0))
					break;

				//计算明细最大平仓量
				double maxQty = std::min(left, pDS->_volume);

				//生成回合明细
				{
					SpinLock lock(_rnd_blk._mutex);
				if (_rnd_blk._block != NULL && _rnd_blk._block->_size < _rnd_blk._block->_capacity)
				{
					uint32_t ridx = _rnd_blk._block->_size;
					_rnd_blk._block->_size++;
					uft::RoundStruct& rs = _rnd_blk._block->_rounds[ridx];
					wt_strncpy_s(rs._code, sizeof(rs._code), cInfo->getCode());
					wt_strncpy_s(rs._exchg, sizeof(rs._exchg), cInfo->getExchg());

					rs._open_price = pDS->_open_price;
					rs._open_time = pDS->_open_time;
					rs._close_price = price;
					rs._close_time = now;
					rs._direct = 1;
					rs._volume = maxQty;
					rs._profit = (rs._open_price - rs._close_price)*maxQty*volscale;

					pItem._total_profit += rs._profit;
					pDS->_closed_profit += rs._profit;
				
				}
				else
				{
					logMembinFullOnce("_rnd_blk");
				}
			}

				//落地成交明细
				{
					SpinLock lock(_trd_blk._mutex);
				if (_trd_blk._block != NULL && _trd_blk._block->_size < _trd_blk._block->_capacity)
				{
					uint32_t tidx = _trd_blk._block->_size;
					_trd_blk._block->_size++;
					uft::TradeStruct& ts = _trd_blk._block->_trades[tidx];
					wt_strncpy_s(ts._code, sizeof(ts._code), cInfo->getCode());
					wt_strncpy_s(ts._exchg, sizeof(ts._exchg), cInfo->getExchg());
					ts._direct = 1;
					ts._offset = 1;
					ts._price = price;
					ts._volume = maxQty;
					ts._trading_date = _tradingday;
					ts._trading_time = now;
				
				}
				else
				{
					logMembinFullOnce("_trd_blk");
				}
			}

				pDS->_position_profit *= (1 - maxQty / pDS->_volume);
				pDS->_volume -= maxQty;
				pDS->_closed_volume += maxQty;
				pItem._opencost -= maxQty * volscale*pDS->_open_price;
				left -= maxQty;
			}
		}

		//如果还有剩余的没处理，则开多仓
		if (decimal::gt(unhandle, 0))
		{
			SpinLock lock(_pos_blk._mutex);
				if (_pos_blk._block != NULL && _pos_blk._block->_size < _pos_blk._block->_capacity && decimal::gt(unhandle, 0.0))
				{
			uint32_t idx = _pos_blk._block->_size;
			_pos_blk._block->_size++;
			uft::DetailStruct& ds = _pos_blk._block->_details[idx];
			wt_strncpy_s(ds._code, sizeof(ds._code), cInfo->getCode());
			wt_strncpy_s(ds._exchg, sizeof(ds._exchg), cInfo->getExchg());
			ds._direct = 0;
			ds._open_price = price;
			ds._open_time = now;
			ds._position_profit = 0;
			ds._open_tdate = _tradingday;
			ds._volume = unhandle;

			ds._position_profit = 0;
			ds._closed_volume = 0;
			ds._closed_profit = 0;

			pItem._details.emplace_back(&ds);
			pItem._opencost += unhandle * volscale*price;
			pItem._volume += unhandle;
		
				}
				else
				{
					logMembinFullOnce("_pos_blk");
				}
			}

		//落地开多成交明细
		{
			SpinLock lock(_trd_blk._mutex);
				if (_trd_blk._block != NULL && _trd_blk._block->_size < _trd_blk._block->_capacity && decimal::gt(unhandle, 0.0))
				{
			uint32_t tidx = _trd_blk._block->_size;
			_trd_blk._block->_size++;
			uft::TradeStruct& ts = _trd_blk._block->_trades[tidx];
			wt_strncpy_s(ts._code, sizeof(ts._code), cInfo->getCode());
			wt_strncpy_s(ts._exchg, sizeof(ts._exchg), cInfo->getExchg());
			ts._direct = 0;
			ts._offset = 0;
			ts._price = price;
			ts._volume = unhandle;
			ts._trading_date = _tradingday;
			ts._trading_time = now;
		
				}
				else
				{
					logMembinFullOnce("_trd_blk");
				}
			}
	}
	else
	{
		double unhandle = vol;

		//卖出的时候，有多头就先平多
		if (decimal::gt(pItem._volume, 0))
		{
			double thisQty = min(pItem._volume, vol);

			pItem._volume -= thisQty;
			unhandle -= thisQty;

			double left = thisQty;
			for (uint32_t idx = pItem._valid_idx; idx < pItem._details.size(); idx++)
			{
				uft::DetailStruct* pDS = pItem._details[idx];
				//只有索引递增，才递进，不递增就不递进
				if (decimal::eq(pDS->_volume, 0.0) && (idx == pItem._valid_idx + 1))
				{
					pItem._valid_idx++;
					continue;
				}

				//只平多头
				if (pDS->_direct != 0)
				{
					continue;
				}

				if (decimal::eq(left, 0))
					break;

				double maxQty = std::min(left, pDS->_volume);

				//生成回合明细
				{
					SpinLock lock(_rnd_blk._mutex);
				if (_rnd_blk._block != NULL && _rnd_blk._block->_size < _rnd_blk._block->_capacity)
				{
					uint32_t ridx = _rnd_blk._block->_size;
					_rnd_blk._block->_size++;
					uft::RoundStruct& rs = _rnd_blk._block->_rounds[ridx];
					wt_strncpy_s(rs._code, sizeof(rs._code), cInfo->getCode());
					wt_strncpy_s(rs._exchg, sizeof(rs._exchg), cInfo->getExchg());

					rs._open_price = pDS->_open_price;
					rs._open_time = pDS->_open_time;
					rs._close_price = price;
					rs._close_time = now;
					rs._direct = 0;
					rs._volume = maxQty;
					rs._profit = (rs._close_price - rs._open_price)*maxQty*volscale;

					pItem._total_profit += rs._profit;
					pDS->_closed_profit += rs._profit;
				
				}
				else
				{
					logMembinFullOnce("_rnd_blk");
				}
			}

				//落地平多的成交明细
				{
					SpinLock lock(_trd_blk._mutex);
				if (_trd_blk._block != NULL && _trd_blk._block->_size < _trd_blk._block->_capacity)
				{
					uint32_t tidx = _trd_blk._block->_size;
					_trd_blk._block->_size++;
					uft::TradeStruct& ts = _trd_blk._block->_trades[tidx];
					wt_strncpy_s(ts._code, sizeof(ts._code), cInfo->getCode());
					wt_strncpy_s(ts._exchg, sizeof(ts._exchg), cInfo->getExchg());
					ts._direct = 0;
					ts._offset = 1;
					ts._price = price;
					ts._volume = maxQty;
					ts._trading_date = _tradingday;
					ts._trading_time = now;
				
				}
				else
				{
					logMembinFullOnce("_trd_blk");
				}
			}

				pDS->_position_profit *= (1 - maxQty / pDS->_volume);
				pDS->_volume -= maxQty;
				pDS->_closed_volume += maxQty;
				pItem._opencost -= maxQty * volscale*pDS->_open_price;
				left -= maxQty;
			}
		}

		//如果还有剩余的没处理，则开空仓
		if (decimal::gt(unhandle, 0))
		{
			SpinLock lock(_pos_blk._mutex);
				if (_pos_blk._block != NULL && _pos_blk._block->_size < _pos_blk._block->_capacity && decimal::gt(unhandle, 0.0))
				{
			uint32_t idx = _pos_blk._block->_size;
			_pos_blk._block->_size++;
			uft::DetailStruct& ds = _pos_blk._block->_details[idx];
			wt_strncpy_s(ds._code, sizeof(ds._code), cInfo->getCode());
			wt_strncpy_s(ds._exchg, sizeof(ds._exchg), cInfo->getExchg());
			ds._direct = 1;
			ds._open_price = price;
			ds._open_time = now;
			ds._position_profit = 0;
			ds._open_tdate = _tradingday;
			ds._volume = unhandle;

			ds._position_profit = 0;
			ds._closed_volume = 0;
			ds._closed_profit = 0;

			pItem._details.emplace_back(&ds);
			pItem._opencost += unhandle * volscale*price;
			pItem._volume -= unhandle;
		
				}
				else
				{
					logMembinFullOnce("_pos_blk");
				}
			}

		//生成开空成交明细
		{
			SpinLock lock(_trd_blk._mutex);
				if (_trd_blk._block != NULL && _trd_blk._block->_size < _trd_blk._block->_capacity && decimal::gt(unhandle, 0.0))
				{
			uint32_t tidx = _trd_blk._block->_size;
			_trd_blk._block->_size++;
			uft::TradeStruct& ts = _trd_blk._block->_trades[tidx];
			wt_strncpy_s(ts._code, sizeof(ts._code), cInfo->getCode());
			wt_strncpy_s(ts._exchg, sizeof(ts._exchg), cInfo->getExchg());
			ts._direct = 1;
			ts._offset = 0;
			ts._price = price;
			// 19.27 sell-branch 修复: 必须写 unhandle(扣除平仓后的剩余量), 原实现写
			// vol(全量) 使含平仓成分的卖单平仓量双计、纯平仓卖单产生全量假开空记录
			// (journal 量虚高 24.2%, 2026-09-24 对账实证; 买分支本就写 unhandle)。
			ts._volume = unhandle;
			ts._trading_date = _tradingday;
			ts._trading_time = now;
		
				}
				else
				{
					logMembinFullOnce("_trd_blk");
				}
			}
	}

	}

	/*
	if (isLong)
	{
		if (isOpen)
		{
			pItem.l_volume += vol;

			{
				SpinLock lock(_pos_blk._mutex);
				uint32_t idx = _pos_blk._block->_size;
				_pos_blk._block->_size++;
				uft::DetailStruct& ds = _pos_blk._block->_details[idx];
				wt_strcpy(ds._code, cInfo->getCode());
				wt_strcpy(ds._exchg, cInfo->getExchg());
				ds._direct = 0;
				ds._open_price = price;
				ds._open_time = now;
				ds._position_profit = 0;
				ds._open_tdate = _tradingday;
				ds._volume = vol;

				ds._position_profit = 0;
				ds._closed_volume = 0;
				ds._closed_profit = 0;

				pItem._details.emplace_back(&ds);
				pItem.l_opencost += vol * volscale*price;
			}

			{
				SpinLock lock(_trd_blk._mutex);
				uint32_t tidx = _trd_blk._block->_size;
				_trd_blk._block->_size++;
				uft::TradeStruct& ts = _trd_blk._block->_trades[tidx];
				wt_strcpy(ts._code, cInfo->getCode());
				wt_strcpy(ts._exchg, cInfo->getExchg());
				ts._direct = 0;
				ts._offset = offset;
				ts._price = price;
				ts._volume = vol;
				ts._trading_date = _tradingday;
				ts._trading_time = now;
			}
		}
		else
		{
			//处理平仓
			pItem.l_volume -= vol;
			
			double left = vol;
			for(uint32_t idx = pItem._valid_idx; idx < pItem._details.size(); idx++)
			{
				uft::DetailStruct* pDS = pItem._details[idx];
				//只有索引递增，才递进，不递增就不递进
				if(decimal::eq(pDS->_volume, 0.0) && (idx == pItem._valid_idx+1))
				{
					pItem._valid_idx++;
					continue;
				}

				if (pDS->_direct != 0)
				{
					continue;
				}

				double maxQty = std::min(left, pDS->_volume);
				{
					SpinLock lock(_rnd_blk._mutex);
					uint32_t ridx = _rnd_blk._block->_size;
					_rnd_blk._block->_size++;
					uft::RoundStruct& rs = _rnd_blk._block->_rounds[ridx];
					wt_strcpy(rs._code, cInfo->getCode());
					wt_strcpy(rs._exchg, cInfo->getExchg());

					rs._open_price = pDS->_open_price;
					rs._open_time = pDS->_open_time;
					rs._close_price = price;
					rs._close_time = now;
					rs._direct = 0;
					rs._volume = maxQty;
					rs._profit = (rs._close_price - rs._open_price)*maxQty*cInfo->getCommInfo()->getVolScale();
					pItem.total_profit += rs._profit;
				}	

				pDS->_volume -= maxQty;
				pItem.l_opencost -= maxQty * volscale*price;
				left -= maxQty;
			}

			{
				SpinLock lock(_trd_blk._mutex);
				uint32_t tidx = _trd_blk._block->_size;
				_trd_blk._block->_size++;
				uft::TradeStruct& ts = _trd_blk._block->_trades[tidx];
				wt_strcpy(ts._code, cInfo->getCode());
				wt_strcpy(ts._exchg, cInfo->getExchg());
				ts._direct = 0;
				ts._offset = offset;
				ts._price = price;
				ts._volume = vol;
				ts._trading_date = _tradingday;
				ts._trading_time = now;
			}
		}
	}
	else
	{
		if (isOpen)
		{
			pItem.s_volume += vol;

			{
				SpinLock lock(_pos_blk._mutex);
				uint32_t idx = _pos_blk._block->_size;
				_pos_blk._block->_size++;
				uft::DetailStruct& ds = _pos_blk._block->_details[idx];
				wt_strcpy(ds._code, cInfo->getCode());
				wt_strcpy(ds._exchg, cInfo->getExchg());
				ds._direct = 1;
				ds._open_price = price;
				ds._open_time = TimeUtils::getLocalTimeNow();
				ds._position_profit = 0;
				ds._open_tdate = _tradingday;
				ds._volume = vol;

				ds._position_profit = 0;
				ds._closed_volume = 0;
				ds._closed_profit = 0;

				pItem._details.emplace_back(&ds);
				pItem.s_opencost += vol * volscale*price;
			}

			{
				SpinLock lock(_trd_blk._mutex);
				uint32_t tidx = _trd_blk._block->_size;
				_trd_blk._block->_size++;
				uft::TradeStruct& ts = _trd_blk._block->_trades[tidx];
				wt_strcpy(ts._code, cInfo->getCode());
				wt_strcpy(ts._exchg, cInfo->getExchg());
				ts._direct = 1;
				ts._offset = offset;
				ts._price = price;
				ts._volume = vol;
				ts._trading_date = _tradingday;
				ts._trading_time = now;
			}
		}
		else
		{
			pItem.s_volume -= vol;

			double left = vol;
			for (uint32_t idx = pItem._valid_idx; idx < pItem._details.size(); idx++)
			{
				uft::DetailStruct* pDS = pItem._details[idx];
				//只有索引递增，才递进，不递增就不递进
				if (decimal::eq(pDS->_volume, 0.0) && (idx == pItem._valid_idx + 1))
				{
					pItem._valid_idx++;
					continue;
				}

				if (pDS->_direct != 1)
					continue;

				double maxQty = std::min(left, pDS->_volume);
				{
					SpinLock lock(_rnd_blk._mutex);
					uint32_t ridx = _rnd_blk._block->_size;
					_rnd_blk._block->_size++;
					uft::RoundStruct& rs = _rnd_blk._block->_rounds[ridx];
					wt_strcpy(rs._code, cInfo->getCode());
					wt_strcpy(rs._exchg, cInfo->getExchg());

					rs._open_price = pDS->_open_price;
					rs._open_time = pDS->_open_time;
					rs._close_price = price;
					rs._close_time = now;
					rs._direct = 1;
					rs._volume = maxQty;
					rs._profit = -1*(rs._close_price - rs._open_price)*maxQty*cInfo->getCommInfo()->getVolScale();
					pItem.total_profit += rs._profit;
				}

				pDS->_volume -= maxQty;
				left -= maxQty;
				pItem.s_opencost -= maxQty * volscale*price;
			}

			{
				SpinLock lock(_trd_blk._mutex);
				uint32_t tidx = _trd_blk._block->_size;
				_trd_blk._block->_size++;
				uft::TradeStruct& ts = _trd_blk._block->_trades[tidx];
				wt_strcpy(ts._code, cInfo->getCode());
				wt_strcpy(ts._exchg, cInfo->getExchg());
				ts._direct = 1;
				ts._offset = offset;
				ts._price = price;
				ts._volume = vol;
				ts._trading_date = _tradingday;
				ts._trading_time = now;
			}
		}
	}
	*/

	if (_strategy)
		_strategy->on_trade(this, localid, stdCode, isLong, offset, vol, price);
}

void UftStraContext::on_order(uint32_t localid, const char* stdCode, bool isLong, uint32_t offset, double totalQty, double leftQty, double price, bool isCanceled /* = false */)
{
	if (!is_my_order(localid))
	{
		OrphanEvt ev;
		ev.kind = OrphanKind::Order;
		ev.steady_ms = ctxSteadyNowMs();
		ev.stdCode = stdCode ? stdCode : "";
		ev.isLong = isLong; ev.offset = offset; ev.totalQty = totalQty; ev.leftQty = leftQty; ev.price = price;
		ev.flagBool = isCanceled;
		if (handleOrphanGate(localid, ev))
			return;
	}

	WTSContractInfo* cInfo = _engine ? _engine->get_contract_info(stdCode) : nullptr;
	if (cInfo == nullptr)
	{
		WTSLogger::error("UftStraContext[{}] on_order: contract info not found for {}", _name, stdCode);
		return;
	}

	// F2: 不在锁外持有 _order_ids 迭代器跨临界区 (防 rehash 失效); cur_ptr 分步加锁读写
	uft::OrderStruct* cur_ptr = nullptr;
	{
		std::lock_guard<std::mutex> lk(_order_map_mtx);
		auto it = _order_ids.find(localid);
		if (it == _order_ids.end())
			return;
		cur_ptr = it->second;
	}

	if (cur_ptr == NULL)
	{
		uft::OrderStruct* new_ptr = NULL;
		{
			SpinLock lock(_ord_blk._mutex);
			if (_ord_blk._block != NULL && _ord_blk._block->_size < _ord_blk._block->_capacity)
			{
				uint32_t idx = _ord_blk._block->_size;
				_ord_blk._block->_size++;
				uft::OrderStruct& os = _ord_blk._block->_orders[idx];
				wt_strncpy_s(os._code, sizeof(os._code), cInfo->getCode());
				wt_strncpy_s(os._exchg, sizeof(os._exchg), cInfo->getExchg());
				os._direct = 0;
				os._offset = offset;
				os._volume = totalQty;
				os._price = price;
				os._left = leftQty;
				os._oder_time = TimeUtils::getLocalTimeNow();

				if (isCanceled)
					os._state = 2;
				else
					os._state = leftQty == 0 ? 1 : 0;
				new_ptr = &os;
			}
			else
			{
				logMembinFullOnce("_ord_blk");
			}
		}
		{
			std::lock_guard<std::mutex> lk(_order_map_mtx);
			auto it = _order_ids.find(localid);
			if (it != _order_ids.end())
			{
				if (it->second == NULL)
					it->second = new_ptr;
				cur_ptr = it->second;
			}
		}
	}

	if (_strategy)
		_strategy->on_order(this, localid, stdCode, isLong, offset, totalQty, leftQty, price, isCanceled);
}

void UftStraContext::on_channel_ready(uint32_t tradingday)
{
	if (_tradingday != tradingday)
	{
		_tradingday = tradingday;
		if (!_local_data_loaded_once)
		{
			load_local_data();
			_local_data_loaded_once = true;
		}
		else
		{
			// F2: 进程内跨日/跨交易日重连不再粗暴重载强清 position.membin; 原地滚动日界保留 mmap 与有效持仓指针,
			// 仅在用户新放入 mannual.yaml 时走安全原子手册导入路径
			std::string folder = fmtutil::format("{}{}/", WtHelper::getOutputDir(), _name);
			std::string mannualfile = folder + "mannual.yaml";
			if (StdFile::exists(mannualfile.c_str()))
				load_local_data();
			else
				rolloverLocalDataInPlace(tradingday);
		}
	}

	if (_strategy)
	{
		struct PosSnap { std::string code; bool isLong; double vol; };
		std::vector<PosSnap> snaps;
		{
			std::lock_guard<std::recursive_mutex> pos_lk(_pos_mtx);
			snaps.reserve(_positions.size());
			for (const auto& v : _positions)
			{
				if (decimal::gt(v.second._volume, 0) || decimal::lt(v.second._volume, 0))
					snaps.push_back(PosSnap{v.first, v.second._volume > 0, v.second._volume});
			}
		}
		// 锁外回调策略, 防策略在 on_position 内调 ctx 接口引起锁嵌套
		for (const auto& s : snaps)
			_strategy->on_position(this, s.code.c_str(), s.isLong, s.vol, s.vol, 0, 0);

		_strategy->on_channel_ready(this);
	}
}

void UftStraContext::on_channel_lost()
{
	if (_strategy)
		_strategy->on_channel_lost(this);
}

void UftStraContext::on_entrust(uint32_t localid, const char* stdCode, bool bSuccess, const char* message)
{
	if (!is_my_order(localid))
	{
		OrphanEvt ev;
		ev.kind = OrphanKind::Entrust;
		ev.steady_ms = ctxSteadyNowMs();
		ev.stdCode = stdCode ? stdCode : "";
		ev.flagBool = bSuccess;
		ev.message = message ? message : "";
		if (handleOrphanGate(localid, ev))
			return;
	}

	if (_strategy)
		_strategy->on_entrust(localid, bSuccess, message);
}

void UftStraContext::on_cancel_reject(uint32_t localid, const char* stdCode, WTSCancelRejectType type)
{
	if (!is_my_order(localid))
	{
		OrphanEvt ev;
		ev.kind = OrphanKind::CancelReject;
		ev.steady_ms = ctxSteadyNowMs();
		ev.stdCode = stdCode ? stdCode : "";
		ev.crType = (uint32_t)type;
		if (handleOrphanGate(localid, ev))
			return;
	}

	if (_strategy)
		_strategy->on_cancel_reject(localid, type);
}

void UftStraContext::on_position(const char* stdCode, bool isLong, double prevol, double preavail, double newvol, double newavail, uint32_t tradingday)
{
	//账户的持仓通知不给策略了
	//if (_strategy)
	//	_strategy->on_position(this, stdCode, isLong, prevol, preavail, newvol, newavail);
}

void UftStraContext::on_session_begin(uint32_t uTDate)
{
	if (_strategy)
		_strategy->on_session_begin(this, uTDate);
}

void UftStraContext::on_session_end(uint32_t uTDate)
{
	if (_strategy)
		_strategy->on_session_end(this, uTDate);
}

void UftStraContext::on_params_updated()
{
	if (_strategy)
		_strategy->on_params_updated();
}

const char* UftStraContext::watch_param(const char* name, const char* val)
{
	return ShareManager::self().allocate_value(_name.c_str(), name, val, false, true);
}

int64_t UftStraContext::watch_param(const char* name, int64_t val)
{
	return *ShareManager::self().allocate_value(_name.c_str(), name, val, false, true);
}

int32_t UftStraContext::watch_param(const char* name, int32_t val)
{
	return *ShareManager::self().allocate_value(_name.c_str(), name, val, false, true);
}

uint64_t UftStraContext::watch_param(const char* name, uint64_t val)
{
	return *ShareManager::self().allocate_value(_name.c_str(), name, val, false, true);
}

uint32_t UftStraContext::watch_param(const char* name, uint32_t val)
{
	return *ShareManager::self().allocate_value(_name.c_str(), name, val, false, true);
}

double UftStraContext::watch_param(const char* name, double val)
{
	return *ShareManager::self().allocate_value(_name.c_str(), name, val, false, true);
}

void UftStraContext::commit_param_watcher()
{
	ShareManager::self().commit_param_watcher(_name.c_str());
}

const char* UftStraContext::read_param(const char* name, const char* defVal /* = "" */)
{
	return ShareManager::self().get_value(_name.c_str(), name, defVal);
}

int32_t UftStraContext::read_param(const char* name, int32_t defVal /* = 0 */)
{
	return ShareManager::self().get_value(_name.c_str(), name, defVal);
}

uint32_t UftStraContext::read_param(const char* name, uint32_t defVal /* = 0 */)
{
	return ShareManager::self().get_value(_name.c_str(), name, defVal);
}

int64_t UftStraContext::read_param(const char* name, int64_t defVal /* = 0 */)
{
	return ShareManager::self().get_value(_name.c_str(), name, defVal);
}

uint64_t UftStraContext::read_param(const char* name, uint64_t defVal /* = 0 */)
{
	return ShareManager::self().get_value(_name.c_str(), name, defVal);
}

double UftStraContext::read_param(const char* name, double defVal /* = 0 */)
{
	return ShareManager::self().get_value(_name.c_str(), name, defVal);
}

int32_t* UftStraContext::sync_param(const char* name, int32_t initVal /* = 0 */, bool bForceWrite/* = false*/)
{
	return ShareManager::self().allocate_value(_name.c_str(), name, initVal, bForceWrite, false);
}

uint32_t* UftStraContext::sync_param(const char* name, uint32_t initVal /* = 0 */, bool bForceWrite/* = false*/)
{
	return ShareManager::self().allocate_value(_name.c_str(), name, initVal, bForceWrite, false);
}

int64_t* UftStraContext::sync_param(const char* name, int64_t initVal /* = 0 */, bool bForceWrite/* = false*/)
{
	return ShareManager::self().allocate_value(_name.c_str(), name, initVal, bForceWrite, false);
}

uint64_t* UftStraContext::sync_param(const char* name, uint64_t initVal /* = 0 */, bool bForceWrite/* = false*/)
{
	return ShareManager::self().allocate_value(_name.c_str(), name, initVal, bForceWrite, false);
}

double* UftStraContext::sync_param(const char* name, double initVal /* = 0 */, bool bForceWrite/* = false*/)
{
	return ShareManager::self().allocate_value(_name.c_str(), name, initVal, bForceWrite, false);
}

const char* UftStraContext::sync_param(const char* name, const char* initVal /* = "" */, bool bForceWrite/* = false*/)
{
	return ShareManager::self().allocate_value(_name.c_str(), name, initVal, bForceWrite);
}

double UftStraContext::stra_get_position(const char* stdCode, bool bOnlyValid /* = false */, int32_t iFlag /* = 0 */)
{
	if (!_trader) return 0.0;
	return _trader->getPosition(stdCode, bOnlyValid, iFlag);
}

double UftStraContext::stra_get_local_position(const char* stdCode)
{
	std::lock_guard<std::recursive_mutex> pos_lk(_pos_mtx);
	auto it = _positions.find(stdCode);
	if (it == _positions.end())
		return 0.0;

	const PosInfo& pInfo = it->second;
	return pInfo._volume;
}

double UftStraContext::stra_get_local_posprofit(const char* stdCode)
{
	std::lock_guard<std::recursive_mutex> pos_lk(_pos_mtx);
	auto it = _positions.find(stdCode);
	if (it == _positions.end())
		return 0.0;

	const PosInfo& pInfo = it->second;
	return pInfo._dynprofit;
}

double UftStraContext::stra_get_local_closeprofit(const char* stdCode)
{
	std::lock_guard<std::recursive_mutex> pos_lk(_pos_mtx);
	auto it = _positions.find(stdCode);
	if (it == _positions.end())
		return 0.0;

	const PosInfo& pInfo = it->second;
	return pInfo._total_profit;
}


double UftStraContext::stra_enum_position(const char* stdCode)
{
	if (!_trader) return 0.0;
	return _trader->enumPosition(stdCode);
}

double UftStraContext::stra_get_undone(const char* stdCode)
{
	if (!_trader) return 0.0;
	return _trader->getUndoneQty(stdCode);
}

uint32_t UftStraContext::stra_get_infos(const char* stdCode)
{
	if (!_trader) return 0;
	return _trader->getInfos(stdCode);
}

double UftStraContext::stra_get_price(const char* stdCode)
{
	return _engine->get_cur_price(stdCode);
}

uint32_t UftStraContext::stra_get_date()
{
	return _engine->get_date();
}

uint32_t UftStraContext::stra_get_time()
{
	return _engine->get_raw_time();
}

uint32_t UftStraContext::stra_get_secs()
{
	return _engine->get_secs();
}

void UftStraContext::pruneOrphansLocked(uint64_t now_steady_ms)
{
	for (auto it = _pending_orphans.begin(); it != _pending_orphans.end(); )
	{
		auto& vec = it->second;
		vec.erase(std::remove_if(vec.begin(), vec.end(), [&](const OrphanEvt& e) {
			return (now_steady_ms >= e.steady_ms && now_steady_ms - e.steady_ms > 1000ULL);
		}), vec.end());
		if (vec.empty())
			it = _pending_orphans.erase(it);
		else
			++it;
	}
}

bool UftStraContext::handleOrphanGate(uint32_t localid, const OrphanEvt& ev)
{
	// 非法 localid 直接丢弃不暂存
	if (localid == 0 || localid == UINT32_MAX)
		return true;

	std::lock_guard<std::mutex> lk(_order_map_mtx);
	if (_order_ids.find(localid) != _order_ids.end())
		return false; // 并发期间已完成登记 -> 交由正常逻辑处理

	uint64_t now_ms = ctxSteadyNowMs();
	pruneOrphansLocked(now_ms);

	// 有界容量防外部海量陌生 localid 撑爆内存; 其它策略的单也会被暂存但永远不会被本 ctx registerOrder,
	// 1000ms 后由 pruneOrphansLocked 过期清理, 不会投递给本策略 (is_my_order 隔离不变)
	if (_pending_orphans.find(localid) == _pending_orphans.end() && _pending_orphans.size() >= 8192)
		return true;

	auto& vec = _pending_orphans[localid];
	if (vec.size() < 64)
		vec.push_back(ev);
	return true;
}

void UftStraContext::registerOrder(uint32_t localid, const char* stdCode)
{
	if (localid == 0 || localid == UINT32_MAX)
		return;

	std::vector<OrphanEvt> replay;
	{
		std::lock_guard<std::mutex> lk(_order_map_mtx);
		if (_order_ids.find(localid) == _order_ids.end())
			_order_ids.emplace(localid, (uft::OrderStruct*)NULL);
		if (_order_codes.find(localid) == _order_codes.end())
			_order_codes.emplace(localid, stdCode ? stdCode : "");
		// 不覆盖已有非空 OrderStruct* 指针 (防重复 register 清掉已有槽位引用)

		auto it = _pending_orphans.find(localid);
		if (it != _pending_orphans.end())
		{
			replay.swap(it->second);
			_pending_orphans.erase(it);
		}
	}

	// 锁外按原到达顺序重放暂存回调 (重入自身回调方法, is_my_order 已为真, 走完整 _positions/membin/策略通知逻辑)
	for (const auto& e : replay)
	{
		switch (e.kind)
		{
		case OrphanKind::Trade:
			on_trade(localid, e.stdCode.c_str(), e.isLong, e.offset, e.totalQty, e.price);
			break;
		case OrphanKind::Order:
			on_order(localid, e.stdCode.c_str(), e.isLong, e.offset, e.totalQty, e.leftQty, e.price, e.flagBool);
			break;
		case OrphanKind::Entrust:
			on_entrust(localid, e.stdCode.c_str(), e.flagBool, e.message.c_str());
			break;
		case OrphanKind::CancelReject:
			on_cancel_reject(localid, e.stdCode.c_str(), (WTSCancelRejectType)e.crType);
			break;
		}
	}
}

bool UftStraContext::stra_cancel(uint32_t localid)
{
	if (!_trader || localid == 0 || localid == UINT32_MAX)
		return false;
	return _trader->cancel(localid);
}

OrderIDs UftStraContext::stra_cancel_all(const char* stdCode)
{
	// 2026-10-18: 只撤本策略 context 下的单。多策略共享账户时，
	// TraderAdapter::cancelAll 是账户/合约级，会把其他策略的单一起撤掉。
	const std::string code = stdCode ? stdCode : "";
	std::vector<uint32_t> ids;
	{
		std::lock_guard<std::mutex> lk(_order_map_mtx);
		ids.reserve(_order_codes.size());
		for (auto it = _order_codes.begin(); it != _order_codes.end(); ++it)
		{
			if (code.empty() || it->second == code)
				ids.push_back(it->first);
		}
	}
	if (!_trader)
		return {};

	OrderIDs ret;
	for (uint32_t localid : ids)
	{
		if (_trader->cancel(localid))
			ret.emplace_back(localid);
	}
	return ret;
}

OrderIDs UftStraContext::stra_buy(const char* stdCode, double price, double qty, int flag /* = 0 */)
{
	if (!_trader)
		return OrderIDs();
	auto ids = _trader->buy(stdCode, price, qty, flag, false);

	for(uint32_t localid : ids)
		registerOrder(localid, stdCode);
	return std::move(ids);
}

OrderIDs UftStraContext::stra_sell(const char* stdCode, double price, double qty, int flag /* = 0 */)
{
	if (!_trader)
		return OrderIDs();
	auto ids = _trader->sell(stdCode, price, qty, flag, false);
	for (uint32_t localid : ids)
		registerOrder(localid, stdCode);
	return std::move(ids);
}

uint32_t UftStraContext::stra_enter_long(const char* stdCode, double price, double qty, int flag /* = 0 */)
{
	if (!_trader)
		return UINT_MAX; // F5 复核加固: 停机 detach 后策略后台线程若重入调用返回失败哨兵不空指针崩
	uint32_t localid = _trader->openLong(stdCode, price, qty, flag);
	registerOrder(localid, stdCode);
	return localid;
}

uint32_t UftStraContext::stra_exit_long(const char* stdCode, double price, double qty, bool isToday /* = false */, int flag /* = 0 */)
{
	if (!_trader)
		return UINT_MAX; // F5 复核加固: 停机 detach 后策略后台线程若重入调用返回失败哨兵不空指针崩
	uint32_t localid = _trader->closeLong(stdCode, price, qty, isToday, flag);
	registerOrder(localid, stdCode);
	return localid;
}

uint32_t UftStraContext::stra_enter_short(const char* stdCode, double price, double qty, int flag /* = 0 */)
{
	if (!_trader)
		return UINT_MAX; // F5 复核加固: 停机 detach 后策略后台线程若重入调用返回失败哨兵不空指针崩
	uint32_t localid = _trader->openShort(stdCode, price, qty, flag);
	registerOrder(localid, stdCode);
	return localid;
}

uint32_t UftStraContext::stra_exit_short(const char* stdCode, double price, double qty, bool isToday /* = false */, int flag /* = 0 */)
{
	if (!_trader)
		return UINT_MAX; // F5 复核加固: 停机 detach 后策略后台线程若重入调用返回失败哨兵不空指针崩
	uint32_t localid = _trader->closeShort(stdCode, price, qty, isToday, flag);
	registerOrder(localid, stdCode);
	return localid;
}

WTSCommodityInfo* UftStraContext::stra_get_comminfo(const char* stdCode)
{
	return _engine->get_commodity_info(stdCode);
}

WTSKlineSlice* UftStraContext::stra_get_bars(const char* stdCode, const char* period, uint32_t count)
{
	thread_local static char basePeriod[2] = { 0 };
	basePeriod[0] = period[0];
	uint32_t times = 1;
	if (strlen(period) > 1)
		times = strtoul(period + 1, NULL, 10);

	WTSKlineSlice* ret = _engine->get_kline_slice(_context_id, stdCode, basePeriod, count, times);

	if (ret)
		_engine->sub_tick(id(), stdCode);

	return ret;
}

WTSTickSlice* UftStraContext::stra_get_ticks(const char* stdCode, uint32_t count)
{
	WTSTickSlice* ticks = _engine->get_tick_slice(_context_id, stdCode, count);

	if (ticks)
		_engine->sub_tick(id(), stdCode);
	return ticks;
}

WTSOrdDtlSlice* UftStraContext::stra_get_order_detail(const char* stdCode, uint32_t count)
{
	WTSOrdDtlSlice* ret = _engine->get_order_detail_slice(_context_id, stdCode, count);

	if (ret)
		_engine->sub_order_detail(id(), stdCode);
	return ret;
}

WTSOrdQueSlice* UftStraContext::stra_get_order_queue(const char* stdCode, uint32_t count)
{
	WTSOrdQueSlice* ret = _engine->get_order_queue_slice(_context_id, stdCode, count);

	if (ret)
		_engine->sub_order_queue(id(), stdCode);
	return ret;
}


WTSTransSlice* UftStraContext::stra_get_transaction(const char* stdCode, uint32_t count)
{
	WTSTransSlice* ret = _engine->get_transaction_slice(_context_id, stdCode, count);

	if (ret)
		_engine->sub_transaction(id(), stdCode);
	return ret;
}


WTSTickData* UftStraContext::stra_get_last_tick(const char* stdCode)
{
	return _engine->get_last_tick(_context_id, stdCode);
}

void UftStraContext::stra_sub_ticks(const char* stdCode)
{
	_engine->sub_tick(id(), stdCode);
	log_info("Market Data subscribed: {}", stdCode);
}

void UftStraContext::stra_sub_order_details(const char* stdCode)
{
	_engine->sub_order_detail(id(), stdCode);
	log_info("Order details subscribed: {}", stdCode);
}

void UftStraContext::stra_sub_order_queues(const char* stdCode)
{
	_engine->sub_order_queue(id(), stdCode);
	log_info("Order queues subscribed: {}", stdCode);
}

void UftStraContext::stra_sub_transactions(const char* stdCode)
{
	_engine->sub_transaction(id(), stdCode);
	log_info("Transactions subscribed: {}", stdCode);
}

void UftStraContext::stra_log_info(const char* message)
{
	WTSLogger::log_dyn_raw("strategy", _name.c_str(), LL_INFO, message);
}

void UftStraContext::stra_log_debug(const char* message)
{
	WTSLogger::log_dyn_raw("strategy", _name.c_str(), LL_DEBUG, message);
}

void UftStraContext::stra_log_error(const char* message)
{
	WTSLogger::log_dyn_raw("strategy", _name.c_str(), LL_ERROR, message);
}

void UftStraContext::rolloverLocalDataInPlace(uint32_t new_tdate)
{
	// 原地跨日滚动: 不解除 mmap, 因此 _positions 里所有 _details 裸指针保持有效;
	// 仅重置日界日期、_size 计数与日平仓盈亏 (持仓 _volume/_open_price/_volume 明细不动)
	std::lock_guard<std::recursive_mutex> pos_lk(_pos_mtx);

	if (_pos_blk._block)
	{
		SpinLock lock(_pos_blk._mutex);
		uint32_t cap = (_pos_blk._block->_capacity > 0 && _pos_blk._block->_capacity <= DATA_SIZE_STEP)
			? _pos_blk._block->_capacity : DATA_SIZE_STEP;
		uint32_t sz = _pos_blk._block->_size < cap ? _pos_blk._block->_size : cap;
		_pos_blk._block->_size = sz;
		for (uint32_t i = 0; i < sz; i++)
			_pos_blk._block->_details[i]._closed_profit = 0;
		_pos_blk._block->_date = new_tdate;
	}
	for (auto& kv : _positions)
	{
		kv.second._total_profit = 0.0;
		kv.second._dynprofit = 0.0;
	}

	auto resetDailyBlock = [&](auto& pair) {
		if (!pair._block) return;
		SpinLock lock(pair._mutex);
		uint32_t cap = (pair._block->_capacity > 0 && pair._block->_capacity <= DATA_SIZE_STEP)
			? pair._block->_capacity : DATA_SIZE_STEP;
		pair._block->_size = 0;
		pair._block->_date = new_tdate;
		(void)cap;
	};
	// 日切订单/成交/回合计数归零 (与 load_local_data 日切清零语义一致, 但不 memset 超界)
	{
		SpinLock lock(_ord_blk._mutex);
		if (_ord_blk._block) { _ord_blk._block->_size = 0; _ord_blk._block->_date = new_tdate; }
	}
	{
		SpinLock lock(_trd_blk._mutex);
		if (_trd_blk._block) { _trd_blk._block->_size = 0; _trd_blk._block->_date = new_tdate; }
	}
	{
		SpinLock lock(_rnd_blk._mutex);
		if (_rnd_blk._block) { _rnd_blk._block->_size = 0; _rnd_blk._block->_date = new_tdate; }
	}
	WTSLogger::info("[UftStraContext] {} in-place trading-day rollover to {} (membin mapping & open positions preserved)", _name, new_tdate);
}

void UftStraContext::load_local_data()
{
	if (_tradingday == 0)
		return;

	std::string folder = fmtutil::format("{}{}/", WtHelper::getOutputDir(), _name);
	if (!StdFile::exists(folder.c_str()))
		BoostFile::create_directories(folder.c_str());

	const size_t pos_file_size = sizeof(uft::PositionBlock) + sizeof(uft::DetailStruct) * DATA_SIZE_STEP;
	const size_t ord_file_size = sizeof(uft::OrderBlock) + sizeof(uft::OrderStruct) * DATA_SIZE_STEP;
	const size_t trd_file_size = sizeof(uft::TradeBlock) + sizeof(uft::TradeStruct) * DATA_SIZE_STEP;
	const size_t rnd_file_size = sizeof(uft::RoundBlock) + sizeof(uft::RoundStruct) * DATA_SIZE_STEP;

	auto ensureFileSize = [](const std::string& filename, size_t sz, bool& isNew) -> bool {
		isNew = false;
		if (!StdFile::exists(filename.c_str()))
		{
			BoostFile bf;
			bf.create_new_file(filename.c_str());
			bf.truncate_file(sz);
			bf.close_file();
			isNew = true;
			return true;
		}
		try
		{
			if (boost::filesystem::file_size(filename) < (uintmax_t)sizeof(uft::BlockHeader))
			{
				// 损坏/过小的既有文件: 不映射(防 SIGBUS), 打 ERROR 由调用方失败退出该块映射
				WTSLogger::error("[UftStraContext] local membin {} too small/corrupt, skip mapping", filename);
				return false;
			}
		}
		catch (...)
		{
			return false;
		}
		return true;
	};

	// ---------------- mannual.yaml: 完整校验 -> 内存组包写 tmp -> 原子 rename 替换 -> 全部成功才归档手册 ----------------
	bool manual_applied = false;
	std::string mannualfile = folder + "mannual.yaml";
	if (StdFile::exists(mannualfile.c_str()))
	{
		bool manual_ok = false;
		std::vector<uft::DetailStruct> valid_items;
		{
			VariantRelGuard manual_guard(WTSCfgLoader::load_from_file(mannualfile.c_str()));
			WTSVariant* manual = manual_guard.p;
			if (manual == NULL)
			{
				WTSLogger::error("parsing mannual file {} failed", mannualfile);
			}
			else
			{
				WTSVariant* ayDetails = manual->get("details");
				if (ayDetails != NULL && ayDetails->type() == WTSVariant::VT_Array && ayDetails->size() <= DATA_SIZE_STEP)
				{
					manual_ok = true;
					valid_items.reserve(ayDetails->size());
					for (uint32_t i = 0; i < ayDetails->size(); i++)
					{
						WTSVariant* objDetail = ayDetails->get(i);
						if (!objDetail || objDetail->type() != WTSVariant::VT_Object) { manual_ok = false; break; }
						const char* exchg = objDetail->getCString("exchg");
						const char* code = objDetail->getCString("code");
						if (!exchg || !*exchg || !code || !*code || strchr(code, '.') != NULL) { manual_ok = false; break; }
						WTSContractInfo* cInfo = _engine ? _engine->get_basedata_mgr()->getContract(code, exchg) : nullptr;
						double vol = objDetail->getDouble("volume");
						double op = objDetail->getDouble("openprice");
						uint32_t dir = objDetail->getUInt32("direct");
						if (cInfo == NULL || !(vol >= 0.0) || !std::isfinite(vol) || !(op >= 0.0) || !std::isfinite(op) || (dir != 0 && dir != 1))
						{
							WTSLogger::error("[UftStraContext] mannual item {} invalid or contract unknown -> abort whole manual import safely", i);
							manual_ok = false;
							break;
						}
						uft::DetailStruct ds;
						wt_strncpy_s(ds._exchg, sizeof(ds._exchg), exchg);
						wt_strncpy_s(ds._code, sizeof(ds._code), code);
						ds._direct = dir;
						ds._volume = vol;
						ds._open_price = op;
						ds._open_time = (uint64_t)TimeUtils::getLocalTimeNow();
						ds._open_tdate = _tradingday;
						valid_items.push_back(ds);
					}
				}
				else
				{
					WTSLogger::error("[UftStraContext] mannual.yaml missing details array or oversized -> not consumed/renamed");
				}
			}
		}

		if (manual_ok)
		{
			// 先在内存缓冲区完整构造新 position.membin 镜像, 再写临时文件并原子 rename 替换正式文件
			std::vector<char> image(pos_file_size, 0);
			uft::PositionBlock* hdr = reinterpret_cast<uft::PositionBlock*>(image.data());
			wt_strncpy_s(hdr->_blk_flag, sizeof(hdr->_blk_flag), uft::BLK_FLAG);
			hdr->_date = _tradingday;
			hdr->_capacity = DATA_SIZE_STEP;
			hdr->_size = 0;
			for (size_t i = 0; i < valid_items.size() && hdr->_size < DATA_SIZE_STEP; i++)
			{
				// 用紧凑 _size 作下标 (原代码用循环 i 产生空洞并漏掉尾部数据)
				hdr->_details[hdr->_size] = valid_items[i];
				hdr->_size++;
			}

			const std::string tmp_file = folder + "position.membin.tmp";
			bool write_ok = false;
			{
				std::ofstream ofs(tmp_file.c_str(), std::ios::binary | std::ios::out | std::ios::trunc);
				if (ofs.is_open())
				{
					ofs.write(image.data(), (std::streamsize)image.size());
					ofs.flush();
					write_ok = ofs.good();
					ofs.close();
				}
			}
			if (write_ok)
			{
				try
				{
					{
						SpinLock lock(_pos_blk._mutex);
						std::lock_guard<std::recursive_mutex> pos_lk(_pos_mtx);
						_pos_blk._file.reset();
						_pos_blk._block = NULL;
						_positions.clear();
						boost::filesystem::rename(tmp_file, folder + "position.membin");
					}
					manual_applied = true;
					WTSLogger::log_dyn("strategy", _name.c_str(), LL_WARN, "loading mannual file {} done atomically, {} details imported", mannualfile, hdr->_size);
					try
					{
						std::string archived = fmtutil::format("{}.{}", mannualfile, TimeUtils::getYYYYMMDDhhmmss());
						boost::filesystem::rename(mannualfile, archived);
					}
					catch (const std::exception& e)
					{
						WTSLogger::error("[UftStraContext] archive mannual.yaml failed (positions already applied): {}", e.what());
					}
				}
				catch (const std::exception& e)
				{
					WTSLogger::error("[UftStraContext] atomic replace position.membin failed: {}", e.what());
				}
			}
			else
			{
				WTSLogger::error("[UftStraContext] write tmp position.membin failed, keep original membin & mannual.yaml untouched");
			}
		}
		else
		{
			WTSLogger::error("[UftStraContext] mannual.yaml invalid -> original position.membin and mannual.yaml kept unchanged");
		}
	}
	(void)manual_applied;

	// ---------------- position.membin ----------------
	if (_pos_blk._block == NULL || _pos_blk._block->_date != _tradingday)
	{
		SpinLock lock(_pos_blk._mutex);
		std::lock_guard<std::recursive_mutex> pos_lk(_pos_mtx);
		std::string filename = folder + "position.membin";
		bool isNew = false;
		if (ensureFileSize(filename, pos_file_size, isNew))
		{
			_pos_blk._file.reset(new BoostMappingFile);
			if (_pos_blk._file->map(filename.c_str()))
			{
				_pos_blk._block = (uft::PositionBlock*)_pos_blk._file->addr();
				if (isNew)
				{
					wt_strncpy_s(_pos_blk._block->_blk_flag, sizeof(_pos_blk._block->_blk_flag), uft::BLK_FLAG);
					_pos_blk._block->_date = _tradingday;
					_pos_blk._block->_capacity = DATA_SIZE_STEP;
					_pos_blk._block->_size = 0;
				}

				uint32_t cap = (_pos_blk._block->_capacity > 0 && _pos_blk._block->_capacity <= DATA_SIZE_STEP)
					? _pos_blk._block->_capacity : DATA_SIZE_STEP;
				uint32_t sz = _pos_blk._block->_size < cap ? _pos_blk._block->_size : cap;
				_pos_blk._block->_size = sz;

				if (_pos_blk._block->_date != 0 && _pos_blk._block->_date != _tradingday)
				{
					WTSLogger::log_dyn("strategy", _name.c_str(), LL_INFO, "Rolling local position date of {} -> {}", _pos_blk._block->_date, _tradingday);
					std::vector<uft::DetailStruct> details;
					details.reserve(sz);
					for (uint32_t i = 0; i < sz; i++)
					{
						uft::DetailStruct& ds = _pos_blk._block->_details[i];
						ds._closed_profit = 0;
						if (decimal::eq(ds._volume, 0))
							continue;
						WTSContractInfo* cInfo = _engine->get_basedata_mgr()->getContract(ds._code, ds._exchg);
						if (cInfo == NULL)
							continue;
						details.push_back(ds);
					}

					memset(_pos_blk._block->_details, 0, sizeof(uft::DetailStruct) * cap);
					if (!details.empty())
						memcpy(_pos_blk._block->_details, details.data(), sizeof(uft::DetailStruct) * details.size());
					_pos_blk._block->_size = (uint32_t)details.size();
					_pos_blk._block->_date = _tradingday;
				}

				// 先清空 _positions 再重建 (修复原跨日/重复加载不清空导致旧 mmap 悬垂指针与持仓重复累加)
				_positions.clear();
				for (uint32_t i = 0; i < sz && i < _pos_blk._block->_size; i++)
				{
					uft::DetailStruct& ds = _pos_blk._block->_details[i];
					WTSContractInfo* cInfo = _engine->get_basedata_mgr()->getContract(ds._code, ds._exchg);
					if (cInfo == NULL || ds._volume == 0)
						continue;

					PosInfo& posInfo = _positions[cInfo->getFullCode()];
					posInfo._total_profit += ds._closed_profit;
					posInfo._dynprofit += ds._position_profit;
					double signed_vol = ds._volume * (ds._direct == 0 ? 1 : -1);
					// 保持与 on_trade 一致的 _opencost 正幅值口径 (on_tick 空头用 +_opencost 还原)
					posInfo._opencost += ds._volume * ds._open_price * cInfo->getCommInfo()->getVolScale();
					posInfo._volume += signed_vol;
					posInfo._details.emplace_back(&ds);
				}
			}
			else
			{
				_pos_blk._file.reset();
				_pos_blk._block = NULL;
				_positions.clear();
			}
		}
		else
		{
			_pos_blk._file.reset();
			_pos_blk._block = NULL;
			_positions.clear();
		}
	}
	else
	{
		// 同日重载(非日切)也确保 _positions 与当前映射一致且无悬空指针
		// (首次加载已在上方分支; 若 _pos_blk._block 已存在但 _positions 为空且 size>0 时无需重建)
	}

	// ---------------- order / trade / round blocks ----------------
	auto loadDailyBlock = [&](auto& pair, const char* name, size_t file_sz, auto tag_ptr) {
		using BlockT = typename std::remove_pointer<decltype(tag_ptr)>::type;
		if (pair._block == NULL || pair._block->_date != _tradingday)
		{
			SpinLock lock(pair._mutex);
			std::string filename = folder + name;
			bool isNew = false;
			if (ensureFileSize(filename, file_sz, isNew))
			{
				pair._file.reset(new BoostMappingFile);
				if (pair._file->map(filename.c_str()))
				{
					pair._block = (BlockT*)pair._file->addr();
					if (isNew)
					{
						wt_strncpy_s(pair._block->_blk_flag, sizeof(pair._block->_blk_flag), uft::BLK_FLAG);
						pair._block->_date = _tradingday;
						pair._block->_capacity = DATA_SIZE_STEP;
						pair._block->_size = 0;
					}
					uint32_t cap = (pair._block->_capacity > 0 && pair._block->_capacity <= DATA_SIZE_STEP)
						? pair._block->_capacity : DATA_SIZE_STEP;
					if (pair._block->_size > cap) pair._block->_size = cap;
					if (pair._block->_date != 0 && pair._block->_date != _tradingday)
					{
						pair._block->_size = 0;
						pair._block->_date = _tradingday;
					}
				}
				else
				{
					pair._file.reset();
					pair._block = NULL;
				}
			}
			else
			{
				pair._file.reset();
				pair._block = NULL;
			}
		}
	};

	loadDailyBlock(_ord_blk, "order.membin", ord_file_size, (uft::OrderBlock*)nullptr);
	loadDailyBlock(_trd_blk, "trade.membin", trd_file_size, (uft::TradeBlock*)nullptr);
	loadDailyBlock(_rnd_blk, "round.membin", rnd_file_size, (uft::RoundBlock*)nullptr);

	// F2: 清理跨日残留的本地订单归属表? 保留当日未完成单的 _order_ids 归属 (不在日界强清在途单回调归属);
	// 仅清空过期孤儿暂存队列防止跨日残留回放
	{
		std::lock_guard<std::mutex> lk(_order_map_mtx);
		_pending_orphans.clear();
	}
}

std::pair<uint32_t, uint32_t> UftStraContext::stra_quote(const char* stdCode, double bidPrice, double bidQty,
									 double askPrice, double askQty, const char* userTag)
{
	// 双边报价：原生 quoteInsert (CTP ReqQuoteInsert / Esunny ReqOfferInsertNew)
	// 双腿独立 localid: 返回 {bidLocalId, askLocalId} (失败 {0,0})
	(void)userTag;
	if (!_trader)
		return {0, 0};

	const std::pair<uint32_t, uint32_t> ids = _trader->quote(stdCode, bidPrice, bidQty, askPrice, askQty);
	if (ids.first == 0 || ids.second == 0 || ids.first == ids.second ||
		ids.first == UINT_MAX || ids.second == UINT_MAX)
	{
		log_error("Quote failed: {} BID {}@{} ASK {}@{} (ids={},{})", stdCode, bidQty, bidPrice, askQty, askPrice, ids.first, ids.second);
		return {0, 0};
	}

	// 双腿分别登记归属: 保证 is_my_order、本地持仓归属与 early callback 暂存重放按腿独立工作
	registerOrder(ids.first, stdCode);
	registerOrder(ids.second, stdCode);

	log_info("Quote placed: {} BID {}@{} ASK {}@{} (local_ids={},{})",
		stdCode, bidQty, bidPrice, askQty, askPrice, ids.first, ids.second);

	return ids;
}

bool UftStraContext::stra_cancel_quote(uint32_t localid)
{
	// 撤销双边报价：原生 cancelQuote (CTP ReqQuoteAction)
	if (!_trader)
		return false;

	// F2: 撤单请求发出成功不代表撤成终态, 不再提前从 _order_ids 抹除 (防撤单被拒/迟到成交回报被 is_my_order 吞掉);
	// 归属清理保留至终态回报或跨日清理, 不在请求发出时断链
	return _trader->cancelQuote(localid);
}
