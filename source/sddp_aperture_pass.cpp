/**
 * @file      sddp_aperture_pass.cpp
 * @brief     Aperture backward pass methods for SDDPMethod
 * @date      Mon Mar 24 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements the aperture-based backward pass variants of the SDDP solver.
 * Extracted from sddp_method.cpp to reduce file size.
 * These methods are member functions of SDDPMethod defined in sddp_method.hpp.
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>
#include <format>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/benders_cut.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_backward_seed.hpp>
#include <gtopt/sddp_forward_crossover.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_pool.hpp>

namespace
{

/// Format a range of formattable values as a comma-separated string.
template<typename Range>
[[nodiscard]] std::string aperture_join_values(const Range& values)
{
  std::string result;
  bool first = true;
  for (const auto& v : values) {
    if (!first) {
      result += ", ";
    }
    result += std::format("{}", v);
    first = false;
  }
  return result;
}

// `select_apertures` (head | stride sub-selection) was moved out of
// the anonymous namespace into `namespace gtopt` (declared in
// `sddp_aperture.hpp`) so the selection semantics can be covered by
// unit tests without reaching into translation-unit-private symbols.
// See the header for the full contract.

// `resolve_effective_apertures` was moved out of the anonymous
// namespace into `namespace gtopt` (declared in `sddp_aperture.hpp`)
// so the four-way decision (filter / synthetic / pass-through /
// fallback) can be covered by unit tests without reaching into
// translation-unit-private symbols.  See the header for the full
// contract.

/// Build the "hybrid" state-variable links for the aperture-system backward
/// path.  Starts from the forward source-phase `outgoing_links` and replaces
/// only each link's `dependent_col` with the matching column in the aperture
/// system at the target phase — looked up via the aperture state-variable
/// registry (same element uid / col_name, `kind = aperture`).  `source_col`,
/// `state_var` (the forward trial), bounds and identity stay forward.  The
/// result drives both `propagate_trial_values` (fixing the aperture LP's
/// incoming state to the forward trial) and `build_benders_cut_physical`
/// (reading reduced costs from the aperture clone while emitting the cut onto
/// forward columns).  Links with no aperture counterpart are dropped — the
/// reduced aperture model simply does not couple that state across phases.
[[nodiscard]] std::vector<gtopt::StateVarLink> make_aperture_cut_links(
    const gtopt::SimulationLP& sim,
    std::span<const gtopt::StateVarLink> fwd_links,
    gtopt::SceneIndex scene_index,
    gtopt::PhaseIndex target_phase_index)
{
  using namespace gtopt;
  std::vector<StateVarLink> out;
  out.reserve(fwd_links.size());
  for (const auto& link : fwd_links) {
    const auto ap_prod = sim.state_variable(StateVariable::Key {
        .scenario_uid = link.scenario_uid,
        .stage_uid = link.stage_uid,
        .uid = link.uid,
        .col_name = link.col_name,
        .class_name = link.class_name,
        .lp_key =
            {
                .scene_index = scene_index,
                .phase_index = link.source_phase_index,
                .kind = SystemKind::aperture,
            },
    });
    if (!ap_prod) {
      continue;
    }
    ColIndex ap_dep_col {unknown_index};
    for (const auto& dep : ap_prod->get().dependent_variables()) {
      if (dep.scene_index() == scene_index
          && dep.phase_index() == target_phase_index)
      {
        ap_dep_col = dep.col();
        break;
      }
    }
    if (ap_dep_col == ColIndex {unknown_index}) {
      continue;
    }
    StateVarLink hybrid = link;  // copy forward source_col / state_var / ids
    hybrid.dependent_col = ap_dep_col;  // remap to the aperture clone column
    out.push_back(hybrid);
  }
  return out;
}

/// Undo the transient `rebuild_collections_if_needed()` performed for a
/// backward aperture step.  Under compress the disposable XLP wrappers are
/// dropped after construction; the aperture step rehydrates them only so
/// the per-aperture `update_aperture` loop can read element columns.  Once
/// the clones are gone and the cell's backend has been released, nothing
/// reads them again until the next visit (which rebuilds on demand), so
/// keeping them resident only pinned ~one collection set per visited cell
/// — the dominant RSS growth of a compress backward pass.  Cells whose
/// disposables were already resident before the step are left untouched.
void release_transient_aperture_collections(gtopt::SystemLP& sys,
                                            bool were_resident)
{
  if (!were_resident) {
    sys.clear_disposable_collections();
  }
}

}  // namespace

namespace gtopt
{

[[nodiscard]] auto resolve_effective_apertures(
    std::span<const Aperture> aperture_defs,
    std::span<const ScenarioLP> all_scenarios,
    const std::optional<Array<Uid>>& requested_uids,
    Array<Aperture>& owned,
    std::string_view log_tag) -> std::optional<std::span<const Aperture>>
{
  if (!requested_uids.has_value()) {
    if (aperture_defs.empty()) {
      return std::nullopt;  // fallback
    }
    return std::span<const Aperture> {aperture_defs};
  }

  const auto& requested = *requested_uids;
  if (requested.empty()) {
    return std::nullopt;  // fallback
  }

  if (!aperture_defs.empty()) {
    // Filter existing apertures by requested UIDs.
    for (const auto& ap : aperture_defs) {
      if (std::ranges::find(requested, ap.uid) != requested.end()) {
        owned.push_back(ap);
      }
    }
    for (const auto uid : requested) {
      const bool found = std::ranges::any_of(
          owned, [uid](const auto& a) { return a.uid == uid; });
      if (!found) {
        SPDLOG_WARN("{}: requested UID {} not found, skipping", log_tag, uid);
      }
    }
  } else {
    // No aperture_array: build synthetic from scenarios matching UIDs.
    const auto num_all = std::ssize(all_scenarios);
    owned = build_synthetic_apertures(all_scenarios,
                                      std::min(std::ssize(requested), num_all));
  }

  if (owned.empty()) {
    return std::nullopt;  // fallback
  }
  return std::span<const Aperture> {owned};
}

bool SDDPMethod::aperture_cuts_effective() const
{
  if (!m_options_.apertures_requested()) {
    return false;
  }
  const auto& sim = planning_lp().simulation();
  Array<Aperture> owned;
  return resolve_effective_apertures(sim.apertures(),
                                     sim.scenarios(),
                                     m_options_.apertures,
                                     owned,
                                     "SDDP aperture check")
      .has_value();
}

std::string_view SDDPMethod::apertures_label() const
{
  if (!m_options_.apertures_requested()) {
    return "disabled";
  }
  return aperture_cuts_effective() ? "enabled"
                                   : "none (Benders cuts from forward duals)";
}

// ── Helper: install Benders cut on src_li with bcut fallback ────────────────

auto SDDPMethod::install_aperture_backward_cut(
    SceneIndex scene_index,
    PhaseIndex src_phase_index,
    PhaseIndex phase_index,
    int cut_offset,
    IterationIndex iteration_index,
    ColIndex src_alpha_col,
    const PhaseStateInfo& src_state,
    const PhaseStateInfo& target_state,
    std::optional<SparseRow> expected_cut,
    LinearInterface& src_li,
    const SolverOptions& opts) -> int
{
  // Fine-grained stage timers — same semantics as the Benders-only
  // path in `backward_pass_single_phase`.  `cut_build_s` only fires
  // when we fall through to the bcut path (the aperture-built cut
  // arrived already built in @p expected_cut, so its build cost is
  // captured by `total_solve_time_s` on the aperture clones — not
  // attributable to a single per-step bwd_cut_build bucket).
  using Clock = std::chrono::steady_clock;
  const auto elapsed_s = [](Clock::time_point start) noexcept
  { return std::chrono::duration<double>(Clock::now() - start).count(); };
  double dt_cut_build = 0.0;
  double dt_add_row = 0.0;
  double dt_resolve = 0.0;
  double dt_kappa = 0.0;
  double dt_store = 0.0;

  const auto ceps = m_options_.cut_coeff_eps;
  const auto scale_obj = planning_lp().options().scale_objective();

  // Test seam: discard the aperture-built cut (bcut path).
  if (expected_cut.has_value() && m_aperture_expected_cut_filter_
      && !m_aperture_expected_cut_filter_(scene_index, phase_index))
  {
    expected_cut.reset();
  }

  // Try the aperture-built cut first when available.  If the post-cut
  // resolve leaves src_li non-optimal, back it out and fall through to
  // the bcut path.  `expected_cut` is consumed on the success path.
  // A cut equal to one this scene already installed on the phase is
  // not added twice (`is_duplicate_optimality_cut`).
  if (expected_cut.has_value()
      && is_duplicate_optimality_cut(
          scene_index, src_phase_index, *expected_cut))
  {
    SPDLOG_DEBUG(
        "{}: expected cut equals an installed cut of p{}: not added "
        "again",
        sddp_log("Aperture",
                 gtopt::uid_of(iteration_index),
                 uid_of(scene_index),
                 uid_of(phase_index)),
        uid_of(src_phase_index));
    return 0;
  }
  if (expected_cut.has_value()) {
    // Unified SDDP-level `add_cut_row`: releases α on `src_phase_index`
    // (the phase where the cut lives — not the target phase) iff the
    // cut references α, then adds the row via
    // `LinearInterface::add_cut_row` which also records for low-memory
    // replay.  No separate `record_cut_row` call needed.
    const auto t_add_row = Clock::now();
    const auto cut_row = add_cut_row(planning_lp(),
                                     scene_index,
                                     src_phase_index,
                                     CutType::Optimality,
                                     *expected_cut,
                                     ceps);
    dt_add_row += elapsed_s(t_add_row);

    // Optional optimality check (`aperture_cut_resolve`, default off):
    // re-solve src_li with the new cut and fall back to the bcut when it
    // goes non-optimal.  Nothing downstream reads src_li's post-cut
    // solution — the next aperture step clones it and seeds from the
    // forward basis, the next forward pass re-solves it — so by default
    // the aperture-built cut is trusted (as PLP does) and the extra LP
    // solve per step is skipped.  At src_phase_index == 0 there is no
    // earlier phase and the check never runs.
    bool keep_expected_cut = true;
    if (src_phase_index && m_options_.aperture_cut_resolve) {
      src_li.set_log_tag(sddp_log("Backward",
                                  gtopt::uid_of(iteration_index),
                                  uid_of(scene_index),
                                  uid_of(src_phase_index)));
      const auto t_resolve = Clock::now();
      const auto r = src_li.resolve(opts);
      dt_resolve += elapsed_s(t_resolve);
      if (r.has_value() && src_li.is_optimal()) {
        const auto t_kappa = Clock::now();
        update_max_kappa(scene_index, src_phase_index, src_li, iteration_index);
        dt_kappa += elapsed_s(t_kappa);
      } else {
        keep_expected_cut = false;
        SPDLOG_WARN(
            "{}: non-optimal after expected cut (status {}, resolve "
            "{:.3f}s), reverting row and installing bcut fallback",
            sddp_log("Backward",
                     gtopt::uid_of(iteration_index),
                     uid_of(scene_index),
                     uid_of(src_phase_index)),
            src_li.get_status(),
            dt_resolve);
      }
    }

    if (keep_expected_cut) {
      const auto t_store = Clock::now();
      store_cut(scene_index,
                src_phase_index,
                *expected_cut,
                CutType::Optimality,
                cut_row);
      dt_store += elapsed_s(t_store);
      SPDLOG_TRACE("{}: cut for phase {} rhs={:.4f}",
                   sddp_log("Aperture",
                            gtopt::uid_of(iteration_index),
                            uid_of(scene_index),
                            uid_of(phase_index)),
                   src_phase_index,
                   expected_cut->lowb);

      auto& sstats = src_li.mutable_solver_stats();
      ++sstats.bwd_step_count;
      sstats.bwd_cut_build_s += dt_cut_build;
      sstats.bwd_add_row_s += dt_add_row;
      sstats.bwd_resolve_s += dt_resolve;
      sstats.bwd_kappa_s += dt_kappa;
      sstats.bwd_store_cut_s += dt_store;
      return 1;
    }

    // Recovery: delete the bad row before adding the bcut.  The row was
    // never passed to `store_cut`, so there is no cut-store bookkeeping
    // to unwind — but the row IS still in `m_replay_.active_cuts()`
    // (recorded by `add_cut_row` above).  We must also drop it from
    // the replay buffer or it will reappear in every future aperture
    // clone (via `clone_from_flat(with_replay=true)`) and every
    // backend reload (under compress) — 2026-05-11 fix.
    const std::array<int, 1> to_delete {static_cast<int>(cut_row)};
    src_li.delete_rows(to_delete);
    src_li.record_cut_deletion(to_delete);
  }

  // Bcut path: aperture failed, or the expected cut broke optimality.
  //
  // INVARIANT — the BACKWARD pass only produces optimality cuts.
  //   There is NO elastic branch in the backward pass.
  //   There are NO feasibility cuts in the backward pass.
  //   The bcut fallback is ALWAYS a `CutType::Optimality` cut.
  //
  // The cut is a standard Benders underestimator
  //   α_{k-1} ≥ Z + Σ rc_i · (s_{k-1} - v̂_i)
  // valid for the true future-cost function at phase k-1.  The rc
  // values are read off the state-variable registry (populated by
  // `capture_state_variable_values` during the forward solve of
  // phase k) and Z is `target_state.forward_full_obj_physical`.
  //
  // `bound_alpha` fires as usual — that is exactly the point of an
  // optimality cut: it certifies a tighter lower bound on α and
  // releases the bootstrap floor.  Feasibility cuts (if any) are
  // installed from the FORWARD pass when its elastic branch fires
  // (`sddp_forward_pass.cpp`), never from here.
  //
  // Exception (`aperture_infeasibility = feasibility_cut`):
  // aperture feasibility cuts are BUILT in the backward pass but never
  // installed by it — they are staged and committed at the iteration
  // boundary (`commit_pending_aperture_fcuts`), and a cell that produced
  // one does not reach this function at all.
  //
  // DO NOT reclassify this cut as `Feasibility` based on what the
  // forward pass did at phase k.  Doing so masks real Benders
  // optimality cuts and breaks the SDDP invariant that every
  // non-last phase receives an optimality cut per backward
  // iteration.

  // ── Optional: re-solve LP_t before the bcut to pick up cuts on α_t
  // added earlier in this backward pass.  See
  // `SDDPOptions::backward_resolve_target` for full semantics.  The
  // aperture-success path already sees these cuts because each clone
  // is forked from LP_t at solve time; only the bcut fallback (which
  // reads ``forward_full_obj_physical`` cached from the forward
  // pass) needs the refresh.
  double Z = target_state.forward_full_obj_physical;
  bool interior = target_state.forward_interior;
  // A forward draw (`forward_sampling_mode = resampled | apertures`) left
  // another realization's data on LP_t, and the cached cut data are the
  // forward solve AT that realization: a cut of its value function, not
  // valid on this scene's own α.  The bcut then needs the re-solve at the
  // scene's own data below; without one (`backward_resolve_target =
  // false`, or a re-solve that is not optimal) the cell gets no cut this
  // iteration — the rule of `backward_pass_single_phase` (#1112 /
  // #1113).
  const bool foreign_draw =
      target_state.sampled_scene.value_or(scene_index) != scene_index
      || target_state.sampled_aperture_scenario.has_value();
  bool bcut_resolved = false;
  if (m_options_.backward_resolve_target) {
    // Re-solve at the scene's own data, as under the persistent forward
    // pass, so the bcut bounds the column the aperture cut would have.
    if (foreign_draw) {
      apply_sampled_realization(scene_index, phase_index, scene_index);
    }
    auto& tgt_sys = planning_lp().system(scene_index, phase_index);
    tgt_sys.ensure_lp_built();
    auto& tgt_li = tgt_sys.linear_interface();
    tgt_li.set_log_tag(sddp_log("Backward",
                                gtopt::uid_of(iteration_index),
                                uid_of(scene_index),
                                uid_of(phase_index)));
    const auto t_tgt_resolve = Clock::now();
    const auto r = tgt_li.resolve(opts);
    dt_resolve += elapsed_s(t_tgt_resolve);
    const bool filter_ok = !m_backward_target_resolve_filter_
        || m_backward_target_resolve_filter_(
            scene_index, phase_index, scene_index);
    if (r.has_value() && tgt_li.is_optimal()
        && tgt_li.has_finite_reduced_costs() && filter_ok
        && std::isfinite(tgt_li.get_obj_value()))
    {
      Z = tgt_li.get_obj_value();
      interior = is_interior_solve(opts);
      bcut_resolved = true;
      const auto sol_phys = tgt_li.get_col_sol();
      const auto rc = tgt_li.get_col_cost_raw();
      capture_state_variable_values(scene_index, phase_index, sol_phys, rc);
      auto& refreshed = m_scene_phase_states_[scene_index][phase_index];
      refreshed.forward_full_obj_physical = Z;
      refreshed.forward_interior = interior;
      update_max_kappa(scene_index, phase_index, tgt_li, iteration_index);
    } else {
      SPDLOG_DEBUG(
          "{}: backward_resolve_target re-solve non-optimal "
          "(status {}) — using forward-cached cut data for bcut",
          sddp_log("Backward",
                   gtopt::uid_of(iteration_index),
                   uid_of(scene_index),
                   uid_of(phase_index)),
          tgt_li.get_status());
    }
  }
  if (foreign_draw && !bcut_resolved) {
    m_foreign_cuts_dropped_.fetch_add(1, std::memory_order_relaxed);
    SPDLOG_DEBUG(
        "{}: no bcut — the forward solution is at a drawn realization and "
        "no re-solve at the scene's own data succeeded",
        sddp_log("Aperture",
                 gtopt::uid_of(iteration_index),
                 uid_of(scene_index),
                 uid_of(phase_index)));
    return 0;
  }

  const auto t_build = Clock::now();
  auto fallback_cut =
      build_benders_cut_physical(src_alpha_col,
                                 src_state.outgoing_links,
                                 guarded_cut_intercept(Z, interior),
                                 scale_obj,
                                 ceps);
  sddp_bcut_tag.apply_to(fallback_cut);
  fallback_cut.variable_uid = uid_of(src_phase_index);
  fallback_cut.context = make_iteration_context(uid_of(scene_index),
                                                uid_of(phase_index),
                                                gtopt::uid_of(iteration_index),
                                                cut_offset);
  dt_cut_build += elapsed_s(t_build);

  if (is_duplicate_optimality_cut(scene_index, src_phase_index, fallback_cut)) {
    SPDLOG_DEBUG("{}: bcut equals an installed cut of p{}: not added again",
                 sddp_log("Aperture",
                          gtopt::uid_of(iteration_index),
                          uid_of(scene_index),
                          uid_of(phase_index)),
                 uid_of(src_phase_index));
    return 0;
  }

  // Unified `add_cut_row`: releases α on `src_phase_index` iff the
  // cut references α, then adds + records the row for low-memory
  // replay.  Idempotent α release if the expected_cut path already
  // fired.
  const auto t_add_row = Clock::now();
  const auto cut_row = add_cut_row(planning_lp(),
                                   scene_index,
                                   src_phase_index,
                                   CutType::Optimality,
                                   fallback_cut,
                                   ceps);
  dt_add_row += elapsed_s(t_add_row);

  const auto t_store = Clock::now();
  store_cut(
      scene_index, src_phase_index, fallback_cut, CutType::Optimality, cut_row);
  dt_store += elapsed_s(t_store);

  SPDLOG_TRACE("{}: bcut for phase {} rhs={:.4f}",
               sddp_log("Aperture",
                        gtopt::uid_of(iteration_index),
                        uid_of(scene_index),
                        uid_of(phase_index)),
               src_phase_index,
               fallback_cut.lowb);

  auto& sstats = src_li.mutable_solver_stats();
  ++sstats.bwd_step_count;
  sstats.bwd_cut_build_s += dt_cut_build;
  sstats.bwd_add_row_s += dt_add_row;
  sstats.bwd_resolve_s += dt_resolve;
  sstats.bwd_kappa_s += dt_kappa;
  sstats.bwd_store_cut_s += dt_store;
  return 1;
}

// ── Helper: build the ApertureChunkSubmitFunc callback ─────────────────────

auto SDDPMethod::make_aperture_failure_hooks(SceneIndex scene_index,
                                             PhaseIndex phase_index,
                                             IterationIndex iteration_index,
                                             double& barrier_ref_s,
                                             int& warm_timeouts)
    -> ApertureFailureHooks
{
  // Rescue mode, per-iteration counters and the failure callback: the
  // aperture-failure dump (`aperture_failure_dump`) and, for a proven-
  // infeasible aperture, the infeasibility-loop count of its (scene,
  // phase, aperture).  Runs inside the chunk tasks (thread-safe writer).
  return ApertureFailureHooks {
      .rescue = m_options_.aperture_rescue,
      .timeout_retry = m_options_.aperture_timeout_retry,
      .stats = m_aperture_failure_stats_.get(),
      .barrier_factor = m_options_.aperture_timeout_barrier_factor,
      .timeout_floor = m_options_.aperture_timeout_floor,
      .barrier_ref_s = &barrier_ref_s,
      .barrier_after_timeouts = m_options_.aperture_barrier_after_timeouts,
      .barrier_reset = m_options_.aperture_barrier_reset,
      .warm_timeouts = &warm_timeouts,
      .on_failure =
          [this, scene_index, phase_index, iteration_index](
              LinearInterface& clone,
              const ApertureFailureEvent& ev,
              std::span<const StateVarLink> links)
      {
        // `aperture_fcut_eps > 0`: the n-th proven infeasibility of the
        // triple (n = earlier ones + 1; the tracker is updated after the
        // cell) is dumped from `aperture_fcut_dump_after` (auto
        // floor(N/2) + 1, N = state variables) up to the repetition cap
        // (auto 2N).  Past the cap nothing more is written for it.
        const bool proven_infeasible = ev.kind.starts_with("infeasible");
        const int prior_repeats = m_aperture_drops_.infeasible_repeats(
            uid_of(scene_index), uid_of(phase_index), ev.aperture_uid);
        const bool relax_on = m_options_.aperture_fcut_eps > 0.0;
        const int repeat_cap = aperture_fcut_repeat_cap(
            m_options_.aperture_fcut_max_repeats, links.size());
        const bool past_cap =
            relax_on && proven_infeasible && prior_repeats + 1 > repeat_cap;
        const bool repeat_dump =
            relax_on && proven_infeasible && m_dump_writer_->wants_repeat_dump()
            && aperture_fcut_repeat_dump_due(
                prior_repeats + 1,
                aperture_fcut_dump_threshold(
                    m_options_.aperture_fcut_dump_after, links.size()),
                repeat_cap);
        if (past_cap) {
          return;
        }
        // `aperture_failure_dump` decides, as for every failure: a
        // time-out the elastic retry gave a cut has no_valid_cut = false,
        // so it is dumped under `all` and `timed_out` (only time-outs)
        // but not under `no_cut`; it is written as solved at the
        // time-out, kind `timed_out`, the retry's outcome in the
        // sidecar.  The writer refuses every dump in confidential mode.
        if (repeat_dump
            || m_dump_writer_->wants_aperture_dump(ev.no_valid_cut,
                                                   ev.timed_out))
        {
          (void)m_dump_writer_->dump_aperture_failure(
              clone,
              ApertureFailureRecord {
                  .kind = ev.timed_out ? std::string {"timed_out"}
                                       : std::string {ev.kind},
                  .solver = std::string {clone.solver_name()},
                  .status = ev.status,
                  .solve_s = ev.solve_s,
                  .limit_s = ev.limit_s,
                  .effective_limit_s = ev.effective_limit_s,
                  .iteration = static_cast<int>(gtopt::uid_of(iteration_index)),
                  .scene = static_cast<int>(uid_of(scene_index)),
                  .phase = static_cast<int>(uid_of(phase_index)),
                  .aperture = static_cast<int>(ev.aperture_uid),
                  .rescue = std::string {enum_name(m_options_.aperture_rescue)},
                  .fcut_failure = ev.fcut_failure
                      ? std::string {to_string(*ev.fcut_failure)}
                      : std::string {},
                  .elastic_retry = std::string {ev.elastic_retry},
                  .elastic_retry_s = ev.elastic_retry_s,
                  .elastic_retry_solves = ev.elastic_retry_solves,
                  .solver_options = ev.solver_options != nullptr
                      ? *ev.solver_options
                      : SolverOptions {},
                  .trial_state = aperture_trial_state(links),
                  .infeasible_repeats = prior_repeats + 1,
              });
        }
        if (proven_infeasible) {
          count_infeasibility("aperture",
                              scene_index,
                              phase_index,
                              iteration_index,
                              static_cast<int>(ev.aperture_uid),
                              clone,
                              links);
        }
      },
  };
}

auto SDDPMethod::aperture_drop_floor(PhaseIndex src_phase_index) const
    -> std::optional<double>
{
  // L of `aperture_drop_weighting = lower_bound`: a lower bound of EVERY
  // aperture's cost-to-go Qₖ(x) after the source phase, at every state —
  // per aperture, not on the expectation.  0 when `alpha_floor_mode =
  // auto` proved the future cost after the source phase non-negative
  // (#947: every cost term after it is non-negative, so each Qₖ ≥ 0).
  // `alpha_min` bounds α, i.e. the EXPECTED cost-to-go, not each Qₖ
  // (two apertures at 0.5 with Q = 0 and 100 satisfy α ≥ 50, yet
  // charging the dropped cheap one 50 gives 75 > Q = 50), so it is used
  // only under the explicit `aperture_drop_floor_alpha_min` opt-in.
  // None → no valid floor known (the cut is skipped).
  const auto& opts = planning_lp().options();
  return aperture_cut_floor(
      opts.sddp_alpha_floor_mode() == AlphaFloorMode::auto_nonneg
          && planning_lp().future_cost_nonnegative(src_phase_index),
      opts.sddp_aperture_drop_floor_alpha_min(),
      opts.sddp_alpha_min());
}

auto SDDPMethod::make_aperture_submit_fn(PhaseIndex phase_index,
                                         IterationIndex iteration_index,
                                         SDDPWorkPool* pool)
    -> ApertureChunkSubmitFunc
{
  // Submit aperture chunk tasks to the SDDP work pool.  Each chunk
  // task operates on its OWN LP clone — clones are independent and
  // execute concurrently across chunks; apertures WITHIN a chunk
  // run serially on the shared clone, which amortizes the LP
  // *reconstruction* cost (one clone per chunk).  NB: the solves
  // themselves are cold barrier — there is no inter-aperture
  // warm-start today (see the solve site in `sddp_aperture.cpp`).
  // The calling scene thread blocks on the returned futures while pool
  // threads process the chunks.
  //
  // When @p pool is null the returned submit fn runs each chunk
  // synchronously on the caller thread (inline apertures) — used by the
  // coordinator-driven training backward, where the calling scene driver
  // is its own thread, so 16 drivers solving inline gives num_scenes-wide
  // parallelism without funnelling chunks through the shared pool.  A
  // non-null pool (async/cascade path) submits chunks to it as before.
  // `TaskPriority::Medium` is the ordering tier (no longer used for queue
  // ordering — `gate_bypass` handles CPU-gate relaxation separately); the
  // `SDDPTaskKey` tuple is the sole sort key.  `phase_rank` makes the
  // laggard scene's chunks drain first when two scenes are in the same
  // iteration's backward sweep at different phases at once (async path):
  // the backward sweep visits phases N-1…1, so a smaller `phase_index` has
  // MORE phases left this iteration — set `phase_rank = (n_phases-1) -
  // phase` so that larger-remaining scene gets the smaller (higher-priority)
  // rank.  Kept non-negative so it can never reorder forward ahead of
  // backward.  Moot in the default sync path (apertures run inline, pool ==
  // nullptr).
  const auto n_phases =
      static_cast<int>(planning_lp().simulation().phases().size());
  const int phase_rank =
      std::max(0, n_phases - 1 - static_cast<int>(phase_index));
  const BasicTaskRequirements<SDDPTaskKey> req {
      .priority = TaskPriority::Medium,
      .priority_key = make_sddp_task_key(iteration_index,
                                         SDDPPassDirection::backward,
                                         SDDPTaskKind::lp,
                                         phase_rank),
      .name = {},
  };

  return [pool, req](const std::function<ApertureChunkResult()>& task)
             -> std::future<ApertureChunkResult>
  {
    if (pool != nullptr) {
      auto fut = pool->submit(task, req);
      if (fut.has_value()) {
        return std::move(*fut);
      }
      SPDLOG_WARN("SDDP Aperture: pool submit failed, running synchronously");
    }
    // Fallback: run synchronously.  A task exception goes into the
    // future, like a pooled task's, so the caller still submits and
    // joins every other chunk before it propagates.
    std::promise<ApertureChunkResult> p;
    try {
      p.set_value(task());
    } catch (...) {
      p.set_exception(std::current_exception());
    }
    return p.get_future();
  };
}

// ── Aperture feasibility cuts ─────────────────────────────────

namespace
{
/// Elastic slack penalty for an aperture feasibility cut at the target
/// phase: `elastic_penalty × discount(first stage)` — the pricing of
/// `SDDPMethod::elastic_solve` on the forward path.
[[nodiscard]] double aperture_fcut_penalty(const gtopt::PhaseLP& phase,
                                           double elastic_penalty) noexcept
{
  const double discount =
      phase.stages().empty() ? 1.0 : phase.stages().front().discount_factor();
  return elastic_penalty * discount;
}

/// Seed / capture pointers of one cell's backward chain start
/// (`backward_seed_source`, `sddp_backward_seed.hpp`).
struct BackwardChainSeed
{
  /// Keeps the seed's basis alive (unpacked from its `BasisSlot` under
  /// `basis_storage = compressed`, the resident one otherwise).
  std::shared_ptr<const Basis> seed_hold {};
  /// Seed of the chain's first solve (nullptr: cold start).
  const Basis* seed {nullptr};
  /// Where the chain's first-aperture basis is captured (nullptr: none).
  Basis* capture {nullptr};
  /// Where the chain's LAST optimal basis is captured for the next
  /// forward solve (backward_to_forward / full_cross): a scratch basis
  /// the caller owns, stored into `PhaseStateInfo::backward_basis` by
  /// `finish_backward_chain_seed` when the chain captured one.
  Basis* last {nullptr};
};

/// Resolve the seed of a cell's backward chain start, applying the
/// backward warm guard (`backward_warm_fallback_ratio`).
/// @p captured receives the first-aperture basis when the plan captures.
[[nodiscard]] BackwardChainSeed resolve_backward_chain_seed(
    const SDDPOptions& options,
    PhaseStateInfo& state,
    Basis& captured,
    Basis& last_basis)
{
  const bool vertex_mode =
      options.aperture_solve_mode != ApertureSolveMode::reduced_cost;
  const auto plan = backward_seed_plan(options.backward_seed_source,
                                       options.basis_cross_mode,
                                       options.aperture_seed_basis,
                                       vertex_mode);
  if (plan.free_previous) {
    // Reclaim: the forward basis is the seed now (one basis per cell).
    state.aperture_warm_basis.clear();
  }
  BackwardChainSeed out;
  out.seed_hold = select_backward_seed(
      plan,
      state.forward_basis,
      state.aperture_warm_basis,
      forward_warm_guard_allows_seed(state.backward_warm_guard));
  out.seed = out.seed_hold.get();
  out.capture = plan.capture_first ? &captured : nullptr;
  out.last = vertex_mode
          && (options.basis_cross_mode == BasisCrossMode::backward_to_forward
              || options.basis_cross_mode == BasisCrossMode::full_cross)
      ? &last_basis
      : nullptr;
  return out;
}

/// After the cell's apertures: keep the captured first-aperture basis and
/// record the chain start in the backward warm guard.  Returns true when
/// the guard armed a cold start for the cell's next iteration.
bool finish_backward_chain_seed(const SDDPOptions& options,
                                PhaseStateInfo& state,
                                const BackwardChainSeed& chain,
                                Basis& captured,
                                Basis& last_basis,
                                const ApertureChainStartTiming& timing)
{
  const auto pack = options.basis_pack_options();
  // The first-aperture basis is often the forward basis itself (same LP,
  // same vertex): share that payload instead of a second copy.
  if (chain.capture != nullptr && !captured.empty()) {
    state.aperture_warm_basis.store(
        std::move(captured), pack, &state.forward_basis);
  }
  // Only a captured last basis replaces the previous one (as the direct
  // write through `last` did before).
  if (chain.last != nullptr && !last_basis.empty()) {
    state.backward_basis.store(
        std::move(last_basis), pack, &state.forward_basis);
  }
  if (!timing.solved) {
    return false;
  }
  return backward_warm_guard_note(state.backward_warm_guard,
                                  timing.warm,
                                  timing.solve_s,
                                  options.backward_warm_fallback_ratio,
                                  state.forward_warm_guard.cold_solve_s);
}
}  // namespace

void SDDPMethod::stage_aperture_fcuts(SceneIndex scene_index,
                                      PhaseIndex phase_index,
                                      IterationIndex iteration_index,
                                      ApertureFeasibilityCuts fcuts)
{
  if (fcuts.cuts.empty()) {
    return;
  }
  auto& slot = m_pending_afcuts_[scene_index];
  for (auto& entry : fcuts.cuts) {
    slot.push_back(PendingApertureFcut {
        .scene_index = scene_index,
        .src_phase_index = previous(phase_index),
        .phase_index = phase_index,
        .iteration_index = iteration_index,
        .aperture_uid = entry.aperture_uid,
        .cut = std::move(entry.cut),
    });
  }
  m_afcuts_built_.fetch_add(static_cast<int>(fcuts.cuts.size()),
                            std::memory_order_relaxed);
}

std::size_t SDDPMethod::pending_aperture_fcut_count() const noexcept
{
  std::size_t n = 0;
  for (const auto& slot : m_pending_afcuts_) {
    n += slot.size();
  }
  return n;
}

int SDDPMethod::commit_pending_aperture_fcuts(
    std::optional<SceneIndex> only_scene)
{
  const auto num_scenes = planning_lp().simulation().scene_count();
  // Sharing is only safe when no other scene is solving: the async path
  // passes `only_scene` and installs on that scene alone.
  const bool share = m_options_.aperture_fcut_sharing && !only_scene;
  const auto ceps = m_options_.cut_coeff_eps;
  // A cut of scene s bounds the states feasible for s's aperture LP; it
  // holds for scene d only when d's aperture LP has the same feasible set
  // (same group of the start-up exchangeability check).
  const auto& fcut_groups = m_options_.aperture_fcut_share_groups;
  const auto same_fcut_group = [&fcut_groups](SceneIndex a, SceneIndex b)
  {
    return a == b || fcut_groups.empty()
        || (std::cmp_less(to_size(a), fcut_groups.size())
            && std::cmp_less(to_size(b), fcut_groups.size())
            && fcut_groups[to_size(a)] == fcut_groups[to_size(b)]);
  };

  // Per-destination (scene, phase s-1, iteration) counter → unique row
  // metadata for the eager duplicate-label detector, even when cuts from
  // several source scenes / apertures land on the same LP.
  std::map<std::tuple<SceneIndex, PhaseIndex, IterationIndex>, int> extra;

  int installed = 0;
  const auto install = [&](SceneIndex dest, const PendingApertureFcut& p)
  {
    auto cut = p.cut;
    sddp_afcut_tag.apply_to(cut);
    // The row's uid is the destination (prev) phase uid, never
    // unknown_uid (which CoinLpIO rejects as `sddp_afcut_-1_…`).
    cut.variable_uid = uid_of(p.src_phase_index);
    auto& n = extra[{dest, p.src_phase_index, p.iteration_index}];
    cut.context = make_iteration_context(uid_of(dest),
                                         uid_of(p.phase_index),
                                         gtopt::uid_of(p.iteration_index),
                                         sddp_afcut_extra_base + n++);
    auto& sys = planning_lp().system(dest, p.src_phase_index);
    sys.ensure_lp_built();
    // α stays untouched: a feasibility cut carries no future-cost bound
    // (add_cut_row only releases α for rows that reference it).
    const auto row = add_cut_row(planning_lp(),
                                 dest,
                                 p.src_phase_index,
                                 CutType::Feasibility,
                                 cut,
                                 ceps);
    store_cut(dest, p.src_phase_index, cut, CutType::Feasibility, row);
    ++installed;
  };

  for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
    if (only_scene.has_value() && *only_scene != scene_index) {
      continue;
    }
    const auto pending = std::exchange(m_pending_afcuts_[scene_index], {});
    for (const auto& p : pending) {
      // `feasibility_cut_reforward` installed the cut on its own scene
      // already: the commit only shares it.
      if (share) {
        for (const auto dest : iota_range<SceneIndex>(0, num_scenes)) {
          if (!(p.origin_installed && dest == p.scene_index)
              && same_fcut_group(p.scene_index, dest))
          {
            install(dest, p);
          }
        }
      } else if (!p.origin_installed) {
        install(scene_index, p);
      } else {
        continue;
      }
      SPDLOG_DEBUG(
          "SDDP Aperture [i{} s{} p{} a{}]: feasibility cut installed on "
          "p{}{}",
          gtopt::uid_of(p.iteration_index),
          uid_of(p.scene_index),
          uid_of(p.phase_index),
          p.aperture_uid,
          uid_of(p.src_phase_index),
          share ? " (all scenes)" : "");
    }
  }

  if (installed > 0) {
    m_afcuts_committed_.fetch_add(installed, std::memory_order_relaxed);
    if (m_options_.low_memory_mode != LowMemoryMode::off) {
      // Same per-cell release discipline as the backward pass: the next
      // forward pass reloads each cell (replaying the recorded cut row).
      for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
        if (only_scene.has_value() && *only_scene != scene_index) {
          continue;
        }
        for (const auto phase_index : iota_range<PhaseIndex>(
                 0, planning_lp().simulation().phase_count()))
        {
          planning_lp().system(scene_index, phase_index).release_backend();
        }
      }
    }
  }
  return installed;
}

// ── Aperture feasibility cuts with re-forward (PLP fasedual) ──────────────

int SDDPMethod::next_aperture_fcut_cycle(SceneIndex scene_index,
                                         PhaseIndex phase_index,
                                         IterationIndex iteration_index)
{
  // Outer vector sized in `initialize_solver` (never resized here: the
  // scenes' backward threads run concurrently); the row is this scene's.
  auto& row = m_afcut_cycles_[scene_index];
  const auto n_phases = planning_lp().simulation().phases().size();
  if (row.size() < n_phases) {
    row.resize(n_phases, std::pair {IterationIndex {}, 0});
  }
  auto& [iter, count] = row[to_size(phase_index)];
  if (iter != iteration_index) {
    // PLP resets `ArchContD` at the start of every iteration.
    iter = iteration_index;
    count = 0;
  }
  return count++;
}

bool SDDPMethod::install_aperture_fcuts_and_reforward(
    SceneIndex scene_index,
    PhaseIndex phase_index,
    IterationIndex iteration_index,
    ApertureFeasibilityCuts fcuts,
    bool full_window)
{
  const auto src_phase_index = previous(phase_index);
  const auto num_scenes = planning_lp().simulation().scene_count();
  const auto ceps = m_options_.cut_coeff_eps;
  // Copies for the other scenes, committed at the iteration boundary like
  // the staged cuts of `feasibility_cut` (installing on another scene now
  // would race with its own backward pass).
  const bool share = m_options_.aperture_fcut_sharing && num_scenes > 1;

  auto& seq = m_afcut_reforward_seq_[scene_index];

  // PLP AgrFact: the cut goes to stage t-1 of the same simulation, now.
  planning_lp().system(scene_index, src_phase_index).ensure_lp_built();
  int installed = 0;
  for (auto& entry : fcuts.cuts) {
    auto cut = entry.cut;
    sddp_afcut_tag.apply_to(cut);
    cut.variable_uid = uid_of(src_phase_index);
    cut.context = make_iteration_context(
        uid_of(scene_index),
        uid_of(phase_index),
        gtopt::uid_of(iteration_index),
        sddp_afcut_extra_base + sddp_afcut_reforward_extra_offset + seq++);
    // α untouched: a feasibility cut carries no future-cost bound.
    const auto row = add_cut_row(planning_lp(),
                                 scene_index,
                                 src_phase_index,
                                 CutType::Feasibility,
                                 cut,
                                 ceps);
    store_cut(scene_index, src_phase_index, cut, CutType::Feasibility, row);
    ++installed;
    if (m_fcut_log_.enabled()) {
      m_fcut_log_.write(std::format(
          "APERTURE_FCUT iter={} scene={} phase={} aperture={} dest_phase={}",
          gtopt::uid_of(iteration_index),
          uid_of(scene_index),
          uid_of(phase_index),
          entry.aperture_uid,
          uid_of(src_phase_index)));
    }
    if (share) {
      m_pending_afcuts_[scene_index].push_back(PendingApertureFcut {
          .scene_index = scene_index,
          .src_phase_index = src_phase_index,
          .phase_index = phase_index,
          .iteration_index = iteration_index,
          .aperture_uid = entry.aperture_uid,
          .cut = std::move(entry.cut),
          .origin_installed = true,
      });
    }
  }
  m_afcuts_built_.fetch_add(installed, std::memory_order_relaxed);
  m_afcuts_committed_.fetch_add(installed, std::memory_order_relaxed);

  // PLP fasedual: forward again from stage t-1, to t ("Fase dual
  // reducida") or to the horizon end.
  const auto last_phase =
      full_window ? planning_lp().simulation().last_phase_index() : phase_index;
  SPDLOG_INFO(
      "{}: {} aperture feasibility cut(s) installed on p{}; re-forward "
      "p{}..p{} ({})",
      sddp_log("Aperture",
               gtopt::uid_of(iteration_index),
               uid_of(scene_index),
               uid_of(phase_index)),
      installed,
      uid_of(src_phase_index),
      uid_of(src_phase_index),
      uid_of(last_phase),
      full_window ? "full" : "reduced");
  auto fwd = forward_pass(scene_index,
                          m_reforward_opts_,
                          iteration_index,
                          ForwardPhaseWindow {
                              .first = src_phase_index,
                              .last = last_phase,
                          });
  m_aperture_drops_.record_reforward(
      iteration_index, full_window, fwd.has_value());
  if (m_fcut_log_.enabled()) {
    m_fcut_log_.write(std::format(
        "APERTURE_REFORWARD iter={} scene={} phase={} window=p{}..p{} {} {}",
        gtopt::uid_of(iteration_index),
        uid_of(scene_index),
        uid_of(phase_index),
        uid_of(src_phase_index),
        uid_of(last_phase),
        full_window ? "full" : "reduced",
        fwd.has_value() ? "ok" : "failed"));
  }
  if (!fwd.has_value()) {
    SPDLOG_WARN(
        "{}: re-forward p{}..p{} after aperture feasibility cut(s) failed "
        "({}); the infeasible apertures of p{} are dropped and the expected "
        "cut renormalised",
        sddp_log("Aperture",
                 gtopt::uid_of(iteration_index),
                 uid_of(scene_index),
                 uid_of(phase_index)),
        uid_of(src_phase_index),
        uid_of(last_phase),
        fwd.error().message,
        uid_of(phase_index));
    return false;
  }
  return true;
}

void SDDPMethod::log_aperture_reforward_counts(SDDPIterationResult& ir,
                                               IterationIndex iteration_index,
                                               std::string_view pass)
{
  if (m_options_.aperture_infeasibility
      != ApertureInfeasibilityMode::feasibility_cut_reforward)
  {
    return;
  }
  const auto c = m_aperture_drops_.iteration_counts(iteration_index);
  ir.aperture_reforwards = c.reforwards;
  if (c.infeasible_solves() == 0 && c.reforwards == 0 && c.fcut_capped == 0) {
    return;
  }
  // One line per iteration, comparable with PLP's plpfact.log counts:
  // "Apert Infac" ↔ infeasible aperture solves, "Se agrego corte de
  // factibilidad" ↔ feasibility cuts, "Se resuelven infactibilidades" /
  // "Fase dual reducida" ↔ re-forwards, "Infactible superada con
  // holguras" / FactMXC ↔ skipped.
  SPDLOG_INFO(
      "SDDP {} [i{}]: aperture infeasibility (PLP fasedual): {} infeasible "
      "aperture solve(s), {} feasibility cut(s), {} re-forward(s) ({} "
      "reduced, {} full, {} failed), {} skipped (dropped + renormalised), {} "
      "cell(s) capped by fact_max_cycles",
      pass,
      gtopt::uid_of(iteration_index),
      c.infeasible_solves(),
      c.fcuts,
      c.reforwards,
      c.reforwards - c.reforwards_full,
      c.reforwards_full,
      c.reforward_failures,
      c.infeasible,
      c.fcut_capped);
}

auto SDDPMethod::backward_pass_aperture_phase_reforward(
    SceneIndex scene_index,
    PhaseIndex phase_index,
    int cut_offset,
    const ScenarioLP& base_scenario,
    std::span<const ScenarioLP> all_scenarios,
    std::span<const Aperture> aperture_defs,
    const SolverOptions& opts,
    IterationIndex iteration_index,
    const ApertureStepCall& call) -> std::expected<int, Error>
{
  const int max_cycles = std::max(0, m_options_.fact_max_cycles);
  const auto last_phase = planning_lp().simulation().last_phase_index();
  // PLP compares the 0-based iteration with DualFactIter; count from the
  // first iteration of this solve (each cascade level restarts).
  const bool full_window =
      iteration_relative(iteration_index, m_iteration_offset_)
      >= std::max(0, m_options_.aperture_fcut_reduced_iterations);
  int cuts_added = 0;
  bool force_drop = false;  // the last re-forward failed

  while (true) {
    // A stop request ends the re-forward cycle loop too (each cycle
    // re-solves phases s..T); same error as the per-phase check of
    // the caller.
    if (should_stop()) {
      return std::unexpected(Error {
          .code = ErrorCode::Cancelled,
          .message = std::format("{}: cancelled at phase {}",
                                 sddp_log("Aperture",
                                          gtopt::uid_of(iteration_index),
                                          uid_of(scene_index)),
                                 uid_of(phase_index)),
      });
    }
    // PLP `ICiclo + 1 > FactMXC`: solve number cycle+1 may still cut
    // while cycle < FactMXC.
    const int cycle =
        next_aperture_fcut_cycle(scene_index, phase_index, iteration_index);
    const bool capped = cycle >= max_cycles;
    if (cycle == max_cycles) {
      m_aperture_drops_.record_fcut_capped(iteration_index);
      SPDLOG_WARN(
          "{}: {} aperture solve cycle(s) in this iteration reached "
          "fact_max_cycles = {} (PLP FactMXC); infeasible apertures are now "
          "dropped and the expected cut renormalised",
          sddp_log("Aperture",
                   gtopt::uid_of(iteration_index),
                   uid_of(scene_index),
                   uid_of(phase_index)),
          cycle,
          max_cycles);
      if (m_fcut_log_.enabled()) {
        m_fcut_log_.write(
            std::format("APERTURE_CAPPED iter={} scene={} phase={} cycle={} "
                        "fact_max_cycles={}",
                        gtopt::uid_of(iteration_index),
                        uid_of(scene_index),
                        uid_of(phase_index),
                        cycle,
                        max_cycles));
      }
    }

    ApertureFeasibilityCuts pending;
    auto step_call = call;
    step_call.allow_fcuts = !capped && !force_drop;
    step_call.reforward_cuts = &pending;
    auto step = backward_pass_aperture_phase_step(scene_index,
                                                  phase_index,
                                                  cut_offset + cuts_added,
                                                  base_scenario,
                                                  all_scenarios,
                                                  aperture_defs,
                                                  opts,
                                                  iteration_index,
                                                  step_call);
    if (!step.has_value()) {
      return step;
    }
    cuts_added += *step;
    if (pending.cuts.empty()) {
      // Every aperture feasible (or dropped): the optimality cut of the
      // cell is installed — done.
      return cuts_added;
    }

    force_drop = !install_aperture_fcuts_and_reforward(scene_index,
                                                       phase_index,
                                                       iteration_index,
                                                       std::move(pending),
                                                       full_window);
    if (force_drop || !full_window) {
      continue;
    }
    // Full window (PLP `NEtapai = NEtapa`): the trial states of phases
    // s..T changed, so this scene's backward restarts at the last phase
    // and comes down to s again.  The extra optimality cuts of phases
    // > s stay on this scene (their cross-scene sharing step is past).
    for (const auto later :
         iota_range<PhaseIndex>(next(phase_index), next(last_phase))
             | std::views::reverse)
    {
      auto again =
          backward_pass_aperture_phase_reforward(scene_index,
                                                 later,
                                                 cut_offset + cuts_added,
                                                 base_scenario,
                                                 all_scenarios,
                                                 aperture_defs,
                                                 opts,
                                                 iteration_index,
                                                 call);
      if (!again.has_value()) {
        return again;
      }
      cuts_added += *again;
    }
  }
}

// ── Aperture per-phase implementation (shared by single-phase and full pass)

auto SDDPMethod::backward_pass_aperture_phase_impl(
    SceneIndex scene_index,
    PhaseIndex phase_index,
    int cut_offset,
    const ScenarioLP& base_scenario,
    std::span<const ScenarioLP> all_scenarios,
    std::span<const Aperture> aperture_defs,
    const SolverOptions& opts,
    IterationIndex iteration_index,
    SDDPWorkPool* exec_pool) -> std::expected<int, Error>
{
  const ApertureStepCall call {
      .exec_pool = exec_pool,
      .slot_release_pool = nullptr,
      .aperture_timeout = m_options_.aperture_timeout,
  };
  if (m_options_.aperture_infeasibility
      == ApertureInfeasibilityMode::feasibility_cut_reforward)
  {
    return backward_pass_aperture_phase_reforward(scene_index,
                                                  phase_index,
                                                  cut_offset,
                                                  base_scenario,
                                                  all_scenarios,
                                                  aperture_defs,
                                                  opts,
                                                  iteration_index,
                                                  call);
  }
  return backward_pass_aperture_phase_step(scene_index,
                                           phase_index,
                                           cut_offset,
                                           base_scenario,
                                           all_scenarios,
                                           aperture_defs,
                                           opts,
                                           iteration_index,
                                           call);
}

auto SDDPMethod::backward_pass_aperture_phase_step(
    SceneIndex scene_index,
    PhaseIndex phase_index,
    int cut_offset,
    const ScenarioLP& base_scenario,
    std::span<const ScenarioLP> all_scenarios,
    std::span<const Aperture> aperture_defs,
    const SolverOptions& opts,
    IterationIndex iteration_index,
    const ApertureStepCall& call) -> std::expected<int, Error>
{
  auto& phase_states = m_scene_phase_states_[scene_index];
  int cuts_added = 0;
  m_phase_grid_.record(gtopt::uid_of(iteration_index),
                       uid_of(scene_index),
                       uid_of(phase_index),
                       GridCell::Aperture);
  if (m_backward_phase_observer_) {
    m_backward_phase_observer_(scene_index, phase_index);
  }

  const auto src_phase_index = previous(phase_index);
  auto& src_sys = planning_lp().system(scene_index, src_phase_index);
  const auto& src_state = phase_states[src_phase_index];

  // Ensure the source-phase LP backend is live.  No-op when already
  // live; otherwise reloads from snapshot (snapshot/compress) or
  // re-flattens from collections (rebuild).
  src_sys.ensure_lp_built();

  auto& src_li = src_sys.linear_interface();
  const auto& plp = planning_lp().simulation().phases()[phase_index];

  auto& target_sys = planning_lp().system(scene_index, phase_index);

  // Choose the clone source for the aperture solves: the backward-pass
  // aperture system when one is configured for this cell, else the regular
  // forward system.  All clone/decompress/update bookkeeping below operates
  // on `clone_sys`; the cut still installs onto the forward source phase.
  auto* const ap_sys = planning_lp().aperture_system(scene_index, phase_index);
  auto& clone_sys = (ap_sys != nullptr) ? *ap_sys : target_sys;
  clone_sys.ensure_lp_built();

  // Populate the per-element XLP state (generation_cols, …) on the main
  // thread BEFORE dispatching aperture tasks: the per-aperture update loop
  // in sddp_aperture.cpp reads `sys.collections()` from every task
  // concurrently and would otherwise race on `m_collections_`.
  //
  // Remember whether the disposable wrappers were already resident: under
  // compress they are dropped after construction, and this rehydration is
  // only needed for the aperture solves below.  Leaving them resident
  // afterwards grew the process by one full collection set (~25 MB on the
  // 1728-cell y24 case) per backward cell visit until every cell held
  // one (~40 GB) — see `release_transient_aperture_collections`.
  const bool collections_were_resident =
      clone_sys.disposable_collections_resident();
  // `aperture_resident_collections` (default): the aperture-updatable
  // types never left, so only an evicted cell needs the rebuild.
  if (!clone_sys.aperture_collections_resident()) {
    clone_sys.rebuild_collections_if_needed();
  }
  // `aperture_resident_storage = compressed | disk`: the kept types'
  // index state comes back from its packed copy for this step.
  clone_sys.restore_aperture_state();

  // Hybrid cut links for the aperture path: `dependent_col` points into the
  // aperture clone (so reduced costs read the right column) while
  // `source_col` / `state_var` stay in the forward source phase (so the cut
  // installs onto the forward LP and uses the forward trial value).  Empty
  // for the forward path.
  std::vector<StateVarLink> aperture_cut_links;
  if (ap_sys != nullptr) {
    aperture_cut_links = make_aperture_cut_links(planning_lp().simulation(),
                                                 src_state.outgoing_links,
                                                 scene_index,
                                                 phase_index);
    // Fix the aperture LP's incoming-state columns to the forward trial
    // efin_{t-1} (lo==hi), exactly as the forward pass does on its own LP.
    propagate_trial_values(aperture_cut_links, clone_sys.linear_interface());
    // NOTE: volume-dependent coefficient refresh (seepage/production-factor)
    // on the reduced aperture model is a documented follow-up; this
    // milestone swaps the System network only.
  } else if (m_options_.backward_update_lp) {
    // Legacy (`backward_update_lp = true`): re-evaluate the volume-dependent
    // coefficients at the forward SOLUTION of this cell before the clones
    // are created.  NOT idempotent: the forward evaluated them before its
    // solve, so the apertures then solve an LP whose turbine efficiencies
    // differ from the forward LP's.  By default the clones inherit the
    // forward's coefficients (live backend + replay buffer, so `compress`
    // reconstructs them as well).
    update_lp_for_phase(scene_index, phase_index);
  }

  // Keep the flat LP decompressed while aperture tasks create clones.
  // The guard re-compresses on scope exit (level 2 only).
  const DecompressionGuard dcomp_guard(clone_sys.linear_interface());

  // NOTE: integer relaxation for Benders / SDDP subproblem validity is
  // performed PER aperture clone in `source/sddp_aperture.cpp` (one line
  // above `clone.resolve(aperture_opts)`).  Relaxing the target LP here
  // would also flip the master's commitment columns to continuous and
  // break the forward-pass MIP solve — see commit log.

  // Resolve the α column for the source phase once; it is passed into
  // aperture cut building and reused below for any fallback.  The
  // shared mode dispatch `find_source_alpha_state_var` picks markov →
  // `varphi_{m(S)}`, multicut → own `varphi_S`, single-α → offset-0
  // (see its header doc); `share_cuts_for_phase` then broadcasts the
  // cut onto the SAME source column in every destination scene-LP.
  const StateVariable* src_alpha_svar = find_source_alpha_state_var(
      planning_lp().simulation(), m_options_, scene_index, src_phase_index);
  const auto src_alpha_col = (src_alpha_svar != nullptr)
      ? src_alpha_svar->col()
      : ColIndex {unknown_index};

  // Extend `lp_debug` to aperture clones: pass the debug writer only
  // when the current (scene, phase) falls inside the configured
  // filter window AND `aperture` is selected by `lp_debug_passes`.
  // Aperture clones are then dumped via
  // `sddp_file::debug_aperture_lp_fmt` under `log_directory`.
  auto* const aperture_lp_debug =
      (m_options_.lp_debug
       && lp_debug_passes_includes(m_options_.lp_debug_passes,
                                   LpDebugPass::aperture)
       && in_lp_debug_range(uid_of(scene_index),
                            uid_of(phase_index),
                            m_options_.lp_debug_scene_min,
                            m_options_.lp_debug_scene_max,
                            m_options_.lp_debug_phase_min,
                            m_options_.lp_debug_phase_max))
      ? &m_lp_debug_writer_
      : nullptr;

  // Compute α_T floor from any boundary cuts loaded at the terminal
  // phase before aperture clones inherit the LP state.
  if (phase_index == planning_lp().simulation().last_phase_index()) {
    apply_terminal_alpha_floor(planning_lp(), scene_index);
  }

  // Apply per-level `num_apertures` sub-selection to the per-phase list.
  // Composes with `aperture_defs` (resolved upstream from any
  // `opts.apertures` whitelist): selection happens first on
  // `Phase::apertures`, then `build_effective_apertures` resolves each
  // surviving UID against the (possibly whitelisted) aperture pool.
  // `aperture_solve_order` then orders the picked UIDs for the warm chain
  // (default `reverse`: driest → wettest).  Both walk the phase's wetness
  // index (`PlanningLP::install_aperture_wet_orders`, `aperture_order =
  // auto`; identity for `given`): the warm chain is a MONOTONE sweep of
  // the wetness order, so consecutive apertures differ by the smallest
  // inflow step and each dual-simplex re-solve starts from a nearby
  // basis.  `partition_apertures` cuts this list into CONTIGUOUS chunks,
  // so a parallel split keeps every chunk a warm chain along the index.
  // `Phase::aperture_probabilities` (when given) follows its entries
  // through the selection and the order.
  const auto selected_phase_list =
      ordered_phase_aperture_list(plp.apertures(),
                                  plp.aperture_probabilities(),
                                  m_options_.num_apertures,
                                  m_options_.aperture_selection_mode,
                                  m_options_.aperture_solve_order,
                                  aperture_defs,
                                  m_options_.aperture_quantile,
                                  plp.aperture_wet_order(),
                                  plp.aperture_wet_energy());
  const auto& selected_phase_apertures = selected_phase_list.uids;

  // First-aperture basis seed (`backward_seed_source`,
  // sddp_backward_seed.hpp): the cell's forward basis of this iteration
  // (forward_to_backward / full_cross under `auto`; not captured again, the
  // forward pass owns it, and a stale `aperture_warm_basis` is freed), or
  // the previous iteration's first-aperture basis (`aperture_seed_basis`
  // under `auto`; captured back into `aperture_warm_basis`), unless the
  // backward warm guard sends the cell to a cold start.  Only with a vertex
  // (basis-capable) aperture mode — every mode except reduced_cost.
  // Backward → forward: the chain's last optimal basis already prices this
  // iteration's cuts on α — the seed for next iteration's forward solve of
  // this cell (see SDDPForwardPass).
  Basis captured_basis;
  Basis last_basis;
  const auto chain_seed = resolve_backward_chain_seed(
      m_options_, phase_states[phase_index], captured_basis, last_basis);
  ApertureChainStartTiming chain_start;

  // collect elastic feasibility cuts for proven-infeasible
  // apertures: staged below and committed at the iteration boundary
  // (`feasibility_cut`), or handed back to the re-forward loop
  // (`feasibility_cut_reforward`, which cuts from the first
  // infeasibility: `aperture_fcut_after_drops` does not apply).
  const bool reforward = call.reforward_cuts != nullptr;
  const bool want_fcuts = call.allow_fcuts
      && builds_aperture_fcuts(m_options_.aperture_infeasibility);
  ApertureFeasibilityCuts fcuts {
      .elastic_penalty = aperture_fcut_penalty(plp, m_options_.elastic_penalty),
      .after_drops = reforward ? 0 : m_options_.aperture_fcut_after_drops,
      .reforward = reforward,
      .relax_eps = m_options_.aperture_fcut_eps,
      .relax_same_tol = m_options_.aperture_fcut_repeat_tol,
      .relax_max_repeats = m_options_.aperture_fcut_max_repeats,
      .elastic_energy_alpha = m_options_.elastic_energy_alpha,
      .elastic_base_cost = m_options_.elastic_base_cost,
      .elastic_second_pass =
          elastic_second_pass_algorithm(m_options_.elastic_second_pass),
      .tolerance_roundoff_factor = m_options_.forward_roundoff_factor,
      .tolerance_factor = m_options_.forward_tolerance_factor,
  };
  ApertureDropCutPolicy drop_cut {
      .weighting = m_options_.aperture_drop_weighting,
      .lower_bound = aperture_drop_floor(src_phase_index),
      .cut_with_feasibility_cuts =
          m_options_.aperture_fcut_cell_cut == ApertureFcutCellCut::lower_bound,
      .failure_value = m_options_.aperture_failure_value,
      // `wettest`: wetness ranks come from the phase's list as written
      // (wettest → driest), never from the solve order above.
      .wetness_order = plp.apertures(),
      .wet_order = plp.aperture_wet_order(),
      .elastic_value_penalty =
          aperture_fcut_penalty(plp, m_options_.elastic_penalty),
      .elastic_energy_alpha = m_options_.elastic_energy_alpha,
      .elastic_base_cost = m_options_.elastic_base_cost,
      .elastic_second_pass =
          elastic_second_pass_algorithm(m_options_.elastic_second_pass),
      .target_alpha_pinned = target_future_cost_pinned(
          scene_index,
          phase_index,
          clone_sys,
          ap_sys != nullptr ? SystemKind::aperture : SystemKind::forward),
  };

  const auto failure_hooks = make_aperture_failure_hooks(
      scene_index,
      phase_index,
      iteration_index,
      phase_states[phase_index].aperture_barrier_ref_s,
      phase_states[phase_index].aperture_warm_timeouts);

  // `risk_measure = cvar` (experimental): nested mean-CVaR weights.
  const NestedCvarSpec nested_cvar_spec {
      .alpha = m_options_.cvar_alpha,
      .weight = m_options_.cvar_weight,
  };
  auto expected_cut = solve_apertures_for_phase(
      scene_index,
      phase_index,
      src_state,
      src_alpha_col,
      base_scenario,
      all_scenarios,
      aperture_defs,
      selected_phase_apertures,
      cut_offset,
      clone_sys,
      plp,
      opts,
      m_label_maker_,
      m_options_.log_directory,
      uid_of(scene_index),
      uid_of(phase_index),
      make_aperture_submit_fn(phase_index, iteration_index, call.exec_pool),
      call.aperture_timeout,
      m_options_.save_aperture_lp,
      aperture_data_cache(),
      iteration_index,
      m_options_.cut_coeff_eps,
      aperture_lp_debug,
      m_options_.aperture_use_manual_clone,
      m_aperture_chunk_.chunk_size,
      call.slot_release_pool,
      aperture_cut_links,
      m_options_.aperture_solve_mode,
      chain_seed.seed,
      chain_seed.capture,
      m_options_.aperture_screen_count,
      chain_seed.last,
      &m_aperture_drops_,
      want_fcuts ? &fcuts : nullptr,
      m_options_.aperture_warm_presolve,
      &drop_cut,
      &failure_hooks,
      m_options_.dependent_hydrology_mode != DependentHydrologyMode::off,
      m_options_.aperture_dedup ? &m_aperture_dedup_ : nullptr,
      selected_phase_list.probabilities,
      m_options_.risk_averse() ? &nested_cvar_spec : nullptr,
      &chain_start);

  if (finish_backward_chain_seed(m_options_,
                                 phase_states[phase_index],
                                 chain_seed,
                                 captured_basis,
                                 last_basis,
                                 chain_start))
  {
    m_backward_warm_guard_trips_.fetch_add(1, std::memory_order_relaxed);
  }

  // NUMERICAL_ACCEPT apertures (iteration summary counter).
  m_aperture_numerical_accepts_.fetch_add(fcuts.numerical_accepts,
                                          std::memory_order_relaxed);
  // `aperture_fcut_cell_cut = lower_bound` returns the
  // probability-preserving optimality cut next to the feasibility cuts:
  // both are installed.  Without it (nullopt) the L-shaped rule holds.
  const bool fcuts_only = !fcuts.cuts.empty() && !expected_cut.has_value();
  if (!fcuts.cuts.empty()) {
    if (call.reforward_cuts != nullptr) {
      *call.reforward_cuts = std::move(fcuts);
    } else {
      stage_aperture_fcuts(
          scene_index, phase_index, iteration_index, std::move(fcuts));
    }
  }
  // No optimality cut (and no Benders fallback cut) for this cell in
  // this iteration when it contributes feasibility cuts only (L-shaped
  // rule) or `aperture_drop_weighting` could form no valid expected cut.
  // Nor when the target's α is still pinned at 0 without a proof that
  // the future cost is >= 0: the apertures valued the future at 0, so
  // the cut could over-estimate (its feasibility cuts stay valid).
  if (!fcuts_only && !drop_cut.skipped() && drop_cut.target_alpha_pinned) {
    note_pinned_alpha_cut_skip(iteration_index, scene_index, phase_index);
  } else if (!fcuts_only && !drop_cut.skipped()) {
    const auto& target_state = phase_states[phase_index];
    cuts_added += install_aperture_backward_cut(scene_index,
                                                src_phase_index,
                                                phase_index,
                                                cut_offset,
                                                iteration_index,
                                                src_alpha_col,
                                                src_state,
                                                target_state,
                                                std::move(expected_cut),
                                                src_li,
                                                opts);
  }

  // ── Per-cell release: drop target_sys's backend now ──
  //
  // Aperture clones constructed inside `solve_apertures_for_phase`
  // are destroyed when the per-aperture task lambdas return (the
  // `LinearInterface` clones own their backends and free them on
  // scope exit).  After `install_aperture_backward_cut` returns the
  // aggregated cut has been added to `src_li = (scene, src_phase)`,
  // a different cell.  `target_sys = (scene, phase_index)` is the
  // last touch this loop iteration and is **not visited again** in
  // the remainder of this backward pass:
  //  - The next loop iteration uses `phase_index − 1`, with
  //    `target = (s, phase_index − 1)` and `src = (s, phase_index − 2)`.
  //  - `(s, phase_index)` would only be touched again if the loop
  //    revisited a higher phase, which it does not (the loop is a
  //    one-shot reverse pass from `N−1` down to `1`).
  // The cell is reloaded from snapshot at the next SDDP iteration's
  // forward pass — that is the natural reconstruction point.
  //
  // Phase 0 is never a target (the loop stops at `phase_index = 1`)
  // and is released separately in `run_backward_pass_synchronized`
  // after `share_cuts_for_phase` writes the last batch of peer
  // cuts to it.
  //
  // No-op when `low_memory_mode == off`; idempotent across repeat
  // calls (`linear_interface.cpp:144` early-return on
  // `m_backend_released_`).
  if (m_options_.low_memory_mode != LowMemoryMode::off) {
    clone_sys.release_backend();
    // `share_cell_scales` (no-op when off): the apertures are done and
    // their clones destroyed (a clone holds its own references anyway),
    // and only this scene's task touches `clone_sys`.
    clone_sys.linear_interface().park_released_cell();
    release_transient_aperture_collections(clone_sys,
                                           collections_were_resident);
  }
  // Packed aperture state: free the restored maps again.
  clone_sys.release_aperture_state();

  return cuts_added;
}

// ── Per-phase aperture backward pass step ───────────────────────────────────

auto SDDPMethod::backward_pass_with_apertures_single_phase(
    SceneIndex scene_index,
    PhaseIndex phase_index,
    int cut_offset,
    const SolverOptions& opts,
    IterationIndex iteration_index,
    SDDPWorkPool* exec_pool) -> std::expected<int, Error>
{
  const auto& simulation = planning_lp().simulation();
  const auto& all_scenarios = simulation.scenarios();
  const auto& aperture_defs = simulation.apertures();
  const auto& scene_lp = simulation.scenes()[scene_index];
  const auto& scene_scenarios = scene_lp.scenarios();

  if (scene_scenarios.empty()) {
    return backward_pass_single_phase(
        scene_index, phase_index, cut_offset, opts, iteration_index);
  }

  Array<Aperture> owned;
  const auto effective = resolve_effective_apertures(
      aperture_defs,
      all_scenarios,
      m_options_.apertures,
      owned,
      std::string(sddp_log(
          "Aperture", gtopt::uid_of(iteration_index), uid_of(scene_index))));
  if (!effective.has_value()) {
    return backward_pass_single_phase(
        scene_index, phase_index, cut_offset, opts, iteration_index);
  }

  return backward_pass_aperture_phase_impl(scene_index,
                                           phase_index,
                                           cut_offset,
                                           scene_scenarios.front(),
                                           all_scenarios,
                                           *effective,
                                           opts,
                                           iteration_index,
                                           exec_pool);
}

// ── Aperture backward pass ──────────────────────────────────────────────────

auto SDDPMethod::backward_pass_with_apertures(SceneIndex scene_index,
                                              const SolverOptions& opts,
                                              IterationIndex iteration_index,
                                              SDDPWorkPool* exec_pool)
    -> std::expected<int, Error>
{
  const auto& simulation = planning_lp().simulation();
  const auto& all_scenarios = simulation.scenarios();
  const auto& aperture_defs = simulation.apertures();

  Array<Aperture> owned;
  const auto effective = resolve_effective_apertures(
      aperture_defs,
      all_scenarios,
      m_options_.apertures,
      owned,
      std::string(sddp_log(
          "Aperture", gtopt::uid_of(iteration_index), uid_of(scene_index))));
  if (!effective.has_value()) {
    return backward_pass(scene_index, opts, iteration_index);
  }
  const auto effective_defs = *effective;

  // ── Common aperture backward loop ─────────────────────────────────────
  const auto& phases = simulation.phases();
  const auto num_phases = static_cast<Index>(phases.size());
  auto& phase_states = m_scene_phase_states_[scene_index];
  int total_cuts = 0;
  [[maybe_unused]] const auto bwd_tid = std::this_thread::get_id();

  SPDLOG_INFO(
      "{}: backward starting ({} phases) [thread {}]",
      sddp_log("Aperture", gtopt::uid_of(iteration_index), uid_of(scene_index)),
      num_phases - 1,
      std::hash<std::thread::id> {}(bwd_tid) % 10000);

  const auto& scene_lp = simulation.scenes()[scene_index];
  const auto& scene_scenarios = scene_lp.scenarios();
  if (scene_scenarios.empty()) {
    return backward_pass(scene_index, opts, iteration_index);
  }
  const auto& base_scenario = scene_scenarios.front();

  // `feasibility_cut_reforward` (PLP fasedual): every cell goes through
  // the re-forward loop, which solves, cuts, re-forwards and re-solves
  // (and may restart this scene's backward from the last phase).
  if (m_options_.aperture_infeasibility
      == ApertureInfeasibilityMode::feasibility_cut_reforward)
  {
    const ApertureStepCall call {
        .exec_pool = exec_pool,
        .slot_release_pool = exec_pool,
        .aperture_timeout = m_options_.aperture_timeout,
    };
    for (const auto phase_index :
         iota_range<PhaseIndex>(1, num_phases) | std::views::reverse)
    {
      if (should_stop()) {
        return std::unexpected(Error {
            .code = ErrorCode::Cancelled,
            .message = std::format("{}: cancelled at phase {}",
                                   sddp_log("Aperture",
                                            gtopt::uid_of(iteration_index),
                                            uid_of(scene_index)),
                                   uid_of(phase_index)),
        });
      }
      auto step = backward_pass_aperture_phase_reforward(scene_index,
                                                         phase_index,
                                                         total_cuts,
                                                         base_scenario,
                                                         all_scenarios,
                                                         effective_defs,
                                                         opts,
                                                         iteration_index,
                                                         call);
      if (!step.has_value()) {
        return step;
      }
      total_cuts += *step;
    }
    if (m_options_.low_memory_mode != LowMemoryMode::off) {
      auto& first_sys = planning_lp().system(scene_index, first_phase_index());
      first_sys.release_backend();
      first_sys.linear_interface().park_released_cell();
    }
    return total_cuts;
  }

  // Collect phases where all apertures were infeasible for a summary
  std::vector<PhaseUid> infeasible_phases;

  for (const auto phase_index :
       iota_range<PhaseIndex>(1, num_phases) | std::views::reverse)
  {
    if (should_stop()) {
      return std::unexpected(Error {
          .code = ErrorCode::Cancelled,
          .message = std::format("{}: cancelled at phase {}",
                                 sddp_log("Aperture",
                                          gtopt::uid_of(iteration_index),
                                          uid_of(scene_index)),
                                 uid_of(phase_index)),
      });
    }

    if (m_backward_phase_observer_) {
      m_backward_phase_observer_(scene_index, phase_index);
    }

    const auto src_phase_index = previous(phase_index);
    auto& src_sys = planning_lp().system(scene_index, src_phase_index);

    const auto& src_state = phase_states[src_phase_index];

    // Ensure the source-phase LP backend is live; no-op when already
    // loaded, otherwise reload (snapshot/compress) or re-flatten
    // (rebuild).
    src_sys.ensure_lp_built();

    auto& src_li = src_sys.linear_interface();
    const auto& plp = phases[phase_index];

    // Forward-pass summary for the target phase.
    const auto& target_state = phase_states[phase_index];

    auto& target_sys = planning_lp().system(scene_index, phase_index);

    // Clone source: the aperture system when configured for this cell, else
    // the forward system (mirrors `backward_pass_aperture_phase_impl`).
    auto* const ap_sys =
        planning_lp().aperture_system(scene_index, phase_index);
    auto& clone_sys = (ap_sys != nullptr) ? *ap_sys : target_sys;
    clone_sys.ensure_lp_built();
    // Single-threaded XLP-state rebuild before aperture tasks are
    // dispatched (same rationale as in
    // `backward_pass_aperture_phase_impl`).
    const bool collections_were_resident =
        clone_sys.disposable_collections_resident();
    if (!clone_sys.aperture_collections_resident()) {
      clone_sys.rebuild_collections_if_needed();
    }
    clone_sys.restore_aperture_state();

    // Hybrid cut links + incoming-state fix for the aperture path; forward
    // path re-applies volume-dependent coefficient updates (see the matching
    // block in `backward_pass_aperture_phase_impl` for full rationale).
    std::vector<StateVarLink> aperture_cut_links;
    if (ap_sys != nullptr) {
      aperture_cut_links = make_aperture_cut_links(planning_lp().simulation(),
                                                   src_state.outgoing_links,
                                                   scene_index,
                                                   phase_index);
      propagate_trial_values(aperture_cut_links, clone_sys.linear_interface());
    } else if (m_options_.backward_update_lp) {
      update_lp_for_phase(scene_index, phase_index);
    }

    // Keep the flat LP decompressed while aperture tasks create clones.
    const DecompressionGuard dcomp_guard(clone_sys.linear_interface());

    // Resolve α column for the source phase once per iteration via the
    // shared mode dispatch (markov → `varphi_{m(S)}`, multicut → own
    // `varphi_S`, single-α → offset-0; see the loop-variant above for
    // the full rationale).
    const StateVariable* src_alpha_svar = find_source_alpha_state_var(
        planning_lp().simulation(), m_options_, scene_index, src_phase_index);
    const auto src_alpha_col = (src_alpha_svar != nullptr)
        ? src_alpha_svar->col()
        : ColIndex {unknown_index};

    // Extend `lp_debug` to aperture clones (see the loop-variant above).
    auto* const aperture_lp_debug =
        (m_options_.lp_debug
         && lp_debug_passes_includes(m_options_.lp_debug_passes,
                                     LpDebugPass::aperture)
         && in_lp_debug_range(uid_of(scene_index),
                              uid_of(phase_index),
                              m_options_.lp_debug_scene_min,
                              m_options_.lp_debug_scene_max,
                              m_options_.lp_debug_phase_min,
                              m_options_.lp_debug_phase_max))
        ? &m_lp_debug_writer_
        : nullptr;

    // Compute α_T floor from any boundary cuts loaded at the terminal
    // phase before aperture clones inherit the LP state.
    if (phase_index == planning_lp().simulation().last_phase_index()) {
      apply_terminal_alpha_floor(planning_lp(), scene_index);
    }

    const auto selected_phase_list_async =
        ordered_phase_aperture_list(plp.apertures(),
                                    plp.aperture_probabilities(),
                                    m_options_.num_apertures,
                                    m_options_.aperture_selection_mode,
                                    m_options_.aperture_solve_order,
                                    effective_defs,
                                    m_options_.aperture_quantile,
                                    plp.aperture_wet_order(),
                                    plp.aperture_wet_energy());
    const auto& selected_phase_apertures_async = selected_phase_list_async.uids;

    // First-aperture basis seed (same rule as the sync path in
    // `backward_pass_aperture_phase_impl`, `backward_seed_source`).
    Basis captured_basis;
    Basis last_basis;
    const auto chain_seed = resolve_backward_chain_seed(
        m_options_, phase_states[phase_index], captured_basis, last_basis);
    ApertureChainStartTiming chain_start;

    const bool want_fcuts = m_options_.aperture_infeasibility
        == ApertureInfeasibilityMode::feasibility_cut;
    ApertureFeasibilityCuts fcuts {
        .elastic_penalty =
            aperture_fcut_penalty(plp, m_options_.elastic_penalty),
        .after_drops = m_options_.aperture_fcut_after_drops,
        .relax_eps = m_options_.aperture_fcut_eps,
        .relax_same_tol = m_options_.aperture_fcut_repeat_tol,
        .relax_max_repeats = m_options_.aperture_fcut_max_repeats,
        .elastic_energy_alpha = m_options_.elastic_energy_alpha,
        .elastic_base_cost = m_options_.elastic_base_cost,
        .elastic_second_pass =
            elastic_second_pass_algorithm(m_options_.elastic_second_pass),
        .tolerance_roundoff_factor = m_options_.forward_roundoff_factor,
        .tolerance_factor = m_options_.forward_tolerance_factor,
    };
    ApertureDropCutPolicy drop_cut {
        .weighting = m_options_.aperture_drop_weighting,
        .lower_bound = aperture_drop_floor(src_phase_index),
        .cut_with_feasibility_cuts = m_options_.aperture_fcut_cell_cut
            == ApertureFcutCellCut::lower_bound,
        .failure_value = m_options_.aperture_failure_value,
        .wetness_order = plp.apertures(),
        .wet_order = plp.aperture_wet_order(),
        .elastic_value_penalty =
            aperture_fcut_penalty(plp, m_options_.elastic_penalty),
        .elastic_energy_alpha = m_options_.elastic_energy_alpha,
        .elastic_base_cost = m_options_.elastic_base_cost,
        .elastic_second_pass =
            elastic_second_pass_algorithm(m_options_.elastic_second_pass),
        .target_alpha_pinned = target_future_cost_pinned(
            scene_index,
            phase_index,
            clone_sys,
            ap_sys != nullptr ? SystemKind::aperture : SystemKind::forward),
    };

    const auto failure_hooks = make_aperture_failure_hooks(
        scene_index,
        phase_index,
        iteration_index,
        phase_states[phase_index].aperture_barrier_ref_s,
        phase_states[phase_index].aperture_warm_timeouts);
    // `risk_measure = cvar` (experimental): nested mean-CVaR weights.
    const NestedCvarSpec nested_cvar_spec {
        .alpha = m_options_.cvar_alpha,
        .weight = m_options_.cvar_weight,
    };
    auto expected_cut = solve_apertures_for_phase(
        scene_index,
        phase_index,
        src_state,
        src_alpha_col,
        base_scenario,
        all_scenarios,
        effective_defs,
        selected_phase_apertures_async,
        total_cuts,
        clone_sys,
        plp,
        opts,
        m_label_maker_,
        m_options_.log_directory,
        uid_of(scene_index),
        uid_of(phase_index),
        make_aperture_submit_fn(phase_index, iteration_index, exec_pool),
        // The per-aperture time limit (default 30 s); 0.0 here used to
        // disable it on this, the default (cut_sharing = none), path.
        m_options_.aperture_timeout,
        m_options_.save_aperture_lp,
        aperture_data_cache(),
        iteration_index,
        m_options_.cut_coeff_eps,
        aperture_lp_debug,
        m_options_.aperture_use_manual_clone,
        m_aperture_chunk_.chunk_size,
        exec_pool,
        aperture_cut_links,
        m_options_.aperture_solve_mode,
        chain_seed.seed,
        chain_seed.capture,
        m_options_.aperture_screen_count,
        chain_seed.last,
        &m_aperture_drops_,
        want_fcuts ? &fcuts : nullptr,
        m_options_.aperture_warm_presolve,
        &drop_cut,
        &failure_hooks,
        m_options_.dependent_hydrology_mode != DependentHydrologyMode::off,
        m_options_.aperture_dedup ? &m_aperture_dedup_ : nullptr,
        selected_phase_list_async.probabilities,
        m_options_.risk_averse() ? &nested_cvar_spec : nullptr,
        &chain_start);

    if (finish_backward_chain_seed(m_options_,
                                   phase_states[phase_index],
                                   chain_seed,
                                   captured_basis,
                                   last_basis,
                                   chain_start))
    {
      m_backward_warm_guard_trips_.fetch_add(1, std::memory_order_relaxed);
    }

    m_aperture_numerical_accepts_.fetch_add(fcuts.numerical_accepts,
                                            std::memory_order_relaxed);
    // `aperture_fcut_cell_cut = lower_bound`: the probability-preserving
    // optimality cut next to the feasibility cuts; both are installed.
    const bool fcuts_only = !fcuts.cuts.empty() && !expected_cut.has_value();
    if (!fcuts.cuts.empty()) {
      stage_aperture_fcuts(
          scene_index, phase_index, iteration_index, std::move(fcuts));
    }
    // Feasibility cuts only (L-shaped rule) or no valid expected cut
    // (`aperture_drop_weighting`): no optimality cut, no Benders fallback.
    // A target α still pinned without a proof: no cut either (see the
    // synchronized step).
    if (!fcuts_only && !drop_cut.skipped() && drop_cut.target_alpha_pinned) {
      note_pinned_alpha_cut_skip(iteration_index, scene_index, phase_index);
    } else if (!fcuts_only && !drop_cut.skipped()) {
      if (!expected_cut.has_value()) {
        infeasible_phases.push_back(uid_of(phase_index));
      }

      total_cuts += install_aperture_backward_cut(scene_index,
                                                  src_phase_index,
                                                  phase_index,
                                                  total_cuts,
                                                  iteration_index,
                                                  src_alpha_col,
                                                  src_state,
                                                  target_state,
                                                  std::move(expected_cut),
                                                  src_li,
                                                  opts);
    }

    // ── Per-cell release: drop target_sys's backend now ──
    // Same rationale as `backward_pass_aperture_phase_impl` (sync path
    // counterpart): apertures done, clones already destroyed, cut
    // installed on `src_li` (different cell), `target_sys` not
    // touched again in this scene's backward pass.
    if (m_options_.low_memory_mode != LowMemoryMode::off) {
      clone_sys.release_backend();
      // `share_cell_scales` (no-op when off); see the sync counterpart.
      clone_sys.linear_interface().park_released_cell();
      release_transient_aperture_collections(clone_sys,
                                             collections_were_resident);
    }
    clone_sys.release_aperture_state();
  }

  // ── Per-cell release: phase 0 src cell ──
  // The loop terminates at `phase_index = 1`, so phase 0 is never a
  // target.  Its last touch is the resolve at the end of
  // `install_aperture_backward_cut` for `phase_index = 1`.  Release
  // it here so the bulk-loop safety net at the end of the iteration
  // has nothing left to do (under cut_sharing == none — the only
  // mode that reaches this non-synchronized loop).
  if (m_options_.low_memory_mode != LowMemoryMode::off) {
    auto& first_sys = planning_lp().system(scene_index, first_phase_index());
    first_sys.release_backend();
    // `share_cell_scales` (no-op when off).
    first_sys.linear_interface().park_released_cell();
  }

  // Log a single summary for all phases with infeasible apertures
  if (!infeasible_phases.empty()) {
    SPDLOG_WARN(
        "{}: all apertures infeasible at {} phase(s) [{}], "
        "used Benders fallback cuts",
        sddp_log(
            "Aperture", gtopt::uid_of(iteration_index), uid_of(scene_index)),
        infeasible_phases.size(),
        aperture_join_values(infeasible_phases));
  }

  return total_cuts;
}

}  // namespace gtopt
