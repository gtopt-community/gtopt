// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Simultaneous battery charge + discharge under negative prices:
// the post-solve check (model_options.battery_simultaneity_check),
// the single-period convex-hull facets (model_options.
// battery_energy_envelope, Elgersma et al. 2024) and the MIP route
// (Battery.commitment).
//
// Literature case — Prat, Lusby & Pinson (2025), "Sufficient a priori
// conditions for the linear relaxation of the energy storage scheduling
// problem", arXiv:2508.12999, Corollary 2: with η < 1 and a negative
// price, the LP relaxation is inexact when the store is shorter than
// the period in both directions (Δt^C = (S̄−S̲)/(η_c·P_c) < Δt and
// Δt^D = η_d·(S̄−S̲)/P_d < Δt).  Here: one 4 h block at −10 $/MWh,
// P_c = P_d = 10 MW, S̄ = 20 MWh, S̲ = 0, s_0 = 0, η_c = η_d = 0.9
// (Δt^C = 2.22 h, Δt^D = 1.8 h < 4 h).  With a = η_c·Δ, b = Δ/η_d:
//
//   exclusive (MIP) optimum : p_c = S̄/a = 5.556 MW, p_d = 0
//   LP + power envelope     : p_c = (S̄ + b·P)/(a + b) = 8.011 MW,
//                             p_d = (a·P − S̄)/(a + b) = 1.989 MW
//   LP, no envelope         : p_c = P = 10 MW, p_d = (a·P − S̄)/b = 3.6 MW
//   LP + energy envelope    : the facet s_0 − Δ·p_d/η_d ≥ S̲ forces
//                             p_d = 0 → the exclusive (MIP) optimum
//
// Burned energy of the LP optimum: min(p_c, p_d)·(1/η_d − η_c)·Δ.

#include <cmath>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/battery.hpp>
#include <gtopt/battery_lp.hpp>
#include <gtopt/battery_simultaneity.hpp>
#include <gtopt/demand.hpp>
#include <gtopt/generator.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system.hpp>
#include <gtopt/system_lp.hpp>

#include "solver_test_helpers.hpp"

using namespace gtopt;

// Named outer namespace: the test suite is a unity build and the
// helpers' names clash with other battery test files.
namespace bat_simultaneity_test
{
namespace
{

using Vec = std::vector<double>;

constexpr double k_eta = 0.9;
constexpr double k_p = 10.0;
constexpr double k_e = 20.0;
constexpr double k_dem = 50.0;
constexpr double k_price = -10.0;

Simulation make_sim(const Vec& durations)
{
  Simulation sim;
  for (std::size_t i = 0; i < durations.size(); ++i) {
    sim.block_array.push_back(Block {
        .uid = Uid {static_cast<int>(i) + 1},
        .duration = durations[i],
    });
  }
  sim.stage_array = {
      {
          .uid = Uid {1},
          .first_block = 0,
          .count_block = durations.size(),
      },
  };
  sim.scenario_array = {
      {
          .uid = Uid {0},
      },
  };
  return sim;
}

struct Opts
{
  std::optional<bool> power_envelope {};
  std::optional<bool> energy_envelope {};
  std::optional<bool> check {};
  bool commitment {false};
  double price {k_price};
  Vec prices {};  ///< per-block price; empty → `price` in every block
};

struct Run
{
  double obj {0.0};
  std::size_t numrows {0};
  Vec c {};
  Vec d {};
  SimultaneityReport rep {};

  [[nodiscard]] double net_mwh(const Vec& durations) const
  {
    double s = 0.0;
    for (std::size_t i = 0; i < c.size(); ++i) {
      s += (c[i] - d[i]) * durations[i];
    }
    return s;
  }
};

Battery prat_battery(bool commitment)
{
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
  if (commitment) {
    bat.commitment = true;
  }
  return bat;
}

Run solve(const Vec& durations, const Opts& o = {})
{
  const Vec prices =
      o.prices.empty() ? Vec(durations.size(), o.price) : o.prices;
  System system = {
      .name = "BatSimultaneity",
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
      // Subsidised must-take generator: every extra MWh earns |price|,
      // so the bus price is `price` (negative) and the battery is the
      // only sink for surplus energy.
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "g_neg",
                  .bus = Uid {1},
                  .gcost = std::vector<Vec> {prices},
                  .capacity = 1000.0,
              },
          },
      .battery_array = {prat_battery(o.commitment)},
  };
  system.expand_batteries();

