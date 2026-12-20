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
 *
 * T5.1 (remediation 2026-12-11): the checkpoint file is written ATOMICALLY —
 * temp file + fsync + rename — and a known-good backup (path + ".good") is
 * kept one generation behind.  read() falls back to the backup when the main
 * file is corrupt, so a crash mid-write no longer loses the day's realized
 * PnL (previously a torn file meant checkpoint state LOST with no recovery).
 */
#pragma once

#include "PnlTracker.h"
#include "WTSLogger.h"

#include "rapidjson/document.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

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

        // T5.1: temp file + fsync + atomic rename. A crash mid-write leaves
        // the PREVIOUS checkpoint intact on the main path.
        const std::string tmp = path + ".tmp";
        if (!writeFsyncFile(tmp, sb.GetString(), sb.GetSize())) {
            WTSLogger::log_by_cat("om_recovery", LL_WARN,
                "PnlCheckpoint: failed to write temp file '{}' — checkpoint not updated",
                tmp);
            return false;
        }
        std::filesystem::rename(tmp, path, ec);
#ifdef _WIN32
        if (ec) {   // Windows rename does not replace existing targets
            std::error_code ec2;
            std::filesystem::remove(path, ec2);
            std::filesystem::rename(tmp, path, ec);
        }
#endif
        if (ec) {
            WTSLogger::log_by_cat("om_recovery", LL_WARN,
                "PnlCheckpoint: rename '{}' -> '{}' failed ({}) — checkpoint not updated",
                tmp, path, ec.message());
            return false;
        }
        // Known-good backup: same serialized content, best-effort. If the
        // process dies between the rename and this write, the backup holds
        // the previous generation — still strictly better than nothing.
        writeFsyncFile(path + ".good", sb.GetString(), sb.GetSize());
        return true;
    }

    /// Ch.19 #5 (finalized): a same-day restart restores intra-day PnL from
    /// the checkpoint, but fills that occurred while the process was DOWN are
    /// absent from it.  Contracts with an open position or live journal
    /// orders at restart cannot be proven fill-free during the gap — they are
    /// flagged downtime-suspect for explicit warning / manual verification.
    ///
    /// P1-5 (2026-12-20): the flag additionally requires the downtime gap to
    /// overlap a trading session.  The scheduled 08:40 restart produced
    /// "PnL UNRECONCILED (downtime fills): 35 contract(s) ... 4331s" every
    /// morning — a gap of 07:27->08:40 that lies entirely outside every
    /// session, so no fill could possibly have happened while down.  The
    /// default argument keeps the pre-P1-5 behaviour for existing callers.
    static bool isDowntimeSuspect(const PnlTracker::Checkpoint& cp, bool hasLiveOrders,
                                  bool gapOverlapsTrading = true) {
        return (cp.position != 0 || hasLiveOrders) && gapOverlapsTrading;
    }

    /// P1-5 (2026-12-20): a trading-session window in seconds-of-day.
    /// end < start marks a window that wraps past midnight (night session).
    struct SessionWindow { double start = 0.0; double end = 0.0; };

    /// Does the downtime arc that STARTS at gapStartSod and lasts gapSeconds
    /// (both in seconds; the start is seconds-of-day and the arc runs forward
    /// across midnight) overlap any session window?  A gap of a full day or
    /// more always overlaps; a negative gap (unknown age) and an empty window
    /// list both return true (conservative: keep flagging).
    static bool gapOverlapsSession(double gapStartSod, double gapSeconds,
                                   const std::vector<SessionWindow>& windows) {
        if (windows.empty() || !(gapSeconds >= 0.0)) return true;
        if (gapSeconds >= 86400.0) return true;
        auto norm = [](double t) {
            double r = std::fmod(t, 86400.0);
            if (r < 0) r += 86400.0;
            return r;
        };
        auto fwd = [](double from, double to) {   // forward distance on a 24h clock
            double d = to - from;
            while (d < 0) d += 86400.0;
            while (d >= 86400.0) d -= 86400.0;
            return d;
        };
        const double a = norm(gapStartSod);
        const double b = norm(gapStartSod + gapSeconds);
        const double arc = gapSeconds;
        auto inWindow = [](double t, const SessionWindow& w) {
            return w.start <= w.end ? (t >= w.start && t <= w.end)
                                    : (t >= w.start || t <= w.end);
        };
        for (const auto& w : windows) {
            if (inWindow(a, w) || inWindow(b, w)) return true;
            // a window whose START lies inside the arc overlaps it too
            if (fwd(a, norm(w.start)) <= arc) return true;
        }
        return false;
    }

    /// Age (seconds) of an existing checkpoint file; -1 on stat failure.
    static double fileAgeSeconds(const std::string& path) {
        std::error_code ec;
        const auto ft = std::filesystem::last_write_time(path, ec);
        if (ec) return -1.0;
        const auto now = std::filesystem::file_time_type::clock::now();
        const auto age = std::chrono::duration<double>(now - ft).count();
        return age >= 0 ? age : 0.0;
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
        bool parseOk = parseText(text, states);
        if (parseOk) return states;

        WTSLogger::log_by_cat("om_recovery", LL_WARN,
            "PnlCheckpoint: {} exists but failed to parse (torn write?) — "
            "trying known-good backup '{}'",
            path, path + ".good");

        // T5.1: fall back to the known-good backup instead of losing state.
        std::ifstream in2(path + ".good");
        if (!in2.is_open()) {
            WTSLogger::log_by_cat("om_recovery", LL_WARN,
                "PnlCheckpoint: no usable backup '{}' — checkpoint state LOST "
                "(preSettle seeds will zero the day's realized PnL)",
                path + ".good");
            return states;
        }
        std::string text2((std::istreambuf_iterator<char>(in2)),
                          std::istreambuf_iterator<char>());
        StateMap good;
        if (parseText(text2, good)) {
            WTSLogger::log_by_cat("om_recovery", LL_WARN,
                "PnlCheckpoint: recovered {} contracts from known-good backup "
                "'{}' (main file corrupt)",
                good.size(), path + ".good");
            return good;
        }
        WTSLogger::log_by_cat("om_recovery", LL_WARN,
            "PnlCheckpoint: backup '{}' also unusable — checkpoint state LOST "
            "(preSettle seeds will zero the day's realized PnL)",
            path + ".good");
        return states;
    }

