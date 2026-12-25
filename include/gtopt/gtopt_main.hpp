/**
 * @file      gtopt_main.hpp
 * @brief     Core application entry point for the gtopt optimizer
 * @date      Thu Feb 19 00:00:00 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module provides the main optimization entry point that parses
 * planning JSON files, applies command-line options, builds and solves
 * the linear programming model, and writes the results.
 */

#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/exit_code.hpp>
#include <gtopt/log_flush.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_probe_markers.hpp>

namespace gtopt
{

/// Overflow policy of the async logger; defined in gtopt/log_async.hpp.
enum class LogAsyncPolicy : std::uint8_t;

struct Planning;  ///< Forward declaration; full type in gtopt/planning.hpp.

/**
 * @brief All command-line options consumed by gtopt_main().
 *
 * Every field is optional so that callers only set what they need and can use
 * designated-initializer syntax:
 *
 * @code{.cpp}
 *   gtopt_main(MainOptions{
 *     .planning_files = files,
 *     .use_single_bus = true,
 *     .print_stats    = true,
 *   });
 * @endcode
 */
// Fields are grouped by role (required/IO/SDDP/flags) for readability;
// MainOptions is instantiated once at startup, so the padding is immaterial
// (optin performance hint, not a runtime cost worth 40 bytes of reordering).
// NOLINTNEXTLINE(clang-analyzer-optin.performance.Padding)
struct MainOptions
{
  // ---- required ----
  /** @brief Paths to planning JSON files (``planning.json``).
   *
   * At least one file is required.  When multiple files are given they are
   * merged in order (later files override earlier ones).  Each file may be:
   * - a full path to a ``.json`` file,
   * - a stem without extension (the ``.json`` suffix is appended), or
   * - a directory name (resolved to ``dir/dir.json``).
   */
  std::vector<std::string> planning_files {};
  /** @brief How the planning files are merged: "legacy" (default) or
   * "by-uid" (`--merge-rule`, merge_by_uid.hpp). */
  std::optional<std::string> merge_rule {};

  // ---- I/O directories / formats ----
  /** @brief Override for the input data directory */
  std::optional<std::string> input_directory {};
  /** @brief Input format override ("parquet", "csv", …) */
  std::optional<std::string> input_format {};
  /** @brief Override for the output directory */
  std::optional<std::string> output_directory {};
  /** @brief Output format ("parquet", "csv") */
  std::optional<std::string> output_format {};
  /** @brief Compression codec for parquet output ("gzip", "zstd", …) */
  std::optional<std::string> output_compression {};

  // ---- modelling flags ----
  /** @brief Enable single-bus (copper-plate) mode */
  std::optional<bool> use_single_bus {};
  /** @brief Enable Kirchhoff voltage-law constraints */
  std::optional<bool> use_kirchhoff {};

  // ---- LP options ----
  /** @brief Path stem for writing the LP model file */
  std::optional<std::string> lp_file {};
  /** @brief Format of the `lp_file` dump: "lp" (default) or "mps".  A
   * `.mps` extension on `lp_file` also selects MPS. */
  std::optional<std::string> lp_format {};
  /** @brief Epsilon tolerance for LP matrix coefficients */
  std::optional<double> matrix_eps {};
  /** @brief Build all scene/phase LP matrices but skip solving entirely */
  std::optional<bool> lp_only {};
  /** @brief Resolve + validate the options, print the merged `options`
   * block as JSON on stdout and exit before any LP is built
   * (`--check-options`). */
  std::optional<bool> check_options {};
  /** @brief Load the case, print every declared PAMPL run-time option
   * (`ampl.<module>.<param>`: default, effective value, domain, source,
   * doc) on stdout and exit before any LP is built
   * (`--list-ampl-options`). */
  std::optional<bool> list_ampl_options {};
  /** @brief Also write `<lp-file stem>.scales.json`, a JSON sidecar with the
   * objective scale, block weights and scaled columns/rows of every written
   * LP file (see docs/lp-scales.md) */
  std::optional<std::string> lp_scales {};
  /** @brief Save debug LP files to the log directory (monolithic: one per
   * scene/phase; SDDP: one per iteration/scene/phase) */
  std::optional<bool> lp_debug {};
  /** @brief Write an error LP file when a cell is infeasible (keeps the col/row
   * name metadata needed for it; independent of lp_debug) */
  std::optional<bool> lp_error {};
  /** @brief Compression codec for LP debug files.
   * `""` = auto (let gtopt_compress_lp decide); `"none"` = no compression;
   * `"gzip"`, `"zstd"`, `"lz4"`, `"bzip2"`, `"xz"` = specific codec. */
  std::optional<std::string> lp_compression {};
  /** @brief LP coefficient ratio threshold for numerical conditioning
   * diagnostics.  When the global max/min |coefficient| ratio exceeds this
   * value, a per-scene/phase breakdown is printed.  (default: 1e7) */
  std::optional<double> lp_coeff_ratio_threshold {};

