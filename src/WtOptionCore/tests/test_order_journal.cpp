/*!
 * \file test_order_journal.cpp
 * \brief P0-3: OrderJournal write/read round-trip + reconcile view.
 */
#include "../OrderJournal.h"
#include <cstdio>
#include <iostream>
#include <string>

using namespace wt_option;

#define ASSERT_TRUE(a) do { \
    if (!(a)) { std::cerr << "FAIL: " #a " @line " << __LINE__ << std::endl; std::exit(1); } \
} while (0)

int main()
{
    std::cout << "=== test_order_journal ===" << std::endl;
    const std::string dir = "/tmp/test_order_journal";
    std::string cmd = "rm -rf " + dir;
    ASSERT_TRUE(std::system(cmd.c_str()) == 0);

    // --- write a lifecycle journal ----------------------------------------
    {
        OrderJournal j;
        ASSERT_TRUE(j.open(dir, 20261205));
        ASSERT_TRUE(j.isOpen());
        j.issued(101, "SHFE.cu2701.C.92000", true, 2, 150.5, 1000.0);
        j.issued(102, "SHFE.cu2701.P.92000", false, 1, 200.0, 1001.0);
        j.issued(103, "SHFE.cu2702.C.94000", true, 3, 80.0, 1002.0);
        j.fill(101, 1, 150.5, 1003.0);          // partial fill -> still live
        j.done(102, true, 1, 1004.0);            // canceled -> not live
        j.rejected(103, 1005.0);                 // rejected -> not live
        j.issued(104, "SHFE.cu2701.C.94000", true, 1, 90.0, 1006.0);
        j.done(104, false, 0, 1007.0);           // fully filled -> not live
        j.close();
    }

    // --- reconcile view ----------------------------------------------------
    const std::string path = dir + "/ORDERS_20261205.jsonl";
    auto rc = OrderJournal::loadReconcile(path);

    // live: only 101 (partial fill keeps it working)
    ASSERT_TRUE(rc.live.size() == 1);
    ASSERT_TRUE(rc.live.count(101) == 1);
    ASSERT_TRUE(rc.live[101].code == "SHFE.cu2701.C.92000");
    ASSERT_TRUE(rc.live[101].isBuy == true);
    ASSERT_TRUE(rc.live[101].qty == 2);
    ASSERT_TRUE(rc.live[101].px == 150.5);

    // allIssued: all four (done/rejected stay recognised as OURS)
    ASSERT_TRUE(rc.allIssued.size() == 4);
    ASSERT_TRUE(rc.allIssued.count(102) == 1);   // canceled but ours
    ASSERT_TRUE(rc.allIssued.count(103) == 1);   // rejected but ours
    ASSERT_TRUE(rc.allIssued.count(104) == 1);   // filled but ours

    // loadLive convenience == reconcile.live
    auto live = OrderJournal::loadLive(path);
    ASSERT_TRUE(live.size() == 1 && live.count(101) == 1);

    // --- missing file -> empty view (first run of the day) -----------------
    auto empty = OrderJournal::loadReconcile(dir + "/ORDERS_19990101.jsonl");
    ASSERT_TRUE(empty.live.empty() && empty.allIssued.empty());

    // --- append across "restart": second open continues the same file ------
    {
        OrderJournal j2;
        ASSERT_TRUE(j2.open(dir, 20261205));
        j2.done(101, true, 1, 2000.0);           // the survivor gets canceled
        j2.close();
    }
    auto rc2 = OrderJournal::loadReconcile(path);
    ASSERT_TRUE(rc2.live.empty());               // nothing live now
    ASSERT_TRUE(rc2.allIssued.size() == 4);      // history preserved

    std::cout << "  PASS" << std::endl;
    return 0;
}
