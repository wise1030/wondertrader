// 2026-12-12 regression for ToxicitySignal per-contract adverse detection;
// 2026-12-15 updated to the post-fill MID-MARKOUT model (markout_sec default 1.0s):
//   * each fill resolves ONCE against the post-fill mid after markout_sec elapses;
//   * unresolved records are skipped (never streak breakers) when counting newest-first;
//   * adverse = post-fill mid moved against the fill (buy: mid < fillPx; sell: mid > fillPx);
//   * one-way market prints executed AT mid are NOT cross-compared against each other.
#include "../Signals/RiskSignals.h"
#include <iostream>
#include <cstdlib>

using namespace wt_option;

#define ASSERT_TRUE(x) do { if (!(x)) { std::cerr << "FAIL: " #x << std::endl; std::exit(1); } } while (0)
static int g_case = 0;
#define CASE(n) do { g_case = (n); std::cout << "[case " << n << "]" << std::endl; } while (0)
#define ASSERT_EQ(a,b) do { auto _a=(a); auto _b=(b); if (!(_a==_b)) { \
    std::cerr << "FAIL (case " << g_case << "): " #a " = " << _a << " != " << _b << std::endl; std::exit(1); } } while (0)

static void sample(ToxicitySignal& tox, const char* code, double mid, double t) {
    tox.setSignalTime(t);
    tox.onMarket(code, mid, t);
}

int main()
{
    std::cout << "========================================" << std::endl;
    std::cout << "WtOptionCore ToxicitySignal regressions" << std::endl;
    std::cout << "========================================" << std::endl;

    // --- 1. a single fill inside markout_sec resolves nothing ---------------
    {
        CASE(1);
        ToxicitySignal tox;
        tox.init(nullptr);              // defaults: 3 adverse / 6 panic / widen 2.0 / markout 1s
        tox.setSignalTime(1000.0);
        tox.onFill("C1", true, 1, 100.0);
        sample(tox, "C1", 98.0, 1000.5);   // age 0.5s < 1.0s markout window
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 1.0);
        ASSERT_TRUE(tox.getActionByCode("C1") == RiskAction::None);
    }

    // --- 2. mid-driven resolution without needing another fill --------------
    {
        CASE(2);
        ToxicitySignal tox;
        tox.init(nullptr);
        tox.setSignalTime(1000.0);
        tox.onFill("C1", true, 1, 100.0);
        sample(tox, "C1", 98.0, 1001.0);   // resolves #1 adverse -> count 1
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 1.0);

        tox.setSignalTime(1001.1);
        tox.onFill("C1", true, 1, 98.0);
        sample(tox, "C1", 96.0, 1002.0);   // resolves #2 adverse -> count 2
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 1.0);   // 2 < 3

        tox.setSignalTime(1002.1);
        tox.onFill("C1", true, 1, 96.0);
        sample(tox, "C1", 94.0, 1003.2);   // resolves #3 adverse (age 1.1s >= 1s) -> count 3
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 2.0);   // widened
        ASSERT_TRUE(tox.getActionByCode("C1") == RiskAction::Widen);
    }

    // --- 3. a favourable mid breaks the streak ------------------------------
    {
        CASE(3);
        ToxicitySignal tox;
        tox.init(nullptr);
        tox.setSignalTime(1000.0);
        tox.onFill("C1", true, 1, 100.0);
        sample(tox, "C1", 98.0, 1001.0);   // #1 adverse

        tox.setSignalTime(1001.1);
        tox.onFill("C1", true, 1, 98.0);   // #2 buy @98
        sample(tox, "C1", 99.0, 1002.1);   // #2: mid 99 > 98 -> NOT adverse
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 1.0);
    }

    // --- 4. sell side: mid rising above sell price is adverse ---------------
    {
        CASE(4);
        ToxicitySignal tox;
        tox.init(nullptr);
        tox.setSignalTime(1000.0);
        for (int i = 0; i < 3; ++i) {
            tox.setSignalTime(1000.0 + 2.0 * i);
            tox.onFill("C1", false, 1, 100.0);
            sample(tox, "C1", 102.0 + 2.0 * i, 1001.0 + 2.0 * i);
        }
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 2.0);
    }

    // --- 5. panic escalation at 6 adverse fills (mid-driven) ----------------
    {
        CASE(5);
        ToxicitySignal tox;
        tox.init(nullptr);
        for (int i = 0; i < 5; ++i) {
            tox.setSignalTime(1000.0 + 2.0 * i);
            tox.onFill("C1", true, 1, 100.0 - i);
            sample(tox, "C1", 99.0 - i, 1001.0 + 2.0 * i);
        }
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 2.0);
        ASSERT_TRUE(tox.getAction() != RiskAction::Panic);   // 5 < 6

        tox.setSignalTime(1010.0);
        tox.onFill("C1", true, 1, 94.0);
        sample(tox, "C1", 93.0, 1011.0);   // 6 resolved adverse
        ASSERT_TRUE(tox.getAction() == RiskAction::Panic);
    }

    // --- 6. per-contract isolation ------------------------------------------
    {
        CASE(6);
        ToxicitySignal tox;
        tox.init(nullptr);
        for (int i = 0; i < 3; ++i) {
            tox.setSignalTime(1000.0 + 2.0 * i);
            tox.onFill("C1", true, 1, 100.0 - i);
            sample(tox, "C1", 99.0 - i, 1001.0 + 2.0 * i);
        }
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 2.0);
        ASSERT_EQ(tox.getWidenFactorByCode("C2"), 1.0);   // untouched code
    }

    // --- 7. reset clears the latch ------------------------------------------
    {
        CASE(7);
        ToxicitySignal tox;
        tox.init(nullptr);
        for (int i = 0; i < 3; ++i) {
            tox.setSignalTime(1000.0 + 2.0 * i);
            tox.onFill("C1", true, 1, 100.0 - i);
            sample(tox, "C1", 99.0 - i, 1001.0 + 2.0 * i);
        }
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 2.0);
        tox.reset();
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 1.0);
    }

    // --- 8. 2026-12-14 night regression: buying INTO a rising market is NOT
    //     adverse even when subsequent trade prints are higher ---------------
    {
        CASE(8);
        ToxicitySignal tox;
        tox.init(nullptr);
        tox.setSignalTime(1000.0);
        // Two buys @100 while mid=100; market then rises to 106.
        tox.onFill("C1", true, 1, 100.0);
        tox.onFill("C1", true, 1, 100.0);
        sample(tox, "C1", 106.0, 1001.0);
        // Mid (106) > buy price (100) -> favourable for buys -> count 0.
        // (Under next-fill-price logic, 100 -> 106 would have been flagged adverse.)
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 1.0);
        ASSERT_TRUE(tox.getActionByCode("C1") == RiskAction::None);
    }

    // --- 9. batch-end resolution + missing mid resolves non-adverse ----------
    {
        CASE(9);
        ToxicitySignal tox;
        tox.init(nullptr);
        tox.setSignalTime(1000.0);
        tox.onFill("C1", false, 1, 100.0);   // no mid sample ever arrives
        tox.setSignalTime(1001.0);
        tox.onBatchEnd();                    // inside window: still pending
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 1.0);
        tox.setSignalTime(1061.0);           // past 60s window -> non-adverse
        tox.onBatchEnd();
        ASSERT_EQ(tox.getWidenFactorByCode("C1"), 1.0);
    }

    std::cout << "  PASS" << std::endl;
    std::cout << "\nALL TESTS PASSED" << std::endl;
    return 0;
}
