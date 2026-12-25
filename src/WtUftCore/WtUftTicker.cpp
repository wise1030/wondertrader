/*!
 * \file WtHftTicker.cpp
 * \project	WonderTrader
 *
 * \author Wesley
 * \date 2020/03/30
 * 
 * \brief 
 */
#include "WtUftTicker.h"
#include "WtUftEngine.h"
#include "../Includes/IDataReader.h"

#include "../Share/TimeUtils.hpp"
#include "../Includes/WTSSessionInfo.hpp"
#include "../Includes/IBaseDataMgr.h"

#include "../WTSTools/WTSLogger.h"

USING_NS_WTP;


WtUftRtTicker::WtUftRtTicker(WtUftEngine* engine)
	: _s_info(NULL)
	, _engine(engine)
	, _stopped(false)
	, _date(0)
	, _time(UINT_MAX)
	, _next_check_time(0)
	, _last_emit_pos(0)
	, _cur_pos(0)
{
}


WtUftRtTicker::~WtUftRtTicker()
{
	stop();
}

void WtUftRtTicker::init(const char* sessionID)
{
	if (!_engine)
	{
		_s_info = NULL;
		return;
	}
	_s_info = _engine->get_session_info(sessionID);
	if (!_s_info)
		WTSLogger::error("WtUftRtTicker init failed: session [{}] not found in basedata", sessionID ? sessionID : "");

	TimeUtils::getDateTime(_date, _time);
}

void WtUftRtTicker::on_tick(WTSTickData* curTick)
{
	if (_thrd == NULL)
	{
		if (_engine)
			_engine->on_tick(curTick->code(), curTick);
		return;
	}

	uint32_t uDate = curTick->actiondate();
	uint32_t uTime = curTick->actiontime();

	if (_date != 0 && (uDate < _date || (uDate == _date && uTime < _time)))
	{
		//WTSLogger::info("行情时间{}小于本地时间{}", uTime, _time);
		if (_engine)
			_engine->on_tick(curTick->code(), curTick);
		return;
	}

	_date = uDate;
	_time = uTime;

	uint32_t curMin = _time / 100000;
	uint32_t curSec = _time % 100000;
	uint32_t minutes = _s_info->timeToMinutes(curMin);
	bool isSecEnd = _s_info->isLastOfSection(curMin);
	if (isSecEnd)
	{
		minutes--;
	}
	minutes++;
	uint32_t rawMin = curMin;
	curMin = _s_info->minuteToTime(minutes);

	if (_cur_pos == 0)
	{
		//如果当前时间是0, 则直接赋值即可
		_cur_pos = minutes;
	}
	else if (_cur_pos < minutes)
	{
		//如果已记录的分钟小于新的分钟, 则需要触发闭合事件
		//这个时候要先触发闭合, 再修改平台时间和价格
		if (_last_emit_pos < _cur_pos)
		{
			//触发数据回放模块
			StdUniqueLock lock(_mtx);

			//优先修改时间标记
			_last_emit_pos = _cur_pos;

			uint32_t thisMin = _s_info->minuteToTime(_cur_pos);

			WTSLogger::info("Minute Bar {}.{:04d} Closed by data", _date, thisMin);
			_engine->on_minute_end(_date, thisMin);
		}
			
		if (_engine)
		{
			_engine->on_tick(curTick->code(), curTick);
			_engine->set_date_time(_date, curMin, curSec, rawMin);
			_engine->set_trading_date(curTick->tradingdate());
		}

		_cur_pos = minutes;
	}
	else
	{
		//如果分钟数还是一致的, 则直接触发行情和时间即可
		if (_engine)
		{
			_engine->on_tick(curTick->code(), curTick);
			_engine->set_date_time(_date, curMin, curSec, rawMin);
		}
	}

	uint32_t sec = curSec / 1000;
	uint32_t msec = curSec % 1000;
	uint32_t left_ticks = (60 - sec) * 1000 - msec;
	_next_check_time = TimeUtils::getLocalTimeNow() + left_ticks;
}

void WtUftRtTicker::run()
{
	if (_thrd)
		return;

	// F5: 会话 ID 配错导致 _s_info 为空时拒绝启动线程 (原直接 _s_info->id() 解引用空指针 SIGSEGV), 打错误日志并允许 Runner 正常响应停机
	if (_engine == NULL || _s_info == NULL)
	{
		WTSLogger::error("WtUftRtTicker cannot start: session info (_s_info) is null, check env.product.session in basefiles sessions");
		return;
	}

	_stopped.store(false, std::memory_order_release);

	_engine->on_init();

	uint32_t curTDate = _engine->get_basedata_mgr()->calcTradingDate(_s_info->id(), _engine->get_date(), _engine->get_min_time(), true);
	_engine->set_trading_date(curTDate);

	_engine->on_session_begin();

	uint32_t offTime = _s_info->offsetTime(_engine->get_min_time(), true);
	(void)offTime;

	_thrd.reset(new StdThread([this](){
		// F5: 可唤醒睡眠 —— stop() 通过 _sleep_cv.notify_all() 立即唤醒本线程, 不再死等 10s/10ms 到期
		auto interruptibleSleep = [this](std::chrono::milliseconds dur) {
			std::unique_lock<std::mutex> lk(_sleep_mtx);
			_sleep_cv.wait_for(lk, dur, [this] { return _stopped.load(std::memory_order_acquire); });
		};

		while (!_stopped.load(std::memory_order_acquire))
		{
			if (_time != UINT_MAX && _s_info->isInTradingTime(_time / 100000, true))
			{
				interruptibleSleep(std::chrono::milliseconds(10));
				if (_stopped.load(std::memory_order_acquire))
					break;
				uint64_t now = TimeUtils::getLocalTimeNow();

				if (now >= _next_check_time && _last_emit_pos < _cur_pos)
				{
					StdUniqueLock lock(_mtx);
					_last_emit_pos = _cur_pos;

					uint32_t thisMin = _s_info->minuteToTime(_cur_pos);
					_time = thisMin;

					if (thisMin == 0)
					{
						uint32_t lastDate = _date;
						_date = TimeUtils::getNextDate(_date);
						_time = 0;
						WTSLogger::info("Data automatically changed at time 00:00: {} -> {}", lastDate, _date);
					}

					WTSLogger::info("Minute bar {}.{:04d} closed automatically", _date, thisMin);
					_engine->on_minute_end(_date, thisMin);

					uint32_t offMin = _s_info->offsetTime(thisMin, true);
					if (offMin >= _s_info->getCloseTime(true))
					{
						_engine->on_session_end();
					}

					if (_engine)
						_engine->set_date_time(_date, thisMin, 0);
				}
			}
			else
			{
				// 不在交易时间: 原 sleep_for(10s) 在 stop 时最长阻塞停机 10s, 改条件变量可即时唤醒
				interruptibleSleep(std::chrono::milliseconds(10000));
			}
		}
	}));
}

void WtUftRtTicker::stop()
{
	_stopped.store(true, std::memory_order_release);
	_sleep_cv.notify_all();
	if (_thrd)
	{
		if (_thrd->joinable())
			_thrd->join();
		_thrd.reset();
	}
}
