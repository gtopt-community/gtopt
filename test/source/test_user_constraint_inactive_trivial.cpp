// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_user_constraint_inactive_trivial.cpp
 * @brief     Statically inactive user constraints are never parsed/validated
 * @date      2026-12-09
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Regression: the PAMPL loader skips the validation of `inactive`
 * constraints, but `UserConstraintLP` parsed every expression with
 * `pampl_limits`, so `reject_trivial_constraints` (default on) failed an
 * inactive stub such as `inactive constraint stub_zero: 0 <= 0;` (exit 2;
 * plexos2gtopt emits such stubs, e.g. Gas_MaxOpDay0_Colbun_GNL_B).
 */

#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/pampl_parser.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace uc_inactive_trivial_test
{
namespace
{

/// One 1 h block, load 80 MW; g1 10 $/MWh, g2 100 $/MWh.  The extra user
/// constraints are appended by the caller.
constexpr std::string_view base_json = R"({
    "options": {"annual_discount_rate": 0.0, "output_format": "csv",
                "model_options": {"use_single_bus": true,
                                  "demand_fail_cost": 10000,
                                  "scale_objective": 1}},
    "simulation": {
      "block_array": [{"uid": 1, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
      "scenario_array": [{"uid": 1, "probability_factor": 1}]},
    "system": {
      "name": "uc_inactive_trivial",
      "bus_array": [{"uid": 1, "name": "b1"}],
      "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": 80}],
      "generator_array": [
        {"uid": 1, "name": "g1", "bus": "b1", "gcost": 10, "capacity": 100},
        {"uid": 2, "name": "g2", "bus": "b1", "gcost": 100,
         "capacity": 100}]}
  })";

[[nodiscard]] Planning make_trivial_planning(std::vector<UserConstraint> ucs,
                                             OptBool reject_trivial = {})
{
  Planning planning;
  planning.merge(parse_planning_json(base_json));
  planning.system.user_constraint_array = std::move(ucs);
  planning.options.sanity_options.pampl_limits.reject_trivial_constraints =
      reject_trivial;
  return planning;
}

/// PAMPL source → constraints, with the loader's default limits (the
/// loader validates active constraints only).
[[nodiscard]] std::vector<UserConstraint> pampl(std::string_view src,
                                                const PamplLimits& limits = {})
{
  return PamplParser::parse(src, Uid {1}, limits).constraints;
}

struct Solved
{
  double obj {};
  Index nrows {};
};

[[nodiscard]] Solved solve(Planning planning)
{
  PlanningLP plp(std::move(planning));
  auto res = plp.resolve();
  REQUIRE(res.has_value());
  REQUIRE(*res == 1);
  const auto& li = plp.systems().front().front().linear_interface();
  return {
      .obj = li.get_obj_value(),
      .nrows = li.get_numrows(),
  };
}

/// Unconstrained: 80 MWh of g1 at 10 $/MWh.
constexpr double free_obj = 800.0;
/// `g1.generation <= 50`: 50 × 10 + 30 × 100.
constexpr double capped_obj = 3500.0;

}  // namespace
}  // namespace uc_inactive_trivial_test

TEST_CASE("UserConstraint inactive constant stub builds, no row")  // NOLINT
{
  using namespace uc_inactive_trivial_test;
  const auto baseline = solve(make_trivial_planning({}));
  CHECK(baseline.obj == doctest::Approx(free_obj));

  SUBCASE("PAMPL inactive stub (the plexos2gtopt shape)")
  {
    const auto ucs = pampl("inactive constraint stub_zero: 0 <= 0;");
    REQUIRE(ucs.size() == 1);
    CHECK_FALSE(ucs.front().active.value_or(true));
    const auto r = solve(make_trivial_planning(ucs));
    CHECK(r.obj == doctest::Approx(free_obj));
    CHECK(r.nrows == baseline.nrows);
  }

  SUBCASE("JSON active=false stub, always-false relation")
  {
    const auto r = solve(make_trivial_planning({
        UserConstraint {
            .uid = Uid {1},
            .name = "stub_false",
            .active = false,
            .expression = "5 <= 3",
        },
    }));
    CHECK(r.obj == doctest::Approx(free_obj));
    CHECK(r.nrows == baseline.nrows);
  }

  SUBCASE("inactive expression is not validated at all (loader semantics)")
  {
    const auto r = solve(make_trivial_planning({
        UserConstraint {
            .uid = Uid {1},
            .name = "stub_bad",
            .active = false,
            .expression = "generator('g1').generation <=",
        },
    }));
    CHECK(r.obj == doctest::Approx(free_obj));
    CHECK(r.nrows == baseline.nrows);
  }

  SUBCASE("inactive stub next to an active constraint")
  {
    const auto ucs = pampl(
        "inactive constraint stub_zero: 0 <= 0;\n"
        "constraint cap_g1: generator('g1').generation <= 50;\n");
    REQUIRE(ucs.size() == 2);
    const auto r = solve(make_trivial_planning(ucs));
    CHECK(r.obj == doctest::Approx(capped_obj));
    CHECK(r.nrows == baseline.nrows + 1);
  }
}

