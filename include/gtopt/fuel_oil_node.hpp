/**
 * @file      fuel_oil_node.hpp
 * @brief     Fuel-oil-carrier balance node (refinery, port, plant)
 * @date      Sun Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Concrete instantiation of the generic ``Node<>`` template for the
 * fuel oil N°6 carrier.  The unit is the **m³ of fuel oil**: the
 * balance row of a node sums rates in m³/h, and its dual is the value
 * of fuel oil at that node and block [$ / m³] — the price plus
 * freight while supply keeps up, the opportunity cost of the stock
 * when tanks, routes or arrivals bind.
 *
 * Topology of a fuel-oil supply chain:
 *   FuelOilSupply (refinery, imports, ships) → FuelOilNode (refinery /
 *   port) ⇄ FuelOilTank (heated); FuelOilNode → FuelOilRoute (heated
 *   tanker truck, ship, pipeline) → FuelOilNode (plant) ⇄ FuelOilTank;
 *   FuelOilGeneratorLink draws the linked generator's fuel;
 *   FuelOilDemand takes the non-power offtake.
 *
 * Type-safe: a reference to a ``FuelOilNode`` is resolved only against
 * ``fuel_oil_node_array``; it can never land on a diesel node, a gas
 * node, an LNG tank, a hydrogen node or an electric bus.  Fuel oil
 * cannot share tanks (heated storage), trucks (heated / dedicated
 * tankers) or burners (a unit is configured for one fuel) with diesel,
 * so it is a separate carrier, never a fuel-type tag on diesel
 * (an internal design note §0, §2).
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
 * @struct FuelOilNode
 * @brief Carrier-tagged balance node for fuel-oil flows [m³/h].
 */
struct FuelOilNode : Node<Carrier::FuelOil>
{
  static constexpr LPClassName class_name {"FuelOilNode"};
};

}  // namespace gtopt
