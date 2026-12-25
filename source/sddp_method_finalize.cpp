/**
 * @file      sddp_method_finalize.cpp
 * @brief     SDDPMethod iteration bounds, finalisation, API status and
 * checkpoints
 * @date      2026-12-18
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Split out of sddp_method_iteration.cpp (pure move): upper/lower bound
 * aggregation, boundary gap, iteration-result finalisation (convergence,
 * stationarity), API status / checkpoint signalling and the
 * SDDPPlanningMethod constructor.
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <expected>
#include <filesystem>
#include <format>
#include <future>
#include <map>
#include <numeric>
#include <ranges>
#include <set>
#include <span>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtopt/as_label.hpp>
#include <gtopt/coordinator_pool.hpp>
#include <gtopt/future_cost_lp.hpp>
#include <gtopt/hardware_info.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/lp_debug_writer.hpp>
#include <gtopt/memory_compress.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_backward_trace.hpp>
#include <gtopt/sddp_convergence_check.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_cut_sharing.hpp>
#include <gtopt/sddp_forward_crossover.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_pool.hpp>
#include <gtopt/signal_manager.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/solver_status.hpp>
#include <gtopt/std_compat.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

void SDDPMethod::compute_iteration_bounds(
    SDDPIterationResult& ir,
    std::span<const uint8_t> scene_feasible,
    std::span<const double> /*weights — vestigial, see note below*/) const
{
  // ── Bounds aggregation (post-2026-05-02 fix) ──
  //
  // Each per-scene UB / LB already has scenario probability baked
  // in via ``CostHelper::block_ecost`` (cost × probability_factor ×
  // discount × duration applied to every LP cost coefficient — see
  // include/gtopt/cost_helper.hpp).  The forward pass returns
  // ``scene_upper_bounds[s] = li.get_obj_value() ≈ p_s × physical_cost(s)``
  // and the master LP's phase-0 ``get_obj_value()`` likewise carries
  // ``p_s`` baked in.  The cross-scene aggregation is therefore
  // a plain SUM — multiplying by another ``weights[s] = p_s``
  // (whether renormalised or not) double-counts probability and
  // shrinks the bounds by a factor of ``p_s`` per scene.  The
  // reported gap ratio happens to be invariant to this scaling
  // (the factor cancels in numerator and denominator), which is
  // why the bug went undetected for a long time — but the
  // absolute UB / LB printed in the log were wrong.
  //
  // Infeasible scenes contribute 0 (skipped from the loop).  This
  // is the correct semantic ``E[cost · 1_{feasible}]``: the LP for
  // those scenes did not solve, so they have no cost to add to
  // the expectation.  The missing probability mass is surfaced via
  // the ``feasible=K/N`` headline clause (Layer 1, commit 4dd87e17)
  // and the ``scene_probability_lost`` field below.
  //
  // The ``weights`` parameter is now vestigial — it is still
  // produced by ``compute_scene_weights`` for cut-sharing
  // aggregation but is no longer consulted here.  Keeping the
  // signature stable avoids touching every caller.
  //
  // Physical ($) units — must match the physical-space UB
  // aggregated in ``sddp_forward_pass`` (which uses
  // ``get_obj_value()`` after commit dd5c88ee).  Reading
  // ``get_obj_value_raw()`` here would put UB and LB in different
  // unit spaces, producing a gap = (UB − LB) / |UB| ≈
  // ``(scale_objective − 1) / scale_objective`` that never closes
  // regardless of cut quality (a national case at
  // ``scale_objective = 1000``: a permanent ≈ 0.999 gap).
  const auto num_scenes = planning_lp().simulation().scene_count();
  ir.scene_lower_bounds.resize(num_scenes, 0.0);

  double upper = 0.0;
  double lower = 0.0;
  double rewards = 0.0;
  for (const auto scene : iota_range<SceneIndex>(0, num_scenes)) {
    if (scene_feasible[scene] == 0U) {
      continue;
    }
    upper += ir.scene_upper_bounds[scene];
    // Phase states exist only for scenes the forward pass set up
    // (some callers size the scene vectors before initialisation).
    if (std::cmp_less(Index {scene}, m_scene_phase_states_.size())) {
      for (const auto& st : m_scene_phase_states_[scene]) {
        rewards += st.forward_agreement_rewards;
      }
    }
    // Per-scene LB = master.get_obj_value().  The α-rebase constant c̄ is
    // folded into this first-phase master LP's native objective offset at
    // boundary-cut load, so `get_obj_value()` already reflects the
    // algebraically-original physical objective.  Adding
    // `scene_alpha_offset()` here would double-count.
    // `shared_root_phase`: a scene that adopted the leader's phase 0 did
    // not solve its own phase-0 LP; its LB is the adopted objective.
    const double lb_si = shared_root_adopted(scene)
        ? m_shared_root_lb_[static_cast<std::size_t>(scene)].value_or(0.0)
        : planning_lp()
              .system(scene, first_phase_index())
              .linear_interface()
              .get_obj_value();
    ir.scene_lower_bounds[scene] = lb_si;
    lower += lb_si;
  }
  ir.upper_bound = upper;
  ir.lower_bound = lower;
  ir.lower_bound_raw = lower;
  ir.agreement_rewards = rewards;
  ir.upper_bound_net = upper - rewards;

  compute_boundary_gap(ir, scene_feasible);
  compute_scene_probability_lost(ir, scene_feasible);
}