  // ---- debug / output helpers ----
  /** @brief Path stem for writing the merged planning JSON */
  std::optional<std::string> json_file {};

  // ---- execution control ----
  /** @brief Print pre- and post-solve system statistics */
  std::optional<bool> print_stats {};

  // ---- tracing / diagnostics ----
  /** @brief Path to a file for SPDLOG_TRACE output (enables trace-level
   * logging).  When set, a dedicated file sink is added to spdlog so that
   * all trace-level messages are captured for later review. */
  std::optional<std::string> trace_log {};

  /** @brief Enable/disable the spdlog async logger wrapper.
   *
   * Default (``true`` / unset): the default logger is gtopt's async
   * logger (one bounded queue, one worker thread) with the overflow
   * policy of `log_async_policy`.
   *
   * Set to ``false`` (``--no-async-logger``) to keep the synchronous
   * default logger (same as ``--log-async-policy sync``).  Useful as a debug
   * fallback when a future workload exposes a different async-logger pathology
   * (e.g. silent drops under trace storms, drain stalls during signal
   * handling).  Costs a sink mutex on every log call from every solver thread,
   * so expect a measurable slowdown on cascade transitions and parallel LP
   * build — use only for diagnosis. */
  std::optional<bool> async_logger {};

  /** @brief Overflow policy of the async logger (`--log-async-policy`):
   * `nonblocking` (default: never waits more than a few ms; lines below
   * warn are dropped and counted when the queue is full, warnings /
   * errors go to stderr instead), `block` (every producer waits: can
   * hang on a stalled sink), `overrun_oldest` (the policy
   * before: evicts the oldest queued line, warnings
   * included) or `sync` (no queue).  `--no-async-logger` and
   * `--trace-log` force `sync`.  Validated by
   * `resolve_log_async_policy`. */
  std::optional<std::string> log_async_policy {};

  /** @brief Seconds between periodic flushes of the default logger
   * (`--log-flush-interval`).
   *
   * Unset = `default_log_flush_interval_s` (5 s).  A positive value
   * flushes `gtopt_N.log` (and every other sink) at that interval, sets
   * `flush_on(warn)` so warnings / errors reach disk at once, and turns
   * on the phase-boundary flushes (LP build done, solve start / end,
   * write-out start / end).  `0` disables all three — the behaviour
   * earlier, where the file only grew in stdio-buffer chunks.
   * Negative values are rejected. */
  std::optional<double> log_flush_interval {};

  /** @brief Directory to dump backward-pass tgt LPs (one .lp file per
   * `(iter, scene, phase)`) immediately before each `tgt_li.resolve(opts)`.
   *
   * When set, captures the LP exactly as the solver sees it
   * (post-`update_lp_for_phase`, post-`apply_post_load_replay` under
   * compress).  Diff'ing the off and compress dumps for the same
   * `(iter, scene, phase)` localises any non-replayed mutation that
   * survives off but is dropped by compress's reconstruct.  Zero
   * overhead when unset.
   *
   * Translation shim over the unified LP-debug mechanism: setting
   * this flag is equivalent to passing
   *   `--lp-debug --set sddp_options.lp_debug_passes=backward
   *    --log-directory <dir>`
   * (any pre-existing `lp_debug_passes` is preserved when it already
   * mentions `backward` or `all`).  The `GTOPT_DUMP_BACKWARD_LP=<dir>`
   * env var is honoured as a fallback for scripts that pre-date the
   * flag.  Used during the off↔compress symmetry investigation to
   * confirm LP byte-identity (50/50 phases md5-equal at iter 1
   * post-fix).
   */
  std::optional<std::string> lp_dump_backward {};

  /** @brief Write the PLP-style feasibility-cut debug log.
   *
   * Bound to the CLI flag `--fcut-log`; shorthand for
   * `--set sddp_options.fcut_log=true`.  When enabled, the SDDP
   * forward pass appends one record per infeasibility event
   * (detection line, emitted cut coefficients + RHS in physical
   * units, install / HOLGURAS / FAIL outcome, rollback events) to
   * `gtopt_fcut.log` in the resolved log directory — the gtopt
   * analogue of PLP's `plpfact.log` (FactDBL ≥ 1), for cross-tool
   * cut comparison.  See `docs/methods/sddp.md` §5.4. */
  std::optional<bool> fcut_log {};

