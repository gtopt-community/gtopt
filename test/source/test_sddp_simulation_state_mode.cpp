// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_simulation_state_mode.cpp
 * @brief SDDP simulation pass on the training trajectory
 *
 * A 2-phase hydro case whose phase 1 spills: its approximate problem has a
 * face of equally optimal end states.  With the training forward pass at
 * the barrier centre (`forward_crossover_with_simulation = false`, the
 * default) the cuts are built around the centre; a free simulation solve
 * crosses over to a vertex on the edge of the face where the cuts
 * underestimate the future cost, and its upper bound departs from the
 * training bound.  `simulation_state_mode = training` fixes the outgoing
 * states of every simulation phase to the last training forward values, so
 * the simulated policy is the certified one; `simulation_ub_check` reports
 * a departure honestly.
 */

#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_method.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"
#include "log_capture.hpp"
#include "solver_test_helpers.hpp"

using namespace gtopt;

namespace
{

/// gtopt2sddp read-back of `tiny_planning()` (scripts/gtopt_shared/testing/
/// tiny_cases.py): 2 phases x 1 stage x 2 blocks, 2 equally likely scenes,
/// a reservoir (emin 100, emax 1000, eini 500) with a free drain, turbine
/// production factor 2, and a phase-1 inflow surplus.  `spill_om_cost: 0`
/// keeps the spill-degenerate face the simulation re-run is about (the
/// default spill O&M cost would break it).
constexpr std::string_view spill_case_json = R"({
  "options": {
    "method": "sddp",
    "output_format": "csv",
    "model_options": {
      "use_single_bus": false,
      "use_kirchhoff": true,
      "demand_fail_cost": 1000.0,
      "scale_objective": 1000.0
    }
  },
  "simulation": {
    "annual_discount_rate": 0.0,
    "block_array": [
      {"uid": 1, "duration": 10.0},
      {"uid": 2, "duration": 14.0},
      {"uid": 3, "duration": 12.0},
      {"uid": 4, "duration": 12.0}
    ],
    "stage_array": [
      {"uid": 1, "first_block": 0, "count_block": 2, "active": 1},
      {"uid": 2, "first_block": 2, "count_block": 2, "active": 1}
    ],
    "scenario_array": [
      {"uid": 1, "probability_factor": 0.5},
      {"uid": 2, "probability_factor": 0.5}
    ],
    "phase_array": [
      {"uid": 1, "first_stage": 0, "count_stage": 1},
      {"uid": 2, "first_stage": 1, "count_stage": 1}
    ],
    "scene_array": [
      {"uid": 1, "first_scenario": 0, "count_scenario": 1},
      {"uid": 2, "first_scenario": 1, "count_scenario": 1}
    ],
    "aperture_array": [
      {"uid": 1, "source_scenario": 1, "probability_factor": 0.5},
      {"uid": 2, "source_scenario": 2, "probability_factor": 0.5}
    ]
  },
  "system": {
    "name": "spill",
    "bus_array": [
      {"uid": 1, "name": "Norte220", "voltage": 220.0},
      {"uid": 2, "name": "Sur220", "voltage": 220.0}
    ],
    "generator_array": [
      {"uid": 1, "name": "TERMO", "type": "thermal", "bus": "Sur220",
       "capacity": 150.0, "pmax": [[150.0, 150.0], [150.0, 75.0]],
       "pmin": 0.0, "gcost": [[50.0, 50.0], [55.0, 55.0]]},
      {"uid": 2, "name": "LAGO", "type": "hydro", "bus": "Norte220",
       "capacity": 100.0, "pmax": 100.0, "gcost": 0.0},
      {"uid": 3, "name": "PV1", "type": "solar", "bus": "Sur220",
       "capacity": 40.0, "pmax": 40.0, "gcost": 0.0}
    ],
    "demand_array": [
      {"uid": 1, "name": "d_Norte220", "bus": "Norte220",
       "lmax": [[60.0, 80.0], [65.0, 85.0]]},
      {"uid": 2, "name": "d_Sur220", "bus": "Sur220",
       "lmax": [[100.0, 140.0], [110.0, 150.0]]}
    ],
    "line_array": [
      {"uid": 1, "name": "Norte_Sur_1", "bus_a": "Norte220",
       "bus_b": "Sur220", "voltage": 220.0, "reactance": 20.0,
       "tmax_ab": [[100.0, 100.0], [80.0, 80.0]],
       "tmax_ba": [[100.0, 100.0], [80.0, 80.0]]}
    ],
    "generator_profile_array": [
      {"uid": 1, "name": "pf_PV1", "generator": "PV1",
       "profile": [[[1.0, 0.0], [0.75, 0.125]],
                   [[1.0, 0.0], [0.75, 0.125]]]}
    ],
    "battery_array": [
      {"uid": 1, "name": "BESS1", "bus": "Sur220",
       "input_efficiency": 0.95, "output_efficiency": 0.95,
       "emin": 0.0, "emax": 160.0, "eini": 0.0, "capacity": 160.0,
       "pmax_charge": 40.0, "pmax_discharge": 40.0}
    ],
    "junction_array": [{"uid": 1, "name": "j_LAGO", "drain": true}],
    "reservoir_array": [
      {"uid": 1, "name": "r_LAGO", "junction": "j_LAGO",
       "capacity": 1000.0, "emin": 100.0, "emax": 1000.0, "eini": 500.0,
       "flow_conversion_rate": 0.0036, "use_state_variable": true,
       "fmin": -99999.0, "fmax": 99999.0, "spill_om_cost": 0.0}
    ],
    "turbine_array": [
      {"uid": 1, "name": "tb_LAGO", "junction_a": "j_LAGO",
       "generator": "LAGO", "production_factor": 2.0}
    ],
    "flow_array": [
      {"uid": 1, "name": "in_LAGO", "junction": "j_LAGO", "direction": 1,
       "discharge": [[[20.0, 20.0], [25.0, 25.0]],
                     [[15.0, 15.0], [10.0, 10.0]]]}
    ]
  }
})";

