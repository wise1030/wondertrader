/*!
 * \file OptionTradingGrid.cpp
 * \brief Trading object lifecycle manager implementation
 *
 * Migrated from quantbox optioncore/OptionTradingGrid.cc (530 lines).
 * Key method: onAddOption creates OTD + binds executors + binds RiskData.
 */
#include "OptionTradingGrid.h"

#include <array>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include "quote/OptionQuoteManager.h"
#include "risk/OptionRisk.h"
#include "data/OptionRiskData.h"
#include "data/OptionExpiryGreeks.h"
#include "IHftStraCtx.h"
#include "WTSContractInfo.hpp"
#include "CodeHelper.hpp"
#include "fmtlib.h"
#include "WTSLogger.h"

#include <fstream>

namespace wt_option {

OptionTradingGrid::OptionTradingGrid(OptionGridPtr grid)
    : m_spGrid(std::move(grid))
{
}

// ============================================================================
// IOptionGridListener — receives events from OptionGrid
// ============================================================================

void OptionTradingGrid::onAddOption(const OptionDataPtr& od)
{
    if (!od || od->getTradingData()) return;  // already created

    // 1. Create OTD
    auto otd = std::make_shared<OptionTradingData>();
    otd->init(od);
    m_tblOptionTradingData[od->getCode()] = otd;
    od->setTradingData(otd);

    // 2. Bind RiskData (if OptionRisk is set)
    if (m_spPositionRisk) {
        auto rd = m_spPositionRisk->get(od->getCode());
        // OTD uses position provider; RiskData binding happens via setPositionProvider
    }

    // B03 fix: inject static contract facts (tick size / multiplier) from the
    // option product's comm info. setupGrid has no IBaseDataMgr in live mode,
    // so OptionData starts with tickSize=1.0.  A live contract may also have a
    // legitimate 1.0 tick, so always prefer exchange metadata when available.
    // NOTE: must run BEFORE the OQM is created (it copies tick_size).
    WTSCommodityInfo* optionCommInfo = nullptr;
    if (m_hftCtx) {
        // Derive the commodity from the concrete option code.  This handles
        // CZCE call/put dual products correctly (SRC/SRP) and avoids relying on
        // the grid-level product string, which is only a coarse default.
        auto ci = CodeHelper::extractStdCode(od->getCode().c_str(), nullptr);
        std::string commKey = fmt::format("{}.{}", ci._exchg, ci._product);
        optionCommInfo = m_hftCtx->stra_get_comminfo(commKey.c_str());
        if (optionCommInfo) {
            if (optionCommInfo->getPriceTick() > 0)
                od->setTickSize(optionCommInfo->getPriceTick());
            if (optionCommInfo->getVolScale() > 0)
                od->setMultiplier(optionCommInfo->getVolScale());
        }
    }

    // Propagate late-arriving contract facts to components that cache them.
    if (m_spPositionRisk) {
        auto rd = m_spPositionRisk->get(od->getCode());
        if (rd)
            rd->setContractSize(od->getMultiplier());
    }
    otd->getPnlTracker()->setMultiplier(od->getMultiplier());

    // 3. Bind executors (wrap with code capture for per-contract dispatch)
    const std::string& code = od->getCode();
    if (m_quoteExec) {
        otd->setQuoteExecutor([this, code](double bidP, uint32_t bidQ,
                                            double askP, uint32_t askQ) -> uint32_t {
            int32_t ret = m_quoteExec(code, bidP, bidQ, askP, askQ);
            return static_cast<uint32_t>(ret);
        });
    }
    if (m_orderExec) {
        otd->setOrderExecutor([this, code](bool isBuy, double price, uint32_t qty) -> bool {
            int32_t ret = m_orderExec(code, isBuy, price, qty);
            return ret > 0;
        });
    }
    if (m_cancelExec) {
        // OTD cancel executor uses orderId; for now wrap with code-based cancel
        // Phase 2 will replace with per-contract OptionQuoteManager
        otd->setCancelExecutor([this, code](uint32_t /*orderId*/) -> bool {
            m_cancelExec(code);
            return true;
        });
    }

    // 4. Create/ensure ExpiryTradingData exists
    getExpiryTradingData(od->getExpiry());

    // 4b. Create per-contract OptionQuoteManager (Phase 2)
    OptionQuoteManager::Config omCfg = m_optionOqmCfg;
    omCfg.exchange = m_exchange;
    omCfg.tick_size = od->getTickSize();  // now carries the real tick (B03)
    omCfg.right_flag = (od->getRight() == OR_Call) ? 1 : 0;  // B3
    auto om = std::make_shared<OptionQuoteManager>(code, omCfg);
    applyRfqHooks(om);   // P4.1 (F6): 新建即绑定 RFQ 回调
    if (m_quoteStats) om->setQuoteStatistics(m_quoteStats);
    if (m_preTradeFn) om->setPreTradeCheckFn(m_preTradeFn);   // A2
    if (m_sendBlockedFn) om->setSendBlockedFn(m_sendBlockedFn);   // S0-9
    if (m_optionFilterChain) om->setRiskFilterChain(m_optionFilterChain);
    if (m_positionGuardLookup) {
        auto guard = m_positionGuardLookup(code);
        if (guard) om->setPositionGuard(guard);
    }
    if (m_positionOffsetLookup) {
        auto offset = m_positionOffsetLookup(code);
        if (offset) om->setPositionOffsetMgr(offset);
    }
    // Route all exchange operations through the formal OrderGateway.  OQM has
    // no raw IHftStraCtx fallback; when no gateway is injected it is inert.
    if (m_orderGateway) {
        om->setSendQuoteFn([this, code](double bidP, uint32_t bidQ,
                                         double askP, uint32_t askQ) {
            // quoting_mode is the only routing authority. Paired always sends
            // the complete native pair and never falls back to order legs.
            return m_orderGateway->submitQuote(code, bidP, bidQ, askP, askQ);
        });
        // 2026-12-09: single-side submissions are ALWAYS ordinary orders
        // (gateway submitLeg — venue/style independent).  Wiring is now
        // creation-order independent: both hooks exist whenever the gateway
        // exists.
        om->setSendSingleFn([this, code](bool isBuy, double px,
                                          uint32_t qty) -> uint32_t {
            auto ids = m_orderGateway->submitOrder(code, isBuy, px, qty);
            if (m_orderIssuedFn) {
                for (uint32_t id : ids) {
                    if (id != 0)
                        m_orderIssuedFn(code, isBuy, px, qty, id);
                }
            }
            return ids.empty() ? 0 : ids[0];
        });
        // P1-7 (2026-12-20): full-id seam.  The gateway can split ONE request
        // into several orders (action-rule / per-order-unit clip); the OQM must
        // track every localid or the extra legs are never cancelled and never
        // counted in live size.
        om->setSendSingleIdsFn([this, code](bool isBuy, double px, uint32_t qty) {
            auto ids = m_orderGateway->submitOrder(code, isBuy, px, qty);
            if (m_orderIssuedFn) {
                for (uint32_t id : ids) {
                    if (id != 0)
                        m_orderIssuedFn(code, isBuy, px, qty, id);
                }
            }
            return ids;
        });
        // CloseOnly is always an ordinary order. submitLeg reports the full
        // localid vector through orderIssued and never enters the quote path.
        om->setSendCloseFn([this, code](bool isBuy, double px,
                                      uint32_t qty) -> uint32_t {
            return m_orderGateway->submitLeg(code, isBuy, px, qty);
        });
        if (omCfg.quote_style != OptionQuoteManager::Config::QS_BUYSELL
            && m_orderIssuedFn) {
            // Paired-quote path: OQM trackOrder mirrors the pair id.
            // (Only wired when NOT mirrored by the sendSingleFn lambda above.)
            om->setOrderIssuedFn([this, code](bool isBuy, double px,
                                               uint32_t qty, uint32_t localid) {
                m_orderIssuedFn(code, isBuy, px, qty, localid);
            });
        }
        om->setCancelOrderFn([this](uint32_t localid) {
            return m_orderGateway->cancelOrder(localid);
        });
        om->setCancelRetryFn([this](uint32_t localid) {
            return m_orderGateway->cancelRetry(localid);
        });
        om->setCancelInFlightFn([ctx = m_hftCtx](uint32_t localid) {
            return ctx && ctx->stra_is_quote_cancel_in_flight(localid);
        });
        om->setCancelAllFn([this, code]() {
            return m_orderGateway->cancelAll(code);
        });
    }
    // B23 fix: wire the clock — TTL / min_intra_update / reject-retry timing
    // were all dead because m_getTime was never set
    om->setGetTimeFn([this, ctx = m_hftCtx]() -> double {
        if (m_timeFn) return m_timeFn();
        return ctx ? wt_option::ctxTimeSeconds(ctx) : 0.0;
    });
    // B11 fix: give OTD a live position source so QM_CLOSE/auto-close work
    if (m_positionSource)
        otd->setPositionProvider([src = m_positionSource, code]() -> int32_t {
            return src(code);
        });
    // P1-f: bind risk-side per-option data when it already exists (rd created
    // before this OTD); the reverse direction is bound in
    // OptionRisk::createOptionRiskData.  get() lazily creates the rd.
    if (m_spPositionRisk)
        otd->setOptionRiskData(m_spPositionRisk->get(code));
    otd->setQuoteManager(om);
    // B5: FIFO PnL mode for this contract's tracker
    if (m_fifoPnl)
        otd->getPnlTracker()->setFifoMode(true);

    // 5. Enable + setActive(false) — wait for channel_ready
    otd->enable();
    otd->setActive(false);

    // 6. Inject fee from the concrete option product's commodity info.
    if (m_hftCtx && od->getFee() == 0) {
        auto ci = CodeHelper::extractStdCode(od->getCode().c_str(), nullptr);
        std::string commKey = fmt::format("{}.{}", ci._exchg, ci._product);
        WTSCommodityInfo* commInfo = m_hftCtx->stra_get_comminfo(commKey.c_str());
        if (commInfo) {
            // calcFee(price, qty, offset): offset 0=open, 1=close, 2=closeToday
            // For volume-based fee (nFeeAlg==0): fee = rate * qty = rate * 1
            // For amount-based fee (nFeeAlg==1): fee = rate * amount = rate * price * volScale
            // We use a nominal price for amount-based; volume-based is exact.
            double mid = od->getMid();
            double nominalPx = (mid > 0) ? mid : 1.0;
            double fee = commInfo->calcFee(nominalPx, 1, 0);
            od->setFee(fee);
            // PnlTracker charges multiplier * qty * price * feePct.
            // Convert the per-lot exchange fee into that proportional form.
            double feeBase = od->getMultiplier() * nominalPx;
            if (fee > 0 && feeBase > 0)
                otd->getPnlTracker()->setFeePct(fee / feeBase);
        }
    }

    WTSLogger::log_by_cat("om_quote", LL_INFO,
        "OTG::onAddOption created OTD for {}", code);
}

void OptionTradingGrid::onAddExpiry(const ExpiryDataPtr& ed)
{
    if (!ed) return;
    auto it = m_hedgeOverrides.find(ed->getExpiry());
    if (it != m_hedgeOverrides.end() && !it->second.empty()) {
        ed->setHedgeCode(it->second);
        WTSLogger::log_by_cat("om_quote", LL_INFO,
            "OTG hedge override: exp={} hedge={}", ed->getExpiry(), it->second);
    }
    auto existing = m_tblExpiryTradingData.find(ed->getExpiry());
    if (existing == m_tblExpiryTradingData.end())
        __createExpiryTradingData(ed);
}

void OptionTradingGrid::onComputeValuesCompleted(const IOptionGrid* /*grid*/)
{
    // Forward to OptionRisk (if connected as separate listener, it already receives this)
    // CTG also receives this independently via its own listener registration
    // Nothing to do here in the middle layer — events flow directly from Grid to listeners
}

// ============================================================================
// Accessors
// ============================================================================

OptionTradingDataPtr OptionTradingGrid::getTradingData(const std::string& code) const
{
    auto it = m_tblOptionTradingData.find(code);
    if (it != m_tblOptionTradingData.end())
        return it->second;
    auto od = m_spGrid->get(code);
    return od ? od->getTradingData() : nullptr;
}

OptionTradingDataPtr OptionTradingGrid::getTradingData(
    uint32_t exp, strike_t stk, OptionRight right) const
{
    auto od = m_spGrid->get(exp, stk, right);
    if (!od) return nullptr;
    auto it = m_tblOptionTradingData.find(od->getCode());
    if (it != m_tblOptionTradingData.end())
        return it->second;
    return od->getTradingData();
}

UnderlyingTradingDataPtr OptionTradingGrid::getUnderlyingTradingData(
    const std::string& code) const
{
    auto it = m_tblUnderlyingTradingData.find(code);
    if (it != m_tblUnderlyingTradingData.end())
        return it->second;
    return nullptr;
}

ExpiryTradingDataPtr OptionTradingGrid::getExpiryTradingData(uint32_t exp) const
{
    auto it = m_tblExpiryTradingData.find(exp);
    if (it != m_tblExpiryTradingData.end())
        return it->second;

    // Lazy creation (const_cast — mirrors quantbox pattern)
    auto* self = const_cast<OptionTradingGrid*>(this);
    auto ed = self->m_spGrid->getExpiryData(exp);
    if (!ed) return nullptr;
    return self->__createExpiryTradingData(ed);
}

// ============================================================================
// Compute delegation
// ============================================================================

void OptionTradingGrid::computeValues(IOptionPricer* pricer)
{
    if (m_spGrid && pricer)
        m_spGrid->computeValues(pricer);
}

// ============================================================================
// Enable/disable all
// ============================================================================

void OptionTradingGrid::enableAll()
{
    for (const auto& od : m_spGrid->getAllOptions()) {
        if (od && od->getTradingData()) {
            auto otd = od->getTradingData();
            otd->setActive(true);
            // 2026-12-09 (batch-3): explicit QuoteMode maintenance — quantbox
            // UTD::QuoteMode alignment.  The OTD mode is pricer-owned
            // (QM_AUTO <-> QM_CLOSE machine); a global re-enable returns a
            // QM_OFF contract to the machine's rest state QM_AUTO — the
            // auto-close transition re-enters QM_CLOSE from QM_AUTO whenever
            // the position warrants (CompositeOptionPricer).
            if (otd->getQuoteMode() == QuoteMode::QM_OFF)
                otd->setQuoteMode(QuoteMode::QM_AUTO);
        }
    }
    for (auto& pair : m_tblUnderlyingTradingData) {
        if (pair.second) {
            pair.second->setActive(true);
            // Futures quoting is an explicit opt-in state (source:
            // "do not auto enable underlier" + setQuoteMode(ON) on enable).
            pair.second->setQuoteMode(QuoteMode::QM_ON);
        }
    }
}

void OptionTradingGrid::disableAll()
{
    for (const auto& od : m_spGrid->getAllOptions()) {
        if (od && od->getTradingData()) {
            auto otd = od->getTradingData();
            otd->setActive(false);
            // QM_OFF is a first-class pricer state (ourMarket cleared,
            // setActive(false) re-asserted by the pricer's QM_OFF branch).
            otd->setQuoteMode(QuoteMode::QM_OFF);
        }
    }
    for (auto& pair : m_tblUnderlyingTradingData) {
        if (pair.second) {
            pair.second->setActive(false);
            pair.second->setQuoteMode(QuoteMode::QM_OFF);
        }
    }
}

// ============================================================================
// resumeActive / suspendActive — 2026-12-10 (P0 fix, deep-review round 2):
// channel recovery (:2476), session resume (:2196) and channel_lost/session
// end (:3960) must NOT overwrite the operator's QuoteMode intent!
// Batch-3 (c7f3f2c0) put QuoteMode writes into enableAll()/disableAll(), which
// turned every automatic reconnect / lunch resume into "silently un-off every
// manually stopped contract" (FUTQMODE stop / QMODE off got wiped).
// Split:
//   enableAll()/disableAll() — OPERATOR GLOBAL actions ONLY (write QuoteMode)
//   resumeActive() — automatic resume: effective active = (qmode != QM_OFF),
//                    QuoteMode untouched (pricer QM_OFF branch keeps inactive)
//   suspendActive() — channel_lost / session_end boundary: active=false only
// ============================================================================
void OptionTradingGrid::resumeActive()
{
    for (const auto& od : m_spGrid->getAllOptions()) {
        if (od && od->getTradingData()) {
            auto otd = od->getTradingData();
            otd->setActive(otd->getQuoteMode() != QuoteMode::QM_OFF);
        }
    }
    for (auto& pair : m_tblUnderlyingTradingData) {
        if (pair.second)
            pair.second->setActive(pair.second->getQuoteMode() != QuoteMode::QM_OFF);
    }
}

void OptionTradingGrid::suspendActive()
{
    for (const auto& od : m_spGrid->getAllOptions()) {
        if (od && od->getTradingData())
            od->getTradingData()->setActive(false);
    }
    for (auto& pair : m_tblUnderlyingTradingData) {
        if (pair.second)
            pair.second->setActive(false);
    }
}

// ============================================================================
// Private — create ExpiryTradingData
// ============================================================================

ExpiryTradingDataPtr OptionTradingGrid::__createExpiryTradingData(const ExpiryDataPtr& ed)
{
    auto etd = std::make_shared<ExpiryTradingData>();

    // Create primary UTD for this expiry's hedge code.
    // P0-2: when several expiries share the same hedgeCode, reuse ONE UTD.
    // The previous unconditional overwrite orphaned the earlier expiry's UTD
    // (its mid/quote-manager stopped receiving ticks) and would have built a
    // second quote manager for the same contract.
    const std::string& hedgeCode = ed->getHedgeCode();
    bool freshUtd = false;
    UnderlyingTradingDataPtr utd;
    auto existing = m_tblUnderlyingTradingData.find(hedgeCode);
    if (existing != m_tblUnderlyingTradingData.end()) {
        utd = existing->second;
    } else {
        utd = std::make_shared<UnderlyingTradingData>(hedgeCode, ed, shared_from_this());
        // 2026-12-09 (batch-3): futures quoting is an explicit opt-in state —
        // source design: "do not auto enable underlier" + setQuoteMode(ON)
        // only on enable.  A fresh UTD starts non-quoting (QM_OFF); the
        // global enable path flips it to QM_ON.
        utd->setQuoteMode(QuoteMode::QM_OFF);
        m_tblUnderlyingTradingData[hedgeCode] = utd;
        freshUtd = true;
    }
    etd->setPrimaryUnderlier(utd);

    // P0-1: give the UTD a live position source.  Without it fut_pos was
    // permanently 0 (CompositeOptionPricer sized future quotes as if flat).
    // Same provider contract as the OTD one (strategy PositionBook net view).
    if (freshUtd && m_positionSource)
        utd->setPositionProvider([src = m_positionSource, hedgeCode]() -> int32_t {
            return src(hedgeCode);
        });

    // Set tick size + contract size + fee from contract info
    if (freshUtd && m_hftCtx) {
        CodeHelper::CodeInfo ci = CodeHelper::extractStdCode(hedgeCode.c_str(), nullptr);
        std::string prodKey = fmt::format("{}.{}", ci._exchg, ci._product);
        WTSCommodityInfo* commInfo = m_hftCtx->stra_get_comminfo(prodKey.c_str());
        if (commInfo) {
            if (commInfo->getPriceTick() > 0)
                utd->setTickSize(commInfo->getPriceTick());
            if (commInfo->getVolScale() > 0)
                utd->setContractSize(commInfo->getVolScale());
            // Inject fee rate for cost calculation
            // getFees(price) returns price * m_feePct, so m_feePct = fee_per_lot / volScale
            double volScale = commInfo->getVolScale();
            double feePerLot = commInfo->calcFee(1.0, 1, 0);
            if (volScale > 0 && feePerLot > 0)
                utd->setFeePct(feePerLot / volScale);
        }
    }

    // Create per-future OQM (same pattern as option OTD).  The OQM is also
    // present without an IHftStraCtx for deterministic unit tests; send calls
    // remain inert until a sender/ctx is supplied.
    OptionQuoteManager::Config futOmCfg = m_futureOqmCfg;
    futOmCfg.exchange = m_exchange;
    futOmCfg.tick_size = utd->getTickSize();
    auto futOm = std::make_shared<OptionQuoteManager>(hedgeCode, futOmCfg);
    applyRfqHooks(futOm);   // P4.1 (F6): 新建即绑定 RFQ 回调
    if (m_quoteStats) futOm->setQuoteStatistics(m_quoteStats);
    if (m_preTradeFn) futOm->setPreTradeCheckFn(m_preTradeFn);   // A2
    if (m_sendBlockedFn) futOm->setSendBlockedFn(m_sendBlockedFn);   // S0-9
    if (m_futureFilterChain) futOm->setRiskFilterChain(m_futureFilterChain);
    if (m_positionGuardLookup) {
        auto guard = m_positionGuardLookup(hedgeCode);
        if (guard) futOm->setPositionGuard(guard);
    }
    if (m_positionOffsetLookup) {
        auto offset = m_positionOffsetLookup(hedgeCode);
        if (offset) futOm->setPositionOffsetMgr(offset);
    }
    if (m_orderGateway) {
        futOm->setSendQuoteFn([this, hedgeCode](double bidP, uint32_t bidQ,
                                                 double askP, uint32_t askQ) {
            // Futures market making is symmetric with option market making:
            // a configured Paired intent sends the complete native pair.
            return m_orderGateway->submitQuote(hedgeCode, bidP, bidQ, askP, askQ);
        });
        // 2026-12-09: single-side submissions are ALWAYS ordinary orders
        // (gateway submitLeg) — style/creation-order independent wiring.
        futOm->setSendSingleFn([this, hedgeCode](bool isBuy, double px,
                                                  uint32_t qty) -> uint32_t {
            auto ids = m_orderGateway->submitOrder(hedgeCode, isBuy, px, qty);
            if (m_orderIssuedFn) {
                for (uint32_t id : ids) {
                    if (id != 0)
                        m_orderIssuedFn(hedgeCode, isBuy, px, qty, id);
                }
            }
            return ids.empty() ? 0 : ids[0];
        });
        // P1-7 (2026-12-20): full-id seam (see the option wiring above).
        futOm->setSendSingleIdsFn([this, hedgeCode](bool isBuy, double px, uint32_t qty) {
            auto ids = m_orderGateway->submitOrder(hedgeCode, isBuy, px, qty);
            if (m_orderIssuedFn) {
                for (uint32_t id : ids) {
                    if (id != 0)
                        m_orderIssuedFn(hedgeCode, isBuy, px, qty, id);
                }
            }
            return ids;
        });
        // CloseOnly is always an ordinary order. submitLeg reports the full
        // localid vector through orderIssued and never enters the quote path.
        futOm->setSendCloseFn([this, hedgeCode](bool isBuy, double px,
                                      uint32_t qty) -> uint32_t {
            return m_orderGateway->submitLeg(hedgeCode, isBuy, px, qty);
        });
        if (futOmCfg.quote_style != OptionQuoteManager::Config::QS_BUYSELL
            && m_orderIssuedFn) {
            futOm->setOrderIssuedFn([this, hedgeCode](bool isBuy, double px,
                                                       uint32_t qty, uint32_t localid) {
                m_orderIssuedFn(hedgeCode, isBuy, px, qty, localid);
            });
        }
        futOm->setCancelOrderFn([this](uint32_t localid) {
            return m_orderGateway->cancelOrder(localid);
        });
        futOm->setCancelRetryFn([this](uint32_t localid) {
            return m_orderGateway->cancelRetry(localid);
        });
        futOm->setCancelInFlightFn([ctx = m_hftCtx](uint32_t localid) {
            return ctx && ctx->stra_is_quote_cancel_in_flight(localid);
        });
        futOm->setCancelAllFn([this, hedgeCode]() {
            return m_orderGateway->cancelAll(hedgeCode);
        });
    }
    // B23 fix: wire the clock for the future OQM as well
    futOm->setGetTimeFn([this, ctx = m_hftCtx]() -> double {
        if (m_timeFn) return m_timeFn();
        return ctx ? wt_option::ctxTimeSeconds(ctx) : 0.0;
    });
    if (freshUtd) {
        // P0-2: a shared UTD keeps its original OQM — replacing it here would
        // silently swap the quote manager the other expiry is already using.
        utd->setQuoteManager(futOm);
        // B5: FIFO PnL mode for the hedge tracker too
        if (m_fifoPnl)
            utd->getPnlTracker()->setFifoMode(true);
        utd->enable();
        utd->setActive(false);
    }

    // Bind UTD → ExpiryData (so pricer can access hedge trading data)
    ed->setHedgeUTD(utd.get());

    // Bind expiry greeks from OptionRisk
    if (m_spPositionRisk) {
        auto egreeks = m_spPositionRisk->getExpiryGreeks(ed->getExpiry());
        etd->setExpiryGreeks(egreeks);
    }

    m_tblExpiryTradingData[ed->getExpiry()] = etd;

    WTSLogger::log_by_cat("om_quote", LL_INFO,
        "OTG::__createExpiryTradingData exp={} hedge={}", ed->getExpiry(), hedgeCode);

    return etd;
}

void OptionTradingGrid::setRfqHooks(RfqSendHook sendFn,
                                    OptionQuoteManager::RfqStateNotifyFn notifyFn,
                                    std::function<bool()> channelReadyFn,
                                    std::function<bool()> sendBudgetFn)
{
    m_rfqSendHook = std::move(sendFn);
    m_rfqNotifyHook = std::move(notifyFn);
    m_rfqChannelReadyHook = std::move(channelReadyFn);
    m_rfqSendBudgetHook = std::move(sendBudgetFn);
    for (auto& kv : m_tblOptionTradingData) {
        if (kv.second) applyRfqHooks(kv.second->getQuoteManager());
    }
    for (auto& kv : m_tblUnderlyingTradingData) {
        if (kv.second) applyRfqHooks(kv.second->getQuoteManager());
    }
}

size_t OptionTradingGrid::resetRfqPendingAll()
{
    size_t count = 0;
    std::set<const OptionQuoteManager*> seen;
    auto resetOm = [&](const std::shared_ptr<OptionQuoteManager>& om) {
        if (!om || !seen.insert(om.get()).second) return;
        om->resetRfqPending();
        ++count;
    };
    for (auto& kv : m_tblOptionTradingData)
        if (kv.second) resetOm(kv.second->getQuoteManager());
    for (auto& kv : m_tblUnderlyingTradingData)
        if (kv.second) resetOm(kv.second->getQuoteManager());
    return count;
}

void OptionTradingGrid::setRfqSharedPolicy(double windowMs, bool enable)
{
    m_rfqSharedPolicySet = true;
    m_rfqSharedWindowMs = windowMs;
    m_rfqSharedEnable = enable;
    for (auto& kv : m_tblOptionTradingData) {
        if (kv.second && kv.second->getQuoteManager())
            kv.second->getQuoteManager()->applyRfqSharedPolicy(windowMs, enable);
    }
    for (auto& kv : m_tblUnderlyingTradingData) {
        if (kv.second && kv.second->getQuoteManager())
            kv.second->getQuoteManager()->applyRfqSharedPolicy(windowMs, enable);
    }
}

void OptionTradingGrid::applyRfqHooks(const std::shared_ptr<OptionQuoteManager>& om)
{
    if (!om) return;
    // P4.2: 共享窗口与总开关以策略真源为准，覆盖 option/future 各自默认或节点残留值
    if (m_rfqSharedPolicySet)
        om->applyRfqSharedPolicy(m_rfqSharedWindowMs, m_rfqSharedEnable);
    if (!m_rfqSendHook) return;
    om->setSendRfqQuoteFn([send = m_rfqSendHook, code = om->code()](
        double bidP, uint32_t bidQ, double askP, uint32_t askQ, const std::string& rfqId) {
        return send(code, bidP, bidQ, askP, askQ, rfqId);
    });
    om->setRfqStateNotifyFn(m_rfqNotifyHook);
    om->setRfqChannelReadyFn(m_rfqChannelReadyHook);
    om->setRfqSendBudgetFn(m_rfqSendBudgetHook);
}

// ============================================================================
// onSessionBegin - B07: reset lifetime counters of every OQM
// ============================================================================
// ============================================================================
// 2026-12-09: re-apply the OQM send wiring to ALREADY-CREATED OQMs.
//
// The creation-time wiring (in the option/future OQM blocks) keys on
// m_orderGateway + the OQM config captured AT CREATION.  Futures UTDs are
// created during expiry configuration while the send-callback set was still
// settling, so a futures OQM could end up with sendSingle unwired — its
// sendSingle then fell back to the PAIRED quote-API path (CTP
// ReqQuoteInsert), which the futures venue rejects with 报单字段有误(15)
// on every submission (2026-12-09 incident).  The strategy calls this once
// after ALL send-related members (gateway, configs, orderIssuedFn) are set.
// ============================================================================
void OptionTradingGrid::rewireOqmSenders()
{
    // 2026-12-09 (batch-3, style-authority note): the OQM's creation-time
    // config copy (m_cfg.quote_style → intent form) and the strategy's live
    // members (→ this gateway's style resolver) are TWO REFERENCES TO THE
    // SAME IMMUTABLE DATA — _optionOqmCfg/_futureOqmCfg are written once at
    // init and never mutated at runtime, so both views always agree.  Do NOT
    // add a runtime writer to either without unifying the authority first.
    if (!m_orderGateway) return;

    // Futures UTD OQMs — keyed/labelled by their hedge code.
    // Idempotent consistency pass. submitQuote is controlled solely by
    // quoting_mode; submitLeg is always an ordinary CloseOnly order.
    for (auto& kv : m_tblUnderlyingTradingData) {
        auto om = kv.second ? kv.second->getQuoteManager() : nullptr;
        if (!om) continue;
        const std::string& code = kv.first;
        om->setSendQuoteFn([this, code](double bidP, uint32_t bidQ,
                                         double askP, uint32_t askQ) {
            return m_orderGateway->submitQuote(code, bidP, bidQ, askP, askQ);
        });
        om->setSendSingleFn([this, code](bool isBuy, double px,
                                          uint32_t qty) -> uint32_t {
            auto ids = m_orderGateway->submitOrder(code, isBuy, px, qty);
            if (m_orderIssuedFn) {
                for (uint32_t id : ids) {
                    if (id != 0)
                        m_orderIssuedFn(code, isBuy, px, qty, id);
                }
            }
            return ids.empty() ? 0 : ids[0];
        });
        // P1-7 (2026-12-20): full-id seam.  The gateway can split ONE request
        // into several orders (action-rule / per-order-unit clip); the OQM must
        // track every localid or the extra legs are never cancelled and never
        // counted in live size.
        om->setSendSingleIdsFn([this, code](bool isBuy, double px, uint32_t qty) {
            auto ids = m_orderGateway->submitOrder(code, isBuy, px, qty);
            if (m_orderIssuedFn) {
                for (uint32_t id : ids) {
                    if (id != 0)
                        m_orderIssuedFn(code, isBuy, px, qty, id);
                }
            }
            return ids;
        });
        // CloseOnly is always an ordinary order. submitLeg reports the full
        // localid vector through orderIssued and never enters the quote path.
        om->setSendCloseFn([this, code](bool isBuy, double px,
                                      uint32_t qty) -> uint32_t {
            return m_orderGateway->submitLeg(code, isBuy, px, qty);
        });
        if (m_futureOqmCfg.quote_style != OptionQuoteManager::Config::QS_BUYSELL
            && m_orderIssuedFn) {
            om->setOrderIssuedFn([this, code](bool isBuy, double px,
                                               uint32_t qty, uint32_t localid) {
                m_orderIssuedFn(code, isBuy, px, qty, localid);
            });
        }
        om->setCancelOrderFn([this](uint32_t localid) {
            return m_orderGateway->cancelOrder(localid);
        });
        om->setCancelRetryFn([this](uint32_t localid) {
            return m_orderGateway->cancelRetry(localid);
        });
        om->setCancelInFlightFn([ctx = m_hftCtx](uint32_t localid) {
            return ctx && ctx->stra_is_quote_cancel_in_flight(localid);
        });
        om->setCancelAllFn([this, code]() {
            return m_orderGateway->cancelAll(code);
        });
    }

    // Option OTD OQMs — keyed/labelled by the option code.
    for (const auto& od : m_spGrid->getAllOptions()) {
        if (!od || !od->getTradingData()) continue;
        auto om = od->getTradingData()->getQuoteManager();
        if (!om) continue;
        const std::string code = od->getCode();
        om->setSendQuoteFn([this, code](double bidP, uint32_t bidQ,
                                         double askP, uint32_t askQ) {
            return m_orderGateway->submitQuote(code, bidP, bidQ, askP, askQ);
        });
        om->setSendSingleFn([this, code](bool isBuy, double px,
                                          uint32_t qty) -> uint32_t {
            auto ids = m_orderGateway->submitOrder(code, isBuy, px, qty);
            if (m_orderIssuedFn) {
                for (uint32_t id : ids) {
                    if (id != 0)
                        m_orderIssuedFn(code, isBuy, px, qty, id);
                }
            }
            return ids.empty() ? 0 : ids[0];
        });
        // P1-7 (2026-12-20): full-id seam.  The gateway can split ONE request
        // into several orders (action-rule / per-order-unit clip); the OQM must
        // track every localid or the extra legs are never cancelled and never
        // counted in live size.
        om->setSendSingleIdsFn([this, code](bool isBuy, double px, uint32_t qty) {
            auto ids = m_orderGateway->submitOrder(code, isBuy, px, qty);
            if (m_orderIssuedFn) {
                for (uint32_t id : ids) {
                    if (id != 0)
                        m_orderIssuedFn(code, isBuy, px, qty, id);
                }
            }
            return ids;
        });
        // CloseOnly is always an ordinary order. submitLeg reports the full
        // localid vector through orderIssued and never enters the quote path.
        om->setSendCloseFn([this, code](bool isBuy, double px,
                                      uint32_t qty) -> uint32_t {
            return m_orderGateway->submitLeg(code, isBuy, px, qty);
        });
        if (m_optionOqmCfg.quote_style != OptionQuoteManager::Config::QS_BUYSELL
            && m_orderIssuedFn) {
            om->setOrderIssuedFn([this, code](bool isBuy, double px,
                                               uint32_t qty, uint32_t localid) {
                m_orderIssuedFn(code, isBuy, px, qty, localid);
            });
        }
        om->setCancelOrderFn([this](uint32_t localid) {
            return m_orderGateway->cancelOrder(localid);
        });
        om->setCancelRetryFn([this](uint32_t localid) {
            return m_orderGateway->cancelRetry(localid);
        });
        om->setCancelInFlightFn([ctx = m_hftCtx](uint32_t localid) {
            return ctx && ctx->stra_is_quote_cancel_in_flight(localid);
        });
        om->setCancelAllFn([this, code]() {
            return m_orderGateway->cancelAll(code);
        });
    }

    // P4.1 (F6): 幂等重接时同步覆盖全部 RFQ 回调（即使后续重接顺序变化也不会丢绑定）
    for (auto& kv : m_tblOptionTradingData) {
        if (kv.second) applyRfqHooks(kv.second->getQuoteManager());
    }
    for (auto& kv : m_tblUnderlyingTradingData) {
        if (kv.second) applyRfqHooks(kv.second->getQuoteManager());
    }
}

void OptionTradingGrid::onSessionBegin()
{
    for (auto& pair : m_tblUnderlyingTradingData) {
        auto utd = pair.second;
        if (utd && utd->getQuoteManager())
            utd->getQuoteManager()->resetCounters();
    }
    for (const auto& od : m_spGrid->getAllOptions()) {
        if (!od) continue;
        auto otd = od->getTradingData();
        if (otd && otd->getQuoteManager())
            otd->getQuoteManager()->resetCounters();
    }
}

// ============================================================================
// onChannelReady - ④c: guard-only reset on mid-session reconnect
// ============================================================================
void OptionTradingGrid::onChannelReady()
{
    for (auto& pair : m_tblUnderlyingTradingData) {
        auto utd = pair.second;
        if (utd && utd->getQuoteManager())
            utd->getQuoteManager()->resetGuards();
    }
    for (const auto& od : m_spGrid->getAllOptions()) {
        if (!od) continue;
        auto otd = od->getTradingData();
        if (otd && otd->getQuoteManager())
            otd->getQuoteManager()->resetGuards();
    }
}

// ============================================================================
// dumpCountersCsv - C5: atomically replace path with a full OQM counter snapshot
// ============================================================================
void OptionTradingGrid::dumpCountersCsv(const std::string& path) const
{
    std::error_code ec;
    const auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) std::filesystem::create_directories(parent, ec);

