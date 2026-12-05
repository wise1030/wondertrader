/*!
 * \file WtOptionCoreVersion.h
 * \brief ABI version stamp (P2/§2.8, framework-alignment-upgrade-plan-20261204).
 *
 * WT_OPTIONCORE_ABI_HASH is a configure-time hash of the public headers,
 * compiled into both the .so and the test binaries (PUBLIC compile
 * definition).  The .so exports it via wt_optioncore_abi_hash(); a test
 * binary built against DIFFERENT headers than the .so it links detects the
 * mismatch at startup (WtOptionCoreAbiCheck.h) with a clear "rebuild tests"
 * error instead of a cryptic ABI abort (the AGENTS.md stale-test-binary
 * 假阴性/假阳性 trap).
 */
#pragma once

#ifndef WT_OPTIONCORE_ABI_HASH
#define WT_OPTIONCORE_ABI_HASH "unknown"
#endif

extern "C" const char* wt_optioncore_abi_hash();

namespace wt_option {

/// The ABI hash compiled into THIS binary (test or library).
inline const char* abiHashCompiled() { return WT_OPTIONCORE_ABI_HASH; }

} // namespace wt_option
