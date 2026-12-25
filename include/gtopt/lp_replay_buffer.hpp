/**
 * @file      lp_replay_buffer.hpp
 * @brief     LpReplayBuffer — replay state for LowMemoryMode reconstruct
 * @date      2026-05-04
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `LpReplayBuffer` owns the 5 replay-on-reconstruct fields that
 * previously lived directly on `LinearInterface`:
 *
 *   * `m_dynamic_cols_`    — columns added after `load_flat` (typically α).
 *   * `m_dynamic_rows_`    — structural rows added after `load_flat`
 *                            (e.g. cascade elastic-target constraints).
 *   * `m_active_cuts_`     — net active Benders cuts.
 *   * `m_pending_col_bounds_` — overrides applied via
 *                              `set_col_low_raw`/`set_col_upp_raw` after
 *                              `load_flat` so they survive the
 *                              release→reconstruct cycle.
 *   * `m_replaying_`       — defence-in-depth flag set inside
 *                            `apply_post_load_replay`'s bulk replay so
 *                            the auto-record path on `add_col`/`add_row`
 *                            short-circuits.
 *
 * Extraction is Phase 2a of the `LinearInterface` split.
 *
 * Lifecycle:
 *   * Default-constructed: all empty / false.
 *   * Every dynamic addition is mirrored here regardless of mode —
 *     including under `off`, because `system_lp.cpp:560` saves a
 *     snapshot for every cell and `sddp_aperture.cpp` uses
 *     `clone_from_flat(with_replay=true)` to build the per-aperture
 *     clones.  That path needs the buffer as the SOLE source of
 *     post-snapshot cuts and dynamic cols (without it, aperture
 *     clones drop every Benders cut — the large hydrothermal case regression
 *     2026-05-11).  Under `compress` (and the legacy `snapshot`
 *     alias) the buffer additionally feeds
 *     `LinearInterface::apply_post_load_replay()` when the backend
 *     is reloaded.
 *
 * Invariants (asserted in debug, see `validate_consistency()`):
 *   * **R1.**  Default-constructed `LpReplayBuffer{}` reports all
 *              vectors empty, `replaying() == false`, and zero
 *              pending col bounds.
 *   * **R2.**  `record_*_if_tracked(...)` always records.  The
 *              `_if_tracked` suffix is retained for grep-friendliness
 *              with older code; the `LowMemoryMode mode` parameter
 *              was dropped 2026-05-13 (every caller passes the same
 *              effective value, and the rebuild mode that motivated
 *              mode-gating is gone).
 *   * **R3.**  `take_dynamic_cols()` / `take_active_cuts()` move-out
 *              the internal vector and leave the buffer in the
 *              default-constructed state for that field.
 *   * **R4.**  `update_dynamic_col_lowb(...)` /
 * `update_dynamic_col_bounds(...)` return `true` iff a matching `(class_name,
 *              variable_name)` entry was found and updated.  Linear
 *              search — replay buffers stay tiny (≤ a few alpha cols).
 *   * **R5.**  `record_cut_deletion(deleted, base_numrows)` is a
 *              no-op when `active_cuts` is empty.  Otherwise it
 *              removes the cuts at the supplied global row indices
 *              (offset by `base_numrows` to get the `m_active_cuts_`
 *              index).
 *   * **R6.**  `set_replaying(true)` / `set_replaying(false)` flip the
 *              flag idempotently.  An RAII helper
 *              `ReplayGuard` is provided for scope-bound use inside
 *              `apply_post_load_replay`.
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <functional>
#include <map>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>

namespace gtopt
{

/**
 * @brief Replay state for `LinearInterface` low-memory reconstruct.
 *
 * Owns the dynamic-cols / dynamic-rows / active-cuts vectors, the
 * pending-col-bounds map, and the in-replay flag.  See the file-
 * level comment for the contract.
 */
class LpReplayBuffer
{
public:
  // ── Read accessors (const, non-mutating) ────────────────────────────────

