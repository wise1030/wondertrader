/*
 * test_theta_grid.cpp
 *
 * ThetaGridStrategy（方案 B 立项 §20）信号级回放验证（合成确定性数据版，去除环境假绿）：
 *   测试内确定性合成 4 个交易日 500ms 网格 CSV（写入带 PID 的临时目录，测试结束清理）
 *   → loadCsv 读回 → 直接驱动真实策略插件 + 真实 CrossLegContext
 *   → 信号事件 + 简化成交模拟（入场 FAK 限价封顶 / 出场价差结算）
 *
 * 定位：策略逻辑验证（非精确撮合）。费率默认 0（待 P0 费率闸门确认后填真实值）。
 * 时钟：CSV ts_ms = epoch ms（本地 13:50–14:56 时段，由 localtime_r 与 mktime 互逆，不依赖机器时区）；
 * update 用 actiontime（HHMMSSmmm 本地），generateSignal 用 µs。
 */
#include "../WtFutuCore/arb/strategies/ThetaGridStrategy.h"
#include "../WtFutuCore/arb/SpreadArbitrageTypes.h"
#include "../WtFutuCore/arb/CrossLegContext.h"
#include <gtest/gtest.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

using namespace futu;

namespace
{
struct GridRow
{
    int day;
    uint64_t ts_ms; // epoch ms
    double l1_px, l1_bid, l1_ask;
    double l2_px, l2_bid, l2_ask;
};

uint64_t toActionMs(uint64_t ts_ms)
{
    time_t sec = static_cast<time_t>(ts_ms / 1000);
    struct tm tmv;
    localtime_r(&sec, &tmv);
    return ((tmv.tm_hour * 10000ULL) + (tmv.tm_min * 100ULL) + tmv.tm_sec) * 1000ULL +
           (ts_ms % 1000);
}

std::vector<GridRow> loadCsv(const std::string& path)
{
    std::vector<GridRow> rows;
    std::ifstream f(path);
    if (!f)
        return rows;
    std::string line;
    std::getline(f, line); // header
    while (std::getline(f, line)) {
        GridRow r;
        std::stringstream ss(line);
        std::string cell;
        std::vector<double> v;
        std::getline(ss, cell, ','); r.day = atoi(cell.c_str());
        std::getline(ss, cell, ','); r.ts_ms = strtoull(cell.c_str(), nullptr, 10);
        while (std::getline(ss, cell, ',')) v.push_back(atof(cell.c_str()));
        if (v.size() < 6)
            continue;
        r.l1_px = v[0]; r.l1_bid = v[1]; r.l1_ask = v[2];
        r.l2_px = v[3]; r.l2_bid = v[4]; r.l2_ask = v[5];
        rows.push_back(r);
    }
    return rows;
}

long testPid()
{
#ifdef _WIN32
    return static_cast<long>(_getpid());
#else
    return static_cast<long>(::getpid());
#endif
}

// 生成确定性合成 500ms 网格 CSV 到临时 PID 目录 (覆盖正/负 theta 触带、滤波通过、带沿退出与 14:55 强退时段)。
// 设计原理 (对齐 ThetaGridStrategy.cpp:326-489 与 CrossLegContext.h:125-150):
//   - 每个 40 步 (20s) 周期:
//     * 0..7 步冲量 (4s): 正周期 l1 每步 +1.0, l2 在 0..3 步每步 -0.3 / 4..7 步不动 → spread 上升 ~9.2 使 theta 突破 +lambda;
//       负周期镜像 (l1 每步 -1.0, l2 0..3 步 +0.3) → theta 跌破 -lambda。
//       滤波窗口核对: CrossLegContext 在步骤 k 窗口 4000ms 内 m1 与 m2 异号 (m1*m2<0 → co_move=0, 非信息型也非 stale);
//       窗口 1000ms 覆盖步骤 k-2..k, 到 k=5/6 时 l2 近 1s 变化为 0 → abs2≈0 → lag_ratio<=0.5 通过 LL_WAIT 门。
//     * 8..15 步回归 (4s): l1 反向 -1.0/+1.0 每步, l2 反向 +0.15/-0.15 每步 → 两腿各自精确回到周期起点,
//       spread 平滑回到基线 500 → 持仓中 (has_pos 分支不查滤波) 触发 EXIT_BAND (非止损方向)。
//     * 16..39 步安静 (12s): 双腿不动, theta→0, side=0 使 _band_side 清零, 下一周期干净入场。
//   - 每日 13:50–14:40 跑交替正/负周期, 14:40–14:56 安静尾段: 保证 14:50 后无新开仓, 14:55 强退清理残余持仓。
std::string makeSyntheticGridCsv(const std::string& tag)
{
    const std::string dir = (std::filesystem::temp_directory_path() /
                             ("wt_ut_theta_grid_" + std::to_string(testPid()) + "_" + tag)).string();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    if (!std::filesystem::create_directories(dir, ec) && !std::filesystem::exists(dir))
        throw std::runtime_error("cannot create temp dir for synthetic theta grid: " + dir);

    const std::string csv_path = dir + "/ec_grid_500ms.csv";
    std::ofstream out(csv_path);
    if (!out)
        throw std::runtime_error("cannot write synthetic theta grid csv: " + csv_path);
    out << "day,ts_ms,l1_px,l1_bid,l1_ask,l2_px,l2_bid,l2_ask\n";

    double l1 = 1500.0, l2 = 1000.0; // 基线价差 500
    int global_row = 0;
    for (int d = 0; d < 4; ++d) {
        struct tm tmv{};
        tmv.tm_year = 2026 - 1900;
        tmv.tm_mon = 11; // 2026-12-14 (周一) 起 4 个连续交易日
        tmv.tm_mday = 14 + d;
        tmv.tm_hour = 13;
        tmv.tm_min = 50;
        tmv.tm_sec = 0;
        tmv.tm_isdst = -1;
        const time_t day_start = std::mktime(&tmv); // 本地 13:50:00 → localtime_r 还原同墙钟
        const uint64_t base_ms = static_cast<uint64_t>(day_start) * 1000ULL;
        const int day_num = 20261214 + d;

        const int total_steps = 7920; // 13:50:00 至 14:56:00 共 66 分钟 (66*60/0.5 = 7920 步)
        const int active_steps = 6000; // 前 50 分钟 (13:50–14:40) 跑周期, 之后 16 分钟安静到 14:56
        for (int s = 0; s < total_steps; ++s) {
            double dl1 = 0.0, dl2 = 0.0;
            if (s < active_steps) {
                const int phase = s % 40;
                const bool pos_cycle = ((s / 40) % 2) == 0;
                if (pos_cycle) {
                    if (phase < 8) {
                        dl1 = 1.0;
                        dl2 = (phase < 4) ? -0.3 : 0.0;
                    } else if (phase < 16) {
                        dl1 = -1.0;
                        dl2 = 0.15;
                    }
                } else {
                    if (phase < 8) {
                        dl1 = -1.0;
                        dl2 = (phase < 4) ? 0.3 : 0.0;
                    } else if (phase < 16) {
                        dl1 = 1.0;
                        dl2 = -0.15;
                    }
                }
            }
            l1 += dl1;
            l2 += dl2;
            const uint64_t ts_ms = base_ms + static_cast<uint64_t>(s) * 500ULL;
            char line[256];
            std::snprintf(line, sizeof(line), "%d,%llu,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f\n",
                          day_num, static_cast<unsigned long long>(ts_ms),
                          l1, l1 - 0.5, l1 + 0.5, l2, l2 - 0.5, l2 + 0.5);
            out << line;
            ++global_row;
        }
    }
    out.close();
    if (!out.good())
        throw std::runtime_error("failed writing synthetic theta grid rows");
    return csv_path;
}

struct PathCleanup
{
    std::vector<std::string> paths;
    ~PathCleanup()
    {
        for (const auto& p : paths) {
            std::error_code ec;
            std::filesystem::remove_all(p, ec);
        }
    }
};
} // namespace

