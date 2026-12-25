/**
 * @file      sddp_cut_store.cpp
 * @brief     Thread-safe storage for SDDP Benders cuts — implementation
 * @date      2026-03-30
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements SDDPCutManager methods extracted from sddp_method.cpp.
 */

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <limits>
#include <map>
#include <ranges>
#include <set>
#include <unordered_map>
#include <vector>

#include <gtopt/label_maker.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_cut_sharing.hpp>
#include <gtopt/sddp_cut_store.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_types.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

// ── same_stored_cut ────────────────────────────────────────────────────────

bool same_stored_cut(const SparseRow& cut,
                     CutType type,
                     PhaseUid phase_uid,
                     const StoredCut& stored) noexcept
{
  if (stored.type != type || stored.phase_uid != phase_uid
      || stored.coefficients.size() != cut.cmap.size()
      || cut.uppb < LinearProblem::DblMax)
  {
    return false;
  }
  constexpr double tol =
      kDuplicateCutRoundoffFactor * std::numeric_limits<double>::epsilon();
  const auto same = [](double a, double b) noexcept
  { return std::abs(a - b) <= tol * std::max(std::abs(a), std::abs(b)); };
  if (!same(cut.lowb, stored.rhs)) {
    return false;
  }
  // Both coefficient lists are in column order (`cmap` is a sorted
  // flat_map; `StoredCut::coefficients` is copied from it).
  return std::ranges::equal(
      cut.cmap,
      stored.coefficients,
      [&same](const auto& x, const auto& y)
      { return x.first == y.first && same(x.second, y.second); });
}

// ── store_cut ──────────────────────────────────────────────────────────────

// ── SceneCutStore::store ───────────────────────────────────────────────────
//
// Migrated from `SDDPCutManager::store_cut` in step 2 of
// `docs/analysis/investigations/sddp/sddp_cut_store_split_plan_2026-04-30.md`.
// The legacy `SDDPCutManager::store_cut` (below) is a 1-line forwarder that
// drops the unused `src_phase_index` parameter (kept on the legacy signature
// for backward compatibility).

void SceneCutStore::store(const SparseRow& cut,
                          CutType type,
                          RowIndex row,
                          SceneUid scene_uid_val,
                          PhaseUid phase_uid_val)
{
  // Extract iter_uid from the source row's context (IterationContext =
  // tuple<SceneUid, PhaseUid, IterationUid, int>).  Cuts built outside
  // the standard SDDP backward path may carry a different context type
  // (or none); in that case iteration_index defaults to ``-1`` which
  // downstream consumers treat as "unknown iteration" (no hot-start
  // offset, no dedup contribution).
  //
  // No ``LabelMaker.make_row_label(cut)`` here — ``StoredCut.name``
  // was removed (the LP row label is generated independently inside
  // ``LinearInterface::add_rows`` from the ``SparseRow``'s own
  // class/constraint/uid/context fields, so storing a duplicate
  // name on the cut was redundant).
  IterationIndex stored_iter {};
  // Default ``extra = -1`` (sentinel = "no source context attached").
  // Replaced when ``cut.context`` is an :type:`IterationContext` —
  // matches :member:`StoredCut::extra` default so unset values
  // round-trip cleanly through save/load.
  int stored_extra = -1;
  if (std::holds_alternative<IterationContext>(cut.context)) {
    const auto& ctx = std::get<IterationContext>(cut.context);
    stored_iter = index_of(std::get<2>(ctx));
    stored_extra = std::get<3>(ctx);
  }

  StoredCut stored {
      .type = type,
      .phase_uid = phase_uid_val,
      .scene_uid = scene_uid_val,
      .iteration_index = stored_iter,
      .extra = stored_extra,
      .rhs = cut.lowb,
      .scale = cut.scale,
      .row = row,
      .pivot_col = cut.pivot_col,
  };
  stored.coefficients.reserve(cut.cmap.size());
  for (const auto& [col, coeff] : cut.cmap) {
    stored.coefficients.emplace_back(col, coeff);
  }
  m_cuts_.push_back(std::move(stored));
}

