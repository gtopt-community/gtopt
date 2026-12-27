// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_emin_ramp.cpp
 * @brief     emin ramp from eini (`Reservoir.emin_ramp`, emin_ramp.hpp)
 * @date      2026-12-06
 *
 * The fixture is the case of `cases/emin_ramp_hydro_thermal` (SDDP.jl
 * Hydro_thermal, finite 3-stage variant): reservoir eini = 2 < emin = 5,
 * 1-h stages, dry / mid / wet inflow 1 / 3 / 10, strict_storage_emin.
 * Floors (analytic, `reference_lp.py`):
 *   rate 0.5 hm³/h → 2.5, 3.0, 3.5;  inflow (min inflow 1) → 3, 4, 5.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <format>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/emin_ramp.hpp>
#include <gtopt/json/json_reservoir.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/validate_planning.hpp>

#include "json_parse_helpers.hpp"
#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace
{

constexpr double kInf = std::numeric_limits<double>::infinity();

// Monolithic: three hydrologies, p = 1/3 each.
constexpr std::string_view kCaseJson = R"({
  "options": {
    "method": "monolithic",
    "annual_discount_rate": 0.0,
    "model_options": {
      "use_single_bus": true,
      "scale_objective": 1.0,
      "demand_fail_cost": 1000.0,
      "strict_storage_emin": true
    }
  },
  "simulation": {
    "block_array": [
      {"uid": 1, "duration": 1.0},
      {"uid": 2, "duration": 1.0},
      {"uid": 3, "duration": 1.0}
    ],
    "stage_array": [
      {"uid": 1, "first_block": 0, "count_block": 1},
      {"uid": 2, "first_block": 1, "count_block": 1},
      {"uid": 3, "first_block": 2, "count_block": 1}
    ],
    "scenario_array": [
      {"uid": 1, "name": "dry", "probability_factor": 0.3333333333333333},
      {"uid": 2, "name": "mid", "probability_factor": 0.3333333333333333},
      {"uid": 3, "name": "wet", "probability_factor": 0.3333333333333333}
    ]
  },
  "system": {
    "name": "emin_ramp",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "junction_array": [
      {"uid": 1, "name": "j_top"},
      {"uid": 2, "name": "j_mid"}
    ],
    "waterway_array": [
      {"uid": 1, "name": "ww_turb", "junction_a": "j_top",
       "junction_b": "j_mid", "fmin": 0.0, "fmax": 50.0},
      {"uid": 2, "name": "ww_spill", "junction_a": "j_top",
       "junction_b": "j_mid", "fmin": 0.0, "fmax": 10000.0},
      {"uid": 3, "name": "ww_river", "junction_a": "j_mid", "fmin": 0.0}
    ],
    "reservoir_array": [
      {"uid": 1, "name": "rsv", "junction": "j_top", "capacity": 15.0,
       "emin": 5.0, "emax": 15.0, "eini": 2.0,
       "flow_conversion_rate": 1.0}
    ],
    "flow_array": [
      {"uid": 1, "name": "inflow", "direction": 1, "junction": "j_top",
       "discharge": [[[1.0], [1.0], [1.0]],
                     [[3.0], [3.0], [3.0]],
                     [[10.0], [10.0], [10.0]]]}
    ],
    "generator_array": [
      {"uid": 1, "name": "g_hydro", "bus": 1, "gcost": 0.0,
       "capacity": 50.0},
      {"uid": 2, "name": "g_thermal", "bus": 1,
       "gcost": [[[1.0], [2.0], [3.0]],
                 [[1.0], [2.0], [3.0]],
                 [[1.0], [2.0], [3.0]]],
       "capacity": 100.0}
    ],
    "turbine_array": [
      {"uid": 1, "name": "t", "waterway": "ww_turb",
       "generator": "g_hydro", "production_factor": 1.0}
    ],
    "demand_array": [{"uid": 1, "name": "d", "bus": 1, "capacity": 7.5}]
  }
})";

