/**
 * @file      json_sddp_failure_dump.hpp
 * @brief     JSON contracts of the SDDP failure / infeasibility-loop dump
 *            sidecars (write-only)
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_solver_options.hpp>
#include <gtopt/sddp_failure_dump.hpp>

namespace daw::json
{

template<>
struct json_data_contract<gtopt::LoopStateValue>
{
  using type = json_member_list<json_string<"name", std::string>,
                                json_number<"uid", int>,
                                json_number<"value", double>,
                                json_number<"low", double>,
                                json_number<"upp", double>>;

  [[nodiscard]] static auto to_json_data(gtopt::LoopStateValue const& v)
  {
    return std::forward_as_tuple(v.name, v.uid, v.value, v.low, v.upp);
  }
};

template<>
struct json_data_contract<gtopt::ApertureFailureRecord>
{
  using type =
      json_member_list<json_string<"kind", std::string>,
                       json_string<"solver", std::string>,
                       json_number<"status", int>,
                       json_number<"solve_s", double>,
                       json_number<"limit_s", double>,
                       json_number<"effective_limit_s", double>,
                       json_number<"iteration", int>,
                       json_number<"scene", int>,
                       json_number<"phase", int>,
                       json_number<"aperture", int>,
                       json_string<"rescue", std::string>,
                       json_string<"fcut_failure", std::string>,
                       json_string<"elastic_retry", std::string>,
                       json_number<"elastic_retry_s", double>,
                       json_number<"elastic_retry_solves", int>,
                       json_string<"lp_file", std::string>,
                       json_class<"solver_options", gtopt::SolverOptions>,
                       json_array<"trial_state", gtopt::LoopStateValue>,
                       json_number<"infeasible_repeats", int>>;

  [[nodiscard]] static auto to_json_data(gtopt::ApertureFailureRecord const& r)
  {
    return std::forward_as_tuple(r.kind,
                                 r.solver,
                                 r.status,
                                 r.solve_s,
                                 r.limit_s,
                                 r.effective_limit_s,
                                 r.iteration,
                                 r.scene,
                                 r.phase,
                                 r.aperture,
                                 r.rescue,
                                 r.fcut_failure,
                                 r.elastic_retry,
                                 r.elastic_retry_s,
                                 r.elastic_retry_solves,
                                 r.lp_file,
                                 r.solver_options,
                                 r.trial_state,
                                 r.infeasible_repeats);
  }
};

template<>
struct json_data_contract<gtopt::LoopFeasibilityCut>
{
  using type = json_member_list<json_number<"iteration", int>,
                                json_number<"scene", int>,
                                json_number<"row", int>,
                                json_number<"rhs", double>,
                                json_number<"activity", double>,
                                json_bool<"violated">,
                                json_number<"unknown_columns", int>,
                                json_array<"names", std::string>,
                                json_array<"coefficients", double>>;

  [[nodiscard]] static auto to_json_data(gtopt::LoopFeasibilityCut const& c)
  {
    return std::forward_as_tuple(c.iteration,
                                 c.scene,
                                 c.row,
                                 c.rhs,
                                 c.activity,
                                 c.violated,
                                 c.unknown_columns,
                                 c.names,
                                 c.coefficients);
  }
};

template<>
struct json_data_contract<gtopt::InfeasibilityLoopRecord>
{
  using type = json_member_list<
      json_string<"pass", std::string>,
      json_number<"iteration", int>,
      json_number<"scene", int>,
      json_number<"phase", int>,
      json_number<"aperture", int>,
      json_number<"count", int>,
      json_number<"state_dimension", int>,
      json_number<"threshold", int>,
      json_string<"solver", std::string>,
      json_string<"lp_file", std::string>,
      json_array<"trial_state", gtopt::LoopStateValue>,
      json_array<"feasibility_cuts", gtopt::LoopFeasibilityCut>,
      json_number<"violated_cuts", int>,
      json_array<"conflict", std::string>>;

  [[nodiscard]] static auto to_json_data(
      gtopt::InfeasibilityLoopRecord const& r)
  {
    return std::forward_as_tuple(r.pass,
                                 r.iteration,
                                 r.scene,
                                 r.phase,
                                 r.aperture,
                                 r.count,
                                 r.state_dimension,
                                 r.threshold,
                                 r.solver,
                                 r.lp_file,
                                 r.trial_state,
                                 r.feasibility_cuts,
                                 r.violated_cuts,
                                 r.conflict);
  }
};

template<>
struct json_data_contract<gtopt::LoopSourceCuts>
{
  using type = json_member_list<json_string<"elastic_lp_file", std::string>,
                                json_array<"cuts", gtopt::LoopFeasibilityCut>>;

  [[nodiscard]] static auto to_json_data(gtopt::LoopSourceCuts const& r)
  {
    return std::forward_as_tuple(r.elastic_lp_file, r.cuts);
  }
};

}  // namespace daw::json
