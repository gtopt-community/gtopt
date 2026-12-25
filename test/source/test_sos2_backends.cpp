// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sos2_backends.cpp
 * @brief     Per-backend SOS2 support + `sos2_fallback`
 *
 * Pins the SOS2 support matrix of the solver plugins and the
 * `model_options.sos2_fallback` behaviour of the λ-form L-secant loss
 * model (`loss_use_sos2`):
 *
 *   * `SolverRegistry::supports_sos2` — CPLEX / Gurobi / SCIP native,
 *     HiGHS / CBC / CLP / MindOpt not.
 *   * `sos2_fallback = error` (default) on a backend without SOS2 —
 *     the LP load fails loudly (never a silent drop of the SOS2 set).
 *   * `sos2_fallback = binary` on such a backend — binary segment
 *     selectors replace the SOS2 set; the MIP lands on adjacent λ and
 *     reaches the same optimum as native SOS2.
 *   * `sos2_fallback = binary_always` — same encoding on a native
 *     backend (CPLEX / SCIP), objective identical to native SOS2.
 *   * SCIP end-to-end on the two-bus and IEEE 4-bus SOS2 fixtures (the
 *     open-solver path the losses paper needs).
 *   * Gurobi native SOS2 (`GRBaddsos`) — skipped when the Gurobi plugin
 *     is not installed.
 *
 * Every solve test skips when its solver plugin is not loaded.  CLP is
 * never used (these are MIPs).
 */

#include <charconv>
#include <cmath>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/line_enums.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/solver_registry.hpp>

using namespace gtopt;

namespace test_sos2_backends_ns
{
namespace
{

// clang-format off
/// Two buses, one 200 MW line with R = 0.01 / V = 100, 100 MW demand at
/// b2 served by g1 at b1.  tangent_signed_flow + L = 4 + SOS2 → one λ
/// ladder of 2L+1 = 9 weights at b_l = (l − 4)·50.  The optimum flow is
/// 100 MW = breakpoint b_6, so the SOS2 solution is λ_6 = 1.
constexpr std::string_view two_bus_json = R"(
  {
    "options": {
      "annual_discount_rate": 0.0,
      "output_format": "csv",
      "output_compression": "uncompressed",
      "model_options": {
        "use_single_bus": false,
        "use_kirchhoff": false,
        "scale_objective": 1000,
        "demand_fail_cost": 1000,
        "line_losses_mode": "tangent_signed_flow",
        "loss_segments": 5,
        "loss_secant_segments": 4,
        "loss_use_sos2": true
      }
    },
    "simulation": {
      "block_array": [{ "uid": 1, "duration": 1 }],
      "stage_array": [{ "uid": 1, "first_block": 0, "count_block": 1 }],
      "scenario_array": [{ "uid": 1, "probability_factor": 1 }]
    },
    "system": {
      "name": "sos2_two_bus",
      "bus_array": [{ "uid": 1, "name": "b1" }, { "uid": 2, "name": "b2" }],
      "generator_array": [
        { "uid": 1, "name": "g1", "bus": "b1", "gcost": 10, "capacity": 500 }
      ],
      "demand_array": [
        { "uid": 1, "name": "d1", "bus": "b2", "capacity": 100 }
      ],
      "line_array": [
        {
          "uid": 1, "name": "l1", "bus_a": "b1", "bus_b": "b2",
          "voltage": 100, "resistance": 0.01,
          "tmax_ab": 200, "tmax_ba": 200, "capacity": 200
        }
      ]
    }
  }
)";

/// The meshed IEEE 4-bus SOS2 fixture of test_line_losses_sos2_ieee4b
/// (5 lines, 5 SOS2 λ ladders, Kirchhoff on).
constexpr std::string_view ieee4b_json = R"(
  {
    "options": {
      "annual_discount_rate": 0.0,
      "output_format": "csv",
      "output_compression": "uncompressed",
      "model_options": {
        "use_single_bus": false,
        "use_kirchhoff": true,
        "scale_objective": 1000,
        "demand_fail_cost": 1000,
        "line_losses_mode": "tangent_signed_flow",
        "loss_segments": 5,
        "loss_secant_segments": 4,
        "loss_use_sos2": true,
        "loss_thermal_cost": 1e-6
      }
    },
    "simulation": {
      "block_array": [{ "uid": 1, "duration": 1 }],
      "stage_array": [
        { "uid": 1, "first_block": 0, "count_block": 1, "active": 1 }
      ],
      "scenario_array": [{ "uid": 1, "probability_factor": 1 }]
    },
    "system": {
      "name": "ieee_4b_sos2",
      "bus_array": [
        { "uid": 1, "name": "b1" }, { "uid": 2, "name": "b2" },
        { "uid": 3, "name": "b3" }, { "uid": 4, "name": "b4" }
      ],
      "generator_array": [
        { "uid": 1, "name": "g1", "bus": "b1", "pmin": 0, "pmax": 300, "gcost": 20, "capacity": 300 },
        { "uid": 2, "name": "g2", "bus": "b2", "pmin": 0, "pmax": 200, "gcost": 35, "capacity": 200 }
      ],
      "demand_array": [
        { "uid": 1, "name": "d3", "bus": "b3", "lmax": [[150.0]] },
        { "uid": 2, "name": "d4", "bus": "b4", "lmax": [[100.0]] }
      ],
      "line_array": [
        { "uid": 1, "name": "l1_2", "bus_a": "b1", "bus_b": "b2", "voltage": 100, "resistance": 0.01, "reactance": 0.02, "tmax_ab": 300, "tmax_ba": 300 },
        { "uid": 2, "name": "l1_3", "bus_a": "b1", "bus_b": "b3", "voltage": 100, "resistance": 0.01, "reactance": 0.02, "tmax_ab": 300, "tmax_ba": 300 },
        { "uid": 3, "name": "l2_3", "bus_a": "b2", "bus_b": "b3", "voltage": 100, "resistance": 0.01, "reactance": 0.03, "tmax_ab": 200, "tmax_ba": 200 },
        { "uid": 4, "name": "l2_4", "bus_a": "b2", "bus_b": "b4", "voltage": 100, "resistance": 0.01, "reactance": 0.02, "tmax_ab": 200, "tmax_ba": 200 },
        { "uid": 5, "name": "l3_4", "bus_a": "b3", "bus_b": "b4", "voltage": 100, "resistance": 0.01, "reactance": 0.03, "tmax_ab": 150, "tmax_ba": 150 }
      ]
    }
  }
)";
// clang-format on

