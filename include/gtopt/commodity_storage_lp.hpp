/**
 * @file      commodity_storage_lp.hpp
 * @brief     LP wrapper for the ``CommodityStorage`` element
 * @date      Fri Dec  4 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Peer of ``BatteryLP`` / ``ThermalStorageLP`` / ``ReservoirLP`` on
 * the ``StorageLP<>`` framework.  Identical LP shape: one ``finp``
 * column per (scenario, stage, block) for charging, one ``fout``
 * column for discharging, one ``energy`` column for SoC, and the
 * standard energy-balance row.  All differences are semantic:
 *   * Energy is the commodity's rate unit × hours.
 *   * The carrier-side reference (``CommodityStorage.commodity_node``)
 *     resolves against ``CommodityNode``, not ``Bus``.
 *
 * @see commodity_storage.hpp   data struct
 * @see battery_lp.hpp         peer electric storage
 */

#pragma once

#include <gtopt/carrier_storage_lp.hpp>
#include <gtopt/commodity_storage.hpp>

namespace gtopt
{
class CommodityNodeLP;
using CommodityStorageLPId = ObjectId<class CommodityStorageLP>;
using CommodityStorageLPSId = ObjectSingleId<class CommodityStorageLP>;

/**
 * @class CommodityStorageLP
 * @brief LP representation of a commodity storage element.
 *
 * All numerical accounting is inherited from ``StorageLP<>``; the
 * charge / discharge columns and the ``CommodityNode`` coupling from
 * ``CarrierStorageLP`` (carrier_storage_lp.hpp).
 */
class CommodityStorageLP
    : public CarrierStorageLP<CommodityStorage,
                              CommodityNodeLP,
                              &CommodityStorage::commodity_node,
                              storage_state_defaults::commodity_storage>
{
public:
  using CarrierBase =
      CarrierStorageLP<CommodityStorage,
                       CommodityNodeLP,
                       &CommodityStorage::commodity_node,
                       storage_state_defaults::commodity_storage>;
  using CarrierBase::CarrierBase;

  /// Access the underlying ``CommodityStorage`` object.
  [[nodiscard]] constexpr auto&& commodity_storage(this auto&& self) noexcept
  {
    return self.object();
  }
};

static_assert(CommodityStorageLP::Element::class_name
                  == LPClassName {"CommodityStorage"},
              "CommodityStorage::class_name must remain \"CommodityStorage\"");

}  // namespace gtopt
