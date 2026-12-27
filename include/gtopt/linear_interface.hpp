/**
 * @file      linear_interface.hpp
 * @brief     Interface to linear programming solvers
 * @date      Mon Mar 24 09:41:39 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module provides a unified interface to various linear programming
 * solvers through a pluggable SolverBackend abstraction.  It enables
 * problem construction, solving, and solution retrieval in a solver-agnostic
 * manner, simplifying the integration of different planning engines.
 *
 * Solver backends (CLP, CBC, CPLEX, HiGHS, …) are loaded as dynamic
 * plugins at runtime via the SolverRegistry.
 */

#pragma once

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtopt/approx_bytes.hpp>
#include <gtopt/cut_coeff_filter.hpp>
#include <gtopt/error.hpp>
#include <gtopt/file_io.hpp>
#include <gtopt/fmap.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/low_memory_snapshot.hpp>
#include <gtopt/lp_cache.hpp>
#include <gtopt/lp_file_format.hpp>
#include <gtopt/lp_label_store.hpp>
#include <gtopt/lp_replay_buffer.hpp>
#include <gtopt/lp_scaling.hpp>
#include <gtopt/lp_snapshot_holder.hpp>
#include <gtopt/lp_validation.hpp>
#include <gtopt/lp_write_capture.hpp>
#include <gtopt/materialized_cell_gauge.hpp>
#include <gtopt/matrix_stats.hpp>
#include <gtopt/memory_compress.hpp>
#include <gtopt/pricing_mode.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/solution_check.hpp>
#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/solver_stats.hpp>
#include <gtopt/strong_index_vector.hpp>

namespace gtopt
{

/// Diagnostics for a single LP row (constraint or cut).
/// Used by kappa_warning=diagnose to identify ill-conditioned rows.
struct RowDiagnostics
{
  RowIndex row {};
  std::string name {};
  double rhs_lb {};
  double rhs_ub {};
  double min_abs_coeff {std::numeric_limits<double>::max()};
  double max_abs_coeff {};
  double coeff_ratio {1.0};
  int num_nonzeros {};
  std::string min_col_name {};
  std::string max_col_name {};
};

class SystemLP;  // owner for the rebuild-mode back-pointer
class LpNameSpillStore;  // async label-metadata spill store (non-owning)

class LinearInterface
{
public:
  /** @brief Copy constructor disabled */
  explicit LinearInterface(const LinearInterface&) = delete;
  /** @brief Copy assignment disabled */
  LinearInterface& operator=(const LinearInterface&) = delete;
  /** @brief Move constructor */
  LinearInterface(LinearInterface&&) = default;
  /** @brief Move assignment */
  LinearInterface& operator=(LinearInterface&&) = default;

  /**
   * @brief Constructs interface with a solver backend by name
   * @param solver_name Solver identifier ("clp", "cbc", "cplex", "highs")
   * @param plog_file Path to log file for solver output
   */
  explicit LinearInterface(std::string_view solver_name = {},
                           const std::string& plog_file = {});

  /**
   * @brief Constructs interface with a pre-created backend
   * @param backend Pre-configured solver backend
   * @param plog_file Path to log file for solver output
   */
  explicit LinearInterface(std::unique_ptr<SolverBackend> backend,
                           std::string plog_file = {});

  /**
   * @brief Constructs interface, loads a problem, with solver by name
   * @param solver_name Solver identifier
   * @param flat_lp Flattened linear problem to load
   * @param plog_file Path to log file for solver output
   */
  LinearInterface(std::string_view solver_name,
                  const FlatLinearProblem& flat_lp,
                  const std::string& plog_file = {});

  ~LinearInterface() = default;

  /// Selects how `clone()` replicates the metadata (label vectors,
  /// dedup maps, scale vectors).  The backend solver handle is always
  /// cloned independently — solver internals (CPLEX env, HiGHS basis
  /// factorisation) are non-reentrant, so each clone needs its own
  /// independent backend regardless.
  enum class CloneKind : std::uint8_t
  {
    /// Each metadata structure is value-copied into the clone — the
    /// resulting clone owns an independent copy of every field.  Use
    /// for bad-LP dumps where the dump must remain stable even if the
    /// source mutates afterward.  Current default.
    deep,

    /// Metadata structures are shared with the source via
    /// `std::shared_ptr`.  Cheap to construct (atomic incref per
    /// field).  Mutating either side detaches its own shared_ptr
    /// before mutating, so the other side stays unaffected — but the
    /// hot paths (aperture solve, elastic filter slack inserts via
    /// `add_*_disposable`) NEVER mutate the shared metadata, so the
    /// detach branch is dormant in practice.
    ///
    /// Precondition: the source must not be concurrently mutated for
    /// the lifetime of the shallow clone.  In gtopt's SDDP this is
    /// enforced by `DecompressionGuard` around the aperture pass —
    /// see `sddp_aperture_pass.cpp:390, 579`.
    shallow,
  };

  /**
   * @brief Creates a copy of this LinearInterface via the backend's
   *        clone() method.
   *
   * The clone preserves the full LP state (variables, constraints, bounds,
   * objective, warm-start basis).  Modifications to the clone's bounds /
   * objective do not affect the original — use this for tentative solves
   * such as the SDDP elastic filter or aperture sub-problems.
   *
   * `kind == CloneKind::deep` (default) replicates the historical
   * behaviour: every metadata vector / map is value-copied.
   * `kind == CloneKind::shallow` shares the metadata via shared_ptr;
   * use for solve-and-discard clones (aperture, elastic) to save
   * memory at peak concurrency.  See `CloneKind` for full contract.
   *
   * Thread safety: every call is serialised process-wide by a mutex
   * inside `clone()`.  Native clone routines (`CPXcloneprob` on CPLEX,
   * the equivalent elsewhere) have process-global side effects (env,
   * licence manager, allocator) that are not reentrant; concurrent
   * SDDP clones crashed and deadlocked without it.  `clone_from_flat()`
   * is the lock-free alternative.
   *
   * @return A new LinearInterface wrapping the cloned solver.
   */
  [[nodiscard]] LinearInterface clone(CloneKind kind = CloneKind::deep) const;

  /**
   * @brief Manual clone — replays this LI's saved `FlatLinearProblem`
   *        through `load_flat()` on a fresh `LinearInterface`, bypassing
   *        the backend's native `clone()` entirely.
   *
   * Why two clone routes coexist:
   *   - `clone(CloneKind)`        → calls `backend().clone()` (e.g.
   *     `CPXcloneprob`), serialised process-wide by a mutex (see the
   *     thread-safety note on `clone()`).
   *   - `clone_from_flat(kind)` → goes through `CPXcreateprob` +
   *     `CPXaddrows` (or the equivalent on each backend).  Those
   *     calls are env-local: every `CplexSolverBackend` ctor runs
   *     them concurrently during plugin load with no mutex, so the
   *     manual route is structurally safe to call without any lock.
   *
   * Pre-condition:
   *   - `has_snapshot_data()` must be true — i.e. the LI has been
   *     frozen with `LowMemoryMode::compress` (or `snapshot`) so
   *     the flat representation is retained.  Throws
   *     `std::runtime_error` otherwise.
   *   - `m_snapshot_` must be decompressed.  In SDDP this is
   *     enforced for the aperture window via the existing
   *     `DecompressionGuard` at `sddp_aperture_pass.cpp:390, 579`.
   *     Throws `std::runtime_error` if compressed.
   *
   * `kind == CloneKind::shallow` re-shares the source's metadata
   * shared_ptrs into the freshly built clone after `load_flat`,
   * matching the memory-saving semantics of the native shallow
   * path.  `kind == CloneKind::deep` keeps the freshly-built
   * metadata that `load_flat` produced.
   *
   * After `load_flat` the source's `m_replay_` state (dynamic_cols,
   * dynamic_rows, active_cuts, pending_col_bounds) is replayed onto
   * the clone, yielding a **current-state** clone equivalent to what
   * `clone()` would produce (α + all installed cuts), but built via
   * the parallel-safe `CPXcreateprob` path.  This is what the SDDP
   * forward-pass elastic filter needs: it clones the full current LP
   * and solves concurrently across many SDDPWorkPool threads, where
   * the native `clone()` mutex would serialise them.
   *
   * @return A new LinearInterface populated from the saved snapshot.
   */
  [[nodiscard]] LinearInterface clone_from_flat(
      CloneKind kind = CloneKind::shallow) const;

  /// Test/diagnostic accessor: `shared_ptr::use_count()` of one of
  /// the wrapped metadata members.  All of them are detached together
  /// in `clone(deep)` and shared together in `clone(shallow)`, so any
  /// one is representative.  Use cases:
  ///
  ///   - Unit tests verifying the sharing contract (after
  ///     `clone(shallow)` it should be 2; after `clone(deep)` 1;
  ///     after a mutation through `detach_for_write` it drops back
  ///     to 1 on whichever member was touched).
  ///   - Diagnostics logging memory-saving hit rate at peak aperture
  ///     concurrency.
  ///
  /// Reads `m_labels_.col_labels_meta` because that's the largest-footprint
  /// member and the most useful to track, but any of the eleven
  /// wrapped members would do.
  [[nodiscard]] auto col_labels_meta_use_count() const noexcept
  {
    return m_labels_.col_labels_meta.use_count();
  }
  [[nodiscard]] auto col_scales_use_count() const noexcept
  {
    return m_scaling_.col_scales.use_count();
  }

  /// Diagnostic: entries currently held in the frozen (flatten-side) label
  /// metadata.  0 when labels were dropped / spilled / cleared on release;
  /// `flatten_col_count()` keeps reporting the structural size regardless.
  [[nodiscard]] auto frozen_col_labels_meta_size() const noexcept
  {
    return m_labels_.col_labels_meta ? m_labels_.col_labels_meta->size()
                                     : std::size_t {0};
  }
  [[nodiscard]] auto frozen_row_labels_meta_size() const noexcept
  {
    return m_labels_.row_labels_meta ? m_labels_.row_labels_meta->size()
                                     : std::size_t {0};
  }

  /// Diagnostic: entries held in the per-instance post-flatten label
  /// metadata (alpha, cut rows, elastic slacks, …).  Must track the
  /// number of post-`load_flat` additions, never the structural size.
  [[nodiscard]] auto post_flatten_col_labels_meta_size() const noexcept
  {
    return m_labels_.post_flatten_col_labels_meta.size();
  }
  [[nodiscard]] auto post_flatten_row_labels_meta_size() const noexcept
  {
    return m_labels_.post_flatten_row_labels_meta.size();
  }

  /// Test-only diagnostic: number of doubles currently held in the
  /// LI-side post-solve solution-vector cache.  Returns 0 when the
  /// cache is empty (off mode never populates, or compress mode after
  /// `invalidate_cached_optimal_on_mutation` has fired).  Useful in
  /// unit tests that need to distinguish "cache dropped" from
  /// "get_col_sol_raw transparently routes to the live backend".
  [[nodiscard]] std::size_t cached_col_sol_size() const noexcept
  {
    return m_cache_.col_sol_size();
  }
  [[nodiscard]] std::size_t cached_col_cost_size() const noexcept
  {
    return m_cache_.col_cost_size();
  }
  [[nodiscard]] std::size_t cached_row_dual_size() const noexcept
  {
    return m_cache_.row_dual_size();
  }
  /// Size of the cached column lower/upper-bound vectors.  Non-zero only
  /// after a compress-mode solve snapshots the live backend bounds;
  /// `reconstruct_backend()` evicts them (see `clear_col_bounds_cache`),
  /// so this is 0 immediately after a reconstruct.  Lets tests observe
  /// the col-bound cache lifecycle without a presolve-dependent value.
  [[nodiscard]] std::size_t cached_col_low_size() const noexcept
  {
    return m_cache_.col_low_size();
  }
  [[nodiscard]] std::size_t cached_col_upp_size() const noexcept
  {
    return m_cache_.col_upp_size();
  }

  /// True when the `get_col_sol()` physical-space clamp against the
  /// cached column bounds is a bitwise no-op for every column, i.e.
  /// the clamped and unclamped views of the cached primal agree bit
  /// for bit.  Vacuously true when the bound cache is empty.
  /// `release_backend()` uses this to drop the `col_low` / `col_upp`
  /// cache (2 x 8 x ncols bytes per cell) whenever keeping it cannot
  /// change any value served while the backend is released.
  [[nodiscard]] bool col_bounds_clamp_is_noop() const noexcept;

  /// True when the compressed snapshot is stored as a delta against a
  /// shared cross-scene base (see `FlatLpDedupRegistry`).
  [[nodiscard]] bool is_snapshot_deduplicated() const noexcept
  {
    return m_snapshot_holder_.snapshot().compressed_lp.xor_base != nullptr;
  }

  /// Header version of the compressed snapshot (`CompressedBuffer::
  /// kFormatPlain` = no checksum, `kFormatChecksum` = XXH3-64), or 0 when
  /// no compressed snapshot is held: `low_memory_mode` off / snapshot, not
  /// compressed yet, or already dropped (`clear_snapshot()`, e.g. by
  /// `PlanningLP::drop_sim_snapshots()` after the SDDP simulation pass or
  /// by `PlanningLP::write_out`).  0 is never a buffer format.
  [[nodiscard]] std::uint8_t snapshot_format_version() const noexcept
  {
    const auto& cbuf = m_snapshot_holder_.snapshot().compressed_lp;
    return cbuf.empty() ? std::uint8_t {0} : cbuf.format_version();
  }

  /// Header version of the shared cross-scene base the snapshot is a
  /// delta against (see `is_snapshot_deduplicated()`), or 0 when the
  /// snapshot is not deduplicated.  The base is written by the first
  /// cell of its (kind, phase) with that cell's checksum setting.
  [[nodiscard]] std::uint8_t snapshot_base_format_version() const noexcept
  {
    const auto& base = m_snapshot_holder_.snapshot().compressed_lp.xor_base;
    return base == nullptr ? std::uint8_t {0} : base->format_version();
  }

  /// Diagnostic resident-byte breakdown for the memory-accounting pass.
  /// Read-only; sums the retainers this interface holds between solves.
  /// Shared payloads (scales, label metadata, dedup bases) count 1/k in
  /// each of their k holders, so per-cell sums are the real footprint.
  struct DiagResidentBytes
  {
    std::size_t cache_bytes {};  ///< col_sol + col_cost + row_dual vectors
    /// Clamp bounds of the solution cache (col_low + col_upp); 0 when
    /// parked (then inside `cache_bytes`, packed).
    std::size_t cache_bounds_bytes {};
    std::size_t compressed_bytes {};  ///< persistent compressed flat-LP buffer
    /// Column / row scale and cost-scale-type vectors (`ScalingState`).
    std::size_t scale_bytes {};
    /// Label store: label metadata (live, post-flatten, compressed), the
    /// string pool and the index-to-name vectors.
    std::size_t label_bytes {};
    /// The flat-LP snapshot outside its compressed buffer: the numeric
    /// arrays while decompressed (`flat_resident`), plus the side arrays
    /// the codec never packs (SOS2 sets, fast-start columns, cost-scale
    /// types, names, row-type statistics).
    std::size_t flat_bytes {};
    /// Cut / dynamic-row replay journal and pending updates
    /// (`LpReplayBuffer::approx_heap_bytes`).
    std::size_t replay_bytes {};
    std::size_t active_cuts {};  ///< accumulated cut rows (count, a proxy)
    bool flat_resident {};  ///< decompressed flat LP currently held (≈0 normal)
    /// A solver backend (its own, unaccounted memory) is loaded.
    bool backend_live {};

    /// Bytes of the byte-valued items (the cut count is not a byte size).
    [[nodiscard]] constexpr std::size_t total_bytes() const noexcept
    {
      return cache_bytes + cache_bounds_bytes + compressed_bytes + scale_bytes
          + label_bytes + flat_bytes + replay_bytes;
    }
  };
  [[nodiscard]] DiagResidentBytes diag_resident_bytes() const noexcept
  {
    constexpr std::size_t kDbl = sizeof(double);
    // A payload shared by k holders counts 1/k here.
    const auto shared_bytes = [](const auto& ptr, std::size_t elem) noexcept
    {
      if (ptr == nullptr) {
        return std::size_t {0};
      }
      return (ptr->capacity() * elem)
          / static_cast<std::size_t>(std::max(ptr.use_count(), 1L));
    };
    DiagResidentBytes r {};
    // Parked (`solution_cache_storage`): the packed copy held in RAM.
    r.cache_bytes = m_cache_.parked()
        ? m_cache_.packed_ram_bytes()
        : (m_cache_.col_sol_size() + m_cache_.col_cost_size()
           + m_cache_.row_dual_size())
            * kDbl;
    r.cache_bounds_bytes = m_cache_.parked()
        ? 0
        : (m_cache_.col_low_size() + m_cache_.col_upp_size()) * kDbl;
    r.scale_bytes = shared_bytes(m_scaling_.col_scales, kDbl)
        + shared_bytes(m_scaling_.row_scales, kDbl)
        + shared_bytes(m_scaling_.col_cost_scale_types,
                       sizeof(ConstraintScaleType))
        + shared_bytes(m_scaling_.row_cost_scale_types,
                       sizeof(ConstraintScaleType));
    r.label_bytes =
        shared_bytes(m_labels_.col_labels_meta, sizeof(SparseColLabel))
        + shared_bytes(m_labels_.row_labels_meta, sizeof(SparseRowLabel))
        + (m_labels_.post_flatten_col_labels_meta.capacity()
           * sizeof(SparseColLabel))
        + (m_labels_.post_flatten_row_labels_meta.capacity()
           * sizeof(SparseRowLabel))
        + m_labels_.col_labels_meta_compressed.data.capacity()
        + m_labels_.row_labels_meta_compressed.data.capacity()
        + shared_bytes(m_labels_.col_index_to_name, sizeof(std::string))
        + shared_bytes(m_labels_.row_index_to_name, sizeof(std::string));
    for (const auto& str : m_labels_.label_string_pool) {
      r.label_bytes += sizeof(std::string) + str.capacity();
    }
    const auto& snap = m_snapshot_holder_.snapshot();
    r.compressed_bytes = snap.compressed_lp.data.size();
    // Amortised share of a cross-scene dedup base (held by every cell of
    // the phase; the registry only holds it weakly).
    if (const auto& base = snap.compressed_lp.xor_base; base != nullptr) {
      r.compressed_bytes += base->data.size()
          / static_cast<std::size_t>(std::max(base.use_count(), 1L));
    }
    const auto& flp = snap.flat_lp;
    r.flat_bytes = gtopt::approx_heap_bytes(flp.matbeg)
        + gtopt::approx_heap_bytes(flp.matind)
        + gtopt::approx_heap_bytes(flp.matval)
        + gtopt::approx_heap_bytes(flp.collb)
        + gtopt::approx_heap_bytes(flp.colub)
        + gtopt::approx_heap_bytes(flp.objval)
        + gtopt::approx_heap_bytes(flp.rowlb)
        + gtopt::approx_heap_bytes(flp.rowub)
        + gtopt::approx_heap_bytes(flp.colint)
        + gtopt::approx_heap_bytes(flp.col_scales)
        + gtopt::approx_heap_bytes(flp.row_scales)
        + gtopt::approx_heap_bytes(flp.sos2_sets)
        + gtopt::approx_heap_bytes(flp.fast_start_cols)
        + gtopt::approx_heap_bytes(flp.col_cost_scale_types)
        + gtopt::approx_heap_bytes(flp.row_cost_scale_types)
        + gtopt::approx_heap_bytes(flp.row_type_stats);
    // Short strings live inline (libstdc++ SSO, 15 chars).
    constexpr std::size_t kInlineChars = 15;
    for (const auto* names : {&flp.colnm, &flp.rownm}) {
      r.flat_bytes += names->capacity() * sizeof(std::string);
      for (const auto& n : *names) {
        r.flat_bytes += n.capacity() > kInlineChars ? n.capacity() + 1 : 0;
      }
    }
    r.flat_bytes += (flp.colmp.size() + flp.rowmp.size())
        * (sizeof(std::string_view) + sizeof(FlatLinearProblem::index_t)
           + sizeof(void*));
    r.replay_bytes = m_replay_.approx_heap_bytes();
    r.active_cuts = m_replay_.active_cuts_size();
    r.flat_resident = !flp.matbeg.empty();
    r.backend_live = m_backend_ != nullptr;
    return r;
  }

  /// Span-out solution-fill wrappers — public API delegating to the
  /// underlying `SolverBackend::fill_col_sol/fill_col_cost/fill_row_dual`.
  /// Used by `populate_solution_cache_post_solve` to write directly
  /// into the LI cache; also exposed here so tests can verify the
  /// span-out contract without reaching for the private `backend()`
  /// accessor.
  void fill_col_sol(std::span<double> out) const
  {
    backend().fill_col_sol(out);
  }
  void fill_col_cost(std::span<double> out) const
  {
    backend().fill_col_cost(out);
  }
  void fill_row_dual(std::span<double> out) const
  {
    backend().fill_row_dual(out);
  }
  [[nodiscard]] auto row_scales_use_count() const noexcept
  {
    return m_scaling_.row_scales.use_count();
  }

  /**
   * @brief Release the solver backend, freeing its memory.
   *
   * All LinearInterface metadata (scales, name maps, variable_scale_map,
   * base_numrows, stats) is preserved.  When low_memory_level >= 2, the
   * saved flat LP numeric vectors are compressed before release.
   * The backend can be recreated by a subsequent call to
   * reconstruct_backend() or load_flat().
   */
  /// Alias (true, default) or deep-copy (false) the label metadata of the
  /// flat LP on every subsequent `load_flat`.
  void set_share_label_meta(bool share) noexcept
  {
    m_share_label_meta_ = share;
  }
  [[nodiscard]] bool share_label_meta() const noexcept
  {
    return m_share_label_meta_;
  }

  /// `sddp_options.share_cell_scales`: let this cell share its scale
  /// metadata (column / row scale vectors, objective scale-type vectors)
  /// with the bit-identical copies of its sibling cells — the other
  /// scenes of its (kind, phase) — through the snapshot dedup registry
  /// (`FlatLpDedupRegistry::intern`).  When on:
  ///  - `intern_cell_scales()` swaps each private vector for the
  ///    canonical copy when the bytes match;
  ///  - `reconstruct_backend()` keeps a vector whose content already
  ///    equals what `load_flat` + the replay would rebuild, instead of
  ///    re-materialising a private copy;
  ///  - `set_col_scale` / `set_row_scale` writing the value already
  ///    stored are no-ops (no copy-on-write detach).
  /// Values are identical either way.  Off (the default of a bare
  /// LinearInterface): every cell owns its vectors, the previous
  /// behaviour.
  void set_share_cell_scales(bool share) noexcept
  {
    m_share_cell_scales_ = share;
  }
  [[nodiscard]] bool share_cell_scales() const noexcept
  {
    return m_share_cell_scales_;
  }

  /// Replace this cell's scale metadata by the canonical copies of its
  /// (kind, phase) when they hold the same bytes (see
  /// `set_share_cell_scales`).  Call only where no other thread reads
  /// this cell: the vectors' storage changes.  No-op (returns false)
  /// unless sharing is on, the mode is `compress` and the snapshot has a
  /// dedup registry.  Returns true when it ran.
  bool intern_cell_scales() noexcept;

  /// `lp_matrix_options.solution_cache_storage`: how this cell's solution
  /// cache (col_sol, col_cost, row_dual, clamp bounds) waits while the
  /// backend is released.  `memory` (default) keeps it as it is.
  void set_solution_cache_storage(SolutionCacheStorage storage)
  {
    m_cache_.set_storage(std::move(storage));
  }
  [[nodiscard]] ResidentStorage solution_cache_storage() const noexcept
  {
    return m_cache_.storage();
  }

  /// Pack the solution cache of a released backend away
  /// (`solution_cache_storage = compressed | disk`; no-op for `memory`,
  /// a live backend or an empty cache).  The next read restores it.
  /// Call only on the thread owning the cell, with no span of the cache
  /// in use: the per-cell release points of the SDDP passes (the same
  /// points as `intern_cell_scales`).  Best effort: on a packing error
  /// the cache stays resident (a warning is logged).
  void park_solution_cache() noexcept;

  /// The per-cell release point of a pass: `intern_cell_scales()` +
  /// `park_solution_cache()`.
  void park_released_cell() noexcept
  {
    std::ignore = intern_cell_scales();
    park_solution_cache();
  }

  /// Diagnostics of the solution cache parking.
  [[nodiscard]] bool solution_cache_parked() const noexcept
  {
    return m_cache_.parked();
  }
  [[nodiscard]] std::size_t solution_cache_packed_ram_bytes() const noexcept
  {
    return m_cache_.packed_ram_bytes();
  }
  [[nodiscard]] std::size_t solution_cache_packed_disk_bytes() const noexcept
  {
    return m_cache_.packed_disk_bytes();
  }
  /// Resident bytes of the solution cache vectors (0 while parked).
  [[nodiscard]] std::size_t solution_cache_resident_bytes() const noexcept
  {
    return m_cache_.size_bytes();
  }

  /// Diagnostic: identity of the column-scale / row-scale / objective
  /// scale-type storage (equal across cells that share it).
  [[nodiscard]] const void* col_scales_identity() const noexcept
  {
    return m_scaling_.col_scales.get();
  }
  [[nodiscard]] const void* row_scales_identity() const noexcept
  {
    return m_scaling_.row_scales.get();
  }
  [[nodiscard]] const void* col_cost_scale_types_identity() const noexcept
  {
    return m_scaling_.col_cost_scale_types.get();
  }
  [[nodiscard]] const void* row_cost_scale_types_identity() const noexcept
  {
    return m_scaling_.row_cost_scale_types.get();
  }