  /** @brief `--manifest`: write the run manifest (`gtopt_manifest.json`,
   * see docs/design/integrity.md); shorthand for
   * `--set integrity_options.manifest=<bool>`. */
  std::optional<bool> run_manifest {};

  /** @brief `--deterministic`: deterministic re-run mode (one solver
   * thread, fingerprint level >= 3, manifest on); shorthand for
   * `--set integrity_options.deterministic=<bool>`. */
  std::optional<bool> deterministic {};

  /** @brief `--policy FILE`: signed run policy to verify and enforce
   * (signature `FILE.minisig`); shorthand for
   * `--set integrity_options.policy_file=FILE`. */
  std::optional<std::string> policy_file {};

  /** @brief `--input-verify off|warn|strict`: verification of the input
   * case credential; shorthand for
   * `--set integrity_options.input_verify=MODE`. */
  std::optional<std::string> input_verify {};

  /** @brief `--output-cert on|off`: output certificate; shorthand for
   * `--set integrity_options.output_cert=on|off`. */
  std::optional<std::string> output_cert {};

  /** @brief `--decrypt-key-file FILE`: operator X25519 secret key file
   * (0600, owner-only, no symlink) that opens sealed inputs (`*.gtseal`);
   * shorthand for `--set integrity_options.decrypt_key_file=FILE` and
   * read before the planning files, so sealed planning files can be
   * opened.  The key itself never goes on the command line.  See
   * docs/security/encrypted-inputs.md. */
  std::optional<std::string> decrypt_key_file {};

  /** @brief `--bidder-keys-dir DIR`: allow-list of minisign public keys
   * (`*.pub`) whose signatures (`<file>.gtseal.minisig`) sealed inputs
   * must carry; shorthand for `--set integrity_options.bidder_keys_dir`,
   * read before the planning files.  See docs/security/encrypted-inputs.md. */
  std::optional<std::string> bidder_keys_dir {};

  /** @brief `--encrypt-outputs`: seal every output file to the operator
   * key (confidential mode only); shorthand for
   * `--set integrity_options.encrypt_outputs=true`. */
  std::optional<bool> encrypt_outputs {};

  // ---- SDDP-specific directories ----
  /** @brief Directory for Benders cut files (default: "cuts") */
  std::optional<std::string> cut_directory {};
  /** @brief Directory for log and trace files (default: "logs") */
  std::optional<std::string> log_directory {};

  // ---- SDDP algorithm tuning ----
  /** @brief Maximum SDDP forward/backward iterations (default: 100) */
  std::optional<int> sddp_max_iterations {};
  /** @brief Minimum SDDP iterations before convergence (default: 2) */
  std::optional<int> sddp_min_iterations {};
  /** @brief SDDP relative convergence tolerance (default: 1e-4) */
  std::optional<double> sddp_convergence_tol {};
  /** @brief Penalty coefficient for SDDP elastic slack variables (default:
   * 1000) */
  std::optional<double> sddp_elastic_penalty {};
  /** @brief SDDP elastic filter mode: "chinneck" (default), "single_cut",
   *  "multi_cut".  Aliases: "iis" → chinneck, "cut" → single_cut. */
  std::optional<std::string> sddp_elastic_mode {};
  /** @brief UserConstraint resolver strictness: "strict" (default — abort on
   *  any unresolved element reference), "normal" (drop a constraint when ALL
   *  terms are unresolved; emit a warning), "debug" (drop unresolved terms
   *  silently and continue).  Pair "debug" with `plexos2gtopt --lax-uc-refs`
   *  for the matching converter-side leniency. */
  std::optional<std::string> constraint_mode {};
  /** @brief Number of SDDP backward-pass apertures (0=disabled, -1=all) */
  std::optional<int> sddp_num_apertures {};
  /** @brief Backward-pass aperture grouping by name (`--aperture-chunk-mode`):
   *  "per_scene" (default), "per_aperture" or "chunked".  Validated via
   *  `require_enum<ApertureChunkMode>` when applied. */
  std::optional<std::string> sddp_aperture_chunk_mode {};
  /** @brief Apertures per task K for `chunked` (`--aperture-chunk-size`;
   *  "auto"/0 = formula).  Legacy mode selector when no mode is given
   *  (deprecated): -1 → per_scene, 1 → per_aperture, K > 1 → chunked K. */
  std::optional<int> sddp_aperture_chunk_size {};
  /** @brief Failed-aperture LP dumps (`--aperture-failure-dump`): "none",
   *  "no_cut" (default) or "all".  Validated via
   *  `require_enum<ApertureFailureDump>` when applied. */
  std::optional<std::string> sddp_aperture_failure_dump {};
  /** @brief Cap of failed-aperture dumps per run
   *  (`--aperture-failure-dump-max`). */
  std::optional<int> sddp_aperture_failure_dump_max {};
  /** @brief Retry of abandoned / non-optimal apertures (`--aperture-rescue`):
   *  "none" or "numerics" (default). */
  std::optional<std::string> sddp_aperture_rescue {};
  /** @brief Handling of timed-out apertures (`--aperture-timeout-retry`):
   *  "none" or "elastic" (default). */
  std::optional<std::string> sddp_aperture_timeout_retry {};
  /** @brief Infeasibility-loop dump threshold
   *  (`--infeasibility-dump-after`; -1 = auto, 0 = off). */
  std::optional<int> sddp_infeasibility_dump_after {};
  /** @brief SDDP hot start from saved cuts (`--hot-start`).
   *
   * true: keep a JSON / `--set` `cut_recovery_mode`, else `replace`, and
   * enable cut-only recovery unless `recover` is set; false: hot start off.
   */
  std::optional<bool> sddp_hot_start {};

