/**
 * @file      lp_cache.hpp
 * @brief     LpCache — post-solve scalar + vector cache for LinearInterface
 * @date      2026-05-04
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `LpCache` owns the 9 post-solve cache fields that previously lived
 * directly on `LinearInterface` as `m_cached_*_`.  Extraction is
 * Phase 1 of the `LinearInterface` split.
 *
 * Lifecycle:
 *   * Default-constructed: all empty / zero / nullopt / false.
 *   * After a successful solve: scalars (`obj_value`, `kappa`,
 *     `numrows`, `numcols`) are set, `is_optimal` is true,
 *     `backend_solution_fresh` is true, and the three vectors hold
 *     the post-solve primal / dual values (compress mode only —
 *     under `LowMemoryMode::off` the live backend is the source of
 *     truth and the vectors stay empty).
 *   * On structural mutation: `invalidate_optimal_on_mutation()`
 *     flips `is_optimal` to false; the vectors are not touched
 *     (callers may still read them via the empty-fallback path used
 *     by cut-construction code after backend release).
 *   * On backend reconstruct: `mark_solution_fresh(false)` —
 *     scalars + vectors stay; only the "live backend has fresh
 *     solution" gate is cleared until the next `resolve()` lands.
 *
 * Invariants (asserted in debug, see `validate_consistency()`):
 *   * **C1.**  `is_optimal()` ⇒ `col_sol().size() == numcols()`.
 *   * **C2.**  `invalidate_optimal_on_mutation()` is idempotent and
 *              does NOT clear the col_sol / col_cost / row_dual
 *              vectors.
 *   * **C3.**  `drop_solution_caches()` clears `col_sol` +
 *              `col_cost`, leaves `row_dual` and the scalars intact.
 *   * **C4.**  `set_is_optimal(true)` is the only path that flips
 *              the optimality flag to true.
 *   * **C5.**  `mark_solution_fresh(true)` fires inside `timed_solve`
 *              before the optimality check; `mark_solution_fresh(false)`
 *              fires on every `reconstruct_backend()`.
 *   * **C6.**  `size_bytes()` reports the total bytes held by the
 *              three vectors.
 *   * **C7.**  `col_sol_buffer(n)` / `col_cost_buffer(n)` /
 *              `row_dual_buffer(n)` `resize` the underlying vector
 *              and return a span over it — the only write entry-
 *              point that backends use via `SolverBackend::fill_*`.
 *   * **C8.**  Default-constructed `LpCache{}` reports
 *              `is_optimal() == false`, `obj_value() == 0.0`,
 *              `numrows() == 0`, `numcols() == 0`,
 *              `kappa() == std::nullopt`, all spans empty.
 */

#pragma once

#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/lp_matrix_enums.hpp>
#include <gtopt/memory_compress.hpp>

namespace gtopt
{

class SpillStore;

/// Where a released cell's solution vectors wait
/// (`lp_matrix_options.solution_cache_storage`).  `memory` = as they are
/// (the previous behaviour); `compressed` / `disk` = packed by
/// `LpCache::park()` with @p codec + XXH3 (@p checksum), on disk through
/// @p store (`compressed` when it is null), restored by the first read.
struct SolutionCacheStorage
{
  ResidentStorage storage {ResidentStorage::memory};
  CompressionCodec codec {CompressionCodec::zstd};
  bool checksum {true};
  SpillStore* store {nullptr};
  std::string key {};  ///< blob key prefix (unique per cell)
};

/**
 * @brief Post-solve cache for LinearInterface.
 *
 * Owns the 9 scalar / vector fields that hold the most recent
 * successful solve's outputs (objective value, kappa, row/col
 * counts, optimality flag, primal/dual vectors).  Used by
 * downstream readers — `OutputContext`, Benders cut assembly, SDDP
 * state propagation — to access the solution after the solver
 * backend has been released under `LowMemoryMode::compress`,
 * without paying for a re-solve.
 *
 * Empty when the backend was never released, never solved to
 * optimum, or `LowMemoryMode::off` (in which case the live
 * backend is the canonical source of truth and the LI getters
 * read directly from `SolverBackend::col_solution()` etc.).
 */
class LpCache
{
public:
  // ── Read accessors ──────────────────────────────────────────────────────

