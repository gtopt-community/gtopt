/**
 * @file      planning_options.hpp
 * @brief     Global configuration parameters for power system optimization
 * @date      Sun Mar 23 21:39:24 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines the PlanningOptions structure that contains configuration
 * parameters for power system optimization. PlanningOptions include
 * input/output settings, solver parameters, modeling choices, and cost factors.
 *
 * ### JSON Example
 * ```json
 * {
 *   "options": {
 *     "method": "sddp",
 *     "demand_fail_cost": 1000,
 *     "use_kirchhoff": true,
 *     "scale_objective": 1000,
 *     "annual_discount_rate": 0.1,
 *     "output_format": "parquet",
 *     "input_directory": "input",
 *     "sddp_options": {
 *       "cut_sharing_mode": "multicut",
 *       "cut_directory": "cuts",
 *       "api_enabled": true,
 *       "update_lp_skip": 0,
 *       "elastic_mode": "single_cut",
 *       "multi_cut_threshold": 10
 *     }
 *   }
 * }
 * ```
 */

#pragma once

#include <gtopt/cascade_options.hpp>
#include <gtopt/gas_options.hpp>
#include <gtopt/integrity_options.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/model_options.hpp>
#include <gtopt/monolithic_options.hpp>
#include <gtopt/planning_enums.hpp>
#include <gtopt/reserve_market_options.hpp>
#include <gtopt/resource_limits.hpp>
#include <gtopt/sanity_options.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/variable_scale.hpp>

namespace gtopt
{

// ─── PlanningOptions struct ─────────────────────────────────────────────────

/**
 * @brief Global configuration parameters for the optimization model
 *
 * All fields are optional, allowing partial specification and merging across
 * multiple JSON files.  When a field is absent, the solver applies a built-in
 * default (see `PlanningOptionsLP` for the resolved defaults).
 */
struct PlanningOptions
{
  // ── Input settings ─────────────────────────────────────────────────────────
  /** @brief Root directory for external input data files (CSV/Parquet) */
  OptName input_directory {};
  /** @brief Preferred format for reading external files: parquet or csv */
  std::optional<DataFormat> input_format {};

  // ── Model parameters ───────────────────────────────────────────────────────
  //
  // The 11 deprecated top-level ModelOptions-mirror fields
  // (`demand_fail_cost`, `reserve_fail_cost`, `hydro_fail_cost`,
  // `hydro_use_value`, `use_line_losses`, `loss_segments`,
  // `use_kirchhoff`, `use_single_bus`, `kirchhoff_threshold`,
  // `scale_objective`, `scale_theta`) were removed 2026-05-17 per
  // §11.  Migrate any user JSON or C++ struct-literal callers to
  // `options.model_options.*`; the JSON fixtures across the test
  // suite were migrated by `tools/migrate_legacy_options_to_model_options.py`.
  //
  // Why removed: the naming-dialects canonicalize step
  // (`source/json_canonicalize.cpp`) rewrites e.g. `reserve_fail_cost
  // → reserve_shortage_cost` globally; carrying the legacy spellings
  // as canonical fields here made any top-level `options.reserve_fail_cost`
  // JSON entry get rewritten to a key PlanningOptions didn't have,
  // and StrictParsePolicy would reject the result.  Caught by
  // `tools/check_naming_dialects.py` as `alias-shadows-canonical`.

  /** @brief Annual discount rate for multi-stage CAPEX calculations
   * [p.u./year]. Kept at top level — NOT a `ModelOptions` mirror; canonical
   * home is `simulation.annual_discount_rate`. */
  OptReal annual_discount_rate {};

