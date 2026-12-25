// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_water_travel_time.cpp
 * @brief     Waterway water travel time: lag and buffer routing
 *
 * Test system (one bus, deterministic hydraulics):
 *
 *   inflow 1000 m³/s → j_up (drain) ──w_up (fixed release q_t)──▶ j_mid
 *   j_mid (no storage, no drain) ──w_tur (turbine, pf = 1)──▶ j_sea (drain)
 *
 * `w_up` carries a prescribed release profile (`fmin = fmax = q_t`)
 * and may have a travel time.  `j_mid` has no storage and no drain, so
 * its balance forces the turbined flow (and the generation, pf = 1) to
 * equal the water ARRIVING from `w_up` in every block — the delayed
 * profile is read directly off the turbine flow.
 */

#include <algorithm>
#include <cmath>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/flow_right_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/right_bound_rule.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/turbine_lp.hpp>
#include <gtopt/validate_planning.hpp>
#include <gtopt/water_travel.hpp>
#include <gtopt/water_travel_route.hpp>
#include <gtopt/waterway_lp.hpp>

using namespace gtopt;

namespace
{

constexpr double hm3_per_m3s_h = 0.0036;

struct TravelCase
{
  /// Release of `w_up` [m³/s] per stage and block.
  std::vector<std::vector<double>> release {{100.0, 0.0, 0.0, 0.0}};
  /// Block durations [h] per stage and block (default: 1 h each).
  std::vector<std::vector<double>> durations {};
  std::optional<double> travel_time {};
  std::optional<std::string> travel_mode {};
  std::optional<int> travel_buffers {};
  std::optional<double> initial_transit_flow {};
  std::optional<bool> use_water_travel_time {};
  double lossfactor {0.0};
  /// Delayed link: "waterway" (w_up), "turbine" (built-in outlet of a
  /// run-of-river turbine at j_up), "spill" (spill of a full reservoir
  /// at j_up) or "flow_right" (non-consumptive right j_up → j_mid).
  std::string link {"waterway"};
  /// Planning method (unset = monolithic).
  std::optional<MethodType> method {};
  /// Waterway link only: prescribe the release through an inflow
  /// `fmin_rule` (a constant floor capped at `fmax = release`) instead
  /// of `fmin = release`.
  bool release_by_fmin_rule {false};
  /// `Stage.period_hours` of every stage (typical period: the block
  /// durations are weights, real Δt = duration · period_hours / Σ).
  std::optional<double> period_hours {};
  /// `Stage.periodic` per stage (empty: unset on every stage).
  std::vector<bool> periodic {};
  /// `model_options.periodic_water_travel` (unset: the default, off).
  std::optional<bool> periodic_water_travel {};
};

struct TravelResult
{
  std::vector<double> turbined;  ///< w_tur flow per block [m³/s]
  std::vector<double> arrival;  ///< w_up arrival per block [m³/s]
  std::vector<double> buffer;  ///< total buffer volume per block [hm³]
  /// Buffer storages (StorageLP) of the routed link.
  std::size_t buffer_storages {0};
  /// Each buffer's StorageLP level columns are the route's buffer_cols.
  bool buffer_cols_from_storage {true};
  std::vector<double> transit;  ///< end-of-stage transit [hm³] (lag)
  double obj {0.0};
  Index numrows {0};
  Index numcols {0};
};

[[nodiscard]] double duration_at(const TravelCase& tc,
                                 std::size_t s,
                                 std::size_t b)
{
  if (s < tc.durations.size() && b < tc.durations[s].size()) {
    return tc.durations[s][b];
  }
  return 1.0;
}

[[nodiscard]] TravelResult solve_travel(const TravelCase& tc)
{
  Array<Block> block_array;
  Array<Stage> stage_array;
  Size first = 0;
  for (std::size_t s = 0; s < tc.release.size(); ++s) {
    const auto nb = tc.release[s].size();
    for (std::size_t b = 0; b < nb; ++b) {
      block_array.push_back({
          .uid = Uid {static_cast<int>(first + b + 1)},
          .duration = duration_at(tc, s, b),
      });
    }
    stage_array.push_back({
        .uid = Uid {static_cast<int>(s + 1)},
        .first_block = first,
        .count_block = nb,
        .period_hours = tc.period_hours,
        .periodic = s < tc.periodic.size()
            ? std::optional<bool> {tc.periodic[s]}
            : std::nullopt,
    });
    first += nb;
  }

  const Simulation simulation = {
      .block_array = block_array,
      .stage_array = stage_array,
      .scenario_array =
          {
              {
                  .uid = Uid {0},
              },
          },
  };

  const bool via_waterway = tc.link == "waterway";
  const bool via_turbine = tc.link == "turbine";
  const bool via_spill = tc.link == "spill";
  const bool via_right = tc.link == "flow_right";
  REQUIRE((via_waterway || via_turbine || via_spill || via_right));

  Array<Waterway> waterway_array;
  if (via_waterway) {
    Waterway w_up {
        .uid = Uid {1},
        .name = "w_up",
        .junction_a = Uid {1},
        .junction_b = Uid {2},
        .lossfactor = tc.lossfactor,
        .fmin = tc.release,
        .fmax = tc.release,
    };
    if (tc.release_by_fmin_rule) {
      // Floor 1e4 m³/s, capped at the block's fmax (= the release).
      w_up.fmin = {};
      w_up.fmin_rule = RightBoundRule {
          .segments =
              {
                  {
                      .volume = 0.0,
                      .slope = 0.0,
                      .constant = 1.0e4,
                  },
              },
          .axis = BoundRuleAxis::inflow,
          .flows = {SingleId {Uid {1}}},
      };
    }
    w_up.travel_time = tc.travel_time;
    w_up.travel_mode = tc.travel_mode;
    w_up.travel_buffers = tc.travel_buffers;
    w_up.initial_transit_flow = tc.initial_transit_flow;
    waterway_array.push_back(std::move(w_up));
  }
  waterway_array.push_back({
      .uid = Uid {2},
      .name = "w_tur",
      .junction_a = Uid {2},
      .junction_b = Uid {3},
      .fmin = 0.0,
      .fmax = 10000.0,
  });

  // j_up: a drain absorbs the surplus inflow when the release is
  // prescribed (waterway / right); with a turbine or a full reservoir
  // the inflow itself IS the release, so j_up has no drain.
  const bool up_drain = via_waterway || via_right;
  const STBRealFieldSched release_inflow {
      std::vector<std::vector<std::vector<double>>> {tc.release},
  };

  Array<Turbine> turbine_array {
      {
          .uid = Uid {1},
          .name = "tur",
          .waterway = Uid {2},
          .generator = Uid {1},
          .production_factor = 1.0,
      },
  };
  if (via_turbine) {
    Turbine up {
        .uid = Uid {2},
        .name = "tur_up",
        .junction_a = Uid {1},
        .junction_b = Uid {2},
        .generator = Uid {3},
        .production_factor = 1.0,
    };
    up.travel_time = tc.travel_time;
    up.travel_mode = tc.travel_mode;
    up.travel_buffers = tc.travel_buffers;
    up.initial_transit_flow = tc.initial_transit_flow;
    turbine_array.push_back(std::move(up));
  }

  Array<Reservoir> reservoir_array;
  if (via_spill) {
    Reservoir r_up {
        .uid = Uid {1},
        .name = "r_up",
        .junction = Uid {1},
        .spill_junction = Uid {2},
        .spillway_cost = 0.0,
        .capacity = 1.0,
        .emin = 1.0,
        .emax = 1.0,
        .eini = 1.0,
        .efin = 1.0,
    };
    r_up.spill_travel_time = tc.travel_time;
    r_up.spill_travel_mode = tc.travel_mode;
    r_up.spill_travel_buffers = tc.travel_buffers;
    r_up.spill_initial_transit_flow = tc.initial_transit_flow;
    reservoir_array.push_back(std::move(r_up));
  }

  Array<FlowRight> flow_right_array;
  if (via_right) {
    FlowRight fr {
        .uid = Uid {1},
        .name = "fr_up",
        .junction_a = Uid {1},
        .fmin = tc.release,
        .fmax = tc.release,
    };
    fr.junction_b = Uid {2};
    fr.consumptive = false;
    fr.travel_time = tc.travel_time;
    fr.travel_mode = tc.travel_mode;
    fr.travel_buffers = tc.travel_buffers;
    fr.initial_transit_flow = tc.initial_transit_flow;
    flow_right_array.push_back(std::move(fr));
  }

  const System system = {
      .name = "WaterTravelTime",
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
                  .capacity = 1000.0,
              },
          },
      .generator_array =
          {
              {
                  .uid = Uid {1},
                  .name = "hydro",
                  .bus = Uid {1},
                  .gcost = 0.0,
                  .capacity = 10000.0,
              },
              {
                  .uid = Uid {2},
                  .name = "thermal",
                  .bus = Uid {1},
                  .gcost = 100.0,
                  .capacity = 2000.0,
              },
              {
                  .uid = Uid {3},
                  .name = "hydro_up",
                  .bus = Uid {1},
                  .gcost = 0.0,
                  .capacity = 10000.0,
              },
          },
      .junction_array =
          {
              {
                  .uid = Uid {1},
                  .name = "j_up",
                  .drain = up_drain,
              },
              {
                  .uid = Uid {2},
                  .name = "j_mid",
              },
              {
                  .uid = Uid {3},
                  .name = "j_sea",
                  .drain = true,
              },
          },
      .waterway_array = waterway_array,
      .flow_array =
          {
              {
                  .uid = Uid {1},
                  .name = "inflow",
                  .junction = Uid {1},
                  .discharge =
                      up_drain ? STBRealFieldSched {1000.0} : release_inflow,
              },
          },
      .reservoir_array = reservoir_array,
      .turbine_array = turbine_array,
      .flow_right_array = flow_right_array,
  };

  PlanningOptions opts;
  opts.model_options.demand_fail_cost = 1000.0;
  // The option defaults to off: these tests switch it on unless a case
  // asks otherwise.
  opts.model_options.use_water_travel_time =
      tc.use_water_travel_time.value_or(true);
  opts.model_options.periodic_water_travel = tc.periodic_water_travel;
  opts.method = tc.method;
  const PlanningOptionsLP options {opts};
  SimulationLP simulation_lp(simulation, options);
  SystemLP system_lp(system, simulation_lp);

  auto& lp = system_lp.linear_interface();
  TravelResult res;
  res.numrows = lp.get_numrows();
  res.numcols = lp.get_numcols();
  const auto status = lp.resolve();
  REQUIRE(status.has_value());
  REQUIRE(status.value() == 0);
  res.obj = lp.get_obj_value_raw();

  const auto col_sol = lp.get_col_sol();
  const auto& scenario = simulation_lp.scenarios().front();
  const auto& wws = system_lp.elements<WaterwayLP>();
  const WaterwayLP* tur = nullptr;
  for (const auto& w : wws) {
    if (w.waterway().name == "w_tur") {
      tur = &w;
    }
  }
  REQUIRE(tur != nullptr);
  const WaterTravelRoute* route = nullptr;
  if (via_waterway) {
    route = &wws.front().route();
  } else if (via_turbine) {
    for (const auto& t : system_lp.elements<TurbineLP>()) {
      if (t.turbine().name == "tur_up") {
        route = &t.route();
      }
    }
  } else if (via_spill) {
    route = &system_lp.elements<ReservoirLP>().front().spill_route();
  } else {
    route = &system_lp.elements<FlowRightLP>().front().route();
  }
  REQUIRE(route != nullptr);
  res.buffer_storages = route->buffers().size();

  for (const auto& stage : simulation_lp.stages()) {
    for (std::size_t i = 0; i < route->buffers().size(); ++i) {
      const auto key = std::tuple {scenario.uid(), stage.uid()};
      const auto& holder = route->buffer_cols(i);
      if (const auto it = holder.find(key); it != holder.end()) {
        res.buffer_cols_from_storage = res.buffer_cols_from_storage
            && it->second
                == route->buffers().at(i).energy_cols_at(scenario, stage);
      }
    }
    const auto& fcols = tur->flow_cols_at(scenario, stage);
    const auto key = std::tuple {scenario.uid(), stage.uid()};
    for (const auto& block : stage.blocks()) {
      res.turbined.push_back(col_sol[fcols.at(block.uid())]);
      if (const auto it = route->arrival_cols().find(key);
          it != route->arrival_cols().end())
      {
        res.arrival.push_back(col_sol[it->second.at(block.uid())]);
      }
      if (route->buffer_cols(0).contains(key)) {
        double sum = 0.0;
        for (std::size_t i = 0; i < max_water_travel_buffers; ++i) {
          const auto& holder = route->buffer_cols(i);
          if (const auto it = holder.find(key); it != holder.end()) {
            sum += col_sol[it->second.at(block.uid())];
          }
        }
        res.buffer.push_back(sum);
      }
    }
    if (const auto it = route->transit_cols().find(key);
        it != route->transit_cols().end())
    {
      res.transit.push_back(col_sol[it->second]);
    }
  }
  return res;
}

