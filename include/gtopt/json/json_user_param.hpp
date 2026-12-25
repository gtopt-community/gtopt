/**
 * @file      json_user_param.hpp
 * @brief     JSON serialization for UserParam
 * @date      Wed Apr  2 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/user_param.hpp>

namespace daw::json
{

using gtopt::Real;
using gtopt::UserParam;

template<>
struct json_data_contract<UserParam>
{
  using type =
      json_member_list<json_string<"name", gtopt::Name>,
                       json_number_null<"value", gtopt::OptReal>,
                       json_array_null<"monthly",
                                       std::optional<std::vector<Real>>,
                                       json_number_no_name<Real>>,
                       json_array_null<"stage_uids",
                                       std::optional<std::vector<gtopt::Uid>>,
                                       json_number_no_name<gtopt::Uid>>,
                       json_array_null<"stage_values",
                                       std::optional<std::vector<Real>>,
                                       json_number_no_name<Real>>,
                       json_string_null<"module", gtopt::OptName>,
                       json_bool_null<"option", gtopt::OptBool>,
                       json_number_null<"default", gtopt::OptReal>,
                       json_number_null<"lower", gtopt::OptReal>,
                       json_number_null<"upper", gtopt::OptReal>,
                       json_string_null<"domain", gtopt::OptName>,
                       json_string_null<"doc", gtopt::OptName>,
                       json_array_null<"folded",
                                       std::optional<std::vector<gtopt::Name>>,
                                       std::string>,
                       json_string_null<"source", gtopt::OptName>>;

  [[nodiscard]] constexpr static auto to_json_data(UserParam const& p)
  {
    return std::forward_as_tuple(p.name,
                                 p.value,
                                 p.monthly,
                                 p.stage_uids,
                                 p.stage_values,
                                 p.module,
                                 p.option,
                                 p.option_default,
                                 p.lower,
                                 p.upper,
                                 p.domain,
                                 p.doc,
                                 p.folded,
                                 p.source);
  }
};

}  // namespace daw::json