  // ── Output settings ────────────────────────────────────────────────────────
  /** @brief Root directory for output result files */
  OptName output_directory {};
  /** @brief Format for output files: parquet (default) or csv */
  std::optional<DataFormat> output_format {};
  /** @brief Compression codec for Parquet output (default: lz4).
   *  Supported: lz4, snappy, zstd, gzip, uncompressed.  See
   *  `PlanningOptionsLP::default_output_compression` for the
   *  rationale behind the default. */
  std::optional<CompressionCodec> output_compression {};
  /** @brief Round the on-disk value columns to N decimal places before
   *  writing.  Default `7` (see `default_output_round_decimals` in
   *  planning_options_lp.hpp; 1..7 store float32, >= 8 store double) —
   *  keeps the trailing mantissa bits zero so `BYTE_STREAM_SPLIT + zstd`
   *  can compress the value stream 3-5× better.  Set to a non-positive value
   * (`0` or `-1`) to disable rounding and store the full IEEE-754 binary, e.g.
   * when verifying bit-for-bit reproducibility of dispatch outputs. */
  OptInt output_round_decimals {};
  /** @brief Emit the per-block usage-accounting streams (default false).
   *
   *  Output only — the LP is unchanged.  Adds `Generator/usage_on_sol`
   *  (1 when the unit generates, else 0), `Generator/usage_ramp_sol`
   *  (`|p_b − p_{b−1}|` [MW] on chronological stages) and, for units with
   *  a Commitment, `Commitment/usage_pmin_sol` (committed floor [MW]) and
   *  `Commitment/usage_at_pmin_sol` (u when the unit sits at its floor).
   *  The `gtopt_usage` post-processor turns them (plus the standard
   *  generation / reserve / startup / battery streams) into operating
   *  hours, EOH, starts, reserve MW·h and BESS cycles.  See
   *  docs/output-data.md "Usage accounting". */
  OptBool output_usage_metrics {};
  /** @brief Use element UIDs instead of names in output filenames */
  OptBool use_uid_fname {};

  /** @brief Planning solver type: monolithic (default), sddp, or cascade.
   *
   * This is the only supported way to select the solver.
   * Example:
   *
   * ```json
   * { "options": { "method": "cascade" } }
   * ```
   */
  std::optional<MethodType> method {};

  /** @brief How `PlanningLP::create_systems` assembles per-cell SystemLPs.
   *
   * `parallel` (default) dispatches (scene × phase) cells through an
   * `AdaptiveWorkPool`.  `serial` builds cells in-place in the calling
   * thread with no pool / build-buffer / move overhead and is the honest
   * apples-to-apples comparison against the pre-parallel code path.
   * See `BuildMode` for the full contract. */
  std::optional<BuildMode> build_mode {};

  // ── Logging ────────────────────────────────────────────────────────────────
  /** @brief Directory for log and trace files (default: `"logs"`).
   * Used for error LP dumps (both monolithic and SDDP) and SDDP iteration
   * logs. */
  OptName log_directory {};
  /** @brief When true, save LP debug files to the log directory.
   * Monolithic solver: saves one LP file per (scene, phase) after building the
   * model.  SDDP solver: saves one LP file per (iteration, scene, phase) during
   * the forward pass. */
  OptBool lp_debug {};
  /** @brief When true, write an error LP file when a cell is infeasible and
   * keep the col/row name metadata needed to write it — independent of
   * `lp_debug`.  Coordinated with `lp_debug`/`lp_file`: if all are off, no name
   * metadata is generated, compressed, saved or loaded. */
  OptBool lp_error {};
  /** @brief Compression codec for LP debug files.
   *
   * Controls how LP debug files (`lp_debug=true`) are compressed.
   *
   * - not set (default): let `gtopt_compress_lp` decide; falls back to
   *   `zstd` (inline libzstd), then `gzip`, then inline zlib when the script
   *   is not available.
   * - `uncompressed`: never compress; keep plain `.lp` files.
   * - `gzip`, `zstd`, `lz4`, `bzip2`, `xz`: request a specific
   *   codec.  The value is passed as `--codec <codec>` to `gtopt_compress_lp`;
   *   if the script or codec is unavailable the named binary is tried directly,
   *   then `zstd`, then `gzip`, then inline zlib.
   */
  std::optional<CompressionCodec> lp_compression {};
  /** @brief When true, build all scene/phase LP matrices but skip solving.
   * Both the monolithic and SDDP solvers exit immediately after LP matrix
   * assembly — no solving occurs at all.
   * Combine with `lp_debug=true` to save every scene/phase LP file. */
  OptBool lp_only {};

