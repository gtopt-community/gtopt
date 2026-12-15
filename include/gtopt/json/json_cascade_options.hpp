/**
 * @file      json_cascade_options.hpp
 * @brief     JSON serialization for CascadeTransition, CascadeLevelMethod,
 *            CascadeLevel, and CascadeOptions
 * @date      2026-03-24
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/cascade_options.hpp>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_model_options.hpp>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/json/json_solver_options.hpp>

namespace daw::json
{
using gtopt::CascadeLevel;
using gtopt::CascadeLevelMethod;
using gtopt::CascadeOptions;
using gtopt::CascadeTransition;

template<>
struct json_data_contract<CascadeTransition>
{
  using type =
      json_member_list<json_number_null<"inherit_optimality_cuts", OptInt>,
                       json_number_null<"inherit_feasibility_cuts", OptInt>,
                       json_string_null<"inherit_cuts_missing_key", OptName>,
                       json_string_null<"inherit_cuts_key_match", OptName>,
                       json_string_null<"inherit_cuts_key_mismatch", OptName>,
                       json_string_null<"inherit_cuts_state_map_file", OptName>,
                       json_number_null<"inherit_cuts_max_loss", OptReal>,
                       json_number_null<"inherit_cuts_lb_tol", OptReal>,
                       json_string_null<"inherit_cuts_lb_failed", OptName>>;

  constexpr static auto to_json_data(CascadeTransition const& opt)
  {
    return std::forward_as_tuple(opt.inherit_optimality_cuts,
                                 opt.inherit_feasibility_cuts,
                                 opt.inherit_cuts_missing_key,
                                 opt.inherit_cuts_key_match,
                                 opt.inherit_cuts_key_mismatch,
                                 opt.inherit_cuts_state_map_file,
                                 opt.inherit_cuts_max_loss,
                                 opt.inherit_cuts_lb_tol,
                                 opt.inherit_cuts_lb_failed);
  }
};

template<>
struct json_data_contract<CascadeLevelMethod>
{
  using type = json_member_list<
      json_number_null<"max_iterations", OptInt>,
      json_number_null<"min_iterations", OptInt>,
      json_array_null<"apertures",
                      std::optional<Array<Uid>>,
                      json_number_no_name<Uid>>,
      json_number_null<"num_apertures", OptInt>,
      json_string_null<"aperture_selection_mode", OptName>,
      json_string_null<"aperture_solve_mode", OptName>,
      json_string_null<"aperture_chunk_mode", OptName>,
      json_number_null<"aperture_chunk_size", OptInt>,
      json_number_null<"aperture_screen_count", OptInt>,
      json_bool_null<"aperture_seed_basis", OptBool>,
      json_string_null<"aperture_infeasibility", OptName>,
      json_bool_null<"aperture_fcut_sharing", OptBool>,
      json_number_null<"aperture_fcut_after_drops", OptInt>,
      json_number_null<"aperture_fcut_reduced_iterations", OptInt>,
      json_number_null<"convergence_tol", OptReal>,
      json_number_null<"stationary_tol", OptReal>,
      json_number_null<"stationary_gap_ceiling", OptReal>,
      json_number_null<"stationary_window", OptInt>,
      json_string_null<"stationary_bound", OptName>,
      json_string_null<"stationary_ub_best_filter", OptName>,
      json_number_null<"stationary_ub_best_max_gap", OptReal>,
      json_string_null<"stationary_window_scope", OptName>,
      json_string_null<"elastic_mode", OptName>,
      json_number_null<"elastic_penalty", OptReal>,
      json_pass_solver_options_null<"forward_solver_options">,
      json_pass_solver_options_null<"backward_solver_options">,
      json_string_null<"cuts_input_file", OptName>,
      json_bool_null<"simulation_mode", OptBool>,
      json_number_null<"algorithm_switch_iteration", OptInt>,
      json_string_null<"algorithm_after_switch", OptName>>;

  constexpr static auto to_json_data(CascadeLevelMethod const& opt)
  {
    return std::forward_as_tuple(opt.max_iterations,
                                 opt.min_iterations,
                                 opt.apertures,
                                 opt.num_apertures,
                                 opt.aperture_selection_mode,
                                 opt.aperture_solve_mode,
                                 opt.aperture_chunk_mode,
                                 opt.aperture_chunk_size,
                                 opt.aperture_screen_count,
                                 opt.aperture_seed_basis,
                                 opt.aperture_infeasibility,
                                 opt.aperture_fcut_sharing,
                                 opt.aperture_fcut_after_drops,
                                 opt.aperture_fcut_reduced_iterations,
                                 opt.convergence_tol,
                                 opt.stationary_tol,
                                 opt.stationary_gap_ceiling,
                                 opt.stationary_window,
                                 opt.stationary_bound,
                                 opt.stationary_ub_best_filter,
                                 opt.stationary_ub_best_max_gap,
                                 opt.stationary_window_scope,
                                 opt.elastic_mode,
                                 opt.elastic_penalty,
                                 opt.forward_solver_options,
                                 opt.backward_solver_options,
                                 opt.cuts_input_file,
                                 opt.simulation_mode,
                                 opt.algorithm_switch_iteration,
                                 opt.algorithm_after_switch);
  }
};

template<>
struct json_data_contract<CascadeLevel>
{
  using type =
      json_member_list<json_number_null<"uid", OptUid>,
                       json_string_null<"name", OptName>,
                       json_bool_null<"active", OptBool>,
                       json_class_null<"model_options", ModelOptions>,
                       json_string_null<"model_options_inherit", OptName>,
                       json_string_null<"system_file", OptName>,
                       json_string_null<"aperture_system_file", OptName>,
                       json_class_null<"sddp_options", CascadeLevelMethod>,
                       json_class_null<"transition", CascadeTransition>>;

  constexpr static auto to_json_data(CascadeLevel const& opt)
  {
    return std::forward_as_tuple(opt.uid,
                                 opt.name,
                                 opt.active,
                                 opt.model_options,
                                 opt.model_options_inherit,
                                 opt.system_file,
                                 opt.aperture_system_file,
                                 opt.sddp_options,
                                 opt.transition);
  }
};

template<>
struct json_data_contract<CascadeOptions>
{
  using type = json_member_list<
      json_class_null<"model_options", ModelOptions>,
      json_class_null<"sddp_options", SddpOptions>,
      json_array_null<"level_array", gtopt::Array<CascadeLevel>, CascadeLevel>,
      json_bool_null<"write_level_outputs", OptBool>,
      json_string_null<"model_options_inherit", OptName>,
      json_bool_null<"reenter_changed_levels", OptBool>,
      json_bool_null<"lazy_base_build", OptBool>>;

  constexpr static auto to_json_data(CascadeOptions const& opt)
  {
    return std::forward_as_tuple(opt.model_options,
                                 opt.sddp_options,
                                 opt.level_array,
                                 opt.write_level_outputs,
                                 opt.model_options_inherit,
                                 opt.reenter_changed_levels,
                                 opt.lazy_base_build);
  }
};

}  // namespace daw::json
