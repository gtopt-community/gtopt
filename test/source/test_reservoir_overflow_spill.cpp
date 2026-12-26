// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_reservoir_overflow_spill.cpp
 * @brief     Overflow-only reservoir spill (`Reservoir.spill_mode`) and the
 *            net-drawdown discharge limit (`ReservoirDischargeLimit.
 *            applies_to = net_drawdown`).
 *
 * Fixture (flow_conversion_rate = 1, 1 h blocks, so volumes equal flows):
 *
 *     inflow I ──► j_up [R: emin 0, emax 100, eini E0, spillway Q]
 *                   │ ww_up (turbine T1, pf 1, cap 10 m³/s via RDL)
 *                   ▼
 *                 j_down ◄── R drain (only when spill_junction = j_down)
 *                   │ ww_down (turbine T2, pf 1)
 *                   ▼
 *                 j_sea (drain)
 *
 * One bus, demand D, a 100 $/MWh thermal backup, free hydro.  The
 * "Ralco bypass": T1 is capped at 10 m³/s, so with a FREE, ROUTED drain the
 * LP spills water below the crest to feed T2 instead.
 */

#include <algorithm>
#include <format>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/monolithic_method.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

struct SpillCase
{
  double eini {30.0};
  double inflow {0.0};
  double demand {100.0};
  double spillway {200.0};
  bool routed {true};
  std::string spill_mode {};  // empty: unset (model default "free")
  std::string extra_reservoir {};  // extra JSON members of the reservoir
  std::string applies_to {};  // empty: unset ("turbine")
  std::string model_extra {};  // extra JSON members of model_options
};

[[nodiscard]] auto spill_case_json(const SpillCase& c) -> std::string
{
  const auto mode = c.spill_mode.empty()
      ? std::string {}
      : std::format(R"(, "spill_mode": "{}")", c.spill_mode);
  const auto route =
      c.routed ? std::string {R"(, "spill_junction": 2)"} : std::string {};
  const auto scope = c.applies_to.empty()
      ? std::string {}
      : std::format(R"(, "applies_to": "{}")", c.applies_to);
  return std::format(
      R"({{
  "options": {{
    "model_options": {{
      "demand_fail_cost": 1000, "use_single_bus": true,
      "scale_objective": 1{0}
    }}
  }},
  "simulation": {{
    "block_array": [ {{ "uid": 1, "duration": 1 }} ],
    "stage_array": [ {{ "uid": 1, "first_block": 0, "count_block": 1 }} ],
    "scenario_array": [ {{ "uid": 1 }} ]
  }},
  "system": {{
    "name": "overflow_spill",
    "bus_array": [ {{ "uid": 1, "name": "b1" }} ],
    "demand_array": [
      {{ "uid": 1, "name": "d1", "bus": 1, "capacity": {1} }} ],
    "generator_array": [
      {{ "uid": 1, "name": "g_up", "bus": 1, "gcost": 0, "capacity": 1000 }},
      {{ "uid": 2, "name": "g_down", "bus": 1, "gcost": 0,
         "capacity": 1000 }},
      {{ "uid": 3, "name": "thermal", "bus": 1, "gcost": 100,
         "capacity": 1000 }} ],
    "junction_array": [
      {{ "uid": 1, "name": "j_up" }},
      {{ "uid": 2, "name": "j_down" }},
      {{ "uid": 3, "name": "j_sea", "drain": true }} ],
    "waterway_array": [
      {{ "uid": 1, "name": "ww_up", "junction_a": 1, "junction_b": 2,
         "fmin": 0, "fmax": 500 }},
      {{ "uid": 2, "name": "ww_down", "junction_a": 2, "junction_b": 3,
         "fmin": 0, "fmax": 500 }} ],
    "flow_array": [
      {{ "uid": 1, "name": "inflow", "direction": 1, "junction": 1,
         "discharge": {2} }} ],
    "reservoir_array": [
      {{ "uid": 1, "name": "R", "junction": 1, "capacity": 100,
         "emin": 0, "emax": 100, "eini": {3},
         "fmin": -1000, "fmax": 1000, "flow_conversion_rate": 1.0,
         "spillway_capacity": {4}, "spillway_cost": 0
         {5}{6}{7} }} ],
    "reservoir_discharge_limit_array": [
      {{ "uid": 1, "name": "cap_up", "waterway": 1, "reservoir": 1,
         "segments": [ {{ "volume": 0, "slope": 0, "intercept": 10 }} ]
         {8} }} ],
    "turbine_array": [
      {{ "uid": 1, "name": "T1", "waterway": 1, "generator": 1,
         "production_factor": 1.0 }},
      {{ "uid": 2, "name": "T2", "waterway": 2, "generator": 2,
         "production_factor": 1.0 }} ]
  }}
}})",
      c.model_extra,
      c.demand,
      c.inflow,
      c.eini,
      c.spillway,
      route,
      mode,
      c.extra_reservoir,
      scope);
}

