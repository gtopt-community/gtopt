// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_model_correctness_fixes.cpp
 * @brief     Regressions of the model-correctness review fixes
 * @date      2026-12-02
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One TEST_CASE per defect, each on a small hand-checked case:
 *   - a waterway turbine over an elided generator rejects a positive
 *     waterway fmin instead of dropping it;
 *   - a global DecisionVariable whose anchor stage is inactive in phase 0
 *     still chains (and charges its cost) as an implicit state;
 *   - SimulationLP::phase_is_continuous on a flat-array StageLP;
 *   - the converter energy_power_ratio row is emitted once per stage, not
 *     once per scenario;
 *   - ModelOptions::covers / has_any see auto_scale*, risk_rank_by and
 *     risk_tail;
 *   - validate_planning walks a stage with an unset count_block;
 *   - a file-scheduled emission capture is rejected, not read as 0;
 *   - a certified cut for an unknown scene is skipped, not put on scene 0;
 *   - evaluate_cvar rejects an index outside the solution vector.
 */

#include <algorithm>
#include <array>
#include <format>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cut_audit.hpp>
#include <gtopt/cut_audit_lp.hpp>
#include <gtopt/decision_variable_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/junction_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/model_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/risk_measure_lp.hpp>
#include <gtopt/sddp_cut_store.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/turbine_lp.hpp>
#include <gtopt/validate_planning.hpp>
#include <gtopt/waterway_lp.hpp>

using namespace gtopt;

namespace
{

[[nodiscard]] Planning planning_from(const std::string& json)
{
  Planning base;
  base.merge(parse_planning_json(json));
  return base;
}

[[nodiscard]] bool any_contains(const std::vector<std::string>& v,
                                std::string_view needle)
{
  return std::ranges::any_of(v,
                             [&](const auto& s) { return s.contains(needle); });
}

}  // namespace

// ─── Turbine over an elided generator keeps the waterway fmin ─────────────

TEST_CASE("Turbine over an offline generator does not drop the waterway fmin")
// NOLINT
{
  // Hydro generator capacity 0.  Un-reduced LP: gen = 0 and the row
  // `gen = rate · flow` force flow = 0, so a waterway fmin > 0 is
  // infeasible.  With lp_reduction the generation columns are elided and
  // the turbine pins the waterway flow instead; that pin used to be
  // [0, 0] whatever the fmin, silently turning the infeasible case into
  // a feasible one with the minimum flow dropped.  It now fails the LP
  // build with the waterway fmin named, and fmin = 0 is unchanged.
  const Simulation simulation {
      .block_array =
          {
              {
                  .uid = Uid {1},
                  .duration = 1.0,
              },
              {
                  .uid = Uid {2},
                  .duration = 2.0,
              },
          },
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = 2,
              },
          },
      .scenario_array =
          {
              {
                  .uid = Uid {0},
              },
          },
  };
  const auto make_system = [](double fmin)
  {
    const System system {
        .name = "TurbineFmin",
        .bus_array =
            {
                {
                    .uid = Uid {1},
                    .name = "b1",
                },
            },
        .demand_array =
            {
                {
                    .uid = Uid {1},
                    .name = "d1",
                    .bus = Uid {1},
                    .capacity = 50.0,
                },
            },
        .generator_array =
            {
                {
                    .uid = Uid {1},
                    .name = "hydro_gen",
                    .bus = Uid {1},
                    .gcost = 5.0,
                    .capacity = 0.0,
                },
                {
                    .uid = Uid {2},
                    .name = "thermal",
                    .bus = Uid {1},
                    .gcost = 100.0,
                    .capacity = 200.0,
                },
            },
        .junction_array =
            {
                {
                    .uid = Uid {1},
                    .name = "j_up",
                    .drain = true,
                },
                {
                    .uid = Uid {2},
                    .name = "j_down",
                    .drain = true,
                },
            },
        .waterway_array =
            {
                {
                    .uid = Uid {1},
                    .name = "ww1",
                    .junction_a = Uid {1},
                    .junction_b = Uid {2},
                    .fmin = fmin,
                    .fmax = 100.0,
                },
            },
        .flow_array =
            {
                {
                    .uid = Uid {1},
                    .name = "inflow",
                    .junction = Uid {1},
                    .discharge = 20.0,
                },
            },
        .turbine_array =
            {
                {
                    .uid = Uid {1},
                    .name = "tur1",
                    .waterway = Uid {1},
                    .generator = Uid {1},
                    .production_factor = 2.0,
                },
            },
    };
    return system;
  };
  const auto options_for = [](bool reduce)
  {
    PlanningOptions popts;
    popts.model_options.demand_fail_cost = 10000.0;
    popts.model_options.lp_reduction = reduce;
    return PlanningOptionsLP(popts);
  };

  SUBCASE("lp_reduction, fmin = 10: build error naming the waterway fmin")
  {
    const auto options = options_for(true);
    SimulationLP sim_lp(simulation, options);
    const auto system = make_system(10.0);
    CHECK_THROWS_WITH_AS(SystemLP(system, sim_lp),
                         doctest::Contains("waterway.fmin"),
                         LpBuildError);
  }
  SUBCASE("no lp_reduction, fmin = 10: the LP is infeasible")
  {
    const auto options = options_for(false);
    SimulationLP sim_lp(simulation, options);
    const auto system = make_system(10.0);
    SystemLP sys_lp(system, sim_lp);
    CHECK_FALSE(sys_lp.linear_interface().resolve().has_value());
  }
  SUBCASE("fmin = 0: no water through the offline turbine")
  {
    for (const bool reduce : {false, true}) {
      CAPTURE(reduce);
      const auto options = options_for(reduce);
      SimulationLP sim_lp(simulation, options);
      const auto system = make_system(0.0);
      SystemLP sys_lp(system, sim_lp);
      auto&& lp = sys_lp.linear_interface();
      REQUIRE(lp.resolve().has_value());
      const auto& ww = sys_lp.elements<WaterwayLP>().front();
      const auto& scenario = sim_lp.scenarios().front();
      const auto& stage = sim_lp.stages().front();
      for (const auto& block : stage.blocks()) {
        const auto col = ww.lookup_flow_col(scenario, stage, block.uid());
        REQUIRE(col.has_value());
        CHECK(lp.get_col_sol()[col.value_or(ColIndex {0})]
              == doctest::Approx(0.0));
      }
    }
  }
}