  [[nodiscard]] auto dynamic_cols() const noexcept -> std::span<const SparseCol>
  {
    return m_dynamic_cols_;
  }
  [[nodiscard]] auto dynamic_rows() const noexcept -> std::span<const SparseRow>
  {
    return m_dynamic_rows_;
  }
  [[nodiscard]] auto active_cuts() const noexcept -> std::span<const SparseRow>
  {
    return m_active_cuts_;
  }
  [[nodiscard]] auto pending_col_bounds() const noexcept
      -> const std::map<ColIndex, std::pair<double, double>>&
  {
    return m_pending_col_bounds_;
  }
  [[nodiscard]] auto pending_coeffs() const noexcept
      -> const std::map<std::pair<RowIndex, ColIndex>, double>&
  {
    return m_pending_coeffs_;
  }
  [[nodiscard]] auto pending_rhs() const noexcept
      -> const std::map<RowIndex, double>&
  {
    return m_pending_rhs_;
  }
  [[nodiscard]] auto pending_row_low() const noexcept
      -> const std::map<RowIndex, double>&
  {
    return m_pending_row_low_;
  }
  [[nodiscard]] auto pending_row_upp() const noexcept
      -> const std::map<RowIndex, double>&
  {
    return m_pending_row_upp_;
  }
  [[nodiscard]] auto pending_obj() const noexcept
      -> const std::map<ColIndex, double>&
  {
    return m_pending_obj_;
  }
  [[nodiscard]] auto pending_obj_dense() const noexcept
      -> std::span<const double>
  {
    return m_pending_obj_dense_;
  }
  [[nodiscard]] auto pending_integrality() const noexcept
      -> const std::map<ColIndex, bool>&
  {
    return m_pending_integrality_;
  }
  /// True once `relax_integers()` ran on the live LP after the snapshot:
  /// the replay relaxes every integer column before `pending_integrality`.
  [[nodiscard]] constexpr auto pending_relax_all() const noexcept -> bool
  {
    return m_pending_relax_all_;
  }
  [[nodiscard]] constexpr auto replaying() const noexcept -> bool
  {
    return m_replaying_;
  }
  [[nodiscard]] auto active_cuts_size() const noexcept -> std::size_t
  {
    return m_active_cuts_.size();
  }
  /// Allocated capacity of the active-cut buffer.  Exposed so tests can
  /// assert that `clear()` actually RELEASES the buffer (size alone cannot
  /// distinguish a freed vector from a cleared-but-still-allocated one).
  [[nodiscard]] auto active_cuts_capacity() const noexcept -> std::size_t
  {
    return m_active_cuts_.capacity();
  }
  [[nodiscard]] auto dynamic_cols_size() const noexcept -> std::size_t
  {
    return m_dynamic_cols_.size();
  }
  [[nodiscard]] auto dynamic_rows_size() const noexcept -> std::size_t
  {
    return m_dynamic_rows_.size();
  }
  [[nodiscard]] auto pending_col_bounds_size() const noexcept -> std::size_t
  {
    return m_pending_col_bounds_.size();
  }
  [[nodiscard]] auto pending_coeffs_size() const noexcept -> std::size_t
  {
    return m_pending_coeffs_.size();
  }
  [[nodiscard]] auto pending_rhs_size() const noexcept -> std::size_t
  {
    return m_pending_rhs_.size();
  }
  /// One-sided row-bound overrides (lower + upper entries).
  [[nodiscard]] auto pending_row_bounds_size() const noexcept -> std::size_t
  {
    return m_pending_row_low_.size() + m_pending_row_upp_.size();
  }

