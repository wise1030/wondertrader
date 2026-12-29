/*!
 * \file QuoteMode.h
 * \brief Quoter 三主模式枚举与做市义务价格内钳纯函数 (A/B1 共用, 纯只读零副作用)
 *
 * 模式语义:
 *   - A  : 交易所原生 quote 接口 (stra_quote) 做市义务模式 — 整对报撤, 双腿正整数等量手数, 内钳报价;
 *   - B1 : 普通买卖单做市义务模式 — 单层义务双边对, 非豁免时段满手数挂出;
 *   - B2 : 自由高频做市模式 — 多层自由报价, 不强制双边同挂, 允许库存衰减/单边阻断。
 *
 * v2.0 拍板契约 (2026-12-27):
 *   - Teenie (price_protection/protect_ticks) 严格执行: bid <= best_bid + pt_eff*t, ask >= best_ask - pt_eff*t;
 *     pt_eff 为 [pt_base, pt_cap] (pt_cap 含 pt_base 防倒挂) 内能同时满足 retreat 与 W_max 的最小整数 pt;
 *   - Retreat 属必须执行的业务逻辑硬检验 (非上游 l0 软参考): 买锚有效时 bid <= bid_retreat_price, 卖锚有效时 ask >= ask_retreat_price,
 *     与 teenie 取硬交集且绝不因 pt_eff 放宽而放松; 内钳绝不把被 retreat 压下的买价抬回 retreat 上限之上;
 *   - A/B1 W_max (max_spread_ticks / obligationMaxSpreadTicks) 为成对全宽硬风控线 (1 <= 全宽 <= W_max);
 *     retreat 交集在 pt_cap 内仍装不进 W_max -> valid=false (触发暂停双边报单, 下一 tick 重算检验);
 *   - 可行域内选点采用「中心保持精确 O(1) 投影」: 字典序最小化报价中心偏差 (cerr) 再最小化目标宽度偏差 (werr),
 *     消除旧「先 b 后挤 a」顺序挤压造成的系统性中心偏置; W_target 仅软参考不作硬压上限。
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>
#include <string>

namespace futu
{

enum class QuoteMode : uint8_t
{
    A = 0,
    B1 = 1,
    B2 = 2
};

inline const char* quoteModeName(QuoteMode m)
{
    switch (m) {
    case QuoteMode::A: return "A";
    case QuoteMode::B1: return "B1";
    case QuoteMode::B2: return "B2";
    }
    return "B1";
}

/// 解析 quoteMode 配置字符串 (去首尾空白后只接受精确 "A"/"B1"/"B2"; 非法返回 false, 调用方拒绝加载)
inline bool parseQuoteModeString(const std::string& raw, QuoteMode& out)
{
    const size_t b = raw.find_first_not_of(" \t\r\n");
    if (b == std::string::npos)
        return false;
    const size_t e = raw.find_last_not_of(" \t\r\n");
    const std::string s = raw.substr(b, e - b + 1);
    if (s == "A") { out = QuoteMode::A; return true; }
    if (s == "B1") { out = QuoteMode::B1; return true; }
    if (s == "B2") { out = QuoteMode::B2; return true; }
    return false;
}

/// 双边全宽(tick)是否满足义务考核 (严格正价差, <= 上限 + 浮点 epsilon)
inline bool obligationSpreadWithinLimit(double spread_ticks, double max_spread_ticks)
{
    if (!std::isfinite(spread_ticks) || !std::isfinite(max_spread_ticks))
        return false;
    return spread_ticks > 1e-9 && spread_ticks <= max_spread_ticks + 1e-9;
}

struct ObligationBandInput
{
    double mid = 0.0;
    double tick_size = 1.0;
    double best_bid = 0.0;          ///< 市场买一价 (>0 有效)
    double best_ask = 0.0;          ///< 市场卖一价 (>0 有效)
    double upper_limit = 0.0;       ///< 0 = 不设涨停上界
    double lower_limit = 0.0;       ///< 0 = 不设跌停下界
    double raw_bid = 0.0;           ///< 上游理想买价 (GLFT 含库存 skew / QuotePolicyChain 后)
    double raw_ask = 0.0;           ///< 上游理想卖价
    double max_spread_ticks = 10.0; ///< W_max: 做市义务最大宽度硬风控线 (跳)
    double protect_ticks = 1.0;     ///< pt_base: 名义 teenie 最大改善跳数 (>=0 启用; <0 或 price_protection=false 停用)
    bool price_protection = true;
    // v2.0 retreat 硬业务检验边界 (false=不检验; 价格须为正, 内钳用 floor/ceil 整数 tick 对齐后取交集)
    bool bid_retreat_active = false;
    double bid_retreat_price = 0.0;  ///< 买腿硬上限: bid <= bid_retreat_price
    bool ask_retreat_active = false;
    double ask_retreat_price = 0.0;  ///< 卖腿硬下限: ask >= ask_retreat_price
};

struct ObligationBandResult
{
    bool valid = false;
    double bid = 0.0;
    double ask = 0.0;
    long long used_pt_ticks = -1;   ///< 实际严格执行的 teenie pt_eff (-1 = teenie 未启用)
    bool pt_relaxed = false;        ///< 是否因 W_max 冲突在 [pt_base, pt_max] 内上调了 pt
};

/// 做市义务价格内钳纯函数 (整数 tick 闭式区间精确解, 零浮点累加误差)。
/// 保证 valid=true 时:
///   - 严格 b < a, 1 <= (ask-bid)/tick <= max_spread_ticks;
///   - 硬防穿: bid <= best_ask - tick, ask >= best_bid + tick; 涨跌停边界内;
///   - Teenie 严格执行: 启用时 bid <= best_bid + used_pt_ticks*tick 且 ask >= best_ask - used_pt_ticks*tick;
///   - pt_base <= used_pt_ticks <= pt_cap, 且 used_pt_ticks 为能构造 <=W_max 报价的最小整数 pt。
/// valid=false 仅当: 输入异常 / 盘口缺失或交叉锁死 / 在 pt_max 限制下叠加 retreat 硬边界后宽度风控无法满足 W_max。
inline ObligationBandResult computeObligationBand(const ObligationBandInput& in)
{
    ObligationBandResult out;
    if (!std::isfinite(in.tick_size) || in.tick_size <= 0.0 ||
        !std::isfinite(in.mid) || in.mid <= 0.0 ||
        !std::isfinite(in.raw_bid) || !std::isfinite(in.raw_ask))
        return out;

    const double t = in.tick_size;
    auto floorTick = [&](double p) -> long long {
        return static_cast<long long>(std::floor(p / t + 1e-9));
    };
    auto ceilTick = [&](double p) -> long long {
        return static_cast<long long>(std::ceil(p / t - 1e-9));
    };
    const long long BIG = (std::numeric_limits<long long>::max)() / 4;
    const long long NEGBIG = -BIG;

    const long long w_max = static_cast<long long>(std::llround(in.max_spread_ticks));
    if (w_max < 1)
        return out; // W_max 非法

    // 义务模式要求双边正常盘口 (缺一档盘口价时不发新义务报价, 防盲挂)
    if (!(in.best_bid > 0.0 && std::isfinite(in.best_bid) &&
          in.best_ask > 0.0 && std::isfinite(in.best_ask)))
        return out;

    const long long lo_lim = (in.lower_limit > 0.0 && std::isfinite(in.lower_limit)) ? std::max(1LL, ceilTick(in.lower_limit)) : 1LL;
    const long long hi_lim = (in.upper_limit > 0.0 && std::isfinite(in.upper_limit)) ? floorTick(in.upper_limit) : BIG;
    const long long Bb_t = floorTick(in.best_bid);
    const long long Ba_t = ceilTick(in.best_ask);
    if (Bb_t <= 0 || Ba_t <= Bb_t)
        return out; // 盘口交叉/锁死

    const long long B_lo = lo_lim;
    const long long B_hi_hard = std::min(hi_lim, Ba_t - 1);   // 硬防穿: bid <= best_ask - t
    const long long A_lo_hard = std::max(lo_lim, Bb_t + 1);   // 硬防穿: ask >= best_bid + t
    const long long A_hi_hard = hi_lim;
    if (B_lo > B_hi_hard || A_lo_hard > A_hi_hard)
        return out; // 涨跌停/硬防穿区间无空间

    // Teenie 开关与名义 pt_base: protect_ticks < 0 兼容线上静态基线哨兵 -> 停用近端上限保护
    bool teenie_enabled = false;
    long long pt_base = 0;
    if (in.price_protection && std::isfinite(in.protect_ticks) && in.protect_ticks >= 0.0) {
        teenie_enabled = true;
        pt_base = static_cast<long long>(std::llround(in.protect_ticks));
        if (pt_base < 0) pt_base = 0;
    }
    const long long pt_cap_raw = std::max(2LL, w_max / 4); // max(2, floor(W_max/4))
    long long pt_cap = pt_cap_raw;
    if (teenie_enabled && pt_cap < pt_base)
        pt_cap = pt_base; // 防 pt_base > pt_max 配置倒挂

    auto clampLL = [](long long v, long long lo, long long hi) -> long long {
        return std::min(hi, std::max(lo, v));
    };
    auto absLL = [](long long v) -> long long { return v < 0 ? -v : v; };
    // 防御天文数值输入 long long 转换溢出 (正常价格远小于 1e15 ticks)
    const long long rb_t = clampLL(static_cast<long long>(std::floor(in.raw_bid / t + 1e-9)), -1000000000000000LL, 1000000000000000LL);
    const long long ra_t = clampLL(static_cast<long long>(std::ceil(in.raw_ask / t - 1e-9)), -1000000000000000LL, 1000000000000000LL);

    // 给定 pt (pt<0 表示关闭 teenie 上限) 闭式求解满足 teenie + retreat 硬边界 + W_max 的一对报价
    auto solveAtPt = [&](long long pt, long long& outB, long long& outA) -> bool {
        long long b_cap = (pt >= 0) ? std::min(B_hi_hard, Bb_t + pt) : B_hi_hard;
        long long a_floor = (pt >= 0) ? std::max(A_lo_hard, Ba_t - pt) : A_lo_hard;
        // Retreat 硬业务检验 (与 teenie 取交集, pt 增大绝不放宽 retreat 边界)
        if (in.bid_retreat_active && in.bid_retreat_price > 0.0 && std::isfinite(in.bid_retreat_price))
            b_cap = std::min(b_cap, floorTick(in.bid_retreat_price));
        if (in.ask_retreat_active && in.ask_retreat_price > 0.0 && std::isfinite(in.ask_retreat_price))
            a_floor = std::max(a_floor, ceilTick(in.ask_retreat_price));

        // b ∈ [B_lo, b_cap], a ∈ [a_floor, A_hi_hard], b+1 <= a <= b+w_max
        const long long b_min_feas = std::max(B_lo, a_floor - w_max);
        const long long b_max_feas = std::min(b_cap, A_hi_hard - 1);
        if (b_min_feas > b_max_feas)
            return false; // 该 pt 下叠加 retreat/teenie 后无法满足 W_max

        // 中心保持精确 O(1) 投影:
        // 对固定整数 b, a*(b)=clamp(S_target-b, L(b), U(b)) 是使 |b+a-S_target| 最小的唯一整数 a。
        // 区间 [b+L(b), b+U(b)] 两端随 b 单调不减 -> cerr(b)=dist(S_target, [b+L, b+U]) 呈 V 形,
        // 全局最优 b 必在以下分段交点/折点/端点及宽度最优补偿点的整数邻域内。
        const long long S_target = rb_t + ra_t;
        const long long w_des = std::min(w_max, std::max(1LL, ra_t - rb_t));
        const double xs[9] = {
            static_cast<double>(b_min_feas),
            static_cast<double>(b_max_feas),
            static_cast<double>(S_target - a_floor),
            (static_cast<double>(S_target) - 1.0) * 0.5,
            static_cast<double>(S_target - w_max),
            static_cast<double>(S_target - A_hi_hard),
            static_cast<double>(a_floor - 1),
            static_cast<double>(A_hi_hard - w_max),
            (static_cast<double>(S_target) - static_cast<double>(w_des)) * 0.5
        };

        std::vector<long long> bc;
        bc.reserve(36);
        for (double x : xs) {
            const long long f = static_cast<long long>(std::floor(x));
            for (long long d = -1; d <= 2; ++d)
                bc.push_back(clampLL(f + d, b_min_feas, b_max_feas));
        }
        std::sort(bc.begin(), bc.end());
        bc.erase(std::unique(bc.begin(), bc.end()), bc.end());

        bool found = false;
        long long best_b = b_min_feas, best_a = a_floor, best_cerr = 0, best_werr = 0;
        for (long long cb : bc) {
            const long long L = std::max(a_floor, cb + 1);
            const long long U = std::min(A_hi_hard, cb + w_max);
            if (L > U)
                continue; // 理论上 b∈[b_min_feas,b_max_feas] 恒有 L<=U
            const long long ca = clampLL(S_target - cb, L, U);
            const long long cerr = absLL((cb + ca) - S_target);
            const long long werr = absLL((ca - cb) - w_des);
            if (!found || cerr < best_cerr ||
                (cerr == best_cerr && (werr < best_werr || (werr == best_werr && cb < best_b)))) {
                found = true;
                best_b = cb;
                best_a = ca;
                best_cerr = cerr;
                best_werr = werr;
            }
        }
        if (!found)
            return false;

        outB = best_b;
        outA = best_a;
        return true;
    };

    if (!teenie_enabled) {
        long long b = 0, a = 0;
        if (!solveAtPt(-1, b, a))
            return out;
        out.valid = true;
        out.bid = static_cast<double>(b) * t;
        out.ask = static_cast<double>(a) * t;
        out.used_pt_ticks = -1;
        out.pt_relaxed = false;
        return out;
    }

    // 从 pt_base 向上枚举最小可行 pt_eff: 首个能装下 W_max 的 pt 即最小必要放宽
    for (long long pt = pt_base; pt <= pt_cap; ++pt) {
        long long b = 0, a = 0;
        if (solveAtPt(pt, b, a)) {
            out.valid = true;
            out.bid = static_cast<double>(b) * t;
            out.ask = static_cast<double>(a) * t;
            out.used_pt_ticks = pt;
            out.pt_relaxed = (pt > pt_base);
            return out;
        }
        if (pt == pt_cap)
            break; // 防有符号溢出
    }
    return out; // 宽度风控: pt_max 内无法满足 W_max
}


/// B2 单腿自由报价边界求解 (与 A/B1 同一 teenie pt_base 与 retreat 硬边界公式; 不设 W_max 成对约束)。
/// 返回该腿满足 teenie + retreat + 硬防穿 + 涨跌停的合法整数 tick 区间 [lo_tick, hi_tick] 是否非空;
/// 非空时 out_price 给出将上游 raw 夹紧进区间后的价格 (is_bid=true 用 raw_bid, false 用 raw_ask)。
inline bool solveSingleLegBounds(const ObligationBandInput& in, bool is_bid,
                                 long long& lo_tick, long long& hi_tick, double& out_price)
{
    if (!std::isfinite(in.tick_size) || in.tick_size <= 0.0 ||
        !std::isfinite(in.raw_bid) || !std::isfinite(in.raw_ask))
        return false;
    const double t = in.tick_size;
    auto floorTick = [&](double p) -> long long {
        return static_cast<long long>(std::floor(p / t + 1e-9));
    };
    auto ceilTick = [&](double p) -> long long {
        return static_cast<long long>(std::ceil(p / t - 1e-9));
    };
    const long long BIG = (std::numeric_limits<long long>::max)() / 4;
    const long long lo_lim = (in.lower_limit > 0.0 && std::isfinite(in.lower_limit)) ? std::max(1LL, ceilTick(in.lower_limit)) : 1LL;
    const long long hi_lim = (in.upper_limit > 0.0 && std::isfinite(in.upper_limit)) ? floorTick(in.upper_limit) : BIG;
    const long long Bb_t = floorTick(in.best_bid);
    const long long Ba_t = ceilTick(in.best_ask);
    if (!(in.best_bid > 0.0 && in.best_ask > 0.0 && std::isfinite(in.best_bid) && std::isfinite(in.best_ask)) ||
        Bb_t <= 0 || Ba_t <= Bb_t)
        return false;

    // B2 单腿无 W_max 装宽需求 -> teenie 直接执行名义 pt_base (不需要也不允许放宽 pt)
    long long pt = -1;
    if (in.price_protection && std::isfinite(in.protect_ticks) && in.protect_ticks >= 0.0)
        pt = std::max(0LL, static_cast<long long>(std::llround(in.protect_ticks)));

    if (is_bid) {
        const long long B_hi_hard = std::min(hi_lim, Ba_t - 1);
        long long hi = (pt >= 0) ? std::min(B_hi_hard, Bb_t + pt) : B_hi_hard;
        if (in.bid_retreat_active && in.bid_retreat_price > 0.0 && std::isfinite(in.bid_retreat_price))
            hi = std::min(hi, floorTick(in.bid_retreat_price));
        const long long lo = lo_lim;
        if (lo > hi)
            return false;
        lo_tick = lo;
        hi_tick = hi;
        const long long rb = std::min(hi, std::max(lo, static_cast<long long>(std::floor(in.raw_bid / t + 1e-9))));
        out_price = static_cast<double>(rb) * t;
        return out_price > 0.0;
    } else {
        const long long A_lo_hard = std::max(lo_lim, Bb_t + 1);
        long long lo = (pt >= 0) ? std::max(A_lo_hard, Ba_t - pt) : A_lo_hard;
        if (in.ask_retreat_active && in.ask_retreat_price > 0.0 && std::isfinite(in.ask_retreat_price))
            lo = std::max(lo, ceilTick(in.ask_retreat_price));
        const long long hi = hi_lim;
        if (lo > hi)
            return false;
        lo_tick = lo;
        hi_tick = hi;
        const long long ra = std::min(hi, std::max(lo, static_cast<long long>(std::ceil(in.raw_ask / t - 1e-9))));
        out_price = static_cast<double>(ra) * t;
        return out_price > 0.0;
    }
}

} // namespace futu