  [[nodiscard]] constexpr auto obj_value() const noexcept -> double
  {
    return m_obj_value_;
  }
  [[nodiscard]] constexpr auto kappa() const noexcept
      -> const std::optional<double>&
  {
    return m_kappa_;
  }
  [[nodiscard]] constexpr auto numrows() const noexcept -> Index
  {
    return m_numrows_;
  }
  [[nodiscard]] constexpr auto numcols() const noexcept -> Index
  {
    return m_numcols_;
  }
  [[nodiscard]] constexpr auto is_optimal() const noexcept -> bool
  {
    return m_is_optimal_;
  }
  [[nodiscard]] constexpr auto backend_solution_fresh() const noexcept -> bool
  {
    return m_backend_solution_fresh_;
  }
  /// The solution vectors.  On a parked cache (`solution_cache_storage
  /// = compressed | disk`) the first read restores all five vectors
  /// from the packed copy (thread-safe; the checksum is verified:
  /// `MemoryChecksumError`); they stay resident until the next `park()`.
  /// The returned span is valid until the next `park()` or write.
  [[nodiscard]] auto col_sol() const -> std::span<const double>
  {
    restore_if_parked();
    return m_col_sol_;
  }
  [[nodiscard]] auto col_cost() const -> std::span<const double>
  {
    restore_if_parked();
    return m_col_cost_;
  }
  [[nodiscard]] auto row_dual() const -> std::span<const double>
  {
    restore_if_parked();
    return m_row_dual_;
  }
  /// Cached column-bound vectors snapshotted post-solve via
  /// `SolverBackend::fill_col_lower` / `fill_col_upper`.  When
  /// non-empty these are the source of truth for `get_col_low_raw` /
  /// `get_col_upp_raw` and the `get_col_sol()` clamp path under
  /// `low_memory = compress` — preventing each read from forcing the
  /// CPLEX/MindOpt/Gurobi backend to allocate a full
  /// `numcols`-sized scratch on its own (`m_collb_` / `m_colub_`).
  /// Empty under `LowMemoryMode::off` (live backend serves bounds
  /// directly).
  [[nodiscard]] auto col_low() const -> std::span<const double>
  {
    restore_if_parked();
    return m_col_low_;
  }
  [[nodiscard]] auto col_upp() const -> std::span<const double>
  {
    restore_if_parked();
    return m_col_upp_;
  }

  /// Logical vector sizes, parked or not (no restore).
  [[nodiscard]] auto col_sol_size() const noexcept -> std::size_t
  {
    return vector_size(0);
  }
  [[nodiscard]] auto col_cost_size() const noexcept -> std::size_t
  {
    return vector_size(1);
  }
  [[nodiscard]] auto row_dual_size() const noexcept -> std::size_t
  {
    return vector_size(2);
  }
  [[nodiscard]] auto col_low_size() const noexcept -> std::size_t
  {
    return vector_size(3);
  }
  [[nodiscard]] auto col_upp_size() const noexcept -> std::size_t
  {
    return vector_size(4);
  }

  // ── Parking (`solution_cache_storage`) ──────────────────────────────────

  /// Configure the parking of this cache.  `memory` (default) makes
  /// `park()` a no-op: the previous behaviour.
  void set_storage(SolutionCacheStorage storage);
  [[nodiscard]] auto storage() const noexcept -> ResidentStorage
  {
    return m_storage_.storage;
  }

  /// Pack the five vectors (`compressed`: in RAM; `disk`: a SpillStore
  /// blob) and free them.  A cache restored by a read and not written
  /// since is re-parked by freeing it (its packed copy is kept).  No-op
  /// for `memory`, an empty cache or an already parked one.  Call only
  /// from the thread owning the cell, with no span of it in use.
  /// @throws on a compression / spill error (the vectors stay).
  void park();

