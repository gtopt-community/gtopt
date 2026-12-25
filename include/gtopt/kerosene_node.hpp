/**
 * @file      kerosene_node.hpp
 * @brief     Kerosene-carrier balance node
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Concrete instantiation of the generic ``Node<>`` template for the
 * kerosene (parafina) carrier.  Unit: the m³ of kerosene at 15 °C.
 * The balance row of a node sums rates in m³/h; its dual is the
 * value of the fuel at that node and block [$ / m³].
 *
 * A thermal-use fuel (an internal design note): one node per
 * region, fed by ``KeroseneSupply`` (price, optional cap), drawn by
 * ``KeroseneDemand`` (elastic or fail-priced) and by the heating
 * technologies (``CarrierConverter`` kerosene → thermal).  No tanks,
 * routes or yards.
 */

#pragma once

#include <gtopt/lp_class_name.hpp>
#include <gtopt/node.hpp>

namespace gtopt
{

/// Kerosene-carrier balance node [m³/h].
struct KeroseneNode : Node<Carrier::Kerosene>
{
  static constexpr LPClassName class_name {"KeroseneNode"};
};

}  // namespace gtopt