void SDDPCutManager::store_cut(SceneIndex scene_index,
                               PhaseIndex /*src_phase_index*/,
                               const SparseRow& cut,
                               CutType type,
                               RowIndex row,
                               SceneUid scene_uid_val,
                               PhaseUid phase_uid_val)
{
  // Forwarder — see `SceneCutStore::store` above for the
  // implementation.  Single-writer during the forward/backward pass
  // (phase access within a scene is serial), so no lock needed.
  m_scene_cuts_[scene_index].store(
      cut, type, row, scene_uid_val, phase_uid_val);
}

// ── clear ──────────────────────────────────────────────────────────────────

void SDDPCutManager::clear()
{
  for (auto& sc : m_scene_cuts_) {
    sc.clear();
  }
}

// ── SceneCutStore::forget_first ────────────────────────────────────────────
//
// Per-scene erase used by the manager's `forget_first_cuts` cross-scene
// loop.  Plain `m_cuts_.erase(begin, begin+take)` with the size clamp
// hoisted into the helper so the manager loop reads naturally.

void SceneCutStore::forget_first(std::ptrdiff_t count)
{
  if (count <= 0 || m_cuts_.empty()) {
    return;
  }
  const auto take = std::min(count, std::ssize(m_cuts_));
  m_cuts_.erase(m_cuts_.begin(), m_cuts_.begin() + take);
}

// ── forget_first_cuts ──────────────────────────────────────────────────────

void SDDPCutManager::forget_first_cuts(std::ptrdiff_t count,
                                       PlanningLP& planning_lp)
{
  if (count <= 0) {
    return;
  }
  // `count` is a per-scene cap: the keys of the first `count` cuts of
  // each scene.
  std::set<CutKey> keys;
  for (const auto& sc : m_scene_cuts_) {
    for (const auto& cut : sc | std::views::take(count)) {
      keys.insert(cut.key());
    }
  }
  std::ignore = forget_cuts(keys, planning_lp);
}

auto SDDPCutManager::stored_cut_counts() const -> std::vector<std::ptrdiff_t>
{
  std::vector<std::ptrdiff_t> counts;
  counts.reserve(m_scene_cuts_.size());
  for (const auto& sc : m_scene_cuts_) {
    counts.push_back(std::ssize(sc));
  }
  return counts;
}

auto SDDPCutManager::stored_cut_keys_since(
    std::span<const std::ptrdiff_t> first) const -> std::set<CutKey>
{
  std::set<CutKey> keys;
  for (auto&& [si, sc] : enumerate<SceneIndex>(m_scene_cuts_)) {
    const auto i = static_cast<std::size_t>(si);
    const auto from = i < first.size() ? first[i] : std::ptrdiff_t {0};
    for (const auto& cut : sc | std::views::drop(from)) {
      keys.insert(cut.key());
    }
  }
  return keys;
}

