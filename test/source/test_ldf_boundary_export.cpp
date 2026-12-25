// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_ldf_boundary_export.cpp
 * @brief     Power-factor band of the mixed-model boundary branch on
 *            export and its asymmetric limits (#1044)
 *
 * 110 kV bus 1 (source, 50 $/MWh) – 110 kV bus 2 (DC sink) – boundary
 * transformer l2 – 12 kV bus 3 (LinDistFlow zone: load + PMGD).
 * `ldf_voltage_max = 50` kV makes l1 a DC line and l2 the boundary
 * branch; P and Q of l2 flow a→b, i.e. into the zone (Q_in = Q, P_in =
 * P).  The band is −k_cap·p⁺ − k_e·p⁻ ≤ Q_in ≤ k_ind·p⁺ + k_e·p⁻.
 */

#include <cmath>
#include <format>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/bus_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace ldf_bndexp_test
{
namespace
{

/// tan(acos pf)
double bndexp_slope(double pf)
{
  return std::sqrt(1.0 - (pf * pf)) / pf;
}

struct BndexpCase
{
  std::string options {};  ///< extra model_options (leading comma)
  std::string head {R"(, "tmax_ab": 20, "tmax_ba": 20)"};  ///< l2 extras
  double r2 {0.1};  ///< l2 resistance [Ω at 12 kV]
  double x2 {1.0};  ///< l2 reactance [Ω at 12 kV]
  double vmax3 {0.0};  ///< bus 3 vmax_pu (0: unset)
  double sink {10.0};  ///< DC-zone load at bus 2 [MW]
  double load {2.0};  ///< zone load at bus 3 [MW]
  double load_pf {0.98};  ///< its power factor
  double pmgd {8.9};  ///< PMGD pmax at bus 3 [MW]
  double qmin {0.0};  ///< PMGD Q range [MVAr]
  double qmax {0.0};
};

struct BndexpResult
{
  bool optimal {};
  double obj {};
  double p2 {};  ///< l2 active flow a→b (into the zone) [MW]
  double q2 {};  ///< l2 reactive flow a→b [MVAr]
  double pmgd {};  ///< PMGD output [MW]
  double lambda3 {};  ///< bus 3 balance dual (LP only)
};

std::string bndexp_json(const BndexpCase& c)
{
  const std::string vmax =
      c.vmax3 > 0.0 ? std::format(R"(, "vmax_pu": {})", c.vmax3) : "";
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "network_model": "lindistflow",
      "scale_objective": 1, "demand_fail_cost": 1000,
      "ldf_voltage_max": 50{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ldfbndexp",
    "bus_array": [
      {{"uid": 1, "name": "b1", "voltage": 110, "reference_theta": 0}},
      {{"uid": 2, "name": "b2", "voltage": 110}},
      {{"uid": 3, "name": "b3", "voltage": 12{}}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": 50, "pmax": 100,
        "qmin": -100, "qmax": 100}},
      {{"uid": 2, "name": "pmgd", "bus": 3, "gcost": 0, "pmax": {},
        "qmin": {}, "qmax": {}}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "sink", "bus": 2, "lmax": {}}},
      {{"uid": 2, "name": "load", "bus": 3, "lmax": {},
        "power_factor": {}}}
    ],
    "line_array": [
      {{"uid": 1, "name": "l1", "bus_a": 1, "bus_b": 2, "voltage": 110,
        "resistance": 0, "reactance": 10, "tmax_ab": 100, "tmax_ba": 100}},
      {{"uid": 2, "name": "l2", "bus_a": 2, "bus_b": 3, "voltage": 12,
        "resistance": {}, "reactance": {}{}}}
    ]
  }}
}})",
      c.options,
      vmax,
      c.pmgd,
      c.qmin,
      c.qmax,
      c.sink,
      c.load,
      c.load_pf,
      c.r2,
      c.x2,
      c.head);
}

