/*!
 * \file BilateralQuoteStats.h
 * \brief 双边报价统计模块（Per-Quoter 独立，符合做市商义务考核语义）
 *
 * R3 v2 设计要点（2026-06）:
 *   - Per-Quoter 独立：每个 FutuQuoter 持有一个 BilateralQuoteStats 值成员
 *   - 累计加权 spread：以 min_valid_qty 为深度阈值，深度内按量加权计算 ask/bid 价
 *   - SessionInfo 注入：用 WTSSessionInfo::timeToMinutes 把 HHMM 映射到 session 累计分钟
 *     非交易时段返回 INVALID_UINT32 → 该次更新不计入统计
 *   - 内部时间单位：session 累计秒（minutes*60 + sec_in_min，单调）
 *   - 单一总占比（Q-X4=A）：bilateral_time_secs / session_total_secs
 *
 * 使用方式:
 *   1. 配置:    setConfig(BilateralStatsConfig{...});
 *   2. 注入:    setSessionInfo(commInfo->getSessionInfo());  // 必须，nullptr 会硬失败
 *   3. 日初:    onSessionStart(uTime_HHMM);
 *   4. 报单时:  update(snapshot, uTime_HHMM, sec_in_min);
 *   5. 日末:    onSessionEnd(uTime_HHMM);
 *   6. 输出:    formatString();
 *
 * 与 824 旧版差异:
 *   - 移除：share-pointer 的单实例管理（旧版 N quoter 共享同一状态机导致 N 倍累加）
 *   - 移除：基于 wallclock_ms 的 _session_time（语义错乱）
 *   - 移除：单档 has_valid_bid 的 ValidQuoteSnapshot（已移到 FutuQuoter 累计算法）
 *   - 新增：setSessionInfo + timeToMinutes 计算 session 累计时间
 *   - 新增：累计加权 spread（FutuQuoter::getValidQuoteSnapshot 端实现，本模块只接收结果）
 */
#pragma once

#include <cstdint>
#include <cmath>
#include <string>
#include <cstring>
#include "../../Includes/WTSSessionInfo.hpp"
#include "../../WTSTools/WTSLogger.h"

namespace futu
{

/// 有效报价快照（Per-Quoter，由 FutuQuoter::getValidQuoteSnapshot 累计加权计算后填充）
///
/// 累计加权语义（与交易所做市义务对齐）:
///   - has_valid_bid: bid 侧累计深度 ≥ min_valid_qty
///   - weighted_bid_price: 累计前 min_valid_qty 手的按量加权平均价
///     (最后一档可能只取一部分以恰好凑够 min_valid_qty)
///   - ask 侧对称
struct ValidQuoteSnapshot
{
    bool has_valid_bid;        ///< bid 侧累计深度是否够 min_valid_qty
    bool has_valid_ask;        ///< ask 侧累计深度是否够 min_valid_qty
    double weighted_bid_price; ///< bid 侧累计加权价
    double weighted_ask_price; ///< ask 侧累计加权价
    double tick_size;          ///< 合约最小变动价位
    // F-core C1-w0(2026-09-15): L0 最优档报价价 (avg 为全深度加权口径, w0 为 L0 口径)
    double best_bid_price;
    double best_ask_price;

    ValidQuoteSnapshot()
        : has_valid_bid(false), has_valid_ask(false), weighted_bid_price(0), weighted_ask_price(0), tick_size(1.0),
          best_bid_price(0), best_ask_price(0)
    {}

    /// 计算累计加权 spread（tick 数）
    inline double getSpreadTicks() const
    {
        if (!has_valid_bid || !has_valid_ask || tick_size <= 0)
            return 0.0;
        return (weighted_ask_price - weighted_bid_price) / tick_size;
    }

    /// F-core C1-w0: L0 最优档 spread（tick 数）
    inline double getL0SpreadTicks() const
    {
        if (!has_valid_bid || !has_valid_ask || tick_size <= 0)
            return 0.0;
        return (best_ask_price - best_bid_price) / tick_size;
    }
};

/// 双边报价统计配置
struct BilateralStatsConfig
{
    double min_valid_qty; ///< 累计深度阈值（手），如 ao=10
    double
        bilateral_stats_max_spread_ticks; ///< 统计判断的义务宽度上限(tick); 值由 FutuQuoter 从 obligation_max_spread_ticks 注入 (统一: 挂在哪=统计到哪)

