/**
 * @file      reservoir_seepage_check.hpp
 * @brief     Cheap checks of the reservoir seepage line
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The seepage row of `ReservoirSeepageLP` is the equality
 *
 * ```text
 * q_filt = constant + slope · efin,      q_filt ∈ [qmin, qmax]
 * ```
 *
 * where `q_filt` is the seepage waterway's flow column (bounds
 * `[fmin, fmax]`, `fmin` = 0 by default) and `(slope, constant)` is the
 * scalar / per-stage line or the piecewise segment selected at the
 * start-of-stage volume.  The flow bounds therefore restrict the volume:
 *
 * ```text
 * slope > 0:  (qmin − constant)/slope  ≤  efin  ≤  (qmax − constant)/slope
 * ```
 *
 * With `constant < 0` and `qmin = 0` that is a hidden floor
 * `efin ≥ −constant/slope` above the declared `emin`; with a finite
 * `qmax` a hidden ceiling below `emax`.  An ill-formed piecewise curve
 * (non-monotone break-points, a jump at a break-point, a first
 * break-point above `emin`) gives a wrong line around the volume the
 * segment is selected at.
 *
 * The functions here are pure and O(segments); `validate_planning`
 * (structure of the segments) and `ReservoirSeepageLP::add_to_lp`
 * (bands against the resolved stage bounds) call them and report the
 * findings according to `sanity_options.seepage_check`.
 */

#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/reservoir_seepage.hpp>
#include <gtopt/seepage_check_enums.hpp>

namespace gtopt
{

/// Volume band [hm³] that the seepage row leaves to `efin`.
struct SeepageBand
{
  Real vmin {0.0};  ///< Implied lower volume (−∞ when unbounded).
  Real vmax {0.0};  ///< Implied upper volume (+∞ when unbounded).

  [[nodiscard]] constexpr bool empty() const noexcept { return vmin > vmax; }
};

/// Kind of a seepage-line finding.
enum class SeepageIssue : uint8_t
{
  hidden_vmin,  ///< implied vmin above emin (value = vmin, limit = emin)
  hidden_vmax,  ///< implied vmax below emax (value = vmax, limit = emax)
  infeasible,  ///< no volume in [emin, emax] satisfies the row (error)
  negative_slope,  ///< slope < 0 (value = slope)
  non_monotone,  ///< break-point ≤ previous (value = V_k, limit = V_{k-1})
  uncovered,  ///< first break-point above emin (value = V_0, limit = emin)
  discontinuous,  ///< jump at a break-point (value = jump, limit = V_k)
};

/// One finding of the seepage-line check.
struct SeepageFinding
{
  SeepageIssue issue {SeepageIssue::hidden_vmin};
  /// Segment index, or `npos` for a plain (non-piecewise) line.
  std::size_t segment {npos};
  Real value {0.0};
  Real limit {0.0};
  Real slope {0.0};  ///< Slope of the line / segment concerned.
  Real constant {0.0};  ///< Constant (y-intercept) of the line / segment.

  static constexpr std::size_t npos = static_cast<std::size_t>(-1);

  /// `infeasible` is an input error in every mode but `off`.
  [[nodiscard]] constexpr bool always_error() const noexcept
  {
    return issue == SeepageIssue::infeasible;
  }
};

/// Implied `efin` band of `q = constant + slope · efin`, `q ∈ [qmin, qmax]`.
/// Bounds at or beyond ±1e20 are treated as infinite.  A zero slope gives
/// (−∞, +∞) when `constant ∈ [qmin, qmax]` and an empty band otherwise.
[[nodiscard]] SeepageBand implied_seepage_band(Real slope,
                                               Real constant,
                                               Real qmin,
                                               Real qmax) noexcept;

/// Check one line against the stage volume bounds [emin, emax].  Appends
/// `infeasible`, else `hidden_vmin` / `hidden_vmax`; plus
/// `negative_slope` when @p check_slope is set.
void check_seepage_line(std::vector<SeepageFinding>& out,
                        Real slope,
                        Real constant,
                        Real qmin,
                        Real qmax,
                        Real emin,
                        Real emax,
                        Real tolerance,
                        std::size_t segment = SeepageFinding::npos,
                        bool check_slope = true);

/// Structural checks of a piecewise curve (no volume bounds needed):
/// `non_monotone` break-points, `discontinuous` line at a break-point
/// (|jump| > tolerance, in m³/s) and `negative_slope` segments.
[[nodiscard]] std::vector<SeepageFinding> check_seepage_segments_structure(
    std::span<const ReservoirSeepageSegment> segments, Real tolerance);

/// Band checks of every segment that can be selected for a start-of-stage
/// volume in [emin, emax] (segment k is selected for V in
/// [V_k, V_{k+1}); segment 0 also below V_0), plus `uncovered` when the
/// first break-point lies above emin.  Slopes are not re-checked (see
/// `check_seepage_segments_structure`).
[[nodiscard]] std::vector<SeepageFinding> check_seepage_segments_band(
    std::span<const ReservoirSeepageSegment> segments,
    Real qmin,
    Real qmax,
    Real emin,
    Real emax,
    Real tolerance);

/// Human-readable description of @p f (values with units), without the
/// element prefix.
[[nodiscard]] std::string describe_seepage_finding(const SeepageFinding& f);

}  // namespace gtopt