TEST_CASE("UserConstraint active constant relation still rejected")  // NOLINT
{
  using namespace uc_inactive_trivial_test;

  SUBCASE("PAMPL loader rejects it at load")
  {
    CHECK_THROWS_AS((void)pampl("constraint stub_zero: 0 <= 0;"),
                    std::invalid_argument);
  }

  SUBCASE("LP build rejects it (JSON path, active unset)")
  {
    auto planning = make_trivial_planning({
        UserConstraint {
            .uid = Uid {1},
            .name = "stub_zero",
            .expression = "0 <= 0",
        },
    });
    CHECK_THROWS_AS(PlanningLP(std::move(planning)),  // NOLINT
                    std::runtime_error);
  }

  SUBCASE("LP build rejects it (JSON path, active=true)")
  {
    auto planning = make_trivial_planning({
        UserConstraint {
            .uid = Uid {1},
            .name = "stub_zero",
            .active = true,
            .expression = "0 <= 0",
        },
    });
    CHECK_THROWS_AS(PlanningLP(std::move(planning)),  // NOLINT
                    std::runtime_error);
  }
}

TEST_CASE("UserConstraint inactive non-trivial behaves as before")  // NOLINT
{
  using namespace uc_inactive_trivial_test;
  const auto baseline = solve(make_trivial_planning({}));

  SUBCASE("PAMPL inactive")
  {
    const auto r = solve(make_trivial_planning(
        pampl("inactive constraint cap_g1: generator('g1').generation "
              "<= 50;")));
    CHECK(r.obj == doctest::Approx(free_obj));
    CHECK(r.nrows == baseline.nrows);
  }

  SUBCASE("JSON active=false")
  {
    const auto r = solve(make_trivial_planning({
        UserConstraint {
            .uid = Uid {1},
            .name = "cap_g1",
            .active = false,
            .expression = "generator('g1').generation <= 50",
        },
    }));
    CHECK(r.obj == doctest::Approx(free_obj));
    CHECK(r.nrows == baseline.nrows);
  }

  SUBCASE("same constraint active binds")
  {
    const auto r = solve(make_trivial_planning({
        UserConstraint {
            .uid = Uid {1},
            .name = "cap_g1",
            .active = true,
            .expression = "generator('g1').generation <= 50",
        },
    }));
    CHECK(r.obj == doctest::Approx(capped_obj));
    CHECK(r.nrows == baseline.nrows + 1);
  }
}

TEST_CASE(
    "UserConstraint reject_trivial_constraints=false path unchanged")  // NOLINT
{
  using namespace uc_inactive_trivial_test;
  const PamplLimits lax {
      .reject_trivial_constraints = false,
  };

  SUBCASE("active constant relation accepted, objective unchanged")
  {
    const auto ucs = pampl("constraint stub_zero: 0 <= 0;", lax);
    REQUIRE(ucs.size() == 1);
    const auto r = solve(make_trivial_planning(ucs, false));
    CHECK(r.obj == doctest::Approx(free_obj));
  }

  SUBCASE("inactive constant relation accepted, no row")
  {
    const auto baseline = solve(make_trivial_planning({}, false));
    const auto r = solve(make_trivial_planning(
        pampl("inactive constraint stub_zero: 0 <= 0;", lax), false));
    CHECK(r.obj == doctest::Approx(free_obj));
    CHECK(r.nrows == baseline.nrows);
  }

  SUBCASE("active non-trivial constraint still binds")
  {
    const auto r = solve(make_trivial_planning(
        pampl("constraint cap_g1: generator('g1').generation <= 50;", lax),
        false));
    CHECK(r.obj == doctest::Approx(capped_obj));
  }
}
