// FutuTime.h
// 时间转换与统一时钟源工具 (策略层单一来源)。
//
// 2026-12-23 审计整改 (CORE-11a / P-2 / P-7):
//   1) 修复 replayMsFromTick 把 YYYYMMDD 直接当「1970 起天数」乘 86400000 的错误:
//      先用纯整数公历算法 (Howard Hinnant days_from_civil, 无 mktime/无时区依赖)
//      转为真实公历天数 (days since 1970-01-01), 再 *86400000 + 线性当日毫秒,
//      跨月 (11-30→12-01 仅差 86400000ms) / 跨年 (12-31→01-01 仅差 86400000ms)
//      严格连续线性, 回测可复现。
//   2) 新增 linearMsOfDay(actiontime): 压缩 HHMMSSmmm -> 线性当日毫秒
//      (11:29:59.900 -> 11:30:00.100 差 200ms, 不再出现 40200ms 假跳变)。
//   3) 新增 steadyNowMs()/steadyNowNs() (CLOCK_MONOTONIC 单调时钟, 不受 NTP 回拨影响)
//      与 wallNowMs()/wallHhmmNow() (localtime_r, 即使 TZ 未设也不触发 /etc/localtime stat)。
#pragma once

#include <chrono>
#include <cstdint>
#include <ctime>

#include "../../Includes/WTSDataDef.hpp" // wtp::WTSTickData

namespace futu
{

/// 公历 (year, month, day) → 1970-01-01 起天数 (纯整数, 无 mktime/时区副作用)
constexpr int64_t civilDaysFromYmd(int y, unsigned m, unsigned d) noexcept
{
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(doe) - 719468;
}

/// actiondate (YYYYMMDD) → 公历天数 (异常日期兜底回退按日序号防溢出, 正常柜台日期恒合法)
constexpr int64_t civilDaysFromActionDate(uint32_t actiondate) noexcept
{
    const int y = static_cast<int>(actiondate / 10000u);
    const unsigned m = (actiondate / 100u) % 100u;
    const unsigned d = actiondate % 100u;
    if (y < 1970 || m < 1 || m > 12 || d < 1 || d > 31)
        return static_cast<int64_t>(actiondate) % 10000; // 防御异常值 (正常路径不会走到)
    return civilDaysFromYmd(y, m, d);
}

/// HHMMSSmmm 压缩十进制时间 → 当日线性毫秒 (0 ~ 86,399,999)
constexpr uint64_t linearMsOfDay(uint32_t actiontime) noexcept
{
    const uint64_t hh = actiontime / 10000000u;
    const uint64_t mm = (actiontime / 100000u) % 100u;
    const uint64_t ss = (actiontime / 1000u) % 100u;
    const uint64_t ms = actiontime % 1000u;
    return hh * 3600000ULL + mm * 60000ULL + ss * 1000ULL + ms;
}

/// HHMMSSmmm 压缩十进制时间 → HHMM (用于交易时段/休市边界判定)
constexpr uint32_t hhmmFromActionTime(uint32_t actiontime) noexcept
{
    return actiontime / 100000u;
}

/// HHMMSSmmm 压缩十进制时间 → 秒 (0..59)
constexpr uint32_t secFromActionTime(uint32_t actiontime) noexcept
{
    return (actiontime / 1000u) % 100u;
}

/// tick actiondate(YYYYMMDD)/actiontime(HHMMSSmmm) → 公历连续伪 epoch 毫秒
inline uint64_t replayMsFromTick(const wtp::WTSTickData* tick)
{
    if (!tick)
        return 0;
    return static_cast<uint64_t>(civilDaysFromActionDate(tick->actiondate())) * 86400000ULL +
           linearMsOfDay(tick->actiontime());
}

/// CLOCK_MONOTONIC 单调毫秒 (所有超时/退避/冷却比较首选, 不受 NTP 步进回拨影响)
inline uint64_t steadyNowMs() noexcept
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

/// CLOCK_MONOTONIC 单调纳秒
inline uint64_t steadyNowNs() noexcept
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

/// CLOCK_REALTIME Unix epoch 毫秒 (无 thread_local static timespec 的 __tls_get_addr 开销)
inline uint64_t wallNowMs() noexcept
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

/// 当前墙钟 HHMM (localtime_r 线程安全; TZ 未设也不 stat /etc/localtime)
inline uint32_t wallHhmmNow() noexcept
{
    const std::time_t sec = static_cast<std::time_t>(std::time(nullptr));
    std::tm tmv{};
    if (localtime_r(&sec, &tmv) == nullptr)
        return 0;
    return static_cast<uint32_t>(tmv.tm_hour * 100 + tmv.tm_min);
}

/// 当前墙钟 (HHMM, 秒内毫秒 ssmmm = sec*1000+msec, 0..59999)。
/// 注意: 若喂给期望 0..59 秒的接口(如 SessionPhaseManager::inSectionBreak 第三参), 调用方须先 ssmmm/1000。
inline void wallHhmmSecNow(uint32_t& hhmm, uint32_t& secMsOfMinute) noexcept
{
    const auto now = std::chrono::system_clock::now();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    const std::time_t sec = static_cast<std::time_t>(ms / 1000);
    std::tm tmv{};
    if (localtime_r(&sec, &tmv) == nullptr) {
        hhmm = 0;
        secMsOfMinute = 0;
        return;
    }
    hhmm = static_cast<uint32_t>(tmv.tm_hour * 100 + tmv.tm_min);
    secMsOfMinute = static_cast<uint32_t>(tmv.tm_sec * 1000 + static_cast<int>(ms % 1000));
}

} // namespace futu
