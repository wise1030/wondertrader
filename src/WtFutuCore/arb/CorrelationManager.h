// src/WtFutuCore/CorrelationManager.h
#pragma once

#include <string>
#include <vector>
#include <memory>
#include <map>
#include "../../Includes/FasterDefs.h"
#include "config/FutuConfig.h"
#include "../../WTSTools/WTSLogger.h"
#include "arb/SpreadCalculator.h"

NS_WTP_BEGIN
class WTSTickData;
NS_WTP_END

namespace futu
{

enum class RelationType
{
    CROSS_TERM,
    CROSS_PRODUCT,
    SPREAD_CONTRACT,
    CUSTOM
};

struct CorrelationStats
{
    double correlation;
    double beta;
    double alpha;
    double spread_mean;
    double spread_std;
    double zscore;
    uint64_t sample_count;
    // 12-06 U5-A2: last_update 死字段已删 (从未被真实填充恒 0, 全仓零读者)

    CorrelationStats()
        : correlation(0), beta(1), alpha(0), spread_mean(0), spread_std(0), zscore(0), sample_count(0)
    {}
};

struct CorrelationConfig
{
    uint32_t window_size;
    double min_correlation;

    // 2026-09-19③ 批次E: spread_z_threshold/auto_calculate_beta 删除 —— 解析存在但
    // 相关性管理逻辑从不消费 (死字段+死键)

    CorrelationConfig() : window_size(100), min_correlation(0.5) {}

    static CorrelationConfig fromVariant(wtp::WTSVariant* v)
    {
        CorrelationConfig c;
        c.window_size = FutuConfig::readUInt32(v, "windowSize", 100);
        // M6(2026-12-07): 配 0 视为非法 → 回退缺省 100 (CorrelationManager.cpp 消费侧同值兜底,
        // SpreadCalculator 独立缺省 200 不在本链路); 显式 WARN 暴露配置笔误。
        if (c.window_size == 0)
        {
            WTSLogger::warn("CorrelationConfig: windowSize=0 invalid, fallback 100");
            c.window_size = 100;
        }
        c.min_correlation = FutuConfig::readDouble(v, "minCorrelation", 0.5);
        return c;
    }
};

class CorrelationManager
{
public:
    CorrelationManager();
    ~CorrelationManager() = default;

    void setConfig(const CorrelationConfig& config) { _config = config; }
    const CorrelationConfig& getConfig() const { return _config; }

    void addContract(const std::string& code, double multiplier = 1.0);
    void addRelation(const std::string& code1,
                     const std::string& code2,
                     RelationType type = RelationType::CROSS_TERM,
                     double expectedBeta = 1.0);

    void onTick(const std::string& code, double price, uint64_t timestamp);
    void onTick(wtp::WTSTickData* tick);

    CorrelationStats getCorrelation(const std::string& code1, const std::string& code2) const;

    double getHedgeRatio(const std::string& code1, const std::string& code2) const;

    // V8-R3: 套利假接口 (getSpreadSignals 返回 {}/hasSpreadOpportunity 硬编码
    // ratio=1.0/SpreadTradeSignal) 已删 -- 零调用者的半成品, 真实套利走 SpreadArbitrageManager

    void reset();

private:
    CorrelationConfig _config;

    struct ContractInfo
    {
        double multiplier;
        double last_price;
    };
    wtp::wt_hashmap<std::string, ContractInfo> _contracts;

    // Shared SpreadCalculator logic reduces code duplication massively!
    wtp::wt_hashmap<std::string, std::shared_ptr<SpreadCalculator>> _calculators;

    // F1: code → (calculator*, isLeg1) 预建索引 — onTick 零字符串操作
    //   (旧实现每 tick × 每 pair: find('/') + 2×substr + 2×string 比较)
    //   注意: leg1 恒为字典序较小代码 (与原 getPairKey 解析语义一致)
    wtp::wt_hashmap<std::string, std::vector<std::pair<SpreadCalculator*, bool>>> _code_calcs;
    // F2: 双向 pair 索引 — getCalculator/getHedgeRatio 零 pair_key 堆分配
    //   (旧 getPairKey "code1/code2" ≈25字符 > SSO, 每查询 2-3 次 malloc)
    struct PairEntry
    {
        std::shared_ptr<SpreadCalculator> calc;
        RelationType type = RelationType::CROSS_TERM;
        double expected_beta = 1.0;
    };
    wtp::wt_hashmap<std::string, wtp::wt_hashmap<std::string, PairEntry>> _pair_index;

    static std::string getPairKey(const std::string& code1, const std::string& code2);
    std::shared_ptr<SpreadCalculator> getCalculator(const std::string& code1, const std::string& code2) const;
};

} // namespace futu
