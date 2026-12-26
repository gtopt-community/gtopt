// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_backtrack_no_progress.cpp
 * @brief     Forward backtrack termination (`forward_no_progress_stop`)
 *            and stop requests inside the simulation pass
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Production 2026-12-06 (CL-PE SDDP, hard reservoir rules, 16 scenes):
 * scene s14 looped "p7 infeasible → elastic → fcut on p6 → backtrack"
 * 16 500 times; the elastic repair needed states outside the reservoir
 * boxes, the fcut was clamped to the box edge the trial of p6 already
 * sat on, so re-solving p6 never moved the trial.  A graceful stop then
 * entered the simulation pass, which ignored every stop request
 * (`should_stop` returned false there), so the loop restarted and a
 * second SIGTERM (fast stop) was ignored too.
 *
 * Fixture: 3 phases, one reservoir (emax 100, eini 60, inflow 10 hm³/h)
 * and a mandatory outflow in phase 3 only (`p3_outflow` hm³/h):
 *  - 40: 160 hm³ against at most 140 — infeasible for every state;
 *  - 35: 140 hm³ — feasible only from a full reservoir, so p2 becomes
 *    infeasible only through the p3 → p2 feasibility cut and needs its
 *    own cut on p1 (the 2026-12-06 "p7 infeasible against its fcut
 *    rows" shape);
 *  - 0: no backtrack at all (stop tests).
 *
 * Invariants:
 *  - `fcut_trial_violation` / `same_trial_state` arithmetic;
 *  - option plumbing of `forward_no_progress_stop`;
 *  - an infeasible scene terminates without `forward_max_attempts`;
 *  - the fcut-reachable scene converges, every scene feasible;
 *  - a fast stop during the simulation pass ends it at the next phase
 *    (before the fix it was ignored); a graceful stop lets it finish;
 *  - `stop_simulation_mode`: a stop inside the training backtrack ends
 *    the pass at that attempt and starts no simulation pass; a graceful
 *    stop inside a simulation pass cancels a scene at its first backtrack.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/benders_cut.hpp>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/monolithic_method.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/signal_manager.hpp>

#include "log_capture.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

/// Phase 3 needs 4·p3_outflow hm³ of mandatory outflow; at most 140 hm³
/// exist (emax 100 + inflow 40).  40 → infeasible for every reachable
/// state; 35 → feasible only from a full reservoir.
auto make_unreachable_outflow_planning(double p3_outflow = 40.0) -> Planning
{
  constexpr int num_phases = 3;
  constexpr int blocks_per_phase = 4;
  constexpr int total_blocks = num_phases * blocks_per_phase;

  Simulation simulation = {
      .block_array =
          make_uniform_blocks(static_cast<std::size_t>(total_blocks), 1.0),
      .stage_array =
          make_uniform_stages(static_cast<std::size_t>(num_phases),
                              static_cast<std::size_t>(blocks_per_phase)),
      .scenario_array =
          {
              {
                  .uid = Uid {1},
              },
          },
      .phase_array =
          make_single_stage_phases(static_cast<std::size_t>(num_phases)),
  };

  const STBRealFieldSched outflow {
      std::vector<std::vector<std::vector<double>>> {
          {
              {
                  0.0,
                  0.0,
                  0.0,
                  0.0,
              },
              {
                  0.0,
                  0.0,
                  0.0,
                  0.0,
              },
              {
                  p3_outflow,
                  p3_outflow,
                  p3_outflow,
                  p3_outflow,
              },
          },
      },
  };

  PlanningOptions options;
  options.model_options.demand_fail_cost = 1000.0;
  options.model_options.use_single_bus = OptBool {true};
  options.model_options.scale_objective = OptReal {1.0};
  options.output_format = DataFormat::csv;
  options.output_compression = CompressionCodec::uncompressed;

  return Planning {
      .options = std::move(options),
      .simulation = std::move(simulation),
      .system =
          {
              .name = "sddp_unreachable_outflow_3phase",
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
                          .name = "load1",
                          .bus = Uid {1},
                          .capacity = 80.0,
                      },
                  },
              .generator_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "hydro_gen",
                          .bus = Uid {1},
                          .gcost = 1.0,
                          .capacity = 100.0,
                      },
                      {
                          .uid = Uid {2},
                          .name = "thermal_gen",
                          .bus = Uid {1},
                          .gcost = 100.0,
                          .capacity = 500.0,
                      },
                  },
              .junction_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "j_up",
                      },
                      {
                          .uid = Uid {2},
                          .name = "j_down",
                          .drain = true,
                      },
                  },
              .waterway_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "ww1",
                          .junction_a = Uid {1},
                          .junction_b = Uid {2},
                          .fmin = 0.0,
                          .fmax = 100.0,
                      },
                  },
              .flow_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "inflow",
                          .direction = 1,
                          .junction = Uid {1},
                          .discharge = 10.0,
                      },
                      {
                          .uid = Uid {2},
                          .name = "mandatory_outflow",
                          .direction = -1,
                          .junction = Uid {1},
                          .discharge = outflow,
                      },
                  },
              .reservoir_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "rsv1",
                          .junction = Uid {1},
                          .capacity = 100.0,
                          .emin = 0.0,
                          .emax = 100.0,
                          .eini = 60.0,
                          .fmin = -1000.0,
                          .fmax = +1000.0,
                          .flow_conversion_rate = 1.0,
                      },
                  },
              .turbine_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "tur1",
                          .waterway = Uid {1},
                          .generator = Uid {1},
                          .production_factor = 1.0,
                      },
                  },
          },
  };
}

auto make_backtrack_options(ElasticFilterMode mode,
                            bool no_progress_stop,
                            int max_attempts) -> SDDPOptions
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 1;
  opts.elastic_filter_mode = mode;
  opts.multi_cut_threshold = -1;
  opts.forward_max_attempts = max_attempts;
  opts.forward_fail_stop = false;  // PLP-style backtracking
  opts.forward_no_progress_stop = no_progress_stop;
  opts.enable_api = false;
  return opts;
}

[[nodiscard]] auto count_messages(const gtopt::test::LogCapture& logs,
                                  std::string_view needle) -> int
{
  int n = 0;
  for (const auto& m : logs.messages()) {
    if (m.contains(needle)) {
      ++n;
    }
  }
  return n;
}

struct StopStateGuard
{
  StopStateGuard() { ProcessControl::instance().reset_for_testing(); }
  StopStateGuard(const StopStateGuard&) = delete;
  StopStateGuard& operator=(const StopStateGuard&) = delete;
  StopStateGuard(StopStateGuard&&) = delete;
  StopStateGuard& operator=(StopStateGuard&&) = delete;
  ~StopStateGuard() { ProcessControl::instance().reset_for_testing(); }
};

}  // namespace

TEST_CASE("fcut_trial_violation and same_trial_state")  // NOLINT
{
  const std::vector<StateVarLink> links {
      {
          .source_col = ColIndex {3},
          .trial_value = 100.0,
          .source_low = 0.0,
          .source_upp = 100.0,
      },
      {
          .source_col = ColIndex {5},
          .trial_value = 20.0,
          .source_low = 0.0,
          .source_upp = 50.0,
      },
  };

  SUBCASE("a cut clamped at the box edge the trial sits on")
  {
    SparseRow row {
        .lowb = 100.0,
        .uppb = LinearProblem::DblMax,
    };
    row[ColIndex {3}] = 1.0;
    CHECK(fcut_trial_violation(row, links) == doctest::Approx(0.0));
  }

  SUBCASE("a cut that cuts the trial off")
  {
    SparseRow row {
        .lowb = 30.0,
        .uppb = LinearProblem::DblMax,
    };
    row[ColIndex {5}] = 2.0;  // lhs = 2·20 = 40 ≥ 30: satisfied
    CHECK(fcut_trial_violation(row, links) == doctest::Approx(0.0));
    row.lowb = 60.0;  // lhs 40 < 60: violation 20 / max(1, 40, 60)
    CHECK(fcut_trial_violation(row, links) == doctest::Approx(20.0 / 60.0));
  }

  SUBCASE("an upper-bounded row")
  {
    SparseRow row {
        .lowb = -LinearProblem::DblMax,
        .uppb = 90.0,
    };
    row[ColIndex {3}] = 1.0;
    CHECK(fcut_trial_violation(row, links) == doctest::Approx(10.0 / 100.0));
  }

  SUBCASE("an aggregated row over two links")
  {
    SparseRow row {
        .lowb = 125.0,
        .uppb = LinearProblem::DblMax,
    };
    row[ColIndex {3}] = 1.0;
    row[ColIndex {5}] = 1.0;
    CHECK(fcut_trial_violation(row, links) == doctest::Approx(5.0 / 125.0));
  }

  SUBCASE("a column outside the links cannot be evaluated: progress")
  {
    SparseRow row {
        .lowb = 0.0,
        .uppb = LinearProblem::DblMax,
    };
    row[ColIndex {7}] = 1.0;
    CHECK(fcut_trial_violation(row, links)
          == std::numeric_limits<double>::infinity());
  }

  SUBCASE("an empty row with an impossible side is a violation")
  {
    const SparseRow row {
        .lowb = 1.0,
        .uppb = LinearProblem::DblMax,
    };
    CHECK(fcut_trial_violation(row, links) == doctest::Approx(1.0));
  }

  SUBCASE("link_trial_value without a state variable")
  {
    CHECK(link_trial_value(links[0]) == doctest::Approx(100.0));
  }

  SUBCASE("same_trial_state")
  {
    const std::vector<double> a {100.0, 20.0};
    const std::vector<double> b {100.0 + 1e-9, 20.0};
    const std::vector<double> c {100.0, 20.1};
    const std::vector<double> d {100.0};
    CHECK(same_trial_state(a, a));
    CHECK(same_trial_state(a, b));
    CHECK_FALSE(same_trial_state(a, c));
    CHECK_FALSE(same_trial_state(a, d));
  }
}

