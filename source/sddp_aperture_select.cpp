/**
 * @file      sddp_aperture_select.cpp
 * @brief     Aperture selection, ordering, dedup bookkeeping and warm-start
 *            statistics for the SDDP backward pass
 * @date      2026-12-18
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Split out of sddp_aperture.cpp (pure move): the free functions of
 * sddp_aperture.hpp that pick, order, partition and deduplicate the
 * apertures of a phase, plus the process-wide warm-start counters.
 * The per-phase aperture solve itself stays in sddp_aperture.cpp.
 */

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <gtopt/as_label.hpp>
#include <gtopt/atomic_file.hpp>
#include <gtopt/collection.hpp>
#include <gtopt/json/json_write.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/output_write_status.hpp>
#include <gtopt/phase_lp.hpp>
#include <gtopt/scenario_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/utils.hpp>

namespace gtopt::aperture_repeats_detail
{
/// One phase of `aperture_repeats.json`.
// NOLINTNEXTLINE(misc-use-internal-linkage)
struct RepeatsPhase
{
  int phase {};
  int listed {};
  int distinct {};
  int max_multiplicity {};
  std::vector<int> repeated {};
};

/// `aperture_repeats.json`.
// NOLINTNEXTLINE(misc-use-internal-linkage)
struct RepeatsFile
{
  std::vector<RepeatsPhase> phases {};
  int collapsed {};
};
}  // namespace gtopt::aperture_repeats_detail

namespace daw::json
{
template<>
struct json_data_contract<gtopt::aperture_repeats_detail::RepeatsPhase>
{
  using type = json_member_list<json_link<"phase", int>,
                                json_link<"listed", int>,
                                json_link<"distinct", int>,
                                json_link<"max_multiplicity", int>,
                                json_link<"repeated", std::vector<int>>>;
  static auto to_json_data(
      const gtopt::aperture_repeats_detail::RepeatsPhase& p)
  {
    return std::forward_as_tuple(
        p.phase, p.listed, p.distinct, p.max_multiplicity, p.repeated);
  }
};

template<>
struct json_data_contract<gtopt::aperture_repeats_detail::RepeatsFile>
{
  using type = json_member_list<
      json_link<"phases",
                std::vector<gtopt::aperture_repeats_detail::RepeatsPhase>>,
      json_link<"collapsed", int>>;
  static auto to_json_data(const gtopt::aperture_repeats_detail::RepeatsFile& f)
  {
    return std::forward_as_tuple(f.phases, f.collapsed);
  }
};
}  // namespace daw::json