  PlanningOptions opts;
  opts.model_options.demand_fail_cost = 1.0e4;
  opts.model_options.use_single_bus = true;
  opts.model_options.battery_power_envelope = o.power_envelope;
  opts.model_options.battery_energy_envelope = o.energy_envelope;
  opts.model_options.battery_simultaneity_check = o.check;
  if (o.commitment) {
    opts.lp_matrix_options.solver_name = solver_test::first_mip_solver();
  }
  const PlanningOptionsLP options {opts};
  const Simulation sim = make_sim(durations);
  SimulationLP sim_lp(sim, options);
  SystemLP sys_lp(system, sim_lp);

  auto& li = sys_lp.linear_interface();
  const auto result = li.resolve();
  REQUIRE(result.has_value());
  REQUIRE(result.value() == 0);

  Run out;
  out.obj = li.get_obj_value();
  out.numrows = li.get_numrows();
  const auto& bat_lp = sys_lp.elements<BatteryLP>().front();
  const auto& sc0 = sys_lp.scene().scenarios().front();
  const auto& stg0 = sys_lp.phase().stages().front();
  const auto& sol = li.get_col_sol();
  const auto& finp = bat_lp.finp_cols_at(sc0, stg0);
  const auto& fout = bat_lp.fout_cols_at(sc0, stg0);
  for (const auto& block : stg0.blocks()) {
    out.c.push_back(sol[finp.at(block.uid())]);
    out.d.push_back(sol[fout.at(block.uid())]);
  }
  out.rep = bat_lp.simultaneity_report([&](ColIndex col) { return sol[col]; },
                                       options.battery_simultaneity_tol());
  return out;
}

}  // namespace

TEST_CASE("simultaneous_overlap and loss coefficient")  // NOLINT
{
  CHECK(simultaneous_overlap(5.0, 2.0, 1e-4) == doctest::Approx(2.0));
  CHECK(simultaneous_overlap(5.0, 0.0, 1e-4) == doctest::Approx(0.0));
  CHECK(simultaneous_overlap(5.0, 5e-5, 1e-4) == doctest::Approx(0.0));
  CHECK(simultaneous_overlap(0.0, 0.0, 0.0) == doctest::Approx(0.0));
  CHECK(simultaneous_loss_coef(0.9, 0.9) == doctest::Approx((1.0 / 0.9) - 0.9));
  CHECK(simultaneous_loss_coef(1.0, 1.0) == doctest::Approx(0.0));
  CHECK(simultaneous_loss_coef(1.0, 0.0) == doctest::Approx(0.0));
  // A gain (η > 1, nonsense input) never reports negative loss.
  CHECK(simultaneous_loss_coef(1.2, 1.0) == doctest::Approx(0.0));

  SUBCASE("report keeps the worst blocks, sums everything")
  {
    SimultaneityReport rep;
    for (int i = 1; i <= 5; ++i) {
      rep.add(
          SimultaneousBlock {
              .charge = 10.0,
              .discharge = static_cast<double>(i),
              .overlap = static_cast<double>(i),
              .loss = static_cast<double>(i) * 0.5,
          },
          2.0);
    }
    CHECK(rep.blocks == 5);
    CHECK(rep.overlap_mwh == doctest::Approx(2.0 * 15.0));
    CHECK(rep.loss_mwh == doctest::Approx(7.5));
    REQUIRE(rep.worst.size() == SimultaneityReport::max_worst);
    CHECK(rep.worst[0].loss == doctest::Approx(2.5));
    CHECK(rep.worst[1].loss == doctest::Approx(2.0));
    CHECK(rep.worst[2].loss == doctest::Approx(1.5));
    CHECK_FALSE(rep.empty());
    CHECK(SimultaneityReport {}.empty());
  }
}

