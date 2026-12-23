/*!
 * \file HftOptionStrategy.cpp
 * \brief Option MM Strategy - HFT framework implementation
 *
 * Hot-update params via ShareManager.
 * Full chain: on_tick -> grid.onTick(discovery) -> computeValues -> CTG.refresh -> quote/buy/sell
 */
// Standard headers FIRST
#include <cstring>
#include "config/PricerConfigLoader.h"
#include "config/OqmConfigLoader.h"
#include "core/StrategyComposer.h"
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
#include "core/OptionAsyncEventProcessor.h"
#include "data/OptionGrid.h"
#include "data/OptionData.h"
#include "data/OptionValues.h"
#include "data/ExpiryData.h"
#include "quote/QuoteRiskHelpers.h"
#include "vol/GarchLiteEstimator.h"
#include "data/StrikeData.h"
#include "data/OptionGrid.h"
#include "trading/OptionTradingGrid.h"
#include "quote/OptionQuoteManager.h"
#include "risk/OptionRisk.h"
#include "data/OptionRiskData.h"
#include "pricing/CompositeOptionPricer.h"
#include "pricing/OptionPricer2.h"
#include "trading/ControllableTradingGrid.h"
#include "Scanners/IScanModule.h"
#include "Signals/SignalFactory.h"
#include "Signals/AlphaSignals.h"
#include "Signals/RiskSignals.h"
#include "data/CffexIOStrikeFinder.h"
#include "data/DceMOStrikeFinder.h"
#include "data/ListedStrikeFinder.h"
#include "trading/TradingStateArbiter.h"

#include <rapidjson/document.h>
#include <rapidjson/writer.h>
#include <rapidjson/stringbuffer.h>
#include <fstream>
#include <sstream>
#include "trading/TradingState.h"
#include "core/CommandBus.h"
#include "trading/DeltaHedgeExecutor.h"
#include "pricing/PredictionEvaluator.h"
#include "config/ConfigValidator.h"
#include "ui/UiSnapshotBuilder.h"
#include "core/TelemetryBus.h"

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
        if (_pricerBundle.mmDriver) _grid->removeListener(_pricerBundle.mmDriver.get());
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
namespace {
/// Howard Hinnant's days_from_civil: serial day number for a YYYYMMDD date
/// (proleptic Gregorian; only differences are used, so the epoch is arbitrary).
inline int64_t daysFromCivilDate(uint32_t yyyymmdd) {
    const int64_t y = yyyymmdd / 10000;
    const unsigned m = (yyyymmdd / 100) % 100;
    const unsigned d = yyyymmdd % 100;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe);
}
} // namespace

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
    _recoveryQuietSec = cv.recoveryQuietSec;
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
    // T2.5 (remediation): these root-level keys are only the LEGACY fallback
    // baseline. The nested `pricer:` subtree is the single authority —
    // setupPricer overrides the baselines from the canonical loader result and
    // warns deprecated when root keys were explicitly set.
    _rootHotBaselineExplicit =
        cfg->has("wgt_vegaflow") || cfg->has("wgt_frontfut_skew") ||
        cfg->has("wgt_deltaflow") || cfg->has("wgt_atmsig") ||
        cfg->has("wgt_rollema") || cfg->has("sticky_base") ||
        cfg->has("improve_retreat_ratio");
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

    // Step 4 (2026-12-11): OQM config parsing delegated to component loader.
    WTSVariant* omCfg = cfg->get("orderManager");
    wt_option::ParseDiagnostics oqmDiag;
    wt_option::OptionQuoteManager::Config optionOqmCfg, futureOqmCfg;
    // The whole section may be missing in a non-strict run. Always enter the
    // unified parser so the safe no-key default (buy_sell) wins over the
    // legacy Config struct defaults.
    if (omCfg) {
        if (const auto* ks = wt_option::schema::forSection("orderManager"))
            wt_option::checkUnknownKeys(omCfg, "orderManager", *ks, oqmDiag);
    }
    optionOqmCfg = wt_option::parseOqmConfig(omCfg ? omCfg->get("option") : nullptr,
                                             false, oqmDiag);
    futureOqmCfg = wt_option::parseOqmConfig(omCfg ? omCfg->get("future") : nullptr,
                                             true, oqmDiag);
    _optionOqmCfg = optionOqmCfg;
    _futureOqmCfg = futureOqmCfg;
    // P4.2 (参数真源收敛): RFQ 窗口与总开关单源在 orderManager.option，同步到 future 侧 Config 并复核 minHold<window
    _futureOqmCfg.applyRfqSharedPolicy(_optionOqmCfg.rfq_response_window_ms, _optionOqmCfg.enable_rfq_response);
    // 2026-12-10: dump the EFFECTIVE OQM send config — the YAML dup-key
    // override incident (12-10) showed the on-disk config and the loaded
    // config can silently diverge; this line makes the divergence visible
    // in every startup log.
    WTSLogger::log_by_cat("om_recovery", LL_INFO,
        "Effective OQM cfg — option: quoting_mode={} valid={} max_side={} max_pos={} | "
        "future: quoting_mode={} valid={} max_side={} max_pos={}",
        _optionOqmCfg.quote_style == wt_option::OptionQuoteManager::Config::QS_PAIRED ? "quote" : "buy_sell",
        _optionOqmCfg.quoting_config_valid,
        _optionOqmCfg.max_side_orders, _optionOqmCfg.max_position,
        _futureOqmCfg.quote_style == wt_option::OptionQuoteManager::Config::QS_PAIRED ? "quote" : "buy_sell",
        _futureOqmCfg.quoting_config_valid,
        _futureOqmCfg.max_side_orders, _futureOqmCfg.max_position);
    WTSLogger::log_by_cat("om_recovery", LL_INFO,
        "ConfigDiagnostics summary (OQM): unknown={} deprecated={}",
        oqmDiag.unknownKeys, oqmDiag.deprecatedKeys);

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
    // Step 2: pricer type resolved by ComponentCatalog in setupPricer.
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
        // D2 (2026-12-07): futures-leg PnL mark sanity guard — skip marks
        // whose mid deviates from the contract's option-implied forward by
        // more than maxDev (stray illiquid quotes must not reach the
        // PnlLimit panic gate).  Default off; production enables it.
        _pnlMarkGuardEnable = riskCfg->has("pnlMarkGuardEnable") ? riskCfg->getBoolean("pnlMarkGuardEnable") : false;
        _pnlMarkGuardMaxDev = riskCfg->has("pnlMarkGuardMaxDev") ? riskCfg->getDouble("pnlMarkGuardMaxDev") : 0.02;
        if (_pnlMarkGuardEnable)
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "PnL mark guard enabled: maxDev={:.1f}%", _pnlMarkGuardMaxDev * 100.0);
        // B3: short option limits (0 = disabled)
        _riskLimitsEx.maxShortCallPerSymbol = riskCfg->has("maxShortCallPerSymbol") ? riskCfg->getInt32("maxShortCallPerSymbol") : 0;
        _riskLimitsEx.maxShortPutPerSymbol = riskCfg->has("maxShortPutPerSymbol") ? riskCfg->getInt32("maxShortPutPerSymbol") : 0;
        // B5/B6 (2026-12-07 fallback audit): the limits above silently default
        // when riskLimits is missing — state the EFFECTIVE values once at
        // startup so a default-running deployment is visible in the log.
        WTSLogger::log_by_cat("om_recovery", LL_INFO,
            "Risk limits effective: maxDelta={} maxGamma={} maxVega={} maxLossPerDay={} | markGuard={} (maxDev={:.1f}%) | preTradeFilters={} marginCheck={} fillPriceChecker={}",
            _riskLimitsEx.maxDelta, _riskLimitsEx.maxGamma, _riskLimitsEx.maxVega,
            _riskLimitsEx.maxLossPerDay,
            _pnlMarkGuardEnable ? "on" : "OFF", _pnlMarkGuardMaxDev * 100.0,
            _optionFilterCfg.enabled ? "on" : "off",
            _marginCfg.enabled ? "on" : "off",
            _panicCheckerEnable ? "on" : "off");
    }

    // §1.3/§2.5: unified risk-source registry (限位行动语义 = 告警-only,
    // 用户拍板 2026-12-05).  Sources read existing state; limit breaches
    // alert via log + UI push, trading action stays with the existing gates
    // (margin latch / quote-tier disposal) — the registry never panics.
    {
        _riskLimitsSource = std::make_shared<wt_option::StateFedRiskSource>("risk_limits_ex");
        _riskGuardSource  = std::make_shared<wt_option::StateFedRiskSource>("position_guards");
        _riskSources.add(_riskLimitsSource);
        _riskSources.add(_riskGuardSource);
        _riskSources.add(std::make_shared<wt_option::PanicLatchRiskSource>(
            [this]() -> const wt_option::TradingState* { return &_tstate; }));
        if (riskCfg && riskCfg->has("realert_sec"))
            _riskSources.setRealertSec(riskCfg->getDouble("realert_sec"));   // default 300s
        _riskSources.setAlertFn([this](uint8_t level, const std::string& msg) {
            WTSLogger::log_by_cat("om_risk",
                level >= 2 ? LL_ERROR : LL_WARN, "{}", msg);
            pushUiAlert(level, msg);
        });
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
            // §1.2 follow-up: pluggable hedge-execution algorithm selection.
            // delta_threshold (default) | twap | min_impact | expiry_flatten.
            if (dh->has("execute_unit")) {
                const std::string unitType = dh->getString("execute_unit");
                wt_option::HedgeExecuteUnitPtr unit;
                if (unitType == "twap") {
                    auto u = std::make_shared<wt_option::TwapHedgeExecuteUnit>();
                    if (dh->has("twap_slice_fraction"))
                        u->setSliceFraction(dh->getDouble("twap_slice_fraction"));
                    unit = u;
                } else if (unitType == "min_impact") {
                    const double wide = dh->has("min_impact_wide_spread_bps")
                        ? dh->getDouble("min_impact_wide_spread_bps") : 5.0;
                    const double maxS = dh->has("min_impact_max_spread_bps")
                        ? dh->getDouble("min_impact_max_spread_bps") : 15.0;
                    const double factor = dh->has("min_impact_slice_factor")
                        ? dh->getDouble("min_impact_slice_factor") : 0.5;
                    unit = std::make_shared<wt_option::MinImpactHedgeExecuteUnit>(wide, maxS, factor);
                } else if (unitType == "expiry_flatten") {
                    const double window = dh->has("flatten_window_sec")
                        ? dh->getDouble("flatten_window_sec") : 300.0;
                    unit = std::make_shared<wt_option::ExpiryFlattenHedgeExecuteUnit>(window);
                } else {
                    unit = wt_option::createHedgeExecuteUnit(unitType);
                }
                if (unit) {
                    _hedgeCoord.setExecuteUnit(unit);
                    WTSLogger::log_by_cat("om_recovery", LL_INFO,
                        "delta_hedge execute_unit={}", unit->getName());
                } else {
                    WTSLogger::log_by_cat("om_recovery", LL_WARN,
                        "delta_hedge.execute_unit '{}' unknown — keeping default {}",
                        unitType, _hedgeCoord.executeUnit()->getName());
                }
            }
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
    // T1.1 (remediation 2026-12-11): structured ValidationResult; summary is
    // printed to stderr (independent of WTSLogger — whose default LL_NONE
    // level silently swallows all validator warnings, confirmed in Phase 0);
    // `config_strict: true` turns any ERROR into an init failure.
    {
        _lastCfgValidation = wt_option::ConfigValidator::validateStructure(cfg);
        _lastCfgValidation.merge(wt_option::ConfigValidator::validate(cfg));
        _lastCfgValidation.merge(wt_option::ConfigValidator::validateSignals(cfg));
        _lastCfgValidation.merge(wt_option::ConfigValidator::validateScanners(cfg));

        fprintf(stderr, "[CONFIG-VALIDATION] %s\n",
            _lastCfgValidation.summaryLine().c_str());
        for (const auto& is : _lastCfgValidation.issues) {
            fprintf(stderr, "[CONFIG-VALIDATION] %s %s: %s\n",
                is.severity == wt_option::ValidationIssue::ERROR ? "ERROR" : "WARN",
                is.code.c_str(), is.message.c_str());
        }
        WTSLogger::log_by_cat("om_cmd", _lastCfgValidation.errorCount > 0 ? LL_ERROR : LL_INFO,
            "ConfigDiagnostics summary (schema walk): {}",
            _lastCfgValidation.summaryLine());

        const bool strict = cfg->has("config_strict") && cfg->getBoolean("config_strict");
        if (strict && !_lastCfgValidation.ok()) {
            WTSLogger::log_by_cat("om_cmd", LL_ERROR,
                "config_strict=true: {} validation errors — startup ABORTED",
                _lastCfgValidation.errorCount);
            fprintf(stderr, "[CONFIG-VALIDATION] strict mode: init ABORTED (%d errors)\n",
                _lastCfgValidation.errorCount);
            return false;
        }
    }
    return true;
}

// ============================================================================
// B1/B2 (2026-11-25): expiry table for expired-subscription / hot-key pruning.
// common/contracts.json is the framework's own basefiles source — same data.
// ============================================================================
void HftOptionStrategy::loadOptionExpireDates()
{
    std::ifstream in("./common/contracts.json");
    // A6 (2026-12-07 fallback audit): a missing/corrupt contracts.json used
    // to silently disable expired-option filtering, isExpiredExpiryMonth and
    // hot-param pruning — the D1 family (silent no-ops incubate).  Make the
    // degradation observable.
    if (!in.is_open()) {
        WTSLogger::log_by_cat("om_recovery", LL_WARN,
            "common/contracts.json NOT FOUND — expired-option filtering, expiry table & hot-param pruning DISABLED (silent no-op eliminated)");
        return;
    }
    std::stringstream ss; ss << in.rdbuf();
    rapidjson::Document d;
    if (d.Parse(ss.str().c_str()).HasParseError()) {
        WTSLogger::log_by_cat("om_recovery", LL_WARN,
            "common/contracts.json exists but failed to parse — expired-option filtering, expiry table & hot-param pruning DISABLED");
        return;
    }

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
// deriveUnconfiguredExpiryConfigs (2026-12-07): seed disabled expiry configs
// for discovered option months absent from expiries[]
//
// Pure function (testable): scans option std-codes for contract months,
// derives the month's own futures contract, and seeds a DEFAULT DISABLED
// ExpiryConfig so the standard per-expiry wiring (own-underlying
// registration, hedge override, hedge subscription, OptionRisk registration)
// applies instead of the OptionGrid lazy-create fallback (global underlying
// as underlying+hedge).  Explicit config entries always win.  enable=false:
// discovery defaults must never turn quoting on — hot-enable (EXPIRYENABLE)
// and explicit config remain the only paths to quoting.
// ============================================================================
void HftOptionStrategy::deriveUnconfiguredExpiryConfigs(
    std::map<uint32_t, ExpiryConfig>& configs,
    const std::vector<std::string>& optionCodes,
    const std::string& exchange, const std::string& futuresProduct)
{
    if (exchange.empty() || futuresProduct.empty()) return;
    std::map<uint32_t, std::string> months;   // expiry → YYMM tag e.g. "2705"
    std::vector<std::string> unparseable;
    for (const auto& code : optionCodes) {
        // SHFE.cu2705.C.78000 → middle token "cu2705" → digits "2705"
        const auto pos1 = code.find('.');
        if (pos1 == std::string::npos) continue;
        const auto pos2 = code.find('.', pos1 + 1);
        if (pos2 == std::string::npos) continue;
        const auto pos3 = code.find('.', pos2 + 1);
        if (pos3 == std::string::npos) continue;
        const std::string mid = code.substr(pos1 + 1, pos2 - pos1 - 1);
        size_t d = 0;
        while (d < mid.size() && !std::isdigit(static_cast<unsigned char>(mid[d]))) ++d;
        bool allDigits = d < mid.size();
        for (size_t i = d; i < mid.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(mid[i]))) { allDigits = false; break; }
        }
        if (!allDigits || mid.size() - d != 4) {
            unparseable.push_back(code);   // design rule: no expiry for it
            continue;
        }
        const std::string mm = mid.substr(d);
        // Option-code month tag is YYMM ("2705" = 2027-05); expiry config
        // keys are YYYYMM (202705) — match the expiries[] keying.
        const uint32_t exp = 200000u + static_cast<uint32_t>(std::stoul(mm));
        if (configs.count(exp) == 0)
            months[exp] = mm;
    }
    for (const auto& [exp, mm] : months) {
        const std::string ownFut = fmt::format("{}.{}.{}", exchange, futuresProduct, mm);
        ExpiryConfig ec;                       // defaults
        ec.enable = false;                     // never auto-enable quoting
        ec.underlyingCode = ownFut;
        ec.hedgeCode = ownFut;
        configs[exp] = ec;
        WTSLogger::log_by_cat("om_recovery", LL_INFO,
            "Unconfigured option month {} — derived own futures hedge/underlying {} (enable=false)",
            exp, ownFut);
    }
    if (!unparseable.empty()) {
        std::string lst;
        for (const auto& c : unparseable) { lst += " "; lst += c; }
        WTSLogger::log_by_cat("om_recovery", LL_WARN,
            "{} option codes with unparseable contract month — NO expiry created for them (per design: no global-underlying fallback):{}",
            unparseable.size(), lst);
    }
}