// ─── Global DecisionVariable: inactive anchor stage in phase 0 ────────────

TEST_CASE(  // NOLINT
    "Global DecisionVariable inactive at phase 0's last stage still chains")
{
  // `cargo` (scope global, two one-stage phases) is inactive in stage 1,
  // the anchor of phase 0.  Phase 0 used to build no column: its cost was
  // never charged and phase 1 linked to a missing key (free copy).  The
  // implicit state now has a column in every phase, so the result equals
  // the always-active case (test_decision_variable_global_phases.cpp):
  // phase 1 picks cargo = 50 myopically, phase 2 is pinned to it,
  // 10·50 + 50 + 10·50 + 100·30 = 4050.
  constexpr std::string_view json = R"js({
  "options": {
    "annual_discount_rate": 0.0,
    "output_format": "csv",
    "output_compression": "uncompressed",
    "model_options": { "use_single_bus": true, "scale_objective": 1,
                       "demand_fail_cost": 10000 }
  },
  "simulation": {
    "block_array": [ { "uid": 1, "duration": 1 }, { "uid": 2, "duration": 1 } ],
    "stage_array": [
      { "uid": 1, "first_block": 0, "count_block": 1 },
      { "uid": 2, "first_block": 1, "count_block": 1 }
    ],
    "phase_array": [
      { "uid": 1, "first_stage": 0, "count_stage": 1 },
      { "uid": 2, "first_stage": 1, "count_stage": 1 }
    ],
    "scenario_array": [ { "uid": 1, "probability_factor": 1.0 } ]
  },
  "system": {
    "name": "lng_global_inactive_anchor",
    "bus_array": [ { "uid": 1, "name": "b1" } ],
    "demand_array": [ { "uid": 1, "name": "d1", "bus": 1,
                        "lmax": [[50], [80]] } ],
    "generator_array": [
      { "uid": 1, "name": "lng", "bus": 1, "gcost": 10, "capacity": 200 },
      { "uid": 2, "name": "peaker", "bus": 1, "gcost": 100, "capacity": 200 }
    ],
    "decision_variable_array": [
      { "uid": 1, "name": "cargo", "lower_bound": 0, "upper_bound": 100,
        "cost": 1.0, "scope": "global", "active": [0, 1] }
    ],
    "user_constraint_array": [
      { "uid": 1, "name": "lng_cap",
        "expression":
          "generator('lng').generation <= decision_variable('cargo').value" }
    ]
  }
})js";
  PlanningLP plp(planning_from(std::string {json}));
  REQUIRE(plp.resolve().has_value());
  std::vector<double> cargo;
  double total = 0.0;
  for (auto& sys : plp.systems().front()) {
    const auto& dv = sys.elements<DecisionVariableLP>().front();
    const auto& holder = dv.value_cols_holder();
    REQUIRE_FALSE(holder.empty());
    const auto& bcols = holder.begin()->second;
    REQUIRE_FALSE(bcols.empty());
    cargo.push_back(
        sys.linear_interface().get_col_sol()[bcols.begin()->second]);
    total += sys.linear_interface().get_obj_value();
  }
  REQUIRE(cargo.size() == 2);
  CHECK(cargo[0] == doctest::Approx(50.0));
  CHECK(cargo[1] == doctest::Approx(cargo[0]));
  CHECK(total == doctest::Approx(4050.0));
}

