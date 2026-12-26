// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_sddp_backward_coeff_consistency.cpp
 * @brief     The backward / aperture LPs of an SDDP iteration keep the
 *            volume-dependent coefficients the forward LP solved with.
 *
 * The forward pass re-evaluates the turbine production factor of a
 * (scene, phase) before solving it.  The cut of that cell is a supporting
 * hyperplane of THAT LP's value function, so the backward / aperture
 * solves must not re-evaluate the factor at the forward solution
 * (`SddpOptions::backward_update_lp`, default false).  The legacy `true`
 * re-evaluates it and the coefficient moves between the passes.
 */

#include <cmath>
#include <optional>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reservoir_production_factor_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

/// 2-scene, 3-phase hydro fixture with a strongly volume-dependent
/// production factor on the turbine (0.5 + 0.01 V, capped at 2.5).
auto make_pfac_planning() -> Planning
{
  auto planning = make_2scene_3phase_hydro_planning(0.5, 0.5);
  // Built-in waterway turbine (owns its flow column and conversion row):
  // the production-factor update only touches that row.  ``ww1`` stays as
  // a spill path.
  auto& tur = planning.system.turbine_array.front();
  tur.waterway = std::nullopt;
  tur.junction_a = Uid {1};
  tur.junction_b = Uid {2};
  tur.capacity = 100.0;
  tur.main_reservoir = Uid {1};
  planning.system.reservoir_production_factor_array = {
      {
          .uid = Uid {1},
          .name = "pfac1",
          .turbine = Uid {1},
          .reservoir = Uid {1},
          .mean_production_factor = 1.5,
          .segments =
              {
                  {.volume = 0.0, .slope = 0.01, .constant = 0.5},
                  {.volume = 200.0, .slope = 0.0, .constant = 2.5},
              },
      },
  };
  return planning;
}

/// Turbine-conversion flow coefficient of (scene 0, phase 1), first block.
auto phase1_coeff(PlanningLP& plp) -> std::optional<double>
{
  auto& sys = plp.system(SceneIndex {0}, PhaseIndex {1});
  auto& effs = sys.elements<ReservoirProductionFactorLP>();
  if (effs.empty()) {
    return std::nullopt;
  }
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto& bmap = effs.front().coeff_indices_at(scenario.uid(), stage.uid());
  if (bmap.empty()) {
    return std::nullopt;
  }
  const auto& ci = bmap.begin()->second;
  return sys.linear_interface().get_coeff(ci.row, ci.col);
}

struct CoeffPair
{
  std::optional<double> after_forward;
  std::optional<double> after_backward;
};

auto run_one_iteration(const std::string& solver, bool backward_update_lp)
    -> CoeffPair
{
  auto planning = make_pfac_planning();
  planning.options.lp_matrix_options.solver_name = solver;
  PlanningLP plp(std::move(planning));

  SDDPOptions sddp_opts = gtopt::test::engine_sddp_options();
  sddp_opts.max_iterations = 1;
  sddp_opts.enable_api = false;
  sddp_opts.apertures = std::nullopt;  // the scenarios are the apertures
  sddp_opts.aperture_solve_mode = ApertureSolveMode::warm;
  sddp_opts.low_memory_mode = LowMemoryMode::off;
  sddp_opts.backward_update_lp = backward_update_lp;

  SDDPMethod sddp(plp, sddp_opts);
  CoeffPair out;
  bool iteration_done = false;
  sddp.set_forward_phase_observer(
      [&](SceneIndex scene, PhaseIndex phase)
      {
        // Fires before phase 2 is solved: phase 1 has just been updated
        // and solved by the forward pass.
        if (!iteration_done && scene == SceneIndex {0}
            && phase == PhaseIndex {2}) {
          out.after_forward = phase1_coeff(plp);
        }
      });
  sddp.set_iteration_callback(
      [&](const SDDPIterationResult& /*r*/)
      {
        if (!iteration_done) {
          out.after_backward = phase1_coeff(plp);
          iteration_done = true;
        }
        return false;
      });

  auto results = sddp.solve();
  REQUIRE(results.has_value());
  return out;
}

}  // namespace

TEST_CASE(  // NOLINT
    "SddpOptions::backward_update_lp defaults to nullopt and merges")
{
  SddpOptions base;
  CHECK_FALSE(base.backward_update_lp.has_value());

  SddpOptions over;
  over.backward_update_lp = true;
  base.merge(std::move(over));
  CHECK(base.backward_update_lp.value_or(false));

  auto planning = make_pfac_planning();
  const PlanningLP plp(std::move(planning));
  CHECK_FALSE(plp.options().sddp_backward_update_lp());
}

TEST_CASE(  // NOLINT
    "SDDP backward keeps the forward turbine coefficients (default)")
{
  const auto solver = pick_non_mindopt_solver();
  if (solver.empty()) {
    MESSAGE("Skipping — only MindOpt available (see pick_non_mindopt_solver)");
    return;
  }

  const auto consistent =
      run_one_iteration(solver, /*backward_update_lp=*/false);
  REQUIRE(consistent.after_forward.has_value());
  REQUIRE(consistent.after_backward.has_value());
  CHECK(consistent.after_backward.value_or(0.0)
        == doctest::Approx(consistent.after_forward.value_or(1.0)));

  // Legacy: the backward re-evaluates the factor at the forward solution
  // of the cell, which moved the reservoir, so the coefficient changes.
  const auto legacy = run_one_iteration(solver, /*backward_update_lp=*/true);
  REQUIRE(legacy.after_forward.has_value());
  REQUIRE(legacy.after_backward.has_value());
  CHECK(consistent.after_forward.value_or(0.0)
        == doctest::Approx(legacy.after_forward.value_or(1.0)));
  CHECK(std::abs(legacy.after_backward.value_or(0.0)
                 - legacy.after_forward.value_or(0.0))
        > 1e-6);
}