  /// Diagnostic: bytes of scale metadata this cell owns alone (a vector
  /// shared with a sibling, a clone or the interning registry counts 0).
  [[nodiscard]] std::size_t private_scale_bytes() const noexcept;
  /// Diagnostic: the row-scale part of `private_scale_bytes()`.  A cell
  /// with cuts keeps its own row scales, so tests check
  /// the column part (`private_scale_bytes() - private_row_scale_bytes()`)
  /// separately.
  [[nodiscard]] std::size_t private_row_scale_bytes() const noexcept;

  /// True while this cell is materialised from its snapshot (counted in
  /// `MaterializedCellGauge`).
  [[nodiscard]] bool is_materialized() const noexcept
  {
    return m_materialized_.held();
  }

  void release_backend() noexcept;

  /// Free the backend's pointer-getter scratch buffers (see
  /// `SolverBackend::release_scratch`).  Invalidates every span previously
  /// returned by the raw getters (`get_col_sol_raw`, `get_col_low_raw`, …)
  /// when they point into backend scratch.  Safe in every low-memory mode;
  /// no-op when the backend is released or keeps no scratch.
  void release_backend_scratch() const noexcept
  {
    if (m_backend_ != nullptr) {
      m_backend_->release_scratch();
    }
  }

  /// Bytes held by the backend's getter scratch buffers (0 when released).
  [[nodiscard]] std::size_t backend_scratch_bytes() const noexcept
  {
    return m_backend_ != nullptr ? m_backend_->scratch_bytes() : 0;
  }

  /// Drop the cached primal vectors (`col_sol`, `col_cost`) but keep
  /// `row_dual` (and the scalar caches).
  ///
  /// `release_backend()` populates three primal/dual snapshots so that
  /// post-release readers can keep accessing the solution:
  ///   - `col_sol` and `col_cost` are read by `OutputContext` and the
  ///     SDDP state-variable propagation paths during the iteration
  ///     that produced the solve.
  ///   - `row_dual` is read **across iterations** by
  ///     `update_stored_cut_duals` and `prune_inactive_cuts`
  ///     (`sddp_cut_store.cpp:177, 222`).
  ///
  /// On a large hydrothermal case run the col_sol + col_cost vectors carry
  /// 0.7–2.5 GB across all `(scene, phase)` cells between iterations.
  /// Once the iteration's state CSV has been written and the backward
  /// pass has consumed the per-state-variable values via
  /// `capture_state_variable_values`, neither vector is read again
  /// until the next solve overwrites it — making them the largest
  /// "alive but unused" allocation in the SDDP loop.
  ///
  /// Call this after `save_cuts_for_iteration` (state CSV) returns
  /// and before the next iteration's forward pass begins.  Safe under
  /// `low_memory_mode == off` (no-op since the caches stay empty)
  /// and idempotent.  Does NOT touch the cached row dual, obj value,
  /// kappa, numrows, numcols, or optimality flag — those remain
  /// available for inter-iteration consumers.
  void drop_cached_primal_only() noexcept { m_cache_.drop_solution_caches(); }

  /// Drop the formatted-label caches that `write_lp` populated.
  ///
  /// `generate_labels_from_maps` (the one path that turns label
  /// metadata into formatted strings) writes its results into
  /// `m_labels_.col_index_to_name` / `m_labels_.row_index_to_name` (and the
  /// underlying `m_labels_.col_names` / `m_labels_.row_names` dedup maps) as a
  /// memoization layer for repeat `write_lp` calls — but in
  /// production SDDP `write_lp` runs at most once per cell (debug
  /// `--lp-debug`, error-LP capture).  After the dump returns the
  /// caches are dead weight: ~50k strings × ~30 bytes per LP × N
  /// cells is hundreds of MB on large cases, persisting until
  /// process exit unless we drop them.
  ///
  /// Safe to call after every `write_lp` because:
  ///   * The metadata source (compressed `m_*_labels_meta_compressed_`)
  ///     is unchanged — the next `generate_labels_from_maps` /
  ///     `write_lp` rebuilds the formatted cache from scratch.
  ///   * Production SDDP (no `--lp-debug`) never populates these
  ///     caches outside `write_lp`, so the drop is a no-op.
  ///   * Paths that read the cache outside `write_lp`
  ///     (`diagnose_row`, `rebuild_row_name_maps`, `delete_rows`)
  ///     are size-guarded and tolerate an empty cache (un-named
  ///     diagnostics vs. crash).
  ///
  /// Idempotent and `noexcept`.
  void drop_formatted_label_caches() const noexcept
  {
    detach_for_write(m_labels_.col_index_to_name).clear();
    detach_for_write(m_labels_.col_index_to_name).shrink_to_fit();
    detach_for_write(m_labels_.row_index_to_name).clear();
    detach_for_write(m_labels_.row_index_to_name).shrink_to_fit();
    detach_for_write(m_labels_.col_names).clear();
    detach_for_write(m_labels_.row_names).clear();
    m_labels_.label_string_pool.clear();
    m_labels_.label_string_pool.shrink_to_fit();
  }

  /// Drop the legacy label-metadata buffers (compressed col/row label
  /// vectors and the string pool that backed the decompressed
  /// `string_view`s).
  ///
  /// **Historical note**: prior to the `release_backend` cleanup these
  /// buffers held a zstd-compressed copy of the frozen flatten-side
  /// label metadata, populated by `compress_labels_meta_if_needed()`
  /// and decompressed on demand by `ensure_labels_meta_decompressed()`
  /// for `write_lp` / cut JSON save / `OutputContext::write_out`.  The
  /// snapshot's `flat_lp.col_labels_meta` already owns the canonical
  /// copy and `load_flat` repopulates the live vectors before any
  /// consumer reads them, so the secondary compressed buffers are
  /// always empty in current code.  This accessor stays for
  /// idempotent end-of-run cleanup and for callers that may have
  /// stashed compressed buffers via custom paths.  Safe to remove in
  /// a follow-up once all in-tree callers are confirmed redundant.
  void drop_label_meta_buffers() noexcept
  {
    m_labels_.col_labels_meta_compressed = CompressedBuffer {};
    m_labels_.row_labels_meta_compressed = CompressedBuffer {};
    m_labels_.col_labels_meta_count = 0;
    m_labels_.row_labels_meta_count = 0;
    m_labels_.label_string_pool.clear();
    m_labels_.label_string_pool.shrink_to_fit();
  }

  /**
   * @brief Check whether the solver backend is loaded.
   * @return true if load_flat() has been called and release_backend() has not
   */
  [[nodiscard]] bool has_backend() const noexcept
  {
    return m_backend_ != nullptr;
  }

  // ── Low-memory mode API ─────────────────────────────────────────────────

  /// Lifecycle phase of the LinearInterface.  Advance on every
  /// state-changing entry point so observers (debug logging, future
  /// assertion guards in plan step 4) can see what stage the LP is
  /// in.
  ///
  /// State transitions tracked:
  ///   (default)        → Building          ctor
  ///   Building         → Building          load_flat (still pre-freeze)
  ///   Building         → Frozen            freeze_for_cuts
  ///   Frozen           → BackendReleased   release_backend
  ///   Reconstructed    → BackendReleased   release_backend
  ///   BackendReleased  → Reconstructed     reconstruct_backend
  ///
  /// No transition assertions in this step — step 2 of the
  /// `docs/analysis/investigations/linear_interface/linear_interface_lifecycle_plan_2026-04-30.md`
  /// is pure observation; step 4 layers debug-asserted transitions on top once
  /// every call site has migrated to the canonical entry points.
  enum class LiPhase : uint8_t
  {
    Building,
    Frozen,
    BackendReleased,
    Reconstructed,
  };

  /// Current lifecycle phase.  Mutates only through the public
  /// methods listed in the `LiPhase` doc; never set externally.
  [[nodiscard]] LiPhase phase() const noexcept { return m_phase_; }

  /// Configure low-memory mode (off, snapshot, compress, rebuild).
  void set_low_memory(LowMemoryMode mode,
                      CompressionCodec codec = CompressionCodec::zstd) noexcept;

  /// Save a flat LP snapshot for future reconstruction.
  /// Call from create_lp() — the LinearInterface decides whether to keep
  /// based on the configured level.
  void save_snapshot(FlatLinearProblem flat_lp);

  /// Single-call entry point for the structural-build → cut-build
  /// transition under low-memory modes.  Replaces the legacy 3-call
  /// dance:
  ///
  ///   set_low_memory(mode, codec);
  ///   save_snapshot(std::move(flat_lp));
  ///   save_base_numrows();
  ///
  /// Call this once after `load_flat` has populated the backend with
  /// the structural rows and before any Benders cut is added.  See
  /// `docs/analysis/investigations/linear_interface/linear_interface_lifecycle_plan_2026-04-30.md`
  /// step 1 for the rationale: the legacy three-method ordering is implicit and
  /// easy to get wrong (forgetting `save_base_numrows` mis-attributes
  /// structural rows as cuts; forgetting `save_snapshot` makes
  /// `reconstruct_backend()` a silent no-op).  This consolidator
  /// collapses the dance into one verb.
  ///
  /// Pre-conditions (debug-asserted):
  /// - the backend has been loaded (`m_backend_released_ == false` OR
  ///   `defer_initial_load` has populated `m_cached_numrows_`),
  /// - no cut rows have been added yet (`m_active_cuts_.empty()`).
  void freeze_for_cuts(LowMemoryMode mode,
                       FlatLinearProblem flat_lp,
                       CompressionCodec codec = CompressionCodec::zstd);

  /// Drop the compressed/uncompressed flat-LP snapshot held by this
  /// interface.  Used by the SDDP simulation Pass 1 in low-memory mode
  /// to free the per-cell LP matrix right after the solve caches its
  /// primal/dual/cost vectors via `release_backend()` — subsequent
  /// `PlanningLP::write_out` reads solution values straight from the
  /// cached vectors (see Phase 2a getters) and `rebuild_collections_if_
  /// needed` re-flattens from the live `System` element arrays, so the
  /// flat-LP snapshot is no longer needed for any downstream step.
  ///
  /// Calling this after `release_backend()` is safe; the cached scalars
  /// and vectors stay intact.  After this, a subsequent
  /// `reconstruct_backend()` would have nothing to reload from — only
  /// call when the LP is truly done.
  void clear_snapshot() noexcept { m_snapshot_holder_.clear(); }

  /// Drop the cut replay journal in `m_replay_`.
  ///
  /// The replay buffer accumulates every dynamic column, every
  /// dynamic / cut row, and every pending bound / coefficient / RHS
  /// override applied to the LP since the last `load_flat`.  It exists
  /// so that `reconstruct_backend()` can rebuild the in-memory backend
  /// after a `release_backend()` cycle (cuts and overrides are replayed
  /// onto the freshly-loaded flat LP).
  ///
  /// On the end-of-life drop path (post-write_out, no future
  /// reconstruct) the journal is dead weight.  On recovery hot-starts
  /// it can be sizeable — 36 800 loaded boundary cuts × ~45 cuts/cell
  /// over 816 cells = several GiB of SparseRow records that never
  /// replay again.  Calling this after the cell's parquet write
  /// completes recovers that budget.
  ///
  /// Safe to call multiple times (idempotent).  Must NOT be called
  /// while a `ReplayGuard` is active — the caller is responsible for
  /// ensuring the cell is truly done.
  void clear_replay() noexcept
  {
    m_replay_.clear();
    // The dropped coefficient overrides were part of the matrix cache.
    m_matrix_cache_stale_ = true;
  }

  /// Install a flat LP snapshot **without** loading the backend.
  ///
  /// Used by `SystemLP::create_lp` when low-memory mode is enabled at
  /// build time so the initial `load_flat()` call can be skipped: the
  /// snapshot is recorded, optionally compressed (level `compress`), and
  /// `m_backend_released_` is flipped on so the next user-driven
  /// `add_col` / `add_row` / solve goes through `ensure_backend()` →
  /// `reconstruct_backend()` (which performs the single
  /// build-time `load_flat`).
  ///
  /// Pre-condition: `set_low_memory()` must have been called first with a
  /// non-`off` mode — otherwise this would defeat the lazy reconstruction
  /// path because `release_backend()` becomes a no-op.
  void defer_initial_load(FlatLinearProblem flat_lp);

  /// Reconstruct backend from saved flat LP + dynamic cols + active cuts.
  /// Cold-start: the barrier method (default solver algorithm) gains
  /// nothing from a starting solution, so no warm-start vectors are
  /// accepted.  Pre-solve readers of `get_col_sol*()` consume the
  /// cached vectors via the `m_backend_solution_fresh_` gate.
  void reconstruct_backend();

  /// True if the solver backend has been released (low-memory mode).
  [[nodiscard]] bool is_backend_released() const noexcept
  {
    return m_backend_released_;
  }

  /// Current low-memory mode.
  [[nodiscard]] constexpr LowMemoryMode low_memory_mode() const noexcept
  {
    return m_low_memory_mode_;
  }

  /// Number of structural columns / rows captured at `flatten` time
  /// and still pinned in the frozen `m_labels_.col_labels_meta` /
  /// `m_labels_.row_labels_meta` vector.  Indices in `[0, flatten_col_count())`
  /// are flatten-side; higher indices are post-flatten additions
  /// (alpha, cuts, cascade elastic slacks, …).  `m_labels_.col_labels_meta`
  /// may be nullptr only on a default-constructed `LinearInterface`
  /// before `load_flat`; in that case the count is 0.
  [[nodiscard]] auto flatten_col_count() const noexcept
  {
    return m_labels_.frozen_col_count;
  }
  [[nodiscard]] auto flatten_row_count() const noexcept
  {
    return m_labels_.frozen_row_count;
  }

  /// Resolve a column / row index into the appropriate metadata bucket
  /// (frozen flatten or per-instance post-flatten).  Returns `nullptr`
  /// when the index is past both buckets — which is only possible if
  /// the caller is asking about a backend column that was never tracked
  /// (e.g. `add_col(name, lb, ub)` paths that bypass label-meta capture).
  ///
  /// Cheap: a bounds check + a vector index per call, no decompression
  /// on the post-flatten side.  The flatten side may be in compressed
  /// form during training/SDDP; consult `ensure_labels_meta_decompressed`
  /// before calling if formatted strings are needed.
  [[nodiscard]] const SparseColLabel* col_label_at(ColIndex idx) const noexcept;
  [[nodiscard]] const SparseRowLabel* row_label_at(RowIndex idx) const noexcept;

  /// Record a dynamically-added column (e.g. alpha variable).
  void record_dynamic_col(SparseCol col);

  /// Update the `lowb` on the first `m_dynamic_cols_` entry matching
  /// `(class_name, variable_name)` so that a subsequent snapshot reload
  /// (`apply_post_load_replay`) restores the column with the new lower
  /// bound rather than the original one.  Returns `true` iff a matching
  /// entry was found and updated.  No-op under `LowMemoryMode::off`
  /// (where `m_dynamic_cols_` stays empty) — the live backend is the
  /// sole authority and needs no dynamic-col mirror.
  [[nodiscard]] bool update_dynamic_col_lowb(std::string_view class_name,
                                             std::string_view variable_name,
                                             double new_lowb) noexcept;

  /// Two-sided bound update for a dynamic column — used by the SDDP
  /// `bound_alpha` path which relaxes both the pinned `lowb = 0` and
  /// `uppb = 0` bootstrap in a single call.  Semantics mirror
  /// `update_dynamic_col_lowb`: no-op under `LowMemoryMode::off`,
  /// returns `true` iff a matching `(class_name, variable_name)`
  /// entry was found in `m_dynamic_cols_` and both bounds overwritten.
  [[nodiscard]] bool update_dynamic_col_bounds(std::string_view class_name,
                                               std::string_view variable_name,
                                               double new_lowb,
                                               double new_uppb) noexcept;

  /// uid-discriminated two-sided bound update — used by
  /// `CutSharingMode::multicut`, where the N future-cost columns
  /// (`varphi_0..N-1`) share the α class/variable name and differ only
  /// by `variable_uid = sddp_alpha_uid + source_scene`.  The name-only
  /// overload above always matches `varphi_0`; this one matches the
  /// requested `variable_uid`.  Returns `true` iff the entry was found.
  [[nodiscard]] bool update_dynamic_col_bounds(std::string_view class_name,
                                               std::string_view variable_name,
                                               Uid variable_uid,
                                               double new_lowb,
                                               double new_uppb) noexcept;

  /// Record a structural row added (with `add_row`) after the initial
  /// flatten/load_flat, e.g. the AC-check / contingency-check rows.  Call
  /// it right after the `add_row`.  The recorded row is replayed in
  /// `apply_post_load_replay` BEFORE `save_base_numrows()`, so it counts
  /// as structural — this is what distinguishes it from `record_cut_row`,
  /// which records post-baseline rows for the SDDP cut store.
  ///
  /// To keep the live and the reconstructed row layouts identical the
  /// live base row count moves past the new row too.  When cuts are
  /// already in the LP (e.g. monolithic boundary cuts loaded before the
  /// first solve, then the contingency / AC rows of the refinement loop),
  /// the new row -- the LAST live row -- is moved ahead of the cut block:
  /// the cut rows are deleted and re-added from the replay record (raw
  /// bounds and recorded coefficient edits restored), so the live LP
  /// keeps the replay layout `[structural | dynamic rows | cuts]`.  Cut
  /// row indices shift by one; a caller holding cut RowIndex values (the
  /// SDDP cut store) must not record structural rows while cuts exist.
  ///
  /// @return the row's final index (the old first-cut position when cuts
  ///         exist, else the index `add_row` returned).
  RowIndex record_dynamic_row(SparseRow row);

  /// Record a Benders cut row addition.
  void record_cut_row(SparseRow row);

  /// Pre-reserve capacity for active cuts.  Cut loaders that know the
  /// expected row count ahead of time can call this before their
  /// `add_row` + `record_cut_row` loop to avoid log-N reallocations.
  void reserve_active_cuts(std::size_t n) { m_replay_.reserve_active_cuts(n); }

  /// Const-accessible cut count for diagnostic logging.  Read-only;
  /// avoids the `take_active_cuts` round-trip that would mutate.
  [[nodiscard]] std::size_t active_cuts_size() const noexcept
  {
    return m_replay_.active_cuts_size();
  }

  /// Companion to ``active_cuts_size`` — count of post-snapshot raw
  /// LP coefficient overrides recorded via ``set_coeff_raw``.
  /// Surfaced for the ``LI release`` diagnostic trace and unit tests
  /// that assert the replay channel is wired (the large hydrothermal case p51
  /// regression guard).
  [[nodiscard]] std::size_t pending_coeffs_size() const noexcept
  {
    return m_replay_.pending_coeffs_size();
  }

  /// Companion to ``pending_coeffs_size`` for row-RHS overrides
  /// recorded via ``set_rhs_raw``.
  [[nodiscard]] std::size_t pending_rhs_size() const noexcept
  {
    return m_replay_.pending_rhs_size();
  }

  /// One-sided row-bound overrides recorded via ``set_row_low_raw`` /
  /// ``set_row_upp_raw``.
  [[nodiscard]] std::size_t pending_row_bounds_size() const noexcept
  {
    return m_replay_.pending_row_bounds_size();
  }

  /// Const view of the live active-cut rows tracked by the replay
  /// buffer.  Used by post-install passes (e.g. the terminal-α floor
  /// helper in `sddp_method_alpha.cpp`) that need to walk every cut on
  /// this LP without taking it out via `take_active_cuts`.  The
  /// returned span aliases the replay buffer's vector; the caller must
  /// not retain references across mutating operations
  /// (`add_cut_row` / `record_cut_deletion` / `take_active_cuts`).
  [[nodiscard]] std::span<const SparseRow> active_cuts() const noexcept
  {
    return m_replay_.active_cuts();
  }

  /// Record cut row deletions (pruning/forgetting).
  void record_cut_deletion(std::span<const int> deleted_indices);

  /// True when a `FlatLinearProblem` snapshot is currently held.
  [[nodiscard]] bool has_snapshot_data() const noexcept
  {
    return m_snapshot_holder_.has_data();
  }

  /// True iff the snapshot's flat_lp vectors are currently decompressed
  /// (i.e. `matbeg` is populated).  This is a stronger condition than
  /// `has_snapshot_data()` — under `LowMemoryMode::compress` the
  /// snapshot may be present but compressed, in which case
  /// `clone_from_flat` will throw.  Callers that want to dispatch on
  /// the parallel-safe `clone_from_flat` route must check this first
  /// and either fall back to `clone()` (mutex-serialised) or wrap the
  /// call in a `DecompressionGuard` (`linear_interface_decompress_guard.hpp`)
  /// to re-hydrate the flat_lp for the duration of the clone.
  [[nodiscard]] bool has_decompressed_snapshot() const noexcept
  {
    return m_snapshot_holder_.has_data()
        && !m_snapshot_holder_.snapshot().flat_lp.matbeg.empty();
  }

  /// The retained, decompressed flattened LP, or `nullptr` when none is held
  /// (e.g. `low_memory` off, or a compressed snapshot not yet re-hydrated).
  /// Used by the `scip_repair` MIP-start generator, which builds a second
  /// backend from this exact flat problem (column j here == raw LP column j).
  [[nodiscard]] const FlatLinearProblem* flat_lp_snapshot() const noexcept
  {
    return has_decompressed_snapshot() ? &m_snapshot_holder_.snapshot().flat_lp
                                       : nullptr;
  }

  // ── Constraint matrix from gtopt's own model data ──
  //
  // The structural rows `[0, flat.nrows)` of the matrix are what gtopt
  // built (the flat-LP snapshot) plus the raw coefficient overrides it
  // recorded since (`LpReplayBuffer::pending_coeffs`, written by every
  // `set_coeff_raw` of a non-throwaway LP).  Rows added after the
  // snapshot (dynamic rows, cuts) are composed on insertion (column
  // scales, equilibration, tiny-coefficient drops) and are read back
  // from the solver.

  /// True when the snapshot plus the replay record describe the
  /// structural rows exactly, so `get_coeff_raw` / `get_rows_raw` serve
  /// them without asking the solver.  False when:
  ///   - no snapshot is held (native or `clone_from_flat` clones, an LP
  ///     loaded with `load_flat` and never snapshotted, a snapshot
  ///     dropped by `clear_snapshot` / a low-memory mode switch);
  ///   - the matrix was changed in a way the record does not mirror:
  ///     `load_flat` after the snapshot, `clear_replay` (drops the
  ///     coefficient overrides), a deletion of a structural row;
  ///   - this LP is a throwaway clone (its writes are not recorded);
  ///   - a replay is in progress.
  /// Cuts, dynamic rows / columns, cut deletions and bound / RHS / cost
  /// changes keep it true: they touch no structural coefficient.  Under
  /// `low_memory = compress` the snapshot is compressed: still
  /// authoritative, `get_rows_raw` decompresses a private copy and
  /// `get_coeff_raw` (one entry, no decompression) asks the solver.
  [[nodiscard]] bool matrix_cache_authoritative() const noexcept
  {
    return m_snapshot_holder_.has_data() && !m_matrix_cache_stale_
        && !m_is_throwaway_clone_ && !m_replay_.replaying();
  }

  /// Rows `[first, last)` of the constraint matrix, raw LP units, sparse.
  /// Structural rows come from the model data when
  /// `matrix_cache_authoritative()`; every other row is read from the
  /// solver one sparse row at a time (`SolverBackend::get_row_coeffs`),
  /// never entry by entry.
  [[nodiscard]] LpRawRows get_rows_raw(Index first, Index last) const;

  /// True when `model_view` can rebuild the whole LP — bounds, costs,
  /// right-hand sides and matrix — from gtopt's own data:
  /// `matrix_cache_authoritative()` and no write the replay record does
  /// not mirror (a cost change, a one-sided or ranged row-bound change, a
  /// raw coefficient override on a row past the snapshot).
  [[nodiscard]] bool model_view_authoritative() const noexcept
  {
    return matrix_cache_authoritative() && m_model_unmirrored_ == nullptr;
  }

  /// The LP from gtopt's own data only — no solver call, no backend
  /// rebuild under low_memory: the flat-LP snapshot (decompressed into a
  /// private copy when compressed), the dynamic columns / rows, the
  /// active cuts and the recorded column-bound / right-hand-side /
  /// coefficient overrides, in the order `reconstruct_backend` replays
  /// them.  An error when not `model_view_authoritative()`.
  /// The matrix rows are included only when `ncols x nrows` is at most
  /// @p max_matrix_entries (`LpModelView::has_matrix`); 0 skips them.
  /// The error names why the data cannot rebuild the LP.
  [[nodiscard]] std::expected<LpModelView, std::string> model_view(
      std::size_t max_matrix_entries) const;

  /// Entries read from the solver by `get_coeff_raw` / `get_coeff`
  /// (cache misses).  For regression guards.
  [[nodiscard]] std::size_t backend_coeff_reads() const noexcept
  {
    return m_backend_coeff_reads_;
  }

  /// Rows read from the solver by `get_rows_raw` (cache misses).
  [[nodiscard]] std::size_t backend_row_reads() const noexcept
  {
    return m_backend_row_reads_;
  }