  /** @brief When true, write LP fingerprint JSON to the output directory.
   * The fingerprint captures the structural template of the LP formulation
   * (which types of variables and constraints exist) for regression detection.
   * Output file: `lp_fingerprint_scene_{S}_phase_{P}.json`. */
  OptBool lp_fingerprint {};

  /** @brief When true, write a machine-readable JSON scales sidecar next to
   * every LP file written by `--lp-file` (`<stem>.scales.json`, or
   * `<stem>_scene_S_phase_P.scales.json` when several cells are written).
   * It holds what the model file cannot: the objective scale, the
   * per-block duration / probability / discount / cost_factor weights and
   * the columns and rows whose scale factor is not 1.  See
   * `docs/lp-scales.md`.  `summary` keeps only the header, weights and
   * numerics (a few KB); `full` adds the scaled columns and row scales.
   * Default: none (no sidecar, no extra cost). */
  std::optional<LpScalesLevel> lp_scales {};

  /** @brief Minimum scene UID for selective LP debug saving (inclusive).
   *  When set together with lp_debug=true, only scenes with
   *  uid >= lp_debug_scene_min are saved.  Default: save all. */
  OptInt lp_debug_scene_min {};
  /** @brief Maximum scene UID for selective LP debug saving (inclusive). */
  OptInt lp_debug_scene_max {};
  /** @brief Minimum phase UID for selective LP debug saving (inclusive).
   *  When set together with lp_debug=true, only phases with
   *  uid >= lp_debug_phase_min are saved.  Default: save all. */
  OptInt lp_debug_phase_min {};
  /** @brief Maximum phase UID for selective LP debug saving (inclusive). */
  OptInt lp_debug_phase_max {};

  // Note: solve_timeout is per-solver (sddp_options and monolithic_options)
  // with different defaults: 180s for SDDP, 18000s for monolithic.

  // ── Model options (grouped sub-object) ──────────────────────────────────
  /** @brief Power system model configuration (sub-object).
   *
   * New preferred location for LP-construction options.  Fields here
   * are overridden by the corresponding flat fields in PlanningOptions when
   * both are set (backward compatibility).
   */
  ModelOptions model_options {};

  // ── Monolithic-specific options (grouped sub-object)
  // ────────────────────────
  /** @brief Monolithic solver configuration (sub-object) */
  MonolithicOptions monolithic_options {};

  // ── SDDP-specific options (grouped sub-object) ────────────────────────────
  /** @brief SDDP solver configuration (sub-object) */
  SddpOptions sddp_options {};

  // ── Cascade-specific options (grouped sub-object) ────────────────────────
  /** @brief Cascade solver configuration (sub-object) */
  CascadeOptions cascade_options {};

  // ── LP solver options (grouped sub-object) ────────────────────────────────
  /** @brief LP solver configuration (algorithm, tolerances, threads, etc.)
   *
   * Exposes the full @c SolverOptions struct as a JSON sub-object so that
   * users can set LP solver parameters — including the optional tolerance
   * values — directly in the planning JSON:
   *
   * ```json
   * { "options": { "solver_options": { "algorithm": 3,
   *                                    "optimal_eps": 1e-8,
   *                                    "feasible_eps": 1e-8 } } }
   * ```
   *
   * Individual top-level fields (@c lp_algorithm, @c lp_threads,
   * @c lp_presolve) are still respected for backward compatibility and take
   * precedence over the corresponding @c solver_options sub-fields.
   */
  SolverOptions solver_options {};

