/**
 * @file      coal_route_lp.hpp
 * @brief     LP wrapper for the ``CoalRoute`` element
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Coal instantiation of ``CarrierLinkLP`` with the simple-transport
 * law (capacity, freight, efficiency).
 */

#pragma once

#include <type_traits>

#include <gtopt/carrier_link_lp.hpp>
#include <gtopt/coal_route.hpp>

namespace gtopt
{
class CoalNodeLP;
using CoalRouteLPId = ObjectId<class CoalRouteLP>;
using CoalRouteLPSId = ObjectSingleId<class CoalRouteLP>;

class CoalRouteLP
    : public CarrierLinkLP<CoalRoute,
                           CoalNodeLP,
                           &CoalRoute::coal_node_a,
                           &CoalRoute::coal_node_b>
{
public:
  using LinkBase = CarrierLinkLP<CoalRoute,
                                 CoalNodeLP,
                                 &CoalRoute::coal_node_a,
                                 &CoalRoute::coal_node_b>;
  using LinkBase::LinkBase;

  [[nodiscard]] constexpr auto&& coal_route(this auto&& self) noexcept
  {
    return self.object();
  }
};

static_assert(std::is_same_v<CoalRouteLP::Law, SimpleTransport>,
              "coal moves by simple transport");
static_assert(CoalRouteLP::Element::class_name == LPClassName {"CoalRoute"},
              "CoalRoute::class_name must remain \"CoalRoute\"");

}  // namespace gtopt
