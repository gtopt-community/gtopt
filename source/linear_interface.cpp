/**
 * @file      linear_interface.cpp
 * @brief     LinearInterface implementation — solver-agnostic via SolverBackend
 * @date      Mon Mar 24 09:41:39 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cassert>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <format>
#include <memory>
#include <mutex>
#include <numeric>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <gtopt/confidential_mode.hpp>
#include <gtopt/error.hpp>
#include <gtopt/kappa_mode.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_interface_labels_codec.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_equilibration.hpp>
#include <gtopt/map_reserve.hpp>
#include <gtopt/memory_compress.hpp>
#include <gtopt/path_sandbox.hpp>
#include <gtopt/platform/platform.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

namespace
{

/// Validation gate for "huge bound" notes: values at or beyond the
/// no-bound sentinels must not be flagged.  Cap the solver's infinity at
/// `LinearProblem::DblMax` before applying the 0.999 slack: on
/// finite-sentinel backends (COIN ~1.798e308) the cap is a no-op, while
/// true-IEEE-infinity backends (HiGHS) would otherwise compute
/// `inf * 0.999 = inf` and let the finite DblMax sentinel through as a
/// spurious huge-bound warning on every free column.
[[nodiscard]] constexpr double bound_note_guard(double solver_infinity)
{
  return std::min(solver_infinity, LinearProblem::DblMax) * 0.999;
}

/// True when bound @p v must go through the validation hooks: below the
/// no-bound sentinel guard, OR NaN.  A plain `abs(v) < guard` is false for
/// NaN, which let NaN bounds / RHS bypass validation entirely.
[[nodiscard]] inline bool bound_needs_note(double v, double guard) noexcept
{
  return std::isnan(v) || std::abs(v) < guard;
}

/// True when @p v is a genuine finite bound that may be rescaled.
/// Both the solver infinity (1e20 CPLEX, 1e30 CLP, true IEEE `+inf` on
/// HiGHS >= 1.7) AND the in-memory `DblMax` "no bound" sentinel are
/// treated as infinite.  Testing against the solver infinity alone is
/// wrong on solvers whose infinity is `+inf`: `DblMax < +inf`, so the
/// sentinel got multiplied by `1/row_scale` into a huge-but-finite
/// ~1e303 value that `normalize_bound` (which only maps `>= DblMax`)
/// could no longer recognise as infinite.
[[nodiscard]] constexpr bool is_finite_bound(double v, double solver_infinity)
{
  const double lim = std::min(solver_infinity, LinearProblem::DblMax);
  return v > -lim && v < lim;
}

/// Valid relaxation that lets a cut row drop its LP-space term `a·x`.
///
/// For a row `lb ≤ Σ a_j x_j ≤ ub` with ONE finite side and a column
/// `x ∈ [x_lo, x_up]` (both finite), the finite side moved out by the
/// worst case of `a·x` over the box (`relax_row_for_dropped_term`) gives
/// a row implied by the original: dropping the term never cuts off a
/// point the original row admits.  `bound_factor` maps the
/// LP-space slack to the space `lb` / `ub` are kept in (1 when they are
/// already LP-raw).  Returns false, leaving `lb` / `ub` untouched, when
/// the column has an infinite bound or a zero-width (fixed) box, or the
/// row is free, ranged or an equality: the term is then kept.
[[nodiscard]] bool relax_dropped_cut_term(double a_lp,
                                          double col_lo,
                                          double col_up,
                                          double infy,
                                          double bound_factor,
                                          double& lb,
                                          double& ub) noexcept
{
  const bool lb_finite = is_finite_bound(lb, infy);
  const bool ub_finite = is_finite_bound(ub, infy);
  if (lb_finite == ub_finite) {
    return false;
  }
  if (!is_finite_bound(col_lo, infy) || !is_finite_bound(col_up, infy)) {
    return false;
  }
  // A fixed column (zero-width box) is a transient pin — the alpha
  // bootstrap [0, 0], a trial state — so a relaxation over it would not
  // survive the release of the pin: keep the term.
  if (!(col_up > col_lo)) {
    return false;
  }
  // Worst case of a·x over the column box, in the space of lb / ub
  // (`bound_factor` > 0), via the rule shared with the physical-space
  // `filter_cut_coefficients` (tighter than |a| · max(|lo|, |up|)).
  relax_row_for_dropped_term(
      a_lp * bound_factor, col_lo, col_up, lb_finite, ub_finite, lb, ub);
  return true;
}

/// Bit-for-bit equality of two scale vectors with the same element size
/// (a `StrongIndexVector` against the flat LP's `std::vector`).
template<class A, class B>
[[nodiscard]] bool same_scale_bytes(const A& a, const B& b) noexcept
{
  using VA = A::value_type;
  using VB = B::value_type;
  static_assert(sizeof(VA) == sizeof(VB));
  return a.size() == b.size()
      && (a.empty()
          || std::memcmp(a.data(), b.data(), a.size() * sizeof(VA)) == 0);
}

}  // namespace

// ── Constructors ──

LinearInterface::LinearInterface(std::unique_ptr<SolverBackend> backend,
                                 std::string plog_file)
    : m_backend_(std::move(backend))
    , m_solver_name_(m_backend_ ? std::string(m_backend_->solver_name())
                                : std::string {})
    , m_solver_version_(m_backend_ ? m_backend_->solver_version()
                                   : std::string {})
    , m_log_file_(std::move(plog_file))
{
  if (m_backend_) {
    m_cached_infinity_ = m_backend_->infinity();
    // Resource class from the plugin's declared descriptor (CPU unless the
    // plugin exports `gtopt_solver_resource_descriptor` saying otherwise).
    // Cached so per-solve reads are lock-free; survives backend
    // release/reconstruct (the solver name never changes on an instance).
    m_resource_class_ = SolverRegistry::instance().is_gpu_backed(m_solver_name_)
        ? ResourceClass::gpu
        : ResourceClass::cpu;
  }
}

LinearInterface::LinearInterface(std::string_view solver_name,
                                 const std::string& plog_file)
    : LinearInterface(
          SolverRegistry::instance().create(
              solver_name.empty() ? SolverRegistry::instance().default_solver()
                                  : solver_name),
          plog_file)
{
}

LinearInterface::LinearInterface(std::string_view solver_name,
                                 const FlatLinearProblem& flat_lp,
                                 const std::string& plog_file)
    : LinearInterface(solver_name, plog_file)
{
  load_flat(flat_lp);
  note_flat_non_finite(flat_lp);
}

// ── Backend lifecycle ──

void LinearInterface::cache_and_release()
{
  // Misnomer retained for back-compat: after the primal/dual cache
  // removal this is a pure "cache scalars post-solve" — the backend is
  // dropped only by an explicit `release_backend()`, never automatically
  // inside resolve/initial_solve.  Callers that need sol/rc must read
  // them after resolve and before release_backend.
  if (m_backend_released_) {
    return;
  }

  if (!m_backend_ || !is_optimal()) {
    return;
  }

  // Cache post-solve scalars so that get_status() / get_obj_value() /
  // get_kappa() / get_numrows() / get_numcols() return the same
  // solve-time values regardless of `low_memory_mode` — the live
  // backend is free to recompute (or silently drop) kappa on every
  // query, which breaks `solution.csv` invariance between `off` and
  // `compress` modes (observed on CLP via OSI: `backend->get_kappa()`
  // returned 5e-18 at solve-time but 0 on a later re-query).
  m_cache_.set_obj_value(m_backend_->obj_value());
  if (!m_solve_kappa_read_) {
    m_cache_.set_kappa(backend_kappa());
  }
  m_cache_.set_numrows(get_numrows());
  m_cache_.set_numcols(get_numcols());
  m_cache_.set_is_optimal(/*v=*/true);
}

void LinearInterface::ensure_backend()
{
  if (!m_backend_released_) {
    return;
  }
  // Compress: reconstruct from the saved flat LP snapshot.
  // No warm-start: the barrier method is the default solver algorithm
  // and gains nothing from a starting solution.  The cached col_sol /
  // row_dual remain the source of truth for any pre-solve reader (see
  // `get_col_sol_raw` for the gating logic that prefers the cache
  // until the next resolve refreshes the backend's solution buffer).
  reconstruct_backend();
  // Post-condition mirrors the rebuild branch above.
  if (m_backend_ == nullptr || m_backend_released_) {
    throw std::runtime_error(
        "LinearInterface::ensure_backend: snapshot reconstruct "
        "returned without restoring the backend (m_backend_ is null "
        "or still marked released).  This indicates the snapshot "
        "data is missing or corrupted.");
  }
}

void LinearInterface::release_backend() noexcept
{
  if (m_low_memory_mode_ == LowMemoryMode::off) {
    return;  // No-op: backend stays alive when low_memory is off
  }

  if (m_backend_released_) {
    // Backend already released (e.g. by cache_and_release after resolve).
    // Nothing to do — cached scalars stay, snapshot stays.
    return;
  }

  // Plan §5 — permanent trace instrumentation for the
  // release/reconstruct lifecycle.  Cost is a single atomic
  // level-load when trace is disabled (SPDLOG_TRACE does not evaluate
  // its arguments then, gtopt/logging.hpp), so this stays unconditional.
  try {
    SPDLOG_TRACE(
        "LI release [mode={}]: backend numrows={} numcols={} optimal={} "
        "active_cuts={} pending_coeffs={} pending_rhs={} "
        "pending_coeff_updates_post_revert=0",
        static_cast<int>(m_low_memory_mode_),
        m_backend_ ? get_numrows() : 0,
        m_backend_ ? get_numcols() : 0,
        m_backend_ && is_optimal() ? 1 : 0,
        m_replay_.active_cuts_size(),
        m_replay_.pending_coeffs_size(),
        m_replay_.pending_rhs_size());
  } catch (...) {  // noexcept logging path
  }

  // Cache post-solve scalars for transparent read access.  Full
  // primal/dual vectors are not cached; callers that need them must
  // read before release or trigger ensure_backend() to reload.
  try {
    // Refresh the cached structural counts on EVERY release, optimal or
    // not: `get_numrows()` / `get_numcols()` read them while the backend
    // is released.  Refreshing only after an optimal solve left a cell
    // that was reconstructed to add α columns / dynamic rows / cuts (and
    // released unsolved) reporting the snapshot's counts — the cut
    // loader then numbered the inherited cuts short of their real rows
    // and the cascade forget deleted structural rows (internal #995).
    if (m_backend_) {
      m_cache_.set_numrows(get_numrows());
      m_cache_.set_numcols(get_numcols());
    }
    if (m_backend_ && is_optimal()) {
      // Re-affirm cached optimality.
      m_cache_.set_is_optimal(/*v=*/true);

      // Solution-vector refresh is conditional: only re-read the live
      // backend's primal/dual/reduced-cost buffers when there has been
      // a fresh solve since the last reconstruct.  Otherwise the live
      // buffers are uninitialised (post-`load_flat`, pre-resolve) and
      // overwriting the cache with them silently corrupts the SDDP
      // forward/backward read surface — which is exactly the bug that
      // caused a large hydrothermal case compress mode to diverge from `off`
      // mode at iter ≥1 (zero-padded col_sol propagated via
      // `propagate_trial_values`).  When `!backend_solution_fresh()`
      // the existing cache is the source of truth — leave it alone.
      if (m_cache_.backend_solution_fresh()) {
        m_cache_.set_obj_value(m_backend_->obj_value());
        if (!m_solve_kappa_read_) {
          m_cache_.set_kappa(backend_kappa());
        }

        // Snapshot primal + dual + reduced-cost vectors directly via
        // the SolverBackend span-out API so that read-only consumers
        // (OutputContext, Benders cut assembly, SDDP state
        // propagation) can access the solution without forcing a
        // backend reconstruct + re-solve.  The fill_* path writes
        // straight into our cache buffer — for CPLEX/MindOpt/Gurobi
        // that's the C-API call into LpCache's vectors, no plugin-
        // side scratch touched; for OSI/HiGHS the default fill
        // memcpy's from the live solver pointer.
        const auto ncols_sz = static_cast<size_t>(m_cache_.numcols());
        const auto nrows_sz = static_cast<size_t>(m_cache_.numrows());
        m_backend_->fill_col_sol(m_cache_.col_sol_buffer(ncols_sz));
        m_backend_->fill_col_cost(m_cache_.col_cost_buffer(ncols_sz));
        m_backend_->fill_row_dual(m_cache_.row_dual_buffer(nrows_sz));
      }
      // The cached column bounds (`col_low` / `col_upp`, 16 B per
      // column) have exactly one reader while the backend is released:
      // the physical-space clamp in `get_col_sol()`.  Every other
      // reader runs on a live backend, and `reconstruct_backend()`
      // clears this cache anyway.  When that clamp changes no value
      // (the common case: the solver primal already lies inside its
      // bound box), the released-path unclamped view is bit-identical,
      // so the bounds are pure dead weight until the next solve —
      // drop them.  Cells whose primal does need the clamp keep them.
      if (col_bounds_clamp_is_noop()) {
        m_cache_.clear_col_bounds_cache();
      }
    } else {
      // Non-optimal release: drop any stale primal/dual snapshot so
      // future `get_col_sol()` reads don't return values that belong
      // to a previous LP state (e.g. before `add_row` mutated the
      // system).  Keeps the getter invariant simple: cached vectors
      // are valid iff populated.
      m_cache_.clear_all_solution_vectors();
      // Also flip the cached optimality flag so consumers reading
      // `is_optimal()` post-release see the *current* (non-optimal)
      // status, not a stale `true` left from a prior optimal solve.
      // Without this, `SystemLP::write_out` proceeded past its
      // `if (!is_optimal()) return;` guard on a cell whose backend
      // had been reset, then `OutputContext`'s ctor called
      // `get_col_sol()` which fell through to `backend()` → null
      // unique_ptr deref.  Observed on a large hydrothermal case iter i2
      // post-CONVERGED write_out for cells that were optimal in iter
      // i0/i1 but went non-optimal in i2 (status 2 / no-recovery
      // forward failure → release_backend with `is_optimal()==false`).
      m_cache_.invalidate_optimal_on_mutation();
    }
    // Snapshot/compress: first call compresses the flat LP (one-time,
    // creates a persistent buffer); subsequent calls free the decompressed
    // vectors.
    if (!m_snapshot_holder_.is_compressed()) {
      enable_compression();
    } else {
      clear_flat_lp_vectors(m_snapshot_holder_.snapshot_mut().flat_lp);
    }
    // Also compress the label-metadata vectors.  `noexcept` contract
    // on `release_backend` means we swallow any compression error
    // here; next `generate_labels_from_maps` would fall back to
    // whatever is still live (nothing, by design) — acceptable
    // worst-case is `write_lp` throwing on missing metadata, which
    // the caller is already defensive against.
    try {
      compress_labels_meta_if_needed();
    } catch (...) {
      // Best-effort — proceed with release.
    }
  } catch (...) {
    // Best-effort: proceed with release even if caching fails. The
    // function is noexcept, so swallowing exceptions here is intentional —
    // a failure to cache the solution must not break shutdown ordering.
  }

  // Order matters under async iter-overlap: a concurrent reader
  // (e.g. SDDP state-variable propagation -> `get_numcols` -> ...) might
  // see `m_backend_released_ == false` and then dereference
  // `m_backend_`.  Setting the flag BEFORE resetting the pointer
  // narrows the race window to the load of the flag (a CPU-visible
  // store/load barrier moment) — readers who observe `released==false`
  // can still see a non-null `m_backend_`, and readers who observe
  // `released==true` short-circuit to the cache.  The defensive
  // `!m_backend_` check in `get_numcols` covers the residual window
  // where the flag store hasn't propagated to the reader's CPU but
  // the reset has.
  m_backend_released_ = true;
  m_backend_.reset();
  m_phase_ = LiPhase::BackendReleased;
  m_materialized_.release();
}

void LinearInterface::park_solution_cache() noexcept
{
  // `off` keeps the live backend as the source of truth (the cache holds
  // at most read scratch): nothing to park.  The deferred-load flag
  // `m_backend_released_` alone is not enough, it stays set under `off`.
  if (m_low_memory_mode_ == LowMemoryMode::off || !m_backend_released_
      || m_cache_.storage() == ResidentStorage::memory)
  {
    return;
  }
  try {
    m_cache_.park();
  } catch (const std::exception& e) {
    try {
      SPDLOG_WARN("solution cache stays resident: {}", e.what());
    } catch (...) {  // noexcept logging path
    }
  }
}

bool LinearInterface::intern_cell_scales() noexcept
{
  if (!m_share_cell_scales_ || m_low_memory_mode_ != LowMemoryMode::compress) {
    return false;
  }
  const auto& registry = m_snapshot_holder_.dedup_registry();
  const auto& key = m_snapshot_holder_.dedup_key();
  if (registry == nullptr || key.empty()) {
    return false;
  }
  try {
    auto& sc = m_scaling_;
    sc.col_scales = registry->intern(key, "col_scales", sc.col_scales);
    sc.row_scales = registry->intern(key, "row_scales", sc.row_scales);
    sc.col_cost_scale_types =
        registry->intern(key, "col_cost_scale_types", sc.col_cost_scale_types);
    sc.row_cost_scale_types =
        registry->intern(key, "row_cost_scale_types", sc.row_cost_scale_types);
  } catch (...) {
    return false;  // best effort: the private copies stay valid
  }
  return true;
}

namespace
{
/// Bytes of the vector behind @p ptr when this holder is its only owner.
template<class P>
[[nodiscard]] std::size_t solely_owned_scale_bytes(const P& ptr) noexcept
{
  if (ptr == nullptr || ptr.use_count() != 1) {
    return 0;
  }
  using V = std::remove_cvref_t<P>::element_type;
  return ptr->size() * sizeof(typename V::value_type);
}
}  // namespace

std::size_t LinearInterface::private_scale_bytes() const noexcept
{
  const auto& sc = m_scaling_;
  return solely_owned_scale_bytes(sc.col_scales)
      + solely_owned_scale_bytes(sc.row_scales)
      + solely_owned_scale_bytes(sc.col_cost_scale_types)
      + solely_owned_scale_bytes(sc.row_cost_scale_types);
}

std::size_t LinearInterface::private_row_scale_bytes() const noexcept
{
  return solely_owned_scale_bytes(m_scaling_.row_scales);
}

bool LinearInterface::col_bounds_clamp_is_noop() const noexcept
{
  const auto sol = m_cache_.col_sol();
  const auto low = m_cache_.col_low();
  const auto upp = m_cache_.col_upp();
  if (low.empty() && upp.empty()) {
    return true;
  }
  if (sol.size() != low.size() || sol.size() != upp.size()
      || m_scaling_.col_scales == nullptr)
  {
    return false;
  }
  const auto& scales = *m_scaling_.col_scales;
  const auto n = static_cast<Index>(sol.size());
  // Build the two views exactly as `get_col_sol()` does (cache branch
  // vs released branch) and compare element-wise, bit for bit.
  const ScaledView unclamped {
      sol.data(),
      n,
      scales.data(),
      scales.size(),
      ScaledView::Op::multiply,
  };
  const ScaledView clamped {
      sol.data(),
      n,
      scales.data(),
      scales.size(),
      low.data(),
      n,
      upp.data(),
      n,
      ScaledView::Op::multiply,
  };
  for (std::size_t i = 0; i < sol.size(); ++i) {
    if (std::bit_cast<std::uint64_t>(unclamped[i])
        != std::bit_cast<std::uint64_t>(clamped[i]))
    {
      return false;
    }
  }
  return true;
}

// ── Cache invalidation on LP mutation ──
//
// Called from every public LP-mutation API (add_row / add_col /
// set_coeff / set_*_bound / set_obj_coeffs / reset_from / …) so the
// cached optimality flag and cached primal/dual/reduced-cost vectors
// are dropped the moment the LP changes, in every `low_memory_mode`.
// Readers consult the LI cache exclusively when it is populated, so a
// cache surviving a mid-iteration `add_row` (Benders cut) would hand a
// col_sol that violates the new cut to downstream consumers (SDDP state
// propagation, `physical_eini`, …) and make the backward pass build
// cuts inconsistent with the backend's own state.
//
// Skipped during replay: bulk replay restores recorded state, it is
// not a new mutation.
void LinearInterface::invalidate_cached_optimal_on_mutation() noexcept
{
  if (m_replay_.replaying()) {
    return;
  }
  m_cache_.invalidate_optimal_on_mutation();
  m_cache_.clear_all_solution_vectors();
  m_solution_installed_ = false;
}

void LinearInterface::populate_solution_cache_post_solve() noexcept
{
  // Called from inside `initial_solve` / `resolve` after the backend
  // reports a fresh solve.  Snapshots primal/dual/reduced-cost vectors
  // into the LI cache so downstream readers (OutputContext, Benders
  // cut assembly, SDDP state propagation, write_out, …) all consult
  // the SAME buffer.
  //
  // Plugin-side state: each non-OSI/non-HiGHS backend (CPLEX, MindOpt,
  // Gurobi) holds a small `mutable std::vector<double>` per solution
  // accessor as the C-API write target — the buffer is plain scratch
  // storage with no caching semantics (refilled on every call), and
  // the LI cache below is the single layer that survives across the
  // backend's lifetime.  OSI returns a pointer into the live solver
  // (CLP) and HiGHS into `Highs::getSolution()` — no plugin storage
  // at all in those two.
  //
  // **Off-mode invariant (I6):** under `LowMemoryMode::off` the LI
  // cache MUST stay empty — the live backend is always available and
  // is the sole source of truth; populating a parallel cache would
  // be pure waste (extra alloc + memcpy on every solve, no read-side
  // benefit since backend reads are cheap when the backend is live).
  // Reads under off therefore route directly to `backend()` via the
  // empty-cache fallback in `get_col_sol_raw` / `get_col_cost_raw` /
  // `get_row_dual_raw`.
  //
  // Skip when no backend (defensive) or the just-completed solve was
  // not optimal: in the latter case primal/dual values may be
  // arbitrary and propagating them would corrupt readers that gate on
  // `is_optimal()`.  Cache stays empty until a successful re-solve.
  if (m_low_memory_mode_ == LowMemoryMode::off) {
    return;  // I6: off owns no LI cache
  }
  try {
    if (m_backend_ == nullptr || !m_backend_->is_proven_optimal()) {
      return;
    }
    const auto ncols = static_cast<size_t>(get_numcols());
    const auto nrows = static_cast<size_t>(get_numrows());
    // Span-out fills: backend writes directly into the LI cache
    // buffer without ever touching a plugin scratch (CPLEX/MindOpt/
    // Gurobi C-API call into LpCache vectors) or, for OSI/HiGHS,
    // memcpys from the live solver pointer via the default fill impl.
    // Either way the LI cache is the sole destination — no second copy.
    m_backend_->fill_col_sol(m_cache_.col_sol_buffer(ncols));
    m_backend_->fill_col_cost(m_cache_.col_cost_buffer(ncols));
    m_backend_->fill_row_dual(m_cache_.row_dual_buffer(nrows));
    // Snapshot column bounds too so subsequent `get_col_low_raw` /
    // `get_col_upp_raw` and the `get_col_sol()` clamp path can serve
    // them from the LI cache instead of triggering the backend's
    // pointer-getters (which under CPLEX/MindOpt/Gurobi force
    // allocation of `numcols`-sized scratch vectors `m_collb_` /
    // `m_colub_`).  Same span-out contract as the three solution
    // fillers above — the backend writes directly into the LI buffer.
    m_backend_->fill_col_lower(m_cache_.col_low_buffer(ncols));
    m_backend_->fill_col_upper(m_cache_.col_upp_buffer(ncols));
    m_cache_.set_is_optimal(/*v=*/true);
  } catch (...) {
    // Best-effort: any backend exception leaves the cache in
    // whatever (possibly empty) state it was in.  Caller's
    // `is_optimal()` check will then route through the cached flag
    // and surface a non-optimal status.
  }
}

// ── Low-memory mode ──