/// Barrier-capable solvers of the sweep (the interior training forward
/// needs one), narrowed by `$GTOPT_TEST_SOLVERS`.
[[nodiscard]] std::vector<std::string> barrier_solvers()
{
  return solver_test::select_sweep_solvers(
      [](const std::string& name)
      { return name == "cplex" || name == "highs"; });
}

struct SimRun
{
  double train_lb {0.0};
  double train_ub {0.0};
  double sim_ub {0.0};
  double sim_lb {0.0};
  bool train_converged {false};
  bool sim_converged {false};
  bool ub_mismatch {false};
  bool warned {false};
  /// The free simulation departed and was re-run on the training
  /// trajectory.
  bool rerun {false};
  /// Per (scene, phase, link): last training forward value and the value
  /// the simulation solve wrote, both physical.
  std::vector<double> train_states {};
  std::vector<double> sim_states {};
};

[[nodiscard]] SimRun run_spill_case(
    const std::string& solver,
    SimulationStateMode mode,
    SimulationUbCheck check,
    LowMemoryMode low_memory = LowMemoryMode::off)
{
  const gtopt::test::LogCapture logs {20000};
  auto planning = gtopt::test_json::planning_from_json(spill_case_json);
  planning.options.lp_matrix_options.solver_name = solver;
  PlanningLP plp(std::move(planning));

  // The SDDP options and solver options of the CLI run (`gtopt` on the same
  // JSON): `make_planning_method` wiring, forward solver options for the
  // solve, plus the test's own settings below.
  const auto method =
      make_planning_method(plp.options(), plp.simulation().phases().size());
  const auto* sddp_method =
      dynamic_cast<const SDDPPlanningMethod*>(method.get());
  REQUIRE(sddp_method != nullptr);
  SDDPOptions opts = sddp_method->sddp_options();
  opts.max_iterations = 40;
  opts.convergence_tol = 1e-4;
  opts.enable_api = false;
  opts.apertures = std::vector<Uid> {Uid {1}, Uid {2}};
  opts.forward_crossover_with_simulation = false;
  // Cold forward solves: the spill-degenerate face this fixture exercises
  // (a free simulation vertex leaving the training trajectory) needs the
  // solver's own crossover vertex.  A cross-pass seed basis (HiGHS default
  // full_cross, issue #1076) keeps the training vertex and the re-run path
  // would go untested.
  opts.basis_cross_mode = BasisCrossMode::off;
  opts.simulation_state_mode = mode;
  opts.simulation_ub_check = check;
  opts.low_memory_mode = low_memory;

  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve(plp.options().sddp_forward_solver_options());
  REQUIRE(results.has_value());
  REQUIRE(results->size() >= 2);
  const auto& train = (*results)[results->size() - 2];
  const auto& sim = results->back();

  SimRun run {
      .train_lb = train.lower_bound,
      .train_ub = train.upper_bound,
      .sim_ub = sim.upper_bound,
      .sim_lb = sim.lower_bound,
      .train_converged = train.converged,
      .sim_converged = sim.converged,
      .ub_mismatch = sddp.simulation_ub_mismatch(),
      .warned = logs.contains("the simulated policy is not the one"),
      .rerun = logs.contains("simulating again on the training trajectory"),
  };
  const auto& all_states = sddp.all_scene_phase_states();
  for (const auto scene_index :
       iota_range<SceneIndex>(0, plp.simulation().scene_count()))
  {
    for (const auto phase_index :
         iota_range<PhaseIndex>(0, plp.simulation().phase_count()))
    {
      const auto& st = all_states[scene_index][phase_index];
      if (st.outgoing_links.empty()) {
        continue;
      }
      REQUIRE(st.training_state_values.size() == st.outgoing_links.size());
      // Solution of the simulation solve: live backend under `off`, the
      // post-solve cache under `compress` (the snapshots are dropped after
      // the simulation pass, so no reconstruct here).
      const auto sol =
          plp.system(scene_index, phase_index).linear_interface().get_col_sol();
      for (auto&& [i, link] : enumerate(st.outgoing_links)) {
        run.train_states.push_back(st.training_state_values[i]);
        run.sim_states.push_back(sol[link.source_col]);
      }
    }
  }
  return run;
}

