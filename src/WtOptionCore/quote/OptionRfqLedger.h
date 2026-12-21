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
    Manual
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
    std::string     reason;
};

class OptionRfqLedger {
public:
    static constexpr size_t kMaxPerContract = 64;
    static constexpr size_t kMaxCompleted = 4096;

    /// 接收询价（同 rfqKey 幂等去重；单合约超限记 Overflow 审计）。返回是否新入队。
    bool onReceived(const wtp::WTSRfqInfo& rfq, uint32_t tradingDay, uint64_t nowMs,
                    std::string* outKey = nullptr, bool* outOverflow = nullptr)
    {
        const std::string key = makeRfqKey(tradingDay, rfq.stdCode, rfq.rfqId);
        if (outKey) *outKey = key;
        if (outOverflow) *outOverflow = false;
        if (_active.find(key) != _active.end() || _completedKeys.find(key) != _completedKeys.end())
            return false;

        const std::string code = rfq.stdCode;
        auto& q = _contractQueue[code];
        if (q.size() >= kMaxPerContract) {
            RfqEntry entry;
            entry.rfqKey = key;
            entry.info = rfq;
            entry.recvMs = rfq.recvMs ? rfq.recvMs : nowMs;
            entry.state = RfqState::Overflow;
            entry.doneMs = nowMs;
            entry.reason = "per-contract queue cap (64) exceeded";
            pushCompleted(std::move(entry));
            if (outOverflow) *outOverflow = true;
            return false;
        }

        RfqEntry entry;
        entry.rfqKey = key;
        entry.info = rfq;
        entry.recvMs = rfq.recvMs ? rfq.recvMs : nowMs;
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

    /// 状态迁移；终态从活跃表移入全局 4096 环形完成表。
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
        entry.state = st;
        if (reason && reason[0] != '\0') entry.reason = reason;
        if (st == RfqState::Quoted || st == RfqState::Acked || st == RfqState::Sending) {
            if (entry.sentMs == 0) entry.sentMs = nowMs;
            if (st == RfqState::Acked) entry.ackedMs = nowMs;
        }
        if (isRfqTerminalState(st)) {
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
};

} // namespace wt_option
