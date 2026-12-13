/**
 * @file      reservoir_seepage_check.cpp
 * @brief     Cheap checks of the reservoir seepage line
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>

#include <gtopt/reservoir_seepage_check.hpp>

namespace gtopt
{

namespace
{
constexpr Real unbounded_threshold = 1e20;
constexpr Real inf = std::numeric_limits<Real>::infinity();

[[nodiscard]] constexpr Real as_lower(Real v) noexcept
{
  return (v <= -unbounded_threshold) ? -inf : v;
}

[[nodiscard]] constexpr Real as_upper(Real v) noexcept
{
  return (v >= unbounded_threshold) ? inf : v;
}

[[nodiscard]] std::string segment_label(std::size_t segment)
{
  return segment == SeepageFinding::npos ? std::string {"line"}
                                         : std::format("segment {}", segment);
}
}  // namespace

SeepageBand implied_seepage_band(Real slope,
                                 Real constant,
                                 Real qmin,
                                 Real qmax) noexcept
{
  const Real lo = as_lower(qmin);
  const Real hi = as_upper(qmax);
  if (slope == 0.0) {
    if (constant >= lo && constant <= hi) {
      return {.vmin = -inf, .vmax = inf};
    }
    return {.vmin = inf, .vmax = -inf};
  }
  // (±∞ − c) / s stays ±∞ with the right sign.
  const Real a = (lo - constant) / slope;
  const Real b = (hi - constant) / slope;
  return slope > 0.0 ? SeepageBand {.vmin = a, .vmax = b}
                     : SeepageBand {.vmin = b, .vmax = a};
}

void check_seepage_line(std::vector<SeepageFinding>& out,
                        Real slope,
                        Real constant,
                        Real qmin,
                        Real qmax,
                        Real emin,
                        Real emax,
                        Real tolerance,
                        std::size_t segment,
                        bool check_slope)
{
  const auto make = [&](SeepageIssue issue, Real value, Real limit)
  {
    return SeepageFinding {
        .issue = issue,
        .segment = segment,
        .value = value,
        .limit = limit,
        .slope = slope,
        .constant = constant,
    };
  };

  if (check_slope && slope < 0.0) {
    out.push_back(make(SeepageIssue::negative_slope, slope, 0.0));
  }

  const auto band = implied_seepage_band(slope, constant, qmin, qmax);
  const Real lo = as_lower(emin);
  const Real hi = as_upper(emax);
  if (band.empty() || band.vmin > hi + tolerance || band.vmax < lo - tolerance)
  {
    out.push_back(make(SeepageIssue::infeasible, band.vmin, band.vmax));
    return;
  }
  if (band.vmin > lo + tolerance) {
    out.push_back(make(SeepageIssue::hidden_vmin, band.vmin, emin));
  }
  if (band.vmax < hi - tolerance) {
    out.push_back(make(SeepageIssue::hidden_vmax, band.vmax, emax));
  }
}

Real seepage_lines_envelope(std::span<const ReservoirSeepageSegment> segments,
                            Real v) noexcept
{
  if (segments.empty()) {
    return 0.0;
  }
  Real q = -inf;
  for (const auto& seg : segments) {
    q = std::max(q, seg.constant + (seg.slope * v));
  }
  return q;
}

namespace
{
/// `max_of_lines` over-statement of a curve with a slope decrease: the
/// envelope − segment-line gap is convex in V, so its maximum on a
/// segment's range is at an end-point (V_k, and V_{k+1} when the segment
/// is not the last one).  Appends one `non_convex` finding when the
/// largest gap exceeds @p tolerance.
void check_seepage_envelope_excess(
    std::vector<SeepageFinding>& out,
    std::span<const ReservoirSeepageSegment> segments,
    Real tolerance)
{
  std::size_t first_drop = SeepageFinding::npos;
  for (std::size_t k = 1; k < segments.size(); ++k) {
    if (segments[k].slope < segments[k - 1].slope) {
      first_drop = k;
      break;
    }
  }
  if (first_drop == SeepageFinding::npos) {
    return;  // non-decreasing slopes: the envelope is the curve (convex)
  }
  Real excess = 0.0;
  Real excess_volume = segments.front().volume;
  for (std::size_t k = 0; k < segments.size(); ++k) {
    const auto& seg = segments[k];
    const auto gap_at = [&](Real v)
    {
      const Real gap = seepage_lines_envelope(segments, v)
          - (seg.constant + (seg.slope * v));
      if (gap > excess) {
        excess = gap;
        excess_volume = v;
      }
    };
    gap_at(seg.volume);
    if (k + 1 < segments.size()) {
      gap_at(segments[k + 1].volume);
    }
  }
  if (excess <= tolerance) {
    return;
  }
  const auto& seg = segments[first_drop];
  const Real v0 = segments.front().volume;
  out.push_back({
      .issue = SeepageIssue::non_convex,
      .segment = first_drop,
      .value = seepage_lines_envelope(segments, v0),
      .limit = v0,
      .slope = seg.slope,
      .constant = seg.constant,
      .excess = excess,
      .excess_volume = excess_volume,
  });
}
}  // namespace

std::vector<SeepageFinding> check_seepage_segments_structure(
    std::span<const ReservoirSeepageSegment> segments,
    Real tolerance,
    SeepageMode mode)
{
  std::vector<SeepageFinding> out;
  for (std::size_t k = 0; k < segments.size(); ++k) {
    const auto& seg = segments[k];
    if (seg.slope < 0.0) {
      out.push_back({
          .issue = SeepageIssue::negative_slope,
          .segment = k,
          .value = seg.slope,
          .limit = 0.0,
          .slope = seg.slope,
          .constant = seg.constant,
      });
    }
    if (k == 0) {
      continue;
    }
    const auto& prev = segments[k - 1];
    if (seg.volume <= prev.volume) {
      out.push_back({
          .issue = SeepageIssue::non_monotone,
          .segment = k,
          .value = seg.volume,
          .limit = prev.volume,
          .slope = seg.slope,
          .constant = seg.constant,
      });
      continue;
    }
    if (mode != SeepageMode::segment_at_start
        && mode != SeepageMode::segment_at_start_hull)
    {
      // max_of_lines: the rows use every line, never one segment alone;
      // convex_hull / exact_mip: the jump is part of the curve they model.
      continue;
    }
    const Real left = prev.constant + (prev.slope * seg.volume);
    const Real right = seg.constant + (seg.slope * seg.volume);
    if (std::abs(right - left) > tolerance) {
      out.push_back({
          .issue = SeepageIssue::discontinuous,
          .segment = k,
          .value = right - left,
          .limit = seg.volume,
          .slope = seg.slope,
          .constant = seg.constant,
      });
    }
  }
  if (mode == SeepageMode::max_of_lines) {
    check_seepage_envelope_excess(out, segments, tolerance);
  }
  return out;
}

std::vector<SeepageFinding> check_seepage_segments_band(
    std::span<const ReservoirSeepageSegment> segments,
    Real qmin,
    Real qmax,
    Real emin,
    Real emax,
    Real tolerance)
{
  std::vector<SeepageFinding> out;
  if (segments.empty()) {
    return out;
  }
  const Real lo = as_lower(emin);
  const Real hi = as_upper(emax);
  if (segments.front().volume > lo + tolerance) {
    out.push_back({
        .issue = SeepageIssue::uncovered,
        .segment = 0,
        .value = segments.front().volume,
        .limit = emin,
        .slope = segments.front().slope,
        .constant = segments.front().constant,
    });
  }
  for (std::size_t k = 0; k < segments.size(); ++k) {
    // Start-of-stage volumes that select segment k.
    const Real sel_lo = (k == 0) ? -inf : segments[k].volume;
    const Real sel_hi =
        (k + 1 < segments.size()) ? segments[k + 1].volume : inf;
    if (sel_lo > hi || sel_hi <= lo) {
      continue;  // never selected inside [emin, emax]
    }
    check_seepage_line(out,
                       segments[k].slope,
                       segments[k].constant,
                       qmin,
                       qmax,
                       emin,
                       emax,
                       tolerance,
                       k,
                       /*check_slope=*/false);
  }
  return out;
}