[[nodiscard]] bool rel_close(double a, double b, double tol)
{
  return std::abs(a - b) <= tol * std::max(1.0, std::abs(b));
}

}  // namespace

TEST_CASE("simulation_state_mode / simulation_ub_check plumbing")  // NOLINT
{
  auto planning = gtopt::test_json::planning_from_json_strict(
      std::string_view {R"({"options":{"sddp_options":{)"
                        R"("simulation_state_mode":"free",)"
                        R"("simulation_ub_check":"warn"}}})"});
  const auto& sddp = planning.options.sddp_options;
  CHECK(sddp.simulation_state_mode == SimulationStateMode::free);
  CHECK(sddp.simulation_ub_check == SimulationUbCheck::warn);

  const PlanningOptionsLP lp_opts {planning.options};
  CHECK(lp_opts.sddp_simulation_state_mode() == SimulationStateMode::free);
  CHECK(lp_opts.sddp_simulation_ub_check() == SimulationUbCheck::warn);

  auto defaults = gtopt::test_json::planning_from_json_strict(
      std::string_view {R"({"options":{}})"});
  const PlanningOptionsLP def_opts {defaults.options};
  CHECK(def_opts.sddp_simulation_state_mode() == SimulationStateMode::training);
  CHECK(def_opts.sddp_simulation_ub_check()
        == SimulationUbCheck::warn_and_unconverge);
  const SDDPOptions def_sddp;
  CHECK(def_sddp.simulation_state_mode == SimulationStateMode::training);
  CHECK(def_sddp.simulation_ub_check == SimulationUbCheck::warn_and_unconverge);

  REQUIRE(apply_set_options(defaults,
                            {
                                "sddp_options.simulation_state_mode=free",
                                "sddp_options.simulation_ub_check=off",
                            }));
  CHECK(defaults.options.sddp_options.simulation_state_mode
        == SimulationStateMode::free);
  CHECK(defaults.options.sddp_options.simulation_ub_check
        == SimulationUbCheck::off);

  // Merge: a set value wins over an unset one.
  SddpOptions base;
  SddpOptions over;
  over.simulation_state_mode = SimulationStateMode::free;
  over.simulation_ub_check = SimulationUbCheck::warn;
  base.merge(std::move(over));
  CHECK(base.simulation_state_mode == SimulationStateMode::free);
  CHECK(base.simulation_ub_check == SimulationUbCheck::warn);

  // Unknown value: rejected.
  CHECK_THROWS(
      std::ignore = gtopt::test_json::planning_from_json_strict(
          std::string_view {R"({"options":{"sddp_options":{)"
                            R"("simulation_state_mode":"vertex"}}})"}));
}