void LinearInterface::set_low_memory(LowMemoryMode mode,
                                     CompressionCodec codec) noexcept
{
  m_low_memory_mode_ = mode;
  m_snapshot_holder_.set_codec(codec);

  if (mode == LowMemoryMode::off) {
    // Off mode owns no flat-LP snapshot — the live backend stays
    // alive for the entire run.  Drop any snapshot accumulated under
    // a prior `compress`/`snapshot` configuration.  The LI solution
    // cache (m_cached_col_sol_/_cost_/_dual_) is also reset here so
    // a mode flip from compress→off doesn't carry a stale cached
    // solution forward; it will be re-populated on the next solve
    // by `populate_solution_cache_post_solve` (the LI cache is the
    // single source of truth across all modes after the plugin-cache
    // removal).
    m_snapshot_holder_.clear();
    m_cache_.clear_all_solution_vectors();
    m_cache_.invalidate_optimal_on_mutation();
  }
}

void LinearInterface::freeze_for_cuts(LowMemoryMode mode,
                                      FlatLinearProblem flat_lp,
                                      CompressionCodec codec)
{
  // Pre-conditions: the structural build is done (backend is live or
  // its row count is cached) and no cut has landed yet.  Asserted in
  // debug; production builds short-circuit silently if the caller
  // misuses the API — the legacy three-method dance had no such
  // guards either, so this is strictly a safety upgrade.
  assert(m_replay_.active_cuts().empty()
         && "freeze_for_cuts: cut additions detected before "
            "structural-build commit");

  set_low_memory(mode, codec);
  // Skip the snapshot only for `off` (no reconstruct path).  `compress`
  // (and the legacy `snapshot` alias) genuinely depend on the snapshot
  // to rehydrate the backend.
  if (mode != LowMemoryMode::off) {
    save_snapshot(std::move(flat_lp));
  }
  save_base_numrows();
  m_phase_ = LiPhase::Frozen;
}

void LinearInterface::save_snapshot(FlatLinearProblem flat_lp)
{
  m_snapshot_holder_.snapshot_mut().flat_lp = std::move(flat_lp);
  // The caller snapshots the LP it loaded: the matrix cache is the
  // snapshot plus the overrides recorded from here on.
  m_matrix_cache_stale_ = false;
  m_model_unmirrored_ = nullptr;
  m_model_obj_overrides_.clear();
  m_model_row_bounds_.clear();
}

void LinearInterface::defer_initial_load(FlatLinearProblem flat_lp)
{
  // Skip the initial load_flat() entirely: stash the snapshot,
  // compress immediately if requested, and mark the backend as
  // released so the next ensure_backend() call performs the (sole)
  // load_flat via reconstruct_backend.
  //
  // Pre-seed the cached row/col counts from the flat LP itself so
  // that callers like `save_base_numrows()` (which read
  // `get_numrows()` while the backend is released) get correct
  // values without having to force a reconstruction.
  m_cache_.set_numrows(flat_lp.nrows);
  m_cache_.set_numcols(flat_lp.ncols);
  // Same for the flatten() coefficient statistics: `lp_stats_*()` is read
  // before any cell is touched (SDDP auto `scale_alpha`, the LP stats
  // log), and `load_flat` would otherwise fill it only on the first
  // reconstruct — a compress cell reported 0 where `off` reported the
  // real |A| range.
  copy_lp_stats_from(flat_lp);

  m_snapshot_holder_.snapshot_mut().flat_lp = std::move(flat_lp);
  m_matrix_cache_stale_ = false;
  m_model_unmirrored_ = nullptr;
  m_model_obj_overrides_.clear();
  m_model_row_bounds_.clear();

  if (m_low_memory_mode_ == LowMemoryMode::compress
      && !m_snapshot_holder_.is_compressed())
  {
    enable_compression();
  }

  // The structural LP never reached a backend, but the constructor
  // already opened an EMPTY one (e.g. a full CPLEX environment + an empty
  // problem per cell).  Under a low-memory mode drop it here: the cell is
  // released, `ensure_backend()` → `reconstruct_backend()` → `load_flat()`
  // creates a fresh backend on first touch exactly as after any
  // `release_backend()`.  Keeping it held one idle backend per
  // (scene, phase) cell from the build until the cell's first visit.
  if (m_low_memory_mode_ != LowMemoryMode::off) {
    m_backend_.reset();
  }
  m_backend_released_ = true;
}

void LinearInterface::copy_lp_stats_from(const FlatLinearProblem& flat_lp)
{
  m_stats_.nnz = flat_lp.stats_nnz;
  m_stats_.zeroed = flat_lp.stats_zeroed;
  m_stats_.max_abs = flat_lp.stats_max_abs;
  m_stats_.min_abs = flat_lp.stats_min_abs;
  m_stats_.max_col = flat_lp.stats_max_col;
  m_stats_.min_col = flat_lp.stats_min_col;
  m_stats_.max_col_name = flat_lp.stats_max_col_name;
  m_stats_.min_col_name = flat_lp.stats_min_col_name;
  m_stats_.ranges = flat_lp.stats_ranges;
  m_stats_.row_type_stats = flat_lp.row_type_stats;
}

void LinearInterface::reconstruct_backend()
{
  if (!m_backend_released_ || !m_snapshot_holder_.has_data()) {
    return;
  }

  // Plan §5 trace — record the reconstruct event with replay counts
  // so a `--trace-log` capture can see whether dynamic cols / cuts /
  // coefficient updates are being replayed correctly across cycles.
  SPDLOG_TRACE(
      "LI reconstruct [mode={}]: replaying dynamic_cols={} dynamic_rows={} "
      "active_cuts={}",
      static_cast<int>(m_low_memory_mode_),
      m_replay_.dynamic_cols_size(),
      m_replay_.dynamic_rows_size(),
      m_replay_.active_cuts_size());

  // Level 2: decompress the snapshot
  disable_compression();

  // Mark as not released early to avoid recursion in add_col/add_rows
  m_backend_released_ = false;
  // Backend's solution buffers are zero-padded by `load_flat` and
  // `is_proven_optimal()` returns false until the next resolve.
  // Tell `is_optimal()` / `get_col_sol_raw()` to consult the cache.
  m_cache_.mark_solution_fresh(/*v=*/false);
  // Evict stale column-bound snapshots from the previous solve cycle.
  // Under compress, `populate_solution_cache_post_solve()` captures the
  // LP solver's internal column bounds after every forward/backward solve
  // (including any presolve-tightened finite values) into `m_col_low_` /
  // `m_col_upp_`.  The `ReplayGuard` inside `apply_post_load_replay`
  // suppresses `invalidate_cached_optimal_on_mutation()`, so those stale
  // snapshots would otherwise survive the replay cycle and be returned
  // by `get_col_low_raw()` / `get_col_upp_raw()` — causing
  // `apply_alpha_floor`'s `is_pos_inf` / `is_neg_inf` checks to
  // mis-classify a structurally unbounded state-variable column as
  // bounded, which drives the alpha floor deeply negative and collapses
  // the SDDP upper bound (observed: UB goes negative under 2+ scenarios
  // at cascade level transitions with low_memory_mode=compress).
  m_cache_.clear_col_bounds_cache();

  // 1. Reload the base structural LP.  `share_cell_scales`: scale vectors
  //    that already hold what this load + replay rebuild stay as they are
  //    (possibly shared with the sibling cells) instead of becoming a
  //    private copy again.
  {
    const auto& flat = m_snapshot_holder_.snapshot().flat_lp;
    load_flat_impl(flat, scales_kept_by_reconstruct(flat));
  }

  // 2. Replay persistent SDDP state onto the live backend.
  apply_post_load_replay(m_replay_);
  // Cost and non-equality row-bound writes are not replayed: the rebuilt
  // backend no longer has them, nor does the model view.
  m_model_obj_overrides_.clear();
  m_model_row_bounds_.clear();

  // The cell is materialised until the next `release_backend()`.
  m_materialized_.acquire();

  // 3. Free decompressed flat LP vectors — the data is now in the backend.
  //    The compressed buffer stays valid as persistent cache for next
  //    reconstruction.  No re-compression needed.
  if (m_snapshot_holder_.is_compressed()) {
    clear_flat_lp_vectors(m_snapshot_holder_.snapshot_mut().flat_lp);
  }
  m_phase_ = LiPhase::Reconstructed;
}

void LinearInterface::apply_post_load_replay(const LpReplayBuffer& source)
{
  // Pre-condition: caller has already run `load_flat` and cleared
  // `m_backend_released_` so the add_col/add_rows below don't re-enter
  // `ensure_backend`.
  assert(!m_backend_released_
         && "apply_post_load_replay requires a live backend");

  // Defence-in-depth flag: bulk `add_cols` / `add_rows` already bypass
  // the single-arg auto-record path, but flipping the replay flag on
  // the OWN buffer here makes the invariant explicit ("replay never
  // grows the persistent registries") and keeps the auto-record
  // gate's failure mode safe even if a future refactor re-routes bulk
  // replay through the single-arg API.  We flip OWN, not source's,
  // so concurrent throwaway clones from the same source don't race
  // on the source's flag.
  const LpReplayBuffer::ReplayGuard replay_guard {m_replay_};

  // 1. Replay dynamic columns (typically just alpha — very few).
  //
  // Uses the bulk `add_cols(span)` so the API mirrors the bulk
  // `add_rows` cut-replay below; semantically equivalent to a per-
  // element `add_col(SparseCol)` loop because the bulk variant
  // dispatches column-by-column (no batched CSR insert is exposed
  // by LP backends for columns).  Each `add_col(SparseCol)` extends
  // `m_scaling_.col_scales` when `col.scale != 1.0` — legitimate here
  // because `α` is registered with `scale = scale_alpha`
  // (`sddp_method.cpp:434-453`) and the replay path holds the
  // unique reference to the shared metadata
  // (`detach_for_write(m_scaling_.col_scales)` is a no-op).
  if (!source.dynamic_cols().empty()) {
    (void)add_cols(source.dynamic_cols());
  }

  // 2. Replay structural rows that were added after the snapshot was
  //    taken (e.g. cascade elastic-target constraints).  These must
  //    land BEFORE `save_base_numrows()` so that the structural-vs-
  //    cut boundary counts them as structural — otherwise SDDP cut
  //    accounting (m_base_numrows_) is off by `dynamic_rows.size()`
  //    and `record_cut_deletion` indexes the wrong rows.
  if (!source.dynamic_rows().empty()) {
    add_rows(source.dynamic_rows());
  }

  // 3. Mark the structural-vs-cuts boundary.
  save_base_numrows();

  // 4. Bulk-add active cuts (single efficient call).
  if (!source.active_cuts().empty()) {
    add_rows(source.active_cuts());
  }

  // 5. Replay column-bound overrides.  `load_flat` restored the
  //    snapshot's construction-time bounds, but the SDDP forward
  //    pass had pinned dep_col bounds via `propagate_trial_values`
  //    (`source/benders_cut.cpp:91-101`) on the live backend.
  //    Without this replay, iter-0-backward would solve with
  //    construction-time bounds while off mode (which never
  //    reloads) keeps the propagated pins — producing different
  //    cuts and ultimately the a large hydrothermal case compress LB stall.
  //    Uses the bulk `set_col_bounds_raw` API (one CPXchgbds call
  //    on CPLEX, one HighsLp update on HiGHS) instead of N pairs of
  //    `set_col_lower/upper` virtual dispatches — matters on cases
  //    with many forward-pass dep_col pins (production a large hydrothermal
  //    case). The `ReplayGuard` above already makes the bulk call skip the
  //    per-element `set_pending_col_*` re-record path.
  if (const auto& pending = source.pending_col_bounds(); !pending.empty()) {
    const auto n = pending.size();
    std::vector<ColIndex> idx;
    std::vector<char> lu;
    std::vector<double> values;
    idx.reserve(n * 2U);
    lu.reserve(n * 2U);
    values.reserve(n * 2U);
    for (const auto& [col, bounds] : pending) {
      idx.push_back(col);
      lu.push_back('L');
      values.push_back(bounds.first);
      idx.push_back(col);
      lu.push_back('U');
      values.push_back(bounds.second);
    }
    set_col_bounds_raw(idx, lu, values);
  }

  // 6. Replay raw LP matrix-coefficient overrides issued via
  //    `set_coeff_raw` after the snapshot was taken (HasUpdateLP
  //    elements: ReservoirSeepageLP segment selection,
  //    TurbineProductionFactor, ReservoirDischargeLimit).  Without
  //    this, the aperture path's `clone_from_flat(with_replay=true)`
  //    re-built the LP from the snapshot's construction-time matval
  //    while the source's `update_lp` mutations stayed only on the
  //    pre-release backend → apertures saw construction-time
  //    seepage segment, producing structurally infeasible LPs
  //    against the propagated forward state (a large hydrothermal case p51).
  //    Per-(row, col) raw writes — same cost as the original
  //    `set_coeff_raw` mutations they mirror, just re-issued.
  for (const auto& [rc, v] : source.pending_coeffs()) {
    m_backend_->set_coeff(rc.first, rc.second, v);
  }

  // 7. Replay raw LP RHS overrides issued via `set_rhs_raw` after the
  //    snapshot was taken — companion to step 6 for the row-RHS side
  //    of piecewise constraints (seepage `flow = const + slope·v`,
  //    discharge limit, …).
  for (const auto& [r, v] : source.pending_rhs()) {
    m_backend_->set_row_bounds(r, v, v);
  }
  // 7b. One-sided row bounds (`set_row_low_raw` / `set_row_upp_raw`):
  //     the intercept of a piecewise `<=` row (reservoir discharge
  //     limit) and profile rows.  Without it a reconstructed backend
  //     pairs the replayed slope with the construction-time intercept.
  for (const auto& [r, v] : source.pending_row_low()) {
    m_backend_->set_row_lower(r, normalize_bound(v));
  }
  for (const auto& [r, v] : source.pending_row_upp()) {
    m_backend_->set_row_upper(r, normalize_bound(v));
  }

  // 8. Objective coefficients written after the snapshot
  //    (`set_obj_coeff*_raw`).  Raw LP units, like the backend setter.
  if (const auto dense = source.pending_obj_dense(); !dense.empty()) {
    m_backend_->set_obj_coeffs(dense.data(), static_cast<int>(dense.size()));
  }
  for (const auto& [c, v] : source.pending_obj()) {
    m_backend_->set_obj_coeff(c, v);
  }

  // 9. Integrality changes after the snapshot: `relax_integers` first
  //    (it supersedes every earlier per-column record), then the
  //    per-column `set_integer` / `set_continuous` / `restore_integers`
  //    records in column order.  The LI setters keep
  //    `declared_integer_cols()` in step; the replay guard keeps them
  //    from re-recording.
  if (source.pending_relax_all()) {
    std::ignore = m_backend_->relax_all_integers();
  }
  for (const auto& [c, is_int] : source.pending_integrality()) {
    if (is_int) {
      set_integer(c);
    } else {
      set_continuous(c);
    }
  }

  // No warm-start step: the barrier method (default solver algorithm)
  // gains nothing from a starting solution.  Pre-solve readers of
  // `get_col_sol*()` / `get_row_dual*()` consume the cached vectors
  // via the `m_backend_released_` gate in `get_col_sol_raw`.
}

void LinearInterface::record_dynamic_col(SparseCol col)
{
  m_replay_.record_dynamic_col_if_tracked(std::move(col));
}

const SparseColLabel* LinearInterface::col_label_at(ColIndex idx) const noexcept
{
  if (idx < 0) {
    return nullptr;
  }
  const auto i = static_cast<std::size_t>(idx);
  // Frozen flatten-side metadata, indexed in `[0, flatten_col_count())`.
  // Read the live shared vector when populated; an empty live vector
  // means we are between `release_backend` (which clears it) and the
  // next `load_flat` (which repopulates it from the snapshot).  In
  // that window no consumer reads label metadata: `write_lp` requires
  // a loaded backend, which implies `load_flat` already ran.
  const auto frozen = flatten_col_count();
  if (i < frozen) {
    if (m_labels_.col_labels_meta && i < m_labels_.col_labels_meta->size()) {
      const auto& meta = *m_labels_.col_labels_meta;
      return &meta[i];
    }
    return nullptr;  // structural col whose labels were dropped
  }
  const auto post_offset = i - frozen;
  if (post_offset < m_labels_.post_flatten_col_labels_meta.size()) {
    return &m_labels_.post_flatten_col_labels_meta[post_offset];
  }
  return nullptr;
}

const SparseRowLabel* LinearInterface::row_label_at(RowIndex idx) const noexcept
{
  if (idx < 0) {
    return nullptr;
  }
  const auto i = static_cast<std::size_t>(idx);
  const auto frozen = flatten_row_count();
  if (i < frozen) {
    if (m_labels_.row_labels_meta && i < m_labels_.row_labels_meta->size()) {
      const auto& meta = *m_labels_.row_labels_meta;
      return &meta[i];
    }
    return nullptr;  // structural row whose labels were dropped
  }
  const auto post_offset = i - frozen;
  if (post_offset < m_labels_.post_flatten_row_labels_meta.size()) {
    return &m_labels_.post_flatten_row_labels_meta[post_offset];
  }
  return nullptr;
}

bool LinearInterface::update_dynamic_col_lowb(std::string_view class_name,
                                              std::string_view variable_name,
                                              double new_lowb) noexcept
{
  return m_replay_.update_dynamic_col_lowb(class_name, variable_name, new_lowb);
}

bool LinearInterface::update_dynamic_col_bounds(std::string_view class_name,
                                                std::string_view variable_name,
                                                double new_lowb,
                                                double new_uppb) noexcept
{
  return m_replay_.update_dynamic_col_bounds(
      class_name, variable_name, new_lowb, new_uppb);
}

bool LinearInterface::update_dynamic_col_bounds(std::string_view class_name,
                                                std::string_view variable_name,
                                                Uid variable_uid,
                                                double new_lowb,
                                                double new_uppb) noexcept
{
  return m_replay_.update_dynamic_col_bounds(
      class_name, variable_name, variable_uid, new_lowb, new_uppb);
}

// Private helper for `apply_post_load_replay` (the sole legitimate
// internal caller for the bulk cut-replay path).  Keeps the
// `add_rows(m_active_cuts_)` call self-documenting and gives plan
// step 6 of the lifecycle refactor a single audit point for the
// metadata-tracking invariant fixed earlier (see commit 13a0dd55).
// The general-purpose `add_rows(span)` API stays public for
// `check_solvers - add_rows` (cross-backend bulk-add coverage).
//
// `m_active_cuts_` stores PHYSICAL-SPACE rows (built by
// `build_benders_cut_physical`, then captured by `record_cut_row`
// BEFORE `add_row`'s compose_physical transform).  Bulk `add_rows`
// correctly applies compose_physical (col_scale × elem /
// scale_objective / row_max) when post-flatten + col_scales/equilibration
// are active — matching `add_row`'s per-row behavior.  Under
// `--no-scale` (no col_scales, no equilibration) it tail-calls into
// the bulk `add_rows_raw` fast path instead.
//
// Earlier (commit pre-2026-05-01), `add_rows` was the bulk equivalent
// of `add_row_raw` (no compose_physical), causing the a large hydrothermal case
// 8.86×/iter LB compounding bug under low_memory_mode=compress because
// every reconstruct replayed wrongly-scaled cut rows.  Fixed by
// teaching `add_rows` to dispatch through compose_physical (same gate
// as `add_row`) and adding the new `add_rows_raw` companion for the
// genuinely LP-raw bulk-insert callers.
void LinearInterface::replay_active_cuts()
{
  if (m_replay_.active_cuts().empty()) {
    return;
  }
  add_rows(m_replay_.active_cuts_mut());
}

RowIndex LinearInterface::record_dynamic_row(SparseRow row)
{
  const auto ncuts = m_replay_.active_cuts().size();
  auto at = RowIndex {get_numrows() - 1};
  if (ncuts > 0) {
    at = RowIndex {m_base_numrows_};  // the old first-cut position
    move_last_row_before_cuts(ncuts);
  }
  m_replay_.record_dynamic_row_if_tracked(std::move(row));
  // The live structural/cut boundary follows: `delete_rows` of the cut
  // range, `record_cut_deletion` offsets and the cascade's `clear_all_cuts`
  // read `base_numrows()`, which the reconstruct sets past the replayed
  // dynamic rows.
  if (m_base_numrows_set_) {
    m_base_numrows_ = get_numrows() - static_cast<Index>(ncuts);
  }
  return at;
}

void LinearInterface::move_last_row_before_cuts(std::size_t ncuts)
{
  const Index nrows = get_numrows();
  const Index first = m_base_numrows_;
  const auto last = nrows - 1;
  // Live layout expected: [structural | cuts (ncuts) | new row].
  if (!m_base_numrows_set_ || first + static_cast<Index>(ncuts) != last) {
    throw std::logic_error(std::format(
        "LinearInterface::record_dynamic_row: a structural row added after "
        "{} cut(s) but the live layout is not [structural | cuts | new row] "
        "(base rows {}, rows {}); record it right after its add_row",
        ncuts,
        m_base_numrows_set_ ? std::format("{}", m_base_numrows_)
                            : std::string {"unset"},
        nrows));
  }
  ensure_backend();

  // Live raw bounds of the cut rows: the replay record keeps the cuts as
  // added, later bound edits (one-sided / ranged writes) are restored
  // from the live values below.
  const auto lo_raw = get_row_low_raw();
  const auto up_raw = get_row_upp_raw();
  const auto cut_span = [first, ncuts](std::span<const double> v)
  {
    const auto sub = v.subspan(static_cast<std::size_t>(first), ncuts);
    return std::vector<double>(sub.begin(), sub.end());
  };
  const auto cut_lo = cut_span(lo_raw);
  const auto cut_up = cut_span(up_raw);

  std::vector<int> cut_rows(ncuts);
  std::ranges::iota(cut_rows, static_cast<int>(first));
  {
    // Neither the delete nor the re-add is a model edit: the replay
    // record already holds the cuts, and the row-keyed records are
    // rotated explicitly below.
    const LpReplayBuffer::ReplayGuard guard(m_replay_);
    delete_rows(cut_rows);  // the new row now sits at `first`
    add_rows(m_replay_.active_cuts_mut());
    for (std::size_t k = 0; k < ncuts; ++k) {
      const int r = first + 1 + static_cast<Index>(k);
      m_backend_->set_row_lower(r, cut_lo[k]);
      m_backend_->set_row_upper(r, cut_up[k]);
    }
  }
  m_replay_.rotate_row_before(first, last);
  // Coefficient edits recorded on cut rows: the re-added rows carry the
  // recorded (original) coefficients, so re-apply the edits.
  for (const auto& [rc, v] : m_replay_.pending_coeffs()) {
    if (rc.first.value_of() > first && m_backend_->supports_set_coeff()) {
      m_backend_->set_coeff(static_cast<int>(rc.first.value_of()),
                            static_cast<int>(rc.second.value_of()),
                            v);
    }
  }
  // `model_view` mirror of one-sided / ranged row-bound writes.
  if (!m_model_row_bounds_.empty()) {
    decltype(m_model_row_bounds_) rotated;
    for (const auto& [r, b] : m_model_row_bounds_) {
      const auto i = r.value_of();
      Index ni = i;
      if (i == last) {
        ni = first;
      } else if (i >= first && i < last) {
        ni = i + 1;
      }
      rotated.emplace(RowIndex {ni}, b);
    }
    m_model_row_bounds_.swap(rotated);
  }
  invalidate_cached_optimal_on_mutation();
  m_base_numrows_ = first + 1;
}

void LinearInterface::record_cut_row(SparseRow row)
{
  m_replay_.record_cut_row_if_tracked(std::move(row));
}

void LinearInterface::record_cut_deletion(std::span<const int> deleted_indices)
{
  m_replay_.record_cut_deletion(deleted_indices,
                                static_cast<int>(m_base_numrows_));
}

// ── Compression control ──

void LinearInterface::disable_compression()
{
  if (m_low_memory_mode_ != LowMemoryMode::compress) {
    return;
  }
  m_snapshot_holder_.decompress_if_compressed();
}

