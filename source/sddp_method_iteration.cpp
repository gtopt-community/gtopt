/**
 * @file      sddp_method_iteration.cpp
 * @brief     SDDPMethod per-iteration coordination + diagnostics
 * @date      2026-04-28
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Sibling translation unit of ``sddp_method.cpp``; carries a
 * focused subset of ``SDDPMethod``'s member functions to keep
 * each TU under ~700 LoC.  Split landed in commit referenced by
 * Phase B of the gtopt-hygiene refactor.  See
 * ``include/gtopt/sddp_method.hpp`` for the class declaration
 * and ``source/sddp_method.cpp`` for the constructor / solver
 * lifecycle helpers.
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <expected>
#include <filesystem>
#include <format>
#include <future>
#include <map>
#include <memory>
#include <numeric>
#include <ranges>
#include <set>
#include <span>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtopt/as_label.hpp>
#include <gtopt/builtin_defaults.hpp>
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
#include <gtopt/sddp_backward_seed.hpp>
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

namespace
{
// Per-scene futures are held in plain (non-template) structs, not as
// `std::future<std::expected<T, Error>>` vector elements directly:
// libc++ 22 relocates vector elements under a guard that compares
// `reverse_iterator<element*>`s, and ADL through the element's template
// arguments finds `expected`'s heterogeneous `operator==`, whose
// constraint then depends on itself (hard error).  A non-template
// wrapper has no template arguments to drag `expected` into ADL.
struct BackwardSceneFuture
{
  std::future<std::expected<int, Error>> fut;
};

struct BackwardPhaseFuture
{
  SceneIndex scene_index;
  std::future<std::expected<int, Error>> fut;
};
}  // namespace

void SDDPMethod::update_max_kappa(SceneIndex scene_index,
                                  PhaseIndex phase_index,
                                  const LinearInterface& li,
                                  IterationIndex iteration_index)
{
  if (!m_kappa_enabled_) {
    return;  // kappa_mode = off: never queried, never logged
  }
  const auto kappa_opt = li.get_kappa();

  // No value means the backend doesn't support the query (e.g. MindOpt)
  // or the native query failed (e.g. no basis after barrier w/o
  // crossover).  In that case leave the grid cell untouched: the
  // internal -1.0 "unset" storage sentinel is fine, and no downstream
  // consumer sees it because gtopt_lp_runner guards with `> 0.0`.
  if (!kappa_opt.has_value()) {
    return;
  }
  const double kappa = *kappa_opt;

  // Running max + this iteration's max: the per-iter log clause shows
  // "kappa observed *this iter*" instead of re-displaying the
  // historical max every iteration (the CPLEX barrier-no-crossover case
  // where only the LP-construction probe ever returned a value).
  record_kappa(scene_index, phase_index, iteration_index, kappa);

  const auto& sim = planning_lp().planning().simulation;
  const auto mode = sim.kappa_warning.value_or(
      DefaultRef<KappaWarningMode> {"simulation", "kappa-warning"});
  if (mode == KappaWarningMode::none) {
    return;
  }

  const double threshold = sim.kappa_threshold.value_or(
      DefaultRef<double> {"simulation", "kappa-threshold"});
  if (kappa <= threshold) {
    return;
  }

  SPDLOG_WARN("SDDP Kappa [i{} s{} p{}]: high kappa {:.2e} (threshold {:.2e})",
              gtopt::uid_of(iteration_index),
              uid_of(scene_index),
              uid_of(phase_index),
              kappa,
              threshold);

  const bool should_save_lp =
      (mode == KappaWarningMode::save_lp || mode == KappaWarningMode::diagnose);
  if (should_save_lp && !m_options_.log_directory.empty()) {
    std::error_code dir_ec;  // failure → write_lp reports it below
    sandbox_create_directories(m_options_.log_directory, dir_ec);
    const auto stem = (std::filesystem::path(m_options_.log_directory)
                       / as_label("kappa",
                                  uid_of(scene_index),
                                  uid_of(phase_index),
                                  iteration_index))
                          .string();
    if (auto r = li.write_lp(stem)) {
      SPDLOG_WARN("Saved high-kappa LP to {}", *r);
    } else {
      SPDLOG_WARN("{}", r.error().message);
    }
  }

  if (mode == KappaWarningMode::diagnose) {
    diagnose_kappa(scene_index, phase_index, li, iteration_index);
  }
}

void SDDPMethod::diagnose_kappa(SceneIndex scene_index,
                                PhaseIndex phase_index,
                                const LinearInterface& li,
                                IterationIndex iteration_index)
{
  const auto prefix = sddp_log("Kappa",
                               gtopt::uid_of(iteration_index),
                               uid_of(scene_index),
                               uid_of(phase_index));

  // Collect cut rows for this (scene, phase) from the cut store
  const auto& scene_cuts = m_cut_store_.scene_cuts();
  const auto phase_uid_val = uid_of(phase_index);

  std::vector<RowDiagnostics> cut_diags;

  // Check per-scene cuts
  if (scene_index < std::ssize(scene_cuts)) {
    for (const auto& cut : scene_cuts[scene_index]) {
      if (cut.phase_uid != phase_uid_val) {
        continue;
      }
      cut_diags.push_back(li.diagnose_row(cut.row));
    }
  }

  // Also check other scenes' cuts for the same (phase) — under
  // CutSharingMode::multicut, cuts from other scenes are also present
  // on this scene's LP row span (broadcast onto their own varphi_s).
  // Walk every scene's vector, dedup by row index.
  for (auto&& [other_si, other_cuts] :
       enumerate<SceneIndex>(m_cut_store_.scene_cuts()))
  {
    if (other_si == scene_index) {
      continue;  // already covered above
    }
    for (const auto& cut : other_cuts) {
      if (cut.phase_uid != phase_uid_val) {
        continue;
      }
      const bool already = std::ranges::any_of(
          cut_diags, [&](const auto& d) { return d.row == cut.row; });
      if (!already) {
        cut_diags.push_back(li.diagnose_row(cut.row));
      }
    }
  }

  if (cut_diags.empty()) {
    SPDLOG_WARN("{}: no cut rows found for diagnosis", prefix);
    return;
  }

  // Sort by worst coefficient ratio (descending)
  std::ranges::sort(cut_diags,
                    [](const auto& a, const auto& b)
                    { return a.coeff_ratio > b.coeff_ratio; });

  SPDLOG_WARN("{}: diagnosing {} cut rows...", prefix, cut_diags.size());

  // Report top 5 worst cuts
  constexpr int max_report = 5;
  const auto report_count =
      std::min(max_report, static_cast<int>(cut_diags.size()));
  for (int i = 0; i < report_count; ++i) {
    const auto& d = cut_diags[static_cast<size_t>(i)];
    SPDLOG_WARN(
        "{}:   #{} {} ratio={:.2e} [{:.2e}, {:.2e}] rhs={:.2e} nnz={}"
        " min_col={} max_col={}",
        prefix,
        i + 1,
        d.name,
        d.coeff_ratio,
        d.min_abs_coeff,
        d.max_abs_coeff,
        d.rhs_lb,
        d.num_nonzeros,
        d.min_col_name,
        d.max_col_name);
  }

  // Summary: overall cut coefficient range
  double global_min = std::numeric_limits<double>::max();
  double global_max = 0.0;
  for (const auto& d : cut_diags) {
    if (d.num_nonzeros > 0) {
      global_min = std::min(global_min, d.min_abs_coeff);
      global_max = std::max(global_max, d.max_abs_coeff);
    }
  }
  if (global_max > 0.0 && global_min < std::numeric_limits<double>::max()) {
    SPDLOG_WARN("{}:   cut coeff range: [{:.2e}, {:.2e}] ratio={:.2e}",
                prefix,
                global_min,
                global_max,
                global_max / global_min);
  }

  // Report LP matrix stats (from initial build) for comparison
  SPDLOG_WARN("{}:   LP matrix stats: nnz={} |coeff| in [{:.2e}, {:.2e}]",
              prefix,
              li.lp_stats_nnz(),
              li.lp_stats_min_abs(),
              li.lp_stats_max_abs());
}

// ─── Free-function building blocks ──────────────────────────────────────────
// Now implemented in benders_cut.cpp; this file uses them via benders_cut.hpp.

// Now implemented in benders_cut.cpp; this file uses them via benders_cut.hpp.

// ── Helper: local utilities ─────────────────────────────────────────────────

bool SDDPMethod::should_dispatch_update_lp(IterationIndex iteration_index) const
{
  // Three-way logic from the preallocated iteration vector:
  //  - update_lp == false  → explicitly skip
  //  - update_lp == true   → force dispatch (bypass skip count)
  //  - not specified        → default behaviour (respect global skip count)
  if (std::cmp_less(Index {iteration_index}, m_iterations_.size())) {
    const auto& iter_lp = m_iterations_[iteration_index];

    if (iter_lp.has_explicit_update_lp()) {
      return iter_lp.should_update_lp();
    }
    // Default: apply global skip count using relative iteration
    const auto skip = planning_lp().options().sddp_update_lp_skip();
    const auto rel = iteration_relative(iteration_index, m_iteration_offset_);
    if (skip > 0 && rel > 0 && (rel % (skip + 1)) != 0) {
      return false;
    }
  }
  return true;
}

int SDDPMethod::update_lp_for_phase(SceneIndex scene_index,
                                    PhaseIndex phase_index)
{
  auto& sys = planning_lp().system(scene_index, phase_index);

  // Set previous phase's SystemLP unconditionally so that update_lp
  // elements (seepage, production factor, discharge limit) can look up
  // the previous phase's optimal efin when re-evaluating volume-
  // dependent linearisations via physical_eini.
  //
  // The pointer is consumed read-only — solely for segment selection
  // during LP coefficient updates — and physical_eini only follows the
  // cross-phase branch when the predecessor LP is_optimal().  It does
  // not change state-variable propagation (propagate_trial_values).
  //
  // Without it physical_eini falls back to the JSON `eini`, pinning the
  // seepage segment to the construction-time volume regardless of the
  // forward-pass trajectory (on a large hydrothermal case p38 that baseflow
  // exceeded the scheduled affluent once the reservoir was drained and
  // made the LP infeasible).
  if (phase_index) {
    const auto prev_phase_index = previous(phase_index);
    const auto& prev_sys = planning_lp().system(scene_index, prev_phase_index);
    sys.set_prev_phase_sys(&prev_sys);
    // NOTE: we deliberately do NOT rebuild prev_sys's collections here.
    //
    // The cross-phase reservoir-eini lookup is served by the
    // `ReservoirRefCache` path (`physical_eini_from_cache`), which reads
    // the predecessor's final volume directly from its cached solver
    // solution — `prev_li.get_col_sol()[efin_col]` — using a column index
    // bound at build time.  It never traverses
    // `prev_sys->element<ReservoirLP>` on any production path (see the
    // `HasUpdateLP` doc in system_lp.hpp:163-171).  The element-walking
    // `physical_eini` overload in storage_lp.hpp has no production callers.
    //
    // A rebuild here would re-inflate the predecessor's full collection
    // tuple (~250 MB per cell on the 2-year case) on every phase and keep
    // it resident, defeating collection eviction under low_memory.
  } else {
    sys.set_prev_phase_sys(nullptr);
  }

  const auto updated = sys.update_lp();
  // Plan §5 trace — fires per (scene, phase, iter) when SDDP
  // dispatches `update_lp_for_phase`.  Useful for tracing whether
  // forward and backward agree on the coefficient updates under
  // compress; a backward call that reports `updated=0` is the
  // smoking gun for a missed `ensure_lp_built` reload.
  SPDLOG_TRACE("SDDP UpdateLP [s{} p{}]: updated={} elements (prev_sys={})",
               uid_of(scene_index),
               uid_of(phase_index),
               updated,
               sys.prev_phase_sys() != nullptr ? 1 : 0);
  return updated;
}

// ── Forward pass ────────────────────────────────────────────────────────────

// ── SDDP task priority helpers ───────────────────────────────────────────────

// `make_forward_lp_task_req` and `make_backward_lp_task_req` are now declared
// in `<gtopt/sddp_pool.hpp>` (next to `make_sddp_task_key`) so the priority-
// key ordering invariant can be covered by unit tests.  The previous
// anonymous-namespace duplicates were removed in the audit pass.

// ── forward_pass() — now in sddp_forward_pass.cpp ───────────────────────────

// ── Helper: store a cut for sharing and persistence (thread-safe) ───────────

auto SDDPMethod::resolve_via_pool(
    LinearInterface& li,
    const SolverOptions& opts,
    const BasicTaskRequirements<SDDPTaskKey>& task_req)
    -> std::expected<int, Error>
{
  // Seam: all pool-backed LP solves go through the Tier-2 executor.
  return m_solver_tier_.resolve_via_pool(li, opts, task_req);
}

// ── Helper: resolve a clone via the work pool ───────────────────────────────

auto SDDPMethod::resolve_clone_via_pool(
    LinearInterface& clone,
    const SolverOptions& opts,
    const BasicTaskRequirements<SDDPTaskKey>& task_req)
    -> std::expected<int, Error>
{
  return m_solver_tier_.resolve_clone_via_pool(clone, opts, task_req);
}

// ── feasibility_backpropagate() removed — forward pass installs fcuts ──────

// ── Per-phase backward-pass step (optimality cut only; no feasibility sharing)

auto SDDPMethod::backward_pass_single_phase(
    SceneIndex scene_index,
    PhaseIndex phase_index,
    int cut_offset,
    const SolverOptions& opts,
    IterationIndex iteration_index,
    std::optional<ResampledCutRoute> forced_route) -> std::expected<int, Error>
{
  // Fine-grained stage timing for the backward-cut step.  Each pair of
  // chrono::steady_clock::now() calls is O(100ns); the stages they
  // bracket dominate by 3-5 orders of magnitude (LP resolve, kappa
  // query) so the overhead is irrelevant.  The counters land on the
  // previous-phase LP's SolverStats so end-of-run aggregation and
  // per-iteration diffing both fall out of the existing infrastructure.
  using Clock = std::chrono::steady_clock;
  const auto elapsed_s = [](Clock::time_point start) noexcept
  { return std::chrono::duration<double>(Clock::now() - start).count(); };

  auto& phase_states = m_scene_phase_states_[scene_index];
  int cuts_added = 0;

  const auto prev_phase_index = previous(phase_index);
  auto& src_sys = planning_lp().system(scene_index, prev_phase_index);
  const auto& src_state = phase_states[prev_phase_index];

  // Ensure the previous-phase LP is built.  No-op when backend is live
  // (mode=off, or a prior task already rebuilt it); otherwise reloads
  // from snapshot (snapshot/compress) or re-flattens from collections
  // (rebuild).
  const auto t_rebuild = Clock::now();
  src_sys.ensure_lp_built();
  const auto dt_rebuild = elapsed_s(t_rebuild);

  auto& src_li = src_sys.linear_interface();

  // ── Optional: re-solve target LP_t before extracting cut data ──────
  //
  // When `backward_resolve_target` is on, refresh the cached forward-
  // pass values used for cut construction by re-solving LP_t at the
  // forward-pass trial state v̂_{t-1} (still pinned via the bound-fix
  // on dep_col).  Cuts on α_t added earlier in this backward pass —
  // when the loop processed phase t+1 — are now reflected in z_t and
  // π_t, producing a one-iter-tight Benders cut on α_{t-1} (textbook
  // SDDP), versus the looser forward-cached cut otherwise.
  //
  // Cost: one extra LP resolve per (scene, phase) per backward pass.
  // Failure mode (rare): non-optimal re-solve falls through to the
  // forward-cached values — a freshly-added Benders cut cannot make
  // a previously-optimal LP infeasible, only numerics can.
  double dt_tgt_resolve = 0.0;
  // Total phases visited by the backward pass (matches the dispatch
  // banner's "× T phase(s)" denominator); used for per-(scene, phase)
  // INFO logging below so the prefix mirrors `SDDP Forward [iN sM pK/T]`.
  const auto bwd_total_phases = planning_lp().simulation().phase_count() - 1;

  // ── Forward-sampling route of this cut (internal #1113) ─────────────
  //
  // Under `ForwardSamplingMode::resampled` the forward pass solved this
  // cell at a drawn realization r (`sampled_scene`).  A cut built at r
  // is a cut of r's value function: `multicut` puts it on `varphi_r`
  // (rescaled p_r / p_s) and adds the own-data cut on `varphi_s`, every
  // other mode rebuilds it from the scene's own data at the same trial
  // state (`resampled_cut_route`).  Putting
  // r's cut on the driver's own column over-tightened the bound (eflow
  // Latin square without apertures: multicut LB 20.78, none LB 21.33,
  // tree value 11.72).  `nullopt` under `persistent` → own data and
  // column, byte-identical default path.
  const auto sampled = phase_states[phase_index].sampled_scene;
  const auto user_alpha_uid = gtopt::active_user_alpha_uid(planning_lp());
  const auto route = [&]
  {
    if (forced_route.has_value()) {
      return *forced_route;
    }
    if (!sampled.has_value()) {
      return ResampledCutRoute {
          .realization = scene_index,
          .alpha_source = scene_index,
      };
    }
    return resampled_cut_route(
        user_alpha_uid.has_value() ? CutSharingMode::none
                                   : m_options_.cut_sharing,
        scene_index,
        sampled,
        scene_probability_masses(planning_lp().simulation()));
  }();
  // `ForwardSamplingMode::apertures` (#1112) left an aperture's data on
  // the cell: a pure-Benders cut (aperture-pass fallback) is rebuilt from
  // the scene's own data (`route` is the scene's own: no `sampled`).
  const bool aperture_draw =
      phase_states[phase_index].sampled_aperture_scenario.has_value();
  // Multicut with a foreign draw r: two cuts.  The cut at r's data goes
  // on `varphi_r` (coverage: every `varphi_r` is cut at the trial states
  // of every driver); the cut at the scene's own data goes on `varphi_s`,
  // exactly what the persistent forward pass gives that cell, so on
  // identical scenes the resampled run keeps the persistent bounds.
  if (!forced_route.has_value() && route.alpha_source != scene_index) {
    // Own-data cut first, the drawn cut last: the cell ends at the drawn
    // data (its forward realization), as a single-cut step leaves it, so
    // the live LP, its basis and the compress replay stay identical
    // across `low_memory` modes (internal #928).
    auto own = backward_pass_single_phase(scene_index,
                                          phase_index,
                                          cut_offset,
                                          opts,
                                          iteration_index,
                                          ResampledCutRoute {
                                              .realization = scene_index,
                                              .alpha_source = scene_index,
                                          });
    if (!own.has_value()) {
      return own;
    }
    auto drawn = backward_pass_single_phase(scene_index,
                                            phase_index,
                                            cut_offset + *own,
                                            opts,
                                            iteration_index,
                                            route);
    if (!drawn.has_value()) {
      return drawn;
    }
    return *own + *drawn;
  }

  // The forward solution of this cell is at the drawn data: a cut from
  // other data needs a successful target re-solve at that data.
  //
  // The drawn cut of the multicut pair (`forced_route` onto `varphi_r`)
  // comes after the own-data cut, whose successful re-solve overwrote the
  // cached cut data (objective, state values and reduced costs) with the
  // scene's OWN data.  The drawn call may then not fall back to that
  // cache: it needs its own re-solve at r's data, or no cut.  Without
  // `backward_resolve_target` the own call re-solves nothing and the
  // cache is still the forward solve at r — the drawn cut's data.
  const bool drawn_after_own = forced_route.has_value()
      && route.alpha_source != scene_index
      && m_options_.backward_resolve_target;
  const bool cut_needs_resolve =
      (sampled.has_value() && route.realization != *sampled) || aperture_draw
      || drawn_after_own;
  bool target_resolved = false;

  if (m_options_.backward_resolve_target) {
    auto& tgt_sys = planning_lp().system(scene_index, phase_index);
    tgt_sys.ensure_lp_built();
    auto& tgt_li = tgt_sys.linear_interface();

    // Re-apply volume-dependent LP coefficient updates after the
    // reconstruct.  Under `LowMemoryMode::compress`,
    // `ensure_lp_built()` reloads the construction-time structural
    // matval from the snapshot and the forward pass's
    // `update_lp_for_phase` mutations (turbine
    // production factor, seepage, discharge limit, …) are NOT in the
    // snapshot — they live only on the volatile backend that was
    // dropped at the previous `release_backend()`.  Without this call
    // the backward re-solve runs on stale construction-time matval and
    // produces cuts inconsistent with the forward model (observed as a
    // permanent gap plateau on a large hydrothermal case).
    // The forward's `set_coeff` writes are replay-recorded, so the
    // reconstruct above already restores them; re-evaluating here is NOT
    // idempotent (it reads this cell's forward SOLUTION, not the volume
    // the forward evaluated at) and only runs under the legacy
    // `backward_update_lp = true`.
    if (m_options_.backward_update_lp) {
      update_lp_for_phase(scene_index, phase_index);
    }

    // Forward-sampling consistency (`ForwardSamplingMode::resampled`):
    // pin the realization the cut is built from (`route.realization`:
    // the forward draw under multicut, the scene's own data otherwise).
    // The forward `update_aperture` bound writes are replay-recorded (a
    // compress reconstruct replays them), but re-applying costs one dense
    // bound sweep and makes the invariant explicit — robust against any
    // future update path that rewrites stochastic bounds between the
    // passes.  `nullopt` under `persistent` (never set) → byte-identical
    // default.
    if (sampled.has_value() || aperture_draw) {
      apply_sampled_realization(scene_index, phase_index, route.realization);
    }

    tgt_li.set_log_tag(sddp_log("Backward",
                                gtopt::uid_of(iteration_index),
                                uid_of(scene_index),
                                uid_of(phase_index)));
    const auto z_old = phase_states[phase_index].forward_full_obj_physical;

    // Optional LP dump for off↔compress diff debugging.  Activated by
    // setting `lp_debug=true` AND including `backward` (or `all`) in
    // `lp_debug_passes`.  The `--lp-dump-backward <dir>` CLI flag and
    // the `GTOPT_DUMP_BACKWARD_LP=<dir>` env var are translation
    // shims that toggle the same path (see `main_options.cpp`).
    //
    // Writes
    //   <log_dir>/gtopt_backward_<mode>_s<scene>_p<phase>_i<iter>.lp
    // immediately before `tgt_li.resolve(opts)`, capturing the LP
    // exactly as the solver will see it (post-`update_lp_for_phase`,
    // post-`apply_post_load_replay` under compress).  Diff'ing the
    // off and compress dumps for the same `(iter, scene, phase)`
    // localises any non-replayed mutation that survives off but
    // gets dropped by compress's reconstruct.  The selective scene/
    // phase filter window (`lp_debug_*_min/max`) applies as on the
    // other passes.  Cost: one async-compressed disk write per
    // phase per backward step when active; zero overhead otherwise.
    if (m_options_.lp_debug
        && lp_debug_passes_includes(m_options_.lp_debug_passes,
                                    LpDebugPass::backward)
        && in_lp_debug_range(uid_of(scene_index),
                             uid_of(phase_index),
                             m_options_.lp_debug_scene_min,
                             m_options_.lp_debug_scene_max,
                             m_options_.lp_debug_phase_min,
                             m_options_.lp_debug_phase_max)
        && m_lp_debug_writer_.is_active())
    {
      const auto stem = (std::filesystem::path(m_options_.log_directory)
                         / std::format(sddp_file::debug_backward_lp_fmt,
                                       uid_of(scene_index),
                                       uid_of(phase_index),
                                       gtopt::uid_of(iteration_index)))
                            .string();
      std::ignore = m_lp_debug_writer_.write(tgt_li, stem);
    }

    // Cross-pass warm start (BasisCrossMode::forward_to_backward /
    // full_cross): seed this backward re-solve of LP_t from the forward
    // pass's basis captured earlier this iteration for the same cell.  tgt_li
    // IS the same system(scene, phase) LP the forward pass solved — only the
    // dep_col bound-fix and any cuts appended this backward pass differ — so
    // reconcile_basis extends the basis cleanly and the simplex repairs the
    // rest.  Warm-start only: cannot change the cut (coefficients come from
    // the converged reduced costs).  A local opts copy avoids mutating the
    // shared const-ref options.
    // `backward_seed_source` picks the seed (sddp_backward_seed.hpp): the
    // forward basis under `auto` + forward_to_backward / full_cross or
    // `forward`; there is no aperture chain here, so `previous` (a
    // first-aperture basis) never applies.  The backward warm guard
    // (`backward_warm_fallback_ratio`) may send the cell to a cold solve.
    auto tgt_opts = opts;
    auto& tgt_state = phase_states[phase_index];
    const bool bwd_trace = sddp_backward_trace_enabled();
    std::uint64_t trace_seed_hash = 0;
    if (bwd_trace) {
      const auto fwd = tgt_state.forward_basis.view();
      trace_seed_hash = trace_hash_basis(fwd != nullptr ? *fwd : Basis {});
    }
    const auto tgt_plan = backward_seed_plan(m_options_.backward_seed_source,
                                             m_options_.basis_cross_mode,
                                             /*aperture_seed_basis=*/false,
                                             /*vertex_mode=*/true);
    // The seed's basis, unpacked when packed (`basis_storage`).
    const auto tgt_seed_hold = tgt_plan.seed_from_forward
        ? select_backward_seed(
              tgt_plan,
              tgt_state.forward_basis,
              tgt_state.aperture_warm_basis,
              forward_warm_guard_allows_seed(tgt_state.backward_warm_guard))
        : nullptr;
    const Basis* const tgt_seed = tgt_seed_hold.get();
    const bool tgt_seeded = tgt_seed != nullptr && tgt_li.set_basis(*tgt_seed);
    if (tgt_seeded) {
      // Warm start off the seeded basis: dual simplex + no presolve so the
      // basis is exploited (mirrors the forward seed path).
      tgt_opts.advanced_basis = true;
      tgt_opts.algorithm = LPAlgo::dual;
      tgt_opts.presolve = false;
    } else if (tgt_plan.seed_from_forward
               && !forward_warm_guard_allows_seed(
                   tgt_state.backward_warm_guard))
    {
      // Guard-forced cold solve: a live backend keeps the basis of its
      // last solve (HiGHS restarts a simplex from it), so drop it.
      tgt_li.clear_basis();
    }

    const auto t_tgt_resolve = Clock::now();
    const auto r = tgt_li.resolve(tgt_opts);
    dt_tgt_resolve = elapsed_s(t_tgt_resolve);
    if (r.has_value() && tgt_li.is_optimal()
        && backward_warm_guard_note(tgt_state.backward_warm_guard,
                                    tgt_seeded,
                                    dt_tgt_resolve,
                                    m_options_.backward_warm_fallback_ratio,
                                    tgt_state.forward_warm_guard.cold_solve_s))
    {
      m_backward_warm_guard_trips_.fetch_add(1, std::memory_order_relaxed);
    }
    if (bwd_trace) {
      const auto post_basis = tgt_li.get_basis();
      const bool tgt_ok = r.has_value() && tgt_li.is_optimal();
      SPDLOG_INFO(
          "BWDTRACE tgt i{} s{} p{} warm={} seed={:016x} rows={} "
          "rowb={:016x} colb={:016x} st={} obj={:016x} basis={:016x}",
          gtopt::uid_of(iteration_index),
          uid_of(scene_index),
          uid_of(phase_index),
          tgt_opts.advanced_basis,
          trace_seed_hash,
          tgt_li.get_numrows(),
          trace_hash_doubles(tgt_li.get_row_upp_raw(),
                             trace_hash_doubles(tgt_li.get_row_low_raw())),
          trace_hash_doubles(tgt_li.get_col_upp_raw(),
                             trace_hash_doubles(tgt_li.get_col_low_raw())),
          tgt_li.get_status(),
          tgt_ok ? std::bit_cast<std::uint64_t>(tgt_li.get_obj_value())
                 : std::uint64_t {0},
          post_basis ? trace_hash_basis(*post_basis) : std::uint64_t {0});
    }

    // A degenerate basis can hand back a non-finite objective under an
    // `is_optimal()` status (observed 2026-07-02: NaN obj after the
    // target LP absorbed an elastic fcut).  Never let it overwrite the
    // valid forward-cached value — the solution / reduced costs from
    // the same solve are equally untrustworthy, so skip the whole
    // refresh and fall back to the forward-cached cut data, exactly
    // like the non-optimal branch below.
    const bool filter_ok = !m_backward_target_resolve_filter_
        || m_backward_target_resolve_filter_(
            scene_index, phase_index, route.realization);
    const auto refreshed_obj =
        (r.has_value() && tgt_li.is_optimal()
         && tgt_li.has_finite_reduced_costs() && filter_ok)
        ? std::optional<double> {tgt_li.get_obj_value()}
        : std::nullopt;
    if (refreshed_obj.has_value() && !std::isfinite(*refreshed_obj)) {
      SPDLOG_WARN(
          "{}: backward_resolve_target returned non-finite obj ({}) under "
          "an optimal status — keeping forward-cached cut data",
          sddp_log("Backward",
                   gtopt::uid_of(iteration_index),
                   uid_of(scene_index),
                   uid_of(phase_index)),
          *refreshed_obj);
    } else if (refreshed_obj.has_value()) {
      // Cross-pass warm start (BasisCrossMode::backward_to_forward /
      // full_cross): capture this backward basis to seed the NEXT iteration's
      // forward solve of the same cell.  nullopt on backends without basis
      // save/restore → capture skipped.  Only reached on a finite-optimal
      // solve (the NaN branch above skips capture — never seed from a NaN
      // basis).
      if (m_options_.basis_cross_mode == BasisCrossMode::backward_to_forward
          || m_options_.basis_cross_mode == BasisCrossMode::full_cross)
      {
        if (auto basis = tgt_li.get_basis(); basis.has_value()) {
          phase_states[phase_index].backward_basis.store(
              std::move(*basis), m_options_.basis_pack_options());
        }
      }
      const auto obj_phys = *refreshed_obj;
      const auto sol_phys = tgt_li.get_col_sol();
      const auto rc = tgt_li.get_col_cost_raw();
      capture_state_variable_values(scene_index, phase_index, sol_phys, rc);
      phase_states[phase_index].forward_full_obj_physical = obj_phys;
      phase_states[phase_index].forward_interior = is_interior_solve(tgt_opts);
      // Read kappa before `update_max_kappa` so the per-step value is
      // logged regardless of whether it raises the recorded maximum.
      update_max_kappa(scene_index, phase_index, tgt_li, iteration_index);
      target_resolved = true;

      // Per-(scene, phase) INFO log mirroring the forward pass's
      // `[iN sM pK/T]` prefix; fires only when the optional re-solve
      // succeeds (the failure branch already logs at DEBUG below).
      // Kappa only when enabled (read from the solve-time cache).
      const auto kappa_clause = m_kappa_enabled_
          ? std::format(", kappa={:.2e}", tgt_li.get_kappa().value_or(0.0))
          : std::string {};
      SPDLOG_DEBUG(
          "SDDP Backward [i{} s{} p{}/{}]: tgt re-solve z={}->{} (delta={}{})",
          gtopt::uid_of(iteration_index),
          uid_of(scene_index),
          uid_of(phase_index),
          bwd_total_phases,
          format_si(z_old),
          format_si(obj_phys),
          format_si(obj_phys - z_old),
          kappa_clause);
    } else {
      SPDLOG_DEBUG(
          "{}: backward_resolve_target re-solve non-optimal "
          "(status {}) — falling back to forward-cached cut data",
          sddp_log("Backward",
                   gtopt::uid_of(iteration_index),
                   uid_of(scene_index),
                   uid_of(phase_index)),
          tgt_li.get_status());
    }
  }

  // A cut that must come from other data than the forward solution
  // (`cut_needs_resolve`, internal #1113) is dropped when that re-solve
  // did not run or was not optimal: the forward-cached data belong to the
  // drawn realization, whose cut is not valid on this scene's α.  SDDP
  // stays valid with one cut fewer; the next iteration draws again.
  if (cut_needs_resolve && !target_resolved) {
    m_foreign_cuts_dropped_.fetch_add(1, std::memory_order_relaxed);
    SPDLOG_DEBUG(
        "{}: no cut — the forward solution is at a drawn realization "
        "(scene s{} or an aperture) and the re-solve at the cut's data did "
        "not succeed",
        sddp_log("Backward",
                 gtopt::uid_of(iteration_index),
                 uid_of(scene_index),
                 uid_of(phase_index)),
        uid_of(sampled.value_or(scene_index)));
    return cuts_added;
  }

  // The target's value counts its future cost at the bootstrap pin 0
  // when no cut has released it yet: without a proof that the future
  // cost is >= 0 that value may be above the true cost-to-go, and a cut
  // built from it would stay invalid for the rest of the run.
  if (target_future_cost_pinned(scene_index,
                                phase_index,
                                planning_lp().system(scene_index, phase_index),
                                SystemKind::forward))
  {
    note_pinned_alpha_cut_skip(iteration_index, scene_index, phase_index);
    return cuts_added;
  }

  // Use cached forward-pass solution for cut generation (refreshed
  // above when ``backward_resolve_target`` is enabled).
  const auto& target_state = phase_states[phase_index];

  const auto ceps = m_options_.cut_coeff_eps;
  // Physical-space builder: reduced costs and trial values come from
  // each link's back-pointer StateVariable (mirrored by the last
  // forward pass via `capture_state_variable_values`).  `add_row` on
  // the source LP folds `col_scales` and runs per-row row-max
  // equilibration, so no post-hoc `rescale_benders_cut` pass is needed.
  //
  // Resolve the α column freshly from the state-variable registry so
  // low_memory reconstruct paths never see a stale cached index.
  //
  // User-overridable FCF (piece 5 step 2c): under `use_user_alpha` the built-in
  // α is suppressed (inert, not a state variable), so the Benders cut's `+1`
  // coefficient must land on the USER α column at `prev_phase_index` — the
  // dynamic recourse column the master prices.  Resolve it via
  // `find_user_alpha_state_var`.  Else the shared mode dispatch
  // `find_source_alpha_state_var` (markov → `varphi_{m(S)}`, multicut →
  // own `varphi_S`, single-α → offset-0 lookup; see its header doc).
  // `share_cuts_for_phase` later broadcasts the cut to every destination
  // scene-LP, each install targeting the SAME source column there —
  // mirroring PLP `plp-agrespd.f:94`'s `IColx = NCol - NSimul + ISimul`
  // source-scenario indexing.  Default path byte-for-byte unchanged.
  // Multicut under a resampled forward pass: the cut of the drawn
  // realization r lands on `varphi_r` (`route.alpha_source`, #1113).
  const StateVariable* src_alpha_svar = nullptr;
  if (user_alpha_uid.has_value()) {
    src_alpha_svar = find_user_alpha_state_var(planning_lp().simulation(),
                                               scene_index,
                                               prev_phase_index,
                                               *user_alpha_uid);
  } else if (route.alpha_source != scene_index) {
    src_alpha_svar = find_alpha_state_var(planning_lp().simulation(),
                                          scene_index,
                                          prev_phase_index,
                                          route.alpha_source);
  } else {
    src_alpha_svar = find_source_alpha_state_var(
        planning_lp().simulation(), m_options_, scene_index, prev_phase_index);
  }
  const auto src_alpha_col = (src_alpha_svar != nullptr)
      ? src_alpha_svar->col()
      : ColIndex {unknown_index};

  const auto scale_obj = planning_lp().options().scale_objective();
  const auto t_build = Clock::now();

  // ── Strengthened Benders cut (integer cells) ───────────────────────
  //
  // Gated to cells whose target LP genuinely carries integer columns
  // (integer expansion modules, unit-commitment binaries).  On such a
  // cell the legacy path below is unsound — the target re-solve is a
  // MIP with no reduced costs, so the mirror-based cut degenerates to
  // a flat `α ≥ z_MIP(v̂)` that can overshoot V_MIP away from v̂ and
  // lift the LB over the UB (investigation doc §1).  The strengthened
  // builder replaces it with the certified LP-relaxation cut whose
  // intercept is tightened by ONE extra MIP solve (Lagrangian at the LP
  // duals — Theorem SB1 / Corollary SB2 in
  // `docs/analysis/investigations/sddp/sddip_integer_expansion_2026-07.md`).
  // `integer_cuts = none` (default) no longer keeps the flat cut on such
  // a cell: it gets the strengthened cut too (one WARN per run).  On
  // failure of the LP-relaxation clone solve, fall back to the legacy cut
  // path.  Pure-LP cells never enter this branch: under `none` they pay
  // one `has_integer_cols` scan per cell per run (cached).
  const bool integer_cell = [&]
  {
    if (m_options_.integer_cuts == IntegerCutsMode::strengthened) {
      return true;  // the builder checks the columns itself
    }
    const auto scan = [&]
    {
      auto& tgt_sys = planning_lp().system(scene_index, phase_index);
      tgt_sys.ensure_lp_built();
      return tgt_sys.linear_interface().has_integer_cols() ? std::int8_t {1}
                                                           : std::int8_t {0};
    };
    std::int8_t has_int = -1;
    if (std::cmp_less(to_size(scene_index), m_cell_integer_cols_.size())) {
      auto& row = m_cell_integer_cols_[scene_index];
      const auto pos = to_size(phase_index);
      if (row.size() <= pos) {
        row.resize(pos + 1, std::int8_t {-1});
      }
      if (row[pos] < 0) {
        row[pos] = scan();
      }
      has_int = row[pos];
    } else {
      has_int = scan();
    }
    if (has_int > 0
        && !m_mip_flat_cut_warned_.exchange(true, std::memory_order_relaxed))
    {
      SPDLOG_WARN(
          "SDDP Backward [s{} p{}]: cell carries integer columns and "
          "integer_cuts=none — the backward pass builds strengthened cuts "
          "on such cells (a cut from the MIP re-solve is a flat α ≥ z_MIP "
          "that can overshoot; sddip doc §1).  Set "
          "sddp_options.integer_cuts_mode=strengthened to make it explicit.",
          uid_of(scene_index),
          uid_of(phase_index));
    }
    return has_int > 0;
  }();
  std::optional<StrengthenedCutResult> strengthened;
  if (integer_cell) {
    auto& tgt_sys = planning_lp().system(scene_index, phase_index);
    tgt_sys.ensure_lp_built();
    const auto& tgt_li = tgt_sys.linear_interface();
    if (tgt_li.has_integer_cols()) {
      // The tightening MIP gets a tight gap (a positive gap makes the
      // incumbent value over-tighten the intercept by up to
      // gap × |m*| — doc §6.3) and a hard time limit so a hard MIP
      // degrades to the LP-relaxation cut instead of stalling the
      // backward pass (aperture-timeout-style accounting).
      auto mip_opts = opts;
      // Named so the intercept ε-bound stays traceable: the emitted
      // intercept over-tightens by at most
      // `max(mip_gap·|m*|, mip_gap_abs)` (ledger E9; doc §6.3), and
      // `test_sddp_strengthened_cuts.cpp` derives `mip_oracle_tol`
      // from these exact values.
      constexpr double kStrengthenedMipGap = 1e-9;
      constexpr double kStrengthenedMipGapAbs = 1e-6;
      mip_opts.mip_gap = kStrengthenedMipGap;
      mip_opts.mip_gap_abs = kStrengthenedMipGapAbs;
      mip_opts.time_limit = strengthened_mip_time_limit(
          m_options_.strengthened_mip_time_limit, mip_opts.time_limit);
      strengthened = build_strengthened_benders_cut(src_alpha_col,
                                                    src_state.outgoing_links,
                                                    tgt_li,
                                                    ceps,
                                                    opts,
                                                    mip_opts);
      if (strengthened.has_value()) {
        SPDLOG_DEBUG(
            "SDDP Backward [i{} s{} p{}/{}]: strengthened cut b_LP={} "
            "m*={} (tightened={})",
            gtopt::uid_of(iteration_index),
            uid_of(scene_index),
            uid_of(phase_index),
            bwd_total_phases,
            format_si(strengthened->lp_rhs),
            format_si(strengthened->mip_rhs),
            strengthened->tightened);
      } else {
        SPDLOG_WARN(
            "SDDP Backward [i{} s{} p{}/{}]: strengthened-cut LP "
            "relaxation failed — falling back to the legacy cut path",
            gtopt::uid_of(iteration_index),
            uid_of(scene_index),
            uid_of(phase_index),
            bwd_total_phases);
      }
    }
  }

  auto cut = strengthened.has_value()
      ? std::move(strengthened->row)
      : build_benders_cut_physical(
            src_alpha_col,
            src_state.outgoing_links,
            guarded_cut_intercept(target_state.forward_full_obj_physical,
                                  target_state.forward_interior),
            scale_obj,
            ceps);
  sddp_scut_tag.apply_to(cut);
  cut.variable_uid = uid_of(prev_phase_index);
  cut.context = make_iteration_context(uid_of(scene_index),
                                       uid_of(phase_index),
                                       gtopt::uid_of(iteration_index),
                                       cut_offset);
  // `varphi_r` carries p_r, the driver's LP folds p_s (#1113): rescale
  // everything but the α column, as the `one_phi` broadcast does.
  if (route.alpha_source != scene_index) {
    cut.lowb *= route.scale;
    for (auto&& [col, coeff] : cut.cmap) {
      if (col != src_alpha_col) {
        coeff *= route.scale;
      }
    }
  }
  const auto dt_build = elapsed_s(t_build);

  // Non-finite guard: a NaN cut row poisons the source LP — the post-cut
  // `src_li.resolve()` below can then iterate forever inside the solver
  // (NaN never satisfies its termination tests; observed 2026-07-02 as a
  // multi-hour CPLEX wedge on the elastic-mode fixture, `cut z=nan`).
  // Drop the cut — SDDP stays valid with one fewer underestimator this
  // iteration — and scream so the NaN source (duals / trial values on
  // the elastic path) gets investigated instead of hanging the run.
  const bool cut_is_finite =
      std::isfinite(cut.lowb)
      && std::ranges::all_of(
          cut.cmap, [](const auto& kv) { return std::isfinite(kv.second); });
  if (!cut_is_finite) {
    SPDLOG_ERROR(
        "SDDP Backward [i{} s{} p{}/{}]: NON-FINITE cut dropped (z={}, "
        "rhs={}, links={}) — check duals/trial values on the elastic path",
        gtopt::uid_of(iteration_index),
        uid_of(scene_index),
        uid_of(phase_index),
        bwd_total_phases,
        target_state.forward_full_obj_physical,
        cut.lowb,
        cut.cmap.size());
    return cuts_added;
  }

  // A cut equal to one this scene already installed on the phase (a
  // constant cut of a stateless phase, a trial point met again) is not
  // added twice: the parallel copy would change nothing in the LP.
  const bool duplicate =
      is_duplicate_optimality_cut(scene_index, prev_phase_index, cut);

  // Unified `add_cut_row`: releases α on `prev_phase_index` iff the
  // cut references α, then adds + records the row for low-memory
  // replay in one call.
  double dt_add_row = 0.0;
  double dt_store = 0.0;
  if (!duplicate) {
    const auto t_add_row = Clock::now();
    const auto cut_row = gtopt::add_cut_row(planning_lp(),
                                            scene_index,
                                            prev_phase_index,
                                            CutType::Optimality,
                                            cut,
                                            ceps);
    dt_add_row = elapsed_s(t_add_row);

    const auto t_store = Clock::now();
    store_cut(scene_index, prev_phase_index, cut, CutType::Optimality, cut_row);
    dt_store = elapsed_s(t_store);

    ++cuts_added;
  }
  m_phase_grid_.record(gtopt::uid_of(iteration_index),
                       uid_of(scene_index),
                       uid_of(phase_index),
                       GridCell::Backward);

  SPDLOG_TRACE("SDDP Backward [i{} s{} p{}]: cut for phase {} rhs={:.4f}",
               gtopt::uid_of(iteration_index),
               uid_of(scene_index),
               uid_of(phase_index),
               uid_of(prev_phase_index),
               cut.lowb);

  // Per-(scene, phase) backward INFO line — mirrors the forward pass's
  // `SDDP Forward [iN sM pK/T]: opex=…` cadence so a `tail -f` of the
  // log shows mid-pass progress when apertures are disabled (the
  // aperture path emits its own per-aperture detail).
  //
  // Fields:
  //   * z   = z_t = forward_full_obj_physical (RHS *before* the linear
  //           correction Σ rc·v̂); equals the target subproblem optimum
  //           the cut underestimates.
  //   * α≥  = cut.lowb (RHS *after* subtracting Σ rc·v̂); the value
  //           α_{t-1} is constrained to be ≥ in the source LP.
  //   * links = number of state-variable terms surviving the
  //             |rc| ≥ cut_coeff_eps filter (cmap.size()-1 since
  //             cmap[alpha_col]=1.0 is always present).
  //   * /Ltot = total candidate links (non-null state_var entries).
  //   * resolve = whether `backward_resolve_target` re-solved LP_t in
  //               this step (the resolve branch above).
  const auto links_total = static_cast<std::size_t>(std::ranges::count_if(
      src_state.outgoing_links,
      [](const auto& link) noexcept { return link.state_var != nullptr; }));
  const auto links_used =
      !cut.cmap.empty() ? cut.cmap.size() - 1 : std::size_t {0};
  // Compact INFO line — one per (scene, phase) backward step,
  // formatted to mirror the forward per-phase line at
  // `sddp_forward_pass.cpp:833`:
  //
  //    SDDP Forward  [iN sM pK]:    opex=A  (obj=B,  α=C)
  //    SDDP Backward [iN sM pK/T]:  cut z=B (α≥X,    links=K/L)
  //
  // `z` and `obj` carry the same physical quantity (the target
  // phase's full optimum incl. α), so the two key-value cells line
  // up vertically when grepped.  The trailing `/T` is preserved so
  // run_gtopt's TUI grid parser can pre-allocate phase columns from
  // the first backward line (see `_tui.py::_SDDP_LOG_RE`).
  // `(resolve=yes/no)` is constant within a run, so only the DEBUG
  // line below carries it.
  SPDLOG_INFO("SDDP Backward [i{} s{} p{}/{}]: cut z={} (α≥{}, links={}/{})",
              gtopt::uid_of(iteration_index),
              uid_of(scene_index),
              uid_of(phase_index),
              bwd_total_phases,
              format_si(target_state.forward_full_obj_physical),
              format_si(cut.lowb),
              links_used,
              links_total);
  if (duplicate) {
    SPDLOG_DEBUG(
        "SDDP Backward [i{} s{} p{}/{}]: cut equals an installed cut of "
        "p{}: not added again",
        gtopt::uid_of(iteration_index),
        uid_of(scene_index),
        uid_of(phase_index),
        bwd_total_phases,
        uid_of(prev_phase_index));
  }
  SPDLOG_DEBUG(
      "SDDP Backward [i{} s{} p{}/{}]: cut z={} -> alpha>={} (links={}/{}, "
      "resolve={})",
      gtopt::uid_of(iteration_index),
      uid_of(scene_index),
      uid_of(phase_index),
      bwd_total_phases,
      format_si(target_state.forward_full_obj_physical),
      format_si(cut.lowb),
      links_used,
      links_total,
      m_options_.backward_resolve_target ? "yes" : "no");

  // Iter-0 diagnostic dump: the iter-0 backward sweep is where SDDP
  // bootstraps the cut chain, and where any "α driven unbounded
  // negative" pathology shows up first.  Dump the cut row's structure
  // (α coeff in physical units, link coeffs and v̂ values, RHS) and
  // every state column's bounds in src_li so we can spot a column with
  // (-∞, +∞) and a non-zero cut coefficient — that's the kind of
  // configuration that lets the master drive α arbitrarily negative.
  // Gated on iter 0 only; with 50 phases this adds ~50 log lines per
  // iter-0 backward and zero overhead afterwards.
  if (iteration_index == IterationIndex {0}) {
    const auto col_low_view = src_li.get_col_low();
    const auto col_upp_view = src_li.get_col_upp();
    const auto src_alpha_lb = col_low_view[src_alpha_col];
    const auto src_alpha_ub = col_upp_view[src_alpha_col];
    SPDLOG_DEBUG(
        "SDDP Backward [i0 s{} p{}/{}]: dump α col={} bounds=[{:.3e}, {:.3e}] "
        "cut.cmap.size={} cut.lowb={:.6e} cut.uppb={:.6e}",
        uid_of(scene_index),
        uid_of(phase_index),
        bwd_total_phases,
        static_cast<int>(src_alpha_col),
        src_alpha_lb,
        src_alpha_ub,
        cut.cmap.size(),
        cut.lowb,
        cut.uppb);
    for (const auto& [i, link] :
         gtopt::compat::enumerate(src_state.outgoing_links))
    {
      if (link.state_var == nullptr) {
        continue;
      }
      const auto col_idx = link.source_col;
      const auto col_lb = col_low_view[col_idx];
      const auto col_ub = col_upp_view[col_idx];
      const auto coef_it = cut.cmap.find(col_idx);
      const double coef = (coef_it != cut.cmap.end()) ? coef_it->second : 0.0;
      const double v_hat = link.state_var->col_sol_physical();
      const double rc_phys = link.state_var->reduced_cost_physical(scale_obj);
      SPDLOG_DEBUG(
          "SDDP Backward [i0 s{} p{}/{}]:   link[{}] col={} bounds=[{:.3e},"
          " {:.3e}] coef={:.4e} rc_phys={:.4e} v_hat={:.4e}",
          uid_of(scene_index),
          uid_of(phase_index),
          bwd_total_phases,
          i,
          col_idx,
          col_lb,
          col_ub,
          coef,
          rc_phys,
          v_hat);
    }
  }

  // Re-solve src_li so downstream code sees a fresh post-cut optimum and
  // kappa tracking can run.  (Both the sync and the async iteration read
  // the per-scene LB from the phase-0 LP right after the FORWARD pass,
  // not here.)
  //
  // NOTE: src_li was optimal when this backward step was entered, and
  // the cut is a valid Benders underestimator — adding it cannot make
  // the LP infeasible.  If the resolve still reports non-optimal it is
  // a numerical artifact (cut coefficients pushing the solver into a
  // degenerate basis); we log it but do NOT fail the iteration.  The
  // cut row is already installed and the next forward pass will re-
  // solve from a fresh basis.  Mirrors the bcut-path simplification in
  // sddp_aperture_pass.cpp where we removed the corresponding resolve
  // entirely.
  double dt_resolve = 0.0;
  double dt_kappa = 0.0;
  // `shared_root_phase`: a scene that adopted phase 0 this iteration does
  // not re-solve it either (nothing reads the result; the leader's own
  // re-solve still runs).
  const bool shared_root_skip =
      !prev_phase_index && shared_root_adopted(scene_index);
  if (phase_index && !shared_root_skip) {
    src_li.set_log_tag(sddp_log("Backward",
                                gtopt::uid_of(iteration_index),
                                uid_of(scene_index),
                                uid_of(prev_phase_index)));
    const auto t_resolve = Clock::now();
    const auto r = src_li.resolve(opts);
    dt_resolve = elapsed_s(t_resolve);
    if (r.has_value() && src_li.is_optimal()) {
      const auto t_kappa = Clock::now();
      update_max_kappa(scene_index, prev_phase_index, src_li, iteration_index);
      dt_kappa = elapsed_s(t_kappa);
    } else {
      SPDLOG_DEBUG(
          "{}: post-cut resolve non-optimal (status {}) — keeping "
          "cut, next forward pass will re-solve",
          sddp_log("Backward",
                   gtopt::uid_of(iteration_index),
                   uid_of(scene_index),
                   uid_of(prev_phase_index)),
          src_li.get_status());
    }
  }

  // Fold this step's timings into the previous-phase LP's SolverStats.
  // Single-writer per-LP invariant holds: phase access within a scene
  // is serial during the backward pass (both the async and
  // phase-synchronised variants obey this), so no atomics are needed.
  auto& sstats = src_li.mutable_solver_stats();
  ++sstats.bwd_step_count;
  sstats.bwd_lp_rebuild_s += dt_rebuild;
  sstats.bwd_cut_build_s += dt_build;
  sstats.bwd_add_row_s += dt_add_row;
  sstats.bwd_store_cut_s += dt_store;
  // The optional ``backward_resolve_target`` re-solve at LP_t is
  // accounted on the source LP's bwd_resolve_s for simplicity; a
  // separate counter is also fine but adds noise to the per-iter
  // step-avg log.
  sstats.bwd_resolve_s += dt_resolve + dt_tgt_resolve;
  sstats.bwd_kappa_s += dt_kappa;

  return cuts_added;
}

