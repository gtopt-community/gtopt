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
#include <cstdint>
#include <format>
#include <limits>
#include <numeric>
#include <span>
#include <string>
#include <vector>

#include <gtopt/iteration.hpp>
#include <gtopt/saturating.hpp>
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
///        reads ``ub_best_stalled``, ``either`` needs
///        ``ub_stalled`` or ``lb_stalled``, ``both`` both, ``ub`` / ``lb``
///        that one, ``ub_best_lb`` (default) ``ub_best_stalled`` and
///        ``lb_stalled``;
///      * ``window_full``: at least ``stationary_window`` prior
///        iterations with cuts.  ``stationary_window_scope = level``: the
///        solve's OWN iterations only; ``cumulative`` (default): the
///        (UB, LB) pairs seeded from the previous cascade levels
///        (``seed_prior_bounds``) count too, so a level that inherits a
///        stable policy may stop before ``stationary_window`` iterations
///        of its own.  Without a seed (plain SDDP, first level) both are
///        the same.  A level that started with no cut at all does not
///        count its cut-less first iteration;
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
///      including the statistical CI test.  An iteration that built
///      aperture feasibility cuts (``aperture_fcuts > 0``) is blocked
///      too.  ``SDDPOptions::aperture_drop_tolerance`` = f > 0 relaxes
///      the gate: it passes while ``(apertures_dropped + aperture_fcuts)
///      <= f · aperture_solves`` (``apertures_tolerated`` then reports
///      the accepted infeasible solves); 0 (default) = the strict rule.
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
  /// No state link in any (scene, phase) and no cut loaded at the start
  /// of the solve (`stateless` argument), and the signed gap is 0 up to
  /// `kSddpGapFpEpsilon`: every cut is a constant and the bounds have
  /// met, so no later iteration can move them.  Stops the run even with
  /// stationarity enabled; never set for a run with states.
  bool stateless_gap_ok {false};
  bool apertures_ok {true};
  /// ``apertures_ok`` holds only through ``aperture_drop_tolerance``:
  /// the iteration had infeasible aperture solves (dropped or cut) but
  /// their share is within the tolerance.
  bool apertures_tolerated {false};
  /// Infeasible aperture solves of the iteration (dropped + cut) and
  /// their share of the aperture solves (0 when nothing was solved).
  int apertures_infeasible {0};
  double apertures_infeasible_fraction {0.0};

  /// The canonical stop predicate.
  [[nodiscard]] auto converged() const noexcept -> bool
  {
    return apertures_ok && past_min_iterations
        && (gap_ok || stationary_ok || stateless_gap_ok);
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
    if (mode == StationaryBound::ub_best_lb) {
      if (ub_best_stalled && lb_stalled) {
        return StationaryBound::ub_best_lb;
      }
      if (ub_best_stalled) {
        return StationaryBound::ub_best;
      }
      return lb_stalled ? StationaryBound::lb : StationaryBound::off;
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

/// Why an iteration is (not) eligible for the filtered best UB
/// (``stationary_ub_best_filter = clean``, #975).
enum class UbBestExclusion : uint8_t
{
  eligible = 0,
  non_finite = 1,  ///< UB or LB not finite
  lost_scene = 2,  ///< ``scene_probability_lost > 0`` (UB sums a sub-problem)
  wide_gap = 3,  ///< ``effective_gap() > stationary_ub_best_max_gap``
  below_lb = 4,  ///< UB below the current LB (LB-consistent eviction)
};

/// Classify one iteration for the filtered best UB.
/// @param max_gap   ``stationary_ub_best_max_gap`` (``<= 0`` = no gap
///                  clause).
/// @param ub_min    smallest admissible effective UB (the eviction
///                  threshold, ``-inf`` when the eviction is off).
[[nodiscard]] inline auto ub_best_exclusion(const SDDPIterationResult& r,
                                            double max_gap,
                                            double ub_min) noexcept
    -> UbBestExclusion
{
  const double ub = r.effective_upper_bound();
  if (!std::isfinite(ub) || !std::isfinite(r.lower_bound)) {
    return UbBestExclusion::non_finite;
  }
  if (r.scene_probability_lost > 0.0) {
    return UbBestExclusion::lost_scene;
  }
  if (max_gap > 0.0 && !(r.effective_gap() <= max_gap)) {
    return UbBestExclusion::wide_gap;
  }
  if (ub < ub_min) {
    return UbBestExclusion::below_lb;
  }
  return UbBestExclusion::eligible;
}

/// Filtered best-UB signal of one iteration (#975): the value for
/// ``SDDPIterationResult::ub_best_change`` plus why nothing was eligible.
struct UbBestSignal
{
  /// Relative improvement of the best eligible UB over the window;
  /// ``1.0`` = "not checked" (window not full, or no eligible iteration
  /// up to ``i − w``).
  double change {1.0};
  /// The window was full but no iteration up to ``i − w`` was eligible.
  bool no_eligible {false};
  /// The LB-consistent eviction was applied this iteration.
  bool eviction_applied {false};
  /// The look-back reached into the seeded previous-level bounds
  /// (``stationary_window_scope = cumulative``).
  bool cross_level {false};
  /// Iterations ``0..i`` excluded per reason (``clean`` filter only).
  std::size_t non_finite {0};
  std::size_t lost_scene {0};
  std::size_t wide_gap {0};
  std::size_t below_lb {0};
};

/// The best-UB improvement read by ``stationary_bound = ub_best`` and by
/// the best-UB half of ``ub_best_lb``.  Shared by the synchronous
/// (``SDDPMethod::finalize_iteration_result``) and asynchronous
/// (``SDDPMethod::solve_async``) paths.
///
/// @param seed     (UB, LB) pairs seeded from the previous cascade levels
///                 (oldest first; empty for plain SDDP and the first
///                 level).  Read only under ``stationary_window_scope =
///                 cumulative`` while the level has fewer than @p window
///                 own prior iterations.
/// @param results  this solve's own prior iterations, oldest first.
/// @param current  iteration ``i``.
///
/// **Own-iteration window** (``results.size() >= window``, or scope
/// ``level``, or no seed):
///
/// * ``stationary_ub_best_filter = none`` (default): exactly
///   ``ub_best_improvement(results, current.upper_bound, window)`` (raw
///   UB, every iteration; the 1.0 sentinel until the window is full).
/// * ``clean``: the same window arithmetic over ELIGIBLE iterations only,
///   ranked on ``effective_upper_bound()``.  Iteration ``k`` (prior
///   results and @p current) is eligible when its UB and LB are finite,
///   ``scene_probability_lost == 0``, ``effective_gap() <=
///   stationary_ub_best_max_gap`` (clause off when ``<= 0``) and its UB
///   is not below the current LB: ``ub(k) >= LB_now − 1e-6·|LB_now|``.
///   The eviction is skipped when the current signed gap is ``<=
///   stationary_gap_floor`` or when the current UB is itself below the
///   current LB (LB above UB: foreign boundary / hot-start cuts, where
///   the LB is not a valid bound and must not block the stop).  No
///   eligible iteration up to ``i − w`` gives the ``1.0`` sentinel.
///
/// **Cross-level window** (scope ``cumulative``, a seed, and fewer than
/// @p window own prior iterations): entry ``i − w`` of
/// ``[seed ⧺ results]`` lies in the seed.  The signal is two-sided,
/// ``|best_own − best_seed| / max(|best_seed|, 1e-10)``, with
/// ``best_seed`` the minimum seeded UB up to ``i − w`` and ``best_own``
/// the minimum UB of the level's own iterations so far (current
/// included).  Two-sided so that a cheaper previous model (a relaxed
/// level) neither pins the minimum nor looks stalled.  Under ``clean``,
/// seeded pairs need a finite UB / LB and a raw gap ``<=
/// stationary_ub_best_max_gap`` (the seed carries no scene / boundary
/// data), own iterations the full eligibility test.  ``1.0`` when the
/// combined sequence is shorter than @p window or nothing is eligible.
[[nodiscard]] inline auto ub_best_signal(
    std::span<const SDDPPriorIterBounds> seed,
    const std::vector<SDDPIterationResult>& results,
    const SDDPIterationResult& current,
    std::size_t window,
    const SDDPOptions& opts) noexcept -> UbBestSignal
{
  UbBestSignal s;
  const bool clean = opts.stationary_ub_best_filter == UbBestFilter::clean;
  const bool cross_level =
      opts.stationary_window_scope == StationaryWindowScope::cumulative
      && window > 0 && results.size() < window && !seed.empty();
  if (!clean && !cross_level) {
    s.change = ub_best_improvement(results, current.upper_bound, window);
    return s;
  }
  if (window == 0) {
    return s;
  }
  if (cross_level ? seed.size() + results.size() < window
                  : results.size() < window)
  {
    return s;
  }

  constexpr double kInf = std::numeric_limits<double>::infinity();
  double ub_min = -kInf;
  const double max_gap = clean ? opts.stationary_ub_best_max_gap : 0.0;
  if (clean) {
    const double lb_now = current.lower_bound;
    const double ub_now = current.effective_upper_bound();
    const double tol = 1e-6 * std::abs(lb_now);
    const bool lb_above_ub = ub_now < lb_now - tol;
    s.eviction_applied = std::isfinite(lb_now) && !lb_above_ub
        && !(current.effective_gap() <= opts.stationary_gap_floor);
    if (s.eviction_applied) {
      ub_min = lb_now - tol;
    }
  }

  // UB an own iteration contributes to the minimum: the raw UB under
  // `none`; under `clean` the effective UB when eligible, +inf otherwise
  // (never the minimum).
  const auto own_ub = [&](const SDDPIterationResult& r) -> double
  {
    if (!clean) {
      return r.upper_bound;
    }
    switch (ub_best_exclusion(r, max_gap, ub_min)) {
      case UbBestExclusion::eligible:
        return r.effective_upper_bound();
      case UbBestExclusion::non_finite:
        ++s.non_finite;
        break;
      case UbBestExclusion::lost_scene:
        ++s.lost_scene;
        break;
      case UbBestExclusion::wide_gap:
        ++s.wide_gap;
        break;
      case UbBestExclusion::below_lb:
        ++s.below_lb;
        break;
    }
    return kInf;
  };

  if (cross_level) {
    s.cross_level = true;
    // Index of iteration i − w within the seed.
    const std::size_t pos = seed.size() + results.size() - window;
    double best_seed = kInf;
    for (std::size_t k = 0; k <= pos; ++k) {
      const auto& b = seed[k];
      if (clean) {
        if (!std::isfinite(b.upper_bound) || !std::isfinite(b.lower_bound)) {
          ++s.non_finite;
          continue;
        }
        if (max_gap > 0.0
            && !(compute_convergence_gap(b.upper_bound, b.lower_bound)
                 <= max_gap))
        {
          ++s.wide_gap;
          continue;
        }
      }
      best_seed = std::min(best_seed, b.upper_bound);
    }
    double best_own = own_ub(current);
    for (const auto& r : results) {
      best_own = std::min(best_own, own_ub(r));
    }
    if (!std::isfinite(best_seed) || !std::isfinite(best_own)) {
      s.no_eligible = true;
      return s;
    }
    s.change = relative_bound_change(best_own, best_seed);
    return s;
  }

  // Index of iteration i − w within `results` (i = results.size()).
  const std::size_t split = results.size() - window;
  double best_old = kInf;
  for (std::size_t k = 0; k <= split; ++k) {
    best_old = std::min(best_old, own_ub(results[k]));
  }
  double best_now = std::min(best_old, own_ub(current));
  for (std::size_t k = split + 1; k < results.size(); ++k) {
    best_now = std::min(best_now, own_ub(results[k]));
  }
  if (!std::isfinite(best_old)) {
    s.no_eligible = true;
    return s;
  }
  s.change = (best_old - best_now) / std::max(1e-10, std::abs(best_old));
  return s;
}

/// "ub_best: no eligible iteration (...)" reason of @p s, for the log.
[[nodiscard]] inline auto ub_best_no_eligible_reason(const UbBestSignal& s)
    -> std::string
{
  return std::format(
      "{} lost scene, {} gap above stationary_ub_best_max_gap, {} UB below "
      "the current LB, {} non-finite",
      s.lost_scene,
      s.wide_gap,
      s.below_lb,
      s.non_finite);
}

/// What stalled, for logs and the stop reason: "UB best not improving",
/// "UB stationary", "LB stationary", "UB and LB stationary" or "UB best
/// not improving and LB stationary".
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
    case StationaryBound::ub_best_lb:
      return "UB best not improving and LB stationary";
    case StationaryBound::either:
    case StationaryBound::off:
      break;
  }
  return "no bound stationary";
}