TEST_CASE("SDDP forward_snap_tol - option plumbing")  // NOLINT
{
  const SDDPOptions defaults;
  CHECK(defaults.forward_snap_tol == doctest::Approx(1e-6));

  const PlanningOptionsLP unset {PlanningOptions {}};
  CHECK(unset.sddp_forward_snap_tol() == doctest::Approx(1e-6));

  PlanningOptions po;
  po.sddp_options.forward_snap_tol = 0.0;
  const PlanningOptionsLP off {std::move(po)};
  CHECK(off.sddp_forward_snap_tol() == doctest::Approx(0.0));

  SddpOptions merged;
  SddpOptions other;
  other.forward_snap_tol = 1e-4;
  merged.merge(std::move(other));
  CHECK(merged.forward_snap_tol.value_or(0.0) == doctest::Approx(1e-4));
}

namespace
{

/// One fixed state column x (the dependent column, pinned at the trial
/// 5.0, source box [0, 100]) under a row x >= @p need: the elastic
/// repair moves x by need - 5.
[[nodiscard]] auto snap_fixture_elastic(double need)
    -> std::optional<ElasticSolveResult>
{
  LinearInterface li;
  const auto x = li.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 1000.0,
  });
  li.set_obj_coeff_raw(x, 1.0);
  SparseRow row;
  row[x] = 1.0;
  row.lowb = need;
  row.uppb = LinearProblem::DblMax;
  (void)li.add_row(row);
  li.set_col(x, 5.0);

  const std::vector<StateVarLink> links = {
      {
          .source_col = ColIndex {99},
          .dependent_col = x,
          .target_phase_index = PhaseIndex {1},
          .trial_value = 5.0,
          .source_low = 0.0,
          .source_upp = 100.0,
      },
  };
  return elastic_filter_solve(li, links, 1.0, SolverOptions {});
}

[[nodiscard]] auto snap_fixture_links() -> std::vector<StateVarLink>
{
  return {
      {
          .source_col = ColIndex {99},
          .dependent_col = ColIndex {0},
          .target_phase_index = PhaseIndex {1},
          .trial_value = 5.0,
          .source_low = 0.0,
          .source_upp = 100.0,
      },
  };
}

/// The engaged value of @p opt; fails the test (and throws) when empty.
template<typename T>
[[nodiscard]] auto required(std::optional<T>& opt) -> T&
{
  REQUIRE(opt.has_value());
  if (!opt) {
    throw std::logic_error("required(): empty optional");
  }
  return *opt;
}

}  // namespace

TEST_CASE("snap_repaired_state and apply_snap_state")  // NOLINT
{
  const auto links = snap_fixture_links();

  SUBCASE("a tolerance-sized repair snaps to the repaired state")
  {
    auto elastic_opt = snap_fixture_elastic(5.0004);
    auto& elastic = required(elastic_opt);
    REQUIRE(elastic.solved);
    // Move 4e-4 over a box of width 100: relative 4e-6.
    auto snap_opt = snap_repaired_state(elastic, links, 1e-5);
    const auto& snap = required(snap_opt);
    REQUIRE(snap.values.size() == 1);
    CHECK(snap.values[0] == doctest::Approx(5.0004).epsilon(1e-9));
    CHECK(snap.max_move == doctest::Approx(4e-6).epsilon(1e-3));
    // A tighter tolerance refuses the same repair.
    CHECK_FALSE(snap_repaired_state(elastic, links, 1e-7).has_value());
  }

  SUBCASE("a repair to the box edge is judged on the move")
  {
    // The elastic slacks are bounded by the source box [0, 100], so the
    // largest repair ends on the box edge: a move of 95 over width 100.
    auto elastic_opt = snap_fixture_elastic(100.0);
    auto& elastic = required(elastic_opt);
    REQUIRE(elastic.solved);
    CHECK_FALSE(snap_repaired_state(elastic, links, 1e-6).has_value());
    auto snap_opt = snap_repaired_state(elastic, links, 1.0);
    const auto& snap = required(snap_opt);
    CHECK(snap.values[0] == doctest::Approx(100.0));
    CHECK(snap.max_move == doctest::Approx(0.95));
  }

  SUBCASE("no state move: nothing to snap")
  {
    auto elastic_opt = snap_fixture_elastic(3.0);
    auto& elastic = required(elastic_opt);
    REQUIRE(elastic.solved);
    CHECK_FALSE(snap_repaired_state(elastic, links, 1e-6).has_value());
  }

  SUBCASE("apply_snap_state pins the dependent columns once")
  {
    LinearInterface li;
    const auto x = li.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 1000.0,
    });
    li.set_obj_coeff_raw(x, 1.0);
    SparseRow row;
    row[x] = 1.0;
    row.lowb = 5.0004;
    row.uppb = LinearProblem::DblMax;
    (void)li.add_row(row);
    li.set_col(x, 5.0);

    std::vector<double> values = {
        5.0004,
    };
    CHECK(apply_snap_state(links, values, li));
    CHECK(values.empty());
    CHECK(li.get_col_low()[x] == doctest::Approx(5.0004));
    CHECK(li.get_col_upp()[x] == doctest::Approx(5.0004));
    REQUIRE(li.initial_solve().has_value());
    CHECK(li.is_optimal());

    // Consumed: a second call is a no-op.
    CHECK_FALSE(apply_snap_state(links, values, li));
    std::vector<double> wrong_size = {
        1.0,
        2.0,
    };
    CHECK_FALSE(apply_snap_state(links, wrong_size, li));
    CHECK(wrong_size.empty());
  }
}

TEST_CASE("SDDP forward_no_progress_stop - option plumbing")  // NOLINT
{
  const SDDPOptions defaults;
  CHECK(defaults.forward_no_progress_stop);

  const PlanningOptionsLP unset {PlanningOptions {}};
  CHECK(unset.sddp_forward_no_progress_stop());

  PlanningOptions po;
  po.sddp_options.forward_no_progress_stop = false;
  const PlanningOptionsLP off {std::move(po)};
  CHECK_FALSE(off.sddp_forward_no_progress_stop());

  SddpOptions merged;
  SddpOptions other;
  other.forward_no_progress_stop = false;
  merged.merge(std::move(other));
  CHECK(merged.forward_no_progress_stop.has_value());
  CHECK_FALSE(merged.forward_no_progress_stop.value_or(true));
}

