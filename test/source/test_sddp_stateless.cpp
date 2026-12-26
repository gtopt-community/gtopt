// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_stateless.cpp
 * @brief     SDDP without state variables: one simulation pass, no training
 * @date      2026-12-10
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Without a state link the phases do not interact: every Benders cut is a
 * constant and the optimum is the sum of the phase optima.  With
 * `stateless_mode = auto` (default) SDDP skips the training and solves
 * every (scene, phase) once in the simulation pass (LB = UB, gap 0,
 * converged) when the backward sees the forward's own distribution;
 * `stateless_mode = train` iterates and stops at the exact zero gap,
 * `stationary` iterates under the configured rules only.
 */

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/monolithic_method.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_convergence_check.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>

#include "json_parse_helpers.hpp"
#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "test_paths.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr int kStatelessPhases = 3;
/// Per phase: 4 h x (25 MW x 5 + 75 MW x 50) $/MWh = 15 500 $.
constexpr double kStatelessPhaseCost = 15'500.0;
constexpr double kStatelessTotalCost = kStatelessPhases * kStatelessPhaseCost;
/// Ring size of the log captures: a cascade logs well over the default
/// 256 lines, which would evict the early lines a test looks for.
constexpr std::size_t kStatelessLogLines = 50'000;
constexpr std::string_view kGapStopLine = "no state variables and LB = UB";
constexpr std::string_view kStatelessLine =
    "SDDP: no state variables — the phases are independent; solved once in "
    "simulation mode (training skipped)";

/// 3 phases x 4 one-hour blocks, a 100 MW load served by a cheap 25 MW
/// unit and a 50 $/MWh thermal unit: no storage, no state variable.
constexpr std::string_view kStatelessJson = R"({
  "options": {
    "output_format": "csv",
    "output_compression": "uncompressed",
    "model_options": {
      "use_single_bus": true,
      "scale_objective": 1.0,
      "demand_fail_cost": 1000.0
    }
  },
  "simulation": {
    "block_array": [
      {"uid": 1, "duration": 1}, {"uid": 2, "duration": 1},
      {"uid": 3, "duration": 1}, {"uid": 4, "duration": 1},
      {"uid": 5, "duration": 1}, {"uid": 6, "duration": 1},
      {"uid": 7, "duration": 1}, {"uid": 8, "duration": 1},
      {"uid": 9, "duration": 1}, {"uid": 10, "duration": 1},
      {"uid": 11, "duration": 1}, {"uid": 12, "duration": 1}
    ],
    "stage_array": [
      {"uid": 1, "first_block": 0, "count_block": 4},
      {"uid": 2, "first_block": 4, "count_block": 4},
      {"uid": 3, "first_block": 8, "count_block": 4}
    ],
    "scenario_array": [{"uid": 1}],
    "phase_array": [
      {"uid": 1, "first_stage": 0, "count_stage": 1},
      {"uid": 2, "first_stage": 1, "count_stage": 1},
      {"uid": 3, "first_stage": 2, "count_stage": 1}
    ]
  },
  "system": {
    "name": "sddp_stateless_3phase",
    "bus_array": [{"uid": 1, "name": "bus1"}],
    "generator_array": [
      {"uid": 1, "name": "cheap_gen", "bus": 1, "gcost": 5.0,
       "capacity": 25.0},
      {"uid": 2, "name": "thermal_gen", "bus": 1, "gcost": 50.0,
       "capacity": 500.0}
    ],
    "demand_array": [
      {"uid": 1, "name": "load1", "bus": 1, "capacity": 100.0}
    ]
  }
})";

/// The planning of `kStatelessJson`; `num_scenes` scenes of equal
/// probability, each its own scenario; `thermal_pmin` > 100 makes every
/// phase infeasible.
[[nodiscard]] Planning make_stateless_planning(int num_scenes = 1,
                                               double thermal_pmin = 0.0)
{
  auto planning = test_json::planning_from_json(kStatelessJson);
  if (num_scenes > 1) {
    auto& sim = planning.simulation;
    sim.scenario_array.clear();
    sim.scene_array.clear();
    for (int s = 0; s < num_scenes; ++s) {
      sim.scenario_array.push_back({
          .uid = Uid {s + 1},
          .name = {},
          .active = {},
          .probability_factor = 1.0 / num_scenes,
      });
      sim.scene_array.push_back({
          .uid = Uid {s + 1},
          .name = std::format("scene{}", s + 1),
          .active = true,
          .first_scenario = static_cast<Size>(s),
          .count_scenario = 1,
      });
    }
  }
  if (thermal_pmin > 0.0) {
    planning.system.generator_array[1].pmin = thermal_pmin;
  }
  return planning;
}

