// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_ac_check_mixed.cpp
 * @brief     Whole-system AC check of the mixed DC + LinDistFlow model
 * (`ac_check_lindistflow = system`)
 *
 * G (110 kV, reference, g1 at vset 1.0) – l1 (5 + j40 Ω) – S (110 kV)
 * form the DC zone (ldf_voltage_max = 50); the boundary transformer l2
 * (0.1 + j1 Ω at 12 kV) feeds S_mv, and the feeder l3 (0.5 + j1 Ω) the
 * load bus F (3 / 2 MW, 1 / 0.7 MVAr).  Before #797 `ac_check` skipped
 * the case; under `system` one AC power flow covers G, S, S_mv and F
 * and must reproduce a hand-built `acpf::Network` of the same point.
 */

#include <cmath>
#include <filesystem>
#include <format>
#include <limits>
#include <map>
#include <string>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/ac_check.hpp>
#include <gtopt/ac_power_flow.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace ac_check_mixed_test
{
namespace
{

struct MixedCase
{
  std::string opts {R"(, "ac_check": "report", "ac_check_blocks": "all")"};
  std::string g1 {R"("vset": 1.0, "qmin": -50, "qmax": 50)"};
  std::string smv {};  ///< more fields of S_mv
  std::string more_buses {};
  std::string more_gens {};
  std::string more_lines {};
  std::string more_demands {};
  std::string l2 {};  ///< more fields of the boundary branch l2
};

std::string mixed_json(const MixedCase& c)
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "network_model": "lindistflow",
      "ldf_voltage_max": 50, "ldf_boundary_q": "free",
      "scale_objective": 1, "demand_fail_cost": 1000{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 2}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 2}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ac_check_mixed",
    "bus_array": [
      {{"uid": 1, "name": "G", "voltage": 110, "reference_theta": 0}},
      {{"uid": 2, "name": "S", "voltage": 110}},
      {{"uid": 3, "name": "S_mv", "voltage": 12{}}},
      {{"uid": 4, "name": "F", "voltage": 12}}{}
    ],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "G", "gcost": 10, "pmax": 100, {}}}{}
    ],
    "demand_array": [
      {{"uid": 1, "name": "dF", "bus": "F", "lmax": [[3, 2]],
        "qload": [[1, 0.7]]}}{}
    ],
    "line_array": [
      {{"uid": 1, "name": "l1", "bus_a": "G", "bus_b": "S", "voltage": 110,
        "resistance": 5, "reactance": 40, "tmax_ab": 100, "tmax_ba": 100}},
      {{"uid": 2, "name": "l2", "bus_a": "S", "bus_b": "S_mv", "voltage": 12,
        "resistance": 0.1, "reactance": 1, "tmax_ab": 30, "tmax_ba": 30{}}},
      {{"uid": 3, "name": "l3", "bus_a": "S_mv", "bus_b": "F", "voltage": 12,
        "resistance": 0.5, "reactance": 1, "tmax_ab": 30, "tmax_ba": 30}}{}
    ]
  }}
}})",
      c.opts,
      c.smv,
      c.more_buses,
      c.g1,
      c.more_gens,
      c.more_demands,
      c.l2,
      c.more_lines);
}

struct MixedOut
{
  int ncols {};
  int nrows {};
  double obj {};
  AcCheckStats stats {};
  std::string error {};
  /// AC |V| per (bus uid, block) (-1: none written)
  std::map<std::pair<int, int>, double> v {};
  [[nodiscard]] double at(int bus, int block) const
  {
    const auto it = v.find({bus, block});
    return it == v.end() ? -1.0 : it->second;
  }
};