TEST_CASE(  // NOLINT
    "SDDP forward backtrack - an unreachable state ends the backtrack")
{
  // p3 needs 160 hm³ against at most 140: the elastic clone of p3 (state
  // relaxed only within its box) is itself infeasible, so the scene is
  // declared infeasible at once — no backtrack loop in any mode.
  for (const auto mode :
       {ElasticFilterMode::multi_cut, ElasticFilterMode::single_cut})
  {
    CAPTURE(mode);
    PlanningLP plp(make_unreachable_outflow_planning());
    auto opts = make_backtrack_options(mode, /*no_progress_stop=*/true, 200);

    gtopt::test::LogCapture logs(8192);
    SDDPMethod sddp(plp, opts);
    [[maybe_unused]] auto results = sddp.solve();

    const auto n_backtracks = count_messages(logs, "backtrack→p");
    CAPTURE(n_backtracks);
    CHECK(logs.contains("elastic filter produced no feasibility cut"));
    CHECK_FALSE(logs.contains("exceeded forward_max_attempts"));
    CHECK(n_backtracks <= 20);
  }
}

TEST_CASE(  // NOLINT
    "SDDP simulation pass - a fast stop ends a running simulation pass")
{
  // No training (max_iterations = 0): only the simulation pass runs.
  // The observer raises a graceful + fast stop (two SIGTERMs) at the
  // first phase solve.  Before the fix `should_stop()` returned false
  // in the simulation pass and all 3 phases were solved.
  const StopStateGuard guard;
  PlanningLP plp(make_unreachable_outflow_planning(0.0));
  auto opts = make_backtrack_options(
      ElasticFilterMode::multi_cut, /*no_progress_stop=*/true, 200);
  opts.max_iterations = 0;

  SDDPMethod sddp(plp, opts);
  std::atomic<int> calls {0};
  sddp.set_forward_phase_observer(
      [&calls](SceneIndex /*scene*/, PhaseIndex /*phase*/)
      {
        if (calls.fetch_add(1) == 0) {
          ProcessControl::instance().request_stop(StopLevel::graceful, "test");
          ProcessControl::instance().request_stop(StopLevel::fast, "test");
        }
      });

  gtopt::test::LogCapture logs(8192);
  [[maybe_unused]] auto results = sddp.solve();

  CAPTURE(calls.load());
  CHECK(calls.load() == 1);
  CHECK(logs.contains("simulation pass cancelled (fast stop requested)"));
}

TEST_CASE(  // NOLINT
    "SDDP simulation pass - a graceful stop lets it finish")
{
  const StopStateGuard guard;
  PlanningLP plp(make_unreachable_outflow_planning(0.0));
  auto opts = make_backtrack_options(
      ElasticFilterMode::multi_cut, /*no_progress_stop=*/true, 200);
  opts.max_iterations = 0;

  SDDPMethod sddp(plp, opts);
  std::atomic<int> calls {0};
  sddp.set_forward_phase_observer(
      [&calls](SceneIndex /*scene*/, PhaseIndex /*phase*/)
      {
        if (calls.fetch_add(1) == 0) {
          ProcessControl::instance().request_stop(StopLevel::graceful, "test");
        }
      });

  gtopt::test::LogCapture logs(8192);
  [[maybe_unused]] auto results = sddp.solve();

  CAPTURE(calls.load());
  CHECK_FALSE(logs.contains("simulation pass cancelled"));
  CHECK(calls.load() == 3);
}

TEST_CASE("SDDP stop_simulation_mode - option plumbing")  // NOLINT
{
  const SDDPOptions defaults;
  CHECK(defaults.stop_simulation_mode == StopSimulationMode::no_backtrack);

  const PlanningOptionsLP unset {PlanningOptions {}};
  CHECK(unset.sddp_stop_simulation_mode() == StopSimulationMode::no_backtrack);

  PlanningOptions po;
  po.sddp_options.stop_simulation_mode = StopSimulationMode::full;
  const PlanningOptionsLP legacy {std::move(po)};
  CHECK(legacy.sddp_stop_simulation_mode() == StopSimulationMode::full);

  SddpOptions merged;
  SddpOptions other;
  other.stop_simulation_mode = StopSimulationMode::skip;
  merged.merge(std::move(other));
  CHECK(merged.stop_simulation_mode.value_or(StopSimulationMode::full)
        == StopSimulationMode::skip);

  const auto parsed = daw::json::from_json<SddpOptions>(
      std::string_view {R"({"stop_simulation_mode": "skip"})"});
  CHECK(parsed.stop_simulation_mode.value_or(StopSimulationMode::full)
        == StopSimulationMode::skip);
  const std::string round = daw::json::to_json(parsed);
  const auto rt = daw::json::from_json<SddpOptions>(std::string_view {round});
  CHECK(rt.stop_simulation_mode.value_or(StopSimulationMode::full)
        == StopSimulationMode::skip);
}

TEST_CASE(  // NOLINT
    "SDDP stop during the training forward backtrack - no further pass")
{
  // 2026-12-06 CL-BO: the first SIGTERM ended training in iteration 1
  // (mid forward backtrack), then the simulation pass started and
  // backtracked for minutes until a second SIGTERM.  p3_outflow = 35:
  // the first forward pass backtracks p3 -> p2 -> p1.  The observer
  // raises a graceful stop when the scene first re-enters a lower phase
  // (inside the backtrack).  Expected: the pass ends at that attempt,
  // training stops after 0 iterations and, the policy being cut-free,
  // no simulation pass starts (`no_backtrack`, `skip`); `full` keeps
  // the legacy simulation pass.
  for (const auto mode : {StopSimulationMode::no_backtrack,
                          StopSimulationMode::skip,
                          StopSimulationMode::full})
  {
    CAPTURE(mode);
    const StopStateGuard guard;
    PlanningLP plp(make_unreachable_outflow_planning(35.0));
    auto opts = make_backtrack_options(
        ElasticFilterMode::single_cut, /*no_progress_stop=*/true, 200);
    opts.max_iterations = 5;
    opts.stop_simulation_mode = mode;

    SDDPMethod sddp(plp, opts);
    std::atomic<int> calls {0};
    std::atomic<int> calls_after_stop {0};
    std::atomic<bool> stopped {false};
    std::atomic<int> max_phase {-1};
    sddp.set_forward_phase_observer(
        [&](SceneIndex /*scene*/, PhaseIndex phase)
        {
          calls.fetch_add(1);
          if (stopped.load()) {
            calls_after_stop.fetch_add(1);
            return;
          }
          const int p = static_cast<int>(phase);
          if (p < max_phase.load()) {
            stopped.store(true);
            ProcessControl::instance().request_stop(StopLevel::graceful,
                                                    "test");
            return;
          }
          max_phase.store(std::max(max_phase.load(), p));
        });

    gtopt::test::LogCapture logs(16384);
    [[maybe_unused]] auto results = sddp.solve();

    CAPTURE(calls.load());
    CAPTURE(calls_after_stop.load());
    REQUIRE(stopped.load());
    CHECK(count_messages(logs, "backtrack→p") >= 1);
    CHECK(logs.contains("training stopped after 0 iteration(s)"));
    CHECK_FALSE(logs.contains("=== starting (2 of"));
    if (mode == StopSimulationMode::full) {
      CHECK(logs.contains("=== simulation pass ==="));
    } else {
      // No forward attempt after the stop, no new pass.
      CHECK(calls_after_stop.load() == 0);
      CHECK_FALSE(logs.contains("=== simulation pass ==="));
      CHECK(logs.contains("simulation pass skipped (stop requested"));
    }
  }
}

TEST_CASE(  // NOLINT
    "SDDP stop during a simulation pass - a backtrack ends the scene")
{
  // Simulation only (max_iterations = 0, no cuts): p3_outflow = 35 makes
  // the scene backtrack.  A graceful stop at the first phase solve lets
  // the pass go on (the stop arrived inside it) until the first forward
  // backtrack: under `no_backtrack` that attempt cancels the scene (one
  // fcut line, no re-solve of p2); under `full` the scene backtracks to
  // its feasible end as before.
  for (const auto mode :
       {StopSimulationMode::no_backtrack, StopSimulationMode::full})
  {
    CAPTURE(mode);
    const StopStateGuard guard;
    PlanningLP plp(make_unreachable_outflow_planning(35.0));
    auto opts = make_backtrack_options(
        ElasticFilterMode::single_cut, /*no_progress_stop=*/true, 200);
    opts.max_iterations = 0;
    opts.stop_simulation_mode = mode;

    SDDPMethod sddp(plp, opts);
    std::atomic<int> calls {0};
    sddp.set_forward_phase_observer(
        [&calls](SceneIndex /*scene*/, PhaseIndex /*phase*/)
        {
          if (calls.fetch_add(1) == 0) {
            ProcessControl::instance().request_stop(StopLevel::graceful,
                                                    "test");
          }
        });

    gtopt::test::LogCapture logs(16384);
    [[maybe_unused]] auto results = sddp.solve();

    const auto n_backtracks = count_messages(logs, "backtrack→p");
    CAPTURE(calls.load());
    CAPTURE(n_backtracks);
    if (mode == StopSimulationMode::no_backtrack) {
      CHECK(n_backtracks == 1);
      CHECK(calls.load() == 3);  // p1, p2, p3; no re-entry of p2
      CHECK(logs.contains("needing a forward backtrack cancelled"));
    } else {
      CHECK(n_backtracks > 1);
      CHECK_FALSE(logs.contains("backtrack cancelled"));
    }
  }
}