  // ── LP build options (grouped sub-object) ──────────────────────────────
  /** @brief LP matrix assembly configuration (epsilon, naming, stats, etc.)
   *
   * Exposes the user-facing @c LpMatrixOptions fields as a JSON
   * sub-object (`json_lp_matrix_options.hpp`; docs/planning-options.md
   * lists them).  The coefficient epsilons (`eps`, `stats_eps`) and the
   * name flags are internal and have no JSON key:
   *
   * ```json
   * { "options": { "lp_matrix_options": { "equilibration_method": "ruiz",
   *                                      "compute_stats": true } } }
   * ```
   */
  LpMatrixOptions lp_matrix_options {};

  /// Network-level gas properties of the gas-network elements
  /// (``options.gas_options``).
  GasOptions gas_options {};

  /// Market-wide engine options of the reserve auctions
  /// (``options.reserve_market_options``).
  ReserveMarketOptions reserve_market_options {};

  // ── Data-quality (sanity) warnings ─────────────────────────────────────────
  /** @brief Thresholds of the model-sanity warnings emitted by
   * `validate_planning()` (phantom rewards, profiles outside [0, 1],
   * zero-capacity committed units, implausible line impedance, agreement
   * reserve levels without a reservoir floor).  Warnings only.
   *
   * ```json
   * { "options": { "sanity_options": { "line_xr_max": 200 } } }
   * ```
   */
  SanityOptions sanity_options {};

  // ── Resource limits ─────────────────────────────────────────────────────
  /** @brief Opt-in size limits for services running untrusted cases
   * (simulation size, per-LP rows / columns / non-zeros, input file
   * size).  All unset by default = unlimited.  See resource_limits.hpp.
   *
   * ```json
   * { "options": { "resource_limits": { "max_lp_rows": 5000000 } } }
   * ```
   */
  ResourceLimits resource_limits {};

  // ── Run integrity (manifest, fingerprint level, deterministic) ─────────────
  /** @brief Opt-in integrity records: the per-run input manifest
   * (`gtopt_manifest.json`), the LP fingerprint level and the
   * deterministic re-run mode.  See docs/design/integrity.md.
   *
   * @code{.json}
   * { "options": { "integrity_options": { "manifest": true } } }
   * @endcode
   */
  IntegrityOptions integrity_options {};

  // ── Variable scaling ──────────────────────────────────────────────────────
  /** @brief Per-class/variable LP scale overrides.
   *
   * Provides a uniform, extensible mechanism for defining LP variable scale
   * factors via JSON.  Each entry maps a (class, variable, optional UID)
   * triple to a scale factor where `physical = LP × scale`.
   *
   * Per-element fields (`Battery::energy_scale`, `Reservoir::energy_scale`)
   * and global options (`scale_theta`) take precedence over entries here.
   *
   * ### JSON Example
   * ```json
   * {
   *   "options": {
   *     "variable_scales": [
   *       {"class_name": "Bus",       "variable": "theta",   "uid": -1,
   *        "scale": 0.001},
   *       {"class_name": "Reservoir",  "variable": "energy",  "uid": -1,
   *        "scale": 1000.0},
   *       {"class_name": "Battery",    "variable": "energy",  "uid": 1,
   *        "scale": 10.0}
   *     ]
   *   }
   * }
   * ```
   */
  Array<VariableScale> variable_scales {};

  /// Controls error handling for user constraint resolution.
  /// - `normal`: warn and skip unresolved references
  /// - `strict` (default): fail on any unresolved reference
  std::optional<ConstraintMode> constraint_mode {};

