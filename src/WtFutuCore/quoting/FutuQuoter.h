/*!
 * \file FutuQuoter.h
 * \brief Multi-mode quoting engine (三主模式互斥内核 + 可选 scout 插件)
 *
 * 主模式由 QuoterConfig.quote_mode (QuoteMode) 唯一决定, 无 legacy 分支、无档位混排 (主报价全部单对):
 *   - QuoteMode::A  : 原生交易所 quote 报价对状态机 (stra_quote / stra_cancel_quote 整对原子改撤, 双腿等量);
 *   - QuoteMode::B1 : 普通买卖单双边做市义务对 (非豁免时段满 base_qty 手, retreat 硬检验 + teenie + W_max 内钳);
 *   - QuoteMode::B2 : 普通买卖单自由做市 (手数/retreat/价格与 B1 同源, 唯一区别为单腿独立准入与保有, 可挂单边, 无 W_max 成对联考)。
 * v2.0 统一 retreat: 三模式共用同一套分方向最新成交价/到期清空硬检验 (内钳硬边界与保有单点检验, 非上游软退价)。
 * scout 为可选独立探测小手数插件 (默认全关; scout 成交快撤全部 scout 并强制连带整对撤主做市剩余报单)。
 *
 * 公共方法签名保持与既有 StrategyCoordinator/FutuRuntimeOps/测试调用兼容。
 */
#pragma once

#include <functional>
#include <string>
#include <vector>
#include <cstdint>
#include <cmath>
#include <unordered_map>
#include <unordered_set>
#include "../../Includes/ExecuteDefs.h"
#include "../../Includes/WTSMarcos.h"
#include "../../Includes/FasterDefs.h"
#include "infra/SpinLockGuard.h"
#include "quoting/BilateralQuoteStats.h"
#include "quoting/PreTradeDecision.h"
#include "monitor/PerformanceMonitor.h"
#include "quoting/QuoteMode.h"

NS_WTP_BEGIN
class IUftStraCtx;
class WTSSessionInfo;
NS_WTP_END

namespace futu
{

class FutuPortfolio;
class UnifiedOrderTracker;
enum class CancelReason : uint8_t; // 前置声明 (定义在 UnifiedOrderTracker.h)

struct QuoteLevel
{
    double price;                    ///< Current quote price
    double qty;                      ///< Current quote quantity
    std::vector<uint32_t> order_ids; ///< Active order IDs
    uint8_t level_index;             ///< Level index for O(1) lookup
    bool is_bid;                     ///< true=bid, false=ask

    QuoteLevel() : price(0), qty(0), level_index(0), is_bid(true) {}

    bool hasOrders() const { return !order_ids.empty(); }
};

/// 装配期配置快照; 运行期活值 (如 base_qty) 必须直接读 _cfg 字段以响应热更 setter。
struct QuoterConfig
{
    std::string code;
    double base_spread;             ///< 退化兜底全宽 tick 数 (B2 用)
    double base_qty;                ///< 主报价每边手数 (A/B1/B2 同源, 热参 base_qty 实时生效)
    double tick_size;

    double max_price_deviation;     ///< B2 超界价格验证阈值

    bool price_protection;
    double protect_ticks;

    double min_valid_qty;           ///< 有效深度阈值 (装配自 obligationMinQty), 用于双边统计与重挂深度判定
    double obligation_min_qty;      ///< 有效深度义务阈值
    double obligation_max_spread_ticks; ///< 双边全宽上限 W_max (ticks, 统一全宽口径)
    double scout_qty;               ///< scout 插件手数 (固定整数手, 仅 scout_enabled 时使用)

    // 主模式与插件扩展参数 (v2.1: A/B1/B2 均可选开启 scout, 默认全 false)
    QuoteMode quote_mode;

    bool scout_enabled;
    double scout_offset_ticks;
    double scout_move_cancel_ticks;
    double scout_cancel_budget_ratio;