void SDDPMethod::compute_scene_probability_lost(
    SDDPIterationResult& ir, std::span<const uint8_t> scene_feasible) const
{
  // Layer 3 diagnostic: fraction of original probability mass
  // missing from the bounds (i.e. mass on infeasible scenes).
  // Always populated; equals 0 when every scene is feasible.
  const auto& scenes = planning_lp().simulation().scenes();
  double total_p = 0.0;
  double lost_p = 0.0;
  const auto num_scenes = planning_lp().simulation().scene_count();
  for (const auto scene : iota_range<SceneIndex>(0, num_scenes)) {
    const double p = scenes[scene].probability_factor();
    total_p += p;
    if (scene_feasible[scene] == 0U) {
      lost_p += p;
    }
  }
  ir.scene_probability_lost = (total_p > 0.0) ? lost_p / total_p : 0.0;
}

void SDDPMethod::log_ub_best_no_eligible(const UbBestSignal& signal,
                                         IterationIndex iteration_index)
{
  if (signal.no_eligible) {
    SPDLOG_INFO(
        "SDDP Iter [i{}]: ub_best: no eligible iteration ({}); best-UB "
        "signal not checked",
        gtopt::uid_of(iteration_index),
        ub_best_no_eligible_reason(signal));
  }
}

SceneForwardValues SDDPMethod::scene_forward_values(SceneIndex scene) const
{
  SceneForwardValues fv;
  if (!std::cmp_less(Index {scene}, m_scene_phase_states_.size())) {
    return fv;
  }
  const auto& states = m_scene_phase_states_[scene];
  for (const auto& st : states) {
    fv.agreement_rewards += st.forward_agreement_rewards;
  }
  const auto& sim = planning_lp().simulation();
  if (const auto last = sim.last_phase_index(); to_size(last) < states.size()) {
    fv.terminal_future_cost = states[last].forward_future_cost;
  }
  if (to_size(first_phase_index()) < states.size()) {
    fv.master_interior = states[first_phase_index()].forward_interior;
    fv.master_alpha_pinned = states[first_phase_index()].forward_alpha_pinned;
  }
  return fv;
}

