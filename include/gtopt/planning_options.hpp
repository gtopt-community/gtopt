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

#include <memory>
#include <optional>

#include <gtopt/ampl_options.hpp>
#include <gtopt/cascade_options.hpp>
#include <gtopt/gas_options.hpp>
#include <gtopt/input_options.hpp>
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

class DemandLossEstimate;  // demand_loss_estimate.hpp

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
  /** @brief Compression codec for Parquet output (default: zstd).
   *  Supported: lz4, snappy, zstd, gzip, uncompressed.  See
   *  `PlanningOptionsLP::default_output_compression` for the
   *  rationale behind the default. */
  std::optional<CompressionCodec> output_compression {};
  /** @brief Level of the output codec (Parquet result streams and
   *  compressed CSV).  Unset = 3 for zstd (Arrow's default is 1) and the
   *  codec's own default otherwise; `0` = the codec's default (the former
   *  writer); any other value is clamped to the codec's range.  Codecs
   *  without levels (snappy, lz4) ignore it. */
  OptInt output_compression_level {};
  /** @brief Round the on-disk value columns to N decimal places before
   *  writing.  Default `7` (see `default_output_round_decimals` in
   *  planning_options_lp.hpp; 1..7 store float32, >= 8 store double) —
   *  keeps the trailing mantissa bits zero so `BYTE_STREAM_SPLIT + zstd`
   *  can compress the value stream 3-5× better.  Set to a non-positive value
   * (`0` or `-1`) to disable rounding and store the full IEEE-754 binary, e.g.
   * when verifying bit-for-bit reproducibility of dispatch outputs. */
  OptInt output_round_decimals {};
  /** @brief Sparse result streams (`_sol` / `_cost` with
   *  `output_dense_continuous` / `output_dense_integer` = false; never a
   *  dense stream or a dual) drop a row whose STORED value is 0 after rounding
   * / narrowing, not only an exact solver 0 (default true).  Solver noise below
   * the rounding grid (1e-13 MW of unserved load, 1e-59 costs) otherwise
   * becomes explicit 0 rows.  `false` = the former writer. */
  OptBool output_drop_rounded_zeros {};
  /** @brief Write a result file for a stream without rows (schema +
   *  footer only; default true, as before).  `false` (opt-in): no file,
   *  and a stale one of an earlier run is removed. */
  OptBool output_write_empty {};
  /** @brief How result values are stored: `float32` (decimals grid +
   *  float32, today's default), `bits` (float64, mantissa rounded to
   *  `output_mantissa_bits`), `full` (float64 unrounded).  Unset = the
   *  former rule of `output_round_decimals` alone. */
  std::optional<OutputPrecision> output_precision {};
  /** @brief Significant mantissa bits kept with `output_precision = bits`
   *  (counting the implicit 1; default 24 = float32 precision, relative
   *  error <= 2^-24 ~ 6e-8; 20 bits -> 9.5e-7, 53 = all). */
  OptInt output_mantissa_bits {};
  /** @brief On-disk layout of the per-element result streams:
   *  `per_scene` (default, one file per (stream, scene), one row group
   *  per phase, explicit `phase` column) or `per_phase` (one file per
   *  (stream, scene, phase), the default until 2026-12).  See
   *  `OutputPartition`. */
  std::optional<OutputPartition> output_partition {};
  /** @brief `per_scene` layout: most (scene, phase) cells pending at once
   *  during the write-out — dispatched and not yet fully written, i.e.
   *  being produced or queued behind an earlier phase of their files.
   *  Bounds the memory of the queued tables and the files open at once.
   *  Unset or `<= 0` = auto (`2 x` physical cores, at least 4). */
  OptInt output_buffer_cells {};
  /** @brief `per_scene` layout: rows of a Parquet row group.  A row
   *  group holds whole phases and is closed once it has at least this
   *  many rows (default 65536), so small phases share one compression
   *  context and one set of column dictionaries.  `0` (or negative) =
   *  one row group per phase, the former writer. */
  OptInt output_row_group_rows {};
  /** @brief Parquet encoding of the int32 key columns of the result
   *  streams: `delta` (default, DELTA_BINARY_PACKED) or `dictionary`
   *  (the former writer).  Both layouts.  See `OutputKeyEncoding`. */
  std::optional<OutputKeyEncoding> output_key_encoding {};
  /** @brief Parquet encoding of the result-stream `value` column:
   *  `auto` (default: plain; byte_stream_split for a float64 trimmed to
   *  <= 20 mantissa bits),
   *  `plain` or `byte_stream_split` (the former writer).  See
   *  `OutputValueEncoding`. */
  std::optional<OutputValueEncoding> output_value_encoding {};
  /** @brief `per_scene` layout: dispatch the first cells of the
   *  write-out together with the probe cells, so the pool rebuilds them
   *  while the probes run (default true).  `false` writes the probes
   *  alone, on the calling thread, before any other cell (the former
   *  behaviour). */
  OptBool output_probe_overlap {};
  /** @brief `per_scene` layout: write the files that are ready in
   *  parallel, one pool task per file, instead of one after the other on
   *  the thread that finished a cell (default false: on CEN 2y the
   *  encoding is 1-3 thread-seconds in all and the parallel drain gained
   *  nothing measurable). */
  OptBool output_flush_parallel {};
  /** @brief fsync policy of the output files: `none`, `critical`
   *  (default: solution.csv, state JSON, manifest / certificate, final
   *  cut save) or `all`.  See `OutputFsync`. */
  std::optional<OutputFsync> output_fsync {};
  /** @brief Pre-flight check of the output directory before the LP
   *  build (default true): it is created and a probe file written,
   *  fsync'ed and removed; an unwritable directory stops the run (exit 2)
   *  before any solve.  O(1). */
  OptBool output_preflight {};
  /** @brief Free space (MiB) below which the pre-flight logs a WARNING
   *  (default 1024; `0` = no free-space warning).  Never fatal. */
  OptInt output_min_free_mb {};
  /** @brief Keep a result file cut short by an interrupted write-out
   *  under its hidden staging name `.<name>.tmp` (default false: it is
   *  removed like every other temporary).  Refused in confidential mode. */
  OptBool keep_partial_outputs {};
  /** @brief Stage result files as anonymous `O_TMPFILE` inodes, named
   *  only at the commit (default false; always on in confidential mode):
   *  nothing is visible in the output tree before a file is complete, and
   *  a SIGKILL leaves no trace.  Falls back to named staging where the
   *  file system lacks O_TMPFILE (NFS), with one WARNING. */
  OptBool output_anonymous_staging {};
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
  /** @brief Write the `_sol` streams of integer / binary LP columns
   *  DENSE, zeros included (default true).
   *
   *  A sparse table hides an off unit (`Commitment/status`) or an open
   *  line (`LineCommitment/status`): it has no row at all.  With this
   *  option on, every `_sol` stream whose LP column was declared integer
   *  (plus the binary-domain commitment streams of a relaxed element /
   *  continuous phase) keeps its zero rows, like the dual tables.
   *  `false` drops them.  Every other `_sol` / `_cost` stream follows
   *  `output_dense_continuous`. */
  OptBool output_dense_integer {};
  /** @brief Write the `_sol` streams of continuous LP columns and every
   *  `_cost` stream DENSE, zeros included (default true).
   *
   *  One row per (scenario, stage, block) where the element has the
   *  variable, so a plain average over the rows is right and "is 0" can
   *  be told from "does not exist there": a cell without the variable
   *  (inactive stage, column never built) still has no row.  A dense
   *  stream keeps the values stored as 0 too, whatever
   *  `output_drop_rounded_zeros` says.  `false` = the former sparse
   *  output, byte for byte (a missing row means zero). */
  OptBool output_dense_continuous {};
  /** @brief Use element UIDs instead of names in output filenames */
  OptBool use_uid_fname {};

  /** @brief Signal handling of the standalone binary: `graceful`
   *  (default, SIGTERM = save and stop) or `os` (operating-system
   *  defaults).  See `SignalHandling` and docs/usage.md. */
  std::optional<SignalHandling> signal_handling {};
  /** @brief Whether the wall-clock budgets gtopt measures itself (the
   *  `time_limit` share left for MIP-start / fallback attempts) count the
   *  time the process spent suspended (Ctrl-Z / SIGSTOP).  Default
   *  false: a suspended run resumes with the budget it had. */
  OptBool time_limits_count_suspended {};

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
   * Fields omitted in the JSON stay at their struct sentinels
   * (`default_algo`, `threads = 0`, `scaling` unset, ...): the backend /
   * per-method defaults fill them.  With several planning files a field a
   * later file sets wins and an omitted one keeps the earlier value (see
   * `merge`).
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

  // ── Input reading (CSV dialect, null cells, holes, cuts file) ──────────────
  /** @brief How input tables are read: CSV separator / decimal mark of
   * spreadsheet exports, empty cells, elements with missing rows in a long
   * table, a missing FutureCost `cuts_file`.  Defaults are strict (an
   * error, never a silent 0).  See input_options.hpp.
   *
   * ```json
   * { "options": { "input_options": { "csv_delimiter": "semicolon" } } }
   * ```
   */
  InputOptions input_options {};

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

  /** @brief Values of the PAMPL run-time options, module -> param ->
   * value (`ampl.<module>.<param>`, see ampl_options.hpp).  Merged key by
   * key; `--set ampl.<module>.<param>=v` writes here.  Applied before the
   * PAMPL files are parsed; an unknown key is an error.
   *
   * ```json
   * { "options": { "ampl": { "conv_laja": { "costo_ahorro_tucap": 100 } } } }
   * ```
   */
  OptAmplOptions ampl {};

  /// In memory only, never read from or written to JSON: the analytic
  /// network losses a cascade level adds to its demands' loss factors
  /// (`transition.demand_loss_estimate`).  Set by the cascade on the
  /// level's own copy of the options, so it never reaches another level.
  std::shared_ptr<const DemandLossEstimate> demand_loss_estimate {};

  /// In memory only: record a `DemandLossPlan` in every cell, for the
  /// estimate of the NEXT cascade level.  Set by the cascade on each level
  /// it builds; unset (the caller's own LP, which level 0 may reuse):
  /// `PlanningOptionsLP::capture_demand_losses` reads the cascade levels.
  std::optional<bool> capture_demand_losses {};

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
    merge_opt(output_compression_level, opts.output_compression_level);
    merge_opt(output_round_decimals, opts.output_round_decimals);
    merge_opt(output_drop_rounded_zeros, opts.output_drop_rounded_zeros);
    merge_opt(output_write_empty, opts.output_write_empty);
    merge_opt(output_precision, opts.output_precision);
    merge_opt(output_mantissa_bits, opts.output_mantissa_bits);
    merge_opt(output_partition, opts.output_partition);
    merge_opt(output_buffer_cells, opts.output_buffer_cells);
    merge_opt(output_row_group_rows, opts.output_row_group_rows);
    merge_opt(output_key_encoding, opts.output_key_encoding);
    merge_opt(output_value_encoding, opts.output_value_encoding);
    merge_opt(output_probe_overlap, opts.output_probe_overlap);
    merge_opt(output_flush_parallel, opts.output_flush_parallel);
    merge_opt(output_fsync, opts.output_fsync);
    merge_opt(output_preflight, opts.output_preflight);
    merge_opt(output_min_free_mb, opts.output_min_free_mb);
    merge_opt(keep_partial_outputs, opts.keep_partial_outputs);
    merge_opt(output_anonymous_staging, opts.output_anonymous_staging);
    merge_opt(output_usage_metrics, opts.output_usage_metrics);
    merge_opt(output_dense_integer, opts.output_dense_integer);
    merge_opt(output_dense_continuous, opts.output_dense_continuous);

    merge_opt(use_uid_fname, opts.use_uid_fname);
    merge_opt(signal_handling, opts.signal_handling);
    merge_opt(time_limits_count_suspended, opts.time_limits_count_suspended);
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

    // Merge LP solver options with overlay semantics: a field the later
    // file sets explicitly wins, an omitted one keeps the earlier value.
    // The planning JSON parses `solver_options` with the per-pass
    // constructor (omitted non-optional fields stay at their sentinels),
    // so `merge_pass` can tell set from omitted.  `merge` alone dropped
    // threads / algorithm / presolve / log_level / crossover of every
    // planning file (gtopt_main merges even the first one into a default
    // Planning).  Limitation shared with the per-pass blocks: an explicit
    // value equal to its sentinel (`threads: 0`, `presolve: true`,
    // `algorithm: "default"`, `crossover: "automatic"`, ...) cannot undo
    // an earlier file's non-sentinel value.
    solver_options.merge_pass(opts.solver_options);

    // Merge LP build options
    lp_matrix_options.merge(opts.lp_matrix_options);
    gas_options.merge(opts.gas_options);
    reserve_market_options.merge(opts.reserve_market_options);

    // Merge sanity-check thresholds
    sanity_options.merge(opts.sanity_options);
    resource_limits.merge(opts.resource_limits);
    input_options.merge(opts.input_options);
    integrity_options.merge(opts.integrity_options);

    // Merge constraint mode
    merge_opt(constraint_mode, opts.constraint_mode);

    // Merge write_out
    merge_opt(write_out, opts.write_out);

    // PAMPL run-time options: key by key
    merge_ampl_options(ampl, std::move(opts.ampl));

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