// ── Backward pass with iterative feasibility backpropagation ────────────────

auto SDDPMethod::backward_pass(SceneIndex scene_index,
                               const SolverOptions& opts,
                               IterationIndex iteration_index)
    -> std::expected<int, Error>
{
  const auto num_phases = planning_lp().simulation().phase_count();
  int total_cuts = 0;

  SPDLOG_DEBUG("SDDP Backward [i{} s{}]: starting ({} phases)",
               gtopt::uid_of(iteration_index),
               uid_of(scene_index),
               num_phases);

  // Iterate backward from last phase to phase 1
  for (const auto phase_index :
       iota_range<PhaseIndex>(1, num_phases) | std::views::reverse)
  {
    if (should_stop()) {
      return std::unexpected(Error {
          .code = ErrorCode::Cancelled,
          .message = std::format("{}: cancelled",
                                 sddp_log("Backward",
                                          gtopt::uid_of(iteration_index),
                                          uid_of(scene_index),
                                          uid_of(phase_index))),
      });
    }

    auto step_result = backward_pass_single_phase(
        scene_index, phase_index, total_cuts, opts, iteration_index);
    if (!step_result.has_value()) {
      return std::unexpected(std::move(step_result.error()));
    }
    total_cuts += *step_result;

    // ── Per-cell release: drop (scene, phase_index - 1) backend now ──
    //
    // `backward_pass_single_phase` operates on
    // `prev_phase = phase_index - 1`: it `ensure_lp_built`s the cell,
    // adds an optimality cut, and resolves it.  In this non-
    // synchronized path (cut_sharing == none) there is no cross-scene
    // share step that would re-touch the cell after the loop body
    // returns, so the LP is no longer needed in this scene's
    // backward pass — the next loop iteration's call uses
    // `phase_index - 2`.  Release synchronously inside the worker
    // (single-threaded per scene) and let the scheduler overlap the
    // release with other scenes' tasks.  Mirrors the synchronised-
    // path release after `share_cuts_for_phase` so both paths converge
    // to the same end-state ahead of the bulk safety-net loop.
    if (m_options_.low_memory_mode != LowMemoryMode::off) {
      const auto prev_phase_index = previous(phase_index);
      auto& prev_sys = planning_lp().system(scene_index, prev_phase_index);
      prev_sys.release_backend();
      // `share_cell_scales`: share the scale vectors the visit left
      // private again (no-op when off).  Same single-owner argument as
      // the release itself: no other task touches this cell.
      prev_sys.linear_interface().park_released_cell();
    }
  }

  SPDLOG_DEBUG("SDDP Backward [i{} s{}]: done, {} cuts added",
               gtopt::uid_of(iteration_index),
               uid_of(scene_index),
               total_cuts);
  return total_cuts;
}

