// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_regulation_pond.cpp
 * @brief     Regulation ponds of hydro plants (Turbine.regulation_*,
 *            model_options.regulation_ponds = cyclic) and the storage
 *            base's cycle_window
 * @date      2026-12-08
 *
 * The pond is an ordinary Reservoir (ReservoirLP / StorageLP) put on the
 * plant intake by System::expand_regulation_ponds, so these tests check
 * the expansion and the dispatch it allows, with hand solutions:
 *
 *   run-of-river plant, inflow 10 m³/s, production factor 1 MW/(m³/s),
 *   thermal 100 USD/MWh, demand 5 MW (hours 1-12) then 15 MW (13-24):
 *   without a pond the plant spills 5 MW in the morning and the thermal
 *   serves 5 MW in the evening: 12 · 5 · 100 = 6000 USD.  A pond of V hm³
 *   shifts min(V / 0.0036, 60) MWh to the evening.
 */

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/system.hpp>

using namespace gtopt;

namespace
{

constexpr double hm3_per_mwh = 0.0036;  // pf = 1 MW/(m³/s)

struct PondCase
{
  /// Demand [MW] per hourly block (one stage).
  std::vector<double> demand {};
  std::optional<double> volume {};
  std::optional<double> vmin {};
  std::optional<std::string> cycle {};
  std::optional<std::string> mode {};  ///< model_options.regulation_ponds
  std::optional<double> min_mwh {};
  /// Add an explicit daily-cycle Reservoir on the intake junction (as a
  /// --ror-as-reservoirs promotion would).
  bool promoted {false};
  /// Use a Reservoir with this cycle_window instead of a pond (storage
  /// base test); volume = `volume`.
  std::optional<double> reservoir_window {};
  /// Turbine.regulation_hours (with a 100 m³/s turbine capacity).
  std::optional<double> hours {};
  /// Drop the intake junction (a flow-driven run-of-river turbine).
  bool no_intake {false};
  /// Turbine.regulation_energy (informative; never the threshold).
  std::optional<double> energy {};
  /// Hydro generator capacity [MW] (bounds the pond exchange via pf 1).
  double gen_capacity {100.0};
};

struct PondResult
{
  double obj {0.0};
  Index numrows {0};
  Index numcols {0};
  std::size_t reservoirs {0};
  /// Bounds [m³/s] of the last reservoir's exchange (extraction) column
  /// over the blocks: min lower, max upper.
  double ext_low {0.0};
  double ext_upp {0.0};
  bool has_drain {false};
};

[[nodiscard]] std::vector<double> day_profile(double am, double pm)
{
  std::vector<double> d(24, am);
  for (std::size_t h = 12; h < 24; ++h) {
    d[h] = pm;
  }
  return d;
}

[[nodiscard]] PondResult solve_pond(const PondCase& pc)
{
  Array<Block> blocks;
  for (std::size_t b = 0; b < pc.demand.size(); ++b) {
    blocks.push_back({
        .uid = Uid {static_cast<int>(b + 1)},
        .duration = 1.0,
    });
  }
  const Simulation simulation {
      .block_array = blocks,
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = pc.demand.size(),
              },
          },
      .scenario_array =
          {
              {
                  .uid = Uid {1},
              },
          },
  };

  Turbine tur {
      .uid = Uid {1},
      .name = "ror",
      .junction_a = Uid {1},
      .generator = Uid {1},
      .production_factor = 1.0,
  };
  if (pc.no_intake) {
    tur.junction_a.reset();
    tur.flow = Uid {1};
  }
  tur.regulation_energy = pc.energy;
  tur.regulation_volume = pc.volume;
  tur.regulation_vmin = pc.vmin;
  tur.regulation_cycle = pc.cycle;
  if (pc.hours) {
    tur.regulation_hours = pc.hours;
    tur.capacity = 100.0;
  }

  Array<Reservoir> reservoirs;
  if (pc.promoted || pc.reservoir_window) {
    Reservoir r {
        .uid = Uid {1},
        .name = "pond_explicit",
        .junction = Uid {1},
        .capacity = pc.volume.value_or(1.0),
        .emin = 0.0,
        .emax = pc.volume.value_or(1.0),
    };
    if (pc.reservoir_window) {
      r.use_state_variable = false;
      r.cycle_window = pc.reservoir_window;
    } else {
      r.daily_cycle = true;
    }
    reservoirs.push_back(std::move(r));
  }

  System system {
      .name = "RegulationPond",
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
                  .lmax =
                      std::vector<std::vector<double>> {
                          pc.demand,
                      },
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "hydro",
                  .bus = Uid {1},
                  .gcost = 0.0,
                  .capacity = pc.gen_capacity,
              },
              {
                  .uid = Uid {2},
                  .name = "thermal",
                  .bus = Uid {1},
                  .gcost = 100.0,
                  .capacity = 100.0,
              },
          },
      .junction_array =
          {
              {
                  .uid = Uid {1},
                  .name = "intake",
                  .drain = true,
              },
          },
      .flow_array =
          {
              {
                  .uid = Uid {1},
                  .name = "inflow",
                  .junction = Uid {1},
                  .discharge = 10.0,
              },
          },
      .reservoir_array = reservoirs,
      .turbine_array = {tur},
  };

  PlanningOptions opts;
  opts.model_options.use_single_bus = true;
  opts.model_options.demand_fail_cost = 1000.0;
  opts.model_options.scale_objective = 1.0;
  opts.model_options.regulation_ponds = pc.mode;
  opts.model_options.regulation_pond_min_mwh = pc.min_mwh;
  // Hand-solved objectives price the drain at 0: switch off all-int's
  // default spill O&M cost (spill_om_cost.hpp) on the junction drain.
  opts.model_options.spill_om_cost = 0.0;

  PlanningLP planning_lp(Planning {
      .options = opts,
      .simulation = simulation,
      .system = system,
  });
  const auto result = planning_lp.resolve();
  REQUIRE(result.has_value());
  const auto& sys_lp = planning_lp.systems().front().front();
  const auto& li = sys_lp.linear_interface();
  PondResult res {
      .obj = li.get_obj_value(),
      .numrows = li.get_numrows(),
      .numcols = li.get_numcols(),
      .reservoirs = sys_lp.elements<ReservoirLP>().size(),
  };
  if (res.reservoirs > 0) {
    const auto& rsv = sys_lp.elements<ReservoirLP>().back();
    const auto& scenario = sys_lp.scene().scenarios().front();
    const auto& stage = sys_lp.phase().stages().front();
    const auto low = li.get_col_low();
    const auto upp = li.get_col_upp();
    res.ext_low = LinearProblem::DblMax;
    res.ext_upp = -LinearProblem::DblMax;
    for (const auto& [buid, col] : rsv.extraction_cols_at(scenario, stage)) {
      res.ext_low = std::min(res.ext_low, low[col]);
      res.ext_upp = std::max(res.ext_upp, upp[col]);
    }
    res.has_drain = rsv.find_drain_cols(scenario, stage) != nullptr;
  }
  return res;
}

}  // namespace

