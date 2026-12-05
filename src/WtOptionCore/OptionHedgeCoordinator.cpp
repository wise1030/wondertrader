#include "WTSLogger.h"
#include <algorithm>
#include "OptionHedgeCoordinator.h"

#include <cmath>

namespace wt_option {

void OptionHedgeCoordinator::configure(const DeltaHedgeExecutor::Config& cfg,
                                       double deltaPerLot, std::string hedgeCode,
                                       SendFn send, PriceFn price, LogFn log)
{
    m_cfg = cfg;
    m_cfg.deltaPerLot = deltaPerLot;
    m_code = std::move(hedgeCode);
    m_send = std::move(send);
    m_price = std::move(price);
    m_log = std::move(log);
}

void OptionHedgeCoordinator::setHedgeCode(std::string code)
{
    m_code = std::move(code);
}

void OptionHedgeCoordinator::setDeltaPerLot(double v)
{
    m_cfg.deltaPerLot = v;
}

// L1 (live-pressure-test-review 12-01): the quote fn returns a raw mid that
// can sit on a half tick (SHFE.cu.2701 mid 92435 vs tick 10 — exchange
// rejected the bail-out hedge twice and the risk disposal stalled 6s until
// the mid drifted onto a tick). Round AWAY from the mid in the order
// direction: a BUY pays the up-tick, a SELL the down-tick, so alignment
// never turns a hedge into a passive order that misses. An already-aligned
// price (e.g. the close-flatten ask+N*tick) passes through unchanged. The
// 1e-6 slop absorbs float noise around an exact tick on ~1e5 prices.
double OptionHedgeCoordinator::alignPx(const std::string& code, double px,
                                       bool isBuy) const
{
    if (!m_tickSize || !(px > 0)) return px;
    const double tick = m_tickSize(code);
    if (!(tick > 0)) return px;
    const double rounded = isBuy ? std::ceil(px / tick - 1e-6) * tick
                                 : std::floor(px / tick + 1e-6) * tick;
    return rounded > 0 ? rounded : px;
}

bool OptionHedgeCoordinator::check(double nowSec, double portfolioDelta)
{
    return check(m_cfg, nowSec, portfolioDelta, 0);
}

bool OptionHedgeCoordinator::fireLeg(int legIdx, const std::string& code,
                                     double netDelta, double nowSec,
                                     double priceOverride)
{
    if (!m_send || !m_price || code.empty()) return false;
    if (!(m_cfg.deltaPerLot > 0)) return false;

    // P1 follow-up: reject-streak backoff gate (audit 11-20 night session).
    // The MULTI-LEG path (fireLeg) bypassed the gate placed in check() —
    // production runs multi-leg, so the gate never fired and a dead account
    // limit got hammered every cooldown tick (518 fires / 12 min observed).
    // Backoff multiplies the base cooldown by 2^rejectStreak (cap 32x,
    // 3s-ish base -> ~96s), reset by any fill/cancel terminal.
    {
        const double factor = static_cast<double>(1 << std::min(m_rejectStreak, 5));
        const double lastFire = legIdx < 0 ? m_sharedLastFire : m_legLastFire[legIdx];
        if (nowSec - lastFire < m_cfg.cooldownSec * factor) return false;
    }

    // v3 risk-tier: the strategy's expDeltaFn already nets the per-expiry
    // targ_delta out of netDelta (decide's targetDelta stays 0 here); the
    // armed bail-out threshold replaces the daily threshold when set.
    DeltaHedgeExecutor::Config legCfg = m_cfg;
    if (m_effThreshold > 0) legCfg.thresholdDelta = m_effThreshold;
    const HedgeContext hctx = buildHedgeContext(code);
    HedgeDecision d = m_executeUnit->decide(legCfg, netDelta, nowSec,
                                                 legIdx < 0 ? m_sharedLastFire
                                                            : m_legLastFire[legIdx],
                                                 &hctx);
    if (!d.fire) return false;
    // v3 risk-tier: the strategy's expDeltaFn already nets the per-expiry
    // targ_delta out of netDelta, so the leg decision is target-relative by
    // construction (decide's targetDelta must stay 0 here).
    if (m_cfg.targetDelta != 0) {
        // strategy-side targets flow through netDelta; recompute direction
        // defensively if a legacy config still sets one.
    }

    double px = (priceOverride > 0) ? priceOverride : m_price(code);
    px = alignPx(code, px, d.isBuy);   // L1: never send a half-tick hedge price
    if (!(px > 0)) return false;

    const std::vector<uint32_t> ids = m_send(code, d.isBuy, px, d.qty);
    if (ids.empty()) return false;

    bool insertedAny = false;
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        for (uint32_t id : ids) {
            if (id != 0) {
                // delta this order will add once filled (sign included)
                const double tgt = (d.isBuy ? 1.0 : -1.0) * d.qty * m_cfg.deltaPerLot;
                m_inflight.emplace(id, InflightRec{legIdx, tgt, nowSec});
                insertedAny = true;
            }
        }
    }
    if (!insertedAny) return false;

