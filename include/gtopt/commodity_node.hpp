/**
 * @file      commodity_node.hpp
 * @brief     Balance node of a generic energy commodity
 * @date      Fri Dec  4 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A ``CommodityNode`` is the balance node of one commodity of
 * ``Carrier::Commodity``: a fuel (crude oil, diesel, coal, uranium,
 * the water of a hydro plant in energy units) or an energy service
 * (residential heat, lighting, passenger transport), as in the
 * OSeMOSYS / TIMES ``FUEL`` / ``COMMODITY`` sets.  The unit is the
 * case's: every flow into the node is a rate (e.g. PJ/year), every
 * energy a rate times hours.  Attached elements:
 *
 *   * ``CarrierProcess``   — technologies with input / output ratios
 *   * ``CommodityDemand``  — exogenous withdrawals (per-block load and
 *                            per-stage energy targets)
 *   * ``CommodityStorage`` — a store of the commodity
 *   * ``CarrierConverter`` — one-input / one-output conversion
 *
 * Different commodities are different nodes; they never mix except
 * through a process or a converter.
 */

#pragma once

#include <gtopt/lp_class_name.hpp>
#include <gtopt/node.hpp>

namespace gtopt
{

/**
 * @struct CommodityNode
 * @brief Balance node of one generic energy commodity
 */
struct CommodityNode : Node<Carrier::Commodity>
{
  /// Canonical class-name used in LP row labels and PAMPL element
  /// resolution.  Matches the JSON ``commodity_node_array`` entry name.
  static constexpr LPClassName class_name {"CommodityNode"};

  /// Optional tag (e.g. "fuel", "service", "electricity").
  OptName type {};
};

}  // namespace gtopt