    uint32_t quote_min_interval_ms;   ///< 模式 A 新发对最小间隔 (ms)
    uint32_t quote_cancel_retry_ms;   ///< 模式 A CancelPending 重试撤间隔 (ms)

    QuoterConfig()
        : base_spread(2.0), base_qty(5.0), tick_size(1.0), max_price_deviation(20.0), price_protection(true),
          protect_ticks(1.0), min_valid_qty(1.0), obligation_min_qty(10.0),
          obligation_max_spread_ticks(10.0), scout_qty(1.0), quote_mode(QuoteMode::B1),
          scout_enabled(false), scout_offset_ticks(1.0), scout_move_cancel_ticks(2.0),
          scout_cancel_budget_ratio(0.6),
          quote_min_interval_ms(200), quote_cancel_retry_ms(500)
    {}
};

class FutuQuoter
{
public:
    FutuQuoter();
    ~FutuQuoter() {}

    void init(const QuoterConfig& cfg);
    void setOrderTracker(UnifiedOrderTracker* tracker) { _tracker = tracker; }
    void setPerformanceMonitor(PerformanceMonitor* m) { _perf = m; }

    const QuoterConfig& config() const { return _cfg; }
    void updateQuotingParams(double base_spread, double base_qty)
    {
        RecursiveSpinGuard _g(_lock);
        _cfg.base_spread = base_spread;
        _cfg.base_qty = base_qty;
    }
    void updateProtectionParams(bool price_protection, double protect_ticks)
    {
        RecursiveSpinGuard _g(_lock);
        _cfg.price_protection = price_protection;
        _cfg.protect_ticks = protect_ticks;
    }
    void updateMaxPriceDeviation(double max_price_deviation)
    {
        RecursiveSpinGuard _g(_lock);
        _cfg.max_price_deviation = max_price_deviation;
    }

    struct QuoteRequest
    {
        double mid;
        double l0_bid_price;
        double l0_ask_price;
        double spread_mult = 1.0;
        bool allow_bid = true;
        bool allow_ask = true;
        uint64_t now = 0;
        double upper_limit = 0;
        double lower_limit = 0;
        double best_bid = 0;
        double best_ask = 0;
        uint32_t uTime = 0;
        uint32_t sec_in_min = 0;
        RiskVerdict verdict;
        StrategyInputs strategy;
    };

    uint32_t refreshQuotes(wtp::IUftStraCtx* ctx, const QuoteRequest& req);

    void cancelAll(wtp::IUftStraCtx* ctx);
    void cancelSide(wtp::IUftStraCtx* ctx, bool cancel_bid);

    void setCancelRequestHook(std::function<void()> fn) { _cancel_req_hook = std::move(fn); }
    /// 注入纯只读撤单窗口使用率来源 (scout 软预算节流新发 scout 用, 绝不延迟撤单)
    void setCancelWindowUsageFn(std::function<double()> fn) { _cancel_window_usage_fn = std::move(fn); }

    bool isSelfCancelledId(uint32_t id) const;
    void reconcileSlotsWithTracker(wtp::IUftStraCtx* ctx);

    void setReconcileGraceMs(uint64_t graceMs)
    {
        RecursiveSpinGuard _g(_lock);
        _reconcile_grace_ms = graceMs;
    }
    void setReplayClockMode(bool enable, std::function<uint64_t()> replay_now_fn = nullptr);

    uint32_t cancelLevelOrders(wtp::IUftStraCtx* ctx, QuoteLevel& level, CancelReason reason, uint64_t now = 0);

    /// 主 retreat 参数注入 (非虚普通方法; 由装配层从 modules.selfTradeCalibrator.retreatTicks/retreatCooldownMs 注入)
    void setMainRetreatParams(double ticks, uint32_t cooldown_ms);
    /// 标记由外部管理器 (如 tracker STALE) 撤掉的自有 MM 单归属, 避免实盘撤成被误判为外部撤单补挂
    void noteExternalManagerCancelId(uint32_t id);

