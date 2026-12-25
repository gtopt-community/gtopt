// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// `transition_integrality = selective`: startup / shutdown columns are
// built continuous and made binary, after the whole LP is assembled, only
// for the units whose v / w enter a row other than their own logic,
// exclusion, min up / down and max-starts rows (ramps, tiers, min starts,
// user rows) or carry a negative cost.  The MIP keeps the `auto` optimum,
// and a v = w tie of a continuous pair is written as 0 / 0.

#include <algorithm>
#include <cmath>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/transition_integrality.hpp>

#include "json_parse_helpers.hpp"
#include "solver_test_helpers.hpp"

using namespace gtopt;

namespace
{

/// One variant of the two-unit fixture below.
struct Variant
{
  OptName global_ti {};
  OptName unit_ti {};
  bool ramps {false};
  OptReal shutdown_cost {};
  OptReal min_up_time {};
  OptInt max_starts {};
  OptInt min_starts {};
  bool relax {false};
  std::string continuous_phases {"none"};
  std::vector<std::string> user_rows {};
};

/// What a variant builds and solves to.
struct Result
{
  int u_int {0};
  int v_int {0};
  int w_int {0};
  int periods {0};
  double obj {0.0};
  bool continuous_transitions {false};
};

/// One bus, a forced load 30 / 150 / 30 / 150 MW, a cheap 100 MW unit g1
/// and a 100 MW peaker g2 under commitment "cm2" (pmin 20 MW, 200 $ per
/// start, 5 $/h no-load): g2 starts in blocks 1 and 3 and stops in 2.
[[nodiscard]] System make_system(const Variant& var)
{
  System sys {
      .name = "uc_selective",
      .bus_array = {{.uid = Uid {1}, .name = "b1"}},
      .demand_array = {{
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .lmax = std::vector<std::vector<double>> {{30.0, 150.0, 30.0, 150.0}},
          .forced = true,
      }},
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g1",
                  .bus = Uid {1},
                  .pmax = 100.0,
                  .gcost = 10.0,
                  .capacity = 100.0,
              },
              {
                  .uid = Uid {2},
                  .name = "g2",
                  .bus = Uid {1},
                  .pmax = 100.0,
                  .gcost = 30.0,
                  .capacity = 100.0,
              },
          },
  };
  Commitment cmt {
      .uid = Uid {2},
      .name = "cm2",
      .generator = Uid {2},
      .startup_cost = 200.0,
      .noload_cost = 5.0,
      .pmin = 20.0,
      .min_up_time = var.min_up_time,
      .initial_status = 0.0,
      .relax = var.relax,
      .transition_integrality = var.unit_ti,
  };
  if (var.shutdown_cost) {
    cmt.shutdown_cost = *var.shutdown_cost;
  }
  if (var.ramps) {
    cmt.ramp_up = 200.0;
    cmt.ramp_down = 200.0;
    cmt.startup_ramp = 60.0;
    cmt.shutdown_ramp = 60.0;
  }
  cmt.max_starts = var.max_starts;
  cmt.min_starts = var.min_starts;
  sys.commitment_array = {std::move(cmt)};
  Uid uc_uid {1};
  for (const auto& expr : var.user_rows) {
    sys.user_constraint_array.push_back({
        .uid = uc_uid,
        .name = std::format("uc{}", uc_uid),
        .expression = expr,
    });
    ++uc_uid;
  }
  return sys;
}

[[nodiscard]] Simulation make_simulation()
{
  Simulation sim;
  for (int b = 0; b < 4; ++b) {
    sim.block_array.push_back({.uid = Uid {b}, .duration = 1.0});
  }
  sim.stage_array = {{
      .uid = Uid {0},
      .first_block = 0,
      .count_block = 4,
      .chronological = true,
  }};
  sim.scenario_array = {{.uid = Uid {0}}};
  return sim;
}

[[nodiscard]] PlanningOptionsLP make_options(const Variant& var)
{
  PlanningOptions popts;
  popts.model_options.demand_fail_cost = 1000.0;
  popts.model_options.use_single_bus = true;
  popts.model_options.continuous_phases = var.continuous_phases;
  popts.model_options.transition_integrality = var.global_ti;
  popts.lp_matrix_options.solver_name = solver_test::first_mip_solver();
  return PlanningOptionsLP {std::move(popts)};
}

