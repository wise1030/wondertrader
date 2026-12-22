/*!
 * \file EsunnyRfqRules.h
 * \brief Esunny 询价规则纯辅助（header-only，无 Dstar SDK 依赖，便于单测）
 *
 * WTSRfqInfo::direct 约定（src/Includes/WTSRfqDef.hpp、前端 types.ts）：
 *   0 = 双边询价，66('B') = 买方向询价，83('S') = 卖方向询价。
 * DstarApiEnquiryField::Direct（DstarTradeApiDataType.h:163-165）：
 *   'B' = DSTAR_API_DIRECT_BUY，'S' = DSTAR_API_DIRECT_SELL，'N' = DSTAR_API_DIRECT_ALL。
 */
#pragma once

#include <cstdint>

namespace esunny_rfq {

inline int32_t normalizeRfqDirect(char direct)
{
    if (direct == 'B' || direct == 'b') return 'B';   // 66
    if (direct == 'S' || direct == 's') return 'S';   // 83
    return 0;   // 'N'（全部/双边）、'\0' 或未知值一律按双边 0 处理
}

} // namespace esunny_rfq