// SDDP structure of the same case: one scene per hydrology, one phase per
// stage, pure Benders backward pass (no apertures).
constexpr std::string_view kSddpSimJson = R"({
  "simulation": {
    "block_array": [
      {"uid": 1, "duration": 1.0},
      {"uid": 2, "duration": 1.0},
      {"uid": 3, "duration": 1.0}
    ],
    "stage_array": [
      {"uid": 1, "first_block": 0, "count_block": 1},
      {"uid": 2, "first_block": 1, "count_block": 1},
      {"uid": 3, "first_block": 2, "count_block": 1}
    ],
    "scenario_array": [
      {"uid": 1, "name": "dry", "probability_factor": 0.3333333333333333},
      {"uid": 2, "name": "mid", "probability_factor": 0.3333333333333333},
      {"uid": 3, "name": "wet", "probability_factor": 0.3333333333333333}
    ],
    "scene_array": [
      {"uid": 1, "name": "s_dry", "first_scenario": 0, "count_scenario": 1},
      {"uid": 2, "name": "s_mid", "first_scenario": 1, "count_scenario": 1},
      {"uid": 3, "name": "s_wet", "first_scenario": 2, "count_scenario": 1}
    ],
    "phase_array": [
      {"uid": 1, "first_stage": 0, "count_stage": 1},
      {"uid": 2, "first_stage": 1, "count_stage": 1},
      {"uid": 3, "first_stage": 2, "count_stage": 1}
    ]
  }
})";

enum class Ramp : std::uint8_t
{
  none,
  rate,
  inflow,
};

[[nodiscard]] Planning make_case(Ramp ramp, bool sddp = false)
{
  auto planning = test_json::planning_from_json(kCaseJson);
  if (sddp) {
    planning.simulation =
        test_json::planning_from_json(kSddpSimJson).simulation;
  }
  auto& rsv = planning.system.reservoir_array.front();
  if (ramp == Ramp::rate) {
    rsv.emin_ramp = Name {"from_eini"};
    rsv.emin_ramp_rate = 0.5;
  } else if (ramp == Ramp::inflow) {
    rsv.emin_ramp = Name {"from_eini"};
    rsv.emin_ramp_mode = Name {"inflow"};
  }
  return planning;
}

/// Lower bound of the reservoir energy column of (scene, phase 0-based,
/// the scene's first scenario, the stage's only block).
[[nodiscard]] double energy_lowb(PlanningLP& plp,
                                 std::size_t scene,
                                 std::size_t phase,
                                 std::size_t stage_in_phase = 0)
{
  auto& sys = plp.system(SceneIndex {static_cast<Index>(scene)},
                         PhaseIndex {static_cast<Index>(phase)});
  const auto& rsv = sys.elements<ReservoirLP>().front();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages()[stage_in_phase];
  const auto& cols = rsv.energy_cols_at(scenario, stage);
  const auto col = cols.at(stage.blocks().front().uid());
  return sys.linear_interface().get_col_low()[value_of(col)];
}

}  // namespace