  /// Approximate heap bytes held by the journal (memory accounting):
  /// the row / column vectors with their coefficient maps, and the
  /// pending-update maps at one key + value per entry plus a 32-byte
  /// red-black node header (libstdc++).
  [[nodiscard]] auto approx_heap_bytes() const noexcept -> std::size_t
  {
    constexpr std::size_t kNode = 32;
    const auto rows_bytes = [](const std::vector<SparseRow>& rows) noexcept
    {
      std::size_t n = rows.capacity() * sizeof(SparseRow);
      for (const auto& r : rows) {
        n += r.cmap.size() * (sizeof(ColIndex) + sizeof(double));
      }
      return n;
    };
    const auto map_bytes = []<typename M>(const M& m) noexcept
    {
      return m.size()
          * (sizeof(typename M::key_type) + sizeof(typename M::mapped_type)
             + kNode);
    };
    return rows_bytes(m_active_cuts_) + rows_bytes(m_dynamic_rows_)
        + (m_dynamic_cols_.capacity() * sizeof(SparseCol))
        + map_bytes(m_pending_col_bounds_) + map_bytes(m_pending_coeffs_)
        + map_bytes(m_pending_rhs_) + map_bytes(m_pending_row_low_)
        + map_bytes(m_pending_row_upp_) + map_bytes(m_pending_obj_)
        + (m_pending_obj_dense_.capacity() * sizeof(double))
        + map_bytes(m_pending_integrality_);
  }

  // ── Mutable spans (used by replay loop in apply_post_load_replay) ───────

  /// Mutable reference to the dynamic-cols vector — needed by the
  /// `add_cols(span)` call in `apply_post_load_replay` which consumes
  /// the span by value (and may extend `m_scaling_.col_scales` based on
  /// `col.scale != 1.0` entries).
  [[nodiscard]] auto dynamic_cols_mut() noexcept -> std::vector<SparseCol>&
  {
    return m_dynamic_cols_;
  }
  [[nodiscard]] auto dynamic_rows_mut() noexcept -> std::vector<SparseRow>&
  {
    return m_dynamic_rows_;
  }
  [[nodiscard]] auto active_cuts_mut() noexcept -> std::vector<SparseRow>&
  {
    return m_active_cuts_;
  }

  // ── Unconditional record (R2) ───────────────────────────────────────────
  //
  // 2026-05-11 fix — buffer is always populated regardless of mode.
  // `clone_from_flat(with_replay=true)` (used by the aperture path
  // whenever `has_snapshot_data() == true`) consumes the buffer as
  // the SOLE source of cuts and dynamic columns.  Under `off`,
  // `system_lp.cpp:560` still saves a snapshot, so the buffer
  // must mirror every dynamic addition to keep aperture clones
  // consistent with the live backend.  The `_if_tracked` suffix is
  // retained on the method names for grep-friendliness with older
  // code; the `LowMemoryMode mode` parameter was dropped 2026-05-13
  // because every caller now passes the same effective value (and
  // the rebuild mode that motivated mode-gating is gone).
  void record_dynamic_col_if_tracked(SparseCol col)
  {
    m_dynamic_cols_.push_back(std::move(col));
  }

  void record_dynamic_row_if_tracked(SparseRow row)
  {
    m_dynamic_rows_.push_back(std::move(row));
  }

  void record_cut_row_if_tracked(SparseRow row)
  {
    m_active_cuts_.push_back(std::move(row));
  }

  /// **R5** — drop cut entries at global row indices `deleted_indices`,
  /// offset by `base_numrows` to get the `active_cuts` index.  Indices
  /// outside `[base_numrows, base_numrows + active_cuts.size())` are
  /// silently skipped (defence against caller bugs).  No-op when
  /// `active_cuts` is empty.
  void record_cut_deletion(std::span<const int> deleted_indices,
                           int base_numrows)
  {
    if (m_active_cuts_.empty()) {
      return;
    }
    std::vector<std::size_t> offsets;
    offsets.reserve(deleted_indices.size());
    for (const auto idx : deleted_indices) {
      const auto off = static_cast<std::size_t>(idx - base_numrows);
      if (off < m_active_cuts_.size()) {
        offsets.push_back(off);
      }
    }
    std::ranges::sort(offsets, std::greater {});
    for (const auto off : offsets) {
      m_active_cuts_.erase(m_active_cuts_.begin()
                           + static_cast<std::ptrdiff_t>(off));
    }
  }

  // ── Reservations ────────────────────────────────────────────────────────

  void reserve_active_cuts(std::size_t n) { m_active_cuts_.reserve(n); }