/// Gate of the aperture-infeasibility check: @p infeasible infeasible
/// aperture solves (dropped + cut) out of @p solves pass when none
/// happened, or when @p tolerance > 0 and their share is at most
/// @p tolerance (boundary included; a relative 1e-12 absorbs the
/// rounding of ``tolerance · solves``).  Without any solve recorded a
/// non-zero count never passes.
[[nodiscard]] constexpr auto aperture_infeasibility_within_tolerance(
    int infeasible, int solves, double tolerance) noexcept -> bool
{
  if (infeasible <= 0) {
    return true;
  }
  if (!(tolerance > 0.0) || solves <= 0) {
    return false;
  }
  return static_cast<double>(infeasible)
      <= tolerance * static_cast<double>(solves) * (1.0 + 1e-12);
}

/// @param own_iterations  iterations already completed by THIS solve
///        (excluding the current one; seeded cascade bounds not counted).
/// @param seeded_iterations  (UB, LB) pairs seeded from the previous
///        cascade levels (``SDDPMethod::seed_prior_bounds``); counted by
///        the window under ``stationary_window_scope = cumulative``.
/// @param first_cut_iteration  0 when the solve started with cuts loaded
///        (hot start, inherited cascade cuts, boundary cuts), else 1 — the
///        first iteration of a cut-less start is not a policy iterate.
/// @param stateless  no state link in any (scene, phase) and no cut loaded
///        at the start of the solve: an exact 0 gap stops the run
///        (``stateless_gap_ok``).
[[nodiscard]] inline auto evaluate_convergence_check(
    const SDDPIterationResult& ir,
    IterationIndex iteration_index,
    IterationIndex iteration_offset,
    const SDDPOptions& opts,
    std::size_t own_iterations,
    std::size_t first_cut_iteration,
    std::size_t seeded_iterations = 0,
    bool stateless = false) noexcept -> ConvergenceCheck
{
  ConvergenceCheck c;
  // Stateless (no state link, no loaded cut): the cuts are constants and
  // the bounds, once equal, cannot move.  An exact 0 gap stops the run
  // in every convergence mode.
  c.stateless_gap_ok =
      stateless && std::abs(ir.effective_gap()) <= kSddpGapFpEpsilon;

  c.past_min_iterations = iteration_index
      >= iteration_offset + IterationIndex {opts.min_iterations - 1};
  c.apertures_infeasible = gtopt::add_sat(std::max(0, ir.apertures_dropped),
                                          std::max(0, ir.aperture_fcuts));
  c.apertures_infeasible_fraction = ir.aperture_solves > 0
      ? static_cast<double>(c.apertures_infeasible)
          / static_cast<double>(ir.aperture_solves)
      : 0.0;
  c.apertures_ok = aperture_infeasibility_within_tolerance(
      c.apertures_infeasible, ir.aperture_solves, opts.aperture_drop_tolerance);
  c.apertures_tolerated = c.apertures_ok && c.apertures_infeasible > 0;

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
      case StationaryBound::ub_best_lb:
        c.stationary_signal = c.ub_best_stalled && c.lb_stalled;
        break;
      case StationaryBound::off:  // unreachable: stationarity disabled
        c.stationary_signal = false;
        break;
    }
    const std::size_t counted = own_iterations
        + (opts.stationary_window_scope == StationaryWindowScope::cumulative
               ? seeded_iterations
               : 0);
    c.window_full = counted >= static_cast<std::size_t>(opts.stationary_window)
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