TEST_CASE("regulation pond - off keeps the run-of-river LP")  // NOLINT
{
  const auto demand = day_profile(5.0, 15.0);
  const auto bare = solve_pond({.demand = demand});
  CHECK(bare.obj == doctest::Approx(6000.0));
  CHECK(bare.reservoirs == 0);

  SUBCASE("pond data without the option: identical LP")
  {
    const auto off = solve_pond({
        .demand = demand,
        .volume = 1.0,
    });
    CHECK(off.numrows == bare.numrows);
    CHECK(off.numcols == bare.numcols);
    CHECK(off.obj == doctest::Approx(bare.obj));
    CHECK(off.reservoirs == 0);
  }
  SUBCASE("explicit regulation_ponds = off")
  {
    const auto off = solve_pond({
        .demand = demand,
        .volume = 1.0,
        .mode = "off",
    });
    CHECK(off.numcols == bare.numcols);
  }
  SUBCASE("below regulation_pond_min_mwh stays run-of-river")
  {
    // 0.001 hm³ · 1 MW/(m³/s) / 0.0036 = 0.28 MWh < 0.5 MWh (default)
    const auto small = solve_pond({
        .demand = demand,
        .volume = 0.001,
        .mode = "cyclic",
    });
    CHECK(small.numcols == bare.numcols);
    CHECK(small.reservoirs == 0);
    // ... but a lower threshold keeps it
    const auto kept = solve_pond({
        .demand = demand,
        .volume = 0.001,
        .mode = "cyclic",
        .min_mwh = 0.1,
    });
    CHECK(kept.reservoirs == 1);
    CHECK(kept.obj == doctest::Approx(6000.0 - (100.0 * 0.001 / hm3_per_mwh)));
  }
}

