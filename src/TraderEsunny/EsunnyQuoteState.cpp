#include "EsunnyQuoteState.h"

#include <algorithm>
#include <cmath>

namespace esunny_quote
{
	bool requiresEqualQuoteQuantity(const std::string& exchange)
	{
		return exchange == "CZCE" || exchange == "SHFE";
	}

	bool validateQuoteQuantities(const std::string& exchange, double bidQty, double askQty)
	{
		if (!(bidQty > 0.0) || !(askQty > 0.0))
			return false;
		if (!requiresEqualQuoteQuantity(exchange))
			return true;

		const double scale = std::max(1.0, std::max(std::fabs(bidQty), std::fabs(askQty)));
		return std::fabs(bidQty - askQty) <= 1e-8 * scale;
	}

	bool State::registerQuote(const QuotePair& pair)
	{
		if (pair.reference < 0 || pair.entrustId.empty()
			|| pair.buy.direct != DIRECT_BUY || pair.sell.direct != DIRECT_SELL)
			return false;

		std::lock_guard<std::mutex> lock(_mutex);
		if (_byReference.find(pair.reference) != _byReference.end()
			|| _byEntrustId.find(pair.entrustId) != _byEntrustId.end())
			return false;
		if (pair.clientReqId != 0
			&& _byInsertClientReqId.find(pair.clientReqId) != _byInsertClientReqId.end())
			return false;

		PairState state;
		state.definition = pair;
		_byReference.emplace(pair.reference, std::move(state));
		_byEntrustId[pair.entrustId] = pair.reference;
		if (pair.clientReqId != 0)
			_byInsertClientReqId[pair.clientReqId] = pair.reference;
		return true;
	}

	void State::unregisterQuote(int64_t reference)
	{
		std::lock_guard<std::mutex> lock(_mutex);
		auto it = _byReference.find(reference);
		if (it == _byReference.end())
			return;

		const PairState& pair = it->second;
		_byEntrustId.erase(pair.definition.entrustId);
		_byInsertClientReqId.erase(pair.definition.clientReqId);
		if (pair.hasOrderId)
			_byQuoteOrderId.erase(pair.orderId);
		for (auto req = _byCancelClientReqId.begin(); req != _byCancelClientReqId.end();)
		{
			if (req->second == reference)
				req = _byCancelClientReqId.erase(req);
			else
				++req;
		}
		for (auto child = _childOrderLegs.begin(); child != _childOrderLegs.end();)
		{
			if (child->second.first == reference)
				child = _childOrderLegs.erase(child);
			else
				++child;
		}
		_byReference.erase(it);
	}

	State::PairState* State::findPair(int64_t reference, uint64_t orderId,
		uint32_t insertClientReqId, uint32_t cancelClientReqId)
	{
		if (reference >= 0)
		{
			auto it = _byReference.find(reference);
			if (it != _byReference.end())
				return &it->second;
		}
		if (orderId != 0)
		{
			auto it = _byQuoteOrderId.find(orderId);
			if (it != _byQuoteOrderId.end())
			{
				auto pair = _byReference.find(it->second);
				if (pair != _byReference.end())
					return &pair->second;
			}
			auto child = _childOrderLegs.find(orderId);
			if (child != _childOrderLegs.end())
			{
				auto pair = _byReference.find(child->second.first);
				if (pair != _byReference.end())
					return &pair->second;
			}
		}
		if (insertClientReqId != 0)
		{
			auto it = _byInsertClientReqId.find(insertClientReqId);
			if (it != _byInsertClientReqId.end())
			{
				auto pair = _byReference.find(it->second);
				if (pair != _byReference.end())
					return &pair->second;
			}
		}
		if (cancelClientReqId != 0)
		{
			auto it = _byCancelClientReqId.find(cancelClientReqId);
			if (it != _byCancelClientReqId.end())
			{
				auto pair = _byReference.find(it->second);
				if (pair != _byReference.end())
					return &pair->second;
			}
		}
		return nullptr;
	}

	const State::PairState* State::findPair(int64_t reference, uint64_t orderId,
		uint32_t insertClientReqId, uint32_t cancelClientReqId) const
	{
		return const_cast<State*>(this)->findPair(reference, orderId,
			insertClientReqId, cancelClientReqId);
	}

