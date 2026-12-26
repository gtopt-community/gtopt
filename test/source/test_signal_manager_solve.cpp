/**
 * @file      test_signal_manager_solve.cpp
 * @brief     Signal manager hooks inside the planning methods and solvers
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * - `SDDPMethod::maybe_signal_checkpoint` (SIGUSR1) and
 *   `signal_status_line` (SIGUSR2) on a solved 3-phase hydro case.
 * - The solver plugin interrupt hook: a stop inside an `InterruptScope`
 *   must not leave the interrupt word raised for the solves that follow
 *   (CPLEX polls it unconditionally).
 */

#include <cstdint>
#include <filesystem>
#include <string>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/signal_manager.hpp>
#include <gtopt/solver_options.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// maximize 3 x1 + 2 x2 s.t. x1 + 2 x2 <= 10, x1 <= 4 (integer), x2 <= 3.
void add_small_mip(LinearInterface& li)
{
  const auto x1 = li.add_col(SparseCol {
      .uppb = 4.0,
      .cost = -3.0,
  });
  const auto x2 = li.add_col(SparseCol {
      .uppb = 3.0,
      .cost = -2.0,
  });
  li.set_integer(x1);
  SparseRow row;
  row[x1] = 1.0;
  row[x2] = 2.0;
  row.uppb = 10.0;
  std::ignore = li.add_row(row);
}

}  // namespace

TEST_CASE("SDDPMethod::maybe_signal_checkpoint saves on request")  // NOLINT
{
  auto& pc = ProcessControl::instance();
  pc.reset_for_testing();

  const auto dir = test::unique_test_dir("sigusr1_checkpoint");
  const auto cuts_file = dir / "cuts" / "sddp_cuts.parquet";

  auto planning = make_3phase_hydro_planning();
  planning.options.output_directory = (dir / "out").string();
  PlanningLP planning_lp(std::move(planning));
  const auto num_scenes = planning_lp.systems().size();
  const std::vector<std::uint8_t> feasible(num_scenes, 1);

  SUBCASE("with a cuts file: saves and consumes the request")
  {
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 1;
    opts.enable_api = false;
    opts.cuts_output_file = cuts_file.string();
    SDDPMethod sddp(planning_lp, opts);
    REQUIRE(sddp.solve().has_value());

    // No request pending: nothing happens.
    CHECK_FALSE(sddp.maybe_signal_checkpoint(IterationIndex {0}, feasible));

    std::filesystem::remove(cuts_file);
    REQUIRE_FALSE(std::filesystem::exists(cuts_file));
    pc.request_checkpoint();
    CHECK(sddp.maybe_signal_checkpoint(IterationIndex {0}, feasible));
    CHECK(std::filesystem::exists(cuts_file));
    // Consumed: a second safe point does not save again.
    CHECK_FALSE(sddp.maybe_signal_checkpoint(IterationIndex {0}, feasible));

    // SIGUSR2 status line of the finished run.
    const auto line = sddp.signal_status_line();
    CHECK(line.starts_with("SDDP iteration "));
    CHECK(line.contains("LB="));
    CHECK(line.contains("UB="));
    CHECK(line.contains("gap="));
    CHECK(line.contains("between passes"));
  }

  SUBCASE("without a cuts file: consumes the request, saves nothing")
  {
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 1;
    opts.enable_api = false;
    SDDPMethod sddp(planning_lp, opts);
    REQUIRE(sddp.solve().has_value());

    pc.request_checkpoint();
    CHECK_FALSE(sddp.maybe_signal_checkpoint(IterationIndex {0}, feasible));
    CHECK_FALSE(pc.take_checkpoint());
  }

  SUBCASE("the SDDP status reporter is gone after solve()")
  {
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 1;
    opts.enable_api = false;
    {
      SDDPMethod sddp(planning_lp, opts);
      REQUIRE(sddp.solve().has_value());
    }
    // The reporter captured `this` of the destroyed method.
    CHECK(pc.collect_status().empty());
  }

  pc.reset_for_testing();
}

TEST_CASE("solver interrupt hook: later solves run after a stop")  // NOLINT
{
  auto& pc = ProcessControl::instance();
  pc.reset_for_testing();

  {
    // A stop during an armed solve: the backend may return at once
    // (interrupted) or finish; either is fine for this tiny MIP.
    const ProcessControl::InterruptScope scope;
    pc.request_stop(StopLevel::fast, "test");
    REQUIRE(solver_interrupt_requested());
    LinearInterface li;
    add_small_mip(li);
    std::ignore = li.initial_solve(SolverOptions {});
    if (!li.is_optimal()) {
      // Interrupted: no algorithm fallback is tried (each would be
      // interrupted at once too).
      CHECK(li.solver_stats().fallback_solves == 0);
    }
  }
  // The scope closed: the word is down, so a solve of the same process
  // (another cascade level, a post-run check) is not aborted.
  CHECK_FALSE(solver_interrupt_requested());

  LinearInterface li;
  add_small_mip(li);
  const auto result = li.initial_solve(SolverOptions {});
  REQUIRE(result.has_value());
  CHECK(result.value_or(-1) == 0);
  // x1 = 4, x2 = 3: objective -18 (minimisation of the negated costs).
  CHECK(li.get_obj_value_raw() == doctest::Approx(-18.0));
  CHECK(li.has_usable_solution());

  pc.reset_for_testing();
}

TEST_CASE("LinearInterface::has_usable_solution")  // NOLINT
{
  LinearInterface li;
  add_small_mip(li);
  // Never solved: nothing to write (an interrupted monolithic cell that
  // never reached a feasible point looks the same to the exit code).
  CHECK_FALSE(li.has_usable_solution());
  REQUIRE(li.initial_solve(SolverOptions {}).has_value());
  CHECK(li.has_usable_solution());
}