MixedOut run_mixed(const std::string& text)
{
  auto planning = gtopt::test_json::planning_from_json_strict(text);
  MixedOut r;
  planning.options.output_directory =
      gtopt::test::unique_test_dir("ac_check_mixed").string();
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  r.ncols = static_cast<int>(lp.get_numcols());
  r.nrows = static_cast<int>(lp.get_numrows());
  REQUIRE(lp.resolve().has_value());
  REQUIRE(lp.is_optimal());
  r.obj = lp.get_obj_value();
  const auto st = ac_check_refine(system_lp, SolverOptions {});
  if (!st) {
    r.error = st.error().message;
    return r;
  }
  r.stats = *st;
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  for (int b = 1; b <= 2; ++b) {
    const auto bu = make_uid<Block>(b);
    for (const auto& bus : system_lp.elements<BusLP>()) {
      r.v[{static_cast<int>(bus.uid()), b}] =
          bus.ac_voltage(scenario, stage, bu).value_or(-1.0);
    }
  }
  return r;
}

/// The same network by hand (p.u. on 1 MVA, each bus on its own
/// voltage base): slack G at 1.0, the load at F.
double hand_vf(double p, double q)
{
  constexpr double z110 = 110.0 * 110.0;
  constexpr double z12 = 12.0 * 12.0;
  const acpf::Network net {
      .slack = 0,
      .v_slack = 1.0,
      .s_load = {acpf::Complex {},
                 acpf::Complex {},
                 acpf::Complex {},
                 acpf::Complex {p, q}},
      .b_shunt = {0.0, 0.0, 0.0, 0.0},
      .branches =
          {
              {.from = 0, .to = 1, .r = 5.0 / z110, .x = 40.0 / z110},
              {.from = 1, .to = 2, .r = 0.1 / z12, .x = 1.0 / z12},
              {.from = 2, .to = 3, .r = 0.5 / z12, .x = 1.0 / z12},
          },
  };
  const auto res = acpf::solve(net, {.method = acpf::Method::newton});
  REQUIRE(res.converged);
  return std::abs(res.v[3]);
}

constexpr std::string_view k_system =
    R"(, "ac_check": "report", "ac_check_blocks": "all",
       "ac_check_lindistflow": "system", "ac_check_slack": "single")";

}  // namespace
}  // namespace ac_check_mixed_test

using namespace ac_check_mixed_test;

TEST_CASE("AC check mixed: options")  // NOLINT
{
  ModelOptions mo;
  const auto d = AcCheckConfig::from(mo);
  CHECK(d.lindistflow == AcCheckLindistflow::skip);
  CHECK(d.cold_start == AcColdStart::dc);
  CHECK(d.slack_buses.empty());
  CHECK(d.voltage_control);
  CHECK_FALSE(d.pv_dispatched);
  // the Q-limit retry is the default of the whole-system check only
  CHECK_FALSE(d.q_limits_retry);

  mo.ac_check_lindistflow = "system";
  mo.ac_check_slack_buses = "Tehuelche, 7";
  mo.ac_check_voltage_control = false;
  mo.ac_check_pv_dispatched = true;
  const auto c = AcCheckConfig::from(mo);
  CHECK(c.lindistflow == AcCheckLindistflow::system);
  // the LinDistFlow start is the default of the whole-system check only
  CHECK(c.cold_start == AcColdStart::ldf);
  REQUIRE(c.slack_buses.size() == 2);
  CHECK(c.slack_buses[0] == "Tehuelche");
  CHECK(c.slack_buses[1] == "7");
  CHECK_FALSE(c.voltage_control);
  CHECK(c.pv_dispatched);
  CHECK(c.q_limits_retry);
  mo.ac_check_q_limits_retry = false;
  CHECK_FALSE(AcCheckConfig::from(mo).q_limits_retry);
  ModelOptions retry_dc;
  retry_dc.ac_check_q_limits_retry = true;
  CHECK(AcCheckConfig::from(retry_dc).q_limits_retry);

  mo.ac_check_cold_start = "dc";
  CHECK(AcCheckConfig::from(mo).cold_start == AcColdStart::dc);
  ModelOptions ldf_start;
  ldf_start.ac_check_cold_start = "ldf";
  CHECK(AcCheckConfig::from(ldf_start).cold_start == AcColdStart::ldf);

  ModelOptions bad;
  bad.ac_check_lindistflow = "feeders";
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(bad),
                  std::invalid_argument);
  ModelOptions bad_start;
  bad_start.ac_check_cold_start = "warm";
  CHECK_THROWS_AS(std::ignore = AcCheckConfig::from(bad_start),
                  std::invalid_argument);
}