/// Number of captured messages that contain @p needle.
[[nodiscard]] std::ptrdiff_t stateless_count_lines(const test::LogCapture& logs,
                                                   std::string_view needle)
{
  return std::ranges::count_if(logs.messages(),
                               [needle](const std::string& m)
                               { return m.contains(needle); });
}

[[nodiscard]] SDDPOptions stateless_opts(StatelessMode mode)
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 20;
  opts.convergence_tol = 1e-6;
  opts.enable_api = false;
  opts.stateless_mode = mode;
  return opts;
}

/// Sum of the phase objectives of scene 0 solved by the monolithic method.
[[nodiscard]] double stateless_monolithic_cost(Planning planning)
{
  PlanningLP plp(std::move(planning));
  MonolithicMethod solver;
  auto res = solver.solve(plp, {});
  REQUIRE(res.has_value());
  double total = 0.0;
  for (int p = 0; p < kStatelessPhases; ++p) {
    total += plp.system(SceneIndex {0}, PhaseIndex {p})
                 .linear_interface()
                 .get_obj_value();
  }
  return total;
}

}  // namespace

TEST_CASE("SDDP stateless - one simulation pass, no training")  // NOLINT
{
  const double mono = stateless_monolithic_cost(make_stateless_planning());
  REQUIRE(mono == doctest::Approx(kStatelessTotalCost));

  PlanningLP plp(make_stateless_planning());
  SDDPMethod sddp(plp, stateless_opts(StatelessMode::automatic));
  std::atomic<int> solves {0};
  sddp.set_forward_solved_observer([&solves](SceneIndex, PhaseIndex)
                                   { solves.fetch_add(1); });

  test::LogCapture logs {kStatelessLogLines};
  auto results = sddp.solve();
  REQUIRE(results.has_value());

  CHECK(sddp.stateless_single_pass());
  // Every phase once, then the phases with a successor once more with
  // their constant future cost: 2N - 1 solves, no training.
  CHECK(solves.load() == (2 * kStatelessPhases) - 1);
  REQUIRE(results->size() == 1);
  const auto& r = results->front();
  CHECK(r.upper_bound == doctest::Approx(mono));
  CHECK(r.lower_bound == doctest::Approx(mono));
  CHECK(r.gap == doctest::Approx(0.0));
  CHECK(r.converged);
  CHECK(r.cuts_added == 0);
  CHECK(sddp.num_stored_cuts() == 0);
  CHECK(stateless_count_lines(logs, kStatelessLine) == 1);
  // The phase solutions are those of a trained run: the first phase's
  // objective carries the future cost (the solution file's objective).
  CHECK(plp.system(SceneIndex {0}, PhaseIndex {0})
            .linear_interface()
            .get_obj_value()
        == doctest::Approx(kStatelessTotalCost));
}

TEST_CASE(  // NOLINT
    "SDDP stateless - phase objectives equal those of a trained run")
{
  // Every phase's objective (own cost + α) after the single pass equals
  // the trained run's: phase p reports Σ_{q>=p} of the phase costs.
  PlanningLP single(make_stateless_planning());
  SDDPMethod sddp_single(single, stateless_opts(StatelessMode::automatic));
  REQUIRE(sddp_single.solve().has_value());
  REQUIRE(sddp_single.stateless_single_pass());

  PlanningLP trained(make_stateless_planning());
  SDDPMethod sddp_trained(trained, stateless_opts(StatelessMode::stationary));
  REQUIRE(sddp_trained.solve().has_value());

  for (int p = 0; p < kStatelessPhases; ++p) {
    CAPTURE(p);
    const auto obj_of = [p](const PlanningLP& plp)
    {
      return plp.system(SceneIndex {0}, PhaseIndex {p})
          .linear_interface()
          .get_obj_value();
    };
    CHECK(obj_of(single) == doctest::Approx(obj_of(trained)));
    CHECK(obj_of(single)
          == doctest::Approx((kStatelessPhases - p) * kStatelessPhaseCost));
  }
}

