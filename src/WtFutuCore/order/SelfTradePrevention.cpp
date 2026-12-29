/*!
 * \file SelfTradePrevention.cpp
 * \brief Self-Trade Prevention Implementation (UnifiedOrderTracker Wrapper)
 *
 * All order tracking is delegated to UnifiedOrderTracker.
 * This class provides legacy API compatibility.
 *
 * 12-06 U5-A1: 删除 7 个零调用转发方法 (trackMMOrder/updateOrderQty/
 * checkArbitrageOrder/checkOrder/getBestMMBuy/getBestMMSell/hasMMOrders) ——
 * 全部为 UnifiedOrderTracker 同名方法的转发壳, 生产路径直接调 tracker,
 * 属功能重复的遗留 facade (三问复核: 功能重复/他处已实现 → 可清理)。
 */

#include "order/SelfTradePrevention.h"
#include "../../WTSTools/WTSLogger.h"

namespace futu
{

//==========================================================================
// Order Tracking (delegated to UnifiedOrderTracker)
//==========================================================================

void SelfTradePrevention::untrackOrder(uint32_t order_id)
{
    if (_tracker)
        _tracker->untrackOrder(order_id);
}

void SelfTradePrevention::clear()
{
    // 有意 no-op —— tracker 由策略共享且其状态为事件驱动权威
    // (session 边界可能有在途单, 清空反而丢账); 保留接口仅为调用点兼容。
}

//==========================================================================
// Query
//==========================================================================

std::vector<ActiveOrder> SelfTradePrevention::getMMBuyOrders(const std::string& code) const
{
    std::vector<ActiveOrder> result;

    if (!_tracker)
        return result;

    auto orderIds = _tracker->getMMBuyOrderIds(code);
    for (uint32_t id : orderIds) {
        UnifiedOrderInfo info_buf;
        const UnifiedOrderInfo* info = _tracker->getOrderInfoCopy(id, info_buf) ? &info_buf : nullptr;
        if (info) {
            ActiveOrder order;
            order.code = info->code;
            order.order_id = info->order_id;
            order.price = info->price;
            order.qty = info->qty;
            order.is_buy = info->isBid();
            order.timestamp = info->place_time;
            result.push_back(order);
        }
    }

    return result;
}

std::vector<ActiveOrder> SelfTradePrevention::getMMSellOrders(const std::string& code) const
{
    std::vector<ActiveOrder> result;

    if (!_tracker)
        return result;

    auto orderIds = _tracker->getMMSellOrderIds(code);
    for (uint32_t id : orderIds) {
        UnifiedOrderInfo info_buf;
        const UnifiedOrderInfo* info = _tracker->getOrderInfoCopy(id, info_buf) ? &info_buf : nullptr;
        if (info) {
            ActiveOrder order;
            order.code = info->code;
            order.order_id = info->order_id;
            order.price = info->price;
            order.qty = info->qty;
            order.is_buy = info->isBid();
            order.timestamp = info->place_time;
            result.push_back(order);
        }
    }

    return result;
}

} // namespace futu
