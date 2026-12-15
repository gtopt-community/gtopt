/**
 * @file      water_travel.cpp
 * @brief     Input checks of the water travel-time model
 * @date      Tue Dec  8 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cmath>
#include <format>
#include <string>
#include <string_view>

#include <gtopt/enum_option.hpp>
#include <gtopt/water_travel.hpp>

namespace gtopt
{

std::string water_travel_error(std::string_view owner,
                               const WaterTravelFields& f)
{
  if (f.travel_mode.has_value()
      && !enum_from_name<WaterTravelMode>(*f.travel_mode).has_value())
  {
    return std::format("{}: travel_mode '{}' is not one of none, lag, buffer",
                       owner,
                       *f.travel_mode);
  }
  if (f.travel_time.has_value()
      && (!std::isfinite(*f.travel_time) || *f.travel_time < 0.0))
  {
    return std::format("{}: travel_time must be a finite value >= 0 h (got {})",
                       owner,
                       *f.travel_time);
  }
  if (f.travel_buffers.has_value()
      && (*f.travel_buffers < 1
          || *f.travel_buffers > max_water_travel_buffers))
  {
    return std::format("{}: travel_buffers must be in 1..{} (got {})",
                       owner,
                       max_water_travel_buffers,
                       *f.travel_buffers);
  }
  if (f.initial_transit_flow.has_value()
      && (!std::isfinite(*f.initial_transit_flow)
          || *f.initial_transit_flow < 0.0))
  {
    return std::format(
        "{}: initial_transit_flow must be a finite value >= 0 m3/s (got {})",
        owner,
        *f.initial_transit_flow);
  }
  if (f.mode() == WaterTravelMode::buffer && f.travel_time.value_or(0.0) <= 0.0)
  {
    return std::format("{}: travel_mode 'buffer' needs travel_time > 0 h",
                       owner);
  }
  return {};
}

}  // namespace gtopt
