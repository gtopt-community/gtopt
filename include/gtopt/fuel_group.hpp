/**
 * @file      fuel_group.hpp
 * @brief     FuelGroup: one daily cap on the burn of several fuels
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A `FuelGroup` limits together the fuels that share one supply, for
 * example all the diesel of a system that is delivered by the same trucks
 * and depots while every plant buys at its own price:
 *
 *     Σ_{b∈day} Σ_f coefficient_f · burn_f(b)  ≤  max_offtake_day
 *
 * `burn_f` is `fuel('X').offtake`, in the unit of each fuel.  The
 * coefficients change it to the unit of the group [group unit per fuel
 * unit]: a heat content when the fuels are in tonnes and the group in GJ,
 * a density when they are in m³ and the group in tonnes.
 *
 * Differences with related data:
 *  - `Fuel.max_offtake_day` caps ONE fuel, with the same rows;
 *  - an `EmissionZone` caps tonnes of a pollutant per stage;
 *  - the gas and fuel-oil networks limit supplies and routes, and need
 *    their nodes.
 *
 * ### JSON Example
 * ```json
 * {
 *   "fuel_group_array": [
 *     {"uid": 1, "name": "diesel", "fuels": ["Diesel_A", "Diesel_B"],
 *      "max_offtake_day": 9277}
 *   ]
 * }
 * ```
 *
 * @see FuelGroupLP for the LP rows
 */

#pragma once

#include <gtopt/field_sched.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>

namespace gtopt
{

/**
 * @struct FuelGroup
 * @brief Daily cap on the weighted burn of a group of fuels
 *
 * A fuel that is inactive in a stage, or that no generator burns there,
 * counts as 0.
 */
struct FuelGroup
{
  /// Canonical class name used in LP row labels and outputs.
  static constexpr LPClassName class_name {"FuelGroup"};

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)
  OptName description {};  ///< Optional free-text description

  Array<SingleId> fuels {};  ///< Member fuels (uid or name)
  /// Group units per unit of each fuel, in the order of `fuels`.
  /// Empty: 1 for every fuel (all in the unit of the group).
  Array<Real> coefficients {};

  /// Maximum burn of the group per day [group unit/day], per (stage,
  /// block).  Same rows as `Fuel.max_offtake_day`: one per day of a
  /// chronological stage or of a typical period, the mean day on a stage
  /// of load blocks; a day cut by the stage gets its share of hours and a
  /// day with an unset block gets no row.  Unset: no cap.
  OptTBRealFieldSched max_offtake_day {};

  /// Cost of the burn above `max_offtake_day` [$/group unit], per stage.
  /// Unset or 0: the cap is hard.
  OptTRealFieldSched max_offtake_day_cost {};

  /// Clock hour at which the day starts [h], in [0, 24).  Unset = 0.
  OptReal offtake_day_start_hour {};
};

}  // namespace gtopt
