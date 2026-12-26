// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      option_class.cpp
 * @brief     Option classes for the run-configuration signatures (#1103)
 * @date      2026-12-15
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <array>
#include <string_view>

#include <gtopt/option_class.hpp>

namespace gtopt
{
namespace
{

struct TopLevelClass
{
  std::string_view key {};
  OptionClass cls {OptionClass::cosmetic};
};

// Every top-level member of the `PlanningOptions` JSON contract
// (include/gtopt/json/json_options.hpp).  test_run_manifest.cpp fails if
// the contract gains or loses a member.
// clang-format off
constexpr std::array k_top_level = std::to_array<TopLevelClass>({
    {.key = "input_directory", .cls = OptionClass::cosmetic},
    {.key = "input_format", .cls = OptionClass::cosmetic},
    {.key = "annual_discount_rate", .cls = OptionClass::model},
    {.key = "output_directory", .cls = OptionClass::cosmetic},
    {.key = "output_format", .cls = OptionClass::cosmetic},
    {.key = "output_compression", .cls = OptionClass::cosmetic},
    {.key = "output_compression_level", .cls = OptionClass::cosmetic},
    {.key = "output_round_decimals", .cls = OptionClass::cosmetic},
    {.key = "output_drop_rounded_zeros", .cls = OptionClass::cosmetic},
    {.key = "output_write_empty", .cls = OptionClass::cosmetic},
    {.key = "output_precision", .cls = OptionClass::cosmetic},
    {.key = "output_mantissa_bits", .cls = OptionClass::cosmetic},
    {.key = "output_partition", .cls = OptionClass::cosmetic},
    {.key = "output_buffer_cells", .cls = OptionClass::cosmetic},
    {.key = "output_row_group_rows", .cls = OptionClass::cosmetic},
    {.key = "output_key_encoding", .cls = OptionClass::cosmetic},
    {.key = "output_value_encoding", .cls = OptionClass::cosmetic},
    {.key = "output_probe_overlap", .cls = OptionClass::cosmetic},
    {.key = "output_flush_parallel", .cls = OptionClass::cosmetic},
    {.key = "output_fsync", .cls = OptionClass::cosmetic},
    {.key = "output_preflight", .cls = OptionClass::cosmetic},
    {.key = "output_min_free_mb", .cls = OptionClass::cosmetic},
    {.key = "keep_partial_outputs", .cls = OptionClass::cosmetic},
    {.key = "output_anonymous_staging", .cls = OptionClass::cosmetic},
    {.key = "output_usage_metrics", .cls = OptionClass::cosmetic},
    {.key = "output_dense_integer", .cls = OptionClass::cosmetic},
    {.key = "output_dense_continuous", .cls = OptionClass::cosmetic},
    {.key = "use_uid_fname", .cls = OptionClass::cosmetic},
    {.key = "signal_handling", .cls = OptionClass::cosmetic},
    {.key = "time_limits_count_suspended", .cls = OptionClass::cosmetic},
    {.key = "method", .cls = OptionClass::model},
    {.key = "build_mode", .cls = OptionClass::model},
    {.key = "log_directory", .cls = OptionClass::cosmetic},
    {.key = "lp_debug", .cls = OptionClass::cosmetic},
    {.key = "lp_error", .cls = OptionClass::cosmetic},
    {.key = "lp_compression", .cls = OptionClass::cosmetic},
    {.key = "lp_only", .cls = OptionClass::cosmetic},
    {.key = "lp_fingerprint", .cls = OptionClass::cosmetic},
    {.key = "lp_scales", .cls = OptionClass::numerical},
    {.key = "lp_debug_scene_min", .cls = OptionClass::cosmetic},
    {.key = "lp_debug_scene_max", .cls = OptionClass::cosmetic},
    {.key = "lp_debug_phase_min", .cls = OptionClass::cosmetic},
    {.key = "lp_debug_phase_max", .cls = OptionClass::cosmetic},
    {.key = "model_options", .cls = OptionClass::model},
    {.key = "monolithic_options", .cls = OptionClass::model},
    {.key = "sddp_options", .cls = OptionClass::numerical},
    {.key = "cascade_options", .cls = OptionClass::model},
    {.key = "solver_options", .cls = OptionClass::numerical},
    {.key = "lp_matrix_options", .cls = OptionClass::numerical},
    {.key = "gas_options", .cls = OptionClass::model},
    {.key = "reserve_market_options", .cls = OptionClass::model},
    {.key = "sanity_options", .cls = OptionClass::cosmetic},
    {.key = "resource_limits", .cls = OptionClass::cosmetic},
    {.key = "input_options", .cls = OptionClass::model},
    {.key = "integrity_options", .cls = OptionClass::security},
    {.key = "variable_scales", .cls = OptionClass::model},
    {.key = "constraint_mode", .cls = OptionClass::model},
    {.key = "write_out", .cls = OptionClass::cosmetic},
    {.key = "ampl", .cls = OptionClass::model},
});

// Same section rules as fix/141-options (k_option_class_overrides):
// scaling / tolerances are numerical; labels, units leniency, dumps,
// pools and I/O threads are cosmetic; API auth is security.
constexpr auto k_overrides = std::to_array<OptionClassOverride>({
    {.group = "model_options", .leaf = "scale_objective", .cls = OptionClass::numerical},
    {.group = "model_options", .leaf = "auto_scale", .cls = OptionClass::numerical},
    {.group = "model_options", .leaf = "auto_scale_batteries", .cls = OptionClass::numerical},
    {.group = "model_options", .leaf = "auto_scale_storage", .cls = OptionClass::numerical},
    {.group = "model_options", .leaf = "energy_scale_mode", .cls = OptionClass::numerical},
    {.group = "model_options", .leaf = "scale_theta", .cls = OptionClass::numerical},
    {.group = "model_options", .leaf = "scale_loss_link", .cls = OptionClass::numerical},
    {.group = "model_options", .leaf = "power_scale_mode", .cls = OptionClass::numerical},
    {.group = "model_options", .leaf = "lp_reduction", .cls = OptionClass::numerical},
    {.group = "model_options", .leaf = "demand_fail_rhs_shift", .cls = OptionClass::numerical},
    {.group = "model_options", .leaf = "sos2_fallback", .cls = OptionClass::numerical},
    {.group = "model_options", .leaf = "ac_opf_tolerance", .cls = OptionClass::numerical},
    {.group = "model_options", .leaf = "ac_opf_max_iterations", .cls = OptionClass::numerical},
    {.group = "model_options", .leaf = "ac_opf_nlp_max_iterations", .cls = OptionClass::numerical},
    {.group = "model_options", .leaf = "ac_opf_nlp_linear_solver", .cls = OptionClass::numerical},
    {.group = "model_options", .leaf = "ac_opf_warm_start", .cls = OptionClass::numerical},
    {.group = "model_options", .leaf = "lp_label_style", .cls = OptionClass::cosmetic},
    {.group = "model_options", .leaf = "units_mode", .cls = OptionClass::cosmetic},
    {.group = "model_options", .leaf = "reserve_coupling", .cls = OptionClass::cosmetic},
    {.group = "model_options", .leaf = "uc_nonchronological_data", .cls = OptionClass::cosmetic},
    {.group = "model_options", .leaf = "ac_check_threads", .cls = OptionClass::cosmetic},
    {.group = "model_options", .leaf = "ldf_ac_threads", .cls = OptionClass::cosmetic},

    {.group = "sddp_options", .leaf = "api_enabled", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "cut_directory", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "save_per_iteration", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "fcut_log", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "save_aperture_lp", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "aperture_failure_dump", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "aperture_failure_dump_max", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "aperture_fcut_dump_after", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "infeasibility_dump_after", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "infeasibility_dump_factor", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "infeasibility_dump_keep", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "infeasibility_dump_max_mb", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "infeasibility_dump_iis", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "cut_audit_oracle", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "release_after_alpha", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "share_cell_scales", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "free_solver_scratch", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "release_backends", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "low_memory_mode", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "memory_codec", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "memory_checksum", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "pool_cpu_factor", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "build_pool_cpu_factor", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "pool_memory_limit_mb", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "pool_max_process_swap_mb", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "pool_swap_growth_mb", .cls = OptionClass::cosmetic},
    {.group = "sddp_options", .leaf = "api_stop_auth", .cls = OptionClass::security},
    {.group = "sddp_options", .leaf = "api_status_mode", .cls = OptionClass::security},

    {.group = "cascade_options", .leaf = "write_level_outputs", .cls = OptionClass::cosmetic},
    {.group = "input_options", .leaf = "long_index_build", .cls = OptionClass::cosmetic},

    {.group = "lp_matrix_options", .leaf = "compute_stats", .cls = OptionClass::cosmetic},
    {.group = "lp_matrix_options", .leaf = "label_meta_without_names", .cls = OptionClass::cosmetic},
    {.group = "lp_matrix_options", .leaf = "share_label_meta", .cls = OptionClass::cosmetic},
    {.group = "lp_matrix_options", .leaf = "deferred_label_check", .cls = OptionClass::cosmetic},
    {.group = "lp_matrix_options", .leaf = "lp_build_threads", .cls = OptionClass::cosmetic},
    {.group = "lp_matrix_options", .leaf = "drop_element_collections", .cls = OptionClass::cosmetic},
    {.group = "lp_matrix_options", .leaf = "output_plan", .cls = OptionClass::cosmetic},
    {.group = "lp_matrix_options", .leaf = "output_plan_max_cells", .cls = OptionClass::cosmetic},
    {.group = "lp_matrix_options", .leaf = "output_plan_storage", .cls = OptionClass::cosmetic},
    {.group = "lp_matrix_options", .leaf = "aperture_resident_storage", .cls = OptionClass::cosmetic},
    {.group = "lp_matrix_options", .leaf = "solution_cache_storage", .cls = OptionClass::cosmetic},
    {.group = "lp_matrix_options", .leaf = "basis_storage", .cls = OptionClass::cosmetic},
    {.group = "lp_matrix_options", .leaf = "aperture_resident_collections", .cls = OptionClass::cosmetic},
    {.group = "lp_matrix_options", .leaf = "validation", .cls = OptionClass::cosmetic},
});
// clang-format on

}  // namespace

std::span<const OptionClassOverride> option_class_overrides() noexcept
{
  return k_overrides;
}

std::optional<OptionClass> option_group_class(std::string_view group) noexcept
{
  for (const auto& entry : k_top_level) {
    if (entry.key == group) {
      return entry.cls;
    }
  }
  return std::nullopt;
}

std::optional<OptionClass> option_class_for_path(std::string_view path) noexcept
{
  const auto dot = path.find('.');
  if (dot == std::string_view::npos) {
    return option_group_class(path);
  }
  const auto group = path.substr(0, dot);
  const auto rest = path.substr(dot + 1);
  const auto group_cls = option_group_class(group);
  if (!group_cls) {
    return std::nullopt;
  }
  for (const auto& o : k_overrides) {
    if (o.group == group && o.leaf == rest) {
      return o.cls;
    }
  }
  return group_cls;
}

}  // namespace gtopt
