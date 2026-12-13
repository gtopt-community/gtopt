// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_active_audit_electric.cpp
 * @brief     Active-schedule audit: electrical elements
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * For every element: inactive in a stage => no column / row of its own
 * there and a correct solve; a required part inactive => the element (or
 * the dependent part) drops out.  Stages are one block of 1 h.
 */

#include <cmath>
#include <format>
#include <string>
#include <string_view>

#include <doctest/doctest.h>

#include "active_audit_helpers.hpp"

using namespace gtopt;
using gtopt::test::audit_options;
using gtopt::test::audit_run;

namespace
{

/// Two buses joined by l12 (100 MW); g1 (10 $/MWh) on b1, g2 (5 $/MWh)
/// on b2, d1 = 50 MW on b1.  @p g1x / @p g2x / @p b2x / @p l12x / @p d1x
/// are spliced into the matching objects, @p extra into the body.
struct TwoBus
{
  std::string_view g1x {};
  std::string_view g2x {};
  std::string_view b2x {};
  std::string_view l12x {};
  std::string_view d1x {};
  std::string_view extra {};
};

[[nodiscard]] std::string two_bus_json(const TwoBus& t)
{
  return std::format(R"({{
  "name": "electric_active",
  "bus_array": [ {{ "uid": 1, "name": "b1" }},
                 {{ "uid": 2, "name": "b2" {} }} ],
  "line_array": [ {{ "uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2,
    "reactance": 0.1, "tmax_ab": 100, "tmax_ba": 100 {} }} ],
  "demand_array": [ {{ "uid": 1, "name": "d1", "bus": 1, "lmax": 50 {} }} ],
  "generator_array": [
    {{ "uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 100 {} }},
    {{ "uid": 2, "name": "g2", "bus": 2, "gcost": 5, "capacity": 100 {} }} ]
  {}
}})",
                     t.b2x,
                     t.l12x,
                     t.d1x,
                     t.g1x,
                     t.g2x,
                     t.extra);
}

[[nodiscard]] auto multi_bus()
{
  return audit_options(/*lp_reduction=*/false, /*single_bus=*/false);
}

}  // namespace

TEST_CASE("Active audit: generator inactive in a stage")  // NOLINT
{
  auto run =
      audit_run(two_bus_json({.g2x = R"(, "active": [1, 0])"}), 2, multi_bus());
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  // Stage 1: g2 (5) serves 50; stage 2: g1 (10).
  CHECK(obj == doctest::Approx(250.0 + 500.0));
  CHECK(run->census("Generator", 1, Uid {2}).cols > 0);
  CHECK(run->census("Generator", 2, Uid {2}).total() == 0);
}

TEST_CASE("Active audit: bus inactive strands its elements")  // NOLINT
{
  // b2 is out of service in stage 2: no bus rows, and g2 (active) and
  // the line ending on b2 build nothing there.
  auto run =
      audit_run(two_bus_json({.b2x = R"(, "active": [1, 0])"}), 2, multi_bus());
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  CHECK(obj == doctest::Approx(250.0 + 500.0));
  CHECK(run->census("Bus", 2, Uid {2}).total() == 0);
  CHECK(run->census("Generator", 2, Uid {2}).total() == 0);
  CHECK(run->census("Line", 1).total() > 0);
  CHECK(run->census("Line", 2).total() == 0);
}

TEST_CASE("Active audit: demand on an inactive bus")  // NOLINT
{
  // d2 (30 MW) sits on b2, out of service in stage 2: it is not served
  // and not penalised there (no fail column either).
  constexpr std::string_view json = R"({
  "name": "demand_bus_inactive",
  "bus_array": [ { "uid": 1, "name": "b1" },
                 { "uid": 2, "name": "b2", "active": [1, 0] } ],
  "line_array": [ { "uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2,
    "reactance": 0.1, "tmax_ab": 100, "tmax_ba": 100 } ],
  "demand_array": [ { "uid": 1, "name": "d1", "bus": 1, "lmax": 50 },
                    { "uid": 2, "name": "d2", "bus": 2, "lmax": 30 } ],
  "generator_array": [
    { "uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 200 } ]
})";
  auto run = audit_run(json, 2, multi_bus());
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  CHECK(obj == doctest::Approx(800.0 + 500.0));
  CHECK(run->census("Demand", 1, Uid {2}).cols > 0);
  CHECK(run->census("Demand", 2, Uid {2}).total() == 0);
}