TEST_CASE(  // NOLINT
    "SDDP forward backtrack - a feasible scene reached only through fcuts")
{
  // p3 needs 140 hm³: feasible only when p2 ends at emax, which p2 can
  // reach only when p1 keeps >= 60 hm³.  The p3 -> p2 fcut makes p2
  // infeasible from the drained trial; its own fcut on p1 repairs it.
  // The backtrack must converge (no no-progress stop, no attempt cap).
  for (const auto mode :
       {ElasticFilterMode::multi_cut, ElasticFilterMode::single_cut})
  {
    CAPTURE(mode);
    PlanningLP plp(make_unreachable_outflow_planning(35.0));
    auto opts = make_backtrack_options(mode, /*no_progress_stop=*/true, 200);

    gtopt::test::LogCapture logs(8192);
    SDDPMethod sddp(plp, opts);
    auto results = sddp.solve();

    const auto n_backtracks = count_messages(logs, "backtrack→p");
    CAPTURE(n_backtracks);
    CHECK(n_backtracks > 0);
    CHECK(n_backtracks <= 20);
    CHECK_FALSE(logs.contains("backtrack made no progress"));
    CHECK_FALSE(logs.contains("exceeded forward_max_attempts"));
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    for (const auto& ir : *results) {
      CHECK(std::ranges::count(ir.scene_feasible, uint8_t {1})
            == std::ssize(ir.scene_feasible));
    }
  }
}

namespace
{

/// Two upstream reservoirs A, B (emax 100, eini 20, inflow 5/block)
/// each feed a turbine into junction C, which must release 30/block in
/// phase 3 (120 in all).  Either reservoir can supply part of it:
/// phase 3 is feasible iff A + B >= 80 at its start, and neither
/// reservoir alone can reach 80 (at most 20 + 2 * 20 = 60).  The
/// myopic first forward pass drains both, so p3's elastic repair
/// raises ONE of them by 80 (a vertex): the legacy per-state bound
/// (`multi_cut_projection = false`) then cuts off every feasible
/// state, e.g. A = B = 40.  `single_phase` builds the monolithic twin.
auto make_two_supplier_planning(bool single_phase) -> Planning
{
  constexpr int num_phases = 3;
  constexpr int blocks_per_phase = 4;
  constexpr int total_blocks = num_phases * blocks_per_phase;

  Array<Phase> phases = single_phase
      ? Array<Phase> {
            Phase {
                .uid = Uid {1},
                .first_stage = 0,
                .count_stage = num_phases,
            },
        }
      : make_single_stage_phases(static_cast<std::size_t>(num_phases));

  Simulation simulation = {
      .block_array =
          make_uniform_blocks(static_cast<std::size_t>(total_blocks), 1.0),
      .stage_array =
          make_uniform_stages(static_cast<std::size_t>(num_phases),
                              static_cast<std::size_t>(blocks_per_phase)),
      .scenario_array =
          {
              {
                  .uid = Uid {1},
              },
          },
      .phase_array = std::move(phases),
  };

  const STBRealFieldSched outflow {
      std::vector<std::vector<std::vector<double>>> {
          {
              {
                  0.0,
                  0.0,
                  0.0,
                  0.0,
              },
              {
                  0.0,
                  0.0,
                  0.0,
                  0.0,
              },
              {
                  30.0,
                  30.0,
                  30.0,
                  30.0,
              },
          },
      },
  };

  PlanningOptions options;
  options.model_options.demand_fail_cost = 1000.0;
  options.model_options.use_single_bus = OptBool {true};
  options.model_options.scale_objective = OptReal {1.0};
  options.output_format = DataFormat::csv;
  options.output_compression = CompressionCodec::uncompressed;

  auto reservoir = [](Uid uid, std::string name, Uid junction)
  {
    return Reservoir {
        .uid = uid,
        .name = std::move(name),
        .junction = junction,
        .capacity = 100.0,
        .emin = 0.0,
        .emax = 100.0,
        .eini = 20.0,
        .fmin = -1000.0,
        .fmax = +1000.0,
        .flow_conversion_rate = 1.0,
    };
  };

  return Planning {
      .options = std::move(options),
      .simulation = std::move(simulation),
      .system =
          {
              .name = "sddp_two_supplier_3phase",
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
                          .name = "load1",
                          .bus = Uid {1},
                          .capacity = 80.0,
                      },
                  },
              .generator_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "hydro_a",
                          .bus = Uid {1},
                          .gcost = 1.0,
                          .capacity = 100.0,
                      },
                      {
                          .uid = Uid {2},
                          .name = "hydro_b",
                          .bus = Uid {1},
                          .gcost = 1.0,
                          .capacity = 100.0,
                      },
                      {
                          .uid = Uid {3},
                          .name = "thermal_gen",
                          .bus = Uid {1},
                          .gcost = 100.0,
                          .capacity = 500.0,
                      },
                  },
              .junction_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "j_a",
                      },
                      {
                          .uid = Uid {2},
                          .name = "j_b",
                      },
                      {
                          .uid = Uid {3},
                          .name = "j_c",
                          .drain = true,
                      },
                  },
              .waterway_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "ww_a",
                          .junction_a = Uid {1},
                          .junction_b = Uid {3},
                          .fmin = 0.0,
                          .fmax = 100.0,
                      },
                      {
                          .uid = Uid {2},
                          .name = "ww_b",
                          .junction_a = Uid {2},
                          .junction_b = Uid {3},
                          .fmin = 0.0,
                          .fmax = 100.0,
                      },
                  },
              .flow_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "inflow_a",
                          .direction = 1,
                          .junction = Uid {1},
                          .discharge = 5.0,
                      },
                      {
                          .uid = Uid {2},
                          .name = "inflow_b",
                          .direction = 1,
                          .junction = Uid {2},
                          .discharge = 5.0,
                      },
                      {
                          .uid = Uid {3},
                          .name = "mandatory_outflow_c",
                          .direction = -1,
                          .junction = Uid {3},
                          .discharge = outflow,
                      },
                  },
              .reservoir_array =
                  {
                      reservoir(Uid {1}, "rsv_a", Uid {1}),
                      reservoir(Uid {2}, "rsv_b", Uid {2}),
                  },
              .turbine_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "tur_a",
                          .waterway = Uid {1},
                          .generator = Uid {1},
                          .production_factor = 1.0,
                      },
                      {
                          .uid = Uid {2},
                          .name = "tur_b",
                          .waterway = Uid {2},
                          .generator = Uid {2},
                          .production_factor = 1.0,
                      },
                  },
          },
  };
}

}  // namespace