void check_profile(const std::vector<double>& got,
                   const std::vector<double>& expected)
{
  REQUIRE(got.size() == expected.size());
  for (std::size_t i = 0; i < got.size(); ++i) {
    INFO("block index " << i);
    CHECK(got[i] == doctest::Approx(expected[i]).epsilon(1e-9));
  }
}

}  // namespace

TEST_CASE("water travel time - lag_weight fractional split")  // NOLINT
{
  // τ = 2.5 h, hourly blocks: block [5, 6] takes half of [2, 3] and
  // half of [3, 4].
  CHECK(lag_weight(5.0, 6.0, 2.0, 3.0, 2.5) == doctest::Approx(0.5));
  CHECK(lag_weight(5.0, 6.0, 3.0, 4.0, 2.5) == doctest::Approx(0.5));
  CHECK(lag_weight(5.0, 6.0, 4.0, 5.0, 2.5) == doctest::Approx(0.0));
  // Weights over a source partition add up to 1.
  double sum = 0.0;
  for (int j = -5; j < 10; ++j) {
    sum += lag_weight(3.0, 7.0, j, j + 1.0, 1.7);
  }
  CHECK(sum == doctest::Approx(1.0));
  CHECK(lag_weight(1.0, 1.0, 0.0, 1.0, 0.5) == 0.0);
  CHECK(interval_overlap(0.0, 1.0, 2.0, 3.0) == 0.0);
  CHECK(buffer_diag(1.0, 2.0) == doctest::Approx(1.5));
}