auto SDDPCutManager::forget_cuts(const std::set<CutKey>& keys,
                                 PlanningLP& planning_lp) -> std::ptrdiff_t
{
  if (keys.empty()) {
    return 0;
  }

  const auto phase_map = build_phase_uid_map(planning_lp);

  // A stored cut lives on the LP cell (owning scene, its phase): the
  // scene is the per-scene store it sits in, as in `clear_with_lp`.
  using ScenePhaseKey = std::pair<SceneIndex, PhaseIndex>;
  std::map<ScenePhaseKey, std::vector<int>> rows_to_delete;
  std::ptrdiff_t n = 0;
  for (auto&& [si, sc] : enumerate<SceneIndex>(m_scene_cuts_)) {
    for (const auto& cut : sc) {
      if (!keys.contains(cut.key())) {
        continue;
      }
      ++n;
      if (const auto pit = phase_map.find(cut.phase_uid);
          pit != phase_map.end())
      {
        rows_to_delete[ScenePhaseKey {si, pit->second}].push_back(
            static_cast<int>(cut.row));
      }
    }
  }

  int total_deleted = 0;
  for (auto& [key, rows] : rows_to_delete) {
    auto& sys = planning_lp.system(key.first, key.second);
    std::ranges::sort(rows);
    sys.linear_interface().delete_rows(rows);
    sys.record_cut_deletion(rows);
    total_deleted += static_cast<int>(std::ssize(rows));
  }

  // Erase the forgotten cuts; every kept cut of a touched cell moves
  // down by the number of deleted rows below it (the forgotten rows
  // need not be the leading ones: a hot-start file loaded before the
  // inherited cuts keeps its rows in front of them).
  for (auto&& [si, sc] : enumerate<SceneIndex>(m_scene_cuts_)) {
    std::erase_if(sc.cuts(),
                  [&](const StoredCut& c) { return keys.contains(c.key()); });
    for (auto& cut : sc.cuts()) {
      const auto pit = phase_map.find(cut.phase_uid);
      if (pit == phase_map.end()) {
        continue;
      }
      const auto it = rows_to_delete.find(ScenePhaseKey {si, pit->second});
      if (it == rows_to_delete.end()) {
        continue;
      }
      const auto below =
          std::ranges::lower_bound(it->second, static_cast<int>(cut.row))
          - it->second.begin();
      cut.row -= RowIndex {static_cast<Index>(below)};
    }
  }

  SPDLOG_INFO(
      "SDDP: forgot {} inherited cuts ({} LP rows deleted)", n, total_deleted);
  return n;
}

// ── SceneCutStore::clear_with_lp ───────────────────────────────────────────
//
// Per-scene rollback for `SDDPOptions::forward_infeas_rollback`.
// `scene_index` resolves to a cell row only by matching `phase_uid`
// onto the local PhaseIndex via `build_phase_uid_map`; the
// `cut.scene_uid` field is informational on the cut-store side
// (it records *which* scene generated the cut) but the LP cell the
// row lives on is always `(scene_index, resolved_phase)` because
// `store_cut` is only ever called by the scene that owns the cell.
//
// Migrated from `SDDPCutManager::clear_scene_cuts` to `SceneCutStore`
// in step 2 of
// `docs/analysis/investigations/sddp/sddp_cut_store_split_plan_2026-04-30.md`.
// The legacy `SDDPCutManager::clear_scene_cuts` (below) becomes a thin
// forwarder; future cleanup deprecates + removes it once every caller
// is migrated to `at(s).clear_with_lp(...)`.

