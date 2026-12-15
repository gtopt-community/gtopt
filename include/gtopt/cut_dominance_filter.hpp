/**
 * @file      cut_dominance_filter.hpp
 * @brief     Exact dominance tests for stored SDDP optimality cuts
 * ("fase A")
 * @date      Sat Dec 12 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The SDDP cost-to-go approximation of a (scene, phase) cell is
 *
 *   Q̂(x) = max_k { rhs_k + π_k·x },
 *
 * one piece per stored optimality cut.  gtopt stores the cut row as
 * `α + Σ_i (−π_i)·x_i ≥ rhs_k` with the α coefficient pinned at 1.0 on
 * `StoredCut::pivot_col`, so the slopes of the Q̂ form are the NEGATED
 * stored state coefficients (`make_dominance_cut_view`).
 *
 * A cut whose hyperplane lies below another cut of the same cell on the
 * whole feasible state domain is redundant: deleting it leaves Q̂ — and
 * therefore the lower bound — EXACTLY unchanged (not a heuristic).  The
 * state domain is the per-column box of the cell's outgoing
 * `StateVarLink::source_low/source_upp`, frozen at install time (the same
 * box the strengthened-cut validity argument and
 * `cut_coeff_filter.hpp` already rely on).  The box contains every
 * feasible state, so a dominance proven on the box holds on the whole
 * feasible domain; the direction of the error is conservative (a box
 * larger than the reachable domain proves fewer dominances, never an
 * incorrect one).
 *
 * Three tests, all pure free functions so they unit-test without an LP:
 *
 *  §3.1  `box_dominance_margin` — exact box test, O(nnz_k + nnz_j) per
 *        pair by coordinate separation:
 *          δ(k,j) = (rhs_k − rhs_j) + Σ_i min(Δπ_i·l_i, Δπ_i·u_i),
 *          Δπ = π_k − π_j,
 *        k dominates j on the box iff δ(k,j) ≥ −tol.  Coordinates with
 *        Δπ = 0 contribute 0 (no box needed — this both absorbs the α
 *        pivot, absent from the slope views, and avoids 0·inf).  A
 *        coordinate with Δπ ≠ 0 and no finite box makes the pair NOT
 *        comparable (the box minimum is unbounded below) — the function
 *        returns nullopt and the caller keeps both cuts.
 *
 *  §3.2  `slope_pattern_hash` / `exactly_parallel` — exact-parallelism
 *        detection for the O(K·n) total sweep: hash the sparse slope
 *        pattern (+ values) into buckets; only same-slope cuts compare,
 *        and then by intercept alone: with π_k = π_j, k dominates j iff
 *        rhs_k ≥ rhs_j − tol on the WHOLE space (box-free).  The "cosine
 *        ≈ 1" variant of the literature is NOT valid (with π_k = λπ_j,
 *        λ ≠ 1, the intercept alone does not decide dominance) — near-
 *        parallel slopes fall back to the §3.1 box test.
 *
 *  §3.3  `ortant_dominates` — the cheap frequent case of hydro cascades
 *        (state = volumes/energies/capacities, all non-negative): when
 *        the cell box lower bounds are all ≥ 0, rhs_k ≥ rhs_j − tol and
 *        π_k ≥ π_j coordinate-wise (exact comparison, union support)
 *        already prove dominance on the whole domain — no per-coordinate
 *        box arithmetic.  Subsumed by §3.1 whenever the box is used; kept
 *        as the documented fast path.
 *
 * Guards (issue §3.1 / §3.7):
 *  - only cuts with the SAME `pivot_col` are comparable (multicut
 *    `varphi_r` cuts price different α columns), enforced in
 *    `box_dominance_margin` and by construction in
 *    `make_dominance_cut_view`;
 *  - only cuts with a unit α coefficient (≠ 1 → view rejected: not a
 *    normalised optimality cut);
 *  - a FIXED deterministic tolerance (`cut_filter_tol`, default 1e-7)
 *    absorbs the roundoff of sibling cuts — same spirit as
 *    `kDuplicateCutRoundoffFactor` of `same_stored_cut`.
 *
 * Deletion of dominated cuts is NOT this header's business: the sweep
 * routes every deletion through `SDDPCutManager::forget_cuts` (LP rows +
 * store + low-memory replay stay consistent).
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <gtopt/sddp_cut_store.hpp>

namespace gtopt
{

/// Dominance-testable view of one stored optimality cut in the Q̂ form
/// `rhs + π·x`: `slopes` holds the (col, π) pairs sorted by column with
/// the α pivot EXCLUDED (the caller builds it with
/// `make_dominance_cut_view`).
struct DominanceCutView
{
  double rhs {};  ///< intercept b_k of the Q̂ piece
  ColIndex pivot_col {unknown_index};  ///< α column of the normalisation
  /// (col, π) pairs, sorted by column, pivot excluded.
  std::span<const std::pair<ColIndex, double>> slopes {};
};

/// Build the §-view of a stored cut into @p sink (the view's span aliases
/// it, so the caller keeps one sink per candidate alive for as long as the
/// view is used).  Returns nullopt when the cut is not a normalised
/// optimality cut: no pivot column, or the α coefficient is not exactly
/// 1.0 (defensive guard — every gtopt optimality cut normalises α to 1.0
/// at build time).
[[nodiscard]] inline std::optional<DominanceCutView> make_dominance_cut_view(
    const StoredCut& cut, std::vector<std::pair<ColIndex, double>>& sink)
{
  if (cut.pivot_col == unknown_index) {
    return std::nullopt;
  }
  sink.clear();
  sink.reserve(cut.coefficients.size());
  for (const auto& [col, coeff] : cut.coefficients) {
    if (col == cut.pivot_col) {
      if (coeff != 1.0) {
        sink.clear();
        return std::nullopt;  // not a unit-α normalised cut
      }
      continue;
    }
    // Negate the stored coefficient into the Q̂ slope.
    sink.emplace_back(col, -coeff);
  }
  return DominanceCutView {
      .rhs = cut.rhs,
      .pivot_col = cut.pivot_col,
      .slopes = std::span {sink.data(), sink.size()},
  };
}

/// §3.1 — exact box-dominance margin δ(k, j) (k dominates j on the box
/// iff δ ≥ −tol).  @p bounds maps a column to its finite box [l, u]; a
/// column with Δπ ≠ 0 and no finite box makes the pair not comparable
/// (nullopt).  Different pivot columns are never comparable (nullopt).
template<typename BoundsFn>
[[nodiscard]] std::optional<double> box_dominance_margin(
    const DominanceCutView& k, const DominanceCutView& j, BoundsFn&& bounds)
{
  if (k.pivot_col != j.pivot_col) {
    return std::nullopt;
  }

  double delta = k.rhs - j.rhs;
  // Accumulate min(Δπ·l, Δπ·u) of one differing coordinate; a Δπ = 0
  // coordinate contributes 0 (kept out of the loop so the α pivot and
  // 0·inf need no box).
  const auto accumulate = [&delta, &bounds](ColIndex col,
                                            double dpi) -> std::optional<bool>
  {
    if (dpi == 0.0) {
      return true;
    }
    const auto [lo, hi] = bounds(col);
    if (!std::isfinite(lo) || !std::isfinite(hi)) {
      return std::nullopt;  // unbounded below: pair not comparable
    }
    delta += std::min(dpi * lo, dpi * hi);
    return true;
  };

  const auto& ks = k.slopes;
  const auto& js = j.slopes;
  std::size_t ik = 0;
  std::size_t ij = 0;
  while (ik < ks.size() && ij < js.size()) {
    const auto& [ck, pk] = ks[ik];
    const auto& [cj, pj] = js[ij];
    if (ck == cj) {
      if (!accumulate(ck, pk - pj)) {
        return std::nullopt;
      }
      ++ik;
      ++ij;
    } else if (ck < cj) {
      if (!accumulate(ck, pk)) {
        return std::nullopt;
      }
      ++ik;
    } else {
      if (!accumulate(cj, -pj)) {
        return std::nullopt;
      }
      ++ij;
    }
  }
  for (; ik < ks.size(); ++ik) {
    if (!accumulate(ks[ik].first, ks[ik].second)) {
      return std::nullopt;
    }
  }
  for (; ij < js.size(); ++ij) {
    if (!accumulate(js[ij].first, -js[ij].second)) {
      return std::nullopt;
    }
  }
  return delta;
}

/// §3.3 — monotone-orthant dominance (cheap case): rhs_k ≥ rhs_j − tol
/// and π_k ≥ π_j exactly on the union support ⇒ k dominates j on the
/// whole non-negative orthant.  The CALLER must ensure the state domain
/// lies in the non-negative orthant (every relevant box lower bound
/// ≥ −tol); the slope comparison itself is exact on purpose — a small
/// negative slope slack is not uniformly sound over an unbounded domain.
[[nodiscard]] inline bool ortant_dominates(const DominanceCutView& k,
                                           const DominanceCutView& j,
                                           double tol) noexcept
{
  if (k.rhs < j.rhs - tol) {
    return false;
  }
  const auto& ks = k.slopes;
  const auto& js = j.slopes;
  std::size_t ik = 0;
  std::size_t ij = 0;
  while (ik < ks.size() && ij < js.size()) {
    const auto& [ck, pk] = ks[ik];
    const auto& [cj, pj] = js[ij];
    if (ck == cj) {
      if (pk < pj) {
        return false;
      }
      ++ik;
      ++ij;
    } else if (ck < cj) {
      ++ik;  // π_ki ≥ 0 = π_ji
    } else {
      if (pj > 0.0) {
        return false;  // 0 = π_ki < π_ji
      }
      ++ij;
    }
  }
  // Trailing π_k entries are ≥ 0; trailing π_j entries must not be > 0.
  for (; ij < js.size(); ++ij) {
    if (js[ij].second > 0.0) {
      return false;
    }
  }
  return true;
}

/// §3.2 — FNV-1a over the (column, slope-bits) pairs: exact-slope cuts
/// land in one bucket so the sweep compares intercepts only.  Deterministic
/// across platforms (value bit patterns, no FP arithmetic).
[[nodiscard]] inline uint64_t slope_pattern_hash(
    std::span<const std::pair<ColIndex, double>> slopes) noexcept
{
  uint64_t h = 14695981039346656037ULL;
  const auto mix = [&h](uint64_t v) noexcept
  {
    h ^= v;
    h *= 1099511628211ULL;
  };
  for (const auto& [col, val] : slopes) {
    mix(static_cast<uint64_t>(static_cast<Index>(col)));
    uint64_t bits = 0;
    static_assert(sizeof(bits) == sizeof(val));
    std::memcpy(&bits, &val, sizeof(bits));
    mix(bits);
  }
  return h;
}

/// §3.2 — true when k and j have EXACTLY the same slopes (same support,
/// same values); then k dominates j on the whole space iff rhs_k ≥ rhs_j.
[[nodiscard]] inline bool exactly_parallel(const DominanceCutView& k,
                                           const DominanceCutView& j) noexcept
{
  return k.slopes.size() == j.slopes.size()
      && std::equal(k.slopes.begin(),
                    k.slopes.end(),
                    j.slopes.begin(),
                    [](const auto& a, const auto& b)
                    { return a.first == b.first && a.second == b.second; });
}

}  // namespace gtopt