TEST_CASE(
    "water travel time - integer lag shifts the downstream plant")  // NOLINT
{
  // τ = 2 h, hourly blocks: the downstream turbine (and its generation,
  // pf = 1) follows the upstream release exactly 2 h later.  Water in
  // transit at t = 0 (steady state at 10 m³/s) arrives in hours 1-2.
  const auto res = solve_travel({
      .release = {{100.0, 0.0, 0.0, 0.0, 50.0, 0.0}},
      .travel_time = 2.0,
      .initial_transit_flow = 10.0,
  });
  check_profile(res.turbined, {10.0, 10.0, 100.0, 0.0, 0.0, 0.0});
  check_profile(res.arrival, res.turbined);
  // Still in transit at the end: the 50 m³/s released in hour 5.
  REQUIRE(res.transit.size() == 1);
  CHECK(res.transit[0] == doctest::Approx(50.0 * hm3_per_m3s_h));
}

TEST_CASE("water travel time - fractional lag splits over two hours")  // NOLINT
{
  const auto res = solve_travel({
      .release = {{100.0, 0.0, 0.0, 0.0}},
      .travel_time = 1.5,
      .initial_transit_flow = 0.0,
  });
  check_profile(res.turbined, {0.0, 50.0, 50.0, 0.0});
}

TEST_CASE("water travel time - initial in-transit water")  // NOLINT
{
  SUBCASE("steady state initial_transit_flow arrives during the first tau")
  {
    const auto res = solve_travel({
        .release = {{0.0, 0.0, 0.0, 0.0, 0.0}},
        .travel_time = 3.0,
        .initial_transit_flow = 20.0,
    });
    check_profile(res.turbined, {20.0, 20.0, 20.0, 0.0, 0.0});
  }
  SUBCASE("unset initial_transit_flow - empty channel")
  {
    const auto res = solve_travel({
        .release = {{0.0, 0.0, 0.0, 0.0}},
        .travel_time = 3.0,
    });
    check_profile(res.turbined, {0.0, 0.0, 0.0, 0.0});
  }
  SUBCASE("steady state is preserved: constant release = constant arrival")
  {
    for (const std::string mode : {"lag", "buffer"}) {
      INFO("mode " << mode);
      const auto res = solve_travel({
          .release = {{30.0, 30.0, 30.0, 30.0, 30.0}},
          .travel_time = 2.5,
          .travel_mode = mode,
          .travel_buffers = 2,
          .initial_transit_flow = 30.0,
      });
      check_profile(res.turbined, {30.0, 30.0, 30.0, 30.0, 30.0});
    }
  }
}

TEST_CASE("water travel time - lag across a stage boundary is exact")  // NOLINT
{
  // Two stages in one phase (one LP): the release of the last hour of
  // stage 1 arrives in the second hour of stage 2.
  const auto res = solve_travel({
      .release = {{0.0, 0.0, 80.0}, {0.0, 0.0, 0.0}},
      .travel_time = 2.0,
      .initial_transit_flow = 0.0,
  });
  check_profile(res.turbined, {0.0, 0.0, 0.0, 0.0, 80.0, 0.0});
  REQUIRE(res.transit.size() == 2);
  CHECK(res.transit[0] == doctest::Approx(80.0 * hm3_per_m3s_h));
  CHECK(res.transit[1] == doctest::Approx(0.0));
}

