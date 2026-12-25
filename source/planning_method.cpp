/**
 * @file      planning_method.cpp
 * @brief     Factory for planning method instances (monolithic, SDDP, cascade)
 * @date      2026-03-09
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

#include <gtopt/cascade_method.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/monolithic_method.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/planning_method.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/run_control.hpp>
#include <gtopt/sddp_forward_crossover.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/solver_registry.hpp>

namespace gtopt
{

namespace
{

/// `sddp_options.sentinel_file`, or "" when a path sandbox is active and
/// the path lies outside it (a case must not probe files outside the
/// sandbox, even by existence).  Relative paths stay relative to the
/// working directory, as before.
[[nodiscard]] std::string confined_sentinel_file(
    const PlanningOptionsLP& options)
{
  std::string sentinel {options.sddp_sentinel_file()};
  if (sentinel.empty() || !path_sandbox_active()) {
    return sentinel;
  }
  if (auto ok = sandbox_check(sentinel, SandboxAccess::read); !ok) {
    SPDLOG_WARN(
        "sddp_options.sentinel_file {} ignored: outside the path sandbox "
        "({})",
        sentinel,
        ok.error());
    return {};
  }
  return sentinel;
}

/// Populate a fresh `SDDPOptions` from a `PlanningOptionsLP`.
///
/// Shared by the SDDP and cascade dispatch branches — both need the
/// full ~50-field wiring.  Prior to this helper, the two branches
/// each inlined the wiring, producing ~130 lines of near-duplicate
/// code that drifted over time (e.g. a field added to one branch
/// and forgotten in the other).  The characterisation snapshot test
/// at `test/source/test_planning_method_dispatch.cpp` asserts each
/// field's value for both default and override scenarios so a silent
/// drop is caught at test time.
[[nodiscard]] auto build_sddp_options(const PlanningOptionsLP& options)
    -> SDDPOptions
{
  SDDPOptions sddp_opts;

  // Iteration control
  sddp_opts.max_iterations = options.sddp_max_iterations();
  sddp_opts.min_iterations = options.sddp_min_iterations();
  sddp_opts.convergence_tol = options.sddp_convergence_tol();
  sddp_opts.convergence_mode = options.sddp_convergence_mode();
  sddp_opts.stationary_tol = options.sddp_stationary_tol();
  sddp_opts.stationary_window = options.sddp_stationary_window();
  sddp_opts.convergence_confidence = options.sddp_convergence_confidence();
  sddp_opts.stationary_lb_tol = options.sddp_stationary_lb_tol();
  sddp_opts.stationary_stop_with_fcuts =
      options.sddp_stationary_stop_with_fcuts();
  sddp_opts.stationary_gap_floor = options.sddp_stationary_gap_floor();
  sddp_opts.stationary_bound = options.sddp_stationary_bound();
  sddp_opts.stationary_ub_best_filter =
      options.sddp_stationary_ub_best_filter();
  sddp_opts.stationary_ub_best_filter_user_set =
      options.sddp_stationary_ub_best_filter_is_set();
  sddp_opts.stationary_ub_best_max_gap =
      options.sddp_stationary_ub_best_max_gap();
  sddp_opts.stationary_window_scope = options.sddp_stationary_window_scope();
  sddp_opts.cut_audit_oracle = options.sddp_cut_audit_oracle();
  sddp_opts.cut_sharing_sync = options.sddp_cut_sharing_sync();
  sddp_opts.exchangeability_check = options.sddp_exchangeability_check();
  sddp_opts.shared_root_phase = options.sddp_shared_root_phase();
  sddp_opts.terminal_failure_threshold =
      options.sddp_terminal_failure_threshold();
  sddp_opts.forward_fail_stop = options.sddp_forward_fail_stop();
  sddp_opts.forward_no_progress_stop = options.sddp_forward_no_progress_stop();
  sddp_opts.forward_snap_tol = options.sddp_forward_snap_tol();
  sddp_opts.forward_tolerance_factor = options.sddp_forward_tolerance_factor();
  sddp_opts.forward_roundoff_factor = options.sddp_forward_roundoff_factor();
  sddp_opts.fcut_inward_margin = options.sddp_fcut_inward_margin();
  sddp_opts.multi_cut_projection = options.sddp_multi_cut_projection();
  sddp_opts.fcut_deepen = options.sddp_fcut_deepen();
  sddp_opts.fcut_skip_implied = options.sddp_fcut_skip_implied();
  sddp_opts.cut_sign_check = options.sddp_cut_sign_check();
  sddp_opts.fcut_box_check = options.sddp_fcut_box_check();
  sddp_opts.elastic_algorithm = options.sddp_elastic_algorithm();
  sddp_opts.elastic_second_pass = options.sddp_elastic_second_pass();
  sddp_opts.forward_accept_elastic = options.sddp_forward_accept_elastic();
  // The accepted elastic repair invents state energy: priced at the
  // system VOLL (`elastic_voll()`: the global `demand_fail_cost`, else the
  // largest per-demand `Demand.fcost`, floored at 1 USD/MWh), the same
  // price as every elastic slack.  The raw `demand_fail_cost()` was 0 in
  // cases with per-demand `fcost`, which priced the repair at 0.
  sddp_opts.forward_accept_price = options.elastic_voll();
  sddp_opts.elastic_energy_alpha = options.sddp_elastic_energy_alpha();
  sddp_opts.elastic_base_cost = options.sddp_elastic_base_cost();
  sddp_opts.fcut_strip_edge_duals = options.sddp_fcut_strip_edge_duals();
  sddp_opts.fcut_slack_cost_factor = options.sddp_fcut_slack_cost_factor();
  sddp_opts.fcut_edge_nudge_shrink = options.sddp_fcut_edge_nudge_shrink();
  sddp_opts.fcut_edge_dual_mode = options.sddp_fcut_edge_dual_mode();
  sddp_opts.cut_coeff_rel_eps = options.sddp_cut_coeff_rel_eps();
  sddp_opts.cut_coeff_safe_drop = options.sddp_cut_coeff_safe_drop();
  sddp_opts.forward_infeas_rollback = options.sddp_forward_infeas_rollback();
  sddp_opts.forward_infeas_rollback_scope =
      options.sddp_forward_infeas_rollback_scope();
  sddp_opts.backward_resolve_target = options.sddp_backward_resolve_target();
  sddp_opts.aperture_cut_resolve = options.sddp_aperture_cut_resolve();
  // Nested mean-CVaR of the backward pass (`risk_measure = cvar`,
  // experimental; `include/gtopt/sddp_nested_cvar.hpp`).  The default
  // `expected` keeps every cut as before.
  sddp_opts.risk_measure = options.risk_measure();
  sddp_opts.cvar_alpha = options.cvar_alpha();
  sddp_opts.cvar_weight = options.cvar_weight();

  // Simulation mode: forward-only evaluation, no training, no cut saving
  const bool simulation_mode = options.sddp_simulation_mode();
  if (simulation_mode) {
    sddp_opts.max_iterations = 0;
    sddp_opts.save_per_iteration = false;
    sddp_opts.save_simulation_cuts = false;
  }

  // Advanced tuning
  sddp_opts.elastic_penalty = options.sddp_elastic_penalty();
  sddp_opts.elastic_filter_mode = options.sddp_elastic_mode_enum();
  sddp_opts.fact_eps = options.sddp_fact_eps();
  sddp_opts.fact_max_cycles = options.sddp_fact_max_cycles();
  sddp_opts.fcut_log = options.sddp_fcut_log();
  sddp_opts.cut_coeff_eps = options.sddp_cut_coeff_eps();
  sddp_opts.multi_cut_threshold = options.sddp_multi_cut_threshold();
  sddp_opts.apertures = options.sddp_apertures();
  sddp_opts.num_apertures = options.sddp_num_apertures();
  sddp_opts.aperture_selection_mode = options.sddp_aperture_selection_mode();
  sddp_opts.aperture_quantile = options.sddp_aperture_quantile();
  sddp_opts.aperture_solve_order = options.sddp_aperture_solve_order();
  sddp_opts.dependent_hydrology_mode = options.sddp_dependent_hydrology_mode();
  sddp_opts.aperture_timeout = options.sddp_aperture_timeout();
  sddp_opts.save_aperture_lp = options.sddp_save_aperture_lp();
  sddp_opts.lp_debug_passes = std::string(options.sddp_lp_debug_passes());
  sddp_opts.aperture_use_manual_clone =
      options.sddp_aperture_use_manual_clone();
  sddp_opts.release_backends = options.sddp_release_backends();
  sddp_opts.free_solver_scratch = options.sddp_free_solver_scratch();
  sddp_opts.release_after_alpha = options.sddp_release_after_alpha();
  sddp_opts.share_cell_scales = options.sddp_share_cell_scales();
  sddp_opts.aperture_chunk_mode = options.sddp_aperture_chunk_mode();
  sddp_opts.aperture_chunk_size = options.sddp_aperture_chunk_size();
  sddp_opts.aperture_solve_mode = options.sddp_aperture_solve_mode();
  sddp_opts.aperture_screen_count = options.sddp_aperture_screen_count();
  sddp_opts.aperture_seed_basis = options.sddp_aperture_seed_basis();
  sddp_opts.aperture_warm_presolve = options.sddp_aperture_warm_presolve();
  sddp_opts.backward_update_lp = options.sddp_backward_update_lp();
  sddp_opts.aperture_dedup = options.sddp_aperture_dedup();
  sddp_opts.aperture_infeasibility = options.sddp_aperture_infeasibility();
  sddp_opts.aperture_fcut_sharing = options.sddp_aperture_fcut_sharing();
  sddp_opts.aperture_fcut_after_drops =
      options.sddp_aperture_fcut_after_drops();
  sddp_opts.aperture_drop_weighting = options.sddp_aperture_drop_weighting();
  sddp_opts.aperture_failure_dump = options.sddp_aperture_failure_dump();
  sddp_opts.aperture_failure_dump_max =
      options.sddp_aperture_failure_dump_max();
  sddp_opts.aperture_rescue = options.sddp_aperture_rescue();
  sddp_opts.aperture_timeout_retry = options.sddp_aperture_timeout_retry();
  sddp_opts.aperture_fcut_cell_cut = options.sddp_aperture_fcut_cell_cut();
  sddp_opts.aperture_failure_value = options.sddp_aperture_failure_value();
  sddp_opts.aperture_fcut_eps = options.sddp_aperture_fcut_eps();
  sddp_opts.aperture_fcut_max_repeats =
      options.sddp_aperture_fcut_max_repeats();
  sddp_opts.aperture_fcut_repeat_tol = options.sddp_aperture_fcut_repeat_tol();
  sddp_opts.aperture_fcut_dump_after = options.sddp_aperture_fcut_dump_after();
  sddp_opts.aperture_drop_tolerance = options.sddp_aperture_drop_tolerance();
  sddp_opts.infeasibility_dump_after = options.sddp_infeasibility_dump_after();
  sddp_opts.infeasibility_dump_iis = options.sddp_infeasibility_dump_iis();
  sddp_opts.infeasibility_dump_factor =
      options.sddp_infeasibility_dump_factor();
  sddp_opts.infeasibility_dump_keep = options.sddp_infeasibility_dump_keep();
  sddp_opts.infeasibility_dump_max_mb =
      options.sddp_infeasibility_dump_max_mb();
  sddp_opts.aperture_fcut_reduced_iterations =
      options.sddp_aperture_fcut_reduced_iterations();
  sddp_opts.feasibility_cut_links = options.sddp_feasibility_cut_links();
  sddp_opts.basis_cross_mode = options.sddp_basis_cross_mode();
  // Backend-conditional default (`solver_defaults_to_full_cross`): an
  // UNSET value resolves to `full_cross` on the backends with basis
  // save/restore.  HiGHS (perf/highs-hotstart, issue #1076): with `off`
  // every pass re-solves cold (`choose` -> IPM+crossover) while a seed
  // makes it a warm dual re-solve, -30..-32 % solver time with identical
  // convergence (gtopt 1.4 + HiGHS 1.16.1).  CPLEX (2026-12-19): since
  // the backward chain start is seeded from the forward basis whatever the
  // mode (`backward_seed_source = auto`), the only difference left is the
  // forward solve itself, and a dual simplex off the backward basis
  // (`forward_param_profile = warm`) beats a cold barrier + crossover on
  // a national 2y case with the same bounds (perf/sddp-cplex-forward-
  // full-cross).  Every other backend keeps `off`.  Only an UNSET option
  // is overridden -- an explicit value (even `off`) always wins.  With no
  // pin, consult the registry default (GTOPT_SOLVER env / priority);
  // `available_solvers()` guards the unit-test case of no solver plugins
  // loaded at all (`default_solver()` would throw).
  if (!options.sddp_basis_cross_mode_raw().has_value()) {
    const std::string_view pinned = options.lp_solver_name();
    auto& registry = SolverRegistry::instance();
    const std::string_view backend =
        (pinned.empty() && !registry.available_solvers().empty())
        ? registry.default_solver()
        : pinned;
    if (solver_defaults_to_full_cross(backend)) {
      sddp_opts.basis_cross_mode = BasisCrossMode::full_cross;
    }
  }
  sddp_opts.forward_param_profile = options.sddp_forward_param_profile();
  sddp_opts.forward_warm_fallback_ratio =
      options.sddp_forward_warm_fallback_ratio();
  sddp_opts.backward_seed_source = options.sddp_backward_seed_source();
  sddp_opts.backward_warm_fallback_ratio =
      options.sddp_backward_warm_fallback_ratio();
  sddp_opts.aperture_timeout_barrier_factor =
      options.sddp_aperture_timeout_barrier_factor();
  sddp_opts.aperture_barrier_after_timeouts =
      options.sddp_aperture_barrier_after_timeouts();
  sddp_opts.aperture_timeout_floor = options.sddp_aperture_timeout_floor();
  sddp_opts.aperture_barrier_reset = options.sddp_aperture_barrier_reset();
  sddp_opts.forward_crossover_with_simulation =
      options.sddp_forward_crossover_with_simulation();
  sddp_opts.algorithm_switch_iteration =
      options.sddp_algorithm_switch_iteration();
  sddp_opts.algorithm_after_switch = options.sddp_algorithm_after_switch();
  sddp_opts.simulation_ub_check = options.sddp_simulation_ub_check();
  sddp_opts.max_cuts_per_phase = options.sddp_max_cuts_per_phase();
  sddp_opts.cut_prune_interval = options.sddp_cut_prune_interval();
  sddp_opts.prune_dual_threshold = options.sddp_prune_dual_threshold();
  sddp_opts.single_cut_storage = options.sddp_single_cut_storage();
  sddp_opts.max_stored_cuts = options.sddp_max_stored_cuts();
  sddp_opts.cut_filter_mode = options.sddp_cut_filter_mode();
  sddp_opts.cut_filter_interval = options.sddp_cut_filter_interval();
  sddp_opts.cut_filter_keep_recent_iters =
      options.sddp_cut_filter_keep_recent_iters();
  sddp_opts.cut_filter_min_cell_cuts = options.sddp_cut_filter_min_cell_cuts();
  sddp_opts.cut_filter_tol = options.sddp_cut_filter_tol();
  sddp_opts.low_memory_mode = options.sddp_low_memory();
  sddp_opts.memory_codec = options.sddp_memory_codec();
  sddp_opts.memory_checksum = options.sddp_memory_checksum();
  sddp_opts.basis_storage =
      options.basis_storage(sddp_opts.low_memory_mode, sddp_opts.memory_codec);
  sddp_opts.scale_alpha = options.sddp_scale_alpha();

  // Cut sharing and files.  Place the cuts directory inside the output
  // directory so all solver output is self-contained.
  sddp_opts.cut_sharing = options.sddp_cut_sharing_mode_enum();
  sddp_opts.forward_sampling = options.sddp_forward_sampling_mode_enum();
  sddp_opts.lower_bound_mode = options.sddp_lower_bound_mode();
  sddp_opts.integer_cuts = options.sddp_integer_cuts_mode_enum();
  sddp_opts.strengthened_mip_time_limit =
      options.sddp_strengthened_mip_time_limit();
  // Markov-chain configuration (consulted only under
  // cut_sharing = markov; validated by SDDPMethod::initialize_solver).
  sddp_opts.markov = make_markov_config(options.sddp_markov_states(),
                                        options.sddp_markov_transition());
  sddp_opts.cut_drain_mode = options.sddp_cut_drain_mode();
  sddp_opts.stop_simulation_mode = options.sddp_stop_simulation_mode();
  sddp_opts.stateless_mode = options.sddp_stateless_mode();
  sddp_opts.cut_dedup = options.sddp_cut_dedup();
  const auto output_dir_sv = options.output_directory();
  const auto cut_dir =
      (std::filesystem::path(output_dir_sv.empty() ? "output"
                                                   : std::string(output_dir_sv))
       / options.sddp_cut_directory())
          .string();
  sddp_opts.cuts_output_file =
      (std::filesystem::path(cut_dir) / sddp_file::combined_cuts).string();

  sddp_opts.cut_recovery_mode = options.sddp_cut_recovery_mode_enum();
  sddp_opts.recovery_mode = options.sddp_recovery_mode_enum();
  if (!simulation_mode) {
    sddp_opts.save_per_iteration = options.sddp_save_per_iteration();
  }

  if (const auto cuts_input = options.sddp_cuts_input_file();
      !cuts_input.empty())
  {
    sddp_opts.cuts_input_file = cuts_input;
  }
  // Boundary (future-cost) cuts are NOT wired from `sddp_options`: the
  // active FutureCost element is their single source, read by SDDPMethod
  // itself (`apply_future_cost_config`).  The legacy `sddp_options.boundary_*`
  // keys were translated into that element at planning load.

  // ``named_cuts_file`` retired 2026-05 — internal hot-start cuts
  // come from ``cuts_input_file`` (Parquet) above.

  sddp_opts.sentinel_file = confined_sentinel_file(options);
  sddp_opts.setup_honours_stop = options.sddp_setup_honours_stop();
  sddp_opts.hot_start_cuts_persist = options.sddp_hot_start_cuts_persist();
  sddp_opts.api_stop_auth = options.sddp_api_stop_auth();

  // Logging and API.  The stop-request file lets the webservice trigger
  // a graceful stop without using the raw sentinel path.
  sddp_opts.log_directory = std::string(options.log_directory());
  sddp_opts.lp_debug = options.lp_debug();
  sddp_opts.lp_error = options.lp_error();
  sddp_opts.lp_debug_compression = std::string(options.lp_compression());
  sddp_opts.lp_debug_scene_min = options.lp_debug_scene_min();
  sddp_opts.lp_debug_scene_max = options.lp_debug_scene_max();
  sddp_opts.lp_debug_phase_min = options.lp_debug_phase_min();
  sddp_opts.lp_debug_phase_max = options.lp_debug_phase_max();
  sddp_opts.enable_api = options.sddp_api_enabled();
  if (const auto output_dir = options.output_directory(); !output_dir.empty()) {
    sddp_opts.api_status_file =
        (std::filesystem::path(output_dir) / "solver_status.json").string();
    sddp_opts.api_stop_request_file =
        (std::filesystem::path(output_dir) / sddp_file::stop_request).string();
  }

  // Simulation mode: clear output file to suppress all cut persistence.
  // A hot start (`--hot-start` / cut_recovery_mode != none, recovery_mode
  // >= cuts) with no explicit cuts_input_file loads the cut directory,
  // which `SDDPMethod` derives from cuts_output_file: clearing it made a
  // simulation_mode hot start load NO cut. Keep the
  // directory for the hot start: it loads the per-scene cut files there
  // as a training hot start does (the combined file as cuts_input_file
  // would give every scene the cuts of all scenes).
  if (simulation_mode) {
    if (sddp_opts.cut_recovery_mode != HotStartMode::none
        && !sddp_opts.cuts_output_file.empty())
    {
      sddp_opts.hot_start_cut_directory =
          std::filesystem::path(sddp_opts.cuts_output_file)
              .parent_path()
              .string();
    }
    sddp_opts.cuts_output_file.clear();
  }

  // Async + work-pool resource limits
  sddp_opts.max_async_spread = options.sddp_max_async_spread();
  sddp_opts.pool_cpu_factor = options.sddp_pool_cpu_factor();
  sddp_opts.pool_cpu_factor_user_set = options.sddp_pool_cpu_factor_is_set();
  sddp_opts.pool_memory_limit_mb = options.sddp_pool_memory_limit_mb();

  // Wire solve_timeout from forward solver's time_limit (if set)
  if (const auto fwd_solver = options.sddp_forward_solver_options();
      fwd_solver.time_limit)
  {
    sddp_opts.solve_timeout = *fwd_solver.time_limit;
  }

  // Wire forward/backward solver options (pre-merged with global).
  // NOTE: SolverOptions::memory_emphasis is independent of
  // sddp_options.low_memory_mode — callers must set it explicitly per
  // pass if they want the backend's native memory-emphasis mode.
  sddp_opts.forward_solver_options = options.sddp_forward_solver_options();
  sddp_opts.backward_solver_options = options.sddp_backward_solver_options();

  return sddp_opts;
}

}  // namespace

// ─── Factory ────────────────────────────────────────────────────────────────

std::unique_ptr<PlanningMethod> make_planning_method(
    const PlanningOptionsLP& options, size_t num_phases)
{
  // Validate enum option strings and warn about unknown values
  for (const auto& w : PlanningOptionsLP::validate_enum_options()) {
    SPDLOG_WARN("Options: {}", w);
  }

  // Run-control API: the mode every status writer gives
  // solver_status.json (process-wide; one planning per process).
  set_api_status_mode(options.sddp_api_status_mode());

  // The in-process AC checks run after each monolithic (scene, phase)
  // solve only (`PlanningLP::resolve_scene_phases`); the SDDP / cascade
  // solve paths do not call them, so say so instead of a silent no-op.
  const auto warn_ac_monolithic_only = [&](std::string_view method)
  {
    const auto& mo = options.model_options();
    for (const auto& [key, value] :
         {std::pair {std::string_view {"ac_check"}, mo.ac_check},
          std::pair {std::string_view {"ldf_ac_check"}, mo.ldf_ac_check}})
    {
      if (value && *value != "off") {
        SPDLOG_WARN(
            "model_options.{} = {} is monolithic-only; method = {} skips "
            "it (no AC check, no derate / SLP)",
            key,
            *value,
            method);
      }
    }
  };

  if (options.method_type_enum() == MethodType::sddp) {
    // SDDP requires at least 2 phases; fall back to monolithic for 1.
    if (multi_phase_method_runs_monolithic(num_phases)) {
      SPDLOG_INFO(
          "SDDP requested but only {} phase(s); using monolithic solver",
          num_phases);
    } else {
      warn_ac_monolithic_only("sddp");
      return std::make_unique<SDDPPlanningMethod>(build_sddp_options(options));
    }
  }

  if (options.method_type_enum() == MethodType::cascade) {
    if (multi_phase_method_runs_monolithic(num_phases)) {
      SPDLOG_INFO(
          "Cascade requested but only {} phase(s); using monolithic solver",
          num_phases);
    } else {
      warn_ac_monolithic_only("cascade");
      auto sddp_opts = build_sddp_options(options);

      // Per-cascade extension: gather cascade-level options.
      CascadeOptions cascade_opts;
      cascade_opts.sddp_options = options.cascade_sddp_options();
      // gtopt 1.5.0: a cascade level's `num_apertures` selects `strata`
      // (subsets never drier than the whole hydrology, as plain SDDP) unless a
      // selection rule is set by hand (globally, cascade-wide or on the level).
      if (const auto mode = options.cascade_default_aperture_selection_mode()) {
        cascade_opts.sddp_options.aperture_selection_mode =
            OptName {std::string {enum_name(*mode)}};
      }
      cascade_opts.write_level_outputs =
          OptBool {options.cascade_write_level_outputs()};
      cascade_opts.reenter_changed_levels =
          OptBool {options.cascade_reenter_changed_levels()};
      if (options.has_cascade_levels()) {
        cascade_opts.level_array = {options.cascade_levels().begin(),
                                    options.cascade_levels().end()};
      }
      // The global `sddp_options.simulation_mode` covers every level: a
      // level's own max_iterations would otherwise train it anyway
      //.
      if (options.sddp_simulation_mode()) {
        cascade_opts.sddp_options.simulation_mode = OptBool {true};
        for (auto& level : cascade_opts.level_array) {
          if (!level.sddp_options) {
            level.sddp_options = CascadeLevelMethod {};
          }
          level.sddp_options->simulation_mode = OptBool {true};
        }
      }

      return std::make_unique<CascadePlanningMethod>(std::move(sddp_opts),
                                                     std::move(cascade_opts));
    }
  }

  // Default: monolithic (also used as fallback for single-phase SDDP/cascade)
  auto solver = std::make_unique<MonolithicMethod>();
  const auto output_dir_m = options.output_directory();
  if (options.sddp_api_enabled() && !output_dir_m.empty()) {
    solver->enable_api = true;
    solver->api_status_file =
        (std::filesystem::path(output_dir_m) / "solver_status.json").string();
    // The monolithic solve honours the API stop file too (graceful stop:
    // a running LP / MIP returns its incumbent), like SDDP and cascade.
    solver->api_stop_request_file =
        (std::filesystem::path(output_dir_m) / sddp_file::stop_request)
            .string();
  }
  solver->sentinel_file = confined_sentinel_file(options);
  solver->api_stop_auth = options.sddp_api_stop_auth();
  solver->lp_debug = options.lp_debug();
  solver->lp_error = options.lp_error();
  solver->lp_debug_directory = std::string(options.log_directory());
  solver->lp_debug_compression = std::string(options.lp_compression());
  solver->lp_debug_scene_min = options.lp_debug_scene_min();
  solver->lp_debug_scene_max = options.lp_debug_scene_max();
  solver->lp_debug_phase_min = options.lp_debug_phase_min();
  solver->lp_debug_phase_max = options.lp_debug_phase_max();
  solver->solve_mode = options.monolithic_solve_mode_enum();
  return solver;
}

}  // namespace gtopt