  /** @brief Enable recovery from a previous SDDP run.
   *
   * When true, the JSON `recovery_mode` setting takes effect (default "full").
   * When false or unset, `recovery_mode` is forced to "none" regardless of
   * the JSON configuration — i.e. recovery only happens when the user
   * explicitly passes `--recover` on the command line.
   */
  std::optional<bool> recover {};

  /** @brief Global memory-saving mode: `off` / `compress`.
   *
   * Generalises the older `--low-memory` flag: when set, the CLI applies
   * a coordinated set of memory-saving defaults across the whole run:
   *
   *   - `sddp_options.low_memory_mode` = <value>  (off / compress release
   *     policy for the flat-LP snapshot)
   *   - `solver_options.memory_emphasis` = true    (solver-native hint;
   *     CPLEX's `CPX_PARAM_MEMORYEMPHASIS=1`, ignored by backends that
   *     have no equivalent).
   *
   * Users who want finer control can still set `low_memory_mode` or
   * `memory_emphasis` directly in the planning JSON — the CLI is just
   * the shortcut "turn everything on sensibly".
   *
   * Implicit value (flag with no argument) is `compress`, which is the
   * best balance: releases the solver backend between phases (big RAM
   * win) while keeping the compressed flat LP so the next solve
   * reconstructs in ~50 ms instead of a full re-flatten.  The legacy
   * `rebuild` value is accepted as a back-compat alias for `compress`
   * (the dedicated rebuild mode was removed 2026-05-13 — see
   * `LowMemoryMode`).
   *
   * Bound to `--memory-saving`; `--low-memory` remains as a hidden
   * deprecated alias for one release. */
  std::optional<std::string> memory_saving {};

  /** @brief XXH3-64 integrity checksum of the in-memory LP snapshots
   * (`sddp_options.memory_checksum`, default on).  Bound to
   * `--memory-checksum on|off`. */
  std::optional<bool> memory_checksum {};

  // ---- resource limits ----
  /** @brief Process memory limit for work pool throttling.
   * Accepts an absolute value in MB, or a string with suffix:
   * "300M" (megabytes), "5G" (gigabytes).  0 = no limit (default).
   * Mutually exclusive with `memory_quota` — when both are set,
   * `memory_quota` wins (it is the higher-level convenience flag). */
  std::optional<std::string> memory_limit {};

  /** @brief Memory budget as a percentage of total host RAM.
   *
   * Sugar for `memory_limit`: when set, `apply_cli_options` reads
   * `MemTotal` from `/proc/meminfo` and assigns
   * `pool_memory_limit_mb = total_mb × pct / 100`.  Values outside
   * (0, 100) are treated as "unset".
   *
   * Bound to `--memory-quota`. */
  std::optional<double> memory_quota {};

  /** @brief Work-pool swap gate limit (process VmSwap).
   * Same size syntax as `memory_limit` ("2048", "300M", "5G"); "0"
   * disables the gate.  Dispatch is throttled only while VmSwap is
   * at/above this AND still growing (see `swap_growth`).  Maps to
   * `sddp_options.pool_max_process_swap_mb`.  Bound to `--swap-limit`. */
  std::optional<std::string> swap_limit {};

