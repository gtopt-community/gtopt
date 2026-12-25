/**
 * @file      reservoir_seepage_hull.hpp
 * @brief     Geometry of a piecewise seepage curve over a volume range
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The seepage of a `ReservoirSeepage` with segments is the curve
 *
 * ```text
 * C(V) = max(qlow, c_k + s_k · V),   k = segment selected at V
 *                                        (V_k ≤ V < V_{k+1})
 * ```
 *
 * evaluated at the end-of-stage volume `V = efin ∈ [lo, hi]` (the efin
 * column bounds), clipped at the seepage waterway's `fmin` (`qlow`, 0 by
 * default).  `C` is in general neither convex nor concave (real curves
 * have both kinds of break-point), so `q = C(efin)` is not an LP
 * constraint.  These pure, O(segments²) helpers give:
 *
 * - `seepage_curve_pieces`: `C` over [lo, hi] as linear pieces;
 * - `seepage_curvature`: linear / convex / concave / mixed;
 * - `seepage_convex_hull`: the convex hull of the graph of `C` over
 *   [lo, hi] as lower (`q ≥`) and upper (`q ≤`) lines, the tightest
 *   linear description of the curve in (efin, q).  For a convex `C` it
 *   is `C ≤ q ≤ chord`, for a concave `C` it is `chord ≤ q ≤ C`, for a
 *   linear `C` it is `q = C`.  The largest distance of the hull above
 *   (`above_gap`, the most seepage the LP can invent) and below
 *   (`below_gap`, the most it can hide) the curve bounds the error of
 *   any solution in m³/s.
 */

#pragma once

#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/reservoir_seepage.hpp>

namespace gtopt
{

/// One linear piece `q = constant + slope · V`, V ∈ [v0, v1], of the
/// clipped seepage curve.
struct SeepagePiece
{
  Real v0 {0.0};  ///< Volume where the piece starts [hm³].
  Real v1 {0.0};  ///< Volume where the piece ends [hm³].
  Real slope {0.0};  ///< [m³/s per hm³].
  Real constant {0.0};  ///< [m³/s].

  [[nodiscard]] constexpr Real at(Real v) const noexcept
  {
    return constant + (slope * v);
  }
};

/// A line `q = constant + slope · V` of the hull.
struct SeepageLine
{
  Real slope {0.0};
  Real constant {0.0};

  [[nodiscard]] constexpr Real at(Real v) const noexcept
  {
    return constant + (slope * v);
  }
};

/// Roundoff constant c of the residual floor `c·eps·flow_scale` (gtopt's
/// roundoff-floor convention).
inline constexpr Real seepage_roundoff_c = 1e3;

/// Largest magnitude [m³/s] of the terms `|c| + |s|·V` the curve is
/// computed from, at least 1 m³/s: the scale of its roundoff.
[[nodiscard]] Real seepage_flow_scale(
    std::span<const SeepagePiece> pieces) noexcept;

/// @p line without its roundoff residuals: a slope that moves less than
/// `c·eps·flow_scale` m³/s over the volumes up to @p vmax [hm³], and a
/// constant below that floor, become exactly 0.  They are what is left of
/// a cancellation (`0.0118·660.7034 − 7.7963` = 1e-15, not 0, gave the
/// Colbún hull a slope of 3e-18), never seepage: with flows of 10 m³/s
/// the floor is 2e-12 m³/s, far below any LP tolerance.
[[nodiscard]] SeepageLine seepage_drop_residual(SeepageLine line,
                                                Real vmax,
                                                Real flow_scale) noexcept;

/// `seepage_drop_residual` for a line taken from the input data: one of
/// @p segments, or the per-stage slope / constant (no segments).  Volumes
/// up to the last break-point (at least 1 hm³) and the flow scale of the
/// whole curve.  Depends on the data only, so `add_to_lp` and `update_lp`
/// write the same coefficients.
[[nodiscard]] SeepageLine seepage_drop_residual(
    SeepageLine line,
    std::span<const ReservoirSeepageSegment> segments) noexcept;

/// Shape of the clipped curve over [lo, hi].
enum class SeepageCurvature : uint8_t
{
  linear = 0,  ///< one line: the hull is the curve (exact)
  convex = 1,  ///< slopes only increase: q ≥ curve, q ≤ chord
  concave = 2,  ///< slopes only decrease: q ≥ chord, q ≤ curve
  mixed = 3,  ///< both, or a jump at a break-point
};

/// Convex hull of the graph of the curve over [lo, hi].
struct SeepageHull
{
  std::vector<SeepageLine> lower;  ///< rows `q ≥ line(efin)`
  std::vector<SeepageLine> upper;  ///< rows `q ≤ line(efin)`
  /// Largest `upper(V) − C(V)` [m³/s]: the most seepage the hull rows
  /// allow above the curve (fictitious seepage), at `above_volume` [hm³].
  Real above_gap {0.0};
  Real above_volume {0.0};
  /// Largest `C(V) − lower(V)` [m³/s]: the most seepage the hull rows
  /// allow below the curve (hidden seepage), at `below_volume` [hm³].
  Real below_gap {0.0};
  Real below_volume {0.0};
};

/// The curve `max(qlow, c_k + s_k · V)` (segment k selected at V, as
/// `select_seepage_coeffs`) over [lo, hi] as contiguous pieces; a piece
/// is split where its line crosses `qlow`.  `qlow ≤ −1e20` disables the
/// clip.  Empty when there are no segments or `lo > hi`; one zero-length
/// piece when `lo == hi`.
[[nodiscard]] std::vector<SeepagePiece> seepage_curve_pieces(
    std::span<const ReservoirSeepageSegment> segments,
    Real qlow,
    Real lo,
    Real hi);

/// Value of the curve at @p v (the last piece with `v0 ≤ v`, the first
/// below the range); 0 without pieces.
[[nodiscard]] Real seepage_curve_value(std::span<const SeepagePiece> pieces,
                                       Real v) noexcept;

/// Shape of the curve; a jump larger than @p tolerance [m³/s] at a
/// piece boundary, or both a slope increase and a slope decrease, is
/// `mixed`.  Slope changes below 1e-12 are ignored.
[[nodiscard]] SeepageCurvature seepage_curvature(
    std::span<const SeepagePiece> pieces, Real tolerance) noexcept;

/// Convex hull of the graph of the curve (see the file comment).  Lines
/// of zero-length hull edges are dropped; with a single volume (lo ==
/// hi) the hull is `min q ≤ q ≤ max q` as two flat lines.  Roundoff
/// residuals are removed (`seepage_drop_residual`), and so are the
/// repeated lines that leaves.
[[nodiscard]] SeepageHull seepage_convex_hull(
    std::span<const SeepagePiece> pieces);

/// Big-M pair of piece @p p for `seepage_mode = exact_mip`:
/// `first` = max over the curve of `C(V) − line_p(V)` (≥ 0), `second` =
/// max of `line_p(V) − C(V)` (≥ 0), over every piece end-point.  A value
/// below the roundoff floor of the curve is exactly 0.
[[nodiscard]] std::pair<Real, Real> seepage_piece_big_m(
    std::span<const SeepagePiece> pieces, std::size_t p) noexcept;

}  // namespace gtopt