  /** @brief Which output fields `OutputContext` should emit.
   *
   * `OutputSelection` = bitmask over `OutputFlags`
   * (solution / dual / reduced_cost) plus an optional per-atom
   * allow-list of element-class `cname`s.  When unset, the solver
   * emits `all` (primal, dual, and reduced cost across every
   * element class) so that downstream tools — notably
   * `gtopt_marginal_units` — can identify the marginal unit per
   * (bus, scene, stage, block) from column reduced costs without
   * re-running the LP.
   *
   * CLI form: `--write-out solution,dual,rc:Generator,Line`.
   * JSON form: `"write_out": "sol,dual,rc:Generator,Line"`.
   * Parsed via `parse_output_selection()`. */
  std::optional<OutputSelection> write_out {};

  void merge(PlanningOptions&& opts)
  {
    // Merge input-related options (always moving string values)
    merge_opt(input_directory, std::move(opts.input_directory));
    merge_opt(input_format, opts.input_format);

    // Legacy ModelOptions-mirror merge_opt calls removed 2026-05-17
    // alongside the field deletion.  The nested `model_options.merge(...)`
    // call below handles all model-parameter merging.

    // Merge output-related options (always moving string values)
    merge_opt(output_directory, std::move(opts.output_directory));
    merge_opt(output_format, opts.output_format);
    merge_opt(output_compression, opts.output_compression);
    merge_opt(output_round_decimals, opts.output_round_decimals);
    merge_opt(output_usage_metrics, opts.output_usage_metrics);

    merge_opt(use_uid_fname, opts.use_uid_fname);
    merge_opt(annual_discount_rate, opts.annual_discount_rate);

    // Merge solver settings
    merge_opt(method, opts.method);
    merge_opt(build_mode, opts.build_mode);
    merge_opt(log_directory, std::move(opts.log_directory));
    merge_opt(lp_debug, opts.lp_debug);
    merge_opt(lp_error, opts.lp_error);
    merge_opt(lp_compression, opts.lp_compression);
    merge_opt(lp_only, opts.lp_only);
    merge_opt(lp_fingerprint, opts.lp_fingerprint);
    merge_opt(lp_scales, opts.lp_scales);
    merge_opt(lp_debug_scene_min, opts.lp_debug_scene_min);
    merge_opt(lp_debug_scene_max, opts.lp_debug_scene_max);
    merge_opt(lp_debug_phase_min, opts.lp_debug_phase_min);
    merge_opt(lp_debug_phase_max, opts.lp_debug_phase_max);
    // solve_timeout is per-solver (sddp_options, monolithic_options)

    // Merge model options
    model_options.merge(opts.model_options);

    // Merge monolithic-specific options
    monolithic_options.merge(std::move(opts.monolithic_options));

    // Merge SDDP-specific options
    sddp_options.merge(std::move(opts.sddp_options));

    // Merge Cascade-specific options
    cascade_options.merge(std::move(opts.cascade_options));

    // Merge LP solver options (only optional tolerance fields are merged;
    // non-optional fields in the first file win)
    solver_options.merge(opts.solver_options);

    // Merge LP build options
    lp_matrix_options.merge(opts.lp_matrix_options);
    gas_options.merge(opts.gas_options);
    reserve_market_options.merge(opts.reserve_market_options);

    // Merge sanity-check thresholds
    sanity_options.merge(opts.sanity_options);
    resource_limits.merge(opts.resource_limits);
    integrity_options.merge(opts.integrity_options);

    // Merge constraint mode
    merge_opt(constraint_mode, opts.constraint_mode);

    // Merge write_out
    merge_opt(write_out, opts.write_out);

    // Merge variable scales (append incoming entries)
    if (!opts.variable_scales.empty()) {
      variable_scales.insert(
          variable_scales.end(),
          std::make_move_iterator(opts.variable_scales.begin()),
          std::make_move_iterator(opts.variable_scales.end()));
    }

    auto _ = std::move(opts);
  }
};

/// @brief Backward-compatibility alias (deprecated — use PlanningOptions)
using Options = PlanningOptions;

}  // namespace gtopt
