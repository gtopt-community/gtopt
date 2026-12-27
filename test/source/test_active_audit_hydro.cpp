// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_active_audit_hydro.cpp
 * @brief     Active-schedule audit: hydro elements
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/validate_planning.hpp>

#include "active_audit_helpers.hpp"

using namespace gtopt;
using gtopt::test::audit_options;
using gtopt::test::audit_run;

namespace
{

/// d1 = 50 MW; hydro (5 $/MWh) and thermal (80 $/MWh) on b1; j_up →
/// (ww1) → j_down, both junctions drains, a 30 m³/s river into j_up.
/// @p extra is spliced into the system body.
[[nodiscard]] std::string hydro_audit_json(std::string_view extra)
{
  return std::format(R"({{
  "name": "hydro_active",
  "bus_array": [ {{ "uid": 1, "name": "b1" }} ],
  "demand_array": [ {{ "uid": 1, "name": "d1", "bus": 1, "lmax": 50 }} ],
  "generator_array": [
    {{ "uid": 1, "name": "hydro", "bus": 1, "gcost": 5, "capacity": 200 {} }},
    {{ "uid": 2, "name": "thermal", "bus": 1, "gcost": 80,
      "capacity": 200 }} ],
  "junction_array": [
    {{ "uid": 1, "name": "j_up", "drain": true }},
    {{ "uid": 2, "name": "j_down", "drain": true {} }} ],
  "waterway_array": [
    {{ "uid": 1, "name": "ww1", "junction_a": 1, "junction_b": 2,
      "fmin": 0, "fmax": 200 }} ],
  "flow_array": [
    {{ "uid": 1, "name": "river", "direction": 1, "junction": 1,
      "discharge": 30 }} ]
  {}
}})",
                     "",
                     "",
                     extra);
}

[[nodiscard]] bool hydro_has_error(const ValidationResult& r,
                                   std::string_view needle)
{
  return std::ranges::any_of(r.errors,
                             [&](const auto& e) { return e.contains(needle); });
}

}  // namespace

TEST_CASE(  // NOLINT
    "Active audit: reservoir active while its junction is inactive")
{
  Planning planning;
  planning.simulation = gtopt::test::audit_stages(3);
  planning.system.junction_array = {
      {.uid = Uid {1}, .name = "j1"},
  };
  planning.system.junction_array.front().active =
      std::vector<IntBool> {True, False, True};
  planning.system.reservoir_array = {
      {
          .uid = Uid {1},
          .name = "r1",
          .junction = Uid {1},
          .emin = 0.0,
          .emax = 100.0,
          .eini = 50.0,
      },
  };

  SUBCASE("junction gap under an always-active reservoir is an error")
  {
    // Before the fix the reservoir silently dropped out in stage 2 and
    // restarted in stage 3 with a free volume (free water).
    const auto r = validate_planning(planning);
    CHECK(hydro_has_error(r, "Reservoir uid=1 'r1': its junction uid=1"));
    CHECK(hydro_has_error(r, "stage uid=2"));
  }
  SUBCASE("reservoir retired together with its junction is valid")
  {
    planning.system.junction_array.front().active =
        std::vector<IntBool> {True, False, False};
    planning.system.reservoir_array.front().active =
        std::vector<IntBool> {True, False, False};
    const auto r = validate_planning(planning);
    CHECK_FALSE(hydro_has_error(r, "Reservoir uid=1 'r1': its junction"));
  }
}

