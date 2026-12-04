// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// test_kvl_shortest_path_bigm.cpp — existing-path big-M of the KVL
// disjunction of switchable lines (`kvl_big_m_mode = shortest_path`;
// Binato, Pereira, Granville 2001; Fattahi, Lavaei,
// Atamtürk 2019):
//
//   * M_l = shortest path between the line ends over the always-on
//     existing lines, edge length |x_τ|·F + |φ|, in node_angle and
//     cycle_basis (min with the per-cycle bound there);
//   * no always-on path: fall back to the per_cycle / angle-span value;
//   * validity: at every feasible point with the line open,
//     |θ_b − θ_a + φ| ≤ M_l, and the OTS optimum is the same in every
//     mode;
//   * `LineCommitment.kvl_big_m` still wins in node_angle.

#include <cmath>
#include <filesystem>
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

#include "test_paths.hpp"

using namespace gtopt;

namespace sp_bigm_test
{
namespace
{

// Four buses, x = 0.1 on every line.  Always-on: l12 (100 MW),
// l23 (50), l34 (80), l13 (30).  Switchable: l14 (200 MW, LC uid 5).
// The shortest always-on path b1 -> b4 is l13 + l34:
// 0.1·30 + 0.1·80 = 11 rad (l12 + l23 + l34 is 23).  Cheap g1 at b1,
// dear g4 at b4, load L at b4.
constexpr double kPath14 = 11.0;

struct SpCase
{
  double load {150.0};
  bool l34_switchable {false};  ///< removes every always-on path to b4
  std::optional<double> force_l14;  ///< fixed_status of l14
  std::optional<double> kvl_big_m;  ///< LineCommitment.kvl_big_m of l14
};

[[nodiscard]] std::string sp_json(const SpCase& c)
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
      "name": "sp_bigm_4bus",
      "bus_array": [
        { "uid": 1, "name": "b1" }, { "uid": 2, "name": "b2" },
        { "uid": 3, "name": "b3" }, { "uid": 4, "name": "b4" }
      ],
      "generator_array": [
        { "uid": 1, "name": "g1", "bus": "b1", "pmin": 0, "pmax": 500,
          "gcost": 10, "capacity": 500 },
        { "uid": 4, "name": "g4", "bus": "b4", "pmin": 0, "pmax": 500,
          "gcost": 100, "capacity": 500 }
      ],
      "demand_array": [
        { "uid": 1, "name": "d4", "bus": "b4", "lmax": [[)"
      + std::to_string(c.load) + R"(]] }
      ],
      "line_array": [
        { "uid": 1, "name": "l12", "bus_a": "b1", "bus_b": "b2",
          "reactance": 0.1, "tmax_ab": 100, "tmax_ba": 100 },
        { "uid": 2, "name": "l23", "bus_a": "b2", "bus_b": "b3",
          "reactance": 0.1, "tmax_ab": 50, "tmax_ba": 50 },
        { "uid": 3, "name": "l34", "bus_a": "b3", "bus_b": "b4",
          "reactance": 0.1, "tmax_ab": 80, "tmax_ba": 80 },
        { "uid": 4, "name": "l13", "bus_a": "b1", "bus_b": "b3",
          "reactance": 0.1, "tmax_ab": 30, "tmax_ba": 30 },
        { "uid": 5, "name": "l14", "bus_a": "b1", "bus_b": "b4",
          "reactance": 0.1, "tmax_ab": 200, "tmax_ba": 200 }
      ],
      "line_commitment_array": [
        { "uid": 5, "name": "l14_ots", "line": "l14", "relax": false)";
  if (c.force_l14) {
    out += R"(, "fixed_status": [[)" + std::to_string(*c.force_l14) + "]]";
  }
  if (c.kvl_big_m) {
    out += R"(, "kvl_big_m": )" + std::to_string(*c.kvl_big_m);
  }
  out += " }";
  if (c.l34_switchable) {
    out += R"(,
        { "uid": 3, "name": "l34_ots", "line": "l34", "relax": false })";
  }
  out += R"(
      ]
    }
  })";
  return out;
}

struct SpRun
{
  bool ok {false};
  double obj {0.0};
  double theta_max {0.0};
  double u14_coef {0.0};  ///< |coef| of u_l14 in its KVL disjunction
  double theta1 {0.0};
  double theta4 {0.0};
  double u14 {-1.0};
};