TEST_CASE("Battery simultaneity - Prat 2025 Corollary 2 case")  // NOLINT
{
  const Vec hours {4.0};
  constexpr double dt = 4.0;
  constexpr double a = k_eta * dt;
  constexpr double b = dt / k_eta;
  constexpr double coef = (1.0 / k_eta) - k_eta;

  SUBCASE("default LP (power envelope) charges and discharges at once")
  {
    const auto r = solve(hours);
    const double pc = (k_e + (b * k_p)) / (a + b);
    const double pd = ((a * k_p) - k_e) / (a + b);
    CHECK(r.c[0] == doctest::Approx(pc).epsilon(1e-6));
    CHECK(r.d[0] == doctest::Approx(pd).epsilon(1e-6));
    CHECK(r.obj
          == doctest::Approx(k_price * (k_dem + pc - pd) * dt).epsilon(1e-6));
    // The check flags the block and quantifies the burned energy.
    REQUIRE(r.rep.blocks == 1);
    CHECK(r.rep.loss_mwh == doctest::Approx(pd * coef * dt).epsilon(1e-6));
    CHECK(r.rep.overlap_mwh == doctest::Approx(pd * dt).epsilon(1e-6));
    REQUIRE(r.rep.worst.size() == 1);
    CHECK(r.rep.worst[0].block == 1);
    CHECK(r.rep.worst[0].charge == doctest::Approx(pc).epsilon(1e-6));
    MESSAGE("default LP: p_c " << r.c[0] << " MW, p_d " << r.d[0]
                               << " MW, burned " << r.rep.loss_mwh << " MWh");
  }

  SUBCASE("no power envelope: full-power charge, 3.6 MW discharge")
  {
    const auto r = solve(hours,
                         {
                             .power_envelope = false,
                         });
    const double pd = ((a * k_p) - k_e) / b;
    CHECK(r.c[0] == doctest::Approx(k_p).epsilon(1e-6));
    CHECK(r.d[0] == doctest::Approx(pd).epsilon(1e-6));
    CHECK(r.rep.loss_mwh == doctest::Approx(pd * coef * dt).epsilon(1e-6));
  }

  SUBCASE("energy envelope: exact, equals the exclusive optimum")
  {
    const auto r = solve(hours,
                         {
                             .energy_envelope = true,
                         });
    CHECK(r.c[0] == doctest::Approx(k_e / a).epsilon(1e-6));
    CHECK(r.d[0] == doctest::Approx(0.0));
    CHECK(r.obj
          == doctest::Approx(k_price * (k_dem + (k_e / a)) * dt).epsilon(1e-6));
    CHECK(r.rep.empty());
  }

  SUBCASE("MIP commitment: exclusive, same optimum as the energy envelope")
  {
    if (solver_test::first_mip_solver().empty()) {
      MESSAGE("no MIP solver plugin: skipped");
      return;
    }
    const auto r = solve(hours,
                         {
                             .commitment = true,
                         });
    CHECK(r.c[0] == doctest::Approx(k_e / a).epsilon(1e-6));
    CHECK(r.d[0] == doctest::Approx(0.0).epsilon(1e-6));
    CHECK(r.obj
          == doctest::Approx(k_price * (k_dem + (k_e / a)) * dt).epsilon(1e-6));
    CHECK(r.rep.empty());
  }

  SUBCASE("check off: nothing recorded")
  {
    const auto r = solve(hours,
                         {
                             .check = false,
                         });
    CHECK(r.d[0] > 1.0);
    CHECK(r.rep.empty());
  }

  SUBCASE("positive price: battery idle, no flag")
  {
    const auto r = solve(hours,
                         {
                             .price = 10.0,
                         });
    CHECK(r.c[0] == doctest::Approx(0.0));
    CHECK(r.d[0] == doctest::Approx(0.0));
    CHECK(r.rep.empty());
  }
}

