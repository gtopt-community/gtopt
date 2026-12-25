/**
 * @file      json_lng_terminal.hpp
 * @brief     JSON serialization for LngTerminal and LngGeneratorLink
 * @date      Sun Apr 13 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_single_id.hpp>
#include <gtopt/json/json_trailing_alias.hpp>
#include <gtopt/lng_terminal.hpp>

namespace daw::json
{
using gtopt::LngGeneratorLink;
using gtopt::LngTerminal;

template<>
struct json_data_contract<LngGeneratorLink>
{
  using type = json_member_list<json_variant<"generator", SingleId>,
                                json_number<"heat_rate", Real>>;

  constexpr static auto to_json_data(LngGeneratorLink const& link)
  {
    return std::forward_as_tuple(link.generator, link.heat_rate);
  }
};

template<>
struct json_data_contract<LngTerminal>
{
  static constexpr std::string_view canonical_key = "energy_equivalent_factor";
  static constexpr std::string_view alias_key = "mean_production_factor";
  /// Folds the trailing deprecated `mean_production_factor` key into
  /// `energy_equivalent_factor` (member 35 of the list below).
  using constructor_t = gtopt::
      TrailingAliasConstructor<LngTerminal, 36, canonical_key, alias_key>;
  static constexpr gtopt::OptReal no_alias {};
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_variant_null<"emin", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"emax", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"ecost", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_number_null<"eini", OptReal>,
      json_number_null<"efin", OptReal>,
      json_number_null<"efin_cost", OptReal>,
      json_string_null<"efin_mode", OptName>,
      json_variant_null<"annual_standing_loss",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_number_null<"sendout_max", OptReal>,
      json_number_null<"sendout_min", OptReal>,
      json_bool_null<"enforce_sendout", OptBool>,
      json_bool_null<"use_generator_fuel_curve", OptBool>,
      json_number_null<"reserve_sustain_hours", OptReal>,
      json_number_null<"reserve_gas_usage", OptReal>,
      json_variant_null<"delivery", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"delivery_cost",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_string_null<"delivery_mode", OptName>,
      json_bool_null<"room_bound", OptBool>,
      json_variant_null<"diversion_cost",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"diversion_value",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_number_null<"diversion_max", OptReal>,
      json_bool_null<"diversion_integer", OptBool>,
      json_string_null<"surplus_mode", OptName>,
      json_number_null<"spot_cargo_volume", OptReal>,
      json_variant_null<"spot_cargo_max",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"spot_cost", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_bool_null<"spot_integer", OptBool>,
      json_number_null<"spot_annual_max", OptReal>,
      json_number_null<"flare_cost", OptReal>,
      json_number_null<"flare_capacity", OptReal>,
      json_number_null<"flare_co2_factor", OptReal>,
      json_number_null<"flare_ch4_factor", OptReal>,
      json_bool_null<"use_state_variable", OptBool>,
      json_number_null<"energy_equivalent_factor", OptReal>,
      json_variant_null<"soft_emin",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_variant_null<"soft_emin_cost",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_number_null<"flow_conversion_rate", OptReal>,
      json_array_null<"generators", Array<LngGeneratorLink>, LngGeneratorLink>,
      json_variant_null<"gas_node", OptSingleId, jvtl_SingleId>,
      json_number_null<"regas_factor", OptReal>,
      json_number_null<"combustion_co2_factor", OptReal>,
      json_number_null<"regas_fuel_share", OptReal>,
      json_number_null<"regas_co2_factor", OptReal>,
      json_number_null<"regas_ch4_factor", OptReal>,
      json_number_null<"regas_fugitive_factor", OptReal>,
      json_number_null<"boil_off_handling_cost", OptReal>,
      // Deprecated alias of `energy_equivalent_factor` (folded by the
      // constructor; never emitted).
      json_number_null<"mean_production_factor", OptReal>>;

  constexpr static auto to_json_data(LngTerminal const& t)
  {
    return std::forward_as_tuple(t.uid,
                                 t.name,
                                 t.active,
                                 t.emin,
                                 t.emax,
                                 t.ecost,
                                 t.eini,
                                 t.efin,
                                 t.efin_cost,
                                 t.efin_mode,
                                 t.annual_standing_loss,
                                 t.sendout_max,
                                 t.sendout_min,
                                 t.enforce_sendout,
                                 t.use_generator_fuel_curve,
                                 t.reserve_sustain_hours,
                                 t.reserve_gas_usage,
                                 t.delivery,
                                 t.delivery_cost,
                                 t.delivery_mode,
                                 t.room_bound,
                                 t.diversion_cost,
                                 t.diversion_value,
                                 t.diversion_max,
                                 t.diversion_integer,
                                 t.surplus_mode,
                                 t.spot_cargo_volume,
                                 t.spot_cargo_max,
                                 t.spot_cost,
                                 t.spot_integer,
                                 t.spot_annual_max,
                                 t.flare_cost,
                                 t.flare_capacity,
                                 t.flare_co2_factor,
                                 t.flare_ch4_factor,
                                 t.use_state_variable,
                                 t.energy_equivalent_factor,
                                 t.soft_emin,
                                 t.soft_emin_cost,
                                 t.flow_conversion_rate,
                                 t.generators,
                                 t.gas_node,
                                 t.regas_factor,
                                 t.combustion_co2_factor,
                                 t.regas_fuel_share,
                                 t.regas_co2_factor,
                                 t.regas_ch4_factor,
                                 t.regas_fugitive_factor,
                                 t.boil_off_handling_cost,
                                 no_alias);
  }
};

}  // namespace daw::json
