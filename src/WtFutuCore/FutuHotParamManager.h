/*!
 * \file FutuHotParamManager.h
 * \brief 热更新参数管理器 (从 UftFutuMmStrategy 拆分的热参数职责)
 *
 * 设计目的:
 *   集中管理 24 个热更新参数(R10/R14 两次删减后)的注册(共享内存同步)与应用分发。
 *   策略类只持有一个实例, on_params_updated 委托给 applyAll。
 */
#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include <memory>
#include <unordered_map>
#include "../Includes/FasterDefs.h"

// 前向声明, 减少头文件依赖
namespace wtp
{
class IUftStraCtx;
}

namespace futu
{
struct ContractInfo;

struct FutuMmConfig;
class FutuQuoter;
class SpreadOptimizer;
class SignalAggregator;
class StrategyCoordinator;
class FutuPortfolio;
struct GLFTParams;
struct SignalAggregatorConfig;

//==========================================================================
// 热参数索引 (与原 UftFutuMmStrategy::HotParamIndex 一致)
//==========================================================================
enum HotParamIndex : uint32_t
{
    HP_BASE_SPREAD = 0,
    HP_BASE_QTY,
    HP_LEVEL_QTY_MULTIPLIER,
    HP_LEVEL_STEP,
    HP_MAX_DELTA,
    HP_ALPHA_SENSITIVITY,
    HP_OFI_WEIGHT,
    HP_TRADE_WEIGHT,
    HP_BOOK_IMBALANCE_WEIGHT,
    HP_MOMENTUM_WEIGHT,
    HP_LEAD_LAG_WEIGHT,
    HP_STRONG_THRESHOLD,
    HP_CONFIDENCE_WEIGHT_MIN,
    HP_CONFIDENCE_WEIGHT_MAX,
    HP_PHI,
    HP_MAX_SPREAD_MULT,
    HP_MIN_SPREAD_MULT,
    HP_DEPTH_SENSITIVITY,
    HP_LOW_CONFIDENCE_SPREAD_FACTOR,
    HP_STICKY_THRESHOLD,
    HP_IMPROVE_RETREAT_RATIO,
    HP_PROTECT_TICKS,
    HP_MAX_PRICE_DEVIATION,
    HP_CONTRACT_MAX_DELTA, ///< B2(2026-08-24②): 单合约 delta 软限(应用于全部合约; 差异化配置需重启)
    HP_COUNT
};

struct HotParamEntry
{
    const char* name;
    double default_val;
    double* ptr;
};

class FutuHotParamManager
{
public:
    FutuHotParamManager() : _hot_params{} {}

    /// 应用热更新所需的模块引用集合 (由策略类在 on_params_updated 时组装)
    struct Targets
    {
        FutuMmConfig* config;
        wtp::wt_hashmap<std::string, std::unique_ptr<FutuQuoter>>* quoters;
        wtp::wt_hashmap<std::string, std::unique_ptr<SpreadOptimizer>>* spread_opts;
        std::unordered_map<std::string, std::unique_ptr<SignalAggregator>>* aggregators;
        StrategyCoordinator* coordinator;
        FutuPortfolio* portfolio;
        /// 2026-12-22: 显式 per-合约覆盖表 (code -> (base_spread, base_qty)); 可为空(无 per-合约覆盖)
        const std::unordered_map<std::string, std::pair<double, double>>* per_contract_quotes = nullptr;
    };

    /// per-合约优先级解析 (纯函数可单测, Item 2/4 优先级链):
    ///   per-合约热参键 hot_ov (>0) > per-合约静态 static_ov (>0) > 全局热参键 (global_hot_*) [> 全局静态默认(由 hot 默认值兜底)]
    static std::pair<double, double> resolveQuotingParams(
        const std::unordered_map<std::string, std::pair<double, double>>& static_ov,
        const std::string& code,
        const std::unordered_map<std::string, std::pair<double, double>>& hot_ov,
        double global_base_spread, double global_base_qty)
    {
        double bs = global_base_spread;
        double bq = global_base_qty;
        auto apply = [&](const std::unordered_map<std::string, std::pair<double, double>>& m) {
            auto it = m.find(code);
            if (it != m.end()) {
                if (it->second.first > 0) bs = it->second.first;
                if (it->second.second > 0) bq = it->second.second;
            }
        };
        apply(static_ov);
        apply(hot_ov);
        return {bs, bq};
    }

