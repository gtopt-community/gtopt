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
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/planning.hpp>
#include <gtopt/validation/check_registry.hpp>
#include <gtopt/validation/check_runner.hpp>
#include <gtopt/validation/diagnostic.hpp>

namespace gtopt
{

/// `planning_work_size` below which `validate_planning` stays serial:
/// its checks take ~2 ms on a CEN 2-year case, less than the pool
/// start-up; the families only pay off on very large systems.
inline constexpr std::size_t kValidateMinParallelSize = 20000;

/// A check family over a Planning (see `validation/check_registry.hpp`).
using PlanningCheckFamily = CheckFamily<Planning>;
/// The registry of `validate_planning`'s check families.
using PlanningCheckRegistry = CheckRegistry<Planning>;

/**
 * @brief The check families of `validate_planning`, in output order
 *
 * Family names are the `check_<name>` functions they wrap (e.g.
 * `referential_integrity`, `ranges`, `scenario_probabilities`); the
 * name is stamped on every finding (`DiagnosticMeta::family`).
 * `scenario_probabilities` is exclusive (it may rescale the scenario
 * probabilities in place), so the families after it see the rescaled
 * values, exactly as in the serial order.
 */
[[nodiscard]] const PlanningCheckRegistry& planning_check_registry();

/// Size of @p planning for the parallel threshold (elements +
/// blocks + scenario-stages).
[[nodiscard]] std::size_t planning_work_size(const Planning& planning) noexcept;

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
 *   6. Line routes (map metadata): every `Line.waypoints` vertex a
 *      valid WGS84 position, `kind` point|tower, `attachment` and
 *      `structure_height` >= 0 (errors); attachment above the structure
 *      and DLR span azimuth vs route-tower bearing > 5 deg (warnings).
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
 * @brief `validate_planning` with an explicit thread count
 *
 * @param threads 0 = the pool's physical-core target, 1 = serial (the
 *                historical path), N = at most N workers.  The result is
 *                identical for every value.  The one-argument overload
 *                takes `sanity_options.validation_threads`.
 * @param report  optional: per-family timings and the threads used
 * @param min_parallel_size  `planning_work_size` below which the run
 *                stays serial (tests pass 0 to force the parallel path)
 */
/**
 * @brief Parse @p json_bytes as a planning and validate it
 *
 * The fuzz-friendly entry point: no file is read (neither the bound
 * check nor any input table), no exception escapes for bad input — a
 * parse failure is returned as one error ("Invalid planning JSON: ...").
 * @param threads as in `validate_planning`; the result does not depend
 *                on it
 * @param min_parallel_size as in `validate_planning`
 */
[[nodiscard]] ValidationResult validate_planning_bytes(
    std::string_view json_bytes,
    int threads = 1,
    std::size_t min_parallel_size = kValidateMinParallelSize);

[[nodiscard]] ValidationResult validate_planning(
    Planning& planning,
    int threads,
    CheckRunReport* report = nullptr,
    std::size_t min_parallel_size = kValidateMinParallelSize);

/// Per-phase wetness indices of `sddp_options.aperture_order = auto`.
struct ApertureWetOrders
{
  /// (phase uid, index over its `Phase.apertures`): rank r — wettest
  /// first — is the entry `apertures[index[r]]`.  Only phases whose
  /// ranking differs from the list order are named.
  std::vector<std::pair<Uid, std::vector<std::size_t>>> orders {};
  /// (phase uid, inflow energy of each entry of its `Phase.apertures`,
  /// parallel to the list): every ranked phase with a wetness spread,
  /// for `aperture_selection_mode = strata`.
  std::vector<std::pair<Uid, std::vector<double>>> energies {};
  /// Phases (with a list of 2+ entries) whose apertures could be scored.
  std::size_t ranked {0};
  /// Why a phase (or every phase) could not be ranked; it keeps its list
  /// order.
  std::vector<std::string> unverifiable {};
};

/**
 * @brief The `aperture_order = auto` wetness index of every phase
 *
 * Under `method = sddp | cascade` and `sddp_options.aperture_order =
 * auto` (default), each active phase with its own `Phase.apertures`
 * (2+ entries) is ranked wettest → driest by the per-phase inflow energy
 * of each aperture — the measure of the `aperture_order_check` safeguard
 * (Σ duration × `Flow.discharge` of the aperture's source scenario over
 * the phase's blocks; inline arrays, `scenario`-column tables and the
 * `aperture_directory` data).  Equal energies go by ascending aperture
 * uid (`aperture_wet_order`).  A phase without wetness spread, or one
 * that cannot be scored, keeps its list order.  Nothing is reordered:
 * the result is an index the caller installs on the `PhaseLP`s
 * (`SimulationLP::set_aperture_wet_orders`).  Empty for `given`, for
 * other methods, and when nothing changes.
 */
[[nodiscard]] ApertureWetOrders compute_aperture_wet_orders(
    const Planning& planning);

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
 *     `bound_rule` with a reserve level;
 *   - under `method = sddp | cascade`, FlowRight / VolumeRight
 *     `bound_rule`s on the `reservoir_volume` axis: `update_lp` sets
 *     those bounds from the stage-start volume, which the Benders cuts
 *     never see, so LB > UB may appear (`state_bound_rule_check`).
 *
 * Thresholds come from `planning.options.sanity_options`.  Only inline
 * values are inspected (file-backed schedules are skipped).  Called by
 * `validate_planning()`; exposed for tests.
 */
void check_model_sanity(ValidationResult& result, const Planning& planning);

/// Number of independent categories of `check_model_sanity`.
inline constexpr std::size_t kModelSanityParts = 8;

/// One category of `check_model_sanity` (0 .. kModelSanityParts-1, in
/// output order): reward vs fail cost, reward vs coupled penalty,
/// profiles, zero-capacity units, negative pmin, line impedance, reserve
/// levels, state bound rules.  Running the parts in order is
/// `check_model_sanity`.
void check_model_sanity_part(ValidationResult& result,
                             const Planning& planning,
                             std::size_t part);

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
 * file, so `gtopt_main` runs it (in `check_input_data`) right after that
 * step and before any LP is built (also under `--lp-only`).
 *
 * @return the number of bound inversions found (0 when `off`); the
 *         error / warning lines in `result` are capped, this count is not.
 */
std::size_t check_bound_consistency(ValidationResult& result,
                                    const Planning& planning);

/// `check_bound_consistency` with an explicit thread count (0 = auto,
/// 1 = serial); the findings and their order do not depend on it.  The
/// scans run per (element class, element range) on the validation pool
/// and the input tables are read concurrently, each once.
std::size_t check_bound_consistency(
    ValidationResult& result,
    const Planning& planning,
    int threads,
    std::size_t min_parallel_size = kDefaultMinParallelSize);

/// The input checks that read the tables: `check_bound_consistency` and
/// `check_input_values` (validation/input_values.hpp), each table read
/// once.  `gtopt_main` runs it when `input_directory` is final, before any
/// LP is built, also under `--check-options`.
/// @return the number of bound inversions found.
std::size_t check_input_data(ValidationResult& result,
                             const Planning& planning);

}  // namespace gtopt