void SDDPMethod::apply_lower_bound_mode(
    SDDPIterationResult& ir,
    std::span<const uint8_t> scene_feasible,
    std::span<const SceneForwardValues> forward)
{
  // #947: every master value is a valid lower bound while the cuts and
  // the α floor are valid, so the best one of this solve is too.  The
  // reported LB (and so the gap, the boundary accounting and the ΔLB
  // stationarity signal, which all read `ir.lower_bound`) is the running
  // maximum under `best`; `lower_bound_raw` keeps the master value.
  ir.lower_bound_raw = ir.lower_bound;
  // Only a master value that IS a lower bound may enter the running
  // maximum.  Until the first optimality cut reaches the first phase its
  // α is still pinned at the bootstrap value 0: the master value is then
  // a lower bound only when the future cost is proven non-negative
  // (`future_cost_nonnegative`).  With a negative cost-to-go (e.g. a
  // negative water value) the first iteration's value is ABOVE the
  // optimum; it is reported for that iteration as before, but it must not
  // be remembered.  The proof runs in every `alpha_floor_mode`.
  bool bootstrap_pinned = false;
  if (planning_lp().simulation().phase_count() > 1
      && !planning_lp().future_cost_nonnegative(first_phase_index()))
  {
    const auto first_phase_uid = uid_of(first_phase_index());
    for (const auto scene :
         iota_range<SceneIndex>(0, planning_lp().simulation().scene_count()))
    {
      if (scene_feasible[scene] == 0U) {
        continue;
      }
      const auto& cuts = m_cut_store_.at(scene);
      const bool has_cut =
          std::ranges::any_of(cuts,
                              [first_phase_uid](const StoredCut& sc)
                              {
                                return sc.type == CutType::Optimality
                                    && sc.phase_uid == first_phase_uid;
                              });
      // The cut store alone is not enough: a cut added by THIS
      // iteration's backward pass did not bound the master value the
      // forward pass computed (the first iteration of a solve or level),
      // and under multicut one cut does not release the other scenes'
      // columns.  The forward pass recorded the pin as it solved.
      bool pinned_at_forward = false;
      if (!forward.empty()) {
        pinned_at_forward = to_size(scene) < forward.size()
            && forward[to_size(scene)].master_alpha_pinned;
      } else if (std::cmp_less(Index {scene}, m_scene_phase_states_.size())) {
        pinned_at_forward = m_scene_phase_states_[scene][first_phase_index()]
                                .forward_alpha_pinned;
      }
      bootstrap_pinned = bootstrap_pinned || !has_cut || pinned_at_forward;
    }
  }
  // A pinned master value is not a bound: it never raises the reported
  // LB above the best valid one (before the fix `best` took the max of
  // the two, so a pinned value above it was reported).  With no valid
  // bound yet it is reported as before, flagged.
  // Under `lower_bound_mode = last` the raw value is reported, flagged.
  const bool best_mode = m_options_.lower_bound_mode != LowerBoundMode::last;
  if (bootstrap_pinned) {
    const bool has_best = best_mode && m_best_lower_bound_.has_value();
    ir.lower_bound = has_best ? *m_best_lower_bound_ : ir.lower_bound_raw;
    ir.lower_bound_pinned = !has_best;
  } else {
    ir.lower_bound = reported_lower_bound(
        ir.lower_bound_raw, m_best_lower_bound_, m_options_.lower_bound_mode);
  }
  // A master solved by an interior method (barrier, crossover none)
  // reports the PRIMAL value of an interior point, which sits above the
  // LP optimum by the barrier gap.  It may be reported for its own
  // iteration, as before, but it enters the running maximum lowered by
  // the same relative guard as the cut intercepts
  // (`interior_cut_rel_gap`): otherwise a later iteration reports that
  // noise as its lower bound and LB exceeds UB in the last digits.
  bool interior = false;
  for (const auto scene :
       iota_range<SceneIndex>(0, planning_lp().simulation().scene_count()))
  {
    if (scene_feasible[scene] == 0U) {
      continue;
    }
    if (!forward.empty()) {
      interior = interior
          || (to_size(scene) < forward.size()
              && forward[to_size(scene)].master_interior);
    } else if (std::cmp_less(Index {scene}, m_scene_phase_states_.size())) {
      interior = interior
          || m_scene_phase_states_[scene][first_phase_index()].forward_interior;
    }
  }
  if (const auto kept = remembered_lower_bound(
          ir.lower_bound_raw, interior, bootstrap_pinned))
  {
    m_best_lower_bound_ =
        m_best_lower_bound_ ? std::max(*m_best_lower_bound_, *kept) : *kept;
  }
  if (ir.lower_bound != ir.lower_bound_raw) {
    compute_boundary_gap(ir, scene_feasible, forward);
  }
}