  // ── Targeted updates of dynamic columns (R4) ────────────────────────────

  /// Update the lower bound of the first matching dynamic column.
  /// Returns true iff the entry was found.  Linear search — buffer
  /// stays tiny in practice (≤ a few alpha cols).
  [[nodiscard]] bool update_dynamic_col_lowb(std::string_view class_name,
                                             std::string_view variable_name,
                                             double new_lowb) noexcept
  {
    for (auto& col : m_dynamic_cols_) {
      if (col.class_name == class_name && col.variable_name == variable_name) {
        col.lowb = new_lowb;
        return true;
      }
    }
    return false;
  }

  /// Update both bounds of the first matching dynamic column.
  /// Returns true iff the entry was found.
  [[nodiscard]] bool update_dynamic_col_bounds(std::string_view class_name,
                                               std::string_view variable_name,
                                               double new_lowb,
                                               double new_uppb) noexcept
  {
    for (auto& col : m_dynamic_cols_) {
      if (col.class_name == class_name && col.variable_name == variable_name) {
        col.lowb = new_lowb;
        col.uppb = new_uppb;
        return true;
      }
    }
    return false;
  }

  /// Update both bounds of the dynamic column matching
  /// `(class_name, variable_name, variable_uid)`.  Needed by
  /// `CutSharingMode::multicut`, where the N future-cost columns
  /// (`varphi_0..N-1`) all share the α class/variable name and differ
  /// ONLY by `variable_uid = sddp_alpha_uid + source_scene`; the
  /// name-only overload above would always match `varphi_0`.  Returns
  /// true iff the entry was found.
  [[nodiscard]] bool update_dynamic_col_bounds(std::string_view class_name,
                                               std::string_view variable_name,
                                               Uid variable_uid,
                                               double new_lowb,
                                               double new_uppb) noexcept
  {
    for (auto& col : m_dynamic_cols_) {
      if (col.class_name == class_name && col.variable_name == variable_name
          && col.variable_uid == variable_uid)
      {
        col.lowb = new_lowb;
        col.uppb = new_uppb;
        return true;
      }
    }
    return false;
  }

  // ── Pending col-bound tracking ──────────────────────────────────────────
  //
  // The lower / upper-bound setters on LinearInterface need to read the
  // backend's current "other side" bound when seeding a fresh entry,
  // so the body of those methods stays on LinearInterface.  The map
  // operations themselves live here.

  /// Insert or update the lower bound for `idx`.  When inserting a
  /// fresh entry, the caller supplies the current upper bound from the
  /// live backend so a single-sided update doesn't reset the unset
  /// side to zero on replay.
  void set_pending_col_lower(ColIndex idx,
                             double new_lower,
                             double current_upper) noexcept
  {
    auto it = m_pending_col_bounds_.find(idx);
    if (it == m_pending_col_bounds_.end()) {
      m_pending_col_bounds_.emplace(
          idx, std::pair<double, double> {new_lower, current_upper});
    } else {
      it->second.first = new_lower;
    }
  }

  /// Insert or update the upper bound for `idx`.  When inserting a
  /// fresh entry, the caller supplies the current lower bound from the
  /// live backend.
  void set_pending_col_upper(ColIndex idx,
                             double current_lower,
                             double new_upper) noexcept
  {
    auto it = m_pending_col_bounds_.find(idx);
    if (it == m_pending_col_bounds_.end()) {
      m_pending_col_bounds_.emplace(
          idx, std::pair<double, double> {current_lower, new_upper});
    } else {
      it->second.second = new_upper;
    }
  }

