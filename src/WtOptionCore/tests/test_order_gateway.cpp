// 2026-12-09: OrderGateway send-style / venue routing regression tests.
//
// Locks the 12-09 incident pattern: an OQM created BEFORE the send-style
// config settled must never route a futures contract into the quote API.
// The gateway resolves style + venue capability AT SEND TIME; missing
// resolvers default to the order path (safe direction).

#include "OrderGateway.h"

#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

using namespace wt_option;

namespace {

struct Probe {
    int quoteCalls = 0;
    int orderCalls = 0;
    std::vector<std::string> orderCodes;
    std::vector<bool> orderSides;   // true = buy
    // T3.5: submitOrder return override — empty = single id {9000+call#};
    // non-empty = the next order call returns exactly these ids (split leg).
    std::vector<uint32_t> nextIds;
    // T3.5: gateway orderIssued side-channel capture.
    std::vector<uint32_t> issuedIds;
    std::vector<std::string> issuedCodes;
    bool wireIssued = true;         // false = legacy wiring (no 5th handler)
    int issuedBatchCalls = 0;       // T3.5: full-vector batch calls
    std::vector<uint32_t> issuedBatchIds;

    OrderGateway::Handlers handlers() {
        OrderGateway::Handlers h{
            [this](const std::string& code, double bidP, uint32_t bidQ,
                   double askP, uint32_t askQ) {
                ++quoteCalls;
                return std::make_pair(101, 102);
            },
            [this](const std::string& code, bool isBuy, double price,
                   uint32_t qty) {
                ++orderCalls;
                orderCodes.push_back(code);
                orderSides.push_back(isBuy);
                if (!nextIds.empty()) return nextIds;
                return std::vector<uint32_t>{9000 + orderCalls};
            },
            [this](uint32_t localid) { return true; },
            [this](const std::string& code) { return 0; },
            nullptr,
        };
        if (wireIssued) {
            h.orderIssued = [this](const std::string& code, bool isBuy,
                                   double price, uint32_t qty,
                                   const std::vector<uint32_t>& ids) {
                issuedBatchCalls++;
                issuedBatchIds = ids;      // capture the full vector per call
                for (uint32_t id : ids)
                    if (id != 0) {
                        issuedCodes.push_back(code);
                        issuedIds.push_back(id);
                    }
            };
        }
        return h;
    }
};

int g_failures = 0;
void check(bool cond, const char* what) {
    if (cond) {
        std::printf("  OK   %s\n", what);
    } else {
        std::printf("  FAIL %s\n", what);
        ++g_failures;
    }
}

} // namespace

