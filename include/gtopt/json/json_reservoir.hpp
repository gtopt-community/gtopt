#pragma once

#include <daw/json/daw_json_link.h>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_reservoir_discharge_limit.hpp>
#include <gtopt/json/json_reservoir_production_factor.hpp>
#include <gtopt/json/json_reservoir_seepage.hpp>
#include <gtopt/json/json_single_id.hpp>
#include <gtopt/json/json_trailing_alias.hpp>
#include <gtopt/reservoir.hpp>

namespace daw::json
{
using gtopt::Reservoir;

template<>
struct json_data_contract<Reservoir>
{
  static constexpr std::string_view canonical_key = "energy_equivalent_factor";
  static constexpr std::string_view alias_key = "mean_production_factor";
  /// Folds the trailing deprecated `mean_production_factor` key into
  /// `energy_equivalent_factor` (member 20 of the list below).
  using constructor_t =
      gtopt::TrailingAliasConstructor<Reservoir, 22, canonical_key, alias_key>;
  static constexpr gtopt::OptReal no_alias {};
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_string_null<"description", OptName>,
      json_variant<"junction", SingleId>,
      json_variant_null<"spill_junction", OptSingleId, jvtl_SingleId>,
      json_number_null<"spillway_capacity", OptReal>,
      json_number_null<"spillway_cost", OptReal>,
      json_number_null<"spill_om_cost", OptReal>,
      json_string_null<"spill_mode", OptName>,
      json_string_null<"spill_profile", OptName>,
      json_number_null<"spill_crest", OptReal>,
      json_variant_null<"capacity", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"annual_standing_loss",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"emin", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"emax", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"ecost", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_number_null<"eini", OptReal>,
      json_number_null<"efin", OptReal>,
      json_number_null<"efin_cost", OptReal>,
      json_string_null<"efin_mode", OptName>,
      json_number_null<"energy_equivalent_factor", OptReal>,
      json_variant_null<"soft_emin",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_variant_null<"soft_emin_cost",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_string_null<"emin_ramp", OptName>,
      json_string_null<"emin_ramp_mode", OptName>,
      json_number_null<"emin_ramp_rate", OptReal>,
      json_number_null<"fmin", OptReal>,
      json_number_null<"fmax", OptReal>,
      json_number_null<"flow_conversion_rate", OptReal>,
      json_bool_null<"use_state_variable", OptBool>,
      json_bool_null<"daily_cycle", OptBool>,
      json_variant_null<"cycle_close",
                        OptCycleCloseSched,
                        jvtl_CycleCloseSched>,
      json_variant_null<"periodic_bounds",
                        gtopt::OptPeriodicBoundsSched,
                        jvtl_CycleCloseSched>,
      json_string_null<"storage_integration", OptName>,
      json_array_null<"seepage", Array<ReservoirSeepage>, ReservoirSeepage>,
      json_array_null<"discharge_limit",
                      Array<ReservoirDischargeLimit>,
                      ReservoirDischargeLimit>,
      json_array_null<"production_factor",
                      Array<ReservoirProductionFactor>,
                      ReservoirProductionFactor>,
      json_number_null<"water_value_hint", OptReal>,
      json_number_null<"dual_scale", OptReal>,
      json_number_null<"lat", OptReal>,
      json_number_null<"lon", OptReal>,
      json_number_null<"spill_travel_time", OptReal>,
      json_string_null<"spill_travel_mode", OptName>,
      json_number_null<"spill_travel_buffers", OptInt>,
      json_number_null<"spill_initial_transit_flow", OptReal>,
      json_number_null<"cycle_window", OptReal>,
      json_string_null<"no_spill_reason", OptName>,
      // Deprecated alias of `energy_equivalent_factor` (folded by the
      // constructor; never emitted).
      json_number_null<"mean_production_factor", OptReal>>;

  constexpr static auto to_json_data(Reservoir const& reservoir)
  {
    return std::forward_as_tuple(reservoir.uid,
                                 reservoir.name,
                                 reservoir.active,
                                 reservoir.type,
                                 reservoir.description,
                                 reservoir.junction,
                                 reservoir.spill_junction,
                                 reservoir.spillway_capacity,
                                 reservoir.spillway_cost,
                                 reservoir.spill_om_cost,
                                 reservoir.spill_mode,
                                 reservoir.spill_profile,
                                 reservoir.spill_crest,
                                 reservoir.capacity,
                                 reservoir.annual_standing_loss,
                                 reservoir.emin,
                                 reservoir.emax,
                                 reservoir.ecost,
                                 reservoir.eini,
                                 reservoir.efin,
                                 reservoir.efin_cost,
                                 reservoir.efin_mode,
                                 reservoir.energy_equivalent_factor,
                                 reservoir.soft_emin,
                                 reservoir.soft_emin_cost,
                                 reservoir.emin_ramp,
                                 reservoir.emin_ramp_mode,
                                 reservoir.emin_ramp_rate,
                                 reservoir.fmin,
                                 reservoir.fmax,
                                 reservoir.flow_conversion_rate,
                                 reservoir.use_state_variable,
                                 reservoir.daily_cycle,
                                 reservoir.cycle_close,
                                 reservoir.periodic_bounds,
                                 reservoir.storage_integration,
                                 reservoir.seepage,
                                 reservoir.discharge_limit,
                                 reservoir.production_factor,
                                 reservoir.water_value_hint,
                                 reservoir.dual_scale,
                                 reservoir.lat,
                                 reservoir.lon,
                                 reservoir.spill_travel_time,
                                 reservoir.spill_travel_mode,
                                 reservoir.spill_travel_buffers,
                                 reservoir.spill_initial_transit_flow,
                                 reservoir.cycle_window,
                                 reservoir.no_spill_reason,
                                 no_alias);
  }
};
}  // namespace daw::json
