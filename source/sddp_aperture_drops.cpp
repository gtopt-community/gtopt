/**
 * @file      sddp_aperture_drops.cpp
 * @brief     Cross-iteration bookkeeping of dropped (infeasible) apertures
 * @date      2026-11-24
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <format>
#include <limits>
#include <numeric>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/logging.hpp>
#include <gtopt/saturating.hpp>
#include <gtopt/sddp_aperture_drops.hpp>

namespace gtopt
{

namespace
{

[[nodiscard]] auto top_by_drops(const std::map<uid_t, int>& counts,
                                std::size_t top_n)
    -> std::vector<ApertureDropCount>
{
  std::vector<ApertureDropCount> out;
  out.reserve(counts.size());
  for (const auto& [uid, drops] : counts) {
    if (drops > 0) {
      out.push_back(ApertureDropCount {
          .uid = uid,
          .drops = drops,
      });
    }
  }
  // Most drops first; ties by ascending uid (deterministic output).
  std::ranges::sort(
      out,
      [](const ApertureDropCount& a, const ApertureDropCount& b)
      { return a.drops != b.drops ? a.drops > b.drops : a.uid < b.uid; });
  if (out.size() > top_n) {
    out.resize(top_n);
  }
  return out;
}

[[nodiscard]] auto format_top(const std::vector<ApertureDropCount>& top,
                              char tag) -> std::string
{
  std::string s;
  for (const auto& e : top) {
    if (!s.empty()) {
      s += ", ";
    }
    s += std::format("{}{} ({})", tag, e.uid, e.drops);
  }
  return s.empty() ? std::string {"-"} : s;
}

[[nodiscard]] auto format_iteration(const ApertureIterationCounts& c)
    -> std::string
{
  auto out = std::format("i{} {}/{} dropped ({} infeasible, {} failed)",
                         uid_of(c.iteration_index),
                         c.dropped(),
                         c.solves,
                         c.infeasible,
                         c.failed);
  if (c.fcuts > 0 || c.fcut_fallbacks > 0) {
    out += std::format(
        ", {} feasibility cut(s), {} fallback(s)", c.fcuts, c.fcut_fallbacks);
  }
  if (c.fcuts_relaxed > 0 || c.relax_capped > 0) {
    out += std::format(", {} relaxed cut(s), {} at the repeat cap",
                       c.fcuts_relaxed,
                       c.relax_capped);
  }
  if (c.valued_elastic > 0 || c.valued_stale > 0) {
    out += std::format(", {} failed valued (elastic), {} (stale)",
                       c.valued_elastic,
                       c.valued_stale);
  }
  if (c.valued_wettest > 0) {
    out += std::format(", {} failed filled (wettest)", c.valued_wettest);
  }
  if (c.reforwards > 0 || c.fcut_capped > 0) {
    out += std::format(
        ", {} re-forward(s), {} capped cell(s)", c.reforwards, c.fcut_capped);
  }
  if (c.lb_cuts > 0 || c.skipped_cuts > 0 || c.renormalised_cuts > 0) {
    out += std::format(
        ", expected cuts: {} lower-bound, {} skipped, {} renormalised",
        c.lb_cuts,
        c.skipped_cuts,
        c.renormalised_cuts);
  }
  return out;
}

}  // namespace

void ApertureSummary::accumulate(const ApertureSummary& other)
{
  const bool was_empty = solves == 0 && dropped() == 0 && fcuts == 0;
  // Whole-run (cascade) totals: saturate instead of overflowing `int`.
  solves = gtopt::add_sat(solves, other.solves);
  infeasible = gtopt::add_sat(infeasible, other.infeasible);
  failed = gtopt::add_sat(failed, other.failed);
  fcuts = gtopt::add_sat(fcuts, other.fcuts);
  fcut_fallbacks = gtopt::add_sat(fcut_fallbacks, other.fcut_fallbacks);
  reforwards = gtopt::add_sat(reforwards, other.reforwards);
  reforwards_full = gtopt::add_sat(reforwards_full, other.reforwards_full);
  reforward_failures =
      gtopt::add_sat(reforward_failures, other.reforward_failures);
  fcut_capped = gtopt::add_sat(fcut_capped, other.fcut_capped);
  fcuts_relaxed = gtopt::add_sat(fcuts_relaxed, other.fcuts_relaxed);
  relax_capped = gtopt::add_sat(relax_capped, other.relax_capped);
  valued_elastic = gtopt::add_sat(valued_elastic, other.valued_elastic);
  valued_stale = gtopt::add_sat(valued_stale, other.valued_stale);
  valued_wettest = gtopt::add_sat(valued_wettest, other.valued_wettest);
  lb_cuts = gtopt::add_sat(lb_cuts, other.lb_cuts);
  skipped_cuts = gtopt::add_sat(skipped_cuts, other.skipped_cuts);
  renormalised_cuts =
      gtopt::add_sat(renormalised_cuts, other.renormalised_cuts);
  switched_to_hard = gtopt::add_sat(switched_to_hard, other.switched_to_hard);
  iterations = gtopt::add_sat(iterations, other.iterations);
  distinct_dropped = gtopt::add_sat(distinct_dropped, other.distinct_dropped);
  persistent = gtopt::add_sat(persistent, other.persistent);
  dropped_in_last_iteration = other.dropped_in_last_iteration;
  if (was_empty) {
    first = other.first;
    top_phases = other.top_phases;
    top_apertures = other.top_apertures;
  }
  if (other.last.has_value()) {
    last = other.last;
  }
}

ApertureDropRecord ApertureDropTracker::record(
    SceneUid scene_uid,
    PhaseUid phase_uid,
    IterationIndex iteration_index,
    int n_solves,
    std::span<const ApertureDrop> drops)
{
  ApertureDropRecord out;
  if (n_solves <= 0 && drops.empty()) {
    return out;
  }

  const auto scene = static_cast<uid_t>(scene_uid);
  const auto phase = static_cast<uid_t>(phase_uid);
  const auto iter = static_cast<int>(iteration_index);

  const std::scoped_lock lock(m_mutex_);
  auto& counts = m_iteration_counts_[iter];
  counts.iteration_index = iteration_index;
  const int cell_solves = std::max(n_solves, static_cast<int>(drops.size()));
  counts.solves += cell_solves;
  m_scene_iteration_solves_[SceneIterKey {scene, iter}] += cell_solves;

  bool all_escalated = std::ranges::any_of(
      drops, [](const ApertureDrop& d) { return !d.feasibility_cut; });
  int counted = 0;
  std::vector<Uid> soft_counted;
  // A triple turns hard at most once; report it in `newly_hard`.
  const auto mark_hard = [&](const TripleKey& key, Uid ap)
  {
    if (m_hard_.insert(key).second) {
      const auto it = m_infeasible_drops_.find(key);
      out.newly_hard.push_back(HardApertureSwitch {
          .aperture_uid = ap,
          .drops = it == m_infeasible_drops_.end() ? 0 : it->second,
      });
    }
  };
  for (const auto& drop : drops) {
    const TripleKey key {scene, phase, drop.aperture_uid};
    if (drop.infeasible || drop.feasibility_cut) {
      // Every proven-infeasible solve, cut or not: the repetition
      // counter k of `aperture_fcut_eps`.
      ++m_infeasible_repeats_[key];
    }
    if (drop.fcut_relaxed) {
      ++counts.fcuts_relaxed;
    }
    if (drop.relax_capped) {
      ++counts.relax_capped;
    }
    if (drop.feasibility_cut || drop.fcut_fallback) {
      // A cut was attempted: the triple is hard (N = 0, or a switch
      // recorded earlier).
      mark_hard(key, drop.aperture_uid);
    }
    counts.valued_wettest += drop.valued_wettest ? 1 : 0;
    if (drop.valued_elastic || drop.valued_stale
        || (drop.valued_wettest && !drop.feasibility_cut))
    {
      // `aperture_failure_value`: kept at full probability with a valid
      // value cut — not a drop, no streak.  (A wettest-filled aperture
      // WITH a feasibility cut is counted as a feasibility cut below.)
      counts.valued_elastic += drop.valued_elastic ? 1 : 0;
      counts.valued_stale += drop.valued_stale ? 1 : 0;
      // A valued proven infeasibility in the soft window still counts
      // toward the switch to feasibility cuts (`aperture_fcut_after_drops`):
      // valuing it must not keep the aperture off the fcut route.  Once
      // per triple and record (memo duplicates of one cell).
      if (drop.infeasible && !drop.fcut_fallback
          && !std::ranges::contains(soft_counted, drop.aperture_uid))
      {
        soft_counted.push_back(drop.aperture_uid);
        const int n = ++m_infeasible_drops_[key];
        if (m_hard_after_.has_value() && n >= *m_hard_after_) {
          mark_hard(key, drop.aperture_uid);
        }
      }
      continue;
    }
    if (drop.feasibility_cut) {
      // Replaced by a feasibility cut: not a drop, no streak.
      ++counts.fcuts;
      ++m_scene_iteration_fcuts_[SceneIterKey {scene, iter}];
      continue;
    }
    auto& streak = m_streaks_[TripleKey {scene, phase, drop.aperture_uid}];
    if (streak.last_iteration == iter) {
      // Duplicate record within the same iteration — count once.
      all_escalated = all_escalated && streak.escalated;
      continue;
    }
    const bool was_escalated = streak.escalated;
    const bool continues = streak.last_iteration == iter - 1;
    streak.consecutive = continues ? streak.consecutive + 1 : 1;
    streak.infeasible = (continues && streak.infeasible) || drop.infeasible;
    streak.last_iteration = iter;
    ++counted;
    if (drop.infeasible) {
      ++counts.infeasible;
    } else {
      ++counts.failed;
    }
    if (drop.fcut_fallback) {
      ++counts.fcut_fallbacks;
    }
    if (drop.infeasible && !drop.fcut_fallback) {
      // Soft handling of a proven-infeasible aperture: one step closer
      // to the switch to feasibility cuts.
      const int n = ++m_infeasible_drops_[key];
      if (m_hard_after_.has_value() && n >= *m_hard_after_) {
        mark_hard(key, drop.aperture_uid);
      }
    }
    ++m_phase_drops_[phase];
    ++m_aperture_drops_[drop.aperture_uid];

    if (!streak.escalated && streak.consecutive >= m_warn_after_) {
      streak.escalated = true;
      ++m_persistent_count_;
      out.newly_persistent.push_back(PersistentApertureDrop {
          .aperture_uid = drop.aperture_uid,
          .consecutive = streak.consecutive,
          .infeasible = streak.infeasible,
      });
    }
    all_escalated = all_escalated && was_escalated;
  }

  if (counted > 0) {
    m_scene_iteration_drops_[SceneIterKey {scene, iter}] += counted;
    m_total_drops_ = gtopt::add_sat(m_total_drops_, counted);
  }
  out.all_already_persistent = all_escalated;
  return out;
}

ApertureDropRecord ApertureDropTracker::record(
    SceneUid scene_uid,
    PhaseUid phase_uid,
    IterationIndex iteration_index,
    std::span<const Uid> dropped_apertures)
{
  std::vector<ApertureDrop> drops;
  drops.reserve(dropped_apertures.size());
  for (const auto ap : dropped_apertures) {
    drops.push_back(ApertureDrop {
        .aperture_uid = ap,
        .infeasible = true,
    });
  }
  return record(scene_uid,
                phase_uid,
                iteration_index,
                static_cast<int>(drops.size()),
                drops);
}

int ApertureDropTracker::drops_in_iteration(
    IterationIndex iteration_index) const
{
  const std::scoped_lock lock(m_mutex_);
  const auto it = m_iteration_counts_.find(static_cast<int>(iteration_index));
  return it == m_iteration_counts_.end() ? 0 : it->second.dropped();
}

std::vector<std::pair<uid_t, uid_t>> ApertureDropTracker::dropped_cells(
    IterationIndex iteration_index) const
{
  const auto iter = static_cast<int>(iteration_index);
  const std::scoped_lock lock(m_mutex_);
  std::vector<std::pair<uid_t, uid_t>> out;
  // The keys are sorted by (scene, phase, aperture): equal cells adjoin.
  for (const auto& [key, streak] : m_streaks_) {
    const std::pair cell {std::get<0>(key), std::get<1>(key)};
    if (streak.last_iteration == iter && (out.empty() || out.back() != cell)) {
      out.push_back(cell);
    }
  }
  return out;
}

int ApertureDropTracker::fcuts_in_iteration(
    IterationIndex iteration_index) const
{
  const std::scoped_lock lock(m_mutex_);
  const auto it = m_iteration_counts_.find(static_cast<int>(iteration_index));
  return it == m_iteration_counts_.end() ? 0 : it->second.fcuts;
}

void ApertureDropTracker::record_reforward(IterationIndex iteration_index,
                                           bool full,
                                           bool ok)
{
  const std::scoped_lock lock(m_mutex_);
  auto& counts = m_iteration_counts_[static_cast<int>(iteration_index)];
  counts.iteration_index = iteration_index;
  ++counts.reforwards;
  if (full) {
    ++counts.reforwards_full;
  }
  if (!ok) {
    ++counts.reforward_failures;
  }
}

void ApertureDropTracker::record_fcut_capped(IterationIndex iteration_index)
{
  const std::scoped_lock lock(m_mutex_);
  auto& counts = m_iteration_counts_[static_cast<int>(iteration_index)];
  counts.iteration_index = iteration_index;
  ++counts.fcut_capped;
}

bool ApertureDropTracker::record_drop_cut(IterationIndex iteration_index,
                                          ApertureDropCutOutcome outcome)
{
  if (outcome == ApertureDropCutOutcome::none) {
    return false;
  }
  const std::scoped_lock lock(m_mutex_);
  auto& counts = m_iteration_counts_[static_cast<int>(iteration_index)];
  counts.iteration_index = iteration_index;
  switch (outcome) {
    case ApertureDropCutOutcome::lower_bound:
      ++counts.lb_cuts;
      return false;
    case ApertureDropCutOutcome::skipped:
    case ApertureDropCutOutcome::skipped_no_bound:
      ++counts.skipped_cuts;
      return false;
    case ApertureDropCutOutcome::renormalised:
      ++counts.renormalised_cuts;
      return !std::exchange(m_renormalised_warned_, true);
    case ApertureDropCutOutcome::none:
      break;
  }
  return false;
}

ApertureIterationCounts ApertureDropTracker::iteration_counts(
    IterationIndex iteration_index) const
{
  const std::scoped_lock lock(m_mutex_);
  const auto it = m_iteration_counts_.find(static_cast<int>(iteration_index));
  if (it == m_iteration_counts_.end()) {
    return ApertureIterationCounts {.iteration_index = iteration_index};
  }
  return it->second;
}

int ApertureDropTracker::scene_drops_in_iteration(
    SceneUid scene_uid, IterationIndex iteration_index) const
{
  const std::scoped_lock lock(m_mutex_);
  const auto it = m_scene_iteration_drops_.find(SceneIterKey {
      static_cast<uid_t>(scene_uid),
      static_cast<int>(iteration_index),
  });
  return it == m_scene_iteration_drops_.end() ? 0 : it->second;
}

std::vector<Uid> ApertureDropTracker::hard_apertures(SceneUid scene_uid,
                                                     PhaseUid phase_uid) const
{
  const auto scene = static_cast<uid_t>(scene_uid);
  const auto phase = static_cast<uid_t>(phase_uid);
  const std::scoped_lock lock(m_mutex_);
  std::vector<Uid> out;
  for (auto it = m_hard_.lower_bound(
           TripleKey {scene, phase, std::numeric_limits<uid_t>::min()});
       it != m_hard_.end() && std::get<0>(*it) == scene
       && std::get<1>(*it) == phase;
       ++it)
  {
    out.push_back(std::get<2>(*it));
  }
  return out;
}

int ApertureDropTracker::infeasible_drops(SceneUid scene_uid,
                                          PhaseUid phase_uid,
                                          Uid aperture_uid) const
{
  const std::scoped_lock lock(m_mutex_);
  const auto it = m_infeasible_drops_.find(TripleKey {
      static_cast<uid_t>(scene_uid),
      static_cast<uid_t>(phase_uid),
      aperture_uid,
  });
  return it == m_infeasible_drops_.end() ? 0 : it->second;
}

int ApertureDropTracker::infeasible_repeats(SceneUid scene_uid,
                                            PhaseUid phase_uid,
                                            Uid aperture_uid) const
{
  const std::scoped_lock lock(m_mutex_);
  const auto it = m_infeasible_repeats_.find(TripleKey {
      static_cast<uid_t>(scene_uid),
      static_cast<uid_t>(phase_uid),
      aperture_uid,
  });
  return it == m_infeasible_repeats_.end() ? 0 : it->second;
}

std::vector<std::pair<Uid, int>> ApertureDropTracker::infeasible_repeats(
    SceneUid scene_uid, PhaseUid phase_uid) const
{
  const auto scene = static_cast<uid_t>(scene_uid);
  const auto phase = static_cast<uid_t>(phase_uid);
  const std::scoped_lock lock(m_mutex_);
  std::vector<std::pair<Uid, int>> out;
  for (auto it = m_infeasible_repeats_.lower_bound(
           TripleKey {scene, phase, std::numeric_limits<uid_t>::min()});
       it != m_infeasible_repeats_.end() && std::get<0>(it->first) == scene
       && std::get<1>(it->first) == phase;
       ++it)
  {
    out.emplace_back(std::get<2>(it->first), it->second);
  }
  return out;
}

void ApertureDropTracker::record_last_fcut(SceneUid scene_uid,
                                           PhaseUid phase_uid,
                                           Uid aperture_uid,
                                           ApertureLastFcut last)
{
  const std::scoped_lock lock(m_mutex_);
  m_last_fcuts_.insert_or_assign(
      TripleKey {
          static_cast<uid_t>(scene_uid),
          static_cast<uid_t>(phase_uid),
          aperture_uid,
      },
      std::move(last));
}

std::vector<std::pair<Uid, ApertureLastFcut>> ApertureDropTracker::last_fcuts(
    SceneUid scene_uid, PhaseUid phase_uid) const
{
  const auto scene = static_cast<uid_t>(scene_uid);
  const auto phase = static_cast<uid_t>(phase_uid);
  const std::scoped_lock lock(m_mutex_);
  std::vector<std::pair<Uid, ApertureLastFcut>> out;
  for (auto it = m_last_fcuts_.lower_bound(
           TripleKey {scene, phase, std::numeric_limits<uid_t>::min()});
       it != m_last_fcuts_.end() && std::get<0>(it->first) == scene
       && std::get<1>(it->first) == phase;
       ++it)
  {
    out.emplace_back(std::get<2>(it->first), it->second);
  }
  return out;
}

void ApertureDropTracker::record_last_value_cut(SceneUid scene_uid,
                                                PhaseUid phase_uid,
                                                Uid aperture_uid,
                                                SparseRow cut)
{
  const std::scoped_lock lock(m_mutex_);
  m_last_value_cuts_.insert_or_assign(
      TripleKey {
          static_cast<uid_t>(scene_uid),
          static_cast<uid_t>(phase_uid),
          aperture_uid,
      },
      std::move(cut));
}

std::vector<std::pair<Uid, SparseRow>> ApertureDropTracker::last_value_cuts(
    SceneUid scene_uid, PhaseUid phase_uid) const
{
  const auto scene = static_cast<uid_t>(scene_uid);
  const auto phase = static_cast<uid_t>(phase_uid);
  const std::scoped_lock lock(m_mutex_);
  std::vector<std::pair<Uid, SparseRow>> out;
  for (auto it = m_last_value_cuts_.lower_bound(
           TripleKey {scene, phase, std::numeric_limits<uid_t>::min()});
       it != m_last_value_cuts_.end() && std::get<0>(it->first) == scene
       && std::get<1>(it->first) == phase;
       ++it)
  {
    out.emplace_back(std::get<2>(it->first), it->second);
  }
  return out;
}

int ApertureDropTracker::scene_fcuts_in_iteration(
    SceneUid scene_uid, IterationIndex iteration_index) const
{
  const std::scoped_lock lock(m_mutex_);
  const auto it = m_scene_iteration_fcuts_.find(SceneIterKey {
      static_cast<uid_t>(scene_uid),
      static_cast<int>(iteration_index),
  });
  return it == m_scene_iteration_fcuts_.end() ? 0 : it->second;
}

int ApertureDropTracker::scene_solves_in_iteration(
    SceneUid scene_uid, IterationIndex iteration_index) const
{
  const std::scoped_lock lock(m_mutex_);
  const auto it = m_scene_iteration_solves_.find(SceneIterKey {
      static_cast<uid_t>(scene_uid),
      static_cast<int>(iteration_index),
  });
  return it == m_scene_iteration_solves_.end() ? 0 : it->second;
}

int ApertureDropTracker::persistent_count() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_persistent_count_;
}

int ApertureDropTracker::total_drops() const
{
  const std::scoped_lock lock(m_mutex_);
  return m_total_drops_;
}

ApertureSummary ApertureDropTracker::summary(std::size_t top_n) const
{
  const std::scoped_lock lock(m_mutex_);
  ApertureSummary s;
  for (const auto& c : m_iteration_counts_ | std::views::values) {
    // Whole-solve totals: saturate instead of overflowing `int`.
    s.solves = gtopt::add_sat(s.solves, c.solves);
    s.infeasible = gtopt::add_sat(s.infeasible, c.infeasible);
    s.failed = gtopt::add_sat(s.failed, c.failed);
    s.fcuts = gtopt::add_sat(s.fcuts, c.fcuts);
    s.fcut_fallbacks = gtopt::add_sat(s.fcut_fallbacks, c.fcut_fallbacks);
    s.reforwards = gtopt::add_sat(s.reforwards, c.reforwards);
    s.reforwards_full = gtopt::add_sat(s.reforwards_full, c.reforwards_full);
    s.reforward_failures =
        gtopt::add_sat(s.reforward_failures, c.reforward_failures);
    s.fcut_capped = gtopt::add_sat(s.fcut_capped, c.fcut_capped);
    s.fcuts_relaxed = gtopt::add_sat(s.fcuts_relaxed, c.fcuts_relaxed);
    s.relax_capped = gtopt::add_sat(s.relax_capped, c.relax_capped);
    s.valued_elastic = gtopt::add_sat(s.valued_elastic, c.valued_elastic);
    s.valued_stale = gtopt::add_sat(s.valued_stale, c.valued_stale);
    s.valued_wettest = gtopt::add_sat(s.valued_wettest, c.valued_wettest);
    s.lb_cuts = gtopt::add_sat(s.lb_cuts, c.lb_cuts);
    s.skipped_cuts = gtopt::add_sat(s.skipped_cuts, c.skipped_cuts);
    s.renormalised_cuts =
        gtopt::add_sat(s.renormalised_cuts, c.renormalised_cuts);
  }
  s.iterations = static_cast<int>(m_iteration_counts_.size());
  if (!m_iteration_counts_.empty()) {
    s.first = m_iteration_counts_.begin()->second;
    s.last = m_iteration_counts_.rbegin()->second;
  }
  const int last_iter =
      m_iteration_counts_.empty() ? -1 : m_iteration_counts_.rbegin()->first;
  for (const auto& streak : m_streaks_ | std::views::values) {
    ++s.distinct_dropped;
    if (streak.last_iteration == last_iter) {
      ++s.dropped_in_last_iteration;
    }
  }
  s.persistent = m_persistent_count_;
  s.switched_to_hard = static_cast<int>(m_hard_.size());
  s.top_phases = top_by_drops(m_phase_drops_, top_n);
  s.top_apertures = top_by_drops(m_aperture_drops_, top_n);
  return s;
}

void ApertureDropTracker::reset()
{
  const std::scoped_lock lock(m_mutex_);
  m_streaks_.clear();
  m_iteration_counts_.clear();
  m_scene_iteration_drops_.clear();
  m_scene_iteration_fcuts_.clear();
  m_scene_iteration_solves_.clear();
  m_phase_drops_.clear();
  m_aperture_drops_.clear();
  m_persistent_count_ = 0;
  m_total_drops_ = 0;
  m_infeasible_drops_.clear();
  m_infeasible_repeats_.clear();
  m_last_fcuts_.clear();
  m_last_value_cuts_.clear();
  m_hard_.clear();
  m_renormalised_warned_ = false;
}

std::string aperture_drop_cuts_text(const ApertureDropCuts& cuts)
{
  if (cuts == ApertureDropCuts {}) {
    return "no expected cut affected";
  }
  std::string out {"expected cuts:"};
  std::string_view sep {" "};
  const auto add = [&](int n, std::string_view what)
  {
    if (n > 0) {
      out += std::format("{}{} {}", sep, n, what);
      sep = ", ";
    }
  };
  add(cuts.skipped, "skipped (no cut for those cells)");
  add(cuts.lower_bound, "completed with the per-aperture lower bound");
  add(cuts.renormalised, "renormalised (the LB may be inflated)");
  return out;
}

std::string aperture_blocked_text(int dropped,
                                  int fcuts,
                                  const ApertureDropCuts& cuts)
{
  auto out = std::format("{} dropped, {} aperture fcut(s)", dropped, fcuts);
  if (cuts != ApertureDropCuts {}) {
    out += std::format("; {}", aperture_drop_cuts_text(cuts));
  }
  return out;
}

std::string aperture_cells_text(std::span<const std::pair<uid_t, uid_t>> cells,
                                std::size_t max_cells)
{
  if (cells.empty()) {
    return "-";
  }
  std::string out;
  for (const auto& [scene, phase] :
       cells.first(std::min(max_cells, cells.size())))
  {
    out += std::format("{}s{} p{}", out.empty() ? "" : ", ", scene, phase);
  }
  if (cells.size() > max_cells) {
    out += std::format(" (+{} more)", cells.size() - max_cells);
  }
  return out;
}

std::string aperture_drop_kinds_text(const ApertureIterationCounts& counts)
{
  return std::format(
      "{} aperture solve(s) dropped ({} infeasible, {} failed: time limit / "
      "numerical / non-optimal)",
      counts.dropped(),
      counts.infeasible,
      counts.failed);
}

void log_aperture_summary(const ApertureSummary& summary,
                          std::string_view prefix)
{
  if (summary.solves <= 0) {
    return;
  }
  SPDLOG_INFO(
      "{}: apertures — {} LP(s) over {} iteration(s), {} dropped ({:.2f}%): "
      "{} infeasible, {} failed (time limit / numerical / non-optimal)",
      prefix,
      summary.solves,
      summary.iterations,
      summary.dropped(),
      100.0 * summary.dropped_fraction(),
      summary.infeasible,
      summary.failed);
  if (summary.fcuts > 0 || summary.fcut_fallbacks > 0
      || summary.switched_to_hard > 0)
  {
    SPDLOG_INFO(
        "{}:   feasibility cuts (aperture_infeasibility): {} (scene, phase, "
        "aperture) switched to cuts, {} infeasible aperture(s) replaced by "
        "a cut, {} fell back to drop (cut could not be built)",
        prefix,
        summary.switched_to_hard,
        summary.fcuts,
        summary.fcut_fallbacks);
  }
  if (summary.reforwards > 0 || summary.fcut_capped > 0) {
    SPDLOG_INFO(
        "{}:   re-forward (feasibility_cut_reforward): {} forward re-run(s) "
        "after aperture feasibility cuts ({} to the last phase, {} failed), "
        "{} (scene, phase) cell(s) capped by fact_max_cycles",
        prefix,
        summary.reforwards,
        summary.reforwards_full,
        summary.reforward_failures,
        summary.fcut_capped);
  }
  if (summary.fcuts_relaxed > 0 || summary.relax_capped > 0) {
    SPDLOG_INFO(
        "{}:   repeated feasibility cuts (aperture_fcut_eps): {} cut(s) "
        "with a repetition margin, {} infeasible aperture(s) dropped at "
        "aperture_fcut_max_repeats",
        prefix,
        summary.fcuts_relaxed,
        summary.relax_capped);
  }
  if (summary.valued_elastic > 0 || summary.valued_stale > 0) {
    SPDLOG_INFO(
        "{}:   failed apertures valued (aperture_failure_value): {} by "
        "their elastic solve, {} by their last cut (stale); kept at full "
        "probability, not dropped",
        prefix,
        summary.valued_elastic,
        summary.valued_stale);
  }
  if (summary.valued_wettest > 0) {
    SPDLOG_INFO(
        "{}:   failed apertures filled with the wettest feasible aperture's "
        "cut (aperture_failure_value = wettest): {}; kept at full "
        "probability",
        prefix,
        summary.valued_wettest);
  }
  if (summary.lb_cuts > 0 || summary.skipped_cuts > 0
      || summary.renormalised_cuts > 0)
  {
    SPDLOG_INFO(
        "{}:   expected cuts with dropped apertures "
        "(aperture_drop_weighting): {} lower-bound completed, {} skipped, "
        "{} renormalised",
        prefix,
        summary.lb_cuts,
        summary.skipped_cuts,
        summary.renormalised_cuts);
  }
  if (summary.renormalised_cuts > 0) {
    // INFO: the once-per-run WARNING fired at the first such cut.
    SPDLOG_INFO(
        "{}: {} renormalised (possibly invalid) cut(s) installed "
        "(aperture_drop_weighting = renormalise): each overestimates the "
        "expected cost-to-go where the dropped apertures are cheaper than "
        "the kept ones, so the lower bound may be inflated.  Use "
        "aperture_drop_weighting = lower_bound (with alpha_min) or skip_cut.",
        prefix,
        summary.renormalised_cuts);
  }
  if (summary.dropped() <= 0) {
    return;
  }
  if (summary.first.has_value() && summary.last.has_value()) {
    SPDLOG_INFO("{}:   first {}; last {}",
                prefix,
                format_iteration(*summary.first),
                format_iteration(*summary.last));
  }
  SPDLOG_INFO(
      "{}:   {} distinct (scene, phase, aperture) ever dropped, {} still "
      "dropped in the last iteration, {} escalated as persistent",
      prefix,
      summary.distinct_dropped,
      summary.dropped_in_last_iteration,
      summary.persistent);
  SPDLOG_INFO("{}:   most drops: phases {}; apertures {}",
              prefix,
              format_top(summary.top_phases, 'p'),
              format_top(summary.top_apertures, 'a'));
}

}  // namespace gtopt
