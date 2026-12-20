// 2026-12-17: OrderGateway quoting_mode routing regression tests.
//
// quoting_mode is the single routing authority. Paired NEVER falls back to
// ordinary legs, for options and futures alike. Missing resolver remains the
// safe buy_sell default.

#include "trading/OrderGateway.h"

#include <cstdio>
#include <string>
#include <vector>

using namespace wt_option;

namespace {

struct Probe {
    int quoteCalls = 0;
    int orderCalls = 0;
    std::vector<std::string> orderCodes;
    std::vector<bool> orderSides;
    std::vector<uint32_t> nextIds;
    std::vector<uint32_t> issuedIds;
    std::vector<std::string> issuedCodes;
    bool wireIssued = true;
    int issuedBatchCalls = 0;
    std::vector<uint32_t> issuedBatchIds;
    int cancelRetryCalls = 0;

    OrderGateway::Handlers handlers() {
        OrderGateway::Handlers h{
            [this](const std::string&, double, uint32_t, double, uint32_t) {
                ++quoteCalls;
                return std::make_pair(101, 102);
            },
            [this](const std::string& code, bool isBuy, double, uint32_t) {
                ++orderCalls;
                orderCodes.push_back(code);
                orderSides.push_back(isBuy);
                if (!nextIds.empty()) return nextIds;
                return std::vector<uint32_t>{9000 + static_cast<uint32_t>(orderCalls)};
            },
            [this](uint32_t) { return true; },
            [this](uint32_t) { ++cancelRetryCalls; return true; },
            [this](const std::string&) {
                CancelSweepResult result;
                result.sentLocalIds = {7001, 7002};
                result.requestCount = 1;   // one physical quoteAction
                return result;
            },
            nullptr,
        };
        if (wireIssued) {
            h.orderIssued = [this](const std::string& code, bool, double, uint32_t,
                                   const std::vector<uint32_t>& ids) {
                issuedBatchCalls++;
                issuedBatchIds = ids;
                for (uint32_t id : ids) {
                    if (id == 0) continue;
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
    std::printf("[1] paired OPTION -> quote handler, no ordinary fallback\n");
    {
        Probe p;
        OrderGateway gw(p.handlers());
        gw.setStyleResolver([](const std::string&) { return OrderGateway::SendStyle::Paired; });
        auto ids = gw.submitQuote("SHFE.cu2701.C.94000", 1900.0, 2, 1910.0, 2);
        check(p.quoteCalls == 1 && p.orderCalls == 0, "one quote call, zero orders");
        check(ids.first == 101 && ids.second == 102, "quote pair ids returned");
    }

    std::printf("[2] paired FUTURE -> quote handler, symmetric with options\n");
    {
        Probe p;
        OrderGateway gw(p.handlers());
        gw.setStyleResolver([](const std::string&) { return OrderGateway::SendStyle::Paired; });
        auto ids = gw.submitQuote("SHFE.cu.2701", 94020.0, 2, 94040.0, 2);
        check(p.quoteCalls == 1 && p.orderCalls == 0, "future reaches native quote");
        check(ids.first == 101 && ids.second == 102, "future quote pair ids returned");
    }

    std::printf("[3] buy_sell -> ordinary order legs\n");
    {
        Probe p;
        OrderGateway gw(p.handlers());
        gw.setStyleResolver([](const std::string&) { return OrderGateway::SendStyle::BuySell; });
        auto ids = gw.submitQuote("SHFE.cu2701.C.94000", 1900.0, 1, 1910.0, 1);
        check(p.quoteCalls == 0 && p.orderCalls == 2, "buy_sell always splits");
        check(ids.first == 9001 && ids.second == 9002, "leg ids mapped");
    }

    std::printf("[4] missing resolver -> safe buy_sell default\n");
    {
        Probe p;
        OrderGateway gw(p.handlers());
        auto ids = gw.submitQuote("SHFE.cu.2701", 94020.0, 2, 94040.0, 2);
        check(p.quoteCalls == 0 && p.orderCalls == 2, "missing resolver uses order path");
        check(ids.first == 9001 && ids.second == 9002, "default leg ids mapped");
    }

    std::printf("[5] submitLeg is always ordinary\n");
    {
        Probe p;
        OrderGateway gw(p.handlers());
        gw.setStyleResolver([](const std::string&) { return OrderGateway::SendStyle::Paired; });
        auto id = gw.submitLeg("SHFE.cu2701.P.94000", false, 1952.0, 1);
        check(p.quoteCalls == 0 && p.orderCalls == 1, "leg never uses quote API");
        check(id == 9001, "leg id returned");
    }

    std::printf("[6] submitLeg guards zero qty/price\n");
    {
        Probe p;
        OrderGateway gw(p.handlers());
        check(gw.submitLeg("SHFE.cu.2701", true, 94020.0, 0) == 0, "zero qty rejected");
        check(gw.submitLeg("SHFE.cu.2701", true, 0.0, 2) == 0, "zero price rejected");
        check(p.orderCalls == 0, "no order call for guarded legs");
    }

    std::printf("[7] buy_sell split skips empty legs\n");
    {
        Probe p;
        OrderGateway gw(p.handlers());
        gw.setStyleResolver([](const std::string&) { return OrderGateway::SendStyle::BuySell; });
        auto bidOnly = gw.submitQuote("SHFE.cu.2701", 94020.0, 2, 0.0, 0);
        check(bidOnly.first != 0 && bidOnly.second == 0, "bid-only pair");
        auto askOnly = gw.submitQuote("SHFE.cu.2701", 0.0, 0, 94040.0, 2);
        check(askOnly.first == 0 && askOnly.second != 0, "ask-only pair");
        check(p.orderCalls == 2, "exactly two legs submitted");
    }

    std::printf("[8] split leg reports every localid\n");
    {
        Probe p;
        p.nextIds = {9001, 9002, 9003};
        OrderGateway gw(p.handlers());
        gw.setStyleResolver([](const std::string&) { return OrderGateway::SendStyle::BuySell; });
        auto ids = gw.submitQuote("SHFE.cu.2701", 94020.0, 3, 94040.0, 0);
        check(ids.first == 9001 && ids.second == 0, "pair maps to ids[0] per side");
        check(p.issuedIds.size() == 3, "all split ids reported");
        check(p.issuedBatchCalls == 1 && p.issuedBatchIds.size() == 3,
              "reported as one full-vector batch");
    }

    std::printf("[9] submitLeg reports all split ids\n");
    {
        Probe p;
        p.nextIds = {7001, 7002};
        OrderGateway gw(p.handlers());
        auto id = gw.submitLeg("SHFE.cu.2701", true, 94020.0, 4);
        check(id == 7001, "submitLeg returns ids[0]");
        check(p.issuedIds.size() == 2, "both localids reported");
    }

    std::printf("[10] missing orderIssued handler unchanged\n");
    {
        Probe p;
        p.wireIssued = false;
        p.nextIds = {8001, 8002};
        OrderGateway gw(p.handlers());
        auto id = gw.submitLeg("SHFE.cu.2701", false, 94030.0, 4);
        check(id == 8001, "ids[0] returned without side channel");
        check(p.issuedIds.empty(), "no callback when handler absent");
    }

    std::printf("[11] paired quote does not emit ordinary orderIssued\n");
    {
        Probe p;
        OrderGateway gw(p.handlers());
        gw.setStyleResolver([](const std::string&) { return OrderGateway::SendStyle::Paired; });
        gw.submitQuote("SHFE.cu2701.C.94000", 1900.0, 2, 1910.0, 2);
        check(p.quoteCalls == 1 && p.issuedIds.empty(), "quote bypasses order side channel");
    }

    std::printf("[12] cancel sweep preserves sent ids and physical request count\n");
    {
        Probe p;
        OrderGateway gw(p.handlers());
        const auto result = gw.cancelAll("SHFE.cu2701.C.94000");
        check(result.sentLocalIds.size() == 2, "both affected quote legs returned");
        check(result.requestCount == 1, "one physical quoteAction counted");
        check(gw.cancelRetry(55) && p.cancelRetryCalls == 1, "explicit retry endpoint used");
    }

    if (g_failures == 0) {
        std::printf("ALL ORDER GATEWAY ROUTING TESTS PASSED\n");
        return 0;
    }
    std::printf("FAILURES: %d\n", g_failures);
    return 1;
}