[[nodiscard]] bool sp_mip_available()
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

[[nodiscard]] SpRun sp_solve(std::string_view kirchhoff_mode,
                             std::optional<std::string> big_m_mode,
                             const SpCase& c)
{
  Planning planning;
  planning.merge(parse_planning_json(sp_json(c)));
  auto& mo = planning.options.model_options;
  mo.kirchhoff_mode = std::string {kirchhoff_mode};
  mo.kvl_big_m_mode = std::move(big_m_mode);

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

  SpRun run;
  run.ok = true;
  run.obj = li.get_obj_value();
  run.theta_max = planning_lp.options().theta_max();
  const auto sol = li.get_col_sol();
  std::optional<ColIndex> u14;
  for (const auto& [name, idx] : li.col_name_map()) {
    if (name.contains("status_5_")) {
      u14 = idx;
      run.u14 = sol[value_of(idx)];
    } else if (name.starts_with("bus_theta_1_")) {
      run.theta1 = sol[value_of(idx)];
    } else if (name.starts_with("bus_theta_4_")) {
      run.theta4 = sol[value_of(idx)];
    }
  }
  if (!u14) {
    return run;
  }
  // The `≤` half of the disjunction: node_angle stamps it on the line's
  // own theta row, cycle_basis on the cycle row holding l14.
  for (const auto& [name, idx] : li.row_name_map()) {
    const bool kvl_row =
        name.starts_with("line_theta_5_") || name.contains("kirchhoff_cycle_");
    if (kvl_row) {
      const double coef = std::abs(li.get_coeff(idx, *u14));
      if (coef > 0.0) {
        run.u14_coef = coef;
      }
    }
  }
  return run;
}

}  // namespace
}  // namespace sp_bigm_test

using namespace sp_bigm_test;

TEST_CASE("kvl_big_m_mode shortest_path uses the always-on path bound")
{
  if (!sp_mip_available()) {
    MESSAGE("skipped: no MIP-capable solver plugin");
    return;
  }
  const SpCase c {};

  SUBCASE("node_angle")
  {
    const auto sp = sp_solve("node_angle", "shortest_path", c);
    const auto dflt = sp_solve("node_angle", std::nullopt, c);
    const auto pc = sp_solve("node_angle", "per_cycle", c);
    const auto gl = sp_solve("node_angle", "global_theta", c);
    REQUIRE(sp.ok);
    REQUIRE(dflt.ok);
    REQUIRE(pc.ok);
    REQUIRE(gl.ok);
    CHECK(sp.u14_coef == doctest::Approx(kPath14));
    CHECK(dflt.u14_coef == doctest::Approx(kPath14));  // default mode
    CHECK(pc.u14_coef == doctest::Approx(2.0 * pc.theta_max));
    CHECK(gl.u14_coef == doctest::Approx(2.0 * gl.theta_max));
    CHECK(kPath14 < 2.0 * gl.theta_max);
    CHECK(sp.obj == doctest::Approx(gl.obj).epsilon(1e-9));
    CHECK(pc.obj == doctest::Approx(gl.obj).epsilon(1e-9));
  }

  SUBCASE("cycle_basis")
  {
    const auto sp = sp_solve("cycle_basis", "shortest_path", c);
    const auto pc = sp_solve("cycle_basis", "per_cycle", c);
    const auto gl = sp_solve("cycle_basis", "global_theta", c);
    const auto na = sp_solve("node_angle", "global_theta", c);
    REQUIRE(sp.ok);
    REQUIRE(pc.ok);
    REQUIRE(gl.ok);
    REQUIRE(na.ok);
    // The rest of l14's fundamental cycle is an always-on path, so the
    // per-cycle bound is >= the shortest one.
    CHECK(sp.u14_coef == doctest::Approx(kPath14));
    CHECK(pc.u14_coef >= kPath14 - 1e-9);
    CHECK(pc.u14_coef <= gl.u14_coef);
    CHECK(sp.obj == doctest::Approx(na.obj).epsilon(1e-9));
    CHECK(pc.obj == doctest::Approx(na.obj).epsilon(1e-9));
    CHECK(gl.obj == doctest::Approx(na.obj).epsilon(1e-9));
  }
}

