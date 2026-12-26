// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_emission_cap_window.cpp
 * @brief     Multi-stage EmissionZone cap (`cap_window`)
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Fixture: 4 one-hour stages, load [10, 50, 10, 50] MW, a dirty unit
 * (10 $/MWh, 1 tCO2/MWh) and a clean unit (100 $/MWh, no emissions).
 *
 *   * `cap_window = 2`, cap 50 t: each 2-stage window may emit 50 t,
 *     so each window serves 50 MWh dirty + 10 MWh clean = 1500 $;
 *     total 3000 $, window emissions exactly 50 t.
 *   * the per-stage cap 25 t cannot move the stage-1 headroom to stage
 *     2: 100 + 250 + 2500 = 2850 $ per pair, 5700 $ total.
 *   * `cap_window = "horizon"`, cap 90 t ≡ an AllowancePool with 90 t
 *     banked: 90 MWh dirty + 30 MWh clean = 3900 $, monolithic and SDDP.
 */

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/emission_zone.hpp>
#include <gtopt/emission_zone_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace
{

// clang-format off

/// ZONE / POOL / PHASES are substituted.
constexpr std::string_view cap_window_case = R"({
  "options": {"output_format": "csv",
              "model_options": {"use_single_bus": true,
                                "demand_fail_cost": 1000,
                                "scale_objective": 1}},
  "simulation": {
    "annual_discount_rate": 0.0,
    "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1},
                    {"uid": 3, "duration": 1}, {"uid": 4, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1},
                    {"uid": 2, "first_block": 1, "count_block": 1},
                    {"uid": 3, "first_block": 2, "count_block": 1},
                    {"uid": 4, "first_block": 3, "count_block": 1}]PHASES,
    "scenario_array": [{"uid": 1, "probability_factor": 1}]},
  "system": {
    "name": "cap_window",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "demand_array": [{"uid": 1, "name": "d1", "bus": "b1",
                      "lmax": [[10], [50], [10], [50]]}],
    "generator_array": [
      {"uid": 1, "name": "dirty", "bus": "b1", "gcost": 10,
       "pmax": 100, "capacity": 100},
      {"uid": 2, "name": "clean", "bus": "b1", "gcost": 100,
       "pmax": 100, "capacity": 100}],
    "emission_array": [{"uid": 1, "name": "co2"}],
    "emission_zone_array": [ZONE],
    "emission_source_array": [{"uid": 1, "name": "dirty_co2",
                               "generator": "dirty", "zone": "z",
                               "emission": "co2", "rate": 1.0}]POOL}
})";

constexpr std::string_view four_phases = R"(,
    "phase_array": [{"uid": 1, "first_stage": 0, "count_stage": 1},
                    {"uid": 2, "first_stage": 1, "count_stage": 1},
                    {"uid": 3, "first_stage": 2, "count_stage": 1},
                    {"uid": 4, "first_stage": 3, "count_stage": 1}])";

constexpr std::string_view two_phases = R"(,
    "phase_array": [{"uid": 1, "first_stage": 0, "count_stage": 2},
                    {"uid": 2, "first_stage": 2, "count_stage": 2}])";

constexpr std::string_view pool_90 = R"(,
    "allowance_pool_array": [{"uid": 1, "name": "pool", "emin": 0,
                              "emax": 1000000, "eini": 90,
                              "use_state_variable": true,
                              "daily_cycle": false}])";

// clang-format on

Planning cap_window_planning(std::string_view zone,
                             std::string_view phases = "",
                             std::string_view pool = "")
{
  std::string s {cap_window_case};
  s.replace(s.find("PHASES"), 6, phases);
  s.replace(s.find("ZONE"), 4, zone);
  s.replace(s.find("POOL"), 4, pool);
  Planning base;
  base.merge(parse_planning_json(s));
  return base;
}

/// Monolithic (single-phase) objective; NaN when not optimal.
double mono_obj(std::string_view zone, std::string_view pool = "")
{
  PlanningLP plp(cap_window_planning(zone, "", pool));
  const auto res = plp.resolve();
  if (!res.has_value() || *res != 1) {
    return std::numeric_limits<double>::quiet_NaN();
  }
  return plp.systems().front().front().linear_interface().get_obj_value();
}

struct EmissionCapSddpRun
{
  double lower {std::numeric_limits<double>::quiet_NaN()};
  double upper {std::numeric_limits<double>::quiet_NaN()};
  std::size_t cuts {0};
  /// Cuts with a non-zero coefficient on a cumulative-emissions column.
  std::size_t cuts_on_cumulative {0};
};