TEST_CASE("SimulationLP::phase_is_continuous on a flat-array stage")  // NOLINT
{
  // The flat stage array carries no phase index (unknown_index); the
  // continuous-phase lookup used to index `phases()` with it.  It now
  // resolves the phase by stage uid.
  const Simulation simulation {
      .block_array =
          {
              {
                  .uid = Uid {1},
                  .duration = 1.0,
              },
              {
                  .uid = Uid {2},
                  .duration = 1.0,
              },
          },
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = 1,
              },
              {
                  .uid = Uid {2},
                  .first_block = 1,
                  .count_block = 1,
              },
          },
      .scenario_array =
          {
              {
                  .uid = Uid {1},
              },
          },
      .phase_array =
          {
              {
                  .uid = Uid {1},
                  .first_stage = 0,
                  .count_stage = 1,
              },
              {
                  .uid = Uid {2},
                  .first_stage = 1,
                  .count_stage = 1,
                  .continuous = true,
              },
          },
  };
  const PlanningOptionsLP options;
  const SimulationLP sim_lp(simulation, options);
  REQUIRE(sim_lp.stages().size() == 2);
  // Flat copies: unknown phase index, resolved through the uid.
  CHECK_FALSE(sim_lp.phase_is_continuous(sim_lp.stages().front()));
  CHECK(sim_lp.phase_is_continuous(sim_lp.stages().back()));
  // Per-phase copies agree.
  for (const auto& phase : sim_lp.phases()) {
    for (const auto& stage : phase.stages()) {
      CHECK(sim_lp.phase_is_continuous(stage) == phase.is_continuous());
    }
  }
}

// ─── Converter energy_power_ratio row: once per stage ──────────────────────

TEST_CASE("Converter energy_power_ratio row is emitted once per stage")
// NOLINT
{
  // Two equiprobable identical scenarios in one scene: the duration row
  // couples two stage-level capacity columns, so it is one row, not one
  // per scenario (identical, linearly dependent copies).  Same optimum
  // as the one-scenario hand-computed case (1000 + 2·400 + 1·100 = 1900).
  const auto build = [](std::string_view extra)
  {
    const auto json = std::format(R"({{
    "options": {{"annual_discount_rate": 0.0, "output_format": "csv",
                "model_options": {{"use_single_bus": true,
                                  "demand_fail_cost": 10000,
                                  "scale_objective": 1}}}},
    "simulation": {{
      "block_array": [{{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}}],
      "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 2}}],
      "scenario_array": [{{"uid": 1, "probability_factor": 0.5}},
                         {{"uid": 2, "probability_factor": 0.5}}]}},
    "system": {{
      "name": "bat_ratio_two_scenarios",
      "bus_array": [{{"uid": 1, "name": "b1"}}],
      "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1",
                        "lmax": [[0, 100]]}}],
      "generator_array": [
        {{"uid": 1, "name": "cheap", "bus": "b1", "gcost": 10,
          "pmax": [[100, 0]], "capacity": 100}},
        {{"uid": 2, "name": "peaker", "bus": "b1", "gcost": 1000,
          "capacity": 100}}],
      "battery_array": [{{"uid": 1, "name": "bat", "bus": "b1",
        "input_efficiency": 1, "output_efficiency": 1,
        "annual_standing_loss": 0, "daily_cycle": false, "eini": 0,
        "pmax_charge": 1000, "pmax_discharge": 1000,
        "capacity": 0, "expcap": 1, "expmod": 1000, "capmax": 1000,
        "annual_capcost": 8760,
        "power_capacity": 0, "power_expcap": 1, "power_expmod": 1000,
        "power_capmax": 1000, "power_annual_capcost": 4380 {}}}]}}
  }})",
                                  extra);
    auto plp = std::make_unique<PlanningLP>(planning_from(json));
    const auto result = plp->resolve();
    REQUIRE(result.has_value());
    const auto& li = plp->systems().front().front().linear_interface();
    return std::pair {li.get_numrows(), li.get_obj_value()};
  };
  const auto [rows_free, obj_free] = build("");
  const auto [rows_ratio, obj_ratio] = build(R"(, "energy_power_ratio": 4)");
  CHECK(rows_ratio - rows_free == 1);
  CHECK(obj_free == doctest::Approx(1300.0));
  CHECK(obj_ratio == doctest::Approx(1900.0));
}

