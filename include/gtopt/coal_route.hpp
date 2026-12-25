/**
 * @file      coal_route.hpp
 * @brief     Coal transport route between two coal nodes
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A ``CoalRoute`` moves coal from ``coal_node_a`` to
 * ``coal_node_b``: a conveyor, a rail line, a truck route or coastal
 * shipping; a grade travels between nodes of that grade.  One
 * ``flow`` column per block [t/h] in ``[fmin, fmax]``, priced at ``cost`` [$/t]
 * (freight), delivering
 * ``efficiency × flow`` at the end node.  Transport law: simple
 * transport (capacity, cost, efficiency) — see ``transport_law.hpp``.
 *
 * A conveyor or rail line carrying two grades is two routes (one per
 * grade); their shared capacity Σ_g flow_g ≤ cap is a PAMPL user
 * constraint over ``coal_route(...).flow``, like a truck fleet
 * shared by several routes.
 *
 * ### JSON example
 * ```json
 * {"uid": 1, "name": "port_plant", "type": "conveyor",
 *  "coal_node_a": "port_bit", "coal_node_b": "plant_bit",
 *  "fmax": 800, "cost": 2}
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
 * @struct CoalRoute
 * @brief Directed coal transfer with a rate window and a freight cost.
 */
struct CoalRoute
{
  static constexpr LPClassName class_name {"CoalRoute"};
  /// Carrier of both end nodes (checked against the node type).
  static constexpr Carrier carrier = Carrier::Coal;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Operational status (default: active)
  OptName type {};  ///< "conveyor", "rail", "truck", "ship", …

  SingleId coal_node_a {unknown_uid};  ///< Origin ``CoalNode``
  SingleId coal_node_b {unknown_uid};  ///< Destination ``CoalNode``

  OptTBRealFieldSched fmin {};  ///< Minimum flow [t/h] (default 0)
  OptTBRealFieldSched fmax {};  ///< Maximum flow [t/h] (default unbounded)
  OptTBRealFieldSched cost {};  ///< Freight cost [$/t] (default 0)
  OptTBRealFieldSched efficiency {};  ///< Delivered / sent [p.u.]
                                      ///< (default 1)

  // ── Capacity expansion (flow capacity, t/h) ──────────────────────
  OptTRealFieldSched capacity {};  ///< Installed flow capacity [t/h]
  OptTRealFieldSched expcap {};  ///< Capacity per expansion module
  OptTRealFieldSched expmod {};  ///< Maximum number of modules
  OptTRealFieldSched capmax {};  ///< Absolute maximum capacity
  OptTRealFieldSched annual_capcost {};  ///< Annualised cost [$/(t/h)-year]
  OptTRealFieldSched annual_derating {};  ///< Annual derating factor
  OptBool integer_expmod {};  ///< Integer-constrain the modules
};

}  // namespace gtopt
