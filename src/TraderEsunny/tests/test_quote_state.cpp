#include "../EsunnyQuoteState.h"

#include <cstdlib>
#include <iostream>
#include <string>

#define CHECK(expr) do { if (!(expr)) { \
	std::cerr << "CHECK failed at " << __FILE__ << ':' << __LINE__ << ": " #expr << std::endl; \
	std::exit(1); } } while (false)

using namespace esunny_quote;

static QuotePair makePair(int64_t reference, uint32_t clientReqId = 10)
{
	QuotePair pair;
	pair.reference = reference;
	pair.clientReqId = clientReqId;
	pair.entrustId = "opaque-entrust-" + std::to_string(reference);
	pair.code = "ao2701";
	pair.exchange = "SHFE";
	pair.buy.direct = DIRECT_BUY;
	pair.buy.direction = 1;
	pair.buy.offset = 1;
	pair.buy.price = 100.5;
	pair.buy.quantity = 2;
	pair.buy.userTag = "otp/not-a-number/bid";
	pair.sell.direct = DIRECT_SELL;
	pair.sell.direction = 2;
	pair.sell.offset = 1;
	pair.sell.price = 101.5;
	pair.sell.quantity = 2;
	pair.sell.userTag = "wtp:opaque:ask";
	return pair;
}

static void testQuantityRules()
{
	CHECK(validateQuoteQuantities("CZCE", 3, 3));
	CHECK(validateQuoteQuantities("SHFE", 3, 3));
	CHECK(!validateQuoteQuantities("CZCE", 3, 2));
	CHECK(!validateQuoteQuantities("SHFE", 3, 2));
	CHECK(validateQuoteQuantities("DCE", 3, 2));
	CHECK(validateQuoteQuantities("CFFEX", 3, 2));
	CHECK(!validateQuoteQuantities("DCE", 0, 2));
	CHECK(!validateQuoteQuantities("CZCE", 3, 0));
}

static void testInt64ReferenceAndOpaqueLegs()
{
	State state;
	const int64_t reference = 5000000000LL; // Deliberately above UINT32_MAX.
	CHECK(state.registerQuote(makePair(reference, 88)));

	QuotePair pair;
	QuoteLeg leg;
	CHECK(state.resolveLeg(reference, DIRECT_BUY, 0, pair, leg));
	CHECK(pair.entrustId == "opaque-entrust-5000000000");
	CHECK(leg.userTag == "otp/not-a-number/bid");
	CHECK(state.resolveLeg(reference, DIRECT_SELL, 0, pair, leg));
	CHECK(leg.userTag == "wtp:opaque:ask");

	// -1 remains a signed no-reference marker and can use ClientReqId for the ack.
	auto ack = state.onInsertAck(NO_REFERENCE, 88, 7000000001ULL, 0);
	CHECK(ack.kind == QuoteEventKind::InsertAccepted);
	CHECK(ack.reference == reference);
	CHECK(state.resolveLeg(NO_REFERENCE, DIRECT_BUY, 7000000001ULL, pair, leg));
	CHECK(leg.userTag == "otp/not-a-number/bid");
	CHECK(!state.resolveLeg(NO_REFERENCE, DIRECT_SELL, 0, pair, leg));

	QuotePairSnapshot snap;
	CHECK(state.snapshot(reference, snap));
	CHECK(snap.hasOrderId && snap.orderId == 7000000001ULL);
}

static void testAwaitingRetryAndCancelReject()
{
	State state;
	const int64_t reference = 101;
	CHECK(state.registerQuote(makePair(reference, 11)));

	auto waiting = state.beginCancel("opaque-entrust-101", 900);
	CHECK(waiting.kind == CancelBeginKind::AwaitingOrderId);
	CHECK(waiting.attempt == 0);
	QuotePairSnapshot snap;
	CHECK(state.snapshot(reference, snap));
	CHECK(snap.awaitingOrderId && snap.cancelRequested);
	CHECK(!snap.cancelInFlight && snap.sentCancelAttempts == 0);

	// ID arrival only caches the ID; it never creates/sends a cancel by itself.
	auto accepted = state.onInsertAck(reference, 11, 777, 0);
	CHECK(accepted.kind == QuoteEventKind::InsertAccepted);
	CHECK(state.snapshot(reference, snap));
	CHECK(snap.awaitingOrderId && !snap.cancelInFlight && snap.sentCancelAttempts == 0);

	auto failedSync = state.beginCancel("opaque-entrust-101", 901);
	CHECK(failedSync.kind == CancelBeginKind::Ready);
	CHECK(failedSync.orderId == 777 && failedSync.attempt == 1);
	CHECK(state.finishCancel(failedSync.token, false));
	CHECK(state.snapshot(reference, snap));
	CHECK(snap.sentCancelAttempts == 0 && !snap.cancelInFlight && snap.cancelRequested);

	auto sent = state.beginCancel("opaque-entrust-101", 902);
	CHECK(sent.kind == CancelBeginKind::Ready && sent.attempt == 1);
	CHECK(state.finishCancel(sent.token, true));
	CHECK(state.snapshot(reference, snap));
	CHECK(snap.sentCancelAttempts == 1 && snap.cancelInFlight);

	auto duplicate = state.beginCancel("opaque-entrust-101", 903);
	CHECK(duplicate.kind == CancelBeginKind::AlreadyPending);
	CHECK(duplicate.attempt == 0);

	// A live Offer carrying an error in cancel context is a cancel reject only.
	auto rejected = state.onOffer(reference, 777, 2001, OfferStatus::Live, 0, 0);
	CHECK(rejected.kind == QuoteEventKind::CancelRejected);
	CHECK(state.snapshot(reference, snap));
	CHECK(!snap.terminal && !snap.cancelInFlight && snap.cancelRequested);
	CHECK(snap.sentCancelAttempts == 1);

	auto retry = state.beginCancel("opaque-entrust-101", 904);
	CHECK(retry.kind == CancelBeginKind::Ready && retry.attempt == 2);
	CHECK(state.finishCancel(retry.token, true));
	CHECK(state.snapshot(reference, snap));
	CHECK(snap.sentCancelAttempts == 2 && snap.cancelInFlight);

	// A watchdog/CancelRejected retry explicitly opens the next attempt even
	// while the stale one is still considered in flight.
	auto forced = state.beginCancel("opaque-entrust-101", 905, true);
	CHECK(forced.kind == CancelBeginKind::Ready && forced.attempt == 3);
	CHECK(state.finishCancel(forced.token, true));
	CHECK(state.snapshot(reference, snap));
	CHECK(snap.sentCancelAttempts == 3 && snap.cancelInFlight);

	// A stale delete response cannot clear the newer in-flight attempt.
	auto stale = state.onDeleteAck(reference, 777, 904, 2002);
	CHECK(stale.kind == QuoteEventKind::Normal);
	CHECK(state.isCancelInFlight(reference));
	auto current = state.onDeleteAck(reference, 777, 905, 2002);
	CHECK(current.kind == QuoteEventKind::CancelRejected);
	CHECK(!state.isCancelInFlight(reference));
}

