/**
 * @file      json_battery.hpp
 * @brief     JSON serialization support for Battery objects
 * @date      Wed Apr  2 01:54:12 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module provides JSON serialization and deserialization capabilities
 * for Battery objects using the DAW JSON Link library. It defines a JSON data
 * contract that maps Battery class members to their corresponding JSON fields,
 * enabling seamless conversion between C++ objects and JSON representations.
 *
 * The contract includes support for optional fields with null values and
 * various numeric and string types that are commonly used in battery
 * configuration and optimization scenarios.
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/battery.hpp>
#include <gtopt/json/json_basic_types.hpp>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_single_id.hpp>

namespace daw::json
{
using gtopt::Battery;

template<>
struct json_data_contract<Battery>
{
  /// @brief Member list defining the JSON-to-C++ field mapping
  using type = json_member_list<
      json_number<"uid", Uid>,  ///< Unique identifier
      json_string<"name", Name>,  ///< Battery name
      json_variant_null<"active", OptActive, jvtl_Active>,  ///< Activation
                                                            ///< status
      json_string_null<"type", OptName>,  ///< Optional battery type tag
      json_string_null<"description", OptName>,  ///< Optional free-text
                                                 ///< description
      json_variant_null<"bus",
                        OptSingleId,
                        jvtl_SingleId>,  ///< Bus (unified definition)
      json_variant_null<"pricing_node", OptSingleId, jvtl_SingleId>,
      json_variant_null<"source_generator",
                        OptSingleId,
                        jvtl_SingleId>,  ///< Source generator for coupled mode
      json_variant_null<"charge_source",
                        OptSingleId,
                        jvtl_SingleId>,  ///< Generator bounding the charge
      json_variant_null<"input_efficiency",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,  ///< Input efficiency schedule
      json_variant_null<"output_efficiency",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,  ///< Output efficiency schedule
      json_variant_null<"annual_standing_loss",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,  ///< Annual energy loss factor
      json_variant_null<"emin",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,  ///< Minimum energy level
                                                 ///< — scalar or 2-D
                                                 ///< per-(stage, block)
      json_variant_null<"emax",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,  ///< Maximum energy level
                                                 ///< — scalar or 2-D
                                                 ///< per-(stage, block)
      json_variant_null<"ecost",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,  ///< Storage usage cost
      json_number_null<"eini", OptReal>,  ///< Initial energy (optional)
      json_number_null<"efin", OptReal>,  ///< Final energy (optional)
      json_number_null<"efin_cost", OptReal>,  ///< Soft-efin slack cost
      json_string_null<"efin_mode", OptName>,
      ///< [$/MWh]; if set, slack
      ///< column priced at this
      ///< value, otherwise hard
      ///< efin row.
      json_variant_null<"soft_emin",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,  ///< Soft minimum energy
      json_variant_null<"soft_emin_cost",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,  ///< Soft emin penalty cost
      json_variant_null<"pmax_charge",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,  ///< Max charging power
                                                 ///< (TB schedule)
      json_variant_null<"pmax_discharge",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,  ///< Max discharging power
                                                 ///< (TB schedule)
      json_variant_null<"pmin_charge",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,  ///< Min charging power
                                                 ///< — UC.jl Minimum
                                                 ///< charge rate
      json_variant_null<"pmin_discharge",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,  ///< Min discharging power
                                                 ///< — UC.jl Minimum
                                                 ///< discharge rate
      json_variant_null<"discharge_cost",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,  ///< Per-MWh discharge cost
      json_variant_null<"charge_cost",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,  ///< Charge cost
      json_variant_null<"capacity",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,  ///< Capacity
      json_variant_null<"expcap",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,  ///< Expansion capacity
      json_variant_null<"expmod",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,  ///< Expansion model
      json_variant_null<"capmax",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,  ///< Maximum capacity
      json_variant_null<"annual_capcost",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,  ///< Annual capacity cost
      json_variant_null<"annual_derating",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,  ///< Annual derating factor
      json_bool_null<"integer_expmod", OptBool>,  ///< Integer expansion modules
      json_variant_null<"overnight_capcost",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"economic_life",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"wacc", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"fixed_om_cost",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_bool_null<"use_state_variable", OptBool>,  ///< Stage/phase coupling
      json_bool_null<"daily_cycle", OptBool>,  ///< Daily cycle operation
      json_variant_null<"cycle_close",
                        OptCycleCloseSched,
                        jvtl_CycleCloseSched>,
      json_string_null<"storage_integration", OptName>,
      json_number_null<"max_cycles_day", OptReal>,  ///< Daily throughput
                                                    ///< limit (PLEXOS Max
                                                    ///< Cycles Day): hard
                                                    ///< Σ discharge·Δt ≤
                                                    ///< N·capacity per day
      json_bool_null<"commitment", OptBool>,  ///< Conditional rate floors
                                              ///< via Converter integer
                                              ///< binary
      json_bool_null<"exclusive_charge_discharge",
                     OptBool>,  ///< u_charge + u_discharge ≤ 1 per
                                ///< block (default true with commitment)
      json_bool_null<"mode_binary", OptBool>,  ///< One per-block
                                               ///< exclusivity binary
      json_number_null<"reserve_sustain_hours",
                       OptReal>,  ///< Native BESS reserve rows (T [h])
      json_bool_null<"reserve_discharge_credit",
                     OptBool>,  ///< Credit discharge in down headroom
      json_number_null<"reserve_energy_usage_up", OptReal>,
      json_number_null<"reserve_energy_usage_down", OptReal>,
      json_variant_null<"power_capacity",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"power_expcap",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"power_expmod",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"power_capmax",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"power_annual_capcost",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"power_annual_derating",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"power_overnight_capcost",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"power_fixed_om_cost",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_number_null<"energy_power_ratio", OptReal>,
      json_variant_null<"offtake", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_number_null<"cost_eps", OptReal>,
      json_string_null<"flow_mode", OptName>,
      json_number_null<"lat", OptReal>,
      json_number_null<"lon", OptReal>,
      json_number_null<"cycle_window", OptReal>,
      json_number_null<"energy_equivalent_factor", OptReal>>;

  /**
   * @brief Converts a Battery object to a tuple for JSON serialization
   *
   * @param battery The Battery object to serialize
   * @return constexpr auto Tuple containing all battery members in the order
   * defined in type
   */
  [[nodiscard]] constexpr static auto to_json_data(Battery const& battery)
  {
    return std::forward_as_tuple(battery.uid,
                                 battery.name,
                                 battery.active,
                                 battery.type,
                                 battery.description,
                                 battery.bus,
                                 battery.pricing_node,
                                 battery.source_generator,
                                 battery.charge_source,
                                 battery.input_efficiency,
                                 battery.output_efficiency,
                                 battery.annual_standing_loss,
                                 battery.emin,
                                 battery.emax,
                                 battery.ecost,
                                 battery.eini,
                                 battery.efin,
                                 battery.efin_cost,
                                 battery.efin_mode,
                                 battery.soft_emin,
                                 battery.soft_emin_cost,
                                 battery.pmax_charge,
                                 battery.pmax_discharge,
                                 battery.pmin_charge,
                                 battery.pmin_discharge,
                                 battery.discharge_cost,
                                 battery.charge_cost,
                                 battery.capacity,
                                 battery.expcap,
                                 battery.expmod,
                                 battery.capmax,
                                 battery.annual_capcost,
                                 battery.annual_derating,
                                 battery.integer_expmod,
                                 battery.overnight_capcost,
                                 battery.economic_life,
                                 battery.wacc,
                                 battery.fixed_om_cost,
                                 battery.use_state_variable,
                                 battery.daily_cycle,
                                 battery.cycle_close,
                                 battery.storage_integration,
                                 battery.max_cycles_day,
                                 battery.commitment,
                                 battery.exclusive_charge_discharge,
                                 battery.mode_binary,
                                 battery.reserve_sustain_hours,
                                 battery.reserve_discharge_credit,
                                 battery.reserve_energy_usage_up,
                                 battery.reserve_energy_usage_down,
                                 battery.power_capacity,
                                 battery.power_expcap,
                                 battery.power_expmod,
                                 battery.power_capmax,
                                 battery.power_annual_capcost,
                                 battery.power_annual_derating,
                                 battery.power_overnight_capcost,
                                 battery.power_fixed_om_cost,
                                 battery.energy_power_ratio,
                                 battery.offtake,
                                 battery.cost_eps,
                                 battery.flow_mode,
                                 battery.lat,
                                 battery.lon,
                                 battery.cycle_window,
                                 battery.energy_equivalent_factor);
  }
};
}  // namespace daw::json