  /** @brief VmSwap growth per 5 s window that counts as active swapping.
   * Same size syntax as `memory_limit`.  Maps to
   * `sddp_options.pool_swap_growth_mb`.  Bound to `--swap-growth`. */
  std::optional<std::string> swap_growth {};

  /** @brief SDDP work pool CPU over-commit factor.
   * Multiplied by hardware_concurrency to set max pool threads.
   * Default 4.0 — extra threads compensate for clone mutex blocking. */
  std::optional<double> sddp_cpu_factor {};

  /** @brief CPU budget as a percentage of physical cores.
   *
   * When set during `apply_cli_options`, calls
   * `set_cpu_quota_pct(pct)`.  This shrinks the value reported by
   * `physical_concurrency()` for the rest of the process to
   * `ceil(detected × pct / 100)` — every work-pool factory then sizes
   * itself against the smaller base, so a `cpu_factor=2.0` pool on a
   * 9-core box with `cpu_quota=30` ends up at `max_threads=6` instead
   * of 18.  Values outside (0, 100) are treated as "unset" (no clamp).
   *
   * Does **not** affect the LP solver's internal thread count —
   * use `--threads` / per-solver settings for that.
   *
   * Bound to `--cpu-quota`. */
  std::optional<double> cpu_quota {};

  /** @brief LP build parallelism mode: "serial", "scene-parallel",
   *  or "full-parallel" (default).  Routed to
   *  `planning.options.build_mode` by `apply_cli_options`.  See
   *  `BuildMode` in `planning_enums.hpp` for the full contract. */
  std::optional<std::string> build_mode {};

  /** @brief Comma-separated list of output fields to emit
   * (`solution`, `dual`, `reduced_cost`, or aliases `sol`, `cost`,
   * `rcost`, `rc`; also `all` and `none`).  Default (unset) emits
   * every field.  Routed to `planning.options.write_out` by
   * `apply_cli_options`. */
  std::optional<std::string> write_out {};

  /** @brief Signal handling of the standalone binary: "graceful"
   *  (default) or "os".  `standalone/source/main.cpp` pre-scans argv for
   *  it before any thread starts (`--signal-handling os` = no signal
   *  manager at all); `apply_cli_options` also records it in
   *  `planning.options.signal_handling`. */
  std::optional<std::string> signal_handling {};

  // ---- solver selection ----
  /** @brief LP solver backend name ("clp", "cbc", "cplex", "highs").
   * When empty, auto-detects from available plugins. */
  std::optional<std::string> solver {};

  // ---- solver algorithm (shortcuts for solver_options fields) ----
  /** @brief LP solution algorithm override.
   * Mapped to solver_options.algorithm by apply_cli_options. */
  std::optional<LPAlgo> algorithm {};
  /** @brief Number of solver threads override (0=automatic).
   *  Mapped to solver_options.threads by apply_cli_options. */
  std::optional<int> threads {};

  // ---- per-solver configuration ----
  /** @brief Per-solver default SolverOptions loaded from `.gtopt.conf`.
   *
   * Keys are solver names ("cplex", "highs", "clp").  Populated from
   * `[solver.cplex]`, `[solver.highs]`, etc. sections in the config file.
   * The matching entry is overlaid on top of the backend's
   * `optimal_options()` before applying user-explicit solver_options.
   */
  std::map<std::string, SolverOptions> solver_configs {};

  /** @brief Disable every automatic scaling / equilibration mechanism.
   *
   * When true, the CLI forces:
   *   - `model_options.scale_objective = 1.0`   (no obj divisor)
   *   - `model_options.scale_theta     = 1.0`   (no Kirchhoff angle scale)
   *   - `lp_matrix_options.equilibration_method = none`
   *
   * Intended for debug / physical-unit validation runs where you want
   * the LP coefficients in their raw data-layer units, at the cost of
   * potentially much higher solver kappa.  Bound to the CLI flag
   * `--no-scale`.  A user-explicit JSON setting of any of the three
   * fields takes precedence (the override only fills in what the JSON
   * leaves unset). */
  std::optional<bool> no_scale {};

  /** @brief Enable SOURCE zero-column/row elimination (default OFF).
   * Bound to the CLI flag `--lp-reduction`; shorthand for
   * `--set model_options.lp_reduction=true`.  For weak-presolve backends
   * (CLP / CBC / HiGHS); CPLEX/Gurobi presolve reduces the un-reduced LP
   * equivalently so they gain nothing. */
  std::optional<bool> lp_reduction {};

