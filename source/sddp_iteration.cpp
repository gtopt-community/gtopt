/**
 * @file      sddp_iteration.cpp
 * @brief     SDDP main iteration loop (solve method)
 * @date      2026-03-22
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Extracted from sddp_solver.cpp — implements the main solve() loop
 * that orchestrates forward/backward passes, convergence checks,
 * cut sharing, monitoring, and persistence.
 */

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/enum_option.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/log_format.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_debug_writer.hpp>
#include <gtopt/output_write_status.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/saturating.hpp>
#include <gtopt/scope_exit.hpp>
#include <gtopt/sddp_algorithm_switch.hpp>
#include <gtopt/sddp_aperture_drops.hpp>
#include <gtopt/sddp_backward_seed.hpp>
#include <gtopt/sddp_common.hpp>
#include <gtopt/sddp_convergence_check.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_forward_crossover.hpp>
#include <gtopt/sddp_iteration_detail.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_pool.hpp>
#include <gtopt/signal_manager.hpp>
#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_stats.hpp>
#include <gtopt/solver_status.hpp>
#include <gtopt/strong_index_vector.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

namespace
{

/// Sum `SolverStats` across every `(scene, phase)` LP in the planning
/// grid.  Used to take a pre/post snapshot around the backward pass so
/// the per-iteration delta of the `bwd_*_s` timers can be logged.
[[nodiscard]] SolverStats aggregate_backward_stats(const PlanningLP& planning)
{
  SolverStats total {};
  const auto num_scenes = planning.simulation().scene_count();
  const auto num_phases = planning.simulation().phase_count();
  for (const auto si : iota_range<SceneIndex>(0, num_scenes)) {
    for (const auto pi : iota_range<PhaseIndex>(0, num_phases)) {
      total += planning.system(si, pi).linear_interface().solver_stats();
    }
  }
  return total;
}

/// Emit a single INFO line summarising the six backward-step timers for
/// an iteration.  Shown next to the standard "SDDP Iter [iN]: done ..."
/// so the per-iteration growth of each stage stays visible alongside the
/// total backward-pass wall time.
void log_backward_timing_breakdown(IterationIndex iteration_index,
                                   const SolverStats& delta,
                                   bool kappa_enabled)
{
  if (delta.bwd_step_count == 0) {
    return;
  }
  const auto n = static_cast<double>(delta.bwd_step_count);
  const auto to_ms = [n](double s_sum) noexcept { return 1000.0 * s_sum / n; };
  if (!kappa_enabled) {
    SPDLOG_INFO(
        "SDDP Backward [i{}]: step-avg(ms) rebuild={:.2f} build={:.2f} "
        "add_row={:.2f} store={:.2f} resolve={:.2f} — "
        "{} step(s), total(s) rebuild={:.2f} build={:.2f} add_row={:.2f} "
        "store={:.2f} resolve={:.2f}",
        gtopt::uid_of(iteration_index),
        to_ms(delta.bwd_lp_rebuild_s),
        to_ms(delta.bwd_cut_build_s),
        to_ms(delta.bwd_add_row_s),
        to_ms(delta.bwd_store_cut_s),
        to_ms(delta.bwd_resolve_s),
        delta.bwd_step_count,
        delta.bwd_lp_rebuild_s,
        delta.bwd_cut_build_s,
        delta.bwd_add_row_s,
        delta.bwd_store_cut_s,
        delta.bwd_resolve_s);
    return;
  }
  SPDLOG_INFO(
      "SDDP Backward [i{}]: step-avg(ms) rebuild={:.2f} build={:.2f} "
      "add_row={:.2f} store={:.2f} resolve={:.2f} kappa={:.2f} — "
      "{} step(s), total(s) rebuild={:.2f} build={:.2f} add_row={:.2f} "
      "store={:.2f} resolve={:.2f} kappa={:.2f}",
      gtopt::uid_of(iteration_index),
      to_ms(delta.bwd_lp_rebuild_s),
      to_ms(delta.bwd_cut_build_s),
      to_ms(delta.bwd_add_row_s),
      to_ms(delta.bwd_store_cut_s),
      to_ms(delta.bwd_resolve_s),
      to_ms(delta.bwd_kappa_s),
      delta.bwd_step_count,
      delta.bwd_lp_rebuild_s,
      delta.bwd_cut_build_s,
      delta.bwd_add_row_s,
      delta.bwd_store_cut_s,
      delta.bwd_resolve_s,
      delta.bwd_kappa_s);
}

/// Emit one INFO line with the backend solve effort of an SDDP pass:
/// number of LP solves, simplex iterations, solver-reported seconds
/// (summed over threads) and deterministic ticks — the per-LP numbers
/// needed to compare against another SDDP code (e.g. PLP) on the same
/// machine.  `wall_s` is the pass wall time, so solver_s / wall_s is
/// the effective solver parallelism.
void log_solve_effort(IterationIndex iteration_index,
                      std::string_view pass,
                      LPAlgo algorithm,
                      const SolveEffortTotals::Snapshot& d,
                      double wall_s)
{
  if (d.count <= 0) {
    return;
  }
  const auto n = static_cast<double>(d.count);
  SPDLOG_INFO(
      "SDDP Effort [i{}] {} ({}): {} solve(s), {:.0f} simplex it/solve, "
      "{:.1f} ms/solve, solver={:.1f}s ({:.1f}x of {:.1f}s wall), "
      "{:.0f} ticks/solve",
      gtopt::uid_of(iteration_index),
      pass,
      enum_name(algorithm),
      d.count,
      static_cast<double>(d.iterations) / n,
      1000.0 * d.seconds / n,
      d.seconds,
      wall_s > 0.0 ? d.seconds / wall_s : 0.0,
      wall_s,
      d.ticks / n);
}

/// Slack added to each ``alpha`` bucket boundary in
/// ``kZScoreTable`` so that user-supplied round confidence levels —
/// which round-trip through ``1.0 - p`` to e.g.
/// ``alpha = 0.0100000000000000009`` instead of ``0.01`` exactly —
/// land in the bucket the user actually meant.  Without this slack
/// the JSON setting ``convergence_confidence: 0.99`` silently
/// selected ``z = 1.960`` instead of ``2.576``.  ``1e-6`` is several
/// orders of magnitude wider than typical IEEE-754 round-off (~1e-17)
/// and well below any meaningful confidence-level resolution.
inline constexpr double kAlphaBucketSlack = 1e-6;

/// One row of the two-sided z-score lookup table used by the
/// statistical CI convergence test.  ``alpha_max`` is the upper bound
/// (inclusive, plus ``kAlphaBucketSlack``) on
/// ``alpha = 1 - convergence_confidence`` for which ``z`` applies.
struct ZScoreBucket
{
  double alpha_max;  ///< Maximum alpha that selects this bucket.
  double z;  ///< Two-sided ``z_{α/2}`` for the bucket.
};

/// Two-sided z-scores for common confidence levels.  Buckets are
/// scanned in order, so the first row whose ``alpha_max`` envelopes
/// the supplied alpha wins.  The trailing ``infinity`` row is the
/// 80 % fallback that catches every alpha not matched above.
inline constexpr std::array<ZScoreBucket, 4> kZScoreTable {
    ZScoreBucket {.alpha_max = 0.01 + kAlphaBucketSlack, .z = 2.576},  // 99 %
    ZScoreBucket {.alpha_max = 0.05 + kAlphaBucketSlack, .z = 1.960},  // 95 %
    ZScoreBucket {.alpha_max = 0.10 + kAlphaBucketSlack, .z = 1.645},  // 90 %
    ZScoreBucket {
        .alpha_max = std::numeric_limits<double>::infinity(),
        .z = 1.282,
    },  // 80 % fallback
};

/// Pick ``z_{α/2}`` for the supplied ``alpha`` from
/// ``kZScoreTable``.  Stepwise resolution (99 / 95 / 90 / 80) — fine
/// for SDDP convergence which only needs the bucketed values from the
/// stats literature, not a continuous inverse-normal.
[[nodiscard]] constexpr auto z_score_for_alpha(double alpha) noexcept -> double
{
  for (const auto& b : kZScoreTable) {
    if (alpha <= b.alpha_max) {
      return b.z;
    }
  }
  return kZScoreTable.back().z;  // unreachable: ∞ row matches everything.
}

/// The PLP-style statistical CI test of one iteration (see
/// `SDDPMethod::decide_iteration_stop`): `StatisticalCi`
/// (sddp_convergence_check.hpp) of the per-scene UBs of @p ir.
[[nodiscard]] auto statistical_ci(const SDDPIterationResult& ir,
                                  const auto& scenes,
                                  double confidence) -> StatisticalCi
{
  StatisticalCi ci;
  double total_p_feasible = 0.0;
  const auto feasible = [&](SceneIndex si)
  { return ir.scene_feasible.empty() || ir.scene_feasible[si] != 0U; };
  for (const auto si : iota_range<SceneIndex>(0, ir.scene_upper_bounds.size()))
  {
    if (feasible(si)) {
      total_p_feasible += scenes[si].probability_factor();
      ++ci.n_feasible;
    }
  }
  double var = 0.0;
  if (ci.n_feasible >= 2 && total_p_feasible > 0.0) {
    double mean = 0.0;
    for (const auto si :
         iota_range<SceneIndex>(0, ir.scene_upper_bounds.size()))
    {
      if (feasible(si)) {
        mean += scenes[si].probability_factor() / total_p_feasible
            * ir.scene_upper_bounds[si];
      }
    }
    for (const auto si :
         iota_range<SceneIndex>(0, ir.scene_upper_bounds.size()))
    {
      if (feasible(si)) {
        const double w = scenes[si].probability_factor() / total_p_feasible;
        const auto d = ir.scene_upper_bounds[si] - mean;
        var += w * d * d;
      }
    }
  }
  ci.sigma = std::sqrt(var);
  ci.z_score = z_score_for_alpha(1.0 - confidence);
  // Corrected UB (UB + E[Φ'(v_T)]) under boundary cuts.
  ci.gap_abs = ir.effective_upper_bound() - ir.lower_bound;
  if (ci.n_feasible >= 2) {
    ci.threshold =
        ci.z_score * ci.sigma / std::sqrt(static_cast<double>(ci.n_feasible));
  }
  return ci;
}

/// Why the training loop of one SDDP solve ended (logged once).
enum class StopReason : std::uint8_t
{
  max_iterations,  ///< ran the full `max_iterations` budget
  gap_tol,  ///< primary gap test (`convergence_tol`, stationarity off)
  stationary,  ///< a watched bound stalled over the own window, gap
               ///< between floor and ceiling (`stationary_bound`)
  statistical,  ///< statistical CI test
  stalled,  ///< stationary, but the same dropped apertures refuse the stop
  stop_requested,  ///< sentinel / API / programmatic stop
  callback,  ///< iteration callback asked to stop
};

}  // namespace

namespace sddp_iteration_detail
{

/// Suffix for the stop-reason lines when the last backward pass dropped
/// apertures: the cuts then say nothing about them, which is why the run
/// is not reported as converged (issue #551) — unless
/// `aperture_drop_tolerance` accepted the stop, which is said instead.
[[nodiscard]] auto aperture_drop_stop_note(const SDDPIterationResult* last)
    -> std::string
{
  if (last == nullptr) {
    return {};
  }
  if (last->converged) {
    const int infeasible =
        gtopt::add_sat(last->apertures_dropped, last->aperture_fcuts);
    if (infeasible <= 0) {
      return {};
    }
    if (last->stationary_with_fcuts) {
      return std::format(
          "; {} aperture fcut(s) and {} dropped of {} aperture solve(s) in "
          "the last backward pass (stationary_stop_with_fcuts)",
          last->aperture_fcuts,
          last->apertures_dropped,
          last->aperture_solves);
    }
    return std::format(
        "; accepted by aperture_drop_tolerance with {} infeasible aperture "
        "solve(s) ({} dropped, {} cut) of {} ({:.4f}%)",
        infeasible,
        last->apertures_dropped,
        last->aperture_fcuts,
        last->aperture_solves,
        last->aperture_solves > 0 ? 100.0 * infeasible / last->aperture_solves
                                  : 0.0);
  }
  if (last->apertures_dropped <= 0 && last->aperture_fcuts <= 0) {
    return {};
  }
  return std::format("; not converged: {} in the last backward pass",
                     aperture_blocked_text(last->apertures_dropped,
                                           last->aperture_fcuts,
                                           last->aperture_drop_cuts));
}

/// One line when a convergence stop went through with infeasible aperture
/// solves: accepted by `aperture_drop_tolerance` (count, split and
/// fraction vs the tolerance), or a stationary stop that ignores the
/// feasibility cuts (`stationary_stop_with_fcuts`; WARNING when their
/// share is above `kSddpStopFcutWarnShare`).
void log_aperture_accept(std::string_view who,
                         IterationIndex iteration_index,
                         const ConvergenceCheck& check,
                         const SDDPIterationResult& ir,
                         double tolerance)
{
  if (ir.stationary_with_fcuts) {
    const double share = ir.aperture_solves > 0
        ? static_cast<double>(ir.aperture_fcuts) / ir.aperture_solves
        : 0.0;
    const auto text = std::format(
        "{} [i{}]: stationary stop with {} aperture feasibility cut(s) of {} "
        "aperture solve(s) ({:.2f}%) and {} dropped in this backward pass; "
        "the cuts do not block it (stationary_stop_with_fcuts)",
        who,
        gtopt::uid_of(iteration_index),
        ir.aperture_fcuts,
        ir.aperture_solves,
        100.0 * share,
        ir.apertures_dropped);
    if (share > kSddpStopFcutWarnShare) {
      SPDLOG_WARN("{}", text);
    } else {
      SPDLOG_INFO("{}", text);
    }
    return;
  }
  if (!check.apertures_tolerated) {
    return;
  }
  SPDLOG_INFO(
      "{} [i{}]: convergence accepted with {} infeasible aperture solve(s) "
      "({} dropped, {} replaced by feasibility cuts) of {} = {:.4f}% <= "
      "aperture_drop_tolerance {:.4f}%",
      who,
      gtopt::uid_of(iteration_index),
      check.apertures_infeasible,
      ir.apertures_dropped,
      ir.aperture_fcuts,
      ir.aperture_solves,
      100.0 * check.apertures_infeasible_fraction,
      100.0 * tolerance);
}

}  // namespace sddp_iteration_detail

