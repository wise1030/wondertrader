/*!
 * \file OrderJournal.h
 * \brief P0-3 (framework-alignment-upgrade-plan-20261204 §2.2): rolling
 *        order-lifecycle journal + startup reconcile.
 *
 * The strategy appends every order lifecycle event (issued / fill / done /
 * rejected) to `journals/ORDERS_<tdate>.jsonl`.  After a restart the journal
 * reconstructs the EXPECTED-LIVE set (issued but not done) so the strategy
 * can reconcile against the broker's surviving orders: a swept/reported
 * localid that IS in the journal is a known survivor; one that is NOT is
 * "unknown-live" (multilayer-order-fix-plan §4.1) and warned loudly.
 *
 * Design notes:
 *  - Append-only, one JSON object per line, flat structure — the writer uses
 *    snprintf (no escaping needed: codes are alphanumeric+dots), the reader
 *    uses rapidjson (already a dependency).
 *  - Worker-thread only (same single-writer discipline as the registry).
 *  - The journal is a SIDE EFFECT, never on the order path's critical
 *    section: writes are buffered ofstream, failures are silent (counted).
 */
#pragma once

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string>
#include <unordered_map>

#include "rapidjson/document.h"

namespace wt_option {

class OrderJournal {
public:
    struct LiveRec {
        std::string code;
        bool isBuy = false;
        uint32_t qty = 0;
        double px = 0;
    };

    ~OrderJournal() { close(); }

    /// Open (append) journals/ORDERS_<tdate>.jsonl under `dir`.  Creates the
    /// directory when missing.  Returns false when the file cannot be opened
    /// (journaling then degrades to a no-op, counted in writeFailures()).
    bool open(const std::string& dir, uint32_t tdate) {
        close();
        _tdate = tdate;
        std::string cmd = "mkdir -p " + dir;
        if (std::system(cmd.c_str()) != 0) { /* best effort */ }
        _path = dir + "/ORDERS_" + std::to_string(tdate) + ".jsonl";
        _out.open(_path, std::ios::app);
        return _out.good();
    }

    void close() {
        if (_out.is_open()) _out.close();
    }

    bool isOpen() const { return _out.is_open(); }
    uint64_t writeFailures() const { return _failures; }
    const std::string& path() const { return _path; }

    void issued(uint32_t localid, const std::string& code, bool isBuy,
                uint32_t qty, double px, double ts) {
        char buf[256];
        std::snprintf(buf, sizeof(buf),
            "{\"ev\":\"issued\",\"id\":%u,\"code\":\"%s\",\"buy\":%s,"
            "\"qty\":%u,\"px\":%.4f,\"ts\":%.3f}\n",
            localid, code.c_str(), isBuy ? "true" : "false", qty, px, ts);
        write(buf);
    }

    void fill(uint32_t localid, uint32_t qty, double px, double ts) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
            "{\"ev\":\"fill\",\"id\":%u,\"qty\":%u,\"px\":%.4f,\"ts\":%.3f}\n",
            localid, qty, px, ts);
        write(buf);
    }

    void done(uint32_t localid, bool isCanceled, double leftQty, double ts) {
        char buf[160];
        std::snprintf(buf, sizeof(buf),
            "{\"ev\":\"done\",\"id\":%u,\"canceled\":%s,\"left\":%.0f,\"ts\":%.3f}\n",
            localid, isCanceled ? "true" : "false", leftQty, ts);
        write(buf);
    }

    void rejected(uint32_t localid, double ts) {
        char buf[96];
        std::snprintf(buf, sizeof(buf),
            "{\"ev\":\"rejected\",\"id\":%u,\"ts\":%.3f}\n", localid, ts);
        write(buf);
    }

    /// Reconcile view of a journal file: the expected-live set (issued but
    /// not done/rejected) AND the full set of today's issued localids (so a
    /// done-then-purged order is recognised as OURS, not flagged unknown).
    struct Reconcile {
        std::unordered_map<uint32_t, LiveRec> live;
        std::unordered_map<uint32_t, LiveRec> allIssued;
        // T5.4 (remediation): journal trustworthiness — surfaced at startup
        // so reconciliation states HOW reliable its input is.
        size_t badLines = 0;    // lines that failed to parse (corruption)
        bool tornTail = false;  // last line lacks a newline (crash mid-write)
        bool trustworthy() const { return badLines == 0 && !tornTail; }
    };

    /// Reconstruct the reconcile view from a journal file.  Fills do not
    /// affect liveness (a partial fill keeps the order working).  Returns an
    /// empty view when the file is missing/unreadable (first run of the day).
    static Reconcile loadReconcile(const std::string& path) {
        Reconcile rc;
        std::ifstream in(path);
        if (!in.good()) return rc;
        // T5.4: a journal whose last byte is not '\n' ends in a torn line —
        // the process died mid-write; that trailing event was never durably
        // committed (with per-event flush it can only be lost whole).
        {
            std::ifstream bin(path, std::ios::binary);
            bin.seekg(0, std::ios::end);
            if (bin.tellg() > 0) {
                bin.seekg(-1, std::ios::end);
                char last = 0;
                bin.get(last);
                rc.tornTail = (last != '\n');
            }
        }
        std::string line;
        rapidjson::Document doc;
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            doc.Parse(line.c_str());
            if (doc.HasParseError() || !doc.IsObject() || !doc.HasMember("ev")) {
                ++rc.badLines;
                continue;
            }
            const char* ev = doc["ev"].GetString();
            const uint32_t id = doc.HasMember("id") ? doc["id"].GetUint() : 0;
            if (id == 0) continue;
            if (std::strcmp(ev, "issued") == 0) {
                LiveRec r;
                if (doc.HasMember("code")) r.code = doc["code"].GetString();
                r.isBuy = doc.HasMember("buy") && doc["buy"].GetBool();
                r.qty = doc.HasMember("qty") ? doc["qty"].GetUint() : 0;
                r.px = doc.HasMember("px") ? doc["px"].GetDouble() : 0.0;
                rc.live[id] = r;
                rc.allIssued[id] = r;
            } else if (std::strcmp(ev, "done") == 0 || std::strcmp(ev, "rejected") == 0) {
                rc.live.erase(id);
            }
        }
        return rc;
    }

    /// Convenience: expected-live set only.
    static std::unordered_map<uint32_t, LiveRec> loadLive(const std::string& path) {
        return loadReconcile(path).live;
    }

private:
    void write(const char* buf) {
        if (!_out.is_open()) { ++_failures; return; }
        _out << buf;
        // T5.4 (remediation): every journal event type (issued/fill/done/
        // rejected) is order-critical — flush per event bounds crash loss to
        // ZERO instead of the previous 32-event window. Event rate is
        // per-order-action, not per-tick, so the syscall cost is negligible
        // for an audit trail. Stream errors are counted in writeFailures().
        _out.flush();
        if (!_out.good()) ++_failures;
    }

    std::ofstream _out;
    std::string _path;
    uint32_t _tdate = 0;
    uint64_t _failures = 0;
};

} // namespace wt_option
