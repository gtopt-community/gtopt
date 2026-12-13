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

namespace
{
// Per-scene futures are held in plain (non-template) structs, not as
// `std::future<std::expected<T, Error>>` vector elements directly:
// libc++ 22 relocates vector elements under a guard that compares
// `reverse_iterator<element*>`s, and ADL through the element's template
// arguments finds `expected`'s heterogeneous `operator==`, whose
// constraint then depends on itself (hard error).  A non-template
// wrapper has no template arguments to drag `expected` into ADL.
struct ForwardSceneFuture
{
  std::future<std::expected<double, Error>> fut;
};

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
  const auto mode = sim.kappa_warning.value_or(KappaWarningMode::warn);
  if (mode == KappaWarningMode::none) {
    return;
  }

  constexpr double default_kappa_threshold = 1e9;
  const double threshold =
      sim.kappa_threshold.value_or(default_kappa_threshold);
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
  // not change state-variable propagation, which is governed by the
  // separate sddp_state_variable_lookup_mode option (warm_start vs
  // cross_phase) handled in propagate_trial_values.
  //
  // Without it physical_eini falls back to the JSON `eini`, pinning the
  // seepage segment to the construction-time volume regardless of the
  // forward-pass trajectory (on the large hydrothermal case p38 that baseflow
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

auto SDDPMethod::backward_pass_single_phase(SceneIndex scene_index,
                                            PhaseIndex phase_index,
                                            int cut_offset,
                                            const SolverOptions& opts,
                                            IterationIndex iteration_index)
    -> std::expected<int, Error>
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
    // permanent gap plateau on the large hydrothermal case).
    // The forward's `set_coeff` writes are replay-recorded, so the
    // reconstruct above already restores them; re-evaluating here is NOT
    // idempotent (it reads this cell's forward SOLUTION, not the volume
    // the forward evaluated at) and only runs under the legacy
    // `backward_update_lp = true`.
    if (m_options_.backward_update_lp) {
      update_lp_for_phase(scene_index, phase_index);
    }

