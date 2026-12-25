/**
 * @file      lpg_node.hpp
 * @brief     Lpg-carrier balance node
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Concrete instantiation of the generic ``Node<>`` template for the
 * LPG (GLP) carrier.  Unit: the tonne of LPG (propane / butane mix as sold).
 * The balance row of a node sums rates in t/h; its dual is the
 * value of the fuel at that node and block [$ / t].
 *
 * A thermal-use fuel (an internal design note): one node per
 * region, fed by ``LpgSupply`` (price, optional cap), drawn by
 * ``LpgDemand`` (elastic or fail-priced) and by the heating
 * technologies (``CarrierConverter`` lpg → thermal).  No tanks,
 * routes or yards.
 */

#pragma once

#include <gtopt/lp_class_name.hpp>
#include <gtopt/node.hpp>

namespace gtopt
{

/// Lpg-carrier balance node [t/h].
struct LpgNode : Node<Carrier::Lpg>
{
  static constexpr LPClassName class_name {"LpgNode"};
};

}  // namespace gtopt
