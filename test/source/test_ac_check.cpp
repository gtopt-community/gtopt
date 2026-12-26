// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_ac_check.cpp
 * @brief     AC validation of the DC (Kirchhoff) dispatch
 *            (`model_options.ac_check`)
 *
 * Three 220 kV buses in a ring: b1 (reference, g1 at vset 1.02, 10
 * $/MWh), b2 (load 150 / 100 MW with qload 60 / 40 MVAr), b3 (g2 fixed
 * at 50 MW, vset 1.0, Q in ±80 MVAr).  Lines l12 (5 + j40 Ω, 20 MVAr
 * charging), l23 (5 + j40 Ω), l13 (8 + j60 Ω).  The DC dispatch is
 * g1 = 100 / 50 MW; the AC check must reproduce a hand-built
 * `acpf::Network` of the same point.
 */

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <complex>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <map>
#include <numbers>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/ac_check.hpp>
#include <gtopt/ac_opf_system.hpp>
#include <gtopt/ac_power_flow.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_demand.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/lindistflow_ac.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/sparse_lu_dump.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"
#include "solver_test_helpers.hpp"
#include "test_paths.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace ac_check_test
{
namespace
{

struct Case
{
  std::string opts {};
  /// the tests check every block (the final-validation mode)
  std::string blocks {R"(, "ac_check_blocks": "all")"};
  std::string g2 {R"("pmin": 50, "pmax": 50, "qmin": -80, "qmax": 80)"};
  std::string l12 {R"("tmax_ab": 300, "tmax_ba": 300)"};
  std::string extra {};  ///< more arrays
  bool per_unit {false};  ///< lines / buses without a voltage (p.u.)
  std::string b2 {};
  std::string b3 {};
  std::string l23 {};
  std::string more_buses {};  ///< appended to bus_array
  std::string more_gens {};
  std::string more_lines {};
  std::string more_demands {};
  /// the LP loss model (`opts` may add a `line_losses_mode`)
  bool losses {false};
};

std::string json(const Case& c)
{
  // per-unit form on 100 MVA: z [p.u.] = Ω / (220² / 100)
  const auto z = [&](double ohm) { return c.per_unit ? ohm / 484.0 : ohm; };
  const std::string v = c.per_unit ? "" : R"("voltage": 220, )";
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": {},
      "scale_objective": 1, "demand_fail_cost": 1000{}{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 2}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 2}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ac_check",
    "bus_array": [
      {{"uid": 1, "name": "b1", {}"reference_theta": 0}},
      {{"uid": 2, "name": "b2", {}"vmin_pu": 0.9{}}},
      {{"uid": 3, "name": "b3"{}{}}}{}
    ],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 500,
        "vset": 1.02}},
      {{"uid": 2, "name": "g2", "bus": 3, "gcost": 20, "vset": 1.0, {}}}{}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d2", "bus": 2, "lmax": [[150, 100]],
        "qload": [[60, 40]]}}{}
    ],
    "line_array": [
      {{"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, {}
        "resistance": {}, "reactance": {}, "shunt_q": 20, {}}},
      {{"uid": 2, "name": "l23", "bus_a": 2, "bus_b": 3, {}
        "resistance": {}, "reactance": {}{}}},
      {{"uid": 3, "name": "l13", "bus_a": 1, "bus_b": 3, {}
        "resistance": {}, "reactance": {}}}{}
    ]{}
  }}
}})",
      c.losses,
      c.blocks,
      c.opts,
      v,
      v,
      c.b2,
      c.per_unit ? "" : R"(, "voltage": 220)",
      c.b3,
      c.more_buses,
      c.g2,
      c.more_gens,
      c.more_demands,
      v,
      z(5.0),
      z(40.0),
      c.l12,
      v,
      z(5.0),
      z(40.0),
      c.l23,
      v,
      z(8.0),
      z(60.0),
      c.more_lines,
      c.extra);
}

struct BlockOut
{
  std::array<double, 5> v {};
  std::array<double, 5> th {};
  double loss12 {};
  double s12 {};
};

struct Out
{
  int ncols {};
  int nrows {};
  double obj {};
  AcCheckStats stats {};
  std::string error {};
  std::array<BlockOut, 2> blk {};
  std::array<double, 2> flow12 {};
  std::array<double, 2> alpha12 {};  ///< controllable PST angle [deg]
  std::filesystem::path dir {};
};

Out run(const std::string& text, const std::string& solver = {})
{
  auto planning = gtopt::test_json::planning_from_json_strict(text);
  if (!solver.empty()) {
    planning.options.lp_matrix_options.solver_name = solver;
  }
  Out r;
  r.dir = gtopt::test::unique_test_dir("ac_check");
  planning.options.output_directory = r.dir.string();
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  r.ncols = static_cast<int>(lp.get_numcols());
  r.nrows = static_cast<int>(lp.get_numrows());
  REQUIRE(lp.resolve().has_value());
  REQUIRE(lp.is_optimal());
  const auto st = ac_check_refine(system_lp, SolverOptions {});
  if (!st) {
    r.error = st.error().message;
    return r;
  }
  r.stats = *st;
  // `derate` re-solves: read the system's current LP
  auto&& lp_after = system_lp.linear_interface();
  r.obj = lp_after.get_obj_value();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto sol = lp_after.get_col_sol();
  for (std::size_t b = 0; b < 2; ++b) {
    const auto bu = make_uid<Block>(static_cast<int>(b) + 1);
    for (const auto& bus : system_lp.elements<BusLP>()) {
      const auto i = static_cast<std::size_t>(bus.uid() - 1);
      if (i >= 5) {
        continue;
      }
      r.blk[b].v[i] = bus.ac_voltage(scenario, stage, bu).value_or(-1.0);
      r.blk[b].th[i] = bus.ac_angle(scenario, stage, bu).value_or(-9.0);
    }
    for (const auto& line : system_lp.elements<LineLP>()) {
      if (line.uid() == Uid {1}) {
        r.blk[b].loss12 = line.ac_loss(scenario, stage, bu).value_or(-1.0);
        r.blk[b].s12 = line.ac_mva(scenario, stage, bu).value_or(-1.0);
        double f = 0.0;
        if (const auto it = line.flowp_cols_at(scenario, stage).find(bu);
            it != line.flowp_cols_at(scenario, stage).end())
        {
          f += sol[it->second];
        }
        if (const auto it = line.flown_cols_at(scenario, stage).find(bu);
            it != line.flown_cols_at(scenario, stage).end())
        {
          f -= sol[it->second];
        }
        r.flow12[b] = f;
        if (const auto it = line.phase_shift_cols_at(scenario, stage).find(bu);
            it != line.phase_shift_cols_at(scenario, stage).end())
        {
          r.alpha12[b] = sol[it->second];
        }
      }
    }
  }
  return r;
}

/// The same network by hand (p.u. on 1 MVA): slack b1 at 1.02, b2
/// load, b3 PV at 1.0 with the DC injection of g2.
acpf::Network hand(double load, double qload, double g2)
{
  constexpr double zb = 220.0 * 220.0;
  acpf::Network net {
      .slack = 0,
      .v_slack = 1.02,
      .s_load = {acpf::Complex {-(load - g2), 0.0},
                 acpf::Complex {load, qload},
                 acpf::Complex {-g2, 0.0}},
      .b_shunt = {0.0, 0.0, 0.0},
      .branches =
          {
              {.from = 0, .to = 1, .r = 5.0 / zb, .x = 40.0 / zb, .b = 20.0},
              {.from = 1, .to = 2, .r = 5.0 / zb, .x = 40.0 / zb},
              {.from = 0, .to = 2, .r = 8.0 / zb, .x = 60.0 / zb},
          },
      .v_set = {std::nan(""), std::nan(""), 1.0},
  };
  return net;
}

std::string read_file(const std::filesystem::path& p)
{
  std::ifstream f(p);
  return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

}  // namespace
}  // namespace ac_check_test

using namespace ac_check_test;

TEST_CASE("AC check: options")  // NOLINT
{
  ModelOptions mo;
  const auto d = AcCheckConfig::from(mo);
  CHECK(d.mode == AcCheckMode::off);
  CHECK(d.slack == AcCheckSlack::headroom);
  CHECK(d.q_limits);
  CHECK(d.shunt_control);
  CHECK(d.base_mva == doctest::Approx(100.0));
  CHECK(d.iterations == 5);
  mo.ac_check = "derate";
  mo.ac_check_slack = "pmax";
  mo.ac_check_q_limits = false;
  mo.ac_check_base_mva = 10.0;
  const auto c = AcCheckConfig::from(mo);
  CHECK(c.mode == AcCheckMode::derate);
  CHECK(c.slack == AcCheckSlack::pmax);
  CHECK_FALSE(c.q_limits);
  CHECK(c.base_mva == doctest::Approx(10.0));
  ModelOptions bad_mode;
  bad_mode.ac_check = "on";
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(bad_mode),
                  std::invalid_argument);
  ModelOptions bad_slack;
  bad_slack.ac_check_slack = "marginal";
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(bad_slack),
                  std::invalid_argument);
  CHECK(d.derate_damping == doctest::Approx(0.5));
  for (const double bad : {0.0, -0.1, 1.5}) {
    ModelOptions bad_damping;
    bad_damping.ac_check_derate_damping = bad;
    CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(bad_damping),
                    std::invalid_argument);
  }
  ModelOptions full_step;
  full_step.ac_check_derate_damping = 1.0;
  CHECK(AcCheckConfig::from(full_step).derate_damping == doctest::Approx(1.0));
  ModelOptions bad_base;
  bad_base.ac_check_base_mva = 0.0;
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(bad_base),
                  std::invalid_argument);
  ModelOptions single;
  single.ac_check_slack = "single";
  CHECK(AcCheckConfig::from(single).slack == AcCheckSlack::single);
}

TEST_CASE("AC check: off and report leave the LP alone")  // NOLINT
{
  const auto off = run(json({}));
  const auto rep = run(json({.opts = R"(, "ac_check": "report")"}));
  REQUIRE(rep.error.empty());
  CHECK(off.stats.blocks == 0);
  CHECK(off.blk[0].v[1] == doctest::Approx(-1.0));  // no output
  CHECK(rep.ncols == off.ncols);
  CHECK(rep.nrows == off.nrows);
  CHECK(rep.obj == doctest::Approx(off.obj));
  CHECK(rep.obj
        == doctest::Approx((10.0 * 100.0) + (20.0 * 50.0)
                           + (2.0 * ((10.0 * 50.0) + (20.0 * 50.0)))));
}

TEST_CASE("AC check: LU dump labels name scenario, stage and block")  // NOLINT
{
  CHECK(
      ac_check_lu_dump_label(
          make_uid<Scenario>(2), make_uid<Stage>(3), make_uid<Block>(7), 1, 14)
      == "acpf_s2_t3_b7_isl1_n14");
  // the same block uid in another scenario or stage: another label
  std::set<std::string> labels;
  for (const int s : {1, 2}) {
    for (const int t : {1, 2}) {
      labels.insert(ac_check_lu_dump_label(
          make_uid<Scenario>(s), make_uid<Stage>(t), make_uid<Block>(1), 0, 3));
    }
  }
  CHECK(labels.size() == 4);

  SUBCASE("two scenarios solved in parallel dump apart")
  {
    // the case with two scenarios sharing the blocks: the dumps of one
    // scenario's block 1 must not overwrite the other's
    auto text = json({.opts = R"(, "ac_check": "report")"});
    const std::string one =
        R"("scenario_array": [{"uid": 1, "probability_factor": 1}])";
    const auto at = text.find(one);
    REQUIRE(at != std::string::npos);
    text.replace(at,
                 one.size(),
                 R"("scenario_array": [{"uid": 1, "probability_factor": 0.5},)"
                 R"( {"uid": 2, "probability_factor": 0.5}])");
    const auto dir = gtopt::test::unique_test_dir("ac_check_lu_dump");
    sparse_lu::set_dump_config({.dir = dir, .max_files = 1024});
    const auto r = run(text);
    sparse_lu::set_dump_config({});
    REQUIRE(r.error.empty());
    std::set<std::string> scaled;
    for (const auto& e : std::filesystem::directory_iterator(dir)) {
      const auto name = e.path().filename().string();
      if (name.starts_with("acpf_") && !name.contains("_raw")
          && !name.contains("_dr.") && !name.contains("_dc."))
      {
        scaled.insert(name);
      }
    }
    CAPTURE(scaled.size());
    // every scenario x block has its own Jacobian dump
    for (const int s : {1, 2}) {
      for (const int b : {1, 2}) {
        const auto prefix = std::format("acpf_s{}_t1_b{}_isl", s, b);
        CAPTURE(prefix);
        CHECK(std::ranges::any_of(scaled,
                                  [&](const std::string& n)
                                  { return n.starts_with(prefix); }));
      }
    }
    std::filesystem::remove_all(dir);
  }
}

