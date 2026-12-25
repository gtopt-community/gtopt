/**
 * @file      coal_node.hpp
 * @brief     Coal-carrier balance node (port, stockyard, plant) of one grade
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Concrete instantiation of the generic ``Node<>`` template for the
 * coal carrier.  The unit is the **tonne of coal**: the balance row of
 * a node sums rates in t/h, and its dual is the value of that coal at
 * the node and block [$ / t] — price plus freight while supply keeps
 * up, the opportunity cost of the stock when stockpiles, conveyors or
 * ship arrivals bind.
 *
 * **Grades.**  A node holds one grade (``grade`` → ``CoalGrade``:
 * heating value, sulfur, emission factors per t).  Two grades at one
 * place are two nodes (``port_bituminous``, ``port_subbituminous``),
 * each with its own stockpile, supply and route; grades never mix on
 * the way and blend only at the burner (``CoalGeneratorLink.blend``).
 * A node without a grade is plain coal in tonnes (the generator's
 * fuel curve then reads t/MWh).
 *
 * Topology of a coal supply chain:
 *   CoalSupply (ship arrivals, rail) → CoalNode (port) ⇄ CoalStockpile
 *   CoalNode → CoalRoute (conveyor, rail, truck) → CoalNode (plant)
 *   CoalNode (plant) ⇄ CoalStockpile;  CoalGeneratorLink burns it;
 *   CoalDemand takes the non-power offtake (cement, industry).
 *
 * Type-safe: a reference to a ``CoalNode`` is resolved only against
 * ``coal_node_array``; it can never land on a diesel node, a gas node,
 * an LNG terminal or an electric bus.
 *
 * @see node.hpp        generic template
 * @see coal_grade.hpp  grade data
 */

#pragma once

#include <gtopt/lp_class_name.hpp>
#include <gtopt/node.hpp>
#include <gtopt/single_id.hpp>

namespace gtopt
{

/**
 * @struct CoalNode
 * @brief Carrier-tagged balance node for coal flows of one grade [t/h].
 */
struct CoalNode : Node<Carrier::Coal>
{
  static constexpr LPClassName class_name {"CoalNode"};

  /// The ``CoalGrade`` held at this node (uid or name).  Unset = plain
  /// coal in tonnes, no heating value.
  OptSingleId grade {};
};

}  // namespace gtopt
