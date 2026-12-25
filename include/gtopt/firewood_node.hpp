/**
 * @file      firewood_node.hpp
 * @brief     Firewood-carrier balance node
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Concrete instantiation of the generic ``Node<>`` template for the
 * firewood (leña) carrier.  Unit: the tonne of firewood as received, at the
 * reference moisture stated by the case (the heating value per t follows from
 * it: NCV = NCV_dry·(1−w) − 2.443·w MJ/kg, w wet basis; ISO 18125). The balance
 * row of a node sums rates in t/h; its dual is the value of the fuel at that
 * node and block [$ / t].
 *
 * A thermal-use fuel (an internal design note): one node per
 * region, fed by ``FirewoodSupply`` (price, optional cap), drawn by
 * ``FirewoodDemand`` (elastic or fail-priced) and by the heating
 * technologies (``CarrierConverter`` firewood → thermal).  No tanks,
 * routes or yards.
 */

#pragma once

#include <gtopt/lp_class_name.hpp>
#include <gtopt/node.hpp>

namespace gtopt
{

/// Firewood-carrier balance node [t/h].
struct FirewoodNode : Node<Carrier::Firewood>
{
  static constexpr LPClassName class_name {"FirewoodNode"};
};

}  // namespace gtopt