void SDDPMethod::compute_boundary_gap(
    SDDPIterationResult& ir,
    std::span<const uint8_t> scene_feasible,
    std::span<const SceneForwardValues> forward) const
{
  ir.boundary = {};
  if (!m_boundary_cuts_loaded_) {
    return;
  }
  // E[Φ'(v_T)] at the forward pass's final states: the last phase's
  // weighted α / φ_j value recorded by the forward pass
  // (`PhaseStateInfo::forward_future_cost`, physical $, p_s folded in),
  // summed over feasible scenes — the same aggregation as UB / LB.
  const auto& sim = planning_lp().simulation();
  const auto last_phase = sim.last_phase_index();
  const bool terminal_in_ub =
      m_options_.boundary_cuts_mode == BoundaryCutsMode::phi_expectation;
  double terminal = 0.0;
  double c_bar = 0.0;
  double abs_opex = 0.0;
  for (const auto scene : iota_range<SceneIndex>(0, sim.scene_count())) {
    if (scene_feasible[scene] == 0U) {
      continue;
    }
    double phi_s = 0.0;
    if (!forward.empty()) {
      if (to_size(scene) >= forward.size()) {
        continue;
      }
      phi_s = forward[to_size(scene)].terminal_future_cost;
    } else {
      if (to_size(scene) >= m_scene_phase_states_.size()) {
        continue;
      }
      const auto& states = m_scene_phase_states_[scene];
      phi_s = to_size(last_phase) < states.size()
          ? states[last_phase].forward_future_cost
          : 0.0;
    }
    const double cbar_s = to_size(scene) < m_scene_alpha_restitution_.size()
        ? m_scene_alpha_restitution_[scene]
        : 0.0;
    const double ub_s = to_size(scene) < ir.scene_upper_bounds.size()
        ? ir.scene_upper_bounds[scene]
        : 0.0;
    terminal += phi_s;
    c_bar += cbar_s;
    abs_opex += std::abs(ub_s - cbar_s - (terminal_in_ub ? phi_s : 0.0));
  }
  ir.boundary = compute_boundary_gap_diagnostics(ir.upper_bound,
                                                 ir.lower_bound,
                                                 terminal,
                                                 c_bar,
                                                 abs_opex,
                                                 terminal_in_ub);
}