TEST_CASE(
    "regulation pond - cyclic pond shifts turbining in the day")  // NOLINT
{
  const auto demand = day_profile(5.0, 15.0);

  SUBCASE("small pond: the shift is limited by its volume")
  {
    // V = 0.1 hm³ = 27.78 MWh shifted from the morning surplus
    const auto res = solve_pond({
        .demand = demand,
        .volume = 0.1,
        .mode = "cyclic",
    });
    CHECK(res.reservoirs == 1);
    CHECK(res.obj == doctest::Approx(6000.0 - (100.0 * 0.1 / hm3_per_mwh)));
  }
  SUBCASE("large pond: the whole evening deficit is covered")
  {
    const auto res = solve_pond({
        .demand = demand,
        .volume = 1.0,
        .mode = "cyclic",
    });
    CHECK(res.obj == doctest::Approx(0.0).epsilon(1e-9));
  }
  SUBCASE("regulation_vmin reduces the usable band")
  {
    // usable 0.1 − 0.05 = 0.05 hm³ = 13.89 MWh
    const auto res = solve_pond({
        .demand = demand,
        .volume = 0.1,
        .vmin = 0.05,
        .mode = "cyclic",
    });
    CHECK(res.obj == doctest::Approx(6000.0 - (100.0 * 0.05 / hm3_per_mwh)));
  }
}

TEST_CASE("regulation pond - cyclic closure per day")  // NOLINT
{
  // Two days in one chronological 48 h stage: day 1 has a 5 MW surplus
  // all day, day 2 a 5 MW deficit.  A daily pond must close every day,
  // so it cannot carry day-1 water into day 2 (cost 24 · 5 · 100); a
  // stage-cycle pond can (cost 0 with V = 1 hm³ > 0.432 hm³).
  std::vector<double> demand(24, 5.0);
  demand.resize(48, 15.0);

  const auto daily = solve_pond({
      .demand = demand,
      .volume = 1.0,
      .mode = "cyclic",
  });
  CHECK(daily.obj == doctest::Approx(12000.0));

  const auto stage = solve_pond({
      .demand = demand,
      .volume = 1.0,
      .cycle = "stage",
      .mode = "cyclic",
  });
  CHECK(stage.obj == doctest::Approx(0.0).epsilon(1e-9));
  // the daily pond has one more row: the 24 h window close
  CHECK(daily.numrows == stage.numrows + 1);

  SUBCASE("cycle_window is a storage-base feature (plain Reservoir)")
  {
    const auto win = solve_pond({
        .demand = demand,
        .volume = 1.0,
        .reservoir_window = 24.0,
    });
    CHECK(win.obj == doctest::Approx(12000.0));
    const auto none = solve_pond({
        .demand = demand,
        .volume = 1.0,
        .reservoir_window = 0.0,
    });
    CHECK(none.obj == doctest::Approx(0.0).epsilon(1e-9));
  }
}

TEST_CASE("regulation pond - never two storages for one pond")  // NOLINT
{
  const auto demand = day_profile(5.0, 15.0);
  // a promoted Reservoir already sits on the intake: the pond is skipped
  const auto promoted = solve_pond({
      .demand = demand,
      .volume = 1.0,
      .mode = "cyclic",
      .promoted = true,
  });
  CHECK(promoted.reservoirs == 1);
  const auto only_reservoir = solve_pond({
      .demand = demand,
      .volume = 1.0,
      .promoted = true,
  });
  CHECK(promoted.numcols == only_reservoir.numcols);
  CHECK(promoted.numrows == only_reservoir.numrows);
}

TEST_CASE("regulation pond - bad input is rejected")  // NOLINT
{
  const auto demand = day_profile(5.0, 15.0);
  CHECK_THROWS_AS(std::ignore = solve_pond({
                      .demand = demand,
                      .volume = 1.0,
                      .mode = "monthly",
                  }),
                  std::invalid_argument);
  CHECK_THROWS_AS(std::ignore = solve_pond({
                      .demand = demand,
                      .volume = 1.0,
                      .cycle = "hourly",
                      .mode = "cyclic",
                  }),
                  std::invalid_argument);
  CHECK_THROWS_AS(std::ignore = solve_pond({
                      .demand = demand,
                      .volume = 1.0,
                      .vmin = 1.0,
                      .mode = "cyclic",
                  }),
                  std::invalid_argument);
}

