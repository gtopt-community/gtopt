/**
 * @file      sddp_method_cut_store.cpp
 * @brief     SDDPMethod cut-store helpers + cut/state persistence
 * @date      2026-04-28
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Sibling translation unit of ``sddp_method.cpp``; carries a
 * focused subset of ``SDDPMethod``'s member functions to keep
 * each TU under ~700 LoC.  Split landed in commit referenced by
 * Phase B of the SDDP source-hygiene refactor.  See
 * ``include/gtopt/sddp_method.hpp`` for the class declaration
 * and ``source/sddp_method.cpp`` for the constructor / solver
 * lifecycle helpers.
 */

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <format>
#include <limits>
#include <map>
#include <ranges>
#include <set>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtopt/as_label.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/cut_audit_lp.hpp>
#include <gtopt/cut_dominance_filter.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/lp_debug_writer.hpp>
#include <gtopt/memory_compress.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_cut_io.hpp>
#include <gtopt/sddp_cut_sharing.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_pool.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/solver_status.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

void SDDPMethod::clear_stored_cuts() noexcept
{
  m_cut_store_.clear();
}

void SDDPMethod::forget_first_cuts(std::ptrdiff_t count)
{
  m_cut_store_.forget_first_cuts(count, planning_lp());
}

// ── Initialisation ──────────────────────────────────────────────────────────

void SDDPMethod::store_cut(SceneIndex scene_index,
                           PhaseIndex src_phase_index,
                           const SparseRow& cut,
                           CutType type,
                           RowIndex row)
{
  // No `record_cut_row` call here — the unified free function
  // `add_cut_row` (declared in <gtopt/sddp_types.hpp>) is the single
  // owner of low-memory replay registration, and every cut-install
  // site now routes through it.  `store_cut` is pure SDDP-level
  // persistence (pushes into `m_cut_store_` for later CSV/JSON save,
  // rolling-window prune, and cut-file replay).  Recording twice
  // would silently register the same row on `m_active_cuts_`,
  // inflating replay cost without changing LP semantics.
  m_cut_store_.store_cut(scene_index,
                         src_phase_index,
                         cut,
                         type,
                         row,
                         uid_of(scene_index),
                         uid_of(src_phase_index));
}

bool SDDPMethod::is_duplicate_optimality_cut(SceneIndex scene_index,
                                             PhaseIndex dest_phase_index,
                                             const SparseRow& cut) const
{
  // The shared / averaged cuts of an iteration are built from the cuts
  // each scene stored in it (`share_cuts_for_phase`): a skipped cut
  // would be missing there.  Dedup only without cross-scene sharing.
  // `stateless` (default): only the constant cuts of a problem without
  // state variables, rebuilt identically every iteration.
  if (m_options_.cut_dedup == CutDedupMode::off
      || (m_options_.cut_dedup == CutDedupMode::stateless && !m_no_state_links_)
      || (planning_lp().simulation().scene_count() > 1
          && m_options_.cut_sharing != CutSharingMode::none))
  {
    return false;
  }
  const auto phase_uid = uid_of(dest_phase_index);
  return std::ranges::any_of(
      m_cut_store_.at(scene_index),
      [&](const StoredCut& sc)
      { return same_stored_cut(cut, CutType::Optimality, phase_uid, sc); });
}

// ── Helper: resolve an LP via the work pool (avoids naked direct calls) ─────

void SDDPMethod::share_cuts_for_phase(
    PhaseIndex phase_index,
    const StrongIndexVector<SceneIndex, std::vector<SparseRow>>& scene_cuts,
    IterationIndex iteration_index)
{
  gtopt::share_cuts_for_phase(phase_index,
                              scene_cuts,
                              m_options_.cut_sharing,
                              planning_lp(),
                              iteration_index,
                              m_options_.scene_share_groups);
}

// ── Cut pruning ─────────────────────────────────────────────────────────────

void SDDPMethod::prune_inactive_cuts()
{
  m_cut_store_.prune_inactive_cuts(
      m_options_, planning_lp(), m_scene_phase_states_);
}

// ── Cut capping ─────────────────────────────────────────────────────────────

void SDDPMethod::cap_stored_cuts()
{
  m_cut_store_.cap_stored_cuts(m_options_, planning_lp());
}