  /// While alive, the column / row bound and coefficient setters of @p li
  /// record their raw writes into @p sink instead of applying them: the
  /// solver problem, the replay record and the cached solution stay as
  /// they are.  Readers overlay the capture on the unchanged LP (see
  /// `LpWriteCapture`).  Getters do NOT see captured writes.  Structural
  /// changes (rows, columns, objective) throw while a capture is active.
  /// One capture per LP at a time; not thread-safe on one LP.
  class WriteCaptureScope
  {
  public:
    WriteCaptureScope(LinearInterface& li, LpWriteCapture& sink) noexcept
        : m_li_(&li)
        , m_prev_(std::exchange(li.m_write_capture_, &sink))
    {
    }
    /// Same, and while alive `get_col_low_raw` / `get_col_upp_raw` (and
    /// their physical views) return @p col_low / @p col_upp (raw, e.g.
    /// an `LpModelView`'s) instead of reading the solver: an update that
    /// reads a bound (the AR inflow lag) then runs on gtopt data only.
    WriteCaptureScope(LinearInterface& li,
                      LpWriteCapture& sink,
                      std::span<const double> col_low,
                      std::span<const double> col_upp) noexcept
        : WriteCaptureScope(li, sink)
    {
      m_prev_low_ = std::exchange(li.m_capture_col_low_, col_low);
      m_prev_upp_ = std::exchange(li.m_capture_col_upp_, col_upp);
    }
    ~WriteCaptureScope()
    {
      m_li_->m_write_capture_ = m_prev_;
      m_li_->m_capture_col_low_ = m_prev_low_;
      m_li_->m_capture_col_upp_ = m_prev_upp_;
    }
    WriteCaptureScope(const WriteCaptureScope&) = delete;
    WriteCaptureScope& operator=(const WriteCaptureScope&) = delete;
    WriteCaptureScope(WriteCaptureScope&&) = delete;
    WriteCaptureScope& operator=(WriteCaptureScope&&) = delete;

  private:
    LinearInterface* m_li_;
    LpWriteCapture* m_prev_;
    std::span<const double> m_prev_low_ {m_li_->m_capture_col_low_};
    std::span<const double> m_prev_upp_ {m_li_->m_capture_col_upp_};
  };

  /// True while a `WriteCaptureScope` is active on this LP.
  [[nodiscard]] bool capturing_writes() const noexcept
  {
    return m_write_capture_ != nullptr;
  }

  /// Move out the recorded dynamic columns (alpha) so the caller can
  /// preserve them across a destructive rebuild.
  [[nodiscard]] std::vector<SparseCol> take_dynamic_cols() noexcept
  {
    return m_replay_.take_dynamic_cols();
  }

  /// Move out the active Benders cuts so the caller can preserve them
  /// across a destructive rebuild.
  [[nodiscard]] std::vector<SparseRow> take_active_cuts() noexcept
  {
    return m_replay_.take_active_cuts();
  }

  /// Restore previously-taken dynamic columns (rollback path on rebuild
  /// failure).  Replaces any current dynamic-cols buffer.
  void restore_dynamic_cols(std::vector<SparseCol> cols) noexcept
  {
    m_replay_.restore_dynamic_cols(std::move(cols));
  }

  /// Restore previously-taken active cuts (rollback path on rebuild
  /// failure).  Replaces any current active-cuts buffer.
  void restore_active_cuts(std::vector<SparseRow> cuts) noexcept
  {
    m_replay_.restore_active_cuts(std::move(cuts));
  }

  /// Set the base row count explicitly (used after a rebuild restores
  /// state without re-querying the live backend).
  void set_base_numrows(Index n) noexcept
  {
    m_base_numrows_ = n;
    m_base_numrows_set_ = true;
  }

  /// Replay the persistent SDDP state (dynamic cols + active cuts +
  /// warm-start) onto the live backend after a fresh `load_flat()`.
  /// Used by the compress/snapshot reconstruction path: structural rows
  /// are in the backend, and the caller-tracked state must be replayed on
  /// top so subsequent add_col/add_row calls append cleanly.
  ///
  /// Pre-condition: the backend is live (post `load_flat`) and
  /// `m_backend_released_` has been cleared.
  ///
  /// The @p source replay buffer is the data source — callers pass
  /// either their own ``m_replay_`` (the
  /// ``reconstruct_backend()`` path) or the SOURCE LP's
  /// ``m_replay_`` (the ``clone_from_flat(with_replay=true)`` path,
  /// which avoids value-copying the source's entire replay buffer
  /// onto a throwaway clone).  The ReplayGuard inside flips the OWN
  /// buffer's flag so nested add_cols/add_rows skip auto-recording.
  void apply_post_load_replay(const LpReplayBuffer& source);

  /// Ensure the backend is live.  For `LowMemoryMode::off` this is a
  /// no-op (backend is always live).  For `compress` (and the legacy
  /// `snapshot` alias) it reconstructs from the saved snapshot.
  ///
  /// Any mutation method (add_col, add_row, set_*, solve) calls this
  /// internally, so most callers don't need to invoke it directly.
  /// Useful as an explicit trigger for pure-read code paths that would
  /// otherwise read stale cached row/col counts from a released cell.
  void ensure_backend();

  /// Decompress the saved flat LP (level 2) and keep it uncompressed
  /// until enable_compression() is called.  No-op if level < 2 or
  /// already decompressed.
  void disable_compression();

  /// Re-compress the saved flat LP (level 2).  Reverses a prior
  /// disable_compression().  No-op if level < 2 or already compressed.
  void enable_compression();

  /**
   * @brief Loads a flattened linear problem into the solver
   *
   * If the backend was previously released, it is automatically recreated
   * from the saved solver name before loading.
   *
   * @param flat_lp The flattened problem representation
   * @throws std::runtime_error if the problem cannot be loaded
   */
  void load_flat(const FlatLinearProblem& flat_lp);

  /**
   * @brief Adds a new column from a SparseCol with metadata-based naming.
   *
   * Generates the column name lazily from structured metadata when
   * class_name and context are present; returns empty otherwise.
   * Applies bounds, objective coefficient, scale and integrality
   * (`col.is_integer` → `set_integer`; an LP-only backend relaxes it
   * with a one-time warning).  `add_col_raw`, `add_cols` and
   * `add_cols_raw` honour `is_integer` the same way.
   *
   * @param col The sparse column specification
   * @return The index of the newly added column
   */
  [[nodiscard]] ColIndex add_col(const SparseCol& col);

  /**
   * @brief Adds a new column WITHOUT extending `m_scaling_.col_scales`.
   *
   * Same as `add_col(SparseCol)` but **never** calls `set_col_scale`.
   * Asserts `col.scale == 1.0` so the caller can't accidentally lose
   * a non-unit scale.  Use this for post-flatten col adds that don't
   * need per-col scale tracking — chiefly the α-column registration
   * in `apply_post_load_replay`.
   *
   * Mirrors `add_row_raw`'s contract: emit + label-meta tracking +
   * dedup, but no per-column / per-row scale-vector mutation.  This
   * is the precondition for sharing `m_scaling_.col_scales` across aperture
   * clones via `std::shared_ptr` — the scale vector is frozen once
   * `load_flat` has populated it.
   *
   * @param col Sparse column with `scale == 1.0`.
   * @return The index of the newly added column.
   */
  [[nodiscard]] ColIndex add_col_raw(const SparseCol& col);

  /**
   * @brief Bulk-add columns (much faster than repeated add_col calls).
   *
   * Builds a CSC (Compressed Sparse Column) buffer from the provided
   * `SparseCol` objects, applies bound normalisation and the
   * `scale_objective` divisor on each objective coefficient, dispatches
   * a single `SolverBackend::add_cols(...)` call, and then performs the
   * per-column post-bookkeeping (column-scale registration, label-meta
   * tracking with dedup, and optional name generation) — mirroring how
   * `add_rows(span<SparseRow>)` shapes the row-bulk path.
   *
   * `SparseCol` carries no coefficient map, so each column's CSC slice
   * is empty (`colbeg[c+1] == colbeg[c]`).  The bulk path's value is
   * the single backend dispatch: each per-column call typically
   * reallocates the backend's internal column metadata array.
   *
   * Mirrors `add_col(SparseCol)`'s contract: every column in the batch
   * routes through the same `cost / scale_objective` composition, and
   * any non-unit `col.scale` extends `m_scaling_.col_scales` via
   * `set_col_scale` (just like the singular path).  Use this for
   * batches of physical-space columns (the typical case).  For LP-raw
   * batches that must skip `m_scaling_.col_scales` extension, use
   * `add_cols_raw` instead.
   *
   * @param cols Sparse columns with physical-space cost / bounds.
   * @return Index of the first column added.
   */
  [[nodiscard]] ColIndex add_cols(std::span<const SparseCol> cols);

  /**
   * @brief Bulk-add columns WITHOUT extending `m_scaling_.col_scales`.
   *
   * Companion to `add_col_raw` for batches.  Same `cost /
   * scale_objective` composition as `add_cols` (i.e. `col.cost` is
   * still treated as physical and divided by `m_scale_objective_`),
   * but `m_scaling_.col_scales` is never grown — so every entry must satisfy
   * `col.scale == 1.0`.  Used by post-flatten cut paths that need the
   * column scale vector to stay frozen so it can be shared across
   * aperture clones via `std::shared_ptr`.
   *
   * @param cols Sparse column specifications with `scale == 1.0`.
   * @return Index of the first column added.
   */
  [[nodiscard]] ColIndex add_cols_raw(std::span<const SparseCol> cols);

  /**
   * @brief Adds a new constraint row to the problem
   * @param row The sparse row representation of the constraint
   * @param eps Epsilon value for coefficient filtering (values below this are
   * ignored)
   * @return The index of the newly added row
   */
  /**
   * @brief Adds a new constraint row to the problem.
   *
   * Coefficients are interpreted as **physical-space** by default.
   * When the LP was built with equilibration (row_max or ruiz) and
   * `save_base_numrows()` has fired (i.e. this row is a post-build
   * cut), `add_row` applies, in order:
   *
   *  1. Physical → LP column scaling: `coeff_j ← coeff_j ×
   *     col_scales[j]`.  Bounds are not touched here.
   *  2. Per-row row-max normalisation: divide coefficients and bounds
   *     by `max|coeff_j|`, so the new row lands at `max|coeff| = 1`,
   *     matching the structural rows processed by
   *     `apply_row_max_equilibration` / `apply_ruiz_scaling` at build
   *     time.
   *  3. Composite row scale storage: `row_scale = row.scale ×
   *     max|coeff|`, preserving `dual_phys = dual_LP × row_scale`.
   *
   * Otherwise (no equilibration on the LP, or this row still belongs
   * to the structural-build phase), `add_row` is a pass-through — the
   * physical space and LP space coincide, so no conversion happens.
   *
   * @param row The constraint with physical-space coefficients.
   * @param eps Epsilon value for coefficient filtering (values below
   *            are ignored).
   * @return The index of the newly added row.
   */
  [[nodiscard]] RowIndex add_row(const SparseRow& row, double eps = 0.0);

  /**
   * @brief Add a row in LP-raw space (skip col_scale / row-max
   *        equilibration / scale_objective composition).
   *
   * Companion to ``get_col_low_raw`` / ``get_col_sol_raw`` /
   * ``get_row_dual_raw``: callers that have already computed
   * coefficients and bounds in the LP solver's own space (after
   * ``flatten()`` has run) and want them inserted verbatim should
   * use this instead of ``add_row``.  Only ``SparseRow::scale`` is
   * composed (mirroring ``flatten()``'s treatment of static rows);
   * no per-column ``col_scale`` multiplication, no per-row
   * equilibration, no ``scale_objective`` divisor.
   *
   * Use case: SDDP elastic-filter fixing rows.  ``add_row`` in the
   * post-flatten ("cut phase") path applies all three transforms,
   * which silently breaks the fixing-row semantics ``dep + sup −
   * sdn = trial`` whenever ``col_scale(dep) != 1`` — the slacks end
   * up scaled out of step with the dependent column.  ``add_row_raw``
   * preserves the unit coefficients and the LP-raw RHS.
   *
   * @param row Constraint with LP-raw coefficients and LP-raw bounds.
   * @param eps Epsilon for coefficient filtering.
   */
  RowIndex add_row_raw(const SparseRow& row, double eps = 0.0);

  /**
   * @brief Add a disposable column on a shallow clone.
   *
   * Goes DIRECTLY to the solver backend (`m_backend_->add_col`) —
   * does not transit through `add_col`, `add_col_raw`, or
   * `emit_col_to_backend`.  Captures only the label-meta fields of
   * `col` (class_name, variable_name, variable_uid, context) into a
   * per-clone-local extras vector + dedup map.  Never touches the
   * shared `m_labels_.col_labels_meta` or
   * `m_scaling_.col_scales` — designed for use on a `clone(CloneKind::shallow)`
   * where those structures are shared read-only with the source.
   *
   * Asserts `col.scale == 1.0` (the elastic-filter slack convention)
   * — non-unit scales would require extending `m_scaling_.col_scales`, which
   * the disposable contract forbids.
   *
   * `generate_labels_from_maps` consults the per-clone extras when
   * the col index is past the end of the shared metadata, so
   * `write_lp` produces gtopt-formatted labels for disposable cols
   * identical to what the production path would emit.
   *
   * Use case: SDDP elastic-filter slack cols on the cloned LP.
   * Solve-and-discard pattern, ≤ 20 cols per call.
   *
   * @param col SparseCol with `scale == 1.0`.
   * @return Index of the newly added column.
   */
  [[nodiscard]] ColIndex add_col_disposable(const SparseCol& col);

  /**
   * @brief Bulk-add disposable columns on a shallow clone.
   *
   * Mirrors `add_col_disposable` for batches: each column goes
   * directly to the solver backend with `cost / scale_objective`
   * composition; label-meta is captured into the per-clone-local
   * extras (`m_post_clone_col_metas_*`).  Asserts every entry has
   * `scale == 1.0`.  Returns the freshly assigned indices in the
   * same order as `cols`.
   *
   * @param cols SparseCols with `scale == 1.0`.
   * @return Vector of newly assigned column indices.
   */
  std::vector<ColIndex> add_cols_disposable(std::span<const SparseCol> cols);

  /**
   * @brief Add a disposable row on a shallow clone.
   *
   * Companion to `add_col_disposable`.  Goes DIRECTLY to
   * `m_backend_->add_row`; captures only the label-meta fields of
   * `row` into a per-clone-local extras vector + dedup map.  Never
   * touches the shared `m_labels_.row_labels_meta`
   * or `m_scaling_.row_scales`.
   *
   * Asserts `row.scale == 1.0` (the elastic-filter fixing-row
   * convention).
   *
   * Use case: SDDP elastic-filter fixing rows on the cloned LP.
   *
   * @param row SparseRow with `scale == 1.0`.
   * @param eps Epsilon for coefficient filtering.
   * @return Index of the newly added row.
   */
  RowIndex add_row_disposable(const SparseRow& row, double eps = 0.0);

  /**
   * @brief Bulk-add disposable rows on a shallow clone.
   *
   * Mirrors `add_row_disposable` for batches: every row goes
   * directly to the solver backend (LP-raw insertion, only
   * `SparseRow::scale` composed); label-meta is captured into the
   * per-clone-local extras (`m_post_clone_row_metas_*`).  Asserts
   * every entry has `scale == 1.0`.  Returns the freshly assigned
   * indices in the same order as `rows`.
   *
   * @param rows SparseRows with `scale == 1.0` (LP-raw coefficients).
   * @param eps  Epsilon for coefficient filtering.
   * @return Vector of newly assigned row indices.
   */
  std::vector<RowIndex> add_rows_disposable(std::span<const SparseRow> rows,
                                            double eps = 0.0);

  /**
   * @brief Add a cut row AND record it for low-memory replay.
   *
   * Equivalent to `add_row(row, eps)` followed by `record_cut_row(row)`
   * — every cut install site needs both so the row survives a
   * `release_backend` / `ensure_backend` cycle by being replayed
   * through `apply_post_load_replay`.  Prefer this over the bare
   * `add_row` + `record_cut_row` pair for new code.  Generated-cut
   * paths that also push into `SDDPMethod::m_cut_store_` continue to
   * use `add_row` + `store_cut` (which wraps `record_cut_row`
   * internally) to avoid double-recording.
   *
   * @param row Cut row, physical-space coefficients.
   * @param eps Coefficient filtering threshold.  Callers should pass
   *            the active `SDDPOptions::cut_coeff_eps` so loaded and
   *            generated cuts see the same filtering.  Defaults to 0
   *            (no filtering) for compatibility with existing
   *            loaders whose signatures don't plumb `cut_coeff_eps`
   *            yet — follow-up refactor should thread that option
   *            through each loader's parameter list.
   * @return Row index assigned by the solver backend.
   */
  RowIndex add_cut_row(const SparseRow& row, double eps = 0.0)
  {
    // Cut coefficient filter (`cut_coeff_filter.hpp`): drop tiny terms
    // validity-preservingly before the row reaches the backend, so the
    // installed row and the replay record agree.
    const auto settings = cut_coeff_filter_settings();
    if (eps > 0.0 || settings.rel_eps > 0.0
        || m_scaling_.cut_coeff_raw_rel_eps > 0.0)
    {
      SparseRow filtered = row;
      std::ignore = filter_cut_row(filtered, eps);
      const auto idx = add_row(filtered, eps);
      record_cut_row(filtered);
      return idx;
    }
    const auto idx = add_row(row, eps);
    // `record_cut_row` always tracks under every `LowMemoryMode`
    // (the `mode != off` gate was dropped in commit `6cf57176` so
    // that aperture clones under `off` see post-snapshot cuts).
    record_cut_row(row);
    return idx;
  }

  /**
   * @brief Drop the negligible terms of a cut row in place, against this
   *        LP's physical column bounds (`filter_cut_coefficients`, the
   *        process-wide `cut_coeff_filter_settings()` and @p eps as the
   *        absolute threshold) and, after scaling, against this LP's
   *        column scales (`cut_coeff_raw_rel_eps`, the LP-raw rule).
   *
   * The LP-raw rule is decided here, on the physical row, so the row the
   * caller installs and records for replay (`record_cut_row`) is the
   * filtered one: a replay never re-decides.  It is exact: the installed
   * row is (a_j s_j) / c with one row factor c, so the ratio of two
   * installed coefficients is the ratio of their a_j s_j.
   */
  CutCoeffFilterStats filter_cut_row(SparseRow& row, double eps)
  {
    const auto settings = cut_coeff_filter_settings();
    const auto low = get_col_low();
    const auto upp = get_col_upp();
    const auto low_raw = get_col_low_raw();
    const auto upp_raw = get_col_upp_raw();
    // The bound views may be shorter than the column count (a cache
    // filled before columns were added): an unknown box is infinite.
    const auto ncols = static_cast<Index>(std::min({
        static_cast<size_t>(get_numcols()),
        low.size(),
        upp.size(),
        low_raw.size(),
        upp_raw.size(),
    }));
    std::vector<ColIndex> nonzero_cols;
    if (settings.safe_drop) {
      nonzero_cols.reserve(row.cmap.size());
      for (const auto& [col, a] : row.cmap) {
        if (a != 0.0) {
          nonzero_cols.push_back(col);
        }
      }
    }
    const auto stats = filter_cut_coefficients(
        row,
        [&](ColIndex col) -> std::pair<double, double>
        {
          const auto c = static_cast<Index>(col);
          if (c < 0 || c >= ncols) {
            return {-LinearProblem::DblMax, LinearProblem::DblMax};
          }
          // The solver's infinity (CPLEX 1e20, ...) is a finite double:
          // map it to ±DblMax so an unbounded column (alpha's +inf upper
          // bound) is never taken for a huge box.  A huge box would make
          // every other term "relatively tiny" and empty the cut.
          const auto cu = static_cast<std::size_t>(c);
          return {
              is_neg_inf(low_raw[cu]) ? -LinearProblem::DblMax : low[col],
              is_pos_inf(upp_raw[cu]) ? LinearProblem::DblMax : upp[col],
          };
        },
        eps,
        settings.rel_eps,
        settings.safe_drop,
        [this](ColIndex col) noexcept { return get_col_scale(col); },
        m_scaling_.cut_coeff_raw_rel_eps);
    m_cut_filter_totals_.note(stats);
    // Remember the box each relaxation was computed over (invariant in
    // `cut_coeff_filter.hpp`): a later bound that widens past it is
    // logged by `set_col_bounds_raw`.
    if (stats.dropped_abs + stats.dropped_rel + stats.dropped_raw > 0) {
      for (const auto col : nonzero_cols) {
        const auto c = static_cast<std::size_t>(col);
        if (!row.cmap.contains(col) && c < low_raw.size() && c < upp_raw.size())
        {
          note_cut_drop_box(col, low_raw[c], upp_raw[c]);
        }
      }
    }
    return stats;
  }

  /// Record that a cut term on @p col was dropped with a relaxation
  /// computed over the LP-raw box [@p lo, @p hi].  The narrowest box
  /// seen is kept: widening past it may invalidate that cut.
  void note_cut_drop_box(ColIndex col, double lo, double hi)
  {
    const auto [it, inserted] = m_cut_drop_boxes_.try_emplace(
        static_cast<int>(col), std::pair {lo, hi});
    if (!inserted) {
      it->second.first = std::max(it->second.first, lo);
      it->second.second = std::min(it->second.second, hi);
    }
  }

  /// Totals of `filter_cut_row` over this LP's lifetime (every cut
  /// install that went through it).
  [[nodiscard]] const CutCoeffFilterTotals& cut_filter_totals() const noexcept
  {
    return m_cut_filter_totals_;
  }

  /// LP-raw coefficient range of the active cut rows
  /// (`active_cuts()`), composed exactly as `add_row` installs them
  /// (column scales, `scale_objective`, row equilibration).  Not part of
  /// the flatten-time `lp_stats_*`, which never see cut rows.
  [[nodiscard]] CutRawCoeffStats cut_rows_raw_stats() const;

  /// Number of columns whose box is watched because a cut term on them
  /// was dropped (`note_cut_drop_box`).
  [[nodiscard]] std::size_t cut_drop_watch_count() const noexcept
  {
    return m_cut_drop_boxes_.size();
  }

  /// Number of watched columns whose bound later widened past the box of
  /// a dropped cut term (each logged once with `spdlog::warn`).
  [[nodiscard]] int cut_drop_widen_count() const noexcept
  {
    return m_cut_drop_widen_count_;
  }

  /**
   * @brief Bulk-add constraint rows (much faster than repeated add_row calls).
   *
   * Mirrors `add_row`'s contract for batches: when the LP is in the
   * post-flatten cut phase (`save_base_numrows()` has fired) AND
   * `m_scaling_.col_scales` / equilibration are active, every row in the batch
   * is treated as **physical-space** and routed through the per-row
   * compose_physical transform (col_scale × elem / scale_objective /
   * row-max).  Otherwise the bulk CSR fast path runs unchanged.
   *
   * Use this for batches of physical-space rows (cuts, post-flatten
   * user-built rows).  For LP-raw batches that should bypass
   * compose_physical, use `add_rows_raw` instead.
   *
   * @param rows The sparse row representations of the constraints
   * @param eps  Epsilon value for coefficient filtering
   */
  void add_rows(std::span<const SparseRow> rows, double eps = 0.0);

  /**
   * @brief Bulk-add constraint rows in LP-raw space (skip col_scale +
   *        per-row row-max + scale_objective composition).
   *
   * Companion to `add_row_raw` but for batches.  Use when the caller
   * already has LP-raw coefficients/bounds and wants the bulk speedup
   * without compose_physical.  Typical use: snapshot replay paths that
   * carry LP-raw rows.
   *
   * Only `SparseRow::scale` is composed (mirroring `flatten()`'s
   * treatment of static rows).  No per-column col_scale, no per-row
   * equilibration, no scale_objective divisor.
   *
   * @param rows The sparse row representations of the constraints
   *             (LP-raw coefficients and LP-raw bounds).
   * @param eps  Epsilon value for coefficient filtering.
   */
  void add_rows_raw(std::span<const SparseRow> rows, double eps = 0.0);

  /**
   * @brief Deletes rows by index from the constraint matrix.
   *
   * @param indices  Row indices to delete (must be sorted ascending)
   */
  void delete_rows(std::span<const int> indices);

  /**
   * @brief Save the current row count as the "base" model size.
   *
   * All rows added after this point are considered cuts and are eligible
   * for pruning.  Must be called once after the structural LP is built,
   * before any Benders cuts are added.
   *
   * `compress` (and the legacy `snapshot` alias) pre-seed
   * `m_cached_numrows_` via `defer_initial_load`, so `get_numrows()`
   * returns the correct value without a reconstruct — preserving the
   * invariant that `save_base_numrows` does not flip the released flag.
   */
  void save_base_numrows()
  {
    m_base_numrows_ = get_numrows();
    m_base_numrows_set_ = true;
    // Legacy callers reach the cut-build phase boundary here too.
    // Advance the lifecycle observer (step 2 of the lifecycle plan)
    // so the legacy three-call sequence and the new
    // `freeze_for_cuts` consolidator both leave the LP in `Frozen`.
    if (m_phase_ == LiPhase::Building) {
      m_phase_ = LiPhase::Frozen;
    }
  }

  /**
   * @brief Get the saved base row count.
   * @return Base row count (0 if save_base_numrows was never called)
   */
  [[nodiscard]] constexpr auto base_numrows() const noexcept
  {
    return m_base_numrows_;
  }

  /**
   * @brief Reset this LP to a base state by copying column bounds from
   *        @p source and deleting any rows beyond @p base_rows.
   *
   * Used by the clone pool to reuse a cached LP clone across aperture
   * solves without re-allocating the underlying solver.
   *
   * @param source    The original (unmodified) LP to copy bounds from
   * @param base_rows Number of structural rows to keep (delete beyond)
   */
  void reset_from(const LinearInterface& source, size_t base_rows);

  /**
   * @brief Gets the number of constraint rows in the problem
   * @return Number of rows (signed `Index` to match `LinearProblem`'s
   *         API and the solver backends — every solver C API uses `int`,
   *         and the strong-index `RowIndex` constructor takes `Index`).
   */
  [[nodiscard]] Index get_numrows() const;