private:
    static bool parseText(const std::string& text, StateMap& out) {
        rapidjson::Document doc;
        doc.Parse(text.c_str());
        if (doc.HasParseError() || !doc.IsObject()) return false;
        for (auto it = doc.MemberBegin(); it != doc.MemberEnd(); ++it) {
            if (!it->value.IsObject()) continue;
            PnlTracker::Checkpoint cp;
            const auto& o = it->value;
            if (o.HasMember("realizedPnl")) cp.realizedPnl = o["realizedPnl"].GetDouble();
            if (o.HasMember("position"))    cp.position = o["position"].GetInt();
            if (o.HasMember("costBasis"))   cp.costBasis = o["costBasis"].GetDouble();
            if (o.HasMember("turnover"))    cp.turnover = o["turnover"].GetDouble();
            if (o.HasMember("fillsz"))      cp.fillsz = o["fillsz"].GetUint();
            out[it->name.GetString()] = cp;
        }
        return true;
    }

    /// T5.1: write + flush + fsync so the rename's source is durable.
    static bool writeFsyncFile(const std::string& path, const char* data, size_t len) {
#ifdef _WIN32
        const int fd = ::_open(path.c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _S_IREAD | _S_IWRITE);
#else
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
#endif
        if (fd < 0) return false;
        size_t off = 0;
        while (off < len) {
#ifdef _WIN32
            const int n = ::_write(fd, data + off, (unsigned)(len - off));
#else
            const ssize_t n = ::write(fd, data + off, len - off);
#endif
            if (n <= 0) {
                ::close(fd);
                return false;
            }
            off += static_cast<size_t>(n);
        }
#ifdef _WIN32
        ::_commit(fd);
#else
        ::fsync(fd);
#endif
        ::close(fd);
        return true;
    }
};

} // namespace wt_option
