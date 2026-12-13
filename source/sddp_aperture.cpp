/**
 * @file      sddp_aperture.cpp
 * @brief     Aperture backward-pass logic for SDDP solver
 * @date      2026-03-18
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements the free functions declared in sddp_aperture.hpp.
 * Extracted from sddp_solver.cpp to reduce coupling and improve testability.
 */

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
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
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <gtopt/as_label.hpp>
#include <gtopt/atomic_file.hpp>
#include <gtopt/collection.hpp>
#include <gtopt/flow_lp.hpp>
#include <gtopt/json/json_write.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_context.hpp>
#include <gtopt/output_write_status.hpp>
#include <gtopt/phase_lp.hpp>
#include <gtopt/scenario_lp.hpp>
#include <gtopt/sddp_aperture.hpp>
#include <gtopt/sddp_backward_trace.hpp>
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

auto select_aperture_indices(std::size_t total,
                             const std::optional<int>& num_apertures,
                             ApertureSelectionMode mode)
    -> std::vector<std::size_t>
{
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
      // N entries evenly spaced across the full ordered list, ALWAYS
      // including the first (wettest) and last (driest) entry — the
      // (N-2) interior picks are evenly distributed between them.
      // Indices = ``i * (total - 1) / (n - 1)`` for i = 0..n-1:
      //   * i=0     → 0           (wettest)
      //   * i=n-1   → total - 1   (driest)
      //   * else    → interior, integer-truncated  (no duplicates because
      //                n < total guarantees the step (total-1)/(n-1) ≥ 1
      //                and ``i * (total - 1) / (n - 1)`` is monotone
      //                non-decreasing in i; strictly increasing when
      //                total ≥ n ≥ 2).
      // The single-N case (n == 1) returns the MIDDLE entry — the
      // median across the wet→dry spectrum is the most representative
      // single sample for `stride` semantics.  (Use `head` if you want
      // the wettest, `tail` for the driest.)
      if (n == 1) {
        out.push_back(total / 2);
      } else {
        for (std::size_t i = 0; i < n; ++i) {
          out.push_back((i * (total - 1)) / (n - 1));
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
                      ApertureSelectionMode mode) -> std::vector<Uid>
{
  const auto idx =
      select_aperture_indices(phase_apertures.size(), num_apertures, mode);
  std::vector<Uid> out;
  out.reserve(idx.size());
  for (const auto i : idx) {
    out.push_back(phase_apertures[i]);
  }
  return out;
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
                             std::span<const Aperture> aperture_defs)
    -> std::vector<Uid>
{
  auto selected = select_apertures(phase_apertures, num_apertures, mode);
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
                                 std::span<const Aperture> aperture_defs)
    -> PhaseApertureList
{
  if (phase_probabilities.empty() || phase_apertures.empty()
      || phase_probabilities.size() != phase_apertures.size())
  {
    return {
        .uids = ordered_phase_apertures(
            phase_apertures, num_apertures, mode, order, aperture_defs),
    };
  }

  // Select positions, then order (uid, weight) pairs with the same rules
  // as `order_apertures`, so each weight stays with its own entry.
  const auto idx =
      select_aperture_indices(phase_apertures.size(), num_apertures, mode);
  std::vector<std::pair<Uid, double>> picked;
  picked.reserve(idx.size());
  for (const auto i : idx) {
    picked.emplace_back(phase_apertures[i], phase_probabilities[i]);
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

// ─── Dependent hydrology: who keeps the scene's inflow ──────────────────────

namespace
{
/// True when element @p e keeps the scene's own value in @p stage instead
/// of the aperture's: a Flow not marked `independent_hydrology` in a
/// dependent-hydrology stage.  The aperture updater and the dedup
/// signature must apply the same rule, hence one definition.
template<typename E>
[[nodiscard]] constexpr bool keeps_scene_inflow(
    const E& e, const StageLP& stage, bool dependent_hydrology) noexcept
{
  if constexpr (std::same_as<E, FlowLP>) {
    return dependent_hydrology && stage.is_dependent_hydrology()
        && !e.is_independent_hydrology();
  } else {
    return false;
  }
}
}  // namespace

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
  std::atomic<std::uint64_t> warm_solves {0};
  std::atomic<std::uint64_t> cold_solves {0};
  std::atomic<std::uint64_t> forward_solves {0};
  std::atomic<std::uint64_t> forward_seeded {0};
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

void note_aperture_solve(bool warm) noexcept
{
  auto& st = warm_start_stats();
  bump(warm ? st.warm_solves : st.cold_solves);
}

void note_forward_seed(bool seed_given, bool seeded) noexcept
{
  auto& st = warm_start_stats();
  bump(st.forward_solves);
  if (seeded) {
    bump(st.forward_seeded);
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
      .warm_solves = take(st.warm_solves),
      .cold_solves = take(st.cold_solves),
      .forward_solves = take(st.forward_solves),
      .forward_seeded = take(st.forward_seeded),
      .forward_seed_rejected = take(st.forward_seed_rejected),
  };
}

// ─── dual_shared_bound_correction ───────────────────────────────────────────

namespace
{

/// Bound magnitudes at or above this are treated as ±∞ sentinels
/// (backends encode "unbounded" as ±1e30-ish or ±DBL_MAX, and the
/// physical view can scale them further).  Any physical flow bound is
/// orders of magnitude below.
constexpr double kDualSharedBoundSentinel = 1.0e29;

/// A finite, sub-sentinel value the correction arithmetic can trust.
[[nodiscard]] constexpr bool ds_bound_usable(double v) noexcept
{
  return std::isfinite(v) && std::abs(v) < kDualSharedBoundSentinel;
}

}  // namespace

auto dual_shared_bound_correction(std::span<const double> rep_reduced_costs,
                                  std::span<const double> rep_low,
                                  std::span<const double> rep_upp,
                                  std::span<const double> ap_low,
                                  std::span<const double> ap_upp) noexcept
    -> std::optional<double>
{
  const auto n = rep_reduced_costs.size();
  if (rep_low.size() != n || rep_upp.size() != n || ap_low.size() != n
      || ap_upp.size() != n)
  {
    return std::nullopt;
  }

  double corr = 0.0;
  for (std::size_t j = 0; j < n; ++j) {
    const double d = rep_reduced_costs[j];
    if (!std::isfinite(d)) {
      return std::nullopt;
    }
    if (d > 0.0) {
      // λ_j = d⁺ prices the lower bound:  corr += d · (l_j^a − l_j^rep).
      if (rep_low[j] != ap_low[j]) {
        if (!ds_bound_usable(rep_low[j]) || !ds_bound_usable(ap_low[j])) {
          return std::nullopt;  // bound became (un)bounded — no finite delta
        }
        corr += d * (ap_low[j] - rep_low[j]);
      }
    } else if (d < 0.0 && rep_upp[j] != ap_upp[j]) {
      // −μ_j = d⁻ prices the upper bound:  corr += d · (u_j^a − u_j^rep).
      if (!ds_bound_usable(rep_upp[j]) || !ds_bound_usable(ap_upp[j])) {
        return std::nullopt;
      }
      corr += d * (ap_upp[j] - rep_upp[j]);
    }
    // d == 0: λ = μ = 0 — the column contributes nothing regardless of
    // its bound delta (equal-sentinel bounds are skipped BEFORE any
    // subtraction above, so ∞ − ∞ can never be formed).
  }

  if (!std::isfinite(corr)) {
    return std::nullopt;
  }
  return corr;
}

// ─── solve_apertures_for_phase ──────────────────────────────────────────────

auto aperture_null_fcut_value_cut(LinearInterface& clone,
                                  std::span<const StateVarLink> links,
                                  std::span<const RelaxedVarInfo> link_infos,
                                  ColIndex alpha_col,
                                  double floor,
                                  double cut_coeff_eps)
    -> std::optional<SparseRow>
{
  // V₁ and the fixing-row duals of the Phase-1 clone are in the
  // objective's physical units (cost_factor folded, × scale_objective):
  // the slacks are priced at the absolute money price, so — unlike the
  // feasibility-cut row — nothing is divided by κ
  // (`RelaxedVarInfo::price_scale`).  Same units as every other
  // optimality cut on α (`build_aperture_elastic_value_cut`).
  const double value = clone.get_obj_value();
  if (!std::isfinite(value) || !std::isfinite(floor)) {
    return std::nullopt;
  }
  const auto duals = clone.get_row_dual();
  auto row = SparseRow {
      .lowb = floor + value,
      .uppb = LinearProblem::DblMax,
      .pivot_col = alpha_col,
  };
  row[alpha_col] = 1.0;
  for (const auto& [link, info] : std::views::zip(links, link_infos)) {
    if (!info.relaxed || info.fixing_row == RowIndex {unknown_index}) {
      continue;
    }
    // y = ∂V₁/∂(trial, LP-raw); per physical unit of the state it is
    // y / col_scale(dep).
    const double y = duals[info.fixing_row];
    if (!std::isfinite(y)) {
      return std::nullopt;
    }
    const double dep_scale = clone.get_col_scale(link.dependent_col);
    const double g = (dep_scale > 0.0) ? y / dep_scale : y;
    if (std::abs(g) < cut_coeff_eps) {
      continue;
    }
    // The clone's fixing row sits at the (box-edge nudged) trial: the
    // duals and V₁ belong there.
    const double v_hat =
        ((link.state_var != nullptr) ? link.state_var->col_sol_physical()
                                     : link.trial_value)
        + (info.trial_nudge * (dep_scale > 0.0 ? dep_scale : 1.0));
    row[link.source_col] = -g;
    row.lowb -= g * v_hat;
  }
  if (!std::isfinite(row.lowb)) {
    return std::nullopt;
  }
  return row;
}

auto build_aperture_feasibility_cut(const LinearInterface& aperture_li,
                                    std::span<const StateVarLink> links,
                                    double elastic_penalty,
                                    const SolverOptions& opts,
                                    double cut_coeff_eps)
    -> std::optional<SparseRow>
{
  auto cut = try_build_aperture_feasibility_cut(
      aperture_li, links, elastic_penalty, opts, cut_coeff_eps);
  if (!cut.has_value()) {
    return std::nullopt;
  }
  return std::move(*cut);
}

auto try_build_aperture_feasibility_cut(const LinearInterface& aperture_li,
                                        std::span<const StateVarLink> links,
                                        double elastic_penalty,
                                        const SolverOptions& opts,
                                        double cut_coeff_eps,
                                        const ApertureFcutRelax& relax,
                                        ApertureFcutRelaxOut* relax_out)
    -> std::expected<SparseRow, ApertureFcutFailure>
{
  // Crossover MUST stay on: the cut reads vertex row duals of the fixing
  // equations (same requirement as `SDDPMethod::elastic_solve`).
  auto elastic_opts = opts;
  elastic_opts.crossover = CrossoverMode::primal;
  elastic_opts.advanced_basis = false;

  auto elastic = elastic_filter_solve(aperture_li,
                                      links,
                                      elastic_penalty,
                                      elastic_opts,
                                      ElasticCostPolicy {
                                          .energy_alpha = relax.energy_alpha,
                                          .base_cost = relax.base_cost.value_or(
                                              mean_value_energy_weight(links)),
                                          .second_pass = relax.second_pass,
                                      });
  if (!elastic.has_value()) {
    return std::unexpected(ApertureFcutFailure::no_state_link);
  }
  if (!elastic->solved) {
    return std::unexpected(ApertureFcutFailure::elastic_not_optimal);
  }
  // Classical Benders feasibility cut  Σ π_i x_i ≥ Σ π_i · dep*_i  with
  // π_i = −dual(fixing row i) and dep*_i = v̂_i + dx_i the clone's repaired
  // state.  Built here rather than through `build_feasibility_cut_physical`
  // on purpose: that builder can drop every link whose slack activation
  // dx_i is ~0 (the PLP-parity filter of osicallsc.cpp, still selectable
  // with `feasibility_cut_links = plp`), which is only sound for
  // single-link repairs.  With several links and a degenerate repair
  // (all of Δ routed through one reservoir while the dual still prices a
  // shared row on both) dropping the π_j·(x_j − v̂_j) term turns the cut
  // into `x_1 ≥ v̂_1 + Δ`, which removes feasible states (x_1 < v̂_1 + Δ
  // compensated by x_2 > v̂_2).  Keeping every priced link reproduces the
  // LP-duality inequality  V(x) ≥ V(v̂) + πᵀ(x − v̂), hence validity.
  auto& clone = elastic->clone;
  const auto duals = clone.get_row_dual();
  const auto sol_raw = clone.get_col_sol_raw();
  // Null feasibility cut (no state variation left for the previous
  // phase, typically the trial already at the edge of its box): export
  // the optimality cut of THIS elastic solve instead (value + fixing-row
  // duals, no second solve).  Only for a solved clone with finite duals.
  const auto export_null_value_cut = [&]
  {
    if (relax_out == nullptr || relax.alpha_col == ColIndex {unknown_index}
        || !relax.value_floor.has_value())
    {
      return;
    }
    relax_out->null_value_cut =
        aperture_null_fcut_value_cut(clone,
                                     links,
                                     elastic->link_infos,
                                     relax.alpha_col,
                                     *relax.value_floor,
                                     cut_coeff_eps);
  };
  auto cut = SparseRow {
      .lowb = 0.0,
      .uppb = LinearProblem::DblMax,
  };
  double separation = 0.0;  // Σ π_i dx_i = V(v̂) / penalty-scale > 0
  for (const auto& [link, info] : std::views::zip(links, elastic->link_infos)) {
    if (!info.relaxed || info.fixing_row == RowIndex {unknown_index}) {
      continue;
    }
    // ÷ κ (`RelaxedVarInfo::price_scale`): the dual in the legacy price
    // unit, so the row, the separation and the eps / margin / repeat
    // tests below are the legacy ones (homogeneous Phase-1 clone).
    const double pi = -duals[info.fixing_row] / info.price_scale;
    if (!std::isfinite(pi)) {
      // Poisoned duals: no cut rather than a bad one.
      return std::unexpected(ApertureFcutFailure::degenerate);
    }
    if (std::abs(pi) < cut_coeff_eps) {
      continue;
    }
    const double sup_val = sol_raw[info.sup_col];
    const double sdn_val = sol_raw[info.sdn_col];
    const double dep_scale = clone.get_col_scale(link.dependent_col);
    const double dx_phys = (sdn_val - sup_val) * dep_scale;
    const double v_hat_phys = (link.state_var != nullptr)
        ? link.state_var->col_sol_physical()
        : link.trial_value;
    // The clone bounds dep to the source box, so the clamp only absorbs
    // solver tolerance; it can never tighten the cut.
    const double repaired =
        std::clamp(v_hat_phys + dx_phys, link.source_low, link.source_upp);
    // π is ∂w/∂v̂_LP (the fixing row is LP-raw); the cut is in physical
    // units, so each link takes π / col_scale(dep).  Without it, links on
    // different energy scales get mis-weighted and the row stops being a
    // subgradient of w (same as build_feasibility_cut_physical).
    const double pi_phys = (dep_scale > 0.0) ? pi / dep_scale : pi;
    cut[link.source_col] = pi_phys;
    cut.lowb += pi_phys * repaired;
    separation += pi_phys * (repaired - v_hat_phys);
  }
  // An empty row is `0 ≥ rhs` (useless or poisoned); a row that does not
  // cut off the trial point adds nothing — never return either.
  if (cut.cmap.empty()) {
    export_null_value_cut();
    return std::unexpected(ApertureFcutFailure::no_link_duals);
  }
  // `aperture_fcut_eps` (0 = off → margin 0, today's cut): only a cut
  // that REPEATS the previous cut of this aperture (normalised distance
  // <= `aperture_fcut_repeat_tol`) is relaxed; its k-th consecutive
  // repeat moves it outward by k·eps·max(1, |r|) + |Δ|, PLP's
  // `rhs + FactEPS·|rhs|` grown with k.  A changed cut is a new cut
  // (margin 0, k restarts at 0).  The margin also separates a repeated
  // cut whose repair distance alone is ~0.
  const bool same = relax.eps > 0.0 && relax.previous != nullptr
      && aperture_fcut_same(*relax.previous, cut, relax.same_tol);
  const int streak = same ? std::max(0, relax.previous_streak) + 1 : 0;
  const double margin = same
      ? aperture_fcut_margin(relax.eps, streak, cut.lowb, separation)
      : 0.0;
  if (relax_out != nullptr) {
    // The un-margined row is the next `previous`, kept even when it is
    // rejected as degenerate below: its repeat then gets a margin.
    *relax_out = ApertureFcutRelaxOut {
        .margin = 0.0,
        .same = same,
        .streak = streak,
        .base = relax.eps > 0.0 ? std::optional<SparseRow> {cut}
                                : std::optional<SparseRow> {},
    };
  }
  if (!std::isfinite(cut.lowb)) {
    return std::unexpected(ApertureFcutFailure::degenerate);
  }
  if (!(separation + margin > cut_coeff_eps)) {
    export_null_value_cut();
    return std::unexpected(ApertureFcutFailure::degenerate);
  }
  cut.lowb += margin;
  if (relax_out != nullptr) {
    relax_out->margin = margin;
  }
  sddp_afcut_tag.apply_to(cut);
  return cut;
}

auto build_aperture_elastic_value_cut(const LinearInterface& aperture_li,
                                      std::span<const StateVarLink> links,
                                      ColIndex alpha_col,
                                      double penalty,
                                      const SolverOptions& opts,
                                      double cut_coeff_eps,
                                      double energy_alpha,
                                      std::optional<double> base_cost,
                                      std::optional<LPAlgo> second_pass)
    -> std::optional<SparseRow>
{
  // Vertex duals of the fixing rows (same requirement as the
  // feasibility-cut builder).
  auto elastic_opts = opts;
  elastic_opts.crossover = CrossoverMode::primal;
  elastic_opts.advanced_basis = false;
  auto elastic = elastic_value_solve(
      aperture_li,
      links,
      penalty,
      elastic_opts,
      ElasticCostPolicy {
          .energy_alpha = energy_alpha,
          .base_cost = base_cost.value_or(mean_value_energy_weight(links)),
          .second_pass = second_pass,
      });
  if (!elastic.has_value() || !elastic->solved) {
    return std::nullopt;
  }
  auto& clone = elastic->clone;
  const double value = clone.get_obj_value();
  if (!std::isfinite(value)) {
    return std::nullopt;
  }
  const auto duals = clone.get_row_dual();
  auto row = SparseRow {
      .lowb = value,
      .uppb = LinearProblem::DblMax,
      .pivot_col = alpha_col,
  };
  row[alpha_col] = 1.0;
  for (const auto& [link, info] : std::views::zip(links, elastic->link_infos)) {
    if (!info.relaxed || info.fixing_row == RowIndex {unknown_index}) {
      continue;
    }
    // y = ∂V_el/∂(trial, LP-raw) of the fixing row dep + sup − sdn =
    // trial; per physical unit of the state it is y / col_scale(dep)
    // (same lift as the reduced costs of `build_benders_cut_physical`).
    const double y = duals[info.fixing_row];
    if (!std::isfinite(y)) {
      return std::nullopt;
    }
    const double dep_scale = clone.get_col_scale(link.dependent_col);
    const double g = (dep_scale > 0.0) ? y / dep_scale : y;
    if (std::abs(g) < cut_coeff_eps) {
      continue;
    }
    const double v_hat = (link.state_var != nullptr)
        ? link.state_var->col_sol_physical()
        : link.trial_value;
    row[link.source_col] = -g;
    row.lowb -= g * v_hat;
  }
  if (!std::isfinite(row.lowb)) {
    return std::nullopt;
  }
  return row;
}

auto probability_preserving_aperture_cut(std::vector<SparseRow> cuts,
                                         std::vector<double> weights,
                                         double failed_weight,
                                         double floor,
                                         ColIndex alpha_col) -> SparseRow
{
  double all_weight = failed_weight;
  for (const double w : weights) {
    all_weight += w;
  }
  if (cuts.empty() || cuts.size() != weights.size() || !(all_weight > 0.0)) {
    return {};
  }
  // Σ_F pₖ cₖ(x) + Σ_D pₖ·L with pₖ normalised over EVERY aperture
  // attempted (feasible + failed): the failed mass enters as the bound
  // row α ≥ L, so α's coefficient sums to exactly 1.
  for (auto& w : weights) {
    w /= all_weight;
  }
  if (failed_weight > 0.0) {
    auto bound_row = SparseRow {
        .lowb = floor,
        .uppb = LinearProblem::DblMax,
    };
    bound_row[alpha_col] = 1.0;
    cuts.push_back(std::move(bound_row));
    weights.push_back(failed_weight / all_weight);
  }
  return probability_weighted_benders_cut(cuts, weights);
}

namespace
{

/// `aperture_failure_value`: may this failed aperture be valued (stale /
/// elastic cut) instead of dropped?  `wettest` values PROVEN
/// infeasibilities only (mass transfer, else stale): a timed-out /
/// abandoned / non-optimal solve stays a dropped solver failure, as
/// under `drop_weighting`.
[[nodiscard]] bool sddp_aperture_may_value(
    const ApertureDropCutPolicy* policy,
    const ApertureCutResult& result) noexcept
{
  return policy != nullptr && policy->values_failures()
      && (policy->failure_value != ApertureFailureValue::wettest
          || sddp_aperture_proven_infeasible(result));
}

/// Per-cell failure counts added to `ApertureFailureHooks::stats`.
struct SddpApertureFailureCounts
{
  int rescued {0};
  int timed_out {0};
  int abandoned {0};
  int non_optimal {0};
  int infeasible {0};
};

void sddp_aperture_add_failure_stats(const ApertureFailureHooks* hooks,
                                     const SddpApertureFailureCounts& counts)
{
  if (hooks == nullptr || hooks->stats == nullptr) {
    return;
  }
  auto& st = *hooks->stats;
  st.rescued.fetch_add(counts.rescued);
  st.timed_out.fetch_add(counts.timed_out);
  st.abandoned.fetch_add(counts.abandoned);
  st.non_optimal.fetch_add(counts.non_optimal);
  st.infeasible.fetch_add(counts.infeasible);
}

/// Cross-iteration bookkeeping of a cell's dropped apertures (issue
/// #551): records them in @p drop_tracker and logs the soft→hard
/// switches and the newly persistent drops.  Empty record without a
/// tracker.
[[nodiscard]] auto sddp_aperture_record_drops(
    ApertureDropTracker* drop_tracker,
    const ApertureFeasibilityCuts* feasibility_cuts,
    IterationIndex iteration_index,
    SceneUid scene_uid_val,
    PhaseUid phase_uid_val,
    int n_solved,
    std::span<const ApertureDrop> dropped_apertures) -> ApertureDropRecord
{
  ApertureDropRecord drop_record;
  if (drop_tracker != nullptr) {
    drop_record = drop_tracker->record(scene_uid_val,
                                       phase_uid_val,
                                       iteration_index,
                                       n_solved,
                                       dropped_apertures);
    // `feasibility_cut_reforward` cuts from the first infeasibility: no
    // soft→hard switch to report.
    const bool report_switch =
        feasibility_cuts == nullptr || !feasibility_cuts->reforward;
    for (const auto& sw : drop_record.newly_hard) {
      if (!report_switch) {
        break;
      }
      SPDLOG_INFO(
          "{}: aperture a{} switches to feasibility cuts after {} "
          "infeasible drop(s) (scene {}, phase {}, aperture {}, "
          "aperture_fcut_after_drops = {})",
          sddp_log("Aperture",
                   gtopt::uid_of(iteration_index),
                   scene_uid_val,
                   phase_uid_val),
          sw.aperture_uid,
          sw.drops,
          scene_uid_val,
          phase_uid_val,
          sw.aperture_uid,
          drop_tracker->hard_after_drops().value_or(0));
    }
    for (const auto& pd : drop_record.newly_persistent) {
      SPDLOG_WARN(
          "{}: persistent aperture infeasibility — aperture a{} dropped in "
          "{} consecutive iterations (scene {}, phase {}, aperture {}).  The "
          "model lacks relatively complete recourse for this aperture (e.g. "
          "a hard `efin` without `efin_cost`, or a full reservoir without a "
          "spillway under a wetter aperture): it is dropped every "
          "iteration (expected cut per aperture_drop_weighting) and the run "
          "will not be reported as converged while it is dropped.  See "
          "docs/methods/sddp.md (Infeasible apertures).",
          sddp_log("Aperture",
                   gtopt::uid_of(iteration_index),
                   scene_uid_val,
                   phase_uid_val),
          pd.aperture_uid,
          pd.consecutive,
          scene_uid_val,
          phase_uid_val,
          pd.aperture_uid);
    }
  }
  return drop_record;
}

/// Null aperture fcut → the feasible result valued by the optimality cut
/// of the same elastic solve (`sddp_aperture_null_fcut_as_feasible`);
/// @p base carries the aperture's uid, weight, solve time and retry flag.
[[nodiscard]] ApertureCutResult sddp_aperture_null_fcut_result(
    SparseRow value_cut,
    const ApertureContext& context,
    IterationIndex iteration_index,
    const ApertureCutResult& base)
{
  sddp_aperture_cut_tag.apply_to(value_cut);
  value_cut.variable_uid = std::get<1>(context);
  value_cut.context = context;
  SPDLOG_INFO(
      "SDDP Aperture [i{} s{} p{} a{}]: aperture a{} fcut null at box edge "
      "→ value cut from the fcut duals",
      gtopt::uid_of(iteration_index),
      std::get<0>(context),
      std::get<1>(context),
      base.ap_uid,
      base.ap_uid);
  auto result = sddp_aperture_null_fcut_as_feasible(
      base.ap_uid, base.weight, base.solve_s, std::move(value_cut));
  result.retried_cold = base.retried_cold;
  return result;
}

}  // namespace

// Already 835 statements on master (threshold 800); its split is a
// separate refactor.
// NOLINTNEXTLINE(readability-function-size)
auto solve_apertures_for_phase(
    [[maybe_unused]] SceneIndex scene_index,
    [[maybe_unused]] PhaseIndex phase_index,
    const PhaseStateInfo& src_state,
    ColIndex src_alpha_col,
    const ScenarioLP& base_scenario,
    std::span<const ScenarioLP> all_scenarios,
    std::span<const Aperture> aperture_defs,
    std::span<const Uid> phase_apertures,
    int total_cuts,
    SystemLP& sys,
    const PhaseLP& phase_lp,
    const SolverOptions& opts,
    [[maybe_unused]] const LabelMaker& label_maker,
    [[maybe_unused]] const std::string& log_directory,
    SceneUid scene_uid_val,
    PhaseUid phase_uid_val,
    const ApertureChunkSubmitFunc& submit_fn,
    double aperture_timeout,
    [[maybe_unused]] bool save_aperture_lp,
    const ApertureDataCache& aperture_cache,
    IterationIndex iteration_index,
    double cut_coeff_eps,
    LpDebugWriter* lp_debug_writer,
    bool use_manual_clone,
    int chunk_size,
    SDDPWorkPool* pool_for_slot_release,
    std::span<const StateVarLink> cut_links,
    ApertureSolveMode aperture_solve_mode,
    const Basis* seed_basis,
    Basis* captured_basis_out,
    int aperture_screen_count,
    Basis* last_basis_out,
    ApertureDropTracker* drop_tracker,
    ApertureFeasibilityCuts* feasibility_cuts,
    bool warm_presolve,
    ApertureDropCutPolicy* drop_cut_policy,
    const ApertureFailureHooks* failure_hooks,
    bool dependent_hydrology,
    ApertureDedupStats* dedup_stats,
    std::span<const double> phase_aperture_probabilities)
    -> std::optional<SparseRow>
{
  const auto& phase_li = sys.linear_interface();

  // Soft→hard switch: snapshot the apertures of this cell that
  // already crossed `aperture_fcut_after_drops` (read-only for the chunk
  // tasks below; the tracker is updated after they all finished).
  if (feasibility_cuts != nullptr && drop_tracker != nullptr
      && feasibility_cuts->after_drops > 0)
  {
    feasibility_cuts->hard_apertures =
        drop_tracker->hard_apertures(scene_uid_val, phase_uid_val);
  }
  // `aperture_fcut_eps`: the repetition counters k of this cell, same
  // read-only snapshot discipline.
  if (feasibility_cuts != nullptr && drop_tracker != nullptr
      && feasibility_cuts->relax_enabled())
  {
    feasibility_cuts->repeats =
        drop_tracker->infeasible_repeats(scene_uid_val, phase_uid_val);
    feasibility_cuts->last_cuts =
        drop_tracker->last_fcuts(scene_uid_val, phase_uid_val);
  }
  // `aperture_failure_value`: the last per-aperture optimality cuts of
  // this cell (the `stale` values), same snapshot discipline.
  if (drop_cut_policy != nullptr && drop_tracker != nullptr
      && drop_cut_policy->values_failures())
  {
    drop_cut_policy->stale_cuts =
        drop_tracker->last_value_cuts(scene_uid_val, phase_uid_val);
  }

  // Dual-shared modes (Lemma AP2): solve the highest-weight
  // representative aperture exactly, synthesize every other aperture's
  // cut from its vertex duals (`dual_shared_bound_correction`), and —
  // under `screened` — re-solve the top-`aperture_screen_count`
  // synthesized cuts by |correction| on the resident basis.
  const bool ds_mode = aperture_solve_mode == ApertureSolveMode::dual_shared
      || aperture_solve_mode == ApertureSolveMode::screened;

  // Cross-iteration first-aperture warm start (aperture_seed_basis).  Only
  // composes with the vertex-cut modes — `reduced_cost` reads the cut from
  // the interior point and has no basis to seed or capture.
  const bool seed_enabled =
      aperture_solve_mode != ApertureSolveMode::reduced_cost;
  const Basis* const effective_seed =
      (seed_enabled && seed_basis != nullptr && !seed_basis->empty())
      ? seed_basis
      : nullptr;
  const bool capture_basis = seed_enabled && captured_basis_out != nullptr;
  // Written only by the first chunk's task, read only after every future has
  // joined (happens-before via the future) — no synchronisation needed.
  std::optional<Basis> captured_first_basis;
  // Same contract for the chain's LAST optimal basis (first chunk only):
  // the cut-aware seed for next iteration's forward solve of this cell.
  std::optional<Basis> captured_last_basis;

  // Apply aperture timeout to solver options if configured.
  // Crossover policy (see `ApertureSolveMode`):
  //   - `cold` / `warm`: honour the user's crossover setting.  Aperture
  //     cuts are built from reduced costs (`get_col_cost_raw`); the cold
  //     seed defaults to barrier + crossover so the cut comes from a
  //     vertex.  Simplex (the warm re-solve) always has a basis, so
  //     crossover is a no-op there.
  //   - `reduced_cost`: barrier; cut taken from reduced costs.  This used to
  //     request `crossover = false` ("no crossover", interior reduced costs)
  //     but on CPLEX the `BarCrossAlg = -1` was silently rejected, so the
  //     solve always crossed over (auto → vertex reduced costs).
  //     `automatic` reproduces that real, validated behaviour; their
  //     tolerance-level noise is filtered by `cut_coeff_eps`.  Switching to
  //     `CrossoverMode::none` now genuinely yields interior reduced costs,
  //     which changes the cut sequence and breaks cascade LB≤UB checks — so
  //     it is deferred to a deliberate, re-validated change, not flipped here.
  auto aperture_opts = opts;
  if (aperture_timeout > 0.0) {
    aperture_opts.time_limit = aperture_timeout;
  }
  if (aperture_solve_mode == ApertureSolveMode::reduced_cost) {
    aperture_opts.algorithm = LPAlgo::barrier;
    aperture_opts.crossover = CrossoverMode::automatic;
  }

  // Build the effective aperture list for this phase
  const auto effective_apertures = build_effective_apertures(
      aperture_defs, phase_apertures, phase_aperture_probabilities);

  if (effective_apertures.empty()) {
    return std::nullopt;
  }

  // ── Submit all aperture tasks to the pool ────────────────────────────
  //
  // Each task is a complete unit: clone → update (apply aperture bounds)
  // → solve (cold barrier, no warm-start — see the solve site below) →
  // build cut.  Tasks are independent (separate LP clones) and execute
  // concurrently in the SDDP work pool.

  const auto phase_start = std::chrono::steady_clock::now();
  const auto caller_tid = std::this_thread::get_id();

  SPDLOG_TRACE(
      "SDDP Aperture [i{} s{} p{}]: starting {} aperture(s) [thread {}]",
      gtopt::uid_of(iteration_index),
      scene_uid_val,
      phase_uid_val,
      effective_apertures.size(),
      std::hash<std::thread::id> {}(caller_tid) % 10000);

  // ── Per-task cloning from a shared source LP ─────────────────────────
  //
  // Two clone routes coexist, selected by `use_manual_clone`:
  //
  //   * Native route (`use_manual_clone == false`, legacy default).
  //     Each aperture task calls `phase_li.clone(CloneKind::shallow)`,
  //     which goes through the backend's native `clone()` (e.g.
  //     `CPXcloneprob`).  This must be globally serialised under
  //     `s_global_clone_mutex` because the underlying solver has
  //     process-wide internal state (environment, allocator mutex,
  //     licence manager) that is not reentrant across threads during
  //     `CPXcloneprob`.  On the large hydrothermal case compress run we
  //     observed 3 threads GPF'ing at the same IP inside the solver's
  //     shared lib, which is the fingerprint of concurrent cloneprob
  //     without a process-global lock (commit `1d7a05c1`).  The
  //     previous per-scene mutex was insufficient: it serialised
  //     within one scene's apertures but allowed 16 cross-scene
  //     clones to race.
  //
  //   * Manual route (`use_manual_clone == true`).  Each aperture
  //     task calls `phase_li.clone_from_flat(CloneKind::shallow)`,
  //     which builds the clone via `CPXcreateprob` + `CPXaddrows`
  //     into a freshly-opened CPLEX env.  Those calls are env-local
  //     and have no process-global side effects, so the manual
  //     route does NOT acquire the global mutex — 80 aperture
  //     clones can be built in parallel.  Pre-condition: the
  //     source `phase_li` must hold a decompressed
  //     `FlatLinearProblem` snapshot (satisfied during the aperture
  //     window by the `DecompressionGuard` at
  //     `sddp_aperture_pass.cpp:390, 579`).  See
  //     `LinearInterface::clone_from_flat` for full contract.
  //
  // Keep this lock (needed for CPLEX, measured negligible); see the note
  // on `s_native_clone_mutex` in `LinearInterface::clone()`.
  static std::mutex s_global_clone_mutex;
  auto* clone_mutex = &s_global_clone_mutex;

  // ── Pre-filter: drop apertures with no resolvable source ────────────
  //
  // An aperture whose ``source_scenario`` is neither in the forward
  // ``all_scenarios`` set nor backed by an ``aperture_cache`` cannot
  // be solved.  Filtering happens here (not inside the chunk task)
  // so the chunk-shape fed to ``partition_apertures`` already
  // excludes unsolvable entries — the inner serial loop never has
  // to early-out, and the per-chunk UID memo stays consistent.
  struct PreparedAperture
  {
    std::reference_wrapper<const Aperture> aperture;
    int count {};
    std::ptrdiff_t scenario_idx {-1};  // -1 = use aperture_cache fallback
    /// Explicit per-phase weight (`Phase::aperture_probabilities`).
    std::optional<double> probability {};
    /// `aperture_dedup`: Σ weight of the identical apertures merged into
    /// this one (0 when none).
    double merged_weight {0.0};

    /// Weight of this aperture alone: the per-phase weight when given,
    /// else count × probability (a non-positive probability_factor
    /// counts as 1).  Same rule as `ApertureEntry::weight`.
    [[nodiscard]] double own_weight() const noexcept
    {
      return ApertureEntry {
          .aperture = aperture,
          .count = count,
          .probability = probability,
      }
          .weight();
    }
    /// Weight of this aperture's term in the expected cut.
    [[nodiscard]] double weight() const noexcept
    {
      return own_weight() + merged_weight;
    }
  };
  std::vector<PreparedAperture> prepared;
  prepared.reserve(effective_apertures.size());
  int n_skipped = 0;
  // Probability mass of the apertures with no source: part of Q(x) =
  // Σ_k pₖ Qₖ(x) like any other, so it is counted as DROPPED (charged
  // the floor, or the cut skipped), never silently left out of the
  // denominator.
  double skipped_weight = 0.0;
  for (const auto& entry : effective_apertures) {
    const auto& ap_ref = entry.aperture;
    const auto& aperture = ap_ref.get();
    const ApertureUid ap_uid = make_uid<Scenario>(aperture.uid);
    const auto scen_it = std::ranges::find_if(
        all_scenarios,
        [&aperture](const auto& scen)
        { return Uid {scen.uid()} == aperture.source_scenario; });
    if (scen_it == all_scenarios.end() && aperture_cache.empty()) {
      SPDLOG_INFO(
          "SDDP Aperture [i{} s{} p{} a{}]: source_scenario {} not found and "
          "no aperture cache, skipping",
          gtopt::uid_of(iteration_index),
          scene_uid_val,
          phase_uid_val,
          ap_uid,
          aperture.source_scenario);
      ++n_skipped;
      skipped_weight += entry.weight();
      continue;
    }
    const auto idx = scen_it == all_scenarios.end()
        ? std::ptrdiff_t {-1}
        : std::distance(all_scenarios.begin(), scen_it);
    prepared.push_back({
        .aperture = ap_ref,
        .count = entry.count,
        .scenario_idx = idx,
        .probability = entry.probability,
    });
  }

  // ── aperture_dedup: solve identical apertures once ──────────────────
  //
  // Two apertures are identical when they would write the same values
  // into the aperture LP.  The signature lists, for every updatable
  // element, every stage of the phase and every block of the stage, the
  // value the aperture provides (a superset of what `update_aperture`
  // reads), after the dependent-hydrology rule: a Flow that keeps the
  // scene's own inflow contributes nothing.  Identical apertures give
  // identical LPs, hence identical cuts, so the group is solved once and
  // its term enters the expected cut with the summed weight
  // Σ weight (count × probability, or the per-phase
  // weights) — the same expected cut as solving every copy.
  // The first of a group in solve order represents it (drop tracking,
  // feasibility cuts and logs carry its uid).
  if (dedup_stats != nullptr && !prepared.empty()) {
    // The groups are the same for every scene and iteration: build the
    // signatures once per phase (cache keyed by the uid list in solve
    // order and the dependent-hydrology flag).
    std::vector<Uid> group_key;
    group_key.reserve(prepared.size() + 1);
    for (const auto& prep : prepared) {
      group_key.push_back(prep.aperture.get().uid);
    }
    group_key.push_back(dependent_hydrology ? Uid {1} : Uid {0});
    auto cached = dedup_stats->cached_groups(phase_uid_val, group_key);
    if (!cached.has_value()) {
      std::vector<ApertureSignature> signatures;
      signatures.reserve(prepared.size());
      for (const auto& prep : prepared) {
        const auto& aperture = prep.aperture.get();
        const ScenarioLP* scen_ptr = prep.scenario_idx >= 0
            ? &all_scenarios[static_cast<std::size_t>(prep.scenario_idx)]
            : nullptr;
        const ScenarioUid cache_uid =
            make_uid<Scenario>(aperture.source_scenario);
        ApertureSignature sig;
        const auto visitor = [&](const auto& e) -> bool
        {
          using E = std::remove_cvref_t<decltype(e)>;
          if constexpr (HasUpdateAperture<E>) {
            for (const auto& stage : phase_lp.stages()) {
              if (keeps_scene_inflow(e, stage, dependent_hydrology)) {
                continue;
              }
              for (const auto& block : stage.blocks()) {
                append_aperture_value(
                    sig,
                    scen_ptr != nullptr
                        ? e.aperture_value(
                              scen_ptr->uid(), stage.uid(), block.uid())
                        : aperture_cache.lookup(
                              E::Element::class_name.full_name(),
                              e.id().second,
                              cache_uid,
                              stage.uid(),
                              block.uid()));
              }
            }
          }
          return true;
        };
        visit_elements(sys.collections(), visitor);
        signatures.push_back(std::move(sig));
      }
      cached = group_identical_apertures(signatures);
      dedup_stats->store_groups(phase_uid_val, std::move(group_key), *cached);
    }
    const auto& rep = *cached;

    ApertureDedupReport report;
    std::vector<int> group_size(prepared.size(), 0);
    for (std::size_t i = 0; i < prepared.size(); ++i) {
      report.listed += prepared[i].count;
      group_size[rep[i]] += prepared[i].count;
      if (rep[i] != i) {
        prepared[rep[i]].merged_weight += prepared[i].own_weight();
      }
    }
    for (std::size_t i = 0; i < prepared.size(); ++i) {
      if (rep[i] == i) {
        ++report.distinct;
      }
      if (group_size[rep[i]] > 1) {
        report.max_multiplicity =
            std::max(report.max_multiplicity, group_size[rep[i]]);
        report.repeated.push_back(prepared[i].aperture.get().uid);
      }
    }
    // Keep the representatives, in solve order.
    std::size_t kept = 0;
    for (std::size_t i = 0; i < prepared.size(); ++i) {
      if (rep[i] == i) {
        if (kept != i) {
          prepared[kept] = prepared[i];
        }
        ++kept;
      }
    }
    const auto merged_solves = prepared.size() - kept;
    prepared.erase(prepared.begin() + static_cast<std::ptrdiff_t>(kept),
                   prepared.end());
    dedup_stats->record(phase_uid_val, std::move(report), merged_solves);
  }

  // ── Dual-shared: rotate the representative to the front ────────────
  //
  // The representative anchors the shared dual point, so pick the
  // highest-weight (per-phase weight, else count × probability_factor)
  // aperture — it carries
  // the largest share of the expected cut, and every synthesized
  // intercept is exact at zero delta from it.  `std::ranges::rotate`
  // preserves the relative order of the rest (memo/duplicate semantics
  // unchanged).
  if (ds_mode && prepared.size() > 1) {
    const auto rep_it = std::ranges::max_element(
        prepared, {}, [](const PreparedAperture& p) { return p.weight(); });
    std::ranges::rotate(prepared, rep_it);
  }

  // ── Wrap prepared entries as ApertureEntry spans for partitioning ──
  //
  // ``partition_apertures`` operates on ``ApertureEntry`` (which holds
  // the same {aperture, count} pair, minus the resolved scenario_idx).
  // Build a parallel ``ApertureEntry`` view so the partition helper
  // can be reused unchanged; the chunk task indexes into ``prepared``
  // for the resolved scenario_idx.
  std::vector<ApertureEntry> prepared_view;
  prepared_view.reserve(prepared.size());
  for (const auto& p : prepared) {
    prepared_view.push_back({
        .aperture = p.aperture,
        .count = p.count,
        .probability = p.probability,
    });
  }
  // Dual-shared forces a SINGLE chunk: the synthesis needs the
  // representative's snapshot resident in the same task as every
  // non-representative aperture (and there is nothing to fan out — no
  // per-aperture solves remain).
  const int effective_chunk_size = (ds_mode && !prepared_view.empty())
      ? static_cast<int>(prepared_view.size())
      : chunk_size;
  const auto chunks = partition_apertures(prepared_view, effective_chunk_size);

  // ── Submit one task per chunk ──────────────────────────────────────
  //
  // Each chunk task body:
  //   1. Clones the phase LP **once** (manual `clone_from_flat` w/
  //      replay if available, else mutex-serialised native `clone()`).
  //   2. Iterates its assigned apertures serially, for each:
  //      a. Per-chunk UID memo — adjacent (or in-chunk) duplicates
  //         reuse the previous cut + status, replacing only the
  //         per-instance weight.  Saves the full visitor traversal
  //         and the LP resolve.
  //      b. Always runs the visitor (no `is_base_scenario` short-
  //         circuit — in chunked mode the clone already carries the
  //         previous aperture's bounds, so the base-scenario aperture
  //         must re-overwrite to base values explicitly).  The
  //         per-element ``update_aperture`` overwrites its LP entries
  //         (flow col bounds; AR-row RHS under ``Flow.inflow_model``)
  //         for every (stage, block) its data covers, so apertures
  //         with the same coverage fully overwrite each other — no
  //         snapshot/restore needed.  Precondition: every aperture's
  //         data covers the same (stage, block) set; a sparser
  //         aperture inherits the previous aperture's values.
  //      c. Solves; build cut from reduced costs.
  //   3. Returns one ``ApertureCutResult`` per inner aperture in
  //      input order.
  std::vector<std::future<ApertureChunkResult>> futures;
  futures.reserve(chunks.size());
  for (std::size_t chunk_idx = 0; chunk_idx < chunks.size(); ++chunk_idx) {
    const auto chunk = chunks[chunk_idx];
    // Only the first chunk (which owns the cell's first aperture) captures
    // the basis to persist for next iteration's seed.
    const bool do_capture = capture_basis && chunk_idx == 0;
    const bool do_capture_last = last_basis_out != nullptr && chunk_idx == 0;
    futures.push_back(submit_fn(
        [&, chunk, clone_mutex, use_manual_clone, do_capture, do_capture_last]
        -> ApertureChunkResult
        {
          const auto chunk_start = std::chrono::steady_clock::now();
          const auto task_tid = std::this_thread::get_id();

          // ── Single LP clone per chunk ────────────────────────────
          //
          // Manual route (parallel-safe, no global mutex): builds the
          // clone via `CPXcreateprob` + `CPXaddrows` on a fresh env,
          // then replays `m_replay_.active_cuts()` so cuts on α_p
          // installed by the previous backward iteration (phase p+1)
          // are visible to every aperture in this chunk.
          // Native route: `CPXcloneprob` copies the live backend
          // (cuts included) under the process-global clone mutex.
          LinearInterface clone = [&]
          {
            if (use_manual_clone && phase_li.has_snapshot_data()) {
              return phase_li.clone_from_flat(
                  LinearInterface::CloneKind::shallow);
            }
            const std::scoped_lock lock(*clone_mutex);
            return phase_li.clone(LinearInterface::CloneKind::shallow);
          }();

          ApertureChunkResult results;
          results.reserve(chunk.size());

          // Per-chunk UID memo (linear search — chunk_size is small,
          // K ≈ 4..16 in production).  Maps an already-solved
          // aperture UID to its index inside `results` so duplicates
          // copy the cut + feasibility but use this instance's
          // weight = ap_count × probability_factor (or the per-phase weight).
          struct MemoEntry
          {
            ApertureUid uid;
            std::size_t idx;
          };
          std::vector<MemoEntry> seen;
          seen.reserve(chunk.size());

          // ── Warm-start state (aperture_solve_mode == warm) ──────────
          // The FIRST solved aperture in this chunk runs cold (barrier +
          // crossover, leaving an optimal basis on the shared clone);
          // every subsequent aperture re-optimizes that resident basis
          // with a warm simplex solve.  `update_aperture` deltas
          // (column bounds / equality-row RHS) keep the basis valid —
          // no basis is saved/restored, the clone's resident basis is
          // reused in place.
          //
          // INVARIANT this relies on: every aperture in a chunk belongs
          // to the SAME (scene, phase).  This holds by construction —
          // `solve_apertures_for_phase` is called once per
          // (scene_index, phase_index); `partition_apertures` only splits
          // that single phase's `effective_apertures` into contiguous
          // subspans; the clone is that phase's LP; and the aperture
          // system (hence the LP *matrix* and replayed cuts) is resolved
          // per (scene, phase), not per aperture.  So all apertures in a
          // chunk share an identical matrix and differ only in the
          // flow-col bounds / equality-row RHS `update_aperture`
          // rewrites — exactly the condition under which the resident
          // basis stays valid.  A
          // future refactor that batched apertures across phases/scenes
          // into one chunk would break this and must NOT reuse the clone.
          SolverOptions warm_opts = aperture_opts;
          warm_opts.advanced_basis = true;
          // Apertures differ only in flow-col BOUNDS and equality-row
          // RHS (update_aperture; the RHS case is the AR inflow model
          // and the profile elements) — both delta kinds preserve dual
          // feasibility of the resident basis, so dual simplex resumes
          // from it efficiently, whereas primal would restart from a
          // primal-infeasible point.  Use dual for the warm re-solve.
          warm_opts.algorithm = LPAlgo::dual;
          // Presolve for the warm solve: OFF by default (legacy).  CPLEX
          // crushes an advanced basis through LP presolve (ADVIND = 1), so
          // `aperture_warm_presolve = true` keeps the resident basis AND the
          // reduced model (PLP's `osi_lp_dualopt` setting).  Backends that
          // discard the basis when presolving (HiGHS) must keep it off.
          warm_opts.presolve = warm_presolve;

          // Coordinated-seed cold anchor: when the seed scheme is active, the
          // FIRST aperture (no resident basis — iteration 1) solves barrier +
          // primal-crossover instead of the .prm's cold method.  This lands on
          // a deterministic vertex basis fast (vs a ~13k-iteration cold dual
          // simplex), and that canonical basis anchors every subsequent dual
          // warm start (the within-chunk chain and next iterations' seeds).
          // `force_barrier_crossover` overrides any .prm-pinned LPMethod.
          SolverOptions cold_opts = aperture_opts;
          if (capture_basis) {
            cold_opts.algorithm = LPAlgo::barrier;
            cold_opts.crossover = CrossoverMode::primal;
            cold_opts.force_barrier_crossover = true;
          }
          bool clone_has_basis = false;
          // Whether an aperture of this chunk was already solved on `clone`.
          bool solved_on_clone = false;
          // Whether the most recent actual solve on `clone` was optimal,
          // i.e. its resident basis is an optimal basis worth persisting.
          bool last_solve_feasible = false;

          // Marks the chunk's first actual solve.  The cross-iteration seed
          // (`set_basis`) and the cold anchor are applied to this first solve
          // ONLY — see the in-loop block below.  `set_basis` is deliberately
          // deferred to AFTER `update_aperture` + `relax_integers` so that
          // neither the inflow-bound write nor a MILP→LP `CPXchgprobtype`
          // (which discards a basis) can wipe the copied seed before it is
          // used.  On a pure-LP `relax_integers` is a no-op, but doing it in
          // this order keeps the seed robust when the clone carries integers.
          bool first_solve_pending = true;

          // Instrumentation: split solve wall-time into the cold seed and
          // the warm re-solves so the speedup is observable in the logs.
          double cold_solve_s = 0.0;
          double warm_solve_s = 0.0;
          int n_cold_solves = 0;
          int n_warm_solves = 0;

          // ── Dual-shared state (modes dual_shared / screened only) ──
          //
          // The first feasible EXACT solve in the chunk becomes the
          // representative: its physical reduced costs, physical column
          // bounds (as solved) and built cut are snapshotted; every
          // later aperture whose deltas are clean (finite, sub-sentinel,
          // column-bound-only) gets a synthesized cut = representative
          // cut with `lowb += corr` (Lemma AP2).
          struct DsRepresentative
          {
            std::vector<double> rc;  ///< physical reduced costs d_j
            std::vector<double> low;  ///< physical col lower bounds
            std::vector<double> upp;  ///< physical col upper bounds
            SparseRow cut;  ///< representative's built cut
          };
          std::optional<DsRepresentative> ds_rep;
          // Synthesized-cut ledger for the `screened` re-solve pass.
          struct DsSynthEntry
          {
            std::size_t result_idx;  ///< index into `results`
            std::size_t prep_idx;  ///< index into `prepared`
            double corr;  ///< intercept correction (for |corr| ranking)
          };
          std::vector<DsSynthEntry> ds_synth;
          // Sticky sharing gate: a row-touching aperture update (a
          // profile element or an AR-mode FlowLP receiving an aperture
          // value — rewrites row RHS / coefficients, breaking the
          // shared-dual precondition of identical (A, b, c))
          // permanently disables synthesis for the remainder of the
          // chunk; every later aperture exact-solves, matching the
          // plain chunked semantics.
          bool ds_sharing_allowed = true;
          int ds_n_delta_fallback = 0;
          int ds_n_screen_resolved = 0;

          // ── Aperture data application (extracted from the loop) ────
          //
          // Applies `prep`'s stochastic data onto the shared clone via
          // the `HasUpdateAperture` visitor.  Returns true when any
          // NON-column-bound LP write may have occurred: the profile
          // elements rewrite a row RHS or matrix coefficient, and an
          // AR-mode `FlowLP` (`Flow.inflow_model`) rewrites the AR
          // equality-row RHS (flow_lp.cpp `update_aperture`); a write
          // happens exactly when the element's value_fn yields a
          // value.  Only a plain (non-AR) `FlowLP` writes column
          // bounds exclusively.  The detection wrap is applied only in
          // dual-shared modes so every other mode's call chain is
          // byte-identical.
          //
          // `sys.collections()` is populated on the main thread BEFORE
          // chunk tasks are dispatched.  Read-only access from many
          // threads is safe; mutating it here would race.
          const auto apply_aperture_update =
              [&](const PreparedAperture& prep) -> bool
          {
            const auto& aperture = prep.aperture.get();
            const bool has_scen = prep.scenario_idx >= 0;
            const ScenarioLP* scen_ptr = has_scen
                ? &all_scenarios[static_cast<std::size_t>(prep.scenario_idx)]
                : nullptr;
            bool non_bound_write = false;

            const auto visitor = [&](auto& e) -> bool
            {
              using E = std::remove_cvref_t<decltype(e)>;
              if constexpr (HasUpdateAperture<E>) {
                for (const auto& stage : phase_lp.stages()) {
                  // Dependent-hydrology stage (PLP `FDesh = T`): the
                  // aperture re-draws only the flows marked
                  // `independent_hydrology`; every other Flow keeps the
                  // inflow the clone inherited from the scene's forward
                  // LP (no aperture of this chain ever wrote it).
                  if (keeps_scene_inflow(e, stage, dependent_hydrology)) {
                    continue;
                  }
                  // Row-touching updater: record whether it actually
                  // receives a value (dual-shared precondition guard).
                  // Every non-FlowLP updater is row-touching; FlowLP is
                  // row-touching exactly when it carries AR(1) rows for
                  // this (scenario, stage) — the AR hydrology enters
                  // through the AR-row RHS, which Lemma AP2's
                  // column-bound correction cannot price (ledger F12).
                  // Conservative for a mixed AR/legacy stage: blocks
                  // without AR rows still take the bound pin, but any
                  // delivered value trips the gate → exact solves.
                  const bool row_touching = [&]
                  {
                    if constexpr (std::same_as<E, FlowLP>) {
                      return e.has_ar_rows(base_scenario.uid(), stage.uid());
                    } else {
                      return true;
                    }
                  }();
                  const bool track_writes = ds_mode && row_touching;
                  // The concrete provider lambda goes straight to
                  // `update_aperture` (a template on the profile
                  // elements), so the per-block value lookup is a
                  // direct call instead of a `std::function` hop.
                  const auto update_with = [&](const auto& value_fn)
                  {
                    if (track_writes) {
                      [[maybe_unused]] const auto ok = e.update_aperture(
                          clone,
                          base_scenario,
                          [&value_fn, &non_bound_write](
                              StageUid st, BlockUid bl) -> std::optional<double>
                          {
                            auto v = value_fn(st, bl);
                            non_bound_write = non_bound_write || v.has_value();
                            return v;
                          },
                          stage);
                    } else {
                      [[maybe_unused]] const auto ok = e.update_aperture(
                          clone, base_scenario, value_fn, stage);
                    }
                  };
                  if (scen_ptr != nullptr) {
                    const auto& ap_scen = *scen_ptr;
                    update_with(
                        [&e, &ap_scen](StageUid st,
                                       BlockUid bl) -> std::optional<double>
                        { return e.aperture_value(ap_scen.uid(), st, bl); });
                  } else {
                    const ScenarioUid ap_uid_val =
                        make_uid<Scenario>(aperture.source_scenario);
                    update_with(
                        [&e, &aperture_cache, ap_uid_val](
                            StageUid st, BlockUid bl) -> std::optional<double>
                        {
                          return aperture_cache.lookup(
                              E::Element::class_name.full_name(),
                              e.id().second,
                              ap_uid_val,
                              st,
                              bl);
                        });
                  }
                }
              }
              return true;
            };
            visit_elements(sys.collections(), visitor);
            // Inflow-driven bound rules (`fmin_rule`, axis = inflow):
            // re-evaluated from the aperture inflow the FlowLP visit
            // just pinned on the clone, so the aperture LP's floors are
            // consistent with its own hydrology (a pure column-bound
            // delta, except a soft `fmin_fcost` waterway floor, which
            // rewrites a row RHS and trips the dual-shared gate).
            if (apply_inflow_bound_rules(
                    sys.collections(), clone, base_scenario, phase_lp))
            {
              non_bound_write = true;
            }
            return non_bound_write;
          };

          for (const auto& entry : chunk) {
            // Each chunk_view entry indexes into `prepared` at the
            // same offset of its own contiguous range.  Because
            // `partition_apertures` returns contiguous subspans of
            // `prepared_view`, address-distance gives us the original
            // index into `prepared`.
            const auto prep_idx =
                // cppcheck-suppress subtractPointers ; same array (subspan)
                static_cast<std::size_t>(&entry - prepared_view.data());
            const auto& prep = prepared[prep_idx];
            const auto& aperture = prep.aperture.get();
            const ApertureUid ap_uid = make_uid<Scenario>(aperture.uid);
            const double pf = aperture.probability_factor.value_or(1.0);
            if (pf <= 0.0 && !prep.probability.has_value()) {
              SPDLOG_WARN(
                  "SDDP Aperture [i{} s{} p{} a{}]: non-positive "
                  "probability_factor {:.6f}, using 1.0 as fallback",
                  gtopt::uid_of(iteration_index),
                  scene_uid_val,
                  phase_uid_val,
                  ap_uid,
                  pf);
            }
            const double weight = prep.weight();

            // Per-chunk UID memo hit.
            if (const auto it = std::ranges::find_if(
                    seen, [ap_uid](const auto& e) { return e.uid == ap_uid; });
                it != seen.end())
            {
              ApertureCutResult dup = results[it->idx];
              dup.weight = weight;  // use this instance's weight
              results.push_back(std::move(dup));
              continue;
            }

            const auto ap_start = std::chrono::steady_clock::now();

            // Always run the update (no is_base_scenario short-
            // circuit): in chunked mode the clone may carry the
            // previous aperture's bounds, so the base-scenario
            // aperture must re-overwrite to base values explicitly.
            // Per-element `update_aperture` overwrites its entries
            // (flow col bounds; AR-row RHS under `Flow.inflow_model`)
            // densely over its data coverage → full overwrite → no
            // snapshot/restore needed (same-coverage precondition,
            // see the chunk-task comment above).
            const bool non_bound_write = apply_aperture_update(prep);
            if (ds_mode && non_bound_write && ds_sharing_allowed) {
              ds_sharing_allowed = false;
              SPDLOG_INFO(
                  "SDDP Aperture [i{} s{} p{} a{}]: row-touching aperture "
                  "update (profile element or AR-mode flow) — dual-shared "
                  "synthesis disabled for this chunk, falling back to exact "
                  "solves",
                  gtopt::uid_of(iteration_index),
                  scene_uid_val,
                  phase_uid_val,
                  ap_uid);
            }

            // Configure solver log file for this aperture solve.
            const auto log_mode =
                aperture_opts.log_mode.value_or(SolverLogMode::nolog);
            if (log_mode == SolverLogMode::detailed && !log_directory.empty()) {
              clone.set_log_file((std::filesystem::path(log_directory)
                                  / as_label(clone.solver_name(),
                                             scene_uid_val,
                                             phase_uid_val,
                                             ap_uid))
                                     .string());
            }

            // lp_debug for apertures: dump the clone's LP (post-bound-
            // apply, pre-solve).  Caller applies the filter window.
            if (lp_debug_writer != nullptr && lp_debug_writer->is_active()) {
              const auto dbg_stem =
                  (std::filesystem::path(log_directory)
                   / std::format(sddp_file::debug_aperture_lp_fmt,
                                 scene_uid_val,
                                 phase_uid_val,
                                 ap_uid,
                                 iteration_index))
                      .string();
              std::ignore = lp_debug_writer->write(clone, dbg_stem);
            }

            // ── Dual-shared synthesis (no solve) ─────────────────────
            //
            // With a feasible representative resident, synthesize this
            // aperture's cut from the shared vertex duals: same slope,
            // intercept moved by the bound-delta correction (Lemma AP2,
            // `docs/formulation/sddp-cut-validity.md` §6).  On a dirty
            // delta (non-finite / ±sentinel — the helper returns
            // nullopt) fall through to the exact solve below.
            if (ds_mode && ds_rep.has_value() && ds_sharing_allowed) {
              const auto n_cols = ds_rep->rc.size();
              const auto low_view = clone.get_col_low();
              const auto upp_view = clone.get_col_upp();
              std::vector<double> ap_low;
              std::vector<double> ap_upp;
              ap_low.reserve(n_cols);
              ap_upp.reserve(n_cols);
              for (std::size_t j = 0; j < n_cols; ++j) {
                ap_low.push_back(low_view[j]);
                ap_upp.push_back(upp_view[j]);
              }
              const auto corr = dual_shared_bound_correction(
                  ds_rep->rc, ds_rep->low, ds_rep->upp, ap_low, ap_upp);
              if (corr.has_value()) {
                SparseRow cut = ds_rep->cut;
                cut.lowb += *corr;
                sddp_aperture_cut_tag.apply_to(cut);
                cut.variable_uid = phase_uid_val;
                cut.context = make_aperture_context(
                    scene_uid_val, phase_uid_val, ap_uid, total_cuts);
                if (spdlog::should_log(spdlog::level::trace)) {
                  SPDLOG_TRACE(
                      "SDDP Aperture [i{} s{} p{} a{}]: dual-shared cut "
                      "(corr={:.6g}) [thread {}]",
                      gtopt::uid_of(iteration_index),
                      scene_uid_val,
                      phase_uid_val,
                      ap_uid,
                      *corr,
                      std::hash<std::thread::id> {}(task_tid) % 10000);
                }
                results.push_back(ApertureCutResult {
                    .ap_uid = ap_uid,
                    .weight = weight,
                    .feasible = true,
                    .status = 0,
                    .cut = std::move(cut),
                });
                ds_synth.push_back({
                    .result_idx = results.size() - 1,
                    .prep_idx = prep_idx,
                    .corr = *corr,
                });
                // Memo: in-chunk duplicates copy THIS synthesized cut.
                // If the original is later screen-upgraded to an exact
                // cut, the duplicate keeps the shared version — both
                // are valid underestimators of the same Q_a, so mixing
                // them is sound (the duplicate is merely looser).
                seen.push_back({.uid = ap_uid, .idx = results.size() - 1});
                continue;
              }
              ++ds_n_delta_fallback;
              if (spdlog::should_log(spdlog::level::trace)) {
                SPDLOG_TRACE(
                    "SDDP Aperture [i{} s{} p{} a{}]: dual-shared delta "
                    "unusable (non-finite/sentinel), exact re-solve",
                    gtopt::uid_of(iteration_index),
                    scene_uid_val,
                    phase_uid_val,
                    ap_uid);
              }
            }

            // Solve.  Warm-starting is wired AND is the effective
            // default: `sddp_aperture_solve_mode()` resolves unset to
            // `warm` (planning_options_lp.hpp) — the within-chunk chain
            // above (dual simplex + advanced_basis + presolve OFF)
            // re-optimizes the resident basis in a few pivots, because
            // the `update_aperture` deltas (bounds / equality-row RHS)
            // preserve dual feasibility.  Under the default `basis_cross_mode =
            // full_cross` the chunk's FIRST aperture is additionally
            // dual-seeded from the forward-pass basis, so on
            // basis-capable backends (CPLEX/HiGHS) every aperture solve
            // is a warm dual re-solve.  plp2gtopt emits both settings
            // explicitly (`warm` + `full_cross`).  `cold` (barrier +
            // crossover per aperture) is the opt-out.
            //
            // Backend caveat (cuOpt ≥ 26.08, commit 52d3e0e9): the cuOpt
            // plugin has NO warm-start path at all — set_basis /
            // solution hints are documented no-ops and every resolve()
            // rebuilds cold — so `warm` mode silently degrades to cold
            // there.  Additionally `LPAlgo::barrier` maps to
            // CUOPT_METHOD_CONCURRENT (cuDSS barrier wedge on WSL2), so
            // the winning method may be PDLP, whose duals are ε-optimal
            // rather than vertex duals (crossover guarantees do not
            // apply; see the cut-validity ledger).  On such backends the
            // per-chunk clone saves only LP reconstruction, and skipping
            // re-solves entirely (Infanger–Morton dual cut sharing over
            // the bound deltas) is the remaining lever.
            //
            // Relax every integer column on the clone to continuous
            // before solving.  Benders / SDDP subproblem clones must
            // be convex LPs: cuts built from a MIP's dual / reduced
            // costs are not valid value-function supports for the
            // master.  Routed through the backend's bulk
            // `relax_all_integers()` (CPLEX `CPXchgprobtype`, HiGHS
            // `clearIntegrality`, Gurobi/OSI/MindOpt bulk attr setters)
            // so this is a single native call per clone, not a
            // per-column loop.  Idempotent on pure-LP problems and on
            // chunk-shared clones (cheap noop after the first
            // aperture).
            clone.relax_integers();

            // Cross-iteration seed (aperture_seed_basis) — applied to the
            // chunk's FIRST solve only, and crucially AFTER `relax_integers`
            // so a MILP→LP `CPXchgprobtype` cannot discard the copied basis
            // (and after `update_aperture`, since bound writes preserve a
            // basis but must not race the copy).  Installs the previous
            // iteration's first-aperture basis (reconciled to the current row
            // count — appended cut rows become basic slack) so this solve is a
            // dual warm start.  If `set_basis` is rejected (basis-less backend
            // / unbridgeable mismatch) the solve falls back to the cold anchor
            // and self-heals on capture below.
            bool seeded_first = false;
            const bool chain_start = first_solve_pending;
            if (first_solve_pending && effective_seed != nullptr
                && clone.set_basis(*effective_seed))
            {
              clone_has_basis = true;
              seeded_first = true;
            }

            // Warm-start when the clone holds a basis: the within-chunk chain
            // (`warm` mode), the cross-iteration seed just installed, or a
            // dual-shared fallback exact solve (bound/RHS deltas off the
            // representative's resident basis — same shape as `warm`).
            const bool use_warm = clone_has_basis
                && (aperture_solve_mode == ApertureSolveMode::warm
                    || seeded_first || ds_mode);
            // Cold anchor: the chunk's first (no-basis) solve under the
            // coordinated seed scheme uses barrier+crossover for a canonical
            // vertex; else the plain cold method (the .prm's, e.g. dual).
            const bool cold_anchor =
                !use_warm && capture_basis && first_solve_pending;
            first_solve_pending = false;
            const SolverOptions* solve_opts_ptr = &aperture_opts;
            if (use_warm) {
              solve_opts_ptr = &warm_opts;
            } else if (cold_anchor) {
              solve_opts_ptr = &cold_opts;
            }
            const SolverOptions& solve_opts = *solve_opts_ptr;
            // `cold` / `reduced_cost`: every aperture is an independent
            // solve.  A backend that re-optimizes off any valid resident
            // basis on its own (HiGHS skips presolve and restarts the
            // simplex from it) would otherwise chain the chunk's apertures
            // like `warm`.  The cut of an aperture then depends on which
            // aperture was solved before it (another dual vertex at a
            // degenerate trial state), so `aperture_dedup`, which removes
            // solves from the chain, changed the SDDP path under HiGHS.
            if (solved_on_clone
                && (aperture_solve_mode == ApertureSolveMode::cold
                    || aperture_solve_mode == ApertureSolveMode::reduced_cost))
            {
              clone.clear_basis();
              clone_has_basis = false;
            }
            solved_on_clone = true;
            note_aperture_solve(solve_opts.advanced_basis);
            if (chain_start) {
              note_aperture_chain_start(
                  effective_seed != nullptr, seeded_first, solve_opts);
              if (spdlog::should_log(spdlog::level::debug)) {
                std::string_view seed_state = "none";
                if (seeded_first) {
                  seed_state = "installed";
                } else if (effective_seed != nullptr) {
                  seed_state = "REJECTED";
                }
                SPDLOG_DEBUG(
                    "SDDP Aperture [i{} s{} p{} a{}]: chain start, seed {}, "
                    "{} solve, algorithm {}{}",
                    gtopt::uid_of(iteration_index),
                    scene_uid_val,
                    phase_uid_val,
                    ap_uid,
                    seed_state,
                    use_warm ? "warm" : "cold",
                    enum_name(solve_opts.algorithm),
                    solve_opts.force_barrier_crossover ? " (cold anchor)" : "");
              }
            }
            const auto solve_t0 = std::chrono::steady_clock::now();
            [[maybe_unused]] const auto solve_result =
                clone.resolve(solve_opts);
            auto solve_s = std::chrono::duration<double>(
                               std::chrono::steady_clock::now() - solve_t0)
                               .count();
            bool feasible = clone.is_optimal();
            bool retried_cold = false;

            // Abandoned-solve recovery.  A solve can end abandoned or
            // non-optimal (numerical trouble off the resident basis, a
            // backend abort) without proving anything about the aperture.
            // Dropping it as infeasible loses a valid cut, so retry ONCE.
            // A proven-infeasible result (status 2) and a timeout are
            // final: the first is the answer, and a retry of the second
            // would double the time budget.
            //
            // `aperture_rescue = none` (and no hooks): the legacy retry —
            // discard the resident basis (HiGHS would otherwise restart
            // from it, skipping presolve) and solve barrier + crossover.
            // `numerics`: presolve OFF (it disambiguates infeasible-or-
            // unbounded), the backend's robust mode (numerical emphasis,
            // aggressive scaling, Markowitz 0.9 on CPLEX; restored after
            // the solve) and the OTHER algorithm family, within
            // min(timeout - elapsed, timeout / 2).
            bool rescue_ran = false;
            bool rescued = false;
            const SolverOptions* last_opts = &solve_opts;
            SolverOptions retry_opts;
            if (!feasible) {
              const auto first_status = clone.get_status();
              const auto first_kind = classify_aperture_failure(
                  first_status, solve_s, aperture_timeout);
              const bool numerics_rescue = failure_hooks != nullptr
                  && failure_hooks->rescue == ApertureRescueMode::numerics;
              if (first_kind == ApertureFailureKind::abandoned
                  || first_kind == ApertureFailureKind::non_optimal)
              {
                clone.clear_basis();
                clone_has_basis = false;
                retry_opts = aperture_opts;
                retry_opts.advanced_basis = false;
                if (numerics_rescue) {
                  const bool was_barrier =
                      solve_opts.algorithm == LPAlgo::barrier;
                  retry_opts.algorithm =
                      was_barrier ? LPAlgo::dual : LPAlgo::barrier;
                  retry_opts.force_barrier_crossover = !was_barrier;
                  retry_opts.crossover = was_barrier ? retry_opts.crossover
                                                     : CrossoverMode::primal;
                  retry_opts.presolve = false;
                  if (aperture_timeout > 0.0) {
                    retry_opts.time_limit =
                        std::max(std::min(aperture_timeout - solve_s,
                                          aperture_timeout / 2.0),
                                 1.0);
                  }
                } else {
                  retry_opts.algorithm = LPAlgo::barrier;
                  retry_opts.crossover = CrossoverMode::primal;
                  retry_opts.force_barrier_crossover = true;
                  retry_opts.presolve = true;
                  if (aperture_timeout > 0.0) {
                    retry_opts.time_limit =
                        std::max(aperture_timeout - solve_s, 1.0);
                  }
                }
                const auto retry_t0 = std::chrono::steady_clock::now();
                [[maybe_unused]] const auto retry_result = numerics_rescue
                    ? clone.resolve_robust(retry_opts)
                    : clone.resolve(retry_opts);
                const auto retry_s =
                    std::chrono::duration<double>(
                        std::chrono::steady_clock::now() - retry_t0)
                        .count();
                solve_s += retry_s;
                feasible = clone.is_optimal();
                last_opts = &retry_opts;
                if (numerics_rescue) {
                  rescue_ran = true;
                  rescued = feasible;
                } else {
                  retried_cold = true;
                }
                GTOPT_LOG(
                    numerics_rescue && feasible ? spdlog::level::info
                                                : spdlog::level::debug,
                    "SDDP Aperture [i{} s{} p{} a{}]: {} solve status {} "
                    "after {:.2f}s, {} {} (status {}, {:.2f}s)",
                    gtopt::uid_of(iteration_index),
                    scene_uid_val,
                    phase_uid_val,
                    ap_uid,
                    use_warm ? "warm" : "cold",
                    first_status,
                    solve_s - retry_s,
                    numerics_rescue ? "numerics rescue" : "cold barrier retry",
                    feasible ? "recovered" : "failed",
                    clone.get_status(),
                    retry_s);
              }
            }
            last_solve_feasible = feasible;
            // Determinism trace, off unless
            // $GTOPT_SDDP_BACKWARD_TRACE is set.
            if (sddp_backward_trace_enabled()) {
              const auto post_basis = clone.get_basis();
              SPDLOG_INFO(
                  "BWDTRACE ap i{} s{} p{} a{} warm={} seeded={} seed={:016x} "
                  "rows={} rowb={:016x} colb={:016x} st={} obj={:016x} "
                  "basis={:016x}",
                  gtopt::uid_of(iteration_index),
                  scene_uid_val,
                  phase_uid_val,
                  ap_uid,
                  use_warm,
                  seeded_first,
                  effective_seed != nullptr ? trace_hash_basis(*effective_seed)
                                            : std::uint64_t {0},
                  clone.get_numrows(),
                  trace_hash_doubles(
                      clone.get_row_upp_raw(),
                      trace_hash_doubles(clone.get_row_low_raw())),
                  trace_hash_doubles(
                      clone.get_col_upp_raw(),
                      trace_hash_doubles(clone.get_col_low_raw())),
                  clone.get_status(),
                  feasible ? std::bit_cast<std::uint64_t>(clone.get_obj_value())
                           : std::uint64_t {0},
                  post_basis ? trace_hash_basis(*post_basis)
                             : std::uint64_t {0});
            }
            if (use_warm) {
              warm_solve_s += solve_s;
              ++n_warm_solves;
            } else {
              cold_solve_s += solve_s;
              ++n_cold_solves;
            }
            // A successful solve leaves an optimal basis resident on the
            // shared clone (barrier+crossover on the cold seed, simplex on
            // the warm re-solves), so the next aperture can warm-start.
            if (feasible) {
              clone_has_basis = true;
            }
            // Capture THIS cell's first-aperture basis (first chunk only)
            // for next iteration's seed.  Right after the first solve, before
            // `update_aperture` overwrites the bounds for the next aperture.
            // `(n_cold + n_warm) == 1` is the first ACTUAL solve in the chunk;
            // chunk 0's first entry can never be a duplicate-memo skip (the
            // memo is empty on entry), and `partition_apertures` keeps chunk 0
            // first in wettest→driest order, so this is the cell's
            // representative (wettest) aperture by construction.
            if (do_capture && feasible
                && (n_cold_solves + n_warm_solves) == 1) {
              captured_first_basis = clone.get_basis();
            }
            if (!feasible) {
              const auto status = clone.get_status();
              if (spdlog::should_log(spdlog::level::trace)) {
                const auto ap_s =
                    std::chrono::duration<double>(
                        std::chrono::steady_clock::now() - ap_start)
                        .count();
                SPDLOG_TRACE(
                    "SDDP Aperture [i{} s{} p{} a{}]: infeasible ({:.3f}s) "
                    "[thread {}]",
                    gtopt::uid_of(iteration_index),
                    scene_uid_val,
                    phase_uid_val,
                    ap_uid,
                    ap_s,
                    std::hash<std::thread::id> {}(task_tid) % 10000);
              }
              // a PROVEN-infeasible aperture (status 2; a
              // time-out or abandoned solve proves nothing) gets an
              // elastic feasibility cut built off this clone, which
              // still carries the aperture's data and the fixed trial
              // state.  `build_aperture_feasibility_cut` clones it, so
              // the shared chunk clone is left untouched for the next
              // aperture.
              std::optional<SparseRow> fcut;
              std::optional<ApertureFcutFailure> fcut_failure;
              ApertureFcutRelaxOut fcut_relax {};
              // Soft→hard switch: only apertures already dropped
              // `after_drops` times in this (scene, phase) get a cut.
              const bool want_fcut = feasibility_cuts != nullptr
                  && feasibility_cuts->is_hard(ap_uid)
                  && classify_aperture_failure(
                         status, solve_s, aperture_timeout)
                      == ApertureFailureKind::infeasible;
              if (want_fcut) {
                const std::span<const StateVarLink> fcut_links =
                    cut_links.empty()
                    ? std::span<const StateVarLink>(src_state.outgoing_links)
                    : cut_links;
                // `aperture_fcut_eps`: the cap counts the earlier proven
                // infeasibilities of this triple (changed cut or not);
                // past it the aperture is dropped as without the option
                // (`aperture_failure_value = elastic`: valued by its
                // elastic solve instead).  The margin's k is the
                // same-cut streak (builder).
                const int repeat = feasibility_cuts->repeat_count(ap_uid);
                const auto* last = feasibility_cuts->relax_enabled()
                    ? feasibility_cuts->last_cut(ap_uid)
                    : nullptr;
                if (feasibility_cuts->relax_enabled()
                    && repeat >= aperture_fcut_repeat_cap(
                           feasibility_cuts->relax_max_repeats,
                           fcut_links.size()))
                {
                  fcut_failure = ApertureFcutFailure::repeat_cap;
                } else {
                  auto built = try_build_aperture_feasibility_cut(
                      clone,
                      fcut_links,
                      feasibility_cuts->elastic_penalty,
                      aperture_opts,
                      cut_coeff_eps,
                      ApertureFcutRelax {
                          .eps = feasibility_cuts->relax_eps,
                          .previous = last != nullptr ? &last->cut : nullptr,
                          .previous_streak = last != nullptr ? last->streak : 0,
                          .same_tol = feasibility_cuts->relax_same_tol,
                          .energy_alpha =
                              feasibility_cuts->elastic_energy_alpha,
                          .base_cost = feasibility_cuts->elastic_base_cost,
                          .second_pass = feasibility_cuts->elastic_second_pass,
                          .alpha_col = src_alpha_col,
                          .value_floor = drop_cut_policy != nullptr
                              ? drop_cut_policy->lower_bound
                              : std::optional<double> {},
                      },
                      &fcut_relax);
                  if (built.has_value()) {
                    built->variable_uid = phase_uid_val;
                    built->context = make_aperture_context(
                        scene_uid_val, phase_uid_val, ap_uid, total_cuts);
                    fcut = std::move(*built);
                  } else {
                    fcut_failure = built.error();
                  }
                }
              }
              // Null feasibility cut (no state variation left for the
              // previous phase, the trial at the edge of its box): the
              // optimality cut of the SAME elastic solve (value +
              // fixing-row duals, no second solve) replaces it, and the
              // aperture counts as FEASIBLE — valued at its elastic cost,
              // at its own full probability like a solved aperture: no
              // `wettest` mass transfer, not a drop, not an infeasibility
              // for the drop tracker / soft→hard counters.
              if (fcut_relax.null_value_cut.has_value()) {
                results.push_back(sddp_aperture_null_fcut_result(
                    std::move(*fcut_relax.null_value_cut),
                    ApertureContext {
                        scene_uid_val, phase_uid_val, ap_uid, total_cuts},
                    iteration_index,
                    ApertureCutResult {
                        .ap_uid = ap_uid,
                        .weight = weight,
                        .solve_s = solve_s,
                        .retried_cold = retried_cold,
                    }));
                seen.push_back({.uid = ap_uid, .idx = results.size() - 1});
                continue;
              }
              // `aperture_failure_value = elastic`: a failed aperture
              // left without a feasibility cut — proven infeasible past
              // the repeat cap or with an unbuildable cut, in the soft
              // window, or timed out / abandoned / non-optimal — is
              // valued by its elastic relaxation (kept at full
              // probability).  The elastic LP is a relaxation of the
              // aperture LP whatever made the solve fail, so its value
              // and duals are a valid cut whenever it solves.  An
              // aperture that got a feasibility cut is NOT valued (no
              // double cut, its weight goes to the fcut share).
              std::optional<SparseRow> elastic_value_cut;
              if (drop_cut_policy != nullptr
                  && drop_cut_policy->failure_value
                      == ApertureFailureValue::elastic
                  && !fcut.has_value())
              {
                const std::span<const StateVarLink> value_links =
                    cut_links.empty()
                    ? std::span<const StateVarLink>(src_state.outgoing_links)
                    : cut_links;
                elastic_value_cut = build_aperture_elastic_value_cut(
                    clone,
                    value_links,
                    src_alpha_col,
                    drop_cut_policy->elastic_value_penalty,
                    aperture_opts,
                    cut_coeff_eps,
                    drop_cut_policy->elastic_energy_alpha,
                    drop_cut_policy->elastic_base_cost,
                    drop_cut_policy->elastic_second_pass);
                if (elastic_value_cut.has_value()) {
                  sddp_aperture_cut_tag.apply_to(*elastic_value_cut);
                  elastic_value_cut->variable_uid = phase_uid_val;
                  elastic_value_cut->context = make_aperture_context(
                      scene_uid_val, phase_uid_val, ap_uid, total_cuts);
                }
              }
              // The failure kind is decided here, where the rescue is
              // known (its time is in solve_s: re-classifying the total
              // later could mistake a slow rescue for a time-out).
              std::string_view failure_kind;
              switch (classify_aperture_failure(
                  rescue_ran ? clone.get_status() : status,
                  rescue_ran ? 0.0 : solve_s,
                  aperture_timeout))
              {
                case ApertureFailureKind::infeasible:
                  failure_kind = (want_fcut && !fcut.has_value())
                      ? std::string_view {"infeasible_no_fcut"}
                      : std::string_view {"infeasible"};
                  break;
                case ApertureFailureKind::timed_out:
                  failure_kind = "timed_out";
                  break;
                case ApertureFailureKind::abandoned:
                  failure_kind =
                      rescue_ran ? "abandoned_after_rescue" : "abandoned";
                  break;
                case ApertureFailureKind::non_optimal:
                  failure_kind =
                      rescue_ran ? "non_optimal_after_rescue" : "non_optimal";
                  break;
              }
              if (failure_hooks != nullptr && failure_hooks->on_failure) {
                const std::span<const StateVarLink> hook_links =
                    cut_links.empty()
                    ? std::span<const StateVarLink>(src_state.outgoing_links)
                    : cut_links;
                failure_hooks->on_failure(
                    clone,
                    ApertureFailureEvent {
                        .aperture_uid = ap_uid,
                        .kind = failure_kind,
                        .no_valid_cut = failure_kind != "infeasible",
                        .status = status,
                        .solve_s = solve_s,
                        .limit_s = aperture_timeout,
                        .fcut_failure = fcut_failure,
                        .solver_options = last_opts,
                    },
                    hook_links);
              }
              results.push_back(ApertureCutResult {
                  .ap_uid = ap_uid,
                  .weight = weight,
                  .feasible = false,
                  .status = status,
                  .solve_s = solve_s,
                  .retried_cold = retried_cold,
                  .failure_kind = failure_kind,
                  .fcut_attempted = want_fcut,
                  .fcut = std::move(fcut),
                  .fcut_failure = fcut_failure,
                  .fcut_margin = fcut_relax.margin,
                  .fcut_base = std::move(fcut_relax.base),
                  .fcut_streak = fcut_relax.streak,
                  .elastic_value_cut = std::move(elastic_value_cut),
              });
              // Memo: future duplicates inside the chunk inherit the
              // infeasible status (and don't pay the resolve cost).
              seen.push_back({.uid = ap_uid, .idx = results.size() - 1});
              continue;
            }

            // Aperture-system path passes hybrid `cut_links` whose
            // `dependent_col` indexes this aperture `clone`; the regular
            // path uses the forward source phase's outgoing links.
            const std::span<const StateVarLink> links_for_cut =
                cut_links.empty()
                ? std::span<const StateVarLink>(src_state.outgoing_links)
                : cut_links;
            auto cut = build_benders_cut_physical(src_alpha_col,
                                                  links_for_cut,
                                                  clone,
                                                  clone.get_obj_value(),
                                                  cut_coeff_eps);
            sddp_aperture_cut_tag.apply_to(cut);
            cut.variable_uid = phase_uid_val;
            cut.context = make_aperture_context(
                scene_uid_val, phase_uid_val, ap_uid, total_cuts);

            // Dual-shared representative snapshot: the first feasible
            // exact solve anchors the shared dual point.  Captured
            // BEFORE the next aperture's `update_aperture` rewrites the
            // clone bounds — rc/low/upp are the state AT this optimum.
            if (ds_mode && !ds_rep.has_value()) {
              const auto n_cols = static_cast<std::size_t>(clone.get_numcols());
              const auto rc_view = clone.get_col_cost();
              const auto low_view = clone.get_col_low();
              const auto upp_view = clone.get_col_upp();
              DsRepresentative rep;
              rep.rc.reserve(n_cols);
              rep.low.reserve(n_cols);
              rep.upp.reserve(n_cols);
              for (std::size_t j = 0; j < n_cols; ++j) {
                rep.rc.push_back(rc_view[j]);
                rep.low.push_back(low_view[j]);
                rep.upp.push_back(upp_view[j]);
              }
              rep.cut = cut;  // copy — `cut` is moved into `results` below
              ds_rep = std::move(rep);
            }

            if (spdlog::should_log(spdlog::level::trace)) {
              const auto ap_s = std::chrono::duration<double>(
                                    std::chrono::steady_clock::now() - ap_start)
                                    .count();
              SPDLOG_TRACE(
                  "SDDP Aperture [i{} s{} p{} a{}]: solved ({:.3f}s) "
                  "[thread {}]",
                  gtopt::uid_of(iteration_index),
                  scene_uid_val,
                  phase_uid_val,
                  ap_uid,
                  ap_s,
                  std::hash<std::thread::id> {}(task_tid) % 10000);
            }

            results.push_back(ApertureCutResult {
                .ap_uid = ap_uid,
                .weight = weight,
                .feasible = true,
                .status = 0,
                .retried_cold = retried_cold,
                .rescued = rescued,
                .cut = std::move(cut),
            });
            seen.push_back({.uid = ap_uid, .idx = results.size() - 1});
          }

          // ── Screened re-solve pass (mode `screened` only) ───────────
          //
          // Rank the synthesized cuts by |intercept correction| — the
          // apertures whose shared support moved furthest from the
          // representative are where the synthesized cut is loosest —
          // and re-solve the top `aperture_screen_count` exactly on the
          // resident basis (bound/RHS deltas, warm dual simplex),
          // replacing their synthesized cuts with exact ones.  In-chunk
          // duplicates that copied a synthesized cut BEFORE this pass
          // deliberately keep the shared version (see the memo comment
          // above — both cuts underestimate the same Q_a).
          if (aperture_solve_mode == ApertureSolveMode::screened
              && aperture_screen_count > 0 && !ds_synth.empty())
          {
            const auto n_screen =
                std::min(ds_synth.size(),
                         static_cast<std::size_t>(aperture_screen_count));
            std::ranges::partial_sort(
                ds_synth,
                ds_synth.begin() + static_cast<std::ptrdiff_t>(n_screen),
                std::ranges::greater {},
                [](const DsSynthEntry& e) { return std::abs(e.corr); });
            const std::span<const StateVarLink> links_for_cut =
                cut_links.empty()
                ? std::span<const StateVarLink>(src_state.outgoing_links)
                : cut_links;
            for (std::size_t i = 0; i < n_screen; ++i) {
              const auto& sel = ds_synth[i];
              auto& target = results[sel.result_idx];
              // Re-apply this aperture's bounds (the clone currently
              // carries the LAST processed aperture's bounds).
              (void)apply_aperture_update(prepared[sel.prep_idx]);
              clone.relax_integers();  // idempotent on the shared clone
              const SolverOptions& re_opts =
                  clone_has_basis ? warm_opts : aperture_opts;
              const auto solve_t0 = std::chrono::steady_clock::now();
              [[maybe_unused]] const auto solve_result = clone.resolve(re_opts);
              warm_solve_s += std::chrono::duration<double>(
                                  std::chrono::steady_clock::now() - solve_t0)
                                  .count();
              ++n_warm_solves;
              if (!clone.is_optimal()) {
                // Exact re-solve failed (e.g. this aperture's LP is
                // primal-infeasible: Q_a = +∞).  The synthesized cut
                // stays — any finite cut underestimates +∞, and for
                // feasible-but-unsolved cases weak duality still holds.
                SPDLOG_DEBUG(
                    "SDDP Aperture [i{} s{} p{} a{}]: screened re-solve "
                    "not optimal (status {}), keeping dual-shared cut",
                    gtopt::uid_of(iteration_index),
                    scene_uid_val,
                    phase_uid_val,
                    target.ap_uid,
                    clone.get_status());
                continue;
              }
              auto exact_cut = build_benders_cut_physical(src_alpha_col,
                                                          links_for_cut,
                                                          clone,
                                                          clone.get_obj_value(),
                                                          cut_coeff_eps);
              sddp_aperture_cut_tag.apply_to(exact_cut);
              exact_cut.variable_uid = phase_uid_val;
              exact_cut.context = make_aperture_context(
                  scene_uid_val, phase_uid_val, target.ap_uid, total_cuts);
              target.cut = std::move(exact_cut);
              ++ds_n_screen_resolved;
            }
          }

          // ── Dual-shared timing/coverage summary ─────────────────────
          if (ds_mode && !ds_synth.empty()
              && spdlog::should_log(spdlog::level::debug))
          {
            SPDLOG_DEBUG(
                "SDDP Aperture dual-shared [s{} p{}]: {} exact solve(s) "
                "({} cold + {} warm), {} synthesized, {} delta fallback(s), "
                "{} screened re-solve(s)",
                scene_uid_val,
                phase_uid_val,
                n_cold_solves + n_warm_solves,
                n_cold_solves,
                n_warm_solves,
                ds_synth.size(),
                ds_n_delta_fallback,
                ds_n_screen_resolved);
          }

          // Gate explicitly so we don't materialise the chunk elapsed
          // time / std::format args on the common no-trace path.
          if (spdlog::should_log(spdlog::level::trace)) {
            const auto chunk_s =
                std::chrono::duration<double>(std::chrono::steady_clock::now()
                                              - chunk_start)
                    .count();
            SPDLOG_TRACE(
                "SDDP Aperture [i{} s{} p{}]: chunk of {} done ({:.3f}s) "
                "[thread {}]",
                gtopt::uid_of(iteration_index),
                scene_uid_val,
                phase_uid_val,
                chunk.size(),
                chunk_s,
                std::hash<std::thread::id> {}(task_tid) % 10000);
          }

          // ── Warm-start timing summary (opt-in path only) ────────────
          // Reports the cold-seed vs warm-resolve cost so the speedup is
          // measurable from the logs without a profiler.
          if (aperture_solve_mode == ApertureSolveMode::warm
              && n_warm_solves > 0 && spdlog::should_log(spdlog::level::debug))
          {
            const double cold_avg_ms =
                n_cold_solves > 0 ? (cold_solve_s / n_cold_solves) * 1e3 : 0.0;
            const double warm_avg_ms = (warm_solve_s / n_warm_solves) * 1e3;
            SPDLOG_DEBUG(
                "SDDP Aperture warm-start [s{} p{}]: {} cold {:.1f}ms/avg "
                "+ {} warm {:.1f}ms/avg (warm/cold={:.2f})",
                scene_uid_val,
                phase_uid_val,
                n_cold_solves,
                cold_avg_ms,
                n_warm_solves,
                warm_avg_ms,
                cold_avg_ms > 0.0 ? warm_avg_ms / cold_avg_ms : 0.0);
          }

          // Persist the chain's last optimal basis (first chunk only) as
          // the next forward solve's seed.  The resident basis here already
          // prices this iteration's cuts on α, unlike the cell's previous
          // forward basis.
          if (do_capture_last && last_solve_feasible) {
            captured_last_basis = clone.get_basis();
          }

          return results;
        }));
  }

  // ── Collect results ─────────────────────────────────────────────────

  std::vector<SparseRow> aperture_cuts;
  std::vector<double> aperture_weights;
  double total_weight = 0.0;
  int n_infeasible = 0;
  int n_timed_out = 0;
  // No-source apertures (pre-filter) start the dropped mass.
  double dropped_weight = skipped_weight;
  int n_solved = 0;  // aperture results collected (feasible + dropped)
  int n_retried = 0;  // abandoned / non-optimal solves retried cold
  int n_recovered = 0;  // ... of which the cold retry reached an optimum
  int n_rescued = 0;  // `aperture_rescue = numerics` rescues that solved
  int n_abandoned = 0;  // dropped abandoned (incl. after the rescue)
  int n_non_optimal = 0;  // dropped non-optimal (incl. after the rescue)
  int n_dropped_infeasible = 0;  // dropped proven infeasible
  std::vector<ApertureDrop> dropped_apertures;
  // Distinct apertures whose feasibility cut was already collected (an
  // in-chunk duplicate copies its original's result, cut included).
  std::vector<ApertureUid> fcut_seen;
  // Apertures whose feasibility cut was built (not dropped).
  std::vector<ApertureUid> fcut_cut_uids;
  // Probability of the infeasible apertures whose feasibility cut was
  // built (not "dropped"; failed mass of `aperture_fcut_cell_cut`).
  double fcut_weight = 0.0;

  // `aperture_failure_value = wettest`: failures are valued after every
  // chunk joined (the full feasible set — hence every transfer target —
  // is known only then).
  const bool fill_wettest = drop_cut_policy != nullptr
      && drop_cut_policy->failure_value == ApertureFailureValue::wettest;
  std::vector<ApertureCutResult> deferred_failures;
  // Wetness rank (position in the phase's wettest → driest
  // `Phase.apertures`, NOT in the solve order of `phase_apertures`),
  // `aperture_cuts` index and uid of every aperture that solved optimal
  // with a cut.
  std::vector<std::size_t> feasible_positions;
  std::vector<SddpApertureFeasible> feasible_entries;

  // A failed aperture (proven infeasible, timed out, abandoned,
  // non-optimal) enters the cell here.  @p transfer_target (only under
  // `aperture_failure_value = wettest`, set by the caller after every
  // chunk joined) is the `aperture_cuts` / `aperture_weights` index of
  // the nearest feasible aperture on the WET side of the ordered
  // wetness list (`next_wetter_feasible_aperture_target`): the failure's whole
  // probability is ADDED to that entry's weight — no new row —, so the
  // cell keeps its full mass.
  std::vector<ApertureUid> mass_transferred_uids;
  const auto handle_failed_aperture =
      [&](ApertureCutResult& result, std::optional<std::size_t> transfer_target)
  {
    // `wettest`: move the failure's probability onto the target cut's
    // weight, a single time per distinct aperture uid — a memo-hit
    // duplicate of an already-transferred uid carries no new mass for
    // the cell's cut (its listing shares the original's transfer).
    const auto already_transferred = [&]
    { return std::ranges::contains(mass_transferred_uids, result.ap_uid); };
    const auto transfer_mass = [&] -> bool
    {
      if (!transfer_target.has_value() || already_transferred()) {
        return false;
      }
      mass_transferred_uids.push_back(result.ap_uid);
      aperture_weights[*transfer_target] += result.weight;
      total_weight += result.weight;
      if (drop_cut_policy != nullptr) {
        ++drop_cut_policy->n_valued_wettest;
      }
      return true;
    };
    // an infeasible aperture whose feasibility cut was
    // built is NOT dropped — the cut carries its signal to phase
    // s-1.  Duplicates of an aperture already cut are skipped.
    if (feasibility_cuts != nullptr
        && std::ranges::contains(fcut_cut_uids, result.ap_uid))
    {
      if (already_transferred()) {
        // memo-hit duplicate: its uid's mass moved with the original
        return;
      }
      if (transfer_mass()) {
        dropped_apertures.push_back(ApertureDrop {
            .aperture_uid = result.ap_uid,
            .infeasible = true,
            .feasibility_cut = true,
            .valued_wettest = true,
        });
      } else {
        fcut_weight += result.weight;
      }
      return;
    }
    bool fcut_fallback = false;
    if (feasibility_cuts != nullptr && result.fcut_attempted
        && !std::ranges::contains(fcut_seen, result.ap_uid))
    {
      fcut_seen.push_back(result.ap_uid);
      // `aperture_fcut_eps`: the un-margined row (cut or rejected
      // as degenerate) is this triple's next `previous`.
      if (drop_tracker != nullptr && result.fcut_base.has_value()) {
        drop_tracker->record_last_fcut(scene_uid_val,
                                       phase_uid_val,
                                       result.ap_uid,
                                       ApertureLastFcut {
                                           .cut = std::move(*result.fcut_base),
                                           .streak = result.fcut_streak,
                                       });
      }
      if (result.fcut.has_value()) {
        fcut_cut_uids.push_back(result.ap_uid);
        feasibility_cuts->cuts.push_back({
            .aperture_uid = result.ap_uid,
            .cut = std::move(*result.fcut),
            .margin = result.fcut_margin,
        });
        dropped_apertures.push_back(ApertureDrop {
            .aperture_uid = result.ap_uid,
            .infeasible = true,
            .feasibility_cut = true,
            .fcut_relaxed = result.fcut_margin > 0.0,
            .valued_wettest = transfer_target.has_value(),
        });
        // `wettest`: the feasibility cut carries the infeasibility and
        // the failure's probability moves onto the target cut's weight;
        // with no target the aperture keeps its mass at the floor of
        // `aperture_fcut_cell_cut`, as before.
        if (!transfer_mass()) {
          fcut_weight += result.weight;
        }
        return;
      }
      ++feasibility_cuts->n_unusable;
      fcut_fallback = true;
      const bool values_failures =
          drop_cut_policy != nullptr && drop_cut_policy->values_failures();
      SPDLOG_WARN(
          "SDDP Aperture [i{} s{} p{} a{}]: infeasible and no "
          "feasibility cut could be built ({}); falling back to "
          "{} for this aperture ({}scene {}, phase {}, aperture {})",
          gtopt::uid_of(iteration_index),
          scene_uid_val,
          phase_uid_val,
          result.ap_uid,
          to_string(result.fcut_failure.value_or(
              ApertureFcutFailure::elastic_not_optimal)),
          values_failures ? std::string_view {"its "
                                              "aperture_failure_value "
                                              "cut, else drop"}
                          : std::string_view {"drop"},
          values_failures ? std::string_view {}
                          : std::string_view {"expected cut per "
                                              "aperture_drop_weighting; "},
          scene_uid_val,
          phase_uid_val,
          result.ap_uid);
    }
    // `aperture_failure_value`: a failed aperture with a valid value
    // cut (elastic solve, else its last cut) keeps its probability
    // and is not dropped.
    if (transfer_target.has_value()) {
      // `wettest`: the failure's probability moved onto the target
      // cut's weight (one INFO line per cell, written by the caller).
      if (transfer_mass()) {
        dropped_apertures.push_back(ApertureDrop {
            .aperture_uid = result.ap_uid,
            .infeasible = result.failure_kind.starts_with("infeasible")
                || (result.failure_kind.empty() && result.status == 2),
            .fcut_fallback = fcut_fallback,
            .relax_capped = fcut_fallback
                && result.fcut_failure == ApertureFcutFailure::repeat_cap,
            .valued_wettest = true,
        });
      }
      return;
    }
    if (sddp_aperture_may_value(drop_cut_policy, result)) {
      std::optional<SparseRow> valued;
      std::string_view source;
      if (result.elastic_value_cut.has_value()) {
        valued = std::move(*result.elastic_value_cut);
        source = "elastic";
        ++drop_cut_policy->n_valued_elastic;
      } else if (const auto* stale = drop_cut_policy->stale_cut(result.ap_uid);
                 stale != nullptr)
      {
        valued = *stale;
        valued->context = make_aperture_context(
            scene_uid_val, phase_uid_val, result.ap_uid, total_cuts);
        source = "stale";
        ++drop_cut_policy->n_valued_stale;
      }
      if (valued.has_value()) {
        const bool proven_infeasible =
            result.failure_kind.starts_with("infeasible")
            || (result.failure_kind.empty() && result.status == 2);
        SPDLOG_INFO(
            "SDDP Aperture [i{} s{} p{} a{}]: failed ({}) and valued "
            "by its {} cut at full probability "
            "(aperture_failure_value)",
            gtopt::uid_of(iteration_index),
            scene_uid_val,
            phase_uid_val,
            result.ap_uid,
            result.failure_kind.empty() ? std::string_view {"failed"}
                                        : result.failure_kind,
            source);
        aperture_cuts.push_back(std::move(*valued));
        aperture_weights.push_back(result.weight);
        total_weight += result.weight;
        dropped_apertures.push_back(ApertureDrop {
            .aperture_uid = result.ap_uid,
            .infeasible = proven_infeasible,
            .fcut_fallback = fcut_fallback,
            .relax_capped = fcut_fallback
                && result.fcut_failure == ApertureFcutFailure::repeat_cap,
            .valued_elastic = source == "elastic",
            .valued_stale = source == "stale",
        });
        return;
      }
    }
    ++n_infeasible;
    dropped_weight += result.weight;
    // The chunk task decided the kind (it knows whether a rescue
    // ran); results without one (tests, memo copies) classify here.
    const auto kind = [&]
    {
      const std::string_view fk = result.failure_kind;
      if (fk.empty()) {
        return classify_aperture_failure(
            result.status, result.solve_s, aperture_timeout);
      }
      if (fk == "timed_out") {
        return ApertureFailureKind::timed_out;
      }
      if (fk.starts_with("abandoned")) {
        return ApertureFailureKind::abandoned;
      }
      if (fk.starts_with("non_optimal")) {
        return ApertureFailureKind::non_optimal;
      }
      return ApertureFailureKind::infeasible;
    }();
    n_abandoned += kind == ApertureFailureKind::abandoned ? 1 : 0;
    n_non_optimal += kind == ApertureFailureKind::non_optimal ? 1 : 0;
    n_dropped_infeasible += kind == ApertureFailureKind::infeasible ? 1 : 0;
    dropped_apertures.push_back(ApertureDrop {
        .aperture_uid = result.ap_uid,
        .infeasible = kind == ApertureFailureKind::infeasible,
        .fcut_fallback = fcut_fallback,
        .relax_capped = fcut_fallback
            && result.fcut_failure == ApertureFcutFailure::repeat_cap,
    });
    if (kind == ApertureFailureKind::timed_out) {
      ++n_timed_out;
      SPDLOG_WARN(
          "SDDP Aperture [i{} s{} p{} a{}]: timed out ({:.1f}s, "
          "limit {:.1f}s, status {}), treating as infeasible",
          gtopt::uid_of(iteration_index),
          scene_uid_val,
          phase_uid_val,
          result.ap_uid,
          result.solve_s,
          aperture_timeout,
          result.status);
    } else if (kind == ApertureFailureKind::abandoned) {
      SPDLOG_WARN(
          "SDDP Aperture [i{} s{} p{} a{}]: solve abandoned after "
          "{:.1f}s (status {}: iteration/objective limit or numerical "
          "abort, not the {:.1f}s timeout), treating as infeasible",
          gtopt::uid_of(iteration_index),
          scene_uid_val,
          phase_uid_val,
          result.ap_uid,
          result.solve_s,
          result.status,
          aperture_timeout);
    } else if (kind == ApertureFailureKind::non_optimal) {
      SPDLOG_WARN(
          "SDDP Aperture [i{} s{} p{} a{}]: non-optimal after {:.1f}s "
          "(status {}: neither optimal nor proven infeasible, e.g. "
          "infeasible-or-unbounded or unscaled infeasibilities), "
          "treating as infeasible",
          gtopt::uid_of(iteration_index),
          scene_uid_val,
          phase_uid_val,
          result.ap_uid,
          result.solve_s,
          result.status);
    } else if (spdlog::should_log(spdlog::level::trace)) {
      SPDLOG_TRACE(
          "SDDP Aperture [i{} s{} p{} a{}]: infeasible (status {}), "
          "skipping",
          gtopt::uid_of(iteration_index),
          scene_uid_val,
          phase_uid_val,
          result.ap_uid,
          result.status);
    }
  };

  // Each future yields a chunk's worth of per-aperture results
  // (1..K elements depending on chunk_size).  Flatten as we collect.
  {
    // Release this task's worker slot for the duration of the blocking
    // chunk-future wait.  Without this, the master backward task holds
    // a slot while parked on `fut.get()`, the pool's CPU/thread gate
    // counts it as "active", and once the gate threshold trips the
    // pool wedges (every cell task waiting on chunk futures, no chunk
    // worker dispatched).  No-op when `pool_for_slot_release == nullptr`.
    const auto slot_guard = (pool_for_slot_release != nullptr)
        ? pool_for_slot_release->release_slot_while_blocking()
        : SDDPWorkPool::SlotReleaseGuard {nullptr};

    for (auto& fut : futures) {
      auto chunk_results = fut.get();
      for (auto& result : chunk_results) {
        ++n_solved;
        if (result.retried_cold) {
          ++n_retried;
          n_recovered += result.feasible ? 1 : 0;
        }
        n_rescued += result.rescued ? 1 : 0;
        if (!result.feasible) {
          // `wettest`: the transfer target is known only once every
          // chunk joined.
          if (fill_wettest) {
            deferred_failures.push_back(std::move(result));
          } else {
            handle_failed_aperture(result, std::nullopt);
          }
          continue;
        }

        if (result.cut.has_value()) {
          // `aperture_failure_value`: the stale value of a later failure.
          if (drop_tracker != nullptr && drop_cut_policy != nullptr
              && drop_cut_policy->values_failures())
          {
            drop_tracker->record_last_value_cut(
                scene_uid_val, phase_uid_val, result.ap_uid, *result.cut);
          }
          if (fill_wettest) {
            feasible_positions.push_back(aperture_wetness_position(
                drop_cut_policy->wetness_order, aperture_defs, result.ap_uid));
            feasible_entries.push_back({
                .cut_index = aperture_cuts.size(),
                .uid = result.ap_uid,
            });
          }
          aperture_cuts.push_back(std::move(*result.cut));
          aperture_weights.push_back(result.weight);
          total_weight += result.weight;
        }
      }
    }
  }

  // ── `aperture_failure_value = wettest` ──────────────────────────────
  // Every PROVEN-infeasible failure k of the cell transfers its whole
  // probability p_k to the nearest feasible aperture on the WET side of
  // the ordered wetness list (the first feasible one above k in the
  // wettest → driest `Phase.apertures` order): the target cut's weight
  // absorbs p_k, no new row is pushed and the cell keeps its full mass
  // (several failures may collapse into one target).  Valid
  // under-estimator: with t wetter than k, c_t(x) ≤ Q_t(x) ≤ Q_k(x)
  // (the cost-to-go is non-increasing in the inflow) — and tighter than
  // the 1.4.0 wet fill, which used the cut of the WETTEST feasible
  // aperture for every failure.  The infeasibility itself is carried by
  // the feasibility cut.  When no feasible aperture is wetter than k:
  // stale, then drop_weighting (an aperture with a feasibility cut keeps
  // its mass at the floor of `aperture_fcut_cell_cut`, as before).
  if (!deferred_failures.empty()) {
    sddp_aperture_fill_wettest(deferred_failures,
                               drop_cut_policy->wetness_order,
                               aperture_defs,
                               feasible_positions,
                               feasible_entries,
                               iteration_index,
                               scene_uid_val,
                               phase_uid_val,
                               handle_failed_aperture);
  }

  // Persist this iteration's first-aperture basis for next iteration's seed.
  // Every chunk future has joined above, so the capturing write (first chunk's
  // worker) happens-before this read — no extra synchronisation needed.
  if (captured_basis_out != nullptr && captured_first_basis.has_value()) {
    *captured_basis_out = std::move(*captured_first_basis);
  }
  if (last_basis_out != nullptr && captured_last_basis.has_value()) {
    *last_basis_out = std::move(*captured_last_basis);
  }

  // Log summary — ONE line per (iter, scene, phase) at INFO so it
  // pairs symmetrically with the forward-pass per-phase line.
  // Together they form the canonical "one line per (scene, phase)"
  // backward visibility under the default aperture-enabled path:
  // forward emits its opex line, aperture emits this feasibility
  // line.  Removing this line removes per-phase backward visibility
  // entirely (the in-phase no-aperture `cut z=` line only fires
  // when apertures are explicitly disabled).
  //
  // Argument-formatting cost is paid only when the runtime log
  // level admits INFO: `sddp_log(...)` returns a lightweight
  // `SDDPLogTag` aggregate (string_view + uids, no alloc) and the
  // formatter that materialises the string is invoked by spdlog /
  // std::format AFTER the level filter.
  // `n_total` = apertures listed for the cell (distinct uids); those
  // `aperture_dedup` merged into an identical one are reported apart, so
  // "1/18 feasible" does not read as 17 lost.
  const auto n_total = effective_apertures.size();
  const auto n_merged = n_total
      - std::min(n_total,
                 prepared.size() + static_cast<std::size_t>(n_skipped));
  const auto n_feasible = aperture_cuts.size();
  const auto phase_elapsed = std::chrono::duration<double>(
                                 std::chrono::steady_clock::now() - phase_start)
                                 .count();
  SPDLOG_INFO(
      "{}: {}/{} feasible, {} infeasible, {} skipped, {} merged ({:.3f}s) "
      "[thread {}]",
      sddp_log("Aperture",
               gtopt::uid_of(iteration_index),
               scene_uid_val,
               phase_uid_val),
      n_feasible,
      n_total,
      n_infeasible,
      n_skipped,
      n_merged,
      phase_elapsed,
      std::hash<std::thread::id> {}(caller_tid) % 10000);

  // Abandoned solves retried cold: visible only when one happened.
  if (n_retried > 0) {
    SPDLOG_INFO(
        "{}: {} abandoned/non-optimal aperture solve(s) retried cold, {} "
        "recovered, {} still dropped",
        sddp_log("Aperture",
                 gtopt::uid_of(iteration_index),
                 scene_uid_val,
                 phase_uid_val),
        n_retried,
        n_recovered,
        n_retried - n_recovered);
  }

  // Dropped apertures change the expected cut: the remaining weights are
  // renormalised below, so make every drop visible at WARNING level with
  // the share of aperture weight that was lost.
  //
  // Cross-iteration bookkeeping (issue #551): the tracker escalates ONE
  // "persistent aperture infeasibility" warning per (scene, phase,
  // aperture) once it has been dropped in `warn_after` consecutive
  // iterations, and the per-cell message below is demoted to DEBUG once
  // every aperture it reports is already known-persistent, so a model
  // without relatively complete recourse does not flood the log with the
  // same drop every iteration.
  const ApertureDropRecord drop_record =
      sddp_aperture_record_drops(drop_tracker,
                                 feasibility_cuts,
                                 iteration_index,
                                 scene_uid_val,
                                 phase_uid_val,
                                 n_solved,
                                 dropped_apertures);

  sddp_aperture_add_failure_stats(failure_hooks,
                                  SddpApertureFailureCounts {
                                      .rescued = n_rescued,
                                      .timed_out = n_timed_out,
                                      .abandoned = n_abandoned,
                                      .non_optimal = n_non_optimal,
                                      .infeasible = n_dropped_infeasible,
                                  });
  if (n_rescued > 0) {
    SPDLOG_INFO(
        "{}: {} abandoned/non-optimal aperture solve(s) rescued "
        "(aperture_rescue = numerics)",
        sddp_log("Aperture",
                 gtopt::uid_of(iteration_index),
                 scene_uid_val,
                 phase_uid_val),
        n_rescued);
  }

  if (n_infeasible > 0 || n_skipped > 0) {
    const double all_weight = total_weight + dropped_weight;
    const double dropped_share =
        all_weight > 0.0 ? dropped_weight / all_weight : 0.0;
    GTOPT_LOG(
        drop_record.all_already_persistent ? spdlog::level::debug
                                           : spdlog::level::warn,
        "{}: {} of {} apertures dropped ({} timed out at the {:.1f}s "
        "aperture_timeout, {} abandoned, {} non-optimal, {} infeasible, {} "
        "without source; {} rescued); {:.1f}% of the aperture weight lost, "
        "{} feasible remain "
        "(expected cut per aperture_drop_weighting; dropped apertures are "
        "solved again in the next iteration)",
        sddp_log("Aperture",
                 gtopt::uid_of(iteration_index),
                 scene_uid_val,
                 phase_uid_val),
        n_infeasible + n_skipped,
        n_total,
        n_timed_out,
        aperture_timeout,
        n_abandoned,
        n_non_optimal,
        n_dropped_infeasible,
        n_skipped,
        n_rescued,
        100.0 * dropped_share,
        n_feasible);
  }

  const auto finish_cut = [&](SparseRow ecut, const CutTag& tag) -> SparseRow
  {
    tag.apply_to(ecut);
    ecut.variable_uid = phase_uid_val;
    ecut.context = make_iteration_context(
        scene_uid_val, phase_uid_val, uid_of(iteration_index), total_cuts);
    return ecut;
  };

  // ── Some apertures dropped (`aperture_drop_weighting`) ──────────────
  //
  // Q(x) = Σ_k p_k Q_k(x) over ALL apertures.  A cut renormalised over
  // the feasible set F, (1/P_F) Σ_F p_k c_k(x), is valid only if
  // (1 − P_F)·Q_F(x) ≤ Σ_D p_k Q_k(x) — false when the dropped apertures
  // are the cheap (wet) ones.  `lower_bound` keeps the probability mass
  // and charges each dropped aperture a known floor L ≤ Q_k(x).
  // No policy → no cut for a cell with dropped mass: the renormalised
  // cut is not a valid under-estimator, so it is never a silent default.
  const auto weighting = drop_cut_policy != nullptr
      ? drop_cut_policy->weighting
      : ApertureDropWeighting::skip_cut;
  const auto set_outcome = [&](ApertureDropCutOutcome outcome)
  {
    if (drop_cut_policy != nullptr) {
      drop_cut_policy->outcome = outcome;
    }
    if (drop_tracker != nullptr
        && drop_tracker->record_drop_cut(iteration_index, outcome))
    {
      SPDLOG_WARN(
          "{}: renormalised (possibly invalid) expected cut installed: "
          "{:.1f}% of the aperture weight was dropped and the cut is "
          "renormalised over the feasible apertures "
          "(aperture_drop_weighting = renormalise).  It overestimates the "
          "expected cost-to-go where the dropped apertures are cheaper, "
          "so the lower bound may be inflated; such cuts are tagged "
          "'rcut' and counted in the run summary / solver_status.  "
          "(Warned once per run.)",
          sddp_log("Aperture",
                   gtopt::uid_of(iteration_index),
                   scene_uid_val,
                   phase_uid_val),
          total_weight + dropped_weight > 0.0
              ? 100.0 * dropped_weight / (total_weight + dropped_weight)
              : 0.0);
    }
  };

  // `aperture_infeasibility = feasibility_cut`: Q(x̂) = +∞ at this trial
  // state.  `aperture_fcut_cell_cut = lower_bound` (with `lower_bound`
  // weighting, outside the re-forward mode, with a finite floor L): the
  // cell ALSO gets the probability-preserving optimality cut — the
  // feasible apertures at their original probabilities, every failed
  // aperture (with or without a feasibility cut) at L — next to its
  // feasibility cuts; valid for the same reason as the drop case below.
  // Otherwise the classical L-shaped rule: feasibility cuts only (a cut
  // renormalised over the feasible apertures is tight at x̂ but not a
  // valid under-estimator elsewhere).
  if (feasibility_cuts != nullptr && !feasibility_cuts->cuts.empty()) {
    const auto floor = drop_cut_policy != nullptr ? drop_cut_policy->lower_bound
                                                  : std::optional<double> {};
    // `wettest`: every failed aperture (with a feasibility cut or not)
    // transferred its probability onto a feasible target's weight — no
    // failed mass is left for the floor, so the cell's cut is the full
    // expectation at the original probabilities, installed in the same
    // iteration as the feasibility cuts.
    const bool fully_valued =
        fill_wettest && !(dropped_weight + fcut_weight > 0.0);
    const bool with_cut = drop_cut_policy != nullptr
        && drop_cut_policy->cut_with_feasibility_cuts
        && !feasibility_cuts->reforward && !aperture_cuts.empty()
        && total_weight > 0.0
        && (fully_valued
            || (weighting == ApertureDropWeighting::lower_bound
                && floor.has_value() && std::isfinite(*floor)));
    std::string cut_note;
    if (with_cut && fully_valued) {
      cut_note =
          "kept: failed apertures' probability transferred to the next "
          "feasible aperture in wetness order "
          "(aperture_failure_value = wettest)";
    } else if (with_cut) {
      cut_note = std::format(
          "kept: {:.1f}% of the aperture weight at the floor {} "
          "(aperture_fcut_cell_cut)",
          100.0 * (dropped_weight + fcut_weight)
              / (total_weight + dropped_weight + fcut_weight),
          floor.value_or(0.0));
    } else if (feasibility_cuts->reforward) {
      cut_note = "skipped until the re-solve";
    } else {
      cut_note = "skipped this iteration";
    }
    SPDLOG_INFO(
        "{}: {} feasibility cut(s) from infeasible aperture(s) {}; "
        "optimality cut {}{}",
        sddp_log("Aperture",
                 gtopt::uid_of(iteration_index),
                 scene_uid_val,
                 phase_uid_val),
        feasibility_cuts->cuts.size(),
        feasibility_cuts->reforward
            ? "for the source phase (installed now, re-forward follows)"
            : "staged for the source phase (active from the next forward "
              "pass)",
        cut_note,
        feasibility_cuts->n_unusable > 0
            ? std::format(" ({} other infeasible aperture(s) fell back to "
                          "drop)",
                          feasibility_cuts->n_unusable)
            : std::string {});
    if (!with_cut) {
      return std::nullopt;
    }
    if (!fully_valued) {
      set_outcome(ApertureDropCutOutcome::lower_bound);
    }
    return finish_cut(
        probability_preserving_aperture_cut(std::move(aperture_cuts),
                                            std::move(aperture_weights),
                                            dropped_weight + fcut_weight,
                                            floor.value_or(0.0),
                                            src_alpha_col),
        sddp_ecut_tag);
  }

  // ── No aperture dropped: the full expectation (unchanged path) ──────
  if (n_infeasible == 0 && n_skipped == 0) {
    if (aperture_cuts.empty()) {
      return std::nullopt;
    }
    // The weights cover every outcome: normalising them is exact.
    if (total_weight > 0.0) {
      for (auto& w : aperture_weights) {
        w /= total_weight;
      }
    }
    return finish_cut(
        weighted_average_benders_cut(aperture_cuts, aperture_weights),
        sddp_ecut_tag);
  }

  switch (weighting) {
    case ApertureDropWeighting::renormalise: {
      if (aperture_cuts.empty() || !(total_weight > 0.0)) {
        // Every aperture failed: nothing to renormalise over.  No cut
        // (never the caller's plain Benders fallback, which ignores the
        // aperture distribution): counted as skipped.
        set_outcome(ApertureDropCutOutcome::skipped);
        SPDLOG_WARN(
            "{}: all {} aperture(s) failed, no expected cut to renormalise: "
            "optimality cut skipped (aperture_drop_weighting = renormalise)",
            sddp_log("Aperture",
                     gtopt::uid_of(iteration_index),
                     scene_uid_val,
                     phase_uid_val),
            n_infeasible + n_skipped);
        return std::nullopt;
      }
      for (auto& w : aperture_weights) {
        w /= total_weight;
      }
      set_outcome(ApertureDropCutOutcome::renormalised);
      return finish_cut(
          probability_weighted_benders_cut(aperture_cuts, aperture_weights),
          sddp_rcut_tag);
    }
    case ApertureDropWeighting::skip_cut:
      set_outcome(ApertureDropCutOutcome::skipped);
      SPDLOG_DEBUG(
          "{}: {} aperture(s) dropped, optimality cut skipped "
          "(aperture_drop_weighting = skip_cut)",
          sddp_log("Aperture",
                   gtopt::uid_of(iteration_index),
                   scene_uid_val,
                   phase_uid_val),
          n_infeasible + n_skipped);
      return std::nullopt;
    case ApertureDropWeighting::lower_bound:
      break;
  }

  const auto bound = drop_cut_policy != nullptr ? drop_cut_policy->lower_bound
                                                : std::optional<double> {};
  const double all_weight = total_weight + dropped_weight;
  if (!bound.has_value() || !std::isfinite(*bound) || !(all_weight > 0.0)
      || aperture_cuts.empty())
  {
    set_outcome(ApertureDropCutOutcome::skipped_no_bound);
    SPDLOG_DEBUG(
        "{}: {} aperture(s) dropped and no finite per-aperture lower bound "
        "on the cost-to-go is known (alpha_floor_mode = auto found no "
        "non-negativity proof; aperture_drop_floor_alpha_min off) or no "
        "aperture solved, so the probability-preserving cut cannot be "
        "completed: optimality cut skipped (aperture_drop_weighting = "
        "lower_bound)",
        sddp_log("Aperture",
                 gtopt::uid_of(iteration_index),
                 scene_uid_val,
                 phase_uid_val),
        n_infeasible + n_skipped);
    return std::nullopt;
  }

  // Σ_F pₖ cₖ(x) + Σ_D pₖ·L with the ORIGINAL probabilities (see
  // `probability_preserving_aperture_cut` for the validity argument).
  set_outcome(ApertureDropCutOutcome::lower_bound);
  return finish_cut(
      probability_preserving_aperture_cut(std::move(aperture_cuts),
                                          std::move(aperture_weights),
                                          dropped_weight,
                                          *bound,
                                          src_alpha_col),
      sddp_ecut_tag);
}

}  // namespace gtopt
