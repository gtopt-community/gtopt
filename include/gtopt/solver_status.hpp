/**
 * @file      solver_status.hpp
 * @brief     Solver monitoring API: write iteration status to a JSON file
 * @date      2026-03-18
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Provides the `write_solver_status()` free function that serialises
 * solver iteration history and real-time workpool statistics into a JSON
 * file for external monitoring tools (e.g. `scripts/gtopt_monitor.py`).
 *
 * Extracted from SDDPMethod::write_api_status() to decouple the
 * monitoring serialisation logic from the solver class.
 */

#pragma once

#include <optional>
#include <string>
#include <vector>

#include <gtopt/sddp_method.hpp>
#include <gtopt/solver_status_document.hpp>

namespace gtopt
{

class SolverMonitor;

/// Snapshot of the solver's live convergence state.
///
/// Passed to `write_solver_status()` so the free function does not
/// need access to the solver's atomic members or options struct.
struct SolverStatusSnapshot
{
  /// Current iteration number.  Strong-typed so the ~2 callers that
  /// populate it don't need `static_cast<int>(IterationIndex)` unwraps;
  /// the JSON serialiser (`solver_status.cpp`) renders it as an int
  /// via `strong::formattable` without any conversion.
  IterationIndex iteration_index {};
  double gap {};  ///< Current relative convergence gap
  double lower_bound {};  ///< Current lower bound
  double upper_bound {};  ///< Current upper bound
  bool converged {};  ///< Whether the solver has converged
  int max_iterations {};  ///< SDDPOptions::max_iterations
  int min_iterations {};  ///< SDDPOptions::min_iterations
  int current_pass {};  ///< 0=idle, 1=forward, 2=backward
  int scenes_done {};  ///< Scenes completed in current pass
  std::string solver {};  ///< Solver identity ("name/version")
  std::string method {};  ///< Planning method ("sddp", "monolithic", …)
  /// Terminal status label written once the solve has ended
  /// ("converged", "max_iterations", "stalled", "stopped", "error",
  /// "simulation_ub_mismatch").  Empty
  /// while the solve is live: the label is then derived from `converged`
  /// / `iteration_index` ("initializing" / "running" / "converged").  A
  /// non-empty value also makes `write_solver_status()` the LAST write
  /// (the monitor's periodic refresh is disabled afterwards).
  std::string final_status {};
  const PhaseGridRecorder* phase_grid {};  ///< Non-owning; null if no grid

  // ── Async scene execution fields (populated only in async mode) ──

  /// Per-scene current iteration index (empty in sync mode).
  std::vector<int> scene_iterations {};
  /// Per-scene state label: "training", "simulation", "done" (empty in sync).
  std::vector<std::string> scene_states {};
  /// Number of scenes that have individually converged.
  int converged_scenes {};
  /// Current iteration spread (max - min across non-done scenes).
  int spread {};
  /// Configured maximum async spread (0 = synchronous).
  int max_async_spread {};
  /// WorkPool queue depth at snapshot time.
  int pool_tasks_pending {};
  /// WorkPool active tasks at snapshot time.
  int pool_tasks_active {};
  /// Current CPU load at snapshot time.
  double pool_cpu_load {};

  // ── Memory and LP task stats ──

  /// System memory usage % at snapshot time.
  double pool_memory_percent {};
  /// Process RSS in MB at snapshot time.
  double pool_process_rss_mb {};
  /// System available memory in MB at snapshot time.
  double pool_available_memory_mb {};
  /// Total LP tasks dispatched so far.
  size_t lp_tasks_dispatched {};
  /// Average CPU % per LP task.
  double avg_lp_task_cpu_pct {};
  /// Average RSS delta (MB) per LP task.
  double avg_lp_task_rss_delta_mb {};

  // ── Backward-pass aperture totals (SDDP; all 0 without apertures) ──