TEST_CASE("regulation pond - regulation_hours as the pond size")  // NOLINT
{
  // capacity 50 m³/s: 4 h = 4 · 50 · 0.0036 = 0.72 hm³
  Turbine tur {
      .uid = Uid {1},
      .name = "ror",
      .capacity = 50.0,
  };

  SUBCASE("volume only: the volume is the data")
  {
    tur.regulation_volume = 0.5;
    const auto v = regulation_pond_volume(tur);
    REQUIRE(v.has_value());
    CHECK(v->value_or(-1.0) == doctest::Approx(0.5));
  }
  SUBCASE("hours only: the volume is derived")
  {
    tur.regulation_hours = 4.0;
    const auto v = regulation_pond_volume(tur);
    REQUIRE(v.has_value());
    CHECK(v->value_or(-1.0) == doctest::Approx(0.72));
  }
  SUBCASE("both, agreeing")
  {
    tur.regulation_hours = 4.0;
    tur.regulation_volume = 0.72;
    const auto v = regulation_pond_volume(tur);
    REQUIRE(v.has_value());
    CHECK(v->value_or(-1.0) == doctest::Approx(0.72));
  }
  SUBCASE("both, disagreeing: validation error")
  {
    tur.regulation_hours = 4.0;
    tur.regulation_volume = 0.73;
    const auto v = regulation_pond_volume(tur);
    REQUIRE_FALSE(v.has_value());
    CHECK(v.error().find("disagree") != std::string::npos);
  }
  SUBCASE("hours without a scalar capacity: error")
  {
    tur.capacity.reset();
    tur.regulation_hours = 4.0;
    CHECK_FALSE(regulation_pond_volume(tur).has_value());
  }
  SUBCASE("neither: no pond")
  {
    const auto v = regulation_pond_volume(tur);
    REQUIRE(v.has_value());
    CHECK_FALSE(v->has_value());
  }
}

TEST_CASE("regulation pond - hours-sized pond in the LP")  // NOLINT
{
  // The pond_cyclic dispatch with the 0.1 hm³ pond given as hours of a
  // 100 m³/s capacity: 0.1 / (100 · 0.0036) = 0.2778 h.
  const auto demand = day_profile(5.0, 15.0);
  const auto by_volume = solve_pond({
      .demand = demand,
      .volume = 0.1,
      .mode = "cyclic",
  });
  const auto by_hours = solve_pond({
      .demand = demand,
      .mode = "cyclic",
      .hours = 0.1 / (100.0 * 0.0036),
  });
  CHECK(by_hours.reservoirs == 1);
  CHECK(by_hours.obj == doctest::Approx(by_volume.obj));
  CHECK_THROWS_AS(std::ignore = solve_pond({
                      .demand = demand,
                      .volume = 0.2,
                      .mode = "cyclic",
                      .hours = 0.1 / (100.0 * 0.0036),
                  }),
                  std::invalid_argument);
}

TEST_CASE("regulation pond - bounded exchange, no state, no spill")  // NOLINT
{
  const auto demand = day_profile(5.0, 15.0);
  SUBCASE("Qmax from the generator capacity / production factor")
  {
    // hydro capacity 100 MW, pf 1 MW/(m³/s): |exchange| <= 100 m³/s
    const auto res = solve_pond({
        .demand = demand,
        .volume = 0.1,
        .mode = "cyclic",
    });
    REQUIRE(res.reservoirs == 1);
    CHECK(res.ext_low == doctest::Approx(-100.0));
    CHECK(res.ext_upp == doctest::Approx(100.0));
    CHECK_FALSE(res.has_drain);
  }
  SUBCASE("Qmax from Turbine.capacity")
  {
    const auto res = solve_pond({
        .demand = demand,
        .mode = "cyclic",
        .hours = 0.1 / (100.0 * 0.0036),
    });
    REQUIRE(res.reservoirs == 1);
    CHECK(res.ext_low == doctest::Approx(-100.0));
    CHECK(res.ext_upp == doctest::Approx(100.0));
  }
  SUBCASE("a tight turbine limits the shift")
  {
    // Qmax = 2 m³/s: the pond moves at most 2 MW in each of 12 evening
    // hours (24 MWh < 27.78 MWh of the 0.1 hm³ pond), but the 10 m³/s
    // river already covers 10 MW: the plant tops at 12 MW of 15 MW
    // (the generator cap), 3 MW short → 12 · 3 · 100 = 3600 USD
    const auto res = solve_pond({
        .demand = demand,
        .volume = 0.1,
        .mode = "cyclic",
        .gen_capacity = 12.0,
    });
    REQUIRE(res.reservoirs == 1);
    CHECK(res.ext_upp == doctest::Approx(12.0));
    CHECK(res.obj == doctest::Approx(3600.0));
  }
  SUBCASE("expanded pond fields")
  {
    System sys {
        .generator_array =
            {
                {
                    .uid = Uid {1},
                    .name = "g",
                    .capacity = 50.0,
                },
            },
        .junction_array =
            {
                {
                    .uid = Uid {1},
                    .name = "j",
                },
            },
        .turbine_array =
            {
                {
                    .uid = Uid {1},
                    .name = "t",
                    .junction_a = Uid {1},
                    .generator = Uid {1},
                    .production_factor = 2.0,
                },
            },
    };
    sys.turbine_array.front().regulation_volume = 1.0;
    PlanningOptions po;
    po.model_options.regulation_ponds = "cyclic";
    sys.expand_regulation_ponds(PlanningOptionsLP {po});
    REQUIRE(sys.reservoir_array.size() == 1);
    const auto& r = sys.reservoir_array.front();
    CHECK(r.fmin.value_or(0.0) == doctest::Approx(-25.0));
    CHECK(r.fmax.value_or(0.0) == doctest::Approx(25.0));
    CHECK(r.spillway_capacity.value_or(-1.0) == doctest::Approx(0.0));
    CHECK_FALSE(r.use_state_variable.value_or(true));
    CHECK(r.daily_cycle.value_or(false));
  }
}

