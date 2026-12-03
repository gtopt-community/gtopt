// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// test_kirchhoff_cycle_bigm.cpp — cycle-basis KVL big-M and scaling:
//
//   * `kvl_big_m_mode = per_cycle` / `shortest_path` (default): the OTS
//     big-M of a switchable line l is `Σ_{e ∈ C, e ≠ l} |x_τ_e|·F_e +
//     |Σ ε φ|` from the cycle's own flow bounds (the triangle has no
//     always-on path for l12, so both modes agree), not the global
//     `θ_max` rule (`global_theta`, legacy);
//   * `LineCommitment.kvl_big_m` caps it;
//   * the cycle rows are stored in rad with `scale = 1/scale_theta`, so
//     their duals do not depend on `scale_theta`;
//   * the OTS optimum (objective, flows, on/off decisions, LMPs) is the
//     same under node_angle, cycle_basis per_cycle and global_theta.

#include <map>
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

namespace cycle_bigm_test
{
namespace
{

// Triangle b1-b2-b3: cheap g1 at b1, dear g2 at b2, 150 MW load at b3.
// l23 is limited to 40 MW: with every line closed the loop flow
// b1 -> b2 -> b3 (1/3 of g1) saturates l23 and forces load shedding;
// opening l12 sends all of g1 through l13 (objective 1500).  l13 is
// switchable too (opening it is never optimal).
[[nodiscard]] std::string triangle_json(bool with_lc,
                                        std::optional<double> kvl_big_m)
{
  std::string out = R"({
    "options": {
      "annual_discount_rate": 0.0,
      "output_format": "csv",
      "output_compression": "uncompressed",
      "model_options": {
        "use_single_bus": false,
        "use_kirchhoff": true,
        "line_losses_mode": "none",
        "scale_objective": 1,
        "demand_fail_cost": 1000
      }
    },
    "simulation": {
      "block_array": [{ "uid": 1, "duration": 1 }],
      "stage_array": [
        { "uid": 1, "first_block": 0, "count_block": 1,
          "active": 1, "chronological": true }
      ],
      "scenario_array": [{ "uid": 1, "probability_factor": 1 }]
    },
    "system": {
      "name": "cycle_bigm_triangle",
      "bus_array": [
        { "uid": 1, "name": "b1" },
        { "uid": 2, "name": "b2" },
        { "uid": 3, "name": "b3" }
      ],
      "generator_array": [
        { "uid": 1, "name": "g1", "bus": "b1", "pmin": 0, "pmax": 300,
          "gcost": 10, "capacity": 300 },
        { "uid": 2, "name": "g2", "bus": "b2", "pmin": 0, "pmax": 300,
          "gcost": 50, "capacity": 300 }
      ],
      "demand_array": [
        { "uid": 1, "name": "d3", "bus": "b3", "lmax": [[150.0]] }
      ],
      "line_array": [
        { "uid": 1, "name": "l12", "bus_a": "b1", "bus_b": "b2",
          "reactance": 0.1, "tmax_ab": 200, "tmax_ba": 200 },
        { "uid": 2, "name": "l23", "bus_a": "b2", "bus_b": "b3",
          "reactance": 0.1, "tmax_ab": 40, "tmax_ba": 40 },
        { "uid": 3, "name": "l13", "bus_a": "b1", "bus_b": "b3",
          "reactance": 0.1, "tmax_ab": 200, "tmax_ba": 200 }
      ])";
  if (with_lc) {
    out += R"(,
      "line_commitment_array": [
        { "uid": 1, "name": "l12_ots", "line": "l12", "relax": false)";
    if (kvl_big_m) {
      out += R"(, "kvl_big_m": )" + std::to_string(*kvl_big_m);
    }
    out += R"( },
        { "uid": 3, "name": "l13_ots", "line": "l13", "relax": false }
      ])";
  }
  out += R"(
    }
  })";
  return out;
}

struct OtsRun
{
  bool ok {false};  ///< solve succeeded
  double obj {0.0};
  double theta_max {0.0};
  std::map<std::string, double> flows;  ///< net line flows by name
  std::map<std::string, double> status;  ///< u cols by name
  std::map<std::string, double> lmps;  ///< bus balance duals by name
  double cycle_u12_coef {0.0};  ///< physical coef of u_l12 in kvl_cycle
  double cycle_dual {0.0};  ///< physical dual of the (equality) cycle row
};

[[nodiscard]] bool cbm_mip_available()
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

