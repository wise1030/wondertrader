/*!
 * \file test_order_journal.cpp
 * \brief P0-3: OrderJournal write/read round-trip + reconcile view.
 */
#include "trading/OrderJournal.h"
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

    // --- T5.4: per-event flush — events are durable WITHOUT close() --------
    {
        const std::string dir2 = "/tmp/test_order_journal_flush";
        std::system(("rm -rf " + dir2).c_str());
        OrderJournal jf;
        ASSERT_TRUE(jf.open(dir2, 20261206));
        jf.issued(201, "SHFE.cu2701.C.92000", true, 1, 151.0, 2000.0);
        jf.fill(201, 1, 151.0, 2001.0);
        jf.done(201, false, 0, 2002.0);
        // Deliberately NOT closed — per-event flush means an external reader
        // sees every event already. (Pre-T5.4, up to 32 events could sit in
        // the stream buffer and be lost on a crash.)
        {
            FILE* f = std::fopen((dir2 + "/ORDERS_20261206.jsonl").c_str(), "rb");
            ASSERT_TRUE(f != nullptr);
            char buf[512] = {0};
            size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
            std::fclose(f);
            const std::string content(buf, n);
            ASSERT_TRUE(content.find("\"ev\":\"issued\"") != std::string::npos);
            ASSERT_TRUE(content.find("\"ev\":\"fill\"") != std::string::npos);
            ASSERT_TRUE(content.find("\"ev\":\"done\"") != std::string::npos);
            ASSERT_TRUE(content.back() == '\n');   // no torn tail
        }
        jf.close();
        auto rc3 = OrderJournal::loadReconcile(dir2 + "/ORDERS_20261206.jsonl");
        ASSERT_TRUE(rc3.trustworthy());
        ASSERT_TRUE(rc3.tornTail == false && rc3.badLines == 0);
        ASSERT_TRUE(rc3.live.empty() && rc3.allIssued.size() == 1);
    }

    // --- T5.4: torn tail + bad lines -> journal not trusted ----------------
    {
        const std::string tornPath = dir + "/ORDERS_19990102.jsonl";
        {
            FILE* f = std::fopen(tornPath.c_str(), "wb");
            ASSERT_TRUE(f != nullptr);
            std::fputs("{\"ev\":\"issued\",\"id\":301,\"code\":\"X\",\"buy\":true,"
                       "\"qty\":1,\"px\":1.0,\"ts\":1.0}\n", f);
            std::fputs("garbage line not json\n", f);
            std::fputs("{\"ev\":\"issued\",\"id\":302,\"code\":\"X\",\"buy\":true,"  // torn, no \n
                       "\"qty\":1,\"px\":1.0,\"ts\":2", f);
            std::fclose(f);
        }
        auto rcT = OrderJournal::loadReconcile(tornPath);
        ASSERT_TRUE(rcT.tornTail == true);
        ASSERT_TRUE(rcT.badLines == 2);   // garbage line + torn tail line both unparseable
        ASSERT_TRUE(rcT.trustworthy() == false);
        ASSERT_TRUE(rcT.live.size() == 1 && rcT.live.count(301) == 1);   // torn event NOT counted
        ASSERT_TRUE(rcT.allIssued.size() == 1);
        std::remove(tornPath.c_str());
    }

    // --- T5.4: write failures counted when the journal never opened --------
    {
        OrderJournal jClosed;
        jClosed.issued(401, "X", true, 1, 1.0, 1.0);
        jClosed.fill(401, 1, 1.0, 2.0);
        ASSERT_TRUE(jClosed.writeFailures() == 2);
        ASSERT_TRUE(jClosed.isOpen() == false);
    }

    std::cout << "  PASS" << std::endl;
    return 0;
}
