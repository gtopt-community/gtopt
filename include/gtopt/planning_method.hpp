/**
 * @file      planning_method.hpp
 * @brief     Abstract interface for planning methods and factory function
 * @date      2026-03-09
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Provides a common interface for different solving strategies used by
 * PlanningLP::resolve().  The built-in implementations are:
 *
 * - **MonolithicMethod** (monolithic_method.hpp) – solves each (scene,
 *   phase) LP independently in parallel using the adaptive work pool
 *   (the default).
 *
 * - **SDDPPlanningMethod** (sddp_method.hpp) – wraps SDDPMethod with
 *   iterative forward/backward Benders decomposition across phases and
 *   scenes.
 *
 * - **CascadePlanningMethod** (cascade_method.hpp) – multi-level cascade
 *   decomposition with progressive refinement.
 *
 * The solver type is selected via the `method` option in the JSON
 * options block (`"monolithic"`, `"sddp"`, or `"cascade"`).
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <expected>
#include <memory>

#include <gtopt/error.hpp>
#include <gtopt/solver_options.hpp>

namespace gtopt
{

class PlanningLP;

// ─── PlanningMethod interface ───────────────────────────────────────────────

/**
 * @class PlanningMethod
 * @brief Abstract interface for planning problem solvers
 *
 * All solvers take a mutable reference to a PlanningLP and solve its LP
 * subproblems.  The return value is the number of successfully processed
 * scenes (or an error).
 */
class PlanningMethod
{
public:
  PlanningMethod() = default;
  virtual ~PlanningMethod() = default;

  PlanningMethod(const PlanningMethod&) = delete;
  PlanningMethod& operator=(const PlanningMethod&) = delete;
  PlanningMethod(PlanningMethod&&) = default;
  PlanningMethod& operator=(PlanningMethod&&) = default;

  /**
   * @brief Solve the planning problem
   * @param planning_lp The LP model to solve (modified in place)
   * @param opts Solver options for individual LP subproblems
   * @return Number of scenes processed, or an error
   */
  [[nodiscard]] virtual auto solve(PlanningLP& planning_lp,
                                   const SolverOptions& opts)
      -> std::expected<int, Error> = 0;
};

// ─── Phase-count rule of the multi-phase methods ────────────────────────────

/// Phases a planning runs for a `simulation.phase_array` of
/// `phase_array_size` entries: an empty array is one default phase
/// (`SimulationLP`'s `create_phase_array`).
[[nodiscard]] constexpr std::size_t effective_num_phases(
    std::size_t phase_array_size) noexcept
{
  return std::max<std::size_t>(phase_array_size, 1);
}

/// True when a multi-phase method (`sddp`, `cascade`) runs as the
/// monolithic solver instead: it needs at least 2 phases.  `num_phases`
/// counts the phases as `effective_num_phases()` does; `0` means
/// "unknown" (`make_planning_method`'s default) and keeps the requested
/// method.  The one rule shared by `make_planning_method()` and
/// `cascade_deferred_base_reason()`, so the two never drift apart.
[[nodiscard]] constexpr bool multi_phase_method_runs_monolithic(
    std::size_t num_phases) noexcept
{
  return num_phases == 1;
}

// ─── Factory ────────────────────────────────────────────────────────────────

class PlanningOptionsLP;

/**
 * @brief Create a solver instance based on options
 * @param options The PlanningOptionsLP with all resolved SDDP configuration
 * @param num_phases Number of phases in the simulation (used to validate
 *        SDDP requirements; falls back to monolithic when < 2)
 * @return Unique pointer to the selected solver
 */
[[nodiscard]] std::unique_ptr<PlanningMethod> make_planning_method(
    const PlanningOptionsLP& options, size_t num_phases = 0);

}  // namespace gtopt
