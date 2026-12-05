/*!
 * \file WtOptionCoreAbiCheck.h
 * \brief Startup ABI self-check for WtOptionCore test binaries (P2/§2.8).
 *
 * Force-included into every test target (see CMakeLists).  At static-init
 * time it compares the ABI hash compiled into THIS test binary against the
 * hash exported by the linked libWtOptionCore.so.  A mismatch means the test
 * binary is stale relative to the .so (public headers changed, .so rebuilt,
 * tests not) — the AGENTS.md stale-test-binary trap that otherwise surfaces
 * as a cryptic abort or false test results.  Aborts with a clear message.
 */
#pragma once

#include "WtOptionCoreVersion.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>

// Weak reference: test binaries that do NOT link libWtOptionCore (standalone
// component tests like test_hotparam_store) leave this null and skip the
// check; binaries that DO link it resolve the symbol and verify.
extern "C" const char* wt_optioncore_abi_hash() __attribute__((weak));

namespace wt_option {

struct AbiCheck {
    AbiCheck() {
        if (wt_optioncore_abi_hash == nullptr) return;   // .so not linked
        const char* so = wt_optioncore_abi_hash();
        const char* mine = abiHashCompiled();
        if (so && mine && std::strcmp(so, mine) != 0) {
            std::fprintf(stderr,
                "\n*** WtOptionCore ABI MISMATCH ***\n"
                "  test binary compiled with: %s\n"
                "  linked .so exports:        %s\n"
                "  Public headers changed and the .so was rebuilt without\n"
                "  rebuilding the tests.  Do a FULL rebuild (cmake --build)\n"
                "  before running ctest — stale test binaries give false\n"
                "  results (AGENTS.md).\n\n",
                mine, so);
            std::abort();
        }
    }
};

// One static instance per test binary (force-included) — runs at startup.
static const AbiCheck s_abiCheckInstance;

} // namespace wt_option