TEST_CASE("project_multi_cuts - substitutable states get no bound")  // NOLINT
{
  // Two pinned states xA, xB (trial 0, source box [0, 100] and
  // [0, ub_b]) under a row xA + xB >= 80.
  auto run = [](double ub_b)
  {
    LinearInterface li;
    const auto xa = li.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 1000.0,
    });
    const auto xb = li.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = 1000.0,
    });
    SparseRow row;
    row[xa] = 1.0;
    row[xb] = 1.0;
    row.lowb = 80.0;
    row.uppb = LinearProblem::DblMax;
    (void)li.add_row(row);
    li.set_col(xa, 0.0);
    li.set_col(xb, 0.0);
    const std::vector<StateVarLink> links = {
        {
            .source_col = ColIndex {10},
            .dependent_col = xa,
            .target_phase_index = PhaseIndex {1},
            .trial_value = 0.0,
            .source_low = 0.0,
            .source_upp = 100.0,
        },
        {
            .source_col = ColIndex {11},
            .dependent_col = xb,
            .target_phase_index = PhaseIndex {1},
            .trial_value = 0.0,
            .source_low = 0.0,
            .source_upp = ub_b,
        },
    };
    auto elastic_opt = elastic_filter_solve(li, links, 1.0, SolverOptions {});
    auto& elastic = required(elastic_opt);
    REQUIRE(elastic.solved);
    auto legacy = build_multi_cuts(elastic, links, LpContext {}, 1e-8, 0);
    MultiCutProjectionStats stats;
    auto valid =
        project_multi_cuts(elastic, links, legacy, SolverOptions {}, &stats);
    return std::tuple {std::move(legacy), std::move(valid), stats};
  };

  SUBCASE("both states can supply the shortfall: every bound is dropped")
  {
    const auto [legacy, valid, stats] = run(100.0);
    // The legacy family bounds the state the elastic vertex raised,
    // cutting off the feasible state (0, 100).
    REQUIRE_FALSE(legacy.empty());
    CHECK(valid.empty());
    CHECK(stats.kept == 0);
    CHECK(stats.dropped == std::ssize(legacy));
    CHECK(stats.failed == 0);
  }

  SUBCASE("B alone cannot: A keeps the projected bound A >= 30")
  {
    const auto [legacy, valid, stats] = run(50.0);
    REQUIRE_FALSE(legacy.empty());
    // Every kept row is a valid bound; the A row is A >= 30 exactly.
    for (const auto& cut : valid) {
      REQUIRE(cut.cmap.size() == 1);
      const auto [col, coef] = *cut.cmap.begin();
      const double bound = cut.lowb / coef;
      if (col == ColIndex {10}) {
        CHECK(coef > 0.0);
        CHECK(bound == doctest::Approx(30.0));
      } else {
        // B >= 0: never cuts the trial off, so never kept.
        FAIL("a bound on B is not valid");
      }
    }
    CHECK(stats.kept + stats.dropped == std::ssize(legacy));
    CHECK(stats.failed == 0);
  }
}

TEST_CASE(  // NOLINT
    "SDDP multi_cut - two substitutable suppliers converge to the "
    "monolithic optimum")
{
  // Monolithic optimum of the whole horizon (one LP).
  double mono = 0.0;
  {
    PlanningLP plp(make_two_supplier_planning(/*single_phase=*/true));
    MonolithicMethod solver;
    auto res = solver.solve(plp, {});
    REQUIRE(res.has_value());
    mono = plp.system(SceneIndex {0}, first_phase_index())
               .linear_interface()
               .get_obj_value();
  }
  CAPTURE(mono);
  REQUIRE(mono > 0.0);

  SUBCASE("projected bounds: every scene feasible, LB == UB == monolithic")
  {
    PlanningLP plp(make_two_supplier_planning(/*single_phase=*/false));
    auto opts = make_backtrack_options(
        ElasticFilterMode::multi_cut, /*no_progress_stop=*/true, 200);
    opts.max_iterations = 30;
    opts.convergence_tol = 1e-8;
    gtopt::test::LogCapture logs(8192);
    SDDPMethod sddp(plp, opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    for (const auto& ir : *results) {
      CHECK(std::ranges::count(ir.scene_feasible, uint8_t {1})
            == std::ssize(ir.scene_feasible));
    }
    const auto& last = results->back();
    CHECK(last.lower_bound == doctest::Approx(mono).epsilon(1e-6));
    CHECK(last.upper_bound == doctest::Approx(mono).epsilon(1e-6));
    CHECK_FALSE(logs.contains("backtrack made no progress"));
    CHECK_FALSE(logs.contains("no predecessor phase"));
  }

  SUBCASE(
      "single_cut auto-switch to multi_cut (multi_cut_threshold): projected "
      "bounds, no unreachable single-state bound")
  {
    // CL-BO s7 p6 (2026-12-06): `elastic_mode = single_cut` switched to
    // multi_cut at infeas_count >= multi_cut_threshold and installed a
    // vertex bound on ONE reservoir (San Jacinto >= 40.007) that was
    // unreachable from p-1 while other reservoirs could substitute.
    // Threshold 1 makes the switch happen at the first infeasibility.
    PlanningLP plp(make_two_supplier_planning(/*single_phase=*/false));
    auto opts = make_backtrack_options(
        ElasticFilterMode::single_cut, /*no_progress_stop=*/true, 200);
    opts.multi_cut_threshold = 1;
    opts.max_iterations = 30;
    opts.convergence_tol = 1e-8;
    gtopt::test::LogCapture logs(8192);
    SDDPMethod sddp(plp, opts);
    auto results = sddp.solve();
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    for (const auto& ir : *results) {
      CHECK(std::ranges::count(ir.scene_feasible, uint8_t {1})
            == std::ssize(ir.scene_feasible));
    }
    const auto& last = results->back();
    CHECK(last.lower_bound == doctest::Approx(mono).epsilon(1e-6));
    CHECK(last.upper_bound == doctest::Approx(mono).epsilon(1e-6));
    CHECK_FALSE(logs.contains("is cut off only by"));
  }

  SUBCASE("single_cut auto-switch, legacy bounds: the scene is lost")
  {
    PlanningLP plp(make_two_supplier_planning(/*single_phase=*/false));
    auto opts = make_backtrack_options(
        ElasticFilterMode::single_cut, /*no_progress_stop=*/true, 200);
    opts.multi_cut_threshold = 1;
    opts.multi_cut_projection = false;
    gtopt::test::LogCapture logs(8192);
    SDDPMethod sddp(plp, opts);
    auto results = sddp.solve();
    const bool infeasible = !results.has_value()
        || std::ranges::count(results->front().scene_feasible, uint8_t {1})
            == 0;
    CHECK(infeasible);
  }

  SUBCASE("legacy bounds cut off every feasible state of the scene")
  {
    PlanningLP plp(make_two_supplier_planning(/*single_phase=*/false));
    auto opts = make_backtrack_options(
        ElasticFilterMode::multi_cut, /*no_progress_stop=*/true, 200);
    opts.multi_cut_projection = false;
    gtopt::test::LogCapture logs(8192);
    SDDPMethod sddp(plp, opts);
    auto results = sddp.solve();
    // The per-state bound A >= 80 (or B >= 80) is unreachable: the
    // backtrack ends at p1 and the scene is declared infeasible.
    const bool infeasible = !results.has_value()
        || std::ranges::count(results->front().scene_feasible, uint8_t {1})
            == 0;
    CHECK(infeasible);
    // The first-phase guard names the culprit: the initial state is
    // cut off only by the installed (invalid) feasibility cuts.
    CHECK(logs.contains("is cut off only by"));
  }
}

TEST_CASE("apply_fcut_inward_margin - tolerance-sized inward move")  // NOLINT
{
  LinearInterface li;
  const auto x = li.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 100.0,
  });
  const auto other = li.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 100.0,
  });
  const std::vector<StateVarLink> links = {
      {
          .source_col = x,
          .dependent_col = ColIndex {7},
          .target_phase_index = PhaseIndex {1},
          .trial_value = 49.9999995,
          .source_low = 0.0,
          .source_upp = 100.0,
      },
  };
  auto ge = [&](double rhs)
  {
    SparseRow row {
        .lowb = rhs,
        .uppb = LinearProblem::DblMax,
    };
    row[x] = 1.0;
    return row;
  };

  SUBCASE("a >= row moves up by margin * eps")
  {
    std::vector<SparseRow> rows {ge(50.0)};
    CHECK(apply_fcut_inward_margin(rows, links, li, 2.0, 1e-6) == 1);
    CHECK(rows[0].lowb == doctest::Approx(50.0 + 2e-6).epsilon(1e-12));
    // The trial 5e-7 short of the original boundary is now cut off by
    // more than the margin, instead of by a tolerance-sized amount.
    CHECK(fcut_trial_violation(rows[0], links)
          > fcut_trial_violation(ge(50.0), links));
  }

  SUBCASE("never past the box: a cut at the box edge is kept")
  {
    std::vector<SparseRow> rows {ge(100.0), ge(100.0 - 1e-7)};
    std::ignore = apply_fcut_inward_margin(rows, links, li, 2.0, 1e-6);
    CHECK(rows[0].lowb == doctest::Approx(100.0));
    CHECK(rows[1].lowb == doctest::Approx(100.0));
  }

  SUBCASE("a <= row moves down")
  {
    SparseRow row {
        .lowb = -LinearProblem::DblMax,
        .uppb = 30.0,
    };
    row[x] = 1.0;
    std::vector<SparseRow> rows {row};
    CHECK(apply_fcut_inward_margin(rows, links, li, 2.0, 1e-6) == 1);
    CHECK(rows[0].uppb == doctest::Approx(30.0 - 2e-6).epsilon(1e-12));
  }

  SUBCASE("rows over non-state columns and a zero factor are untouched")
  {
    auto row = ge(50.0);
    row[other] = 1.0;
    std::vector<SparseRow> rows {row, ge(50.0)};
    CHECK(apply_fcut_inward_margin(rows, links, li, 2.0, 1e-6) == 1);
    CHECK(rows[0].lowb == doctest::Approx(50.0));
    std::vector<SparseRow> off {ge(50.0)};
    CHECK(apply_fcut_inward_margin(off, links, li, 0.0, 1e-6) == 0);
    CHECK(off[0].lowb == doctest::Approx(50.0));
  }
}