// ── Dominated-cut filter ("fase A", exact) ───────────────────
void SDDPMethod::sweep_dominance_filter(IterationIndex current_iteration)
{
  const auto min_cell_cuts = std::max(0, m_options_.cut_filter_min_cell_cuts);
  const auto keep_recent = std::max(0, m_options_.cut_filter_keep_recent_iters);
  const double tol = m_options_.cut_filter_tol;

  const auto phase_map = build_phase_uid_map(planning_lp());

  // ── Enumerate the cells holding stored optimality cuts ──
  // A cut lives on the LP cell of its OWNING scene and its phase_uid
  // (same convention as `SDDPCutManager::forget_cuts`).  Feasibility
  // cuts are never candidates (fase 2 of the issue); boundary cuts are
  // model data and do not live in the store at all.
  using ScenePhaseKey = std::pair<SceneIndex, PhaseIndex>;
  std::map<ScenePhaseKey, std::vector<const StoredCut*>> cell_cuts;
  for (auto&& [si, sc] : enumerate<SceneIndex>(m_cut_store_.scene_cuts())) {
    for (const auto& cut : sc) {
      if (cut.type != CutType::Optimality) {
        continue;
      }
      const auto pit = phase_map.find(cut.phase_uid);
      if (pit == phase_map.end()) {
        continue;
      }
      cell_cuts[{si, pit->second}].push_back(&cut);
    }
  }

  std::vector<ScenePhaseKey> eligible;
  eligible.reserve(cell_cuts.size());
  for (const auto& [key, cuts] : cell_cuts) {
    if (static_cast<int>(std::ssize(cuts)) > min_cell_cuts) {
      eligible.push_back(key);
    }
  }
  if (eligible.empty()) {
    return;
  }

  // Round-robin: each trigger sweeps exactly one over-threshold cell.
  const auto cell_key = eligible[m_cut_filter_cursor_ % eligible.size()];
  ++m_cut_filter_cursor_;
  const auto scene_index = cell_key.first;
  const auto phase_index = cell_key.second;
  const auto& cell = cell_cuts.at(cell_key);

  // ── Candidates: old-enough cuts with a unit-α normalisation ──
  // The recent window both protects the still-tightening tail and
  // guarantees a cut is never filtered in the iteration that created
  // it.  Cuts inherited from a hot start may carry iteration indices
  // ABOVE the current one; they stay outside the window (never
  // deletable) — the conservative choice for fase A.
  const auto current = static_cast<Index>(current_iteration);
  struct Candidate
  {
    const StoredCut* cut {};
    std::vector<std::pair<ColIndex, double>> slopes_sink {};
    DominanceCutView view {};
  };
  std::vector<Candidate> candidates;
  candidates.reserve(cell.size());
  for (const StoredCut* cut : cell) {
    if (static_cast<Index>(cut->iteration_index) + keep_recent > current) {
      continue;
    }
    Candidate c {.cut = cut};
    if (auto view = make_dominance_cut_view(*cut, c.slopes_sink)) {
      c.view = *view;
      candidates.push_back(std::move(c));
    }
  }
  const auto n_candidates = std::ssize(candidates);
  if (n_candidates < 2) {
    return;
  }

  // ── Frozen state box of the cell (outgoing StateVarLink bounds) ──
  // Same box the strengthened-cut validity argument and
  // `cut_coeff_filter` already rely on; the install-time invariant
  // (`check_cut_drop_box`) guarantees no column bound ever widens past
  // it.  A cut slope on a column without a link has no box: the §3.1
  // test then reports the pair as not comparable and both cuts stay.
  const auto& links =
      m_scene_phase_states_[scene_index][phase_index].outgoing_links;
  std::vector<std::pair<ColIndex, std::pair<double, double>>> boxes;
  boxes.reserve(links.size());
  bool non_negative_domain = true;
  for (const auto& link : links) {
    boxes.emplace_back(link.source_col,
                       std::pair {link.source_low, link.source_upp});
    if (link.source_low < 0.0) {
      non_negative_domain = false;
    }
  }
  std::ranges::sort(boxes, {}, &decltype(boxes)::value_type::first);
  const auto bounds = [&boxes](ColIndex col) -> std::pair<double, double>
  {
    const auto it = std::ranges::lower_bound(
        boxes, col, {}, &decltype(boxes)::value_type::first);
    if (it == boxes.end() || it->first != col) {
      return {std::numeric_limits<double>::infinity(),
              std::numeric_limits<double>::infinity()};
    }
    return it->second;
  };

  // ── §3.2 exact-parallel pass (slope-hash buckets) ──
  // Same-slope cuts dominate by intercept alone, on the whole space —
  // box-free.  Hash collisions are re-verified with the exact test
  // before any deletion.
  std::vector<bool> dominated(static_cast<std::size_t>(n_candidates), false);
  {
    std::unordered_map<uint64_t, std::vector<std::size_t>> buckets;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
      buckets[slope_pattern_hash(candidates[i].view.slopes)].push_back(i);
    }
    for (auto& entry : buckets) {
      auto& bucket = entry.second;
      if (bucket.size() < 2) {
        continue;
      }
      // Sort so family grouping and the dominator tie-break below do
      // not depend on the hash table's iteration order.
      std::ranges::sort(bucket);
      std::vector<std::vector<std::size_t>> families;
      for (const std::size_t i : bucket) {
        bool placed = false;
        for (auto& family : families) {
          if (exactly_parallel(candidates[family.front()].view,
                               candidates[i].view))
          {
            family.push_back(i);
            placed = true;
            break;
          }
        }
        if (!placed) {
          families.push_back({i});
        }
      }
      for (const auto& family : families) {
        if (family.size() < 2) {
          continue;
        }
        // The max-rhs member (first on tie — deterministic) dominates
        // every other member of the family.
        const auto dom_it = std::ranges::max_element(
            family,
            [&](std::size_t a, std::size_t b)
            { return candidates[a].view.rhs < candidates[b].view.rhs; });
        for (const std::size_t i : family) {
          if (i != *dom_it
              && candidates[*dom_it].view.rhs >= candidates[i].view.rhs - tol)
          {
            dominated[i] = true;
          }
        }
      }
    }
  }

  // ── §3.3 / §3.1 pass on the survivors ──
  // Greedy in decreasing rhs: a survivor not dominated by any kept cut
  // becomes a keeper.  A keeper later dominated by some other cut would
  // only cost pruning ratio, never exactness — deletion is per-pair.
  std::vector<std::size_t> survivors;
  survivors.reserve(candidates.size());
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    if (!dominated[i]) {
      survivors.push_back(i);
    }
  }
  std::ranges::sort(
      survivors,
      [&](std::size_t a, std::size_t b)
      { return candidates[a].view.rhs > candidates[b].view.rhs; });
  std::vector<std::size_t> keepers;
  for (const std::size_t i : survivors) {
    const auto& cand = candidates[i].view;
    bool is_dominated = false;
    for (const std::size_t kk : keepers) {
      const auto& keeper = candidates[kk].view;
      if (non_negative_domain && ortant_dominates(keeper, cand, tol)) {
        is_dominated = true;
        break;
      }
      const auto margin = box_dominance_margin(keeper, cand, bounds);
      if (margin.has_value() && *margin >= -tol) {
        is_dominated = true;
        break;
      }
    }
    if (is_dominated) {
      dominated[i] = true;
    } else {
      keepers.push_back(i);
    }
  }

  const auto n_dominated = std::ranges::count(dominated, true);
  const auto& sim = planning_lp().simulation();
  if (n_dominated == 0) {
    SPDLOG_INFO(
        "SDDP cut filter [i{}]: cell (scene {}, phase {}) swept: {} "
        "candidates, 0 dominated — all kept",
        gtopt::uid_of(current_iteration),
        sim.uid_of(scene_index),
        sim.uid_of(phase_index),
        n_candidates);
    return;
  }

  // ── Delete ONLY through the proven forget_cuts path ──
  // (LP row deletion + store erase + `record_cut_deletion`, consistent
  // with low-memory replay — the same vía as inherited-cut forgetting.)
  std::set<CutKey> keys;
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    if (dominated[i]) {
      keys.insert(candidates[i].cut->key());
    }
  }
  const auto n_removed = m_cut_store_.forget_cuts(keys, planning_lp());

  SPDLOG_INFO(
      "SDDP cut filter [i{}]: cell (scene {}, phase {}) swept: {} "
      "candidates, {} dominated (rho={:.3f}), {} kept — exact, LB "
      "unchanged (dLB=0)",
      gtopt::uid_of(current_iteration),
      sim.uid_of(scene_index),
      sim.uid_of(phase_index),
      n_candidates,
      n_removed,
      static_cast<double>(n_removed) / static_cast<double>(n_candidates),
      n_candidates - n_removed);
}