std::string SDDPMethod::take_numerical_accepts(SDDPIterationResult& ir)
{
  ir.forward_numerical_accepts = m_forward_numerical_accepts_.exchange(0);
  ir.aperture_numerical_accepts = m_aperture_numerical_accepts_.exchange(0);
  if (ir.forward_numerical_accepts <= 0 && ir.aperture_numerical_accepts <= 0) {
    return {};
  }
  return std::format(" numerical_accepted={} (forward) {} (apertures)",
                     ir.forward_numerical_accepts,
                     ir.aperture_numerical_accepts);
}

namespace
{

void log_stop_reason(StopReason reason,
                     const std::vector<SDDPIterationResult>& results)
{
  const auto n = results.size();
  const double gap = results.empty() ? 1.0 : results.back().effective_gap();
  const SDDPIterationResult* last = results.empty() ? nullptr : &results.back();
  const auto stalled =
      results.empty() ? StationaryBound::off : results.back().stalled_bound;
  const std::string why = [reason, stalled] -> std::string
  {
    switch (reason) {
      case StopReason::max_iterations:
        return "max_iterations reached (not converged)";
      case StopReason::gap_tol:
        return "converged by convergence_tol";
      case StopReason::stationary:
        return std::format("converged: {}", stalled_bound_label(stalled));
      case StopReason::statistical:
        return "converged by the statistical CI test";
      case StopReason::stalled:
        return "stalled on dropped apertures (stationary, NOT converged)";
      case StopReason::stop_requested:
        return "stop requested";
      case StopReason::callback:
        return "iteration callback requested stop";
    }
    return "unknown";
  }();
  SPDLOG_INFO(
      "SDDP: training stopped after {} iteration(s) — {}{} "
      "(final signed gap {:.4f})",
      n,
      why,
      sddp_iteration_detail::aperture_drop_stop_note(last),
      gap);
}

}  // namespace

namespace sddp_iteration_detail
{

/// `aperture_drop_weighting = renormalise` installed renormalised
/// (possibly invalid) expected cuts: the lower bound may be inflated, so
/// no convergence claim survives.  Clears every `converged` flag of
/// @p results; true when one was set.
[[nodiscard]] bool demote_renormalised_convergence(
    const ApertureSummary& summary,
    std::vector<SDDPIterationResult>& results,
    std::string_view who)
{
  if (summary.renormalised_cuts <= 0) {
    return false;
  }
  bool demoted = false;
  for (auto& r : results) {
    demoted = demoted || r.converged;
    r.converged = false;
    r.stationary_converged = false;
    r.statistical_converged = false;
  }
  SPDLOG_WARN(
      "{}: NOT converged: {} renormalised (possibly invalid) expected "
      "cut(s) installed (aperture_drop_weighting = renormalise); the "
      "lower bound may be inflated{}",
      who,
      summary.renormalised_cuts,
      demoted ? " (the convergence flag was cleared)" : "");
  return demoted;
}

}  // namespace sddp_iteration_detail

// ── Cut-validity oracle (`cut_audit_oracle`) ───────────────────────────────

void SDDPMethod::init_cut_oracle()
{
  m_cut_oracle_.reset();
  m_cut_oracle_first_audit_ = true;
  m_cut_oracle_failed_.store(false);
  if (m_options_.cut_audit_oracle == CutAuditOracleMode::off) {
    return;
  }
  // Same condition as the asynchronous dispatch in `solve`.
  if (m_options_.cut_sharing == CutSharingMode::none
      && m_options_.max_async_spread > 0
      && planning_lp().simulation().scene_count() > 1)
  {
    SPDLOG_WARN(
        "SDDP cut oracle: not available with max_async_spread > 0 (the "
        "asynchronous iteration loop has no common backward boundary); "
        "cut_audit_oracle is ignored");
    return;
  }
  CutOracleOptions oracle_opts;
  oracle_opts.matrices =
      m_options_.cut_audit_oracle == CutAuditOracleMode::full;
  oracle_opts.aperture_cache = &aperture_data_cache();
  m_cut_oracle_ = std::make_unique<SddpCutOracle>(
      planning_lp(), m_options_, std::move(oracle_opts));
  m_cut_oracle_->prepare();
  SPDLOG_INFO("SDDP cut oracle: enabled (cut_audit_oracle = {})",
              enum_name(m_options_.cut_audit_oracle));
}

void SDDPMethod::cut_oracle_capture(SceneIndex scene_index,
                                    PhaseIndex phase_index)
{
  // The simulation pass builds no cut: nothing to audit afterwards.
  if (!m_cut_oracle_ || m_cut_oracle_failed_.load() || m_in_simulation_.load())
  {
    return;
  }
  try {
    m_cut_oracle_->capture_cell(scene_index, phase_index);
  } catch (const std::exception& ex) {
    if (!m_cut_oracle_failed_.exchange(true)) {
      SPDLOG_ERROR(
          "SDDP cut oracle: switched off for this solve ({}); use "
          "cut_audit_oracle = sample on cases of this size",
          ex.what());
    }
  }
}

void SDDPMethod::run_cut_oracle(SDDPIterationResult& ir,
                                IterationIndex iteration_index)
{
  if (!m_cut_oracle_ || m_cut_oracle_failed_.load()) {
    return;
  }
  const bool full = m_options_.cut_audit_oracle == CutAuditOracleMode::full;
  const int iteration_uid =
      static_cast<int>(gtopt::uid_of(iteration_index).value());
  try {
    const std::optional<int> filter = m_cut_oracle_first_audit_
        ? std::optional<int> {}
        : std::optional<int> {iteration_uid};
    const auto report = full ? m_cut_oracle_->audit(filter)
                             : m_cut_oracle_->audit_one_step(
                                   filter, m_options_.cut_audit_oracle_samples);
    m_cut_oracle_first_audit_ = false;
    ir.cut_oracle_checked = static_cast<int>(report.records.size());
    ir.cut_oracle_violations = static_cast<int>(report.violation_count());
    ir.cut_oracle_max_violation = report.max_violation();
    ir.cut_oracle_duplicates = static_cast<int>(report.duplicates.size());
    if (full) {
      ir.cut_oracle_optimum = m_cut_oracle_->true_optimum();
    }
    SPDLOG_INFO(
        "SDDP cut oracle [i{}]: {} row(s) checked, {} violation(s), max "
        "violation {:.6g} USD, {} LP(s) solved, {} skipped{}{}",
        iteration_uid,
        ir.cut_oracle_checked,
        ir.cut_oracle_violations,
        ir.cut_oracle_max_violation,
        report.lps_solved,
        report.skipped.size(),
        report.sampled_states > 0
            ? std::format(", {} of {} sampled state(s) with an infeasible "
                          "future, {} row(s) no state could check",
                          report.infeasible_states,
                          report.sampled_states,
                          report.unchecked_rows)
            : std::string {},
        full ? std::format(", tree optimum {:.6g} USD", ir.cut_oracle_optimum)
             : std::string {});
    if (ir.cut_oracle_violations > 0) {
      SPDLOG_WARN(
          "SDDP cut oracle [i{}]: INVALID cuts (they overestimate "
          "the true cost-to-go):\n{}",
          iteration_uid,
          report.describe_violations());
    }
    for (const auto& dup : report.duplicates) {
      SPDLOG_WARN(
          "SDDP cut oracle [i{}]: duplicate cut: {}", iteration_uid, dup);
    }
    for ([[maybe_unused]] const auto& skipped : report.skipped) {
      SPDLOG_DEBUG(
          "SDDP cut oracle [i{}]: skipped: {}", iteration_uid, skipped);
    }
    if (full && std::isfinite(ir.cut_oracle_optimum)
        && ir.lower_bound > ir.cut_oracle_optimum
                + (1.0e-6 * (1.0 + std::abs(ir.cut_oracle_optimum))))
    {
      SPDLOG_WARN(
          "SDDP cut oracle [i{}]: lower bound {:.6g} USD is ABOVE the "
          "optimum {:.6g} USD of the deterministic equivalent",
          iteration_uid,
          ir.lower_bound,
          ir.cut_oracle_optimum);
    }
  } catch (const std::exception& ex) {
    m_cut_oracle_failed_.store(true);
    SPDLOG_ERROR(
        "SDDP cut oracle: switched off for this solve ({}); use "
        "cut_audit_oracle = sample on cases of this size",
        ex.what());
  }
}