    BilateralStatsConfig() : min_valid_qty(10.0), bilateral_stats_max_spread_ticks(50.0) {}
};

/// 双边报价统计结果
struct BilateralStatsResult
{
    uint64_t total_bilateral_time_sec; ///< 双边挂单累计时间（秒）
    uint64_t total_session_time_sec;   ///< session 全天交易时间（秒）
    double bilateral_ratio;            ///< 双边挂单时间占比 [0, 1]
    double avg_spread_ticks;           ///< 累计加权 spread 平均（tick）
    uint64_t bilateral_sample_count;   ///< 双边样本数
    uint32_t bilateral_switch_count;   ///< 双边状态切换次数

    BilateralStatsResult()
        : total_bilateral_time_sec(0), total_session_time_sec(0), bilateral_ratio(0), avg_spread_ticks(0),
          bilateral_sample_count(0), bilateral_switch_count(0)
    {}
};

/// 双边报价统计器（Per-Quoter 独立）
/// 2026-12-27 口径纯化:
///   - 单调时间锚点 accrueUntil: 同秒多次更新 delta=0 只更新状态不丢时长, 不重复计; >120s 未观测静默间隙不虚计双边;
///   - 风控/豁免停报 (risk_exempt=true) 单独累计 _risk_pause_units, 不污染 inv[报价质量不合格] 计数与双边分子;
///   - flushSection 只推进段基线快照, 永不清零全 session 累计分子 _total_bilateral_units, 也不打断当前双边状态;
///   - ratio = 全 session 累计双边秒 / session 总秒; cov = 段内双边增量秒 / 段内已过秒 (数学保证 <=1)。
class BilateralQuoteStats
{
public:
    BilateralQuoteStats()
        : _session_info(nullptr), _session_total_secs(0), _total_bilateral_units(0), _risk_pause_units(0),
          _section_bil_baseline(0), _section_risk_baseline(0),
          _section_start_units(static_cast<uint64_t>(-1)), _last_update_units(static_cast<uint64_t>(-1)),
          _is_bilateral(false), _is_risk_paused(false), _bilateral_switch_count(0),
          _total_spread_ticks(0.0), _spread_sample_count(0), _total_l0_spread_ticks(0.0), _l0_sample_count(0)
    {
    }

    void setConfig(const BilateralStatsConfig& cfg) { _cfg = cfg; }
    const BilateralStatsConfig& getConfig() const { return _cfg; }

    bool setSessionInfo(WTSSessionInfo* sessInfo, const char* code_for_log = "")
    {
        _session_info = sessInfo;
        _code = code_for_log ? code_for_log : "";
        if (!sessInfo) {
            WTSLogger::error("[BILATERAL_STATS] {} setSessionInfo: nullptr, statistics DISABLED for this code",
                             code_for_log ? code_for_log : "");
            return false;
        }

        const auto& sections = sessInfo->getTradingSections();
        uint64_t total_min = 0;
        for (const auto& sec : sections) {
            uint32_t start_min = (sec.first / 100) * 60 + (sec.first % 100);
            uint32_t end_min = (sec.second / 100) * 60 + (sec.second % 100);
            if (end_min >= start_min)
                total_min += (end_min - start_min);
            else
                total_min += (1440 - start_min + end_min);
        }
        _session_total_secs = total_min * 60;

        WTSLogger::info("[BILATERAL_STATS] {} sessinfo='{}' total_session={}min ({} sections)",
                        code_for_log ? code_for_log : "",
                        sessInfo->id() ? sessInfo->id() : "",
                        total_min,
                        sections.size());
        return true;
    }

    bool hasSessionInfo() const { return _session_info != nullptr; }

    void onSessionStart(uint32_t /*uTime_HHMM*/)
    {
        resetSessionAccumulators();
    }

    void onSessionEnd(uint32_t uTime_HHMM, uint32_t sec_in_min)
    {
        if (!_session_info)
            return;
        const uint64_t now_units = computeMinuteUnits(uTime_HHMM, sec_in_min);
        if (now_units == INVALID_UNITS)
            return;
        accrueUntil(now_units);
        _is_bilateral = false;
        _is_risk_paused = false;
    }

    /// 检查 snapshot 是否符合做市义务（有效深度 + 加权全宽 <= 上限 + 浮点 epsilon）
    bool checkBilateral(const ValidQuoteSnapshot& snapshot) const
    {
        if (!snapshot.has_valid_bid || !snapshot.has_valid_ask)
            return false;
        const double spread = snapshot.getSpreadTicks();
        return spread > 1e-9 && spread <= _cfg.bilateral_stats_max_spread_ticks + 1e-9;
    }

