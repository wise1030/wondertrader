/*!
 * \file HftOptionStrategy.cpp
 * \brief Option MM Strategy - HFT framework implementation
 *
 * Hot-update params via ShareManager.
 * Full chain: on_tick -> grid.onTick(discovery) -> computeValues -> CTG.refresh -> quote/buy/sell
 */
// Standard headers FIRST
#include <cstring>
#include <cmath>
#include <algorithm>
#include <chrono>
#include <thread>
#include <fstream>
#include <filesystem>
#include <regex>
#include <set>
#include "WTSLogger.h"
#include "fmtlib.h"
#include "TimeUtils.hpp"
#include "WTSVariant.hpp"
#include "WTSDataDef.hpp"
#include "IBaseDataMgr.h"
#include "WTSContractInfo.hpp"
#include "CodeHelper.hpp"

#include "HftOptionStrategy.h"
#include "OptionAsyncEventProcessor.h"
#include "OptionGrid.h"
#include "OptionData.h"
#include "OptionValues.h"
#include "ExpiryData.h"
#include "QuoteRiskHelpers.h"
#include "GarchLiteEstimator.h"
#include "StrikeData.h"
#include "OptionGrid.h"
#include "OptionTradingGrid.h"
#include "OptionQuoteManager.h"
#include "OptionRisk.h"
#include "OptionRiskData.h"
#include "CompositeOptionPricer.h"
#include "OptionPricer2.h"
#include "ControllableTradingGrid.h"
#include "Scanners/IScanModule.h"
#include "Signals/SignalFactory.h"
#include "Signals/AlphaSignals.h"
#include "Signals/RiskSignals.h"
#include "CffexIOStrikeFinder.h"
#include "DceMOStrikeFinder.h"
#include "TradingStateArbiter.h"

#include <rapidjson/document.h>
#include <rapidjson/writer.h>
#include <rapidjson/stringbuffer.h>
#include <fstream>
#include <sstream>
#include "TradingState.h"
#include "CommandBus.h"
#include "DeltaHedgeExecutor.h"
#include "PredictionEvaluator.h"
#include "ConfigValidator.h"
#include "UiSnapshotBuilder.h"

#include <algorithm>
#include <cctype>

namespace wt_option {
// Forward-declared in header, full definition in ControllableTradingGrid.h
}

HftOptionStrategy::HftOptionStrategy(const char* name)
    : HftStrategy(name)
{
}

void HftOptionStrategy::shutdown()
{
    // 2026-11-27: cancel every live order BEFORE tearing anything down.
    // Previously shutdown() never touched the exchange side, so a graceful
    // exit left all working quotes on the book (observed 2026-11-27: quotes
    // from a killed process filled hours later).  Fire-and-forget with a
    // short grace period so the CTP requests actually leave the process —
    // acks are irrelevant at this point.
    if (_ctx) {
        try {
            const OrderIDs ids = _ctx->stra_cancel_all("");
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "shutdown: cancel-all issued for {} live orders", ids.size());
            std::this_thread::sleep_for(std::chrono::milliseconds(800));
        } catch (const std::exception& e) {
            WTSLogger::log_by_cat("om_recovery", LL_ERROR,
                "shutdown: cancel-all failed: {}", e.what());
        }
    }
    // P1 UI bridge must stop BEFORE the AEP worker: the IO heartbeat calls
    // enqueue_control() on _async; after the worker stops that would race.
    if (_uiBridge) { _uiBridge->stop(); _uiBridge.reset(); }
    if (_async) _async->stop();
    // Pure-poll AsyncStress is stopped after the AEP: shutdown drain may run a
    // final on_batch_complete and submit/consume, but no completion callback
    // can enqueue new AEP work. stop() drains and joins the stress thread.
    _asyncStress.stop();
    // 3.6: final attribution flush.  The worker is stopped and joined above,
    // so the registry is single-threaded again; this covers fills recorded
    // after the LAST session-end export (append-only delta rows, no loss).
    if (_attrEnable && _initialized) {
        try {
            exportFillAttribution(_curSessionDate);
        } catch (const std::exception& e) {
            WTSLogger::log_by_cat("om_recovery", LL_ERROR,
                "final exportFillAttribution failed: {}", e.what());
        }
    }
    // Explicit listener deregistration to prevent dangling raw pointers
    if (_grid) {
        if (_risk)  _grid->removeListener(_risk.get());
        if (_otg)   _grid->removeListener(_otg.get());
        if (_compositePricer) _grid->removeListener(_compositePricer.get());
        if (_ctg)   _grid->removeListener(_ctg.get());
    }
}

HftOptionStrategy::~HftOptionStrategy()
{
    shutdown();
}

// ============================================================================
// C6: raw option-code filter (see header for the two accepted conventions)
// ============================================================================
bool HftOptionStrategy::isRawOptionCode(const std::string& rawCode)
{
    static const std::regex optCodeRe(
        "^[A-Za-z]{1,3}\\d{3,4}[-]?(C|P)[-]?\\d+$");
    return std::regex_match(rawCode, optCodeRe);
}

// ============================================================================
// init — read config
// ============================================================================
bool HftOptionStrategy::init(WTSVariant* cfg)
{
    if (!cfg) return false;

    // Typed loader: high-risk drift keys are validated here and their actual
    // effective values are dumped below.  Unknown/legacy keys that look valid
    // but are ignored are reported as warnings.
    _configLoad = wt_option::OptionConfigLoader::load(cfg);
    for (const auto& err : _configLoad.errors)
        WTSLogger::log_by_cat("om_recovery", LL_ERROR, "ConfigLoader: {}", err);
    for (const auto& warn : _configLoad.warnings)
        WTSLogger::log_by_cat("om_recovery", LL_WARN, "ConfigLoader: {}", warn);
    if (!_configLoad.ok) {
        WTSLogger::log_by_cat("om_recovery", LL_ERROR,
            "ConfigLoader: invalid config; strategy init aborted");
        return false;
    }

    const auto& cv = _configLoad.values;
    _underlyingCode = cfg->getCString("underlyingCode");
    _futuresProduct = cfg->has("futuresProduct") ? cfg->getCString("futuresProduct") : "";
    _exchange = cfg->getCString("exchange");
    _underlyingType = cfg->has("underlyingType") ? cfg->getCString("underlyingType") : "future";
    _riskFreeRate = cv.riskFreeRate;
    _maxTPS = cv.maxTPS;
    _minComputeInterval = cv.minComputeInterval;
    _marketStaleTimeoutMs = cv.marketFreshTimeoutMs;
    _positionGuardCfg = cv.positionGuard;

    // Derive option product IDs from exchange + futures product
    if (cfg->has("optionProduct")) {
        _optionPids.push_back(cfg->getCString("optionProduct"));
    } else if (!_futuresProduct.empty()) {
        // Auto-derive based on exchange rules
        if (_exchange == "CFFEX") {
            static const std::map<std::string, std::string> CFFEX_MAP = {
                {"IF","IO"}, {"IC","MO"}, {"IH","HO"}, {"T","T"}
            };
            auto it = CFFEX_MAP.find(_futuresProduct);
            _optionPids.push_back((it != CFFEX_MAP.end()) ? it->second : _futuresProduct);
        } else if (_exchange == "CZCE") {
            // CZCE has separate products for call (C suffix) and put (P suffix)
            _optionPids.push_back(_futuresProduct + "C");
            _optionPids.push_back(_futuresProduct + "P");
        } else {
            // SHFE/INE/DCE: futuresProduct + "_o"
            _optionPids.push_back(_futuresProduct + "_o");
        }
    }
    _optionProduct = _optionPids.empty() ? "" : _optionPids[0];

    std::string optPidsStr;
    for (size_t i = 0; i < _optionPids.size(); i++) {
        if (i > 0) optPidsStr += ",";
        optPidsStr += _optionPids[i];
    }
    WTSLogger::log_by_cat("om_recovery", LL_INFO,
        "HftOptionStrategy config: exchange={} futuresProduct={} optionPids=[{}] underlyingType={} underlyingCode={}",
        _exchange, _futuresProduct, optPidsStr, _underlyingType, _underlyingCode);

    // B2: Risk-free rate curve (optional). If configured, each expiry gets
    // its rate from the curve via linear interpolation; otherwise flat rate.
    if (cfg->has("riskFreeRateCurve")) {
        WTSVariant* curveCfg = cfg->get("riskFreeRateCurve");
        if (curveCfg && curveCfg->isArray()) {
            for (uint32_t i = 0; i < curveCfg->size(); i++) {
                WTSVariant* pt = curveCfg->get(i);
                double days = pt->getDouble("days");
                double rate = pt->getDouble("rate");
                _rateCurve.emplace_back(days, rate);
            }
            // Sort by days (required for interpolation)
            std::sort(_rateCurve.begin(), _rateCurve.end(),
                [](const auto& a, const auto& b) { return a.first < b.first; });
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "Rate curve loaded with {} points", _rateCurve.size());
        }
    }

    // B4: Session-based mid-day stop/resume scheduling
    if (cfg->has("sessionSchedule")) {
        WTSVariant* ssCfg = cfg->get("sessionSchedule");
        _stopLeadSeconds = ssCfg->has("stopLeadSeconds") ? ssCfg->getInt32("stopLeadSeconds") : 30;
        _resumeLagSeconds = ssCfg->has("resumeLagSeconds") ? ssCfg->getInt32("resumeLagSeconds") : 0;
    }

    // Alpha weights from config
    _wgt_vegaflow      = cfg->has("wgt_vegaflow") ? cfg->getDouble("wgt_vegaflow") : 0.0;
    _wgt_frontfut_skew = cfg->has("wgt_frontfut_skew") ? cfg->getDouble("wgt_frontfut_skew") : 0.0;
    _wgt_deltaflow     = cfg->has("wgt_deltaflow") ? cfg->getDouble("wgt_deltaflow") : 0.0;
    _wgt_atmsig        = cfg->has("wgt_atmsig") ? cfg->getDouble("wgt_atmsig") : 0.0;
    _wgt_rollema       = cfg->has("wgt_rollema") ? cfg->getDouble("wgt_rollema") : 0.0;
    _sticky_base       = cfg->has("sticky_base") ? cfg->getDouble("sticky_base") : 0.5;
    _improve_retreat   = cfg->has("improve_retreat_ratio") ? cfg->getDouble("improve_retreat_ratio") : 3.0;
    // GVV blend weight lives under pricer.blackCalc.volCurve (same place the
    // pricer config block reads it); load it here so sync_param seeds from it.
    {
        WTSVariant* pCfg0 = cfg->get("pricer");
        WTSVariant* bc0 = pCfg0 ? pCfg0->get("blackCalc") : nullptr;
        WTSVariant* vc0 = bc0 ? bc0->get("volCurve") : nullptr;
        _volcurveWeight = (vc0 && vc0->has("volcurve_weight"))
            ? vc0->getDouble("volcurve_weight") : 0.0;
    }

    // Read pricer config as nested section (no flat member variables)
    WTSVariant* pracerCfg = cfg->get("pricer");
    if (!pracerCfg) pracerCfg = cfg;  // backward compat: flat config

    // Read OQM configs
    WTSVariant* omCfg = cfg->get("orderManager");
    wt_option::OptionQuoteManager::Config optionOqmCfg;
    wt_option::OptionQuoteManager::Config futureOqmCfg;
    if (omCfg) {
        WTSVariant* optOm = omCfg->get("option");
        if (optOm) {
            optionOqmCfg.max_side_orders = optOm->has("max_side_orders") ? optOm->getUInt32("max_side_orders") : 1;
            optionOqmCfg.max_position = optOm->has("max_position") ? optOm->getUInt32("max_position") : 50;
            optionOqmCfg.time_in_force_ms = optOm->has("time_in_force_ms") ? optOm->getDouble("time_in_force_ms") : 45000;
            optionOqmCfg.enable_quote_api = optOm->has("enable_quote_api") ? optOm->getBoolean("enable_quote_api") : true;
            optionOqmCfg.avoid_trade = optOm->has("avoid_trade") ? optOm->getBoolean("avoid_trade") : false;
            optionOqmCfg.check_potential_position = optOm->has("check_potential_position") ? optOm->getBoolean("check_potential_position") : false;
            optionOqmCfg.leave_outer_orders = optOm->has("leave_outer_orders") ? optOm->getBoolean("leave_outer_orders") : true;
            optionOqmCfg.wait_for_cancels = optOm->has("wait_for_cancels") ? optOm->getBoolean("wait_for_cancels") : false;
            optionOqmCfg.cancel_ack_timeout_ms = optOm->has("cancel_ack_timeout_ms") ? optOm->getDouble("cancel_ack_timeout_ms") : 2000;
            optionOqmCfg.cancel_max_retries = optOm->has("cancel_max_retries") ? optOm->getUInt32("cancel_max_retries") : 3;
            optionOqmCfg.presumed_dead_ttl_sec = optOm->has("presumed_dead_ttl_sec") ? optOm->getDouble("presumed_dead_ttl_sec") : 10.0;
            optionOqmCfg.max_cancels_allowed = optOm->has("max_cancels_allowed") ? optOm->getInt32("max_cancels_allowed") : 0;
            optionOqmCfg.hard_flat_after_n_fills = optOm->has("hard_flat_after_n_fills") ? optOm->getInt32("hard_flat_after_n_fills") : 0;
            // P0 fix (2026-11-24): reject-latch release window (see Config).
            optionOqmCfg.reject_release_sec = optOm->has("reject_release_sec") ? optOm->getDouble("reject_release_sec") : 300.0;
            // A4: exchange quoting style
            {
                std::string qs = optOm->has("quote_style") ? optOm->getCString("quote_style") : "paired";
                optionOqmCfg.quote_style = (qs == "buy_sell")
                    ? wt_option::OptionQuoteManager::Config::QS_BUYSELL
                    : wt_option::OptionQuoteManager::Config::QS_PAIRED;
            }
            // A1: SHFE/INE close-side offset guard
            optionOqmCfg.enable_offset_guard = optOm->has("enable_offset_guard")
                ? optOm->getBoolean("enable_offset_guard") : false;
            // P1-3: keys the schema validates but init() never read — wiring
            // them in so configuration is not silently dropped.
            optionOqmCfg.scale_factor = optOm->has("scale_factor") ? optOm->getDouble("scale_factor") : 1.0;
            optionOqmCfg.min_intra_update_period_ms = optOm->has("min_intra_update_period_ms") ? optOm->getDouble("min_intra_update_period_ms") : 0.0;
            optionOqmCfg.cautious_flipping = optOm->has("cautious_flipping") ? optOm->getBoolean("cautious_flipping") : false;
            optionOqmCfg.cancel_buffer = optOm->has("cancel_buffer") ? optOm->getInt32("cancel_buffer") : 0;
            optionOqmCfg.cancel_soft_max = optOm->has("cancel_soft_max") ? optOm->getInt32("cancel_soft_max") : 0;
            optionOqmCfg.reject_max_new_orders = optOm->has("reject_max_new_orders") ? optOm->getInt32("reject_max_new_orders") : -1;
            optionOqmCfg.hard_flat_after_n_new_orders = optOm->has("hard_flat_after_n_new_orders") ? optOm->getInt32("hard_flat_after_n_new_orders") : 0;
            optionOqmCfg.enable_ioc = optOm->has("enable_ioc") ? optOm->getBoolean("enable_ioc") : false;
            // order_delay_ms is validated but has no OQM consumer yet — carry
            // the value and warn once instead of dropping it silently.
            optionOqmCfg.order_delay_ms = optOm->has("order_delay_ms") ? optOm->getDouble("order_delay_ms") : 0.0;
            if (optionOqmCfg.order_delay_ms > 0) {
                WTSLogger::log_by_cat("om_recovery", LL_WARN,
                    "orderManager.option.order_delay_ms={} set but order delay is not implemented yet — value ignored",
                    optionOqmCfg.order_delay_ms);
                optionOqmCfg.order_delay_ms = 0.0;
            }
        }
        WTSVariant* futOm = omCfg->get("future");
        if (futOm) {
            futureOqmCfg.max_side_orders = futOm->has("max_side_orders") ? futOm->getUInt32("max_side_orders") : 1;
            futureOqmCfg.max_position = futOm->has("max_position") ? futOm->getUInt32("max_position") : 10;
            futureOqmCfg.time_in_force_ms = futOm->has("time_in_force_ms") ? futOm->getDouble("time_in_force_ms") : 45000;
            futureOqmCfg.enable_quote_api = futOm->has("enable_quote_api") ? futOm->getBoolean("enable_quote_api") : true;
            futureOqmCfg.check_potential_position = futOm->has("check_potential_position") ? futOm->getBoolean("check_potential_position") : true;
            futureOqmCfg.avoid_trade = futOm->has("avoid_trade") ? futOm->getBoolean("avoid_trade") : false;
            futureOqmCfg.wait_for_cancels = futOm->has("wait_for_cancels") ? futOm->getBoolean("wait_for_cancels") : false;
            futureOqmCfg.cancel_ack_timeout_ms = futOm->has("cancel_ack_timeout_ms") ? futOm->getDouble("cancel_ack_timeout_ms") : 2000;
            futureOqmCfg.cancel_max_retries = futOm->has("cancel_max_retries") ? futOm->getUInt32("cancel_max_retries") : 3;
            futureOqmCfg.presumed_dead_ttl_sec = futOm->has("presumed_dead_ttl_sec") ? futOm->getDouble("presumed_dead_ttl_sec") : 10.0;
            // P0 fix (2026-11-24): reject-latch release window (see Config).
            futureOqmCfg.reject_release_sec = futOm->has("reject_release_sec") ? futOm->getDouble("reject_release_sec") : 300.0;
            std::string qs = futOm->has("quote_style") ? futOm->getCString("quote_style") : "paired";
            futureOqmCfg.quote_style = (qs == "buy_sell")
                ? wt_option::OptionQuoteManager::Config::QS_BUYSELL
                : wt_option::OptionQuoteManager::Config::QS_PAIRED;
            futureOqmCfg.enable_offset_guard = futOm->has("enable_offset_guard")
                ? futOm->getBoolean("enable_offset_guard") : false;
            // P1-3: schema-validated keys previously dropped (see option block)
            futureOqmCfg.scale_factor = futOm->has("scale_factor") ? futOm->getDouble("scale_factor") : 1.0;
            futureOqmCfg.min_intra_update_period_ms = futOm->has("min_intra_update_period_ms") ? futOm->getDouble("min_intra_update_period_ms") : 0.0;
            futureOqmCfg.cautious_flipping = futOm->has("cautious_flipping") ? futOm->getBoolean("cautious_flipping") : false;
            futureOqmCfg.cancel_buffer = futOm->has("cancel_buffer") ? futOm->getInt32("cancel_buffer") : 0;
            futureOqmCfg.cancel_soft_max = futOm->has("cancel_soft_max") ? futOm->getInt32("cancel_soft_max") : 0;
            futureOqmCfg.reject_max_new_orders = futOm->has("reject_max_new_orders") ? futOm->getInt32("reject_max_new_orders") : -1;
            futureOqmCfg.hard_flat_after_n_new_orders = futOm->has("hard_flat_after_n_new_orders") ? futOm->getInt32("hard_flat_after_n_new_orders") : 0;
            futureOqmCfg.enable_ioc = futOm->has("enable_ioc") ? futOm->getBoolean("enable_ioc") : false;
            futureOqmCfg.order_delay_ms = futOm->has("order_delay_ms") ? futOm->getDouble("order_delay_ms") : 0.0;
            if (futureOqmCfg.order_delay_ms > 0) {
                WTSLogger::log_by_cat("om_recovery", LL_WARN,
                    "orderManager.future.order_delay_ms={} set but order delay is not implemented yet — value ignored",
                    futureOqmCfg.order_delay_ms);
                futureOqmCfg.order_delay_ms = 0.0;
            }
        }
    }
    _optionOqmCfg = optionOqmCfg;
    _futureOqmCfg = futureOqmCfg;

    // Read RiskFilterChain configs from orderManager.riskFilters
    if (omCfg) {
        WTSVariant* rfCfg = omCfg->get("riskFilters");
        if (rfCfg) {
            // Option risk filters
            WTSVariant* optRf = rfCfg->get("option");
            if (optRf) {
                _optionFilterCfg.enabled = optRf->has("enabled") ? optRf->getBoolean("enabled") : false;
                _optionFilterCfg.max_order_size = optRf->has("max_order_size") ? optRf->getUInt32("max_order_size") : 100;
                _optionFilterCfg.max_order_size_reject = optRf->has("max_order_size_reject") ? optRf->getBoolean("max_order_size_reject") : false;
                _optionFilterCfg.min_sell_price = optRf->has("min_sell_price") ? optRf->getDouble("min_sell_price") : 1e-6;
                _optionFilterCfg.max_position = optRf->has("max_position") ? optRf->getUInt32("max_position") : 0;
                _optionFilterCfg.max_position_mode = optRf->has("max_position_mode") ? optRf->getInt32("max_position_mode") : 0;
                _optionFilterCfg.max_cancel_soft = optRf->has("max_cancel_soft") ? optRf->getInt32("max_cancel_soft") : 100;
                _optionFilterCfg.max_cancel_hard = optRf->has("max_cancel_hard") ? optRf->getInt32("max_cancel_hard") : 200;
                _optionFilterCfg.max_new_orders_hard_flat = optRf->has("max_new_orders_hard_flat") ? optRf->getInt32("max_new_orders_hard_flat") : 100;
                _optionFilterCfg.max_new_orders_reject = optRf->has("max_new_orders_reject") ? optRf->getInt32("max_new_orders_reject") : 200;
                _optionFilterCfg.max_open_per_expiry_day = optRf->has("max_open_per_expiry_day") ? optRf->getUInt32("max_open_per_expiry_day") : 0;
            }
            // Future risk filters
            WTSVariant* futRf = rfCfg->get("future");
            if (futRf) {
                _futureFilterCfg.enabled = futRf->has("enabled") ? futRf->getBoolean("enabled") : false;
                _futureFilterCfg.max_order_size = futRf->has("max_order_size") ? futRf->getUInt32("max_order_size") : 100;
                _futureFilterCfg.max_order_size_reject = futRf->has("max_order_size_reject") ? futRf->getBoolean("max_order_size_reject") : false;
                _futureFilterCfg.min_sell_price = futRf->has("min_sell_price") ? futRf->getDouble("min_sell_price") : 1e-6;
                _futureFilterCfg.max_position = futRf->has("max_position") ? futRf->getUInt32("max_position") : 0;
                _futureFilterCfg.max_position_mode = futRf->has("max_position_mode") ? futRf->getInt32("max_position_mode") : 0;
                _futureFilterCfg.max_cancel_soft = futRf->has("max_cancel_soft") ? futRf->getInt32("max_cancel_soft") : 100;
                _futureFilterCfg.max_cancel_hard = futRf->has("max_cancel_hard") ? futRf->getInt32("max_cancel_hard") : 200;
                _futureFilterCfg.max_new_orders_hard_flat = futRf->has("max_new_orders_hard_flat") ? futRf->getInt32("max_new_orders_hard_flat") : 100;
                _futureFilterCfg.max_new_orders_reject = futRf->has("max_new_orders_reject") ? futRf->getInt32("max_new_orders_reject") : 200;
            }
        }
    }

    _pricerType = cfg->has("pricerType") ? cfg->getCString("pricerType") : "composite_mm";
    if (!wt_option::parseOptionPricerMode(_pricerType, _pricerMode)) {
        WTSLogger::log_by_cat("om_recovery", LL_WARN,
            "Unknown pricerType '{}'; expected composite_mm|gammascalp (defaulting to composite_mm)",
            _pricerType);
        _pricerType = "composite_mm";
        _pricerMode = wt_option::OptionPricerMode::CompositeMM;
    }

    // Save config pointer for setupPricer
    cfgPtr_ = cfg;

    // riskFreeRate/maxTPS defaults are already normalized by OptionConfigLoader;
    // an explicitly configured zero risk rate remains valid.

    // Read expiry configs from params top-level
    WTSVariant* expCfg = cfg->get("expiries");
    if (expCfg && expCfg->isArray()) {
        for (uint32_t i = 0; i < expCfg->size(); i++) {
            WTSVariant* e = expCfg->get(i);
            uint32_t expiry = static_cast<uint32_t>(e->getUInt32("expiry"));
            if (expiry == 0) continue;
            _expiryConfigs[expiry] = {
                e->getBoolean("enable"),
                e->has("targ_delta") ? e->getDouble("targ_delta") : 0.0,
                e->has("targ_vega") ? e->getDouble("targ_vega") : 0.0,
                e->has("volcurve_weight") ? e->getDouble("volcurve_weight") : -1.0,
                e->has("underlyingCode") ? e->getCString("underlyingCode") : "",
                e->has("hedgeCode") ? e->getCString("hedgeCode") : "",
                {},  // secondaryHedgeCodes filled below
                e->has("delta_min") ? e->getDouble("delta_min") : 0.05,
                e->has("delta_max") ? e->getDouble("delta_max") : 0.95,
                e->has("sprd_fwd") ? e->getDouble("sprd_fwd") : 0.01,
                e->has("sprd_atmvol") ? e->getDouble("sprd_atmvol") : 0.1,
                e->has("sprd_corr") ? e->getDouble("sprd_corr") : 0.0,
                e->has("max_pos_fut") ? static_cast<int32_t>(e->getInt32("max_pos_fut")) : 1,
                e->has("max_pos_stk") ? static_cast<int32_t>(e->getInt32("max_pos_stk")) : 50,
                e->has("max_pos_opt") ? static_cast<int32_t>(e->getInt32("max_pos_opt")) : 50,
                e->has("max_qsize") ? static_cast<int32_t>(e->getInt32("max_qsize")) : 1,
                e->getBoolean("enable_auto_close"),
                e->has("close_pos_thresh") ? e->getDouble("close_pos_thresh") : 0,
                e->has("include_future") ? e->getBoolean("include_future") : true,
                // P1 (2026-11-18): default -1 = link to the vol-fit good-points
                // gate (volFitGoodPointsNeeded by days-to-expiry). A 1-point
                // synthetic forward racing ahead of a 15-point fit gate left
                // early-session pricing on the degenerate seed curve — the
                // two quality gates now share one parameter unless an
                // explicit value overrides here.
                e->has("min_strikes_for_synthetic") ? static_cast<int>(e->getInt32("min_strikes_for_synthetic")) : -1,
                // 2026-11-27: obligation floor (per-side minimum quote size)
                e->has("min_quote_qty") ? static_cast<int32_t>(e->getInt32("min_quote_qty")) : 1,
                // 2026-11-29 batch 2: futures-leg spread (B2 — de-hardcode
                // the 100.0 that lived in enableExpiry/lazy-init)
                e->has("sprd_fut") ? e->getDouble("sprd_fut") : 100.0
            };
            // B14: Parse secondary hedge codes
            if (e->has("secondaryHedgeCodes")) {
                WTSVariant* shc = e->get("secondaryHedgeCodes");
                if (shc && shc->isArray()) {
                    for (uint32_t j = 0; j < shc->size(); j++) {
                        std::string code = shc->get(j)->asString();
                        _expiryConfigs[expiry].secondaryHedgeCodes.push_back(code);
                        _hedgeCodes.insert(code);
                    }
                }
            }
            const auto& hc = _expiryConfigs[expiry].hedgeCode;
            if (!hc.empty() && hc != _underlyingCode)
                _hedgeCodes.insert(hc);
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "Expiry config loaded: {} enable={} hedge={} delta=[{},{}]", expiry,
                e->getBoolean("enable"),
                hc.empty() ? "(=underlying)" : hc.c_str(),
                e->has("delta_min") ? e->getDouble("delta_min") : 0.05,
                e->has("delta_max") ? e->getDouble("delta_max") : 0.95);
        }
    }

    if (_underlyingCode.empty() && !_futuresProduct.empty()) {
        // Audit 2026-11-13 (multi-month config fix): only fall back to the
        // main-continuous code when NO expiry declared its own underlying.
        // With per-expiry underlyings configured (SHFE one-futures-one-expiry
        // multi-month, or CZCE series), the auto-derived main contract would
        // be subscribed for nothing and (before the OptionGrid fix) its ticks
        // overwrote every expiry's synthetic-forward futures leg.
        bool anyOwnUnderlying = false;
        for (const auto& [exp, ec] : _expiryConfigs) {
            if (!ec.underlyingCode.empty()) { anyOwnUnderlying = true; break; }
        }
        if (!anyOwnUnderlying) {
            _underlyingCode = fmt::format("{}.{}.main", _exchange, _futuresProduct);
        } else {
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "Global underlyingCode unset and per-expiry underlyings configured "
                "— main-continuous fallback skipped");
        }
    }
    if (_futuresProduct.empty() && !_underlyingCode.empty()) {
        // Extract from underlying code
        auto pos1 = _underlyingCode.find('.');
        if (pos1 != std::string::npos) {
            auto pos2 = _underlyingCode.find('.', pos1 + 1);
            _futuresProduct = (pos2 != std::string::npos)
                ? _underlyingCode.substr(pos1 + 1, pos2 - pos1 - 1)
                : _underlyingCode.substr(pos1 + 1);
        }
    }
    if (_exchange.empty()) {
        auto pos = _underlyingCode.find('.');
        if (pos != std::string::npos)
            _exchange = _underlyingCode.substr(0, pos);
    }

    WTSLogger::log_by_cat("om_recovery", LL_INFO,
        "HftOptionStrategy[{}] init: underlying={} product={} exchange={} rate={} tps={}",
        id(), _underlyingCode, _optionProduct, _exchange, _riskFreeRate, _maxTPS);

    // Enhancement: Read extended risk limits config
    WTSVariant* riskCfg = cfg->get("riskLimits");
    if (riskCfg) {
        _riskLimitsEx.maxOrderSize = riskCfg->has("maxOrderSize") ? riskCfg->getUInt32("maxOrderSize") : 100;
        _riskLimitsEx.maxOrderValue = riskCfg->has("maxOrderValue") ? riskCfg->getDouble("maxOrderValue") : 1000000;
        _riskLimitsEx.clearlyErroneousPercent = riskCfg->has("clearlyErroneousPercent") ? riskCfg->getDouble("clearlyErroneousPercent") : 0.05;
        _riskLimitsEx.minSellPrice = riskCfg->has("minSellPrice") ? riskCfg->getDouble("minSellPrice") : 0;
        _riskLimitsEx.maxPositionPerOption = riskCfg->has("maxPositionPerOption") ? riskCfg->getInt32("maxPositionPerOption") : 100;
        _riskLimitsEx.maxTotalPosition = riskCfg->has("maxTotalPosition") ? riskCfg->getInt32("maxTotalPosition") : 1000;
        _riskLimitsEx.maxDelta = riskCfg->has("maxDelta") ? riskCfg->getDouble("maxDelta") : 1000;
        _riskLimitsEx.maxGamma = riskCfg->has("maxGamma") ? riskCfg->getDouble("maxGamma") : 100;
        _riskLimitsEx.maxVega = riskCfg->has("maxVega") ? riskCfg->getDouble("maxVega") : 10000;
        _riskLimitsEx.maxLossPerDay = riskCfg->has("maxLossPerDay") ? riskCfg->getDouble("maxLossPerDay") : 100000;
        // B3: short option limits (0 = disabled)
        _riskLimitsEx.maxShortCallPerSymbol = riskCfg->has("maxShortCallPerSymbol") ? riskCfg->getInt32("maxShortCallPerSymbol") : 0;
        _riskLimitsEx.maxShortPutPerSymbol = riskCfg->has("maxShortPutPerSymbol") ? riskCfg->getInt32("maxShortPutPerSymbol") : 0;
    }

    // B1: estimated-margin guard config
    if (cfg->has("margin")) {
        WTSVariant* mCfg = cfg->get("margin");
        if (mCfg) {
            _marginCfg.enabled = mCfg->has("enable") ? mCfg->getBoolean("enable") : false;
            _marginCfg.futRate = mCfg->has("fut_rate") ? mCfg->getDouble("fut_rate") : 0.10;
            _marginCfg.optShortRate = mCfg->has("opt_short_rate") ? mCfg->getDouble("opt_short_rate") : 0.12;
            _marginCfg.maxMargin = mCfg->has("max_margin") ? mCfg->getDouble("max_margin") : 0;
            _marginCfg.warnRatio = mCfg->has("warn_ratio") ? mCfg->getDouble("warn_ratio") : 0.9;
            _marginCfg.checkPeriodSec = mCfg->has("check_period_sec") ? mCfg->getDouble("check_period_sec") : 5.0;
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "Margin guard: enable={} max={:.0f} warnRatio={:.2f}",
                _marginCfg.enabled, _marginCfg.maxMargin, _marginCfg.warnRatio);
        }
    }

    // R10: portfolio delta-hedge executor config (default OFF)
    if (cfg->has("delta_hedge")) {
        WTSVariant* dh = cfg->get("delta_hedge");
        if (dh) {
            _deltaHedgeEnable = dh->has("enable") ? dh->getBoolean("enable") : false;
            _hedgeCfg.thresholdDelta = dh->has("threshold_delta") ? dh->getDouble("threshold_delta") : 0.0;
            _hedgeCfg.targetDelta    = dh->has("target_delta") ? dh->getInt32("target_delta") : 0;
            _hedgeCfg.maxOrderSize   = dh->has("max_order_size") ? dh->getUInt32("max_order_size") : 5;
            _hedgeCfg.cooldownSec    = dh->has("cooldown_sec") ? dh->getDouble("cooldown_sec") : 3.0;
            // v3 (quote-shift-design-proposal-v3.md §4): futures hedge is the
            // RISK-CONTROL fallback, not the daily tool — it arms only once
            // the normalized delta exposure crosses bail_pgn (the quote-shift
            // channel owns everything below). bail_threshold_delta is the
            // FIRE threshold once armed (recommend 200~300 = 40~60 futures
            // lots of exposure, not the daily 30); 0 = reuse threshold_delta.
            _hedgeBailPgn       = dh->has("bail_pgn") ? dh->getDouble("bail_pgn") : 0.8;
            _hedgeBailThreshold = dh->has("bail_threshold_delta") ? dh->getDouble("bail_threshold_delta") : 0.0;
            if (_hedgeBailPgn > 0 && _hedgeBailThreshold <= 0)
                _hedgeBailThreshold = _hedgeCfg.thresholdDelta;
            // v4: static severity-ratio panic removed (see header note); the
            // reducing-channel failure gate (panic_fail_*) replaces it.
            // v4: reducing-channel failure gate params (now ALERT thresholds —
            // v4.1 moved failStreak out of the panic sources; see
            // analysis/panic-source-evaluation-failstreak.md).
            _panicFailStreakSec = dh->has("panic_fail_streak_sec") ? dh->getDouble("panic_fail_streak_sec") : 120.0;
            _panicFailRate      = dh->has("panic_fail_rate") ? dh->getDouble("panic_fail_rate") : 0.8;
            // ⑧ (live-pressure-test): hedge in-flight latch expiry — a hedge
            // order whose terminal report is lost must not silence its leg
            // for the rest of the session. 0 = legacy (no expiry).
            _hedgeCoord.setInflightTimeout(dh->has("inflight_timeout_sec")
                ? dh->getDouble("inflight_timeout_sec") : 15.0);
            // delta_per_lot must be explicit (or derivable from the hedge contract
            // multiplier); defaulting to 1.0 would over-hedge by the multiplier.
            // Legacy migration: old configs used `minHedgeQty` with the same
            // intended meaning; accept it once with a warning.
            if (dh->has("delta_per_lot")) {
                _hedgeCfg.deltaPerLot = dh->getDouble("delta_per_lot");
            } else if (dh->has("minHedgeQty")) {
                _hedgeCfg.deltaPerLot = dh->getDouble("minHedgeQty");
                WTSLogger::log_by_cat("om_recovery", LL_WARN,
                    "delta_hedge.minHedgeQty is deprecated; migrating to delta_per_lot={}",
                    _hedgeCfg.deltaPerLot);
            } else {
                _hedgeCfg.deltaPerLot = 0.0;
            }
            if (dh->has("flatten_aggr_ticks"))
                _flattenAggrTicks = dh->getDouble("flatten_aggr_ticks");
            if (dh->has("flatten_lead_seconds"))
                _closeFlattenLead = dh->getDouble("flatten_lead_seconds");
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "DeltaHedger: enable={} threshold={} delta_per_lot={} flatten_lead={}s",
                _deltaHedgeEnable, _hedgeCfg.thresholdDelta, _hedgeCfg.deltaPerLot,
                (uint32_t)_closeFlattenLead);
        }
    }

    // Phase 2: optional hard stress limit (0 = alert only)
    if (cfg->has("riskLimits") && cfg->get("riskLimits")->has("maxStressLoss"))
        _stressLimit = cfg->get("riskLimits")->getDouble("maxStressLoss");

    // B5: FIFO PnL matching mode
    if (cfg->has("pnl")) {
        WTSVariant* pnlCfg = cfg->get("pnl");
        if (pnlCfg)
            _fifoPnlMode = pnlCfg->has("fifo_mode") ? pnlCfg->getBoolean("fifo_mode") : false;
    }

    // Enhancement: Initialize FillPriceChecker
    _fillPriceChecker = std::make_shared<wt_option::FillPriceChecker>();
    _fillPriceChecker->setPanicCallback([this](const std::string& code, double, double, double) {
        WTSLogger::log_by_cat("om_recovery", LL_ERROR,
            "FillPriceChecker PANIC callback: {} -> triggering risk check", code);
        // P1-e: route through the unified state machine (single writer of
        // panicked) instead of poking the atomic directly.
        setState(wt_option::TradingStateType::Panic, "fill_price_deviation");
    });

    WTSLogger::log_by_cat("om_recovery", LL_INFO,
        "Enhancement modules initialized: RiskLimitsEx FillPriceChecker");

    // Effective-value dump: proves which high-risk keys were actually consumed
    // and with what value, instead of relying on schema membership alone.
    WTSLogger::log_by_cat("om_recovery", LL_INFO, "{}",
        wt_option::OptionConfigLoader::dumpEffectiveValues(_configLoad));

    // P1 UI bridge config. MUST live under params.ui: WtRunner only forwards
    // the params subtree to the strategy, so a top-level ui: would be
    // unreadable (design: analysis/ui-migration-design-2026-11-16.md v2.1).
    if (cfg->has("ui")) {
        WTSVariant* uiCfg = cfg->get("ui");
        _uiCfg.enabled = uiCfg->has("enabled") ? uiCfg->getBoolean("enabled") : false;
        _uiCfg.bind = uiCfg->has("bind") ? uiCfg->getCString("bind") : "127.0.0.1";
        _uiCfg.port = static_cast<uint16_t>(uiCfg->has("port") ? uiCfg->getInt32("port") : 8710);
        _uiCfg.snapshotIntervalSec = uiCfg->has("snapshot_interval")
            ? uiCfg->getDouble("snapshot_interval") : 1.0;
        _uiCfg.heartbeatSec = uiCfg->has("heartbeat") ? uiCfg->getDouble("heartbeat") : 1.0;
        _uiCfg.readonly = uiCfg->has("readonly") ? uiCfg->getBoolean("readonly") : true;
        if (uiCfg->has("token")) _uiCfg.token = uiCfg->getCString("token");
        _uiCfg.allowRemote = uiCfg->has("allow_remote") ? uiCfg->getBoolean("allow_remote") : false;
        if (_uiCfg.enabled)
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "UI bridge configured: {}:{} interval={}s heartbeat={}s readonly={} token={}",
                _uiCfg.bind.c_str(), (int)_uiCfg.port, _uiCfg.snapshotIntervalSec,
                _uiCfg.heartbeatSec, _uiCfg.readonly ? 1 : 0,
                _uiCfg.token.empty() ? "off" : "on");
    }

    // R-B33: startup config schema validation — unknown keys WARN loudly
    // 2026-11-25: plus required-section structural check (dropped `pricer:` header).
    // P0-4: plus per-signal-type param whitelist (signals is a dynamic section
    // the generic walker skips).
    wt_option::ConfigValidator::validateStructure(cfg);
    wt_option::ConfigValidator::validate(cfg);
    wt_option::ConfigValidator::validateSignals(cfg);
    return true;
}

// ============================================================================
// B1/B2 (2026-11-25): expiry table for expired-subscription / hot-key pruning.
// common/contracts.json is the framework's own basefiles source — same data.
// ============================================================================
void HftOptionStrategy::loadOptionExpireDates()
{
    std::ifstream in("./common/contracts.json");
    if (!in.is_open()) return;
    std::stringstream ss; ss << in.rdbuf();
    rapidjson::Document d;
    if (d.Parse(ss.str().c_str()).HasParseError()) return;

    // The file is {"SHFE": {"cu2612C100000": {...}, ...}} (exchange → map of
    // code → contract), though a flat array of contracts is also accepted.
    auto ingestOne = [&](const rapidjson::Value& o) {
        if (!o.IsObject()) return;
        if (!o.HasMember("code") || !o.HasMember("expiredate")) return;
        const std::string code = o["code"].GetString();
        if (!isRawOptionCode(code)) return;      // options only
        _optExpireDates[code] = o["expiredate"].GetUint();
    };
    auto ingest = [&](const rapidjson::Value& v) {
        if (v.IsArray()) {
            for (auto it = v.Begin(); it != v.End(); ++it) ingestOne(*it);
        } else if (v.IsObject()) {
            for (auto it = v.MemberBegin(); it != v.MemberEnd(); ++it) ingestOne(it->value);
        }
    };
    if (d.IsArray()) {
        ingest(d);
    } else if (d.IsObject()) {
        for (auto it = d.MemberBegin(); it != d.MemberEnd(); ++it) ingest(it->value);
    } else {
        return;
    }
    WTSLogger::log_by_cat("om_recovery", LL_INFO,
        "Option expiry table loaded: {} option contracts", _optExpireDates.size());
}

bool HftOptionStrategy::isExpiredExpiryMonth(const std::string& ym) const
{
    // ym is YYYYMM (e.g. "202612"). Match by the YYMM suffix inside an option
    // code ("cu2612C100000" → suffix "2612") and compare its expiredate with
    // today's natural date. Unknown months are kept (do not drop).
    if (ym.size() != 6) return false;
    const std::string suffix = ym.substr(2);
    for (const auto& [code, exp] : _optExpireDates) {
        if (code.size() > 4 && code.compare(2, 4, suffix) == 0
            && isRawOptionCode(code)) {
            return exp > 0 && exp < TimeUtils::getCurDate();
        }
    }
    return false;
}

// ============================================================================
// on_init — create grid, pricer, CTG, wire async callbacks
// ============================================================================
void HftOptionStrategy::on_init(IHftStraCtx* ctx)
{
    if (_stress.scenarios().empty())
        _stress.addDefaultScenarios();

    _hedgeCoord.configure(_hedgeCfg, 0.0, "",
        [this](const std::string& code, bool isBuy, double px, uint32_t qty) {
            // Hedge in-flight tracking requires the real framework localids,
            // not the executeOrder() success-count wrapper.
            return executeOrderIds(code, isBuy, px, qty, wt_option::OrderTag::Hedge);
        },
        [this](const std::string& code) -> double {
            if (_otg && !code.empty()) {
                auto utd = _otg->getUnderlyingTradingData(code);
                if (utd && utd->getMid() > 0) return utd->getMid();
            }
            return _grid ? _grid->getUnderlyingPrice() : 0.0;
        },
        [](const std::string& msg) {
            WTSLogger::log_by_cat("om_recovery", LL_INFO, "{}", msg);
        });
    // L1 (live-pressure-test-review 12-01): the coordinator must never send a
    // half-tick fire price — SHFE rejects it and the bail-out disposal
    // stalls (cu mid 92435 vs tick 10, two rejects on 13:34). The
    // close-flatten path already aligns via utd->getTickSize(); this covers
    // the bail-out / multi-leg paths that quote the raw mid.
    _hedgeCoord.setTickSizeFn([this](const std::string& code) -> double {
        auto utd = _otg ? _otg->getUnderlyingTradingData(code) : nullptr;
        return utd ? utd->getTickSize() : 0.0;
    });
    _ctx = ctx;
    WTSLogger::log_by_cat("om_recovery", LL_INFO, "HftOptionStrategy[{}] on_init", id());

    loadOptionExpireDates();

    // Auto-discover option contracts from framework base data
    // Discover all option product IDs (e.g. ["SRP","SRC"] for CZCE, ["IO"] for CFFEX)
    {
        for (const auto& optPid : _optionPids) {
            std::string commKey = fmt::format("{}.{}", _exchange, optPid);
            WTSCommodityInfo* commInfo = _ctx->stra_get_comminfo(commKey.c_str());
            if (commInfo && commInfo->isOption()) {
                const CodeSet& codes = commInfo->getCodes();
                size_t skipped = 0, expired = 0;
                for (const auto& rawCode : codes) {
                    // getCodes() returns ALL contracts of the commodity,
                    // including underlying futures (e.g. cu2607). Passing a
                    // pure-digit code to rawFutOptCodeToStdCode underflows
                    // its index scan and throws std::length_error — filter
                    // to real option codes first (C6: both SHFE-style 4-digit
                    // and CZCE 3-digit month codes, see isRawOptionCode).
                    if (!isRawOptionCode(rawCode)) {
                        skipped++;
                        continue;
                    }
                    // B1 (2026-11-25): drop contracts already past expiry by
                    // natural date (e.g. cu2612 after its 2026-11-24 expiry) —
                    // subscribing them only buys dead subscriptions, with no
                    // market data ever arriving. Disabled-but-tradable months
                    // (202702-04) are KEPT so EXPIRYENABLE can hot-enable them.
                    auto expIt = _optExpireDates.find(rawCode);
                    if (expIt != _optExpireDates.end() && expIt->second > 0
                        && expIt->second < TimeUtils::getCurDate()) {
                        ++expired;
                        continue;
                    }
                    std::string stdCode = CodeHelper::rawFutOptCodeToStdCode(rawCode.c_str(), _exchange.c_str());
                    _optionCodes.emplace_back(stdCode);
                    _positionGuards[stdCode] = std::make_shared<wt_option::PositionGuard>(_positionGuardCfg);
                    _positionOffsets[stdCode] = std::make_shared<wt_option::PositionOffsetMgr>();
                }
                WTSLogger::log_by_cat("om_recovery", LL_INFO,
                    "Auto-discovered {} option contracts for {} (skipped {} non-option, {} expired)",
                    codes.size() - skipped - expired, commKey, skipped, expired);
            } else {
                WTSLogger::log_by_cat("om_recovery", LL_WARN,
                    "Option product {} not found", commKey);
            }
        }
        // Create PositionGuard/PositionOffsetMgr for underlying (skip if index - not tradeable)
        if (!_underlyingCode.empty() && _underlyingType != "index") {
            _positionGuards[_underlyingCode] = std::make_shared<wt_option::PositionGuard>(_positionGuardCfg);
            _positionOffsets[_underlyingCode] = std::make_shared<wt_option::PositionOffsetMgr>();
        }
    }

    // Get session info from futures product (for trading hours, holidays)
    if (!_futuresProduct.empty()) {
        std::string commKey = fmt::format("{}.{}", _exchange, _futuresProduct);
        WTSCommodityInfo* commInfo = _ctx->stra_get_comminfo(commKey.c_str());
        if (commInfo && commInfo->getSessionInfo()) {
            _sessionInfo = commInfo->getSessionInfo();
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "Session info loaded for {}: {} sections",
                commKey, _sessionInfo->getTradingSections().size());
        }
    }

    // Create async event processor (must be before setupGrid, which registers listeners)
    _async = std::make_shared<wt_option::OptionAsyncEventProcessor>();

    // B2: anomaly guard (IssuedOrderTracker absorption)
    _orderRegistry.setGetTimeFn([this]() { return _ctx ? _timeService.nowSeconds(_ctx) : 0.0; });
    _orderRegistry.setGetTimeUsFn([this]() {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    });
    _orderRegistry.setAlertCallback([this](const std::string& msg) {
        WTSLogger::log_by_cat("om_recovery", LL_ERROR, "OrderAnomaly: {}", msg);
        pushUiAlert(2, "OrderAnomaly: " + msg);   // P1 batch-5.5
    });

    // R-P1: prediction accuracy loop closure + R9 command bus
    _predEvaluator.setGetTimeFn([this]() { return _ctx ? _timeService.nowSeconds(_ctx) : 0.0; });
    registerCommands();

    setupGrid();
    setupPricer();
    setupCTG();
    setupSignals();
    setupPredictor();
    setupScanners();

    // Replay AFTER setupPricer: setupPricer mirrors config into the hot-param
    // fallback members. Replaying earlier (inside registerCommands) let config
    // overwrite the persisted operator values before sync_param registration.
    // This remains before sync_param, so the replayed value is the registered
    // default and the pricer receives the same value through applyHotParams.
    {
        const size_t n = replayHotParams();
        if (n > 0)
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "hot-param persistence: {} params restored from generated/hot_params.json", n);
    }

    // v4.1 P2: configurable panic switches (top-level `panic:` section) —
    // the market-signal sources themselves are `signals.risk[]` entries
    // (Toxicity / PnlLimit, config-driven via SignalFactory), mirroring the
    // original's configurable `panic_signal`.
    if (WTSVariant* pf = cfgPtr_->get("panic")) {
        _panicCheckerEnable = pf->has("enable_fill_price_checker")
            ? pf->getBoolean("enable_fill_price_checker") : true;
        WTSLogger::log_by_cat("om_recovery", LL_INFO,
            "Panic switches: fill_price_checker={}", _panicCheckerEnable ? "on" : "off");
    }

    // B7: Initialize attribute publisher
    _attrPub = std::make_shared<wt_option::AttributePublisher>();
    _attrPub->setRisk(_risk.get());
    _attrPub->setGrid(_grid.get());

    // B9: Initialize expiration simulator
    _expSim = std::make_shared<wt_option::ExpirationSimulator>();
    _expSim->setGrid(_grid.get());
    _expSim->setRisk(_risk.get());

    // 3.6: fill-quality attribution (default off — zero hot-path cost)
    if (cfgPtr_->has("fillAttribution")) {
        WTSVariant* atCfg = cfgPtr_->get("fillAttribution");
        _attrEnable = atCfg->has("enable") ? atCfg->getBoolean("enable") : false;
        if (atCfg->has("outputDir"))
            _attrOutDir = atCfg->getCString("outputDir");
        _attrKeepMaxRecs = atCfg->has("keepMaxRecords") ? atCfg->getUInt32("keepMaxRecords") : 20000;
        _attrGraceSec = atCfg->has("graceSeconds") ? atCfg->getUInt32("graceSeconds") : 300;
        if (_attrEnable)
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "Fill attribution enabled: outputDir={} keepMaxRecords={} graceSeconds={}",
                _attrOutDir, _attrKeepMaxRecs, _attrGraceSec);
    }

    // B10: Initialize option value writer (if configured)
    if (cfgPtr_->has("optionValueWriter")) {
        WTSVariant* ovwCfg = cfgPtr_->get("optionValueWriter");
        _ovwEnabled = ovwCfg->has("enable") ? ovwCfg->getBoolean("enable") : false;
        if (_ovwEnabled) {
            _valWriter = std::make_shared<wt_option::OptionValueWriter>();
            _valWriter->setOutputDir(ovwCfg->has("outputDir") ? ovwCfg->getCString("outputDir") : ".");
            _ovwStartTime = ovwCfg->has("startTime") ? ovwCfg->getDouble("startTime") : 0;
            _ovwEndTime = ovwCfg->has("endTime") ? ovwCfg->getDouble("endTime") : 86400;
            _ovwPeriod = ovwCfg->has("outputPeriod") ? ovwCfg->getDouble("outputPeriod") : 5.0;
            _valWriter->setStartTime(_ovwStartTime);
            _valWriter->setEndTime(_ovwEndTime);
            _valWriter->setOutputPeriod(_ovwPeriod);
        }
    }

    // B11: Initialize predictor infrastructure
    _predictor = std::make_shared<wt_option::SignalsPredictor>();
    _triggerEngine = std::make_shared<wt_option::TriggerEngine>();
    // Trigger predictor update every 1 second
    _triggerEngine->addTrigger(1.0, [this]() {
        if (_predictor && _grid) {
            wt_option::PredictionState state;
            state.forward = _grid->getUnderlyingPrice();
            auto frontEd = _grid->getFrontMonthExpiryData();
            if (frontEd) {
                state.atmVol = 0;
                state.timestamp = static_cast<uint64_t>(
                    _timeService.nowSeconds(_ctx) * 1000);
                state.confidence = frontEd->isValuesReady() ? 1.0 : 0.0;
            }
            _predictor->update(state);
            // R-P1: score predictions against realized forward
            const double fwdNow = state.forward > 0 ? state.forward
                                : (_grid ? _grid->getUnderlyingPrice() : 0.0);
            if (fwdNow > 0) {
                _predEvaluator.onPrediction(state.forward, 30.0 /*30s horizon*/);
                _predEvaluator.onRealized(fwdNow);
            }
        }
    });
    setupAsyncCallbacks();

    _async->start();

    // P1 UI bridge: created only when explicitly enabled (params.ui.enabled)
    // — backtest loads the same .so untouched. A bind failure never blocks
    // trading; the bridge self-disables with an ERROR log.
    if (_uiCfg.enabled) {
        _uiCfg.sid = id();
        _uiBridge = std::make_unique<wt_option::UiBridge>(_uiCfg);
        _uiBridge->setWakeCallback([this]() { if (_async) _async->enqueue_control(); });
        if (!_uiBridge->start())
            _uiBridge.reset();
    }
    _initialized = true;

    // P10: Register hot-update params via sync_param (实盘生效, 回测返回nullptr)
    _hot.wgt_vegaflow      = _ctx->sync_param("wgt_vegaflow", _wgt_vegaflow);
    _hot.wgt_frontfut_skew = _ctx->sync_param("wgt_frontfut_skew", _wgt_frontfut_skew);
    _hot.wgt_deltaflow     = _ctx->sync_param("wgt_deltaflow", _wgt_deltaflow);
    _hot.wgt_atmsig        = _ctx->sync_param("wgt_atmsig", _wgt_atmsig);
    _hot.wgt_rollema       = _ctx->sync_param("wgt_rollema", _wgt_rollema);
    _hot.volcurve_weight   = _ctx->sync_param("volcurve_weight", _volcurveWeight);
    _hot.sticky_base       = _ctx->sync_param("sticky_base", _sticky_base);
    _hot.improve_retreat_ratio = _ctx->sync_param("improve_retreat_ratio", _improve_retreat);
    _hot.trade_shock_ticks = _ctx->sync_param("trade_shock_ticks", _tradeShockTicks);
    _hot.risk_shift_distort_delta = _ctx->sync_param("risk_shift_distort_delta", _riskShiftDistortDelta);
    _hot.risk_shift_max_delta     = _ctx->sync_param("risk_shift_max_delta", _riskShiftMaxDelta);
    _hot.risk_shift_distort_vega  = _ctx->sync_param("risk_shift_distort_vega", _riskShiftDistortVega);
    _hot.risk_shift_max_vega      = _ctx->sync_param("risk_shift_max_vega", _riskShiftMaxVega);
    _hot.risk_shrink_start        = _ctx->sync_param("risk_shrink_start", _riskShrinkStart);
    _hot.risk_shift_distort_vega_vol = _ctx->sync_param("risk_shift_distort_vega_vol", _riskShiftDistortVegaVol);
    _hot.risk_shift_max_vega_vol     = _ctx->sync_param("risk_shift_max_vega_vol", _riskShiftMaxVegaVol);
    _hot.max_tps           = _ctx->sync_param("max_tps", _maxTPS);
    _hot.command           = _ctx->sync_param("command", 0);
    _hot.qmode_override    = _ctx->sync_param("qmode_override", 0);
    // B8: Manual order hot-param (string-based command)
    _hot.manual_order      = _ctx->sync_param("manual_order", "");
    _ctx->commit_param_watcher();

    // Subscribe to underlying ticks (global pricing underlying, e.g. index for CFFEX)
    if (!_underlyingCode.empty()) {
        ctx->stra_sub_ticks(_underlyingCode.c_str());
        WTSLogger::log_by_cat("om_recovery", LL_INFO,
            "HftOptionStrategy subscribed underlying: {}", _underlyingCode);
    }

    // Subscribe to per-expiry underlying contracts (multi-series scenario)
    std::set<std::string> perExpiryUnderlyingCodes;
    for (const auto& [exp, ec] : _expiryConfigs) {
        std::string ulCode = ec.underlyingCode.empty() ? _underlyingCode : ec.underlyingCode;
        if (ulCode.empty()) {
            WTSLogger::log_by_cat("om_recovery", LL_ERROR,
                "Expiry {} has NO pricing underlying (neither expiries[].underlyingCode "
                "nor global underlyingCode) — its options cannot be priced or routed",
                exp);
        }
        if (!ulCode.empty() && ulCode != _underlyingCode) {
            perExpiryUnderlyingCodes.insert(ulCode);
        }
        // Also collect hedge codes
        std::string hedgeCode = ec.hedgeCode.empty() ? ulCode : ec.hedgeCode;
        if (!hedgeCode.empty() && hedgeCode != _underlyingCode) {
            _hedgeCodes.insert(hedgeCode);
            // Ensure future OQMs created for per-expiry hedge codes also have
            // guard/offset objects available through the dynamic lookup.
            if (!_positionGuards.count(hedgeCode))
                _positionGuards[hedgeCode] = std::make_shared<wt_option::PositionGuard>(_positionGuardCfg);
            if (!_positionOffsets.count(hedgeCode))
                _positionOffsets[hedgeCode] = std::make_shared<wt_option::PositionOffsetMgr>();
        }
    }
    for (const auto& code : perExpiryUnderlyingCodes) {
        ctx->stra_sub_ticks(code.c_str());
    }
    if (!perExpiryUnderlyingCodes.empty()) {
        WTSLogger::log_by_cat("om_recovery", LL_INFO,
            "HftOptionStrategy subscribed {} per-expiry underlying contracts",
            perExpiryUnderlyingCodes.size());
    }

    // Subscribe to ALL listed option contracts
    int optCount = 0;
    for (const auto& code : _optionCodes) {
        ctx->stra_sub_ticks(code.c_str());
        optCount++;
    }
    WTSLogger::log_by_cat("om_recovery", LL_INFO,
        "HftOptionStrategy subscribed {} option contracts", optCount);

    // Subscribe to hedge contracts (distinct from underlying)
    for (const auto& code : _hedgeCodes) {
        ctx->stra_sub_ticks(code.c_str());
    }
    if (!_hedgeCodes.empty()) {
        WTSLogger::log_by_cat("om_recovery", LL_INFO,
            "HftOptionStrategy subscribed {} hedge contracts", _hedgeCodes.size());
    }

    WTSLogger::log_by_cat("om_recovery", LL_INFO,
        "HftOptionStrategy[{}] initialized, grid={} pricer={} ctg={}",
        id(), (bool)_grid, (bool)_pricer, (bool)_ctg);
}

// ============================================================================
// setupGrid — create OptionGrid with IBaseDataMgr from HftStraContext
// ============================================================================
void HftOptionStrategy::setupGrid()
{
    // In backtest mode, _ctx is HftMocker (not HftStraContext)
    // IBaseDataMgr is only available in live mode via HftStraContext
    // For backtest, pass nullptr — grid will use holidays from holidays.json
    wtp::IBaseDataMgr* bdMgr = nullptr;
    wtp::WTSSessionInfo* sessInfo = _sessionInfo;

    _grid = std::make_shared<wt_option::OptionGrid>(
        _optionProduct, _underlyingCode, bdMgr, sessInfo);
    _grid->setMarketStaleTimeoutMs(_marketStaleTimeoutMs);

    // Load holidays from holidays.json (same as longbeach ExchangeCalendar)
    // This is used by ExpiryData::countTradingDays when m_bdMgr is null.
    // Path candidates: live deployment uses common/, replay uses
    // replay_common/ (dist/WtBtRunner has no common/ dir).
    std::set<uint32_t> holidays;
    const char* holidayCandidates[] = {
        "common/holidays.json", "../common/holidays.json", "replay_common/holidays.json",
    };
    std::ifstream ifs;
    for (const char* cand : holidayCandidates) {
        ifs.open(cand);
        if (ifs.is_open()) break;
    }
    if (ifs.is_open()) {
        std::string content((std::istreambuf_iterator<char>(ifs)),
                            std::istreambuf_iterator<char>());
        // Parse JSON to extract CHINA holidays array
        // Simple extraction: find "CHINA": [ ... ] and parse dates
        size_t pos = content.find("\"CHINA\"");
        if (pos != std::string::npos) {
            size_t arrStart = content.find('[', pos);
            size_t arrEnd = content.find(']', arrStart);
            if (arrStart != std::string::npos && arrEnd != std::string::npos) {
                std::string arr = content.substr(arrStart + 1, arrEnd - arrStart - 1);
                // Parse comma-separated quoted date strings
                size_t i = 0;
                while (i < arr.size()) {
                    size_t quote1 = arr.find('"', i);
                    if (quote1 == std::string::npos) break;
                    size_t quote2 = arr.find('"', quote1 + 1);
                    if (quote2 == std::string::npos) break;
                    std::string dateStr = arr.substr(quote1 + 1, quote2 - quote1 - 1);
                    if (dateStr.size() == 8) {
                        uint32_t d = std::stoul(dateStr);
                        holidays.insert(d);
                    }
                    i = quote2 + 1;
                }
            }
        }
    }
    _grid->setHolidays(std::move(holidays));

    // B2: Set risk-free rate / curve on grid
    _grid->setRiskFreeRate(_riskFreeRate);
    if (!_rateCurve.empty()) {
        _grid->setRateCurve(_rateCurve);
    }

    WTSLogger::log_by_cat("om_fit", LL_INFO,
        "HftOptionStrategy grid created: product={} underlying={} holidays={}",
        _optionProduct, _underlyingCode, _grid->numHolidays());

    // R3: wire exchange strike-grid finders (quantbox absorption)
    wireStrikeFinders();
}

// ============================================================================
// wireStrikeFinders — R3: per-expiry strike-grid rules absorbed from
// quantbox optioncore StrikeFinders. CFFEX IO/MO/HO: monthly 50 / quarterly
// 100; DCE products: price-tiered 25/50/100. Rule of thumb for expiry type:
// the nearest two expiries are MONTHLY, the rest QUARTERLY.
// ============================================================================
void HftOptionStrategy::wireStrikeFinders()
{
    if (!_grid || _expiryConfigs.empty()) return;

    const bool useCffex = (_exchange == "CFFEX");
    const bool useDceTiered = (_exchange == "DCE");
    if (!useCffex && !useDceTiered) return;

    std::vector<uint32_t> exps;
    for (const auto& [exp, ec] : _expiryConfigs)
        if (ec.enable) exps.push_back(exp);
    std::sort(exps.begin(), exps.end());

    for (size_t i = 0; i < exps.size(); ++i) {
        auto type = (i < 2) ? wt_option::IStrikeFinder::MONTHLY
                            : wt_option::IStrikeFinder::QUARTERLY;
        if (useCffex)
            _grid->setStrikeFinder(exps[i],
                std::make_shared<wt_option::CffexIOStrikeFinder>(type));
        else
            _grid->setStrikeFinder(exps[i],
                std::make_shared<wt_option::DceMOStrikeFinder>(type));
        WTSLogger::log_by_cat("om_fit", LL_INFO,
            "StrikeFinder wired: exp={} type={}", exps[i],
            type == wt_option::IStrikeFinder::MONTHLY ? "MONTHLY" : "QUARTERLY");
    }
}

// ============================================================================
// setupPricer — create pricer (composite_mm or gammascalp) + OptionPricer2
// ============================================================================
void HftOptionStrategy::setupPricer()
{
    if (!_grid) return;

    // Create OptionRisk — hedge instruments auto-registered per expiry via getExpiryGreeks
    _risk = std::make_shared<wt_option::OptionRisk>(_grid);
    _grid->addListener(_risk.get());

    // Create OptionTradingGrid (middle layer)
    _otg = std::make_shared<wt_option::OptionTradingGrid>(_grid);
    _otg->setPositionRisk(_risk);
    _otg->setExchange(_exchange);
    // Wire executors through OTG → OTD
    _otg->setQuoteExecutor([this](const std::string& code, double bidP, uint32_t bidQ,
                                   double askP, uint32_t askQ) -> int32_t {
        return executeQuote(code, bidP, bidQ, askP, askQ);
    });
    _otg->setOrderExecutor([this](const std::string& code, bool isBuy,
                                   double price, uint32_t qty) -> int32_t {
        return executeOrder(code, isBuy, price, qty);
    });
    _otg->setCancelExecutor([this](const std::string& code) -> int32_t {
        return executeCancel(code);
    });
    _grid->addListener(_otg.get());  // OTG receives onAddOption/onAddExpiry
    _otg->setHftCtx(_ctx);

    // Formal production order gateway.  OQM never calls IHftStraCtx directly;
    // all exchange operations enter through this adapter after strategy-side
    // price-limit and issuance-registration policy.
    _orderGateway = std::make_shared<wt_option::OrderGateway>(
        wt_option::OrderGateway::Handlers{
            [this](const std::string& code, double bidP, uint32_t bidQ,
                   double askP, uint32_t askQ) {
                return executeQuoteIds(code, bidP, bidQ, askP, askQ);
            },
            [this](const std::string& code, bool isBuy,
                   double price, uint32_t qty) {
                // P1 audit fix: the buy_sell quote style routes EVERY market
                // quote through submitOrder -> this handler — with the
                // default Unknown tag, so the UI showed MM quotes as
                // "unknown".  The gateway's order leg is exclusively market
                // making (hedge/scanner orders bypass it), so tag MM.
                return executeOrderIds(code, isBuy, price, qty,
                                       wt_option::OrderTag::MM);
            },
            [this](uint32_t localid) -> bool {
                return executeCancel(localid);
            },
            [this](const std::string& code) -> uint32_t {
                return executeCancel(code);
            }
        });
    _otg->setOrderGateway(_orderGateway);
    _otg->setTimeFn([this]() {
        return _timeService.nowSeconds(_ctx);
    });

    _otg->setOptionOQMConfig(_optionOqmCfg);
    _otg->setFutureOQMConfig(_futureOqmCfg);
    _otg->setQuoteStatistics(&_quoteStats);

    // A2: pre-trade limit checker (RiskLimitsEx) — applied to every OQM at creation
    _otg->setPreTradeCheckFn(
        [this](const std::string& pcode, bool isBuy, double price, uint32_t& qty,
               int32_t curPos, std::string& reason) -> bool {
            auto rep = _riskLimitsEx.checkPreTrade(pcode, isBuy, price, qty, curPos, /*refPrice*/ 0.0);
            if (rep.result == wt_option::RiskLimitsEx::CheckResult::REJECT) {
                reason = rep.reason;
                return false;
            }
            if (rep.result == wt_option::RiskLimitsEx::CheckResult::WARN) {
                WTSLogger::log_by_cat("om_fit", LL_WARN,
                    "RiskLimits WARN {}: {}", pcode, rep.reason);
            }
            return true;
        });

    // B5: FIFO PnL matching mode for newly created trackers
    _otg->setFifoPnlMode(_fifoPnlMode);

    // Inject SessionInfo for QuoteStatistics (session-based time tracking)
    if (_sessionInfo)
        _quoteStats.setSessionInfo(_sessionInfo);
        _quoteStats.setPersistDir("generated");   // P1 batch-3.3

    // 2026-11-27: ensure the OQM counter dump directory exists — production
    // ran for days with it missing and every session-end dump failed silently.
    {
        std::error_code ec;
        std::filesystem::create_directories("outputs_option", ec);
        if (ec)
            WTSLogger::log_by_cat("om_fit", LL_WARN,
                "cannot create outputs_option/ ({}): OQM per-day counter dumps "
                "will fail", ec.message());
    }

    // Create shared theoretical pricer (OptionPricer2) — used by both strategies
    wt_option::OptionPricer2Config p2cfg;
    // P1-a: fitter mode. "async" (default) drives AsyncVolFitter; "sync"
    // re-enables the legacy PeriodicCurveFitter inside OptionPricer2 (used
    // for backtest determinism / fit debugging). The two chains are mutually
    // exclusive — only one path may mutate the curves.
    _volFitMode = "async";
    p2cfg.enable_fitter = false;
    p2cfg.use_parallel_for = cfgPtr_->has("use_parallel")
        ? cfgPtr_->getBoolean("use_parallel") : false;

    // Read fitter config from pricer.blackCalc.volCurve.fitter
    {
        WTSVariant* pCfg0 = cfgPtr_->get("pricer");
        if (!pCfg0) pCfg0 = cfgPtr_;
        WTSVariant* bcCfg0 = pCfg0->get("blackCalc");
        if (bcCfg0) {
            WTSVariant* vcCfg0 = bcCfg0->get("volCurve");
            if (vcCfg0) {
                WTSVariant* fitterCfg = vcCfg0->get("fitter");
                if (fitterCfg) {
                    // P1-a: mode switch (async default / sync legacy)
                    if (fitterCfg->has("mode")) {
                        std::string m = fitterCfg->getCString("mode");
                        if (m == "async" || m == "sync") {
                            _volFitMode = m;
                            p2cfg.enable_fitter = (m == "sync");
                        } else {
                            WTSLogger::log_by_cat("om_fit", LL_WARN,
                                "pricer.blackCalc.volCurve.fitter.mode '{}' invalid (use async|sync), defaulting to async",
                                m);
                        }
                    }
                    p2cfg.vol_fitting_start_time = fitterCfg->has("start_time")
                        ? fitterCfg->getDouble("start_time") : 0.0;
                    p2cfg.vol_fitting_end_time = fitterCfg->has("end_time")
                        ? fitterCfg->getDouble("end_time") : 86400.0;
                    p2cfg.vol_fitting_period = fitterCfg->has("period")
                        ? fitterCfg->getDouble("period") : 60.0;
                    p2cfg.vol_fitting_decay_window = fitterCfg->has("decay_window")
                        ? fitterCfg->getDouble("decay_window") : 300.0;
                    p2cfg.vol_fitting_threshold = fitterCfg->has("threshold")
                        ? fitterCfg->getDouble("threshold") : 0.0;
                    p2cfg.vol_fitting_point_count = fitterCfg->has("point_count")
                        ? fitterCfg->getInt32("point_count") : 15;
                    p2cfg.vol_fitting_to_all_expiries = fitterCfg->has("fit_all_expiries")
                        ? fitterCfg->getBoolean("fit_all_expiries") : false;
                    // P1-④ (audit 2026-11-18): periodic ATM re-anchor knobs.
                    p2cfg.atm_reanchor_period = fitterCfg->has("atm_reanchor_period")
                        ? fitterCfg->getDouble("atm_reanchor_period") : 300.0;
                    p2cfg.atm_reanchor_max_step = fitterCfg->has("atm_reanchor_max_step")
                        ? fitterCfg->getDouble("atm_reanchor_max_step") : 0.05;
                    WTSVariant* threshCfg = fitterCfg->get("good_points_thresh");
                    if (threshCfg && threshCfg->isArray()) {
                        for (uint32_t i = 0; i < threshCfg->size(); i++) {
                            WTSVariant* item = threshCfg->get(i);
                            if (item && item->has("days") && item->has("thresh")) {
                                p2cfg.vol_fitting_good_points_thresh[item->getInt32("days")] =
                                    item->getDouble("thresh");
                            }
                        }
                        // Semantic-mismatch warning (R3): need (readiness bar)
                        // and point_count (fit window) are independent knobs.
                        // A need > point_count bucket means the market must
                        // prove deeper than the window we actually fit —
                        // legal, but usually a config slip; say so once.
                        for (const auto& [days, thresh] : p2cfg.vol_fitting_good_points_thresh) {
                            if (thresh > p2cfg.vol_fitting_point_count) {
                                WTSLogger::log_by_cat("om_fit", LL_WARN,
                                    "VolFitter: good_points_thresh[{}d]={} > point_count={} — "
                                    "readiness bar above the fit window (legal, likely unintended)",
                                    days, thresh, p2cfg.vol_fitting_point_count);
                            }
                        }
                    }
                }
            }
        }
        p2cfg.trace_level = pCfg0->has("trace_level")
            ? pCfg0->getInt32("trace_level") : 0;
        p2cfg.fast_use_gamma_correction = pCfg0->has("fast_use_gamma_correction")
            ? pCfg0->getBoolean("fast_use_gamma_correction") : true;
        p2cfg.fast_full_reprice_forward_step = pCfg0->has("fast_full_reprice_forward_step")
            ? pCfg0->getDouble("fast_full_reprice_forward_step") : 0.0;

        // R2/2026-11-26: dual-curve design chosen by CONFIG —
        //   curve1 `type` = "gvv" | "power" (weight=1 pricing)
        //   curve2 `curve2_type` = "linear"  (weight=0 pricing)
        // NO runtime fallback: a curve the current weight requires must fit
        // or the expiry stays unpublished/not ready ("constant" retired).
        {
            WTSVariant* bc = pCfg0->get("blackCalc");
            WTSVariant* vc = bc ? bc->get("volCurve") : nullptr;
            if (vc) {
                if (vc->has("type")) {
                    std::string t = vc->getCString("type");
                    if (wt_option::isValidMainCurveType(t))
                        p2cfg.volcurve_type = t;
                    else
                        WTSLogger::log_by_cat("om_fit", LL_WARN,
                            "pricer.blackCalc.volCurve.type '{}' invalid (use gvv|power)", t);
                }
                // P1 (2026-11-18): WLS wing-weight decay — same key as the fit.
                p2cfg.volcurve_beta = vc->has("beta") ? vc->getDouble("beta") : 0.0;
                // Audit 11-22 (round 3): alpha search-range override (quantbox
                // parity; <0 keeps the GvvVolCurve::Config default range).
                p2cfg.volcurve_alpha_dn = vc->has("alpha_dn") ? vc->getDouble("alpha_dn") : -1.0;
                p2cfg.volcurve_alpha_up = vc->has("alpha_up") ? vc->getDouble("alpha_up") : -1.0;
                if (vc->has("curve2_type")) {
                    std::string t = vc->getCString("curve2_type");
                    if (wt_option::isValidCurve2Type(t))
                        p2cfg.curve2_type = t;
                    else
                        WTSLogger::log_by_cat("om_fit", LL_WARN,
                            "pricer.blackCalc.volCurve.curve2_type '{}' invalid (use linear)", t);
                }
                // P2 startup protection + P1 freshness (2026-11-26): see
                // OptionPricer2Config for semantics.
                p2cfg.volcurve_startup_confirm_versions =
                    vc->has("startup_confirm_versions")
                        ? vc->getInt32("startup_confirm_versions") : 2;
                p2cfg.volcurve_max_age =
                    vc->has("max_age") ? vc->getDouble("max_age") : 900.0;
            }
        }
    }

    auto pricer2 = std::make_shared<wt_option::OptionPricer2>(p2cfg, _grid.get(), _risk.get());
    _blackPricer = pricer2;
    _asyncVolFitter.setCurveType(p2cfg.volcurve_type);
    _asyncVolFitter.setCurve2Type(p2cfg.curve2_type);
    _asyncVolFitter.setDecayWindow(p2cfg.vol_fitting_decay_window);
    _asyncVolFitter.setBeta(p2cfg.volcurve_beta);
    _asyncVolFitter.setAlphaRange(p2cfg.volcurve_alpha_dn, p2cfg.volcurve_alpha_up);

    // Read pricer config from nested section
    WTSVariant* pCfg = cfgPtr_->get("pricer");
    if (!pCfg) pCfg = cfgPtr_;  // backward compat

    // Vol curve config (read from pricer.blackCalc.volCurve)
    double fitInterval = 60.0;
    {
        WTSVariant* bcCfg = pCfg->get("blackCalc");
        if (bcCfg) {
            WTSVariant* vcCfg = bcCfg->get("volCurve");
            if (vcCfg) {
                fitInterval = vcCfg->has("fitter") && vcCfg->get("fitter")->has("period")
                    ? vcCfg->get("fitter")->getDouble("period") : 60.0;
            }
        }
    }

    // === Pluggable pricer factory ===
    if (_pricerMode == wt_option::OptionPricerMode::GammaScalp) {
        // --- Gamma Scalping pricer ---
        _gammaPricer = std::make_shared<wt_option::GammaScalpOptionPricer>();
        _gammaPricer->setTheoreticalPricer(pricer2);
        _gammaPricer->setOptionRisk(_risk);

        // Wire order execution for dynamic hedging
        _gammaPricer->setOrderSender([this](const std::string& code, bool isBuy,
                                             double price, int32_t qty) {
            // Gamma-hedge leg — same attribution as the delta hedger.
            return executeOrderIds(code, isBuy, price, static_cast<uint32_t>(qty),
                                   wt_option::OrderTag::Hedge);
        });
        _gammaPricer->setTimeProvider([this]() {
            return _timeService.nowSeconds(_ctx);
        });

        // Wire fill price provider for trade shock back-away
        // (returns 0 = disabled; CompositeOptionPricer has its own back-away via setInstrumentLastBuy/Sell)
        _gammaPricer->setFillPriceProvider([](const std::string&, bool) -> double { return 0; });

        // Read gammascalp config
        wt_option::GammaScalpConfig gsCfg;
        WTSVariant* gsCfgNode = cfgPtr_->get("gammascalp");
        if (gsCfgNode) {
            gsCfg.enable = gsCfgNode->has("enable") ? gsCfgNode->getBoolean("enable") : true;
            gsCfg.targetGamma = gsCfgNode->has("targetGamma") ? gsCfgNode->getDouble("targetGamma") : 1000.0;
            gsCfg.hedgeThresholdRisk = gsCfgNode->has("hedgeThresholdRisk") ? gsCfgNode->getDouble("hedgeThresholdRisk") : 10.0;
            gsCfg.transactionCost = gsCfgNode->has("transactionCost") ? gsCfgNode->getDouble("transactionCost") : 0.0005;
            gsCfg.impliedVolatility = gsCfgNode->has("impliedVolatility") ? gsCfgNode->getDouble("impliedVolatility") : 0.20;
            gsCfg.maxOrderSize = gsCfgNode->has("maxOrderSize") ? gsCfgNode->getInt32("maxOrderSize") : 10;
            gsCfg.deltaMin = gsCfgNode->has("deltaMin") ? gsCfgNode->getDouble("deltaMin") : 0.1;
            gsCfg.deltaMax = gsCfgNode->has("deltaMax") ? gsCfgNode->getDouble("deltaMax") : 0.9;
            gsCfg.spreadFut = gsCfgNode->has("spreadFut") ? gsCfgNode->getDouble("spreadFut") : 0.0002;
            gsCfg.spreadVol = gsCfgNode->has("spreadVol") ? gsCfgNode->getDouble("spreadVol") : 0.005;
            gsCfg.minSpread = gsCfgNode->has("minSpread") ? gsCfgNode->getDouble("minSpread") : 0.0005;
            gsCfg.shockTicks = gsCfgNode->has("shockTicks") ? gsCfgNode->getInt32("shockTicks") : 2;
        }

        for (const auto& [exp, ec] : _expiryConfigs) {
            if (ec.enable) {
                _gammaPricer->setExpiryConfig(exp, gsCfg);
            }
        }

        _pricer = _gammaPricer;
        _compositePricer = nullptr;

        WTSLogger::log_by_cat("om_fit", LL_INFO,
            "HftOptionStrategy: gammascalp pricer created");
    } else {
        // --- CompositeOptionPricer (default: market making) ---
        wt_option::CompositeOptionPricerConfig copCfg;
        copCfg.slow_compute_interval = _configLoad.values.slowComputeInterval;
        copCfg.wgt_vegaflow      = pCfg->has("wgt_vegaflow") ? pCfg->getDouble("wgt_vegaflow") :
            (pCfg->has("alpha") ? pCfg->get("alpha")->getDouble("wgt_vegaflow") : 0.0);
        copCfg.wgt_frontfut_skew = pCfg->has("wgt_frontfut_skew") ? pCfg->getDouble("wgt_frontfut_skew") :
            (pCfg->has("alpha") ? pCfg->get("alpha")->getDouble("wgt_frontfut_skew") : 0.0);
        copCfg.wgt_deltaflow     = pCfg->has("wgt_deltaflow") ? pCfg->getDouble("wgt_deltaflow") :
            (pCfg->has("alpha") ? pCfg->get("alpha")->getDouble("wgt_deltaflow") : 0.0);
        copCfg.wgt_atmsig        = pCfg->has("wgt_atmsig") ? pCfg->getDouble("wgt_atmsig") :
            (pCfg->has("alpha") ? pCfg->get("alpha")->getDouble("wgt_atmsig") : 0.0);
        copCfg.wgt_rollema       = pCfg->has("wgt_rollema") ? pCfg->getDouble("wgt_rollema") :
            (pCfg->has("alpha") ? pCfg->get("alpha")->getDouble("wgt_rollema") : 0.0);
        // P1 (2026-11-18): per-expiry net-delta quote skew (0 = disabled).
        copCfg.wgt_exp_ddelta    = pCfg->has("wgt_exp_ddelta") ? pCfg->getDouble("wgt_exp_ddelta") :
            (pCfg->has("alpha") ? pCfg->get("alpha")->getDouble("wgt_exp_ddelta") : 0.0);
        // P1 batch-3.2: AS fill-intensity adaptive spread (default off).
        _intensityEnable = pCfg->has("intensity_enable") ? pCfg->getBoolean("intensity_enable") : false;

        // ---- Explicit alpha architecture (alpha-dimension-design-revision-
        // ---- 20261204.md P1).  Resolve alpha.mode BEFORE constructing the
        // pricer: auto resolution needs to know whether a signals.alpha
        // section exists, and only the strategy config knows that.
        {
            const bool hasAlphaCfg = pCfg->has("alpha");
            WTSVariant* alphaCfg = hasAlphaCfg ? pCfg->get("alpha") : nullptr;
            // signals.alpha section present (any entries, enabled or not)?
            bool hasAlphaSignalsSection = false;
            {
                WTSVariant* sc = cfgPtr_->get("signals");
                WTSVariant* arr = sc ? sc->get("alpha") : nullptr;
                hasAlphaSignalsSection = arr && arr->isArray() && arr->size() > 0;
            }

            int modeInt = 0;   // 0 = auto
            bool explicitMode = false;
            if (alphaCfg && alphaCfg->has("mode")) {
                auto am = wt_option::AlphaMode::Off;
                if (wt_option::parseAlphaMode(alphaCfg->getCString("mode"), am)) {
                    modeInt = static_cast<int>(am);
                    explicitMode = true;
                } else {
                    WTSLogger::log_by_cat("om_fit", LL_ERROR,
                        "alpha.mode '{}' is not off|signals|legacy — treating as off",
                        alphaCfg->getCString("mode"));
                    modeInt = static_cast<int>(wt_option::AlphaMode::Off);
                    explicitMode = true;
                }
            } else {
                modeInt = static_cast<int>(
                    wt_option::resolveAlphaMode(0, hasAlphaSignalsSection));
            }

            // Config-surface conflict guard: legacy wgt_* and signal weights
            // are two disjoint alpha knobs; when both appear we warn loudly
            // so the silent-fallback trap cannot recur unnoticed.
            if (wt_option::resolveAlphaMode(modeInt, hasAlphaSignalsSection)
                    == wt_option::AlphaMode::Legacy && hasAlphaSignalsSection) {
                WTSLogger::log_by_cat("om_fit", LL_WARN,
                    "alpha.mode=legacy while a signals.alpha section exists — "
                    "signal weights are ignored and the hardcoded fallback "
                    "alpha (top-level wgt_*) drives the quote center");
            }
            if (!explicitMode) {
                WTSLogger::log_by_cat("om_fit", LL_WARN,
                    "alpha.mode not set — resolved to {} ({}); set alpha.mode "
                    "explicitly (off|signals|legacy)",
                    wt_option::alphaModeName(wt_option::resolveAlphaMode(modeInt, hasAlphaSignalsSection)),
                    hasAlphaSignalsSection ? "signals.alpha section found" : "no signals.alpha section");
            }

            copCfg.alpha_mode = modeInt;

            // Per-channel backstop caps in price units (0 = disabled).
            if (alphaCfg) {
                WTSVariant* caps = alphaCfg->get("caps");
                if (caps) {
                    copCfg.alpha_cap_vega_price  = caps->getDouble("vega_max_price");
                    copCfg.alpha_cap_delta_price = caps->getDouble("delta_max_price");
                    copCfg.alpha_cap_total_price = caps->getDouble("total_max_price");
                }
            }
            WTSLogger::log_by_cat("om_fit", LL_INFO,
                "Alpha mode: {} (caps price vega={} delta={} total={})",
                wt_option::alphaModeName(wt_option::resolveAlphaMode(modeInt, hasAlphaSignalsSection)),
                copCfg.alpha_cap_vega_price, copCfg.alpha_cap_delta_price,
                copCfg.alpha_cap_total_price);
        }

        copCfg.sticky_base       = pCfg->has("sticky_base") ? pCfg->getDouble("sticky_base") :
            (pCfg->has("quoting") ? pCfg->get("quoting")->getDouble("sticky_base") : 0.5);
        copCfg.improve_retreat_ratio = pCfg->has("improve_retreat_ratio") ? pCfg->getDouble("improve_retreat_ratio") :
            (pCfg->has("quoting") ? pCfg->get("quoting")->getDouble("improve_retreat_ratio") : 3.0);

        // Hedge ratios and lambda params (P0-D fix)
        copCfg.hedge_ratio_delta = pCfg->has("hedge_ratio_delta") ? pCfg->getDouble("hedge_ratio_delta") : 0.0;
        copCfg.hedge_ratio_vega  = pCfg->has("hedge_ratio_vega")  ? pCfg->getDouble("hedge_ratio_vega")  : 0.0;
        copCfg.lambda_vega_decay = pCfg->has("lambda_vega_decay") ? pCfg->getDouble("lambda_vega_decay") : 0.0;
        copCfg.lambda_vega_wing  = pCfg->has("lambda_vega_wing")  ? pCfg->getDouble("lambda_vega_wing")  : 0.0;

        // v3 risk-shift params (analysis/quote-shift-design-proposal-v3.md).
        // risk_prem_opt / risk_prem_vega align the risk tolerances to the
        //品种限位 (max_delta / max_vega) so normRisk sits at ±1 at the limit;
        // the L3 quadratic shift + soft-limit size shrink hang off the same
        // normalization.
        copCfg.risk_prem_opt     = pCfg->has("risk_prem_opt") ? pCfg->getDouble("risk_prem_opt") : 0.0;
        copCfg.risk_prem_vega    = pCfg->has("risk_prem_vega") ? pCfg->getDouble("risk_prem_vega") : 0.0;
        copCfg.risk_shift_distort_delta = pCfg->has("risk_shift_distort_delta") ? pCfg->getDouble("risk_shift_distort_delta") : 0.0;
        copCfg.risk_shift_max_delta     = pCfg->has("risk_shift_max_delta") ? pCfg->getDouble("risk_shift_max_delta") : 0.0;
        copCfg.risk_shift_distort_vega  = pCfg->has("risk_shift_distort_vega") ? pCfg->getDouble("risk_shift_distort_vega") : 0.0;
        copCfg.risk_shift_max_vega      = pCfg->has("risk_shift_max_vega") ? pCfg->getDouble("risk_shift_max_vega") : 0.0;
        // 2026-11-25 follow-up: vol-space vega shift (preferred when set).
        copCfg.risk_shift_distort_vega_vol = pCfg->has("risk_shift_distort_vega_vol") ? pCfg->getDouble("risk_shift_distort_vega_vol") : 0.0;
        copCfg.risk_shift_max_vega_vol     = pCfg->has("risk_shift_max_vega_vol") ? pCfg->getDouble("risk_shift_max_vega_vol") : 0.0;
        copCfg.risk_shrink_start = pCfg->has("risk_shrink_start") ? pCfg->getDouble("risk_shrink_start") : 1.0;
        copCfg.enable_teenie_pricing = pCfg->has("enable_teenie_pricing") ? pCfg->getBoolean("enable_teenie_pricing") : false;
        // v3-P1: depth gate (0 = off)
        copCfg.min_market_depth_qty = pCfg->has("min_market_depth_qty") ? pCfg->getDouble("min_market_depth_qty") : 0.0;

        // v3-GARCH-lite: second ATM-vol anchor (borrow plan §1). weight=0 = off.
        _garchWeight = pCfg->has("garch_weight") ? pCfg->getDouble("garch_weight") : 0.0;
        if (_garchWeight > 0) {
            wt_option::GarchLiteEstimator::Config gc;
            gc.sampleSec = 60.0;
            _garchEstimator.configure(gc);
            WTSLogger::log_by_cat("om_fit", LL_INFO,
                "GARCH-lite ATM-vol anchor enabled (weight={})", _garchWeight);
        }
        // Sync to the hot-param fallback members so applyHotParams (empty hot
        // set) re-asserts the config values instead of zeroing them.
        _riskShiftDistortDelta = copCfg.risk_shift_distort_delta;
        _riskShiftMaxDelta     = copCfg.risk_shift_max_delta;
        _riskShiftDistortVega  = copCfg.risk_shift_distort_vega;
        _riskShiftMaxVega      = copCfg.risk_shift_max_vega;
        _riskShrinkStart       = copCfg.risk_shrink_start;
        _riskShiftDistortVegaVol = copCfg.risk_shift_distort_vega_vol;
        _riskShiftMaxVegaVol     = copCfg.risk_shift_max_vega_vol;

        // GVV blend weight
        {
            WTSVariant* bcCfg = pCfg->get("blackCalc");
            if (bcCfg) {
                WTSVariant* vcCfg = bcCfg->get("volCurve");
                if (vcCfg) {
                    copCfg.volcurve_weight = vcCfg->has("volcurve_weight")
                        ? vcCfg->getDouble("volcurve_weight") : 0.0;
                }
            }
        }

        _compositePricer = std::make_shared<wt_option::CompositeOptionPricer>(copCfg, _grid.get(), _risk.get());
        _compositePricer->setBlackPricer(pricer2);
        _compositePricer->setFitInterval(fitInterval);

        // Configure expiry risk from _expiryConfigs
        for (const auto& [exp, ec] : _expiryConfigs) {
            // Batch 2 (hot-params-alignment-plan §A/P0-1): ONE canonical
            // hot-aware push (config baseline at init — the hot maps are
            // empty until replay re-pushes through applyHotParams).  This
            // replaces the five individual setters whose divergent paths let
            // EXPIRYENABLE on reset operator-tuned sprd values (11-27 P0-1).
            pushExpiryHotAware(exp, ec.enable);
            if (ec.volcurve_weight >= 0.0)
                _compositePricer->setGvvWeightPerExpiry(exp, ec.volcurve_weight);
        }

        _pricer = _compositePricer;
        _gammaPricer = nullptr;
    }

    // Common per-expiry setup (shared by both pricer types)
    auto hedgeMultiplier = [this](const std::string& code) -> double {
        if (_ctx && !code.empty()) {
            auto ci = CodeHelper::extractStdCode(code.c_str(), nullptr);
            std::string prodKey = fmt::format("{}.{}", ci._exchg, ci._product);
            WTSCommodityInfo* cinfo = _ctx->stra_get_comminfo(prodKey.c_str());
            if (cinfo && cinfo->getVolScale() > 0)
                return cinfo->getVolScale();
        }
        return 1.0;
    };

    for (const auto& [exp, ec] : _expiryConfigs) {
        // Per-expiry underlying code registration.
        // P2/G3: an EXPLICIT expiries[].underlyingCode is exclusive — the
        // global underlying tick no longer overwrites this expiry's price.
        // An empty per-expiry code falls back to the global underlying.
        if (!ec.underlyingCode.empty()) {
            _grid->setExpiryOwnUnderlying(exp, ec.underlyingCode);
        } else if (!_underlyingCode.empty()) {
            _grid->setExpiryUnderlying(exp, _underlyingCode);
        }
        // P0-4: register forward-calculation config; ExpiryData is created
        // lazily on the first tick, so direct application at on_init time
        // used to be silently dropped.  The grid applies it on creation.
        // P1 (2026-11-18): min_strikes_for_synthetic < 0 links the synthetic-
        // forward gate to the vol-fit good-points gate (table passed along),
        // so both quality thresholds share one parameter.
        _grid->setExpiryForwardConfig(exp, ec.include_future,
                                      ec.min_strikes_for_synthetic,
                                      p2cfg.vol_fitting_good_points_thresh);
        if (ec.min_strikes_for_synthetic < 0)
            WTSLogger::log_by_cat("om_fit", LL_INFO,
                "Expiry {} min_strikes linked to vol-fit good-points gate", exp);
        // Hedge override
        std::string hedgeCode = ec.hedgeCode.empty()
            ? (ec.underlyingCode.empty() ? _underlyingCode : ec.underlyingCode)
            : ec.hedgeCode;
        if (!hedgeCode.empty()) {
            _otg->setHedgeOverride(exp, hedgeCode);
            // B18 primary hedge: register with the real multiplier before
            // OptionExpiryGreeks auto-registers the same code with 1.0.
            _risk->registerHedgeInstrument(hedgeCode, exp, hedgeMultiplier(hedgeCode));
            // P1 (2026-11-18): build the multi-leg table — one exclusive leg
            // per enabled expiry, each hedging its own month future.
            if (ec.enable)
                _hedgeLegs.push_back({exp, hedgeCode});
        }
        // B14: Register secondary hedge instruments with OptionRisk
        for (const auto& shc : ec.secondaryHedgeCodes) {
            // B18 fix: pass the real contract multiplier (was hardcoded 1.0,
            // breaking unit consistency vs option greeks scaled by volScale)
            double mult = hedgeMultiplier(shc);
            _risk->registerHedgeInstrument(shc, exp, mult);
            WTSLogger::log_by_cat("om_fit", LL_INFO,
                "Secondary hedge registered: {} for expiry {} (mult={})", shc, exp, mult);
        }
    }

    // P1 (2026-11-18): shared portfolio hedge legs (CZCE-style: one future
    // hedging several series). Registered with shared=true — counted once at
    // portfolio level, attributed to NO expiry. Only the FIRST is wired as
    // the residual leg (v1); extras are logged and ignored for the residual.
    if (cfgPtr_ && cfgPtr_->has("shared_hedge_codes")) {
        WTSVariant* shc = cfgPtr_->get("shared_hedge_codes");
        if (shc && shc->isArray()) {
            for (uint32_t i = 0; i < shc->size(); ++i) {
                std::string code = shc->get(i)->asString();
                if (code.empty()) continue;
                _risk->registerHedgeInstrument(code, 0, hedgeMultiplier(code), true);
                _hedgeCodes.insert(code);
                if (_sharedHedgeCode.empty()) {
                    _sharedHedgeCode = code;
                } else {
                    WTSLogger::log_by_cat("om_fit", LL_WARN,
                        "shared_hedge_codes: {} registered but only the first ({}) "
                        "is wired as the residual leg (v1)", code, _sharedHedgeCode);
                }
            }
        }
    }

    // R10: resolve the primary hedge code = first enabled expiry's hedge
    for (const auto& [exp, ec] : _expiryConfigs) {
        if (!ec.enable) continue;
        std::string ul = ec.underlyingCode.empty() ? _underlyingCode : ec.underlyingCode;
        _primaryHedgeCode = ec.hedgeCode.empty() ? ul : ec.hedgeCode;
        break;
    }

    _grid->setOptionPricer(_pricer);
    // Only CompositeOptionPricer needs grid events (onAddOption/onComputeValuesCompleted)
    if (_compositePricer) {
        _grid->addListener(_compositePricer.get());
    }

    WTSLogger::log_by_cat("om_fit", LL_INFO,
        "HftOptionStrategy pricer+risk+OTG created (type={})", _pricerType);
}

// ============================================================================
// setupCTG — create ControllableTradingGrid + wire executors
// ============================================================================
void HftOptionStrategy::setupCTG()
{
    if (!_grid) return;

    _traderCtx = std::make_shared<wt_option::OptionTraderContext>();
    _traderCtx->enabled = false; // Enable on channel ready
    _traderCtx->panicked = false;
    // getTime → seconds-of-day (WT: HHMM + SSmmm). Used by CTG's TPS limiter,
    // which compares against a 1.0-second window, so it must be in seconds.
    _traderCtx->getTimeFn = [this]() {
        return _ctx ? _timeService.nowSeconds(_ctx) : 0.0;
    };

    _ctg = std::make_shared<wt_option::ControllableTradingGrid>(_grid, _traderCtx);
    _ctg->setOTG(_otg.get());
    _ctg->setMaxTransactionsPerSec(_maxTPS);

    // P1 batch-4.2: whole-batch pre-send validation (default disabled).
    // Config lives in the `pricer` section alongside the other risk knobs.
    {
        wt_option::BatchValidateConfig bvc;
        WTSVariant* pPr = cfgPtr_ ? cfgPtr_->get("pricer") : nullptr;
        WTSVariant* pBv = pPr ? pPr->get("batch_validate") : nullptr;
        if (pBv) {
            bvc.enable = pBv->getBoolean("enable");
            bvc.maxExpDeltaAdd = pBv->getDouble("max_exp_delta_add");
            bvc.maxExpShortAdd = pBv->getUInt32("max_exp_short_add");
            bvc.maxPortfolioDelta = pBv->getDouble("max_portfolio_delta");
        }
        // P1 batch-6.0: analysis sidecars (default on; cheap: one CSV row/min).
    {
        WTSVariant* pAn = cfgPtr_ ? cfgPtr_->get("analysis") : nullptr;
        _analysisEnable = pAn ? (pAn->has("enable") ? pAn->getBoolean("enable") : true) : true;
        const double interval = pAn && pAn->has("interval_sec") ? pAn->getDouble("interval_sec") : 60.0;
        _analysisRecorder = wt_option::AnalysisRecorder(interval > 0 ? interval : 60.0);
        // P1 follow-up (audit #5): analysis.outputDir aligns with
        // optionValueWriter.outputDir — one place controls every CSV the
        // strategy writes (both recorders + counter sidecars).
        const std::string aDir = (pAn && pAn->has("outputDir"))
            ? pAn->getCString("outputDir") : "generated";
        _analysisRecorder.setDir(aDir);
        // P1 batch-6.5: replayable quote stream (0 = off — ~70MB/day at 1s).
        const double qsSec = pAn && pAn->has("qstream_sec") ? pAn->getDouble("qstream_sec") : 0.0;
        _qstreamRecorder = wt_option::QstreamRecorder(qsSec);
        _qstreamRecorder.setDir(aDir);
    }

    auto validator = std::make_shared<wt_option::BatchQuoteValidator>(
            bvc, [this]() { return _risk ? _risk->totalDelta() : 0.0; });
        _ctg->setBatchValidator(validator);
        if (bvc.enable)
            WTSLogger::log_by_cat("om_quote", LL_INFO,
                "BatchValidate: enable=true expDeltaAdd={} expShortAdd={} pfDelta={}",
                bvc.maxExpDeltaAdd, bvc.maxExpShortAdd, bvc.maxPortfolioDelta);
    }
    // Market-readiness needs no CTG-side filter: the pricer marks options
    // priced=false while an expiry has no accepted fit (ExpiryData::isFitReady),
    // and refresh() already gates quoting on od->values(0).isPriced().

    // Wire executors to IHftStraCtx
    _ctg->setQuoteExecutor([this](const std::string& code, double bidP, uint32_t bidQ,
                                   double askP, uint32_t askQ) -> int32_t {
        return executeQuote(code, bidP, bidQ, askP, askQ);
    });

    _ctg->setOrderExecutor([this](const std::string& code, bool isBuy,
                                   double price, uint32_t qty) -> int32_t {
        return executeOrder(code, isBuy, price, qty);
    });

    _ctg->setCancelExecutor([this](const std::string& code) -> int32_t {
        return executeCancel(code);
    });

    // R8: mid-day stop/resume flows through the unified state machine
    _ctg->setSessionStopCallback([this](bool stopped) {
        if (stopped) {
            setState(wt_option::TradingStateType::SessionStopped, "session_stop");
        } else if (_tstate.type != wt_option::TradingStateType::Panic
                   && _tstate.type != wt_option::TradingStateType::Disabled) {
            // P1-e: session resume must neither downgrade Recovering to
            // Normal before the underlying gate clears, nor clear a risk
            // panic.
            // P1 (2026-11-18): a resume landing on Normal must also activate
            // trading (enableAll) — previously only the recovery path did so
            // (:1559). A process started during the lunch break resumed via
            // this branch with all OQMs still inactive, and quoting never
            // started (silent 0-order incident, 2026-11-18 13:31).
            const auto resumeState = _tstate.underlyingReady
                ? wt_option::TradingStateType::Normal
                : wt_option::TradingStateType::Recovering;
            if (resumeState == wt_option::TradingStateType::Normal && _otg)
                _otg->enableAll();
            setState(resumeState, "session_resume");
        }
    });

    // Wire PositionGuard/PositionOffsetMgr/RiskFilterChain to each OQM.
    // Build per-instrument RiskFilterChains from config (replaces hardcoded defaults).
    auto buildFilterChain = [this](const RiskFilterConfig& cfg) -> wt_option::RiskFilterChainPtr {
        if (!cfg.enabled) return nullptr;
        auto chain = std::make_shared<wt_option::RiskFilterChain>();
        chain->add(std::make_unique<wt_option::MaxOrderSizeFilter>(
            cfg.max_order_size, cfg.max_order_size_reject));
        chain->add(std::make_unique<wt_option::MinSellPriceFilter>(cfg.min_sell_price));
        if (cfg.max_position > 0) {
            chain->add(std::make_unique<wt_option::MaxPositionFilter>(
                cfg.max_position,
                static_cast<wt_option::MaxPositionFilter::Mode>(cfg.max_position_mode)));
        }
        chain->add(std::make_unique<wt_option::MaxCancelFilter>(
            cfg.max_cancel_soft, cfg.max_cancel_hard));
        chain->add(std::make_unique<wt_option::MaxNewOrdersFilter>(
            cfg.max_new_orders_hard_flat, cfg.max_new_orders_reject));

        // B3: short call/put aggregate limit (options only — the future chain
        // is built with right_flag=N/A and this filter no-ops there anyway;
        // we simply don't add it to the future chain for clarity)
        if (&cfg == &_optionFilterCfg &&
            (_riskLimitsEx.maxShortCallPerSymbol > 0 || _riskLimitsEx.maxShortPutPerSymbol > 0)) {
            auto provider = [this](bool isCall) -> int32_t {
                int32_t shorts = 0;
                if (!_grid) return 0;
                for (const auto& od : _grid->getAllOptions()) {
                    if (!od) continue;
                    bool c = (od->getRight() == wt_option::OR_Call);
                    if (c != isCall) continue;
                    int32_t p = static_cast<int32_t>(od->getPosition());
                    if (p < 0) shorts += -p;
                }
                return shorts;
            };
            chain->add(std::make_unique<wt_option::OptionsShortLimitFilter>(
                _riskLimitsEx.maxShortCallPerSymbol,
                _riskLimitsEx.maxShortPutPerSymbol, provider));
            WTSLogger::log_by_cat("om_quote", LL_INFO,
                "RiskFilterChain: OptionsShortLimit added (call<={}, put<={})",
                _riskLimitsEx.maxShortCallPerSymbol, _riskLimitsEx.maxShortPutPerSymbol);
        }

        // P1 batch-4.4: per-expiry daily opening cap (options only).
        if (&cfg == &_optionFilterCfg && cfg.max_open_per_expiry_day > 0) {
            auto expProvider = [this](const std::string& code, uint32_t& exp) -> bool {
                if (!_grid) return false;
                auto od = _grid->get(code);
                if (!od) return false;
                exp = od->getExpiry();
                return true;
            };
            auto openedProvider = [this](uint32_t exp) -> int64_t {
                auto it = _dailyOpenByExp.find(exp);
                return it == _dailyOpenByExp.end() ? 0 : it->second;
            };
            chain->add(std::make_unique<wt_option::MaxOpenOffsetFilter>(
                cfg.max_open_per_expiry_day, expProvider, openedProvider));
            WTSLogger::log_by_cat("om_quote", LL_INFO,
                "RiskFilterChain: MaxOpenOffset added (limit={}/exp/day)",
                cfg.max_open_per_expiry_day);
        }
        return chain;
    };
    _optionFilterChain = buildFilterChain(_optionFilterCfg);
    _futureFilterChain = buildFilterChain(_futureFilterCfg);

    if (_optionFilterCfg.enabled || _futureFilterCfg.enabled) {
        WTSLogger::log_by_cat("om_quote", LL_INFO,
            "RiskFilterChain: option={} (filters={}), future={} (filters={})",
            _optionFilterCfg.enabled, _optionFilterChain ? _optionFilterChain->size() : 0,
            _futureFilterCfg.enabled, _futureFilterChain ? _futureFilterChain->size() : 0);
    }

    if (_otg) {
        // R-P0: keep the dependencies on OTG so contracts discovered later via
        // ticks receive the same filter/guard/offset wiring at creation time.
        _otg->setOptionRiskFilterChain(_optionFilterChain);
        _otg->setFutureRiskFilterChain(_futureFilterChain);
        _otg->setPositionGuardLookup([this](const std::string& code) -> wt_option::PositionGuardPtr {
            auto it = _positionGuards.find(code);
            return it != _positionGuards.end() ? it->second : nullptr;
        });
        _otg->setPositionOffsetLookup([this](const std::string& code) -> wt_option::PositionOffsetMgrPtr {
            auto it = _positionOffsets.find(code);
            return it != _positionOffsets.end() ? it->second : nullptr;
        });
        _otg->setOrderIssuedFn([this](const std::string& code, bool isBuy,
                                      double px, uint32_t qty, uint32_t localid) {
            // OQM normally sends via IHftStraCtx directly; mirror every issued
            // localid into the same registry as Strategy orders.
            registerIssuedOrderIds(code, {localid}, px, qty, isBuy);
        });

        for (const auto& pair : _otg->getAllUnderlyingTradingData()) {
            auto utd = pair.second;
            if (utd && utd->getQuoteManager()) {
                auto git = _positionGuards.find(pair.first);
                if (git != _positionGuards.end())
                    utd->getQuoteManager()->setPositionGuard(git->second);
                auto oit = _positionOffsets.find(pair.first);
                if (oit != _positionOffsets.end())
                    utd->getQuoteManager()->setPositionOffsetMgr(oit->second);
                if (_futureFilterChain)
                    utd->getQuoteManager()->setRiskFilterChain(_futureFilterChain);
            }
        }
        // Also wire option OTDs
        for (const auto& od : _grid->getAllOptions()) {
            if (!od) continue;
            auto otd = od->getTradingData();
            if (otd && otd->getQuoteManager()) {
                auto git = _positionGuards.find(od->getCode());
                if (git != _positionGuards.end())
                    otd->getQuoteManager()->setPositionGuard(git->second);
                auto oit = _positionOffsets.find(od->getCode());
                if (oit != _positionOffsets.end())
                    otd->getQuoteManager()->setPositionOffsetMgr(oit->second);
                if (_optionFilterChain)
                    otd->getQuoteManager()->setRiskFilterChain(_optionFilterChain);
            }
        }
    }

    // B17 fix: give PositionGuards a clock — without it the cooldown never
    // worked (now==0) and every breach re-alerted / re-disabled instantly
    for (auto& [gcode, guard] : _positionGuards) {
        if (guard)
            guard->setGetTimeFn([this]() { return _ctx ? _timeService.nowSeconds(_ctx) : 0.0; });
    }

    // B11: position source for OTD::getPosition() (QM_CLOSE / auto-close).
    // Reads the strategy's worker-thread-owned position map; all consumers
    // run on the same worker thread, so this is race-free.
    if (_otg) {
        _otg->setPositionSourceFn([this](const std::string& pcode) -> int32_t {
            return static_cast<int32_t>(_positionBook.net(pcode));
        });
    }

    WTSLogger::log_by_cat("om_quote", LL_INFO, "HftOptionStrategy CTG created, tps={}", _maxTPS);
}

// ============================================================================
// setupAsyncCallbacks — wire async processor to grid/CTG
// ============================================================================
void HftOptionStrategy::setupAsyncCallbacks()
{
    wt_option::AsyncCallbacks cbs;

    // Per-code tick: route to hedge UTD or grid (worker thread)
    cbs.on_tick = [this](const std::string& code, const wt_option::TickData& tick) {
        bool isUnderlying = (code == _underlyingCode);
        bool isHedge = false;
        if (_otg) {
            auto utd = _otg->getUnderlyingTradingData(code);
            if (utd) {
                // P1 UI: pass book sizes for the futures-leg card
                utd->setMarket(tick.bid, tick.ask, tick.bidQty, tick.askQty, tick.updateTime);
                isHedge = true;
            }
        }
        // Check if this code is a per-expiry underlying (multi-series scenario)
        // If so, forward to grid for per-expiry price routing
        bool isPerExpiryUnderlying = _grid && _grid->isExpiryUnderlying(code);

        // Forward to grid: underlying OR per-expiry underlying OR option tick
        // (hedge-only ticks that are NOT per-expiry underlyings are not forwarded)
        if (!isHedge || isUnderlying || isPerExpiryUnderlying) {
            if (_grid) {
                wt_option::OptionGrid::TickDataRef ref;
                ref.price = tick.price;
                ref.bid = tick.bid;
                ref.ask = tick.ask;
                ref.bidQty = tick.bidQty;
                ref.askQty = tick.askQty;
                ref.expireDate = tick.expireDate;  // B28: exact expiry backfill
                ref.actionTime = tick.actionTime;
                ref.updateTime = tick.updateTime;
                // P1 follow-up: five-level book pass-through
                static_assert(std::extent<decltype(ref.bidPrices)>::value
                              == std::extent<decltype(tick.bidPrices)>::value,
                              "TickDataRef/TickData depth mismatch");
                for (int32_t i = 0; i < decltype(ref)::DEPTH; ++i) {
                    ref.bidPrices[i] = tick.bidPrices[i];
                    ref.askPrices[i] = tick.askPrices[i];
                    ref.bidQtys[i] = tick.bidQtys[i];
                    ref.askQtys[i] = tick.askQtys[i];
                }
                ref.numBidLevels = tick.numBidLevels;
                ref.numAskLevels = tick.numAskLevels;
                _grid->onTick(code, ref);
            }

            // R1: remember the latest exchange price limits for this code
            if (tick.upperLimit > 0 || tick.lowerLimit > 0) {
                auto& pl = _priceLimits[code];
                if (tick.upperLimit > 0) pl.upper = tick.upperLimit;
                if (tick.lowerLimit > 0) pl.lower = tick.lowerLimit;
            }

            if (!isUnderlying && !isPerExpiryUnderlying)
                _dirtyOptions.insert(code);

            // Feed trade ticks to alpha signals (vega flow / delta flow)
            // Only for option ticks with non-zero trade volume
            if (!isUnderlying && !isPerExpiryUnderlying && tick.tradeVolume > 0) {
                auto od = _grid ? _grid->get(code) : nullptr;
                if (od && od->values(0).isPriced() && _compositePricer) {
                    // Context for the flow signals' reference-vega
                    // normalisation (alpha-dimension-design-revision-
                    // 20261204.md §3.2).  Light on purpose: grid + prices.
                    wt_option::SignalContext sigCtx;
                    sigCtx.time = _ctx ? _timeService.nowSeconds(_ctx) : 0.0;
                    sigCtx.grid = _grid.get();
                    if (_grid) sigCtx.underlyingPrice = _grid->getUnderlyingPrice();
                    for (auto& sig : _compositePricer->getAlphaSignals()) {
                        sig->onTradeTick(code, tick.price, tick.tradeVolume, od.get(), sigCtx);
                    }
                    // P1 batch-3.2: feed the intensity estimator with the
                    // fill's distance from the mid in ticks.
                    if (_intensityEnable) {
                        const double mid = od->getMid();
                        double ts = od->getTickSize();
                        if (ts <= 0) ts = 1.0;
                        if (mid > 0)
                            _intensity[od->getExpiry()].onFill(std::fabs(tick.price - mid) / ts);
                    }
                }
            }

            // Any underlying tick (global or per-expiry) triggers compute
            if (isUnderlying || isPerExpiryUnderlying) {
                _underlyingChanged = true;
                _tstate.underlyingReady = true;

                // P3: feed the direction predictor with the GLOBAL underlying
                // price only (never per-expiry underlyings — one series per
                // predictor), then publish the bounded forecast to the grid
                // slot consumed by AtmSigSignal.
                if (_dirPredictor && isUnderlying && tick.price > 0 && _ctx) {
                    const double nowSec = _timeService.nowSeconds(_ctx);
                    _dirPredictor->onUnderlyingTick(nowSec, tick.price);
                    publishDirectionForecast(nowSec);
                }

                // Recovery gate: after channel ready/restart we stay in
                // Recovering until broker snapshots have been processed and a
                // fresh underlying tick arrives.  Only then may quoting start.
                if (_tstate.channelReady && _tstate.type == wt_option::TradingStateType::Recovering) {
                    if (_otg) _otg->enableAll();
                    setState(wt_option::TradingStateType::Normal,
                             "recovery_first_underlying_tick");
                    WTSLogger::log_by_cat("om_recovery", LL_INFO,
                        "Recovery complete: trading activated on first underlying tick");
                }
            }
        }
        // First tick with preClose -> initialize PnlTracker for overnight positions
        if (tick.preClose > 0) {
            _preCloseCache[code] = tick.preClose;   // P1-5: seed for next session begin
            if (_pnlPendingInit.count(code)) {
                _pnlPendingInit.erase(code);
                _pnlInited.insert(code);
                // 12-02 UI audit: seed from the broker-SNAPSHOT position, not
                // the live book — a reconnect session-begin re-arms this init
                // while channel_ready's clearAll has emptied the book but the
                // snapshots have not landed yet, and reading the book here
                // wiped correct seeds to 0 (the P1 guard then blocked any
                // re-seed). _snapshotPos survives that window.
                const double pos = _snapshotPos.count(code)
                    ? static_cast<double>(_snapshotPos[code])
                    : _positionBook.net(code);
                if (_otg) {
                    auto utd = _otg->getUnderlyingTradingData(code);
                    // P1 fix (pnl basis): the exchange marks carried
                    // positions against the PREV SETTLE, not prev close —
                    // preClose/preSettle diverge daily on cu, and the gap
                    // scaled by position x multiplier showed up as a
                    // permanent offset between UI pnl and the CTP window.
                    const double basis = tick.preSettle > 0 ? tick.preSettle
                                                            : tick.preClose;
                    if (utd) utd->getPnlTracker()->initPosition(pos, basis);
                    auto otd = _otg->getTradingData(code);
                    if (otd) otd->getPnlTracker()->initPosition(pos, basis);
                }
                if (pos != 0) {
                    WTSLogger::log_by_cat("om_recovery", LL_INFO,
                        "PnlTracker init {} pos={} basis(preSettle)={}",
                        code, pos, tick.preSettle);
                }
            }
        }
    };

    // Batch start: set pricer time (use stra_get_time for FAST/SLOW scheduling)
    cbs.on_tick_batch = [this]() {
        _batchStartSteady = std::chrono::steady_clock::now();
        _batchStartValid = true;
        double timeSec = 0;
        if (_ctx) timeSec = _timeService.nowSeconds(_ctx);
        if (_compositePricer) {
            _compositePricer->setTime(timeSec);
            // B05/B19 fix: drive the signal clock — Toxicity windows, EMA decay
            // and recovery timers were frozen at t=0 without this.
            for (auto& sig : _compositePricer->getAlphaSignals())
                sig->setSignalTime(timeSec);
            for (auto& sig : _compositePricer->getRiskSignals())
                sig->setSignalTime(timeSec);
        }
        // Record tick batch timestamp for quote latency measurement
        if (_ctx) {
            // Use continuous event microseconds.  stra_get_secs() is SSmmm,
            // so multiplying it by 1e6 was not a valid timestamp.
            _tickTimestampUs = static_cast<uint64_t>(
                _timeService.nowSeconds(_ctx) * 1000000.0);
        }
        // A6: Notify scanners of underlying price update
        if (_grid && !_scanCoord.empty())
            _scanCoord.dispatchUnderlying(_grid->getUnderlyingPrice());
    };

    // Batch complete: computeValues + refresh + drainPendingQuotes (single pass per batch)
    cbs.on_batch_complete = [this]() {
        // P1/P2 UI: drain bridge commands FIRST — before the !grid/!pricer early
        // return — so a refresh is served even while the engine is still
        // initializing (that is exactly when the UI is most needed).
        if (_uiBridge) {
            _uiBridge->drainCommands([this](const std::string& line, std::string& err) {
                wt_option::UiParsedCommand pc;
                if (!wt_option::UiSnapshotBuilder::parseCommand(line, pc)) {
                    err = pc.err.empty() ? "bad command" : pc.err;
                    return false;
                }
                if (pc.cmd == "refresh") {
                    _uiForceSnapshot = true;
                    _uiFillsPending = true;
                    return true;
                }
                // P2 write path: the IO thread already translated JSON to the
                // CommandBus wire format (CSV); unknown lines fail safe here.
                // Every write is audited (result + worker-side latency).
                const auto t0 = std::chrono::steady_clock::now();
                const bool ok = _cmdBus.dispatch(line, err);
                const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                WTSLogger::log_by_cat("om_recovery", ok ? LL_INFO : LL_WARN,
                    "UI cmd: {} -> {} ({}us)", line, ok ? "ok" : err.c_str(), us);
                return ok;
            });
        }
        if (!_grid || !_pricer) return;
        publishAsyncVolFit();

        // 2026-11-27: periodic OQM counter dump.  The exchange counts cancels
        // per contract PER TRADING DAY; the session-end-only dump lost the
        // whole day's per-contract statistics on any intraday restart (and
        // production silently lacked the output directory for days — the dump
        // now warns on open failure).  Every 300s keeps the same-day restore
        // source fresh; restore is "last row wins" so append is safe.
        if (_otg && _curSessionDate != 0) {
            const double nowDump = _timeService.nowSeconds(_ctx);
            if (nowDump - _lastOqmDumpT >= 300.0) {
                _lastOqmDumpT = nowDump;
                _otg->dumpCountersCsv(fmt::format(
                    "outputs_option/oqm_counters_{}.csv", _curSessionDate));
            }
        }

        if (_hotUpdatePending.exchange(false, std::memory_order_acq_rel))
            applyHotParams();

        if (_batchStartValid) {
            const auto elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - _batchStartSteady).count();
            _batchLatencyUs.add(static_cast<double>(elapsedUs));
            _batchStartValid = false;
        }

        ++_batchCount;
        if (_batchCount <= 5 || _batchCount % 100 == 0) {
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "HftOptionStrategy batch #{} enabled={} options={} strikes={} underlying={} p50={:.1f}us p95={:.1f}us p99={:.1f}us p99.9={:.1f}us",
                _batchCount, _traderCtx ? _traderCtx->enabled.load() : false,
                _grid->numOptions(), _grid->numStrikes(), _grid->getUnderlyingPrice(),
                _batchLatencyUs.p50(), _batchLatencyUs.p95(),
                _batchLatencyUs.p99(), _batchLatencyUs.p999());
        }

        // Market freshness gate: stale quotes are pulled once and no new quote
        // is generated until the underlying and option feeds are both fresh.
        const uint64_t nowMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
        const bool marketFresh = isMarketFresh(nowMs);
        if (!marketFresh && _traderCtx && _traderCtx->enabled && !_marketStaleActive) {
            _marketStaleActive = true;
            WTSLogger::log_by_cat("om_recovery", LL_ERROR,
                "Market data stale (>{} ms); cancelling desired quotes and suspending refresh",
                _marketStaleTimeoutMs);
            if (_ctg) {
                _ctg->refresh();             // enabled=true here, so refresh stages CANCEL
                _ctg->drainPendingQuotes();  // unconditional drain sends those cancels
            }
        } else if (marketFresh && _marketStaleActive) {
            _marketStaleActive = false;
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "Market data fresh again; resuming quote refresh");
            _needsRefresh = true;
            _underlyingChanged = true;
        }

        // P1 audit fix (UI pos): broker-restored positions must reach the
        // OptionData objects UNCONDITIONALLY.  This loop used to sit inside
        // the enabled&&marketFresh gate, so while trading was off (overnight,
        // channel down, pre-recovery) the snapshot-restored PositionBook never
        // reached od->setPosition() and the UI showed pos=0 for real
        // holdings.  Position truth is not market-state dependent; the gate
        // below keeps only the market-driven work.
        if (_traderCtx) {
            for (const auto& [code, instrumentPos] : _positionBook.view()) {
                const double pos = instrumentPos.net();
                auto od = _grid->get(code);
                if (od) {
                    od->setPosition(pos);
                    // Sync option OQM position from broker position.
                    if (_otg) {
                        auto otd = _otg->getTradingData(code);
                        if (otd && otd->getQuoteManager())
                            otd->getQuoteManager()->setPosition(static_cast<int32_t>(pos));
                    }
                } else if (_otg) {
                    // Broker snapshots may describe hedge/future instruments that
                    // are not OptionData entries; keep their OQM position live too.
                    auto utd = _otg->getUnderlyingTradingData(code);
                    if (utd && utd->getQuoteManager())
                        utd->getQuoteManager()->setPosition(static_cast<int32_t>(pos));
                }
            }
        }

        // P1 audit fix (UI pos, part 2): greek recompute must also run
        // unconditionally — _risk->update() honours per-RiskData dirty flags
        // (set by the broker-snapshot setPosition in on_position), so an
        // out-of-gate call is a no-op when nothing changed.  Gating it here
        // left the UI portfolio Δ/Γ/ν/Θ stale until the first fresh tick,
        // same family as the gated od->setPosition above.
        if (_risk) _risk->update();

        // P1 audit fix (same family as the ungated pos sync): the three
        // periodic risk checks used to sit inside the enabled&&marketFresh
        // gate — exactly the window (channel down / overnight, positions
        // just restored by broker snapshots) where a breach must still be
        // caught.  All three carry their own input guards: checkMarginLimits
        // bails on udlPx<=0, DeltaHedger orders die on !channelReady, and
        // checkRiskLimitsEx runs off position greeks (fresh after the
        // unconditional update above).
        const double nowUngated = _timeService.nowSeconds(_ctx);
        // 12-03 (live-pressure-test): mark carried positions BEFORE the risk
        // checks read getCurPnl(). The gated block's marking is suspended
        // whenever marketFresh is false (SimNow option MD is chronically
        // stale — "fresh again" fired once all day), which froze carried
        // pnl at 0 and hid it from both the UI and max_loss_per_day. Mark
        // here, ungated, whenever a bid/ask is available: an approximate
        // mark on the last quote is strictly better than 0 for risk
        // visibility. Quoting/pricing stay in the gated block (they SHOULD
        // wait for fresh markets); only the PnL mark moves out.
        markCarriedPositions();
        checkRiskLimitsEx();
        checkMarginLimits(nowUngated);
        // P0 fix (2026-11-24): the hedge ORDER path — unlike the risk checks
        // above — must run only while the state machine says trading is on.
        // Overnight (SessionStopped/OFF, broker TCP still alive) it fired 1 Hz
        // × 2 legs × 10 lots for 8 hours: 59,280 "not in trading time"
        // rejects, none of them visible to the strategy (the adapter's
        // trading-hours guard returns silently before any event). The risk
        // checks stay ungated on purpose: a breach must be caught exactly
        // when the channel/session is down.
        if (_tstate.channelReady &&
            !_channelDown.load(std::memory_order_acquire) &&
            _traderCtx && _traderCtx->enabled &&
            !_sessionStopped)
            checkDeltaHedge(nowUngated);

        // v3-GARCH-lite: refresh the second ATM-vol anchor (O(1) per batch,
        // worker-owned estimator; garch_weight=0 keeps the fitted atmVol).
        if (_blackPricer && _grid) {
            _blackPricer->setGarchBlend(_garchWeight,
                _garchEstimator.update(nowUngated, _grid->getUnderlyingPrice()));
        }

        // v4.1: panic propagation — UNGATED (was inside shouldCompute; the
        // debounce skip left breaches unevaluated).
        // Trigger sources (analysis/panic-source-evaluation-failstreak.md —
        // aligned with the original: panic is for MARKET shocks, level-
        // triggered, auto-recovering; position risk NEVER panics):
        //   1. pricerPanic  — toxicity/PnL signals (config `signals.risk[]`)
        //   2. checkerPanic — fill-price deviation (config `panic.enable_fill_price_checker`)
        // The reducing-channel failure (failStreak) is NOT a panic source:
        // its root cause is account/ops state (funds, riskmon), it may never
        // self-recover, and suspending quotes punishes the healthy MM
        // business without fixing anything. It surfaces as a persistent
        // rate-limited OPERATOR ALERT instead (below), while the futures
        // bail-out tier and directional suppression keep managing the risk.
        {
            const bool checkerPanic = _panicCheckerEnable && _fillPriceChecker
                && _fillPriceChecker->isPanicked();
            const bool pricerPanic = _pricer ? _pricer->isPanicked() : false;
            const bool wantPanic = pricerPanic || checkerPanic;
            if (_traderCtx) {
                const bool wasPanicked = _traderCtx->panicked;
                if (wantPanic && _tstate.type != wt_option::TradingStateType::Disabled) {
                    setState(wt_option::TradingStateType::Panic,
                             checkerPanic ? "fill_price_deviation" : "risk_signal");
                    // v4 P1d: scanners fall silent for the blackout (original
                    // `scanner->onPanic` parity).
                    _scanCoord.stopAll();
                } else if (!wantPanic && _tstate.type == wt_option::TradingStateType::Panic
                           && !pricerPanic && !checkerPanic) {
                    setState(wt_option::TradingStateType::Normal, "blackout_expired");
                    _scanCoord.startAll();
                }
                if (_traderCtx->panicked && !wasPanicked) {
                    WTSLogger::log_by_cat("om_recovery", LL_ERROR,
                        "Auto-panic triggered by market risk signal{}",
                        checkerPanic ? " (fill price deviation)" : "");
                    pushUiAlert(2, "PANIC: quoting suspended — market risk signal"
                        " (blackout, auto-recovery)");
                } else if (!_traderCtx->panicked && wasPanicked) {
                    WTSLogger::log_by_cat("om_recovery", LL_INFO,
                        "Panic blackout expired, resuming");
                    pushUiAlert(1, "Panic cleared — quoting resumed");
                }
            }
        }

        // v4.1: reducing-channel failure = persistent OPERATOR ALERT (not a
        // panic source): root cause is account/ops state (funds, riskmon) —
        // suspending quotes would lock the reducing channel too. Rate-limited
        // re-alert every 60s while the condition holds; the futures bail-out
        // tier and directional suppression keep managing the risk.
        if (_traderCtx && reducingChannelFailed(nowUngated)) {
            if (nowUngated - _redFailAlertLastSec >= 60.0) {
                _redFailAlertLastSec = nowUngated;
                WTSLogger::log_by_cat("om_recovery", LL_ERROR,
                    "REDUCING CHANNEL FAILED: exposure over limit and reducing orders"
                    " not filling (reject rate {:.0f}%) — manual intervention required;"
                    " quoting continues (directional suppression active)",
                    _redRejectsSinceFill * 100.0
                        / std::max(1u, _redOrdersSinceFill));
                pushUiAlert(2, "REDUCING CHANNEL FAILED — manual intervention required"
                    " (quoting continues, futures bail-out armed)");
            }
        }

        if (_traderCtx && _traderCtx->enabled && marketFresh) {

            // P5: Fuse multiple getAllOptions/getAllUnderlyingTradingData passes
            // into a single pass each. Previously 4+ separate loops.
            double portfolioPnl = 0;

            double now = _timeService.nowSeconds(_ctx);
            const bool collectAttrs = _attrPub && _attrPub->shouldCollect(now);

            // Single pass over underlyings: PnlTracker update + portfolio PnL
            if (_otg) {
                for (const auto& pair : _otg->getAllUnderlyingTradingData()) {
                    auto utd = pair.second;
                    if (!utd) continue;
                    // ⑤ (live-pressure-test): mark whenever the hedge leg
                    // holds a position — the isActive() gate froze carried
                    // futures PnL exactly like the option-leg bug fixed
                    // on 11-27 (same family, futures side was missed).
                    if ((utd->isActive() || _positionBook.net(pair.first) != 0) &&
                        utd->getBid() > 0 && utd->getAsk() > 0)
                        utd->getPnlTracker()->onPriceUpdate(utd->getBid(), utd->getAsk());
                    portfolioPnl += utd->getPnlTracker()->getCurPnl();
                }
            }

            // Option loop: full portfolio PnL still needs every tracker's last
            // value, but expensive mark/scanner/attribute work is dirty-gated.
            const auto& allOpts = _grid->getAllOptions();
            for (const auto& od : allOpts) {
                if (!od) continue;
                auto otd = od->getTradingData();
                if (!otd) continue;
                const bool dirty = _dirtyOptions.count(od->getCode()) > 0;

                // 2026-11-27 (pnl fix): the dirty gate froze unrealized PnL for
                // any contract without quote activity — exactly the contracts
                // whose positions most need marking (risk-excluded / qmode
                // OFF).  Mark whenever the contract holds a position, keep the
                // dirty optimization for flat quoting contracts, and do NOT
                // gate on isActive() (OFF-with-position must still mark).
                if ((dirty || otd->getPosition() != 0) && od->getBid() > 0 && od->getAsk() > 0)
                    otd->getPnlTracker()->onPriceUpdate(od->getBid(), od->getAsk());
                portfolioPnl += otd->getPnlTracker()->getCurPnl();

                if (dirty && od->isActive())
                    _scanCoord.dispatchOption(od.get());
                if (collectAttrs)
                    _attrPub->collectOption(od->getCode(), otd.get(), od.get());
            }
            _dirtyOptions.clear();

            // ⑤ diag (live-pressure-test): PnL chain reconciliation, 60s rate
            // limited. On 11-30 the UI showed a -368k portfolio loss while
            // PnlLimit never breached — surface the divergence components
            // (stale marks) so the source is visible without a UI.
            if (_otg && now - _pnlDiagLastSec >= 60.0 &&
                std::fabs(portfolioPnl) > _riskLimitsEx.maxLossPerDay * 0.8) {
                _pnlDiagLastSec = now;
                size_t staleUtd = 0, staleOpt = 0;
                for (const auto& kv : _otg->getAllUnderlyingTradingData()) {
                    if (!kv.second) continue;
                    if (kv.second->getPnlTracker()->getPosition() != 0 &&
                        !(kv.second->getBid() > 0 && kv.second->getAsk() > 0))
                        ++staleUtd;
                }
                for (const auto& od2 : _grid->getAllOptions()) {
                    if (!od2 || !od2->getTradingData()) continue;
                    const auto& pt = od2->getTradingData()->getPnlTracker();
                    if (pt && pt->getPosition() != 0 &&
                        !(od2->getBid() > 0 && od2->getAsk() > 0))
                        ++staleOpt;
                }
                WTSLogger::log_by_cat("om_recovery", LL_WARN,
                    "PnL chain diag: portfolioPnl={:.0f} (PnlLimit gate {:.0f}) staleUnderlyingPos={} staleOptionPos={}",
                    portfolioPnl, _riskLimitsEx.maxLossPerDay, staleUtd, staleOpt);
            }

            // Scanner grid-level dispatch
            _scanCoord.dispatchTick(_grid.get());

            // Attribute collection for underlyings only when publish is due.
            if (collectAttrs && _attrPub && _otg) {
                for (const auto& pair : _otg->getAllUnderlyingTradingData()) {
                    if (pair.second)
                        _attrPub->collectUnderlying(pair.first, pair.second.get());
                }
            }

            // Feed PnlLimitSignal with portfolio PnL. L3 (live-pressure-test
            // -review 12-01): the feed used to be evaluated only inside the
            // pricer's computeValues → checkRiskSignals, which is debounced
            // by shouldCompute — a loss spike between compute passes floated
            // past PnlLimit for up to a whole compute interval. Evaluate the
            // latch HERE, every gated batch; onBatchEnd is an idempotent
            // Panic latch, and the next checkRiskSignals consumes it via
            // getAction() as before.
            if (_compositePricer) {
                for (auto& sig : _compositePricer->getRiskSignals()) {
                    auto pnlSig = std::dynamic_pointer_cast<wt_option::PnlLimitSignal>(sig);
                    if (pnlSig) {
                        pnlSig->setPortfolioPnl(portfolioPnl);
                        if (pnlSig->isEnabled())
                            pnlSig->onBatchEnd();
                    }
                }
            }

            // Stress results are published only after the generic panic
            // propagation/recovery block above. Publishing beside async volfit
            // would let the same batch clear stress_limit as blackout_expired.
            publishAsyncStress(now);

            // Underlying-driven compute scheduling (quantbox design):
            // Only reprice when the underlying book changed AND the debounce
            // interval has elapsed. Option-only ticks update market snapshots
            // but skip the expensive computeValues pass.
            // drainPendingQuotes still runs every batch to update quotes
            // based on the latest market data.
            bool shouldCompute = _underlyingChanged && (now - _lastComputeTime) >= _minComputeInterval;
            // Also compute if a trade/position/order event marked _needsRefresh
            // and the debounce interval has elapsed (even without underlying tick).
            if (_needsRefresh && !shouldCompute && (now - _lastComputeTime) >= _minComputeInterval) {
                shouldCompute = true;
            }
            if (shouldCompute) {
                _lastComputeTime = now;
                _underlyingChanged = false;
                _needsRefresh = false;

                // B13: worker only captures a small value snapshot. Scenario
                // evaluation runs on the independent AsyncStress thread.
                submitAsyncStress(now);

                if (_compositePricer)
                    _compositePricer->setMarketTime(nowMs, _marketStaleTimeoutMs);
                // P1 batch-3.2: push per-expiry intensity spread multipliers.
                if (_intensityEnable && _compositePricer) {
                    for (const auto& [exp, est] : _intensity)
                        _compositePricer->setIntensityMultiplier(exp, est.spreadMultiplier());
                }
                _grid->computeValues(_pricer.get());

                // (v3: the panic propagation block moved OUT of this
                // shouldCompute branch — see the ungated copy right after
                // checkRiskLimitsEx. Its old position left the breach latch
                // unevaluated whenever the underlying-book debounce skipped a
                // compute pass; observed 0 Panic transitions across 4
                // production days with vega pinned at 1.7× the limit.)

                // A2: periodic Greeks / daily-loss limits (non-hot-path)
                // refresh() is auto-triggered by OptionGrid::__notifyComputeCompleted
                // -> CTG::onComputeValuesCompleted -> refresh(). No explicit call needed.
            }

            // B7: Publish attributes (already collected in fused pass above)
            if (_attrPub) {
                _attrPub->publish(now);
            }

            // R-P1: periodic accuracy report
            _predEvaluator.maybeReport(60.0);
            // P1 batch-6.0: analysis sidecars (self-throttled to 1 row/min)
            if (_analysisEnable && _grid) {
                for (const auto& kv : _grid->expiries()) {
                    const auto atmVol = _pricer ? _pricer->getATMVol(kv.first) : 0.0;
                    if (atmVol > 0 && kv.second)
                        _analysisRecorder.recordVol(kv.first, atmVol,
                            kv.second->getForward(), kv.second->daysToExpiry());
                }
                if (_risk) {
                    if (auto pg = _risk->getPositionGreeks()) {
                        double atmFront = 0;
                        for (const auto& kv : _grid->expiries()) {
                            if (!_pricer) break;
                            const auto atmVol = _pricer->getATMVol(kv.first);
                            if (atmVol > 0) { atmFront = atmVol; break; }
                        }
                        // PnL mirrors the compute loop / buildUiSnapshot sum
                        double pnl = 0;
                        for (const auto& od : _grid->getAllOptions()) {
                            if (!od) continue;
                            auto otd = od->getTradingData();
                            if (!otd) continue;
                            auto pt = otd->getPnlTracker();
                            if (pt) pnl += pt->getCurPnl();
                        }
                        const double spot = _grid->getUnderlyingPrice();
                        _analysisRecorder.recordPf(pg->delta(), pg->gamma(),
                            pg->vega(), pg->theta(), pnl, spot, atmFront);
                    }
                }
                _analysisRecorder.maybeFlush(now, _curSessionDate);
            }

            // P1 batch-6.5: quote stream capture (default off; own cadence).
            // Records EVERY book-carrying tick seen this batch: option books
            // (for the chain) and futures books (hedge + per-expiry
            // underlyings — the engine replay needs both to rebuild forwards).
            if (_qstreamRecorder.enabled() && _grid) {
                for (const auto& od : _grid->getAllOptions()) {
                    if (!od) continue;
                    const auto& m = od->getMarket();
                    const double iv = od->getImpliedVol();
                    _qstreamRecorder.record(od->getCode(), m.bid, m.ask, m.last,
                                            iv > 0 ? iv : 0.0);
                }
                if (_otg) {
                    for (const auto& pair : _otg->getAllUnderlyingTradingData()) {
                        const auto& utd = pair.second;
                        if (!utd) continue;
                        const double b = utd->getBid(), a = utd->getAsk();
                        if (b > 0 && a > 0)
                            _qstreamRecorder.record(pair.first, b, a, utd->getMid(), 0.0);
                    }
                }
                _qstreamRecorder.maybeFlush(now, _curSessionDate);
            }

            // P1 batch-6.4: resolve due scanner predictions against the ATM mid
            if (_grid) {
                for (const auto& kv : _grid->expiries()) {
                    const auto atm = _grid->getAtmStrike(kv.first);
                    if (atm && atm->call()) {
                        const double mid = atm->call()->getMid();
                        if (mid > 0) { _predEvaluator.onScannerMid(mid); break; }
                    }
                }
            }

            // B10: Write option values to CSV if configured
            if (_valWriter && _grid) {
                if (_valWriter->shouldWrite(now)) {
                    _valWriter->writeValues(_grid.get(), now);
                }
            }

            // B11: Trigger predictor updates
            if (_triggerEngine) {
                double now = _timeService.nowSeconds(_ctx);
                _triggerEngine->onTick(now);
            }

            // Check combo order timeouts and clean up completed
            if (!_activeCombos.empty()) {
                std::vector<wt_option::ComboOrderPtr> stillActive;
                for (auto& combo : _activeCombos) {
                    // Check timeout for spread combos
                    auto spread = std::dynamic_pointer_cast<wt_option::SpreadComboOrder>(combo);
                    if (spread && spread->isActive() && spread->checkTimeout()) {
                        spread->cancelReason = "own timeout (leg never traded — check entrust rejects / replay random-cancel)";
                        spread->cancelAll();
                    }
                    auto syn = std::dynamic_pointer_cast<wt_option::SynComboOrder>(combo);
                    if (syn && syn->isActive() && syn->checkTimeout()) {
                        syn->cancelReason = "own timeout";
                        syn->cancelAll();
                    }
                    auto sim = std::dynamic_pointer_cast<wt_option::SimulComboOrder>(combo);
                    if (sim && sim->isActive() && sim->checkTimeout()) {
                        sim->cancelReason = "own timeout";
                        sim->cancelAll();
                    }
                    // Keep active combos AND recently failed/timed-out combos
                    // until every leg/top-up/unwind id reaches terminal state.
                    bool active = (spread && (spread->isActive() || spread->hasOpenOrders()))
                               || (syn && (syn->isActive() || syn->hasOpenOrders()))
                               || (sim && (sim->isActive() || sim->hasOpenOrders()));
                    if (active) stillActive.push_back(combo);
                }
                _activeCombos = std::move(stillActive);
            }

            if (_ctg) _ctg->drainPendingQuotes();
        }

        // P1 UI snapshot tail — LAMBDA LEVEL, deliberately OUTSIDE the
        // enabled/marketFresh guard above: the whole point of the UI is to
        // SEE the gates (smoke 2026-11-17: tail trapped inside the guard
        // produced zero live snapshots while enabled=false). Uses its own
        // wall-clock-safe cadence via UiBridge::snapshotDue (live tick-less
        // periods freeze the sim clock; the bridge falls back to wall time).
        if (_uiBridge) {
            const double uiNow = _timeService.nowSeconds(_ctx);
            if (_uiBridge->snapshotDue(uiNow)) {
                wt_option::UiSnapshotView view;
                buildUiSnapshot(view);
                _uiBridge->publishSnapshot(std::move(view));
                _uiBridge->noteSnapshotSent(uiNow);
                if (_uiFillsPending) {
                    std::vector<wt_option::UiFillView> fills;
                    collectUiFills(fills);
                    std::string json;
                    wt_option::UiSnapshotBuilder::encodeFills(fills, id(), _batchCount, json);
                    _uiBridge->publishAuxJson(std::move(json));
                    _uiFillsPending = false;
                }
            }
        }
    };

    // Trade callback
    cbs.on_trade = [this](const std::string& code, uint32_t localid,
                           bool isBuy, double vol, double price) {
        WTSLogger::log_by_cat("om_recovery", LL_INFO,
            "HftOptionStrategy trade: {} {} {}@{}", code, isBuy?"BUY":"SELL", vol, price);
        uint32_t fq = static_cast<uint32_t>(vol);

        // v4 P1b: a reducing-direction fill proves the reducing channel works
        // — resets the fail-streak gate (exposure may still be over limit,
        // but the channel to fix it is alive, so no Panic).
        // ⑦ (live-pressure-test): only DELIBERATE reduce orders (Hedge/Scanner
        // tags) count. Ghost MM fills on stale prices reset the anchor too and
        // suppressed the REDUCING CHANNEL FAILED alert for the whole day.
        const auto* fillRec = _orderRegistry.get(localid);
        const bool deliberateReduceTag = fillRec &&
            (fillRec->tag == wt_option::OrderTag::Hedge ||
             fillRec->tag == wt_option::OrderTag::Scanner);
        if (_risk && deliberateReduceTag) {
            const double pd = _risk->getPortfolioDelta();
            const auto pg = _risk->getPositionGreeks();
            const double pv = pg ? pg->vega() : 0.0;
            if (wt_option::quote_risk::isReducingOrder(isBuy, pd, pv))
                noteReducingFill(_timeService.nowSeconds(_ctx));
        }

        // B2/3.3: classify the fill against the single per-order registry
        // FIRST.  Unknown fills still update positions/risk (money moved!)
        // but skip the OQM tracker so a bogus report cannot corrupt order
        // bookkeeping.  Spot at fill time is recorded for attribution — it
        // separates spot drift from true edge decay in the export.
        double fillSpot = std::numeric_limits<double>::quiet_NaN();
        if (_attrEnable && _otg) {
            if (auto otd0 = _otg->getTradingData(code)) {
                if (auto od0 = otd0->getOptionData()) {
                    if (auto ed0 = od0->getExpiryData()) {
                        if (ed0->isUnderlyingPriceValid())
                            fillSpot = ed0->getUnderlyingPrice();   // per-expiry (G3)
                    }
                }
            }
        }
        auto fillClass = _orderRegistry.onFill(localid, fq, price, fillSpot);
        // P0-3: journal the fill (any class — late/unknown fills are facts too,
        // but only Normal fills belong to a live order; journal all for audit).
        _orderJournal.fill(localid, fq, price, _ctx ? _timeService.nowSeconds(_ctx) : 0.0);
        const bool skipOqm = (fillClass == wt_option::IssuedOrderRegistry::FillClass::Unknown);

        // P1 batch-4.4: opened-lots accounting BEFORE applying the fill.
        const double posBeforeOpen = _positionBook.net(code);
        _positionBook.addFill(code, isBuy, vol);
        _dirtyOptions.insert(code);
        {
            const double posAfterOpen = _positionBook.net(code);
            const double a0 = std::fabs(posBeforeOpen), a1 = std::fabs(posAfterOpen);
            int64_t opened = 0;
            if (posBeforeOpen == 0.0
                || (posBeforeOpen > 0 && posAfterOpen > 0)
                || (posBeforeOpen < 0 && posAfterOpen < 0))
                opened = (int64_t)std::llround(a1 - a0);
            else
                opened = (int64_t)std::llround(a1);
            if (opened > 0) {
                uint32_t exp = 0;
                if (_grid) { auto od = _grid->get(code); if (od) exp = od->getExpiry(); }
                if (exp == 0 && _otg) {
                    auto utd = _otg->getUnderlyingTradingData(code);
                    if (utd) exp = utd->getExpiry();
                }
                if (exp) _dailyOpenByExp[exp] += opened;
            }
        }

        // Forward to OQM (per-contract order tracker).  Futures use UTD/OQM;
        // leaving them unrouted leaves hedge order state permanently stale.
        if (_otg && !skipOqm) {
            auto otd = _otg->getTradingData(code);
            if (otd && otd->getQuoteManager()) {
                // Set current time for QuoteStatistics
                // P2-1: stra_get_secs() returns SSmmm (sec*1000+msec);
                // sec_in_min needs (secs/1000)%60 — raw %60 mis-buckets
                // (e.g. 45123%60=3 instead of 45).
                if (_ctx) {
                    uint32_t curTime = _ctx->stra_get_time();
                    uint32_t secs = _ctx->stra_get_secs();
                    otd->getQuoteManager()->setCurrentTime(curTime, (secs / 1000) % 60);
                }
                otd->getQuoteManager()->onFill(localid, isBuy, price, fq);
            } else {
                auto utd = _otg->getUnderlyingTradingData(code);
                if (utd && utd->getQuoteManager()) {
                    if (_ctx) {
                        uint32_t curTime = _ctx->stra_get_time();
                        uint32_t secs = _ctx->stra_get_secs();
                        // P2-1: SSmmm format — see on_trade routing above
                        utd->getQuoteManager()->setCurrentTime(curTime, (secs / 1000) % 60);
                    }
                    utd->getQuoteManager()->onFill(localid, isBuy, price, fq);
                }
            }
        }

        // Forward to Pricer onFill (trade-shock back-away + riskShift)
        if (_compositePricer) {
            auto stub = std::make_shared<wt_option::OrderStub>();
            stub->code = code;
            stub->dir = isBuy ? 0 : 1;  // 0=buy, 1=sell
            stub->fillPrice = price;
            _compositePricer->triggerOnFill(stub, price, static_cast<uint32_t>(vol));
        }

        // Enhancement: FillPriceChecker - monitor fill price deviation.
        // 3.3: the registry keeps records for late-fill classification
        // (old AnomalyGuard semantics); the deviation policy only checks
        // live-order fills (old checker erased on done — reproduced by the
        // Normal/Overfill class filter below).
        if (_panicCheckerEnable && _fillPriceChecker &&
            (fillClass == wt_option::IssuedOrderRegistry::FillClass::Normal ||
             fillClass == wt_option::IssuedOrderRegistry::FillClass::Overfill)) {
            if (const auto* rec = _orderRegistry.get(localid))
                _fillPriceChecker->onFill(code, price, rec->issuePx);
        }

        // Enhancement: PositionGuard - track internal position for discrepancy detection
        auto git = _positionGuards.find(code);
        if (git != _positionGuards.end())
            git->second->onFill(isBuy, static_cast<uint32_t>(vol));

        // Enhancement: PositionOffsetMgr - update offset tracking
        auto oit = _positionOffsets.find(code);
        if (oit != _positionOffsets.end())
            oit->second->onFill(isBuy, static_cast<uint32_t>(vol), false);

        // Update OptionRisk position
        if (_risk) {
            auto rd = _risk->get(code);
            if (rd) {
                rd->addFill((isBuy ? 1 : -1) * static_cast<int32_t>(vol), price);
            }
            // Only futures/hedge codes enter the hedge registry. Option fills
            // still update OptionRiskData above; forwarding them here only
            // produced "unknown hedge code" debug noise.
            if (!CodeHelper::isStdChnFutOptCode(code.c_str()))
                _risk->setHedgePosition(code, static_cast<int32_t>(_positionBook.net(code)));
        }

        // Feed PnlTracker for hedge and option instruments
        if (_otg) {
            auto utd = _otg->getUnderlyingTradingData(code);
            if (utd) utd->getPnlTracker()->onFill(isBuy, static_cast<uint32_t>(vol), price);
            auto otd = _otg->getTradingData(code);
            if (otd) otd->getPnlTracker()->onFill(isBuy, static_cast<uint32_t>(vol), price);
        }
        // Feed risk signals
        if (_compositePricer) {
            // B05: refresh signal clock before fill-driven updates
            double nowSec = _ctx ? _timeService.nowSeconds(_ctx) : 0;
            for (auto& sig : _compositePricer->getRiskSignals()) {
                sig->setSignalTime(nowSec);
                sig->onFill(code, isBuy, vol, price);
            }
        }

        // B04 fix: route fills to active combo orders (was an empty loop —
        // leg2/hedge leg was never sent, leaving naked directional exposure)
        if (!_activeCombos.empty()) {
            uint32_t fq = static_cast<uint32_t>(vol);
            uint64_t tsMs = static_cast<uint64_t>(
                (_ctx ? _timeService.nowSeconds(_ctx) : 0.0) * 1000);
            for (auto& combo : _activeCombos) {
                auto spread = std::dynamic_pointer_cast<wt_option::SpreadComboOrder>(combo);
                if (spread && spread->onLegFill(localid, fq)) {
                    spread->legOrderFilled(localid, price, fq, tsMs);   // P1-d/W5 audit record
                    continue;
                }
                auto syn = std::dynamic_pointer_cast<wt_option::SynComboOrder>(combo);
                if (syn && syn->onLegFill(localid, fq)) {
                    syn->legOrderFilled(localid, price, fq, tsMs);
                    continue;
                }
                auto sim = std::dynamic_pointer_cast<wt_option::SimulComboOrder>(combo);
                if (sim && sim->onLegFill(localid, fq)) {
                    sim->legOrderFilled(localid, price, fq, tsMs);
                    continue;
                }
            }
        }

        // B9: Feed expiration simulator
        // B06 fix: pass the real per-contract fee (was literal 0) so simulated
        // PnL includes commissions; record fill time for diagnostics.
        if (_expSim) {
            double fee = 0;
            if (_grid) {
                auto odEx = _grid->get(code);
                if (odEx) fee = odEx->getFee() * vol;
            }
            uint64_t tsMs = static_cast<uint64_t>(
                (_ctx ? _timeService.nowSeconds(_ctx) : 0.0) * 1000);
            _expSim->onFill(code, isBuy, price, static_cast<uint32_t>(vol), fee, tsMs);
        }

        // Mark for refresh: trade affects risk/position, need to recompute ourMarket
        _needsRefresh = true;

        // P1 UI: incremental trade hint (snapshot orders[] stays authoritative;
        // events that race a reconnect are dropped by the seq watermark).
        if (_uiBridge) {
            wt_option::UiEventFrame ev;
            ev.type = wt_option::UiEventType::Trade;
            ev.seq = _batchCount;
            ev.tsWallMs = wt_option::UiBridge::wallMsNow();
            ev.id = localid;
            ev.code = code;
            ev.buy = isBuy;
            ev.qty = vol;
            ev.px = price;
            if (const auto* rec = _orderRegistry.get(localid))
                ev.tag = static_cast<uint8_t>(rec->tag);   // P1 batch-4.3
            _uiBridge->pushEvent(ev);
        }
    };

    // Order callback
    cbs.on_order = [this](const std::string& code, uint32_t localid, bool isBuy,
                           double totalQty, double leftQty, double price, bool isCanceled) {
        // P0-3: reconcile broker order events against the journal.  An event
        // for a localid this process never issued (not in the registry) is
        // either a known survivor from the pre-restart run (in the journal's
        // expected-live set) or an unknown-live order (multilayer §4.1) —
        // warn loudly on the latter (deduped per order).
        if (localid != 0 && _orderRegistry.get(localid) == nullptr) {
            if (_journalLiveExpected.erase(localid) > 0) {
                ++_knownSurvivorCount;
                WTSLogger::log_by_cat("om_recovery", LL_INFO,
                    "P0-3 reconcile: survivor id={} {} reconciled to journal ({} known, {} expected-live left)",
                    localid, code, _knownSurvivorCount, _journalLiveExpected.size());
            } else if (_journalAllIssued.count(localid) == 0
                       && _unknownLiveIds.insert(localid).second) {
                ++_unknownLiveCount;
                WTSLogger::log_by_cat("om_recovery", LL_WARN,
                    "P0-3 UNKNOWN-LIVE order: id={} {} buy={} px={} qty={} left={} — broker order with no journal record (total={})",
                    localid, code, isBuy, price, totalQty, leftQty, _unknownLiveCount);
            }
            // else: in allIssued but not liveExpected — a done/purged order's
            // late event; it is ours, no action.
        }
        // Delta-hedge in-flight bookkeeping: release the slot on terminal state.
        if (isCanceled || leftQty <= 0) {
            // P1 follow-up (three-tier terminal): a bridged insert-reject
            // counts as Reject; a hedge order's normal terminal resets the
            // streak; an unrelated option terminal must NOT touch it (it
            // fires on every reprice and used to neutralise the backoff).
            const bool wasRejected = _hedgeRejectedIds.erase(localid) > 0;
            using TA = wt_option::OptionHedgeCoordinator::TermAction;
            const TA action = wasRejected ? TA::Reject : TA::Ignore;
            if (wasRejected) {
                _hedgeCoord.onTerminal(localid, action);
            } else {
                const auto* rec = _orderRegistry.get(localid);
                if (rec && rec->tag == wt_option::OrderTag::Hedge)
                    _hedgeCoord.onTerminal(localid, TA::Reset);
                else
                    _hedgeCoord.onTerminal(localid, TA::Ignore);
            }
            if (_gammaPricer) _gammaPricer->onOrderTerminal(localid);
        }
        // Combo terminal routing: a canceled leg must reach the combo state
        // machine, otherwise a leg2 cancel silently leaves leg1 exposed.
        if (isCanceled && !_activeCombos.empty()) {
            for (auto& combo : _activeCombos) {
                auto spread = std::dynamic_pointer_cast<wt_option::SpreadComboOrder>(combo);
                if (spread) {
                    spread->onLegTerminal(localid, true, static_cast<uint32_t>(leftQty));
                    spread->legOrderTerminal(localid, false);   // P1-d/W5 audit record
                }
                auto syn = std::dynamic_pointer_cast<wt_option::SynComboOrder>(combo);
                if (syn) {
                    syn->onLegTerminal(localid, true, static_cast<uint32_t>(leftQty));
                    syn->legOrderTerminal(localid, false);
                }
                auto sim = std::dynamic_pointer_cast<wt_option::SimulComboOrder>(combo);
                if (sim) {
                    sim->onLegTerminal(localid, true, static_cast<uint32_t>(leftQty));
                    sim->legOrderTerminal(localid, false);
                }
            }
        }
        if (isCanceled) {
            WTSLogger::log_by_cat("om_recovery", LL_DEBUG,
                "HftOptionStrategy order canceled: {} id={}", code, localid);
        }

        // B2: record done/cancel in the anomaly guard
        _orderRegistry.onOrderDone(localid, isCanceled, leftQty);
        // P0-3: journal the terminal state and reconcile against the expected-
        // live set (a survivor we knew about is no longer "expected").
        _orderJournal.done(localid, isCanceled, leftQty,
                           _ctx ? _timeService.nowSeconds(_ctx) : 0.0);
        _journalLiveExpected.erase(localid);

        // Forward to OQM (order status tracking), including future OQMs.
        if (_otg) {
            wt_option::OptionQuoteManager* qm = nullptr;
            auto otd = _otg->getTradingData(code);
            if (otd) qm = otd->getQuoteManager().get();
            if (!qm) {
                auto utd = _otg->getUnderlyingTradingData(code);
                if (utd) qm = utd->getQuoteManager().get();
            }
            if (qm) {
                qm->setTickTimestampUs(_tickTimestampUs);
                // Set current time for QuoteStatistics (HHMM + sec_in_min)
                if (_ctx) {
                    uint32_t curTime = _ctx->stra_get_time();
                    uint32_t secs = _ctx->stra_get_secs();
                    qm->setCurrentTime(curTime, (secs / 1000) % 60);   // P2-1: SSmmm
                }
                qm->onOrderStatusChange(localid, isBuy, totalQty, leftQty, price, isCanceled);
            }
        }

        // Enhancement: PositionOffsetMgr - track sent/cancelled orders
        // for frozen position tracking (close-today/prev availability)
        {
            auto oit = _positionOffsets.find(code);
            if (oit != _positionOffsets.end()) {
                if (isCanceled) {
                    // Order was cancelled - free the REMAINING frozen qty.
                    // P1-4: totalQty-leftQty is the FILLED portion (already
                    // unfrozen by onFill); freezing happened for the full
                    // qty at send.  Passing the filled count would leave
                    // (leftQty) permanently frozen once sent-tracking is
                    // wired into the executor path.
                    oit->second->onOrderCancelled(isBuy,
                        static_cast<uint32_t>(leftQty), false);
                }
                // Note: onOrderSent (freeze at send) is only reachable with
                // open/close intent, which the engine callback chain does not
                // carry — the frozen counters stay 0 until that plumbing
                // exists, so today/prev buckets are driven by broker position
                // snapshots only.
            }
        }

        // B14/3.3: record retirement lives in the registry (done flag +
        // capacity/age purge in the timer callback).  The deviation policy
        // skips done records at fill time, so no separate per-checker
        // cleanup is needed here.

        // Mark for refresh: order status change affects OQM state
        _needsRefresh = true;

        // P1 UI: incremental order hint
        if (_uiBridge) {
            wt_option::UiEventFrame ev;
            ev.type = wt_option::UiEventType::Order;
            ev.seq = _batchCount;
            ev.tsWallMs = wt_option::UiBridge::wallMsNow();
            ev.id = localid;
            ev.code = code;
            ev.buy = isBuy;
            ev.qty = totalQty;
            ev.left = leftQty;
            ev.px = price;
            ev.canceled = isCanceled;
            if (const auto* rec = _orderRegistry.get(localid))
                ev.tag = static_cast<uint8_t>(rec->tag);   // P1 batch-4.3
            _uiBridge->pushEvent(ev);
        }
    };

    // P1-1: entrust failure (worker thread).  WT sends NO terminal on_order
    // after on_entrust(bSuccess=false), so the OQM OrderState must be cleared
    // here — otherwise the phantom order blocks its price level forever
    // (getMissingPriceLevelSize sees live size => missing==0 => never re-sent)
    // and the reject-retry mechanism never triggers.
    cbs.on_entrust = [this](uint32_t localid, bool success, bool permanent) {
        if (success) return;
        // A rejected hedge order must not leave the in-flight latch stuck;
        // Reject drives the coordinator's exponential fire backoff.
        // ⑥ (live-pressure-test): ONLY hedge-tagged orders drive the backoff —
        // the entrust-failure path had no tag filter, so every OQM option-quote
        // reject drove the hedge reject streak to 461 on 11-30 (cap 32x).
        if (const auto* rec = _orderRegistry.get(localid);
            rec && rec->tag == wt_option::OrderTag::Hedge)
            _hedgeCoord.onTerminal(localid, wt_option::OptionHedgeCoordinator::TermAction::Reject);
        else
            _hedgeCoord.onTerminal(localid, wt_option::OptionHedgeCoordinator::TermAction::Ignore);
        // Bridge the double report: the terminal on_order(canceled) that
        // follows an insert-reject would otherwise clear the backoff streak
        // right after this call incremented it (audit 11-20 night).
        if (const auto* rec = _orderRegistry.get(localid);
            rec && rec->tag == wt_option::OrderTag::Hedge)
            _hedgeRejectedIds.insert(localid);
        // 3.3: mark the registry record rejected (WT sends no terminal
        // on_order afterwards); late fills on it are classified unknown.
        _orderRegistry.onOrderRejected(localid);
        _orderJournal.rejected(localid, _ctx ? _timeService.nowSeconds(_ctx) : 0.0);
        _journalLiveExpected.erase(localid);
        WTSLogger::log_by_cat("om_recovery", LL_WARN,
            "HftOptionStrategy entrust failed: id={}", localid);
        // P1 follow-up: a rejected HEDGE leg leaves naked delta on the book
        // (observed 2026-11-20 night: SimNow rejects every futures open once
        // the account's position/fund limit is hit — delta_excess stayed at
        // 500-850 tons).  Hedge orders bypass the OQM ladder entirely, so
        // without this alert the nakedness was invisible outside log grep.
        if (const auto* rec = _orderRegistry.get(localid); rec && rec->tag == wt_option::OrderTag::Hedge) {
            pushUiAlert(2, fmt::format(
                "HEDGE order rejected: {} {} id={} — naked delta, check account limits",
                rec->code, rec->isBuy ? "buy" : "sell", localid));
        }

        // v4 P1b: a rejected reducing-direction order feeds the fail-streak
        // gate (reducing channel failing while exposure sits over limit).
        // ⑦: same deliberate-tag gate as the fill/order anchors.
        if (const auto* rec = _orderRegistry.get(localid); rec && _risk &&
            (rec->tag == wt_option::OrderTag::Hedge ||
             rec->tag == wt_option::OrderTag::Scanner)) {
            const double pd = _risk->getPortfolioDelta();
            const auto pg = _risk->getPositionGreeks();
            const double pv = pg ? pg->vega() : 0.0;
            if (wt_option::quote_risk::isReducingOrder(rec->isBuy, pd, pv))
                noteReducingReject();
        }

        // P1-d/W5: rejected combo legs go terminal in the audit records too.
        for (auto& combo : _activeCombos)
            combo->legOrderTerminal(localid, true);
        // Clear the phantom order in whichever OQM owns it (option or future).
        bool cleared = false;
        wt_option::OptionQuoteManager* rejectOwner = nullptr;
        if (_grid) {
            for (const auto& od : _grid->getAllOptions()) {
                if (!od) continue;
                auto otd = od->getTradingData();
                if (otd && otd->getQuoteManager() &&
                    otd->getQuoteManager()->onOrderRejected(localid)) {
                    cleared = true;
                    rejectOwner = otd->getQuoteManager().get();
                    break;
                }
            }
        }
        if (!cleared && _otg) {
            for (const auto& pair : _otg->getAllUnderlyingTradingData()) {
                auto utd = pair.second;
                if (utd && utd->getQuoteManager() &&
                    utd->getQuoteManager()->onOrderRejected(localid)) {
                    cleared = true;
                    rejectOwner = utd->getQuoteManager().get();
                    break;
                }
            }
        }
        // ⑩ (live-pressure-test): permanent reject exhausts the retry budget
        // of the OWNING manager only — re-sending a position/funds-insufficient
        // quote just feeds the storm.
        if (permanent && rejectOwner)
            rejectOwner->notePermanentReject();
        if (!cleared) {
            WTSLogger::log_by_cat("om_recovery", LL_DEBUG,
                "entrust failure for unowned localid={} (manual/hot order?)", localid);
        }
        _needsRefresh = true;

        // P1 UI: entrust failure never produces a terminal on_order — the UI
        // would otherwise show the phantom order forever.
        if (_uiBridge) {
            wt_option::UiEventFrame ev;
            ev.type = wt_option::UiEventType::Reject;
            ev.seq = _batchCount;
            ev.tsWallMs = wt_option::UiBridge::wallMsNow();
            ev.id = localid;
            _uiBridge->pushEvent(ev);
        }
    };

    // Timer callback - trigger SLOW compute + session scheduling
    cbs.on_timer = [this](uint32_t curDate, uint32_t curSecOfDay) {
        // P2: quoting-duty metric — accumulate ENQUEUE-side payload seconds
        // (secOfDay + midnight-wrap base), not processing-time clocks:
        // queueing delay then cannot skew the ratio run-to-run.  The state
        // sampled is `_traderCtx->enabled` as-is: Panic keeps enabled=true
        // (quoting continues in protective mode), which is intentional —
        // QuoteDuty measures whether the quote pipeline runs at all, not
        // whether it runs cleanly (panic share is visible in TradingState
        // logs).
        {
            if (_dutyLastSecOfDay > 0 && curSecOfDay < _dutyLastSecOfDay)
                _dutyEpochBase += 86400.0;   // midnight wrap
            const double simNow = _dutyEpochBase + static_cast<double>(curSecOfDay);
            if (_dutyLastSimT > 0 && _traderCtx && _traderCtx->enabled.load())
                _dutyAccumSec += simNow - _dutyLastSimT;
            _dutyLastSimT = simNow;
            _dutyLastSecOfDay = curSecOfDay;
            if (_dutyWinStartT <= 0) _dutyWinStartT = simNow;
            _dutyWinEndT = simNow;
        }

        // 3.3/3.6: capacity+age purge of finished order records (bound
        // memory).  The age floor (graceSeconds) keeps the late-fill
        // attribution window open across session boundaries.
        _orderRegistry.purgeDone(_attrKeepMaxRecs, static_cast<double>(_attrGraceSec));

        // B4: Session-based mid-day stop/resume scheduling.
        // Level-triggered: curSec is the ENQUEUE-time seconds-of-day carried
        // in the event payload (never read live here — see the enqueue site).
        // T1-4: the same payload clock anchors ExpiryData's intraday fraction
        // (was wall-clock — audit 2026-11-13 v2).
        if (_grid) _grid->setCurSecOfDay(curSecOfDay);
        if (_sessionInfo && _ctg && _traderCtx) {
            const uint32_t curSec = curSecOfDay;

            // P1 (2026-11-19): drop STALE timer events. The payload clock is
            // the ENQUEUE-time seconds-of-day; under load events queue up and
            // are processed late and OUT OF ORDER. A level-triggered consumer
            // must not run an old event after a newer one — observed 11:30:30:
            // the close-stop event (curSec=41400) ran, then a backlogged
            // 11:29:11 event (curSec=41351, still inside the quotable zone)
            // immediately "resumed", flipping the state back out of
            // SessionStopped. Skip anything not newer than what we handled.
            //
            // P0-7 (framework-alignment-upgrade-plan-20261204 §8.2): the skip
            // must be MIDNIGHT-AWARE — curSec is seconds-of-day and wraps
            // 86399 -> 0; a wrap is FORWARD progress, not staleness.  Without
            // this, every timer after the first midnight (curSec < 86399) was
            // skipped as "stale" and B4 scheduling (session stop/resume,
            // close flatten) died for the rest of the run — the 11-19
            // stale-skip silently broke every continuous multi-day replay
            // (the 11-13 golden baseline predates it).  A genuine pre-midnight
            // stale event cannot arrive after a post-midnight one: timers are
            // enqueued in sim-time order from the single on_tick producer and
            // delivered FIFO, so wrap detection on the raw clock is safe.
            const bool b4MidnightWrap = (_b4LastCurSec > 20u * 3600u
                                         && curSec < 20u * 3600u);
            if (!b4MidnightWrap && curSec <= _b4LastCurSec) {
                // stale; still keep the grid clock fresh above
            } else {
            _b4LastCurSec = curSec;

            const auto& sections = _sessionInfo->getTradingSections();
            // B4 (level-triggered): derive the desired quoting state from the
            // absolute time on EVERY timer event instead of detecting section
            // window edges.  A timer delayed under load fires the transition
            // late-but-never-never (previously a window with no processed
            // timer lost the stop or the resume for the whole section —
            // observed as QuoteDuty 25.8% vs 100% run-to-run).
            if (_secSecs.empty()) {
                for (const auto& sec : sections) {
                    uint32_t s = (sec.first_raw / 100) * 3600 + (sec.first_raw % 100) * 60;
                    uint32_t e = (sec.second_raw / 100) * 3600 + (sec.second_raw % 100) * 60;
                    if (e <= s) e += 86400;      // cross-midnight (2100-0100)
                    _secSecs.emplace_back(s, e);
                }
            }
            const bool wantQuote = isInQuotableZone(curSec, _secSecs,
                                                    _stopLeadSeconds, _resumeLagSeconds);
            if (!_b4Primed) {
                // Startup reconcile (first timer event ever): the CTG has
                // been quoting since on_init.  If the market is already
                // inside a stop zone, stop NOW (real transition, safe); if
                // it is quotable, do nothing — _sessionStopped is already
                // false and resumeTrading() must NOT be called without a
                // preceding stop (the session-stop state machine is not
                // idempotent).
                _b4Primed = true;
                if (!wantQuote) {
                    _ctg->tradingStopMidDay();
                    _sessionStopped = true;
                    WTSLogger::log_by_cat("om_recovery", LL_WARN,
                        "Session stop (startup reconcile): curSec={} not in quotable zone",
                        curSec);
                }
            } else if (wantQuote && _sessionStopped) {
                _ctg->resumeTrading();
                _sessionStopped = false;
                disarmCloseFlatten();
                WTSLogger::log_by_cat("om_recovery", LL_INFO,
                    "Session resume: curSec={} lag={}s", curSec, _resumeLagSeconds);
            } else if (!wantQuote && !_sessionStopped) {
                _ctg->tradingStopMidDay();
                _sessionStopped = true;
                WTSLogger::log_by_cat("om_recovery", LL_WARN,
                    "Session stop: curSec={} lead={}s", curSec, _stopLeadSeconds);
            }

            // Close-flatten arming (level-triggered, same rationale): arm
            // while curSec is within (C - lead, C] before each daily close C
            // (derived from the framework session info via the median-gap
            // rule), and disarm on the FIRST event past C — an unfilled
            // flatten order must be pulled the moment the close passes, not
            // up to 120s later (a resting order can be matched by the
            // reopening tick at a stale level).  The disarm branch is the
            // exact complement of the arm branch; in particular it must NOT
            // key on "any close already passed today" — that predicate is
            // true all day long and would disarm/re-arm every timer event
            // inside the arm window (observed: 239 oscillations per replay).
            if (_deltaHedgeEnable && _closeFlattenLead > 0) {
                if (!_closeSectionEndsComputed)
                    computeCloseSectionEnds();
                uint32_t windowClose = 0;
                bool inArmZone = false;
                for (uint32_t closeEnd : _closeSectionEnds) {
                    const double dClose = static_cast<double>(closeEnd)
                                        - static_cast<double>(curSec);
                    if (dClose <= _closeFlattenLead && dClose > 0) {
                        inArmZone = true;
                        windowClose = closeEnd;
                        break;
                    }
                }
                if (inArmZone && !_closeFlattenActive) {
                    _closeFlattenActive = true;
                    // P1 batch-3.1: GetFlat is a first-class mode (reduce-only,
                    // aggressive hedge leg) — the arbiter keeps Panic/Disabled
                    // above it and blocks unrelated downgrades while active.
                    setState(wt_option::TradingStateType::GetFlat, "close_flatten_armed");
                    WTSLogger::log_by_cat("om_recovery", LL_INFO,
                        "Close flatten armed: {}s before daily close (section end {}s), hedging portfolio delta to 0",
                        (uint32_t)_closeFlattenLead, windowClose);
                } else if (!inArmZone && _closeFlattenActive) {
                    disarmCloseFlatten();
                    setState(wt_option::TradingStateType::Normal, "close_flatten_disarmed");
                    WTSLogger::log_by_cat("om_recovery", LL_INFO,
                        "Close flatten disarmed: close passed, pulling unfilled orders");
                }
            }
            }   // P1: end of the stale-event else block
        }

        // Path 1: periodic vol-fit. async mode (default): build snapshots and
        // let SingleFlightTaskRunner fit off-thread; sync mode (fitter.mode:
        // "sync"): drive the legacy PeriodicCurveFitter on the worker thread
        // (backtest determinism / fit debugging).
        if (_traderCtx && _traderCtx->enabled) {
            if (_volFitMode == "sync") {
                if (_blackPricer && _blackPricer->triggerDoFit())
                    WTSLogger::log_by_cat("om_recovery", LL_DEBUG, "PeriodicCurveFitter fit completed");
            } else if (submitAsyncVolFit()) {
                WTSLogger::log_by_cat("om_recovery", LL_DEBUG, "AsyncVolFitter snapshot submitted");
            }
        }

        // Pricer timeout retry (equivalent to onComputeValuesTimeout):
        // If the underlying hasn't changed but interval elapsed, force a
        // recompute to catch vol curve / time decay changes.
        if (_grid && _pricer && _traderCtx && _traderCtx->enabled) {
            double now = _timeService.nowSeconds(_ctx);
            if ((now - _lastComputeTime) >= _minComputeInterval * 5) {
                _lastComputeTime = now;
                _underlyingChanged = false;
                if (_compositePricer) {
                    const uint64_t nowMs = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch()).count());
                    _compositePricer->setMarketTime(nowMs, _marketStaleTimeoutMs);
                }
                _grid->computeValues(_pricer.get());
            }
        }

        // B4: Retry dropped quotes - if CTG has pending dropped quotes
        // from a previous TPS-limited cycle, trigger a refresh to process them.
        // Note: refresh() here also handles the case where computeValues was
        // triggered by onFitCompleted (above) via listener auto-refresh, but
        // the pending quotes may need draining. drainPendingQuotes is always
        // safe to call (no-op if empty).
        if (_ctg && _traderCtx && _traderCtx->enabled) {
            _ctg->drainPendingQuotes();
        }
    };

    // Session callback
    cbs.on_session = [this](uint32_t tdate, bool isBegin) {
        if (isBegin) {
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "HftOptionStrategy session begin: {}", tdate);
            // Rebase the continuous clock at the session boundary.  Overnight
            // sessions keep the same trading date, so the wrap detector in
            // OptionTimeService is responsible for the actual midnight jump.
            _timeService.reset();
            _tstate.underlyingReady = false;
            // P0-3: open today's order journal and load the previous run's
            // reconcile view (expected-live + all-issued).  A mid-day restart
            // appends to the same file, so the survivor set is exact.
            {
                const double nowSec = _ctx ? _timeService.nowSeconds(_ctx) : 0.0;
                if (!_orderJournal.open("journals", tdate)) {
                    WTSLogger::log_by_cat("om_recovery", LL_WARN,
                        "P0-3: order journal open failed for tdate={} — reconcile degraded", tdate);
                }
                auto rc = wt_option::OrderJournal::loadReconcile(_orderJournal.path());
                _journalLiveExpected = std::move(rc.live);
                _journalAllIssued = std::move(rc.allIssued);
                if (!_journalLiveExpected.empty() || !_journalAllIssued.empty()) {
                    WTSLogger::log_by_cat("om_recovery", LL_INFO,
                        "P0-3 journal reconcile: tdate={} expectedLive={} allIssued={} (from previous run)",
                        tdate, _journalLiveExpected.size(), _journalAllIssued.size());
                }
            }
            setState(_tstate.channelReady ? wt_option::TradingStateType::Recovering
                                          : wt_option::TradingStateType::Disabled,
                     "session_begin");
            if (_grid) {
                _grid->setCurrentDate(tdate);
                // Refresh days-to-expiration for all expiries (fixes stale maturity)
                // Phase 2: ExpiryLifecycle owns refresh/purge/roll.
                wt_option::OptionExpiryLifecycle::onSessionBegin(*_grid);
            }
            // B07 fix: reset OQM lifetime counters — without this, MaxCancel /
            // MaxNewOrders / hard_flat thresholds permanently lock all quoting
            if (_otg) _otg->onSessionBegin();

            // P0 fix (2026-11-25): boundary reset (NOT reconcile) — guards
            // re-baseline from the next broker snapshot. reconcile() here
            // stamped brokerPos=0 into fresh guards and the first snapshot
            // disabled 24+ contracts (observed 00:35:22 2026-11-25).
            for (auto& [gcode, guard] : _positionGuards)
                if (guard) guard->reset();
            _forbiddenBackoff.clear();

            // P1 audit fix: re-ingest the same day's analysis series so the
            // truncate-rewrite flush keeps pre-restart history (append mode
            // used to duplicate every pre-restart minute).
            if (_analysisEnable && _curSessionDate != 0) {
                const size_t nSeeded = _analysisRecorder.loadDay(_curSessionDate);
                if (nSeeded > 0)
                    WTSLogger::log_by_cat("om_recovery", LL_INFO,
                        "AnalysisRecorder: {} rows re-ingested for {} (same-day restart)",
                        nSeeded, _curSessionDate);
            }

            // P1 follow-up (audit #4): same-day restart restores the OQM
            // counters the session-end dump wrote (dumpCountersCsv exported
            // them all along; only the restore half was missing).  Cross-day
            // starts find no file and begin at zero — the exchange counts
            // per trading day, so that is exactly right.
            if (_otg && _curSessionDate != 0) {
                std::string oqmPath = fmt::format(
                    "outputs_option/oqm_counters_{}.csv", _curSessionDate);
                const size_t n = _otg->restoreCountersFrom(oqmPath);
                if (n > 0)
                    WTSLogger::log_by_cat("om_recovery", LL_INFO,
                        "OQM counters restored from {} ({} codes, same-day restart)",
                        oqmPath, n);
            }

            // B20b: reset per-instrument PnL ledgers at the session boundary.
            // Signal latches alone are not enough; otherwise a long-running
            // process carries yesterday's realized PnL into today's limit.
            // P1-5: seed the carried position + last known preClose so fills
            // that arrive BEFORE the first tick of the day realize against
            // the overnight basis instead of 0.
            if (_otg) {
                for (const auto& pair : _otg->getAllUnderlyingTradingData()) {
                    if (pair.second) {
                        const int32_t carried = static_cast<int32_t>(_positionBook.net(pair.first));
                        _pnlPendingInit.insert(pair.first);
                        double basis = 0.0;
                        auto pcIt = _preCloseCache.find(pair.first);
                        if (pcIt != _preCloseCache.end()) basis = pcIt->second;
                        pair.second->getPnlTracker()->resetSession(carried, basis);
                    }
                }
            }
            if (_grid) {
                for (const auto& od : _grid->getAllOptions()) {
                    if (od && od->getTradingData()) {
                        const int32_t carried = static_cast<int32_t>(_positionBook.net(od->getCode()));
                        _pnlPendingInit.insert(od->getCode());
                        double basis = 0.0;
                        auto pcIt = _preCloseCache.find(od->getCode());
                        if (pcIt != _preCloseCache.end()) basis = pcIt->second;
                        od->getTradingData()->getPnlTracker()->resetSession(carried, basis);
                    }
                }
            }
            // Re-arm every broker-known code too (including codes not currently
            // in grid/OTG). Known zero-position instruments were inserted by
            // the two resetSession loops above, preserving legacy coverage
            // without operator[] silently inserting them into the position book.
            for (const auto& [posCode, instrumentPos] : _positionBook.view()) {
                (void)instrumentPos;
                _pnlPendingInit.insert(posCode);
            }

            // B2: archive the anomaly counters of the session that just
            // ended, then clear them.  ORDER RECORDS ARE NOT RESET at the
            // boundary anymore — exportFillAttribution marks them exported
            // and the grace-window purge (session begin + timer) reclaims
            // them later, so late fills keep their attribution instead of
            // degrading to "unknown".
            if (_curSessionDate != 0) {
                WTSLogger::log_by_cat("om_recovery", LL_INFO,
                    "OrderAnomaly: session {} closed with unknown={} lateAfterDone={} overfill={}",
                    _curSessionDate, _orderRegistry.unknownFillCount(),
                    _orderRegistry.lateAfterDoneCount(), _orderRegistry.overfillCount());
            }
            _orderRegistry.resetCounters();
            _orderRegistry.purgeDone(_attrKeepMaxRecs, static_cast<double>(_attrGraceSec));
            // From here on, new order records belong to the new session
            // (late fills arriving before this point stay attributed to the
            // session that just ended).
            _curSessionDate = tdate;
            // B2: startup replay precedes the session callback, so its rewrite
            // necessarily had tdate=0. Normalize once now that the trading day
            // is authoritative; expired per-expiry keys are filtered again.
            persistHotParamsForSession();
            // QuoteDuty window resets: the denominator is derived at session
            // end from the FIRST/LAST timer payload times of the session
            // (tick-active window) — both payload-based, so the ratio is
            // reproducible across runs.
            {
                _dutyWinStartT = 0;
                _dutyWinEndT = 0;
                _dutyLastSimT = 0;      // numerator restarts at the first timer event
                _dutyLastSecOfDay = 0;  // (wrap detector reset; epoch base carries)
                // T0-3: snapshot queue drops for the per-session delta logged
                // at session end (queue integrity as a measured quantity).
                _aepDropsSessionStart = _async ? _async->queueDrops() : 0;
            }

            // Market-readiness: yesterday's curves are stale for today's
            // market.  Clear fit-ready on every expiry until a fresh fit with
            // sufficient live points publishes — the pricer turns this into
            // priced=false, so no theo-based quoting/scanning happens on
            // stale/default curves at the open.
            if (_grid) {
                _expFitPublishT.clear();   // yesterday's publish times are irrelevant
                disarmCloseFlatten();      // defensive: disarm across the boundary
                size_t n = 0;
                for (const auto& [exp, ed] : _grid->expiries())
                    if (ed) { setExpiryFitReady(exp, false, "session open — awaiting first fit"); ++n; }
                if (n > 0)
                    WTSLogger::log_by_cat("om_recovery", LL_INFO,
                        "MarketReadiness: {} expiries blocked at session open (awaiting first vol fit)", n);
            }
            // B20 fix: clear risk-signal latches (PnlLimit panic used to
            // survive across sessions until process restart)
            if (_compositePricer) {
                for (auto& sig : _compositePricer->getRiskSignals())
                    sig->reset();
            }
            // A6: Start scanners
            _scanCoord.startAll();
            // B9: Clear expiration simulator / attribute maps for new session
            if (_expSim) _expSim->clear();
            if (_attrPub) _attrPub->clear();
            // B10: Initialize value writer for new session
            if (_valWriter) _valWriter->init(tdate);
            // QuoteStatistics: reset for new session
            _quoteStats.onSessionBegin(tdate);
            _dailyOpenByExp.clear();   // P1 batch-4.4: per-trading-day opening budget
        } else {
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "HftOptionStrategy session end: {}", tdate);
            _curSessionDate = tdate;   // records issued between here and the
                                       // next begin still belong to this session
            setState(wt_option::TradingStateType::Disabled, "session_end");
            // Phase 2: ExpiryLifecycle owns the session-end hard stop.
            // Compatibility adapter at this once-per-session boundary keeps
            // the existing Σ|net| alert semantics (not long+short gross).
            std::unordered_map<std::string, double> sessionNet;
            for (const auto& [posCode, instrumentPos] : _positionBook.view())
                sessionNet.emplace(posCode, instrumentPos.net());
            wt_option::OptionExpiryLifecycle::onSessionEnd(_ctx, sessionNet,
                [](double gross, size_t codes) {
                    WTSLogger::log_by_cat("om_recovery", LL_ERROR,
                        "HftOptionStrategy session_end: non-zero gross position {:.0f} lots across {} codes (manual/next-session closeout required)",
                        gross, codes);
                });
            // A6: Stop scanners
            _scanCoord.stopAll();
            // B9: ExpirationSimulator — run the daily settlement before the
            // summary so it has data (was permanently "0 day results"):
            // settlement PnL for contracts that expired today, mark-to-mid
            // for still-open ones; trading PnL comes from recorded fills.
            // P2-4: pass per-expiry underlying prices (multi-series setups
            // settled non-front expiries off the GLOBAL underlying before).
            if (_expSim) {
                _expSim->checkExpiration(tdate,
                    _grid ? _grid->getUnderlyingPrice() : 0.0,
                    _grid ? &_grid->expiries() : nullptr);
                _expSim->printSummary();
            }
            // 3.6: export fill-quality attribution (append-only delta rows;
            // records survive the boundary and are reclaimed by the
            // grace-window purge at the next session begin).
            if (_attrEnable)
                exportFillAttribution(tdate);
            // B10: Close value writer at session end
            if (_valWriter) _valWriter->close();
            // QuoteStatistics: print session summary
            _quoteStats.onSessionEnd();
            _analysisRecorder.flush(_timeService.nowSeconds(_ctx), _curSessionDate);   // P1 batch-6.0
            // P2: quoting-duty — enabled sim-seconds (pipeline running, panic
            // included by design) vs the session's tick-active window
            // (first→last timer payload time).  Low duty WITH visible risk
            // blocks is expected; low duty WITHOUT blocks means the quote
            // pipeline itself stalls.
            {
                const double winSec = (_dutyWinEndT > _dutyWinStartT)
                    ? (_dutyWinEndT - _dutyWinStartT) : 0.0;
                const double pct = winSec > 0 ? 100.0 * _dutyAccumSec / winSec : 0.0;
                WTSLogger::log_by_cat("om_recovery", LL_INFO,
                    "QuoteDuty session {}: enabled {:.1f}s of {:.1f}s tick-active ({:.1f}%)",
                    tdate, _dutyAccumSec, winSec, pct);
            }
            _dutyAccumSec = 0;
            _dutyWinStartT = 0;
            _dutyWinEndT = 0;
            // T0-3: queue-integrity metrics, one line per session. Event
            // reliability is a continuously MEASURED quantity from here on
            // (drops/depths), not only a one-time design argument; batch
            // latency percentiles are cumulative since strategy start.
            if (_async) {
                const uint64_t totalEv = _async->totalEvents();
                const uint64_t dropsDelta = _async->queueDrops() - _aepDropsSessionStart;
                const size_t ovfDepth = _async->mdOverflowDepth();
                const size_t trdDepth = _async->traderDepth();
                const double p50 = _batchLatencyUs.p50();
                const double p95 = _batchLatencyUs.p95();
                WTSLogger::log_by_cat("om_recovery", LL_INFO,
                    "AEP session {}: events={} dropsDelta={} mdOverflowDepth={} traderQueueDepth={} batchLatency p50={:.0f}us p95={:.0f}us",
                    tdate, totalEv, dropsDelta, ovfDepth, trdDepth, p50, p95);
                // CSV sidecar: the log line above can race process exit
                // (spdlog flush_every(2s), no flush API exposed) and lose the
                // FINAL session's row.  An ofstream with explicit close is
                // deterministic, and the append-only ledger accumulates
                // across sessions for run-over-run comparison.  The replay
                // script clears it per run, same as the Runner logs.
                const char* csvPath = "outputs_bt/aep_metrics.csv";
                {
                    std::ifstream probe(csvPath);
                    const bool needHeader = !probe.good();
                    probe.close();
                    std::ofstream csv(csvPath, std::ios::app);
                    if (csv) {
                        if (needHeader)
                            csv << "tdate,totalEvents,dropsDelta,mdOverflowDepth,traderQueueDepth,batchP50Us,batchP95Us\n";
                        csv << tdate << ',' << totalEv << ',' << dropsDelta << ','
                            << ovfDepth << ',' << trdDepth << ','
                            << static_cast<uint64_t>(p50 + 0.5) << ','
                            << static_cast<uint64_t>(p95 + 0.5) << '\n';
                    }
                }
            }
            // C5: dump OQM lifetime counters for exchange-report reconciliation
            if (_otg) {
                std::string path = fmt::format("outputs_option/oqm_counters_{}.csv", tdate);
                _otg->dumpCountersCsv(path);
                WTSLogger::log_by_cat("om_recovery", LL_INFO,
                    "OQM counters dumped to {}", path);
            }
        }
    };

    // A1: Position callback — full four-tuple now flows through the async
    // processor (prevol/preavail were previously dropped on the floor)
    cbs.on_position = [this](const std::string& code, bool isLong,
                             double prevol, double preavail,
                             double newvol, double newavail) {
        // PositionBook is the sole authoritative store for long/short plus
        // prev/new availability; all net consumers read this same update.
        _positionBook.onBrokerPosition(code, isLong, prevol, preavail, newvol, newavail);
        const auto& fullPos = _positionBook.get(code);
        const double pos = fullPos.net();
        // 12-02 UI audit: remember the snapshot net — the first-tick tracker
        // init reads this (not the live book) so a reconnect clearAll cannot
        // wipe carried positions to 0.
        _snapshotPos[code] = static_cast<int32_t>(pos);

        if (_risk) {
            // Initialize option RiskData from the broker snapshot as well as
            // hedge data; otherwise restart/overnight option Greeks are empty.
            auto rd = _risk->get(code);
            if (rd)
                rd->setPosition(static_cast<int32_t>(pos));
            if (!CodeHelper::isStdChnFutOptCode(code.c_str()))
                _risk->setHedgePosition(code, static_cast<int32_t>(pos));
        }
        // P1 (2026-11-18): only arm a pending-init when the tracker's basis has
        // never been seeded — otherwise every broker snapshot (periodic pos
        // refresh) would re-run initPosition and reset lastfillpx to preClose,
        // making floating PnL jump into checkRiskLimitsEx (spurious panics).
        if (!_pnlInited.count(code)) {
            _pnlPendingInit.insert(code);
        } else if (pos != 0) {
            // 12-02 UI audit: a reconnect session-begin re-arms the first-tick
            // init while the book is momentarily empty (channel_ready clearAll
            // lands before the snapshots), wiping a correct seed to 0 — the
            // guard above then locked it there for the rest of the session
            // (25/26 position legs showed pnl 0.00). Re-arm when the tracker
            // provably lost the carried position: it holds 0 while the broker
            // reports non-zero. getPosition()==0 keeps the re-seed safe — any
            // fill would have moved it off 0, and initPosition preserves the
            // realized aggregates (PnlTracker.cpp:114).
            bool lost = false;
            if (_otg) {
                auto utd = _otg->getUnderlyingTradingData(code);
                if (utd && utd->getPnlTracker() &&
                    utd->getPnlTracker()->getPosition() == 0)
                    lost = true;
                auto otd = _otg->getTradingData(code);
                if (otd && otd->getPnlTracker() &&
                    otd->getPnlTracker()->getPosition() == 0)
                    lost = true;
            }
            if (lost)
                _pnlPendingInit.insert(code);
        }

        // Enhancement: PositionGuard - consume the authoritative full snapshot
        // P0 fix (2026-11-24): feed the guard ONLY on the short edge. The
        // adapter emits two callbacks per contract — long side first, then
        // short side (TraderAdapter.cpp:1680-1681) — and the guard
        // initializes from the FIRST callback. Feeding the long edge handed
        // it a half-updated book (net of long minus the stale short), so the
        // short edge landing registered as a discrepancy and disabled the
        // contract: 32 false disables on the 00:33 restart, 21 on 22:01,
        // 6,512 DISCREPANCY lines over the day. The book is complete only
        // after the short edge. Side order is guaranteed by the adapter loop;
        // an adapter emitting short-then-long would degrade to
        // init-on-second-edge, which is still consistent, never one-sided.
        if (!isLong)
        {
            auto git = _positionGuards.find(code);
            if (git != _positionGuards.end())
                git->second->onBrokerPosition(fullPos);
        }

        // Offset manager receives long/short + today/prev availability split.
        auto oit = _positionOffsets.find(code);
        if (oit != _positionOffsets.end())
            oit->second->onPositionUpdate(fullPos);

        // Mark for refresh: position changes affect risk/quote sizing
        _needsRefresh = true;
    };

    // A3: Channel callback (processed in worker thread)
    cbs.on_channel = [this](bool isReady) {
        if (isReady) {
            WTSLogger::log_by_cat("om_recovery", LL_INFO, "channel_ready (worker)");
            // Restart/reconnect recovery: do not quote immediately.  Wait for
            // broker position snapshots and a fresh underlying tick, and sweep
            // any orders that survived the restart before enabling trading.
            _tstate.channelReady = true;
            _tstate.underlyingReady = false;
            _positionBook.clearAll();
            // P1 (2026-11-19): a mid-break startup reconciles to SessionStopped
            // BEFORE the trading channel finishes logging in. channel_ready
            // must NOT downgrade that back to Recovering — the UI would show
            // "recovering" through the whole break (observed 12:37:49 stop →
            // 12:37:53 channel_ready -> Recovering). Session scheduling owns
            // the state while stopped; 13:30 session_resume hands it to
            // Recovering and the first tick completes recovery as usual.
            if (_tstate.type != wt_option::TradingStateType::SessionStopped)
                setState(wt_option::TradingStateType::Recovering, "channel_ready");
            if (_ctx) {
                _ctx->stra_cancel_all("");  // exchange-side recovery sweep
                WTSLogger::log_by_cat("om_recovery", LL_WARN,
                    "Recovery: exchange order sweep issued; waiting for broker snapshots and first underlying tick");
            }
            // D: recovery sweep issued — lift the fail-safe fence so quoting
            // may resume once the state machine returns to Normal.
            _channelDown = false;

            // P0 fix (2026-11-24): on a mid-session restart the session-begin
            // callback fires BEFORE any OTD/OQM exists, so the B07 counter
            // reset never reached a single manager for the whole trading day
            // (0 "counters reset" logs on 11-24) — every contract that ate 3
            // entrust rejects stayed latched in REJECT-ONLY until the process
            // restart, and day-session quoting ran at zero orders. Run the
            // same reset HERE, when the OTDs exist, and reset the guards so
            // a restart re-baselines them from the next broker snapshot
            // (reset, NOT reconcile — see the session-begin hook).
            // ④c (2026-12-01, live-pressure-test): guards ONLY — the per-DAY
            // exchange-cancel mirror must survive a reconnect (10:16 reset
            // granted a fresh 500 and P.86000 reached 684).
            if (_otg)
                _otg->onChannelReady();
            for (auto& [gcode, guard] : _positionGuards)
                if (guard) guard->reset();
            _forbiddenBackoff.clear();   // recovery re-probes every code
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "channel_ready: OQM counters reset, {} position guards reset",
                _positionGuards.size());
            // L2b (live-pressure-test-review 12-01): the session-begin
            // restoreCountersFrom is a silent no-op on a mid-day restart —
            // OTDs/OQMs are created only after channel_ready (chain load),
            // so the session-begin loop found zero managers and returned 0
            // without logging (no "OQM counters restored" all day on 12-01,
            // while C/P .92000 restarted from a fresh 500 budget and
            // re-crossed the 470 gate at 609/590). Restore HERE instead, on
            // the FIRST ready event, when the managers exist. Once per
            // process: ④c keeps counters across reconnects, and re-restoring
            // a ≤300s-stale CSV would clobber live counts on every
            // reconnect.
            if (_otg && !_oqmCountersRestored && _curSessionDate != 0) {
                _oqmCountersRestored = true;
                const std::string oqmPath = fmt::format(
                    "outputs_option/oqm_counters_{}.csv", _curSessionDate);
                const size_t n = _otg->restoreCountersFrom(oqmPath);
                if (n > 0)
                    WTSLogger::log_by_cat("om_recovery", LL_INFO,
                        "OQM counters restored from {} ({} codes, same-day restart)",
                        oqmPath, n);
            }
        } else {
            WTSLogger::log_by_cat("om_recovery", LL_WARN, "channel_lost (worker)");
            _tstate.channelReady = false;
            _tstate.underlyingReady = false;
            setState(wt_option::TradingStateType::Disabled, "channel_lost");
            if (_otg) _otg->disableAll();
            // Cancel all existing quotes on channel loss
            if (_ctg) {
                _ctg->refresh();
                _ctg->drainPendingQuotes();
            }
        }
    };

    _async->setCallbacks(cbs);
}

// ============================================================================
// setupSignals — config-driven selective signal loading.
// alpha-dimension-design-revision-20261204.md P1 rules:
//   - an enabled signal that the factory cannot create is a config ERROR;
//     under `signals.strict` (default true) alpha degrades EXPLICITLY to off
//     (forceAlphaOff) instead of silently falling back to legacy alpha;
//   - a signals.alpha section whose every entry is disabled means alpha OFF
//     — the pricer's signals mode never falls back to the legacy path.
// ============================================================================
void HftOptionStrategy::setupSignals()
{
    if (!_pricer || !cfgPtr_) return;

    WTSVariant* sigCfg = cfgPtr_->get("signals");
    if (!sigCfg) {
        WTSLogger::log_by_cat("om_signal", LL_INFO,
            "No signals config (alpha.mode resolves per config; legacy wgt_* "
            "path stays available)");
        return;
    }

    std::vector<wt_option::IAlphaSignal::Ptr> alphaSignals;
    WTSVariant* alphaArr = sigCfg->get("alpha");
    if (alphaArr && alphaArr->isArray()) {
        const bool strict = sigCfg->has("strict") ? sigCfg->getBoolean("strict") : true;
        for (uint32_t i = 0; i < alphaArr->size(); i++) {
            WTSVariant* s = alphaArr->get(i);
            if (!s->getBoolean("enable")) continue;
            std::string type = s->getCString("type");
            auto sig = wt_option::SignalFactory::instance().createAlpha(type);
            if (sig) {
                sig->init(s->get("params"));
                alphaSignals.push_back(sig);
                WTSLogger::log_by_cat("om_signal", LL_INFO,
                    "Alpha signal loaded: {} weight={}", type, sig->getWeight());
            } else {
                WTSLogger::log_by_cat("om_signal", LL_ERROR,
                    "Alpha signal NOT FOUND: {} — config asks for an enabled "
                    "signal that does not exist", type);
                if (strict && _compositePricer) {
                    // Explicit degrade to OFF; never fall back to legacy alpha.
                    alphaSignals.clear();
                    _compositePricer->forceAlphaOff();
                    WTSLogger::log_by_cat("om_signal", LL_ERROR,
                        "Alpha degraded to OFF (signals.strict=true): refuse "
                        "to run with a partially-loaded signal set");
                    break;
                }
            }
        }
        if (alphaSignals.empty() && _compositePricer
                && _compositePricer->effectiveAlphaMode() == wt_option::AlphaMode::Signals) {
            WTSLogger::log_by_cat("om_signal", LL_INFO,
                "signals.alpha present but no signal enabled/loaded — alpha is OFF "
                "(signals mode never falls back to legacy alpha)");
        }
    }

    std::vector<wt_option::IRiskSignal::Ptr> riskSignals;
    WTSVariant* riskArr = sigCfg->get("risk");
    if (riskArr && riskArr->isArray()) {
        for (uint32_t i = 0; i < riskArr->size(); i++) {
            WTSVariant* s = riskArr->get(i);
            if (!s->getBoolean("enable")) continue;
            std::string type = s->getCString("type");
            auto sig = wt_option::SignalFactory::instance().createRisk(type);
            if (sig) {
                sig->init(s->get("params"));
                riskSignals.push_back(sig);
                WTSLogger::log_by_cat("om_signal", LL_INFO, "Risk signal loaded: {}", type);
            } else {
                WTSLogger::log_by_cat("om_signal", LL_WARN,
                    "Risk signal not found: {}", type);
            }
        }
    }

    if (_compositePricer) {
        _compositePricer->setAlphaSignals(std::move(alphaSignals));
        _compositePricer->setRiskSignals(std::move(riskSignals));
    }
}

// ============================================================================
// setupPredictor — P3 underlying-direction model layer
// (alpha-dimension-design-revision-20261204.md §8).
//
//   predictor:
//     underlying_direction:
//       enable: false          # default off — replay-validate before enabling
//       type: ema_slope
//       params:
//         fast_sec: 20
//         warmup_sec: 300
//         min_samples: 50
//         max_abs_bps: 5
//         min_confidence: 0.6
//         min_signal_bps: 1.0
//         noise_floor_bps: 1.0
//         stale_sec: 10
//         horizon_sec: 30
//
// The strategy feeds it GLOBAL underlying prices only (never per-expiry
// underlyings, option theo, quote center or own orders) and pushes the
// bounded forecast into OptionGrid's forecast slot every tick; AtmSigSignal
// converts it to ΔF.  No predictor / disabled → slot stays empty → AtmSig
// contributes zero, identical to the pre-P3 behaviour.
// ============================================================================
void HftOptionStrategy::setupPredictor()
{
    if (!cfgPtr_) return;

    WTSVariant* predCfg = cfgPtr_->get("predictor");
    WTSVariant* udCfg = predCfg ? predCfg->get("underlying_direction") : nullptr;
    if (!udCfg) {
        WTSLogger::log_by_cat("om_signal", LL_INFO,
            "No predictor.underlying_direction config — AtmSig forecast slot "
            "stays empty (AtmSig alpha contributes 0)");
        return;
    }
    if (!udCfg->getBoolean("enable")) {
        WTSLogger::log_by_cat("om_signal", LL_INFO,
            "predictor.underlying_direction.enable=false — AtmSig forecast "
            "slot stays empty");
        return;
    }

    std::string type = udCfg->getCString("type");
    auto pred = wt_option::createDirectionPredictor(type);
    if (!pred) {
        WTSLogger::log_by_cat("om_signal", LL_ERROR,
            "predictor.underlying_direction type '{}' not found — no "
            "forecast will be published (AtmSig alpha stays 0)", type);
        return;
    }
    pred->init(udCfg->get("params"));
    _dirPredictor = std::move(pred);
    WTSLogger::log_by_cat("om_signal", LL_INFO,
        "Direction predictor loaded: {} (forecast slot live; AtmSigSignal "
        "consumes it with its own max_pred_bps clamp)", type);
}

void HftOptionStrategy::publishDirectionForecast(double nowSec)
{
    if (!_dirPredictor || !_grid) return;

    const auto fc = _dirPredictor->forecast(nowSec);
    // Even a zero/0-confidence forecast is published: it overwrites the slot
    // and (with the horizon expiry) guarantees a stalled predictor can never
    // leave a stale directional alpha in the quote center.
    _grid->setAtmSigForecast(fc.expected_move_bps, nowSec, fc.horizon_sec);

    if (nowSec - _dirPredictorLastLogSec >= 30.0) {
        _dirPredictorLastLogSec = nowSec;
        WTSLogger::log_by_cat("om_signal", LL_INFO,
            "DirPredictor: bps={} conf={} ready={} horizon={}s",
            fc.expected_move_bps, fc.confidence, fc.ready, fc.horizon_sec);
    }
}


// ============================================================================
// setupScanners - A6: Create scanners from config and wire to CTG
// ============================================================================
void HftOptionStrategy::setupScanners()
{
    if (!cfgPtr_ || !_ctg) return;

    // Initialize combo execution context (bridges scanners to IHftStraCtx)
    _comboCtx.sendOrder = [this](const std::string& code, bool isBuy,
                                   double price, uint32_t qty) -> uint32_t {
        // Scanner orders now use the same gateway as market-making orders.
        const auto ids = executeOrderIds(code, isBuy, price, qty,
                                         wt_option::OrderTag::Scanner);
        return ids.empty() ? 0 : ids[0];
    };
    _comboCtx.cancelOrder = [this](uint32_t localid) -> bool {
        return executeCancel(localid);
    };
    _comboCtx.getTime = [this]() -> double {
        return _timeService.nowSeconds(_ctx);
    };

    WTSVariant* scannersCfg = cfgPtr_->has("scanners") ? cfgPtr_->get("scanners") : nullptr;
    // Market-readiness needs no coordinator-side filter: dispatchOption
    // skips options whose values are not priced, which the pricer enforces
    // while an expiry has no accepted fit (ExpiryData::isFitReady).

    if (!scannersCfg || !scannersCfg->isArray() || scannersCfg->size() == 0) {
        WTSLogger::log_by_cat("om_signal", LL_INFO, "No scanners configured");
        return;
    }

    // D: scanner throttle — per-code cooldown + refire-on-growth at the CTG
    // hit entry point, plus a cap on concurrent scanner combos.
    if (cfgPtr_->has("scannerThrottle")) {
        WTSVariant* tCfg = cfgPtr_->get("scannerThrottle");
        _scanThrottleCooldown = tCfg->has("cooldownSec") ? tCfg->getDouble("cooldownSec") : 5.0;
        _scanThrottleGrowth   = tCfg->has("refireGrowth") ? tCfg->getDouble("refireGrowth") : 0.25;
        _scanMaxActiveCombos  = tCfg->has("maxActiveCombos") ? tCfg->getInt32("maxActiveCombos") : 3;
        _comboTimeoutSec      = tCfg->has("comboTimeoutMs")
            ? tCfg->getDouble("comboTimeoutMs") / 1000.0 : 0.130;
    }
    _ctg->setScannerThrottle(_scanThrottleCooldown, _scanThrottleGrowth);
    WTSLogger::log_by_cat("om_signal", LL_INFO,
        "Scanner throttle: cooldown={}s refireGrowth={} maxActiveCombos={} comboTimeout={}ms",
        _scanThrottleCooldown, _scanThrottleGrowth, _scanMaxActiveCombos,
        _comboTimeoutSec * 1000.0);

    for (uint32_t i = 0; i < scannersCfg->size(); i++) {
        WTSVariant* sCfg = scannersCfg->get(i);
        if (sCfg->has("enable") && !sCfg->getBoolean("enable")) continue;  // B09 fix: was inverted

        std::string type = sCfg->getCString("type");
        wt_option::ScannerConfig config;
        config.name = sCfg->has("name") ? sCfg->getCString("name") : type;
        config.enabled = sCfg->has("enable") ? sCfg->getBoolean("enable") : true;
        config.priority = sCfg->has("priority") ? sCfg->getInt32("priority") : 0;
        // R6 follow-up: actually honor per-scanner numeric params instead of
        // silently running code defaults.
        config.min_edge = sCfg->has("min_edge") ? sCfg->getDouble("min_edge") : 0.5;
        config.delta_min = sCfg->has("delta_min") ? sCfg->getDouble("delta_min") : 0.1;
        config.delta_max = sCfg->has("delta_max") ? sCfg->getDouble("delta_max") : 0.9;
        config.max_spread = sCfg->has("max_spread") ? sCfg->getDouble("max_spread") : 10.0;
        config.min_size = sCfg->has("min_size") ? sCfg->getInt32("min_size") : 1;
        config.garch_omega = sCfg->has("garch_omega") ? sCfg->getDouble("garch_omega") : 1e-10;
        config.garch_alpha = sCfg->has("garch_alpha") ? sCfg->getDouble("garch_alpha") : 0.08;
        config.garch_beta = sCfg->has("garch_beta") ? sCfg->getDouble("garch_beta") : 0.90;
        config.warmup_returns = sCfg->has("warmup_returns") ? sCfg->getInt32("warmup_returns") : 50;
        config.annualization_factor = sCfg->has("annualization_factor") ? sCfg->getDouble("annualization_factor") : 60480.0;

        // Parse per-expiry overrides (enable-only — see ScannerExpiryOverrides
        // for why the numeric limits were removed).
        if (sCfg->has("expiryOverrides")) {
            WTSVariant* overrides = sCfg->get("expiryOverrides");
            if (overrides && overrides->isArray()) {
                bool numericWarned = false;
                for (uint32_t j = 0; j < overrides->size(); j++) {
                    WTSVariant* ov = overrides->get(j);
                    uint32_t exp = ov->getUInt32("expiry");
                    config.expiryOverrides[exp].enabled =
                        ov->has("enabled") ? ov->getBoolean("enabled") : true;
                    if (!numericWarned
                        && (ov->has("maxPosOpt") || ov->has("maxPosFut")
                            || ov->has("maxOrderSize") || ov->has("minProfit")
                            || ov->has("minProfitVol"))) {
                        numericWarned = true;
                        WTSLogger::log_by_cat("om_signal", LL_WARN,
                            "Scanner '{}' expiryOverrides: numeric limits (maxPosOpt/"
                            "maxPosFut/maxOrderSize/minProfit) are NOT implemented and "
                            "are ignored. Position limits are enforced globally via "
                            "orderManager.riskFilters / RiskLimitsEx",
                            type);
                    }
                }
            }
        }

        auto scanner = wt_option::ScannerFactory::instance().createScanner(type, config);
        if (scanner) {
            scanner->setEnabled(config.enabled);  // B09 fix: was unconditional setEnabled(true)
            for (const auto& [exp, ov] : config.expiryOverrides)
                scanner->setExpiryEnabled(exp, ov.enabled);
            _scanCoord.add(scanner);
            _ctg->addScanner(scanner);
            // CTG implements IScannerListener, register it
            scanner->addListener(_ctg.get());
            WTSLogger::log_by_cat("om_signal", LL_INFO,
                "Scanner loaded: {} type={}", config.name, type);
        } else {
            WTSLogger::log_by_cat("om_signal", LL_ERROR,
                "Scanner NOT FOUND: {} (scanner factory has no registered types — "
                "scanner subsystem is currently DISABLED, config ignored)", type);
        }
    }

    if (_scanCoord.empty()) {
        WTSLogger::log_by_cat("om_signal", LL_WARN,
            "Total scanners loaded: 0 (configured entries were skipped — see errors above)");
    } else {
        WTSLogger::log_by_cat("om_signal", LL_INFO,
            "Total scanners loaded: {}", _scanCoord.size());
    }

    // Wire scanner execution callback into CTG.  Scanners may provide full
    // simultaneous legs (Butterfly=3, VolSpread=2); otherwise fall back to the
    // legacy call/put sibling spread path.
    _ctg->setScannerExecuteFn([this](const wt_option::ScannerHitEvent& event) {
        if (!_grid) return;
        // D: bound concurrent scanner combos — each in-flight combo holds
        // legs and latches; unlimited accumulation was part of the storm.
        if (_activeCombos.size() >= static_cast<size_t>(_scanMaxActiveCombos)) {
            return;
        }
        if (event.legs.size() >= 2) {
            std::vector<wt_option::SimulComboOrder::LegInput> legs;
            legs.reserve(event.legs.size());
            for (const wt_option::OptionData* legOd : event.legs) {
                if (!legOd || legOd->getBid() <= 0 || legOd->getAsk() <= 0) return;
                const double theo = legOd->values(0).theo();
                const double mid = legOd->getMid();
                if (theo <= 0 || mid <= 0) return;
                const bool buyLeg = theo > mid;   // underpriced -> buy
                legs.push_back({legOd->getCode(), buyLeg,
                                buyLeg ? legOd->getAsk() : legOd->getBid(), 1});
            }
            auto combo = std::make_shared<wt_option::SimulComboOrder>(
                event.reason, std::move(legs), &_comboCtx);
            combo->setTimeoutSec(_comboTimeoutSec);
            if (combo->sendOrders() == wt_option::ComboOrder::SendResult::Success) {
                _activeCombos.push_back(combo);
                WTSLogger::log_by_cat("om_signal", LL_INFO,
                    "Scanner simultaneous combo sent: {} legs={} edge={:.4f}",
                    event.reason, event.legs.size(), event.signal);
                // P1 batch-6.4: score the convergence prediction
                // (primary-leg mid moves toward theo over the next 30s).
                if (event.option) {
                    const double mid = event.option->getMid();
                    const double theo = event.option->values(0).theo();
                    if (mid > 0 && theo > 0)
                        _predEvaluator.onScannerSignal(theo - mid, mid, 30.0);
                }
            }
            return;
        }

        const wt_option::OptionData* od = event.option;
        if (!od) return;
        auto sd = od->getStrikeData();
        if (!sd) return;
        const auto& sibling = (od->getRight() == wt_option::OR_Call) ? sd->put() : sd->call();
        if (!sibling) return;
        const double theo = od->values(0).theo();
        const double mid = od->getMid();
        if (theo <= 0 || mid <= 0) return;
        const bool buyMain = (theo > mid);
        auto combo = std::make_shared<wt_option::SpreadComboOrder>(
            "SpreadScanner", 1, od->getTickSize() > 0 ? od->getTickSize() : 1.0, &_comboCtx);
        combo->setupLegs(const_cast<wt_option::OptionData*>(od), buyMain,
                         const_cast<wt_option::OptionData*>(sibling.get()), !buyMain,
                         buyMain ? od->getAsk() : od->getBid(),
                         buyMain ? sibling->getBid() : sibling->getAsk());
        combo->setTimeoutSec(_comboTimeoutSec);
        if (combo->sendOrders() == wt_option::ComboOrder::SendResult::Success)
            _activeCombos.push_back(combo);
    });
}

// ============================================================================
// on_tick — enqueue for async processing
// ============================================================================
void HftOptionStrategy::on_tick(IHftStraCtx* ctx, const char* code, WTSTickData* newTick)
{
    if (!_initialized) return;
    _tickCount.fetch_add(1, std::memory_order_relaxed);
    _async->enqueue_tick(code, newTick);

    // 路径1: 定时 doFit 触发（与 quantbox ClockMonitor 等价）
    // R5 fix: 原实现每 tick enqueue 一条 Timer——行情爆发时 worker 每 batch
    // 要执行 N 次 sections 扫描 + drainPendingQuotes。改为源头合并到 100ms
    // 节奏（跨日/时钟回拨立即放行），timer 流量下降两个数量级。
    uint32_t curDate = ctx->stra_get_date();
    double secOfDay = wt_option::ctxTimeSeconds(ctx);
    if (curDate != _lastTimerDate ||
        secOfDay < _lastTimerSecOfDay ||
        (secOfDay - _lastTimerSecOfDay) >= 0.1)
    {
        // Timer payload = whole seconds-of-day AT ENQUEUE (not HHMM, and not
        // seconds read live in the callback): the worker may run the callback
        // batches later, and mixing a minute-resolution enqueue stamp with
        // live-read seconds produced non-monotonic curSec around midnight
        // (observed: B4 resume at 00:59:00 processed AFTER a stop at
        // 00:59:31, close-flatten arm/disarm oscillation).  Payload time +
        // FIFO delivery make the level-triggered scheduling decisions
        // exactly reproducible.
        _async->enqueue_timer(curDate, static_cast<uint32_t>(secOfDay));
        _lastTimerDate = curDate;
        _lastTimerSecOfDay = secOfDay;
    }
}

// ============================================================================
// on_trade — HFT signature already has isBuy (no conversion needed)
// ============================================================================
void HftOptionStrategy::on_trade(IHftStraCtx* ctx, uint32_t localid, const char* stdCode,
                                  bool isBuy, double vol, double price, const char* userTag)
{
    if (!_initialized) return;
    _async->enqueue_trade(localid, stdCode, isBuy, vol, price);
}

// ============================================================================
// on_order — HFT signature already has isBuy (no conversion needed)
// ============================================================================
void HftOptionStrategy::on_order(IHftStraCtx* ctx, uint32_t localid, const char* stdCode,
                                  bool isBuy, double totalQty, double leftQty,
                                  double price, bool isCanceled, const char* userTag)
{
    if (!_initialized) return;
    _async->enqueue_order(localid, stdCode, isBuy, totalQty, leftQty, price, isCanceled);
}

// ============================================================================
// on_position
// ============================================================================
void HftOptionStrategy::on_position(IHftStraCtx* ctx, const char* stdCode, bool isLong,
                                     double prevol, double preavail, double newvol, double newavail)
{
    // A1+A2: Enqueue to async processor instead of directly accessing
    // _positionBook / _pnlPendingInit (owned by worker thread, avoid data race).
    // A1: full four-tuple preserved (prevol/preavail were dropped before).
    if (_async)
        _async->enqueue_position(stdCode, isLong, prevol, preavail, newvol, newavail);
}

// ============================================================================
// Channel events
// ============================================================================
// Channel events
// ============================================================================
void HftOptionStrategy::on_channel_ready(IHftStraCtx* ctx)
{
    // B2-2.4: no direct state write here (single-writer discipline) — the
    // worker's channel callback owns _tstate.channelReady via enqueue below.
    // D: _channelDown is NOT cleared here; the worker clears it only after
    // the recovery sweep completes (cbs.on_channel), so a ready event that
    // never reaches the worker keeps the strategy safely stopped.
    if (_async && !_async->enqueue_channel(true))
        WTSLogger::log_by_cat("om_recovery", LL_ERROR,
            "channel_ready event LOST (async processor not running)");
}

void HftOptionStrategy::on_channel_lost(IHftStraCtx* ctx)
{
    // D: fail-safe fence — set IMMEDIATELY on the callback thread so every
    // send path stops touching the wire at once, regardless of worker-queue
    // latency or drop (the queued callback below still does the cleanup).
    _channelDown = true;
    if (_async && !_async->enqueue_channel(false))
        WTSLogger::log_by_cat("om_recovery", LL_ERROR,
            "channel_lost event LOST (async processor not running)");
}

void HftOptionStrategy::on_entrust(uint32_t localid, bool bSuccess, const char* message, const char* userTag)
{
    // P1-1: route the failure to the worker thread.  OQM order state (and
    // hedge/combo latches) are worker-owned; WT guarantees NO terminal
    // on_order after a failed entrust, so the worker must clear the phantom
    // order itself.  Success needs no action (same as before).
    if (!bSuccess) {
        if (!_initialized) return;
        // ⑩ (live-pressure-test): position/funds insufficiency is PERMANENT
        // for the rejected order — re-sending the same quote only feeds the
        // reject storm (269 OQM retries on 11-30, mostly against CTP(50)).
        // Match the CTP error CODE (ASCII, GBK-safe) instead of the text.
        // 50 = close-today position short, 51 = close-yesterday short,
        // 31 = insufficient funds.
        const bool permanent = message &&
            (strstr(message, "(50)") != nullptr ||
             strstr(message, "(51)") != nullptr ||
             strstr(message, "(31)") != nullptr);
        WTSLogger::log_by_cat("om_quote", LL_WARN,
            "HftOptionStrategy entrust rejected: id={} msg={} permanent={}",
            localid, message, permanent);
        // D: a lost reject cleanup leaves a phantom order in the OQM (its
        // price level never re-quotes) — log at error; the registry record is
        // still marked rejected below only when the event is delivered.
        if (_async && !_async->enqueue_entrust(localid, false, permanent))
            WTSLogger::log_by_cat("om_quote", LL_ERROR,
                "entrust-reject event LOST (async processor not running): id={}", localid);
    }
}

// ============================================================================
// Session events
// ============================================================================
void HftOptionStrategy::on_session_begin(IHftStraCtx* ctx, uint32_t uTDate)
{
    if (!_initialized || !_async) return;
    _async->enqueue_session(uTDate, true);
}

void HftOptionStrategy::on_session_end(IHftStraCtx* ctx, uint32_t uTDate)
{
    if (!_initialized) return;
    WTSLogger::log_by_cat("om_recovery", LL_INFO,
        "HftOptionStrategy[{}] session_end: {} total_ticks={}", id(), uTDate,
        _tickCount.load(std::memory_order_relaxed));
    _async->enqueue_session(uTDate, false);
}

// ============================================================================
// Executor bridges — IHftStraCtx order placement
// ============================================================================

// R1: exchange price-limit guard for paths submitted through the strategy
// executor.  OQM/scanner still call IHftStraCtx directly today; their localids
// are mirrored via OrderIssuedFn, while full pre-send unification belongs to
// the OrderGateway refactor.
bool HftOptionStrategy::withinPriceLimits(const std::string& code, double price)
{
    if (price <= 0) return true;
    auto it = _priceLimits.find(code);
    if (it == _priceLimits.end()) return true;   // no limits seen yet — pass

    const auto& pl = it->second;
    auto rep = _riskLimitsEx.checkPriceLimit(price, pl.upper, pl.lower);
    if (rep.result == wt_option::RiskLimitsEx::CheckResult::REJECT) {
        WTSLogger::log_by_cat("om_quote", LL_WARN,
            "PriceLimit REJECT {}: {} ({})", code, price, rep.reason);
        return false;
    }
    return true;
}

void HftOptionStrategy::registerIssuedOrderIds(const std::string& code,
                                                const OrderIDs& ids,
                                                double price, uint32_t qty,
                                                bool isBuy,
                                                wt_option::OrderTag tag)
{
    // B2/3.3: register EVERY framework localid into the single per-order
    // registry.  A split action policy can return multiple ids; tracking
    // only ids[0] made the remaining fills "Unknown".
    // 3.3 convergence fix: ensureIssued is IDEMPOTENT — the same localid is
    // registered both here and via the OTG OrderIssuedFn mirror (OQM
    // trackOrder), and a resetting registration would wipe fills/ctx.
    // WT split one order into several ids and does not report the per-id
    // quantity — totalQty is then the whole-order qty and the overfill
    // comparison is skipped for these records (see onFill).
    const bool splitUnknown = ids.size() > 1;
    for (uint32_t id : ids) {
        if (id == 0) continue;
        const bool isNew = (_orderRegistry.get(id) == nullptr);   // P0-3: journal once
        auto& rec = _orderRegistry.ensureIssued(id, code, qty, _curSessionDate, tag);
        rec.isBuy = isBuy;
        rec.issuePx = price;
        if (splitUnknown) rec.qtySplitUnknown = true;
        if (isNew)
            _orderJournal.issued(id, code, isBuy, qty, price, rec.issueTimeSim);

        // 3.6 fill-quality attribution: snapshot the pricing context at
        // issue time.  Values live on OptionData, owned by this worker
        // thread — a plain copy, no extra locking or lookup chains.
        // Only when not already captured: the mirror registration re-enters
        // for the same localid within microseconds of the first one.
        if (_attrEnable && !rec.ctx.valid) {
            if (auto otd = _otg ? _otg->getTradingData(code) : nullptr) {
                if (auto od = otd->getOptionData()) {
                    const auto& v = od->values(0);
                    auto& ctx = rec.ctx;
                    ctx.theo  = v.theo();
                    ctx.mid   = od->getMid();
                    ctx.iv    = v.impliedVol();
                    ctx.delta = v.greeks().delta();
                    ctx.gamma = v.greeks().gamma();
                    ctx.vega  = v.greeks().vega();
                    ctx.theta = v.greeks().theta();
                    ctx.fwd   = v.forward();
                    if (auto ed = od->getExpiryData()) {
                        if (ed->isUnderlyingPriceValid())
                            ctx.spot = ed->getUnderlyingPrice();   // per-expiry (G3)
                    }
                    ctx.issueTimeUs = _orderRegistry.nowUs();
                    ctx.valid = std::isfinite(ctx.theo) && ctx.theo > 0;
                }
            }
        }
    }
}

std::pair<uint32_t, uint32_t> HftOptionStrategy::executeQuoteIds(
    const std::string& code, double bidP, uint32_t bidQ,
    double askP, uint32_t askQ)
{
    if (!_ctx || !_tstate.channelReady || _channelDown.load(std::memory_order_acquire)) return {0, 0};
    // R1: reject out-of-limit quotes before hitting the wire
    if (!withinPriceLimits(code, bidP) || !withinPriceLimits(code, askP)) return {0, 0};

    // P0 fix (2026-11-24): per-code quiet window after an empty OrderIDs
    // result (riskmon exclusion / funds reject) — stops re-piercing the
    // framework's "is forbidden to trade" check on every quote cycle
    // (1,467 spam lines in 19 min for one contract on 11-24).
    {
        auto it = _forbiddenBackoff.find(code);
        if (it != _forbiddenBackoff.end())
        {
            if (_timeService.nowSeconds(_ctx) < it->second) return {0, 0};
            _forbiddenBackoff.erase(it);
        }
    }

    auto ids = _ctx->stra_quote(code.c_str(), bidP, bidQ, askP, askQ, "OptionMM");
    WTSLogger::log_by_cat("om_quote", LL_DEBUG,
        "Quote: {} bid={}x{} ask={}x{} → ids={},{}",
        code, bidP, bidQ, askP, askQ, ids.first, ids.second);

    if (ids.first == 0 && ids.second == 0)
    {
        _forbiddenBackoff[code] = _timeService.nowSeconds(_ctx) + _forbiddenBackoffSec;
        WTSLogger::log_by_cat("om_quote", LL_WARN,
            "Quote gateway: {} got empty ids (forbidden/rejected pre-trade), backing off {:.0f}s",
            code, _forbiddenBackoffSec);
        return ids;
    }

    if (ids.first != 0)
        registerIssuedOrderIds(code, {ids.first}, bidP, bidQ, true,
                               wt_option::OrderTag::MM);
    if (ids.second != 0)
        registerIssuedOrderIds(code, {ids.second}, askP, askQ, false,
                               wt_option::OrderTag::MM);
    return ids;
}

int32_t HftOptionStrategy::executeQuote(const std::string& code, double bidP, uint32_t bidQ,
                                         double askP, uint32_t askQ)
{
    const auto ids = executeQuoteIds(code, bidP, bidQ, askP, askQ);
    return static_cast<int32_t>(ids.first + ids.second > 0 ? 1 : 0);
}

OrderIDs HftOptionStrategy::executeOrderIds(const std::string& code, bool isBuy,
                                             double price, uint32_t qty,
                                             wt_option::OrderTag tag)
{
    if (!_ctx || !_tstate.channelReady || _channelDown.load(std::memory_order_acquire)) return {};
    // R1
    if (!withinPriceLimits(code, price)) return {};

    // P0 fix (2026-11-24): same per-code quiet window as executeQuoteIds —
    // after a riskmon exclusion or a funds reject, stop re-piercing the
    // framework check every cycle.
    {
        auto it = _forbiddenBackoff.find(code);
        if (it != _forbiddenBackoff.end())
        {
            if (_timeService.nowSeconds(_ctx) < it->second) return {};
            _forbiddenBackoff.erase(it);
        }
    }

    auto ids = isBuy
        ? _ctx->stra_buy(code.c_str(), price, qty, "OptionMM")
        : _ctx->stra_sell(code.c_str(), price, qty, "OptionMM");

    if (ids.empty())
    {
        _forbiddenBackoff[code] = _timeService.nowSeconds(_ctx) + _forbiddenBackoffSec;
        WTSLogger::log_by_cat("om_quote", LL_WARN,
            "Order gateway: {} got empty ids (forbidden/rejected pre-trade), backing off {:.0f}s",
            code, _forbiddenBackoffSec);
        return ids;
    }

    // v4 P1b: count reducing-direction order flow (fail-streak gate input).
    // ⑦ (live-pressure-test): only deliberate tags — MM quote flow must not
    // mask a dead reducing channel.
    if (_risk && (tag == wt_option::OrderTag::Hedge || tag == wt_option::OrderTag::Scanner)) {
        const double pd = _risk->getPortfolioDelta();
        const auto pg = _risk->getPositionGreeks();
        const double pv = pg ? pg->vega() : 0.0;
        if (wt_option::quote_risk::isReducingOrder(isBuy, pd, pv))
            noteReducingOrder(_timeService.nowSeconds(_ctx));
    }

    registerIssuedOrderIds(code, ids, price, qty, isBuy, tag);
    return ids;
}

// ============================================================================
// 3.6 fill-quality attribution export
//
// Append-only CSV.  Each call writes ONE ROW PER ORDER covering the fills
// recorded since the previous export (delta = fills[exportedFills..]) —
// late fills that arrive after a session boundary are therefore attributed
// to the ORDER'S ORIGIN SESSION (sessionDate column) instead of being lost.
// `date` is the exporting run's session; `sessionDate` is the order's own.
// Rows with totQ == 0 (quantity-less reports) are skipped and consumed.
// ============================================================================
void HftOptionStrategy::exportFillAttribution(uint32_t tdate)
{
    namespace wto = wt_option;
    struct Agg { int n=0; double edge=0, cap=0, lag=0; };
    std::unordered_map<std::string, Agg> perCode;

    auto bps = [](double diff, double base) {
        return (base > 0 && std::isfinite(base)) ? diff / base * 1e4
                                                 : std::numeric_limits<double>::quiet_NaN();
    };
    auto nan = [](double v) { return std::isfinite(v) ? fmt::format("{}", v) : ""; };

    std::string path = _attrOutDir + "/fill_attribution.csv";
    // Session end runs mid-replay — the runner's output dir may not exist yet.
    std::error_code ec;
    std::filesystem::create_directories(_attrOutDir, ec);
    // Header fix: the ofstream(app) below CREATES the file, so checking
    // ifstream.good() after opening always reported "exists" and the header
    // was never written.  Judge existence/size BEFORE opening.
    const bool needHeader = !std::filesystem::exists(path, ec)
                            || std::filesystem::file_size(path, ec) == 0;
    std::ofstream out(path, std::ios::app);
    if (out && needHeader) {
        out << "date,sessionDate,code,side,issuePx,issueQty,filledQty,fillQty,"
               "theo0,mid0,iv0,delta0,spot0,fwd0,"
               "issueTimeUs,issueTimeSim,vwFillPx,lastFillTimeUs,"
               "wallLagMs,simLagMs,edgeBps,captureBps,spotDriftBps,"
               "fillClass,rejectFlag\n";
    }

    for (auto& [localid, rec] : _orderRegistry.orders()) {
        if (rec.fills.empty() || rec.exportedFills >= rec.fills.size()) continue;

        // ---- delta rows: fills[exportedFills .. end) -----------------------
        const size_t begin = rec.exportedFills;
        double vwPx = 0, vwSpot = 0; uint32_t totQ = 0, spotQ = 0, dFillQty = 0;
        bool anySpot = false, anyNormal = false, anyLate = false;
        for (size_t i = begin; i < rec.fills.size(); ++i) {
            const auto& f = rec.fills[i];
            vwPx += f.px * f.qty; totQ += f.qty; dFillQty += f.qty;
            if (std::isfinite(f.spot)) { vwSpot += f.spot * f.qty; spotQ += f.qty; anySpot = true; }
            if (f.late) anyLate = true; else anyNormal = true;
        }
        rec.exportedFills = rec.fills.size();
        if (totQ == 0) continue;   // quantity-less report: consume, don't divide
        vwPx /= totQ;
        if (anySpot && spotQ > 0) vwSpot /= spotQ;   // spot-weighted by spot-bearing qty
        const auto& lastF = rec.fills.back();

        const char* fillClass = rec.rejected  ? "rejected"
                              : (anyNormal ? (anyLate ? "mixed" : "normal") : "late");

        double edgeBps = std::numeric_limits<double>::quiet_NaN();
        double capBps  = std::numeric_limits<double>::quiet_NaN();
        double driftBps = std::numeric_limits<double>::quiet_NaN();
        if (rec.ctx.valid) {
            // maker edge: sell above theo / buy below theo, in bps of theo
            double sgn = rec.isBuy ? -1.0 : 1.0;
            edgeBps = sgn * bps(vwPx - rec.ctx.theo, rec.ctx.theo);
            capBps  = sgn * bps(vwPx - rec.ctx.mid, rec.ctx.mid);
            if (anySpot && std::isfinite(rec.ctx.spot))
                driftBps = bps(vwSpot - rec.ctx.spot, rec.ctx.spot);
        }
        // Wall lag needs only the issue timestamp (works for futures/hedge
        // orders too, where ctx.valid is false); sim lag uses the strategy
        // clock so it means "quote lifetime" in BOTH live and backtest.
        double wallLagMs = std::numeric_limits<double>::quiet_NaN();
        if (rec.ctx.issueTimeUs > 0 && lastF.timeUs >= rec.ctx.issueTimeUs)
            wallLagMs = (lastF.timeUs - rec.ctx.issueTimeUs) / 1000.0;
        double simLagMs = std::numeric_limits<double>::quiet_NaN();
        if (rec.issueTimeSim > 0 && lastF.timeSim >= rec.issueTimeSim)
            simLagMs = (lastF.timeSim - rec.issueTimeSim) * 1000.0;

        if (out) {
            out << tdate << ',' << (rec.sessionDate ? rec.sessionDate : tdate) << ','
                << rec.code << ',' << (rec.isBuy ? "B" : "S") << ','
                << rec.issuePx << ','
                << (rec.qtySplitUnknown ? "" : std::to_string(rec.totalQty)) << ','
                << rec.filledQty << ',' << dFillQty << ','
                << nan(rec.ctx.theo) << ',' << nan(rec.ctx.mid) << ',' << nan(rec.ctx.iv) << ','
                << nan(rec.ctx.delta) << ',' << nan(rec.ctx.spot) << ',' << nan(rec.ctx.fwd) << ','
                << rec.ctx.issueTimeUs << ',' << rec.issueTimeSim << ','
                << vwPx << ',' << lastF.timeUs << ','
                << nan(wallLagMs) << ',' << nan(simLagMs) << ','
                << nan(edgeBps) << ',' << nan(capBps) << ','
                << nan(driftBps) << ','
                << fillClass << ',' << (rec.rejected ? 1 : 0) << '\n';
        }

        // Aggregates exclude rejected rows (a fill on a rejected order is an
        // anomaly signal, not a quality sample).
        if (std::isfinite(edgeBps) && !rec.rejected) {
            auto& a = perCode[rec.code];
            a.n++; a.edge += edgeBps;
            if (std::isfinite(capBps)) a.cap += std::abs(capBps);
            const double lag = std::isfinite(simLagMs) ? simLagMs : wallLagMs;
            if (std::isfinite(lag)) a.lag += lag;
        }
    }
    if (out) out.close();

    int totN = 0; double totEdge = 0, totCap = 0, totLag = 0;
    for (const auto& [code, a] : perCode) {
        totN += a.n; totEdge += a.edge; totCap += a.cap; totLag += a.lag;
        WTSLogger::log_by_cat("om_quote", LL_INFO,
            "ATTR {} n={} edgeBps={:.2f} |captureBps|={:.2f} lagMs={:.1f}",
            code, a.n, a.edge / a.n, a.cap / a.n, a.lag / a.n);
    }
    if (totN > 0)
        WTSLogger::log_by_cat("om_quote", LL_INFO,
            "ATTR TOTAL date={} n={} edgeBps={:.2f} |captureBps|={:.2f} lagMs={:.1f} -> {}",
            tdate, totN, totEdge / totN, totCap / totN, totLag / totN, path);

    // ---- fill_anomaly.csv: exchange reports we could not attribute --------
    // Unknown fills never enter a Rec, so they can never appear in the main
    // CSV — archive them here instead of letting them vanish into the log.
    const auto& unk = _orderRegistry.unknownEvents();
    if (!unk.empty()) {
        std::string apath = _attrOutDir + "/fill_anomaly.csv";
        const bool needHdr = !std::filesystem::exists(apath, ec)
                             || std::filesystem::file_size(apath, ec) == 0;
        std::ofstream aout(apath, std::ios::app);
        if (aout && needHdr)
            aout << "localid,code,count,firstTime,lastTime\n";
        if (aout) {
            for (const auto& [lid, ev] : unk)
                aout << lid << ',' << ev.code << ',' << ev.count << ','
                     << ev.firstTime << ',' << ev.lastTime << '\n';
        }
    }
}

int32_t HftOptionStrategy::executeOrder(const std::string& code, bool isBuy,
                                         double price, uint32_t qty)
{
    // Preserve the legacy success-count contract for CTG/manual callers.
    const OrderIDs ids = executeOrderIds(code, isBuy, price, qty);
    return static_cast<int32_t>(ids.size());
}

bool HftOptionStrategy::executeCancel(uint32_t localid)
{
    if (!_ctx || !_tstate.channelReady || _channelDown.load(std::memory_order_acquire)) return false;
    return _ctx->stra_cancel(localid);
}

int32_t HftOptionStrategy::executeCancel(const std::string& code)
{
    if (!_ctx || !_tstate.channelReady || _channelDown.load(std::memory_order_acquire)) return 0;

    auto ids = _ctx->stra_cancel_all(code.c_str());
    return static_cast<int32_t>(ids.size());
}

// ============================================================================
// checkRiskLimitsEx — A2: periodic Greeks / daily-loss limits (post-trade).
// Runs once per compute cycle; a REJECT latches _limitsBreached which feeds
// the CTG panic OR-chain (auto-resolves when the breach clears).
// ============================================================================
// ============================================================================
// markCarriedPositions — 12-03 (live-pressure-test): ungated PnL mark for
// position-holding trackers. The gated block (enabled && marketFresh) owns
// quoting/pricing and must wait for fresh markets, but the PnL mark of a
// CARRIED position only needs a usable bid/ask — gating it on marketFresh
// froze carried pnl at 0 whenever the SimNow option MD went stale (which is
// most of the time: "fresh again" fired once all day on 12-03), hiding the
// carried unrealized from both the UI and the max_loss_per_day check.
// Runs every tick before checkRiskLimitsEx(); onPriceUpdate is an
// idempotent recompute, so the gated block marking the same trackers again
// is harmless.
// ============================================================================
void HftOptionStrategy::markCarriedPositions()
{
    if (!_otg || !_grid) return;
    for (const auto& kv : _otg->getAllUnderlyingTradingData()) {
        auto utd = kv.second;
        if (!utd) continue;
        auto pt = utd->getPnlTracker();
        if (pt->getPosition() != 0 && utd->getBid() > 0 && utd->getAsk() > 0)
            pt->onPriceUpdate(utd->getBid(), utd->getAsk());
    }
    for (const auto& od : _grid->getAllOptions()) {
        if (!od) continue;
        auto otd = od->getTradingData();
        if (!otd) continue;
        auto pt = otd->getPnlTracker();
        if (pt->getPosition() != 0 && od->getBid() > 0 && od->getAsk() > 0)
            pt->onPriceUpdate(od->getBid(), od->getAsk());
    }
}

void HftOptionStrategy::checkRiskLimitsEx()
{
    if (!_risk) { _limitsBreached = false; return; }

    auto pg = _risk->getPositionGreeks();
    if (!pg) { _limitsBreached = false; return; }

    double pnlToday = 0;
    for (const auto& [pcode, instrumentPos] : _positionBook.view()) {
        (void)instrumentPos;  // net value unused; book supplies the code set
        if (_otg) {
            auto utd = _otg->getUnderlyingTradingData(pcode);
            if (utd) { pnlToday += utd->getPnlTracker()->getCurPnl(); continue; }
            auto otd = _otg->getTradingData(pcode);
            if (otd) { pnlToday += otd->getPnlTracker()->getCurPnl(); }
        }
    }

    // L3 (live-pressure-test-review 12-01): same-source companion total over
    // the FULL OTG set (all UTD + all options, no mark update), read at the
    // same pre-mark instant as pnlToday. The gated portfolioPnl differs from
    // this only by mark timing (it marks before summing), while pnlToday
    // differs by SET (position book codes vs everything). On 12-01 13:32 the
    // two worlds diverged by ≥44.8k (book pnlToday -124.8k vs full
    // portfolioPnl within ±80k) — RiskLimitsEx breached while PnlLimit never
    // did, and the ⑤ diag could not see it because it only prints
    // portfolioPnl. Log both sides by side at a fixed low rate; which set is
    // the "true" daily PnL stays an open reconciliation question — do NOT
    // switch the risk check source without that answer.
    double fullPnl = 0;
    size_t seededNonzero = 0;   // 12-02 diag: trackers actually holding a position
    int32_t futTrackerPos = 0;  // 12-02 diag: primary hedge-future tracker position
    double futBid = 0, futAsk = 0; bool futActive = false; double futBookNet = 0;  // 12-02 diag: mark-gate components
    double futBasis = 0, futMarkedPnl = 0;  // 12-02 diag: force-mark probe
    if (_otg && _grid) {
        for (const auto& kv : _otg->getAllUnderlyingTradingData()) {
            if (!kv.second) continue;
            auto pt = kv.second->getPnlTracker();
            fullPnl += pt->getCurPnl();
            if (pt->getPosition() != 0) ++seededNonzero;
            if (kv.first == _primaryHedgeCode) {
                futTrackerPos = pt->getPosition();
                futBasis = pt->getLastFillPrice();
                futBid = kv.second->getBid(); futAsk = kv.second->getAsk();
                futActive = kv.second->isActive();
                futBookNet = _positionBook.net(kv.first);
                // 12-02 diag: what a mark WOULD produce (computed, NOT applied —
                // an earlier version called onPriceUpdate here and the probe
                // itself marked the tracker every tick, masking the gated loop).
                if (futBid > 0 && futAsk > 0)
                    futMarkedPnl = pt->getCurPnl();   // current (gated-loop) value
            }
        }
        for (const auto& od : _grid->getAllOptions()) {
            if (!od || !od->getTradingData()) continue;
            auto pt = od->getTradingData()->getPnlTracker();
            fullPnl += pt->getCurPnl();
            if (pt->getPosition() != 0) ++seededNonzero;
        }
    }
    if (_grid) {
        const double nowSplit = _timeService.nowSeconds(_ctx);
        if (nowSplit - _pnlSplitLastSec >= 60.0) {
            _pnlSplitLastSec = nowSplit;
            WTSLogger::log_by_cat("om_risk", LL_INFO,
                "PnL split (pre-mark): book(pnlToday)={:.0f} full(OTG+grid)={:.0f} "
                "diff={:.0f} seededNonzero={} futTrackerPos={} futBasis={:.0f} "
                "futMkt={:.0f}/{:.0f} futActive={} futBookNet={:.0f} futMarkedPnl={:.0f}",
                pnlToday, fullPnl, pnlToday - fullPnl, seededNonzero, futTrackerPos,
                futBasis, futBid, futAsk, futActive, futBookNet, futMarkedPnl);
        }
    }

    auto rep = _riskLimitsEx.checkGreeks(pg->delta(), pg->gamma(), pg->vega(), pnlToday);
    bool breach = (rep.result == wt_option::RiskLimitsEx::CheckResult::REJECT);
    if (breach && !_limitsBreached.load()) {
        WTSLogger::log_by_cat("om_risk", LL_ERROR,
            "RiskLimitsEx GREEKS/DAILYLOSS BREACH: {} (value={:.2f} limit={:.2f})",
            rep.reason, rep.value, rep.limit);
    }
    _limitsBreached = breach;

    // v3: worst |exposure|/limit across the checked greeks — drives the
    // tiered disposal (1.0 = directional suppression at the quote layer via
    // the pricer pgn; ≥ panic_severity_ratio = full Panic). Keeps the
    // reducing side alive between 1.0× and 1.2× instead of blanket-stopping.
    double severity = 0.0;
    const auto sevOf = [](double v, double lim) {
        return lim > 0 ? std::fabs(v) / lim : 0.0;
    };
    severity = std::max(severity, sevOf(pg->delta(), _riskLimitsEx.maxDelta));
    if (_riskLimitsEx.maxGamma > 0)
        severity = std::max(severity, sevOf(pg->gamma(), _riskLimitsEx.maxGamma));
    severity = std::max(severity, sevOf(pg->vega(), _riskLimitsEx.maxVega));
    if (_riskLimitsEx.maxLossPerDay > 0)
        severity = std::max(severity, sevOf(pnlToday, _riskLimitsEx.maxLossPerDay));
    _riskSeverity.store(severity, std::memory_order_relaxed);
}

// ============================================================================
// AsyncVolFitter: worker builds an immutable snapshot from the last IV pass;
// background thread fits fresh curves; worker publishes them at a later batch.
// ============================================================================
// ----------------------------------------------------------------------------
// P1-a: good-points threshold lookup, ported from
// PeriodicCurveFitter::evalThresh (linear interpolation over the
// {days -> min points} table; defaults to 15 when unconfigured).
// ----------------------------------------------------------------------------
static size_t volFitGoodPointsNeeded(int32_t days, const std::map<int32_t, double>& table)
{
    if (table.empty()) return 15;
    auto it = table.lower_bound(days);
    if (it == table.end())   return static_cast<size_t>(table.rbegin()->second);
    if (it == table.begin()) return static_cast<size_t>(it->second);
    auto lo = std::prev(it);
    const double x0 = lo->first, x1 = it->first;
    const double y0 = lo->second, y1 = it->second;
    if (x1 == x0) return static_cast<size_t>(y1);
    return static_cast<size_t>(y0 + (y1 - y0) * (days - x0) / (x1 - x0));
}

bool HftOptionStrategy::submitAsyncVolFit()
{
    if (!_grid || !_blackPricer) return false;

    // P1-a: fit window + period throttle (ports of PeriodicCurveFitter
    // doFit/onTimer semantics so fitter.period regains its meaning).
    // NOTE: nowSeconds carries a cumulative day offset across midnight
    // (night sessions) — the window is a time-of-day range, so compare
    // seconds-of-day, not the raw clock.  Without fmod the whole day
    // session (now > 86400) was silently excluded from fitting.
    const auto& fcfg = _blackPricer->config();
    const double now = _timeService.nowSeconds(_ctx);
    const double sod = std::fmod(now, 86400.0);
    if (sod < fcfg.vol_fitting_start_time || sod > fcfg.vol_fitting_end_time)
        return false;
    if (now - _lastVolFitSubmitTime < fcfg.vol_fitting_period)
        return false;

    const double thr = fcfg.vol_fitting_threshold;   // min option mid to qualify

    std::vector<wt_option::VolFitExpirySnapshot> snapshots;
    for (const auto& [exp, ed] : _grid->expiries()) {
        // Fit-gate diagnostics (fwdReady / booksWithBid-vs-Total) retired from
        // the log path: the UI snapshot now surfaces them live
        // (UiSnapshotBuilder::buildExpiry — design §7 "Fit 就绪矩阵退休
        // FITGATE 临时日志"; TEMP block removed per §14.4).
        if (!ed || !ed->isForwardReady())
            continue;
        const double fwd = ed->getForward();
        const double maturity = _blackPricer->getMaturity(exp);
        const double atmVol = _blackPricer->getATMVol(exp);
        if (!(fwd > 0) || !(maturity > 0) || !(atmVol > 0)) continue;

        wt_option::VolFitExpirySnapshot s;
        s.expiry = exp;
        s.forward = fwd;
        s.maturity = maturity;
        s.atmVol = atmVol;
        // Version counts ANY accepted curve (main or curve2): a weight=0
        // expiry whose main curve never fits must keep advancing curve2
        // versions (2026-11-26 publish decoupling).
        s.version = _blackPricer->getAnyCurveVersion(exp) + 1;
        // Effective blend weight decides which curves the fitter REQUIRES
        // (weight=0 → linear only; weight=1 → main only; blend → both).
        s.weight = _blackPricer->getGvvWeight(exp);
        s.timestamp = now;

        // Fit-candidate selection (user-approved design): the candidates are
        // the N = vol_fitting_point_count VALID points NEAREST to the forward
        // — NOT a delta band.  A delta band derived from the fitted curve is
        // self-referential (the curve's own wings decide which points may
        // shape those same wings) and empirically converged to an ATM-flat
        // attractor at every tested threshold (0.02/0.01/0.005 → trimmed
        // 12-14/8-9/9-10 points, permanently below need=15, refits stalled
        // for 3 days while the market offered 25-28 valid points).  Proximity
        // selection is curve-independent: no self-reference, no threshold
        // tuning, and dead wings never enter because only the densest region
        // around the forward is taken.  Greeks stay computed from the theo
        // vol — they are NOT used for admission at all.
        struct FitCand { double dist, K, iv; };
        bool hasUpside = false, hasDownside = false;
        std::vector<FitCand> cands;
        for (const auto& sd : _grid->getStrikesByExpiry(exp)) {
            if (!sd) continue;
            const wt_option::OptionData* pricing = nullptr;
            if (sd->call() && sd->call()->getMid() > 0)
                pricing = sd->call().get();
            if (sd->put() && sd->put()->getMid() > 0 &&
                (!pricing || sd->put()->getMid() < pricing->getMid()))
                pricing = sd->put().get();
            if (!pricing) continue;
            if (pricing->getMid() <= thr) continue;      // threshold gate
            const double iv = pricing->values(0).impliedVol();
            if (iv <= 0) continue;                       // IV quality gate
            const double K = sd->getStrikePrice();
            cands.push_back({std::fabs(std::log(K / fwd)), K, iv});
            if (K > fwd) hasUpside = true;
            else hasDownside = true;
        }
        // good-points gate (days-aware) + ups/downs quadrant gate: a
        // single-sided market must not be fitted.
        const size_t need = std::max<size_t>(4,
            volFitGoodPointsNeeded(ed->daysToExpiry(), fcfg.vol_fitting_good_points_thresh));
        const size_t ptsUngated = cands.size();
        if (ptsUngated < need || !hasUpside || !hasDownside) {
            WTSLogger::log_by_cat("om_fit", LL_DEBUG,
                "AsyncVolFitter exp={} skipped: ptsU={} need={} up={} down={}",
                exp, ptsUngated, need, hasUpside, hasDownside);
            // Market-readiness: insufficient VALID market points — the market
            // is not ready to be fitted; the pricer maps the cleared flag to
            // priced=false so nothing quotes/scans on a stale curve.
            // Hysteresis: a curve published < 30s ago stays authoritative
            // through transient point droughts (one-sided prints) — only a
            // sustained drought re-blocks.
            const auto ptIt = _expFitPublishT.find(exp);
            if (ptIt == _expFitPublishT.end()
                || now - ptIt->second >= MIN_FIT_AGE_BEFORE_REBLOCK)
                setExpiryFitReady(exp, false, "insufficient valid market points");
            continue;
        }
        // Take the N nearest valid points (both sides required among them).
        std::sort(cands.begin(), cands.end(),
                  [](const FitCand& a, const FitCand& b) { return a.dist < b.dist; });
        const size_t take = std::min(cands.size(),
            static_cast<size_t>(std::max(4, fcfg.vol_fitting_point_count)));
        bool selUp = false, selDown = false;
        for (size_t i = 0; i < take; ++i) {
            s.points.push_back({cands[i].K - fwd, cands[i].iv / atmVol});
            if (cands[i].K > fwd) selUp = true;
            else selDown = true;
        }
        if (!selUp || !selDown) {
            // Market IS liquid (ungated set passes) but the nearest-N window
            // is one-sided (forward near the grid edge) — the last accepted
            // curve stays authoritative; no readiness block.
            WTSLogger::log_by_cat("om_fit", LL_DEBUG,
                "AsyncVolFitter exp={} defer: nearest {} pts one-sided (keep last curve)",
                exp, take);
            continue;
        }
        snapshots.push_back(std::move(s));
    }
    if (snapshots.empty()) return false;
    if (!_asyncVolFitter.submit(std::move(snapshots))) return false;
    _lastVolFitSubmitTime = now;
    return true;
}

void HftOptionStrategy::publishAsyncVolFit()
{
    if (_blackPricer) {
        std::vector<uint32_t> published;
        if (_asyncVolFitter.tryPublish(*_blackPricer, &published)) {
            // Record publish times for the drought hysteresis; the readiness
            // lift itself happens in OptionPricer2::publishFittedCurves.
            const double now = _ctx ? _timeService.nowSeconds(_ctx) : 0.0;
            for (uint32_t exp : published)
                _expFitPublishT[exp] = now;
            // Force a reprice this batch so the newly published curve (and
            // the fitReady lift) takes effect immediately instead of waiting
            // for the next underlying-driven compute.
            _needsRefresh = true;
        }
    }
}

void HftOptionStrategy::submitAsyncStress(double now)
{
    if (!_risk || now - _lastStressTime < 60.0
        || _stress.scenarios().empty() || _asyncStress.busy()) return;
    auto g = _risk->getPositionGreeks();
    const double spot = _grid ? _grid->getUnderlyingPrice() : 0.0;
    if (!g || !(spot > 0.0)) return;

    wt_option::StressSnapshot snapshot;
    snapshot.seq = _stressSubmitSeq + 1;
    snapshot.sessionDate = _curSessionDate;
    snapshot.positionVersion = _positionBook.version();
    snapshot.submittedAt = now;
    snapshot.spot = spot;
    snapshot.portfolio = {g->delta(), g->gamma(), g->vega(), g->theta()};
    snapshot.scenarios = _stress.scenarios();   // deep copy, including names

    // Preserve the legacy stress calculation semantics: portfolio uses option
    // position delta; each expiry uses totalDelta (option + exclusive hedge),
    // while STRESS_EXP keeps logging option-only delta.
    snapshot.expiries.reserve(_grid->expiries().size());
    for (const auto& [exp, ed] : _grid->expiries()) {
        (void)ed;
        auto eg = _risk->getExpiryGreeks(exp);
        if (!eg) continue;
        snapshot.expiries.push_back({exp, eg->totalDelta(), eg->delta(),
                                     eg->gamma(), eg->vega(), eg->theta()});
    }

    if (_asyncStress.submit(std::move(snapshot))) {
        ++_stressSubmitSeq;
        _lastStressTime = now;
    }
}

void HftOptionStrategy::publishAsyncStress(double now)
{
    wt_option::StressReport report;
    if (!_asyncStress.tryTake(report)) return;
    if (report.seq <= _stressPublishedSeq) return;

    const bool fresh = wt_option::AsyncStress::isFresh(report,
        _stressPublishedSeq, _curSessionDate, _positionBook.version(),
        now, _stressResultTtlSec);
    _stressPublishedSeq = report.seq;
    if (!fresh) {
        // Never let an old position/session breach panic the new book. Consume
        // the stale result and make the next eligible compute resubmit promptly.
        _lastStressTime = -1e9;
        WTSLogger::log_by_cat("om_risk", LL_DEBUG,
            "STRESS discard stale result seq={} session={}/{} position={}/{} age={:.3f}s",
            report.seq, report.sessionDate, _curSessionDate,
            report.positionVersion, _positionBook.version(),
            now - report.submittedAt);
        return;
    }

    const auto& g = report.portfolio;
    const auto& w = report.worst;
    WTSLogger::log_by_cat("om_risk", LL_INFO,
        "STRESS worst={:.2f} scenario={} (spot={:.2f} delta={:.2f} gamma={:.4f} vega={:.2f} theta={:.2f})",
        w.pnl, w.scenario.name, report.spot, g.delta, g.gamma, g.vega, g.theta);
    for (const auto& r : report.all) {
        WTSLogger::log_by_cat("om_risk", LL_DEBUG,
            "STRESS {} pnl={:.2f} spot_shock={:.2f} vol_shock={:.2f}",
            r.scenario.name, r.pnl, r.scenario.spot_shock_pct,
            r.scenario.vol_shock);
    }
    if (_stressLimit > 0 && w.pnl < -_stressLimit
        && _tstate.type != wt_option::TradingStateType::Panic) {
        WTSLogger::log_by_cat("om_risk", LL_ERROR,
            "STRESS limit breached: worst={:.2f} < -{:.2f}, PANIC",
            w.pnl, _stressLimit);
        setState(wt_option::TradingStateType::Panic, "stress_limit");
    }
    for (const auto& er : report.expiries) {
        WTSLogger::log_by_cat("om_risk", LL_DEBUG,
            "STRESS_EXP {} worst={:.2f} scenario={} delta={:.2f}",
            er.expiry, er.worst.pnl, er.worst.scenario.name, er.optionDelta);
    }
}

// ============================================================================
// Market-readiness gate — strategy side.  Readiness is the single flag
// ExpiryData::isFitReady: session open and sustained point droughts clear it
// here; a successful fit publish sets it in OptionPricer2.  The pricer maps
// !fitReady to priced=false, which gates CTG quoting and scanner dispatch
// through the existing isPriced() checks — no parallel block set.
// ============================================================================
void HftOptionStrategy::setExpiryFitReady(uint32_t exp, bool ready, const char* reason)
{
    if (!_grid) return;
    wt_option::ExpiryDataPtr ed = _grid->getExpiryData(exp);
    if (!ed || ed->isFitReady() == ready) return;   // log transitions only
    ed->setFitReady(ready);
    WTSLogger::log_by_cat("om_fit", ready ? LL_INFO : LL_WARN,
        "MarketReadiness: expiry {} {} — {} (no theo-based quoting/scanning while blocked)",
        exp, ready ? "ready" : "BLOCKED", reason);
}

// ============================================================================
// Market freshness gate — stale feeds must not keep refreshing forward or keep
// old quotes working.  When the feed recovers, normal quoting resumes on the
// next batch.
// ============================================================================
bool HftOptionStrategy::isMarketFresh(uint64_t nowMs) const
{
    if (_marketStaleTimeoutMs == 0) return true;
    if (!_grid) return false;
    if (!_grid->isUnderlyingFresh(nowMs)) return false;
    if (!_grid->hasFreshOptionMarket(nowMs)) return false;

    if (_otg) {
        for (const auto& pair : _otg->getAllUnderlyingTradingData()) {
            const auto& utd = pair.second;
            if (utd && utd->isActive() &&
                !utd->isMarketFresh(nowMs, _marketStaleTimeoutMs)) {
                return false;
            }
        }
    }
    return true;
}

// ============================================================================
// checkMarginLimits — B1: estimated account margin vs configured ceiling.
// Simplified CN-exchange convention:
//   futures leg : qty × underlyingPx × volScale × futRate
//   short option: |qty| × (premium + optShortRate × underlyingPx) × volScale
// Rates are config-calibrated estimates — logs say "estimated"; the guard only
// warns / latches panic, never blocks individual orders.
// ============================================================================
void HftOptionStrategy::checkMarginLimits(double nowSec)
{
    if (!_marginCfg.enabled || _marginCfg.maxMargin <= 0) return;
    if ((nowSec - _lastMarginCheckTime) < _marginCfg.checkPeriodSec) return;
    _lastMarginCheckTime = nowSec;

    double udlPx = _grid ? _grid->getUnderlyingPrice() : 0;
    if (udlPx <= 0) return;

    double estMargin = 0;
    for (const auto& [mcode, instrumentPos] : _positionBook.view()) {
        const double pos = instrumentPos.net();
        double apos = std::fabs(pos);
        if (apos < 1e-9) continue;
        bool isOpt = CodeHelper::isStdChnFutOptCode(mcode.c_str());
        if (!isOpt) {
            // Futures leg — need contract size from comm info
            auto ci = CodeHelper::extractStdCode(mcode.c_str(), nullptr);
            std::string prodKey = fmt::format("{}.{}", ci._exchg, ci._product);
            WTSCommodityInfo* cinfo = _ctx ? _ctx->stra_get_comminfo(prodKey.c_str()) : nullptr;
            double volScale = (cinfo && cinfo->getVolScale() > 0) ? cinfo->getVolScale() : 1.0;
            estMargin += apos * udlPx * volScale * _marginCfg.futRate;
        } else if (pos < 0) {
            // Short option: premium received at risk + rate on underlying notional
            auto od = _grid ? _grid->get(mcode) : nullptr;
            double premium = od ? od->getLast() : 0;
            if (premium <= 0) continue;
            double volScale = od ? od->getMultiplier() : 1.0;
            estMargin += apos * (premium + _marginCfg.optShortRate * udlPx) * volScale;
        }
    }

    if (estMargin > _marginCfg.maxMargin) {
        if (!_limitsBreached.load()) {
            WTSLogger::log_by_cat("om_risk", LL_ERROR,
                "MARGIN GUARD BREACH (estimated): {:.0f} > max {:.0f} → panic latch",
                estMargin, _marginCfg.maxMargin);
        }
        _limitsBreached = true;
    } else if (estMargin > _marginCfg.maxMargin * _marginCfg.warnRatio) {
        WTSLogger::log_by_cat("om_risk", LL_WARN,
            "MARGIN GUARD WARNING (estimated): {:.0f} > {:.0f}% of max",
            estMargin, _marginCfg.warnRatio * 100);
    }
}

// ============================================================================
// R8: unified trading-state writers
// ============================================================================
void HftOptionStrategy::applyTradingState()
{
    if (!_traderCtx) return;
    const bool en = _tstate.enabledFlag();
    const bool pn = _tstate.panickedFlag();
    if (en != _traderCtx->enabled.load() || pn != _traderCtx->panicked.load()) {
        WTSLogger::log_by_cat("om_recovery", pn ? LL_WARN : LL_INFO,
            "TradingState: {} -> {} ({})  panicked={}",
            wt_option::toString(_tstate.type), _tstate.reason,
            en ? "ON" : "OFF", pn ? "Y" : "N");
    }
    _traderCtx->enabled = en;
    _traderCtx->panicked = pn;
}

bool HftOptionStrategy::_tradingStateEnabled() const
{
    return _tstate.enabledFlag();
}

void HftOptionStrategy::setState(wt_option::TradingStateType t, const std::string& reason)
{
    const wt_option::TradingStateType prev = _tstate.type;

    // P1 batch-3.1: arbitration guard — see TradingStateArbiter.h for the
    // single deterministic downgrade policy (unit-tested).  P0-1d: the
    // CURRENT state's entry reason is passed along so the guard can
    // distinguish an EOD auto-disable (session_end -> recoverable at the
    // next session_begin) from an operator STOP (hotcmd_stop -> persists).
    if (!wt_option::shouldAllowTransition(prev, t, reason, _tstate.reason)) {
        WTSLogger::log_by_cat("om_recovery", LL_WARN,
            "TradingStateArbiter: ignore downgrade {} -> {} (reason={})",
            wt_option::toString(prev), wt_option::toString(t), reason);
        return;
    }

    _tstate.type = t;
    _tstate.reason = reason;
    applyTradingState();

    // A STOP/Disabled transition is an order-management action, not merely a
    // flag change.  Refresh after enabled=false clears desired markets and
    // drains the resulting cancels unconditionally.
    if (t == wt_option::TradingStateType::Disabled
        && prev != wt_option::TradingStateType::Disabled
        && reason == "hotcmd_stop"
        && _ctg && _tstate.channelReady) {
        _ctg->refresh();
        _ctg->drainPendingQuotes();
    }
}

// ============================================================================
// R9: hot-command bus registration
// ============================================================================
// ============================================================================
// P1 batch-5.5: graded UI alert, 2s global rate limit.
// ============================================================================
void HftOptionStrategy::pushUiAlert(uint8_t level, const std::string& msg) {
    if (!_uiBridge) return;
    const double now = _ctx ? _timeService.nowSeconds(_ctx) : 0.0;
    if (now - _lastUiAlertSec < 2.0) {
        ++_uiAlertsSuppressed;
        return;
    }
    _lastUiAlertSec = now;
    wt_option::UiEventFrame ev;
    ev.type = wt_option::UiEventType::Alert;
    ev.seq = _batchCount;
    ev.tsWallMs = wt_option::UiBridge::wallMsNow();
    ev.level = level;
    // surface the rate-limit pressure: how many alerts the 2s window absorbed
    ev.msg = _uiAlertsSuppressed > 0
        ? msg + " [+" + std::to_string(_uiAlertsSuppressed) + " suppressed]"
        : msg;
    _uiAlertsSuppressed = 0;
    _uiBridge->pushEvent(ev);
}

// ============================================================================
// Audit 11-23 (P1): hot-parameter registry — single source of truth.
// ============================================================================
void HftOptionStrategy::buildParamRegistry()
{
    // Global keys on the sync_param dual path.  The shm pointer is read at
    // CALL time (share_domain may bind it after registration), so the
    // lambdas capture member POINTERS, not the pointer values.
    auto mk = [&](double* HotParams::*mp, double HftOptionStrategy::*mm,
                  double lo, double hi, const char* name) {
        _paramRegistry.push_back({name, lo, hi, false, true, nullptr,
            [this, mp, mm](uint32_t, double v) {
                if (this->_hot.*mp) *(this->_hot.*mp) = v; else this->*mm = v;
            },
            [this, mp, mm](uint32_t) {
                return this->_hot.*mp ? *(this->_hot.*mp) : this->*mm;
            },
            nullptr,   // erase: global overrides are not PARAMRESET-able
            [this, mm](uint32_t) { return this->*mm; }});   // config baseline
    };
    // Alpha weights are intentionally NOT in the UI hot-param panel (既定要求:
    // alpha 权重不进面板). Their config-time defaults still flow through
    // sync_param below, but applyHotParams only re-asserts them in legacy
    // mode (alpha.mode=legacy) — in signals mode they are a dead config
    // surface, see alpha-dimension-design-revision-20261204.md.  Runtime
    // alpha configuration lives in `signals.alpha[]`
    // (type/enable/params.weight), loaded once at startup by setupSignals.
    mk(&HotParams::volcurve_weight, &HftOptionStrategy::_volcurveWeight, 0, 1, "volcurve_weight");
    mk(&HotParams::sticky_base, &HftOptionStrategy::_sticky_base, 0, 5, "sticky_base");
    mk(&HotParams::improve_retreat_ratio, &HftOptionStrategy::_improve_retreat, 1, 10, "improve_retreat_ratio");
    mk(&HotParams::trade_shock_ticks, &HftOptionStrategy::_tradeShockTicks, 0, 10, "trade_shock_ticks");
    // v3 risk-shift hot params
    mk(&HotParams::risk_shift_distort_delta, &HftOptionStrategy::_riskShiftDistortDelta, 0, 100, "risk_shift_distort_delta");
    mk(&HotParams::risk_shift_max_delta, &HftOptionStrategy::_riskShiftMaxDelta, 0, 500, "risk_shift_max_delta");
    mk(&HotParams::risk_shift_distort_vega, &HftOptionStrategy::_riskShiftDistortVega, 0, 100, "risk_shift_distort_vega");
    mk(&HotParams::risk_shift_max_vega, &HftOptionStrategy::_riskShiftMaxVega, 0, 500, "risk_shift_max_vega");
    mk(&HotParams::risk_shrink_start, &HftOptionStrategy::_riskShrinkStart, 0, 1, "risk_shrink_start");
    mk(&HotParams::risk_shift_distort_vega_vol, &HftOptionStrategy::_riskShiftDistortVegaVol, 0, 0.1, "risk_shift_distort_vega_vol");
    mk(&HotParams::risk_shift_max_vega_vol, &HftOptionStrategy::_riskShiftMaxVegaVol, 0, 0.1, "risk_shift_max_vega_vol");
    // max_tps (int-typed storage)
    _paramRegistry.push_back({"max_tps", 1, 10000, false, true, nullptr,
        [this](uint32_t, double v) {
            const int32_t t = static_cast<int32_t>(v);
            if (_hot.max_tps) *_hot.max_tps = t; else _maxTPS = t;
        },
        [this](uint32_t) { return static_cast<double>(hotVal(_hot.max_tps, _maxTPS)); },
        nullptr,
        [this](uint32_t) { return static_cast<double>(_maxTPS); }});

    // Per-expiry keys ("base:YYYYMM") — stored in maps; applyHotParams
    // merges them with the config defaults before pushing to the pricer.
    auto mkExp = [&](const char* name, double lo, double hi, const char* field,
                     std::map<uint32_t, double>& m,
                     const std::function<double(const ExpiryConfig&)>& cfgVal) {
        _paramRegistry.push_back({name, lo, hi, true, true, field,
            [this, &m](uint32_t exp, double v) { m[exp] = v; },
            [this, &m, cfgVal](uint32_t exp) {
                auto it = m.find(exp);
                if (it != m.end()) return it->second;
                auto ec = _expiryConfigs.find(exp);
                return ec != _expiryConfigs.end() ? cfgVal(ec->second) : 0.0;
            },
            [this, &m](uint32_t exp) { m.erase(exp); },   // batch 3: PARAMRESET
            [this, cfgVal](uint32_t exp) {
                auto ec = _expiryConfigs.find(exp);
                return ec != _expiryConfigs.end() ? cfgVal(ec->second) : 0.0;
            }});
    };
    mkExp("targ_delta", -5000, 5000, "targDelta", _hotTargDelta,
          [](const ExpiryConfig& e) { return e.targ_delta; });
    mkExp("targ_vega", -5000, 5000, "targVega", _hotTargVega,
          [](const ExpiryConfig& e) { return e.targ_vega; });
    // B1 (2026-11-28): [0,1] was dimensionally wrong for cu — sprd_fwd is
    // the forward's actual bid/ask spread in yuan (cu futures tick = 10), so
    // the correct value was unreachable while a meaningless 1.0 was legal
    // (the 11-27 14:14 tune hit exactly this ceiling).  Sub-tick values are
    // still legal but warned by the C1 sanity guardrail in setHotParam.
    mkExp("sprd_fwd", 0, 50, "sprdFwd", _hotSprdFwd,
          [](const ExpiryConfig& e) { return e.sprd_fwd; });
    mkExp("sprd_atmvol", 0, 1, "sprdAtmvol", _hotSprdAtmvol,
          [](const ExpiryConfig& e) { return e.sprd_atmvol; });
    mkExp("sprd_corr", -1, 1, "sprdCorr", _hotSprdCorr,
          [](const ExpiryConfig& e) { return e.sprd_corr; });
    // Batch 2 (hot-params-alignment-plan §A): quoting/obligation params —
    // quantbox GUI parity (delta band, position caps, futures spread,
    // auto-close).  max_qsize carries the C1 obligation hard-reject in
    // setHotParam (never below min_quote_qty).
    mkExp("delta_min", 0, 0.5, "deltaMin", _hotDeltaMin,
          [](const ExpiryConfig& e) { return e.delta_min; });
    mkExp("delta_max", 0.5, 1, "deltaMax", _hotDeltaMax,
          [](const ExpiryConfig& e) { return e.delta_max; });
    mkExp("max_qsize", 1, 10, "maxQsize", _hotMaxQsize,
          [](const ExpiryConfig& e) { return e.max_qsize; });
    mkExp("max_pos_stk", 0, 500, "maxPosStk", _hotMaxPosStk,
          [](const ExpiryConfig& e) { return e.max_pos_stk; });
    mkExp("max_pos_opt", 0, 500, "maxPosOpt", _hotMaxPosOpt,
          [](const ExpiryConfig& e) { return e.max_pos_opt; });
    mkExp("sprd_fut", 0, 100, "sprdFut", _hotSprdFut,
          [](const ExpiryConfig& e) { return e.sprd_fut; });
    mkExp("enable_auto_close", 0, 1, "autoClose", _hotAutoClose,
          [](const ExpiryConfig& e) { return e.enable_auto_close ? 1.0 : 0.0; });
}

// ============================================================================
// Batch 3 (§C3): per-product ranges from config — mk/mkExp keep code-level
// defaults; `param_ranges` overrides them at startup so switching products
// (cu -> au/IO ...) never needs a code change.  Forms: base -> [lo,hi]
// array or {min,max} object.  Unknown bases warn (typo shield) and are
// ignored; schema + SETPARAM clamp pick the override up automatically.
// ============================================================================
void HftOptionStrategy::applyParamRangesFromConfig()
{
    WTSVariant* pr = cfgPtr_ ? cfgPtr_->get("param_ranges") : nullptr;
    if (!pr || !pr->isObject()) return;
    for (const auto& baseName : pr->memberNames()) {
        const std::string base = baseName;
        WTSVariant* rng = pr->get(baseName.c_str());
        if (!rng) continue;
        double lo = 0, hi = 0;
        bool ok = false;
        if (rng->type() == wtp::WTSVariant::VT_Array && rng->size() == 2) {
            lo = rng->get(static_cast<uint32_t>(0))->asDouble();
            hi = rng->get(static_cast<uint32_t>(1))->asDouble();
            ok = true;
        } else if (rng->type() == wtp::WTSVariant::VT_Object
                   && rng->has("min") && rng->has("max")) {
            lo = rng->getDouble("min");
            hi = rng->getDouble("max");
            ok = true;
        }
        if (!ok || !(hi >= lo)) {
            WTSLogger::log_by_cat("om_cmd", LL_WARN,
                "param_ranges: '{}' malformed (need [lo,hi] or {{min,max}} with hi>=lo) — ignored",
                base);
            continue;
        }
        bool matched = false;
        for (auto& d : _paramRegistry) {
            if (d.base != base) continue;
            d.min = lo;
            d.max = hi;
            matched = true;
        }
        if (matched)
            WTSLogger::log_by_cat("om_cmd", LL_INFO,
                "param_ranges: {} = [{}, {}]", base, lo, hi);
        else
            WTSLogger::log_by_cat("om_cmd", LL_WARN,
                "param_ranges: unknown param '{}' — ignored", base);
    }
}

const HftOptionStrategy::ParamDesc* HftOptionStrategy::findParamDesc(
    const std::string& key, uint32_t& exp) const
{
    const size_t colon = key.find(':');
    if (colon == std::string::npos) {
        exp = 0;
        for (const auto& d : _paramRegistry)
            if (!d.perExpiry && d.base == key) return &d;
        return nullptr;
    }
    const std::string base = key.substr(0, colon);
    for (const auto& d : _paramRegistry) {
        if (!d.perExpiry || d.base != base) continue;
        try { exp = std::stoul(key.substr(colon + 1)); }
        catch (...) { exp = 0; return nullptr; }
        return &d;
    }
    return nullptr;
}

void HftOptionStrategy::appendParamAudit(const std::string& key, double oldV, double newV)
{
    // Batch 3 (§E): size-capped rotation — param_audit.log.1 keeps the
    // previous generation (single generation is enough for an operator-
    // action trail; the SETPARAM cadence is seconds apart at most).
    std::error_code fsEc;
    if (std::filesystem::exists("generated/param_audit.log", fsEc)) {
        const auto sz = std::filesystem::file_size("generated/param_audit.log", fsEc);
        if (!fsEc && sz > 5 * 1024 * 1024)
            std::filesystem::rename("generated/param_audit.log",
                "generated/param_audit.log.1", fsEc);
    }
    std::ofstream out("generated/param_audit.log", std::ios::app);
    if (!out.is_open()) return;
    const std::time_t t = std::time(nullptr);
    char buf[32] = {0};
    std::strftime(buf, sizeof buf, "%F %T", std::localtime(&t));
    out << buf << "," << key << "," << oldV << "," << newV << "\n";
}

// ============================================================================
// C1 (2026-11-28): dimensional sanity guardrails for spread-like hot params
// (hot-params-alignment-plan-20261128.md §C).  Warn-only: the value still
// applies — operator intent wins, we just make the dimensional consequence
// visible at set time.  The pure decision (unit-tested) lives in
// quote_risk::sprdHotParamSanity; here we only gather ctx-aware inputs and
// format the message.  Hard-reject cases (max_qsize < min_quote_qty,
// obligation conflict) arrive with the batch-2 hot params.
// ============================================================================
double HftOptionStrategy::futuresPriceTick(uint32_t exp) const
{
    auto it = _expiryConfigs.find(exp);
    if (it == _expiryConfigs.end() || !_ctx) return 0.0;
    const std::string& hc = it->second.hedgeCode;
    const std::string& code = !hc.empty() ? hc : it->second.underlyingCode;
    if (code.empty()) return 0.0;
    auto ci = CodeHelper::extractStdCode(code.c_str(), nullptr);
    std::string prodKey = fmt::format("{}.{}", ci._exchg, ci._product);
    WTSCommodityInfo* cinfo = _ctx->stra_get_comminfo(prodKey.c_str());
    return cinfo ? cinfo->getPriceTick() : 0.0;
}

std::string HftOptionStrategy::hotParamSanityMsg(const ParamDesc& d,
    uint32_t exp, double value) const
{
    if (!d.perExpiry || exp == 0) return "";
    if (d.base != "sprd_fwd" && d.base != "sprd_atmvol") return "";
    auto it = _expiryConfigs.find(exp);
    double cfgDefault = 0.0, futTick = 0.0;
    if (it != _expiryConfigs.end()) {
        cfgDefault = (d.base == "sprd_fwd") ? it->second.sprd_fwd
                                            : it->second.sprd_atmvol;
    }
    if (d.base == "sprd_fwd")
        futTick = futuresPriceTick(exp);
    const auto s = wt_option::quote_risk::sprdHotParamSanity(d.base, value, cfgDefault, futTick);
    switch (s) {
    case wt_option::quote_risk::SprdSanity::SPRD_FWD_SUB_TICK:
        return fmt::format("sprd_fwd = {} is below 1 futures tick ({}) — "
            "core_spread delta term and rp_delta(=sprd_fwd/2) are dead; "
            "semantic is the forward's ACTUAL bid/ask spread in yuan",
            value, futTick);
    case wt_option::quote_risk::SprdSanity::SPRD_ATMVOL_NARROW:
        return fmt::format("sprd_atmvol = {} is >50% below config default "
            "({}) — tight quotes raise repricing/fill churn in trends",
            value, cfgDefault);
    default:
        return "";
    }
}

// ============================================================================
// Batch 2 (hot-params-alignment-plan-20261128.md §A/P0-1): the single
// canonical per-expiry push.  Startup (setupPricer), EXPIRYENABLE on and
// applyHotParams all share this path — no toggle can diverge and silently
// reset tuned values (the 11-27 P0-1 bug: off→on reset hot sprd_* to the
// enableExpiry hardcodes while the UI echo kept showing them).
// ============================================================================
void HftOptionStrategy::pushExpiryHotAware(uint32_t exp, bool enableIt)
{
    if (!_compositePricer) return;
    auto ecIt = _expiryConfigs.find(exp);
    if (ecIt == _expiryConfigs.end()) return;
    const ExpiryConfig& ec = ecIt->second;
    auto hget = [](const std::map<uint32_t, double>& m, uint32_t e, double def) {
        auto it = m.find(e);
        return it != m.end() ? it->second : def;
    };

    const double targD   = hget(_hotTargDelta, exp, ec.targ_delta);
    const double targV   = hget(_hotTargVega, exp, ec.targ_vega);
    const double sprdFwd = hget(_hotSprdFwd, exp, ec.sprd_fwd);
    const double sprdAtm = hget(_hotSprdAtmvol, exp, ec.sprd_atmvol);
    const double sprdCorr = hget(_hotSprdCorr, exp, ec.sprd_corr);
    const double sprdFut = hget(_hotSprdFut, exp, ec.sprd_fut);
    const double dMin    = hget(_hotDeltaMin, exp, ec.delta_min);
    const double dMax    = hget(_hotDeltaMax, exp, ec.delta_max);
    const int32_t qsize  = static_cast<int32_t>(hget(_hotMaxQsize, exp, ec.max_qsize));
    const int32_t posStk = static_cast<int32_t>(hget(_hotMaxPosStk, exp, ec.max_pos_stk));
    const int32_t posOpt = static_cast<int32_t>(hget(_hotMaxPosOpt, exp, ec.max_pos_opt));
    const bool autoClose = hget(_hotAutoClose, exp, ec.enable_auto_close ? 1.0 : 0.0) != 0.0;

    if (enableIt)
        _compositePricer->enableExpiry(exp, dMin, dMax);   // creates the erc when cold
    else
        _compositePricer->setDeltaBand(exp, dMin, dMax);   // find-only, no materialize
    _compositePricer->setExpirySpread(exp, sprdFwd, sprdAtm, sprdCorr);
    _compositePricer->setSprdFut(exp, sprdFut);
    _compositePricer->setMaxPosQty(exp, qsize, posStk, posOpt);
    _compositePricer->setMinQuoteQty(exp, ec.min_quote_qty);   // obligation floor: config-only
    _compositePricer->setExpiryCloseParams(exp, autoClose,
        static_cast<int32_t>(ec.close_pos_thresh));
    _compositePricer->setExpiryTargets(exp, targD, targV);
}

// ============================================================================
// Batch 3 (§D-3): PARAMRESET,<key> — the symmetric undo of SETPARAM.  Drops
// the hot override (map erase + json key drop) and re-pushes the config
// default through applyHotParams.  v3 持久语义下的配套恢复动作：没有它，
// 一个 config 等值的热调键会永远遮蔽 config（改 config 无效）。
// ============================================================================
bool HftOptionStrategy::resetHotParam(const std::string& key, std::string& err)
{
    uint32_t exp = 0;
    const ParamDesc* d = findParamDesc(key, exp);
    if (!d) { err = "key not hot-adjustable: " + key; return false; }
    if (!d->perExpiry || !d->erase) {
        // Global keys: the baseline (fallback member) is restored at restart
        // anyway; without a PARAMRESET channel they simply keep the tuned
        // value — documented in the plan §D-3.
        err = "PARAMRESET supports per-expiry keys only (globals follow config at restart)";
        return false;
    }
    const double oldV = d->read(exp);
    d->erase(exp);
    _hotStamps.erase(key);
    _hotUpdatePending.store(true, std::memory_order_release);
    const double newV = d->read(exp);   // config default (hot map entry gone)
    if (d->persist) writeHotParams();   // key already erased from _hotStamps
    appendParamAudit("RESET:" + key, oldV, newV);
    WTSLogger::log_by_cat("om_cmd", LL_INFO,
        "PARAMRESET: {} {} -> {} (config default)", key, oldV, newV);
    if (!_replayingHotParams)
        pushUiAlert(0, fmt::format("PARAMRESET {}: {} -> {} (config default)",
            key, oldV, newV));
    return true;
}

// ============================================================================
// P1 batch-5.4: hot-param persistence (see header comment).
// Batch 3 (§D-3/§E): the file is now v2 ({"v","ts","by"} per key, decode
// tolerates v1 bare numbers) — every persisted value carries WHERE/WHEN it
// was set, and PARAMRESET can drop a single key from the full rewrite.
// ============================================================================
void HftOptionStrategy::persistHotParam(const std::string& key, double value) {
    // P1: the registry's persist flag replaces the handwritten whitelist.
    uint32_t exp = 0;
    const ParamDesc* d = findParamDesc(key, exp);
    if (!d || !d->persist) return;
    // Replay fills _hotStamps from the file itself (preserving the original
    // ts/by) and deliberately does NOT rewrite the disk copy here — the file
    // converts to v2 on the next explicit SETPARAM or session normalization.
    if (_replayingHotParams) return;
    _hotStamps[key] = {value, static_cast<int64_t>(std::time(nullptr)), "ui"};
    writeHotParams();
}

void HftOptionStrategy::writeHotParams(bool dropKey, const std::string& dropKeyName) {
    // Full-file rewrite from _hotStamps (adopted from disk at replay):
    // SETPARAM is an operator action (seconds apart at most), not a hot-path
    // event. Session normalization uses the same path so expired keys and
    // tdate cannot diverge between the two writers.
    const std::string path = "generated/hot_params.json";
    if (dropKey) _hotStamps.erase(dropKeyName);
    if (_hotStamps.empty()) {
        // Keep the P1 recovery rule: a session-boundary cleanup must not
        // create a new file, nor replace a malformed/foreign file with an
        // empty one. Dropping the LAST key intentionally rewrites to an
        // empty params object (explicit operator action).
        if (!dropKey) return;
    }
    const std::string text = wt_option::hotparam::encodeHotParams(_curSessionDate, _hotStamps);
    std::ofstream out(path, std::ios::trunc);
    if (out.is_open()) out << text;
}

void HftOptionStrategy::persistHotParamsForSession() {
    // Batch 3: session normalization — stamp carried-over values "session"
    // so the UI can tell "still live from yesterday's tune" apart from a
    // fresh in-day SETPARAM, then rewrite tdate + prune expired keys.
    for (auto& [k, s] : _hotStamps) {
        s.ts = static_cast<int64_t>(std::time(nullptr));
        s.by = "session";
    }
    writeHotParams();
}

size_t HftOptionStrategy::replayHotParams() {
    std::ifstream in("generated/hot_params.json");
    if (!in.is_open()) return 0;
    std::stringstream ss; ss << in.rdbuf();
    // Batch 3 (§E): decode via HotParamStore — v1 bare numbers and v2
    // {"v","ts","by"} objects both feed the replay; the file's stamps are
    // adopted into _hotStamps so provenance (ts/by) survives restarts.
    auto f = wt_option::hotparam::decodeHotParams(ss.str());
    if (!f.ok) return 0;

    // The setHotParam hook writes the member when the shm pointer is not yet
    // bound — replay BEFORE sync_param (:751) so the member value becomes the
    // framework-registered default.  registerCommands runs in that window.
    size_t applied = 0;
    _replayingHotParams = true;   // P2: suppress alert toasts during replay
    for (auto& [key, stamp] : f.params) {
        // B2 (2026-11-25): prune expired per-expiry keys on replay so stale
        // months (e.g. targ_delta:202612) never replay into the hot maps.
        const auto colon = key.find(':');
        if (colon != std::string::npos && isExpiredExpiryMonth(key.substr(colon + 1))) {
            WTSLogger::log_by_cat("om_cmd", LL_INFO,
                "hot-param replay: expired key dropped: {}", key);
            continue;
        }
        _hotStamps[key] = stamp;   // batch 3: adopt provenance BEFORE the set
        const double value = stamp.v;
        uint32_t exp = 0;
        const ParamDesc* pd = findParamDesc(key, exp);
        if (!pd || !pd->persist) continue;
        // B12: accept old persisted keys during the deprecation cycle, but
        // never drop them silently. Numeric behavior is intentionally unchanged.
        if (key == "risk_shift_distort_vega" || key == "risk_shift_max_vega")
            WTSLogger::log_by_cat("om_cmd", LL_WARN,
                "hot-param replay: {} is deprecated; migrate to {}_vol",
                key, key.c_str());
        std::string err;
        // _cmdHandlers exposes the same hooks the UI SETPARAM uses.
        if (_cmdHandlers.setHotParam(key, value, err)) {
            WTSLogger::log_by_cat("om_cmd", LL_INFO,
                "hot-param replayed from disk: {} = {}", key, value);
            ++applied;
        } else {
            // Roll the stamp back out — the value is NOT live.
            _hotStamps.erase(key);
            WTSLogger::log_by_cat("om_cmd", LL_WARN,
                "hot-param replay FAILED: {} = {} ({})", key, value, err);
        }
    }
    _replayingHotParams = false;
    return applied;
}

// ============================================================================
// P1 follow-up: runtime per-expiry quoting switch.
// ============================================================================
bool HftOptionStrategy::setExpiryEnabled(uint32_t exp, bool enable) {
    auto it = _expiryConfigs.find(exp);
    if (it == _expiryConfigs.end()) {
        WTSLogger::log_by_cat("om_cmd", LL_WARN,
            "EXPIRYENABLE: expiry {} not configured", exp);
        return false;
    }
    auto& ec = it->second;
    if (ec.enable == enable) {
        WTSLogger::log_by_cat("om_cmd", LL_INFO,
            "EXPIRYENABLE: expiry {} already {}", exp, enable ? "on" : "off");
        return true;
    }
    ec.enable = enable;
    if (!_compositePricer) return false;

    if (enable) {
        // Batch 2 (P0-1): one canonical hot-aware push — a quoting toggle
        // must not silently reset operator-tuned values (the old path called
        // enableExpiry with config values, whose unconditional sprd reset
        // wiped hot sprd_* while the UI echo kept showing them).
        pushExpiryHotAware(exp, /*enableIt=*/true);
    } else {
        _compositePricer->setExpiryEnabled(exp, false);
    }
    WTSLogger::log_by_cat("om_cmd", LL_INFO,
        "EXPIRYENABLE: expiry {} quoting -> {} (hot, effective max_qsize={})",
        exp, enable ? "ON" : "OFF", ec.max_qsize);
    _needsRefresh = true;
    return true;
}

void HftOptionStrategy::registerCommands()
{
    buildParamRegistry();   // P1: registry before the replay at the tail
    applyParamRangesFromConfig();   // batch 3 (§C3): config range overrides
    wt_option::OptionCommandHandlers::Hooks hooks;
    hooks.setState = [this](wt_option::TradingStateType t, const std::string& reason) {
        setState(t, reason);
    };
    hooks.channelReady = [this]() { return _tstate.channelReady; };
    hooks.setQModeAll = [this](const std::string& mode, std::string& err) -> bool {
        if (!_otg || !_ctg || !_grid) { err = "not initialized"; return false; }
        if (mode != "on" && mode != "off" && mode != "close") {
            err = "QMODE needs <on|off|close>";
            return false;
        }
        for (const auto& od : _grid->getAllOptions()) {
            if (od && od->getTradingData())
                _ctg->onSetQMode(od->getCode(), mode);
        }
        return true;
    };
    hooks.executeOrder = [this](const std::string& code, bool isBuy,
                                double px, uint32_t qty) {
        return executeOrder(code, isBuy, px, qty);
    };
    hooks.cancelAll = [this](const std::string& code) {
        executeCancel(code);
    };
    // P2 UI: cancel one order by framework localid (double-click cancel).
    hooks.cancelOne = [this](uint32_t localid, std::string& err) -> bool {
        if (!_tstate.channelReady || _channelDown.load(std::memory_order_acquire)) {
            err = "channel not ready";
            return false;
        }
        if (!executeCancel(localid)) {
            err = "stra_cancel failed (unknown id or channel)";
            return false;
        }
        return true;
    };
    // P2 UI: hot parameter write. Whitelist = ONLY the keys applyHotParams()
    // consumes hot (5 alpha weights + volcurve_weight + sticky_base +
    // improve_retreat_ratio + trade_shock_ticks + max_tps).  Dual path per
    // v2.1: sync_param ptr when share_domain is active, member +
    // _hotUpdatePending otherwise (current dist default) — applyHotParams()
    // picks it up later in this same on_batch_complete.
    // Audit 11-23 (P1): hot writes route through the ParamRegistry — one
    // table drives validation, routing, persistence, the snapshot
    // values/schema echo and the audit trail.  See buildParamRegistry().
    hooks.setHotParam = [this](const std::string& key, double value, std::string& err) -> bool {        if (!std::isfinite(value)) { err = "value not finite"; return false; }
        uint32_t exp = 0;
        const ParamDesc* d = findParamDesc(key, exp);
        if (!d) {
            // differentiate "unknown key" from "known base, bad :suffix"
            const size_t colon = key.find(':');
            if (colon != std::string::npos) {
                const std::string base = key.substr(0, colon);
                for (const auto& dd : _paramRegistry)
                    if (dd.perExpiry && dd.base == base) {
                        err = "bad expiry suffix in " + key;
                        return false;
                    }
            }
            err = "key not hot-adjustable: " + key;
            return false;
        }
        if (key == "risk_shift_distort_vega" || key == "risk_shift_max_vega")
            WTSLogger::log_by_cat("om_cmd", LL_WARN,
                "SETPARAM {} is deprecated; use {}_vol", key, key.c_str());
        if (d->perExpiry && _expiryConfigs.count(exp) == 0) {
            err = "expiry not configured: " + std::to_string(exp);
            return false;
        }
        if (value < d->min || value > d->max) {
            err = fmt::format("{} out of range [{},{}]", key, d->min, d->max);
            return false;
        }
        // C1 (hot-params-alignment-plan §C, 2026-11-28): dimensional sanity
        // warning — warn-only, the value still applies below.  Replay is
        // exempt here: persisted values were operator-approved when set,
        // ctx/tick lookups may be unbound during startup, and toasts are
        // suppressed anyway — replay only range-clamps.
        if (!_replayingHotParams) {
            const std::string warn = hotParamSanityMsg(*d, exp, value);
            if (!warn.empty()) {
                WTSLogger::log_by_cat("om_cmd", LL_WARN,
                    "hot-param sanity: {}", warn);
                pushUiAlert(0, "hot-param sanity: " + warn);
            }
            // C1 hard reject (batch 2, plan §C): the ONE hard-reject case —
            // quote size may never drop below the obligation floor.
            // (Replay-exempt: persisted values were operator-approved when
            // set, under the same rule.)
            if (d->base == "max_qsize") {
                auto ecIt = _expiryConfigs.find(exp);
                if (ecIt != _expiryConfigs.end()
                    && value < ecIt->second.min_quote_qty) {
                    err = fmt::format("max_qsize {} < min_quote_qty {} "
                        "(obligation floor) — rejected",
                        value, ecIt->second.min_quote_qty);
                    WTSLogger::log_by_cat("om_cmd", LL_WARN,
                        "hot-param reject: {} — {}", key, err);
                    return false;
                }
            }
        }
        const double oldValue = d->read(exp);
        d->write(exp, value);
        _hotUpdatePending.store(true, std::memory_order_release);
        WTSLogger::log_by_cat("om_cmd", LL_INFO,
            "{}: {} = {} (was {})",
            _replayingHotParams ? "hot-param replay" : "UI SETPARAM",
            key, value, oldValue);
        if (d->persist) persistHotParam(key, value);   // P1 batch-5.4
        appendParamAudit(key, oldValue, value);
        // P2: explicit UI回显 — toast via the existing alert frame (startup
        // replay stays silent to avoid a burst of stale notifications).
        if (!_replayingHotParams) {
            // C4 (batch 3, plan §C4): coarse impact estimate in the echo —
            // spread params in FUTURES ticks (口径约定见方案 §B).
            std::string impact;
            if (d->perExpiry && exp != 0
                && (d->base == "sprd_fwd" || d->base == "sprd_fut")) {
                const double tick = futuresPriceTick(exp);
                if (tick > 0)
                    impact = fmt::format(" [={:.2f} fut ticks]", value / tick);
            }
            pushUiAlert(0, fmt::format("SETPARAM {}: {} -> {}{}",
                key, oldValue, value, impact));
        }
        return true;
    };
    // P3: single-code quote mode — same CTG entry the grid-wide hook uses.
    hooks.resetHotParam = [this](const std::string& key, std::string& err) -> bool {
        return resetHotParam(key, err);
    };
    hooks.setQModeOne = [this](const std::string& code, const std::string& mode,
                               std::string& err) -> bool {
        if (!_otg || !_ctg || !_grid) { err = "not initialized"; return false; }
        if (mode != "on" && mode != "off" && mode != "close") {
            err = "mode needs on|off|close";
            return false;
        }
        auto od = _grid->get(code);
        if (!od) { err = "unknown code: " + code; return false; }
        _ctg->onSetQMode(code, mode);
        return true;
    };
    // P3: cancel every live order. Channel check mirrors executeCancel; each
    // cancel goes through the same stra_cancel path as a single cancel.
    hooks.cancelAllLive = [this]() -> uint32_t {
        if (!_ctx || !_tstate.channelReady || _channelDown.load(std::memory_order_acquire)) {
            // P1 follow-up: make the channel-fence skip VISIBLE — during a
            // disconnect/SimNow daily-maintenance window CTP physically
            // cannot cancel; the recovery sweep on reconnect covers it.
            WTSLogger::log_by_cat("om_cmd", LL_WARN,
                "UI CANCELALL skipped: channel fence (not ready or down) — "
                "recovery sweep will cancel all on reconnect");
            return 0;
        }
        uint32_t n = 0;
        for (const auto& kv : _orderRegistry.orders()) {
            const auto& rec = kv.second;
            if (rec.done || rec.rejected) continue;
            if (executeCancel(kv.first)) ++n;
        }
        WTSLogger::log_by_cat("om_cmd", LL_INFO,
            "UI CANCELALL: {} cancels issued", n);
        return n;
    };
    _cmdHandlers.registerAll(_cmdBus, std::move(hooks));

    // P1 follow-up: per-expiry quoting on/off — EXPIRYENABLE,<expiry>,<on|off>
    _cmdBus.registerCommand("EXPIRYENABLE",
        [this](const std::vector<std::string>& args, std::string& err) {
            // CommandBus passes ALL tokens (args[0] = verb itself)
            if (args.size() < 3) { err = "EXPIRYENABLE needs <expiry>,<on|off>"; return false; }
            const uint32_t exp = static_cast<uint32_t>(std::strtoul(args[1].c_str(), nullptr, 10));
            if (exp == 0) { err = "bad expiry"; return false; }
            const bool on = (args[2] == "on" || args[2] == "ON" || args[2] == "1");
            const bool off = (args[2] == "off" || args[2] == "OFF" || args[2] == "0");
            if (!on && !off) { err = "mode needs on|off"; return false; }
            return setExpiryEnabled(exp, on);
        });
    // P1 follow-up: per-expiry quote MODE — QMODEE,<expiry>,<on|off|close>
    // (the grid-wide QMODE applies to every series; this scopes to one).
    _cmdBus.registerCommand("QMODEE",
        [this](const std::vector<std::string>& args, std::string& err) {
            // CommandBus passes ALL tokens (args[0] = verb itself)
            if (args.size() < 3) { err = "QMODEE needs <expiry>,<on|off|close>"; return false; }
            const uint32_t exp = static_cast<uint32_t>(std::strtoul(args[1].c_str(), nullptr, 10));
            if (exp == 0) { err = "bad expiry"; return false; }
            const std::string& mode = args[2];
            if (mode != "on" && mode != "off" && mode != "close") {
                err = "mode needs on|off|close"; return false;
            }
            if (!_ctg || !_grid) { err = "not initialized"; return false; }
            int n = 0;
            for (const auto& od : _grid->getAllOptions()) {
                if (!od || od->getExpiry() != exp) continue;
                auto otd = od->getTradingData();
                if (otd && _ctg->onSetQMode(od->getCode(), mode)) ++n;
            }
            WTSLogger::log_by_cat("om_cmd", LL_INFO,
                "QMODEE: expiry {} mode {} applied to {} contracts", exp, mode, n);
            return true;
        });

    // Hot-param replay is invoked by on_init AFTER setupPricer (not here):
    // this function registers commands while the pricer config mirror is not
    // yet initialized, so replaying here would be overwritten by setupPricer.
}

// ============================================================================
// R10: portfolio delta-hedge executor tick
// ============================================================================
double HftOptionStrategy::resolveDeltaPerLot()
{
    if (_otg && !_primaryHedgeCode.empty()) {
        auto utd = _otg->getUnderlyingTradingData(_primaryHedgeCode);
        if (utd && utd->getContractSize() > 0)
            return utd->getContractSize();
    }
    if (_ctx && !_primaryHedgeCode.empty()) {
        auto ci = CodeHelper::extractStdCode(_primaryHedgeCode.c_str(), nullptr);
        std::string prodKey = fmt::format("{}.{}", ci._exchg, ci._product);
        WTSCommodityInfo* cinfo = _ctx->stra_get_comminfo(prodKey.c_str());
        if (cinfo && cinfo->getVolScale() > 0)
            return cinfo->getVolScale();
    }
    if (!_deltaHedgeLotWarned) {
        _deltaHedgeLotWarned = true;
        WTSLogger::log_by_cat("om_hedge", LL_ERROR,
            "DeltaHedger: cannot resolve delta_per_lot for hedge code '{}'; hedge disabled until configured",
            _primaryHedgeCode);
    }
    return 0.0;
}

// ============================================================================
// Level-triggered quotable-zone query (B4).  Pure function — see header for
// the contract.  curSec is mapped into each section's own timeline (adding
// 86400 to early-morning seconds for cross-midnight sections) so open-lag and
// close-lead compare correctly around midnight.
// ============================================================================
bool HftOptionStrategy::isInQuotableZone(uint32_t curSec,
    const std::vector<std::pair<uint32_t, uint32_t>>& secSecs,
    int32_t stopLeadSec, int32_t resumeLagSec)
{
    for (const auto& [s, e] : secSecs) {
        uint32_t t = curSec;
        if (t < s && e > 86400 && t < e - 86400)
            t += 86400;
        if (t >= s + static_cast<uint32_t>(resumeLagSec)
            && t < e - static_cast<uint32_t>(stopLeadSec))
            return true;
    }
    return false;
}

void HftOptionStrategy::disarmCloseFlatten()
{
    _closeFlattenActive = false;
    // Cancel any hedge order that did not fill in the close window — an
    // unfilled flatten order resting through the break would fill later at a
    // stale level, becoming an unintended directional position.
    for (uint32_t id : _hedgeCoord.inflightIds())
        executeCancel(id);
}

// ============================================================================
// Close-section detection (user requirement): no strategy-layer close times.
// A section end that starts an inter-section gap >= the median gap is a daily
// close — SHFE: 15:00 (6h gap to the night session) and 01:00 (8h gap to the
// next day); the 2h lunch break is below the median and never qualifies.
// CFFEX (no night session): only 15:00 qualifies.  A single-section market
// treats its only end as the close.
// ============================================================================
void HftOptionStrategy::computeCloseSectionEnds()
{
    _closeSectionEndsComputed = true;
    _closeSectionEnds.clear();
    if (!_sessionInfo) return;

    std::vector<std::pair<uint32_t, uint32_t>> secs;   // (startSec, endSecNorm)
    for (const auto& sec : _sessionInfo->getTradingSections()) {
        uint32_t s = (sec.first_raw / 100) * 3600 + (sec.first_raw % 100) * 60;
        uint32_t e = (sec.second_raw / 100) * 3600 + (sec.second_raw % 100) * 60;
        if (e <= s) e += 86400;      // cross-midnight section (e.g. 2100-0100)
        secs.emplace_back(s, e);
    }
    if (secs.empty()) return;
    std::sort(secs.begin(), secs.end());

    if (secs.size() == 1) {
        _closeSectionEnds.insert(secs[0].second % 86400);
        return;
    }

    std::vector<uint32_t> gaps;
    gaps.reserve(secs.size());
    for (size_t i = 0; i + 1 < secs.size(); ++i)
        gaps.push_back(secs[i + 1].first - secs[i].second);
    gaps.push_back(secs.front().first + 86400 - secs.back().second);   // wrap

    std::vector<uint32_t> sorted = gaps;
    std::sort(sorted.begin(), sorted.end());
    const uint32_t median = sorted[sorted.size() / 2];

    for (size_t i = 0; i < secs.size(); ++i) {
        if (gaps[i] >= median)
            _closeSectionEnds.insert(secs[i].second % 86400);
    }
    WTSLogger::log_by_cat("om_hedge", LL_INFO,
        "Close flatten: {} daily close(s) from session sections (median gap {}s)",
        _closeSectionEnds.size(), median);
}

// ============================================================================
// v4 P1b: reducing-channel failure gate (analysis/panic-design-benchmark-plan.md).
// Exposure over limit alone never panics (the original never panics on
// position risk — it is managed by quote shift + directional suppression +
// the futures bail-out tier). Panic fires only when the REDUCING channel is
// PROVEN dead: no reducing fills for panic_fail_streak_sec, enough attempts
// to judge (≥3), and reject rate ≥ panic_fail_rate.
// ============================================================================
bool HftOptionStrategy::reducingChannelFailed(double nowSec) const
{
    if (!_limitsBreached.load(std::memory_order_relaxed)) return false;

    // Window anchor: last reducing fill; before the first fill, the first
    // reducing order (a restart with a dead account starts its clock then).
    const double anchor = (_redLastFillSec >= 0) ? _redLastFillSec : _redFirstOrderSec;
    if (anchor < 0) return false;                        // no reducing attempt yet
    if (nowSec - anchor < _panicFailStreakSec) return false;
    if (_redOrdersSinceFill < 3) return false;           // too few attempts to judge

    const double rate = _redRejectsSinceFill / static_cast<double>(_redOrdersSinceFill);
    return rate >= _panicFailRate;
}

void HftOptionStrategy::noteReducingOrder(double nowSec)
{
    if (_redFirstOrderSec < 0) _redFirstOrderSec = nowSec;
    ++_redOrdersSinceFill;
}

void HftOptionStrategy::noteReducingFill(double nowSec)
{
    _redLastFillSec = nowSec;
    _redOrdersSinceFill = 0;
    _redRejectsSinceFill = 0;
}

void HftOptionStrategy::noteReducingReject()
{
    ++_redRejectsSinceFill;
}

void HftOptionStrategy::checkDeltaHedge(double nowSec)
{
    if (!_deltaHedgeEnable || !_risk) return;

    if (_hedgeCfg.deltaPerLot <= 0) {
        _hedgeCfg.deltaPerLot = resolveDeltaPerLot();
        if (_hedgeCfg.deltaPerLot <= 0) return;
    }
    _hedgeCoord.setHedgeCode(_primaryHedgeCode);
    _hedgeCoord.setDeltaPerLot(_hedgeCfg.deltaPerLot);
    // P1 (2026-11-18): multi-leg rebalancing — one exclusive leg per enabled
    // expiry hedging totalDelta(exp) (option + that month's exclusive hedge
    // legs; shared legs excluded), plus the optional shared residual leg.
    _hedgeCoord.setLegs(_hedgeLegs);
    _hedgeCoord.setSharedLeg(_sharedHedgeCode);

    // v3 risk-tier (quote-shift-design-proposal-v3.md §4): futures hedge is
    // the bail-out tier. Below bail_pgn the quote-shift channel owns delta —
    // disarm the hedger (huge threshold). At/above it, arm with the bail
    // threshold. pgn_d uses the SAME normalization as the pricer
    // (risk_prem_opt), so |pgn_d| ≥ 1.0 coincides with RiskLimitsEx breach.
    double portfolioTarg = 0.0;
    for (const auto& [exp, t] : _hotTargDelta) {
        auto ecIt = _expiryConfigs.find(exp);
        if (ecIt != _expiryConfigs.end() && ecIt->second.enable) portfolioTarg += t;
    }
    _hedgeCoord.setPortfolioTargetDelta(portfolioTarg);
    const double riskTolD = _compositePricer ? _compositePricer->riskTolDelta() : 10.0;
    const double pgnD = (riskTolD > 0)
        ? (_risk->getPortfolioDelta() - portfolioTarg) / riskTolD : 0.0;
    if (_hedgeBailPgn > 0) {
        const double effTh = (std::fabs(pgnD) >= _hedgeBailPgn)
            ? _hedgeBailThreshold
            : 1e12;   // disarm — quote-shift owns delta inside the band
        _hedgeCoord.setEffectiveThreshold(effTh);
    } else {
        _hedgeCoord.setEffectiveThreshold(0);   // legacy (no tiering)
    }

    if (_closeFlattenActive) {        // Close-phase flatten: half-lot deadband (excess >= 0.5 lot rounds up
        // to one lot), target 0, fast cooldown. Self-terminating because
        // getPortfolioDelta() includes the futures hedge leg (m_pfuDelta).
        // Pricing CROSSES the spread with flatten_aggr_ticks of aggression:
        // the HftMocker fills a limit only when the opposite quote stays at
        // or better than it on a later tick (zero queue priority), and the
        // close-window tape runs away within one tick — passive mid limits
        // were filled 0/8 in replay, leaving stale orders resting through the
        // break. +N ticks fills on the very next tick; the slippage is the
        // honest cost of an aggressive flatten (same idea as WtFutuCore
        // closeout paying the spread).
        wt_option::DeltaHedgeExecutor::Config fcfg = _hedgeCfg;
        fcfg.thresholdDelta = 0.5 * _hedgeCfg.deltaPerLot;
        fcfg.targetDelta = 0;
        fcfg.cooldownSec = std::min(_hedgeCfg.cooldownSec, 1.0);
        const double pd = _risk->getPortfolioDelta();
        const double excess = pd - fcfg.targetDelta;
        double px = 0;
        if (std::fabs(excess) >= fcfg.thresholdDelta && _otg) {
            auto utd = _otg->getUnderlyingTradingData(_primaryHedgeCode);
            if (utd) {
                const double tick = utd->getTickSize() > 0 ? utd->getTickSize() : 0;
                const double aggr = _flattenAggrTicks * tick;
                px = (excess < 0)
                    ? (utd->getAsk() > 0 ? utd->getAsk() + aggr : utd->getMid())
                    : (utd->getBid() > 0 ? utd->getBid() - aggr : utd->getMid());
            }
        }
        _hedgeCoord.check(fcfg, nowSec, pd, px);
        return;
    }
    _hedgeCoord.checkMulti(nowSec,
        [this](uint32_t exp) {
            auto eg = _risk ? _risk->getExpiryGreeks(exp) : nullptr;
            if (!eg) return 0.0;
            // v3: net the per-expiry target (same anchor as the L3 shift) —
            // the leg hedges the GAP to targ, decide() stays target-0.
            auto t = _hotTargDelta.find(exp);
            return eg->totalDelta() - (t != _hotTargDelta.end() ? t->second : 0.0);
        },
        [this, portfolioTarg](uint32_t) {
            return _risk ? _risk->getPortfolioDelta() - portfolioTarg : 0.0;
        });
}

// ============================================================================
// on_params_updated — P10: hot-update callback (实盘模式, 回测不触发)
// ============================================================================
void HftOptionStrategy::on_params_updated()
{
    // Framework callback thread: only signal; the worker owns grid/CTG/OQM.
    _hotUpdatePending.store(true, std::memory_order_release);
    // Wake the worker even in a completely quiet market.  Without a reliable
    // control event, STOP/PANIC could sit behind an empty event loop forever.
    if (_async)
        _async->enqueue_control();
    WTSLogger::log_by_cat("om_cmd", LL_INFO,
        "HftOptionStrategy[{}] PARAMS HOT UPDATE queued", id());
}

void HftOptionStrategy::applyHotParams()
{
    WTSLogger::log_by_cat("om_cmd", LL_INFO,
        "HftOptionStrategy[{}] === PARAMS HOT UPDATE ===", id());

    // 1. Read hot values into the Composite MM pricer config. GammaScalp is a
    // separate strategy pricer (dynamic hedging), not this alpha-weight path.
    if (_compositePricer) {
        // Alpha architecture (alpha-dimension-design-revision-20261204.md):
        // fallback wgt_* hot-apply ONLY in legacy mode.  In signals/off mode
        // these weights are a dead config surface; applying them anyway was
        // the 12-04 config trap (top-level wgt_* vs signals.alpha[].weight).
        if (_compositePricer->effectiveAlphaMode() == wt_option::AlphaMode::Legacy) {
            const double vega = hotVal(_hot.wgt_vegaflow, _wgt_vegaflow);
            const double front = hotVal(_hot.wgt_frontfut_skew, _wgt_frontfut_skew);
            const double delta = hotVal(_hot.wgt_deltaflow, _wgt_deltaflow);
            const double atm = hotVal(_hot.wgt_atmsig, _wgt_atmsig);
            const double roll = hotVal(_hot.wgt_rollema, _wgt_rollema);
            _compositePricer->setAlphaWeights(vega, front, delta, atm, roll);
            _wgt_vegaflow = vega;
            _wgt_frontfut_skew = front;
            _wgt_deltaflow = delta;
            _wgt_atmsig = atm;
            _wgt_rollema = roll;
        } else if (!_alphaFallbackSkipLogged) {
            _alphaFallbackSkipLogged = true;
            WTSLogger::log_by_cat("om_cmd", LL_INFO,
                "applyHotParams: fallback alpha weights (wgt_*) skipped — "
                "alpha.mode={} (only legacy mode consumes them)",
                wt_option::alphaModeName(_compositePricer->effectiveAlphaMode()));
        }
        // Audit 11-22 (round 3): GVV blend weight (quantbox gvv_weight knob).
        // setGvvWeightDefault re-pushes the effective weight for every active
        // expiry, per-expiry overrides included.
        const double gvw = hotVal(_hot.volcurve_weight, _volcurveWeight);
        _compositePricer->setGvvWeightDefault(gvw);
        _volcurveWeight = gvw;
        // Audit 11-23: quoting params (quantbox GUI parity — read at quote/
        // fill time from the pricer config, so the setters take effect on
        // the next refresh).
        const double sb = hotVal(_hot.sticky_base, _sticky_base);
        const double irr = hotVal(_hot.improve_retreat_ratio, _improve_retreat);
        const int32_t tst = static_cast<int32_t>(hotVal(_hot.trade_shock_ticks, _tradeShockTicks));
        _compositePricer->setStickyBase(sb);
        _compositePricer->setImproveRetreatRatio(irr);
        _compositePricer->setTradeShockTicks(tst);
        _sticky_base = sb;
        _improve_retreat = irr;
        _tradeShockTicks = tst;
        // v3 risk-shift hot params (quote-shift-design-proposal-v3.md §7).
        {
            const double dd = hotVal(_hot.risk_shift_distort_delta, _riskShiftDistortDelta);
            const double md = hotVal(_hot.risk_shift_max_delta, _riskShiftMaxDelta);
            const double dv = hotVal(_hot.risk_shift_distort_vega, _riskShiftDistortVega);
            const double mv = hotVal(_hot.risk_shift_max_vega, _riskShiftMaxVega);
            const double rs = hotVal(_hot.risk_shrink_start, _riskShrinkStart);
            _compositePricer->setRiskShiftDistortDelta(dd);
            _compositePricer->setRiskShiftMaxDelta(md);
            _compositePricer->setRiskShiftDistortVega(dv);
            _compositePricer->setRiskShiftMaxVega(mv);
            _compositePricer->setRiskShrinkStart(rs);
            _riskShiftDistortDelta = dd;
            _riskShiftMaxDelta = md;
            _riskShiftDistortVega = dv;
            _riskShiftMaxVega = mv;
            _riskShrinkStart = rs;
            // 2026-11-25 follow-up: vol-space vega shift (preferred when set).
            const double dvv = hotVal(_hot.risk_shift_distort_vega_vol, _riskShiftDistortVegaVol);
            const double mvv = hotVal(_hot.risk_shift_max_vega_vol, _riskShiftMaxVegaVol);
            _compositePricer->setRiskShiftDistortVegaVol(dvv);
            _compositePricer->setRiskShiftMaxVegaVol(mvv);
            _riskShiftDistortVegaVol = dvv;
            _riskShiftMaxVegaVol = mvv;
        }
        // Audit 11-23: per-expiry hot params (targ_*/sprd_*:<exp>).  Merge
        // each key with its config default so a single-key hot set never
        // clobbers the sibling parameter's current effective value.
        // Audit 11-23 (batch-2 refactor): ONE canonical hot-aware push per
        // expiry that owns any per-expiry hot key.  Merge semantics inside
        // pushExpiryHotAware: hot map wins, config default fallback — a
        // single-key set never clobbers the sibling parameters.
        {
            std::set<uint32_t> exps;
            for (const auto& [e, _] : _hotTargDelta) exps.insert(e);
            for (const auto& [e, _] : _hotTargVega) exps.insert(e);
            for (const auto& [e, _] : _hotSprdFwd) exps.insert(e);
            for (const auto& [e, _] : _hotSprdAtmvol) exps.insert(e);
            for (const auto& [e, _] : _hotSprdCorr) exps.insert(e);
            for (const auto& [e, _] : _hotSprdFut) exps.insert(e);
            for (const auto& [e, _] : _hotDeltaMin) exps.insert(e);
            for (const auto& [e, _] : _hotDeltaMax) exps.insert(e);
            for (const auto& [e, _] : _hotMaxQsize) exps.insert(e);
            for (const auto& [e, _] : _hotMaxPosStk) exps.insert(e);
            for (const auto& [e, _] : _hotMaxPosOpt) exps.insert(e);
            for (const auto& [e, _] : _hotAutoClose) exps.insert(e);
            for (uint32_t e : exps)
                pushExpiryHotAware(e, /*enableIt=*/false);
        }
        WTSLogger::log_by_cat("om_cmd", LL_INFO,
            "  alpha weights (mode={}, legacy-only): vega={} frontfut={} delta={} atmsig={} rollema={} | volcurve_weight={}"
            " | sticky_base={} improve_retreat={} shock_ticks={}",
            wt_option::alphaModeName(_compositePricer->effectiveAlphaMode()),
            _wgt_vegaflow, _wgt_frontfut_skew, _wgt_deltaflow, _wgt_atmsig, _wgt_rollema,
            gvw, sb, irr, tst);
    }

    // 2. Update TPS
    int32_t newTps = hotVal(_hot.max_tps, _maxTPS);
    if (newTps != _maxTPS && _ctg) {
        WTSLogger::log_by_cat("om_cmd", LL_INFO,
            "  maxTPS: {} → {}", _maxTPS, newTps);
        _maxTPS = newTps;
        _ctg->setMaxTransactionsPerSec(_maxTPS);
    }

    // 3. Runtime control via command param
    int32_t cmd = hotVal(_hot.command, 0);
    if (cmd != 0) {
        switch (cmd) {
            case 1: // Stop trading
                setState(wt_option::TradingStateType::Disabled, "hotcmd_stop");
                break;
            case 2: // Panic — stays enabled so risk-reducing cancels flow
                setState(wt_option::TradingStateType::Panic, "hotcmd_panic");
                break;
            case 3: // Resume
                setState(_tstate.channelReady ? wt_option::TradingStateType::Normal
                                              : wt_option::TradingStateType::Disabled,
                         "hotcmd_resume");
                // B13: manual resume also clears the latched fill-price panic
                if (_fillPriceChecker) _fillPriceChecker->clearPanic();
                break;
        }
        if (_hot.command) *_hot.command = 0;
    }

    // 4. QuoteMode override
    int32_t qmode = hotVal(_hot.qmode_override, 0);
    if (qmode != 0 && _otg && _ctg) {
        std::string modeStr = (qmode == 1) ? "on" : (qmode == -1) ? "off" : "close";
        for (const auto& od : _grid->getAllOptions()) {
            if (od && od->getTradingData()) {
                _ctg->onSetQMode(od->getCode(), modeStr);
            }
        }
        if (_hot.qmode_override) *_hot.qmode_override = 0;
    }

    // 5. B8: Manual order via hot-param string
    if (_hot.manual_order && _hot.manual_order[0] != '\0') {
        std::string cmd(_hot.manual_order);
        // Parse: "B,code,price,qty" / "S,code,price,qty" / "C,code"
        std::vector<std::string> tokens;
        size_t start = 0, end;
        while ((end = cmd.find(',', start)) != std::string::npos) {
            tokens.push_back(cmd.substr(start, end - start));
            start = end + 1;
        }
        tokens.push_back(cmd.substr(start));

        // R9: structured dispatch via the command bus (ORDER/CANCEL/STOP/...)
        std::string err;
        if (!_cmdBus.dispatch(cmd, err)) {
            WTSLogger::log_by_cat("om_cmd", LL_WARN,
                "CommandBus rejected '{}': {}", cmd, err);
        }
        // Clear the command (reset shared memory string)
        // sync_param returns const char* pointing to shared memory; we can't
        // write through const, so we track via counter to avoid re-processing
        _hot.manual_order_counter++;
        // The ShareManager clears the string externally after reading
    }
}

// ============================================================================
// P1 UI snapshot builder — worker thread only. Read-only on engine state;
// the only writes are to the POD view handed to the UiBridge IO thread.
// Fields the engine cannot source stay at their POD defaults and encode as
// JSON null (see UiSnapshotBuilder::encode*).
// ============================================================================
void HftOptionStrategy::buildUiSnapshot(wt_option::UiSnapshotView& v)
{
    using namespace wt_option;

    v.seq = _batchCount;
    v.tsWallMs = UiBridge::wallMsNow();

    v.hedgeDeltaThreshold = _hedgeCfg.thresholdDelta;   // P1 batch-5.1
    v.stateType = toString(_tstate.type);
    v.stateReason = _tstate.reason;
    v.channelReady = _tstate.channelReady;
    v.underlyingReady = _tstate.underlyingReady;
    v.enabled = _tstate.enabledFlag();
    v.panicked = _tstate.panickedFlag();
    v.tdate = _curSessionDate;

    if (_risk) {
        auto pg = _risk->getPositionGreeks();
        if (pg) {
            v.hasGreeks = true;
            v.gDelta = pg->delta();
            v.gGamma = pg->gamma();
            v.gVega = pg->vega();
            v.gVegaTW = pg->vegaTW();
            v.gTheta = pg->theta();
        }
        // Audit 11-22 (round 2): the hedger's trigger quantity — option
        // delta + futures-hedge delta (OptionRisk::getPortfolioDelta).
        v.pfDelta = _risk->getPortfolioDelta();
    }

    // PnL mirrors the compute loop: options + hedge underlyings. Trackers are
    // created lazily there every batch, so this read never allocates.
    double cur = 0, realized = 0, turnover = 0;
    if (_grid) {
        for (const auto& od : _grid->getAllOptions()) {
            if (!od) continue;
            auto otd = od->getTradingData();
            if (!otd) continue;
            auto pt = otd->getPnlTracker();
            if (!pt) continue;
            cur += pt->getCurPnl();
            realized += pt->getRealizedPnl();
            turnover += pt->getCurTurnover();
        }
    }
    if (_otg) {
        for (const auto& pair : _otg->getAllUnderlyingTradingData()) {
            auto utd = pair.second;
            if (!utd) continue;
            auto pt = utd->getPnlTracker();
            if (!pt) continue;
            cur += pt->getCurPnl();
            realized += pt->getRealizedPnl();
            turnover += pt->getCurTurnover();
        }
    }
    v.hasPnl = true;
    v.pnlCur = cur;
    v.pnlRealized = realized;
    v.pnlTurnover = turnover;

    // Risk / limits
    v.limitsBreached = _limitsBreached.load(std::memory_order_relaxed);
    // 2026-11-25 follow-up: expose worst exposure/limit ratio to the UI.
    v.riskSeverity = _riskSeverity.load(std::memory_order_relaxed);
    v.tpsMax = _maxTPS;
    v.tps = _ctg ? _ctg->getTransactionCount() : 0;
    // P0-3: order-journal reconcile counters (expected-live is reloaded at
    // each session begin; known/unknown accumulate as broker events arrive).
    v.reconcileExpectedLive = static_cast<uint32_t>(_journalLiveExpected.size());
    v.reconcileKnownSurvivor = _knownSurvivorCount;
    v.reconcileUnknownLive = _unknownLiveCount;
    // P1/UI-1: PositionGuard health aggregate (per-contract guards).
    v.guardTotal = static_cast<uint32_t>(_positionGuards.size());
    uint32_t notOk = 0;
    for (const auto& kv : _positionGuards)
        if (kv.second && !kv.second->isOK()) ++notOk;
    v.guardNotOk = notOk;
    const auto ss = _quoteStats.getSessionSummary();
    v.ordersSent = ss.totalOrders;
    v.fills = ss.totalFills;
    v.cancels = ss.totalCancels;
    v.rejects = ss.totalRejects;
    v.cancelRatio = ss.totalOrders ? static_cast<double>(ss.totalCancels) / ss.totalOrders : 0.0;
    v.fillRatio = ss.totalOrders ? static_cast<double>(ss.totalFills) / ss.totalOrders : 0.0;

    // Session stop countdown — best effort; null before the section table
    // exists (first timer) or after the last section has ended.
    {
        const uint32_t curSec = static_cast<uint32_t>(wt_option::ctxTimeSeconds(_ctx));
        for (const auto& sec : _secSecs) {
            if (sec.second <= static_cast<uint32_t>(_stopLeadSeconds)) continue;
            const uint32_t stopAt = sec.second - static_cast<uint32_t>(_stopLeadSeconds);
            if (curSec < stopAt) {
                v.hasSessionStop = true;
                v.sessionStopInSec = static_cast<int32_t>(stopAt - curSec);
                break;
            }
        }
    }

    // Health
    // P1 batch-6.4: prediction accuracy into the UI
    v.predResolved = _predEvaluator.resolvedCount();
    v.predHitRate = _predEvaluator.hitRate();
    v.predMae = _predEvaluator.meanAbsError();
    v.scanResolved = _predEvaluator.scanResolvedCount();
    v.scanHitRate = _predEvaluator.scanHitRate();
    v.scanIc = _predEvaluator.scanIC();

    v.batchP50 = _batchLatencyUs.p50();
    v.batchP95 = _batchLatencyUs.p95();
    v.batchP99 = _batchLatencyUs.p99();
    v.aepEvents = _async ? _async->totalEvents() : 0;
    v.queueDrops = _async ? _async->queueDrops() : 0;
    v.mdOverflow = _async ? _async->mdOverflowDepth() : 0;
    v.traderDepth = _async ? _async->traderDepth() : 0;
    v.eventDrops = _uiBridge ? _uiBridge->eventDrops() : 0;
    v.snapshotCoalesced = _uiBridge ? _uiBridge->snapshotCoalesced() : 0;

    // Expiries (peek-only risk reads: never lazy-create expiry aggregates)
    if (_grid && _pricer) {
        for (const auto& kv : _grid->expiries()) {
            const ExpiryData* ed = kv.second.get();
            if (!ed) continue;
            const double atmVol = _pricer->getATMVol(kv.first);
            const double atmSprd = _pricer->getATMVolSprd(kv.first);
            const OptionExpiryGreeks* eg = _risk ? _risk->peekExpiryGreeks(kv.first) : nullptr;
            UiExpiryView ev;
            UiSnapshotBuilder::buildExpiry(_grid->getStrikesByExpiry(kv.first),
                                           *ed, atmVol, atmSprd, eg, ev);
            // P1 (2026-11-18): quoting enable from the expiry config so the UI
            // can grey out disabled series.
            auto ecIt = _expiryConfigs.find(kv.first);
            ev.quoting = (ecIt != _expiryConfigs.end()) && ecIt->second.enable;
            if (ecIt != _expiryConfigs.end()) {
                // P1 batch-5.2: current-vs-target display in the UI.
                // Audit 11-23: hot map wins over the config snapshot echo.
                const double td = _hotTargDelta.count(kv.first)
                    ? _hotTargDelta[kv.first] : ecIt->second.targ_delta;
                if (td != 0.0) { ev.hasTargDelta = true; ev.targDelta = td; }
                const double tv = _hotTargVega.count(kv.first)
                    ? _hotTargVega[kv.first] : ecIt->second.targ_vega;
                if (tv != 0.0) { ev.hasTargVega = true; ev.targVega = tv; }
                // Audit 11-23: hot spread params echo (sprd_*:<exp> keys).
                const double sf = _hotSprdFwd.count(kv.first)
                    ? _hotSprdFwd[kv.first] : ecIt->second.sprd_fwd;
                const double sav = _hotSprdAtmvol.count(kv.first)
                    ? _hotSprdAtmvol[kv.first] : ecIt->second.sprd_atmvol;
                const double sc = _hotSprdCorr.count(kv.first)
                    ? _hotSprdCorr[kv.first] : ecIt->second.sprd_corr;
                ev.hasSprd = true; ev.sprdFwd = sf; ev.sprdAtmvol = sav; ev.sprdCorr = sc;
                // Batch 2: quoting/obligation echo (hot-wins over config) —
                // the SetParamPanel reads these via the schema expField.
                auto hEcho = [&](const std::map<uint32_t, double>& m, double def) {
                    auto hm = m.find(kv.first);
                    return hm != m.end() ? hm->second : def;
                };
                ev.deltaMin = hEcho(_hotDeltaMin, ecIt->second.delta_min);
                ev.deltaMax = hEcho(_hotDeltaMax, ecIt->second.delta_max);
                ev.maxQsize = static_cast<int32_t>(hEcho(_hotMaxQsize, ecIt->second.max_qsize));
                ev.maxPosStk = static_cast<int32_t>(hEcho(_hotMaxPosStk, ecIt->second.max_pos_stk));
                ev.maxPosOpt = static_cast<int32_t>(hEcho(_hotMaxPosOpt, ecIt->second.max_pos_opt));
                ev.sprdFut = hEcho(_hotSprdFut, ecIt->second.sprd_fut);
                ev.autoClose = hEcho(_hotAutoClose, ecIt->second.enable_auto_close ? 1.0 : 0.0);
            }
            v.expiries.push_back(std::move(ev));
        }
    }

    // Live orders — the snapshot is the authority; events are hints.
    for (const auto& kv : _orderRegistry.orders()) {
        const auto& rec = kv.second;
        if (rec.done || rec.rejected) continue;
        UiOrderView o;
        o.id = kv.first;
        o.code = rec.code;
        o.buy = rec.isBuy;
        o.px = rec.issuePx;
        o.qty = rec.totalQty;
        o.filled = rec.filledQty;
        o.t = rec.issuedTime;
        o.tag = static_cast<uint8_t>(rec.tag);          // P1 batch-4.3
        ++v.liveByTag[o.tag & 3];
        v.orders.push_back(std::move(o));
    }

    // P1 batch-4.3: per-source fill buckets (registry-attributed)
    {
        uint64_t mm = 0, hg = 0, sc = 0, un = 0;
        _orderRegistry.tagFillCounts(mm, hg, sc, un);
        v.fillsByTag[0] = (uint32_t)un; v.fillsByTag[1] = (uint32_t)mm;
        v.fillsByTag[2] = (uint32_t)hg; v.fillsByTag[3] = (uint32_t)sc;
    }

    // Contract meta for the frontend ticket
    if (_grid) {
        for (const auto& od : _grid->getAllOptions()) {
            if (!od) continue;
            v.contracts.emplace_back(od->getCode(),
                std::make_pair(od->getMultiplier(), od->getTickSize()));
        }
    }

    // P1: params echo is registry-generated — flat values for globals
    // (per-expiry values ride their expiry object) + the UI schema.
    v.hasParams = true;
    for (const auto& pd : _paramRegistry) {
        if (pd.perExpiry) continue;
        v.pValues[pd.base] = pd.read(0);
        v.pSchema.push_back({pd.base, pd.min, pd.max, pd.perExpiry, pd.expField});
    }
    for (const auto& pd : _paramRegistry) {
        if (!pd.perExpiry) continue;
        v.pSchema.push_back({pd.base, pd.min, pd.max, pd.perExpiry, pd.expField});
    }
    // Batch 3 (§E): config baselines (diff badge) + provenance stamps
    // ("which operator value is live, since when, via which channel").
    // Per-expiry defaults use the "base:expiry" compound key for every
    // configured expiry the UI can select.
    for (const auto& pd : _paramRegistry) {
        if (!pd.defaultRead) continue;
        if (!pd.perExpiry) {
            v.pDefaults[pd.base] = pd.defaultRead(0);
            continue;
        }
        for (const auto& [exp, _] : _expiryConfigs) {
            const std::string fullKey = pd.base + ":" + std::to_string(exp);
            v.pDefaults[fullKey] = pd.defaultRead(exp);
        }
    }
    for (const auto& [k, s] : _hotStamps)
        v.pMeta[k] = s;
}

void HftOptionStrategy::collectUiFills(std::vector<wt_option::UiFillView>& out)
{
    out.clear();
    for (const auto& kv : _orderRegistry.orders()) {
        const auto& rec = kv.second;
        for (const auto& f : rec.fills) {
            wt_option::UiFillView fv;
            fv.code = rec.code;
            fv.buy = rec.isBuy;
            fv.px = f.px;
            fv.qty = f.qty;
            fv.t = f.timeSim;   // strategy clock — consistent under replay
            fv.tag = static_cast<uint8_t>(rec.tag);   // P1 batch-4.3
            if (rec.ctx.valid) {                       // P1 batch-6.3
                fv.hasCtx = true;
                fv.theo = rec.ctx.theo;
                fv.midAtIssue = rec.ctx.mid;
                fv.iv = rec.ctx.iv;
                fv.delta = rec.ctx.delta;
                fv.gamma = rec.ctx.gamma;
                fv.vega = rec.ctx.vega;
                fv.theta = rec.ctx.theta;
            }
            out.push_back(std::move(fv));
        }
    }
    std::sort(out.begin(), out.end(),
              [](const wt_option::UiFillView& a, const wt_option::UiFillView& b) { return a.t < b.t; });
    if (out.size() > 500)
        out.erase(out.begin(), out.end() - 500);   // most recent 500, chronological
}