  /**
   * @brief Gets the number of variable columns in the problem
   * @return Number of columns (see `get_numrows` rationale).
   */
  [[nodiscard]] Index get_numcols() const;

  /**
   * @brief Typed row count — use instead of `RowIndex{li.get_numrows()}`
   *        at every call site.
   *
   * `get_numrows()` already returns `Index`, so this just wraps the
   * strong-type ctor.  Matches the typed API used across the rest of
   * the LP layer (`add_row` → `RowIndex`, `delete_row` → `RowIndex`, …)
   * so idiomatic call sites stay inside strong-index space.
   */
  [[nodiscard]] RowIndex numrows_as_index() const
  {
    return RowIndex {get_numrows()};
  }

  /// See `numrows_as_index`.
  [[nodiscard]] ColIndex numcols_as_index() const
  {
    return ColIndex {get_numcols()};
  }

  /// Solver backend name (e.g. "clp", "cplex", "highs").
  [[nodiscard]] std::string_view solver_name() const noexcept
  {
    return m_solver_name_;
  }

  /// Dominant resource class of the backend (cpu for every solver that
  /// doesn't declare otherwise; gpu for cuOpt).  Cached once at
  /// construction from the plugin's `SolverResourceDescriptor` so the
  /// per-solve read is lock-free.  `SolverTier` stamps this onto the work
  /// pool's task requirements to gate GPU solves on the process-global
  /// GPU token bucket.
  [[nodiscard]] ResourceClass resource_class() const noexcept
  {
    return m_resource_class_;
  }

  /// Const accessor for the embedded LP replay buffer.
  ///
  /// Used by regression tests to assert on replay-buffer state
  /// (dynamic cols/rows, active cuts, pending col bounds) without
  /// granting mutable access to the buffer.
  [[nodiscard]] const LpReplayBuffer& replay_buf() const noexcept
  {
    return m_replay_;
  }

  /// Solver library version string (e.g. "1.17.3").
  /// Safe to call even when the backend has been released.
  [[nodiscard]] std::string solver_version() const
  {
    if (m_backend_) {
      return m_backend_->solver_version();
    }
    return m_solver_version_;
  }

  /// Solver identifier: "name/version" (e.g. "highs/1.13.1").
  /// Safe to call even when the backend has been released.
  [[nodiscard]] std::string solver_id() const
  {
    return std::format("{}/{}", solver_name(), solver_version());
  }

  /// Currently configured LP algorithm.
  [[nodiscard]] auto get_algorithm() const { return backend().get_algorithm(); }

  /// Currently configured thread count (0 = solver default).
  [[nodiscard]] auto get_threads() const { return backend().get_threads(); }

  /// Whether presolve is currently enabled.
  [[nodiscard]] auto get_presolve() const { return backend().get_presolve(); }

  /// Current solver log verbosity level (0 = off).
  [[nodiscard]] auto get_log_level() const { return backend().get_log_level(); }

  /// Absolute MIP gap the native solver holds, in RAW (scaled) objective
  /// units (`SolverBackend::get_mip_gap_abs`; nullopt = no MIP gap).
  [[nodiscard]] auto get_mip_gap_abs() const
  {
    return backend().get_mip_gap_abs();
  }

  /// Solver's representation of +infinity for variable bounds.
  ///
  /// Safe to call even when the backend has been released (low-memory
  /// modes): the value is cached at ctor time and on every successful
  /// `load_flat`.  Used by the rebuild callback's `flatten_from_collections`
  /// pass, which needs infinity before the backend is repopulated.
  [[nodiscard]] double infinity() const noexcept
  {
    return m_backend_ ? m_backend_->infinity() : m_cached_infinity_;
  }

  /// Normalize a bound value: map gtopt::DblMax to the solver's infinity.
  ///
  /// SparseCol/SparseRow use `std::numeric_limits<double>::max()` as default
  /// unbounded markers, but solver backends (e.g. HiGHS) may use a smaller
  /// infinity threshold (e.g. 1e30).  This method translates at the
  /// LinearInterface boundary so that formulation code and solver agree.
  [[nodiscard]] double normalize_bound(double value) const noexcept
  {
    const auto inf = infinity();
    if (value >= DblMax) {
      return inf;
    }
    if (value <= -DblMax) {
      return -inf;
    }
    return value;
  }

  /// Normalize a (lower, upper) bound pair in one call.
  [[nodiscard]] std::pair<double, double> normalize_bounds(
      double lowb, double uppb) const noexcept
  {
    return {normalize_bound(lowb), normalize_bound(uppb)};
  }

  /// True if @p value represents positive infinity for the active solver.
  [[nodiscard]] bool is_pos_inf(double value) const noexcept
  {
    return value >= infinity();
  }

  /// True if @p value represents negative infinity for the active solver.
  [[nodiscard]] bool is_neg_inf(double value) const noexcept
  {
    return value <= -infinity();
  }

  // ── Row bound setters (raw: LP/solver units) ──
  //
  // Naming parallels ``set_col_*``:
  //   * ``set_row_low``     — update lower bound only (preserve upper)
  //   * ``set_row_upp``     — update upper bound only (preserve lower)
  //   * ``set_row_bounds``  — set both bounds (matches ``set_col_bounds``)
  //   * ``set_row_equal_to``— force the row to ``lowb = uppb = value``
  //                           (explicit name for the equality case)
  //
  // The legacy ``set_rhs`` name was removed (commit fa…) because it
  // didn't actually update "the RHS" — it overwrote BOTH bounds to
  // the given value and silently flipped ``<=`` / ``>=`` rows into
  // equalities (the RALCO discharge-limit regression in commit
  // 488555548).  Pick the one-sided setter for ``<=`` / ``>=`` rows
  // and the explicit ``set_row_equal_to`` for equality rows.

  void set_row_low_raw(RowIndex index, double value);
  void set_row_upp_raw(RowIndex index, double value);
  void set_row_bounds_raw(RowIndex row, double lowb, double uppb);
  void set_row_equal_to_raw(RowIndex row, double value);

  // ── Row bound setters (physical: descaled) ──

  void set_row_low(RowIndex index, double physical_value);
  void set_row_upp(RowIndex index, double physical_value);
  void set_row_bounds(RowIndex row, double physical_lowb, double physical_uppb);
  void set_row_equal_to(RowIndex row, double physical_value);

  // ── Coefficient accessors (raw: LP/solver units) ──

  /**
   * @brief Gets a raw coefficient from the constraint matrix (LP units).
   * @param row Row index of the coefficient
   * @param column Column index of the coefficient
   *
   * Released cell (`low_memory = compress`): legitimate — e.g. a
   * diagnostic reads the matrix between visits.  The read reconstructs
   * the backend (snapshot + replay) and answers from it, like every
   * bound / objective getter; it never dereferences the null backend
   *.
   * @return The raw coefficient value, or 0.0 if the element does not exist
   */
  [[nodiscard]] double get_coeff_raw(RowIndex row, ColIndex column) const;

  /**
   * @brief Sets (modifies) a raw coefficient in the constraint matrix.
   *
   * The value is stored as-is in LP units.
   * @param row Row index of the coefficient
   * @param column Column index of the coefficient
   * @param value Raw coefficient value (LP units)
   */
  void set_coeff_raw(RowIndex row, ColIndex column, double value);

  // ── Coefficient accessors (physical: descaled) ──

  /**
   * @brief Gets a physical coefficient from the constraint matrix.
   *
   * Converts from LP to physical units:
   *   physical_coeff = raw_coeff × col_scale × row_scale
   *
   * When no scaling is active, returns the raw value unchanged.
   * @param row Row index of the coefficient
   * @param column Column index of the coefficient
   * @return The physical coefficient value
   */
  [[nodiscard]] double get_coeff(RowIndex row, ColIndex column) const;

  /**
   * @brief Sets a coefficient in the constraint matrix from physical units.
   *
   * Converts from physical to LP units:
   *   raw_coeff = physical_coeff / col_scale / row_scale
   *
   * @param row Row index of the coefficient
   * @param column Column index of the coefficient
   * @param physical_value Physical coefficient value
   */
  void set_coeff(RowIndex row, ColIndex column, double physical_value);

  /**
   * @brief Checks whether the solver supports in-place coefficient updates
   *
   * @return true if set_coeff() is functional
   *
   * Released cell (`low_memory = compress`): legitimate — e.g. a
   * diagnostic reads the matrix between visits.  The read reconstructs
   * the backend (snapshot + replay) and answers from it, like every
   * bound / objective getter; it never dereferences the null backend
   *.
   */
  [[nodiscard]] bool supports_set_coeff() const noexcept;

  /**
   * @brief Sets the objective coefficient for a column in physical units.
   *
   * Composes the same physical → LP transform that `flatten()` /
   * `add_col(SparseCol)` apply to the cost field:
   *   raw = physical_value × col_scale[index] / scale_objective
   *
   * When `col_scale[index] == 1` and `scale_objective == 1` (the
   * common bare-LinearInterface / unflattened case), this is
   * equivalent to writing `physical_value` to the backend directly.
   *
   * @param index           Column index.
   * @param physical_value  Objective coefficient in physical units.
   */
  void set_obj_coeff(ColIndex index, double physical_value);

  /**
   * @brief Sets the objective coefficient for a column in LP-raw units.
   *
   * Writes `value` to the backend verbatim — no `col_scale` /
   * `scale_objective` composition.  Companion to the raw bound
   * setters (`set_col_low_raw`, `set_rhs_raw`) and the raw accessor
   * `get_obj_coeff()` (which returns the backend's raw obj vector).
   *
   * @param index Column index.
   * @param value LP-raw objective coefficient.
   */
  void set_obj_coeff_raw(ColIndex index, double value);

  /**
   * @brief Bulk overwrite of every objective coefficient (LP-raw units).
   *
   * `values` MUST have size equal to the current `get_numcols()`; the
   * implementation overwrites every coefficient in place.  Routes
   * directly to `SolverBackend::set_obj_coeffs`, which most plugins
   * implement via a single native bulk call (CPLEX `CPXchgobj`,
   * HiGHS `changeColsCost`, OSI `setObjective`, MindOpt / Gurobi
   * `*setdblattrarray`).  Plugins without a native bulk call fall back
   * to the per-column loop in the base class — same wall-clock cost
   * as the old per-column wrapper but expressed as a single call site.
   *
   * Use case: SDDP elastic-clone Phase-1 zero-objective override
   * (`benders_cut.cpp`), which previously spun a `set_obj_coeff_raw`
   * loop over all N cols of the clone for every infeasible cell.
   */
  void set_obj_coeffs_raw(std::span<const double> values);

  [[nodiscard]] auto get_obj_coeff() const
  {
    // `backend()` first: it may reconstruct a released backend, and
    // only then is the count current (function-argument order is
    // unspecified).
    const double* const data = backend().obj_coefficients();
    // NOLINTNEXTLINE(modernize-return-braced-init-list)
    return std::span(data, get_numcols());
  }

  // ── Column bound setters (raw: LP/solver units) ──

  void set_col_low_raw(ColIndex index, double value);
  void set_col_upp_raw(ColIndex index, double value);
  void set_col_raw(ColIndex index, double value);

  // ── Column bound setters (physical: descaled) ──

  void set_col_low(ColIndex index, double physical_value);
  void set_col_upp(ColIndex index, double physical_value);
  void set_col(ColIndex index, double physical_value);

  // ── Bulk column-bound setters ──

  /**
   * @brief Bulk col-bound mutation in LP-raw units.
   *
   * Parallel arrays of length `indices.size()`:
   *   * `indices[i]` — target column.
   *   * `lu[i]`      — 'L' (lower), 'U' (upper), or 'B' (both).
   *   * `values[i]`  — raw LP value (normalised via
   *                    `normalize_bound` so `±DblMax` / `±std::inf`
   *                    map to the solver's signed infinity).
   *
   * One dispatch into `SolverBackend::set_col_bounds_bulk` — CPLEX
   * collapses it to a single `CPXchgbds` call.  Per element the
   * method runs the same bookkeeping the singular `set_col_low_raw`
   * / `set_col_upp_raw` setters do: validation hooks
   * (`note_bound`), replay-buffer pending-bound capture (so a
   * `release_backend` → `reconstruct_backend` cycle re-applies the
   * override), and cached-solution invalidation.
   *
   * Companion to `set_obj_coeffs_raw(span)` and the row-side
   * `add_rows_raw(span)` bulk APIs.  Empty input is a safe no-op;
   * size mismatch between the three spans throws
   * `std::invalid_argument`.
   */
  void set_col_bounds_raw(std::span<const ColIndex> indices,
                          std::span<const char> lu,
                          std::span<const double> values);

  /**
   * @brief Bulk col-bound mutation in physical (descaled) units.
   *
   * Each `physical_values[i]` is divided by `col_scale[indices[i]]`
   * before being routed through `set_col_bounds_raw`, mirroring the
   * per-element `set_col_low(idx, phys)` / `set_col_upp(idx, phys)`
   * descale:  raw = physical / col_scale.
   *
   * ±infinity handling: values that already represent a solver-side
   * unbounded marker — `±DblMax`, `± solver infinity()`, or
   * `± std::numeric_limits<double>::infinity()` — are passed through
   * to the raw setter UNCHANGED (not divided by `col_scale`).
   * Dividing a finite solver-infinity (e.g. HiGHS `1e30`) by a
   * non-unit scale would yield a huge-but-finite value that
   * `normalize_bound` could no longer map back to the solver's
   * signed infinity, producing an incorrect tight bound.  The raw
   * setter's `normalize_bound` then maps the pass-through value to
   * the active solver's signed infinity.
   */
  void set_col_bounds(std::span<const ColIndex> indices,
                      std::span<const char> lu,
                      std::span<const double> physical_values);

  /**
   * @brief Gets the objective value in physical (unscaled) units.
   *
   * Returns `raw_obj × scale_objective`, converting from LP space back
   * to physical cost units.  Equivalent to the old manual descaling
   * `get_obj_value_raw() * options.scale_objective()`.
   * @return Physical objective value (post-descaling)
   */
  [[nodiscard]] double get_obj_value() const;

  /**
   * @brief Gets the raw LP objective value (in solver/LP space).
   *
   * Returns the value the LP solver reports directly, before
   * `scale_objective` is reversed.  Use `get_obj_value()` when callers
   * need physical / cost units; use this only for tests and diagnostics
   * that need to inspect the LP-side value the solver actually returned.
   * @return Raw LP objective value (pre-descaling)
   */
  [[nodiscard]] double get_obj_value_raw() const;

  /// Lower bound of the optimum given by the last `initial_solve` /
  /// `resolve`, in physical cost units like `get_obj_value()` (whatever
  /// ran after it: a fixed-integer pass keeps the MIP's bound).
  ///
  /// Read from the backend right after the solve, so it is the same in
  /// every low-memory mode and survives `release_backend()`.  Empty when
  /// there is none: the backend reports none
  /// (`SolverBackend::best_bound`), the model was infeasible, the bound was
  /// above the objective (warned and refused), or the solve was made with
  /// the integers fixed (`mip_fixed()`: the bound of a restricted
  /// problem).  A caller that restricts the LP by hand (column bounds)
  /// sets the bound of the full problem itself (`set_best_bound`).
  [[nodiscard]] const std::optional<SolverBound>& best_bound() const noexcept
  {
    return m_best_bound_;
  }

  /// Replace `best_bound()` (physical units; empty drops it), until the
  /// next solve.
  void set_best_bound(std::optional<SolverBound> bound) noexcept
  {
    m_best_bound_ = bound;
  }

  /// Whether the last solve, or a fixed-integer pass after it, was
  /// accepted at a relaxed tolerance
  /// (`SolverBackend::accepted_relaxed_tolerance`); empty: unknown.
  [[nodiscard]] std::optional<bool> accepted_relaxed_tolerance() const noexcept
  {
    return m_relaxed_tolerance_;
  }

  /// Objective, lower bound and gap of the solution this LP publishes.
  struct SolutionBound
  {
    /// Physical objective of the published solution; empty when there is
    /// none, or its objective is unknown (an unpolished incumbent).
    std::optional<double> objective {};
    std::optional<SolverBound> best_bound {};
    /// `objective` to `best_bound`; empty when either is.
    std::optional<BoundGap> gap {};
    std::optional<bool> relaxed_tolerance {};
  };
  /// What `solution.csv` and `solver_status.json` publish for this LP.
  [[nodiscard]] SolutionBound solution_bound() const;

  /// Accumulate a physical-scale constant onto the LP objective.
  ///
  /// Counterpart to `LinearProblem::add_obj_constant` for callers
  /// that need to add a constant AFTER `load_flat`.  Callers always
  /// pass values in *physical* (post-scale_objective) units; the
  /// API divides by `m_scale_objective_` internally so the running
  /// `m_scaling_.obj_constant_raw` stays on the same raw scale as the
  /// solver's value — `get_obj_value_raw()` then composes the two
  /// with a plain add.  Calls accumulate (additive); pass a
  /// negative `c` to subtract.
  ///
  /// Also mirrors the change into the snapshot's
  /// `FlatLinearProblem::obj_constant_raw` so a subsequent
  /// reconstruct via `load_flat` re-establishes the constant.
  /// Out-of-line because the snapshot mutation depends on
  /// `LpSnapshotHolder`.
  void add_obj_constant(double c) noexcept;

  /// Current accumulated objective constant on this interface
  /// (physical units, i.e. raw × `scale_objective`).  Zero on a
  /// freshly-loaded LP with no `add_obj_constant` calls; otherwise
  /// reflects the sum of `LinearProblem::add_obj_constant`
  /// (forwarded via `flatten()`) plus any post-flatten
  /// `LinearInterface::add_obj_constant` calls.  Returns physical
  /// scale for API symmetry with the mutator, even though the
  /// underlying storage is raw-scale `m_scaling_.obj_constant_raw`.
  [[nodiscard]] constexpr double get_obj_constant() const noexcept
  {
    return m_scaling_.obj_constant_raw * m_scale_objective_;
  }

  /// Raw-scale view of the accumulated constant (LP units).  Useful
  /// for diagnostics that need to inspect what gets added to
  /// `get_obj_value_raw()` directly.  Equal to `get_obj_constant() /
  /// scale_objective`.
  [[nodiscard]] constexpr double get_obj_constant_raw() const noexcept
  {
    return m_scaling_.obj_constant_raw;
  }

  /**
   * @brief Writes the model to `<filename>.lp` or `<filename>.mps`
   * @param filename Path stem of the file to write (without extension)
   * @param format   Requested format: `LpFileFormat::lp` (default) or
   *                 `LpFileFormat::mps`.
   * @param fallback What to do when the backend cannot write `format`:
   *                 `other_format` (default, for diagnostic dumps) writes
   *                 the other format and logs a warning; `strict` (for
   *                 an explicit user request) returns an error naming the
   *                 backend.
   * @param codec    Compression of the file: nullopt (default) = the
   *                 process-wide `fio::lp_file_codec()` (`lp_compression`,
   *                 default zstd); `FileCodec::none` writes a plain file.
   * @return The path of the file written (stem, model extension and codec
   *         extension, e.g. `x.lp.zst`), or an error when no file could be
   *         written: `ErrorCode::FileIOError` for a file-system failure
   *         (open, ENOSPC, rename; `status` = errno), `SolverError` when
   *         the backend cannot write the format.  An empty `filename`
   *         writes nothing and returns an empty path.
   *
   * The backend writes a raw temporary in the target's directory
   * (`fio::StagedNativeFile`, tracked by the temp registry); it is
   * compressed or renamed atomically into the final name and always
   * removed, so no raw or partial model file is ever left behind.
   */
  [[nodiscard]] std::expected<std::string, Error> write_lp(
      const std::string& filename,
      LpFileFormat format = LpFileFormat::lp,
      LpFormatFallback fallback = LpFormatFallback::other_format,
      std::optional<fio::FileCodec> codec = std::nullopt) const;

  /**
   * @brief Produce `(col_names, row_names)` for the current LP by
   *        synthesising real gtopt labels on demand.
   *
   * Sources, in priority order:
   *   1. Pre-formatted strings in `m_labels_.col_index_to_name` /
   *      `m_labels_.row_index_to_name` (populated at flatten when
   *      `LpMatrixOptions::{col,row}_with_names` was set — i.e.
   *      `--lp-debug`).  Zero work if already present.
   *   2. Structural metadata: `m_labels_.col_labels_meta` /
   *      `m_labels_.row_labels_meta` (populated unconditionally at flatten).
   *      Formatted via a local `LabelMaker{LpNamesLevel::all}` so
   *      the result matches what `--lp-debug` would have produced
   *      at flatten time.
   *   3. Dynamic cols (post-flatten additions, e.g. α): synthesised
   *      from `m_dynamic_cols_[k]` via the same forced-all
   *      `LabelMaker`.
   *   4. Active cuts (post-flatten row additions): same, from
   *      `m_active_cuts_[k]`.
   *
   * No fallback — if a col/row has neither pre-formatted name nor
   * metadata, that indicates a `LinearInterface` invariant
   * violation (e.g. a col was added without metadata, or load_flat
   * was called with a FlatLinearProblem that pre-dates this
   * contract).  The method throws `std::logic_error` in that case.
   *
   * Caller pays zero memory cost at flatten; synthesis happens only
   * when this method (and therefore `write_lp`) actually fires.
   *
   * @param col_names  Output vector, resized to `get_num_cols()`.
   * @param row_names  Output vector, resized to `get_num_rows()`.
   */
  /// Caches formatted labels back into `m_labels_.col_index_to_name` /
  /// `m_labels_.row_index_to_name` so subsequent calls (repeat `write_lp`)
  /// skip the `LabelMaker` pass.  The caches are declared `mutable`
  /// so this method remains logically const.
  void generate_labels_from_maps(std::vector<std::string>& col_names,
                                 std::vector<std::string>& row_names) const;

  /// Force label synthesis into the internal caches + name→index maps
  /// without producing output vectors.  Useful for callers that
  /// subsequently read `row_name_map()` / `col_name_map()` or
  /// `row_index_to_name()` / `col_index_to_name()` and need them
  /// populated under the lazy add_col / add_row path.
  void materialize_labels() const;

private:
  /// Bulk-replay helper for `apply_post_load_replay`.  Wraps the
  /// general-purpose `add_rows(span)` call against `m_active_cuts_`
  /// so the cut-replay site reads as a verb rather than a generic
  /// bulk-add — matches plan step 6 of the lifecycle refactor's
  /// "make the single legitimate caller obvious" intent without
  /// breaking the public `add_rows(span)` test that exercises the
  /// cross-backend bulk dispatch.
  void replay_active_cuts();

  /// `record_dynamic_row` with @p ncuts cuts in the LP: move the last live
  /// row ahead of the cut block (see `record_dynamic_row`).
  void move_last_row_before_cuts(std::size_t ncuts);

  /// Deep-copy helper for `shared_ptr<T>` members.  Returns a fresh
  /// `shared_ptr` owning a value-copy of the source's underlying T —
  /// the deep-clone counterpart to the shallow-clone `shared_ptr`
  /// Lazy null pass-through: a null source produces a null clone, NOT
  /// a freshly-allocated default `T`.  Every mutating site funnels
  /// through `detach_for_write` which lazily creates the `T` on first
  /// write, so eager default-construction here only wastes an
  /// allocation per null-metadata field per clone (up to 11 in the
  /// minimal-LP case, multiplied by every aperture clone in the SDDP
  /// hot loop).
  template<class T>
  [[nodiscard]] static std::shared_ptr<T> deep_copy_ptr(
      const std::shared_ptr<T>& src)
  {
    return src ? std::make_shared<T>(*src) : nullptr;
  }

  /// Copy-on-write helper for `shared_ptr<T>` members.  Returns a
  /// mutable reference to the underlying T, detaching first if the
  /// pointer is shared (`use_count() > 1`).  Lazily creates the T if
  /// the shared_ptr is null.
  ///
  /// Under the project's actual usage pattern this helper is always
  /// the no-op branch:
  ///
  ///   - When the source is mutating (cut adds between aperture
  ///     phases, α-col registration, post-load replay) every clone
  ///     has already been destroyed → `use_count == 1`, no copy.
  ///   - When clones are alive (aperture phase, elastic recovery)
  ///     the source is frozen by `DecompressionGuard`, and clones
  ///     use `add_*_disposable` which never touches shared state.
  ///
  /// The COW branch is therefore defensive only — guarantees
  /// correctness if a future caller violates the freeze contract,
  /// instead of producing a silent data race.
  template<class T>
  static T& detach_for_write(std::shared_ptr<T>& p)
  {
    if (!p) {
      p = std::make_shared<T>();
    } else if (p.use_count() > 1) {
      p = std::make_shared<T>(*p);
    }
    return *p;
  }

  /// Which scale vectors `load_flat_impl` keeps as they are because
  /// they already hold exactly what the load (+ the replay that follows
  /// it in `reconstruct_backend`) would rebuild (`share_cell_scales`).
  struct ScaleKeep
  {
    bool col_scales {false};
    bool row_scales {false};
    bool col_cost_scale_types {false};
    bool row_cost_scale_types {false};
  };

  /// `load_flat` with the scale vectors flagged in @p keep left untouched.
  void load_flat_impl(const FlatLinearProblem& flat_lp, ScaleKeep keep);