TEST_CASE("AC check: reproduces the hand-built AC point")  // NOLINT
{
  const auto r = run(json({.opts = R"(, "ac_check": "report",
      "ac_check_slack": "single", "ac_check_tolerance": 1e-10)"}));
  REQUIRE(r.error.empty());
  CHECK(r.stats.blocks == 2);
  CHECK(r.stats.converged == 2);
  CHECK(r.stats.loss_dc_mwh == doctest::Approx(0.0));
  CHECK(r.stats.loss_ac_mwh > 0.0);
  constexpr std::array load {150.0, 100.0};
  constexpr std::array qload {60.0, 40.0};
  double loss_mwh = 0.0;
  for (std::size_t b = 0; b < 2; ++b) {
    CAPTURE(b);
    const auto net = hand(load[b], qload[b], 50.0);
    const auto h = acpf::solve(net, {.tolerance = 1e-10});
    REQUIRE(h.converged);
    for (std::size_t i = 0; i < 3; ++i) {
      CAPTURE(i);
      CHECK(r.blk[b].v[i] == doctest::Approx(std::abs(h.v[i])).epsilon(1e-9));
      CHECK(r.blk[b].th[i] == doctest::Approx(std::arg(h.v[i])).epsilon(1e-9));
    }
    CHECK(r.blk[b].v[0] == doctest::Approx(1.02));
    CHECK(r.blk[b].v[2] == doctest::Approx(1.0));  // PV within ±80 MVAr
    CHECK(r.blk[b].loss12 == doctest::Approx(h.loss[0].real()).epsilon(1e-9));
    CHECK(r.blk[b].s12
          == doctest::Approx(
                 std::max(std::abs(h.s_from_term[0]), std::abs(h.s_to_term[0])))
                 .epsilon(1e-9));
    loss_mwh += h.total_loss().real() * (b == 0 ? 1.0 : 2.0);
  }
  CHECK(r.stats.loss_ac_mwh == doctest::Approx(loss_mwh).epsilon(1e-9));
  CHECK(r.stats.overload_blocks == 0);
  CHECK(r.stats.q_limit_blocks == 0);
  CHECK(r.stats.beyond_limit_blocks == 0);
  CHECK(r.stats.voltage_blocks == 0);
  // the report files
  const auto tag = std::string {"_s0_p0.csv"};
  const auto blocks = read_file(r.dir / ("ac_check_blocks" + tag));
  CHECK(blocks.find("scenario,stage,block,converged") != std::string::npos);
  CHECK(read_file(r.dir / ("ac_check" + tag)).find("loss_ac_mwh")
        != std::string::npos);

  SUBCASE("per-unit lines on ac_check_base_mva give the same point")
  {
    // p.u. reactances make x_tau 100x larger, so the node_angle angles
    // are 100x larger too: lift the default 2π angle bound (this
    // harness builds the SystemLP directly, without the PlanningLP
    // auto theta_max).
    const auto pu = run(json({
        .opts = R"(, "ac_check": "report", "ac_check_slack": "single",
            "ac_check_tolerance": 1e-10, "theta_max": 1000)",
        .per_unit = true,
    }));
    REQUIRE(pu.error.empty());
    for (std::size_t b = 0; b < 2; ++b) {
      for (std::size_t i = 0; i < 3; ++i) {
        CHECK(pu.blk[b].v[i] == doctest::Approx(r.blk[b].v[i]).epsilon(1e-9));
        CHECK(pu.blk[b].th[i] == doctest::Approx(r.blk[b].th[i]).epsilon(1e-9));
      }
    }
  }
  SUBCASE("the headroom slack: g1 takes the losses, same voltages")
  {
    const auto hd = run(json({.opts = R"(, "ac_check": "report",
        "ac_check_tolerance": 1e-10)"}));
    REQUIRE(hd.error.empty());
    for (std::size_t i = 0; i < 3; ++i) {
      CHECK(hd.blk[0].v[i] == doctest::Approx(r.blk[0].v[i]).epsilon(1e-9));
    }
  }
}

TEST_CASE(  // NOLINT
    "AC check: a unit without pmax has no distributed-slack weight")
{
  // g1 has no pmax, so its column is open: weight 0, and g2 (fixed at its
  // pmax of 50 MW) covers the AC losses beyond its limit in both blocks.
  // With the infinity of the solver (1e20, 1e30) as a size, g1 took all.
  auto text =
      json({.opts = R"(, "ac_check": "report", "ac_check_slack": "pmax")"});
  const std::string pmax = R"("pmax": 500,)";
  REQUIRE(text.contains(pmax));
  text.erase(text.find(pmax), pmax.size());
  for (const auto& solver : solver_test::infinity_solvers()) {
    CAPTURE(solver);
    const auto r = run(text, solver);
    REQUIRE(r.error.empty());
    CHECK(r.stats.converged == 2);
    CHECK(r.stats.beyond_limit_blocks == 2);
  }
}

TEST_CASE("AC check: a controllable PST uses the solved angle")  // NOLINT
{
  // l12 is a controllable phase shifter limited to 60 MW: the LP sets
  // its angle α (tie-breaker cost → unique).  The AC check must solve
  // the network with that α — the same AC point as a fixed
  // `phase_shift_deg = α` line with the same dispatch.  (Ignoring α
  // would solve the PST case's injections with φ = 0: another point.)
  const auto pst = run(json({
      .opts = R"(, "ac_check": "report", "kirchhoff_mode": "node_angle")",
      .l12 = R"("tmax_ab": 60, "tmax_ba": 60, "phase_shift_mode":
               "controllable", "phase_shift_min_deg": -10,
               "phase_shift_max_deg": 10, "phase_shift_cost": 0.01)",
  }));
  REQUIRE(pst.error.empty());
  const double alpha = pst.alpha12[0];
  CHECK(std::abs(alpha) > 0.1);
  CHECK(pst.flow12[0] == doctest::Approx(60.0).epsilon(1e-6));

  const auto fixed = run(json({
      .opts = R"(, "ac_check": "report", "kirchhoff_mode": "node_angle")",
      .l12 = std::format(R"("tmax_ab": 60, "tmax_ba": 60,
                            "phase_shift_deg": {:.17g})",
                         alpha),
  }));
  REQUIRE(fixed.error.empty());
  CHECK(fixed.flow12[0] == doctest::Approx(pst.flow12[0]).epsilon(1e-6));
  // Block 1 (same angle, same dispatch): identical AC point.
  CHECK(pst.blk[0].s12 == doctest::Approx(fixed.blk[0].s12).epsilon(1e-6));
  for (std::size_t i = 0; i < 3; ++i) {
    CHECK(pst.blk[0].v[i] == doctest::Approx(fixed.blk[0].v[i]).epsilon(1e-6));
    CHECK(pst.blk[0].th[i]
          == doctest::Approx(fixed.blk[0].th[i]).epsilon(1e-6));
  }
}

TEST_CASE(  // NOLINT
    "AC check: a controllable PST in a 3-bus loop — AC flows follow the DC "
    "dispatch")
{
  // The loop b1-b2-b3 with a controllable PST on l12 capped at 60 MW.
  // Block 1 dispatch (DC): d2 = 150, g2 = 50 at b3, g1 = 100 at b1, so
  // f12 = 60 (the PST holds the cap), f13 = 40 and f32 = 90.  The AC
  // point the check solves (with the solved angle α on l12) must carry
  // the same active flows up to the series losses; with α ignored
  // (shift 0, the controllable-PST default of `acpf::line_branch`) the
  // loop would split the flow by impedance instead.
  const auto pst = run(json({
      .opts = R"(, "ac_check": "report", "kirchhoff_mode": "node_angle")",
      .l12 = R"("tmax_ab": 60, "tmax_ba": 60, "phase_shift_mode":
               "controllable", "phase_shift_min_deg": -10,
               "phase_shift_max_deg": 10, "phase_shift_cost": 0.01)",
  }));
  REQUIRE(pst.error.empty());
  const double alpha = pst.alpha12[0];
  REQUIRE(std::abs(alpha) > 0.1);
  REQUIRE(pst.flow12[0] == doctest::Approx(60.0).epsilon(1e-6));

  // The same network and injections by hand, l12 shifted by α.
  auto net = hand(150.0, 60.0, 50.0);
  net.branches[0].shift = alpha * std::numbers::pi / 180.0;
  const auto ac = acpf::solve(net, {.tolerance = 1e-10});
  REQUIRE(ac.converged);

  // The AC check solved exactly this point (it used α).
  for (std::size_t i = 0; i < 3; ++i) {
    CHECK(pst.blk[0].v[i] == doctest::Approx(std::abs(ac.v[i])).epsilon(1e-6));
    CHECK(pst.blk[0].th[i] == doctest::Approx(std::arg(ac.v[i])).epsilon(1e-6));
  }

  // AC active flows [MW] = DC flows up to the losses (a few MW here).
  const double p12 = ac.s_from[0].real();
  const double p23 = ac.s_from[1].real();
  const double p13 = ac.s_from[2].real();
  const double losses =
      ac.loss[0].real() + ac.loss[1].real() + ac.loss[2].real();
  CHECK(losses < 5.0);
  CHECK(std::abs(p12 - 60.0) <= losses + 0.5);
  CHECK(std::abs(p13 - 40.0) <= losses + 0.5);
  CHECK(std::abs(p23 + 90.0) <= losses + 0.5);

  // Without the angle the loop splits by impedance: l12 is far from the
  // dispatch (the bug this guards: a controllable PST solved at 0).
  net.branches[0].shift = 0.0;
  const auto no_shift = acpf::solve(net, {.tolerance = 1e-10});
  REQUIRE(no_shift.converged);
  CHECK(std::abs(no_shift.s_from[0].real() - 60.0) > 5.0);
}

TEST_CASE("AC check: Q limits, overloads, voltage limits")  // NOLINT
{
  SUBCASE("a tight qmax switches g2's bus to PQ")
  {
    // precondition: g2 needs more than 3 MVAr at 1.0 p.u.
    const auto h = acpf::solve(hand(150.0, 60.0, 50.0), {.tolerance = 1e-10});
    REQUIRE(h.converged);
    const double qg2 = h.s_bus[2].imag();
    REQUIRE(qg2 > 3.0);
    const auto r = run(json({
        .opts = R"(, "ac_check": "report")",
        .g2 = R"("pmin": 50, "pmax": 50, "qmin": -3, "qmax": 3)",
    }));
    REQUIRE(r.error.empty());
    CHECK(r.stats.q_limit_blocks >= 1);
    CHECK(r.blk[0].v[2] < 1.0 - 1e-4);
    const auto units = read_file(r.dir / "ac_check_units_s0_p0.csv");
    CHECK(units.find("g2,b3,q_mvar,3.0") != std::string::npos);
    SUBCASE("not enforced: the set-point holds")
    {
      const auto nq = run(json({
          .opts = R"(, "ac_check": "report", "ac_check_q_limits": false)",
          .g2 = R"("pmin": 50, "pmax": 50, "qmin": -3, "qmax": 3)",
      }));
      CHECK(nq.stats.q_limit_blocks == 0);
      CHECK(nq.blk[0].v[2] == doctest::Approx(1.0));
    }
  }
  SUBCASE("smax capability circle when qmin / qmax are unset")
  {
    // √(50.1² − 50²) ≈ 3.16 MVAr < the needed Q
    const auto r = run(json({
        .opts = R"(, "ac_check": "report")",
        .g2 = R"("pmin": 50, "pmax": 50, "smax": 50.1)",
    }));
    REQUIRE(r.error.empty());
    CHECK(r.stats.q_limit_blocks >= 1);
  }
  SUBCASE("Line.smax below the AC flow is an MVA overload")
  {
    const auto r = run(json({
        .opts = R"(, "ac_check": "report")",
        .l12 = R"("tmax_ab": 300, "tmax_ba": 300, "smax": 60)",
    }));
    REQUIRE(r.error.empty());
    CHECK(r.stats.overload_blocks == 2);
    const auto lines = read_file(r.dir / "ac_check_lines_s0_p0.csv");
    CHECK(lines.find("l12") != std::string::npos);
    CHECK(lines.find(",0,") != std::string::npos);  // not from tmax
  }
  SUBCASE("without smax the active limit is the flagged fallback")
  {
    const auto r = run(json({
        .opts = R"(, "ac_check": "report")",
        .l12 = R"("tmax_ab": 75, "tmax_ba": 75)",
    }));
    REQUIRE(r.error.empty());
    // DC: f12 ≈ 71 MW ≤ 75 in block 1; AC adds Q: S > 75
    CHECK(r.flow12[0] <= 75.0 + 1e-6);
    CHECK(r.stats.overload_blocks >= 1);
    const auto blocks = read_file(r.dir / "ac_check_blocks_s0_p0.csv");
    CHECK(blocks.find("l12") != std::string::npos);
  }
  SUBCASE("a bus below its vmin_pu is a voltage breach")
  {
    const auto r = run(json({
        .opts = R"(, "ac_check": "report")",
        .b2 = R"(, "vmax_pu": 0.95)",
    }));
    REQUIRE(r.error.empty());
    REQUIRE(r.blk[0].v[1] > 0.95);
    CHECK(r.stats.voltage_blocks >= 1);
  }
}

TEST_CASE("AC check: switched shunts, line status, islands")  // NOLINT
{
  const auto base = run(json({.opts = R"(, "ac_check": "report")"}));
  REQUIRE(base.error.empty());
  SUBCASE("a switched bank with a band raises the bus voltage")
  {
    const double v0 = base.blk[0].v[1];
    const auto r = run(json({
        .opts = R"(, "ac_check": "report")",
        .extra = std::format(R"(,
    "capacitor_array": [
      {{"uid": 1, "name": "c2", "bus": 2, "q_step": 5, "capacity": 40,
        "switched": true, "vmin_pu": {}, "vmax_pu": 1.1}}
    ])",
                             v0 + 0.005),
    }));
    REQUIRE(r.error.empty());
    CHECK(r.blk[0].v[1] >= v0 + 0.005 - 1e-9);
    CHECK(r.blk[0].v[1] < v0 + 0.05);
    SUBCASE("shunt control off: no steps")
    {
      const auto off = run(json({
          .opts = R"(, "ac_check": "report", "ac_check_shunt_control": false)",
          .extra = std::format(R"(,
    "capacitor_array": [
      {{"uid": 1, "name": "c2", "bus": 2, "q_step": -5, "capacity": 40,
        "switched": false}}
    ])"),
      }));
      // a fixed reactor bank: all 8 steps absorb, |V| drops
      CHECK(off.blk[0].v[1] < v0 - 1e-4);
    }
  }
  SUBCASE("a continuous bank holds the band edge")
  {
    const double v0 = base.blk[0].v[1];
    const auto bank = [&](double vmin, std::string_view dispatch)
    {
      return run(json({
          .opts = std::format(
              R"(, "ac_check": "report", "ac_check_shunt_dispatch": "{}")",
              dispatch),
          .extra = std::format(R"(,
    "capacitor_array": [
      {{"uid": 1, "name": "c2", "bus": 2, "q_step": 5, "capacity": 40,
        "switched": true, "integer_steps": false, "vmin_pu": {},
        "vmax_pu": 1.1}}
    ])",
                               vmin),
      }));
    };
    const auto r = bank(v0 + 0.005, "auto");
    REQUIRE(r.error.empty());
    CHECK(r.stats.converged == 2);
    // held at vmin exactly, not one 5 MVAr step above it
    CHECK(r.blk[0].v[1] == doctest::Approx(v0 + 0.005).epsilon(1e-7));
    const auto csv = read_file(r.dir / "ac_check_shunts_s0_p0.csv");
    REQUIRE(csv.find("1,1,1,c2,b2,continuous,") != std::string::npos);
    const auto q_of = [](const std::string& text, std::string_view key)
    {
      const auto at = text.find(key);
      REQUIRE(at != std::string::npos);
      const auto from = at + key.size();
      return std::stod(text.substr(from, text.find(',', from) - from));
    };
    const double q = q_of(csv, "1,1,1,c2,b2,continuous,");
    CHECK(q > 0.0);
    CHECK(q < 40.0);
    // the old stepped dispatch: a whole step, above vmin
    const auto st = bank(v0 + 0.005, "steps");
    REQUIRE(st.error.empty());
    CHECK(st.blk[0].v[1] > v0 + 0.005 + 1e-6);
    const auto st_csv = read_file(st.dir / "ac_check_shunts_s0_p0.csv");
    CHECK(st_csv.find(",c2,b2,steps,") != std::string::npos);
    // an unreachable band: the bank saturates at 40·|V|² and |V| stays
    // below vmin
    const auto sat = bank(v0 + 0.5, "auto");
    REQUIRE(sat.error.empty());
    CHECK(sat.blk[0].v[1] < v0 + 0.5);
    const auto sat_csv = read_file(sat.dir / "ac_check_shunts_s0_p0.csv");
    const double qs = q_of(sat_csv, "1,1,1,c2,b2,continuous,");
    // the CSV keeps 3 decimals
    CHECK(std::abs(qs - (40.0 * sat.blk[0].v[1] * sat.blk[0].v[1])) < 1e-3);
    // a bus above the band: the bank backs off to 0
    const auto idle = bank(v0 - 0.05, "auto");
    REQUIRE(idle.error.empty());
    CHECK(idle.blk[0].v[1] == doctest::Approx(v0).epsilon(1e-7));
    const auto idle_csv = read_file(idle.dir / "ac_check_shunts_s0_p0.csv");
    CHECK(q_of(idle_csv, "1,1,1,c2,b2,continuous,")
          == doctest::Approx(0.0).epsilon(1e-9));
    ModelOptions bad;
    bad.ac_check_shunt_dispatch = "svc";
    CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(bad),
                    std::invalid_argument);
  }
  SUBCASE("a line out of service in block 2")
  {
    const auto r = run(json({
        .opts = R"(, "ac_check": "report")",
        .l23 = R"(, "in_service": [[1, 0]])",
    }));
    REQUIRE(r.error.empty());
    CHECK(r.stats.converged == 2);
    CHECK(r.blk[0].v[1] == doctest::Approx(base.blk[0].v[1]));
    CHECK(r.blk[1].v[1] != doctest::Approx(base.blk[1].v[1]));
  }
  SUBCASE("a DC link between two AC islands")
  {
    // b4 / b5: a second island fed by a DC link (no reactance) from b3;
    // its slack is the PV bus b5 (no reference_theta there)
    const auto r = run(json({
        .opts = R"(, "ac_check": "report")",
        .more_buses = R"(,
      {"uid": 4, "name": "b4", "voltage": 220},
      {"uid": 5, "name": "b5", "voltage": 220})",
        .more_gens = R"(,
      {"uid": 3, "name": "g5", "bus": 5, "gcost": 30, "pmax": 100,
       "vset": 1.01})",
        .more_lines = R"(,
      {"uid": 4, "name": "dc34", "bus_a": 3, "bus_b": 4,
       "tmax_ab": 100, "tmax_ba": 100},
      {"uid": 5, "name": "l45", "bus_a": 4, "bus_b": 5, "voltage": 220,
       "resistance": 5, "reactance": 40})",
        .more_demands = R"(,
      {"uid": 2, "name": "d4", "bus": 4, "lmax": [[30, 30]],
       "power_factor": 0.95})",
    }));
    REQUIRE(r.error.empty());
    CHECK(r.stats.converged == 2);
    CHECK(r.blk[0].v[4] == doctest::Approx(1.01));
    CHECK(r.blk[0].th[4] == doctest::Approx(0.0));  // the island's slack
    CHECK(r.blk[0].v[3] < 1.01);
    CHECK(r.blk[0].v[2] == doctest::Approx(1.0));
  }
}