TEST_CASE(  // NOLINT
    "SDDP stateless - stateless_mode = train stops at the exact zero gap")
{
  // Train mode iterates, but with no state link and no loaded cut the
  // cuts are constants: iteration 1 (alpha pinned at 0) has a gap, the
  // first cuts close it exactly at iteration 2, which stops the run
  // although the stationary window (4 + 1 iterations) is not full.
  PlanningLP plp(make_stateless_planning());
  SDDPMethod sddp(plp, stateless_opts(StatelessMode::train));
  std::atomic<int> solves {0};
  sddp.set_forward_solved_observer([&solves](SceneIndex, PhaseIndex)
                                   { solves.fetch_add(1); });

  test::LogCapture logs {kStatelessLogLines};
  auto results = sddp.solve();
  REQUIRE(results.has_value());

  CHECK_FALSE(sddp.stateless_single_pass());
  CHECK(stateless_count_lines(logs, kStatelessLine) == 0);
  CHECK(stateless_count_lines(logs, kGapStopLine) == 1);
  // 2 training iterations + the simulation pass.
  REQUIRE(results->size() == 3);
  CHECK_FALSE(results->at(0).converged);
  CHECK(results->at(0).gap > 0.5);
  CHECK(results->at(1).converged);
  CHECK(results->at(1).gap == doctest::Approx(0.0));
  // Forward solves: 3 per training iteration + 3 in the simulation.
  CHECK(solves.load() == 3 * kStatelessPhases);
  CHECK(sddp.num_stored_cuts() > 0);
  const auto& last = results->back();
  CHECK(last.converged);
  CHECK(last.upper_bound == doctest::Approx(kStatelessTotalCost));
  CHECK(last.lower_bound == doctest::Approx(kStatelessTotalCost));
}

TEST_CASE(  // NOLINT
    "SDDP stateless - a stateful case keeps the stationary window")
{
  // The exact-gap stop applies only without state links: the hydro case
  // still needs stationary_window + 1 training iterations.
  PlanningLP plp(make_3phase_hydro_planning());
  auto opts = stateless_opts(StatelessMode::train);
  opts.max_iterations = 50;
  SDDPMethod sddp(plp, opts);
  test::LogCapture logs {kStatelessLogLines};
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  CHECK(stateless_count_lines(logs, kGapStopLine) == 0);
  // Training iterations (all but the simulation pass entry).
  const auto training = std::ssize(*results) - 1;
  CHECK(training >= opts.stationary_window + 1);
}

TEST_CASE("evaluate_convergence_check - stateless exact gap")  // NOLINT
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.min_iterations = 1;
  SDDPIterationResult ir {
      .iteration_index = IterationIndex {1},
      .lower_bound = 279'000.0,
      .upper_bound = 279'000.0,
      .gap = 0.0,
  };
  const auto check_of = [&](bool stateless)
  {
    return evaluate_convergence_check(ir,
                                      IterationIndex {1},
                                      IterationIndex {0},
                                      opts,
                                      /*own_iterations=*/1,
                                      /*first_cut_iteration=*/1,
                                      /*seeded_iterations=*/0,
                                      stateless);
  };
  CHECK(opts.stationarity_enabled());
  CHECK(check_of(true).converged());
  CHECK(check_of(true).stateless_gap_ok);
  // With states the window is not full: no stop.
  CHECK_FALSE(check_of(false).converged());
  // A non-zero gap does not stop a stateless run either.
  ir.gap = 1e-6;
  ir.lower_bound = 279'000.0 * (1.0 - 1e-6);
  CHECK_FALSE(check_of(true).converged());
}

TEST_CASE("SDDP stateless - a case with a state still trains")  // NOLINT
{
  PlanningLP plp(make_3phase_hydro_planning());
  SDDPMethod sddp(plp, stateless_opts(StatelessMode::automatic));
  test::LogCapture logs {kStatelessLogLines};
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  CHECK_FALSE(sddp.stateless_single_pass());
  CHECK(stateless_count_lines(logs, kStatelessLine) == 0);
  CHECK(results->size() >= 3);
  CHECK(sddp.num_stored_cuts() > 0);
}

TEST_CASE("SDDP stateless - a fixed state still trains")  // NOLINT
{
  // The reservoir volume is fixed (emin = emax = eini): the state link
  // exists, so the run is not provably stateless and trains.
  auto planning = make_3phase_hydro_planning();
  auto& rsv = planning.system.reservoir_array.front();
  rsv.emin = 250.0;
  rsv.emax = 250.0;
  rsv.eini = 250.0;
  PlanningLP plp(std::move(planning));
  SDDPMethod sddp(plp, stateless_opts(StatelessMode::automatic));
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  CHECK_FALSE(sddp.stateless_single_pass());
  CHECK(results->size() >= 2);
}

