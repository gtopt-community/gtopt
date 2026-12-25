/**
 * @file      water_travel_buffer.hpp
 * @brief     Linear-reservoir buffer of a routed water link (a StorageLP)
 * @date      Tue Dec  8 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `travel_mode = buffer` routes a link's water through a Nash cascade of
 * linear reservoirs.  Each reservoir is a stock, so it is an ordinary
 * storage of the common base (`StorageLP<ObjectLP<WaterTravelBuffer>>`):
 * volume balance, start level (`eini` at the horizon start, the previous
 * stage's `efin` in the same phase, `sini` + state link across phases),
 * end-state registration with an energy factor (VOLL-priced slack), scaling and
 * duals all come from StorageLP.  The routing only adds the linear
 * outflow law `Q = S / (0.0036·k)` as one row per block on the storage's
 * level column.  The data struct is internal (no JSON): WaterTravelRoute
 * fills it from the link fields.
 */

#pragma once

#include <array>
#include <string_view>

#include <gtopt/basic_types.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object_lp.hpp>
#include <gtopt/storage_lp.hpp>
#include <gtopt/water_travel_mode.hpp>

namespace gtopt
{

/// Storage fields of one routing buffer [hm³] (the StorageLP contract).
struct WaterTravelBuffer
{
  static constexpr LPClassName class_name {"WaterTravelBuffer"};

  Uid uid {unknown_uid};  ///< Uid of the routed link
  Name name {};
  OptActive active {};  ///< Per-stage activity of the link
  OptTBRealFieldSched emin {};  ///< unset = 0 hm³
  OptTBRealFieldSched emax {};  ///< unset = unbounded
  OptTBRealFieldSched ecost {};
  OptTRealFieldSched annual_standing_loss {};  ///< none: water is routed
  OptTBRealFieldSched soft_emin {};
  OptTBRealFieldSched soft_emin_cost {};
  OptReal eini {};  ///< 0.0036·k·initial_transit_flow [hm³]
  OptReal efin {};
  OptReal efin_cost {};
  OptName efin_mode {};  ///< "hard" | "soft" (#1104); unset: soft
                         ///< when efin_cost > 0, else hard
};

using WaterTravelBufferLP = StorageLP<ObjectLP<WaterTravelBuffer>>;

/// Class names of the buffers of one link kind (state keys and LP
/// labels: `<Kind>Buffer<i>`, uid = the link uid).
using WaterTravelBufferClasses =
    std::array<LPClassName, max_water_travel_buffers>;

inline constexpr WaterTravelBufferClasses waterway_buffer_classes {
    LPClassName {"WaterwayBuffer1"},
    LPClassName {"WaterwayBuffer2"},
    LPClassName {"WaterwayBuffer3"},
    LPClassName {"WaterwayBuffer4"},
    LPClassName {"WaterwayBuffer5"},
    LPClassName {"WaterwayBuffer6"},
    LPClassName {"WaterwayBuffer7"},
    LPClassName {"WaterwayBuffer8"},
};
inline constexpr WaterTravelBufferClasses turbine_buffer_classes {
    LPClassName {"TurbineBuffer1"},
    LPClassName {"TurbineBuffer2"},
    LPClassName {"TurbineBuffer3"},
    LPClassName {"TurbineBuffer4"},
    LPClassName {"TurbineBuffer5"},
    LPClassName {"TurbineBuffer6"},
    LPClassName {"TurbineBuffer7"},
    LPClassName {"TurbineBuffer8"},
};
inline constexpr WaterTravelBufferClasses reservoir_spill_buffer_classes {
    LPClassName {"ReservoirSpillBuffer1"},
    LPClassName {"ReservoirSpillBuffer2"},
    LPClassName {"ReservoirSpillBuffer3"},
    LPClassName {"ReservoirSpillBuffer4"},
    LPClassName {"ReservoirSpillBuffer5"},
    LPClassName {"ReservoirSpillBuffer6"},
    LPClassName {"ReservoirSpillBuffer7"},
    LPClassName {"ReservoirSpillBuffer8"},
};
inline constexpr WaterTravelBufferClasses flow_right_buffer_classes {
    LPClassName {"FlowRightBuffer1"},
    LPClassName {"FlowRightBuffer2"},
    LPClassName {"FlowRightBuffer3"},
    LPClassName {"FlowRightBuffer4"},
    LPClassName {"FlowRightBuffer5"},
    LPClassName {"FlowRightBuffer6"},
    LPClassName {"FlowRightBuffer7"},
    LPClassName {"FlowRightBuffer8"},
};

}  // namespace gtopt
