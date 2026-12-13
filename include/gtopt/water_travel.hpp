/**
 * @file      water_travel.hpp
 * @brief     Helpers of the water travel-time (routing) model
 * @date      Tue Dec  8 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Pure functions shared by `WaterTravelRoute` (LP assembly) and
 * `validate_planning` (input checks) for the travel-time model of every
 * water link (Waterway, Turbine outlet, Reservoir spill, FlowRight
 * return).  See docs/elements/hydro.md ("Water travel time") and
 * docs/formulation/mathematical-formulation.md for the formulation.
 *
 * Time convention: hours relative to the start of the stage being
 * assembled (blocks of earlier stages have negative times).
 */

#pragma once

#include <algorithm>
#include <format>
#include <string>
#include <string_view>

#include <gtopt/water_travel_mode.hpp>

namespace gtopt
{

/// hm³ per (m³/s · h): 3600 m³ / 10⁶.
inline constexpr double water_travel_hm3_per_m3s_h = 0.0036;

/// Length [h] of the intersection of the intervals `[a0, a1]` and
/// `[b0, b1]` (0 when they do not overlap).
[[nodiscard]] constexpr double interval_overlap(double a0,
                                                double a1,
                                                double b0,
                                                double b1) noexcept
{
  return std::max(0.0, std::min(a1, b1) - std::max(a0, b0));
}

/// Fraction of the release of a source interval `[s0, s1]` (constant
/// rate) that arrives during the target block `[t0, t1]` after a pure
/// lag of `tau` hours, expressed per unit of the target block's mean
/// rate: `overlap([t0 − τ, t1 − τ], [s0, s1]) / (t1 − t0)`.
///
/// Summed over the sources covering `[t0 − τ, t1 − τ]` the weights add
/// up to 1, so a constant release `q` arrives as `q`.  With hourly
/// blocks and `τ = n + f` the weights are `1 − f` for the block `n`
/// hours earlier and `f` for the block `n + 1` hours earlier — the
/// classic fractional split.
[[nodiscard]] constexpr double lag_weight(
    double t0, double t1, double s0, double s1, double tau) noexcept
{
  const double width = t1 - t0;
  if (width <= 0.0) {
    return 0.0;
  }
  return interval_overlap(t0 - tau, t1 - tau, s0, s1) / width;
}

/// Implicit-Euler coefficient of one linear-reservoir buffer: with
/// storage constant `k` [h] and step `dt` [h] the buffer update is
/// `S_t·(1 + dt/k) = S_{t−1} + 0.0036·dt·I_t`, outflow `S_t / (0.0036·k)`.
/// Returns `1 + dt/k`.
[[nodiscard]] constexpr double buffer_diag(double dt, double k) noexcept
{
  return 1.0 + (dt / k);
}

/// Input check of the travel-time fields of one water link.  `owner`
/// names the link in the message (e.g. "Waterway 'w1'", "Reservoir 'r1'
/// spill").  Returns an empty string when valid, else a one-line error
/// message naming the link and the field.
[[nodiscard]] std::string water_travel_error(std::string_view owner,
                                             const WaterTravelFields& f);

/// Input check of an element whose own link carries the travel-time
/// fields (Waterway, Turbine, FlowRight): owner "<Class> '<name>'".
template<typename Element>
  requires requires(const Element& e) {
    e.water_travel();
    e.name;
  }
[[nodiscard]] std::string water_travel_error(const Element& element)
{
  return water_travel_error(
      std::format("{} '{}'", Element::class_name.full_name(), element.name),
      element.water_travel());
}

}  // namespace gtopt