  /// The `ScaleKeep` of a snapshot reconstruct: a vector is kept when it
  /// equals bit for bit the result of `load_flat` + `apply_post_load_replay`
  /// of `m_replay_` (columns: the flat-LP scales then the dynamic columns'
  /// non-unit scales; rows: the flat-LP scales when no dynamic row and no
  /// cut is replayed; scale types: the flat-LP vectors).  All false unless
  /// `share_cell_scales` is on.
  [[nodiscard]] ScaleKeep scales_kept_by_reconstruct(
      const FlatLinearProblem& flat_lp) const noexcept;

  /// Pure backend emit: append a column to the solver's matrix with
  /// normalised bounds and the obj-coeff already divided by
  /// `m_scale_objective_`.  No metadata tracking, no `set_col_scale`,
  /// no dedup.  Used as the shared core of `add_col(SparseCol)` and
  /// (indirectly) `add_col_raw`.  The disposable APIs deliberately do
  /// NOT route through this helper — they call `m_backend_->add_col`
  /// directly to keep their mutation surface trivially auditable.
  [[nodiscard]] ColIndex emit_col_to_backend(const SparseCol& col);

  /// Bulk variant of `emit_col_to_backend`.  Assembles CSC buffers
  /// for the batch and dispatches a single `m_backend_->add_cols(...)`.
  /// Shared by `add_cols(span)` (physical) and `add_cols_raw` (raw)
  /// so neither path duplicates the buffer-building logic — mirrors
  /// the `emit_col_to_backend` ↔ `add_col` / `add_col_raw` shape.
  /// Returns the `ColIndex` of the FIRST added column; callers
  /// compute per-element indices as `first + c`.
  [[nodiscard]] ColIndex emit_cols_to_backend(std::span<const SparseCol> cols,
                                              bool apply_col_scale = true);

  /// Pure backend emit: append a row to the solver's matrix.  Composes
  /// `SparseRow::scale` (mirroring `flatten()`'s static-row handling)
  /// but applies no `col_scale` multiplication and no per-row
  /// equilibration.  Used as the shared core of `add_row_raw`.  The
  /// disposable APIs do NOT route through this helper.
  [[nodiscard]] RowIndex emit_row_to_backend(const SparseRow& row, double eps);

  /// Physical → LP composition of one post-flatten row, the one body
  /// behind `add_row(SparseRow)` and `add_rows`: a row installed live
  /// and the same row replayed by a `low_memory` reconstruct (bulk
  /// `add_rows`) get bit-identical LP coefficients and bounds.  Returns
  /// the row with `cmap = phys × col_scale` and `scale = row.scale ×
  /// scale_objective × norm` (row-max or pivot norm under equilibration);
  /// `add_row_raw` / `add_rows_raw` divide by `scale` once.  Cut rows
  /// (`pivot_col` set) drop tiny LP coefficients, relaxing the bound;
  /// @p col_lo / @p col_up cache the raw column bounds across calls and
  /// @p note_drops records each drop (`note_cut_drop_box`).
  [[nodiscard]] SparseRow compose_physical_row(const SparseRow& row,
                                               std::span<const double>& col_lo,
                                               std::span<const double>& col_up,
                                               bool note_drops);

  /// Composite row scale of a post-flatten physical row whose
  /// coefficients are already multiplied by the column scales
  /// (@p scaled): `row.scale × scale_objective × norm`, norm the pivot or
  /// row-max magnitude under equilibration (step 2 of
  /// `compose_physical_row`).
  [[nodiscard]] double composite_row_scale(
      const SparseRow& row, const SparseRow::cmap_t& scaled) const noexcept;

  /// Append/update the col-label metadata for a freshly-added column.
  /// Called by `add_col(SparseCol)` and `add_col_raw` after the col
  /// index is known.  Resizes `m_labels_.col_labels_meta` so `m[col_idx]`
  /// carries the 4-tuple LabelMaker needs, and inserts into
  /// `m_post_flatten_col_meta_index_` for eager duplicate detection.
  ///
  /// NOTE: the dedup throw at the bottom of this function has three
  /// near-identical siblings (`track_row_label_meta`,
  /// `add_col_disposable`, `add_row_disposable`).  They differ in
  /// which dedup map(s) they consult and which "role" string the
  /// error message uses ("col" / "cons" / "shared col" /
  /// "first disposable").  Keep the wording in sync if you change one.
  void track_col_label_meta(ColIndex col_idx, const SparseCol& col);

  /// Append/update the row-label metadata for a freshly-added row.
  /// Called by the `add_row(SparseRow)` entry points after the row
  /// index is known.  Resizes `m_labels_.row_labels_meta` so `m[row_idx]`
  /// carries the 4-tuple LabelMaker needs.
  void track_row_label_meta(RowIndex row_idx, const SparseRow& row);

  /// Compress the live `m_labels_.col_labels_meta` /
  /// `m_labels_.row_labels_meta` vectors into their `_compressed_` backups and
  /// clear the live copies.  Called from `release_backend` under
  /// `LowMemoryMode::compress`.  No-op in other modes.
  void compress_labels_meta_if_needed();

  /// Lazy-lazy decompression: if the live metadata is empty but a
  /// compressed buffer is non-empty, decompress it back into the
  /// live vector (and the string pool).  No-op otherwise.  Safe to
  /// call repeatedly and from const contexts (members are mutable).
  void ensure_labels_meta_decompressed() const;

public:
  /**
   * @brief Performs initial solve of the problem from scratch
   * @param solver_options Options controlling the solve process
   * @return Expected with solver status code (0 = optimal) or error
   */
  [[nodiscard]] std::expected<int, Error> initial_solve(
      const SolverOptions& solver_options = {});

  /**
   * @brief Resolves the problem with updated data using warm start
   * @param solver_options Options controlling the solve process
   * @return Expected with solver status code (0 = optimal) or error
   */
  [[nodiscard]] std::expected<int, Error> resolve(
      const SolverOptions& solver_options = {});

  /**
   * @brief `resolve` under the backend's robust-solve mode
   *        (`SolverBackend::engage_robust_solve`: numerical emphasis,
   *        aggressive scaling, Markowitz tolerance and looser
   *        feasibility / optimality tolerances on CPLEX; a no-op on
   *        backends without one).  The backend parameters are restored
   *        when the solve returns, also on error.  Used by the SDDP
   *        aperture rescue (`aperture_rescue = numerics`).
   */
  [[nodiscard]] std::expected<int, Error> resolve_robust(
      const SolverOptions& solver_options = {});

  /**
   * @brief Gets the condition number of the basis matrix (if available).
   * @return Condition number kappa, or `std::nullopt` if the backend
   *         cannot compute one (e.g. no basis after barrier without
   *         crossover, backend does not expose the query, or the
   *         native API reported failure).
   *
   * Callers must NOT treat a missing value as 1.0 — that silently
   * poisons any `std::max`-based aggregation across a (scene, phase)
   * grid.  Use `std::optional::value_or`, the bool-convert, or explicit
   * `has_value()` checks instead.
   */
  [[nodiscard]] std::optional<double> get_kappa() const;

  /// Backend kappa queries since construction (testing / profiling:
  /// pins the one-query-per-solve contract).
  [[nodiscard]] std::size_t kappa_queries() const noexcept
  {
    return m_kappa_queries_;
  }

  /// Backend kappa queries made by every LinearInterface of the process.
  /// All backend `get_kappa()` calls go through one LinearInterface choke
  /// point, so a zero delta proves no backend was asked (`kappa_mode =
  /// off`).
  [[nodiscard]] static std::size_t total_kappa_queries() noexcept;

  /**
   * @brief Read-only access to this LP's cumulative solver counters.
   *
   * Counters are incremented by `load_flat`, `initial_solve`, `resolve`,
   * and `ensure_duals`.  Aggregation across LPs (e.g. for end-of-run
   * reporting) is done by the caller via `SolverStats::operator+=`.
   */
  [[nodiscard]] constexpr const SolverStats& solver_stats() const noexcept
  {
    return m_solver_stats_;
  }

  /**
   * @brief Mutable accessor to the solver-counter block.
   *
   * Exposed for out-of-class instrumentation — specifically
   * `SDDPMethod::backward_pass_single_phase`, which bumps the six
   * `bwd_*_s` timers plus `bwd_step_count` on the previous-phase LP as
   * it installs each optimality cut.  Callers are expected to be
   * single-writer threads for the underlying LP (same contract as every
   * other mutating method on `LinearInterface`).
   */
  [[nodiscard]] constexpr SolverStats& mutable_solver_stats() noexcept
  {
    return m_solver_stats_;
  }

  /**
   * @brief Fold another LP's counters into this one.
   *
   * Used by elastic-filter paths that resolve a `clone()`d LP and
   * discard it: call this on the original with `clone.solver_stats()`
   * before the clone is destroyed so the solve attempts it made still
   * show up in the final report.
   */
  constexpr void merge_solver_stats(const SolverStats& other) noexcept
  {
    m_solver_stats_ += other;
  }

  /**
   * @brief Top-level solves of THIS LP that ended optimal.
   *
   * Counts every `initial_solve()` / `resolve()` /
   * `fix_integers_and_resolve()` re-solve that left this LP optimal.
   * Unlike `solver_stats()` it is never fed by `merge_solver_stats()`:
   * an elastic clone's optimal solve, folded into this LP's counters for
   * the end-of-run report, does not solve this LP and leaves no solution
   * (no state) on it. Survives `release_backend`.
   */
  [[nodiscard]] constexpr std::size_t own_optimal_solves() const noexcept
  {
    return m_own_optimal_solves_;
  }

  /**
   * @brief Read-only access to this LP's incremental validation stats.
   *
   * Stats are accumulated by every `add_col` / `add_row` / `set_*`
   * write that lands on the LP after `set_validation_options(...)` is
   * called.  The default-constructed `LpValidationOptions` has
   * `enable.value_or(true)` → tracking is on out of the box.
   */
  [[nodiscard]] constexpr const LpValidationStats& lp_validation_stats()
      const noexcept
  {
    return m_validation_stats_;
  }

  /**
   * @brief Mutable accessor to the validation stats block.
   */
  [[nodiscard]] constexpr LpValidationStats&
  mutable_lp_validation_stats() noexcept
  {
    return m_validation_stats_;
  }

  /**
   * @brief Read-only access to the per-LP validation thresholds.
   */
  [[nodiscard]] constexpr const LpValidationOptions& lp_validation_options()
      const noexcept
  {
    return m_validation_options_;
  }

  /**
   * @brief Install or replace this LP's validation thresholds.
   *
   * Typically wired up at construction time from
   * `LpMatrixOptions::validation`.  Mutates only `m_validation_options_`;
   * existing accumulator state is preserved.
   */
  void set_validation_options(const LpValidationOptions& opts) noexcept
  {
    // Resolved here: the hot paths read these options per coefficient.
    m_validation_options_ = opts.resolved();
  }

  /**
   * @brief Feed the non-finite entries recorded by `flatten()` into this
   *        LP's validation stats.
   *
   * Called once per built LP, right after `set_validation_options` (the
   * low-memory reload path re-runs `load_flat`, which must not count the
   * same entries again, so `load_flat` itself does not do this).  Each
   * recorded entry is logged at ERROR; entries past the record cap only
   * bump the count.  No-op when validation is disabled.
   */
  void note_flat_non_finite(const FlatLinearProblem& flat_lp);

  /// Copy the flatten()-time coefficient statistics of @p flat_lp into
  /// `m_stats_` (`lp_stats_*()`).  Shared by `load_flat` and
  /// `defer_initial_load`, so a deferred low-memory cell reports them
  /// before its first reconstruct.
  void copy_lp_stats_from(const FlatLinearProblem& flat_lp);

  /**
   * @brief Analyze coefficient range for a single row.
   *
   * Iterates over all columns to find non-zero coefficients and reports
   * min/max absolute values, their ratio, and associated column names.
   * Used by kappa diagnostics to identify ill-conditioned cut rows.
   *
   * @param row  Row index to analyze
   * @return RowDiagnostics with coefficient statistics
   */
  [[nodiscard]] RowDiagnostics diagnose_row(RowIndex row) const;

  /**
   * @brief Gets the solver-specific status code
   * @return Status code (interpretation depends on solver)
   */
  [[nodiscard]] int get_status() const;

  /**
   * @brief Checks if the solution is optimal
   * @return True if optimal solution found, false otherwise
   */
  [[nodiscard]] bool is_optimal() const;

  /// Read the reduced costs of the last LP and tell whether they are
  /// usable (finite and below the solver's infinity).  Also true when there
  /// are none to check: a MIP, or an incumbent published without duals
  /// (`duals_unavailable()`).  A caller about to build something on them calls
  /// this first: when it returns false the solution is refused, so
  /// `is_optimal()` is false too and the getters return empty views.
  /// Already known, and free, except for the first call after a solve
  /// under `LowMemoryMode::off`.
  [[nodiscard]] bool has_finite_reduced_costs() const;

  /// The same for the row duals.
  [[nodiscard]] bool has_finite_row_duals() const;

  /// Both of the above.
  [[nodiscard]] bool has_finite_duals() const
  {
    return has_finite_reduced_costs() && has_finite_row_duals();
  }

  /// The error of a solve whose solution was refused after it returned.
  [[nodiscard]] Error refused_solution_error() const;

  /**
   * @brief Checks if the problem is dual infeasible
   * @return True if dual infeasible, false otherwise
   */
  [[nodiscard]] bool is_dual_infeasible() const;

  /**
   * @brief Checks if the problem is primal infeasible
   * @return True if primal infeasible, false otherwise
   */
  [[nodiscard]] bool is_prim_infeasible() const;

  /**
   * @brief Sets a variable to be continuous (floating-point)
   * @param index Column index to modify
   */
  void set_continuous(ColIndex index);

  /**
   * @brief Sets a variable to be integer
   * @param index Column index to modify
   */
  void set_integer(ColIndex index);

  /**
   * @brief Sets a variable to be binary (0-1 integer)
   * @param index Column index to modify
   */
  void set_binary(ColIndex index);

  /**
   * @brief Checks if a variable is continuous
   * @param index Column index to check
   * @return True if continuous, false otherwise
   *
   * Released cell (`low_memory = compress`): legitimate — e.g. a
   * diagnostic reads the matrix between visits.  The read reconstructs
   * the backend (snapshot + replay) and answers from it, like every
   * bound / objective getter; it never dereferences the null backend
   *.
   */
  [[nodiscard]] bool is_continuous(ColIndex index) const;

  /**
   * @brief Checks if a variable is integer
   * @param index Column index to check
   * @return True if integer, false otherwise
   *
   * Released cell (`low_memory = compress`): legitimate — e.g. a
   * diagnostic reads the matrix between visits.  The read reconstructs
   * the backend (snapshot + replay) and answers from it, like every
   * bound / objective getter; it never dereferences the null backend
   *.
   */
  [[nodiscard]] bool is_integer(ColIndex index) const;

  /**
   * @brief Relaxes every integer column to continuous (LP relaxation).
   *
   * Iterates all columns and, for each currently flagged as integer,
   * calls `set_continuous(col)`.  Used by the SDDP/Benders aperture
   * path: the "master" LP may carry binary commitment variables
   * (e.g. UC.jl-converted MIP), but the per-aperture subproblem clones
   * must be LP — Benders cuts are only valid for convex subproblems.
   *
   * Cheap: a single linear sweep with one solver call per integer
   * column.  No LP rebuild is needed.  Idempotent: a second call is a
   * no-op (no columns are flagged as integer after the first call).
   * Returns the number of columns flipped to continuous; 0 when the
   * problem was already a pure LP.
   *
   * @return Number of columns relaxed from integer to continuous.
   */
  Index relax_integers();

  /// Re-mark the given columns as integer, undoing a prior `relax_integers()`.
  /// `integer_cols` must be the snapshot of indices that were integer BEFORE
  /// the relaxation (taken first, since relaxation hides integrality).
  /// Delegates to `SolverBackend::restore_integers` (a single problem-type
  /// flip on CPLEX, a per-column loop otherwise).
  /// @return Number of columns restored to integer.
  Index restore_integers(std::span<const int> integer_cols);

  /// Release a successful `fix_integers_and_resolve` pass: give the pinned
  /// integer / SOS-member columns back their pre-fix bounds and restore
  /// integrality, so the next `resolve()` re-optimizes the full MIP.
  /// Without this call every backend keeps the frozen-plan LP after the
  /// pass (edits and re-solves keep the discrete plan fixed) — see
  /// `SolverBackend::unfix_mip`.  Delegates to the backend.
  /// @return Number of columns released (0 when no fixed pass is active).
  Index unfix_mip();

  /// True while a successful fix pass is active (frozen-plan LP).
  [[nodiscard]] bool mip_fixed();

  /**
   * @brief Outcome of `fix_integers_and_resolve`.
   *
   * `fixed_columns` is the number of integer columns that were pinned
   * to their (rounded) MIP-optimal value and relaxed to continuous.
   * When it is 0, the LP carried no integer columns and no re-solve was
   * performed — the caller's existing (LP) duals are already valid.
   * `status` carries the solver status of the follow-up LP solve when
   * `fixed_columns > 0` (0 = optimal); it is `std::nullopt` when no
   * re-solve ran.
   *
   * `bailed` distinguishes the DEGRADED outcome from the benign
   * `fixed_columns == 0` pure-LP case: the backend attempted the
   * fixed-LP dual-recovery pass and had to abandon it (no incumbent,
   * fixed-LP solve failure, or the CPLEX SOS-support verification
   * fired).  The MIP primal is preserved (the backend restored its
   * live state and this interface republished the pre-fix incumbent
   * through its cache), but duals / reduced costs are UNAVAILABLE —
   * `duals_unavailable()` is latched and the dual/rc getters return
   * empty until the next successful solve.  Callers must warn and skip
   * dual-dependent outputs for the cell instead of publishing garbage.
   */
  struct FixIntegersOutcome
  {
    Index fixed_columns {0};
    std::optional<int> status {};
    bool bailed {false};
  };

  /**
   * @brief Fix every integer column to its MIP-optimal value, relax
   *        integrality, and re-solve as a pure LP to recover duals.
   *
   * A MIP solution carries no LP duals (shadow prices) or reduced
   * costs.  The standard recovery technique — used by CPLEX/PLEXOS and
   * most unit-commitment tools to report LMPs — is: after the MIP is
   * solved, FIX every integer variable to its optimal (rounded) value,
   * relax integrality so the problem becomes a pure LP, and re-solve.
   * The resulting LP has well-defined row duals and column reduced
   * costs, which are the correct marginal prices given the committed
   * integer solution.
   *
   * SOS2 sets get the same treatment: their member columns (recorded at
   * `load_flat`, see `sos2_member_cols()`) are pinned to the incumbent
   * because an SOS declaration is inert in the pure LP re-solve — a
   * freed λ ladder would re-optimize to SOS-infeasible vertices and the
   * published primal would no longer be the MIP incumbent.  The
   * recovered duals are conditional on the incumbent's discrete
   * choices, SOS segment choices included.
   *
   * Pre-condition: a successful MIP `resolve()` / `initial_solve()`
   * must have just completed on a live (or reconstructable) backend so
   * `get_col_sol_raw()` returns the MIP-optimal primal vector.  The
   * MIP primal values are read into a local copy BEFORE any bound
   * mutation (the first `set_col_bounds_raw` invalidates the cached
   * solution).
   *
   * For every integer column `c` this:
   *   1. reads its MIP value `v = round(col_sol_raw[c])`,
   *   2. fixes both bounds to `v` (`set_col_bounds_raw` with 'B'),
   *   3. flips it continuous (`relax_integers()` after the bound pins).
   * It then calls `resolve(opts)`.  After the re-solve the primal
   * `col_sol` is unchanged (integers pinned to the MIP values) while
   * `row_dual` / `col_cost` now hold the LP duals / reduced costs.
   *
   * Solver-agnostic: routes entirely through `set_col_bounds_raw`,
   * `relax_integers()` (backend `relax_all_integers`), and `resolve()`.
   * No backend is hard-coded.
   *
   * When the LP has no integer columns this is a cheap no-op: it
   * returns `{.fixed_columns = 0}` without touching bounds or
   * re-solving, so a pure-LP solve keeps its native duals untouched.
   *
   * When the backend cannot complete the pass (no incumbent, fixed-LP
   * solve failure, or the CPLEX SOS-support verification fires) it
   * BAILS: the live problem is restored to the MIP incumbent, this
   * interface republishes the pre-fix primal through its cache, and
   * the outcome carries `bailed = true` with `duals_unavailable()`
   * latched — see `FixIntegersOutcome`.
   *
   * @param opts Solver options for the follow-up LP solve (the caller
   *             typically enables `crossover` so vertex duals are
   *             produced).
   * @return Outcome with the fixed-column count, the re-solve status
   *         (status absent when no integers were found), and the
   *         `bailed` degraded-outcome flag.
   */
  [[nodiscard]] std::expected<FixIntegersOutcome, Error>
  fix_integers_and_resolve(const SolverOptions& opts = {});

  /**
   * @brief `fix_integers_and_resolve` with the discrete decisions given.
   *
   * Pins every integer column to `round(values[j])` (and every SOS member
   * to `values[j]`) instead of reading the backend's MIP incumbent, so it
   * works without a MIP solve: the verified MIP start of a skipped MIP
   * (`mip_start.skip_proven`), or a MIP whose incumbent has the start's
   * integers.  @p warm_basis (optional, sized to this LP) is installed on
   * the fixed LP, which is then re-solved by dual simplex from it
   * (`mip_start.reuse_verify_basis`).  Same outcome / bail / post-fix
   * contracts as `fix_integers_and_resolve`; a bail republishes
   * @p values as the primal.  Delegates to
   * `SolverBackend::fix_mip_at_and_resolve_duals`.
   */
  [[nodiscard]] std::expected<FixIntegersOutcome, Error>
  fix_integers_at_and_resolve(std::span<const double> values,
                              const SolverOptions& opts,
                              const Basis* warm_basis = nullptr);

  /**
   * @brief Outcome of `polish_mip` (the post-MIP fixed-integer LP).
   *
   * - `attempted`: the LP had discrete structure and an incumbent, so the
   *   fixed-integer LP pass ran (`fix_integers_and_resolve`).
   * - `polished`: the pass succeeded — the published objective / primal /
   *   duals are now those of the fixed-integer LP.
   * - `bailed`: the pass ran but failed; the incumbent is republished
   *   untouched and duals are unavailable (see `FixIntegersOutcome`).
   * - `no_incumbent`: the MIP stopped without an integer-feasible point —
   *   nothing to polish.
   * - `mip_optimal`: the MIP itself was proven optimal (within its gap)
   *   before the polish.  `polished && !mip_optimal` is the
   *   "stopped at a limit, polished" status (`solution.csv` status
   *   `limit_polished`).
   * - `incumbent_obj` / `polished_obj`: physical objective of the MIP
   *   incumbent and of the polished LP (`polished_obj` valid iff
   *   `polished`).
   * - `no_crossover`: `polished`, `mip_polish_crossover = none` was asked,
   *   and the fixed LP ended at a barrier point without a basis (its
   *   duals are interior, not vertex duals).
   */
  struct MipPolishOutcome
  {
    bool attempted {false};
    bool polished {false};
    bool bailed {false};
    bool no_incumbent {false};
    bool mip_optimal {false};
    bool no_crossover {false};
    double incumbent_obj {0.0};
    double polished_obj {0.0};
    Index fixed_columns {0};
  };

  /**
   * @brief Polish the MIP incumbent: fix its discrete decisions and
   *        re-solve the LP (objective, primal AND duals).
   *
   * Runs `fix_integers_and_resolve(opts)` after ANY MIP stop that holds an
   * incumbent — proven optimal, or stopped at a time / node / memory /
   * solution limit (`SolverBackend::has_mip_incumbent`).  A non-optimal
   * incumbent's continuous part is often far from optimal for its own
   * integer decisions; the fixed-integer LP returns the best dispatch for
   * them, with consistent duals.  No-op (`attempted == false`) on a pure
   * LP.  The outcome is also kept in `last_mip_polish()` until the next
   * solve.
   *
   * @param opts Options for the fixed-integer LP (time limit = the polish
   *             slice of the caller's budget).
   */
  [[nodiscard]] std::expected<MipPolishOutcome, Error> polish_mip(
      const SolverOptions& opts);

  /**
   * @brief `polish_mip` at given discrete decisions.
   *
   * Runs `fix_integers_at_and_resolve(values, opts, warm_basis)`; when the
   * warm pass bails, retries it cold (`warm_basis = nullptr`).  Records the
   * outcome in `last_mip_polish()` with @p incumbent_obj and
   * @p mip_optimal as given (the caller knows whether a MIP proved the
   * decisions optimal within its gap, or the relaxation bound did).
   */
  [[nodiscard]] std::expected<MipPolishOutcome, Error> polish_mip_at(
      std::span<const double> values,
      double incumbent_obj,
      bool mip_optimal,
      const SolverOptions& opts,
      const Basis* warm_basis = nullptr);

  /**
   * @brief Publish the solution of the fixed-integer LP solved elsewhere.
   *
   * Same published state as a successful `polish_mip_at` without solving:
   * installs the optimal primal-dual point of the LP with its integers
   * fixed (`install_solution`, raw LP units) and records it in
   * `last_mip_polish()`.  The backend keeps its problem (integrality and
   * bounds untouched).  The caller guarantees the optimality
   * (`mip_start.reuse_verify_solution`).
   * @return the outcome, or nullopt (nothing changed) when a size does not
   *         match, a value is not finite, or the LP has no integer column.
   */
  [[nodiscard]] std::optional<MipPolishOutcome> publish_fixed_solution(
      std::span<const double> col_sol_raw,
      std::span<const double> col_cost_raw,
      std::span<const double> row_dual_raw,
      double obj_value_raw,
      double incumbent_obj,
      bool mip_optimal,
      bool interior);