auto SDDPMethod::solve(const SolverOptions& lp_opts)
    -> std::expected<std::vector<SDDPIterationResult>, Error>
{
  // Validate preconditions
  if (auto err = validate_inputs()) {
    return std::unexpected(std::move(*err));
  }

  // Bootstrap LP + initialize α vars, state links, hot-start cuts
  if (auto err = initialize_solver(); !err.has_value()) {
    return std::unexpected(std::move(err.error()));
  }
  // `lower_bound_mode = best` tracks the running maximum of THIS solve
  // only (a cascade level is another model).
  m_best_lower_bound_.reset();
  prepare_forward_aperture_draws();
  resolve_sampled_stop_defaults();

  init_cut_oracle();
  m_cut_sign_total_.clear();

  // ── No state variables: no training (`stateless_mode = auto`) ──
  // Without a state link the phases do not interact: the cuts can only
  // be constants, the training would add them until the stopping rule
  // fires and re-solve every phase several times.  Every (scene, phase)
  // is solved once in the simulation pass instead, and the bounds are
  // the sum of the phase costs (gap 0).
  m_no_state_links_ = no_state_links();
  m_stateless_problem_ = stateless_gap_stop_applies();
  m_stateless_pass_ = stateless_single_pass_applies();
  if (m_stateless_pass_) {
    SPDLOG_INFO(
        "SDDP: no state variables — the phases are independent; solved "
        "once in simulation mode (training skipped)");
  }

  // `setup_honours_stop`: a stop that arrived after the setup but before
  // the first iteration ends the run the same way — no iteration has
  // produced a cut, so the simulation pass (a full forward over every
  // cell) and the solution output would only evaluate the cut-free
  // policy.  Hot-start cuts loaded from a file are still on disk.
  if (setup_stop_requested()) {
    SPDLOG_WARN(
        "SDDP: stop requested before the first iteration: ending the run "
        "(no simulation pass, no solution output)");
    return std::unexpected(Error {
        .code = ErrorCode::Cancelled,
        .message = "SDDP: stop requested before the first iteration",
    });
  }
  m_sim_after_stop_.store(false);

  // Set up work pools for parallel scene processing:
  //  - sddp_pool: SDDPWorkPool with tuple key for main LP solve ordering
  //  - aux_pool:  AdaptiveWorkPool (int64_t key) for BendersCut aperture
  //               solves and LpDebugWriter (gzip compression).
  //               Only created when apertures or lp_debug are active to
  //               avoid idle threads.
  const auto pool_start = std::chrono::steady_clock::now();
  // Cell-task headroom = num_scenes: the synchronised backward pass
  // dispatches one cell task per feasible scene; each blocks on its
  // aperture futures while holding a worker slot.  Adding `num_scenes`
  // headroom keeps `cpu_factor × physical_concurrency` slots free for
  // aperture solves regardless of how many cell tasks are mid-wait.
  // See `sddp_pool.hpp::make_sddp_work_pool` for the rationale.
  const auto cell_task_headroom = planning_lp().simulation().scene_count();
  // Scene-aware CPU over-commit: honors an explicit --cpu-factor, else caps
  // to 1.0 for many-scene runs (which already saturate the cores via the
  // scene×aperture task fan-out).  Log the decision so the auto-cap is
  // visible alongside the "SDDP work pool started" line below.
  const auto pool_cpu_factor = effective_pool_cpu_factor();
  SPDLOG_INFO("SDDP work pool cpu_factor={:.3g} ({}: scenes={} cores={})",
              pool_cpu_factor,
              m_options_.pool_cpu_factor_user_set ? "user" : "auto",
              cell_task_headroom,
              physical_concurrency());
  auto sddp_pool = make_sddp_work_pool(
      pool_cpu_factor, m_options_.pool_memory_limit_mb, cell_task_headroom);
  const bool need_aux_pool =
      m_options_.apertures_requested() || !m_options_.log_directory.empty();
  const auto aux_pool = need_aux_pool
      ? make_solver_work_pool(
            /*cpu_factor=*/2.0,
            /*cpu_threshold_override=*/0.0,
            /*scheduler_interval=*/std::chrono::milliseconds(50),
            /*memory_limit_mb=*/m_options_.pool_memory_limit_mb,
            /*pool_label=*/"SDDP aux pool")
      : std::unique_ptr<AdaptiveWorkPool> {};
  m_pool_ = sddp_pool.get();
  m_solver_tier_.set_pool(m_pool_);
  m_aux_pool_ = aux_pool.get();  // nullptr when not needed
  m_benders_cut_.set_pool(m_aux_pool_);
  m_lp_debug_writer_ =
      LpDebugWriter(m_options_.log_directory, m_options_.lp_debug_compression);
  // PLP-style fcut debug log (`gtopt_fcut.log`, plpfact.log analogue).
  // Armed here — before any pool task runs — so `enabled()` is a const
  // read for the scene-parallel forward passes.  Opens lazily in append
  // mode on the first record.
  m_fcut_log_.configure(m_options_.fcut_log, m_options_.log_directory);
  // Aperture-failure / infeasibility-loop dumps: counters reset per
  // solve (one cascade level), armed before any pool task runs.
  configure_failure_dumps();
  const auto pool_create_s = std::chrono::duration<double>(
                                 std::chrono::steady_clock::now() - pool_start)
                                 .count();
  SPDLOG_INFO("SDDP: work pools created ({:.2f}s)", pool_create_s);

  reset_live_state();

  // Compute per-pass solver options: forward/backward options override
  // the base lp_opts when configured in SDDPOptions.
  // Forward pass crossover (see sddp_forward_crossover.hpp): a vertex
  // solution only where something consumes it — the plain Benders
  // backward pass builds its cut from the forward duals when no aperture
  // set resolves, and basis_cross_mode warm / forward_to_backward /
  // full_cross capture the forward basis, and the final simulation pass
  // (vertex) must re-walk the training trajectory.  Otherwise barrier
  // without crossover.  An explicit non-`auto` forward_solver_options.crossover
  // always wins; simplex algorithms are left untouched.  Per cascade
  // level automatically: each level builds its own SDDPMethod.
  const bool aperture_cuts = aperture_cuts_effective();
  // Plain Benders (no aperture set resolves): forward crossover stays
  // on.  With `backward_resolve_target` (default) the cut's z / pi come
  // from the backward re-solve and the forward values are only the
  // fallback of a non-optimal re-solve (guarded by `forward_interior`),
  // but the forward trial states and the upper bound still are the
  // forward solution: an interior forward stalled a CPLEX cascade at
  // 1e-8 gap (UB 0.5 % above the optimum after 200 iterations,
  // test_cascade_reserve_extended), so the vertex is kept
  //. An explicit `forward_solver_options.crossover`
  // still wins.
  const bool duals_feed_cuts = !aperture_cuts;
  // `backward_seed_source = forward` reads the forward basis whatever
  // `basis_cross_mode` says: the forward crosses over as if it captured it.
  // `auto` does not: it seeds only from a forward that is a vertex anyway.
  const auto capture_mode = forward_capture_mode(
      m_options_.basis_cross_mode, m_options_.backward_seed_source);
  const auto fwd_opts = resolve_forward_solver_options(
      m_options_.forward_solver_options.value_or(lp_opts),
      m_options_.forward_solver_options.has_value(),
      duals_feed_cuts,
      capture_mode,
      /*simulation_pass=*/!m_options_.skip_simulation_pass
          && m_options_.forward_crossover_with_simulation);
  SPDLOG_INFO(
      "SDDP: forward crossover = {} ({}; aperture cuts {}, "
      "backward_resolve_target {}, basis_cross_mode {}, simulation pass {}, "
      "forward_crossover_with_simulation {})",
      enum_name(fwd_opts.crossover),
      forward_crossover_reason(
          fwd_opts,
          m_options_.forward_solver_options.has_value(),
          duals_feed_cuts,
          capture_mode,
          !m_options_.skip_simulation_pass
              && m_options_.forward_crossover_with_simulation),
      aperture_cuts ? "on" : "off",
      m_options_.backward_resolve_target,
      enum_name(m_options_.basis_cross_mode),
      m_options_.skip_simulation_pass ? "off" : "on",
      m_options_.forward_crossover_with_simulation);
  if (!m_options_.skip_simulation_pass
      && m_options_.forward_crossover_with_simulation
      && is_interior_solve(fwd_opts))
  {
    SPDLOG_WARN(
        "SDDP: forward_solver_options.crossover = none with a simulation "
        "pass — training walks the barrier centre, the simulation a "
        "crossover vertex; on degenerate phases its upper bound can exceed "
        "the converged training bound");
  }
  if (duals_feed_cuts && is_interior_solve(fwd_opts)) {
    SPDLOG_WARN(
        "SDDP: forward_solver_options.crossover = none while the cuts come "
        "from the forward duals (no apertures) — interior duals; cut "
        "intercepts are lowered by {} relative",
        interior_cut_rel_gap);
  }
  const auto bwd_opts = m_options_.backward_solver_options.value_or(lp_opts);
  // `feasibility_cut_reforward` re-runs forward phases from inside the
  // backward pass with the forward options.
  m_reforward_opts_ = fwd_opts;
  // Resolved per-pass solver options, one line per pass: per-pass
  // fields used to be dropped silently — make the effective values
  // visible.
  for (const auto& [pass, so] :
       {std::pair {"forward", &fwd_opts}, std::pair {"backward", &bwd_opts}})
  {
    SPDLOG_INFO(
        "SDDP: {} solver options: algorithm={} crossover={} presolve={} "
        "threads={} advanced_basis={} scaling={}",
        pass,
        enum_name(so->algorithm),
        enum_name(so->crossover),
        so->presolve,
        so->threads,
        so->advanced_basis,
        so->scaling.has_value() ? enum_name(*so->scaling) : "unset");
  }
  // internal #1108: a forward seed basis is only read by a simplex start.
  // Under `forward_param_profile = main` the seeded forward keeps the pass
  // method; the SDDP pass default is barrier, which never reads a basis,
  // so the forward seeds were silently dead weight (the backward /
  // aperture seeds still work).  Say so once per solve.
  if (forward_seeds_ignored(m_options_.basis_cross_mode,
                            fwd_opts,
                            m_options_.forward_param_profile,
                            m_options_.algorithm_switch_iteration))
  {
    // full_cross + barrier forward is the default (HiGHS) configuration and
    // its backward half still works: INFO there, WARN for the modes whose
    // only effect is the forward seed.
    const auto level = forward_seeds_ignored_warns(m_options_.basis_cross_mode)
        ? spdlog::level::warn
        : spdlog::level::info;
    GTOPT_LOG(
        level,
        "SDDP: basis_cross_mode = {} seeds the forward pass, but the seeded "
        "forward solves with algorithm = {} (forward_param_profile = {}), "
        "which never reads a basis: the forward seeds are ignored (the "
        "backward / aperture seeds still apply).  Set "
        "sddp_options.forward_param_profile = warm (dual simplex off the "
        "seed) or sddp_options.forward_solver_options.algorithm = dual / "
        "primal to warm-start the forward pass",
        enum_name(m_options_.basis_cross_mode),
        enum_name(fwd_opts.algorithm),
        enum_name(m_options_.forward_param_profile));
  }
  // Mixed LP algorithm schedule (`algorithm_switch_iteration`, see
  // sddp_algorithm_switch.hpp): the per-iteration options are derived
  // from fwd_opts / bwd_opts in the training loop below.  The basis
  // reuse mode may be raised for the switch; the configured one is
  // restored for the simulation pass and on every exit of this solve
  // (a cascade phase-2 re-entry starts from it again).
  const auto configured_basis_cross_mode = m_options_.basis_cross_mode;
  const ScopeExit restore_basis_cross_mode {
      [this, configured_basis_cross_mode]
      { m_options_.basis_cross_mode = configured_basis_cross_mode; }};
  if (m_options_.algorithm_switch_iteration > 0) {
    SPDLOG_INFO(
        "SDDP: algorithm schedule: forward {} / backward {} for the first {} "
        "iteration(s), then {} with warm basis (basis_cross_mode {} from "
        "iteration {})",
        enum_name(fwd_opts.algorithm),
        enum_name(bwd_opts.algorithm),
        m_options_.algorithm_switch_iteration,
        enum_name(m_options_.algorithm_after_switch),
        enum_name(switched_basis_cross_mode(configured_basis_cross_mode,
                                            AlgorithmSwitchStage::seed)),
        m_options_.algorithm_switch_iteration - 1);
  }

  // Monitoring setup
  const auto solve_start = std::chrono::steady_clock::now();
  const std::string& status_file = m_options_.api_status_file;
  SolverMonitor monitor(m_options_.api_update_interval);
  if (m_options_.enable_api && !status_file.empty()) {
    monitor.start(*sddp_pool, solve_start, "SDDPMonitor");
  }
  // SIGUSR2 (signal manager): one progress line on request.
  const auto status_reporter = ProcessControl::instance().add_status_reporter(
      [this] { return signal_status_line(); });

  std::vector<SDDPIterationResult> results;
  results.reserve(static_cast<std::size_t>(m_options_.max_iterations) + 1);

  // Whether this solve starts with a value-function approximation (hot
  // start, inherited cascade cuts, boundary cuts).  A cut-less start's
  // first iteration is not a policy iterate, so the stationarity window
  // only starts counting after it (see `evaluate_convergence_check`).
  const std::size_t first_cut_iteration =
      (num_stored_cuts() > 0 || m_boundary_cuts_loaded_) ? 0 : 1;
  StopReason stop_reason = StopReason::max_iterations;

  // Dropped-aperture bookkeeping is per solve (cascade levels re-solve):
  // the soft→hard counters of `aperture_fcut_after_drops` restart too.
  m_aperture_drops_.reset();
  m_training_stalled_.store(false);
  m_aperture_drops_.set_hard_after_drops(
      m_options_.aperture_infeasibility
              == ApertureInfeasibilityMode::feasibility_cut
          ? std::optional<int> {m_options_.aperture_fcut_after_drops}
          : std::nullopt);

  // ── Async scene execution ──
  // When scenes are independent (no cut sharing) and max_async_spread > 0,
  // dispatch each scene's forward/backward loop asynchronously.  The
  // SDDPTaskKey priority queue self-regulates: slower scenes (lower
  // iteration) get higher priority.
  {
    const auto num_scenes_check = planning_lp().simulation().scene_count();
    if (!m_stateless_pass_ && training_iteration_end() > m_iteration_offset_
        && m_options_.cut_sharing == CutSharingMode::none
        && m_options_.max_async_spread > 0 && num_scenes_check > 1)
    {
      return solve_async(*sddp_pool, fwd_opts, bwd_opts);
    }
  }

  // ── Training iterations (forward + backward passes) ──
  // When max_iterations == 0, this loop is skipped entirely and only the
  // simulation pass below is executed.
  //
  // `training_iteration_end()` counts `max_iterations` from
  // `iteration_cap_base` when set: a resumed cascade level runs only the
  // iterations its checkpoint has not done yet (none when it already
  // reached the cap).
  if (m_options_.max_iterations > 0 && !m_stateless_pass_) {
    if (const auto done_before = iteration_relative(
            m_iteration_offset_,
            m_options_.iteration_cap_base.value_or(m_iteration_offset_));
        done_before > 0)
    {
      SPDLOG_INFO(
          "SDDP: resuming after {} of {} iteration(s) done before the hot "
          "start; {} left",
          done_before,
          m_options_.max_iterations,
          std::max(0,
                   m_options_.max_iterations - static_cast<int>(done_before)));
    }
    bool algorithm_switched = false;
    for (const auto iteration_index :
         iota_range(m_iteration_offset_, training_iteration_end()))
    {
      const auto iteration_start_time = std::chrono::steady_clock::now();

      if (should_stop()) {
        stop_reason = StopReason::stop_requested;
        SPDLOG_INFO(
            "SDDP Iter [i{}]: stop requested, halting after {}"
            " iterations",
            gtopt::uid_of(iteration_index),
            iteration_relative(iteration_index, m_iteration_offset_));
        break;
      }

      // 1-based "N of M" reads naturally; the raw indices were
      // confusing (e.g. "=== 0/0 ===" for max_iterations=1).
      if (results.empty()) {
        log_memory_breakdown("post-build");
      }
      SPDLOG_INFO("SDDP Iter [i{}]: === starting ({} of {}) ===",
                  gtopt::uid_of(iteration_index),
                  iteration_relative(iteration_index,
                                     m_options_.iteration_cap_base.value_or(
                                         m_iteration_offset_))
                      + 1,
                  m_options_.max_iterations);

      // ── Mixed LP algorithm schedule ──
      // Counted from the first iteration of this run / cascade level
      // (`iteration_cap_base` keeps a resumed level's count).  Set here,
      // between iterations, while no pool task reads the options.
      const auto switch_stage = algorithm_switch_stage(
          m_options_.algorithm_switch_iteration,
          static_cast<long long>(iteration_relative(
              iteration_index,
              m_options_.iteration_cap_base.value_or(m_iteration_offset_))));
      m_options_.basis_cross_mode =
          switched_basis_cross_mode(configured_basis_cross_mode, switch_stage);
      const auto iter_fwd_opts = switched_pass_options(
          fwd_opts, switch_stage, m_options_.algorithm_after_switch);
      const auto iter_bwd_opts = switched_pass_options(
          bwd_opts, switch_stage, m_options_.algorithm_after_switch);
      m_reforward_opts_ = iter_fwd_opts;
      if (switch_stage == AlgorithmSwitchStage::after && !algorithm_switched) {
        algorithm_switched = true;
        SPDLOG_INFO(
            "SDDP: iteration {} → switching forward/backward algorithm "
            "{}/{} → {} (warm basis, basis_cross_mode {})",
            gtopt::uid_of(iteration_index),
            enum_name(fwd_opts.algorithm),
            enum_name(bwd_opts.algorithm),
            enum_name(m_options_.algorithm_after_switch),
            enum_name(m_options_.basis_cross_mode));
      }

      SDDPIterationResult ir {
          .iteration_index = iteration_index,
          .forward_algorithm = iter_fwd_opts.algorithm,
          .backward_algorithm = iter_bwd_opts.algorithm,
      };
      m_benders_cut_.reset_infeasible_cut_count();

      // ── Forward pass ──
      SPDLOG_DEBUG("SDDP Forward [i{}]: starting forward pass",
                   gtopt::uid_of(iteration_index));
      const auto effort_fwd_before = SolveEffortTotals::instance().snapshot();
      auto fwd = run_forward_pass_all_scenes(
          *sddp_pool, iter_fwd_opts, iteration_index);
      const auto effort_fwd_after = SolveEffortTotals::instance().snapshot();
      // `GTOPT_LOG_LP_MEMORY`: per-item resident breakdown (cells built,
      // before the first forward pass; then after every forward pass).
      log_memory_breakdown("post-forward");
      if (!fwd.has_value()) {
        monitor.stop();
        maybe_write_api_status(
            status_file, results, solve_start, monitor, "error");
        return std::unexpected(std::move(fwd.error()));
      }
      if (fwd->cancelled) {
        // Stop/sentinel hit mid-forward: the partial trajectory is
        // discarded (no backward pass, no bounds, no cut rollback) and
        // control falls through to the simulation pass + output tail,
        // exactly as a stop caught at the top of the loop.
        stop_reason = StopReason::stop_requested;
        SPDLOG_INFO(
            "SDDP Iter [i{}]: stop requested during forward pass, halting "
            "after {} completed iteration(s)",
            gtopt::uid_of(iteration_index),
            iteration_relative(iteration_index, m_iteration_offset_));
        break;
      }
      ir.scene_upper_bounds = std::move(fwd->scene_upper_bounds);
      // Copy (not move) — many downstream reads of ``fwd->scene_feasible``
      // remain in this function (cut storage, save_cuts_for_iteration,
      // backward dispatch).  A 1-byte-per-scene vector is cheap to copy.
      ir.scene_feasible = fwd->scene_feasible;
      ir.forward_pass_s = fwd->elapsed_s;
      // No additional info-level "forward pass has feasibility issues"
      // log: when `forward_infeas_rollback` is on, the
      // `SDDP Forward [iN]: rolled back M cut row(s) across K
      // infeasible scene(s) [s1=8 s3=8 …]` line emitted by
      // `run_forward_pass_all_scenes` already conveys exactly the same
      // signal plus the per-scene breakdown — re-stating "has issues"
      // 2 ms later was pure noise.
      ir.feasibility_issue = fwd->has_feasibility_issue;
      SPDLOG_DEBUG("SDDP Forward [i{}]: done in {:.3f}s",
                   gtopt::uid_of(iteration_index),
                   fwd->elapsed_s);

      // ── Scene weights and bounds ──
      const auto& scenes = planning_lp().simulation().scenes();
      const auto prob_mode =
          planning_lp().planning().simulation.probability_rescale.value_or(
              ProbabilityRescaleMode::runtime);
      const auto weights =
          compute_scene_weights(scenes, fwd->scene_feasible, prob_mode);
      compute_iteration_bounds(ir, fwd->scene_feasible, weights);
      apply_lower_bound_mode(ir, fwd->scene_feasible);

      // ── Backward pass ──
      SPDLOG_DEBUG("SDDP Backward [i{}]: starting backward pass",
                   gtopt::uid_of(iteration_index));
      // Save per-scene cut counts for cut sharing offset tracking.
      // Stored on each `SceneCutStore` (per-scene snapshot) post-step-4
      // of
      // `docs/analysis/investigations/sddp/sddp_cut_store_split_plan_2026-04-30.md`;
      // the legacy parallel `m_scene_cuts_before_` vector is gone.
      const auto num_scenes_bwd = planning_lp().simulation().scene_count();
      for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes_bwd)) {
        auto& sc = m_cut_store_.at(scene_index);
        sc.set_cuts_before(sc.size());
      }
      // Snapshot aggregate solver stats so the post-pass diff reveals
      // the six per-step backward-cut timers (rebuild/build/add_row/
      // store/resolve/kappa).  The cost of the aggregation is a loop
      // over (scene × phase) LPs — trivial compared to the backward
      // pass itself.
      const auto bwd_stats_before = aggregate_backward_stats(planning_lp());

      const auto bwd = run_backward_pass_all_scenes(
          fwd->scene_feasible, *sddp_pool, iter_bwd_opts, iteration_index);
      ir.cuts_added = bwd.total_cuts;
      ir.backward_cancelled = bwd.cancelled;
      ir.infeasible_cuts_added = m_benders_cut_.infeasible_cut_count();
      ir.backward_pass_s = bwd.elapsed_s;
      run_cut_oracle(ir, iteration_index);
      run_cut_sign_check(ir, iteration_index);
      ir.apertures_dropped =
          m_aperture_drops_.drops_in_iteration(iteration_index);
      ir.foreign_cuts_dropped =
          m_foreign_cuts_dropped_.exchange(0, std::memory_order_relaxed);
      ir.pinned_alpha_cuts_skipped =
          m_pinned_alpha_cuts_skipped_.exchange(0, std::memory_order_relaxed);
      if (ir.pinned_alpha_cuts_skipped > 0) {
        SPDLOG_INFO(
            "SDDP Backward [i{}]: {} optimality cut(s) not built: the "
            "target phase's future cost was still pinned at 0 (no cut had "
            "released it) and is not proven >= 0, so the cut could "
            "over-estimate it",
            gtopt::uid_of(iteration_index),
            ir.pinned_alpha_cuts_skipped);
      }
      if (ir.foreign_cuts_dropped > 0) {
        SPDLOG_INFO(
            "SDDP Backward [i{}]: {} cut(s) not installed: the forward "
            "solution is at a drawn realization (forward_sampling_mode = {}) "
            "and no backward re-solve at the cut's own data succeeded "
            "(backward_resolve_target = {})",
            gtopt::uid_of(iteration_index),
            ir.foreign_cuts_dropped,
            enum_name(m_options_.forward_sampling),
            m_options_.backward_resolve_target);
      }
      {
        // Rescued / dropped apertures of this iteration, by kind (all
        // chunk futures of the backward pass have joined here).
        auto& st = *m_aperture_failure_stats_;
        if (st.rescued.load() > 0 || st.timeout_rescued.load() > 0
            || st.dropped() > 0)
        {
          SPDLOG_INFO(
              "SDDP Backward [i{}]: apertures rescued {}, time-outs resolved "
              "by the elastic retry {}, dropped {} ({} timed out ({} after "
              "the elastic retry), {} abandoned, {} non-optimal, {} "
              "infeasible)",
              gtopt::uid_of(iteration_index),
              st.rescued.load(),
              st.timeout_rescued.load(),
              st.dropped(),
              st.timed_out.load(),
              st.timed_out_after_elastic.load(),
              st.abandoned.load(),
              st.non_optimal.load(),
              st.infeasible.load());
        }
        // `aperture_timeout_barrier_factor`: one line per backward pass.
        if (m_options_.aperture_timeout_barrier_factor > 0.0) {
          const auto lim = st.adaptive_limit_summary();
          SPDLOG_INFO(
              "SDDP Backward [i{}]: adaptive aperture time-out (k = {:.3g}, "
              "cap {:.1f}s): effective warm limit min {:.2f}s / median "
              "{:.2f}s / max {:.2f}s over {} cell(s) ({} without a barrier "
              "reference yet), {} warm solve(s) stopped by it, {} rescued "
              "with a cut, {} barrier reference solve(s)",
              gtopt::uid_of(iteration_index),
              m_options_.aperture_timeout_barrier_factor,
              m_options_.aperture_timeout,
              lim.min_s,
              lim.median_s,
              lim.max_s,
              lim.cells,
              st.adaptive_no_ref.load(),
              st.adaptive_stops.load(),
              st.adaptive_rescued.load(),
              st.adaptive_ref_solves.load());
        }
        // `aperture_barrier_after_timeouts`: one line once a cell switched.
        if (st.direct_barrier_cells.load() > 0) {
          SPDLOG_INFO(
              "SDDP Backward [i{}]: {} cell(s) with {} or more warm aperture "
              "time-outs solve with barrier directly: {} solve(s)",
              gtopt::uid_of(iteration_index),
              st.direct_barrier_cells.load(),
              m_options_.aperture_barrier_after_timeouts,
              st.direct_barrier_solves.load());
        }
        st.reset();
      }
      ir.aperture_fcuts = m_aperture_drops_.fcuts_in_iteration(iteration_index);
      {
        const auto counts = m_aperture_drops_.iteration_counts(iteration_index);
        ir.aperture_solves = counts.solves;
        ir.aperture_drop_cuts = counts.drop_cuts();
      }
      log_aperture_reforward_counts(ir, iteration_index, "Backward");
      if (const auto ws = take_sddp_warm_start_stats(); ws.chains > 0
          || ws.forward_seeded > 0 || ws.forward_seed_unused > 0
          || ws.forward_seed_rejected > 0)
      {
        // How the warm starts actually went this iteration:
        // which aperture chains started from a seed basis and with which
        // method, and how many forward solves got a seed installed that
        // their method reads (a barrier forward never does, #1108).
        SPDLOG_INFO(
            "SDDP Backward [i{}]: aperture chains {} (seeded {}, seed rejected "
            "{}, no seed {}; first solve barrier {}, simplex {}, solver "
            "default {}; first solve time seeded {:.2f}s / cold {:.2f}s), "
            "aperture solves warm {} / cold {}; forward solves "
            "{} (seeded {}, seed unused by barrier {}, seed rejected {})",
            gtopt::uid_of(iteration_index),
            ws.chains,
            ws.chain_seeded,
            ws.chain_seed_rejected,
            ws.chain_no_seed,
            ws.chain_first_barrier,
            ws.chain_first_simplex,
            ws.chain_first_other,
            ws.chain_first_seeded_s,
            ws.chain_first_cold_s,
            ws.warm_solves,
            ws.cold_solves,
            ws.forward_solves,
            ws.forward_seeded,
            ws.forward_seed_unused,
            ws.forward_seed_rejected);
      }
      if (const auto n_trip = m_forward_warm_guard_trips_.exchange(0);
          n_trip > 0)
      {
        SPDLOG_INFO(
            "SDDP Forward [i{}]: warm forward guard: {} cell(s) were slower "
            "warm than {} x their cold solve twice in a row; their next "
            "forward solve is cold (forward_warm_fallback_ratio)",
            gtopt::uid_of(iteration_index),
            n_trip,
            m_options_.forward_warm_fallback_ratio);
      }
      if (const auto n_trip = m_backward_warm_guard_trips_.exchange(0);
          n_trip > 0)
      {
        SPDLOG_INFO(
            "SDDP Backward [i{}]: backward warm guard: {} cell(s) had a "
            "seeded first backward solve slower than {} x their cold one "
            "twice in a row; their next backward chain starts cold "
            "(backward_warm_fallback_ratio)",
            gtopt::uid_of(iteration_index),
            n_trip,
            m_options_.backward_warm_fallback_ratio);
      }
      if (ir.apertures_dropped > 0) {
        SPDLOG_INFO(
            "SDDP Backward [i{}]: {} ({}; {} persistent (scene, phase, "
            "aperture) triple(s) so far)",
            gtopt::uid_of(iteration_index),
            aperture_drop_kinds_text(
                m_aperture_drops_.iteration_counts(iteration_index)),
            aperture_drop_cuts_text(ir.aperture_drop_cuts),
            m_aperture_drops_.persistent_count());
      }
      if (const auto saved = m_aperture_dedup_.take_saved_solves(); saved > 0) {
        SPDLOG_INFO(
            "SDDP Backward [i{}]: aperture_dedup merged {} repeated "
            "aperture solve(s) into their distinct LP (summed weight)",
            gtopt::uid_of(iteration_index),
            saved);
      }
      if (bwd.has_feasibility_issue) {
        ir.feasibility_issue = true;
        // "LP-level infeasibility" — aperture solves failed at
        // some (scene, phase) cells and the fallback bcut was
        // used.  NOT to be confused with feasibility cuts: the
        // backward pass never installs any (all cuts it produces
        // are optimality cuts).  Feasibility cuts are emitted
        // only by the forward pass's elastic branch.
        SPDLOG_INFO(
            "SDDP Backward [i{}]: backward pass had LP-level "
            "infeasibility (aperture fallbacks used)",
            gtopt::uid_of(iteration_index));
      }
      ir.iteration_s =
          std::chrono::duration<double>(std::chrono::steady_clock::now()
                                        - iteration_start_time)
              .count();
      SPDLOG_DEBUG("SDDP Backward [i{}]: done in {:.3f}s, {} cuts added",
                   gtopt::uid_of(iteration_index),
                   bwd.elapsed_s,
                   bwd.total_cuts);

      // Diff the post-pass aggregate against the snapshot so each log
      // line shows just this iteration's breakdown.  Useful for
      // tracking how stages scale with the number of cuts installed so
      // far — the suspected cause of the "later iterations are 10x
      // slower than early ones" pattern.
      {
        auto bwd_delta = aggregate_backward_stats(planning_lp());
        bwd_delta -= bwd_stats_before;
        log_backward_timing_breakdown(
            iteration_index, bwd_delta, m_kappa_enabled_);
      }
      log_solve_effort(iteration_index,
                       "fwd",
                       iter_fwd_opts.algorithm,
                       effort_fwd_after - effort_fwd_before,
                       fwd->elapsed_s);
      log_solve_effort(
          iteration_index,
          "bwd",
          iter_bwd_opts.algorithm,
          SolveEffortTotals::instance().snapshot() - effort_fwd_after,
          bwd.elapsed_s);

      // ── Cut sharing ──
      // Cut sharing across scenes happens inside the synchronized
      // backward pass at `sddp_method.cpp::share_cuts_for_phase`
      // (per-phase barrier, `sddp_method.cpp:1775`).  The previous
      // post-pass aggregation call `apply_cut_sharing_for_iteration`
      // had an inverted guard that made it a no-op in every mode
      // (none → inner early-return; !none → outer guard skipped it),
      // so it carried no behaviour and was removed.

      // ── Cut pruning ──
      if (m_options_.max_cuts_per_phase > 0
          && m_options_.cut_prune_interval > 0)
      {
        const auto iteration_offset_diff =
            iteration_relative(iteration_index, m_iteration_offset_);
        if (iteration_offset_diff > 0
            && iteration_offset_diff % m_options_.cut_prune_interval == 0)
        {
          prune_inactive_cuts();
        }
      }

      // ── Cap stored cuts ──
      cap_stored_cuts();

      // ── Dominated-cut filter ("fase A", exact) ──
      // One over-threshold cell swept per trigger, round-robin, only
      // when the filter is on.  Default off: byte-identical runs.
      if (m_options_.cut_filter_mode == CutFilterMode::dominance
          && m_options_.cut_filter_interval > 0)
      {
        const auto iteration_offset_diff =
            iteration_relative(iteration_index, m_iteration_offset_);
        if (iteration_offset_diff > 0
            && iteration_offset_diff % m_options_.cut_filter_interval == 0)
        {
          sweep_dominance_filter(iteration_index);
        }
      }

      // ── Aperture feasibility cuts ──
      // Staged by this iteration's backward pass, committed only now —
      // after every scene finished it — so the backward cut set stays
      // deterministic and the cuts are active from the next forward pass.
      if (const int n_af = commit_pending_aperture_fcuts(); n_af > 0) {
        SPDLOG_INFO(
            "SDDP Backward [i{}]: {} aperture feasibility cut row(s) "
            "installed for the next forward pass{}",
            gtopt::uid_of(iteration_index),
            n_af,
            m_options_.aperture_fcut_sharing ? " (shared across scenes)" : "");
      }

      // ── Convergence + live-query update ──
      // finalize_iteration_result() computes ir.gap AND ir.gap_change
      // (from the look-back window over `results`) before logging, so the
      // mid-iteration "SDDP iter N: ..." log shows the same gap_change
      // the final "Iter [iN]: done ..." log carries downstream.
      finalize_iteration_result(ir, iteration_index, results);

      // ── Convergence: the one stop rule shared with solve_async ──
      // (`decide_iteration_stop`, `convergence_stop` in
      // sddp_convergence_check.hpp).  An iteration whose backward pass a
      // stop request cut short is not judged: its aperture counts cover
      // only the cells that ran, so a cell that blocks the stop may not
      // have been reached (a daily run ended "converged" that way).
      const auto stop = ir.backward_cancelled
          ? ConvergenceStop::none
          : decide_iteration_stop(
                ir, iteration_index, results, first_cut_iteration, "SDDP Iter")
                .stop;
      if (ir.backward_cancelled) {
        stop_reason = StopReason::stop_requested;
        SPDLOG_INFO(
            "SDDP Iter [i{}]: backward pass cut short by a stop request; "
            "the iteration is not judged for convergence",
            gtopt::uid_of(iteration_index));
      }
      switch (stop) {
        case ConvergenceStop::gap:
        case ConvergenceStop::stateless:
          stop_reason = StopReason::gap_tol;
          break;
        case ConvergenceStop::stationary:
          stop_reason = StopReason::stationary;
          break;
        case ConvergenceStop::statistical:
          stop_reason = StopReason::statistical;
          break;
        case ConvergenceStop::stalled:
          stop_reason = StopReason::stalled;
          break;
        case ConvergenceStop::none:
          break;
      }

      // NUMERICAL_ACCEPT: solves declared infeasible whose elastic repair
      // is within the tolerance floor (forward phases / apertures).
      const auto numerical_clause = take_numerical_accepts(ir);
      results.push_back(ir);
      if (results.size() == 1) {
        // Iteration 1 done: bases, solution caches and cuts are all there.
        log_memory_breakdown("post-iteration-1");
      }

      // Bounds rendered with the SI helper (`format_si`, source-local in
      // `sddp_forward_pass.cpp`) and gap as a percentage so operators
      // can read the convergence story at a glance.  `cuts/infeas` are
      // dropped from the headline when both are zero — they're noise on
      // the all-feasible iters.
      //
      // ``feasible=K/N`` exposes the fraction of the original N-scene
      // problem the bounds actually cover.  UB and LB above are computed
      // only over feasible scenes (probability weights renormalised to
      // sum 1.0), so a low K/N means the printed gap is for a
      // sub-problem and converging it does NOT certify a solution to
      // the original N-scene SDDP — operators must see this directly,
      // not have it hidden by silent renormalisation.  The clause is
      // emitted only when K < N (the all-feasible case stays terse).
      const auto n_total = ir.scene_feasible.size();
      const auto n_feasible = static_cast<std::size_t>(
          std::ranges::count(ir.scene_feasible, uint8_t {1}));
      auto feasibility_clause = (n_total > 0 && n_feasible < n_total)
          ? std::format(" feasible={}/{}", n_feasible, n_total)
          : std::string {};
      // `forward_accept_elastic`: phases solved at a priced elastic
      // repair (their penalty is inside the UB).
      if (const auto n_acc = m_forward_accepts_.exchange(0); n_acc > 0) {
        feasibility_clause += std::format(" elastic_accepted={}", n_acc);
      }
      feasibility_clause += numerical_clause;
      // Surface kappa observed THIS ITER only (not the historical
      // max), so the per-iter log clause reflects the current LP's
      // condition rather than repeating an old LP-construction probe
      // forever.  Under CPLEX barrier without crossover the per-iter
      // resolve produces no basis ⇒ no fresh kappa ⇒ the clause is
      // suppressed (honest "no signal" vs misleading stale value).
      const auto gk = current_iter_max_kappa(iteration_index);
      const auto kappa_clause =
          (gk >= 0.0) ? std::format(" kappa={:.2e}", gk) : std::string {};
      // ── Three-line iteration summary ──
      // Line 1: header with elapsed & ETA so operators can tell
      //         "are we 30% done?" at a glance.
      // Line 2: objective + convergence telemetry.
      // Line 3: wall-time breakdown + cut count.
      // Each line carries `iter N` so a grep for the iteration index
      // returns the whole block.
      const auto iter_id = gtopt::uid_of(iteration_index);
      const auto elapsed_s = std::chrono::duration<double>(
                                 std::chrono::steady_clock::now() - solve_start)
                                 .count();
      const auto avg_iter_s = elapsed_s / static_cast<double>(iter_id + 1);
      const auto max_iters = m_options_.max_iterations;
      const auto remaining_iters = (max_iters > 0 && iter_id + 1 < max_iters)
          ? static_cast<int>(max_iters) - 1 - static_cast<int>(iter_id)
          : 0;
      const auto eta_s = (remaining_iters > 0 && !ir.converged)
          ? remaining_iters * avg_iter_s
          : 0.0;
      const auto eta_clause = (eta_s > 0.0)
          ? std::format("  ETA={}", gtopt::log::dur(eta_s))
          : std::string {};
      const auto conv_clause =
          ir.converged ? std::string {"  [CONVERGED]"} : std::string {};
      SPDLOG_INFO("─── iter {} ───  elapsed={}{}{}",
                  iter_id,
                  gtopt::log::dur(elapsed_s),
                  eta_clause,
                  conv_clause);
      // `lower_bound_mode = best` (#947): the master value of this
      // iteration when it is below the reported running maximum.
      // A master solved with α pinned and no valid bound yet: flagged.
      auto lb_raw_clause = (std::abs(ir.lower_bound - ir.lower_bound_raw)
                            > 1e-9 * std::max(1.0, std::abs(ir.lower_bound)))
          ? std::format("  lb_raw={}", gtopt::log::money(ir.lower_bound_raw))
          : std::string {};
      if (ir.lower_bound_pinned) {
        lb_raw_clause += "  (alpha pinned: not a bound)";
      }
      SPDLOG_INFO(
          "    iter {}  obj   ub={}  lb={}{}  gap={}  Δgap={}  ΔLB={}  "
          "Δbest_UB={}{}{}",
          iter_id,
          gtopt::log::money(ir.upper_bound),
          gtopt::log::money(ir.lower_bound),
          lb_raw_clause,
          gtopt::log::pct(ir.gap),
          gtopt::log::pct(ir.gap_change),
          gtopt::log::pct(ir.lb_change),
          gtopt::log::pct(ir.ub_best_change),
          kappa_clause,
          feasibility_clause);
      if (const auto& bd = ir.boundary; bd.active) {
        // Boundary-cut gap accounting: LB − UB → E[Φ'(v_T)] + cut
        // over-estimation.  ub* = ub + E[Φ'] (= ub under phi_expectation,
        // whose UB already carries the terminal φ), gap* is the gap the
        // convergence tests read, over = LB − ub*.
        SPDLOG_INFO(
            "    iter {}  bcut  E[Φ']={}  c̄={}  opex={}  E|opex|={}  "
            "ub*={}  gap*={}  over={} ({} of |ub*|, {} of E|opex|){}",
            iter_id,
            gtopt::log::money(bd.terminal_future_cost),
            gtopt::log::money(bd.alpha_offset),
            gtopt::log::money(bd.expected_opex),
            gtopt::log::money(bd.expected_abs_opex),
            gtopt::log::money(bd.corrected_upper_bound),
            gtopt::log::pct(bd.corrected_gap),
            gtopt::log::money(bd.overestimation),
            gtopt::log::pct(bd.overestimation_vs_ub()),
            gtopt::log::pct(bd.overestimation_vs_opex()),
            bd.terminal_in_ub ? "  [E[Φ'] in ub]" : "");
      }
      SPDLOG_INFO(
          "    iter {}  time  total={}  (fwd={} + bwd={})  cuts={}{}{}",
          iter_id,
          gtopt::log::dur(ir.iteration_s),
          gtopt::log::dur(ir.forward_pass_s),
          gtopt::log::dur(ir.backward_pass_s),
          ir.cuts_added,
          ir.infeasible_cuts_added > 0
              ? std::format(" (+{} feas)", ir.infeasible_cuts_added)
              : std::string {},
          ir.apertures_dropped > 0
              ? std::format("  apertures_dropped={}", ir.apertures_dropped)
              : std::string {});

      // ── Post-iteration housekeeping (timed) ──
      // Single INFO line at the end summarises the breakdown so the
      // inter-iteration gap visible in operator logs (e.g. the large
      // hydrothermal case ~10 s gap) can be attributed to its components —
      // api status write, cut persistence, idempotent backend release safety
      // net, and the user-supplied iteration callback — without rebuilding with
      // TRACE logs on.
      using PostClock = std::chrono::steady_clock;
      const auto post_iter_t0 = PostClock::now();
      const auto post_elapsed_s = [](PostClock::time_point start) noexcept
      {
        return std::chrono::duration<double>(PostClock::now() - start).count();
      };

      const auto t_api = PostClock::now();
      maybe_write_api_status(status_file, results, solve_start, monitor);
      const auto dt_api = post_elapsed_s(t_api);

      double dt_save = 0.0;
      if (m_options_.save_per_iteration) {
        const auto t_save = PostClock::now();
        save_cuts_for_iteration(iteration_index, fwd->scene_feasible);
        dt_save = post_elapsed_s(t_save);
      }
      // SIGUSR1: checkpoint at this safe point (end of the iteration).
      (void)maybe_signal_checkpoint(iteration_index, fwd->scene_feasible);

      // ── Low-memory: release solver backends ──
      // After the per-cell release scheme most cells are already
      // released by the backward worker; this bulk loop is the
      // idempotent safety net.  `release_backend` is a no-op when
      // `m_backend_released_` is already set (`linear_interface.cpp:144`),
      // so the cost is dominated by the loop overhead (~µs total).
      //
      // The cached col_sol/col_cost are deliberately KEPT (no
      // `drop_cached_primal_only()`): the next iteration's forward
      // `update_lp_for_phase` reads `get_col_sol()` to evaluate turbine
      // production factor / seepage / discharge limit at the previous
      // solve's reservoir volume, and a freshly reconstructed backend
      // has no solution to read.  The reconstructed backend does not
      // receive them: the getters keep serving the cache until the first
      // mutation clears it.  Cost: ~50 KB per cell, packed and freed by
      // `park_released_cell` under `solution_cache_storage = compressed |
      // disk`.
      const auto t_release = PostClock::now();
      {
        // `compress`: release every backend.  `off`: the backend stays,
        // but the plugin getter scratch the backward / aperture reads
        // refilled is freed (no span outlives the iteration).
        const bool release = m_options_.low_memory_mode != LowMemoryMode::off;
        const auto ns = planning_lp().simulation().scene_count();
        const auto np = planning_lp().simulation().phase_count();
        for (const auto si : iota_range<SceneIndex>(0, ns)) {
          for (const auto pi : iota_range<PhaseIndex>(0, np)) {
            auto& sys = planning_lp().system(si, pi);
            if (release) {
              sys.release_backend();
              // `share_cell_scales`: the passes gave the visited cells
              // private scale vectors; share them again across scenes.
              // Safe here: every pass of the iteration has joined.
              sys.linear_interface().park_released_cell();
            } else if (m_options_.free_solver_scratch) {
              sys.linear_interface().release_backend_scratch();
            }
          }
        }
      }
      const auto dt_release = post_elapsed_s(t_release);

      // ── Iteration callback ──
      const auto t_callback = PostClock::now();
      const bool callback_requested_stop =
          m_iteration_callback_ && m_iteration_callback_(ir);
      const auto dt_callback = post_elapsed_s(t_callback);

      const auto dt_post_iter = post_elapsed_s(post_iter_t0);
      SPDLOG_INFO(
          "SDDP Iter [i{}]: post-iter {:.2f}s — api={:.3f}s save={:.2f}s "
          "release={:.3f}s callback={:.3f}s",
          gtopt::uid_of(iteration_index),
          dt_post_iter,
          dt_api,
          dt_save,
          dt_release,
          dt_callback);

      if (callback_requested_stop) {
        stop_reason = StopReason::callback;
        SPDLOG_INFO("SDDP Iter [i{}]: callback requested stop",
                    gtopt::uid_of(iteration_index));
        break;
      }

      if (ir.converged || ir.stalled || ir.backward_cancelled) {
        break;
      }
    }
    // The simulation pass runs with the configured basis reuse mode.
    m_options_.basis_cross_mode = configured_basis_cross_mode;
    m_reforward_opts_ = fwd_opts;
    log_stop_reason(stop_reason, results);
    log_aperture_summary(m_aperture_drops_.summary(), "SDDP");
    log_cut_sign_summary();
    if (sddp_iteration_detail::demote_renormalised_convergence(
            m_aperture_drops_.summary(), results, "SDDP"))
    {
      update_live_metrics_([](LiveMetrics& m) { m.converged = false; });
    }
    if (const auto note = m_aperture_dedup_.summary(); !note.empty()) {
      SPDLOG_WARN("SDDP apertures: {}", note);
    }
    // For the end-of-run output checks (gtopt_check_output): next to the
    // status file, i.e. in the output directory of the run / level.
    // Written when a phase repeats a hydrology, removed otherwise.
    if (!m_options_.api_status_file.empty()) {
      std::ignore = write_aperture_repeats_json(
          std::filesystem::path {m_options_.api_status_file}.parent_path(),
          m_aperture_dedup_);
    }
  }

  // ── Simulation pass ──
  // Normally run a simulation (forward-only) pass after training
  // iterations complete (or when max_iterations == 0).  This evaluates
  // the policy with all accumulated cuts, producing the definitive
  // output.  No backward pass is run, so no new optimality cuts are
  // generated.  Feasibility cuts (from the elastic filter) may still
  // be produced.  By default (save_simulation_cuts=false) they are
  // discarded to ensure hot-start reproducibility.
  //
  // Cascade intermediate levels set `skip_simulation_pass = true` —
  // their state-variable targets are read from the last training
  // forward pass and their per-cell outputs would be overwritten by
  // the next level's sim pass anyway, so the simulation here is pure
  // overhead.  When skipped, control falls through to the tail
  // (cuts persistence, monitor.stop, m_iteration_offset_ advance);
  // skipping any of those would leak state into the next cascade
  // level's solver instance.
  //
  // `stop_simulation_mode`: after a stop, `skip` runs no simulation pass;
  // `no_backtrack` runs none when no iteration of this cut-free solve
  // completed (the policy is cut-free, as for a stop during the setup),
  // else runs it with `m_sim_after_stop_` set, so a scene that needs a
  // forward backtrack is cancelled at that attempt.
  const bool stopped = stop_reason == StopReason::stop_requested;
  const bool cut_free_stop =
      stopped && results.empty() && first_cut_iteration > 0;
  const bool skip_after_stop = stopped
      && (m_options_.stop_simulation_mode == StopSimulationMode::skip
          || (m_options_.stop_simulation_mode
                  == StopSimulationMode::no_backtrack
              && cut_free_stop));
  m_sim_after_stop_.store(
      stopped && m_options_.stop_simulation_mode != StopSimulationMode::full);
  if (m_options_.skip_simulation_pass) {
    SPDLOG_INFO("SDDP: simulation pass skipped (skip_simulation_pass=true)");
  } else if (skip_after_stop) {
    SPDLOG_WARN(
        "SDDP: simulation pass skipped (stop requested{}; "
        "stop_simulation_mode={}); cuts and status are still saved",
        cut_free_stop ? " before any iteration completed" : "",
        enum_name(m_options_.stop_simulation_mode));
  } else if (ProcessControl::instance().fast_stop_requested()) {
    // Second SIGTERM (fast stop): the simulation pass is an optional
    // output; the cuts and the status file below are still saved.
    SPDLOG_WARN("SDDP: simulation pass skipped (fast stop requested)");
  } else {
    // Snapshot per-scene cut counts so sim-pass-added feasibility cuts
    // can be discarded below (unless `save_simulation_cuts` is set).
    StrongIndexVector<SceneIndex, std::size_t> sim_before_scene_sizes;
    {
      const auto& sc = m_cut_store_.scene_cuts();
      sim_before_scene_sizes.reserve(sc.size());
      for (const auto& scene_vec : sc) {
        sim_before_scene_sizes.push_back(scene_vec.size());
      }
    }
    {
      const auto final_iteration_index = results.empty()
          ? m_iteration_offset_
          : next(results.back().iteration_index);
      const auto final_start = std::chrono::steady_clock::now();

      SPDLOG_INFO("{}: === simulation pass ===",
                  sddp_log("Sim", gtopt::uid_of(final_iteration_index)));

      // Suppress stop checks so the simulation pass always completes.
      // The stop was already honoured by exiting the iteration loop.
      m_in_simulation_ = true;

      SDDPIterationResult ir {
          .iteration_index = final_iteration_index,
      };
      m_benders_cut_.reset_infeasible_cut_count();

      // ── Simulation stage: cache-backed single-pass ────────────────────
      //
      // Pass 1 (solve + populate cache):
      //   - crossover=true so `release_backend()` caches clean vertex
      //     duals, reduced costs, and primal values via the Phase 2a
      //     getter cache on `LinearInterface`.
      //   - Under low_memory != off, each cell releases aggressively
      //     after solve; collections + backend dropped; snapshot kept
      //     through retry loop and dropped via `drop_sim_snapshots()`
      //     once Pass 1 converges.  Per-cell RAM footprint collapses
      //     to ~400 KB of cache.
      //   - On infeasibility the existing elastic branch installs an
      //     fcut on the previous phase; the retry loop re-runs Pass 1
      //     until no further fcuts are needed or `kMaxSimP1Retries` is
      //     hit.
      //
      // Pass 2 = `PlanningLP::write_out()`: the caller already invokes it
      // right after `SDDPMethod::solve()` returns, and its cell-parallel
      // pool dispatches one write task per (scene, phase).  Under
      // compress the fast-path reads straight from the cache populated
      // in Pass 1 — no re-solve, no backend reconstruct, no snapshot.
      // Under off the cells' live backends supply the values.  Either
      // way the write is clean and happens exactly once per cell.
      //
      // This supersedes the earlier two-pass design where Pass 2 ran a
      // full forward traverse with `run_forward_pass_all_scenes`
      // (needlessly re-solving 619/816 cells on the large hydrothermal case
      // just to refresh their duals).
      auto sim_opts = fwd_opts;
      sim_opts.crossover = CrossoverMode::primal;

      m_sim_ub_mismatch_.reset();

      // Bounded retry loop around Pass 1 so deeper infeasibility chains
      // don't loop forever; anything still infeasible after the last
      // attempt shows as status=-1 in solution.csv with no parquet shard.
      constexpr int kMaxSimP1Retries = 3;
      double p1_total_elapsed = 0.0;
      std::expected<ForwardPassOutcome, Error> fwd;
      int p1_attempts = 0;
      // One Pass 1: the retry loop; stops early on an error (in `fwd`).
      const auto run_pass1 = [&]
      {
        p1_attempts = 0;
        for (; p1_attempts <= kMaxSimP1Retries; ++p1_attempts) {
          SPDLOG_INFO("{}: Pass 1 attempt {}/{} — solve + populate cache",
                      sddp_log("Sim", gtopt::uid_of(final_iteration_index)),
                      p1_attempts + 1,
                      kMaxSimP1Retries + 1);
          fwd = m_stateless_pass_
              ? run_stateless_pass(sim_opts, final_iteration_index)
              : run_forward_pass_all_scenes(
                    *sddp_pool, sim_opts, final_iteration_index);
          if (!fwd.has_value()) {
            return;
          }
          p1_total_elapsed += fwd->elapsed_s;
          if (fwd->cancelled) {
            // Fast stop mid-pass (`should_stop` honours only a fast stop
            // in the simulation pass), or a graceful stop at a forward
            // backtrack (`backtrack_stop_requested`): no retry; the
            // cancelled scenes are flagged like infeasible ones so their
            // cells are marked output_skipped below.  The cuts and the
            // status file are still saved after the pass.
            if (ProcessControl::instance().fast_stop_requested()) {
              SPDLOG_WARN(
                  "{}: simulation pass cancelled (fast stop requested); "
                  "cancelled scenes are not written out",
                  sddp_log("Sim", gtopt::uid_of(final_iteration_index)));
            } else {
              SPDLOG_WARN(
                  "{}: simulation pass: scene(s) needing a forward "
                  "backtrack cancelled (stop requested, "
                  "stop_simulation_mode=no_backtrack); cancelled scenes are "
                  "not written out",
                  sddp_log("Sim", gtopt::uid_of(final_iteration_index)));
            }
            fwd->has_feasibility_issue = true;
            break;
          }
          if (!fwd->has_feasibility_issue) {
            break;
          }
          // If no feasibility cuts were installed this attempt, the LP
          // state is unchanged — retrying will produce the same result.
          // The remaining infeasible cells are terminally infeasible;
          // leave them to be reported as status=-1 in the parquet output.
          if (fwd->n_fcuts_installed == 0) {
            // No new fcuts means the LP state is unchanged across attempts;
            // retrying would just reproduce the same infeasibilities.  The
            // remaining infeasible cells are *terminal* — they will surface
            // as status=-1 rows in the parquet output.  Wording avoids the
            // misleading "attempt N/M … stopping retry loop" pairing of the
            // earlier message.
            const auto n_infeas =
                std::ranges::count(fwd->scene_feasible, uint8_t {0});
            SPDLOG_INFO(
                "{}: no new fcuts after attempt {} — "
                "{} infeasible scene(s) are terminal (status=-1 in output)",
                sddp_log("Sim", gtopt::uid_of(final_iteration_index)),
                p1_attempts + 1,
                n_infeas);
            break;
          }
        }
        SPDLOG_INFO("{}: Pass 1 done after {} attempt(s)",
                    sddp_log("Sim", gtopt::uid_of(final_iteration_index)),
                    p1_attempts + 1);
      };

      const auto& scenes = planning_lp().simulation().scenes();
      const auto pass1_failed = [&]
      {
        if (fwd.has_value()) {
          return false;
        }
        monitor.stop();
        maybe_write_api_status(
            status_file, results, solve_start, monitor, "error");
        return true;
      };
      run_pass1();
      if (pass1_failed()) {
        return std::unexpected(std::move(fwd.error()));
      }

      // Aggressive post-Pass-1 memory release under low_memory: the
      // Phase-2a cache on each LinearInterface holds everything
      // `PlanningLP::write_out` needs (col_sol / col_cost / row_dual),
      // and `rebuild_collections_if_needed` re-flattens from the live
      // `System` element arrays — so the compressed flat-LP snapshot
      // can be dropped per cell here.  Frees a meaningful chunk of RAM
      // before the parallel write pass starts.
      if (m_options_.low_memory_mode != LowMemoryMode::off) {
        planning_lp().drop_sim_snapshots();
      }

      ir.scene_upper_bounds = std::move(fwd->scene_upper_bounds);
      // Copy — same reason as the training-pass move above; downstream
      // sim-pass code (output_skipped marking, save_cuts) reads
      // ``fwd->scene_feasible`` after this point.
      ir.scene_feasible = fwd->scene_feasible;
      ir.forward_pass_s = p1_total_elapsed;
      if (fwd->has_feasibility_issue) {
        ir.feasibility_issue = true;
        SPDLOG_WARN(
            "{}: residual feasibility issue — affected cells "
            "left unsolved in output",
            sddp_log("Sim", gtopt::uid_of(final_iteration_index)));

        // Mark every (scene, phase) cell of an infeasible scene as
        // output_skipped so PlanningLP::write_out bypasses the
        // rehydrate + re-solve round-trip (which would just hit the
        // same infeasibility and produce meaningless output).  This
        // also covers the max_iterations=0 path: no training runs, the
        // sim pass alone drives which scenes are bad, and write_out
        // respects that single verdict.
        const auto num_scenes_sim = planning_lp().simulation().scene_count();
        const auto num_phases_sim = planning_lp().simulation().phase_count();
        std::size_t n_cells_skipped = 0;
        for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes_sim))
        {
          if (scene_index >= std::ssize(fwd->scene_feasible)
              || fwd->scene_feasible[scene_index] != 0U)
          {
            continue;  // scene stayed feasible — leave its cells alone
          }
          for (const auto phase_index :
               iota_range<PhaseIndex>(0, num_phases_sim))
          {
            planning_lp()
                .system(scene_index, phase_index)
                .set_output_skipped(/*v=*/true);
            ++n_cells_skipped;
          }
        }
        if (n_cells_skipped > 0) {
          SPDLOG_INFO(
              "{}: {} cell(s) marked output_skipped "
              "(infeasible scenes will not be written out)",
              sddp_log("Sim", gtopt::uid_of(final_iteration_index)),
              n_cells_skipped);
        }
      }

      const auto weights = compute_scene_weights(scenes, fwd->scene_feasible);
      compute_iteration_bounds(ir, fwd->scene_feasible, weights);
      apply_lower_bound_mode(ir, fwd->scene_feasible);
      // Stateless pass: each phase was solved to optimality on its own
      // and nothing couples the phases, so the sum of the phase costs is
      // the optimum — the lower bound equals the upper bound, per scene.
      if (m_stateless_pass_) {
        ir.scene_lower_bounds = ir.scene_upper_bounds;
        ir.lower_bound = ir.upper_bound;
        ir.lower_bound_raw = ir.upper_bound;
      }

      ir.iteration_s = std::chrono::duration<double>(
                           std::chrono::steady_clock::now() - final_start)
                           .count();

      finalize_iteration_result(ir, final_iteration_index, results);

      // The simulation pass does not determine convergence on its own.
      // It inherits the convergence status from the last training iteration.
      // With max_iterations=0, no training ran, so converged stays false.
      ir.converged = !results.empty() && results.back().converged;
      // The stateless pass is the whole solve: converged when every scene
      // solved (no cancelled or infeasible scene).
      if (m_stateless_pass_) {
        ir.converged = !fwd->has_feasibility_issue && !fwd->cancelled;
      }

      // Simulation vs last training upper bound (`simulation_ub_check`).
      // A departure beyond `convergence_tol` is a structural difference
      // between the trained and the simulated policy (internal #973: the
      // crossover vertex of a degenerate phase can meet cuts trained
      // around the barrier centre; a sampled forward pass trains on other
      // inflows than the scenes' own).  It is reported, not repaired:
      // `warn_and_unconverge` reports the run as not converged; no
      // further training is started.
      check_simulation_upper_bound(ir, results);

      // ``finalize_iteration_result`` just published live-metrics with
      // ``converged=false`` (its only data point — sim ir starts fresh).
      // Re-publish the inherited flag so ``has_converged()`` agrees with
      // ``results->back().converged`` post-sim.  Pre-2026-05-14 this was
      // implicit because ``finalize_iteration_result`` also computed
      // ``ir.converged`` from the primary gap test before publishing.
      if (ir.converged) {
        update_live_metrics_([](LiveMetrics& m) { m.converged = true; });
      }

      // NUMERICAL_ACCEPTs of the simulation pass.
      if (const auto clause = take_numerical_accepts(ir); !clause.empty()) {
        SPDLOG_INFO("SDDP Simulation:{}", clause);
      }
      results.push_back(ir);

      {
        // Same ``feasible=K/N`` clause as the per-iteration headline
        // above — only emitted when the sim pass had infeasible scenes,
        // so all-feasible runs stay terse.
        const auto sim_total = ir.scene_feasible.size();
        const auto sim_feasible = static_cast<std::size_t>(
            std::ranges::count(ir.scene_feasible, uint8_t {1}));
        const auto sim_clause = (sim_total > 0 && sim_feasible < sim_total)
            ? std::format(" feasible={}/{}", sim_feasible, sim_total)
            : std::string {};
        SPDLOG_INFO(
            "{}: done in {:.3f}s — "
            "ub={} lb={} gap={:.2f}% Δgap={:.2f}%{}{}",
            sddp_log("Sim", gtopt::uid_of(final_iteration_index)),
            ir.iteration_s,
            format_si(ir.upper_bound),
            format_si(ir.lower_bound),
            100.0 * ir.gap,
            100.0 * ir.gap_change,
            sim_clause,
            ir.converged ? " [CONVERGED]" : "");
      }

      m_sim_write_enabled_ = false;
      m_in_simulation_ = false;
      m_sim_after_stop_.store(false);
    }

    // Discard feasibility cuts produced during simulation unless
    // explicitly requested.  Per-scene resize: sim-pass fcuts land in
    // each scene's own vector (no scuts generated — sim pass has no
    // backward), so we can rewind each scene's vector to its pre-sim
    // size and log how many entries were dropped.
    if (!m_options_.save_simulation_cuts) {
      std::size_t dropped = 0;
      auto& scene_cuts = m_cut_store_.scene_cuts();
      for (auto&& [cuts, pre] :
           std::views::zip(scene_cuts, sim_before_scene_sizes))
      {
        if (cuts.size() > pre) {
          dropped += cuts.size() - pre;
          cuts.resize(pre);
        }
      }
      if (dropped > 0) {
        SPDLOG_INFO("SDDP: discarding {} simulation feasibility cut(s)",
                    dropped);
      }
    }
  }  // end if (!skip_simulation_pass)

  // Per-step timing trace for the solve() tail.  Profile on
  // `cases/sddp_hydro_3phase` showed a ~298 ms gap between the last
  // SDDP iteration log line and `Optimization time` on a 0.5-s wall
  // run — almost none of it inside the work-pool's shutdown
  // (verified at <2 ms via the per-pool shutdown trace landed in
  // d2e1a364).  These traces partition that gap into
  // cut-persistence / monitor.stop / lp_debug drain / pool reset
  // + planning_lp tail so a future profiler can localise where
  // the time actually goes.
  using TailClock = std::chrono::steady_clock;
  const auto t_tail_begin = TailClock::now();
  const auto tail_elapsed_ms =
      [](TailClock::time_point a, TailClock::time_point b)
  { return std::chrono::duration<double, std::milli>(b - a).count(); };

  // ── Cut persistence ──
  if (!m_options_.cuts_output_file.empty() && !results.empty()) {
    const auto num_scenes_final = planning_lp().simulation().scene_count();
    std::vector<uint8_t> final_feasible(
        static_cast<std::size_t>(num_scenes_final), 1U);
    save_cuts_for_iteration(results.back().iteration_index, final_feasible);

    // Write the combined output file based on cut_recovery_mode:
    //  - none/replace: write all cuts to the combined file
    //  - keep:         do not modify the combined file
    //  - append:       append new cuts to the existing file
    const auto mode = m_options_.cut_recovery_mode;
    if (mode == HotStartMode::append) {
      // Append mode: add newly generated cuts to the existing file.
      const auto cuts_to_append = build_combined_cuts();
      auto result = save_cuts_parquet(cuts_to_append,
                                      planning_lp(),
                                      m_options_.cuts_output_file,
                                      /*append_mode=*/true,
                                      {.file_class = fio::FileClass::critical});
      if (!result.has_value()) {
        // The final cut save is an output of the run:
        // recorded, so the run exits 7 instead of 0.
        record_output_write_failure(m_options_.cuts_output_file,
                                    result.error().message);
      }
    } else if (mode != HotStartMode::keep) {
      // none or replace: overwrite the combined file with all cuts
      auto result = save_cuts(m_options_.cuts_output_file);
      if (!result.has_value()) {
        // The final cut save is an output of the run:
        // recorded, so the run exits 7 instead of 0; the previous file
        // stays intact (atomic write).
        record_output_write_failure(m_options_.cuts_output_file,
                                    result.error().message);
      }
    } else {
      SPDLOG_INFO("SDDP: cut_recovery_mode=keep — combined file not modified");
    }
  }
  const auto t_after_cuts = TailClock::now();

  monitor.stop();
  // Terminal status: without this the file kept the last periodic
  // "running" document when the run ended by max_iterations / stop.
  // A simulation-only run (max_iterations = 0) never trained, so it
  // keeps emitting no status file (validators then read solution.csv).
  if (m_options_.max_iterations > 0) {
    maybe_write_api_status(
        status_file, results, solve_start, monitor, terminal_api_status());
  }
  const auto t_after_monitor = TailClock::now();

  const auto t_after_drain = TailClock::now();

  m_benders_cut_.set_pool(nullptr);
  m_pool_ = nullptr;
  m_solver_tier_.set_pool(nullptr);
  m_aux_pool_ = nullptr;
  m_lp_debug_writer_ = {};
  const auto t_after_reset = TailClock::now();

  SPDLOG_TRACE(
      "SDDP solve() tail: cuts_persistence={:.1f}ms monitor.stop={:.1f}ms "
      "lp_debug.drain={:.1f}ms pool_reset+lp_debug_dtor={:.1f}ms",
      tail_elapsed_ms(t_tail_begin, t_after_cuts),
      tail_elapsed_ms(t_after_cuts, t_after_monitor),
      tail_elapsed_ms(t_after_monitor, t_after_drain),
      tail_elapsed_ms(t_after_drain, t_after_reset));

  // Advance `m_iteration_offset_` past the last iteration executed
  // (including the trailing simulation pass) so a subsequent call
  // to `solve()` on the same SDDPMethod instance keeps its
  // `(scene, phase, iter, offset)` tuple on each emitted cut
  // disjoint from cuts already in the LP.  Without this, the
  // eager metadata duplicate detector in
  // `LinearInterface::add_row` fires on the first backward-pass
  // cut of the re-entry (same `iter=0, offset=0` as the first
  // run).  Placed here, after the simulation pass, so the
  // convergence-compute inside `record_iteration_result` still
  // sees the old offset for its `past_min_iter` check.
  if (!results.empty()) {
    m_iteration_offset_ = next(results.back().iteration_index);
  }

  // Surface α / varphi_s + the rebase constant c̄ on any FutureCost element so
  // they are written to the solution.  Done after the iterations (which reset
  // the per-cell FutureCostLP); read-only w.r.t. the LP.
  populate_future_cost_output();

  return results;
}