    // Forward-sampling consistency (`ForwardSamplingMode::resampled`):
    // the cut for this cell must be built from the SAME realization the
    // forward pass simulated.  The forward `update_aperture` bound
    // writes are replay-recorded (a compress reconstruct replays them),
    // but re-applying from the cached id costs one dense bound sweep
    // and makes the invariant explicit — robust against any future
    // update path that rewrites stochastic bounds between the passes.
    // `nullopt` under `persistent` (never set) → byte-identical default.
    if (const auto sampled = phase_states[phase_index].sampled_scene) {
      apply_sampled_realization(scene_index, phase_index, *sampled);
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
    auto tgt_opts = opts;
    const bool bwd_trace = sddp_backward_trace_enabled();
    const auto trace_seed_hash = bwd_trace
        ? trace_hash_basis(phase_states[phase_index].forward_basis)
        : std::uint64_t {0};
    if ((m_options_.basis_cross_mode == BasisCrossMode::forward_to_backward
         || m_options_.basis_cross_mode == BasisCrossMode::full_cross)
        && !phase_states[phase_index].forward_basis.empty()
        && tgt_li.set_basis(phase_states[phase_index].forward_basis))
    {
      // Warm start off the seeded basis: dual simplex + no presolve so the
      // basis is exploited (mirrors the forward seed path).
      tgt_opts.advanced_basis = true;
      tgt_opts.algorithm = LPAlgo::dual;
      tgt_opts.presolve = false;
    }

    const auto t_tgt_resolve = Clock::now();
    const auto r = tgt_li.resolve(tgt_opts);
    dt_tgt_resolve = elapsed_s(t_tgt_resolve);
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
    const auto refreshed_obj = (r.has_value() && tgt_li.is_optimal())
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
          phase_states[phase_index].backward_basis = std::move(*basis);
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
  const StateVariable* src_alpha_svar = nullptr;
  if (const auto ua_uid = gtopt::active_user_alpha_uid(planning_lp())) {
    src_alpha_svar = find_user_alpha_state_var(
        planning_lp().simulation(), scene_index, prev_phase_index, *ua_uid);
  } else {
    src_alpha_svar = find_source_alpha_state_var(
        planning_lp().simulation(), m_options_, scene_index, prev_phase_index);
  }
  const auto src_alpha_col = (src_alpha_svar != nullptr)
      ? src_alpha_svar->col()
      : ColIndex {unknown_index};

  const auto scale_obj = planning_lp().options().scale_objective();
  const auto t_build = Clock::now();

  // ── Strengthened Benders cut (integer_cuts = strengthened) ─────────
  //
  // Gated to cells whose target LP genuinely carries integer columns
  // (integer expansion modules, unit-commitment binaries).  On such a
  // cell the legacy path below is unsound — the target re-solve is a
  // MIP with no reduced costs, so the mirror-based cut degenerates to
  // a flat `α ≥ z_MIP(v̂)` that can overshoot (investigation doc §1).
  // The strengthened builder replaces it with the certified
  // LP-relaxation cut whose intercept is tightened by ONE extra MIP
  // solve (Lagrangian at the LP duals — Theorem SB1 / Corollary SB2 in
  // `docs/analysis/investigations/sddp/sddip_integer_expansion_2026-07.md`).
  // On failure of the LP-relaxation clone solve, fall back to the
  // legacy cut path (today's behaviour).  Pure-LP cells never enter
  // this branch, and `integer_cuts = none` (default) is byte-identical
  // to previous behaviour.
  std::optional<StrengthenedCutResult> strengthened;
  if (m_options_.integer_cuts == IntegerCutsMode::strengthened) {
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
  } else if (gtopt::uid_of(iteration_index) == 0
             && !m_mip_flat_cut_warned_.load(std::memory_order_relaxed))
  {
    // `integer_cuts = none` on an integer-bearing backward cell: the
    // legacy mirror cut is NOT certified — a MIP re-solve has no
    // reduced costs, so the cut degenerates to a flat
    // `α ≥ z_MIP(v̂)` that can overshoot V_MIP away from the trial
    // point (sddip doc §1; soundness review §6b).  One-shot runtime
    // WARN, checked only on the first iteration's backward sweep
    // (which touches every (scene, phase) cell once) so pure-LP runs
    // pay the `has_integer_cols` column scan exactly once per cell.
    auto& tgt_sys = planning_lp().system(scene_index, phase_index);
    tgt_sys.ensure_lp_built();
    if (tgt_sys.linear_interface().has_integer_cols()
        && !m_mip_flat_cut_warned_.exchange(true, std::memory_order_relaxed))
    {
      SPDLOG_WARN(
          "SDDP Backward [s{} p{}]: cell carries integer columns and "
          "integer_cuts=none — backward cuts from MIP re-solves are NOT "
          "certified (flat α ≥ z_MIP can overshoot; sddip doc §1).  Set "
          "sddp_options.integer_cuts_mode=strengthened, or enable "
          "apertures (LP-relaxation cuts).",
          uid_of(scene_index),
          uid_of(phase_index));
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
  if (phase_index) {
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

auto SDDPMethod::run_forward_pass_all_scenes(
    [[maybe_unused]] SDDPWorkPool& pool,
    const SolverOptions& opts,
    IterationIndex iteration_index) -> std::expected<ForwardPassOutcome, Error>
{
  const auto num_scenes = planning_lp().simulation().scene_count();

  m_current_pass_.store(SDDPPass::forward);
  m_scenes_done_.store(0);

  // The user-facing INFO dispatch banner is emitted lower down, after
  // the skip pass has computed how many scenes are terminal-skipped
  // this iteration.  Keep a DEBUG marker here for trace-level tailers
  // who want to see the function entry timestamp.
  SPDLOG_DEBUG("SDDP Forward [i{}]: starting forward dispatch ({} scene(s))",
               gtopt::uid_of(iteration_index),
               num_scenes);

  // Stall-stop guard for `forward_infeas_rollback` — see
  // `docs/analysis/investigations/scene_infeasibility/scene_infeasibility_rollback_plan_2026-04-30.md`
  // §2.4. For every scene that failed last iteration (and had its cuts rolled
  // back), check whether the global stored-cut count has grown since the
  // failure.  If it has (peers contributed cuts via cut sharing or their own
  // backward pass), the scene retries this iter: clear the failure marker so
  // the post-pass hook below can flag a *new* failure if it happens again.  If
  // the global count has not grown, the scene is "stalled" — cuts that arrive
  // only from peers via share_cuts_for_phase aren't tracked in
  // m_cut_store_.scene_cuts (they live as LP rows + replay buffer
  // only), so the global cut count is the right proxy: if zero new
  // cuts have entered the cut store across every scene, no recovery
  // path exists for this stalled scene and we abort cleanly to
  // avoid an infinite-loop.
  // ── Pre-dispatch terminal-skip + restart hook ────────────────────────
  //
  // ``terminal`` is set after a configurable number of consecutive
  // iterations of structurally-infeasible failures (Chinneck filter
  // produces no useful fcut at the same (scene, phase) pair).  When
  // set, the scene's forward pass is skipped this iteration UNLESS
  // fresh cuts have arrived globally since the terminal declaration.
  // This is the cheap proxy for "the LP changed enough to maybe
  // unlock the previously infeasible phase":
  //   * cut_sharing == none: only the failed scene's own backward
  //     pass could change its master, but a terminal scene's backward
  //     never runs — so global growth here ALWAYS means peers added
  //     cuts (which don't help structurally, hence the skip stays
  //     useful in the steady-state).
  //   * cut_sharing != none: peer cuts ARE broadcast to this scene's
  //     master via ``share_cuts_for_phase`` — those cuts can in
  //     principle alter the trial state and unlock the structural
  //     infeasibility.  Restart triggers immediately on global growth
  //     so the scene gets a fresh attempt with the new cuts.
  //
  // ``skip_scene[i]`` controls both dispatch (we don't submit a task)
  // and result-collection (we synthesise an infeasible result).
  // Counts the skipped scenes for the headline log line.
  //
  // Inactive scenes (``"active": 0`` in the JSON) are not skipped
  // here because they have already been filtered out by
  // ``enumerate_active`` in ``simulation_lp.cpp::create_scene_array``
  // — they don't appear in ``m_scene_array_`` and therefore never
  // enter ``iota_range<SceneIndex>(0, num_scenes)``.  The bound
  // math sees only the active subset and the renormalised
  // probabilities (see
  // ``PlanningLP::renormalize_scenario_probabilities``) already
  // sum to 1.0 over that subset.
  std::vector<bool> skip_scene(num_scenes, false);
  std::ptrdiff_t n_skipped_terminal = 0;
  if (m_options_.forward_infeas_rollback) {
    // Under `cut_sharing != none`, peer cuts ARE broadcast to this
    // scene's master via `share_cuts_for_phase`, so the global
    // stored-cut count is a valid proxy for "did anything change in
    // this scene's LP since its last failure".
    //
    // Under `cut_sharing == none`, peer cuts are NOT broadcast — the
    // global count grows linearly with peer activity, but none of those
    // rows reach this scene's master.  Comparing against the global
    // count made the un-terminal trigger fire every iteration, causing
    // a 2-iter ping-pong between TERMINAL and un-terminal that wasted
    // ~7 s of forward-solve per cycle without any chance of success.
    // Compare against this scene's *own* cut store size instead:
    // that's the only delta that can change its master LP outcome
    // under `cut_sharing == none`, and it can only grow if the scene
    // itself solved a backward pass (which terminal-skip prevents),
    // so a TERMINAL-marked scene stays terminal until the run ends —
    // as it should.
    const bool peer_cuts_broadcast =
        m_options_.cut_sharing != CutSharingMode::none;
    const auto current_global_cuts = m_cut_store_.num_stored_cuts();
    const auto cut_count_for = [&](SceneIndex si) -> std::ptrdiff_t
    {
      return peer_cuts_broadcast ? current_global_cuts
                                 : std::ssize(m_cut_store_.at(si));
    };
    std::ptrdiff_t failed_last = 0;
    std::ptrdiff_t stalled = 0;
    for (const auto si : iota_range<SceneIndex>(0, num_scenes)) {
      auto& rs = m_scene_retry_state_[si];

      // ── Terminal-skip restart trigger ──
      if (rs.terminal) {
        const auto snapshot =
            rs.global_cuts_at_last_failure.value_or(std::ptrdiff_t {0});
        const auto current = cut_count_for(si);
        if (current > snapshot) {
          SPDLOG_INFO(
              "SDDP Forward [i{} s{}]: un-terminal — {} new {} cut(s) since "
              "last failure (was at {}, now {}); retrying forward pass",
              gtopt::uid_of(iteration_index),
              uid_of(si),
              current - snapshot,
              peer_cuts_broadcast ? "global" : "own-scene",
              snapshot,
              current);
          rs.terminal = false;
          rs.consecutive_structural_failures = 0;
          rs.global_cuts_at_last_failure.reset();
        } else {
          skip_scene[si] = true;
          ++n_skipped_terminal;
        }
      }

      // ── Existing rollback stall-stop logic ──
      if (!rs.global_cuts_at_last_failure.has_value()) {
        continue;
      }
      ++failed_last;
      if (cut_count_for(si) > *rs.global_cuts_at_last_failure) {
        rs.global_cuts_at_last_failure.reset();  // scene retries
      } else {
        ++stalled;
      }
    }
    // Only abort if every failed-last-iter scene is *non-terminal* and
    // stalled.  Terminal scenes contribute to the skip count instead;
    // the abort path here is the original "no progress at all on any
    // scene" guard, which only fires when we still expect retries to
    // help.
    if (failed_last > 0 && stalled == failed_last && n_skipped_terminal == 0) {
      return std::unexpected(Error {
          .code = ErrorCode::SolverError,
          .message =
              std::format("SDDP: {} scene(s) infeasible at iter {} and "
                          "zero new cuts since their last failure — no "
                          "recovery path (forward_infeas_rollback stall)",
                          stalled,
                          iteration_index),
      });
    }
    if (n_skipped_terminal > 0) {
      SPDLOG_DEBUG(
          "SDDP Forward [i{}]: skipping {} terminal-infeasible scene(s) "
          "(structurally infeasible, no new cuts since last failure)",
          gtopt::uid_of(iteration_index),
          n_skipped_terminal);
    }
  }

  // Rich INFO dispatch banner that mirrors the backward-pass one
  // (`SDDP Backward [iN]: dispatching K/N feasible scene(s) × P
  // phase(s) (cut_sharing=…, apertures=…)`).  Rolling the
  // terminal-skip count + cut_sharing/apertures flags into the same
  // line lets a user tailing the trace immediately see the workload
  // shape without scrolling for the matching backward banner.
  const auto num_phases = planning_lp().simulation().phase_count();
  const auto active_scenes_this_iter =
      static_cast<std::ptrdiff_t>(num_scenes) - n_skipped_terminal;
  SPDLOG_INFO(
      "SDDP Forward [i{}]: dispatching {}/{} active scene(s) × {} phase(s) "
      "(cut_sharing={}, apertures={})",
      gtopt::uid_of(iteration_index),
      active_scenes_this_iter,
      num_scenes,
      num_phases,
      enum_name(m_options_.cut_sharing),
      apertures_label());

  const auto fwd_start = std::chrono::steady_clock::now();
  // Snapshot total stored cuts before the pass.  Forward passes only
  // install feasibility cuts (`store_cut(..., CutType::Feasibility, ...)`
  // at sddp_forward_pass.cpp), so the post-pass delta is exactly the
  // count of fcuts installed across all scenes this attempt.  Used by
  // the simulation retry loop to detect "no progress" attempts.
  const auto cuts_before_pass = m_cut_store_.num_stored_cuts();

  std::vector<ForwardSceneFuture> futures;
  futures.reserve(num_scenes);

  // Forward-pass scene drivers run on the coordinator tier: one dedicated
  // thread per scene, each solving its 51 phases inline (sequential).  This
  // restores true num_scenes-wide parallelism without the shared solver
  // pool's burst-submit dispatch race.  See
  // docs/analysis/sddp-two-tier-workpool-migration.md.
  CoordinatorPool coord {static_cast<std::size_t>(num_scenes)};

  for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
    if (skip_scene[scene_index]) {
      // Terminal-skip: no driver spawned; the result-collection loop
      // below distinguishes this case via ``skip_scene[i]`` and
      // synthesises an infeasible outcome without calling ``.get()``
      // on the (default-constructed, invalid) future.
      futures.emplace_back();
      continue;
    }
    futures.push_back({
        .fut = coord.run_driver(
            [this, scene_index, iteration_index, &opts]
            { return forward_pass(scene_index, opts, iteration_index); }),
    });
  }

  ForwardPassOutcome out;
  out.scene_upper_bounds.resize(num_scenes, 0.0);
  out.scene_feasible.resize(num_scenes, 1);
  StrongIndexVector<SceneIndex, uint8_t> cancelled_scene(
      static_cast<std::size_t>(num_scenes), 0);

  for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
    // Terminal-skip path: scene was declared structurally infeasible
    // on a prior iteration and no fresh cuts have arrived since.  We
    // synthesise an infeasible result without solving any LP — the
    // future at this index is a default-constructed (invalid) one.
    if (skip_scene[scene_index]) {
      out.has_feasibility_issue = true;
      out.scene_feasible[scene_index] = 0;
      m_scenes_done_.fetch_add(1);
      continue;
    }

    auto fwd = futures[scene_index].fut.get();
    auto& rs = m_scene_retry_state_[scene_index];
    if (!fwd.has_value() && fwd.error().code == ErrorCode::Cancelled) {
      // Cooperative stop mid-pass: not an infeasibility.  Leave the
      // retry state alone and exempt the scene from the rollback hook
      // below (its cuts are valid — nothing failed).
      SPDLOG_DEBUG("SDDP Forward [i{} s{}]: {}",
                   gtopt::uid_of(iteration_index),
                   uid_of(scene_index),
                   fwd.error().message);
      out.cancelled = true;
      out.scene_feasible[scene_index] = 0;
      cancelled_scene[scene_index] = 1;
      m_scenes_done_.fetch_add(1);
      continue;
    }
    if (!fwd.has_value()) {
      // DEBUG, not WARN: the per-(scene, phase) elastic-filter WARN
      // already emitted by `forward_pass` carries the same message.
      // The aggregated rollback summary in `run_backward_pass_*`
      // (`SDDP Forward [iN]: rolled back M cut row(s) across K
      // infeasible scene(s) [s1=8 s3=8 …]`) is the user-facing
      // signal; this DEBUG line preserves the per-scene tag for
      // post-mortem with `-T`/`spdlog::set_level(debug)`.
      SPDLOG_DEBUG("SDDP Forward [i{} s{}]: failed: {}",
                   gtopt::uid_of(iteration_index),
                   uid_of(scene_index),
                   fwd.error().message);
      out.has_feasibility_issue = true;
      out.scene_feasible[scene_index] = 0;
      m_scenes_done_.fetch_add(1);

      // ── Terminal-skip detection ──
      // Match on the marker phrase emitted by ``forward_pass`` when
      // the Chinneck filter fails to produce any useful fcut.
      // Substring search is robust to the trailing context (LP file
      // saved markers etc.) and avoids leaking another error code
      // through the public API.
      const bool is_structural =
          fwd.error().message.contains(
              "elastic filter produced no feasibility cut")
          || fwd.error().message.contains("backtrack made no progress");
      if (is_structural) {
        ++rs.consecutive_structural_failures;
        const int threshold = m_options_.terminal_failure_threshold > 0
            ? m_options_.terminal_failure_threshold
            : 2;
        if (!rs.terminal && rs.consecutive_structural_failures >= threshold) {
          rs.terminal = true;
          SPDLOG_WARN(
              "SDDP Forward [i{} s{}]: marking TERMINAL after {} consecutive "
              "structural infeasibilities — will skip until new cuts arrive "
              "globally (current cut store size: {})",
              gtopt::uid_of(iteration_index),
              uid_of(scene_index),
              rs.consecutive_structural_failures,
              m_cut_store_.num_stored_cuts());
        }
      } else {
        // Non-structural failure (e.g. solver timeout, unrecoverable
        // numerical error): reset the counter so a single transient
        // event does not push the scene towards terminal.
        rs.consecutive_structural_failures = 0;
      }
      continue;
    }
    // Success path: forward pass solved through to the last phase.
    // Reset both the consecutive-structural counter (one good run
    // erases the terminal credit) and the terminal flag itself —
    // the scene is healthy.
    rs.consecutive_structural_failures = 0;
    rs.terminal = false;
    // Per-scene UB = Σ forward_objective.  The α-rebase constant c̄ is now
    // folded into the first-phase master LP's native objective offset at
    // boundary-cut load (see `SDDPMethod::initialize_solver`), so the
    // forward-pass sum already carries it through phase 0's `get_obj_value()`.
    // Adding `scene_alpha_offset()` here would double-count.
    out.scene_upper_bounds[scene_index] = *fwd;
    ++out.scenes_solved;
    m_scenes_done_.fetch_add(1);
  }

  // Per-scene rollback hook for `forward_infeas_rollback` — see
  // `docs/analysis/investigations/scene_infeasibility/scene_infeasibility_rollback_plan_2026-04-30.md`
  // §2.3. For every scene S declared infeasible this iteration, drop every cut
  // S has accumulated in the global cut store (both forward-pass fcuts
  // installed during PLP-style backtrack chains and earlier backward-pass
  // optcuts).  Snapshot the global cut count *after* rollback so the next
  // iteration's stall-stop guard measures only new cuts contributed by peers.
  if (m_options_.forward_infeas_rollback) {
    std::ptrdiff_t total_rollback_rows = 0;
    int n_rolled_back = 0;
    // Build a per-scene breakdown for the user-facing log so a 10-
    // scene rollback shows exactly which scenes lost how many cut
    // rows.  Format: "s1=8 s3=8 s6=8 …"
    std::string per_scene_breakdown;
    for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
      if (out.scene_feasible[scene_index] != 0
          || cancelled_scene[scene_index] != 0)
      {
        continue;
      }
      // state_repair (alias plp): feasibility cuts are
      // bound-consistent state-space constraints (slack caps = prev
      // state box), valid independently of the failed trajectory —
      // PLP keeps them for the whole run.  elastic_recursive: the
      // aggregated cuts are exact Benders feasibility cuts, likewise
      // valid regardless of the trajectory that produced them.
      // Exempt both from the rollback; only the trajectory's
      // optimality cuts are dropped.
      const bool keep_fcuts =
          m_options_.elastic_filter_mode == ElasticFilterMode::state_repair
          || m_options_.elastic_filter_mode
              == ElasticFilterMode::elastic_recursive;
      // `forward_infeas_rollback_scope = fcuts_only`: the optimality cuts
      // come from valid subproblem duals and stay valid whatever the
      // trajectory, so only the feasibility cuts are rolled back.
      const bool keep_optcuts =
          m_options_.forward_infeas_rollback_scope == RollbackScope::fcuts_only;
      const auto deleted = m_cut_store_.clear_scene_cuts(
          scene_index, planning_lp(), keep_fcuts, keep_optcuts);
      if (deleted > 0) {
        ++n_rolled_back;
        total_rollback_rows += deleted;
        if (!per_scene_breakdown.empty()) {
          per_scene_breakdown += ' ';
        }
        per_scene_breakdown +=
            std::format("s{}={}", uid_of(scene_index), deleted);
        // fcut debug log — cut-persistence decision: this scene's
        // accumulated cut rows were deleted (forward_infeas_rollback;
        // state_repair / elastic_recursive fcuts are exempt, see
        // `keep_fcuts` above).
        if (m_fcut_log_.enabled()) {
          m_fcut_log_.write(std::format("ROLLBACK iter={} scene={} rows={}",
                                        gtopt::uid_of(iteration_index),
                                        uid_of(scene_index),
                                        deleted));
        }
      }
      // Snapshot the cut count consumable by this scene's master at
      // failure time, so the next iter's restart trigger measures the
      // RIGHT delta (see the symmetric read site in
      // `run_forward_pass_all_scenes`'s skip-pass).  Under
      // `cut_sharing != none`, peer cuts ARE broadcast → snapshot the
      // global count.  Under `cut_sharing == none`, only this scene's
      // own backward cuts can change its master → snapshot its own
      // store size (which after `clear_scene_cuts` is 0).
      const bool peer_cuts_broadcast =
          m_options_.cut_sharing != CutSharingMode::none;
      m_scene_retry_state_[scene_index].global_cuts_at_last_failure =
          peer_cuts_broadcast ? m_cut_store_.num_stored_cuts()
                              : std::ssize(m_cut_store_.at(scene_index));
    }
    if (n_rolled_back > 0) {
      SPDLOG_INFO(
          "SDDP Forward [i{}]: rolled back {} cut row(s) across {} "
          "infeasible scene(s) [{}] (forward_infeas_rollback)",
          gtopt::uid_of(iteration_index),
          total_rollback_rows,
          n_rolled_back,
          per_scene_breakdown);
    }
  }

  out.elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now()
                                                - fwd_start)
                      .count();

  // Post-pass cut count - pre-pass snapshot = fcuts installed this pass.
  // Non-negative because cuts are only added (never removed) during a
  // forward pass under the legacy path; under
  // `forward_infeas_rollback` the rollback hook above may also delete
  // cuts, in which case `cuts_after_pass < cuts_before_pass` is
  // possible — the `max(..., 0)` keeps `n_fcuts_installed` non-negative
  // (the field is consumed only by the simulation retry loop's
  // "no progress" check, where a negative delta should still register
  // as zero progress).
  const auto cuts_after_pass = m_cut_store_.num_stored_cuts();
  out.n_fcuts_installed = static_cast<int>(
      std::max<std::ptrdiff_t>(0, cuts_after_pass - cuts_before_pass));

  m_current_pass_.store(SDDPPass::idle);

  // Only declare the run unrecoverably stuck when ZERO scenes survived AND
  // ZERO feasibility cuts were installed.  When fail-stop scenes installed
  // fcuts on predecessor phases (the documented "scene-level fail-stop"
  // path in sddp_forward_pass.cpp:528-558), those cuts persist in the
  // global cut store and can make the master produce different state
  // outputs in the next iteration.  Aborting here would discard them and
  // contradict the fail-stop design comment ("the next iteration restarts
  // every scene's forward pass from p1 with the freshly accumulated cuts").
  if (out.cancelled) {
    SPDLOG_INFO(
        "SDDP Forward [i{}]: stop requested mid-pass — {} scene(s) "
        "cancelled; iteration discarded (no backward pass, no rollback)",
        gtopt::uid_of(iteration_index),
        std::ranges::count(cancelled_scene, uint8_t {1}));
    return out;
  }

  if (out.scenes_solved == 0 && out.n_fcuts_installed == 0) {
    return std::unexpected(Error {
        .code = ErrorCode::SolverError,
        .message = "SDDP: all scenes infeasible in forward pass "
                   "and no recoverable feasibility cuts were installed",
    });
  }

  return out;
}

bool SDDPMethod::stateless_single_pass_applies() const
{
  // `train` / `stationary` keep the iterating behaviour;
  // `max_iterations = 0` is already a simulation-only run and keeps its
  // own semantics (no convergence claim, no status file).
  if (m_options_.stateless_mode != StatelessMode::automatic
      || m_options_.max_iterations <= 0)
  {
    return false;
  }
  // A level without its simulation pass (cascade intermediate level)
  // trains: the next level reads its bounds and cuts.
  if (m_options_.skip_simulation_pass) {
    return false;
  }
  // The single pass prices every phase on the scene's own data.  The
  // training's lower bound prices the later phases on the backward
  // distribution instead; they agree only when the backward sees what
  // the forward sees: no explicit aperture set or selection (the
  // synthetic per-scenario apertures carry the scene probabilities), no
  // dependent hydrology, persistent forward sampling, no cut sharing
  // across scenes and no user future-cost column.
  const auto& sim = planning_lp().simulation();
  if (m_options_.apertures_requested()) {
    const bool explicit_apertures = !sim.apertures().empty()
        || (m_options_.apertures.has_value() && !m_options_.apertures->empty())
        || m_options_.num_apertures.has_value()
        || std::ranges::any_of(sim.phases(),
                               [](const auto& phase)
                               { return !phase.apertures().empty(); });
    if (explicit_apertures) {
      return false;
    }
  }
  if (m_options_.dependent_hydrology_mode != DependentHydrologyMode::off
      && std::ranges::any_of(sim.phases(),
                             [](const auto& phase)
                             { return phase_has_dependent_hydrology(phase); }))
  {
    return false;
  }
  if (m_options_.forward_sampling != ForwardSamplingMode::persistent
      || (sim.scene_count() > 1
          && m_options_.cut_sharing != CutSharingMode::none)
      || active_user_alpha_uid(planning_lp()).has_value())
  {
    return false;
  }
  return no_state_links_and_no_cuts();
}

bool SDDPMethod::stateless_gap_stop_applies() const
{
  return m_options_.stateless_mode != StatelessMode::stationary
      && no_state_links_and_no_cuts();
}

bool SDDPMethod::no_state_links_and_no_cuts() const
{
  // Any cut in the store or loaded as boundary cuts (hot start, inherited
  // cascade cuts, an intra-level checkpoint, boundary cuts) is a
  // future-cost claim of the run: keep the training so its bounds stay
  // those of the cuts.
  if (num_stored_cuts() > 0 || m_boundary_cuts_loaded_) {
    return false;
  }
  // A resumed level (iterations done before this run, `iteration_cap_base`
  // behind the start index) continues a training: never shortcut it.
  if (m_options_.iteration_cap_base.has_value()
      && m_iteration_offset_ != *m_options_.iteration_cap_base)
  {
    return false;
  }
  // A single state link anywhere (any scene, any phase; fixed state
  // columns included) couples two phases: train.
  return no_state_links();
}

bool SDDPMethod::no_state_links() const
{
  return !m_scene_phase_states_.empty()
      && std::ranges::none_of(m_scene_phase_states_,
                              [](const auto& scene_states)
                              {
                                return std::ranges::any_of(
                                    scene_states,
                                    [](const auto& state)
                                    { return !state.outgoing_links.empty(); });
                              });
}

auto SDDPMethod::run_stateless_pass(const SolverOptions& opts,
                                    IterationIndex iteration_index)
    -> std::expected<ForwardPassOutcome, Error>
{
  const auto num_scenes = planning_lp().simulation().scene_count();
  const auto num_phases = planning_lp().simulation().phase_count();
  const auto num_cells = static_cast<std::size_t>(num_scenes)
      * static_cast<std::size_t>(num_phases);

  m_current_pass_.store(SDDPPass::forward);
  m_scenes_done_.store(0);

  // Driver threads pull cells from a shared counter.  Their number is
  // bounded by the physical cores: each driver keeps at most one cell's
  // backend live (`forward_pass` releases it after the solve under
  // low_memory), and the solves themselves go through the solver pool,
  // which applies its CPU and memory throttles.
  const auto num_drivers = std::min<std::size_t>(
      num_cells, std::max<std::size_t>(1, physical_concurrency()));
  SPDLOG_INFO(
      "{}: stateless pass — {} scene(s) x {} phase(s) solved "
      "independently, then each phase with a successor once more with its "
      "constant future cost ({} driver(s))",
      sddp_log("Sim", gtopt::uid_of(iteration_index)),
      num_scenes,
      num_phases,
      num_drivers);

  const auto fwd_start = std::chrono::steady_clock::now();
  const auto np = static_cast<std::size_t>(num_phases);
  // One slot per cell: the error of a cell that did not solve.
  std::vector<std::optional<Error>> cell_error(num_cells);
  // Round 2 only: the constant future-cost cut installed on the cell just
  // before its re-solve (on the driver that solves it, so at most one
  // backend per driver is live under low_memory).
  std::vector<std::optional<SparseRow>> cell_cut(num_cells);
  const auto ceps = m_options_.cut_coeff_eps;
  // Solve the listed cells, each on its own (window = one phase), in
  // parallel on `num_drivers` driver threads.
  const auto solve_cells = [&](std::span<const std::size_t> cells)
  {
    std::atomic<std::size_t> next {0};
    const auto drive = [&]
    {
      for (auto k = next.fetch_add(1); k < cells.size(); k = next.fetch_add(1))
      {
        const auto cell = cells[k];
        const auto scene_index = SceneIndex {static_cast<Index>(cell / np)};
        const auto phase_index = PhaseIndex {static_cast<Index>(cell % np)};
        if (const auto& cut = cell_cut[cell]; cut.has_value()) {
          // Installed (and recorded for the low-memory replay), not
          // stored: the run writes no cut file, as before.
          planning_lp().system(scene_index, phase_index).ensure_lp_built();
          std::ignore = gtopt::add_cut_row(planning_lp(),
                                           scene_index,
                                           phase_index,
                                           CutType::Optimality,
                                           *cut,
                                           ceps);
        }
        auto res = forward_pass(scene_index,
                                opts,
                                iteration_index,
                                ForwardPhaseWindow {
                                    .first = phase_index,
                                    .last = phase_index,
                                });
        if (!res.has_value()) {
          cell_error[cell] = std::move(res.error());
        }
      }
    };
    const auto drivers = std::min(num_drivers, cells.size());
    CoordinatorPool coord {drivers};
    std::vector<std::future<void>> futures;
    futures.reserve(drivers);
    for (std::size_t i = 0; i < drivers; ++i) {
      futures.push_back(coord.run_driver(drive));
    }
    get_all_futures(futures);
  };

  // ── Round 1: every cell once, α at its bootstrap pin 0 ──
  {
    std::vector<std::size_t> all_cells(num_cells);
    std::ranges::iota(all_cells, std::size_t {0});
    solve_cells(all_cells);
  }

  // ── Round 2: the future cost of every phase ──
  // The phases are independent, so phase p's cost-to-go is the constant
  // Σ_{q>p} z_q.  A trained run reaches exactly that through its
  // constant cuts `α_p ≥ Σ_{q>p} z_q`; install the same rows and
  // re-solve the phases that carry an α, so the
  // phase solutions (α, and the phase objective the solution file
  // reports, e.g. the first phase's = the scene's total cost) are those
  // of a trained run.  Only scenes whose phases all solved.
  {
    const auto& sim = planning_lp().simulation();
    const auto scale_obj = planning_lp().options().scale_objective();
    std::vector<std::size_t> resolve;
    for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
      const auto first_cell = to_size(scene_index) * np;
      if (std::ranges::any_of(std::span {cell_error}.subspan(first_cell, np),
                              [](const auto& err) { return err.has_value(); }))
      {
        continue;
      }
      const auto& phase_states = m_scene_phase_states_[scene_index];
      double future = 0.0;
      bool interior = false;
      for (Index q = num_phases - 1; q > 0; --q) {
        const auto& target = phase_states[PhaseIndex {q}];
        future += target.forward_full_obj_physical;
        interior = interior || target.forward_interior;
        const auto prev_phase_index = PhaseIndex {q - 1};
        const auto* alpha_svar = find_source_alpha_state_var(
            sim, m_options_, scene_index, prev_phase_index);
        if (alpha_svar == nullptr) {
          continue;
        }
        auto cut = build_benders_cut_physical(
            alpha_svar->col(),
            phase_states[prev_phase_index].outgoing_links,
            guarded_cut_intercept(future, interior),
            scale_obj,
            ceps);
        sddp_scut_tag.apply_to(cut);
        cut.variable_uid = uid_of(prev_phase_index);
        cut.context = make_iteration_context(uid_of(scene_index),
                                             uid_of(PhaseIndex {q}),
                                             gtopt::uid_of(iteration_index),
                                             0);
        const auto cell = first_cell + to_size(prev_phase_index);
        cell_cut[cell] = std::move(cut);
        resolve.push_back(cell);
      }
    }
    if (!resolve.empty()) {
      solve_cells(resolve);
    }
  }