namespace gtopt
{

// ─── build_effective_apertures ──────────────────────────────────────────────

auto build_effective_apertures(std::span<const Aperture> aperture_defs,
                               std::span<const Uid> phase_apertures,
                               std::span<const double> phase_probabilities)
    -> std::vector<ApertureEntry>
{
  std::vector<ApertureEntry> result;

  if (phase_apertures.empty()) {
    // Use all aperture definitions (each with count = 1)
    for (const auto& ap : aperture_defs) {
      if (ap.is_active()) {
        result.push_back({
            .aperture = std::cref(ap),
            .count = 1,
        });
      }
    }
    // cppcheck-suppress returnDanglingLifetime ; crefs into caller span
    return result;
  }

  // Per-phase weights apply only when parallel to the uid list
  // (validation rejects any other length upstream).
  const bool explicit_weights = !phase_probabilities.empty()
      && phase_probabilities.size() == phase_apertures.size();

  // Count occurrences of each UID in the phase_apertures list (and sum
  // their per-phase weights).  Preserving order of first appearance keeps
  // results deterministic.
  struct UidTally
  {
    Uid uid;
    int count;
    double weight;
  };
  std::vector<UidTally> uid_counts;
  for (std::size_t i = 0; i < phase_apertures.size(); ++i) {
    const auto ap_uid = phase_apertures[i];
    const double w = explicit_weights ? phase_probabilities[i] : 0.0;
    const auto it = std::ranges::find_if(
        uid_counts, [ap_uid](const auto& t) { return t.uid == ap_uid; });
    if (it != uid_counts.end()) {
      ++it->count;
      it->weight += w;
    } else {
      uid_counts.push_back({.uid = ap_uid, .count = 1, .weight = w});
    }
  }

  // Map each unique UID to its aperture definition
  for (const auto& [uid, cnt, weight] : uid_counts) {
    if (explicit_weights && (!std::isfinite(weight) || weight <= 0.0)) {
      // No probability mass in this phase: not part of the expectation.
      continue;
    }
    const auto it = std::ranges::find_if(
        aperture_defs,
        [uid](const auto& ap) { return ap.uid == uid && ap.is_active(); });
    if (it != aperture_defs.end()) {
      result.push_back({
          .aperture = std::cref(*it),
          .count = cnt,
          .probability = explicit_weights ? std::optional<double> {weight}
                                          : std::optional<double> {},
      });
    }
  }

  return result;
}

// ─── select_apertures ───────────────────────────────────────────────────────

auto select_aperture_quantile_indices(std::size_t total,
                                      int num,
                                      double quantile,
                                      std::span<const double> weights)
    -> std::vector<std::size_t>
{
  if (num <= 0 || total == 0) {
    return {};
  }
  const auto n = static_cast<std::size_t>(num);
  std::vector<std::size_t> out;
  if (n >= total) {
    out.resize(total);
    std::ranges::iota(out, std::size_t {0});
    return out;
  }
  const double q =
      std::isfinite(quantile) ? std::clamp(quantile, 0.0, 1.0) : 0.0;

  // Normalised weights: the given ones when usable, else equal.
  std::vector<double> w(total, 1.0);
  if (weights.size() == total) {
    double sum = 0.0;
    bool usable = true;
    for (const double x : weights) {
      if (!std::isfinite(x) || x < 0.0) {
        usable = false;
        break;
      }
      sum += x;
    }
    if (usable && sum > 0.0 && std::isfinite(sum)) {
      w.assign(weights.begin(), weights.end());
    }
  }
  const double total_w = std::accumulate(w.begin(), w.end(), 0.0);

  // Interval [lo_i, hi_i) of each entry and its midpoint.
  std::vector<double> mid(total);
  std::size_t centre = total;
  std::size_t last_positive = 0;
  double cum = 0.0;
  for (std::size_t i = 0; i < total; ++i) {
    const double lo = cum;
    cum += w[i] / total_w;
    mid[i] = 0.5 * (lo + cum);
    if (w[i] > 0.0) {
      last_positive = i;
      if (centre == total && q < cum) {
        centre = i;
      }
    }
  }
  if (centre == total) {
    centre = last_positive;  // q = 1 (or round-off): the driest entry
  }

  out.push_back(centre);
  auto left = centre;  // next candidate on the wet side is left - 1
  auto right = centre + 1;  // next candidate on the dry side
  // Ties go to the wetter side.  The midpoints come from a running sum,
  // so two distances that are equal on paper differ in the last bits
  // (0.35 and 0.65 around q = 0.5 of ten equal entries): compare with a
  // tolerance well above round-off and well below any real gap.
  constexpr double tie_tol = 1e-12;
  while (out.size() < n) {
    const bool has_left = left > 0;
    const bool has_right = right < total;
    if (has_left
        && (!has_right
            || std::abs(mid[left - 1] - q)
                <= std::abs(mid[right] - q) + tie_tol))
    {
      --left;
      out.push_back(left);
    } else {
      out.push_back(right);
      ++right;
    }
  }
  std::ranges::sort(out);
  return out;
}

namespace
{

/// One range of `select_aperture_strata`: its natural weight (the
/// probability of the range) and the ranks that may represent it.
struct StrataRange
{
  double weight {};
  /// Candidate ranks in ascending energy: [0] is the natural
  /// representative (the range's median rank), then the wetter ranks the
  /// range overlaps.
  std::vector<std::size_t> candidates {};
};

/// Visit cap of the exact search.  Search spaces up to ~1e5 choices are
/// always searched to the end below it; larger ones keep the best found
/// (never worse than the greedy start).
constexpr std::size_t strata_search_node_cap = 2'000'000;

/// Branch and bound over one candidate per range: the least Σ w E that
/// is ≥ @ref need.  @ref value holds w_j E of every candidate, ascending
/// per range; @ref best / @ref best_choice enter with a feasible
/// incumbent and leave with the best found.  Ties keep the earlier
/// choice, and the natural representatives are tried first.
struct StrataSearch
{
  std::span<const std::vector<double>> value;
  std::vector<double> min_rest {};  ///< Σ_{i ≥ j} value[i][0]
  std::vector<double> max_rest {};  ///< Σ_{i ≥ j} value[i].back()
  double need {};
  double best {};
  std::vector<std::size_t> current {};
  std::vector<std::size_t> best_choice {};
  std::size_t nodes {0};