void LinearInterface::enable_compression()
{
  if (m_low_memory_mode_ != LowMemoryMode::compress) {
    return;
  }
  const bool was_first_compress = m_snapshot_holder_.compress_if_uncompressed();

  if (was_first_compress) {
    const auto& cbuf = m_snapshot_holder_.snapshot().compressed_lp;
    const auto orig = cbuf.original_size;
    const auto comp = cbuf.data.size();
    // Under cross-scene dedup `comp` is this cell's XOR delta only; the
    // shared per-phase base is reported separately.
    const auto base = cbuf.xor_base ? cbuf.xor_base->data.size() : 0;
    [[maybe_unused]] const auto own_ratio =
        comp > 0 ? static_cast<double>(orig) / static_cast<double>(comp) : 0.0;
    SPDLOG_DEBUG(
        "  snapshot compressed: {} -> {} bytes (+{} shared base) "
        "(ratio {:.2f}x, codec {})",
        orig,
        comp,
        base,
        own_ratio,
        codec_name(cbuf.codec));
    static std::once_flag first_log_flag;
    std::call_once(first_log_flag,
                   [&]
                   {
                     SPDLOG_INFO(
                         "  first snapshot compressed: {} -> {} bytes "
                         "(+{} shared base, codec {})",
                         orig,
                         comp,
                         base,
                         codec_name(cbuf.codec));
                   });
  }
}

// ── Problem name ──

void LinearInterface::set_prob_name(const std::string& pname)
{
  m_backend_->set_prob_name(pname);
}

std::string LinearInterface::get_prob_name() const
{
  // A released (or never-loaded, deferred) cell has no backend.
  return m_backend_ ? m_backend_->get_prob_name() : std::string {};
}

// ── Log file ──

void LinearInterface::set_log_file(std::string_view plog_file)
{
  m_log_file_ = plog_file;
}

void LinearInterface::close_log_handler()
{
  if (m_log_file_.empty()) {
    return;
  }

  if (m_backend_) {
    m_backend_->close_log();
  }

  if (m_log_file_ptr_) {
    (void)std::fflush(m_log_file_ptr_.get());
  }
}

void LinearInterface::open_log_handler(const int log_level)
{
  if (m_log_file_.empty()) {
    return;
  }

  if (!m_log_file_ptr_) {
    const auto file = std::format("{}.log", m_log_file_);
    sandbox_require_write(file, "solver log file");
    m_log_file_ptr_ = log_file_ptr_t(
        std::fopen(file.c_str(), platform::fopen_append_cloexec));

    if (!m_log_file_ptr_) {
      throw std::runtime_error(std::format(
          "failed to open solver log file {} : errno {}", m_log_file_, errno));
    }
  }

  m_backend_->open_log(m_log_file_ptr_.get(), log_level);
}

// ── Clone & warm start ──

LinearInterface LinearInterface::clone(CloneKind kind) const
{
  // Process-global serialisation of the native solver clone; see the
  // thread-safety note on `clone()` in linear_interface.hpp.
  //
  // KEEP THIS LOCK — do not try to remove or narrow it again.  It is
  // required for correctness with CPLEX at least: `CPXcloneprob` touches
  // process-wide solver state, and concurrent native clones crash inside
  // the solver library.  It was also measured to be free: with the
  // default options (manual clone route) it is never taken, and forcing
  // the native route the threads wait on it for at most ~0.02% of the
  // run time.  There is nothing to gain by removing it.
  static std::mutex s_native_clone_mutex;
  const std::scoped_lock native_clone_lock(s_native_clone_mutex);

  // Route through the centralized `backend()` accessor so the source
  // auto-resurrects if released (low_memory_mode != off): the SDDP
  // forward pass may have released the phase backend before the
  // backward/aperture pass clones it.
  //
  // The backend is always cloned independently — solver internals
  // (CPLEX env, HiGHS basis factorisation) are non-reentrant.  Only
  // the metadata structures are subject to `CloneKind` dispatch.
  auto cloned = LinearInterface {backend().clone(), m_log_file_};
  cloned.m_scale_objective_ = m_scale_objective_;
  // Propagate the LP-external objective constant (physical units)
  // so the clone's `get_obj_value()` reports the same algebraic
  // value as the source after re-solve.  Without this, an SDDP
  // clone that solves under the substituted formulation would
  // under-report the obj-value by the substitution offset.
  // Propagate raw-scale obj constant so the clone's
  // `get_obj_value_raw()` matches the source after re-solve.
  cloned.m_scaling_.obj_constant_raw = m_scaling_.obj_constant_raw;
  // SOS2 set count (issue #504).  The cloned backend (CPXcloneprob)
  // already carries the SOS2 declarations natively, but the LI-side
  // counter must follow it explicitly — without this the
  // ``sos2_set_count()`` accessor returns 0 on every native clone
  // even though the cloned solver state is correct.  ``clone_from_flat``
  // re-runs ``load_flat`` which repopulates the counter from
  // ``FlatLinearProblem::sos2_sets`` and therefore does not need this
  // line.
  cloned.m_sos2_set_count_ = m_sos2_set_count_;
  // The member-column record must follow the counter for the same
  // reason: the fix-integers dual-recovery pass pins SOS members via
  // ``sos2_member_cols()`` — a clone with a positive set count but an
  // empty member record would silently skip the pin and republish the
  // freed-λ arbitrage vertex this record exists to prevent.
  cloned.m_sos2_member_cols_ = m_sos2_member_cols_;
  cloned.m_declared_integer_cols_ = m_declared_integer_cols_;
  cloned.m_fast_start_cols_ = m_fast_start_cols_;
  cloned.m_scaling_.equilibration_method = m_scaling_.equilibration_method;
  cloned.m_scaling_.pin_logic_rows = m_scaling_.pin_logic_rows;
  cloned.m_scaling_.drop_tiny_cut_coeffs = m_scaling_.drop_tiny_cut_coeffs;
  cloned.m_scaling_.cut_coeff_raw_rel_eps = m_scaling_.cut_coeff_raw_rel_eps;
  cloned.m_base_numrows_ = m_base_numrows_;
  cloned.m_base_numrows_set_ = m_base_numrows_set_;
  cloned.m_solver_scaling_skip_allowed_ = m_solver_scaling_skip_allowed_;
  cloned.m_log_tag_ = m_log_tag_;
  // A native clone may copy the source's last solution with the model.
  cloned.m_solution_refused_ = m_solution_refused_;
  cloned.m_col_cost_unchecked_ = m_col_cost_unchecked_;
  cloned.m_row_dual_unchecked_ = m_row_dual_unchecked_;
  // Propagate label-maker configuration so clone-side `add_col` /
  // `add_row` honour the source's `LpNamesLevel`.  Without this the
  // default-constructed LabelMaker silently drops to `LpNamesLevel::none`
  // on the clone, breaking name tracking for cuts / slacks added after
  // cloning even when the source had `LpNamesLevel::all`.  The
  // `clone_from_flat` route gets this for free via `load_flat`.
  cloned.m_label_maker_ = m_label_maker_;
  // Propagate the async metadata store + spill key so the clone's `write_lp`
  // can reload label metadata when its inherited live vectors are empty
  // (aperture clones under low-memory + spill — see generate_labels_from_maps).
  cloned.m_labels_.name_store = m_labels_.name_store;
  cloned.m_labels_.spill_key = m_labels_.spill_key;
  // Propagate validation thresholds; stats are intentionally fresh on
  // the clone so each LP tracks only the writes that land on it — except
  // the non-finite tally: the clone copies the matrix, so it inherits any
  // NaN / Inf entry and must refuse to solve as well.
  cloned.m_validation_options_ = m_validation_options_;
  cloned.m_validation_stats_.nan_count = m_validation_stats_.nan_count;
  cloned.m_validation_stats_.first_nans = m_validation_stats_.first_nans;
  // Carry the structural label metadata across so that
  // ``write_lp`` on the clone can synthesise column/row labels for
  // post-mortem diagnostics (e.g. SDDP elastic-clone dumps when the
  // relaxed LP is itself infeasible — see sddp_forward_pass.cpp:641).
  // Without these, ``generate_labels_from_maps`` throws when the
  // first inherited column is asked to produce a label.

  // CloneKind dispatch — per shared_ptr<T> member.  `deep` value-copies
  // each underlying T into a fresh shared_ptr; `shallow` does an atomic
  // incref so source and clone share state.
  if (kind == CloneKind::deep) {
    cloned.m_scaling_.variable_scale_map =
        deep_copy_ptr(m_scaling_.variable_scale_map);
    cloned.m_scaling_.col_scales = deep_copy_ptr(m_scaling_.col_scales);
    cloned.m_scaling_.row_scales = deep_copy_ptr(m_scaling_.row_scales);
    cloned.m_scaling_.col_cost_scale_types =
        deep_copy_ptr(m_scaling_.col_cost_scale_types);
    cloned.m_scaling_.row_cost_scale_types =
        deep_copy_ptr(m_scaling_.row_cost_scale_types);
    cloned.m_labels_.col_labels_meta = deep_copy_ptr(m_labels_.col_labels_meta);
    cloned.m_labels_.row_labels_meta = deep_copy_ptr(m_labels_.row_labels_meta);
    cloned.m_labels_.col_names = deep_copy_ptr(m_labels_.col_names);
    cloned.m_labels_.row_names = deep_copy_ptr(m_labels_.row_names);
    cloned.m_labels_.col_index_to_name =
        deep_copy_ptr(m_labels_.col_index_to_name);
    cloned.m_labels_.row_index_to_name =
        deep_copy_ptr(m_labels_.row_index_to_name);
  } else {  // shallow — atomic incref, source and clone share state
    cloned.m_scaling_.variable_scale_map = m_scaling_.variable_scale_map;
    cloned.m_scaling_.col_scales = m_scaling_.col_scales;
    cloned.m_scaling_.row_scales = m_scaling_.row_scales;
    cloned.m_scaling_.col_cost_scale_types = m_scaling_.col_cost_scale_types;
    cloned.m_scaling_.row_cost_scale_types = m_scaling_.row_cost_scale_types;
    cloned.m_labels_.col_labels_meta = m_labels_.col_labels_meta;
    cloned.m_labels_.row_labels_meta = m_labels_.row_labels_meta;
    cloned.m_labels_.col_names = m_labels_.col_names;
    cloned.m_labels_.row_names = m_labels_.row_names;
    cloned.m_labels_.col_index_to_name = m_labels_.col_index_to_name;
    cloned.m_labels_.row_index_to_name = m_labels_.row_index_to_name;
  }

  // Post-flatten metadata is per-instance (never shared via shared_ptr
  // because each clone records its own disposable additions
  // independently in `m_post_clone_*_metas_`).  But the structural
  // post-flatten history that was already on the source at clone time
  // (alpha, cut rows, cascade elastic constraints) MUST be visible to
  // the clone's `write_lp` / `row_label_at`, otherwise label generation
  // throws on those rows.  Value-copy is cheap: post-flatten size is
  // typically O(handful) on aperture-clone paths (1 alpha + a few
  // installed cuts).  Both deep and shallow clones share the same
  // semantics here — the per-clone divergence happens later when the
  // clone's own `add_col_disposable` / `add_row_disposable` writes
  // land in `m_post_clone_*_metas_`, never back into these vectors.
  cloned.m_labels_.frozen_col_count = m_labels_.frozen_col_count;
  cloned.m_labels_.frozen_row_count = m_labels_.frozen_row_count;
  cloned.m_labels_.post_flatten_col_labels_meta =
      m_labels_.post_flatten_col_labels_meta;
  cloned.m_labels_.post_flatten_row_labels_meta =
      m_labels_.post_flatten_row_labels_meta;
  cloned.m_post_flatten_col_meta_index_ = m_post_flatten_col_meta_index_;
  cloned.m_post_flatten_row_meta_index_ = m_post_flatten_row_meta_index_;

  return cloned;
}

LinearInterface LinearInterface::clone_from_flat(CloneKind kind) const
{
  // Pre-conditions: the manual route reads from
  // `m_snapshot_holder_.snapshot().flat_lp`, which is only populated when
  // `freeze_for_cuts` ran with `LowMemoryMode::compress` (or `snapshot`).
  // The SDDP aperture path decompresses around the backward pass via
  // `DecompressionGuard` (sddp_aperture_pass.cpp:460 / 693), so callers
  // reaching this method during the aperture window are guaranteed a
  // hydrated `flat_lp.matbeg` even though the persistent compressed
  // buffer (`m_snapshot_holder_.is_compressed()`) may still report
  // ``true`` — the buffer is kept alive as a cache by
  // `LowMemorySnapshot::decompress` and survives the rehydrate.  The
  // check below is therefore on the *accessibility* of the flat LP
  // (matbeg populated), not on the secondary compressed cache.
  if (!m_snapshot_holder_.has_data()) {
    throw std::runtime_error(
        "LinearInterface::clone_from_flat: source has no snapshot — call "
        "freeze_for_cuts(LowMemoryMode::compress) on the source first, or "
        "fall back to clone(kind) which uses the backend's native clone.");
  }
  if (m_snapshot_holder_.snapshot().flat_lp.matbeg.empty()) {
    throw std::runtime_error(
        "LinearInterface::clone_from_flat: source flat LP is not "
        "decompressed (matbeg is empty while compressed cache may be "
        "present); decompress first (DecompressionGuard) or fall back "
        "to clone(kind).");
  }

  // Build the clone via load_flat — no backend.clone() call, no
  // process-global solver side effects, no mutex needed.
  LinearInterface cloned {m_solver_name_, m_log_file_};
  cloned.load_flat(m_snapshot_holder_.snapshot().flat_lp);

  // Copy the LI-side runtime fields that load_flat doesn't restore.
  // These are normally inherited by the native clone() path on the
  // line that does `cloned.m_scale_objective_ = m_scale_objective_`
  // etc.  Mirror that block here so the two clone routes produce
  // equivalent state for downstream consumers.
  cloned.m_base_numrows_ = m_base_numrows_;
  cloned.m_base_numrows_set_ = m_base_numrows_set_;
  cloned.m_solver_scaling_skip_allowed_ = m_solver_scaling_skip_allowed_;
  cloned.m_log_tag_ = m_log_tag_;
  // `load_flat` already set `m_label_maker_` from the snapshot, but the
  // source may have changed it via `set_label_maker` after load.  Reapply
  // the source's CURRENT setting so both clone routes are symmetric.
  cloned.m_label_maker_ = m_label_maker_;
  cloned.m_labels_.name_store = m_labels_.name_store;
  cloned.m_labels_.spill_key = m_labels_.spill_key;
  cloned.m_validation_options_ = m_validation_options_;

  // CloneKind dispatch — the metadata side.
  //
  // After `load_flat` the clone owns a freshly-built, value-equal
  // copy of every shared_ptr metadata field (rebuilt from the
  // flat's own embedded copies).  That matches `CloneKind::deep`
  // semantics already, so for `deep` we leave the freshly-loaded
  // metadata in place.
  //
  // For `shallow` we re-link the clone's shared_ptrs to point at
  // the source's pointees — same atomic-incref behaviour as the
  // native shallow clone path — so peak-aperture metadata memory
  // stays at one shared copy across N concurrent clones rather
  // than N independent copies.
  if (kind == CloneKind::shallow) {
    cloned.m_scaling_.variable_scale_map = m_scaling_.variable_scale_map;
    cloned.m_scaling_.col_scales = m_scaling_.col_scales;
    cloned.m_scaling_.row_scales = m_scaling_.row_scales;
    cloned.m_scaling_.col_cost_scale_types = m_scaling_.col_cost_scale_types;
    cloned.m_scaling_.row_cost_scale_types = m_scaling_.row_cost_scale_types;
    cloned.m_labels_.col_labels_meta = m_labels_.col_labels_meta;
    cloned.m_labels_.row_labels_meta = m_labels_.row_labels_meta;
    cloned.m_labels_.col_names = m_labels_.col_names;
    cloned.m_labels_.row_names = m_labels_.row_names;
    cloned.m_labels_.col_index_to_name = m_labels_.col_index_to_name;
    cloned.m_labels_.row_index_to_name = m_labels_.row_index_to_name;
  }

  // Current-state replay: borrow the source's replay buffer and
  // re-apply it so the clone matches the SOURCE's live backend state
  // (post-snapshot α col, installed cuts, forward-pass-pinned bounds,
  // raw coefficient/RHS overrides) instead of the snapshot-frozen
  // state.  This gives elastic / forward-pass callers a parallel-safe
  // equivalent of `clone()` without needing the native CPXcloneprob
  // mutex.
  //
  // The `add_cols` / `add_rows` calls inside `apply_post_load_replay`
  // register their own post-flatten metadata entries on the clone, so
  // we deliberately do NOT copy `m_post_flatten_*_metas_` from the
  // source here — copying first would double-register every entry,
  // tripping the duplicate-detection guard in `track_col_label_meta`
  // and producing observable infeasibility on elastic / aperture
  // clones (the 2026-05-08 "relaxed clone infeasible" regression).
  //
  // The borrow is intentionally read-only — the source's `m_replay_`
  // must stay intact for its own future replays (e.g. the next
  // `release_backend` → `reconstruct_backend` cycle).
  cloned.apply_post_load_replay(m_replay_);
  // After the initial replay, the clone is a "throwaway" instance: it
  // is owned by one chunk task and destroyed at end-of-task; its
  // replay buffer is never re-applied to any backend.  Subsequent
  // mutations (e.g. dense `update_aperture` bound writes in the
  // aperture inner loop) don't need to be recorded.  Flipping this
  // flag short-circuits the per-mutation recording in
  // `set_col_low/upp_raw`, `add_col`, etc.
  cloned.m_is_throwaway_clone_ = true;

  // Stats are post-construction counters — bounds/coefficients written
  // by `load_flat` and `apply_post_load_replay` are reconstruction
  // events, not new observations; the source already counted them.
  // Reset so the clone tracks only writes that land on it post-clone.
  // Mirrors the plugin route (`clone()`), where `backend().clone()`
  // bypasses `note_*` entirely and the freshly-constructed clone's
  // counters start at zero by definition.
  cloned.m_validation_stats_ = {};
  // ...but the non-finite tally describes the copied matrix itself, so it
  // carries over (the clone must refuse to solve too).
  cloned.m_validation_stats_.nan_count = m_validation_stats_.nan_count;
  cloned.m_validation_stats_.first_nans = m_validation_stats_.first_nans;

  return cloned;
}

// ── Load ──

void LinearInterface::note_flat_non_finite(const FlatLinearProblem& flat_lp)
{
  const auto& nf = flat_lp.non_finite;
  if (nf.count == 0 || !m_validation_options_.effective_enable()) {
    return;
  }
  for (const auto& e : nf.entries) {
    m_validation_stats_.note_nan(
        e.value, e.kind, e.location, m_validation_options_);
  }
  // Entries past the record cap: counted, not logged one by one.
  m_validation_stats_.nan_count += nf.count - nf.entries.size();
}

void LinearInterface::load_flat(const FlatLinearProblem& flat_lp)
{
  throw_if_capturing("load_flat");
  load_flat_impl(flat_lp, ScaleKeep {});
  // A held snapshot (if any) no longer describes the backend until the
  // caller snapshots this LP (`save_snapshot`).  The reconstruct path
  // calls `load_flat_impl` directly and keeps the cache.
  m_matrix_cache_stale_ = true;
}

auto LinearInterface::scales_kept_by_reconstruct(
    const FlatLinearProblem& flat_lp) const noexcept -> ScaleKeep
{
  ScaleKeep keep {};
  if (!m_share_cell_scales_) {
    return keep;
  }
  const auto& sc = m_scaling_;
  keep.col_cost_scale_types = sc.col_cost_scale_types
      && same_scale_bytes(*sc.col_cost_scale_types,
                          flat_lp.col_cost_scale_types);
  keep.row_cost_scale_types = sc.row_cost_scale_types
      && same_scale_bytes(*sc.row_cost_scale_types,
                          flat_lp.row_cost_scale_types);
  // Rows: the replay re-adds dynamic rows and cuts with scales computed
  // on insertion — keep only when there is none to re-add.
  keep.row_scales = sc.row_scales && m_replay_.dynamic_rows().empty()
      && m_replay_.active_cuts().empty()
      && same_scale_bytes(*sc.row_scales, flat_lp.row_scales);
  // Columns: `load_flat` installs the flat-LP scales, then the replay
  // re-adds the dynamic columns (α, ...) at `ncols + i`, each non-unit
  // scale through `set_col_scale` (which pads with 1.0).
  if (sc.col_scales) {
    const auto& cur = *sc.col_scales;
    const auto& dyn = m_replay_.dynamic_cols();
    const auto base = static_cast<std::size_t>(flat_lp.ncols);
    const auto n0 = flat_lp.col_scales.size();
    std::size_t expected_size = n0;
    for (std::size_t i = 0; i < dyn.size(); ++i) {
      if (dyn[i].scale != 1.0) {
        expected_size = std::max(expected_size, base + i + 1);
      }
    }
    bool same = n0 <= base && cur.size() == expected_size
        && (n0 == 0
            || std::memcmp(
                   cur.data(), flat_lp.col_scales.data(), n0 * sizeof(double))
                == 0);
    for (std::size_t j = n0; same && j < expected_size; ++j) {
      const auto i = j - std::min(j, base);  // dynamic index when j >= base
      const double want = (j >= base && i < dyn.size() && dyn[i].scale != 1.0)
          ? dyn[i].scale
          : 1.0;
      same = std::bit_cast<std::uint64_t>(cur.data()[j])
          == std::bit_cast<std::uint64_t>(want);
    }
    keep.col_scales = same;
  }
  return keep;
}

