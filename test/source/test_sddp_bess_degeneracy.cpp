// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_bess_degeneracy.cpp
 * @brief     SDDP end-of-phase battery SoC degeneracy (charge vs curtail)
 *
 * The battery analogue of the spilling-reservoir face of
 * test_sddp_simulation_state_mode.cpp.  Phase 1 is a morning with a solar
 * surplus: charging the battery from curtailed solar and curtailing it
 * cost the same (zero), so the end-of-phase SoC is only priced by the
 * future-cost cuts.  Phase 2 tops the battery up in the afternoon (3 h x
 * 100 MW x 0.95 = 285 MWh against emax = 400 MWh) and then discharges it
 * against coal and gas.  The true future cost is therefore flat above
 * s* = 400 - 285 = 115 MWh and decreasing below it.
 *
 * With apertures the training forward pass is solved by barrier without
 * crossover (`forward_crossover_with_simulation = false`): it lands in the
 * middle of the face, above s*, and every cut is flat in the SoC.  A free
 * simulation solve (crossover, vertex) may then stop on the low edge of
 * the face (no charge), where the flat cut underestimates the future cost
 * and the simulation upper bound departs from the converged training one
 * (CPLEX: 21,264.99 vs 20,803.99 USD, +2.2 %).
 *
 * - `simulation_state_mode = training` (default) pins the simulation to the
 *   training states: sim UB = training UB.
 * - `daily_cycle = true` (default for batteries) carries no SoC across
 *   phases: no face, no departure.
 * - `model_options.battery_cost_eps = 0.1` USD/MWh makes charging strictly
 *   costly, so the face collapses to the single optimal end SoC s*.
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/system_lp.hpp>

#include "json_parse_helpers.hpp"
#include "solver_test_helpers.hpp"

using namespace gtopt;

namespace
{

/// 1 bus, 2 phases (6 morning blocks + 3 afternoon + 9 evening blocks of
/// 1 h), one scene with its own scenario as the only aperture.  PV 200 MW,
/// demand 100 MW, coal 60 MW at 40 USD/MWh, gas 150 MW at 95 USD/MWh, BESS
/// 400 MWh / 100 MW, 0.95 / 0.95, carried across phases.
/// `{daily_cycle}`, `{cost_eps}` are substituted by `bess_case_json`.
constexpr std::string_view bess_case_template = R"({{
  "options": {{
    "method": "sddp",
    "output_format": "csv",
    "model_options": {{
      "use_single_bus": true,
      "demand_fail_cost": 1000.0,
      "scale_objective": 1000.0,
      "battery_cost_eps": {1}
    }}
  }},
  "simulation": {{
    "annual_discount_rate": 0.0,
    "block_array": [
      {{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}},
      {{"uid": 3, "duration": 1}}, {{"uid": 4, "duration": 1}},
      {{"uid": 5, "duration": 1}}, {{"uid": 6, "duration": 1}},
      {{"uid": 7, "duration": 1}}, {{"uid": 8, "duration": 1}},
      {{"uid": 9, "duration": 1}}, {{"uid": 10, "duration": 1}},
      {{"uid": 11, "duration": 1}}, {{"uid": 12, "duration": 1}},
      {{"uid": 13, "duration": 1}}, {{"uid": 14, "duration": 1}},
      {{"uid": 15, "duration": 1}}, {{"uid": 16, "duration": 1}},
      {{"uid": 17, "duration": 1}}, {{"uid": 18, "duration": 1}}
    ],
    "stage_array": [
      {{"uid": 1, "first_block": 0, "count_block": 6, "active": 1}},
      {{"uid": 2, "first_block": 6, "count_block": 12, "active": 1}}
    ],
    "scenario_array": [{{"uid": 1, "probability_factor": 1.0}}],
    "phase_array": [
      {{"uid": 1, "first_stage": 0, "count_stage": 1}},
      {{"uid": 2, "first_stage": 1, "count_stage": 1}}
    ],
    "scene_array": [{{"uid": 1, "first_scenario": 0, "count_scenario": 1}}],
    "aperture_array": [
      {{"uid": 1, "source_scenario": 1, "probability_factor": 1.0}}
    ]
  }},
  "system": {{
    "name": "bess_degeneracy",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "generator_array": [
      {{"uid": 1, "name": "COAL", "bus": "b1", "capacity": 60.0,
       "pmax": 60.0, "gcost": 40.0}},
      {{"uid": 2, "name": "GAS", "bus": "b1", "capacity": 150.0,
       "pmax": 150.0, "gcost": 95.0}},
      {{"uid": 3, "name": "PV", "bus": "b1", "type": "solar",
       "capacity": 200.0, "pmax": 200.0, "gcost": 0.0}}
    ],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1", "lmax": 100.0}}],
    "generator_profile_array": [
      {{"uid": 1, "name": "pf_PV", "generator": "PV",
       "profile": [[[1, 1, 1, 1, 1, 1],
                    [1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0]]]}}
    ],
    "battery_array": [
      {{"uid": 1, "name": "BESS", "bus": "b1",
       "input_efficiency": 0.95, "output_efficiency": 0.95,
       "emin": 0.0, "emax": 400.0, "eini": 0.0, "capacity": 400.0,
       "pmax_charge": 100.0, "pmax_discharge": 100.0,
       "daily_cycle": {0}, "use_state_variable": {2}}}
    ]
  }}
}})";