  void run(std::size_t j, double partial)
  {
    if (++nodes > strata_search_node_cap
        || partial + max_rest[j] < need  // cannot reach the list's water
        || partial + min_rest[j] >= best)  // cannot improve
    {
      return;
    }
    if (partial + min_rest[j] >= need) {
      // The cheapest completion is feasible, hence the best below here.
      std::fill(current.begin() + static_cast<std::ptrdiff_t>(j),
                current.end(),
                std::size_t {0});
      best = partial + min_rest[j];
      best_choice = current;
      return;
    }
    // Here j < size: at j = size both rests are 0 and a return was taken.
    for (std::size_t k = 0; k < value[j].size(); ++k) {
      const double next = partial + value[j][k];
      if (next + min_rest[j + 1] >= best) {
        break;  // ascending: no later candidate improves either
      }
      current[j] = k;
      run(j + 1, next);
      if (nodes > strata_search_node_cap) {
        break;
      }
    }
    current[j] = 0;
  }
};

/// The representatives of @p ranges (an index into each range's
/// candidates) whose expected energy Σ w E is ≥ @p need and as small as
/// possible.  The natural representatives are kept when they already
/// reach @p need.  Otherwise: a greedy start (the one move that reaches
/// @p need at the least excess, else the smallest wetter step left;
/// then the excess trimmed by moves back down), then the exact branch
/// and bound from it.
[[nodiscard]] auto choose_strata_representatives(
    std::span<const StrataRange> ranges,
    std::span<const double> energy,
    double need) -> std::vector<std::size_t>
{
  const auto n = ranges.size();
  std::vector<std::vector<double>> value(n);
  for (std::size_t j = 0; j < n; ++j) {
    value[j].reserve(ranges[j].candidates.size());
    for (const auto r : ranges[j].candidates) {
      value[j].push_back(ranges[j].weight * energy[r]);
    }
  }
  std::vector<std::size_t> choice(n, 0);
  const auto sum_of = [&](std::span<const std::size_t> c)
  {
    double s = 0.0;
    for (std::size_t j = 0; j < n; ++j) {
      s += value[j][c[j]];
    }
    return s;
  };
  double total = sum_of(choice);
  if (total >= need) {
    return choice;  // the natural representatives are not drier
  }

  // Greedy start.
  while (total < need) {
    // One move that reaches `need`, at the least excess.
    std::size_t best_j = n;
    std::size_t best_k = 0;
    double best_total = std::numeric_limits<double>::infinity();
    for (std::size_t j = 0; j < n; ++j) {
      for (std::size_t k = choice[j] + 1; k < value[j].size(); ++k) {
        const double t = total - value[j][choice[j]] + value[j][k];
        if (t >= need && t < best_total) {
          best_total = t;
          best_j = j;
          best_k = k;
        }
      }
    }
    if (best_j < n) {
      choice[best_j] = best_k;
      total = sum_of(choice);
      break;
    }
    // None does: the smallest wetter step that is left.
    double step = std::numeric_limits<double>::infinity();
    for (std::size_t j = 0; j < n; ++j) {
      if (choice[j] + 1 < value[j].size()) {
        const double d = value[j][choice[j] + 1] - value[j][choice[j]];
        if (d < step) {
          step = d;
          best_j = j;
        }
      }
    }
    if (best_j == n) {
      break;  // every range at its wettest
    }
    ++choice[best_j];
    total = sum_of(choice);
  }
  if (total < need) {
    // Only round-off gets here: the wettest candidate of a range holds at
    // least the range's mean water, so the wettest of every range carry
    // at least the list's water.
    SPDLOG_WARN(
        "SDDP strata: the wettest representatives ({}) stay below the "
        "list's expected energy ({}); keeping them",
        total,
        need);
    return choice;
  }
  // Trim the excess: the move down that keeps `need` at the least total.
  for (bool moved = true; moved;) {
    moved = false;
    std::size_t best_j = n;
    std::size_t best_k = 0;
    double best_total = total;
    for (std::size_t j = 0; j < n; ++j) {
      for (std::size_t k = 0; k < choice[j]; ++k) {
        const double t = total - value[j][choice[j]] + value[j][k];
        if (t >= need && t < best_total) {
          best_total = t;
          best_j = j;
          best_k = k;
        }
      }
    }
    if (best_j < n) {
      choice[best_j] = best_k;
      total = sum_of(choice);
      moved = true;
    }
  }

  // Exact search from the greedy incumbent.
  StrataSearch search {
      .value = value,
      .min_rest = std::vector<double>(n + 1, 0.0),
      .max_rest = std::vector<double>(n + 1, 0.0),
      .need = need,
      .best = total,
      .current = std::vector<std::size_t>(n, 0),
      .best_choice = choice,
  };
  for (std::size_t j = n; j-- > 0;) {
    search.min_rest[j] = search.min_rest[j + 1] + value[j].front();
    search.max_rest[j] = search.max_rest[j + 1] + value[j].back();
  }
  search.run(0, 0.0);
  return search.best_choice;
}

}  // namespace

auto select_aperture_strata(std::span<const double> energy,
                            std::span<const double> weights,
                            std::size_t num,
                            StrataBasis basis) -> ApertureStrata
{
  ApertureStrata out;
  const auto total = energy.size();
  if (num == 0 || total == 0) {
    return out;
  }
  // Normalised probabilities: the given ones when usable, else equal.
  std::vector<double> p(total, 1.0);
  if (weights.size() == total
      && std::ranges::all_of(
          weights, [](double x) { return std::isfinite(x) && x >= 0.0; })
      && std::accumulate(weights.begin(), weights.end(), 0.0) > 0.0)
  {
    p.assign(weights.begin(), weights.end());
  }
  const double sum_p = std::accumulate(p.begin(), p.end(), 0.0);
  for (auto& x : p) {
    x /= sum_p;
  }
  if (num >= total) {
    out.ranks.resize(total);
    std::ranges::iota(out.ranks, std::size_t {0});
    out.weights = std::move(p);
    return out;
  }
  double target = 0.0;
  for (std::size_t r = 0; r < total; ++r) {
    target += p[r] * energy[r];
  }
  if (num == 1) {
    // The wettest rank with probability, carrying the whole probability:
    // never drier than the list.
    const auto wettest = static_cast<std::size_t>(std::ranges::distance(
        p.begin(), std::ranges::find_if(p, [](double x) { return x > 0.0; })));
    out.ranks = {wettest};
    out.weights = {1.0};
    return out;
  }

  // Cumulative interval [lo_r, hi_r) and midpoint of every rank.
  std::vector<double> hi(total);
  std::vector<double> mid(total);
  double cum = 0.0;
  std::size_t last_positive = 0;
  for (std::size_t r = 0; r < total; ++r) {
    mid[r] = cum + (0.5 * p[r]);
    cum += p[r];
    hi[r] = cum;
    if (p[r] > 0.0) {
      last_positive = r;
    }
  }

  // The axis of the quantile points: the cumulative water Σ p E over
  // the list's water (`StrataBasis::water`, unless the list has no
  // positive water) or the cumulative probability.
  std::vector<double> axis = hi;
  if (basis == StrataBasis::water) {
    double water = 0.0;
    for (std::size_t r = 0; r < total; ++r) {
      water += p[r] * std::max(0.0, energy[r]);
    }
    if (water > 0.0 && std::isfinite(water)) {
      double run = 0.0;
      for (std::size_t r = 0; r < total; ++r) {
        run += p[r] * std::max(0.0, energy[r]);
        axis[r] = run / water;
      }
    }
  }

  // Point j: the rank whose interval holds q_j = j / (num - 1).
  const auto den = static_cast<double>(num - 1);
  std::vector<std::size_t> points;
  points.reserve(num);
  for (std::size_t j = 0; j < num; ++j) {
    std::size_t rank = last_positive;
    if (j + 1 < num) {
      const double q = static_cast<double>(j) / den;
      for (std::size_t r = 0; r < total; ++r) {
        if (p[r] > 0.0 && q < axis[r]) {
          rank = r;
          break;
        }
      }
    }
    if (points.empty() || points.back() != rank) {
      points.push_back(rank);
    }
  }

  // The ranges: from the midway between a point's midpoint and the
  // previous point's to the midway to the next one (the ends reach 0 and
  // 1).  A range's weight is its probability, fixed: it is never moved.
  // Its natural representative is the rank at the probability midpoint
  // of the range (its median), not the quantile point: an end range is
  // not represented by its extreme rank, which would put the whole
  // range's probability on the driest (or the wettest) hydrology.  The
  // other candidates are the wetter ranks the range overlaps (a rank cut
  // by a boundary belongs to both ranges).
  constexpr double overlap_tol = 1e-12;
  std::vector<StrataRange> ranges;
  ranges.reserve(points.size());
  double lower = 0.0;
  for (std::size_t j = 0; j < points.size(); ++j) {
    const double upper = j + 1 < points.size()
        ? 0.5 * (mid[points[j]] + mid[points[j + 1]])
        : 1.0;
    // A median on a rank boundary (up to round-off) takes the drier rank:
    // the energy rule below moves it wetter only when the subset needs it.
    const double median = 0.5 * (lower + upper);
    std::size_t natural = last_positive;
    for (std::size_t r = 0; r < total; ++r) {
      if (p[r] > 0.0 && median < hi[r] - overlap_tol) {
        natural = r;
        break;
      }
    }
    StrataRange range {
        .weight = std::max(0.0, upper - lower),
        .candidates = {natural},
    };
    std::vector<std::size_t> wetter;
    for (std::size_t r = total; r-- > 0;) {  // driest first: ties nearer
      const double overlap =
          std::min(hi[r], upper) - std::max(hi[r] - p[r], lower);
      if (r != natural && p[r] > 0.0 && overlap > overlap_tol
          && energy[r] > energy[natural])
      {
        wetter.push_back(r);
      }
    }
    std::ranges::stable_sort(
        wetter, {}, [&](std::size_t r) { return energy[r]; });
    range.candidates.insert(
        range.candidates.end(), wetter.begin(), wetter.end());
    lower = upper;
    if (range.weight > 0.0) {
      ranges.push_back(std::move(range));
    }
  }

  // Never drier than the list, as close to its water as the candidates
  // allow (round-off floor c·eps of the water's magnitude).
  double magnitude = 0.0;
  for (std::size_t r = 0; r < total; ++r) {
    magnitude += p[r] * std::abs(energy[r]);
  }
  const double tol =
      1e3 * std::numeric_limits<double>::epsilon() * std::max(1.0, magnitude);
  const auto choice =
      choose_strata_representatives(ranges, energy, target - tol);

  // Ranks ascending; two ranges that settled on one rank share it.
  std::vector<std::pair<std::size_t, double>> picked;
  picked.reserve(ranges.size());
  for (std::size_t j = 0; j < ranges.size(); ++j) {
    picked.emplace_back(ranges[j].candidates[choice[j]], ranges[j].weight);
  }
  std::ranges::sort(picked);
  for (const auto& [rank, w] : picked) {
    if (!out.ranks.empty() && out.ranks.back() == rank) {
      out.weights.back() += w;
    } else {
      out.ranks.push_back(rank);
      out.weights.push_back(w);
    }
  }
  return out;
}

auto select_aperture_indices(std::size_t total,
                             const std::optional<int>& num_apertures,
                             ApertureSelectionMode mode,
                             const std::optional<double>& aperture_quantile,
                             std::span<const double> weights)
    -> std::vector<std::size_t>
{
  if (aperture_quantile.has_value() && num_apertures.has_value()) {
    return select_aperture_quantile_indices(
        total, *num_apertures, *aperture_quantile, weights);
  }
  const auto all = [total]
  {
    std::vector<std::size_t> idx(total);
    std::ranges::iota(idx, std::size_t {0});
    return idx;
  };
  // No truncation requested or empty input → every position.
  if (!num_apertures || total == 0) {
    return all();
  }

  const auto n = static_cast<std::size_t>(std::max(0, *num_apertures));

  if (n == 0) {
    return {};
  }
  if (n >= total) {
    return all();
  }

  std::vector<std::size_t> out;
  out.reserve(n);

  switch (mode) {
    case ApertureSelectionMode::head:
      // First N (= N wettest when input is wettest-first).
      for (std::size_t i = 0; i < n; ++i) {
        out.push_back(i);
      }
      break;
    case ApertureSelectionMode::stride:
    case ApertureSelectionMode::strata:  // without energies: as stride
    case ApertureSelectionMode::strata_probability:
      // N entries spread over the full ordered list (the default since
      // gtopt 1.5.0), ALWAYS including the first (wettest) and last
      // (driest) entry — the (N-2) interior picks are evenly spaced
      // between them.  Positions = round(i * (total - 1) / (n - 1)) for
      // i = 0..n-1, rounded half up in integer arithmetic:
      //   * i=0     → 0           (wettest)
      //   * i=n-1   → total - 1   (driest)
      //   * else    → interior.  n < total makes the step
      //                (total-1)/(n-1) ≥ 1, so the rounded positions are
      //                strictly increasing (never collide); the guard
      //                below still skips a repeat.
      // The single-N case (n == 1) returns the MIDDLE entry — the
      // median across the wet→dry spectrum is the most representative
      // single sample for `stride` semantics.  (Use `head` if you want
      // the wettest, `tail` for the driest.)
      if (n == 1) {
        out.push_back(total / 2);
      } else {
        const auto span = total - 1;
        const auto den = n - 1;
        for (std::size_t i = 0; i < n; ++i) {
          const auto pos = ((2 * i * span) + den) / (2 * den);
          if (out.empty() || out.back() != pos) {
            out.push_back(pos);
          }
        }
      }
      break;
    case ApertureSelectionMode::tail:
      // Last N (= N driest when input is wettest-first).  Mirror of
      // head: original wetness order is preserved within the picks
      // (wetter of the surviving N first, then drier ones).
      for (std::size_t i = total - n; i < total; ++i) {
        out.push_back(i);
      }
      break;
  }

  return out;
}

auto select_apertures(std::span<const Uid> phase_apertures,
                      const std::optional<int>& num_apertures,
                      ApertureSelectionMode mode,
                      const std::optional<double>& aperture_quantile,
                      std::span<const double> weights) -> std::vector<Uid>
{
  const auto idx = select_aperture_indices(
      phase_apertures.size(), num_apertures, mode, aperture_quantile, weights);
  std::vector<Uid> out;
  out.reserve(idx.size());
  for (const auto i : idx) {
    out.push_back(phase_apertures[i]);
  }
  return out;
}

// ─── aperture_wet_order ─────────────────────────────────────────────────────

auto aperture_wet_order(std::span<const double> energy,
                        std::span<const Uid> uids) -> std::vector<std::size_t>
{
  std::vector<std::size_t> order(energy.size());
  std::ranges::iota(order, std::size_t {0});
  if (uids.size() != energy.size()) {
    return order;  // not parallel: identity
  }
  // Wettest first; equal energies by ascending uid; a repeated uid keeps
  // its list position (stable).
  std::ranges::stable_sort(order,
                           [&](std::size_t a, std::size_t b)
                           {
                             if (energy[a] != energy[b]) {
                               return energy[a] > energy[b];
                             }
                             return uids[a] < uids[b];
                           });
  return order;
}

auto is_identity_order(std::span<const std::size_t> order) noexcept -> bool
{
  for (std::size_t i = 0; i < order.size(); ++i) {
    if (order[i] != i) {
      return false;
    }
  }
  return true;
}

// ─── order_apertures ────────────────────────────────────────────────────────

auto order_apertures(std::vector<Uid> apertures, ApertureSolveOrder order)
    -> std::vector<Uid>
{
  switch (order) {
    case ApertureSolveOrder::given:
      break;
    case ApertureSolveOrder::reverse:
      std::ranges::reverse(apertures);
      break;
    case ApertureSolveOrder::uid:
      std::ranges::stable_sort(apertures);
      break;
  }
  return apertures;
}

// ─── ordered_phase_apertures ────────────────────────────────────────────────

auto ordered_phase_apertures(std::span<const Uid> phase_apertures,
                             const std::optional<int>& num_apertures,
                             ApertureSelectionMode mode,
                             ApertureSolveOrder order,
                             std::span<const Aperture> aperture_defs,
                             const std::optional<double>& aperture_quantile)
    -> std::vector<Uid>
{
  auto selected =
      select_apertures(phase_apertures, num_apertures, mode, aperture_quantile);
  if (order == ApertureSolveOrder::given) {
    return selected;
  }
  if (phase_apertures.empty()) {
    // "Every active definition": make the implicit list explicit.
    selected.clear();
    selected.reserve(aperture_defs.size());
    for (const auto& ap : aperture_defs) {
      if (ap.is_active()) {
        selected.push_back(ap.uid);
      }
    }
  }
  return order_apertures(std::move(selected), order);
}

auto ordered_phase_aperture_list(std::span<const Uid> phase_apertures,
                                 std::span<const double> phase_probabilities,
                                 const std::optional<int>& num_apertures,
                                 ApertureSelectionMode mode,
                                 ApertureSolveOrder order,
                                 std::span<const Aperture> aperture_defs,
                                 const std::optional<double>& aperture_quantile,
                                 std::span<const std::size_t> wet_order,
                                 std::span<const double> wet_energy)
    -> PhaseApertureList
{
  // `strata` with the phase's energies: quantile ranges with their own
  // probability, median representatives, never drier than the whole list
  // (`select_aperture_strata`).
  const bool strata_mode = mode == ApertureSelectionMode::strata
      || mode == ApertureSelectionMode::strata_probability;
  if (strata_mode && !aperture_quantile.has_value() && num_apertures.has_value()
      && *num_apertures > 0
      && static_cast<std::size_t>(*num_apertures) < phase_apertures.size()
      && wet_energy.size() == phase_apertures.size())
  {
    const auto total = phase_apertures.size();
    const bool explicit_weights = phase_probabilities.size() == total;
    const auto rank_of = aperture_wet_order(wet_energy, phase_apertures);
    std::vector<double> energy(total);
    std::vector<double> prob(total);
    for (std::size_t r = 0; r < total; ++r) {
      const auto i = rank_of[r];
      energy[r] = wet_energy[i];
      if (explicit_weights) {
        prob[r] = phase_probabilities[i];
      } else {
        const auto it =
            std::ranges::find_if(aperture_defs,
                                 [uid = phase_apertures[i]](const Aperture& ap)
                                 { return ap.uid == uid && ap.is_active(); });
        prob[r] = it != aperture_defs.end()
            ? it->probability_factor.value_or(1.0)
            : 0.0;
      }
    }
    const auto strata =
        select_aperture_strata(energy,
                               prob,
                               static_cast<std::size_t>(*num_apertures),
                               mode == ApertureSelectionMode::strata_probability
                                   ? StrataBasis::probability
                                   : StrataBasis::water);
    std::vector<std::pair<Uid, double>> picked;
    picked.reserve(strata.ranks.size());
    for (std::size_t j = 0; j < strata.ranks.size(); ++j) {
      picked.emplace_back(phase_apertures[rank_of[strata.ranks[j]]],
                          strata.weights[j]);
    }
    switch (order) {
      case ApertureSolveOrder::given:
        break;
      case ApertureSolveOrder::reverse:
        std::ranges::reverse(picked);
        break;
      case ApertureSolveOrder::uid:
        std::ranges::stable_sort(picked, {}, &std::pair<Uid, double>::first);
        break;
    }
    PhaseApertureList out;
    out.uids.reserve(picked.size());
    out.probabilities.reserve(picked.size());
    for (const auto& [uid, w] : picked) {
      out.uids.push_back(uid);
      out.probabilities.push_back(w);
    }
    return out;
  }

  const bool weighted = !phase_probabilities.empty() && !phase_apertures.empty()
      && phase_probabilities.size() == phase_apertures.size();
  // The wetness index applies only when it is a full index over the list
  // (validated at setup; anything else is the identity).
  const bool indexed = !wet_order.empty()
      && wet_order.size() == phase_apertures.size()
      && std::ranges::all_of(wet_order,
                             [n = phase_apertures.size()](std::size_t i)
                             { return i < n; });
  if (!weighted && !indexed) {
    return {
        .uids = ordered_phase_apertures(phase_apertures,
                                        num_apertures,
                                        mode,
                                        order,
                                        aperture_defs,
                                        aperture_quantile),
    };
  }

  // Select RANKS of the wetness order (rank r = list position
  // `wet_order[r]`, the identity without an index), then order (uid,
  // weight) pairs with the same rules as `order_apertures`, so each
  // weight stays with its own entry.  The list itself is never moved:
  // only the positions are read through the index.  The quantile
  // selection weighs the ranks by their entries' probabilities.
  const auto total = phase_apertures.size();
  const auto at = [&](std::size_t rank) noexcept
  { return indexed ? wet_order[rank] : rank; };
  std::vector<double> rank_weights;
  if (weighted && indexed) {
    rank_weights.reserve(total);
    for (std::size_t r = 0; r < total; ++r) {
      rank_weights.push_back(phase_probabilities[at(r)]);
    }
  }
  const auto idx = select_aperture_indices(
      total,
      num_apertures,
      mode,
      aperture_quantile,
      indexed ? std::span<const double> {rank_weights} : phase_probabilities);
  std::vector<std::pair<Uid, double>> picked;
  picked.reserve(idx.size());
  for (const auto r : idx) {
    const auto i = at(r);
    picked.emplace_back(phase_apertures[i],
                        weighted ? phase_probabilities[i] : 0.0);
  }
  switch (order) {
    case ApertureSolveOrder::given:
      break;
    case ApertureSolveOrder::reverse:
      std::ranges::reverse(picked);
      break;
    case ApertureSolveOrder::uid:
      std::ranges::stable_sort(picked, {}, &std::pair<Uid, double>::first);
      break;
  }

  PhaseApertureList out;
  out.uids.reserve(picked.size());
  if (weighted) {
    out.probabilities.reserve(picked.size());
  }
  for (const auto& [uid, w] : picked) {
    out.uids.push_back(uid);
    if (weighted) {
      out.probabilities.push_back(w);
    }
  }
  return out;
}

auto in_phase_list_order(PhaseApertureList list,
                         std::span<const Uid> phase_apertures)
    -> PhaseApertureList
{
  if (phase_apertures.empty() || list.uids.size() < 2) {
    return list;
  }
  const auto position = [&](Uid uid)
  {
    return static_cast<std::size_t>(std::ranges::distance(
        phase_apertures.begin(), std::ranges::find(phase_apertures, uid)));
  };
  const bool weighted = list.probabilities.size() == list.uids.size();
  std::vector<std::size_t> idx(list.uids.size());
  std::ranges::iota(idx, std::size_t {0});
  std::ranges::stable_sort(
      idx,
      [&](std::size_t a, std::size_t b)
      { return position(list.uids[a]) < position(list.uids[b]); });
  PhaseApertureList out;
  out.uids.reserve(idx.size());
  if (weighted) {
    out.probabilities.reserve(idx.size());
  }
  for (const auto i : idx) {
    out.uids.push_back(list.uids[i]);
    if (weighted) {
      out.probabilities.push_back(list.probabilities[i]);
    }
  }
  return out;
}

// ─── Identical apertures (aperture_dedup) ───────────────────────────────────

void append_aperture_value(ApertureSignature& sig,
                           const std::optional<double>& value)
{
  sig.push_back(value.has_value() ? 1U : 0U);
  sig.push_back(value.has_value() ? std::bit_cast<std::uint64_t>(*value) : 0U);
}

auto group_identical_apertures(std::span<const ApertureSignature> signatures)
    -> std::vector<std::size_t>
{
  std::vector<std::size_t> rep(signatures.size());
  for (std::size_t i = 0; i < signatures.size(); ++i) {
    rep[i] = i;
    for (std::size_t j = 0; j < i; ++j) {
      if (rep[j] == j && signatures[j] == signatures[i]) {
        rep[i] = j;
        break;
      }
    }
  }
  return rep;
}

void ApertureDedupStats::record(PhaseUid phase_uid,
                                ApertureDedupReport report,
                                std::optional<std::size_t> merged_solves)
{
  if (merged_solves.has_value()) {
    m_saved_.fetch_add(*merged_solves);
  } else if (report.listed > report.distinct) {
    m_saved_.fetch_add(
        static_cast<std::size_t>(report.listed - report.distinct));
  }
  const std::scoped_lock lock(m_mutex_);
  const bool inserted = m_phases_.try_emplace(phase_uid, report).second;
  if (!inserted || report.listed <= report.distinct) {
    return;
  }
  std::string uids;
  for (const auto uid : report.repeated) {
    uids += std::format("{}{}", uids.empty() ? "" : " ", uid);
  }
  if (report.distinct <= 1) {
    SPDLOG_WARN(
        "SDDP apertures, phase {}: all {} apertures are the same hydrology "
        "(uids {}), so the backward pass sees NO uncertainty in this phase. "
        "This is a modelling problem of the case, not a gtopt failure: "
        "apertures must be distinct hydrologies (or one aperture with its "
        "probability).  gtopt solves the LP once with the summed weight.",
        phase_uid,
        report.listed,
        uids);
  } else {
    SPDLOG_WARN(
        "SDDP apertures, phase {}: {} apertures but only {} distinct "
        "hydrologies (largest group {}; repeated uids {}).  Repeating a "
        "hydrology is a modelling problem of the case, not a gtopt failure: "
        "use distinct hydrologies, or an explicit probability_factor "
        "instead of repeats.  gtopt solves each distinct one once with the "
        "summed weight.",
        phase_uid,
        report.listed,
        report.distinct,
        report.max_multiplicity,
        uids);
  }
}

auto ApertureDedupStats::repeated_phase_counts() const
    -> std::pair<std::size_t, std::size_t>
{
  const std::scoped_lock lock(m_mutex_);
  std::size_t repeated = 0;
  std::size_t collapsed = 0;
  for (const auto& [uid, rep] : m_phases_) {
    if (rep.listed > rep.distinct) {
      ++repeated;
      if (rep.distinct <= 1) {
        ++collapsed;
      }
    }
  }
  return {repeated, collapsed};
}

auto ApertureDedupStats::report(PhaseUid phase_uid) const
    -> std::optional<ApertureDedupReport>
{
  const std::scoped_lock lock(m_mutex_);
  const auto it = m_phases_.find(phase_uid);
  if (it == m_phases_.end()) {
    return std::nullopt;
  }
  return it->second;
}

auto ApertureDedupStats::repeated_reports() const
    -> std::vector<std::pair<PhaseUid, ApertureDedupReport>>
{
  const std::scoped_lock lock(m_mutex_);
  std::vector<std::pair<PhaseUid, ApertureDedupReport>> out;
  for (const auto& [uid, rep] : m_phases_) {
    if (rep.listed > rep.distinct) {
      out.emplace_back(uid, rep);
    }
  }
  return out;
}

auto ApertureDedupStats::cached_groups(PhaseUid phase_uid,
                                       std::span<const Uid> key) const
    -> std::optional<std::vector<std::size_t>>
{
  const std::scoped_lock lock(m_mutex_);
  const auto it = m_groups_.find(phase_uid);
  if (it == m_groups_.end() || !std::ranges::equal(it->second.first, key)) {
    return std::nullopt;
  }
  return it->second.second;
}

void ApertureDedupStats::store_groups(PhaseUid phase_uid,
                                      std::vector<Uid> key,
                                      std::vector<std::size_t> groups)
{
  const std::scoped_lock lock(m_mutex_);
  m_groups_.insert_or_assign(phase_uid,
                             std::pair {std::move(key), std::move(groups)});
}

std::string ApertureDedupStats::summary() const
{
  const auto [repeated, collapsed] = repeated_phase_counts();
  if (repeated == 0) {
    return {};
  }
  return std::format(
      "{} phase(s) with repeated apertures, {} collapse to one hydrology "
      "(a modelling problem of the case: apertures must be distinct "
      "hydrologies or carry explicit probabilities)",
      repeated,
      collapsed);
}

bool write_aperture_repeats_json(const std::filesystem::path& dir,
                                 const ApertureDedupStats& stats)
{
  const auto reports = stats.repeated_reports();
  if (reports.empty()) {
    // No repeats in this run: a file left by an earlier run into the same
    // directory would report repeats that no longer exist.
    std::error_code ec;
    std::filesystem::remove(dir / "aperture_repeats.json", ec);
    return false;
  }
  aperture_repeats_detail::RepeatsFile file;
  for (const auto& [phase_uid, rep] : reports) {
    file.phases.push_back({
        .phase = static_cast<int>(phase_uid),
        .listed = rep.listed,
        .distinct = rep.distinct,
        .max_multiplicity = rep.max_multiplicity,
        .repeated = {rep.repeated.begin(), rep.repeated.end()},
    });
    if (rep.distinct <= 1) {
      ++file.collapsed;
    }
  }
  std::string json;
  try {
    namespace opts = daw::json::options;
    json = to_json_text(file,
                        "aperture_repeats.json",
                        opts::output_flags<opts::SerializationFormat::Pretty,
                                           opts::IndentationType::Space2>);
  } catch (const std::exception& e) {
    SPDLOG_WARN("SDDP: cannot serialise aperture_repeats.json: {}", e.what());
    return false;
  }
  json += '\n';
  if (auto written = write_file_atomic(dir / "aperture_repeats.json", json);
      !written)
  {
    record_output_write_failure("aperture_repeats.json", written.error());
    return false;
  }
  return true;
}

// ─── partition_apertures ────────────────────────────────────────────────────

// Split ONE phase's aperture list into contiguous chunks of `chunk_size`.
// `apertures` is always the `effective_apertures` of a single
// (scene, phase) — the caller (`solve_apertures_for_phase`) runs per
// (scene, phase) — so every returned chunk holds only same-(scene, phase)
// apertures.  The aperture-warm-start path depends on this: a chunk's
// apertures share one LP clone and differ only by `update_aperture`
// bound deltas (see the warm-start block in `solve_apertures_for_phase`).
auto partition_apertures(std::span<const ApertureEntry> apertures,
                         int chunk_size)
    -> std::vector<std::span<const ApertureEntry>>
{
  std::vector<std::span<const ApertureEntry>> chunks;
  const auto n = apertures.size();
  if (n == 0) {
    return chunks;
  }
  const auto step =
      (chunk_size > 0) ? static_cast<std::size_t>(chunk_size) : std::size_t {1};
  chunks.reserve((n + step - 1) / step);
  for (std::size_t off = 0; off < n; off += step) {
    const auto take = std::min(step, n - off);
    chunks.push_back(apertures.subspan(off, take));
  }
  return chunks;
}

// ─── build_synthetic_apertures ──────────────────────────────────────────────

auto build_synthetic_apertures(std::span<const ScenarioLP> all_scenarios,
                               std::ptrdiff_t n_apertures) -> Array<Aperture>
{
  const auto n =
      std::min(static_cast<std::size_t>(n_apertures), all_scenarios.size());
  Array<Aperture> synthetic;
  synthetic.reserve(n);
  const double prob = 1.0 / static_cast<double>(n);
  for (const auto sidx : iota_range<ScenarioIndex>(0, n)) {
    const auto scen_uid = Uid {all_scenarios[sidx].uid()};
    synthetic.push_back(Aperture {
        .uid = scen_uid,
        .source_scenario = scen_uid,
        .probability_factor = prob,
    });
  }
  return synthetic;
}

// ─── SDDP warm-start bookkeeping ────────────────────────────

namespace
{
struct AtomicWarmStartStats
{
  std::atomic<std::uint64_t> chains {0};
  std::atomic<std::uint64_t> chain_seeded {0};
  std::atomic<std::uint64_t> chain_seed_rejected {0};
  std::atomic<std::uint64_t> chain_no_seed {0};
  std::atomic<std::uint64_t> chain_first_barrier {0};
  std::atomic<std::uint64_t> chain_first_simplex {0};
  std::atomic<std::uint64_t> chain_first_other {0};
  std::atomic<std::uint64_t> chain_first_seeded_us {0};
  std::atomic<std::uint64_t> chain_first_cold_us {0};
  std::atomic<std::uint64_t> warm_solves {0};
  std::atomic<std::uint64_t> cold_solves {0};
  std::atomic<std::uint64_t> forward_solves {0};
  std::atomic<std::uint64_t> forward_seeded {0};
  std::atomic<std::uint64_t> forward_seed_unused {0};
  std::atomic<std::uint64_t> forward_seed_rejected {0};
};

AtomicWarmStartStats& warm_start_stats() noexcept
{
  static AtomicWarmStartStats stats;
  return stats;
}

void bump(std::atomic<std::uint64_t>& c) noexcept
{
  c.fetch_add(1, std::memory_order_relaxed);
}
}  // namespace

void note_aperture_chain_start(bool seed_given,
                               bool seeded,
                               const SolverOptions& first_opts) noexcept
{
  auto& st = warm_start_stats();
  bump(st.chains);
  if (seeded) {
    bump(st.chain_seeded);
  } else if (seed_given) {
    bump(st.chain_seed_rejected);
  } else {
    bump(st.chain_no_seed);
  }
  if (first_opts.advanced_basis || first_opts.algorithm == LPAlgo::dual
      || first_opts.algorithm == LPAlgo::primal)
  {
    bump(st.chain_first_simplex);
  } else if (first_opts.algorithm == LPAlgo::barrier
             || first_opts.force_barrier_crossover)
  {
    bump(st.chain_first_barrier);
  } else {
    bump(st.chain_first_other);
  }
}

void note_aperture_chain_start_time(bool seeded, double solve_s) noexcept
{
  auto& st = warm_start_stats();
  const auto us =
      static_cast<std::uint64_t>(std::llround(std::max(0.0, solve_s) * 1.0e6));
  (seeded ? st.chain_first_seeded_us : st.chain_first_cold_us)
      .fetch_add(us, std::memory_order_relaxed);
}

void note_aperture_solve(bool warm) noexcept
{
  auto& st = warm_start_stats();
  bump(warm ? st.warm_solves : st.cold_solves);
}

void note_forward_seed(bool seed_given, bool seeded, bool usable) noexcept
{
  auto& st = warm_start_stats();
  bump(st.forward_solves);
  if (seeded) {
    bump(usable ? st.forward_seeded : st.forward_seed_unused);
  } else if (seed_given) {
    bump(st.forward_seed_rejected);
  }
}

SddpWarmStartStats take_sddp_warm_start_stats() noexcept
{
  auto& st = warm_start_stats();
  const auto take = [](std::atomic<std::uint64_t>& c)
  { return c.exchange(0, std::memory_order_relaxed); };
  return SddpWarmStartStats {
      .chains = take(st.chains),
      .chain_seeded = take(st.chain_seeded),
      .chain_seed_rejected = take(st.chain_seed_rejected),
      .chain_no_seed = take(st.chain_no_seed),
      .chain_first_barrier = take(st.chain_first_barrier),
      .chain_first_simplex = take(st.chain_first_simplex),
      .chain_first_other = take(st.chain_first_other),
      .chain_first_seeded_s =
          static_cast<double>(take(st.chain_first_seeded_us)) * 1.0e-6,
      .chain_first_cold_s =
          static_cast<double>(take(st.chain_first_cold_us)) * 1.0e-6,
      .warm_solves = take(st.warm_solves),
      .cold_solves = take(st.cold_solves),
      .forward_solves = take(st.forward_solves),
      .forward_seeded = take(st.forward_seeded),
      .forward_seed_unused = take(st.forward_seed_unused),
      .forward_seed_rejected = take(st.forward_seed_rejected),
  };
}

}  // namespace gtopt
