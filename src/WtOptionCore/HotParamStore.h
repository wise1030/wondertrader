/*!
 * \file HotParamStore.h
 * \brief Pure encode/decode for generated/hot_params.json (batch 3,
 *        analysis/hot-params-alignment-plan-20261128.md §D-3/§E).
 *
 * v1 format (legacy): {"tdate":20261130,"params":{"key":1.5}}
 * v2 format (current): {"tdate":20261130,"params":{"key":{"v":1.5,"ts":...,"by":"ui"}}}
 *
 * decode accepts BOTH (v1 stamps carry ts=0, by=""); encode always writes
 * v2.  Kept free-standing so the persistence round-trip is unit-testable
 * without a strategy instance.
 */
#pragma once

#include <cstdint>
#include <map>
#include <string>

#include <rapidjson/document.h>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

namespace wt_option {
namespace hotparam {

struct HotParamStamp {
    double v = 0;
    int64_t ts = 0;        // unix seconds of the last SETPARAM (0 = unknown, v1)
    std::string by;        // "ui" | "session" ("" = unknown, v1)
};

struct HotParamFile {
    bool ok = false;
    uint32_t tdate = 0;
    std::map<std::string, HotParamStamp> params;
};

/// Parse hot_params.json text.  Tolerant: v1 bare numbers, v2 {v,ts,by}
/// objects, non-number entries skipped.  Expired-month pruning stays with
/// the caller (needs the trading calendar), same as before.
inline HotParamFile decodeHotParams(const std::string& text)
{
    HotParamFile out;
    rapidjson::Document d;
    if (d.Parse(text.c_str()).HasParseError() || !d.IsObject()
        || !d.HasMember("params") || !d["params"].IsObject())
        return out;

    out.ok = true;
    if (d.HasMember("tdate") && d["tdate"].IsUint())
        out.tdate = d["tdate"].GetUint();

    for (auto it = d["params"].MemberBegin(); it != d["params"].MemberEnd(); ++it) {
        const std::string key = it->name.GetString();
        if (it->value.IsNumber()) {                       // v1
            out.params[key] = HotParamStamp{it->value.GetDouble(), 0, ""};
        } else if (it->value.IsObject() && it->value.HasMember("v")
                   && it->value["v"].IsNumber()) {        // v2
            HotParamStamp s;
            s.v = it->value["v"].GetDouble();
            if (it->value.HasMember("ts") && it->value["ts"].IsInt64())
                s.ts = it->value["ts"].GetInt64();
            if (it->value.HasMember("by") && it->value["by"].IsString())
                s.by = it->value["by"].GetString();
            out.params[key] = std::move(s);
        }
        // anything else: skip silently (foreign file)
    }
    return out;
}

/// Serialize to the v2 format.
inline std::string encodeHotParams(
    uint32_t tdate, const std::map<std::string, HotParamStamp>& params)
{
    rapidjson::StringBuffer sb;
    rapidjson::Writer<rapidjson::StringBuffer> w(sb);
    w.StartObject();
    w.Key("tdate"); w.Uint(tdate);
    w.Key("params"); w.StartObject();
    for (const auto& [k, s] : params) {
        w.Key(k.c_str());
        w.StartObject();
        w.Key("v"); w.Double(s.v);
        w.Key("ts"); w.Int64(s.ts);
        w.Key("by"); w.String(s.by.c_str());
        w.EndObject();
    }
    w.EndObject();
    w.EndObject();
    return sb.GetString();
}

} // namespace hotparam
} // namespace wt_option
