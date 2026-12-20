#include "../EsunnyOrderTracker.h"

#include <cassert>
#include <iostream>

namespace
{
void test_cancel_success_then_late_81004_not_insert_fail()
{
	EsunnyOrderTracker t;
	// ACCEPT -> QUEUE -> cancel accepted -> exchange DELETE(ErrCode=0)
	assert(t.onRtnOrder(1001, '1', 0).pushOrder);
	assert(t.onRtnOrder(1001, '2', 0).pushOrder);
	auto d0 = t.onRtnOrder(1001, 'B', 0);
	assert(!d0.notifyInsertFail);
	assert(!d0.reportCancelReject);
	assert(d0.pushOrder);

	// Duplicate/late exchange pushes for retry cancels: B/81004 twice.
	// Must NOT report insert failure, must not re-push terminal, should report cancel reject once.
	auto d1 = t.onRtnOrder(1001, 'B', 81004);
	assert(!d1.notifyInsertFail);
	assert(d1.reportCancelReject);
	assert(!d1.pushOrder);

	auto d2 = t.onRtnOrder(1001, 'B', 81004);
	assert(!d2.notifyInsertFail);
	assert(!d2.reportCancelReject);
	assert(!d2.pushOrder);
	std::cout << "  PASS test_cancel_success_then_late_81004_not_insert_fail" << std::endl;
}

void test_live_then_fail_still_notifies_insert_fail()
{
	EsunnyOrderTracker t;
	// ACCEPT (1) then exchange FAIL (8) with 85002 at session resume.
	assert(t.onRtnOrder(2001, '1', 0).pushOrder);
	auto d = t.onRtnOrder(2001, '8', 85002);
	assert(d.notifyInsertFail);
	assert(!d.reportCancelReject);
	assert(d.pushOrder);

	// Duplicate FAIL must not notify twice.
	auto d2 = t.onRtnOrder(2001, '8', 85002);
	assert(!d2.notifyInsertFail);
	assert(!d2.pushOrder);
	std::cout << "  PASS test_live_then_fail_still_notifies_insert_fail" << std::endl;
}

void test_rsp_insert_reject_suppresses_later_rtn_fail()
{
	EsunnyOrderTracker t;
	// OnRspOrderInsert ErrCode=20018 arrives first.
	assert(t.onInsertReject(3001));
	assert(!t.onInsertReject(3001));	// duplicate rsp suppressed

	// Subsequent OnRtnOrder FAIL(8) for same OrderId must not re-notify insert failure.
	auto d = t.onRtnOrder(3001, '8', 20018);
	assert(!d.notifyInsertFail);
	assert(!d.reportCancelReject);
	assert(d.pushOrder);	// terminal WOS_Canceled + isError still pushed once
	std::cout << "  PASS test_rsp_insert_reject_suppresses_later_rtn_fail" << std::endl;
}

void test_live_cancel_reject_keeps_order_push()
{
	EsunnyOrderTracker t;
	auto d = t.onRtnOrder(4001, '2', 85002);	// cancel rejected while still QUEUE
	assert(!d.notifyInsertFail);
	assert(d.reportCancelReject);
	assert(d.pushOrder);
	std::cout << "  PASS test_live_cancel_reject_keeps_order_push" << std::endl;
}

void test_fill_then_81004_routes_to_cancel_reject()
{
	EsunnyOrderTracker t;
	assert(t.onRtnOrder(5001, '7', 0).pushOrder);
	auto d = t.onRtnOrder(5001, '7', 81004);
	assert(!d.notifyInsertFail);
	assert(d.reportCancelReject);
	assert(!d.pushOrder);
	std::cout << "  PASS test_fill_then_81004_routes_to_cancel_reject" << std::endl;
}

void test_bounded_fifo_eviction()
{
	EsunnyOrderTracker t;
	for (int64_t i = 1; i <= (int64_t)EsunnyOrderTracker::CAPACITY + 10; ++i)
		t.onInsertReject(i);
	assert(t.size() == EsunnyOrderTracker::CAPACITY);
	// Oldest evicted -> can notify again without unbounded growth; newest still deduped.
	assert(t.onInsertReject(1));
	assert(!t.onInsertReject((int64_t)EsunnyOrderTracker::CAPACITY + 10));
	std::cout << "  PASS test_bounded_fifo_eviction" << std::endl;
}
}

int main()
{
	std::cout << "EsunnyOrderTracker tests:" << std::endl;
	test_cancel_success_then_late_81004_not_insert_fail();
	test_live_then_fail_still_notifies_insert_fail();
	test_rsp_insert_reject_suppresses_later_rtn_fail();
	test_live_cancel_reject_keeps_order_push();
	test_fill_then_81004_routes_to_cancel_reject();
	test_bounded_fifo_eviction();
	std::cout << "All EsunnyOrderTracker tests passed" << std::endl;
	return 0;
}