/// Build, count the integer u / v / w of "cm2" and solve.
[[nodiscard]] Result build_and_solve(const Variant& var)
{
  const auto options = make_options(var);
  const auto simulation = make_simulation();
  SimulationLP simulation_lp(simulation, options);
  const auto system = make_system(var);
  SystemLP system_lp(system, simulation_lp);
  auto&& li = system_lp.linear_interface();

  const auto& cm = system_lp.elements<CommitmentLP>().front();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto* ucols = cm.find_status_cols(scenario, stage);
  const auto* vcols = cm.find_startup_cols(scenario, stage);
  const auto* wcols = cm.find_shutdown_cols(scenario, stage);
  REQUIRE(ucols != nullptr);
  REQUIRE(vcols != nullptr);
  REQUIRE(wcols != nullptr);
  const auto count = [&](const auto& cols)
  {
    return static_cast<int>(std::ranges::count_if(
        cols, [&](const auto& kv) { return li.is_integer(kv.second); }));
  };
  Result res {
      .u_int = count(*ucols),
      .v_int = count(*vcols),
      .w_int = count(*wcols),
      .periods = static_cast<int>(ucols->size()),
      .continuous_transitions = cm.has_continuous_transitions(),
  };
  const auto status = li.resolve();
  REQUIRE(status.has_value());
  REQUIRE(status.value() == 0);
  res.obj = li.get_obj_value();
  return res;
}

}  // namespace

TEST_CASE("transition_integrality selective: names and helpers")  // NOLINT
{
  CHECK(enum_from_name<TransitionIntegrality>("selective")
        == TransitionIntegrality::selective);
  CHECK(enum_name(TransitionIntegrality::selective) == "selective");
  CHECK_FALSE(transition_cols_binary(TransitionIntegrality::selective));
  CHECK(transition_cols_selective(TransitionIntegrality::selective));
  CHECK_FALSE(transition_cols_selective(TransitionIntegrality::automatic));
  CHECK_FALSE(transition_cols_selective(TransitionIntegrality::continuous));
  CHECK_FALSE(transition_cols_selective(TransitionIntegrality::binary));

  // The rows a v = w tie can be lowered out of ...
  for (const auto name :
       {
           CommitmentLP::LogicName,
           CommitmentLP::ExclusionName,
           CommitmentLP::MinUpTimeName,
           CommitmentLP::MinDownTimeName,
           CommitmentLP::MinUpCrossName,
           CommitmentLP::MinDownCrossName,
           CommitmentLP::MaxStartsName,
       })
  {
    CAPTURE(name);
    CHECK(transition_tie_safe_row(name));
  }
  // ... and rows that reward it (or, min starts, need it).
  for (const auto name :
       {
           CommitmentLP::RampUpName,
           CommitmentLP::RampDownName,
           CommitmentLP::MinStartsName,
           CommitmentLP::StartupTypeName,
           CommitmentLP::HotStartName,
           CommitmentLP::WarmStartName,
           CommitmentLP::GenUpperName,
           std::string_view {"energy_trapezoid"},
           std::string_view {"power_ramp_up"},
       })
  {
    CAPTURE(name);
    CHECK_FALSE(transition_tie_safe_row(name));
  }
}

