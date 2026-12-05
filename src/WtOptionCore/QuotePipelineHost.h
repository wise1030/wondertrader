/*!
 * \file QuotePipelineHost.h
 * \brief Quote-pipeline batch orchestration (§3.1 decomposition step 5,
 *        framework-alignment-upgrade-plan-20261204).
 *
 * The on_batch_complete pipeline is the strategy's core (~500 lines, ~40
 * operations).  It is decomposed INCREMENTALLY: self-contained sub-blocks are
 * extracted here one at a time (each behavior-preserving, ctest+golden
 * verified), rather than a wholesale high-risk rewrite of the quote path.
 *
 * Increment 5a: combo-order timeout/lifecycle management.
 */
#pragma once

#include "ComboOrders.h"

#include <memory>
#include <vector>

namespace wt_option {

class QuotePipelineHost {
public:
    /// Combo-order timeout sweep + lifecycle pruning (extracted verbatim from
    /// on_batch_complete).  Spread/Syn/Simul combos that time out are
    /// cancelled with an explicit reason; combos stay in the active list
    /// until every leg/top-up/unwind id reaches a terminal state.
    static void manageComboTimeouts(std::vector<ComboOrderPtr>& activeCombos) {
        if (activeCombos.empty()) return;
        std::vector<ComboOrderPtr> stillActive;
        for (auto& combo : activeCombos) {
            // Check timeout for spread combos
            auto spread = std::dynamic_pointer_cast<SpreadComboOrder>(combo);
            if (spread && spread->isActive() && spread->checkTimeout()) {
                spread->cancelReason = "own timeout (leg never traded — check entrust rejects / replay random-cancel)";
                spread->cancelAll();
            }
            auto syn = std::dynamic_pointer_cast<SynComboOrder>(combo);
            if (syn && syn->isActive() && syn->checkTimeout()) {
                syn->cancelReason = "own timeout";
                syn->cancelAll();
            }
            auto sim = std::dynamic_pointer_cast<SimulComboOrder>(combo);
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
        activeCombos = std::move(stillActive);
    }
};

} // namespace wt_option