int main() {
    std::printf("[1] paired + quote-capable (option) -> quote handler\n");
    {
        Probe p;
        OrderGateway gw(p.handlers());
        gw.setStyleResolver([](const std::string&) {
            return OrderGateway::SendStyle::Paired;
        });
        gw.setQuoteCapableFn([](const std::string& code) {
            return code.find(".C.") != std::string::npos
                || code.find(".P.") != std::string::npos;
        });
        auto ids = gw.submitQuote("SHFE.cu2701.C.94000", 1900.0, 2, 1910.0, 2);
        check(p.quoteCalls == 1 && p.orderCalls == 0, "one quote call, zero orders");
        check(ids.first == 101 && ids.second == 102, "quote pair ids returned");
    }

    std::printf("[2] paired intent on a FUTURES (not quote-capable) -> split into order legs\n");
    {
        Probe p;
        OrderGateway gw(p.handlers());
        gw.setStyleResolver([](const std::string&) {
            return OrderGateway::SendStyle::Paired;   // even "wrong" style is safe
        });
        gw.setQuoteCapableFn([](const std::string&) { return false; });
        auto ids = gw.submitQuote("SHFE.cu.2701", 94020.0, 2, 94040.0, 2);
        check(p.quoteCalls == 0, "quote handler NEVER called for futures");
        check(p.orderCalls == 2, "split into two order legs");
        check(p.orderSides[0] == true && p.orderSides[1] == false, "buy leg then sell leg");
        check(ids.first == 9001 && ids.second == 9002, "leg ids mapped to pair");
    }

    std::printf("[3] buy_sell style -> order legs regardless of venue capability\n");
    {
        Probe p;
        OrderGateway gw(p.handlers());
        gw.setStyleResolver([](const std::string&) {
            return OrderGateway::SendStyle::BuySell;
        });
        gw.setQuoteCapableFn([](const std::string&) { return true; });
        auto ids = gw.submitQuote("SHFE.cu2701.C.94000", 1900.0, 1, 1910.0, 1);
        check(p.quoteCalls == 0 && p.orderCalls == 2, "buy_sell always splits");
        check(ids.first == 9001 && ids.second == 9002, "leg ids mapped");
    }

    std::printf("[4] NO resolvers wired (OQM created before config settled) -> safe default order path\n");
    {
        Probe p;
        OrderGateway gw(p.handlers());   // creation-order independence
        auto ids = gw.submitQuote("SHFE.cu.2701", 94020.0, 2, 94040.0, 2);
        check(p.quoteCalls == 0 && p.orderCalls == 2,
              "missing resolvers default to the order path (futures-safe)");
    }

    std::printf("[5] submitLeg is ALWAYS an order, even for quote-capable options\n");
    {
        Probe p;
        OrderGateway gw(p.handlers());
        gw.setStyleResolver([](const std::string&) {
            return OrderGateway::SendStyle::Paired;
        });
        gw.setQuoteCapableFn([](const std::string&) { return true; });
        auto id = gw.submitLeg("SHFE.cu2701.P.94000", false, 1952.0, 1);
        check(p.quoteCalls == 0 && p.orderCalls == 1, "leg never uses the quote API");
        check(id == 9001, "leg id returned");
    }

    std::printf("[6] submitLeg guards: zero qty / zero price -> no submission\n");
    {
        Probe p;
        OrderGateway gw(p.handlers());
        check(gw.submitLeg("SHFE.cu.2701", true, 94020.0, 0) == 0, "zero qty rejected");
        check(gw.submitLeg("SHFE.cu.2701", true, 0.0, 2) == 0, "zero price rejected");
        check(p.orderCalls == 0, "no order call for guarded legs");
    }

    std::printf("[7] pair split skips empty legs (bid-only / ask-only)\n");
    {
        Probe p;
        OrderGateway gw(p.handlers());
        gw.setStyleResolver([](const std::string&) {
            return OrderGateway::SendStyle::BuySell;
        });
        auto bidOnly = gw.submitQuote("SHFE.cu.2701", 94020.0, 2, 0.0, 0);
        check(bidOnly.first != 0 && bidOnly.second == 0, "bid-only pair");
        auto askOnly = gw.submitQuote("SHFE.cu.2701", 0.0, 0, 94040.0, 2);
        check(askOnly.first == 0 && askOnly.second != 0, "ask-only pair");
        check(p.orderCalls == 2, "exactly two legs submitted");
    }

    std::printf("[8] T3.5: split leg with MULTIPLE localids (order split) -> all ids reported, none ghosted\n");
    {
        Probe p;
        p.nextIds = {9001, 9002, 9003};   // TraderAdapter split: qty > unitQty
        OrderGateway gw(p.handlers());
        gw.setStyleResolver([](const std::string&) {
            return OrderGateway::SendStyle::BuySell;
        });
        auto ids = gw.submitQuote("SHFE.cu.2701", 94020.0, 3, 94040.0, 0);
        check(ids.first == 9001 && ids.second == 0, "pair maps to ids[0] per side");
        check(p.issuedIds.size() == 3, "all 3 split-leg ids reported via orderIssued");
        check(p.issuedBatchCalls == 1 && p.issuedBatchIds.size() == 3,
              "reported as ONE batch with the full vector (preserves splitUnknown)");
        check(p.issuedIds[0] == 9001 && p.issuedIds[1] == 9002 && p.issuedIds[2] == 9003,
              "every overflow localid captured (no ghosts)");
        check(p.issuedCodes.size() == 3 && p.issuedCodes[0] == "SHFE.cu.2701",
              "issued ids carry the code for registry routing");
    }

    std::printf("[9] T3.5: submitLeg with multiple localids -> first returned, all reported\n");
    {
        Probe p;
        p.nextIds = {7001, 7002};
        OrderGateway gw(p.handlers());
        auto id = gw.submitLeg("SHFE.cu.2701", true, 94020.0, 4);
        check(id == 7001, "submitLeg returns ids[0]");
        check(p.issuedIds.size() == 2 && p.issuedIds[0] == 7001 && p.issuedIds[1] == 7002,
              "both localids reported (no ghost orders)");
    }

    std::printf("[10] T3.5: legacy wiring (no orderIssued handler) unchanged\n");
    {
        Probe p;
        p.wireIssued = false;
        p.nextIds = {8001, 8002};
        OrderGateway gw(p.handlers());
        auto id = gw.submitLeg("SHFE.cu.2701", false, 94030.0, 4);
        check(id == 8001, "ids[0] still returned without the side channel");
        check(p.issuedIds.empty(), "no callback invoked when handler absent");
    }

    std::printf("[11] T3.5: paired quote path does NOT emit orderIssued (quote ids are not order ids)\n");
    {
        Probe p;
        OrderGateway gw(p.handlers());
        gw.setStyleResolver([](const std::string&) {
            return OrderGateway::SendStyle::Paired;
        });
        gw.setQuoteCapableFn([](const std::string&) { return true; });
        gw.submitQuote("SHFE.cu2701.C.94000", 1900.0, 2, 1910.0, 2);
        check(p.quoteCalls == 1 && p.issuedIds.empty(),
              "quote-API path bypasses the order-issued side channel");
    }

    if (g_failures == 0) {
        std::printf("ALL ORDER GATEWAY ROUTING TESTS PASSED\n");
        return 0;
    }
    std::printf("FAILURES: %d\n", g_failures);
    return 1;
}
