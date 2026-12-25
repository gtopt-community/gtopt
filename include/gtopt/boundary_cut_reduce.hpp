/**
 * @file      boundary_cut_reduce.hpp
 * @brief     Boundary-cut set reductions: per-iteration average and
 *            dominated-cut filter
 * @date      2026-12-19
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Pure helpers of the ONE boundary-cut loader (`load_boundary_cuts_csv`),
 * shared by SDDPMethod and MonolithicMethod:
 *
 *  - `average_boundary_cuts` builds the NEWAVE / DECOMP average (single)
 *    cut of `BoundaryCutsMode::average`: per source iteration that holds
 *    exactly one cut of every plane, the equal-weight (1/N) mean of the
 *    plane cuts.
 *  - `filter_dominated_cuts` implements `BoundaryCutFilter::dominated`:
 *    merge roundoff duplicates, then drop every cut that the max of the
 *    other cuts bounds from above everywhere on the state box (an exact
 *    small LP per cut).
 *
 * A cut here is `f(x) = rhs + Σᵢ coeffᵢ·xᵢ` (the file's physical form; the
 * loader installs it as `α ≥ f(x)`), with `coeffs` in the order of the
 * file's state columns.
 */

#pragma once

#include <cstddef>
#include <span>
#include <string_view>
#include <vector>

namespace gtopt
{

struct SolverOptions;

/// One optimality cut of a boundary-cut file, in physical units.
struct BoundaryCutRow
{
  int iteration {0};  ///< Source iteration (`iteration` column)
  int plane {0};  ///< `scene` column value (plane / source scene)
  double rhs {0.0};  ///< Intercept
  std::vector<double> coeffs {};  ///< Slopes, one per state column
};

/// Outcome of `average_boundary_cuts`.
struct BoundaryCutAverage
{
  /// One averaged cut per complete iteration, ascending by iteration
  /// (`plane` = 0).
  std::vector<BoundaryCutRow> cuts {};
  /// N = number of distinct planes among the input rows.
  std::size_t num_planes {0};
  /// Iterations skipped because a plane was missing or duplicated,
  /// ascending.
  std::vector<int> skipped_iterations {};
};

/// Per-iteration equal-weight average of the plane cuts (the average cut
/// of NEWAVE / DECOMP).  The planes are the distinct `plane` values of
/// @p rows; an iteration that has exactly one cut of EVERY plane yields
/// `rhs = (1/N) Σ_j rhs_j`, `coeffᵢ = (1/N) Σ_j coeff_{j,i}`.  An iteration
/// missing a plane or holding a plane twice is skipped.
[[nodiscard]] BoundaryCutAverage average_boundary_cuts(
    std::span<const BoundaryCutRow> rows);

/// Box of the state columns: `low[i] ≤ xᵢ ≤ upp[i]`, ±infinity allowed.
struct StateBox
{
  std::vector<double> low {};
  std::vector<double> upp {};
};

/// Counters of one `filter_dominated_cuts` call.
struct DominanceFilterStats
{
  std::size_t before {0};  ///< Cuts in the group
  std::size_t duplicates {0};  ///< Copies merged into a representative
  std::size_t dominated {0};  ///< Cuts removed as dominated
  std::size_t kept {0};  ///< Cuts kept
  std::size_t lp_solves {0};  ///< Auxiliary LPs solved
  /// LPs not solved to optimality (unbounded on an infinite box, or a
  /// solver failure): the cut is kept, the safe side.
  std::size_t lp_not_optimal {0};
};

/// Outcome of `filter_dominated_cuts`.
struct DominanceFilterResult
{
  std::vector<std::size_t> keep {};  ///< Indices into the input, ascending
  DominanceFilterStats stats {};
};

/// Roundoff constant c of the `c·eps·magnitude` tolerances below
/// (gtopt's roundoff-floor convention, c = 1e3).
inline constexpr double boundary_cut_roundoff_c = 1e3;

/// Drop the cuts of @p cuts (one α target group) that are dominated over
/// @p box.
///
///  1. Copies collapse to their first occurrence: cuts i, j are copies when
///     `Σᵢ |Δaᵢ|·max(|loᵢ|,|hiᵢ|) + |Δb| ≤ c·eps·max(Mᵢ, Mⱼ)`, with
///     `M = |b| + Σᵢ |aᵢ|·max(|loᵢ|,|hiᵢ|)` (a slope difference on an
///     unbounded coordinate is never a copy).
///  2. For each remaining cut k against the others O:
///     `t* = max t  s.t.  t ≤ (a_k − a_o)·x + (b_k − b_o) ∀o, x ∈ box`.
///     k is dominated iff `t* < −tol`, `tol = c·eps·max_group M`.  An LP
///     that is not solved to optimality (e.g. unbounded on an infinite
///     box) keeps the cut.
///
/// All dominated cuts are removed at once: a cut with `t* < −tol` is
/// never within `tol` of the envelope, so the max over the kept cuts
/// equals the max over all cuts everywhere on the box.  The LPs are
/// solved with @p solver_name (empty = the default solver) and @p opts
/// (single thread, no presolve); a midpoint screen and a pairwise box
/// test settle most cuts without an LP.
[[nodiscard]] DominanceFilterResult filter_dominated_cuts(
    std::span<const BoundaryCutRow> cuts,
    const StateBox& box,
    std::string_view solver_name,
    const SolverOptions& opts);

}  // namespace gtopt
