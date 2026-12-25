/**
 * @file      json_sddp_options.hpp
 * @brief     JSON serialization for SddpOptions
 * @date      2026-03-24
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <tuple>
#include <utility>

#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_enum_option.hpp>
#include <gtopt/json/json_solver_options.hpp>
#include <gtopt/json/json_write.hpp>
#include <gtopt/sddp_options.hpp>

namespace daw::json
{
using gtopt::AlphaFloorMode;
using gtopt::ApertureChunkMode;
using gtopt::ApertureDropWeighting;
using gtopt::ApertureFailureDump;
using gtopt::ApertureFailureValue;
using gtopt::ApertureFcutCellCut;
using gtopt::ApertureInfeasibilityMode;
using gtopt::ApertureRescueMode;
using gtopt::ApertureSolveMode;
using gtopt::ApertureTimeoutRetry;
using gtopt::ApiStatusMode;
using gtopt::ApiStopAuth;
using gtopt::BackwardSeedSource;
using gtopt::BasisCrossMode;
using gtopt::BoundaryCutSharingMode;
using gtopt::BoundaryCutsMode;
using gtopt::CompressionCodec;
using gtopt::ConvergenceMode;
using gtopt::CutAuditOracleMode;
using gtopt::CutDedupMode;
using gtopt::CutDrainMode;
using gtopt::CutFilterMode;
using gtopt::CutSharingMode;
using gtopt::CutSharingSync;
using gtopt::ElasticAlgorithm;
using gtopt::ElasticFilterMode;
using gtopt::ElasticSecondPass;
using gtopt::ExchangeabilityCheck;
using gtopt::FcutBoxMode;
using gtopt::FcutEdgeDualMode;
using gtopt::FeasibilityCutLinks;
using gtopt::ForwardAcceptElastic;
using gtopt::ForwardParamProfile;
using gtopt::ForwardSamplingMode;
using gtopt::HotStartMode;
using gtopt::IntegerCutsMode;
using gtopt::LowerBoundMode;
using gtopt::LowMemoryMode;
using gtopt::MissingCutVarMode;
using gtopt::RecoveryMode;
using gtopt::RollbackScope;
using gtopt::SddpOptions;
using gtopt::SharedRootPhase;
using gtopt::SimulationUbCheck;
using gtopt::SolverOptions;
using gtopt::StatelessMode;
using gtopt::StationaryBound;
using gtopt::StationaryWindowScope;
using gtopt::StopSimulationMode;
using gtopt::UbBestFilter;

/// Custom constructor: converts JSON strings → typed enums
struct SddpOptionsConstructor
{
  [[nodiscard]] SddpOptions operator()(
      OptName cut_sharing_mode_str,
      OptName forward_sampling_mode_str,
      OptName integer_cuts_mode_str,
      OptReal strengthened_mip_time_limit,
      OptName cut_drain_mode_str,
      OptName stop_simulation_mode_str,
      OptName stateless_mode_str,
      OptName cut_dedup_str,
      OptName api_stop_auth_str,
      OptName api_status_mode_str,
      OptName cut_directory,
      OptBool api_enabled,
      OptInt update_lp_skip,
      OptInt max_iterations,
      OptInt min_iterations,
      OptReal convergence_tol,
      OptReal elastic_penalty,
      OptReal scale_alpha,
      OptReal alpha_min,
      OptName alpha_floor_mode_str,
      OptName lower_bound_mode_str,
      OptName cut_recovery_mode_str,
      OptName recovery_mode_str,
      OptBool save_per_iteration,
      OptName cuts_input_file,
      OptName sentinel_file,
      OptBool setup_honours_stop,
      OptBool hot_start_cuts_persist,
      OptName elastic_mode_str,
      OptInt multi_cut_threshold,
      std::optional<Array<Uid>> apertures,
      OptInt num_apertures,
      OptName aperture_selection_mode,
      OptReal aperture_quantile,
      OptName aperture_order_check,
      OptName aperture_order,
      OptName aperture_solve_order,
      OptName dependent_hydrology_mode,
      OptName aperture_directory,
      OptName aperture_system_file,
      OptReal aperture_timeout,
      OptBool save_aperture_lp,
      OptName lp_debug_passes,
      OptBool aperture_use_manual_clone,
      OptBool release_backends,
      OptBool free_solver_scratch,
      OptBool release_after_alpha,
      OptBool share_cell_scales,
      OptBool aperture_drop_fcuts,
      OptName aperture_chunk_mode_str,
      OptInt aperture_chunk_size,
      OptName aperture_solve_mode_str,
      OptInt aperture_screen_count,
      OptBool aperture_seed_basis,
      OptBool aperture_warm_presolve,
      OptBool backward_update_lp,
      OptBool aperture_dedup,
      OptName aperture_infeasibility_str,
      OptBool aperture_fcut_sharing,
      OptInt aperture_fcut_after_drops,
      OptName aperture_drop_weighting_str,
      OptInt aperture_fcut_reduced_iterations,
      OptName feasibility_cut_links_str,
      OptName basis_cross_mode_str,
      OptName forward_param_profile_str,
      OptReal forward_warm_fallback_ratio,
      OptName backward_seed_source_str,
      OptReal backward_warm_fallback_ratio,
      OptReal aperture_timeout_barrier_factor,
      OptInt aperture_barrier_after_timeouts,
      OptReal aperture_timeout_floor,
      OptBool aperture_barrier_reset,
      OptBool forward_crossover_with_simulation,
      OptInt algorithm_switch_iteration,
      OptName algorithm_after_switch_str,
      OptName simulation_state_mode_str,
      OptName simulation_ub_check_str,
      OptName boundary_cuts_file,
      OptName boundary_cuts_mode_str,
      OptName boundary_cut_sharing_mode_str,
      OptBool boundary_cuts_mean_shift,
      OptInt boundary_max_iterations,
      OptName missing_cut_var_mode_str,
      OptInt max_cuts_per_phase,
      OptInt cut_prune_interval,
      OptReal prune_dual_threshold,
      OptBool single_cut_storage,
      OptInt max_stored_cuts,
      OptName cut_filter_mode_str,
      OptInt cut_filter_interval,
      OptInt cut_filter_keep_recent_iters,
      OptInt cut_filter_min_cell_cuts,
      OptReal cut_filter_tol,
      OptBool simulation_mode,
      OptName low_memory_str,
      OptName memory_codec_str,
      OptBool memory_checksum,
      OptReal cut_coeff_eps,
      OptName convergence_mode_str,
      OptReal stationary_tol,
      OptInt stationary_window,
      OptReal convergence_confidence,
      OptReal stationary_lb_tol,
      OptBool stationary_stop_with_fcuts,
      OptReal stationary_gap_floor,
      OptName stationary_bound_str,
      OptName stationary_ub_best_filter_str,
      OptReal stationary_ub_best_max_gap,
      OptName stationary_window_scope_str,
      OptName cut_audit_oracle_str,
      OptName cut_sharing_sync_str,
      OptName exchangeability_check_str,
      OptName shared_root_phase_str,
      OptInt terminal_failure_threshold,
      OptInt forward_max_fallbacks,
      OptBool forward_fail_stop,
      OptBool forward_no_progress_stop,
      OptReal forward_snap_tol,
      OptReal forward_tolerance_factor,
      OptReal forward_roundoff_factor,
      OptReal fcut_inward_margin,
      OptBool multi_cut_projection,
      OptBool fcut_deepen,
      OptBool fcut_skip_implied,
      OptBool cut_sign_check,
      OptName fcut_box_check_str,
      OptName elastic_algorithm_str,
      OptName elastic_second_pass_str,
      OptName forward_accept_elastic_str,
      OptReal elastic_energy_alpha,
      OptReal elastic_base_cost,
      OptBool fcut_strip_edge_duals,
      OptReal fcut_slack_cost_factor,
      OptReal fcut_edge_nudge_shrink,
      OptName fcut_edge_dual_mode_str,
      OptBool share_cut_own_scene,
      OptReal cut_coeff_rel_eps,
      OptBool cut_coeff_safe_drop,
      OptBool forward_infeas_rollback,
      OptBool backward_resolve_target,
      OptBool aperture_cut_resolve,
      OptInt backward_max_fallbacks,
      OptInt max_async_spread,
      OptReal pool_max_process_swap_mb,
      OptReal pool_swap_growth_mb,
      std::optional<SolverOptions> forward_solver_options,
      std::optional<SolverOptions> backward_solver_options,
      std::optional<Array<int>> markov_states,
      std::optional<Array<double>> markov_transition,
      OptReal fact_eps,
      OptInt fact_max_cycles,
      OptBool fcut_log,
      OptName aperture_failure_dump_str,
      OptInt aperture_failure_dump_max,
      OptName aperture_rescue_str,
      OptName aperture_timeout_retry_str,
      OptInt infeasibility_dump_after,
      OptBool infeasibility_dump_iis,
      OptReal infeasibility_dump_factor,
      OptInt infeasibility_dump_keep,
      OptInt infeasibility_dump_max_mb,
      OptName aperture_fcut_cell_cut_str,
      OptName aperture_failure_value_str,
      OptBool aperture_drop_floor_alpha_min,
      OptReal aperture_fcut_eps,
      OptInt aperture_fcut_max_repeats,
      OptReal aperture_fcut_repeat_tol,
      OptInt aperture_fcut_dump_after,
      OptReal aperture_drop_tolerance,
      OptName forward_infeas_rollback_scope_str) const
  {
    SddpOptions opts;
    if (cut_sharing_mode_str) {
      // Loud failure for the modes REMOVED 2026-07-08 (accumulate /
      // broadcast_mean / expected / max) — the dedicated message names
      // the removal and points at none/multicut instead of the generic
      // unknown-value error from `require_enum`.
      if (gtopt::is_removed_cut_sharing_mode_name(*cut_sharing_mode_str)) {
        throw std::invalid_argument(
            gtopt::removed_cut_sharing_mode_message(*cut_sharing_mode_str));
      }
      opts.cut_sharing_mode = gtopt::require_enum<CutSharingMode>(
          "cut_sharing_mode", *cut_sharing_mode_str);
    }
    if (forward_sampling_mode_str) {
      opts.forward_sampling_mode = gtopt::require_enum<ForwardSamplingMode>(
          "forward_sampling_mode", *forward_sampling_mode_str);
    }
    if (integer_cuts_mode_str) {
      opts.integer_cuts_mode = gtopt::require_enum<IntegerCutsMode>(
          "integer_cuts_mode", *integer_cuts_mode_str);
    }
    opts.strengthened_mip_time_limit = strengthened_mip_time_limit;
    if (cut_drain_mode_str) {
      opts.cut_drain_mode = gtopt::require_enum<CutDrainMode>(
          "cut_drain_mode", *cut_drain_mode_str);
    }
    if (stop_simulation_mode_str) {
      opts.stop_simulation_mode = gtopt::require_enum<StopSimulationMode>(
          "stop_simulation_mode", *stop_simulation_mode_str);
    }
    if (stateless_mode_str) {
      opts.stateless_mode = gtopt::require_enum<StatelessMode>(
          "stateless_mode", *stateless_mode_str);
    }
    if (cut_dedup_str) {
      opts.cut_dedup =
          gtopt::require_enum<CutDedupMode>("cut_dedup", *cut_dedup_str);
    }
    if (api_stop_auth_str) {
      opts.api_stop_auth =
          gtopt::require_enum<ApiStopAuth>("api_stop_auth", *api_stop_auth_str);
    }
    if (api_status_mode_str) {
      opts.api_status_mode = gtopt::require_enum<ApiStatusMode>(
          "api_status_mode", *api_status_mode_str);
    }
    opts.cut_directory = std::move(cut_directory);
    opts.api_enabled = api_enabled;
    opts.update_lp_skip = update_lp_skip;
    opts.max_iterations = max_iterations;
    opts.min_iterations = min_iterations;
    opts.convergence_tol = convergence_tol;
    opts.elastic_penalty = elastic_penalty;
    opts.scale_alpha = scale_alpha;
    opts.alpha_min = alpha_min;
    if (alpha_floor_mode_str) {
      opts.alpha_floor_mode = gtopt::require_enum<AlphaFloorMode>(
          "alpha_floor_mode", *alpha_floor_mode_str);
    }
    if (lower_bound_mode_str) {
      opts.lower_bound_mode = gtopt::require_enum<LowerBoundMode>(
          "lower_bound_mode", *lower_bound_mode_str);
    }
    if (cut_recovery_mode_str) {
      opts.cut_recovery_mode = gtopt::require_enum<HotStartMode>(
          "cut_recovery_mode", *cut_recovery_mode_str);
    }
    if (recovery_mode_str) {
      opts.recovery_mode = gtopt::require_enum<RecoveryMode>(
          "recovery_mode", *recovery_mode_str);
    }
    opts.save_per_iteration = save_per_iteration;
    opts.cuts_input_file = std::move(cuts_input_file);
    opts.sentinel_file = std::move(sentinel_file);
    opts.setup_honours_stop = setup_honours_stop;
    opts.hot_start_cuts_persist = hot_start_cuts_persist;
    if (elastic_mode_str) {
      opts.elastic_mode = gtopt::require_enum<ElasticFilterMode>(
          "elastic_mode", *elastic_mode_str);
    }
    opts.multi_cut_threshold = multi_cut_threshold;
    opts.apertures = std::move(apertures);
    opts.num_apertures = num_apertures;
    opts.aperture_selection_mode = std::move(aperture_selection_mode);
    opts.aperture_quantile = aperture_quantile;
    opts.aperture_order_check = std::move(aperture_order_check);
    opts.aperture_order = std::move(aperture_order);
    opts.aperture_solve_order = std::move(aperture_solve_order);
    opts.dependent_hydrology_mode = std::move(dependent_hydrology_mode);
    opts.aperture_directory = std::move(aperture_directory);
    opts.aperture_system_file = std::move(aperture_system_file);
    opts.aperture_timeout = aperture_timeout;
    opts.save_aperture_lp = save_aperture_lp;
    opts.lp_debug_passes = std::move(lp_debug_passes);
    opts.aperture_use_manual_clone = aperture_use_manual_clone;
    opts.release_backends = release_backends;
    opts.free_solver_scratch = free_solver_scratch;
    opts.release_after_alpha = release_after_alpha;
    opts.share_cell_scales = share_cell_scales;
    opts.aperture_drop_fcuts = aperture_drop_fcuts;
    if (aperture_chunk_mode_str) {
      opts.aperture_chunk_mode = gtopt::require_enum<ApertureChunkMode>(
          "aperture_chunk_mode", *aperture_chunk_mode_str);
    }
    opts.aperture_chunk_size = aperture_chunk_size;
    if (aperture_solve_mode_str) {
      opts.aperture_solve_mode = gtopt::require_enum<ApertureSolveMode>(
          "aperture_solve_mode", *aperture_solve_mode_str);
    }
    opts.aperture_screen_count = aperture_screen_count;
    opts.aperture_seed_basis = aperture_seed_basis;
    opts.aperture_warm_presolve = aperture_warm_presolve;
    opts.backward_update_lp = backward_update_lp;
    opts.aperture_dedup = aperture_dedup;
    if (aperture_infeasibility_str) {
      opts.aperture_infeasibility =
          gtopt::require_enum<ApertureInfeasibilityMode>(
              "aperture_infeasibility", *aperture_infeasibility_str);
    }
    opts.aperture_fcut_sharing = aperture_fcut_sharing;
    opts.aperture_fcut_after_drops = aperture_fcut_after_drops;
    if (aperture_drop_weighting_str) {
      opts.aperture_drop_weighting = gtopt::require_enum<ApertureDropWeighting>(
          "aperture_drop_weighting", *aperture_drop_weighting_str);
    }
    opts.aperture_fcut_reduced_iterations = aperture_fcut_reduced_iterations;
    if (feasibility_cut_links_str) {
      opts.feasibility_cut_links = gtopt::require_enum<FeasibilityCutLinks>(
          "feasibility_cut_links", *feasibility_cut_links_str);
    }
    if (basis_cross_mode_str) {
      opts.basis_cross_mode = gtopt::require_enum<BasisCrossMode>(
          "basis_cross_mode", *basis_cross_mode_str);
    }
    if (forward_param_profile_str) {
      opts.forward_param_profile = gtopt::require_enum<ForwardParamProfile>(
          "forward_param_profile", *forward_param_profile_str);
    }
    opts.forward_warm_fallback_ratio = forward_warm_fallback_ratio;
    if (backward_seed_source_str) {
      opts.backward_seed_source = gtopt::require_enum<BackwardSeedSource>(
          "backward_seed_source", *backward_seed_source_str);
    }
    opts.backward_warm_fallback_ratio = backward_warm_fallback_ratio;
    opts.aperture_timeout_barrier_factor = aperture_timeout_barrier_factor;
    opts.aperture_barrier_after_timeouts = aperture_barrier_after_timeouts;
    opts.aperture_timeout_floor = aperture_timeout_floor;
    opts.aperture_barrier_reset = aperture_barrier_reset;
    opts.forward_crossover_with_simulation = forward_crossover_with_simulation;
    opts.algorithm_switch_iteration = algorithm_switch_iteration;
    if (algorithm_after_switch_str) {
      opts.algorithm_after_switch = gtopt::require_enum<LPAlgo>(
          "algorithm_after_switch", *algorithm_after_switch_str);
    }
    // Removed in 1.5.0: parsed so 1.4 inputs load, ignored (warning in
    // validate_planning).
    opts.simulation_state_mode = std::move(simulation_state_mode_str);
    if (simulation_ub_check_str) {
      opts.simulation_ub_check = gtopt::require_enum<SimulationUbCheck>(
          "simulation_ub_check", *simulation_ub_check_str);
    }
    opts.boundary_cuts_file = std::move(boundary_cuts_file);
    if (boundary_cuts_mode_str) {
      opts.boundary_cuts_mode = gtopt::require_enum<BoundaryCutsMode>(
          "boundary_cuts_mode", *boundary_cuts_mode_str);
    }
    if (boundary_cut_sharing_mode_str) {
      opts.boundary_cut_sharing_mode =
          gtopt::require_enum<BoundaryCutSharingMode>(
              "boundary_cut_sharing_mode", *boundary_cut_sharing_mode_str);
    }
    opts.boundary_cuts_mean_shift = boundary_cuts_mean_shift;
    opts.boundary_max_iterations = boundary_max_iterations;
    if (missing_cut_var_mode_str) {
      opts.missing_cut_var_mode = gtopt::require_enum<MissingCutVarMode>(
          "missing_cut_var_mode", *missing_cut_var_mode_str);
    }
    opts.max_cuts_per_phase = max_cuts_per_phase;
    opts.cut_prune_interval = cut_prune_interval;
    opts.prune_dual_threshold = prune_dual_threshold;
    opts.single_cut_storage = single_cut_storage;
    opts.max_stored_cuts = max_stored_cuts;
    if (cut_filter_mode_str) {
      opts.cut_filter_mode = gtopt::require_enum<CutFilterMode>(
          "cut_filter_mode", *cut_filter_mode_str);
    }
    opts.cut_filter_interval = cut_filter_interval;
    opts.cut_filter_keep_recent_iters = cut_filter_keep_recent_iters;
    opts.cut_filter_min_cell_cuts = cut_filter_min_cell_cuts;
    opts.cut_filter_tol = cut_filter_tol;
    opts.simulation_mode = simulation_mode;
    if (low_memory_str) {
      opts.low_memory_mode = gtopt::require_enum<LowMemoryMode>(
          "low_memory_mode", *low_memory_str);
    }
    if (memory_codec_str) {
      opts.memory_codec = gtopt::require_enum<CompressionCodec>(
          "memory_codec", *memory_codec_str);
    }
    opts.memory_checksum = memory_checksum;
    opts.cut_coeff_eps = cut_coeff_eps;
    if (convergence_mode_str) {
      opts.convergence_mode = gtopt::require_enum<ConvergenceMode>(
          "convergence_mode", *convergence_mode_str);
    }
    opts.stationary_tol = stationary_tol;
    opts.stationary_window = stationary_window;
    opts.convergence_confidence = convergence_confidence;
    opts.stationary_lb_tol = stationary_lb_tol;
    opts.stationary_stop_with_fcuts = stationary_stop_with_fcuts;
    opts.stationary_gap_floor = stationary_gap_floor;
    if (stationary_bound_str) {
      opts.stationary_bound = gtopt::require_enum<StationaryBound>(
          "stationary_bound", *stationary_bound_str);
    }
    if (stationary_ub_best_filter_str) {
      opts.stationary_ub_best_filter = gtopt::require_enum<UbBestFilter>(
          "stationary_ub_best_filter", *stationary_ub_best_filter_str);
    }
    opts.stationary_ub_best_max_gap = stationary_ub_best_max_gap;
    if (stationary_window_scope_str) {
      opts.stationary_window_scope = gtopt::require_enum<StationaryWindowScope>(
          "stationary_window_scope", *stationary_window_scope_str);
    }
    if (cut_audit_oracle_str) {
      opts.cut_audit_oracle = gtopt::require_enum<CutAuditOracleMode>(
          "cut_audit_oracle", *cut_audit_oracle_str);
    }
    if (cut_sharing_sync_str) {
      opts.cut_sharing_sync = gtopt::require_enum<CutSharingSync>(
          "cut_sharing_sync", *cut_sharing_sync_str);
    }
    if (exchangeability_check_str) {
      opts.exchangeability_check = gtopt::require_enum<ExchangeabilityCheck>(
          "exchangeability_check", *exchangeability_check_str);
    }
    if (shared_root_phase_str) {
      opts.shared_root_phase = gtopt::require_enum<SharedRootPhase>(
          "shared_root_phase", *shared_root_phase_str);
    }
    opts.terminal_failure_threshold = terminal_failure_threshold;
    opts.forward_max_fallbacks = forward_max_fallbacks;
    opts.forward_fail_stop = forward_fail_stop;
    opts.forward_no_progress_stop = forward_no_progress_stop;
    opts.forward_snap_tol = forward_snap_tol;
    opts.forward_tolerance_factor = forward_tolerance_factor;
    opts.forward_roundoff_factor = forward_roundoff_factor;
    opts.fcut_inward_margin = fcut_inward_margin;
    opts.multi_cut_projection = multi_cut_projection;
    opts.fcut_deepen = fcut_deepen;
    opts.fcut_skip_implied = fcut_skip_implied;
    opts.cut_sign_check = cut_sign_check;
    if (elastic_algorithm_str) {
      opts.elastic_algorithm = gtopt::require_enum<ElasticAlgorithm>(
          "elastic_algorithm", *elastic_algorithm_str);
    }
    if (elastic_second_pass_str) {
      opts.elastic_second_pass = gtopt::require_enum<ElasticSecondPass>(
          "elastic_second_pass", *elastic_second_pass_str);
    }
    if (forward_accept_elastic_str) {
      opts.forward_accept_elastic = gtopt::require_enum<ForwardAcceptElastic>(
          "forward_accept_elastic", *forward_accept_elastic_str);
    }
    if (fcut_box_check_str) {
      opts.fcut_box_check = gtopt::require_enum<FcutBoxMode>(
          "fcut_box_check", *fcut_box_check_str);
    }
    opts.elastic_energy_alpha = elastic_energy_alpha;
    opts.elastic_base_cost = elastic_base_cost;
    opts.fcut_strip_edge_duals = fcut_strip_edge_duals;
    opts.fcut_slack_cost_factor = fcut_slack_cost_factor;
    opts.fcut_edge_nudge_shrink = fcut_edge_nudge_shrink;
    if (fcut_edge_dual_mode_str) {
      opts.fcut_edge_dual_mode = gtopt::require_enum<FcutEdgeDualMode>(
          "fcut_edge_dual_mode", *fcut_edge_dual_mode_str);
    }
    opts.share_cut_own_scene = share_cut_own_scene;
    opts.cut_coeff_rel_eps = cut_coeff_rel_eps;
    opts.cut_coeff_safe_drop = cut_coeff_safe_drop;
    opts.forward_infeas_rollback = forward_infeas_rollback;
    opts.backward_resolve_target = backward_resolve_target;
    opts.aperture_cut_resolve = aperture_cut_resolve;
    opts.backward_max_fallbacks = backward_max_fallbacks;
    opts.max_async_spread = max_async_spread;
    opts.pool_max_process_swap_mb = pool_max_process_swap_mb;
    opts.pool_swap_growth_mb = pool_swap_growth_mb;
    opts.forward_solver_options = forward_solver_options;
    opts.backward_solver_options = backward_solver_options;
    opts.markov_states = std::move(markov_states);
    opts.markov_transition = std::move(markov_transition);
    opts.fact_eps = fact_eps;
    opts.fact_max_cycles = fact_max_cycles;
    opts.fcut_log = fcut_log;
    if (aperture_failure_dump_str) {
      opts.aperture_failure_dump = gtopt::require_enum<ApertureFailureDump>(
          "aperture_failure_dump", *aperture_failure_dump_str);
    }
    opts.aperture_failure_dump_max = aperture_failure_dump_max;
    if (aperture_rescue_str) {
      opts.aperture_rescue = gtopt::require_enum<ApertureRescueMode>(
          "aperture_rescue", *aperture_rescue_str);
    }
    if (aperture_timeout_retry_str) {
      opts.aperture_timeout_retry = gtopt::require_enum<ApertureTimeoutRetry>(
          "aperture_timeout_retry", *aperture_timeout_retry_str);
    }
    opts.infeasibility_dump_after = infeasibility_dump_after;
    opts.infeasibility_dump_iis = infeasibility_dump_iis;
    opts.infeasibility_dump_factor = infeasibility_dump_factor;
    opts.infeasibility_dump_keep = infeasibility_dump_keep;
    opts.infeasibility_dump_max_mb = infeasibility_dump_max_mb;
    if (forward_infeas_rollback_scope_str) {
      opts.forward_infeas_rollback_scope = gtopt::require_enum<RollbackScope>(
          "forward_infeas_rollback_scope", *forward_infeas_rollback_scope_str);
    }
    if (aperture_fcut_cell_cut_str) {
      opts.aperture_fcut_cell_cut = gtopt::require_enum<ApertureFcutCellCut>(
          "aperture_fcut_cell_cut", *aperture_fcut_cell_cut_str);
    }
    if (aperture_failure_value_str) {
      opts.aperture_failure_value = gtopt::require_enum<ApertureFailureValue>(
          "aperture_failure_value", *aperture_failure_value_str);
    }
    opts.aperture_drop_floor_alpha_min = aperture_drop_floor_alpha_min;
    opts.aperture_fcut_eps = aperture_fcut_eps;
    opts.aperture_fcut_max_repeats = aperture_fcut_max_repeats;
    opts.aperture_fcut_repeat_tol = aperture_fcut_repeat_tol;
    opts.aperture_fcut_dump_after = aperture_fcut_dump_after;
    opts.aperture_drop_tolerance = aperture_drop_tolerance;
    return opts;
  }
};

template<>
struct json_data_contract<SddpOptions>
{
  using constructor_t = SddpOptionsConstructor;

  using type = json_member_list<
      json_string_null<"cut_sharing_mode", OptName>,
      json_string_null<"forward_sampling_mode", OptName>,
      json_string_null<"integer_cuts_mode", OptName>,
      json_number_null<"strengthened_mip_time_limit", OptReal>,
      json_string_null<"cut_drain_mode", OptName>,
      json_string_null<"stop_simulation_mode", OptName>,
      json_string_null<"stateless_mode", OptName>,
      json_string_null<"cut_dedup", OptName>,
      json_string_null<"api_stop_auth", OptName>,
      json_string_null<"api_status_mode", OptName>,
      json_string_null<"cut_directory", OptName>,
      json_bool_null<"api_enabled", OptBool>,
      json_number_null<"update_lp_skip", OptInt>,
      json_number_null<"max_iterations", OptInt>,
      json_number_null<"min_iterations", OptInt>,
      json_number_null<"convergence_tol", OptReal>,
      json_number_null<"elastic_penalty", OptReal>,
      json_number_null<"scale_alpha", OptReal>,
      json_number_null<"alpha_min", OptReal>,
      json_string_null<"alpha_floor_mode", OptName>,
      json_string_null<"lower_bound_mode", OptName>,
      json_string_null<"cut_recovery_mode", OptName>,
      json_string_null<"recovery_mode", OptName>,
      json_bool_null<"save_per_iteration", OptBool>,
      json_string_null<"cuts_input_file", OptName>,
      json_string_null<"sentinel_file", OptName>,
      json_bool_null<"setup_honours_stop", OptBool>,
      json_bool_null<"hot_start_cuts_persist", OptBool>,
      json_string_null<"elastic_mode", OptName>,
      json_number_null<"multi_cut_threshold", OptInt>,
      json_array_null<"apertures",
                      std::optional<Array<Uid>>,
                      json_number_no_name<Uid>>,
      json_number_null<"num_apertures", OptInt>,
      json_string_null<"aperture_selection_mode", OptName>,
      json_number_null<"aperture_quantile", OptReal>,
      json_string_null<"aperture_order_check", OptName>,
      json_string_null<"aperture_order", OptName>,
      json_string_null<"aperture_solve_order", OptName>,
      json_string_null<"dependent_hydrology_mode", OptName>,
      json_string_null<"aperture_directory", OptName>,
      json_string_null<"aperture_system_file", OptName>,
      json_number_null<"aperture_timeout", OptReal>,
      json_bool_null<"save_aperture_lp", OptBool>,
      json_string_null<"lp_debug_passes", OptName>,
      json_bool_null<"aperture_use_manual_clone", OptBool>,
      json_bool_null<"release_backends", OptBool>,
      json_bool_null<"free_solver_scratch", OptBool>,
      json_bool_null<"release_after_alpha", OptBool>,
      json_bool_null<"share_cell_scales", OptBool>,
      json_bool_null<"aperture_drop_fcuts", OptBool>,
      json_string_null<"aperture_chunk_mode", OptName>,
      json_number_null<"aperture_chunk_size", OptInt>,
      json_string_null<"aperture_solve_mode", OptName>,
      json_number_null<"aperture_screen_count", OptInt>,
      json_bool_null<"aperture_seed_basis", OptBool>,
      json_bool_null<"aperture_warm_presolve", OptBool>,
      json_bool_null<"backward_update_lp", OptBool>,
      json_bool_null<"aperture_dedup", OptBool>,
      json_string_null<"aperture_infeasibility", OptName>,
      json_bool_null<"aperture_fcut_sharing", OptBool>,
      json_number_null<"aperture_fcut_after_drops", OptInt>,
      json_string_null<"aperture_drop_weighting", OptName>,
      json_number_null<"aperture_fcut_reduced_iterations", OptInt>,
      json_string_null<"feasibility_cut_links", OptName>,
      json_string_null<"basis_cross_mode", OptName>,
      json_string_null<"forward_param_profile", OptName>,
      json_number_null<"forward_warm_fallback_ratio", OptReal>,
      json_string_null<"backward_seed_source", OptName>,
      json_number_null<"backward_warm_fallback_ratio", OptReal>,
      json_number_null<"aperture_timeout_barrier_factor", OptReal>,
      json_number_null<"aperture_barrier_after_timeouts", OptInt>,
      json_number_null<"aperture_timeout_floor", OptReal>,
      json_bool_null<"aperture_barrier_reset", OptBool>,
      json_bool_null<"forward_crossover_with_simulation", OptBool>,
      json_number_null<"algorithm_switch_iteration", OptInt>,
      json_string_null<"algorithm_after_switch", OptName>,
      json_string_null<"simulation_state_mode", OptName>,
      json_string_null<"simulation_ub_check", OptName>,
      json_string_null<"boundary_cuts_file", OptName>,
      json_string_null<"boundary_cuts_mode", OptName>,
      json_string_null<"boundary_cut_sharing_mode", OptName>,
      json_bool_null<"boundary_cuts_mean_shift", OptBool>,
      json_number_null<"boundary_max_iterations", OptInt>,
      json_string_null<"missing_cut_var_mode", OptName>,
      json_number_null<"max_cuts_per_phase", OptInt>,
      json_number_null<"cut_prune_interval", OptInt>,
      json_number_null<"prune_dual_threshold", OptReal>,
      json_bool_null<"single_cut_storage", OptBool>,
      json_number_null<"max_stored_cuts", OptInt>,
      json_string_null<"cut_filter_mode", OptName>,
      json_number_null<"cut_filter_interval", OptInt>,
      json_number_null<"cut_filter_keep_recent_iters", OptInt>,
      json_number_null<"cut_filter_min_cell_cuts", OptInt>,
      json_number_null<"cut_filter_tol", OptReal>,
      json_bool_null<"simulation_mode", OptBool>,
      json_string_null<"low_memory_mode", OptName>,
      json_string_null<"memory_codec", OptName>,
      json_bool_null<"memory_checksum", OptBool>,
      json_number_null<"cut_coeff_eps", OptReal>,
      json_string_null<"convergence_mode", OptName>,
      json_number_null<"stationary_tol", OptReal>,
      json_number_null<"stationary_window", OptInt>,
      json_number_null<"convergence_confidence", OptReal>,
      json_number_null<"stationary_lb_tol", OptReal>,
      json_bool_null<"stationary_stop_with_fcuts", OptBool>,
      json_number_null<"stationary_gap_floor", OptReal>,
      json_string_null<"stationary_bound", OptName>,
      json_string_null<"stationary_ub_best_filter", OptName>,
      json_number_null<"stationary_ub_best_max_gap", OptReal>,
      json_string_null<"stationary_window_scope", OptName>,
      json_string_null<"cut_audit_oracle", OptName>,
      json_string_null<"cut_sharing_sync", OptName>,
      json_string_null<"exchangeability_check", OptName>,
      json_string_null<"shared_root_phase", OptName>,
      json_number_null<"terminal_failure_threshold", OptInt>,
      json_number_null<"forward_max_fallbacks", OptInt>,
      json_bool_null<"forward_fail_stop", OptBool>,
      json_bool_null<"forward_no_progress_stop", OptBool>,
      json_number_null<"forward_snap_tol", OptReal>,
      json_number_null<"forward_tolerance_factor", OptReal>,
      json_number_null<"forward_roundoff_factor", OptReal>,
      json_number_null<"fcut_inward_margin", OptReal>,
      json_bool_null<"multi_cut_projection", OptBool>,
      json_bool_null<"fcut_deepen", OptBool>,
      json_bool_null<"fcut_skip_implied", OptBool>,
      json_bool_null<"cut_sign_check", OptBool>,
      json_string_null<"fcut_box_check", OptName>,
      json_string_null<"elastic_algorithm", OptName>,
      json_string_null<"elastic_second_pass", OptName>,
      json_string_null<"forward_accept_elastic", OptName>,
      json_number_null<"elastic_energy_alpha", OptReal>,
      json_number_null<"elastic_base_cost", OptReal>,
      json_bool_null<"fcut_strip_edge_duals", OptBool>,
      json_number_null<"fcut_slack_cost_factor", OptReal>,
      json_number_null<"fcut_edge_nudge_shrink", OptReal>,
      json_string_null<"fcut_edge_dual_mode", OptName>,
      json_bool_null<"share_cut_own_scene", OptBool>,
      json_number_null<"cut_coeff_rel_eps", OptReal>,
      json_bool_null<"cut_coeff_safe_drop", OptBool>,
      json_bool_null<"forward_infeas_rollback", OptBool>,
      json_bool_null<"backward_resolve_target", OptBool>,
      json_bool_null<"aperture_cut_resolve", OptBool>,
      json_number_null<"backward_max_fallbacks", OptInt>,
      json_number_null<"max_async_spread", OptInt>,
      json_number_null<"pool_max_process_swap_mb", OptReal>,
      json_number_null<"pool_swap_growth_mb", OptReal>,
      json_pass_solver_options_null<"forward_solver_options">,
      json_pass_solver_options_null<"backward_solver_options">,
      json_array_null<"markov_states",
                      std::optional<Array<int>>,
                      json_number_no_name<int>>,
      json_array_null<"markov_transition",
                      std::optional<Array<double>>,
                      json_number_no_name<double>>,
      json_number_null<"fact_eps", OptReal>,
      json_number_null<"fact_max_cycles", OptInt>,
      json_bool_null<"fcut_log", OptBool>,
      json_string_null<"aperture_failure_dump", OptName>,
      json_number_null<"aperture_failure_dump_max", OptInt>,
      json_string_null<"aperture_rescue", OptName>,
      json_string_null<"aperture_timeout_retry", OptName>,
      json_number_null<"infeasibility_dump_after", OptInt>,
      json_bool_null<"infeasibility_dump_iis", OptBool>,
      json_number_null<"infeasibility_dump_factor", OptReal>,
      json_number_null<"infeasibility_dump_keep", OptInt>,
      json_number_null<"infeasibility_dump_max_mb", OptInt>,
      json_string_null<"aperture_fcut_cell_cut", OptName>,
      json_string_null<"aperture_failure_value", OptName>,
      json_bool_null<"aperture_drop_floor_alpha_min", OptBool>,
      json_number_null<"aperture_fcut_eps", OptReal>,
      json_number_null<"aperture_fcut_max_repeats", OptInt>,
      json_number_null<"aperture_fcut_repeat_tol", OptReal>,
      json_number_null<"aperture_fcut_dump_after", OptInt>,
      json_number_null<"aperture_drop_tolerance", OptReal>,
      json_string_null<"forward_infeas_rollback_scope", OptName>>;

  static auto to_json_data(SddpOptions const& opt)
  {
    return gtopt::json_tuple(
        detail::enum_to_opt_name(opt.cut_sharing_mode),
        detail::enum_to_opt_name(opt.forward_sampling_mode),
        detail::enum_to_opt_name(opt.integer_cuts_mode),
        opt.strengthened_mip_time_limit,
        detail::enum_to_opt_name(opt.cut_drain_mode),
        detail::enum_to_opt_name(opt.stop_simulation_mode),
        detail::enum_to_opt_name(opt.stateless_mode),
        detail::enum_to_opt_name(opt.cut_dedup),
        detail::enum_to_opt_name(opt.api_stop_auth),
        detail::enum_to_opt_name(opt.api_status_mode),
        opt.cut_directory,
        opt.api_enabled,
        opt.update_lp_skip,
        opt.max_iterations,
        opt.min_iterations,
        opt.convergence_tol,
        opt.elastic_penalty,
        opt.scale_alpha,
        opt.alpha_min,
        detail::enum_to_opt_name(opt.alpha_floor_mode),
        detail::enum_to_opt_name(opt.lower_bound_mode),
        detail::enum_to_opt_name(opt.cut_recovery_mode),
        detail::enum_to_opt_name(opt.recovery_mode),
        opt.save_per_iteration,
        opt.cuts_input_file,
        opt.sentinel_file,
        opt.setup_honours_stop,
        opt.hot_start_cuts_persist,
        detail::enum_to_opt_name(opt.elastic_mode),
        opt.multi_cut_threshold,
        opt.apertures,
        opt.num_apertures,
        opt.aperture_selection_mode,
        opt.aperture_quantile,
        opt.aperture_order_check,
        opt.aperture_order,
        opt.aperture_solve_order,
        opt.dependent_hydrology_mode,
        opt.aperture_directory,
        opt.aperture_system_file,
        opt.aperture_timeout,
        opt.save_aperture_lp,
        opt.lp_debug_passes,
        opt.aperture_use_manual_clone,
        opt.release_backends,
        opt.free_solver_scratch,
        opt.release_after_alpha,
        opt.share_cell_scales,
        opt.aperture_drop_fcuts,
        detail::enum_to_opt_name(opt.aperture_chunk_mode),
        opt.aperture_chunk_size,
        detail::enum_to_opt_name(opt.aperture_solve_mode),
        opt.aperture_screen_count,
        opt.aperture_seed_basis,
        opt.aperture_warm_presolve,
        opt.backward_update_lp,
        opt.aperture_dedup,
        detail::enum_to_opt_name(opt.aperture_infeasibility),
        opt.aperture_fcut_sharing,
        opt.aperture_fcut_after_drops,
        detail::enum_to_opt_name(opt.aperture_drop_weighting),
        opt.aperture_fcut_reduced_iterations,
        detail::enum_to_opt_name(opt.feasibility_cut_links),
        detail::enum_to_opt_name(opt.basis_cross_mode),
        detail::enum_to_opt_name(opt.forward_param_profile),
        opt.forward_warm_fallback_ratio,
        detail::enum_to_opt_name(opt.backward_seed_source),
        opt.backward_warm_fallback_ratio,
        opt.aperture_timeout_barrier_factor,
        opt.aperture_barrier_after_timeouts,
        opt.aperture_timeout_floor,
        opt.aperture_barrier_reset,
        opt.forward_crossover_with_simulation,
        opt.algorithm_switch_iteration,
        detail::enum_to_opt_name(opt.algorithm_after_switch),
        opt.simulation_state_mode,
        detail::enum_to_opt_name(opt.simulation_ub_check),
        opt.boundary_cuts_file,
        detail::enum_to_opt_name(opt.boundary_cuts_mode),
        detail::enum_to_opt_name(opt.boundary_cut_sharing_mode),
        opt.boundary_cuts_mean_shift,
        opt.boundary_max_iterations,
        detail::enum_to_opt_name(opt.missing_cut_var_mode),
        opt.max_cuts_per_phase,
        opt.cut_prune_interval,
        opt.prune_dual_threshold,
        opt.single_cut_storage,
        opt.max_stored_cuts,
        detail::enum_to_opt_name(opt.cut_filter_mode),
        opt.cut_filter_interval,
        opt.cut_filter_keep_recent_iters,
        opt.cut_filter_min_cell_cuts,
        opt.cut_filter_tol,
        opt.simulation_mode,
        detail::enum_to_opt_name(opt.low_memory_mode),
        detail::enum_to_opt_name(opt.memory_codec),
        opt.memory_checksum,
        opt.cut_coeff_eps,
        detail::enum_to_opt_name(opt.convergence_mode),
        opt.stationary_tol,
        opt.stationary_window,
        opt.convergence_confidence,
        opt.stationary_lb_tol,
        opt.stationary_stop_with_fcuts,
        opt.stationary_gap_floor,
        detail::enum_to_opt_name(opt.stationary_bound),
        detail::enum_to_opt_name(opt.stationary_ub_best_filter),
        opt.stationary_ub_best_max_gap,
        detail::enum_to_opt_name(opt.stationary_window_scope),
        detail::enum_to_opt_name(opt.cut_audit_oracle),
        detail::enum_to_opt_name(opt.cut_sharing_sync),
        detail::enum_to_opt_name(opt.exchangeability_check),
        detail::enum_to_opt_name(opt.shared_root_phase),
        opt.terminal_failure_threshold,
        opt.forward_max_fallbacks,
        opt.forward_fail_stop,
        opt.forward_no_progress_stop,
        opt.forward_snap_tol,
        opt.forward_tolerance_factor,
        opt.forward_roundoff_factor,
        opt.fcut_inward_margin,
        opt.multi_cut_projection,
        opt.fcut_deepen,
        opt.fcut_skip_implied,
        opt.cut_sign_check,
        detail::enum_to_opt_name(opt.fcut_box_check),
        detail::enum_to_opt_name(opt.elastic_algorithm),
        detail::enum_to_opt_name(opt.elastic_second_pass),
        detail::enum_to_opt_name(opt.forward_accept_elastic),
        opt.elastic_energy_alpha,
        opt.elastic_base_cost,
        opt.fcut_strip_edge_duals,
        opt.fcut_slack_cost_factor,
        opt.fcut_edge_nudge_shrink,
        detail::enum_to_opt_name(opt.fcut_edge_dual_mode),
        opt.share_cut_own_scene,
        opt.cut_coeff_rel_eps,
        opt.cut_coeff_safe_drop,
        opt.forward_infeas_rollback,
        opt.backward_resolve_target,
        opt.aperture_cut_resolve,
        opt.backward_max_fallbacks,
        opt.max_async_spread,
        opt.pool_max_process_swap_mb,
        opt.pool_swap_growth_mb,
        opt.forward_solver_options,
        opt.backward_solver_options,
        opt.markov_states,
        opt.markov_transition,
        opt.fact_eps,
        opt.fact_max_cycles,
        opt.fcut_log,
        detail::enum_to_opt_name(opt.aperture_failure_dump),
        opt.aperture_failure_dump_max,
        detail::enum_to_opt_name(opt.aperture_rescue),
        detail::enum_to_opt_name(opt.aperture_timeout_retry),
        opt.infeasibility_dump_after,
        opt.infeasibility_dump_iis,
        opt.infeasibility_dump_factor,
        opt.infeasibility_dump_keep,
        opt.infeasibility_dump_max_mb,
        detail::enum_to_opt_name(opt.aperture_fcut_cell_cut),
        detail::enum_to_opt_name(opt.aperture_failure_value),
        opt.aperture_drop_floor_alpha_min,
        opt.aperture_fcut_eps,
        opt.aperture_fcut_max_repeats,
        opt.aperture_fcut_repeat_tol,
        opt.aperture_fcut_dump_after,
        opt.aperture_drop_tolerance,
        detail::enum_to_opt_name(opt.forward_infeas_rollback_scope));
  }
};

// Plumbing guard (B1): the three lists above (constructor parameters,
// `json_member_list`, `to_json_data` tuple) are POSITION-synced — daw
// maps them by position, so a missing entry compiles clean and silently
// shifts every later field.  Adding a `SddpOptions` field without
// touching all three (and bumping `SddpOptions::json_field_count`) now
// fails here instead.  Positional TRANSPOSITION of two same-typed
// fields still compiles — the full-population round-trip doctest in
// `test/source/test_sddp_options.cpp` catches that class.
static_assert(
    std::tuple_size_v<decltype(json_data_contract<SddpOptions>::to_json_data(
            std::declval<const SddpOptions&>()))>
        == SddpOptions::json_field_count,
    "json_sddp_options.hpp: to_json_data tuple size differs from "
    "SddpOptions::json_field_count — update the constructor parameter "
    "list, json_member_list, to_json_data, AND the count together");

}  // namespace daw::json
