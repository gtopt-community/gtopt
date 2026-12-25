/**
 * @file      json_cascade_progress.hpp
 * @brief     daw_json_link contract of `cascade_progress.json`
 * @date      2026-12-05
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The cascade resume checkpoint, as written / read.  Every member is
 * optional (a missing member keeps its default, an unknown one is
 * ignored).  The contract lives in a header so the strict validator
 * (`JsonStrictRoot::cascade_progress`, json_strict.cpp) builds its shape
 * from it: daw's own integer checks are incomplete (pinned 3.31: a
 * signed member wraps inside the 32-bit unsigned range, `2147483648` ->
 * INT_MIN; an unsigned 64-bit member wraps at 20 digits; an exponent
 * gives garbage), so the integer ranges are enforced by the shape and the
 * checked members below are a second line only.
 */

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <gtopt/index_type.hpp>

namespace gtopt::cascade_progress_detail
{

/// `levels[].options` of `cascade_progress.json`.
struct ProgressLevelOptionsFile
{
  std::optional<int> max_iterations {};
  std::optional<int> min_iterations {};
  std::optional<double> convergence_tol {};
  std::optional<double> stationary_tol {};
  std::optional<int> stationary_window {};
  std::optional<double> stationary_lb_tol {};
  std::optional<bool> stationary_stop_with_fcuts {};
  std::optional<bool> simulation_mode {};
};

/// One `levels[]` entry of `cascade_progress.json`.
struct ProgressLevelFile
{
  std::optional<std::uint64_t> index {};
  std::optional<std::string> name {};
  std::optional<std::string> status {};
  std::optional<bool> converged {};
  std::optional<int> iters {};
  std::optional<Index> global_iter_after {};
  std::optional<std::string> cuts_file {};
  std::optional<ProgressLevelOptionsFile> options {};
};

/// The whole `cascade_progress.json`.
struct ProgressFile
{
  std::optional<int> schema_version {};
  std::optional<std::string> run_id {};
  std::optional<std::vector<ProgressLevelFile>> levels {};
};

}  // namespace gtopt::cascade_progress_detail

namespace daw::json
{

template<>
struct json_data_contract<
    gtopt::cascade_progress_detail::ProgressLevelOptionsFile>
{
  using type = json_member_list<
      json_checked_number_null<"max_iterations", std::optional<int>>,
      json_checked_number_null<"min_iterations", std::optional<int>>,
      json_number_null<"convergence_tol", std::optional<double>>,
      json_number_null<"stationary_tol", std::optional<double>>,
      json_checked_number_null<"stationary_window", std::optional<int>>,
      json_number_null<"stationary_lb_tol", std::optional<double>>,
      json_bool_null<"stationary_stop_with_fcuts", std::optional<bool>>,
      json_bool_null<"simulation_mode", std::optional<bool>>>;

  [[nodiscard]] static auto to_json_data(
      gtopt::cascade_progress_detail::ProgressLevelOptionsFile const& v)
  {
    return std::forward_as_tuple(v.max_iterations,
                                 v.min_iterations,
                                 v.convergence_tol,
                                 v.stationary_tol,
                                 v.stationary_window,
                                 v.stationary_lb_tol,
                                 v.stationary_stop_with_fcuts,
                                 v.simulation_mode);
  }
};

template<>
struct json_data_contract<gtopt::cascade_progress_detail::ProgressLevelFile>
{
  using type = json_member_list<
      json_checked_number_null<"index", std::optional<std::uint64_t>>,
      json_string_null<"name", std::optional<std::string>>,
      json_string_null<"status", std::optional<std::string>>,
      json_bool_null<"converged", std::optional<bool>>,
      json_checked_number_null<"iters", std::optional<int>>,
      json_checked_number_null<"global_iter_after",
                               std::optional<gtopt::Index>>,
      json_string_null<"cuts_file", std::optional<std::string>>,
      json_class_null<"options",
                      std::optional<gtopt::cascade_progress_detail::
                                        ProgressLevelOptionsFile>>>;

  [[nodiscard]] static auto to_json_data(
      gtopt::cascade_progress_detail::ProgressLevelFile const& v)
  {
    return std::forward_as_tuple(v.index,
                                 v.name,
                                 v.status,
                                 v.converged,
                                 v.iters,
                                 v.global_iter_after,
                                 v.cuts_file,
                                 v.options);
  }
};

template<>
struct json_data_contract<gtopt::cascade_progress_detail::ProgressFile>
{
  using type = json_member_list<
      json_checked_number_null<"schema_version", std::optional<int>>,
      json_string_null<"run_id", std::optional<std::string>>,
      json_array_null<"levels",
                      std::optional<std::vector<
                          gtopt::cascade_progress_detail::ProgressLevelFile>>>>;

  [[nodiscard]] static auto to_json_data(
      gtopt::cascade_progress_detail::ProgressFile const& v)
  {
    return std::forward_as_tuple(v.schema_version, v.run_id, v.levels);
  }
};

}  // namespace daw::json