TEST_CASE("regulation pond - own energy is the threshold")  // NOLINT
{
  Turbine tur {
      .uid = Uid {1},
      .name = "MACHICURA",
      .production_factor = 0.3393,
  };
  // own energy: 13 hm³ · 0.3393 MW/(m³/s) / 0.0036 = 1225.25 MWh
  CHECK(regulation_pond_own_energy(tur, 13.0).value_or(-1.0)
        == doctest::Approx(1225.25).epsilon(1e-4));
  // a cascade energy in regulation_energy is ignored
  tur.regulation_energy = 1969.0;
  CHECK(regulation_pond_own_energy(tur, 13.0).value_or(-1.0)
        == doctest::Approx(1225.25).epsilon(1e-4));
  tur.efficiency = 0.5;
  CHECK(regulation_pond_own_energy(tur, 13.0).value_or(-1.0)
        == doctest::Approx(612.625).epsilon(1e-4));
  // non-scalar production factor: regulation_energy is the fallback
  tur.production_factor = std::vector<double> {0.3, 0.4};
  CHECK(regulation_pond_own_energy(tur, 13.0).value_or(-1.0)
        == doctest::Approx(1969.0));
  tur.regulation_energy.reset();
  CHECK_FALSE(regulation_pond_own_energy(tur, 13.0).has_value());

  SUBCASE("a large regulation_energy does not lift a small pond")
  {
    // own 0.28 MWh < 0.5 MWh: run-of-river despite regulation_energy
    const auto small = solve_pond({
        .demand = day_profile(5.0, 15.0),
        .volume = 0.001,
        .mode = "cyclic",
        .energy = 1000.0,
    });
    CHECK(small.reservoirs == 0);
  }
}

TEST_CASE("regulation pond - a pond that cannot be built fails")  // NOLINT
{
  const auto demand = day_profile(5.0, 15.0);
  SUBCASE("no intake junction: error naming the lost MWh")
  {
    bool thrown = false;
    try {
      std::ignore = solve_pond({
          .demand = demand,
          .volume = 0.1,
          .mode = "cyclic",
          .no_intake = true,
      });
    } catch (const std::invalid_argument& e) {
      thrown = true;
      const std::string msg = e.what();
      CHECK(msg.contains("ror"));
      CHECK(msg.contains("27.78 MWh"));
      CHECK(msg.contains("no intake junction"));
    }
    CHECK(thrown);
  }
  SUBCASE("no intake but below the threshold: run-of-river, no error")
  {
    const auto res = solve_pond({
        .demand = demand,
        .volume = 0.001,
        .mode = "cyclic",
        .no_intake = true,
    });
    CHECK(res.reservoirs == 0);
  }
  SUBCASE("ponds off: pond data on a flow turbine is ignored")
  {
    const auto res = solve_pond({
        .demand = demand,
        .volume = 0.1,
        .no_intake = true,
    });
    CHECK(res.reservoirs == 0);
  }
}
