/**
 * @file      diesel_route.hpp
 * @brief     Diesel transport route between two diesel nodes
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A ``DieselRoute`` moves diesel from ``diesel_node_a`` to
 * ``diesel_node_b``: a truck route, a pipeline, coastal shipping or a
 * terminal loading rack.  One ``flow`` column per block [m³/h] in
 * ``[fmin, fmax]``, priced at ``cost`` [$/m³] (freight), delivering
 * ``efficiency × flow`` at the end node.  Transport law: simple
 * transport (capacity, cost, efficiency) — see ``transport_law.hpp``.
 *
 * A truck route's rate is ``trucks × truck_size / round_trip_hours``;
 * a fleet shared by several routes, or a road shared by them, is a
 * PAMPL user constraint over ``diesel_route(...).flow``.
 *
 * ### JSON example
 * ```json
 * {"uid": 1, "name": "ter_coy", "type": "truck",
 *  "diesel_node_a": "terminal", "diesel_node_b": "coyhaique",
 *  "fmax": 5.0, "cost": 40}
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
 * @struct DieselRoute
 * @brief Directed diesel transfer with a rate window and a freight cost.
 */
struct DieselRoute
{
  static constexpr LPClassName class_name {"DieselRoute"};
  /// Carrier of both end nodes (checked against the node type).
  static constexpr Carrier carrier = Carrier::Diesel;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Operational status (default: active)
  OptName type {};  ///< "truck", "pipeline", "ship", "rack", …

  SingleId diesel_node_a {unknown_uid};  ///< Origin ``DieselNode``
  SingleId diesel_node_b {unknown_uid};  ///< Destination ``DieselNode``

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
