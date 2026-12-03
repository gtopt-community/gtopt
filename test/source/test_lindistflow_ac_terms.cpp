// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lindistflow_ac_terms.cpp
 * @brief     AC correction terms of the LinDistFlow rows
 *            (`Line.ldf_drop_offset`, `Line.ldf_{p,q}loss_{a,b}`,
 *            `Capacitor.ldf_vsq`) fed back by the sequential-LP loop
 *
 * Two-bus feeder: slack `s` (|V| = 1 p.u., 10 kV) —line r = 1, x = 2 Ω→
 * bus `b` with a 1 MW + 0.75 MVAr load.  The exact AC point (full
 * DistFlow, solved by fixed point on V_b = V_s − z·I):
 *
 *   ℓ   = |S_b|²/|V_b|² = 0.0164616308 kA²   (Σ over phases)
 *   w_b = 0.9491769185                       (plain LinDistFlow: 0.95)
 *   P_a = 1 + r·ℓ,  Q_a = 0.75 + x·ℓ
 *
 * and the DistFlow drop w_b = w_a − 2(r·P_a + x·Q_a)/V² + |z|²ℓ/V².
 * Feeding ℓ back as ldf_drop_offset = 5ℓ/100, ldf_ploss_b = ℓ,
 * ldf_qloss_b = 2ℓ makes the LP hold that AC point exactly.
 */

#include <format>
#include <string>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/bus_lp.hpp>
#include <gtopt/capacitor_lp.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace ldf_ac_terms
{
namespace
{

constexpr double ell = 0.01646163080467101;  // AC branch current² [kA²]
constexpr double w_ac = 0.9491769184597666;  // AC |V_b|² [p.u.²]

struct Case
{
  std::string model {R"(, "network_model": "lindistflow")"};
  std::string bus_b {};
  std::string line {};  ///< extra fields of line l
  std::string lines {};  ///< extra line objects (leading comma)
  std::string arrays {};  ///< extra system arrays (leading comma)
};

std::string case_json(const Case& c)
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false,
      "scale_objective": 1, "demand_fail_cost": 1000{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ldf_ac",
    "bus_array": [
      {{"uid": 1, "name": "s", "voltage": 10, "reference_theta": 0}},
      {{"uid": 2, "name": "b", "voltage": 10{}}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": 50, "pmax": 100,
        "qmin": -100, "qmax": 100}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "d", "bus": 2, "lmax": 1, "power_factor": 0.8}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l", "bus_a": 1, "bus_b": 2, "voltage": 10,
        "resistance": 1.0, "reactance": 2.0{}}}{}
    ]{}
  }}
}})",
      c.model,
      c.bus_b,
      c.line,
      c.lines,
      c.arrays);
}

struct Out
{
  bool optimal {};
  double obj {};
  int ncols {};
  int nrows {};
  double w_b {};
  double p_l1 {};  ///< active flow of line l
  double q_l1 {};  ///< reactive flow of line l
  bool has_vsq {};
};

Out run(const Case& c)
{
  auto planning =
      daw::json::from_json<Planning>(case_json(c), StrictParsePolicy);
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  Out r;
  r.ncols = static_cast<int>(lp.get_numcols());
  r.nrows = static_cast<int>(lp.get_numrows());
  REQUIRE(lp.resolve().has_value());
  r.optimal = lp.is_optimal();
  r.obj = lp.get_obj_value_raw();
  const auto sol = lp.get_col_sol_raw();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto buid = stage.blocks().front().uid();
  for (const auto& bus : system_lp.elements<BusLP>()) {
    const auto& w = bus.vsq_cols_at(scenario, stage);
    if (const auto it = w.find(buid); it != w.end() && bus.uid() == Uid {2}) {
      r.has_vsq = true;
      r.w_b = sol[it->second];
    }
  }
  for (const auto& line : system_lp.elements<LineLP>()) {
    if (line.uid() != Uid {1}) {
      continue;
    }
    const auto& fp = line.flowp_cols_at(scenario, stage);
    const auto& fn = line.flown_cols_at(scenario, stage);
    if (const auto it = fp.find(buid); it != fp.end()) {
      r.p_l1 += sol[it->second];
    }
    if (const auto it = fn.find(buid); it != fn.end()) {
      r.p_l1 -= sol[it->second];
    }
    const auto& q = line.qflow_cols_at(scenario, stage);
    if (const auto it = q.find(buid); it != q.end()) {
      r.q_l1 = sol[it->second];
    }
  }
  return r;
}