  /// Outcome of the last `polish_mip` since the last solve (default /
  /// not attempted when none ran).
  [[nodiscard]] const MipPolishOutcome& last_mip_polish() const noexcept
  {
    return m_last_mip_polish_;
  }

  /**
   * @brief Duals of a post-MIP pricing LP, waiting to be published.
   *
   * Produced by `solve_pricing_lp` (on a clone, before the fixed-integer
   * polish) and consumed by `install_pricing_duals` (after the polish).
   * The vectors are raw (LP-space) and empty when `outcome.applied` is
   * `PricingMode::fixed` (nothing to install — the polish duals stand).
   */
  struct PricingDuals
  {
    PricingOutcome outcome {};
    std::vector<double> row_dual_raw {};
    std::vector<double> col_cost_raw {};
  };

  /**
   * @brief Solve the post-MIP pricing LP for @p mode on a clone.
   *
   * Pre-condition: a MIP solve just completed and holds an incumbent;
   * call BEFORE `polish_mip` / `fix_integers_and_resolve` (the polish
   * relaxes integrality on the live backend — CPLEX even switches the
   * problem type — so the integer set must be read first).  This LP is
   * never mutated: the pricing problem is built on a `clone()`:
   *   - every integer column NOT relaxed by @p mode is pinned to its
   *     rounded incumbent value;
   *   - every SOS2 member is pinned to its incumbent value (an SOS
   *     declaration is inert in a pure LP);
   *   - integrality is dropped and the clone is solved as an LP.
   * `relaxed` relaxes every integer column; `fast_start` relaxes the
   * columns registered by `FlatLinearProblem::fast_start_cols`;
   * `fixed` solves nothing (the polish IS the fixed pricing LP).
   *
   * A pricing LP that is not optimal (or a clone / solve error) yields
   * `outcome.applied = fixed`, `outcome.fallback = true` and a reason —
   * never an error: the caller keeps the fixed (polish) prices.
   */
  [[nodiscard]] PricingDuals solve_pricing_lp(PricingMode mode,
                                              const SolverOptions& opts);

  /**
   * @brief Publish pricing duals while keeping the current primal.
   *
   * Call AFTER a successful `polish_mip`: the current primal (the MIP
   * dispatch, polished) is kept and the row duals / reduced costs are
   * replaced by @p pricing's.  The values are written to the LI solution
   * cache, which every reader consults first (under
   * `LowMemoryMode::off` this is a deliberate, pricing-scoped exception
   * to I6, dropped again at the next solve entry point).  Always records
   * `pricing.outcome` in `last_pricing()`; installs nothing when
   * `outcome.applied` is `fixed` or the vector sizes do not match.
   */
  void install_pricing_duals(PricingDuals pricing);

  /**
   * @brief Install an optimal solution of this LP computed elsewhere.
   *
   * Used by the SDDP numerical accept (`elastic_accept_solve`): the LP
   * was declared infeasible by the solver, but its real-cost elastic
   * clone (this LP plus penalised state slacks, solved at a repair V
   * within the tolerance floor) holds a solution of THIS LP up to the
   * solver's feasibility tolerance.  The primal @p col_sol_raw, reduced
   * costs @p col_cost_raw and row duals @p row_dual_raw (raw LP units,
   * exactly `get_numcols()` / `get_numrows()` entries) and the raw
   * objective @p obj_value_raw are written to the LI solution cache,
   * which every reader consults first; `is_optimal()` is true and
   * `get_status()` 0 until the next solve entry point or structural
   * mutation drops them (under `LowMemoryMode::off` a deliberate,
   * accept-scoped exception to I6, like `install_pricing_duals`).
   * The backend's own (infeasible) solution is never read again: the
   * fresh-solution flag is cleared so `release_backend()` keeps the
   * installed vectors.  Returns false (nothing installed) when a size
   * does not match or a value is not finite.
   */
  [[nodiscard]] bool install_solution(std::span<const double> col_sol_raw,
                                      std::span<const double> col_cost_raw,
                                      std::span<const double> row_dual_raw,
                                      double obj_value_raw);

  /// True while a solution installed by `install_solution` is served.
  [[nodiscard]] bool solution_installed() const noexcept
  {
    return m_solution_installed_;
  }

  /// Outcome of the last pricing pass (reset at every solve entry point).
  [[nodiscard]] const PricingOutcome& last_pricing() const noexcept
  {
    return m_last_pricing_;
  }

  /// Record a pricing outcome without installing duals (e.g. the default
  /// `fixed` mode, whose prices are the polish duals).
  void set_last_pricing(PricingOutcome outcome) noexcept
  {
    m_last_pricing_ = std::move(outcome);
  }

  /// Integer columns relaxed by `pricing_mode = "fast_start"` (recorded at
  /// `load_flat` from `FlatLinearProblem::fast_start_cols`, sorted).
  [[nodiscard]] std::span<const int> fast_start_cols() const noexcept
  {
    return m_fast_start_cols_;
  }

  /// True when the last solve was a MIP that holds an integer-feasible
  /// incumbent (optimal or stopped at a limit) — see
  /// `SolverBackend::has_mip_incumbent`.  False when the backend is
  /// released or cannot tell.
  [[nodiscard]] bool has_mip_incumbent() const;

  /// True when the last solve left a solution worth writing: optimal, a
  /// polished MIP incumbent, a MIP incumbent whose polish bailed (primal
  /// kept in the LI cache), or a MIP incumbent of a stopped solve.  False
  /// for a solve interrupted (or failed) before any feasible point, and
  /// for a never-solved problem.
  [[nodiscard]] bool has_usable_solution() const;

  /// True iff at least one column is currently flagged integer.
  /// Cheap linear scan; short-circuits on the first integer column.
  /// Used to gate the fix-integers dual-recovery pass so pure-LP solves
  /// pay nothing.
  [[nodiscard]] bool has_integer_cols() const;

  /// True when the last solve was a MIP whose verdict no algorithm
  /// fallback can change: the MIP solver proved it infeasible or
  /// unbounded (status 2), or it stopped at a limit holding an incumbent.
  /// The fallback cycle only switches the root-LP algorithm (and turns
  /// presolve off), so for such a MIP every attempt re-ran the whole
  /// branch and bound to the same verdict, slower (internal #1115).
  [[nodiscard]] bool mip_verdict_is_final() const;

  /// True when the last solve PROVED primal infeasibility (or
  /// unboundedness) with a backend whose verdict is conclusive
  /// (`infeasibility_verdict_conclusive`).  Only such a proof ends the
  /// algorithm fallback cycle early (`confirm_infeasibility`); unknown,
  /// numerical error, limits, `INF_OR_UNBD` and cuOpt verdicts keep it.
  [[nodiscard]] bool infeasibility_is_proven() const;

  /// Number of SOS2 sets pushed to the backend during ``load_flat``.
  /// Read directly from the source ``FlatLinearProblem::sos2_sets``
  /// vector at load time; remains constant for the lifetime of this
  /// LinearInterface (gtopt does not add dynamic SOS2 declarations
  /// post-load).  Used by issue #504 unit tests to pin the
  /// schema → LP-build → backend forward path without inventing a
  /// solver-specific SOS2 query.  ``0`` for the vast majority of LPs.
  [[nodiscard]] std::size_t sos2_set_count() const noexcept
  {
    return m_sos2_set_count_;
  }

  /// Flattened member-column indices of every SOS2 set pushed to the
  /// backend during ``load_flat`` (source of truth:
  /// ``FlatLinearProblem::sos2_sets``).  SOS members are CONTINUOUS
  /// columns, so the fix-integers dual-recovery pass must pin them to
  /// the MIP incumbent explicitly — an SOS declaration is inert in a
  /// pure LP re-solve and a freed λ ladder re-optimizes to
  /// SOS-infeasible vertices.  Passed to
  /// ``SolverBackend::fix_mip_and_resolve_duals`` by
  /// ``fix_integers_and_resolve``.  Empty for the vast majority of LPs.
  [[nodiscard]] std::span<const int> sos2_member_cols() const noexcept
  {
    return m_sos2_member_cols_;
  }

  /// Columns DECLARED integer when the LP was built (sorted, unique):
  /// the flat LP's ``colint`` captured at ``load_flat`` plus every later
  /// ``set_integer`` (``add_col`` / ``add_cols`` of an ``is_integer``
  /// column).  Unlike ``is_integer`` (the backend's live flag) this
  /// record survives ``relax_integers`` / the fix-integers dual-recovery
  /// pass / ``set_continuous`` and a released backend, so output code
  /// can ask "is this an integer column of the model" after the solve.
  /// Feeds ``options.output_dense_integer`` (dense integer `_sol`
  /// streams, see ``OutputContext``).
  [[nodiscard]] std::span<const Index> declared_integer_cols() const noexcept
  {
    return m_declared_integer_cols_;
  }

  /// True iff @p index was declared integer (see
  /// ``declared_integer_cols``).  Binary search, O(log n_int).
  [[nodiscard]] bool col_declared_integer(ColIndex index) const noexcept
  {
    return std::ranges::binary_search(m_declared_integer_cols_,
                                      index.value_of());
  }

  /// True while the last `fix_integers_and_resolve` BAILED (see
  /// `FixIntegersOutcome::bailed`): the published primal is the MIP
  /// incumbent but no LP duals / reduced costs exist for it.  While
  /// latched, `get_row_dual{,_raw}` and `get_col_cost{,_raw}` return
  /// empty views so dual-dependent outputs skip gracefully (the
  /// OutputContext emitters already treat an empty span as "not
  /// available") instead of publishing whatever the backend's dual
  /// scratch happens to hold for a MIP.  Cleared on the next
  /// `initial_solve` / `resolve` / successful fix pass.
  [[nodiscard]] bool duals_unavailable() const noexcept
  {
    return m_duals_unavailable_;
  }

  /// Latch `duals_unavailable()` for the current solution: the caller
  /// keeps a MIP incumbent that was never polished (a limit stop with
  /// `mip_polish = false`), so no LP duals / reduced costs exist for it
  /// (#1131).  Cleared like the bail latch, at the next solve entry point.
  void mark_duals_unavailable() noexcept { m_duals_unavailable_ = true; }

  /**
   * @brief Sets a time limit for the solver
   * @param time_limit Maximum solve time in seconds
   */
  void set_time_limit(double time_limit);

  // ── Row bound getters (raw: LP/solver units) ──

  /**
   * @brief Gets raw lower bounds for all constraint rows (LP units).
   *
   * When row equilibration is active, these are the equilibrated bounds
   * (divided by the per-row scale factor).  Use get_row_low() for
   * physical (unscaled) bounds.
   * @return Span view of raw row lower bounds
   */
  [[nodiscard]] auto get_row_low_raw() const
  {
    // `backend()` first: it may reconstruct a released backend, and
    // only then is the count current (function-argument order is
    // unspecified).
    const double* const data = backend().row_lower();
    // NOLINTNEXTLINE(modernize-return-braced-init-list)
    return std::span(data, get_numrows());
  }

  /**
   * @brief Gets raw upper bounds for all constraint rows (LP units).
   * @return Span view of raw row upper bounds
   */
  [[nodiscard]] auto get_row_upp_raw() const
  {
    // `backend()` first: it may reconstruct a released backend, and
    // only then is the count current (function-argument order is
    // unspecified).
    const double* const data = backend().row_upper();
    // NOLINTNEXTLINE(modernize-return-braced-init-list)
    return std::span(data, get_numrows());
  }

  // ── Row bound getters (physical: descaled) ──

  /**
   * @brief Gets physical lower bounds for all constraint rows.
   *
   * When row equilibration is active, the raw bounds are multiplied
   * by the per-row scale factor to recover physical units:
   * physical_bound = LP_bound × row_scale.
   * When row scales are empty, returns raw values unchanged.
   * @return ScaledView over solver row lower bounds
   */
  // `backend()` may call `ensure_backend()`, which can throw on a
  // rebuild failure — a programmer-bug path we intentionally allow to
  // terminate instead of unwinding partial LP state.  Keep `noexcept`
  // on the API surface and suppress tidy; NOLINT lines are narrower
  // than dropping the guarantee from every caller.
  // NOLINTNEXTLINE(bugprone-exception-escape)
  [[nodiscard]] ScaledView get_row_low() const noexcept
  {
    // `backend()` before the count: it may reconstruct a released
    // backend, after which the count is current.
    const double* const data = backend().row_lower();
    const auto n = get_numrows();
    return {data,
            n,
            m_scaling_.row_scales->data(),
            m_scaling_.row_scales->size(),
            ScaledView::Op::multiply};
  }

  /**
   * @brief Gets physical upper bounds for all constraint rows.
   * @return ScaledView over solver row upper bounds
   */
  // NOLINTNEXTLINE(bugprone-exception-escape)
  [[nodiscard]] ScaledView get_row_upp() const noexcept
  {
    // `backend()` before the count: it may reconstruct a released
    // backend, after which the count is current.
    const double* const data = backend().row_upper();
    const auto n = get_numrows();
    return {data,
            n,
            m_scaling_.row_scales->data(),
            m_scaling_.row_scales->size(),
            ScaledView::Op::multiply};
  }

  // ── Column bound getters (raw: LP/solver units) ──

  /**
   * @brief Gets raw lower bounds for all variable columns (LP units).
   *
   * These are the bounds as stored in the solver backend.  For scaled
   * variables, LP_bound = physical_bound / col_scale.  Use
   * get_col_low() for physical (unscaled) bounds.
   * @return Span view of raw column lower bounds
   */
  [[nodiscard]] auto get_col_low_raw() const -> std::span<const double>
  {
    // Single source of truth: prefer the LI cache when populated.
    // Mirrors `get_col_sol_raw`'s pattern — under compress / rebuild
    // the cache is populated post-solve via
    // `SolverBackend::fill_col_lower(span)`, so subsequent reads
    // never call `backend().col_lower()` and therefore never force
    // the CPLEX/MindOpt/Gurobi backend to allocate a
    // `numcols`-sized scratch vector `m_collb_`.  Under `off` mode
    // the cache stays empty and reads route to the live backend.
    if (m_write_capture_ != nullptr && !m_capture_col_low_.empty()) {
      return m_capture_col_low_;
    }
    if (const auto sp = m_cache_.col_low(); !sp.empty()) {
      return sp;
    }
    // A braced {ptr, count} return narrows the signed get_numcols() (int32) to
    // span's unsigned size_type; the explicit span ctor is required.
    // `backend()` first: it may reconstruct a released backend, and
    // only then is the count current (function-argument order is
    // unspecified).
    const double* const data = backend().col_lower();
    // NOLINTNEXTLINE(modernize-return-braced-init-list)
    return std::span(data, get_numcols());
  }

  /**
   * @brief Gets raw upper bounds for all variable columns (LP units).
   * @return Span view of raw column upper bounds
   */
  [[nodiscard]] auto get_col_upp_raw() const -> std::span<const double>
  {
    // Mirrors `get_col_low_raw`'s LI-cache-first pattern.
    if (m_write_capture_ != nullptr && !m_capture_col_upp_.empty()) {
      return m_capture_col_upp_;
    }
    if (const auto sp = m_cache_.col_upp(); !sp.empty()) {
      return sp;
    }
    // A braced {ptr, count} return narrows the signed get_numcols() (int32) to
    // span's unsigned size_type; the explicit span ctor is required.
    // `backend()` first: it may reconstruct a released backend, and
    // only then is the count current (function-argument order is
    // unspecified).
    const double* const data = backend().col_upper();
    // NOLINTNEXTLINE(modernize-return-braced-init-list)
    return std::span(data, get_numcols());
  }

  // ── Column bound getters (physical: descaled) ──

  /**
   * @brief Gets physical lower bounds for all variable columns.
   *
   * Returns a zero-copy lazy view: each access computes
   * `LP_bound × col_scale` on the fly.  When col_scales are empty,
   * returns raw values unchanged.
   * @return ScaledView over solver column lower bounds
   */
  // NOLINTNEXTLINE(bugprone-exception-escape)
  [[nodiscard]] ScaledView get_col_low() const noexcept
  {
    if (m_write_capture_ != nullptr && !m_capture_col_low_.empty()) {
      return {m_capture_col_low_.data(),
              static_cast<Index>(m_capture_col_low_.size()),
              m_scaling_.col_scales->data(),
              m_scaling_.col_scales->size(),
              ScaledView::Op::multiply};
    }
    // `backend()` before the count: it may reconstruct a released
    // backend, after which the count is current.
    const double* const data = backend().col_lower();
    const auto n = get_numcols();
    return {data,
            n,
            m_scaling_.col_scales->data(),
            m_scaling_.col_scales->size(),
            ScaledView::Op::multiply};
  }

  /**
   * @brief Gets physical upper bounds for all variable columns.
   *
   * Returns a zero-copy lazy view: each access computes
   * `LP_bound × col_scale` on the fly.
   * @return ScaledView over solver column upper bounds
   */
  // NOLINTNEXTLINE(bugprone-exception-escape)
  [[nodiscard]] ScaledView get_col_upp() const noexcept
  {
    if (m_write_capture_ != nullptr && !m_capture_col_upp_.empty()) {
      return {m_capture_col_upp_.data(),
              static_cast<Index>(m_capture_col_upp_.size()),
              m_scaling_.col_scales->data(),
              m_scaling_.col_scales->size(),
              ScaledView::Op::multiply};
    }
    // `backend()` before the count: it may reconstruct a released
    // backend, after which the count is current.
    const double* const data = backend().col_upper();
    const auto n = get_numcols();
    return {data,
            n,
            m_scaling_.col_scales->data(),
            m_scaling_.col_scales->size(),
            ScaledView::Op::multiply};
  }

  /**
   * @brief Gets raw LP solution values (no descaling).
   *
   * Returns solver values as-is, in LP units.  Use this for SDDP
   * state propagation, cut generation, and any internal LP algebra
   * that operates in scaled coordinates.
   * @return Span view of raw LP solution values
   */
  [[nodiscard]] auto get_col_sol_raw() const -> std::span<const double>
  {
    // Prefer the LI-side cache when populated.  Population happens
    // post-solve via `populate_solution_cache_post_solve` for
    // `compress`/`snapshot`/`rebuild` modes — under
    // `LowMemoryMode::off` (I6 invariant) the cache stays empty
    // and reads route directly to the live backend, since the
    // backend never goes away under off and a parallel LI cache
    // would be pure waste.  The fallback `backend()` call also
    // covers pathological cases: pre-solve reads, post-mutation
    // (cache dropped by `invalidate_cached_optimal_on_mutation`),
    // and post-`drop_cached_primal_only` paths.  Under compress/
    // snapshot, `backend()` transparently triggers
    // `ensure_backend()` to reconstruct from the saved snapshot.
    if (const auto sp = m_cache_.col_sol(); !sp.empty()) {
      return sp;
    }
    return {backend().col_solution(), static_cast<size_t>(get_numcols())};
  }

  /**
   * @brief Gets physical solution values (LP × col_scale).
   *
   * Returns a zero-copy lazy view: each access computes
   * `LP_value × col_scale` on the fly.  When col_scales are empty,
   * returns raw values unchanged.
   *
   * When the last solve converged to optimality (`is_optimal()` true),
   * the returned view additionally clamps each element to the column's
   * physical bound box `[col_low[i], col_upp[i]]`.  The clamp is
   * applied *after* descaling so no further scale multiplication can
   * re-introduce the bound violation.  This scrubs solver-tolerance
   * noise that would otherwise propagate into subsequent phases as
   * `set_col_low_raw(dep, sol+eps) = set_col_upp_raw(dep, sol+eps)`
   * and make the next-phase LP trivially infeasible.  Callers that
   * need the *exact* solver output (e.g. Chinneck IIS on an elastic
   * clone where relaxed bounds would falsely "fix" the value) use
   * `get_col_sol_raw()`.
   *
   * Precondition: backend must be live.  Callers under low-memory
   * modes should invoke `ensure_backend()` first if reading after a
   * release.
   * @return ScaledView over solver solution memory
   */
  // NOLINTNEXTLINE(bugprone-exception-escape)
  [[nodiscard]] ScaledView get_col_sol() const noexcept
  {
    const auto n = get_numcols();
    // Same single-source-of-truth gating as `get_col_sol_raw` —
    // see that site for the rationale.  LI cache is populated
    // eagerly post-solve and is preferred when non-empty.
    const auto cached_sol = m_cache_.col_sol();
    const bool prefer_cache = !cached_sol.empty();
    const double* data =
        prefer_cache ? cached_sol.data() : backend().col_solution();
    // Skip the clamp when the last solve wasn't optimal — solver
    // values may then be arbitrary and clamping is misleading.
    if (!m_cache_.is_optimal()) {
      return {data,
              n,
              m_scaling_.col_scales->data(),
              m_scaling_.col_scales->size(),
              ScaledView::Op::multiply};
    }
    // Source the col-bound vectors from the LI cache when populated
    // (compress / rebuild post-solve path) and only fall through to
    // `backend().col_lower() / col_upper()` when the cache is empty.
    // The cache hit lets us serve a clamped view even after
    // `release_backend()` and avoids forcing the
    // CPLEX/MindOpt/Gurobi backend to allocate `m_collb_` / `m_colub_`
    // on every read under compress.  Under `off` the cache stays
    // empty and the live-backend pointer-getters serve directly.
    const auto cached_low = m_cache_.col_low();
    const auto cached_upp = m_cache_.col_upp();
    if (!cached_low.empty() && !cached_upp.empty()) {
      // Sizes invariantly equal `n` here: the cache populator sized
      // each buffer to `numcols` and `is_optimal` (already gated above)
      // is cleared by `invalidate_cached_optimal_on_mutation()` on any
      // structural mutation, so reaching this branch means no add_col
      // has run since the post-solve snapshot.
      return {data,
              n,
              m_scaling_.col_scales->data(),
              m_scaling_.col_scales->size(),
              cached_low.data(),
              n,
              cached_upp.data(),
              n,
              ScaledView::Op::multiply};
    }
    if (m_backend_released_) {
      // No live backend, no cache — degraded path: return unclamped.
      return {data,
              n,
              m_scaling_.col_scales->data(),
              m_scaling_.col_scales->size(),
              ScaledView::Op::multiply};
    }
    return {data,
            n,
            m_scaling_.col_scales->data(),
            m_scaling_.col_scales->size(),
            backend().col_lower(),
            n,
            backend().col_upper(),
            n,
            ScaledView::Op::multiply};
  }

  /**
   * @brief Gets raw LP reduced costs (no descaling).
   * @return Span view of raw LP reduced costs
   */
  [[nodiscard]] auto get_col_cost_raw() const -> std::span<const double>
  {
    // Bailed dual recovery: no reduced costs exist for the preserved
    // MIP primal — empty view (see `duals_unavailable()`).
    if (m_duals_unavailable_ || m_solution_refused_) {
      return {};
    }
    // Single source of truth: prefer the LI cache when populated.
    // See `get_col_sol_raw` for the design rationale.
    if (const auto sp = m_cache_.col_cost(); !sp.empty()) {
      return sp;
    }
    const std::span<const double> live {backend().reduced_cost(),
                                        static_cast<size_t>(get_numcols())};
    if (!accept_live_duals(SolutionPart::reduced_cost, live)) {
      return {};
    }
    return live;
  }

  /**
   * @brief Gets LP-space reduced costs scaled by `scale_objective / col_scale`.
   *
   * **Important**: despite the historical name, this does NOT return
   * truly physical reduced costs in $/[physical-unit]/hour.  The result
   * is `rc_LP × scale_objective / col_scale`, which unscales:
   *   - the global `scale_objective` divisor;
   *   - the per-column `col_scale` (user `variable_scales` and
   *     equilibration adjustments).
   *
   * It does NOT unscale the per-(scenario, stage, block) `cost_factor
   * = probability × discount × duration` that's folded into the LP cost
   * coefficients via `CostHelper::block_ecost / stage_ecost`.  Callers
   * who need reduced costs in physical $/[unit]/hour must additionally
   * divide by `CostHelper::cost_factor(scenario, stage[, block])` for
   * the column's context.
   *
   * `OutputContext::add_col_cost` already applies the inverse factor
   * to deliver truly physical reduced costs to the user-facing output
   * stream; SDDP cut math intentionally consumes the LP-folded value
   * here and relies on cancellation in the destination master LP.
   *
   * Precondition: backend must be live.
   * @return Zero-copy lazy view per element (LP-space rc, cost_factor-folded).
   */
  // NOLINTNEXTLINE(bugprone-exception-escape)
  [[nodiscard]] ScaledView get_col_cost() const noexcept
  {
    // Bailed dual recovery: no reduced costs exist for the preserved
    // MIP primal — empty view (see `duals_unavailable()`).
    if (m_duals_unavailable_ || m_solution_refused_) {
      return {};
    }
    const auto n = get_numcols();
    // Single source of truth: prefer the LI cache when populated.
    // See `get_col_sol_raw` for the design rationale.
    if (const auto sp = m_cache_.col_cost(); !sp.empty()) {
      return {sp.data(),
              n,
              m_scaling_.col_scales->data(),
              m_scaling_.col_scales->size(),
              ScaledView::Op::divide,
              m_scale_objective_};
    }
    const double* const live = backend().reduced_cost();
    if (!accept_live_duals(SolutionPart::reduced_cost,
                           {live, static_cast<size_t>(n)}))
    {
      return {};
    }
    return {live,
            n,
            m_scaling_.col_scales->data(),
            m_scaling_.col_scales->size(),
            ScaledView::Op::divide,
            m_scale_objective_};
  }