    /// Item 2: 注册 per-合约热参键 (base_spread.<code> / base_qty.<code>) 到共享内存 sync_param。
    /// 须在 registerParams 之后、watcher 启动前调用 (registerParams 内 commit_param_watcher 统一提交全部键)。
    void registerPerContractHotParams(wtp::IUftStraCtx* ctx, const std::vector<ContractInfo>& contract_infos);

    /// 当前生效的 per-合约热参覆盖快照 (仅文件内显式存在且合法 >0 的键; 供来源标签与测试查询)
    std::unordered_map<std::string, std::pair<double, double>> getActivePerContractHot() const;

    /// Item 8: 指定合约字段的生效来源标签: contract-hotparam / contract-config / global-hotparam / global-config
    /// 批量计算来源标签（每次调用只构建一次 activeHot 快照，返回字符串字面量指针零字符串堆分配，
    /// 供 1Hz UI 快照在 _cb_mtx 内低耗使用）；非虚接口，不改变类布局。
    void getQuotingSourceTagsBatch(
        const std::vector<std::string>& codes,
        const std::unordered_map<std::string, std::pair<double, double>>& static_ov,
        std::vector<std::pair<const char*, const char*>>& outTags) const;

    std::string getQuotingSourceTag(const std::string& code, bool is_spread,
                                    const std::unordered_map<std::string, std::pair<double, double>>& static_ov) const;

    /// 注册热参数到共享内存 (init 阶段调用一次)
    /// @param glft_defaults 从首个 SpreadOptimizer 读取的默认 GLFT 参数
    /// @param sig_defaults  从首个 SignalAggregator 读取的默认权重
    /// @param alpha_sensitivity coordinator 模块的 alpha 灵敏度
    /// @param contract_max_delta B2: 单合约 delta 软限默认值 (anchor 合约配置值)
    void registerParams(wtp::IUftStraCtx* ctx,
                        const FutuMmConfig& config,
                        const GLFTParams& glft_defaults,
                        const SignalAggregatorConfig& sig_defaults,
                        double alpha_sensitivity,
                        double contract_max_delta);

    /// 应用全部热参数到各模块 (on_params_updated 委托)
    void applyAll(const Targets& t, const char* strategy_id);

    /// V8-P0-1: 从文件同步热参数值到共享内存 -- **只写共享内存 + 置 pending 标志**,
    /// 不再直接 applyAll (watcher 线程裸写主链路状态是 P0 数据竞争);
    /// 应用由 UftFutuMmStrategy::on_tick 在 _cb_mtx 内 drain (on_params_updated)
    /// @return -1=文件解析失败; >=0=实际发生值变更的参数个数 (值比对去重)
    int32_t syncFromFile(const char* filepath);

    /// V8-P0-1: tick 线程消费 pending 标志 (true=有变更待应用)
    bool consumePendingApply() { return _pending_apply.exchange(false, std::memory_order_acq_rel); }

    /// V8-P0-1: 解析 + 校验 hotparams 文件 (纯函数, 供单测)
    /// 越界/NaN/非数值类型 -> 跳过该键 (warn); 值合法但与共享内存相同 -> 由
    /// syncFromFile 值比对去重
    /// @return false=文件解析失败; true=out 收录全部合法 (idx,value) (可为空)
    // Item 2: per-合约热参槽位 (启动阶段一次性创建 unique_ptr, 之后地址恒定; shmem/present 均原子读写)
    struct PerContractHotSlot
    {
        std::string code;
        bool is_spread;
        std::string key;              // "base_spread.CZCE.MA701" / "base_qty.CZCE.MA701"
        double* shmem = nullptr;
        std::atomic<bool> present{false}; // 当前热参文件中是否显式存在且合法
    };

    static bool parseHotParamFile(const char* filepath, std::vector<std::pair<uint32_t, double>>& out,
                                  const std::vector<std::unique_ptr<PerContractHotSlot>>* slots = nullptr,
                                  std::vector<std::pair<size_t, double>>* dyn_out = nullptr,
                                  bool* has_bs = nullptr, bool* has_bq = nullptr);

    //==========================================================================
    // 加固 (2026-08-24): 边界对齐后的交叉复查与启动漂移摘要
    //==========================================================================