// ── Asynchronous scene execution ──────────────────────────────────────────

void SDDPMethod::resolve_sampled_stop_defaults()
{
  // Undo the previous solve's switch first (a cascade can re-solve the
  // same method with other options).
  if (m_ub_best_filter_before_sampled_.has_value()) {
    m_options_.stationary_ub_best_filter = *m_ub_best_filter_before_sampled_;
    m_ub_best_filter_before_sampled_.reset();
  }
  m_forward_sampled_ = false;
  switch (m_options_.forward_sampling) {
    case ForwardSamplingMode::persistent:
      break;
    case ForwardSamplingMode::resampled:
      m_forward_sampled_ = planning_lp().simulation().scene_count() > 1;
      break;
    case ForwardSamplingMode::apertures:
      // Phase 0 is never re-drawn; one drawable aperture is no sample
      // (a representative-scene level with `num_apertures = 1`).
      m_forward_sampled_ = std::ranges::any_of(
          m_forward_aperture_draws_ | std::views::drop(1),
          [](const ForwardApertureDraw& draw)
          {
            return std::ranges::count_if(draw.weights,
                                         [](double w) { return w > 0.0; })
                >= 2;
          });
      break;
  }
  if (!m_forward_sampled_ || !m_options_.stationarity_enabled()) {
    return;
  }
  if (!m_options_.stationary_ub_best_filter_user_set
      && m_options_.stationary_ub_best_filter != UbBestFilter::clean)
  {
    m_ub_best_filter_before_sampled_ = m_options_.stationary_ub_best_filter;
    m_options_.stationary_ub_best_filter = UbBestFilter::clean;
  }
  SPDLOG_INFO(
      "SDDP: forward_sampling_mode={} draws the training inflows: the "
      "stationary stop needs {} own UB sample(s){}, "
      "stationary_ub_best_filter={}{}",
      enum_name(m_options_.forward_sampling),
      m_options_.stationary_window,
      m_options_.convergence_mode == ConvergenceMode::statistical
              && m_options_.convergence_confidence > 0.0
          ? " and needs the statistical CI test"
          : "",
      enum_name(m_options_.stationary_ub_best_filter),
      m_ub_best_filter_before_sampled_.has_value()
          ? " (sampled-pass default; set it to override)"
          : "");
}