    void countInvalidReason(const ValidQuoteSnapshot& snapshot)
    {
        if (!snapshot.has_valid_bid && !snapshot.has_valid_ask)
            ++_inv_both_empty;
        else if (!snapshot.has_valid_bid)
            ++_inv_no_bid;
        else if (!snapshot.has_valid_ask)
            ++_inv_no_ask;
        else {
            const double spread = snapshot.getSpreadTicks();
            if (spread <= 1e-9)
                ++_inv_crossed;
            else if (spread > _cfg.bilateral_stats_max_spread_ticks + 1e-9)
                ++_inv_spread_wide;
        }
    }

    /// 更新统计状态
    /// @param risk_exempt true=本次观测处于风控/豁免停报窗口 (时长计入 riskp, 不计入报价质量 inv 损失与双边时长)
    void update(const ValidQuoteSnapshot& snapshot, uint32_t uTime_HHMM, uint32_t sec_in_min, bool risk_exempt = false)
    {
        if (!_session_info)
            return;
        const uint64_t now_units = computeMinuteUnits(uTime_HHMM, sec_in_min);
        if (now_units == INVALID_UNITS)
            return;

        accrueUntil(now_units); // 先按上一状态结算到本次观测时刻的经过秒

        if (_section_start_units == INVALID_UNITS) {
            _section_start_units = now_units;
            _section_bil_baseline = _total_bilateral_units;
            _section_risk_baseline = _risk_pause_units;
        }

        const bool was_bil = _is_bilateral;
        const bool new_bil = (!risk_exempt && checkBilateral(snapshot));
        _is_risk_paused = risk_exempt;
        _is_bilateral = new_bil;

        if (new_bil && !was_bil)
            ++_bilateral_switch_count;
        if (!risk_exempt && !new_bil)
            countInvalidReason(snapshot);

        if (new_bil) {
            const double spread_ticks = snapshot.getSpreadTicks();
            if (spread_ticks > 0) {
                _total_spread_ticks += spread_ticks;
                _spread_sample_count++;
            }
            const double l0_ticks = snapshot.getL0SpreadTicks();
            if (l0_ticks > 0) {
                _total_l0_spread_ticks += l0_ticks;
                _l0_sample_count++;
            }
        }
    }

    uint64_t getRiskPauseTimeSec() const { return _risk_pause_units; }

    BilateralStatsResult getResult() const
    {
        BilateralStatsResult result;
        result.total_bilateral_time_sec = _total_bilateral_units;
        result.total_session_time_sec = _session_total_secs;
        result.bilateral_ratio = (_session_total_secs > 0) ? (double)_total_bilateral_units / _session_total_secs : 0.0;
        result.avg_spread_ticks = (_spread_sample_count > 0) ? _total_spread_ticks / _spread_sample_count : 0.0;
        result.bilateral_sample_count = _spread_sample_count;
        result.bilateral_switch_count = _bilateral_switch_count;
        return result;
    }

    std::string formatString() const
    {
        auto r = getResult();
        char buf[512];
        snprintf(buf,
                 sizeof(buf),
                 "bilateral=%llus session=%llus ratio=%.2f%% avg_spread=%.2fticks switches=%u samples=%llu riskp=%llus | "
                 "inv[both=%llu bid=%llu ask=%llu cross=%llu wide=%llu]",
                 (unsigned long long)r.total_bilateral_time_sec,
                 (unsigned long long)r.total_session_time_sec,
                 r.bilateral_ratio * 100.0,
                 r.avg_spread_ticks,
                 r.bilateral_switch_count,
                 (unsigned long long)r.bilateral_sample_count,
                 (unsigned long long)_risk_pause_units,
                 (unsigned long long)_inv_both_empty,
                 (unsigned long long)_inv_no_bid,
                 (unsigned long long)_inv_no_ask,
                 (unsigned long long)_inv_crossed,
                 (unsigned long long)_inv_spread_wide);
        return std::string(buf);
    }

