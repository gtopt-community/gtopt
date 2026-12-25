// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lindistflow_coupled.cpp
 * @brief     Three-phase LinDistFlow (`ldf_phase_model = "coupled"`)
 *
 * A three-phase section on a per-phase network: the slack bus `s`
 * (|V| = 1 p.u., 10 kV) feeds the phase buses `b_a`, `b_b`, `b_c`
 * through one line per phase conductor (self r = 1 Ω, x = 2 Ω; mutual
 * Z_m on every pair), with a load per phase.  The coupled rows give
 *
 *   w_φ = 1 − 2·Re[ Σ_ψ Z_φψ·conj(S_ψ)·e^{j(θ_ψ − θ_φ)} ] / V²,
 *
 * θ = 0, −120°, +120°, evaluated below with std::complex as the
 * closed-form reference (independent of the real coefficients the LP
 * builder expands).  See an internal design note.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <format>
#include <numbers>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/bus_lp.hpp>
#include <gtopt/lindistflow.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr double kv = 10.0;
constexpr double r_self = 1.0;
constexpr double x_self = 2.0;

struct Section
{
  std::string phase_model {"coupled"};
  std::array<double, 3> p {1.0, 0.5, 0.2};  ///< load per phase [MW]
  double pf {0.8};
  double rm {0.3};  ///< mutual resistance [Ω]
  double xm {0.9};  ///< mutual reactance [Ω]
  bool mutual_fields {true};
  std::string extra_line {};  ///< extra fields of line `l_a`
  std::string loops {};  ///< extra model options (leading comma)
};

std::string section_json(const Section& s)
{
  constexpr std::array<const char*, 3> ph {"a", "b", "c"};
  std::string buses =
      R"({"uid": 1, "name": "s", "voltage": 10, "reference_theta": 0})";
  std::string demands;
  std::string lines;
  for (std::size_t k = 0; k < 3; ++k) {
    const std::size_t other1 = (k + 1) % 3;
    const std::size_t other2 = (k + 2) % 3;
    buses += std::format(
        R"(, {{"uid": {}, "name": "b_{}", "voltage": 10}})", 2 + k, ph[k]);
    demands += std::format(
        R"({}{{"uid": {}, "name": "d_{}", "bus": {}, "lmax": {},
            "power_factor": {}}})",
        k == 0 ? "" : ", ",
        1 + k,
        ph[k],
        2 + k,
        s.p[k],
        s.pf);
    std::string mutual;
    if (s.mutual_fields) {
      mutual = std::format(
          R"(, "ldf_phase": "{}", "ldf_mutual_lines": ["l_{}", "l_{}"],
              "ldf_mutual_resistance": [{}, {}],
              "ldf_mutual_reactance": [{}, {}])",
          ph[k],
          ph[other1],
          ph[other2],
          s.rm,
          s.rm,
          s.xm,
          s.xm);
    }
    lines += std::format(
        R"({}{{"uid": {}, "name": "l_{}", "bus_a": 1, "bus_b": {},
            "voltage": 10, "resistance": {}, "reactance": {}{}{}}})",
        k == 0 ? "" : ", ",
        1 + k,
        ph[k],
        2 + k,
        r_self,
        x_self,
        mutual,
        k == 0 ? s.extra_line : "");
  }
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "use_line_losses": false, "scale_objective": 1,
      "demand_fail_cost": 1000, "network_model": "lindistflow",
      "ldf_phase_model": "{}"{}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "ldf3ph",
    "bus_array": [{}],
    "generator_array": [
      {{"uid": 1, "name": "src", "bus": 1, "gcost": 50, "pmax": 100,
        "qmin": -100, "qmax": 100}}
    ],
    "demand_array": [{}],
    "line_array": [{}]
  }}
}})",
      s.phase_model,
      s.loops,
      buses,
      demands,
      lines);
}

struct LdfCoupledResult
{
  bool optimal {};
  double obj {};
  std::array<double, 3> w {};  ///< w of b_a, b_b, b_c
};

LdfCoupledResult solve(const Section& s)
{
  auto planning = gtopt::test_json::planning_from_json_strict(section_json(s));
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  auto res = lp.resolve();
  REQUIRE(res.has_value());
  LdfCoupledResult r;
  r.optimal = lp.is_optimal();
  r.obj = lp.get_obj_value_raw();
  const auto sol = lp.get_col_sol_raw();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto buid = stage.blocks().front().uid();
  for (const auto& bus : system_lp.elements<BusLP>()) {
    const auto& w = bus.vsq_cols_at(scenario, stage);
    const auto uid = bus.uid();
    if (const auto it = w.find(buid); it != w.end() && uid >= 2 && uid <= 4) {
      r.w.at(static_cast<std::size_t>(uid - 2)) = sol[it->second];
    }
  }
  return r;
}