TEST_CASE("AC check mixed: skip is the behaviour before #797")  // NOLINT
{
  const auto r = run_mixed(mixed_json({}));
  REQUIRE(r.error.empty());
  CHECK(r.stats.blocks == 0);
  CHECK(r.at(1, 1) == doctest::Approx(-1.0));  // no AC voltage written
  CHECK(r.at(4, 1) == doctest::Approx(-1.0));
}

TEST_CASE("AC check mixed: system checks backbone and feeder")  // NOLINT
{
  const auto r = run_mixed(mixed_json({.opts = std::string {k_system}}));
  REQUIRE(r.error.empty());
  CHECK(r.stats.blocks == 2);
  CHECK(r.stats.converged == 2);
  for (int b = 1; b <= 2; ++b) {
    CAPTURE(b);
    // the DC backbone is now AC-checked: G holds vset, S drops below it
    CHECK(r.at(1, b) == doctest::Approx(1.0));
    CHECK(r.at(2, b) > 0.9);
    CHECK(r.at(2, b) < 1.0);
    CHECK(r.at(3, b) < r.at(2, b));
    CHECK(r.at(4, b) < r.at(3, b));
  }
  // the hand-built network of the same point
  CHECK(r.at(4, 1) == doctest::Approx(hand_vf(3.0, 1.0)).epsilon(1e-7));
  CHECK(r.at(4, 2) == doctest::Approx(hand_vf(2.0, 0.7)).epsilon(1e-7));
  // lossless LP: every AC loss is extra
  CHECK(r.stats.loss_dc_mwh == doctest::Approx(0.0).epsilon(1e-6));
  CHECK(r.stats.loss_ac_mwh > 0.0);

  SUBCASE("every cold start reaches the same point")
  {
    for (const auto* cs : {"ldf", "dc", "flat"}) {
      CAPTURE(cs);
      const auto s = run_mixed(mixed_json({
          .opts =
              std::format(R"({}, "ac_check_cold_start": "{}")", k_system, cs),
      }));
      REQUIRE(s.error.empty());
      CHECK(s.stats.converged == 2);
      CHECK(s.at(4, 1) == doctest::Approx(r.at(4, 1)).epsilon(1e-8));
    }
  }

  SUBCASE("selected blocks: the default subset")
  {
    const auto s = run_mixed(mixed_json({
        .opts = R"(, "ac_check": "report", "ac_check_lindistflow": "system")",
    }));
    REQUIRE(s.error.empty());
    CHECK(s.stats.blocks >= 1);
    CHECK(s.stats.blocks <= 2);
    CHECK(s.stats.converged == s.stats.blocks);
    CHECK(s.stats.horizon_blocks == 2);
  }

  SUBCASE("derate is run as report")
  {
    const auto s = run_mixed(mixed_json({
        .opts = std::format(R"({}, "ac_check": "derate")", k_system),
    }));
    REQUIRE(s.error.empty());
    CHECK(s.stats.resolves == 0);
    CHECK(s.stats.converged == 2);
  }
}

TEST_CASE("AC check mixed: the option leaves the LP alone")  // NOLINT
{
  const auto off = run_mixed(mixed_json({.opts = ""}));
  const auto skip = run_mixed(mixed_json({}));
  const auto sys = run_mixed(mixed_json({.opts = std::string {k_system}}));
  const auto both = run_mixed(mixed_json({
      .opts = std::format(R"({}, "ldf_ac_check": "report")", k_system),
  }));
  for (const auto* r : {&skip, &sys, &both}) {
    CHECK(r->ncols == off.ncols);
    CHECK(r->nrows == off.nrows);
    CHECK(r->obj == doctest::Approx(off.obj).epsilon(1e-12));
  }
  CHECK(off.stats.blocks == 0);
  CHECK(sys.stats.converged == 2);
  // with ldf_ac_check on as well, the whole-system point is the same
  CHECK(both.at(4, 1) == doctest::Approx(sys.at(4, 1)).epsilon(1e-9));
}