EmissionCapSddpRun sddp_run(std::string_view zone,
                            std::string_view phases,
                            std::string_view pool = "")
{
  PlanningLP plp(cap_window_planning(zone, phases, pool));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 20;
  opts.convergence_tol = 1.0e-9;
  opts.stationary_tol = 0.0;
  opts.apertures = std::vector<Uid> {};
  opts.cut_sharing = CutSharingMode::none;
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  const auto results = sddp.solve();
  EmissionCapSddpRun run;
  if (!results.has_value() || results->empty()) {
    return run;
  }
  run.lower = results->back().lower_bound;
  run.upper = results->back().upper_bound;
  run.cuts = sddp.stored_cuts().size();

  // Cumulative-state columns of every (scene, phase) LP.
  for (const auto& cut : sddp.stored_cuts()) {
    const auto& phase_systems = plp.systems().front();
    for (const auto& sys : phase_systems) {
      if (sys.phase().uid() != cut.phase_uid) {
        continue;
      }
      for (const auto& zlp : sys.elements<EmissionZoneLP>()) {
        for (const auto& [key, col] : zlp.cumulative_cols()) {
          const auto hit = std::ranges::any_of(
              cut.coefficients,
              [&](const auto& cc)
              { return cc.first == col && std::abs(cc.second) > 1e-9; });
          if (hit) {
            ++run.cuts_on_cumulative;
          }
        }
      }
    }
  }
  return run;
}

constexpr std::string_view zone_window2 =
    R"({"uid": 1, "name": "z", "emission": "co2", "cap": 50,
        "cap_window": 2})";
constexpr std::string_view zone_stage25 =
    R"({"uid": 1, "name": "z", "emission": "co2", "cap": 25})";
constexpr std::string_view zone_horizon90 =
    R"({"uid": 1, "name": "z", "emission": "co2", "cap": 90,
        "cap_window": "horizon"})";
constexpr std::string_view zone_banked =
    R"({"uid": 1, "name": "z", "emission": "co2",
        "allowance_pool": "pool"})";

bool has_error(const ValidationResult& r, std::string_view needle)
{
  return std::ranges::any_of(r.errors,
                             [&](const auto& e) { return e.contains(needle); });
}

}  // namespace

TEST_CASE("parse_cap_window accepts counts and calendar keywords")  // NOLINT
{
  const auto kind = [](const SingleId& id)
  { return parse_cap_window(id).value_or(CapWindowSpec {}).kind; };
  CHECK(kind(SingleId {Name {"annual"}}) == CapWindowKind::annual);
  CHECK(kind(SingleId {Name {"Yearly"}}) == CapWindowKind::annual);
  CHECK(kind(SingleId {Name {"month"}}) == CapWindowKind::monthly);
  CHECK(kind(SingleId {Name {"horizon"}}) == CapWindowKind::horizon);

  const auto three = parse_cap_window(SingleId {Uid {3}});
  REQUIRE(three.has_value());
  CHECK(three->kind == CapWindowKind::stages);
  CHECK(three->count == 3);
  const auto digits = parse_cap_window(SingleId {Name {"12"}});
  REQUIRE(digits.has_value());
  CHECK(digits->count == 12);

  CHECK_FALSE(parse_cap_window(SingleId {Uid {0}}).has_value());
  CHECK_FALSE(parse_cap_window(SingleId {Uid {-2}}).has_value());
  CHECK_FALSE(parse_cap_window(SingleId {Name {"weekly"}}).has_value());
  CHECK_FALSE(parse_cap_window(SingleId {Name {""}}).has_value());
}