void SDDPMethod::finalize_iteration_result(
    SDDPIterationResult& ir,
    IterationIndex iteration_index,
    const std::vector<SDDPIterationResult>& results)
{
  ir.gap = compute_convergence_gap(ir.upper_bound, ir.lower_bound);

  // Compute gap_change against the stationary look-back window so the
  // mid-iteration log below reports the same value carried forward to
  // the downstream "Iter [iN]: done" and stationary-convergence logs.
  // Keep the 1.0 sentinel when stationarity tracking is disabled or no
  // prior results exist (and no cross-level seed is installed) — the
  // same default used when constructing ir.
  if (m_options_.stationary_window > 0 && m_options_.stationary_tol > 0.0) {
    // Walk a combined index over ``[seed ⧺ results]`` (seed entries
    // are oldest-first; last seed entry is the previous cascade
    // level's most recent iter).  This lets a ``stationary_window=N``
    // configuration exercise a real N-iter lookback at iter 1 of a
    // new cascade level.  See :func:`seed_prior_bounds`
    // for the seed-array rationale and convergence-safety pairing
    // with ``min_iterations >= 2``.
    const auto window = static_cast<std::size_t>(m_options_.stationary_window);
    const std::size_t seed_n = m_seed_prior_history_.size();
    const std::size_t avail = seed_n + results.size();
    const std::size_t lookback = std::min(window, avail);
    if (lookback > 0) {
      // Index counted from the OLDEST entry in the combined sequence.
      const std::size_t pos = avail - lookback;
      // Stationarity tracked on UB, not on the (UB-LB) gap — UB is the
      // unbiased Monte-Carlo estimate of the realised policy cost and
      // is the quantity we are optimising.  Δgap_relative computed on a
      // signed gap was confounded by zero-crossings (the denominator
      // shrinks to 0 right when the cuts overshoot, blowing the
      // relative metric up to thousands of percent).  See
      // :member:`SDDPIterationResult::gap_change`.
      const PriorIterBounds old = (pos < seed_n)
          ? m_seed_prior_history_[pos]
          : PriorIterBounds {
                .upper_bound = results[pos - seed_n].upper_bound,
                .lower_bound = results[pos - seed_n].lower_bound,
            };
      ir.gap_change = relative_bound_change(ir.upper_bound, old.upper_bound);
      // LB twin of the ΔUB signal, read by the bound-stall stop
      // (``SDDPOptions::stationary_bound``).
      ir.lb_change = relative_bound_change(ir.lower_bound, old.lower_bound);
    }
    // Best-UB improvement (``stationary_bound = ub_best`` / the best-UB
    // half of ``ub_best_lb``): ``stationary_ub_best_filter`` decides which
    // iterations rank, ``stationary_window_scope`` whether the look-back
    // may reach the seeded previous-level bounds (two-sided there, so a
    // cheaper previous model never pins the minimum).  Same helper as
    // the async path.
    const auto ub_best =
        ub_best_signal(m_seed_prior_history_, results, ir, window, m_options_);
    ir.ub_best_change = ub_best.change;
    log_ub_best_no_eligible(ub_best, iteration_index);
  }

  // Convergence semantics: this function only computes ``ir.gap`` and
  // ``ir.gap_change``.  The decision is taken downstream in
  // ``evaluate_convergence_check`` / ``ConvergenceCheck``
  // (sddp_iteration.cpp) once ``min_iterations`` is cleared, using
  // exactly one signal selected by ``SDDPOptions::stationarity_enabled``:
  //
  //   * stationarity enabled (default) — ΔUB stationarity
  //     ``gap_change < stationary_tol`` is the SOLE signal: UB is the
  //     unbiased Monte-Carlo estimate of the realised policy cost, and
  //     under multi-cut / aperture overshoot the signed gap zero-crosses
  //     before the policy stabilises, so the gap never stops the run.
  //   * stationarity disabled (``stationary_tol <= 0``,
  //     ``stationary_window <= 0`` or ``gap_only``) — primary gap test
  //     ``sddp_gap_converged(gap, convergence_tol)``, i.e.
  //     ``-kSddpGapFpEpsilon < gap < convergence_tol``.  The 2026-05-14
  //     rewrite had dropped this exit everywhere, so such runs had no
  //     exit at all (UB == LB yet iterating to ``max_iterations``).
  //
  //   The negative-gap WARN below still fires on pathological |gap|
  //   so post-mortem readers see the LB-overshoot in the trace.
  const auto tol = m_options_.convergence_tol;

  // WARN threshold is more lenient than the convergence-decision
  // threshold.  A negative gap of order 1e-3 to 1e-2 is typical
  // dual-noise compounding from high-κ basis (cuts overshoot UB by
  // ~0.1-1% relative on κ ≈ 10⁹ runs) and isn't actionable — the
  // bounds are essentially co-incident.  Only WARN when the negative
  // gap is large enough to indicate a genuine cut-construction
  // pathology, not just numerical noise.  Threshold scales with
  // convergence_tol so the warn matches the user's accuracy
  // expectation: 5× tol means "out of normal numerical noise band
  // by 5× the convergence target".  Falls back to kSddpGapFpEpsilon
  // for users who set tol very small.
  const auto neg_gap_warn_threshold =
      std::max(kSddpGapFpEpsilon, 5.0 * std::abs(tol));
  // With boundary (terminal FutureCost) cuts the raw gap is biased by
  // −E[Φ'(v_T)] (the UB strips the terminal α the LB carries), so LB > UB
  // is EXPECTED even with valid cuts.  The negative-gap test — and the
  // gap-convergence tests downstream (`effective_gap`) — then read the
  // corrected gap (UB* − LB)/max(1,|UB*|), UB* = UB + E[Φ'(v_T)]; only
  // the residual over-estimation LB − UB* counts as an overshoot.
  // Without boundary cuts `effective_gap() == gap` (old behaviour).
  const auto& bd = ir.boundary;
  const double eff_gap = ir.effective_gap();
  // Nested mean-CVaR (`risk_measure = cvar`): the LB is the risk-adjusted
  // value and the UB the simulated EXPECTED cost of the policy — two
  // different objectives, so the gap (and LB above UB) means nothing.
  // Report the two values side by side instead of any gap warning.
  const bool gap_meaningful = !m_options_.risk_averse();
  if (!gap_meaningful) {
    SPDLOG_INFO(
        "SDDP Iter [i{}]: nested mean-CVaR (alpha={}, weight={}): "
        "risk-adjusted LB={}  simulated expected cost={} (not a bound of "
        "the LB; the gap is not a stop criterion)",
        gtopt::uid_of(iteration_index),
        m_options_.cvar_alpha,
        m_options_.cvar_weight,
        format_si(ir.lower_bound),
        format_si(ir.upper_bound));
  } else if (bd.active) {
    // The per-iteration accounting line is part of the iteration summary
    // block (`iter N  bcut ...`, sddp_iteration.cpp).
    if (bd.overestimation_exceeds(neg_gap_warn_threshold)) {
      SPDLOG_WARN(
          "SDDP Iter [i{}]: cut OVER-ESTIMATION beyond the terminal FCF "
          "accounting: LB − (UB + E[Φ'(v_T)]) = {} = {:.4f} of |ub*| and "
          "{:.4f} of E|opex| (threshold {:.2e}) — some cut claims more "
          "future cost than the forward pass realises (invalid / foreign "
          "cuts on intermediate phases, shared cuts across non-identical "
          "scenes, forward scenes drawn from another distribution than "
          "the backward apertures — the LB is the aperture expectation — "
          "or numerical overshoot).  The gap test will not declare "
          "[CONVERGED] while it persists; bound stationarity "
          "(stationary_tol > 0) still can while the signed gap stays "
          "above stationary_gap_floor.",
          gtopt::uid_of(iteration_index),
          format_si(bd.overestimation),
          bd.overestimation_vs_ub(),
          bd.overestimation_vs_opex(),
          neg_gap_warn_threshold);
    }
  } else if (eff_gap < -neg_gap_warn_threshold) {
    SPDLOG_WARN(
        "SDDP Iter [i{}]: SIGNIFICANT negative gap = {:.6f} "
        "(ub={}, lb={}) — lb > ub by more than {:.4f} of ub; "
        "cuts likely overshoot the optimum. The gap test will not "
        "declare [CONVERGED] while it persists; bound stationarity "
        "(stationary_tol > 0) still can while the gap stays above "
        "stationary_gap_floor.",
        gtopt::uid_of(iteration_index),
        ir.gap,
        format_si(ir.upper_bound),
        format_si(ir.lower_bound),
        neg_gap_warn_threshold);
  }
  if (gap_meaningful && eff_gap < -kSddpGapFpEpsilon
      && eff_gap >= -neg_gap_warn_threshold)
  {
    // Within the dual-noise band — log at DEBUG so post-mortem can
    // see it but normal operators don't get woken up by it.
    SPDLOG_DEBUG(
        "SDDP Iter [i{}]: negative {}gap = {:.6f} within numerical noise "
        "(threshold {:.4f}); treating as non-converging without WARN",
        gtopt::uid_of(iteration_index),
        bd.active ? "corrected " : "",
        eff_gap,
        neg_gap_warn_threshold);
  }
  // ``ir.converged`` is intentionally left at its default ``false``
  // here.  The convergence decision is applied downstream by the
  // caller (``SDDPMethod::iterate()`` and ``solve_async()``) via
  // ``evaluate_convergence_check`` —
  // ``past_min_iter`` is recomputed inside that helper.

  // Agreement valuations (positive-uvalue rights) ride in the UB as
  // negative costs; report the UB net of them next to the raw UB.
  if (ir.agreement_rewards != 0.0) {
    SPDLOG_INFO("SDDP Iter [i{}]: ub={} agreement_rewards={} ub_net={}",
                gtopt::uid_of(iteration_index),
                format_si(ir.upper_bound),
                format_si(ir.agreement_rewards),
                format_si(ir.upper_bound_net));
  }

  publish_live_metrics_(LiveMetrics {
      .iteration = iteration_index,
      .gap = ir.gap,
      .lower_bound = ir.lower_bound,
      .upper_bound = ir.upper_bound,
      .converged = ir.converged,
  });

  // Per-iteration end-of-iteration summary is emitted from
  // sddp_iteration.cpp (`SDDP Iter [i{}]: done in ...`).  Keep only the
  // TRACE breakdown here for very-verbose post-mortem analysis; the
  // INFO-level subset duplicated the iteration-summary line.
  SPDLOG_TRACE(
      "SDDP iter {}: LB={:.4f} UB={:.4f} gap={:.6f} gap_change={:.6f} "
      "lb_change={:.6f} ub_best_change={:.6f} cuts={} infeas_cuts={} "
      "fwd={:.3f}s bwd={:.3f}s "
      "total={:.3f}s{}",
      gtopt::uid_of(iteration_index),
      ir.lower_bound,
      ir.upper_bound,
      ir.gap,
      ir.gap_change,
      ir.lb_change,
      ir.ub_best_change,
      ir.cuts_added,
      ir.infeasible_cuts_added,
      ir.forward_pass_s,
      ir.backward_pass_s,
      ir.iteration_s,
      ir.converged ? " [CONVERGED]" : "");
}

