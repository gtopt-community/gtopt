/**
 * @file      flowgate.hpp
 * @brief     Flowgate: limits on the signed sum of several line flows
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A `Flowgate` is a group of lines whose flows are limited together, for
 * example the circuits of one corridor or a transfer limit between two
 * areas set by a stability study:
 *
 *     min_flow <= sum_l coefficient_l * flow_l <= max_flow      [MW]
 *
 * It is the NERC "flowgate" (a set of monitored facilities with one
 * limit), the PLEXOS and PSS/E "interface" and the MATPOWER `if` limits.
 * The name `Flowgate` is used because "interface" already means the
 * software interface everywhere in this code base.
 *
 * Differences with related data:
 *  - `Line.security_limit_ab` / `_ba` limit ONE line;
 *  - `Contingency` limits each monitored line after an outage;
 *  - a `UserConstraint` can write the same row, but its lines, limits and
 *    direction are then hidden in an expression.
 *
 * ### JSON Example
 * ```json
 * {
 *   "flowgate_array": [
 *     {"uid": 1, "name": "Changos_Kimal", "lines": ["C1", "C2"],
 *      "min_flow": -980, "max_flow": 980},
 *     {"uid": 2, "name": "North_import", "lines": ["L1", "L2"],
 *      "coefficients": [1, -1], "max_flow": 400}
 *   ]
 * }
 * ```
 *
 * @see FlowgateLP for the LP row
 */

#pragma once

#include <gtopt/field_sched.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>

namespace gtopt
{

/**
 * @struct Flowgate
 * @brief Joint limits on the flows of a group of lines
 *
 * The flow of a line is the value of `line('X').flow` in PAMPL: positive
 * from `bus_a` to `bus_b`.  A line that is out of service in a stage
 * counts as 0.  Without a network (`use_single_bus`) there are no line
 * flows and the flowgates are not applied.
 */
struct Flowgate
{
  /// Canonical class name used in LP row labels and outputs.
  static constexpr LPClassName class_name {"Flowgate"};

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)
  OptName description {};  ///< Optional free-text description

  Array<SingleId> lines {};  ///< Member lines (uid or name)
  /// Coefficient of each line, in the order of `lines`: the sign gives the
  /// direction (-1 = the flow from `bus_b` to `bus_a` counts as positive).
  /// Empty: 1 for every line.
  Array<Real> coefficients {};

  /// Lower limit of the flowgate flow [MW]; negative for a limit in the
  /// reverse direction.  Unset: no lower limit.
  OptTBRealFieldSched min_flow {};
  /// Upper limit of the flowgate flow [MW].  Unset: no upper limit.
  OptTBRealFieldSched max_flow {};

  /// Cost of a flow outside the limits [$/MWh].  Unset: hard limits.
  OptReal penalty {};
  /// "hard" | "soft" (#1104).  Unset: soft when `penalty` > 0.
  OptName penalty_mode {};
};

}  // namespace gtopt