TEST_CASE("Active audit: line inactive in a stage")  // NOLINT
{
  auto run = audit_run(
      two_bus_json({.l12x = R"(, "active": [1, 0])"}), 2, multi_bus());
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  // Stage 2: b2's cheap g2 is cut off; g1 serves d1.
  CHECK(obj == doctest::Approx(250.0 + 500.0));
  CHECK(run->census("Line", 1).total() > 0);
  CHECK(run->census("Line", 2).total() == 0);
}

TEST_CASE("Active audit: line with losses inactive in a stage")  // NOLINT
{
  auto run =
      audit_run(two_bus_json({
                    .l12x = R"(, "resistance": 0.01, "voltage": 220,
                      "active": [1, 0])",
                }),
                2,
                audit_options(/*lp_reduction=*/false, /*single_bus=*/false));
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  CHECK(run->census("Line", 2).total() == 0);
}

TEST_CASE("Active audit: commitment on an inactive generator")  // NOLINT
{
  // g1's commitment (pmin 20, noload 100) is active in both stages; g1
  // itself is out of service in stage 2, so the commitment builds no
  // u / v / w there.
  auto run = audit_run(
      two_bus_json({
          .g1x = R"(, "active": [1, 0])",
          .extra = R"(, "commitment_array": [ { "uid": 1, "name": "g1_uc",
              "generator": 1, "pmin": 20, "noload_cost": 100,
              "initial_status": 1 } ])",
      }),
      2,
      audit_options(/*lp_reduction=*/false, /*single_bus=*/true));
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  CHECK(run->census("Commitment", 1).cols > 0);
  CHECK(run->census("Commitment", 2).total() == 0);
}

TEST_CASE("Active audit: commitment inactive in a stage")  // NOLINT
{
  auto run = audit_run(
      two_bus_json({
          .extra = R"(, "commitment_array": [ { "uid": 1, "name": "g1_uc",
              "generator": 1, "pmin": 20, "noload_cost": 100,
              "initial_status": 1, "active": [1, 0] } ])",
      }),
      2,
      audit_options(/*lp_reduction=*/false, /*single_bus=*/true));
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  CHECK(run->census("Commitment", 2).total() == 0);
}

TEST_CASE("Active audit: generator profile on an inactive generator")  // NOLINT
{
  auto run =
      audit_run(two_bus_json({
                    .g2x = R"(, "active": [1, 0])",
                    .extra = R"(, "generator_profile_array": [ { "uid": 1,
              "name": "g2_prof", "generator": 2, "profile": 0.5 } ])",
                }),
                2,
                audit_options(/*lp_reduction=*/false, /*single_bus=*/true));
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  // Stage 1: g2 ≤ 50 → 50 × 5; stage 2: g1.
  CHECK(obj == doctest::Approx(250.0 + 500.0));
  CHECK(run->census("GeneratorProfile", 1).total() > 0);
  CHECK(run->census("GeneratorProfile", 2).total() == 0);
}

TEST_CASE("Active audit: demand profile inactive in a stage")  // NOLINT
{
  auto run =
      audit_run(two_bus_json({
                    .d1x = R"(, "capacity": 50)",
                    .extra = R"(, "demand_profile_array": [ { "uid": 1,
              "name": "d1_prof", "demand": 1, "profile": 0.5,
              "active": [1, 0] } ])",
                }),
                2,
                audit_options(/*lp_reduction=*/false, /*single_bus=*/true));
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  CHECK(run->census("DemandProfile", 2).total() == 0);
}