[[nodiscard]] OtsRun solve_triangle(
    std::string_view kirchhoff_mode,
    std::optional<std::string> big_m_mode,
    bool with_lc,
    std::optional<double> kvl_big_m = std::nullopt,
    std::optional<double> scale_theta = std::nullopt)
{
  Planning planning;
  planning.merge(parse_planning_json(triangle_json(with_lc, kvl_big_m)));
  auto& mo = planning.options.model_options;
  mo.kirchhoff_mode = std::string {kirchhoff_mode};
  mo.kvl_big_m_mode = std::move(big_m_mode);
  mo.scale_theta = scale_theta;

  LpMatrixOptions flat_opts;
  flat_opts.col_with_names = true;
  flat_opts.col_with_name_map = true;
  flat_opts.row_with_names = true;
  flat_opts.row_with_name_map = true;
  PlanningLP planning_lp(std::move(planning), flat_opts);
  if (!planning_lp.resolve().has_value()) {
    return {};
  }
  auto& li = planning_lp.systems().front().front().linear_interface();

  OtsRun run;
  run.ok = true;
  run.obj = li.get_obj_value();
  run.theta_max = planning_lp.options().theta_max();
  const auto sol = li.get_col_sol();
  const auto duals = li.get_row_dual();
  std::optional<ColIndex> u12;
  for (const auto& [name, idx] : li.col_name_map()) {
    if (name.contains("status")) {
      run.status[name] = sol[value_of(idx)];
      if (name.contains("status_1_")) {
        u12 = idx;
      }
    } else if (name.starts_with("line_flowp_")) {
      // Net flow f = flowp - flown, keyed by the flowp label (a lossless
      // line may carry both directions at once: degenerate).
      run.flows[std::string {name}] += sol[value_of(idx)];
    } else if (name.starts_with("line_flown_")) {
      run.flows["line_flowp_" + std::string {name.substr(11)}] -=
          sol[value_of(idx)];
    }
  }
  for (const auto& [name, idx] : li.row_name_map()) {
    if (name.starts_with("bus_balance")) {
      run.lmps[name] = duals[value_of(idx)];
    } else if (name.contains("kirchhoff_cycle_")) {
      run.cycle_dual = duals[value_of(idx)];
      if (u12) {
        run.cycle_u12_coef = li.get_coeff(idx, *u12);
      }
    }
  }
  return run;
}

void check_same_optimum(const OtsRun& a, const OtsRun& b)
{
  CHECK(a.obj == doctest::Approx(b.obj).epsilon(1e-9));
  for (const auto& [name, v] : a.flows) {
    const auto it = b.flows.find(name);
    REQUIRE(it != b.flows.end());
    CHECK(v == doctest::Approx(it->second).epsilon(1e-7));
  }
  for (const auto& [name, v] : a.status) {
    const auto it = b.status.find(name);
    REQUIRE(it != b.status.end());
    CHECK(v == doctest::Approx(it->second));
  }
}

}  // namespace
}  // namespace cycle_bigm_test

using namespace cycle_bigm_test;

TEST_CASE("cycle_basis OTS big-M per_cycle matches node_angle")  // NOLINT
{
  if (!cbm_mip_available()) {
    MESSAGE("Skipping MIP test: no MIP solver available");
    return;
  }

  const auto na = solve_triangle("node_angle", std::nullopt, /*with_lc=*/true);
  const auto pc = solve_triangle("cycle_basis", std::nullopt, /*with_lc=*/true);
  const auto pcx = solve_triangle("cycle_basis", "per_cycle", /*with_lc=*/true);
  const auto gl =
      solve_triangle("cycle_basis", "global_theta", /*with_lc=*/true);
  const auto base =
      solve_triangle("cycle_basis", std::nullopt, /*with_lc=*/false);
  REQUIRE(na.ok);
  REQUIRE(pc.ok);
  REQUIRE(pcx.ok);
  REQUIRE(gl.ok);
  REQUIRE(base.ok);

  SUBCASE("switching l12 pays off")
  {
    // All lines closed: l23 caps the loop flow and load is shed.
    CHECK(base.obj > 2000.0);
    // l12 open: g1 serves the 150 MW through l13.
    CHECK(pc.obj == doctest::Approx(1500.0).epsilon(1e-9));
    REQUIRE(pc.status.size() == 2);
    for (const auto& [name, u] : pc.status) {
      CHECK(u == doctest::Approx(name.contains("status_1_") ? 0.0 : 1.0));
    }
    // The open line carries no flow in either direction (the lossless
    // line has one signed flow column; both gating rows must hold it),
    // so the dispatch is unique: l13 = 150, l23 = 0.
    for (const auto* r : {&na, &pc, &gl}) {
      CHECK(r->flows.at("line_flowp_1_1_1_1") == doctest::Approx(0.0));
      CHECK(r->flows.at("line_flowp_2_1_1_1") == doctest::Approx(0.0));
      CHECK(r->flows.at("line_flowp_3_1_1_1") == doctest::Approx(150.0));
    }
  }

  SUBCASE("objective, flows and decisions match across formulations")
  {
    check_same_optimum(pc, na);
    check_same_optimum(pcx, pc);
    check_same_optimum(gl, pc);
  }

  SUBCASE("LMPs match node_angle")
  {
    REQUIRE_FALSE(pc.lmps.empty());
    for (const auto& [name, v] : pc.lmps) {
      const auto it = na.lmps.find(name);
      REQUIRE(it != na.lmps.end());
      CHECK(v == doctest::Approx(it->second).epsilon(1e-7));
    }
  }

  SUBCASE("per-cycle M is the cycle's own drop bound, <= global M")
  {
    // M_l12 = |x23|·F23 + |x13|·F13 = 0.1·40 + 0.1·200 = 24 rad.
    CHECK(pc.cycle_u12_coef == doctest::Approx(24.0));
    // Legacy: 2·θ_max·|C| (no phase shifts), |C| = 3.
    CHECK(gl.cycle_u12_coef
          == doctest::Approx(2.0 * gl.theta_max * 3.0).epsilon(1e-9));
    CHECK(pc.cycle_u12_coef <= gl.cycle_u12_coef);
  }
}