/// The three line terms of the exact AC point, booked at bus b.
std::string ac_point_fields()
{
  return std::format(
      R"(, "ldf_drop_offset": {}, "ldf_ploss_b": {}, "ldf_qloss_b": {})",
      5.0 * ell / 100.0,
      ell,
      2.0 * ell);
}

}  // namespace
}  // namespace ldf_ac_terms

using namespace ldf_ac_terms;

TEST_CASE("LinDistFlow AC terms: unset fields keep the plain rows")  // NOLINT
{
  const auto plain = run(Case {});
  REQUIRE(plain.optimal);
  CHECK(plain.w_b == doctest::Approx(0.95));
  // zero-valued terms are no terms: same LP size, same optimum
  const auto zero = run(Case {
      .line = R"(, "ldf_drop_offset": 0, "ldf_ploss_b": 0,
                 "ldf_qloss_a": 0)",
  });
  REQUIRE(zero.optimal);
  CHECK(zero.ncols == plain.ncols);
  CHECK(zero.nrows == plain.nrows);
  CHECK(zero.w_b == doctest::Approx(0.95));
  CHECK(zero.obj == doctest::Approx(plain.obj));
}

TEST_CASE("LinDistFlow AC terms reproduce the AC point")  // NOLINT
{
  SUBCASE("all three terms: the exact DistFlow solution")
  {
    const auto r = run(Case {.line = ac_point_fields()});
    REQUIRE(r.optimal);
    CHECK(r.w_b == doctest::Approx(w_ac).epsilon(1e-9));
    CHECK(r.p_l1 == doctest::Approx(1.0 + ell));
    CHECK(r.q_l1 == doctest::Approx(0.75 + (2.0 * ell)));
    CHECK(r.obj == doctest::Approx(50.0 * (1.0 + ell)));
  }

  SUBCASE("losses alone overshoot, the offset alone undershoots")
  {
    // losses raise the sending-end flows: w_b = 1 − 2(P_a + 2Q_a)/100
    const auto loss = run(Case {
        .line = std::format(
            R"(, "ldf_ploss_b": {}, "ldf_qloss_b": {})", ell, 2.0 * ell),
    });
    REQUIRE(loss.optimal);
    const double w_loss =
        1.0 - (2.0 * ((1.0 + ell) + (2.0 * (0.75 + (2.0 * ell)))) / 100.0);
    CHECK(loss.w_b == doctest::Approx(w_loss));
    CHECK(loss.w_b < w_ac);
    const auto off = run(Case {
        .line = std::format(R"(, "ldf_drop_offset": {})", 5.0 * ell / 100.0),
    });
    REQUIRE(off.optimal);
    CHECK(off.w_b == doctest::Approx(0.95 + (5.0 * ell / 100.0)));
    CHECK(off.p_l1 == doctest::Approx(1.0));
  }

  SUBCASE("bus-a losses are drawn at the sending bus")
  {
    // reverse booking (a flow B→A would book its loss at A): the line
    // still carries 1 MW, the source pays for the 0.1 MW withdrawal
    const auto r = run(Case {.line = R"(, "ldf_ploss_a": 0.1)"});
    REQUIRE(r.optimal);
    CHECK(r.p_l1 == doctest::Approx(1.0));
    CHECK(r.w_b == doctest::Approx(0.95));
    CHECK(r.obj == doctest::Approx(50.0 * 1.1));
    const auto q = run(Case {.line = R"(, "ldf_qloss_a": 0.5)"});
    REQUIRE(q.optimal);
    CHECK(q.q_l1 == doctest::Approx(0.75));
  }

  SUBCASE("a negative loss is an injection")
  {
    const auto r = run(Case {.line = R"(, "ldf_ploss_b": -0.2)"});
    REQUIRE(r.optimal);
    CHECK(r.p_l1 == doctest::Approx(0.8));
    CHECK(r.obj == doctest::Approx(50.0 * 0.8));
  }

  SUBCASE("the AC point holds vmin that plain LinDistFlow would miss")
  {
    // vmin² = 0.9495 sits between w_ac and 0.95: plain LinDistFlow
    // serves the whole load, the AC-corrected rows shed a little
    const std::string vband = R"(, "vmin_pu": 0.974422, "vmax_pu": 1.05)";
    const auto plain = run(Case {.bus_b = vband});
    REQUIRE(plain.optimal);
    CHECK(plain.p_l1 == doctest::Approx(1.0));
    const auto corr = run(Case {.bus_b = vband, .line = ac_point_fields()});
    REQUIRE(corr.optimal);
    CHECK(corr.w_b >= (0.974422 * 0.974422) - 1e-9);
    CHECK(corr.obj > plain.obj + 1.0);
  }

  SUBCASE("dc model ignores the terms")
  {
    const auto r = run(Case {.model = "", .line = ac_point_fields()});
    REQUIRE(r.optimal);
    CHECK_FALSE(r.has_vsq);
    CHECK(r.obj == doctest::Approx(50.0));
  }
}