[[nodiscard]] std::string bess_case_json(bool daily_cycle, double cost_eps)
{
  return std::format(bess_case_template,
                     daily_cycle ? "true" : "false",
                     cost_eps,
                     daily_cycle ? "false" : "true");
}

/// Barrier-capable solvers of the sweep (the interior training forward
/// needs one), narrowed by `$GTOPT_TEST_SOLVERS`.
[[nodiscard]] std::vector<std::string> barrier_solvers()
{
  return solver_test::select_sweep_solvers(
      [](const std::string& name)
      { return name == "cplex" || name == "highs"; });
}

struct BessRun
{
  double train_lb {0.0};
  double train_ub {0.0};
  double sim_ub {0.0};
  bool train_converged {false};
  bool ub_mismatch {false};
  std::size_t phase0_links {0};
  /// Phase-1 end SoC [MWh]: last training forward value and the value the
  /// simulation solve wrote (NaN when the battery carries no state).
  double train_soc {std::nan("")};
  double sim_soc {std::nan("")};
};

[[nodiscard]] BessRun run_bess_case(const std::string& solver,
                                    SimulationStateMode mode,
                                    bool daily_cycle = false,
                                    double cost_eps = 0.0)
{
  auto planning = gtopt::test_json::planning_from_json(
      bess_case_json(daily_cycle, cost_eps));
  planning.options.lp_matrix_options.solver_name = solver;
  // The training forward pass is barrier WITHOUT crossover, so its end SoC
  // is an interior point.  Under CPLEX's default opportunistic parallel
  // mode that point depends on thread timing (115.0 .. 119.5 MWh across
  // runs of this case at 2 threads), which made the checks below depend
  // on the run and on the tests run before it in the same process
  //. Deterministic mode fixes it for a thread count.
  planning.options.solver_options.deterministic_parallel = true;
  PlanningLP plp(std::move(planning));

  SDDPOptions opts;
  opts.max_iterations = 40;
  opts.convergence_tol = 1e-6;
  opts.enable_api = false;
  opts.apertures = std::vector<Uid> {Uid {1}};
  opts.forward_crossover_with_simulation = false;
  opts.simulation_state_mode = mode;
  opts.simulation_ub_check = SimulationUbCheck::warn;

  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE(results->size() >= 2);
  const auto& train = (*results)[results->size() - 2];
  const auto& sim = results->back();

  BessRun run {
      .train_lb = train.lower_bound,
      .train_ub = train.upper_bound,
      .sim_ub = sim.upper_bound,
      .train_converged = train.converged,
      .ub_mismatch = sddp.simulation_ub_mismatch(),
  };
  const auto& st =
      sddp.all_scene_phase_states()[SceneIndex {0}][PhaseIndex {0}];
  run.phase0_links = st.outgoing_links.size();
  if (!st.outgoing_links.empty()) {
    REQUIRE(st.training_state_values.size() == st.outgoing_links.size());
    const auto sol = plp.system(SceneIndex {0}, PhaseIndex {0})
                         .linear_interface()
                         .get_col_sol();
    run.train_soc = st.training_state_values.front();
    run.sim_soc = sol[st.outgoing_links.front().source_col];
  }
  return run;
}