TEST_CASE("AC check mixed: islands and slack selection")  // NOLINT
{
  // a second island: H (110 kV, its own reference, g2 at vset 1.01) –
  // boundary l4 – H_mv (12 kV, reference_voltage 1.02, load 1 MW).  The
  // boundaries carry an on-load tap range: the DC end is at w = 1, so a
  // LinDistFlow reference above 1 p.u. is reached through the tap.
  constexpr std::string_view k_oltc =
      R"(, "type": "transformer", "tap_ratio_min": 0.95, )"
      R"("tap_ratio_max": 1.05)";
  MixedCase c {
      .opts = std::string {k_system},
      .smv = R"(, "reference_voltage": 1.03)",
      .more_buses = R"(,
      {"uid": 5, "name": "H", "voltage": 110, "reference_theta": 0},
      {"uid": 6, "name": "H_mv", "voltage": 12, "reference_voltage": 1.02})",
      .more_gens = R"(,
      {"uid": 2, "name": "g2", "bus": "H", "gcost": 20, "pmax": 50,
       "vset": 1.01, "qmin": -20, "qmax": 20})",
      .more_lines = R"(,
      {"uid": 4, "name": "l4", "bus_a": "H", "bus_b": "H_mv", "voltage": 12,
       "resistance": 0.1, "reactance": 1, "tmax_ab": 30, "tmax_ba": 30)"
          + std::string {k_oltc} + "}",
      .more_demands = R"(,
      {"uid": 2, "name": "dH", "bus": "H_mv", "lmax": 1, "qload": 0.3})",
      .l2 = std::string {k_oltc},
  };

  SUBCASE("default: the reference_theta bus of each island")
  {
    const auto r = run_mixed(mixed_json(c));
    REQUIRE(r.error.empty());
    CHECK(r.stats.converged == 2);
    CHECK(r.at(1, 1) == doctest::Approx(1.0));
    CHECK(r.at(5, 1) == doctest::Approx(1.01));
    // the PQ ends of the boundaries follow the LP taps: close to their
    // LinDistFlow references, but not held at them
    CHECK(r.at(3, 1) == doctest::Approx(1.03).epsilon(0.01));
    CHECK(r.at(6, 1) == doctest::Approx(1.02).epsilon(0.01));
  }

  SUBCASE("ac_check_slack_buses: a name in one island, a uid in the other")
  {
    c.opts += R"(, "ac_check_slack_buses": "nope, S_mv, 6")";
    const auto r = run_mixed(mixed_json(c));
    REQUIRE(r.error.empty());
    CHECK(r.stats.converged == 2);
    // the listed buses are the slacks at their reference_voltage; the
    // units' buses stay PV at their vset
    CHECK(r.at(3, 1) == doctest::Approx(1.03));
    CHECK(r.at(6, 1) == doctest::Approx(1.02));
    CHECK(r.at(1, 1) == doctest::Approx(1.0));
    CHECK(r.at(5, 1) == doctest::Approx(1.01));
  }

  SUBCASE("the first listed bus of an island wins")
  {
    c.opts += R"(, "ac_check_slack_buses": "S_mv, G")";
    const auto r = run_mixed(mixed_json(c));
    REQUIRE(r.error.empty());
    CHECK(r.at(3, 1) == doctest::Approx(1.03));
  }
}