	bool State::isTerminal(OfferStatus status)
	{
		return status == OfferStatus::Filled || status == OfferStatus::Failed
			|| status == OfferStatus::Canceled;
	}

	void State::clearCancel(PairState& pair)
	{
		pair.cancelRequested = false;
		pair.awaitingOrderId = false;
		pair.cancelInFlight = false;
		pair.activeCancelToken = 0;
		pair.activeCancelClientReqId = 0;
	}

	void State::cacheOrderId(PairState& pair, uint64_t orderId)
	{
		if (orderId == 0)
			return;
		pair.orderId = orderId;
		pair.hasOrderId = true;
		auto it = _byQuoteOrderId.find(orderId);
		if (it == _byQuoteOrderId.end())
			_byQuoteOrderId[orderId] = pair.definition.reference;
	}

	QuoteEvent State::finishTerminal(PairState& pair, OfferStatus status)
	{
		const bool wasCancelling = pair.cancelInFlight;
		pair.terminal = true;
		clearCancel(pair);
		if (status == OfferStatus::Failed && !wasCancelling)
			return { QuoteEventKind::InsertRejected, pair.definition.reference, pair.orderId };

		pair.buyNormalTerminal = true;
		pair.sellNormalTerminal = true;
		return { QuoteEventKind::Terminal, pair.definition.reference, pair.orderId };
	}

	QuoteEvent State::rejectCancel(PairState& pair)
	{
		// Keep cancelRequested: a later external retry is a new physical attempt.
		pair.awaitingOrderId = false;
		pair.cancelInFlight = false;
		pair.activeCancelToken = 0;
		pair.activeCancelClientReqId = 0;
		return { QuoteEventKind::CancelRejected, pair.definition.reference, pair.orderId };
	}

	QuoteEvent State::onInsertAck(int64_t reference, uint32_t clientReqId,
		uint64_t orderId, uint32_t errorCode)
	{
		std::lock_guard<std::mutex> lock(_mutex);
		PairState* pair = findPair(reference, 0, clientReqId, 0);
		if (pair == nullptr)
			return { QuoteEventKind::Unknown, reference, orderId };

		cacheOrderId(*pair, orderId);
		if (pair->terminal)
			return { QuoteEventKind::Terminal, pair->definition.reference, pair->orderId };
		if (errorCode != 0)
		{
			pair->terminal = true;
			clearCancel(*pair);
			return { QuoteEventKind::InsertRejected, pair->definition.reference, pair->orderId };
		}

		pair->insertAccepted = true;
		// AwaitingOrderId is intentionally left unchanged. Only an explicit later
		// beginCancel call may dispatch the delayed cancel on the caller thread.
		return { QuoteEventKind::InsertAccepted, pair->definition.reference, pair->orderId };
	}

	QuoteEvent State::onOffer(int64_t reference, uint64_t orderId, uint32_t errorCode,
		OfferStatus status, double buyMatchQty, double sellMatchQty)
	{
		std::lock_guard<std::mutex> lock(_mutex);
		PairState* pair = findPair(reference, orderId, 0, 0);
		if (pair == nullptr)
			return { QuoteEventKind::Unknown, reference, orderId };

		cacheOrderId(*pair, orderId);
		pair->buyMatchQty = buyMatchQty;
		pair->sellMatchQty = sellMatchQty;
		if (pair->terminal)
			return { QuoteEventKind::Terminal, pair->definition.reference, pair->orderId };
		if (isTerminal(status))
			return finishTerminal(*pair, status);

		if (errorCode != 0)
		{
			if (pair->cancelInFlight)
				return rejectCancel(*pair);

			pair->terminal = true;
			clearCancel(*pair);
			return { QuoteEventKind::InsertRejected, pair->definition.reference, pair->orderId };
		}

		pair->insertAccepted = true;
		return { QuoteEventKind::Normal, pair->definition.reference, pair->orderId };
	}