// ─── ModelOptions::covers / has_any ────────────────────────────────────────

TEST_CASE("ModelOptions covers and has_any see every merged field")  // NOLINT
{
  // A cascade level overriding only one of these used to be "covered" by
  // the base options, so the level reused the base LP and silently
  // ignored the override.
  const auto check_field = [](auto set)
  {
    ModelOptions over;
    set(over);
    const ModelOptions base;
    CHECK(over.has_any());
    CHECK_FALSE(base.covers(over));
    ModelOptions merged;
    merged.merge(over);
    CHECK(merged.covers(over));
  };
  check_field([](ModelOptions& m) { m.auto_scale = false; });
  check_field([](ModelOptions& m) { m.auto_scale_batteries = false; });
  check_field([](ModelOptions& m) { m.auto_scale_storage = false; });
  check_field([](ModelOptions& m) { m.risk_rank_by = Name {"index"}; });
  check_field([](ModelOptions& m) { m.risk_tail = Name {"lower"}; });
}

// ─── validate_planning: unset count_block ─────────────────────────────────

TEST_CASE("validate_planning checks a stage with an unset count_block")
// NOLINT
{
  // Stage 2 starts at block 1 with count_block unset (= every remaining
  // block, the C++ default).  `first_block + count_block` wrapped to
  // first_block − 1 and the point-sampling check skipped the stage: the missing
  // Block.time went unreported.
  constexpr std::string_view json = R"({
    "options": {"model_options": {"use_single_bus": true}},
    "simulation": {
      "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1},
                      {"uid": 3, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1},
                      {"uid": 2, "first_block": 1, "count_block": 2,
                       "sampling": "point"}],
      "scenario_array": [{"uid": 1, "probability_factor": 1}]},
    "system": {
      "name": "point_unset_count",
      "bus_array": [{"uid": 1, "name": "b1"}]}
  })";
  auto planning = planning_from(std::string {json});
  // The JSON contract requires count_block; the C++ default (unset) is
  // std::dynamic_extent.
  planning.simulation.stage_array.back().count_block = std::dynamic_extent;
  const auto r = validate_planning(planning);
  CHECK(any_contains(r.errors, "sampling 'point' needs"));
}

// ─── Emission capture as a file schedule ──────────────────────────────────

namespace
{
// clang-format off
constexpr std::string_view capture_case = R"({
  "options": {"output_format": "csv",
              "model_options": {"use_single_bus": true,
                                "demand_fail_cost": 1000,
                                "scale_objective": 1}},
  "simulation": {
    "annual_discount_rate": 0.0,
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]},
  "system": {
    "name": "capture_file",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": 10}],
    "generator_array": [
      {"uid": 1, "name": "dirty", "bus": "b1", "gcost": 10,
       "pmax": 100, "capacity": 100,
       "emission_captures": [{"emission": "co2", "rate": RATE}]}],
    "emission_array": [{"uid": 1, "name": "co2"}],
    "emission_zone_array": [{"uid": 1, "name": "z", "emission": "co2",
                             "cap": 5}],
    "emission_source_array": [{"uid": 1, "name": "dirty_co2",
                               "generator": "dirty", "zone": "z",
                               "emission": "co2", "rate": 1.0}]}
})";
// clang-format on

[[nodiscard]] std::string capture_json(std::string_view rate)
{
  std::string s {capture_case};
  s.replace(s.find("RATE"), 4, rate);
  return s;
}
}  // namespace

TEST_CASE("Emission capture given as a file schedule is rejected")  // NOLINT
{
  // The LP layer cannot read a FileSched capture rate and used to treat it
  // as 0 (the full emissions counted against the cap).
  SUBCASE("validate_planning names the generator and field")
  {
    auto planning = planning_from(capture_json(R"("capture_rate")"));
    const auto r = validate_planning(planning);
    CHECK(
        any_contains(r.errors, "Generator 'dirty': emission_captures[].rate"));
  }
  SUBCASE("an unvalidated build fails instead of reading 0")
  {
    CHECK_THROWS_WITH(PlanningLP(planning_from(capture_json(R"("cap")"))),
                      doctest::Contains("emission_captures[].rate"));
  }
  SUBCASE("a scalar capture rate still works: 50 % of 10 t under a 5 t cap")
  {
    PlanningLP plp(planning_from(capture_json("0.5")));
    const auto r = plp.resolve();
    REQUIRE(r.has_value());
    CHECK(plp.systems().front().front().linear_interface().get_obj_value()
          == doctest::Approx(100.0));
  }
}

