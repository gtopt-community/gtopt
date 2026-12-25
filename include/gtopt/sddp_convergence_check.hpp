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
/// Semantics: ``converged() = past_min_iterations && ((apertures_ok &&
/// (gap_ok || stateless_gap_ok)) || (stationary_apertures_ok &&
/// stationary_ok))``, where at most one of ``gap_ok`` /
/// ``stationary_ok`` is live, selected by
/// ``SDDPOptions::stationarity_enabled()``:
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
///        that one, ``ub_best_lb`` ``ub_best_stalled`` and
///        ``lb_stalled``, ``ub_lb`` (default) ``ub_stalled`` and
///        ``lb_stalled``.  Under ``ub_lb`` the LB only has to be
///        MODERATELY stationary: ``lb_stalled`` reads the looser
///        ``max(stationary_tol, stationary_lb_tol)`` (owner rule
///        2026-12-18: the UB must stop improving, the LB be moderately
///        stationary; the goal is to minimise the UB, and the UB that
///        counts is the current one: the last iteration's policy, cuts
///        and outputs are what the run saves);
///      * ``window_full``: at least ``stationary_window`` prior
///        iterations with cuts.  ``stationary_window_scope = level``: the
///        solve's OWN iterations only; ``cumulative`` (default): the
///        (UB, LB) pairs seeded from the previous cascade levels
///        (``seed_prior_bounds``) count too, so a level that inherits a
///        stable policy may stop before ``stationary_window`` iterations
///        of its own.  Without a seed (plain SDDP, first level) both are
///        the same.  A level that started with no cut at all does not
///        count its cut-less first iteration;
///      * ``lb_nonzero``: the LB has left zero (or the UB is zero too).
///        An LB frozen at exactly 0 under a non-zero UB means no cut has
///        ever bound the future cost (the frozen-LB pathology: LB = 0 and
///        ΔLB = 0 every iteration).  Not a gap test: any non-zero LB,
///        above or below the UB, passes;
///      * ``above_floor``: the signed (effective) gap is above
///        ``stationary_gap_floor`` (default −1e30, i.e. off; −0.05
///        refuses LB more than 5 % above UB).  A lower bound far above
///        the upper bound is not overshoot noise: the loaded cuts
///        overestimate this system's future cost (foreign / hot-start
///        cuts from a system with less capacity).
///      ``lb_above_ub`` (gap <= ``kSddpLbAboveUbWarnGap``) is reported
///      regardless of the floor so the caller can note such a stop.
///      The UB-LB gap (either sign) is NOT a criterion of the stationary
///      stop: a stationary run with a 5 % gap stops, and LB above UB
///      never blocks it unless the opt-in floor says so.  There is no
///      gap ceiling (``stationary_gap_ceiling`` was removed 2026-12-18).
///   4. ``apertures_ok`` — the iteration's backward pass dropped no
///      aperture (``SDDPIterationResult::apertures_dropped == 0``).  A
///      dropped (infeasible / timed-out) aperture leaves its cell without
///      a cut, or with a weaker or renormalised one
///      (``aperture_drop_weighting``), so the bounds say nothing about
///      it; on a model without relatively complete recourse
///      the same aperture is dropped every iteration and the bounds can
///      meet on the wrong problem.  Gates every criterion but the
///      stationary one, the statistical CI test included.  An iteration
///      that built aperture feasibility cuts (``aperture_fcuts > 0``) is
///      blocked too.  ``SDDPOptions::aperture_drop_tolerance`` = f > 0 relaxes
///      the gate: it passes while ``(apertures_dropped + aperture_fcuts)
///      <= f · aperture_solves`` (``apertures_tolerated`` then reports
///      the accepted infeasible solves); 0 (default) = the strict rule.
///      ``stationary_apertures_ok`` is the gate of the stationary stop:
///      by default (``SDDPOptions::stationary_stop_with_fcuts``, owner
///      rule 2026-12-21) it counts the DROPPED apertures only, against
///      the same tolerance.  A feasibility cut takes no probability
///      mass out of the expected cut, so once UB and LB have stalled it
///      is no reason to iterate on.  ``false``: same as ``apertures_ok``.
///   3. ``gap_ok`` (stationarity DISABLED: ``stationary_tol <= 0``,
///      ``stationary_window <= 0`` or ``convergence_mode == gap_only``)
///      — the signed relative gap lies in the converged band
///      ``(-kSddpGapFpEpsilon, convergence_tol)``
///      (``sddp_gap_converged``).  A negative ``convergence_tol``
///      disables it.
///   5. Nested mean-CVaR (``SDDPOptions::risk_averse()``, experimental):
///      the LB is risk-adjusted and the UB an expected cost, so neither
///      ``gap_ok`` nor ``stateless_gap_ok`` is ever set, and the
///      stationary stop has no gap floor.  The stall signals
///      follow ``stationary_bound`` as in a risk-neutral run (default
///      ``ub_best_lb``: the best simulated expected cost AND the
///      risk-adjusted LB).  Until 2026-12 the LB alone was watched, which
///      stopped runs whose LB had not yet left its first value.
///      Stationarity disabled: only ``max_iterations`` stops the run.
///
/// Sampled forward pass (gtopt 1.5.0; ``SampledStationaryInputs``): when
/// the training forward pass draws its inflows
/// (``forward_sampling_mode = apertures`` / ``resampled`` with more than
/// one realization) each iteration's UB is ONE noisy sample, so the
/// stationary stop reads the gap of the WINDOW MEAN of the training UB
/// (``window_mean_gap``: the mean effective UB of the last
/// ``stationary_window`` own iterations against the current LB) for the
/// opt-in floor test and the report, and needs ``stationary_window`` OWN
/// samples (seeded cascade bounds are not samples of this level's
/// policy; ``window_full`` counts own samples only).
/// Under ``convergence_mode = statistical`` the CI test must hold too
/// (``ci_vetoed``).  PSR Brazil GEP south 2036: an aperture-sampled L1
/// stopped on a 0.89 % sample gap while the window ran 0.9-12.8 % and
/// the simulation landed 38 % above the training UB.  A persistent
/// forward pass passes no inputs and is unchanged.
///
/// History: a symmetric ``|gap|`` ceiling was removed on 2026-06-16, a
/// one-sided ``stationary_gap_ceiling`` reinstated in 2026-11 and removed
/// for good on 2026-12-18 (owner rule: the distance between UB and LB is
/// not a convergence criterion; a daily case sat at a flat 5.4 % gap with
/// the best UB not improving and would have run to ``max_iterations``).
/// Premature stops are prevented by the stall signals themselves: the
/// best UB must not improve over a full window of iterations with cuts
/// (a cut-less first iteration does not count), and the LB must be
/// moderately stationary and off zero.
struct ConvergenceCheck
{
  bool past_min_iterations {false};
  bool gap_ok {false};
  bool ub_stalled {false};
  bool lb_stalled {false};
  bool ub_best_stalled {false};
  bool stationary_signal {false};
  bool window_full {false};
  bool lb_nonzero {false};
  bool above_floor {false};
  bool lb_above_ub {false};
  bool stationary_ok {false};
  /// Sampled forward pass (``SampledStationaryInputs`` given): the gap the
  /// opt-in floor test and the report read (window mean of the training
  /// UB against the current LB); NaN when fewer than ``stationary_window``
  /// own samples exist or for a persistent pass.
  double sampled_gap {std::numeric_limits<double>::quiet_NaN()};
  /// The stationary stop was refused only by the statistical CI test
  /// (sampled forward pass under ``convergence_mode = statistical``).
  bool ci_vetoed {false};
  /// No state link in any (scene, phase) and no cut loaded at the start
  /// of the solve (`stateless` argument), and the signed gap is 0 up to
  /// `kSddpGapFpEpsilon`: every cut is a constant and the bounds have
  /// met, so no later iteration can move them.  Stops the run even with
  /// stationarity enabled; never set for a run with states.
  bool stateless_gap_ok {false};
  /// Aperture gate of the gap, stateless and statistical CI stops:
  /// dropped + cut apertures within ``aperture_drop_tolerance``.
  bool apertures_ok {true};
  /// Aperture gate of the stationary stop: dropped apertures only, or
  /// ``apertures_ok`` with ``stationary_stop_with_fcuts = false``.
  bool stationary_apertures_ok {true};
  /// Dropped apertures alone (beyond ``aperture_drop_tolerance``) refuse
  /// the stationary stop: feasibility cuts do not count or are within it.
  bool drops_block_stationary {false};
  /// ``apertures_ok`` holds only through ``aperture_drop_tolerance``:
  /// the iteration had infeasible aperture solves (dropped or cut) but
  /// their share is within the tolerance.
  bool apertures_tolerated {false};
  /// Infeasible aperture solves of the iteration (dropped + cut) and
  /// their share of the aperture solves (0 when nothing was solved).
  int apertures_infeasible {0};
  double apertures_infeasible_fraction {0.0};
  /// Nested mean-CVaR run (``SDDPOptions::risk_averse()``): the gap is
  /// not a signal; only LB stationarity (``stationary_ok``) or
  /// ``max_iterations`` stop the run.
  bool risk_averse {false};