namespace
{

/// CL-BO pattern (2026-12-06): a reservoir in GWh with
/// flow_conversion_rate 0.001 and LP scale 1, whose hard irrigation
/// outflow drains it EXACTLY to emin at the end of the horizon (12
/// blocks × 10 × 0.001 = 0.12 = eini).  The turbine competes for the
/// same water, so the myopic forward pass drains it early; the
/// feasibility cuts then hold every end state exactly on the boundary
/// (efin_p1 >= 0.08, efin_p2 >= 0.04), where a tolerance-short trial
/// used to make the next phase infeasible again and cycle.
auto make_gwh_drain_planning(bool single_phase) -> Planning
{
  constexpr int num_phases = 3;
  constexpr int blocks_per_phase = 4;
  constexpr int total_blocks = num_phases * blocks_per_phase;

  Array<Phase> phases = single_phase
      ? Array<Phase> {
            Phase {
                .uid = Uid {1},
                .first_stage = 0,
                .count_stage = num_phases,
            },
        }
      : make_single_stage_phases(static_cast<std::size_t>(num_phases));

  Simulation simulation = {
      .block_array =
          make_uniform_blocks(static_cast<std::size_t>(total_blocks), 1.0),
      .stage_array =
          make_uniform_stages(static_cast<std::size_t>(num_phases),
                              static_cast<std::size_t>(blocks_per_phase)),
      .scenario_array =
          {
              {
                  .uid = Uid {1},
              },
          },
      .phase_array = std::move(phases),
  };

  PlanningOptions options;
  options.model_options.demand_fail_cost = 1000.0;
  options.model_options.use_single_bus = OptBool {true};
  options.model_options.scale_objective = OptReal {1.0};
  options.output_format = DataFormat::csv;
  options.output_compression = CompressionCodec::uncompressed;

  return Planning {
      .options = std::move(options),
      .simulation = std::move(simulation),
      .system =
          {
              .name = "sddp_gwh_drain_3phase",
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
                          .name = "load1",
                          .bus = Uid {1},
                          .capacity = 80.0,
                      },
                  },
              .generator_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "hydro",
                          .bus = Uid {1},
                          .gcost = 1.0,
                          .capacity = 100.0,
                      },
                      {
                          .uid = Uid {2},
                          .name = "thermal_gen",
                          .bus = Uid {1},
                          .gcost = 100.0,
                          .capacity = 500.0,
                      },
                  },
              .junction_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "j_rsv",
                      },
                      {
                          .uid = Uid {2},
                          .name = "j_sea",
                          .drain = true,
                      },
                  },
              .waterway_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "ww_turbine",
                          .junction_a = Uid {1},
                          .junction_b = Uid {2},
                          .fmin = 0.0,
                          .fmax = 100.0,
                      },
                  },
              .flow_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "irrigation",
                          .direction = -1,
                          .junction = Uid {1},
                          .discharge = 10.0,
                      },
                  },
              .reservoir_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "rsv_gwh",
                          .junction = Uid {1},
                          .capacity = 1.0,
                          .emin = 0.0,
                          .emax = 1.0,
                          .eini = 0.12,
                          .fmin = -1000.0,
                          .fmax = +1000.0,
                          .flow_conversion_rate = 0.001,
                      },
                  },
              .turbine_array =
                  {
                      {
                          .uid = Uid {1},
                          .name = "tur",
                          .waterway = Uid {1},
                          .generator = Uid {1},
                          .production_factor = 1.0,
                      },
                  },
          },
  };
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDP fcut - a GWh reservoir drained exactly to the boundary does not "
    "cycle")
{
  double mono = 0.0;
  {
    PlanningLP plp(make_gwh_drain_planning(/*single_phase=*/true));
    MonolithicMethod solver;
    auto res = solver.solve(plp, {});
    REQUIRE(res.has_value());
    mono = plp.system(SceneIndex {0}, first_phase_index())
               .linear_interface()
               .get_obj_value();
  }
  CAPTURE(mono);
  REQUIRE(mono > 0.0);

  for (const auto mode :
       {ElasticFilterMode::single_cut, ElasticFilterMode::multi_cut})
  {
    const auto mode_id = static_cast<int>(mode);
    CAPTURE(mode_id);
    PlanningLP plp(make_gwh_drain_planning(/*single_phase=*/false));
    auto opts = make_backtrack_options(mode, /*no_progress_stop=*/true, 200);
    opts.max_iterations = 30;
    opts.convergence_tol = 1e-8;
    gtopt::test::LogCapture logs(8192);
    SDDPMethod sddp(plp, opts);
    auto results = sddp.solve();
    if (!results.has_value()) {
      for (const auto& m : logs.messages()) {
        MESSAGE(m);
      }
    }
    REQUIRE(results.has_value());
    REQUIRE_FALSE(results->empty());
    for (const auto& ir : *results) {
      CHECK(std::ranges::count(ir.scene_feasible, uint8_t {1})
            == std::ssize(ir.scene_feasible));
    }
    const auto& last = results->back();
    CHECK(last.lower_bound == doctest::Approx(mono).epsilon(1e-6));
    CHECK(last.upper_bound == doctest::Approx(mono).epsilon(1e-6));
    CHECK_FALSE(logs.contains("already returned"));
    CHECK_FALSE(logs.contains("backtrack made no progress"));
    CHECK_FALSE(logs.contains("no predecessor phase"));
  }
}

TEST_CASE(
    "deepen_feasibility_cut - the cut supports the feasible region")  // NOLINT
{
  // Phase p: xA + 2 xB >= 80 over incoming states xA, xB (trial 0, box
  // [0, 100]).  An aggregated cut in the direction (1, 1) is valid for
  // any rhs <= min{xA + xB : xA + 2 xB >= 80} = 40 (at xB = 40).
  LinearInterface li;
  const auto xa = li.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 1000.0,
  });
  const auto xb = li.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 1000.0,
  });
  SparseRow row;
  row[xa] = 1.0;
  row[xb] = 2.0;
  row.lowb = 80.0;
  row.uppb = LinearProblem::DblMax;
  std::ignore = li.add_row(row);
  li.set_col(xa, 0.0);
  li.set_col(xb, 0.0);
  const std::vector<StateVarLink> links = {
      {
          .source_col = ColIndex {10},
          .dependent_col = xa,
          .target_phase_index = PhaseIndex {1},
          .trial_value = 0.0,
          .source_low = 0.0,
          .source_upp = 100.0,
      },
      {
          .source_col = ColIndex {11},
          .dependent_col = xb,
          .target_phase_index = PhaseIndex {1},
          .trial_value = 0.0,
          .source_low = 0.0,
          .source_upp = 100.0,
      },
  };
  auto elastic_opt = elastic_filter_solve(li, links, 1.0, SolverOptions {});
  auto& elastic = required(elastic_opt);
  REQUIRE(elastic.solved);

  auto make_cut = [](double rhs)
  {
    SparseRow cut {
        .lowb = rhs,
        .uppb = LinearProblem::DblMax,
    };
    cut[ColIndex {10}] = 1.0;
    cut[ColIndex {11}] = 1.0;
    return cut;
  };

  SUBCASE("a shallow cut is raised to the support value")
  {
    auto cut = make_cut(10.0);
    CHECK(deepen_feasibility_cut(elastic, links, cut, SolverOptions {})
          == DeepenStatus::deepened);
    CHECK(cut.lowb == doctest::Approx(40.0).epsilon(1e-6));
    CHECK(cut.lowb <= 40.0);  // the feasible (0, 40) is never cut off
    // The deepened cut cuts off (20, 10) (sum 30), which the shallow
    // cut accepted and which is infeasible for p (20 + 20 < 80).
    CHECK(20.0 + 10.0 < cut.lowb);
    // Known truth: every incoming state that makes p feasible
    // (xA + 2 xB >= 80, inside the box) is accepted by the deepened cut,
    // including the vertices (80, 0), (0, 40) and the box corner.
    for (const auto& [va, vb] :
         std::vector<std::pair<double, double>> {
             {80.0, 0.0},
             {0.0, 40.0},
             {40.0, 20.0},
             {20.0, 30.0},
             {100.0, 100.0},
             {0.0, 100.0},
         })
    {
      REQUIRE(va + (2.0 * vb) >= 80.0);
      CHECK(va + vb >= cut.lowb);
    }
  }

  SUBCASE("a supporting cut is left unchanged")
  {
    auto cut = make_cut(40.0);
    CHECK(deepen_feasibility_cut(elastic, links, cut, SolverOptions {})
          == DeepenStatus::unchanged);
    CHECK(cut.lowb == doctest::Approx(40.0));
  }

  SUBCASE("rows that are not aggregated >= cuts are skipped")
  {
    auto le = make_cut(10.0);
    le.uppb = 50.0;
    le.lowb = -LinearProblem::DblMax;
    CHECK(deepen_feasibility_cut(elastic, links, le, SolverOptions {})
          == DeepenStatus::skipped);
    auto foreign = make_cut(10.0);
    foreign[ColIndex {99}] = 1.0;
    CHECK(deepen_feasibility_cut(elastic, links, foreign, SolverOptions {})
          == DeepenStatus::skipped);
    CHECK(foreign.lowb == doctest::Approx(10.0));
  }
}

