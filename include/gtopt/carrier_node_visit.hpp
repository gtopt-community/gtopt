/**
 * @file      carrier_node_visit.hpp
 * @brief     Carrier -> balance-node LP type, and a visitor over it
 * @date      Fri Dec  4 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One table for every place that resolves a node from a run-time
 * ``Carrier`` (the endpoints of ``CarrierConverter`` and the input /
 * output flows of ``CarrierProcess``): ``carrier_node_lp<C>`` names
 * the balance-node LP of carrier ``C``, and
 * ``visit_carrier_node(sc, carrier, sid, fn)`` dispatches over the
 * carrier list ``carrier_entries``.  A carrier added to the enum without
 * a node here does not compile (no primary definition of the trait).
 */

#pragma once

#include <cstddef>
#include <format>
#include <stdexcept>
#include <utility>

#include <gtopt/ammonia_node_lp.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/carrier.hpp>
#include <gtopt/coal_node_lp.hpp>
#include <gtopt/commodity_node_lp.hpp>
#include <gtopt/diesel_node_lp.hpp>
#include <gtopt/firewood_node_lp.hpp>
#include <gtopt/fuel_oil_node_lp.hpp>
#include <gtopt/hydrogen_node_lp.hpp>
#include <gtopt/junction_lp.hpp>
#include <gtopt/kerosene_node_lp.hpp>
#include <gtopt/lpg_node_lp.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/thermal_node_lp.hpp>

namespace gtopt
{

/// The balance-node LP element of a carrier (no primary definition).
template<Carrier C>
struct carrier_node_lp;

template<>
struct carrier_node_lp<Carrier::Electric>
{
  using type = BusLP;
};
template<>
struct carrier_node_lp<Carrier::Water>
{
  using type = JunctionLP;
};
template<>
struct carrier_node_lp<Carrier::Hydrogen>
{
  using type = HydrogenNodeLP;
};
template<>
struct carrier_node_lp<Carrier::Thermal>
{
  using type = ThermalNodeLP;
};
template<>
struct carrier_node_lp<Carrier::Ammonia>
{
  using type = AmmoniaNodeLP;
};
template<>
struct carrier_node_lp<Carrier::Diesel>
{
  using type = DieselNodeLP;
};
template<>
struct carrier_node_lp<Carrier::FuelOil>
{
  using type = FuelOilNodeLP;
};
template<>
struct carrier_node_lp<Carrier::Coal>
{
  using type = CoalNodeLP;
};
template<>
struct carrier_node_lp<Carrier::Firewood>
{
  using type = FirewoodNodeLP;
};
template<>
struct carrier_node_lp<Carrier::Lpg>
{
  using type = LpgNodeLP;
};
template<>
struct carrier_node_lp<Carrier::Kerosene>
{
  using type = KeroseneNodeLP;
};
template<>
struct carrier_node_lp<Carrier::Commodity>
{
  using type = CommodityNodeLP;
};

template<Carrier C>
using carrier_node_lp_t = typename carrier_node_lp<C>::type;

namespace detail
{

template<std::size_t I, typename Fn>
decltype(auto) visit_carrier_node_at(const SystemContext& sc,
                                     Carrier carrier,
                                     const SingleId& sid,
                                     Fn&& fn)
{
  constexpr Carrier c = carrier_entries[I].value;
  using NodeLP = carrier_node_lp_t<c>;
  if (carrier == c) {
    return std::forward<Fn>(fn)(
        sc.element<NodeLP>(ObjectSingleId<NodeLP> {sid}));
  }
  if constexpr (I + 1 < carrier_entries.size()) {
    return visit_carrier_node_at<I + 1>(sc, carrier, sid, std::forward<Fn>(fn));
  } else {
    throw std::invalid_argument {
        std::format("unknown carrier {}", std::to_underlying(carrier))};
  }
}

}  // namespace detail

/// Call @p fn with the balance-node LP element of @p carrier named by
/// @p sid.  Every alternative must return the same type.
template<typename Fn>
decltype(auto) visit_carrier_node(const SystemContext& sc,
                                  Carrier carrier,
                                  const SingleId& sid,
                                  Fn&& fn)
{
  return detail::visit_carrier_node_at<0>(
      sc, carrier, sid, std::forward<Fn>(fn));
}

/// True when the node of @p carrier named by @p sid is active in
/// @p stage.
[[nodiscard]] inline bool carrier_node_is_active(const SystemContext& sc,
                                                 Carrier carrier,
                                                 const SingleId& sid,
                                                 const StageLP& stage)
{
  return visit_carrier_node(sc,
                            carrier,
                            sid,
                            [&](const auto& node)
                            { return node.is_active(stage); });
}

/// Balance rows of the node of @p carrier named by @p sid in the
/// (scenario, stage) cell (throws when the node built none there:
/// check `carrier_node_is_active` first).
[[nodiscard]] inline const BIndexHolder<RowIndex>& carrier_node_balance_rows(
    const SystemContext& sc,
    Carrier carrier,
    const SingleId& sid,
    const ScenarioLP& scenario,
    const StageLP& stage)
{
  return visit_carrier_node(
      sc,
      carrier,
      sid,
      [&](const auto& node) -> const BIndexHolder<RowIndex>&
      { return node.balance_rows_at(scenario, stage); });
}

}  // namespace gtopt
