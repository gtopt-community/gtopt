/**
 * @file      json_solver_status.hpp
 * @brief     daw_json_link contracts of the `solver_status.json` document
 * @date      2026-12-05
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One contract per struct of `solver_status_document.hpp`.  Member order
 * is the order written; an empty `std::optional` member is not written.
 * That omission is intentional here: an empty optional means "not part
 * of this run" (monolithic vs SDDP members) or "not finite", and the
 * readers use `dict.get(key, default)` (run_gtopt's TUI does arithmetic
 * on `r.get("gap", 0.0)`, which a `null` would break).  Elements of the
 * per-scene bound arrays are written as `null` to keep the positions.
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/solver_status_document.hpp>

namespace daw::json
{

template<>
struct json_data_contract<gtopt::RunAuditRef>
{
  using type = json_member_list<json_link<"manifest_id", std::string>,
                                json_link<"manifest_file", std::string>,
                                json_link<"model_input_hash", std::string>>;

  [[nodiscard]] static auto to_json_data(gtopt::RunAuditRef const& v)
  {
    return std::forward_as_tuple(
        v.manifest_id, v.manifest_file, v.model_input_hash);
  }
};

template<>
struct json_data_contract<gtopt::StatusPluginReport>
{
  using type = json_member_list<json_link<"name", std::string>,
                                json_link<"path", std::string>,
                                json_link<"sha256", std::string>,
                                json_link<"build_id", std::string>>;

  [[nodiscard]] static auto to_json_data(gtopt::StatusPluginReport const& v)
  {
    return std::forward_as_tuple(v.name, v.path, v.sha256, v.build_id);
  }
};

template<>
struct json_data_contract<gtopt::StatusAsync>
{
  using type =
      json_member_list<json_link<"max_async_spread", int>,
                       json_link<"converged_scenes", int>,
                       json_link<"spread", int>,
                       json_link<"pool_tasks_pending", int>,
                       json_link<"pool_tasks_active", int>,
                       json_link<"pool_cpu_load", double>,
                       json_link<"scene_iterations", std::vector<int>>,
                       json_link<"scene_states", std::vector<std::string>>>;

  [[nodiscard]] static auto to_json_data(gtopt::StatusAsync const& v)
  {
    return std::forward_as_tuple(v.max_async_spread,
                                 v.converged_scenes,
                                 v.spread,
                                 v.pool_tasks_pending,
                                 v.pool_tasks_active,
                                 v.pool_cpu_load,
                                 v.scene_iterations,
                                 v.scene_states);
  }
};

template<>
struct json_data_contract<gtopt::StatusLpTaskStats>
{
  using type = json_member_list<json_link<"dispatched", std::uint64_t>,
                                json_link<"avg_cpu_pct", double>,
                                json_link<"avg_rss_delta_mb", double>>;

  [[nodiscard]] static auto to_json_data(gtopt::StatusLpTaskStats const& v)
  {
    return std::forward_as_tuple(
        v.dispatched, v.avg_cpu_pct, v.avg_rss_delta_mb);
  }
};

template<>
struct json_data_contract<gtopt::StatusApertureSummary>
{
  using type = json_member_list<json_link<"solves", int>,
                                json_link<"infeasible", int>,
                                json_link<"failed", int>,
                                json_link<"dropped_last_iteration", int>,
                                json_link<"fcuts_last_iteration", int>,
                                json_link<"fcuts", int>,
                                json_link<"fcut_fallbacks", int>,
                                json_link<"fcut_switched", int>,
                                json_link<"lb_cuts", int>,
                                json_link<"skipped_cuts", int>,
                                json_link<"renormalised_cuts", int>>;

  [[nodiscard]] static auto to_json_data(gtopt::StatusApertureSummary const& v)
  {
    return std::forward_as_tuple(v.solves,
                                 v.infeasible,
                                 v.failed,
                                 v.dropped_last_iteration,
                                 v.fcuts_last_iteration,
                                 v.fcuts,
                                 v.fcut_fallbacks,
                                 v.fcut_switched,
                                 v.lb_cuts,
                                 v.skipped_cuts,
                                 v.renormalised_cuts);
  }
};

template<>
struct json_data_contract<gtopt::StatusRiskMeasure>
{
  using type = json_member_list<json_link<"measure", std::string>,
                                json_link<"alpha", double>,
                                json_link<"weight", double>,
                                json_link<"lower_bound", std::string>,
                                json_link<"upper_bound", std::string>,
                                json_link<"stop_rule", std::string>>;

  [[nodiscard]] static auto to_json_data(gtopt::StatusRiskMeasure const& v)
  {
    return std::forward_as_tuple(v.measure,
                                 v.alpha,
                                 v.weight,
                                 v.lower_bound,
                                 v.upper_bound,
                                 v.stop_rule);
  }
};

template<>
struct json_data_contract<gtopt::StatusSolveBound>
{
  using type =
      json_member_list<json_link<"scene", std::int64_t>,
                       json_link<"phase", std::int64_t>,
                       json_link<"objective", std::optional<double>>,
                       json_link<"best_bound", std::optional<double>>,
                       json_link<"gap_abs", std::optional<double>>,
                       json_link<"gap", std::optional<double>>,
                       json_link<"approximate", std::optional<bool>>,
                       json_link<"bound_error", std::optional<double>>,
                       json_link<"relaxed_tolerance", std::optional<bool>>,
                       json_link<"mip_skipped", std::optional<bool>>>;

  [[nodiscard]] static auto to_json_data(gtopt::StatusSolveBound const& v)
  {
    return std::forward_as_tuple(v.scene,
                                 v.phase,
                                 v.objective,
                                 v.best_bound,
                                 v.gap_abs,
                                 v.gap,
                                 v.approximate,
                                 v.bound_error,
                                 v.relaxed_tolerance,
                                 v.mip_skipped);
  }
};

template<>
struct json_data_contract<gtopt::StatusBoundary>
{
  using type = json_member_list<
      json_link<"terminal_future_cost", std::optional<double>>,
      json_link<"alpha_offset", std::optional<double>>,
      json_link<"expected_opex", std::optional<double>>,
      json_link<"expected_abs_opex", std::optional<double>>,
      json_link<"corrected_upper_bound", std::optional<double>>,
      json_link<"corrected_gap", std::optional<double>>,
      json_link<"overestimation", std::optional<double>>,
      json_link<"terminal_in_ub", bool>>;

  [[nodiscard]] static auto to_json_data(gtopt::StatusBoundary const& v)
  {
    return std::forward_as_tuple(v.terminal_future_cost,
                                 v.alpha_offset,
                                 v.expected_opex,
                                 v.expected_abs_opex,
                                 v.corrected_upper_bound,
                                 v.corrected_gap,
                                 v.overestimation,
                                 v.terminal_in_ub);
  }
};

template<>
struct json_data_contract<gtopt::StatusHistoryEntry>
{
  using type = json_member_list<
      json_link<"iteration", std::int64_t>,
      json_link<"lower_bound", std::optional<double>>,
      json_link<"lower_bound_raw", std::optional<double>>,
      json_link<"upper_bound", std::optional<double>>,
      json_link<"agreement_rewards", std::optional<double>>,
      json_link<"upper_bound_net", std::optional<double>>,
      json_link<"gap", std::optional<double>>,
      json_link<"converged", bool>,
      json_link<"cuts_added", int>,
      json_link<"infeasible_cuts_added", int>,
      json_link<"apertures_dropped", int>,
      json_link<"aperture_fcuts", int>,
      json_link<"forward_pass_s", double>,
      json_link<"backward_pass_s", double>,
      json_link<"iteration_s", double>,
      json_link<"boundary", std::optional<gtopt::StatusBoundary>>,
      json_array<"scene_upper_bounds",
                 json_number_null_no_name<std::optional<double>>,
                 std::vector<std::optional<double>>>,
      json_array<"scene_lower_bounds",
                 json_number_null_no_name<std::optional<double>>,
                 std::vector<std::optional<double>>>,
      json_array_null<"scene_iterations", std::optional<std::vector<int>>>>;

  [[nodiscard]] static auto to_json_data(gtopt::StatusHistoryEntry const& v)
  {
    return std::forward_as_tuple(v.iteration,
                                 v.lower_bound,
                                 v.lower_bound_raw,
                                 v.upper_bound,
                                 v.agreement_rewards,
                                 v.upper_bound_net,
                                 v.gap,
                                 v.converged,
                                 v.cuts_added,
                                 v.infeasible_cuts_added,
                                 v.apertures_dropped,
                                 v.aperture_fcuts,
                                 v.forward_pass_s,
                                 v.backward_pass_s,
                                 v.iteration_s,
                                 v.boundary,
                                 v.scene_upper_bounds,
                                 v.scene_lower_bounds,
                                 v.scene_iterations);
  }
};

template<>
struct json_data_contract<gtopt::StatusPhaseGridRow>
{
  using type = json_member_list<json_link<"i", std::int64_t>,
                                json_link<"s", std::int64_t>,
                                json_key_value<"cells",
                                               gtopt::StatusPhaseGridCells,
                                               std::string,
                                               std::string>>;

  [[nodiscard]] static auto to_json_data(gtopt::StatusPhaseGridRow const& v)
  {
    return std::forward_as_tuple(v.i, v.s, v.cells);
  }
};

template<>
struct json_data_contract<gtopt::StatusPhaseGrid>
{
  using type = json_member_list<
      json_link<"rows", std::vector<gtopt::StatusPhaseGridRow>>>;

  [[nodiscard]] static auto to_json_data(gtopt::StatusPhaseGrid const& v)
  {
    return std::forward_as_tuple(v.rows);
  }
};

template<>
struct json_data_contract<gtopt::StatusRealtime>
{
  using type =
      json_member_list<json_link<"timestamps", std::vector<double>>,
                       json_link<"cpu_loads", std::vector<double>>,
                       json_link<"active_workers", std::vector<int>>,
                       json_link<"memory_percent", std::vector<double>>,
                       json_link<"process_rss_mb", std::vector<double>>,
                       json_link<"available_memory_mb", std::vector<double>>>;

  [[nodiscard]] static auto to_json_data(gtopt::StatusRealtime const& v)
  {
    return std::forward_as_tuple(v.timestamps,
                                 v.cpu_loads,
                                 v.active_workers,
                                 v.memory_percent,
                                 v.process_rss_mb,
                                 v.available_memory_mb);
  }
};

template<>
struct json_data_contract<gtopt::StatusProgress>
{
  using type =
      json_member_list<json_link<"kind", std::string>,
                       json_link<"label", std::optional<std::string>>,
                       json_link<"unit", std::optional<std::string>>,
                       json_link<"t_start", std::optional<double>>,
                       json_link<"t", std::optional<double>>,
                       json_link<"t_end", std::optional<double>>,
                       json_link<"done", std::optional<std::int64_t>>,
                       json_link<"total", std::optional<std::int64_t>>,
                       json_link<"steps", std::optional<std::int64_t>>,
                       json_link<"rejected", std::optional<std::int64_t>>,
                       json_link<"iterations", std::optional<std::int64_t>>,
                       json_link<"factorizations", std::optional<std::int64_t>>,
                       json_link<"events", std::optional<std::int64_t>>,
                       json_link<"step_size", std::optional<double>>,
                       json_link<"eta_s", std::optional<double>>>;

  [[nodiscard]] static auto to_json_data(gtopt::StatusProgress const& v)
  {
    return std::forward_as_tuple(v.kind,
                                 v.label,
                                 v.unit,
                                 v.t_start,
                                 v.t,
                                 v.t_end,
                                 v.done,
                                 v.total,
                                 v.steps,
                                 v.rejected,
                                 v.iterations,
                                 v.factorizations,
                                 v.events,
                                 v.step_size,
                                 v.eta_s);
  }
};

template<>
struct json_data_contract<gtopt::SolverStatusDocument>
{
  using type = json_member_list<
      json_link<"version", int>,
      json_link<"gtopt_version", std::string>,
      json_link<"gtopt_revision", std::string>,
      json_link<"audit", std::optional<gtopt::RunAuditRef>>,
      json_link<"timestamp", std::optional<double>>,
      json_link<"elapsed_s", double>,
      json_link<"pid", std::optional<std::int64_t>>,
      json_link<"status", std::string>,
      json_link<"progress", std::optional<gtopt::StatusProgress>>,
      json_link<"iteration", std::optional<std::int64_t>>,
      json_link<"lower_bound", std::optional<double>>,
      json_link<"lower_bound_raw", std::optional<double>>,
      json_link<"upper_bound", std::optional<double>>,
      json_link<"agreement_rewards", std::optional<double>>,
      json_link<"upper_bound_net", std::optional<double>>,
      json_link<"gap", std::optional<double>>,
      json_link<"converged", std::optional<bool>>,
      json_link<"simulation_ub_mismatch", std::optional<bool>>,
      json_link<"max_iterations", std::optional<int>>,
      json_link<"min_iterations", std::optional<int>>,
      json_link<"current_pass", std::optional<int>>,
      json_link<"total_scenes", std::optional<int>>,
      json_link<"scenes_done", std::optional<int>>,
      json_array_null<"scene_times", std::optional<std::vector<double>>>,
      json_array_null<"solve_bounds",
                      std::optional<std::vector<gtopt::StatusSolveBound>>>,
      json_link<"solver", std::optional<std::string>>,
      json_link<"method", std::optional<std::string>>,
      json_array_null<"solver_plugins",
                      std::optional<std::vector<gtopt::StatusPluginReport>>>,
      json_link<"async", std::optional<gtopt::StatusAsync>>,
      json_link<"lp_task_stats", std::optional<gtopt::StatusLpTaskStats>>,
      json_link<"aperture_summary",
                std::optional<gtopt::StatusApertureSummary>>,
      json_link<"risk_measure", std::optional<gtopt::StatusRiskMeasure>>,
      json_array_null<"history",
                      std::optional<std::vector<gtopt::StatusHistoryEntry>>>,
      json_link<"phase_grid", std::optional<gtopt::StatusPhaseGrid>>,
      json_link<"pool_memory_percent", std::optional<double>>,
      json_link<"pool_process_rss_mb", std::optional<double>>,
      json_link<"pool_available_memory_mb", std::optional<double>>,
      json_link<"realtime", std::optional<gtopt::StatusRealtime>>>;

  [[nodiscard]] static auto to_json_data(gtopt::SolverStatusDocument const& v)
  {
    return std::forward_as_tuple(v.version,
                                 v.gtopt_version,
                                 v.gtopt_revision,
                                 v.audit,
                                 v.timestamp,
                                 v.elapsed_s,
                                 v.pid,
                                 v.status,
                                 v.progress,
                                 v.iteration,
                                 v.lower_bound,
                                 v.lower_bound_raw,
                                 v.upper_bound,
                                 v.agreement_rewards,
                                 v.upper_bound_net,
                                 v.gap,
                                 v.converged,
                                 v.simulation_ub_mismatch,
                                 v.max_iterations,
                                 v.min_iterations,
                                 v.current_pass,
                                 v.total_scenes,
                                 v.scenes_done,
                                 v.scene_times,
                                 v.solve_bounds,
                                 v.solver,
                                 v.method,
                                 v.solver_plugins,
                                 v.async,
                                 v.lp_task_stats,
                                 v.aperture_summary,
                                 v.risk_measure,
                                 v.history,
                                 v.phase_grid,
                                 v.pool_memory_percent,
                                 v.pool_process_rss_mb,
                                 v.pool_available_memory_mb,
                                 v.realtime);
  }
};

}  // namespace daw::json
