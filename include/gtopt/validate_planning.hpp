/**
 * @file      validate_planning.hpp
 * @brief     Semantic validation of a parsed Planning object
 * @date      Wed Mar 19 00:00:00 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Provides `validate_planning()`, which checks referential integrity,
 * range constraints, and structural completeness of a Planning object
 * after JSON parsing but before LP construction.
 */

#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include <gtopt/planning.hpp>

namespace gtopt
{

/**
 * @brief Result of semantic validation
 *
 * Contains separate lists of errors (fatal) and warnings (non-fatal).
 * When `errors` is non-empty the caller should abort LP construction.
 */
struct ValidationResult
{
  std::vector<std::string> errors {};
  std::vector<std::string> warnings {};

  [[nodiscard]] constexpr bool ok() const noexcept { return errors.empty(); }
};

/**
 * @brief Validate a Planning object for semantic correctness
 *
 * Checks performed:
 *   1. Referential integrity: cross-references between components
 *      (generator.bus, demand.bus, line.bus_a/bus_b, turbine.waterway,
 *      turbine.generator, flow.junction, waterway.junction_a/junction_b,
 *      converter.battery/generator/demand, reservoir.junction)
 *   2. Range checks: block duration > 0, stage count_block > 0 and
 *      first_block/count_block inside block_array,
 *      generator capacity non-negative
 *   3. Completeness: at least one bus, block, and stage
 *   4. Probability checks: scenario probability_factor values per scene
 *      should sum to 1.0; controlled by `probability_check` option.
 *   5. Model-sanity warnings (see `check_model_sanity`).
 *
 * All issues are collected (not short-circuited) so the user sees every
 * problem in a single run.
 *
 * When `probability_check` is `rescale` (default), probabilities that do
 * not sum to 1.0 are normalized in-place (hence the non-const reference).
 *
 * @param planning The parsed and merged Planning object (may be mutated
 *                 if probability rescaling is enabled)
 * @return ValidationResult with all errors and warnings
 */
[[nodiscard]] ValidationResult validate_planning(Planning& planning);

/**
 * @brief Data-quality (sanity) warnings — never errors
 *
 * Flags data that is legal but almost certainly wrong, one summary
 * warning per category (count + top offenders; details at debug level):
 *   - water-right rewards (`FlowRight.uvalue > 0`, `fcost < 0`,
 *     `hydro_use_value`) above the demand fail cost (phantom reward);
 *   - generator / demand / capacity profiles outside [0, 1];
 *   - generators / batteries with pmax = 0 over the whole horizon that
 *     still carry commitment binaries or a pmin > 0;
 *   - line impedance: X/R above a ceiling, reactance above a p.u.
 *     ceiling for its kV, `|X|/V²` far from its kV-class median;
 *   - reservoirs without `emin` whose volume drives an agreement
 *     `bound_rule` with a reserve level.
 *
 * Thresholds come from `planning.options.sanity_options`.  Only inline
 * values are inspected (file-backed schedules are skipped).  Called by
 * `validate_planning()`; exposed for tests.
 */
void check_model_sanity(ValidationResult& result, const Planning& planning);

/**
 * @brief Load-time bound-consistency check
 *
 * Scans the EFFECTIVE per-(stage, block) bounds of every element —
 * scalar, inline and file-backed schedules alike, the files read from
 * `options.input_directory` — for pairs that make the LP infeasible by
 * construction: Generator `pmin > min(capacity, pmax)`, a Commitment
 * floor above the generator pmax on a must-run / fixed-on block, a
 * negative or unreachable `initial_power`, Demand `lmin > lmax`, Line
 * `-tmax_ba > tmax_ab` and inverted `min_* / max_*` ratings, Reservoir /
 * Battery `emin > emax` and a hard `efin` above `emax`, Battery
 * `pmin_* > pmax_*`, Waterway `fmin > fmax`, ReserveProvision
 * `urmin > urmax` / `drmin > drmax`.
 *
 * `sanity_options.bound_check`: under `strict` (default) each inversion
 * is an error (capped at `bound_check_max_lines` lines plus a count),
 * under `warn` a warning, `off` skips the scan.  Feasible-but-suspicious
 * data (pmax above capacity, a commitment that can never start in a
 * block, a must-run unit with pmax = 0, ...) are warnings in both modes.
 *
 * NOT called by `validate_planning()`: the file-backed schedules can
 * only be read once `input_directory` is resolved against the planning
 * file, so `gtopt_main` runs it right after that step and before any
 * LP is built (also under `--lp-only`).
 *
 * @return the number of bound inversions found (0 when `off`); the
 *         error / warning lines in `result` are capped, this count is not.
 */
std::size_t check_bound_consistency(ValidationResult& result,
                                    const Planning& planning);

}  // namespace gtopt