TEST_CASE("emin ramp schedule arithmetic")  // NOLINT
{
  const std::vector<double> emin {5.0, 5.0, 5.0, 5.0};

  SUBCASE("rate: floor rises from eini until it reaches emin")
  {
    const auto s =
        build_emin_ramp(2.0, emin, [](std::size_t, double) { return 1.0; });
    CHECK(s.active);
    REQUIRE(s.caps.size() == 4);
    CHECK(s.caps[0] == doctest::Approx(3.0));
    CHECK(s.caps[1] == doctest::Approx(4.0));
    CHECK(s.caps[2] == kInf);  // 5 >= emin: the ramp ends here
    CHECK(s.caps[3] == kInf);
    CHECK(s.end_block.value_or(99) == 2);
    CHECK(s.start_cap(0, 2.0) == doctest::Approx(2.0));
    CHECK(s.start_cap(1, 2.0) == doctest::Approx(3.0));
    CHECK(s.start_cap(3, 2.0) == kInf);
  }

  SUBCASE("eini >= emin: no-op")
  {
    const auto s =
        build_emin_ramp(5.0, emin, [](std::size_t, double) { return -9.0; });
    CHECK_FALSE(s.active);
    CHECK(std::ranges::all_of(s.caps, [](double c) { return c == kInf; }));
    CHECK(s.start_cap(0, 5.0) == kInf);
  }

  SUBCASE("rate cap: min(emin_b, ramp) follows a rising emin")
  {
    const std::vector<double> rising {3.0, 4.0, 10.0, 10.0};
    const auto s =
        build_emin_ramp(1.0, rising, [](std::size_t, double) { return 2.0; });
    // levels 3 (>= 3: ramp ends at block 0)
    CHECK(s.end_block.value_or(99) == 0);
    CHECK(s.caps[0] == kInf);
  }

  SUBCASE("never reaching emin: every block capped")
  {
    const auto s =
        build_emin_ramp(1.0, emin, [](std::size_t, double) { return 0.5; });
    CHECK_FALSE(s.end_block.has_value());
    CHECK(s.caps.back() == doctest::Approx(3.0));
  }

  SUBCASE("negative increments are clamped at an empty storage")
  {
    const auto s =
        build_emin_ramp(1.0, emin, [](std::size_t, double) { return -4.0; });
    CHECK(std::ranges::all_of(s.caps, [](double c) { return c == 0.0; }));
  }

  SUBCASE("level-dependent increment (seepage) sees the previous level")
  {
    std::vector<double> seen;
    const auto s = build_emin_ramp(2.0,
                                   emin,
                                   [&](std::size_t, double level)
                                   {
                                     seen.push_back(level);
                                     return 2.0 - (0.1 * level);
                                   });
    REQUIRE(seen.size() >= 2);
    CHECK(seen[0] == doctest::Approx(2.0));
    CHECK(seen[1] == doctest::Approx(3.8));
    CHECK(s.caps[0] == doctest::Approx(3.8));
  }
}

TEST_CASE("emin ramp JSON round trip and option resolution")  // NOLINT
{
  Reservoir rsv;
  rsv.uid = Uid {1};
  rsv.name = "r";
  rsv.junction = Uid {1};
  rsv.emin_ramp = Name {"from_eini"};
  rsv.emin_ramp_mode = Name {"rate"};
  rsv.emin_ramp_rate = 0.25;
  const auto json = daw::json::to_json(rsv);
  CHECK(json.contains(R"("emin_ramp":"from_eini")"));
  const auto back = daw::json::from_json<Reservoir>(json);
  CHECK(back.emin_ramp.value_or("") == "from_eini");
  CHECK(back.emin_ramp_mode.value_or("") == "rate");
  CHECK(back.emin_ramp_rate.value_or(0.0) == doctest::Approx(0.25));

  auto planning = make_case(Ramp::none);
  CHECK(PlanningOptionsLP {planning.options}.emin_ramp(std::nullopt)
        == EminRamp::none);
  planning.options.model_options.emin_ramp = Name {"from_eini"};
  const PlanningOptionsLP opts {planning.options};
  CHECK(opts.emin_ramp(std::nullopt) == EminRamp::from_eini);
  CHECK(opts.emin_ramp(Name {"none"}) == EminRamp::none);
}