TEST_CASE("Active audit: junction inactive drops its waterway")  // NOLINT
{
  // j_down is out of service in stage 2: it owns nothing there, and the
  // waterway that ends on it is not built either (no dangling flow).
  auto run = audit_run(std::format(R"({{
  "name": "hydro_jdown",
  "bus_array": [ {{ "uid": 1, "name": "b1" }} ],
  "demand_array": [ {{ "uid": 1, "name": "d1", "bus": 1, "lmax": 50 }} ],
  "generator_array": [
    {{ "uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 200 }} ],
  "junction_array": [
    {{ "uid": 1, "name": "j_up", "drain": true }},
    {{ "uid": 2, "name": "j_down", "drain": true, "active": [1, 0] }} ],
  "waterway_array": [
    {{ "uid": 1, "name": "ww1", "junction_a": 1, "junction_b": 2,
      "fmin": 0, "fmax": 200 }} ],
  "flow_array": [
    {{ "uid": 1, "name": "river", "direction": 1, "junction": 1,
      "discharge": 30 }},
    {{ "uid": 2, "name": "side", "direction": 1, "junction": 2,
      "discharge": 5 }} ]
}})"),
                       2,
                       audit_options());
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  CHECK(obj == doctest::Approx(2 * 50 * 10.0));
  CHECK(run->census("Junction", 1, Uid {2}).total() > 0);
  CHECK(run->census("Junction", 2, Uid {2}).total() == 0);
  CHECK(run->census("Waterway", 1).total() > 0);
  CHECK(run->census("Waterway", 2).total() == 0);
  // The side inflow on the out-of-service junction is not built either.
  CHECK(run->census("Flow", 2, Uid {2}).total() == 0);
  CHECK(run->census("Flow", 2, Uid {1}).total() > 0);
}

TEST_CASE("Active audit: turbine on an inactive generator")  // NOLINT
{
  // The hydro generator is out of service in stage 2: the turbine builds
  // no conversion row there and thermal serves d1.
  auto run = audit_run(std::format(R"({{
  "name": "hydro_turbine_gen",
  "bus_array": [ {{ "uid": 1, "name": "b1" }} ],
  "demand_array": [ {{ "uid": 1, "name": "d1", "bus": 1, "lmax": 50 }} ],
  "generator_array": [
    {{ "uid": 1, "name": "hydro", "bus": 1, "gcost": 5, "capacity": 200,
      "active": [1, 0] }},
    {{ "uid": 2, "name": "thermal", "bus": 1, "gcost": 80,
      "capacity": 200 }} ],
  "junction_array": [
    {{ "uid": 1, "name": "j_up", "drain": true }},
    {{ "uid": 2, "name": "j_down", "drain": true }} ],
  "waterway_array": [
    {{ "uid": 1, "name": "ww1", "junction_a": 1, "junction_b": 2,
      "fmin": 0, "fmax": 200 }} ],
  "flow_array": [
    {{ "uid": 1, "name": "river", "direction": 1, "junction": 1,
      "discharge": 30 }} ],
  "turbine_array": [
    {{ "uid": 1, "name": "tur1", "waterway": 1, "generator": 1,
      "production_factor": 1.0 }} ]
}})"),
                       2,
                       audit_options());
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  // Stage 1: 30 MW hydro + 20 MW thermal = 150 + 1600; stage 2: thermal.
  CHECK(obj == doctest::Approx(150.0 + 1600.0 + (50 * 80.0)));
  CHECK(run->census("Turbine", 1).rows > 0);
  CHECK(run->census("Turbine", 2).total() == 0);
  CHECK(run->census("Generator", 2, Uid {1}).total() == 0);
}

TEST_CASE("Active audit: turbine inactive in a stage")  // NOLINT
{
  auto run = audit_run(hydro_audit_json(R"(,
  "turbine_array": [
    { "uid": 1, "name": "tur1", "waterway": 1, "generator": 1,
      "production_factor": 1.0, "active": [1, 0] } ])"),
                       2,
                       audit_options());
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  // Stage 2: no turbine, the hydro generator is closed (no free power).
  CHECK(obj == doctest::Approx(150.0 + 1600.0 + (50 * 80.0)));
  CHECK(run->census("Turbine", 2).total() == 0);
}

TEST_CASE(  // NOLINT
    "Active audit: lp_reduction keeps the water of a flow-mode turbine")
{
  // Flow-mode turbine on a fixed-discharge river that also has a
  // junction: hydro ≤ 1 × 30 MW.  Before the fix `lp_reduction` folded
  // the river into the junction RHS, the turbine found no flow column
  // and closed the hydro generator (all-thermal: 2 × 4000).  Now the
  // turbine reads the constant and writes its row as a generation bound.
  const auto json = hydro_audit_json(R"(,
  "turbine_array": [
    { "uid": 1, "name": "tur1", "flow": 1, "generator": 1,
      "production_factor": 1.0 } ])");
  auto full = audit_run(json, 2, audit_options(/*lp_reduction=*/false));
  auto reduced_options = audit_options(/*lp_reduction=*/true);
  reduced_options.method = MethodType::monolithic;  // folds the inflows
  auto reduced = audit_run(json, 2, reduced_options);
  const double obj_full = full->solve();
  const double obj_reduced = reduced->solve();
  REQUIRE_FALSE(std::isnan(obj_full));
  REQUIRE_FALSE(std::isnan(obj_reduced));
  CHECK(obj_full == doctest::Approx(2 * (150.0 + 1600.0)));
  CHECK(obj_reduced == doctest::Approx(obj_full));
  CHECK(full->census("Flow", 1, Uid {1}).cols == 1);
  CHECK(reduced->census("Flow", 1, Uid {1}).total() == 0);
  CHECK(reduced->census("Turbine", 1).total() == 0);
}