namespace
{

/// Two incoming states x1, x2 (LP box [0, 1000], pinned at @p t1, @p t2)
/// under @p rows (coefficient pairs and right-hand side, `>=`), linked
/// to source columns 10, 11 with the box [@p lo, @p hi].
struct TwoStateLp
{
  LinearInterface li;
  ColIndex x1;
  ColIndex x2;
  std::vector<StateVarLink> links;
};

auto make_two_state_lp(
    std::initializer_list<std::tuple<double, double, double>> rows,
    double t1,
    double t2,
    double lo,
    double hi,
    bool integer = false) -> TwoStateLp
{
  TwoStateLp m;
  m.x1 = m.li.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 1000.0,
      .is_integer = integer,
  });
  m.x2 = m.li.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 1000.0,
  });
  for (const auto& [a1, a2, rhs] : rows) {
    SparseRow row;
    if (a1 != 0.0) {
      row[m.x1] = a1;
    }
    if (a2 != 0.0) {
      row[m.x2] = a2;
    }
    row.lowb = rhs;
    row.uppb = LinearProblem::DblMax;
    std::ignore = m.li.add_row(row);
  }
  m.li.set_col(m.x1, t1);
  m.li.set_col(m.x2, t2);
  m.links = {
      {
          .source_col = ColIndex {10},
          .dependent_col = m.x1,
          .target_phase_index = PhaseIndex {1},
          .trial_value = t1,
          .source_low = lo,
          .source_upp = hi,
      },
      {
          .source_col = ColIndex {11},
          .dependent_col = m.x2,
          .target_phase_index = PhaseIndex {1},
          .trial_value = t2,
          .source_low = lo,
          .source_upp = hi,
      },
  };
  return m;
}

/// A >= cut a1·x1 + a2·x2 >= rhs on the source columns 10, 11.
[[nodiscard]] SparseRow make_state_cut(double a1, double a2, double rhs)
{
  SparseRow cut {
      .lowb = rhs,
      .uppb = LinearProblem::DblMax,
  };
  cut[ColIndex {10}] = a1;
  cut[ColIndex {11}] = a2;
  return cut;
}

/// A source LP (the phase the cut goes on) with columns 0..11, the
/// source columns 10, 11 boxed [@p lo, @p hi].
[[nodiscard]] LinearInterface make_source_lp(double lo, double hi)
{
  LinearInterface src;
  for (int i = 0; i < 12; ++i) {
    std::ignore = src.add_col(SparseCol {
        .lowb = lo,
        .uppb = hi,
    });
  }
  return src;
}

}  // namespace

TEST_CASE(  // NOLINT
    "deepen_feasibility_cut - Chinneck-pinned states range over their box")
{
  // Fable cut-oracle counterexample (2026-12-06): p needs x1 >= 5, box
  // [0, 8]^2, trial (0, 5).  The Chinneck filter finds x2 non-essential
  // and re-fixes it at 5, so a minimum of x1 + x2 over its clone is 10
  // and the cut x1 + x2 >= 10 cuts off the feasible state (5, 0).  The
  // true support is 5.
  auto m = make_two_state_lp({{1.0, 0.0, 5.0}}, 0.0, 5.0, 0.0, 8.0);
  auto elastic_opt =
      chinneck_filter_solve(m.li, m.links, 1.0, SolverOptions {});
  auto& elastic = required(elastic_opt);
  REQUIRE(elastic.solved);

  auto cut = make_state_cut(1.0, 1.0, 1.0);
  const auto status =
      deepen_feasibility_cut(elastic, m.links, cut, SolverOptions {});
  CHECK(status == DeepenStatus::deepened);
  CHECK(cut.lowb == doctest::Approx(5.0).epsilon(1e-6));
  // Known truth: every state with x1 >= 5 in the box is accepted.
  for (const auto& [v1, v2] :
       std::vector<std::pair<double, double>> {
           {5.0, 0.0},
           {5.0, 5.0},
           {8.0, 0.0},
           {8.0, 8.0},
       })
  {
    CHECK(v1 + v2 >= cut.lowb);
  }

  SUBCASE("multi_cut_projection over the same clone")
  {
    // Per-state bound on x2 (a substitutable direction): x2 alone has
    // min 0 over the true region, so no bound survives; x1 >= 5 does.
    std::vector<SparseRow> cuts;
    SparseRow b1 {
        .lowb = 5.0,
        .uppb = LinearProblem::DblMax,
    };
    b1[ColIndex {10}] = 1.0;
    cuts.push_back(b1);
    SparseRow b2 {
        .lowb = 5.0,
        .uppb = LinearProblem::DblMax,
    };
    b2[ColIndex {11}] = 1.0;
    cuts.push_back(b2);
    MultiCutProjectionStats stats;
    const auto kept = project_multi_cuts(
        elastic, m.links, std::move(cuts), SolverOptions {}, &stats);
    REQUIRE(kept.size() == 1);
    CHECK(kept.front().cmap.contains(ColIndex {10}));
    CHECK(kept.front().lowb == doctest::Approx(5.0).epsilon(1e-6));
    CHECK(stats.dropped == 1);
  }
}

TEST_CASE(  // NOLINT
    "deepen_feasibility_cut - the live source box, not the link's")
{
  // p: x1 + 2 x2 >= 20.  The link captured the box [0, 8]; the source
  // column's live box is [0, 100] (e.g. a maintenance window ended).
  // Over [0, 8]^2 the support of x1 + x2 is 12 (x2 = 8, x1 = 4), which
  // cuts off the feasible (0, 10); over the live box it is 10.
  auto m = make_two_state_lp({{1.0, 2.0, 20.0}}, 0.0, 0.0, 0.0, 8.0);
  auto elastic_opt = elastic_filter_solve(m.li, m.links, 1.0, SolverOptions {});
  auto& elastic = required(elastic_opt);
  REQUIRE(elastic.solved);

  auto stale = make_state_cut(1.0, 1.0, 1.0);
  CHECK(deepen_feasibility_cut(elastic, m.links, stale, SolverOptions {})
        == DeepenStatus::deepened);
  CHECK(stale.lowb == doctest::Approx(12.0).epsilon(1e-6));

  const auto src = make_source_lp(0.0, 100.0);
  auto live = make_state_cut(1.0, 1.0, 1.0);
  CHECK(deepen_feasibility_cut(elastic, m.links, live, SolverOptions {}, &src)
        == DeepenStatus::deepened);
  CHECK(live.lowb == doctest::Approx(10.0).epsilon(1e-6));
  CHECK(0.0 + 10.0 >= live.lowb);  // (0, 10) is feasible and kept
}