TEST_CASE("Active audit: plant with an inactive generator")  // NOLINT
{
  // Plant cap 60 MW over {g1, g2}; g2 is out of service in stage 2, so
  // only g1 enters the plant row there (no dangling term).
  auto run =
      audit_run(two_bus_json({
                    .g2x = R"(, "active": [1, 0])",
                    .extra = R"(, "plant_array": [ { "uid": 1, "name": "P",
              "generator_names": ["g1", "g2"], "pmax": 60 } ])",
                }),
                2,
                audit_options(/*lp_reduction=*/false, /*single_bus=*/true));
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  CHECK(obj == doctest::Approx(250.0 + 500.0));

  SUBCASE("plant inactive in a stage")
  {
    auto run_p =
        audit_run(two_bus_json({
                      .extra = R"(, "plant_array": [ { "uid": 1, "name": "P",
              "generator_names": ["g1", "g2"], "pmax": 60,
              "active": [1, 0] } ])",
                  }),
                  2,
                  audit_options(/*lp_reduction=*/false, /*single_bus=*/true));
    REQUIRE_FALSE(std::isnan(run_p->solve()));
    CHECK(run_p->census("Plant", 1).rows > 0);
    CHECK(run_p->census("Plant", 2).total() == 0);
  }
}

TEST_CASE("Active audit: battery inactive in a stage")  // NOLINT
{
  auto run =
      audit_run(two_bus_json({
                    .extra = R"(, "battery_array": [ { "uid": 1, "name": "bat",
              "bus": 1, "emin": 0, "emax": 100, "eini": 0,
              "capacity": 100, "pmax_charge": 50, "pmax_discharge": 50,
              "use_state_variable": false, "daily_cycle": false,
              "active": [1, 0] } ])",
                }),
                2,
                audit_options(/*lp_reduction=*/false, /*single_bus=*/true));
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  CHECK(run->census("Battery", 1).total() > 0);
  CHECK(run->census("Battery", 2).total() == 0);
  CHECK(run->census("Converter", 2).total() == 0);
}

TEST_CASE(  // NOLINT
    "Active audit: inactive converter drops its charge demand's floor")
{
  // Hand-built battery + converter, out of service in stage 2, whose
  // charge demand (always active) has a 10 MW floor.  Before the fix the
  // floor still drew 10 MW from the bus into nothing in stage 2.
  constexpr std::string_view json = R"({
  "name": "converter_floor",
  "bus_array": [ { "uid": 1, "name": "b1" } ],
  "demand_array": [ { "uid": 1, "name": "d1", "bus": 1, "lmax": 50 },
    { "uid": 2, "name": "chg", "bus": 1, "lmax": 20, "lmin": 10,
      "fcost": 0 } ],
  "generator_array": [
    { "uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 200 },
    { "uid": 2, "name": "dis", "bus": 1, "gcost": 0, "capacity": 20 } ],
  "battery_array": [ { "uid": 1, "name": "bat", "emin": 0, "emax": 100,
    "eini": 0, "capacity": 100, "use_state_variable": false,
    "daily_cycle": false, "active": [1, 0] } ],
  "converter_array": [ { "uid": 1, "name": "conv", "battery": "bat",
    "generator": "dis", "demand": "chg", "active": [1, 0] } ]
})";
  auto run = audit_run(json, 2, audit_options());
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  // Stage 1: the 10 MW forced charge is discharged back in the same
  // block (efficiency 1), so g1 = 50; stage 2: no floor, g1 = 50.  Before
  // the fix stage 2 cost 600 (g1 = 60).
  CHECK(obj == doctest::Approx(500.0 + 500.0));
  CHECK(run->census("Converter", 2).total() == 0);
}

TEST_CASE("Active audit: capacitor on an inactive bus")  // NOLINT
{
  // LinDistFlow-free DC case: the capacitor has no reactive balance and
  // builds nothing; on an inactive bus it is dropped, never a throw.
  auto run =
      audit_run(two_bus_json({
                    .b2x = R"(, "active": [1, 0])",
                    .extra = R"(, "capacitor_array": [ { "uid": 1, "name": "c2",
              "bus": 2, "capacity": 10 } ])",
                }),
                2,
                multi_bus());
  REQUIRE_FALSE(std::isnan(run->solve()));
  CHECK(run->census("Capacitor", 2).total() == 0);
}