  // ── Pending coefficient / RHS mutations ─────────────────────────────────
  //
  // Mirrors the pending-col-bounds channel for raw LP matrix coefficient
  // and row-RHS overrides applied via ``set_coeff_raw`` / ``set_rhs_raw``
  // AFTER the snapshot was taken (forward-pass / aperture-pass
  // ``update_lp_for_phase`` mutations: piecewise seepage segment
  // selection, turbine production factor, discharge limit).  Without
  // these the snapshot-based clones via
  // ``clone_from_flat(with_replay=true)`` see only construction-time
  // matval / RHS, even though the live backend carries the latest
  // segment / factor selection.  Observed regression on
  // the large hydrothermal case p51: seepage row inherited segment 1 (constant
  // 15.088 m³/s) on aperture clones even after ``update_lp_for_phase``
  // had selected segment 0 (constant 0) on the live backend → forced
  // outflow vs pinned-zero state → genuinely infeasible apertures.
  //
  // Both maps are intentionally raw-LP units — same as the underlying
  // backend setters — to keep the replay path scale-agnostic.  The
  // physical-units setters (``set_coeff`` / ``set_rhs``) compose
  // scaling before hitting the raw layer, so what lands here is what
  // gets re-issued on replay.

  /// Insert or update the raw LP coefficient at ``(row, col)``.  Last
  /// write wins — repeated updates on the same cell overwrite without
  /// growing the map.
  void set_pending_coeff(RowIndex row, ColIndex col, double value) noexcept
  {
    m_pending_coeffs_[std::pair {row, col}] = value;
  }

  /// Insert or update the raw LP RHS at ``row``.  Last write wins.
  /// An equality write supersedes earlier one-sided writes of the row.
  void set_pending_rhs(RowIndex row, double value) noexcept
  {
    m_pending_rhs_[row] = value;
    m_pending_row_low_.erase(row);
    m_pending_row_upp_.erase(row);
  }

  /// Both raw bounds of ``row`` at once (a ranged / one-sided write
  /// through ``set_row_bounds_raw`` with ``lowb != uppb``).  Supersedes
  /// an earlier equality write of the row, exactly as on the backend.
  void set_pending_row_bounds(RowIndex row, double lowb, double uppb) noexcept
  {
    m_pending_rhs_.erase(row);
    m_pending_row_low_[row] = lowb;
    m_pending_row_upp_[row] = uppb;
  }

  /// Insert or update the raw LP objective coefficient of ``col``.
  void set_pending_obj(ColIndex col, double value) noexcept
  {
    m_pending_obj_[col] = value;
  }

  /// Bulk objective write over columns ``[0, values.size())``: kept as
  /// one dense vector (8 B / column) instead of map nodes; supersedes
  /// the sparse records it covers.
  void set_pending_obj_bulk(std::span<const double> values)
  {
    m_pending_obj_dense_.assign(values.begin(), values.end());
    std::erase_if(m_pending_obj_,
                  [n = values.size()](const auto& kv)
                  { return static_cast<std::size_t>(kv.first) < n; });
  }

  /// Record an integrality change of ``col`` (true = integer).
  void set_pending_integrality(ColIndex col, bool is_integer) noexcept
  {
    m_pending_integrality_[col] = is_integer;
  }

  /// Record `relax_integers()`: every column continuous.  Earlier
  /// per-column records are superseded.
  void set_pending_relax_all() noexcept
  {
    m_pending_integrality_.clear();
    m_pending_relax_all_ = true;
  }

  /// Keep the row-keyed records aligned with the backend after
  /// ``delete_rows(deleted)`` (ascending or not): entries of a deleted
  /// row are dropped, entries of a later row move down by the number of
  /// deleted rows before it.  Without it a record written on a cut row
  /// lands on another row (or past the end) after an earlier cut is
  /// deleted.
  /// Row-keyed records after the live LP moved row @p last to @p first
  /// and shifted rows `[first, last)` down by one (a structural row
  /// moved ahead of the cut block, `LinearInterface::record_dynamic_row`).
  void rotate_row_before(Index first, Index last)
  {
    const auto moved = [first, last](Index r) -> Index
    {
      if (r == last) {
        return first;
      }
      return (r >= first && r < last) ? r + 1 : r;
    };
    const auto remap_row_map = [&moved](std::map<RowIndex, double>& m)
    {
      std::map<RowIndex, double> out;
      for (const auto& [r, v] : m) {
        out.emplace(RowIndex {moved(r.value_of())}, v);
      }
      m.swap(out);
    };
    remap_row_map(m_pending_rhs_);
    remap_row_map(m_pending_row_low_);
    remap_row_map(m_pending_row_upp_);
    std::map<std::pair<RowIndex, ColIndex>, double> coeffs;
    for (const auto& [rc, v] : m_pending_coeffs_) {
      coeffs.emplace(
          std::pair {RowIndex {moved(rc.first.value_of())}, rc.second}, v);
    }
    m_pending_coeffs_.swap(coeffs);
  }