[[nodiscard]] bool rel_close(double a, double b, double tol)
{
  return std::abs(a - b) <= tol * std::max(1.0, std::abs(b));
}

/// s* = emax - afternoon top-up = 400 - 3 h x 100 MW x 0.95 [MWh].
constexpr double soc_kink = 400.0 - (3.0 * 100.0 * 0.95);

}  // namespace

TEST_CASE("SDDP BESS end-of-phase SoC face: simulation follows training"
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
          // training (default): the simulation keeps the training end SoC,
          // so its upper bound is the converged training bound.
          const auto tr = run_bess_case(solver, SimulationStateMode::training);
          MESSAGE(solver,
                  " training: lb=",
                  tr.train_lb,
                  " ub=",
                  tr.train_ub,
                  " sim_ub=",
                  tr.sim_ub,
                  " soc=",
                  tr.train_soc);
          CHECK(tr.train_converged);
          REQUIRE(tr.phase0_links == 1);  // the battery SoC
          CHECK(rel_close(tr.train_ub, tr.train_lb, 1e-5));
          CHECK(rel_close(tr.sim_ub, tr.train_ub, 1e-7));
          CHECK_FALSE(tr.ub_mismatch);
          CHECK(tr.sim_soc == doctest::Approx(tr.train_soc));
          // The training end SoC is in the face: at or above s*.
          CHECK(tr.train_soc >= soc_kink - 1.0);

          // free: the vertex may leave the training point.  It can only
          // cost more (the training bound is the converged optimum), and
          // the check must flag exactly the departures.
          const auto fr = run_bess_case(solver, SimulationStateMode::free);
          MESSAGE(solver,
                  " free: sim_ub=",
                  fr.sim_ub,
                  " soc=",
                  fr.sim_soc,
                  " (training soc=",
                  fr.train_soc,
                  ")");
          CHECK(fr.train_converged);
          CHECK(fr.sim_ub >= fr.train_lb * (1.0 - 1e-6));
          const bool departs = !rel_close(fr.sim_ub, fr.train_ub, 1e-4);
          CHECK(fr.ub_mismatch == departs);
          if (departs) {
            // A departure is the low edge of the face: under-charged.
            CHECK(fr.sim_soc < soc_kink);
          }
        });
    if (!ran) {
      MESSAGE("skipped " << solver << " (license)");
    }
  }
}

TEST_CASE("SDDP BESS daily_cycle control: no SoC state, no face"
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
          const auto fr = run_bess_case(
              solver, SimulationStateMode::free, /*daily_cycle=*/true);
          CHECK(fr.phase0_links == 0);
          CHECK(fr.train_converged);
          CHECK(rel_close(fr.sim_ub, fr.train_ub, 1e-7));
          CHECK_FALSE(fr.ub_mismatch);
        });
    if (!ran) {
      MESSAGE("skipped " << solver << " (license)");
    }
  }
}

TEST_CASE("SDDP BESS degeneracy: battery_cost_eps collapses the face"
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
          // 0.1 USD/MWh on charge and discharge: the unique optimal end SoC
          // is s* (plus the battery standing loss), in training and in a
          // free simulation alike.
          const auto fr = run_bess_case(solver,
                                        SimulationStateMode::free,
                                        /*daily_cycle=*/false,
                                        /*cost_eps=*/0.1);
          CHECK(fr.train_converged);
          CHECK(rel_close(fr.sim_ub, fr.train_ub, 1e-6));
          CHECK_FALSE(fr.ub_mismatch);
          CHECK(fr.sim_soc == doctest::Approx(soc_kink).epsilon(1e-3));
          // The training point is an interior one (barrier, no crossover):
          // 0.1 USD/MWh is 1e-4 in the scale_objective = 1000 objective,
          // below the barrier's complementarity tolerance, so it stops
          // near s*, not on it (CPLEX: 115.04 MWh at 2 deterministic
          // threads, 119.42 MWh at 1 thread).  The face collapsed when the
          // point lies in the low 5 % of the old face [s*, emax].
          CHECK(fr.train_soc >= soc_kink - 1.0);
          CHECK(fr.train_soc <= soc_kink + (0.05 * (400.0 - soc_kink)));
        });
    if (!ran) {
      MESSAGE("skipped " << solver << " (license)");
    }
  }
}
