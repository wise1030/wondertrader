/*!
 * \file OptionCommandHandlers.h
 * \brief Phase 2 seam: STOP/RESUME/PANIC/QMODE/ORDER/CANCEL command wiring.
 *
 * The handlers depend only on small hooks, so they are testable without the
 * HftOptionStrategy shell and the shell no longer owns command parsing.
 */
#pragma once

#include "CommandBus.h"
#include "trading/TradingState.h"

#include <cstdint>
#include <functional>
#include <string>

namespace wt_option {

class OptionCommandHandlers {
public:
    using SetStateFn = std::function<void(TradingStateType, const std::string&)>;
    using ChannelReadyFn = std::function<bool()>;
    using SetQModeFn = std::function<bool(const std::string& mode, std::string& err)>;
    using ExecuteOrderFn = std::function<int32_t(const std::string& code, bool isBuy,
                                                double price, uint32_t qty)>;
    using CancelAllFn = std::function<void(const std::string& code)>;
    /// P2: cancel one order by framework localid (UI double-click cancel).
    using CancelOneFn = std::function<bool(uint32_t localid, std::string& err)>;
    /// P2: hot parameter write. The strategy validates the whitelist and
    /// applies via its existing hot-update path (sync_param ptr when present,
    /// member + applyHotParams otherwise). Only truly hot-effective keys are
    /// accepted (5 alpha weights + max_tps).
    using SetHotParamFn = std::function<bool(const std::string& key, double value, std::string& err)>;
    using ResetHotParamFn = std::function<bool(const std::string& key, std::string& err)>;   // batch 3
    /// P3: single-code quote mode (UI double-click pos toggle).
    using SetQModeOneFn = std::function<bool(const std::string& code, const std::string& mode, std::string& err)>;
    /// P3: cancel every live order (UI Cancel All).
    using CancelAllLiveFn = std::function<uint32_t()>;   // returns cancels issued
    /// P4: RFQ 人工回应 / 忽略（策略 worker 实时定价与幂等校验，拒绝浏览器传价）
    using RfqCommandFn = std::function<bool(const std::string& rfqKey, std::string& err)>;

    struct Hooks {
        SetStateFn setState;
        ChannelReadyFn channelReady;
        SetQModeFn setQModeAll;
        ExecuteOrderFn executeOrder;
        CancelAllFn cancelAll;
        CancelOneFn cancelOne;
        SetHotParamFn setHotParam;
        ResetHotParamFn resetHotParam;   // batch 3 (§D-3): PARAMRESET
        SetQModeOneFn setQModeOne;
        CancelAllLiveFn cancelAllLive;
        RfqCommandFn rfqRespond;
        RfqCommandFn rfqIgnore;
        /// 2026-12-08 (RESUME latch-clear fix): the UI RESUME verb must clear
        /// the PnlLimit/pricer panic latches exactly like the hot-param
        /// command==3 path — otherwise the operator RESUME is re-forced to
        /// Panic on the next batch (observed 09:06:58 on 2026-12-08, and
        /// 13:33/13:48 on 2026-12-07).
        std::function<void()> clearPanicLatch;
    };

    void registerAll(CommandBus& bus, Hooks hooks);

    /// P1 batch-5.4: startup replay of persisted hot params goes through the
    /// same handler the UI SETPARAM command uses (member write when the shm
    /// pointer is not yet bound).
    bool setHotParam(const std::string& key, double value, std::string& err) {
        if (!m_hooks.setHotParam) { err = "handler not wired"; return false; }
        return m_hooks.setHotParam(key, value, err);
    }

    /// Batch 3 (§D-3): PARAMRESET,<key> — drop one hot override, re-push the
    /// config default.  Exposed for the replay/UI layer the same way.
    bool resetHotParam(const std::string& key, std::string& err) {
        if (!m_hooks.resetHotParam) { err = "handler not wired"; return false; }
        return m_hooks.resetHotParam(key, err);
    }

private:
    Hooks m_hooks;
};

} // namespace wt_option
