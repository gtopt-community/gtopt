// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_flow_fcost_band.cpp
 * @brief     `Flow.fcost` makes the flow a priced band [0, discharge]
 *            (#1161)
 * @date      2026-12-14
 *
 * The `Flow.fcost` contract (include/gtopt/flow.hpp): with `fcost` set
 * the column is the band `0 <= flow <= discharge` (`+inf` without a
 * discharge) priced at `fcost · flow · duration`; without `fcost` it
 * stays the hard equality `flow = discharge`.  Before #1161 a Flow with
 * both fields was forced to `flow = discharge` (AMEBA: every dam inflow
 * pinned at its 9e4 m3/s cap).
 *
 * Fixture: one bus, demand 50 MW, hydro (PF 1, gcost 5) on a waterway
 * j_up -> j_down (drain), thermal gcost 80.  j_up drains freely, so the
 * water value at j_up is 80 - 5 = 75 $/(m3/s)/h while the hydro is not
 * saturated.  Two blocks of 1 h and 2 h.
 */
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/flow_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace test_flow_fcost_band
{

namespace
{

constexpr double kDemand = 50.0;
constexpr double kHydroCost = 5.0;
constexpr double kThermalCost = 80.0;
constexpr double kHours = 3.0;  // 1 h + 2 h

struct Case
{
  std::optional<double> discharge {};
  std::optional<double> fcost {};
  bool lp_reduction {false};
  std::string uc_expression {};
  /// AR(1) model on the flow + a second stage (block 3, 1 h) whose
  /// columns `solve` reports (the first stage has no lag).
  bool ar_two_stages {false};
};

struct Result
{
  double obj {};
  std::size_t n_flow_cols {};
  std::vector<double> low;
  std::vector<double> upp;
  std::vector<double> sol;
};

/// Build + solve; @p after_build runs on the built LP before the solve
/// (used to apply an aperture update).
template<typename AfterBuild>
Result solve(const Case& c, const AfterBuild& after_build)
{
  const Array<Bus> bus_array = {{.uid = Uid {1}, .name = "b1"}};
  const Array<Generator> generator_array = {
      {
          .uid = Uid {1},
          .name = "hydro",
          .bus = Uid {1},
          .gcost = kHydroCost,
          .capacity = 200.0,
      },
      {
          .uid = Uid {2},
          .name = "thermal",
          .bus = Uid {1},
          .gcost = kThermalCost,
          .capacity = 200.0,
      },
  };
  const Array<Demand> demand_array = {
      {
          .uid = Uid {1},
          .name = "d1",
          .bus = Uid {1},
          .capacity = kDemand,
      },
  };
  const Array<Junction> junction_array = {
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
  };

  Flow flow {
      .uid = Uid {1},
      .name = "nphi",
      .direction = 1,
      .junction = Uid {1},
  };
  if (c.discharge.has_value()) {
    flow.discharge = *c.discharge;
  }
  if (c.fcost.has_value()) {
    flow.fcost = *c.fcost;
  }
  if (c.ar_two_stages) {
    flow.inflow_model = InflowModel {
        .type = Name {"ar1"},
        .phi = 0.5,
    };
  }
  const Array<Flow> flow_array = {flow};

  const Array<Waterway> waterway_array = {
      {
          .uid = Uid {1},
          .name = "ww1",
          .junction_a = Uid {1},
          .junction_b = Uid {2},
          .fmin = 0.0,
          .fmax = 200.0,
      },
  };
  const Array<Turbine> turbine_array = {
      {
          .uid = Uid {1},
          .name = "tur1",
          .waterway = Uid {1},
          .generator = Uid {1},
          .production_factor = 1.0,
      },
  };

  Simulation simulation = {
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
      .stage_array = {{
          .uid = Uid {1},
          .first_block = 0,
          .count_block = 2,
      }},
      .scenario_array = {{.uid = Uid {1}}},
  };
  if (c.ar_two_stages) {
    simulation.block_array.push_back({
        .uid = Uid {3},
        .duration = 1.0,
    });
    simulation.stage_array.push_back({
        .uid = Uid {2},
        .first_block = 2,
        .count_block = 1,
    });
  }

  Array<UserConstraint> user_constraints;
  if (!c.uc_expression.empty()) {
    user_constraints.push_back(UserConstraint {
        .uid = Uid {1},
        .name = "cap_nphi",
        .expression = c.uc_expression,
        .constraint_type = "raw",
    });
  }

  const System system = {
      .name = "FlowFcostBand",
      .bus_array = bus_array,
      .demand_array = demand_array,
      .generator_array = generator_array,
      .junction_array = junction_array,
      .waterway_array = waterway_array,
      .flow_array = flow_array,
      .turbine_array = turbine_array,
      .user_constraint_array = user_constraints,
  };

  PlanningOptions opts;
  opts.model_options.use_single_bus = true;
  opts.model_options.demand_fail_cost = 1000.0;
  opts.model_options.lp_reduction = c.lp_reduction;
  opts.method = MethodType::monolithic;  // stated: the inflows are folded

  const PlanningOptionsLP options(opts);
  SimulationLP sim_lp(simulation, options);
  SystemLP sys_lp(system, sim_lp);

  auto& li = sys_lp.linear_interface();
  const auto& scene = sim_lp.scenes()[first_scene_index()];
  const auto& scenario = scene.scenarios()[0];
  const auto& phase = sim_lp.phases()[first_phase_index()];
  const auto& stage = phase.stages()[c.ar_two_stages ? 1 : 0];
  const auto& flow_lp = sys_lp.elements<FlowLP>()[0];

  after_build(flow_lp, li, scenario, stage);

  auto result = li.resolve();
  REQUIRE(result.has_value());
  REQUIRE(result.value() == 0);

  const auto& fcols = flow_lp.flow_cols_at(scenario, stage);
  const auto col_low = li.get_col_low();
  const auto col_upp = li.get_col_upp();
  const auto col_sol = li.get_col_sol();

  Result out;
  out.obj = li.get_obj_value();
  out.n_flow_cols = fcols.size();
  for (const auto& [buid, col] : fcols) {
    out.low.push_back(col_low[col]);
    out.upp.push_back(col_upp[col]);
    out.sol.push_back(col_sol[col]);
  }
  return out;
}

Result solve(const Case& c)
{
  return solve(c,
               [](const FlowLP&,
                  LinearInterface&,
                  const ScenarioLP&,
                  const StageLP&) {});
}

}  // namespace

TEST_CASE("Flow discharge + fcost is a priced band [0, discharge]")  // NOLINT
{
  SUBCASE("cheap slack: takes only what the demand needs, pays fcost")
  {
    // fcost 10 < water value 75: the LP takes 50 m3/s (all the hydro the
    // demand absorbs), not the 100 m3/s cap.  Before #1161 the column was
    // forced to 100 (50 drained) and paid 10 · 100 per hour.
    const auto r = solve({.discharge = 100.0, .fcost = 10.0});
    REQUIRE(r.n_flow_cols == 2);
    for (std::size_t i = 0; i < r.n_flow_cols; ++i) {
      CHECK(r.low[i] == doctest::Approx(0.0));
      CHECK(r.upp[i] == doctest::Approx(100.0));
      CHECK(r.sol[i] == doctest::Approx(kDemand));
    }
    // 3 h x (5 $/MWh · 50 MW + 10 $/(m3/s)/h · 50 m3/s).
    CHECK(
        r.obj
        == doctest::Approx(kHours * ((kHydroCost * kDemand) + (10.0 * 50.0))));
    // The old forced value: 3 h x (5 · 50 + 10 · 100) = 3750.
    CHECK(r.obj < (kHours * ((kHydroCost * kDemand) + (10.0 * 100.0))) - 1.0);
  }

  SUBCASE("cap binds: discharge below the demand")
  {
    const auto r = solve({.discharge = 20.0, .fcost = 10.0});
    REQUIRE(r.n_flow_cols == 2);
    for (std::size_t i = 0; i < r.n_flow_cols; ++i) {
      CHECK(r.sol[i] == doctest::Approx(20.0));
    }
    CHECK(r.obj
          == doctest::Approx(
              kHours
              * ((kHydroCost * 20.0) + (10.0 * 20.0) + (kThermalCost * 30.0))));
  }

  SUBCASE("dear slack: above the water value it is not used at all")
  {
    // fcost 200 > water value 75: thermal serves the whole demand.
    const auto r = solve({.discharge = 100.0, .fcost = 200.0});
    REQUIRE(r.n_flow_cols == 2);
    for (std::size_t i = 0; i < r.n_flow_cols; ++i) {
      CHECK(r.low[i] == doctest::Approx(0.0));
      CHECK(r.sol[i] == doctest::Approx(0.0));
    }
    CHECK(r.obj == doctest::Approx(kHours * kThermalCost * kDemand));
  }

  SUBCASE("lp_reduction keeps the priced column (never folded)")
  {
    const auto r =
        solve({.discharge = 100.0, .fcost = 10.0, .lp_reduction = true});
    CHECK(r.n_flow_cols == 2);
    CHECK(
        r.obj
        == doctest::Approx(kHours * ((kHydroCost * kDemand) + (10.0 * 50.0))));
  }
}

TEST_CASE("Flow discharge without fcost stays the hard equality")  // NOLINT
{
  // Parity with the pre-#1161 LP: lowb = uppb = discharge, no cost; the
  // surplus 50 of the forced 100 m3/s drains at j_up.
  const auto r = solve({.discharge = 100.0});
  REQUIRE(r.n_flow_cols == 2);
  for (std::size_t i = 0; i < r.n_flow_cols; ++i) {
    CHECK(r.low[i] == doctest::Approx(100.0));
    CHECK(r.upp[i] == doctest::Approx(100.0));
    CHECK(r.sol[i] == doctest::Approx(100.0));
  }
  CHECK(r.obj == doctest::Approx(kHours * kHydroCost * kDemand));

  SUBCASE("lp_reduction still folds it into the balance RHS")
  {
    const auto folded = solve({.discharge = 100.0, .lp_reduction = true});
    CHECK(folded.n_flow_cols == 0);
    CHECK(folded.obj == doctest::Approx(r.obj));
  }
}

TEST_CASE("Flow fcost without discharge is [0, +inf)")  // NOLINT
{
  const auto r = solve({.fcost = 10.0});
  REQUIRE(r.n_flow_cols == 2);
  for (std::size_t i = 0; i < r.n_flow_cols; ++i) {
    CHECK(r.low[i] == doctest::Approx(0.0));
    CHECK(r.upp[i] >= 1.0e19);  // DblMax / solver infinity
    CHECK(r.sol[i] == doctest::Approx(kDemand));
  }
  CHECK(r.obj
        == doctest::Approx(kHours * ((kHydroCost * kDemand) + (10.0 * 50.0))));
}

TEST_CASE("Priced Flow band resolves in a user constraint")  // NOLINT
{
  // `flow("nphi").flow <= 30` caps the band below the 50 the LP wants:
  // hydro 30, thermal 20.  Under lp_reduction the priced flow keeps its
  // column, so the reference resolves to the same variable.
  const std::string uc = R"(flow("nphi").flow <= 30)";
  const double expected =
      kHours * ((kHydroCost * 30.0) + (10.0 * 30.0) + (kThermalCost * 20.0));
  for (const bool reduce : {false, true}) {
    CAPTURE(reduce);
    const auto r = solve({
        .discharge = 100.0,
        .fcost = 10.0,
        .lp_reduction = reduce,
        .uc_expression = uc,
    });
    REQUIRE(r.n_flow_cols == 2);
    for (std::size_t i = 0; i < r.n_flow_cols; ++i) {
      CHECK(r.sol[i] == doctest::Approx(30.0));
    }
    CHECK(r.obj == doctest::Approx(expected));
  }
}

TEST_CASE("Aperture update moves only the cap of a priced Flow")  // NOLINT
{
  const auto apply_aperture = [](const FlowLP& flow_lp,
                                 LinearInterface& li,
                                 const ScenarioLP& scenario,
                                 const StageLP& stage)
  {
    const auto value = [](StageUid, BlockUid) -> std::optional<double>
    { return 40.0; };
    CHECK(flow_lp.update_aperture(li, scenario, value, stage));
  };

  SUBCASE("priced: band [0, 40]")
  {
    const auto r = solve({.discharge = 100.0, .fcost = 10.0}, apply_aperture);
    REQUIRE(r.n_flow_cols == 2);
    for (std::size_t i = 0; i < r.n_flow_cols; ++i) {
      CHECK(r.low[i] == doctest::Approx(0.0));
      CHECK(r.upp[i] == doctest::Approx(40.0));
      CHECK(r.sol[i] == doctest::Approx(40.0));
    }
  }

  SUBCASE("plain: pinned at 40")
  {
    const auto r = solve({.discharge = 100.0}, apply_aperture);
    REQUIRE(r.n_flow_cols == 2);
    for (std::size_t i = 0; i < r.n_flow_cols; ++i) {
      CHECK(r.low[i] == doctest::Approx(40.0));
      CHECK(r.upp[i] == doctest::Approx(40.0));
      CHECK(r.sol[i] == doctest::Approx(40.0));
    }
    CHECK(r.obj
          == doctest::Approx(kHours
                             * ((kHydroCost * 40.0) + (kThermalCost * 10.0))));
  }
}

TEST_CASE(
    "AR inflow_model with fcost: the AR model yields to the band")  // NOLINT
{
  // Control: without fcost the second-stage column is FREE, pinned by
  // the AR row through the lag (the AR path is active).
  const auto ar = solve({
      .discharge = 100.0,
      .ar_two_stages = true,
  });
  REQUIRE(ar.n_flow_cols == 1);
  CHECK(ar.low[0] <= -1.0e19);
  CHECK(ar.upp[0] >= 1.0e19);
  CHECK(ar.sol[0] == doctest::Approx(100.0));

  // With fcost FlowLP ignores the AR model in that stage (logged once,
  // docs/formulation/sddp-ar-inflows.md §3): the priced band, no AR row.
  const auto priced = solve({
      .discharge = 100.0,
      .fcost = 10.0,
      .ar_two_stages = true,
  });
  REQUIRE(priced.n_flow_cols == 1);
  CHECK(priced.low[0] == doctest::Approx(0.0));
  CHECK(priced.upp[0] == doctest::Approx(100.0));
  CHECK(priced.sol[0] == doctest::Approx(kDemand));
}

}  // namespace test_flow_fcost_band
