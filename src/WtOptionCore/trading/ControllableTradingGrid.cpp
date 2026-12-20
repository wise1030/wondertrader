/*!
 * \file ControllableTradingGrid.cpp
 * \brief Execution scheduling: refresh → rank → TPS limit → updateOrders
 */
// Standard headers FIRST to avoid WT namespace pollution
#include <cstring>
#include <cmath>
#include <algorithm>
#include <chrono>

// WT logger before any wt_option headers (WTSLogger pulls spdlog which needs clean namespace)
#include "WTSLogger.h"

#include "ControllableTradingGrid.h"
#include "data/OptionGrid.h"
#include "OptionTradingGrid.h"
#include "data/OptionTradingData.h"
#include "data/OptionData.h"
#include "data/OptionValues.h"
#include "data/OptionTradingData.h"
#include "data/UnderlyingTradingData.h"
#include "data/ExpiryData.h"
#include "data/StrikeData.h"
#include "Scanners/IScanModule.h"
#include "pricing/CompositeOptionPricer.h"
#include "quote/QuoteRiskHelpers.h"
#include "fmtlib.h"

#include <cmath>
#include <algorithm>
#include <chrono>

namespace wt_option {

namespace {

// Small epsilon guard for spread-tightness division (matches original FP_EPSILON usage)
static const double FP_EPSILON = 1e-10;

// isBest — is our quote at-or-better than the market best (with 1-tick relaxation)?
// side: 0 = BID, 1 = ASK. Mirrors the original longbeach isBest():
//   - our side empty            → false
//   - market side empty         → true (we are best by default)
//   - BID: our_px >= mkt_px - 1 tick (fade market bid down 1 tick)
//   - ASK: our_px <= mkt_px + 1 tick (fade market ask up 1 tick)
bool isBestSide(int side, const PriceSize& our, double mktPx, bool mktHas, double tick) {
    if (our.empty()) return false;
    if (!mktHas)     return true;
    if (tick <= 0)   tick = 0; // no relaxation if tick unknown
    if (side == 0)   return our.px() >= (mktPx - tick);   // BID
    else             return our.px() <= (mktPx + tick);   // ASK
}

} // anonymous namespace

// ============================================================================
// Constructor / Destructor
// ============================================================================
ControllableTradingGrid::ControllableTradingGrid(OptionGridPtr grid, OptionTraderContextPtr ctx)
    : m_grid(grid)
    , m_ctx(ctx)
{
    if (m_grid)
        m_grid->addListener(this);
}

ControllableTradingGrid::~ControllableTradingGrid() {
    if (m_grid)
        m_grid->removeListener(this);
}

// ============================================================================
// Scanner management
// ============================================================================
void ControllableTradingGrid::addScanner(std::shared_ptr<IScanModule> scanner) {
    m_scanners.push_back(scanner);
}

void ControllableTradingGrid::removeScanner(std::shared_ptr<IScanModule> scanner) {
    m_scanners.erase(std::remove(m_scanners.begin(), m_scanners.end(), scanner), m_scanners.end());
}

// ============================================================================
// onOptionHit — scanner signal callback
// ============================================================================
void ControllableTradingGrid::onScannerHit(const ScannerHitEvent& event) {
    if (!event.option || !m_ctx->enabled) return;

    // D: per-code throttle.  Without it every tick refires the same edge
    // (568 hits/s measured) and the combo executor drowns.  Refire is
    // allowed early only when the edge GREW materially — a genuinely new
    // opportunity, not the same one re-published.
    const std::string code = event.option->getCode();
    const double now = m_ctx->getTime();
    auto it = m_lastHitTime.find(code);
    if (it != m_lastHitTime.end() && m_scanCooldownSec > 0
        && now - it->second < m_scanCooldownSec) {
        const double last = m_lastHitSignal.count(code) ? m_lastHitSignal[code] : 0.0;
        if (m_scanRefireGrowth <= 0 || last <= 0
            || event.signal < last * (1.0 + m_scanRefireGrowth)) {
            m_throttledHits++;
            if (m_throttledHits <= 5 || m_throttledHits % 1000 == 0)
                WTSLogger::log_by_cat("om_quote", LL_DEBUG,
                    "CTG::onScannerHit THROTTLED {} signal={:.2f} last={:.2f} dt={:.2f}s cooldown={:.1f}",
                    code, event.signal, last, now - it->second, m_scanCooldownSec);
            return;
        }
    }
    m_lastHitTime[code] = now;
    m_lastHitSignal[code] = event.signal;
    if (m_throttledHits == 0 && m_lastHitTime.size() == 1)
        WTSLogger::log_by_cat("om_quote", LL_DEBUG,
            "CTG::onScannerHit throttle armed: cooldown={:.1f}s growth={:.2f} now={:.2f}",
            m_scanCooldownSec, m_scanRefireGrowth, now);

    WTSLogger::log_by_cat("om_quote", LL_INFO,
        "CTG::onScannerHit {} signal={:.4f} reason={}",
        code, event.signal, event.reason);

    // Trigger scanner order execution if callback is set
    if (m_scannerExec && event.signal > 0) {
        m_scannerExec(event);
    }

    // Mark for priority update in next refresh cycle
    m_optUpdateSet.insert(event.option->getCode());
}

// Phase 8: tradingStopMidDay — pause trading mid-day
void ControllableTradingGrid::tradingStopMidDay() {
    if (m_ctx) {
        // P1-e/R8: enabled is owned by the unified state machine.  Fire the
        // callback FIRST so applyTradingState() has written enabled=false
        // before refresh() relies on it to stage CANCEL quotes (same thread,
        // synchronous).  Defensive fallback for contexts without the
        // callback wired (unit tests).
        if (m_sessionStopCb) m_sessionStopCb(true);
        else m_ctx->enabled = false;
        WTSLogger::log_by_cat("om_quote", LL_WARN,
            "CTG::tradingStopMidDay - trading disabled");
        refresh();
        // CRITICAL: drainPendingQuotes unconditionally to actually send CANCEL
        // orders to the exchange. Without this, CANCEL quotes are staged in
        // m_pendingQuotes but never sent (all callers gate drain on enabled==true).
        drainPendingQuotes();
    }
}

// Phase 8: resumeTrading — resume after mid-day pause
void ControllableTradingGrid::resumeTrading() {
    if (m_ctx) {
        // P1-e/R8: no direct write — the sessionStopCb routes through
        // setState()/applyTradingState(), the single writer of enabled.
        if (m_sessionStopCb) m_sessionStopCb(false);
        else m_ctx->enabled = true;
        WTSLogger::log_by_cat("om_quote", LL_INFO,
            "CTG::resumeTrading — trading enabled");
    }
}

// Phase 8: onSetQMode — runtime QuoteMode switch for a specific option
bool ControllableTradingGrid::onSetQMode(const std::string& code, const std::string& modeStr) {
    if (!m_otg) return false;
    auto otd = m_otg->getTradingData(code);
    if (!otd) return false;
    auto qmode = OptionTradingData::str2qmode(modeStr);
    if (!qmode) return false;

    // B2: If mode unchanged, skip (original behavior)
    if (otd->getQuoteMode() == *qmode) return false;

    otd->setQuoteMode(*qmode);

    // B2: Clear ourMarket values so stale quotes don't persist (original clears
    // both slot 0 and slot 2).
    auto od = m_grid->get(code);
    if (od) {
        od->values(0).ourMarket().clear();
        od->values(2).ourMarket().clear();
    }

    // B2: Trigger computeValues to reprice with the new quote mode.
    // Reset the pricer's time guard so computeValues doesn't no-op.
    if (m_grid) {
        auto pricer = m_grid->getOptionPricer();
        if (pricer) {
            auto cop = std::dynamic_pointer_cast<CompositeOptionPricer>(pricer);
            if (cop) cop->resetLastComputeTime();
            m_grid->computeValues(pricer.get());
        }
    }

    WTSLogger::log_by_cat("om_quote", LL_INFO,
        "CTG::onSetQMode {} -> {}", code, modeStr);
    return true;
}

// ============================================================================
// onComputeValuesCompleted — triggered by grid after pricer runs
// ============================================================================
void ControllableTradingGrid::onComputeValuesCompleted(const IOptionGrid* grid) {
    refresh();
}

void ControllableTradingGrid::onAddOption(const OptionDataPtr& od) {
    // Track new option for update
    if (od) m_optUpdateSet.insert(od->getCode());
}

void ControllableTradingGrid::onAddExpiry(const ExpiryDataPtr& ed) {
    // B15: Track expiry readiness - forward and fit readiness for each expiry.
    // When readiness changes, log for monitoring. The pricer and CurveFitter
    // set these flags on ExpiryData during computeValues / doFit.
    if (!ed) return;
    uint32_t exp = ed->getExpiry();
    bool wasReady = m_expiryReady.count(exp) ? m_expiryReady[exp] : false;
    bool isReady = ed->isValuesReady();
    m_expiryReady[exp] = isReady;
    if (isReady && !wasReady) {
        WTSLogger::log_by_cat("om_quote", LL_INFO,
            "CTG: Expiry {} values ready (fwd={} fit={})",
            exp, ed->isForwardReady(), ed->isFitReady());
    }
}

// ============================================================================
// 2026-12-10 (purge mode) — enter/exit.  See header comment.  Entering fires
// an immediate maintenance refresh+drain from the CALLER (freshness gate);
// afterwards every batch's maintenance lane keeps staging cancels while the
// feed is stale.  Exiting is done by the gate's fresh-again branch.
// ============================================================================
void ControllableTradingGrid::enterPurgeMode(const char* reason) {
    bool expected = false;
    if (m_purgeMode.compare_exchange_strong(expected, true)) {
        WTSLogger::log_by_cat("om_recovery", LL_WARN,
            "CTG purge mode ON ({}) — desired markets cleared, cancel-only maintenance", reason);
    }
}

void ControllableTradingGrid::exitPurgeMode() {
    bool expected = true;
    if (m_purgeMode.compare_exchange_strong(expected, false)) {
        WTSLogger::log_by_cat("om_recovery", LL_INFO,
            "CTG purge mode OFF — quote generation resumes");
    }
}

// ============================================================================
// refresh - main loop: collect desired markets -> updateOrders
// ============================================================================
void ControllableTradingGrid::refresh() {
    if (!m_grid) return;

    // B1: When disabled, clear ALL desired markets (option + future) so
    // existing quotes get cancelled. Matches original behavior.
    // 2026-12-10 (purge mode / C-fix): purge reuses this exact mechanism —
    // quote-generation is suspended (stale market data) but cancels must
    // keep flowing.  Desired cleared -> check_markets stages UT_CANCEL only;
    // stale ourMarket values never re-stage new quotes.
    const bool purge = m_purgeMode.load(std::memory_order_acquire);
    if (!m_ctx->enabled || purge) {
        for (const auto& od : m_grid->getAllOptions()) {
            if (!od) continue;
            auto otd = od->getTradingData();
            if (otd) otd->multiMarket().clear();
        }
        if (m_otg) {
            for (const auto& pair : m_otg->getAllUnderlyingTradingData()) {
                if (pair.second) pair.second->multiMarket().clear();
            }
        }
        // Still collect pending quotes so the drain can cancel existing orders
    }

    // B16: Preserve dropped quotes from previous cycle (TPS-limited).
    // Previously, m_pendingQuotes.clear() destroyed them. Now we save them
    // and prepend to the newly-collected quotes so they get retried.
    std::vector<PendingQuote> retainedDrops;
    m_pendingQuotes.swap(retainedDrops);  // clear m_pendingQuotes, keep drops

    const bool panicClear = m_ctx->panicked;

    for (const auto& od : m_grid->getAllOptions()) {
        if (!od) continue;

        OptionTradingDataPtr otd = od->getTradingData();
        if (otd) {
            MultiMarket& our_mkt = otd->multiMarket();
            our_mkt.clear();
            // 2026-12-08 (options-session-stop cancel fix): the enabled gate
            // is REQUIRED here — without it the disabled-state pass REFILLS
            // the desired market from the stale ourMarket (the OTD stays
            // active and isPriced through SessionStopped, and the compute
            // gate leaves the last quote in place), check_markets then sees
            // no change and NO cancel is staged for the resting orders —
            // they stayed live on the exchange through the whole break
            // (observed 2026-12-08 10:14:31).  Mirror of the futures-leg
            // P0-1 fix at :356.
            // 2026-12-10 (purge mode): same gate — purge must NOT refill
            // desired from the stale ourMarket, or the maintenance refresh
            // would re-stage quotes at stale prices instead of cancelling.
            // 2026-12-17 P1: when the position guard is disabled (confirmed
            // discrepancy), clear desired and let the normal CANCEL path run
            // through OQM cancel_only (which clears OTD currentMarket so the
            // contract requotes cleanly after the guard recovers).  The old
            // OQM-side early return froze resting orders without cancelling.
            auto oqm = otd->getQuoteManager();
            const bool guardBlocked = oqm && !oqm->isGuardOK();
            if (!guardBlocked && !panicClear && m_ctx->enabled && !purge && otd->isActive()
                && od->values(0).isPriced()) {
                our_mkt = od->values(0).ourMarket();
                // B13: Multi-source market merge - if a secondary source
                // (values slot 2) is also priced, merge its ourMarket by
                // taking the better bid/ask (original take_inner slot 2).
                if (od->values(2).isPriced()) {
                    const MultiMarket& src2 = od->values(2).ourMarket();
                    if (!src2.getBestBid().empty()) {
                        if (our_mkt.getBestBid().empty() ||
                            src2.getBestBid().px() > our_mkt.getBestBid().px())
                            our_mkt.setBid(src2.getBestBid());
                    }
                    if (!src2.getBestAsk().empty()) {
                        if (our_mkt.getBestAsk().empty() ||
                            src2.getBestAsk().px() < our_mkt.getBestAsk().px())
                            our_mkt.setAsk(src2.getBestAsk());
                    }
                }

                // E1: values(0) and values(2) can be individually valid yet
                // cross after best-bid/best-ask merging (e.g. 110/120 and
                // 90/100 -> 110/100). Clear the actual CTG desired pair HERE,
                // before check_markets; the empty desired then takes the
                // normal CANCEL path instead of OQM STP skipping an update
                // and leaving stale resting orders.
                const PriceSize mergedBid = our_mkt.getBestBid();
                const PriceSize mergedAsk = our_mkt.getBestAsk();
                if (quote_risk::withdrawCrossedPair(our_mkt)) {
                    const double now = m_ctx->getTime();
                    double& last = m_quoteCrossLast[od->getCode()];
                    if (now < last || now - last >= 30.0) {
                        last = now;
                        WTSLogger::log_by_cat("om_quote", LL_WARN,
                            "QuoteCrossGuard CTG {} bid={:.1f} ask={:.1f} — post-merge pair withdrawn",
                            od->getCode(), mergedBid.px(), mergedAsk.px());
                    }
                }
            }
        }

        const MultiMarket* desired = nullptr;
        const MultiMarket* current = nullptr;
        if (otd) {
            desired = &otd->multiMarket();
            current = &otd->getCurrentMarket();
        } else {
            desired = &od->values(0).ourMarket();
            current = &od->currentMarket();
        }

        UPDATE_TYPE utype = check_markets(*desired, *current);
        if (utype == UT_NONE) continue;

        double bidP = desired->getBestBid().px();
        int32_t bidQ = desired->getBestBid().sz();
        double askP = desired->getBestAsk().px();
        int32_t askQ = desired->getBestAsk().sz();

        PendingQuote pq;
        pq.code = od->getCode();
        pq.utype = utype;

        if (bidP > 0 && askP > 0) {
            pq.bidP = bidP;
            pq.bidQ = static_cast<uint32_t>(bidQ);
            pq.askP = askP;
            pq.askQ = static_cast<uint32_t>(askQ);
        } else if (bidP > 0) {
            pq.bidP = bidP;
            pq.bidQ = static_cast<uint32_t>(bidQ);
            pq.askP = 0;
        } else if (askP > 0) {
            pq.askP = askP;
            pq.askQ = static_cast<uint32_t>(askQ);
            pq.bidP = 0;
        } else {
            pq.isCancel = true;
        }

        pq.rank = rankOption(otd, utype);
        m_pendingQuotes.push_back(std::move(pq));
    }

    // Collect future/underlying pending quotes
    if (m_otg) {
        for (const auto& pair : m_otg->getAllUnderlyingTradingData()) {
            auto utd = pair.second;
            if (!utd) continue;
            // P0-1: when disabled (mid-day stop / hotcmd STOP / channel lost),
            // hedge-leg orders must be CANCELLED too.  Previously the
            // isActive() skip plus the unconditional our_mkt re-fill below
            // left hedge quotes live on the exchange while the strategy
            // believed it was stopped — unmonitored naked delta.  In
            // disabled (non-panic) mode keep desired empty for EVERY UTD so
            // check_markets stages UT_CANCEL against remaining current
            // markets; OQM::updateOrders(cancel_only=true) still cancels even
            // when inactive.  panicClear keeps hedges live by design (B12).
            // 2026-12-10 (purge mode): same treatment as disabled — desired
            // cleared for EVERY UTD so the per-batch maintenance refresh
            // keeps staging cancels while the feed is stale.
            // P0 (2026-12-12): FUTQMODE off must CANCEL, not merely skip.
            // `continue` skipped check_markets entirely, so the live futures
            // quotes stayed on the exchange while the operator believed that
            // leg was off — unmonitored naked delta.  The option leg already
            // cancels on QM_OFF (ourMarket cleared -> UT_CANCEL); this makes
            // the futures leg consistent.  Note this is deliberately NOT
            // gated on panicClear: panic keeps hedge legs live by design
            // (B12), but an explicit operator FUTQMODE off on a specific
            // underlying must still be honoured.
            // Clearing desired lets check_markets stage UT_CANCEL against the
            // remaining current market; drainPendingQuotes then calls
            // utd->updateOrders(cancel_only=true), and OptionQuoteManager
            // runs its cancel_only branch BEFORE the `!m_active` early return
            // (OptionQuoteManager.cpp:34-55 vs :89), so an inactive OQM still
            // cancels.  InstrumentTradingDataBase::updateOrders clears
            // m_currentMarket on a cancel_only pass, so the next batch sees
            // both sides empty -> UT_NONE (no churn).
            auto futOqm = utd->getQuoteManager();
            const bool futGuardBlocked = futOqm && !futOqm->isGuardOK();
            if ((!m_ctx->enabled && !panicClear) || purge || !utd->isActive() || futGuardBlocked) {
                utd->multiMarket().clear();
            } else {
                MultiMarket& our_mkt = utd->multiMarket();
                our_mkt = utd->ourMarket();
            }

            const MultiMarket& desired = utd->multiMarket();
            const MultiMarket& current = utd->getCurrentMarket();

            UPDATE_TYPE utype = check_markets(desired, current);
            if (utype == UT_NONE) continue;

            double bidP = desired.getBestBid().px();
            int32_t bidQ = desired.getBestBid().sz();
            double askP = desired.getBestAsk().px();
            int32_t askQ = desired.getBestAsk().sz();

            PendingQuote pq;
            pq.code = utd->getCode();
            pq.utype = utype;
            pq.isFuture = true;

            if (bidP > 0 && askP > 0) {
                pq.bidP = bidP;
                pq.bidQ = static_cast<uint32_t>(bidQ);
                pq.askP = askP;
                pq.askQ = static_cast<uint32_t>(askQ);
            } else if (bidP > 0) {
                pq.bidP = bidP;
                pq.bidQ = static_cast<uint32_t>(bidQ);
            } else if (askP > 0) {
                pq.askP = askP;
                pq.askQ = static_cast<uint32_t>(askQ);
            } else {
                pq.isCancel = true;
            }

            pq.rank = rankFuture(utd, utype);
            m_pendingQuotes.push_back(std::move(pq));
        }
    }

    // Sort by rank descending: highest priority first across options + futures
    std::sort(m_pendingQuotes.begin(), m_pendingQuotes.end(),
        [](const PendingQuote& a, const PendingQuote& b) { return a.rank > b.rank; });

    // B16: Prepend retained dropped quotes (from previous TPS-limited cycle)
    // so they get retried with high priority before new quotes.
    if (!retainedDrops.empty()) {
        m_pendingQuotes.insert(m_pendingQuotes.begin(),
            std::make_move_iterator(retainedDrops.begin()),
            std::make_move_iterator(retainedDrops.end()));
    }

    double now = m_ctx->getTime();
    if (now - m_lastTransactionUpdateTime >= 1.0) {
        m_lastTransactionUpdateTime = now;
        m_txCount = 0;
    }

    // P1 batch-4.2: veto whole-batch risk BEFORE anything is sent.  Runs on
    // the ranked batch; only pure-NEW open legs are candidates.
    applyBatchValidation();
}

// ============================================================================
// Common ranking factors shared by rankOption/rankFuture (convergence 3.5).
// Factors 1-4 (cross check, best-in-market, present-not-best) and factor 6
// (spread tightness) plus the type-weight scheme were byte-identical in the
// two rankers; they live here once.  Callers add their own factor 5
// (delta urgency) and factor 7 (context-specific bonus).
// ============================================================================
static int32_t rankCrossAndBest(const MultiMarket& our_mkt, double midpx,
                                double mktBid, double mktAsk, double tick) {
    int32_t rank = 0;
    const bool mktHasBid = mktBid > 0;
    const bool mktHasAsk = mktAsk > 0;

    // Factor 1: our bid crosses market mid
    if (our_mkt.hasBids() && midpx > 0 && (midpx < our_mkt.getBestBid().px()))
        rank += 10;
    // Factor 2: our ask crosses market mid
    if (our_mkt.hasAsks() && midpx > 0 && (midpx > our_mkt.getBestAsk().px()))
        rank += 10;

    // Factor 3: our quote is best in the market (1-tick relaxation)
    bool best_bid = isBestSide(0, our_mkt.getBestBid(), mktBid, mktHasBid, tick);
    bool best_ask = isBestSide(1, our_mkt.getBestAsk(), mktAsk, mktHasAsk, tick);
    if (best_bid || best_ask)
        rank += 5;
    // Factor 4: our quote present but NOT best
    if ((our_mkt.hasBids() && !best_bid) || (our_mkt.hasAsks() && !best_ask))
        rank += 1;

    return rank;
}

static int32_t rankTightness(const MultiMarket& our_mkt, double theo, double delta) {
    if (!our_mkt.hasBids() && !our_mkt.hasAsks()) return 0;

    double our_bid_spread = 1e6;
    double our_ask_spread = 1e6;
    if (our_mkt.hasBids())
        our_bid_spread = theo - our_mkt.getBestBid().px();
    if (our_mkt.hasAsks())
        our_ask_spread = our_mkt.getBestAsk().px() - theo;
    // B25 fix: our_bid_spread can be NEGATIVE when our bid is above theo
    // (aggressive MM quoting) — fabs() the spread and clamp the quotient,
    // otherwise delta/1e-10 overflows int32 (UB).
    double our_spread = std::min(our_bid_spread, our_ask_spread);
    double tightness = std::fabs(delta) / std::max(FP_EPSILON, std::fabs(our_spread));
    return static_cast<int32_t>(std::min(tightness, 1000.0));
}

static int32_t applyTypeWeight(int32_t rank, UPDATE_TYPE utype) {
    // Original scheme: CANCEL → +1000 (highest), UPDATE → +500,
    // NEW → 499-rank (deprioritised)
    switch (utype) {
        case UT_CANCEL:  rank += 1000; break;
        case UT_UPDATE:  rank += 500;  break;
        case UT_NEW:     rank = 499 - rank; break;
        case UT_NONE:    return 0;
        default:         break;
    }
    return rank;
}

// ============================================================================
// rankOption — priority ranking for order updates
// Faithful port of the original longbeach rankOption (7 factors + type weight).
// Crossing check uses the LIVE MARKET mid (not the theoretical value).
// ============================================================================
int32_t ControllableTradingGrid::rankOption(
    const std::shared_ptr<OptionTradingData>& otd, UPDATE_TYPE utype) {
    if (!otd) return 0;

    auto od = otd->getOptionData();
    if (!od) return 0;

    const MultiMarket& our_mkt = otd->multiMarket();
    const OptionMarket& mkt = od->getMarket();
    double midpx = od->getMid();
    double delta = od->values(0).greeks().delta();
    double tick = od->getTickSize();
    double theo = od->values(0).theo();

    int32_t rank = rankCrossAndBest(our_mkt, midpx, mkt.bid, mkt.ask, tick);

    // Factor 5: delta-based urgency (+1 per 0.1 delta, +1 extra per 0.1 above 0.5)
    rank += static_cast<int32_t>(std::ceil(10.0 * std::fabs(delta)));
    rank += static_cast<int32_t>(std::ceil(10.0 * std::max(std::fabs(delta) - 0.5, 0.0)));

    // Factor 6: spread tightness relative to theoretical value
    rank += rankTightness(our_mkt, theo, delta);

    // Factor 7: near-expiry urgency
    auto ed = od->getExpiryData();
    if (ed && ed->daysToExpiry() < 30 && ed->daysToExpiry() >= 0)
        rank += 5;

    return applyTypeWeight(rank, utype);
}

// ============================================================================
// rankFuture — priority ranking for underlying/future updates
// Faithful port of the original longbeach rankFuture (all 7 factors).
// ============================================================================
int32_t ControllableTradingGrid::rankFuture(
    const std::shared_ptr<UnderlyingTradingData>& utd, UPDATE_TYPE utype) {
    if (!utd) return 0;

    const MultiMarket& our_mkt = utd->multiMarket();

    int32_t rank = rankCrossAndBest(our_mkt, utd->getMid(),
                                    utd->getBid(), utd->getAsk(), utd->getTickSize());

    // Factor 5: futures carry one delta equivalent
    rank += 15;

    // Factor 6: spread tightness (delta=1 for futures) relative to theo mid
    rank += rankTightness(our_mkt, utd->values(0).theoPrices().mid, 1.0);

    // Factor 7: make all futures important
    rank += 5;

    return applyTypeWeight(rank, utype);
}

void ControllableTradingGrid::onRefresh() {
    refresh();
}

// ============================================================================
// P1 batch-4.2: applyBatchValidation — whole-batch pre-send risk veto.
//
// Runs after refresh() has ranked the batch.  For every pending quote that
// would OPEN a new order (no live order on that side), the leg's worst-case
// fill impact (per-expiry delta add / short add, optionally portfolio delta)
// is aggregated; the validator drops lowest-priority legs until the batch
// fits.  A dropped leg is erased from the instrument's desired market (so
// OQM never sends it) and cleared in the PendingQuote (so the TPS accounting
// and the cancel-only path see the true shape).  Cancels and updates to
// orders already live are never touched — the guard only removes risk.
// ============================================================================
void ControllableTradingGrid::applyBatchValidation() {
    if (!m_batchValidator) return;

    std::vector<BatchLeg> legs;
    legs.reserve(m_pendingQuotes.size() * 2);

    for (const auto& pq : m_pendingQuotes) {
        if (pq.isCancel) continue;

        uint32_t exp = 0;
        double deltaPerLot = 1.0;
        bool sideOpen[2] = { false, false };   // [0]=bid [1]=ask

        if (pq.isFuture) {
            if (!m_otg) continue;
            auto utd = m_otg->getUnderlyingTradingData(pq.code);
            if (!utd) continue;
            exp = utd->getExpiry();
            deltaPerLot = 1.0;
            const MultiMarket& cur = utd->getCurrentMarket();
            sideOpen[0] = pq.bidP > 0 && cur.getBestBid().empty();
            sideOpen[1] = pq.askP > 0 && cur.getBestAsk().empty();
        } else {
            auto od = m_grid->get(pq.code);
            if (!od) continue;
            exp = od->getExpiry();
            deltaPerLot = std::fabs(od->values(0).greeks().delta());
            if (deltaPerLot <= 0) deltaPerLot = 0.5;   // deep wing: be conservative
            auto otd = od->getTradingData();
            const MultiMarket* cur = otd ? &otd->getCurrentMarket() : nullptr;
            sideOpen[0] = pq.bidP > 0 && cur && cur->getBestBid().empty();
            sideOpen[1] = pq.askP > 0 && cur && cur->getBestAsk().empty();
        }

        if (sideOpen[0])
            legs.push_back({ pq.code, exp, deltaPerLot, true,
                             pq.bidQ, pq.rank });
        if (sideOpen[1])
            legs.push_back({ pq.code, exp, deltaPerLot, false,
                             pq.askQ, pq.rank });
    }

    if (legs.empty()) return;

    auto res = m_batchValidator->validate(legs);
    if (!res.anyDropped()) return;

    m_batchVetoCount += res.dropped.size();

    for (size_t k = 0; k < res.dropped.size(); ++k) {
        const BatchLeg& L = legs[res.dropped[k]];
        // Locate the pending quote for this leg (codes are unique per batch).
        for (auto& pq : m_pendingQuotes) {
            if (pq.code != L.code) continue;
            if (pq.isFuture) {
                if (!m_otg) break;
                auto utd = m_otg->getUnderlyingTradingData(pq.code);
                if (!utd) break;
                if (L.isBuy) { pq.bidP = 0; pq.bidQ = 0; utd->multiMarket().eraseBids(); }
                else         { pq.askP = 0; pq.askQ = 0; utd->multiMarket().eraseAsks(); }
            } else {
                auto od = m_grid->get(pq.code);
                auto otd = od ? od->getTradingData() : nullptr;
                if (!otd) break;
                if (L.isBuy) { pq.bidP = 0; pq.bidQ = 0; otd->multiMarket().eraseBids(); }
                else         { pq.askP = 0; pq.askQ = 0; otd->multiMarket().eraseAsks(); }
            }
            break;
        }
        WTSLogger::log_by_cat("om_quote", LL_WARN,
            "BatchValidate: veto {} {} (rank={} qty={} {})",
            L.code, L.isBuy ? "bid" : "ask", L.rank, L.qty, res.reasons[k]);
    }
}

// ============================================================================
// drainPendingQuotes — async quote submission with TPS limit
// Called from worker thread after refresh() has collected pending quotes.
// ============================================================================
void ControllableTradingGrid::drainPendingQuotes() {
    // S0-9 (2026-12-12): NO early return on an empty pending queue.  A
    // quiescent batch (desired == OTD mirror, so check_markets stages nothing)
    // used to skip BOTH the reject-retry closure and the OQM TTL /
    // cancel-ack watchdog — precisely the batches where a resting order needs
    // them.  The maintenance pass at the bottom now runs in every batch.

    // TPS limit - panic mode gets enhanced TPS for faster risk reduction
    int32_t txnLimit = m_maxTransactionsPerSec;
    if (m_ctx->panicked) txnLimit += m_maxPanicTPS;

    // Panic mode no longer cancels everything immediately.  Instead, the
    // refresh() above has already cleared all option desired markets
    // (producing UT_CANCEL quotes) while keeping future markets for hedging.
    // The normal drain loop processes these cancels with the enhanced TPS.

    bool cancelOnly = false;
    for (const auto& pq : m_pendingQuotes) {
        if (m_txCount >= txnLimit) {
            cancelOnly = true;
        }

        // When over the TPS limit, a pure NEW order carries no existing order to
        // cancel, so processing it in cancel-only mode would be a wasted pass and
        // could still leak transactions. Skip NEW quotes entirely and count the drop.
        if (cancelOnly && pq.utype == UT_NEW && !pq.isCancel) {
            ++m_txDrop;
            m_droppedQuotes.push_back(pq);  // B16: Save for retry
            continue;
        }

        if (pq.isFuture) {
            if (!m_otg) continue;
            auto utd = m_otg->getUnderlyingTradingData(pq.code);
            if (!utd || !utd->getQuoteManager()) continue;
            // B12 fix: futures stay live in cancel-only mode — they are the
            // hedge leg. Only an explicit pq.isCancel pulls future quotes.
            int32_t txns = utd->updateOrders(pq.isCancel);
            m_txCount += txns;
        } else {
            auto od = m_grid->get(pq.code);
            if (!od) continue;
            auto otd = od->getTradingData();
            if (!otd || !otd->getQuoteManager()) continue;
            int32_t txns = otd->updateOrders(pq.isCancel || cancelOnly);
            m_txCount += txns;
        }
    }

    m_pendingQuotes.clear();

    // ------------------------------------------------------------------
    // S0-9 maintenance pass — runs in EVERY batch (quiescent or not).
    //   1. TTL expiry + cancel-ack watchdog: pure cancel maintenance, driven
    //      through the OQM seams directly.  A full updateOrders() drive is
    //      deliberately NOT used here: after a TTL cancel the tracker is empty
    //      while the desired market is unchanged, so a diffing pass would
    //      immediately re-send the level the TTL just pulled (send -> TTL ->
    //      send churn).
    //   2. Retry drive (A3 reject retry + the new raw-send-failure latch):
    //      re-drives contracts whose level is unrealized behind the OTD mirror.
    //      check_markets cannot see either condition as a change.
    // ------------------------------------------------------------------
    const double now = m_ctx ? m_ctx->getTime() : 0.0;
    auto maintain = [&](InstrumentTradingDataBase* itd) {
        if (!itd) return;
        auto qm = itd->getQuoteManager();
        if (!qm) return;
        qm->scanCancelTimeouts(now);
        m_txCount += qm->expireTtl(now);

        if (!qm->isGuardOK()) return;   // guard-disabled contract only cancels (handled by refresh)
        const bool retryDue = qm->isRetryPending() && qm->getRetryDelayRemaining() <= 0;
        const bool sendFailDue = qm->isSendFailPending() && qm->getSendFailDelayRemaining() <= 0;
        if (retryDue || sendFailDue)
            m_txCount += itd->updateOrders(false);
    };
    for (const auto& od : m_grid->getAllOptions()) {
        if (!od) continue;
        maintain(od->getTradingData().get());
    }
    if (m_otg) {
        for (auto& pair : m_otg->getAllUnderlyingTradingData())
            maintain(pair.second.get());
    }

    // B16: Log drop count and retain dropped quotes for next cycle retry.
    // Dropped quotes are saved in m_droppedQuotes during the loop above,
    // then moved back to m_pendingQuotes for the next refresh() cycle.
    // refresh() now preserves them via swap + prepend.
    if (m_txDrop > 0) {
        WTSLogger::log_by_cat("om_quote", LL_WARN,
            "CTG: {} quotes dropped (TPS limit {} reached, txCount={})",
            m_txDrop, txnLimit, m_txCount);
        // Move dropped quotes back to pending for next cycle
        for (auto& pq : m_droppedQuotes) {
            m_pendingQuotes.push_back(std::move(pq));
        }
        m_droppedQuotes.clear();
        // P2-2: reset the per-batch counter — it was never cleared, so after
        // the first TPS drop every later batch re-entered the retry branch
        // and re-logged the cumulative count.
        m_txDrop = 0;
    }
}

} // namespace wt_option
