// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_simulation_ub_check.cpp
 * @brief     SDDP simulation-vs-training upper bound check (#973)
 *
 * A 2-phase hydro case whose phase 1 spills: its approximate problem has a
 * face of equally optimal end states.  With the training forward pass at
 * the barrier centre (`forward_crossover_with_simulation = false`) the
 * cuts are built around the centre; the (free) simulation solve crosses
 * over to a vertex that can lie on the edge of the face where the cuts
 * underestimate the future cost, and its upper bound then departs from the
 * training bound.  That is a structural difference between the trained
 * and the simulated policy: `simulation_ub_check` reports it, nothing
 * repairs it (the 1.4.0 `simulation_state_mode = training` re-run was
 * removed in 1.5.0; the key is still parsed and ignored).
 */

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/json/json_sddp_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_method.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/validate_planning.hpp>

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
/// keeps the spill-degenerate face this fixture is about (the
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
  bool train_converged {false};
  bool sim_converged {false};
  bool ub_mismatch {false};
  bool warned {false};
};

[[nodiscard]] SimRun run_spill_case(const std::string& solver,
                                    SimulationUbCheck check)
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
  // Cold forward solves: the spill-degenerate face needs the solver's own
  // crossover vertex (a cross-pass seed basis keeps the training vertex).
  opts.basis_cross_mode = BasisCrossMode::off;
  opts.simulation_ub_check = check;

  SDDPMethod sddp(plp, opts);
  auto results = sddp.solve(plp.options().sddp_forward_solver_options());
  REQUIRE(results.has_value());
  REQUIRE(results->size() >= 2);
  const auto& train = (*results)[results->size() - 2];
  const auto& sim = results->back();
  return SimRun {
      .train_lb = train.lower_bound,
      .train_ub = train.upper_bound,
      .sim_ub = sim.upper_bound,
      .train_converged = train.converged,
      .sim_converged = sim.converged,
      .ub_mismatch = sddp.simulation_ub_mismatch(),
      .warned = logs.contains("the simulated policy is not the one"),
  };
}

[[nodiscard]] bool rel_close(double a, double b, double tol)
{
  return std::abs(a - b) <= tol * std::max(1.0, std::abs(b));
}

}  // namespace

TEST_CASE(  // NOLINT
    "simulation_ub_check plumbing, simulation_state_mode is ignored")
{
  auto planning = gtopt::test_json::planning_from_json_strict(
      std::string_view {R"({"options":{"sddp_options":{)"
                        R"("simulation_ub_check":"warn"}}})"});
  const auto& sddp = planning.options.sddp_options;
  CHECK(sddp.simulation_ub_check == SimulationUbCheck::warn);
  const PlanningOptionsLP lp_opts {planning.options};
  CHECK(lp_opts.sddp_simulation_ub_check() == SimulationUbCheck::warn);

  auto defaults = gtopt::test_json::planning_from_json_strict(
      std::string_view {R"({"options":{}})"});
  const PlanningOptionsLP def_opts {defaults.options};
  CHECK(def_opts.sddp_simulation_ub_check()
        == SimulationUbCheck::warn_and_unconverge);
  const SDDPOptions def_sddp;
  CHECK(def_sddp.simulation_ub_check == SimulationUbCheck::warn_and_unconverge);

  REQUIRE(
      apply_set_options(defaults, {"sddp_options.simulation_ub_check=off"}));
  CHECK(defaults.options.sddp_options.simulation_ub_check
        == SimulationUbCheck::off);

  // Unknown value: rejected.
  CHECK_THROWS(std::ignore = gtopt::test_json::planning_from_json_strict(
                   std::string_view {R"({"options":{"sddp_options":{)"
                                     R"("simulation_ub_check":"loud"}}})"}));

  // `simulation_state_mode` (1.4.0, removed in 1.5.0): a 1.4 input still
  // loads; the key is kept only to warn that it is ignored.
  auto legacy = gtopt::test_json::planning_from_json_strict(
      std::string_view {R"({"options":{"sddp_options":{)"
                        R"("simulation_state_mode":"training"}}})"});
  REQUIRE(legacy.options.sddp_options.simulation_state_mode.has_value());
  CHECK(*legacy.options.sddp_options.simulation_state_mode == "training");
  const auto report = validate_planning(legacy);
  CHECK(std::ranges::any_of(report.warnings,
                            [](const std::string& w)
                            {
                              return w.find("simulation_state_mode was removed")
                                  != std::string::npos;
                            }));
}