BndexpResult bndexp_solve(const BndexpCase& c)
{
  auto planning = gtopt::test_json::planning_from_json_strict(bndexp_json(c));
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  BndexpResult r;
  const auto res = lp.resolve();
  r.optimal = res.has_value() && lp.is_optimal();
  if (!r.optimal) {
    return r;
  }
  // Physical values: the auto power scaling (#1044 boundary columns
  // included) gives the boundary line's P⁺ / P⁻ columns a non-unit
  // column scale, so the raw LP values are not MW.
  r.obj = lp.get_obj_value();
  const auto sol = lp.get_col_sol();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto buid = stage.blocks().front().uid();
  for (const auto& line : system_lp.elements<LineLP>()) {
    if (line.uid() != Uid {2}) {
      continue;
    }
    const auto& fp = line.flowp_cols_at(scenario, stage);
    const auto& fn = line.flown_cols_at(scenario, stage);
    if (const auto it = fp.find(buid); it != fp.end()) {
      r.p2 += sol[it->second];
    }
    if (const auto it = fn.find(buid); it != fn.end()) {
      r.p2 -= sol[it->second];
    }
    const auto& q = line.qflow_cols_at(scenario, stage);
    if (const auto it = q.find(buid); it != q.end()) {
      r.q2 = sol[it->second];
    }
  }
  for (const auto& g : system_lp.elements<GeneratorLP>()) {
    if (g.uid() != Uid {2}) {
      continue;
    }
    const auto& cols = g.lookup_generation_cols(scenario, stage);
    if (const auto it = cols.find(buid); it != cols.end()) {
      r.pmgd = sol[it->second];
    }
  }
  if (!lp.has_integer_cols()) {
    const auto dual = lp.get_row_dual();
    for (const auto& bus : system_lp.elements<BusLP>()) {
      if (bus.uid() == Uid {3}) {
        r.lambda3 = dual[bus.balance_rows_at(scenario, stage).at(buid)];
      }
    }
  }
  return r;
}

}  // namespace
}  // namespace ldf_bndexp_test

using ldf_bndexp_test::bndexp_slope;
using ldf_bndexp_test::bndexp_solve;
using ldf_bndexp_test::BndexpCase;

TEST_CASE("LinDistFlow boundary band: a PMGD zone exports")  // NOLINT
{
  // PMGD 8.9 MW above a 2 MW load (pf 0.98): 6.9 MW go to the DC sink,
  // the source covers the other 3.1 MW of the 10 MW sink.  The zone
  // draws Q_in = 2·tan(acos 0.98) = 0.406 MVAr while it exports.
  const double q_load = 2.0 * bndexp_slope(0.98);

  SUBCASE("defaults (free export, guard): the head exports")
  {
    const auto r = bndexp_solve({});
    REQUIRE(r.optimal);
    CHECK(r.pmgd == doctest::Approx(8.9));
    CHECK(r.p2 == doctest::Approx(-6.9));
    CHECK(r.q2 == doctest::Approx(q_load));
    CHECK(r.obj == doctest::Approx(50.0 * 3.1));
  }

  SUBCASE("LP relaxation: the head CMg is the system price, not ~0")
  {
    const auto r =
        bndexp_solve({.options = R"(, "ldf_boundary_export_guard": false)"});
    REQUIRE(r.optimal);
    CHECK(r.p2 == doctest::Approx(-6.9));
    CHECK(r.obj == doctest::Approx(50.0 * 3.1));
    CHECK(std::abs(r.lambda3) == doctest::Approx(50.0));
  }

  SUBCASE("unrated head: the pre-#1044 LP, no export on a signed flow")
  {
    // P_in ≥ Q_in / k (k = tan(acos 0.95)): the PMGD is curtailed to
    // 2 − 0.406/k and the source covers the rest.
    const auto r = bndexp_solve({.head = ""});
    REQUIRE(r.optimal);
    const double p_in = q_load / bndexp_slope(0.95);
    CHECK(r.p2 == doctest::Approx(p_in));
    CHECK(r.pmgd == doctest::Approx(2.0 - p_in));
    CHECK(r.obj == doctest::Approx(50.0 * (10.0 + p_in)));
  }

  SUBCASE("signed and directional flow columns give the same optimum")
  {
    // `linear` losses with a negligible loss factor: P⁺ / P⁻ columns
    // (the band maps onto them) instead of the signed lossless column.
    const auto split = bndexp_solve({
        .options = R"(, "use_line_losses": true,
                      "line_losses_mode": "linear")",
        .head = R"(, "tmax_ab": 20, "tmax_ba": 20, "lossfactor": 1e-9)",
    });
    const auto sgn = bndexp_solve({});
    REQUIRE(split.optimal);
    REQUIRE(sgn.optimal);
    CHECK(split.obj == doctest::Approx(sgn.obj).epsilon(1e-6));
    CHECK(split.p2 == doctest::Approx(sgn.p2).epsilon(1e-6));
    CHECK(split.q2 == doctest::Approx(sgn.q2).epsilon(1e-6));
  }
}

