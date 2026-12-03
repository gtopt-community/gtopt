// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Tests for the optional sink `Demand.sink_price` (source/demand_lp.cpp):
// the load column is served load in [lmin, lmax] with cost
// `−sink_price`, no failure substitution, no baseline constant and no
// `fail_sol` (unused lmax is not unserved energy).

#include <algorithm>
#include <string>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/demand.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/json/json_demand.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

namespace
{

[[nodiscard]] Simulation sink_sim()
{
  Simulation sim;
  sim.block_array = {
      {
          .uid = Uid {1},
          .duration = 1.0,
      },
  };
  sim.stage_array = {
      {
          .uid = Uid {1},
          .first_block = 0,
          .count_block = 1,
      },
  };
  sim.scenario_array = {
      {
          .uid = Uid {0},
      },
  };
  return sim;
}

/// One bus: a 50 MW generator at 10 $/MWh, a 20 MW load and @p second
/// (the demand under test, uid 2) with lmax 100 MW.
[[nodiscard]] System sink_system(Demand second)
{
  second.uid = Uid {2};
  second.name = "export";
  second.bus = Uid {1};
  second.lmax = 100.0;
  return System {
      .name = "SinkFixture",
      .bus_array = {{.uid = Uid {1}, .name = "b1"}},
      .demand_array =
          {
              {
                  .uid = Uid {1},
                  .name = "load",
                  .bus = Uid {1},
                  .lmax = 20.0,
              },
              std::move(second),
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g1",
                  .bus = Uid {1},
                  .gcost = 10.0,
                  .capacity = 50.0,
              },
          },
  };
}

struct SinkOut
{
  double obj {};
  double fail_export {};
  double fail_load {};
  Index ncols {};
};

[[nodiscard]] SinkOut sink_solve(const System& system)
{
  PlanningOptions popts;
  popts.model_options.scale_objective = 1.0;
  popts.model_options.demand_fail_cost = 1000.0;
  const PlanningOptionsLP options(popts);
  const auto sim = sink_sim();
  SimulationLP simulation_lp(sim, options);
  SystemLP system_lp(system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  SinkOut out;
  out.ncols = lp.get_numcols();
  const auto result = lp.resolve();
  REQUIRE(result.has_value());
  REQUIRE(result.value() == 0);
  out.obj = lp.get_obj_value();
  const auto col_sol = lp.get_col_sol();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& stage = simulation_lp.stages().front();
  const auto& block = stage.blocks().front();
  const auto& dems = system_lp.elements<DemandLP>();
  out.fail_load = dems[0].fail_sol_at(scenario, stage, block, col_sol);
  out.fail_export = dems[1].fail_sol_at(scenario, stage, block, col_sol);
  return out;
}

}  // namespace

TEST_CASE("Demand sink_price - optional consumption without failure")  // NOLINT
{
  SUBCASE("price above the energy cost: the sink takes the surplus")
  {
    // load 20 + sink 30 = 50 (generator cap): 10·50 − 30·30 = −400.
    const auto r = sink_solve(sink_system({.sink_price = 30.0}));
    CHECK(r.obj == doctest::Approx(-400.0));
    CHECK(r.fail_export == doctest::Approx(0.0));  // 70 MW unused: no fail
    CHECK(r.fail_load == doctest::Approx(0.0));
  }

  SUBCASE("price below the energy cost: the sink stays idle")
  {
    const auto r = sink_solve(sink_system({.sink_price = 5.0}));
    CHECK(r.obj == doctest::Approx(200.0));  // only the load: 10·20
    CHECK(r.fail_export == doctest::Approx(0.0));  // 100 MW unused: no fail
  }

  SUBCASE("negative price: a cost, served only down to lmin")
  {
    Demand d {.sink_price = -5.0};
    d.lmin = 10.0;
    const auto r = sink_solve(sink_system(std::move(d)));
    // 10·30 + 5·10 = 350
    CHECK(r.obj == doctest::Approx(350.0));
    CHECK(r.fail_export == doctest::Approx(0.0));
  }

  SUBCASE("same LP as an fcost demand, minus the failure baseline")
  {
    const auto sink = sink_solve(sink_system({.sink_price = 30.0}));
    const auto fc = sink_solve(sink_system({.fcost = 30.0}));
    CHECK(sink.ncols == fc.ncols);
    // the fcost demand carries the +30·100 baseline and reports its
    // unserved 70 MW as failure; the sink does neither
    CHECK(fc.obj == doctest::Approx(sink.obj + (30.0 * 100.0)));
    CHECK(fc.fail_export == doctest::Approx(70.0));
    CHECK(sink.fail_export == doctest::Approx(0.0));
  }

  SUBCASE("demand_fail_cost and fcost do not apply to a sink")
  {
    const auto r =
        sink_solve(sink_system({.fcost = 1000.0, .sink_price = 0.0}));
    CHECK(r.obj == doctest::Approx(200.0));  // idle: worth nothing
    CHECK(r.fail_export == doctest::Approx(0.0));
  }
}

TEST_CASE("Demand sink_price - JSON and validation")  // NOLINT
{
  SUBCASE("JSON round trip")
  {
    const std::string json =
        R"({"uid":7,"name":"exp","bus":1,"lmax":5,"sink_price":-2.5})";
    const auto d = daw::json::from_json<Demand>(json);
    REQUIRE(d.sink_price.has_value());
    CHECK(std::get<Real>(d.sink_price.value_or(0.0)) == doctest::Approx(-2.5));
    const auto back = daw::json::to_json(d);
    CHECK(back.contains(R"("sink_price":-2.5)"));
    const auto plain = daw::json::from_json<Demand>(
        R"({"uid":8,"name":"ld","bus":1,"lmax":5})");
    CHECK_FALSE(plain.sink_price.has_value());
  }

  SUBCASE("fcost next to sink_price is reported as ignored")
  {
    Planning p;
    p.system = sink_system({.fcost = 100.0, .sink_price = 1.0});
    p.simulation = sink_sim();
    const auto r = validate_planning(p);
    CHECK(std::ranges::any_of(
        r.warnings,
        [](const std::string& w)
        { return w.contains("'export': sink_price set"); }));
  }
}
