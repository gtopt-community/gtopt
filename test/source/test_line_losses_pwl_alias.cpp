// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// `line_losses_lower_bound` → `line_losses_pwl` rename: the old key stays
// accepted at both levels (`model_options` and per-line `Line`) as a
// deprecated `gtopt-legacy` alias of the naming-dialect canonicaliser
// (share/gtopt/naming_dialects.json, `"deprecated": true`), in planning
// JSON and under `--set`.  It logs a one-time deprecation warning;
// setting both spellings on one object is a validation error.
//
// The warning test comes first in this file: the canonicaliser warns once
// per process and alias, and no other test uses the old key.
#include <stdexcept>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json_canonicalize.hpp>
#include <gtopt/line_enums.hpp>
#include <gtopt/names_registry.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>

#include "log_capture.hpp"

using namespace gtopt;

namespace
{

constexpr std::string_view kOldKeysJson = R"json({
  "options": {"model_options": {"line_losses_lower_bound": "secant"}},
  "system": {
    "line_array": [
      {"uid": 1, "name": "l_old", "bus_a": 1, "bus_b": 2,
       "line_losses_lower_bound": "tangent"},
      {"uid": 2, "name": "l_new", "bus_a": 1, "bus_b": 2,
       "line_losses_pwl": "secant"},
      {"uid": 3, "name": "l_unset", "bus_a": 1, "bus_b": 2}
    ]
  }
})json";

}  // namespace

TEST_CASE(  // NOLINT
    "line_losses_pwl alias — old key warns once and maps to the new one")
{
  const gtopt::test::LogCapture logs;
  const auto planning = parse_planning_json(kOldKeysJson);
  CHECK(logs.contains("deprecated JSON key 'line_losses_lower_bound'"));
  CHECK(logs.contains("use 'line_losses_pwl' instead"));

  // Once per process: a second parse stays silent.
  const gtopt::test::LogCapture again;
  (void)parse_planning_json(kOldKeysJson);
  CHECK_FALSE(again.contains("line_losses_lower_bound"));
}

TEST_CASE("line_losses_pwl alias — registry entries")  // NOLINT
{
  const auto& r = NamesRegistry::instance();
  CHECK(r.is_deprecated("line_losses_lower_bound"));
  CHECK_FALSE(r.is_deprecated("line_losses_pwl"));
  CHECK(r.canonical_for("line_losses_lower_bound").value_or("")
        == "line_losses_pwl");
}

TEST_CASE("line_losses_pwl alias — both levels parse")  // NOLINT
{
  const auto planning = parse_planning_json(kOldKeysJson);

  CHECK(planning.options.model_options.line_losses_pwl.value_or("")
        == "secant");
  const PlanningOptionsLP opts(planning.options);
  CHECK(opts.line_losses_pwl() == LineLossPwl::secant);

  const auto& lines = planning.system.line_array;
  REQUIRE(lines.size() == 3);
  CHECK(lines[0].line_losses_pwl.value_or("") == "tangent");
  CHECK(lines[0].line_losses_pwl_enum() == LineLossPwl::tangent);
  CHECK(lines[1].line_losses_pwl_enum() == LineLossPwl::secant);
  CHECK_FALSE(lines[2].line_losses_pwl.has_value());
  CHECK_FALSE(lines[2].line_losses_pwl_enum().has_value());
}

TEST_CASE("line_losses_pwl alias — new key alone, default")  // NOLINT
{
  const auto planning = parse_planning_json(R"json({
    "options": {"model_options": {"line_losses_pwl": "secant"}}
  })json");
  CHECK(PlanningOptionsLP(planning.options).line_losses_pwl()
        == LineLossPwl::secant);
  CHECK(PlanningOptionsLP {}.line_losses_pwl() == LineLossPwl::tangent);
}

TEST_CASE("line_losses_pwl alias — both spellings conflict")  // NOLINT
{
  SUBCASE("model_options, differing values")
  {
    CHECK_THROWS_AS((void)parse_planning_json(R"json({
      "options": {"model_options": {
        "line_losses_pwl": "tangent",
        "line_losses_lower_bound": "secant"}}
    })json"),
                    std::invalid_argument);
  }

  SUBCASE("per line, differing values")
  {
    CHECK_THROWS_AS((void)parse_planning_json(R"json({
      "system": {"line_array": [
        {"uid": 1, "name": "l1", "bus_a": 1, "bus_b": 2,
         "line_losses_lower_bound": "secant",
         "line_losses_pwl": "tangent"}]}
    })json"),
                    std::invalid_argument);
  }

  SUBCASE("the error names both keys")
  {
    try {
      (void)canonicalize_json_keys(R"({"line_losses_pwl": "tangent", )"
                                   R"("line_losses_lower_bound": "secant"})",
                                   NamesRegistry::instance());
      FAIL("expected std::invalid_argument");
    } catch (const std::invalid_argument& ex) {
      const std::string_view what = ex.what();
      CHECK(what.contains("line_losses_lower_bound"));
      CHECK(what.contains("line_losses_pwl"));
    }
  }

  SUBCASE("old key on the model, new key on a line: no conflict")
  {
    const auto planning = parse_planning_json(R"json({
      "options": {"model_options": {"line_losses_lower_bound": "secant"}},
      "system": {"line_array": [
        {"uid": 1, "name": "l1", "bus_a": 1, "bus_b": 2,
         "line_losses_pwl": "tangent"}]}
    })json");
    CHECK(planning.options.model_options.line_losses_pwl.value_or("")
          == "secant");
    REQUIRE(planning.system.line_array.size() == 1);
    CHECK(planning.system.line_array[0].line_losses_pwl_enum()
          == LineLossPwl::tangent);
  }
}

TEST_CASE("line_losses_pwl alias — --set old and new keys")  // NOLINT
{
  Planning planning;
  REQUIRE(apply_set_options(planning,
                            {"model_options.line_losses_lower_bound=secant"}));
  CHECK(planning.options.model_options.line_losses_pwl.value_or("")
        == "secant");

  Planning planning2;
  REQUIRE(
      apply_set_options(planning2, {"model_options.line_losses_pwl=secant"}));
  CHECK(PlanningOptionsLP(planning2.options).line_losses_pwl()
        == LineLossPwl::secant);

  // The later --set wins, whichever spelling it uses.
  Planning planning3;
  REQUIRE(apply_set_options(planning3,
                            {
                                "model_options.line_losses_pwl=secant",
                                "model_options.line_losses_lower_bound=tangent",
                            }));
  CHECK(planning3.options.model_options.line_losses_pwl.value_or("")
        == "tangent");
}

TEST_CASE("line_losses_pwl — write-back uses the new key")  // NOLINT
{
  const auto planning = parse_planning_json(kOldKeysJson);
  const auto js = planning_options_to_json(planning.options);
  CHECK(js.contains("\"line_losses_pwl\""));
  CHECK_FALSE(js.contains("line_losses_lower_bound"));
}