    if (legIdx < 0) m_sharedLastFire = nowSec;
    else            m_legLastFire[legIdx] = nowSec;
    m_lastFire = nowSec;
    if (m_log) {
        m_log("DeltaHedger fired: " + code + (d.isBuy ? " BUY " : " SELL ")
              + std::to_string(d.qty) + "@" + std::to_string(px)
              + " (" + d.reason + ") ids=" + std::to_string(ids.size()));
    }
    return true;
}

size_t OptionHedgeCoordinator::checkMulti(double nowSec,
                                          const ExpDeltaFn& expDeltaFn,
                                          const ExpDeltaFn& portfolioNetFn)
{
    expireInflight(nowSec);   // ⑧: lost terminals must not latch a leg forever
    if (m_legs.empty())
        return check(nowSec, portfolioNetFn(0)) ? 1 : 0;

    if (m_legLastFire.size() != m_legs.size())
        m_legLastFire.assign(m_legs.size(), -1e9);

    size_t fired = 0;
    for (size_t i = 0; i < m_legs.size(); ++i) {
        {
            std::lock_guard<std::mutex> lk(m_mtx);
            bool legInflight = false;
            for (const auto& kv : m_inflight) {
                if (kv.second.legIdx == static_cast<int>(i)) { legInflight = true; break; }
            }
            if (legInflight) continue;
        }
        const double d = expDeltaFn(m_legs[i].exp);
        if (fireLeg(static_cast<int>(i), m_legs[i].code, d, nowSec))
            ++fired;
    }

    // Shared residual leg: portfolio net minus the target delta of every
    // exclusive leg's in-flight order — the two tiers never double-hedge.
    // Compute under the lock, fire OUTSIDE it (fireLeg re-locks).
    if (!m_sharedCode.empty()) {
        bool skip = false;
        double residual = 0.0;
        {
            std::lock_guard<std::mutex> lk(m_mtx);
            for (const auto& kv : m_inflight) {
                if (kv.second.legIdx < 0) { skip = true; break; }
            }
            if (!skip) {
                residual = portfolioNetFn(0);
                for (const auto& kv : m_inflight)
                    residual -= kv.second.targetDelta;
            }
        }
        if (!skip && fireLeg(-1, m_sharedCode, residual, nowSec))
            ++fired;
    }
    return fired;
}

