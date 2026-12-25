// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_barrier_solver_default.cpp
 * @brief     barrier_solver auto: HiPO in monolithic, IPX in SDDP (#1111)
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
    "barrier_solver: auto is HiPO in monolithic and IPX in SDDP")
{
  SUBCASE("default (unset): HiPO in monolithic, IPX in both SDDP passes")
  {
    const PlanningOptionsLP plp {};
    CHECK(resolve_barrier_solver(plp.monolithic_solver_options().barrier_solver)
          == BarrierSolver::hipo);
    CHECK(
        resolve_barrier_solver(plp.sddp_forward_solver_options().barrier_solver)
        == BarrierSolver::ipx);
    CHECK(resolve_barrier_solver(
              plp.sddp_backward_solver_options().barrier_solver)
          == BarrierSolver::ipx);
  }
  SUBCASE("explicit auto is the default")
  {
    PlanningOptions po;
    po.solver_options.barrier_solver = BarrierSolver::automatic;
    const PlanningOptionsLP plp(po);
    CHECK(plp.monolithic_solver_options().barrier_solver
          == BarrierSolver::hipo);
    CHECK(
        resolve_barrier_solver(plp.sddp_forward_solver_options().barrier_solver)
        == BarrierSolver::ipx);
  }
  SUBCASE("explicit ipx wins, global or monolithic only")
  {
    PlanningOptions global;
    global.solver_options.barrier_solver = BarrierSolver::ipx;
    CHECK(PlanningOptionsLP(global).monolithic_solver_options().barrier_solver
          == BarrierSolver::ipx);

    PlanningOptions mono;
    mono.monolithic_options.solver_options =
        SolverOptions {.barrier_solver = BarrierSolver::ipx};
    CHECK(PlanningOptionsLP(mono).monolithic_solver_options().barrier_solver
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
          == BarrierSolver::hipo);
  }
}
