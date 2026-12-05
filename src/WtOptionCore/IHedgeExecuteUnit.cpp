/*!
 * \file IHedgeExecuteUnit.cpp
 * \brief Hedge-execute-unit factory (§1.2).  See IHedgeExecuteUnit.h.
 */
#include "IHedgeExecuteUnit.h"

namespace wt_option {

HedgeExecuteUnitPtr createHedgeExecuteUnit(const std::string& type) {
    if (type == "delta_threshold" || type.empty())
        return std::make_shared<DeltaHedgeExecuteUnit>();
    if (type == "twap")
        return std::make_shared<TwapHedgeExecuteUnit>();
    if (type == "min_impact")
        return std::make_shared<MinImpactHedgeExecuteUnit>();
    if (type == "expiry_flatten")
        return std::make_shared<ExpiryFlattenHedgeExecuteUnit>();
    return nullptr;
}

} // namespace wt_option
