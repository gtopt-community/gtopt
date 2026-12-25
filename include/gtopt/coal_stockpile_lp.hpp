/**
 * @file      coal_stockpile_lp.hpp
 * @brief     LP wrapper for the ``CoalStockpile`` element
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Coal instantiation of ``CarrierStorageLP`` (``StorageLP`` base):
 * ``finp`` / ``fout`` [t/h] stamped −/+ into the ``CoalNode``
 * balance, the stock ``energy`` [t] in the storage balance.
 */

#pragma once

#include <gtopt/carrier_storage_lp.hpp>
#include <gtopt/coal_stockpile.hpp>

namespace gtopt
{
class CoalNodeLP;
using CoalStockpileLPId = ObjectId<class CoalStockpileLP>;
using CoalStockpileLPSId = ObjectSingleId<class CoalStockpileLP>;

class CoalStockpileLP
    : public CarrierStorageLP<CoalStockpile,
                              CoalNodeLP,
                              &CoalStockpile::coal_node,
                              storage_state_defaults::coal_stockpile>
{
public:
  using CarrierBase = CarrierStorageLP<CoalStockpile,
                                       CoalNodeLP,
                                       &CoalStockpile::coal_node,
                                       storage_state_defaults::coal_stockpile>;
  using CarrierBase::CarrierBase;

  [[nodiscard]] constexpr auto&& coal_stockpile(this auto&& self) noexcept
  {
    return self.object();
  }
};

static_assert(CoalStockpileLP::Element::class_name
                  == LPClassName {"CoalStockpile"},
              "CoalStockpile::class_name must remain \"CoalStockpile\"");

}  // namespace gtopt