TEST_CASE("AC check: derate re-solves until the MVA rating holds")  // NOLINT
{
  // g2 free (20 $/MWh): the DC optimum loads l12 with ≈ 107 MW
  Case c {
      .opts = R"(, "ac_check": "report")",
      .g2 = R"("pmin": 0, "pmax": 200, "qmin": -80, "qmax": 80)",
      .l12 = R"("tmax_ab": 300, "tmax_ba": 300, "smax": 100)",
  };
  const auto rep = run(json(c));
  REQUIRE(rep.error.empty());
  CHECK(rep.flow12[0] > 100.0);
  CHECK(rep.stats.overload_blocks >= 1);
  c.opts = R"(, "ac_check": "derate", "ac_check_iterations": 30)";
  const auto der = run(json(c));
  REQUIRE(der.error.empty());
  CHECK(der.stats.resolves >= 1);
  CHECK(der.stats.derate_converged);
  CHECK_FALSE(der.stats.derate_rolled_back);
  CHECK(der.flow12[0] < 100.0);
  CHECK(der.blk[0].s12 <= 100.0 * 1.01);
  CHECK(der.obj > rep.obj);  // g2 runs, and the AC losses are served
  CHECK(der.stats.loss_dc_mwh == doctest::Approx(0.0));
}

TEST_CASE("AC check: a solution below the voltage floor is rejected")  // NOLINT
{
  // the same overloaded case: the floor 0 run accepts every solution;
  // a floor above b2's |V| makes each Newton solution a low-voltage
  // branch, so every start is rejected and the block is AC-unsolvable
  Case c {
      .opts = R"(, "ac_check": "report", "ac_check_vmin_floor": 0)",
      .g2 = R"("pmin": 0, "pmax": 200, "qmin": -80, "qmax": 80)",
      .l12 = R"("tmax_ab": 300, "tmax_ba": 300, "smax": 100)",
  };
  const auto off = run(json(c));
  REQUIRE(off.error.empty());
  CHECK(off.stats.converged == 2);
  CHECK(off.stats.low_voltage_rejects == 0);
  REQUIRE(off.blk[0].v[1] > 0.7);  // the default floor keeps it
  REQUIRE(off.blk[0].v[1] < 0.995);
  REQUIRE(off.blk[1].v[1] < 0.995);

  c.opts = R"(, "ac_check": "report")";
  const auto def = run(json(c));
  REQUIRE(def.error.empty());
  CHECK(def.stats.converged == 2);
  CHECK(def.stats.low_voltage_rejects == 0);
  CHECK(def.blk[0].v[1] == doctest::Approx(off.blk[0].v[1]));

  c.opts = R"(, "ac_check": "report", "ac_check_vmin_floor": 0.995)";
  const auto hi = run(json(c));
  REQUIRE(hi.error.empty());
  CHECK(hi.stats.converged == 0);
  CHECK(hi.stats.low_voltage_rejects >= 2);
  CHECK(hi.blk[0].v[1] == doctest::Approx(-1.0));  // no output
  CHECK(hi.blk[1].v[1] == doctest::Approx(-1.0));

  SUBCASE("a rejected block never feeds the derate")
  {
    c.opts = R"(, "ac_check": "derate", "ac_check_iterations": 30,
        "ac_check_vmin_floor": 0.995)";
    const auto der = run(json(c));
    REQUIRE(der.error.empty());
    CHECK(der.stats.converged == 0);
    // the first re-solve still runs, on an unchanged LP
    CHECK(der.obj == doctest::Approx(off.obj));
    CHECK(der.flow12[0] == doctest::Approx(off.flow12[0]));
  }
}

TEST_CASE("AC check: derate damping and the iteration limit")  // NOLINT
{
  Case c {
      .opts = R"(, "ac_check": "derate", "ac_check_iterations": 30,
          "ac_check_derate_damping": 1.0)",
      .g2 = R"("pmin": 0, "pmax": 200, "qmin": -80, "qmax": 80)",
      .l12 = R"("tmax_ab": 300, "tmax_ba": 300, "smax": 100)",
  };
  const auto full = run(json(c));
  REQUIRE(full.error.empty());
  CHECK(full.stats.derate_converged);
  c.opts = R"(, "ac_check": "derate", "ac_check_iterations": 30,
      "ac_check_derate_damping": 0.25)";
  const auto damped = run(json(c));
  REQUIRE(damped.error.empty());
  CHECK(damped.stats.derate_converged);
  CHECK(damped.stats.resolves >= full.stats.resolves);
  // the same fixed point
  CHECK(damped.flow12[0] == doctest::Approx(full.flow12[0]).epsilon(1e-2));
  // one re-solve only: stopped at the limit, the last solved plan kept
  c.opts = R"(, "ac_check": "derate", "ac_check_iterations": 1)";
  const auto one = run(json(c));
  REQUIRE(one.error.empty());
  CHECK(one.stats.resolves == 1);
  CHECK_FALSE(one.stats.derate_converged);
  CHECK(one.stats.blocks == 2);
  CHECK(one.stats.converged == 2);
}

TEST_CASE("AC check: an AC-infeasible block is diagnosed")  // NOLINT
{
  // 5000 MVAr at b2 through 40 Ω lines at 220 kV: no AC solution
  const auto r = run(json({
      .opts = R"(, "ac_check": "report")",
      .more_demands = R"(,
      {"uid": 2, "name": "dq", "bus": 2, "lmax": [[1, 1]],
       "qload": [[5000, 0]]})",
  }));
  REQUIRE(r.error.empty());
  CHECK(r.stats.blocks == 2);
  CHECK(r.stats.converged == 1);  // block 2 has no extra Q
  CHECK(r.blk[0].v[1] == doctest::Approx(-1.0));  // no output
  CHECK(r.blk[1].v[1] > 0.9);
  const auto blocks = read_file(r.dir / "ac_check_blocks_s0_p0.csv");
  CHECK(blocks.find("mismatch,mismatch_bus") != std::string::npos);
  // block 1: not converged, a mismatch bus named
  const auto row = blocks.find("\n1,1,1,0,");
  REQUIRE(row != std::string::npos);
  const auto eol = blocks.find('\n', row + 1);
  const auto line = blocks.substr(row + 1, eol - row - 1);
  CHECK((line.ends_with(",b2") || line.ends_with(",b1")
         || line.ends_with(",b3")));
}

TEST_CASE("AC check: LP loss secant vs AC losses under derate")  // NOLINT
{
  // LP losses on, loss_segments pinned to 1: one secant segment over
  // ±tmax (300 MW) overstates the R·f²/V² loss at ~100 MW flows; more
  // segments close the gap.  The derate booking (AC − DC, negative
  // here) must not inflate the LP's own losses.
  Case c {
      .opts = R"(, "line_losses_mode": "piecewise", "loss_segments": 1,
      "ac_check": "report")",
      .g2 = R"("pmin": 0, "pmax": 200, "qmin": -80, "qmax": 80)",
      .l12 = R"("tmax_ab": 300, "tmax_ba": 300, "smax": 100)",
      .losses = true,
  };
  const auto one = run(json(c));
  REQUIRE(one.error.empty());
  CHECK(one.stats.loss_dc_mwh > 1.5 * one.stats.loss_ac_mwh);
  c.opts = R"(, "line_losses_mode": "piecewise", "loss_segments": 16,
      "ac_check": "report")";
  const auto many = run(json(c));
  REQUIRE(many.error.empty());
  CHECK(many.stats.loss_dc_mwh < one.stats.loss_dc_mwh);
  // closer to AC (which also carries the Q-flow I²R loss DC cannot see)
  CHECK(std::abs(many.stats.loss_dc_mwh - many.stats.loss_ac_mwh)
        < std::abs(one.stats.loss_dc_mwh - one.stats.loss_ac_mwh));
  c.opts = R"(, "line_losses_mode": "piecewise", "loss_segments": 1,
      "ac_check": "derate", "ac_check_iterations": 30)";
  const auto der = run(json(c));
  REQUIRE(der.error.empty());
  CHECK(der.stats.derate_converged);
  CHECK(der.stats.loss_dc_mwh <= one.stats.loss_dc_mwh * 1.05);
  CHECK(der.stats.loss_ac_mwh
        == doctest::Approx(one.stats.loss_ac_mwh).epsilon(0.25));
  // tangent loss factors reach the same AC point
  c.opts = R"(, "line_losses_mode": "piecewise", "loss_segments": 1,
      "ac_check": "derate", "ac_check_iterations": 30,
      "ac_check_loss_update": "tangent")";
  const auto tan = run(json(c));
  REQUIRE(tan.error.empty());
  CHECK(tan.stats.derate_converged);
  CHECK(tan.stats.loss_ac_mwh
        == doctest::Approx(der.stats.loss_ac_mwh).epsilon(0.05));
  CHECK(tan.flow12[0] == doctest::Approx(der.flow12[0]).epsilon(0.05));
  // and without LP losses (a signed flow column)
  c.losses = false;
  c.opts = R"(, "ac_check": "derate", "ac_check_iterations": 30,
      "ac_check_loss_update": "tangent")";
  const auto tan0 = run(json(c));
  REQUIRE(tan0.error.empty());
  CHECK(tan0.stats.derate_converged);
  // the booking is the whole loss then: never below 0 (no phantom
  // generation), so no cheaper than the lossless LP
  c.opts = R"(, "ac_check": "report")";
  const auto lossless = run(json(c));
  REQUIRE(lossless.error.empty());
  CHECK(tan0.obj >= lossless.obj - 1e-6);
  // the AC-point loss factors (V²-corrected): the same fixed point,
  // with and without LP losses
  for (const bool lp_losses : {true, false}) {
    CAPTURE(lp_losses);
    c.losses = lp_losses;
    c.opts = std::format(
        R"({}, "ac_check": "derate", "ac_check_iterations": 30,
        "ac_check_loss_update": "loss_factors")",
        lp_losses ? R"(, "line_losses_mode": "piecewise")" : "");
    const auto lf = run(json(c));
    REQUIRE(lf.error.empty());
    CHECK(lf.stats.derate_converged);
    CHECK(lf.stats.converged == 2);
    CHECK(lf.stats.loss_ac_mwh
          == doctest::Approx(tan.stats.loss_ac_mwh).epsilon(0.05));
    CHECK(lf.flow12[0] == doctest::Approx(tan.flow12[0]).epsilon(0.05));
    CHECK(lf.obj == doctest::Approx(tan.obj).epsilon(0.02));
    CHECK(lf.obj >= lossless.obj - 1e-6);
  }
  ModelOptions bad;
  bad.ac_check_loss_update = "quadratic";
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(bad),
                  std::invalid_argument);
}