    // Periodic (300s) and session-end dumps write a complete snapshot to a
    // sibling .tmp file and atomically rename over `path`.  Readers (same-day
    // restart restore / reconcile_oqm_counters.py) never see a half-written
    // file, and repeated dumps replace the snapshot instead of appending
    // duplicate rows per contract.
    const std::string tmpPath = path + ".tmp";
    {
        std::ofstream ofs(tmpPath, std::ios::trunc);
        if (!ofs.is_open()) {
            // 2026-11-27: this used to fail silently — surface open failures.
            static std::atomic<uint64_t> s_dumpFail{0};
            const uint64_t n = ++s_dumpFail;
            if (n <= 20 || n % 100 == 0)
                WTSLogger::log_by_cat("om_quote", LL_WARN,
                    "OQM: counter dump FAILED to open {} (count={}) — per-day "
                    "cancel/order statistics are NOT being persisted", tmpPath, n);
            return;
        }
        ofs << "#code,cancels,newOrders,fills,rejects,lateFills,position\n";
        for (const auto& pair : m_tblUnderlyingTradingData) {
            auto utd = pair.second;
            if (utd && utd->getQuoteManager())
                utd->getQuoteManager()->dumpCountersCsv(ofs);
        }
        for (const auto& od : m_spGrid->getAllOptions()) {
            if (!od) continue;
            auto otd = od->getTradingData();
            if (otd && otd->getQuoteManager())
                otd->getQuoteManager()->dumpCountersCsv(ofs);
        }
        ofs.flush();
        if (!ofs.good()) {
            WTSLogger::log_by_cat("om_quote", LL_WARN,
                "OQM: counter dump write failed for {} — previous snapshot kept", tmpPath);
            return;
        }
    }