TEST(test_theta_grid, replay_ec_4d)
{
    const std::string pid_s = std::to_string(testPid());
    const std::string pair_id = "ut_tg_live_" + pid_s;
    const std::string lambda_csv = "./generated/outputs/theta_grid_" + pair_id + "_lambda.csv";
    const std::string csv_path = makeSyntheticGridCsv("replay");

    auto rows = loadCsv(csv_path);
    // 生成失败/格式错误直接失败, 绝不跳过假 PASS
    ASSERT_GT(rows.size(), 20000u) << "synthetic grid csv rows missing: " << csv_path;

    {
        ThetaGridStrategy strat;
        SpreadPairConfig cfg;
        cfg.pair_id = pair_id;
        cfg.leg1_code = "INE.ec2611";
        cfg.leg2_code = "INE.ec2612";
        cfg.grid.shadow = false; // 回放需要真实信号（执行链由本测试模拟）
        cfg.grid.ema_period = 50;
        cfg.grid.grid_lot = 1.0;
        cfg.grid.entry_max_slippage = 3.0; // 合成单步腿变动 <=1.3, slip 3.0 模拟流动盘口正常 FAK 成交
        cfg.grid.lag_ratio_max = 0.5;      // 保持生产默认 0.5 (不放宽阈值骗信号)
        strat.configure(cfg);

        CrossLegContext ctx_xleg;
        ctx_xleg.setLegs("INE.ec2611", "INE.ec2612");

        int pos = 0;
        double entry_spread = 0, entry_cost_basis = 0;
        int entry_day = 0;

        int entries = 0, abandoned = 0, exits = 0, stops = 0;
        double pnl_sum = 0, pnl_max_dd = 0, pnl_peak = 0;
        int win = 0, loss = 0;

        auto closeAt = [&](double leg1_exit, double leg2_exit, const char* why, uint64_t ts_ms) {
            double exit_spread = leg1_exit - leg2_exit;
            double close_pnl = (pos > 0 ? 1 : -1) * (exit_spread - entry_cost_basis);
            pnl_sum += close_pnl;
            pnl_peak = std::max(pnl_peak, pnl_sum);
            pnl_max_dd = std::max(pnl_max_dd, pnl_peak - pnl_sum);
            if (close_pnl > 0) win++; else loss++;
            if (strcmp(why, "STOP") == 0) stops++; else exits++;
            pos = 0;
            (void)entry_spread;
            (void)ts_ms;
        };

        int prev_day = 0;
        for (size_t i = 0; i < rows.size(); i++) {
            const auto& r = rows[i];
            if (r.day != prev_day) { prev_day = r.day; entry_day = r.day; }

            SpreadState st;
            st.pair_id = pair_id;
            st.leg1_code = "INE.ec2611";
            st.leg2_code = "INE.ec2612";
            st.leg1_price = r.l1_px;
            st.leg2_price = r.l2_px;
            st.current_spread = r.l1_px - r.l2_px;
            st.is_active = true;
            st.leg1_bid = r.l1_bid; st.leg1_ask = r.l1_ask;
            st.leg2_bid = r.l2_bid; st.leg2_ask = r.l2_ask;
            st.spread_position = pos;
            st.entry_spread = entry_spread;
            st.last_update = toActionMs(r.ts_ms);

            strat.update(st, st.last_update);

            auto midOf = [](double b, double a, double px) { return (b > 0 && a > 0) ? (b + a) / 2.0 : px; };
            ctx_xleg.onLegActionTime("INE.ec2611", midOf(r.l1_bid, r.l1_ask, r.l1_px), st.last_update);
            ctx_xleg.onLegActionTime("INE.ec2612", midOf(r.l2_bid, r.l2_ask, r.l2_px), st.last_update);
            {
                const auto& xo = ctx_xleg.output();
                st.cross_lag_ratio = xo.lag_ratio;
                st.cross_co_move = xo.co_move;
                st.cross_lead_dir = xo.lead_dir;
            }

            {
                time_t sec = (time_t)(r.ts_ms / 1000);
                struct tm tmv;
                localtime_r(&sec, &tmv);
                st.wall_hms = (uint32_t)(tmv.tm_hour * 10000 + tmv.tm_min * 100 + tmv.tm_sec);
                st.wall_date = (uint32_t)(tmv.tm_year + 1900) * 10000 + (uint32_t)(tmv.tm_mon + 1) * 100 +
                               (uint32_t)tmv.tm_mday;
            }
            auto sig = strat.generateSignal(st, r.ts_ms * 1000ULL);

            if (!sig.isActionable())
                continue;

            if (sig.type == SpreadSignalType::OPEN_LONG_SPREAD || sig.type == SpreadSignalType::OPEN_SHORT_SPREAD) {
                bool buy1 = sig.type == SpreadSignalType::OPEN_LONG_SPREAD;
                if (i + 1 >= rows.size()) break;
                const auto& nx = rows[i + 1];
                bool leg1_ok = buy1 ? (nx.l1_ask > 0 && nx.l1_ask <= sig.leg1_price)
                                    : (nx.l1_bid > 0 && nx.l1_bid >= sig.leg1_price);
                bool leg2_ok = !buy1 ? (nx.l2_ask > 0 && nx.l2_ask <= sig.leg2_price)
                                     : (nx.l2_bid > 0 && nx.l2_bid >= sig.leg2_price);
                if (leg1_ok && leg2_ok && pos == 0) {
                    pos = buy1 ? 1 : -1;
                    entry_cost_basis = (buy1 ? nx.l1_ask : nx.l1_bid) - (buy1 ? nx.l2_bid : nx.l2_ask);
                    entry_spread = nx.l1_px - nx.l2_px;
                    entries++;
                } else if (!leg1_ok || !leg2_ok) {
                    abandoned++;
                }
            } else if (sig.type == SpreadSignalType::CLOSE_LONG_SPREAD ||
                       sig.type == SpreadSignalType::CLOSE_SHORT_SPREAD ||
                       sig.type == SpreadSignalType::STOP_LOSS) {
                if (pos != 0 && entry_day == r.day) {
                    const auto& nx = rows[i + 1 < rows.size() ? i + 1 : i];
                    closeAt(nx.l1_px, nx.l2_px, sig.type == SpreadSignalType::STOP_LOSS ? "STOP" : "EXIT",
                            r.ts_ms);
                }
            }
        }

        printf("[GRID-SYNTH-REPLAY] entries=%d abandoned=%d exits=%d stops=%d win=%d loss=%d "
               "pnl=%.2f maxdd=%.2f final_pos=%d\n",
               entries, abandoned, exits, stops, win, loss, pnl_sum, pnl_max_dd, pos);

        // 有意义的业务断言: 合成冲量真实触发成交建仓 (不只是弃格), 有正常退出, 14:55 强退后终仓为 0
        EXPECT_GT(entries, 0) << "无任何真实成交入场，信号链或 CrossLeg 滤波异常";
        EXPECT_GT(exits + stops, 0) << "有入场但无任何退出事件";
        EXPECT_EQ(pos, 0) << "回放结束仍有持仓（14:55 强退/日终清理未生效）";
    }

    std::remove(lambda_csv.c_str());
    std::remove(csv_path.c_str());
    PathCleanup cleanup;
    cleanup.paths.push_back(std::filesystem::path(csv_path).parent_path().string());
}