TEST_CASE("AC check: linear voltage rows")  // NOLINT
{
  // extra reactive load at b2 (vmin 0.9) pulls |V2| below its band at
  // the DC dispatch; the voltage rows (∂|V|/∂P of the AC point) make
  // the LP move generation / shed load until the AC |V2| recovers
  Case c {
      .g2 = R"("pmin": 0, "pmax": 200, "qmin": -80, "qmax": 80)",
      .more_demands = R"(,
      {"uid": 2, "name": "dq", "bus": 2, "lmax": [[1, 1]],
       "qload": [[200, 200]]})",
  };
  c.opts = R"(, "ac_check": "derate", "ac_check_iterations": 10)";
  const auto base = run(json(c));
  REQUIRE(base.error.empty());
  REQUIRE(base.stats.converged == 2);
  CHECK(base.stats.voltage_rows == 0);
  c.opts = R"(, "ac_check": "derate", "ac_check_iterations": 10,
      "ac_check_voltage_rows": true)";
  const auto vr = run(json(c));
  REQUIRE(vr.error.empty());
  MESSAGE(
      std::format("|V2| {:.4f} -> {:.4f} with {} voltage row(s), obj "
                  "{:.1f} -> {:.1f}",
                  base.blk[0].v[1],
                  vr.blk[0].v[1],
                  vr.stats.voltage_rows,
                  base.obj,
                  vr.obj));
  REQUIRE(base.blk[0].v[1] < 0.9);
  CHECK(vr.stats.voltage_rows > 0);
  CHECK(vr.stats.converged == 2);
  CHECK(vr.blk[0].v[1] > base.blk[0].v[1]);
  CHECK(vr.blk[0].v[1] > 0.9 - 5e-3);
  CHECK(vr.obj >= base.obj);  // a tightening
  SUBCASE("soft rows: a cheap deficit is taken and reported")
  {
    c.opts = R"(, "ac_check": "derate", "ac_check_iterations": 10,
        "ac_check_voltage_rows": true, "ac_check_voltage_row_cost": 1)";
    const auto soft = run(json(c));
    REQUIRE(soft.error.empty());
    CHECK(soft.stats.voltage_rows > 0);
    CHECK(soft.stats.voltage_deficit > 1e-3);
    CHECK_FALSE(soft.stats.derate_converged);  // still out of band
    CHECK(soft.obj < vr.obj);  // cheaper than closing it
  }
  SUBCASE("soft rows: an expensive deficit closes like the hard row")
  {
    c.opts = R"(, "ac_check": "derate", "ac_check_iterations": 10,
        "ac_check_voltage_rows": true, "ac_check_voltage_row_cost": 1e8)";
    const auto stiff = run(json(c));
    REQUIRE(stiff.error.empty());
    CHECK(stiff.stats.voltage_deficit < 1e-6);
    CHECK(stiff.blk[0].v[1] > 0.9 - 5e-3);
    CHECK(stiff.obj == doctest::Approx(vr.obj).epsilon(1e-3));
  }
  SUBCASE("trust region: smaller steps reach the same band")
  {
    c.opts = R"(, "ac_check": "derate", "ac_check_iterations": 20,
        "ac_check_voltage_rows": true,
        "ac_check_voltage_trust_region": 0.01)";
    const auto tr = run(json(c));
    REQUIRE(tr.error.empty());
    MESSAGE(std::format("trust region 0.01: |V2| {:.4f}, {} re-solve(s)",
                        tr.blk[0].v[1],
                        tr.stats.resolves));
    CHECK(tr.stats.voltage_rows > 0);
    CHECK(tr.stats.converged == 2);
    CHECK(tr.blk[0].v[1] > base.blk[0].v[1]);
    CHECK(tr.blk[0].v[1] > 0.9 - 5e-3);
    CHECK(tr.stats.resolves >= vr.stats.resolves);
  }
  ModelOptions bad;
  bad.ac_check_voltage_row_cost = -1.0;
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(bad),
                  std::invalid_argument);
  ModelOptions bad_tr;
  bad_tr.ac_check_voltage_trust_region = -0.1;
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(bad_tr),
                  std::invalid_argument);
}

TEST_CASE("AC check: derate strategies with an expandable line")  // NOLINT
{
  // l12 built at 60 MW, expandable in 10 MW modules (cheap): the DC plan
  // builds it to its DC flow, the AC reactive flow overloads it
  Case c {
      .g2 = R"("pmin": 0, "pmax": 200, "qmin": -80, "qmax": 80)",
      .l12 = R"("tmax_ab": 300, "tmax_ba": 300, "capacity": 60,
          "expcap": 10, "expmod": 10, "annual_capcost": 1)",
  };
  // `free` oscillates between expansion levels here: it must stop
  // cleanly at the limit; the other strategies converge
  for (const std::string_view strategy :
       {"free", "freeze", "monotone", "capacity_cuts"})
  {
    CAPTURE(strategy);
    c.opts = std::format(
        R"(, "ac_check": "derate", "ac_check_iterations": 30,
        "ac_check_derate_strategy": "{}", "ac_check_derate_freeze_after": 1)",
        strategy);
    const auto r = run(json(c));
    REQUIRE(r.error.empty());
    CHECK(r.stats.resolves >= 1);
    CHECK(r.stats.converged == 2);
    CHECK_FALSE(r.stats.derate_rolled_back);
    if (strategy == "free") {
      CHECK(r.stats.resolves == 30);
      CHECK(r.stats.derate_gap > 0.1);
    } else {
      CHECK(r.stats.derate_converged);
      CHECK(r.stats.derate_gap < 0.1);
      CHECK(r.stats.resolves < 30);
    }
    if (strategy != "capacity_cuts") {
      CHECK(r.stats.capacity_cuts == 0);
    }
  }
  // the first-order MVA row on the capacity (prices the upgrade): the
  // same AC-feasible fixed point as the constant derating
  for (const std::string_view strategy : {"monotone", "capacity_cuts"}) {
    CAPTURE(strategy);
    c.opts = std::format(
        R"(, "ac_check": "derate", "ac_check_iterations": 30,
        "ac_check_derate_strategy": "{}")",
        strategy);
    const auto base = run(json(c));
    c.opts = std::format(
        R"(, "ac_check": "derate", "ac_check_iterations": 30,
        "ac_check_derate_strategy": "{}", "ac_check_mva_update": "tangent")",
        strategy);
    const auto tan = run(json(c));
    REQUIRE(base.error.empty());
    REQUIRE(tan.error.empty());
    CHECK(tan.stats.derate_converged);
    CHECK(tan.stats.converged == 2);
    CHECK_FALSE(tan.stats.derate_rolled_back);
    CHECK(tan.blk[0].s12 == doctest::Approx(base.blk[0].s12).epsilon(0.05));
    CHECK(tan.obj == doctest::Approx(base.obj).epsilon(0.05));
  }
  ModelOptions bad_mva;
  bad_mva.ac_check_mva_update = "polygon";
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(bad_mva),
                  std::invalid_argument);
  ModelOptions bad;
  bad.ac_check_derate_strategy = "sometimes";
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(bad),
                  std::invalid_argument);
  ModelOptions neg;
  neg.ac_check_derate_freeze_after = -1;
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(neg),
                  std::invalid_argument);
}

TEST_CASE("AC check: investment re-optimization on a MIP")  // NOLINT
{
  // l12 expandable in integer 10 MW modules: the DC plan builds it to
  // its DC flow, the AC reactive flow overloads it.  After the first
  // derate re-solve the post-MIP polish fixes the plan (post-fix
  // contract); `ac_check_reoptimize_investment` releases it each
  // iteration so the MIP can add modules for the derated capacity.
  Case c {
      .g2 = R"("pmin": 0, "pmax": 200, "qmin": -80, "qmax": 80)",
      .l12 = R"("tmax_ab": 300, "tmax_ba": 300, "capacity": 60,
          "expcap": 10, "expmod": 10, "annual_capcost": 1,
          "integer_expmod": true)",
  };
  const auto opts = [](bool reopt, int cap)
  {
    return std::format(
        R"(, "ac_check": "derate", "ac_check_iterations": 30,
        "ac_check_derate_strategy": "free",
        "ac_check_reoptimize_investment": {},
        "ac_check_max_mip_resolves": {})",
        reopt ? "true" : "false",
        cap);
  };
  c.opts = opts(false, 10);
  const auto frozen = run(json(c));
  REQUIRE(frozen.error.empty());
  CHECK(frozen.stats.mip_resolves == 0);
  c.opts = opts(true, 10);
  const auto reopt = run(json(c));
  REQUIRE(reopt.error.empty());
  MESSAGE(std::format(
      "frozen: obj {:.2f}, {} re-solve(s), gap {:.3g}; reopt: obj {:.2f}, "
      "{} re-solve(s), {} MIP re-solve(s), gap {:.3g}",
      frozen.obj,
      frozen.stats.resolves,
      frozen.stats.derate_gap,
      reopt.obj,
      reopt.stats.resolves,
      reopt.stats.mip_resolves,
      reopt.stats.derate_gap));
  CHECK(reopt.stats.converged == 2);
  if (reopt.stats.resolves >= 2) {
    CHECK(reopt.stats.mip_resolves >= 1);
  }
  CHECK(reopt.stats.mip_resolves <= 10);
  // the cap holds
  c.opts = opts(true, 1);
  const auto capped = run(json(c));
  REQUIRE(capped.error.empty());
  CHECK(capped.stats.mip_resolves <= 1);
  // `freeze` keeps its fixed investment: the option is ignored
  c.opts = R"(, "ac_check": "derate", "ac_check_iterations": 10,
      "ac_check_derate_strategy": "freeze",
      "ac_check_reoptimize_investment": true)";
  const auto fr = run(json(c));
  REQUIRE(fr.error.empty());
  CHECK(fr.stats.mip_resolves == 0);

  ModelOptions bad;
  bad.ac_check_max_mip_resolves = -1;
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(bad),
                  std::invalid_argument);
}

TEST_CASE("AC check: reactive candidates for an AC-infeasible block")  // NOLINT
{
  // 5000 MVAr at b2 in block 1: no AC solution; the check sizes shunt
  // support at b2 and writes it as Capacitor elements
  const auto r = run(json({
      .opts = R"(, "ac_check": "report", "ac_check_reactive_candidates": true,
          "ac_check_reactive_step": 25)",
      .more_demands = R"(,
      {"uid": 2, "name": "dq", "bus": 2, "lmax": [[1, 1]],
       "qload": [[600, 0]]})",
  }));
  REQUIRE(r.error.empty());
  CHECK(r.stats.converged == 1);
  const auto csv = read_file(r.dir / "ac_check_reactive_s0_p0.csv");
  REQUIRE_FALSE(csv.empty());
  CHECK(csv.find(",b2,") != std::string::npos);
  CHECK(csv.find(",1\n") != std::string::npos);  // made feasible
  const auto js = read_file(r.dir / "ac_check_capacitors_s0_p0.json");
  CHECK(js.find(R"("capacitor_array")") != std::string::npos);
  CHECK(js.find(R"("bus": "b2")") != std::string::npos);
  CHECK(js.find(R"("q_step": 25.000)") != std::string::npos);
  // the default model: a continuous switched bank
  CHECK(js.find(R"("integer_steps": false)") != std::string::npos);
  // the next run with the emitted banks: block 1 is AC-feasible
  const auto lb = js.find('[');
  const auto rb = js.rfind(']');
  REQUIRE(lb != std::string::npos);
  REQUIRE(rb != std::string::npos);
  const auto again = run(json({
      .opts = R"(, "ac_check": "report")",
      .extra = R"(, "capacitor_array": )" + js.substr(lb, rb - lb + 1),
      .more_demands = R"(,
      {"uid": 2, "name": "dq", "bus": 2, "lmax": [[1, 1]],
       "qload": [[600, 0]]})",
  }));
  REQUIRE(again.error.empty());
  CHECK(again.stats.converged == 2);
  // a converged block below its band (b2: vmin_pu 0.9) gets candidates
  // too
  const auto sag = run(json({
      .opts = R"(, "ac_check": "report", "ac_check_reactive_candidates": true)",
      .more_demands = R"(,
      {"uid": 2, "name": "dq", "bus": 2, "lmax": [[1, 1]],
       "qload": [[200, 0]]})",
  }));
  REQUIRE(sag.error.empty());
  CHECK(sag.stats.converged == 2);
  CHECK(sag.blk[0].v[1] < 0.9);
  const auto sag_csv = read_file(sag.dir / "ac_check_reactive_s0_p0.csv");
  CHECK(sag_csv.find(",b2,") != std::string::npos);
  ModelOptions bad;
  bad.ac_check_reactive_step = 0.0;
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(bad),
                  std::invalid_argument);
  bad = {};
  bad.ac_check_reactive_candidate_model = "svc";
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(bad),
                  std::invalid_argument);
  bad = {};
  bad.ac_check_reactive_candidate_cost = -1.0;
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(bad),
                  std::invalid_argument);
}

TEST_CASE("AC check: reactive candidate models and reactors")  // NOLINT
{
  const auto cands = [](std::string_view opts, std::string_view qload)
  {
    return run(json({
        .opts = std::format(
            R"(, "ac_check": "report", "ac_check_reactive_candidates": true,
            "ac_check_reactive_step": 25{})",
            opts),
        .b2 = R"(, "vmax_pu": 1.05)",
        .more_demands = std::format(R"(,
      {{"uid": 2, "name": "dq", "bus": 2, "lmax": [[1, 1]],
       "qload": [[{}, 0]]}})",
                                    qload),
    }));
  };
  SUBCASE("stepped and fixed keep the previous banks")
  {
    const auto st =
        cands(R"(, "ac_check_reactive_candidate_model": "stepped")", "600");
    const auto js = read_file(st.dir / "ac_check_capacitors_s0_p0.json");
    CHECK(js.find(R"("integer_steps": true)") != std::string::npos);
    const auto fx =
        cands(R"(, "ac_check_reactive_candidate_model": "fixed")", "600");
    const auto fjs = read_file(fx.dir / "ac_check_capacitors_s0_p0.json");
    CHECK(fjs.find(R"("switched": false)") != std::string::npos);
  }
  SUBCASE("a cost makes them expansion candidates")
  {
    const auto r =
        cands(R"(, "ac_check_reactive_candidate_cost": 2000)", "600");
    const auto js = read_file(r.dir / "ac_check_capacitors_s0_p0.json");
    CHECK(js.find(R"("capacity": 0, "expcap": )") != std::string::npos);
    CHECK(js.find(R"("annual_capcost": 2000)") != std::string::npos);
  }
  SUBCASE("a PV bus at its Q limit is a candidate site")
  {
    // 250 MVAr drawn at b3: g2 (qmax 80) is held at its limit and |V|
    // at b3 sags; the site is b3 itself, a switched bank
    const auto pv = [](bool on)
    {
      return run(json({
          .opts = std::format(
              R"(, "ac_check": "report", "ac_check_reactive_candidates": true,
              "ac_check_reactive_step": 25,
              "ac_check_reactive_candidates_pv": {})",
              on),
          .b3 = R"(, "vmin_pu": 0.9)",
          .more_demands = R"(,
      {"uid": 2, "name": "dq", "bus": 3, "lmax": [[1, 1]],
       "qload": [[250, 0]]})",
      }));
    };
    const auto on = pv(true);
    REQUIRE(on.error.empty());
    const auto csv = read_file(on.dir / "ac_check_reactive_s0_p0.csv");
    CHECK(csv.find(",b3,") != std::string::npos);
    const auto js = read_file(on.dir / "ac_check_capacitors_s0_p0.json");
    CHECK(js.find(R"("name": "ac_q_b3")") != std::string::npos);
    const auto at = js.find(R"("name": "ac_q_b3")");
    REQUIRE(at != std::string::npos);
    const auto eol = js.find('}', at);
    CHECK(js.substr(at, eol - at).find(R"("switched": true)")
          != std::string::npos);
    // off: the previous search never sizes at the PV bus
    const auto off = pv(false);
    REQUIRE(off.error.empty());
    const auto off_csv = read_file(off.dir / "ac_check_reactive_s0_p0.csv");
    CHECK(off_csv.find(",b3,") == std::string::npos);
  }
  SUBCASE("a bus above its band gets a reactor")
  {
    // 400 MVAr injected at b2 in block 1: |V| above 1.05
    const auto r = cands("", "-400");
    REQUIRE(r.error.empty());
    REQUIRE(r.stats.converged == 2);
    REQUIRE(r.blk[0].v[1] > 1.05);
    const auto csv = read_file(r.dir / "ac_check_reactive_s0_p0.csv");
    CHECK(csv.find(",b2,-") != std::string::npos);
    const auto js = read_file(r.dir / "ac_check_capacitors_s0_p0.json");
    CHECK(js.find(R"("name": "ac_r_b2")") != std::string::npos);
    CHECK(js.find(R"("q_step": -25.000)") != std::string::npos);
    // the next run with the reactor: block 1 back in the band
    const auto lb = js.find('[');
    const auto rb = js.rfind(']');
    REQUIRE(lb != std::string::npos);
    REQUIRE(rb != std::string::npos);
    const auto again = run(json({
        .opts = R"(, "ac_check": "report")",
        .extra = R"(, "capacitor_array": )" + js.substr(lb, rb - lb + 1),
        .b2 = R"(, "vmax_pu": 1.05)",
        .more_demands = R"(,
      {"uid": 2, "name": "dq", "bus": 2, "lmax": [[1, 1]],
       "qload": [[-400, 0]]})",
    }));
    REQUIRE(again.error.empty());
    CHECK(again.blk[0].v[1] <= 1.05 + 1e-6);
  }
}