  /// Whether the vectors are packed away (a read restores them).
  [[nodiscard]] auto parked() const noexcept -> bool
  {
    return m_parked_.load(std::memory_order_acquire);
  }

  /// Bytes of the packed copy held in RAM / on disk (0 when none).
  [[nodiscard]] auto packed_ram_bytes() const noexcept -> std::size_t;
  [[nodiscard]] auto packed_disk_bytes() const noexcept -> std::size_t;

  /// Process-wide count of restores (stats / tests).
  [[nodiscard]] static auto restore_count() noexcept -> std::size_t;

  /// Process-wide count of raw-vector accesses made while the cache was
  /// parked: always 0 (every access restores first).  A non-zero value
  /// is a bug: debug builds also assert.
  [[nodiscard]] static auto parked_raw_reads() noexcept -> std::size_t;

  /// Test hook: read the raw col_sol vector WITHOUT restoring (bumps
  /// `parked_raw_reads()` when parked).  Never used in production.
  [[nodiscard]] auto test_raw_col_sol_size() const noexcept -> std::size_t;

  // ── Scalar write helpers ────────────────────────────────────────────────

  constexpr void set_obj_value(double v) noexcept { m_obj_value_ = v; }
  constexpr void set_kappa(std::optional<double> v) noexcept { m_kappa_ = v; }
  constexpr void set_numrows(Index v) noexcept { m_numrows_ = v; }
  constexpr void set_numcols(Index v) noexcept { m_numcols_ = v; }

  /// **C4** — flip the optimality flag.  The only path that may set
  /// it to `true`.  Callers that pass `false` here are equivalent to
  /// `invalidate_optimal_on_mutation()` (kept distinct for call-site
  /// readability).
  constexpr void set_is_optimal(bool v) noexcept { m_is_optimal_ = v; }

  /// **C5** — track whether the live backend's `col_solution()` /
  /// `is_proven_optimal()` reflect a fresh solve.  Cleared on
  /// `reconstruct_backend()`; set on successful `resolve()` /
  /// `initial_solve()`.
  constexpr void mark_solution_fresh(bool v) noexcept
  {
    m_backend_solution_fresh_ = v;
  }

  // ── Span-out write buffers (C7) ─────────────────────────────────────────

  /// Resize the col_sol vector to `n` elements and return a writable
  /// span over it.  The single write entry-point used by
  /// `SolverBackend::fill_col_sol(span)` in compress mode.
  [[nodiscard]] auto col_sol_buffer(std::size_t n) -> std::span<double>
  {
    prepare_write();
    m_col_sol_.resize(n);
    return {m_col_sol_.data(), m_col_sol_.size()};
  }
  [[nodiscard]] auto col_cost_buffer(std::size_t n) -> std::span<double>
  {
    prepare_write();
    m_col_cost_.resize(n);
    return {m_col_cost_.data(), m_col_cost_.size()};
  }
  [[nodiscard]] auto row_dual_buffer(std::size_t n) -> std::span<double>
  {
    prepare_write();
    m_row_dual_.resize(n);
    return {m_row_dual_.data(), m_row_dual_.size()};
  }
  [[nodiscard]] auto col_low_buffer(std::size_t n) -> std::span<double>
  {
    prepare_write();
    m_col_low_.resize(n);
    return {m_col_low_.data(), m_col_low_.size()};
  }
  [[nodiscard]] auto col_upp_buffer(std::size_t n) -> std::span<double>
  {
    prepare_write();
    m_col_upp_.resize(n);
    return {m_col_upp_.data(), m_col_upp_.size()};
  }

  // ── Higher-level mutation hooks ─────────────────────────────────────────

  /// **C2** — flip `is_optimal` to false.  Idempotent.  Does NOT
  /// clear the col_sol / col_cost / row_dual vectors (some readers
  /// in compress mode still want the last-known values via the
  /// empty-fallback path even after a structural mutation).
  constexpr void invalidate_optimal_on_mutation() noexcept
  {
    m_is_optimal_ = false;
  }