TEST_CASE(
    "AC check mixed: Q-limit retry of a PV bus on a resistive line")  // NOLINT
{
  // slack 0 at 1 p.u. – r + jx = 0.9 + j0.3 – PV bus 1 at 1 p.u. drawing
  // 0.2 p.u.  With both magnitudes fixed the line delivers at most
  // V²/|Z| − V²·r/|Z|² = 0.054 p.u., whatever Q bus 1 injects: no
  // solution until bus 1 is released at a Q limit (±0.1 p.u.)
  constexpr double k_nan = std::numeric_limits<double>::quiet_NaN();
  acpf::Network net {
      .slack = 0,
      .s_load = {acpf::Complex {0.0, 0.0}, acpf::Complex {0.2, 0.0}},
      .b_shunt = {0.0, 0.0},
      .branches = {{.from = 0, .to = 1, .r = 0.9, .x = 0.3}},
      .v_set = {k_nan, 1.0},
      .q_min = {k_nan, -0.1},
      .q_max = {k_nan, 0.1},
  };
  const acpf::Options base {
      .method = acpf::Method::newton,
      .tolerance = 1e-10,
      .q_limits = true,
  };

  SUBCASE("switching after convergence only: no solution")
  {
    const auto r = acpf::solve(net, base);
    CHECK_FALSE(r.converged);
  }

  SUBCASE("q_limits_retry: released at a limit, then solved")
  {
    auto opts = base;
    opts.q_limits_retry = true;
    const auto r = acpf::solve(net, opts);
    REQUIRE(r.converged);
    REQUIRE(r.q_limited.size() == 2);
    CHECK(r.q_limited[0] == 0);
    REQUIRE(r.q_limited[1] != 0);
    CHECK(r.q_switch_rounds >= 1);
    const double held = r.q_limited[1] > 0 ? 0.1 : -0.1;
    CHECK(r.s_bus[1].imag() + net.s_load[1].imag()
          == doctest::Approx(held).epsilon(1e-8));
    // the PQ point of the quadratic V⁴ + (2(rP + xQ) − 1)V² + S²|Z|² = 0
    const double q_load = -held;
    const double a = (2.0 * ((0.9 * 0.2) + (0.3 * q_load))) - 1.0;
    const double c = ((0.2 * 0.2) + (q_load * q_load)) * 0.9;
    const double v2 = (-a + std::sqrt((a * a) - (4.0 * c))) / 2.0;
    CHECK(std::abs(r.v[1]) == doctest::Approx(std::sqrt(v2)).epsilon(1e-8));
    CHECK(std::abs(r.v[1]) < 1.0);
  }

  SUBCASE("without q_limits the retry does nothing")
  {
    auto opts = base;
    opts.q_limits = false;
    opts.q_limits_retry = true;
    CHECK_FALSE(acpf::solve(net, opts).converged);
  }
}

