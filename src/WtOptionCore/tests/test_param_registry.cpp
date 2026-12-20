/*!
 * \file test_param_registry.cpp
 * \brief T8.5 (remediation) ParamRegistry hardening tests:
 *  1. Strict per-expiry key parse — garbage suffixes ("202607x"), 9-digit
 *     overflow, negative suffixes ("-5" wraps in std::stoul) and invalid
 *     months (202613) are ALL rejected, never silently matched.
 *  2. applyParamRange mutates only matching entries and reports misses.
 *  3. addEntry grows the registry; entries() stays read-only.
 */
#include "config/ParamRegistry.h"

#include <iostream>
#include <cstdlib>

using namespace wt_option;

#define ASSERT_TRUE(x) do { if (!(x)) { \
    std::cerr << "FAIL: " #x " at line " << __LINE__ << std::endl; std::exit(1); } } while (0)

static ParamRegistry::ParamDesc globalDesc(const char* base) {
    ParamRegistry::ParamDesc d;
    d.base = base;
    d.min = 0; d.max = 10;
    d.perExpiry = false;
    return d;
}

static ParamRegistry::ParamDesc expiryDesc(const char* base) {
    ParamRegistry::ParamDesc d;
    d.base = base;
    d.min = 0; d.max = 10;
    d.perExpiry = true;
    return d;
}

int main() {
    std::cout << "=== ParamRegistry strict expiry parse (T8.5) ===" << std::endl;
    ParamRegistry reg;
    reg.addEntry(globalDesc("wgt_vegaflow"));
    reg.addEntry(expiryDesc("targ_delta"));

    uint32_t exp = 0;
    // valid per-expiry key
    ASSERT_TRUE(reg.find("targ_delta:202607", exp) != nullptr);
    ASSERT_TRUE(exp == 202607);

    // garbage suffix must NOT silently truncate ("202607x" -> 202607)
    ASSERT_TRUE(reg.find("targ_delta:202607x", exp) == nullptr);

    // 8 digits (YYYYMM is exactly 6) must be rejected
    ASSERT_TRUE(reg.find("targ_delta:20260715", exp) == nullptr);

    // negative suffix: std::stoul("-5") WRAPS to a huge unsigned — must reject
    ASSERT_TRUE(reg.find("targ_delta:-5", exp) == nullptr);

    // month 13 is not a valid YYYYMM
    ASSERT_TRUE(reg.find("targ_delta:202613", exp) == nullptr);

    // empty suffix
    ASSERT_TRUE(reg.find("targ_delta:", exp) == nullptr);

    // global key matches the non-perExpiry entry
    ASSERT_TRUE(reg.find("wgt_vegaflow", exp) != nullptr);
    ASSERT_TRUE(exp == 0);

    // per-expiry key against a global-only base must not match
    ASSERT_TRUE(reg.find("wgt_vegaflow:202607", exp) == nullptr);

    std::cout << "  PASS" << std::endl;

    std::cout << "=== applyParamRange (T8.5 scoped mutation) ===" << std::endl;
    reg.addEntry(globalDesc("sticky_base"));
    ASSERT_TRUE(reg.applyParamRange("sticky_base", 0.1, 0.9));
    ASSERT_TRUE(reg.applyParamRange("sticky_base", -1.0, -1.0));   // second match also applies
    ASSERT_TRUE(!reg.applyParamRange("no_such_param", 0, 1));

    // entries() is a const view now — only addEntry can grow it.
    ASSERT_TRUE(reg.entries().size() == 3);
    ASSERT_TRUE(reg.find("sticky_base", exp) != nullptr);
    std::cout << "  PASS" << std::endl;

    std::cout << "All ParamRegistry tests passed\n";
    return 0;
}
