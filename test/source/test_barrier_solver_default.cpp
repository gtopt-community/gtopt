// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_barrier_solver_default.cpp
 * @brief     barrier_solver auto = IPX in every method; HiPO opt-in (#1111)
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/solver_enums.hpp>
#include <gtopt/solver_options.hpp>

using namespace gtopt;

TEST_CASE("resolve_barrier_solver: auto and unset are IPX")  // NOLINT
{
  static_assert(resolve_barrier_solver(std::nullopt) == BarrierSolver::ipx);
  static_assert(resolve_barrier_solver(BarrierSolver::automatic)
                == BarrierSolver::ipx);
  static_assert(resolve_barrier_solver(BarrierSolver::ipx)
                == BarrierSolver::ipx);
  static_assert(resolve_barrier_solver(BarrierSolver::hipo)
                == BarrierSolver::hipo);
  CHECK(resolve_barrier_solver(std::nullopt) == BarrierSolver::ipx);
}

TEST_CASE(  // NOLINT
    "barrier_solver: monolithic and SDDP passes resolve the same way")
{
  SUBCASE("default (unset): IPX in monolithic and in both SDDP passes")
  {
    const PlanningOptionsLP plp {};
    CHECK(resolve_barrier_solver(plp.monolithic_solver_options().barrier_solver)
          == BarrierSolver::ipx);
    CHECK(
        resolve_barrier_solver(plp.sddp_forward_solver_options().barrier_solver)
        == BarrierSolver::ipx);
    CHECK(resolve_barrier_solver(
              plp.sddp_backward_solver_options().barrier_solver)
          == BarrierSolver::ipx);
  }
  SUBCASE("explicit hipo: HiPO everywhere")
  {
    PlanningOptions po;
    po.solver_options.barrier_solver = BarrierSolver::hipo;
    const PlanningOptionsLP plp(po);
    CHECK(resolve_barrier_solver(plp.monolithic_solver_options().barrier_solver)
          == BarrierSolver::hipo);
    CHECK(
        resolve_barrier_solver(plp.sddp_forward_solver_options().barrier_solver)
        == BarrierSolver::hipo);
    CHECK(resolve_barrier_solver(
              plp.sddp_backward_solver_options().barrier_solver)
          == BarrierSolver::hipo);
  }
  SUBCASE("per-pass hipo on the SDDP forward only")
  {
    PlanningOptions po;
    po.sddp_options.forward_solver_options =
        SolverOptions {.barrier_solver = BarrierSolver::hipo};
    const PlanningOptionsLP plp(po);
    CHECK(
        resolve_barrier_solver(plp.sddp_forward_solver_options().barrier_solver)
        == BarrierSolver::hipo);
    CHECK(resolve_barrier_solver(
              plp.sddp_backward_solver_options().barrier_solver)
          == BarrierSolver::ipx);
    CHECK(resolve_barrier_solver(plp.monolithic_solver_options().barrier_solver)
          == BarrierSolver::ipx);
  }
}
