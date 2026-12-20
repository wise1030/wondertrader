// Batch 3 (hot-params-alignment-plan-20261128.md §D-3/§E): hot_params.json
// v2 encode/decode round-trip + v1 backward compatibility — pure functions
// in hotparam:: (header-only), exercised without a strategy instance.
#include "config/HotParamStore.h"
#include <iostream>
#include <cstdlib>

using namespace wt_option;

#define ASSERT_TRUE(x) do { if (!(x)) { std::cerr << "FAIL: " #x << std::endl; std::exit(1); } } while (0)

int main()
{
    std::cout << "WtOptionCore hot-param store (v2 codec) tests" << std::endl;
    using hotparam::HotParamStamp;
    using hotparam::decodeHotParams;
    using hotparam::encodeHotParams;

    // ---- decode: v1 legacy bare numbers ----
    {
        auto f = decodeHotParams(R"({"tdate":20261130,"params":{"sprd_fwd:202701":10.0,"sticky_base":0.5}})");
        ASSERT_TRUE(f.ok);
        ASSERT_TRUE(f.tdate == 20261130);
        ASSERT_TRUE(f.params.size() == 2);
        ASSERT_TRUE(f.params["sprd_fwd:202701"].v == 10.0);
        ASSERT_TRUE(f.params["sprd_fwd:202701"].ts == 0);      // v1: unknown provenance
        ASSERT_TRUE(f.params["sprd_fwd:202701"].by.empty());
    }

    // ---- decode: v2 stamps survive the round trip ----
    {
        std::map<std::string, HotParamStamp> in{
            {"targ_vega:202701", {5000.0, 1764000000, "ui"}},
            {"sticky_base", {0.5, 1764000100, "session"}},
        };
        auto text = encodeHotParams(20261130, in);
        auto f = decodeHotParams(text);
        ASSERT_TRUE(f.ok);
        ASSERT_TRUE(f.tdate == 20261130);
        ASSERT_TRUE(f.params.size() == 2);
        ASSERT_TRUE(f.params["targ_vega:202701"].v == 5000.0);
        ASSERT_TRUE(f.params["targ_vega:202701"].ts == 1764000000);
        ASSERT_TRUE(f.params["targ_vega:202701"].by == "ui");
        ASSERT_TRUE(f.params["sticky_base"].ts == 1764000100);
        ASSERT_TRUE(f.params["sticky_base"].by == "session");
    }

    // ---- decode: mixed v1 + v2 + foreign entries (tolerant) ----
    {
        auto f = decodeHotParams(
            R"({"tdate":1,"params":{"a":1.5,"b":{"v":2.5,"ts":99,"by":"ui"},"c":"string","d":{"wrong":1}}})");
        ASSERT_TRUE(f.ok);
        ASSERT_TRUE(f.params.size() == 2);          // "c"/"d" skipped silently
        ASSERT_TRUE(f.params["a"].v == 1.5);
        ASSERT_TRUE(f.params["b"].v == 2.5 && f.params["b"].ts == 99);
    }

    // ---- decode: malformed / foreign file ----
    {
        ASSERT_TRUE(!decodeHotParams("not json at all").ok);
        ASSERT_TRUE(!decodeHotParams(R"({"tdate":1})").ok);          // no params object
        ASSERT_TRUE(!decodeHotParams(R"({"params":[1,2]})").ok);     // wrong type
    }

    // ---- encode: empty params (PARAMRESET dropped the last key) ----
    {
        auto text = encodeHotParams(20261201, {});
        auto f = decodeHotParams(text);
        ASSERT_TRUE(f.ok);
        ASSERT_TRUE(f.tdate == 20261201);
        ASSERT_TRUE(f.params.empty());
    }

    std::cout << "  PASS" << std::endl;
    std::cout << "\nALL TESTS PASSED" << std::endl;
    return 0;
}