static void testTerminalBeforeOrderIdAndInsertReject()
{
	State state;
	CHECK(state.registerQuote(makePair(102, 12)));
	auto waiting = state.beginCancel("opaque-entrust-102", 910);
	CHECK(waiting.kind == CancelBeginKind::AwaitingOrderId);
	auto terminal = state.onOffer(102, 888, 0, OfferStatus::Canceled, 0, 0);
	CHECK(terminal.kind == QuoteEventKind::Terminal);
	auto afterTerminal = state.beginCancel("opaque-entrust-102", 911);
	CHECK(afterTerminal.kind == CancelBeginKind::Terminal);
	QuotePairSnapshot snap;
	CHECK(state.snapshot(102, snap));
	CHECK(snap.sentCancelAttempts == 0 && !snap.cancelRequested);

	CHECK(state.registerQuote(makePair(103, 13)));
	auto rejected = state.onInsertAck(103, 13, 0, 3001);
	CHECK(rejected.kind == QuoteEventKind::InsertRejected);
	CHECK(state.consumeInsertReject(103, DIRECT_BUY));
	CHECK(state.consumeInsertReject(103, DIRECT_SELL));
	CHECK(!state.consumeInsertReject(103, DIRECT_BUY));
	CHECK(!state.consumeInsertReject(103, DIRECT_SELL));
	CHECK(state.beginCancel("opaque-entrust-103", 912).kind == CancelBeginKind::Terminal);

	// Normal cancellation is never reclassified as an insert rejection.
	CHECK(state.registerQuote(makePair(104, 14)));
	CHECK(state.onInsertAck(104, 14, 889, 0).kind == QuoteEventKind::InsertAccepted);
	CHECK(state.onOffer(104, 889, 0, OfferStatus::Canceled, 1, 0).kind == QuoteEventKind::Terminal);
	CHECK(!state.consumeInsertReject(104, DIRECT_BUY));
	CHECK(!state.consumeInsertReject(104, DIRECT_SELL));
}

static void testChildOrderAndLateMatchMapping()
{
	State state;
	CHECK(state.registerQuote(makePair(105, 15)));
	CHECK(state.onInsertAck(105, 15, 999, 0).kind == QuoteEventKind::InsertAccepted);
	auto order = state.onOrderNotification(105, DIRECT_BUY, 5001, 0, OfferStatus::Live);
	CHECK(order.kind == QuoteEventKind::Normal);

	QuotePair pair;
	QuoteLeg leg;
	CHECK(state.resolveLeg(NO_REFERENCE, DIRECT_BUY, 5001, pair, leg));
	CHECK(leg.userTag == "otp/not-a-number/bid");
	CHECK(!state.resolveLeg(NO_REFERENCE, DIRECT_SELL, 5001, pair, leg));
	CHECK(state.resolveLeg(105, DIRECT_SELL, 0, pair, leg));
	CHECK(leg.userTag == "wtp:opaque:ask");

	// Offer cumulative quantities are state only; terminal does not erase Match mapping.
	auto offer = state.onOffer(105, 999, 0, OfferStatus::Filled, 2, 2);
	CHECK(offer.kind == QuoteEventKind::Terminal);
	QuotePairSnapshot snap;
	CHECK(state.snapshot(105, snap));
	CHECK(snap.buyMatchQty == 2 && snap.sellMatchQty == 2);
	CHECK(state.resolveLeg(NO_REFERENCE, DIRECT_BUY, 5001, pair, leg));
	CHECK(leg.userTag == "otp/not-a-number/bid");
}

static void testSyncInsertRollback()
{
	State state;
	CHECK(state.registerQuote(makePair(106, 16)));
	state.unregisterQuote(106);
	CHECK(state.onInsertAck(106, 16, 1000, 0).kind == QuoteEventKind::Unknown);
	CHECK(state.beginCancel("opaque-entrust-106", 920).kind == CancelBeginKind::NotFound);
}

int main()
{
	testQuantityRules();
	testInt64ReferenceAndOpaqueLegs();
	testAwaitingRetryAndCancelReject();
	testTerminalBeforeOrderIdAndInsertReject();
	testChildOrderAndLateMatchMapping();
	testSyncInsertRollback();
	std::cout << "All Esunny quote-state tests passed" << std::endl;
	return 0;
}