TEST_CASE("water travel time - non-uniform blocks use time overlap")  // NOLINT
{
  // Blocks [0,1] [1,2] [2,6] [6,8] h, τ = 2 h:
  //   b3 = [0,4] shifted → (100·1 + 0·1 + 50·2) / 4 = 50
  //   b4 = [4,6] shifted → 50·2 / 2 = 50
  const auto res = solve_travel({
      .release = {{100.0, 0.0, 50.0, 0.0}},
      .durations = {{1.0, 1.0, 4.0, 2.0}},
      .travel_time = 2.0,
      .initial_transit_flow = 0.0,
  });
  check_profile(res.turbined, {0.0, 0.0, 50.0, 50.0});
  // Mass: 100·1 + 50·4 = 300 (m³/s)·h released = 50·4 + 50·2 arrived.
  REQUIRE(res.transit.size() == 1);
  CHECK(res.transit[0] == doctest::Approx(0.0));
}

TEST_CASE("water travel time - blocks longer than tau")  // NOLINT
{
  // 4 h blocks, τ = 1 h: 3/4 of a block's release arrives in the same
  // block, 1/4 in the next one.
  const auto res = solve_travel({
      .release = {{40.0, 0.0, 0.0}},
      .durations = {{4.0, 4.0, 4.0}},
      .travel_time = 1.0,
      .initial_transit_flow = 0.0,
  });
  check_profile(res.turbined, {30.0, 10.0, 0.0});
}

TEST_CASE("water travel time - buffer mode conserves mass")  // NOLINT
{
  for (const int n : {1, 2, 4}) {
    INFO("buffers " << n);
    const TravelCase tc {
        .release = {{100.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0}},
        .travel_time = 2.0,
        .travel_mode = "buffer",
        .travel_buffers = n,
        .initial_transit_flow = 5.0,
    };
    const auto res = solve_travel(tc);
    REQUIRE(res.buffer.size() == 8);
    const double released = 100.0 * hm3_per_m3s_h;
    const double s0 = hm3_per_m3s_h * 2.0 * 5.0;  // n · k · Q0 = τ·Q0
    double arrived = 0.0;
    for (const double a : res.turbined) {
      CHECK(a >= -1e-9);
      arrived += a * hm3_per_m3s_h;
    }
    CHECK(released + s0
          == doctest::Approx(arrived + res.buffer.back()).epsilon(1e-9));
    // Attenuation: the wave is spread, never above the input peak.
    for (const double a : res.turbined) {
      CHECK(a <= 100.0 + 1e-9);
    }
  }

  SUBCASE("one buffer = implicit-Euler linear reservoir (hand solution)")
  {
    // k = 2 h, d = 1 h: S_t·1.5 = S_{t−1} + 0.0036·q_t, a_t = S_t/(0.0036·2)
    // ⇒ a_t = (a_{t−1}·2 + q_t) / 3:  q = (90, 0, 0) → a = 30, 20, 13.33.
    const auto res = solve_travel({
        .release = {{90.0, 0.0, 0.0}},
        .travel_time = 2.0,
        .travel_mode = "buffer",
        .initial_transit_flow = 0.0,
    });
    check_profile(res.turbined, {30.0, 20.0, 40.0 / 3.0});
  }
}

TEST_CASE(  // NOLINT
    "water travel time - buffers are StorageLP storages on every link")
{
  // Same hand solution as the single-buffer case above, for every link
  // kind: the buffer is a WaterTravelBufferLP (StorageLP), whose balance
  // plus the outflow law reproduce the implicit-Euler linear reservoir.
  for (const auto* const link : {"waterway", "turbine", "spill", "flow_right"})
  {
    INFO("link " << link);
    for (const int n : {1, 3}) {
      INFO("buffers " << n);
      const auto res = solve_travel({
          .release = {{90.0, 0.0, 0.0}},
          .travel_time = 2.0,
          .travel_mode = "buffer",
          .travel_buffers = n,
          .initial_transit_flow = 0.0,
          .link = link,
      });
      CHECK(res.buffer_storages == static_cast<std::size_t>(n));
      CHECK(res.buffer_cols_from_storage);
      if (n == 1) {
        check_profile(res.turbined, {30.0, 20.0, 40.0 / 3.0});
      }
      // mass: released 90 m³/s·h = arrived + still in the buffers
      double arrived = 0.0;
      for (const double a : res.arrival) {
        arrived += a;
      }
      REQUIRE(res.buffer.size() == 3);
      CHECK(90.0 * 0.0036
            == doctest::Approx((arrived * 0.0036) + res.buffer.back()));
    }
  }
}

TEST_CASE(  // NOLINT
    "water travel time - fmin_rule bounds the release, not the arrival")
{
  // The inflow rule (like `fmin`) is a release obligation at junction_a:
  // with a 2 h lag the arrival (= turbined flow at j_mid) is the release
  // shifted by two blocks, exactly as with `fmin = release`.  A rule on
  // the arrival would force 100 m³/s into block 1 instead.
  for (const bool by_rule : {false, true}) {
    CAPTURE(by_rule);
    const auto res = solve_travel({
        .release = {{100.0, 0.0, 20.0, 0.0, 0.0}},
        .travel_time = 2.0,
        .initial_transit_flow = 0.0,
        .release_by_fmin_rule = by_rule,
    });
    check_profile(res.arrival, {0.0, 0.0, 100.0, 0.0, 20.0});
    check_profile(res.turbined, {0.0, 0.0, 100.0, 0.0, 20.0});
  }
}

TEST_CASE("water travel time - lossfactor applies to the arrival")  // NOLINT
{
  const auto res = solve_travel({
      .release = {{100.0, 0.0, 0.0}},
      .travel_time = 1.0,
      .initial_transit_flow = 0.0,
      .lossfactor = 0.1,
  });
  check_profile(res.arrival, {0.0, 100.0, 0.0});
  check_profile(res.turbined, {0.0, 90.0, 0.0});
}