// ── Cut sharing (delegated to sddp_cut_sharing.hpp free function) ───────────

auto SDDPMethod::run_backward_pass_all_scenes(
    std::span<const uint8_t> scene_feasible,
    SDDPWorkPool& pool,
    const SolverOptions& opts,
    IterationIndex iteration_index) -> BackwardPassOutcome
{
  const auto& bwd_opts = opts;

  m_current_pass_.store(SDDPPass::backward);
  m_scenes_done_.store(0);

  // When cut sharing is enabled, use the phase-synchronized backward pass:
  // all scenes complete a phase before cuts are shared and the next phase
  // is processed.  When sharing is disabled (None), scenes run their full
  // backward pass independently in parallel with no synchronization.
  // `cut_sharing_sync = lagged` (single-α sharing modes only): no per-phase
  // barrier — the scenes run as under `none` and this pass's cuts are
  // copied to the other scenes after the join below.
  const bool lagged_sharing =
      m_options_.cut_sharing_sync == CutSharingSync::lagged
      && (m_options_.cut_sharing == CutSharingMode::one_phi
          || m_options_.cut_sharing == CutSharingMode::exchangeable);
  if (m_options_.cut_sharing != CutSharingMode::none && !lagged_sharing) {
    auto result = run_backward_pass_synchronized(
        scene_feasible, pool, bwd_opts, iteration_index);
    m_current_pass_.store(SDDPPass::idle);
    return result;
  }

  const auto num_scenes = planning_lp().simulation().scene_count();

  // Cut-store sizes before the pass: what comes after is this pass's.
  std::vector<std::size_t> lagged_before;
  if (lagged_sharing) {
    lagged_before.reserve(static_cast<std::size_t>(num_scenes));
    for (const auto si : iota_range<SceneIndex>(0, num_scenes)) {
      lagged_before.push_back(m_cut_store_.at(si).size());
    }
  }

  SPDLOG_INFO(
      "SDDP Backward [i{}]: dispatching {} scene(s) to work pool "
      "(cut_sharing={}, apertures={})",
      gtopt::uid_of(iteration_index),
      num_scenes,
      lagged_sharing ? "lagged (copied after the pass)" : "none",
      apertures_label());

  const auto bwd_start = std::chrono::steady_clock::now();
  std::vector<BackwardSceneFuture> futures;
  futures.reserve(num_scenes);

  // Backward-pass scene drivers run on the coordinator tier: one thread
  // per scene, each solving its apertures inline (exec_pool=nullptr) so
  // num_scenes scenes run wide without funnelling aperture chunks through
  // the shared pool's dispatch.  See
  // docs/analysis/sddp-two-tier-workpool-migration.md.
  CoordinatorPool coord {static_cast<std::size_t>(num_scenes)};

  for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
    if (scene_feasible[scene_index] == 0U) {
      continue;
    }
    const bool use_ap = m_options_.apertures_requested();
    futures.push_back({
        .fut = use_ap ? coord.run_driver(
                            [this, scene_index, &bwd_opts, iteration_index]
                            {
                              return backward_pass_with_apertures(
                                  scene_index, bwd_opts, iteration_index);
                            })
                      : coord.run_driver(
                            [this, scene_index, &bwd_opts, iteration_index]
                            {
                              return backward_pass(
                                  scene_index, bwd_opts, iteration_index);
                            }),
    });
  }

  BackwardPassOutcome out;
  for (auto& [fut] : futures) {
    auto bwd = fut.get();
    if (!bwd.has_value() && bwd.error().code == ErrorCode::Cancelled) {
      // Cooperative stop: the cuts already installed are valid.
      SPDLOG_INFO("SDDP Backward [i{}]: {}",
                  gtopt::uid_of(iteration_index),
                  bwd.error().message);
      out.cancelled = true;
      m_scenes_done_.fetch_add(1);
      continue;
    }
    if (!bwd.has_value()) {
      SPDLOG_WARN("SDDP Backward [i{}]: failed: {}",
                  gtopt::uid_of(iteration_index),
                  bwd.error().message);
      out.has_feasibility_issue = true;
      m_scenes_done_.fetch_add(1);
      continue;
    }
    out.total_cuts += *bwd;
    m_scenes_done_.fetch_add(1);
  }

  // Lagged sharing: every scene has finished, copy this pass's optimality
  // cuts phase by phase (single thread: no scene task is running).
  if (lagged_sharing) {
    const auto num_phases = planning_lp().simulation().phase_count();
    for (const auto phase_index : iota_range<PhaseIndex>(0, num_phases)) {
      StrongIndexVector<SceneIndex, std::vector<SparseRow>> scene_cuts;
      scene_cuts.resize(num_scenes);
      bool any = false;
      for (const auto si : iota_range<SceneIndex>(0, num_scenes)) {
        const auto& cuts = m_cut_store_.at(si);
        for (std::size_t ci = lagged_before[to_size(si)]; ci < cuts.size();
             ++ci)
        {
          const auto& sc = cuts[ci];
          if (sc.type != CutType::Optimality
              || sc.phase_uid != uid_of(phase_index))
          {
            continue;
          }
          auto row = SparseRow {
              .lowb = sc.rhs,
              .uppb = LinearProblem::DblMax,
              .scale = sc.scale,
          };
          for (const auto& [col, coeff] : sc.coefficients) {
            row[col] = coeff;
          }
          scene_cuts[si].push_back(std::move(row));
          any = true;
        }
      }
      if (any) {
        share_cuts_for_phase(phase_index, scene_cuts, iteration_index);
      }
    }
  }

  out.elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now()
                                                - bwd_start)
                      .count();

  m_current_pass_.store(SDDPPass::idle);
  return out;
}

