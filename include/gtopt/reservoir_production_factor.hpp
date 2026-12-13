/**
 * @file      reservoir_production_factor.hpp
 * @brief     Piecewise-linear turbine production factor as a function of
 *            reservoir volume (hydraulic head)
 * @date      Mon Mar 10 17:00:00 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Models the PLP "rendimiento" concept: each reservoir may provide a
 * piecewise-linear concave function that maps current reservoir volume
 * [hm³] to turbine conversion rate [MW·s/m³].
 *
 * ### Piecewise-linear evaluation (matches PLP Fortran `FRendimientos`)
 *
 * The production factor is the **minimum** over all segments (concave
 * envelope):
 *
 * ```text
 * prod_factor(V) = min_i { constant_i + slope_i × (V − volume_i) }
 * ```
 *
 * Here `constant_i` is the production factor **at the breakpoint** `volume_i`
 * (point-slope form).  This matches the PLP Fortran function
 * `FRendimientos` in `plp-frendim.f`:
 *
 * ```text
 * f(V) = min_i ( constant_i + slope_i * (V - volume_i) )
 * ```
 *
 * **Note**: This differs from `ReservoirSeepageSegment` where `constant` is
 * the y-intercept at V = 0.  For production factor, `constant` is the value
 * **at** the breakpoint (point-slope form), not the y-intercept.
 *
 * Slopes must be given in **decreasing** order so the function is concave.
 *
 * ### Volume used for SDDP updates
 *
 * During SDDP iterations, the conversion-rate LP coefficient is updated
 * using the **average volume** `vavg = (vini + vfin) / 2` from the
 * previous LP solve, providing a better linearization point than using
 * only the initial volume.
 *
 * ### JSON Example
 * ```json
 * {
 *   "uid": 1,
 *   "name": "eff_colbun",
 *   "turbine": "COLBUN",
 *   "reservoir": "COLBUN",
 *   "mean_production_factor": 1.53,
 *   "segments": [
 *     { "volume": 0.0, "slope": 0.0002294, "constant": 1.2558 }
 *   ]
 * }
 * ```
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <vector>

#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>
#include <gtopt/single_id.hpp>

namespace gtopt
{

/**
 * @brief One segment of the piecewise-linear production factor curve
 *
 * Each segment contributes `constant + slope × (V − volume)` to the
 * concave envelope.  The overall production factor at volume V is the
 * minimum over all segments (matching PLP Fortran `FRendimientos`).
 *
 * **Note**: Unlike `ReservoirSeepageSegment` where `constant` is the
 * y-intercept at V = 0, here `constant` is the production factor value
 * **at the breakpoint** `volume` (point-slope form).
 */
struct ProductionFactorSegment
{
  Real volume {0.0};  ///< Volume breakpoint [hm³] (Fortran `Bordes`)
  Real slope {
      0.0,
  };  ///< Slope at this breakpoint [prod.factor per hm³] (`Pendientes`)
  Real constant {0.0};  ///< Prod.factor at breakpoint [MW·s/m³] (`Constantes`)
};

/**
 * @brief Reservoir-dependent turbine production factor (PLP "rendimiento")
 *
 * Associates a turbine with a reservoir and provides a piecewise-linear
 * concave function mapping reservoir volume to turbine conversion rate.
 * When used with the SDDP solver, the conversion-rate LP coefficient is
 * updated at each forward-pass iteration based on the average reservoir
 * volume `vavg = (vini + vfin) / 2` from the previous LP solve.
 *
 * @see Turbine for the turbine whose production_factor is modulated
 * @see Reservoir for the reservoir whose volume drives the function
 * @see TurbineLP for the LP coefficient update mechanism
 */
struct ReservoirProductionFactor
{
  /// Canonical class-name constant used in LP row labels and config
  /// fields like `VariableScale::class_name`.  Single source of truth —
  /// `ReservoirProductionFactorLP` exposes no separate `ClassName`
  /// member; callers reach the constant via
  /// `ReservoirProductionFactor::class_name` directly (or
  /// `ReservoirProductionFactorLP::Element::class_name` in generic
  /// contexts).
  static constexpr LPClassName class_name {"ReservoirProductionFactor"};

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)

  SingleId turbine {unknown_uid};  ///< ID of the related turbine
  SingleId reservoir {unknown_uid};  ///< ID of the related reservoir

  /// Default of an unset `mean_production_factor` for every LP consumer.
  static constexpr Real default_mean_production_factor = 1.0;

  /// Fallback / average production factor [MW·s/m³].  Unset (JSON key
  /// absent or null) is kept distinct from an explicit value: the
  /// energy-equivalent chain then evaluates the head curve; every other
  /// consumer reads mean_production_factor_or_default() (1.0).
  OptReal mean_production_factor {};

  std::vector<ProductionFactorSegment>
      segments {};  ///< Piecewise-linear segments (slopes in decreasing order)

  /// Effective mean production factor: the explicit value, else 1.0.
  [[nodiscard]] constexpr auto mean_production_factor_or_default()
      const noexcept -> Real
  {
    return mean_production_factor.value_or(default_mean_production_factor);
  }
};