// Prat et al. (2025) Theorem 1: a run of n̄ negative-price periods with
// S̲ + Δ·η_c·P_c·n̄ > S̄ (here 0 + 9·6 = 54 > 20) and no exact way to end
// the run full ⇒ every LP optimum charges and discharges at once in some
// period.  Six 1 h blocks at −10 $/MWh: the LP optimum value is closed
// form (aggregate of the per-block envelopes against the store size):
//   Σ(p_c − p_d) = (2·S̄ + (b − a)·n̄·P)/(a + b),  a = η_c, b = 1/η_d.
// The energy envelope can only raise the objective toward the MIP one;
// the MIP has no simultaneous block.
TEST_CASE("Battery simultaneity - Prat 2025 Theorem 1 negative run")  // NOLINT
{
  const Vec hours(6, 1.0);
  constexpr double a = k_eta;
  constexpr double b = 1.0 / k_eta;
  constexpr double n = 6.0;

  const auto lp = solve(hours);
  const double net_lp = ((2.0 * k_e) + ((b - a) * n * k_p)) / (a + b);
  CHECK(lp.net_mwh(hours) == doctest::Approx(net_lp).epsilon(1e-6));
  CHECK(lp.obj
        == doctest::Approx(k_price * ((k_dem * n) + net_lp)).epsilon(1e-6));
  CHECK(lp.rep.blocks >= 1);
  CHECK(lp.rep.loss_mwh > 1e-3);

  const auto env = solve(hours,
                         {
                             .energy_envelope = true,
                         });
  CHECK(env.obj >= lp.obj - 1e-6);

  MESSAGE("negative run: LP net "
          << lp.net_mwh(hours) << " MWh, burned " << lp.rep.loss_mwh
          << " MWh in " << lp.rep.blocks << " block(s); energy "
          << "envelope net " << env.net_mwh(hours) << " MWh, burned "
          << env.rep.loss_mwh << " MWh in " << env.rep.blocks << " block(s)");

  if (solver_test::first_mip_solver().empty()) {
    MESSAGE("no MIP solver plugin: MIP leg skipped");
    return;
  }
  const auto mip = solve(hours,
                         {
                             .commitment = true,
                         });
  CHECK(mip.rep.empty());
  CHECK(mip.obj >= env.obj - 1e-6);
  MESSAGE("negative run: MIP net " << mip.net_mwh(hours) << " MWh");
}

TEST_CASE("Battery energy envelope - rows and validity")  // NOLINT
{
  const Vec hours(4, 1.0);
  const auto off = solve(hours);
  const auto on = solve(hours,
                        {
                            .energy_envelope = true,
                        });
  // Two rows (envelope_up, envelope_dn) per block.
  CHECK(on.numrows == off.numrows + 8);

  SUBCASE("positive-price arbitrage: exclusive optimum unchanged")
  {
    // Cheap / expensive alternation: the battery charges at 10 and
    // discharges at 100 $/MWh (exclusive), the facets must not bind.
    const Vec prices {10.0, 100.0, 10.0, 100.0};
    const auto p_off = solve(hours,
                             {
                                 .prices = prices,
                             });
    const auto p_on = solve(hours,
                            {
                                .energy_envelope = true,
                                .prices = prices,
                            });
    CHECK(p_on.obj == doctest::Approx(p_off.obj).epsilon(1e-9));
    CHECK(p_off.rep.empty());
    CHECK(p_on.rep.empty());
    CHECK(p_off.c[0] > 1.0);
    CHECK(p_off.d[1] > 1.0);
  }
}