  /**
   * @brief Gets the physical-to-LP scale factor for a single column.
   *
   * physical_value = LP_value × scale.  A scale of 1.0 means no scaling
   * (LP variable == physical value).  Scale factors are populated during
   * load_flat() from FlatLinearProblem::col_scales.
   *
   * @param index Column index
   * @return Scale factor (1.0 if col_scales is empty or not populated)
   */
  [[nodiscard]] double get_col_scale(ColIndex index) const noexcept
  {
    if (static_cast<size_t>(index) < m_scaling_.col_scales->size()) {
      return (*m_scaling_.col_scales)[index];
    }
    return 1.0;
  }

  /**
   * @brief Sets the physical-to-LP scale factor for a single column.
   *
   * Use this for columns added dynamically (via add_col) that need a
   * non-unit scale.  Grows the internal scale vector as needed.
   *
   * @param index Column index
   * @param scale Physical-to-LP scale factor (physical = LP × scale)
   */
  void set_col_scale(ColIndex index, double scale)
  {
    if (m_share_cell_scales_ && m_scaling_.col_scales
        && static_cast<size_t>(index) < m_scaling_.col_scales->size()
        && std::bit_cast<std::uint64_t>((*m_scaling_.col_scales)[index])
            == std::bit_cast<std::uint64_t>(scale))
    {
      return;  // already stored: no copy-on-write detach of shared scales
    }
    auto& cs = detach_for_write(m_scaling_.col_scales);
    const auto sz = static_cast<size_t>(index) + 1;
    if (sz > cs.size()) {
      cs.resize(sz, 1.0);
    }
    cs[index] = scale;
  }

  /**
   * @brief Gets all column scale factors.
   * @return Const reference to the column scale vector (empty if not
   * populated)
   */
  [[nodiscard]] const auto& get_col_scales() const noexcept
  {
    return *m_scaling_.col_scales;
  }

  /// Objective time-basis of a column (Power / Energy / Raw), used by
  /// `OutputContext` to pick the inverse cost-factor family for the
  /// column's reduced-cost readback.  Out-of-range (post-flatten) indices
  /// default to `Power`.  Populated from
  /// `FlatLinearProblem::col_cost_scale_types` at `load_flat`.
  [[nodiscard]] ConstraintScaleType col_cost_scale_type_at(
      ColIndex index) const noexcept
  {
    return cost_scale_type_at(*m_scaling_.col_cost_scale_types, index);
  }

  /// Whole-vector view of per-column objective time-basis.  Empty when not
  /// populated (bare LinearInterface / unflattened LP).
  [[nodiscard]] std::span<const ConstraintScaleType> col_cost_scale_types()
      const noexcept
  {
    return *m_scaling_.col_cost_scale_types;
  }

  /**
   * @brief Gets the row equilibration scale factor for a single row.
   *
   * Row equilibration divides each row by s = max|coeff|, so the LP dual
   * is π_LP = s × π_phys.  get_row_scale() returns s.
   *
   * @param index Row index
   * @return Scale factor (1.0 if row_scales is empty or not populated)
   */
  [[nodiscard]] double get_row_scale(RowIndex index) const noexcept
  {
    if (static_cast<size_t>(index) < m_scaling_.row_scales->size()) {
      return (*m_scaling_.row_scales)[index];
    }
    return 1.0;
  }

  /**
   * @brief Sets the row scale factor for a single row.
   *
   * Use this for rows added dynamically (via add_row) that need a
   * non-unit scale.  Grows the internal scale vector as needed.
   *
   * @param index Row index
   * @param scale Row scale factor (physical_rhs = LP_rhs × scale)
   */
  void set_row_scale(RowIndex index, double scale)
  {
    if (m_share_cell_scales_ && m_scaling_.row_scales
        && static_cast<size_t>(index) < m_scaling_.row_scales->size()
        && std::bit_cast<std::uint64_t>((*m_scaling_.row_scales)[index])
            == std::bit_cast<std::uint64_t>(scale))
    {
      return;  // already stored: no copy-on-write detach of shared scales
    }
    auto& rs = detach_for_write(m_scaling_.row_scales);
    const auto sz = static_cast<size_t>(index) + 1;
    if (sz > rs.size()) {
      rs.resize(sz, 1.0);
    }
    rs[index] = scale;
  }

  /**
   * @brief Gets all row equilibration scale factors.
   * @return Const reference to the row scale vector (empty if not populated)
   */
  [[nodiscard]] const auto& get_row_scales() const noexcept
  {
    return *m_scaling_.row_scales;
  }

  /// Objective time-basis of a row (Power / Energy / Raw), used by
  /// `OutputContext` to pick the inverse cost-factor family for the row's
  /// dual readback.  Out-of-range (post-flatten / cut) indices default to
  /// `Power`.  Populated from `FlatLinearProblem::row_cost_scale_types`.
  [[nodiscard]] ConstraintScaleType row_cost_scale_type_at(
      RowIndex index) const noexcept
  {
    return cost_scale_type_at(*m_scaling_.row_cost_scale_types, index);
  }

  /// Whole-vector view of per-row objective time-basis.  Empty when not
  /// populated (bare LinearInterface / unflattened LP).
  [[nodiscard]] std::span<const ConstraintScaleType> row_cost_scale_types()
      const noexcept
  {
    return *m_scaling_.row_cost_scale_types;
  }

  /// Equilibration method in effect for this LP (selected by
  /// `opts.equilibration_method` at `flatten()` time, persisted across
  /// `load_flat`).  Used by `add_row` / `add_rows` to keep applying
  /// per-row scaling to post-build cuts.  `none` when equilibration
  /// was disabled at build time — in that case `add_row` leaves new
  /// rows alone, preserving the historical behaviour.
  [[nodiscard]] constexpr LpEquilibrationMethod equilibration_method()
      const noexcept
  {
    return m_scaling_.equilibration_method;
  }

  /// Override the equilibration method recorded for this LP.  Normally
  /// set by `load_flat` from `FlatLinearProblem::equilibration_method`;
  /// this setter exists for unit tests that build an LP directly via
  /// `add_col` / `add_row` (no flatten pass) and still want to exercise
  /// the `add_equilibrated_row` path.
  void set_equilibration_method(LpEquilibrationMethod method) noexcept
  {
    m_scaling_.equilibration_method = method;
  }

  /// Whether the default `SolverScaling::auto_equilibrated` may turn the
  /// solver's own scaling off on this LP (solver_scaling_policy.hpp).
  /// Set by `SystemLP` from the planning method: true only for
  /// `monolithic` (SDDP / cascade phase LPs are not fully equilibrated:
  /// cut rows, `pin_scale` rows).  Default false, so an LP built outside
  /// `SystemLP` keeps the solver's scaling.  Copied to clones.
  void set_solver_scaling_skip_allowed(bool allowed) noexcept
  {
    m_solver_scaling_skip_allowed_ = allowed;
  }

  [[nodiscard]] constexpr bool solver_scaling_skip_allowed() const noexcept
  {
    return m_solver_scaling_skip_allowed_;
  }

  /// True when the LP holds rows added after the structural build
  /// (recorded cuts, or rows past `base_numrows()`): SDDP / boundary cuts
  /// are not equilibrated by design, so the auto scaling keeps the
  /// solver's own scaling.
  [[nodiscard]] bool has_post_build_rows() const;

  /// `LpMatrixOptions::pin_logic_rows` recorded for this LP (set by
  /// `load_flat`): while true, `add_row` / `add_rows` keep
  /// `SparseRow::pin_scale` rows at row factor 1.
  [[nodiscard]] constexpr bool pin_logic_rows() const noexcept
  {
    return m_scaling_.pin_logic_rows;
  }

  /// Override `pin_logic_rows` (unit tests that build an LP directly).
  void set_pin_logic_rows(bool pin) noexcept
  {
    m_scaling_.pin_logic_rows = pin;
  }

  /// `LpMatrixOptions::drop_tiny_cut_coeffs` recorded for this LP (set by
  /// `load_flat`): while true, `add_row` / `add_rows` drop a cut row's
  /// non-pivot coefficient whose LP magnitude is below
  /// `validation_options().effective_coeff_warn_min()`, relaxing the row
  /// by `|a| · max(|lb|, |ub|)` of the column so it stays valid.
  [[nodiscard]] constexpr bool drop_tiny_cut_coeffs() const noexcept
  {
    return m_scaling_.drop_tiny_cut_coeffs;
  }

  /// Override `drop_tiny_cut_coeffs` (unit tests that build an LP
  /// directly).
  void set_drop_tiny_cut_coeffs(bool drop) noexcept
  {
    m_scaling_.drop_tiny_cut_coeffs = drop;
  }

  /// `LpMatrixOptions::cut_coeff_raw_rel_eps` recorded for this LP (set
  /// by `load_flat`): the LP-raw relative floor of `filter_cut_row`.
  [[nodiscard]] constexpr double cut_coeff_raw_rel_eps() const noexcept
  {
    return m_scaling_.cut_coeff_raw_rel_eps;
  }

  /// Override `cut_coeff_raw_rel_eps` (0 = off; unit tests, or an LP
  /// built without `load_flat`).
  void set_cut_coeff_raw_rel_eps(double eps) noexcept
  {
    m_scaling_.cut_coeff_raw_rel_eps = eps;
  }

  /**
   * @brief Gets the global objective scaling factor.
   *
   * obj_physical = obj_LP × scale_objective.
   * Set during load_flat() from FlatLinearProblem::scale_objective.
   * @return The objective scale factor (1.0 if not set)
   */
  [[nodiscard]] constexpr double scale_objective() const noexcept
  {
    return m_scale_objective_;
  }

  /**
   * @brief The effective SolverOptions applied to the backend on the
   *        last `initial_solve` / `resolve`.
   *
   * Includes backend-optimal defaults, user overlays, and the
   * scale_objective fold applied to the reduced-cost optimality
   * tolerance (`optimal_eps`).  Primarily for diagnostics / tests.
   */
  [[nodiscard]] constexpr const SolverOptions& last_solver_options()
      const noexcept
  {
    return m_last_solver_options_;
  }

  /// `SolverOptions::fallback_attempt` of the last option bundle the last
  /// `initial_solve` / `resolve` applied: 0 when the first attempt was the
  /// last one, k after the k-th algorithm-fallback retry.  Diagnostics /
  /// tests.
  [[nodiscard]] constexpr int last_fallback_attempt() const noexcept
  {
    return m_last_fallback_attempt_;
  }

  /// `SolverBackend::param_stats` of the live backend (zeros when the
  /// backend is released).  Diagnostics / tests: how often a solve
  /// actually wrote solver parameters.
  [[nodiscard]] SolverBackend::ParamStats solver_param_stats() const noexcept
  {
    return (m_backend_ != nullptr && !m_backend_released_)
        ? m_backend_->param_stats()
        : SolverBackend::ParamStats {};
  }

  /// `SolverBackend::native_int_param` of the live backend (nullopt when
  /// released).  Diagnostics / tests: read back a solver parameter.
  [[nodiscard]] std::optional<int> solver_int_param(std::string_view name) const
  {
    if (m_backend_ == nullptr || m_backend_released_) {
      return std::nullopt;
    }
    return m_backend_->native_int_param(name);
  }

  /// `SolverBackend::raw_status` of the live backend: the solver-native
  /// termination code and name of the last solve (e.g. cuOpt
  /// {6, "numerical error"}); {-1, "n/a"} when the backend is released or
  /// does not report one.  For messages that must name the real outcome.
  [[nodiscard]] std::pair<int, std::string> raw_solver_status() const
  {
    if (m_backend_ == nullptr || m_backend_released_) {
      return {-1, "n/a"};
    }
    return m_backend_->raw_status();
  }

  /// `SolverBackend::solution_quality` of the live backend: measured
  /// residuals of the point the last LP solve returned; nullopt when the
  /// backend is released, reports none, or holds no point.
  [[nodiscard]] std::optional<SolutionQuality> solution_quality() const
  {
    if (m_backend_ == nullptr || m_backend_released_) {
      return std::nullopt;
    }
    return m_backend_->solution_quality();
  }

  /// VariableScaleMap moved from FlatLinearProblem during load_flat().
  [[nodiscard]] const VariableScaleMap& variable_scale_map() const noexcept
  {
    return *m_scaling_.variable_scale_map;
  }

  /** @brief Lazily compute vertex duals via crossover if the backend
   *  lacks them (barrier without crossover).  No-op when has_duals()
   *  is already true (simplex, or barrier with crossover).
   */
  void ensure_duals();

  /**
   * @brief Gets raw solver dual values (no descaling).
   *
   * Returns solver duals as-is.  Use this for internal LP algebra
   * that operates in solver coordinates (e.g. cut coefficient
   * computation where row equilibration is accounted for separately).
   * @return Span view of raw solver dual values
   */
  [[nodiscard]] auto get_row_dual_raw() -> std::span<const double>
  {
    // A bailed dual-recovery pass preserved the MIP primal but has NO
    // duals for it — return empty (the emitters treat an empty span as
    // "not available") rather than the backend's MIP dual scratch.
    if (m_duals_unavailable_ || m_solution_refused_) {
      return {};
    }
    // Single source of truth: prefer the LI cache when populated.
    // The cached duals were already crossed-over at the time of
    // solve so no further crossover is needed.
    if (const auto sp = m_cache_.row_dual(); !sp.empty()) {
      return sp;
    }
    ensure_duals();
    // `ensure_duals` is a no-op when the backend is released /
    // null — there are simply no duals to ensure (see the function
    // comment for the full taxonomy).  In that case the live-
    // backend `row_price()` fallback below is not safe.  Return an
    // empty span; the documented caller
    // (`SceneCutStore::update_duals`) already guards
    // `row_idx < duals.size()` and leaves `cut.dual` at the prior
    // value, which is the correct semantics.
    if (m_backend_released_ || m_backend_ == nullptr) {
      return {};
    }
    const std::span<const double> live {backend().row_price(),
                                        static_cast<size_t>(get_numrows())};
    if (!accept_live_duals(SolutionPart::row_dual, live)) {
      return {};
    }
    return live;
  }

  /**
   * @brief Gets LP-space dual values, scaled by `scale_objective / row_scale`.
   *
   * **Important**: despite the historical name, this does NOT return
   * truly physical shadow prices in $/[physical-unit]/hour.  The result
   * is `raw_dual × scale_objective / composite_row_scale`, which
   * unscales:
   *   - the global `scale_objective` divisor applied at flatten;
   *   - row-max equilibration (`max|coeff|`);
   *   - any explicit `SparseRow::scale` (used for column-side
   *     neutralization, e.g. cancelling a state-variable column's
   *     `var_scale`).
   *
   * It does NOT unscale the per-(scenario, stage, block) `cost_factor
   * = probability × discount × duration` that's folded into the LP cost
   * coefficients via `CostHelper::block_ecost / stage_ecost`.  Callers
   * who need shadow prices in physical $/[unit]/hour must additionally
   * divide by `CostHelper::cost_factor(scenario, stage[, block])`.
   *
   * Two production paths already do this:
   *   - `OutputContext::add_row_dual` (block-level rows): multiplies by
   *     `block_icost_factors() = 1 / cost_factor(s, t, b)`.
   *   - `OutputContext::add_row_dual` (stage-level rows): multiplies by
   *     `scenario_stage_icost_factors() = 1 / cost_factor(s, t)`.
   *
   * Internal SDDP cut math intentionally consumes the LP-folded value
   * here: the cut's RHS and coefficients are *uniformly* folded, so the
   * cut bounds the folded value function of the destination master LP —
   * no unit cancellation is required
   * (`docs/formulation/sddp-cut-validity.md` §2).  See
   * `benders_cut.cpp` for the cut convention.
   *
   * Precondition: backend must be live.
   * @return Zero-copy lazy view per element (LP-space dual,
   *         cost_factor-folded).
   */
  [[nodiscard]] ScaledView get_row_dual()
  {
    // Bailed dual recovery: no duals exist for the preserved MIP
    // primal — empty view (see `duals_unavailable()`).
    if (m_duals_unavailable_ || m_solution_refused_) {
      return {};
    }
    const auto n = get_numrows();
    // Single source of truth: prefer the LI cache when populated.
    if (const auto sp = m_cache_.row_dual(); !sp.empty()) {
      return {sp.data(),
              n,
              m_scaling_.row_scales->data(),
              m_scaling_.row_scales->size(),
              ScaledView::Op::divide,
              m_scale_objective_};
    }
    ensure_duals();
    // Same degraded path as `get_row_dual_raw`: `ensure_duals` is
    // a no-op when no duals exist to ensure (released backend /
    // empty cache).  Return a default-constructed empty view
    // rather than dereferencing `backend()` here.  Callers that
    // need duals on a released cell must invoke `ensure_backend()`
    // first.
    if (m_backend_released_ || m_backend_ == nullptr) {
      return {};
    }
    const double* const live = backend().row_price();
    if (!accept_live_duals(SolutionPart::row_dual,
                           {live, static_cast<size_t>(n)}))
    {
      return {};
    }
    return {live,
            n,
            m_scaling_.row_scales->data(),
            m_scaling_.row_scales->size(),
            ScaledView::Op::divide,
            m_scale_objective_};
  }

  void set_col_sol(std::span<const double> sol);
  void set_row_dual(std::span<const double> dual);

  /// Capture the current simplex basis (column + row statuses), or
  /// `std::nullopt` when the live backend has none — no simplex/crossover
  /// solve has produced one (a bare interior point), the backend is
  /// basis-less, or the backend has been released (a snapshot cannot
  /// reconstruct a basis).  Delegates to `SolverBackend::get_basis`.
  ///
  /// Status-only, so no scaling is involved (a variable being basic is
  /// scale-invariant) — unlike `get_col_sol`, this is a verbatim pass-through.
  [[nodiscard]] std::optional<Basis> get_basis() const;

  /// Install `basis` as an advanced (dual/primal simplex) start for the next
  /// `resolve`.  The basis may have been captured from a *related* LP (the
  /// SDDP case: cuts appended rows since capture); this reconciles it to the
  /// current dimensions via `reconcile_basis` (appended rows → basic slack,
  /// appended cols → nonbasic at lower, surplus → truncated) before handing
  /// an exact-sized basis to the backend.  Combine with
  /// `SolverOptions::advanced_basis = true` and `algorithm = LPAlgo::dual`.
  /// Returns `false` if the backend cannot accept a basis (a benign skip).
  bool set_basis(Basis basis);

  /// Drop the basis resident on the live backend so the next `resolve`
  /// starts cold (`SolverBackend::clear_basis`).  No-op when the backend
  /// has been released (a snapshot holds no basis).
  void clear_basis();

  /// Inject a starting integer (MIP-start / warm incumbent) solution into the
  /// backend.  `col_values` is a dense RAW-space vector (size `get_numcols()`)
  /// — build it from `get_col_sol_raw()`, never the descaled `get_col_sol()`.
  /// Delegates to `SolverBackend::set_mip_start`; returns the backend's accept
  /// flag (`false` on LP-only / unsupporting backends — a benign skip).
  [[nodiscard]] bool set_mip_start(std::span<const double> col_values,
                                   MipStartEffort effort);

  /// Diagnose the current problem's infeasibility, returning conflicting
  /// constraint labels (a minimal infeasible subsystem) or `std::nullopt` when
  /// the backend cannot diagnose.  Delegates to
  /// `SolverBackend::diagnose_infeasibility`.
  [[nodiscard]] std::optional<std::vector<std::string>> diagnose_infeasibility(
      int max_items = 50);

  void set_log_file(std::string_view plog_file);
  [[nodiscard]] constexpr const auto& get_log_file() const
  {
    return m_log_file_;
  }

  void set_prob_name(const std::string& pname);
  [[nodiscard]] std::string get_prob_name() const;

  /// Set a human-readable log tag (e.g. "SDDP Forward [i0 s1 p2]") that
  /// prefixes solver warnings emitted by `initial_solve()` / `resolve()`.
  /// When empty, warnings fall back to `get_prob_name()`.  Callers are
  /// expected to set this before each solve so fallback messages carry
  /// the same context as the surrounding SDDP/monolithic info logs.
  ///
  /// Takes the tag by value so `set_log_tag(sddp_log(...))` (which
  /// returns the lightweight `SDDPLogTag` aggregate with an implicit
  /// `operator std::string()`) materialises the string ONCE and moves
  /// it into `m_log_tag_` — the previous `string_view` signature
  /// forced callers to wrap as `std::string(sddp_log(...))` and then
  /// `assign(string_view)` re-allocated, totalling 2 allocs + 1 free
  /// per call.  Now: 1 alloc (in `operator std::string`) + 1 move
  /// (zero-alloc when the SBO buffer matches).  `std::format(...)`
  /// callers and string-literal callers (via `const char*` → `string`
  /// implicit ctor) keep working unchanged.
  void set_log_tag(std::string tag) noexcept { m_log_tag_ = std::move(tag); }

  [[nodiscard]] constexpr const std::string& get_log_tag() const noexcept
  {
    return m_log_tag_;
  }

  /**
   * @brief Sets the LabelMaker used to generate and gate LP col/row labels.
   *
   * The LabelMaker carries the `LpNamesLevel` that controls which labels
   * are produced for `add_col()` / `add_row()` and whether duplicate names
   * are treated as errors.  It is normally installed automatically by
   * `load_flat()` (which copies it from `FlatLinearProblem::label_maker`)
   * but can also be set explicitly via this setter for tests or specialized
   * callers.
   *
   * @param lm The LabelMaker to use (stored by value)
   */
  void set_label_maker(LabelMaker lm) noexcept { m_label_maker_ = lm; }

  /// Attach the run-lifetime async metadata store and this cell's spill key.
  /// Set by `create_linear_interface` after it spills (and drops) this LP's
  /// label metadata; `generate_labels_from_maps` reloads from the store (on
  /// demand, cached) when the live label vectors are empty.  Non-owning.
  void set_name_store(LpNameSpillStore* store, std::string key) noexcept
  {
    m_labels_.name_store = store;
    m_labels_.spill_key = std::move(key);
  }

  /// Attach the cross-cell snapshot dedup registry and this cell's key
  /// (see `FlatLpDedupRegistry`).  Must precede the first compression
  /// (note `defer_initial_load` compresses under `compress`); later calls
  /// only affect cells not yet compressed.  `is_snapshot_deduplicated()`
  /// reports whether the stored snapshot actually uses a shared base.
  void set_snapshot_dedup(std::shared_ptr<FlatLpDedupRegistry> registry,
                          std::string key) noexcept
  {
    m_snapshot_holder_.set_dedup(std::move(registry), std::move(key));
  }

  /// Store an XXH3-64 integrity checksum in the compressed snapshot
  /// (`sddp_options.memory_checksum`, default on).  Like the dedup it
  /// must precede the first compression.
  void set_memory_checksum(bool enable) noexcept
  {
    m_snapshot_holder_.set_checksum(enable);
  }
  [[nodiscard]] bool memory_checksum() const noexcept
  {
    return m_snapshot_holder_.checksum();
  }

  /// Cell label used in snapshot decompression errors.
  void set_snapshot_label(std::string label) noexcept
  {
    m_snapshot_holder_.set_label(std::move(label));
  }

  /// @brief Returns the LabelMaker driving label generation for add_col/row.
  [[nodiscard]] constexpr const LabelMaker& label_maker() const noexcept
  {
    return m_label_maker_;
  }

  /// @name Name-to-index maps (col: level >= 0, row: level >= 1)
  /// @{
  //
  // `col_name_map_t` / `row_name_map_t` are now declared at namespace
  // scope in `lp_label_store.hpp` (unqualified uses below resolve to
  // them via that include).

  [[nodiscard]] const row_name_map_t& row_name_map() const noexcept
  {
    return *m_labels_.row_names;
  }

  [[nodiscard]] const col_name_map_t& col_name_map() const noexcept
  {
    return *m_labels_.col_names;
  }

  /// Column index → name vector (empty string for unnamed columns).
  /// Populated alongside col_name_map when names are enabled.
  [[nodiscard]] const auto& col_index_to_name() const noexcept
  {
    return *m_labels_.col_index_to_name;
  }

  /// Row index → name vector (empty string for unnamed rows).
  /// Populated alongside row_name_map when names are enabled.
  [[nodiscard]] const auto& row_index_to_name() const noexcept
  {
    return *m_labels_.row_index_to_name;
  }
  /// @}

  /// @name LP coefficient statistics (populated by load_flat — or, for a
  ///       deferred low-memory cell, by defer_initial_load — from the
  ///       FlatLinearProblem::stats_* fields, which are computed in
  ///       LinearProblem::flatten when LpMatrixOptions::compute_stats is true).
  /// @{
  [[nodiscard]] constexpr size_t lp_stats_nnz() const noexcept
  {
    return m_stats_.nnz;
  }
  [[nodiscard]] constexpr size_t lp_stats_zeroed() const noexcept
  {
    return m_stats_.zeroed;
  }
  [[nodiscard]] constexpr double lp_stats_max_abs() const noexcept
  {
    return m_stats_.max_abs;
  }
  [[nodiscard]] constexpr double lp_stats_min_abs() const noexcept
  {
    return m_stats_.min_abs;
  }
  [[nodiscard]] constexpr std::optional<ColIndex> lp_stats_max_col()
      const noexcept
  {
    return m_stats_.max_col;
  }
  [[nodiscard]] constexpr std::optional<ColIndex> lp_stats_min_col()
      const noexcept
  {
    return m_stats_.min_col;
  }
  [[nodiscard]] constexpr const std::string& lp_stats_max_col_name()
      const noexcept
  {
    return m_stats_.max_col_name;
  }
  [[nodiscard]] constexpr const std::string& lp_stats_min_col_name()
      const noexcept
  {
    return m_stats_.min_col_name;
  }
  /// Matrix, cost, RHS and bound ranges at flatten, with the names of the
  /// extremes (cut rows not included).
  [[nodiscard]] constexpr const LpRanges& lp_stats_ranges() const noexcept
  {
    return m_stats_.ranges;
  }
  [[nodiscard]] constexpr const auto& lp_row_type_stats() const noexcept
  {
    return m_stats_.row_type_stats;
  }
  /// @}

private:
  /// Shared body of `fix_integers_and_resolve` (@p values empty: pin the
  /// backend's incumbent) and `fix_integers_at_and_resolve`.
  [[nodiscard]] std::expected<FixIntegersOutcome, Error> fix_integers_impl(
      const SolverOptions& opts,
      std::span<const double> values,
      const Basis* warm_basis);