TEST_CASE("kvl_big_m_mode shortest_path falls back without an always-on path")
{
  if (!sp_mip_available()) {
    MESSAGE("skipped: no MIP-capable solver plugin");
    return;
  }
  // l34 switchable too: b4 is reached only through switchable lines.
  const SpCase c {
      .load = 150.0,
      .l34_switchable = true,
      .force_l14 = std::nullopt,
      .kvl_big_m = std::nullopt,
  };

  const auto na_sp = sp_solve("node_angle", "shortest_path", c);
  const auto na_gl = sp_solve("node_angle", "global_theta", c);
  REQUIRE(na_sp.ok);
  REQUIRE(na_gl.ok);
  CHECK(na_sp.u14_coef == doctest::Approx(2.0 * na_sp.theta_max));
  CHECK(na_sp.obj == doctest::Approx(na_gl.obj).epsilon(1e-9));

  const auto cb_sp = sp_solve("cycle_basis", "shortest_path", c);
  const auto cb_pc = sp_solve("cycle_basis", "per_cycle", c);
  REQUIRE(cb_sp.ok);
  REQUIRE(cb_pc.ok);
  CHECK(cb_sp.u14_coef == doctest::Approx(cb_pc.u14_coef));
  CHECK(cb_sp.obj == doctest::Approx(na_gl.obj).epsilon(1e-9));
}

TEST_CASE("kvl_big_m_mode shortest_path is valid at open-line points")
{
  if (!sp_mip_available()) {
    MESSAGE("skipped: no MIP-capable solver plugin");
    return;
  }
  for (const double load : {20.0, 60.0, 110.0, 200.0, 400.0}) {
    CAPTURE(load);
    // l14 forced open: the angle gap across it is set by the always-on
    // network and never exceeds the path bound.
    const SpCase open {
        .load = load,
        .l34_switchable = false,
        .force_l14 = 0.0,
        .kvl_big_m = std::nullopt,
    };
    const auto na = sp_solve("node_angle", "global_theta", open);
    REQUIRE(na.ok);
    CHECK(na.u14 == doctest::Approx(0.0));
    CHECK(std::abs(na.theta4 - na.theta1) <= kPath14 + 1e-9);

    // Same optimum with the tight M: it cuts off no feasible point.
    const auto sp_open = sp_solve("node_angle", "shortest_path", open);
    REQUIRE(sp_open.ok);
    CHECK(sp_open.obj == doctest::Approx(na.obj).epsilon(1e-9));

    // Free switching: every mode finds the same OTS optimum.
    const SpCase free {
        .load = load,
        .l34_switchable = false,
        .force_l14 = std::nullopt,
        .kvl_big_m = std::nullopt,
    };
    const auto gl = sp_solve("node_angle", "global_theta", free);
    const auto sp = sp_solve("node_angle", "shortest_path", free);
    const auto cb = sp_solve("cycle_basis", "shortest_path", free);
    REQUIRE(gl.ok);
    REQUIRE(sp.ok);
    REQUIRE(cb.ok);
    CHECK(sp.obj == doctest::Approx(gl.obj).epsilon(1e-9));
    CHECK(cb.obj == doctest::Approx(gl.obj).epsilon(1e-9));
  }
}

TEST_CASE("kvl_big_m_mode shortest_path keeps LineCommitment.kvl_big_m")
{
  if (!sp_mip_available()) {
    MESSAGE("skipped: no MIP-capable solver plugin");
    return;
  }
  const SpCase c {
      .load = 150.0,
      .l34_switchable = false,
      .force_l14 = std::nullopt,
      .kvl_big_m = 50.0,
  };
  const auto na = sp_solve("node_angle", "shortest_path", c);
  REQUIRE(na.ok);
  CHECK(na.u14_coef == doctest::Approx(50.0));
  // cycle_basis: the user value caps the per-cycle / path bound.
  const auto cb = sp_solve("cycle_basis", "shortest_path", c);
  REQUIRE(cb.ok);
  CHECK(cb.u14_coef == doctest::Approx(kPath14));
}

