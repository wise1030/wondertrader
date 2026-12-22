/*!
 * \file OptionRfqLedger.h
 * \brief P3: 有界 RFQ 逐笔账本（纯数据，无发单逻辑；仅允许 AEP worker 线程读写）
 *
 * 身份键 rfqKey = tradingDay|stdCode|rfqId（必要时前缀 channelId），禁止裸 rfqId 跨合约/跨日关联。
 * 单合约活跃/待回应上限 64 条，全局完成环形上限 4096 条。
 */
#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "WTSRfqDef.hpp"

namespace wt_option {

enum class RfqState {
    Received = 0,
    Queued,
    Sending,
    Quoted,
    Acked,
    Filled,
    Canceled,
    Rejected,
    Expired,
    Unsupported,
    BlockedByRisk,
    BlockedByRateLimit,
    Overflow,
    Manual,
    // v6.3: 由窗口内/在场连续报价满足的询价回应（CFFEX 不填 ForQuoteSysID、按合约时间窗认定）。
    // 尾置新枚举值，不影响既有枚举数值；属终态，进入后转入有界 _completed 环，不滞留 _active。
    CoveredByContinuous
};

inline const char* rfqStateName(RfqState s)
{
    switch (s) {
        case RfqState::Received:          return "Received";
        case RfqState::Queued:            return "Queued";
        case RfqState::Sending:           return "Sending";
        case RfqState::Quoted:            return "Quoted";
        case RfqState::Acked:             return "Acked";
        case RfqState::Filled:            return "Filled";
        case RfqState::Canceled:          return "Canceled";
        case RfqState::Rejected:          return "Rejected";
        case RfqState::Expired:           return "Expired";
        case RfqState::Unsupported:       return "Unsupported";
        case RfqState::BlockedByRisk:     return "BlockedByRisk";
        case RfqState::BlockedByRateLimit:return "BlockedByRateLimit";
        case RfqState::Overflow:          return "Overflow";
        case RfqState::Manual:            return "Manual";
        case RfqState::CoveredByContinuous: return "CoveredByContinuous";
    }
    return "Unknown";
}

inline bool isRfqTerminalState(RfqState s)
{
    switch (s) {
        case RfqState::Filled:
        case RfqState::Canceled:
        case RfqState::Rejected:
        case RfqState::Expired:
        case RfqState::Unsupported:
        case RfqState::BlockedByRisk:
        case RfqState::BlockedByRateLimit:
        case RfqState::Overflow:
        case RfqState::Manual:
        case RfqState::CoveredByContinuous:
            return true;
        default:
            return false;
    }
}

inline std::string makeRfqKey(uint32_t tradingDay, const char* stdCode, const char* rfqId)
{
    return std::to_string(tradingDay) + "|" + (stdCode ? stdCode : "") + "|" + (rfqId ? rfqId : "");
}

struct RfqEntry {
    std::string     rfqKey;
    wtp::WTSRfqInfo info{};
    RfqState        state = RfqState::Received;
    uint64_t        recvMs = 0;
    uint64_t        sentMs = 0;
    uint64_t        ackedMs = 0;
    uint64_t        doneMs = 0;
    uint32_t        bidLocalId = 0;
    uint32_t        askLocalId = 0;
    uint64_t        pairKey = 0;
    double          bidPrice = 0.0;
    double          askPrice = 0.0;
    double          bidQty = 0.0;
    double          askQty = 0.0;
    double          windowMs = 5000.0;      // P4.1: 该笔回应截止窗口（用于按时率统计）
    bool            budgetCharged = false;  // P4.1: 是否占用切换中全局预算（由账本单源加/减）
    std::string     reason;
};

class OptionRfqLedger {
public:
    static constexpr size_t kMaxPerContract = 64;
    static constexpr size_t kMaxCompleted = 4096;

    void rollDay(uint32_t tradingDay)
    {
        if (_statsDay != tradingDay) {
            _statsDay = tradingDay;
            _receivedTotal = _sentTotal = _onTimeTotal = 0;
            _expiredTotal = _rejectedTotal = _blockedTotal = 0;
            _coveredTotal = 0;
        }
    }

