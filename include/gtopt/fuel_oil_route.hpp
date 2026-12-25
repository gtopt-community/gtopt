/**
 * @file      fuel_oil_route.hpp
 * @brief     Fuel-oil transport route between two fuel-oil nodes
 * @date      Sun Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A ``FuelOilRoute`` moves fuel oil from ``fuel_oil_node_a`` to
 * ``fuel_oil_node_b``: a heated tanker truck route, coastal shipping
 * or a pipeline.  One ``flow`` column per block [m³/h] in
 * ``[fmin, fmax]``, priced at ``cost`` [$/m³] (freight), delivering
 * ``efficiency × flow`` at the end node.  Transport law: simple
 * transport (capacity, cost, efficiency) — see ``transport_law.hpp``.
 *
 * A tanker fleet shared by several routes, or a road shared by them,
 * is a PAMPL user constraint over ``fuel_oil_route(...).flow``.
 *
 * ### JSON example
 * ```json
 * {"uid": 1, "name": "ref_term", "type": "pipeline",
 *  "fuel_oil_node_a": "refinery", "fuel_oil_node_b": "terminal",
 *  "fmax": 20.0, "cost": 8}
 * ```
 */

#pragma once

#include <gtopt/carrier.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>
#include <gtopt/single_id.hpp>

namespace gtopt
{

/**
 * @struct FuelOilRoute
 * @brief Directed fuel-oil transfer with a rate window and a freight cost.
 */
struct FuelOilRoute
{
  static constexpr LPClassName class_name {"FuelOilRoute"};
  /// Carrier of both end nodes (checked against the node type).
  static constexpr Carrier carrier = Carrier::FuelOil;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Operational status (default: active)
  OptName type {};  ///< "truck", "pipeline", "ship", …

  SingleId fuel_oil_node_a {unknown_uid};  ///< Origin ``FuelOilNode``
  SingleId fuel_oil_node_b {unknown_uid};  ///< Destination ``FuelOilNode``

  OptTBRealFieldSched fmin {};  ///< Minimum flow [m³/h] (default 0)
  OptTBRealFieldSched fmax {};  ///< Maximum flow [m³/h] (default unbounded)
  OptTBRealFieldSched cost {};  ///< Freight cost [$/m³] (default 0)
  OptTBRealFieldSched efficiency {};  ///< Delivered / sent [p.u.]
                                      ///< (default 1)

  // ── Capacity expansion (flow capacity, m³/h) ──────────────────────
  OptTRealFieldSched capacity {};  ///< Installed flow capacity [m³/h]
  OptTRealFieldSched expcap {};  ///< Capacity per expansion module
  OptTRealFieldSched expmod {};  ///< Maximum number of modules
  OptTRealFieldSched capmax {};  ///< Absolute maximum capacity
  OptTRealFieldSched annual_capcost {};  ///< Annualised cost [$/(m³/h)-year]
  OptTRealFieldSched annual_derating {};  ///< Annual derating factor
  OptBool integer_expmod {};  ///< Integer-constrain the modules
};

}  // namespace gtopt
