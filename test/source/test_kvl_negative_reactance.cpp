// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// test_kvl_negative_reactance.cpp — big-M of the KVL disjunction on
// networks with a series-compensated line (reactance < 0).
//
// The path bound of an open line is Σ |x_l|·F_l over the closed path: a
// line with x < 0 turns the angle by up to |x|·F like any other.  A signed
// edge length made M too small (the breaker could not open) and gave the
// shortest-path search a negative cycle (the run did not return).

#include <cmath>
#include <format>
#include <optional>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/solver_registry.hpp>

using namespace gtopt;

namespace kvl_neg_x_test
{
namespace
{

[[nodiscard]] std::string neg_x_line(
    int uid, int bus_a, int bus_b, double x, std::string_view extra = {})
{
  return std::format(
      R"({{ "uid": {0}, "name": "l{0}", "bus_a": {1}, "bus_b": {2},
           "reactance": {3}, "tmax_ab": 200, "tmax_ba": 200{4} }})",
      uid,
      bus_a,
      bus_b,
      x,
      extra);
}

[[nodiscard]] std::string neg_x_json(std::string_view buses,
                                     std::string_view generators,
                                     std::string_view demands,
                                     std::string_view lines,
                                     std::string_view extra_arrays = {})
{
  return std::format(
      R"({{
    "options": {{
      "annual_discount_rate": 0.0,
      "model_options": {{
        "use_single_bus": false, "use_kirchhoff": true,
        "line_losses_mode": "none", "scale_objective": 1,
        "demand_fail_cost": 1000
      }}
    }},
    "simulation": {{
      "block_array": [{{ "uid": 1, "duration": 1 }}],
      "stage_array": [{{ "uid": 1, "first_block": 0, "count_block": 1,
                         "chronological": true }}],
      "scenario_array": [{{ "uid": 1, "probability_factor": 1 }}]
    }},
    "system": {{
      "name": "neg_x",
      "bus_array": [{}],
      "generator_array": [{}],
      "demand_array": [{}],
      "line_array": [{}]{}
    }}
  }})",
      buses,
      generators,
      demands,
      lines,
      extra_arrays);
}

constexpr std::string_view k_breaker_l4 = R"(,
      "line_commitment_array": [
        { "uid": 1, "name": "brk", "line": 4, "relax": false }])";

/// b1 -(+)- b2 -(−)- b3 in parallel with the switchable l4 = b1-b3.
[[nodiscard]] std::string three_bus_json()
{
  return neg_x_json(
      R"({"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"},
         {"uid": 3, "name": "b3"})",
      R"({"uid": 1, "name": "g1", "bus": 1, "gcost": 20, "capacity": 300},
         {"uid": 2, "name": "g2", "bus": 2, "gcost": 200, "capacity": 400},
         {"uid": 3, "name": "g3", "bus": 3, "gcost": 20, "capacity": 300})",
      R"({"uid": 1, "name": "d2", "bus": 2, "lmax": 380.0})",
      neg_x_line(1, 1, 2, 0.0005) + "," + neg_x_line(2, 2, 3, -0.0002) + ","
          + neg_x_line(4, 1, 3, 0.0004),
      k_breaker_l4);
}

/// b1 -(+)- b2 -(−)- b3 -(+)- b4 in parallel with l4 = b1-b4, which is
/// switchable (@p candidate false) or an unbuilt candidate.
[[nodiscard]] std::string four_bus_json(bool candidate)
{
  const std::string_view l4_extra = candidate
      ? R"(, "capacity": 0, "expcap": 200, "expmod": 1, "capmax": 200,
             "annual_capcost": 1000000)"
      : "";
  return neg_x_json(
      R"({"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"},
         {"uid": 3, "name": "b3"}, {"uid": 4, "name": "b4"})",
      R"({"uid": 1, "name": "g1", "bus": 1, "gcost": 20, "capacity": 300})",
      R"({"uid": 1, "name": "d4", "bus": 4, "lmax": 100.0})",
      neg_x_line(1, 1, 2, 0.0005) + "," + neg_x_line(2, 2, 3, -0.0002) + ","
          + neg_x_line(3, 3, 4, 0.0005) + ","
          + neg_x_line(4, 1, 4, 0.0004, l4_extra),
      candidate ? std::string_view {} : k_breaker_l4);
}

struct NegXRun
{
  double obj {};
  double status {-1.0};
  double big_m {};  ///< |coefficient| of the open/build column in l4's KVL
};

[[nodiscard]] NegXRun neg_x_solve(const std::string& json,
                                  std::string_view big_m_mode,
                                  std::string_view u_col_prefix)
{
  Planning planning;
  planning.merge(parse_planning_json(json));
  auto& mo = planning.options.model_options;
  mo.kirchhoff_mode = OptName {"node_angle"};
  mo.kvl_big_m_mode = OptName {std::string {big_m_mode}};
  mo.candidate_line_kvl_disjunctive = true;

  LpMatrixOptions flat_opts;
  flat_opts.col_with_names = true;
  flat_opts.col_with_name_map = true;
  flat_opts.row_with_names = true;
  flat_opts.row_with_name_map = true;
  PlanningLP planning_lp(std::move(planning), flat_opts);
  REQUIRE(planning_lp.resolve().has_value());
  const auto& li = planning_lp.systems().front().front().linear_interface();
  REQUIRE(li.is_optimal());

  NegXRun run {.obj = li.get_obj_value()};
  std::optional<ColIndex> ucol;
  for (const auto& [name, idx] : li.col_name_map()) {
    if (name.contains(u_col_prefix)) {
      ucol = idx;
      run.status = li.get_col_sol()[idx];
    }
  }
  REQUIRE(ucol.has_value());
  for (const auto& [name, idx] : li.row_name_map()) {
    if (name.starts_with("line_theta_4_")) {
      run.big_m = std::abs(li.get_coeff(idx, ucol.value_or(ColIndex {})));
    }
  }
  return run;
}

