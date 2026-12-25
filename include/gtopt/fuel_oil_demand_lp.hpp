/**
 * @file      fuel_oil_demand_lp.hpp
 * @brief     LP wrapper for the ``FuelOilDemand`` element
 * @date      Sun Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Fuel-oil instantiation of ``CarrierFailDemandLP`` (the same LP as
 * ``GasDemandLP`` / ``DieselDemandLP``).
 */

#pragma once

#include <gtopt/carrier_fail_demand_lp.hpp>
#include <gtopt/fuel_oil_demand.hpp>

namespace gtopt
{
class FuelOilNodeLP;
using FuelOilDemandLPId = ObjectId<class FuelOilDemandLP>;
using FuelOilDemandLPSId = ObjectSingleId<class FuelOilDemandLP>;

class FuelOilDemandLP
    : public CarrierFailDemandLP<FuelOilDemand,
                                 FuelOilNodeLP,
                                 &FuelOilDemand::fuel_oil_node>
{
public:
  using CarrierBase = CarrierFailDemandLP<FuelOilDemand,
                                          FuelOilNodeLP,
                                          &FuelOilDemand::fuel_oil_node>;
  using CarrierBase::CarrierBase;

  [[nodiscard]] constexpr auto&& fuel_oil_demand(this auto&& self) noexcept
  {
    return self.object();
  }
};

static_assert(FuelOilDemandLP::Element::class_name
                  == LPClassName {"FuelOilDemand"},
              "FuelOilDemand::class_name must remain \"FuelOilDemand\"");

}  // namespace gtopt