TEST_CASE(
    "SystemLP pin_cols / unpin_cols restore the original bounds")  // NOLINT
{
  auto planning = gtopt::test_json::planning_from_json(spill_case_json);
  PlanningLP plp(std::move(planning));
  auto& sys = plp.system(SceneIndex {0}, PhaseIndex {0});
  sys.ensure_lp_built();
  auto& li = sys.linear_interface();
  const ColIndex col {0};
  const double lo0 = li.get_col_low_raw()[col];
  const double hi0 = li.get_col_upp_raw()[col];

  CHECK(sys.unpin_cols() == 0);  // nothing pinned: no-op
  const std::vector<ColIndex> cols {col};
  const double target = li.get_col_scale(col) * 0.5 * (lo0 + hi0);
  sys.pin_cols(cols, std::vector<double> {target});
  REQUIRE(sys.pinned_cols().size() == 1);
  CHECK(li.get_col_low_raw()[col]
        == doctest::Approx(li.get_col_upp_raw()[col]));

  // Re-pin: the saved bounds stay the first ones.
  sys.pin_cols(cols, std::vector<double> {target});
  REQUIRE(sys.pinned_cols().size() == 1);
  CHECK(sys.pinned_cols().front().low_raw == doctest::Approx(lo0));
  CHECK(sys.pinned_cols().front().upp_raw == doctest::Approx(hi0));

  CHECK(sys.unpin_cols() == 1);
  CHECK(sys.pinned_cols().empty());
  CHECK(li.get_col_low_raw()[col] == doctest::Approx(lo0));
  CHECK(li.get_col_upp_raw()[col] == doctest::Approx(hi0));
}

TEST_CASE("SDDP simulation on the training trajectory: spill-degenerate phase"
          * doctest::test_suite("solver_matrix"))  // NOLINT
{
  const auto solvers = barrier_solvers();
  if (solvers.empty()) {
    MESSAGE("no barrier solver (cplex/highs) available — skipping");
    return;
  }
  for (const auto& solver : solvers) {
    CAPTURE(solver);
    const bool ran = solver_test::run_or_skip_license(
        [&]
        {
          // free: the simulation vertex can leave the training trajectory;
          // the default check then warns and un-converges the run.
          const auto fr =
              run_spill_case(solver,
                             SimulationStateMode::free,
                             SimulationUbCheck::warn_and_unconverge);
          MESSAGE(solver,
                  " free: lb=",
                  fr.train_lb,
                  " ub=",
                  fr.train_ub,
                  " sim_ub=",
                  fr.sim_ub);
          CHECK(fr.train_converged);
          CHECK_FALSE(fr.rerun);
          // Whether the free vertex leaves the training face depends on the
          // solver's crossover (CPLEX does on this case without a spill
          // cost: 875,234.83 vs 690,563.10 USD) and on any tie-break cost
          // that removes the spill face (Reservoir spill O&M cost); the
          // checks must agree with the bounds either way.
          const bool departs = !rel_close(fr.sim_ub, fr.train_ub, 1e-4);
          MESSAGE(solver, " free simulation departs: ", departs);
          if (departs) {
            CHECK(fr.sim_ub > fr.train_ub * (1.0 + 1e-3));
          }
          CHECK(fr.ub_mismatch == departs);
          CHECK(fr.warned == departs);
          CHECK(fr.sim_converged == !departs);

          // training (default): the free simulation first; when it departs,
          // a re-run on the training trajectory, so the upper bound is the
          // training one and the run stays converged.
          const auto tr =
              run_spill_case(solver,
                             SimulationStateMode::training,
                             SimulationUbCheck::warn_and_unconverge);
          MESSAGE(solver,
                  " training: lb=",
                  tr.train_lb,
                  " ub=",
                  tr.train_ub,
                  " sim_ub=",
                  tr.sim_ub,
                  " rerun=",
                  tr.rerun);
          CHECK(tr.train_converged);
          CHECK(tr.rerun);
          CHECK(rel_close(tr.sim_ub, tr.train_lb, 1e-4));
          CHECK(tr.sim_converged);
          CHECK_FALSE(tr.ub_mismatch);
          CHECK_FALSE(tr.warned);
          // The lower bound is the free pass's (phase 0 solved free).
          CHECK(tr.sim_lb == doctest::Approx(fr.sim_lb).epsilon(1e-12));
          // Training UB from barrier solves, simulation UB from vertex
          // solves of the same points: equal up to the barrier tolerance.
          CHECK(rel_close(tr.sim_ub, tr.train_ub, 1e-7));
          // per-phase state values of the simulation = last training ones
          REQUIRE_FALSE(tr.train_states.empty());
          REQUIRE(tr.train_states.size() == tr.sim_states.size());
          for (std::size_t i = 0; i < tr.train_states.size(); ++i) {
            CAPTURE(i);
            CHECK(tr.sim_states[i] == doctest::Approx(tr.train_states[i]));
          }

          // free + warn: warning, convergence kept.
          const auto fw = run_spill_case(
              solver, SimulationStateMode::free, SimulationUbCheck::warn);
          CHECK(fw.ub_mismatch);
          CHECK(fw.warned);
          CHECK(fw.sim_converged);

          // free + off: no check, the old behaviour.
          const auto fo = run_spill_case(
              solver, SimulationStateMode::free, SimulationUbCheck::off);
          CHECK_FALSE(fo.ub_mismatch);
          CHECK_FALSE(fo.warned);
          CHECK(fo.sim_converged);
          CHECK(fo.sim_ub == doctest::Approx(fr.sim_ub).epsilon(1e-9));

          // training under low_memory compress: the pins survive the
          // release / reconstruct cycle (replay buffer).
          const auto tc = run_spill_case(solver,
                                         SimulationStateMode::training,
                                         SimulationUbCheck::warn_and_unconverge,
                                         LowMemoryMode::compress);
          CHECK(tc.rerun);
          CHECK(rel_close(tc.sim_ub, tc.train_ub, 1e-7));
          CHECK(tc.sim_converged);
          CHECK_FALSE(tc.ub_mismatch);
        });
    if (!ran) {
      MESSAGE("skipped " << solver << " (license)");
    }
  }
}

