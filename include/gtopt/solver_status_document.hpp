/**
 * @file      solver_status_document.hpp
 * @brief     The `solver_status.json` document as plain structs
 * @date      2026-12-05
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `solver_status.json` is read by run_gtopt, gtopt_monitor, the GUI and
 * the web service (`json.load` / `JSON.parse`).  It is built as these
 * structs and serialised by daw_json_link
 * (`include/gtopt/json/json_solver_status.hpp`), never by hand: one
 * struct per JSON object, `std::optional` for a member that is present
 * only in some runs (an empty optional is not written).
 *
 * The header has no daw_json_link dependency, so the header-only
 * `SolverMonitor` can hold a document without pulling the JSON library.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace gtopt
{

/// `"audit"`: the run manifest this status belongs to.
struct RunAuditRef
{
  std::string manifest_id {};
  std::string manifest_file {};
  std::string model_input_hash {};
};

/// One `"solver_plugins"` entry: a solver plugin loaded by the process.
struct StatusPluginReport
{
  std::string name {};
  std::string path {};
  std::string sha256 {};
  std::string build_id {};
};

/// `"async"`: async scene execution state (SDDP, max_async_spread > 0).
struct StatusAsync
{
  int max_async_spread {};
  int converged_scenes {};
  int spread {};
  int pool_tasks_pending {};
  int pool_tasks_active {};
  double pool_cpu_load {};
  std::vector<int> scene_iterations {};
  std::vector<std::string> scene_states {};
};

/// `"lp_task_stats"`: LP task statistics.
struct StatusLpTaskStats
{
  std::uint64_t dispatched {};
  double avg_cpu_pct {};
  double avg_rss_delta_mb {};
};

/// `"aperture_summary"`: backward-pass aperture totals.
struct StatusApertureSummary
{
  int solves {};
  int infeasible {};
  int failed {};
  int dropped_last_iteration {};
  int fcuts_last_iteration {};
  int fcuts {};
  int fcut_fallbacks {};
  int fcut_switched {};
  int lb_cuts {};
  int skipped_cuts {};
  /// Renormalised (possibly invalid) expected cuts installed.
  int renormalised_cuts {};
};

/// `"risk_measure"`: a risk-averse SDDP run (`model_options.risk_measure
/// = "cvar"`, the nested mean-CVaR of the backward pass; experimental).
/// Present only in such runs.  `lower_bound` is then the risk-adjusted
/// value of the policy and `upper_bound` the simulated EXPECTED cost: two
/// different objectives, so `gap` (top level and history) is null.
struct StatusRiskMeasure
{
  std::string measure {};  ///< "cvar"
  double alpha {};  ///< CVaR tail level α
  double weight {};  ///< λ of ρ = (1 − λ)·E + λ·CVaR_α
  /// Meaning of the document's `lower_bound`: "risk_adjusted".
  std::string lower_bound {};
  /// Meaning of the document's `upper_bound`: "expected_cost" (the
  /// simulated expected cost of the policy, not a bound).
  std::string upper_bound {};
  /// What stops the run: "stationary_or_max_iterations".
  std::string stop_rule {};
};

/// One `"solve_bounds"` entry: the lower bound the solver gives for one
/// (scene, phase) LP / MIP of a monolithic run, and the gap of the published
/// objective to it.  Objective-valued members are physical cost units, like
/// `obj_value` of solution.csv.  A member the run does not know is not
/// written (never 0): no bound, no solution, or a solver that does
/// not say whether it relaxed its tolerance.
struct StatusSolveBound
{
  std::int64_t scene {};  ///< SceneUid
  std::int64_t phase {};  ///< PhaseUid
  std::optional<double> objective {};
  std::optional<double> best_bound {};
  std::optional<double> gap_abs {};  ///< objective - best_bound, >= 0
  std::optional<double> gap {};  ///< gap_abs / |objective|
  /// The bound holds only within the solver's tolerances, it is
  /// no proof (empty: no bound).
  std::optional<bool> approximate {};
  /// Estimated error of an approximate bound: the optimum may lie this much
  /// below `best_bound` (empty: no bound, or not approximate).
  std::optional<double> bound_error {};
  std::optional<bool> relaxed_tolerance {};
  /// The MIP was not solved: the bound proves its verified start within the
  /// MIP gap, `bound_error` included (empty: no such start).
  std::optional<bool> mip_skipped {};
};

/// `"boundary"` of a history entry: boundary-cut gap accounting.  The
/// bounds are null when not finite (JSON has no inf / nan).
struct StatusBoundary
{
  std::optional<double> terminal_future_cost {};
  std::optional<double> alpha_offset {};
  std::optional<double> expected_opex {};
  std::optional<double> expected_abs_opex {};
  std::optional<double> corrected_upper_bound {};
  std::optional<double> corrected_gap {};
  std::optional<double> overestimation {};
  bool terminal_in_ub {};
};

/// One `"history"` entry: the result of one SDDP iteration.
struct StatusHistoryEntry
{
  std::int64_t iteration {};
  std::optional<double> lower_bound {};
  /// Master value before the `lower_bound_mode = best` running max (#947).
  std::optional<double> lower_bound_raw {};
  std::optional<double> upper_bound {};
  std::optional<double> agreement_rewards {};
  std::optional<double> upper_bound_net {};
  std::optional<double> gap {};
  bool converged {};
  int cuts_added {};
  int infeasible_cuts_added {};
  int apertures_dropped {};
  int aperture_fcuts {};
  double forward_pass_s {};
  double backward_pass_s {};
  double iteration_s {};
  std::optional<StatusBoundary> boundary {};
  std::vector<std::optional<double>> scene_upper_bounds {};
  std::vector<std::optional<double>> scene_lower_bounds {};
  /// Per-scene iteration snapshot (async mode only).
  std::optional<std::vector<int>> scene_iterations {};
};

/// Cells of one phase-grid row: PhaseUid (as text) -> state letter, in
/// ascending PhaseUid order.
using StatusPhaseGridCells = std::vector<std::pair<std::string, std::string>>;

/// One `"phase_grid"` row: one (iteration, scene).
struct StatusPhaseGridRow
{
  std::int64_t i {};  ///< IterationUid
  std::int64_t s {};  ///< SceneUid
  StatusPhaseGridCells cells {};
};

/// `"phase_grid"`: per-iteration/scene/phase activity.
struct StatusPhaseGrid
{
  std::vector<StatusPhaseGridRow> rows {};
};

/// `"realtime"`: the monitor's sampled history.
struct StatusRealtime
{
  std::vector<double> timestamps {};
  std::vector<double> cpu_loads {};
  std::vector<int> active_workers {};
  std::vector<double> memory_percent {};
  std::vector<double> process_rss_mb {};
  std::vector<double> available_memory_mb {};
};

/// `"progress"`: generic progress of any long computation (an SDDP
/// iteration loop, a DAE / time-domain integration, a sweep of cases,
/// ...).  Every member but `kind` is optional and written only when set,
/// so a producer fills just what it knows.  Two progress measures exist:
/// a continuous one (`t` from `t_start` to `t_end` in `unit`, e.g.
/// simulated seconds) and a discrete one (`done` of `total` items); a
/// reader shows `t / t_end` when both are set, else `done / total`.
/// The counters are cumulative since the computation started.  The block
/// is absent from every document whose producer does not set it, so
/// existing documents are unchanged byte for byte.
struct StatusProgress
{
  /// What is progressing: "dae", "sddp", "sweep", ... (free text, short).
  std::string kind {};
  /// Human-readable label of the current stage ("fault on bus 7", ...).
  std::optional<std::string> label {};
  /// Unit of `t_start` / `t` / `t_end` ("s", "cycles", ...).
  std::optional<std::string> unit {};
  std::optional<double> t_start {};  ///< start of the continuous range
  std::optional<double> t {};  ///< current position
  std::optional<double> t_end {};  ///< end of the continuous range
  std::optional<std::int64_t> done {};  ///< discrete items finished
  std::optional<std::int64_t> total {};  ///< discrete items in all
  std::optional<std::int64_t> steps {};  ///< accepted steps
  std::optional<std::int64_t> rejected {};  ///< rejected steps
  std::optional<std::int64_t> iterations {};  ///< nonlinear iterations
  std::optional<std::int64_t> factorizations {};  ///< matrix factorizations
  std::optional<std::int64_t> events {};  ///< discrete events handled
  std::optional<double> step_size {};  ///< last accepted step (in `unit`)
  /// Estimated wall-clock seconds to completion.
  std::optional<double> eta_s {};
};

/// The whole `solver_status.json` document.
///
/// SDDP fills the iteration members (`build_iteration_status()`), the
/// monolithic method the scene members; the `SolverMonitor` fills the
/// `pool_*` scalars and `realtime` on its own sampling cadence.
struct SolverStatusDocument
{
  int version {1};  ///< File schema version
  std::string gtopt_version {};
  std::string gtopt_revision {};
  std::optional<RunAuditRef> audit {};
  std::optional<double> timestamp {};
  double elapsed_s {};
  std::optional<std::int64_t> pid {};
  std::string status {};
  /// Generic progress block (see `StatusProgress`); empty = not written.
  std::optional<StatusProgress> progress {};
  std::optional<std::int64_t> iteration {};
  std::optional<double> lower_bound {};
  /// Master value before the `lower_bound_mode = best` running max (#947).
  std::optional<double> lower_bound_raw {};
  std::optional<double> upper_bound {};
  std::optional<double> agreement_rewards {};
  std::optional<double> upper_bound_net {};
  std::optional<double> gap {};
  std::optional<bool> converged {};
  /// `simulation_ub_check`: the simulation upper bound departed from the
  /// last training upper bound (absent when the check did not run).
  std::optional<bool> simulation_ub_mismatch {};
  std::optional<int> max_iterations {};
  std::optional<int> min_iterations {};
  std::optional<int> current_pass {};
  std::optional<int> total_scenes {};
  std::optional<int> scenes_done {};
  std::optional<std::vector<double>> scene_times {};
  /// Lower bound and gap of every cell (monolithic, once solved).
  std::optional<std::vector<StatusSolveBound>> solve_bounds {};
  std::optional<std::string> solver {};
  std::optional<std::string> method {};
  std::optional<std::vector<StatusPluginReport>> solver_plugins {};
  std::optional<StatusAsync> async {};
  std::optional<StatusLpTaskStats> lp_task_stats {};
  std::optional<StatusApertureSummary> aperture_summary {};
  /// Risk-averse SDDP run (see `StatusRiskMeasure`); empty otherwise.
  std::optional<StatusRiskMeasure> risk_measure {};
  std::optional<std::vector<StatusHistoryEntry>> history {};
  std::optional<StatusPhaseGrid> phase_grid {};
  std::optional<double> pool_memory_percent {};
  std::optional<double> pool_process_rss_mb {};
  std::optional<double> pool_available_memory_mb {};
  std::optional<StatusRealtime> realtime {};
};

/// @p value rounded to @p digits decimals (the precision the status file
/// always carried), or empty when it is not finite (JSON has no inf/nan).
[[nodiscard]] std::optional<double> status_number(double value,
                                                  int digits) noexcept;

/// @p value rounded to @p digits decimals; 0 when it is not finite.
[[nodiscard]] double status_rounded(double value, int digits) noexcept;

/// Write @p doc to @p path atomically (`write_file_atomic`: unique
/// temporary in the target's directory, rename; path sandbox checks).
/// @p durable = false skips the fsync (periodic refreshes).  Returns the
/// error text on failure; a document that cannot be serialised is an
/// error too.  Planning-free: any program built on gtopt can publish a
/// status document that run_gtopt / gtopt_monitor display.
[[nodiscard]] std::expected<void, std::string> write_solver_status_document(
    const SolverStatusDocument& doc,
    const std::string& path,
    bool durable = true) noexcept;

/// Drop every objective-valued member of @p doc (bounds, `solve_bounds`,
/// gaps, agreement rewards, boundary accounting, per-scene bounds, in the
/// document and its history): the objective carries the offer-cost term in
/// confidential market mode.  Counters, timings, status and versions
/// stay.  `solver_status_to_json` applies it while confidential mode is
/// active.
void redact_confidential_status(SolverStatusDocument& doc) noexcept;

/// The document as pretty-printed JSON (2-space indent, trailing
/// newline).  In confidential market mode the objective-valued members
/// are dropped first (`redact_confidential_status`).  Empty when serialisation
/// fails (out of memory, or a non-finite value in a non-optional double: daw
/// refuses NaN / inf); the status writers then skip the write.  The first
/// failure of a run of failures is logged as a warning.
[[nodiscard]] std::string solver_status_to_json(
    const SolverStatusDocument& doc) noexcept;

}  // namespace gtopt
