// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      json_parse_helpers.hpp
 * @brief     Planning / System JSON parsing for tests, compiled once
 * @date      2026-12-04
 *
 * `daw::json::from_json<Planning>` instantiates the parser of the whole
 * input schema; called from a test file it costs that file's batch tens
 * of seconds of compile time.  These wrappers make the same calls
 * (`daw::json::from_json<T>(json)` with daw's default policy, or with
 * `gtopt::StrictParsePolicy`) in one translation unit,
 * json_parse_helpers.cpp.  The document is passed as a string_view, as
 * the library's own `parse_planning_json` does (`json_document`).
 * Errors propagate unchanged (`daw::json::json_exception`).
 */

#pragma once

#include <string_view>

#include <gtopt/planning.hpp>
#include <gtopt/system.hpp>

namespace gtopt::test_json
{

/// `daw::json::from_json<Planning>(json)`.
[[nodiscard]] Planning planning_from_json(std::string_view json);

/// `daw::json::from_json<Planning>(json, StrictParsePolicy)`.
[[nodiscard]] Planning planning_from_json_strict(std::string_view json);

/// `daw::json::from_json<System>(json)`.
[[nodiscard]] System system_from_json(std::string_view json);

/// `daw::json::from_json<System>(json, StrictParsePolicy)`.
[[nodiscard]] System system_from_json_strict(std::string_view json);

}  // namespace gtopt::test_json