// ============================================================================
// normalizeExpiryConfigs (2026-12-07 design rule, per-user):
//   1. hedgeCode empty → default to underlyingCode (the month's own future).
//   2. underlyingCode empty → CONFIG ERROR: returned to the caller, which
//      aborts startup (fail-fast).  The old silent fallback to the global
//      underlying fed the front future's stray price into far-month forward
//      pools (2702/03/04: fwd +3.5k vs market parity, theo shifted on every
//      strike).  Pure — unit tested.
// ============================================================================
std::vector<uint32_t> HftOptionStrategy::normalizeExpiryConfigs(
    std::map<uint32_t, ExpiryConfig>& configs)
{
    std::vector<uint32_t> missing;
    for (auto& [exp, ec] : configs) {
        if (ec.underlyingCode.empty()) {
            missing.push_back(exp);
            continue;
        }
        if (ec.hedgeCode.empty())
            ec.hedgeCode = ec.underlyingCode;
    }
    return missing;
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
    // §1.2 follow-up: market-state feeds for context-aware execute units
    // (min_impact / expiry_flatten).  Spread = hedge instrument relative
    // spread in bps (<0 unknown); expiry = seconds to the front option
    // month's expiry on the strategy's continuous timeline (<0 unknown).
    _hedgeCoord.setSpreadFn([this](const std::string& code) -> double {
        auto utd = _otg ? _otg->getUnderlyingTradingData(code) : nullptr;
        if (!utd) return -1.0;
        const double bid = utd->getBid(), ask = utd->getAsk();
        if (!(bid > 0 && ask > 0 && ask >= bid)) return -1.0;
        const double mid = (bid + ask) * 0.5;
        return mid > 0 ? (ask - bid) / mid * 1e4 : -1.0;
    });
    _hedgeCoord.setExpiryFn([this]() -> double {
        if (!_grid || !_ctx || _curSessionDate == 0) return -1.0;
        auto fed = _grid->getFrontMonthExpiryData();
        if (!fed) return -1.0;
        const uint32_t frontMonth = fed->getExpiry();   // YYYYMM
        // Find the exact expiry date (YYYYMMDD) of any front-month option.
        uint32_t expDate = 0;
        for (const auto& od : _grid->getAllOptions()) {
            if (!od || od->getExpiry() != frontMonth) continue;
            std::string raw = od->getCode();
            const auto dot = raw.find('.');
            if (dot != std::string::npos) raw = raw.substr(dot + 1);
            auto it = _optExpireDates.find(raw);
            if (it != _optExpireDates.end() && it->second > 0) { expDate = it->second; break; }
        }
        if (expDate == 0) return -1.0;
        const int64_t dayDiff = daysFromCivilDate(expDate) - daysFromCivilDate(_curSessionDate);
        if (dayDiff < 0) return 0.0;   // expiry trading day already passed
        // Seconds from now to the expiry-day 15:00 close on the continuous
        // timeline (sec-of-day >= 20:00 is the night session belonging to the
        // CURRENT trading date, so the close is next-calendar-day 15:00).
        const double nowCont = _timeService.nowSeconds(_ctx);
        double secOfDay = std::fmod(nowCont, 86400.0);
        if (secOfDay < 0) secOfDay += 86400.0;
        double secToClose;
        if (secOfDay >= 20.0 * 3600.0)
            secToClose = (86400.0 - secOfDay) + 15.0 * 3600.0;
        else if (secOfDay >= 15.0 * 3600.0)
            secToClose = 0.0;
        else
            secToClose = 15.0 * 3600.0 - secOfDay;
        const double total = dayDiff * 86400.0 + secToClose;
        return total > 0 ? total : 0.0;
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
                    wirePositionGuardAlert(stdCode, _positionGuards[stdCode]);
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
            wirePositionGuardAlert(_underlyingCode, _positionGuards[_underlyingCode]);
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
    // §2.7: direction-predictor calibration evaluator (separate instance).
    _dirPredEvaluator.setGetTimeFn([this]() { return _ctx ? _timeService.nowSeconds(_ctx) : 0.0; });
    _signalHost.setPredictionEvaluator(&_dirPredEvaluator);
    registerCommands();

    // 12-07 (202705-underlying-audit): option months missing from expiries[]
    // used to lazily fall back to the GLOBAL underlying (cu2612) as
    // underlying+hedge (OptionGrid lazy-create fallback) — every far month's
    // synthetic forward anchored to the front future (whose tick is
    // month-mismatched and never routed there since P0-②, so the forward
    // sat stale), and the front-month short was registered as the hedge
    // position of each far expiry (undDelta=-95 shown for 202705-202710).
    // SHFE is one-futures-one-expiry: derive each discovered month's own
    // futures contract and seed a default DISABLED expiry config so the
    // standard wiring paths (own-underlying registration, hedge override,
    // hedge subscription, OptionRisk registration) apply uniformly.
    // Explicit expiries[] entries always win.
    deriveUnconfiguredExpiryConfigs(_expiryConfigs, _optionCodes,
                                    _exchange, _futuresProduct);

    // 12-07 design rule (per-user): every expiry must carry an explicit
    // pricing underlying — a missing one is a config error and aborts
    // startup (fail-fast).  hedgeCode defaults to underlyingCode here.
    {
        const auto missing = normalizeExpiryConfigs(_expiryConfigs);
        if (!missing.empty()) {
            std::string lst;
            for (auto exp : missing) lst += fmt::format(" {}", exp);
            WTSLogger::log_by_cat("om_recovery", LL_ERROR,
                "CONFIG ERROR: expiry/expiries missing underlyingCode:{} —"
                " explicit per-expiry pricing underlying required; refusing to"
                " start (the silent global-underlying fallback fed the front"
                " future's stray price into far-month forwards, 2026-12-07)",
                lst);
            throw std::runtime_error(fmt::format(
                "HftOptionStrategy: expiries missing underlyingCode:{}", lst));
        }
    }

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

    setupAsyncCallbacks();

    // Backtest-only deterministic AEP mode (signal-coupling-review §8.2.7):
    // `aepInline: true` drains events synchronously on the producer thread so
    // a replay is reproducible.  2026-12-13 HARD GUARD: refuse inline mode on
    // any non-HftMocker context — in live trading it would execute pricing and
    // order placement synchronously on the framework MD/trader callback threads.
    if (cfgPtr_ && cfgPtr_->has("aepInline") && cfgPtr_->getBoolean("aepInline")) {
        if (wt_option::OptionAsyncEventProcessor::isBacktestContext(_ctx)) {
            _async->setInlineMode(true);
        } else {
            WTSLogger::log_by_cat("om_recovery", LL_ERROR,
                "aepInline=true REJECTED: non-backtest context ({}) — async worker required",
                _ctx ? typeid(*_ctx).name() : "null");
        }
    }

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
        std::string ulCode = !ec.underlyingCode.empty() ? ec.underlyingCode
            : (!ec.hedgeCode.empty() ? ec.hedgeCode : _underlyingCode);
        // 12-07: hedgeCode (the month's own future) preferred over the global
        // underlying as pricing anchor — same audit as the wiring block below.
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
            if (!_positionGuards.count(hedgeCode)) {
                _positionGuards[hedgeCode] = std::make_shared<wt_option::PositionGuard>(_positionGuardCfg);
                wirePositionGuardAlert(hedgeCode, _positionGuards[hedgeCode]);
            }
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
        id(), (bool)_grid, (bool)_pricerBundle.compute, (bool)_ctg);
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
    // 12-07 design rule (per-user): future-type products must never lazily
    // create an expiry without a registered own-month underlying — the
    // global-underlying fallback is reserved for index-type products (one
    // underlying feeds all months).  An unregistered month's options are
    // rejected: no expiry, no OTD, no marks.
    _grid->setRejectUnregisteredExpiries(_underlyingType != "index");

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
    // A6 (2026-12-07): a missing/stale holidays table silently skews EVERY
    // expiry's trading-day maturity (vol T) — the 2026-12-07 audit found the
    // production table stale at 2022-10.  Make both failure modes visible.
    {
        const uint32_t curDate = TimeUtils::getCurDate();
        if (holidays.empty()) {
            WTSLogger::log_by_cat("om_recovery", LL_WARN,
                "Holiday table EMPTY (missing/corrupt common/holidays.json) — trading-day maturity counts weekends-only");
        } else if (*holidays.rbegin() < (curDate / 10000) * 10000 + 101) {
            WTSLogger::log_by_cat("om_recovery", LL_WARN,
                "Holiday table STALE: latest entry {} is before the current year — bdays/maturity across upcoming holidays will be miscounted",
                *holidays.rbegin());
        } else {
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "Holiday table loaded: {} entries, latest {}",
                holidays.size(), *holidays.rbegin());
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

    std::vector<uint32_t> exps;
    for (const auto& [exp, ec] : _expiryConfigs)
        if (ec.enable) exps.push_back(exp);
    std::sort(exps.begin(), exps.end());

    if (useCffex || useDceTiered) {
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
        return;
    }

    // P3 (framework-alignment-upgrade-plan-20261204): cross-exchange
    // generalization — build a data-driven ListedStrikeFinder per expiry from
    // the DISCOVERED contracts (ground truth, no per-exchange rules).  Only
    // wired when >=2 strikes parsed for that expiry; otherwise the expiry
    // keeps the legacy no-finder behaviour.
    std::map<uint32_t, std::vector<double>> strikesByExp;
    for (const auto& stdCode : _optionCodes) {
        std::string raw = stdCode;
        const auto dot = raw.find('.');
        if (dot != std::string::npos) raw = raw.substr(dot + 1);
        uint32_t yymm = 0; double strike = 0.0;
        if (!wt_option::ListedStrikeFinder::parseRawOptionCode(raw, yymm, strike))
            continue;   // CZCE 3-digit months etc. — unsupported, skip
        strikesByExp[200000 + yymm].push_back(strike);
    }
    for (uint32_t exp : exps) {
        auto it = strikesByExp.find(exp);
        if (it == strikesByExp.end()) continue;
        auto finder = std::make_shared<wt_option::ListedStrikeFinder>(it->second);
        if (finder->empty()) continue;
        _grid->setStrikeFinder(exp, finder);
        WTSLogger::log_by_cat("om_fit", LL_INFO,
            "ListedStrikeFinder wired: exp={} strikes={}", exp, finder->size());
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
            [this](uint32_t localid) -> bool {
                return executeCancelQuote(localid);
            },
            [this](const std::string& code) {
                return executeCancelSweep(code);
            },
            [this](const std::string& code, bool isBuy, double price,
                   uint32_t qty, const std::vector<uint32_t>& ids) {
                // T3.5 (remediation): pass the FULL id vector — preserves
                // registerIssuedOrderIds' splitUnknown overfill semantics
                // (ids.size() > 1) and single-call idempotent registration.
                registerIssuedOrderIds(code, ids, price, qty, isBuy);
            }
        });
    // 2026-12-17: quoting_mode is the single routing authority. The contract
    // category only selects which configuration block applies; it is never a
    // venue-capability probe. Option and future market making are symmetric.
    _orderGateway->setStyleResolver([this](const std::string& code) {
        const bool isOpt = CodeHelper::isStdChnFutOptCode(code.c_str());
        const auto& cfg = isOpt ? _optionOqmCfg : _futureOqmCfg;
        return cfg.quote_style == wt_option::OptionQuoteManager::Config::QS_PAIRED
            ? wt_option::OrderGateway::SendStyle::Paired
            : wt_option::OrderGateway::SendStyle::BuySell;
    });
    // P1-6 (2026-12-20): physical submit requests are counted where the
    // routing decision is actually taken (native quote = 1 request for two
    // legs; BuySell split = 1 per leg).  Cancels are counted by the OQM, which
    // owns the contract attribution for a localid.
    _orderGateway->setSubmitReporter([this](const std::string& code, uint32_t requests) {
        for (uint32_t i = 0; i < requests; ++i)
            _quoteStats.onPhysicalRequest(code);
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

    // S0-9 (2026-12-13): deterministic local gates that return id==0 without
    // touching the wire — OQM must not arm its 400ms send-fail retry for these.
    _otg->setSendBlockedFn([this](const std::string& code,
                                  wt_option::OptionQuoteManager::SendKind kind) -> bool {
        if (!_ctx || !_tstate.channelReady || _channelDown.load(std::memory_order_acquire))
            return true;
        auto& backoff = kind == wt_option::OptionQuoteManager::SendKind::Quote
            ? _quoteSendBackoff : _forbiddenBackoff;
        auto it = backoff.find(code);
        return it != backoff.end()
            && _timeService.nowSeconds(_ctx) < it->second;
    });

    // B5: FIFO PnL matching mode for newly created trackers
    _otg->setFifoPnlMode(_fifoPnlMode);

    // Inject SessionInfo for QuoteStatistics (session-based time tracking)
    if (_sessionInfo)
        _quoteStats.setSessionInfo(_sessionInfo);
    // P1 batch-3.3 — DELIBERATELY UNCONDITIONAL.  The original indentation put
    // this one level too deep, so it read as if the `if` guarded it while the
    // compiler executed it either way (-Wmisleading-indentation).  The persist
    // dir must be set even when no SessionInfo is available.
    _quoteStats.setPersistDir("generated");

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

    // Phase B (2026-12-10): pricer object-graph assembly delegated to the
    // StrategyComposer + per-instance ComponentCatalog ({type, ...} subtree
    // supported; legacy pricerType / top-level gammascalp: warn deprecated).
    wt_option::ParseDiagnostics _cfgDiag;
    WTSVariant* pCfg = cfgPtr_->get("pricer");
    if (!pCfg) pCfg = cfgPtr_;  // backward compat
    const bool useParallelRoot = cfgPtr_->has("use_parallel")
        ? cfgPtr_->getBoolean("use_parallel") : false;

    bool hasAlphaSignalsSection = false;
    if (WTSVariant* sc = cfgPtr_->get("signals")) {
        if (WTSVariant* arr = sc->get("alpha"))
            hasAlphaSignalsSection = arr->isArray() && arr->size() > 0;
    }

    if (!_componentCatalog)
        _componentCatalog = wt_option::ComponentCatalog::createDefault();
    // T2.1 (remediation): enabled expiries for the composer's gamma
    // setExpiryConfig delivery (Step-2 regression fix).
    std::vector<uint32_t> gammaEnabledExpiries;
    for (const auto& [exp, ec] : _expiryConfigs)
        if (ec.enable) gammaEnabledExpiries.push_back(exp);
    auto built = wt_option::StrategyComposer::buildPricer(
        _componentCatalog, _grid.get(), _risk, cfgPtr_, pCfg, useParallelRoot,
        _configLoad.values, hasAlphaSignalsSection, cfgPtr_->get("gammascalp"), _cfgDiag,
        [this](const std::string& code, bool isBuy, double price, int32_t qty) -> std::vector<uint32_t> {
            return executeOrderIds(code, isBuy, price, static_cast<uint32_t>(qty),
                                   wt_option::OrderTag::Hedge);
        },
        [this]() -> double { return _timeService.nowSeconds(_ctx); },
        gammaEnabledExpiries);

    _pricerType = built.pricerType;
    _volFitMode = built.volFitMode;
    _blackPricer = built.blackPricer;
    _optionPricer2Cfg = built.optionPricer2Config;
    _pricerBundle = built.bundle;
    _pricerOrderTerminalFn = built.onOrderTerminal;
    _asyncVolFitter.configure(built.optionPricer2Config);

    if (_pricerType == "gammascalp") {
        WTSLogger::log_by_cat("om_fit", LL_INFO,
            "HftOptionStrategy: gammascalp pricer created (expiry config delivered to {} enabled expiries)",
            gammaEnabledExpiries.size());
    } else {
        const auto& copCfg = built.copRes.copCfg;
        _intensityEnable = built.copRes.intensityEnable;
        _garchWeight = built.copRes.garchWeight;
        if (_garchWeight > 0) {
            wt_option::GarchLiteEstimator::Config gc;
            gc.sampleSec = 60.0;
            _garchEstimator.configure(gc);
        }
        _riskShiftDistortDelta = copCfg.risk_shift_distort_delta;
        _riskShiftMaxDelta     = copCfg.risk_shift_max_delta;
        _riskShiftDistortVega  = copCfg.risk_shift_distort_vega;
        _riskShiftMaxVega      = copCfg.risk_shift_max_vega;
        _riskShrinkStart       = copCfg.risk_shrink_start;
        _riskShiftDistortVegaVol = copCfg.risk_shift_distort_vega_vol;
        _riskShiftMaxVegaVol     = copCfg.risk_shift_max_vega_vol;

        // T2.5 (remediation): the nested pricer subtree is the ONLY
        // authoritative hot-param baseline. sync_param (later in init flow)
        // seeds from these overridden values, so PARAMRESET returns to the
        // canonical config rather than a root legacy default.
        const bool nestedPricer = (pCfg != nullptr && pCfg != cfgPtr_);
        if (nestedPricer && _rootHotBaselineExplicit)
            WTSLogger::log_by_cat("om_fit", LL_WARN,
                "T2.5: root-level wgt_*/sticky_base/improve_retreat_ratio are deprecated — "
                "nested pricer subtree is the authoritative hot-param baseline");
        auto overrideBaseline = [&](double& dst, double fromLoader, const char* key) {
            if (dst != fromLoader) {
                WTSLogger::log_by_cat("om_fit", LL_INFO,
                    "T2.5: hot-param baseline '{}' root={} -> pricer-subtree={} (pricer config wins)",
                    key, dst, fromLoader);
                dst = fromLoader;
            }
        };
        overrideBaseline(_wgt_vegaflow,      copCfg.wgt_vegaflow,      "wgt_vegaflow");
        overrideBaseline(_wgt_frontfut_skew, copCfg.wgt_frontfut_skew, "wgt_frontfut_skew");
        overrideBaseline(_wgt_deltaflow,     copCfg.wgt_deltaflow,     "wgt_deltaflow");
        overrideBaseline(_wgt_atmsig,        copCfg.wgt_atmsig,        "wgt_atmsig");
        overrideBaseline(_wgt_rollema,       copCfg.wgt_rollema,       "wgt_rollema");
        overrideBaseline(_sticky_base,       copCfg.sticky_base,       "sticky_base");
        overrideBaseline(_improve_retreat,   copCfg.improve_retreat_ratio, "improve_retreat_ratio");

        for (const auto& [exp, ec] : _expiryConfigs) {
            pushExpiryHotAware(exp, ec.enable);
            if (ec.volcurve_weight >= 0.0 && _pricerBundle.paramsSink)
                _pricerBundle.paramsSink->setGvvWeightPerExpiry(exp, ec.volcurve_weight);
        }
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
        // 12-07 (202702-fwd-audit): a configured hedgeCode IS the month's own
        // future (SHFE one-futures-one-expiry) — use it as the pricing
        // underlying before falling back to the GLOBAL one.  Months with
        // hedgeCode but empty underlyingCode (202702/03/04) previously fed
        // the global cu2612 (SimNow stray ~100k) into their forward pool as
        // the futures-leg contributor: 2702 fwd 95.3k vs market-parity
        // ~91.7k — theos shifted +3.5k across ALL strikes (C over, P under).
        if (!ec.underlyingCode.empty()) {
            _grid->setExpiryOwnUnderlying(exp, ec.underlyingCode);
        } else if (!ec.hedgeCode.empty()) {
            _grid->setExpiryOwnUnderlying(exp, ec.hedgeCode);
        } else if (!_underlyingCode.empty()) {
            _grid->setExpiryUnderlying(exp, _underlyingCode);
        }
        // P0-4: register forward-calculation config; ExpiryData is created
        // lazily on the first tick, so direct application at on_init time
        // used to be silently dropped.  The grid applies it on creation.
        // P1 (2026-11-18): min_strikes_for_synthetic < 0 links the synthetic-
        // forward gate to the vol-fit good-points gate (table passed along),
        // so both quality thresholds share one parameter.
        static const std::map<int32_t, double> kEmptyThresh;
        _grid->setExpiryForwardConfig(exp, ec.include_future,
                                      ec.min_strikes_for_synthetic,
                                      _optionPricer2Cfg.vol_fitting_good_points_thresh);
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

    _grid->setOptionPricer(_pricerBundle.compute);
    // Only CompositeOptionPricer needs grid events (onAddOption/onComputeValuesCompleted)
    if (_pricerBundle.mmDriver) {
        _grid->addListener(_pricerBundle.mmDriver.get());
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
            // 2026-12-10 (channel gate): session resume must NOT wash away a
            // live channel_lost.  Observed live: SHFE mini-break ended 10:30
            // while the SimNow front was still down (8193) — the resume
            // callback promoted SessionStopped to Normal (channelReady was
            // NOT in the guard set) AND called enableAll() with the trading
            // channel down, activating every OQM against a dead channel.
            // With the channel not ready: defer — stay where the arbiter put
            // us, skip enableAll, log.  _sessionStopped is already false
            // (B4, level-triggered, no re-fire); when the channel recovers
            // the recovery pipeline (channel_ready → sweep → activate →
            // Normal) takes over and runs enableAll itself, so no semantic
            // gap — resume is only an early trigger, not the enabler.
            if (!_tstate.channelReady) {
                WTSLogger::log_by_cat("om_recovery", LL_WARN,
                    "Session resume deferred — trading channel not ready (channel_lost persists)");
                return;
            }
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
                _otg->resumeActive();   // 2026-12-10 (P0): never wipe manual QM_OFF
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

        // 2026-12-09 (ghost futures quotes): re-apply the send wiring to every
        // already-created OQM with the FINAL gateway/config/orderIssuedFn set.
        // Futures UTD OQMs created during expiry configuration could predate
        // this point with sendSingle unwired → sendSingle fell back to the
        // PAIRED quote-API path (ReqQuoteInsert) → every futures quote
        // rejected 报单字段有误(15) + immortal ghost orders.
        _otg->rewireOqmSenders();

        // P4.1 (F6): 通过 OTG 统一钩子注入 RFQ 回调——覆盖现有、后续新建及 rewire 的全部 OQM
        _otg->setRfqHooks(
            [this](const std::string& code, double bidP, uint32_t bidQ,
                   double askP, uint32_t askQ, const std::string& rfqId) -> std::pair<uint32_t, uint32_t> {
                if (!_ctx || !_tstate.channelReady || _channelDown.load(std::memory_order_acquire))
                    return {0, 0};
                return _ctx->stra_quote_rfq(code.c_str(), bidP, bidQ, askP, askQ, rfqId.c_str());
            },
            [this](const std::string& key, wt_option::RfqState st,
                   uint32_t bidId, uint32_t askId, const char* reason) {
                onOqmRfqState(key, st, bidId, askId, reason);
            },
            [this]() { return _tstate.channelReady && !_channelDown.load(std::memory_order_acquire); },
            [this]() {
                const double nowSec = _ctx ? _timeService.nowSeconds(_ctx) : 0.0;
                return consumeRfqRateBudget(nowSec, _optionOqmCfg.rfq_max_responses_per_sec);
            });
        // P4.2: 共享窗口与总开关对现有及后续新建 OQM 统一注入（单源真源 orderManager.option）
        _otg->setRfqSharedPolicy(_optionOqmCfg.rfq_response_window_ms, _optionOqmCfg.enable_rfq_response);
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
                if (od && od->values(0).isPriced() && _pricerBundle.mmDriver) {
                    // Context for the flow signals' reference-vega
                    // normalisation (alpha-dimension-design-revision-
                    // 20261204.md §3.2).  Light on purpose: grid + prices.
                    wt_option::SignalContext sigCtx;
                    sigCtx.time = _ctx ? _timeService.nowSeconds(_ctx) : 0.0;
                    sigCtx.grid = _grid.get();
                    if (_grid) sigCtx.underlyingPrice = _grid->getUnderlyingPrice();
                    for (auto& sig : _pricerBundle.mmDriver->getAlphaSignals()) {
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
                if (_signalHost.hasPredictor() && isUnderlying && tick.price > 0 && _ctx) {
                    const double nowSec = _timeService.nowSeconds(_ctx);
                    _signalHost.onUnderlyingTick(nowSec, tick.price);
                    _signalHost.publishForecast(nowSec, _grid.get());
                    // §2.7: resolve due direction forecasts against the realized underlying.
                    _dirPredEvaluator.onRealized(tick.price);
                }

                // Recovery gate: after channel ready/restart we stay in
                // Recovering until broker snapshots have been processed and a
                // fresh underlying tick arrives.  Only then may quoting start.
                if (_tstate.channelReady && _tstate.type == wt_option::TradingStateType::Recovering) {
                    // FIX (2026-12-09): activation quiet gate — the recovery
                    // sweep (a write request) was issued at channel_ready; hold
                    // activation until recoveryQuietSec has elapsed so the
                    // first quote inserts never race the sweep in the same
                    // exchange flow-control window (SimNow silently discards
                    // over-limit writes with NO callback — 11:26:27 incident).
                    // Pre-open starts are unaffected (no tick → this block
                    // waits for the open anyway); only mid-session restarts
                    // ever hit the race.
                    const double nowAct = _timeService.nowSeconds(_ctx);
                    const bool quietElapsed = (_recoverySweepTime == 0.0) ||
                        (nowAct - _recoverySweepTime >= _recoveryQuietSec);
                    // 2026-12-12 independent fix: when checkpoint positions were
                    // restored, do NOT sweep unconfirmed trackers until the
                    // broker position burst has settled (or 30s fail-safe).
                    const bool sweepReady = wt_option::ChannelRecoveryController::snapshotSweepReady(
                        !_pnlRestoredPos.empty(), _brokerSnapshotSeen, nowAct,
                        _recoverySweepTime, _lastPositionCbSec,
                        _recoveryQuietSec, _recoverySnapshotWaitSec);
                    if (!quietElapsed || !sweepReady) {
                        // stay in Recovering; retry on the next tick
                    } else {
                    if (!_brokerSnapshotSeen && !_pnlRestoredPos.empty()) {
                        WTSLogger::log_by_cat("om_recovery", LL_WARN,
                            "Recovery snapshot wait hit {:.0f}s timeout with {} unconfirmed "
                            "restored code(s) — sweeping before broker snapshot",
                            _recoverySnapshotWaitSec, _pnlRestoredPos.size());
                    }
                    if (_otg) _otg->resumeActive();   // 2026-12-10 (P0): never wipe manual QM_OFF
                    // FIX (2026-12-09): sweep restored codes the broker never
                    // reported during the snapshot burst — their trackers
                    // still hold the restored position with no broker-side
                    // confirmation (a code flat at the broker may never be
                    // re-reported mid-session).  Broker truth: not in the
                    // query = flat → zero the tracker so no phantom mark
                    // survives into the session.  A late snapshot would
                    // re-run the short-edge cross-check and re-correct.
                    for (const auto& [rcCode, rpos] : _pnlRestoredPos) {
                        WTSLogger::log_by_cat("om_recovery", LL_ERROR,
                            "PnL checkpoint cross-check SWEEP: {} restored={} never confirmed by broker snapshot — tracker zeroed",
                            rcCode, rpos);
                        // T5.5: zeroed tracker = checkpoint PnL not reconcilable.
                        _pnlUnreconciled.insert(rcCode);
                        if (_otg) {
                            auto utd = _otg->getUnderlyingTradingData(rcCode);
                            if (utd && utd->getPnlTracker())
                                utd->getPnlTracker()->initPosition(
                                    0, utd->getPnlTracker()->getLastFillPrice());
                            auto otd = _otg->getTradingData(rcCode);
                            if (otd && otd->getPnlTracker())
                                otd->getPnlTracker()->initPosition(
                                    0, otd->getPnlTracker()->getLastFillPrice());
                        }
                    }
                    _pnlRestoredPos.clear();
                    // Ch.19 #5 (finalized): annotate daily-loss-limit input
                    // credibility once broker truth has settled. PnlLimitSignal
                    // consumes portfolio PnL; unreconciled contracts make that
                    // input DEGRADED until manually verified / next session.
                    if (!_pnlUnreconciled.empty()) {
                        WTSLogger::log_by_cat("om_recovery", LL_WARN,
                            "Daily-loss-limit input credibility: DEGRADED — "
                            "{} unreconciled contract(s) (position mismatch/sweep: {}, "
                            "downtime fills unverified: {})",
                            _pnlUnreconciled.size(),
                            _pnlUnreconciled.size() - _pnlDowntimeSuspect.size(),
                            _pnlDowntimeSuspect.size());
                    }
                    setState(wt_option::TradingStateType::Normal,
                             "recovery_first_underlying_tick");
                    WTSLogger::log_by_cat("om_recovery", LL_INFO,
                        "Recovery complete: trading activated on first underlying tick");
                    }   // quietElapsed
                }
            }
        }
        // First tick with preClose -> initialize PnlTracker for overnight
        // positions.
        // User rule (2026-12-07, supersedes both the P1 preSettle preference
        // and the interim preSettle fallback): the PnL basis is preClose,
        // period.  A contract whose tick carries NO preClose has NO working
        // PnlTracker at all — no seed, no checkpoint restore, no marks; its
        // position contributes 0 to the portfolio PnL.  The code leaves
        // _pnlPendingInit so pnlSeedWindowOpen() closes and the risk gates
        // are not held hostage by a basis-less contract.
        if (tick.preClose > 0) {
            _preCloseCache[code] = tick.preClose;   // P1-5: seed for next session begin
            if (_pnlPendingInit.count(code)) {
                auto cpIt = _pendingCheckpointStates.find(code);
                bool applied = false;
                if (cpIt != _pendingCheckpointStates.end()) {
                    // D1 layer-2 (2026-12-07): late-created tracker — apply
                    // the stashed checkpoint (realized + true cost basis)
                    // instead of the preSettle seed.
                    //
                    // 2026-12-17 P0: restoreState() is only valid when the
                    // tracker actually exists.  On restart a futures tick can
                    // arrive before __createExpiryTradingData creates its
                    // UTD; the old code logged "restore" and erased the
                    // checkpoint anyway, losing the carried position/PnL for
                    // minutes (observed 12-17 09:18-09:34: futTrackerPos=0
                    // vs futBookNet=-17, ~78k PnL missing).  Defer instead:
                    // keep pending + checkpoint until a tracker exists.
                    if (_otg) {
                        auto utd = _otg->getUnderlyingTradingData(code);
                        if (utd) {
                            utd->getPnlTracker()->restoreState(cpIt->second);
                            applied = true;
                        }
                        auto otd = _otg->getTradingData(code);
                        if (otd) {
                            otd->getPnlTracker()->restoreState(cpIt->second);
                            applied = true;
                        }
                    }
                    if (!applied) {
                        if (!_pnlSeedDeferWarned.count(code)) {
                            _pnlSeedDeferWarned.insert(code);
                            WTSLogger::log_by_cat("om_recovery", LL_WARN,
                                "PnlTracker restore deferred for {}: tracker not created yet "
                                "(checkpoint pos={} kept pending)", code, cpIt->second.position);
                        }
                    } else {
                        const auto& cp = cpIt->second;
                        _pnlPendingInit.erase(code);
                        _pnlSeedTimedOut.erase(code);
                        _pnlSeedActiveSec.erase(code);
                        _pnlSeedDeferWarned.erase(code);
                        _pnlInited.insert(code);
                        _pnlRestoredPos[code] = cp.position;
                        if (cp.position != 0 || cp.realizedPnl != 0)
                            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                                "PnlTracker restore {} pos={} basis(checkpoint)={} realized={}",
                                code, cp.position, cp.costBasis, cp.realizedPnl);
                        // FIX (2026-12-09): one-shot — erase after applying.
                        _pendingCheckpointStates.erase(cpIt);
                    }
                } else {
                    // No checkpoint: seed from broker-SNAPSHOT position (not
                    // live book; see 12-02 note).  Also defer if the tracker
                    // has not been created yet.
                    if (_otg) {
                        auto utd = _otg->getUnderlyingTradingData(code);
                        auto otd = _otg->getTradingData(code);
                        if (utd || otd) {
                            const double pos = _snapshotPos.count(code)
                                ? static_cast<double>(_snapshotPos[code])
                                : _positionBook.net(code);
                            const double basis = tick.preClose;
                            if (utd) utd->getPnlTracker()->initPosition(pos, basis);
                            if (otd) otd->getPnlTracker()->initPosition(pos, basis);
                            applied = true;
                            if (pos != 0) {
                                WTSLogger::log_by_cat("om_recovery", LL_INFO,
                                    "PnlTracker init {} pos={} basis(preClose)={}",
                                    code, pos, tick.preClose);
                            }
                        }
                    }
                    if (!applied) {
                        if (!_pnlSeedDeferWarned.count(code)) {
                            _pnlSeedDeferWarned.insert(code);
                            WTSLogger::log_by_cat("om_recovery", LL_WARN,
                                "PnlTracker init deferred for {}: tracker not created yet "
                                "(tick preClose={} kept pending)", code, tick.preClose);
                        }
                    } else {
                        _pnlPendingInit.erase(code);
                        _pnlSeedTimedOut.erase(code);
                        _pnlSeedActiveSec.erase(code);
                        _pnlSeedDeferWarned.erase(code);
                        _pnlInited.insert(code);
                    }
                }
            }
        } else if (_pnlPendingInit.count(code)) {
            // User rule (2026-12-07): no preClose on the tick → PnlTracker
            // does NOT work for this code.  Remove it from pending so
            // pnlSeedWindowOpen() closes (the risk gates must not be held
            // hostage by a basis-less contract), block re-arming via
            // _pnlInited, drop any stashed checkpoint, and WARN.  The
            // un-seeded tracker holds pos=0 → contributes 0 to the
            // portfolio PnL and is never marked (mark gates on pos != 0).
            _pnlPendingInit.erase(code);
            _pnlSeedTimedOut.erase(code);
            _pnlSeedActiveSec.erase(code);
            _pnlSeedDeferWarned.erase(code);
            _pnlInited.insert(code);
            _pendingCheckpointStates.erase(code);
            _pnlDisabledCodes.insert(code);
            WTSLogger::log_by_cat("om_recovery", LL_WARN,
                "PnlTracker DISABLED for {}: tick carries no preClose — position contributes 0 to portfolio PnL (no preClose, no tracker)",
                code);
        }
    };

    // Batch start: set pricer time (use stra_get_time for FAST/SLOW scheduling)
    cbs.on_tick_batch = [this]() {
        _batchStartSteady = std::chrono::steady_clock::now();
        _batchStartValid = true;
        double timeSec = 0;
        if (_ctx) timeSec = _timeService.nowSeconds(_ctx);
        if (_pricerBundle.mmDriver) {
            _pricerBundle.mmDriver->setTime(timeSec);
            // B05/B19 fix: drive the signal clock — Toxicity windows, EMA decay
            // and recovery timers were frozen at t=0 without this.
            for (auto& sig : _pricerBundle.mmDriver->getAlphaSignals())
                sig->setSignalTime(timeSec);
            for (auto& sig : _pricerBundle.mmDriver->getRiskSignals())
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
        if (!_grid || !_pricerBundle.compute) return;
        publishAsyncVolFit();
        checkAllExpiriesSilent(_timeService.nowSeconds(_ctx));

        // 2026-11-27: periodic OQM counter dump.  The exchange counts cancels
        // per contract PER TRADING DAY; the session-end-only dump lost the
        // whole day's per-contract statistics on any intraday restart (and
        // production silently lacked the output directory for days — the dump
        // now warns on open failure).  Every 300s keeps the same-day restore
        // source fresh; dumpCountersCsv atomically replaces the snapshot, and
        // restore still accepts legacy append-only files ("last row wins").
        if (_otg && _curSessionDate != 0) {
            const double nowDump = _timeService.nowSeconds(_ctx);
            if (nowDump - _lastOqmDumpT >= 300.0) {
                _lastOqmDumpT = nowDump;
                _otg->dumpCountersCsv(fmt::format(
                    "outputs_option/oqm_counters_{}.csv", _curSessionDate));
                checkpointPnlState();   // §2.3: same 300s cadence
                checkpointGarchState();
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
        // §3.1 step 5h: delegated to QuotePipelineHost (returns marketFresh).
        const uint64_t nowMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
        bool marketFresh = false;
        {
            wt_option::QuotePipelineHost::FreshnessCtx fc;
            fc.traderEnabled = _traderCtx && _traderCtx->enabled;
            fc.marketStaleActive = &_marketStaleActive;
            fc.marketStaleTimeoutMs = _marketStaleTimeoutMs;
            fc.isMarketFresh = [this](uint64_t ms) { return isMarketFresh(ms); };
            fc.describeStale = [this, nowMs]() { return describeMarketStaleness(nowMs); };
            fc.ctgRefreshDrain = [this]() {
                // 2026-12-10 (purge mode / C-fix): entering stale now flips
                // the CTG into cancel-only maintenance FIRST, so this drain
                // actually cancels (desired cleared) instead of the old
                // no-op refresh against stale ourMarket values.  Without
                // the purge flip the maintenance lane would re-stage quotes
                // at stale prices — worse than doing nothing.
                if (_ctg) {
                    _ctg->enterPurgeMode("market-stale");
                    _ctg->refresh();
                    _ctg->drainPendingQuotes();
                }
            };
            fc.markNeedsRefresh = [this]() {
                if (_ctg) _ctg->exitPurgeMode();
                _needsRefresh = true; _underlyingChanged = true;
            };
            marketFresh = wt_option::QuotePipelineHost::applyMarketFreshnessGate(nowMs, fc);
        }

        // P1 audit fix (UI pos): broker-restored positions must reach the
        // OptionData objects UNCONDITIONALLY. §3.1 step 5i: delegated to
        // QuotePipelineHost.
        {
            wt_option::QuotePipelineHost::PositionSyncCtx pc;
            pc.traderCtxValid = (_traderCtx != nullptr);
            pc.positionBook = &_positionBook;
            pc.grid = _grid.get();
            pc.otg = _otg.get();
            pc.risk = _risk.get();
            wt_option::QuotePipelineHost::syncPositions(pc);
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
        // 2026-12-17 P0: advance per-contract PnL seed deadlines only while
        // the strategy is actually trading (channel ready, enabled, not in
        // session stop).  This guarantees a stalled/illiquid contract cannot
        // keep the daily-loss/Greeks gates blind forever without letting
        // pre-open quiet time consume the timeout and re-open the gates into
        // a D3 partial-seed spike at the open.
        {
            const bool seedTradingActive = _tstate.channelReady &&
                !_channelDown.load(std::memory_order_acquire) &&
                _traderCtx && _traderCtx->enabled && !_sessionStopped;
            updatePnlSeedGate(nowUngated, seedTradingActive);
        }
        // §3.1 step 5j: periodic risk checks orchestration delegated to
        // QuotePipelineHost (checks UNGATED; hedge ORDER path gated on the
        // trading state — the P0 2026-11-24 fix).
        {
            wt_option::QuotePipelineHost::RiskCheckCtx rc;
            rc.markCarriedPositions = [this]() { markCarriedPositions(); };
            rc.checkRiskLimitsEx = [this]() { checkRiskLimitsEx(); };
            rc.checkMarginLimits = [this](double now) { checkMarginLimits(now); };
            rc.checkDeltaHedge = [this](double now) { checkDeltaHedge(now); };
            rc.hedgeGateOpen = _tstate.channelReady &&
                !_channelDown.load(std::memory_order_acquire) &&
                _traderCtx && _traderCtx->enabled && !_sessionStopped;
            wt_option::QuotePipelineHost::runRiskChecks(nowUngated, rc);
        }

        // §1.5: feed mids for contracts with pending markout resolutions.
        if (_grid && _mmMetrics.pendingCount() > 0) {
            const double nowSecMm = _ctx ? _timeService.nowSeconds(_ctx) : 0.0;
            for (const auto& code : _mmMetrics.pendingCodes()) {
                auto od = _grid->get(code);
                if (od && od->getMid() > 0)
                    _mmMetrics.onMid(code, od->getMid(), nowSecMm);
            }
        }

        // v3-GARCH-lite: refresh the second ATM-vol anchor (O(1) per batch,
        // worker-owned estimator; garch_weight=0 keeps the fitted atmVol).
        // §3.1 step 5k: delegated to QuotePipelineHost.
        {
            wt_option::QuotePipelineHost::GarchCtx gc;
            gc.blackPricer = _blackPricer.get();
            gc.estimator = &_garchEstimator;
            gc.garchWeight = _garchWeight;
            gc.underlyingPrice = _grid ? _grid->getUnderlyingPrice() : 0.0;
            wt_option::QuotePipelineHost::runGarchBlend(nowUngated, gc);
        }

        // v4.1: panic propagation — UNGATED (was inside shouldCompute; the
        // debounce skip left breaches unevaluated). §3.1 step 5f: delegated
        // to QuotePipelineHost (panic is for MARKET shocks, level-triggered,
        // auto-recovering; position risk NEVER panics).
        {
            wt_option::QuotePipelineHost::PanicCtx pc;
            pc.traderCtxValid = (_traderCtx != nullptr);
            pc.panicCheckerEnable = _panicCheckerEnable;
            pc.fillPriceChecker = _fillPriceChecker.get();
            pc.pricer = _pricerBundle.compute.get();
            pc.currentState = [this]() { return _tstate.type; };
            pc.traderPanicked = [this]() { return _traderCtx && _traderCtx->panicked; };
            pc.setState = [this](wt_option::TradingStateType t, const std::string& r) { setState(t, r); };
            pc.scannersStop = [this]() { _scanCoord.stopAll(); };
            pc.scannersStart = [this]() { _scanCoord.startAll(); };
            pc.uiAlert = [this](uint8_t lvl, const std::string& msg) { pushUiAlert(lvl, msg); };
            wt_option::QuotePipelineHost::propagatePanic(pc);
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

        // 2026-12-10 (C-fix): gate split.  quantbox alignment — order
        // maintenance does not ride on fresh market data.  Two lanes:
        //  - stale: CTG is in purge mode (desired cleared), so a maintenance
        //    refresh every batch stages CANCELs only and drain sends/retries
        //    them — closes the ack-loss retry window that stranded the
        //    12-10 close residuals (cu2702.P.94000 never cancelled, because
        //    the old gate suspended the whole refresh/drain loop).
        //  - fresh: quote-generation lane unchanged (compute -> listener
        //    refresh -> drain inside).
        // Batch stream: driven by tick/event callbacks — during partial
        // staleness (some feed behind) batches keep flowing; a fully dead
        // feed has no driver and falls back to the OQM watchdog (documented
        // in ControllableTradingGrid::enterPurgeMode).
        if (_traderCtx && _traderCtx->enabled) {
            if (!marketFresh) {
                // maintenance lane (purge active): cancel-only refresh
                if (_ctg) { _ctg->refresh(); _ctg->drainPendingQuotes(); }
            } else
        if (_traderCtx && _traderCtx->enabled && marketFresh) {

            // P5: Fuse multiple getAllOptions/getAllUnderlyingTradingData passes
            // into a single pass each. Previously 4+ separate loops.
            // §3.1 step 5d: the fused pass is delegated to QuotePipelineHost;
            // `now`/`collectAttrs` are still needed by the blocks below.
            double portfolioPnl = 0;

            double now = _timeService.nowSeconds(_ctx);
            const bool collectAttrs = _attrPub && _attrPub->shouldCollect(now);
            {
                wt_option::QuotePipelineHost::PnlMarkCtx pc;
                pc.grid = _grid.get();
                pc.otg = _otg.get();
                pc.positionBook = &_positionBook;
                pc.dirtyOptions = &_dirtyOptions;
                pc.scanCoord = &_scanCoord;
                pc.attrPub = _attrPub.get();
                pc.collectAttrs = collectAttrs;
                pc.markGuardEnable = _pnlMarkGuardEnable;
                pc.markGuardMaxDev = _pnlMarkGuardMaxDev;
                pc.markGuardSkips = &_pnlMarkGuardSkips;
                pc.markGuardWarnSec = &_pnlMarkGuardWarnSec;
                pc.nowSec = now;
                pc.extraPnl = [this]() { return pendingCheckpointFallbackPnl(); };
                portfolioPnl = wt_option::QuotePipelineHost::markAndComputePnl(pc);
            }

            // ⑤ diag (live-pressure-test): PnL chain reconciliation, 60s rate
            // limited. §3.1 step 5e: delegated to QuotePipelineHost.
            {
                wt_option::QuotePipelineHost::RiskTelemetryCtx rc;
                rc.grid = _grid.get();
                rc.otg = _otg.get();
                rc.maxLossPerDay = _riskLimitsEx.maxLossPerDay;
                rc.pnlDiagLastSec = &_pnlDiagLastSec;
                wt_option::QuotePipelineHost::pnlChainDiag(now, portfolioPnl, rc);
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
            // -review 12-01): evaluated every gated batch (idempotent Panic
            // latch). §3.1 step 5e: delegated to QuotePipelineHost.
            // D3 (2026-12-07): suppress the feed while position seeds are
            // still landing after a (re)start — partial-seed readings swing
            // wildly (observed +39.9k → -353k within 3s at the 10:30 reopen)
            // and the idempotent Panic latch would lock on a transient.
            // pnlSeedWindowOpen() only counts position-carrying codes:
            // illiquid FLAT options may not tick for minutes and must not
            // hold the gate blind.
            if (!pnlSeedWindowOpen())
                wt_option::QuotePipelineHost::feedPnlLimitSignal(_pricerBundle.mmDriver.get(), portfolioPnl);

            // Stress results are published only after the generic panic
            // propagation/recovery block above. Publishing beside async volfit
            // would let the same batch clear stress_limit as blackout_expired.
            publishAsyncStress(now);

            // Underlying-driven compute scheduling (quantbox design):
            // Only reprice when the underlying book changed AND the debounce
            // interval has elapsed. §3.1 step 5g: delegated to QuotePipelineHost.
            {
                wt_option::QuotePipelineHost::ComputeCtx cc;
                cc.underlyingChanged = &_underlyingChanged;
                cc.needsRefresh = &_needsRefresh;
                cc.lastComputeTime = &_lastComputeTime;
                cc.minComputeInterval = _minComputeInterval;
                cc.submitAsyncStress = [this, now]() { submitAsyncStress(now); };
                cc.setMarketTime = [this, nowMs]() {
                    if (_pricerBundle.mmDriver)
                        _pricerBundle.mmDriver->setMarketTime(nowMs, _marketStaleTimeoutMs);
                };
                cc.pushIntensityMultipliers = [this]() {
                    // P1 batch-3.2: push per-expiry intensity spread multipliers.
                    if (_intensityEnable && _pricerBundle.mmDriver) {
                        for (const auto& [exp, est] : _intensity)
                            _pricerBundle.mmDriver->setIntensityMultiplier(exp, est.spreadMultiplier());
                    }
                };
                cc.computeValues = [this]() { _grid->computeValues(_pricerBundle.compute.get()); };
                wt_option::QuotePipelineHost::runComputeValues(now, cc);
            }

            // B7: Publish attributes (already collected in fused pass above)
            // T8.1 (remediation): the QuotePipelineHost pass-through wrappers
            // (publishAttributes etc. were `static void f(g){ if(g) g(); }`)
            // added a name and zero semantics — invoke the lambdas directly.
            if (_attrPub) _attrPub->publish(now);

            // R-P1: periodic accuracy report
            _predEvaluator.maybeReport(60.0);
            // §2.7: direction-predictor calibration report (separate metrics).
            if (_signalHost.hasPredictor()) _dirPredEvaluator.maybeReport(60.0);
            // P1 batch-6.0: analysis sidecars (self-throttled to 1 row/min)
            // §3.1 step 5b: delegated to QuotePipelineHost.
            {
                wt_option::QuotePipelineHost::AnalysisCtx ac;
                ac.enable = _analysisEnable;
                ac.grid = _grid.get();
                ac.pricer = _pricerBundle.compute.get();
                ac.risk = _risk.get();
                ac.recorder = &_analysisRecorder;
                ac.curSessionDate = _curSessionDate;
                wt_option::QuotePipelineHost::recordAnalysis(now, ac);
            }

            // P1 batch-6.5: quote stream capture (default off; own cadence).
            // Records EVERY book-carrying tick seen this batch: option books
            // (for the chain) and futures books (hedge + per-expiry
            // underlyings — the engine replay needs both to rebuild forwards).
            // P1 batch-6.5: quote stream capture (default off; own cadence).
            // §3.1 step 5c: delegated to QuotePipelineHost.
            {
                wt_option::QuotePipelineHost::QstreamCtx qc;
                qc.grid = _grid.get();
                qc.otg = _otg.get();
                qc.recorder = &_qstreamRecorder;
                qc.curSessionDate = _curSessionDate;
                wt_option::QuotePipelineHost::recordQstream(now, qc);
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
            if (_valWriter && _grid && _valWriter->shouldWrite(now))
                _valWriter->writeValues(_grid.get(), now);

            // Check combo order timeouts and clean up completed
            // §3.1 step 5a: delegated to QuotePipelineHost.
            wt_option::QuotePipelineHost::manageComboTimeouts(_activeCombos);

            if (_ctg) _ctg->drainPendingQuotes();
        } // quote-generation lane (enabled && marketFresh)
        } // 2026-12-10 C-fix: outer enabled lane (maintenance + generation)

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

        // §1.5: MM metrics — record the fill with the mid at fill time for
        // markout (adverse selection) + fill-quality scoring.
        if (_grid) {
            auto od = _grid->get(code);
            if (od) {
                const double mid = od->getMid();
                if (mid > 0)
                    _mmMetrics.onFill(code, isBuy, price, mid,
                                      _ctx ? _timeService.nowSeconds(_ctx) : 0.0);
            }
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
        if (_pricerBundle.mmDriver) {
            auto stub = std::make_shared<wt_option::OrderStub>();
            stub->code = code;
            stub->dir = isBuy ? 0 : 1;  // 0=buy, 1=sell
            stub->fillPrice = price;
            _pricerBundle.mmDriver->triggerOnFill(stub, price, static_cast<uint32_t>(vol));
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
        if (_pricerBundle.mmDriver) {
            // B05: refresh signal clock before fill-driven updates
            double nowSec = _ctx ? _timeService.nowSeconds(_ctx) : 0;
            for (auto& sig : _pricerBundle.mmDriver->getRiskSignals()) {
                sig->setSignalTime(nowSec);
                sig->onFill(code, isBuy, vol, price);
            }
        }

        // B04 fix: route fills to active combo orders (was an empty loop —
        // leg2/hedge leg was never sent, leaving naked directional exposure)
        if (!_activeCombos.empty()) {
            // P2 (2026-12-12): renamed from `fq` — it shadowed the same-named
            // fill quantity declared at the top of this callback.
            uint32_t comboFq = static_cast<uint32_t>(vol);
            uint64_t tsMs = static_cast<uint64_t>(
                (_ctx ? _timeService.nowSeconds(_ctx) : 0.0) * 1000);
            for (auto& combo : _activeCombos) {
                auto spread = std::dynamic_pointer_cast<wt_option::SpreadComboOrder>(combo);
                if (spread && spread->onLegFill(localid, comboFq)) {
                    spread->legOrderFilled(localid, price, comboFq, tsMs);   // P1-d/W5 audit record
                    continue;
                }
                auto syn = std::dynamic_pointer_cast<wt_option::SynComboOrder>(combo);
                if (syn && syn->onLegFill(localid, comboFq)) {
                    syn->legOrderFilled(localid, price, comboFq, tsMs);
                    continue;
                }
                auto sim = std::dynamic_pointer_cast<wt_option::SimulComboOrder>(combo);
                if (sim && sim->onLegFill(localid, comboFq)) {
                    sim->legOrderFilled(localid, price, comboFq, tsMs);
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
            if (_pricerOrderTerminalFn) _pricerOrderTerminalFn(localid);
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

        // P1-d/W5: rejected combo legs go terminal in the audit records AND
        // in the combo state machines (2026-12-13 S0-4: an insert-rejected
        // flatten order must release its in-flight qty so the residual is
        // re-priced; an insert-rejected leg2 must fail the spread at once
        // instead of waiting for the 130ms timeout).
        for (auto& combo : _activeCombos) {
            uint32_t rejLeft = 0;
            if (auto ord = combo->getLegOrder(localid))
                rejLeft = ord->getRemainingQty();
            if (auto spread = std::dynamic_pointer_cast<wt_option::SpreadComboOrder>(combo))
                spread->onLegTerminal(localid, true, rejLeft);
            else if (auto sim = std::dynamic_pointer_cast<wt_option::SimulComboOrder>(combo))
                sim->onLegTerminal(localid, true, rejLeft);
            combo->legOrderTerminal(localid, true);
        }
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

    // 阶段3（2026-12-20）：撤单被拒契约接线（worker 线程）。
    //   0=ALREADY_TERMINAL -> OQM 停重试 + presumed-dead，等终态回报
    //   1=REJECTED_LIVE    -> 释放 in-flight 闩锁，允许看门狗开新一次尝试
    //   2=UNKNOWN          -> 只告警，不改任何状态（绝不合成终态）
    cbs.on_cancel_reject = [this](uint32_t localid, int32_t rejectType) {
        if (rejectType == static_cast<int32_t>(WCRT_UNKNOWN)) {
            WTSLogger::log_by_cat("om_quote", LL_WARN,
                "cancel reject UNKNOWN for id={} — no state change (await exchange push/retry)",
                localid);
            pushUiAlert(1, fmt::format("cancel reject UNKNOWN id={}", localid));
            return;
        }

        const bool alreadyTerminal = (rejectType == static_cast<int32_t>(WCRT_ALREADY_TERMINAL));
        bool known = false;
        if (_grid) {
            for (const auto& od : _grid->getAllOptions()) {
                if (!od) continue;
                auto otd = od->getTradingData();
                if (otd && otd->getQuoteManager() &&
                    otd->getQuoteManager()->onCancelRejected(localid, alreadyTerminal)) {
                    known = true;
                    break;
                }
            }
        }
        if (!known && _otg) {
            for (const auto& pair : _otg->getAllUnderlyingTradingData()) {
                auto utd = pair.second;
                if (utd && utd->getQuoteManager() &&
                    utd->getQuoteManager()->onCancelRejected(localid, alreadyTerminal)) {
                    known = true;
                    break;
                }
            }
        }
        if (!known) {
            WTSLogger::log_by_cat("om_quote", LL_DEBUG,
                "cancel reject for unowned localid={} (manual/hot order?)", localid);
        }
        _needsRefresh = true;
    };

    // P3：RFQ 询价（worker 线程独占消费账本、全局限流与 OQM 仲裁）
    cbs.on_rfq = [this](const WTSRfqInfo& rfq) {
        handleRfqOnWorker(rfq);
        _needsRefresh = true;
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
        if (_grid && _pricerBundle.compute && _traderCtx && _traderCtx->enabled) {
            double now = _timeService.nowSeconds(_ctx);
            if ((now - _lastComputeTime) >= _minComputeInterval * 5) {
                _lastComputeTime = now;
                _underlyingChanged = false;
                if (_pricerBundle.mmDriver) {
                    const uint64_t nowMs = static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch()).count());
                    _pricerBundle.mmDriver->setMarketTime(nowMs, _marketStaleTimeoutMs);
                }
                _grid->computeValues(_pricerBundle.compute.get());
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
    // Session callback — §3.1 step 2b: the session begin/end orchestration
    // lives in ChannelRecoveryController; the strategy injects its subsystem
    // operations via buildSessionHooks().
    cbs.on_session = [this](uint32_t tdate, bool isBegin) {
        auto H = buildSessionHooks();
        if (isBegin) { _channelRecovery.onSessionBegin(tdate, H); resetRfqSessionState(); }
        else         _channelRecovery.onSessionEnd(tdate, H);
    };

    // A1: Position callback — full four-tuple now flows through the async
    // processor (prevol/preavail were previously dropped on the floor)
    cbs.on_position = [this](const std::string& code, bool isLong,
                             double prevol, double preavail,
                             double newvol, double newavail) {
        // A3 (2026-12-07): first broker snapshot proves the snapshot channel
        // is alive — pnlSeedWindowOpen stops treating never-reported pending
        // codes as "unknown" from here on.
        _brokerSnapshotSeen = true;
        _lastPositionCbSec = _timeService.nowSeconds(_ctx);   // burst-quiet gate
        // PositionBook is the sole authoritative store for long/short plus
        // prev/new availability; all net consumers read this same update.
        _positionBook.onBrokerPosition(code, isLong, prevol, preavail, newvol, newavail);
        const auto& fullPos = _positionBook.get(code);
        const double pos = fullPos.net();
        // 12-02 UI audit: remember the snapshot net — the first-tick tracker
        // init reads this (not the live book) so a reconnect clearAll cannot
        // wipe carried positions to 0.
        _snapshotPos[code] = static_cast<int32_t>(pos);

        // §2.3 follow-up: cross-check MOVED (2026-12-09) into the !isLong
        // block below.  Two fixes there: (a) run on the SHORT edge only —
        // the adapter emits the long edge first and the book is half-updated
        // there (cu2612 at 09:00: long-edge net=+82 vs true -19 — comparing
        // on the long edge produced false MISMATCH alarms); (b) actually
        // CORRECT the trackers to broker truth — the old branch only logged
        // ("book wins") while the tracker kept the restored phantom position
        // and kept marking it (futTrackerPos=14 vs futBookNet=0 → -51,100
        // phantom futures mark → 3 false PANICs across 12-08/12-09).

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
            // reports non-zero.
            //
            // FIX (2026-12-09, close-flatten incident): "holds 0" alone is NOT
            // proof of loss.  The 00:59:01 close-flatten fills booked the
            // futures loss (tracker pos 14→0, realized -37,100) and a LAGGING
            // broker snapshot still showed 14 — the re-arm fired, and the
            // pending-init handler then found the never-erased session-begin
            // checkpoint stash and restoreState()ed the pre-close state back
            // (pos=14, realized=0), erasing the booked loss.  With the broker
            // settled at 0 the pos!=0 gate blocked any further re-arm, so the
            // tracker stayed at 14 forever:  phantom futures mark (-51,100 at
            // 10:40) → false BREACH → 3 PANICs (21:28 12-08, 09:04/09:16
            // 12-09).  A genuinely reset tracker (reconnect/session-begin)
            // has fillsz==0 && realized==0 (resetSession zeroes both); a
            // traded-to-flat tracker cannot — require both.
            auto trackerLost = [](const wt_option::PnlTrackerPtr& pt) {
                return pt && pt->getPosition() == 0 &&
                       pt->getFillSize() == 0 && pt->getRealizedPnl() == 0.0;
            };
            bool lost = false;
            if (_otg) {
                auto utd = _otg->getUnderlyingTradingData(code);
                if (utd && trackerLost(utd->getPnlTracker()))
                    lost = true;
                auto otd = _otg->getTradingData(code);
                if (otd && trackerLost(otd->getPnlTracker()))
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
            // §2.3 follow-up: cross-check the checkpoint-restored position
            // against the first broker snapshot after a same-day restart (see
            // the MOVED note above for why this lives on the short edge).
            auto rcIt = _pnlRestoredPos.find(code);
            if (rcIt != _pnlRestoredPos.end()) {
                const int32_t restoredPos = rcIt->second;
                _pnlRestoredPos.erase(rcIt);
                if (restoredPos != static_cast<int32_t>(pos)) {
                    WTSLogger::log_by_cat("om_recovery", LL_ERROR,
                        "PnL checkpoint cross-check MISMATCH: {} restored={} broker={} — trackers corrected to broker truth",
                        code, restoredPos, static_cast<int32_t>(pos));
                    // T5.5 (remediation): the checkpoint realized PnL was
                    // booked against the WRONG position — it cannot be
                    // auto-rebuilt to broker truth. Explicitly mark the
                    // contract PnL-unreconciled (UI visible) instead of
                    // silently feeding a suspect daily-loss input.
                    _pnlUnreconciled.insert(code);
                    WTSLogger::log_by_cat("om_recovery", LL_WARN,
                        "PnL UNRECONCILED: {} checkpoint realized PnL is suspect "
                        "(position corrected to broker truth) — daily-loss input may "
                        "deviate from broker until the next fill",
                        code);
                    if (_otg) {
                        auto utd = _otg->getUnderlyingTradingData(code);
                        if (utd && utd->getPnlTracker())
                            utd->getPnlTracker()->initPosition(
                                static_cast<int32_t>(pos),
                                utd->getPnlTracker()->getLastFillPrice());
                        auto otd = _otg->getTradingData(code);
                        if (otd && otd->getPnlTracker())
                            otd->getPnlTracker()->initPosition(
                                static_cast<int32_t>(pos),
                                otd->getPnlTracker()->getLastFillPrice());
                    }
                } else {
                    WTSLogger::log_by_cat("om_recovery", LL_INFO,
                        "PnL checkpoint cross-check OK: {} pos={}", code, restoredPos);
                }
            }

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

    // A3: Channel callback (processed in worker thread) — §3.1 step 2: the
    // recovery orchestration lives in ChannelRecoveryController; the strategy
    // injects its state operations via buildChannelRecoveryHooks().
    cbs.on_channel = [this](bool isReady) {
        auto H = buildChannelRecoveryHooks();
        if (isReady) _channelRecovery.onChannelReady(H);
        else { _channelRecovery.onChannelLost(H); resetRfqSessionState(); }
    };


    _async->setCallbacks(cbs);
}

// ============================================================================
// §3.1 step 2: build the ChannelRecoveryController hooks — each maps 1:1 to a
// pre-extraction strategy operation (behavior-preserving).
// ============================================================================
wt_option::ChannelRecoveryController::Hooks HftOptionStrategy::buildChannelRecoveryHooks()
{
    namespace wt = wt_option;
    wt::ChannelRecoveryController::Hooks H;
    H.setChannelReady = [this](bool v) { _tstate.channelReady = v; };
    H.setUnderlyingReady = [this](bool v) { _tstate.underlyingReady = v; };
    H.clearPositionBook = [this]() {
        _positionBook.clearAll();
        // 2026-12-12 production trace (00:16:03 / 00:35:24): a PRE-channel_ready
        // snapshot sets _brokerSnapshotSeen BEFORE clearAll() wipes the book
        // (00:16:12 / 00:35:27).  Without re-arming here, the sweep gate at
        // +2s trusts the WIPED pre-ready snapshot instead of waiting for the
        // post-clear burst (+26s).  Re-arm so both the sweep gate and
        // pnlSeedWindowOpen() wait for a snapshot AFTER this clearAll().
        _brokerSnapshotSeen = false;
        _lastPositionCbSec = 0.0;
    };
    H.currentState = [this]() { return _tstate.type; };
    H.setState = [this](wt::TradingStateType t, const std::string& r) { setState(t, r); };
    // 2026-12-07 (session-stop display fix): channel_ready lands
    // SessionStopped (not Recovering) when the wall-clock is outside the
    // quotable zone — a reconnect during a closed session/break must display
    // the session-owned stopped state, not a fake recovery.  Operator STOP
    // (hotcmd_stop) and EOD-disable (session_end) persist unchanged.
    H.sessionStopOwns = [this]() {
        if (_sessionStopped) return true;
        if (_tstate.reason == "hotcmd_stop" || _tstate.reason == "session_end")
            return false;
        if (!_sessionInfo) return false;
        double curSec = _ctx ? _timeService.nowSeconds(_ctx) : 0.0;
        if (_secSecs.empty()) {
            for (const auto& sec : _sessionInfo->getTradingSections()) {
                uint32_t s = (sec.first_raw / 100) * 3600 + (sec.first_raw % 100) * 60;
                uint32_t e = (sec.second_raw / 100) * 3600 + (sec.second_raw % 100) * 60;
                if (e <= s) e += 86400;      // cross-midnight (2100-0100)
                _secSecs.emplace_back(s, e);
            }
        }
        const bool quotable = isInQuotableZone(curSec, _secSecs,
                                                _stopLeadSeconds, _resumeLagSeconds);
        if (!quotable) {
            _sessionStopped = true;   // B4 timer must not re-fire the stop
            return true;
        }
        return false;
    };
    H.sweepExchangeOrders = [this]() {
        if (_ctx) {
            _ctx->stra_cancel_all("");  // exchange-side recovery sweep
            // FIX (2026-12-09): stamp the sweep instant — the recovery-complete
            // gate below requires recoveryQuietSec to elapse before trading
            // activates, so the first quote inserts cannot share the exchange
            // write flow-control window with the sweep (the 11:26:27 SimNow
            // black hole: sweep + 2 inserts same-second, inserts silently
            // discarded, no callback ever).
            _recoverySweepTime = _timeService.nowSeconds(_ctx);
            WTSLogger::log_by_cat("om_recovery", LL_WARN,
                "Recovery: exchange order sweep issued; waiting for broker snapshots and first underlying tick");
        }
    };
    H.setChannelDown = [this](bool v) { _channelDown = v; };
    H.otgOnChannelReady = [this]() { if (_otg) _otg->onChannelReady(); };
    H.resetPositionGuards = [this]() {
        for (auto& [gcode, guard] : _positionGuards)
            if (guard) guard->reset();
        return _positionGuards.size();
    };
    H.clearForbiddenBackoff = [this]() {
        _forbiddenBackoff.clear();
        _quoteSendBackoff.clear();
    };
    H.restoreOqmCounters = [this]() {
        // L2b (live-pressure-test-review 12-01): restore on the FIRST ready
        // event when the managers exist; once per process (④c keeps counters
        // across reconnects, re-restoring would clobber live counts).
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
    };
    // 2026-12-10 (P0): channel_lost / session_end boundary — suspend OQM
    // activity WITHOUT overwriting QuoteMode (manual offs AND normal AUTO
    // states must survive the boundary).
    H.otgDisableAll = [this]() { if (_otg) _otg->suspendActive(); };
    H.ctgRefreshDrain = [this]() {
        if (_ctg) { _ctg->refresh(); _ctg->drainPendingQuotes(); }
    };
    return H;
}

// ============================================================================
// §3.1 step 2b: build the SessionHooks — each callback maps 1:1 to a
// pre-extraction session begin/end operation block (behavior-preserving).
// ============================================================================

// ============================================================================
// §2.3: PnL state checkpoint — periodic persist + session-begin restore.
// ============================================================================
void HftOptionStrategy::checkpointPnlState()
{
    if (_curSessionDate == 0) return;
    wt_option::PnlCheckpoint::StateMap states;
    if (_otg) {
        for (const auto& pair : _otg->getAllUnderlyingTradingData()) {
            if (pair.second && pair.second->getPnlTracker())
                states[pair.first] = pair.second->getPnlTracker()->checkpointState();
        }
    }
    if (_grid) {
        for (const auto& od : _grid->getAllOptions()) {
            if (od && od->getTradingData() && od->getTradingData()->getPnlTracker())
                states[od->getCode()] = od->getTradingData()->getPnlTracker()->checkpointState();
        }
    }
    if (!states.empty()) {
        const std::string path =
            fmt::format("generated/pnl_checkpoint_{}.json", _curSessionDate);
        if (!wt_option::PnlCheckpoint::write(path, states))
            WTSLogger::log_by_cat("om_recovery", LL_WARN,
                "PnL checkpoint write failed: {}", path);
    }
    // (write now creates generated/ itself; a false return is logged)
}

void HftOptionStrategy::markDowntimeIfSuspect(const std::string& code,
                                               const wt_option::PnlTracker::Checkpoint& cp,
                                               bool gapOverlapsTrading)
{
    // _journalLiveExpected is keyed by localid; check whether any live order
    // belongs to this contract.
    const bool hasLiveOrders = std::any_of(
        _journalLiveExpected.begin(), _journalLiveExpected.end(),
        [&](const auto& kv) { return kv.second.code == code; });
    if (!wt_option::PnlCheckpoint::isDowntimeSuspect(cp, hasLiveOrders, gapOverlapsTrading))
        return;
    _pnlDowntimeSuspect.insert(code);
    _pnlUnreconciled.insert(code);
}

void HftOptionStrategy::restorePnlCheckpoint()
{
    if (_curSessionDate == 0) return;
    const std::string cpPath =
        fmt::format("generated/pnl_checkpoint_{}.json", _curSessionDate);
    auto states = wt_option::PnlCheckpoint::read(cpPath);
    if (states.empty()) return;
    // Ch.19 #5 (finalized): same-day restart — any restored contract with an
    // open position or live journal orders may have filled while the process
    // was DOWN. Mark downtime-suspect up front (covers both already-created
    // and lazily-created trackers) and warn explicitly.
    // P1-5 (2026-12-20): a scheduled restart outside every trading session
    // (the 08:40 restart: gap 07:27->08:40, 4331s) cannot have produced fills,
    // so the downtime-suspect flag would be pure noise.  Unknown gap (stat
    // failure / no context clock) stays conservative and keeps flagging.
    const double gapAgeSec = wt_option::PnlCheckpoint::fileAgeSeconds(cpPath);
    const double nowSec = _ctx ? _timeService.nowSeconds(_ctx) : 0.0;
    const bool gapOverlapsTrading =
        (gapAgeSec < 0.0 || !(nowSec > 0.0))
            ? true
            : wt_option::PnlCheckpoint::gapOverlapsSession(
                  std::fmod(nowSec, 86400.0) - gapAgeSec, gapAgeSec,
                  _downtimeSessionWindows);
    if (!gapOverlapsTrading)
        WTSLogger::log_by_cat("om_recovery", LL_INFO,
            "PnL checkpoint restored (age {:.0f}s) but the downtime gap does not "
            "overlap any trading session — no contract flagged downtime-suspect",
            gapAgeSec);
    for (const auto& [code, cp] : states)
        markDowntimeIfSuspect(code, cp, gapOverlapsTrading);
    if (!_pnlDowntimeSuspect.empty()) {
        const double ageSec = gapAgeSec;
        WTSLogger::log_by_cat("om_recovery", LL_WARN,
            "PnL UNRECONCILED (downtime fills): {} contract(s) restored after restart "
            "(checkpoint age {:.0f}s) — fills during downtime are UNVERIFIED; "
            "reconcile against broker trade history",
            _pnlDowntimeSuspect.size(), ageSec);
    }
    // D1 layer-2 (2026-12-07): OTDs are created lazily on the first ticks,
    // so at session begin nearly all trackers do not exist yet (production:
    // restored==0 on every restart even after the hook-order fix).  Stash
    // the states — the first-tick init path applies them per code in place
    // of the preSettle seed.  Trackers that DO exist are restored now and
    // removed from _pnlPendingInit so the first-tick seed cannot wipe them.
    _pendingCheckpointStates = states;
    // 2026-12-17 P0: a checkpoint with a carried position/realized PnL must
    // block the risk gates even before the first broker snapshot arrives.
    // Previously pending was only armed by on_position() snapshots, so a
    // restart whose snapshot was delayed could evaluate the risk gates on an
    // empty book/0 PnL (observed 08:40:05 / 09:17:40 PnL split = 0 with 35
    // open positions, and 09:18-09:34 missing futures trackers).
    for (const auto& [code, cp] : states) {
        if (_pnlDisabledCodes.count(code)) continue;
        if (cp.position != 0 || cp.realizedPnl != 0.0)
            _pnlPendingInit.insert(code);
    }
    size_t applied = 0;
    auto restoreOne = [&](const std::string& code, wt_option::PnlTrackerPtr pt) {
        auto it = states.find(code);
        if (it == states.end() || !pt) return;
        pt->restoreState(it->second);
        _pnlInited.insert(code);   // broker snapshot must not re-init and wipe it
        _pnlPendingInit.erase(code);
        _pnlRestoredPos[code] = it->second.position;   // §2.3 follow-up: cross-check
        ++applied;
    };
    if (_otg) {
        for (const auto& pair : _otg->getAllUnderlyingTradingData())
            if (pair.second) restoreOne(pair.first, pair.second->getPnlTracker());
    }
    if (_grid) {
        for (const auto& od : _grid->getAllOptions())
            if (od && od->getTradingData())
                restoreOne(od->getCode(), od->getTradingData()->getPnlTracker());
    }
    WTSLogger::log_by_cat("om_recovery", LL_INFO,
        "PnL checkpoint loaded: {} states ({} applied at session begin, rest on first tick)",
        states.size(), applied);
}

// D3 (2026-12-07): the seed window that matters for the PnL-fed risk gates
// is position codes awaiting their seed — flat codes contribute 0 whether
// seeded or not, and illiquid flat options may not tick for minutes.
// 12-07 fallback audit (A3): before the FIRST broker snapshot lands, the
// per-code checks below would classify every pending code as flat
// (book cleared by channel_ready, _snapshotPos empty) and the gates
// would consume partial-seed readings — the exact incident-(b) window.
// Keep the gates blind until the snapshot channel is proven alive.
//
// 2026-12-17 P0: seed blockers now time out on active-trading time so a
// single illiquid contract (C.116000 2026-12-16 23:35→00:58) cannot keep
// RiskLimitsEx/PnlLimit blind forever.  Timed-out codes remain in
// _pnlPendingInit for late-tick checkpoint restore but no longer block the
// gates; their broker-checked checkpoint realized PnL is included by
// pendingCheckpointFallbackPnl() until the tracker exists.
bool HftOptionStrategy::isPnlSeedBlocking(const std::string& code) const
{
    if (_pnlDisabledCodes.count(code)) return false;
    if (_positionBook.net(code) != 0) return true;
    auto snapIt = _snapshotPos.find(code);
    if (snapIt != _snapshotPos.end()) {
        if (snapIt->second != 0) return true;
        // Broker says flat: checkpoint may be stale (e.g. closed during
        // downtime); do not block on it.
        return false;
    }
    auto cpIt = _pendingCheckpointStates.find(code);
    if (cpIt != _pendingCheckpointStates.end() && cpIt->second.position != 0)
        return true;
    return false;
}

bool HftOptionStrategy::pnlSeedWindowOpen() const
{
    // Before the first broker snapshot, pending checkpoint/position codes
    // still count as unknown exposure (A3), but a code already timed out is
    // degraded rather than blocking forever.
    for (const auto& code : _pnlPendingInit) {
        if (_pnlSeedTimedOut.count(code)) continue;
        if (isPnlSeedBlocking(code)) return true;
    }
    return false;
}

void HftOptionStrategy::updatePnlSeedGate(double nowSec, bool tradingActive)
{
    if (!tradingActive) {
        // Pre-open / SessionStopped / channel down: wall-clock quiet must not
        // consume the seed timeout (observed 08:40 snapshot → 09:00 first tick;
        // a 60s wall timer would have opened the gates 19 minutes early and
        // re-created the D3 partial-seed spike at the 09:00 reopen).
        _pnlSeedTimerActive = false;
        return;
    }
    double delta = 0.0;
    if (!_pnlSeedTimerActive) {
        _pnlSeedTimerActive = true;
        _pnlSeedLastNowSec = nowSec;
    } else {
        delta = nowSec - _pnlSeedLastNowSec;
        if (delta < 0.0) delta = 0.0;
        _pnlSeedLastNowSec = nowSec;
    }

    for (auto it = _pnlPendingInit.begin(); it != _pnlPendingInit.end(); ) {
        const std::string& code = *it;
        if (!isPnlSeedBlocking(code)) {
            _pnlSeedActiveSec.erase(code);
            _pnlSeedTimedOut.erase(code);
            ++it;
            continue;
        }
        if (_pnlSeedTimedOut.count(code)) {
            ++it;
            continue;
        }
        double& elapsed = _pnlSeedActiveSec[code];
        elapsed += delta;
        if (elapsed >= _pnlSeedTimeoutSec) {
            _pnlSeedTimedOut.insert(code);
            const auto cpIt = _pendingCheckpointStates.find(code);
            const int32_t brokerPos = _snapshotPos.count(code)
                ? _snapshotPos[code]
                : static_cast<int32_t>(_positionBook.net(code));
            if (cpIt == _pendingCheckpointStates.end()) {
                WTSLogger::log_by_cat("om_risk", LL_ERROR,
                    "PnL seed TIMEOUT: {} pos={} waited {:.0f}s with no tick — "
                    "no checkpoint fallback; risk gates released DEGRADED (PnL/Greeks may omit this contract)",
                    code, brokerPos, elapsed);
                pushUiAlert(2, fmt::format("PnL seed timeout: {} pos={} (no fallback, degraded)",
                                           code, brokerPos));
            } else if (brokerPos != cpIt->second.position) {
                _pnlUnreconciled.insert(code);
                WTSLogger::log_by_cat("om_risk", LL_ERROR,
                    "PnL seed TIMEOUT: {} brokerPos={} checkpointPos={} mismatch — "
                    "checkpoint fallback disabled; risk gates released DEGRADED",
                    code, brokerPos, cpIt->second.position);
                pushUiAlert(2, fmt::format("PnL seed timeout: {} pos mismatch (degraded)", code));
            } else {
                WTSLogger::log_by_cat("om_risk", LL_WARN,
                    "PnL seed TIMEOUT: {} pos={} waited {:.0f}s with no tick — "
                    "risk gates released with checkpoint realized fallback (degraded until first tick)",
                    code, brokerPos, elapsed);
                pushUiAlert(1, fmt::format("PnL seed timeout: {} pos={} (degraded, fallback applied)",
                                           code, brokerPos));
            }
        }
        ++it;
    }
}

double HftOptionStrategy::pendingCheckpointFallbackPnl() const
{
    double sum = 0.0;
    for (const auto& code : _pnlPendingInit) {
        if (_pnlDisabledCodes.count(code)) continue;
        auto cpIt = _pendingCheckpointStates.find(code);
        if (cpIt == _pendingCheckpointStates.end()) continue;
        // Only a broker-confirmed matching checkpoint is trusted; a mismatch
        // is flagged unreconciled in updatePnlSeedGate and contributes 0.
        auto snapIt = _snapshotPos.find(code);
        if (snapIt != _snapshotPos.end() && snapIt->second != cpIt->second.position)
            continue;
        // Pending means the tracker has not been restored yet (on_tick erases
        // pending on successful restore); its resetSession state contributes
        // 0, so adding the checkpoint realized PnL cannot double count.
        sum += cpIt->second.realizedPnl;
    }
    return sum;
}

uint32_t HftOptionStrategy::pnlSeedPendingCount() const
{
    uint32_t n = 0;
    for (const auto& code : _pnlPendingInit) {
        if (_pnlSeedTimedOut.count(code)) continue;
        if (isPnlSeedBlocking(code)) ++n;
    }
    return n;
}

bool HftOptionStrategy::pnlSeedGreeksDegraded() const
{
    if (_pnlSeedTimedOut.empty()) return false;
    // Any timed-out contract has no restored tick-based tracker / OptionRisk
    // update yet; its Greeks exposure is therefore not guaranteed complete.
    // Surface conservatively rather than assuming the position is tiny.
    return true;
}

// ============================================================================
// §2.3: GARCH-lite state checkpoint — the vol anchor skips the cold warmup
// on a same-day restart (config comes from setupPricer; only state restored).
// ============================================================================
void HftOptionStrategy::checkpointGarchState()
{
    if (_curSessionDate == 0 || _garchWeight <= 0) return;
    const auto cp = _garchEstimator.checkpointState();
    rapidjson::StringBuffer sb;
    rapidjson::Writer<rapidjson::StringBuffer> w(sb);
    w.StartObject();
    w.Key("var");         w.Double(cp.var);
    w.Key("annVol");      w.Double(cp.annVol);
    w.Key("samples");     w.Int(cp.samples);
    w.Key("lastPrice");   w.Double(cp.lastPrice);
    w.Key("lastSampleTs"); w.Double(cp.lastSampleTs);
    w.EndObject();
    const std::string gpath = fmt::format("generated/garch_checkpoint_{}.json", _curSessionDate);
    std::error_code ec;
    std::filesystem::create_directories("generated", ec);
    std::ofstream out(gpath, std::ios::trunc);
    if (out.is_open()) out << sb.GetString();
    else WTSLogger::log_by_cat("om_recovery", LL_WARN,
        "GARCH checkpoint write failed: {} (dir missing?)", gpath);
}

void HftOptionStrategy::restoreGarchCheckpoint()
{
    if (_curSessionDate == 0 || _garchWeight <= 0) return;
    std::ifstream in(fmt::format("generated/garch_checkpoint_{}.json", _curSessionDate));
    if (!in.is_open()) return;
    std::string text((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    rapidjson::Document doc;
    doc.Parse(text.c_str());
    if (doc.HasParseError() || !doc.IsObject()) return;
    wt_option::GarchLiteEstimator::Checkpoint cp;
    if (doc.HasMember("var"))          cp.var = doc["var"].GetDouble();
    if (doc.HasMember("annVol"))       cp.annVol = doc["annVol"].GetDouble();
    if (doc.HasMember("samples"))      cp.samples = doc["samples"].GetInt();
    if (doc.HasMember("lastPrice"))    cp.lastPrice = doc["lastPrice"].GetDouble();
    if (doc.HasMember("lastSampleTs")) cp.lastSampleTs = doc["lastSampleTs"].GetDouble();
    _garchEstimator.restoreState(cp);
    WTSLogger::log_by_cat("om_recovery", LL_INFO,
        "GARCH checkpoint restored: annVol={:.4f} samples={} (same-day restart, warm anchor)",
        cp.annVol, cp.samples);
}

wt_option::ChannelRecoveryController::SessionHooks HftOptionStrategy::buildSessionHooks()
{
    namespace wt = wt_option;
    wt::ChannelRecoveryController::SessionHooks H;

    H.resetClock = [this]() {
        // Rebase the continuous clock at the session boundary.  Overnight
        // sessions keep the same trading date, so the wrap detector in
        // OptionTimeService is responsible for the actual midnight jump.
        _timeService.reset();
        _tstate.underlyingReady = false;
    };
    H.openOrderJournal = [this](uint32_t tdate) {
        // P0-3: open today's order journal and load the previous run's
        // reconcile view (expected-live + all-issued).  A mid-day restart
        // appends to the same file, so the survivor set is exact.
        if (!_orderJournal.open("journals", tdate)) {
            WTSLogger::log_by_cat("om_recovery", LL_WARN,
                "P0-3: order journal open failed for tdate={} — reconcile degraded", tdate);
        }
        auto rc = wt::OrderJournal::loadReconcile(_orderJournal.path());
        _journalLiveExpected = std::move(rc.live);
        _journalAllIssued = std::move(rc.allIssued);
        // T5.4 (remediation): state HOW trustworthy the journal input is.
        if (rc.tornTail || rc.badLines > 0) {
            WTSLogger::log_by_cat("om_recovery", LL_WARN,
                "P0-3 journal reconcile: journal PARTIALLY TRUSTED — badLines={} tornTail={} "
                "(crash mid-write; trailing event may be missing)",
                rc.badLines, rc.tornTail ? 1 : 0);
        } else if (!_journalLiveExpected.empty() || !_journalAllIssued.empty()) {
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "P0-3 journal reconcile: journal trusted (badLines=0, no torn tail)");
        }
        if (!_journalLiveExpected.empty() || !_journalAllIssued.empty()) {
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "P0-3 journal reconcile: tdate={} expectedLive={} allIssued={} (from previous run)",
                tdate, _journalLiveExpected.size(), _journalAllIssued.size());
        }
    };
    H.enterSessionState = [this]() {
        setState(_tstate.channelReady ? wt::TradingStateType::Recovering
                                      : wt::TradingStateType::Disabled,
                 "session_begin");
    };
    H.gridSessionBegin = [this](uint32_t tdate) {
        if (_grid) {
            _grid->setCurrentDate(tdate);
            // Refresh days-to-expiration for all expiries (fixes stale maturity)
            wt::OptionExpiryLifecycle::onSessionBegin(*_grid);
        }
    };
    H.otgSessionBegin = [this]() {
        // B07 fix: reset OQM lifetime counters
        if (_otg) _otg->onSessionBegin();
        // P0 fix (2026-11-25): boundary reset (NOT reconcile)
        for (auto& [gcode, guard] : _positionGuards)
            if (guard) guard->reset();
        _forbiddenBackoff.clear();
        _quoteSendBackoff.clear();
    };
    H.analysisLoadDay = [this](uint32_t tdate) {
        // P1 audit fix: re-ingest the same day's analysis series
        if (_analysisEnable && _curSessionDate != 0) {
            const size_t nSeeded = _analysisRecorder.loadDay(_curSessionDate);
            if (nSeeded > 0)
                WTSLogger::log_by_cat("om_recovery", LL_INFO,
                    "AnalysisRecorder: {} rows re-ingested for {} (same-day restart)",
                    nSeeded, _curSessionDate);
        }
    };
    H.restoreOqmCounters = [this]() {
        // P1 follow-up (audit #4): same-day restart restores the OQM counters
        if (_otg && _curSessionDate != 0) {
            std::string oqmPath = fmt::format(
                "outputs_option/oqm_counters_{}.csv", _curSessionDate);
            const size_t n = _otg->restoreCountersFrom(oqmPath);
            if (n > 0)
                WTSLogger::log_by_cat("om_recovery", LL_INFO,
                    "OQM counters restored from {} ({} codes, same-day restart)",
                    oqmPath, n);
        }
    };
    H.resetPnlTrackers = [this]() {
        // T5.5 (remediation audit fix): clear last session's unreconciled
        // flags before this session's reset+checkpoint-restore — a prior
        // day's suspect PnL must not linger into a new trading day.
        _pnlUnreconciled.clear();
        _pnlDowntimeSuspect.clear();   // Ch.19 #5
        // 2026-12-17 P0: fresh seed-gate deadlines/degraded state per session.
        _pnlSeedTimedOut.clear();
        _pnlSeedDeferWarned.clear();
        _pnlSeedActiveSec.clear();
        _pnlSeedTimerActive = false;
        _pnlSeedLastNowSec = 0.0;
        // B20b: reset per-instrument PnL ledgers at the session boundary.
        // P1-5: seed the carried position + last known preClose.
        // User rule (2026-12-07): codes whose ticks carry no preClose have
        // NO working PnlTracker — skip reset/arm entirely so they neither
        // hold the seed window open nor get a basis-less mark.
        if (_otg) {
            for (const auto& pair : _otg->getAllUnderlyingTradingData()) {
                if (pair.second) {
                    if (_pnlDisabledCodes.count(pair.first)) continue;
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
                    if (_pnlDisabledCodes.count(od->getCode())) continue;
                    const int32_t carried = static_cast<int32_t>(_positionBook.net(od->getCode()));
                    _pnlPendingInit.insert(od->getCode());
                    double basis = 0.0;
                    auto pcIt = _preCloseCache.find(od->getCode());
                    if (pcIt != _preCloseCache.end()) basis = pcIt->second;
                    od->getTradingData()->getPnlTracker()->resetSession(carried, basis);
                }
            }
        }
        for (const auto& [posCode, instrumentPos] : _positionBook.view()) {
            (void)instrumentPos;
            if (_pnlDisabledCodes.count(posCode)) continue;
            _pnlPendingInit.insert(posCode);
        }
        // §2.3: restore the PnL checkpoint AFTER the resetSession loops — the
        // reset zeroes realized PnL (carried=0 on an empty restart book); the
        // restore reinstates realized/costBasis/position and marks the
        // trackers inited so the broker snapshot does not re-initialize.
        restorePnlCheckpoint();
        restoreGarchCheckpoint();   // §2.3: GARCH vol anchor skips cold warmup
    };
    H.archiveOrderAnomalies = [this]() {
        // B2: archive the anomaly counters of the session that just ended.
        if (_curSessionDate != 0) {
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "OrderAnomaly: session {} closed with unknown={} lateAfterDone={} overfill={}",
                _curSessionDate, _orderRegistry.unknownFillCount(),
                _orderRegistry.lateAfterDoneCount(), _orderRegistry.overfillCount());
        }
        _orderRegistry.resetCounters();
        _orderRegistry.purgeDone(_attrKeepMaxRecs, static_cast<double>(_attrGraceSec));
    };
    H.setSessionDate = [this](uint32_t tdate) { _curSessionDate = tdate; };
    H.persistHotParamsForSession = [this]() { persistHotParamsForSession(); };
    H.resetDutyWindow = [this]() {
        _dutyWinStartT = 0;
        _dutyWinEndT = 0;
        _dutyLastSimT = 0;
        _dutyLastSecOfDay = 0;
        _aepDropsSessionStart = _async ? _async->queueDrops() : 0;
    };
    H.resetMarketReadiness = [this]() {
        // Market-readiness: yesterday's curves are stale for today's market.
        if (_grid) {
            _expFitPublishT.clear();
            _expFitGateProbeT.clear();
            disarmCloseFlatten();
            size_t n = 0;
            for (const auto& [exp, ed] : _grid->expiries())
                if (ed) { setExpiryFitReady(exp, false, "session open — awaiting first fit"); ++n; }
            if (n > 0)
                WTSLogger::log_by_cat("om_recovery", LL_INFO,
                    "MarketReadiness: {} expiries blocked at session open (awaiting first vol fit)", n);
        }
    };
    H.resetRiskSignals = [this]() {
        // B20 fix: clear risk-signal latches
        if (_pricerBundle.mmDriver) {
            for (auto& sig : _pricerBundle.mmDriver->getRiskSignals())
                sig->reset();
        }
    };
    H.scannersStart = [this]() { _scanCoord.startAll(); };
    H.sessionBeginMisc = [this](uint32_t tdate) {
        if (_expSim) _expSim->clear();
        if (_attrPub) _attrPub->clear();
        if (_valWriter) _valWriter->init(tdate);
        _quoteStats.onSessionBegin(tdate);
        _dailyOpenByExp.clear();
        // FIX (2026-12-09): explicit hedge-module session-begin (Phase II of
        // the session-entry pipeline).  These were previously implicit — the
        // disarm hid inside resetMarketReadiness, section ends computed lazily
        // on the first timer event, and the reject-backoff streak carried over
        // from the previous session.
        disarmCloseFlatten();
        _closeSectionEndsComputed = false;   // new session → new sections
        computeCloseSectionEnds();
        WTSLogger::log_by_cat("om_recovery", LL_INFO,
            "HedgeSessionBegin: enable={} thresholdDelta={} deltaPerLot={} flattenLead={}s closeFlattenActive={}",
            _deltaHedgeEnable, _hedgeCfg.thresholdDelta, _hedgeCfg.deltaPerLot,
            _closeFlattenLead, _closeFlattenActive);
    };

    // ---- session end ----
    H.enterDisabledState = [this]() {
        setState(wt::TradingStateType::Disabled, "session_end");
    };
    H.expiryLifecycleSessionEnd = [this]() {
        // Phase 2: ExpiryLifecycle owns the session-end hard stop.
        std::unordered_map<std::string, double> sessionNet;
        for (const auto& [posCode, instrumentPos] : _positionBook.view())
            sessionNet.emplace(posCode, instrumentPos.net());
        wt::OptionExpiryLifecycle::onSessionEnd(_ctx, sessionNet,
            [](double gross, size_t codes) {
                WTSLogger::log_by_cat("om_recovery", LL_ERROR,
                    "HftOptionStrategy session_end: non-zero gross position {:.0f} lots across {} codes (manual/next-session closeout required)",
                    gross, codes);
            });
    };
    H.scannersStop = [this]() { _scanCoord.stopAll(); };
    H.runExpirationSim = [this](uint32_t tdate) {
        if (_expSim) {
            _expSim->checkExpiration(tdate,
                _grid ? _grid->getUnderlyingPrice() : 0.0,
                _grid ? &_grid->expiries() : nullptr);
            _expSim->printSummary();
        }
    };
    H.exportAttribution = [this](uint32_t tdate) {
        if (_attrEnable) exportFillAttribution(tdate);
    };
    H.closeValueWriter = [this]() { if (_valWriter) _valWriter->close(); };
    H.quoteStatsSessionEnd = [this]() { _quoteStats.onSessionEnd(); };
    H.analysisFlush = [this]() {
        _analysisRecorder.flush(_timeService.nowSeconds(_ctx), _curSessionDate);
    };
    H.logQuoteDuty = [this](uint32_t tdate) {
        const double winSec = (_dutyWinEndT > _dutyWinStartT)
            ? (_dutyWinEndT - _dutyWinStartT) : 0.0;
        const double pct = winSec > 0 ? 100.0 * _dutyAccumSec / winSec : 0.0;
        WTSLogger::log_by_cat("om_recovery", LL_INFO,
            "QuoteDuty session {}: enabled {:.1f}s of {:.1f}s tick-active ({:.1f}%)",
            tdate, _dutyAccumSec, winSec, pct);
        _dutyAccumSec = 0;
        _dutyWinStartT = 0;
        _dutyWinEndT = 0;
    };
    H.dumpAepMetrics = [this](uint32_t tdate) {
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
    };
    H.dumpOqmCounters = [this](uint32_t tdate) {
        if (_otg) {
            std::string path = fmt::format("outputs_option/oqm_counters_{}.csv", tdate);
            _otg->dumpCountersCsv(path);
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "OQM counters dumped to {}", path);
        }
    };
    // FIX (2026-12-09): explicit hedge-module closeout (Phase V) — mirrors
    // HedgeSessionBegin.  At an overnight boundary the close-flatten should
    // have hedged delta to 0; a still-armed controller at session end means
    // the flatten did not complete (orders unfilled / channel issues).
    H.hedgeSessionEnd = [this]() {
        const double netDelta = _risk ? _risk->getPortfolioDelta() : 0.0;
        size_t hedgeLive = 0;
        for (const auto& kv : _orderRegistry.orders()) {
            const auto& rec = kv.second;
            if (!rec.done && !rec.rejected && rec.tag == wt_option::OrderTag::Hedge)
                ++hedgeLive;
        }
        // 2026-12-15 (false-positive fix): disarmCloseFlatten runs on the
        // close-passed check AFTER session_end, so _closeFlattenActive is
        // still true here even when delta already reached ~0. Only warn when
        // delta is outside the half-lot flatten deadband or hedge orders are
        // still live — an armed-but-flat flag is normal timing.
        const double flatBand = std::max(0.5, 0.5 * _hedgeCfg.deltaPerLot);
        const bool flattenIncomplete = _closeFlattenActive
            && (std::fabs(netDelta) > flatBand || hedgeLive > 0);
        WTSLogger::log_by_cat("om_recovery", flattenIncomplete ? LL_WARN : LL_INFO,
            "HedgeSessionEnd: netDelta={:.2f} hedgeOrdersLive={} closeFlattenStillArmed={}",
            netDelta, hedgeLive, _closeFlattenActive);
        if (flattenIncomplete)
            WTSLogger::log_by_cat("om_recovery", LL_WARN,
                "HedgeSessionEnd: close-flatten STILL ARMED at session end — flatten incomplete, verify overnight delta exposure");
        else if (_closeFlattenActive)
            WTSLogger::log_by_cat("om_recovery", LL_INFO,
                "HedgeSessionEnd: close-flatten complete at session end (netDelta within half-lot band; disarm runs at close-passed check)");
    };
    // FIX (2026-12-09): force a PnL checkpoint at session end.  The periodic
    // write is 300s tick-driven; fills in the tail window before the close
    // (00:59 close-flatten, 12-08) landed after the last write and were lost
    // from the restore source.
    H.forceCheckpoint = [this]() {
        checkpointPnlState();
        WTSLogger::log_by_cat("om_recovery", LL_INFO,
            "Session end: PnL checkpoint forced");
    };
    return H;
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
    // Phase C (2026-12-10): signal assembly via StrategyComposer.
    if (!_pricerBundle.mmDriver) return;
    wt_option::ParseDiagnostics sigDiag;
    wt_option::StrategyComposer::buildSignals(_pricerBundle.mmDriver.get(), _signalHost, cfgPtr_, sigDiag);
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
    // §3.1 step 4: delegated to the SignalHost component (owns the predictor).
    _signalHost.setupPredictor(cfgPtr_);
    // T4.1 (remediation): surface the explicit load state — a failed predictor
    // init no longer prints "loaded"; this line names the state in the startup
    // log either way (T4.2 UI states read the same accessor).
    if (!_signalHost.dirPredictorLoadError().empty()) {
        WTSLogger::log_by_cat("om_signal", LL_ERROR,
            "Predictor state: load_error ({}) — forecast disabled",
            _signalHost.dirPredictorLoadError());
    } else {
        WTSLogger::log_by_cat("om_signal", LL_INFO,
            "Predictor state: {}",
            _signalHost.hasPredictor() ? "ready_nonzero (loaded)"
                                       : "not_configured / disabled");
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
    // 2026-12-13 S0-4 hardening: price residual-flatten orders off the LIVE
    // opposite touch (buy -> ask + 1 tick, sell -> bid - 1 tick) instead of
    // the stale combo-setup price.  Returns 0 when no book is available so
    // the combo falls back to reference +/- 1 tick.
    _comboCtx.getUnwindPrice = [this](const std::string& code, bool isBuy, double fallbackPx) -> double {
        double bid = 0.0, ask = 0.0, tick = 0.0;
        if (_grid) {
            auto od = _grid->get(code);
            if (od) {
                bid = od->getBid(); ask = od->getAsk(); tick = od->getTickSize();
            }
        }
        if (bid <= 0 && ask <= 0 && _otg) {
            auto utd = _otg->getUnderlyingTradingData(code);
            if (utd) {
                bid = utd->getBid(); ask = utd->getAsk();
                tick = utd->getTickSize();
            }
        }
        if (isBuy && ask > 0) return ask + (tick > 0 ? tick : 0.0);
        if (!isBuy && bid > 0) return std::max(tick > 0 ? tick : 0.0, bid - (tick > 0 ? tick : 0.0));
        return fallbackPx > 0 ? fallbackPx + (isBuy ? 1.0 : -1.0) * (tick > 0 ? tick : 0.0) : 0.0;
    };

    // Phase C (2026-12-10): throttle parsing + scanner instantiation via
    // StrategyComposer + per-instance ComponentCatalog; strategy only wires
    // listeners and coordination.
    wt_option::ParseDiagnostics scanDiag;
    auto scRes = wt_option::StrategyComposer::buildScanners(_componentCatalog, cfgPtr_, scanDiag);
    _scanThrottleCooldown = scRes.throttle.cooldownSec;
    _scanThrottleGrowth   = scRes.throttle.refireGrowth;
    _scanMaxActiveCombos  = scRes.throttle.maxActiveCombos;
    _comboTimeoutSec      = scRes.throttle.comboTimeoutSec;
    _comboUnwindOnFail    = scRes.throttle.comboUnwindOnFail;
    _ctg->setScannerThrottle(_scanThrottleCooldown, _scanThrottleGrowth);
    WTSLogger::log_by_cat("om_signal", LL_INFO,
        "Scanner throttle: cooldown={}s refireGrowth={} maxActiveCombos={} comboTimeout={}ms",
        _scanThrottleCooldown, _scanThrottleGrowth, _scanMaxActiveCombos,
        _comboTimeoutSec * 1000.0);

    if (scRes.scanners.empty()) {
        WTSLogger::log_by_cat("om_signal", LL_INFO, "No scanners configured");
        return;
    }

    for (auto& scanner : scRes.scanners) {
        _scanCoord.add(scanner);
        _ctg->addScanner(scanner);
        scanner->addListener(_ctg.get());   // CTG implements IScannerListener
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
                                buyLeg ? legOd->getAsk() : legOd->getBid(), 1,
                                legOd->getTickSize()});
            }
            auto combo = std::make_shared<wt_option::SimulComboOrder>(
                event.reason, std::move(legs), &_comboCtx);
            combo->setTimeoutSec(_comboTimeoutSec);
            combo->setUnwindEnabled(_comboUnwindOnFail);
            const auto sendRes = combo->sendOrders();
            if (sendRes == wt_option::ComboOrder::SendResult::Success) {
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
            } else if (sendRes == wt_option::ComboOrder::SendResult::PartialSend) {
                // S0-4 (2026-12-12): some legs DID reach the venue and are
                // being cancelled.  Keep the object so their fills/terminals
                // are still routed — manageComboTimeouts retains it until
                // every leg/unwind id is terminal.  Dropping it here is what
                // left live orders with no owner.
                _activeCombos.push_back(combo);
                WTSLogger::log_by_cat("om_signal", LL_ERROR,
                    "Scanner combo PARTIAL SEND: {} — sent legs cancelled, residual unwound; tracking until terminal",
                    event.reason);
            } else {
                WTSLogger::log_by_cat("om_signal", LL_WARN,
                    "Scanner combo send FAILED: {} — nothing sent", event.reason);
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
        combo->setUnwindEnabled(_comboUnwindOnFail);
        const auto spreadRes = combo->sendOrders();
        if (spreadRes == wt_option::ComboOrder::SendResult::Success) {
            _activeCombos.push_back(combo);
        } else if (spreadRes == wt_option::ComboOrder::SendResult::PartialSend) {
            // S0-4: same retention rule as the simultaneous path.
            _activeCombos.push_back(combo);
            WTSLogger::log_by_cat("om_signal", LL_ERROR,
                "Scanner spread PARTIAL SEND: {} — tracking until terminal",
                event.reason);
        } else {
            WTSLogger::log_by_cat("om_signal", LL_WARN,
                "Scanner spread send FAILED: {} — nothing sent", event.reason);
        }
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

void HftOptionStrategy::on_cancel_reject(uint32_t localid, WTSCancelRejectType type, const char* userTag)
{
    // 阶段3（2026-12-20）：适配器已在自身订单缓存上判定类别（柜台无关），
    // 这里只做线程切换——OQM 状态由 worker 独占，不得在网关回报线程直接改。
    if (!_initialized) return;

    if (_async && !_async->enqueue_cancel_reject(localid, static_cast<int32_t>(type)))
        WTSLogger::log_by_cat("om_quote", LL_ERROR,
            "cancel-reject event LOST (async processor not running): id={}", localid);
}

// ============================================================================
// P3: RFQ 接收（回报线程仅拷贝入队）与 worker 端全局预算 / 账本迁移
// ============================================================================
void HftOptionStrategy::on_rfq(const WTSRfqInfo* rfq)
{
    if (!_initialized || !_async || rfq == nullptr) return;
    WTSRfqInfo copy = *rfq;
    copy.rfqId[sizeof(copy.rfqId) - 1] = '\0';
    copy.stdCode[sizeof(copy.stdCode) - 1] = '\0';
    copy.channelId[sizeof(copy.channelId) - 1] = '\0';
    if (copy.rfqId[0] == '\0' || copy.stdCode[0] == '\0') return;
    if (!_async->enqueue_rfq(copy)) {
        // AEP 队列已满日志已做 5s 节流；回报线程侧同样节流，防极端询价风暴刷爆日志
        static std::atomic<uint64_t> s_lastRfqDropLogMs{0};
        const uint64_t nowMs = TimeUtils::getLocalTimeNow();
        uint64_t prev = s_lastRfqDropLogMs.load(std::memory_order_relaxed);
        if ((nowMs > prev + 5000 || nowMs < prev) &&
            s_lastRfqDropLogMs.compare_exchange_strong(prev, nowMs)) {
            WTSLogger::log_by_cat("om_quote", LL_ERROR,
                "RFQ enqueue failed/dropped (queue full or stopped, throttled 5s): id={} code={}", copy.rfqId, copy.stdCode);
        }
    }
}

bool HftOptionStrategy::consumeRfqRateBudget(double nowSec, uint32_t maxPerSec)
{
    while (!_rfqResponseTimes.empty() && nowSec - _rfqResponseTimes.front() >= 1.0)
        _rfqResponseTimes.pop_front();
    if (maxPerSec > 0 && _rfqResponseTimes.size() >= maxPerSec)
        return false;
    _rfqResponseTimes.push_back(nowSec);
    return true;
}

void HftOptionStrategy::resetRfqSessionState()
{
    // worker 线程执行：清空各 OQM 待回应队列（同步通知账本终态）并重置切换中预算与速率窗口。
    // 复核修复：_otg 的 m_tblOptionTradingData / m_tblUnderlyingTradingData 是 RFQ 钩子与查找的真源，
    // 原先只遍历 _grid->getAllOptions() 会漏掉仅登记在 _otg 表中的期权 OQM；现取两源并集
    //（_grid 的弱引用兜底 OQM 也覆盖，resetRfqPending 幂等，重复调用无副作用）。
    if (_otg) _otg->resetRfqPendingAll();
    if (_grid) {
        for (const auto& od : _grid->getAllOptions()) {
            if (od && od->getTradingData() && od->getTradingData()->getQuoteManager())
                od->getTradingData()->getQuoteManager()->resetRfqPending();
        }
    }
    _rfqLedger.resetBudgetTracking();
    _rfqResponseTimes.clear();
}

void HftOptionStrategy::onOqmRfqState(const std::string& rfqKey, wt_option::RfqState st,
                                      uint32_t bidId, uint32_t askId, const char* reason)
{
    const uint64_t nowMs = TimeUtils::getLocalTimeNow();
    if (auto* entry = _rfqLedger.find(rfqKey)) {
        if (bidId != 0) {
            entry->bidLocalId = bidId;
            entry->askLocalId = askId;
            entry->pairKey = bidId;
        }
    }
    std::string code;
    if (auto* entry = _rfqLedger.find(rfqKey))
        code = entry->info.stdCode;
    // transition 内部单源释放预算占用（Quoted 或终态），此处不再手动改预算计数
    _rfqLedger.transition(rfqKey, st, nowMs, reason);
    if (st == wt_option::RfqState::Unsupported || st == wt_option::RfqState::BlockedByRisk)
        pushUiAlert(2, fmt::format("RFQ {} {}: {}", rfqKey, wt_option::rfqStateName(st), reason ? reason : ""));
    if (_uiBridge) {
        wt_option::UiEventFrame ev;
        ev.type = wt_option::UiEventType::Rfq;
        ev.rfqKey = rfqKey;
        ev.rfqStatus = wt_option::rfqStateName(st);
        ev.code = code;
        ev.msg = reason ? reason : "";
        _uiBridge->pushEvent(std::move(ev));
    }
    _needsRefresh = true;
}

wt_option::OptionQuoteManager* HftOptionStrategy::findOqmForCode(const char* stdCode)
{
    if (!_otg || stdCode == nullptr) return nullptr;
    auto otd = _otg->getTradingData(stdCode);
    if (otd && otd->getQuoteManager()) return otd->getQuoteManager().get();
    auto utd = _otg->getUnderlyingTradingData(stdCode);
    if (utd && utd->getQuoteManager()) return utd->getQuoteManager().get();
    return nullptr;
}

bool HftOptionStrategy::handleRfqCommand(const std::string& rfqKey, bool ignore, std::string& err)
{
    using namespace wt_option;
    // 在 worker 线程执行（UiBridge::drainCommands）；价格由 OQM 用当前 theo/风控实时计算，拒绝浏览器传价。
    // P4.2: 门禁按职责分层——总开关只查 orderManager.option；标的模式只查该标的所属 OQM 自身 rfqResponseEnabled()；
    // 人工 RFQIGNORE 永远允许对非终态条目执行（不被 quote 模式或总开关挡住）。
    // F1 (UAF): transition/ignoreRfq 会使 _active 节点失效，先拷贝全部所需字段到局部变量
    std::string entryCode;
    RfqState prevState = RfqState::Received;
    uint64_t entryRecvMs = 0;
    double entryWindowMs = 5000.0;
    {
        const auto* entry = _rfqLedger.find(rfqKey);
        if (!entry || isRfqTerminalState(entry->state)) {
            err = "unknown or already completed rfqKey";
            return false;
        }
        entryCode = entry->info.stdCode;
        prevState = entry->state;
        entryRecvMs = entry->recvMs;
        entryWindowMs = entry->windowMs;
    }

    const uint64_t nowMs = TimeUtils::getLocalTimeNow();
    auto* qm = findOqmForCode(entryCode.c_str());

    if (ignore) {
        // transition 在账本内部原子释放预算占用；不再手工自减（避免双重扣减）
        if (!qm || !qm->ignoreRfq(rfqKey))
            _rfqLedger.transition(rfqKey, RfqState::Manual, nowMs, "ignored by operator");
        WTSLogger::log_by_cat("om_quote", LL_WARN,
            "AUDIT RFQIGNORE key={} code={} state={}", rfqKey, entryCode, rfqStateName(prevState));
        _needsRefresh = true;
        return true;
    }

    if (!_optionOqmCfg.enable_rfq_response) {
        err = "RFQ response disabled (enable_rfq_response=false in orderManager.option)";
        return false;
    }
    if (!qm) {
        err = "contract not managed by OQM";
        return false;
    }
    if (!qm->rfqResponseEnabled()) {
        err = "OQM RFQ not enabled (requires target OQM quoting_mode=quote and valid max_side_orders=1)";
        return false;
    }
    if (prevState == RfqState::Quoted || prevState == RfqState::Acked || prevState == RfqState::Sending) {
        err = "rfq response already in flight";
        return false;
    }
    if (entryWindowMs <= 0) entryWindowMs = 5000.0;
    if (nowMs > entryRecvMs && nowMs - entryRecvMs > static_cast<uint64_t>(entryWindowMs)) {
        err = "rfq expired";
        return false;
    }
    // F2: 仅对尚未占用预算的条目按全局切换中上限检查；已扣预算的不再重复加
    if (!_rfqLedger.isBudgetCharged(rfqKey)) {
        const uint32_t maxInflight = _optionOqmCfg.rfq_max_inflight_replaces;
        if (maxInflight > 0 && _rfqLedger.budgetChargedCount() >= maxInflight) {
            err = "global RFQ inflight budget exhausted";
            return false;
        }
    }
    if (!qm->prioritizeRfq(rfqKey)) {
        err = "rfq not in pending queue";
        return false;
    }
    _rfqLedger.chargeBudget(rfqKey);   // 幂等：已占用时直接返回 false 不重复计数
    // Sending 仅表示排队待发送：不写 sentMs、不释放切换中预算（真实 Quoted 时才释放并计时）
    _rfqLedger.transition(rfqKey, RfqState::Sending, nowMs, "manual RFQRESPOND prioritized");
    WTSLogger::log_by_cat("om_quote", LL_WARN,
        "AUDIT RFQRESPOND key={} code={} (strategy real-time pricing)", rfqKey, entryCode);
    _needsRefresh = true;
    return true;
}

void HftOptionStrategy::handleRfqOnWorker(const WTSRfqInfo& rfq)
{
    using namespace wt_option;
    const uint64_t nowMs = TimeUtils::getLocalTimeNow();
    const double nowSec = _ctx ? _timeService.nowSeconds(_ctx) : (nowMs / 1000.0);
    const uint32_t tdate = _ctx ? _ctx->stra_get_date() : 0;

    std::string key;
    bool overflow = false;
    if (!_rfqLedger.onReceived(rfq, tdate, nowMs, &key, &overflow, _optionOqmCfg.rfq_response_window_ms))
        return;   // 同 rfqKey 幂等去重；Overflow 已在账本记录
    if (overflow) {
        pushUiAlert(2, fmt::format("RFQ overflow: {} queue > 64", rfq.stdCode));
        return;
    }

    // P4.2 模式职责门禁（分层不串扰）：
    // ① 策略总开关只看 orderManager.option.enable_rfq_response（关闭时只做审计，buy_sell 生产默认路径）；
    // ② 标的承接资格只看该标的自身 OQM 的 rfqResponseEnabled()（自身 quoting_mode==quote、基数合法），
    //    不再用期权 _optionOqmCfg.quote_style 去卡期货标的的 RFQ。
    if (!_optionOqmCfg.enable_rfq_response) {
        _rfqLedger.transition(key, RfqState::Unsupported, nowMs, "enable_rfq_response=false (orderManager.option)");
        return;
    }

    OptionQuoteManager* qm = findOqmForCode(rfq.stdCode);
    if (!qm) {
        _rfqLedger.transition(key, RfqState::Unsupported, nowMs, "contract not managed by OQM");
        return;
    }
    if (!qm->rfqResponseEnabled()) {
        _rfqLedger.transition(key, RfqState::Unsupported, nowMs, "target OQM RFQ not enabled (quoting_mode!=quote or invalid quoting cfg)");
        return;
    }
    // 切换中预算仅约束尚未 Quoted 的 RFQ；留场中的 Quoted 不占用该槽位
    const uint32_t maxInflight = _optionOqmCfg.rfq_max_inflight_replaces;
    if (maxInflight > 0 && _rfqLedger.budgetChargedCount() >= maxInflight) {
        _rfqLedger.transition(key, RfqState::BlockedByRateLimit, nowMs, "global RFQ inflight switch budget exhausted");
        return;
    }
    if (!qm->submitRfq(key, rfq.rfqId, nowSec)) {
        _rfqLedger.transition(key, RfqState::Rejected, nowMs, "OQM RFQ queue full (>=64) or duplicate/active key");
        return;
    }
    _rfqLedger.chargeBudget(key);   // 入队成功后才记预算占用（恰好一次）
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
        // 2026-12-08 (empty-slot guard): a single-side quote returns the same
        // id in BOTH slots of the pair — registering the EMPTY slot (qty=0,
        // px=0) first corrupted the record irrecoverably (ensureIssued never
        // overwrites issuePx; journal showed a phantom qty=0 "order" for
        // SHFE.cu.2702 on 2026-12-07 23:23).  No order was placed for a
        // zero-qty/zero-px side — skip it.
        if (qty == 0 || price <= 0) continue;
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
    // A native quote is one complete pair. There is no single-leg or zero-qty
    // representation; such an intent is a local configuration/routing bug.
    if (bidQ == 0 || askQ == 0 || bidP <= 0 || askP <= 0) {
        WTSLogger::log_by_cat("om_quote", LL_ERROR,
            "Quote rejected locally: {} requires two positive legs, got bid={}x{} ask={}x{}",
            code, bidP, bidQ, askP, askQ);
        return {0, 0};
    }
    // R1: reject out-of-limit quotes before hitting the wire
    if (!withinPriceLimits(code, bidP) || !withinPriceLimits(code, askP)) return {0, 0};

    // Quote-only quiet window. The ordinary-order backoff is deliberately NOT
    // consulted here: quote failure must never block QM_CLOSE/flatten.
    {
        auto it = _quoteSendBackoff.find(code);
        if (it != _quoteSendBackoff.end())
        {
            if (_timeService.nowSeconds(_ctx) < it->second) return {0, 0};
            _quoteSendBackoff.erase(it);
        }
    }

    auto ids = _ctx->stra_quote(code.c_str(), bidP, bidQ, askP, askQ, "OptionMM");
    WTSLogger::log_by_cat("om_quote", LL_DEBUG,
        "Quote: {} bid={}x{} ask={}x{} → ids={},{}",
        code, bidP, bidQ, askP, askQ, ids.first, ids.second);

    if (ids.first == 0 && ids.second == 0)
    {
        _quoteSendBackoff[code] = _timeService.nowSeconds(_ctx) + _forbiddenBackoffSec;
        WTSLogger::log_by_cat("om_quote", LL_WARN,
            "Quote gateway: {} got empty ids (channel/contract/counter failure), backing off quote only {:.0f}s",
            code, _forbiddenBackoffSec);
        return ids;
    }
    if (ids.first == 0 || ids.second == 0)
    {
        // Native quote is all-or-none at the local boundary. A mixed result
        // violates the adapter contract; never mirror a partial desired pair.
        WTSLogger::log_by_cat("om_quote", LL_ERROR,
            "Quote gateway contract violation: {} returned mixed ids={},{} — pair not registered",
            code, ids.first, ids.second);
        // Best-effort containment for a broken sender: do not leave the lone
        // live leg unmanaged while the pair itself is rejected locally.
        if (ids.first != 0) _ctx->stra_cancel(ids.first);
        if (ids.second != 0) _ctx->stra_cancel(ids.second);
        return {0, 0};
    }

    registerIssuedOrderIds(code, {ids.first}, bidP, bidQ, true,
                           wt_option::OrderTag::MM);
    registerIssuedOrderIds(code, {ids.second}, askP, askQ, false,
                           wt_option::OrderTag::MM);
    // Both legs of one physical quote request share the bid localid as key.
    {
        auto& orders = _orderRegistry.orders();
        auto bidIt = orders.find(ids.first);
        if (bidIt != orders.end())
            bidIt->second.pairKey = ids.first;
        auto askIt = orders.find(ids.second);
        if (askIt != orders.end())
            askIt->second.pairKey = ids.first;
    }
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

bool HftOptionStrategy::executeCancelQuote(uint32_t localid)
{
    if (!_ctx || !_tstate.channelReady || _channelDown.load(std::memory_order_acquire)) return false;
    // A watchdog/CancelRejected retry is a NEW physical attempt. Adapter's
    // ordinary cancel endpoint de-duplicates an attempt that is still in
    // flight; stra_cancel_quote explicitly opens the next attempt.
    return _ctx->stra_cancel_quote(localid);
}

uint32_t HftOptionStrategy::countSweepRequests(
    const std::vector<uint32_t>& ids,
    const std::function<uint64_t(uint32_t)>& pairKeyOf,
    uint32_t* fallbackCount)
{
    std::unordered_set<uint64_t> countedPairs;
    uint32_t n = 0, fallback = 0;
    for (uint32_t id : ids) {
        const uint64_t pk = pairKeyOf ? pairKeyOf(id) : 0;
        if (pk != 0) {
            if (countedPairs.insert(pk).second) ++n;   // one request per pair
        } else {
            ++n;
            ++fallback;   // unknown attribution — upper bound
        }
    }
    if (fallbackCount) *fallbackCount = fallback;
    return n;
}

wt_option::CancelSweepResult HftOptionStrategy::executeCancelSweep(
    const std::string& code)
{
    wt_option::CancelSweepResult result;
    if (!_ctx || !_tstate.channelReady || _channelDown.load(std::memory_order_acquire))
        return result;

    result.sentLocalIds = _ctx->stra_cancel_all(code.c_str());
    // Adapter returns legs only when their physical request was sent. A native
    // quote pair therefore contributes both legs for ONE physical request.
    // P1-6: the pair attribution comes from the Registry, which is NOT
    // guaranteed to know every id (restart / late registration); those ids are
    // counted individually and reported, so an inflated day-cancel mirror is at
    // least visible.  The real fix is a requestCount returned by the adapter's
    // cancelAll — framework side, out of scope here.
    result.requestCount = countSweepRequests(result.sentLocalIds,
        [this](uint32_t id) -> uint64_t {
            const auto* rec = _orderRegistry.get(id);
            return rec != nullptr ? rec->pairKey : 0;
        }, &result.unpairedFallback);
    if (result.unpairedFallback > 0) {
        static std::atomic<uint64_t> s_fallbackWarns{0};
        const uint64_t n = ++s_fallbackWarns;
        if (n <= 20 || n % 100 == 0)
            WTSLogger::log_by_cat("om_quote", LL_WARN,
                "cancelAll sweep {}: {} of {} sent ids have no pair attribution — "
                "requestCount={} is an UPPER bound (count={})",
                code, result.unpairedFallback, result.sentLocalIds.size(),
                result.requestCount, n);
    }
    return result;
}

int32_t HftOptionStrategy::executeCancel(const std::string& code)
{
    return static_cast<int32_t>(executeCancelSweep(code).requestCount);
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
        if (pt->getPosition() != 0 && utd->getBid() > 0 && utd->getAsk() > 0) {
            // D2 (2026-12-07): same stray-quote guard as the fused PnL pass —
            // this ungated pre-mark feeds checkRiskLimitsEx and would poison
            // the daily-loss check even with the fused-pass guard in place.
            // Reference: option-implied fwd; on warm-up (fwd=0) fall back to
            // the seeded basis (preClose/checkpoint); no reference at all →
            // fail closed (14:00 restart marked cu2612 at the stray price in
            // the fwd=0 window — unguarded mark produced a -356K reading).
            if (_pnlMarkGuardEnable) {
                const double mid = (utd->getBid() + utd->getAsk()) * 0.5;
                double ref = utd->getFwd();
                const char* refSrc = "fwd";
                if (ref <= 0) {
                    ref = pt->getLastFillPrice();
                    refSrc = "basis";
                }
                const bool noRef = ref <= 0;
                const double dev = (noRef || mid <= 0)
                    ? 0.0 : std::fabs(mid - ref) / ref;
                if (mid > 0 && (noRef || dev > _pnlMarkGuardMaxDev)) {
                    ++_pnlMarkGuardSkips;
                    const double nowG = _ctx ? _timeService.nowSeconds(_ctx) : 0.0;
                    if (nowG - _pnlMarkGuardWarnSec >= 60.0) {
                        _pnlMarkGuardWarnSec = nowG;
                        if (noRef)
                            WTSLogger::log_by_cat("om_risk", LL_WARN,
                                "PnL mark guard: {} mid {:.1f} has NO reference (fwd=0, basis=0) — mark frozen fail-closed",
                                kv.first, mid);
                        else
                            WTSLogger::log_by_cat("om_risk", LL_WARN,
                                "PnL mark guard: {} mid {:.1f} deviates {:.1f}% from {} {:.1f} — mark frozen (last sane kept, {} skips)",
                                kv.first, mid, dev * 100.0, refSrc,
                                ref, _pnlMarkGuardSkips);
                    }
                    continue;
                }
            }
            pt->onPriceUpdate(utd->getBid(), utd->getAsk());
        }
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

    // D3 (2026-12-07): skip the daily-loss/greeks evaluation while position
    // seeds are still landing after a (re)start — partial-seed readings are
    // transient garbage (observed +39.9k → -353k within 3s) and would latch
    // spurious breach/severity state.  Position codes only; the PnlLimit
    // feed carries the same guard at its call site.
    if (pnlSeedWindowOpen()) return;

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
    // 2026-12-17 P0: timed-out (degraded) seed contracts have no restored
    // tracker yet; include their broker-checked checkpoint realized PnL so a
    // timeout does not silently drop already-booked daily PnL.
    const double seedFallbackPnl = pendingCheckpointFallbackPnl();
    pnlToday += seedFallbackPnl;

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
        fullPnl += seedFallbackPnl;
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

    // §1.3: feed the registry (sources are readers; the aggregate replaces
    // the direct store so panic latches floor the panel severity at 1.0 and
    // breaches fire the alarm-only path).
    {
        wt_option::RiskSourceState ls;
        ls.severity = severity;
        ls.breached = breach;
        ls.line = fmt::format("{} (value={:.2f} limit={:.2f})",
            rep.reason, rep.value, rep.limit);
        _riskLimitsSource->setState(ls);

        uint32_t guardNotOk = 0;
        for (const auto& kv : _positionGuards)
            if (kv.second && !kv.second->isOK()) ++guardNotOk;
        wt_option::RiskSourceState gs;
        gs.severity = guardNotOk > 0 ? 1.0 : 0.0;
        gs.breached = guardNotOk > 0;
        gs.line = fmt::format("notOK {}/{}", guardNotOk, _positionGuards.size());
        _riskGuardSource->setState(gs);

        const double nowSec = _ctx ? _timeService.nowSeconds(_ctx) : 0.0;
        _riskSeverity.store(_riskSources.evaluate(nowSec), std::memory_order_relaxed);
    }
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

        // 2026-12-20 (P0-1 口径对齐): near-ATM reference median IV, sampled
        // EXACTLY like OptionPricer2::__bootstrapMedianIV — +-3% log-moneyness
        // around the forward, BOTH call and put legs, iv > 0, >= 3 samples,
        // upper median — so the fitter's dataset gate compares like-for-like
        // against the anchor instead of against a differently sampled
        // (nearest-N / cheaper-leg) median that legitimately runs 1.3-1.5x
        // the near-ATM level on high-skew short-dated chains.
        // values(0) mirrors the pricer: m_valuesIndex is never moved off 0
        // (no setValuesIndex caller in the module; COP uses 0).
        {
            std::vector<double> atmIvs;
            for (const auto& sd : _grid->getStrikesByExpiry(exp)) {
                if (!sd) continue;
                const double K = sd->getStrikePrice();
                if (std::fabs(std::log(K / fwd)) > 0.03) continue;
                for (const wt_option::OptionData* leg : {sd->call().get(), sd->put().get()}) {
                    if (!leg) continue;
                    const double iv = leg->values(0).impliedVol();
                    if (iv > 0) atmIvs.push_back(iv);
                }
            }
            s.refAtmCount = static_cast<uint32_t>(atmIvs.size());
            if (atmIvs.size() >= 3) {
                std::sort(atmIvs.begin(), atmIvs.end());
                s.refAtmMedianIv = atmIvs[atmIvs.size() / 2];
            }
        }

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
    // 2026-12-20 (P0-1): the fit thread only RECORDS sustained dataset-gate
    // rejections; every side effect happens here on the strategy thread.
    const double nowProbe = _ctx ? _timeService.nowSeconds(_ctx) : 0.0;
    for (const auto& n : _asyncVolFitter.drainRejectNotices()) {
        WTSLogger::log_by_cat("om_fit", LL_WARN,
            "AsyncVolFitter exp={} sustained gate reject x{}: {} "
            "(anchor={:.4f} ref={:.4f} refN={})",
            n.expiry, n.consecutive, n.why, n.atmVol, n.refAtmMedianIv, n.refAtmCount);
        pushUiAlert(2, fmt::format(
            "VolFit gate rejected {}x exp={} anchor={:.4f} ref={:.4f} ({})",
            n.consecutive, n.expiry, n.atmVol, n.refAtmMedianIv, n.why));

        // Re-anchor probe: the gate compares the near-ATM reference against
        // OUR anchor, so a sustained rejection means the anchor carries the
        // wrong scale (the 12-18 night case: anchor stuck at a stale level,
        // 202701 rejected all session while the reference itself was sane).
        // setATMVolReseed re-bases the stored curve normalizations, so the
        // ABSOLUTE vol the curves encode stays unchanged — only our scale
        // estimate moves.  Guards:
        //  * >= 3 reference samples (same floor as the pricer bootstrap);
        //  * the pricer bootstrap's own [0.03, 1.0] sanity band;
        //  * ratio already inside the gate band -> nothing to correct;
        //  * ratio outside [0.25, 4.0] -> the feed looks broken, alert only;
        //  * one probe per expiry per VOLFIT_GATE_PROBE_COOLDOWN.
        if (!_blackPricer || n.refAtmCount < 3 || !(n.refAtmMedianIv > 0.0))
            continue;
        if (n.refAtmMedianIv < 0.03 || n.refAtmMedianIv > 1.0)
            continue;
        if (n.atmVol > 0.0) {
            const double ratio = n.refAtmMedianIv / n.atmVol;
            if (ratio >= 0.7 && ratio <= 1.3) continue;   // anchor already market-scale
            if (ratio < 0.25 || ratio > 4.0)  continue;   // broken feed — do not re-anchor
        }
        auto probeIt = _expFitGateProbeT.find(n.expiry);
        if (probeIt != _expFitGateProbeT.end()
            && nowProbe - probeIt->second < VOLFIT_GATE_PROBE_COOLDOWN)
            continue;
        _expFitGateProbeT[n.expiry] = nowProbe;
        _blackPricer->setATMVolReseed(n.expiry, n.refAtmMedianIv);
        _needsRefresh = true;
        WTSLogger::log_by_cat("om_fit", LL_WARN,
            "AsyncVolFitter exp={} gate-reject re-anchor probe: anchor {:.4f} -> "
            "ref {:.4f} (refN={})",
            n.expiry, n.atmVol, n.refAtmMedianIv, n.refAtmCount);
    }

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
    if (!ed) return;
    // 2026-12-16: feed the unified fit-gate reason (session/drought latch).
    if (!ready) {
        const char* r = (reason && strstr(reason, "insufficient")) ? "drought"
                      : (reason && strstr(reason, "session")) ? "session_open"
                      : (reason && *reason ? reason : "session_open");
        ed->setFitBlockReason(r);
    } else if (ed->isCurvesReady()) {
        ed->setFitBlockReason("");
    } else {
        ed->setFitBlockReason("curve_pending");
    }
    if (ed->isFitReady() == ready) return;   // log transitions only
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

// 2026-12-16: per-leg age breakdown emitted once on stale entry so SimNow
// quiet-feed gaps vs a single dead leg are distinguishable in om_recovery.
std::string HftOptionStrategy::describeMarketStaleness(uint64_t nowMs) const {
    if (!_grid) return "no grid";
    std::string out;
    if (auto fe = _grid->frontExpiry()) {
        const uint64_t ts = fe->underlyingUpdateTime();
        const uint64_t age = (ts == 0 || nowMs < ts) ? 0 : (nowMs - ts);
        out += fmt::format("frontUndAge={}ms", age);
    }
    if (!_grid->hasFreshOptionMarket(nowMs))
        out += " optFeedStale=1";
    if (_otg) {
        for (const auto& pair : _otg->getAllUnderlyingTradingData()) {
            const auto& utd = pair.second;
            if (utd && utd->isActive() &&
                !utd->isMarketFresh(nowMs, _marketStaleTimeoutMs)) {
                const uint64_t ts = utd->getMarketUpdateTime();
                const uint64_t age = (ts == 0 || nowMs < ts) ? 0 : (nowMs - ts);
                out += fmt::format(" utdStale={}:{}ms", pair.first, age);
            }
        }
    }
    return out.empty() ? "unknown" : out;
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
// P3 实盘对账: wire the PositionGuard discrepancy callback — a position
// divergence (missed/ghost fill vs the broker book) gates trading and logs
// om_risk already; this surfaces it on the UI alert channel too so ops sees
// it without ssh-ing into log files.
void HftOptionStrategy::wirePositionGuardAlert(const std::string& code,
                                               const wt_option::PositionGuardPtr& guard)
{
    if (!guard) return;
    guard->setDiscrepancyCallback(
        [this, code](const std::string& /*tag*/, int32_t diff) {
            WTSLogger::log_by_cat("om_recovery", LL_ERROR,
                "PositionGuard discrepancy: {} diff={} (internal vs broker)",
                code, diff);
            pushUiAlert(2, fmt::format("Position discrepancy: {} diff={:+d}", code, diff));
        });
}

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
        _paramReg.addEntry({name, lo, hi, false, true, nullptr,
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
    _paramReg.addEntry({"max_tps", 1, 10000, false, true, nullptr,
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
        _paramReg.addEntry({name, lo, hi, true, true, field,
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
        bool matched = _paramReg.applyParamRange(base, lo, hi);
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
    // §3.1: lookup delegated to the ParamRegistry component.
    return _paramReg.find(key, exp);
}

void HftOptionStrategy::appendParamAudit(const std::string& key, double oldV, double newV)
{
    // §3.1 increment 1c: delegated to the ParamRegistry component.
    _paramReg.appendParamAudit(key, oldV, newV);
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
    if (!_pricerBundle.mmDriver) return;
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

    // Phase A (2026-12-10): value-object batch push — exact same setter
    // order inside CompositeOptionPricer::applyExpiryParams (zero behavior
    // change; preserves cold stock defaults → explicit spread/pos overrides).
    wt_option::ExpiryParams ep;
    ep.deltaMin = dMin; ep.deltaMax = dMax;
    ep.sprdFwd = sprdFwd; ep.sprdAtm = sprdAtm; ep.sprdCorr = sprdCorr; ep.sprdFut = sprdFut;
    ep.maxQsize = qsize; ep.maxPosStk = posStk; ep.maxPosOpt = posOpt;
    // max_pos_fut: config-only (no hot param) — wired to the erc here
    ep.maxPosFut = ec.max_pos_fut;
    ep.minQuoteQty = ec.min_quote_qty;
    ep.autoClose = autoClose;
    ep.closePosThresh = static_cast<int32_t>(ec.close_pos_thresh);
    ep.targDelta = targD; ep.targVega = targV;
    _pricerBundle.paramsSink->applyExpiryParams(exp, ep, /*createIfMissing=*/enableIt);
}

// ============================================================================
// Batch 3 (§D-3): PARAMRESET,<key> — the symmetric undo of SETPARAM.  Drops
// the hot override (map erase + json key drop) and re-pushes the config
// default through applyHotParams.  v3 持久语义下的配套恢复动作：没有它，
// 一个 config 等值的热调键会永远遮蔽 config（改 config 无效）。
// ============================================================================
bool HftOptionStrategy::resetHotParam(const std::string& key, std::string& err)
{
    // §3.1 increment 1c: delegated to the ParamRegistry component; the
    // strategy-side effects (hot-update pending, UI alert) are injected.
    return _paramReg.resetHotParam(key, err, _curSessionDate,
        [this]() { _hotUpdatePending.store(true, std::memory_order_release); },
        [this](uint8_t lvl, const std::string& msg) { pushUiAlert(lvl, msg); });
}

// ============================================================================
// P1 batch-5.4: hot-param persistence (see header comment).
// Batch 3 (§D-3/§E): the file is now v2 ({"v","ts","by"} per key, decode
// tolerates v1 bare numbers) — every persisted value carries WHERE/WHEN it
// was set, and PARAMRESET can drop a single key from the full rewrite.
// ============================================================================
void HftOptionStrategy::persistHotParam(const std::string& key, double value) {
    // §3.1 increment 1b: delegated to the ParamRegistry component.
    _paramReg.persistHotParam(key, value, _curSessionDate);
}

void HftOptionStrategy::writeHotParams(bool dropKey, const std::string& dropKeyName) {
    // §3.1 increment 1b: delegated to the ParamRegistry component.
    _paramReg.writeHotParams(_curSessionDate, dropKey, dropKeyName);
}

void HftOptionStrategy::persistHotParamsForSession() {
    // §3.1 increment 1b: delegated to the ParamRegistry component.
    _paramReg.persistHotParamsForSession(_curSessionDate);
}

size_t HftOptionStrategy::replayHotParams() {
    // §3.1 increment 1b: delegated to the ParamRegistry component; the
    // strategy-specific replay actions (expiry pruning, the setHotParam
    // routing through the same hooks the UI SETPARAM uses) are injected.
    return _paramReg.replayHotParams(
        [this](const std::string& month) { return isExpiredExpiryMonth(month); },
        [this](const std::string& key, double value, std::string& err) {
            return _cmdHandlers.setHotParam(key, value, err);
        });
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
    if (!_pricerBundle.mmDriver) return false;

    if (enable) {
        // Batch 2 (P0-1): one canonical hot-aware push — a quoting toggle
        // must not silently reset operator-tuned values (the old path called
        // enableExpiry with config values, whose unconditional sprd reset
        // wiped hot sprd_* while the UI echo kept showing them).
        pushExpiryHotAware(exp, /*enableIt=*/true);
    } else {
        _pricerBundle.paramsSink->setExpiryEnabled(exp, false);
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
        // 2026-12-10: auto re-enabled — QM_AUTO is the pricer state machine's
        // rest state ("follow the machine"); after a manual close/off the
        // operator must be able to hand the contract back.  str2qmode
        // supports it; flat stays excluded (no pricer FLAT branch in this port).
        if (mode != "on" && mode != "off" && mode != "close" && mode != "auto") {
            err = "QMODE needs <on|off|close|auto>";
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
    hooks.setHotParam = [this](const std::string& key, double value, std::string& err) -> bool {
        // §3.1 increment 1d: the SETPARAM route lives in the ParamRegistry
        // component; the strategy injects its side-effecting dependencies
        // (expiry config, sanity, UI alert, hot-update pending, futures tick).
        wt_option::ParamRegistry::SetParamHooks H;
        H.expiryConfigured = [this](uint32_t exp) { return _expiryConfigs.count(exp) > 0; };
        H.minQuoteQty = [this](uint32_t exp) {
            auto it = _expiryConfigs.find(exp);
            return it != _expiryConfigs.end() ? it->second.min_quote_qty : 0.0;
        };
        H.sanityMsg = [this](const wt_option::ParamRegistry::ParamDesc& d, uint32_t exp, double v) {
            return hotParamSanityMsg(d, exp, v);
        };
        H.futuresTick = [this](uint32_t exp) { return futuresPriceTick(exp); };
        H.onParamChanged = [this]() { _hotUpdatePending.store(true, std::memory_order_release); };
        H.uiAlert = [this](uint8_t lvl, const std::string& msg) { pushUiAlert(lvl, msg); };
        H.sessionDate = _curSessionDate;
        return _paramReg.setHotParam(key, value, err, H);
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
    // 2026-12-08 (RESUME latch-clear fix): the UI RESUME verb shares the
    // latch-clearing semantics of the hot-param command==3 path.
    hooks.clearPanicLatch = [this]() {
        if (_pricerBundle.panicLatch) _pricerBundle.panicLatch->clearPanicLatch();
        if (_fillPriceChecker) _fillPriceChecker->clearPanic();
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
        // 2026-12-08 (operator cancel-all covers futures): B12 keeps futures
        // live in AUTOMATIC cancel-only passes (they are the hedge leg), but
        // an explicit operator cancel-all must pull the futures quotes too —
        // force-cancel every futures OQM by direct staging.
        if (_otg) {
            for (const auto& kv : _otg->getAllUnderlyingTradingData()) {
                auto utd = kv.second;
                if (utd) n += static_cast<uint32_t>(std::max(0, utd->updateOrders(true)));
            }
        }
        // Belt-and-braces: per-localid cancels for anything with an issued
        // id the OQM staging did not own (e.g. DeltaHedger orders, sweep
        // survivors).  A FAILED per-id cancel (returns false — order not
        // known to the trader layer, e.g. a CTP-rejected insert) counts as 0
        // but leaves the sweep below as the catch-all.
        for (const auto& kv : _orderRegistry.orders()) {
            const auto& rec = kv.second;
            if (rec.done || rec.rejected) continue;
            if (executeCancel(kv.first)) ++n;
        }
        // Last-resort exchange-wide sweep when per-id cancels all failed
        // (e.g. registry records whose inserts were rejected field-level and
        // never terminalised — observed 2026-12-07 23:24 SHFE.cu.2702).
        if (n == 0 && _ctx) {
            const OrderIDs swept = _ctx->stra_cancel_all("");
            n += static_cast<uint32_t>(swept.size());
            if (!swept.empty())
                WTSLogger::log_by_cat("om_cmd", LL_INFO,
                    "UI CANCELALL: per-id cancels failed — exchange-wide sweep issued {}",
                    swept.size());
        }
        WTSLogger::log_by_cat("om_cmd", LL_INFO,
            "UI CANCELALL: {} cancels issued (incl. futures legs)", n);
        return n;
    };
    // P4: RFQRESPOND,<rfqKey> / RFQIGNORE,<rfqKey>（readonly:false 由 UiBridge 硬门禁保证）
    hooks.rfqRespond = [this](const std::string& key, std::string& err) {
        return handleRfqCommand(key, false, err);
    };
    hooks.rfqIgnore = [this](const std::string& key, std::string& err) {
        return handleRfqCommand(key, true, err);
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
            // 2026-12-10: auto re-enabled (see setQModeAll note — rest state
            // hand-back after manual close/off).  flat excluded (no pricer
            // FLAT branch).
            if (mode != "on" && mode != "off" && mode != "close" && mode != "auto") {
                err = "mode needs on|off|close|auto"; return false;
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

    // 2026-12-09 (batch-3 follow-up): futures UTD QuoteMode toggle —
    // FUTQMODE,<code|ALL>,<on|off>.  Semantics mirror the global
    // enableAll/disableAll UTD path exactly (active + QuoteMode together):
    // on  → setActive(true)  + QM_ON  (explicit opt-in, quoting resumes)
    // off → setActive(false) + QM_OFF (pricer computeOurMarketsFuture gates
    //       on isActive, so this actually stops futures quoting; QM_OFF is
    //       the persisted state bit echoed in the UI)
    _cmdBus.registerCommand("FUTQMODE",
        [this](const std::vector<std::string>& args, std::string& err) {
            if (args.size() < 3) { err = "FUTQMODE needs <code|ALL>,<on|off>"; return false; }
            const std::string& code = args[1];
            const std::string& mode = args[2];
            if (mode != "on" && mode != "off") { err = "mode needs on|off"; return false; }
            if (!_otg) { err = "not initialized"; return false; }
            const bool on = (mode == "on");
            int n = 0;
            for (auto& kv : _otg->getAllUnderlyingTradingData()) {
                auto utd = kv.second;
                if (!utd) continue;
                if (code != "ALL" && kv.first != code) continue;
                utd->setActive(on);
                utd->setQuoteMode(on ? wt_option::QuoteMode::QM_ON : wt_option::QuoteMode::QM_OFF);
                ++n;
            }
            WTSLogger::log_by_cat("om_cmd", LL_INFO,
                "FUTQMODE: {} {} applied to {} underliers", code, mode, n);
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
    // §3.1 step 3: delegated to the HedgeController component.
    auto c = buildHedgeCtx();
    return _hedgeController.resolveDeltaPerLot(c);
}

// ============================================================================
// Level-triggered quotable-zone query (B4).  Pure function — see header for
// the contract.  curSec is mapped into each section's own timeline (adding
// 86400 to early-morning seconds for cross-midnight sections) so open-lag and
// close-lead compare correctly around midnight.
// ============================================================================
// ============================================================================
// P1-4 (2026-12-20): all-expiries-silent watchdog
// ============================================================================
void HftOptionStrategy::checkAllExpiriesSilent(double now)
{
    // Outside a quotable zone "nobody quotes" is correct; a deliberate stop
    // (Disabled / Panic / SessionStopped / Recovering) is not an incident.
    if (!_grid || _secSecs.empty() || _curSessionDate == 0) return;
    const uint32_t curSec = static_cast<uint32_t>(std::fmod(now, 86400.0));
    if (!isInQuotableZone(curSec, _secSecs, _stopLeadSeconds, _resumeLagSeconds)
        || _tstate.type != wt_option::TradingStateType::Normal) {
        _allSilentSince = 0.0;
        return;
    }

    size_t total = 0, live = 0;
    for (const auto& [exp, ed] : _grid->expiries()) {
        if (!ed) continue;
        ++total;
        auto ecIt = _expiryConfigs.find(exp);
        const bool cfgEnabled = ecIt != _expiryConfigs.end() && ecIt->second.enable;
        if (cfgEnabled && ed->isCurvesReady()) ++live;
    }
    if (!isChainSilent(total, live)) {
        _allSilentSince = 0.0;
        _allSilentAlertT = 0.0;
        return;
    }
    if (!silentAlertDue(now, _allSilentSince, _allSilentAlertT)) return;

    WTSLogger::log_by_cat("om_recovery", LL_WARN,
        "ALL {} expiries silent for {:.0f}s (none config-enabled + curvesReady) "
        "inside a quotable zone — EXPIRYENABLE is a HOT switch and does NOT "
        "survive a restart; check the enabled months and the vol-fit gate",
        total, now - _allSilentSince);
    pushUiAlert(2, fmt::format(
        "ALL {} expiries silent {:.0f}s — check EXPIRYENABLE (not persistent across "
        "restart) and the vol-fit gate", total, now - _allSilentSince));
}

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
    // §3.1 step 3: delegated to the HedgeController component.
    auto c = buildHedgeCtx();
    _hedgeController.disarmCloseFlatten(c);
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
    // §3.1 step 3: delegated to the HedgeController component; the session
    // sections are converted to seconds-of-day pairs here.
    _closeSectionEndsComputed = true;
    std::vector<std::pair<uint32_t, uint32_t>> sections;
    if (_sessionInfo) {
        for (const auto& sec : _sessionInfo->getTradingSections()) {
            uint32_t s = (sec.first_raw / 100) * 3600 + (sec.first_raw % 100) * 60;
            uint32_t e = (sec.second_raw / 100) * 3600 + (sec.second_raw % 100) * 60;
            sections.emplace_back(s, e);
        }
    }
    auto c = buildHedgeCtx();
    _hedgeController.computeCloseSectionEnds(sections, c);
}

// ============================================================================
// §3.1 step 3: build the HedgeController Ctx — config/state by value, data and
// writebacks via callbacks (behavior-preserving).
// ============================================================================
wt_option::HedgeController::Ctx HftOptionStrategy::buildHedgeCtx()
{
    namespace wt = wt_option;
    wt::HedgeController::Ctx c;
    c.deltaHedgeEnable = _deltaHedgeEnable;
    c.hedgeCfg = _hedgeCfg;
    c.primaryHedgeCode = _primaryHedgeCode;
    c.hedgeLegs = _hedgeLegs;
    c.sharedHedgeCode = _sharedHedgeCode;
    c.hedgeBailPgn = _hedgeBailPgn;
    c.hedgeBailThreshold = _hedgeBailThreshold;
    c.closeFlattenActive = _closeFlattenActive;
    c.flattenAggrTicks = _flattenAggrTicks;
    c.portfolioDelta = [this]() { return _risk ? _risk->getPortfolioDelta() : 0.0; };
    c.expiryNetDelta = [this](uint32_t exp) {
        auto eg = _risk ? _risk->getExpiryGreeks(exp) : nullptr;
        if (!eg) return 0.0;
        // v3: net the per-expiry target (same anchor as the L3 shift).
        auto t = _hotTargDelta.find(exp);
        return eg->totalDelta() - (t != _hotTargDelta.end() ? t->second : 0.0);
    };
    c.portfolioTargDelta = [this]() {
        double targ = 0.0;
        for (const auto& [exp, tv] : _hotTargDelta) {
            auto ecIt = _expiryConfigs.find(exp);
            if (ecIt != _expiryConfigs.end() && ecIt->second.enable) targ += tv;
        }
        return targ;
    };
    c.riskTolDelta = [this]() { return _pricerBundle.mmDriver ? _pricerBundle.mmDriver->riskTolDelta() : 10.0; };
    c.underlying = [this](const std::string& code) {
        wt::HedgeController::UnderlyingData ud;
        if (_otg) {
            auto utd = _otg->getUnderlyingTradingData(code);
            if (utd) {
                ud.bid = utd->getBid();
                ud.ask = utd->getAsk();
                ud.mid = utd->getMid();
                ud.tick = utd->getTickSize();
                ud.contractSize = utd->getContractSize();
            }
        }
        return ud;
    };
    c.comminfoVolScale = [this](const std::string& code) {
        if (!_ctx || code.empty()) return 0.0;
        auto ci = CodeHelper::extractStdCode(code.c_str(), nullptr);
        std::string prodKey = fmt::format("{}.{}", ci._exchg, ci._product);
        WTSCommodityInfo* cinfo = _ctx->stra_get_comminfo(prodKey.c_str());
        return (cinfo && cinfo->getVolScale() > 0) ? cinfo->getVolScale() : 0.0;
    };
    c.coord = &_hedgeCoord;
    c.setDeltaPerLot = [this](double v) { _hedgeCfg.deltaPerLot = v; };
    c.setCloseFlattenActive = [this](bool v) { _closeFlattenActive = v; };
    c.setCloseSectionEnds = [this](const std::set<uint32_t>& ends) { _closeSectionEnds = ends; };
    c.executeCancel = [this](uint32_t id) { return executeCancel(id); };
    c.lotWarned = [this]() { return _deltaHedgeLotWarned; };
    c.markLotWarned = [this]() { _deltaHedgeLotWarned = true; };
    return c;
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
    // §3.1 step 3: delegated to the HedgeController component.
    auto c = buildHedgeCtx();
    _hedgeController.checkDeltaHedge(nowSec, c);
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
    if (_pricerBundle.mmDriver) {
        // Alpha architecture (alpha-dimension-design-revision-20261204.md):
        // fallback wgt_* hot-apply ONLY in legacy mode.  In signals/off mode
        // these weights are a dead config surface; applying them anyway was
        // the 12-04 config trap (top-level wgt_* vs signals.alpha[].weight).
        // Phase A (2026-12-10): merge all global hot values into ONE value
        // object, then push via CompositeOptionPricer::applyHotParams.
        wt_option::CompositeHotParams hp;
        const double gvw = hotVal(_hot.volcurve_weight, _volcurveWeight);
        const double sb = hotVal(_hot.sticky_base, _sticky_base);
        const double irr = hotVal(_hot.improve_retreat_ratio, _improve_retreat);
        const int32_t tst = static_cast<int32_t>(hotVal(_hot.trade_shock_ticks, _tradeShockTicks));
        hp.gvvWeightDefault = gvw;
        hp.stickyBase = sb;
        hp.improveRetreatRatio = irr;
        hp.tradeShockTicks = tst;
        hp.riskShiftDistortDelta = hotVal(_hot.risk_shift_distort_delta, _riskShiftDistortDelta);
        hp.riskShiftMaxDelta     = hotVal(_hot.risk_shift_max_delta, _riskShiftMaxDelta);
        hp.riskShiftDistortVega  = hotVal(_hot.risk_shift_distort_vega, _riskShiftDistortVega);
        hp.riskShiftMaxVega      = hotVal(_hot.risk_shift_max_vega, _riskShiftMaxVega);
        hp.riskShrinkStart       = hotVal(_hot.risk_shrink_start, _riskShrinkStart);
        hp.riskShiftDistortVegaVol = hotVal(_hot.risk_shift_distort_vega_vol, _riskShiftDistortVegaVol);
        hp.riskShiftMaxVegaVol     = hotVal(_hot.risk_shift_max_vega_vol, _riskShiftMaxVegaVol);

        if (_pricerBundle.mmDriver->effectiveAlphaMode() == wt_option::AlphaMode::Legacy) {
            hp.hasLegacyAlphaWeights = true;
            hp.wgtVegaflow     = hotVal(_hot.wgt_vegaflow, _wgt_vegaflow);
            hp.wgtFrontfutSkew = hotVal(_hot.wgt_frontfut_skew, _wgt_frontfut_skew);
            hp.wgtDeltaflow    = hotVal(_hot.wgt_deltaflow, _wgt_deltaflow);
            hp.wgtAtmsig       = hotVal(_hot.wgt_atmsig, _wgt_atmsig);
            hp.wgtRollema      = hotVal(_hot.wgt_rollema, _wgt_rollema);
            _wgt_vegaflow = hp.wgtVegaflow;
            _wgt_frontfut_skew = hp.wgtFrontfutSkew;
            _wgt_deltaflow = hp.wgtDeltaflow;
            _wgt_atmsig = hp.wgtAtmsig;
            _wgt_rollema = hp.wgtRollema;
        } else if (!_alphaFallbackSkipLogged) {
            _alphaFallbackSkipLogged = true;
            WTSLogger::log_by_cat("om_cmd", LL_INFO,
                "applyHotParams: fallback alpha weights (wgt_*) skipped — "
                "alpha.mode={} (only legacy mode consumes them)",
                wt_option::alphaModeName(_pricerBundle.mmDriver->effectiveAlphaMode()));
        }
        _pricerBundle.mmDriver->applyHotParams(hp);

        _volcurveWeight = gvw;
        _sticky_base = sb;
        _improve_retreat = irr;
        _tradeShockTicks = tst;
        _riskShiftDistortDelta = hp.riskShiftDistortDelta;
        _riskShiftMaxDelta = hp.riskShiftMaxDelta;
        _riskShiftDistortVega = hp.riskShiftDistortVega;
        _riskShiftMaxVega = hp.riskShiftMaxVega;
        _riskShrinkStart = hp.riskShrinkStart;
        _riskShiftDistortVegaVol = hp.riskShiftDistortVegaVol;
        _riskShiftMaxVegaVol = hp.riskShiftMaxVegaVol;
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
            wt_option::alphaModeName(_pricerBundle.mmDriver->effectiveAlphaMode()),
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
                // 12-07: and the session-long PnlLimit latch + pricer blackout
                // timer — without it the latched signal re-forced Panic the
                // same second (observed twice: resume → Panic within 1s).
                // Genuine re-breach re-panics on the next batch.
                if (_pricerBundle.panicLatch) _pricerBundle.panicLatch->clearPanicLatch();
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
        // P2 (2026-12-12): renamed from `cmd` — it shadowed the int32_t hot
        // command code declared earlier in this function.
        std::string manualCmd(_hot.manual_order);
        // Parse: "B,code,price,qty" / "S,code,price,qty" / "C,code"
        std::vector<std::string> tokens;
        size_t start = 0, end;
        while ((end = manualCmd.find(',', start)) != std::string::npos) {
            tokens.push_back(manualCmd.substr(start, end - start));
            start = end + 1;
        }
        tokens.push_back(manualCmd.substr(start));

        // R9: structured dispatch via the command bus (ORDER/CANCEL/STOP/...)
        std::string err;
        if (!_cmdBus.dispatch(manualCmd, err)) {
            WTSLogger::log_by_cat("om_cmd", LL_WARN,
                "CommandBus rejected '{}': {}", manualCmd, err);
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
void HftOptionStrategy::collectOqmStuckStats(double nowSec,
    uint32_t& stuckContracts, uint32_t& pendingOrders, double& maxStuckSec,
    std::string& codes) const
{
    stuckContracts = 0;
    pendingOrders = 0;
    maxStuckSec = 0.0;
    codes.clear();
    std::set<const wt_option::OptionQuoteManager*> seen;
    auto visit = [&](const std::shared_ptr<wt_option::OptionQuoteManager>& qm) {
        if (!qm) return;
        const auto* raw = qm.get();
        if (!seen.insert(raw).second) return;
        pendingOrders += qm->cancelPendingCount();
        if (qm->isCancelStuck()) {
            ++stuckContracts;
            const double since = qm->getCancelStuckSince();
            if (since > 0 && nowSec > since)
                maxStuckSec = std::max(maxStuckSec, nowSec - since);
            if (codes.size() < 120) {
                if (!codes.empty()) codes += ",";
                codes += qm->getCode();
            }
        }
    };
    if (_grid) {
        for (const auto& od : _grid->getAllOptions()) {
            if (!od) continue;
            auto otd = od->getTradingData();
            if (otd) visit(otd->getQuoteManager());
        }
    }
    if (_otg) {
        for (const auto& kv : _otg->getAllUnderlyingTradingData()) {
            if (kv.second) visit(kv.second->getQuoteManager());
        }
    }
}

void HftOptionStrategy::buildUiSnapshot(wt_option::UiSnapshotView& v)
{
    using namespace wt_option;

    v.seq = _batchCount;
    v.tsWallMs = UiBridge::wallMsNow();

    // P4: RFQ 逐笔快照（上限 200）与做市义务聚合
    {
        const uint64_t nowMs = UiBridge::wallMsNow();
        // 每条记录 remainMs 用其自身 e.windowMs（与账本 onTimeTotal 判定同一字段，严格同源）
        // P4.1 (F4/F8): 计数取账本当日单调累计，不受 4096 完成环覆盖影响
        v.rfqObligation.received = static_cast<uint32_t>(_rfqLedger.receivedTotal());
        v.rfqObligation.answered = static_cast<uint32_t>(_rfqLedger.sentTotal());
        v.rfqObligation.onTime = static_cast<uint32_t>(_rfqLedger.onTimeTotal());
        v.rfqObligation.warnMs = _optionOqmCfg.rfq_warn_ms;
        v.rfqObligation.expired = static_cast<uint32_t>(_rfqLedger.expiredTotal());
        v.rfqObligation.rejected = static_cast<uint32_t>(_rfqLedger.rejectedTotal());
        v.rfqObligation.blocked = static_cast<uint32_t>(_rfqLedger.blockedTotal());

        auto entries = _rfqLedger.snapshot(4096);
        std::vector<double> latencies;
        for (const auto& e : entries) {
            if (e.sentMs > 0) {
                const double lat = static_cast<double>(e.sentMs - e.recvMs);
                latencies.push_back(lat);
            }
            const bool terminal = isRfqTerminalState(e.state);
            if (v.rfqs.size() < 200) {
                UiSnapshotView::UiRfqView rv;
                rv.rfqKey = e.rfqKey;
                rv.rfqId = e.info.rfqId;
                rv.stdCode = e.info.stdCode;
                rv.state = rfqStateName(e.state);
                rv.reason = e.reason;
                rv.direct = e.info.direct;
                rv.recvMs = e.recvMs;
                rv.waitMs = terminal ? (e.doneMs > e.recvMs ? e.doneMs - e.recvMs : 0)
                                     : (nowMs > e.recvMs ? nowMs - e.recvMs : 0);
                rv.remainMs = static_cast<int64_t>(e.windowMs) - static_cast<int64_t>(rv.waitMs);
                rv.bidLocalId = e.bidLocalId;
                rv.askLocalId = e.askLocalId;
                rv.bidPrice = e.bidPrice;
                rv.askPrice = e.askPrice;
                rv.bidQty = e.bidQty;
                rv.askQty = e.askQty;
                v.rfqs.push_back(std::move(rv));
            }
        }
        if (v.rfqObligation.received > 0) {
            v.rfqObligation.responseRate = static_cast<double>(v.rfqObligation.answered) / v.rfqObligation.received;
            v.rfqObligation.onTimeRate = static_cast<double>(v.rfqObligation.onTime) / v.rfqObligation.received;
        }
        if (!latencies.empty()) {
            std::sort(latencies.begin(), latencies.end());
            auto pct = [&](double p) {
                const size_t idx = std::min(latencies.size() - 1,
                    static_cast<size_t>(std::ceil(p * latencies.size())) - 1);
                return latencies[idx];
            };
            v.rfqObligation.p50Ms = pct(0.50);
            v.rfqObligation.p95Ms = pct(0.95);
        }
        std::set<const OptionQuoteManager*> seenQm;
        auto countQm = [&](const std::shared_ptr<OptionQuoteManager>& qm) {
            if (!qm || !seenQm.insert(qm.get()).second) return;
            if (qm->hasActiveRfqPair()) ++v.rfqObligation.rfqActivePairs;
            else if (qm->getCurrentMarket().getBestBid().sz() > 0 && qm->getCurrentMarket().getBestAsk().sz() > 0)
                ++v.rfqObligation.continuousPairs;
        };
        if (_grid) {
            for (const auto& od : _grid->getAllOptions())
                if (od && od->getTradingData()) countQm(od->getTradingData()->getQuoteManager());
        }
        if (_otg) {
            for (const auto& kv : _otg->getAllUnderlyingTradingData())
                countQm(kv.second ? kv.second->getQuoteManager() : nullptr);
        }
    }

    v.hedgeDeltaThreshold = _hedgeCfg.thresholdDelta;   // P1 batch-5.1
    v.stateType = toString(_tstate.type);
    v.stateReason = _tstate.reason;
    v.channelReady = _tstate.channelReady;
    v.underlyingReady = _tstate.underlyingReady;
    v.enabled = _tstate.enabledFlag();
    v.panicked = _tstate.panickedFlag();
    v.tdate = _curSessionDate;

    // Step 4: active component observability (read-only)
    v.pricerType = _pricerType;
    if (_pricerBundle.mmDriver) {
        for (const auto& s : _pricerBundle.mmDriver->getAlphaSignals()) {
            if (s) v.signals.push_back({"alpha", s->getName(), s->getWeight(),
                                        s->isOK(), wt_option::signalHealthName(s->health())});
        }
        for (const auto& s : _pricerBundle.mmDriver->getRiskSignals()) {
            if (s) v.signals.push_back({"risk", s->getName(), 0.0,
                                        s->isOK(), wt_option::signalHealthName(s->health())});
        }
    }
    if (auto pred = _signalHost.dirPredictor()) {
        const double nowSec = _timeService.nowSeconds(_ctx);
        const auto fc = pred->forecast(nowSec);
        v.hasPredictor = true;
        v.predictorType = pred->getName();
        v.predReady = fc.ready;
        v.predBps = fc.expected_move_bps;
        v.predConf = fc.confidence;
        v.predNoiseBps = pred->diagNoiseBps();
        v.predState = fc.ready ? "ready" : "warmup";
    }
    // T4.2: load_error outranks the forecast state — a predictor that failed
    // to init must never display as "off"/"warmup" (it was CONFIGURED).
    if (!_signalHost.dirPredictorLoadError().empty())
        v.predState = "load_error";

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
    const double seedFallbackPnl = pendingCheckpointFallbackPnl();
    cur += seedFallbackPnl;
    realized += seedFallbackPnl;
    v.hasPnl = true;
    v.pnlCur = cur;
    v.pnlRealized = realized;
    v.pnlTurnover = turnover;

    // Risk / limits
    v.limitsBreached = _limitsBreached.load(std::memory_order_relaxed);
    // 2026-11-25 follow-up: expose worst exposure/limit ratio to the UI.
    v.riskSeverity = _riskSeverity.load(std::memory_order_relaxed);
    // §1.3: risk-source registry panel
    for (const auto& s : _riskSources.sources()) {
        wt_option::UiSnapshotView::RiskSourceView rv;
        rv.name = s.name;
        rv.severity = s.severity;
        rv.line = s.line;
        v.riskSources.push_back(std::move(rv));
    }
    v.tpsMax = _maxTPS;
    v.tps = _ctg ? _ctg->getTransactionCount() : 0;
    // P0-3: order-journal reconcile counters (expected-live is reloaded at
    // each session begin; known/unknown accumulate as broker events arrive).
    v.reconcileExpectedLive = static_cast<uint32_t>(_journalLiveExpected.size());
    v.reconcileKnownSurvivor = _knownSurvivorCount;
    v.reconcileUnknownLive = _unknownLiveCount;
    // T5.5 (remediation): surface suspect checkpoint PnL contracts.
    v.pnlUnreconciled = static_cast<uint32_t>(_pnlUnreconciled.size());
    v.pnlDowntimeSuspect = static_cast<uint32_t>(_pnlDowntimeSuspect.size());   // Ch.19 #5
    // 2026-12-17 P0: PnL seed-gate observability (never silently blind/degraded)
    v.riskSeedPending = pnlSeedPendingCount();
    v.riskSeedTimedOut = static_cast<uint32_t>(_pnlSeedTimedOut.size());
    v.pnlDegraded = !_pnlSeedTimedOut.empty();
    v.greeksDegraded = pnlSeedGreeksDegraded();
    // P1/UI-1: PositionGuard health aggregate (per-contract guards).
    v.guardTotal = static_cast<uint32_t>(_positionGuards.size());
    uint32_t notOk = 0;
    for (const auto& kv : _positionGuards)
        if (kv.second && !kv.second->isOK()) ++notOk;
    v.guardNotOk = notOk;
    // 2026-12-17: OQM freeze/cancel-stuck observability (freeze is fail-safe;
    // no automatic query/unfreeze — operator sees stuck contracts in UI).
    {
        const double nowStuck = _ctx ? _timeService.nowSeconds(_ctx) : 0.0;
        collectOqmStuckStats(nowStuck, v.oqmCancelStuck, v.oqmCancelPending,
                             v.oqmStuckMaxSec, v.oqmStuckCodes);
        if (v.oqmCancelStuck > 0 && nowStuck - _lastOqmStuckAlertSec >= 60.0) {
            _lastOqmStuckAlertSec = nowStuck;
            pushUiAlert(2, fmt::format(
                "OQM cancel stuck: {} contract(s) frozen, {} pending cancel(s), max {:.0f}s [{}]",
                v.oqmCancelStuck, v.oqmCancelPending, v.oqmStuckMaxSec, v.oqmStuckCodes));
        }
    }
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
    // Direction-model accuracy into the UI (the legacy naive 1s EMA predictor
    // that used to feed pred.* was removed in the 2026-12-12 signal audit;
    // pred.* now reflects the real SignalHost DirectionPredictor, matching
    // dirPred*).
    v.predResolved = _dirPredEvaluator.resolvedCount();
    v.predHitRate = _dirPredEvaluator.hitRate();
    v.predMae = _dirPredEvaluator.meanAbsError();
    v.scanResolved = _predEvaluator.scanResolvedCount();
    // §2.7: direction-predictor calibration metrics
    v.dirPredResolved = _dirPredEvaluator.resolvedCount();
    v.dirPredHitRate = _dirPredEvaluator.hitRate();
    v.dirPredMae = _dirPredEvaluator.meanAbsError();
    // §1.5: MM metrics
    v.mmFillCount = _mmMetrics.fillCount();
    v.mmMarkout5sBps = _mmMetrics.markout5sBps();
    v.mmMarkout30sBps = _mmMetrics.markout30sBps();
    v.mmFillQualityBps = _mmMetrics.fillQualityBps();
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
    v.eventSeq = _uiBridge ? _uiBridge->eventSeq() : 0;
    // §2.10 落点 A: five-exit telemetry watermarks (bus seq + emission age)
    {
        const uint64_t nowMs = wt_option::TelemetryBus::wallMs();
        for (const auto& [ch, w] : wt_option::TelemetryBus::watermarks()) {
            wt_option::UiSnapshotView::TelemetryChannel tc;
            tc.channel = ch;
            tc.seq = w.seq;
            tc.count = w.count;
            tc.ageMs = nowMs > w.wallMs ? nowMs - w.wallMs : 0;
            v.telemetry.push_back(std::move(tc));
        }
    }

    // Expiries (peek-only risk reads: never lazy-create expiry aggregates)
    if (_grid && _pricerBundle.compute) {
        for (const auto& kv : _grid->expiries()) {
            const ExpiryData* ed = kv.second.get();
            if (!ed) continue;
            const double atmVol = _pricerBundle.compute->getATMVol(kv.first);
            const double atmSprd = _pricerBundle.compute->getATMVolSprd(kv.first);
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
    for (const auto& pd : _paramReg.entries()) {
        if (pd.perExpiry) continue;
        v.pValues[pd.base] = pd.read(0);
        v.pSchema.push_back({pd.base, pd.min, pd.max, pd.perExpiry, pd.expField});
    }
    for (const auto& pd : _paramReg.entries()) {
        if (!pd.perExpiry) continue;
        v.pSchema.push_back({pd.base, pd.min, pd.max, pd.perExpiry, pd.expField});
    }
    // Batch 3 (§E): config baselines (diff badge) + provenance stamps
    // ("which operator value is live, since when, via which channel").
    // Per-expiry defaults use the "base:expiry" compound key for every
    // configured expiry the UI can select.
    for (const auto& pd : _paramReg.entries()) {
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
    for (const auto& [k, s] : _paramReg.stamps())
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
            fv.t = f.timeWallSec;   // 2026-12-09: WALL epoch seconds — was
                                    // timeSim (seconds-of-day), which the UI
                                    // rendered as 1970-epoch times and whose
                                    // dedup key mismatched the live trade
                                    // event's wall time.  Replay-safety is
                                    // ceded deliberately: the operator wants
                                    // the real fill moment.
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