[[nodiscard]] bool neg_x_mip_available()
{
  auto& reg = SolverRegistry::instance();
  if (!reg.has_mip_solver()) {
    return false;
  }
  for (const auto& name : reg.available_solvers()) {
    if (reg.supports_mip(name)) {
      return true;
    }
  }
  return false;
}

}  // namespace
}  // namespace kvl_neg_x_test

TEST_CASE("KVL big-M with x < 0: a breaker that must open can open")  // NOLINT
{
  if (!kvl_neg_x_test::neg_x_mip_available()) {
    MESSAGE("skipped: no MIP-capable solver plugin");
    return;
  }
  // Load 380 MW at b2, fed by l1 (from b1) and l2 (from b3), 200 MW each.
  // Breaker open: both cheap units deliver, 380·20 = 7600 USD, and
  //   θ1 − θ3 = 0.0005·f12 + 0.0002·f32 ≥ 0.0005·180 + 0.0002·200 = 0.13.
  // Breaker closed: 0.0005·f12 + 0.0002·f32 = 0.0004·f13 ≤ 0.08, so at
  // f32 = 200, f12 = 80 and g2 covers 100 MW: 280·20 + 100·200 = 25600.
  // Path bound: 0.0005·200 + |−0.0002|·200 = 0.14 rad.  The signed length
  // gave 0.06 < 0.13: the open breaker was cut off (25600 "optimal").
  for (const std::string_view mode : {"shortest_path", "global_theta"}) {
    CAPTURE(mode);
    const auto r = kvl_neg_x_test::neg_x_solve(
        kvl_neg_x_test::three_bus_json(), mode, "status_1_");
    CHECK(r.obj == doctest::Approx(7600.0));
    CHECK(r.status == doctest::Approx(0.0));
    if (mode == "shortest_path") {
      CHECK(r.big_m == doctest::Approx(0.14));
    }
  }
}

TEST_CASE("KVL big-M with x < 0: the path search ends (breaker)")  // NOLINT
{
  if (!kvl_neg_x_test::neg_x_mip_available()) {
    MESSAGE("skipped: no MIP-capable solver plugin");
    return;
  }
  // 100 MW at 20 USD/MWh, no limit binds: 2000 USD open or closed.
  // Path bound: (0.0005 + 0.0002 + 0.0005)·200 = 0.24 rad.
  for (const std::string_view mode : {"shortest_path", "global_theta"}) {
    CAPTURE(mode);
    const auto r = kvl_neg_x_test::neg_x_solve(
        kvl_neg_x_test::four_bus_json(/*candidate=*/false), mode, "status_1_");
    CHECK(r.obj == doctest::Approx(2000.0));
    if (mode == "shortest_path") {
      CHECK(r.big_m == doctest::Approx(0.24));
    }
  }
}

TEST_CASE("KVL big-M with x < 0: the path search ends (candidate)")  // NOLINT
{
  // The path bound of a candidate is computed in every big-M mode.  The
  // line is not worth its cost: 100·20 = 2000 USD, nothing built.  The
  // coefficient of capainst is M/C_max = 0.24/200.
  for (const std::string_view mode : {"shortest_path", "global_theta"}) {
    CAPTURE(mode);
    const auto r = kvl_neg_x_test::neg_x_solve(
        kvl_neg_x_test::four_bus_json(/*candidate=*/true),
        mode,
        "line_capainst_4_");
    CHECK(r.obj == doctest::Approx(2000.0));
    CHECK(r.status == doctest::Approx(0.0));
    if (mode == "shortest_path") {
      CHECK(r.big_m == doctest::Approx(0.24 / 200.0));
    }
  }
}

TEST_CASE("auto theta_max and scale_theta count |x| of a line")  // NOLINT
{
  // l1: x = 0.1, l2: x = −0.2, 200 MW each, in series.  The angle spread
  // reaches 0.1·200 + 0.2·200 = 60 rad (20 when l2 was skipped) and the
  // median |x| is 0.15.
  Planning planning;
  planning.merge(parse_planning_json(kvl_neg_x_test::neg_x_json(
      R"({"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"},
         {"uid": 3, "name": "b3"})",
      R"({"uid": 1, "name": "g1", "bus": 1, "gcost": 20, "capacity": 300})",
      R"({"uid": 1, "name": "d3", "bus": 3, "lmax": 200.0})",
      kvl_neg_x_test::neg_x_line(1, 1, 2, 0.1) + ","
          + kvl_neg_x_test::neg_x_line(2, 2, 3, -0.2))));
  const PlanningLP planning_lp(std::move(planning));
  CHECK(planning_lp.options().theta_max() == doctest::Approx(60.0));
  CHECK(planning_lp.options().scale_theta()
        == doctest::Approx(1.0 / (3.0 * 0.15)));
}