TEST_CASE("water travel time - mode none keeps the LP identical")  // NOLINT
{
  const TravelCase base {
      .release = {{100.0, 0.0, 20.0, 0.0}},
  };
  const auto ref = solve_travel(base);
  check_profile(ref.turbined, {100.0, 0.0, 20.0, 0.0});
  CHECK(ref.arrival.empty());

  auto same = [&](const TravelCase& tc)
  {
    const auto res = solve_travel(tc);
    CHECK(res.numrows == ref.numrows);
    CHECK(res.numcols == ref.numcols);
    CHECK(res.obj == doctest::Approx(ref.obj));
    check_profile(res.turbined, ref.turbined);
  };

  SUBCASE("travel_time = 0")
  {
    auto tc = base;
    tc.travel_time = 0.0;
    same(tc);
  }
  SUBCASE("travel_mode = none")
  {
    auto tc = base;
    tc.travel_time = 2.0;
    tc.travel_mode = "none";
    same(tc);
  }
  SUBCASE("global switch use_water_travel_time = false")
  {
    auto tc = base;
    tc.travel_time = 2.0;
    tc.use_water_travel_time = false;
    same(tc);
  }
  SUBCASE("the delay changes the LP")
  {
    auto tc = base;
    tc.travel_time = 2.0;
    const auto res = solve_travel(tc);
    CHECK(res.numcols > ref.numcols);
    check_profile(res.turbined, {0.0, 0.0, 100.0, 0.0});
  }
}

TEST_CASE(  // NOLINT
    "water travel time - every water link shares the routing")
{
  // The same release profile delayed on each kind of link: a Waterway,
  // the built-in outlet of a turbine, the spill of a full reservoir and
  // the return of a non-consumptive FlowRight.  WaterTravelRoute is
  // shared, so the downstream arrival must be identical.
  for (const auto* const link : {"waterway", "turbine", "spill", "flow_right"})
  {
    INFO("link " << link);

    {
      // integer lag across a stage boundary + initial in-transit water
      const auto res = solve_travel({
          .release = {{100.0, 0.0, 0.0}, {0.0, 50.0, 0.0}},
          .travel_time = 2.0,
          .initial_transit_flow = 10.0,
          .link = link,
      });
      check_profile(res.turbined, {10.0, 10.0, 100.0, 0.0, 0.0, 0.0});
      check_profile(res.arrival, res.turbined);
      REQUIRE(res.transit.size() == 2);
      CHECK(res.transit[0] == doctest::Approx(0.0));
      CHECK(res.transit[1] == doctest::Approx(50.0 * hm3_per_m3s_h));
    }
    {
      // fractional lag
      const auto res = solve_travel({
          .release = {{100.0, 0.0, 0.0, 0.0}},
          .travel_time = 1.5,
          .initial_transit_flow = 0.0,
          .link = link,
      });
      check_profile(res.turbined, {0.0, 50.0, 50.0, 0.0});
    }
    {
      // one linear-reservoir buffer (hand solution)
      const auto res = solve_travel({
          .release = {{90.0, 0.0, 0.0}},
          .travel_time = 2.0,
          .travel_mode = "buffer",
          .initial_transit_flow = 0.0,
          .link = link,
      });
      check_profile(res.turbined, {30.0, 20.0, 40.0 / 3.0});
      REQUIRE(res.buffer.size() == 3);
      // mass: 90 released = 30 + 20 + 13.33 arrived + 26.67 stored
      CHECK(res.buffer.back()
            == doctest::Approx((90.0 - 30.0 - 20.0 - (40.0 / 3.0))
                               * hm3_per_m3s_h));
    }
    {
      // no travel time / global switch off: LP identical to the plain link
      const TravelCase base {
          .release = {{100.0, 0.0, 20.0}},
          .link = link,
      };
      const auto ref = solve_travel(base);
      check_profile(ref.turbined, {100.0, 0.0, 20.0});
      CHECK(ref.arrival.empty());
      auto off = base;
      off.travel_time = 2.0;
      off.use_water_travel_time = false;
      const auto res = solve_travel(off);
      CHECK(res.numrows == ref.numrows);
      CHECK(res.numcols == ref.numcols);
      check_profile(res.turbined, ref.turbined);
    }
  }
}

TEST_CASE(  // NOLINT
    "water travel time - ignored under SDDP / cascade, applied in UC")
{
  for (const auto* const link : {"waterway", "turbine", "spill", "flow_right"})
  {
    INFO("link " << link);
    const TravelCase uc {
        .release = {{100.0, 0.0, 0.0}},
        .travel_time = 2.0,
        .link = link,
    };
    const auto applied = solve_travel(uc);
    check_profile(applied.turbined, {0.0, 0.0, 100.0});

    auto plain = uc;
    plain.travel_time.reset();
    const auto ref = solve_travel(plain);
    for (const auto method : {MethodType::sddp, MethodType::cascade}) {
      auto tc = uc;
      tc.method = method;
      const auto res = solve_travel(tc);
      CHECK(res.numrows == ref.numrows);
      CHECK(res.numcols == ref.numcols);
      CHECK(res.arrival.empty());
      check_profile(res.turbined, {100.0, 0.0, 0.0});
    }
  }
}