  /** @brief Force-disable the SOURCE zero-column/row elimination (the
   * default behaviour).  Bound to `--no-lp-reduction`; shorthand for
   * `--set model_options.lp_reduction=false`.  Useful to override a JSON
   * file that sets `lp_reduction=true`. */
  std::optional<bool> no_lp_reduction {};

  /** @brief Relax the per-bus power balance from `=` to `≥`
   * (`generation ≥ demand`, free disposal of surplus).  Bound to
   * `--allow-oversupply`; shorthand for
   * `--set model_options.allow_oversupply=true`. */
  std::optional<bool> allow_oversupply {};

  /** @brief Run without line losses on every line (CLI shortcut).
   * Bound to `--no-line-losses`; shorthand for
   * `--set model_options.use_line_losses=false
   *  --set model_options.line_losses_override=true`: the global off
   * beats every per-line `use_line_losses` / `line_losses_mode`. */
  std::optional<bool> no_line_losses {};

  /** @brief LP-relax every phase (`continuous_phases = "all"`).
   *
   * Bound to the CLI flag `--no-mip`.  When set, every integer / binary
   * variable becomes continuous regardless of phase configuration —
   * useful for quick LP smoke tests on cases that would otherwise solve
   * a MIP (commitment, segment-based costs, etc.).  Equivalent to
   * `--set model_options.continuous_phases=all`. */
  std::optional<bool> no_mip {};

  /** @brief Naming dialect enforced on input + output (CLI shortcut).
   *
   * Bound to the CLI flag `--naming-dialect <name>`.  Forwards to
   * `model_options.naming_dialect`; see the docstring there for the
   * full semantics (input warn + output JSON rename). */
  std::optional<std::string> naming_dialect {};

  /** @brief LP label render style (CLI shortcut, issue #508).
   *
   * Bound to `--lp-label-style <compact|extended>`.  Forwards to
   * `model_options.lp_label_style` (CLI > JSON > default `compact`). */
  std::optional<std::string> lp_label_style {};

  /** @brief Post-MIP pricing method (CLI shortcut).
   *
   * Bound to the CLI flag `--pricing-mode <fixed|relaxed|fast_start>`.
   * Forwards to `model_options.pricing_mode`; see the docstring there. */
  std::optional<std::string> pricing_mode {};

  /** @brief Market price convention preset (CLI shortcut).
   *
   * Bound to `--price-convention <default|cl|pe|bo|pjm|nyiso|ercot>`.
   * Forwards to `model_options.price_convention`. */
  std::optional<std::string> price_convention {};

  /** @brief Target relative MIP optimality gap (CLI shortcut).
   *
   * Bound to the CLI flag `--mip-gap <value>`.  Forwards to
   * `solver_options.mip_gap`; see the docstring there for backend
   * mapping (CPLEX EPGAP, HiGHS mip_rel_gap, Gurobi MIPGap). */
  std::optional<double> mip_gap {};

  /** @brief Per-solve time limit in seconds (CLI shortcut).
   *
   * Bound to the CLI flag `--time-limit <seconds>`.  Forwards to
   * `solver_options.time_limit`.  Applied to every LP / MIP solve as a
   * wall-clock budget shared by its fallback retries and MIP-start
   * stages; the solver aborts when the budget is exhausted. */
  std::optional<double> time_limit {};

  /** @brief Enable the initial-MIP-solution (warm-start) pipeline (CLI flag).
   *
   * Bound to the CLI flag `--mip-start` (a bool toggle, default true when given
   * without a value).  Forwards to `monolithic_options.mip_start.enabled`.  The
   * staged controls (relax.*, round.threshold, dive.*, domain_rules.*,
   * scip_repair.*,
   * inject.effort, from_file, dump_file) are set via
   * `--set monolithic_options.mip_start.<stage>.<field>=<value>`. */
  std::optional<bool> mip_start_enable {};

  /** @brief Cache/reuse the root LP basis across warm-start runs (CLI flag).
   *
   * Bound to `--root-basis-cache <path>`.  Forwards to
   * `monolithic_options.mip_start.root_basis_cache_file`.  On the FIRST run the
   * file is absent → solve cold, then persist the root LP basis; on LATER runs
   * the file is loaded and installed before the MIP solve so CPLEX enters the
   * root at the optimal vertex (primal simplex, ≈0 iterations), skipping the
   * cold barrier+crossover. */
  std::optional<std::string> root_basis_cache_file {};