  /// `MipPolishOutcome::no_crossover` of a polish run with @p opts.
  [[nodiscard]] bool polish_skipped_crossover(const SolverOptions& opts) const;

  /// @name Legacy column/row helpers (used internally and by tests)
  /// @{
  [[nodiscard]] ColIndex add_col(const std::string& name);
  [[nodiscard]] ColIndex add_col(const std::string& name,
                                 double collb,
                                 double colub);
  [[nodiscard]] ColIndex add_free_col(const std::string& name);
  [[nodiscard]] RowIndex add_row(const std::string& name,
                                 size_t numberElements,
                                 const std::span<const int>& columns,
                                 const std::span<const double>& elements,
                                 double rowlb,
                                 double rowub);

  /// @}

  void rebuild_row_name_maps();
  void push_names_to_solver() const;

  struct HandlerGuard
  {
    LinearInterface* interface;

    HandlerGuard(HandlerGuard const&) = delete;
    HandlerGuard& operator=(HandlerGuard const&) = delete;
    HandlerGuard(HandlerGuard&&) = delete;
    HandlerGuard& operator=(HandlerGuard&&) = delete;

    constexpr explicit HandlerGuard(LinearInterface& pinterface, int log_level)
        : interface(&pinterface)
    {
      interface->open_log_handler(log_level);
    }

    ~HandlerGuard() { interface->close_log_handler(); }
  };

  /// RAII guard for solver-native file-based logging (set_log_filename API).
  struct LogFileGuard
  {
    LinearInterface* interface;

    LogFileGuard(LogFileGuard const&) = delete;
    LogFileGuard& operator=(LogFileGuard const&) = delete;
    LogFileGuard(LogFileGuard&&) = delete;
    LogFileGuard& operator=(LogFileGuard&&) = delete;

    explicit LogFileGuard(LinearInterface& li,
                          const std::string& filename,
                          int level)
        : interface(&li)
    {
      interface->backend().set_log_filename(filename, level);
    }

    // `backend().clear_log_filename()` delegates to `ensure_backend()`
    // + `SolverBackend::clear_log_filename`; both can theoretically
    // throw on a rebuild/solver-specific failure.  We intentionally
    // keep the implicit-noexcept destructor — a failure here is a
    // programmer bug that should terminate rather than unwind.
    // NOLINTNEXTLINE(bugprone-exception-escape)
    ~LogFileGuard() { interface->backend().clear_log_filename(); }
  };

  void open_log_handler(int log_level);
  void close_log_handler();

  /// Centralized, auto-resurrecting access to the solver backend.
  ///
  /// Every read path that dereferences the backend should funnel through
  /// here so callers don't have to remember `ensure_backend()` /
  /// `SystemLP::ensure_lp_built()` before each access.  Under
  /// `low_memory_mode != off` the backend may be released between
  /// operations (e.g. by the SDDP forward pass after capturing the
  /// solution); this accessor reconstructs it on first access and
  /// returns a live reference.
  ///
  /// The `const` overload uses `const_cast` to invoke the non-const
  /// `ensure_backend()` — standard lazy-init idiom, since rebuilding
  /// cached backend state is a logically-const cache-refill.
  [[nodiscard]] SolverBackend& backend()
  {
    ensure_backend();
    return *m_backend_;
  }
  [[nodiscard]] const SolverBackend& backend() const
  {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
    const_cast<LinearInterface*>(this)->ensure_backend();
    return *m_backend_;
  }

  std::unique_ptr<SolverBackend> m_backend_;
  std::string m_solver_name_ {};  ///< Solver name for backend reconstruction
  std::string m_solver_version_ {};  ///< Cached version for released backends
  /// Backend's declared resource class (see resource_class()).  Set once in
  /// the primary constructor; survives backend release/reconstruct.
  ResourceClass m_resource_class_ {ResourceClass::cpu};

  /// Cached +infinity value queried from the backend whenever it is
  /// live (ctor and `load_flat`).  Used by `infinity()` /
  /// `normalize_bound()` when the backend is released — in particular
  /// by the rebuild callback's flatten pass, which must normalise
  /// DblMax bounds *before* the backend is repopulated.
  double m_cached_infinity_ {DblMax};
  SolverOptions m_last_solver_options_ {};  ///< Options from last solve
  /// See `last_fallback_attempt`.
  int m_last_fallback_attempt_ {0};
  /// True once the current solve's kappa has been read from the backend
  /// (and cached); reset at the start of every solve.  Keeps kappa to
  /// ONE backend query per solve (`query_solve_kappa`).
  bool m_solve_kappa_read_ {false};
  /// See `best_bound` / `accepted_relaxed_tolerance`.
  /// Mutable: a dual refused at its first read drops it.
  mutable std::optional<SolverBound> m_best_bound_ {};
  std::optional<bool> m_relaxed_tolerance_ {};

  /// Read the bound and the tolerance verdict of the solve that just
  /// ended; called before anything else touches the backend.
  void capture_best_bound();

  /// Take over the solution of the solve the backend just ran: snapshot it
  /// into the LI cache (low-memory modes) and refuse it when it holds a
  /// value no solution can have (`solution_check.hpp`).  Checked here: the
  /// objective and the primal, and for an LP the reduced costs and row
  /// duals the snapshot extracted.  Under `LowMemoryMode::off` nothing
  /// extracted those yet: they are checked when first read
  /// (`accept_live_duals`), or here with @p duals_wanted.
  void accept_backend_solution(bool duals_wanted = false);

  /// True when the problem the backend solved is an LP (no live integer
  /// column or SOS2 set, or all of them fixed), so its duals mean something.
  [[nodiscard]] bool backend_solved_lp() const;

  /// Refuse the solution of the last solve: one error line, and from here
  /// on it is not optimal, has no incumbent, no bound and no duals.
  void refuse_solution(SolutionPart part,
                       std::size_t index,
                       double value) const noexcept;

  /// Check @p values once per solve, at their first read from the live
  /// backend; false when they (or the solution before them) are refused.
  [[nodiscard]] bool accept_live_duals(
      SolutionPart part, std::span<const double> values) const noexcept;
  mutable std::size_t m_kappa_queries_ {0};

  /// Read this solve's kappa from the backend once (nothing under
  /// `kappa_mode = off`), cache it and fold it into `max_kappa`.
  void query_solve_kappa();
  /// One backend kappa query honouring the last solve's `kappa_mode`.
  [[nodiscard]] std::optional<double> backend_kappa() const;
  std::string m_log_file_ {};
  std::string m_log_tag_ {};  ///< Context tag prefixed to fallback warnings
  LabelMaker m_label_maker_ {};  ///< Label generator + level gate

  /// Name / label subsystem (name-to-index maps, frozen flatten-time
  /// label metadata, per-instance post-flatten metadata, compressed
  /// backups and string pool).  Extracted into its own value type
  /// (lp_label_store.hpp) as step 3 of decomposing this class.  The COW
  /// / clone semantics are carried verbatim by the aggregate: the
  /// `shared_ptr` maps and frozen metadata are shared across clones via
  /// atomic incref, while `m_labels_.post_flatten_*` are per-instance
  /// value vectors that each clone owns independently.  See the fields'
  /// doc comments in lp_label_store.hpp.
  LpLabelStore m_labels_ {};

  Index m_base_numrows_ {};  ///< Row count before any cuts were added
  /// True once `save_base_numrows()` has fired.  Distinct from
  /// `m_base_numrows_ > 0` because the structural build may legitimately
  /// end at zero rows (e.g. pure column LPs, or tests that call
  /// save_base_numrows before any rows exist).  `add_row` uses this to
  /// decide whether incoming rows are cut-phase (physical + equilibration)
  /// or structural-build-phase (LP-space pass-through).
  bool m_base_numrows_set_ {false};
  /// See `set_solver_scaling_skip_allowed`.
  bool m_solver_scaling_skip_allowed_ {false};

  double m_scale_objective_ {1.0};  ///< Global objective divisor (from flatten)
  /// Number of SOS2 sets pushed to the backend during ``load_flat``.
  /// Captured once at load time from ``FlatLinearProblem::sos2_sets``
  /// and exposed read-only via ``sos2_set_count()`` for issue #504
  /// unit tests.  ``0`` for the vast majority of LPs.
  std::size_t m_sos2_set_count_ {0};

  /// Flattened member columns of the SOS2 sets counted above, captured
  /// at ``load_flat`` from ``FlatLinearProblem::sos2_sets`` and exposed
  /// via ``sos2_member_cols()`` for the fix-integers dual-recovery pass
  /// (SOS members are continuous, so they need an explicit incumbent
  /// pin when the MIP is relaxed for dual recovery).
  std::vector<int> m_sos2_member_cols_;

  /// Columns declared integer at build time (sorted, unique) — see
  /// ``declared_integer_cols()``.  Reset and refilled by ``load_flat``,
  /// extended by ``set_integer``, copied by ``clone``; never shrunk by
  /// relaxation.  Holds `Index` (= ColIndex::value_of(), the flat LP's
  /// `colint` type), so neither side needs a cast.
  std::vector<Index> m_declared_integer_cols_;

  /// Fast-start commitment columns (sorted), captured at ``load_flat``
  /// from ``FlatLinearProblem::fast_start_cols`` — see `fast_start_cols()`.
  std::vector<int> m_fast_start_cols_;

  /// Outcome of the last pricing pass (`solve_pricing_lp` +
  /// `install_pricing_duals` / `set_last_pricing`).
  PricingOutcome m_last_pricing_ {};

  /// True while the LI cache holds pricing duals installed by
  /// `install_pricing_duals` (dropped at the next solve entry point under
  /// `LowMemoryMode::off`, where the cache is otherwise unused).
  bool m_pricing_installed_ {false};

  /// True while the LI cache serves a solution installed by
  /// `install_solution` (dropped at the next solve entry point and on
  /// any structural mutation).
  bool m_solution_installed_ {false};

  /// Latched by a BAILED `fix_integers_and_resolve` (see
  /// `FixIntegersOutcome::bailed` / `duals_unavailable()`): the MIP
  /// primal was preserved but no duals exist for it, so the dual /
  /// reduced-cost getters must return empty views instead of the
  /// backend's MIP dual scratch.  Cleared by
  /// `clear_dual_recovery_bail_state()` at the start of every solve
  /// entry point.
  bool m_duals_unavailable_ {false};

  /// The backend claims a solution that `accept_backend_solution` or a
  /// dual getter refused.  Holds until the next solve is accepted or a
  /// solution is installed.  Mutable (with the two below): the duals are
  /// checked inside const getters.
  mutable bool m_solution_refused_ {false};
  /// The reduced costs / row duals of the last LP were not checked yet.
  mutable bool m_col_cost_unchecked_ {false};
  mutable bool m_row_dual_unchecked_ {false};

  /// Outcome of the last `polish_mip` (reset at every solve entry point).
  MipPolishOutcome m_last_mip_polish_ {};

  /// Resolve `effective.scaling` for one solve (the default
  /// `SolverScaling::auto_equilibrated`, solver_scaling_policy.hpp).
  /// @p user is the caller's scaling before the overlay, @p
  /// backend_default the backend's `optimal_options().scaling`.  Returns
  /// true when the auto mode chose `none` (a fallback retry then resets
  /// it to `automatic`).
  [[nodiscard]] bool resolve_solve_scaling(
      SolverOptions& effective,
      std::optional<SolverScaling> user,
      std::optional<SolverScaling> backend_default) const;

  /// Reset the bail latch above before a new solve supersedes it; also
  /// drops the incumbent primal that the bail republished through the
  /// LI cache under `LowMemoryMode::off` (I6 says off owns no LI cache
  /// — the republish is the one deliberate, bail-scoped exception, and
  /// it must not shadow the next solve's live-backend solution).
  void clear_dual_recovery_bail_state() noexcept
  {
    if (m_duals_unavailable_) {
      if (m_low_memory_mode_ == LowMemoryMode::off) {
        m_cache_.drop_solution_caches();
      }
      m_duals_unavailable_ = false;
    }
    // Pricing duals installed in the LI cache (see
    // `install_pricing_duals`) must not shadow the next solve either.
    if (m_pricing_installed_) {
      if (m_low_memory_mode_ == LowMemoryMode::off) {
        m_cache_.clear_all_solution_vectors();
      }
      m_pricing_installed_ = false;
    }
    // An installed (numerical accept) solution is never the next
    // solve's: drop it in every mode.
    if (m_solution_installed_) {
      m_cache_.clear_all_solution_vectors();
      m_cache_.set_is_optimal(/*v=*/false);
      m_solution_installed_ = false;
    }
  }

  /// Ruiz / equilibration scaling state captured after flatten:
  /// column / row scale vectors, the per-column / per-row objective
  /// time-basis (cost-scale-type) vectors, the variable-scale map, the
  /// equilibration method, and the raw objective constant.  Extracted
  /// into its own value type (lp_scaling.hpp) as step 4 (final) of
  /// decomposing this class.  The `shared_ptr` fields are `mutable` and
  /// COW-shared so shallow clones share via atomic incref; every default
  /// initializer is preserved verbatim.
  ScalingState m_scaling_ {};

  /// Matrix-wide numerical statistics captured after flatten.  Extracted into
  /// its own value type (matrix_stats.hpp) as step 1 of decomposing this class.
  MatrixStats m_stats_ {};

  struct FILEcloser
  {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory,cert-err33-c)
    void operator()(FILE* f) const noexcept { std::fclose(f); }
  };
  using log_file_ptr_t = std::unique_ptr<FILE, FILEcloser>;
  log_file_ptr_t m_log_file_ptr_;

  /// Cache post-solve state and auto-release backend if low_memory is on.
  void cache_and_release();

  // ── Low-memory state ──────────────────────────────────────────────────

  LowMemoryMode m_low_memory_mode_ {LowMemoryMode::off};
  /// Alias the label metadata with the flat LP's `FlatLpMeta` on
  /// `load_flat` (true, default) or deep-copy it (false, the previous
  /// behaviour).  Set from `LpMatrixOptions::share_label_meta`.
  bool m_share_label_meta_ {true};

  /// See `set_share_cell_scales` (`sddp_options.share_cell_scales`).
  bool m_share_cell_scales_ {false};

  /// Membership in `MaterializedCellGauge`: held from a snapshot
  /// reconstruct to the next `release_backend()`.
  MaterializedCellToken m_materialized_ {};

  /// Set by `clone_from_flat(with_replay=true)` after the initial replay
  /// completes.  A throwaway clone is owned by a single chunk task (SDDP
  /// aperture pass) and destroyed at end-of-task; its replay buffer is
  /// never re-applied to any backend.  Mutations on a throwaway clone
  /// (e.g. the dense `update_aperture` bound writes per inner aperture)
  /// therefore don't need to be recorded into `m_replay_`.  Short-
  /// circuiting the per-mutation recording saves ~10⁵ vector pushes per
  /// chunk task on production-size SDDP cases.
  bool m_is_throwaway_clone_ {false};

  /// Set when the structural matrix may no longer match the snapshot
  /// plus the replay record (see `matrix_cache_authoritative`).
  bool m_matrix_cache_stale_ {false};

  /// Active `WriteCaptureScope` sink, or null.
  LpWriteCapture* m_write_capture_ {nullptr};
  /// Column bounds served by the raw getters during a capture (empty =
  /// read the LP as usual).
  std::span<const double> m_capture_col_low_ {};
  std::span<const double> m_capture_col_upp_ {};

  /// Set by a write the replay record does not mirror and `model_view`
  /// cannot either (a bulk cost overwrite); reset when a snapshot is
  /// installed.
  const char* m_model_unmirrored_ {nullptr};  ///< what was not mirrored
  /// Writes the replay record does not keep (costs; one-sided or ranged
  /// row bounds), mirrored for `model_view` only.  Raw LP units.  A
  /// backend rebuild reverts them on the solver too (nothing replays
  /// them), so `reconstruct_backend` clears these maps.
  std::map<ColIndex, double> m_model_obj_overrides_ {};
  std::map<RowIndex, std::pair<std::optional<double>, std::optional<double>>>
      m_model_row_bounds_ {};

  /// Cache-miss counters (see `backend_coeff_reads`).
  mutable std::size_t m_backend_coeff_reads_ {0};
  mutable std::size_t m_backend_row_reads_ {0};

  /// The snapshot's flat LP, decompressed into @p scratch when only the
  /// compressed buffer is held; null when there is none.
  [[nodiscard]] const FlatLinearProblem* model_flat(
      FlatLinearProblem& scratch) const;

  /// Throws `std::logic_error` when a `WriteCaptureScope` is active:
  /// @p what cannot be captured.
  void throw_if_capturing(std::string_view what) const;

  /// Snapshot + codec holder (Phase 2b of the LinearInterface split —
  /// see ``include/gtopt/lp_snapshot_holder.hpp``).  Owns the flat LP
  /// snapshot used by the `compress`/`snapshot` reconstruct path and
  /// the compression codec.
  LpSnapshotHolder m_snapshot_holder_ {};

  /// Invalidate the cached optimality flag and drop the cached
  /// primal/dual/reduced-cost vectors after a structural LP
  /// mutation (add_row / add_col / set_coeff / set_*_bound / etc.).
  /// Defined out-of-line in linear_interface.cpp.
  void invalidate_cached_optimal_on_mutation() noexcept;

  /// Eagerly populate the LI-side primal/dual/reduced-cost cache from
  /// the live backend immediately after a successful solve.  Called
  /// inside `initial_solve` / `resolve` so all downstream readers go
  /// through the LI cache as the single source of truth — plugin
  /// backends no longer maintain a parallel solution cache, and the
  /// behaviour is identical across all `LowMemoryMode` configurations.
  /// Best-effort: any backend exception is swallowed (caller will see
  /// `is_optimal()==false` and treat it as a non-optimal solve).
  void populate_solution_cache_post_solve() noexcept;

  /// Replay-on-reconstruct buffer (Phase 2a of the LinearInterface
  /// split — see
  /// ``include/gtopt/lp_replay_buffer.hpp``).
  ///
  /// Owns the dynamic-cols / dynamic-rows / active-cuts vectors, the
  /// pending-col-bounds map, and the in-replay flag.  Empty under
  /// ``LowMemoryMode::off``; populated and replayed onto the live
  /// backend by ``apply_post_load_replay()`` under
  /// ``compress`` / ``snapshot`` / ``rebuild``.
  LpReplayBuffer m_replay_ {};

  // The name / label subsystem (frozen flatten-time metadata,
  // per-instance post-flatten metadata, compressed backups and string
  // pool) lives in `m_labels_` (declared above; see lp_label_store.hpp).

  /// Eager dedup index for post-flatten metadata (the per-instance
  /// post-flatten additions: α column, Benders cut rows, cascade
  /// elastic constraints).  Each post-flatten `add_col` / `add_row`
  /// consults this map to detect duplicates against any previously
  /// inserted post-flatten entry on this instance.
  std::unordered_map<SparseColLabel, ColIndex, SparseColLabelHash>
      m_post_flatten_col_meta_index_ {};
  std::unordered_map<SparseRowLabel, RowIndex, SparseRowLabelHash>
      m_post_flatten_row_meta_index_ {};

  /// Per-clone-local label metadata for cols/rows added via
  /// `add_col_disposable` / `add_row_disposable` after a shallow
  /// clone.  Empty on the source LP and on freshly-constructed clones;
  /// populated by the elastic-filter slack/fixing-row inserts on the
  /// cloned LP.
  ///
  /// Mirror of the production path: `m_post_clone_*_metas_` is
  /// indexed-by-insertion order (SparseColLabel / SparseRowLabel,
  /// same shape as `m_labels_.col_labels_meta` / `m_labels_.row_labels_meta`),
  /// while `m_post_clone_*_meta_index_` is the dedup hash map (same
  /// role as `m_post_flatten_*_meta_index_`) — duplicate insertions
  /// throw with both indices, just like the production path.
  ///
  /// `generate_labels_from_maps` consults these vectors when a col
  /// or row index is past the end of the shared metadata, so
  /// `write_lp` produces gtopt-formatted labels for disposable cols
  /// identical to what the production path would emit.
  mutable std::vector<std::pair<ColIndex, SparseColLabel>>
      m_post_clone_col_metas_ {};
  mutable std::vector<std::pair<RowIndex, SparseRowLabel>>
      m_post_clone_row_metas_ {};
  mutable std::unordered_map<SparseColLabel, ColIndex, SparseColLabelHash>
      m_post_clone_col_meta_index_ {};
  mutable std::unordered_map<SparseRowLabel, RowIndex, SparseRowLabelHash>
      m_post_clone_row_meta_index_ {};

  /// Whether the backend is currently released.
  bool m_backend_released_ {false};

  /// Lifecycle phase observer (step 2 of the lifecycle plan).
  /// Default-constructed in `Building`; advances through
  /// `Frozen`, `BackendReleased`, `Reconstructed` as the canonical
  /// entry points fire.  Pure observation; the plan's "step 4"
  /// addition of debug-asserted transitions stays deferred —
  /// existing tests bypass the canonical entry points so an
  /// assertion would fire on legitimate paths.
  LiPhase m_phase_ {LiPhase::Building};

  // ── Post-solve cache (valid when backend is released) ──────────────────
  //
  // Phase 1 of the LinearInterface split: the 9 ``m_cached_*_`` and
  // ``m_backend_solution_fresh_`` fields previously declared inline here
  // now live behind ``LpCache``.  See ``include/gtopt/lp_cache.hpp`` for
  // the C1–C8 invariants the cache enforces.

  /// Post-solve cache: objective value, kappa, row/col counts,
  /// optimality flag, primal/dual solution vectors, and the
  /// ``backend_solution_fresh`` gate.  Populated by ``release_backend()``
  /// so downstream readers — ``OutputContext``, Benders cut assembly,
  /// SDDP state propagation — can access the solution after the solver
  /// backend has been dropped, without paying for a re-solve.  Empty
  /// when the backend was never released, never solved to optimum, or
  /// ``m_low_memory_mode_ == LowMemoryMode::off``.
  LpCache m_cache_ {};

  /// Cumulative solver-activity counters (see `solver_stats.hpp`).
  /// Written only by the thread that owns this LP; aggregated across
  /// interfaces on the main thread at end of run.
  SolverStats m_solver_stats_ {};

  /// Optimal top-level solves of this LP only (see `own_optimal_solves`).
  std::size_t m_own_optimal_solves_ {0};

  /// Per-LP build-time validation thresholds.  Defaults installed at
  /// construction (see `LpValidationOptions`); replaced at `load_flat`
  /// time by the matching field in `LpMatrixOptions::validation` once
  /// `SystemLP` plumbs it through, or directly via
  /// `set_validation_options(...)`.
  LpValidationOptions m_validation_options_ {};

  /// Accumulator for incremental validation events.  Hooked into every
  /// `add_col` / `add_row` / `set_*` write path; emits one
  /// `spdlog::warn` per offending value (capped per kind), and is
  /// available for end-of-build summarisation via
  /// `LpValidationStats::log_summary`.
  LpValidationStats m_validation_stats_ {};

  /// Log (once per column) a bound write that widens a column past the
  /// box of a dropped cut term (`m_cut_drop_boxes_`).
  void check_cut_drop_box(ColIndex c, char which, double value);

  /// LP-raw box [lo, hi] over which a cut term of the column (key: raw
  /// column index) was dropped and its cut relaxed by the cut
  /// coefficient filter.  The relaxed cut is valid only while the
  /// column's box stays inside it; `set_col_bounds_raw` logs a bound
  /// that widens past it.  Not carried to clones or replays.
  std::unordered_map<int, std::pair<double, double>> m_cut_drop_boxes_ {};
  int m_cut_drop_widen_count_ {0};
  /// `filter_cut_row` totals (`cut_filter_totals`).
  CutCoeffFilterTotals m_cut_filter_totals_ {};
};

/// RAII guard that decompresses a LinearInterface's flat LP on construction
/// and re-compresses it on destruction.  Use this to keep the flat LP
/// uncompressed while creating multiple clones from the live backend.
///
/// Example:
/// @code
///   {
///     DecompressionGuard guard(li);
///     // All clones created here avoid per-clone decompress overhead
///     auto c1 = li.clone();
///     auto c2 = li.clone();
///   }  // flat LP re-compressed here
/// @endcode
class DecompressionGuard
{
public:
  explicit DecompressionGuard(LinearInterface& li) noexcept
      : m_li_(li)
  {
    m_li_.disable_compression();
  }

  /// Re-compressing may allocate (and log); a failure leaves the
  /// snapshot uncompressed, which is still correct, so it never
  /// escapes the destructor.
  ~DecompressionGuard() noexcept
  {
    try {
      m_li_.enable_compression();
    } catch (...) {  // NOLINT(bugprone-empty-catch)
    }
  }

  DecompressionGuard(const DecompressionGuard&) = delete;
  DecompressionGuard& operator=(const DecompressionGuard&) = delete;
  DecompressionGuard(DecompressionGuard&&) = delete;
  DecompressionGuard& operator=(DecompressionGuard&&) = delete;

private:
  LinearInterface& m_li_;
};

}  // namespace gtopt
