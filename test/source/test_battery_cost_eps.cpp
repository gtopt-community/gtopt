// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Battery throughput cost ε_b (`model_options.battery_cost_eps`,
// `Battery.cost_eps`): ε_b·Δ on BOTH the charge (finp) and
// the discharge (fout) column, the battery analogue of the line
// `loss_thermal_cost`.
//
// Threshold: cycling x MWh in and η_rt·x out within one block withdraws
// (1 − η_rt)·x from the bus (earning −π·(1 − η_rt)·x at bus price π) and
// costs ε_b·(1 + η_rt)·x, so it pays only while
//   π < −ε_b·(1 + η_rt)/(1 − η_rt)  = −0.1·1.81/0.19 = −0.9526 $/MWh
// at η_in = η_out = 0.9 (η_rt = 0.81).  The case is Prat, Lusby & Pinson
// (2025, arXiv:2508.12999) Corollary 2: one 4 h block, P = 10 MW,
// S̄ = 20 MWh, s_0 = 0, so charge alone saturates the store at
// S̄/(η_in·Δ) = 5.56 MW and any further absorption needs a cycle.

#include <cstddef>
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
namespace bat_cost_eps_test
{
namespace
{

constexpr double k_eta = 0.9;
constexpr double k_p = 10.0;
constexpr double k_e = 20.0;
constexpr double k_dt = 4.0;
constexpr double k_dem = 50.0;

struct Opts
{
  double price {-10.0};
  std::optional<double> global_eps {};  ///< model_options.battery_cost_eps
  std::optional<double> own_eps {};  ///< Battery.cost_eps
};

struct Run
{
  double obj {0.0};
  double charge {0.0};
  double discharge {0.0};
  double charge_coeff {0.0};
  double discharge_coeff {0.0};
  std::size_t numcols {0};
  std::size_t numrows {0};
  std::vector<double> obj_coeffs {};
  ColIndex finp_col {};
  ColIndex fout_col {};
};

Run solve(const Opts& o)
{
  Simulation sim;
  sim.block_array = {
      {
          .uid = Uid {1},
          .duration = k_dt,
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

  Battery bat {
      .uid = Uid {1},
      .name = "bess",
      .bus = Uid {1},
      .input_efficiency = k_eta,
      .output_efficiency = k_eta,
      .annual_standing_loss = 0.0,
      .emin = 0.0,
      .emax = k_e,
      .eini = 0.0,
      .pmax_charge = k_p,
      .pmax_discharge = k_p,
      .capacity = k_e,
      .use_state_variable = true,
      .daily_cycle = false,
  };
  bat.cost_eps = o.own_eps;

  System system = {
      .name = "BatCostEps",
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
                  .lmax = k_dem,
              },
          },
      // Must-take generator at price `o.price`: with a negative price
      // every extra MWh earns |price|, the battery is the only sink.
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g1",
                  .bus = Uid {1},
                  .gcost = o.price,
                  .capacity = 1000.0,
              },
          },
      .battery_array = {bat},
  };
  system.expand_batteries();

  PlanningOptions opts;
  opts.model_options.demand_fail_cost = 1.0e4;
  opts.model_options.use_single_bus = true;
  opts.model_options.scale_objective = 1.0;
  opts.model_options.battery_cost_eps = o.global_eps;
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
  const auto buid = stg0.blocks().front().uid();
  Run out;
  out.finp_col = bat_lp.finp_cols_at(sc0, stg0).at(buid);
  out.fout_col = bat_lp.fout_cols_at(sc0, stg0).at(buid);
  const auto& sol = li.get_col_sol();
  out.obj = li.get_obj_value();
  out.charge = sol[out.finp_col];
  out.discharge = sol[out.fout_col];
  out.numcols = li.get_numcols();
  out.numrows = li.get_numrows();
  const auto coeffs = li.get_obj_coeff();
  out.obj_coeffs.assign(coeffs.begin(), coeffs.end());
  out.charge_coeff = out.obj_coeffs[static_cast<std::size_t>(out.finp_col)];
  out.discharge_coeff = out.obj_coeffs[static_cast<std::size_t>(out.fout_col)];
  return out;
}

}  // namespace