  // ---- generic option overrides ----
  /** @brief Repeatable ``--set key=value`` overrides.
   *
   * Each entry is a ``dotted.path=value`` string that maps to a field in
   * the Planning options JSON structure.  Values are auto-typed:
   * ``true``/``false`` → bool, integers → int, decimals → double,
   * otherwise → string.  Applied as a JSON overlay merged into Planning
   * after file parsing but before specific CLI flags.
   *
   * Example: ``--set sddp_options.forward_solver_options.threads=8``
   */
  std::vector<std::string> set_options {};

  /** @brief True when input/output/log/cut directories were auto-resolved
   * from a directory argument (not explicitly set by the user).
   * Suppresses deprecation warnings in apply_cli_options. */
  bool dirs_auto_resolved {false};

  /** @brief Planning-level defaults read from `.gtopt.conf` `[gtopt]`.
   *
   * Precedence is "the more explicit, the closer to the run, wins":
   * CLI flag > `--set` > planning JSON (last `-s` file wins) >
   * `.gtopt.conf` > built-in default.  The config-file values that have a
   * planning-JSON counterpart are therefore NOT merged into the CLI fields
   * above (that would let them beat the JSON and `--set`); they are kept
   * here and applied by `configure_planning` only to the options the JSON
   * left unset, before `--set` and the CLI flags (`solver` fills the
   * planning pin `lp_matrix_options.solver_name`).  Runtime-only keys with
   * no JSON counterpart (`lp-file`, `matrix-eps`, `stats`, …)
   * and the `[solver.<name>]` sections are merged into the fields above
   * directly.  Null when no config file was loaded.
   */
  std::shared_ptr<const MainOptions> config_defaults {};

