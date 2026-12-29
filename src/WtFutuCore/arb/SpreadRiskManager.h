/*!
 * \file SpreadRiskManager.h
 * \brief Risk Management for Spread Arbitrage
 *
 * Provides comprehensive risk controls:
 *   - Position limits and exposure management
 *   - Correlation breakdown detection
 *   - Liquidity risk assessment
 *   - VaR calculation
 *   - Convergence risk monitoring
 *
 * Part of WtFutuCore - Futures High-Frequency Market Making Engine
 */
#pragma once

#include "arb/SpreadArbitrageTypes.h"
#include "../../Share/RingBuffer.hpp"
#include "../../Includes/FasterDefs.h"
#include <memory>
#include <vector>

namespace futu
{

//==============================================================================
// Risk Manager Configuration
//==============================================================================

struct SpreadRiskConfig
{
    // Position limits
    double max_total_position; ///< Maximum total spread position
    double max_single_pair;    ///< Maximum position per pair
    double max_leg_exposure;   ///< Maximum exposure per leg

    // Risk thresholds
    double max_var_99;            ///< Maximum 99% VaR
    double max_correlation_break; ///< Correlation threshold for break
    double min_correlation;       ///< Minimum acceptable correlation

    // Liquidity
    double min_liquidity_score; ///< Minimum liquidity score
    uint32_t min_daily_volume;  ///< Minimum daily volume

    // Convergence risk
    double max_divergence_zscore; ///< Maximum Z-Score divergence
    uint32_t max_divergence_time; ///< Maximum divergence time (seconds)

    // Expiry risk
    uint32_t min_days_to_expiry;     ///< Minimum days to expiry
    uint32_t warning_days_to_expiry; ///< Warning threshold

    // Stop loss
    double portfolio_stop_loss; ///< Portfolio-level stop loss
    double pair_stop_loss;      ///< Per-pair stop loss

    SpreadRiskConfig()
        : max_total_position(50.0), max_single_pair(20.0), max_leg_exposure(30.0), max_var_99(100000.0),
          max_correlation_break(0.3), min_correlation(0.6), min_liquidity_score(0.5), min_daily_volume(1000),
          max_divergence_zscore(5.0), max_divergence_time(7200), min_days_to_expiry(3), warning_days_to_expiry(7),
          portfolio_stop_loss(50000.0), pair_stop_loss(10000.0)
    {}
};

//==============================================================================
// Risk Alert
//==============================================================================

struct RiskAlert
{
    enum class Level : uint8_t
    {
        INFO,     ///< Informational
        WARNING,  ///< Warning - action recommended
        CRITICAL, ///< Critical - immediate action required
        EMERGENCY ///< Emergency - force close required
    };

    enum class Type : uint8_t
    {
        POSITION_LIMIT,    ///< Position limit exceeded
        VAR_LIMIT,         ///< VaR limit exceeded
        CORRELATION_BREAK, ///< Correlation breakdown
        LIQUIDITY_LOW,     ///< Low liquidity
        DIVERGENCE,        ///< Spread divergence
        EXPIRY_WARNING,    ///< Near expiry
        STOP_LOSS,         ///< Stop loss triggered
        CONVERGENCE_FAIL   ///< Convergence failure
    };

    std::string pair_id; ///< Affected pair (empty = portfolio-wide)
    Level level;         ///< Alert level
    Type type;           ///< Alert type
    std::string message; ///< Human-readable message
    double value;        ///< Alert value
    double threshold;    ///< Threshold value
    uint64_t timestamp;  ///< Alert timestamp

    RiskAlert() : level(Level::INFO), type(Type::POSITION_LIMIT), value(0), threshold(0), timestamp(0) {}
};

/// V10-P1-1b: 策略层 arb 告警节流窗口 (ms)。WARNING 60s / CRITICAL 10s / 其余 0=不节流。
/// EMERGENCY 是一次性动作告警(halt+disable), 必须直通。独立自由函数便于单测。
inline uint64_t arbAlertThrottleWindowMs(RiskAlert::Level level)
{
    switch (level) {
    case RiskAlert::Level::WARNING:
        return 60000;
    case RiskAlert::Level::CRITICAL:
        return 10000;
    default:
        return 0;
    }
}


//==============================================================================
// Spread Risk Manager
//==============================================================================

/// Callback type for getting contract expiry date
using ExpiryDateCallback = std::function<uint32_t(const std::string& code)>;

class SpreadRiskManager
{
public:
    SpreadRiskManager();
    ~SpreadRiskManager() = default;