  /// **C3** — drop col_sol + col_cost (the largest-footprint
  /// vectors), keep row_dual + scalars + optimality flag.  Used
  /// after the iteration's state CSV has been written and the
  /// backward pass has consumed any reduced-cost data — the row
  /// duals + objective value are still needed downstream for output
  /// writing.
  void drop_solution_caches() noexcept
  {
    if (drop_parked(kColSolBit | kColCostBit)) {
      return;
    }
    m_col_sol_.clear();
    m_col_sol_.shrink_to_fit();
    m_col_cost_.clear();
    m_col_cost_.shrink_to_fit();
  }

  /// Drop every cached solution + column-bound vector (col_sol,
  /// col_cost, row_dual, col_low, col_upp) and clear the optimality
  /// flag.  Used by `reconstruct_backend()` and `release_backend()`
  /// paths that fully invalidate the cached solve.  The col-bound
  /// vectors are evicted through `clear_col_bounds_cache()` so the
  /// eviction policy lives in exactly one place.
  void clear_all_solution_vectors() noexcept
  {
    discard_packed();
    m_col_sol_.clear();
    m_col_sol_.shrink_to_fit();
    m_col_cost_.clear();
    m_col_cost_.shrink_to_fit();
    m_row_dual_.clear();
    m_row_dual_.shrink_to_fit();
    clear_col_bounds_cache();
  }

  /// Drop only the column-bound cache vectors (col_low + col_upp).
  ///
  /// Called from `reconstruct_backend()` to prevent stale forward-pass
  /// solver bounds (which may reflect internal presolve tightening) from
  /// being served by `get_col_low_raw()` / `get_col_upp_raw()` during the
  /// subsequent backward-pass `apply_alpha_floor` infinity checks.  Under
  /// `LowMemoryMode::compress`, `populate_solution_cache_post_solve()`
  /// snapshots solver-internal column bounds after every solve — including
  /// any presolve-tightened finite values — into these vectors.  Without
  /// this clear, the stale values survive the `apply_post_load_replay`
  /// cycle (the `ReplayGuard` suppresses `invalidate_cached_optimal_on_
  /// mutation()` during replay), causing `is_pos_inf` / `is_neg_inf` to
  /// mis-classify a state-variable column as bounded when it should be
  /// structurally unbounded, which makes the alpha floor formula compute
  /// a deeply negative floor and drives UB negative under 2+ scenarios.
  /// The primal/dual solution vectors (col_sol, col_cost, row_dual) are
  /// intentionally left intact: they are gated on `is_optimal()` (cleared
  /// by `mark_solution_fresh(false)` in `reconstruct_backend()`) so no
  /// consumer reads them after reconstruction without a fresh solve.
  void clear_col_bounds_cache() noexcept
  {
    if (drop_parked(kColLowBit | kColUppBit)) {
      return;
    }
    m_col_low_.clear();
    m_col_low_.shrink_to_fit();
    m_col_upp_.clear();
    m_col_upp_.shrink_to_fit();
  }

  // ── Diagnostic ──────────────────────────────────────────────────────────

  /// **C6** — total bytes held by the cached vectors.  Used by
  /// `LinearInterface::cache_size_bytes()` for memory-usage reporting
  /// / TUI dashboards.  Includes the three solution vectors plus the
  /// two column-bound vectors snapshotted post-solve.
  [[nodiscard]] auto size_bytes() const noexcept -> std::size_t
  {
    if (parked()) {
      return 0;  // resident vectors freed; see packed_ram_bytes()
    }
    return (m_col_sol_.size() + m_col_cost_.size() + m_row_dual_.size()
            + m_col_low_.size() + m_col_upp_.size())
        * sizeof(double);
  }