TEST_CASE("AC check: voltage deficits invest in reactive support")  // NOLINT
{
  // 200 MVAr drawn at b2 (vmin 0.9) and a deficit priced below load
  // shedding: the soft row is left with a deficit; `reactive_invest`
  // builds a switched bank at b2 (its most sensitive bus), cheaper
  // still, and re-solves
  const auto deficit = [](std::string_view more)
  {
    return run(json({
        .opts = std::format(
            R"(, "ac_check": "derate", "ac_check_iterations": 10,
            "ac_check_voltage_rows": true, "ac_check_voltage_row_cost": 1e3{})",
            more),
        .g2 = R"("pmin": 0, "pmax": 200, "qmin": -80, "qmax": 80)",
        .more_demands = R"(,
      {"uid": 2, "name": "dq", "bus": 2, "lmax": [[1, 1]],
       "qload": [[200, 200]]})",
    }));
  };
  const auto off = deficit(R"(, "ac_check_reactive_invest": false)");
  REQUIRE(off.error.empty());
  CHECK(off.stats.reactive_invest == 0);
  CHECK(off.stats.voltage_deficit > 1e-3);  // nothing closes it
  const auto on = deficit(R"(, "ac_check_reactive_invest": true)");
  REQUIRE(on.error.empty());
  MESSAGE(std::format(
      "deficit {:.4f} -> {:.4f} p.u., {} candidate(s), {:.1f} MVAr, |V2| "
      "{:.4f} / {:.4f}, obj {:.1f} -> {:.1f}",
      off.stats.voltage_deficit,
      on.stats.voltage_deficit,
      on.stats.reactive_invest,
      on.stats.reactive_invest_mvar,
      on.blk[0].v[1],
      on.blk[1].v[1],
      off.obj,
      on.obj));
  CHECK(on.stats.reactive_invest >= 1);
  CHECK(on.stats.reactive_invest_mvar > 0.0);
  CHECK(on.stats.voltage_deficit < 1e-6);
  CHECK(on.stats.converged == 2);
  CHECK(on.blk[0].v[1] > 0.9 - 5e-3);
  CHECK(on.blk[1].v[1] > 0.9 - 5e-3);
  CHECK(on.obj < off.obj);  // the bank is cheaper than the deficit
  const auto csv = read_file(on.dir / "ac_check_reactive_invest_s0_p0.csv");
  CHECK(csv.starts_with("name,bus,stage,kind,mvar,new_mvar,annual_cost\n"));
  CHECK(csv.find("ac_qinv_b2_t1,b2,1,capacitor,") != std::string::npos);
  const auto shunts = read_file(on.dir / "ac_check_shunts_s0_p0.csv");
  CHECK(shunts.find("ac_qinv_b2_t1") != std::string::npos);
  SUBCASE("the candidate cost prices the bank")
  {
    const auto dear = deficit(R"(, "ac_check_reactive_invest": true,
        "ac_check_reactive_candidate_cost": 4000)");
    REQUIRE(dear.error.empty());
    CHECK(dear.obj > on.obj);
    CHECK(dear.obj <= off.obj + 1e-6);
  }
  SUBCASE("default: on with ac_check_reoptimize_investment")
  {
    const auto re = deficit(R"(, "ac_check_reoptimize_investment": true)");
    REQUIRE(re.error.empty());
    CHECK(re.stats.reactive_invest >= 1);
    CHECK(re.obj == doctest::Approx(on.obj).epsilon(1e-6));
  }
  SUBCASE("hard rows never invest (no deficit column)")
  {
    const auto hard = run(json({
        .opts = R"(, "ac_check": "derate", "ac_check_iterations": 10,
            "ac_check_voltage_rows": true, "ac_check_reactive_invest": true)",
        .g2 = R"("pmin": 0, "pmax": 200, "qmin": -80, "qmax": 80)",
        .more_demands = R"(,
      {"uid": 2, "name": "dq", "bus": 2, "lmax": [[1, 1]],
       "qload": [[200, 200]]})",
    }));
    REQUIRE(hard.error.empty());
    CHECK(hard.stats.reactive_invest == 0);
  }
}

TEST_CASE("AC check: a rollback never errors")  // NOLINT
{
  // 300 MVAr at b2: the derate re-solve turns infeasible with one-sided
  // soft rows; the rows are two-sided (a priced overshoot) and a
  // rollback restores a solvable LP, with or without reactive investment
  for (const bool inv : {false, true}) {
    const auto r = run(json({
        .opts = std::format(
            R"(, "ac_check": "derate", "ac_check_iterations": 10,
            "ac_check_voltage_rows": true, "ac_check_voltage_row_cost": 1e6,
            "ac_check_reactive_invest": {})",
            inv),
        .g2 = R"("pmin": 0, "pmax": 200, "qmin": -80, "qmax": 80)",
        .more_demands = R"(,
      {"uid": 2, "name": "dq", "bus": 2, "lmax": [[1, 1]],
       "qload": [[300, 300]]})",
    }));
    CAPTURE(inv);
    CHECK(r.error.empty());
    CHECK(r.stats.converged == 2);
  }
}

TEST_CASE("AC check: reactive investment persists across stages")  // NOLINT
{
  // the two-stage Garver case: a bank built in stage 1 is still there in
  // stage 2 (C_2 ≥ C_1), which adds only its increment
  const auto path = std::filesystem::path {GTOPT_TEST_CASES_DIR}
      / "ac_check_garver_qinv" / "ac_check_garver_qinv.json";
  REQUIRE(std::filesystem::exists(path));
  const auto r = run(read_file(path));
  REQUIRE(r.error.empty());
  CHECK(r.stats.converged == 6);
  CHECK(r.stats.reactive_invest_mvar > 0.0);
  std::istringstream csv(
      read_file(r.dir / "ac_check_reactive_invest_s0_p0.csv"));
  std::string line;
  std::getline(csv, line);
  CHECK(line == "name,bus,stage,kind,mvar,new_mvar,annual_cost");
  std::map<std::string, double> installed;
  double added = 0.0;
  int rows = 0;
  while (std::getline(csv, line)) {
    std::vector<std::string> f;
    std::istringstream ls(line);
    for (std::string x; std::getline(ls, x, ',');) {
      f.push_back(x);
    }
    REQUIRE(f.size() == 7);
    const auto bus = f[1] + f[3];
    const double mvar = std::stod(f[4]);
    const double inc = std::stod(f[5]);
    const double before = installed[bus];
    CAPTURE(line);
    CHECK(mvar >= before - 1e-3);  // never retired
    CHECK(inc == doctest::Approx(std::max(mvar - before, 0.0)).epsilon(1e-3));
    installed[bus] = mvar;
    added += inc;
    ++rows;
  }
  CHECK(rows > 0);
  CHECK(added == doctest::Approx(r.stats.reactive_invest_mvar).epsilon(1e-3));
}

TEST_CASE("AC check: reactive_invest option")  // NOLINT
{
  ModelOptions mo;
  CHECK_FALSE(AcCheckConfig::from(mo).reactive_invest);
  mo.ac_check_reoptimize_investment = true;
  CHECK(AcCheckConfig::from(mo).reactive_invest);
  mo.ac_check_reactive_invest = false;
  CHECK_FALSE(AcCheckConfig::from(mo).reactive_invest);
  ModelOptions only;
  only.ac_check_reactive_invest = true;
  CHECK(AcCheckConfig::from(only).reactive_invest);
  ModelOptions merged;
  merged.merge(only);
  CHECK(merged.ac_check_reactive_invest.value_or(false));
}

namespace ac_check_pool_test
{
namespace
{

[[nodiscard]] std::filesystem::path cases_dir()
{
  return std::filesystem::path {GTOPT_TEST_CASES_DIR};
}

/// Everything the AC check writes or changes, for bit-for-bit compares.
struct Snapshot
{
  std::string error {};
  AcCheckStats stats {};
  double obj {0.0};
  std::vector<double> ac;  ///< bus |V|, θ and line loss, MVA per block
  std::vector<double> col_low;  ///< LP bounds (the derates)
  std::vector<double> col_upp;
  std::vector<double> row_low;
  std::vector<double> row_upp;
  std::vector<double> col_sol;
  std::map<std::string, std::string> csv;  ///< ac_check* files, no timings
};

/// A CSV without its timing columns (`seconds`, `max_block_seconds`).
[[nodiscard]] std::string strip_timing(const std::string& text)
{
  std::string out;
  std::vector<bool> drop;
  bool header = true;
  std::size_t pos = 0;
  while (pos <= text.size()) {
    auto eol = text.find('\n', pos);
    if (eol == std::string::npos) {
      eol = text.size();
    }
    const auto line = text.substr(pos, eol - pos);
    pos = eol + 1;
    if (line.empty()) {
      header = true;  // a new section
      out += '\n';
      continue;
    }
    std::vector<std::string> fields;
    std::size_t f = 0;
    while (true) {
      const auto c = line.find(',', f);
      fields.push_back(line.substr(f, c == std::string::npos ? c : c - f));
      if (c == std::string::npos) {
        break;
      }
      f = c + 1;
    }
    if (header) {
      drop.assign(fields.size(), false);
      for (std::size_t i = 0; i < fields.size(); ++i) {
        drop[i] = fields[i].contains("seconds");
      }
      header = false;
    }
    for (std::size_t i = 0; i < fields.size(); ++i) {
      if (i >= drop.size() || !drop[i]) {
        out += fields[i];
        out += ',';
      }
    }
    out += '\n';
  }
  return out;
}

[[nodiscard]] Planning load_case(std::string_view rel)
{
  const auto path = cases_dir() / rel;
  REQUIRE(std::filesystem::exists(path));
  std::ifstream in(path);
  std::stringstream buf;
  buf << in.rdbuf();
  return parse_planning_json(buf.str());
}

[[nodiscard]] Snapshot snap(Planning planning)
{
  Snapshot r;
  const auto dir = gtopt::test::unique_test_dir("ac_check_pool");
  planning.options.output_directory = dir.string();
  // a reproducible LP (one thread, dual simplex): the AC inputs of two
  // runs are then the same bits
  planning.options.solver_options.threads = 1;
  planning.options.solver_options.algorithm = LPAlgo::dual;
  // CPLEX's default opportunistic parallel mode is not reproducible run
  // to run, even on one thread
  planning.options.solver_options.deterministic_parallel = true;
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  REQUIRE(system_lp.linear_interface().resolve().has_value());
  REQUIRE(system_lp.linear_interface().is_optimal());
  SolverOptions resolve_opts {
      .algorithm = LPAlgo::dual,
      .threads = 1,
  };
  resolve_opts.deterministic_parallel = true;
  const auto st = ac_check_refine(system_lp, resolve_opts);
  if (!st) {
    r.error = st.error().message;
    return r;
  }
  r.stats = *st;
  auto&& li = system_lp.linear_interface();
  r.obj = li.get_obj_value();
  const auto ncols = static_cast<int>(li.get_numcols());
  const auto nrows = static_cast<int>(li.get_numrows());
  const auto sol = li.get_col_sol();
  for (int i = 0; i < ncols; ++i) {
    r.col_low.push_back(li.get_col_low()[ColIndex {i}]);
    r.col_upp.push_back(li.get_col_upp()[ColIndex {i}]);
    r.col_sol.push_back(sol[ColIndex {i}]);
  }
  for (int i = 0; i < nrows; ++i) {
    r.row_low.push_back(li.get_row_low()[RowIndex {i}]);
    r.row_upp.push_back(li.get_row_upp()[RowIndex {i}]);
  }
  for (const auto& scenario : simulation_lp.scenarios()) {
    for (const auto& stage : simulation_lp.stages()) {
      for (const auto& block : stage.blocks()) {
        const auto bu = block.uid();
        for (const auto& bus : system_lp.elements<BusLP>()) {
          r.ac.push_back(bus.ac_voltage(scenario, stage, bu).value_or(-1.0));
          r.ac.push_back(bus.ac_angle(scenario, stage, bu).value_or(-9.0));
        }
        for (const auto& line : system_lp.elements<LineLP>()) {
          r.ac.push_back(line.ac_loss(scenario, stage, bu).value_or(-1.0));
          r.ac.push_back(line.ac_mva(scenario, stage, bu).value_or(-1.0));
        }
      }
    }
  }
  for (const auto& e : std::filesystem::directory_iterator(dir)) {
    const auto name = e.path().filename().string();
    if (name.starts_with("ac_check")) {
      std::ifstream in(e.path());
      std::stringstream buf;
      buf << in.rdbuf();
      r.csv[name] = strip_timing(buf.str());
    }
  }
  return r;
}

/// Bit-for-bit equal (NaN == NaN).
[[nodiscard]] bool same(const std::vector<double>& a,
                        const std::vector<double>& b)
{
  return std::ranges::equal(a,
                            b,
                            [](double x, double y)
                            {
                              return std::bit_cast<std::uint64_t>(x)
                                  == std::bit_cast<std::uint64_t>(y);
                            });
}

/// Bit-for-bit equal (`exact`), else within the LP tolerance.  CPLEX
/// is reproducible run to run (deterministic mode, one thread: the CLI
/// gives the same bits every time), but not inside one process: two
/// solves of the same LP there can end a few ulps apart (heap layout),
/// even in `report` mode, and the derate loop's re-solves amplify that
/// to ~1e-7 relative.
/// Bit-for-bit comparisons hold for every solver but CPLEX in-process.
[[nodiscard]] bool bitwise_solver()
{
  return SolverRegistry::instance().default_solver() != "cplex";
}

void check_same(const Snapshot& a,
                const Snapshot& b,
                bool exact = bitwise_solver())
{
  REQUIRE(a.error.empty());
  REQUIRE(b.error.empty());
  CHECK(a.stats.blocks == b.stats.blocks);
  CHECK(a.stats.converged == b.stats.converged);
  if (!exact) {
    CHECK(a.obj == doctest::Approx(b.obj).epsilon(1e-6));
    REQUIRE(a.ac.size() == b.ac.size());
    double d = 0.0;
    for (std::size_t i = 0; i < a.ac.size(); ++i) {
      d = std::max(d, std::abs(a.ac[i] - b.ac[i]));
    }
    CHECK(d < 1e-2);
    return;
  }
  CHECK(a.obj == doctest::Approx(b.obj).epsilon(1e-12));
  CHECK(a.stats.resolves == b.stats.resolves);
  CHECK(a.stats.overload_blocks == b.stats.overload_blocks);
  CHECK(same(a.ac, b.ac));
  CHECK(same(a.col_low, b.col_low));
  CHECK(same(a.col_upp, b.col_upp));
  CHECK(same(a.row_low, b.row_low));
  CHECK(same(a.row_upp, b.row_upp));
  CHECK(same(a.col_sol, b.col_sol));
  REQUIRE(a.csv.size() == b.csv.size());
  for (const auto& [name, text] : a.csv) {
    CAPTURE(name);
    const auto it = b.csv.find(name);
    REQUIRE(it != b.csv.end());
    CHECK(text == it->second);
  }
}

/// The selection test system: b1 (g1, thermal) — l12 — b2 (demand, PV);
/// blocks 1–3 in stage 1 and 4–6 in stage 2, one hour each.
[[nodiscard]] std::string select_json(std::string_view opts)
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "scale_objective": 1,
      "demand_fail_cost": 1000, "ac_check": "report"{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}},
                    {{"uid": 3, "duration": 1}}, {{"uid": 4, "duration": 1}},
                    {{"uid": 5, "duration": 1}}, {{"uid": 6, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 3}},
                    {{"uid": 2, "first_block": 3, "count_block": 3}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ac_select",
    "bus_array": [
      {{"uid": 1, "name": "b1", "voltage": 220, "reference_theta": 0}},
      {{"uid": 2, "name": "b2", "voltage": 220}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 500,
        "vset": 1.0}},
      {{"uid": 2, "name": "pv", "bus": 2, "gcost": 0, "type": "solar",
        "pmax": [[0, 60, 30], [0, 20, 80]]}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d2", "bus": 2,
        "lmax": [[100, 150, 120], [90, 150, 150]]}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "voltage": 220,
        "resistance": 2, "reactance": 20, "tmax_ab": 500, "tmax_ba": 500}}
    ]
  }}
}})",
      opts);
}

