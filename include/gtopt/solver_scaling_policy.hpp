/**
 * @file      solver_scaling_policy.hpp
 * @brief     Resolution of the default `SolverScaling::auto_equilibrated`
 * @date      2026-12-17
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * gtopt equilibrates the LP it hands to the solver
 * (`lp_matrix_options.equilibration_method`: Ruiz for multi-bus Kirchhoff,
 * row_max otherwise).  On a monolithic LP that equilibration is complete,
 * and a second scaling pass by the solver was measured to cost time and
 * numerical rejections: HiGHS dual simplex 1.6-2.8x faster with
 * `simplex_scale_strategy = 0` (CEN PCP 24 h 248 -> 88 s, Santiago VAD
 * 1.75x), cuOpt PDLP converging only with Curtis-Reid scaling off.  SDDP
 * phase LPs are NOT fully equilibrated (cut rows normalised on the alpha
 * pivot, `pin_scale` rows): there the solver's scaling still pays, and
 * CPLEX is better with its own scaling everywhere.
 *
 * The default `auto_equilibrated` (and an unset `scaling`) therefore
 * resolves per solve:
 *
 *   none       when the LP was equilibrated by gtopt, carries no cut
 *              rows, the planning method is monolithic and the backend
 *              reports a measured gain
 *              (`SolverBackend::skip_scaling_when_equilibrated`);
 *   otherwise  the backend's own default (`optimal_options().scaling`,
 *              `automatic` for every backend that honours the option).
 *
 * `auto_equilibrated_with_cuts` (opt-in) drops the cut-row condition: a
 * monolithic LP with boundary / hot-start cut rows (few rows, normalised
 * on their alpha pivot by `add_row`) still resolves to `none`.  Kept out
 * of the default until HiGHS simplex is measured on such LPs; cuOpt PDLP
 * on the CEN PCP week with boundary cuts converged in 24 s with it and
 * stalled at a 1e-3 relative gap after 1300 s without it.
 *
 * An explicit `none` / `automatic` / `aggressive` is never changed.  A
 * fallback retry of an LP whose auto mode gave `none` runs with
 * `automatic` (stable first): `fallback_solver_scaling`.
 *
 * Pure functions, so the whole table is unit-testable without a solver.
 */

#pragma once

#include <optional>

#include <gtopt/solver_enums.hpp>

namespace gtopt
{

/// True when @p scaling asks for the equilibration-aware default: unset,
/// `auto_equilibrated` or `auto_equilibrated_with_cuts`.
[[nodiscard]] constexpr bool is_auto_solver_scaling(
    std::optional<SolverScaling> scaling) noexcept
{
  return !scaling.has_value() || *scaling == SolverScaling::auto_equilibrated
      || *scaling == SolverScaling::auto_equilibrated_with_cuts;
}

/// True when the auto mode @p scaling ignores the cut-row condition
/// (`auto_equilibrated_with_cuts`).
[[nodiscard]] constexpr bool auto_scaling_ignores_cut_rows(
    std::optional<SolverScaling> scaling) noexcept
{
  return scaling == SolverScaling::auto_equilibrated_with_cuts;
}

/// The facts the auto mode decides on, gathered by `LinearInterface`.
struct SolverScalingContext
{
  /// gtopt equilibrated the LP (`equilibration_method != none`).
  bool equilibrated {false};
  /// The LP holds rows added after the structural build (SDDP / boundary
  /// cuts): those are not equilibrated by design.
  bool has_cut_rows {false};
  /// The planning method allows the skip (monolithic only; SDDP and
  /// cascade phase LPs keep the solver's scaling).
  bool method_allows_skip {false};
  /// `SolverBackend::skip_scaling_when_equilibrated` for the options of
  /// this solve.
  bool backend_skips {false};
};

/// True when the auto mode turns the solver's own scaling off.
/// @p ignore_cut_rows: `auto_equilibrated_with_cuts`, where cut rows do
/// not keep the solver's scaling on.
[[nodiscard]] constexpr bool auto_scaling_resolves_to_none(
    const SolverScalingContext& ctx, bool ignore_cut_rows = false) noexcept
{
  return ctx.equilibrated && (ignore_cut_rows || !ctx.has_cut_rows)
      && ctx.method_allows_skip && ctx.backend_skips;
}

/// Outcome of `resolve_solver_scaling`.
struct ResolvedSolverScaling
{
  /// Scaling handed to the backend (never `auto_equilibrated`).
  std::optional<SolverScaling> scaling {};
  /// True when the auto mode chose `none` (a fallback retry resets it).
  bool none_from_auto {false};
};

/// Resolve the scaling of one solve.
///
/// @param user            the caller's `SolverOptions::scaling`, before
///                        the overlay on the backend defaults
/// @param backend_default `optimal_options().scaling` of the backend
///                        (what an unset user value gave before the
///                        auto mode existed)
/// @param ctx             see `SolverScalingContext`
[[nodiscard]] constexpr ResolvedSolverScaling resolve_solver_scaling(
    std::optional<SolverScaling> user,
    std::optional<SolverScaling> backend_default,
    const SolverScalingContext& ctx) noexcept
{
  if (!is_auto_solver_scaling(user)) {
    return {.scaling = user, .none_from_auto = false};
  }
  if (auto_scaling_resolves_to_none(ctx, auto_scaling_ignores_cut_rows(user))) {
    return {.scaling = SolverScaling::none, .none_from_auto = true};
  }
  // Not skipped: exactly what an unset value gave before (the backend
  // default).  A backend never names the auto mode as its own default;
  // if one did, the solver default is what it means.
  if (backend_default.has_value() && is_auto_solver_scaling(backend_default)) {
    return {.scaling = SolverScaling::automatic, .none_from_auto = false};
  }
  return {.scaling = backend_default, .none_from_auto = false};
}

/// Scaling of an algorithm-fallback retry: `aggressive` (always) and a
/// `none` the auto mode chose (@p none_from_auto) go back to the
/// solver's `automatic` scaling; an explicit `none` stays.
[[nodiscard]] constexpr std::optional<SolverScaling> fallback_solver_scaling(
    std::optional<SolverScaling> current, bool none_from_auto) noexcept
{
  if (current == SolverScaling::aggressive
      || (none_from_auto && current == SolverScaling::none))
  {
    return SolverScaling::automatic;
  }
  return current;
}

}  // namespace gtopt
