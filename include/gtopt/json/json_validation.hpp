/**
 * @file      json_validation.hpp
 * @brief     daw::json contracts of the validation JSON report
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Serialisation (and parsing, for tests and tools) of
 * `ValidationReport` (`validation/report.hpp`).
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/validation/report.hpp>

namespace daw::json
{

template<>
struct json_data_contract<gtopt::ValidationReportRow>
{
  using type = json_member_list<json_string<"severity", std::string>,
                                json_string<"family", std::string>,
                                json_string<"rule", std::string>,
                                json_string<"element_class", std::string>,
                                json_string<"uid", std::string>,
                                json_string<"name", std::string>,
                                json_string<"field", std::string>,
                                json_string<"value", std::string>,
                                json_string<"message", std::string>>;

  [[nodiscard]] constexpr static auto to_json_data(
      gtopt::ValidationReportRow const& r)
  {
    return std::forward_as_tuple(r.severity,
                                 r.family,
                                 r.rule,
                                 r.element_class,
                                 r.uid,
                                 r.name,
                                 r.field,
                                 r.value,
                                 r.message);
  }
};

template<>
struct json_data_contract<gtopt::ValidationReport>
{
  using type =
      json_member_list<json_bool<"ok">,
                       json_number<"num_errors", std::size_t>,
                       json_number<"num_warnings", std::size_t>,
                       json_array<"diagnostics", gtopt::ValidationReportRow>>;

  [[nodiscard]] constexpr static auto to_json_data(
      gtopt::ValidationReport const& r)
  {
    return std::forward_as_tuple(
        r.ok, r.num_errors, r.num_warnings, r.diagnostics);
  }
};

}  // namespace daw::json
