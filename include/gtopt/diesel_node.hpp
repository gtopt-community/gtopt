/**
 * @file      diesel_node.hpp
 * @brief     Diesel-carrier balance node (terminal, hub, plant)
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Concrete instantiation of the generic ``Node<>`` template for the
 * diesel carrier.  The unit is the **m³ of diesel** (at 15 °C): the
 * balance row of a node sums rates in m³/h, and its dual is the value
 * of diesel at that node and block [$ / m³] — the price plus freight
 * while supply keeps up, the opportunity cost of the stock when tanks,
 * routes or arrivals bind.
 *
 * Topology of a diesel supply chain:
 *   DieselSupply (ships, imports) → DieselNode (terminal) ⇄ DieselTank
 *   DieselNode → DieselRoute (truck, pipeline) → DieselNode (plant)
 *   DieselNode (plant) ⇄ DieselTank;  DieselGeneratorLink draws the
 *   linked generator's fuel;  DieselDemand takes the non-power offtake.
 *
 * Type-safe: a reference to a ``DieselNode`` is resolved only against
 * ``diesel_node_array``; it can never land on a gas node, an LNG tank,
 * a hydrogen node or an electric bus.
 *
 * @see node.hpp     generic template
 * @see carrier.hpp  carrier enum
 */

#pragma once

#include <gtopt/lp_class_name.hpp>
#include <gtopt/node.hpp>

namespace gtopt
{

/**
 * @struct DieselNode
 * @brief Carrier-tagged balance node for diesel flows [m³/h].
 */
struct DieselNode : Node<Carrier::Diesel>
{
  static constexpr LPClassName class_name {"DieselNode"};
};

}  // namespace gtopt
