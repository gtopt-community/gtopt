/**
 * @file      json_options.hpp
 * @brief     JSON serialization for PlanningOptions
 * @date      Sun Apr 20 16:01:20 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <optional>

#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_ampl_options.hpp>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_cascade_options.hpp>
#include <gtopt/json/json_enum_option.hpp>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_gas_options.hpp>
#include <gtopt/json/json_input_options.hpp>
#include <gtopt/json/json_integrity_options.hpp>
#include <gtopt/json/json_lp_matrix_options.hpp>
#include <gtopt/json/json_model_options.hpp>
#include <gtopt/json/json_monolithic_options.hpp>
#include <gtopt/json/json_reserve_market_options.hpp>
#include <gtopt/json/json_resource_limits.hpp>
#include <gtopt/json/json_sanity_options.hpp>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/json/json_solver_options.hpp>
#include <gtopt/json/json_variable_scale.hpp>
#include <gtopt/json/json_write.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/planning_options.hpp>

namespace daw::json
{
using gtopt::BuildMode;
using gtopt::CompressionCodec;
using gtopt::ConstraintMode;
using gtopt::DataFormat;
using gtopt::IntegrityOptions;
using gtopt::LpMatrixOptions;
using gtopt::MethodType;
using gtopt::OutputFsync;
using gtopt::OutputKeyEncoding;
using gtopt::OutputPartition;
using gtopt::OutputPrecision;
using gtopt::OutputValueEncoding;
using gtopt::PlanningOptions;
using gtopt::SignalHandling;
using gtopt::SolverOptions;

/// Custom constructor: converts JSON strings → typed enums for PlanningOptions.
///
/// The 11 legacy top-level mirror fields (`demand_fail_cost`,
/// `reserve_fail_cost`, `hydro_fail_cost`, `hydro_use_value`,
/// `use_line_losses`, `loss_segments`, `use_kirchhoff`, `use_single_bus`,
/// `kirchhoff_threshold`, `scale_objective`, `scale_theta`) were removed
/// 2026-05-17 per §11.  JSON files placing those keys at the top level
/// are now rejected by `StrictParsePolicy`; place them inside
/// `options.model_options.*` (test fixtures were migrated by
/// `tools/migrate_legacy_options_to_model_options.py`).
struct PlanningOptionsConstructor
{
  [[nodiscard]] PlanningOptions operator()(
      OptName input_directory,
      OptName input_format_str,
      OptReal annual_discount_rate,
      OptName output_directory,
      OptName output_format_str,
      OptName output_compression_str,
      OptInt output_compression_level,
      OptInt output_round_decimals,
      OptBool output_drop_rounded_zeros,
      OptBool output_write_empty,
      OptName output_precision_str,
      OptInt output_mantissa_bits,
      OptName output_partition_str,
      OptInt output_buffer_cells,
      OptInt output_row_group_rows,
      OptName output_key_encoding_str,
      OptName output_value_encoding_str,
      OptBool output_probe_overlap,
      OptBool output_flush_parallel,
      OptName output_fsync_str,
      OptBool output_preflight,
      OptInt output_min_free_mb,
      OptBool keep_partial_outputs,
      OptBool output_anonymous_staging,
      OptBool output_usage_metrics,
      OptBool output_dense_integer,
      OptBool output_dense_continuous,
      OptBool use_uid_fname,
      OptName signal_handling_str,
      OptBool time_limits_count_suspended,
      OptName method_str,
      OptName build_mode_str,
      OptName log_directory,
      OptBool lp_debug,
      OptBool lp_error,
      OptName lp_compression_str,
      OptBool lp_only,
      OptBool lp_fingerprint,
      OptName lp_scales_str,
      OptInt lp_debug_scene_min,
      OptInt lp_debug_scene_max,
      OptInt lp_debug_phase_min,
      OptInt lp_debug_phase_max,
      ModelOptions model_options,
      MonolithicOptions monolithic_options,
      SddpOptions sddp_options,
      CascadeOptions cascade_options,
      std::optional<SolverOptions> solver_options,
      LpMatrixOptions lp_matrix_options,
      GasOptions gas_options,
      ReserveMarketOptions reserve_market_options,
      SanityOptions sanity_options,
      ResourceLimits resource_limits,
      InputOptions input_options,
      const IntegrityOptions& integrity_options,
      gtopt::Array<VariableScale> variable_scales,
      OptName constraint_mode_str,
      OptName write_out_str,
      gtopt::OptAmplOptions ampl) const
  {
    PlanningOptions opts;
    opts.input_directory = std::move(input_directory);
    if (input_format_str) {
      opts.input_format =
          gtopt::require_enum<DataFormat>("input_format", *input_format_str);
    }

    // annual_discount_rate: canonical location is `simulation`, not
    // `options` — keep the deprecation warning even after the §11
    // top-level deletion (the field still exists on PlanningOptions
    // for back-compat).
    if (annual_discount_rate) {
      SPDLOG_WARN(
          "deprecated option 'annual_discount_rate': "
          "use 'simulation.annual_discount_rate' instead");
    }
    opts.annual_discount_rate = annual_discount_rate;

    opts.output_directory = std::move(output_directory);
    if (output_format_str) {
      opts.output_format =
          gtopt::require_enum<DataFormat>("output_format", *output_format_str);
    }
    if (output_compression_str) {
      opts.output_compression = gtopt::require_enum<CompressionCodec>(
          "output_compression", *output_compression_str);
    }
    opts.output_compression_level = output_compression_level;
    opts.output_round_decimals = output_round_decimals;
    opts.output_drop_rounded_zeros = output_drop_rounded_zeros;
    opts.output_write_empty = output_write_empty;
    if (output_precision_str) {
      opts.output_precision = gtopt::require_enum<OutputPrecision>(
          "output_precision", *output_precision_str);
    }
    opts.output_mantissa_bits = output_mantissa_bits;
    if (output_partition_str) {
      opts.output_partition = gtopt::require_enum<OutputPartition>(
          "output_partition", *output_partition_str);
    }
    opts.output_buffer_cells = output_buffer_cells;
    opts.output_row_group_rows = output_row_group_rows;
    if (output_key_encoding_str) {
      opts.output_key_encoding = gtopt::require_enum<OutputKeyEncoding>(
          "output_key_encoding", *output_key_encoding_str);
    }
    if (output_value_encoding_str) {
      opts.output_value_encoding = gtopt::require_enum<OutputValueEncoding>(
          "output_value_encoding", *output_value_encoding_str);
    }
    opts.output_probe_overlap = output_probe_overlap;
    opts.output_flush_parallel = output_flush_parallel;
    if (output_fsync_str) {
      opts.output_fsync =
          gtopt::require_enum<OutputFsync>("output_fsync", *output_fsync_str);
    }
    opts.output_preflight = output_preflight;
    opts.output_min_free_mb = output_min_free_mb;
    opts.keep_partial_outputs = keep_partial_outputs;
    opts.output_anonymous_staging = output_anonymous_staging;
    opts.output_usage_metrics = output_usage_metrics;
    opts.output_dense_integer = output_dense_integer;
    opts.output_dense_continuous = output_dense_continuous;
    opts.use_uid_fname = use_uid_fname;
    if (signal_handling_str) {
      opts.signal_handling = gtopt::require_enum<SignalHandling>(
          "signal_handling", *signal_handling_str);
    }
    opts.time_limits_count_suspended = time_limits_count_suspended;
    if (method_str) {
      opts.method = gtopt::require_enum<MethodType>("method", *method_str);
    }
    if (build_mode_str) {
      opts.build_mode =
          gtopt::require_enum<BuildMode>("build_mode", *build_mode_str);
    }
    opts.log_directory = std::move(log_directory);
    opts.lp_debug = lp_debug;
    opts.lp_error = lp_error;
    if (lp_compression_str) {
      opts.lp_compression = gtopt::require_enum<CompressionCodec>(
          "lp_compression", *lp_compression_str);
    }
    opts.lp_only = lp_only;
    opts.lp_fingerprint = lp_fingerprint;
    if (lp_scales_str) {
      opts.lp_scales = gtopt::require_enum<gtopt::LpScalesLevel>(
          "lp_scales", *lp_scales_str);
    }
    opts.lp_debug_scene_min = lp_debug_scene_min;
    opts.lp_debug_scene_max = lp_debug_scene_max;
    opts.lp_debug_phase_min = lp_debug_phase_min;
    opts.lp_debug_phase_max = lp_debug_phase_max;
    opts.model_options = model_options;
    opts.monolithic_options = std::move(monolithic_options);
    opts.sddp_options = std::move(sddp_options);
    opts.cascade_options = std::move(cascade_options);
    // Parsed with the per-pass constructor: an omitted field stays at its
    // struct sentinel, so `PlanningOptions::merge` (`merge_pass`) layers
    // only the fields a planning file sets explicitly.
    opts.solver_options = std::move(solver_options).value_or(SolverOptions {});
    opts.lp_matrix_options = std::move(lp_matrix_options);
    opts.gas_options = gas_options;
    opts.reserve_market_options = std::move(reserve_market_options);
    opts.sanity_options = std::move(sanity_options);
    opts.resource_limits = std::move(resource_limits);
    opts.input_options = input_options;
    opts.integrity_options = std::move(integrity_options);
    opts.variable_scales = std::move(variable_scales);
    if (constraint_mode_str) {
      opts.constraint_mode = gtopt::require_enum<ConstraintMode>(
          "constraint_mode", *constraint_mode_str);
    }
    if (write_out_str) {
      opts.write_out = gtopt::parse_output_selection(*write_out_str);
    }
    opts.ampl = std::move(ampl);
    return opts;
  }
};

template<>
struct json_data_contract<PlanningOptions>
{
  using constructor_t = PlanningOptionsConstructor;

  // The 11 deprecated top-level ModelOptions-mirror keys
  // (`demand_fail_cost`, `reserve_fail_cost`, `hydro_fail_cost`,
  // `hydro_use_value`, `use_line_losses`, `loss_segments`,
  // `use_kirchhoff`, `use_single_bus`, `kirchhoff_threshold`,
  // `scale_objective`, `scale_theta`) were removed from the contract
  // 2026-05-17 per §11.  Place them inside `options.model_options.*`.
  using type = json_member_list<
      json_string_null<"input_directory", OptName>,
      json_string_null<"input_format", OptName>,
      json_number_null<"annual_discount_rate", OptReal>,

      json_string_null<"output_directory", OptName>,
      json_string_null<"output_format", OptName>,
      json_string_null<"output_compression", OptName>,
      json_number_null<"output_compression_level", OptInt>,
      json_number_null<"output_round_decimals", OptInt>,
      json_bool_null<"output_drop_rounded_zeros", OptBool>,
      json_bool_null<"output_write_empty", OptBool>,
      json_string_null<"output_precision", OptName>,
      json_number_null<"output_mantissa_bits", OptInt>,
      json_string_null<"output_partition", OptName>,
      json_number_null<"output_buffer_cells", OptInt>,
      json_number_null<"output_row_group_rows", OptInt>,
      json_string_null<"output_key_encoding", OptName>,
      json_string_null<"output_value_encoding", OptName>,
      json_bool_null<"output_probe_overlap", OptBool>,
      json_bool_null<"output_flush_parallel", OptBool>,
      json_string_null<"output_fsync", OptName>,
      json_bool_null<"output_preflight", OptBool>,
      json_number_null<"output_min_free_mb", OptInt>,
      json_bool_null<"keep_partial_outputs", OptBool>,
      json_bool_null<"output_anonymous_staging", OptBool>,
      json_bool_null<"output_usage_metrics", OptBool>,
      json_bool_null<"output_dense_integer", OptBool>,
      json_bool_null<"output_dense_continuous", OptBool>,
      json_bool_null<"use_uid_fname", OptBool>,
      json_string_null<"signal_handling", OptName>,
      json_bool_null<"time_limits_count_suspended", OptBool>,

      json_string_null<"method", OptName>,
      json_string_null<"build_mode", OptName>,
      json_string_null<"log_directory", OptName>,
      json_bool_null<"lp_debug", OptBool>,
      json_bool_null<"lp_error", OptBool>,
      json_string_null<"lp_compression", OptName>,
      json_bool_null<"lp_only", OptBool>,
      json_bool_null<"lp_fingerprint", OptBool>,
      json_string_null<"lp_scales", OptName>,
      json_number_null<"lp_debug_scene_min", OptInt>,
      json_number_null<"lp_debug_scene_max", OptInt>,
      json_number_null<"lp_debug_phase_min", OptInt>,
      json_number_null<"lp_debug_phase_max", OptInt>,

      json_class_null<"model_options", ModelOptions>,
      json_class_null<"monolithic_options", MonolithicOptions>,
      json_class_null<"sddp_options", SddpOptions>,
      json_class_null<"cascade_options", CascadeOptions>,
      json_pass_solver_options_null<"solver_options">,
      json_class_null<"lp_matrix_options", LpMatrixOptions>,
      json_class_null<"gas_options", GasOptions>,
      json_class_null<"reserve_market_options", ReserveMarketOptions>,
      json_class_null<"sanity_options", SanityOptions>,
      json_class_null<"resource_limits", ResourceLimits>,
      json_class_null<"input_options", InputOptions>,
      json_class_null<"integrity_options", IntegrityOptions>,
      json_array_null<"variable_scales",
                      gtopt::Array<VariableScale>,
                      VariableScale>,
      json_string_null<"constraint_mode", OptName>,
      json_string_null<"write_out", OptName>,
      json_ampl_options_null<"ampl">>;

  static auto to_json_data(PlanningOptions const& opt)
  {
    return gtopt::json_tuple(
        opt.input_directory,
        detail::enum_to_opt_name(opt.input_format),
        opt.annual_discount_rate,

        opt.output_directory,
        detail::enum_to_opt_name(opt.output_format),
        detail::enum_to_opt_name(opt.output_compression),
        opt.output_compression_level,
        opt.output_round_decimals,
        opt.output_drop_rounded_zeros,
        opt.output_write_empty,
        detail::enum_to_opt_name(opt.output_precision),
        opt.output_mantissa_bits,
        detail::enum_to_opt_name(opt.output_partition),
        opt.output_buffer_cells,
        opt.output_row_group_rows,
        detail::enum_to_opt_name(opt.output_key_encoding),
        detail::enum_to_opt_name(opt.output_value_encoding),
        opt.output_probe_overlap,
        opt.output_flush_parallel,
        detail::enum_to_opt_name(opt.output_fsync),
        opt.output_preflight,
        opt.output_min_free_mb,
        opt.keep_partial_outputs,
        opt.output_anonymous_staging,
        opt.output_usage_metrics,
        opt.output_dense_integer,
        opt.output_dense_continuous,
        opt.use_uid_fname,
        detail::enum_to_opt_name(opt.signal_handling),
        opt.time_limits_count_suspended,

        detail::enum_to_opt_name(opt.method),
        detail::enum_to_opt_name(opt.build_mode),
        opt.log_directory,
        opt.lp_debug,
        opt.lp_error,
        detail::enum_to_opt_name(opt.lp_compression),
        opt.lp_only,
        opt.lp_fingerprint,
        detail::enum_to_opt_name(opt.lp_scales),
        opt.lp_debug_scene_min,
        opt.lp_debug_scene_max,
        opt.lp_debug_phase_min,
        opt.lp_debug_phase_max,

        opt.model_options,
        opt.monolithic_options,
        opt.sddp_options,
        opt.cascade_options,
        std::optional<SolverOptions> {opt.solver_options},
        opt.lp_matrix_options,
        opt.gas_options,
        opt.reserve_market_options,
        opt.sanity_options,
        opt.resource_limits,
        opt.input_options,
        opt.integrity_options,
        opt.variable_scales,
        detail::enum_to_opt_name(opt.constraint_mode),
        opt.write_out.has_value()
            ? std::optional<std::string> {gtopt::output_selection_to_string(
                  *opt.write_out)}
            : std::optional<std::string> {},
        opt.ampl);
  }
};

}  // namespace daw::json
