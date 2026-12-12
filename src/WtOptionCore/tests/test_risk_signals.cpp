// 2026-12-12 regression for ToxicitySignal per-contract adverse detection.
//
// Before the fix this signal could never fire, even though the production
// config ships `enable: true` (dist/WtRunnerOption/config.yaml):
//   * onFill resolved EVERY record in the deque INCLUDING the one it had just
//     pushed — comparing a record against its own price makes both inequality
//     branches false, so `adverse` stayed false and the record was marked
//     resolved immediately;
//   * the counting loop walked newest-first and broke on the first non-adverse
//     record, which was always that same newest record.
// m_consecutiveAdverse was therefore pinned at 0, so getActionByCode /
// getWidenFactorByCode / the Panic escalation were dead code.
//
// N prints can resolve at most N-1 records (the newest has no following print
// yet), so max_adverse_fills (default 3) needs 4 prints and
// panic_adverse_fills (default 6) needs 7.
#include "../Signals/RiskSignals.h"
#include <iostream>
#include <cstdlib>

using namespace wt_option;

#define ASSERT_TRUE(x) do { if (!(x)) { std::cerr << "FAIL: " #x << std::endl; std::exit(1); } } while (0)
#define ASSERT_EQ(a,b) do { auto _a=(a); auto _b=(b); if (!(_a==_b)) { \
    std::cerr << "FAIL: " #a " != " #b << std::endl; std::exit(1); } } while (0)

int main()
{
    std::cout << "========================================" << std::endl;
    std::cout << "WtOptionCore ToxicitySignal regressions" << std::endl;
    std::cout << "========================================" << std::endl;

    // --- 1. self-comparison: a single print must resolve nothing ----------
    {
        ToxicitySignal tox;
        tox.init(nullptr);              // defaults: 3 adverse / 6 panic / widen 2.0
        tox.setSignalTime(1000.0);
        tox.onFill("C1", true, 1, 100.0);
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 1.0);
        ASSERT_TRUE(tox.getActionByCode("C1") == RiskAction::None);
    }

    // --- 2. N-1 rule: 3 falling buys resolve only 2 adverse ----------------
    {
        ToxicitySignal tox;
        tox.init(nullptr);
        tox.setSignalTime(1000.0);
        tox.onFill("C1", true, 1, 100.0);
        tox.onFill("C1", true, 1, 98.0);    // resolves #1 adverse -> count 1
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 1.0);
        tox.onFill("C1", true, 1, 96.0);    // resolves #2 adverse -> count 2
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 1.0);   // 2 < 3
        tox.onFill("C1", true, 1, 94.0);    // resolves #3 adverse -> count 3
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 2.0);   // widened
        ASSERT_TRUE(tox.getActionByCode("C1") == RiskAction::Widen);
    }

    // --- 3. a favourable print breaks the streak ---------------------------
    {
        ToxicitySignal tox;
        tox.init(nullptr);
        tox.setSignalTime(1000.0);
        tox.onFill("C1", true, 1, 100.0);
        tox.onFill("C1", true, 1, 98.0);    // #1 adverse
        tox.onFill("C1", true, 1, 99.0);    // #2: 99 > 98 -> NOT adverse
        // newest is unresolved (skipped); #2 is resolved non-adverse -> break
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 1.0);
    }

    // --- 4. sell side: rising prices are adverse --------------------------
    {
        ToxicitySignal tox;
        tox.init(nullptr);
        tox.setSignalTime(1000.0);
        tox.onFill("C1", false, 1, 100.0);
        tox.onFill("C1", false, 1, 102.0);
        tox.onFill("C1", false, 1, 104.0);
        tox.onFill("C1", false, 1, 106.0);
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 2.0);
    }

    // --- 5. panic escalation needs 7 prints --------------------------------
    {
        ToxicitySignal tox;
        tox.init(nullptr);
        tox.setSignalTime(1000.0);
        for (int i = 0; i < 6; ++i)
            tox.onFill("C1", true, 1, 100.0 - i);   // 5 resolved adverse
        ASSERT_TRUE(tox.getAction() != RiskAction::Panic);
        tox.onFill("C1", true, 1, 94.0);            // 6 resolved adverse
        ASSERT_TRUE(tox.getAction() == RiskAction::Panic);
    }

    // --- 6. per-contract isolation ----------------------------------------
    {
        ToxicitySignal tox;
        tox.init(nullptr);
        tox.setSignalTime(1000.0);
        for (int i = 0; i < 4; ++i)
            tox.onFill("C1", true, 1, 100.0 - i);
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 2.0);
        ASSERT_EQ(tox.getWidenFactorByCode("C2"), 1.0);   // untouched code
    }

    // --- 7. reset clears the latch ----------------------------------------
    {
        ToxicitySignal tox;
        tox.init(nullptr);
        tox.setSignalTime(1000.0);
        for (int i = 0; i < 4; ++i)
            tox.onFill("C1", true, 1, 100.0 - i);
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 2.0);
        tox.reset();
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 1.0);
    }

    std::cout << "  PASS" << std::endl;
    std::cout << "\nALL TESTS PASSED" << std::endl;
    return 0;
}
