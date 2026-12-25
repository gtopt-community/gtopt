// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/// @file test_storage_efin_slack_cap.cpp
/// @brief The soft-`efin` slack never breaks the hard terminal floor.
///
/// With `efin_cost > 0` the terminal row is `vol_end + slack >= efin`.
/// The slack is capped at `max(0, efin − vmin_last)`, so the soft target
/// (end-of-horizon target) can relax down to the hard `emin` of the last
/// block (the physical floor vmin), never below it.  An `efin` below
/// vmin is treated as vmin (`efin >= vmin` is an input invariant).
/// Before the cap, under `strict_storage_emin = false` (no floor on the
/// energy column) the LP could end below `emin` paying only `efin_cost`.
///
/// Model: one reservoir (flow_conversion_rate 1, so 1 MW of turbine for
/// 1 h moves 1 unit of volume), one 1 h block, a hydro unit with
/// production factor 1 and a 100 MW demand priced at demand_fail_cost
/// 1000 USD/MWh.  Volume units are "u" (1 u = 1 MWh of turbine energy).

#include <exception>
#include <format>
#include <limits>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/simulation.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/variable_scale.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

struct EfinCase
{
  double eini {100.0};
  double emin {40.0};
  double efin {80.0};
  double efin_cost {1.0};  ///< USD/u
  double demand {100.0};  ///< MW
  double fmin {0.0};  ///< forced release [u/h]
  bool strict {false};  ///< model_options.strict_storage_emin
  double energy_scale {0.0};  ///< 0 → default scale
  /// `efin_mode` word (#1104); empty → inferred from `efin_cost` (a 0
  /// cost is turned into `efin_mode: hard` by `solve_efin`).
  std::string mode {};
};

std::string efin_system_json(const EfinCase& c)
{
  return std::format(R"json({{
  "name": "efin_slack_cap",
  "bus_array": [{{"uid": 1, "name": "b1"}}],
  "generator_array": [
    {{"uid": 1, "name": "g_hydro", "bus": 1, "gcost": 0.0,
      "capacity": 1000.0}}
  ],
  "demand_array": [
    {{"uid": 1, "name": "d1", "bus": 1, "lmax": {}}}
  ],
  "junction_array": [
    {{"uid": 1, "name": "j_up"}},
    {{"uid": 2, "name": "j_dn", "drain": true}}
  ],
  "waterway_array": [
    {{"uid": 1, "name": "ww1", "junction_a": 1, "junction_b": 2,
      "fmin": {}, "fmax": 1000.0}}
  ],
  "reservoir_array": [
    {{"uid": 1, "name": "rsv1", "junction": 1, "capacity": 100.0,
      "emin": {}, "emax": 100.0, "eini": {}, "efin": {},
      "efin_cost": {}, "flow_conversion_rate": 1.0}}
  ],
  "turbine_array": [
    {{"uid": 1, "name": "tur1", "waterway": 1, "generator": 1,
      "production_factor": 1.0}}
  ]
}})json",
                     c.demand,
                     c.fmin,
                     c.emin,
                     c.eini,
                     c.efin,
                     c.efin_cost);
}