/// (stage, block, selector) of `ac_check_selected_blocks_s0_p0.csv`.
[[nodiscard]] std::set<std::tuple<int, int, std::string>> picks(
    const std::filesystem::path& dir)
{
  std::set<std::tuple<int, int, std::string>> out;
  std::ifstream in(dir / "ac_check_selected_blocks_s0_p0.csv");
  std::string line;
  std::getline(in, line);  // header
  while (std::getline(in, line)) {
    std::stringstream ss(line);
    std::string scen;
    std::string stage;
    std::string block;
    std::string sel;
    std::getline(ss, scen, ',');
    std::getline(ss, stage, ',');
    std::getline(ss, block, ',');
    std::getline(ss, sel, ',');
    out.emplace(std::stoi(stage), std::stoi(block), sel);
  }
  return out;
}

struct SelectRun
{
  AcCheckStats stats {};
  std::set<std::tuple<int, int, std::string>> rows;
};

[[nodiscard]] SelectRun run_select(std::string_view opts)
{
  auto planning =
      gtopt::test_json::planning_from_json_strict(select_json(opts));
  const auto dir = gtopt::test::unique_test_dir("ac_check_select");
  planning.options.output_directory = dir.string();
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  REQUIRE(system_lp.linear_interface().resolve().has_value());
  const auto st = ac_check_refine(system_lp, SolverOptions {});
  REQUIRE(st.has_value());
  return {.stats = *st, .rows = picks(dir)};
}

}  // namespace
}  // namespace ac_check_pool_test

using namespace ac_check_pool_test;

TEST_CASE("AC check: block selection options")  // NOLINT
{
  const auto d = AcCheckConfig::from(ModelOptions {});
  CHECK(d.blocks == AcCheckBlocks::selected);
  REQUIRE(d.selectors.size() == 3);
  CHECK(d.selectors[0] == AcBlockSelector::peak_net_demand);
  CHECK(d.selectors[1] == AcBlockSelector::solar_peak);
  CHECK(d.selectors[2] == AcBlockSelector::min_net_demand);
  CHECK(d.selector_names[2] == "night");
  CHECK(d.blocks_per_selector == 1);
  CHECK(d.scope == AcSelectionScope::stage);
  CHECK(d.subset_apply == AcSubsetApply::checked);
  CHECK(d.chunk_mode == AcChunkMode::chunked);
  CHECK(d.chunk_size == 0);
  CHECK(d.warm_start == AcWarmStart::none);
  CHECK(d.threads == 0);
  CHECK(d.vmin_floor == doctest::Approx(0.7));

  ModelOptions mo;
  mo.ac_check_blocks = "all";
  mo.ac_check_block_selectors = "peak_demand, max_flow,night;night hours,uids";
  mo.ac_check_block_hours = "18,19";
  mo.ac_check_block_uids = "3 7";
  mo.ac_check_blocks_per_selector = 2;
  mo.ac_check_selection_scope = "global";
  mo.ac_check_subset_apply = "stage";
  mo.ac_check_chunk_mode = "per_scene";
  mo.ac_check_chunk_size = 8;
  mo.ac_check_warm_start = "auto";
  mo.ac_check_warm_max_iterations = 12;
  mo.ac_check_vmin_floor = 0.0;
  const auto c = AcCheckConfig::from(mo);
  CHECK(c.blocks == AcCheckBlocks::all);
  REQUIRE(c.selectors.size() == 5);  // the repeated `night` once
  CHECK(c.selectors[1] == AcBlockSelector::max_flow);
  CHECK(c.selectors[3] == AcBlockSelector::hours);
  CHECK(c.block_hours == std::vector<int> {18, 19});
  CHECK(c.block_uids == std::vector<int> {3, 7});
  CHECK(c.blocks_per_selector == 2);
  CHECK(c.scope == AcSelectionScope::global);
  CHECK(c.subset_apply == AcSubsetApply::stage);
  CHECK(c.chunk_mode == AcChunkMode::per_scene);
  CHECK(c.chunk_size == 8);
  CHECK(c.warm_start == AcWarmStart::automatic);
  CHECK(c.warm_max_iterations == 12);
  CHECK(c.vmin_floor == doctest::Approx(0.0));
  for (const auto& [name, mode] :
       {std::pair {"none", AcWarmStart::none},
        std::pair {"previous_iteration", AcWarmStart::previous_iteration},
        std::pair {"scenario", AcWarmStart::scenario},
        std::pair {"neighbor_block", AcWarmStart::neighbor_block}})
  {
    ModelOptions w;
    w.ac_check_warm_start = name;
    CHECK(AcCheckConfig::from(w).warm_start == mode);
  }

  const auto bad = [](auto set)
  {
    ModelOptions m;
    set(m);
    CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(m),
                    std::invalid_argument);
  };
  bad([](ModelOptions& m) { m.ac_check_blocks = "some"; });
  bad([](ModelOptions& m) { m.ac_check_block_selectors = "peak,night"; });
  bad([](ModelOptions& m) { m.ac_check_block_selectors = " , "; });
  bad([](ModelOptions& m) { m.ac_check_block_selectors = "hours"; });
  bad([](ModelOptions& m) { m.ac_check_block_selectors = "uids"; });
  bad([](ModelOptions& m) { m.ac_check_block_hours = "24"; });
  bad([](ModelOptions& m) { m.ac_check_block_uids = "3,x"; });
  bad([](ModelOptions& m) { m.ac_check_blocks_per_selector = 0; });
  bad([](ModelOptions& m) { m.ac_check_selection_scope = "phase"; });
  bad([](ModelOptions& m) { m.ac_check_subset_apply = "none"; });
  bad([](ModelOptions& m) { m.ac_check_chunk_mode = "per_stage"; });
  bad([](ModelOptions& m) { m.ac_check_chunk_size = -1; });
  bad([](ModelOptions& m) { m.ac_check_warm_start = "previous"; });
  bad([](ModelOptions& m) { m.ac_check_warm_max_iterations = 0; });
  bad([](ModelOptions& m) { m.ac_check_vmin_floor = -0.1; });
  bad([](ModelOptions& m) { m.ac_check_vmin_floor = 1.0; });

  SUBCASE("JSON round trip")
  {
    const auto j = daw::json::from_json<ModelOptions>(
        R"({"ac_check_blocks": "selected",
            "ac_check_block_selectors": "max_flow,uids",
            "ac_check_block_uids": "2", "ac_check_block_hours": "0,12",
            "ac_check_blocks_per_selector": 3,
            "ac_check_selection_scope": "global",
            "ac_check_subset_apply": "all", "ac_check_chunk_size": 4,
            "ac_check_chunk_mode": "per_block",
            "ac_check_warm_start": "scenario",
            "ac_check_threads": 1})");
    const auto back = daw::json::from_json<ModelOptions>(daw::json::to_json(j));
    CHECK(back.ac_check_blocks.value_or("") == "selected");
    CHECK(back.ac_check_block_selectors.value_or("") == "max_flow,uids");
    CHECK(back.ac_check_block_uids.value_or("") == "2");
    CHECK(back.ac_check_block_hours.value_or("") == "0,12");
    CHECK(back.ac_check_blocks_per_selector.value_or(0) == 3);
    CHECK(back.ac_check_selection_scope.value_or("") == "global");
    CHECK(back.ac_check_subset_apply.value_or("") == "all");
    CHECK(back.ac_check_chunk_size.value_or(-1) == 4);
    CHECK(back.ac_check_chunk_mode.value_or("") == "per_block");
    CHECK(back.ac_check_warm_start.value_or("") == "scenario");
    CHECK(back.ac_check_threads.value_or(-1) == 1);
  }
  SUBCASE("--set")
  {
    Planning p;
    REQUIRE(apply_set_options(
        p,
        {
            "model_options.ac_check_blocks=all",
            "model_options.ac_check_block_selectors=peak_demand,night",
            "model_options.ac_check_block_uids=3",
            "model_options.ac_check_blocks_per_selector=2",
            "model_options.ac_check_threads=4",
            "model_options.ac_check_chunk_size=0",
            "model_options.ac_check_warm_start=previous_iteration",
        }));
    const auto& m = p.options.model_options;
    CHECK(m.ac_check_blocks.value_or("") == "all");
    CHECK(m.ac_check_block_selectors.value_or("") == "peak_demand,night");
    CHECK(m.ac_check_block_uids.value_or("") == "3");
    CHECK(m.ac_check_blocks_per_selector.value_or(0) == 2);
    CHECK(m.ac_check_threads.value_or(0) == 4);
    CHECK(m.ac_check_chunk_size.value_or(-1) == 0);
    CHECK(m.ac_check_warm_start.value_or("") == "previous_iteration");
  }
}

TEST_CASE("AC check: the selectors pick the known blocks")  // NOLINT
{
  // net demand d − pv: stage 1 = 100, 90, 90; stage 2 = 90, 130, 70
  using Row = std::tuple<int, int, std::string>;
  SUBCASE("default: peak_net_demand, solar_peak, night per stage")
  {
    const auto r = run_select("");
    CHECK(r.rows
          == std::set<Row> {
              {1, 1, "peak_net_demand"},
              {1, 2, "solar_peak"},
              {1, 2, "night"},  // 90 tie with b3: the lower uid
              {2, 5, "peak_net_demand"},
              {2, 6, "solar_peak"},
              {2, 6, "night"},
          });
    CHECK(r.stats.blocks == 4);  // b1, b2, b5, b6
    CHECK(r.stats.horizon_blocks == 6);
    CHECK(r.stats.converged == 4);
  }
  SUBCASE("demand, flow and min selectors; ties by uid")
  {
    const auto r = run_select(
        R"(, "ac_check_block_selectors":
              "peak_demand,min_demand,min_net_demand,max_flow")");
    CHECK(r.rows
          == std::set<Row> {
              {1, 2, "peak_demand"},
              {1, 1, "min_demand"},
              {1, 2, "min_net_demand"},
              {1, 1, "max_flow"},
              {2, 5, "peak_demand"},  // 150 tie with b6
              {2, 4, "min_demand"},
              {2, 6, "min_net_demand"},
              {2, 5, "max_flow"},
          });
  }
  SUBCASE("top-k")
  {
    const auto r = run_select(
        R"(, "ac_check_block_selectors": "peak_net_demand",
              "ac_check_blocks_per_selector": 2)");
    CHECK(r.rows
          == std::set<Row> {
              {1, 1, "peak_net_demand"},
              {1, 2, "peak_net_demand"},  // tie with b3
              {2, 5, "peak_net_demand"},
              {2, 4, "peak_net_demand"},
          });
  }
  SUBCASE("global scope")
  {
    const auto r = run_select(R"(, "ac_check_selection_scope": "global")");
    CHECK(r.rows
          == std::set<Row> {
              {2, 5, "peak_net_demand"},
              {2, 6, "solar_peak"},
              {2, 6, "night"},
          });
    CHECK(r.stats.blocks == 2);
  }
  SUBCASE("hours and uids")
  {
    const auto r = run_select(
        R"(, "ac_check_block_selectors": "hours,uids",
              "ac_check_block_hours": "1", "ac_check_block_uids": "3,4")");
    CHECK(r.rows
          == std::set<Row> {
              {1, 2, "hours"},
              {2, 5, "hours"},
              {1, 3, "uids"},
              {2, 4, "uids"},
          });
  }
  SUBCASE("all: no selection file, every block")
  {
    const auto r = run_select(R"(, "ac_check_blocks": "all")");
    CHECK(r.rows.empty());
    CHECK(r.stats.blocks == 6);
    CHECK(r.stats.horizon_blocks == 6);
  }
}

