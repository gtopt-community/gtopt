/**
 * @file      fuel_oil_tank_lp.hpp
 * @brief     LP wrapper for the ``FuelOilTank`` element
 * @date      Sun Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Fuel-oil instantiation of ``CarrierStorageLP`` (``StorageLP`` base):
 * ``finp`` / ``fout`` [m³/h] stamped −/+ into the ``FuelOilNode``
 * balance, the tank level ``energy`` [m³] in the storage balance.
 */

#pragma once

#include <gtopt/carrier_storage_lp.hpp>
#include <gtopt/fuel_oil_tank.hpp>

namespace gtopt
{
class FuelOilNodeLP;
using FuelOilTankLPId = ObjectId<class FuelOilTankLP>;
using FuelOilTankLPSId = ObjectSingleId<class FuelOilTankLP>;

class FuelOilTankLP
    : public CarrierStorageLP<FuelOilTank,
                              FuelOilNodeLP,
                              &FuelOilTank::fuel_oil_node,
                              storage_state_defaults::fuel_oil_tank>
{
public:
  using CarrierBase = CarrierStorageLP<FuelOilTank,
                                       FuelOilNodeLP,
                                       &FuelOilTank::fuel_oil_node,
                                       storage_state_defaults::fuel_oil_tank>;
  using CarrierBase::CarrierBase;

  [[nodiscard]] constexpr auto&& fuel_oil_tank(this auto&& self) noexcept
  {
    return self.object();
  }
};

static_assert(FuelOilTankLP::Element::class_name == LPClassName {"FuelOilTank"},
              "FuelOilTank::class_name must remain \"FuelOilTank\"");

}  // namespace gtopt