    std::filesystem::rename(tmpPath, path, ec);
#ifdef _WIN32
    if (ec) {   // Windows rename does not replace existing targets
        std::error_code ec2;
        std::filesystem::remove(path, ec2);
        std::filesystem::rename(tmpPath, path, ec);
    }
#endif
    if (ec) {
        WTSLogger::log_by_cat("om_quote", LL_WARN,
            "OQM: counter dump rename {} -> {} failed ({}) — previous snapshot kept",
            tmpPath, path, ec.message());
    }
}

// ============================================================================
// P1 follow-up (audit #4): restoreCountersFrom — read an OQM counter snapshot
// (code,cancels,newOrders,fills,rejects,lateFills,position) and feed every
// known OQM.  Later rows overwrite earlier ones so legacy append-only dumps
// (and single-snapshot atomic dumps alike) restore the latest counts.
// Codes absent from the grid (e.g. contracts not yet re-discovered) are skipped.
// ============================================================================
size_t OptionTradingGrid::restoreCountersFrom(const std::string& path)
{
    std::ifstream in(path);
    if (!in.is_open()) return 0;

    std::map<std::string, std::array<int32_t, 5>> last;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::stringstream ss(line);
        std::string code;
        if (!std::getline(ss, code, ',')) continue;
        std::array<int32_t, 5> v{};
        for (int i = 0; i < 5; ++i) {
            std::string tok;
            if (!std::getline(ss, tok, ',')) break;
            try { v[i] = std::stoi(tok); } catch (...) { v[i] = 0; }
        }
        last[code] = v;   // later rows win
    }
    if (last.empty()) return 0;

    size_t restored = 0;
    auto apply = [&last, &restored](const std::string& code,
                                    const wt_option::OptionQuoteManagerPtr& qm) {
        if (!qm) return;
        auto it = last.find(code);
        if (it == last.end()) return;
        const auto& v = it->second;
        qm->restoreCounters(v[0], v[1], v[2], v[3], v[4]);
        ++restored;
    };
    for (auto& pair : m_tblUnderlyingTradingData) {
        if (pair.second) apply(pair.first, pair.second->getQuoteManager());
    }
    for (const auto& od : m_spGrid->getAllOptions()) {
        if (!od) continue;
        auto otd = od->getTradingData();
        if (otd) apply(od->getCode(), otd->getQuoteManager());
    }
    return restored;
}

} // namespace wt_option