// ─── Certified cuts: unknown scene, iteration < 1 ─────────────────────────

TEST_CASE("table_to_stored_cuts skips a cut of an unknown scene")  // NOLINT
{
  constexpr std::string_view json = R"({
    "options": {"output_format": "csv",
                "model_options": {"use_single_bus": true,
                                  "scale_objective": 1}},
    "simulation": {
      "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
      "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1},
                      {"uid": 2, "first_block": 1, "count_block": 1}],
      "phase_array": [{"uid": 1, "first_stage": 0, "count_stage": 1},
                      {"uid": 2, "first_stage": 1, "count_stage": 1}],
      "scenario_array": [{"uid": 1, "probability_factor": 1}]},
    "system": {
      "name": "cuts_unknown_scene",
      "bus_array": [{"uid": 1, "name": "b1"}],
      "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": 10}],
      "generator_array": [{"uid": 1, "name": "g1", "bus": "b1",
                           "gcost": 10, "capacity": 100}]}
  })";
  PlanningLP plp(planning_from(std::string {json}));
  register_alpha_variables(plp, first_scene_index(), 1.0);
  const auto scene_uid =
      static_cast<int>(plp.simulation().scenes().front().uid());

  cuts::CutTable t;
  t.has_phase = true;
  t.has_iteration = true;
  t.rows = {
      cuts::CutRow {
          .phase = 1,
          .iteration = 1,
          .scene = scene_uid + 99,
          .rhs = 5.0,
      },
  };
  std::vector<std::string> warnings;
  const auto unknown = cuts::table_to_stored_cuts(t, plp, warnings);
  REQUIRE(unknown.has_value());
  CHECK(unknown.value_or(std::vector<StoredCut> {}).empty());
  CHECK(any_contains(warnings, "for a scene this case does not have"));

  // A known scene with iteration 0: installed as iteration 1, reported.
  t.rows.front().scene = scene_uid;
  t.rows.front().iteration = 0;
  warnings.clear();
  const auto known = cuts::table_to_stored_cuts(t, plp, warnings);
  REQUIRE(known.has_value());
  CHECK(known.value_or(std::vector<StoredCut> {}).size() == 1);
  CHECK(any_contains(warnings, "iteration < 1"));
}

// ─── evaluate_cvar: out-of-range indices are errors ───────────────────────

TEST_CASE("evaluate_cvar rejects an index outside the solution")  // NOLINT
{
  CvarLayout layout;
  layout.endogenous = true;
  layout.weight = 0.5;
  layout.eta_col = ColIndex {1};
  layout.scenarios = {
      CvarScenarioTerm {
          .probability = 1.0,
          .excess_col = ColIndex {0},
          .row = RowIndex {0},
          .coefs = {{ColIndex {1}, 2.0}},
      },
  };
  const std::array<double, 2> sol {
      3.0,
      7.0,
  };
  const std::array<double, 1> duals {0.25};

  const auto ok = evaluate_cvar(layout, std::span {sol}, std::span {duals});
  REQUIRE(ok.has_value());
  const auto good = ok.value_or(CvarSolution {});
  CHECK(good.eta == doctest::Approx(7.0));
  REQUIRE(good.scenarios.size() == 1);
  CHECK(good.scenarios.front().cost == doctest::Approx(14.0));
  CHECK(good.scenarios.front().dual == doctest::Approx(0.25));

  // Empty duals (unavailable): μ = 0, still a valid evaluation.
  CHECK(evaluate_cvar(layout, std::span {sol}, std::span<const double> {})
            .has_value());

  // η column past the end of the primal vector: an error, not η = 0.
  layout.eta_col = ColIndex {5};
  const auto bad = evaluate_cvar(layout, std::span {sol}, std::span {duals});
  REQUIRE_FALSE(bad.has_value());
  CHECK(bad.error().contains("eta column"));

  // A row past the end of a non-empty dual vector: an error, not μ = 0.
  layout.eta_col = ColIndex {1};
  layout.scenarios.front().row = RowIndex {3};
  CHECK_FALSE(
      evaluate_cvar(layout, std::span {sol}, std::span {duals}).has_value());
}
