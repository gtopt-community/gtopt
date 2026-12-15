// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_state_reader_nonoptimal.cpp
 * @brief     State-reader fallback after non-optimal solves only: the
 *            initial value, logged at DEBUG, not the "solved state was
 * dropped" warning 
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * In an SDDP forward pass a phase that went elastic is re-entered after
 * the backtrack; its `update_lp` runs before the phase's first OPTIMAL
 * solve, so no efin StateVariable exists yet and the case eini is the
 * only estimate (the same under every low_memory mode).  The warning
 * "although the LP was solved ... the solved state was dropped" counted
 * the infeasible attempt as a solve and reported a data-flow bug that
 * did not exist (seen on CEN plp_2y, Reservoir:65 RALCO, low_memory =
 * compress).
 *
 *: the elastic path folds the clone's SolverStats (with its
 * OPTIMAL solve) into the phase LP (`merge_solver_stats`), so counting
 * solves in `solver_stats()` still fired the warning on the re-entry.
 * The reader now counts `LinearInterface::own_optimal_solves()`, which a
 * merge never feeds, and `state_reader_dropped_count()` counts real drops.
 */

#include <array>
#include <cstddef>
#include <tuple>

#include <doctest/doctest.h>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/update_context.hpp>

#include "log_capture.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

TEST_CASE(  // NOLINT
    "state reader fallback - non-optimal solves only: initial value, DEBUG, "
    "no 'solved state was dropped' warning")
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (reg.available_solvers().empty()) {
    MESSAGE("skip: no LP solver plugin available");
    return;
  }

  PlanningLP planning_lp(make_nphase_simple_hydro_planning(2));
  auto& sys = planning_lp.system(first_scene_index(), PhaseIndex {1});
  auto& li = sys.linear_interface();
  const auto& rsv = sys.elements<ReservoirLP>().front();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto cache = make_reservoir_ref_cache(rsv, scenario, stage);

  SUBCASE("never solved: initial value, silent")
  {
    const test::LogCapture logs;
    CHECK(physical_efin_from_cache(sys, scenario, stage, cache)
          == doctest::Approx(cache.default_volume));
    CHECK_FALSE(logs.contains("state reader"));
  }

  SUBCASE("only an infeasible solve: initial value at DEBUG, no warning")
  {
    // efin far above what eini (<= capacity) + inflow can reach
    const std::array<ColIndex, 1> idx {cache.efin_col};
    const std::array<char, 1> lu {'B'};
    const std::array<double, 1> val {1.0e6};
    li.set_col_bounds(idx, lu, val);
    CHECK_FALSE(li.resolve().has_value());
    REQUIRE_FALSE(li.is_optimal());
    CHECK(li.solver_stats().infeasible_count >= 1);
    CHECK(li.own_optimal_solves() == 0);

    const auto dropped_before = state_reader_dropped_count().load();
    const test::LogCapture logs;
    CHECK(physical_efin_from_cache(sys, scenario, stage, cache)
          == doctest::Approx(cache.default_volume));
    CHECK_FALSE(logs.contains("the solved state was dropped"));
    CHECK(logs.contains("so far were non-optimal"));
    CHECK(state_reader_dropped_count().load() == dropped_before);
  }

  SUBCASE(
      "infeasible solve + merged elastic-clone stats: still no warning "
      "(#920)")
  {
    const std::array<ColIndex, 1> idx {cache.efin_col};
    const std::array<char, 1> lu {'B'};
    const std::array<double, 1> val {1.0e6};
    li.set_col_bounds(idx, lu, val);
    CHECK_FALSE(li.resolve().has_value());
    REQUIRE_FALSE(li.is_optimal());

    // What `SDDPMethod::elastic_solve` folds back: the clone's one
    // optimal resolve.  It makes the merged counters look "solved".
    SolverStats clone_stats;
    clone_stats.resolve_calls = 1;
    sys.merge_solver_stats(clone_stats);
    const auto& stats = li.solver_stats();
    CHECK(stats.initial_solve_calls + stats.resolve_calls
          > stats.infeasible_count);
    CHECK(li.own_optimal_solves() == 0);

    const auto dropped_before = state_reader_dropped_count().load();
    const test::LogCapture logs;
    CHECK(physical_efin_from_cache(sys, scenario, stage, cache)
          == doctest::Approx(cache.default_volume));
    CHECK_FALSE(logs.contains("the solved state was dropped"));
    CHECK(logs.contains("so far were non-optimal"));
    CHECK(state_reader_dropped_count().load() == dropped_before);
  }

  SUBCASE("optimal solve: read from the LP; a missing value is counted")
  {
    REQUIRE(li.resolve().has_value());
    REQUIRE(li.is_optimal());
    CHECK(li.own_optimal_solves() == 1);
    const auto own = li.own_optimal_solves();

    // A merge never adds to the LP's own optimal solves.
    SolverStats clone_stats;
    clone_stats.resolve_calls = 3;
    sys.merge_solver_stats(clone_stats);
    CHECK(li.own_optimal_solves() == own);

    // The reader finds the solved value: no fallback, nothing counted.
    const auto dropped_before = state_reader_dropped_count().load();
    std::ignore = physical_efin_from_cache(sys, scenario, stage, cache);
    CHECK(state_reader_dropped_count().load() == dropped_before);

    // The fallback after an own optimal solve is a real drop: counted on
    // every call (the warning itself fires once per process).
    for (std::size_t i = 0; i < 2; ++i) {
      CHECK(initial_state_fallback(sys,
                                   scenario,
                                   stage,
                                   ReservoirLP::Element::class_name,
                                   rsv.uid(),
                                   ReservoirLP::EfinName,
                                   cache.default_volume)
            == doctest::Approx(cache.default_volume));
    }
    CHECK(state_reader_dropped_count().load() == dropped_before + 2);
  }
}
