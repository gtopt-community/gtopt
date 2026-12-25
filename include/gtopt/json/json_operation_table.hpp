// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      json_operation_table.hpp
 * @brief     JSON binding of OperationTable
 * @date      Wed Dec 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/operation_table.hpp>

namespace daw::json
{
using gtopt::OperationInput;
using gtopt::OperationOutput;
using gtopt::OperationSeepageSegment;
using gtopt::OperationTable;

template<>
struct json_data_contract<OperationSeepageSegment>
{
  using type = json_member_list<json_number<"volume", Real>,
                                json_number<"slope", Real>,
                                json_number<"constant", Real>>;

  constexpr static auto to_json_data(OperationSeepageSegment const& s)
  {
    return std::forward_as_tuple(s.volume, s.slope, s.constant);
  }
};

template<>
struct json_data_contract<OperationInput>
{
  using type =
      json_member_list<json_string<"name", Name>,
                       json_string_null<"volume", OptName>,
                       json_string_null<"seepage", OptName>,
                       json_array_null<"segments",
                                       std::vector<OperationSeepageSegment>,
                                       OperationSeepageSegment>,
                       json_array_null<"inflow", std::vector<Name>, Name>,
                       json_string_null<"right_in", OptName>,
                       json_string_null<"prev_sol", OptName>,
                       json_string_null<"aggregate", OptName>,
                       json_string_null<"prev", OptName>,
                       json_number_null<"initial", OptReal>>;

  constexpr static auto to_json_data(OperationInput const& i)
  {
    return std::forward_as_tuple(i.name,
                                 i.volume,
                                 i.seepage,
                                 i.segments,
                                 i.inflow,
                                 i.right_in,
                                 i.prev_sol,
                                 i.aggregate,
                                 i.prev,
                                 i.initial);
  }
};

template<>
struct json_data_contract<OperationOutput>
{
  using type =
      json_member_list<json_string<"name", Name>, json_string<"expr", Name>>;

  constexpr static auto to_json_data(OperationOutput const& o)
  {
    return std::forward_as_tuple(o.name, o.expr);
  }
};

template<>
struct json_data_contract<OperationTable>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_key_value_null<"params", gtopt::OperationParams, Real, Name>,
      json_key_value_null<"per_stage",
                          gtopt::OperationStageValues,
                          json_array_no_name<Real, std::vector<Real>>,
                          Name>,
      json_array_null<"inputs", std::vector<OperationInput>, OperationInput>,
      json_array_null<"outputs",
                      std::vector<OperationOutput>,
                      OperationOutput>>;

  constexpr static auto to_json_data(OperationTable const& t)
  {
    return std::forward_as_tuple(
        t.uid, t.name, t.params, t.per_stage, t.inputs, t.outputs);
  }
};

}  // namespace daw::json