void LinearInterface::load_flat_impl(const FlatLinearProblem& flat_lp,
                                     ScaleKeep keep)
{
  // Recreate backend if it was released (low-memory mode reconstruction).
  if (!m_backend_) {
    m_backend_ = SolverRegistry::instance().create(m_solver_name_);
  }

  // Keep the cached infinity in sync with whatever backend is live now.
  m_cached_infinity_ = m_backend_->infinity();

  m_backend_->set_prob_name(flat_lp.name);

  // Count every backend load_problem call so the end-of-run report can
  // distinguish normal-mode (1×) from low-memory reconstruction (N×).
  ++m_solver_stats_.load_problem_calls;

  m_backend_->load_problem(flat_lp.ncols,
                           flat_lp.nrows,
                           flat_lp.matbeg.data(),
                           flat_lp.matind.data(),
                           flat_lp.matval.data(),
                           flat_lp.collb.data(),
                           flat_lp.colub.data(),
                           flat_lp.objval.data(),
                           flat_lp.rowlb.data(),
                           flat_lp.rowub.data());

  // Preserve global objective scale factor from flatten().
  m_scale_objective_ = flat_lp.scale_objective;

  // Preserve the LP-external objective constant (LP raw scale) from
  // the flat LP.  `LinearProblem::add_obj_constant` accumulates in
  // physical units; `flatten()` divides by `scale_objective` so the
  // value stored here is already on the same raw basis as the
  // solver's reported value — `get_obj_value_raw()` then composes
  // them with a plain add.
  m_scaling_.obj_constant_raw = flat_lp.obj_constant_raw;

  // Hand the LP-external objective constant to the backend's NATIVE objective
  // offset so the solver's reported objective (and, critically, its MIP
  // relative-gap) already includes it.  ABSOLUTE set — the raw constant is the
  // running total, not a delta.  This re-establishes the offset on every
  // (re)load, including the compress/low-memory reconstruct path where the
  // backend is created fresh (default no-op until this call).
  m_backend_->set_obj_offset(m_scaling_.obj_constant_raw);

  // Install a scale vector from the flat LP.  `keep`: it already holds
  // exactly that (+ the replay's re-adds), leave it — possibly shared with
  // the sibling cells (`share_cell_scales`).  A shared vector being
  // replaced gets a fresh one instead of a copy-on-write copy that the
  // assign would overwrite at once.
  const auto install = [this](auto& ptr, const auto& src, bool kept)
  {
    if (kept) {
      return;
    }
    using T = std::remove_cvref_t<decltype(ptr)>::element_type;
    if (m_share_cell_scales_ && ptr && ptr.use_count() > 1) {
      auto fresh = std::make_shared<T>();
      fresh->assign(src.begin(), src.end());
      ptr = std::move(fresh);
      return;
    }
    detach_for_write(ptr).assign(src.begin(), src.end());
  };

  // Preserve per-column scale factors from LinearProblem.
  install(m_scaling_.col_scales, flat_lp.col_scales, keep.col_scales);

  // Preserve per-row equilibration scale factors (empty when disabled).
  install(m_scaling_.row_scales, flat_lp.row_scales, keep.row_scales);

  // Preserve per-column / per-row objective time-basis (Power / Energy /
  // Raw) so OutputContext can choose the inverse cost-factor family per
  // element when reading reduced costs / duals back to physical units.
  install(m_scaling_.col_cost_scale_types,
          flat_lp.col_cost_scale_types,
          keep.col_cost_scale_types);
  install(m_scaling_.row_cost_scale_types,
          flat_lp.row_cost_scale_types,
          keep.row_cost_scale_types);

  // Persist the equilibration method so the follow-up PR that migrates
  // Benders cut construction to physical accessors can apply the same
  // per-row scaling to post-build cut rows as the structural build did.
  m_scaling_.equilibration_method = flat_lp.equilibration_method;
  m_scaling_.pin_logic_rows = flat_lp.pin_logic_rows;
  m_scaling_.drop_tiny_cut_coeffs = flat_lp.drop_tiny_cut_coeffs;
  m_scaling_.cut_coeff_raw_rel_eps = flat_lp.cut_coeff_raw_rel_eps;

  // Preserve VariableScaleMap for dynamic column auto-scaling.
  // `detach_for_write` is a no-op here in practice (load_flat runs
  // on the source LP before any clones exist), but the helper
  // guarantees correctness if a future caller reorders the lifecycle.
  detach_for_write(m_scaling_.variable_scale_map) = flat_lp.variable_scale_map;

  // Preserve LabelMaker so dynamically added cols/rows after load_flat()
  // use the same LpNamesLevel as the original flatten() call.
  m_label_maker_ = flat_lp.label_maker;

  // Preserve label-only metadata for every structural col/row so
  // `generate_labels_from_maps` can synthesise real gtopt labels on
  // demand (e.g. at `write_lp` time) without requiring names to have
  // been enabled at flatten.  The overhead is comparable to
  // `colnm`/`rownm` but carries structured fields rather than already-
  // formatted strings.
  //
  // `load_flat` is the SOLE writer of the frozen flatten-side metadata
  // vectors.  Post-`load_flat`, every `add_col` / `add_row` writes into
  // `m_post_flatten_*_labels_meta_` instead, leaving the frozen vectors
  // structurally invariant for the lifetime of the LinearInterface (or
  // until the next `load_flat` for a new structural build).  Clear
  // the post-flatten vectors here so a reload (compress reconstruct)
  // starts from a clean slate; `apply_post_load_replay` re-populates
  // them from
  // `m_dynamic_cols_` / `m_active_cuts_` immediately after load_flat
  // returns.
  //
  // Alias, never copy: the vectors live in the flat LP's immutable
  // `FlatLpMeta`, which the retained snapshot (off mode) also holds, so
  // the LI and the snapshot share one copy.  The aliasing `shared_ptr`
  // keeps the whole `FlatLpMeta` alive for as long as the LI needs it.
  if (const auto& meta = flat_lp.label_meta;
      meta != nullptr && !m_share_label_meta_)
  {
    // `share_label_meta = false`: the previous per-LI deep copy.
    m_labels_.col_labels_meta =
        std::make_shared<const std::vector<SparseColLabel>>(
            meta->col_labels_meta);
    m_labels_.row_labels_meta =
        std::make_shared<const std::vector<SparseRowLabel>>(
            meta->row_labels_meta);
  } else if (meta != nullptr) {
    m_labels_.col_labels_meta =
        std::shared_ptr<const std::vector<SparseColLabel>>(
            meta, &meta->col_labels_meta);
    m_labels_.row_labels_meta =
        std::shared_ptr<const std::vector<SparseRowLabel>>(
            meta, &meta->row_labels_meta);
  } else {
    m_labels_.col_labels_meta =
        std::make_shared<const std::vector<SparseColLabel>>();
    m_labels_.row_labels_meta =
        std::make_shared<const std::vector<SparseRowLabel>>();
  }
  m_labels_.post_flatten_col_labels_meta.clear();
  m_labels_.post_flatten_row_labels_meta.clear();
  m_post_flatten_col_meta_index_.clear();
  m_post_flatten_row_meta_index_.clear();
  // Frozen/post-flatten boundary = the structural size, independent of
  // whether label metadata was kept (see `LpLabelStore::frozen_col_count`).
  m_labels_.frozen_col_count = static_cast<std::size_t>(flat_lp.ncols);
  m_labels_.frozen_row_count = static_cast<std::size_t>(flat_lp.nrows);

  // The flat LP carries the authoritative structural labels.  Drop any
  // stale compressed buffer left over from a previous release_backend()
  // cycle so `ensure_labels_meta_decompressed()` doesn't later try to
  // overlay outdated metadata on top of the freshly-loaded vectors.
  m_labels_.col_labels_meta_compressed = {};
  m_labels_.row_labels_meta_compressed = {};
  m_labels_.col_labels_meta_count = 0;
  m_labels_.row_labels_meta_count = 0;

  // Preserve coefficient statistics computed during flatten().
  copy_lp_stats_from(flat_lp);

  // A non-empty `colint` means the model genuinely requires a MIP solve
  // (LP-relaxed builds drop `is_integer` upstream, e.g. Commitment
  // `relax` / continuous phases).  Loading integer columns into an
  // LP-only backend used to "succeed" and then silently produce a
  // zero-dispatch solution with status -1 — fail loudly instead.
  if (!flat_lp.colint.empty() && !m_backend_->supports_mip()) {
    const auto msg = std::format(
        "Solver '{}' is LP-only but the problem has {} integer column(s) "
        "(e.g. unit-commitment binaries).  Pick a MIP-capable solver "
        "(--solver cbc/highs/cplex or the solver_name option), or relax "
        "the integrality (e.g. Commitment `relax: true`).",
        m_solver_name_,
        flat_lp.colint.size());
    SPDLOG_CRITICAL(msg);
    throw std::runtime_error(msg);
  }
  for (const auto i : flat_lp.colint) {
    m_backend_->set_integer(i);
  }
  // Declared-integrality record (see `declared_integer_cols()`): reset so
  // a reconstruct-time reload does not accumulate duplicates.
  m_declared_integer_cols_.assign(flat_lp.colint.begin(), flat_lp.colint.end());
  std::ranges::sort(m_declared_integer_cols_);
  const auto dup = std::ranges::unique(m_declared_integer_cols_);
  m_declared_integer_cols_.erase(dup.begin(), dup.end());

  // SOS2 sets (issue #504 L-secant chord).  Forward each set to the
  // backend after the integer-column flips so that columns
  // participating in SOS2 land in the backend with their final
  // continuous/integer type before the SOS declaration references
  // them.  Backends without SOS2 (CBC/OSI, default-throw) raise a
  // structured error from SolverBackend::add_sos2 — see that
  // method's docstring for the support matrix.  Track the count
  // unconditionally for ``sos2_set_count()`` so the issue #504
  // tests can observe the schema → LP-build → backend forward path
  // without invoking a solver-specific SOS2 query API.
  // The flattened member record mirrors exactly the sets forwarded
  // below (vacuous size < 2 sets skipped).  It feeds the fix-integers
  // dual-recovery pass: SOS members are CONTINUOUS columns and the SOS
  // declaration is inert in a pure LP re-solve, so
  // `fix_integers_and_resolve` must pin them to the MIP incumbent
  // explicitly (see `SolverBackend::fix_mip_and_resolve_duals`).
  // Cleared first so a reconstruct-time reload does not accumulate
  // duplicates.
  m_sos2_set_count_ = 0;
  m_sos2_member_cols_.clear();
  for (const auto& set : flat_lp.sos2_sets) {
    if (set.size() < 2) {
      continue;
    }
    m_backend_->add_sos2(std::span<const int> {set.data(), set.size()});
    m_sos2_member_cols_.insert(
        m_sos2_member_cols_.end(), set.begin(), set.end());
    ++m_sos2_set_count_;
  }

  // Fast-start commitment columns for the `pricing_mode = "fast_start"`
  // pricing LP (see `solve_pricing_lp`).  Sorted + deduplicated for the
  // binary-search membership test; cleared first so a reconstruct-time
  // reload does not accumulate duplicates.
  m_fast_start_cols_.assign(flat_lp.fast_start_cols.begin(),
                            flat_lp.fast_start_cols.end());
  std::ranges::sort(m_fast_start_cols_);
  {
    const auto dup = std::ranges::unique(m_fast_start_cols_);
    m_fast_start_cols_.erase(dup.begin(), dup.end());
  }

  // Build name maps — clear first so reconstruction doesn't accumulate
  // duplicates from a previous load_flat() call.
  const auto build_name_map = []<typename IndexType>(const auto& names_vec,
                                                     auto& name_map,
                                                     auto& index_to_name)
  {
    name_map.clear();
    index_to_name.assign(names_vec.begin(), names_vec.end());
    name_map.reserve(names_vec.size());

    for (const auto [i, name] : enumerate<IndexType>(names_vec)) {
      if (!name.empty()) {
        name_map.emplace(name, i);
      }
    }
  };

  if (!flat_lp.colnm.empty()) {
    build_name_map.template operator()<ColIndex>(
        flat_lp.colnm,
        detach_for_write(m_labels_.col_names),
        detach_for_write(m_labels_.col_index_to_name));
  }

  if (!flat_lp.rownm.empty()) {
    build_name_map.template operator()<RowIndex>(
        flat_lp.rownm,
        detach_for_write(m_labels_.row_names),
        detach_for_write(m_labels_.row_index_to_name));
  }
}

// ── Time limit ──

void LinearInterface::set_time_limit(double /*time_limit*/)
{
  // Time limit is now handled via apply_options() in the backend.
  // This method is kept for API compatibility but is a no-op.
  // Use SolverOptions::time_limit instead.
}

// ── Column operations ──

ColIndex LinearInterface::add_col(const std::string& name,
                                  double collb,
                                  double colub)
{
  throw_if_capturing("add_col");
  // Ensure the backend is live before we touch it.  Under
  // `LowMemoryMode::compress`, `m_backend_` may have been released;
  // `ensure_backend()` lazily reconstructs it from the snapshot.  The
  // assert doubles as a hint to clang-static-analyzer, which otherwise
  // can't see through the reconstruct path and flags every subsequent
  // `m_backend_->…` as a potential null dereference.
  ensure_backend();
  assert(m_backend_ != nullptr);
  const auto index = m_backend_->get_num_cols();
  const auto col = ColIndex {index};

  // Validation hooks (Phase 2): note each finite bound; sentinels
  // (±solver_infinity) are skipped by `note_bound` itself via its
  // `std::isfinite` guard, but the explicit `solver_infinity` cap
  // also catches DblMax-style sentinels passed from CLI tests.
  // note_bound's deferred-format overload skips the std::format
  // allocation entirely on the hot path: every well-conditioned bound
  // returns at the threshold check before touching `col`.
  if (m_validation_options_.effective_enable()) {
    const double infy_guard = bound_note_guard(m_backend_->infinity());
    if (bound_needs_note(collb, infy_guard)) {
      m_validation_stats_.note_bound(collb, col, m_validation_options_);
    }
    if (bound_needs_note(colub, infy_guard)) {
      m_validation_stats_.note_bound(colub, col, m_validation_options_);
    }
  }

  m_backend_->add_col(normalize_bound(collb), normalize_bound(colub), 0.0);
  invalidate_cached_optimal_on_mutation();

  // Uniqueness is enforced on metadata (via the build-time
  // LinearProblem dedup and the post-flatten dedup index) in
  // add_col(SparseCol).  The string path here just records the
  // pre-formatted name when one is provided; duplicates surface at
  // the metadata layer.
  if (m_label_maker_.col_names_enabled() && !name.empty()) {
    auto& cin = detach_for_write(m_labels_.col_index_to_name);
    if (std::ssize(cin) <= index) {
      cin.resize(static_cast<size_t>(index) + 1);
    }
    cin[col] = name;
  }

  return col;
}

ColIndex LinearInterface::add_col(const std::string& name)
{
  throw_if_capturing("add_col");
  return add_col(name, 0.0, m_backend_->infinity());
}

ColIndex LinearInterface::add_free_col(const std::string& name)
{
  return add_col(name, -m_backend_->infinity(), m_backend_->infinity());
}

ColIndex LinearInterface::emit_col_to_backend(const SparseCol& col)
{
  throw_if_capturing("emit_col_to_backend");
  ensure_backend();

  const auto [lowb, uppb] = normalize_bounds(col.lowb, col.uppb);
  const auto index = m_backend_->get_num_cols();

  // Validation hooks (Phase 2): note bounds + objective coefficient.
  // Pass the strong column index directly — note_* overloads format
  // it lazily (only on the cold "huge" / "tiny" branch).
  if (m_validation_options_.effective_enable()) {
    const double infy_guard = bound_note_guard(m_backend_->infinity());
    const auto cidx = ColIndex {index};
    if (bound_needs_note(col.lowb, infy_guard)) {
      m_validation_stats_.note_bound(col.lowb, cidx, m_validation_options_);
    }
    if (bound_needs_note(col.uppb, infy_guard)) {
      m_validation_stats_.note_bound(col.uppb, cidx, m_validation_options_);
    }
    m_validation_stats_.note_obj(col.cost, cidx, m_validation_options_);
  }

  // Apply col.scale and scale_objective multiplicatively, matching
  // `LinearProblem::flatten`'s convention for structural columns
  // and `add_row`'s compose_physical path for cuts:
  //   raw_cost = col.cost × col.scale / scale_objective
  //
  // Callers pass the PHYSICAL cost — col.scale is folded in here
  // (unlike the previous pre-scale requirement that forced callers
  // to know the effective col.scale, which is impossible when ruiz
  // equilibration adds a factor on top of the user-declared scale).
  m_backend_->add_col(lowb, uppb, col.cost * col.scale / m_scale_objective_);
  invalidate_cached_optimal_on_mutation();

  // Honour `SparseCol::is_integer` the same way `load_flat` honours the
  // flat LP's `colint` list.  An LP-only backend keeps the flag but
  // relaxes the column (`set_integer` warns once).
  if (col.is_integer) {
    set_integer(ColIndex {index});
  }

  return ColIndex {index};
}

void LinearInterface::track_col_label_meta(ColIndex col_idx,
                                           const SparseCol& col)
{
  // Track label-only metadata so `generate_labels_from_maps` can
  // synthesise the label on demand at `write_lp` time.  No eager
  // `LabelMaker::make_col_label` call — the formatted string is
  // produced exclusively in `generate_labels_from_maps`, cached
  // there, and reused on subsequent `write_lp` invocations
  // (Option B: always lazy + cache on first compute).
  //
  // Post-flatten path: the frozen `m_labels_.col_labels_meta` (set ONCE by
  // `load_flat`) is intentionally left untouched here.  Every column
  // added after `load_flat` lands in the per-instance
  // `m_labels_.post_flatten_col_labels_meta` vector; lookup via
  // `col_label_at(idx)` walks `[frozen | post-flatten]` and resolves
  // the right side based on `idx < flatten_col_count()`.  This skips
  // the eager `ensure_labels_meta_decompressed` round-trip that the
  // previous in-place-mutation path needed (training / SDDP never
  // formats strings, so the frozen side stays compressed end-to-end
  // unless `write_lp` actually consumes it).
  const auto i = static_cast<size_t>(col_idx);
  const auto frozen_count = flatten_col_count();
  if (i < frozen_count) {
    // Re-tracking a frozen flatten-side column.  Should not happen on
    // any production path (load_flat is the sole writer of frozen
    // metadata and bypasses `track_col_label_meta` entirely), but a
    // few tests / disposable paths still emit cols at indices < the
    // frozen prefix; treat those as a no-op so the frozen invariant
    // holds.
    return;
  }
  const auto post_offset = i - frozen_count;
  if (m_labels_.post_flatten_col_labels_meta.size() <= post_offset) {
    m_labels_.post_flatten_col_labels_meta.resize(post_offset + 1);
  }
  m_labels_.post_flatten_col_labels_meta[post_offset] = SparseColLabel {
      .class_name = col.class_name,
      .variable_name = col.variable_name,
      .variable_uid = col.variable_uid,
      .context = col.context,
  };

  // Eager metadata-based duplicate detection.  Key is the metadata
  // slot just written into `m_labels_.post_flatten_col_labels_meta`; no
  // separate label is constructed.  Unlabelled cols (no class_name
  // / no variable_name / unknown uid / monostate context) are
  // skipped so structural tests that build unnamed cells don't
  // collide.  The check consults the per-instance
  // `m_post_flatten_col_meta_index_` — duplicate post-flatten
  // insertions against any previously inserted post-flatten entry
  // on this instance are reported.
  const auto& meta = m_labels_.post_flatten_col_labels_meta[post_offset];
  if (!is_empty_col_label(meta)) {
    auto [it, inserted] =
        m_post_flatten_col_meta_index_.try_emplace(meta, col_idx);
    if (!inserted) {
      throw std::runtime_error(
          std::format("Duplicate LP column metadata: class='{}' var='{}' "
                      "uid={} (first at col {}, duplicate at col {})",
                      meta.class_name,
                      meta.variable_name,
                      meta.variable_uid,
                      it->second,
                      col_idx));
    }
  }
}

ColIndex LinearInterface::add_col(const SparseCol& col)
{
  throw_if_capturing("add_col");
  const auto col_idx = emit_col_to_backend(col);

  // Register scale if non-unity.
  if (col.scale != 1.0) {
    set_col_scale(col_idx, col.scale);
  }

  track_col_label_meta(col_idx, col);

  // Auto-record post-init mutations so they are replayed on the next
  // `release_backend` → `reconstruct_backend` cycle under compress.
  // Skips when `m_replaying_` is set (apply_post_load_replay's bulk
  // re-entry — the bulk path bypasses this single-arg variant anyway,
  // but the flag is a defence-in-depth guard).
  //
  // Post-init gate: `m_snapshot_holder_.has_data()` flips true once
  // `defer_initial_load` (or `freeze_for_cuts`) installs the flat
  // LP, which is precisely the structural-build → cut-build
  // boundary.  Pre-snapshot structural builds still go straight
  // to the backend without growing `m_dynamic_cols_`.
  //
  // Caller doesn't need to remember a follow-up `record_dynamic_col`
  // — historically that was a hidden requirement that silently
  // dropped post-init cols on the first reconstruct (a large hydrothermal case
  // SIGSEGV).
  // 2026-05-11 fix — record unconditionally (no mode gate).  Under
  // `off`, `system_lp.cpp:560` still saves a snapshot, so the
  // aperture-path `clone_from_flat` consumes this buffer.  Without
  // recording α cols here, `apply_post_load_replay` re-installs cuts
  // that reference an α column index past the snapshot's numcols —
  // silently corrupt at best, segfault at worst (a large hydrothermal case
  // 2026-05-11). Throwaway clones (SDDP aperture chunk LP) skip recording —
  // their replay buffer is never re-applied to any backend.
  if (!m_replay_.replaying() && !m_is_throwaway_clone_
      && m_snapshot_holder_.has_data())
  {
    m_replay_.dynamic_cols_mut().push_back(col);
  }

  return col_idx;
}

ColIndex LinearInterface::add_col_raw(const SparseCol& col)
{
  // Raw path: `m_scaling_.col_scales` stays frozen so it can be shared via
  // shared_ptr across aperture clones.  `col.scale` is intentionally
  // ignored here — callers either pre-apply any scaling to `col.cost`
  // (replay path) or are passing back a SparseCol from a previous
  // `add_col(...)` whose scale is already recorded in the persistent
  // `m_scaling_.col_scales` snapshot from `load_flat`.  Either way, this path
  // does not (and must not) re-grow the scale vector.
  const auto col_idx = emit_col_to_backend(col);
  track_col_label_meta(col_idx, col);
  return col_idx;
}

ColIndex LinearInterface::add_col_disposable(const SparseCol& col)
{
  // Direct path to the solver backend — deliberately does NOT route
  // through `emit_col_to_backend`, `add_col`, or `add_col_raw` so the
  // disposable mutation surface stays trivially auditable
  // (`m_backend_`, `m_scale_objective_` read-only,
  // `m_post_clone_col_metas_*`, nothing else).  Bound normalisation
  // and the `scale_objective` divide are duplicated inline from
  // `emit_col_to_backend` (~5 lines) — deliberate maintenance cost
  // in exchange for strong containment of the shared-metadata
  // invariant on cloned LPs.
  ensure_backend();
  assert(col.scale == 1.0
         && "add_col_disposable: non-unit col.scale forbidden — "
            "shared m_scaling_.col_scales must not grow on a clone");

  const auto [lowb, uppb] = normalize_bounds(col.lowb, col.uppb);
  const auto index = m_backend_->get_num_cols();
  m_backend_->add_col(lowb, uppb, col.cost / m_scale_objective_);
  invalidate_cached_optimal_on_mutation();
  const auto col_idx = ColIndex {index};

  // Capture the label-meta fields — mirrors `track_col_label_meta`
  // but writes to per-clone-local storage, NOT the shared metadata.
  const SparseColLabel meta {
      .class_name = col.class_name,
      .variable_name = col.variable_name,
      .variable_uid = col.variable_uid,
      .context = col.context,
  };

  // Eager dedup: check the per-instance post-flatten index (cuts,
  // alpha, cascade elastic) AND the per-clone disposable index.  Both
  // layers must reject duplicates so a disposable add cannot silently
  // shadow any earlier post-flatten or disposable entry.  Unlabelled
  // cols (empty class/variable + unknown_uid + monostate context) are
  // skipped, matching the production path.
  if (!is_empty_col_label(meta)) {
    if (const auto pit = m_post_flatten_col_meta_index_.find(meta);
        pit != m_post_flatten_col_meta_index_.end())
    {
      throw std::runtime_error(std::format(
          "Duplicate disposable LP column metadata: class='{}' var='{}' "
          "uid={} (already present at post-flatten col {}, attempted "
          "disposable at col {})",
          meta.class_name,
          meta.variable_name,
          meta.variable_uid,
          pit->second,
          col_idx));
    }
    auto [it, inserted] =
        m_post_clone_col_meta_index_.try_emplace(meta, col_idx);
    if (!inserted) {
      throw std::runtime_error(std::format(
          "Duplicate disposable LP column metadata: class='{}' var='{}' "
          "uid={} (first disposable at col {}, duplicate at col {})",
          meta.class_name,
          meta.variable_name,
          meta.variable_uid,
          it->second,
          col_idx));
    }
  }
  m_post_clone_col_metas_.emplace_back(col_idx, meta);
  return col_idx;
}

RowIndex LinearInterface::add_row_disposable(const SparseRow& row,
                                             const double eps)
{
  // Direct path to the solver backend — see `add_col_disposable` for
  // the "self-contained mutation surface" rationale.  Deliberately
  // does NOT route through `emit_row_to_backend` / `add_row_raw`:
  // duplicating the ~2 lines of `to_flat` + low-level `add_row` is
  // the price we pay to guarantee that no future side-effect added
  // to the raw path can silently corrupt shared metadata on a
  // shallow clone.
  ensure_backend();
  assert(row.scale == 1.0
         && "add_row_disposable: non-unit row.scale forbidden — "
            "shared m_scaling_.row_scales must not grow on a clone");

  // The low-level `add_row(name, ...)` helper applies
  // `normalize_bound` to the lb/ub itself (linear_interface.cpp
  // body), so we pass `row.lowb` / `row.uppb` verbatim.
  const auto [columns, elements] = row.to_flat<int>(eps);
  const std::string name;
  const auto row_idx =
      add_row(name, columns.size(), columns, elements, row.lowb, row.uppb);

  const SparseRowLabel meta {
      .class_name = row.class_name,
      .constraint_name = row.constraint_name,
      .variable_uid = row.variable_uid,
      .context = row.context,
  };

  if (!is_empty_row_label(meta)) {
    if (const auto pit = m_post_flatten_row_meta_index_.find(meta);
        pit != m_post_flatten_row_meta_index_.end())
    {
      throw std::runtime_error(std::format(
          "Duplicate disposable LP row metadata: class='{}' cons='{}' "
          "uid={} (already present at post-flatten row {}, attempted "
          "disposable at row {})",
          meta.class_name,
          meta.constraint_name,
          meta.variable_uid,
          pit->second,
          row_idx));
    }
    auto [it, inserted] =
        m_post_clone_row_meta_index_.try_emplace(meta, row_idx);
    if (!inserted) {
      throw std::runtime_error(std::format(
          "Duplicate disposable LP row metadata: class='{}' cons='{}' "
          "uid={} (first disposable at row {}, duplicate at row {})",
          meta.class_name,
          meta.constraint_name,
          meta.variable_uid,
          it->second,
          row_idx));
    }
  }
  m_post_clone_row_metas_.emplace_back(row_idx, meta);
  return row_idx;
}