    /// applyAll 后交叉复查的纯数值输入 (与模块解耦, 便于单测)
    struct HotCrossCheckInput
    {
        // 五路信号权重
        double ofi_weight;
        double trade_weight;
        double book_imbalance_weight;
        double momentum_weight;
        double lead_lag_weight;
        // 挂单结构 (base_qty/level_qty_multiplier 可热变; 其余为结构性配置不变)
        double base_qty;
        double level_qty_multiplier;
        uint32_t num_levels;
        uint32_t obligation_level;
        double scout_qty;
        double obligation_min_qty;
        // 组合软限 vs 合约硬顶 (语义边界复查)
        double portfolio_max_delta;
        double contract_max_delta; ///< B2: 单合约 delta 软限 (热参数)
        const std::vector<double>* contract_max_positions; ///< 各合约 maxPosition (>0 项), 可为 null
        // GLFT 区间一致性
        double max_spread_mult;
        double min_spread_mult;
        double confidence_weight_min;
        double confidence_weight_max;
    };

    /// 交叉复查 (warn 级, 不阻断): 返回问题描述列表, 空列表=通过。
    /// 口径与 FutuConfigLoader / FutuConfigValidator 启动期校验一致。
    static std::vector<std::string> crossCheckIssues(const HotCrossCheckInput& in);

    /// 对比 hotparams 文件与注册默认值(config/coordinator), 返回差异行 (供单测)。
    /// @return -1=文件不可加载; >=0=差异键数 (out_lines 每差异键一行)
    static int32_t collectDriftLines(
        const char* filepath, const double* default_vals, std::vector<std::string>& out_lines);

    /// 启动期漂移摘要: 打印 hotparams.yaml 与 config/coordinator 同名键的差异。
    /// 回测同样调用 —— watcher 不跑、热参不生效, 差异键即回测/实盘行为分叉点。
    void logDriftSummary(const char* filepath, const char* strategy_id) const;

    /// 原始取值 (不做覆盖记账)。applyAll 内部用同名局部 lambda 包装以做"注册即应用"自检。
    double hotValRaw(HotParamIndex idx) const
    {
        if (!_hot_params[idx].ptr)
            return _hot_params[idx].default_val;
        // 12-06 U3.4: 8B 原子读 (watcher 线程 syncFromFile 写 vs tick 线程读,
        // plain double 并发为 C++ UB; __atomic_load_n 在 x86-64 为普通 mov +
        // 编译器屏障, 零指令开销)。与写侧 hotparam_store 配对。
        return hotparam_load(_hot_params[idx].ptr);
    }

    // 12-06 U3.4: 热参共享内存 8B 原子交换协议 (C++17; 参数组一致性取舍:
    // 单键不撕裂, 24 键批次撕裂窗口由 crossCheck 防病态组合 + 下帧 drain 自愈)
    static double hotparam_load(const double* p)
    {
#if defined(__GNUC__) || defined(__clang__)
        uint64_t bits = __atomic_load_n(reinterpret_cast<const uint64_t*>(p), __ATOMIC_ACQUIRE);
        double v;
        std::memcpy(&v, &bits, sizeof(v));
        return v;
#else
        return *static_cast<const volatile double*>(p); // 非 GCC 兜底 (8B 对齐硬件原子)
#endif
    }

    static void hotparam_store(double* p, double v)
    {
#if defined(__GNUC__) || defined(__clang__)
        uint64_t bits;
        std::memcpy(&bits, &v, sizeof(bits));
        __atomic_store_n(reinterpret_cast<uint64_t*>(p), bits, __ATOMIC_RELEASE);
#else
        *static_cast<volatile double*>(p) = v;
#endif
    }

    /// 获取已注册热参数名列表 (供 FutuHotParamWatcher 同步文件用)
    static const char* const* paramNames()
    {
        static const char* names[HP_COUNT] = {
            "base_spread",
            "base_qty",
            "level_qty_multiplier",
            "level_step",
            "max_delta",
            "alpha_sensitivity",
            "ofi_weight",
            "trade_weight",
            "book_imbalance_weight",
            "momentum_weight",
            "lead_lag_weight",
            "strong_threshold",
            "confidence_weight_min",
            "confidence_weight_max",
            "phi",
            "max_spread_mult",
            "min_spread_mult",
            "depth_sensitivity",
            "low_confidence_spread_factor",
            "sticky_threshold",
            "improve_retreat_ratio",
            "protect_ticks",
            "max_price_deviation",
            "contract_max_delta",
        };
        return names;
    }

protected:
    HotParamEntry _hot_params[HP_COUNT];

    std::vector<std::unique_ptr<PerContractHotSlot>> _per_hot_slots;
    std::atomic<bool> _global_hot_in_file_bs{true}; // 全局热参键是否在 hot yaml 中显式配置(区分来源标签 global-config/hotparam)
    std::atomic<bool> _global_hot_in_file_bq{true};
    std::atomic<bool> _pending_apply{false}; ///< V8-P0-1: watcher 置位, tick 线程 drain
};

} // namespace futu