std::string_view SDDPMethod::terminal_api_status() const
{
  if (live_metrics_()->converged) {
    return "converged";
  }
  // Before the stop: the async loop ends a stalled training through its
  // internal stop flag.
  if (m_training_stalled_.load()) {
    return "stalled";
  }
  // The stop before the mismatch: a stopped run's simulated policy departs from
  // the last training bounds because the training was cut short.
  if (m_stop_requested_.load() || check_sentinel_stop()
      || check_api_stop_request()
      || ProcessControl::instance().stop_requested())
  {
    return "stopped";
  }
  // `simulation_ub_check = warn_and_unconverge` cleared the flag: the
  // training converged, the simulated policy did not match it.
  if (m_sim_ub_mismatch_.value_or(false)
      && m_options_.simulation_ub_check
          == SimulationUbCheck::warn_and_unconverge)
  {
    return "simulation_ub_mismatch";
  }
  return "max_iterations";
}

void SDDPMethod::maybe_write_api_status(
    const std::string& status_file,
    const std::vector<SDDPIterationResult>& results,
    std::chrono::steady_clock::time_point solve_start,
    SolverMonitor& monitor,
    std::string_view final_status) const
{
  if (!m_options_.enable_api || status_file.empty()) {
    return;
  }
  const double elapsed = std::chrono::duration<double>(
                             std::chrono::steady_clock::now() - solve_start)
                             .count();
  // Query the actual solver identity from the first available LP
  std::string solver_id;
  if (!planning_lp().systems().empty()
      && !planning_lp().systems().front().empty())
  {
    solver_id =
        planning_lp().systems().front().front().linear_interface().solver_id();
  }

  // Read the 5 per-iteration metrics from a single coherent snapshot
  // so `iteration` can never come from a different step than `gap`.
  const auto metrics = live_metrics_();
  const auto apertures = m_aperture_drops_.summary();
  const SolverStatusSnapshot snapshot {
      .iteration_index = metrics->iteration,
      .gap = metrics->gap,
      .lower_bound = metrics->lower_bound,
      .upper_bound = metrics->upper_bound,
      .converged = metrics->converged,
      .max_iterations = m_options_.max_iterations,
      .min_iterations = m_options_.min_iterations,
      .current_pass = current_pass(),
      .scenes_done = m_scenes_done_.load(),
      .solver = std::move(solver_id),
      .method = "sddp",
      .final_status = std::string {final_status},
      .phase_grid = &m_phase_grid_,
      .aperture_solves = apertures.solves,
      .aperture_infeasible = apertures.infeasible,
      .aperture_failed = apertures.failed,
      .aperture_dropped_last_iteration = apertures.dropped_in_last_iteration,
      .aperture_fcuts_last_iteration = apertures.fcuts_in_last_iteration(),
      .aperture_fcuts = apertures.fcuts,
      .aperture_fcut_fallbacks = apertures.fcut_fallbacks,
      .aperture_fcut_switched = apertures.switched_to_hard,
      .aperture_lb_cuts = apertures.lb_cuts,
      .aperture_skipped_cuts = apertures.skipped_cuts,
      .aperture_renormalised_cuts = apertures.renormalised_cuts,
      .simulation_ub_mismatch = m_sim_ub_mismatch_,
      .risk_measure = sddp_status_risk_measure(m_options_),
  };
  write_solver_status(status_file, results, elapsed, snapshot, monitor);
}

