/**
 * @file      sddp_convergence_check.hpp
 * @brief     The SDDP stop predicate (gap test / bound stationarity)
 * @date      2026-11-30
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Pure function of one iteration result and the options, shared by the
 * synchronous and asynchronous SDDP paths and unit-tested on synthetic
 * bound traces (test_sddp_convergence_check.cpp).
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <vector>

#include <gtopt/iteration.hpp>
#include <gtopt/sddp_types.hpp>

namespace gtopt
{

/// Decomposition of the SDDP convergence test into its individual
/// signals plus a combined verdict.  Used by both the synchronous
/// ``SDDPMethod::iterate()`` and asynchronous
/// ``SDDPMethod::solve_async()`` paths so the convergence semantics
/// stay in lockstep — the prior pair of inline checks was easy to
/// drift apart when one site was tweaked but not the other.
///
/// Semantics: ``converged() = past_min_iterations && (gap_ok ||
/// stationary_ok)``, where at most one of the two signals is live,
/// selected by ``SDDPOptions::stationarity_enabled()``:
///
///   1. ``past_min_iterations`` — caller's iter index has cleared the
///      ``SDDPOptions::min_iterations`` bootstrap floor.
///   2. ``stationary_ok`` (stationarity ENABLED) — ALL of:
///      * ``stationary_signal``: the bound(s) selected by
///        ``SDDPOptions::stationary_bound`` have stalled.  ``ub_stalled``:
///        the relative ΔUB lookback (``SDDPIterationResult::gap_change``)
///        is below ``stationary_tol``; ``lb_stalled``: the same for the LB
///        (``SDDPIterationResult::lb_change``); ``ub_best_stalled``: the
///        best (minimum) UB improved by less than ``stationary_tol`` over
///        the window (``SDDPIterationResult::ub_best_change``).  All are
///        guarded against the ``1.0`` default sentinel.  ``ub_best``
///        (default) reads ``ub_best_stalled``, ``either`` needs
///        ``ub_stalled`` or ``lb_stalled``, ``both`` both, ``ub`` / ``lb``
///        that one;
///      * ``window_full``: this solve has done at least
///        ``stationary_window`` iterations of its OWN with cuts — the
///        lookback never reaches into bounds seeded from a previous
///        cascade level (``seed_prior_bounds``), and a level that started
///        with no cut at all does not count its cut-less first iteration;
///      * ``below_ceiling``: the signed (effective) gap is below
///        ``stationary_gap_ceiling``.  A negative gap (multi-cut /
///        aperture overshoot, LB above UB) passes, so the 2026-06-16
///        concern — refusing stationary overshoot states — still holds;
///        only a large POSITIVE gap blocks the stop;
///      * ``above_floor``: the signed (effective) gap is above
///        ``stationary_gap_floor`` (default −1e30, i.e. off; −0.05
///        refuses LB more than 5 % above UB).  A lower bound far above
///        the upper bound is not overshoot noise: the loaded cuts
///        overestimate this system's future cost (foreign / hot-start
///        cuts from a system with less capacity).
///      ``lb_above_ub`` (gap <= ``kSddpLbAboveUbWarnGap``) is reported
///      regardless of the floor so the caller can note such a stop.
///      The gap test is not consulted otherwise: under multi-cut /
///      aperture overshoot the signed gap zero-crosses before the policy
///      stabilises.
///   4. ``apertures_ok`` — the iteration's backward pass dropped no
///      aperture (``SDDPIterationResult::apertures_dropped == 0``).  A
///      dropped (infeasible / timed-out) aperture is renormalised out of
///      the expected cut, so the LB is computed over a rescaled
///      distribution; on a model without relatively complete recourse
///      the same aperture is dropped every iteration and the bounds can
///      meet on the wrong problem.  Gates every criterion,
///      including the statistical CI test.
///   3. ``gap_ok`` (stationarity DISABLED: ``stationary_tol <= 0``,
///      ``stationary_window <= 0`` or ``convergence_mode == gap_only``)
///      — the signed relative gap lies in the converged band
///      ``(-kSddpGapFpEpsilon, convergence_tol)``
///      (``sddp_gap_converged``).  A negative ``convergence_tol``
///      disables it.
///
/// History: the ceiling clause was removed on 2026-06-16 (it was a
/// symmetric ``|gap|`` gate that refused stationary overshoot states) and
/// reinstated one-sided in 2026-11 together with the own-iteration
/// window: without them a cold cascade level seeded with the previous
/// level's bounds declared "ΔUB stationary" at its first iteration with
/// a 40 % gap, and the CEN 2y transport / full_network levels stopped at
/// 8.9 % / 6.6 %.
struct ConvergenceCheck
{
  bool past_min_iterations {false};
  bool gap_ok {false};
  bool ub_stalled {false};
  bool lb_stalled {false};
  bool ub_best_stalled {false};
  bool stationary_signal {false};
  bool window_full {false};
  bool below_ceiling {false};
  bool above_floor {false};
  bool lb_above_ub {false};
  bool stationary_ok {false};
  bool apertures_ok {true};

  /// The canonical stop predicate.
  [[nodiscard]] auto converged() const noexcept -> bool
  {
    return apertures_ok && past_min_iterations && (gap_ok || stationary_ok);
  }

  /// A gap / stationary criterion is met but the stop is refused because
  /// the backward pass dropped apertures.
  [[nodiscard]] auto apertures_blocked() const noexcept -> bool
  {
    return !apertures_ok && past_min_iterations && (gap_ok || stationary_ok);
  }

  /// Which of the watched bounds stalled (``off`` = none).  Only the
  /// bounds ``stationary_bound`` watches are reported, so a ``ub`` run
  /// never names the LB.
  [[nodiscard]] auto stalled_bound(StationaryBound mode) const noexcept
      -> StationaryBound
  {
    if (mode == StationaryBound::ub_best) {
      return ub_best_stalled ? StationaryBound::ub_best : StationaryBound::off;
    }
    const bool ub = ub_stalled && mode != StationaryBound::lb;
    const bool lb = lb_stalled && mode != StationaryBound::ub;
    if (ub && lb) {
      return StationaryBound::both;
    }
    if (ub) {
      return StationaryBound::ub;
    }
    if (lb) {
      return StationaryBound::lb;
    }
    return StationaryBound::off;
  }

  /// A watched bound is stationary but the stop is refused (window,
  /// ceiling or floor).
  [[nodiscard]] auto stationary_blocked() const noexcept -> bool
  {
    return past_min_iterations && stationary_signal && !stationary_ok;
  }

  /// The stationary stop is refused only because LB is above UB by more
  /// than ``stationary_gap_floor`` (invalid cuts for this system).
  [[nodiscard]] auto negative_gap_blocked() const noexcept -> bool
  {
    return stationary_blocked() && window_full && below_ceiling && !above_floor;
  }
};

/// Relative change of a bound over the stationary look-back:
/// ``|current − old| / max(1e-10, |old|)``.  Shared by the UB
/// (``gap_change``) and LB (``lb_change``) stall signals.
[[nodiscard]] inline auto relative_bound_change(double current,
                                                double old) noexcept -> double
{
  return std::abs(current - old) / std::max(1e-10, std::abs(old));
}

/// Relative improvement of the best (minimum) UB over the look-back:
/// ``(best_ub[i−w] − best_ub[i]) / max(1e-10, |best_ub[i−w]|)`` with
/// ``best_ub[k] = min_{j<=k} UB[j]`` over @p results (this solve's own
/// prior iterations, oldest first) followed by @p current_ub (iteration
/// ``i``).  Returns the ``1.0`` "not checked" sentinel when fewer than
/// @p window prior iterations exist or @p window is 0.
[[nodiscard]] inline auto ub_best_improvement(
    const std::vector<SDDPIterationResult>& results,
    double current_ub,
    std::size_t window) noexcept -> double
{
  if (window == 0 || results.size() < window) {
    return 1.0;
  }
  // Index of iteration i − w within `results` (i = results.size()).
  const std::size_t split = results.size() - window;
  double best_old = std::numeric_limits<double>::infinity();
  for (std::size_t k = 0; k <= split; ++k) {
    best_old = std::min(best_old, results[k].upper_bound);
  }
  double best_now = std::min(best_old, current_ub);
  for (std::size_t k = split + 1; k < results.size(); ++k) {
    best_now = std::min(best_now, results[k].upper_bound);
  }
  return (best_old - best_now) / std::max(1e-10, std::abs(best_old));
}

/// What stalled, for logs and the stop reason: "UB best not improving",
/// "UB stationary", "LB stationary" or "UB and LB stationary".
[[nodiscard]] constexpr auto stalled_bound_label(StationaryBound b) noexcept
    -> const char*
{
  switch (b) {
    case StationaryBound::ub_best:
      return "UB best not improving";
    case StationaryBound::ub:
      return "UB stationary";
    case StationaryBound::lb:
      return "LB stationary";
    case StationaryBound::both:
      return "UB and LB stationary";
    case StationaryBound::either:
    case StationaryBound::off:
      break;
  }
  return "no bound stationary";
}

/// @param own_iterations  iterations already completed by THIS solve
///        (excluding the current one; seeded cascade bounds not counted).
/// @param first_cut_iteration  0 when the solve started with cuts loaded
///        (hot start, inherited cascade cuts, boundary cuts), else 1 — the
///        first iteration of a cut-less start is not a policy iterate.
[[nodiscard]] inline auto evaluate_convergence_check(
    const SDDPIterationResult& ir,
    IterationIndex iteration_index,
    IterationIndex iteration_offset,
    const SDDPOptions& opts,
    std::size_t own_iterations,
    std::size_t first_cut_iteration) noexcept -> ConvergenceCheck
{
  ConvergenceCheck c;

  c.past_min_iterations = iteration_index
      >= iteration_offset + IterationIndex {opts.min_iterations - 1};
  c.apertures_ok = ir.apertures_dropped == 0 && ir.aperture_fcuts == 0;

  if (!opts.stationarity_enabled()) {
    // `effective_gap()` = corrected gap (UB + E[Φ'(v_T)] − LB) when
    // boundary cuts are loaded, the raw gap otherwise.
    c.gap_ok = sddp_gap_converged(ir.effective_gap(), opts.convergence_tol);
  } else {
    c.ub_stalled = ir.gap_change < opts.stationary_tol && ir.gap_change < 1.0;
    c.lb_stalled = ir.lb_change < opts.stationary_tol && ir.lb_change < 1.0;
    c.ub_best_stalled =
        ir.ub_best_change < opts.stationary_tol && ir.ub_best_change < 1.0;
    switch (opts.stationary_bound) {
      case StationaryBound::ub_best:
        c.stationary_signal = c.ub_best_stalled;
        break;
      case StationaryBound::ub:
        c.stationary_signal = c.ub_stalled;
        break;
      case StationaryBound::lb:
        c.stationary_signal = c.lb_stalled;
        break;
      case StationaryBound::both:
        c.stationary_signal = c.ub_stalled && c.lb_stalled;
        break;
      case StationaryBound::either:
        c.stationary_signal = c.ub_stalled || c.lb_stalled;
        break;
      case StationaryBound::off:  // unreachable: stationarity disabled
        c.stationary_signal = false;
        break;
    }
    c.window_full =
        own_iterations >= static_cast<std::size_t>(opts.stationary_window)
            + first_cut_iteration;
    const double gap = ir.effective_gap();
    c.below_ceiling = gap < opts.stationary_gap_ceiling;
    c.above_floor = gap > opts.stationary_gap_floor;
    c.lb_above_ub = gap <= kSddpLbAboveUbWarnGap;
    c.stationary_ok = c.stationary_signal && c.window_full && c.below_ceiling
        && c.above_floor;
  }

  return c;
}

}  // namespace gtopt
