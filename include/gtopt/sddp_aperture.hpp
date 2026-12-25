/**
 * @file      sddp_aperture.hpp
 * @brief     Aperture backward-pass logic for SDDP solver
 * @date      2026-03-18
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Extracted from sddp_solver.cpp into standalone free functions following
 * the same pattern as benders_cut.hpp and sddp_cut_io.hpp.  Each function
 * takes explicit parameters instead of accessing class members, making
 * them independently testable and reusable.
 *
 * ## Free functions
 *
 * - `build_effective_apertures()` – deduplicate aperture UIDs with counts
 * - `build_synthetic_apertures()` – create apertures from first N scenarios
 * - `solve_apertures_for_phase()`  – clone LP per aperture, solve, build
 *    the probability-weighted expected Benders cut
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/aperture.hpp>
#include <gtopt/aperture_data_cache.hpp>
#include <gtopt/basis.hpp>
#include <gtopt/benders_cut.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/label_maker.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/lp_debug_writer.hpp>
#include <gtopt/option_defaults.hpp>
#include <gtopt/phase.hpp>
#include <gtopt/scene.hpp>
#include <gtopt/sddp_aperture_drops.hpp>
#include <gtopt/sddp_backward_seed.hpp>
#include <gtopt/sddp_common.hpp>
#include <gtopt/sddp_elastic_accept.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/sddp_failure_dump.hpp>
#include <gtopt/sddp_forward_crossover.hpp>
#include <gtopt/sddp_nested_cvar.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/stage_lp.hpp>

namespace gtopt
{

// ─── Aperture element concepts ──────────────────────────────────────────────

/// Value-provider signature: (StageUid, BlockUid) -> std::optional<double>.
/// Returns the aperture value for the given stage/block, or std::nullopt
/// if the value is unavailable (keeps the forward-pass value unchanged).
using ApertureValueFn =
    std::function<std::optional<double>(StageUid, BlockUid)>;

/// An element that can update its LP for an aperture scenario using a
/// generic value provider.
template<typename T>
concept HasUpdateAperture = requires(const T& e,
                                     LinearInterface& li,
                                     const ScenarioLP& base,
                                     const ApertureValueFn& value_fn,
                                     const StageLP& stage) {
  { e.update_aperture(li, base, value_fn, stage) } -> std::same_as<bool>;
};

// ─── Effective aperture entry ───────────────────────────────────────────────

/// A deduplicated aperture reference with a repetition count.
///
/// When the per-phase apertures contains duplicates (e.g. [1,2,3,3,3]),
/// each unique aperture is solved only once but its weight is scaled by
/// @p count (the number of occurrences).
///
/// With per-phase weights (`Phase::aperture_probabilities`) @p probability
/// holds the summed weight of the uid's entries and replaces
/// `count × probability_factor`.
struct ApertureEntry
{
  std::reference_wrapper<const Aperture> aperture;
  int count {};
  /// Explicit per-phase weight of this aperture (sum over its entries in
  /// `Phase::aperture_probabilities`); unset = `count × probability_factor`.
  std::optional<double> probability {};

  /// Weight of this aperture in the phase's expected cut (not normalised):
  /// the explicit per-phase weight when set, else `count ×
  /// probability_factor` (a non-positive probability_factor counts as 1).
  [[nodiscard]] double weight() const noexcept
  {
    if (probability.has_value()) {
      return *probability;
    }
    const double pf = aperture.get().probability_factor.value_or(1.0);
    return static_cast<double>(count) * (pf > 0.0 ? pf : 1.0);
  }
};

// ─── Effective aperture list builder ────────────────────────────────────────

/// Build the effective (deduplicated) aperture list for a single phase.
///
/// When @p phase_apertures is empty, all active apertures from
/// @p aperture_defs are used (each with count = 1).
/// When @p phase_apertures is non-empty, UIDs are counted for duplicates
/// and mapped to their definitions; order of first appearance is preserved
/// for deterministic results.
///
/// When @p phase_probabilities is non-empty it must be parallel to
/// @p phase_apertures (same length; otherwise it is ignored): each entry
/// gets `probability` = the sum of the weights listed for its uid, and an
/// entry whose summed weight is not positive (or not finite) is left out
/// (it carries no mass in the expectation, so it is not solved).
///
/// @param aperture_defs       All aperture definitions from the simulation
/// @param phase_apertures     Per-phase aperture UID set (may be empty)
/// @param phase_probabilities Per-entry weights parallel to
///                            @p phase_apertures (empty = multiplicity)
/// @return Deduplicated aperture entries with repetition counts
[[nodiscard]] auto build_effective_apertures(
    std::span<const Aperture> aperture_defs,
    std::span<const Uid> phase_apertures,
    std::span<const double> phase_probabilities = {})
    -> std::vector<ApertureEntry>;

// ─── Per-phase aperture sub-selection ───────────────────────────────────────

/// Select a subset of a per-phase aperture-UID list according to
/// `SDDPOptions::num_apertures` and `aperture_selection_mode`.
///
/// `Phase::apertures` is emitted by `plp2gtopt` sorted wettest → driest;
/// this helper produces the effective per-phase list the backward pass
/// will actually solve for.
///
/// Semantics:
///   * `num_apertures = nullopt`        → return a copy of the full input.
///   * `num_apertures = 0`              → return an empty vector.
///   * `num_apertures = N ≥ size()`     → return a copy of the full input.
///   * `num_apertures = N > 0` with:
///       - `mode = head`   → `phase_apertures.first(N)` (N wettest).
///       - `mode = stride` → `N` entries at indices
///                            `round(i*(size-1)/(N-1))`, `i = 0..N-1`
///                            (the wettest and the driest included;
///                            N = 1 keeps the middle entry `size/2`).
///       - `mode = tail`   → `phase_apertures.last(N)` (N driest);
///                            mirror of `head`.
///
/// @param phase_apertures Per-phase aperture UIDs (assumed wettest-first).
/// @param num_apertures   `SDDPOptions::num_apertures` value to apply.
/// @param mode            Selection rule (head | stride; default head).
/// @return Owned vector of selected UIDs (preserves input order in `head`
///         mode; stride mode walks indices in ascending order so
///         wetness order is preserved within the picks).
///
/// `aperture_quantile = q` (set) replaces @p mode: the N entries nearest
/// the exceedance probability q of the wettest-first list are kept
/// (`select_aperture_quantile_indices`).
[[nodiscard]] auto select_apertures(
    std::span<const Uid> phase_apertures,
    const std::optional<int>& num_apertures,
    ApertureSelectionMode mode = ApertureSelectionMode::head,
    const std::optional<double>& aperture_quantile = {},
    std::span<const double> weights = {}) -> std::vector<Uid>;

/// The positions `select_apertures` keeps out of a list of @p total
/// entries, ascending (the same rule, on indices, so a parallel list such
/// as `Phase::aperture_probabilities` can follow the uids).
[[nodiscard]] auto select_aperture_indices(
    std::size_t total,
    const std::optional<int>& num_apertures,
    ApertureSelectionMode mode = ApertureSelectionMode::head,
    const std::optional<double>& aperture_quantile = {},
    std::span<const double> weights = {}) -> std::vector<std::size_t>;

/// Quantile aperture selection (`sddp_options.aperture_quantile`): the
/// positions of the @p num entries of a wettest → driest list of @p total
/// entries nearest the exceedance probability @p quantile (clamped to
/// [0, 1]), ascending.
///
/// Entry i covers the probability interval [C(i-1), C(i)) of the
/// cumulative weight C, normalised to 1 (@p weights when it is parallel
/// to the list with a positive finite sum and no negative or non-finite
/// entry, else equal weights).  The centre is the entry whose interval
/// holds @p quantile (q = 0 → the wettest entry, q = 1 → the driest with
/// positive weight); with num > 1 the window grows to the neighbour whose
/// interval midpoint is nearer q (a tie goes to the wetter side).
/// num ≤ 0 → empty; num ≥ total → every position.
[[nodiscard]] auto select_aperture_quantile_indices(
    std::size_t total,
    int num,
    double quantile,
    std::span<const double> weights = {}) -> std::vector<std::size_t>;

/// Result of `select_aperture_strata`: ranks (ascending, wettest first)
/// and their weights (parallel, sum 1).
struct ApertureStrata
{
  std::vector<std::size_t> ranks {};
  std::vector<double> weights {};
};

/// Axis on which `select_aperture_strata` cuts its quantile points.
enum class StrataBasis : std::uint8_t
{
  /// Cumulative inflow energy Σ p E (water): the points split the water
  /// of the list (`aperture_selection_mode = strata`, the default).
  water = 0,
  /// Cumulative probability Σ p (`strata_probability`).
  probability = 1,
};

/// `aperture_selection_mode = strata` / `strata_probability`: @p num
/// apertures out of a wettest → driest order of @p energy (the per-phase
/// inflow energy of each rank) with probabilities @p weights (parallel;
/// equal when unusable).
///
/// - Quantile point j = 0..num-1 is the rank whose cumulative interval
///   holds q_j = j / (num - 1), on the cumulative water Σ p E / Σ p E
///   (`StrataBasis::water`; the cumulative probability when the list has
///   no positive water) or on the cumulative probability
///   (`StrataBasis::probability`); two quantiles in one rank count once.
/// - The points split the list into consecutive ranges on the cumulative
///   probability: from the midway between a point's midpoint and the
///   previous point's to the midway to the next one (the ends reach 0
///   and 1), so the ranges cover the whole list.  The weight of a range
///   is its probability, and it is never moved or rescaled (Σ w = 1).
/// - A range is represented by its median: the rank holding the
///   probability midpoint of the range (a median on a rank boundary
///   takes the drier rank), not by its quantile point, so an end range's
///   probability does not sit on the extreme (driest or wettest)
///   hydrology.
/// - The subset is never drier than the list: when the medians hold
///   less expected energy than the list (Σ w E(rep) < Σ p E), the
///   representatives move to wetter ranks inside their own ranges (a rank
///   cut by a range boundary belongs to both), choosing the combination
///   that reaches the list's energy with the least excess (exact branch
///   and bound from a greedy start; a visit cap keeps the best found on
///   very large lists).  The wettest rank of a range holds at least the
///   range's mean water, so it is always reachable.  When the medians are
///   already not drier they stay.  Two ranges that settle on one rank
///   share it (their weights add up), so fewer than @p num ranks may
///   come back.
/// - The wettest and the driest ranks are no longer always included, and
///   the subsets of 3, 5, 9, ... points are not nested in general.
///
/// num = 1: the wettest rank with probability, with the whole probability
/// (weight 1).
/// num ≥ total: every rank with its own probability.  num = 0 or an empty
/// list: empty.
[[nodiscard]] auto select_aperture_strata(
    std::span<const double> energy,
    std::span<const double> weights,
    std::size_t num,
    StrataBasis basis = StrataBasis::water) -> ApertureStrata;

// ─── Per-phase wetness index (sddp_options.aperture_order) ──────────────────

/// The wetness index of one phase list: the positions of @p uids ordered
/// wettest → driest by @p energy (the per-phase inflow energy of each
/// entry, parallel to @p uids).  Higher energy first; equal energies by
/// ascending uid; a repeated uid keeps its list position (stable).  The
/// list is never reordered: consumers read `uids[order[rank]]`.  When the
/// two spans are not parallel the identity is returned.
[[nodiscard]] auto aperture_wet_order(std::span<const double> energy,
                                      std::span<const Uid> uids)
    -> std::vector<std::size_t>;

/// True when @p order is the identity permutation (or empty).
[[nodiscard]] auto is_identity_order(
    std::span<const std::size_t> order) noexcept -> bool;

// ─── Per-phase aperture solve order ─────────────────────────────────────────

/// Order the selected per-phase aperture UIDs for the backward warm chain
/// (`SDDPOptions::aperture_solve_order`).  Applied after
/// `select_apertures`, so `num_apertures` picks the same set whatever the
/// order.
///
///   * `given`   → unchanged (`Phase::apertures` order).
///   * `reverse` → the list backwards.
///   * `uid`     → ascending uid (stable: equal uids keep their order).
///
/// @param apertures Selected aperture UIDs of one phase.
/// @param order     Solve order.
/// @return The same UIDs (duplicates kept), reordered.
[[nodiscard]] auto order_apertures(std::vector<Uid> apertures,
                                   ApertureSolveOrder order)
    -> std::vector<Uid>;

/// The per-phase aperture UIDs the backward pass solves, in solve order:
/// `select_apertures` (`num_apertures` / `aperture_selection_mode`) then
/// `order_apertures` (`aperture_solve_order`).
///
/// A phase without its own list (`phase_apertures` empty) means "every
/// active aperture definition"; for an order other than `given` that
/// implicit list is written out (the active uids of @p aperture_defs, in
/// definition order) so it can be ordered too.  With `given` the result is
/// exactly `select_apertures(...)` — the behaviour before the option.
[[nodiscard]] auto ordered_phase_apertures(
    std::span<const Uid> phase_apertures,
    const std::optional<int>& num_apertures,
    ApertureSelectionMode mode,
    ApertureSolveOrder order,
    std::span<const Aperture> aperture_defs,
    const std::optional<double>& aperture_quantile = {}) -> std::vector<Uid>;

/// The selected, ordered aperture list of one phase together with its
/// per-entry weights.
struct PhaseApertureList
{
  /// Aperture uids in solve order (duplicates kept).
  std::vector<Uid> uids {};
  /// Per-entry weights parallel to @ref uids; empty when the phase has no
  /// `aperture_probabilities` (weights = `probability_factor ×
  /// multiplicity`).  Not normalised: the expected cut normalises over
  /// the solved entries, so a `num_apertures` truncation renormalises.
  std::vector<double> probabilities {};
};

/// `ordered_phase_apertures` carrying `Phase::aperture_probabilities`
/// along: the same entries are selected and ordered, each with its own
/// weight.  @p phase_probabilities must be empty or parallel to
/// @p phase_apertures; any other length is ignored (validation rejects
/// it upstream) and the result has no probabilities.
///
/// @p wet_order (`PhaseLP::aperture_wet_order`, `aperture_order = auto`)
/// is the phase's wetness index over @p phase_apertures: rank r is the
/// entry `phase_apertures[wet_order[r]]`.  When given (a full index over
/// the list), `num_apertures` selects RANKS and `given` / `reverse` walk
/// the ranks (wettest → driest / driest → wettest), so the backward warm
/// chain and its contiguous chunks follow the wetness order; `uid` is
/// unchanged.  Empty (or not a full index) = the list order (identity).
/// The list is only read through the index, never copied or reordered.
///
/// @p wet_energy (`PhaseLP::aperture_wet_energy`, parallel to
/// @p phase_apertures) feeds `aperture_selection_mode = strata`: the
/// result then always carries the range weights (`select_aperture_strata`,
/// with
/// the entries' `aperture_probabilities`, else `probability_factor`).
/// Without it `strata` selects like `stride`.
[[nodiscard]] auto ordered_phase_aperture_list(
    std::span<const Uid> phase_apertures,
    std::span<const double> phase_probabilities,
    const std::optional<int>& num_apertures,
    ApertureSelectionMode mode,
    ApertureSolveOrder order,
    std::span<const Aperture> aperture_defs,
    const std::optional<double>& aperture_quantile = {},
    std::span<const std::size_t> wet_order = {},
    std::span<const double> wet_energy = {}) -> PhaseApertureList;

/// @p list (an `ordered_phase_aperture_list` result) put back in the
/// order of @p phase_apertures: entries sorted by the position of their
/// uid's first occurrence in the list (stable; weights follow).  For the
/// consumers whose ORDER is part of their result but not a solve order —
/// the forward aperture draw table, the cut oracle's branches — so a
/// wetness index changes which apertures `num_apertures` keeps but not
/// the order a seeded draw walks.  Unchanged when @p phase_apertures is
/// empty.
[[nodiscard]] auto in_phase_list_order(PhaseApertureList list,
                                       std::span<const Uid> phase_apertures)
    -> PhaseApertureList;

// ─── Identical apertures (aperture_dedup) ───────────────────────────────────

/// Everything one aperture writes into the aperture LP, in a fixed order:
/// per value a presence word (1 / 0) and the IEEE-754 bit pattern.  Two
/// apertures give the same LP exactly when their signatures are equal.
using ApertureSignature = std::vector<std::uint64_t>;

/// Append one optional value to @p sig (presence word + bit pattern).
void append_aperture_value(ApertureSignature& sig,
                           const std::optional<double>& value);

/// Group identical signatures: `out[i]` is the index of the FIRST item
/// whose signature equals item i's (so `out[i] == i` for a group's
/// representative).  Full word-by-word compare; no tolerance.
[[nodiscard]] auto group_identical_apertures(
    std::span<const ApertureSignature> signatures) -> std::vector<std::size_t>;

/// What `aperture_dedup` found in one phase.
struct ApertureDedupReport
{
  int listed {0};  ///< N: apertures of the phase, repeats included
  int distinct {0};  ///< K: distinct aperture LPs
  int max_multiplicity {1};  ///< size of the largest group
  std::vector<Uid> repeated {};  ///< uids that share an LP with another
};

/// Cross-thread record of the repeated apertures seen by the backward
/// pass (`sddp_options.aperture_dedup`).  One report per phase (the
/// groups do not depend on the scene: an aperture's values are the same
/// in every scene), a warning the first time a phase with K < N is
/// seen, and the number of LP solves the merge saved.
class ApertureDedupStats
{
public:
  /// Record the report of @p phase_uid; logs the warning the first time
  /// a phase with repeats is seen.  Adds the saved solves of this cell.
  /// @p merged_solves: aperture LPs this cell did not solve because of
  /// the merge; unset = `listed - distinct`.  The caller passes it when
  /// the list repeats a uid, which was solved once before the merge too.
  void record(PhaseUid phase_uid,
              ApertureDedupReport report,
              std::optional<std::size_t> merged_solves = {});

  /// Phases with K < N, and those that collapse to K == 1.
  [[nodiscard]] auto repeated_phase_counts() const
      -> std::pair<std::size_t, std::size_t>;

  /// Report of @p phase_uid (empty when the phase was never recorded).
  [[nodiscard]] auto report(PhaseUid phase_uid) const
      -> std::optional<ApertureDedupReport>;

  /// Aperture LP solves avoided since the last `take_saved_solves()`.
  [[nodiscard]] std::size_t take_saved_solves() noexcept
  {
    return m_saved_.exchange(0);
  }

  /// One-line end-of-run summary; empty when no phase repeats apertures.
  [[nodiscard]] std::string summary() const;

  /// The phases with K < N, in phase order.
  [[nodiscard]] auto repeated_reports() const
      -> std::vector<std::pair<PhaseUid, ApertureDedupReport>>;

  /// Grouping cache.  The groups of a phase depend only on the aperture
  /// list (uids in solve order) and on whether the dependent-hydrology
  /// rule applies — not on the scene or the iteration — so the signatures
  /// are built once per phase.  `key` = the uids in solve order followed
  /// by a 0 / 1 word for the rule.
  [[nodiscard]] auto cached_groups(PhaseUid phase_uid,
                                   std::span<const Uid> key) const
      -> std::optional<std::vector<std::size_t>>;
  void store_groups(PhaseUid phase_uid,
                    std::vector<Uid> key,
                    std::vector<std::size_t> groups);

private:
  mutable std::mutex m_mutex_;
  std::map<PhaseUid, ApertureDedupReport> m_phases_;
  std::map<PhaseUid, std::pair<std::vector<Uid>, std::vector<std::size_t>>>
      m_groups_;
  std::atomic<std::size_t> m_saved_ {0};
};

/// Write `<dir>/aperture_repeats.json`: the phases whose aperture list
/// repeats a hydrology (`{"phases": [{"phase", "listed", "distinct",
/// "max_multiplicity", "repeated"}], "collapsed": n}`), for the
/// end-of-run output checks.  When no phase repeats nothing is written
/// and a file left there by an earlier run is removed.
/// @return true when a file was written.
bool write_aperture_repeats_json(const std::filesystem::path& dir,
                                 const ApertureDedupStats& stats);

// ─── Aperture partitioning (chunked backward pass) ──────────────────────────

/// Partition a span of @p ApertureEntry into contiguous chunks of size
/// @p chunk_size (the last chunk may be shorter).
///
/// Each returned span aliases the input — the caller must keep the
/// backing storage alive for the lifetime of the returned vector.
///
/// Used by the chunked aperture backward pass: every chunk becomes a
/// single SDDP work-pool task that clones the phase LP once and solves
/// its inner apertures serially with warm-start reuse on the shared
/// clone.  Order is preserved end-to-end so the wetness sort applied
/// in `plp2gtopt` (wettest → driest within a phase) keeps similar
/// bounds adjacent within each chunk.  Pairs with
/// `SddpOptions::num_apertures = N` which truncates each phase's list
/// to its first N (= wettest N) entries before chunking.
///
/// Edge cases:
///   * `apertures` empty                → empty vector.
///   * `chunk_size <= 0`                → one chunk per aperture (K=1).
///   * `chunk_size >= apertures.size()` → exactly one chunk.
///
/// @param apertures   Effective (deduplicated) aperture list for the phase.
/// @param chunk_size  Apertures per task (`<=0` collapses to 1).
/// @return Vector of non-overlapping spans whose union covers @p apertures.
[[nodiscard]] auto partition_apertures(std::span<const ApertureEntry> apertures,
                                       int chunk_size)
    -> std::vector<std::span<const ApertureEntry>>;

// ─── Synthetic aperture builder ─────────────────────────────────────────────

/// Build synthetic aperture definitions from the first N scenarios.
///
/// Creates one aperture per scenario with equal probability (1/N).
/// Used when no explicit aperture_array is provided in the simulation
/// and the solver falls back to the legacy num_apertures-based behaviour.
///
/// @param all_scenarios   All scenario LP objects
/// @param n_apertures     Number of apertures to create (capped at
///                        all_scenarios.size())
/// @return Array of synthetic Aperture objects
[[nodiscard]] auto build_synthetic_apertures(
    std::span<const ScenarioLP> all_scenarios, std::ptrdiff_t n_apertures)
    -> Array<Aperture>;

// ─── Auto-tuned aperture chunk size ────────────────────────────────────────

/// @note Used only for `aperture_chunk_mode = chunked` without an explicit
///       K (see `resolve_aperture_chunk()` below).  The default mode is
///       `per_scene` (K = A_max), measured 7.7× faster than one task per
///       aperture on the CEN y24 case.
///
/// Compute a default `aperture_chunk_size` from problem dimensions.
///
/// Sizes the per-phase aperture chunks so that the resulting task count
/// (`N_scenes × ⌈A/K⌉`) roughly equals the work pool's target
/// concurrency (`parallel_factor × N_cores`).  The intuition:
///
///   * If `N_scenes × A` ≤ `parallel_factor × N_cores`, the pool can
///     run every (scene, aperture) task concurrently — no point in
///     chunking, return 1.
///
///   * If `N_scenes × A` ≫ `parallel_factor × N_cores`, the pool is
///     oversubscribed at K=1.  Chunking K>1 reduces the queue depth
///     (one task per chunk instead of one per aperture) and gives each
///     chunk warm-start reuse on its inner solves — the
///     `update_aperture` deltas between successive apertures (column
///     bounds; equality-row RHS under AR inflows / profile elements)
///     keep the dual basis valid, so the second-and-later resolves
///     typically converge in a fraction of a cold barrier.
///
/// Closed form:
///
///   K_auto = clamp(⌈(N_scenes × A) / (parallel_factor × N_cores)⌉,
///                  1,
///                  A)
///
/// All inputs are clamped to non-negative; degenerate inputs (any of
/// `n_apertures`, `n_active_scenes`, `n_physical_cores` == 0, or
/// `parallel_factor` ≤ 0) collapse to 1 — a safe no-chunking default
/// that callers can detect and fall back to the legacy 1-task-per-
/// aperture path.
///
/// `parallel_factor` defaults to 2.0 to match `make_sddp_work_pool`'s
/// default `cpu_factor = 2.0` (`sddp_pool.hpp`): the pool sizes itself
/// at `2 × N_cores` workers, so the auto-K target tracks the same
/// over-subscription ratio.
///
/// @param max_apertures_per_phase Largest A across phases (use the max,
///        not the average — smaller phases will simply under-chunk,
///        which is harmless; larger phases would otherwise over-chunk
///        and grow the queue).
/// @param n_active_scenes         Number of scenes the SDDP solver
///        will process per iteration (`simulation.scene_count()`
///        minus inactive scenes).
/// @param n_physical_cores        Output of
///        `gtopt::physical_concurrency()` (CPU-quota-aware).
/// @param parallel_factor         Over-subscription factor matching
///        the work pool's `cpu_factor`.  Default 2.0.
/// @return The chunk size to use, in `[1, max_apertures_per_phase]`.
[[nodiscard]] constexpr int compute_auto_aperture_chunk_size(
    int max_apertures_per_phase,
    int n_active_scenes,
    int n_physical_cores,
    double parallel_factor = 2.0) noexcept
{
  if (max_apertures_per_phase <= 0 || n_active_scenes <= 0
      || n_physical_cores <= 0 || !(parallel_factor > 0.0))
  {
    return 1;
  }
  // Floating-point ceil to avoid integer overflow on very large inputs.
  const double total_work = static_cast<double>(max_apertures_per_phase)
      * static_cast<double>(n_active_scenes);
  const double target_tasks =
      parallel_factor * static_cast<double>(n_physical_cores);
  const double k_real = total_work / target_tasks;
  // ceil via integer arithmetic on the cast — k_real ≥ 0, so adding
  // a tiny epsilon would only matter at the integer boundary, where
  // taking the next-higher chunk is the safe choice.
  int k = static_cast<int>(k_real);
  if (static_cast<double>(k) < k_real) {
    ++k;
  }
  // Round DOWN to the *strictly previous* power of two so K lands on
  // the cache- and partition-friendly ladder {1, 2, 4, 8, 16, …}
  // *one step below* the raw formula.  Mapping examples:
  //
  //     raw k:   1  2  3  4  5  6  7  8  …  15  16  17  …  31  32
  //     K_auto:  1  1  2  2  4  4  4  4  …   8   8   8  …  16  16
  //
  // Note 16 → 8 (one step below the exact-pow-2 input), 7 → 4 (the
  // pow-2 below 7).  Rationale: empirically the chunked-aperture path
  // benefits from balanced chunks AND from leaving slack pool capacity
  // for the cross-scene fan-out — biasing one step lower than the
  // exact `bit_floor` keeps the per-chunk queue depth healthy when
  // many scenes contend for the same pool.  On the large hydrothermal case
  // barrier + split-crossover the strict-previous rounding measured ≤145s (≈
  // raw `bit_floor` 142s); the LB stability win on cross-phase backward passes
  // (cuts not bunched on a single chunk tail) made the trade worth it.
  const auto u = static_cast<unsigned>(std::max(k, 1));
  k = (u > 1) ? static_cast<int>(std::bit_floor(u - 1U)) : 1;
  return std::min(std::max(k, 1), max_apertures_per_phase);
}

// ─── Aperture chunk mode resolution ────────────────────────────────────────

/// Outcome of `resolve_aperture_chunk()`: the concrete task grouping plus
/// diagnostic flags the caller turns into log lines (kept out of the pure
/// function so it stays `constexpr` and unit-testable).
struct ApertureChunkResolution
{
  ApertureChunkMode mode {default_aperture_chunk_mode};
  /// Concrete apertures per task, in `[1, max_apertures_per_phase]`
  /// (`1` when there are no apertures).
  int chunk_size {1};
  /// The legacy integer `aperture_chunk_size` (1, -1 or K > 1) selected
  /// the mode because `aperture_chunk_mode` was unset → deprecation.
  bool legacy_size {false};
  /// `aperture_chunk_size` contradicts the explicit mode and was ignored
  /// (e.g. `per_scene` with `aperture_chunk_size = 4`).
  bool size_ignored {false};
  /// `aperture_chunk_size` is not a valid encoding (< -1); fell back to
  /// the default mode (legacy path) or the auto K (`chunked`).
  bool invalid_size {false};
  /// `chunked` without an explicit K: K came from
  /// `compute_auto_aperture_chunk_size`.
  bool auto_size {false};
};

/// Resolve the backward-pass aperture grouping from the user-facing
/// `aperture_chunk_mode` (optional) and `aperture_chunk_size` (`0` =
/// unset).
///
/// Explicit mode:
///   * `per_scene`    → K = A_max.  A size other than 0 / -1 is ignored
///                      (`size_ignored`).
///   * `per_aperture` → K = 1.  A size other than 0 / 1 is ignored.
///   * `chunked`      → K = size clamped to `[1, A_max]`; size 0 (unset)
///                      or < -1 → auto formula (`auto_size`, the latter
///                      also `invalid_size`); size -1 contradicts and is
///                      treated as K = A_max (`size_ignored`).
///
/// Mode unset (legacy integer encoding, kept for back-compat):
///   * size 0 (unset / "auto") → `per_scene` (the default), silent.
///   * size -1                 → `per_scene`    + `legacy_size`.
///   * size 1                  → `per_aperture` + `legacy_size`.
///   * size K > 1              → `chunked` K    + `legacy_size`.
///   * size < -1               → `per_scene`    + `invalid_size`.
[[nodiscard]] constexpr ApertureChunkResolution resolve_aperture_chunk(
    std::optional<ApertureChunkMode> mode,
    int size,
    int max_apertures_per_phase,
    int n_active_scenes,
    int n_physical_cores,
    double parallel_factor = 2.0) noexcept
{
  ApertureChunkResolution r {};
  const int a_max = std::max(max_apertures_per_phase, 1);

  if (!mode.has_value()) {
    if (size == 0) {
      r.mode = default_aperture_chunk_mode;
    } else if (size == -1) {
      r.mode = ApertureChunkMode::per_scene;
      r.legacy_size = true;
    } else if (size == 1) {
      r.mode = ApertureChunkMode::per_aperture;
      r.legacy_size = true;
    } else if (size > 1) {
      r.mode = ApertureChunkMode::chunked;
      r.legacy_size = true;
    } else {
      r.mode = default_aperture_chunk_mode;
      r.invalid_size = true;
    }
  } else {
    r.mode = *mode;
  }

  switch (r.mode) {
    case ApertureChunkMode::per_scene:
      r.chunk_size = a_max;
      r.size_ignored = mode.has_value() && size != 0 && size != -1;
      break;
    case ApertureChunkMode::per_aperture:
      r.chunk_size = 1;
      r.size_ignored = mode.has_value() && size != 0 && size != 1;
      break;
    case ApertureChunkMode::chunked:
      if (size > 0) {
        r.chunk_size = std::min(size, a_max);
      } else if (size == -1) {
        r.chunk_size = a_max;
        r.size_ignored = true;
      } else {
        r.chunk_size = compute_auto_aperture_chunk_size(max_apertures_per_phase,
                                                        n_active_scenes,
                                                        n_physical_cores,
                                                        parallel_factor);
        r.auto_size = true;
        r.invalid_size = size < -1;
      }
      break;
  }
  if (max_apertures_per_phase <= 0) {
    r.chunk_size = 1;
  }
  return r;
}

// ─── Dual-shared aperture cut correction (Infanger–Morton) ─────────────────

/// Per-aperture intercept correction for the dual-shared cut synthesis
/// (Lemma AP2, `docs/formulation/sddp-cut-validity.md` §6).
///
/// Aperture LPs of one (scene, phase) share (A, b, c) and differ only in
/// column bounds, so they share one dual feasible set
/// `{y, λ ≥ 0, μ ≥ 0 : Aᵀy + λ − μ = c}` — bound-independent.  Splitting
/// the representative's vertex reduced costs `d = λ − μ` (`λ = d⁺`,
/// `μ = d⁻` by complementarity), weak duality on aperture `a`'s LP gives
///
///   Q_a(x) ≥ z* + corr_a + Σ_i rc_i (x_i − v̂_i),
///   corr_a = Σ_j max(d_j, 0)·(l_j^a − l_j^rep)
///          + Σ_j min(d_j, 0)·(u_j^a − u_j^rep)
///
/// over the changed columns — the representative cut's slope is shared
/// verbatim and only the intercept moves by `corr_a`.
///
/// Units: `d_j` from the representative clone's `get_col_cost()[j]`
/// (physical view, `rc_LP × scale_objective / col_scale`) and bound
/// deltas from `get_col_low()` / `get_col_upp()` (physical,
/// `raw × col_scale`) — the `col_scale` cancels in the product and the
/// `scale_objective` folding matches `z* = get_obj_value()`.
///
/// @param rep_reduced_costs Representative's physical reduced costs
///        (materialized `get_col_cost()` view, post-solve).
/// @param rep_low Representative's physical column lower bounds at its
///        solve (materialized `get_col_low()`).
/// @param rep_upp Representative's physical column upper bounds at its
///        solve (materialized `get_col_upp()`).
/// @param ap_low  Aperture `a`'s physical column lower bounds (same view
///        read after `update_aperture` rewrote the clone).
/// @param ap_upp  Aperture `a`'s physical column upper bounds (same view
///        read after `update_aperture` rewrote the clone).
/// @return The correction `corr_a`, or `std::nullopt` when it cannot be
///         computed soundly:
///           * span sizes disagree,
///           * a non-zero reduced cost meets a non-finite or
///             ±sentinel-magnitude (≥ 1e29) bound delta — a bound became
///             (un)bounded between the representative and the aperture.
///         Equal bounds contribute nothing (skipped before any
///         subtraction, so equal infinities are safe); zero reduced
///         costs annihilate their column regardless of the delta.
[[nodiscard]] auto dual_shared_bound_correction(
    std::span<const double> rep_reduced_costs,
    std::span<const double> rep_low,
    std::span<const double> rep_upp,
    std::span<const double> ap_low,
    std::span<const double> ap_upp) noexcept -> std::optional<double>;

// ─── Effective aperture resolution (filter / synthetic / fallback) ──────────

/// Resolve the effective aperture definitions for a single backward-pass
/// step.
///
/// Centralises the four-way decision used by both
/// `backward_pass_with_apertures` (loop) and
/// `backward_pass_with_apertures_single_phase` (single-phase dispatcher):
///
///   1. ``requested_uids`` is empty (``std::nullopt``):
///      - if ``aperture_defs`` is also empty → ``std::nullopt`` (caller
///        falls back to the non-aperture backward path),
///      - otherwise → return a span over ``aperture_defs`` unchanged.
///
///   2. ``requested_uids`` is present:
///      - if the requested list is empty → ``std::nullopt`` (fallback),
///      - if ``aperture_defs`` is non-empty → filter ``aperture_defs``
///        by UID into ``owned`` (warning emitted for any requested UID
///        not found),
///      - if ``aperture_defs`` is empty → build a synthetic aperture
///        list from ``all_scenarios`` (one per scenario, sized to
///        ``min(|requested|, |all_scenarios|)``).
///
///   3. If after filtering / synthesis ``owned`` is still empty →
///      ``std::nullopt`` (fallback).
///
/// The returned span aliases either the original ``aperture_defs``
/// span or the caller-provided ``owned`` storage; the caller must
/// keep both alive for the lifetime of the returned span.
///
/// @param aperture_defs   All aperture definitions from the simulation.
/// @param all_scenarios   All scenario LP objects (used to build a
///                        synthetic aperture list when no aperture_array).
/// @param requested_uids  Per-phase aperture UID set (may be empty
///                        ``std::nullopt`` to mean "use everything").
/// @param owned           Output storage for filtered / synthetic
///                        apertures.  Must be empty on entry.  The
///                        returned span may reference this buffer.
/// @param log_tag         Caller tag for the "requested UID not found"
///                        warning (e.g. "BackwardPass[i3 s1 p7]").
/// @return Span over the effective apertures, or ``std::nullopt`` to
///         tell the caller to fall back to the non-aperture path.
[[nodiscard]] auto resolve_effective_apertures(
    std::span<const Aperture> aperture_defs,
    std::span<const ScenarioLP> all_scenarios,
    const std::optional<Array<Uid>>& requested_uids,
    Array<Aperture>& owned,
    std::string_view log_tag) -> std::optional<std::span<const Aperture>>;

// ─── Aperture task submission ────────────────────────────────────────────────

/// Why an aperture feasibility cut could not be built.  The
/// aperture then falls back to drop-and-renormalise for that iteration.
enum class ApertureFcutFailure : std::uint8_t
{
  /// No incoming state column is fixed in the aperture LP: there is
  /// nothing to relax, so the infeasibility is not a state question.
  no_state_link = 0,
  /// The elastic Phase-1 clone did not reach optimality (infeasibility
  /// rooted in rows the state slacks cannot repair, or a solver failure).
  elastic_not_optimal,
  /// Every fixing-row dual is below `cut_coeff_eps`: the cut has no
  /// state coefficient.
  no_link_duals,
  /// Non-finite duals, or a row that does not cut off the trial state
  /// (Σ πᵢ Δᵢ ≤ eps): numerically degenerate.
  degenerate,
  /// `aperture_fcut_eps > 0`: the (scene, phase, aperture) reached
  /// `aperture_fcut_max_repeats` feasibility cuts; no further cut.
  repeat_cap,
  /// NUMERICAL_ACCEPT: the elastic repair V is within the tolerance
  /// floor (`elastic_tolerance_gap`), the aperture is feasible up to
  /// roundoff / the solver tolerance.  No feasibility cut: the aperture
  /// is valued by its real-cost elastic cut
  /// (`ApertureFcutRelaxOut::null_value_cut`).
  numerical_accept,
};

[[nodiscard]] constexpr auto to_string(ApertureFcutFailure f) noexcept
    -> std::string_view
{
  switch (f) {
    case ApertureFcutFailure::no_state_link:
      return "no fixed state link to relax";
    case ApertureFcutFailure::elastic_not_optimal:
      return "elastic Phase-1 clone not optimal";
    case ApertureFcutFailure::no_link_duals:
      return "no nonzero link dual";
    case ApertureFcutFailure::degenerate:
      return "numerically degenerate cut";
    case ApertureFcutFailure::repeat_cap:
      return "repetition cap aperture_fcut_max_repeats reached";
    case ApertureFcutFailure::numerical_accept:
      return "repair within the tolerance floor (NUMERICAL_ACCEPT)";
  }
  return "unknown";
}

/// Repetition margin of an aperture feasibility cut
/// (`aperture_fcut_eps`, PLP FactEPS style).
///
/// The margin is applied only to a REPEATED cut: the new cut must be
/// near-identical to the previous cut of the same (scene, phase,
/// aperture) (`aperture_fcut_same`, tolerance `aperture_fcut_repeat_tol`).
/// A cut that changed is a new cut: margin 0 and its same-cut streak
/// restarts at 0.
struct ApertureFcutRelax
{
  /// eps of `aperture_fcut_eps`; 0 = off (no margin, today's cut).
  double eps {0.0};
  /// The previous cut of the triple, rhs WITHOUT its margin; nullptr =
  /// first cut of the triple (never relaxed).
  const SparseRow* previous {nullptr};
  /// Same-cut streak of @p previous (0 = it was itself a new cut).
  int previous_streak {0};
  /// `aperture_fcut_repeat_tol`: max normalised difference
  /// (`aperture_fcut_distance`) for the new cut to count as a repeat.
  double same_tol {default_aperture_fcut_repeat_tol};
  /// Elastic price blend α / base (unset = mean energy weight of the
  /// links); α = 1 is the pure energy price.
  double energy_alpha {1.0};
  std::optional<double> base_cost {};
  /// Second solve of the elastic clone, warm from pass 1
  /// (`sddp_options.elastic_second_pass`; nullopt = single solve).
  std::optional<LPAlgo> second_pass {};
  /// Null feasibility cut at the box edge (`degenerate` /
  /// `no_link_duals` from a SOLVED elastic clone): the source phase's α
  /// column and L, a lower bound of the aperture's cost-to-go Qₖ(x) at
  /// every state (`ApertureDropCutPolicy::lower_bound`).  With both set
  /// the builder returns, in `ApertureFcutRelaxOut::null_value_cut`, the
  /// optimality cut of the SAME elastic solve
  /// (`aperture_null_fcut_value_cut`).  Either unset → no value cut.
  ColIndex alpha_col {unknown_index};
  std::optional<double> value_floor {};
  /// Tolerance floor of the numerical accept (`elastic_tolerance_gap`,
  /// the forward floor): a Phase-1 repair V_unit within
  /// max(c·eps·|rhs|, k·feasible_eps) — c = `forward_roundoff_factor`,
  /// k = `forward_tolerance_factor` — marks the aperture
  /// `numerically_feasible`: no feasibility cut, valued by its
  /// real-cost elastic cut (needs `alpha_col`).  c = k = 0 → never.
  double roundoff_factor {0.0};
  double tolerance_factor {0.0};
  double feasible_eps {0.0};
};

/// What `try_build_aperture_feasibility_cut` did with the relaxation.
struct ApertureFcutRelaxOut
{
  /// Margin added to the returned cut's rhs (0 = not relaxed).
  double margin {0.0};
  /// The new cut matched @p previous within the tolerance.
  bool same {false};
  /// Same-cut streak k of the new cut: previous_streak + 1 when
  /// `same`, else 0.  The margin uses this k.
  int streak {0};
  /// The cut before the margin (set whenever a row was assembled, also
  /// when it was then rejected as degenerate): the next `previous`.
  std::optional<SparseRow> base {};
  /// The feasibility cut is null (`degenerate` / `no_link_duals` with
  /// finite duals: no variation left for the previous phase, typically
  /// the trial state already at the edge of its box): the optimality
  /// cut built from the same elastic solve's value and fixing-row duals
  /// (`aperture_null_fcut_value_cut`), when
  /// `ApertureFcutRelax::alpha_col` / `value_floor` are set.  It is the
  /// optimality cut of the PRICED elastic solve
  /// (`build_aperture_elastic_value_cut`: original objective kept, link
  /// slacks priced at the elastic energy value), so the aperture enters
  /// the expected cut at its operating cost; only when that solve fails
  /// the Phase-1 cut L + V₁ + g(x − x̂) (`aperture_null_fcut_value_cut`).
  std::optional<SparseRow> null_value_cut {};
  /// The Phase-1 repair V of the null cut is within the tolerance floor
  /// (`ApertureFcutRelax::roundoff_factor` / `tolerance_factor`): the
  /// aperture is feasible up to the solver's tolerance.  Log / count
  /// only: the valuation is the same priced elastic cut (V ≈ 0 makes it
  /// the aperture's true cost).
  bool numerically_feasible {false};
  /// The measured repair against the floor (V_unit, |rhs|, floor) when
  /// the tolerance floor is on; for the NUMERICAL_ACCEPT log line.
  ElasticToleranceGap tolerance_gap {};
};

/// Normalised distance between two feasibility cuts `a·x >= ra` and
/// `b·x >= rb`: each cut is divided by the largest |coefficient| of its
/// own row (a cut is invariant to positive scaling), then
///
///     d = max( max_i |âᵢ − b̂ᵢ| ,  |r̂a − r̂b| / max(1, |r̂a|, |r̂b|) )
///
/// over the union of their columns (a column absent from one row is a 0
/// coefficient there).  +inf when either row is empty or not finite.
[[nodiscard]] inline auto aperture_fcut_distance(const SparseRow& a,
                                                 const SparseRow& b) noexcept
    -> double
{
  constexpr double inf = std::numeric_limits<double>::infinity();
  const auto inf_norm = [](const SparseRow& r)
  {
    double m = 0.0;
    for (const auto& [col, v] : r.cmap) {
      m = std::max(m, std::abs(v));
    }
    return m;
  };
  const double sa = inf_norm(a);
  const double sb = inf_norm(b);
  if (!(sa > 0.0) || !(sb > 0.0) || !std::isfinite(sa) || !std::isfinite(sb)
      || !std::isfinite(a.lowb) || !std::isfinite(b.lowb))
  {
    return inf;
  }
  double d = 0.0;
  for (const auto& [col, v] : a.cmap) {
    d = std::max(d, std::abs((v / sa) - (b.get_coeff(col) / sb)));
  }
  for (const auto& [col, v] : b.cmap) {
    if (!a.cmap.contains(col)) {
      d = std::max(d, std::abs(v / sb));
    }
  }
  const double ra = a.lowb / sa;
  const double rb = b.lowb / sb;
  d = std::max(d,
               std::abs(ra - rb) / std::max({1.0, std::abs(ra), std::abs(rb)}));
  return std::isfinite(d) ? d : inf;
}

/// The new cut @p b repeats @p a: `aperture_fcut_distance(a, b) <= tol`
/// (a negative tol counts as 0: exact repeats only).
[[nodiscard]] inline auto aperture_fcut_same(const SparseRow& a,
                                             const SparseRow& b,
                                             double tol) noexcept -> bool
{
  return aperture_fcut_distance(a, b) <= std::max(0.0, tol);
}

/// Intercept of an aperture optimality cut from the clone's objective
/// @p z solved with @p opts: `z` after a vertex solve, lowered by
/// `interior_cut_rel_gap · max(1, |z|)` after an interior one (barrier or
/// the solver default without crossover), whose primal value sits above
/// the LP optimum Q_a(v̂) by the barrier gap.  The same guard as the
/// pure-Benders cut (`guarded_cut_intercept`).
[[nodiscard]] inline auto aperture_cut_intercept(
    double z, const SolverOptions& opts) noexcept -> double
{
  return guarded_cut_intercept(z, is_interior_solve(opts));
}

/// Outward margin added to the rhs r of the k-th repetition of an
/// aperture feasibility cut `Σ πᵢ xᵢ ≥ r`:
///
///     margin = k·eps·max(1, |r|)
///
/// 0 when eps <= 0 (feature off), k <= 0 or r is not finite.  PLP adds
/// `FactEPS·|rhs|` once (plp-agrespd.f:722, :791); here the step grows
/// with the repetition count, so a cut that keeps being re-generated moves
/// outward until the trial state lands strictly inside the aperture's
/// feasible set.  The rhs r already carries the elastic repair
/// `Σ πᵢ Δᵢ = V(x̂)` of the trial state (r = Σ πᵢ x̂ᵢ + V(x̂)), so the
/// repair is not added a second time.  A margin > 0 is a heuristic, not a
/// certified cut: it can remove states that are feasible by less than
/// k·eps·max(1, |r|).
[[nodiscard]] inline auto aperture_fcut_margin(double eps,
                                               int repeat,
                                               double rhs) noexcept -> double
{
  if (!(eps > 0.0) || !std::isfinite(rhs)) {
    return 0.0;
  }
  const double k = static_cast<double>(std::max(0, repeat));
  return k * eps * std::max(1.0, std::abs(rhs));
}

/// Feasibility cuts allowed per (scene, phase, aperture) under
/// `aperture_fcut_eps > 0`: @p max_repeats when >= 0, else auto = the
/// number of state variables coupling into the phase × 2.
[[nodiscard]] constexpr auto aperture_fcut_repeat_cap(
    int max_repeats, std::size_t n_state) noexcept -> int
{
  return max_repeats >= 0 ? max_repeats : 2 * static_cast<int>(n_state);
}

/// Repeat count from which a proven-infeasible aperture is dumped
/// (LP + trial state) under `aperture_fcut_eps > 0`: @p dump_after when
/// >= 0 (0 = never), else auto = floor(n_state / 2) + 1.
[[nodiscard]] constexpr auto aperture_fcut_dump_threshold(
    int dump_after, std::size_t n_state) noexcept -> int
{
  return dump_after >= 0 ? dump_after : static_cast<int>(n_state / 2) + 1;
}

/// Whether the @p occurrence-th proven infeasibility (1-based) of a
/// (scene, phase, aperture) is dumped: threshold <= occurrence <= cap.
/// Past the cap the aperture is dropped and nothing more is written.
[[nodiscard]] constexpr auto aperture_fcut_repeat_dump_due(int occurrence,
                                                           int threshold,
                                                           int cap) noexcept
    -> bool
{
  return threshold > 0 && occurrence >= threshold && occurrence <= cap;
}

/// Result of a single aperture's clone + update + solve + cut.
struct ApertureCutResult
{
  ApertureUid ap_uid {};
  double weight {0.0};
  bool feasible {false};
  int status {0};
  /// Wall-clock seconds spent in this aperture's resolve (memo-hit
  /// duplicates inherit the original solve's value).
  /// Lets the failure log tell a real time-limit hit apart from other
  /// non-optimal outcomes that share a status code.
  double solve_s {0.0};
  /// Time limit of the first solve (failed apertures): `aperture_timeout`
  /// or the adaptive warm limit (`aperture_timeout_barrier_factor`);
  /// 0 = not recorded (the caller's `aperture_timeout` applies).
  double effective_limit_s {0.0};
  /// The first solve was abandoned / non-optimal (not proven infeasible,
  /// not timed out) and was retried once cold (basis cleared, barrier +
  /// crossover).  `feasible` is the retry's outcome.
  bool retried_cold {false};
  /// `aperture_rescue = numerics`: the rescue solve reached an optimum.
  bool rescued {false};
  /// `aperture_timeout_retry = elastic`: the solve timed out and its
  /// elastic retry decided the aperture (`cut` is the elastic value cut:
  /// exact with zero slack, an under-estimate with positive slack; on
  /// the staged feasibility-cut route a positive slack takes that path).
  bool timeout_rescued {false};
  /// Failure kind decided in the chunk task (`ApertureFailureEvent::kind`);
  /// empty for a feasible aperture, `feasible_elastic` for one valued by
  /// its null-fcut value cut (`sddp_aperture_null_fcut_as_feasible`).
  std::string_view failure_kind {};
  std::optional<SparseRow> cut {};
  /// `aperture_infeasibility = feasibility_cut` only: the solve was
  /// proven infeasible and an elastic feasibility cut was attempted.
  bool fcut_attempted {false};
  /// The elastic feasibility cut, set when
  /// `fcut_attempted` produced a usable (non-empty) row.
  std::optional<SparseRow> fcut {};
  /// Why `fcut_attempted` gave no cut (the aperture then falls back to
  /// drop-and-renormalise).  Unset when the cut was built.
  std::optional<ApertureFcutFailure> fcut_failure {};
  /// `aperture_fcut_eps`: outward margin added to the cut's rhs (0 when
  /// off or the cut is not a repeat of the previous one).
  double fcut_margin {0.0};
  /// `aperture_fcut_eps`: the cut before its margin (also when it was
  /// rejected as degenerate) and its same-cut streak, stored by the
  /// caller as the triple's next `previous`.
  std::optional<SparseRow> fcut_base {};
  int fcut_streak {0};
  /// The real-cost elastic value cut (`build_aperture_elastic_value_cut`)
  /// of a failed aperture left without a feasibility cut: built under
  /// `aperture_failure_value = elastic`, and always for an
  /// `unrecoverable` aperture.
  std::optional<SparseRow> elastic_value_cut {};
  /// No feasibility cut can recover this failed aperture (feasibility
  /// cuts active, none built, and not in the soft window
  /// `aperture_fcut_after_drops`: repeat cap, unbuildable / null cut,
  /// timed out, abandoned, non-optimal).  It is valued by
  /// `elastic_value_cut` whatever `aperture_failure_value` says; the
  /// `wettest` / drop rules apply only while fcuts are in progress.
  bool unrecoverable {false};
  /// NUMERICAL_ACCEPT: the aperture was declared infeasible but its
  /// elastic repair is within the tolerance floor; `cut` is its
  /// real-cost elastic value cut (counted per aperture).
  bool numerical_accept {false};
};

/// `failure_kind` of a proven-infeasible aperture whose feasibility cut
/// was null and that is valued by the optimality cut of the same
/// elastic solve (`sddp_aperture_null_fcut_as_feasible`).
inline constexpr std::string_view aperture_feasible_elastic_kind =
    "feasible_elastic";

/// The result of a proven-infeasible aperture whose elastic feasibility
/// cut is null (no state variation left at the box edge), valued by the
/// optimality cut @p value_cut of the SAME elastic solve
/// (`aperture_null_fcut_value_cut`).  The aperture counts as FEASIBLE:
/// its cut enters the cell's expected cut at its own full probability
/// @p weight like a solved aperture — no `wettest` mass transfer, not a
/// drop, not an infeasibility for the drop tracker (kind
/// `feasible_elastic`, kept for the logs).
[[nodiscard]] inline auto sddp_aperture_null_fcut_as_feasible(
    ApertureUid ap_uid, double weight, double solve_s, SparseRow value_cut)
    -> ApertureCutResult
{
  return ApertureCutResult {
      .ap_uid = ap_uid,
      .weight = weight,
      .feasible = true,
      .status = 0,
      .solve_s = solve_s,
      .failure_kind = aperture_feasible_elastic_kind,
      .cut = std::move(value_cut),
  };
}

// ─── Aperture feasibility cuts ─────────────────────────────────

/// In/out record for `aperture_infeasibility = feasibility_cut`.
///
/// Passed to `solve_apertures_for_phase`: every aperture that is PROVEN
/// infeasible (status 2 — a time-out or an abandoned solve proves
/// nothing) gets an elastic Phase-1 clone and a Benders feasibility cut
/// (`build_aperture_feasibility_cut`).  The cuts are returned here, NOT
/// installed: the caller stages them and commits them on phase s-1 at the
/// iteration boundary (`feasibility_cut`), or installs them at once and
/// re-forwards the scene (`feasibility_cut_reforward`).
struct ApertureFeasibilityCuts
{
  /// One feasibility cut of a distinct proven-infeasible aperture.
  struct Entry
  {
    ApertureUid aperture_uid {};
    SparseRow cut {};
    /// `aperture_fcut_eps` margin already added to `cut.lowb`.
    double margin {0.0};
  };

  /// In: elastic slack penalty (`elastic_penalty × phase discount`, the
  /// forward elastic path's pricing).  The cut is homogeneous in the
  /// slack prices only up to the relative weights between links.
  double elastic_penalty {1.0};
  /// In: `aperture_fcut_after_drops` — an aperture gets a cut only once
  /// it has been dropped (as proven infeasible) this many times in this
  /// (scene, phase); 0 → from its first infeasibility.
  int after_drops {0};
  /// In: `aperture_infeasibility = feasibility_cut_reforward` — the
  /// caller installs the cuts at once and re-solves the cell (only the
  /// log wording changes here).
  bool reforward {false};
  /// In: apertures of this (scene, phase) already switched to cuts
  /// (`ApertureDropTracker::hard_apertures`, filled by
  /// `solve_apertures_for_phase` from its drop tracker).
  std::vector<Uid> hard_apertures {};

  [[nodiscard]] bool is_hard(Uid aperture_uid) const noexcept
  {
    return after_drops <= 0
        || std::ranges::contains(hard_apertures, aperture_uid);
  }

  /// In: `aperture_fcut_eps` (0 = off: no margin, no repetition cap).
  double relax_eps {0.0};
  /// In: `aperture_fcut_repeat_tol`.
  double relax_same_tol {default_aperture_fcut_repeat_tol};
  /// In: previous un-margined cut + same-cut streak of every aperture of
  /// this (scene, phase) that had one (`ApertureDropTracker::last_fcuts`).
  std::vector<std::pair<Uid, ApertureLastFcut>> last_cuts {};

  /// The previous cut of @p aperture_uid, nullptr when none.
  [[nodiscard]] const ApertureLastFcut* last_cut(
      Uid aperture_uid) const noexcept
  {
    const auto it = std::ranges::find(
        last_cuts, aperture_uid, &std::pair<Uid, ApertureLastFcut>::first);
    return it == last_cuts.end() ? nullptr : &it->second;
  }
  /// In: `aperture_fcut_max_repeats` (-1 = auto = 2·(state variables)).
  int relax_max_repeats {-1};
  /// In: elastic price blend (`sddp_options.elastic_energy_alpha` /
  /// `elastic_base_cost`), as in the forward elastic solve.
  double elastic_energy_alpha {1.0};
  std::optional<double> elastic_base_cost {};
  /// In: second solve of the elastic clone
  /// (`sddp_options.elastic_second_pass`; nullopt = single solve).
  std::optional<LPAlgo> elastic_second_pass {};
  /// In: the tolerance floor factors (`forward_roundoff_factor` /
  /// `forward_tolerance_factor`, which govern the apertures too): a
  /// Phase-1 repair within that floor is a NUMERICAL_ACCEPT — no
  /// feasibility cut, the aperture is valued by its real-cost elastic
  /// cut.
  double tolerance_roundoff_factor {0.0};
  double tolerance_factor {0.0};
  /// In: (aperture, k) snapshot of the repetition counters of this
  /// (scene, phase) (`ApertureDropTracker::infeasible_repeats`, filled
  /// by `solve_apertures_for_phase` when `relax_eps > 0`).
  std::vector<std::pair<Uid, int>> repeats {};

  [[nodiscard]] bool relax_enabled() const noexcept { return relax_eps > 0.0; }

  /// k of @p aperture_uid (0 when never infeasible before).
  [[nodiscard]] int repeat_count(Uid aperture_uid) const noexcept
  {
    const auto it =
        std::ranges::find(repeats, aperture_uid, &std::pair<Uid, int>::first);
    return it == repeats.end() ? 0 : it->second;
  }

  /// Out: one cut per distinct proven-infeasible aperture (in-chunk
  /// duplicates of the same aperture uid are collected once).
  std::vector<Entry> cuts {};
  /// Out: proven-infeasible apertures whose cut could not be built; they
  /// fall back to drop-and-renormalise (one WARNING each, with reason).
  int n_unusable {0};
  /// Out: apertures of this (scene, phase) accepted as numerically
  /// feasible (NUMERICAL_ACCEPT: repair within the tolerance floor,
  /// valued by the real-cost elastic cut, no feasibility cut).
  int numerical_accepts {0};
};

/// In/out record of `aperture_drop_weighting`: how the expected
/// optimality cut of a (scene, phase) cell is built when some of its
/// apertures were dropped (see `ApertureDropWeighting`).
struct ApertureDropCutPolicy
{
  /// In: the weighting rule.
  ApertureDropWeighting weighting {ApertureDropWeighting::lower_bound};
  /// In: L [$, physical], a lower bound on EVERY aperture's cost-to-go
  /// Qₖ(x) at every state (`aperture_cut_floor`: 0 under the
  /// `alpha_floor_mode = auto` proof; `alpha_min` only with the
  /// `aperture_drop_floor_alpha_min` opt-in).  nullopt / not finite →
  /// `lower_bound` falls back to skipping the cut.
  std::optional<double> lower_bound {};
  /// Out: what was done (`none` when nothing was dropped, or when a
  /// feasibility cut replaced the cell's optimality cut).  A `skipped*`
  /// outcome means the caller must install NO optimality cut (and no
  /// Benders fallback cut) for the cell in this iteration.
  ApertureDropCutOutcome outcome {ApertureDropCutOutcome::none};
  /// In (`aperture_fcut_cell_cut = lower_bound`): a cell whose infeasible
  /// apertures produced feasibility cuts ALSO gets the
  /// probability-preserving optimality cut (under `lower_bound`
  /// weighting, outside the re-forward mode, with a finite floor); the
  /// infeasible apertures' mass enters at the floor like a drop.
  bool cut_with_feasibility_cuts {false};

  /// In: `aperture_failure_value` — how an aperture that stays failed is
  /// valued before it falls back to the drop (`drop_weighting` = today).
  ApertureFailureValue failure_value {ApertureFailureValue::drop_weighting};
  /// In (`wettest`): the phase's aperture list in WETNESS order, wettest
  /// → driest (`Phase.apertures` as written, before `num_apertures` and
  /// `aperture_solve_order`).  An aperture's wetness rank is its position
  /// here, NEVER its position in the solve order handed to
  /// `solve_apertures_for_phase` (`aperture_solve_order = reverse`, the
  /// default, solves the driest first).  Empty = the order of the
  /// aperture definitions (the implicit "every definition" list).
  std::span<const Uid> wetness_order {};
  /// In (`wettest`): the phase's wetness index over @ref wetness_order
  /// (`PhaseLP::aperture_wet_order`); the rank of entry
  /// `wetness_order[wet_order[r]]` is r.  Empty = the list order.
  std::span<const std::size_t> wet_order {};
  /// In (`elastic`): slack price of the elastic value solve, in the
  /// `elastic_value_solve` / `relax_fixed_state_variable` convention.
  double elastic_value_penalty {1.0};
  /// In (`elastic`): energy share α and uniform base of the slack price
  /// (`sddp_options.elastic_energy_alpha` / `elastic_base_cost`, unset =
  /// mean energy weight of the links), as in the forward elastic solve.
  double elastic_energy_alpha {1.0};
  std::optional<double> elastic_base_cost {};
  /// In (`elastic`): second solve of the elastic clone
  /// (`sddp_options.elastic_second_pass`; nullopt = single solve).
  std::optional<LPAlgo> elastic_second_pass {};
  /// In: the target cell's future cost is still at the bootstrap pin
  /// without a non-negativity proof (`target_future_cost_pinned`): its
  /// per-aperture cuts are not valid, so none is remembered as the
  /// `stale` value of a later failure (the caller installs no cut).
  bool target_alpha_pinned {false};
  /// In (`elastic`, `stale`): (aperture, last optimality cut) of the
  /// cell (`ApertureDropTracker::last_value_cuts`).
  std::vector<std::pair<Uid, SparseRow>> stale_cuts {};
  /// Out: failed apertures valued by an elastic solve / a stale cut
  /// (kept at full probability, not counted as dropped).
  int n_valued_elastic {0};
  int n_valued_stale {0};
  /// Out (`wettest`): failed apertures whose probability was transferred
  /// onto the next wetter feasible aperture of the cell (kept at full
  /// probability, no new cut row).
  int n_valued_wettest {0};

  [[nodiscard]] bool values_failures() const noexcept
  {
    return failure_value != ApertureFailureValue::drop_weighting;
  }

  /// The stale cut of @p aperture_uid, nullptr when none.
  [[nodiscard]] const SparseRow* stale_cut(Uid aperture_uid) const noexcept
  {
    const auto it = std::ranges::find(
        stale_cuts, aperture_uid, &std::pair<Uid, SparseRow>::first);
    return it == stale_cuts.end() ? nullptr : &it->second;
  }

  [[nodiscard]] constexpr bool skipped() const noexcept
  {
    return outcome == ApertureDropCutOutcome::skipped
        || outcome == ApertureDropCutOutcome::skipped_no_bound;
  }
};

/// Floor L of the failed apertures' mass in the probability-preserving
/// cut: a lower bound of EVERY aperture's cost-to-go Qₖ(x), per
/// aperture and at every state — not a bound on the expectation.
///
/// - @p future_cost_nonnegative: `alpha_floor_mode = auto` proved every
///   cost term after the source phase non-negative (#947), so Qₖ ≥ 0
///   for each k → L = 0.
/// - @p alpha_min, only with @p use_alpha_min (`sddp_options.
///   aperture_drop_floor_alpha_min`, default false): `alpha_min` bounds
///   α, the EXPECTED cost-to-go Σ pₖ Qₖ, not each Qₖ (two apertures at
///   0.5 with Q = 0 and 100: α ≥ 50 holds, yet charging the dropped cheap
///   one 50 gives 75 > 50), so it is an explicit opt-in.
///
/// The larger of the floors that hold; nullopt when none does (the cut
/// is skipped).
[[nodiscard]] constexpr auto aperture_cut_floor(
    bool future_cost_nonnegative,
    bool use_alpha_min,
    std::optional<double> alpha_min) noexcept -> std::optional<double>
{
  std::optional<double> floor;
  if (use_alpha_min) {
    floor = alpha_min;
  }
  if (future_cost_nonnegative) {
    floor = std::max(floor.value_or(0.0), 0.0);
  }
  return floor;
}

/// `aperture_failure_value = wettest`: the wetness rank of aperture
/// @p uid — its position in @p wetness_order (the phase's wettest →
/// driest `Phase.apertures`), or, when that list is empty, in
/// @p aperture_defs (the implicit "every definition" list).  An aperture
/// absent from the list ranks driest (the list size): it is never taken
/// as a filler of a listed aperture.
///
/// The rank never comes from the order the apertures are SOLVED in:
/// `aperture_solve_order` (default `reverse`) reorders that list for the
/// warm chain, and a rank read from it would fill a failure with the
/// cut of a DRIER aperture (invalid: c_d ≤ Q_k does not follow).
///
/// With a wetness index @p wet_order (`aperture_order = auto`, a full
/// index over @p wetness_order) the rank is the position of the entry's
/// list position inside the index.
[[nodiscard]] constexpr auto aperture_wetness_position(
    std::span<const Uid> wetness_order,
    std::span<const Aperture> aperture_defs,
    Uid uid,
    std::span<const std::size_t> wet_order = {}) noexcept -> std::size_t
{
  if (!wetness_order.empty()) {
    const auto pos = static_cast<std::size_t>(std::ranges::distance(
        wetness_order.begin(), std::ranges::find(wetness_order, uid)));
    if (pos < wetness_order.size() && wet_order.size() == wetness_order.size())
    {
      return static_cast<std::size_t>(std::ranges::distance(
          wet_order.begin(), std::ranges::find(wet_order, pos)));
    }
    return pos;
  }
  return static_cast<std::size_t>(std::ranges::distance(
      aperture_defs.begin(),
      std::ranges::find(aperture_defs, uid, &Aperture::uid)));
}

/// `aperture_failure_value = wettest`: the transfer target of ONE failed
/// aperture.
///
/// @p feasible_positions holds, for every aperture of the cell that
/// solved optimal in this pass (with a cut), its wetness rank
/// (`aperture_wetness_position`: position in the phase's
/// `Phase.apertures`, which `plp2gtopt` sorts wettest → driest — not in
/// the `aperture_solve_order` the cell was solved in).
/// @p failed_position is the failed aperture's rank in that list.
///
/// Returns the index into @p feasible_positions of the feasible aperture
/// with the GREATEST rank strictly smaller than @p failed_position: the
/// nearest feasible proxy on the WET side of the ordered wetness list,
/// skipping wetter positions up from the failure until the first
/// feasible one above it.  nullopt when no feasible aperture is wetter
/// than the failed one (it is the cell's wettest, or no aperture solved
/// at all): the caller keeps the `stale`, then `drop_weighting` fallback.
///
/// Owner rule (2026-12-12): a proven-infeasible aperture k TRANSFERS its
/// whole probability p_k onto that target's cut weight (no new row; the
/// cell keeps its full mass).  Under-estimator only where the cost-to-go
/// is non-increasing in the inflow (free disposal of water: an uncapped,
/// uncosted spill): then for t WETTER than k c_t(x) ≤ Q_t(x) ≤ Q_k(x)
/// wherever Q_k is finite (Q_k = +∞ where k is infeasible).  gtopt does
/// not guarantee it: a spill O&M cost, a capped spillway or spill only
/// at vmax can make extra water costly (forced turbining at a negative
/// CMg), and the transferred value may then exceed Q_k by up to that
/// disposal cost.  It is a modelling proxy, not a proven bound.  Improvement
/// over the 1.4.0 wet fill: that one valued EVERY failure with the cut of the
/// wettest feasible aperture of the cell; the nearest wetter feasible aperture
/// carries a higher (tighter) valid cut, so the cell's lower bound is at least
/// as good. The infeasibility itself is still carried by the aperture's
/// feasibility cut.
[[nodiscard]] constexpr auto next_wetter_feasible_aperture_target(
    std::span<const std::size_t> feasible_positions,
    std::size_t failed_position) noexcept -> std::optional<std::size_t>
{
  std::optional<std::size_t> target;
  for (std::size_t i = 0; i < feasible_positions.size(); ++i) {
    const auto pos = feasible_positions[i];
    if (pos < failed_position
        && (!target.has_value() || pos > feasible_positions[*target]))
    {
      target = i;
    }
  }
  return target;
}

/// A failed aperture whose solve was PROVEN infeasible (not timed out,
/// abandoned or non-optimal): the only failure `wettest` transfers
/// probability mass from.  Same rule as the `aperture_failure_value`
/// logging of a valued failure.
/// Owner rule: a failed aperture no feasibility cut can recover — fcuts
/// active (@p fcuts_active), none built (@p fcut_built false), and not a
/// proven infeasibility still in the soft window (@p proven_infeasible
/// and not @p is_hard) — takes the real-cost elastic value cut whatever
/// `aperture_failure_value` says.  Timed-out / abandoned / non-optimal
/// solves (never proven infeasible) are unrecoverable at once.
[[nodiscard]] constexpr bool sddp_aperture_unrecoverable(bool fcuts_active,
                                                         bool fcut_built,
                                                         bool proven_infeasible,
                                                         bool is_hard) noexcept
{
  return fcuts_active && !fcut_built && !(proven_infeasible && !is_hard);
}

[[nodiscard]] inline bool sddp_aperture_proven_infeasible(
    const ApertureCutResult& result) noexcept
{
  return result.failure_kind.starts_with("infeasible")
      || (result.failure_kind.empty() && result.status == 2);
}

/// `aperture_cuts` index and uid of an aperture that solved optimal
/// (`aperture_failure_value = wettest`; its wetness rank is kept apart,
/// in the span `next_wetter_feasible_aperture_target` reads).
struct SddpApertureFeasible
{
  std::size_t cut_index {0};
  ApertureUid uid {};
};

// ── `aperture_failure_value = wettest` ──────────────────────────────
// Every PROVEN-infeasible failure k of the cell TRANSFERS its whole
// probability p_k to the nearest FEASIBLE aperture on the WET side of
// the ordered wetness list (the first feasible one above k in the
// wettest → driest `Phase.apertures` order): the target cut's weight
// absorbs p_k, no new row is pushed and the cell keeps its full mass.
// Several failures may collapse into one target, their weights
// accumulating there.  Under free disposal of water (cost-to-go
// non-increasing in the inflow), c_t(x) ≤ Q_t(x) ≤ Q_k(x) for t wetter
// than k and the transferred expectation stays below the true cell
// cost-to-go; gtopt's spill costs / capped spillways can break that by
// up to the disposal cost of the extra water (a proxy, not a proven
// bound) — and it is tighter than the 1.4.0 wet fill, which
// valued every failure with the cut of the WETTEST feasible aperture;
// the nearest wetter one carries a higher valid cut.  The infeasibility
// itself is carried by the feasibility cut.  When no feasible aperture
// is wetter than k: stale, then drop_weighting (an aperture with a
// feasibility cut keeps its mass at the floor of
// `aperture_fcut_cell_cut`, as before).  One INFO line (transfers) and
// one WARNING line (fallback) per cell and iteration.
//
// Template on the failure handler so the collector's lambda stays
// private to sddp_aperture.cpp while the transfer rule itself is
// unit-testable (a mock handler records the targets).
template<typename HandleFailed>
void sddp_aperture_fill_wettest(std::vector<ApertureCutResult>& deferred,
                                std::span<const Uid> wetness_order,
                                std::span<const Aperture> aperture_defs,
                                std::span<const std::size_t> feasible_positions,
                                std::span<const SddpApertureFeasible> feasible,
                                IterationIndex iteration_index,
                                SceneUid scene_uid_val,
                                PhaseUid phase_uid_val,
                                const HandleFailed& handle_failed_aperture,
                                std::span<const std::size_t> wet_order = {})
{
  // One log entry per transfer target: the failed uids that collapsed
  // onto it, in first-transfer order.
  struct Transfer
  {
    ApertureUid target_uid {};
    std::vector<ApertureUid> failed_uids {};
  };
  std::vector<Transfer> transfers;
  std::vector<ApertureUid> untransferred_uids;
  std::vector<ApertureUid> listed;
  // Uids whose mass already moved: a memo-hit duplicate copies its
  // original's result (same uid, same target) and must NOT accumulate
  // again — one transfer per distinct uid, like the `listed` log guard.
  std::vector<ApertureUid> transferred_uids;
  for (auto& result : deferred) {
    // Only a PROVEN infeasibility transfers its mass: a timed-out,
    // abandoned or non-optimal solve keeps its own handling (dropped, a
    // solver failure, never an infeasibility).
    if (!sddp_aperture_proven_infeasible(result)) {
      handle_failed_aperture(result, std::nullopt);
      continue;
    }
    const auto target = next_wetter_feasible_aperture_target(
        feasible_positions,
        aperture_wetness_position(
            wetness_order, aperture_defs, result.ap_uid, wet_order));
    if (target.has_value()
        && std::ranges::contains(transferred_uids, result.ap_uid))
    {
      // memo-hit duplicate of an already-transferred aperture: its
      // listing shares the original's transfer, nothing moves again.
      continue;
    }
    if (!std::ranges::contains(listed, result.ap_uid)) {
      listed.push_back(result.ap_uid);
      if (target.has_value()) {
        transferred_uids.push_back(result.ap_uid);
        const auto tuid = feasible[*target].uid;
        const auto it =
            std::ranges::find(transfers, tuid, &Transfer::target_uid);
        if (it != transfers.end()) {
          it->failed_uids.push_back(result.ap_uid);
        } else {
          transfers.push_back(
              Transfer {.target_uid = tuid, .failed_uids = {result.ap_uid}});
        }
      } else {
        untransferred_uids.push_back(result.ap_uid);
      }
    }
    handle_failed_aperture(result,
                           target.transform([&feasible](std::size_t i)
                                            { return feasible[i].cut_index; }));
  }
  const auto uid_list = [](std::span<const ApertureUid> uids)
  {
    std::string out;
    for (const auto uid : uids) {
      out += std::format("{}a{}", out.empty() ? "" : ", ", uid);
    }
    return out;
  };
  for (const auto& transfer : transfers) {
    SPDLOG_INFO(
        "{}: aperture(s) {} infeasible → probability transferred to "
        "the next wetter feasible aperture a{} "
        "(aperture_failure_value = wettest)",
        sddp_log("Aperture",
                 gtopt::uid_of(iteration_index),
                 scene_uid_val,
                 phase_uid_val),
        uid_list(transfer.failed_uids),
        transfer.target_uid);
  }
  if (!untransferred_uids.empty()) {
    SPDLOG_WARN(
        "{}: aperture(s) {} failed with no feasible aperture wetter "
        "than them: falling back to stale, then drop_weighting "
        "(aperture_failure_value = wettest)",
        sddp_log("Aperture",
                 gtopt::uid_of(iteration_index),
                 scene_uid_val,
                 phase_uid_val),
        uid_list(untransferred_uids));
  }
}

/// The probability-preserving expected cut of a (scene, phase) cell
/// with failed apertures (`aperture_drop_weighting = lower_bound`).
///
/// @p cuts are the Benders cuts cₖ(x) of the FEASIBLE apertures (α
/// coefficient 1 each, physical row space of the source phase) and
/// @p weights their ORIGINAL probabilities pₖ (NOT normalised over the
/// feasible set).  @p failed_weight is P_D, the summed probability of
/// the failed apertures (dropped: infeasible, timed out, abandoned,
/// non-optimal; or infeasible with a feasibility cut), and @p floor is
/// L, a lower bound of EVERY aperture's cost-to-go Qₖ(x) at every state.
/// With P = Σ_F pₖ + P_D the result is
///
///   α ≥ Σ_{k∈F} (pₖ/P) cₖ(x) + (P_D/P)·L
///
/// (α coefficient exactly 1).  Under the expected-value measure the true
/// cost-to-go is Q(x) = Σₖ (pₖ/P) Qₖ(x); cₖ ≤ Qₖ for k ∈ F (Benders
/// cuts are valid) and L ≤ Qₖ for k ∈ D wherever Qₖ is finite (Qₖ = +∞
/// where aperture k is infeasible), so the cut is ≤ Q(x) at every x: a
/// valid under-estimator.  Renormalising over F instead is not.  An
/// empty row when @p cuts is empty or P ≤ 0.
[[nodiscard]] auto probability_preserving_aperture_cut(
    std::vector<SparseRow> cuts,
    std::vector<double> weights,
    double failed_weight,
    double floor,
    ColIndex alpha_col) -> SparseRow;

/// Build the Benders feasibility cut of ONE infeasible aperture LP.
///
/// Clones @p aperture_li (never modified), relaxes every fixed incoming
/// state column with a penalised slack pair (`elastic_filter_solve`,
/// Chinneck Phase-1: original objective zeroed), solves it with crossover
/// (vertex row duals) and builds the α-free cut
///   `Σ πᵢ xᵢ ≥ Σ πᵢ clamp(v̂ᵢ + Δᵢ)`
/// over every link with a nonzero fixing-row dual, in the source phase's
/// physical state space (`source_col`), so it installs unchanged on
/// phase s-1.
///
/// Validity: with Phase-1 value `V(x) = min Σ c(s⁺ + s⁻)` and fixing-row
/// dual `y`, `V(x) ≥ V(x̂) + y(x − x̂)` (convexity) and `x` feasible ⇔
/// `V(x) = 0` give `−y·x ≥ V(x̂) − y·x̂`; at the vertex optimum
/// `Σ πᵢ Δᵢ = V(x̂)` (π = −y, complementary slackness on the slacks), so
/// the row is exactly the classical feasibility cut.  The per-link clamp
/// to the source box only moves the RHS toward the achievable range
/// (loosens).  The cut carries no α and no cost, so `cost_factor`,
/// `scale_objective` and the scene probability never enter it.
///
/// @param aperture_li   Aperture clone (aperture data applied, incoming
///                      state fixed at the trial).
/// @param links         State links whose `dependent_col` indexes
///                      @p aperture_li and whose `source_col` /
///                      `state_var` belong to phase s-1.
/// @param elastic_penalty Slack penalty.
/// @param opts          Solver options (crossover is forced to primal).
/// @param cut_coeff_eps Coefficient filter.
/// @return The cut, or nullopt when no link is relaxable, the elastic
///         clone is not optimal (infeasibility not rooted in the state),
///         or every coefficient / slack activation was filtered.
[[nodiscard]] auto build_aperture_feasibility_cut(
    const LinearInterface& aperture_li,
    std::span<const StateVarLink> links,
    double elastic_penalty,
    const SolverOptions& opts,
    double cut_coeff_eps) -> std::optional<SparseRow>;

/// Same as `build_aperture_feasibility_cut`, reporting why no cut was
/// built (drives the drop-and-renormalise fallback and its WARNING).
///
/// @p relax adds the `aperture_fcut_eps` repetition margin
/// (`aperture_fcut_margin`, k = same-cut streak) to the rhs when the
/// new cut repeats `relax.previous` within `relax.same_tol`; with it a
/// cut whose separation alone is below @p cut_coeff_eps is kept when
/// separation + margin clears it.  @p relax_out (optional) receives the
/// margin, the streak and the un-margined cut.
[[nodiscard]] auto try_build_aperture_feasibility_cut(
    const LinearInterface& aperture_li,
    std::span<const StateVarLink> links,
    double elastic_penalty,
    const SolverOptions& opts,
    double cut_coeff_eps,
    const ApertureFcutRelax& relax = {},
    ApertureFcutRelaxOut* relax_out = nullptr)
    -> std::expected<SparseRow, ApertureFcutFailure>;

/// Optimality cut of a proven-infeasible aperture whose feasibility cut
/// is null, built from the SAME solved elastic Phase-1 clone (no second
/// solve):
///
///     α − Σᵢ gᵢ xᵢ ≥ L + V₁(x̂) − Σᵢ gᵢ x̂ᵢ,   gᵢ = yᵢ / col_scale(depᵢ)
///
/// V₁ = the clone's optimum (objective zeroed: the VOLL-priced state
/// repair only, in the objective's physical units — cost_factor folded,
/// × scale_objective, never ÷ κ), yᵢ the dual of link i's fixing row,
/// x̂ the trial state (+ the clone's box-edge nudge, if any), L
/// (@p floor) a lower bound of the aperture's cost-to-go Qₖ at every
/// state.  Valid: V₁ is convex in the trial state and 0 at every state
/// of the box where the aperture is feasible (dep = x, slacks 0), so
/// the cut is ≤ L ≤ Qₖ(x) there and Qₖ = +∞ elsewhere.  It carries no
/// operating cost (Phase-1 objective): only the floor plus the priced
/// repair.  nullopt when V₁, L or a dual is not finite.
[[nodiscard]] auto aperture_null_fcut_value_cut(
    LinearInterface& clone,
    std::span<const StateVarLink> links,
    std::span<const RelaxedVarInfo> link_infos,
    ColIndex alpha_col,
    double floor,
    double cut_coeff_eps) -> std::optional<SparseRow>;

/// `aperture_failure_value = elastic`: the optimality cut of a failed
/// aperture from its elastic relaxation (`elastic_value_solve`: state
/// links relaxed with slacks priced at their absolute VOLL-equivalent
/// energy cost `elastic_value_price`, α-blended within those units with
/// b = @p base_cost or, unset, `mean_value_energy_weight(links)`;
/// @p penalty only for links without `value_cost_ref`, i.e. test
/// fixtures; original objective kept):
///
///     α − Σᵢ gᵢ xᵢ ≥ V_el − Σᵢ gᵢ x̂ᵢ,   gᵢ = yᵢ / col_scale(depᵢ)
///
/// with V_el the clone's optimum (physical) and yᵢ the dual of link i's
/// fixing row.  Valid: V_el(x) ≤ Qₖ(x) wherever Qₖ is finite, and V_el
/// is convex in the trial state.  nullopt when no link is relaxable, the
/// clone is not optimal, or a dual / the value is not finite.
[[nodiscard]] auto build_aperture_elastic_value_cut(
    const LinearInterface& aperture_li,
    std::span<const StateVarLink> links,
    ColIndex alpha_col,
    double penalty,
    const SolverOptions& opts,
    double cut_coeff_eps,
    double energy_alpha = 1.0,
    std::optional<double> base_cost = {},
    std::optional<LPAlgo> second_pass = {}) -> std::optional<SparseRow>;

/// The value cut of an already solved real-cost elastic clone @p sol
/// (`elastic_accept_solve`), same row as `build_aperture_elastic_value_cut`
/// builds from its own solve.  nullopt when a dual / the value is not
/// finite.
[[nodiscard]] auto aperture_elastic_value_cut_from(
    ElasticAcceptSolution& sol,
    std::span<const StateVarLink> links,
    ColIndex alpha_col,
    double cut_coeff_eps) -> std::optional<SparseRow>;

/// Largest slack activation (LP-raw sup + sdn) over the relaxed links of
/// a solved real-cost elastic clone: 0 means the elastic optimum is a
/// solution of the un-relaxed aperture LP.
[[nodiscard]] auto elastic_accept_max_slack_raw(
    const ElasticAcceptSolution& sol) -> double;

/// Solver options of the `aperture_timeout_retry = elastic` solve: a cold
/// barrier + primal crossover (forced over a `.prm` LPMethod), presolve
/// on, no advanced basis, within a fresh @p aperture_timeout window
/// (unchanged when it is not positive).
[[nodiscard]] constexpr auto aperture_timeout_elastic_options(
    SolverOptions opts, double aperture_timeout) noexcept -> SolverOptions
{
  opts.algorithm = LPAlgo::barrier;
  opts.crossover = CrossoverMode::primal;
  opts.force_barrier_crossover = true;
  opts.presolve = true;
  opts.advanced_basis = false;
  if (aperture_timeout > 0.0) {
    opts.time_limit = aperture_timeout;
  }
  return opts;
}

/// Test hook: the next @p n backward aperture FIRST solves (process-
/// wide, any thread) are treated as a time-out at `aperture_timeout`
/// whatever the solver returned, so the `aperture_timeout_retry` paths
/// can be exercised on small LPs.  0 (the default) = off.  Never set
/// outside tests.
void set_aperture_forced_timeouts_for_testing(int n) noexcept;

/// Consume one forced time-out of `set_aperture_forced_timeouts_for_testing`
/// (false when none is left).
[[nodiscard]] bool consume_aperture_forced_timeout() noexcept;

/// Why a non-feasible aperture solve failed, derived from the
/// `LinearInterface::get_status()` code (0 optimal, 1 abandoned,
/// 2 proven infeasible/unbounded, 3 any other non-optimal outcome) and
/// the measured solve time.
enum class ApertureFailureKind : std::uint8_t
{
  infeasible,  ///< status 2: proven primal/dual infeasible
  timed_out,  ///< status 1 with the solve reaching the aperture timeout
  abandoned,  ///< status 1 well below the timeout (iteration/objective
              ///< limit, numerical abort, solver exception)
  non_optimal,  ///< status 3 (or unknown) well below the timeout:
                ///< neither optimal nor proven infeasible, e.g. CPLEX
                ///< infeasible-or-unbounded or unscaled infeasibilities
};

/// A failed aperture solve as seen inside its chunk task (after the
/// rescue, when one ran), for `ApertureFailureHooks::on_failure`.
struct ApertureFailureEvent
{
  Uid aperture_uid {unknown_uid};
  /// `timed_out`, `timed_out_after_elastic` (the elastic retry of
  /// `aperture_timeout_retry` failed too), `timed_out_after_rescue` (the
  /// rescue solve hit its own time limit), `abandoned`, `non_optimal`,
  /// `abandoned_after_rescue`, `non_optimal_after_rescue`,
  /// `infeasible_no_fcut` (proven infeasible — status 2, or a time-out
  /// whose elastic retry needed a positive slack — its feasibility cut
  /// could not be built) or `infeasible` (proven infeasible, with a
  /// feasibility cut or dropped by the soft phase).
  std::string_view kind {};
  /// The aperture left the cell without a valid optimality or
  /// feasibility cut (every kind but `infeasible`).
  bool no_valid_cut {false};
  int status {0};
  double solve_s {0.0};  ///< incl. the rescue solve
  double limit_s {0.0};  ///< `aperture_timeout` (0 = none)
  /// Time limit of the FIRST solve: `limit_s`, or the adaptive warm
  /// limit (`aperture_timeout_barrier_factor`).
  double effective_limit_s {0.0};
  std::optional<ApertureFcutFailure> fcut_failure {};
  /// The solver options of the (last) solve.
  const SolverOptions* solver_options {nullptr};
  /// The FIRST solve of this aperture hit `aperture_timeout` (a dump of
  /// it, per `aperture_failure_dump`, is recorded as kind `timed_out`
  /// whatever the elastic retry gave).
  bool timed_out {false};
  /// `aperture_timeout_retry = elastic`: outcome of the elastic retry
  /// (`value_cut`, `feasibility_cut`, `infeasible_no_fcut`, `failed`);
  /// empty when none ran.
  std::string_view elastic_retry {};
  double elastic_retry_s {0.0};  ///< wall seconds of the elastic retry
  /// LP solves of the elastic retry (one barrier + crossover; 0 when it
  /// failed or none ran).
  int elastic_retry_solves {0};
};

/// Rescue mode and failure callback of `solve_apertures_for_phase`.
/// Null (the default) = the legacy cold barrier retry, no callback.
struct ApertureFailureHooks
{
  ApertureRescueMode rescue {ApertureRescueMode::none};
  /// Handling of a timed-out aperture (`aperture_timeout_retry`).  Null
  /// hooks = `none` (dropped).
  ApertureTimeoutRetry timeout_retry {ApertureTimeoutRetry::none};
  /// Rescued / dropped counters (may be null).
  ApertureFailureStats* stats {nullptr};
  /// `aperture_timeout_barrier_factor` k (<= 0 = off): a warm aperture
  /// solve gets `aperture_adaptive_timeout_s(aperture_timeout, k,
  /// T_ref)`.
  double barrier_factor {0.0};
  /// `aperture_timeout_floor`: shortest adaptive limit [s].
  double timeout_floor {default_sddp_aperture_timeout_floor};
  /// The cell's persistent barrier reference T_ref (wall seconds of a
  /// cold barrier + crossover aperture solve, <= 0 = none yet), or null.
  /// Read once on entry and written once after every chunk joined, by
  /// the thread that runs the cell; the chunk tasks share a local atomic
  /// copy (`ApertureBarrierRef`).
  double* barrier_ref_s {nullptr};
  /// `aperture_barrier_after_timeouts` N (<= 0 = off): once the cell has
  /// N warm time-outs, its apertures are solved cold with barrier +
  /// crossover, without trying the dual simplex.
  int barrier_after_timeouts {0};
  /// `aperture_barrier_reset`: a cell past that count tries one warm dual
  /// solve per call; an optimal one clears the count.
  bool barrier_reset {default_sddp_aperture_barrier_reset};
  /// The cell's persistent count of warm time-outs, or null.  Same
  /// protocol as `barrier_ref_s` (read on entry, written after the join;
  /// the chunks share an atomic copy).
  int* warm_timeouts {nullptr};
  /// Called inside the chunk task right after a failed aperture, with
  /// the clone exactly as solved and the state links of the cut.  Runs
  /// concurrently for the chunks of one (scene, phase) and across scenes:
  /// must be thread-safe and must not throw.
  std::function<void(LinearInterface& clone,
                     const ApertureFailureEvent& event,
                     std::span<const StateVarLink> links)>
      on_failure {};
};

/// Slack below a positive @p timeout_s within which a non-optimal stop
/// counts as the time-out: 5 % of the window, but at least two
/// `min_retry_time_slice_s` (and at most half the window).  The fallback
/// cycle of `LinearInterface::resolve` stops once less than
/// `min_retry_time_slice_s` is left, so a solve whose budget ran out can
/// end up to that much short of the limit, with the status of its last
/// attempt (CPLEX status 1, ABORT_TIME_LIM or an aborted fallback):
/// with a fixed 95 % rule a 30 s window gave 28.5 s, and production
/// stops at 28–29 s were reported as `abandoned` ("not the 30.0s
/// timeout").
[[nodiscard]] constexpr double aperture_timeout_slack_s(
    double timeout_s) noexcept
{
  return time_limit_slack_s(timeout_s);
}

/// Classify an aperture failure.  The status code alone cannot tell a
/// time-limit stop apart: CPLEX reports CPX_STAT_ABORT_TIME_LIM through
/// `is_abandoned()` (status 1) while HiGHS' kTimeLimit and CLP's time-limit
/// stop land in the catch-all status 3, and both codes also cover stops
/// that have nothing to do with time (iteration/objective limits,
/// infeasible-or-unbounded, unscaled infeasibilities).  So a status-1/3
/// stop counts as a timeout when the measured solve time reached the
/// positive @p timeout_s less `aperture_timeout_slack_s`, whatever the
/// backend's status code.
[[nodiscard]] constexpr auto classify_aperture_failure(
    int status, double solve_s, double timeout_s) noexcept
    -> ApertureFailureKind
{
  if (status == 2) {
    return ApertureFailureKind::infeasible;
  }
  if (timeout_s > 0.0
      && solve_s >= timeout_s - aperture_timeout_slack_s(timeout_s))
  {
    return ApertureFailureKind::timed_out;
  }
  return status == 1 ? ApertureFailureKind::abandoned
                     : ApertureFailureKind::non_optimal;
}

/// A failed rescue / cold retry of an `abandoned` / `non_optimal`
/// aperture is a time-out (and goes to the elastic retry) when it ran
/// out of its own window (@p rescue_s against @p rescue_limit_s) or the
/// whole aperture used up its window (@p total_s, first solve + retry,
/// against @p timeout_s), whatever the status code; a proof of
/// infeasibility (status 2) never is.  The production case: a CPLEX
/// warm dual stop at 27 s (status 1, abandoned) plus a 3 s rescue that
/// stops at its limit = 30.0 s, logged "abandoned after 30.0s ... not
/// the 30.0s timeout" before this rule.
[[nodiscard]] constexpr bool aperture_retry_timed_out(int retry_status,
                                                      double rescue_s,
                                                      double rescue_limit_s,
                                                      double total_s,
                                                      double timeout_s) noexcept
{
  return retry_status != 2
      && (classify_aperture_failure(retry_status, rescue_s, rescue_limit_s)
              == ApertureFailureKind::timed_out
          || classify_aperture_failure(retry_status, total_s, timeout_s)
              == ApertureFailureKind::timed_out);
}

// ─── Adaptive warm time-out (`aperture_timeout_barrier_factor`) ──────────

/// Time limit of a warm aperture solve: @p aperture_timeout when the
/// adaptive limit is off (@p factor <= 0) or the cell has no barrier
/// reference yet (@p ref_s <= 0); else
/// `max(floor_s, factor * ref_s)`, capped by a
/// positive @p aperture_timeout.
[[nodiscard]] constexpr double aperture_adaptive_timeout_s(
    double aperture_timeout,
    double factor,
    double ref_s,
    double floor_s) noexcept
{
  if (factor <= 0.0 || ref_s <= 0.0) {
    return aperture_timeout;
  }
  const double adaptive = std::max(floor_s, factor * ref_s);
  return aperture_timeout > 0.0 ? std::min(aperture_timeout, adaptive)
                                : adaptive;
}

/// New barrier reference after a cold barrier + crossover solve of
/// @p solve_s seconds: the first measurement sets it, later ones move it
/// halfway (`(old + new) / 2`, an exponential mean of weight 1/2).  The
/// barrier time drifts up as cut rows accumulate, so a plain mean over
/// the run lags; one measurement alone is noisy, because the solve
/// shares the cores with the other cells' warm chains.  Weight 1/2
/// follows a step within two to three measurements and halves a single
/// outlier.  A non-positive @p solve_s leaves @p old_s.
[[nodiscard]] constexpr double aperture_barrier_ref_update(
    double old_s, double solve_s) noexcept
{
  if (solve_s <= 0.0) {
    return old_s;
  }
  return old_s > 0.0 ? 0.5 * (old_s + solve_s) : solve_s;
}

/// The barrier reference of one (scene, phase) cell while its chunks
/// run: every chunk task reads it and notes its barrier solves into it
/// concurrently (lock-free CAS on an atomic double).
class ApertureBarrierRef
{
public:
  explicit ApertureBarrierRef(double initial_s) noexcept
      : m_ref_s_(initial_s)
  {
  }

  [[nodiscard]] double load() const noexcept
  {
    return m_ref_s_.load(std::memory_order_acquire);
  }

  /// Fold one cold barrier + crossover solve time in
  /// (`aperture_barrier_ref_update`).
  void note(double solve_s) noexcept
  {
    double old_s = m_ref_s_.load(std::memory_order_relaxed);
    while (!m_ref_s_.compare_exchange_weak(
        old_s,
        aperture_barrier_ref_update(old_s, solve_s),
        std::memory_order_acq_rel,
        std::memory_order_relaxed))
    {}
  }

private:
  std::atomic<double> m_ref_s_;
};

/// Result of a chunked task (one task can hold N aperture solves under
/// the chunked aperture pass).  At chunk_size=1 each chunk is a 1-element
/// vector — equivalent to the legacy 1-task-per-aperture path.
using ApertureChunkResult = std::vector<ApertureCutResult>;

/// Callback for submitting a chunk task (1..K aperture solves on a
/// shared LP clone) to the SDDP work pool.
///
/// The task body itself is responsible for cloning the phase LP once,
/// iterating its assigned apertures serially with warm-start reuse on
/// the shared clone, and producing one ``ApertureCutResult`` per
/// aperture (in input order, including memo-hit duplicates).  The
/// caller submits all chunks first, then collects every future,
/// enabling parallel execution across chunks.
using ApertureChunkSubmitFunc = std::function<std::future<ApertureChunkResult>(
    const std::function<ApertureChunkResult()>& task)>;

// ─── Core aperture solver ───────────────────────────────────────────────────

/// Solve all apertures for a single phase and return the expected cut.
///
/// For each effective aperture: clones the phase LP, updates flow column
/// bounds to the aperture's source scenario, solves the clone, and builds
/// a Benders cut from the reduced costs.  The probability-weighted average
/// of all feasible aperture cuts is returned as the expected cut.
///
/// Returns std::nullopt if all apertures are infeasible or skipped.
///
/// @param scene_index      Scene index (for logging/labelling)
/// @param phase_index      Target phase being solved
/// @param src_state        Phase state of the source (previous) phase
/// @param src_alpha_col    α (future-cost) column of the source phase LP
///                         that each aperture cut is built on
/// @param base_scenario   The scene's base scenario (for flow bound update)
/// @param all_scenarios    All simulation scenarios (for aperture lookup)
/// @param aperture_defs    Aperture definitions to use
/// @param phase_apertures  Per-phase aperture UID set (may be empty)
/// @param total_cuts       Running cut count (for label uniqueness)
/// @param sys              SystemLP for the (scene, phase) pair
/// @param phase_lp         PhaseLP for the target phase
/// @param opts             Solver options
/// @param label_maker      Label maker for LP row names
/// @param log_directory    Directory for debug LP files (empty = no save)
/// @param scene_uid_val    Scene UID (for logging)
/// @param phase_uid_val    Phase UID (for logging)
/// @param submit_fn        Callback to submit an aperture task to the work pool
/// @param aperture_timeout Timeout in seconds for each aperture LP solve;
///                         0 = no timeout.  When exceeded, the aperture is
///                         treated as infeasible and skipped.
/// @param save_aperture_lp If true, save each aperture LP to the log directory
/// @param aperture_cache   Cache of pre-built aperture LP data
/// @param iteration_index  Current SDDP iteration index
/// @param cut_coeff_eps    Epsilon below which cut coefficients are zeroed
/// @param lp_debug_writer  Optional writer.  When non-null, each aperture
///                         clone's LP is dumped to disk (pre-solve) under
///                         the writer's configured directory using
///                         `sddp_file::debug_aperture_lp_fmt`.  Lets the
///                         `lp_debug` option extend to aperture backward-
///                         pass clones — callers are responsible for
///                         applying the `lp_debug_scene/phase_min/max`
///                         filter window and passing nullptr when the
///                         current (scene, phase) is outside it.
/// @param use_manual_clone If true, each aperture clone is built via
///                         `LinearInterface::clone_from_flat()` (replays
///                         the source's `FlatLinearProblem` snapshot through
///                         `load_flat()` on a fresh backend env).  This
///                         skips the backend's native `clone()` and the
///                         `s_global_clone_mutex` — the manual route uses
///                         only env-local solver calls, so 80 aperture
///                         clones can be built in parallel rather than
///                         serialised under the lock.  Pre-condition: the
///                         source phase LP must hold a decompressed
///                         `FlatLinearProblem` snapshot.  When false
///                         (default), the legacy native route is used,
///                         serialising every clone under the global mutex.
/// @param chunk_size       Apertures per submitted task (chunked
///                         backward pass).  >=2 enables the chunked
///                         path: every chunk becomes ONE work-pool task
///                         that clones the phase LP **once** and solves
///                         its inner apertures sequentially with warm-
///                         start reuse on the shared clone.  Bound-only
///                         deltas keep the dual basis valid, so the
///                         second-and-later resolves typically converge
///                         in a fraction of a cold barrier.  A per-chunk
///                         UID memo collapses adjacent duplicate
///                         apertures (the wetness sort applied in
///                         plp2gtopt keeps duplicates adjacent) to a
///                         single solve + N-fold weight.  ``<=1``
///                         falls back to the legacy 1-aperture-per-
///                         task path (each chunk is a 1-element
///                         vector); the call site sees identical
///                         externally-observable behaviour.
/// @param pool_for_slot_release  Optional work-pool reference used to
///                         grab a `SlotReleaseGuard` around the
///                         chunk-future gather loop.  When non-null AND
///                         the caller is itself running on a worker
///                         thread of this pool, the guard temporarily
///                         releases the calling task's slot for the
///                         duration of the blocking wait, so the pool's
///                         CPU/thread gate sees one fewer active task and
///                         can dispatch the chunk tasks the caller is
///                         about to wait on.  Without this, the cell-task
///                         block + CPU-gate combo wedges the pool — see
///                         the 2026-05-16 concurrency audit and
///                         `work_pool.hpp:732-797` for the rationale.
///                         Defaults to `nullptr` (no slot release) for
///                         the in-tree unit-test callers that drive
///                         `solve_apertures_for_phase` without a live
///                         pool.
/// @param cut_links        Optional override for the state-variable links
///                         used to BUILD each aperture cut.  When
///                         non-empty it replaces `src_state.outgoing_links`
///                         in `build_benders_cut_physical`.  The
///                         aperture-system path passes "hybrid" links:
///                         `source_col`/`state_var` from the forward
///                         source phase (so the cut installs onto the
///                         forward LP) but `dependent_col` pointing into
///                         the aperture clone (so the reduced cost is read
///                         from the matching column).  Empty = use
///                         `src_state.outgoing_links` (the regular
///                         single-system path).  Referenced storage must
///                         outlive the call (the caller's vector) — the
///                         chunk tasks read it while solving.
/// @param aperture_solve_mode  Aperture solve / cut-recovery mode.
///                         `cold`: cold barrier + crossover per aperture.
///                         `warm`: first aperture in a chunk seeds a basis
///                         and subsequent apertures warm-start off it with
///                         a simplex re-solve
///                         (`SolverOptions::advanced_basis`; chunk_size > 1
///                         only).  `reduced_cost` (default): cold barrier
///                         without crossover, cut from interior-point
///                         reduced costs.  `dual_shared`: solve the
///                         highest-weight representative aperture only and
///                         synthesize every other aperture's cut from its
///                         vertex duals (bound-delta intercept correction,
///                         `dual_shared_bound_correction`); forces a
///                         single chunk.  `screened`: `dual_shared` + exact
///                         re-solve of the top `aperture_screen_count`
///                         synthesized cuts by |correction|.  See
///                         `ApertureSolveMode`.
/// @param seed_basis       Cross-iteration first-aperture warm-start seed
///                         (in): the previous iteration's first-aperture
///                         basis for this cell, or `nullptr`/empty to
///                         disable seeding.  Each chunk's first solve is
///                         dual-warm-started from it (reconciled to the
///                         current dimensions).  Read-only during parallel
///                         execution.  Honoured for every basis-capable
///                         (vertex) mode — all modes except
///                         `reduced_cost`, which has no basis to capture.
/// @param captured_basis_out  (out) When non-null, the basis of THIS
///                         iteration's first aperture (first chunk) is
///                         written here after the chunk futures join, for
///                         the caller to persist into the cell slot.  Same
///                         mode restriction as @p seed_basis; both default
///                         off (legacy cold first solve).
/// @param aperture_screen_count  Number of dual-shared cuts re-solved
///                         exactly under `aperture_solve_mode = screened`
///                         (largest |intercept correction| first).
///                         Ignored by every other mode.  Both production
///                         call sites pass the resolved option; the
///                         default is the shared
///                         `default_sddp_aperture_screen_count` constant
///                         (sddp_enums.hpp).
/// @param last_basis_out  (out) When non-null, the optimal basis left
///                         resident by the first chunk's LAST successful
///                         solve is written here after the futures join.
///                         It already prices this iteration's cuts on α,
///                         so it is a far better seed for the next
///                         forward solve of the cell than that cell's own
///                         previous forward basis.  Unset ⇒ not captured.
/// @param drop_tracker     Optional cross-iteration record of dropped
///                         (infeasible / timed-out) apertures.  When
///                         non-null every drop of this cell is recorded
///                         under (scene_uid_val, phase_uid_val,
///                         iteration_index); the tracker escalates one
///                         "persistent aperture infeasibility" warning
///                         per triple and feeds the per-iteration drop
///                         count that blocks SDDP convergence.  `nullptr`
///                         (unit-test callers) keeps the legacy per-cell
///                         warning only.
/// @param feasibility_cuts `aperture_infeasibility = feasibility_cut`:
///                         when non-null every proven-
///                         infeasible aperture gets an elastic feasibility
///                         cut, returned in this record (never installed
///                         here).  If at least one cut is produced the
///                         function returns `std::nullopt`: the cell
///                         installs no optimality cut this iteration
///                         (L-shaped rule, see `ApertureInfeasibilityMode`).
///                         `nullptr` (default) keeps drop-and-renormalise.
/// @param drop_cut_policy  `aperture_drop_weighting` (in) and its outcome
///                         (out) for a cell with dropped apertures.
///                         `lower_bound`: α ≥ Σ_F pₖcₖ + Σ_D pₖ·L with the
///                         weights normalised over EVERY attempted
///                         aperture; `skip_cut`: return nullopt and set a
///                         `skipped` outcome; `renormalise`: the legacy cut
///                         over F, tagged `rcut`.  `nullptr` (in-tree unit
///                         tests only) = `renormalise`.  A cell with no
///                         drop always gets the full expected cut.
/// @param phase_aperture_probabilities  Per-entry weights parallel to
///                         @p phase_apertures (`Phase::aperture_probabilities`
///                         after `ordered_phase_aperture_list`).  Empty
///                         (default) = `probability_factor × multiplicity`.
/// @param nested_cvar      `risk_measure = cvar` (experimental): when
///                         non-null, a cell whose apertures all solved
///                         combines their cuts with the nested mean-CVaR
///                         weights at the trial point
///                         (`nested_cvar_aperture_cut`) instead of the
///                         probabilities.  Cells with failed apertures
///                         (drop / floor / feasibility-cut paths) keep the
///                         risk-neutral cut, valid for ρ too (E ≤ ρ).
///                         `nullptr` (default) = expected cut, unchanged.
/// @param chain_start_out  When non-null, the first solve of the cell's
///                         first chain (seeded or cold, wall seconds) is
///                         written here after an optimal solve — the input
///                         of the backward warm guard
///                         (`backward_warm_fallback_ratio`).
[[nodiscard]] auto solve_apertures_for_phase(
    SceneIndex scene_index,
    PhaseIndex phase_index,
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
    const LabelMaker& label_maker,
    const std::string& log_directory,
    SceneUid scene_uid_val,
    PhaseUid phase_uid_val,
    const ApertureChunkSubmitFunc& submit_fn,
    double aperture_timeout = 0.0,
    bool save_aperture_lp = false,
    const ApertureDataCache& aperture_cache = {},
    IterationIndex iteration_index = {},
    double cut_coeff_eps = 0.0,
    LpDebugWriter* lp_debug_writer = nullptr,
    bool use_manual_clone = false,
    int chunk_size = 1,
    class SDDPWorkPool* pool_for_slot_release = nullptr,
    std::span<const StateVarLink> cut_links = {},
    ApertureSolveMode aperture_solve_mode = ApertureSolveMode::reduced_cost,
    const Basis* seed_basis = nullptr,
    Basis* captured_basis_out = nullptr,
    int aperture_screen_count = default_sddp_aperture_screen_count,
    Basis* last_basis_out = nullptr,
    ApertureDropTracker* drop_tracker = nullptr,
    ApertureFeasibilityCuts* feasibility_cuts = nullptr,
    bool warm_presolve = false,
    ApertureDropCutPolicy* drop_cut_policy = nullptr,
    const ApertureFailureHooks* failure_hooks = nullptr,
    bool dependent_hydrology = false,
    ApertureDedupStats* dedup_stats = nullptr,
    std::span<const double> phase_aperture_probabilities = {},
    const NestedCvarSpec* nested_cvar = nullptr,
    ApertureChainStartTiming* chain_start_out = nullptr)
    -> std::optional<SparseRow>;

/// How the SDDP warm starts actually went: per chain
/// (one per solved aperture chunk) whether its FIRST solve was seeded and
/// with which method, and per forward solve whether a seed basis was
/// installed.  Process-wide relaxed counters, read and reset once per
/// iteration by `take_sddp_warm_start_stats` for the info summary.
struct SddpWarmStartStats
{
  std::uint64_t chains {0};  ///< aperture chains (first solves)
  std::uint64_t chain_seeded {0};  ///< first solve warm off a seed basis
  std::uint64_t chain_seed_rejected {0};  ///< seed given, set_basis refused
  std::uint64_t chain_no_seed {0};  ///< no seed basis available
  std::uint64_t chain_first_barrier {0};  ///< first solve ran barrier
  std::uint64_t chain_first_simplex {0};  ///< first solve ran a simplex
  std::uint64_t chain_first_other {0};  ///< first solve left to the solver
  /// Wall seconds of the seeded chain starts (retries included).
  double chain_first_seeded_s {0.0};
  /// Wall seconds of the unseeded (cold) chain starts.
  double chain_first_cold_s {0.0};
  std::uint64_t warm_solves {0};  ///< aperture solves with advanced_basis
  std::uint64_t cold_solves {0};  ///< aperture solves without it
  std::uint64_t forward_solves {0};  ///< forward solves (training)
  std::uint64_t forward_seeded {0};  ///< seed installed and read
  /// Seed installed, but the forward method (barrier) never reads a basis
  /// (internal #1108).
  std::uint64_t forward_seed_unused {0};
  std::uint64_t forward_seed_rejected {0};  ///< seed given, refused
};

/// Record one aperture chain's first solve.
void note_aperture_chain_start(bool seed_given,
                               bool seeded,
                               const SolverOptions& first_opts) noexcept;
/// Record the wall seconds of one aperture chain's first solve
/// (@p seeded: it started from an installed seed basis).
void note_aperture_chain_start_time(bool seeded, double solve_s) noexcept;
/// Record one aperture solve (warm = advanced_basis request).
void note_aperture_solve(bool warm) noexcept;
/// Record one forward solve and its seed outcome: @p seeded = the seed
/// basis was installed, @p usable = the forward method reads it
/// (`forward_seed_usable`).
void note_forward_seed(bool seed_given, bool seeded, bool usable) noexcept;
/// Snapshot and reset the counters.
[[nodiscard]] SddpWarmStartStats take_sddp_warm_start_stats() noexcept;

}  // namespace gtopt