auto SDDPMethod::sampled_stationary_inputs(
    const SDDPIterationResult& ir,
    const std::vector<SDDPIterationResult>& results,
    std::size_t first_cut_iteration) const
    -> std::optional<SampledStationaryInputs>
{
  if (!m_forward_sampled_ || !m_options_.stationarity_enabled()
      || m_options_.risk_averse())
  {
    return std::nullopt;
  }
  SampledStationaryInputs in {
      .window_mean_gap = window_mean_gap(
          results,
          ir,
          static_cast<std::size_t>(std::max(0, m_options_.stationary_window)),
          first_cut_iteration),
  };
  if (m_options_.convergence_mode == ConvergenceMode::statistical
      && m_options_.convergence_confidence > 0.0)
  {
    const auto ci = statistical_ci(ir,
                                   planning_lp().simulation().scenes(),
                                   m_options_.convergence_confidence);
    // Fewer than two feasible scenes: no CI to test (the statistical
    // block degrades the same way); the window mean still applies.
    in.ci_required = ci.computable();
    in.ci_ok = ci.ok();
  }
  return in;
}

auto SDDPMethod::decide_iteration_stop(
    SDDPIterationResult& ir,
    IterationIndex iteration_index,
    const std::vector<SDDPIterationResult>& results,
    std::size_t first_cut_iteration,
    std::string_view who) -> IterationStop
{
  // ── Convergence (single decision site) ──
  //
  // The one stop rule of a training iteration, for the synchronous
  // `iterate()` and the asynchronous `solve_async()` alike (the async
  // per-scene gap test `evaluate_scene_gap_check` follows the same gap
  // rule, `gap_stop_enabled`).  `finalize_iteration_result` only
  // computes `ir.gap` / `ir.gap_change` and emits the negative-gap WARN.
  //
  // One live signal (see the ConvergenceCheck docs):
  //   * stationarity enabled (default `gap_stationary` / `statistical`
  //     with `stationary_tol > 0`) → bound stationarity is the sole
  //     signal; the gap never stops the run;
  //   * stationarity disabled (`stationary_tol <= 0`,
  //     `stationary_window <= 0` or `gap_only`) → primary gap test
  //     `-kSddpGapFpEpsilon < gap < convergence_tol`;
  //   * nested mean-CVaR: the gap is never a signal;
  //   * `statistical` additionally runs the CI test.
  // The UB-LB gap (either sign) is no criterion of the stationary stop:
  // the best UB must stop improving and the LB be moderately stationary
  // (`stationary_lb_tol`).  A negative gap (LB above UB: foreign
  // boundary / hot-start cuts) never passes the gap test and never
  // blocks the stationary stop unless the opt-in `stationary_gap_floor`
  // says so.

  // Sampled training forward pass (gtopt 1.5.0): the stationary stop
  // needs a window of own UB samples and, under `statistical`, the CI
  // test.  nullopt (persistent) keeps the per-iteration
  // rule.
  const auto sampled =
      sampled_stationary_inputs(ir, results, first_cut_iteration);
  IterationStop out;
  out.check = evaluate_convergence_check(ir,
                                         iteration_index,
                                         m_iteration_offset_,
                                         m_options_,
                                         results.size(),
                                         first_cut_iteration,
                                         m_seed_prior_history_.size(),
                                         m_stateless_problem_,
                                         sampled ? &*sampled : nullptr);
  const auto& check = out.check;

  // ── Statistical CI convergence ──
  // Active only for statistical mode AND multiple scenes (N > 1), not
  // under the nested mean-CVaR (the CI test would compare the expected
  // UB with a risk-adjusted LB).  PLP-style (plp-pdconvrg.f lines
  // 84-91): UB − LB <= z_{α/2}·σ̂/√N_feasible, probability-weighted,
  // feasible-only mean / variance.  History of the estimator (Layer 4
  // reformulation, 2026-05-02): the unweighted, all-scene, /√N-less
  // version declared CI convergence at iter 2 with gap = 25 % on
  // a large hydrothermal case trace_28.  A stationary bound under `statistical`
  // stops through `ConvergenceCheck::converged()` already.
  out.ci_applies = !check.converged()
      && statistical_ci_applies(
          check, m_options_, ir.scene_upper_bounds.size());
  if (out.ci_applies) {
    out.ci = statistical_ci(ir,
                            planning_lp().simulation().scenes(),
                            m_options_.convergence_confidence);
  }
  out.stop = convergence_stop(check, out.ci_applies, out.ci.ok());
  // Stationary, but the backward pass keeps dropping apertures: those cells
  // get no cut (or a weaker one), so nothing can change in later
  // iterations.  After `stationary_window` such iterations in a row the
  // training ends as stalled, never as converged.
  ir.stationary_drop_blocked = check.stationary_drop_blocked();
  if (out.stop == ConvergenceStop::none
      && stalled_on_aperture_drops(ir, results, m_options_.stationary_window))
  {
    out.stop = ConvergenceStop::stalled;
  }
  apply_convergence_stop(ir, check, out.stop, m_options_.stationary_bound);
  if (ir.converged) {
    update_live_metrics_([](LiveMetrics& m) { m.converged = true; });
  }

  switch (out.stop) {
    case ConvergenceStop::gap:
      SPDLOG_INFO(
          "{} [i{}]: gap convergence "
          "(gap={:.3e} < convergence_tol={:.3e}) [CONVERGED]",
          who,
          gtopt::uid_of(iteration_index),
          ir.effective_gap(),
          m_options_.convergence_tol);
      break;
    case ConvergenceStop::stateless:
      SPDLOG_INFO(
          "{} [i{}]: no state variables and LB = UB (gap={:.3e}): "
          "the cuts are constants, no later iteration can move the "
          "bounds [CONVERGED]",
          who,
          gtopt::uid_of(iteration_index),
          ir.effective_gap());
      break;
    case ConvergenceStop::stationary:
      SPDLOG_INFO(
          "{} [i{}]: {} convergence "
          "(stationary_bound={}: ΔUB={:.6f}, ΔLB={:.6f}, "
          "Δbest_UB={:.6f}, tol={:.6f}, lb_tol={:.6f} over a window of "
          "{} iteration(s) (stationary_window_scope={}, {} seeded); "
          "signed gap={:.4f}, not a criterion) [CONVERGED]",
          who,
          gtopt::uid_of(iteration_index),
          stalled_bound_label(ir.stalled_bound),
          enum_name(m_options_.stationary_bound),
          ir.gap_change,
          ir.lb_change,
          ir.ub_best_change,
          m_options_.stationary_tol,
          std::max(m_options_.stationary_tol, m_options_.stationary_lb_tol),
          m_options_.stationary_window,
          enum_name(m_options_.stationary_window_scope),
          m_seed_prior_history_.size(),
          sampled ? check.sampled_gap : ir.effective_gap());
      if (sampled) {
        SPDLOG_INFO(
            "{} [i{}]: sampled forward pass: the gap above is "
            "the window mean of {} training UB sample(s) (this "
            "iteration's sample gap {:.4f})",
            who,
            gtopt::uid_of(iteration_index),
            m_options_.stationary_window,
            ir.effective_gap());
      }
      if (check.lb_above_ub) {
        SPDLOG_INFO(
            "{} [i{}]: LB above UB by {:.2f}%: expected when the "
            "loaded cuts come from a different system (foreign "
            "boundary / hot-start base cuts); the duals then follow "
            "those cuts.  sddp_options.stationary_gap_floor (e.g. "
            "-0.05) makes such a gap block the stationary stop",
            who,
            gtopt::uid_of(iteration_index),
            -100.0 * ir.effective_gap());
      }
      break;
    case ConvergenceStop::statistical:
      // N_feasible (not the raw scene count) so an operator can match it
      // against the `feasible=K/N` clause of the headline.
      SPDLOG_INFO(
          "{} [i{}]: statistical CI convergence "
          "(UB-LB={:.4f} <= z·σ̂/√N={:.4f}, z={:.3f}, "
          "σ̂={:.4f}, N_feasible={}) [CONVERGED]",
          who,
          gtopt::uid_of(iteration_index),
          out.ci.gap_abs,
          out.ci.threshold,
          out.ci.z_score,
          out.ci.sigma,
          out.ci.n_feasible);
      break;
    case ConvergenceStop::stalled:
      m_training_stalled_.store(true);
      // The async loop still finalizes the iterations in flight: warn once.
      if (std::ranges::none_of(results, &SDDPIterationResult::stalled)) {
        const auto timeout_text = m_options_.aperture_timeout > 0.0
            ? std::format("{:g} s", m_options_.aperture_timeout)
            : std::string {"none"};
        SPDLOG_WARN(
            "{} [i{}]: STALLED, not converged: the bounds have been "
            "stationary for {} consecutive iteration(s) and only dropped "
            "apertures refuse the stop.  Cells (scene, phase) with dropped "
            "apertures in this iteration: {}; {}; {}; aperture_timeout in "
            "force: {}.  The training ends here; the cuts and outputs are "
            "saved.  A cell whose cut was skipped keeps the future cost of "
            "earlier iterations or levels.  For time-outs raise "
            "aperture_timeout or set aperture_barrier_after_timeouts",
            who,
            gtopt::uid_of(iteration_index),
            m_options_.stationary_window,
            aperture_cells_text(
                m_aperture_drops_.dropped_cells(iteration_index)),
            aperture_drop_kinds_text(
                m_aperture_drops_.iteration_counts(iteration_index)),
            aperture_drop_cuts_text(ir.aperture_drop_cuts),
            timeout_text);
      }
      break;
    case ConvergenceStop::none:
      if (check.apertures_blocked()) {
        SPDLOG_INFO(
            "{} [i{}]: {} criterion met but not converged — {} in "
            "this backward pass; continuing",
            who,
            gtopt::uid_of(iteration_index),
            check.gap_ok ? std::string {"gap"}
                         : std::format("{}",
                                       stalled_bound_label(check.stalled_bound(
                                           m_options_.stationary_bound))),
            aperture_blocked_text(ir.apertures_dropped,
                                  ir.aperture_fcuts,
                                  ir.aperture_drop_cuts));
      } else if (check.negative_gap_blocked()) {
        SPDLOG_INFO(
            "{} [i{}]: {} (ΔUB={:.6f}, ΔLB={:.6f}, "
            "Δbest_UB={:.6f}, tol={:.6f}) but not converged — LB above UB: "
            "signed gap {:.4f} "
            "<= stationary_gap_floor {:.4f} (expected when the loaded cuts "
            "come from a different system: foreign boundary / hot-start "
            "base cuts); continuing",
            who,
            gtopt::uid_of(iteration_index),
            stalled_bound_label(
                check.stalled_bound(m_options_.stationary_bound)),
            ir.gap_change,
            ir.lb_change,
            ir.ub_best_change,
            m_options_.stationary_tol,
            ir.effective_gap(),
            m_options_.stationary_gap_floor);
      } else if (check.stationary_blocked()) {
        SPDLOG_INFO(
            "{} [i{}]: {} (ΔUB={:.6f}, ΔLB={:.6f}, "
            "Δbest_UB={:.6f}, tol={:.6f}) but not converged — {}; continuing",
            who,
            gtopt::uid_of(iteration_index),
            stalled_bound_label(
                check.stalled_bound(m_options_.stationary_bound)),
            ir.gap_change,
            ir.lb_change,
            ir.ub_best_change,
            m_options_.stationary_tol,
            !check.window_full
                ? std::format("only {} own iteration(s) with cuts "
                              "(+{} seeded, stationary_window_scope={}), "
                              "stationary_window={}",
                              results.size() + 1 - first_cut_iteration,
                              m_seed_prior_history_.size(),
                              enum_name(m_options_.stationary_window_scope),
                              m_options_.stationary_window)
                : check.ci_vetoed
                ? std::string {"the statistical CI test fails (sampled "
                               "forward pass: the CI test is required)"}
                : std::format("LB frozen at {:.6g} (no cut has bound the "
                              "future cost yet)",
                              ir.lower_bound));
      }
      break;
  }
  if (ir.converged) {
    sddp_iteration_detail::log_aperture_accept(
        who, iteration_index, check, ir, m_options_.aperture_drop_tolerance);
  }
  return out;
}