std::ptrdiff_t SceneCutStore::clear_with_lp(PlanningLP& planning_lp,
                                            SceneIndex scene_index,
                                            bool keep_feasibility,
                                            bool keep_optimality)
{
  if (m_cuts_.empty()) {
    return 0;
  }

  // A cut survives the rollback when its kind is exempt.
  const auto kept = [keep_feasibility, keep_optimality](const StoredCut& c)
  {
    return c.type == CutType::Feasibility ? keep_feasibility : keep_optimality;
  };
  const auto phase_map = build_phase_uid_map(planning_lp);
  std::map<PhaseIndex, std::vector<int>> rows_to_delete;
  for (const auto& cut : m_cuts_) {
    // PLP elastic mode (`keep_feasibility = true`): feasibility cuts
    // are bound-consistent state-space constraints, valid
    // independently of the iteration that produced them (PLP keeps
    // them for the whole run) — exempt them from the rollback and
    // delete only the optimality rows of the distrusted trajectory.
    // `keep_optimality` (`forward_infeas_rollback_scope = fcuts_only`)
    // likewise exempts the optimality rows.
    if (kept(cut)) {
      continue;
    }
    const auto pit = phase_map.find(cut.phase_uid);
    if (pit == phase_map.end()) {
      continue;
    }
    rows_to_delete[pit->second].push_back(static_cast<int>(cut.row));
  }

  std::ptrdiff_t total_deleted = 0;
  for (auto& [phase_idx, rows] : rows_to_delete) {
    auto& sys = planning_lp.system(scene_index, phase_idx);
    auto& li = sys.linear_interface();
    std::ranges::sort(rows);
    li.delete_rows(rows);
    sys.record_cut_deletion(rows);
    total_deleted += std::ssize(rows);
  }

  if (!keep_feasibility && !keep_optimality) {
    m_cuts_.clear();
    return total_deleted;
  }

  // Selective erase: drop the deleted entries, then
  // shift each kept cut's LP row index down by the number of deleted
  // rows below it on the same phase cell — same shift bookkeeping as
  // `forget_first_cuts`.
  std::erase_if(m_cuts_, [&kept](const StoredCut& c) { return !kept(c); });
  for (auto& cut : m_cuts_) {
    const auto pit = phase_map.find(cut.phase_uid);
    if (pit == phase_map.end()) {
      continue;
    }
    const auto rit = rows_to_delete.find(pit->second);
    if (rit == rows_to_delete.end()) {
      continue;
    }
    const auto& rows = rit->second;  // sorted above
    const auto shift = std::ranges::lower_bound(rows, static_cast<int>(cut.row))
        - rows.begin();
    cut.row -= RowIndex {static_cast<Index>(shift)};
  }
  return total_deleted;
}

std::ptrdiff_t SDDPCutManager::clear_scene_cuts(SceneIndex scene_index,
                                                PlanningLP& planning_lp,
                                                bool keep_feasibility,
                                                bool keep_optimality)
{
  // Forwarder — see `SceneCutStore::clear_with_lp` above for the
  // implementation.  Bounds-check kept here because the forwarder must
  // tolerate an out-of-range `scene_index` from older callers.
  if (scene_index >= std::ssize(m_scene_cuts_)) {
    return 0;
  }
  return m_scene_cuts_[scene_index].clear_with_lp(
      planning_lp, scene_index, keep_feasibility, keep_optimality);
}

// ── prune_inactive_cuts ────────────────────────────────────────────────────

