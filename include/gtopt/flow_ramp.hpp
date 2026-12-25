/**
 * @file      flow_ramp.hpp
 * @brief     Hydro outflow ramp / daily-band limits on a water flow column
 * @date      Mon Dec 21 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `FlowRamp` is the data of an environmental / operational ramping limit
 * on a hydro flow (turbined flow, bypass, river release), the hydropeaking
 * rules of the literature (Guisández et al. 2013, "The influence of
 * environmental constraints on the water value", Energies 6; maximum
 * ramping rates and maximum daily flow fluctuation):
 *
 * ```text
 *   -ramp_down · Δh_b  ≤  q_b − q_{b−1}  ≤  ramp_up · Δh_b     (per block)
 *   max_{b ∈ day d} q_b − min_{b ∈ day d} q_b  ≤  daily_band   (per day)
 * ```
 *
 * `q_b` [m³/s] is the flow column of the owning element (`Waterway.flow`
 * or the turbined flow of a `Turbine`), `Δh_b` [h] the real length of
 * block b.  The rows exist only on chronological stages (a load-duration
 * stage has no block order: one INFO line, no rows).
 *
 * ### JSON example (on a Turbine)
 * ```json
 * "flow_ramp": {
 *   "ramp_up": 40.0, "ramp_down": 25.0,
 *   "daily_band": 120.0, "initial_flow": 80.0
 * }
 * ```
 *
 * Distinct from `ReservoirDischargeLimit` (a volume-dependent CAP on the
 * flow, PLP `plpralco.dat`) and from `Commitment.ramp_up/down` (MW ramps
 * of the generator output).
 */

#pragma once

#include <format>
#include <string>
#include <string_view>

#include <gtopt/basic_types.hpp>

namespace gtopt
{

/**
 * @brief Ramp-rate and daily-band limits of a hydro flow column.
 *
 * Every field is optional; an unset limit writes no row.  Hard by
 * default; `penalty` (or `soft = true`) relaxes the rows with priced
 * slacks.
 */
struct FlowRamp
{
  /// Maximum flow increase rate [m³/s per h] between consecutive blocks.
  OptReal ramp_up {};
  /// Maximum flow decrease rate [m³/s per h] between consecutive blocks.
  OptReal ramp_down {};
  /// Maximum flow fluctuation within each 24 h day [m³/s]:
  /// `max_day q − min_day q ≤ daily_band` (two auxiliary columns per day).
  OptReal daily_band {};
  /// Flow of the block before the horizon start [m³/s]: the first block
  /// of the first stage ramps from it.  Unset = no ramp row for that
  /// first block.  Never used on a periodic stage (the ramp wraps) nor at
  /// an SDDP / cascade phase boundary (the previous flow is not a state).
  OptReal initial_flow {};
  /// Soft mode switch.  `true` relaxes the rows with non-negative slacks;
  /// unset = soft iff `penalty` is set.
  OptBool soft {};
  /// Slack price [$/(m³/s·h)].  Unset under `soft = true`: the energy
  /// value of the water, `demand_fail_cost × energy_factor`.
  OptReal penalty {};
  /// Energy conversion [MW per m³/s] used to price the default penalty.
  /// Unset: the turbine's `efficiency × production_factor` (Turbine
  /// owner) or 1 (Waterway owner).
  OptReal energy_factor {};

  /// True when at least one limit is set.
  [[nodiscard]] constexpr bool has_limits() const noexcept
  {
    return ramp_up.has_value() || ramp_down.has_value()
        || daily_band.has_value();
  }

  /// True when the rows carry priced slacks.
  [[nodiscard]] constexpr bool is_soft() const noexcept
  {
    return soft.value_or(penalty.has_value());
  }
};

/// Validation of a `FlowRamp`: empty when valid, else the error text
/// naming @p owner (e.g. "Turbine 'RALCO'").  Rates, band, initial flow
/// and penalty must be >= 0, the energy factor > 0.
[[nodiscard]] inline std::string flow_ramp_error(std::string_view owner,
                                                 const FlowRamp& ramp)
{
  const auto neg = [](const OptReal& v) { return v.has_value() && *v < 0.0; };
  if (neg(ramp.ramp_up) || neg(ramp.ramp_down) || neg(ramp.daily_band)
      || neg(ramp.initial_flow) || neg(ramp.penalty))
  {
    return std::format(
        "{} flow_ramp: ramp_up, ramp_down, daily_band, initial_flow and "
        "penalty must be >= 0",
        owner);
  }
  if (ramp.energy_factor.has_value() && *ramp.energy_factor <= 0.0) {
    return std::format("{} flow_ramp: energy_factor must be > 0", owner);
  }
  return {};
}

}  // namespace gtopt
