/*!
 * \file QuoteStatistics.cpp
 * \brief Per-contract quote statistics implementation
 *
 * Borrowed from WtFutuCore/BilateralQuoteStats:
 * - SessionInfo-based time tracking (timeToMinutes)
 * - Bilateral state switch counting
 * - Obligation check (min_valid_qty + max_obligation_spread)
 * - Weighted spread (tick units)
 * - All updates from OQM callbacks (no hot-path overhead)
 */
#include <chrono>
#include <fstream>
#include <sstream>
#include "QuoteStatistics.h"
#include "WTSSessionInfo.hpp"
#include "WTSLogger.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace wt_option {

// ============================================================================
// QuoteStats (per-contract)
// ============================================================================

bool QuoteStats::setSessionInfo(wtp::WTSSessionInfo* sessInfo, const char* codeForLog) {
    _sessionInfo = sessInfo;
    if (!sessInfo) {
        WTSLogger::log_by_cat("om_quote", LL_ERROR,
            "QuoteStats: {} setSessionInfo nullptr, stats DISABLED",
            codeForLog ? codeForLog : "");
        return false;
    }

    // Pre-compute session total seconds
    const auto& sections = sessInfo->getTradingSections();
    uint64_t totalMin = 0;
    for (const auto& sec : sections) {
        uint32_t startMin = (sec.first / 100) * 60 + (sec.first % 100);
        uint32_t endMin   = (sec.second / 100) * 60 + (sec.second % 100);
        if (endMin >= startMin)
            totalMin += (endMin - startMin);
        else
            totalMin += (1440 - startMin + endMin);  // cross midnight
    }
    _sessionTotalSec = totalMin * 60;

    WTSLogger::log_by_cat("om_quote", LL_INFO,
        "QuoteStats: {} session total={}min ({} sections)",
        codeForLog ? codeForLog : "", totalMin, sections.size());
    return true;
}

void QuoteStats::onSessionStart() {
    _lastSessionSec = 0;
    _bilateralStartSec = 0;
    _totalBilateralSec = 0;
    _timeAtBestSec = 0;
    _bestStartSec = 0;
    _isBilateral = false;
    _isAtBest = false;
    _bilateralSwitchCount = 0;
    _totalSpreadTicks = 0;
    _spreadSampleCount = 0;
    _ordersSent = 0;
    _fills = 0;
    _cancels = 0;
    _rejects = 0;
    _latencySumUs = 0;
    _maxLatencyUs = 0;
    _minLatencyUs = (uint64_t)-1;
    _latencySampleCount = 0;
}

void QuoteStats::onSessionEnd(uint32_t uTimeHHMM, uint32_t secInMin) {
    if (!_sessionInfo) return;

    uint64_t nowSec = computeSessionSeconds(uTimeHHMM, secInMin);
    if (nowSec == INVALID_UNITS) return;

    // Flush remaining bilateral time
    if (_isBilateral && _bilateralStartSec > 0 && nowSec >= _bilateralStartSec) {
        _totalBilateralSec += (nowSec - _bilateralStartSec);
        _bilateralStartSec = 0;
    }
    // Flush remaining at-best time
    if (_isAtBest && _bestStartSec > 0 && nowSec >= _bestStartSec) {
        _timeAtBestSec += (nowSec - _bestStartSec);
        _bestStartSec = 0;
    }
    _isBilateral = false;
    _isAtBest = false;
}

uint64_t QuoteStats::computeSessionSeconds(uint32_t uTimeHHMM, uint32_t secInMin) const {
    if (!_sessionInfo) return INVALID_UNITS;
    uint32_t mins = _sessionInfo->timeToMinutes(uTimeHHMM, false);
    if (mins == INVALID_UINT32) return INVALID_UNITS;
    return (uint64_t)mins * 60 + (secInMin < 60 ? secInMin : 59);
}

bool QuoteStats::checkBilateral(double bidPrice, double bidQty,
                                 double askPrice, double askQty,
                                 double tickSize) const {
    // Both sides must have sufficient quantity
    if (bidQty < _cfg.min_valid_qty || askQty < _cfg.min_valid_qty)
        return false;
    if (bidPrice <= 0 || askPrice <= 0 || tickSize <= 0)
        return false;
    // Spread must be within obligation
    double spreadTicks = (askPrice - bidPrice) / tickSize;
    if (spreadTicks <= 0 || spreadTicks > _cfg.max_obligation_spread)
        return false;
    return true;
}