    /// 接收询价（同 rfqKey 幂等去重；单合约超限记 Overflow 审计）。返回是否新入队。
    bool onReceived(const wtp::WTSRfqInfo& rfq, uint32_t tradingDay, uint64_t nowMs,
                    std::string* outKey = nullptr, bool* outOverflow = nullptr,
                    double windowMs = 5000.0)
    {
        rollDay(tradingDay);
        const std::string key = makeRfqKey(tradingDay, rfq.stdCode, rfq.rfqId);
        if (outKey) *outKey = key;
        if (outOverflow) *outOverflow = false;
        if (_active.find(key) != _active.end() || _completedKeys.find(key) != _completedKeys.end())
            return false;

        ++_receivedTotal;   // P4.1: 当日单调累计（不受 4096 完成环覆盖影响）
        const std::string code = rfq.stdCode;
        auto& q = _contractQueue[code];
        if (q.size() >= kMaxPerContract) {
            RfqEntry entry;
            entry.rfqKey = key;
            entry.info = rfq;
            entry.recvMs = rfq.recvMs ? rfq.recvMs : nowMs;
            entry.windowMs = windowMs;
            entry.state = RfqState::Overflow;
            entry.doneMs = nowMs;
            entry.reason = "per-contract queue cap (64) exceeded";
            ++_blockedTotal;
            pushCompleted(std::move(entry));
            if (outOverflow) *outOverflow = true;
            return false;
        }

        RfqEntry entry;
        entry.rfqKey = key;
        entry.info = rfq;
        entry.recvMs = rfq.recvMs ? rfq.recvMs : nowMs;
        entry.windowMs = windowMs;
        entry.state = RfqState::Queued;
        _active.emplace(key, std::move(entry));
        q.push_back(key);
        return true;
    }

    RfqEntry* find(const std::string& key)
    {
        auto it = _active.find(key);
        return it == _active.end() ? nullptr : &it->second;
    }

    const RfqEntry* find(const std::string& key) const
    {
        auto it = _active.find(key);
        return it == _active.end() ? nullptr : &it->second;
    }

    const std::deque<std::string>* queueFor(const char* stdCode) const
    {
        auto it = _contractQueue.find(stdCode ? stdCode : "");
        return it == _contractQueue.end() ? nullptr : &it->second;
    }

    void removeFromQueue(const std::string& key)
    {
        auto it = _active.find(key);
        if (it == _active.end()) return;
        auto qit = _contractQueue.find(it->second.info.stdCode);
        if (qit != _contractQueue.end()) {
            auto& q = qit->second;
            q.erase(std::remove(q.begin(), q.end(), key), q.end());
        }
    }

    // --- P4.1: 预算占用单源记账（ledger 内部维护计数，策略层只读 budgetChargedCount()） ---
    bool chargeBudget(const std::string& key)
    {
        auto it = _active.find(key);
        if (it == _active.end() || it->second.budgetCharged) return false;
        it->second.budgetCharged = true;
        ++_chargedCount;
        return true;
    }

    bool releaseBudget(const std::string& key)
    {
        auto it = _active.find(key);
        if (it == _active.end() || !it->second.budgetCharged) return false;
        it->second.budgetCharged = false;
        if (_chargedCount > 0) --_chargedCount;
        return true;
    }

    uint32_t budgetChargedCount() const { return _chargedCount; }

    bool isBudgetCharged(const std::string& key) const
    {
        auto it = _active.find(key);
        return it != _active.end() && it->second.budgetCharged;
    }

    void resetBudgetTracking()
    {
        for (auto& kv : _active) kv.second.budgetCharged = false;
        _chargedCount = 0;
    }

    // --- P4.1: 当日单调义务指标 ---
    uint64_t receivedTotal() const { return _receivedTotal; }
    uint64_t sentTotal() const { return _sentTotal; }
    uint64_t onTimeTotal() const { return _onTimeTotal; }
    uint64_t expiredTotal() const { return _expiredTotal; }
    uint64_t rejectedTotal() const { return _rejectedTotal; }
    uint64_t blockedTotal() const { return _blockedTotal; }
    uint64_t coveredTotal() const { return _coveredTotal; }   // v6.3: 其中由连续报价窗口覆盖的笔数（已含在 sentTotal 内）