std::vector<StoredCut> SDDPMethod::build_combined_cuts() const
{
  return m_cut_store_.build_combined_cuts(planning_lp());
}

// ── Cut persistence (delegated to sddp_cut_io.hpp free functions) ───────────

auto SDDPMethod::save_cuts(const std::string& filepath) const
    -> std::expected<void, Error>
{
  // Single source of truth: build the combined view from per-scene
  // vectors.  The `single_cut_storage` option is no longer load-
  // bearing for storage (only per-scene vectors exist); kept in the
  // options struct for backward compatibility.
  const auto combined = m_cut_store_.build_combined_cuts(planning_lp());
  // Provenance manifest embedded in the Parquet file
  // (`integrity_options.cut_parquet_manifest`, unset = cut_text_output):
  // the same format-independent payload hash as the text twin.
  const auto& integrity = planning_lp().planning().options.integrity_options;
  // The final combined cut file is a critical output.
  CutParquetWriteOptions extras;
  extras.file_class = fio::FileClass::critical;
  if (integrity.cut_parquet_manifest.value_or(
          integrity.cut_text_output.value_or(
              DefaultRef<Bool> {"integrity", "cut-text-output"})))
  {
    extras.manifest_json = cuts::parquet_cut_manifest_json(
        combined, planning_lp(), filepath, "sddp");
  }
  auto saved = save_cuts_parquet(
      combined, planning_lp(), filepath, /*append_mode=*/false, extras);
  // Auditable text twin (`integrity_options.cut_text_output`):
  // `<stem>.csv` + `<stem>.csv.manifest.json` next to the Parquet file.
  if (saved
      && planning_lp()
             .planning()
             .options.integrity_options.cut_text_output.value_or(
                 DefaultRef<Bool> {"integrity", "cut-text-output"}))
  {
    auto csv = std::filesystem::path {filepath};
    csv.replace_extension(".csv");
    if (auto r = cuts::export_text_cuts(combined, planning_lp(), csv, "sddp");
        !r)
    {
      return std::unexpected(std::move(r.error()));
    }
  }
  return saved;
}