void QuoteStats::update(double bidPrice, double bidQty,
                         double askPrice, double askQty,
                         double tickSize,
                         uint32_t uTimeHHMM, uint32_t secInMin,
                         bool isAtBest) {
    if (!_sessionInfo || !_cfg.enable) return;

    uint64_t nowSec = computeSessionSeconds(uTimeHHMM, secInMin);
    if (nowSec == INVALID_UNITS) return;  // outside trading hours

    bool newBilateral = checkBilateral(bidPrice, bidQty, askPrice, askQty, tickSize);

    // Bilateral state transition
    if (newBilateral && !_isBilateral) {
        // Enter bilateral
        _bilateralStartSec = nowSec;
        _bilateralSwitchCount++;
    } else if (!newBilateral && _isBilateral && _bilateralStartSec > 0
               && nowSec >= _bilateralStartSec) {
        // Exit bilateral: accumulate time
        _totalBilateralSec += (nowSec - _bilateralStartSec);
        _bilateralStartSec = 0;
    }

    _isBilateral = newBilateral;
    _lastSessionSec = nowSec;

    // At-best state transition
    if (isAtBest && !_isAtBest) {
        _bestStartSec = nowSec;
    } else if (!isAtBest && _isAtBest && _bestStartSec > 0
               && nowSec >= _bestStartSec) {
        _timeAtBestSec += (nowSec - _bestStartSec);
        _bestStartSec = 0;
    }
    _isAtBest = isAtBest;

    // Spread sample (only when bilateral)
    if (newBilateral && tickSize > 0) {
        double spreadTicks = (askPrice - bidPrice) / tickSize;
        if (spreadTicks > 0) {
            _totalSpreadTicks += spreadTicks;
            _spreadSampleCount++;
        }
    }
}

void QuoteStats::onOrderSent() { _ordersSent++; }
void QuoteStats::onFill()      { _fills++; }
void QuoteStats::onCancel()    { _cancels++; }
void QuoteStats::onReject()    { _rejects++; }
void QuoteStats::onPhysicalRequest() { _physicalRequests++; }
void QuoteStats::onPhysicalCancel()  { _physicalCancels++; }

void QuoteStats::onQuoteLatency(uint64_t latencyUs) {
    if (latencyUs == 0) return;
    _latencySumUs += latencyUs;
    _latencySampleCount++;
    if (latencyUs > _maxLatencyUs) _maxLatencyUs = latencyUs;
    if (latencyUs < _minLatencyUs) _minLatencyUs = latencyUs;
}

QuoteStatsResult QuoteStats::getResult() const {
    QuoteStatsResult r;

    r.bilateralTimeSec = _totalBilateralSec;
    r.sessionTotalSec = _sessionTotalSec;
    r.bilateralRatio = (_sessionTotalSec > 0)
        ? (double)_totalBilateralSec / _sessionTotalSec : 0.0;

    r.avgSpreadTicks = (_spreadSampleCount > 0)
        ? _totalSpreadTicks / _spreadSampleCount : 0.0;
    r.spreadSampleCount = _spreadSampleCount;
    r.bilateralSwitchCount = _bilateralSwitchCount;

    r.ordersSent = _ordersSent;
    r.fills = _fills;
    r.cancels = _cancels;
    r.rejects = _rejects;
    r.physicalRequests = _physicalRequests;
    r.physicalCancels = _physicalCancels;
    r.fillRatio = (_ordersSent > 0) ? (double)_fills / _ordersSent : 0.0;
    r.cancelRatio = (_ordersSent > 0) ? (double)_cancels / _ordersSent : 0.0;

    r.avgLatencyUs = (_latencySampleCount > 0)
        ? _latencySumUs / _latencySampleCount : 0;
    r.maxLatencyUs = _maxLatencyUs;
    r.minLatencyUs = (_latencySampleCount > 0) ? _minLatencyUs : 0;
    r.latencySampleCount = _latencySampleCount;

    r.timeAtBestSec = _timeAtBestSec;
    r.timeAtBestRatio = (_sessionTotalSec > 0)
        ? (double)_timeAtBestSec / _sessionTotalSec : 0.0;

    return r;
}