TEST_CASE("cycle_basis OTS honours LineCommitment.kvl_big_m")  // NOLINT
{
  if (!cbm_mip_available()) {
    MESSAGE("Skipping MIP test: no MIP solver available");
    return;
  }

  // 20 rad < per-cycle 24 rad and still valid at the optimum
  // (|x13·f13| = 15 rad with l12 open).
  const auto pc = solve_triangle(
      "cycle_basis", std::nullopt, /*with_lc=*/true, /*kvl_big_m=*/20.0);
  const auto gl = solve_triangle(
      "cycle_basis", "global_theta", /*with_lc=*/true, /*kvl_big_m=*/20.0);
  REQUIRE(pc.ok);
  REQUIRE(gl.ok);
  CHECK(pc.cycle_u12_coef == doctest::Approx(20.0));
  CHECK(gl.cycle_u12_coef == doctest::Approx(20.0));
  CHECK(pc.obj == doctest::Approx(1500.0).epsilon(1e-9));
  CHECK(gl.obj == doctest::Approx(1500.0).epsilon(1e-9));

  // A cap above the per-cycle bound changes nothing.
  const auto loose = solve_triangle(
      "cycle_basis", std::nullopt, /*with_lc=*/true, /*kvl_big_m=*/1e3);
  REQUIRE(loose.ok);
  CHECK(loose.cycle_u12_coef == doctest::Approx(24.0));
}

TEST_CASE("cycle_basis KVL dual does not depend on scale_theta")  // NOLINT
{
  // No switching: one equality cycle row, l23 binding so its dual is
  // nonzero.  The row is stored in rad with scale = 1/scale_theta, so
  // the physical dual is the same for every scale_theta.
  const auto s1 = solve_triangle("cycle_basis",
                                 std::nullopt,
                                 /*with_lc=*/false,
                                 /*kvl_big_m=*/ {},
                                 /*scale_theta=*/1.0);
  const auto s1k = solve_triangle("cycle_basis",
                                  std::nullopt,
                                  /*with_lc=*/false,
                                  /*kvl_big_m=*/ {},
                                  /*scale_theta=*/1000.0);
  const auto sa =
      solve_triangle("cycle_basis", std::nullopt, /*with_lc=*/false);
  REQUIRE(s1.ok);
  REQUIRE(s1k.ok);
  REQUIRE(sa.ok);
  CHECK(std::abs(s1.cycle_dual) > 1e-6);
  CHECK(s1k.cycle_dual == doctest::Approx(s1.cycle_dual).epsilon(1e-6));
  CHECK(sa.cycle_dual == doctest::Approx(s1.cycle_dual).epsilon(1e-6));
  CHECK(s1k.obj == doctest::Approx(s1.obj).epsilon(1e-9));
  for (const auto& [name, v] : s1.lmps) {
    const auto it = s1k.lmps.find(name);
    REQUIRE(it != s1k.lmps.end());
    CHECK(v == doctest::Approx(it->second).epsilon(1e-6));
  }
}

TEST_CASE("cycle_basis kvl_row_scale keeps the optimum")  // NOLINT
{
  // kvl_row_scale post-scales the cycle rows like the node-angle rows:
  // physical results unchanged.
  Planning p1;
  p1.merge(parse_planning_json(triangle_json(/*with_lc=*/false, std::nullopt)));
  p1.options.model_options.kirchhoff_mode = "cycle_basis";
  Planning p2 = p1;
  p2.options.lp_matrix_options.kvl_row_scale = true;
  p2.options.lp_matrix_options.kvl_x_ref = 0.01;  // c = 0.1 per row

  PlanningLP lp1(std::move(p1));
  PlanningLP lp2(std::move(p2));
  REQUIRE(lp1.resolve().has_value());
  REQUIRE(lp2.resolve().has_value());
  const auto& li1 = lp1.systems().front().front().linear_interface();
  const auto& li2 = lp2.systems().front().front().linear_interface();
  CHECK(li2.get_obj_value() == doctest::Approx(li1.get_obj_value()));
}