  void remap_rows_after_delete(std::span<const int> deleted)
  {
    if (deleted.empty()
        || (m_pending_coeffs_.empty() && m_pending_rhs_.empty()
            && m_pending_row_low_.empty() && m_pending_row_upp_.empty()))
    {
      return;
    }
    std::vector<int> del(deleted.begin(), deleted.end());
    std::ranges::sort(del);
    const auto dup = std::ranges::unique(del);
    del.erase(dup.begin(), dup.end());
    // New index of `r`, or -1 when `r` was deleted.
    const auto new_index = [&del](Index r) -> Index
    {
      const auto it = std::ranges::lower_bound(del, static_cast<int>(r));
      if (it != del.end() && *it == static_cast<int>(r)) {
        return -1;
      }
      return r - static_cast<Index>(it - del.begin());
    };
    const auto remap_row_map = [&new_index](std::map<RowIndex, double>& m)
    {
      std::map<RowIndex, double> out;
      for (const auto& [r, v] : m) {
        if (const auto nr = new_index(r.value_of()); nr >= 0) {
          out.emplace(RowIndex {nr}, v);
        }
      }
      m.swap(out);
    };
    remap_row_map(m_pending_rhs_);
    remap_row_map(m_pending_row_low_);
    remap_row_map(m_pending_row_upp_);
    std::map<std::pair<RowIndex, ColIndex>, double> coeffs;
    for (const auto& [rc, v] : m_pending_coeffs_) {
      if (const auto nr = new_index(rc.first.value_of()); nr >= 0) {
        coeffs.emplace(std::pair {RowIndex {nr}, rc.second}, v);
      }
    }
    m_pending_coeffs_.swap(coeffs);
  }

  /// Insert or update the raw LP lower / upper bound of ``row`` (one
  /// side only, e.g. the intercept of a piecewise ``<=`` row).  Last
  /// write wins; replayed after ``pending_rhs``.
  void set_pending_row_low(RowIndex row, double value) noexcept
  {
    m_pending_row_low_[row] = value;
  }
  void set_pending_row_upp(RowIndex row, double value) noexcept
  {
    m_pending_row_upp_[row] = value;
  }

  // ── Take + restore (replay path) (R3) ──────────────────────────────────

  /// Move out the dynamic columns and leave the internal vector empty.
  [[nodiscard]] auto take_dynamic_cols() noexcept -> std::vector<SparseCol>
  {
    return std::exchange(m_dynamic_cols_, {});
  }

  /// Move out the active cuts and leave the internal vector empty.
  [[nodiscard]] auto take_active_cuts() noexcept -> std::vector<SparseRow>
  {
    return std::exchange(m_active_cuts_, {});
  }

  void restore_dynamic_cols(std::vector<SparseCol> cols) noexcept
  {
    m_dynamic_cols_ = std::move(cols);
  }

  void restore_active_cuts(std::vector<SparseRow> cuts) noexcept
  {
    m_active_cuts_ = std::move(cuts);
  }