	QuoteEvent State::onDeleteAck(int64_t reference, uint64_t orderId,
		uint32_t clientReqId, uint32_t errorCode)
	{
		std::lock_guard<std::mutex> lock(_mutex);
		PairState* pair = findPair(reference, orderId, 0, clientReqId);
		if (pair == nullptr)
			return { QuoteEventKind::Unknown, reference, orderId };
		if (pair->terminal)
			return { QuoteEventKind::Terminal, pair->definition.reference, pair->orderId };

		if (clientReqId != 0 && pair->activeCancelClientReqId != 0
			&& clientReqId != pair->activeCancelClientReqId)
			return { QuoteEventKind::Normal, pair->definition.reference, pair->orderId };

		if (errorCode != 0)
		{
			if (pair->cancelRequested)
				return rejectCancel(*pair);
			return { QuoteEventKind::Normal, pair->definition.reference, pair->orderId };
		}
		if (pair->cancelInFlight)
			return { QuoteEventKind::CancelAccepted, pair->definition.reference, pair->orderId };
		return { QuoteEventKind::Normal, pair->definition.reference, pair->orderId };
	}

	QuoteEvent State::onOrderNotification(int64_t reference, char direct, uint64_t orderId,
		uint32_t errorCode, OfferStatus status)
	{
		std::lock_guard<std::mutex> lock(_mutex);
		PairState* pair = findPair(reference, orderId, 0, 0);
		if (pair == nullptr)
			return { QuoteEventKind::Unknown, reference, orderId };
		if (direct != DIRECT_BUY && direct != DIRECT_SELL)
			return { QuoteEventKind::Normal, pair->definition.reference, pair->orderId };

		if (orderId != 0)
			_childOrderLegs[orderId] = { pair->definition.reference, direct };
		if (isTerminal(status))
		{
			if (status == OfferStatus::Failed && !pair->cancelInFlight)
			{
				pair->terminal = true;
				clearCancel(*pair);
				return { QuoteEventKind::InsertRejected, pair->definition.reference, pair->orderId };
			}

			bool& normalTerminal = direct == DIRECT_BUY
				? pair->buyNormalTerminal : pair->sellNormalTerminal;
			normalTerminal = true;
			if (pair->buyNormalTerminal && pair->sellNormalTerminal)
			{
				pair->terminal = true;
				clearCancel(*pair);
			}
			return { QuoteEventKind::Terminal, pair->definition.reference, pair->orderId };
		}

		if (errorCode != 0)
		{
			if (pair->cancelInFlight)
				return rejectCancel(*pair);
			pair->terminal = true;
			clearCancel(*pair);
			return { QuoteEventKind::InsertRejected, pair->definition.reference, pair->orderId };
		}

		pair->insertAccepted = true;
		return { QuoteEventKind::Normal, pair->definition.reference, pair->orderId };
	}

	CancelRequest State::beginCancel(const std::string& entrustId, uint32_t clientReqId,
		bool forceNewAttempt)
	{
		std::lock_guard<std::mutex> lock(_mutex);
		auto entrust = _byEntrustId.find(entrustId);
		if (entrust == _byEntrustId.end())
			return {};
		PairState& pair = _byReference.at(entrust->second);

		CancelRequest request;
		request.reference = pair.definition.reference;
		request.orderId = pair.orderId;
		request.clientReqId = clientReqId;
		if (pair.terminal)
		{
			request.kind = CancelBeginKind::Terminal;
			return request;
		}
		// Same in-flight attempt is de-duplicated. A watchdog/CancelRejected
		// retry opens a NEW attempt; the old ClientReqId becomes stale below.
		if (pair.cancelInFlight && !forceNewAttempt)
		{
			request.kind = CancelBeginKind::AlreadyPending;
			return request;
		}

		pair.cancelRequested = true;
		if (!pair.hasOrderId || pair.orderId == 0)
		{
			pair.awaitingOrderId = true;
			pair.cancelInFlight = false;
			pair.activeCancelToken = 0;
			pair.activeCancelClientReqId = 0;
			request.kind = CancelBeginKind::AwaitingOrderId;
			return request;
		}

		pair.awaitingOrderId = false;
		pair.cancelInFlight = true;
		pair.activeCancelToken = ++pair.nextCancelToken;
		pair.activeCancelClientReqId = clientReqId;
		if (clientReqId != 0)
			_byCancelClientReqId[clientReqId] = pair.definition.reference;
		request.kind = CancelBeginKind::Ready;
		request.token = pair.activeCancelToken;
		request.attempt = pair.sentCancelAttempts + 1;
		return request;
	}

