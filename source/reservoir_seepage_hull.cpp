/**
 * @file      reservoir_seepage_hull.cpp
 * @brief     Geometry of a piecewise seepage curve over a volume range
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <limits>
#include <span>
#include <utility>
#include <vector>

#include <gtopt/reservoir_seepage_hull.hpp>

namespace gtopt
{

namespace
{

constexpr Real seep_hull_big = 1e20;
constexpr Real seep_hull_len_eps = 1e-12;
constexpr Real seep_hull_slope_eps = 1e-12;

/// Flows [m³/s] at or below this are roundoff of a curve whose terms
/// reach @p flow_scale.
constexpr Real seep_hull_floor(Real flow_scale) noexcept
{
  return seepage_roundoff_c * std::numeric_limits<Real>::epsilon() * flow_scale;
}

struct SeepHullPoint
{
  Real v {0.0};
  Real q {0.0};
};

/// Append the part of `q = c + s·V` on [a, b] clipped at `qlow`.
void seep_hull_append_clipped(std::vector<SeepagePiece>& out,
                              Real a,
                              Real b,
                              Real slope,
                              Real constant,
                              Real qlow)
{
  const auto push = [&](Real v0, Real v1, Real s, Real c)
  {
    if (v1 - v0 > seep_hull_len_eps || a == b) {
      out.push_back({.v0 = v0, .v1 = v1, .slope = s, .constant = c});
    }
  };
  if (qlow <= -seep_hull_big) {
    push(a, b, slope, constant);
    return;
  }
  if (std::abs(slope) <= seep_hull_slope_eps) {
    push(a, b, 0.0, std::max(qlow, constant));
    return;
  }
  // Volume where the line crosses qlow.
  const Real x = (qlow - constant) / slope;
  if (slope > 0.0) {
    // Below qlow for V < x.
    if (x >= b) {
      push(a, b, 0.0, qlow);
    } else if (x <= a) {
      push(a, b, slope, constant);
    } else {
      push(a, x, 0.0, qlow);
      push(x, b, slope, constant);
    }
    return;
  }
  // slope < 0: below qlow for V > x.
  if (x <= a) {
    push(a, b, 0.0, qlow);
  } else if (x >= b) {
    push(a, b, slope, constant);
  } else {
    push(a, x, slope, constant);
    push(x, b, 0.0, qlow);
  }
}

/// Lower convex chain (Andrew's monotone chain) of points sorted by
/// (v, q) ascending.
std::vector<SeepHullPoint> seep_hull_lower_chain(
    const std::vector<SeepHullPoint>& pts)
{
  std::vector<SeepHullPoint> h;
  h.reserve(pts.size());
  for (const auto& p : pts) {
    while (h.size() >= 2) {
      const auto& o = h[h.size() - 2];
      const auto& a = h.back();
      const Real cross =
          ((a.v - o.v) * (p.q - o.q)) - ((a.q - o.q) * (p.v - o.v));
      if (cross > 0.0) {
        break;
      }
      h.pop_back();
    }
    h.push_back(p);
  }
  return h;
}

/// Lines of the non-vertical edges of a chain.
std::vector<SeepageLine> seep_hull_edges(const std::vector<SeepHullPoint>& h)
{
  std::vector<SeepageLine> lines;
  for (std::size_t i = 1; i < h.size(); ++i) {
    const Real dv = h[i].v - h[i - 1].v;
    if (dv <= seep_hull_len_eps) {
      continue;
    }
    const Real s = (h[i].q - h[i - 1].q) / dv;
    lines.push_back({.slope = s, .constant = h[i - 1].q - (s * h[i - 1].v)});
  }
  return lines;
}

}  // namespace

Real seepage_flow_scale(std::span<const SeepagePiece> pieces) noexcept
{
  Real scale = 1.0;
  for (const auto& p : pieces) {
    const Real v = std::max(std::abs(p.v0), std::abs(p.v1));
    scale = std::max(scale, std::abs(p.constant) + (std::abs(p.slope) * v));
  }
  return scale;
}

SeepageLine seepage_drop_residual(SeepageLine line,
                                  Real vmax,
                                  Real flow_scale) noexcept
{
  const Real floor = seep_hull_floor(flow_scale);
  if (std::abs(line.slope) * vmax <= floor) {
    line.slope = 0.0;
  }
  if (std::abs(line.constant) <= floor) {
    line.constant = 0.0;
  }
  return line;
}

SeepageLine seepage_drop_residual(
    SeepageLine line,
    std::span<const ReservoirSeepageSegment> segments) noexcept
{
  const Real vmax =
      segments.empty() ? 1.0 : std::max(1.0, segments.back().volume);
  Real scale =
      std::max(1.0, std::abs(line.constant) + (std::abs(line.slope) * vmax));
  for (const auto& seg : segments) {
    scale =
        std::max(scale, std::abs(seg.constant) + (std::abs(seg.slope) * vmax));
  }
  return seepage_drop_residual(line, vmax, scale);
}

std::vector<SeepagePiece> seepage_curve_pieces(
    std::span<const ReservoirSeepageSegment> segments,
    Real qlow,
    Real lo,
    Real hi)
{
  std::vector<SeepagePiece> out;
  if (segments.empty() || lo > hi) {
    return out;
  }
  const auto n = segments.size();
  for (std::size_t k = 0; k < n; ++k) {
    const Real a =
        (k == 0) ? lo : std::max(lo, segments[k].volume);  // seg 0 below V_0
    const Real b = (k + 1 < n) ? std::min(hi, segments[k + 1].volume) : hi;
    if (a > b || (a == b && lo != hi)) {
      continue;
    }
    seep_hull_append_clipped(
        out, a, b, segments[k].slope, segments[k].constant, qlow);
    if (lo == hi) {
      break;  // a single volume: the selected segment only
    }
  }
  return out;
}

Real seepage_curve_value(std::span<const SeepagePiece> pieces, Real v) noexcept
{
  if (pieces.empty()) {
    return 0.0;
  }
  const SeepagePiece* active = pieces.data();
  for (const auto& p : pieces) {
    if (p.v0 <= v) {
      active = &p;
    } else {
      break;
    }
  }
  return active->at(v);
}

SeepageCurvature seepage_curvature(std::span<const SeepagePiece> pieces,
                                   Real tolerance) noexcept
{
  bool up = false;
  bool down = false;
  for (std::size_t i = 1; i < pieces.size(); ++i) {
    const auto& prev = pieces[i - 1];
    const auto& next = pieces[i];
    if (std::abs(next.at(next.v0) - prev.at(prev.v1)) > tolerance) {
      return SeepageCurvature::mixed;
    }
    const Real ds = next.slope - prev.slope;
    up = up || ds > seep_hull_slope_eps;
    down = down || ds < -seep_hull_slope_eps;
  }
  if (up && down) {
    return SeepageCurvature::mixed;
  }
  if (up) {
    return SeepageCurvature::convex;
  }
  return down ? SeepageCurvature::concave : SeepageCurvature::linear;
}

SeepageHull seepage_convex_hull(std::span<const SeepagePiece> pieces)
{
  SeepageHull hull;
  if (pieces.empty()) {
    return hull;
  }
  std::vector<SeepHullPoint> pts;
  pts.reserve(2 * pieces.size());
  for (const auto& p : pieces) {
    pts.push_back({.v = p.v0, .q = p.at(p.v0)});
    pts.push_back({.v = p.v1, .q = p.at(p.v1)});
  }
  const auto by_vq = [](const SeepHullPoint& x, const SeepHullPoint& y)
  { return x.v < y.v || (x.v == y.v && x.q < y.q); };
  std::ranges::sort(pts, by_vq);

  if (pts.back().v - pts.front().v <= seep_hull_len_eps) {
    const auto [mn, mx] = std::ranges::minmax(
        pts, {}, [](const SeepHullPoint& p) { return p.q; });
    hull.lower.push_back({.slope = 0.0, .constant = mn.q});
    hull.upper.push_back({.slope = 0.0, .constant = mx.q});
  } else {
    hull.lower = seep_hull_edges(seep_hull_lower_chain(pts));
    // Upper chain: the lower chain of the mirrored points (q → −q).
    std::vector<SeepHullPoint> neg;
    neg.reserve(pts.size());
    for (const auto& p : pts) {
      neg.push_back({.v = p.v, .q = -p.q});
    }
    std::ranges::sort(neg, by_vq);
    hull.upper = seep_hull_edges(seep_hull_lower_chain(neg));
    for (auto& line : hull.upper) {
      line.slope = -line.slope;
      line.constant = -line.constant;
    }
  }

  // Lines through values that cancel to ~1e-15 instead of 0: remove the
  // residual slope / constant, and the lines that become equal.
  const Real vmax = std::max(std::abs(pts.front().v), std::abs(pts.back().v));
  const Real scale = seepage_flow_scale(pieces);
  for (auto* lines : {&hull.lower, &hull.upper}) {
    for (auto& line : *lines) {
      line = seepage_drop_residual(line, vmax, scale);
    }
    const auto same = [](const SeepageLine& x, const SeepageLine& y)
    { return x.slope == y.slope && x.constant == y.constant; };
    const auto dup = std::ranges::unique(*lines, same);
    lines->erase(dup.begin(), dup.end());
  }

  // Hull − curve gaps: both sides are piecewise linear with kinks at the
  // piece end-points only, so the maxima are at those points.
  const auto lower_at = [&](Real v)
  {
    Real q = -std::numeric_limits<Real>::infinity();
    for (const auto& l : hull.lower) {
      q = std::max(q, l.at(v));
    }
    return q;
  };
  const auto upper_at = [&](Real v)
  {
    Real q = std::numeric_limits<Real>::infinity();
    for (const auto& l : hull.upper) {
      q = std::min(q, l.at(v));
    }
    return q;
  };
  hull.above_volume = pts.front().v;
  hull.below_volume = pts.front().v;
  for (const auto& p : pts) {
    if (const Real above = upper_at(p.v) - p.q; above > hull.above_gap) {
      hull.above_gap = above;
      hull.above_volume = p.v;
    }
    if (const Real below = p.q - lower_at(p.v); below > hull.below_gap) {
      hull.below_gap = below;
      hull.below_volume = p.v;
    }
  }
  return hull;
}

std::pair<Real, Real> seepage_piece_big_m(std::span<const SeepagePiece> pieces,
                                          std::size_t p) noexcept
{
  Real above = 0.0;
  Real below = 0.0;
  if (p >= pieces.size()) {
    return {above, below};
  }
  const auto& line = pieces[p];
  for (const auto& piece : pieces) {
    for (const Real v : {piece.v0, piece.v1}) {
      const Real d = piece.at(v) - line.at(v);
      above = std::max(above, d);
      below = std::max(below, -d);
    }
  }
  const Real floor = seep_hull_floor(seepage_flow_scale(pieces));
  return {above <= floor ? 0.0 : above, below <= floor ? 0.0 : below};
}

}  // namespace gtopt