    std::string formatLiveString(uint32_t uTime_HHMM, uint32_t sec_in_min) const
    {
        if (!_session_info)
            return std::string();
        const uint64_t now_units = computeMinuteUnits(uTime_HHMM, sec_in_min);
        if (now_units == INVALID_UNITS)
            return std::string();

        uint64_t bil = _total_bilateral_units;
        uint64_t riskp = _risk_pause_units;
        if (_last_update_units != INVALID_UNITS && now_units > _last_update_units &&
            (now_units - _last_update_units) <= kMaxContinuousGapSec) {
            const uint64_t delta = now_units - _last_update_units;
            if (_is_bilateral)
                bil += delta;
            else if (_is_risk_paused)
                riskp += delta;
        }
        return formatWindowSnapshot("live", now_units, uTime_HHMM, sec_in_min, bil, riskp);
    }

    /// 段终点 flush：输出本段自包含窗口统计 (bil/ratio 仍报告全 session 累计值供重启续算), 随后仅推进段基线,
    /// 不清 _total_bilateral_units, 不打断 _is_bilateral 状态 (消除 flush 后分子归零重置 ratio 的问题)。
    std::string flushSection(uint32_t uTime_HHMM, uint32_t sec_in_min)
    {
        if (!_session_info)
            return std::string();
        const uint64_t now_units = computeMinuteUnits(uTime_HHMM, sec_in_min);
        if (now_units == INVALID_UNITS)
            return std::string();

        accrueUntil(now_units);
        if (_section_start_units == INVALID_UNITS) {
            _section_start_units = now_units;
            _section_bil_baseline = _total_bilateral_units;
            _section_risk_baseline = _risk_pause_units;
        }

        std::string line = formatWindowSnapshot("section", now_units, uTime_HHMM, sec_in_min,
                                                _total_bilateral_units, _risk_pause_units);

        // 只推进段窗口基线, 保留 session 累计与状态机连续性
        _section_start_units = now_units;
        _section_bil_baseline = _total_bilateral_units;
        _section_risk_baseline = _risk_pause_units;
        return line;
    }

    void seedFrom(uint64_t bil,
                  uint64_t ses,
                  double avg,
                  uint64_t smp,
                  uint32_t sw,
                  const uint64_t inv[5])
    {
        if (ses > 0)
            _session_total_secs = ses;

        _total_bilateral_units = bil;
        _risk_pause_units = 0;
        _section_bil_baseline = bil;
        _section_risk_baseline = 0;
        _is_bilateral = false;
        _is_risk_paused = false;
        _bilateral_switch_count = sw;
        _total_spread_ticks = avg * static_cast<double>(smp);
        _spread_sample_count = smp;
        _section_start_units = INVALID_UNITS;
        _last_update_units = INVALID_UNITS;
        _total_l0_spread_ticks = 0;
        _l0_sample_count = 0;
        _inv_both_empty = inv[0];
        _inv_no_bid = inv[1];
        _inv_no_ask = inv[2];
        _inv_crossed = inv[3];
        _inv_spread_wide = inv[4];
    }

private:
    static constexpr uint64_t INVALID_UNITS = (uint64_t)-1;
    static constexpr uint64_t kMaxContinuousGapSec = 120;

    void resetSessionAccumulators()
    {
        _total_bilateral_units = 0;
        _risk_pause_units = 0;
        _is_bilateral = false;
        _is_risk_paused = false;
        _last_update_units = INVALID_UNITS;
        _section_start_units = INVALID_UNITS;
        _section_bil_baseline = 0;
        _section_risk_baseline = 0;
        _bilateral_switch_count = 0;
        _total_spread_ticks = 0;
        _spread_sample_count = 0;
        _total_l0_spread_ticks = 0;
        _l0_sample_count = 0;
        _inv_both_empty = 0;
        _inv_no_bid = 0;
        _inv_no_ask = 0;
        _inv_crossed = 0;
        _inv_spread_wide = 0;
    }

    /// 按上一状态把 (_last_update_units, now_units] 的经过秒结算进对应累计桶; 推进锚点到 now_units
    void accrueUntil(uint64_t now_units)
    {
        if (_last_update_units != INVALID_UNITS && now_units > _last_update_units) {
            const uint64_t delta = now_units - _last_update_units;
            if (delta <= kMaxContinuousGapSec) {
                if (_is_bilateral)
                    _total_bilateral_units += delta;
                else if (_is_risk_paused)
                    _risk_pause_units += delta;
            }
        }
        _last_update_units = now_units;
    }