    /// 状态迁移；终态从活跃表移入全局 4096 环形完成表。
    /// P4.1/v6.3：进入 Quoted 或任意终态自动释放预算占用（恰好一次）；
    /// sentMs 仅在 Quoted / CoveredByContinuous（连续覆盖视为回应发出时刻）写入。
    void transition(const std::string& key, RfqState st, uint64_t nowMs, const char* reason = "")
    {
        auto it = _active.find(key);
        if (it == _active.end()) return;
        const std::string code = it->second.info.stdCode;
        RfqEntry entry = std::move(it->second);
        _active.erase(it);
        auto qit = _contractQueue.find(code);
        if (qit != _contractQueue.end()) {
            auto& q = qit->second;
            q.erase(std::remove(q.begin(), q.end(), key), q.end());
        }

        // 预算释放：Quoted（已发出留场）或终态释放“切换中”槽位，清标记保证幂等
        if (entry.budgetCharged && (st == RfqState::Quoted || isRfqTerminalState(st))) {
            entry.budgetCharged = false;
            if (_chargedCount > 0) --_chargedCount;
        }

        const bool wasSent = (entry.sentMs != 0);
        entry.state = st;
        if (reason && reason[0] != '\0') entry.reason = reason;
        if ((st == RfqState::Quoted || st == RfqState::CoveredByContinuous) && entry.sentMs == 0) {
            entry.sentMs = nowMs;
        }
        if (st == RfqState::Acked && entry.ackedMs == 0)
            entry.ackedMs = nowMs;

        // 当日指标：仅首次真实发单与首次进入对应终态计入
        if (!wasSent && entry.sentMs != 0) {
            ++_sentTotal;
            if (nowMs >= entry.recvMs && (nowMs - entry.recvMs) <= entry.windowMs)
                ++_onTimeTotal;
        }
        if (isRfqTerminalState(st)) {
            if (st == RfqState::Expired) ++_expiredTotal;
            if (st == RfqState::Rejected || st == RfqState::Unsupported) ++_rejectedTotal;
            if (st == RfqState::BlockedByRisk || st == RfqState::BlockedByRateLimit
                || st == RfqState::Overflow) ++_blockedTotal;
            if (st == RfqState::CoveredByContinuous) ++_coveredTotal;
            entry.doneMs = nowMs;
            pushCompleted(std::move(entry));
        } else {
            _active.emplace(key, std::move(entry));
        }
    }

    /// 按 pairKey 查找活跃 RFQ（OQM 回报 pairKey → rfqKey 关联）
    std::string keyByPair(uint64_t pairKey) const
    {
        for (const auto& kv : _active) {
            if (kv.second.pairKey == pairKey && pairKey != 0)
                return kv.first;
        }
        return "";
    }

    size_t activeCount() const { return _active.size(); }
    size_t completedCount() const { return _completed.size(); }
    uint64_t overflowCount() const { return _overflows; }

    /// UI 快照：活跃优先（按接收时间倒序），其后完成记录倒序，最多 maxItems 条。
    std::vector<RfqEntry> snapshot(size_t maxItems = 200) const
    {
        std::vector<RfqEntry> out;
        out.reserve(std::min(maxItems, _active.size() + _completed.size()));
        for (const auto& kv : _active) out.push_back(kv.second);
        for (auto it = _completed.rbegin(); it != _completed.rend(); ++it) out.push_back(*it);
        std::sort(out.begin(), out.end(), [](const RfqEntry& a, const RfqEntry& b) {
            const bool ta = !isRfqTerminalState(a.state);
            const bool tb = !isRfqTerminalState(b.state);
            if (ta != tb) return ta;
            return a.recvMs > b.recvMs;
        });
        if (out.size() > maxItems) out.resize(maxItems);
        return out;
    }

private:
    void pushCompleted(RfqEntry&& entry)
    {
        if (_completedKeys.size() >= kMaxCompleted) {
            _completedKeys.erase(_completed.front().rfqKey);
            _completed.pop_front();
        }
        if (entry.state == RfqState::Overflow) ++_overflows;
        _completedKeys.insert(entry.rfqKey);
        _completed.push_back(std::move(entry));
    }

    std::unordered_map<std::string, RfqEntry> _active;
    std::unordered_map<std::string, std::deque<std::string>> _contractQueue;
    std::deque<RfqEntry> _completed;
    std::unordered_set<std::string> _completedKeys;
    uint64_t _overflows = 0;
    uint32_t _chargedCount = 0;
    uint32_t _statsDay = 0;
    uint64_t _receivedTotal = 0, _sentTotal = 0, _onTimeTotal = 0;
    uint64_t _expiredTotal = 0, _rejectedTotal = 0, _blockedTotal = 0;
    uint64_t _coveredTotal = 0;
};

} // namespace wt_option