// §20 融合设计: shadow 模式网格自跟踪虚拟仓位生命周期验证。
// 模拟 MM 恒持 +8 手多价差对锁库存:
//   网格 LONG 入场(θ≤-λ) → 与 MM 库存同号 → 走带沿/止损正常退出 (exits/stops);
//   网格 SHORT 入场(θ≥+λ) → 与 MM 多仓库存反号 → 下一拍立即 EXTERNAL_CLOSE。
TEST(test_theta_grid, replay_ec_4d_shadow_lifecycle)
{
    const std::string pid_s = std::to_string(testPid());
    const std::string pair_id = "ut_tg_s_" + pid_s;
    const std::string lambda_csv = "./generated/outputs/theta_grid_" + pair_id + "_lambda.csv";
    const std::string csv = "./generated/outputs/theta_grid_" + pair_id + "_shadow.csv";
    const std::string input_csv = makeSyntheticGridCsv("shadow");

    auto rows = loadCsv(input_csv);
    ASSERT_GT(rows.size(), 20000u) << "synthetic grid csv rows missing for shadow test";

    std::filesystem::create_directories("./generated/outputs");

    {
        ThetaGridStrategy strat;
        SpreadPairConfig cfg;
        cfg.pair_id = pair_id;
        cfg.leg1_code = "INE.ec2611";
        cfg.leg2_code = "INE.ec2612";
        cfg.grid.shadow = true; // shadow: 虚拟仓位自跟踪
        cfg.grid.ema_period = 50;
        cfg.grid.grid_lot = 1.0;
        cfg.grid.entry_max_slippage = 3.0;
        cfg.grid.lag_ratio_max = 0.5;
        strat.configure(cfg);

        CrossLegContext ctx_xleg;
        ctx_xleg.setLegs("INE.ec2611", "INE.ec2612");
        auto midOf = [](double b, double a, double px) { return (b > 0 && a > 0) ? (b + a) / 2.0 : px; };

        for (const auto& r : rows) {
            SpreadState st;
            st.pair_id = pair_id;
            st.leg1_code = "INE.ec2611";
            st.leg2_code = "INE.ec2612";
            st.leg1_price = r.l1_px;
            st.leg2_price = r.l2_px;
            st.current_spread = r.l1_px - r.l2_px;
            st.is_active = true;
            st.leg1_bid = r.l1_bid; st.leg1_ask = r.l1_ask;
            st.leg2_bid = r.l2_bid; st.leg2_ask = r.l2_ask;
            st.spread_position = 8; // MM 恒持 +8 多价差对锁库存
            st.entry_spread = st.current_spread;
            st.last_update = toActionMs(r.ts_ms);
            strat.update(st, st.last_update);
            ctx_xleg.onLegActionTime("INE.ec2611", midOf(r.l1_bid, r.l1_ask, r.l1_px), st.last_update);
            ctx_xleg.onLegActionTime("INE.ec2612", midOf(r.l2_bid, r.l2_ask, r.l2_px), st.last_update);
            {
                const auto& xo = ctx_xleg.output();
                st.cross_lag_ratio = xo.lag_ratio;
                st.cross_co_move = xo.co_move;
                st.cross_lead_dir = xo.lead_dir;
            }
            {
                time_t sec = (time_t)(r.ts_ms / 1000);
                struct tm tmv;
                localtime_r(&sec, &tmv);
                st.wall_hms = (uint32_t)(tmv.tm_hour * 10000 + tmv.tm_min * 100 + tmv.tm_sec);
                st.wall_date = (uint32_t)(tmv.tm_year + 1900) * 10000 + (uint32_t)(tmv.tm_mon + 1) * 100 +
                               (uint32_t)tmv.tm_mday;
            }
            strat.generateSignal(st, r.ts_ms * 1000ULL);
        }
    } // strat 析构 flushDailyLambda 完成后再解析/清理文件

    std::ifstream f(csv);
    ASSERT_TRUE(f.good()) << "shadow csv not produced: " << csv;
    std::string line;
    std::getline(f, line); // header
    int entry_long = 0, entry_short = 0, exits = 0, stops = 0, ext_close = 0, force_flat = 0;
    bool inpos = false;
    while (std::getline(f, line)) {
        if (line.empty())
            continue;
        auto field = [&](int idx) {
            size_t p = 0;
            for (int i = 0; i < idx; i++) { p = line.find(',', p); if (p == std::string::npos) return std::string(); p++; }
            size_t e = line.find(',', p);
            return line.substr(p, e == std::string::npos ? std::string::npos : e - p);
        };
        std::string ev = field(1);
        if (ev == "ENTRY_LONG" || ev == "ENTRY_SHORT") {
            ASSERT_FALSE(inpos) << "持仓中再次入场(单层纪律破坏): " << line;
            inpos = true;
            if (ev == "ENTRY_LONG") entry_long++; else entry_short++;
        } else if (ev == "EXIT_BAND" || ev == "STOP_LOSS" || ev == "DEATH_EXIT" ||
                   ev == "EXTERNAL_CLOSE" || ev == "FORCE_FLAT") {
            ASSERT_TRUE(inpos) << "空仓状态下退出事件: " << line;
            inpos = false;
            if (ev == "EXIT_BAND" || ev == "DEATH_EXIT") exits++;
            else if (ev == "STOP_LOSS") stops++;
            else if (ev == "EXTERNAL_CLOSE") ext_close++;
            else force_flat++;
        }
    }
    f.close();

    printf("[SHADOW-SYNTH-LIFECYCLE] entry_long=%d entry_short=%d exits=%d stops=%d ext_close=%d "
           "force_flat=%d final_inpos=%d\n",
           entry_long, entry_short, exits, stops, ext_close, force_flat, inpos ? 1 : 0);

    EXPECT_GT(entry_long, 0) << "负 theta 触带未产生 ENTRY_LONG";
    EXPECT_GT(entry_short, 0) << "正 theta 触带未产生 ENTRY_SHORT";
    EXPECT_GT(ext_close, 0) << "SHORT 入场遇 MM 恒多库存应产生 EXTERNAL_CLOSE";
    EXPECT_GT(exits + stops, 0) << "LONG 入场与 MM 库存同号应正常走带沿/止损退出";
    EXPECT_FALSE(inpos) << "回放结束虚拟仓位未归零";

    std::remove(csv.c_str());
    std::remove(lambda_csv.c_str());
    std::remove(input_csv.c_str());
    std::error_code ec;
    std::filesystem::remove_all(std::filesystem::path(input_csv).parent_path(), ec);
}
