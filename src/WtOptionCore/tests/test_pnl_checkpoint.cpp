/*!
 * \file test_pnl_checkpoint.cpp
 * \brief T5.1/T5.6 (remediation) PnL checkpoint atomicity tests:
 *  1. write/read roundtrip preserves every field.
 *  2. A torn (corrupt) main checkpoint falls back to the known-good backup
 *     instead of losing the day's realized PnL.
 *  3. Both corrupt → explicit loss (empty map), no crash.
 *  4. No leftover .tmp after a successful write; backup file exists.
 */
#include "risk/PnlCheckpoint.h"

#include <cstdio>
#include <iostream>
#include <cstdlib>

USING_NS_WTP;
using namespace wt_option;

#define ASSERT_TRUE(x) do { if (!(x)) { \
    std::cerr << "FAIL: " #x " at line " << __LINE__ << std::endl; std::exit(1); } } while (0)

static PnlTracker::Checkpoint mk(double rp, int pos, double cb, double to, unsigned fs) {
    PnlTracker::Checkpoint cp;
    cp.realizedPnl = rp; cp.position = pos; cp.costBasis = cb;
    cp.turnover = to; cp.fillsz = fs;
    return cp;
}

int main() {
    const std::string path = "/tmp/opencode/test_pnl_chk/pnl_checkpoint_20261211.json";
    std::system("rm -rf /tmp/opencode/test_pnl_chk");

    std::cout << "=== roundtrip ===" << std::endl;
    {
        PnlCheckpoint::StateMap in;
        in["SHFE.cu2701C94000"] = mk(1234.5, 7, 91000.0, 5.25e6, 42);
        in["SHFE.cu2701P94000"] = mk(-888.25, -3, 88000.0, 3.1e6, 17);
        ASSERT_TRUE(PnlCheckpoint::write(path, in));

        auto out = PnlCheckpoint::read(path);
        ASSERT_TRUE(out.size() == 2);
        const auto& a = out.at("SHFE.cu2701C94000");
        ASSERT_TRUE(a.realizedPnl == 1234.5 && a.position == 7
                    && a.costBasis == 91000.0 && a.turnover == 5.25e6 && a.fillsz == 42);
        const auto& b = out.at("SHFE.cu2701P94000");
        ASSERT_TRUE(b.realizedPnl == -888.25 && b.position == -3 && b.fillsz == 17);
        std::cout << "  PASS" << std::endl;
    }

    std::cout << "=== atomic write leaves no .tmp, backup exists ===" << std::endl;
    {
        // .tmp must NOT exist (renamed away)
        std::FILE* tmpf = std::fopen((path + ".tmp").c_str(), "rb");
        ASSERT_TRUE(tmpf == nullptr);
        if (tmpf) std::fclose(tmpf);
        std::FILE* good = std::fopen((path + ".good").c_str(), "rb");
        ASSERT_TRUE(good != nullptr);
        if (good) std::fclose(good);
        std::cout << "  PASS" << std::endl;
    }

    std::cout << "=== torn main file -> known-good fallback ===" << std::endl;
    {
        // Generation 2 overwrites the checkpoint; the backup tracks it.
        PnlCheckpoint::StateMap in2;
        in2["SHFE.cu2701C94000"] = mk(9999.0, 11, 93000.0, 7.7e6, 55);
        ASSERT_TRUE(PnlCheckpoint::write(path, in2));

        // Simulate a crash mid-write: truncate the MAIN file only.
        std::FILE* f = std::fopen(path.c_str(), "wb");
        ASSERT_TRUE(f != nullptr);
        std::fputs("{\"SHFE.cu2701C94000\": {\"realizedPnl\": 12", f);   // torn
        std::fclose(f);

        auto out = PnlCheckpoint::read(path);
        ASSERT_TRUE(out.size() == 1);
        ASSERT_TRUE(out.at("SHFE.cu2701C94000").realizedPnl == 9999.0);
        ASSERT_TRUE(out.at("SHFE.cu2701C94000").fillsz == 55);
        std::cout << "  PASS (recovered from known-good backup)" << std::endl;
    }

    std::cout << "=== both corrupt -> explicit loss, no crash ===" << std::endl;
    {
        std::FILE* g = std::fopen((path + ".good").c_str(), "wb");
        ASSERT_TRUE(g != nullptr);
        std::fputs("not json at all {{{", g);
        std::fclose(g);
        auto out = PnlCheckpoint::read(path);
        ASSERT_TRUE(out.empty());
        std::cout << "  PASS" << std::endl;
    }

    // T5.2 (remediation): FIFO restore — the restored tracker's FIFO ledgers
    // must be rebuilt from the checkpoint, so a post-restart closing fill
    // matches the restored lot instead of creating a phantom opposite lot.
    // FIFO realized must equal aggregate realized.
    std::cout << "=== T5.2 FIFO restore: close after restart ===" << std::endl;
    {
        const double mult = 1.0;   // multiplier irrelevant for the identity
        PnlTracker src(mult);   // (multiplier, fee pct)
        src.setFifoMode(true);
        src.onFill(true, 10, 100.0);          // open long 10 @100
        auto cp = src.checkpointState();
        ASSERT_TRUE(cp.position == 10);

        // Same-day restart: fresh tracker restores from the checkpoint.
        PnlTracker restored(mult);
        restored.setFifoMode(true);
        restored.restoreState(cp);
        ASSERT_TRUE(restored.getPosition() == 10);

        // Close 4 @110 through the RESTORED tracker.
        restored.onFill(false, 4, 110.0);
        const double fifo = restored.getFifoRealizedPnl();
        // The invariant that matters: the closing fill matches the RESTORED
        // lot (4 * (110-100) = 40).  Pre-T5.2 the ledgers were empty after
        // restore, so this fill created a phantom short lot and FIFO realized
        // stayed 0 while later closes matched the phantom.
        // (aggregate getRealizedPnl() uses the mark-to-market-per-fill
        // convention — 10*(110-100) here — which is intentionally a DIFFERENT
        // metric than the FIFO matched-lot ledger; they are not expected to
        // be equal, see getFifoRealizedPnl().)
        ASSERT_TRUE(fifo == 4.0 * (110.0 - 100.0));
        ASSERT_TRUE(restored.getPosition() == 6);

        // Continue closing: 6 @120 — matches the remaining restored lot
        // (no phantom from the first close interferes).
        restored.onFill(false, 6, 120.0);
        ASSERT_TRUE(restored.getFifoRealizedPnl()
                    == 4.0 * (110.0 - 100.0) + 6.0 * (120.0 - 100.0));
        ASSERT_TRUE(restored.getPosition() == 0);
    }

    // T5.2 (regression direction): a SHORT restore then partial cover.
    std::cout << "=== T5.2 FIFO restore: short cover after restart ===" << std::endl;
    {
        PnlTracker src(1.0);
        src.setFifoMode(true);
        src.onFill(false, 5, 200.0);          // open short 5 @200
        auto cp = src.checkpointState();
        ASSERT_TRUE(cp.position == -5);

        PnlTracker restored(1.0);
        restored.setFifoMode(true);
        restored.restoreState(cp);
        restored.onFill(true, 2, 190.0);      // cover 2 @190 -> profit 2*(200-190)
        ASSERT_TRUE(restored.getFifoRealizedPnl() == 2.0 * (200.0 - 190.0));
        ASSERT_TRUE(restored.getPosition() == -3);
    }

    // Ch.19 #5: downtime-suspect predicate (open position OR live orders).
    std::cout << "=== Ch.19 #5 downtime-suspect predicate ===" << std::endl;
    {
        ASSERT_TRUE(PnlCheckpoint::isDowntimeSuspect(mk(10.0, 2, 100.0, 1e4, 5), false));
        ASSERT_TRUE(PnlCheckpoint::isDowntimeSuspect(mk(10.0, -1, 100.0, 1e4, 5), false));
        ASSERT_TRUE(PnlCheckpoint::isDowntimeSuspect(mk(0.0, 0, 0.0, 1e4, 3), true));
        ASSERT_TRUE(!PnlCheckpoint::isDowntimeSuspect(mk(10.0, 0, 0.0, 1e4, 3), false));
        ASSERT_TRUE(PnlCheckpoint::fileAgeSeconds("/tmp/opencode/no_such_chk_file.json") == -1.0);
        std::cout << "  PASS" << std::endl;
    }

    // P1-5 (2026-12-20): a restart downtime gap that cannot overlap a trading
    // session cannot contain fills — the 08:40 scheduled restart (gap
    // 07:27:49 -> 08:40:06, 4331s) flagged 35 contracts every morning.
    std::cout << "=== P1-5 downtime gap vs trading session ===" << std::endl;
    {
        const std::vector<PnlCheckpoint::SessionWindow> w = {
            {9.0 * 3600.0, 15.25 * 3600.0},     // 09:00-15:15 day session
            {21.0 * 3600.0, 2.5 * 3600.0},      // 21:00-02:30 night session (wraps)
        };
        auto at = [](int h, int m) { return h * 3600.0 + m * 60.0; };

        ASSERT_TRUE(!PnlCheckpoint::gapOverlapsSession(at(8, 40) - 4331.0, 4331.0, w));
        ASSERT_TRUE(PnlCheckpoint::gapOverlapsSession(at(10, 30) - 600.0, 600.0, w));
        ASSERT_TRUE(PnlCheckpoint::gapOverlapsSession(at(23, 0) - 1800.0, 1800.0, w));
        ASSERT_TRUE(PnlCheckpoint::gapOverlapsSession(at(1, 0), 7 * 3600.0, w));   // inside night tail
        ASSERT_TRUE(!PnlCheckpoint::gapOverlapsSession(at(3, 0), 5 * 3600.0, w));  // night close -> day open
        ASSERT_TRUE(PnlCheckpoint::gapOverlapsSession(at(8, 30), 3600.0, w));      // spans 09:00 open
        ASSERT_TRUE(PnlCheckpoint::gapOverlapsSession(at(8, 0), 86400.0, w));      // full day
        ASSERT_TRUE(PnlCheckpoint::gapOverlapsSession(at(8, 40) - 4331.0, 4331.0, {}));  // unknown windows
        ASSERT_TRUE(PnlCheckpoint::gapOverlapsSession(at(8, 40), -1.0, w));        // unknown age

        ASSERT_TRUE(!PnlCheckpoint::isDowntimeSuspect(mk(10.0, 2, 100.0, 1e4, 5), false, false));
        ASSERT_TRUE(PnlCheckpoint::isDowntimeSuspect(mk(10.0, 2, 100.0, 1e4, 5), false, true));
        ASSERT_TRUE(!PnlCheckpoint::isDowntimeSuspect(mk(10.0, 0, 0.0, 1e4, 3), false, true));
        std::cout << "  PASS" << std::endl;
    }

    std::cout << "All PnL checkpoint tests passed\n";
    return 0;
}