TEST_CASE("emin ramp LP floors (monolithic)")  // NOLINT
{
  SUBCASE("no ramp: hard emin, infeasible from eini 2 in the dry year")
  {
    PlanningLP plp(make_case(Ramp::none));
    CHECK(energy_lowb(plp, 0, 0) == doctest::Approx(5.0));
    bool optimal = false;
    try {
      const auto status = plp.resolve();
      optimal = status.has_value() && *status == 1;
    } catch (const std::exception&) {
      optimal = false;
    }
    CHECK_FALSE(optimal);
  }

  SUBCASE("rate: floor 2.5 / 3.0 / 3.5, objective of the reference LP")
  {
    PlanningLP plp(make_case(Ramp::rate));
    auto& sys = plp.system(SceneIndex {0}, PhaseIndex {0});
    const auto& rsv = sys.elements<ReservoirLP>().front();
    const auto& li = sys.linear_interface();
    const auto low = li.get_col_low();
    for (const auto& scenario : sys.scene().scenarios()) {
      const auto& stages = sys.phase().stages();
      const std::vector<double> want {2.5, 3.0, 3.5};
      for (std::size_t t = 0; t < stages.size(); ++t) {
        const auto& cols = rsv.energy_cols_at(scenario, stages[t]);
        const auto col = cols.at(stages[t].blocks().front().uid());
        CHECK(low[value_of(col)] == doctest::Approx(want[t]));
      }
    }
    const auto status = plp.resolve();
    REQUIRE(status.has_value());
    REQUIRE(*status == 1);
    // reference_lp.py: expected cost of the three hydrologies = 21.0
    CHECK(li.get_obj_value() == doctest::Approx(21.0).epsilon(1e-6));
  }

  SUBCASE("inflow: floor 3 / 4 / 5 from the scenario-minimum inflow")
  {
    PlanningLP plp(make_case(Ramp::inflow));
    CHECK(energy_lowb(plp, 0, 0, 0) == doctest::Approx(3.0));
    CHECK(energy_lowb(plp, 0, 0, 1) == doctest::Approx(4.0));
    CHECK(energy_lowb(plp, 0, 0, 2) == doctest::Approx(5.0));
    const auto status = plp.resolve();
    REQUIRE(status.has_value());
    REQUIRE(*status == 1);
    CHECK(plp.system(SceneIndex {0}, PhaseIndex {0})
              .linear_interface()
              .get_obj_value()
          == doctest::Approx(24.0).epsilon(1e-6));
  }

  SUBCASE("inflow: a priced Flow (fcost band) is not counted (#1161)")
  {
    // A non-physical inflow slack of up to 100 m3/s at the reservoir
    // junction is a decision (the band [0, 100] at fcost), like an
    // upstream release: the floor stays 3 / 4 / 5.
    auto p = make_case(Ramp::inflow);
    p.system.flow_array.push_back(Flow {
        .uid = Uid {2},
        .name = "nphi",
        .direction = 1,
        .junction = Uid {1},
        .discharge = 100.0,
        .fcost = 1000.0,
    });
    PlanningLP plp(std::move(p));
    CHECK(energy_lowb(plp, 0, 0, 0) == doctest::Approx(3.0));
    CHECK(energy_lowb(plp, 0, 0, 1) == doctest::Approx(4.0));
    CHECK(energy_lowb(plp, 0, 0, 2) == doctest::Approx(5.0));
  }

  SUBCASE("no penalty columns: same LP size as without the ramp")
  {
    auto lax = make_case(Ramp::none);
    lax.options.model_options.strict_storage_emin = false;
    PlanningLP plp_lax(std::move(lax));
    PlanningLP plp_rate(make_case(Ramp::rate));
    const auto& li_lax =
        plp_lax.system(SceneIndex {0}, PhaseIndex {0}).linear_interface();
    const auto& li_rate =
        plp_rate.system(SceneIndex {0}, PhaseIndex {0}).linear_interface();
    CHECK(li_rate.get_numcols() == li_lax.get_numcols());
    CHECK(li_rate.get_numrows() == li_lax.get_numrows());
  }

  SUBCASE("eini >= emin: the ramp is a no-op")
  {
    auto p = make_case(Ramp::rate);
    p.system.reservoir_array.front().eini = 6.0;
    PlanningLP plp(std::move(p));
    CHECK(energy_lowb(plp, 0, 0, 0) == doctest::Approx(5.0));
    CHECK(energy_lowb(plp, 0, 0, 2) == doctest::Approx(5.0));
  }

  SUBCASE("strict_storage_emin = false: the ramp changes nothing")
  {
    auto p = make_case(Ramp::rate);
    p.options.model_options.strict_storage_emin = false;
    PlanningLP plp(std::move(p));
    CHECK(energy_lowb(plp, 0, 0, 0) == doctest::Approx(0.0));
  }

  SUBCASE("global model_options.emin_ramp, per-element rate")
  {
    auto p = make_case(Ramp::none);
    p.options.model_options.emin_ramp = Name {"from_eini"};
    p.system.reservoir_array.front().emin_ramp_rate = 2.0;
    PlanningLP plp(std::move(p));
    // 2 + 2 = 4 < 5, then 6 >= 5: emin
    CHECK(energy_lowb(plp, 0, 0, 0) == doctest::Approx(4.0));
    CHECK(energy_lowb(plp, 0, 0, 1) == doctest::Approx(5.0));
  }
}