TEST_CASE("SDDP simulation_ub_check on a spill-degenerate phase"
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
          // The default check warns and un-converges the run when the
          // simulation departs.
          const auto fr =
              run_spill_case(solver, SimulationUbCheck::warn_and_unconverge);
          MESSAGE(solver,
                  " lb=",
                  fr.train_lb,
                  " ub=",
                  fr.train_ub,
                  " sim_ub=",
                  fr.sim_ub);
          CHECK(fr.train_converged);
          // Whether the free vertex leaves the training face depends on the
          // solver's crossover (CPLEX does on this case without a spill
          // cost: 875,234.83 vs 690,563.10 USD); the checks must agree with
          // the bounds either way.
          const bool departs = !rel_close(fr.sim_ub, fr.train_ub, 1e-4);
          MESSAGE(solver, " simulation departs: ", departs);
          if (departs) {
            CHECK(fr.sim_ub > fr.train_ub * (1.0 + 1e-3));
          }
          CHECK(fr.ub_mismatch == departs);
          CHECK(fr.warned == departs);
          CHECK(fr.sim_converged == !departs);

          // warn: the warning, convergence kept.
          const auto fw = run_spill_case(solver, SimulationUbCheck::warn);
          CHECK(fw.ub_mismatch == departs);
          CHECK(fw.warned == departs);
          CHECK(fw.sim_converged);

          // off: no check.
          const auto fo = run_spill_case(solver, SimulationUbCheck::off);
          CHECK_FALSE(fo.ub_mismatch);
          CHECK_FALSE(fo.warned);
          CHECK(fo.sim_converged);
          CHECK(fo.sim_ub == doctest::Approx(fr.sim_ub).epsilon(1e-9));
        });
    if (!ran) {
      MESSAGE("skipped " << solver << " (license)");
    }
  }
}

TEST_CASE(
    "SDDP sampled forward pass resolves the stationary-stop "
    "defaults"
    * doctest::test_suite("solver_matrix"))  // NOLINT
{
  // gtopt 1.5.0: a sampled training forward pass (two drawable apertures
  // in phase 2) uses `stationary_ub_best_filter = clean` unless the user
  // set the filter; a persistent pass keeps the configured default.
  const auto solvers = barrier_solvers();
  if (solvers.empty()) {
    MESSAGE("no barrier solver (cplex/highs) available — skipping");
    return;
  }
  const auto run = [&](ForwardSamplingMode sampling, bool user_set)
  {
    auto planning = gtopt::test_json::planning_from_json(spill_case_json);
    planning.options.lp_matrix_options.solver_name = solvers.front();
    PlanningLP plp(std::move(planning));
    SDDPOptions opts;
    opts.max_iterations = 2;
    opts.enable_api = false;
    opts.apertures = std::vector<Uid> {Uid {1}, Uid {2}};
    opts.forward_sampling = sampling;
    opts.stationary_ub_best_filter = UbBestFilter::none;
    opts.stationary_ub_best_filter_user_set = user_set;
    SDDPMethod sddp(plp, opts);
    REQUIRE(sddp.solve().has_value());
    return std::pair {sddp.forward_pass_sampled(),
                      sddp.options().stationary_ub_best_filter};
  };
  const bool ran = solver_test::run_or_skip_license(
      [&]
      {
        const auto [ap_sampled, ap_filter] =
            run(ForwardSamplingMode::apertures, false);
        CHECK(ap_sampled);
        CHECK(ap_filter == UbBestFilter::clean);

        const auto [user_sampled, user_filter] =
            run(ForwardSamplingMode::apertures, true);
        CHECK(user_sampled);
        CHECK(user_filter == UbBestFilter::none);

        const auto [pe_sampled, pe_filter] =
            run(ForwardSamplingMode::persistent, false);
        CHECK_FALSE(pe_sampled);
        CHECK(pe_filter == UbBestFilter::none);
      });
  if (!ran) {
    MESSAGE("skipped " << solvers.front() << " (license)");
  }
}