  ForwardPassOutcome out;
  out.scene_upper_bounds.resize(num_scenes, 0.0);
  out.scene_feasible.resize(num_scenes, 1);
  for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
    const auto& phase_states = m_scene_phase_states_[scene_index];
    double scene_cost = 0.0;
    bool solved = true;
    for (const auto phase_index : iota_range<PhaseIndex>(0, num_phases)) {
      const auto cell =
          (to_size(scene_index) * static_cast<std::size_t>(num_phases))
          + to_size(phase_index);
      if (const auto& err = cell_error[cell]; err.has_value()) {
        solved = false;
        if (err->code == ErrorCode::Cancelled) {
          out.cancelled = true;
        } else {
          SPDLOG_DEBUG("{}: failed: {}",
                       sddp_log("Sim",
                                gtopt::uid_of(iteration_index),
                                uid_of(scene_index),
                                uid_of(phase_index)),
                       err->message);
        }
        continue;
      }
      scene_cost += phase_states[phase_index].forward_objective;
    }
    m_scenes_done_.fetch_add(1);
    if (!solved) {
      out.has_feasibility_issue = true;
      out.scene_feasible[scene_index] = 0;
      continue;
    }
    out.scene_upper_bounds[scene_index] = scene_cost;
    ++out.scenes_solved;
    SPDLOG_INFO(
        "{}: done, opex={}",
        sddp_log("Sim", gtopt::uid_of(iteration_index), uid_of(scene_index)),
        format_si(scene_cost));
  }
  out.elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now()
                                                - fwd_start)
                      .count();
  m_current_pass_.store(SDDPPass::idle);

  if (!out.cancelled && out.scenes_solved == 0) {
    return std::unexpected(Error {
        .code = ErrorCode::SolverError,
        .message = "SDDP: stateless pass: every scene has a phase that did "
                   "not solve to optimality",
    });
  }
  return out;
}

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

  // Process phases backward: all scenes complete one phase before
  // sharing cuts and moving to the previous phase.
  for (const auto phase_index :
       iota_range<PhaseIndex>(1, num_phases) | std::views::reverse)
  {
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
        m_scenes_done_.fetch_add(1);
        continue;
      }
      if (!step_result.has_value()) {
        SPDLOG_WARN("SDDP backward synchronized: scene {} phase {} failed: {}",
                    scene_index,
                    phase_index,
                    step_result.error().message);
        out.has_feasibility_issue = true;
        m_scenes_done_.fetch_add(1);
        continue;
      }
      out.total_cuts += *step_result;
      per_scene_cut_count[scene_index] += *step_result;
      m_scenes_done_.fetch_add(1);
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
    // on large-case, frequent enough for users to see progress without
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
        "SDDP backward synchronized: phase {} cuts shared across {} scenes",
        src_phase_index,
        num_scenes);
  }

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
  // regardless of cut quality (the large hydrothermal case at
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
    const double lb_si = planning_lp()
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

