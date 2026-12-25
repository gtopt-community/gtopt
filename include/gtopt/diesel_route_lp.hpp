/**
 * @file      diesel_route_lp.hpp
 * @brief     LP wrapper for the ``DieselRoute`` element
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Diesel instantiation of ``CarrierLinkLP`` with the simple-transport
 * law (capacity, freight, efficiency).
 */

#pragma once

#include <type_traits>

#include <gtopt/carrier_link_lp.hpp>
#include <gtopt/diesel_route.hpp>

namespace gtopt
{
class DieselNodeLP;
using DieselRouteLPId = ObjectId<class DieselRouteLP>;
using DieselRouteLPSId = ObjectSingleId<class DieselRouteLP>;

class DieselRouteLP
    : public CarrierLinkLP<DieselRoute,
                           DieselNodeLP,
                           &DieselRoute::diesel_node_a,
                           &DieselRoute::diesel_node_b>
{
public:
  using LinkBase = CarrierLinkLP<DieselRoute,
                                 DieselNodeLP,
                                 &DieselRoute::diesel_node_a,
                                 &DieselRoute::diesel_node_b>;
  using LinkBase::LinkBase;

  [[nodiscard]] constexpr auto&& diesel_route(this auto&& self) noexcept
  {
    return self.object();
  }
};

static_assert(std::is_same_v<DieselRouteLP::Law, SimpleTransport>,
              "diesel moves by simple transport");
static_assert(DieselRouteLP::Element::class_name == LPClassName {"DieselRoute"},
              "DieselRoute::class_name must remain \"DieselRoute\"");

}  // namespace gtopt