void SDDPMethod::check_simulation_upper_bound(
    SDDPIterationResult& ir, const std::vector<SDDPIterationResult>& results)
{
  if (results.empty()) {
    return;
  }
  const double train_ub = results.back().upper_bound;
  const double sim_ub = ir.upper_bound;
  const double denom = std::max(1.0, std::abs(train_ub));
  const double rel = std::abs(sim_ub - train_ub) / denom;
  const bool departs = std::isfinite(rel) && rel > m_options_.convergence_tol;
  const auto check = m_options_.simulation_ub_check;
  if (check == SimulationUbCheck::off) {
    if (departs) {
      SPDLOG_INFO(
          "SDDP Sim: simulation ub={} departs from the last training "
          "ub={} by {:+.3f}% (> convergence_tol {}) (simulation_ub_check "
          "off)",
          format_si(sim_ub),
          format_si(train_ub),
          100.0 * (sim_ub - train_ub) / denom,
          m_options_.convergence_tol);
    }
    return;
  }
  m_sim_ub_mismatch_ = departs;
  if (!departs) {
    return;
  }
  // Owner rule (2026-12-18): a lower bound above the upper bound is a
  // warning, never a stop or an invalid result.  A simulation ub below
  // the last training lb is that case: warn, keep the run converged.
  const double train_lb = results.back().lower_bound;
  const bool lb_above_ub = std::isfinite(train_lb) && sim_ub < train_lb;
  const bool unconverge =
      check == SimulationUbCheck::warn_and_unconverge && !lb_above_ub;
  if (lb_above_ub) {
    SPDLOG_WARN(
        "SDDP Sim: simulation ub={} is below the last training lb={} "
        "(LB above UB): warning only, the run stays converged",
        format_si(sim_ub),
        format_si(train_lb));
  }
  SPDLOG_WARN(
      "SDDP Sim: simulation ub={} departs from the last training ub={} by "
      "{:+.3f}% (> convergence_tol {}): the simulated policy is not the one "
      "the training bounds certify ({}; the training forward ran {}){}",
      format_si(sim_ub),
      format_si(train_ub),
      100.0 * (sim_ub - train_ub) / denom,
      m_options_.convergence_tol,
      m_forward_sampled_
          ? "the training forward pass sampled its inflows "
            "(forward_sampling_mode), the simulation runs on each scene's "
            "own"
          : "the crossover vertex can leave the training trajectory on a "
            "degenerate phase, or the simulation weights only its feasible "
            "scenes",
      is_interior_solve(m_reforward_opts_) ? "at the barrier centre"
                                           : "at a vertex",
      unconverge && ir.converged ? "; the run is reported as NOT converged "
                                   "(simulation_ub_check=warn_and_unconverge)"
                                 : "");
  if (unconverge) {
    ir.converged = false;
  }
}

}  // namespace gtopt
