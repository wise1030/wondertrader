/*!
 * \file test_pnl_checkpoint.cpp
 * \brief T5.1/T5.6 (remediation) PnL checkpoint atomicity tests:
 *  1. write/read roundtrip preserves every field.
 *  2. A torn (corrupt) main checkpoint falls back to the known-good backup
 *     instead of losing the day's realized PnL.
 *  3. Both corrupt → explicit loss (empty map), no crash.
 *  4. No leftover .tmp after a successful write; backup file exists.
 */
#include "../PnlCheckpoint.h"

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

    std::cout << "All PnL checkpoint tests passed\n";
    return 0;
}
