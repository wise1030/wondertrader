#pragma once

#include <cstddef>
#include <cstdint>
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

	Decision onRtnOrder(int64_t orderId, char orderState, uint32_t errCode)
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
			// Live-state or B/C/D/7 push with ErrCode != 0 is a cancel/delete reject
			// (e.g. 81004 duplicate cancel after OrderState:B ErrCode:0), never an insert error.
			if (!e.cancelRejectNotified)
			{
				d.reportCancelReject = true;
				e.cancelRejectNotified = true;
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

private:
	struct Entry
	{
		bool	insertFailNotified = false;
		bool	cancelRejectNotified = false;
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