struct SpillResult
{
  double obj {0.0};
  double drain {0.0};
  double energy {0.0};  ///< end-of-block storage [hm³]
};

[[nodiscard]] auto solve_spill_case(const SpillCase& c) -> SpillResult
{
  auto planning = parse_planning_json(spill_case_json(c));
  const auto vr = validate_planning(planning);
  REQUIRE(vr.errors.empty());
  const PlanningOptionsLP options {planning.options};
  SimulationLP simulation_lp(planning.simulation, options);
  SystemLP system_lp(planning.system, simulation_lp);
  auto& lp = system_lp.linear_interface();
  const auto status = lp.resolve();
  REQUIRE(status.has_value());
  REQUIRE(status.value() == 0);

  const auto& rsv = system_lp.elements<ReservoirLP>().front();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto buid = simulation_lp.blocks().front().uid();
  const auto sol = lp.get_col_sol();

  SpillResult r {.obj = lp.get_obj_value()};
  if (const auto* dcols = rsv.find_drain_cols(scenario, stage); dcols) {
    r.drain = sol[dcols->at(buid)];
  }
  r.energy = sol[rsv.energy_cols_at(scenario, stage).at(buid)];
  return r;
}

/// Objective term of the default spill O&M cost
/// (`model_options.spill_om_cost` = 1 USD/hm³, not capped here) on a
/// drain of @p drain m³/s over the 1 h block: drain · 0.0036 hm³ ·
/// 1 USD/hm³ [USD].
[[nodiscard]] constexpr double spill_om_term(double drain) noexcept
{
  constexpr double usd_per_hm3 = 1.0;
  constexpr double hm3_per_flow_hour = 0.0036;
  return drain * hm3_per_flow_hour * usd_per_hm3;
}

}  // namespace

TEST_CASE("Overflow spill - free routed drain reproduces the Ralco bypass")
{
  // E0 = 30, D = 100.  T1 ≤ 10; a free drain routed to j_down feeds T2:
  // ww_up + drain ≤ 30 (storage), hydro = 2·ww_up + drain ⇒ 40 MW.
  const auto r = solve_spill_case({});
  CHECK(r.obj == doctest::Approx((60.0 * 100.0) + spill_om_term(20.0)));
  CHECK(r.drain == doctest::Approx(20.0));  // spill below the crest
  CHECK(r.energy == doctest::Approx(0.0).epsilon(1e-9));
}

TEST_CASE("Overflow spill - inflow cap closes the bypass with no inflow")
{
  // Nothing flows into j_up, so the valid inequality drain ≤ Σ inflows
  // (spill at the crest never exceeds the water arriving) gives drain = 0:
  // the same optimum as the exact MIP, with no cost and no binary.
  const auto r = solve_spill_case({.spill_mode = "overflow"});
  CHECK(r.drain == doctest::Approx(0.0).epsilon(1e-9));
  CHECK(r.obj == doctest::Approx(80.0 * 100.0));
}

TEST_CASE("Overflow spill - overflow hull bounds the voluntary spill")
{
  // Q = 30, inflow 15, E0 = 30: e = 30 + 15 − 10 − drain = 35 − drain.
  // Hull: drain ≤ Q·e/crest = 0.3·(35 − drain) ⇒ drain = 10.5/1.3 = 8.08,
  // below the inflow cap (15), so the hull is the binding row.  The free
  // drain spills Q = 30 (hydro 50 MW); the exact MIP spills 0.
  const SpillCase base {.inflow = 15.0, .spillway = 30.0};
  auto c = base;
  c.spill_mode = "overflow";
  const auto r = solve_spill_case(c);
  CHECK(r.drain == doctest::Approx(10.5 / 1.3));
  CHECK(r.drain <= (0.3 * r.energy) + 1e-7);
  CHECK(r.obj
        == doctest::Approx(((100.0 - (20.0 + (10.5 / 1.3))) * 100.0)
                           + spill_om_term(10.5 / 1.3)));
  const auto f = solve_spill_case(base);
  CHECK(f.drain == doctest::Approx(30.0));
  CHECK(f.obj == doctest::Approx((50.0 * 100.0) + spill_om_term(30.0)));
}