TEST_CASE("emin ramp under SDDP: same floor in every scene")  // NOLINT
{
  for (const auto ramp : {Ramp::rate, Ramp::inflow}) {
    CAPTURE(static_cast<int>(ramp));
    const std::vector<double> want = ramp == Ramp::rate
        ? std::vector<double> {2.5, 3.0, 3.5}
        : std::vector<double> {3.0, 4.0, 5.0};
    auto planning = make_case(ramp, /*sddp=*/true);
    // The `monolithic` build keeps the collections read below; with
    // constant inflows SDDP would refuse it.
    planning.options.model_options.lp_reduction = false;
    PlanningLP plp(std::move(planning));
    REQUIRE(plp.simulation().scenes().size() == 3);
    for (std::size_t scene = 0; scene < 3; ++scene) {
      for (std::size_t phase = 0; phase < 3; ++phase) {
        CAPTURE(scene);
        CAPTURE(phase);
        // Non-anticipative: the floor of a phase depends on the case
        // eini only, never on the scene (its own inflows) or the trial.
        CHECK(energy_lowb(plp, scene, phase) == doctest::Approx(want[phase]));
      }
      // The sini column of a later phase carries the floor at the
      // stage start (= the previous stage's end floor).
      auto& sys =
          plp.system(SceneIndex {static_cast<Index>(scene)}, PhaseIndex {1});
      const auto& rsv = sys.elements<ReservoirLP>().front();
      const auto& sched = rsv.emin_ramp_schedule();
      CHECK(sched.active);
    }

    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 20;
    opts.convergence_tol = 1.0e-8;
    opts.stationary_tol = 0.0;
    opts.apertures = std::vector<Uid> {};
    opts.enable_api = false;
    SDDPMethod sddp(plp, opts);
    const auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    const auto& last = results->back();
    // Monolithic == SDDP (deterministic scenes): 21 (rate), 24 (inflow).
    const double mono = ramp == Ramp::rate ? 21.0 : 24.0;
    CHECK(last.lower_bound <= last.upper_bound + 1e-6);
    CHECK(last.upper_bound == doctest::Approx(mono).epsilon(1e-6));
    CHECK(last.lower_bound == doctest::Approx(mono).epsilon(1e-6));
  }
}

