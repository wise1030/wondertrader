/*!
 * \file ComponentCatalog.h
 * \brief Per-strategy-instance component registry (Phase B).
 *
 * Deliberately NOT a global singleton (quantbox's static ::instance()
 * registries leak across parallel backtests / multiple strategy instances).
 * Each strategy instance owns a ComponentCatalog; tests may inject mock
 * factories for additional pricer types without touching strategy code.
 */
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>

#include "CompositeOptionPricer.h"
#include "GammaScalpOptionPricer.h"
#include "IPricerCapabilities.h"
#include "OptionGrid.h"
#include "OptionRisk.h"
#include "WTSLogger.h"

namespace wt_option {

struct PricerCreateInput {
    OptionGrid* grid = nullptr;
    std::shared_ptr<OptionRisk> risk;
    OptionPricer2Ptr blackPricer;             // shared theoretical pricer
    CompositeOptionPricerConfig copCfg;
    double fitInterval = 60.0;
};

using PricerFactoryFn = std::function<std::shared_ptr<IOptionPricer>(const PricerCreateInput&)>;

class ComponentCatalog {
public:
    static std::shared_ptr<ComponentCatalog> createDefault()
    {
        auto cat = std::make_shared<ComponentCatalog>();
        cat->registerPricer("composite_mm", [](const PricerCreateInput& in) {
            auto p = std::make_shared<CompositeOptionPricer>(in.copCfg, in.grid, in.risk.get());
            p->setBlackPricer(in.blackPricer);
            p->setFitInterval(in.fitInterval);
            return std::static_pointer_cast<IOptionPricer>(p);
        });
        cat->registerPricer("gammascalp", [](const PricerCreateInput& in) {
            auto p = std::make_shared<GammaScalpOptionPricer>();
            p->setTheoreticalPricer(in.blackPricer);
            p->setOptionRisk(in.risk);
            return std::static_pointer_cast<IOptionPricer>(p);
        });
        return cat;
    }

    void registerPricer(const std::string& type, PricerFactoryFn fn)
    {
        _pricers[type] = std::move(fn);
    }

    bool hasPricer(const std::string& type) const
    {
        return _pricers.find(type) != _pricers.end();
    }

    std::shared_ptr<IOptionPricer> createPricer(const std::string& type, const PricerCreateInput& in) const
    {
        auto it = _pricers.find(type);
        if (it == _pricers.end()) {
            WTSLogger::log_by_cat("om_fit", LL_ERROR,
                "ComponentCatalog: unknown pricer type '{}', falling back to composite_mm", type);
            it = _pricers.find("composite_mm");
        }
        return it->second(in);
    }

private:
    std::map<std::string, PricerFactoryFn> _pricers;
};

} // namespace wt_option