void SDDPMethod::save_cuts_for_iteration(
    IterationIndex iteration_index, std::span<const uint8_t> scene_feasible)
{
  // Pass `m_pool_` so the per-scene cut writes can be dispatched in
  // parallel (sequential fallback when null — only happens before
  // `solve()` has constructed the pool).
  m_cut_store_.save_cuts_for_iteration(iteration_index,
                                       scene_feasible,
                                       m_options_,
                                       planning_lp(),
                                       m_label_maker_,
                                       m_scene_phase_states_,
                                       m_pool_);
}

bool SDDPMethod::maybe_signal_checkpoint(
    IterationIndex iteration_index, std::span<const uint8_t> scene_feasible)
{
  if (!ProcessControl::instance().take_checkpoint()) {
    return false;
  }
  if (m_options_.cuts_output_file.empty()) {
    SPDLOG_WARN(
        "SIGUSR1 checkpoint at iteration {}: no cuts output file is "
        "configured (cut_directory empty), only the status file is current",
        gtopt::uid_of(iteration_index));
    return false;
  }
  save_cuts_for_iteration(iteration_index, scene_feasible);
  const auto mode = m_options_.cut_recovery_mode;
  if (mode != HotStartMode::keep && mode != HotStartMode::append) {
    if (auto result = save_cuts(m_options_.cuts_output_file); !result) {
      SPDLOG_WARN("SIGUSR1 checkpoint: could not save combined cuts: {}",
                  result.error().message);
    }
  }
  SPDLOG_INFO(
      "SIGUSR1 checkpoint at iteration {}: cuts saved to {}; the run "
      "continues",
      gtopt::uid_of(iteration_index),
      m_options_.cuts_output_file);
  return true;
}

std::string SDDPMethod::signal_status_line() const
{
  const auto metrics = live_metrics_();
  const auto pass_name = enum_name(m_current_pass_.load());
  return std::format(
      "SDDP iteration {} ({}, scenes done {}): LB={:.6g} UB={:.6g} "
      "gap={:.4g}{}",
      gtopt::uid_of(metrics->iteration),
      pass_name,
      m_scenes_done_.load(),
      metrics->lower_bound,
      metrics->upper_bound,
      metrics->gap,
      metrics->converged ? " [converged]" : "");
}

// ── solve() — now in sddp_iteration.cpp ─────────────────────────────────────

// ─── SDDPPlanningMethod ─────────────────────────────────────────────────────

SDDPPlanningMethod::SDDPPlanningMethod(SDDPOptions opts) noexcept
    : m_sddp_opts_(std::move(opts))
{
}

}  // namespace gtopt
