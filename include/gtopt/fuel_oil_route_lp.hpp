/**
 * @file      fuel_oil_route_lp.hpp
 * @brief     LP wrapper for the ``FuelOilRoute`` element
 * @date      Sun Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Fuel-oil instantiation of ``CarrierLinkLP`` with the simple-transport
 * law (capacity, freight, efficiency).
 */

#pragma once

#include <type_traits>

#include <gtopt/carrier_link_lp.hpp>
#include <gtopt/fuel_oil_route.hpp>

namespace gtopt
{
class FuelOilNodeLP;
using FuelOilRouteLPId = ObjectId<class FuelOilRouteLP>;
using FuelOilRouteLPSId = ObjectSingleId<class FuelOilRouteLP>;

class FuelOilRouteLP
    : public CarrierLinkLP<FuelOilRoute,
                           FuelOilNodeLP,
                           &FuelOilRoute::fuel_oil_node_a,
                           &FuelOilRoute::fuel_oil_node_b>
{
public:
  using LinkBase = CarrierLinkLP<FuelOilRoute,
                                 FuelOilNodeLP,
                                 &FuelOilRoute::fuel_oil_node_a,
                                 &FuelOilRoute::fuel_oil_node_b>;
  using LinkBase::LinkBase;

  [[nodiscard]] constexpr auto&& fuel_oil_route(this auto&& self) noexcept
  {
    return self.object();
  }
};

static_assert(std::is_same_v<FuelOilRouteLP::Law, SimpleTransport>,
              "fuel oil moves by simple transport");
static_assert(FuelOilRouteLP::Element::class_name
                  == LPClassName {"FuelOilRoute"},
              "FuelOilRoute::class_name must remain \"FuelOilRoute\"");

}  // namespace gtopt