Simulation efin_simulation()
{
  return Simulation {
      .block_array =
          {
              {
                  .uid = Uid {1},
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
          },
      .scenario_array =
          {
              {
                  .uid = Uid {1},
              },
          },
  };
}

PlanningOptions efin_options(const EfinCase& c)
{
  PlanningOptions popts;
  popts.model_options.demand_fail_cost = 1000.0;
  popts.model_options.scale_objective = 1.0;
  popts.model_options.use_single_bus = true;
  popts.model_options.strict_storage_emin = c.strict;
  if (c.energy_scale > 0.0) {
    popts.variable_scales.push_back(VariableScale {
        .class_name {"Reservoir"},
        .variable {"energy"},
        .uid = Uid {1},
        .scale = c.energy_scale,
    });
  }
  return popts;
}

struct EfinResult
{
  bool optimal {false};
  double obj {std::numeric_limits<double>::quiet_NaN()};  ///< USD
  double slack {std::numeric_limits<double>::quiet_NaN()};  ///< u
  double slack_uppb {std::numeric_limits<double>::quiet_NaN()};  ///< u
  double slack_cost {std::numeric_limits<double>::quiet_NaN()};  ///< USD
  double vol_end {std::numeric_limits<double>::quiet_NaN()};  ///< u
};

EfinResult solve_efin(const EfinCase& c)
{
  auto sys = gtopt::test_json::system_from_json(efin_system_json(c));
  auto& rsv_in = sys.reservoir_array.front();
  if (!c.mode.empty()) {
    rsv_in.efin_mode = c.mode;
    if (c.mode == "hard") {
      rsv_in.efin_cost.reset();
    }
  } else if (c.efin_cost <= 0.0) {
    // #1104: 0 always means 0; a hard efin is `efin_mode: hard` without a
    // cost (a bare `efin_cost: 0` is an input error).
    rsv_in.efin_cost.reset();
    rsv_in.efin_mode = "hard";
  }
  const bool soft = c.mode.empty() ? c.efin_cost > 0.0 : c.mode == "soft";
  const auto simulation = efin_simulation();
  const PlanningOptionsLP options(efin_options(c));
  SimulationLP sim_lp(simulation, options);
  SystemLP sys_lp(sys, sim_lp);

  auto& li = sys_lp.linear_interface();
  const auto& rsv = sys_lp.elements<ReservoirLP>().front();
  const auto& scenario = sim_lp.scenarios().front();
  const auto& stage = sim_lp.stages().front();
  const auto slack_col = rsv.efin_slack_col_at(scenario, stage);
  // efin_cost = 0 → `efin_mode: hard`: no slack column.
  REQUIRE(slack_col.has_value() == soft);
  const auto col = slack_col.value_or(ColIndex {});

  EfinResult r;
  r.slack_uppb = slack_col ? li.get_col_upp()[col] : 0.0;
  const auto result = li.resolve();
  r.optimal = result.has_value() && result.value() == 0 && li.is_optimal();
  if (!r.optimal) {
    return r;
  }
  r.obj = li.get_obj_value();
  r.slack = slack_col ? li.get_col_sol()[col] : 0.0;
  r.slack_cost = r.slack * c.efin_cost;
  r.vol_end = rsv.physical_efin(li, scenario, stage, /*default_efin=*/0.0);
  return r;
}

}  // namespace

TEST_CASE("soft efin slack is capped at efin - emin_last")  // NOLINT
{
  // Demand 100 MW for 1 h; water is worth 1000 USD/MWh against a
  // 1 USD/u target penalty, so the LP drains as far as allowed.
  for (const bool strict : {false, true}) {
    for (const double scale : {0.0, 10.0}) {
      CAPTURE(strict);
      CAPTURE(scale);
      const EfinCase c {
          .strict = strict,
          .energy_scale = scale,
      };
      const auto r = solve_efin(c);
      REQUIRE(r.optimal);
      // cap = efin − emin = 80 − 40 = 40 u
      CHECK(r.slack_uppb == doctest::Approx(40.0));
      CHECK(r.slack == doctest::Approx(40.0));
      // The hard floor holds: vol_end = emin = 40 u (never 0 u).
      CHECK(r.vol_end >= 40.0 - 1e-6);
      CHECK(r.vol_end == doctest::Approx(40.0));
      // 60 u released → 60 MWh served, 40 MWh unserved at 1000 USD/MWh,
      // plus the efin slack 40 u × 1 USD/u = 40 USD.
      CHECK(r.slack_cost == doctest::Approx(40.0));
      CHECK(r.obj == doctest::Approx((40.0 * 1000.0) + 40.0));
    }
  }
}

TEST_CASE("soft efin slack is zero without a deficit")  // NOLINT
{
  for (const bool strict : {false, true}) {
    CAPTURE(strict);
    // 10 MW demand: release 10 u, vol_end = 90 u ≥ efin = 80 u.
    const EfinCase c {
        .demand = 10.0,
        .strict = strict,
    };
    const auto r = solve_efin(c);
    REQUIRE(r.optimal);
    CHECK(r.slack_uppb == doctest::Approx(40.0));
    CHECK(r.slack == doctest::Approx(0.0));
    CHECK(r.vol_end == doctest::Approx(90.0));
    CHECK(r.obj == doctest::Approx(0.0));
  }
}