[[nodiscard]] bool solver_loaded(std::string_view name)
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  return reg.has_solver(name);
}

[[nodiscard]] Planning make_planning(std::string_view json,
                                     std::string_view solver,
                                     std::optional<std::string> fallback)
{
  Planning base;
  base.merge(parse_planning_json(json));
  base.options.lp_matrix_options.solver_name = std::string {solver};
  if (fallback) {
    base.options.model_options.sos2_fallback = std::move(fallback);
  }
  return base;
}

/// Result of one fixture solve.
struct SolveResult
{
  double obj {};
  std::size_t sos2_sets {};
  int lambda_cols {};
  int seg_cols {};
  int select_rows {};
  int adj_rows {};
  std::vector<double> lambda;  ///< λ_l of the first ladder, by l
};

[[nodiscard]] SolveResult solve(std::string_view json,
                                std::string_view solver,
                                std::optional<std::string> fallback)
{
  // Name maps are a build-time flatten option (not a planning option).
  LpMatrixOptions flat_opts;
  flat_opts.solver_name = std::string {solver};
  flat_opts.col_with_names = true;
  flat_opts.col_with_name_map = true;
  flat_opts.row_with_names = true;
  flat_opts.row_with_name_map = true;
  PlanningLP planning_lp(make_planning(json, solver, std::move(fallback)),
                         flat_opts);
  auto result = planning_lp.resolve();
  REQUIRE(result.has_value());
  auto&& systems = planning_lp.systems();
  REQUIRE_FALSE(systems.empty());
  REQUIRE_FALSE(systems.front().empty());
  const auto& li = systems.front().front().linear_interface();

  SolveResult out;
  out.obj = li.get_obj_value();
  out.sos2_sets = li.sos2_set_count();
  const auto sol = li.get_col_sol();
  std::map<int, double> lam;
  for (const auto& [name, idx] : li.col_name_map()) {
    if (name.contains("flow_lambda_seg")) {
      ++out.seg_cols;
      continue;
    }
    if (!name.contains("flow_lambda_")) {
      continue;
    }
    ++out.lambda_cols;
    const auto pos = name.find_last_of('_');
    int l {};
    const auto tail = name.substr(pos + 1);
    if (std::from_chars(tail.data(), tail.data() + tail.size(), l).ec
        == std::errc {})
    {
      lam[l] = sol[value_of(idx)];
    }
  }
  for (const auto& [name, idx] : li.row_name_map()) {
    if (name.contains("loss_lambda_select")) {
      ++out.select_rows;
    } else if (name.contains("loss_lambda_adj")) {
      ++out.adj_rows;
    }
  }
  for (const auto& [l, v] : lam) {
    out.lambda.push_back(v);
  }
  return out;
}