    void onOrder(uint32_t localid, bool isCanceled, double leftQty, uint32_t uTime_HHMM = 0, uint32_t sec_in_min = 0);
    void onEntrustAck(uint32_t localid, uint32_t uTime_HHMM, uint32_t sec_in_min);

    /// v2.1 统一成交入口 (内部一次加锁 + 一次查近期发单路由保留环, 不按终态 onOrder 即时删除映射):
    ///   - 非本 Quoter 近期单 (或已超 4096 条 FIFO 淘汰) 返回 false 不动作;
    ///   - scout 成交: 快撤全部 scout + 强制连带撤主做市剩余 (A 走 stra_cancel_quote), 不写主 retreat 锚, 返回 true;
    ///   - 主腿成交: 写本方向主 retreat 锚 + 整对撤主剩余 (A 走 sendNativeCancelUnlocked), 返回 true。
    /// 重挂统一在下一 tick 行情线程 processQuoting 完成, 成交回报线程绝不发新报价单。
    bool onTrade(uint32_t localid, double vol, double price, uint32_t uTime_HHMM = 0, uint32_t sec_in_min = 0);

    bool isMyOrder(uint32_t localid) const;

    bool initBilateralStats(WTSSessionInfo* sessInfo)
    {
        BilateralStatsConfig bcfg;
        bcfg.min_valid_qty = _cfg.min_valid_qty;
        bcfg.bilateral_stats_max_spread_ticks = _cfg.obligation_max_spread_ticks;
        _bilateral_stats.setConfig(bcfg);
        return _bilateral_stats.setSessionInfo(sessInfo, _cfg.code.c_str());
    }

    const BilateralQuoteStats& getBilateralStats() const { return _bilateral_stats; }
    BilateralQuoteStats& getBilateralStats() { return _bilateral_stats; }

    /// 兼容保留: 现在表示是否为原生报价模式 (quote_mode == A)
    bool useBilateralQuote() const { return _cfg.quote_mode == QuoteMode::A; }
    bool isNativeQuoteMode() const { return _cfg.quote_mode == QuoteMode::A; }
    QuoteMode quoteMode() const { return _cfg.quote_mode; }

    ValidQuoteSnapshot getValidQuoteSnapshot() const;

    /// 纯统计: 记录一笔风控/豁免停报窗口样本 (不改任何发撤单行为, 供 processQuoting 入口风控早退调用)
    void recordRiskExemptSample(uint32_t uTime_HHMM, uint32_t sec_in_min);

private:
    static inline double normalizeQuoteLots(double qty)
    {
        if (!std::isfinite(qty) || qty <= 0.0)
            return 0.0;
        return std::max(1.0, std::round(qty));
    }

    __attribute__((always_inline)) inline bool
    validatePrice(double price, double mid, double upper_limit, double lower_limit) const
    {
        if (std::isnan(price) || std::isinf(price) || price <= 0)
            return false;
        if (upper_limit > 0 && price > upper_limit)
            return false;
        if (lower_limit > 0 && price < lower_limit)
            return false;
        if (_cfg.max_price_deviation > 0 && mid > 0 && _cfg.tick_size > 0) {
            double deviation_ticks = std::abs(price - mid) / _cfg.tick_size;
            if (deviation_ticks > _cfg.max_price_deviation)
                return false;
        }
        return true;
    }

    struct OrderLevelInfo
    {
        static constexpr uint8_t KIND_B2_LEVEL = 0;
        static constexpr uint8_t KIND_B1_OBLIGATION = 1;
        static constexpr uint8_t KIND_SCOUT = 2;
        static constexpr uint8_t KIND_A_QUOTE = 3;

        uint8_t kind;
        uint8_t level; ///< 兼容保留字段 (主槽与 scout 均填 0)
        bool is_bid;
    };

    enum class NativePairState : uint8_t
    {
        IDLE = 0,
        WORKING = 1,
        CANCEL_PENDING = 2
    };