TEST_CASE("AC check mixed: voltage control at a LinDistFlow bus")  // NOLINT
{
  // g3 at the feeder end F holds 1.0 p.u. within [qmin, qmax].  Its LP
  // Q costs nothing and no voltage limit binds, so a range wider than a
  // point leaves the LP Q degenerate (HiGHS −10, CPLEX +10 MVAr at the
  // same objective): PQ checks pin it with qmin = qmax.
  const auto with_g3_q =
      [](double qmin, double qmax, double gcost, std::string_view extra)
  {
    return mixed_json({
        .opts = std::format("{}{}", k_system, extra),
        .more_gens = std::format(R"(,
      {{"uid": 3, "name": "g3", "bus": "F", "gcost": {}, "pmax": 0.5,
       "vset": 1.0, "qmin": {}, "qmax": {}}})",
                                 gcost,
                                 qmin,
                                 qmax),
    });
  };
  const auto with_g3 = [&](double qcap, double gcost, std::string_view extra)
  { return with_g3_q(-qcap, qcap, gcost, extra); };
  const auto base = run_mixed(mixed_json({.opts = std::string {k_system}}));
  REQUIRE(base.error.empty());
  REQUIRE(base.at(4, 1) < 0.999);

  SUBCASE("PV: F held at its set point")
  {
    const auto r = run_mixed(with_g3(10.0, 5.0, ""));
    REQUIRE(r.error.empty());
    CHECK(r.stats.converged == 2);
    CHECK(r.stats.q_limit_blocks == 0);
    CHECK(r.at(4, 1) == doctest::Approx(1.0));
    CHECK(r.at(4, 2) == doctest::Approx(1.0));
  }

  SUBCASE("PV -> PQ at the Q limit")
  {
    const auto r = run_mixed(with_g3(0.05, 5.0, ""));
    REQUIRE(r.error.empty());
    CHECK(r.stats.converged == 2);
    CHECK(r.stats.q_limit_blocks == 2);
    CHECK(r.at(4, 1) < 0.9999);
    CHECK(r.at(4, 1) > base.at(4, 1));  // the 0.05 MVAr still help
  }

  SUBCASE("ac_check_q_limits = false keeps it PV")
  {
    const auto r =
        run_mixed(with_g3(0.05, 5.0, R"(, "ac_check_q_limits": false)"));
    REQUIRE(r.error.empty());
    CHECK(r.at(4, 1) == doctest::Approx(1.0));
  }

  SUBCASE("ac_check_voltage_control = false: every unit PQ")
  {
    // g3's Q pinned at 0 (a unique LP optimum: g3 at pmax, cheaper than
    // g1); with voltage control it would hold F at 1.0 p.u.
    constexpr std::string_view k_no_ql = R"(, "ac_check_q_limits": false)";
    const auto held = run_mixed(with_g3_q(0.0, 0.0, 5.0, k_no_ql));
    REQUIRE(held.error.empty());
    CHECK(held.at(4, 1) == doctest::Approx(1.0));
    const auto r = run_mixed(with_g3_q(
        0.0,
        0.0,
        5.0,
        std::format(R"({}, "ac_check_voltage_control": false)", k_no_ql)));
    REQUIRE(r.error.empty());
    CHECK(r.stats.converged == 2);
    CHECK(r.stats.q_limit_blocks == 0);
    CHECK(r.at(4, 1) < 0.9999);
    // 0.5 MW of local generation lifts F above the base case
    CHECK(r.at(4, 1) > base.at(4, 1));
    // g1 (the slack) holds its vset as the island's slack
    CHECK(r.at(1, 1) == doctest::Approx(1.0));
  }

  SUBCASE("PQ at a LinDistFlow bus: V_F rises with the injection at F")
  {
    // g3 PQ at its LP Q, pinned at −2, 0, +2 MVAr: the AC magnitude at F
    // follows the LP's reactive injection there, whatever its sign
    std::vector<double> vf;
    for (const double q : {-2.0, 0.0, 2.0}) {
      CAPTURE(q);
      const auto r = run_mixed(
          with_g3_q(q, q, 5.0, R"(, "ac_check_voltage_control": false)"));
      REQUIRE(r.error.empty());
      REQUIRE(r.stats.converged == 2);
      vf.push_back(r.at(4, 1));
    }
    CHECK(vf[0] < vf[1]);
    CHECK(vf[1] < vf[2]);
    CHECK(vf[0] < base.at(4, 1));  // absorbing: below the base case
  }

  SUBCASE("ac_check_pv_dispatched: an offline unit holds no voltage")
  {
    // g3 too expensive to run: P = 0
    const auto held = run_mixed(with_g3(10.0, 5000.0, ""));
    REQUIRE(held.error.empty());
    CHECK(held.at(4, 1) == doctest::Approx(1.0));
    const auto off =
        run_mixed(with_g3(10.0, 5000.0, R"(, "ac_check_pv_dispatched": true)"));
    REQUIRE(off.error.empty());
    CHECK(off.stats.converged == 2);
    CHECK(off.at(4, 1) == doctest::Approx(base.at(4, 1)).epsilon(1e-6));
  }
}
