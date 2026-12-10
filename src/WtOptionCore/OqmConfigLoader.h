/*!
 * \file OqmConfigLoader.h
 * \brief Component-owned OQM config parser (Step 4: extracted verbatim from
 *        HftOptionStrategy::init with zero behavior change).
 */
#pragma once

#include "OptionQuoteManager.h"
#include "ConfigDiagnostics.h"
#include "WTSVariant.hpp"

namespace wt_option {

/// Parse one OQM block (orderManager.option or orderManager.future).
/// Futures defaults differ intentionally (2026-12-10 safe defaults):
/// buy_sell + enable_quote_api=false; options default paired + true.
OptionQuoteManager::Config parseOqmConfig(WTSVariant* node, bool isFuture,
                                          ParseDiagnostics& diag);

} // namespace wt_option