TEST_CASE(  // NOLINT
    "transition_integrality selective: which units keep binary v / w")
{
  SUBCASE("auto (default): v / w binary")
  {
    const auto r = build_and_solve({});
    REQUIRE(r.periods == 4);
    CHECK(r.u_int == 4);
    CHECK(r.v_int == 4);
    CHECK(r.w_int == 4);
    CHECK_FALSE(r.continuous_transitions);
  }

  SUBCASE("no ramp / user rows: continuous v / w, same optimum as auto")
  {
    const auto a = build_and_solve({});
    const auto s = build_and_solve({.global_ti = "selective"});
    CHECK(s.u_int == 4);
    CHECK(s.v_int == 0);
    CHECK(s.w_int == 0);
    CHECK(s.continuous_transitions);
    CHECK(s.obj == doctest::Approx(a.obj).epsilon(1e-9));
  }

  SUBCASE("start / stop ramps: v / w binary, same optimum as auto")
  {
    const auto a = build_and_solve({.ramps = true});
    const auto s = build_and_solve({.global_ti = "selective", .ramps = true});
    CHECK(s.v_int == 4);
    CHECK(s.w_int == 4);
    CHECK_FALSE(s.continuous_transitions);
    CHECK(s.obj == doctest::Approx(a.obj).epsilon(1e-9));
  }

  SUBCASE("min up time and max starts are tie-safe: still continuous")
  {
    const Variant base {
        .min_up_time = 2.0,
        .max_starts = 3,
    };
    auto sel = base;
    sel.global_ti = "selective";
    const auto a = build_and_solve(base);
    const auto s = build_and_solve(sel);
    CHECK(s.v_int == 0);
    CHECK(s.w_int == 0);
    CHECK(s.obj == doctest::Approx(a.obj).epsilon(1e-9));
  }

  SUBCASE("min starts (Σ v ≥ N) needs integrality: binary")
  {
    const auto s = build_and_solve({
        .global_ti = "selective",
        .min_starts = 1,
    });
    CHECK(s.v_int == 4);
    CHECK(s.w_int == 4);
  }

  SUBCASE("negative shutdown cost rewards v = w > 0: binary")
  {
    const auto a = build_and_solve({.shutdown_cost = -1.0});
    const auto s = build_and_solve({
        .global_ti = "selective",
        .shutdown_cost = -1.0,
    });
    CHECK(s.v_int == 4);
    CHECK(s.w_int == 4);
    CHECK(s.obj == doctest::Approx(a.obj).epsilon(1e-9));
  }

  SUBCASE("a user constraint on startup keeps the whole unit binary")
  {
    // Built after the commitment, decided on the finished LP: every
    // period's v / w of the unit becomes binary, not only the referenced
    // blocks.
    const auto a = build_and_solve({
        .user_rows = {"commitment('cm2').startup <= 1"},
    });
    const auto s = build_and_solve({
        .global_ti = "selective",
        .user_rows = {"commitment('cm2').startup <= 1"},
    });
    CHECK(s.v_int == 4);
    CHECK(s.w_int == 4);
    CHECK(s.obj == doctest::Approx(a.obj).epsilon(1e-9));
  }

  SUBCASE("a user constraint on shutdown promotes startup too")
  {
    const auto s = build_and_solve({
        .global_ti = "selective",
        .user_rows = {"commitment('cm2').shutdown <= 1"},
    });
    CHECK(s.v_int == 4);
    CHECK(s.w_int == 4);
  }

  SUBCASE("a user constraint on status only leaves v / w continuous")
  {
    const auto s = build_and_solve({
        .global_ti = "selective",
        .user_rows = {"commitment('cm2').status <= 1"},
    });
    CHECK(s.v_int == 0);
    CHECK(s.w_int == 0);
  }

  SUBCASE("per-unit selective wins over the global value")
  {
    const auto s = build_and_solve({
        .global_ti = "binary",
        .unit_ti = "selective",
    });
    CHECK(s.v_int == 0);
    CHECK(s.w_int == 0);
    const auto b = build_and_solve({
        .global_ti = "selective",
        .unit_ti = "auto",
    });
    CHECK(b.v_int == 4);
    CHECK(b.w_int == 4);
  }

  SUBCASE("relax / continuous phases: nothing integer, nothing pending")
  {
    const auto r = build_and_solve({
        .global_ti = "selective",
        .relax = true,
    });
    CHECK(r.u_int == 0);
    CHECK(r.v_int == 0);
    CHECK(r.w_int == 0);
    CHECK_FALSE(r.continuous_transitions);
    const auto c = build_and_solve({
        .global_ti = "selective",
        .continuous_phases = "all",
    });
    CHECK(c.u_int == 0);
    CHECK(c.v_int == 0);
    CHECK_FALSE(c.continuous_transitions);
  }
}

