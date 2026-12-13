// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      json_parse_helpers.cpp
 * @brief     The one instantiation of the test Planning / System parsers
 * @date      2026-12-04
 */

#include <string_view>

#include "json_parse_helpers.hpp"

#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/json/json_system.hpp>

namespace gtopt::test_json
{

Planning planning_from_json(std::string_view json)
{
  return daw::json::from_json<Planning>(json);
}

Planning planning_from_json_strict(std::string_view json)
{
  return daw::json::from_json<Planning>(json, StrictParsePolicy);
}

System system_from_json(std::string_view json)
{
  return daw::json::from_json<System>(json);
}

System system_from_json_strict(std::string_view json)
{
  return daw::json::from_json<System>(json, StrictParsePolicy);
}

}  // namespace gtopt::test_json