void SDDPMethod::apply_lower_bound_mode(SDDPIterationResult& ir,
                                        std::span<const uint8_t> scene_feasible)
{
  // #947: every master value is a valid lower bound while the cuts and
  // the α floor are valid, so the best one of this solve is too.  The
  // reported LB (and so the gap, the boundary accounting and the ΔLB
  // stationarity signal, which all read `ir.lower_bound`) is the running
  // maximum under `best`; `lower_bound_raw` keeps the master value.
  ir.lower_bound_raw = ir.lower_bound;
  ir.lower_bound = reported_lower_bound(
      ir.lower_bound_raw, m_best_lower_bound_, m_options_.lower_bound_mode);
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
      bootstrap_pinned = bootstrap_pinned || !has_cut;
    }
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
    if (scene_feasible[scene] != 0U
        && std::cmp_less(Index {scene}, m_scene_phase_states_.size()))
    {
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
    compute_boundary_gap(ir, scene_feasible);
  }
}

void SDDPMethod::compute_boundary_gap(
    SDDPIterationResult& ir, std::span<const uint8_t> scene_feasible) const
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
    if (scene_feasible[scene] == 0U
        || to_size(scene) >= m_scene_phase_states_.size())
    {
      continue;
    }
    const auto& states = m_scene_phase_states_[scene];
    const double phi_s = to_size(last_phase) < states.size()
        ? states[last_phase].forward_future_cost
        : 0.0;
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
  if (bd.active) {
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
  if (eff_gap < -kSddpGapFpEpsilon && eff_gap >= -neg_gap_warn_threshold) {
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
      iteration_index,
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
  // `simulation_ub_check = warn_and_unconverge` cleared the flag: the
  // training converged, the simulated policy did not match it.
  if (m_sim_ub_mismatch_.value_or(false)
      && m_options_.simulation_ub_check
          == SimulationUbCheck::warn_and_unconverge)
  {
    return "simulation_ub_mismatch";
  }
  if (m_stop_requested_.load() || check_sentinel_stop()
      || check_api_stop_request()
      || ProcessControl::instance().stop_requested())
  {
    return "stopped";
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
      .aperture_fcuts = apertures.fcuts,
      .aperture_fcut_fallbacks = apertures.fcut_fallbacks,
      .aperture_fcut_switched = apertures.switched_to_hard,
      .aperture_lb_cuts = apertures.lb_cuts,
      .aperture_skipped_cuts = apertures.skipped_cuts,
      .aperture_renormalised_cuts = apertures.renormalised_cuts,
      .simulation_ub_mismatch = m_sim_ub_mismatch_,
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