  // ── Wholesale reset (used on end-of-life paths only) ────────────────────
  //
  // Drops every recorded mutation (`dynamic_cols`, `dynamic_rows`,
  // `active_cuts`, `pending_*`) and frees the underlying container
  // capacity.  Used by `LinearInterface::clear_replay()` on the
  // post-write_out drop path — once a cell has been written, no
  // future `reconstruct_backend()` will replay these records, so
  // holding them is pure waste.  Recovery hot-starts that loaded
  // tens of thousands of boundary cuts can free hundreds of MB per
  // cell here.
  //
  // The replay flag itself is left unchanged because it is a transient
  // marker used only by `ReplayGuard`; clearing it here would be
  // surprising if the caller is mid-replay (the design contract is
  // that `clear()` is only invoked on a non-replaying buffer).
  void clear() noexcept
  {
    // swap-with-empty to actually RELEASE container capacity.  `vec = {}`
    // assigns an empty initializer_list and KEEPS the vector's buffer
    // allocated — it would NOT free the "hundreds of MB" the doc promises
    // (m_active_cuts_ is reserved to tens of thousands of boundary-cut rows).
    const auto release = [](auto& c) noexcept
    { std::remove_cvref_t<decltype(c)> {}.swap(c); };
    release(m_dynamic_cols_);
    release(m_dynamic_rows_);
    release(m_active_cuts_);
    release(m_pending_col_bounds_);
    release(m_pending_coeffs_);
    release(m_pending_rhs_);
    release(m_pending_row_low_);
    release(m_pending_row_upp_);
    release(m_pending_obj_);
    release(m_pending_obj_dense_);
    release(m_pending_integrality_);
    m_pending_relax_all_ = false;
  }

  // ── Replay flag (R6) + RAII guard ───────────────────────────────────────

  void set_replaying(bool v) noexcept { m_replaying_ = v; }

  /// RAII helper for scope-bound use inside `apply_post_load_replay`.
  /// Prefer this over manual `set_replaying(true)` / `set_replaying(false)`
  /// to ensure the flag is always cleared even on exceptions.
  class [[nodiscard]] ReplayGuard
  {
  public:
    explicit ReplayGuard(LpReplayBuffer& buf) noexcept
        : m_buf_(buf)
    {
      m_buf_.set_replaying(/*v=*/true);
    }
    ~ReplayGuard() noexcept { m_buf_.set_replaying(/*v=*/false); }
    ReplayGuard(const ReplayGuard&) = delete;
    ReplayGuard(ReplayGuard&&) = delete;
    ReplayGuard& operator=(const ReplayGuard&) = delete;
    ReplayGuard& operator=(ReplayGuard&&) = delete;

  private:
    LpReplayBuffer& m_buf_;
  };

  // ── Diagnostic ──────────────────────────────────────────────────────────

  /// **R1** debug self-check.  Returns true iff the buffer is in the
  /// default-constructed state.
  [[nodiscard]] auto is_empty() const noexcept -> bool
  {
    return m_dynamic_cols_.empty() && m_dynamic_rows_.empty()
        && m_active_cuts_.empty() && m_pending_col_bounds_.empty()
        && m_pending_coeffs_.empty() && m_pending_rhs_.empty()
        && m_pending_row_low_.empty() && m_pending_row_upp_.empty()
        && m_pending_obj_.empty() && m_pending_obj_dense_.empty()
        && m_pending_integrality_.empty() && !m_pending_relax_all_
        && !m_replaying_;
  }

private:
  std::vector<SparseCol> m_dynamic_cols_ {};
  std::vector<SparseRow> m_dynamic_rows_ {};
  std::vector<SparseRow> m_active_cuts_ {};
  std::map<ColIndex, std::pair<double, double>> m_pending_col_bounds_ {};
  // Raw LP coefficient / RHS overrides; replayed in
  // `apply_post_load_replay` after the snapshot's matval is in place.
  std::map<std::pair<RowIndex, ColIndex>, double> m_pending_coeffs_ {};
  std::map<RowIndex, double> m_pending_rhs_ {};
  std::map<RowIndex, double> m_pending_row_low_ {};
  std::map<RowIndex, double> m_pending_row_upp_ {};
  // Raw objective coefficients and integrality changes issued after the
  // snapshot (`set_obj_coeff*_raw`, `set_integer` / `set_continuous` /
  // `relax_integers` / `restore_integers`).
  std::map<ColIndex, double> m_pending_obj_ {};
  std::vector<double> m_pending_obj_dense_ {};
  std::map<ColIndex, bool> m_pending_integrality_ {};
  bool m_pending_relax_all_ {false};
  bool m_replaying_ {false};
};

}  // namespace gtopt