TEST_CASE("cap_window_indices groups stages into windows")  // NOLINT
{
  SUBCASE("stage count")
  {
    const std::vector<StageCalendar> cal(5, StageCalendar {.hours = 1.0});
    const auto w =
        cap_window_indices({.kind = CapWindowKind::stages, .count = 2}, cal);
    CHECK(w == std::vector<int> {0, 0, 1, 1, 2});
  }
  SUBCASE("horizon")
  {
    const std::vector<StageCalendar> cal(3, StageCalendar {.hours = 1.0});
    CHECK(cap_window_indices({.kind = CapWindowKind::horizon}, cal)
          == std::vector<int> {0, 0, 0});
  }
  SUBCASE("annual from months: a new year when the month wraps")
  {
    std::vector<StageCalendar> cal;
    for (const int m : {10, 11, 12, 1, 2, 12, 1}) {
      cal.push_back({.month = m, .hours = 730.0});
    }
    CHECK(cap_window_indices({.kind = CapWindowKind::annual}, cal)
          == std::vector<int> {0, 0, 0, 1, 1, 1, 2});
  }
  SUBCASE("monthly from months: weekly stages of one month share it")
  {
    std::vector<StageCalendar> cal;
    for (const int m : {1, 1, 1, 2, 2, 3}) {
      cal.push_back({.month = m, .hours = 168.0});
    }
    CHECK(cap_window_indices({.kind = CapWindowKind::monthly}, cal)
          == std::vector<int> {0, 0, 0, 1, 1, 2});
  }
  SUBCASE("annual from durations when a stage has no month")
  {
    // Quarterly stages (2190 h): four per 8760 h year.
    std::vector<StageCalendar> cal(9, StageCalendar {.hours = 2190.0});
    cal[4].month = 1;  // a partial month tag does not switch the rule
    CHECK(cap_window_indices({.kind = CapWindowKind::annual}, cal)
          == std::vector<int> {0, 0, 0, 0, 1, 1, 1, 1, 2});
  }
}

TEST_CASE("EmissionZone cap_window JSON round-trip")  // NOLINT
{
  const auto p = cap_window_planning(zone_window2);
  REQUIRE(p.system.emission_zone_array.size() == 1);
  const auto& z = p.system.emission_zone_array.front();
  REQUIRE(z.cap_window.has_value());
  CHECK(std::get<Uid>(z.cap_window.value_or(SingleId {Uid {0}})) == 2);

  const auto h = cap_window_planning(zone_horizon90);
  const auto& zh = h.system.emission_zone_array.front();
  REQUIRE(zh.cap_window.has_value());
  CHECK(std::get<Name>(zh.cap_window.value_or(SingleId {Name {}}))
        == "horizon");

  const auto none = cap_window_planning(zone_stage25);
  CHECK_FALSE(none.system.emission_zone_array.front().cap_window.has_value());
}

TEST_CASE("cap_window: a 2-stage budget binds across the window")  // NOLINT
{
  PlanningLP plp(cap_window_planning(zone_window2));
  const auto res = plp.resolve();
  REQUIRE(res.has_value());
  REQUIRE(*res == 1);
  auto& sys = plp.systems().front().front();
  auto&& li = sys.linear_interface();
  CHECK(li.get_obj_value() == doctest::Approx(3000.0).epsilon(1e-9));

  const auto& zone = sys.elements<EmissionZoneLP>().front();
  CHECK(zone.has_cap_window());
  const auto sol = li.get_col_sol();
  const auto scen = sys.scene().scenarios().front().uid();
  const auto cum = [&](int stage)
  {
    return sol[zone.cumulative_cols().at({scen, make_uid<Stage>(Uid {stage})})];
  };
  // Running totals: the window resets at stage 3.  Which stage of a
  // window burns the dirty MWh is a tie (same cost), so only the
  // in-window range of the first stage is fixed.
  CHECK(cum(1) >= -1e-9);
  CHECK(cum(1) <= 10.0 + 1e-9);
  CHECK(cum(2) == doctest::Approx(50.0));
  CHECK(cum(3) >= -1e-9);
  CHECK(cum(3) <= 10.0 + 1e-9);
  CHECK(cum(4) == doctest::Approx(50.0));
  // One cap row per window (at its last stage), no per-stage cap row.
  CHECK(zone.cap_rows().size() == 2);
  // The running total is a StorageLP stock: one balance row per block.
  for (const auto& stage : sys.phase().stages()) {
    const auto* rows =
        zone.find_energy_rows(sys.scene().scenarios().front(), stage);
    REQUIRE(rows != nullptr);
    CHECK(rows->size() == 1);
  }

  // The binding window cap prices a tonne at the clean-dirty spread:
  // 100 − 10 = 90 $/t.
  const auto duals = li.get_row_dual();
  const auto cap2 = zone.cap_rows().at({scen, make_uid<Stage>(Uid {2})});
  CHECK(std::abs(duals[cap2]) == doctest::Approx(90.0).epsilon(1e-6));
}

TEST_CASE(
    "cap_window: the window budget beats an equal per-stage split")  // NOLINT
{
  CHECK(mono_obj(zone_stage25) == doctest::Approx(5700.0).epsilon(1e-9));
  CHECK(mono_obj(zone_window2) == doctest::Approx(3000.0).epsilon(1e-9));
}