std::string QuoteStats::formatString() const {
    auto r = getResult();
    char buf[512];
    snprintf(buf, sizeof(buf),
        "bilateral=%lus/%lus ratio=%.1f%% switches=%u "
        "spread=%.2fticks(smpl=%lu) "
        "legs orders=%u fills=%u cancels=%u rejects=%u "
        "physical req=%u cancels=%u "
        "fillRatio=%.1f%% cancelRatio=%.1f%% "
        "latency avg=%luus max=%luus "
        "atBest=%.1f%%",
        (unsigned long)r.bilateralTimeSec,
        (unsigned long)r.sessionTotalSec,
        r.bilateralRatio * 100.0,
        r.bilateralSwitchCount,
        r.avgSpreadTicks,
        (unsigned long)r.spreadSampleCount,
        r.ordersSent, r.fills, r.cancels, r.rejects,
        r.physicalRequests, r.physicalCancels,
        r.fillRatio * 100.0, r.cancelRatio * 100.0,
        (unsigned long)r.avgLatencyUs,
        (unsigned long)r.maxLatencyUs,
        r.timeAtBestRatio * 100.0);
    return std::string(buf);
}

// ============================================================================
// QuoteStatistics (session-level manager)
// ============================================================================

QuoteStatistics::QuoteStatistics() {}

void QuoteStatistics::setSessionInfo(wtp::WTSSessionInfo* sessInfo) {
    _sessionInfo = sessInfo;
}

void QuoteStatistics::onSessionBegin(uint32_t date) {
    m_currentDate = date;
    // P1 batch-3.3: same-day restart restores the persisted counters so the
    // exchange's per-day cancel/order limits keep accruing across restarts.
    if (loadFromDisk(date)) {
        WTSLogger::log_by_cat("om_quote", LL_INFO,
            "QuoteStatistics: session begin date={} — counters restored from disk", date);
    } else {
        for (auto& pair : m_stats) {
            pair.second.onSessionStart();
        }
        WTSLogger::log_by_cat("om_quote", LL_INFO,
            "QuoteStatistics: session begin date={}", date);
    }
    _countersDirty = false;
    _lastPersistSec = 0;
}

void QuoteStatistics::onSessionEnd() {
    persistToDisk();   // P1 batch-3.3: final counters before the break
    for (auto& pair : m_stats) {
        pair.second.onSessionEnd(m_lastTimeHHMM, m_lastSecInMin);
    }

    auto summary = getSessionSummary();
    WTSLogger::log_by_cat("om_quote", LL_INFO,
        "QuoteStatistics session {} summary: codes={} bilateralRatio={:.1f}% "
        "spread={:.2f}ticks fillRatio={:.1f}% cancelRatio={:.1f}% "
        "avgLatency={}us legs(orders={} fills={} cancels={} rejects={}) "
        "physical(req={} cancels={}) switches={}",
        summary.date, summary.totalCodes, summary.avgBilateralRatio * 100,
        summary.avgSpreadTicks, summary.avgFillRatio * 100,
        summary.avgCancelRatio * 100, (uint64_t)summary.avgLatencyUs,
        summary.totalOrders, summary.totalFills, summary.totalCancels,
        summary.totalRejects, summary.totalPhysicalRequests,
        summary.totalPhysicalCancels, summary.totalSwitches);
}

QuoteStats& QuoteStatistics::getOrCreate(const std::string& code) {
    auto& s = m_stats[code];
    if (!s.hasSessionInfo() && _sessionInfo) {
        s.setSessionInfo(_sessionInfo, code.c_str());
        s.setConfig(_cfg);
    }
    return s;
}

const QuoteStats* QuoteStatistics::get(const std::string& code) const {
    auto it = m_stats.find(code);
    return (it != m_stats.end()) ? &it->second : nullptr;
}

void QuoteStatistics::onOrderSent(const std::string& code) {
    _countersDirty = true;   // P1 batch-3.3
    maybePersist();
    getOrCreate(code).onOrderSent();
}

void QuoteStatistics::onFill(const std::string& code) {
    _countersDirty = true;   // P1 batch-3.3
    maybePersist();
    getOrCreate(code).onFill();
}