TEST_CASE(  // NOLINT
    "water travel time - typical-period stage lags in real hours "
    "(#1214)")
{
  // A typical 4 h period (period_hours = 4) of four blocks weighted 10 h
  // each (n = 10 repetitions): every block is 1 REAL hour, so τ = 2 h
  // shifts the release by two blocks, as on plain hourly blocks.  The
  // lag used to run on the 10 h weights: 80 % of the release arrived in
  // its own block and 20 % in the next.
  const std::vector<std::vector<double>> weighted {{10.0, 10.0, 10.0, 10.0}};
  const auto lag = solve_travel({
      .release = {{100.0, 0.0, 0.0, 0.0}},
      .durations = weighted,
      .travel_time = 2.0,
      .initial_transit_flow = 0.0,
      .period_hours = 4.0,
  });
  check_profile(lag.turbined, {0.0, 0.0, 100.0, 0.0});
  // Without period_hours the blocks are 10 real hours: 2 h of a 10 h
  // block arrives in the next one.
  const auto plain = solve_travel({
      .release = {{100.0, 0.0, 0.0, 0.0}},
      .durations = weighted,
      .travel_time = 2.0,
      .initial_transit_flow = 0.0,
  });
  check_profile(plain.turbined, {80.0, 20.0, 0.0, 0.0});

  // Buffer mode: the routing constant k = τ / n is in real hours too.
  // Legacy rules (`periodic_water_travel = false`): the period is routed
  // as a chronological sequence from the empty start, the hourly hand
  // solution a = 30, 20, 13.33 (see "buffer mode conserves mass").
  const auto buf = solve_travel({
      .release = {{90.0, 0.0, 0.0}},
      .durations = {{10.0, 10.0, 10.0}},
      .travel_time = 2.0,
      .travel_mode = "buffer",
      .initial_transit_flow = 0.0,
      .period_hours = 3.0,
      .periodic_water_travel = false,
  });
  check_profile(buf.turbined, {30.0, 20.0, 40.0 / 3.0});
  // `periodic_water_travel = true`: the buffer's periodic steady state,
  // s_b·(1 + 1/2) = s_{b−1 mod 3} + q_b, a_b = s_b / 2
  // ⇒ s = 1620/19, 1080/19, 720/19 ⇒ a = 810/19, 540/19, 360/19.
  const auto wrap = solve_travel({
      .release = {{90.0, 0.0, 0.0}},
      .durations = {{10.0, 10.0, 10.0}},
      .travel_time = 2.0,
      .travel_mode = "buffer",
      .initial_transit_flow = 0.0,
      .period_hours = 3.0,
      .periodic_water_travel = true,
  });
  check_profile(wrap.turbined, {810.0 / 19.0, 540.0 / 19.0, 360.0 / 19.0});
}

TEST_CASE(  // NOLINT
    "water travel time - ignored under SDDP / cascade warns at validation "
    "(#1214)")
{
  Planning p;
  p.simulation = {
      .block_array = {{.uid = Uid {1}, .duration = 1.0}},
      .stage_array = {{.uid = Uid {1}, .first_block = 0, .count_block = 1}},
      .scenario_array = {{.uid = Uid {1}}},
  };
  p.system.junction_array = {
      {.uid = Uid {1}, .name = "j1"},
      {.uid = Uid {2}, .name = "j2", .drain = true},
  };
  Waterway ww {
      .uid = Uid {1},
      .name = "w1",
      .junction_a = Uid {1},
      .junction_b = Uid {2},
  };
  ww.travel_time = 2.0;
  p.system.waterway_array = {ww};
  p.options.model_options.use_water_travel_time = true;
  const auto warned = [&](MethodType m)
  {
    p.options.method = m;
    const auto r = validate_planning(p);
    return std::ranges::any_of(
        r.warnings,
        [](const std::string& w)
        { return w.contains("use_water_travel_time is ignored"); });
  };
  CHECK(warned(MethodType::sddp));
  CHECK(warned(MethodType::cascade));
  CHECK_FALSE(warned(MethodType::monolithic));
  p.options.model_options.use_water_travel_time = false;
  CHECK_FALSE(warned(MethodType::sddp));
}

TEST_CASE("water travel time - bad link fields are rejected")  // NOLINT
{
  Turbine tur {
      .uid = Uid {1},
      .name = "t",
  };
  tur.travel_mode = "muskingum";
  CHECK(water_travel_error(tur).find("Turbine 't'") != std::string::npos);

  FlowRight fr {
      .uid = Uid {1},
      .name = "f",
  };
  fr.travel_buffers = 0;
  CHECK(water_travel_error(fr).find("travel_buffers") != std::string::npos);

  Reservoir rsv {
      .uid = Uid {1},
      .name = "r",
  };
  rsv.spill_travel_time = -2.0;
  CHECK(water_travel_error("Reservoir 'r' spill", rsv.spill_water_travel())
            .find("travel_time")
        != std::string::npos);

  for (const auto* const link : {"turbine", "spill", "flow_right"}) {
    INFO("link " << link);
    CHECK_THROWS_AS(std::ignore = solve_travel({
                        .travel_time = 2.0,
                        .travel_mode = "muskingum",
                        .link = link,
                    }),
                    std::invalid_argument);
  }
}

TEST_CASE("water travel time - bad input is rejected")  // NOLINT
{
  Waterway w {
      .uid = Uid {1},
      .name = "w",
      .junction_a = Uid {1},
  };
  CHECK(water_travel_error(w).empty());

  SUBCASE("unknown travel_mode")
  {
    w.travel_mode = "muskingum";
    CHECK(water_travel_error(w).find("travel_mode") != std::string::npos);
  }
  SUBCASE("negative travel_time")
  {
    w.travel_time = -1.0;
    CHECK(water_travel_error(w).find("travel_time") != std::string::npos);
  }
  SUBCASE("too many buffers")
  {
    w.travel_buffers = max_water_travel_buffers + 1;
    CHECK(water_travel_error(w).find("travel_buffers") != std::string::npos);
  }
  SUBCASE("negative initial_transit_flow")
  {
    w.initial_transit_flow = -3.0;
    CHECK(water_travel_error(w).find("initial_transit_flow")
          != std::string::npos);
  }
  SUBCASE("buffer without travel_time")
  {
    w.travel_mode = "buffer";
    CHECK(water_travel_error(w).find("buffer") != std::string::npos);
  }
  SUBCASE("the LP build refuses an invalid waterway")
  {
    CHECK_THROWS_AS(std::ignore = solve_travel({
                        .travel_time = 2.0,
                        .travel_mode = "muskingum",
                    }),
                    std::invalid_argument);
  }
  SUBCASE("unset mode resolves from travel_time")
  {
    CHECK(w.travel_mode_enum() == WaterTravelMode::none);
    w.travel_time = 1.0;
    CHECK(w.travel_mode_enum() == WaterTravelMode::lag);
    w.travel_mode = "buffer";
    CHECK(w.travel_mode_enum() == WaterTravelMode::buffer);
  }
}

// ── periodic stages (typical day / week): the delay wraps ───────────────