/**
 * @brief Evaluate the piecewise-linear concave production factor function
 *
 * Implements the PLP `FRendimientos` function (plp-frendim.f):
 *
 * ```text
 * result = min over all segments of
 *          { constant_i + slope_i × (volume − volume_breakpoint_i) }
 * ```
 *
 * Here `constant_i` is the production factor **at** breakpoint_i (point-slope
 * form).  This is the concave-envelope minimum, matching the Fortran:
 *
 * ```text
 * f(V) = min_i ( constant_i + slope_i * (V - volume_i) )
 * ```
 *
 * **Difference from seepage**: `ReservoirSeepageSegment.constant` is the
 * y-intercept (value at V = 0), while `ProductionFactorSegment.constant` is
 * the value at the breakpoint.  ReservoirSeepage uses range-based segment
 * selection; production factor uses concave-envelope minimum.
 *
 * Returns at least 0.0 (production factor cannot be negative).
 *
 * @param segments The piecewise-linear segments
 * @param volume Current reservoir volume [hm³]
 * @return Efficiency value (non-negative)
 */
[[nodiscard]] inline auto evaluate_production_factor(
    const std::vector<ProductionFactorSegment>& segments, Real volume) noexcept
    -> Real
{
  if (segments.empty()) {
    return 1.0;
  }
  auto result = std::numeric_limits<Real>::max();
  for (const auto& seg : segments) {
    const auto val = seg.constant + (seg.slope * (volume - seg.volume));
    result = std::min(result, val);
  }
  return std::max(result, 0.0);
}

/**
 * @brief Slope `pf'(V)` of the active segment of the concave curve
 *
 * The active segment is the one attaining the minimum in
 * `evaluate_production_factor`; at a kink (two segments tie) the smaller
 * slope is returned, the conservative super-gradient (least head value).
 * Where the curve is clamped to 0 (`pf(V) <= 0`) the slope is 0.
 * Empty segments: 0 (the constant fallback 1.0 has no volume
 * dependence).
 */
[[nodiscard]] inline auto production_factor_slope(
    const std::vector<ProductionFactorSegment>& segments, Real volume) noexcept
    -> Real
{
  auto best = std::numeric_limits<Real>::max();
  Real slope = 0.0;
  for (const auto& seg : segments) {
    const auto val = seg.constant + (seg.slope * (volume - seg.volume));
    const auto tol = 1e-12 * std::max(1.0, std::abs(val));
    if (val < best - tol || (std::abs(val - best) <= tol && seg.slope < slope))
    {
      best = val;
      slope = seg.slope;
    }
  }
  return best > 0.0 ? slope : 0.0;
}

/**
 * @brief Largest production factor of the curve on `[lo, hi]`
 *
 * A min of lines attains its maximum on an interval at an end point or
 * at a kink (the crossing of two lines), so the candidates are `lo`,
 * `hi` and every pairwise crossing inside the interval.
 */
[[nodiscard]] inline auto max_production_factor(
    const std::vector<ProductionFactorSegment>& segments,
    Real lo,
    Real hi) noexcept -> Real
{
  auto best = std::max(evaluate_production_factor(segments, lo),
                       evaluate_production_factor(segments, hi));
  for (std::size_t i = 0; i < segments.size(); ++i) {
    for (std::size_t j = i + 1; j < segments.size(); ++j) {
      const auto& a = segments[i];
      const auto& b = segments[j];
      const auto ds = a.slope - b.slope;
      if (ds == 0.0) {
        continue;
      }
      // a.c + a.s (x - a.v) = b.c + b.s (x - b.v)
      const auto x = ((b.constant - (b.slope * b.volume))
                      - (a.constant - (a.slope * a.volume)))
          / ds;
      if (x > lo && x < hi) {
        best = std::max(best, evaluate_production_factor(segments, x));
      }
    }
  }
  return best;
}

}  // namespace gtopt