TEST_CASE("AC check: a subset derate reaches the unchecked blocks")  // NOLINT
{
  // only block 2 (load 100) is checked; block 1 (load 150) loads l12
  // over its 100 MVA rating
  Case c {
      .opts = R"(, "ac_check": "derate", "ac_check_iterations": 30,
          "ac_check_block_selectors": "uids", "ac_check_block_uids": "2")",
      .blocks = R"(, "ac_check_blocks": "selected")",
      .g2 = R"("pmin": 0, "pmax": 200, "qmin": -80, "qmax": 80)",
      .l12 = R"("tmax_ab": 300, "tmax_ba": 300, "smax": 100)",
  };
  const auto checked = run(json(c));
  REQUIRE(checked.error.empty());
  CHECK(checked.stats.blocks == 1);
  CHECK(checked.blk[0].v[1] == doctest::Approx(-1.0));  // not checked
  CHECK(checked.flow12[0] > 100.0);  // the subset missed it
  for (const auto* apply : {"stage", "all"}) {
    CAPTURE(apply);
    Case e = c;
    e.opts += std::format(R"(, "ac_check_subset_apply": "{}")", apply);
    const auto ext = run(json(e));
    REQUIRE(ext.error.empty());
    CHECK(ext.flow12[0] < 100.0);  // the tightest derate of block 2
    CHECK(ext.flow12[1] == doctest::Approx(checked.flow12[1]).epsilon(1e-3));
    CHECK(ext.obj >= checked.obj - 1e-6);  // a tightening, never a relaxation
  }
}

TEST_CASE("AC check: the block pool gives the same results")  // NOLINT
{
  for (const auto* rel : {"ac_check_ieee118_tep/ac_check_ieee118_tep.json",
                          "ac_check_garver/ac_check_garver.json"})
  {
    for (const auto* mode : {"report", "derate"}) {
      for (const auto* chunk : {"chunked", "per_scene", "per_block"}) {
        CAPTURE(std::string {rel});
        CAPTURE(std::string {mode});
        CAPTURE(std::string {chunk});
        auto base = load_case(rel);
        auto& mo = base.options.model_options;
        mo.ac_check = mode;
        mo.ac_check_blocks = "all";
        mo.ac_check_iterations = 4;
        mo.ac_check_chunk_mode = chunk;
        mo.ac_check_chunk_size = 2;
        mo.ac_check_warm_start = "auto";
        mo.ac_check_threads = 1;
        const auto seq = snap(base);
        REQUIRE(seq.error.empty());
        CHECK(seq.stats.blocks == 6);
        for (const int threads : {2, 8, 0}) {
          CAPTURE(threads);
          auto p = base;
          p.options.model_options.ac_check_threads = threads;
          // bit-identical on every backend but CPLEX (in-process ulps)
          check_same(seq, snap(p));
        }
      }
    }
  }
}

TEST_CASE("AC check: the automatic chunk size follows the threads")  // NOLINT
{
  auto base = load_case("ac_check_ieee118_tep/ac_check_ieee118_tep.json");
  auto& mo = base.options.model_options;
  mo.ac_check = "report";
  mo.ac_check_blocks = "all";
  mo.ac_check_chunk_mode = "chunked";
  mo.ac_check_warm_start = "neighbor_block";
  mo.ac_check_threads = 1;
  const auto one = snap(base);
  REQUIRE(one.error.empty());
  const int n = one.stats.blocks;
  REQUIRE(n > 0);
  CHECK(one.stats.pool_tasks >= 1);
  CHECK(one.stats.prepare_seconds >= 0.0);
  CHECK(one.stats.pool_seconds > 0.0);
  CHECK(one.stats.block_seconds > 0.0);
  int last = one.stats.pool_tasks;
  for (const int threads : {2, 8, 64}) {
    CAPTURE(threads);
    auto p = base;
    p.options.model_options.ac_check_threads = threads;
    const auto w = snap(p);
    REQUIRE(w.error.empty());
    // more threads: at least as many tasks, never more than the blocks
    CHECK(w.stats.pool_tasks >= last);
    CHECK(w.stats.pool_tasks <= n);
    last = w.stats.pool_tasks;
    CHECK(w.stats.converged == one.stats.converged);
    double d = 0.0;
    REQUIRE(w.ac.size() == one.ac.size());
    for (std::size_t i = 0; i < w.ac.size(); ++i) {
      d = std::max(d, std::abs(w.ac[i] - one.ac[i]));
    }
    CHECK(d < 1e-6);  // other warm-start chains, the same AC points
  }
  // a fixed K is the same task count at any thread count
  mo.ac_check_chunk_size = 2;
  const auto fixed1 = snap(base);
  auto p = base;
  p.options.model_options.ac_check_threads = 8;
  CHECK(snap(p).stats.pool_tasks == fixed1.stats.pool_tasks);
}

TEST_CASE("AC check: a non-converging block in the pool")  // NOLINT
{
  // 5000 MVAr at b2 in stage 1 block 2: that block alone is AC-infeasible
  auto base = load_case("ac_check_garver/ac_check_garver.json");
  base.system.demand_array.push_back(daw::json::from_json<Demand>(
      R"({"uid": 99, "name": "dq", "bus": "b2",
          "lmax": [[1, 1, 1], [1, 1, 1]],
          "qload": [[0, 5000, 0], [0, 0, 0]]})"));
  auto& mo = base.options.model_options;
  mo.ac_check_blocks = "all";
  mo.ac_check_threads = 1;
  mo.ac_check_chunk_mode = "per_scene";
  mo.ac_check_warm_start = "neighbor_block";
  auto clean = load_case("ac_check_garver/ac_check_garver.json");
  clean.options.model_options.ac_check_blocks = "all";
  const auto ref = snap(clean);
  const auto seq = snap(base);
  REQUIRE(seq.error.empty());
  CHECK(seq.stats.blocks == 6);
  CHECK(seq.stats.converged == ref.stats.converged - 1);
  const auto& blocks = seq.csv.at("ac_check_blocks_s0_p0.csv");
  CHECK(blocks.find("\n1,1,2,0,") != std::string::npos);
  for (const int threads : {2, 4, 0}) {
    CAPTURE(threads);
    auto p = base;
    p.options.model_options.ac_check_threads = threads;
    check_same(seq, snap(p));
  }
  // and with the reactive candidates (sized per block in the pool)
  mo.ac_check_reactive_candidates = true;
  const auto rseq = snap(base);
  REQUIRE(rseq.csv.contains("ac_check_reactive_s0_p0.csv"));
  auto p = base;
  p.options.model_options.ac_check_threads = 4;
  check_same(rseq, snap(p));
}

TEST_CASE("AC check: warm starts agree with the flat start")  // NOLINT
{
  const auto max_diff =
      [](const std::vector<double>& a, const std::vector<double>& b)
  {
    REQUIRE(a.size() == b.size());
    double d = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
      d = std::max(d, std::abs(a[i] - b[i]));
    }
    return d;
  };
  for (const auto* rel : {"ac_check_ieee118_tep/ac_check_ieee118_tep.json",
                          "ac_check_garver/ac_check_garver.json"})
  {
    CAPTURE(std::string {rel});
    auto base = load_case(rel);
    auto& mo = base.options.model_options;
    mo.ac_check = "derate";
    mo.ac_check_blocks = "all";
    mo.ac_check_iterations = 6;
    mo.ac_check_threads = 1;
    mo.ac_check_chunk_mode = "per_block";
    mo.ac_check_warm_start = "none";
    const auto cold = snap(base);
    REQUIRE(cold.error.empty());
    CHECK(cold.stats.warm_starts == 0);
    CHECK(cold.stats.checks == cold.stats.resolves + 1);
    struct Variant
    {
      const char* warm;
      const char* chunk;
      int max_it;
    };
    for (const auto& v :
         {
             Variant {
                 .warm = "previous_iteration",
                 .chunk = "per_block",
                 .max_it = 30,
             },
             Variant {
                 .warm = "neighbor_block",
                 .chunk = "per_scene",
                 .max_it = 30,
             },
             Variant {
                 .warm = "auto",
                 .chunk = "chunked",
                 .max_it = 30,
             },
             Variant {
                 .warm = "auto",
                 .chunk = "per_scene",
                 .max_it = 30,
             },
             Variant {
                 .warm = "auto",
                 .chunk = "per_scene",
                 .max_it = 1,
             },  // every warm start redone
         })
    {
      CAPTURE(std::string {v.warm});
      CAPTURE(std::string {v.chunk});
      CAPTURE(v.max_it);
      auto p = base;
      p.options.model_options.ac_check_warm_start = v.warm;
      p.options.model_options.ac_check_chunk_mode = v.chunk;
      p.options.model_options.ac_check_warm_max_iterations = v.max_it;
      const auto w = snap(p);
      REQUIRE(w.error.empty());
      if (cold.stats.resolves > 0) {
        CHECK(w.stats.warm_starts > 0);
      }
      if (v.max_it == 1) {
        CHECK(w.stats.warm_fallbacks > 0);
      }
      // the same AC points within the Newton tolerance, the same plan
      CHECK(w.stats.converged == cold.stats.converged);
      CHECK(w.stats.resolves == cold.stats.resolves);
      // the derate loop amplifies Newton-tolerance differences: the
      // first check agrees to 1e-6, then each LP re-solve lands within
      // the LP tolerance (IEEE 118: obj 8e-8 relative after one
      // re-solve, 1.5e-7 after six, AC flows within 2e-3 MW)
      CHECK(max_diff(w.ac, cold.ac) < 1e-2);
      CHECK(w.obj == doctest::Approx(cold.obj).epsilon(1e-6));
      MESSAGE(
          std::format("{} {} {}: {} Newton iterations ({} cold), {} warm, "
                      "{} fallbacks",
                      rel,
                      v.warm,
                      v.chunk,
                      w.stats.nr_iterations,
                      cold.stats.nr_iterations,
                      w.stats.warm_starts,
                      w.stats.warm_fallbacks));
    }
  }
}

TEST_CASE("AC check: DC and flat cold starts agree")  // NOLINT
{
  const auto max_diff =
      [](const std::vector<double>& a, const std::vector<double>& b)
  {
    REQUIRE(a.size() == b.size());
    double d = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
      d = std::max(d, std::abs(a[i] - b[i]));
    }
    return d;
  };
  for (const auto* rel : {"ac_check_ieee118_tep/ac_check_ieee118_tep.json",
                          "ac_check_garver/ac_check_garver.json"})
  {
    CAPTURE(std::string {rel});
    auto base = load_case(rel);
    auto& mo = base.options.model_options;
    mo.ac_check = "report";
    mo.ac_check_blocks = "all";
    mo.ac_check_threads = 1;
    mo.ac_check_warm_start = "none";
    mo.ac_check_cold_start = "flat";
    const auto flat = snap(base);
    REQUIRE(flat.error.empty());
    CHECK(flat.stats.dc_starts == 0);
    auto p = base;
    p.options.model_options.ac_check_cold_start = "dc";
    const auto dc = snap(p);
    REQUIRE(dc.error.empty());
    CHECK(dc.stats.dc_starts > 0);
    CHECK(dc.stats.converged == flat.stats.converged);
    // the same AC points, in no more iterations (a block that does not
    // converge reports its best iterate and tries every start)
    if (flat.stats.converged == flat.stats.blocks) {
      CHECK(dc.stats.nr_iterations <= flat.stats.nr_iterations);
      CHECK(max_diff(dc.ac, flat.ac) < 1e-6);
    }
    // the default is dc
    auto d = base;
    d.options.model_options.ac_check_cold_start.reset();
    CHECK(snap(d).stats.dc_starts == dc.stats.dc_starts);
    MESSAGE(
        std::format("{}: {} Newton iterations from DC, {} flat, {} "
                    "redone flat",
                    rel,
                    dc.stats.nr_iterations,
                    flat.stats.nr_iterations,
                    dc.stats.dc_fallbacks));
  }
  auto bad = load_case("ac_check_garver/ac_check_garver.json");
  bad.options.model_options.ac_check = "report";
  bad.options.model_options.ac_check_cold_start = "warm";
  CHECK_FALSE(snap(bad).error.empty());
}

TEST_CASE("AC check: the validator option")  // NOLINT
{
  auto base = load_case("ac_check_garver/ac_check_garver.json");
  auto& mo = base.options.model_options;
  mo.ac_check = "report";
  mo.ac_check_blocks = "all";
  mo.ac_check_threads = 1;
  const auto def = snap(base);
  REQUIRE(def.error.empty());
  SUBCASE("power_flow is the default")
  {
    auto p = base;
    p.options.model_options.ac_check_validator = "power_flow";
    const auto pf = snap(p);
    REQUIRE(pf.error.empty());
    CHECK(same(pf.ac, def.ac));
    CHECK(pf.stats.nr_iterations == def.stats.nr_iterations);
  }
  SUBCASE("opf selects the AC-OPF block solver")
  {
    auto p = base;
    p.options.model_options.ac_check_validator = "opf";
    CHECK(AcCheckConfig::from(p.options.model_options).validator
          == AcValidator::opf);
  }
  SUBCASE("an unknown validator is an error")
  {
    auto p = base;
    p.options.model_options.ac_check_validator = "nr";
    CHECK(snap(p).error.find("power_flow or opf") != std::string::npos);
  }
}

TEST_CASE(
    "AC check: every sparse LU backend gives the same AC points")  // NOLINT
{
  const auto max_diff =
      [](const std::vector<double>& a, const std::vector<double>& b)
  {
    REQUIRE(a.size() == b.size());
    double d = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
      d = std::max(d, std::abs(a[i] - b[i]));
    }
    return d;
  };
  for (const auto* rel : {"ac_check_ieee118_tep/ac_check_ieee118_tep.json",
                          "ac_check_garver/ac_check_garver.json"})
  {
    CAPTURE(std::string {rel});
    auto base = load_case(rel);
    auto& mo = base.options.model_options;
    mo.ac_check = "derate";
    mo.ac_check_blocks = "all";
    mo.ac_check_iterations = 4;
    mo.ac_check_threads = 1;
    mo.ac_check_linear_solver = "builtin";
    const auto ref = snap(base);
    REQUIRE(ref.error.empty());
    CHECK(ref.stats.linear_solver == sparse_lu::Backend::builtin);
    CHECK(ref.stats.lu_analyses >= 1);
    CHECK(ref.stats.lu_solves > 0);
    CHECK(ref.stats.lu_fill_nnz >= ref.stats.lu_jac_nnz);
    for (const auto& info : sparse_lu::available_backends()) {
      if (!info.available || info.backend == sparse_lu::Backend::builtin) {
        continue;
      }
      CAPTURE(std::string {sparse_lu::backend_name(info.backend)});
      for (const int threads : {1, 4}) {
        CAPTURE(threads);
        auto p = base;
        p.options.model_options.ac_check_linear_solver =
            std::string {sparse_lu::backend_name(info.backend)};
        p.options.model_options.ac_check_threads = threads;
        const auto w = snap(p);
        REQUIRE(w.error.empty());
        CHECK(w.stats.linear_solver == info.backend);
        CHECK(w.stats.lu_dense_fallbacks == ref.stats.lu_dense_fallbacks);
        CHECK(w.stats.nr_iterations == ref.stats.nr_iterations);
        CHECK(w.stats.converged == ref.stats.converged);
        CHECK(w.stats.resolves == ref.stats.resolves);
        MESSAGE(std::format("{}/{} converged, max |dAC| {:.3g}",
                            ref.stats.converged,
                            ref.stats.blocks,
                            max_diff(w.ac, ref.ac)));
        // derate: within the LP tolerance drift (see the warm-start test)
        CHECK(max_diff(w.ac, ref.ac) < 1e-2);
        CHECK(w.obj == doctest::Approx(ref.obj).epsilon(1e-6));
        // one check of the same LP point (report): the same AC points
        auto pr = p;
        pr.options.model_options.ac_check = "report";
        auto rr = base;
        rr.options.model_options.ac_check = "report";
        const auto wr = snap(pr);
        const auto refr = snap(rr);
        REQUIRE(wr.error.empty());
        CHECK(wr.stats.nr_iterations == refr.stats.nr_iterations);
        CHECK(max_diff(wr.ac, refr.ac) < 1e-8);
      }
    }
  }
  // an unknown or missing backend is an input error
  auto bad = load_case("ac_check_garver/ac_check_garver.json");
  bad.options.model_options.ac_check = "report";
  bad.options.model_options.ac_check_linear_solver = "umfpack";
  CHECK_FALSE(snap(bad).error.empty());
  for (const auto& info : sparse_lu::available_backends()) {
    if (!info.available) {
      bad.options.model_options.ac_check_linear_solver =
          std::string {sparse_lu::backend_name(info.backend)};
      CHECK(snap(bad).error.find("not available") != std::string::npos);
    }
  }
}