std::vector<ColIndex> LinearInterface::add_cols_disposable(
    std::span<const SparseCol> cols)
{
  // Bulk mirror of `add_col_disposable`.  No backend-level CSR fast
  // path exists for columns, so we simply iterate the singular
  // disposable insert and collect the returned indices.  All the
  // shared-metadata containment guarantees of the singular path
  // carry over verbatim because we route through it.
  std::vector<ColIndex> indices;
  indices.reserve(cols.size());
  for (const auto& col : cols) {
    indices.push_back(add_col_disposable(col));
  }
  return indices;
}

std::vector<RowIndex> LinearInterface::add_rows_disposable(
    std::span<const SparseRow> rows, const double eps)
{
  // Bulk mirror of `add_row_disposable`.  Same rationale as
  // `add_cols_disposable`: route through the singular path so the
  // per-row label-meta capture and disposable dedup stay confined
  // to the per-clone-local extras.
  std::vector<RowIndex> indices;
  indices.reserve(rows.size());
  for (const auto& row : rows) {
    indices.push_back(add_row_disposable(row, eps));
  }
  return indices;
}

ColIndex LinearInterface::emit_cols_to_backend(std::span<const SparseCol> cols,
                                               bool apply_col_scale)
{
  throw_if_capturing("emit_cols_to_backend");
  // Bulk equivalent of `emit_col_to_backend`: assembles CSC buffers
  // for the batch and dispatches a single `m_backend_->add_cols(...)`
  // call.  Shared by `add_cols(span)` (physical) and `add_cols_raw`
  // (raw) — both apply the same `cost / scale_objective` divisor and
  // `normalize_bounds` clipping.  Returns the index of the first
  // column added; callers compute per-element indices as
  // `first_col_index + c`.
  //
  // `SparseCol` carries no coefficient map, so each column's CSC
  // slice is empty (`colbeg[c+1] == colbeg[c]`).  The bulk-dispatch
  // value is amortising N per-column allocator hits in the backend's
  // internal column metadata array down to one.
  ensure_backend();
  const auto first_col_index = ColIndex {m_backend_->get_num_cols()};
  if (cols.empty()) {
    return first_col_index;
  }

  const auto ncols =
      checked_lp_index(cols.size(), "columns", "LinearInterface::add_cols");
  std::vector<int> colbeg(ncols + 1, 0);
  std::vector<int> colind;
  std::vector<double> colval;
  std::vector<double> collb(ncols);
  std::vector<double> colub(ncols);
  std::vector<double> colobj(ncols);

  const auto inv_so = 1.0 / m_scale_objective_;
  const bool validate = m_validation_options_.effective_enable();
  const double infy = m_backend_->infinity();
  const double infy_guard = bound_note_guard(infy);
  auto col_idx = first_col_index;
  for (size_t c = 0; c < cols.size(); ++c, ++col_idx) {
    const auto& col = cols[c];
    const auto [lowb, uppb] = normalize_bounds(col.lowb, col.uppb);
    collb[c] = lowb;
    colub[c] = uppb;
    colobj[c] =
        apply_col_scale ? col.cost * col.scale * inv_so : col.cost * inv_so;
    colbeg[c + 1] = checked_lp_index(
        colind.size(), "nonzeros", "LinearInterface::add_cols");

    // Validation hooks (Phase 2): note bounds + obj per column in
    // the bulk path so bulk callers see the same warnings as
    // singular `add_col(SparseCol)`.  Strong index → deferred format.
    if (validate) {
      if (bound_needs_note(col.lowb, infy_guard)) {
        m_validation_stats_.note_bound(
            col.lowb, col_idx, m_validation_options_);
      }
      if (bound_needs_note(col.uppb, infy_guard)) {
        m_validation_stats_.note_bound(
            col.uppb, col_idx, m_validation_options_);
      }
      m_validation_stats_.note_obj(col.cost, col_idx, m_validation_options_);
    }
  }

  m_backend_->add_cols(ncols,
                       colbeg.data(),
                       colind.data(),
                       colval.data(),
                       collb.data(),
                       colub.data(),
                       colobj.data());
  invalidate_cached_optimal_on_mutation();

  // Integrality, as in the singular `emit_col_to_backend`.
  auto int_idx = first_col_index;
  for (const auto& col : cols) {
    if (col.is_integer) {
      set_integer(int_idx);
    }
    ++int_idx;
  }

  return first_col_index;
}

ColIndex LinearInterface::add_cols_raw(std::span<const SparseCol> cols)
{
  // Raw bulk path — mirrors `add_col_raw(SparseCol)`'s shape:
  // dispatch via the shared `emit_cols_to_backend` helper, then capture
  // label-meta.  `m_scaling_.col_scales` stays frozen so it can be shared
  // across aperture clones via `std::shared_ptr`.  `col.scale` is
  // intentionally ignored on every entry — see `add_col_raw` for the
  // rationale.
  const auto first_col = emit_cols_to_backend(cols, /*apply_col_scale=*/false);
  auto col_idx = first_col;
  for (const auto& col : cols) {
    track_col_label_meta(col_idx, col);
    ++col_idx;
  }
  return first_col;
}

ColIndex LinearInterface::add_cols(std::span<const SparseCol> cols)
{
  // Physical bulk path — mirrors `add_col(SparseCol)`'s shape:
  //   1. dispatch the bulk backend insert via `emit_cols_to_backend`
  //   2. register `col.scale` for any non-unity entries
  //   3. capture label-meta for every column
  //
  // Order matches the singular path: scale first, then label meta.
  const auto first_col = emit_cols_to_backend(cols, /*apply_col_scale=*/true);
  auto col_idx = first_col;
  for (const auto& col : cols) {
    if (col.scale != 1.0) {
      set_col_scale(col_idx, col.scale);
    }
    track_col_label_meta(col_idx, col);
    ++col_idx;
  }
  return first_col;
}

// ── Row operations ──

RowIndex LinearInterface::add_row(const std::string& name,
                                  const size_t numberElements,
                                  const std::span<const int>& columns,
                                  const std::span<const double>& elements,
                                  const double rowlb,
                                  const double rowub)
{
  throw_if_capturing("add_row");
  const auto index = m_backend_->get_num_rows();
  const auto row_idx = RowIndex {index};

  m_backend_->add_row(static_cast<int>(numberElements),
                      columns.data(),
                      elements.data(),
                      normalize_bound(rowlb),
                      normalize_bound(rowub));
  invalidate_cached_optimal_on_mutation();

  // Uniqueness is enforced on metadata (via the build-time
  // LinearProblem dedup and the post-flatten dedup index) in
  // track_row_label_meta.  The string path here just records the
  // pre-formatted name when one is provided.
  if (m_label_maker_.row_names_enabled() && !name.empty()) {
    auto& rin = detach_for_write(m_labels_.row_index_to_name);
    if (std::ssize(rin) <= index) {
      rin.resize(static_cast<size_t>(index) + 1);
    }
    rin[row_idx] = name;
  }

  return row_idx;
}

void LinearInterface::track_row_label_meta(RowIndex row_idx,
                                           const SparseRow& row)
{
  // Post-flatten path: see `track_col_label_meta` for full rationale.
  // Frozen `m_labels_.row_labels_meta` is left untouched here; per-instance
  // `m_labels_.post_flatten_row_labels_meta` absorbs every cut row, cascade
  // elastic constraint, etc.  No `ensure_labels_meta_decompressed()`
  // round-trip — the frozen side stays compressed unless `write_lp`
  // explicitly needs strings.
  const auto i = static_cast<size_t>(row_idx);
  const auto frozen_count = flatten_row_count();
  if (i < frozen_count) {
    return;  // frozen flatten-side row — load_flat is the sole writer
  }
  const auto post_offset = i - frozen_count;
  if (m_labels_.post_flatten_row_labels_meta.size() <= post_offset) {
    m_labels_.post_flatten_row_labels_meta.resize(post_offset + 1);
  }
  m_labels_.post_flatten_row_labels_meta[post_offset] = SparseRowLabel {
      .class_name = row.class_name,
      .constraint_name = row.constraint_name,
      .variable_uid = row.variable_uid,
      .context = row.context,
  };

  // Eager metadata-based duplicate detection — see the `add_col`
  // companion for rationale.  Consults the per-instance
  // `m_post_flatten_row_meta_index_` so duplicate post-flatten
  // insertions (cuts, alpha, cascade elastic) against any previously
  // inserted post-flatten entry on this instance are reported.  The
  // `try_emplace` is preserved on the replay path so subsequent
  // readers (`add_row_disposable`, `delete_rows` rebuild, `clone()`)
  // see a coherent dedup map.
  const auto& meta = m_labels_.post_flatten_row_labels_meta[post_offset];
  if (!is_empty_row_label(meta)) {
    auto [it, inserted] =
        m_post_flatten_row_meta_index_.try_emplace(meta, row_idx);
    if (!inserted) {
      throw std::runtime_error(
          std::format("Duplicate LP row metadata: class='{}' cons='{}' "
                      "uid={} (first at row {}, duplicate at row {})",
                      meta.class_name,
                      meta.constraint_name,
                      meta.variable_uid,
                      it->second,
                      row_idx));
    }
  }
}

RowIndex LinearInterface::add_row(const SparseRow& row, const double eps)
{
  throw_if_capturing("add_row");
  ensure_backend();

  // Validation hooks (Phase 2): note each cmap coefficient + finite
  // RHS, and detect coefficients that the caller's `eps` will silently
  // drop.  Runs once per row at the public entry point so both the
  // compose_physical branch and the add_row_raw fallback see the same
  // accounting.  Costs one extra cmap pass per row when enabled.
  if (m_validation_options_.effective_enable()) {
    const double infy_guard = bound_note_guard(m_backend_->infinity());
    const auto ridx = RowIndex {get_numrows()};
    for (const auto& [col, val] : row.cmap) {
      if (eps > 0.0 && std::abs(val) > 0.0 && std::abs(val) < eps
          && std::abs(val) >= 1e-30)
      {
        m_validation_stats_.note_filtered(
            val, eps, ridx, m_validation_options_);
      } else {
        m_validation_stats_.note_coeff(val, ridx, m_validation_options_);
      }
    }
    if (bound_needs_note(row.lowb, infy_guard)) {
      m_validation_stats_.note_rhs(row.lowb, ridx, m_validation_options_);
    }
    if (bound_needs_note(row.uppb, infy_guard)) {
      m_validation_stats_.note_rhs(row.uppb, ridx, m_validation_options_);
    }
  }

  // Decide whether to treat `row` as physical (apply col_scale + per-
  // row row-max equilibration) or as LP-space (pass through unchanged
  // apart from SparseRow::scale composition).
  //
  //  - m_base_numrows_set_ == false  → structural-build phase, i.e.
  //                                     add_row called from load_flat
  //                                     or from a caller building the
  //                                     initial matrix.  The bulk
  //                                     equilibration pass already
  //                                     normalised those rows, so a
  //                                     second pass would double-scale.
  //  - m_scaling_.equilibration_method == none && m_scaling_.col_scales empty
  //                                  → nothing to compose; physical ==
  //                                     LP in that case.
  //  - Otherwise                     → cut-phase physical row; apply
  //                                     col_scale + row-max.
  const bool is_cut_phase = m_base_numrows_set_;
  const bool have_col_scales = !m_scaling_.col_scales->empty();
  const bool have_equilibration =
      m_scaling_.equilibration_method != LpEquilibrationMethod::none;
  // Objective-coupled cut rows (α-bearing SDDP / boundary cuts) must still
  // receive compose_physical's `÷ scale_objective` (step 1b) even when there
  // are no column scales and equilibration is off.  The objective itself was
  // divided by `scale_objective` at flatten(); a cut emitted raw would leave
  // α (future-cost $) AND the cut RHS under-weighted by `scale_objective`
  // relative to the rest of the objective, which inflates the reservoir
  // water-value duals and forces water hoarding.  `physical == LP` only holds
  // when `scale_objective == 1` too — so include it in the gate.
  const bool have_scale_obj = m_scale_objective_ != 1.0;
  const bool compose_physical =
      is_cut_phase && (have_col_scales || have_equilibration || have_scale_obj);

  if (!compose_physical) {
    return add_row_raw(row, eps);
  }

  // Physical-space post-flatten row: the same composition as the bulk
  // `add_rows` (`compose_physical_row`), so the live row and its replay
  // after a `low_memory` reconstruct are bit-identical.  The singular
  // path chained the divisors (× 1/row.scale, × 1/scale_objective,
  // × 1/norm) while the bulk path divides once by their product: the
  // two differed by an ulp (e.g. a bound 1.5 on a scale-2 column under
  // scale_objective 10: 0.7500000000000001 live vs 0.75 replayed).
  //
  // `eps` filters the PHYSICAL coefficients, as before.
  const SparseRow* src = &row;
  SparseRow filtered;
  if (eps > 0.0) {
    filtered = row;
    filtered.cmap.clear();
    for (const auto& [col, val] : row.cmap) {
      if (std::abs(val) >= eps) {
        filtered.cmap.emplace(col, val);
      }
    }
    src = &filtered;
  }
  std::span<const double> col_lo;
  std::span<const double> col_up;
  const auto composed =
      compose_physical_row(*src, col_lo, col_up, /*note_drops=*/true);
  // Lazy label: `add_row_raw` emits with an empty name; the real label
  // is synthesised on demand by `generate_labels_from_maps` and cached
  // in `m_labels_.row_index_to_name` at `write_lp` time.
  const auto row_idx = add_row_raw(composed);
  // No auto-record for rows: the single-arg `add_row(SparseRow)` is
  // used both for structural rows (cascade elastic targets, but those
  // moved to bulk `add_rows` in 9fe35927) AND for cut rows (loaded
  // singly in tests, in bulk via SDDP cut loaders).  Cut callers use
  // `record_cut_row` to land the row in `m_active_cuts_` for the
  // separate cut-replay path; auto-recording into `m_dynamic_rows_`
  // here would double-record every cut on reconstruct.  Auto-record
  // is therefore restricted to `add_col(SparseCol)` where the
  // structural-vs-cut ambiguity does not arise (cuts add rows, not
  // cols).  Structural-row callers continue to use
  // `record_dynamic_row` explicitly.
  return row_idx;
}

RowIndex LinearInterface::emit_row_to_backend(const SparseRow& row,
                                              const double eps)
{
  // Pure backend emit — composes `SparseRow::scale` (mirroring
  // `flatten()`'s treatment of static rows) but applies no per-column
  // `col_scale` multiplication and no per-row equilibration.  Lazy
  // label: pass an empty name to the base `add_row`; the real label
  // is synthesised on demand by `generate_labels_from_maps`.
  ensure_backend();
  const std::string name;

  const auto rs = row.scale;

  if (rs != 1.0) {
    const auto inv_rs = 1.0 / rs;
    const auto infy = m_backend_->infinity();

    auto [columns, elements] = row.to_flat<int>(eps);
    for (auto& v : elements) {
      v *= inv_rs;
    }

    const double lb =
        is_finite_bound(row.lowb, infy) ? row.lowb * inv_rs : row.lowb;
    const double ub =
        is_finite_bound(row.uppb, infy) ? row.uppb * inv_rs : row.uppb;

    return add_row(name, columns.size(), columns, elements, lb, ub);
  }

  const auto [columns, elements] = row.to_flat<int>(eps);
  return add_row(name, columns.size(), columns, elements, row.lowb, row.uppb);
}

RowIndex LinearInterface::add_row_raw(const SparseRow& row, const double eps)
{
  throw_if_capturing("add_row_raw");
  // Internal raw-insertion path — called by the public `add_row` after
  // it has (optionally) composed col_scales and row-max equilibration
  // for physical-space cuts, or directly when the caller flagged the
  // row as already being in LP space.  No further per-column or per-
  // row equilibration happens here; we only compose `SparseRow::scale`
  // (the caller-specified row scaler, mirroring how `flatten()` handles
  // static rows).
  const auto row_idx = emit_row_to_backend(row, eps);
  if (row.scale != 1.0) {
    set_row_scale(row_idx, row.scale);
  }
  track_row_label_meta(row_idx, row);
  return row_idx;
}

double LinearInterface::composite_row_scale(
    const SparseRow& row, const SparseRow::cmap_t& scaled) const noexcept
{
  // Per-row equilibration norm — computed from post-col-scale,
  // post-row.scale, post-scale_obj values.  Pivot-column normalisation
  // when set (SDDP optimality cuts keep α at 1 and let the state links
  // absorb the range); row-max otherwise.  A `pin_scale` row (pure
  // commitment logic) keeps row factor 1, as in the bulk pass
  // (`LpMatrixOptions::pin_logic_rows`).
  const bool have_equilibration =
      m_scaling_.equilibration_method != LpEquilibrationMethod::none;
  double composite_scale = row.scale * m_scale_objective_;
  if (have_equilibration && !(row.pin_scale && m_scaling_.pin_logic_rows)) {
    const double inv_rs_so = 1.0 / composite_scale;
    double norm = 0.0;
    if (row.pivot_col != unknown_index) {
      if (const auto it = scaled.find(row.pivot_col); it != scaled.end()) {
        norm = std::abs(it->second * inv_rs_so);
      }
    }
    if (norm == 0.0) {
      for (const auto& kv : scaled) {
        norm = std::max(norm, std::abs(kv.second * inv_rs_so));
      }
    }
    if (norm > 0.0 && norm != 1.0) {
      composite_scale *= norm;
    }
  }
  return composite_scale;
}

CutRawCoeffStats LinearInterface::cut_rows_raw_stats() const
{
  CutRawCoeffStats out;
  const auto cuts = active_cuts();
  out.rows = cuts.size();
  // Physical == LP-raw when `add_row` composes nothing (its gate).
  const bool compose = m_base_numrows_set_
      && (!m_scaling_.col_scales->empty()
          || m_scaling_.equilibration_method != LpEquilibrationMethod::none
          || m_scale_objective_ != 1.0);
  const double tiny = m_validation_options_.effective_coeff_warn_min();
  SparseRow::cmap_t scaled;
  for (const auto& row : cuts) {
    scaled.clear();
    for (const auto& [col, a] : row.cmap) {
      if (a != 0.0 && std::isfinite(a)) {
        scaled.emplace(col, compose ? a * get_col_scale(col) : a);
      }
    }
    if (scaled.empty()) {
      continue;
    }
    const double cs = compose ? composite_row_scale(row, scaled) : row.scale;
    const double inv = cs != 0.0 ? 1.0 / cs : 1.0;
    double rmin = 0.0;
    double rmax = 0.0;
    for (const auto& [col, v] : scaled) {
      const double r = std::abs(v * inv);
      // `compose_physical_row` step 3 drops these on pivot rows.
      if (compose && m_scaling_.drop_tiny_cut_coeffs
          && row.pivot_col != unknown_index && col != row.pivot_col && r < tiny)
      {
        continue;
      }
      rmin = rmin == 0.0 ? r : std::min(rmin, r);
      rmax = std::max(rmax, r);
      ++out.nnz;
    }
    if (rmax > 0.0) {
      out.min_abs = out.min_abs == 0.0 ? rmin : std::min(out.min_abs, rmin);
      out.max_abs = std::max(out.max_abs, rmax);
      out.max_row_ratio = std::max(out.max_row_ratio, rmax / rmin);
    }
  }
  return out;
}

SparseRow LinearInterface::compose_physical_row(const SparseRow& row,
                                                std::span<const double>& col_lo,
                                                std::span<const double>& col_up,
                                                const bool note_drops)
{
  const bool have_col_scales = !m_scaling_.col_scales->empty();
  const bool drop_tiny = m_scaling_.drop_tiny_cut_coeffs;
  const double tiny = m_validation_options_.effective_coeff_warn_min();
  const double infy = m_backend_->infinity();
  const auto& col_scales_ref = *m_scaling_.col_scales;
  const auto n_col_scales = std::ssize(col_scales_ref);

  SparseRow c {
      .lowb = row.lowb,
      .uppb = row.uppb,
      .cmap = {},
      .scale = row.scale,
      .pivot_col = row.pivot_col,
      .class_name = row.class_name,
      .constraint_name = row.constraint_name,
      .variable_uid = row.variable_uid,
      .context = row.context,
  };
  c.reserve(row.cmap.size());

  // 1. Apply per-column physical → LP scaling to cmap values while
  //    cloning the input row's coefficient map.  Built from scratch
  //    rather than copy + in-place mutate so the loop also works
  //    against `std::flat_map`'s proxy iterator (which yields
  //    temporaries that cannot bind to a non-const reference).
  if (have_col_scales) {
    for (const auto& kv : row.cmap) {
      const auto col = kv.first;
      double val = kv.second;
      if (col < n_col_scales) {
        val *= col_scales_ref[col];
      }
      c.cmap.emplace(col, val);
    }
  } else {
    c.cmap = row.cmap;
  }

  // 2. Per-row equilibration norm (`composite_row_scale`).
  c.scale = composite_row_scale(row, c.cmap);
  const double composite_scale = c.scale;

  // 3. Cut rows (`pivot_col` set): drop a non-pivot coefficient whose
  //    LP magnitude `v / composite_scale` is below the validator's tiny
  //    threshold — dual noise the solver cannot resolve — relaxing the
  //    finite side so the row stays valid (`relax_dropped_cut_term`).
  //    `c.lowb` / `c.uppb` are divided by `composite_scale` in
  //    `add_row_raw` / `add_rows_raw`, hence the slack factor.
  if (drop_tiny && row.pivot_col != unknown_index) {
    const double inv_cs = 1.0 / composite_scale;
    for (auto it = c.cmap.begin(); it != c.cmap.end();) {
      const auto col = static_cast<std::size_t>(it->first);
      const double a_lp = it->second * inv_cs;
      if (ColIndex {it->first} != row.pivot_col && std::abs(a_lp) < tiny) {
        if (col_lo.empty()) {
          col_lo = get_col_low_raw();
          col_up = get_col_upp_raw();
        }
        if (col < col_lo.size()
            && relax_dropped_cut_term(a_lp,
                                      col_lo[col],
                                      col_up[col],
                                      infy,
                                      composite_scale,
                                      c.lowb,
                                      c.uppb))
        {
          if (note_drops) {
            note_cut_drop_box(ColIndex {it->first}, col_lo[col], col_up[col]);
          }
          SPDLOG_DEBUG(
              "add_row(s): cut coefficient {:.3e} on col {} below {:.1e} in "
              "LP space dropped (row relaxed to keep it valid)",
              a_lp,
              static_cast<int>(it->first),
              tiny);
          it = c.cmap.erase(it);
          continue;
        }
      }
      ++it;
    }
  }
  return c;
}

