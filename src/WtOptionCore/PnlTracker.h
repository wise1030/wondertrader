/*!
 * \file PnlTracker.h
 * \brief Per-instrument PnL tracker — tick-by-tick mark-to-mid
 *
 * Migrated from quantbox optioncore/PnlTracker.h (52 lines).
 * Business logic preserved: onBookChanged → unrealized = lastpnl + mult*pos*(mid-lastfillpx);
 * onFill → realized += mult*pos*(fillpx-lastfillpx) - fees.
 * Replaces: IBookListener → onPriceUpdate(bid,ask), IFillListener → onFill(isBuy,qty,price).
 */
#pragma once

#include <cstdint>
#include <cmath>
#include <string>
#include <memory>
#include <deque>
#include <fstream>

namespace wt_option {

class PnlTracker {
public:
    PnlTracker(double multiplier = 1.0);

    /// Session-boundary reset.  Realized PnL, turnover, fill counters and FIFO
    /// ledgers restart at zero; an optional carried position/cost basis is set
    /// for the new session.  This keeps daily-loss limits daily even when the
    /// process stays alive across sessions.
    void resetSession(int32_t carriedPosition = 0, double costBasis = 0.0);

    // B5: enable FIFO matching mode (quantbox FillDequeLedger absorption).
    // In FIFO mode every fill is matched against the head of the opposite
    // side's deque to realize PnL per matched pair, in addition to the
    // incremental aggregate path.
    void setFifoMode(bool on) { m_fifoMode = on; }
    bool isFifoMode() const { return m_fifoMode; }

    // Set fee percentage (e.g. 0.0001 = 1bp)
    void setFeePct(double feepct) { m_feepct = feepct; }

    /// Contract facts may arrive after tracker creation (dynamic discovery).
    /// Update the money multiplier before any fill is recorded.
    void setMultiplier(double multiplier) {
        if (std::isfinite(multiplier) && multiplier > 0)
            m_multiplier = multiplier;
    }

    // Call on every tick/book update (unrealized PnL)
    void onPriceUpdate(double bid, double ask);

    // Call on every fill (realized PnL)
    void onFill(bool isBuy, uint32_t qty, double price);

    // Initialize overnight position with previous close as cost basis
    void initPosition(int32_t position, double costBasis);

    // Queries
    double getCurTurnover() const { return m_curturnover; }
    double getCurPnl() const { return m_curpnl; }
    double getRealizedPnl() const { return m_lastpnl; }
    uint32_t getFillSize() const { return m_fillsz; }
    int32_t getPosition() const { return m_lastpos; }
    double getLastFillPrice() const { return m_lastfillpx; }

    // B5: weighted average entry price (quantbox MarkerToMarket absorption).
    // Increases weighted by qty on adds; decreases at avg price on reduces;
    // resets when flat.
    double getWeightedEntryPrice() const { return m_wavgEntryPx; }

    // B5: realized PnL from FIFO matching only (0 when mode disabled)
    double getFifoRealizedPnl() const { return m_fifoRealized; }

    // B5/C5: dump session fill ledger (FIFO pairs) as CSV. Returns rows written.
    size_t dumpLedgerCsv(const std::string& path) const;

    // §2.3 (framework-alignment-upgrade-plan-20261204): PnL state checkpoint.
    // The intra-day realized PnL / cost basis / turnover / fill count are
    // persisted so a same-day restart restores them instead of re-initializing
    // to zero (which would hide pre-restart losses from the daily-loss limit).
    struct Checkpoint {
        double realizedPnl = 0;
        int32_t position = 0;
        double costBasis = 0;      // last fill price
        double turnover = 0;
        uint32_t fillsz = 0;
    };
    Checkpoint checkpointState() const {
        return Checkpoint{m_lastpnl, m_lastpos, m_lastfillpx, m_curturnover, m_fillsz};
    }
    /// Restore a checkpoint (same-day restart).  On a restart the position
    /// book is empty until the broker snapshot arrives, so the position is
    /// restored from the checkpoint too (no fills can happen during the
    /// downtime, so it matches the broker); the caller marks the tracker
    /// inited so the broker snapshot does NOT re-initialize and wipe the
    /// restored realized PnL / cost basis.  FIFO ledgers are not checkpointed
    /// (the incremental aggregate path carries the realized total).
    void restoreState(const Checkpoint& cp) {
        m_lastpnl = cp.realizedPnl;
        m_lastpos = cp.position;
        m_lastfillpx = cp.costBasis;
        m_curturnover = cp.turnover;
        m_fillsz = cp.fillsz;
        m_curpnl = cp.realizedPnl;   // unrealized recomputed on next price update
        m_wavgEntryQty = static_cast<double>(cp.position);
        m_wavgEntryPx = cp.position != 0 ? cp.costBasis : 0.0;
        // T5.2 (remediation): rebuild the FIFO ledgers from the restored
        // position — otherwise a same-day restart in FIFO mode leaves the
        // ledgers EMPTY and the first closing fill matches nothing, pushing
        // a phantom opposite-direction lot that corrupts every later FIFO
        // realized PnL.  The lot price is the checkpointed last-fill price
        // (cost basis) — an approximation, same convention as initPosition's
        // broker-basis adoption (P1-5).
        m_fifoBid.clear();
        m_fifoAsk.clear();
        if (cp.position > 0)
            m_fifoBid.push_back({cp.costBasis, static_cast<uint32_t>(cp.position)});
        else if (cp.position < 0)
            m_fifoAsk.push_back({cp.costBasis, static_cast<uint32_t>(-cp.position)});
    }

private:
    struct FillRec { double px; uint32_t qty; };
    void fifoMatch(bool isBuy, uint32_t qty, double price);
    void updateWeightedEntry(bool isBuy, uint32_t qty, double price);

    double m_multiplier;
    double m_feepct;
    double m_curturnover;
    double m_curpnl;     // current total PnL (realized + unrealized)
    double m_lastpnl;    // realized PnL
    int32_t m_lastpos;
    uint32_t m_fillsz;
    double m_lastfillpx;

    // B5: FIFO matching state
    bool m_fifoMode = false;
    std::deque<FillRec> m_fifoBid;   // open longs awaiting match
    std::deque<FillRec> m_fifoAsk;   // open shorts awaiting match
    double m_fifoRealized = 0;

    // B5: weighted entry price
    double m_wavgEntryQty = 0;   // signed basis quantity backing the average
    double m_wavgEntryPx = 0;
};

using PnlTrackerPtr = std::shared_ptr<PnlTracker>;

} // namespace wt_option
