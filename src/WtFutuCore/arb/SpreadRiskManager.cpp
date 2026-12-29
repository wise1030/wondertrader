/*!
 * \file SpreadRiskManager.cpp
 * \brief Spread Risk Manager Implementation
 */
#include "arb/SpreadRiskManager.h"
#include <cmath>
#include <algorithm>
#include <chrono>

namespace futu
{

SpreadRiskManager::SpreadRiskManager()
    : _portfolio_unrealized_pnl(0), _portfolio_realized_pnl(0), _portfolio_peak_pnl(0), _current_drawdown(0),
      _portfolio_net_loss(0), _last_alert_time(0), _current_date(0)
{}

//==============================================================================
// Expiry Date Helper Methods
//==============================================================================

int32_t SpreadRiskManager::calculateDaysBetween(uint32_t date1, uint32_t date2)
{
    // YYYYMMDD -> 精确 Gregorian 天数 (Howard Hinnant days-from-civil, 全历法正确)
    auto toDays = [](uint32_t d) -> int32_t {
        int32_t y = static_cast<int32_t>(d / 10000);
        uint32_t m = (d % 10000) / 100;
        uint32_t day = d % 100;
        y -= (m <= 2) ? 1 : 0;
        int32_t era = (y >= 0 ? y : y - 399) / 400;
        uint32_t yoe = static_cast<uint32_t>(y - era * 400);
        uint32_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + day - 1;
        uint32_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
        return era * 146097 + static_cast<int32_t>(doe) - 719468;
    };

    return toDays(date2) - toDays(date1);
}

int32_t SpreadRiskManager::getDaysToExpiry(const std::string& code) const
{
    if (!_expiry_callback || _current_date == 0)
        return -1; // Unknown

    uint32_t expiry_date = _expiry_callback(code);
    if (expiry_date == 0)
        return -1;

    return calculateDaysBetween(_current_date, expiry_date);
}

void SpreadRiskManager::updatePairState(const std::string& pair_id, const SpreadState& state)
{
    _pair_states[pair_id] = state;
    _pair_risks[pair_id] = calculatePairRisk(pair_id);

    // Update portfolio-level metrics
    updateAlerts();
}

void SpreadRiskManager::updatePortfolioPnL(double unrealized_pnl, double realized_pnl)
{
    _portfolio_unrealized_pnl = unrealized_pnl;
    _portfolio_realized_pnl = realized_pnl;

    double total_pnl = unrealized_pnl + realized_pnl;
    if (total_pnl > _portfolio_peak_pnl) {
        _portfolio_peak_pnl = total_pnl;
    }

    _current_drawdown = std::max(0.0, _portfolio_peak_pnl - total_pnl);
    // CORE-12c 复核纠偏: 原 portfolioStopLoss 用 peak-to-current drawdown, 早盘盈利 +10 万回吐到 0 也误触发
    // EMERGENCY; 现止损判据改为对 0 的净亏损 max(0, -total_pnl), drawdown 保留仅作遥测。
    _portfolio_net_loss = std::max(0.0, -total_pnl);
    updateAlerts();
}

SpreadRiskMetrics SpreadRiskManager::calculatePairRisk(const std::string& pair_id) const
{
    SpreadRiskMetrics risk;

    auto it = _pair_states.find(pair_id);
    if (it == _pair_states.end())
        return risk;

    const auto& state = it->second;

    // Calculate exposures (signed: long > 0, short < 0)
    risk.leg1_exposure = state.leg1_position * state.leg1_price;
    risk.leg2_exposure = state.leg2_position * state.leg2_price;
    // 净方向敞口 = 符号叠加 (空头 leg2_exposure 为负, 自然对冲多头).
    // 全对冲价差 (多1000/空1000) 净敞口≈0; 旧公式 leg1 - beta*leg2 得 2000, 虚高2倍.
    risk.net_exposure = risk.leg1_exposure + state.beta * risk.leg2_exposure;

    // Calculate VaR (simplified - assumes normal distribution)
    if (state.spread_std > 0 && state.hasPosition()) {
        // 99% VaR = 2.33 * std * position
        double position_value = std::abs(state.spread_position) * state.spread_std;
        risk.var_99 = 2.33 * position_value;
    }

    // Maximum potential loss
    risk.max_loss = risk.var_99 * 1.5; // Conservative estimate

    // Correlation risk
    risk.correlation_risk =
        (state.correlation < _config.min_correlation) ? (_config.min_correlation - state.correlation) : 0;

    // Beta instability
    risk.beta_instability = (state.half_life > 0) ? std::min(1.0, 100.0 / state.half_life) : 1.0;

    // Convergence risk
    if (state.hasPosition()) {
        const double max_dz = (_config.max_divergence_zscore > 0.0 && std::isfinite(_config.max_divergence_zscore))
                                  ? _config.max_divergence_zscore : 5.0;
        double zscore_risk = std::abs(state.zscore) / max_dz;
        if (!std::isfinite(zscore_risk))
            zscore_risk = 1.0; // 先清洗 NaN 再进 std::min, 防 NaN 污染 convergence_risk
        risk.convergence_risk = std::min(zscore_risk, 1.0);
    }

    // Calculate days to expiry from contract info
    if (_expiry_callback && _current_date > 0) {
        // Get real expiry dates from base data
        int32_t days1 = getDaysToExpiry(state.leg1_code);
        int32_t days2 = getDaysToExpiry(state.leg2_code);

        risk.days_to_expiry_leg1 = (days1 >= 0) ? static_cast<uint32_t>(days1) : 0;
        risk.days_to_expiry_leg2 = (days2 >= 0) ? static_cast<uint32_t>(days2) : 0;
    } else {
        // Fallback: use placeholder values when callback not set
        risk.days_to_expiry_leg1 = 30;
        risk.days_to_expiry_leg2 = 60;
    }

    return risk;
}

std::vector<RiskAlert> SpreadRiskManager::generateAlerts() const
{
    return _active_alerts;
}

double SpreadRiskManager::getCurrentPosition(const std::string& pair_id) const
{
    auto it = _pair_states.find(pair_id);
    if (it == _pair_states.end())
        return 0;
    return it->second.spread_position;
}

void SpreadRiskManager::updateAlerts()
{
    _active_alerts.clear();

    // Check portfolio-level risks: 对 0 净亏损口径 (盈利回吐 +10 万→0 时 net_loss=0 不触发)
    if (_config.portfolio_stop_loss > 0.0 && _portfolio_net_loss > _config.portfolio_stop_loss * 0.8) {
        RiskAlert alert;
        alert.level = (_portfolio_net_loss > _config.portfolio_stop_loss) ? RiskAlert::Level::EMERGENCY
                                                                          : RiskAlert::Level::CRITICAL;
        alert.type = RiskAlert::Type::STOP_LOSS;
        alert.message = "Portfolio net loss vs 0 approaching/exceeding stop loss";
        alert.value = _portfolio_net_loss;
        alert.threshold = _config.portfolio_stop_loss;
        _active_alerts.push_back(alert);
    }

    // Check pair-level risks
    for (const auto& kv : _pair_states) {
        const auto& pair_id = kv.first;
        const auto& state = kv.second;

        // Correlation break
        // V10-P1-1a: 前置 is_active(=calculator hasEnoughSamples) 门控 —— 预热期
        // correlation 恒 0, 判据必然触发, 是 2026-08-26 单日 3.4 万行告警刷屏的机制根因。
        if (state.is_active && state.correlation < _config.max_correlation_break) {
            RiskAlert alert;
            alert.pair_id = pair_id;
            alert.level = RiskAlert::Level::WARNING;
            alert.type = RiskAlert::Type::CORRELATION_BREAK;
            alert.message = "Correlation breakdown detected";
            alert.value = state.correlation;
            alert.threshold = _config.max_correlation_break;
            _active_alerts.push_back(alert);
        }

        // Divergence (V10-P1-1a: 同样受 is_active 门控 —— 预热期 zscore 无统计意义)
        if (state.is_active && std::abs(state.zscore) > _config.max_divergence_zscore * 0.8) {
            RiskAlert alert;
            alert.pair_id = pair_id;
            alert.level = RiskAlert::Level::WARNING;
            alert.type = RiskAlert::Type::DIVERGENCE;
            alert.message = "Spread divergence high";
            alert.value = std::abs(state.zscore);
            alert.threshold = _config.max_divergence_zscore;
            _active_alerts.push_back(alert);
        }

        // Position limit
        if (std::abs(state.spread_position) > _config.max_single_pair * 0.9) {
            RiskAlert alert;
            alert.pair_id = pair_id;
            alert.level = RiskAlert::Level::WARNING;
            alert.type = RiskAlert::Type::POSITION_LIMIT;
            alert.message = "Approaching position limit";
            alert.value = std::abs(state.spread_position);
            alert.threshold = _config.max_single_pair;
            _active_alerts.push_back(alert);
        }
    }
}

bool SpreadRiskManager::checkPositionLimits(const std::string& pair_id, double size) const
{
    // V10-R13(C1): size 为带符号投影量 (多头方向+/空头方向-), 调用方
    // (Manager::generateSignal 开仓闸门) 按 B-3 调整后实际下单量传入;
    // 平仓/止损/超时等减险信号不调用本检查 (永不阻塞)
    double new_pos = getCurrentPosition(pair_id) + size;

    // Check single pair limit
    if (std::abs(new_pos) > _config.max_single_pair)
        return false;

    // Check total portfolio limit
    double total_pos = 0;
    for (const auto& kv : _pair_states) {
        if (kv.first != pair_id) {
            total_pos += std::abs(kv.second.spread_position);
        }
    }
    total_pos += std::abs(new_pos);

    if (total_pos > _config.max_total_position)
        return false;

    return true;
}

void SpreadRiskManager::reset()
{
    _pair_states.clear();
    _pair_risks.clear();
    _portfolio_unrealized_pnl = 0;
    _portfolio_realized_pnl = 0;
    _portfolio_peak_pnl = 0;
    _current_drawdown = 0;
    _portfolio_net_loss = 0;
    _active_alerts.clear();
    _last_alert_time = 0;
}

} // namespace futu