TEST_CASE("cap_window: soft window cap pays cap_cost on the overage")  // NOLINT
{
  // cap_cost 20 $/t < 90 $/t spread: the dirty unit serves everything
  // and the 10 t overage of each window costs 200 $:
  // 2 × (60 · 10 + 10 · 20) = 1600.
  constexpr std::string_view zone_soft =
      R"({"uid": 1, "name": "z", "emission": "co2", "cap": 50,
          "cap_cost": 20, "cap_window": 2})";
  CHECK(mono_obj(zone_soft) == doctest::Approx(1600.0).epsilon(1e-9));
}

TEST_CASE("cap_window horizon equals the AllowancePool bank")  // NOLINT
{
  const double window = mono_obj(zone_horizon90);
  const double pool = mono_obj(zone_banked, pool_90);
  CHECK(window == doctest::Approx(3900.0).epsilon(1e-9));
  CHECK(pool == doctest::Approx(window).epsilon(1e-9));
}

TEST_CASE(
    "cap_window SDDP: bounds match monolithic, cuts on the state")  // NOLINT
{
  SUBCASE("2-stage windows, one stage per phase")
  {
    const auto run = sddp_run(zone_window2, four_phases);
    INFO("LB=", run.lower, " UB=", run.upper, " cuts=", run.cuts);
    CHECK(run.lower == doctest::Approx(3000.0).epsilon(1e-6));
    CHECK(run.upper == doctest::Approx(3000.0).epsilon(1e-6));
    // Phases 1 and 3 hand a non-empty window to the next phase: the
    // backward pass must cut on the cumulative-emissions state.
    CHECK(run.cuts_on_cumulative > 0);
  }
  SUBCASE("windows aligned with two 2-stage phases need no state")
  {
    const auto run = sddp_run(zone_window2, two_phases);
    CHECK(run.lower == doctest::Approx(3000.0).epsilon(1e-6));
    CHECK(run.upper == doctest::Approx(3000.0).epsilon(1e-6));
    CHECK(run.cuts_on_cumulative == 0);
  }
  SUBCASE("horizon window agrees with the AllowancePool under SDDP")
  {
    const auto window = sddp_run(zone_horizon90, four_phases);
    const auto pool = sddp_run(zone_banked, four_phases, pool_90);
    CHECK(window.lower == doctest::Approx(3900.0).epsilon(1e-6));
    CHECK(window.upper == doctest::Approx(3900.0).epsilon(1e-6));
    CHECK(pool.upper == doctest::Approx(window.upper).epsilon(1e-6));
    CHECK(window.cuts_on_cumulative > 0);
  }
}

TEST_CASE("cap_window validation")  // NOLINT
{
  auto bad = cap_window_planning(
      R"({"uid": 1, "name": "z", "emission": "co2", "cap": 50,
          "cap_window": "weekly"})");
  CHECK(has_error(validate_planning(bad), "cap_window"));

  auto both = cap_window_planning(
      R"({"uid": 1, "name": "z", "emission": "co2", "cap": 50,
          "cap_window": 2, "allowance_pool": "pool"})",
      "",
      pool_90);
  CHECK(has_error(validate_planning(both), "exclusive"));

  auto good = cap_window_planning(zone_window2);
  CHECK_FALSE(has_error(validate_planning(good), "cap_window"));
}

TEST_CASE("cap_window typo fails the LP build instead of the horizon")
// NOLINT
{
  // validate_planning rejects "anual"; a build that skipped validation
  // (library API) used to fall back to ONE window for the whole horizon,
  // silently turning a yearly budget into a horizon-wide one.
  constexpr std::string_view zone_typo =
      R"({"uid": 1, "name": "z", "emission": "co2", "cap": 50,
          "cap_window": "anual"})";
  CHECK_THROWS_WITH(PlanningLP(cap_window_planning(zone_typo)),
                    doctest::Contains("cap_window"));
}

