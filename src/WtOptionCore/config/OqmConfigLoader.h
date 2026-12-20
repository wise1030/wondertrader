/*!
 * \file OqmConfigLoader.h
 * \brief Component-owned OQM config parser (Step 4: extracted verbatim from
 *        HftOptionStrategy::init with zero behavior change).
 */
#pragma once

#include "quote/OptionQuoteManager.h"
#include "ConfigDiagnostics.h"
#include "WTSVariant.hpp"

namespace wt_option {

/// Parse one OQM block (orderManager.option or orderManager.future).
/// quoting_mode is the single runtime authority. With no new or legacy key the
/// safe default is buy_sell for BOTH sides; explicit legacy keys are mapped
/// once for compatibility. enable_quote_api is retained only as a mirror.
OptionQuoteManager::Config parseOqmConfig(WTSVariant* node, bool isFuture,
                                          ParseDiagnostics& diag);

} // namespace wt_option
