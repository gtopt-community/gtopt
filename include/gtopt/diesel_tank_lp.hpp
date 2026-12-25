/**
 * @file      diesel_tank_lp.hpp
 * @brief     LP wrapper for the ``DieselTank`` element
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Diesel instantiation of ``CarrierStorageLP`` (``StorageLP`` base):
 * ``finp`` / ``fout`` [m³/h] stamped −/+ into the ``DieselNode``
 * balance, the tank level ``energy`` [m³] in the storage balance.
 */

#pragma once

#include <gtopt/carrier_storage_lp.hpp>
#include <gtopt/diesel_tank.hpp>

namespace gtopt
{
class DieselNodeLP;
using DieselTankLPId = ObjectId<class DieselTankLP>;
using DieselTankLPSId = ObjectSingleId<class DieselTankLP>;

class DieselTankLP
    : public CarrierStorageLP<DieselTank,
                              DieselNodeLP,
                              &DieselTank::diesel_node,
                              storage_state_defaults::diesel_tank>
{
public:
  using CarrierBase = CarrierStorageLP<DieselTank,
                                       DieselNodeLP,
                                       &DieselTank::diesel_node,
                                       storage_state_defaults::diesel_tank>;
  using CarrierBase::CarrierBase;

  [[nodiscard]] constexpr auto&& diesel_tank(this auto&& self) noexcept
  {
    return self.object();
  }
};

static_assert(DieselTankLP::Element::class_name == LPClassName {"DieselTank"},
              "DieselTank::class_name must remain \"DieselTank\"");

}  // namespace gtopt
