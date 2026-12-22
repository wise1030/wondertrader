#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

namespace esunny_quote
{
	constexpr char DIRECT_BUY = 'B';
	constexpr char DIRECT_SELL = 'S';
	constexpr int64_t NO_REFERENCE = -1;

	struct QuoteLeg
	{
		char		direct = 0;
		int			direction = 0;
		int			offset = 0;
		double		price = 0.0;
		double		quantity = 0.0;
		std::string	userTag;
	};

	struct QuotePair
	{
		int64_t		reference = NO_REFERENCE;
		uint32_t	clientReqId = 0;
		std::string	entrustId;
		std::string	code;
		std::string	exchange;
		std::string	rfqId;		// P4.1: RFQ 回应发送的 EnquiryNo（用于回声一致性核验，普通连续报价为空）
		QuoteLeg	buy;
		QuoteLeg	sell;
	};

	enum class OfferStatus
	{
		Live,
		Filled,
		Failed,
		Canceled
	};

	enum class OfferEventSource
	{
		Snapshot,
		Realtime
	};

	struct QuotePairSnapshot
	{
		QuotePair	definition;
		uint64_t	orderId = 0;
		bool		hasOrderId = false;
		bool		insertAccepted = false;
		bool		terminal = false;
		bool		cancelRequested = false;
		bool		awaitingOrderId = false;
		bool		cancelInFlight = false;
		uint64_t	sentCancelAttempts = 0;
		double		buyMatchQty = 0.0;
		double		sellMatchQty = 0.0;
		bool		buyNormalTerminal = false;
		bool		sellNormalTerminal = false;
		OfferStatus	buyStatus = OfferStatus::Live;
		OfferStatus	sellStatus = OfferStatus::Live;
	};

	enum class QuoteEventKind
	{
		Unknown,
		Normal,
		InsertAccepted,
		InsertRejected,
		CancelAccepted,
		CancelRejected,
		Terminal
	};

	struct QuoteEvent
	{
		QuoteEventKind	kind = QuoteEventKind::Unknown;
		int64_t			reference = NO_REFERENCE;
		uint64_t		orderId = 0;
		bool			pushTerminal = false;
		bool			pushUpdate = false;
		bool			reportCancelReject = false;
		bool			cancelRejectAlreadyTerminal = false;
		bool			abnormalTerminal = false;
	};

	enum class CancelBeginKind
	{
		NotFound,
		Terminal,
		AwaitingOrderId,
		AlreadyPending,
		Ready
	};

	struct CancelRequest
	{
		CancelBeginKind	kind = CancelBeginKind::NotFound;
		int64_t			reference = NO_REFERENCE;
		uint64_t		orderId = 0;
		uint64_t		token = 0;
		uint64_t		attempt = 0;
		uint32_t		clientReqId = 0;
	};

	bool requiresEqualQuoteQuantity(const std::string& exchange);
	bool validateQuoteQuantityU16(double qty);
	bool validateQuotePrices(double bid, double ask);
	bool validateQuoteQuantities(const std::string& exchange, double bidQty, double askQty);

	// Broker-private native quote state. It deliberately knows nothing about
	// WTSEntrust or the framework UserTag format; tags are opaque copied strings.
	class State
	{
	public:
		bool registerQuote(const QuotePair& pair);
		void unregisterQuote(int64_t reference);

		QuoteEvent onInsertAck(int64_t reference, uint32_t clientReqId,
			uint64_t orderId, uint32_t errorCode);
		QuoteEvent onOffer(int64_t reference, uint64_t orderId, uint32_t errorCode,
			OfferStatus status, double buyMatchQty, double sellMatchQty,
			OfferEventSource source = OfferEventSource::Realtime);
		QuoteEvent onDeleteAck(int64_t reference, uint64_t orderId,
			uint32_t clientReqId, uint32_t errorCode);
		QuoteEvent onOrderNotification(int64_t reference, char direct, uint64_t orderId,
			uint32_t errorCode, OfferStatus status, double matchQty = 0.0);

		CancelRequest beginCancel(const std::string& entrustId, uint32_t clientReqId,
			bool forceNewAttempt = false);
		bool finishCancel(uint64_t token, bool sent);

		bool consumeInsertReject(int64_t reference, char direct);
		bool snapshot(int64_t reference, QuotePairSnapshot& out) const;
		bool snapshotByEntrustId(const std::string& entrustId, QuotePairSnapshot& out) const;
		bool resolveLeg(int64_t reference, char direct, uint64_t orderId,
			QuotePair& pair, QuoteLeg& leg) const;
		bool isCancelInFlight(int64_t reference) const;

	private:
		struct PairState
		{
			QuotePair	definition;
			uint64_t	orderId = 0;
			bool		hasOrderId = false;
			bool		insertAccepted = false;
			bool		terminal = false;
			bool		terminalPushed = false;
			bool		cancelRequested = false;
			bool		awaitingOrderId = false;
			bool		cancelInFlight = false;
			uint64_t	nextCancelToken = 0;
			uint64_t	activeCancelToken = 0;
			uint32_t	activeCancelClientReqId = 0;
			uint64_t	sentCancelAttempts = 0;
			double		buyMatchQty = 0.0;
			double		sellMatchQty = 0.0;
			bool		buyNormalTerminal = false;
			bool		sellNormalTerminal = false;
			OfferStatus	buyStatus = OfferStatus::Live;
			OfferStatus	sellStatus = OfferStatus::Live;
			bool		buyRejectNotified = false;
			bool		sellRejectNotified = false;
			bool		hasRealtimeNotify = false;
			OfferStatus	lastNotifyBuyStatus = OfferStatus::Live;
			OfferStatus	lastNotifySellStatus = OfferStatus::Live;
			uint32_t	lastNotifyErrCode = 0;
			double		lastNotifyBuyMatch = 0.0;
			double		lastNotifySellMatch = 0.0;
			bool		lastNotifyBuyTerminal = false;
			bool		lastNotifySellTerminal = false;
		};

		PairState* findPair(int64_t reference, uint64_t orderId = 0,
			uint32_t insertClientReqId = 0, uint32_t cancelClientReqId = 0);
		const PairState* findPair(int64_t reference, uint64_t orderId = 0,
			uint32_t insertClientReqId = 0, uint32_t cancelClientReqId = 0) const;
		static bool isTerminal(OfferStatus status);
		static void clearCancel(PairState& pair);
		void cacheOrderId(PairState& pair, uint64_t orderId);
		QuoteEvent makeRealtimeEvent(PairState& pair, OfferStatus status,
			uint32_t errorCode, char direct);
		QuoteEvent rejectCancel(PairState& pair);

		mutable std::mutex _mutex;
		std::unordered_map<int64_t, PairState> _byReference;
		std::unordered_map<std::string, int64_t> _byEntrustId;
		std::unordered_map<uint32_t, int64_t> _byInsertClientReqId;
		std::unordered_map<uint32_t, int64_t> _byCancelClientReqId;
		std::unordered_map<uint64_t, int64_t> _byQuoteOrderId;
		std::unordered_map<uint64_t, std::pair<int64_t, char>> _childOrderLegs;
	};
}