TEST_CASE("cap_window: StorageLP chain and window reset")  // NOLINT
{
  PlanningLP plp(cap_window_planning(zone_window2));
  REQUIRE(plp.resolve().value_or(0) == 1);
  auto& sys = plp.systems().front().front();
  const auto& li = sys.linear_interface();
  const auto col_low = li.get_col_low();
  const auto col_upp = li.get_col_upp();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stages = sys.phase().stages();
  REQUIRE(stages.size() == 4);
  const auto& zone = sys.elements<EmissionZoneLP>().front();

  // Horizon start and the window start (stage 3): fresh start columns
  // pinned at 0 t; inside a window the start is the previous stage's
  // end (the same column).
  for (const auto i : {0, 2}) {
    CAPTURE(i);
    const auto start = zone.eini_col_at(scenario, stages[i]);
    CHECK(col_low[start] == doctest::Approx(0.0));
    CHECK(col_upp[start] == doctest::Approx(0.0));
  }
  CHECK(zone.eini_col_at(scenario, stages[1])
        == zone.efin_col_at(scenario, stages[0]));
  CHECK(zone.eini_col_at(scenario, stages[3])
        == zone.efin_col_at(scenario, stages[2]));
  CHECK(zone.eini_col_at(scenario, stages[2])
        != zone.efin_col_at(scenario, stages[1]));
  // cumulative_cols() is the stage-end level (StorageLP efin).
  for (const auto& stage : stages) {
    CHECK(zone.cumulative_cols().at({scenario.uid(), stage.uid()})
          == zone.efin_col_at(scenario, stage));
  }
  // Signed stock (`free_level`): the level columns have no floor.
  const auto lvl = zone.efin_col_at(scenario, stages[1]);
  CHECK(col_low[lvl] <= -1e20);  // HiGHS -inf, CPLEX -1e20
}

TEST_CASE("cap_window: net-negative sources take the total below 0")
// NOLINT
{
  // Two stages, one window (horizon), cap 30 t.  `neg` (5 $/MWh,
  // −1 t/MWh, 10 MW) runs flat out: the running total is −10 t after
  // stage 1; stage 2 serves 10 MWh by `neg` and 40 MWh by `dirty`, so
  // C = −10 − 10 + 40 = 20 t ≤ 30 t.  Objective 10·5 + 10·5 + 40·10 =
  // 500 $.  A floor at 0 on the running total would force
  // dirty ≥ neg in stage 1 (5 + 5 MWh) and cost 525 $.
  constexpr std::string_view neg_case = R"({
    "options": {"output_format": "csv",
                "model_options": {"use_single_bus": true,
                                  "demand_fail_cost": 1000,
                                  "scale_objective": 1}},
    "simulation": {
      "annual_discount_rate": 0.0,
      "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1},
                      {"uid": 2, "first_block": 1, "count_block": 1}],
      "scenario_array": [{"uid": 1, "probability_factor": 1}]},
    "system": {
      "name": "cap_window_neg",
      "bus_array": [{"uid": 1, "name": "b1"}],
      "demand_array": [{"uid": 1, "name": "d1", "bus": "b1",
                        "lmax": [[10], [50]]}],
      "generator_array": [
        {"uid": 1, "name": "dirty", "bus": "b1", "gcost": 10,
         "pmax": 100, "capacity": 100},
        {"uid": 2, "name": "clean", "bus": "b1", "gcost": 100,
         "pmax": 100, "capacity": 100},
        {"uid": 3, "name": "neg", "bus": "b1", "gcost": 5,
         "pmax": 10, "capacity": 10}],
      "emission_array": [{"uid": 1, "name": "co2"}],
      "emission_zone_array": [{"uid": 1, "name": "z", "emission": "co2",
                               "cap": 30, "cap_window": "horizon"}],
      "emission_source_array": [
        {"uid": 1, "name": "dirty_co2", "generator": "dirty", "zone": "z",
         "emission": "co2", "rate": 1.0},
        {"uid": 2, "name": "neg_co2", "generator": "neg", "zone": "z",
         "emission": "co2", "rate": -1.0}]}
  })";
  Planning planning;
  planning.merge(parse_planning_json(neg_case));
  PlanningLP plp(std::move(planning));
  REQUIRE(plp.resolve().value_or(0) == 1);
  auto& sys = plp.systems().front().front();
  const auto& li = sys.linear_interface();
  CHECK(li.get_obj_value() == doctest::Approx(500.0).epsilon(1e-9));
  const auto& zone = sys.elements<EmissionZoneLP>().front();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stages = sys.phase().stages();
  const auto sol = li.get_col_sol();
  CHECK(sol[zone.efin_col_at(scenario, stages[0])] == doctest::Approx(-10.0));
  CHECK(sol[zone.efin_col_at(scenario, stages[1])] == doctest::Approx(20.0));
}