TEST_CASE(  // NOLINT
    "deepen_feasibility_cut - no deepen without a proven optimum or on MIP")
{
  SUBCASE("an unbounded support LP leaves the cut unchanged")
  {
    // -x1 - x2 >= r over a live box unbounded above: min is -inf.
    auto m = make_two_state_lp({{1.0, 0.0, 5.0}}, 0.0, 0.0, 0.0, 8.0);
    auto elastic_opt =
        elastic_filter_solve(m.li, m.links, 1.0, SolverOptions {});
    auto& elastic = required(elastic_opt);
    REQUIRE(elastic.solved);
    const auto src = make_source_lp(0.0, LinearProblem::DblMax);
    auto cut = make_state_cut(-1.0, -1.0, -100.0);
    const auto status =
        deepen_feasibility_cut(elastic, m.links, cut, SolverOptions {}, &src);
    CHECK(status == DeepenStatus::failed);
    CHECK(cut.lowb == doctest::Approx(-100.0));
  }

  SUBCASE("a MIP phase is skipped")
  {
    auto m = make_two_state_lp(
        {{1.0, 0.0, 5.0}}, 0.0, 0.0, 0.0, 8.0, /*integer=*/true);
    auto elastic_opt =
        elastic_filter_solve(m.li, m.links, 1.0, SolverOptions {});
    auto& elastic = required(elastic_opt);
    REQUIRE(elastic.solved);
    if (elastic.clone.has_integer_cols()) {
      auto cut = make_state_cut(1.0, 1.0, 1.0);
      CHECK(deepen_feasibility_cut(elastic, m.links, cut, SolverOptions {})
            == DeepenStatus::skipped);
      CHECK(cut.lowb == doctest::Approx(1.0));
    }
  }
}

namespace
{

/// CL-BO pattern in small (2026-12-06, S2_A2_150_g650): four
/// substitutable reservoirs with different turbine caps (10, 20, 30, 40
/// per block) and different energy scales feed one junction that must
/// release 60/block in phase 3.  Phase 3 is feasible iff
/// sum_i min(x_i + 8, 4 cap_i) >= 240 over the start volumes x_i, a
/// region with one facet per subset of reservoirs.  The myopic forward
/// pass drains them in phases 1-2; an elastic right-hand side shaves one
/// vertex of that region per backtrack, a deepened one supports it.
auto make_four_supplier_planning(bool single_phase) -> Planning
{
  constexpr int num_phases = 3;
  constexpr int blocks_per_phase = 4;
  constexpr int total_blocks = num_phases * blocks_per_phase;
  constexpr std::array<double, 4> caps {10.0, 20.0, 30.0, 40.0};
  constexpr std::array<double, 4> scales {1.0, 10.0, 0.1, 100.0};

  Array<Phase> phases = single_phase
      ? Array<Phase> {
            Phase {
                .uid = Uid {1},
                .first_stage = 0,
                .count_stage = num_phases,
            },
        }
      : make_single_stage_phases(static_cast<std::size_t>(num_phases));

  Simulation simulation = {
      .block_array =
          make_uniform_blocks(static_cast<std::size_t>(total_blocks), 1.0),
      .stage_array =
          make_uniform_stages(static_cast<std::size_t>(num_phases),
                              static_cast<std::size_t>(blocks_per_phase)),
      .scenario_array =
          {
              {
                  .uid = Uid {1},
              },
          },
      .phase_array = std::move(phases),
  };

  const STBRealFieldSched outflow {
      std::vector<std::vector<std::vector<double>>> {
          {
              {
                  0.0,
                  0.0,
                  0.0,
                  0.0,
              },
              {
                  0.0,
                  0.0,
                  0.0,
                  0.0,
              },
              {
                  60.0,
                  60.0,
                  60.0,
                  60.0,
              },
          },
      },
  };

  PlanningOptions options;
  options.model_options.demand_fail_cost = 1000.0;
  options.model_options.use_single_bus = OptBool {true};
  options.model_options.scale_objective = OptReal {1.0};
  options.output_format = DataFormat::csv;
  options.output_compression = CompressionCodec::uncompressed;

  System system {
      .name = "sddp_four_supplier_3phase",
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
                  .name = "load1",
                  .bus = Uid {1},
                  .capacity = 80.0,
              },
          },
  };
  system.generator_array.push_back({
      .uid = Uid {100},
      .name = "thermal_gen",
      .bus = Uid {1},
      .gcost = 100.0,
      .capacity = 500.0,
  });
  system.junction_array.push_back({
      .uid = Uid {100},
      .name = "j_sink",
      .drain = true,
  });
  system.flow_array.push_back({
      .uid = Uid {100},
      .name = "mandatory_outflow",
      .direction = -1,
      .junction = Uid {100},
      .discharge = outflow,
  });
  for (int i = 0; i < 4; ++i) {
    const auto uid = Uid {i + 1};
    const auto idx = static_cast<std::size_t>(i);
    const auto tag = std::to_string(i + 1);
    system.generator_array.push_back({
        .uid = uid,
        .name = "hydro_" + tag,
        .bus = Uid {1},
        .gcost = 1.0 + (0.1 * i),
        .capacity = 100.0,
    });
    system.junction_array.push_back({
        .uid = uid,
        .name = "j_" + tag,
    });
    system.waterway_array.push_back({
        .uid = uid,
        .name = "ww_" + tag,
        .junction_a = uid,
        .junction_b = Uid {100},
        .fmin = 0.0,
        .fmax = caps.at(idx),
    });
    system.flow_array.push_back({
        .uid = uid,
        .name = "inflow_" + tag,
        .direction = 1,
        .junction = uid,
        .discharge = 2.0,
    });
    system.reservoir_array.push_back({
        .uid = uid,
        .name = "rsv_" + tag,
        .junction = uid,
        .capacity = 100.0,
        .emin = 0.0,
        .emax = 100.0,
        .eini = 50.0,
        .fmin = -1000.0,
        .fmax = +1000.0,
        .flow_conversion_rate = 1.0,
    });
    system.turbine_array.push_back({
        .uid = uid,
        .name = "tur_" + tag,
        .waterway = uid,
        .generator = uid,
        .production_factor = 1.0,
    });
    options.variable_scales.push_back({
        .class_name = "Reservoir",
        .variable = "energy",
        .uid = uid,
        .scale = scales.at(idx),
    });
  }

  return Planning {
      .options = std::move(options),
      .simulation = std::move(simulation),
      .system = std::move(system),
  };
}

}  // namespace

TEST_CASE(  // NOLINT
    "SDDP fcut_deepen - four substitutable reservoirs: few backtracks, "
    "monolithic optimum")
{
  double mono = 0.0;
  {
    PlanningLP plp(make_four_supplier_planning(/*single_phase=*/true));
    MonolithicMethod solver;
    auto res = solver.solve(plp, {});
    REQUIRE(res.has_value());
    mono = plp.system(SceneIndex {0}, first_phase_index())
               .linear_interface()
               .get_obj_value();
  }
  CAPTURE(mono);
  REQUIRE(mono > 0.0);

  auto run = [&](bool deepen)
  {
    PlanningLP plp(make_four_supplier_planning(/*single_phase=*/false));
    auto opts = make_backtrack_options(
        ElasticFilterMode::single_cut, /*no_progress_stop=*/true, 2000);
    opts.fcut_deepen = deepen;
    opts.max_iterations = 40;
    opts.convergence_tol = 1e-8;
    gtopt::test::LogCapture logs(65536);
    SDDPMethod sddp(plp, opts);
    auto results = sddp.solve();
    const int attempts = count_messages(logs, "elastic → fcut on");
    return std::pair {std::move(results), attempts};
  };

  const auto [deep_res, deep_attempts] = run(/*deepen=*/true);
  const auto [legacy_res, legacy_attempts] = run(/*deepen=*/false);
  MESSAGE("fcut backtracks: deepen=" << deep_attempts
                                     << " legacy=" << legacy_attempts);

  REQUIRE(deep_res.has_value());
  REQUIRE_FALSE(deep_res->empty());
  for (const auto& ir : *deep_res) {
    CHECK(std::ranges::count(ir.scene_feasible, uint8_t {1})
          == std::ssize(ir.scene_feasible));
  }
  CHECK(deep_res->back().lower_bound == doctest::Approx(mono).epsilon(1e-6));
  CHECK(deep_res->back().upper_bound == doctest::Approx(mono).epsilon(1e-6));
  // The deepened cuts need no more backtracks than the elastic ones.
  CHECK(deep_attempts <= legacy_attempts);
  CHECK(deep_attempts > 0);
}