  /// The canonical stop predicate.
  [[nodiscard]] auto converged() const noexcept -> bool
  {
    return past_min_iterations
        && ((apertures_ok && (gap_ok || stateless_gap_ok))
            || (stationary_apertures_ok && stationary_ok));
  }

  /// A gap / stationary criterion is met but the stop is refused because
  /// of the infeasible apertures of the backward pass.
  [[nodiscard]] auto apertures_blocked() const noexcept -> bool
  {
    return past_min_iterations && !converged()
        && ((gap_ok && !apertures_ok)
            || (stationary_ok && !stationary_apertures_ok));
  }

  /// The stationary criterion is met and only dropped apertures refuse
  /// the stop (``SDDPIterationResult::stationary_drop_blocked``).
  [[nodiscard]] auto stationary_drop_blocked() const noexcept -> bool
  {
    return past_min_iterations && !converged() && stationary_ok
        && drops_block_stationary;
  }

  /// The stationary stop is accepted only because it does not count the
  /// iteration's aperture feasibility cuts
  /// (``stationary_stop_with_fcuts``).
  [[nodiscard]] auto stationary_past_fcuts() const noexcept -> bool
  {
    return past_min_iterations && stationary_ok && stationary_apertures_ok
        && !apertures_ok;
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
    if (mode == StationaryBound::ub_lb) {
      if (ub_stalled && lb_stalled) {
        return StationaryBound::ub_lb;
      }
      if (ub_stalled) {
        return StationaryBound::ub;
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

  /// A watched bound is stationary but the stop is refused (window, LB
  /// frozen at zero, CI veto or the opt-in floor).
  [[nodiscard]] auto stationary_blocked() const noexcept -> bool
  {
    return past_min_iterations && stationary_signal && !stationary_ok;
  }

  /// The stationary stop is refused only because LB is above UB by more
  /// than ``stationary_gap_floor`` (invalid cuts for this system).
  [[nodiscard]] auto negative_gap_blocked() const noexcept -> bool
  {
    return stationary_blocked() && window_full && lb_nonzero && !above_floor;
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
/// not improving and LB stationary" or "UB not improving and LB
/// moderately stationary".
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
    case StationaryBound::ub_lb:
      return "UB not improving and LB moderately stationary";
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

/// Share of an iteration's aperture solves replaced by feasibility cuts
/// above which a stationary stop that ignores them logs a WARNING.
inline constexpr double kSddpStopFcutWarnShare = 0.05;

/// Inputs of the stationary stop of a SAMPLED forward pass (gtopt 1.5.0,
/// see the ``ConvergenceCheck`` docs).  Not passed for a persistent
/// forward pass, which keeps the per-iteration rule byte for byte.
struct SampledStationaryInputs
{
  /// ``window_mean_gap`` of the iteration; NaN = not enough own samples.
  double window_mean_gap {std::numeric_limits<double>::quiet_NaN()};
  /// ``convergence_mode = statistical`` with ``convergence_confidence >
  /// 0`` and at least two feasible scenes: the CI test is required.
  bool ci_required {false};
  /// The CI test holds: ``-kSddpGapFpEpsilon < UB − LB <= z·σ̂/√N``.
  bool ci_ok {false};
};

/// Gap of the window mean of the training UB: the mean
/// ``effective_upper_bound()`` of @p current and the last
/// ``window − 1`` of @p results (this solve's OWN prior iterations,
/// oldest first) against ``current.lower_bound``
/// (``compute_convergence_gap``).  NaN when @p window is 0 or fewer than
/// ``window + first_cut_iteration`` own iterations exist (so a cut-less
/// first iteration never enters the mean), or when a UB in the window is
/// not finite.
[[nodiscard]] inline auto window_mean_gap(
    const std::vector<SDDPIterationResult>& results,
    const SDDPIterationResult& current,
    std::size_t window,
    std::size_t first_cut_iteration = 0) noexcept -> double
{
  constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
  if (window == 0 || results.size() + 1 < window + first_cut_iteration) {
    return kNaN;
  }
  double sum = current.effective_upper_bound();
  for (std::size_t k = results.size() + 1 - window; k < results.size(); ++k) {
    sum += results[k].effective_upper_bound();
  }
  const double mean = sum / static_cast<double>(window);
  if (!std::isfinite(mean) || !std::isfinite(current.lower_bound)) {
    return kNaN;
  }
  return compute_convergence_gap(mean, current.lower_bound);
}

/// The relative gap is a stop signal for this option set: risk-neutral
/// run with bound stationarity disabled (``stationary_tol <= 0``,
/// ``stationary_window <= 0``, ``stationary_bound = off`` or
/// ``convergence_mode = gap_only``).  The SAME rule decides the
/// aggregate gap test of the synchronous path and the per-scene gap test
/// of the asynchronous path (``evaluate_scene_gap_check``): with
/// stationarity on, or under the nested mean-CVaR, no gap ever stops a
/// scene or the run.
[[nodiscard]] constexpr auto gap_stop_enabled(const SDDPOptions& opts) noexcept
    -> bool
{
  return !opts.risk_averse() && !opts.stationarity_enabled();
}

/// The gates of the stop criteria: ``past_min_iterations`` and the
/// aperture-infeasibility gates (``aperture_drop_tolerance``;
/// ``stationary_stop_with_fcuts`` for the stationary stop).  @p dropped
/// / @p fcuts / @p solves are the iteration's (or one scene's) dropped
/// apertures, aperture feasibility cuts and aperture solves.
inline void fill_convergence_gates(ConvergenceCheck& c,
                                   IterationIndex iteration_index,
                                   IterationIndex iteration_offset,
                                   const SDDPOptions& opts,
                                   int dropped,
                                   int fcuts,
                                   int solves) noexcept
{
  c.past_min_iterations = iteration_index
      >= iteration_offset + IterationIndex {opts.min_iterations - 1};
  c.apertures_infeasible =
      gtopt::add_sat(std::max(0, dropped), std::max(0, fcuts));
  c.apertures_infeasible_fraction = solves > 0
      ? static_cast<double>(c.apertures_infeasible)
          / static_cast<double>(solves)
      : 0.0;
  c.apertures_ok = aperture_infeasibility_within_tolerance(
      c.apertures_infeasible, solves, opts.aperture_drop_tolerance);
  c.apertures_tolerated = c.apertures_ok && c.apertures_infeasible > 0;
  c.stationary_apertures_ok = c.apertures_ok
      || (opts.stationary_stop_with_fcuts
          && aperture_infeasibility_within_tolerance(
              std::max(0, dropped), solves, opts.aperture_drop_tolerance));
  c.drops_block_stationary = !c.stationary_apertures_ok
      && (opts.stationary_stop_with_fcuts
          || aperture_infeasibility_within_tolerance(
              std::max(0, fcuts), solves, opts.aperture_drop_tolerance));
  c.risk_averse = opts.risk_averse();
}

/// Per-scene stop check of the asynchronous path: the scene's own
/// signed gap @p scene_gap against the same gates and the same gap rule
/// as the aggregate ``evaluate_convergence_check``.  ``gap_ok`` is set
/// only when ``gap_stop_enabled(opts)`` (stationarity off, risk
/// neutral); otherwise ``converged()`` is never true for a scene and the
/// run stops on the aggregate check alone.  A negative gap (LB above UB,
/// foreign / hot-start cuts) never passes ``sddp_gap_converged`` and
/// never blocks anything.  @p dropped / @p fcuts / @p solves are the
/// scene's aperture counts of the iteration (``aperture_drop_tolerance``
/// applies to them as to the aggregate).
[[nodiscard]] inline auto evaluate_scene_gap_check(
    double scene_gap,
    IterationIndex iteration_index,
    IterationIndex iteration_offset,
    const SDDPOptions& opts,
    int dropped,
    int fcuts,
    int solves) noexcept -> ConvergenceCheck
{
  ConvergenceCheck c;
  fill_convergence_gates(
      c, iteration_index, iteration_offset, opts, dropped, fcuts, solves);
  if (gap_stop_enabled(opts)) {
    c.gap_ok = sddp_gap_converged(scene_gap, opts.convergence_tol);
  }
  return c;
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
/// @param sampled  sampled forward pass (``SampledStationaryInputs``):
///        the opt-in floor test reads ``window_mean_gap``, the window
///        counts own samples only and, when
///        ``ci_required``, the CI test must hold.  ``nullptr`` (persistent
///        forward pass, the default) keeps the per-iteration rule.
[[nodiscard]] inline auto evaluate_convergence_check(
    const SDDPIterationResult& ir,
    IterationIndex iteration_index,
    IterationIndex iteration_offset,
    const SDDPOptions& opts,
    std::size_t own_iterations,
    std::size_t first_cut_iteration,
    std::size_t seeded_iterations = 0,
    bool stateless = false,
    const SampledStationaryInputs* sampled = nullptr) noexcept
    -> ConvergenceCheck
{
  ConvergenceCheck c;
  // Stateless (no state link, no loaded cut): the cuts are constants and
  // the bounds, once equal, cannot move.  An exact 0 gap stops the run
  // in every convergence mode.
  c.stateless_gap_ok =
      stateless && std::abs(ir.effective_gap()) <= kSddpGapFpEpsilon;

  fill_convergence_gates(c,
                         iteration_index,
                         iteration_offset,
                         opts,
                         ir.apertures_dropped,
                         ir.aperture_fcuts,
                         ir.aperture_solves);

  // Stall signals of the watched bounds (``stationary_bound``).
  const auto stall_signals = [&]
  {
    c.ub_stalled = ir.gap_change < opts.stationary_tol && ir.gap_change < 1.0;
    // `ub_lb`: the LB need only be moderately stationary (looser
    // `stationary_lb_tol`); every other mode tests it at `stationary_tol`.
    const double lb_tol = opts.stationary_bound == StationaryBound::ub_lb
        ? std::max(opts.stationary_tol, opts.stationary_lb_tol)
        : opts.stationary_tol;
    c.lb_stalled = ir.lb_change < lb_tol && ir.lb_change < 1.0;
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
      case StationaryBound::ub_lb:
        c.stationary_signal = c.ub_stalled && c.lb_stalled;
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
    // Frozen-LB guard (no gap test): an LB at exactly 0 under a non-zero
    // UB has never been bound by a cut.
    const double ub_abs = std::abs(ir.upper_bound);
    c.lb_nonzero =
        std::abs(ir.lower_bound) > kSddpGapFpEpsilon * std::max(1.0, ub_abs)
        || !(ub_abs > kSddpGapFpEpsilon);
  };

  if (opts.risk_averse()) {
    // Nested mean-CVaR (`risk_measure = cvar`): the LB is the
    // risk-adjusted value, the forward UB the simulated expected cost of
    // the policy — not an upper bound of the LB's objective, so no gap is
    // a convergence signal (and LB above UB is no overshoot): no gap
    // test and no floor.  The stall signals still follow
    // `stationary_bound`: the simulated cost is no bound but it is the
    // policy's own stability signal.  Watching the LB alone stopped runs
    // whose LB still sat on its first-iteration value while the policy
    // was improving (PSR Brazil GEP: LB flat for 5 iterations, simulated
    // cost -56 % over the window).
    c.risk_averse = true;
    c.stateless_gap_ok = false;
    if (opts.stationarity_enabled()) {
      stall_signals();
      c.above_floor = true;
      c.stationary_ok = c.stationary_signal && c.window_full && c.lb_nonzero;
    }
  } else if (gap_stop_enabled(opts)) {
    // `effective_gap()` = corrected gap (UB + E[Φ'(v_T)] − LB) when
    // boundary cuts are loaded, the raw gap otherwise.
    c.gap_ok = sddp_gap_converged(ir.effective_gap(), opts.convergence_tol);
  } else if (sampled == nullptr) {
    // The UB-LB gap is no criterion: only the opt-in floor reads it.
    stall_signals();
    const double gap = ir.effective_gap();
    c.above_floor = gap > opts.stationary_gap_floor;
    c.lb_above_ub = gap <= kSddpLbAboveUbWarnGap;
    c.stationary_ok =
        c.stationary_signal && c.window_full && c.lb_nonzero && c.above_floor;
  } else {
    // Sampled forward pass: one iteration's UB is one sample, so the
    // window needs `stationary_window` OWN samples (seeded cascade bounds
    // are not samples of this level's policy).  The opt-in floor reads
    // the window mean, falling back to the iteration's gap when the mean
    // is not available so a foreign-cut LB-above-UB state is still
    // reported as such.  The gap is no criterion otherwise.
    stall_signals();
    // Same own-sample count as `window_mean_gap` (current included).
    c.window_full = c.window_full
        && own_iterations + 1
            >= static_cast<std::size_t>(opts.stationary_window)
                + first_cut_iteration;
    const double gap = sampled->window_mean_gap;
    c.sampled_gap = gap;
    c.above_floor = std::isnan(gap)
        ? ir.effective_gap() > opts.stationary_gap_floor
        : gap > opts.stationary_gap_floor;
    c.lb_above_ub = gap <= kSddpLbAboveUbWarnGap;
    const bool ok_but_ci =
        c.stationary_signal && c.window_full && c.lb_nonzero && c.above_floor;
    c.ci_vetoed = ok_but_ci && sampled->ci_required && !sampled->ci_ok;
    c.stationary_ok = ok_but_ci && !c.ci_vetoed;
  }

  return c;
}

/// Why the convergence test of one SDDP iteration stopped the training
/// (``none``: keep iterating).  Decided by ``convergence_stop`` for the
/// synchronous and the asynchronous path alike.
enum class ConvergenceStop : std::uint8_t
{
  none,
  gap,  ///< primary gap test (``convergence_tol``, stationarity off)
  stateless,  ///< no state variables and LB = UB (``stateless_gap_ok``)
  stationary,  ///< the watched bound(s) stalled (``stationary_ok``)
  statistical,  ///< statistical CI test (``convergence_mode = statistical``)
  stalled,  ///< not converged: stationary, but dropped apertures refused
            ///< the stop in ``stationary_window`` consecutive iterations
};

/// The PLP-style statistical CI test of one iteration: the
/// probability-weighted, feasible-only mean and standard deviation of the
/// per-scene UBs, and the threshold ``z·σ̂/√N_feasible``.  With fewer than
/// two feasible scenes the threshold is +inf (``computable()`` false).
struct StatisticalCi
{
  std::size_t n_feasible {0};
  double sigma {0.0};
  double z_score {0.0};
  double gap_abs {0.0};
  double threshold {std::numeric_limits<double>::infinity()};

  [[nodiscard]] constexpr bool computable() const noexcept
  {
    return n_feasible >= 2;
  }
  /// Gap within the CI (tiny negative = FP noise, accepted).
  [[nodiscard]] constexpr bool ok() const noexcept
  {
    return gap_abs > -kSddpGapFpEpsilon && gap_abs <= threshold;
  }
};

/// The statistical CI test is consulted for an iteration: mode
/// ``statistical`` with ``convergence_confidence > 0``, risk neutral, more
/// than one scene bound, and the shared gates (``past_min_iterations``,
/// ``apertures_ok``) pass.
[[nodiscard]] constexpr auto statistical_ci_applies(
    const ConvergenceCheck& c,
    const SDDPOptions& opts,
    std::size_t num_scene_bounds) noexcept -> bool
{
  return opts.convergence_mode == ConvergenceMode::statistical
      && !opts.risk_averse() && opts.convergence_confidence > 0.0
      && num_scene_bounds > 1 && c.past_min_iterations && c.apertures_ok;
}

/// THE SDDP stop decision of one iteration, shared by
/// ``SDDPMethod::iterate()`` and ``SDDPMethod::solve_async()``:
/// ``ConvergenceCheck::converged()`` first (gap, stateless, stationary),
/// then the statistical CI test when @p ci_applies
/// (``statistical_ci_applies``) and @p ci_ok.
[[nodiscard]] constexpr auto convergence_stop(const ConvergenceCheck& c,
                                              bool ci_applies,
                                              bool ci_ok) noexcept
    -> ConvergenceStop
{
  if (c.converged()) {
    if (c.gap_ok && c.apertures_ok) {
      return ConvergenceStop::gap;
    }
    if (c.stationary_ok && c.stationary_apertures_ok) {
      return ConvergenceStop::stationary;
    }
    return ConvergenceStop::stateless;
  }
  if (ci_applies && ci_ok) {
    return ConvergenceStop::statistical;
  }
  return ConvergenceStop::none;
}

/// The training is stalled on dropped apertures: @p current (its
/// ``stationary_drop_blocked`` set) and the last ``window - 1`` iterations
/// of @p results all met the stationary criterion and were refused only
/// because of dropped apertures.  Counted in iterations, never in wall
/// time; the gap is not read.
[[nodiscard]] inline auto stalled_on_aperture_drops(
    const SDDPIterationResult& current,
    const std::vector<SDDPIterationResult>& results,
    int window) noexcept -> bool
{
  if (!current.stationary_drop_blocked) {
    return false;
  }
  const auto before = static_cast<std::size_t>(std::max(1, window)) - 1;
  if (results.size() < before) {
    return false;
  }
  return std::all_of(results.end() - static_cast<std::ptrdiff_t>(before),
                     results.end(),
                     [](const SDDPIterationResult& r)
                     { return r.stationary_drop_blocked; });
}

/// Set the convergence flags of @p ir for the stop @p stop (no-op for
/// ``none``).
inline void apply_convergence_stop(SDDPIterationResult& ir,
                                   const ConvergenceCheck& c,
                                   ConvergenceStop stop,
                                   StationaryBound mode) noexcept
{
  switch (stop) {
    case ConvergenceStop::none:
      return;
    case ConvergenceStop::stalled:
      ir.stalled = true;  // the training ends, not converged
      return;
    case ConvergenceStop::gap:
    case ConvergenceStop::stateless:
      break;
    case ConvergenceStop::stationary:
      ir.stationary_converged = true;
      ir.stationary_with_fcuts = c.stationary_past_fcuts();
      ir.stalled_bound = c.stalled_bound(mode);
      break;
    case ConvergenceStop::statistical:
      ir.statistical_converged = true;
      break;
  }
  ir.converged = true;
}

/// Result of ``SDDPMethod::decide_iteration_stop``.
struct IterationStop
{
  ConvergenceCheck check;
  ConvergenceStop stop {ConvergenceStop::none};
  bool ci_applies {false};
  StatisticalCi ci;
};

}  // namespace gtopt
