// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cascade_identical_levels.cpp
 * @brief     D2 — a cascade of IDENTICAL levels inherits cuts with zero
 *            bound excess
 *
 * Safety net for the whole class "the coarse level is not a relaxation
 * of the fine one" (uplift lossfactor, option traps, discount
 * mismatches): with two levels solving the SAME system under the SAME
 * model_options and `inherit_optimality_cuts = -1`, the inherited cuts
 * are exactly the level's own cuts, so the inherited-bound check must
 * report `lb_check_failed == false` — any excess above tolerance is a
 * code bug, not a configuration issue.
 *
 * Related positive case: a coarse level with `use_kirchhoff = false`
 * feeding a fine level with `use_kirchhoff = true` is a genuine
 * relaxation, so it must not warn either.
 *
 * Parametrised over d ∈ {0.0, 0.08}: identical levels with identical
 * discounting must transfer cuts with no re-discount drift.
 *
 * Synthetic inline case (2 buses, 1 line, hydro + reservoir, 3 phases)
 * from the shared cascade fixtures.
 */

#include <cmath>

#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/planning_lp.hpp>

#include "cascade_helpers.hpp"
#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] auto run_two_levels(Planning planning,
                                  ModelOptions l0_options,
                                  ModelOptions l1_options)
    -> std::vector<CascadeLevelStats>
{
  CascadeOptions cascade;
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"L0"},
          .model_options = std::move(l0_options),
          .sddp_options =
              CascadeLevelMethod {.max_iterations = OptInt {4},
                                  .convergence_tol = OptReal {1e-6}},
      },
      CascadeLevel {
          .name = OptName {"L1"},
          .model_options = std::move(l1_options),
          .sddp_options =
              CascadeLevelMethod {.max_iterations = OptInt {4},
                                  .convergence_tol = OptReal {1e-6}},
          .transition =
              CascadeTransition {.inherit_optimality_cuts = OptInt {-1}},
      },
  };

  PlanningLP planning_lp(std::move(planning));
  CascadePlanningMethod solver(gtopt::test::engine_sddp_options(),
                               std::move(cascade));
  const SolverOptions lp_opts;
  REQUIRE(solver.solve(planning_lp, lp_opts).has_value());
  REQUIRE(solver.level_stats().size() == 2);
  return solver.level_stats();
}

}  // namespace

TEST_CASE(
    "D2: identical cascade levels inherit cuts with zero bound "
    "excess")  // NOLINT
{
  for (const double d : {0.0, 0.08}) {
    CAPTURE(d);

    // ── Identical levels (trivial relaxation) ─────────────────────
    auto planning = make_3phase_2bus_hydro_planning();
    if (d > 0.0) {
      planning.simulation.annual_discount_rate = d;
    }
    const auto stats =
        run_two_levels(std::move(planning), ModelOptions {}, ModelOptions {});
    const auto& inh = stats[1].inherited;
    CAPTURE(inh.first_lower_bound);
    CAPTURE(inh.first_upper_bound);
    CHECK(inh.loaded);
    CHECK(inh.installed > 0);
    CHECK_FALSE(inh.lb_check_failed);
    CHECK_FALSE(inherited_bound_excess(
                    inh.first_lower_bound, inh.first_upper_bound, 1e-4)
                    .has_value());
    CHECK(inh.first_lower_bound <= inh.first_upper_bound * (1.0 + 1e-6));

    // ── Genuine relaxation: L0 lossless-kirchhoff, L1 kirchhoff ───
    auto relaxed = make_3phase_2bus_hydro_planning();
    if (d > 0.0) {
      relaxed.simulation.annual_discount_rate = d;
    }
    const auto relaxed_stats =
        run_two_levels(std::move(relaxed),
                       ModelOptions {.use_kirchhoff = OptBool {false}},
                       ModelOptions {.use_kirchhoff = OptBool {true}});
    const auto& relaxed_inh = relaxed_stats[1].inherited;
    CAPTURE(relaxed_inh.first_lower_bound);
    CAPTURE(relaxed_inh.first_upper_bound);
    CHECK(relaxed_inh.loaded);
    CHECK_FALSE(relaxed_inh.lb_check_failed);
    CHECK(relaxed_inh.first_lower_bound
          <= relaxed_inh.first_upper_bound * (1.0 + 1e-6));
  }
}