TEST_CASE(
    "Battery cost_eps - default off, explicit eps on both flows")  // NOLINT
{
  const auto def = solve({});
  const auto explicit_01 = solve({
      .global_eps = 0.1,
  });
  const auto doubled = solve({
      .global_eps = 0.2,
  });
  const auto off = solve({
      .global_eps = 0.0,
  });

  SUBCASE("default is 0 (off) on charge and discharge")
  {
    CHECK(PlanningOptionsLP {}.battery_cost_eps() == doctest::Approx(0.0));
    CHECK(def.charge_coeff == 0.0);
    CHECK(def.discharge_coeff == 0.0);
    CHECK(def.obj_coeffs == off.obj_coeffs);
  }

  SUBCASE("eps = 0.1 is applied to both flows, linear in eps")
  {
    CHECK(explicit_01.charge_coeff > 0.0);
    CHECK(explicit_01.discharge_coeff > 0.0);
    // Linear in ε: the raw coefficient carries only fixed scale factors.
    CHECK(doubled.charge_coeff
          == doctest::Approx(2.0 * explicit_01.charge_coeff).epsilon(1e-12));
    CHECK(doubled.discharge_coeff
          == doctest::Approx(2.0 * explicit_01.discharge_coeff).epsilon(1e-12));
  }

  SUBCASE("eps = 0 gives the eps-free LP")
  {
    CHECK(off.charge_coeff == 0.0);
    CHECK(off.discharge_coeff == 0.0);
    CHECK(off.numcols == explicit_01.numcols);
    CHECK(off.numrows == explicit_01.numrows);
    // Every other objective coefficient is unchanged: ε only touches the
    // two battery flow columns.
    REQUIRE(off.obj_coeffs.size() == explicit_01.obj_coeffs.size());
    std::size_t differing = 0;
    for (std::size_t i = 0; i < off.obj_coeffs.size(); ++i) {
      if (off.obj_coeffs[i] != explicit_01.obj_coeffs[i]) {
        ++differing;
      }
    }
    CHECK(differing == 2);
  }

  SUBCASE("per-battery cost_eps beats the global option")
  {
    const auto own = solve({
        .global_eps = 0.0,
        .own_eps = 0.2,
    });
    CHECK(own.charge_coeff
          == doctest::Approx(doubled.charge_coeff).epsilon(1e-12));
    const auto own_off = solve({
        .global_eps = 0.3,
        .own_eps = 0.0,
    });
    CHECK(own_off.charge_coeff == 0.0);
    CHECK(own_off.discharge_coeff == 0.0);
  }
}

TEST_CASE("Battery cost_eps - simultaneity threshold")  // NOLINT
{
  // −ε·(1 + η_rt)/(1 − η_rt) at an explicit ε = 0.1, η_rt = 0.81.
  constexpr double threshold = -0.1 * 1.81 / 0.19;
  CHECK(threshold == doctest::Approx(-0.952631).epsilon(1e-5));
  const double sat = k_e / (k_eta * k_dt);  // charge-only saturation [MW]

  SUBCASE("pi = -10: the cycle still pays (-1.9 + 0.181 < 0)")
  {
    const auto r = solve({
        .price = -10.0,
        .global_eps = 0.1,
    });
    CHECK(r.discharge > 1.0);
    CHECK(r.charge > sat + 1.0);
    // The store ends full: η_in·c·Δ − d·Δ/η_out = S̄.
    CHECK((k_eta * r.charge * k_dt) - (r.discharge * k_dt / k_eta)
          == doctest::Approx(k_e).epsilon(1e-6));
  }

  SUBCASE("pi = -1.0 (below the threshold): cycles")
  {
    const auto r = solve({
        .price = -1.0,
        .global_eps = 0.1,
    });
    CHECK(r.discharge > 1.0);
  }

  SUBCASE("pi = -0.9 (above the threshold): charge only")
  {
    const auto r = solve({
        .price = -0.9,
        .global_eps = 0.1,
    });
    CHECK(r.discharge == doctest::Approx(0.0).epsilon(1e-9));
    CHECK(r.charge == doctest::Approx(sat).epsilon(1e-6));
  }

  SUBCASE("pi = -0.5: charge only; with eps = 0 it cycles")
  {
    const auto r = solve({
        .price = -0.5,
        .global_eps = 0.1,
    });
    CHECK(r.discharge == doctest::Approx(0.0).epsilon(1e-9));
    CHECK(r.charge == doctest::Approx(sat).epsilon(1e-6));
    const auto r0 = solve({
        .price = -0.5,
        .global_eps = 0.0,
    });
    CHECK(r0.discharge > 1.0);
  }
}

}  // namespace bat_cost_eps_test