  /** @brief True for a MainOptions loaded from a config file: suppresses
   * the "--flag is deprecated" warnings (they name CLI flags). */
  bool from_config_file {false};
};

/**
 * @brief Run the gtopt power-system optimizer.
 *
 * Reads the planning files listed in @p raw_opts.planning_files, merges
 * them into a single Planning object, applies CLI overrides, builds and
 * solves the LP model, writes the solution output, and saves a copy of
 * the merged planning as ``planning.json`` in the output directory.
 *
 * @param raw_opts  All runtime options; only set the fields you need.
 * @return 0 on success, 1 on infeasibility, or an error string on failure.
 */
[[nodiscard]] std::expected<int, std::string> gtopt_main(
    const MainOptions& raw_opts);

/**
 * @brief Resolve the directory that receives `gtopt_N.log` /
 *        `trace_N.log`, before the planning JSON is fully parsed.
 *
 * Precedence (same as the solver-side `PlanningOptionsLP::log_directory`
 * after `configure_planning`):
 *   1. CLI `--log-directory` (@c opts.log_directory);
 *   2. `--set log_directory=<dir>`;
 *   3. `options.log_directory` in the planning JSON (later files win);
 *   4. `<output_directory>/logs`, where output_directory is CLI
 *      `--output-directory` > `--set output_directory` > JSON >
 *      `"output"`; a command-line value (flag or `--set`) is relative
 *      to the CWD, a relative JSON / default value is anchored at the
 *      first planning file's parent directory.
 *
 * Explicit log directories (1–3) are used verbatim (CWD-relative).
 * Does not create the directory.  Expects @p opts to have gone through
 * `resolve_planning_args` (directory arguments expanded).
 */
[[nodiscard]] std::filesystem::path resolve_log_directory(
    const MainOptions& opts);

/**
 * @brief Add a `<log_dir>/gtopt_N.log` file sink to spdlog's default logger.
 *
 * The log directory comes from `resolve_log_directory(opts)` (so
 * `--set log_directory` / JSON `options.log_directory` are honoured).
 * Creates the directory if needed and
 * attaches a `basic_file_sink_mt` (truncating) at the current default
 * level so all subsequent `spdlog::info/warn/error` go to the file.
 *
 * When @p suppress_stdout is true, the existing console sinks are
 * removed so log output appears only in the file — this is what the
 * standalone binary uses when stdout is not a TTY (i.e. when piped to
 * `run_gtopt`, redirected, or run from CI), keeping the calling
 * process's stdout clean and avoiding duplicate-output overhead.
 */
void setup_file_logging(const MainOptions& opts, bool suppress_stdout);

/**
 * @brief Add the `--trace-log` / `-T` file sink (no-op without it).
 *
 * Never throws: a trace file that cannot be created (missing or
 * read-only directory, the path is a directory) leaves tracing off with
 * one warning, and the run goes on.
 */
void setup_trace_log_file(const MainOptions& opts);

/**
 * @brief Install gtopt's async logger as spdlog's default logger.
 *
 * Wraps the current sinks in a `GtoptAsyncLogger` (gtopt/log_async.hpp)
 * with the process-wide `--log-async-policy` (its default when that is
 * `sync`).  Safe to call from the standalone binary before any other
 * spdlog state is touched so that pre-`gtopt_main()` log lines (CLI
 * parsing diagnostics, env-level load, etc.) also go through the queue.
 *
 * Idempotent: a no-op when the default logger already is a gtopt async
 * logger with that policy.
 */
void install_async_default_logger();

/**
 * @brief Swap the default logger back to a synchronous one.
 *
 * Waits (bounded, `log_exit_flush_timeout`) until the async queue has
 * written everything logged so far, then rebuilds the default logger as
 * a plain `spdlog::logger` over the same sinks, with the same level.
 * Used for `--log-async-policy sync`, `--no-async-logger` and
 * `--trace-log` (every trace line must reach disk).
 *
 * Idempotent: a no-op when the default logger is already synchronous.
 */
void switch_to_sync_default_logger();

/**
 * @brief The logger policy of a run: `--log-async-policy` (default
 *        `nonblocking`), forced to `sync` by `--no-async-logger` and by
 *        `--trace-log`.  An unknown policy name is an error.
 */
[[nodiscard]] std::expected<LogAsyncPolicy, std::string>
resolve_log_async_policy(const MainOptions& opts);

/**
 * @brief Select @p policy process-wide (`set_log_async_policy`) and
 *        rebuild the default logger for it (async or sync).
 */
void apply_log_async_policy(LogAsyncPolicy policy);

/**
 * @brief Return true when the planning has no demand-shedding penalty.
 *
 * A shedding penalty can come from one of three places:
 *   - the global `model_options.demand_fail_cost` option (defaults to
 *     1000 $/MWh when unset, so only an explicit `0` disables it),
 *   - a per-demand `fcost` field (curtailment cost, $/MWh), or
 *   - a per-demand `ecost` field (energy-shortage cost, $/MWh).
 *
 * `gtopt_main` uses this to gate the "no demand-shedding penalty"
 * warning so it does not fire on planning JSONs that set per-demand
 * `fcost`/`ecost` but set the global `demand_fail_cost` to 0.
 */
[[nodiscard]] bool has_no_shedding_penalty(const Planning& planning) noexcept;

/**
 * @brief Classify an error string into an exit code.
 *
 * Examines @p error for keywords indicating input-related errors vs
 * internal/solver errors.
 *
 * Input / validation errors are marked by the word "Invalid" (option
 * values out of range, unknown option names and enum values, bad
 * `--set`, failed planning validation, option combinations): new
 * validation messages start with "Invalid ..." to get exit code 2.
 *
 * @return 2 for input errors (missing file, parse error, invalid JSON,
 *         a path refused by the path sandbox, a solver plugin refused
 *         under `--plugin-trust strict`, an output directory that fails
 *         the pre-flight, a requested solver that cannot run on this
 *         host -- no GPU, no license: `k_solver_unavailable_marker`,
 *         `k_solver_license_marker`),
 *         3 for internal/solver errors.
 */
[[nodiscard]] inline int classify_error_exit_code(
    std::string_view error) noexcept
{
  if (error.contains("not found") || error.contains("not exist")
      || error.contains("Cannot open") || error.contains("parse")
      || error.contains("Invalid")
      || error.contains("JSON")
      // A bad option value (enum_option.hpp, cli_options.cpp,
      // gtopt_json_io_set.cpp): "invalid value 'x' for option 'y' ...".
      || (error.contains("value '") && error.contains("for option '"))
      || error.contains("path sandbox")
      || error.contains("plugin trust 'strict' refused")
      || error.contains("no planning files given")
      || error.contains("output pre-flight")
      // A requested solver that cannot run here (no GPU / no license) is
      // an environment / configuration problem, whatever the solver's own
      // wording.
      || error.contains(k_solver_unavailable_marker)
      || error.contains(k_solver_license_marker))
  {
    return exit_code::input_error;
  }
  // TODO: carry an ExitCode in the error type instead of
  // classifying the message text.
  return exit_code::internal_error;
}

}  // namespace gtopt
