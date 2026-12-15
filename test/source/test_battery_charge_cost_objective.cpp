// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Battery.charge_cost and the reported objective.  The charge cost rides
// on the synthetic charge demand as a sink price (`sink_price =
// -charge_cost`).  It used to be a negative `Demand.fcost`, whose failure
// substitution added the baseline `fcost x lmax x duration` to the
// objective constant: the reported objective was off by
// `-charge_cost x pmax_charge x hours` (the marginal LP was right).
//
// Hand-computed case: one bus, demand 100 MW, two 1 h blocks.  A free
// generator gives 200 MW in block 1 and nothing in block 2; a thermal
// unit costs 40 USD/MWh.  The battery (50 MWh, 100 MW, eta 0.9 / 0.9,
// no standing loss) charges 50 / 0.9 = 55.556 MWh in block 1 and
// delivers 45 MWh in block 2, so thermal serves 55 MWh:
//   objective = 40 x 55 + charge_cost x 50 / 0.9.

#include <optional>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/battery.hpp>
#include <gtopt/battery_lp.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

// Named outer namespace: the test suite is a unity build.
namespace bat_charge_cost_obj_test
{
namespace
{

constexpr double k_eta = 0.9;
constexpr double k_emax = 50.0;
constexpr double k_pmax = 100.0;
constexpr double k_thermal_cost = 40.0;

struct Run
{
  double obj {0.0};
  double obj_constant {0.0};  ///< accumulated objective constant [USD]
  double charge {0.0};
  double discharge {0.0};
};

[[nodiscard]] Run solve(std::optional<double> charge_cost)
{
  Simulation sim;
  sim.block_array = {
      {
          .uid = Uid {1},
          .duration = 1.0,
      },
      {
          .uid = Uid {2},
          .duration = 1.0,
      },
  };
  sim.stage_array = {
      {
          .uid = Uid {1},
          .first_block = 0,
          .count_block = 2,
      },
  };
  sim.scenario_array = {
      {
          .uid = Uid {0},
      },
  };

  Battery bat {
      .uid = Uid {1},
      .name = "bess",
      .bus = Uid {1},
      .input_efficiency = k_eta,
      .output_efficiency = k_eta,
      .annual_standing_loss = 0.0,
      .emin = 0.0,
      .emax = k_emax,
      .eini = 0.0,
      .pmax_charge = k_pmax,
      .pmax_discharge = k_pmax,
      .capacity = k_emax,
      .use_state_variable = true,
      .daily_cycle = false,
  };
  bat.charge_cost = charge_cost;

  System system = {
      .name = "BatChargeCostObjective",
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
                  .lmax = 100.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "free",
                  .bus = Uid {1},
                  .pmax = std::vector<std::vector<double>> {{200.0, 0.0}},
                  .gcost = 0.0,
                  .capacity = 200.0,
              },
              {
                  .uid = Uid {2},
                  .name = "thermal",
                  .bus = Uid {1},
                  .gcost = k_thermal_cost,
                  .capacity = 200.0,
              },
          },
      .battery_array = {bat},
  };
  system.expand_batteries();

  PlanningOptions opts;
  opts.model_options.demand_fail_cost = 1.0e4;
  opts.model_options.use_single_bus = true;
  opts.model_options.scale_objective = 1.0;
  const PlanningOptionsLP options {opts};
  SimulationLP sim_lp(sim, options);
  SystemLP sys_lp(system, sim_lp);

  auto& li = sys_lp.linear_interface();
  const auto result = li.resolve();
  REQUIRE(result.has_value());
  REQUIRE(result.value() == 0);

  const auto& bat_lp = sys_lp.elements<BatteryLP>().front();
  const auto& sc0 = sys_lp.scene().scenarios().front();
  const auto& stg0 = sys_lp.phase().stages().front();
  const auto& blocks = stg0.blocks();
  const auto& sol = li.get_col_sol();

  Run out;
  out.obj = li.get_obj_value();
  out.obj_constant = li.get_obj_constant();
  for (const auto& block : blocks) {
    out.charge += sol[bat_lp.finp_cols_at(sc0, stg0).at(block.uid())];
    out.discharge += sol[bat_lp.fout_cols_at(sc0, stg0).at(block.uid())];
  }
  return out;
}

}  // namespace

TEST_CASE("Battery charge_cost - reported objective has no constant")  // NOLINT
{
  constexpr double charged = k_emax / k_eta;  // 55.556 MWh
  constexpr double delivered = k_emax * k_eta;  // 45 MWh
  constexpr double thermal = 100.0 - delivered;  // block 2: 55 MWh
  constexpr double base_obj = k_thermal_cost * thermal;  // 2,200 USD

  const auto none = solve(std::nullopt);
  const auto cc2 = solve(2.0);

  SUBCASE("without charge_cost: thermal cost only")
  {
    // Charge / discharge totals are not unique here (a same-block cycle
    // on free surplus costs nothing); the objective is.
    CHECK(none.obj == doctest::Approx(base_obj));
  }

  SUBCASE("with charge_cost: objective = hand value, no offset")
  {
    // Same dispatch (charging still pays: 2 / 0.81 < 40 USD/MWh).
    CHECK(cc2.charge == doctest::Approx(charged));
    CHECK(cc2.discharge == doctest::Approx(delivered));
    // 2,200 + 2 x 55.556 = 2,311.11 USD; the old negative-fcost route
    // reported 2,311.11 - 2 x 100 MW x 2 h = 1,911.11 USD.
    CHECK(cc2.obj == doctest::Approx(base_obj + (2.0 * charged)));
    // The charge cost adds no objective constant: the only constant
    // left is the d1 failure-substitution baseline, the same as without
    // charge_cost (the old route added -2 x 100 x 2 = -400 USD).
    CHECK(cc2.obj_constant == doctest::Approx(none.obj_constant));
  }
}

}  // namespace bat_charge_cost_obj_test