namespace
{

/// Rotated hourly release of a periodic day: a_b = (1 − f)·q_{b−n} +
/// f·q_{b−n−1} (indices mod N) for τ = n + f.
[[nodiscard]] std::vector<double> rotated(const std::vector<double>& q,
                                          double tau)
{
  const auto nb = static_cast<long>(q.size());
  const auto n = static_cast<long>(std::floor(tau));
  const double f = tau - static_cast<double>(n);
  const auto at = [&](long i)
  { return q[static_cast<std::size_t>(((i % nb) + nb) % nb)]; };
  std::vector<double> a(q.size());
  for (long b = 0; b < nb; ++b) {
    a[static_cast<std::size_t>(b)] =
        ((1.0 - f) * at(b - n)) + (f * at(b - n - 1));
  }
  return a;
}

[[nodiscard]] std::vector<double> day_profile()
{
  // 24 hourly releases with a morning and an evening peak [m³/s].
  return {
      10.0,  10.0,  10.0,  10.0,  20.0,  60.0, 120.0, 150.0,
      150.0, 100.0, 80.0,  60.0,  50.0,  50.0, 60.0,  80.0,
      120.0, 180.0, 200.0, 200.0, 150.0, 80.0, 40.0,  20.0,
  };
}

[[nodiscard]] double sum_of(const std::vector<double>& v)
{
  return std::accumulate(v.begin(), v.end(), 0.0);
}

}  // namespace

TEST_CASE(  // NOLINT
    "water travel time - periodic day wraps the lag (tau = 2.5 h)")
{
  // 2-junction cascade, one periodic stage of 24 hourly blocks, τ = 2.5 h:
  // the arrival of hour b is ½ q_{b−2} + ½ q_{b−3} modulo 24 — the
  // release of hours 22-23 arrives in hours 0-1 of the same typical day.
  const auto q = day_profile();
  for (const auto method : {MethodType::monolithic, MethodType::sddp}) {
    INFO("method " << static_cast<int>(method));
    const auto res = solve_travel({
        .release = {q},
        .travel_time = 2.5,
        .initial_transit_flow = 999.0,  // ignored: no stage-start history
        .method = method,
        .periodic = {true},
        .periodic_water_travel = true,
    });
    check_profile(res.arrival, rotated(q, 2.5));
    check_profile(res.turbined, res.arrival);
    // Mass per period: arrived == released.
    CHECK(sum_of(res.arrival) == doctest::Approx(sum_of(q)));
    // Steady in-transit volume at the period boundary (output only):
    // the release of the last 2.5 h.
    REQUIRE(res.transit.size() == 1);
    CHECK(res.transit[0]
          == doctest::Approx(hm3_per_m3s_h * (q[23] + q[22] + (0.5 * q[21]))));
  }
}

TEST_CASE(  // NOLINT
    "water travel time - periodic day, integer and fractional tau")
{
  const auto q = day_profile();
  for (const double tau : {1.0, 3.0, 0.5, 1.25, 6.75}) {
    CAPTURE(tau);
    const auto res = solve_travel({
        .release = {q},
        .travel_time = tau,
        .method = MethodType::sddp,
        .periodic = {true},
        .periodic_water_travel = true,
    });
    check_profile(res.arrival, rotated(q, tau));
    CHECK(sum_of(res.arrival) == doctest::Approx(sum_of(q)));
  }
}

TEST_CASE(  // NOLINT
    "water travel time - tau longer than the period is folded")
{
  // Decision: τ ≥ P is accepted and folded modulo the period (one
  // warning per link).  For the periodic regime this is exact: the
  // steady arrival only sees τ mod P.  The in-transit output X grows by
  // the whole periods still on the way (0.0036 · Σ q · 1 h per period).
  const std::vector<double> q {100.0, 0.0, 40.0, 20.0};
  const auto short_tau = solve_travel({
      .release = {q},
      .travel_time = 1.5,
      .method = MethodType::sddp,
      .periodic = {true},
      .periodic_water_travel = true,
  });
  check_profile(short_tau.arrival, rotated(q, 1.5));
  for (const double extra : {4.0, 8.0}) {
    CAPTURE(extra);
    const auto folded = solve_travel({
        .release = {q},
        .travel_time = 1.5 + extra,
        .method = MethodType::sddp,
        .periodic = {true},
        .periodic_water_travel = true,
    });
    check_profile(folded.arrival, short_tau.arrival);
    REQUIRE(folded.transit.size() == 1);
    REQUIRE(short_tau.transit.size() == 1);
    CHECK(folded.transit[0]
          == doctest::Approx(short_tau.transit[0]
                             + (hm3_per_m3s_h * sum_of(q) * extra / 4.0)));
  }
  // τ = P exactly: the arrival is the release itself.
  const auto whole = solve_travel({
      .release = {q},
      .travel_time = 4.0,
      .method = MethodType::sddp,
      .periodic = {true},
      .periodic_water_travel = true,
  });
  check_profile(whole.arrival, q);
}

TEST_CASE(  // NOLINT
    "water travel time - periodic stage under SDDP / cascade gets rows")
{
  // A periodic stage is routed under every method, on every kind of
  // link; a non-periodic (load-duration) stage of SDDP / cascade is not.
  const std::vector<double> q {100.0, 0.0, 0.0, 30.0};
  for (const auto* const link : {"waterway", "turbine", "spill", "flow_right"})
  {
    INFO("link " << link);
    for (const auto method : {MethodType::sddp, MethodType::cascade}) {
      INFO("method " << static_cast<int>(method));
      const TravelCase plain {
          .release = {q},
          .link = link,
          .method = method,
          .periodic = {true},
          .periodic_water_travel = true,
      };
      const auto ref = solve_travel(plain);

      auto tc = plain;
      tc.travel_time = 2.0;
      const auto res = solve_travel(tc);
      CHECK(res.numrows > ref.numrows);
      CHECK(res.numcols > ref.numcols);
      check_profile(res.arrival, {0.0, 30.0, 100.0, 0.0});
      check_profile(res.turbined, {0.0, 30.0, 100.0, 0.0});

      // Non-periodic stage: instantaneous, LP identical to the plain one.
      auto plain_ld = plain;
      plain_ld.periodic = {false};
      const auto ref_ld = solve_travel(plain_ld);
      auto load_duration = tc;
      load_duration.periodic = {false};
      const auto ld = solve_travel(load_duration);
      CHECK(ld.arrival.empty());
      CHECK(ld.numrows == ref_ld.numrows);
      CHECK(ld.numcols == ref_ld.numcols);
      check_profile(ld.turbined, q);
    }
  }
}

