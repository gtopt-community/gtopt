/**
 * @file      monolithic_method.hpp
 * @brief     Monolithic planning method — solves each (scene, phase) LP
 *            independently using a parallel work pool
 * @date      2026-03-24
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * MonolithicMethod is the default solver.  Each scene's phases are solved
 * sequentially (propagating state variables), but different scenes are
 * solved in parallel via the adaptive work pool.
 */

#pragma once

#include <chrono>
#include <expected>
#include <string>

#include <gtopt/enum_option.hpp>
#include <gtopt/monolithic_enums.hpp>
#include <gtopt/planning_method.hpp>
#include <gtopt/sddp_enums.hpp>

namespace gtopt
{

/**
 * @brief Install the monolithic boundary-cut future-cost function.
 *
 * Registers the α (future-cost) columns, loads the active `FutureCost`
 * element's cuts as rows, folds the α-rebase constant into the objective
 * and boxes α — the model changes `MonolithicMethod::solve` needs before
 * the per-scene solve.  Idempotent: a second call on the same PlanningLP
 * is a no-op (`PlanningLP::boundary_cuts_installed`), so the runner can
 * install the cuts before a `--lp-file` dump (the written file is then
 * the LP as solved) and `solve()` does not install them twice.
 * A case without an active FutureCost (or `use_user_alpha`, or
 * `boundary_cuts_mode = noload`) changes nothing.
 */
[[nodiscard]] auto install_monolithic_boundary_cuts(PlanningLP& planning_lp)
    -> std::expected<void, Error>;

/**
 * @class MonolithicMethod
 * @brief Solves each (scene, phase) LP independently using a work pool
 *
 * This is the default solver.  Each scene's phases are solved sequentially
 * (propagating state variables), but different scenes are solved in parallel
 * via the adaptive work pool.
 *
 * ## Monitoring
 *
 * When `enable_api` is true and `api_status_file` is non-empty, the solver
 * writes a JSON status file at `api_status_file` on completion.  The file
 * contains the following indicators:
 *  - `"total_scenes"`: total number of scenes to process.
 *  - `"scenes_done"`:  number of scenes solved (incremented per scene).
 *  - `"scene_times"`:  wall-clock time in seconds for each scene.
 *  - `"elapsed_s"`:    total wall time since solve() was called.
 *  - `"status"`:       `"done"` on completion.
 *  - `"realtime"`:     rolling CPU-load and active-worker history sampled
 *                      by a background thread at `api_update_interval`.
 */
class MonolithicMethod final : public PlanningMethod
{
public:
  /// When true, write a JSON status file after solving completes.
  bool enable_api {false};
  /// Path for the JSON status file (empty = no file written).
  std::string api_status_file {};
  /// Interval between background monitoring samples.
  std::chrono::milliseconds api_update_interval {500};
  /// API stop-request file (`<output>/sddp_stop_request.json`; empty =
  /// none).  Polled every `api_update_interval` during the solve; a
  /// trusted file raises a graceful stop (ProcessControl), so a running
  /// LP / MIP returns its incumbent.
  std::string api_stop_request_file {};
  /// `sddp_options.sentinel_file`, honoured the same way (empty = none).
  std::string sentinel_file {};
  /// Trust policy of both files (`sddp_options.api_stop_auth`).
  ApiStopAuth api_stop_auth {ApiStopAuth::owner};
  /// When true, write LP debug files to lp_debug_directory before solving.
  bool lp_debug {false};
  /// When true, write an error LP file when a cell is infeasible (independent
  /// of lp_debug).
  bool lp_error {false};
  /// Directory for LP debug files (used when lp_debug is true).
  std::string lp_debug_directory {};
  /// Compression format for LP debug files ("gzip" / "uncompressed" / "").
  /// Empty or "uncompressed" means no compression; any other value uses gzip.
  std::string lp_debug_compression {};
  /// Selective LP debug filters (same semantics as PlanningOptions).
  OptInt lp_debug_scene_min {};
  OptInt lp_debug_scene_max {};
  OptInt lp_debug_phase_min {};
  OptInt lp_debug_phase_max {};
  /// Monolithic solve mode.
  SolveMode solve_mode {SolveMode::monolithic};
  // Boundary (future-cost) cuts are configured ONLY on the active
  // `FutureCost` element (`system.future_cost_array`), read in `solve()`.

  [[nodiscard]] auto solve(PlanningLP& planning_lp, const SolverOptions& opts)
      -> std::expected<int, Error> override;
};

}  // namespace gtopt