auto SDDPMethod::save_scene_cuts(SceneIndex scene_index,
                                 const std::string& directory) const
    -> std::expected<void, Error>
{
  return save_scene_cuts_parquet(m_cut_store_.at(scene_index).cuts(),
                                 scene_index,
                                 uid_of(scene_index),
                                 planning_lp(),
                                 directory);
}

auto SDDPMethod::save_all_scene_cuts(const std::string& directory) const
    -> std::expected<void, Error>
{
  const auto num_scenes = planning_lp().simulation().scene_count();

  for (const auto scene_index : iota_range<SceneIndex>(0, num_scenes)) {
    auto result = save_scene_cuts(scene_index, directory);
    if (!result.has_value()) {
      return result;
    }
  }
  return {};
}

auto SDDPMethod::load_cuts(const std::string& filepath,
                           const CutLoadOptions& load_opts,
                           std::string_view log_context,
                           const CutSealKey* expect_seal)
    -> std::expected<CutLoadResult, Error>
{
  if (auto err = nonanticipative_cut_load_error(
          planning_lp().simulation(),
          std::format("loading cuts from '{}'", filepath)))
  {
    return std::unexpected(std::move(*err));
  }
  if (auto err = multi_scenario_cut_load_error(
          planning_lp().simulation(),
          std::format("loading cuts from '{}'", filepath)))
  {
    return std::unexpected(std::move(*err));
  }
  // Ensure ``m_cut_store_`` is sized before passing it as the
  // ``cut_store`` argument to ``load_cuts_parquet`` — without this,
  // callers that invoke ``load_cuts`` directly on a freshly-constructed
  // ``SDDPMethod`` (the round-trip tests in ``test_sddp_cut_io.cpp``)
  // hit a ``m_scene_cuts_[scene_index]`` out-of-bounds inside
  // ``SDDPCutManager::store_cut``.  Cannot call ``ensure_initialized``
  // here: ``initialize_solver`` itself calls ``load_cuts`` for the
  // normal hot-start path, so we'd recurse infinitely.  Size the
  // per-scene grid lazily; the normal solve path already sized it
  // (idempotent).
  const auto num_scenes = planning_lp().simulation().scene_count();
  if (std::ssize(m_cut_store_.scene_cuts()) < num_scenes) {
    m_cut_store_.resize_scenes(num_scenes);
  }
  // Pass the cut manager so loaded cuts are also stored in the
  // per-scene vectors — without this, ``forget_first_cuts(N)`` would
  // walk an empty store at the top of the level and delete the
  // wrong LP rows (root cause of the cascade + compress-mode crash
  // observed when ``inherit_optimality_cuts > 0``).
  auto result = load_cuts_parquet(planning_lp(),
                                  filepath,
                                  m_options_.scale_alpha,
                                  m_label_maker_,
                                  &m_scene_phase_states_,
                                  &m_cut_store_,
                                  load_opts,
                                  expect_seal);
  if (result.has_value() && cut_transfer_needs_report(*result)) {
    // One prominent block per load.  Escalates to ERROR when more than
    // `max_lost_fraction` of the cuts did not transfer: the receiving
    // LP then inherits almost nothing (and a missing-key `drop` mode
    // may be over-tightening what it kept).
    const auto report = format_cut_transfer_report(*result);
    if (result->lost_fraction() > load_opts.max_lost_fraction) {
      SPDLOG_ERROR(
          "{}: ======== {:.0f}% OF THE INHERITED CUTS ARE LOST (limit "
          "{:.0f}%): this LP inherits almost nothing ========\n    {}\n    "
          "{} (from {})\n    fix the state keys (stable uids / names) or "
          "give the transition a state map",
          log_context,
          100.0 * result->lost_fraction(),
          100.0 * load_opts.max_lost_fraction,
          report,
          format_missing_key_summary(*result),
          filepath);
    } else {
      SPDLOG_WARN(
          "{}: inherited-cut transfer (from {})\n    {}{}",
          log_context,
          filepath,
          report,
          result->cuts_with_missing_keys > 0
              ? std::format("\n    {}", format_missing_key_summary(*result))
              : std::string {});
    }
  }
  // Keep m_iteration_offset_ coherent with whatever was just loaded: the
  // first newly-generated cut must have an iteration_index strictly
  // greater than every loaded one, otherwise save_cuts_for_iteration
  // would stack two cuts under the same index in m_cut_store_.
  if (result.has_value() && result->count > 0) {
    m_iteration_offset_ =
        std::max(m_iteration_offset_, next(result->max_iteration));
  }
  return result;
}