TEST_CASE("Active audit: pump inactive in a stage")  // NOLINT
{
  // 50 m³/s at the lower junction jl; the only way up to ju (turbine t1,
  // 1 MW per m³/s) is waterway w lifted by pump p (1 MW per m³/s): no
  // net gain, so thermal serves 100 MW in both stages.  Out of service in
  // stage 2, the pump owns nothing and nothing is lifted for free.
  constexpr std::string_view json = R"({
  "name": "pump_active",
  "bus_array": [ { "uid": 1, "name": "b1" } ],
  "generator_array": [
    { "uid": 1, "name": "gh", "bus": "b1", "pmax": 200, "capacity": 200,
      "gcost": 0 },
    { "uid": 2, "name": "gt", "bus": "b1", "pmax": 500, "capacity": 500,
      "gcost": 100 } ],
  "demand_array": [
    { "uid": 1, "name": "d1", "bus": "b1", "lmax": 100 },
    { "uid": 2, "name": "pd", "bus": "b1", "lmax": 100, "fcost": 0 } ],
  "junction_array": [ { "uid": 1, "name": "jl", "drain": true },
                      { "uid": 2, "name": "ju" } ],
  "flow_array": [ { "uid": 1, "name": "f1", "junction": "jl",
    "direction": 1, "discharge": 50 } ],
  "waterway_array": [ { "uid": 1, "name": "w", "junction_a": "jl",
    "junction_b": "ju", "fmin": 0, "fmax": 100 } ],
  "turbine_array": [ { "uid": 1, "name": "t1", "generator": "gh",
    "junction_a": "ju" } ],
  "pump_array": [ { "uid": 1, "name": "p", "waterway": "w",
    "demand": "pd", "pump_factor": 1, "active": [1, 0] } ]
})";
  auto run = audit_run(json, 2, audit_options());
  const double obj = run->solve();
  REQUIRE_FALSE(std::isnan(obj));
  CHECK(obj == doctest::Approx(2 * 100.0 * 100.0));
  CHECK(run->census("Pump", 1).rows > 0);
  CHECK(run->census("Pump", 2).total() == 0);
}

TEST_CASE("Active audit: water rights inactive in a stage")  // NOLINT
{
  // A FlowRight drawing on j_up and a standalone VolumeRight, both out
  // of service in stage 2: they own nothing there and the LP solves.
  auto run = audit_run(hydro_audit_json(R"(,
  "flow_right_array": [ { "uid": 1, "name": "fr1", "junction_a": 1,
    "fmin": 0, "fmax": 20, "target": 10, "fcost": 3,
    "active": [1, 0] } ],
  "volume_right_array": [ { "uid": 1, "name": "vr1", "emin": 0,
    "emax": 100, "eini": 0, "demand": 5, "fail_cost": 1000, "fmax": 10,
    "use_state_variable": false, "daily_cycle": false,
    "active": [1, 0] } ])"),
                       2,
                       audit_options());
  REQUIRE_FALSE(std::isnan(run->solve()));
  CHECK(run->census("FlowRight", 1).total() > 0);
  CHECK(run->census("FlowRight", 2).total() == 0);
  CHECK(run->census("VolumeRight", 1).total() > 0);
  CHECK(run->census("VolumeRight", 2).total() == 0);
}

TEST_CASE("Active audit: waterway and flow inactive in a stage")  // NOLINT
{
  auto run = audit_run(std::format(R"({{
  "name": "hydro_ww_flow",
  "bus_array": [ {{ "uid": 1, "name": "b1" }} ],
  "demand_array": [ {{ "uid": 1, "name": "d1", "bus": 1, "lmax": 5 }} ],
  "generator_array": [
    {{ "uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 100 }} ],
  "junction_array": [
    {{ "uid": 1, "name": "j_up", "drain": true }},
    {{ "uid": 2, "name": "j_down", "drain": true }} ],
  "waterway_array": [
    {{ "uid": 1, "name": "ww1", "junction_a": 1, "junction_b": 2,
      "fmin": 0, "fmax": 200, "active": [1, 0] }} ],
  "flow_array": [
    {{ "uid": 1, "name": "river", "direction": 1, "junction": 1,
      "discharge": 30, "active": [0, 1] }} ]
}})"),
                       2,
                       audit_options());
  REQUIRE_FALSE(std::isnan(run->solve()));
  CHECK(run->census("Waterway", 1).total() > 0);
  CHECK(run->census("Waterway", 2).total() == 0);
  CHECK(run->census("Flow", 1).total() == 0);
  CHECK(run->census("Flow", 2).total() > 0);
}