void SDDPCutManager::prune_inactive_cuts(
    const SDDPOptions& options,
    PlanningLP& planning_lp,
    const StrongIndexVector<SceneIndex,
                            StrongIndexVector<PhaseIndex, PhaseStateInfo>>&
        scene_phase_states)
{
  const auto max_cuts = options.max_cuts_per_phase;
  if (max_cuts <= 0) {
    return;
  }

  const auto threshold = options.prune_dual_threshold;
  int total_pruned = 0;

  using ScenePhaseKey = std::pair<SceneIndex, PhaseIndex>;
  std::map<ScenePhaseKey, std::vector<Index>> all_deleted;

  for (auto&& [scene_index, scene_states] :
       enumerate<SceneIndex>(scene_phase_states))
  {
    for (auto&& [phase_index, psi] : enumerate<PhaseIndex>(scene_states)) {
      auto& sys = planning_lp.system(scene_index, phase_index);
      auto& li = sys.linear_interface();

      const auto total_rows = li.get_numrows();
      const auto base = static_cast<Index>(psi.base_nrows);
      const auto num_cut_rows = total_rows - base;
      if (num_cut_rows <= max_cuts) {
        continue;
      }

      const auto duals = li.get_row_dual_raw();
      if (duals.empty()) {
        continue;  // solution vectors released (low-memory mode)
      }

      struct CutInfo
      {
        int row;
        double abs_dual;
      };
      std::vector<CutInfo> cut_infos;
      cut_infos.reserve(total_rows - base);
      for (auto r = base; r < total_rows; ++r) {
        if (static_cast<std::size_t>(r) >= duals.size()) {
          break;
        }
        cut_infos.push_back(CutInfo {
            .row = r,
            .abs_dual = std::abs(duals[r]),
        });
      }
      std::ranges::sort(cut_infos, {}, &CutInfo::abs_dual);

      const auto to_remove = num_cut_rows - max_cuts;
      std::vector<Index> rows_to_delete;
      rows_to_delete.reserve(to_remove);
      for (const auto& ci : cut_infos | std::views::take(to_remove)) {
        if (ci.abs_dual < threshold) {
          rows_to_delete.push_back(ci.row);
        }
      }

      if (rows_to_delete.empty()) {
        continue;
      }

      std::ranges::sort(rows_to_delete);

      SPDLOG_DEBUG(
          "SDDP: pruning {} inactive cuts from scene {} phase {} "
          "({} cut rows, max {})",
          rows_to_delete.size(),
          planning_lp.simulation().uid_of(scene_index),
          planning_lp.simulation().uid_of(phase_index),
          num_cut_rows,
          max_cuts);

      li.delete_rows(rows_to_delete);
      sys.record_cut_deletion(rows_to_delete);
      total_pruned += static_cast<int>(std::ssize(rows_to_delete));
      all_deleted[{scene_index, phase_index}] = std::move(rows_to_delete);
    }
  }

  if (total_pruned == 0) {
    return;
  }

  const auto phase_map = build_phase_uid_map(planning_lp);
  const auto scene_map = build_scene_uid_map(planning_lp);

  auto resolve_key = [&](const StoredCut& cut) -> std::optional<ScenePhaseKey>
  {
    const auto pit = phase_map.find(cut.phase_uid);
    const auto sit = scene_map.find(cut.scene_uid);
    if (pit == phase_map.end() || sit == scene_map.end()) {
      return std::nullopt;
    }
    return ScenePhaseKey {sit->second, pit->second};
  };

  auto find_deleted = [&](const StoredCut& cut) -> const std::vector<Index>*
  {
    if (auto key = resolve_key(cut)) {
      if (const auto it = all_deleted.find(*key); it != all_deleted.end()) {
        return &it->second;
      }
    }
    return nullptr;
  };

  auto was_deleted = [](const std::vector<Index>& deleted, RowIndex row) -> bool
  { return std::ranges::binary_search(deleted, Index {row}); };

  auto compute_shift = [](const std::vector<Index>& deleted,
                          RowIndex row) -> RowIndex
  {
    return RowIndex {static_cast<Index>(
        std::ranges::lower_bound(deleted, Index {row} + 1) - deleted.begin())};
  };

  const auto update_cuts = [&](std::vector<StoredCut>& cuts)
  {
    std::erase_if(cuts,
                  [&](const StoredCut& cut)
                  {
                    const auto* del = find_deleted(cut);
                    return del != nullptr && was_deleted(*del, cut.row);
                  });
    for (auto& cut : cuts) {
      if (const auto* del = find_deleted(cut)) {
        cut.row -= compute_shift(*del, cut.row);
      }
    }
  };

  for (auto& sc : m_scene_cuts_) {
    update_cuts(sc.cuts());
  }

  SPDLOG_INFO("SDDP: pruned {} inactive cuts across all LPs", total_pruned);
}

// ── cap_stored_cuts ────────────────────────────────────────────────────────

void SDDPCutManager::cap_stored_cuts(const SDDPOptions& options,
                                     const PlanningLP& planning_lp)
{
  const auto max_cuts = options.max_stored_cuts;
  if (max_cuts <= 0) {
    return;
  }
  const auto limit = static_cast<std::size_t>(max_cuts);

  const auto num_scenes = planning_lp.simulation().scene_count();
  int total_dropped = 0;

  for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
    auto& cuts = m_scene_cuts_[scene_index];
    if (cuts.size() > limit) {
      const auto excess = cuts.size() - limit;
      cuts.erase(cuts.begin(),
                 cuts.begin() + static_cast<std::ptrdiff_t>(excess));
      total_dropped += static_cast<int>(excess);
    }
  }

  if (total_dropped > 0) {
    SPDLOG_INFO("SDDP: capped stored cuts, dropped {} oldest entries",
                total_dropped);
  }
}