TEST_CASE("LinDistFlow AC terms on switched and replaced lines")  // NOLINT
{
  const std::string rated = R"(, "tmax_ab": 5, "tmax_ba": 5)";
  const std::string vband = R"(, "vmin_pu": 0.98, "vmax_pu": 1.05)";

  SUBCASE("closed switch keeps the offset in its relaxed drop rows")
  {
    const auto r = run(Case {
        .line = rated + R"(, "switchable": true, "ldf_drop_offset": 0.004)",
    });
    REQUIRE(r.optimal);
    CHECK(r.w_b == doctest::Approx(0.954));
  }

  SUBCASE("built alternative: its offset and losses, not the old line's")
  {
    // alt r = 0.4, x = 0.8 carrying 1 + 0.1 (its booked loss at b) MW
    // and 0.75 MVAr: drop 2(0.4·1.1 + 0.8·0.75)/100 = 0.0208, so
    // w_b = 1 − 0.0208 + 0.005; the old line's terms vanish with it,
    // the alternative's are scaled by α = 1
    const auto alt = std::string(
        R"(, {"uid": 2, "name": "alt", "bus_a": 1, "bus_b": 2,
              "voltage": 10, "resistance": 0.4, "reactance": 0.8,
              "capacity": 0, "expcap": 5, "expmod": 1,
              "integer_expmod": true, "annual_capcost": 1752,
              "replaces": "l", "ldf_drop_offset": 0.005,
              "ldf_ploss_b": 0.1})");
    const auto r = run(Case {
        .bus_b = vband,
        .line = rated + R"(, "ldf_drop_offset": -0.5)",
        .lines = alt,
    });
    REQUIRE(r.optimal);
    CHECK(r.p_l1 == doctest::Approx(0.0));
    CHECK(r.w_b == doctest::Approx(0.9842));
    CHECK(r.obj == doctest::Approx((50.0 * 1.1) + 1.0));
  }

  SUBCASE("unbuilt candidate books none of its losses")
  {
    const auto cand = std::string(
        R"(, {"uid": 2, "name": "x2", "bus_a": 1, "bus_b": 2,
              "voltage": 10, "resistance": 1, "reactance": 2,
              "capacity": 0, "expcap": 5, "expmod": 1,
              "integer_expmod": true, "annual_capcost": 1e9,
              "ldf_ploss_b": 0.3, "ldf_drop_offset": 0.01})");
    const auto r = run(Case {.line = rated, .lines = cand});
    REQUIRE(r.optimal);
    CHECK(r.obj == doctest::Approx(50.0));
    CHECK(r.w_b == doctest::Approx(0.95));
  }
}

TEST_CASE("LinDistFlow capacitor at the AC voltage (ldf_vsq)")  // NOLINT
{
  const auto bank = [](const std::string& extra)
  {
    return std::format(
        R"(, "capacitor_array": [{{"uid": 1, "name": "c", "bus": 2,
             "capacity": 0.5{}}}])",
        extra);
  };
  SUBCASE("unset: q·n·vmin², 1 without vmin")
  {
    // Qc = 0.5 → Q = 0.25 → w_b = 1 − 0.02 − 0.04·0.25 = 0.97
    const auto r = run(Case {.arrays = bank("")});
    REQUIRE(r.optimal);
    CHECK(r.q_l1 == doctest::Approx(0.25));
    CHECK(r.w_b == doctest::Approx(0.97));
  }
  SUBCASE("ldf_vsq replaces the voltage the bank injects at")
  {
    // Qc = 0.5·0.9 = 0.45 → Q = 0.3 → w_b = 1 − 0.02 − 0.012 = 0.968
    const auto r = run(Case {.arrays = bank(R"(, "ldf_vsq": 0.9)")});
    REQUIRE(r.optimal);
    CHECK(r.q_l1 == doctest::Approx(0.3));
    CHECK(r.w_b == doctest::Approx(0.968));
  }
  SUBCASE("ldf_vsq overrides the conservative vmin²")
  {
    const auto r = run(Case {
        .bus_b = R"(, "vmin_pu": 0.9, "vmax_pu": 1.1)",
        .arrays = bank(R"(, "ldf_vsq": [[1.0]])"),
    });
    REQUIRE(r.optimal);
    CHECK(r.q_l1 == doctest::Approx(0.25));
  }
}