TEST_CASE(  // NOLINT
    "water travel time - periodic_water_travel is off by default (legacy "
    "rules)")
{
  const std::vector<double> q {100.0, 0.0, 0.0, 0.0};
  // SDDP: no routing at all, LP identical to the instantaneous link.
  const auto ref = solve_travel({
      .release = {q},
      .method = MethodType::sddp,
      .periodic = {true},
  });
  // Unset (the default) and an explicit false are the same.
  for (const auto opt : {std::optional<bool> {}, std::optional<bool> {false}}) {
    const auto off = solve_travel({
        .release = {q},
        .travel_time = 2.0,
        .method = MethodType::sddp,
        .periodic = {true},
        .periodic_water_travel = opt,
    });
    CHECK(off.arrival.empty());
    CHECK(off.numrows == ref.numrows);
    CHECK(off.numcols == ref.numcols);
    check_profile(off.turbined, q);
  }

  // Monolithic: the chronological chain from initial_transit_flow
  // (10 m³/s in transit at the start), not the wrap.
  const auto legacy = solve_travel({
      .release = {q},
      .travel_time = 2.0,
      .initial_transit_flow = 10.0,
      .periodic = {true},
  });
  check_profile(legacy.turbined, {10.0, 10.0, 100.0, 0.0});
  const auto wrap = solve_travel({
      .release = {q},
      .travel_time = 2.0,
      .initial_transit_flow = 10.0,
      .periodic = {true},
      .periodic_water_travel = true,
  });
  check_profile(wrap.turbined, {0.0, 0.0, 100.0, 0.0});
}

TEST_CASE(  // NOLINT
    "water travel time - periodic buffers conserve mass per period")
{
  const auto q = day_profile();
  for (const int n : {1, 2, 4}) {
    CAPTURE(n);
    for (const auto* const link :
         {"waterway", "turbine", "spill", "flow_right"})
    {
      INFO("link " << link);
      const auto res = solve_travel({
          .release = {q},
          .travel_time = 3.0,
          .travel_mode = "buffer",
          .travel_buffers = n,
          .link = link,
          .method = MethodType::sddp,
          .periodic = {true},
          .periodic_water_travel = true,
      });
      REQUIRE(res.arrival.size() == q.size());
      CHECK(res.buffer_storages == 0);  // stage-local levels, no StorageLP
      CHECK(sum_of(res.arrival) == doctest::Approx(sum_of(q)));
      for (const double a : res.arrival) {
        CHECK(a >= -1e-9);
        CHECK(a <= 200.0 + 1e-9);  // attenuated, never above the peak
      }
      // Periodic: the buffers hold water at every block boundary.
      for (const double v : res.buffer) {
        CHECK(v > 0.0);
      }
    }
  }
  // Steady release: the periodic steady state is arrival = release.
  const auto flat = solve_travel({
      .release = {std::vector<double>(24, 30.0)},
      .travel_time = 2.5,
      .travel_mode = "buffer",
      .travel_buffers = 2,
      .method = MethodType::sddp,
      .periodic = {true},
      .periodic_water_travel = true,
  });
  check_profile(flat.arrival, std::vector<double>(24, 30.0));
  // Σ_i S_i = 0.0036 · τ · 30 (k = τ/n each, n buffers).
  for (const double v : flat.buffer) {
    CHECK(v == doctest::Approx(hm3_per_m3s_h * 2.5 * 30.0));
  }
}

TEST_CASE(  // NOLINT
    "water travel time - chronological stage after a periodic one "
    "(monolithic)")
{
  // Stage 1 periodic (wrap, τ = 1 h): a = q_{b−1 mod 4} = 50, 0, 0, 50.
  // Its steady transit X = 0.0036 · 50 hm³ is the incoming transit of
  // the chronological stage 2: 50 m³/s arrive in its first hour.
  const auto res = solve_travel({
      .release = {{0.0, 0.0, 50.0, 50.0}, {0.0, 0.0, 0.0}},
      .travel_time = 1.0,
      .initial_transit_flow = 999.0,  // unused: stage 1 is periodic
      .periodic = {true, false},
      .periodic_water_travel = true,
  });
  check_profile(res.arrival, {50.0, 0.0, 0.0, 50.0, 50.0, 0.0, 0.0});
  REQUIRE(res.transit.size() == 2);
  CHECK(res.transit[0] == doctest::Approx(hm3_per_m3s_h * 50.0));
  CHECK(res.transit[1] == doctest::Approx(0.0));
}

TEST_CASE(  // NOLINT
    "water travel time - no validation warning with periodic stages")
{
  Planning p;
  p.simulation = {
      .block_array = {{.uid = Uid {1}, .duration = 1.0}},
      .stage_array =
          {
              {
                  .uid = Uid {1},
                  .first_block = 0,
                  .count_block = 1,
                  .periodic = true,
              },
          },
      .scenario_array = {{.uid = Uid {1}}},
  };
  p.system.junction_array = {
      {.uid = Uid {1}, .name = "j1"},
      {.uid = Uid {2}, .name = "j2", .drain = true},
  };
  Waterway ww {
      .uid = Uid {1},
      .name = "w1",
      .junction_a = Uid {1},
      .junction_b = Uid {2},
  };
  ww.travel_time = 2.0;
  p.system.waterway_array = {ww};
  p.options.model_options.use_water_travel_time = true;
  p.options.method = MethodType::sddp;
  const auto warned = [&]
  {
    const auto r = validate_planning(p);
    return std::ranges::any_of(
        r.warnings,
        [](const std::string& w)
        { return w.contains("use_water_travel_time is ignored"); });
  };
  CHECK(warned());  // periodic_water_travel is off by default
  p.options.model_options.periodic_water_travel = true;
  CHECK_FALSE(warned());
}
