/**
 * @file      json_lp_matrix_options.hpp
 * @brief     JSON serialization for LP matrix options
 * @date      Mon Mar 24 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_lp_validation.hpp>
#include <gtopt/json/json_write.hpp>
#include <gtopt/lp_matrix_options.hpp>

namespace daw::json
{
using gtopt::LpMatrixOptions;
using gtopt::LpValidationOptions;

/// Custom construction for LpMatrixOptions: only the user-facing
/// optional fields are exposed in JSON; all other fields keep defaults.
struct LpMatrixOptionsConstructor
{
  [[nodiscard]] LpMatrixOptions operator()(
      OptReal lp_coeff_ratio_threshold,
      OptName equilibration_method_name,
      OptName fast_sqrt_method_name,
      OptInt ruiz_max_iterations,
      OptReal ruiz_tolerance,
      OptBool pin_logic_rows,
      OptBool drop_tiny_cut_coeffs,
      OptReal cut_coeff_raw_rel_eps,
      OptReal water_dual_target,
      OptReal water_dual_clamp,
      OptBool kvl_row_scale,
      OptReal kvl_row_clamp,
      OptReal kvl_x_ref,
      OptBool kvl_theta_row_scale,
      OptBool compute_stats,
      OptBool label_meta_without_names,
      OptBool share_label_meta,
      OptBool deferred_label_check,
      OptInt lp_build_threads,
      OptBool drop_element_collections,
      OptName output_plan_name,
      OptInt output_plan_max_cells,
      OptName output_plan_storage_name,
      OptName aperture_resident_storage_name,
      OptName solution_cache_storage_name,
      OptName basis_storage_name,
      OptBool aperture_resident_collections,
      LpValidationOptions validation,
      OptName solver_name) const
  {
    LpMatrixOptions opts;
    opts.solver_name = solver_name.value_or(std::string {});
    opts.lp_coeff_ratio_threshold = lp_coeff_ratio_threshold;
    if (equilibration_method_name) {
      opts.equilibration_method =
          gtopt::require_enum<gtopt::LpEquilibrationMethod>(
              "equilibration_method", *equilibration_method_name);
    }
    if (fast_sqrt_method_name) {
      opts.fast_sqrt_method = gtopt::require_enum<gtopt::FastSqrtMethod>(
          "fast_sqrt_method", *fast_sqrt_method_name);
    }
    // Ruiz iteration cap / tolerance: unset when the JSON omits them, so
    // the consumer applies LpMatrixOptions::default_ruiz_* (5 / 1e-3).
    opts.ruiz_max_iterations = ruiz_max_iterations;
    opts.ruiz_tolerance = ruiz_tolerance;
    opts.pin_logic_rows = pin_logic_rows;
    opts.drop_tiny_cut_coeffs = drop_tiny_cut_coeffs;
    opts.cut_coeff_raw_rel_eps = cut_coeff_raw_rel_eps;
    opts.water_dual_target = water_dual_target;
    opts.water_dual_clamp = water_dual_clamp;
    opts.kvl_row_scale = kvl_row_scale;
    opts.kvl_row_clamp = kvl_row_clamp;
    opts.kvl_x_ref = kvl_x_ref;
    opts.kvl_theta_row_scale = kvl_theta_row_scale;
    opts.compute_stats = compute_stats;
    opts.label_meta_without_names = label_meta_without_names;
    opts.share_label_meta = share_label_meta;
    opts.deferred_label_check = deferred_label_check;
    opts.lp_build_threads = lp_build_threads;
    opts.drop_element_collections = drop_element_collections;
    opts.output_plan_max_cells = output_plan_max_cells;
    if (output_plan_storage_name) {
      opts.output_plan_storage = gtopt::require_enum<gtopt::ResidentStorage>(
          "output_plan_storage", *output_plan_storage_name);
    }
    if (aperture_resident_storage_name) {
      opts.aperture_resident_storage =
          gtopt::require_enum<gtopt::ResidentStorage>(
              "aperture_resident_storage", *aperture_resident_storage_name);
    }
    if (solution_cache_storage_name) {
      opts.solution_cache_storage = gtopt::require_enum<gtopt::ResidentStorage>(
          "solution_cache_storage", *solution_cache_storage_name);
    }
    if (basis_storage_name) {
      opts.basis_storage = gtopt::require_enum<gtopt::ResidentStorage>(
          "basis_storage", *basis_storage_name);
    }
    opts.aperture_resident_collections = aperture_resident_collections;
    if (output_plan_name) {
      opts.output_plan = gtopt::require_enum<gtopt::OutputPlanMode>(
          "output_plan", *output_plan_name);
    }
    opts.validation = validation;
    return opts;
  }
};

template<>
struct json_data_contract<LpMatrixOptions>
{
  using constructor_t = LpMatrixOptionsConstructor;

  using type =
      json_member_list<json_number_null<"lp_coeff_ratio_threshold", OptReal>,
                       json_string_null<"equilibration_method", OptName>,
                       json_string_null<"fast_sqrt_method", OptName>,
                       json_number_null<"ruiz_max_iterations", OptInt>,
                       json_number_null<"ruiz_tolerance", OptReal>,
                       json_bool_null<"pin_logic_rows", OptBool>,
                       json_bool_null<"drop_tiny_cut_coeffs", OptBool>,
                       json_number_null<"cut_coeff_raw_rel_eps", OptReal>,
                       json_number_null<"water_dual_target", OptReal>,
                       json_number_null<"water_dual_clamp", OptReal>,
                       json_bool_null<"kvl_row_scale", OptBool>,
                       json_number_null<"kvl_row_clamp", OptReal>,
                       json_number_null<"kvl_x_ref", OptReal>,
                       json_bool_null<"kvl_theta_row_scale", OptBool>,
                       json_bool_null<"compute_stats", OptBool>,
                       json_bool_null<"label_meta_without_names", OptBool>,
                       json_bool_null<"share_label_meta", OptBool>,
                       json_bool_null<"deferred_label_check", OptBool>,
                       json_number_null<"lp_build_threads", OptInt>,
                       json_bool_null<"drop_element_collections", OptBool>,
                       json_string_null<"output_plan", OptName>,
                       json_number_null<"output_plan_max_cells", OptInt>,
                       json_string_null<"output_plan_storage", OptName>,
                       json_string_null<"aperture_resident_storage", OptName>,
                       json_string_null<"solution_cache_storage", OptName>,
                       json_string_null<"basis_storage", OptName>,
                       json_bool_null<"aperture_resident_collections", OptBool>,
                       json_class_null<"validation", LpValidationOptions>,
                       json_string_null<"solver_name", OptName>>;

  static auto to_json_data(LpMatrixOptions const& opt)
  {
    const OptName eq_name = opt.equilibration_method
        ? OptName {std::string(gtopt::enum_name(*opt.equilibration_method))}
        : OptName {};
    const OptName sqrt_name = opt.fast_sqrt_method
        ? OptName {std::string(gtopt::enum_name(*opt.fast_sqrt_method))}
        : OptName {};
    const OptName plan_name = opt.output_plan
        ? OptName {std::string(gtopt::enum_name(*opt.output_plan))}
        : OptName {};
    const auto storage_name = [](const auto& v)
    { return v ? OptName {std::string(gtopt::enum_name(*v))} : OptName {}; };
    return gtopt::json_tuple(
        opt.lp_coeff_ratio_threshold,
        OptName {eq_name},
        OptName {sqrt_name},
        opt.ruiz_max_iterations,
        opt.ruiz_tolerance,
        opt.pin_logic_rows,
        opt.drop_tiny_cut_coeffs,
        opt.cut_coeff_raw_rel_eps,
        opt.water_dual_target,
        opt.water_dual_clamp,
        opt.kvl_row_scale,
        opt.kvl_row_clamp,
        opt.kvl_x_ref,
        opt.kvl_theta_row_scale,
        opt.compute_stats,
        opt.label_meta_without_names,
        opt.share_label_meta,
        opt.deferred_label_check,
        opt.lp_build_threads,
        opt.drop_element_collections,
        OptName {plan_name},
        opt.output_plan_max_cells,
        storage_name(opt.output_plan_storage),
        storage_name(opt.aperture_resident_storage),
        storage_name(opt.solution_cache_storage),
        storage_name(opt.basis_storage),
        opt.aperture_resident_collections,
        opt.validation,
        opt.solver_name.empty() ? OptName {} : OptName {opt.solver_name});
  }
};

}  // namespace daw::json