/// Closed form of the coupled rows with std::complex.
std::array<double, 3> closed_form(const Section& s)
{
  using cd = std::complex<double>;
  const double tq = std::tan(std::acos(s.pf));
  std::array<double, 3> w {};
  for (std::size_t f = 0; f < 3; ++f) {
    cd sum {0.0, 0.0};
    for (std::size_t g = 0; g < 3; ++g) {
      const double p = s.p[g];
      const cd sflow {p, p * tq};
      const cd z = f == g ? cd {r_self, x_self} : cd {s.rm, s.xm};
      const double delta = ldf_phase_angle(static_cast<int>(g))
          - ldf_phase_angle(static_cast<int>(f));
      sum += z * std::conj(sflow) * std::polar(1.0, delta);
    }
    w[f] = 1.0 - (2.0 * sum.real() / (kv * kv));
  }
  return w;
}

}  // namespace

TEST_CASE("ldf_phase helpers")  // NOLINT
{
  CHECK(ldf_phase_index("a").value_or(-1) == 0);
  CHECK(ldf_phase_index("B").value_or(-1) == 1);
  CHECK(ldf_phase_index("c").value_or(-1) == 2);
  CHECK_FALSE(ldf_phase_index("ab").has_value());
  CHECK_FALSE(ldf_phase_index("n").has_value());
  CHECK(ldf_phase_angle(0) == doctest::Approx(0.0));
  CHECK(ldf_phase_angle(1) == doctest::Approx(-2.0 * std::numbers::pi / 3.0));
  CHECK(ldf_phase_angle(2) == doctest::Approx(2.0 * std::numbers::pi / 3.0));

  SUBCASE("delta 0 gives the self terms")
  {
    const auto c = ldf_mutual_coef(1.0, 2.0, 0.0);
    CHECK(c.drop_p == doctest::Approx(2.0));
    CHECK(c.drop_q == doctest::Approx(4.0));
    CHECK(c.angle_p == doctest::Approx(2.0));
    CHECK(c.angle_q == doctest::Approx(-1.0));
  }
  SUBCASE("delta -120 deg: -r + sqrt3 x, -x - sqrt3 r (Arnold et al.)")
  {
    const auto c = ldf_mutual_coef(0.3, 0.9, -2.0 * std::numbers::pi / 3.0);
    const double s3 = std::numbers::sqrt3;
    CHECK(c.drop_p == doctest::Approx(-0.3 + (s3 * 0.9)));
    CHECK(c.drop_q == doctest::Approx(-0.9 - (s3 * 0.3)));
  }
}

