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
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <future>
#include <optional>
#include <span>
#include <string>
#include <string_view>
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
#include <gtopt/sddp_common.hpp>
#include <gtopt/sddp_enums.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/sparse_row.hpp>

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
struct ApertureEntry
{
  std::reference_wrapper<const Aperture> aperture;
  int count {};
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
/// @param aperture_defs   All aperture definitions from the simulation
/// @param phase_apertures Per-phase aperture UID set (may be empty)
/// @return Deduplicated aperture entries with repetition counts
[[nodiscard]] auto build_effective_apertures(
    std::span<const Aperture> aperture_defs,
    std::span<const Uid> phase_apertures) -> std::vector<ApertureEntry>;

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
///       - `mode = stride` → `N` entries at indices `i*size/N`,
///                            `i = 0..N-1` (evenly spaced across
///                            the full ordered list — wettest is
///                            still index 0, last pick is near driest).
///       - `mode = tail`   → `phase_apertures.last(N)` (N driest);
///                            mirror of `head`.
///
/// @param phase_apertures Per-phase aperture UIDs (assumed wettest-first).
/// @param num_apertures   `SDDPOptions::num_apertures` value to apply.
/// @param mode            Selection rule (head | stride; default head).
/// @return Owned vector of selected UIDs (preserves input order in `head`
///         mode; stride mode walks indices in ascending order so
///         wetness order is preserved within the picks).
[[nodiscard]] auto select_apertures(
    std::span<const Uid> phase_apertures,
    const std::optional<int>& num_apertures,
    ApertureSelectionMode mode = ApertureSelectionMode::head)
    -> std::vector<Uid>;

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
  }
  return "unknown";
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
  /// The first solve was abandoned / non-optimal (not proven infeasible,
  /// not timed out) and was retried once cold (basis cleared, barrier +
  /// crossover).  `feasible` is the retry's outcome.
  bool retried_cold {false};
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
};

// ─── Aperture feasibility cuts ─────────────────────────────────

/// In/out record for `aperture_infeasibility = feasibility_cut`.
///
/// Passed to `solve_apertures_for_phase`: every aperture that is PROVEN
/// infeasible (status 2 — a time-out or an abandoned solve proves
/// nothing) gets an elastic Phase-1 clone and a Benders feasibility cut
/// (`build_aperture_feasibility_cut`).  The cuts are returned here, NOT
/// installed: the caller stages them and commits them on phase s-1 at the
/// iteration boundary.
struct ApertureFeasibilityCuts
{
  /// One feasibility cut of a distinct proven-infeasible aperture.
  struct Entry
  {
    ApertureUid aperture_uid {};
    SparseRow cut {};
  };

  /// In: elastic slack penalty (`elastic_penalty × phase discount`, the
  /// forward elastic path's pricing).  The cut is homogeneous in the
  /// slack prices only up to the relative weights between links.
  double elastic_penalty {1.0};
  /// In: `aperture_fcut_after_drops` — an aperture gets a cut only once
  /// it has been dropped (as proven infeasible) this many times in this
  /// (scene, phase); 0 → from its first infeasibility.
  int after_drops {0};
  /// In: apertures of this (scene, phase) already switched to cuts
  /// (`ApertureDropTracker::hard_apertures`, filled by
  /// `solve_apertures_for_phase` from its drop tracker).
  std::vector<Uid> hard_apertures {};

  [[nodiscard]] bool is_hard(Uid aperture_uid) const noexcept
  {
    return after_drops <= 0
        || std::ranges::contains(hard_apertures, aperture_uid);
  }

  /// Out: one cut per distinct proven-infeasible aperture (in-chunk
  /// duplicates of the same aperture uid are collected once).
  std::vector<Entry> cuts {};
  /// Out: proven-infeasible apertures whose cut could not be built; they
  /// fall back to drop-and-renormalise (one WARNING each, with reason).
  int n_unusable {0};
};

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
[[nodiscard]] auto try_build_aperture_feasibility_cut(
    const LinearInterface& aperture_li,
    std::span<const StateVarLink> links,
    double elastic_penalty,
    const SolverOptions& opts,
    double cut_coeff_eps) -> std::expected<SparseRow, ApertureFcutFailure>;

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

/// Classify an aperture failure.  The status code alone cannot tell a
/// time-limit stop apart: CPLEX reports CPX_STAT_ABORT_TIME_LIM through
/// `is_abandoned()` (status 1) while HiGHS' kTimeLimit and CLP's time-limit
/// stop land in the catch-all status 3, and both codes also cover stops
/// that have nothing to do with time (iteration/objective limits,
/// infeasible-or-unbounded, unscaled infeasibilities).  So a status-1/3 stop
/// counts as a timeout only when the measured solve time reached (95 % of)
/// a positive @p timeout_s.
[[nodiscard]] constexpr auto classify_aperture_failure(
    int status, double solve_s, double timeout_s) noexcept
    -> ApertureFailureKind
{
  if (status == 2) {
    return ApertureFailureKind::infeasible;
  }
  if (timeout_s > 0.0 && solve_s >= 0.95 * timeout_s) {
    return ApertureFailureKind::timed_out;
  }
  return status == 1 ? ApertureFailureKind::abandoned
                     : ApertureFailureKind::non_optimal;
}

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
    ApertureFeasibilityCuts* feasibility_cuts = nullptr)
    -> std::optional<SparseRow>;

}  // namespace gtopt