	bool State::finishCancel(uint64_t token, bool sent)
	{
		if (token == 0)
			return false;
		std::lock_guard<std::mutex> lock(_mutex);
		for (auto& item : _byReference)
		{
			PairState& pair = item.second;
			if (pair.activeCancelToken != token)
				continue;
			if (sent)
			{
				++pair.sentCancelAttempts;
				// Remain in-flight until Offer/DeleteAck reports the outcome.
			}
			else
			{
				// A synchronous API failure is not a physical cancel attempt.
				pair.cancelInFlight = false;
				pair.activeCancelToken = 0;
				pair.activeCancelClientReqId = 0;
			}
			return true;
		}
		return false;
	}

	bool State::consumeInsertReject(int64_t reference, char direct)
	{
		std::lock_guard<std::mutex> lock(_mutex);
		auto it = _byReference.find(reference);
		if (it == _byReference.end() || (direct != DIRECT_BUY && direct != DIRECT_SELL))
			return false;
		PairState& pair = it->second;
		pair.terminal = true;
		clearCancel(pair);

		bool& normalTerminal = direct == DIRECT_BUY
			? pair.buyNormalTerminal : pair.sellNormalTerminal;
		bool& rejectNotified = direct == DIRECT_BUY
			? pair.buyRejectNotified : pair.sellRejectNotified;
		if (normalTerminal || rejectNotified)
			return false;
		rejectNotified = true;
		return true;
	}

	bool State::snapshot(int64_t reference, QuotePairSnapshot& out) const
	{
		std::lock_guard<std::mutex> lock(_mutex);
		auto it = _byReference.find(reference);
		if (it == _byReference.end())
			return false;
		const PairState& pair = it->second;
		out.definition = pair.definition;
		out.orderId = pair.orderId;
		out.hasOrderId = pair.hasOrderId;
		out.insertAccepted = pair.insertAccepted;
		out.terminal = pair.terminal;
		out.cancelRequested = pair.cancelRequested;
		out.awaitingOrderId = pair.awaitingOrderId;
		out.cancelInFlight = pair.cancelInFlight;
		out.sentCancelAttempts = pair.sentCancelAttempts;
		out.buyMatchQty = pair.buyMatchQty;
		out.sellMatchQty = pair.sellMatchQty;
		out.buyNormalTerminal = pair.buyNormalTerminal;
		out.sellNormalTerminal = pair.sellNormalTerminal;
		return true;
	}

	bool State::snapshotByEntrustId(const std::string& entrustId, QuotePairSnapshot& out) const
	{
		int64_t reference = NO_REFERENCE;
		{
			std::lock_guard<std::mutex> lock(_mutex);
			auto it = _byEntrustId.find(entrustId);
			if (it == _byEntrustId.end())
				return false;
			reference = it->second;
		}
		return snapshot(reference, out);
	}

	bool State::resolveLeg(int64_t reference, char direct, uint64_t orderId,
		QuotePair& pair, QuoteLeg& leg) const
	{
		if (direct != DIRECT_BUY && direct != DIRECT_SELL)
			return false;
		std::lock_guard<std::mutex> lock(_mutex);

		const PairState* found = nullptr;
		if (reference >= 0)
		{
			auto it = _byReference.find(reference);
			if (it != _byReference.end())
				found = &it->second;
		}
		if (found == nullptr && orderId != 0)
		{
			auto child = _childOrderLegs.find(orderId);
			if (child != _childOrderLegs.end() && child->second.second == direct)
			{
				auto it = _byReference.find(child->second.first);
				if (it != _byReference.end())
					found = &it->second;
			}
		}
		if (found == nullptr && orderId != 0)
		{
			auto quote = _byQuoteOrderId.find(orderId);
			if (quote != _byQuoteOrderId.end())
			{
				auto it = _byReference.find(quote->second);
				if (it != _byReference.end())
					found = &it->second;
			}
		}
		if (found == nullptr)
			return false;

		if (orderId != 0)
		{
			auto child = _childOrderLegs.find(orderId);
			if (child != _childOrderLegs.end()
				&& (child->second.first != found->definition.reference
					|| child->second.second != direct))
				return false; // Conflicting identifiers must not be guessed.
		}

		pair = found->definition;
		leg = direct == DIRECT_BUY ? found->definition.buy : found->definition.sell;
		return true;
	}

	bool State::isCancelInFlight(int64_t reference) const
	{
		std::lock_guard<std::mutex> lock(_mutex);
		auto it = _byReference.find(reference);
		return it != _byReference.end() && it->second.cancelInFlight;
	}
}
