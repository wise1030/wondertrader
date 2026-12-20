/*!
 * \file ScannerConfigLoader.h
 * \brief Component-owned scanner config parser (Phase C).
 *
 * Extracted verbatim from HftOptionStrategy::setupScanners, with two fixes:
 *  - GARCH private knobs (garch_omega/alpha/beta, warmup_returns, annualization_factor) are
 *    only read for GarchScanner; on other scanner types they are reported
 *    via ParseDiagnostics instead of silently polluting every scanner.
 *  - Unknown keys are surfaced via ParseDiagnostics.
 */
#pragma once

#include "IScanModule.h"
#include "config/ConfigDiagnostics.h"
#include "WTSVariant.hpp"

namespace wt_option {

ScannerConfig parseScannerConfig(WTSVariant* sCfg, ParseDiagnostics& diag);

} // namespace wt_option