TEST_CASE("LinDistFlow boundary band: export band vs free")  // NOLINT
{
  // Voltage rise: the export E raises w_3 = 1 + a·E − b·Q_in with
  // a = 2r/V², b = 2x/V² (r = 1, x = 2 Ω at 12 kV); vmax 1.02 p.u. caps
  // it at c = 1.02² − 1.  The PMGD absorbs Q (qmin −10) to export more.
  constexpr double a = 2.0 / 144.0;
  constexpr double b = 4.0 / 144.0;
  constexpr double c = (1.02 * 1.02) - 1.0;
  const BndexpCase base {
      .r2 = 1.0,
      .x2 = 2.0,
      .vmax3 = 1.02,
      .sink = 20.0,
      .load_pf = 1.0,
      .pmgd = 15.0,
      .qmin = -10.0,
  };

  SUBCASE("free: the whole PMGD exports, Q bounded by the polygon only")
  {
    const auto r = bndexp_solve(base);
    REQUIRE(r.optimal);
    CHECK(r.p2 == doctest::Approx(-13.0));
    CHECK(r.q2 >= (((a * 13.0) - c) / b) - 1e-6);
    CHECK(r.obj == doctest::Approx(50.0 * 7.0));
  }

  SUBCASE("band: Q_in ≤ k·p⁻ binds and curtails the export")
  {
    // E·a − b·k·E = c  →  E = c / (a − b·k)
    const double k = bndexp_slope(0.95);
    const double e = c / (a - (b * k));
    auto cs = base;
    cs.options = R"(, "ldf_boundary_export_q": "band")";
    const auto r = bndexp_solve(cs);
    REQUIRE(r.optimal);
    CHECK(r.p2 == doctest::Approx(-e));
    CHECK(r.q2 == doctest::Approx(k * e));
    CHECK(r.obj == doctest::Approx(50.0 * (20.0 - e)));
  }

  SUBCASE("band without the guard: the LP relaxation voids the band")
  {
    // The band is not convex: raising p⁺ and p⁻ together by δ widens
    // it by 2k·δ at no cost, so the LP relaxation exports the whole
    // PMGD as under `free`.  This is why the guard is the default.
    auto cs = base;
    cs.options = R"(, "ldf_boundary_export_q": "band",
                     "ldf_boundary_export_guard": false)";
    const auto r = bndexp_solve(cs);
    REQUIRE(r.optimal);
    CHECK(r.p2 == doctest::Approx(-13.0));
  }
}

TEST_CASE("LinDistFlow boundary band: asymmetric import limits")  // NOLINT
{
  // Zone load 5 MW (pf 1) and a free PMGD of 5 MW with a fixed Q: the
  // band sets the smallest import P_in = |Q_in| / k, so the PMGD
  // produces 5 − P_in.  No export is possible (PMGD ≤ load).
  const auto run = [](double qfix, std::string_view extra)
  {
    return bndexp_solve({
        .options = std::string {extra},
        .sink = 0.0,
        .load = 5.0,
        .load_pf = 1.0,
        .pmgd = 5.0,
        .qmin = qfix,
        .qmax = qfix,
    });
  };
  constexpr auto asym =
      R"(, "ldf_boundary_pf_ind": 0.93, "ldf_boundary_pf_cap": 0.96)";

  SUBCASE("capacitive: the PMGD injects 1 MVAr, Q_in = −1 ≥ −k_cap·p⁺")
  {
    const auto r = run(1.0, asym);
    REQUIRE(r.optimal);
    const double p_in = 1.0 / bndexp_slope(0.96);
    CHECK(r.q2 == doctest::Approx(-1.0));
    CHECK(r.p2 == doctest::Approx(p_in));
    CHECK(r.obj == doctest::Approx(50.0 * p_in));
  }

  SUBCASE("inductive: the PMGD absorbs 1 MVAr, Q_in = 1 ≤ k_ind·p⁺")
  {
    const auto r = run(-1.0, asym);
    REQUIRE(r.optimal);
    const double p_in = 1.0 / bndexp_slope(0.93);
    CHECK(r.q2 == doctest::Approx(1.0));
    CHECK(r.p2 == doctest::Approx(p_in));
    CHECK(r.obj == doctest::Approx(50.0 * p_in));
  }

  SUBCASE("unset pf_ind / pf_cap fall back to ldf_boundary_pf")
  {
    const auto ind = run(-1.0, R"(, "ldf_boundary_pf": 0.9)");
    const auto cap = run(1.0, R"(, "ldf_boundary_pf": 0.9)");
    REQUIRE(ind.optimal);
    REQUIRE(cap.optimal);
    const double p_in = 1.0 / bndexp_slope(0.9);
    CHECK(ind.p2 == doctest::Approx(p_in));
    CHECK(cap.p2 == doctest::Approx(p_in));
  }

  SUBCASE("the free export term does not loosen the import band")
  {
    // A zone that cannot export: free (k_e = 100) and band agree.
    const auto fr = run(-1.0, asym);
    const auto bd =
        run(-1.0, std::format(R"({}, "ldf_boundary_export_q": "band")", asym));
    REQUIRE(fr.optimal);
    REQUIRE(bd.optimal);
    CHECK(fr.obj == doctest::Approx(bd.obj));
  }
}