TEST_CASE("Overflow spill - inflow cap binds when the hull is slack")
{
  // Q = 200, inflow 5, E0 = 30: hull drain ≤ 2·(25 − drain) ⇒ 16.7, but
  // the inflow cap gives drain ≤ 5.
  const auto r = solve_spill_case({.inflow = 5.0, .spill_mode = "overflow"});
  CHECK(r.drain == doctest::Approx(5.0));
  CHECK(r.obj
        == doctest::Approx(((100.0 - 25.0) * 100.0) + spill_om_term(5.0)));
}

TEST_CASE("Overflow spill - overflow_mip forbids any spill below the crest")
{
  // Exact disjunction: e ≤ 30 < crest ⇒ y = 0 ⇒ drain = 0, even though
  // the downstream plant would profit.  Hydro = 20 MW.
  const auto r = solve_spill_case({.spill_mode = "overflow_mip"});
  CHECK(r.drain == doctest::Approx(0.0).epsilon(1e-9));
  CHECK(r.obj == doctest::Approx(80.0 * 100.0));
}

TEST_CASE("Overflow spill - sink spill gives no incentive to bypass")
{
  // Unrouted (spill leaves the system): the drain cannot feed T2, so the
  // cost equals the no-bypass optimum under the free mode too.  (The
  // drain value itself is degenerate here: the end storage is worthless
  // in this one-block case.)
  const auto r = solve_spill_case({.routed = false});
  CHECK(r.obj == doctest::Approx(80.0 * 100.0));
}

TEST_CASE("Overflow spill - net_drawdown discharge limit closes the bypass")
{
  // qe = extraction + drain = ww_up + drain − inflow ≤ 10, so the drain is
  // inside the cap.  hydro = 2·ww_up + drain is maximised by the turbine:
  // ww_up = 10, drain = 0 (dominance, no cost needed).
  const auto r = solve_spill_case({.applies_to = "net_drawdown"});
  CHECK(r.drain == doctest::Approx(0.0).epsilon(1e-9));
  CHECK(r.obj == doctest::Approx(80.0 * 100.0));
}

TEST_CASE("Overflow spill - net_drawdown needs no waterway reference")
{
  // Net-drawdown limit without a waterway/turbine reference is valid.
  auto planning =
      parse_planning_json(spill_case_json({.applies_to = "net_drawdown"}));
  auto& rdl = planning.system.reservoir_discharge_limit_array.front();
  rdl.waterway.reset();
  CHECK(validate_planning(planning).errors.empty());
  rdl.applies_to = "turbine";
  CHECK_FALSE(validate_planning(planning).errors.empty());
}

TEST_CASE("Overflow spill - at the crest the excess spills")
{
  // Full reservoir that must stay full (efin 100), inflow 300, T1 capped
  // at 10 (20 MW through T1 + T2): the excess 290 m³/s must spill (sink);
  // the overflow hull and the exact MIP both allow it at e = crest.
  for (const auto* mode : {"free", "overflow", "overflow_mip"}) {
    CAPTURE(mode);
    const auto r = solve_spill_case({
        .eini = 100.0,
        .inflow = 300.0,
        .demand = 20.0,
        .spillway = 1000.0,
        .routed = false,
        .spill_mode = mode,
        .extra_reservoir = R"(, "efin": 100)",
    });
    CHECK(r.energy == doctest::Approx(100.0));
    CHECK(r.drain == doctest::Approx(290.0));
  }
}

TEST_CASE("Overflow spill - lp_reduction keeps the inflow in the cap")
{
  // lp_reduction folds the fixed 300 (then 5) m³/s inflow into the
  // junction balance RHS.  The inflow cap used to read only the columns of
  // that row, i.e. drain ≤ 0: infeasible at the crest, no spill below it.
  // Same reservoir and results as the unreduced cases above.
  for (const auto* mode : {"free", "overflow", "overflow_mip"}) {
    CAPTURE(mode);
    const auto r = solve_spill_case({
        .eini = 100.0,
        .inflow = 300.0,
        .demand = 20.0,
        .spillway = 1000.0,
        .routed = false,
        .spill_mode = mode,
        .extra_reservoir = R"(, "efin": 100)",
        .model_extra = R"(, "lp_reduction": true)",
    });
    CHECK(r.energy == doctest::Approx(100.0));
    CHECK(r.drain == doctest::Approx(290.0));
  }
  const auto r = solve_spill_case({
      .inflow = 5.0,
      .spill_mode = "overflow",
      .model_extra = R"(, "lp_reduction": true)",
  });
  CHECK(r.drain == doctest::Approx(5.0));
  CHECK(r.obj
        == doctest::Approx(((100.0 - 25.0) * 100.0) + spill_om_term(5.0)));
}