namespace
{

/// A battery that carries its state of charge across phases
/// (`daily_cycle = false`, `use_state_variable = true`): a state link.
constexpr std::string_view kStatelessBatterySystemJson = R"({
  "name": "stateless_bess",
  "battery_array": [
    {"uid": 1, "name": "bess1", "bus": 1,
     "input_efficiency": 0.95, "output_efficiency": 0.95,
     "emin": 0.0, "emax": 40.0, "capacity": 40.0, "eini": 20.0,
     "pmax_charge": 10.0, "pmax_discharge": 10.0,
     "daily_cycle": false, "use_state_variable": true}
  ]
})";

[[nodiscard]] Planning stateless_with_battery(bool carries_state)
{
  auto planning = make_stateless_planning();
  planning.system.battery_array =
      test_json::system_from_json(kStatelessBatterySystemJson).battery_array;
  if (!carries_state) {
    // The class default: a daily cycle, closed inside each phase.
    planning.system.battery_array.front().daily_cycle = OptBool {};
    planning.system.battery_array.front().use_state_variable = OptBool {};
  }
  return planning;
}

[[nodiscard]] Planning stateless_read_case(const std::filesystem::path& path)
{
  std::ifstream in(path);
  REQUIRE(in.good());
  const std::string json {std::istreambuf_iterator<char> {in},
                          std::istreambuf_iterator<char> {}};
  return test_json::planning_from_json(json);
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDP stateless - every inter-phase coupling keeps the training")
{
  // The single pass needs NO state link: the links are the structure the
  // forward pass propagates trial values through, and every inter-phase
  // coupling of an SDDP phase LP goes through one (storage level,
  // installed capacity, carried rights / pools).
  SUBCASE("reservoir volume")
  {
    PlanningLP plp(make_3phase_hydro_planning());
    SDDPMethod sddp(plp, stateless_opts(StatelessMode::automatic));
    REQUIRE(sddp.solve().has_value());
    CHECK_FALSE(sddp.stateless_single_pass());
  }
  SUBCASE("battery state of charge carried across phases")
  {
    PlanningLP plp(stateless_with_battery(/*carries_state=*/true));
    SDDPMethod sddp(plp, stateless_opts(StatelessMode::automatic));
    test::LogCapture logs {kStatelessLogLines};
    REQUIRE(sddp.solve().has_value());
    CHECK_FALSE(sddp.stateless_single_pass());
    CHECK(stateless_count_lines(logs, kGapStopLine) == 0);
  }
  SUBCASE("capacity expansion (installed capacity carried)")
  {
    PlanningLP plp(make_5phase_expansion_planning());
    SDDPMethod sddp(plp, stateless_opts(StatelessMode::automatic));
    test::LogCapture logs {kStatelessLogLines};
    REQUIRE(sddp.solve().has_value());
    CHECK_FALSE(sddp.stateless_single_pass());
    CHECK(stateless_count_lines(logs, kGapStopLine) == 0);
  }
}

TEST_CASE(  // NOLINT
    "SDDP stateless - a daily-cycle battery closes inside each phase")
{
  // The class default (`daily_cycle`): the level closes inside the phase,
  // nothing is carried, so the phases are independent and the single
  // pass gives the trained run's bounds.
  PlanningLP single(stateless_with_battery(/*carries_state=*/false));
  SDDPMethod sddp_single(single, stateless_opts(StatelessMode::automatic));
  auto res_single = sddp_single.solve();
  REQUIRE(res_single.has_value());
  CHECK(sddp_single.stateless_single_pass());

  PlanningLP trained(stateless_with_battery(/*carries_state=*/false));
  SDDPMethod sddp_trained(trained, stateless_opts(StatelessMode::stationary));
  auto res_trained = sddp_trained.solve();
  REQUIRE(res_trained.has_value());
  CHECK(res_single->back().upper_bound
        == doctest::Approx(res_trained->back().upper_bound));
}

TEST_CASE(  // NOLINT
    "SDDP stateless - water travel time is not built under SDDP")
{
  // cases/water_travel_time/travel_lag_sddp.json: under SDDP travel
  // times are built only on periodic stages (resolve_water_travel_mode);
  // these one-hour stages are not periodic,
  // so the phases carry nothing and the run is the instantaneous
  // dispatch of travel_off: 21000 USD, reported by the first phase's
  // objective (the solution file's obj_value).
  for (const auto* name : {"travel_lag_sddp.json", "travel_buffer_sddp.json"}) {
    CAPTURE(name);
    PlanningLP plp(
        stateless_read_case(std::filesystem::path {GTOPT_TEST_CASES_DIR}
                            / "water_travel_time" / name));
    SDDPMethod sddp(plp, stateless_opts(StatelessMode::automatic));
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    CHECK(sddp.stateless_single_pass());
    CHECK(results->back().upper_bound == doctest::Approx(21'000.0));
    CHECK(plp.system(SceneIndex {0}, PhaseIndex {0})
              .linear_interface()
              .get_obj_value()
          == doctest::Approx(21'000.0));
  }
}

TEST_CASE("SDDP stateless - two scenes, cells solved once each")  // NOLINT
{
  PlanningLP plp(make_stateless_planning(/*num_scenes=*/2));
  SDDPMethod sddp(plp, stateless_opts(StatelessMode::automatic));
  std::atomic<int> solves {0};
  sddp.set_forward_solved_observer([&solves](SceneIndex, PhaseIndex)
                                   { solves.fetch_add(1); });
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  CHECK(sddp.stateless_single_pass());
  CHECK(solves.load() == 2 * ((2 * kStatelessPhases) - 1));
  REQUIRE(results->size() == 1);
  const auto& r = results->front();
  // Probability 1/2 per scene is folded into each scene's costs.
  CHECK(r.upper_bound == doctest::Approx(kStatelessTotalCost));
  CHECK(r.lower_bound == doctest::Approx(kStatelessTotalCost));
  REQUIRE(r.scene_upper_bounds.size() == 2);
  CHECK(r.scene_upper_bounds[0] == doctest::Approx(kStatelessTotalCost / 2));
  CHECK(r.scene_lower_bounds[1] == doctest::Approx(kStatelessTotalCost / 2));
  CHECK(r.converged);
}

TEST_CASE("SDDP stateless - explicit apertures keep the training")  // NOLINT
{
  // An explicit aperture set prices the later phases on the backward
  // distribution, which the single pass would not see: train.
  PlanningLP plp(make_stateless_planning());
  auto opts = stateless_opts(StatelessMode::automatic);
  opts.apertures = std::vector<Uid> {Uid {1}};
  SDDPMethod sddp(plp, opts);
  test::LogCapture logs {kStatelessLogLines};
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  CHECK_FALSE(sddp.stateless_single_pass());
  CHECK(stateless_count_lines(logs, kStatelessLine) == 0);
  REQUIRE(results->size() >= 2);
  CHECK(results->back().upper_bound == doctest::Approx(kStatelessTotalCost));
  CHECK(results->back().lower_bound == doctest::Approx(kStatelessTotalCost));
}

TEST_CASE(  // NOLINT
    "SDDP stateless - the single pass needs the forward's distribution")
{
  // Every option that makes the backward price the later phases on
  // another distribution than the forward path keeps the training.
  SUBCASE("resampled forward")
  {
    PlanningLP plp(make_stateless_planning());
    auto opts = stateless_opts(StatelessMode::automatic);
    opts.forward_sampling = ForwardSamplingMode::resampled;
    SDDPMethod sddp(plp, opts);
    REQUIRE(sddp.solve().has_value());
    CHECK_FALSE(sddp.stateless_single_pass());
  }
  SUBCASE("num_apertures selection")
  {
    PlanningLP plp(make_stateless_planning());
    auto opts = stateless_opts(StatelessMode::automatic);
    opts.num_apertures = 1;
    SDDPMethod sddp(plp, opts);
    REQUIRE(sddp.solve().has_value());
    CHECK_FALSE(sddp.stateless_single_pass());
  }
  SUBCASE("cut sharing across two scenes")
  {
    PlanningLP plp(make_stateless_planning(/*num_scenes=*/2));
    auto opts = stateless_opts(StatelessMode::automatic);
    opts.cut_sharing = CutSharingMode::multicut;
    SDDPMethod sddp(plp, opts);
    REQUIRE(sddp.solve().has_value());
    CHECK_FALSE(sddp.stateless_single_pass());
  }
  SUBCASE("apertures disabled: single pass")
  {
    PlanningLP plp(make_stateless_planning());
    auto opts = stateless_opts(StatelessMode::automatic);
    opts.apertures = std::vector<Uid> {};
    SDDPMethod sddp(plp, opts);
    REQUIRE(sddp.solve().has_value());
    CHECK(sddp.stateless_single_pass());
  }
}

TEST_CASE(  // NOLINT
    "SDDP stateless - skip_simulation_pass trains (cascade intermediate)")
{
  // A level without its simulation pass hands bounds and cuts to the
  // next level: it trains, and the exact zero gap stops it.
  PlanningLP plp(make_stateless_planning());
  auto opts = stateless_opts(StatelessMode::automatic);
  opts.skip_simulation_pass = true;
  SDDPMethod sddp(plp, opts);
  test::LogCapture logs {kStatelessLogLines};
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  CHECK_FALSE(sddp.stateless_single_pass());
  CHECK(stateless_count_lines(logs, kGapStopLine) == 1);
  REQUIRE(results->size() == 2);
  CHECK(results->back().converged);
  CHECK(results->back().upper_bound == doctest::Approx(kStatelessTotalCost));
  CHECK(results->back().lower_bound == doctest::Approx(kStatelessTotalCost));
  CHECK(sddp.num_stored_cuts() > 0);
}

TEST_CASE(  // NOLINT
    "SDDP stateless - stationary mode keeps the configured stopping rules")
{
  // `stationary` is the behaviour before `stateless_mode`: no single
  // pass, no exact-gap stop, the stationary window decides.
  PlanningLP plp(make_stateless_planning());
  auto opts = stateless_opts(StatelessMode::stationary);
  SDDPMethod sddp(plp, opts);
  test::LogCapture logs {kStatelessLogLines};
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  CHECK_FALSE(sddp.stateless_single_pass());
  CHECK(stateless_count_lines(logs, kStatelessLine) == 0);
  CHECK(stateless_count_lines(logs, kGapStopLine) == 0);
  const auto training = std::ssize(*results) - 1;
  CHECK(training >= opts.stationary_window + 1);
  CHECK(results->back().upper_bound == doctest::Approx(kStatelessTotalCost));
}

TEST_CASE(  // NOLINT
    "SDDP stateless - a resumed training is never shortcut")
{
  // `iteration_cap_base` behind the start index = iterations done before
  // this run (an intra-level checkpoint): neither the single pass nor the
  // exact-gap stop applies.
  PlanningLP plp(make_stateless_planning());
  auto opts = stateless_opts(StatelessMode::automatic);
  opts.iteration_cap_base = IterationIndex {0};
  opts.iteration_offset_hint = IterationIndex {2};
  SDDPMethod sddp(plp, opts);
  test::LogCapture logs {kStatelessLogLines};
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  CHECK_FALSE(sddp.stateless_single_pass());
  CHECK(stateless_count_lines(logs, kStatelessLine) == 0);
  CHECK(stateless_count_lines(logs, kGapStopLine) == 0);
}

TEST_CASE(  // NOLINT
    "SDDP stateless - max_iterations = 0 keeps the simulation-only run")
{
  PlanningLP plp(make_stateless_planning());
  auto opts = stateless_opts(StatelessMode::automatic);
  opts.max_iterations = 0;
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  CHECK_FALSE(sddp.stateless_single_pass());
  REQUIRE(results->size() == 1);
  CHECK(results->front().upper_bound == doctest::Approx(kStatelessTotalCost));
  // A simulation-only run never claims convergence.
  CHECK_FALSE(results->front().converged);
}

TEST_CASE("SDDP stateless - hot-start cuts keep the training")  // NOLINT
{
  const auto dir = test::unique_test_path("gtopt_test_sddp_stateless_hot");
  std::filesystem::create_directories(dir);
  const auto cuts = (dir / "sddp_cuts.parquet").string();
  {
    PlanningLP plp(make_stateless_planning());
    auto opts = stateless_opts(StatelessMode::train);
    opts.cuts_output_file = cuts;
    SDDPMethod sddp(plp, opts);
    REQUIRE(sddp.solve().has_value());
    REQUIRE(sddp.num_stored_cuts() > 0);
  }
  PlanningLP plp(make_stateless_planning());
  auto opts = stateless_opts(StatelessMode::automatic);
  opts.cuts_input_file = cuts;
  opts.recovery_mode = RecoveryMode::cuts;
  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  CHECK_FALSE(sddp.stateless_single_pass());
  CHECK(results->back().upper_bound == doctest::Approx(kStatelessTotalCost));
  std::filesystem::remove_all(dir);
}

TEST_CASE("SDDP stateless - an infeasible phase is not repaired")  // NOLINT
{
  // thermal pmin 200 MW > 100 MW load: every phase infeasible.  No state
  // to relax, no backtrack: the stateless pass fails at once.
  PlanningLP plp(make_stateless_planning(/*num_scenes=*/1,
                                         /*thermal_pmin=*/200.0));
  const auto dir = test::unique_test_path("gtopt_test_sddp_stateless_err");
  std::filesystem::create_directories(dir);
  auto opts = stateless_opts(StatelessMode::automatic);
  opts.lp_error = true;
  opts.log_directory = dir.string();
  SDDPMethod sddp(plp, opts);
  test::LogCapture logs {kStatelessLogLines};
  auto results = sddp.solve();
  CHECK(sddp.stateless_single_pass());
  CHECK_FALSE(results.has_value());
  CHECK(logs.contains("no elastic repair or backtrack applies"));
  // `lp_error` still saves the failing phase LP.
  CHECK(logs.contains("[LP saved to"));
  CHECK(std::ranges::any_of(std::filesystem::directory_iterator(dir),
                            [](const std::filesystem::directory_entry& e)
                            {
                              const auto name = e.path().filename().string();
                              return name.starts_with("error_s")
                                  && name.contains(".lp");
                            }));
  std::filesystem::remove_all(dir);
}

namespace
{

[[nodiscard]] CascadeOptions stateless_cascade_levels(bool inherit_cuts)
{
  CascadeOptions cascade_opts;
  cascade_opts.level_array = {
      CascadeLevel {
          .name = OptName {"l0"},
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {5},
                  .apertures = Array<Uid> {},
              },
      },
      CascadeLevel {
          .name = OptName {"l1"},
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {5},
                  .apertures = Array<Uid> {},
              },
      },
  };
  if (inherit_cuts) {
    cascade_opts.level_array.back().transition = CascadeTransition {
        .inherit_optimality_cuts = OptInt {-1},
    };
  }
  return cascade_opts;
}

}  // namespace

TEST_CASE("SDDP stateless - cascade solves the final level once")  // NOLINT
{
  // l0 (no simulation pass) trains and stops at the exact zero gap; l1
  // inherits no cut, so it is the single pass.
  PlanningLP plp(make_stateless_planning());
  auto base = stateless_opts(StatelessMode::automatic);
  base.apertures = std::vector<Uid> {};
  CascadePlanningMethod solver(
      std::move(base), stateless_cascade_levels(/*inherit_cuts=*/false));
  test::LogCapture logs {kStatelessLogLines};
  auto result = solver.solve(plp, SolverOptions {});
  REQUIRE(result.has_value());
  const auto& all = solver.all_results();
  REQUIRE_FALSE(all.empty());
  CHECK(all.back().upper_bound == doctest::Approx(kStatelessTotalCost));
  CHECK(all.back().lower_bound == doctest::Approx(kStatelessTotalCost));
  CHECK(all.back().converged);
  CHECK(stateless_count_lines(logs, kGapStopLine) == 1);
  CHECK(stateless_count_lines(logs, kStatelessLine) == 1);
}

TEST_CASE(  // NOLINT
    "SDDP stateless - inherited cascade cuts disable both shortcuts")
{
  // l1 inherits l0's cuts: a loaded cut is a future-cost claim, so l1
  // neither takes the single pass nor stops at the exact zero gap; only
  // l0 (no cut loaded) stops that way.
  PlanningLP plp(make_stateless_planning());
  auto base = stateless_opts(StatelessMode::automatic);
  base.apertures = std::vector<Uid> {};
  CascadePlanningMethod solver(std::move(base),
                               stateless_cascade_levels(/*inherit_cuts=*/true));
  test::LogCapture logs {kStatelessLogLines};
  auto result = solver.solve(plp, SolverOptions {});
  REQUIRE(result.has_value());
  CHECK(stateless_count_lines(logs, kGapStopLine) == 1);
  CHECK(stateless_count_lines(logs, kStatelessLine) == 0);
  const auto& all = solver.all_results();
  REQUIRE_FALSE(all.empty());
  CHECK(all.back().upper_bound == doctest::Approx(kStatelessTotalCost));
}