  /// Aperture LPs solved so far in this solve.
  int aperture_solves {};
  /// Aperture LPs dropped as proven infeasible.
  int aperture_infeasible {};
  /// Aperture LPs dropped for another non-optimal status (time limit,
  /// numerical abort, non-optimal).
  int aperture_failed {};
  /// Distinct (scene, phase, aperture) triples dropped in the last
  /// recorded iteration.
  int aperture_dropped_last_iteration {};
  /// Aperture feasibility cuts of the last recorded iteration.
  int aperture_fcuts_last_iteration {};
  /// Infeasible apertures replaced by a feasibility cut.
  int aperture_fcuts {};
  /// Infeasible apertures whose feasibility cut could not be built and
  /// that fell back to drop-and-renormalise (subset of
  /// `aperture_infeasible`).
  int aperture_fcut_fallbacks {};
  /// Distinct (scene, phase, aperture) switched from drop to feasibility
  /// cuts (`aperture_fcut_after_drops`).
  int aperture_fcut_switched {};
  /// Expected cuts of cells with dropped apertures
  /// (`aperture_drop_weighting`): completed with the lower bound,
  /// skipped, and renormalised (possibly invalid) cuts installed.
  int aperture_lb_cuts {};
  int aperture_skipped_cuts {};
  int aperture_renormalised_cuts {};

  /// Simulation-vs-training upper bound check (`simulation_ub_check`):
  /// true = the simulation upper bound departed from the last training
  /// one by more than `convergence_tol`; nullopt = the check did not run.
  std::optional<bool> simulation_ub_mismatch {};

  /// Risk-averse SDDP run (`risk_measure = cvar`): the document's
  /// `"risk_measure"` block, and `gap` written as null.  Empty otherwise.
  std::optional<StatusRiskMeasure> risk_measure {};
};

/// The `"risk_measure"` status block of an SDDP run with options
/// @p opts: set for the nested mean-CVaR (`SDDPOptions::risk_averse()`),
/// empty otherwise.
[[nodiscard]] std::optional<StatusRiskMeasure> sddp_status_risk_measure(
    const SDDPOptions& opts);

/// Build the ITERATION portion of the solver-status document.
///
/// Fills every member that depends on live solver state (top-level
/// scalars, async block, lp_task_stats, per-iteration `history`, and the
/// `phase_grid`) EXCEPT the real-time `pool_*` scalars and the `realtime`
/// block, which the `SolverMonitor` owns and refreshes on its own
/// sampling cadence (`SolverMonitor::fill_realtime()`).
///
/// This is intended to be called on the SOLVER thread, where `results`
/// and `phase_grid` are stable (i.e. the per-iteration synchronisation
/// point), so the monitor thread never touches live solver state.
///
/// @param results         Vector of per-iteration results
/// @param elapsed_seconds Total elapsed time since solve() started
/// @param snapshot        Current solver state snapshot
/// @return The document without the monitor-owned members
[[nodiscard]] SolverStatusDocument build_iteration_status(
    const std::vector<SDDPIterationResult>& results,
    double elapsed_seconds,
    const SolverStatusSnapshot& snapshot);

/// The `"solver_plugins"` entries of the status document: name, path,
/// content SHA-256 (hashed before dlopen) and ELF build-id of every
/// solver plugin loaded by this process.  Empty when none is loaded.
[[nodiscard]] std::vector<StatusPluginReport> solver_plugins_status();

/// Fill the members every status document carries: gtopt version and
/// revision, the run-manifest `audit` reference (when the manifest is
/// on) and the loaded `solver_plugins` (when any).
void fill_status_header(SolverStatusDocument& doc);

/// Register this run in the run-discovery registry (idempotent).
///
/// Normally invoked indirectly via `write_solver_status()`; exposed so the
/// monitor thread can ensure the registry entry exists when it becomes the
/// sole periodic writer.
void register_solver_run(const std::string& filepath);

/// Write solver status JSON to a file.
///
/// Builds the status document (solver state, per-iteration history and
/// real-time workpool statistics) and writes it as JSON atomically (via
/// `SolverMonitor::write_status()`).
///
/// @param filepath        Output JSON file path
/// @param results         Vector of per-iteration results
/// @param elapsed_seconds Total elapsed time since solve() started
/// @param snapshot        Current solver state snapshot
/// Also registers the iteration portion + path with the monitor (via
/// `SolverMonitor::update_status`) so the monitor's background sampling
/// thread keeps rewriting the file every tick with fresh realtime/pool
/// numbers between iterations.  The monitor is the sole periodic writer;
/// this call performs one immediate fresh write at the iteration boundary.
///
/// @param monitor         SolverMonitor for real-time workpool stats
void write_solver_status(const std::string& filepath,
                         const std::vector<SDDPIterationResult>& results,
                         double elapsed_seconds,
                         const SolverStatusSnapshot& snapshot,
                         SolverMonitor& monitor);

}  // namespace gtopt