TEST_CASE("Overflow spill - spill_crest below emax caps the storage")
{
  // Crest 80 (efin 80): storage ends at 80 and 310 m³/s spill
  // (eini 100 + inflow 300 − turbine 10).
  const auto r = solve_spill_case({
      .eini = 100.0,
      .inflow = 300.0,
      .demand = 20.0,
      .spillway = 1000.0,
      .routed = false,
      .spill_mode = "overflow",
      .extra_reservoir = R"(, "spill_crest": 80, "efin": 80)",
  });
  CHECK(r.energy == doctest::Approx(80.0));
  CHECK(r.drain == doctest::Approx(310.0));
}

TEST_CASE("Overflow spill - validation rejects unknown names")
{
  auto planning =
      parse_planning_json(spill_case_json({.spill_mode = "overflow"}));
  planning.system.reservoir_array.front().spill_mode = "sometimes";
  CHECK_FALSE(validate_planning(planning).errors.empty());
  planning.system.reservoir_array.front().spill_mode = "overflow";
  planning.system.reservoir_array.front().spill_crest = -1.0;
  CHECK_FALSE(validate_planning(planning).errors.empty());
  planning.system.reservoir_array.front().spill_crest = 90.0;
  planning.options.model_options.reservoir_spill_mode = "bad";
  CHECK_FALSE(validate_planning(planning).errors.empty());
  planning.options.model_options.reservoir_spill_mode = "free";
  planning.system.reservoir_discharge_limit_array.front().applies_to = "x";
  CHECK_FALSE(validate_planning(planning).errors.empty());
}

TEST_CASE("Overflow spill - JSON round trip of the new fields")
{
  const auto planning = parse_planning_json(spill_case_json({
      .spill_mode = "overflow",
      .extra_reservoir = R"(, "spill_crest": 95)",
      .applies_to = "net_drawdown",
  }));
  const auto& rsv = planning.system.reservoir_array.front();
  CHECK(rsv.spill_mode.value_or("") == "overflow");
  CHECK(rsv.spill_crest.value_or(-1.0) == doctest::Approx(95.0));
  CHECK(planning.system.reservoir_discharge_limit_array.front()
            .applies_to.value_or("")
        == "net_drawdown");
}

TEST_CASE("Overflow spill - SDDP matches the single-LP optimum")  // NOLINT
{
  // 3 phases of 24 h; inflow 200 m³/s on a nearly full reservoir with a
  // 100 m³/s turbine: the reservoir overflows every phase.  The overflow
  // hull rows touch the stage-end (state) volume; SDDP must converge to
  // the single-LP (one phase) optimum.
  const auto make = [](bool single_lp)
  {
    auto planning = make_3phase_hydro_planning();
    auto& rsv = planning.system.reservoir_array.front();
    rsv.eini = 480.0;
    rsv.spillway_capacity = 1000.0;
    rsv.spillway_cost = 0.0;
    rsv.spill_mode = "overflow";
    planning.system.flow_array.front().discharge = 200.0;
    if (single_lp) {
      planning.simulation.phase_array = {
          Phase {
              .uid = Uid {1},
              .first_stage = 0,
              .count_stage = 3,
          },
      };
    }
    return planning;
  };

  PlanningLP mono_lp(make(true));
  MonolithicMethod mono;
  REQUIRE(mono.solve(mono_lp, {}).has_value());
  const double mono_obj = mono_lp.system(SceneIndex {0}, first_phase_index())
                              .linear_interface()
                              .get_obj_value();

  PlanningLP sddp_lp(make(false));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 30;
  opts.convergence_tol = 1e-6;
  opts.enable_api = false;
  SDDPMethod sddp(sddp_lp, opts);
  const auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  const auto& last = results->back();
  CHECK(last.upper_bound == doctest::Approx(mono_obj).epsilon(1e-5));
  CHECK(last.lower_bound == doctest::Approx(mono_obj).epsilon(1e-5));
}
