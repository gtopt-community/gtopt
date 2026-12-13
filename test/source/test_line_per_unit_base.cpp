// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_line_per_unit_base.cpp
 * @brief     Per-unit lines (no voltage): R, angle_max_deg and
 * phase_shift_deg on the system base 
 *
 * Under `model_options.line_impedance_units = "pu"` a line without
 * `voltage` carries R / X in p.u. on the system base
 * (`model_options.ac_check_base_mva`, default 100 MVA), as the AC check
 * reads it.  Stamped with V = 1 (a 1 MVA base) its angle would be
 * S_base·rad and three radian / MW inputs would be off by S_base:
 *   - `resistance`: ℓ = R_pu·f² instead of R_pu·f²/S_base;
 *   - `angle_max_deg`: |f| ≤ δ/X_pu instead of S_base·δ/X_pu;
 *   - `phase_shift_deg`: φ [rad] on an S_base·rad angle (100× weak).
 * With the declaration V² = S_base (`PlanningOptionsLP::line_pu_base_mva`):
 * the angle is in rad on every line, and the same network in Ω / kV and
 * in p.u. gives the same LP.
 *
 * Without the declaration a line without voltage keeps the historical
 * V = 1 rule (`x_τ = X` [rad/MW], R / X on a 1 MVA base), so existing
 * cases keep their LP.  The change of base is a pure rescaling: p.u. on
 * S_base (declared), X/V² on 1 MVA (undeclared) and Ω on kV give the
 * same objective, flows and PST effect.
 */

#include <array>
#include <cmath>
#include <cstdint>
#include <format>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/line_lp.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

struct Res
{
  double obj {};
  std::array<double, 3> flow {};  ///< f of l12, l23, l13 [MW]
};

/// Unit convention of the triangle's line impedances.
enum class Units : std::uint8_t
{
  ohm_kv,  ///< Ω on 220 kV (`voltage` set)
  pu,  ///< p.u. on the base, no voltage, `line_impedance_units = "pu"`
  v1,  ///< no voltage, undeclared: X/V² [rad/MW] on a 1 MVA base
};

/// Triangle b1–b2–b3, 220 kV, 150 MW at b2, lines in @p units (p.u. on
/// @p base MVA).  l12 carries R and an angle cap, l13 a phase shifter of
/// @p shift_deg.
Res solve(Units units, double base, double shift_deg, bool angle_cap)
{
  const bool pu = units == Units::pu;
  const double zb = 220.0 * 220.0 / (pu ? base : 1.0);
  const auto z = [&](double ohm)
  { return units == Units::ohm_kv ? ohm : ohm / zb; };
  const std::string v = units == Units::ohm_kv ? R"("voltage": 220, )" : "";
  const std::string decl = pu ? R"("line_impedance_units": "pu", )" : "";
  const std::string cap = angle_cap ? R"(, "angle_max_deg": 3)" : "";
  const auto json = std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": false, "use_kirchhoff": true,
      "line_losses_mode": "piecewise", "loss_segments": 8,
      "scale_objective": 1, "demand_fail_cost": 1000, {}
      "ac_check_base_mva": {}
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
  }},
  "system": {{
    "name": "pu_base",
    "bus_array": [
      {{"uid": 1, "name": "b1", "reference_theta": 0}},
      {{"uid": 2, "name": "b2"}},
      {{"uid": 3, "name": "b3"}}
    ],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": 1, "gcost": 10, "pmax": 500}},
      {{"uid": 2, "name": "g3", "bus": 3, "gcost": 30, "pmax": 500}}
    ],
    "demand_array": [{{"uid": 1, "name": "d2", "bus": 2, "lmax": 150}}],
    "line_array": [
      {{"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, {}
        "resistance": {}, "reactance": {},
        "tmax_ab": 300, "tmax_ba": 300{}}},
      {{"uid": 2, "name": "l23", "bus_a": 2, "bus_b": 3, {}
        "resistance": {}, "reactance": {},
        "tmax_ab": 300, "tmax_ba": 300}},
      {{"uid": 3, "name": "l13", "bus_a": 1, "bus_b": 3, {}
        "resistance": {}, "reactance": {}, "phase_shift_deg": {},
        "tmax_ab": 300, "tmax_ba": 300}}
    ]
  }}
}})",
      decl,
      base,
      v,
      z(20.0),
      z(80.0),
      cap,
      v,
      z(10.0),
      z(60.0),
      v,
      z(10.0),
      z(60.0),
      shift_deg);
  auto planning = gtopt::test_json::planning_from_json_strict(json);
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  REQUIRE(lp.resolve().has_value());
  REQUIRE(lp.is_optimal());
  Res r;
  r.obj = lp.get_obj_value_raw();
  const auto sol = lp.get_col_sol();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto bu = stage.blocks().front().uid();
  for (const auto& line : system_lp.elements<LineLP>()) {
    const auto val = [&](const auto& cols)
    {
      const auto it = cols.find(bu);
      return it == cols.end() ? 0.0 : sol[it->second];
    };
    const auto k = static_cast<std::size_t>(line.uid() - 1);
    r.flow.at(k) = val(line.flows_cols_at(scenario, stage))
        + val(line.flowp_cols_at(scenario, stage))
        - val(line.flown_cols_at(scenario, stage));
  }
  return r;
}