    //==========================================================================
    // Configuration
    //==========================================================================

    void setConfig(const SpreadRiskConfig& config) { _config = config; }
    const SpreadRiskConfig& getConfig() const { return _config; }

    /// Set callback for getting contract expiry date
    void setExpiryDateCallback(ExpiryDateCallback callback) { _expiry_callback = callback; }

    /// Set current trading date (YYYYMMDD format) for expiry calculation
    void setCurrentDate(uint32_t current_date) { _current_date = current_date; }

    //==========================================================================
    // State Management
    //==========================================================================

    /// Update state for a spread pair
    void updatePairState(const std::string& pair_id, const SpreadState& state);

    /// Update portfolio PnL (内部同步刷新 _active_alerts, 不依赖 pair 更新才刷新止损告警)
    void updatePortfolioPnL(double unrealized_pnl, double realized_pnl);

    /// B4/CORE-12c: 当前对 0 的净亏损口径 (正数=亏损金额; total_pnl>=0 时为 0), 止损与恢复触发源判据
    double getPortfolioNetLoss() const { return _portfolio_net_loss; }
    double getCurrentDrawdown() const { return _current_drawdown; } // peak-to-current 仅遥测展示, 不作止损阈值
    double getPortfolioTotalPnl() const { return _portfolio_unrealized_pnl + _portfolio_realized_pnl; }
    /// 组合止损告警当前是否仍处触发区间 (>0.8*stop_loss): 供恢复「触发源已消除」门使用
    bool hasActivePortfolioStopLossAlert() const
    {
        return _config.portfolio_stop_loss > 0.0 && _portfolio_net_loss > _config.portfolio_stop_loss * 0.8;
    }

    //==========================================================================
    // Risk Assessment
    //==========================================================================

    /// Calculate risk metrics for a pair
    SpreadRiskMetrics calculatePairRisk(const std::string& pair_id) const;

    /// Calculate portfolio risk summary

    /// Calculate VaR for a position

    //==========================================================================
    // Risk Checks
    //==========================================================================

    /// Check if new position is allowed
    /// V10-R13(C1/C2): canOpenPosition 包装接口已删 (唯一调用点 Manager::generateSignal
    /// 前置盲探针移除), 直接使用 checkPositionLimits(pair_id, signed_size) —— size 支持
    /// 负数 (空头方向投影); 提升为 public (Manager 开仓闸门直接调用)
    bool checkPositionLimits(const std::string& pair_id, double size) const;

    /// Check for correlation breakdown

    /// Check for convergence failure

    /// Generate risk alerts
    std::vector<RiskAlert> generateAlerts() const;

    //==========================================================================
    // Position Limits
    //==========================================================================

    /// Get allowed position size for a pair

    /// Get current position for a pair
    double getCurrentPosition(const std::string& pair_id) const;

    //==========================================================================
    // Management
    //==========================================================================

    void reset();

    /// Get active alerts

    /// Clear acknowledged alerts
    void clearAlerts() { _active_alerts.clear(); }

private:
    //==========================================================================
    // Internal Methods
    //==========================================================================

    void updateAlerts();

    //==========================================================================
    // Configuration
    //==========================================================================

    SpreadRiskConfig _config;

    //==========================================================================
    // State
    //==========================================================================

    wtp::wt_hashmap<std::string, SpreadState> _pair_states;
    wtp::wt_hashmap<std::string, SpreadRiskMetrics> _pair_risks;

    // Portfolio-level state
    double _portfolio_unrealized_pnl;
    double _portfolio_realized_pnl;
    double _portfolio_peak_pnl;
    double _current_drawdown;   ///< peak-to-current 回撤 (遥测保留)
    double _portfolio_net_loss; ///< 对 0 的净亏损 = max(0, -(unrealized+realized)), portfolioStopLoss 判定口径

    // Alert management
    std::vector<RiskAlert> _active_alerts;
    uint64_t _last_alert_time;

    // Expiry date management
    ExpiryDateCallback _expiry_callback;
    uint32_t _current_date; ///< Current trading date (YYYYMMDD)

    //==========================================================================
    // Internal Helper Methods
    //==========================================================================

    /// Calculate days between two dates (YYYYMMDD format)
    static int32_t calculateDaysBetween(uint32_t date1, uint32_t date2);

    /// Get days to expiry for a contract
    int32_t getDaysToExpiry(const std::string& code) const;
};

} // namespace futu
