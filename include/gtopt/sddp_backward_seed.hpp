// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      sddp_backward_seed.hpp
 * @brief     Seed basis of the first solve of a backward aperture chain,
 *            and the per-cell slow-warm guard of the backward pass
 * @date      2026-12-18
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The backward pass solves the apertures of one (scene, phase) cell in
 * series on one LP clone (`aperture_chunk_mode = per_scene`; `chunked` /
 * `per_aperture` cut the list into several chains).  Apertures differ in
 * the stochastic data only — inflow column bounds and equality-row RHS
 * (`update_aperture`) — which keeps the resident basis dual feasible, so
 * every solve after a chain's first is a warm dual simplex.  The FIRST
 * solve of the chain has no resident basis: these helpers decide which
 * saved basis seeds it (`BackwardSeedSource`), and the guard sends a cell
 * whose seeded starts are slow back to a cold start.
 *
 * The bases and the guard live in `PhaseStateInfo`, not on the LP, so they
 * survive a low_memory release / reload; appended cut rows enter the basis
 * slack basic (`reconcile_basis`).
 */

#pragma once

#include <memory>

#include <gtopt/basis.hpp>
#include <gtopt/basis_slot.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_forward_crossover.hpp>
#include <gtopt/solver_options.hpp>

namespace gtopt
{

/// Which saved bases a cell's backward chain start reads and writes.
struct BackwardSeedPlan
{
  /// Seed from this iteration's forward basis of the cell.
  bool seed_from_forward {false};
  /// Seed from the previous iteration's first-aperture basis of the cell.
  bool seed_from_previous {false};
  /// Capture the chain's first-aperture basis for the next iteration
  /// (`PhaseStateInfo::aperture_warm_basis`).  The first solve without a
  /// seed is then the cold anchor (barrier + primal crossover).
  bool capture_first {false};
  /// Free a stale first-aperture basis (the forward basis is the seed).
  bool free_previous {false};
};

/// Resolve the seed plan of a cell's backward chain start.
///
/// @param source               `backward_seed_source`
/// @param mode                 effective `basis_cross_mode`
/// @param aperture_seed_basis  `aperture_seed_basis` (read under `auto`)
/// @param vertex_mode          the aperture solve mode has a basis (every
///                             mode except `reduced_cost`)
[[nodiscard]] constexpr BackwardSeedPlan backward_seed_plan(
    BackwardSeedSource source,
    BasisCrossMode mode,
    bool aperture_seed_basis,
    bool vertex_mode) noexcept
{
  if (!vertex_mode) {
    return {};
  }
  switch (source) {
    case BackwardSeedSource::forward:
      return {.seed_from_forward = true, .free_previous = true};
    case BackwardSeedSource::previous:
      return {.seed_from_previous = true, .capture_first = true};
    case BackwardSeedSource::none:
      return {};
    case BackwardSeedSource::automatic:
      break;
  }
  if (mode == BasisCrossMode::forward_to_backward
      || mode == BasisCrossMode::full_cross)
  {
    return {.seed_from_forward = true, .free_previous = true};
  }
  if (aperture_seed_basis) {
    return {.seed_from_previous = true, .capture_first = true};
  }
  // Nothing else asked for: the forward basis (default since 2026-12-19;
  // before, no seed — the CPLEX default path solved every chain start
  // with barrier).  Measured on Guatemala sddp_plp_2025-2026 with
  // basis_cross_mode off: a much faster backward pass from iteration 2 on,
  // identical bounds; the previous first-aperture basis was slower.
  return {.seed_from_forward = true, .free_previous = true};
}

/// Whether the forward pass captures each cell's basis: a forward seeding
/// `basis_cross_mode` (warm / forward_to_backward / full_cross), an
/// explicit `backward_seed_source = forward`, or `auto` when its plan
/// seeds from the forward basis AND the forward solve ended on a vertex
/// (@p forward_vertex).  `auto` never asks the forward pass for a vertex
/// of its own (`forward_capture_mode`): with an interior forward
/// (`forward_crossover_with_simulation = false` and no other vertex
/// consumer) there is no basis to read and the chain start stays cold.
/// The default forward is a vertex (crossover on for the simulation
/// pass, then the warm dual simplex), so `auto` seeds there.
[[nodiscard]] constexpr bool forward_basis_captured(
    BasisCrossMode mode,
    BackwardSeedSource source,
    bool aperture_seed_basis,
    bool forward_vertex = true) noexcept
{
  if (forward_basis_needed(mode) || source == BackwardSeedSource::forward) {
    return true;
  }
  return forward_vertex
      && backward_seed_plan(source, mode, aperture_seed_basis, true)
             .seed_from_forward;
}

/// The `basis_cross_mode` the forward crossover rule
/// (`resolve_forward_solver_options`) sees: a mode that does not capture the
/// forward basis is read as `forward_to_backward` under an explicit
/// `backward_seed_source = forward`, so the forward solve crosses over to a
/// vertex basis.  `auto` leaves the mode alone: its default seed rides on
/// a vertex the forward has anyway, and never changes the forward
/// crossover policy or its log line.
[[nodiscard]] constexpr BasisCrossMode forward_capture_mode(
    BasisCrossMode mode, BackwardSeedSource source) noexcept
{
  if (!forward_basis_needed(mode) && source == BackwardSeedSource::forward) {
    return BasisCrossMode::forward_to_backward;
  }
  return mode;
}

/// The seed of a cell's backward chain start: nullptr = cold start.
///
/// @param plan              `backward_seed_plan`
/// @param forward_basis     the cell's forward basis (this iteration)
/// @param previous_basis    the cell's first-aperture basis (last iteration)
/// @param guard_allows      the backward warm guard lets the cell seed
[[nodiscard]] constexpr const Basis* select_backward_seed(
    const BackwardSeedPlan& plan,
    const Basis& forward_basis,
    const Basis& previous_basis,
    bool guard_allows) noexcept
{
  if (!guard_allows) {
    return nullptr;
  }
  if (plan.seed_from_forward && !forward_basis.empty()) {
    return &forward_basis;
  }
  if (plan.seed_from_previous && !previous_basis.empty()) {
    return &previous_basis;
  }
  return nullptr;
}

/// `select_backward_seed` over the cell's `BasisSlot`s: the same choice,
/// returning the chosen basis (unpacked when the slot is packed, the
/// resident one otherwise; nullptr = cold start).  Only the chosen slot is
/// unpacked.
[[nodiscard]] inline std::shared_ptr<const Basis> select_backward_seed(
    const BackwardSeedPlan& plan,
    const BasisSlot& forward_basis,
    const BasisSlot& previous_basis,
    bool guard_allows)
{
  if (!guard_allows) {
    return nullptr;
  }
  if (plan.seed_from_forward && !forward_basis.empty()) {
    return forward_basis.view();
  }
  if (plan.seed_from_previous && !previous_basis.empty()) {
    return previous_basis.view();
  }
  return nullptr;
}

/// Solver options of a warm (seeded or basis-resident) aperture solve:
/// advanced basis + dual simplex (the aperture deltas keep the basis dual
/// feasible) + presolve as `aperture_warm_presolve` says (CPLEX keeps the
/// basis through presolve; HiGHS drops it, so leave it off there).  The
/// backend adds its warm-start sibling (`cplex_warmstart.prm`,
/// `highs_warmstart.opts`).
[[nodiscard]] constexpr SolverOptions aperture_warm_options(
    SolverOptions opts, bool warm_presolve) noexcept
{
  opts.advanced_basis = true;
  opts.algorithm = LPAlgo::dual;
  opts.presolve = warm_presolve;
  return opts;
}

/// Solver options of the cold anchor: the first solve of a chain that
/// captures its basis but has no seed (iteration 1 under
/// `backward_seed_source = previous` / `aperture_seed_basis`) — barrier +
/// primal crossover, forced over a `.prm`-pinned method, for a
/// deterministic vertex basis fast.
[[nodiscard]] constexpr SolverOptions aperture_cold_anchor_options(
    SolverOptions opts) noexcept
{
  opts.algorithm = LPAlgo::barrier;
  opts.crossover = CrossoverMode::primal;
  opts.force_barrier_crossover = true;
  return opts;
}

/// First solve of an aperture chain, timed for the backward warm guard
/// (`backward_warm_fallback_ratio`).  Written by the cell's first chain
/// only, after an optimal solve.
struct ApertureChainStartTiming
{
  bool solved {false};  ///< an optimal first solve was timed
  bool warm {false};  ///< it started from an installed seed basis
  double solve_s {0.0};  ///< wall seconds, retries included
};

/// Record one backward chain start in the cell's guard (same rule as the
/// forward guard, `forward_warm_guard_note`).  A cell whose chain starts
/// were always seeded (the forward basis is there from iteration 1) has no
/// cold backward reference: the cell's cold FORWARD solve time
/// (@p fallback_cold_s, same LP) stands in for it until a cold backward
/// start records its own.
///
/// Returns true when this start armed a cold start for the next iteration.
constexpr bool backward_warm_guard_note(ForwardWarmGuard& guard,
                                        bool warm,
                                        double solve_s,
                                        double ratio,
                                        double fallback_cold_s) noexcept
{
  if (warm && guard.cold_solve_s <= 0.0 && fallback_cold_s > 0.0) {
    guard.cold_solve_s = fallback_cold_s;
  }
  return forward_warm_guard_note(guard, warm, solve_s, ratio);
}

}  // namespace gtopt