TEST_CASE("AC check: builtin LU pivot options")  // NOLINT
{
  SUBCASE("defaults: relative pivot test, growth limit 1e8")
  {
    const auto c = AcCheckConfig::from(ModelOptions {});
    CHECK(c.lu_pivot_mode == sparse_lu::PivotMode::relative);
    CHECK(c.lu_growth_limit == doctest::Approx(1e8));
    CHECK(c.lu_threshold_fallback);
    const auto l = LdfAcConfig::from(ModelOptions {});
    CHECK(l.lu.pivot_mode == sparse_lu::PivotMode::relative);
    CHECK(l.lu.growth_limit == doctest::Approx(1e8));
    CHECK(l.lu.threshold_fallback);
  }

  SUBCASE("ac_check_lu_threshold_fallback turns the re-pivot off")
  {
    ModelOptions mo;
    mo.ac_check_lu_threshold_fallback = false;
    CHECK_FALSE(AcCheckConfig::from(mo).lu_threshold_fallback);
    CHECK_FALSE(LdfAcConfig::from(mo).lu.threshold_fallback);
    mo.ac_check_lu_threshold_fallback = true;
    CHECK(AcCheckConfig::from(mo).lu_threshold_fallback);
    CHECK(LdfAcConfig::from(mo).lu.threshold_fallback);
  }

  SUBCASE("parsed, case-insensitive; 0 turns the growth check off")
  {
    ModelOptions mo;
    mo.ac_check_lu_pivot_mode = "Absolute";
    mo.ac_check_lu_growth_limit = 0.0;
    const auto c = AcCheckConfig::from(mo);
    CHECK(c.lu_pivot_mode == sparse_lu::PivotMode::absolute);
    CHECK(c.lu_growth_limit == doctest::Approx(0.0));
    const auto l = LdfAcConfig::from(mo);
    CHECK(l.lu.pivot_mode == sparse_lu::PivotMode::absolute);
    CHECK(l.lu.growth_limit == doctest::Approx(0.0));
    mo.ac_check_lu_pivot_mode = "relative";
    mo.ac_check_lu_growth_limit = 1e6;
    const auto r = AcCheckConfig::from(mo);
    CHECK(r.lu_pivot_mode == sparse_lu::PivotMode::relative);
    CHECK(r.lu_growth_limit == doctest::Approx(1e6));
  }

  SUBCASE("invalid values are input errors")
  {
    ModelOptions bad_mode;
    bad_mode.ac_check_lu_pivot_mode = "partial";
    CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(bad_mode),
                    std::invalid_argument);
    CHECK_THROWS_AS(std::ignore = LdfAcConfig::from(bad_mode),
                    std::invalid_argument);
    for (const double g : {-1.0,
                           0.5,
                           std::numeric_limits<double>::infinity(),
                           std::numeric_limits<double>::quiet_NaN()})
    {
      CAPTURE(g);
      ModelOptions m;
      m.ac_check_lu_growth_limit = g;
      CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(m),
                      std::invalid_argument);
      CHECK_THROWS_AS(std::ignore = LdfAcConfig::from(m),
                      std::invalid_argument);
    }
  }

  SUBCASE("JSON round trip and merge")
  {
    const auto mo = daw::json::from_json<ModelOptions>(
        R"({"ac_check_lu_pivot_mode": "absolute",
            "ac_check_lu_growth_limit": 0,
            "ac_check_lu_threshold_fallback": false})");
    CHECK(mo.ac_check_lu_pivot_mode.value_or("") == "absolute");
    CHECK(mo.ac_check_lu_growth_limit.value_or(-1.0) == doctest::Approx(0.0));
    const auto back = daw::json::to_json(mo);
    CHECK(back.find("ac_check_lu_pivot_mode") != std::string::npos);
    CHECK(back.find("ac_check_lu_growth_limit") != std::string::npos);
    CHECK(back.find("ac_check_lu_threshold_fallback") != std::string::npos);
    CHECK_FALSE(mo.ac_check_lu_threshold_fallback.value_or(true));
    ModelOptions merged;
    merged.merge(mo);
    CHECK(merged.ac_check_lu_pivot_mode.value_or("") == "absolute");
    CHECK_FALSE(merged.ac_check_lu_threshold_fallback.value_or(true));
    CHECK(merged.has_any());
  }

  SUBCASE("relative and absolute give the same AC points on Garver")
  {
    auto base = load_case("ac_check_garver/ac_check_garver.json");
    auto& mo = base.options.model_options;
    mo.ac_check = "report";
    mo.ac_check_blocks = "all";
    mo.ac_check_threads = 1;
    mo.ac_check_linear_solver = "builtin";
    const auto rel = snap(base);
    REQUIRE(rel.error.empty());
    auto old = base;
    old.options.model_options.ac_check_lu_pivot_mode = "absolute";
    old.options.model_options.ac_check_lu_growth_limit = 0.0;
    const auto abs = snap(old);
    REQUIRE(abs.error.empty());
    CHECK(rel.stats.lu_dense_fallbacks == 0);
    CHECK(abs.stats.lu_dense_fallbacks == 0);
    CHECK(rel.stats.nr_iterations == abs.stats.nr_iterations);
    REQUIRE(rel.ac.size() == abs.ac.size());
    for (std::size_t i = 0; i < rel.ac.size(); ++i) {
      CHECK(rel.ac[i] == doctest::Approx(abs.ac[i]).epsilon(1e-12));
    }
  }
}

TEST_CASE("AC check: the opf validator options")  // NOLINT
{
  CHECK(AcCheckConfig::from(ModelOptions {}).validator
        == AcValidator::power_flow);
  ModelOptions mo;
  mo.ac_check_validator = "opf";
  mo.ac_opf_solver = "ipopt";
  mo.ac_opf_tolerance = 1e-7;
  mo.ac_opf_max_iterations = 50;
  mo.ac_opf_nlp_max_iterations = 70;
  mo.ac_opf_vmin = 0.95;
  mo.ac_opf_vmax = 1.05;
  const auto c = AcCheckConfig::from(mo);
  CHECK(c.validator == AcValidator::opf);
  CHECK(c.opf.method == acopf::Method::ipopt);
  CHECK(c.opf.objective == acopf::Objective::validate);
  CHECK(c.opf.tolerance == doctest::Approx(1e-7));
  CHECK(c.opf.max_iterations == 50);
  CHECK(c.opf.nlp_max_iterations == 70);
  CHECK(c.opf.vmin == doctest::Approx(0.95));
  CHECK(c.opf.vmax == doctest::Approx(1.05));
  ModelOptions bad;
  bad.ac_check_validator = "newton";
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(bad),
                  std::invalid_argument);
  ModelOptions bad_opf;
  bad_opf.ac_check_validator = "opf";
  bad_opf.ac_opf_solver = "knitro";
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(bad_opf),
                  std::invalid_argument);
  // the power_flow validator does not read the ac_opf_* options
  ModelOptions pf;
  pf.ac_opf_solver = "knitro";
  CHECK(AcCheckConfig::from(pf).validator == AcValidator::power_flow);
  const auto j =
      daw::json::from_json<ModelOptions>(R"({"ac_check_validator": "opf"})");
  CHECK(j.ac_check_validator.value_or("") == "opf");
  // Ipopt's own iteration limit, default 3000, whatever max_iterations is
  ModelOptions dflt;
  dflt.ac_check_validator = "opf";
  dflt.ac_opf_max_iterations = 5000;
  CHECK(AcCheckConfig::from(dflt).opf.nlp_max_iterations == 3000);
}

TEST_CASE("AC-OPF runs with ac_opf_mode alone, the AC check off")  // NOLINT
{
  // The lines recorded their AC balance terms only for `ac_check`, so
  // ac_opf_mode without it found no AC network and skipped every block.
  Case c;
  c.blocks = {};
  c.opts = R"(, "ac_opf_mode": "cost", "ac_opf_blocks": "all")";
  auto planning = gtopt::test_json::planning_from_json_strict(json(c));
  const auto dir = gtopt::test::unique_test_dir("ac_opf_alone");
  planning.options.output_directory = dir.string();
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  REQUIRE(system_lp.linear_interface().resolve().has_value());
  const auto st = ac_opf_refine(system_lp, SolverOptions {});
  REQUIRE(st.has_value());
  CHECK(st.value_or(AcOpfStats {}).blocks == 2);
  CHECK(st.value_or(AcOpfStats {}).failed == 0);
}

TEST_CASE("AC-OPF outputs name each switched bank")  // NOLINT
{
  // Two switched banks used to be printed as unit uid -1 in the
  // generator and binding tables: now `element` + the element's uid.
  Case c;
  c.opts = R"(, "ac_opf_mode": "cost", "ac_opf_blocks": "all")";
  c.extra = R"(,
    "capacitor_array": [
      {"uid": 7, "name": "c7", "bus": 2, "capacity": 30, "switched": true},
      {"uid": 9, "name": "c9", "bus": 3, "capacity": 20, "switched": true}
    ])";
  auto planning = gtopt::test_json::planning_from_json_strict(json(c));
  const auto dir = gtopt::test::unique_test_dir("ac_opf_banks");
  planning.options.output_directory = dir.string();
  planning.options.output_format = DataFormat::csv;
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  REQUIRE(system_lp.linear_interface().resolve().has_value());
  const auto st = ac_opf_refine(system_lp, SolverOptions {});
  REQUIRE(st.has_value());
  REQUIRE(st.value_or(AcOpfStats {}).blocks == 2);

  std::filesystem::path gen_file;
  std::filesystem::path bind_file;
  for (const auto& e : std::filesystem::directory_iterator(dir / "AcOpf")) {
    const auto name = e.path().filename().string();
    if (name.starts_with("generator_")) {
      gen_file = e.path();
    } else if (name.starts_with("binding_")) {
      bind_file = e.path();
    }
  }
  REQUIRE_FALSE(gen_file.empty());
  const auto gen = read_csv_strings_file(gen_file);
  REQUIRE(gen.has_value());
  const auto& g = gen.value_or(CsvStrings {});
  REQUIRE(g.column("element").has_value());
  std::set<std::pair<std::string, std::string>> units;
  for (std::size_t r = 0; r < g.rows.size(); ++r) {
    units.emplace(g.at(r, "element"), g.at(r, "uid"));
  }
  const std::set<std::pair<std::string, std::string>> expected {
      {"generator", "1"},
      {"generator", "2"},
      {"capacitor", "7"},
      {"capacitor", "9"},
  };
  CHECK(units == expected);
  if (!bind_file.empty()) {
    const auto bind = read_csv_strings_file(bind_file);
    REQUIRE(bind.has_value());
    const auto& b = bind.value_or(CsvStrings {});
    REQUIRE(b.column("element").has_value());
    for (std::size_t r = 0; r < b.rows.size(); ++r) {
      CAPTURE(r);
      CHECK(b.at(r, "uid") != "-1");
      CHECK_FALSE(b.at(r, "element").empty());
    }
  }
}

TEST_CASE("AC check: the opf validator end to end")  // NOLINT
{
  const auto pf = run(json({.opts = R"(, "ac_check": "report",
      "ac_check_tolerance": 1e-10)"}));
  REQUIRE(pf.error.empty());
  const auto opf = run(json({.opts = R"(, "ac_check": "report",
      "ac_check_validator": "opf", "ac_opf_tolerance": 1e-8)"}));
  REQUIRE(opf.error.empty());
  CHECK(opf.stats.blocks == 2);
  CHECK(opf.stats.converged == 2);
  CHECK(opf.stats.overload_blocks == 0);
  // the OPF moves |V| within the band to cut the losses: no more losses
  // than the Newton point at the set points, same order of magnitude
  CHECK(opf.stats.loss_ac_mwh > 0.0);
  CHECK(opf.stats.loss_ac_mwh <= pf.stats.loss_ac_mwh * (1.0 + 1e-6));
  CHECK(opf.stats.loss_ac_mwh >= 0.5 * pf.stats.loss_ac_mwh);
  for (std::size_t b = 0; b < 2; ++b) {
    for (std::size_t i = 0; i < 3; ++i) {
      CAPTURE(b);
      CAPTURE(i);
      CHECK(opf.blk[b].v[i] >= 0.9 - 1e-6);
      CHECK(opf.blk[b].v[i] <= 1.1 + 1e-6);
    }
  }

  SUBCASE("an AC-infeasible block is reported, the other converges")
  {
    const auto r = run(json({
        .opts = R"(, "ac_check": "report", "ac_check_validator": "opf")",
        .more_demands = R"(,
        {"uid": 2, "name": "dq", "bus": 2, "lmax": [[1, 1]],
         "qload": [[5000, 0]]})",
    }));
    REQUIRE(r.error.empty());
    CHECK(r.stats.blocks == 2);
    CHECK(r.stats.converged == 1);
    CHECK(r.blk[0].v[1] == doctest::Approx(-1.0));  // no output
    CHECK(r.blk[1].v[1] > 0.9);
    const auto blocks = read_file(r.dir / "ac_check_blocks_s0_p0.csv");
    // block 1: not converged, the bus of the largest P/Q slack named
    const auto row = blocks.find("\n1,1,1,0,");
    REQUIRE(row != std::string::npos);
    const auto eol = blocks.find('\n', row + 1);
    const auto line = blocks.substr(row + 1, eol - row - 1);
    CHECK((line.ends_with(",b2") || line.ends_with(",b1")
           || line.ends_with(",b3")));
  }
}
