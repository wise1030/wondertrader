/*!
 * \file test_ctg_purge.cpp
 * \brief Unit tests for ControllableTradingGrid purge mode (2026-12-10 C-fix)
 *
 * Background (12-10 close residuals): market-data stale suspended the whole
 * refresh/drain loop — cancel decisions never ran, cu2702.P.94000 B/S stayed
 * live through session end.  Purge mode reuses the disabled-branch mechanism
 * (desired cleared -> check_markets stages UT_CANCEL only -> drain sends
 * cancels) so order maintenance survives quote-generation suspension.
 *
 * Tests:
 * 1. purge flag lifecycle: enter -> active, idempotent re-enter, exit,
 *    idempotent re-exit
 * 2. null-grid safety: enter/exit/refresh with no grid must not crash
 * 3. check_markets semantics behind purge: desired cleared + current present
 *    -> UT_CANCEL (the pure-function layer the purge branch relies on);
 *    desired cleared + current empty -> UT_NONE (no spurious staging)
 * 4. disabled-branch equivalence: purge and disabled produce the same
 *    staging decision surface (both clear desired; verified via
 *    check_markets on an emptied market)
 */

#include "optioncoretypes.h"
#include "trading/ControllableTradingGrid.h"
#include "core/check_markets.h"
#include <iostream>
#include <cstdlib>

using namespace wt_option;

// Standard assert disappears in Release/NDEBUG builds — explicit macros.
#define ASSERT_TRUE(x) do { \
    if (!(x)) { \
        std::cerr << "FAIL: " #x << std::endl; \
        std::exit(1); \
    } \
} while (0)

// ============================================================================
// Test 1: purge flag lifecycle (idempotent enter/exit)
// ============================================================================
static void test_purge_lifecycle() {
    std::cout << "=== test_purge_lifecycle ===" << std::endl;

    auto ctx = std::make_shared<OptionTraderContext>();
    ControllableTradingGrid grid(nullptr, ctx);   // null grid: lifecycle only

    ASSERT_TRUE(!grid.purgeModeActive());

    grid.enterPurgeMode("test");
    ASSERT_TRUE(grid.purgeModeActive());

    // Idempotent re-enter (second log suppressed, state unchanged)
    grid.enterPurgeMode("test-again");
    ASSERT_TRUE(grid.purgeModeActive());

    grid.exitPurgeMode();
    ASSERT_TRUE(!grid.purgeModeActive());

    // Idempotent re-exit
    grid.exitPurgeMode();
    ASSERT_TRUE(!grid.purgeModeActive());

    std::cout << "  PASS" << std::endl;
}

// ============================================================================
// Test 2: null-grid safety — enter/exit/refresh with no grid
// ============================================================================
static void test_purge_null_grid() {
    std::cout << "=== test_purge_null_grid ===" << std::endl;

    auto ctx = std::make_shared<OptionTraderContext>();
    ControllableTradingGrid grid(nullptr, ctx);

    grid.enterPurgeMode("null-grid");
    grid.refresh();          // must early-return, not crash
    grid.exitPurgeMode();
    grid.refresh();

    std::cout << "  PASS" << std::endl;
}

// ============================================================================
// Test 3: check_markets semantics behind purge
// ============================================================================
static void test_purge_check_markets() {
    std::cout << "=== test_purge_check_markets ===" << std::endl;

    // The purge branch empties desired; check_markets must then stage a
    // CANCEL for every side the broker still shows (the 12-10 residual
    // scenario), and NOTHING when the book is already flat (no spurious
    // staging — purge runs every batch while stale).
    {
        MultiMarket desired, current;
        current.setBid(1878.0, 1);
        current.setAsk(1934.0, 1);
        ASSERT_TRUE(check_markets(desired, current) == UT_CANCEL);
    }
    {
        MultiMarket desired, current;
        ASSERT_TRUE(check_markets(desired, current) == UT_NONE);
    }
    // Partial fill scenario: broker shows one side only
    {
        MultiMarket desired, current;
        current.setAsk(4104.0, 1);
        ASSERT_TRUE(check_markets(desired, current) == UT_CANCEL);
    }
    // Sanity: a non-purged (stale ourMarket refilled) desired must NOT
    // collapse to CANCEL — this is exactly what purge prevents.
    {
        MultiMarket desired, current;
        desired.setBid(1878.0, 1);
        desired.setAsk(1934.0, 1);
        current.setBid(1878.0, 1);
        current.setAsk(1934.0, 1);
        ASSERT_TRUE(check_markets(desired, current) == UT_NONE);
    }

    std::cout << "  PASS" << std::endl;
}

// ============================================================================
// Test 4: purge vs disabled — same staging decision surface
// ============================================================================
static void test_purge_disabled_equivalence() {
    std::cout << "=== test_purge_disabled_equivalence ===" << std::endl;

    // Purge reuses the disabled branch (multiMarket().clear() -> UT_CANCEL).
    // Both states empty desired, so for any current book the staged update
    // type must be identical.
    for (int fill : {0, 1}) {
        MultiMarket desired, current;
        if (fill) { current.setBid(100.0, 2); current.setAsk(101.0, 2); }

        MultiMarket asDisabled = desired;    // disabled branch: cleared
        MultiMarket asPurge = desired;       // purge branch: cleared
        ASSERT_TRUE(check_markets(asDisabled, current) == check_markets(asPurge, current));

        // And it must be CANCEL exactly when the book is non-empty
        ASSERT_TRUE(check_markets(asPurge, current) == (fill ? UT_CANCEL : UT_NONE));
    }

    std::cout << "  PASS" << std::endl;
}

int main() {
    std::cout << "WtOptionCore CTG Purge Mode Unit Tests\n";
    test_purge_lifecycle();
    test_purge_null_grid();
    test_purge_check_markets();
    test_purge_disabled_equivalence();
    std::cout << "All purge tests passed\n";
    return 0;
}
