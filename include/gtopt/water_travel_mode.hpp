/**
 * @file      water_travel_mode.hpp
 * @brief     Water travel-time (routing) mode shared by every water link
 * @date      Tue Dec  8 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every element that carries water to a downstream junction can delay
 * it: Waterway (`junction_b`), Turbine built-in outlet (`junction_b`),
 * Reservoir spill (`spill_junction`) and FlowRight return / bypass
 * (`junction_b`).  They share the field set `travel_time`,
 * `travel_mode`, `travel_buffers`, `initial_transit_flow` (Reservoir:
 * `spill_` prefix) and one LP implementation (`WaterTravelRoute`,
 * water_travel_route.hpp).
 */

#pragma once

#include <array>
#include <cstdint>
#include <span>

#include <gtopt/basic_types.hpp>
#include <gtopt/enum_option.hpp>

namespace gtopt
{

/**
 * @brief Water travel-time (routing) model of a water link.
 *
 * - ``none``: instantaneous arrival (the classic formulation; the LP is
 *   identical to a link without travel-time fields).
 * - ``lag``: pure translation by ``travel_time`` hours.  The arrival in
 *   a block is the release over the block's window shifted back by
 *   ``travel_time``; a fractional delay splits over two hourly blocks
 *   and non-uniform blocks use the exact time overlap.
 * - ``buffer``: a cascade of ``travel_buffers`` linear reservoirs
 *   (Nash) with total lag ``travel_time``: each buffer stores water and
 *   releases ``S / k`` with ``k = travel_time / travel_buffers``
 *   (implicit Euler, mass-conserving, attenuates the wave).
 */
enum class WaterTravelMode : std::uint8_t
{
  none = 0,  ///< Instantaneous (default)
  lag = 1,  ///< Pure time lag of `travel_time` hours
  buffer = 2,  ///< Linear-reservoir (Nash) routing buffers
};

inline constexpr auto water_travel_mode_entries =
    std::to_array<EnumEntry<WaterTravelMode>>({
        {.name = "none", .value = WaterTravelMode::none},
        {.name = "lag", .value = WaterTravelMode::lag},
        {.name = "buffer", .value = WaterTravelMode::buffer},
    });

[[nodiscard]] constexpr auto enum_entries(WaterTravelMode /*tag*/) noexcept
{
  return std::span {water_travel_mode_entries};
}

/// Largest accepted `travel_buffers` (one cross-phase state variable per
/// buffer).
inline constexpr int max_water_travel_buffers = 8;

/// Read-only view of the four travel-time fields of one water link.
struct WaterTravelFields
{
  const OptReal& travel_time;
  const OptName& travel_mode;
  const OptInt& travel_buffers;
  const OptReal& initial_transit_flow;

  /// Resolved routing model: `travel_mode` when set (an unknown name
  /// resolves to `none`; validation reports it), else `lag` when
  /// `travel_time > 0`, else `none`.
  [[nodiscard]] constexpr WaterTravelMode mode() const noexcept
  {
    if (travel_mode.has_value()) {
      return enum_from_name<WaterTravelMode>(*travel_mode)
          .value_or(WaterTravelMode::none);
    }
    return travel_time.value_or(0.0) > 0.0 ? WaterTravelMode::lag
                                           : WaterTravelMode::none;
  }
};

}  // namespace gtopt