void LinearInterface::add_rows(const std::span<const SparseRow> rows,
                               const double eps)
{
  throw_if_capturing("add_rows");
  ensure_backend();
  if (rows.empty()) {
    return;
  }

  // Dispatch through the same `compose_physical` gate as the singular
  // `add_row` so bulk and per-row callers see the same physical ↔ LP
  // semantics for batches of post-flatten cut rows.  The gate state
  // (`m_base_numrows_set_`, `m_scaling_.col_scales`,
  // `m_scaling_.equilibration_method`) is invariant across the batch, so it is
  // checked once and applied uniformly to every row.
  const bool is_cut_phase = m_base_numrows_set_;
  const bool have_col_scales = !m_scaling_.col_scales->empty();
  const bool have_equilibration =
      m_scaling_.equilibration_method != LpEquilibrationMethod::none;
  // See the singular `add_row` gate: objective-coupled cut rows need the
  // `÷ scale_objective` composition even with no col_scales / equilibration,
  // so `physical == LP` only when `scale_objective == 1` too.
  const bool have_scale_obj = m_scale_objective_ != 1.0;
  const bool compose_physical =
      is_cut_phase && (have_col_scales || have_equilibration || have_scale_obj);

  if (!compose_physical) {
    add_rows_raw(rows, eps);
    return;
  }

  // Compose every row's physical → LP transform once across the batch
  // and delegate to `add_rows_raw` with already-composed values.  This
  // collapses N CPXaddrows calls into one and N×3 element walks into
  // N×1 (the previous fallback was per-row `add_row`, which dominated
  // the cut-replay cost under `LowMemoryMode::compress` — see the
  // 2026-05 LB-overshoot investigation in the internal case logs).
  //
  // Composition contract (`compose_physical_row`, shared with the
  // singular `add_row(SparseRow)`):
  //
  //   composed.cmap[col]  = phys[col] × col_scale[col]
  //   composed.scale      = row.scale × scale_objective × equil_norm
  //   composed.lowb/.uppb = phys (unchanged; `add_rows_raw` divides
  //                         finite bounds by `composed.scale`)
  //   composed.pivot_col, labels, context: copied from `row`
  //
  // `add_rows_raw` then divides cmap and finite bounds by
  // `composed.scale` and stores `composed.scale` via `set_row_scale`,
  // so accessor views (`get_row_low`, `get_row_dual`) recover physical
  // values verbatim — same invariant as the singular path:
  //
  //   raw_lb_stored          = phys_lb / composite_scale
  //   composite_scale_stored = composite_scale
  //   get_row_low[i]         = raw_lb × composite_scale = phys_lb ✓
  //   get_row_dual[i]        = raw_dual × scale_obj / composite_scale
  //                          = π_phys ✓
  std::vector<SparseRow> composed;
  composed.reserve(rows.size());

  std::span<const double> col_lo;  // fetched on the first tiny element
  std::span<const double> col_up;
  for (const auto& row : rows) {
    composed.push_back(
        compose_physical_row(row, col_lo, col_up, /*note_drops=*/false));
  }

  add_rows_raw(composed, eps);
}

void LinearInterface::add_rows_raw(const std::span<const SparseRow> rows,
                                   const double eps)
{
  throw_if_capturing("add_rows_raw");
  // Bulk LP-raw insertion path — companion to `add_row_raw`.  Skips
  // col_scale × elem, scale_objective divisor, and per-row row-max
  // equilibration; only `SparseRow::scale` is composed (mirroring how
  // `flatten()` handles static rows).  Use this when the caller already
  // has LP-raw coefficients/bounds and wants the bulk speedup without
  // compose_physical.
  ensure_backend();
  if (rows.empty()) {
    return;
  }

  const auto nrows =
      checked_lp_index(rows.size(), "rows", "LinearInterface::add_rows");
  const auto first_row_index = RowIndex {m_backend_->get_num_rows()};

  // Sum cmap sizes for the CSR reserve hint.  When `eps > 0` this
  // over-reserves slightly (rows whose abs(val) ≤ eps are dropped at
  // fill time), but `reserve()` is a hint and the over-allocation is
  // harmless — strictly cheaper than the prior count-pass which walked
  // every cmap value once just for sizing.
  size_t total_nnz = 0;
  for (const auto& row : rows) {
    total_nnz += row.cmap.size();
  }
  // `total_nnz` bounds every `rowind.size()` below (eps only drops
  // entries), so one check here makes the int32 row starts exact.
  const auto nnz_bound = static_cast<std::size_t>(
      checked_lp_index(total_nnz, "nonzeros", "LinearInterface::add_rows"));

  // Allocate CSR arrays
  std::vector<int> rowbeg(nrows + 1);
  std::vector<int> rowind;
  std::vector<double> rowval;
  std::vector<double> rowlb(nrows);
  std::vector<double> rowub(nrows);
  rowind.reserve(nnz_bound);
  rowval.reserve(nnz_bound);

  const auto infy = m_backend_->infinity();
  const double infy_guard = bound_note_guard(infy);
  // Skip per-element validation hooks during a cut-replay reconstruct.
  // The cuts in `m_active_cuts_` were already validated when first
  // inserted, and replay re-injects the SAME values back into the
  // backend after a `release_backend()` → `reconstruct_backend()`
  // cycle.  Re-running `note_coeff` / `note_filtered` per-element on
  // every replay dominates the cut-replay cost under
  // `LowMemoryMode::compress` (1.2M coefs/cell × ~1670 cells × ~10ns/
  // call ≈ 20s/iter at high cut counts on a large hydrothermal case).
  const bool validate =
      !m_replay_.replaying() && m_validation_options_.effective_enable();

  // Second pass: fill CSR arrays with scaled coefficients and bounds.
  auto row_idx = first_row_index;
  for (const auto& [r, row] : enumerate(rows)) {
    rowbeg[r] = static_cast<int>(rowind.size());

    const auto rs = row.scale;
    const auto inv_rs = (rs != 1.0) ? 1.0 / rs : 1.0;

    for (const auto& [col, val] : row.cmap) {
      const auto scaled = val * inv_rs;
      if (std::abs(scaled) > eps) {
        rowind.push_back(col);
        rowval.push_back(scaled);
        if (validate) {
          m_validation_stats_.note_coeff(
              scaled, row_idx, m_validation_options_);
        }
      } else if (validate && eps > 0.0 && std::abs(scaled) > 0.0
                 && std::abs(scaled) >= 1e-30)
      {
        m_validation_stats_.note_filtered(
            scaled, eps, row_idx, m_validation_options_);
      }
    }

    // Scale and normalize bounds
    auto lb = row.lowb;
    auto ub = row.uppb;
    if (rs != 1.0) {
      if (is_finite_bound(lb, infy)) {
        lb *= inv_rs;
      }
      if (is_finite_bound(ub, infy)) {
        ub *= inv_rs;
      }
    }
    rowlb[r] = normalize_bound(lb);
    rowub[r] = normalize_bound(ub);
    if (validate) {
      if (bound_needs_note(lb, infy_guard)) {
        m_validation_stats_.note_rhs(lb, row_idx, m_validation_options_);
      }
      if (bound_needs_note(ub, infy_guard)) {
        m_validation_stats_.note_rhs(ub, row_idx, m_validation_options_);
      }
    }
    ++row_idx;
  }
  rowbeg[nrows] = static_cast<int>(rowind.size());

  // Dispatch bulk add to solver backend
  m_backend_->add_rows(nrows,
                       rowbeg.data(),
                       rowind.data(),
                       rowval.data(),
                       rowlb.data(),
                       rowub.data());
  invalidate_cached_optimal_on_mutation();

  // Update row scales, label metadata, and name maps for all new rows.
  // `track_row_label_meta` is what keeps `m_labels_.row_labels_meta` in sync
  // with the backend row count — without it, a later
  // `generate_labels_from_maps` call (e.g. through `write_lp` /
  // `push_names_to_solver`) throws "row N has no entry in
  // m_labels_.row_labels_meta".  This bulk path is hit from
  // `apply_post_load_replay` when a low-memory cell rebuilds and re-injects
  // `m_active_cuts_`; the single-row `add_row_raw` path already calls
  // `track_row_label_meta`, so mirroring it here keeps the size invariant
  // across compress/replay cycles.
  //
  // Bulk-grow `m_labels_.post_flatten_row_labels_meta` and reserve the dedup
  // map up front: per-cut growth would resize-by-1 N times and rehash
  // the unordered_map several times across the batch, which dominates
  // the `track_row_label_meta` cost on the cut-replay hot path.
  {
    const auto frozen_count = flatten_row_count();
    const auto first_post_offset =
        std::cmp_greater_equal(static_cast<Index>(first_row_index),
                               frozen_count)
        ? static_cast<size_t>(first_row_index) - frozen_count
        : 0U;
    const auto needed_size = first_post_offset + static_cast<size_t>(nrows);
    if (m_labels_.post_flatten_row_labels_meta.size() < needed_size) {
      m_labels_.post_flatten_row_labels_meta.resize(needed_size);
    }
    m_post_flatten_row_meta_index_.reserve(m_post_flatten_row_meta_index_.size()
                                           + static_cast<size_t>(nrows));
  }

  auto bookkeep_idx = first_row_index;
  for (const auto& row : rows) {
    if (row.scale != 1.0) {
      set_row_scale(bookkeep_idx, row.scale);
    }

    track_row_label_meta(bookkeep_idx, row);

    if (m_label_maker_.row_names_enabled()) {
      const auto name = m_label_maker_.make_row_label(row);
      if (!name.empty()) {
        const auto i = static_cast<size_t>(bookkeep_idx);
        auto& rin = detach_for_write(m_labels_.row_index_to_name);
        if (rin.size() <= i) {
          rin.resize(i + 1);
        }
        rin[bookkeep_idx] = name;
      }
    }
    ++bookkeep_idx;
  }
}

void LinearInterface::delete_rows(const std::span<const int> indices)
{
  throw_if_capturing("delete_rows");
  ensure_backend();
  if (indices.empty()) {
    return;
  }
  // A structural row deleted: the snapshot no longer lines up.
  if (m_snapshot_holder_.has_data()) {
    const auto flat_rows = m_snapshot_holder_.snapshot().flat_lp.nrows;
    if (std::ranges::any_of(indices,
                            [flat_rows](int i) { return i < flat_rows; }))
    {
      m_matrix_cache_stale_ = true;
    }
  }

  m_backend_->delete_rows(static_cast<int>(indices.size()), indices.data());
  invalidate_cached_optimal_on_mutation();
  // Row-keyed replay records (coefficients, rhs, one-sided bounds) follow
  // the backend's row renumbering.
  if (!m_replay_.replaying() && !m_is_throwaway_clone_) {
    m_replay_.remap_rows_after_delete(indices);
  }

  // The per-row scales are positional too: erase the deleted rows'
  // entries, or every later row reads the scale of the row that used to
  // sit at its new index (wrong physical bounds, duals and cut I/O
  // after a deletion in the middle, e.g. a partial cut rollback).  The
  // vector is sparse (rows past its end have scale 1.0), so only
  // indices inside it matter.  `indices` is ascending (the backend
  // contract), so erase from the back.
  if (m_scaling_.row_scales
      && std::ranges::any_of(indices,
                             [n = m_scaling_.row_scales->size()](int i)
                             { return std::cmp_less(i, n); }))
  {
    auto& rs = detach_for_write(m_scaling_.row_scales);
    for (const auto idx : indices | std::views::reverse) {
      if (std::cmp_less(idx, rs.size())) {
        rs.erase(rs.begin() + static_cast<ptrdiff_t>(idx));
      }
    }
  }

  // Erase the deleted rows from both the formatted-name cache and
  // the label-metadata vector.  Iterate in reverse so positional
  // indices stay valid as we shrink each container.
  //
  // Frozen invariant: `m_labels_.row_labels_meta` (set by `load_flat`) is
  // never erased — only post-flatten rows (cuts, cascade elastic
  // constraints, …) are subject to `delete_rows`.  In production the
  // SDDP cut store only deletes indices `>= base_numrows()` which
  // exactly matches `flatten_row_count()`, so any frozen-side
  // deletion would be a programming error.  Defensive guard below
  // skips frozen-side deletions silently rather than asserting, so
  // `row_label_at(idx)` semantics remain consistent if the caller
  // somehow passes a frozen index.
  auto& rin = detach_for_write(m_labels_.row_index_to_name);
  const auto frozen_count = flatten_row_count();
  for (const auto idx : indices | std::views::reverse) {
    const auto pos = static_cast<ptrdiff_t>(idx);
    if (pos < std::ssize(rin)) {
      rin.erase(rin.begin() + pos);
    }
    if (std::cmp_less(idx, frozen_count)) {
      continue;
    }
    const auto post_pos = static_cast<std::size_t>(idx) - frozen_count;
    if (post_pos < m_labels_.post_flatten_row_labels_meta.size()) {
      m_labels_.post_flatten_row_labels_meta.erase(
          m_labels_.post_flatten_row_labels_meta.begin()
          + static_cast<ptrdiff_t>(post_pos));
    }
  }
  rebuild_row_name_maps();

  // Row indices shifted on deletion, so every previously-registered
  // `(metadata → RowIndex)` pair on the post-flatten side is now
  // potentially stale.  Rebuild from the current
  // `m_labels_.post_flatten_row_labels_meta`.
  m_post_flatten_row_meta_index_.clear();
  m_post_flatten_row_meta_index_.reserve(
      m_labels_.post_flatten_row_labels_meta.size());
  for (const auto [i, label] :
       enumerate(m_labels_.post_flatten_row_labels_meta))
  {
    if (!label.class_name.empty() || !label.constraint_name.empty()
        || label.variable_uid != unknown_uid
        || !std::holds_alternative<std::monostate>(label.context))
    {
      const auto global_idx = RowIndex {static_cast<Index>(frozen_count + i)};
      m_post_flatten_row_meta_index_.emplace(label, global_idx);
    }
  }
}

void LinearInterface::rebuild_row_name_maps()
{
  if (m_label_maker_.duplicates_are_errors()) {
    auto& rn = detach_for_write(m_labels_.row_names);
    const auto& rin = *m_labels_.row_index_to_name;
    rn.clear();
    rn.reserve(rin.size());
    for (const auto [i, name] : enumerate<RowIndex>(rin)) {
      if (!name.empty()) {
        rn.emplace(name, i);
      }
    }
  }
}

void LinearInterface::reset_from(const LinearInterface& source,
                                 const size_t base_rows)
{
  const auto total_rows = static_cast<size_t>(m_backend_->get_num_rows());
  if (m_snapshot_holder_.has_data()
      && std::cmp_less(base_rows, m_snapshot_holder_.snapshot().flat_lp.nrows)
      && total_rows > base_rows)
  {
    m_matrix_cache_stale_ = true;
  }
  if (total_rows > base_rows) {
    const auto n_to_delete = total_rows - base_rows;
    std::vector<int> indices;
    indices.reserve(n_to_delete);
    for (auto i = base_rows; i < total_rows; ++i) {
      indices.push_back(static_cast<int>(i));
    }
    m_backend_->delete_rows(static_cast<int>(n_to_delete), indices.data());
  }

  const auto ncols = m_backend_->get_num_cols();
  const auto src_col_lo = source.get_col_low_raw();
  const auto src_col_hi = source.get_col_upp_raw();
  for (const auto [c, lo] :
       enumerate<ColIndex>(src_col_lo | std::views::take(ncols)))
  {
    m_backend_->set_col_lower(c, lo);
    m_backend_->set_col_upper(c, src_col_hi[c]);
  }

  const auto nrows = m_backend_->get_num_rows();
  const auto src_row_lo = source.get_row_low_raw();
  const auto src_row_hi = source.get_row_upp_raw();
  for (const auto [r, lo] :
       enumerate<RowIndex>(src_row_lo | std::views::take(nrows)))
  {
    m_backend_->set_row_lower(r, lo);
    m_backend_->set_row_upper(r, src_row_hi[r]);
  }

  if (m_label_maker_.row_names_enabled()) {
    detach_for_write(m_labels_.row_index_to_name)
        .resize(static_cast<size_t>(nrows));
    rebuild_row_name_maps();
  }
  invalidate_cached_optimal_on_mutation();
}

// ── Coefficients ──

// ── Raw coefficient accessors (LP units) ──

void LinearInterface::set_coeff_raw(const RowIndex row,
                                    const ColIndex column,
                                    const double value)
{
  if (m_write_capture_ != nullptr) {
    m_write_capture_->coeffs[std::pair {row, column}] = value;
    return;
  }
  ensure_backend();
  if (m_validation_options_.effective_enable()) {
    m_validation_stats_.note_coeff(value, row, column, m_validation_options_);
  }
  m_backend_->set_coeff(row, column, value);
  invalidate_cached_optimal_on_mutation();
  // Record post-snapshot coefficient overrides so
  // `clone_from_flat(with_replay=true)` and `apply_post_load_replay`
  // re-apply them on top of the snapshot's construction-time matval.
  // Without this, SDDP aperture clones inherited construction-time
  // piecewise seepage / production-factor coefficients while the live
  // backend carried the segment-corrected values — producing apertures
  // that were structurally infeasible against the propagated forward
  // state (a large hydrothermal case p51 INFEAS-PROBE 2026-05-12).  Mirrors the
  // `set_col_bounds_raw` replay-record path.
  if (!m_replay_.replaying() && !m_is_throwaway_clone_) {
    m_replay_.set_pending_coeff(row, column, value);
  }
}

double LinearInterface::get_coeff_raw(const RowIndex row,
                                      const ColIndex column) const
{
  // Structural entry: gtopt's own model data (snapshot + recorded
  // overrides) when it is authoritative and resident — no solver call.
  if (matrix_cache_authoritative() && has_decompressed_snapshot()) {
    const auto& flat = m_snapshot_holder_.snapshot().flat_lp;
    const Index r = row;
    const Index col = column;
    if (r >= 0 && r < flat.nrows && col >= 0) {
      const auto& pending = m_replay_.pending_coeffs();
      if (const auto it = pending.find(std::pair {row, column});
          it != pending.end())
      {
        return it->second;
      }
      if (col >= flat.ncols) {
        return 0.0;  // dynamic columns carry no structural entry
      }
      const auto c = static_cast<std::size_t>(col);
      const auto first = static_cast<std::size_t>(flat.matbeg[c]);
      const auto last = static_cast<std::size_t>(flat.matbeg[c + 1]);
      double v = 0.0;
      for (std::size_t k = first; k < last; ++k) {
        if (flat.matind[k] == r) {
          v += flat.matval[k];
        }
      }
      return v;
    }
  }
  ++m_backend_coeff_reads_;
  return backend().get_coeff(row, column);
}

namespace
{

using LiRowEntries = std::vector<std::vector<std::pair<int, double>>>;

/// Rows `[lo, hi)` (all below `flat.nrows`) of @p flat with the recorded
/// raw overrides @p pending on top; columns ascending, no zeros.
void li_flat_rows(
    const FlatLinearProblem& flat,
    Index lo,
    Index hi,
    const std::map<std::pair<RowIndex, ColIndex>, double>& pending,
    LiRowEntries& rows)
{
  for (Index c = 0; c < flat.ncols; ++c) {
    const auto cu = static_cast<std::size_t>(c);
    const auto kb = static_cast<std::size_t>(flat.matbeg[cu]);
    const auto ke = static_cast<std::size_t>(flat.matbeg[cu + 1]);
    for (std::size_t k = kb; k < ke; ++k) {
      const Index r = flat.matind[k];
      if (r >= lo && r < hi && flat.matval[k] != 0.0) {
        rows[static_cast<std::size_t>(r - lo)].emplace_back(static_cast<int>(c),
                                                            flat.matval[k]);
      }
    }
  }
  // Columns ascend by construction; merge duplicates if any.
  for (Index r = lo; r < hi; ++r) {
    auto& row = rows[static_cast<std::size_t>(r - lo)];
    std::size_t w = 0;
    for (std::size_t k = 0; k < row.size(); ++k) {
      if (w > 0 && row[w - 1].first == row[k].first) {
        row[w - 1].second += row[k].second;
      } else {
        row[w++] = row[k];
      }
    }
    row.resize(w);
  }
  for (const auto& [rc, v] : pending) {
    const Index r = rc.first;
    const Index c = rc.second;
    if (r < lo || r >= hi) {
      continue;
    }
    auto& row = rows[static_cast<std::size_t>(r - lo)];
    const auto it =
        std::ranges::lower_bound(row, c, {}, &std::pair<int, double>::first);
    if (it != row.end() && it->first == c) {
      if (v == 0.0) {
        row.erase(it);
      } else {
        it->second = v;
      }
    } else if (v != 0.0) {
      row.insert(it, std::pair {c, v});
    }
  }
}

/// CSR of @p rows.
void li_to_csr(const LiRowEntries& rows, LpRawRows& out)
{
  const auto n = rows.size();
  out.beg.assign(n + 1, 0);
  std::size_t nnz = 0;
  for (std::size_t i = 0; i < n; ++i) {
    out.beg[i] = nnz;
    nnz += rows[i].size();
  }
  out.beg[n] = nnz;
  out.ind.clear();
  out.val.clear();
  out.ind.reserve(nnz);
  out.val.reserve(nnz);
  for (const auto& row : rows) {
    for (const auto& [c, v] : row) {
      out.ind.push_back(c);
      out.val.push_back(v);
    }
  }
}

}  // namespace

const FlatLinearProblem* LinearInterface::model_flat(
    FlatLinearProblem& scratch) const
{
  if (!m_snapshot_holder_.has_data()) {
    return nullptr;
  }
  const auto& snap = m_snapshot_holder_.snapshot();
  if (!snap.flat_lp.matbeg.empty()) {
    return &snap.flat_lp;
  }
  if (!snap.is_compressed()) {
    return nullptr;
  }
  // Compressed (low_memory = compress, after a reconstruct freed the
  // vectors): decompress a private copy; the held snapshot is not
  // touched, so concurrent readers of other cells are safe.
  scratch = FlatLinearProblem {};
  scratch.ncols = snap.flat_lp.ncols;
  scratch.nrows = snap.flat_lp.nrows;
  decompress_flat_lp(scratch, snap.compressed_lp);
  return scratch.matbeg.empty() ? nullptr : &scratch;
}

LpRawRows LinearInterface::get_rows_raw(const Index first,
                                        const Index last) const
{
  LpRawRows out;
  const Index nrows = get_numrows();
  const Index lo = std::clamp<Index>(first, 0, nrows);
  const Index hi = std::clamp<Index>(last, lo, nrows);
  if (hi == lo) {
    return out;
  }
  const auto n = static_cast<std::size_t>(hi - lo);

  // 1. Structural rows from the snapshot (+ recorded overrides).
  Index cached_end = lo;
  LiRowEntries rows(n);
  if (matrix_cache_authoritative()) {
    FlatLinearProblem scratch;
    if (const auto* flat = model_flat(scratch); flat != nullptr) {
      cached_end = std::clamp<Index>(flat->nrows, lo, hi);
      li_flat_rows(*flat, lo, cached_end, m_replay_.pending_coeffs(), rows);
      out.cached_rows = static_cast<std::size_t>(cached_end - lo);
    }
  }

  // 2. Everything else from the solver, one sparse row per call.
  if (cached_end < hi) {
    const auto& be = backend();
    std::vector<int> cols;
    std::vector<double> vals;
    for (Index r = cached_end; r < hi; ++r) {
      be.get_row_coeffs(r, cols, vals);
      ++m_backend_row_reads_;
      auto& row = rows[static_cast<std::size_t>(r - lo)];
      row.reserve(cols.size());
      for (std::size_t k = 0; k < cols.size(); ++k) {
        if (vals[k] != 0.0) {
          row.emplace_back(cols[k], vals[k]);
        }
      }
      std::ranges::sort(row);
    }
    out.solver_rows = static_cast<std::size_t>(hi - cached_end);
  }
  li_to_csr(rows, out);
  return out;
}

