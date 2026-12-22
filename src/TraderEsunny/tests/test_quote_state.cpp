#include "../EsunnyQuoteState.h"

#include <cstdlib>
#include <iostream>
#include <limits>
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
	// DCE/GFEX also require equal leg quantities (DstarTradeApiError 10040060).
	CHECK(validateQuoteQuantities("DCE", 3, 3));
	CHECK(validateQuoteQuantities("GFEX", 5, 5));
	CHECK(!validateQuoteQuantities("DCE", 3, 2));
	CHECK(!validateQuoteQuantities("GFEX", 3, 2));
	// CFFEX/INE allow unequal leg quantities.
	CHECK(validateQuoteQuantities("CFFEX", 3, 2));
	CHECK(validateQuoteQuantities("INE", 3, 2));
	CHECK(!validateQuoteQuantities("DCE", 0, 2));
	CHECK(!validateQuoteQuantities("CZCE", 3, 0));
}

static void testU16AndPriceValidation()
{
	CHECK(validateQuoteQuantityU16(1));
	CHECK(validateQuoteQuantityU16(65535));
	CHECK(!validateQuoteQuantityU16(0));
	CHECK(!validateQuoteQuantityU16(-1));
	CHECK(!validateQuoteQuantityU16(0.5));
	CHECK(!validateQuoteQuantityU16(1.5));
	CHECK(!validateQuoteQuantityU16(65535.5));
	CHECK(!validateQuoteQuantityU16(65536));
	CHECK(!validateQuoteQuantityU16(std::numeric_limits<double>::quiet_NaN()));
	CHECK(!validateQuoteQuantityU16(std::numeric_limits<double>::infinity()));
	CHECK(!validateQuoteQuantities("CFFEX", 65536, 1));
	CHECK(!validateQuoteQuantities("DCE", 1, 65536));

	CHECK(validateQuotePrices(100.0, 100.5));
	CHECK(!validateQuotePrices(100.0, 100.0));
	CHECK(!validateQuotePrices(101.0, 100.0));
	CHECK(!validateQuotePrices(0.0, 100.0));
	CHECK(!validateQuotePrices(-1.0, 100.0));
	CHECK(!validateQuotePrices(100.0, 0.0));
	CHECK(!validateQuotePrices(std::numeric_limits<double>::quiet_NaN(), 100.0));
	CHECK(!validateQuotePrices(100.0, std::numeric_limits<double>::infinity()));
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

static void testSnapshotHistoricalErrCodeNotReported()
{
	State state;
	QuotePairSnapshot snap;

	// Historical ErrCode on a live snapshot must not emit insert/cancel rejects.
	CHECK(state.registerQuote(makePair(201, 21)));
	auto liveSnap = state.onOffer(201, 8801, 20018, OfferStatus::Live, 1, 0, OfferEventSource::Snapshot);
	CHECK(liveSnap.kind == QuoteEventKind::Normal);
	CHECK(!liveSnap.reportCancelReject && !liveSnap.pushTerminal && !liveSnap.pushUpdate);
	CHECK(state.snapshot(201, snap));
	CHECK(snap.hasOrderId && snap.orderId == 8801);
	CHECK(snap.buyMatchQty == 1 && snap.sellMatchQty == 0);
	CHECK(!snap.terminal && !snap.insertAccepted);

	// Historical ErrCode while a cancel is in flight must not clear or reject it.
	auto cancel = state.beginCancel("opaque-entrust-201", 930);
	CHECK(cancel.kind == CancelBeginKind::Ready);
	CHECK(state.finishCancel(cancel.token, true));
	auto cancelSnap = state.onOffer(201, 8801, 81004, OfferStatus::Live, 1, 0, OfferEventSource::Snapshot);
	CHECK(!cancelSnap.reportCancelReject && !cancelSnap.pushTerminal);
	CHECK(state.isCancelInFlight(201));

	// Terminal snapshot pushes the unseen terminal once, without CancelRejected.
	auto termSnap = state.onOffer(201, 8801, 81004, OfferStatus::Canceled, 1, 0, OfferEventSource::Snapshot);
	CHECK(termSnap.kind == QuoteEventKind::Terminal);
	CHECK(termSnap.pushTerminal && !termSnap.reportCancelReject && !termSnap.abnormalTerminal);
	CHECK(state.snapshot(201, snap));
	CHECK(snap.terminal && !snap.cancelInFlight && !snap.cancelRequested);
	auto dupTermSnap = state.onOffer(201, 8801, 81004, OfferStatus::Canceled, 1, 0, OfferEventSource::Snapshot);
	CHECK(!dupTermSnap.pushTerminal && !dupTermSnap.reportCancelReject);

	// Historical FAIL snapshot pushes abnormal terminal, never InsertRejected.
	CHECK(state.registerQuote(makePair(202, 22)));
	auto failSnap = state.onOffer(202, 8802, 20018, OfferStatus::Failed, 0, 0, OfferEventSource::Snapshot);
	CHECK(failSnap.kind == QuoteEventKind::Terminal);
	CHECK(failSnap.pushTerminal && failSnap.abnormalTerminal && !failSnap.reportCancelReject);
	CHECK(!state.consumeInsertReject(202, DIRECT_BUY));
	CHECK(!state.consumeInsertReject(202, DIRECT_SELL));
}

static void testUnacceptedFailVsAcceptedFail()
{
	State state;
	QuotePairSnapshot snap;

	// Unaccepted FAIL('8') -> InsertRejected once (no terminal order push).
	CHECK(state.registerQuote(makePair(203, 23)));
	auto unaccepted = state.onOffer(203, 8803, 85002, OfferStatus::Failed, 0, 0);
	CHECK(unaccepted.kind == QuoteEventKind::InsertRejected);
	CHECK(!unaccepted.pushTerminal && !unaccepted.reportCancelReject);
	CHECK(state.snapshot(203, snap) && snap.terminal);
	CHECK(state.consumeInsertReject(203, DIRECT_BUY));
	CHECK(state.consumeInsertReject(203, DIRECT_SELL));
	auto dupUnaccepted = state.onOffer(203, 8803, 85002, OfferStatus::Failed, 0, 0);
	CHECK(dupUnaccepted.kind == QuoteEventKind::Terminal);
	CHECK(!dupUnaccepted.pushTerminal && !dupUnaccepted.reportCancelReject);

	// OnRspOfferInsert reject first, then late OnRtnOffer FAIL: no second reject/push.
	CHECK(state.registerQuote(makePair(204, 24)));
	CHECK(state.onInsertAck(204, 24, 8804, 20018).kind == QuoteEventKind::InsertRejected);
	CHECK(state.consumeInsertReject(204, DIRECT_BUY));
	CHECK(state.consumeInsertReject(204, DIRECT_SELL));
	auto lateFail = state.onOffer(204, 8804, 20018, OfferStatus::Failed, 0, 0);
	CHECK(lateFail.kind == QuoteEventKind::Terminal);
	CHECK(!lateFail.pushTerminal && !lateFail.reportCancelReject);

	// Accepted FAIL('8') -> abnormal terminal once, never InsertRejected.
	CHECK(state.registerQuote(makePair(205, 25)));
	CHECK(state.onInsertAck(205, 25, 8805, 0).kind == QuoteEventKind::InsertAccepted);
	CHECK(state.onOffer(205, 8805, 0, OfferStatus::Live, 0, 0).kind == QuoteEventKind::Normal);
	auto acceptedFail = state.onOffer(205, 8805, 85002, OfferStatus::Failed, 0, 0);
	CHECK(acceptedFail.kind == QuoteEventKind::Terminal);
	CHECK(acceptedFail.pushTerminal && acceptedFail.abnormalTerminal);
	CHECK(!acceptedFail.reportCancelReject);
	CHECK(state.snapshot(205, snap) && snap.terminal && !snap.cancelInFlight);
	CHECK(!state.consumeInsertReject(205, DIRECT_BUY));
	CHECK(!state.consumeInsertReject(205, DIRECT_SELL));
	auto dupAcceptedFail = state.onOffer(205, 8805, 85002, OfferStatus::Failed, 0, 0);
	CHECK(!dupAcceptedFail.pushTerminal && !dupAcceptedFail.pushUpdate);
}

static void testTerminalWithErrCodeDualAction()
{
	State state;
	QuotePairSnapshot snap;

	// Not yet terminal locally: Canceled + 81004 pushes terminal AND reports ALREADY_TERMINAL.
	CHECK(state.registerQuote(makePair(206, 26)));
	state.onInsertAck(206, 26, 8806, 0);
	auto cancel = state.beginCancel("opaque-entrust-206", 931);
	CHECK(state.finishCancel(cancel.token, true));
	auto dual = state.onOffer(206, 8806, 81004, OfferStatus::Canceled, 0, 0);
	CHECK(dual.kind == QuoteEventKind::CancelRejected);
	CHECK(dual.pushTerminal && dual.reportCancelReject && dual.cancelRejectAlreadyTerminal);
	CHECK(!dual.abnormalTerminal);
	CHECK(state.snapshot(206, snap) && snap.terminal && !snap.cancelInFlight);
	auto dupDual = state.onOffer(206, 8806, 81004, OfferStatus::Canceled, 0, 0);
	CHECK(!dupDual.pushTerminal && !dupDual.reportCancelReject);

	// Already canceled with ErrCode=0: a late 81004 reports ALREADY_TERMINAL once,
	// without re-pushing terminal.
	CHECK(state.registerQuote(makePair(207, 27)));
	state.onInsertAck(207, 27, 8807, 0);
	auto filled = state.onOffer(207, 8807, 0, OfferStatus::Filled, 2, 2);
	CHECK(filled.kind == QuoteEventKind::Terminal);
	CHECK(filled.pushTerminal && !filled.reportCancelReject && !filled.abnormalTerminal);
	auto late81004 = state.onOffer(207, 8807, 81004, OfferStatus::Filled, 2, 2);
	CHECK(!late81004.pushTerminal);
	CHECK(late81004.reportCancelReject && late81004.cancelRejectAlreadyTerminal);
	auto dup81004 = state.onOffer(207, 8807, 81004, OfferStatus::Filled, 2, 2);
	CHECK(!dup81004.pushTerminal && !dup81004.reportCancelReject);
}

static void testLiveErrCodeKeepsPairAlive()
{
	State state;
	QuotePairSnapshot snap;

	CHECK(state.registerQuote(makePair(208, 28)));
	state.onInsertAck(208, 28, 8808, 0);
	state.onOffer(208, 8808, 0, OfferStatus::Live, 0, 0);

	auto c1 = state.beginCancel("opaque-entrust-208", 932);
	CHECK(state.finishCancel(c1.token, true));
	auto rejected = state.onOffer(208, 8808, 85002, OfferStatus::Live, 0, 0);
	CHECK(rejected.kind == QuoteEventKind::CancelRejected);
	CHECK(rejected.reportCancelReject && !rejected.cancelRejectAlreadyTerminal);
	CHECK(!rejected.pushTerminal && !rejected.abnormalTerminal);
	CHECK(state.snapshot(208, snap));
	CHECK(!snap.terminal && !snap.cancelInFlight && snap.cancelRequested);

	// Identical duplicate push is deduplicated.
	auto dupRejected = state.onOffer(208, 8808, 85002, OfferStatus::Live, 0, 0);
	CHECK(!dupRejected.reportCancelReject && !dupRejected.pushUpdate);

	// A NEW physical cancel attempt rejected with the same ErrCode must report again.
	auto c2 = state.beginCancel("opaque-entrust-208", 933);
	CHECK(c2.kind == CancelBeginKind::Ready && c2.attempt == 2);
	CHECK(state.finishCancel(c2.token, true));
	auto rejected2 = state.onOffer(208, 8808, 85002, OfferStatus::Live, 0, 0);
	CHECK(rejected2.reportCancelReject && !rejected2.cancelRejectAlreadyTerminal);
	CHECK(!state.snapshot(208, snap) || (!snap.terminal && snap.cancelRequested));

	// Accepted pair without cancelInFlight: Live + ErrCode is still a cancel reject.
	auto acceptedErr = state.onOffer(208, 8808, 20029, OfferStatus::Live, 0, 0);
	CHECK(acceptedErr.kind == QuoteEventKind::CancelRejected);
	CHECK(acceptedErr.reportCancelReject && !acceptedErr.cancelRejectAlreadyTerminal);
	CHECK(state.snapshot(208, snap) && !snap.terminal);

	// Unaccepted and not in any cancel context: Live + ErrCode is InsertRejected.
	CHECK(state.registerQuote(makePair(209, 29)));
	auto insertErr = state.onOffer(209, 8809, 20018, OfferStatus::Live, 0, 0);
	CHECK(insertErr.kind == QuoteEventKind::InsertRejected);
	CHECK(!insertErr.reportCancelReject && !insertErr.pushTerminal);
	CHECK(state.snapshot(209, snap) && snap.terminal);
}

static void testOfferAndChildOrderDedup()
{
	State state;
	QuotePairSnapshot snap;
	CHECK(state.registerQuote(makePair(210, 30)));
	state.onInsertAck(210, 30, 8810, 0);

	auto offer = state.onOffer(210, 8810, 0, OfferStatus::Live, 1, 0);
	CHECK(offer.pushUpdate);
	// Merged OnRtnOffer followed by matching child OnRtnOrder is deduplicated.
	auto childDup = state.onOrderNotification(210, DIRECT_BUY, 8810, 0, OfferStatus::Live, 1);
	CHECK(!childDup.pushUpdate && !childDup.pushTerminal);

	// Buy child fills first: per-leg terminal update, pair stays alive for sell leg.
	auto buyFill = state.onOrderNotification(210, DIRECT_BUY, 5002, 0, OfferStatus::Filled, 2);
	CHECK(buyFill.pushUpdate && !buyFill.pushTerminal);
	CHECK(state.snapshot(210, snap));
	CHECK(snap.buyNormalTerminal && !snap.sellNormalTerminal && !snap.terminal);
	CHECK(snap.buyStatus == OfferStatus::Filled && snap.buyMatchQty == 2);

	// Matching merged Offer (buy=2, sell=0, still Live) is deduplicated.
	auto offerAfterFill = state.onOffer(210, 8810, 0, OfferStatus::Live, 2, 0);
	CHECK(!offerAfterFill.pushUpdate && !offerAfterFill.pushTerminal);

	// Sell child cancels: both legs terminal -> pair terminal pushed once.
	auto sellCancel = state.onOrderNotification(210, DIRECT_SELL, 5003, 0, OfferStatus::Canceled, 0);
	CHECK(sellCancel.pushTerminal && sellCancel.kind == QuoteEventKind::Terminal);
	CHECK(state.snapshot(210, snap) && snap.terminal);
	auto offerAfterCancel = state.onOffer(210, 8810, 0, OfferStatus::Canceled, 2, 0);
	CHECK(!offerAfterCancel.pushTerminal && !offerAfterCancel.pushUpdate);
}

static void testCumulativeMatchMonotonic()
{
	// P4.1 (F7): 子单先到、滞后合并 Offer 成交量较小，累计成交量不得回退
	State state;
	QuotePairSnapshot snap;
	CHECK(state.registerQuote(makePair(215, 35)));
	state.onInsertAck(215, 35, 8820, 0);
	state.onOrderNotification(215, DIRECT_BUY, 8820, 0, OfferStatus::Live, 5);
	CHECK(state.snapshot(215, snap) && snap.buyMatchQty == 5);
	state.onOffer(215, 8820, 0, OfferStatus::Live, 3, 0);   // 迟到较小成交量
	CHECK(state.snapshot(215, snap) && snap.buyMatchQty == 5);
	state.onOffer(215, 8820, 0, OfferStatus::Live, 7, 0);   // 更大成交量正常推进
	CHECK(state.snapshot(215, snap) && snap.buyMatchQty == 7);
}

int main()
{
	testQuantityRules();
	testU16AndPriceValidation();
	testInt64ReferenceAndOpaqueLegs();
	testAwaitingRetryAndCancelReject();
	testTerminalBeforeOrderIdAndInsertReject();
	testChildOrderAndLateMatchMapping();
	testSyncInsertRollback();
	testSnapshotHistoricalErrCodeNotReported();
	testUnacceptedFailVsAcceptedFail();
	testTerminalWithErrCodeDualAction();
	testLiveErrCodeKeepsPairAlive();
	testOfferAndChildOrderDedup();
	testCumulativeMatchMonotonic();
	std::cout << "All Esunny quote-state tests passed" << std::endl;
	return 0;
}