void check_same(const Res& a, const Res& b)
{
  CHECK(a.obj == doctest::Approx(b.obj).epsilon(1e-6));
  for (std::size_t k = 0; k < 3; ++k) {
    CAPTURE(k);
    CHECK(a.flow.at(k) == doctest::Approx(b.flow.at(k)).epsilon(1e-6));
  }
}

}  // namespace

TEST_CASE("Per-unit lines: R, angle cap and PST on the system base")  // NOLINT
{
  for (const double base : {100.0, 50.0}) {
    CAPTURE(base);
    SUBCASE("resistance only")
    {
      check_same(solve(Units::pu, base, 0.0, /*angle_cap=*/false),
                 solve(Units::ohm_kv, base, 0.0, /*angle_cap=*/false));
    }
    SUBCASE("phase shifter")
    {
      const auto pu = solve(Units::pu, base, -8.0, /*angle_cap=*/false);
      const auto phys = solve(Units::ohm_kv, base, -8.0, /*angle_cap=*/false);
      check_same(pu, phys);
      // the shift moves real power: l13 differs from the unshifted case
      const auto pu0 = solve(Units::pu, base, 0.0, /*angle_cap=*/false);
      CHECK(std::abs(pu.flow.at(2) - pu0.flow.at(2)) > 10.0);
    }
    SUBCASE("angle cap")
    {
      const auto pu = solve(Units::pu, base, 0.0, /*angle_cap=*/true);
      const auto phys = solve(Units::ohm_kv, base, 0.0, /*angle_cap=*/true);
      check_same(pu, phys);
      // 3° on X = 80 Ω at 220 kV: |f12| ≤ 220²·0.05236/80 = 31.7 MW
      CHECK(std::abs(pu.flow.at(0)) <= 31.68 + 1e-6);
      CHECK(std::abs(pu.flow.at(0)) > 30.0);  // binding, not ~0.3 MW
    }
  }
}

TEST_CASE("Per-unit base change is a pure rescaling")  // NOLINT
{
  // The same physical network on S_base = 100, 50 or 1 MVA (declared
  // p.u.), as undeclared X/V² on 1 MVA (the historical V = 1 rule), and
  // in Ω on kV: one optimum, one PST flow, one angle-capped flow.  A
  // regression here means a per-unit base change altered the physics
  // (e.g. a PST angle in rad moving S_base times more flow).
  for (const double shift : {0.0, -8.0}) {
    for (const bool cap : {false, true}) {
      CAPTURE(shift);
      CAPTURE(cap);
      const auto phys = solve(Units::ohm_kv, 100.0, shift, cap);
      check_same(solve(Units::v1, 100.0, shift, cap), phys);
      for (const double base : {100.0, 50.0, 1.0}) {
        CAPTURE(base);
        check_same(solve(Units::pu, base, shift, cap), phys);
      }
    }
  }
  // the shift is not a no-op: l13 moves by more than 10 MW
  CHECK(std::abs(solve(Units::v1, 100.0, -8.0, false).flow.at(2)
                 - solve(Units::v1, 100.0, 0.0, false).flow.at(2))
        > 10.0);
}

TEST_CASE("Per-unit lines without the declaration keep V = 1")  // NOLINT
{
  // Undeclared, X / R without voltage are read on a 1 MVA base
  // (x_tau = X): the p.u.-on-100-MVA numbers of the declared case are
  // then 100x larger impedances, a different (weaker-PST) network.  The
  // historical cases (pst_3bus, rad/MW fixtures) rely on this reading.
  const PlanningOptionsLP undeclared {PlanningOptions {}};
  CHECK(undeclared.line_pu_base_mva() == doctest::Approx(1.0));
  PlanningOptions declared_opts;
  declared_opts.model_options.line_impedance_units = OptName {"pu"};
  CHECK(PlanningOptionsLP {declared_opts}.line_pu_base_mva()
        == doctest::Approx(100.0));
  declared_opts.model_options.ac_check_base_mva = 50.0;
  CHECK(PlanningOptionsLP {declared_opts}.line_pu_base_mva()
        == doctest::Approx(50.0));
  declared_opts.model_options.line_impedance_units = OptName {"ohm_kv"};
  CHECK(PlanningOptionsLP {declared_opts}.line_pu_base_mva()
        == doctest::Approx(1.0));

  // The KVL row scale follows: on by default only for declared p.u.
  // (x_tau = X/S_base rows), so undeclared cases keep the natural row.
  CHECK_FALSE(undeclared.kvl_theta_row_scale());
  CHECK_FALSE(PlanningOptionsLP {declared_opts}.kvl_theta_row_scale());
  declared_opts.model_options.line_impedance_units = OptName {"pu"};
  CHECK(PlanningOptionsLP {declared_opts}.kvl_theta_row_scale());
  declared_opts.lp_matrix_options.kvl_theta_row_scale = false;
  CHECK_FALSE(PlanningOptionsLP {declared_opts}.kvl_theta_row_scale());
  PlanningOptions forced;
  forced.lp_matrix_options.kvl_theta_row_scale = true;
  CHECK(PlanningOptionsLP {forced}.kvl_theta_row_scale());
}
