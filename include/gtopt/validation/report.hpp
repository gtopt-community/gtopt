/**
 * @file      report.hpp
 * @brief     Reporters of a ValidationResult: log lines and JSON
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 *  - `log_validation_result`: the historical human log lines,
 *    `<prefix>: <message>` at WARN for every warning, then at ERROR for
 *    every error, in production order;
 *  - `validation_result_to_json`: a machine-readable report (daw_json_link
 *    contract in `json/json_validation.hpp`, never hand-rolled):
 *
 *        {"ok": false, "num_errors": 1, "num_warnings": 0,
 *         "diagnostics": [{"severity": "error", "family": "ranges",
 *                          "rule": "", "element_class": "Generator",
 *                          "uid": "3", "name": "g3", "field": "pmax",
 *                          "value": "-1", "message": "..."}]}
 *
 *    `diagnostics` lists warnings first, then errors (log order).
 */

#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/validation/diagnostic.hpp>

namespace gtopt
{

/// Log every finding as `<prefix>: <message>` (warnings, then errors).
void log_validation_result(const ValidationResult& result,
                           std::string_view prefix = "Validation");

/// Flat, serialisable view of one finding (the JSON report row).
struct ValidationReportRow
{
  std::string severity {};
  std::string family {};
  std::string rule {};
  std::string element_class {};
  std::string uid {};
  std::string name {};
  std::string field {};
  std::string value {};
  std::string message {};
};

/// The JSON report document.
struct ValidationReport
{
  bool ok {true};
  std::size_t num_errors {0};
  std::size_t num_warnings {0};
  std::vector<ValidationReportRow> diagnostics {};
};

/// Build the report document of @p result.
[[nodiscard]] ValidationReport make_validation_report(
    const ValidationResult& result);

/// Serialise @p result as the JSON report (see the file comment).
[[nodiscard]] std::string validation_result_to_json(
    const ValidationResult& result);

}  // namespace gtopt