// ── Expandable store, first block of a stage ──────────────────────────
//
// In-stage rows (k > 0) of an expandable store use the capacity column:
// a·e_{k−1} + η·Δ·p_c ≤ capacity_t is valid there because the balance
// row of block k−1 already enforces e_{k−1} ≤ capacity_t.  The FIRST
// block's e_{k−1} is the previous stage's efin, bounded only by
// capacity_{t−1}: with a capacity that DECREASES between stages
// (schedule C_t below C_{t−1}, or annual_derating) a·e_{k−1} ≤
// capacity_t does NOT hold for a discharge-only schedule, so the block-0
// row must keep the column bound U = max(emax_k, a·ub(e_{k−1})).  This
// case pins that: stage 1 (10 $/MWh) fills the store to 20 MWh, stage 2
// (100 $/MWh, capacity 20 -> 10) empties it in its first block.  The
// capacity-column form would cap the carried energy at 10 MWh.
TEST_CASE(  // NOLINT
    "Battery energy envelope - expandable store, decreasing capacity")
{
  const auto solve_two_stage = [](bool envelope)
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
            .count_block = 1,
        },
        {
            .uid = Uid {2},
            .first_block = 1,
            .count_block = 1,
        },
    };
    sim.scenario_array = {
        {
            .uid = Uid {0},
        },
    };
    System system = {
        .name = "BatEnvelopeExpandable",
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
        .generator_array =
            {
                {
                    .uid = Uid {1},
                    .name = "g1",
                    .bus = Uid {1},
                    .gcost = std::vector<Vec> {{10.0}, {100.0}},
                    .capacity = 1000.0,
                },
            },
        .battery_array =
            {
                {
                    .uid = Uid {1},
                    .name = "bess",
                    .bus = Uid {1},
                    .input_efficiency = 1.0,
                    .output_efficiency = 1.0,
                    .annual_standing_loss = 0.0,
                    .emin = 0.0,
                    .emax = 100.0,
                    .eini = 0.0,
                    .pmax_charge = k_e,
                    .pmax_discharge = k_e,
                    // Installed 20 MWh in stage 1, 10 MWh in stage 2; the
                    // (prohibitive) expansion option gives the store a
                    // capacity column.
                    .capacity = Vec {k_e, k_e / 2.0},
                    .expcap = 100.0,
                    .expmod = 1.0,
                    .annual_capcost = 1.0e9,
                    .use_state_variable = true,
                    .daily_cycle = false,
                },
            },
    };
    system.expand_batteries();

    PlanningOptions opts;
    opts.model_options.demand_fail_cost = 1.0e4;
    opts.model_options.use_single_bus = true;
    opts.model_options.scale_objective = 1.0;
    opts.model_options.battery_energy_envelope = envelope;
    const PlanningOptionsLP options {opts};
    SimulationLP sim_lp(sim, options);
    SystemLP sys_lp(system, sim_lp);

    auto& li = sys_lp.linear_interface();
    const auto result = li.resolve();
    REQUIRE(result.has_value());
    REQUIRE(result.value() == 0);

    const auto& bat_lp = sys_lp.elements<BatteryLP>().front();
    const auto& sc0 = sys_lp.scene().scenarios().front();
    const auto& stages = sys_lp.phase().stages();
    REQUIRE(stages.size() == 2);
    REQUIRE(bat_lp.capacity_col_at(stages[1]).has_value());
    const auto& sol = li.get_col_sol();
    Run out;
    out.obj = li.get_obj_value();
    out.numrows = li.get_numrows();
    for (const auto& stage : stages) {
      const auto& blk = stage.blocks().front();
      out.c.push_back(sol[bat_lp.finp_cols_at(sc0, stage).at(blk.uid())]);
      out.d.push_back(sol[bat_lp.fout_cols_at(sc0, stage).at(blk.uid())]);
    }
    return out;
  };

  const auto off = solve_two_stage(false);
  const auto on = solve_two_stage(true);
  CHECK(on.numrows > off.numrows);
  // Exclusive arbitrage: charge 20 MW at 10 $/MWh, discharge 20 MW at 100.
  CHECK(off.c[0] == doctest::Approx(k_e).epsilon(1e-9));
  CHECK(off.d[1] == doctest::Approx(k_e).epsilon(1e-9));
  // The facets cut no exclusive schedule: same optimum and dispatch.
  CHECK(on.obj == doctest::Approx(off.obj).epsilon(1e-9));
  CHECK(on.c[0] == doctest::Approx(k_e).epsilon(1e-9));
  CHECK(on.d[1] == doctest::Approx(k_e).epsilon(1e-9));
  CHECK(on.d[0] == doctest::Approx(0.0).epsilon(1e-9));
  CHECK(on.c[1] == doctest::Approx(0.0).epsilon(1e-9));
}

}  // namespace bat_simultaneity_test