std::expected<LpModelView, std::string> LinearInterface::model_view(
    const std::size_t max_matrix_entries) const
{
  if (!m_snapshot_holder_.has_data()) {
    return std::unexpected(std::string {"no flat-LP snapshot is held"});
  }
  if (m_matrix_cache_stale_) {
    return std::unexpected(std::string {
        "the snapshot is stale (rows deleted, LP reloaded or replay "
        "cleared since it was taken)"});
  }
  if (m_is_throwaway_clone_ || m_replay_.replaying()) {
    return std::unexpected(
        std::string {"a throwaway clone or a replay in progress"});
  }
  if (m_model_unmirrored_ != nullptr) {
    return std::unexpected(std::format("{} is not mirrored in the model data",
                                       m_model_unmirrored_));
  }
  FlatLinearProblem scratch;
  const auto* flat = model_flat(scratch);
  if (flat == nullptr) {
    return std::unexpected(
        std::string {"the snapshot holds no matrix (nor a compressed one)"});
  }
  const auto dyn_cols = m_replay_.dynamic_cols();
  const auto dyn_rows = m_replay_.dynamic_rows();
  const auto cuts = m_replay_.active_cuts();
  LpModelView v;
  v.ncols = flat->ncols + static_cast<int>(dyn_cols.size());
  v.nrows = flat->nrows + static_cast<int>(dyn_rows.size() + cuts.size());
  v.flat_nrows = flat->nrows;
  // Every structural write is recorded once a snapshot is held; a size
  // mismatch with the live backend means some path bypassed the record,
  // so do not guess.  A released (or never loaded) cell is not checked:
  // its cached counts predate columns / rows recorded for the next
  // rebuild (the SDDP alpha column is recorded that way).
  const bool have_counts = m_backend_ != nullptr && !m_backend_released_;
  if (have_counts
      && (v.ncols != static_cast<int>(get_numcols())
          || v.nrows != static_cast<int>(get_numrows())))
  {
    return std::unexpected(std::format(
        "the model data give {} rows x {} cols but the LP has {} x {} "
        "(snapshot {} x {}, {} dynamic rows, {} cuts, {} dynamic cols)",
        v.nrows,
        v.ncols,
        get_numrows(),
        get_numcols(),
        flat->nrows,
        flat->ncols,
        dyn_rows.size(),
        cuts.size(),
        dyn_cols.size()));
  }
  const bool with_matrix = max_matrix_entries > 0
      && static_cast<std::size_t>(v.ncols) * static_cast<std::size_t>(v.nrows)
          <= max_matrix_entries;
  v.has_matrix = with_matrix;
  const auto nc = static_cast<std::size_t>(v.ncols);
  const auto nr = static_cast<std::size_t>(v.nrows);

  // Columns: snapshot, then the dynamic columns as `add_cols` emits them.
  v.collb.assign(flat->collb.begin(), flat->collb.end());
  v.colub.assign(flat->colub.begin(), flat->colub.end());
  v.obj.assign(flat->objval.begin(), flat->objval.end());
  v.collb.resize(nc);
  v.colub.resize(nc);
  v.obj.resize(nc);
  const double inv_so = 1.0 / m_scale_objective_;
  for (std::size_t i = 0; i < dyn_cols.size(); ++i) {
    const auto& col = dyn_cols[i];
    const auto j = static_cast<std::size_t>(flat->ncols) + i;
    const auto [lb, ub] = normalize_bounds(col.lowb, col.uppb);
    v.collb[j] = lb;
    v.colub[j] = ub;
    v.obj[j] = col.cost * col.scale * inv_so;
  }
  for (Index c = 0; c < flat->ncols; ++c) {
    const auto j = static_cast<std::size_t>(c);
    v.collb[j] = normalize_bound(v.collb[j]);
    v.colub[j] = normalize_bound(v.colub[j]);
  }

  // Rows: snapshot (raw), then dynamic rows and cuts in physical units.
  v.rowlb.assign(flat->rowlb.begin(), flat->rowlb.end());
  v.rowub.assign(flat->rowub.begin(), flat->rowub.end());
  v.rowlb.resize(nr);
  v.rowub.resize(nr);
  v.row_scale.assign(nr, 1.0);
  for (Index r = 0; r < flat->nrows; ++r) {
    const auto ri = static_cast<std::size_t>(r);
    v.row_scale[ri] = get_row_scale(RowIndex {r});
    v.rowlb[ri] = normalize_bound(v.rowlb[ri]);
    v.rowub[ri] = normalize_bound(v.rowub[ri]);
  }
  LiRowEntries rows(with_matrix ? nr : 0);
  if (with_matrix) {
    li_flat_rows(*flat, 0, flat->nrows, m_replay_.pending_coeffs(), rows);
  }
  auto next = static_cast<std::size_t>(flat->nrows);
  for (const auto& part : {dyn_rows, cuts}) {
    for (const auto& row : part) {
      v.rowlb[next] = normalize_bound(row.lowb);
      v.rowub[next] = normalize_bound(row.uppb);
      if (with_matrix) {
        auto& out = rows[next];
        for (const auto& [col, val] : row.cmap) {
          if (val != 0.0) {
            out.emplace_back(static_cast<Index>(col), val * get_col_scale(col));
          }
        }
        std::ranges::sort(out);
      }
      ++next;
    }
  }

  // Recorded overrides, in replay order, then the unreplayed ones.
  for (const auto& [col, b] : m_replay_.pending_col_bounds()) {
    const auto j = static_cast<std::size_t>(static_cast<Index>(col));
    if (j < nc) {
      v.collb[j] = b.first;
      v.colub[j] = b.second;
    }
  }
  // Recorded row bounds are raw; rows past the snapshot are kept in
  // physical units in the view, so undo their stored row scale.
  const auto nflat_rows = static_cast<std::size_t>(flat->nrows);
  const auto row_phys = [&](std::size_t i, double raw)
  {
    const double b = normalize_bound(raw);
    return (i < nflat_rows || is_pos_inf(b) || is_neg_inf(b))
        ? b
        : b * get_row_scale(RowIndex {static_cast<Index>(i)});
  };
  for (const auto& [row, rhs] : m_replay_.pending_rhs()) {
    const auto i = static_cast<std::size_t>(static_cast<Index>(row));
    if (i < nr) {
      v.rowlb[i] = row_phys(i, rhs);
      v.rowub[i] = row_phys(i, rhs);
    }
  }
  for (const auto& [col, c] : m_model_obj_overrides_) {
    const auto j = static_cast<std::size_t>(static_cast<Index>(col));
    if (j < nc) {
      v.obj[j] = c;
    }
  }
  for (const auto& [row, b] : m_model_row_bounds_) {
    const auto i = static_cast<std::size_t>(static_cast<Index>(row));
    if (i < nr) {
      if (b.first) {
        v.rowlb[i] = row_phys(i, *b.first);
      }
      if (b.second) {
        v.rowub[i] = row_phys(i, *b.second);
      }
    }
  }
  if (with_matrix) {
    // Coefficient writes on rows past the snapshot: raw -> the view's
    // physical-row units (raw x the row's stored scale).
    for (const auto& [rc, val] : m_replay_.pending_coeffs()) {
      const auto i = static_cast<std::size_t>(static_cast<Index>(rc.first));
      if (i < nflat_rows || i >= nr) {
        continue;
      }
      const auto c = static_cast<Index>(rc.second);
      const double pv = val * get_row_scale(rc.first);
      auto& row = rows[i];
      const auto it =
          std::ranges::lower_bound(row, c, {}, &std::pair<int, double>::first);
      if (it != row.end() && it->first == c) {
        if (pv == 0.0) {
          row.erase(it);
        } else {
          it->second = pv;
        }
      } else if (pv != 0.0) {
        row.insert(it, std::pair {c, pv});
      }
    }
    li_to_csr(rows, v.rows);
    v.rows.cached_rows = nr;
  }
  return v;
}

void LinearInterface::throw_if_capturing(std::string_view what) const
{
  if (m_write_capture_ != nullptr) {
    throw std::logic_error(
        std::format("LinearInterface::{}: not allowed while a "
                    "WriteCaptureScope is active (only bound, right-hand "
                    "side and coefficient writes can be captured)",
                    what));
  }
}

// ── Physical coefficient accessors ──
//
// Source-of-truth for the physical ↔ LP coefficient transform is
// `flatten()` in linear_problem.cpp:346-369:
//
//     physical_value = LP_value × col_scale
//   → LP_coeff       = phys_coeff × col_scale
//
// and after row-scale composition (linear_problem.cpp:369):
//
//     LP_coeff       = phys_coeff × col_scale / row_scale
//
// `add_row` (linear_interface.cpp:1265-1270 cut-phase compose_physical
// branch) multiplies elements by `col_scale_ref[col]` before insertion,
// which is the same direction.
//
// Asymmetry vs. bound setters (set_col_low/set_col_upp):
//
//   - Bound: `lowb_LP   = lowb_phys / col_scale`
//            (the bound applies to x_LP, and x_LP = x_phys / col_scale)
//   - Coeff: `coef_LP   = coef_phys × col_scale`
//            (compensates for x_LP = x_phys / col_scale so that the
//             constraint Σ a × x evaluated in physical units is the same
//             value evaluated in LP units)
//   - RHS:   `rhs_LP    = rhs_phys / row_scale`
//            (only row-scale; col_scale never enters the RHS)
//
// Prior to 2026-05 these helpers had the col_scale direction inverted,
// which left a large hydrothermal case cuts off by `col_scale × col_scale` per
// SDDP iteration and produced LB > UB after iter 1.

void LinearInterface::set_coeff(const RowIndex row,
                                const ColIndex column,
                                const double physical_value)
{
  const double cs = get_col_scale(column);
  const double rs = get_row_scale(row);
  set_coeff_raw(row, column, physical_value * cs / rs);
}

double LinearInterface::get_coeff(const RowIndex row,
                                  const ColIndex column) const
{
  const double raw = get_coeff_raw(row, column);
  const double cs = get_col_scale(column);
  const double rs = get_row_scale(row);
  return raw * rs / cs;
}

bool LinearInterface::supports_set_coeff() const noexcept
{
  // A released cell has no backend: reconstruct it (callers query the
  // capability right before writing coefficients anyway) instead of
  // dereferencing null.
  if (m_backend_ == nullptr) {
    try {
      return backend().supports_set_coeff();
    } catch (...) {
      return false;
    }
  }
  return m_backend_->supports_set_coeff();
}

// ── Simple delegations ──

void LinearInterface::set_obj_coeff_raw(const ColIndex index,
                                        const double value)
{
  throw_if_capturing("set_obj_coeff_raw");
  ensure_backend();
  if (!m_replay_.replaying() && !m_is_throwaway_clone_) {
    m_model_obj_overrides_[index] = value;
  }
  if (m_validation_options_.effective_enable()) {
    m_validation_stats_.note_obj(value, index, m_validation_options_);
  }
  m_backend_->set_obj_coeff(index, value);
  invalidate_cached_optimal_on_mutation();
  if (!m_replay_.replaying() && !m_is_throwaway_clone_) {
    m_replay_.set_pending_obj(index, value);
  }
}

void LinearInterface::set_obj_coeff(const ColIndex index,
                                    const double physical_value)
{
  // Mirrors flatten()'s objective composition (linear_problem.cpp):
  //   objval[i] = col.cost * col_scale[i]   (physical → LP cost)
  //   objval[i] /= scale_objective          (global scale_objective divisor)
  // Using `get_col_scale(index)` matches the singular bound setter
  // pattern (`set_col_low`, `set_col_upp`) and degrades to 1.0 when
  // `m_scaling_.col_scales` is empty (bare LinearInterface / unflattened LP),
  // making this a pure pass-through in the unscaled case.
  const double cs = get_col_scale(index);
  set_obj_coeff_raw(index, physical_value * cs / m_scale_objective_);
}

void LinearInterface::set_obj_coeffs_raw(std::span<const double> values)
{
  throw_if_capturing("set_obj_coeffs_raw");
  ensure_backend();
  if (!m_replay_.replaying() && !m_is_throwaway_clone_) {
    m_model_unmirrored_ = "a bulk objective write (set_obj_coeffs_raw)";
  }
  assert(m_backend_ != nullptr);
  // Validation hooks (Phase 2): bulk obj writes feed `note_obj` per
  // value with a synthesised ColIndex location, mirroring the
  // singular path's accounting.  The deferred-format overload only
  // formats the location on the cold (huge-coefficient) branch.
  if (m_validation_options_.effective_enable()) {
    auto cidx = ColIndex {0};
    for (const auto v : values) {
      m_validation_stats_.note_obj(v, cidx, m_validation_options_);
      ++cidx;
    }
  }
  m_backend_->set_obj_coeffs(values.data(), static_cast<int>(values.size()));
  invalidate_cached_optimal_on_mutation();
  if (!m_replay_.replaying() && !m_is_throwaway_clone_) {
    m_replay_.set_pending_obj_bulk(values);
  }
}

// ── Raw column bound setters (LP/solver units) ──

namespace
{
/// Validate a (possibly-stale) ColIndex against the live backend's
/// numcols and throw a descriptive exception if out of range.  The
/// historical failure mode was a segfault inside the solver plugin
/// (CPXchgbds, similar) when a cached col index referenced a column
/// that disappeared on a low-memory rebuild — converting that into a
/// clean ``std::out_of_range`` lets the worker future propagate the
/// error to ``run_*_pass_all_scenes`` and produces a useful exit
/// message instead of an opaque SIGSEGV.
[[gnu::noinline]]
void check_col_index(const char* fn, ColIndex index, Index ncols)
{
  if (const Index i = index.value_of(); i < 0 || i >= ncols) {
    throw std::out_of_range(
        std::format("LinearInterface::{}: col index {} out of range "
                    "[0, {}) — likely a stale ColIndex captured before the "
                    "backend was released and rebuilt with a different layout.",
                    fn,
                    index.value_of(),
                    ncols));
  }
}
}  // namespace

// Per-element wrappers — all bookkeeping (validation, normalize_bound,
// replay-buffer pending-bound capture, cached-optimal invalidation) lives
// once in `set_col_bounds_raw` / `set_col_bounds`.  The 1-element bulk
// dispatch costs three tiny stack arrays and one extra function call;
// the dominant cost — the virtual backend mutation — is unchanged.

void LinearInterface::set_col_low_raw(const ColIndex index, const double value)
{
  const std::array<ColIndex, 1> idx {index};
  const std::array<char, 1> lu {'L'};
  const std::array<double, 1> vals {value};
  set_col_bounds_raw(idx, lu, vals);
}

void LinearInterface::set_col_upp_raw(const ColIndex index, const double value)
{
  const std::array<ColIndex, 1> idx {index};
  const std::array<char, 1> lu {'U'};
  const std::array<double, 1> vals {value};
  set_col_bounds_raw(idx, lu, vals);
}

void LinearInterface::set_col_raw(const ColIndex index, const double value)
{
  const std::array<ColIndex, 1> idx {index};
  const std::array<char, 1> lu {'B'};
  const std::array<double, 1> vals {value};
  set_col_bounds_raw(idx, lu, vals);
}

// ── Physical column bound setters (physical_value / col_scale → LP) ──
//
// Routes through `set_col_bounds` which handles the ±DblMax / ± solver
// infinity / ± std::inf passthrough before applying the col_scale
// descale.  Note: prior to the bulk-unification, the singular setters
// did `physical_value / get_col_scale(index)` unconditionally, which
// silently turned `±DblMax` (a semantic "unbounded" marker) into a
// huge-but-finite value that `normalize_bound` could no longer map
// back to the solver's signed infinity.  The new path fixes that.
//
// Performance note: the singular path deliberately avoids the
// snap-to-existing-bound logic that e58add8f introduced, because the
// aperture-backward pass calls these setters tens of thousands of
// times per iteration and the extra virtual dispatches caused a ~20x
// slowdown on a large hydrothermal case.  The propagation-noise problem that
// motivated the snap is already handled on the *read* side by
// `get_col_sol()`'s optimal-only bound clamp.
void LinearInterface::set_col_low(const ColIndex index,
                                  const double physical_value)
{
  const std::array<ColIndex, 1> idx {index};
  const std::array<char, 1> lu {'L'};
  const std::array<double, 1> vals {physical_value};
  set_col_bounds(idx, lu, vals);
}

void LinearInterface::set_col_upp(const ColIndex index,
                                  const double physical_value)
{
  const std::array<ColIndex, 1> idx {index};
  const std::array<char, 1> lu {'U'};
  const std::array<double, 1> vals {physical_value};
  set_col_bounds(idx, lu, vals);
}

void LinearInterface::set_col(const ColIndex index, const double physical_value)
{
  const std::array<ColIndex, 1> idx {index};
  const std::array<char, 1> lu {'B'};
  const std::array<double, 1> vals {physical_value};
  set_col_bounds(idx, lu, vals);
}

// ── Bulk column-bound setters ──────────────────────────────────────────────
//
// Mirrors `set_obj_coeffs_raw(span)` for the column-bound axis.  The phys
// variant descales finite values by `col_scale[idx[i]]`, but passes
// `±DblMax` / `± solver infinity()` / `± std::numeric_limits<double>::
// infinity()` through unchanged so `normalize_bound` in the raw layer
// can still map them to the active solver's signed infinity.  Dividing
// a finite solver-infinity (e.g. HiGHS 1e30) by a non-unit scale would
// otherwise yield a huge-but-finite value that no longer rounds to the
// solver's infinity threshold, producing an incorrect tight bound.

void LinearInterface::check_cut_drop_box(const ColIndex c,
                                         const char which,
                                         const double value)
{
  const auto it = m_cut_drop_boxes_.find(static_cast<int>(c));
  if (it == m_cut_drop_boxes_.end()) {
    return;
  }
  const auto [lo, hi] = it->second;
  const double tol = 1e-9 * std::max(1.0, std::abs(value));
  const bool widen_low = (which == 'L' || which == 'B') && value < lo - tol;
  const bool widen_upp = (which == 'U' || which == 'B') && value > hi + tol;
  if (!widen_low && !widen_upp) {
    return;
  }
  ++m_cut_drop_widen_count_;
  SPDLOG_WARN(
      "cut coefficient filter: column {} had a cut term dropped with a "
      "relaxation over the box [{:.6g}, {:.6g}] (LP units); its {} bound "
      "now widens to {:.6g}, so that cut may cut off feasible points "
      "(set sddp_options.cut_coeff_safe_drop=false / cut_coeff_rel_eps=0 "
      "to disable the filter)",
      static_cast<int>(c),
      lo,
      hi,
      widen_low ? "lower" : "upper",
      value);
  m_cut_drop_boxes_.erase(it);
}

void LinearInterface::set_col_bounds_raw(
    const std::span<const ColIndex> indices,
    const std::span<const char> lu,
    const std::span<const double> values)
{
  if (indices.empty()) {
    return;
  }
  if (indices.size() != lu.size() || indices.size() != values.size()) {
    throw std::invalid_argument(
        std::format("LinearInterface::set_col_bounds_raw: span size mismatch "
                    "(indices={}, lu={}, values={})",
                    indices.size(),
                    lu.size(),
                    values.size()));
  }

  if (m_write_capture_ != nullptr) {
    // Captured, not applied: no backend access at all.
    for (std::size_t i = 0; i < indices.size(); ++i) {
      const double v = normalize_bound(values[i]);
      auto& b = m_write_capture_->col_bounds[indices[i]];
      if (lu[i] == 'L' || lu[i] == 'B') {
        b.first = v;
      }
      if (lu[i] == 'U' || lu[i] == 'B') {
        b.second = v;
      }
    }
    return;
  }
  ensure_backend();
  assert(m_backend_ != nullptr);

  const auto ncols = m_backend_->get_num_cols();
  const double inf = m_backend_->infinity();
  const double infy_guard = bound_note_guard(inf);
  const bool validate = m_validation_options_.effective_enable();
  const bool record_replay = !m_replay_.replaying() && !m_is_throwaway_clone_;

  // Live raw bounds — needed to populate the OTHER side of a 'L'/'U'
  // pending entry when the column is seen for the first time.  Reading
  // a backend pointer is allocation-free and we only deref it under
  // `record_replay`, so the cost is negligible.
  const double* col_low_live =
      record_replay ? m_backend_->col_lower() : nullptr;
  const double* col_upp_live =
      record_replay ? m_backend_->col_upper() : nullptr;

  const auto n = indices.size();
  std::vector<int> bk_idx;
  std::vector<char> bk_lu;
  std::vector<double> bk_vals;
  bk_idx.reserve(n);
  bk_lu.reserve(n);
  bk_vals.reserve(n);

  for (std::size_t i = 0; i < n; ++i) {
    const ColIndex c = indices[i];
    check_col_index("set_col_bounds_raw", c, ncols);
    const char which = lu[i];
    const double raw = values[i];
    const double normalised = normalize_bound(raw);

    if (validate && bound_needs_note(raw, infy_guard)) {
      m_validation_stats_.note_bound(raw, c, m_validation_options_);
    }

    bk_idx.push_back(c);
    bk_lu.push_back(which);
    bk_vals.push_back(normalised);

    if (!m_cut_drop_boxes_.empty()) {
      check_cut_drop_box(c, which, normalised);
    }

    if (record_replay) {
      const auto cu = static_cast<std::size_t>(c);
      switch (which) {
        case 'L': {
          const double upper_now = col_upp_live[cu];
          m_replay_.set_pending_col_lower(c, normalised, upper_now);
          break;
        }
        case 'U': {
          const double lower_now = col_low_live[cu];
          m_replay_.set_pending_col_upper(c, lower_now, normalised);
          break;
        }
        case 'B':
          m_replay_.set_pending_col_lower(c, normalised, normalised);
          m_replay_.set_pending_col_upper(c, normalised, normalised);
          break;
        default:
          // Same default-skip behaviour as the SolverBackend fallback.
          break;
      }
    }
  }

  m_backend_->set_col_bounds_bulk(static_cast<int>(bk_idx.size()),
                                  bk_idx.data(),
                                  bk_lu.data(),
                                  bk_vals.data());
  invalidate_cached_optimal_on_mutation();
}

void LinearInterface::set_col_bounds(
    const std::span<const ColIndex> indices,
    const std::span<const char> lu,
    const std::span<const double> physical_values)
{
  if (indices.empty()) {
    return;
  }
  if (indices.size() != lu.size() || indices.size() != physical_values.size()) {
    throw std::invalid_argument(
        std::format("LinearInterface::set_col_bounds: span size mismatch "
                    "(indices={}, lu={}, physical_values={})",
                    indices.size(),
                    lu.size(),
                    physical_values.size()));
  }

  // Cache `inf` once — `infinity()` walks a virtual dispatch into
  // the backend (or the cached fallback when the backend is released),
  // and we want one such call per bulk dispatch, not N.  Ensure the
  // backend is loaded first so we read the active solver's infinity,
  // not the stale `m_cached_infinity_` from before reconstruct.  A
  // capture never touches the backend (`set_col_bounds_raw`).
  if (m_write_capture_ == nullptr) {
    ensure_backend();
  }
  const double inf = infinity();

  const auto n = physical_values.size();
  std::vector<double> raw_values;
  raw_values.reserve(n);
  for (std::size_t i = 0; i < n; ++i) {
    const double phys = physical_values[i];
    // Pass through ±DblMax / ± solver infinity / ± std::inf without
    // applying col_scale.  `inf <= DblMax` is the universal solver
    // invariant (CPLEX 1e20, HiGHS 1e30, OSI/CLP 1e30, all ≤ DblMax
    // ≈ 1.8e308), so `phys >= inf` subsumes both `phys >= DblMax`
    // and `std::isinf(phys) && phys > 0`.  Checked explicitly against
    // both inf and DblMax so a future solver with `infinity() > DblMax`
    // would still be covered.  Symmetric check on the negative side
    // collapsed into the same branch — clang-tidy `bugprone-branch-clone`
    // flagged the prior split as a duplicate branch body.
    const bool is_unbounded =
        phys >= inf || phys >= DblMax || phys <= -inf || phys <= -DblMax;
    raw_values.push_back(is_unbounded ? phys
                                      : phys / get_col_scale(indices[i]));
  }
  set_col_bounds_raw(indices, lu, raw_values);
}

// ── Raw row bound setters (LP/solver units) ──

void LinearInterface::set_row_low_raw(const RowIndex index, const double value)
{
  if (m_write_capture_ != nullptr) {
    m_write_capture_->row_bounds[index].first = normalize_bound(value);
    return;
  }
  ensure_backend();
  assert(m_backend_ != nullptr);
  if (m_validation_options_.effective_enable()) {
    const double infy_guard = bound_note_guard(m_backend_->infinity());
    if (bound_needs_note(value, infy_guard)) {
      m_validation_stats_.note_rhs(value, index, m_validation_options_);
    }
  }
  m_backend_->set_row_lower(index, normalize_bound(value));
  invalidate_cached_optimal_on_mutation();
  if (!m_replay_.replaying() && !m_is_throwaway_clone_) {
    m_replay_.set_pending_row_low(index, value);
    m_model_row_bounds_[index].first = normalize_bound(value);
  }
}