bool OptionHedgeCoordinator::check(const DeltaHedgeExecutor::Config& cfg,
                                   double nowSec, double portfolioDelta,
                                   double priceOverride)
{
    if (!m_send || !m_price || m_code.empty()) return false;
    expireInflight(nowSec);   // ⑧: lost terminals must not latch a leg forever
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        if (!m_inflight.empty()) return false;   // one batch at a time
    }
    if (!(cfg.deltaPerLot > 0)) return false;

    // v3 risk-tier: hedge against the operator target (targ_delta, the same
    // anchor the L3 quote shift pulls toward), not a hardcoded 0.
    DeltaHedgeExecutor::Config eff = cfg;
    eff.targetDelta = static_cast<int32_t>(m_targetDelta);

    // P1 follow-up: backoff gate (see onTerminal).  decide() still applies
    // the base cooldown; this multiplies it by 2^rejectStreak (cap 32x).
    {
        const double factor = static_cast<double>(1 << std::min(m_rejectStreak, 5));
        if (nowSec - m_lastFire < cfg.cooldownSec * factor) return false;
    }

    const HedgeContext hctx = buildHedgeContext(m_code);
    HedgeDecision d = m_executeUnit->decide(eff, portfolioDelta,
                                                 nowSec, m_lastFire, &hctx);
    if (!d.fire) return false;

    const double px = alignPx(m_code,
        (priceOverride > 0) ? priceOverride : m_price(m_code), d.isBuy);
    if (!(px > 0)) return false;

    const std::vector<uint32_t> ids = m_send(m_code, d.isBuy, px, d.qty);
    if (ids.empty()) return false;

    bool insertedAny = false;
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        for (uint32_t id : ids) {
            if (id != 0) {
                m_inflight.emplace(id, InflightRec{-1, 0.0, nowSec});
                insertedAny = true;
            }
        }
    }
    if (!insertedAny) return false;

    m_lastFire = nowSec;
    if (m_log) {
        m_log("DeltaHedger fired: " + m_code + (d.isBuy ? " BUY " : " SELL ")
              + std::to_string(d.qty) + "@" + std::to_string(px)
              + " (" + d.reason + ") ids=" + std::to_string(ids.size())
              + " backoff=2^" + std::to_string(m_rejectStreak));
    }
    return true;
}

void OptionHedgeCoordinator::onTerminal(uint32_t localid, TermAction action)
{
    std::lock_guard<std::mutex> lk(m_mtx);
    m_inflight.erase(localid);
    // P1 follow-up: exponential backoff on consecutive hedge-order entrust
    // rejects (see header).  Option OQM terminals are Ignore — they used to
    // reset the streak on every reprice, neutralising the backoff.
    switch (action) {
    case TermAction::Reject:
        ++m_rejectStreak;
        WTSLogger::log_by_cat("om_hedge", LL_DEBUG,
            "HedgeCoordinator: reject streak -> {}", m_rejectStreak);
        break;
    case TermAction::Reset:
        if (m_rejectStreak != 0) {
            WTSLogger::log_by_cat("om_hedge", LL_DEBUG,
                "HedgeCoordinator: streak reset (hedge order terminal)");
            m_rejectStreak = 0;
        }
        break;
    case TermAction::Ignore:
        break;
    }
}

bool OptionHedgeCoordinator::hasInflight() const
{
    std::lock_guard<std::mutex> lk(m_mtx);
    return !m_inflight.empty();
}

// ============================================================================
// expireInflight — ⑧ (live-pressure-test): the check()/checkMulti gates
// return silently while any in-flight entry exists, so a hedge order whose
// terminal report is lost (SimNow drops ~50% of acks) would block its leg
// for the whole session. Drop entries older than the configured timeout and
// surface the event through the coordinator log.
// ============================================================================
void OptionHedgeCoordinator::expireInflight(double nowSec)
{
    if (m_inflightTimeoutSec <= 0) return;
    std::lock_guard<std::mutex> lk(m_mtx);
    for (auto it = m_inflight.begin(); it != m_inflight.end();) {
        const double age = nowSec - it->second.sentSec;
        if (age > m_inflightTimeoutSec) {
            if (m_log) {
                m_log("DeltaHedger: in-flight id=" + std::to_string(it->first) +
                      " expired after " + std::to_string((long long)age) +
                      "s — clearing latch (terminal lost?)");
            }
            it = m_inflight.erase(it);
        } else {
            ++it;
        }
    }
}

std::vector<uint32_t> OptionHedgeCoordinator::inflightIds() const
{
    std::lock_guard<std::mutex> lk(m_mtx);
    std::vector<uint32_t> ids;
    ids.reserve(m_inflight.size());
    for (const auto& kv : m_inflight) ids.push_back(kv.first);
    return ids;
}

} // namespace wt_option