  /// **C1** debug self-check.  Returns true iff the cache is
  /// internally consistent (`is_optimal` ⇒ vector sizes match
  /// scalar counts).  Returns true when `is_optimal` is false (no
  /// constraint on vector sizes in that case).
  [[nodiscard]] auto validate_consistency() const noexcept -> bool
  {
    if (!m_is_optimal_) {
      return true;
    }
    const auto ncols_sz = static_cast<std::size_t>(m_numcols_);
    const auto nrows_sz = static_cast<std::size_t>(m_numrows_);
    const auto sol_n = col_sol_size();
    const auto cost_n = col_cost_size();
    const auto dual_n = row_dual_size();
    // col_sol / col_cost are populated together; row_dual is
    // populated independently (compress mode only writes all 3
    // simultaneously, but `drop_solution_caches()` clears 2/3 while
    // leaving `is_optimal` set).  Treat empty vectors as "valid
    // (already consumed)" rather than a violation.
    const bool col_sol_ok = sol_n == 0 || sol_n == ncols_sz;
    const bool col_cost_ok = cost_n == 0 || cost_n == ncols_sz;
    const bool row_dual_ok = dual_n == 0 || dual_n == nrows_sz;
    return col_sol_ok && col_cost_ok && row_dual_ok;
  }

  LpCache();
  ~LpCache();
  LpCache(const LpCache&) = delete;
  LpCache& operator=(const LpCache&) = delete;
  LpCache(LpCache&& other) noexcept;
  LpCache& operator=(LpCache&& other) noexcept;

private:
  struct Packed;  ///< packed copy + restore mutex (lp_cache.cpp)

  /// Restore the vectors when parked (no-op otherwise).
  void restore_if_parked() const
  {
    if (parked()) {
      restore();
    }
    assert(!parked());  // never hand out a freed (parked) vector
  }
  void restore() const;
  /// Before a write: restore when parked, then drop the packed copy (it
  /// no longer matches).
  void prepare_write();
  /// Drop the packed copy and the parked state (the vectors are being
  /// cleared anyway).
  void discard_packed() noexcept;
  [[nodiscard]] auto vector_size(std::size_t i) const noexcept -> std::size_t;

  static constexpr unsigned kColSolBit = 1U;
  static constexpr unsigned kColCostBit = 2U;
  static constexpr unsigned kRowDualBit = 4U;
  static constexpr unsigned kColLowBit = 8U;
  static constexpr unsigned kColUppBit = 16U;
  /// On a parked cache: record that the vectors of @p mask are dropped
  /// (applied by the next restore, no restore now).  Returns false when
  /// the cache is not parked (the caller clears the live vectors).
  bool drop_parked(unsigned mask) noexcept;

  SolutionCacheStorage m_storage_ {};
  std::unique_ptr<Packed> m_packed_ {};
  /// True while the vectors are freed and only the packed copy exists.
  mutable std::atomic<bool> m_parked_ {false};
  /// Sizes of the five vectors when parked (col_sol, col_cost, row_dual,
  /// col_low, col_upp).
  std::array<std::size_t, 5> m_parked_sizes_ {};

  double m_obj_value_ {};
  std::optional<double> m_kappa_ {};
  Index m_numrows_ {};
  Index m_numcols_ {};
  bool m_is_optimal_ {false};
  /// True iff the LIVE backend's `col_solution()` /
  /// `is_proven_optimal()` reflect a fresh solve.  See
  /// `mark_solution_fresh(...)` for the lifecycle contract.
  bool m_backend_solution_fresh_ {false};
  mutable std::vector<double> m_col_sol_ {};  ///< restored by const reads
  mutable std::vector<double> m_col_cost_ {};  ///< restored by const reads
  mutable std::vector<double> m_row_dual_ {};  ///< restored by const reads
  /// Cached construction-time column bounds — see `col_low()` /
  /// `col_upp()` getters for the contract.  Populated via
  /// `col_low_buffer` / `col_upp_buffer` from
  /// `LinearInterface::populate_solution_cache_post_solve` under
  /// non-`off` modes.
  mutable std::vector<double> m_col_low_ {};  ///< restored by const reads
  mutable std::vector<double> m_col_upp_ {};  ///< restored by const reads
};

}  // namespace gtopt