std::string describe_seepage_finding(const SeepageFinding& f)
{
  const auto where = segment_label(f.segment);
  const auto line = std::format(
      "q = {:.6g} + {:.6g}·V [m³/s, V in hm³]", f.constant, f.slope);
  switch (f.issue) {
    case SeepageIssue::hidden_vmin:
      return std::format(
          "{} {} implies a hidden volume floor: efin ≥ {:.6g} hm³ while it "
          "is active (emin = {:.6g} hm³; the seepage flow cannot go below "
          "its lower bound)",
          where,
          line,
          f.value,
          f.limit);
    case SeepageIssue::hidden_vmax:
      return std::format(
          "{} {} implies a hidden volume ceiling: efin ≤ {:.6g} hm³ while "
          "it is active (emax = {:.6g} hm³; the seepage flow cannot exceed "
          "its upper bound)",
          where,
          line,
          f.value,
          f.limit);
    case SeepageIssue::infeasible:
      return std::format(
          "{} {} leaves no feasible volume: the seepage flow bounds imply "
          "efin in [{:.6g}, {:.6g}] hm³, outside [emin, emax]; the LP is "
          "infeasible whenever this line is active",
          where,
          line,
          f.value,
          f.limit);
    case SeepageIssue::negative_slope:
      return std::format(
          "{} {} has a negative slope ({:.6g} m³/s per hm³): seepage "
          "falling with the volume is non-physical (sign or unit error?)",
          where,
          line,
          f.value);
    case SeepageIssue::non_monotone:
      return std::format(
          "{} break-point {:.6g} hm³ is not above the previous one "
          "({:.6g} hm³): break-points must increase strictly",
          where,
          f.value,
          f.limit);
    case SeepageIssue::uncovered:
      return std::format(
          "first break-point {:.6g} hm³ lies above emin = {:.6g} hm³: "
          "volumes below it extrapolate segment 0",
          f.value,
          f.limit);
    case SeepageIssue::discontinuous:
      return std::format(
          "{} jumps by {:.6g} m³/s at its break-point {:.6g} hm³ (the "
          "previous segment's line and {} disagree there)",
          where,
          f.value,
          f.limit,
          line);
    case SeepageIssue::non_convex:
      return std::format(
          "curve is not convex (segment {} slope {:.6g} m³/s per hm³ is below "
          "the "
          "previous one) but seepage_mode = max_of_lines evaluates it as "
          "the max of its lines: the rows force q ≥ {:.6g} m³/s already at "
          "{:.6g} hm³ and exceed the curve by up to {:.6g} m³/s (at "
          "{:.6g} hm³), a hidden volume floor in dry stages; use "
          "model_options.seepage_mode = convex_hull (LP, SDDP-valid), "
          "exact_mip (monolithic MIP) or segment_at_start (PLP) with "
          "seepage_mode_reservoirs listing this reservoir",
          f.segment,
          f.slope,
          f.value,
          f.limit,
          f.excess,
          f.excess_volume);
  }
  return {};
}

}  // namespace gtopt
