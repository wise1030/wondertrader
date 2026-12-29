/*!
 * \file FutuHotParamManager.h
 * \brief 期货做市热参数管理器（UI 命令执行 + JSON 快照持久化 · 单一权威内存状态）
 *
 * 当前唯一运行模型（原 yaml watcher / sync_param 共享内存方案已彻底下线删除）：
 *  - 静态基线来自 config/coordinator 启动默认；运行期权威状态为内存 HotLiveState（_cb_mtx 内唯一写者）；
 *  - 重启恢复唯一来自策略自写的 generated/param_store/hotparam_state_<sid>.json（restorePersisted 可关）；
 *  - 所有外部写入（UI/CLI/导入/回滚）统一经 executeLiveCommand 原子批执行、分组刷组件并回读校验后才发 ok。
 */
#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "../../Includes/FasterDefs.h"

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
struct HotLiveState;
struct HotLiveCommand;
struct HotLiveAck;
struct FutuUiParamStatePOD;

/// 24 个固定热参数 ID（与 hotLiveSpecs() 的 id 一一对应）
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
    HP_CONTRACT_MAX_DELTA,
    HP_COUNT
};

class FutuHotParamManager
{
public:
    FutuHotParamManager();
    ~FutuHotParamManager();
    FutuHotParamManager(const FutuHotParamManager&) = delete;
    FutuHotParamManager& operator=(const FutuHotParamManager&) = delete;

    struct Targets
    {
        FutuMmConfig* config;
        wtp::wt_hashmap<std::string, std::unique_ptr<FutuQuoter>>* quoters;
        wtp::wt_hashmap<std::string, std::unique_ptr<SpreadOptimizer>>* spread_opts;
        std::unordered_map<std::string, std::unique_ptr<SignalAggregator>>* aggregators;
        StrategyCoordinator* coordinator;
        FutuPortfolio* portfolio;
        const std::unordered_map<std::string, std::pair<double, double>>* per_contract_quotes = nullptr;
    };

    /// 四层静态/覆盖优先级解析（纯函数）：per合约热参(hot_ov) > per合约静态(static_ov) > 全局生效值(global_*)；
    /// 内部直接委托生产使用的 effectivePcSpread / effectivePcQty（见 .cpp），保证测试与生产同一实现。
    static std::pair<double, double> resolveQuotingParams(
        const std::unordered_map<std::string, std::pair<double, double>>& static_ov,
        const std::string& code,
        const std::unordered_map<std::string, std::pair<double, double>>& hot_ov,
        double global_base_spread, double global_base_qty);

    static const char* const* paramNames();

    struct HotCrossCheckInput
    {
        double ofi_weight;
        double trade_weight;
        double book_imbalance_weight;
        double momentum_weight;
        double lead_lag_weight;
        double base_qty;
        double level_qty_multiplier;
        uint32_t num_levels;
        uint32_t obligation_level;
        double scout_qty;
        double obligation_min_qty;
        double portfolio_max_delta;
        double contract_max_delta;
        const std::vector<double>* contract_max_positions;
        double max_spread_mult;
        double min_spread_mult;
        double confidence_weight_min;
        double confidence_weight_max;
    };

    static std::vector<std::string> crossCheckIssues(const HotCrossCheckInput& in);

    struct LiveOptions
    {
        bool restore_persisted = true;   ///< 重启从 hotparam_state_<sid>.json（或 .bak）恢复
        bool allow_risk = false;         ///< false=禁 set_params 直写 risk_tier=1（max_delta/contract_max_delta）
        std::string state_dir = "generated/param_store";
        std::string sid;                 ///< 策略 id（快照文件名与 sid 校验）
    };

    bool initLiveParams(const Targets& targets,
                        const GLFTParams& glft_defaults,
                        const SignalAggregatorConfig& sig_defaults,
                        double alpha_sensitivity,
                        double contract_max_delta,
                        const std::vector<ContractInfo>& contract_infos,
                        const HotCrossCheckInput& cross_check_template,
                        const LiveOptions& opts,
                        bool is_backtest);

    bool isLiveMode() const;
    uint64_t liveVersion() const;
    uint64_t persistedVersion() const;

    void flushLiveStateToComponents(const HotLiveState& st, bool log_per_contract, const char* strategy_id) const;
    bool applyLiveStateNow(const char* strategy_id);
    void executeLiveCommand(const HotLiveCommand& cmd, HotLiveAck& ack);

    bool startLivePersistence();
    void stopLivePersistence();
    void buildParamStatePOD(FutuUiParamStatePOD& out, bool control_enabled) const;

    /// 注入各合约静态 contracts[].maxDelta 默认表（key 与 FutuPortfolio 合约 code 一致，如 "CZCE.MA701"）。
    /// initLiveParams 也会按 contract_infos 自动补齐未显式注入的合约；仅当热参显式全局覆盖 contract_max_delta 时
    /// 才统一应用到全部合约，否则逐合约恢复此表中的差异化静态值。
    void setStaticContractMaxDelta(const std::map<std::string, double>& m);

    /// UI 来源标签（字面量指针，零字符串堆分配）：调用方在 _cb_mtx 内（或未初始化实例的只读测试）
    void getQuotingSourceTagsBatch(
        const std::vector<std::string>& codes,
        const std::unordered_map<std::string, std::pair<double, double>>& static_ov,
        std::vector<std::pair<const char*, const char*>>& outTags) const;
    std::string getQuotingSourceTag(const std::string& code, bool is_spread,
                                    const std::unordered_map<std::string, std::pair<double, double>>& static_ov) const;

protected:
    struct LiveData;
    std::unique_ptr<LiveData> _live;
    std::map<std::string, double> _static_contract_max_delta;
    void livePersistenceLoop();
};

} // namespace futu