// ── build_combined_cuts ────────────────────────────────────────────────────

std::vector<StoredCut> SDDPCutManager::build_combined_cuts(
    const PlanningLP& planning_lp) const
{
  std::vector<StoredCut> combined;
  const auto num_scenes = planning_lp.simulation().scene_count();
  for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
    const auto& cuts = m_scene_cuts_[scene_index];
    combined.insert(combined.end(), cuts.begin(), cuts.end());
  }
  return combined;
}

// ── save_cuts_for_iteration ────────────────────────────────────────────────

void SDDPCutManager::save_cuts_for_iteration(
    IterationIndex iteration_index,
    std::span<const uint8_t> scene_feasible,
    const SDDPOptions& options,
    PlanningLP& planning_lp,
    const LabelMaker& /*label_maker*/,
    const StrongIndexVector<SceneIndex,
                            StrongIndexVector<PhaseIndex, PhaseStateInfo>>&
    /*scene_phase_states*/,
    SDDPWorkPool* pool)
{
  if (options.cuts_output_file.empty()) {
    return;
  }

  const auto cut_dir =
      std::filesystem::path(options.cuts_output_file).parent_path();

  // Per-stage timing for the iter-end gap audit.  Each stage's
  // duration is reported in a single INFO line at the end so
  // operators can break down "post-iter housekeeping took X s" into
  // its components without rebuilding with TRACE logging on.
  using Clock = std::chrono::steady_clock;
  const auto elapsed_s = [](Clock::time_point start) noexcept
  { return std::chrono::duration<double>(Clock::now() - start).count(); };
  double dt_combined = 0.0;
  double dt_per_scene = 0.0;
  double dt_rename = 0.0;

  // Helper: save all cuts to a file
  const auto save_all =
      [&](const std::string& filepath) -> std::expected<void, Error>
  {
    // Always serialise from the per-scene union so feasibility cuts
    // (which live exclusively in `m_scene_cuts_` to avoid the
    // combined-vector mutex) are included regardless of the
    // `single_cut_storage` flag.  Under `single_cut_storage=false`
    // optimality cuts also live in `m_scene_cuts_` alongside the
    // combined vector, so the union view via `build_combined_cuts`
    // contains both types without duplication.
    const auto combined = build_combined_cuts(planning_lp);
    return save_cuts_parquet(combined, planning_lp, filepath);
  };

  // ── Save to a versioned file: sddp_cuts_<iter>.csv ──
  if (!cut_dir.empty()) {
    const auto t0 = Clock::now();
    const auto versioned_file =
        (cut_dir / std::format(sddp_file::versioned_cuts_fmt, iteration_index))
            .string();
    auto result = save_all(versioned_file);
    if (!result.has_value()) {
      SPDLOG_WARN("SDDP: could not save versioned cuts at iter {}: {}",
                  gtopt::uid_of(iteration_index),
                  result.error().message);
    }
    dt_combined = elapsed_s(t0);
  }

  const auto num_scenes = planning_lp.simulation().scene_count();
  const auto& scenes = planning_lp.simulation().scenes();

  // ── Save per-scene cuts (parallelised when a pool is available) ──
  //
  // Sequential cost on the large hydrothermal case case: ~16 sequential CSV
  // writes, dominated by per-cut label formatting; profiled at
  // 0.5–1 s/iter.  Dispatching them via the SDDP work pool overlaps
  // formatting + I/O across workers (the pool is otherwise idle in
  // this post-iter gap), reducing the wall to a single write's
  // duration.
  if (!cut_dir.empty()) {
    const auto t0 = Clock::now();
    if (pool != nullptr && num_scenes > Index {1}) {
      std::vector<std::future<std::expected<void, Error>>> futures;
      futures.reserve(static_cast<std::size_t>(num_scenes));
      for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
        const auto scene_uid = scenes[scene_index].uid();
        const auto cut_dir_str = cut_dir.string();
        // Capture by value/reference appropriately: per-scene cut
        // vectors are read-only here (no mutation by the writer);
        // `planning_lp` is also read-only for `save_scene_cuts_parquet`.
        auto fut = pool->submit(
            [this, scene_index, scene_uid, &planning_lp, cut_dir_str]
            {
              return save_scene_cuts_parquet(m_scene_cuts_[scene_index],
                                             scene_index,
                                             scene_uid,
                                             planning_lp,
                                             cut_dir_str);
            });
        if (fut.has_value()) {
          futures.push_back(std::move(*fut));
        }
      }
      for (auto& f : futures) {
        auto result = f.get();
        if (!result.has_value()) {
          SPDLOG_WARN("SDDP: could not save per-scene cuts at iter {}: {}",
                      gtopt::uid_of(iteration_index),
                      result.error().message);
          // Continue draining other futures rather than break — we
          // want every worker's result observed before we move on so
          // the pool's accounting and the `f.get()` blocking
          // semantics are honoured in order.
        }
      }
    } else {
      for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
        auto result = save_scene_cuts_parquet(m_scene_cuts_[scene_index],
                                              scene_index,
                                              scenes[scene_index].uid(),
                                              planning_lp,
                                              cut_dir.string());
        if (!result.has_value()) {
          SPDLOG_WARN("SDDP: could not save per-scene cuts at iter {}: {}",
                      gtopt::uid_of(iteration_index),
                      result.error().message);
          break;
        }
      }
    }
    dt_per_scene = elapsed_s(t0);
  }

  // Note (2026-05-14): the per-iter `sddp_state.csv` write was
  // removed.  Previously this block dumped LP state-variable
  // column solutions for real-time monitoring, but the file had
  // no readers anywhere in the codebase (recovery / hot-start
  // reconstruct from the cuts, which ARE versioned).  The
  // versioned `sddp_state_<iter>.csv` had already been retired
  // earlier for the same reason plus the cumulative I/O cost
  // (~8 GB/run on the large case); removing the latest-only write
  // completes the cleanup.

  // ── Rename cut files for infeasible scenes ──
  {
    const auto t0 = Clock::now();
    for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
      if (scene_feasible[scene_index] != 0U) {
        continue;
      }
      if (cut_dir.empty()) {
        continue;
      }
      const auto suid = scenes[scene_index].uid();
      const auto scene_file =
          cut_dir / std::format(sddp_file::scene_cuts_fmt, suid);
      const auto error_file =
          cut_dir / std::format(sddp_file::error_scene_cuts_fmt, suid);
      std::error_code ec;
      if (std::filesystem::exists(scene_file, ec)) {
        std::filesystem::rename(scene_file, error_file, ec);
        if (!ec) {
          SPDLOG_TRACE("SDDP: renamed cut file for infeasible scene {} to {}",
                       scene_index,
                       error_file.string());
        }
      }
    }
    dt_rename = elapsed_s(t0);
  }

  const auto dt_total = dt_combined + dt_per_scene + dt_rename;
  SPDLOG_INFO(
      "SDDP Iter [i{}]: save_cuts_for_iteration {:.2f}s "
      "— combined={:.2f}s per_scene={:.2f}s rename={:.3f}s "
      "(parallel={})",
      gtopt::uid_of(iteration_index),
      dt_total,
      dt_combined,
      dt_per_scene,
      dt_rename,
      pool != nullptr ? "yes" : "no");
}

}  // namespace gtopt