void QuoteStatistics::onCancel(const std::string& code) {
    _countersDirty = true;   // P1 batch-3.3
    maybePersist();
    getOrCreate(code).onCancel();
}

void QuoteStatistics::onReject(const std::string& code) {
    _countersDirty = true;   // P1 batch-3.3
    maybePersist();
    getOrCreate(code).onReject();
}

void QuoteStatistics::onPhysicalRequest(const std::string& code) {
    _countersDirty = true;   // P1-6: persisted alongside the leg counters
    maybePersist();
    getOrCreate(code).onPhysicalRequest();
}

void QuoteStatistics::onPhysicalCancel(const std::string& code) {
    _countersDirty = true;
    maybePersist();
    getOrCreate(code).onPhysicalCancel();
}

void QuoteStatistics::onQuoteLatency(const std::string& code, uint64_t latencyUs) {
    getOrCreate(code).onQuoteLatency(latencyUs);
}

void QuoteStatistics::onPostedMarket(const std::string& code,
    double bidPrice, double bidQty, double askPrice, double askQty,
    double tickSize, uint32_t uTimeHHMM, uint32_t secInMin, bool isAtBest) {
    m_lastTimeHHMM = uTimeHHMM;
    m_lastSecInMin = secInMin;
    getOrCreate(code).update(bidPrice, bidQty, askPrice, askQty,
                              tickSize, uTimeHHMM, secInMin, isAtBest);
}

bool QuoteStatistics::hasStats(const std::string& code) const {
    return m_stats.find(code) != m_stats.end();
}

QuoteStatsResult QuoteStatistics::getStats(const std::string& code) const {
    auto it = m_stats.find(code);
    if (it != m_stats.end()) return it->second.getResult();
    return QuoteStatsResult();
}

QuoteStatsResult QuoteStatistics::getAggregate(const std::vector<std::string>& codes) const {
    QuoteStatsResult agg;
    int count = 0;

    for (const auto& code : codes) {
        auto it = m_stats.find(code);
        if (it == m_stats.end()) continue;

        auto s = it->second.getResult();
        if (s.sessionTotalSec == 0) continue;

        agg.bilateralTimeSec += s.bilateralTimeSec;
        agg.sessionTotalSec = s.sessionTotalSec;  // same for all
        agg.timeAtBestSec += s.timeAtBestSec;
        agg.totalSpreadTicks += s.avgSpreadTicks * s.spreadSampleCount;
        agg.spreadSampleCount += s.spreadSampleCount;
        agg.bilateralSwitchCount += s.bilateralSwitchCount;

        agg.ordersSent += s.ordersSent;
        agg.fills += s.fills;
        agg.cancels += s.cancels;
        agg.rejects += s.rejects;
        agg.physicalRequests += s.physicalRequests;
        agg.physicalCancels += s.physicalCancels;

        agg.avgLatencyUs += s.avgLatencyUs * s.latencySampleCount;
        agg.latencySampleCount += s.latencySampleCount;
        if (s.maxLatencyUs > agg.maxLatencyUs) agg.maxLatencyUs = s.maxLatencyUs;

        count++;
    }

    if (agg.sessionTotalSec > 0) {
        agg.bilateralRatio = (double)agg.bilateralTimeSec / agg.sessionTotalSec;
        agg.timeAtBestRatio = (double)agg.timeAtBestSec / agg.sessionTotalSec;
    }
    if (agg.spreadSampleCount > 0)
        agg.avgSpreadTicks = agg.totalSpreadTicks / agg.spreadSampleCount;
    if (agg.ordersSent > 0) {
        agg.fillRatio = (double)agg.fills / agg.ordersSent;
        agg.cancelRatio = (double)agg.cancels / agg.ordersSent;
    }
    if (agg.latencySampleCount > 0)
        agg.avgLatencyUs /= agg.latencySampleCount;

    return agg;
}

