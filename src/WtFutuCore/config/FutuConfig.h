/*!
 * \file FutuConfig.h
 * \brief 配置工具方法
 *
 * 提供从 WTSVariant 读取配置值的静态工具方法。
 * 实际配置结构体定义在各模块头文件中：
 *   - FutuMmConfig (UftFutuMmStrategy.h)
 *   - CoordinatorConfig / ModuleParams (StrategyCoordinator.h)
 *   - GLFTParams (SpreadOptimizer.h)
 *   - ToxicityParams (ToxicFlowDetector.h)
 *   - SignalAggregatorConfig (SignalAggregator.h)
 *   - 等等
 */
#pragma once

#include <string>
#include <cstdint>
#include "../../Includes/WTSVariant.hpp"

namespace futu
{

class FutuConfig
{
public:
    static double readDouble(wtp::WTSVariant* cfg, const char* key, double defVal);
    static uint32_t readUInt32(wtp::WTSVariant* cfg, const char* key, uint32_t defVal);
    static bool readBool(wtp::WTSVariant* cfg, const char* key, bool defVal);
    static std::string readString(wtp::WTSVariant* cfg, const char* key, const char* defVal);
};

/// 2026-12-22 单一参数规格表 (ParamSpec) —— loader / 热参 bounds / 热参后交叉校验共用同一 min/max,
/// 消除静态 loader `(0,20]` 与热参 `[0.5,20]` 双口径矛盾 (Item 3)。
namespace param_spec
{
struct Range
{
    double min_val;
    double max_val;
};
// base_spread: tick 数 (全宽 tick 数, SpreadOptimizer 内部 half = base_spread/2; 原注释误写半宽已纠正), 统一区间 [0.5, 20.0]
constexpr Range BASE_SPREAD{0.5, 20.0};
// base_qty: 手数, 统一区间 (0, 100] (用 1e-6 下界适配浮点判等)
constexpr Range BASE_QTY{1e-6, 100.0};

inline bool inRange(double v, const Range& r)
{
    return (v >= r.min_val && v <= r.max_val);
}
} // namespace param_spec

} // namespace futu