/// SOS2 invariant on one λ ladder: at most two non-zeros, adjacent.
void check_sos2_ladder(const std::vector<double>& lam)
{
  std::vector<std::size_t> nz;
  for (std::size_t l = 0; l < lam.size(); ++l) {
    if (lam[l] > 1e-6) {
      nz.push_back(l);
    }
  }
  CHECK(nz.size() <= 2);
  if (nz.size() == 2) {
    CHECK(nz[1] == nz[0] + 1);
  }
  double sum = 0.0;
  for (const double v : lam) {
    sum += v;
  }
  CHECK(sum == doctest::Approx(1.0).epsilon(1e-6));
}

/// Two-bus fixture: f = Σ b_l·λ_l = 100 MW of demand plus the (tiny,
/// c·f² ≈ 0.01 MW) loss share carried by the flow, i.e. on segment
/// [b_6, b_7] = [100, 150] next to b_6.
void check_two_bus(const SolveResult& r)
{
  REQUIRE(r.lambda.size() == 9);
  check_sos2_ladder(r.lambda);
  double f = 0.0;
  for (std::size_t l = 0; l < r.lambda.size(); ++l) {
    f += (static_cast<double>(l) - 4.0) * 50.0 * r.lambda[l];
  }
  CHECK(f >= 100.0 - 1e-6);
  CHECK(f <= 100.05);
  CHECK(r.lambda[6] > 0.99);
}

}  // namespace
}  // namespace test_sos2_backends_ns

using namespace test_sos2_backends_ns;

TEST_CASE("sos2_fallback option — enum names, default and JSON")  // NOLINT
{
  CHECK(enum_from_name<Sos2Fallback>("error") == Sos2Fallback::error);
  CHECK(enum_from_name<Sos2Fallback>("binary") == Sos2Fallback::binary);
  CHECK(enum_from_name<Sos2Fallback>("binary_always")
        == Sos2Fallback::binary_always);
  CHECK_FALSE(enum_from_name<Sos2Fallback>("nope").has_value());

  SUBCASE("unset → error")
  {
    const PlanningOptionsLP opts {PlanningOptions {}};
    CHECK(opts.sos2_fallback() == Sos2Fallback::error);
  }
  SUBCASE("unknown name → error (fails loudly on a non-SOS2 backend)")
  {
    PlanningOptions po;
    po.model_options.sos2_fallback = "binnary";
    CHECK(PlanningOptionsLP {po}.sos2_fallback() == Sos2Fallback::error);
  }
  SUBCASE("JSON round-trip + merge")
  {
    const auto p = parse_planning_json(
        R"({"options":{"model_options":{"sos2_fallback":"binary"}}})");
    REQUIRE(p.options.model_options.sos2_fallback.has_value());
    CHECK(p.options.model_options.sos2_fallback.value_or("") == "binary");
    CHECK(PlanningOptionsLP {p.options}.sos2_fallback()
          == Sos2Fallback::binary);

    ModelOptions merged;
    merged.merge(p.options.model_options);
    CHECK(merged.sos2_fallback.value_or("") == "binary");
  }
}

TEST_CASE("SolverRegistry::supports_sos2 — per-backend matrix")  // NOLINT
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  // Native SOS2 backends.
  for (const std::string_view s : {"cplex", "gurobi", "scip"}) {
    if (reg.has_solver(s)) {
      CAPTURE(s);
      CHECK(reg.supports_sos2(s));
    }
  }
  // No native SOS2 (HiGHS has no SOS API; CBC/CLP via OSI; MindOpt
  // deliberately not overridden).
  for (const std::string_view s : {"highs", "cbc", "clp", "mindopt"}) {
    if (reg.has_solver(s)) {
      CAPTURE(s);
      CHECK_FALSE(reg.supports_sos2(s));
    }
  }
  CHECK_FALSE(reg.supports_sos2("no_such_solver"));
  // Cached answer is stable.
  if (reg.has_solver("scip")) {
    CHECK(reg.supports_sos2("scip"));
  }
}

TEST_CASE(  // NOLINT
    "sos2_fallback=error on HiGHS: loss_use_sos2 fails loudly, never "
    "drops the SOS2 set")
{
  if (!solver_loaded("highs")) {
    MESSAGE("highs plugin not available — skipping");
    return;
  }
  // The SOS2 set reaches HiGHS' add_sos2 default, which throws.  The
  // message names the fix (sos2_fallback / --solver).
  bool failed = false;
  std::string what;
  try {
    PlanningLP planning_lp(make_planning(two_bus_json, "highs", std::nullopt));
    auto result = planning_lp.resolve();
    failed = !result.has_value();
    if (failed) {
      what = result.error().message;
    }
  } catch (const std::exception& e) {
    failed = true;
    what = e.what();
  }
  CHECK(failed);
  CAPTURE(what);
  CHECK(what.contains("sos2_fallback"));
}