QuoteStatistics::SessionSummary QuoteStatistics::getSessionSummary() const {
    SessionSummary summary;
    summary.date = m_currentDate;

    double sumBilateralRatio = 0, sumSpread = 0, sumFillRatio = 0;
    double sumCancelRatio = 0, sumLatency = 0, sumTimeAtBest = 0;
    int count = 0;

    for (const auto& pair : m_stats) {
        auto s = pair.second.getResult();
        if (s.sessionTotalSec == 0) continue;

        count++;
        summary.totalOrders += s.ordersSent;
        summary.totalFills += s.fills;
        summary.totalCancels += s.cancels;
        summary.totalRejects += s.rejects;
        summary.totalSwitches += s.bilateralSwitchCount;
        summary.totalPhysicalRequests += s.physicalRequests;
        summary.totalPhysicalCancels += s.physicalCancels;

        sumBilateralRatio += s.bilateralRatio;
        sumSpread += s.avgSpreadTicks;
        sumFillRatio += s.fillRatio;
        sumCancelRatio += s.cancelRatio;
        sumLatency += (double)s.avgLatencyUs;
        sumTimeAtBest += s.timeAtBestRatio;
    }

    if (count > 0) {
        summary.totalCodes = count;
        summary.avgBilateralRatio = sumBilateralRatio / count;
        summary.avgSpreadTicks = sumSpread / count;
        summary.avgFillRatio = sumFillRatio / count;
        summary.avgCancelRatio = sumCancelRatio / count;
        summary.avgLatencyUs = sumLatency / count;
        summary.avgTimeAtBestRatio = sumTimeAtBest / count;
    }

    return summary;
}

// ============================================================================
// P1 batch-3.3: per-trading-day counter persistence (CSV sidecar).
// ============================================================================
static double qs_nowSec() {
    return std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

static std::string qs_path(const std::string& dir, uint32_t date) {
    return dir + "/quote_counters_" + std::to_string(date) + ".csv";
}

bool QuoteStatistics::loadFromDisk(uint32_t date) {
    std::ifstream in(qs_path(_persistDir, date));
    if (!in.is_open()) return false;
    std::string line;
    if (!std::getline(in, line)) return false;
    if (line != "date," + std::to_string(date)) return false;   // stale file
    size_t restored = 0;
    while (std::getline(in, line)) {
        std::stringstream ss(line);
        std::string code, o, f, c, r, pr, pc;
        if (!std::getline(ss, code, ',')) continue;
        if (!std::getline(ss, o, ',')) continue;
        if (!std::getline(ss, f, ',')) continue;
        if (!std::getline(ss, c, ',')) continue;
        if (!std::getline(ss, r, ',')) continue;
        auto& st = getOrCreate(code);
        st.restoreCounters((uint32_t)std::stoul(o), (uint32_t)std::stoul(f),
                           (uint32_t)std::stoul(c), (uint32_t)std::stoul(r));
        // P1-6: physical counters are OPTIONAL trailing columns — files
        // written before this change simply restore 0.  Parsed defensively:
        // a torn trailing column must not throw out of the restore path.
        if (std::getline(ss, pr, ',') && std::getline(ss, pc, ',')) {
            uint32_t req = 0, canc = 0;
            try { req = (uint32_t)std::stoul(pr); canc = (uint32_t)std::stoul(pc); }
            catch (...) { req = 0; canc = 0; }
            st.restorePhysicalCounters(req, canc);
        }
        ++restored;
    }
    WTSLogger::log_by_cat("om_quote", LL_INFO,
        "QuoteStatistics: restored counters for {} contracts (tdate={})", restored, date);
    return restored > 0;
}

void QuoteStatistics::persistToDisk() {
    if (m_currentDate == 0) return;
    std::ofstream out(qs_path(_persistDir, m_currentDate), std::ios::trunc);
    if (!out.is_open()) return;
    out << "date," << m_currentDate << "\n";
    for (const auto& [code, st] : m_stats) {
        auto r = st.getResult();
        out << code << ',' << r.ordersSent << ',' << r.fills << ','
            << r.cancels << ',' << r.rejects << ','
            << r.physicalRequests << ',' << r.physicalCancels << "\n";
    }
    _countersDirty = false;
    _lastPersistSec = qs_nowSec();
}

void QuoteStatistics::maybePersist() {
    if (!_countersDirty || m_currentDate == 0) return;
    const double now = qs_nowSec();
    if (now - _lastPersistSec < 5.0) return;   // at most one write per 5s
    persistToDisk();
}

} // namespace wt_option