TEST_CASE("LinDistFlow coupled three-phase section")  // NOLINT
{
  SUBCASE("unbalanced loads match the complex closed form")
  {
    const Section s {};
    const auto r = solve(s);
    REQUIRE(r.optimal);
    const auto ref = closed_form(s);
    for (std::size_t k = 0; k < 3; ++k) {
      CHECK(r.w[k] == doctest::Approx(ref[k]).epsilon(1e-9));
    }
  }

  SUBCASE("neutral shift: one loaded phase lifts the next one")
  {
    // Only phase b loaded at unity pf, P_b = 1 MW:
    // w_a = 1 − 2(rm·cos(−120°) − xm·sin(−120°))/100 = 0.98741154,
    // w_c = 1 − 2(rm·cos(120°) − xm·sin(120°))/100 = 1.01858846 (> 1).
    const auto r = solve(Section {.p = {0.0, 1.0, 0.0}, .pf = 1.0});
    REQUIRE(r.optimal);
    CHECK(r.w[0] == doctest::Approx(0.987411542).epsilon(1e-8));
    CHECK(r.w[1] == doctest::Approx(0.98));
    CHECK(r.w[2] == doctest::Approx(1.018588458).epsilon(1e-8));
  }

  SUBCASE("balanced loads reduce to the positive-sequence drop")
  {
    // w = 1 − 2((r − rm)·P + (x − xm)·Q)/V², P = 1, Q = 0.75.
    const auto r = solve(Section {.p = {1.0, 1.0, 1.0}});
    REQUIRE(r.optimal);
    const double w = 1.0 - (2.0 * ((0.7 * 1.0) + (1.1 * 0.75)) / 100.0);
    for (std::size_t k = 0; k < 3; ++k) {
      CHECK(r.w[k] == doctest::Approx(w));
    }
  }

  SUBCASE("zero mutuals: parity with the balanced phase model")
  {
    for (const auto& p :
         {std::array {1.0, 1.0, 1.0}, std::array {1.0, 0.5, 0.2}})
    {
      const auto c = solve(Section {.p = p, .rm = 0.0, .xm = 0.0});
      const auto b = solve(
          Section {.phase_model = "balanced", .p = p, .rm = 0.0, .xm = 0.0});
      const auto plain = solve(
          Section {.phase_model = "balanced", .p = p, .mutual_fields = false});
      REQUIRE(c.optimal);
      CHECK(c.obj == doctest::Approx(b.obj));
      CHECK(c.obj == doctest::Approx(plain.obj));
      for (std::size_t k = 0; k < 3; ++k) {
        CHECK(c.w[k] == doctest::Approx(b.w[k]));
        CHECK(c.w[k] == doctest::Approx(plain.w[k]));
        CHECK(c.w[k]
              == doctest::Approx(
                  1.0 - ((2.0 * (p[k] + (2.0 * 0.75 * p[k]))) / 100.0)));
      }
    }
  }

  SUBCASE("balanced phase model ignores the mutual fields")
  {
    const Section s {.phase_model = "balanced"};
    const auto r = solve(s);
    const auto plain =
        solve(Section {.phase_model = "balanced", .mutual_fields = false});
    REQUIRE(r.optimal);
    for (std::size_t k = 0; k < 3; ++k) {
      CHECK(r.w[k] == doctest::Approx(plain.w[k]));
    }
    CHECK(r.w[0] == doctest::Approx(1.0 - (2.0 * (1.0 + 1.5) / 100.0)));
  }

  SUBCASE("loop rows on: the radial section is unchanged")
  {
    const Section s {.loops = R"(, "ldf_loop_rows": "auto")"};
    const auto r = solve(s);
    REQUIRE(r.optimal);
    const auto ref = closed_form(s);
    for (std::size_t k = 0; k < 3; ++k) {
      CHECK(r.w[k] == doctest::Approx(ref[k]).epsilon(1e-9));
    }
  }

  SUBCASE("a switchable coupled line is rejected")
  {
    CHECK_THROWS(solve(Section {.extra_line = R"(, "switchable": true)"}));
  }
}

TEST_CASE("line_ldf_phase_coupling validation")  // NOLINT
{
  const auto errors_of = [](const Section& s,
                            std::string_view patch_from,
                            std::string_view patch_to)
  {
    auto json = section_json(s);
    if (!patch_from.empty()) {
      const auto pos = json.find(patch_from);
      REQUIRE(pos != std::string::npos);
      json.replace(pos, patch_from.size(), patch_to);
    }
    auto planning = gtopt::test_json::planning_from_json_strict(json);
    return validate_planning(planning);
  };
  const auto has = [](const ValidationResult& r, std::string_view text)
  {
    return std::ranges::any_of(
        r.errors, [&](const std::string& e) { return e.contains(text); });
  };

  SUBCASE("a valid section passes")
  {
    const auto r = errors_of(Section {}, "", "");
    CHECK_FALSE(has(r, "ldf_"));
  }
  SUBCASE("unknown phase label")
  {
    const auto r =
        errors_of(Section {}, R"("ldf_phase": "a")", R"("ldf_phase": "x")");
    CHECK(has(r, "ldf_phase 'x'"));
  }
  SUBCASE("unequal array lengths")
  {
    const auto r = errors_of(Section {},
                             R"("ldf_mutual_resistance": [0.3, 0.3])",
                             R"("ldf_mutual_resistance": [0.3])");
    CHECK(has(r, "same length"));
  }
  SUBCASE("unknown partner")
  {
    const auto r =
        errors_of(Section {}, R"(["l_b", "l_c"])", R"(["l_b", "l_zz"])");
    CHECK(has(r, "is not a line"));
  }
  SUBCASE("partner on the same phase")
  {
    const auto r =
        errors_of(Section {}, R"("ldf_phase": "b")", R"("ldf_phase": "a")");
    CHECK(has(r, "same phase"));
  }
  SUBCASE("unknown ldf_phase_model value")
  {
    const auto r = errors_of(Section {},
                             R"("ldf_phase_model": "coupled")",
                             R"("ldf_phase_model": "mutual")");
    CHECK(has(r, "ldf_phase_model"));
  }
  SUBCASE("coupling data under balanced warns")
  {
    const auto r = errors_of(Section {.phase_model = "balanced"}, "", "");
    CHECK(std::ranges::any_of(r.warnings,
                              [](const std::string& w)
                              { return w.contains("ldf_mutual_"); }));
  }
}