    static constexpr uint32_t SCOUT_TRACKER_LEVEL_INDEX = 200; // tracker 内部 level_index 标记 (uint8_t 范围内, 避开 0..9 档位)

    void recomputeLevelQtyUnlocked(QuoteLevel& level) const;
    void computeLevelLiveStatsUnlocked(const QuoteLevel& level,
                                       double& liveQty, double& wAvgPrice, uint32_t& liveCnt) const;
    QuoteLevel* resolveOwnedLevelUnlocked(const OrderLevelInfo& info);
    void collectOrdinaryLevelsUnlocked(std::vector<QuoteLevel*>& out);
    uint64_t effectiveNowLocked() const;

    bool registerPlacedOrderUnlocked(uint32_t localid,
                                     QuoteLevel& level,
                                     uint32_t levelIndex,
                                     bool isBid,
                                     double price,
                                     double qty,
                                     double mid,
                                     uint64_t now,
                                     uint8_t kind = OrderLevelInfo::KIND_B2_LEVEL);

    uint32_t cancelLevelOrdersUnlocked(wtp::IUftStraCtx* ctx, QuoteLevel& level, CancelReason reason, uint64_t now);
    ValidQuoteSnapshot getValidQuoteSnapshotUnlocked() const;
    void sampleBilateralStatsUnlocked(uint32_t uTime, uint32_t sec, bool risk_exempt);
    void noteSelfCancelledLocked(uint32_t id);

    // ---- B2 单层自由做市内核 (FutuQuoterB2.cpp) ----
    uint32_t refreshB2FlexibleUnlocked(wtp::IUftStraCtx* ctx, const QuoteRequest& req, bool& risk_exempt);

    // ---- 统一主 retreat 状态 (Quoter 锁内读写, 三主模式同源) ----
    void expireRetreatLocked(uint64_t now_ms);
    void fillRetreatBandInputUnlocked(ObligationBandInput& in, uint64_t now_ms) const;
    void writeMainRetreatOnFillUnlocked(bool is_buy, double price, uint64_t now_ms);
    void cancelOrdinaryMainBothUnlocked(wtp::IUftStraCtx* ctx, uint64_t now);
    void noteRecentOrderLocked(uint32_t localid, const OrderLevelInfo& info);

    // ---- v2.1 B1/B2 同源公共 helper (手数/护栏/带输入/单腿保有判据) ----
    double mainQtyObUnlocked() const;
    long long mainGuardTicksUnlocked() const;
    void fillMainBandInputUnlocked(const QuoteRequest& req, ObligationBandInput& bin, uint64_t now_ms) const;
    bool mainSingleLegKeepOkUnlocked(bool is_bid, double px, double live_q, uint32_t live_cnt, bool snap_ok,
                                     double best_bid, double best_ask, const ObligationBandInput& rin,
                                     long long guard_pt) const;

    // ---- B1 普通单做市义务内核 (FutuQuoterB1.cpp) ----
    uint32_t refreshB1ObligationUnlocked(wtp::IUftStraCtx* ctx, const QuoteRequest& req, bool& risk_exempt);
    ObligationBandResult computeObligationBandForReq(const QuoteRequest& req) const;

    // ---- 模式 A 原生报价对内核 (FutuQuoterNativeA.cpp) ----
    uint32_t refreshNativeAUnlocked(wtp::IUftStraCtx* ctx, const QuoteRequest& req, bool& risk_exempt);
    void sendNativeCancelUnlocked(wtp::IUftStraCtx* ctx, uint64_t now);
    void onNativeLegOrderUnlocked(uint32_t localid, bool isCanceled, double leftQty);