    std::string formatWindowSnapshot(const char* type,
                                     uint64_t now_units,
                                     uint32_t uTime_HHMM,
                                     uint32_t sec_in_min,
                                     uint64_t bil_total,
                                     uint64_t risk_total) const
    {
        const double avg = (_spread_sample_count > 0) ? _total_spread_ticks / _spread_sample_count : 0.0;
        const double ratio = (_session_total_secs > 0) ? (double)bil_total / _session_total_secs : 0.0;
        const uint64_t el = (_section_start_units != INVALID_UNITS && now_units >= _section_start_units)
                                ? (now_units - _section_start_units)
                                : 0;
        uint64_t bil_sec = (bil_total > _section_bil_baseline) ? (bil_total - _section_bil_baseline) : 0;
        if (bil_sec > el)
            bil_sec = el; // 数学上增量<=已过秒, 防御钳保证 cov<=1
        const double cov = (el > 0) ? (double)bil_sec / (double)el : 0.0;
        const double w0 = (_l0_sample_count > 0) ? _total_l0_spread_ticks / _l0_sample_count : 0.0;
        return makeSnapshotString(type, uTime_HHMM, sec_in_min, bil_total, _session_total_secs,
                                  ratio, el, cov, avg, w0, _spread_sample_count, _bilateral_switch_count, risk_total);
    }

    std::string makeSnapshotString(const char* type,
                                   uint32_t uTime_HHMM,
                                   uint32_t sec_in_min,
                                   uint64_t bil,
                                   uint64_t ses,
                                   double ratio,
                                   uint64_t el,
                                   double cov,
                                   double avg,
                                   double w0,
                                   uint64_t smp,
                                   uint32_t sw,
                                   uint64_t riskp) const
    {
        char buf[640];
        snprintf(buf,
                 sizeof(buf),
                 "ts=%04u:%02u type=%s code=%s bil=%llu ses=%llu ratio=%.6f el=%llu cov=%.6f avg=%.4f w0=%.4f smp=%llu sw=%u "
                 "inv=%llu,%llu,%llu,%llu,%llu riskp=%llu",
                 uTime_HHMM,
                 sec_in_min,
                 type,
                 _code.c_str(),
                 (unsigned long long)bil,
                 (unsigned long long)ses,
                 ratio,
                 (unsigned long long)el,
                 cov,
                 avg,
                 w0,
                 (unsigned long long)smp,
                 (unsigned long long)sw,
                 (unsigned long long)_inv_both_empty,
                 (unsigned long long)_inv_no_bid,
                 (unsigned long long)_inv_no_ask,
                 (unsigned long long)_inv_crossed,
                 (unsigned long long)_inv_spread_wide,
                 (unsigned long long)riskp);
        return std::string(buf);
    }

    uint64_t computeMinuteUnits(uint32_t uTime_HHMM, uint32_t sec_in_min) const
    {
        if (!_session_info)
            return INVALID_UNITS;
        uint32_t mins = _session_info->timeToMinutes(uTime_HHMM, false);
        if (mins == INVALID_UINT32)
            return INVALID_UNITS;
        return (uint64_t)mins * 60 + (sec_in_min < 60 ? sec_in_min : 59);
    }

    BilateralStatsConfig _cfg;
    WTSSessionInfo* _session_info;
    std::string _code;

    uint64_t _session_total_secs;
    uint64_t _total_bilateral_units;   ///< 全 session 累计双边秒 (flush 不清)
    uint64_t _risk_pause_units;        ///< 全 session 累计风控/豁免停报秒 (flush 不清)
    uint64_t _section_bil_baseline;    ///< 当前段起点处 _total_bilateral_units 基线
    uint64_t _section_risk_baseline;   ///< 当前段起点处 _risk_pause_units 基线
    uint64_t _section_start_units;     ///< 当前段窗口起点 (session 累计秒)
    uint64_t _last_update_units;       ///< 上次时间累计结算锚点 (session 累计秒)
    bool _is_bilateral = false;
    bool _is_risk_paused = false;
    uint32_t _bilateral_switch_count;

    double _total_spread_ticks;
    uint64_t _spread_sample_count;
    double _total_l0_spread_ticks;
    uint64_t _l0_sample_count;

    uint64_t _inv_both_empty = 0;
    uint64_t _inv_no_bid = 0;
    uint64_t _inv_no_ask = 0;
    uint64_t _inv_crossed = 0;
    uint64_t _inv_spread_wide = 0;
};

} // namespace futu