auto SDDPMethod::load_scene_cuts_from_directory(const std::string& directory)
    -> std::expected<CutLoadResult, Error>
{
  if (auto err = nonanticipative_cut_load_error(
          planning_lp().simulation(),
          std::format("loading cuts from directory '{}'", directory)))
  {
    return std::unexpected(std::move(*err));
  }
  // A directory without cut files has nothing to refuse (the first run of a
  // `--hot-start` command line starts cold).
  if (has_scene_cut_files(directory)) {
    if (auto err = multi_scenario_cut_load_error(
            planning_lp().simulation(),
            std::format("loading cuts from directory '{}'", directory)))
    {
      return std::unexpected(std::move(*err));
    }
  }
  // record the loaded cuts in the store so a `replace`
  // save and the cascade transition keep them.  Not under `append`: the
  // combined file already holds them and the append sibling would repeat
  // them.
  const bool persist = m_options_.hot_start_cuts_persist
      && m_options_.cut_recovery_mode != HotStartMode::append;
  // Sized lazily, as in `load_cuts` (direct callers on a fresh method).
  if (const auto num_scenes = planning_lp().simulation().scene_count();
      persist && std::ssize(m_cut_store_.scene_cuts()) < num_scenes)
  {
    m_cut_store_.resize_scenes(num_scenes);
  }
  return gtopt::load_scene_cuts_from_directory_parquet(
      planning_lp(),
      directory,
      m_options_.scale_alpha,
      m_label_maker_,
      &m_scene_phase_states_,
      persist ? &m_cut_store_ : nullptr);
}

auto SDDPMethod::load_boundary_cuts(const std::string& filepath)
    -> std::expected<CutLoadResult, Error>
{
  if (auto err = nonanticipative_cut_load_error(
          planning_lp().simulation(),
          std::format("boundary cuts '{}'", filepath)))
  {
    return std::unexpected(std::move(*err));
  }
  return load_boundary_cuts_csv(planning_lp(),
                                filepath,
                                m_options_,
                                m_label_maker_,
                                m_scene_phase_states_);
}

// `SDDPMethod::save_state` was removed (2026-05-14) along with the
// underlying `save_state_csv` writer — no caller (recovery /
// hot-start / cascade) reads the resulting `sddp_state.csv`; policy
// state is reconstructed from the versioned cut files instead.

// ── Monitoring API ───────────────────────────────────────────────────────────
// Implementation moved to sddp_monitor.cpp (write_solver_status free fn).
// maybe_write_api_status below builds the snapshot and delegates.

// ─── Private helper method implementations ───────────────────────────────────

}  // namespace gtopt