TEST_CASE(  // NOLINT
    "transition_integrality selective: a v = w tie is written as 0 / 0")
{
  // A must-run unit without start / stop costs: every period has
  // u − u₋₁ = 0, so v = w = x is feasible.  Pin x = ½ in period 2 by
  // its lower bounds (after the build, like a solver tie would land).
  for (const auto* mode : {"selective", "continuous"}) {
    CAPTURE(mode);
    PlanningOptions popts;
    popts.model_options.demand_fail_cost = 1000.0;
    popts.model_options.use_single_bus = true;
    popts.model_options.transition_integrality = mode;
    popts.lp_matrix_options.solver_name = solver_test::first_mip_solver();
    const PlanningOptionsLP options(std::move(popts));
    const auto simulation = make_simulation();
    SimulationLP simulation_lp(simulation, options);
    auto system = make_system({});
    auto& cmt = system.commitment_array.front();
    cmt.startup_cost = 0.0;
    cmt.noload_cost = 0.0;
    cmt.must_run = true;
    cmt.initial_status = 1.0;
    SystemLP system_lp(system, simulation_lp);
    auto&& li = system_lp.linear_interface();

    const auto& cm = system_lp.elements<CommitmentLP>().front();
    REQUIRE(cm.has_continuous_transitions());
    const auto& scenario = simulation_lp.scenarios().front();
    const auto& stage = simulation_lp.stages().front();
    const auto* vcols = cm.find_startup_cols(scenario, stage);
    const auto* wcols = cm.find_shutdown_cols(scenario, stage);
    REQUIRE(vcols != nullptr);
    REQUIRE(wcols != nullptr);
    const auto vcol = vcols->at(make_uid<Block>(2));
    const auto wcol = wcols->at(make_uid<Block>(2));
    CHECK_FALSE(li.is_integer(vcol));
    CHECK_FALSE(li.is_integer(wcol));
    li.set_col_low(vcol, 0.5);
    li.set_col_low(wcol, 0.5);
    const auto status = li.resolve();
    REQUIRE(status.has_value());
    REQUIRE(status.value() == 0);
    CHECK(li.get_col_sol()[vcol] == doctest::Approx(0.5));
    CHECK(li.get_col_sol()[wcol] == doctest::Approx(0.5));

    OutputContext oc(system_lp.system_context(),
                     li,
                     system_lp.scene().uid(),
                     system_lp.phase().uid(),
                     /*is_continuous_phase=*/false);
    REQUIRE(cm.add_to_output(oc));
    for (const auto* field : {"startup", "shutdown"}) {
      CAPTURE(field);
      const OutputContext::ClassFieldName key {"Commitment", field, "sol"};
      const auto it = oc.fields().find(key);
      REQUIRE(it != oc.fields().end());
      REQUIRE_FALSE(it->second.empty());
      const auto& entries = it->second.front().entries;
      REQUIRE_FALSE(entries.empty());
      // Never the 1 / 1 that round(½) gives: the exact model's 0 / 0.
      CHECK(std::ranges::all_of(entries,
                                [](const auto& e) { return e.second == 0.0; }));
    }
  }
}

