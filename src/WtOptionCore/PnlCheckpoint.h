/*!
 * \file PnlCheckpoint.h
 * \brief PnL state checkpoint (§2.3, framework-alignment-upgrade-plan-20261204).
 *
 * Persists per-contract {realizedPnl, costBasis, turnover, fillsz} to
 * generated/pnl_checkpoint_<tdate>.json so a same-day restart restores the
 * intra-day realized PnL instead of re-initializing to zero — otherwise the
 * daily-loss limit (max_loss_per_day) loses the pre-restart losses (the
 * 12-04 incident family).  The position IS checkpointed too: on a restart the
 * position book is empty until the broker snapshot, and no fills can happen
 * during the downtime, so the checkpointed position matches the broker's;
 * the restored tracker is marked inited so the broker snapshot does not
 * re-initialize and wipe the restored realized PnL / cost basis.
 */
#pragma once

#include "PnlTracker.h"
#include "WTSLogger.h"

#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"

#include <filesystem>
#include <fstream>
#include <map>
#include <string>

namespace wt_option {

class PnlCheckpoint {
public:
    using StateMap = std::map<std::string, PnlTracker::Checkpoint>;

    static bool write(const std::string& path, const StateMap& states) {
        rapidjson::StringBuffer sb;
        rapidjson::Writer<rapidjson::StringBuffer> w(sb);
        w.StartObject();
        for (const auto& [code, cp] : states) {
            w.Key(code.c_str());
            w.StartObject();
            w.Key("realizedPnl"); w.Double(cp.realizedPnl);
            w.Key("position");    w.Int(cp.position);
            w.Key("costBasis");   w.Double(cp.costBasis);
            w.Key("turnover");    w.Double(cp.turnover);
            w.Key("fillsz");      w.Uint(cp.fillsz);
            w.EndObject();
        }
        w.EndObject();
        // 2026-12-05 replay review: the generated/ dir does not exist in
        // every runner environment (replay dist) — create it instead of
        // failing silently (the checkpoint was a no-op there).
        std::error_code ec;
        const auto parent = std::filesystem::path(path).parent_path();
        if (!parent.empty()) std::filesystem::create_directories(parent, ec);
        std::ofstream out(path, std::ios::trunc);
        if (!out.is_open()) return false;
        out << sb.GetString();
        return true;
    }

    static StateMap read(const std::string& path) {
        StateMap states;
        std::ifstream in(path);
        // A5 (2026-12-07 fallback audit): a MISSING file is normal (first run
        // / cleaned generated/) and stays silent; a file that EXISTS but
        // cannot be parsed means the checkpoint data is there and lost —
        // that distinction MUST be observable (the D1 family: silent no-ops
        // incubate for months).
        if (!in.is_open()) return states;
        std::string text((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());
        rapidjson::Document doc;
        doc.Parse(text.c_str());
        if (doc.HasParseError() || !doc.IsObject()) {
            WTSLogger::log_by_cat("om_recovery", LL_WARN,
                "PnlCheckpoint: {} exists but failed to parse — checkpoint state LOST (preSettle seeds will zero the day's realized PnL)",
                path);
            return states;
        }
        for (auto it = doc.MemberBegin(); it != doc.MemberEnd(); ++it) {
            if (!it->value.IsObject()) continue;
            PnlTracker::Checkpoint cp;
            const auto& o = it->value;
            if (o.HasMember("realizedPnl")) cp.realizedPnl = o["realizedPnl"].GetDouble();
            if (o.HasMember("position"))    cp.position = o["position"].GetInt();
            if (o.HasMember("costBasis"))   cp.costBasis = o["costBasis"].GetDouble();
            if (o.HasMember("turnover"))    cp.turnover = o["turnover"].GetDouble();
            if (o.HasMember("fillsz"))      cp.fillsz = o["fillsz"].GetUint();
            states[it->name.GetString()] = cp;
        }
        return states;
    }
};

} // namespace wt_option
