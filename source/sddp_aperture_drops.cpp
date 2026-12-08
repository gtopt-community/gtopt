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
#include <string>
#include <tuple>
#include <vector>

#include <gtopt/saturating.hpp>
#include <gtopt/sddp_aperture_drops.hpp>
#include <spdlog/spdlog.h>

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
  counts.solves += std::max(n_solves, static_cast<int>(drops.size()));

  bool all_escalated = std::ranges::any_of(
      drops, [](const ApertureDrop& d) { return !d.feasibility_cut; });
  int counted = 0;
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
    if (drop.feasibility_cut || drop.fcut_fallback) {
      // A cut was attempted: the triple is hard (N = 0, or a switch
      // recorded earlier).
      mark_hard(key, drop.aperture_uid);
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
    streak.consecutive =
        (streak.last_iteration == iter - 1) ? streak.consecutive + 1 : 1;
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

int ApertureDropTracker::fcuts_in_iteration(
    IterationIndex iteration_index) const
{
  const std::scoped_lock lock(m_mutex_);
  const auto it = m_iteration_counts_.find(static_cast<int>(iteration_index));
  return it == m_iteration_counts_.end() ? 0 : it->second.fcuts;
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
  m_phase_drops_.clear();
  m_aperture_drops_.clear();
  m_persistent_count_ = 0;
  m_total_drops_ = 0;
  m_infeasible_drops_.clear();
  m_hard_.clear();
}

void log_aperture_summary(const ApertureSummary& summary,
                          std::string_view prefix)
{
  if (summary.solves <= 0) {
    return;
  }
  spdlog::info(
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
    spdlog::info(
        "{}:   feasibility cuts (aperture_infeasibility): {} (scene, phase, "
        "aperture) switched to cuts, {} infeasible aperture(s) replaced by "
        "a cut, {} fell back to drop (cut could not be built)",
        prefix,
        summary.switched_to_hard,
        summary.fcuts,
        summary.fcut_fallbacks);
  }
  if (summary.dropped() <= 0) {
    return;
  }
  if (summary.first.has_value() && summary.last.has_value()) {
    spdlog::info("{}:   first {}; last {}",
                 prefix,
                 format_iteration(*summary.first),
                 format_iteration(*summary.last));
  }
  spdlog::info(
      "{}:   {} distinct (scene, phase, aperture) ever dropped, {} still "
      "dropped in the last iteration, {} escalated as persistent",
      prefix,
      summary.distinct_dropped,
      summary.dropped_in_last_iteration,
      summary.persistent);
  spdlog::info("{}:   most drops: phases {}; apertures {}",
               prefix,
               format_top(summary.top_phases, 'p'),
               format_top(summary.top_apertures, 'a'));
}

}  // namespace gtopt