TEST_CASE(  // NOLINT
    "SDDP simulation pins are restored for a later method on the same LP")
{
  const auto solvers = barrier_solvers();
  if (solvers.empty()) {
    MESSAGE("no barrier solver (cplex/highs) available — skipping");
    return;
  }
  const auto& solver = solvers.front();
  auto planning = gtopt::test_json::planning_from_json(spill_case_json);
  planning.options.lp_matrix_options.solver_name = solver;
  PlanningLP plp(std::move(planning));

  SDDPOptions opts;
  opts.max_iterations = 40;
  opts.convergence_tol = 1e-4;
  opts.enable_api = false;
  opts.apertures = std::vector<Uid> {Uid {1}, Uid {2}};

  auto& sys = plp.system(SceneIndex {0}, PhaseIndex {0});
  {
    SDDPMethod first(plp, opts);
    REQUIRE(first.solve().has_value());
    // The simulation leaves the phase-1 outgoing states pinned (lo = hi)
    // for the write-out when its free solve departed from the training
    // trajectory (solver dependent).  Pin them here otherwise, as such a
    // simulation would have.
    if (sys.pinned_cols().empty()) {
      const auto& out =
          first.phase_states(SceneIndex {0})[PhaseIndex {0}].outgoing_links;
      REQUIRE_FALSE(out.empty());
      std::vector<ColIndex> cols;
      std::vector<double> vals;
      for (const auto& link : out) {
        cols.push_back(link.source_col);
        vals.push_back(0.5 * (link.source_low + link.source_upp));
      }
      sys.pin_cols(cols, vals);
    }
  }
  REQUIRE_FALSE(sys.pinned_cols().empty());

  // A second method on the same LP (cascade level) sees the physical
  // domain again: reservoir efin in [emin, emax] = [100, 1000].
  SDDPMethod second(plp, opts);
  REQUIRE(second.ensure_initialized().has_value());
  CHECK(sys.pinned_cols().empty());
  const auto& links =
      second.phase_states(SceneIndex {0})[PhaseIndex {0}].outgoing_links;
  REQUIRE_FALSE(links.empty());
  bool found_reservoir = false;
  for (const auto& link : links) {
    if (link.source_upp == doctest::Approx(1000.0)) {
      found_reservoir = true;
      CHECK(link.source_low == doctest::Approx(100.0));
    }
  }
  CHECK(found_reservoir);
}