#ifdef GTOPT_TEST_CASES_DIR
namespace sp_bigm_test
{
namespace
{

struct GarverRun
{
  double obj {};
  std::map<std::string, int> built;  ///< corridor "a-b" -> circuits
};

[[nodiscard]] GarverRun solve_garver(std::string_view file,
                                     std::string_view kirchhoff_mode,
                                     std::string_view big_m_mode,
                                     bool relaxed)
{
  const auto path = std::filesystem::path {GTOPT_TEST_CASES_DIR} / "tep_binato"
      / std::string {file};
  auto parsed = parse_planning_files({path.string()});
  REQUIRE_MESSAGE(parsed.has_value(), parsed.error_or(""));
  auto planning = std::move(*parsed);
  auto& mo = planning.options.model_options;
  mo.kirchhoff_mode = OptName {std::string {kirchhoff_mode}};
  mo.kvl_big_m_mode = OptName {std::string {big_m_mode}};
  if (relaxed) {
    mo.continuous_phases = OptName {"all"};
  }
  std::map<Uid, std::string> corridor;
  for (const auto& l : planning.system.line_array) {
    // candidate names "c<a>_<b>_<k>"
    if (l.name.starts_with('c')) {
      const auto rest = l.name.substr(1);
      corridor[l.uid] = rest.substr(0, rest.rfind('_'));
    }
  }
  LpMatrixOptions flat_opts;
  flat_opts.col_with_names = true;
  flat_opts.col_with_name_map = true;
  PlanningLP plp {std::move(planning), flat_opts};
  REQUIRE(plp.resolve(SolverOptions {}).has_value());
  const auto& li = plp.systems().front().front().linear_interface();
  REQUIRE(li.is_optimal());
  GarverRun r {
      .obj = li.get_obj_value(),
      .built = {},
  };
  const auto sol = li.get_col_sol();
  for (const auto& [name, idx] : li.col_name_map()) {
    if (name.starts_with("line_capainst_") && sol[idx] > 1e-6) {
      // "line_capainst_<uid>_<scenario>_<stage>"
      const auto tail = name.substr(std::string_view {"line_capainst_"}.size());
      const auto uid = Uid {std::stoi(std::string {tail})};
      if (const auto it = corridor.find(uid); it != corridor.end()) {
        ++r.built[it->second];
      }
    }
  }
  return r;
}

}  // namespace
}  // namespace sp_bigm_test

TEST_CASE("kvl_big_m_mode on Garver 6-bus static TEP (Romero 2002 optima)")
{
  if (!sp_mip_available()) {
    MESSAGE("skipped: no MIP-capable solver plugin");
    return;
  }
  // Romero, Monticelli, Garcia, Haffner 2002 (DC model, 10^3 US$):
  // with redispatch 110 = 1 x (3-5) + 3 x (4-6); fixed generation
  // 200 = 4 x (2-6) + 1 x (3-5) + 2 x (4-6).
  const std::map<std::string, int> plan_redispatch {{"3_5", 1}, {"4_6", 3}};
  const std::map<std::string, int> plan_fixed {
      {"2_6", 4},
      {"3_5", 1},
      {"4_6", 2},
  };
  for (const std::string_view kmode : {"node_angle", "cycle_basis"}) {
    double lp_sp = 0.0;
    double lp_gl = 0.0;
    for (const std::string_view mmode :
         {"shortest_path", "per_cycle", "global_theta"})
    {
      CAPTURE(kmode);
      CAPTURE(mmode);
      const auto r =
          solve_garver("garver6.json", kmode, mmode, /*relaxed=*/false);
      CHECK(r.obj == doctest::Approx(110.0).epsilon(1e-6));
      CHECK(r.built == plan_redispatch);
      const auto f =
          solve_garver("garver6_fixed.json", kmode, mmode, /*relaxed=*/false);
      CHECK(f.obj == doctest::Approx(200.0).epsilon(1e-6));
      CHECK(f.built == plan_fixed);
      const auto lp =
          solve_garver("garver6_fixed.json", kmode, mmode, /*relaxed=*/true);
      CHECK(lp.obj <= 200.0 + 1e-6);
      if (mmode == "shortest_path") {
        lp_sp = lp.obj;
      } else if (mmode == "global_theta") {
        lp_gl = lp.obj;
      }
    }
    // A smaller valid big-M gives a tighter (or equal) LP relaxation.
    CHECK(lp_sp >= lp_gl - 1e-6);
  }
}
#endif