TEST_CASE(  // NOLINT
    "emin ramp on periodic stages grows on real hours (#1214)")
{
  // Two typical 2 h periods (period_hours = 2) of two blocks weighted 10
  // each (n = 10 repetitions), `periodic_storage`: the balance of a stage
  // runs ONE period on real 1 h steps, so from eini = 2 at 0.5 hm³/h the
  // deliverable level is 2.5, 3.0 inside stage 1; its end state is
  // efin = 2 + 10·(3.0 − 2) = 12 ≥ emin, the ramp ends at stage 2.  The
  // ramp used to add 0.5 · 10 (the weight) per block: 7 ≥ emin at block 0,
  // a hard floor of 5 one real hour after eini = 2.
  const auto json = [](bool periodic_storage)
  {
    return std::format(R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{"use_single_bus": true, "scale_objective": 1.0,
                       "demand_fail_cost": 1000.0,
                       "strict_storage_emin": true,
                       "periodic_storage": {}}}}},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 10}}, {{"uid": 2, "duration": 10}},
                    {{"uid": 3, "duration": 10}}, {{"uid": 4, "duration": 10}}],
    "stage_array": [
      {{"uid": 1, "first_block": 0, "count_block": 2, "period_hours": 2}},
      {{"uid": 2, "first_block": 2, "count_block": 2, "period_hours": 2}}],
    "scenario_array": [{{"uid": 1, "probability_factor": 1}}]}},
  "system": {{
    "name": "emin_ramp_periodic",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "junction_array": [{{"uid": 1, "name": "j_top"}},
                       {{"uid": 2, "name": "j_mid"}}],
    "waterway_array": [
      {{"uid": 1, "name": "ww_turb", "junction_a": "j_top",
        "junction_b": "j_mid", "fmin": 0.0, "fmax": 50.0}},
      {{"uid": 3, "name": "ww_river", "junction_a": "j_mid", "fmin": 0.0}}],
    "reservoir_array": [
      {{"uid": 1, "name": "rsv", "junction": "j_top", "capacity": 15.0,
        "emin": 5.0, "emax": 15.0, "eini": 2.0, "flow_conversion_rate": 1.0,
        "emin_ramp": "from_eini", "emin_ramp_rate": 0.5}}],
    "flow_array": [{{"uid": 1, "name": "inflow", "direction": 1,
                     "junction": "j_top", "discharge": 1.0}}],
    "generator_array": [
      {{"uid": 1, "name": "g_hydro", "bus": 1, "gcost": 0.0,
        "capacity": 50.0}},
      {{"uid": 2, "name": "g_thermal", "bus": 1, "gcost": 1.0,
        "capacity": 100.0}}],
    "turbine_array": [{{"uid": 1, "name": "t", "waterway": "ww_turb",
                        "generator": "g_hydro", "production_factor": 1.0}}],
    "demand_array": [{{"uid": 1, "name": "d", "bus": 1, "capacity": 7.5}}]
  }}
}})",
                       periodic_storage ? "true" : "false");
  };
  const auto schedule = [&](bool periodic_storage)
  {
    PlanningLP plp(test_json::planning_from_json(json(periodic_storage)));
    auto& sys = plp.system(SceneIndex {0}, PhaseIndex {0});
    return sys.elements<ReservoirLP>().front().emin_ramp_schedule();
  };
  const auto real = schedule(true);
  REQUIRE(real.active);
  REQUIRE(real.caps.size() == 4);
  CHECK(real.caps[0] == doctest::Approx(2.5));
  CHECK(real.caps[1] == doctest::Approx(3.0));
  CHECK(real.caps[2] == kInf);  // efin 12 + 0.5 ≥ emin: the ramp ends
  CHECK(real.end_block.value_or(99) == 2);
  // Without periodic_storage the balance runs on the weights (10 h per
  // block): 2 + 5 = 7 ≥ emin at block 0, no cap — unchanged.
  const auto weighted = schedule(false);
  CHECK(weighted.end_block.value_or(99) == 0);
  CHECK(weighted.caps[0] == kInf);
}

TEST_CASE("emin ramp validation")  // NOLINT
{
  const auto has = [](const std::vector<std::string>& v, std::string_view s)
  {
    return std::ranges::any_of(v, [&](const auto& e) { return e.contains(s); });
  };

  SUBCASE("strict emin above eini with no ramp: warning")
  {
    auto p = make_case(Ramp::none);
    const auto r = validate_planning(p);
    CHECK(has(r.warnings, "eini = 2 is below emin = 5"));
  }
  SUBCASE("with the ramp: no warning")
  {
    auto p = make_case(Ramp::rate);
    const auto r = validate_planning(p);
    CHECK_FALSE(has(r.warnings, "is below emin"));
    CHECK_FALSE(has(r.errors, "emin_ramp"));
  }
  SUBCASE("efin below vmin: warning, efin treated as vmin")
  {
    auto p = make_case(Ramp::rate);
    p.system.reservoir_array.front().efin = 3.0;
    CHECK(has(validate_planning(p).warnings,
              "efin = 3 is below vmin (emin of the last block) = 5"));
    p.system.reservoir_array.front().efin = 5.0;
    CHECK_FALSE(has(validate_planning(p).warnings, "is below vmin"));
  }
  SUBCASE("bad names and rates are errors")
  {
    auto p = make_case(Ramp::rate);
    p.system.reservoir_array.front().emin_ramp = Name {"from_zero"};
    CHECK(has(validate_planning(p).errors, "emin_ramp 'from_zero'"));
    auto q = make_case(Ramp::rate);
    q.system.reservoir_array.front().emin_ramp_rate = -1.0;
    CHECK(has(validate_planning(q).errors, "emin_ramp_rate = -1"));
    auto m = make_case(Ramp::inflow);
    m.system.reservoir_array.front().emin_ramp_mode = Name {"rate"};
    CHECK(has(validate_planning(m).errors, "needs emin_ramp_rate"));
    auto g = make_case(Ramp::none);
    g.options.model_options.emin_ramp = Name {"always"};
    CHECK(has(validate_planning(g).errors, "model_options.emin_ramp"));
  }
}