TEST_CASE("soft efin at or below emin has a zero slack bound")  // NOLINT
{
  for (const bool strict : {false, true}) {
    for (const double efin : {30.0, 40.0}) {
      CAPTURE(strict);
      CAPTURE(efin);
      const EfinCase c {
          .efin = efin,
          .strict = strict,
      };
      const auto r = solve_efin(c);
      REQUIRE(r.optimal);
      CHECK(r.slack_uppb == doctest::Approx(0.0));
      CHECK(r.slack == doctest::Approx(0.0));
      // efin <= vmin is treated as vmin: the volume ends at vmin = 40 u
      // in both modes (never at efin = 30 u).
      CHECK(r.vol_end == doctest::Approx(40.0));
    }
  }
}

TEST_CASE("hard efin below vmin is treated as vmin")  // NOLINT
{
  // efin = 30 u < vmin = 40 u, no efin_cost: the terminal row asks for
  // vmin.  Under lax mode (no column floor) it is the only terminal
  // floor, so before the fix the LP drained to 30 u.
  for (const bool strict : {false, true}) {
    CAPTURE(strict);
    const EfinCase c {
        .efin = 30.0,
        .efin_cost = 0.0,
        .strict = strict,
    };
    const auto r = solve_efin(c);
    REQUIRE(r.optimal);
    CHECK(r.vol_end == doctest::Approx(40.0));
    // 60 u released, 40 MWh unserved at 1000 USD/MWh.
    CHECK(r.obj == doctest::Approx(40.0 * 1000.0));
  }
}

TEST_CASE("soft efin slack never covers an unreachable emin")  // NOLINT
{
  // A forced release of 70 u/h leaves 30 u < emin = 40 u: the hard floor
  // cannot be met, and the efin slack (cap 40 u) must not absorb the
  // extra 10 u.  Before the cap, the lax LP was feasible with slack 50 u.
  for (const bool strict : {false, true}) {
    CAPTURE(strict);
    const EfinCase c {
        .fmin = 70.0,
        .strict = strict,
    };
    const auto r = solve_efin(c);
    CHECK(r.slack_uppb == doctest::Approx(40.0));
    CHECK_FALSE(r.optimal);
  }
}

TEST_CASE("efin_mode words: hard, soft at 0 (free), soft at a cost")  // NOLINT
{
  // eini 100 u, efin 80 u, emin 40 u, 100 MW demand for 1 h at a VOLL of
  // 1000 USD/MWh (#1104: 0 always means 0).
  SUBCASE("hard: vol_end >= 80 u, 80 MWh unserved")
  {
    const auto r = solve_efin(EfinCase {.mode = "hard"});
    REQUIRE(r.optimal);
    CHECK(r.vol_end == doctest::Approx(80.0));
    CHECK(r.obj == doctest::Approx(80.0 * 1000.0));
  }
  SUBCASE("soft at 0: a free slack down to the emin floor")
  {
    const auto r = solve_efin(EfinCase {.efin_cost = 0.0, .mode = "soft"});
    REQUIRE(r.optimal);
    CHECK(r.slack == doctest::Approx(40.0));
    CHECK(r.vol_end == doctest::Approx(40.0));
    CHECK(r.obj == doctest::Approx(40.0 * 1000.0));
  }
  SUBCASE("soft at 1 USD/u, spelled out")
  {
    const auto r = solve_efin(EfinCase {.efin_cost = 1.0, .mode = "soft"});
    REQUIRE(r.optimal);
    CHECK(r.obj == doctest::Approx((40.0 * 1000.0) + 40.0));
  }
}

TEST_CASE("efin_mode: invalid pairs fail the construction")  // NOLINT
{
  const auto build = [](const EfinCase& c, auto&& edit)
  {
    auto sys = gtopt::test_json::system_from_json(efin_system_json(c));
    edit(sys.reservoir_array.front());
    const auto simulation = efin_simulation();
    const PlanningOptionsLP options(efin_options(c));
    SimulationLP sim_lp(simulation, options);
    CHECK_THROWS_AS(SystemLP(sys, sim_lp), std::exception);
  };
  // A bare efin_cost 0 (the JSON as written, no mode).
  build(EfinCase {.efin_cost = 0.0}, [](Reservoir&) {});
  // A cost under "hard".
  build(EfinCase {.efin_cost = 5.0},
        [](Reservoir& r) { r.efin_mode = "hard"; });
  // "soft" without a cost.
  build(EfinCase {},
        [](Reservoir& r)
        {
          r.efin_cost.reset();
          r.efin_mode = "soft";
        });
  // An unknown word.
  build(EfinCase {}, [](Reservoir& r) { r.efin_mode = "inf"; });
}