    // ---- Scout 可选插件 (FutuQuoterScout.cpp) ----
    void maintainScoutUnlocked(wtp::IUftStraCtx* ctx, const QuoteRequest& req, double main_bid_px, double main_ask_px);
    void cancelScoutUnlocked(wtp::IUftStraCtx* ctx, uint64_t now);
    uint32_t placeScoutSideUnlocked(wtp::IUftStraCtx* ctx, bool isBid, double price, double qty, double mid, uint64_t now);
    bool scoutHasAnyOrdersUnlocked() const;

private:
    std::function<void()> _cancel_req_hook;
    std::function<double()> _cancel_window_usage_fn;

    wtp::wt_hashmap<uint32_t, bool> _self_cancel_set;
    std::vector<uint32_t> _self_cancel_ring;
    size_t _self_cancel_head = 0;

    mutable RecursiveSpinLock _lock;

    QuoterConfig _cfg;

    // 主报价买卖槽 (B1/B2 普通单主报价共用一对槽位, 与 scout 完全隔离)
    QuoteLevel _ob_bid_level;
    QuoteLevel _ob_ask_level;

    // v2.0 统一主 retreat 状态 (分方向最新成交价与冷却到期时刻, 到期清空; 受 _lock 保护)
    double _ret_ticks = 2.0;
    uint32_t _ret_cooldown_ms = 3000;
    double _ret_buy_px = 0.0;
    uint64_t _ret_buy_until_ms = 0;
    double _ret_sell_px = 0.0;
    uint64_t _ret_sell_until_ms = 0;

    // 报价义务统计当前豁免状态 (主采样路径更新, onOrder/onEntrustAck 回调继承而不覆盖)
    bool _cur_risk_exempt_state = false;
    // Scout 独立槽位
    QuoteLevel _scout_bid_level;
    QuoteLevel _scout_ask_level;
    uint64_t _scout_last_place_ms = 0;
    uint64_t _scout_last_cancel_ms = 0;

    // 模式 A 报价对状态 (不进普通 MM tracker 自动撤池, 腿 ID 由 _nq_tracked_lids 识别)
    NativePairState _nq_state{NativePairState::IDLE};
    uint32_t _nq_bid_lid = 0;
    uint32_t _nq_ask_lid = 0;
    double _nq_bid_price = 0.0;
    double _nq_ask_price = 0.0;
    double _nq_qty = 0.0;
    double _nq_bid_left = 0.0;
    double _nq_ask_left = 0.0;
    bool _nq_bid_terminal = true;
    bool _nq_ask_terminal = true;
    uint64_t _nq_last_send_ms = 0;
    uint64_t _nq_last_cancel_attempt_ms = 0;
    uint64_t _nq_backoff_until_ms = 0;
    uint32_t _nq_fail_streak = 0;
    std::unordered_set<uint32_t> _nq_tracked_lids;

    UnifiedOrderTracker* _tracker;
    PerformanceMonitor* _perf = nullptr;
    wtp::IUftStraCtx* _ctx = nullptr;
    bool _allow_bid = true;
    bool _allow_ask = true;

    BilateralQuoteStats _bilateral_stats;

    wtp::wt_hashmap<uint32_t, OrderLevelInfo> _order_id_to_level;

    // v2.1 近期自有发单路由保留环: onOrder 终态清理活动槽/_order_id_to_level 时【不删本表】,
    // 按发单 FIFO 4096 容量自然覆盖淘汰; 兼容一张单多笔部分成交多次触发 onTrade 的语义。
    static constexpr size_t RECENT_ORDER_CAP = 4096;
    wtp::wt_hashmap<uint32_t, OrderLevelInfo> _recent_order_info;
    std::vector<uint32_t> _recent_order_ring;
    size_t _recent_order_head = 0;

    wtp::wt_hashmap<uint32_t, uint64_t> _slot_miss_since;
    uint64_t _reconcile_grace_ms = 2000;

    uint64_t _last_quote_now_ms = 0;
    uint64_t _last_quote_steady_ms = 0;
    bool _replay_clock_mode = false;
    std::function<uint64_t()> _replay_clock_fn;

    friend struct FutuBtClockTestAccess;
};

} // namespace futu
