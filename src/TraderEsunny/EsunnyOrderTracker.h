#pragma once

#include <cstddef>
#include <cstdint>
#include <chrono>
#include <deque>
#include <mutex>
#include <unordered_map>

/*
 *	SDK-independent per-order notification tracker for TraderEsunny.
 *
 *	Why this exists (2026-12-21, 12-18 Esunny sim log evidence):
 *	Previously m_orderInfo counted non-terminal pushes and was erased on any
 *	terminal state. That caused two symmetric production bugs:
 *	  1) False insert failure (261/day): OrderState:B ErrCode:0 (canceled)
 *	     erased the entry; the exchange's subsequent duplicate-cancel push
 *	     OrderState:B ErrCode:81004 then looked like a first-seen order with
 *	     ErrCode != 0 and was misreported as onRspEntrust(WEC_ORDERINSERT).
 *	  2) Suppressed insert failure (80/day): OrderState:1/2 incremented the
 *	     entry; the later OrderState:8 (FAIL) ErrCode:85002 was treated as a
 *	     duplicate and onRspEntrust(WEC_ORDERINSERT) was never called.
 *
 *	This tracker separates insert-failure notification from terminal-push
 *	deduplication, and routes non-zero ErrCode on non-FAIL states to the
 *	cancel-reject path instead of the insert-failure path.
 */
class EsunnyOrderTracker
{
public:
	struct Decision
	{
		bool	notifyInsertFail = false;	// caller should fire onRspEntrust(WEC_ORDERINSERT)
		bool	reportCancelReject = false;	// caller should fire onTraderError(WEC_ORDERCANCEL, action)
		bool	pushOrder = false;			// caller should fire onPushOrder
	};

	// DstarApiOrderStateType values (see DstarTradeApiDataType.h):
	// '1' ACCEPT, '2' QUEUE, '6' PARTFILL, '7' FILL, '8' FAIL,
	// 'B' DELETE, 'C' LEFTDELETE, 'D' SYSDELETE.
	static bool isTerminalState(char orderState)
	{
		return orderState == '7' || orderState == '8'
			|| orderState == 'B' || orderState == 'C' || orderState == 'D';
	}

	// OnRspOrderInsert with ErrCode != 0. Returns true if this is the first
	// insert-failure notification for orderId (false suppresses duplicates,
	// including a later OnRtnOrder FAIL for the same OrderId).
	bool onInsertReject(int64_t orderId)
	{
		if (orderId <= 0)
			return true;	// cannot dedup without a valid id; do not drop the error

		std::lock_guard<std::mutex> lock(_mtx);
		Entry& e = touchLocked(orderId);
		if (e.insertFailNotified)
			return false;
		e.insertFailNotified = true;
		return true;
	}

	static uint64_t steadyNowMs()
	{
		return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count());
	}

	Decision onRtnOrder(int64_t orderId, char orderState, uint32_t errCode)
	{
		return onRtnOrderAt(orderId, orderState, errCode, steadyNowMs());
	}

	// nowMs injection point for deterministic tests (production uses steady_clock ms).
	Decision onRtnOrderAt(int64_t orderId, char orderState, uint32_t errCode, uint64_t nowMs)
	{
		std::lock_guard<std::mutex> lock(_mtx);
		Entry& e = touchLocked(orderId);
		Decision d;

		const bool terminal = isTerminalState(orderState);
		const bool failed = (orderState == '8');
		const bool canceled = (orderState == 'B' || orderState == 'C' || orderState == 'D');

		if (failed)
		{
			// Genuine exchange/counter order rejection, even if ACCEPT/QUEUE arrived earlier.
			if (!e.insertFailNotified)
			{
				d.notifyInsertFail = true;
				e.insertFailNotified = true;
			}
		}
		else if (errCode != 0)
		{
			// ITraderApi contract allows repeated cancel-reject notifications (downstream
			// must tolerate them). Debounce only same-burst duplicate pushes within 500ms
			// (dual-channel Rsp/Rtn fan-out of one physical reject); a later physical
			// cancel reject (>=500ms later) is reported again so on_cancel_reject fires.
			if (!e.hasLastCancelReject || nowMs - e.lastCancelRejectMs >= CANCEL_REJECT_DEBOUNCE_MS)
			{
				d.reportCancelReject = true;
				e.hasLastCancelReject = true;
				e.lastCancelRejectMs = nowMs;
			}
		}

		if (!terminal)
		{
			d.pushOrder = true;
		}
		else if (!e.terminalPushed)
		{
			d.pushOrder = true;
			e.terminalPushed = true;
		}
		// Duplicate terminal pushes are suppressed so downstream close-freeze
		// ledgers do not observe spurious repeat-cancel releases.

		return d;
	}

	void clear()
	{
		std::lock_guard<std::mutex> lock(_mtx);
		_entries.clear();
		_fifo.clear();
	}

	size_t size() const
	{
		std::lock_guard<std::mutex> lock(_mtx);
		return _entries.size();
	}

	static constexpr size_t CAPACITY = 65536;
	static constexpr uint64_t CANCEL_REJECT_DEBOUNCE_MS = 500;

private:
	struct Entry
	{
		bool	insertFailNotified = false;
		bool	hasLastCancelReject = false;
		uint64_t lastCancelRejectMs = 0;
		bool	terminalPushed = false;
	};

	Entry& touchLocked(int64_t orderId)
	{
		auto it = _entries.find(orderId);
		if (it != _entries.end())
			return it->second;

		if (_fifo.size() >= CAPACITY)
		{
			_entries.erase(_fifo.front());
			_fifo.pop_front();
		}
		_fifo.push_back(orderId);
		return _entries[orderId];
	}

	mutable std::mutex				_mtx;
	std::unordered_map<int64_t, Entry>	_entries;
	std::deque<int64_t>				_fifo;
};