void LinearInterface::set_row_upp_raw(const RowIndex index, const double value)
{
  if (m_write_capture_ != nullptr) {
    m_write_capture_->row_bounds[index].second = normalize_bound(value);
    return;
  }
  ensure_backend();
  assert(m_backend_ != nullptr);
  if (m_validation_options_.effective_enable()) {
    const double infy_guard = bound_note_guard(m_backend_->infinity());
    if (bound_needs_note(value, infy_guard)) {
      m_validation_stats_.note_rhs(value, index, m_validation_options_);
    }
  }
  m_backend_->set_row_upper(index, normalize_bound(value));
  invalidate_cached_optimal_on_mutation();
  if (!m_replay_.replaying() && !m_is_throwaway_clone_) {
    m_replay_.set_pending_row_upp(index, value);
    m_model_row_bounds_[index].second = normalize_bound(value);
  }
}

void LinearInterface::set_row_bounds_raw(const RowIndex row,
                                         const double lowb,
                                         const double uppb)
{
  // Mirror the single-side ``set_row_low_raw`` / ``set_row_upp_raw``
  // entry contract: ensure the backend is live before delegating.
  // A mutation issued after ``release_backend()`` would null-deref
  // ``m_backend_`` (flagged by clang-analyzer-core.CallAndMessage).
  if (m_write_capture_ != nullptr) {
    auto& b = m_write_capture_->row_bounds[row];
    b.first = normalize_bound(lowb);
    b.second = normalize_bound(uppb);
    return;
  }
  ensure_backend();
  assert(m_backend_ != nullptr);
  if (m_validation_options_.effective_enable()) {
    const double infy_guard = bound_note_guard(m_backend_->infinity());
    if (bound_needs_note(lowb, infy_guard)) {
      m_validation_stats_.note_rhs(lowb, row, m_validation_options_);
    }
    if (bound_needs_note(uppb, infy_guard) && uppb != lowb) {
      m_validation_stats_.note_rhs(uppb, row, m_validation_options_);
    }
  }
  m_backend_->set_row_bounds(row, normalize_bound(lowb), normalize_bound(uppb));
  invalidate_cached_optimal_on_mutation();
  // Companion replay record — equality rows record into the
  // ``pending_rhs`` channel, ranged / one-sided writes (``lowb != uppb``)
  // into the two one-sided channels (superseding an earlier equality
  // write, as on the backend).  See ``set_coeff_raw`` for the rationale.
  if (!m_replay_.replaying() && !m_is_throwaway_clone_) {
    if (lowb == uppb) {
      m_replay_.set_pending_rhs(row, lowb);
    } else {
      m_replay_.set_pending_row_bounds(row, lowb, uppb);
    }
    m_model_row_bounds_[row] = {normalize_bound(lowb), normalize_bound(uppb)};
  }
}

// ── Physical row bound setters (physical × row_scale → LP) ──

void LinearInterface::set_row_low(const RowIndex index,
                                  const double physical_value)
{
  const double scale = get_row_scale(index);
  set_row_low_raw(index, physical_value / scale);
}

void LinearInterface::set_row_upp(const RowIndex index,
                                  const double physical_value)
{
  const double scale = get_row_scale(index);
  set_row_upp_raw(index, physical_value / scale);
}

void LinearInterface::set_row_bounds(const RowIndex row,
                                     const double physical_lowb,
                                     const double physical_uppb)
{
  const double scale = get_row_scale(row);
  set_row_bounds_raw(row, physical_lowb / scale, physical_uppb / scale);
}

void LinearInterface::set_row_equal_to_raw(const RowIndex row,
                                           const double value)
{
  // Convenience: equality is just both bounds at the same value.
  // Replaces the legacy ``set_rhs_raw`` name — see the header for
  // why the old name was removed.
  set_row_bounds_raw(row, value, value);
}

void LinearInterface::set_row_equal_to(const RowIndex row,
                                       const double physical_value)
{
  const double scale = get_row_scale(row);
  set_row_equal_to_raw(row, physical_value / scale);
}

Index LinearInterface::get_numrows() const
{
  if (m_backend_released_) {
    return m_cache_.numrows();
  }
  return m_backend_->get_num_rows();
}

Index LinearInterface::get_numcols() const
{
  // Defensive against the async-iter-overlap race: a worker thread can
  // call `release_backend()` on a cell whose state the main thread is
  // simultaneously reading via the SDDP state-variable propagation
  // (`get_col_sol` -> `get_numcols()`).  `release_backend` resets the
  // unique_ptr AFTER
  // populating the cache (line ~214 sets `m_cache_.numcols`), so a
  // reader that observes a null `m_backend_` is guaranteed the cache
  // already carries the right value.  Without the null check this
  // function null-derefed at `m_backend_->get_num_cols()` and crashed
  // the run on a large hydrothermal case at iter 4 with default
  // `max_async_spread=2` (full stack trace + bisect: gdb session 2026-05-05).
  if (m_backend_released_ || !m_backend_) {
    return m_cache_.numcols();
  }
  return m_backend_->get_num_cols();
}

void LinearInterface::set_continuous(const ColIndex index)
{
  ensure_backend();
  m_backend_->set_continuous(index);
  if (!m_replay_.replaying() && !m_is_throwaway_clone_
      && m_snapshot_holder_.has_data())
  {
    m_replay_.set_pending_integrality(index, /*is_integer=*/false);
  }
}

void LinearInterface::set_integer(const ColIndex index)
{
  ensure_backend();
  // An LP-only backend (CLP) keeps the integrality flag but solves the
  // column as continuous.  Callers may legitimately mark integers and relax
  // them later (relax_integers / MIP-start relaxations), so warn instead of
  // failing; load_flat() still rejects integer columns on such backends.
  if (!m_backend_->supports_mip()) {
    static std::once_flag warned;
    std::call_once(
        warned,
        [this]
        {
          SPDLOG_WARN(
              "Solver '{}' is LP-only: integer columns are solved as "
              "continuous (the MIP is relaxed).  Pick a MIP-capable solver "
              "(--solver cbc/highs/cplex or the solver_name option) to keep "
              "the integrality.",
              m_solver_name_);
        });
  }
  m_backend_->set_integer(index);
  // Declared-integrality record: columns are usually appended (ascending
  // index), so the insert point is almost always the end.
  const auto col = index.value_of();
  const auto it = std::ranges::lower_bound(m_declared_integer_cols_, col);
  if (it == m_declared_integer_cols_.end() || *it != col) {
    m_declared_integer_cols_.insert(it, col);
  }
  // Replay record (only once a snapshot exists: structural integrality
  // before it is in the flat LP's `colint`).
  if (!m_replay_.replaying() && !m_is_throwaway_clone_
      && m_snapshot_holder_.has_data())
  {
    m_replay_.set_pending_integrality(index, /*is_integer=*/true);
  }
}

void LinearInterface::set_binary(const ColIndex index)
{
  set_integer(index);
  set_col_low_raw(index, 0);
  set_col_upp_raw(index, 1);
}

bool LinearInterface::is_continuous(const ColIndex index) const
{
  return backend().is_continuous(index);
}

bool LinearInterface::is_integer(const ColIndex index) const
{
  return backend().is_integer(index);
}

Index LinearInterface::relax_integers()
{
  // Ensure a live backend before querying / mutating column types.
  // Under compress / rebuild this rehydrates the snapshot so that the
  // post-snapshot integer flags installed by `load_flat` (see
  // `for (auto i : flat_lp.colint)` above) are visible to the
  // backend's `relax_all_integers` override.
  //
  // Routes through the backend's bulk relaxation virtual: each plugin
  // implements `relax_all_integers()` with its native single-call API
  // (CPLEX `CPXchgprobtype`, HiGHS `clearIntegrality`, Gurobi
  // `GRBsetcharattrarray`, OSI `setContinuous(const int*, int)`,
  // MindOpt default loop), so this is one backend call instead of
  // a per-column dispatch loop on the hot SDDP aperture path.
  ensure_backend();
  const auto n = Index {m_backend_->relax_all_integers()};
  invalidate_cached_optimal_on_mutation();
  if (!m_replay_.replaying() && !m_is_throwaway_clone_
      && m_snapshot_holder_.has_data())
  {
    m_replay_.set_pending_relax_all();
  }
  return n;
}

Index LinearInterface::restore_integers(const std::span<const int> integer_cols)
{
  ensure_backend();
  const auto n = Index {m_backend_->restore_integers(integer_cols)};
  invalidate_cached_optimal_on_mutation();
  if (!m_replay_.replaying() && !m_is_throwaway_clone_
      && m_snapshot_holder_.has_data())
  {
    for (const auto c : integer_cols) {
      m_replay_.set_pending_integrality(ColIndex {c}, /*is_integer=*/true);
    }
  }
  return n;
}

Index LinearInterface::unfix_mip()
{
  ensure_backend();
  return Index {m_backend_->unfix_mip()};
}

bool LinearInterface::mip_fixed()
{
  ensure_backend();
  return m_backend_->mip_fixed();
}

bool LinearInterface::has_integer_cols() const
{
  // `is_integer` reads the live backend flags; trigger a reconstruct
  // under compress / rebuild so post-snapshot integrality (installed by
  // `load_flat` from `flat_lp.colint`) is visible.  Const method, but
  // `ensure_backend()` is non-const — route through the mutable
  // `backend()` accessor which performs the reconstruct internally.
  const auto n = backend().get_num_cols();
  for (int i = 0; i < n; ++i) {
    if (m_backend_->is_integer(i)) {
      return true;
    }
  }
  return false;
}

// ── fix_integers_and_resolve ─ moved to linear_interface_solve.cpp
//   (delegates to the backend's `fix_mip_and_resolve_duals` virtual; lives
//    next to `resolve` so it shares the effective-options helper).

// ── Names & LP file output ─ moved to linear_interface_labels.cpp
// ── Solve ─ moved to linear_interface_solve.cpp
//
// `generate_labels_from_maps`, `materialize_labels`,
// `compress_labels_meta_if_needed`, `ensure_labels_meta_decompressed`,
// `push_names_to_solver`, `write_lp` live in
// `source/linear_interface_labels.cpp`.
//
// `initial_solve`, `resolve`, and the algorithm-fallback helper
// `next_fallback_algo` live in `source/linear_interface_solve.cpp`.

// ── Lazy crossover ──

void LinearInterface::ensure_duals()
{
  // Some LP states have no duals to ensure — this is normal, not an
  // error.  Callers must handle the "no duals available" outcome by
  // observing an empty cache span on the next read.
  //
  //   (a) Backend released under `LowMemoryMode::compress` and the
  //       cache was wiped (`invalidate_cached_optimal_on_mutation`)
  //       between the last solve and the release — typical for cells
  //       whose last op was a Benders `add_row` with no subsequent
  //       resolve.  Reconstructing the backend just to re-solve for
  //       duals would force a full re-solve per call, which is
  //       prohibitively expensive at cascade-transition
  //       `update_stored_cut_duals` time (every L0 cell would
  //       otherwise re-solve here).  Accept the missing duals — the
  //       caller's prior `cut.dual` (captured at cut creation) is
  //       the right fallback.
  //
  //   (b) Backend null pre-`load_flat` / mid-shutdown.
  //
  if (m_backend_ == nullptr || m_backend_released_) {
    return;
  }
  // The solve already produced usable duals; `crossover` is the single knob:
  //
  //   * simplex, or barrier WITH crossover (the default) — vertex (basic)
  //     reduced costs / row prices are available by construction.
  //   * barrier WITHOUT crossover (`crossover == false`) — the solve stops at
  //     the interior point, but CPLEX/HiGHS still expose the **interior**
  //     reduced costs (`CplexSolverBackend::reduced_cost()` → `CPXgetdj`).
  //     Those are a valid optimal dual (the unique analytic-center dual ⇒ a
  //     valid value-function subgradient), so they are used DIRECTLY.
  //
  // `ensure_duals()` therefore performs no lazy crossover re-solve: a caller
  // that sets `crossover == false` is taken at its word ("the interior duals
  // are fine").  This is what makes barrier/no-crossover SDDP reproducible
  // across `low_memory` modes — a crossover re-solve here would recover
  // BASIS-DEPENDENT vertex duals, non-unique under degeneracy, reintroducing
  // the off↔compress cut divergence.  Callers needing basic duals leave
  // `crossover` at its `true` default.
}

// ── Status ──

int LinearInterface::get_status() const
{
  // A solution installed by `install_solution` is optimal for this LP.
  if (m_solution_installed_) {
    return 0;
  }
  // Refused (`refuse_solution`): the solver failed, whatever it says.  The
  // MIP incumbent a bailed fixed-integer pass put back is still optimal.
  if (m_solution_refused_ && !is_optimal()) {
    return 1;
  }
  if (m_backend_released_) {
    return m_cache_.is_optimal() ? 0 : -1;
  }
  try {
    if (m_backend_->is_proven_optimal()) {
      return 0;
    }
    if (m_backend_->is_abandoned()) {
      return 1;
    }
    if (m_backend_->is_proven_dual_infeasible()
        || m_backend_->is_proven_primal_infeasible())
    {
      return 2;
    }
    return 3;
  } catch (...) {
    return 1;
  }
}

std::optional<double> LinearInterface::get_kappa() const
{
  // Prefer the solve-time cache when available so a later backend
  // re-query (which some backends answer with a recomputed / stale
  // value) cannot perturb downstream readers.  Falls through to the
  // live backend only when the cache hasn't been populated yet
  // (pre-solve reads, LP under construction).
  // After a solve the cache holds that solve's single query, even when
  // it was nullopt (kappa_mode = off, or no kappa from this backend): no
  // second backend query for the same solve.
  if (const auto& cached = m_cache_.kappa();
      cached.has_value() || m_solve_kappa_read_)
  {
    return cached;
  }
  if (m_backend_released_) {
    return std::nullopt;
  }
  return backend_kappa();
}

namespace
{
// Process-wide diagnostic counter; atomic, updated from solver threads.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<std::size_t> g_total_kappa_queries {0};
}  // namespace

std::size_t LinearInterface::total_kappa_queries() noexcept
{
  return g_total_kappa_queries.load(std::memory_order_relaxed);
}

std::optional<double> LinearInterface::backend_kappa() const
{
  if (resolve_kappa_mode(m_last_solver_options_.kappa_mode) == KappaMode::off) {
    return std::nullopt;
  }
  ++m_kappa_queries_;
  g_total_kappa_queries.fetch_add(1, std::memory_order_relaxed);
  const auto k = m_backend_->get_kappa();
  if (!k.has_value()) {
    return std::nullopt;
  }
  // A solver "infinity" (CPLEX's 1e75 sentinel, +inf, NaN) is not a
  // condition number: report no kappa rather than poison max_kappa,
  // solution.csv and the high-kappa warning with it.
  if (const auto finite = finite_kappa(*k); finite.has_value()) {
    return finite;
  }
  SPDLOG_DEBUG(
      "{}: solver reported kappa {:g} (not a finite condition "
      "number); treated as unavailable",
      get_prob_name(),
      *k);
  return std::nullopt;
}

void LinearInterface::query_solve_kappa()
{
  const auto k = backend_kappa();
  m_cache_.set_kappa(k);
  m_solve_kappa_read_ = true;
  if (k.has_value()) {
    m_solver_stats_.max_kappa = std::max(m_solver_stats_.max_kappa, *k);
  }
}

RowDiagnostics LinearInterface::diagnose_row(const RowIndex row) const
{
  const auto ncols = get_numcols();

  RowDiagnostics diag {
      .row = row,
  };

  // Row name (if available)
  const auto& rin = *m_labels_.row_index_to_name;
  if (static_cast<size_t>(row) < rin.size()) {
    diag.name = rin[row];
  }

  // Row bounds (raw LP units)
  const auto row_lb = std::span(m_backend_->row_lower(), get_numrows());
  const auto row_ub = std::span(m_backend_->row_upper(), get_numrows());
  diag.rhs_lb = row_lb[row];
  diag.rhs_ub = row_ub[row];

  // Scan all columns for non-zero coefficients in this row
  const auto& cin = *m_labels_.col_index_to_name;
  for (const auto col : iota_range<ColIndex>(0, ncols)) {
    const double v = get_coeff_raw(row, col);
    if (v == 0.0) {
      continue;
    }
    const double abs_v = std::abs(v);
    ++diag.num_nonzeros;

    const auto& col_name =
        (static_cast<size_t>(col) < cin.size()) ? cin[col] : "";

    if (abs_v < diag.min_abs_coeff) {
      diag.min_abs_coeff = abs_v;
      diag.min_col_name = col_name;
    }
    if (abs_v > diag.max_abs_coeff) {
      diag.max_abs_coeff = abs_v;
      diag.max_col_name = col_name;
    }
  }

  if (diag.num_nonzeros > 0 && diag.min_abs_coeff > 0.0) {
    diag.coeff_ratio = diag.max_abs_coeff / diag.min_abs_coeff;
  }

  return diag;
}

bool LinearInterface::is_optimal() const
{
  // **Off-mode invariant (I6):** off owns no LI-side cache — query
  // the live backend directly.  Under off the backend is always
  // alive (release_backend is a no-op), so this is a single in-line
  // CPLEX call (effectively free) and avoids carrying a parallel
  // cached flag whose only purpose would be to mirror the backend.
  if (m_solution_installed_) {
    return true;  // `install_solution` (numerical accept)
  }
  if (m_low_memory_mode_ == LowMemoryMode::off) {
    return !m_solution_refused_ && m_backend_ != nullptr
        && m_backend_->is_proven_optimal();
  }
  // Compress/snapshot: the LI-side cached flag is the source of truth.
  // Set inside `populate_solution_cache_post_solve` (eagerly post-solve)
  // and cleared inside `invalidate_cached_optimal_on_mutation` on every
  // structural mutation.  This survives `release_backend()` —
  // critical for cross-phase reads in SDDP backward.
  return m_cache_.is_optimal();
}

bool LinearInterface::is_dual_infeasible() const
{
  if (m_backend_released_) {
    return false;
  }
  return m_backend_->is_proven_dual_infeasible();
}

bool LinearInterface::is_prim_infeasible() const
{
  if (m_backend_released_) {
    return false;
  }
  return m_backend_->is_proven_primal_infeasible();
}

double LinearInterface::get_obj_value_raw() const
{
  // Raw-scale objective straight from the backend.  The LP-external
  // `m_scaling_.obj_constant_raw` (algebraic constants from variable
  // substitutions — e.g. the P0 demand-failure `fail = lmax − load` rewrite —
  // and the boundary-cut / α-rebase constant) is now handed to the solver's
  // NATIVE objective offset via `set_obj_offset` (on `load_flat` and every
  // `add_obj_constant`), so `m_backend_->obj_value()` ALREADY includes it.
  // Re-adding `m_scaling_.obj_constant_raw` here would double-count.  The
  // released-backend cache mirrors the same offset-inclusive value.
  // An installed solution (`install_solution`) carries its own value.
  // A fixed-integer pass that bailed on a refused solution put the MIP
  // incumbent back; the backend still reports the refused objective.
  return (m_backend_released_ || m_solution_installed_
          || (m_solution_refused_ && m_duals_unavailable_))
      ? m_cache_.obj_value()
      : m_backend_->obj_value();
}

double LinearInterface::get_obj_value() const
{
  // Physical (post-`scale_objective`) view: simply the raw value
  // multiplied back up by `scale_objective`.  `obj_constant_raw`
  // is already folded into `get_obj_value_raw()`, so multiplying
  // gives `(solver_raw + obj_constant_raw) × scale_objective`
  // = `solver_raw × scale_objective + obj_constant_phys`, matching
  // the algebraic objective of the pre-substitution formulation.
  return get_obj_value_raw() * m_scale_objective_;
}

void LinearInterface::add_obj_constant(double c) noexcept
{
  // Convert physical (caller-facing) → raw (storage) scale.  Mirrors
  // the `m_obj_constant_ / scale_obj` conversion done at `flatten()`
  // time so that the running `m_scaling_.obj_constant_raw` always lives on
  // the same basis as the solver's value, letting
  // `get_obj_value_raw()` compose them with a plain add.
  const double c_raw = c / m_scale_objective_;
  m_scaling_.obj_constant_raw += c_raw;

  // Push the NEW ABSOLUTE total to the backend's native objective offset so
  // the live solver's reported objective (and MIP relative-gap) reflects it
  // immediately.  Guarded on a live backend: when released (low_memory), the
  // snapshot mirror below carries the value and the next `load_flat`
  // reconstruct re-applies it via `set_obj_offset`.
  if (!m_backend_released_ && m_backend_ != nullptr) {
    m_backend_->set_obj_offset(m_scaling_.obj_constant_raw);
  }

  // Mirror the addition into the held snapshot's flat LP.  Scalar
  // fields on `FlatLinearProblem` (incl. `obj_constant_raw`,
  // `scale_objective`, `nrows`, `ncols`) survive compression /
  // decompression — only the bulk vectors are encoded into the
  // compressed buffer (see `compress_flat_lp` /
  // `decompress_flat_lp` in `memory_compress.cpp`).  This single
  // line therefore covers both snapshot states, ensuring a later
  // `load_flat` reconstruct re-establishes the same raw constant.
  if (m_snapshot_holder_.has_data()) {
    m_snapshot_holder_.snapshot_mut().flat_lp.obj_constant_raw += c_raw;
  }
}

void LinearInterface::set_col_sol(const std::span<const double> sol)
{
  if (sol.data() != nullptr) {
    m_backend_->set_col_solution(sol.data());
  }
}

void LinearInterface::set_row_dual(const std::span<const double> dual)
{
  if (dual.data() != nullptr) {
    m_backend_->set_row_price(dual.data());
  }
}

bool LinearInterface::set_mip_start(const std::span<const double> col_values,
                                    const MipStartEffort effort)
{
  ensure_backend();
  return m_backend_->set_mip_start(col_values, effort);
}

std::optional<Basis> LinearInterface::get_basis() const
{
  // A basis only exists on a live, simplex/crossover-solved backend.  After
  // release_backend() the snapshot holds primal/dual vectors but no basis, so
  // there is nothing to reconstruct — report "none" rather than rebuild.
  if (m_backend_ == nullptr) {
    return std::nullopt;
  }
  return m_backend_->get_basis();
}

bool LinearInterface::set_basis(Basis basis)
{
  if (basis.empty()) {
    return false;
  }
  ensure_backend();
  // Reconcile a basis captured from a related LP (cuts may have appended
  // rows since) to the current dimensions before the backend installs it.
  reconcile_basis(basis,
                  static_cast<std::size_t>(get_numcols()),
                  static_cast<std::size_t>(get_numrows()));
  return m_backend_->set_basis(basis);
}

void LinearInterface::clear_basis()
{
  if (m_backend_ != nullptr) {
    m_backend_->clear_basis();
  }
}

std::optional<std::vector<std::string>> LinearInterface::diagnose_infeasibility(
    const int max_items)
{
  // Confidential market mode: no conflict / IIS refinement (row bounds
  // and coefficients of the offers must not reach a log).
  if (confidential_mode_active()) {
    return std::nullopt;
  }
  ensure_backend();
  auto raw = m_backend_->diagnose_infeasibility(max_items);
  if (!raw) {
    return raw;
  }
  // The backend reports a generic "row_<N>" when the solver holds no row
  // names; enrich each with this interface's own row label (class /
  // constraint name) so the conflict is human-readable (e.g. a Commitment
  // min-down-time row).
  constexpr std::string_view prefix {"row_"};
  for (auto& entry : *raw) {
    if (!entry.starts_with(prefix)) {
      continue;
    }
    // Parse the "row_<N>" numeric suffix; skip anything that isn't a
    // clean all-digits index (std::from_chars rejects junk + overflow).
    const auto digits = std::string_view {entry}.substr(prefix.size());
    int idx = 0;
    const auto [ptr, ec] =
        std::from_chars(digits.data(), digits.data() + digits.size(), idx);
    if (ec != std::errc {} || ptr != digits.data() + digits.size()) {
      continue;
    }
    if (const auto* lbl = row_label_at(RowIndex {static_cast<Index>(idx)});
        lbl != nullptr && !lbl->constraint_name.empty())
    {
      entry += std::format(" [{}:{}]", lbl->class_name, lbl->constraint_name);
    }
  }
  return raw;
}

}  // namespace gtopt