TEST_CASE(  // NOLINT
    "sos2_fallback=binary on HiGHS: binary segment selectors replace the "
    "SOS2 set and the MIP lands on adjacent λ")
{
  if (!solver_loaded("highs")) {
    MESSAGE("highs plugin not available — skipping");
    return;
  }
  const auto r = solve(two_bus_json, "highs", "binary");
  CHECK(r.sos2_sets == 0);
  CHECK(r.lambda_cols == 9);
  CHECK(r.seg_cols == 8);  // n − 1 segment selectors
  CHECK(r.select_rows == 1);  // Σ z = 1
  CHECK(r.adj_rows == 9);  // λ_l ≤ z_{l−1} + z_l, one per weight
  check_two_bus(r);
}

TEST_CASE(  // NOLINT
    "sos2_fallback=binary keeps native SOS2 on a native backend")
{
  for (const std::string_view s : {"cplex", "scip"}) {
    if (!solver_loaded(s)) {
      continue;
    }
    CAPTURE(s);
    const auto r = solve(two_bus_json, s, "binary");
    CHECK(r.sos2_sets == 1);
    CHECK(r.seg_cols == 0);
    check_two_bus(r);
  }
}

TEST_CASE(  // NOLINT
    "sos2_fallback=binary_always on a native backend: same optimum as "
    "native SOS2")
{
  for (const std::string_view s : {"cplex", "scip"}) {
    if (!solver_loaded(s)) {
      continue;
    }
    CAPTURE(s);
    const auto native = solve(two_bus_json, s, std::nullopt);
    const auto binary = solve(two_bus_json, s, "binary_always");
    CHECK(native.sos2_sets == 1);
    CHECK(binary.sos2_sets == 0);
    CHECK(binary.seg_cols == 8);
    check_two_bus(native);
    check_two_bus(binary);
    CHECK(binary.obj == doctest::Approx(native.obj).epsilon(1e-7));
  }
}

TEST_CASE(  // NOLINT
    "SCIP end-to-end: two-bus SOS2 λ ladder respects adjacency")
{
  if (!solver_loaded("scip")) {
    MESSAGE("scip plugin not available — skipping");
    return;
  }
  const auto r = solve(two_bus_json, "scip", std::nullopt);
  CHECK(r.sos2_sets == 1);
  check_two_bus(r);
}

TEST_CASE(  // NOLINT
    "IEEE 4-bus SOS2: SCIP, HiGHS-binary and binary_always agree with "
    "the native optimum")
{
  // Reference: the first native SOS2 backend available.
  std::optional<double> ref;
  std::string ref_solver;
  for (const std::string_view s : {"cplex", "scip", "gurobi"}) {
    if (solver_loaded(s)) {
      const auto r = solve(ieee4b_json, s, std::nullopt);
      CHECK(r.sos2_sets == 5);
      ref = r.obj;
      ref_solver = s;
      break;
    }
  }
  if (!ref) {
    MESSAGE("no native SOS2 backend — skipping");
    return;
  }
  CAPTURE(ref_solver);

  if (solver_loaded("scip")) {
    const auto r = solve(ieee4b_json, "scip", std::nullopt);
    CHECK(r.sos2_sets == 5);
    CHECK(r.obj == doctest::Approx(*ref).epsilon(1e-6));
    const auto rb = solve(ieee4b_json, "scip", "binary_always");
    CHECK(rb.sos2_sets == 0);
    CHECK(rb.obj == doctest::Approx(*ref).epsilon(1e-6));
  }
  if (solver_loaded("highs")) {
    const auto r = solve(ieee4b_json, "highs", "binary");
    CHECK(r.sos2_sets == 0);
    CHECK(r.seg_cols == 5 * 8);
    CHECK(r.obj == doctest::Approx(*ref).epsilon(1e-6));
  }
  if (solver_loaded("cplex")) {
    const auto r = solve(ieee4b_json, "cplex", "binary_always");
    CHECK(r.sos2_sets == 0);
    CHECK(r.obj == doctest::Approx(*ref).epsilon(1e-6));
  }
}

TEST_CASE(  // NOLINT
    "Gurobi native SOS2 (GRBaddsos): two-bus λ adjacency + IEEE 4-bus "
    "optimum")
{
  if (!solver_loaded("gurobi")) {
    MESSAGE("gurobi plugin not available — skipping (opt-in solver)");
    return;
  }
  const auto r = solve(two_bus_json, "gurobi", std::nullopt);
  CHECK(r.sos2_sets == 1);
  CHECK(r.seg_cols == 0);
  check_two_bus(r);

  const auto g4 = solve(ieee4b_json, "gurobi", std::nullopt);
  CHECK(g4.sos2_sets == 5);
  const auto gb = solve(ieee4b_json, "gurobi", "binary_always");
  CHECK(gb.obj == doctest::Approx(g4.obj).epsilon(1e-6));
}