TEST_CASE(  // NOLINT
    "transition_integrality selective: e2e from JSON, same optimum as auto")
{
  // Two peakers with commitment, one with start / stop ramps, and a user
  // constraint on the other one's shutdown; a third unit without ramps
  // or user rows stays continuous under `selective`.
  const auto json = [](std::string_view mode)
  {
    return std::format(R"({{
  "options": {{
    "model_options": {{
      "demand_fail_cost": 1000,
      "use_single_bus": true,
      "transition_integrality": "{}"
    }}
  }},
  "simulation": {{
    "block_array": [
      {{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}},
      {{"uid": 3, "duration": 1}}, {{"uid": 4, "duration": 1}},
      {{"uid": 5, "duration": 1}}, {{"uid": 6, "duration": 1}}
    ],
    "stage_array": [
      {{"uid": 1, "first_block": 0, "count_block": 6, "chronological": true}}
    ],
    "scenario_array": [{{"uid": 1}}]
  }},
  "system": {{
    "name": "uc_selective_e2e",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{
      "uid": 1, "name": "d1", "bus": 1, "forced": true,
      "lmax": [[40, 190, 60, 260, 120, 210]]
    }}],
    "generator_array": [
      {{"uid": 1, "name": "base", "bus": 1, "pmax": 100, "gcost": 10,
        "capacity": 100}},
      {{"uid": 2, "name": "ramped", "bus": 1, "pmax": 80, "gcost": 25,
        "capacity": 80}},
      {{"uid": 3, "name": "capped", "bus": 1, "pmax": 80, "gcost": 30,
        "capacity": 80}},
      {{"uid": 4, "name": "plain", "bus": 1, "pmax": 80, "gcost": 35,
        "capacity": 80}}
    ],
    "commitment_array": [
      {{"uid": 2, "name": "uc_ramped", "generator": 2, "pmin": 20,
        "startup_cost": 150, "noload_cost": 4, "initial_status": 0,
        "ramp_up": 50, "ramp_down": 50, "startup_ramp": 40,
        "shutdown_ramp": 40}},
      {{"uid": 3, "name": "uc_capped", "generator": 3, "pmin": 25,
        "startup_cost": 120, "shutdown_cost": 10, "noload_cost": 3,
        "initial_status": 0, "min_up_time": 2}},
      {{"uid": 4, "name": "uc_plain", "generator": 4, "pmin": 15,
        "startup_cost": 90, "noload_cost": 2, "initial_status": 0,
        "min_down_time": 2, "max_starts": 2}}
    ],
    "user_constraint_array": [
      {{"uid": 1, "name": "one_stop",
        "expression": "commitment('uc_capped').shutdown <= 1"}}
    ]
  }}
}})",
                       mode);
  };

  struct Solved
  {
    double obj {0.0};
    int ints {0};
    std::vector<int> transition_ints {};
    bool integral_transitions {true};
  };
  const auto solve = [&](std::string_view mode)
  {
    auto planning = test_json::planning_from_json(json(mode));
    planning.options.lp_matrix_options.solver_name =
        solver_test::first_mip_solver();
    const PlanningOptionsLP options(planning.options);
    SimulationLP simulation_lp(planning.simulation, options);
    SystemLP system_lp(planning.system, simulation_lp);
    auto&& li = system_lp.linear_interface();
    Solved out;
    for (Index i = 0; i < li.get_numcols(); ++i) {
      out.ints += li.is_integer(ColIndex {i}) ? 1 : 0;
    }
    const auto status = li.resolve();
    REQUIRE(status.has_value());
    REQUIRE(status.value() == 0);
    out.obj = li.get_obj_value();
    const auto& scenario = simulation_lp.scenarios().front();
    const auto& stage = simulation_lp.stages().front();
    for (const auto& cm : system_lp.elements<CommitmentLP>()) {
      const auto* vcols = cm.find_startup_cols(scenario, stage);
      const auto* wcols = cm.find_shutdown_cols(scenario, stage);
      REQUIRE(vcols != nullptr);
      REQUIRE(wcols != nullptr);
      int n = 0;
      for (const auto* cols : {vcols, wcols}) {
        for (const auto& [buid, col] : *cols) {
          n += li.is_integer(col) ? 1 : 0;
          const double x = li.get_col_sol()[col];
          if (std::abs(x - std::round(x)) > 1e-6) {
            out.integral_transitions = false;
          }
        }
      }
      out.transition_ints.push_back(n);
    }
    return out;
  };

  const auto all = solve("auto");
  const auto sel = solve("selective");
  CHECK(sel.obj == doctest::Approx(all.obj).epsilon(1e-9));
  REQUIRE(all.transition_ints.size() == 3);
  REQUIRE(sel.transition_ints.size() == 3);
  // auto: 6 periods × (v, w) binary on every unit.
  CHECK(all.transition_ints == std::vector<int> {12, 12, 12});
  // selective: ramps (uc_ramped) and the user row (uc_capped) keep them;
  // uc_plain (min down time, max starts only) is continuous.
  CHECK(sel.transition_ints == std::vector<int> {12, 12, 0});
  CHECK(sel.ints == all.ints - 12);
  // With positive start costs a v = w tie costs money, so the continuous
  // v / w of uc_plain land on 0 / 1 at the optimum.
  CHECK(all.integral_transitions);
  CHECK(sel.integral_transitions);
}