// ── Phase-synchronized backward pass (for cut sharing) ──────────────────────

auto SDDPMethod::run_backward_pass_synchronized(
    std::span<const uint8_t> scene_feasible,
    SDDPWorkPool& pool,
    const SolverOptions& opts,
    IterationIndex iteration_index) -> BackwardPassOutcome
{
  const auto num_scenes = planning_lp().simulation().scene_count();
  const auto num_phases = planning_lp().simulation().phase_count();
  const auto feasible_scenes = static_cast<std::ptrdiff_t>(
      std::ranges::count(scene_feasible, uint8_t {1}));

  // INFO-level start log so users tailing trace logs see the
  // backward pass kick off (the non-synchronized path has the
  // matching log at line ~764).  Without this the log goes silent
  // between "Forward [i0] rolled back N cuts" and the next
  // iteration summary, which on large-case runs is several
  // minutes of aperture solves.
  SPDLOG_INFO(
      "SDDP Backward [i{}]: dispatching {}/{} feasible scene(s) × "
      "{} phase(s) (cut_sharing={}, apertures={})",
      gtopt::uid_of(iteration_index),
      feasible_scenes,
      num_scenes,
      num_phases - 1,
      enum_name(m_options_.cut_sharing),
      apertures_label());

  const auto bwd_start = std::chrono::steady_clock::now();
  BackwardPassOutcome out;

  // Per-scene cumulative cut count for unique cut labels across phase steps
  std::vector<int> per_scene_cut_count(static_cast<std::size_t>(num_scenes), 0);

  // Apertures enabled unless explicitly set to empty array
  const bool use_apertures = m_options_.apertures_requested();

  // Aggregate per-scene cut-receive counts across the whole pass so
  // we can tell, at end-of-pass, whether infeasible scenes (which
  // were skipped at dispatch) actually receive shared cuts from
  // their feasible peers via `share_cuts_for_phase`.  A scene with
  // `feasible[s] == 0` should still see this counter grow under any
  // `cut_sharing != none` mode — that's the evidence the rollback
  // stall-stop guard reads next iteration.
  std::vector<std::ptrdiff_t> per_scene_cuts_received(
      static_cast<std::size_t>(num_scenes), 0);

  // Aperture Tier-2 parallelism (see
  // docs/analysis/sddp-two-tier-workpool-migration.md).  The synchronized
  // path runs one driver per scene; each driver solves its apertures INLINE
  // (`make_aperture_submit_fn(..., nullptr)`), so backward parallelism is
  // capped at num_scenes.  When num_scenes < cores those drivers alone leave
  // cores idle.  In that regime run the scene drivers on a CoordinatorPool
  // (off the memory/CPU-gated exec pool, so a blocked driver never starves
  // its own aperture tasks) and hand aperture chunks to the shared pool as
  // Tier-2 tasks — up to num_scenes × chunks per phase step, filling the
  // machine.  When scenes already meet/exceed the core count the driver tier
  // alone saturates, so we keep the lower-overhead inline path.
  const auto hw_cores =
      std::max<unsigned>(1U, std::thread::hardware_concurrency());
  // Opt-in, OFF by default.  The Tier-2 aperture pool trades LP-clone
  // reconstruction cost for core saturation; it was measured net-negative on
  // the small 18-scene 2y case (clone cost > parallelism gain), so the inline
  // path stays the default.  Enable with GTOPT_PARALLEL_APERTURE_BACKWARD=1 to
  // evaluate it where it may pay off (large per-aperture solves, or
  // num_scenes << cores with expensive backward LPs).
  static const bool tier2_opt_in = []
  {
    const char* env = std::getenv("GTOPT_PARALLEL_APERTURE_BACKWARD");
    return env != nullptr && env[0] != '\0' && env[0] != '0';
  }();
  const bool aperture_tier2 =
      tier2_opt_in && use_apertures && std::cmp_less(num_scenes, hw_cores);
  std::optional<CoordinatorPool> aperture_coord;
  if (aperture_tier2) {
    aperture_coord.emplace(static_cast<std::size_t>(num_scenes));
    SPDLOG_INFO(
        "SDDP Backward [i{}]: aperture Tier-2 ON (num_scenes={} < cores={}) — "
        "aperture chunks dispatched to the work pool",
        gtopt::uid_of(iteration_index),
        num_scenes,
        hw_cores);
  }

  // A stop request ends the pass at the next phase barrier, as the
  // per-scene `backward_pass` / `backward_pass_with_apertures` loops do
  // per phase: every scene has finished the phase step in flight, so the
  // installed (and shared) cuts are valid and no task is left running.
  bool stop_pass = false;

  // Process phases backward: all scenes complete one phase before
  // sharing cuts and moving to the previous phase.
  for (const auto phase_index :
       iota_range<PhaseIndex>(1, num_phases) | std::views::reverse)
  {
    if (stop_pass || should_stop()) {
      SPDLOG_INFO(
          "SDDP Backward [i{}]: cancelled before phase p{} (stop "
          "requested); the cuts already installed are kept",
          gtopt::uid_of(iteration_index),
          uid_of(phase_index));
      out.cancelled = true;
      break;
    }

    // Snapshot each scene's cut-count before this phase step so we
    // can identify newly-added cuts below for cross-scene sharing.
    std::vector<std::size_t> per_scene_before(
        static_cast<std::size_t>(num_scenes), 0);
    for (const auto si : iota_range<SceneIndex>(0, num_scenes)) {
      per_scene_before[to_size(si)] = m_cut_store_.at(si).size();
    }

    // Submit all feasible scenes for this phase step in parallel
    std::vector<BackwardPhaseFuture> futures;
    futures.reserve(num_scenes);

    // The phase-by-phase synchronised path serialises phase steps with
    // futures (line ~1405) — only one phase's tasks are ever in flight
    // — so `SDDPTaskKey` has no per-phase field to differentiate them.
    const auto bwd_req = make_backward_lp_task_req(iteration_index);

    for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
      if (scene_feasible[scene_index] == 0U) {
        continue;
      }
      const int offset = per_scene_cut_count[scene_index];

      // Tier-2 path: driver on the coordinator (off the gated pool), aperture
      // chunks submitted to `pool`.
      if (aperture_tier2) {
        futures.emplace_back(
            scene_index,
            aperture_coord->run_driver(
                [this,
                 scene_index,
                 phase_index,
                 offset,
                 &opts,
                 iteration_index,
                 &pool]
                {
                  return backward_pass_with_apertures_single_phase(
                      scene_index,
                      phase_index,
                      offset,
                      opts,
                      iteration_index,
                      &pool);
                }));
        continue;
      }

      const auto step_fn = [this,
                            scene_index,
                            phase_index,
                            offset,
                            &opts,
                            iteration_index,
                            use_apertures] -> std::expected<int, Error>
      {
        return use_apertures
            ? backward_pass_with_apertures_single_phase(scene_index,
                                                        phase_index,
                                                        offset,
                                                        opts,
                                                        iteration_index,
                                                        /*exec_pool=*/nullptr)
            : backward_pass_single_phase(
                  scene_index, phase_index, offset, opts, iteration_index);
      };
      // Inline fallback on refusal keeps the phase barrier complete.
      futures.emplace_back(scene_index,
                           submit_or_run_inline(pool, step_fn, bwd_req));
    }

    // Wait for all scenes to complete this phase step.  Drain EVERY
    // future before rethrowing an unexpected task exception: an early
    // rethrow would unwind (destroying `per_scene_before`, `futures`,
    // `scene_cuts` and the caller's `opts`) while sibling scene tasks
    // are still running on the pool.
    std::exception_ptr first_exc;
    for (auto& [scene_index, fut] : futures) {
      std::expected<int, Error> step_result;
      try {
        step_result = fut.get();
      } catch (...) {
        if (first_exc == nullptr) {
          first_exc = std::current_exception();
        }
        out.has_feasibility_issue = true;
        continue;
      }
      if (!step_result.has_value()
          && step_result.error().code == ErrorCode::Cancelled)
      {
        // Cooperative stop inside the step (e.g. the re-forward cycle
        // loop): not a failure, the cuts already installed are valid.
        SPDLOG_INFO("SDDP Backward [i{}]: {}",
                    gtopt::uid_of(iteration_index),
                    step_result.error().message);
        stop_pass = true;
        out.cancelled = true;
        continue;
      }
      if (!step_result.has_value()) {
        SPDLOG_WARN("SDDP Backward [i{} s{} p{}]: synchronized step failed: {}",
                    gtopt::uid_of(iteration_index),
                    uid_of(scene_index),
                    uid_of(phase_index),
                    step_result.error().message);
        out.has_feasibility_issue = true;
        continue;
      }
      out.total_cuts += *step_result;
      per_scene_cut_count[scene_index] += *step_result;
    }
    if (first_exc != nullptr) {
      std::rethrow_exception(first_exc);
    }

    // Share optimality cuts generated in this phase step across all scenes.
    // Feasibility cuts are stored but only optimality cuts are shared.
    const auto src_phase_index = previous(phase_index);

    StrongIndexVector<SceneIndex, std::vector<SparseRow>> scene_cuts;
    scene_cuts.resize(num_scenes);

    // Collect newly-added optimality cuts on src_phase_index from
    // each scene's vector using the per-scene-before offsets
    // snapshotted above.  No lock needed — the scene-step barrier
    // (fut.get() loop above) already synchronises.
    for (const auto si : iota_range<SceneIndex>(0, num_scenes)) {
      const auto& cuts = m_cut_store_.at(si);
      for (std::size_t ci = per_scene_before[si]; ci < cuts.size(); ++ci) {
        const auto& sc = cuts[ci];
        if (sc.type != CutType::Optimality) {
          continue;
        }
        if (sc.phase_uid != uid_of(src_phase_index)) {
          continue;
        }
        auto row = SparseRow {
            .lowb = sc.rhs,
            .uppb = LinearProblem::DblMax,
            .scale = sc.scale,
        };
        for (const auto& [col, coeff] : sc.coefficients) {
          row[col] = coeff;
        }
        scene_cuts[si].push_back(std::move(row));
      }
    }

    // Periodic INFO progress every 10 phases on long backward
    // passes — large-case runs have 50 phases × ~80 cells per
    // phase × 2-3s per aperture solve, so the synchronized loop
    // can take many minutes silent.  10 phases ≈ once per minute
    // on a large case, frequent enough for users to see progress without
    // flooding the log on smaller fixtures.
    if (uid_of(phase_index) % 10 == 0) {
      const auto elapsed = std::chrono::duration<double>(
                               std::chrono::steady_clock::now() - bwd_start)
                               .count();
      SPDLOG_INFO(
          "SDDP Backward [i{}]: phase p{} done — {} cut(s) so far, "
          "{:.1f}s elapsed",
          gtopt::uid_of(iteration_index),
          uid_of(phase_index),
          out.total_cuts,
          elapsed);
    }

    // Snapshot post-share row counts on each scene's
    // (scene, src_phase_index) cell so we can attribute newly-added
    // rows to the share broadcast.  `share_cuts_for_phase` adds
    // rows to every destination's LP via `add_cut_row`; the delta
    // tells us how many cuts each scene received.
    std::vector<std::size_t> rows_before_share(
        static_cast<std::size_t>(num_scenes), 0);
    for (const auto si : iota_range<SceneIndex>(0, num_scenes)) {
      rows_before_share[to_size(si)] = planning_lp()
                                           .system(si, src_phase_index)
                                           .linear_interface()
                                           .get_numrows();
    }

    share_cuts_for_phase(src_phase_index, scene_cuts, iteration_index);

    // Per-scene receive count = post - pre on the destination
    // (scene, src_phase_index) cell.
    for (const auto si : iota_range<SceneIndex>(0, num_scenes)) {
      const auto si_sz = to_size(si);
      const auto rows_after = planning_lp()
                                  .system(si, src_phase_index)
                                  .linear_interface()
                                  .get_numrows();
      const auto delta = static_cast<std::ptrdiff_t>(rows_after)
          - static_cast<std::ptrdiff_t>(rows_before_share[si_sz]);
      if (delta > 0) {
        per_scene_cuts_received[si_sz] += delta;
      }
    }

    // ── Per-cell release for src_phase = first phase (last loop iter) ──
    //
    // Cells `(scene, k)` are touched twice in the backward pass: once
    // at iter `phase_index = k+1` as `src` (cut added + resolved +
    // peer cuts via share), and once at iter `phase_index = k` as
    // `target` (apertures clone from it).  The optimal release point
    // is the end of iter k's per-scene worker — handled inside
    // `backward_pass_with_apertures_single_phase`.  The exception is
    // `(scene, 0)`: phase 0 is never a target (the loop stops at
    // `phase_index = 1`), so it must be released here, after
    // `share_cuts_for_phase` writes the last batch of peer cuts.
    if (m_options_.low_memory_mode != LowMemoryMode::off
        && uid_of(src_phase_index) == uid_of(first_phase_index()))
    {
      std::vector<std::future<int>> rel_futures;
      rel_futures.reserve(static_cast<std::size_t>(num_scenes));
      for (const auto si : iota_range<SceneIndex>(0, num_scenes)) {
        rel_futures.push_back(submit_or_run_inline(
            pool,
            [this, si, src_phase_index] -> int
            {
              auto& sys = planning_lp().system(si, src_phase_index);
              sys.release_backend();
              // `share_cell_scales` (no-op when off): one task per
              // cell, after `share_cuts_for_phase` has joined.
              sys.linear_interface().park_released_cell();
              return 0;
            },
            bwd_req));
      }
      for (auto& f : rel_futures) {
        std::ignore = f.get();
      }
    }

    SPDLOG_TRACE(
        "SDDP backward synchronized: phase p{} cuts shared across {} scenes",
        uid_of(src_phase_index),
        num_scenes);
  }

  // `scenes_done` counts scenes, as the forward pass and the per-scene
  // backward path do: under the phase barrier every dispatched scene
  // finishes its backward pass (or is stopped) together, here.
  m_scenes_done_.fetch_add(static_cast<int>(feasible_scenes));

  out.elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now()
                                                - bwd_start)
                      .count();

  // INFO summary: per-scene cut-receive counts.  Distinguishes
  // feasible (own cuts + peer broadcasts) from infeasible (peer
  // broadcasts only) so the user can verify the rollback
  // stall-stop guard's "global cuts grew" condition will be
  // satisfied for the infeasible scenes at the next iteration.
  if (m_options_.cut_sharing != CutSharingMode::none) {
    std::ptrdiff_t infeas_total = 0;
    std::ptrdiff_t infeas_count = 0;
    std::ptrdiff_t feas_total = 0;
    for (const auto si : iota_range<SceneIndex>(0, num_scenes)) {
      const auto si_sz = to_size(si);
      if (scene_feasible[si] == 0U) {
        infeas_total += per_scene_cuts_received[si_sz];
        ++infeas_count;
      } else {
        feas_total += per_scene_cuts_received[si_sz];
      }
    }
    SPDLOG_INFO(
        "SDDP Backward [i{}]: cut sharing — feasible scenes received "
        "{} cut row(s), {} infeasible scene(s) received {} cut row(s) "
        "(rollback stall-stop guard reads global count next iter)",
        gtopt::uid_of(iteration_index),
        feas_total,
        infeas_count,
        infeas_total);
  }

  return out;
}

}  // namespace gtopt
