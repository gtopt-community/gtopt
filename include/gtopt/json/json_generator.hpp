#pragma once

#include <tuple>

#include <daw/json/daw_json_link.h>
#include <gtopt/generator.hpp>
#include <gtopt/json/json_emission_capture.hpp>
#include <gtopt/json/json_emission_source.hpp>
#include <gtopt/json/json_field_sched.hpp>
#include <gtopt/json/json_fuel_period.hpp>
#include <gtopt/json/json_single_id.hpp>
#include <gtopt/json/json_write.hpp>

namespace daw::json
{
using gtopt::GeneratorAttrs;

template<>
struct json_data_contract<GeneratorAttrs>
{
  using type = json_member_list<
      json_variant<"bus", SingleId>,
      json_variant_null<"pmin", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"pmax", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"lossfactor",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_tbstb_null<"gcost">,
      json_variant_null<"pmin_fcost",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_variant_null<"fuel", OptSingleId, jvtl_SingleId>,
      json_variant_null<"fuel_per_block",
                        OptTBUidFieldSched,
                        jvtl_TBUidFieldSched>,
      json_variant_null<"heat_rate",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_array_null<"pmax_segments", Array<Real>, json_number_no_name<Real>>,
      json_array_null<"heat_rate_segments",
                      Array<Real>,
                      json_number_no_name<Real>>,
      json_variant_null<"capacity", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"expcap", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"expmod", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"capmax", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"annual_capcost",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"annual_derating",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_bool_null<"integer_expmod", OptBool>,
      json_number_null<"uini", OptReal>,
      json_number_null<"initial_generation", OptReal>,
      json_string_null<"cogen_mode", OptName>>;

  constexpr static auto to_json_data(GeneratorAttrs const& attrs)
  {
    // `gcost` is serialised through its JSON form (a value, not a
    // reference), so the tuple is spliced around it.
    return std::tuple_cat(
        std::forward_as_tuple(
            attrs.bus, attrs.pmin, attrs.pmax, attrs.lossfactor),
        gtopt::json_tuple(to_tbstb_json(attrs.gcost)),
        std::forward_as_tuple(attrs.pmin_fcost,
                              attrs.fuel,
                              attrs.fuel_per_block,
                              attrs.heat_rate,
                              attrs.pmax_segments,
                              attrs.heat_rate_segments,
                              attrs.capacity,
                              attrs.expcap,
                              attrs.expmod,
                              attrs.capmax,
                              attrs.annual_capcost,
                              attrs.annual_derating,
                              attrs.integer_expmod,
                              attrs.uini,
                              attrs.initial_generation,
                              attrs.cogen_mode));
  }
};

using gtopt::VoltVar;

template<>
struct json_data_contract<VoltVar>
{
  using type = json_member_list<json_number_null<"v_ref", OptReal>,
                                json_number_null<"slope", OptReal>,
                                json_number_null<"deadband", OptReal>>;

  constexpr static auto to_json_data(VoltVar const& vv)
  {
    return std::forward_as_tuple(vv.v_ref, vv.slope, vv.deadband);
  }
};

using gtopt::Generator;

template<>
struct json_data_contract<Generator>
{
  using type = json_member_list<
      json_number<"uid", Uid>,
      json_string<"name", Name>,
      json_variant_null<"active", OptActive, jvtl_Active>,
      json_string_null<"type", OptName>,
      json_string_null<"description", OptName>,
      json_variant<"bus", SingleId>,
      json_variant_null<"pricing_node", OptSingleId, jvtl_SingleId>,
      json_variant_null<"pmin", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"pmax", OptTBRealFieldSched, jvtl_TBRealFieldSched>,
      json_variant_null<"lossfactor",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_tbstb_null<"gcost">,
      json_variant_null<"pmin_fcost",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_variant_null<"fuel", OptSingleId, jvtl_SingleId>,
      json_variant_null<"fuel_per_block",
                        OptTBUidFieldSched,
                        jvtl_TBUidFieldSched>,
      json_variant_null<"heat_rate",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_array_null<"pmax_segments", Array<Real>, json_number_no_name<Real>>,
      json_array_null<"heat_rate_segments",
                      Array<Real>,
                      json_number_no_name<Real>>,
      json_variant_null<"capacity", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"expcap", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"expmod", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"capmax", OptTRealFieldSched, jvtl_TRealFieldSched>,
      json_variant_null<"annual_capcost",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_variant_null<"annual_derating",
                        OptTRealFieldSched,
                        jvtl_TRealFieldSched>,
      json_bool_null<"integer_expmod", OptBool>,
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
      json_number_null<"uini", OptReal>,
      json_number_null<"initial_generation", OptReal>,
      json_string_null<"cogen_mode", OptName>,
      json_variant_null<"emission_rate",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_array_null<"emissions", Array<EmissionSource>, EmissionSource>,
      json_array_null<"emission_captures",
                      Array<EmissionCapture>,
                      EmissionCapture>,
      json_array_null<"fuel_schedule", Array<FuelPeriod>, FuelPeriod>,
      json_variant_null<"outage_fraction",
                        OptTBRealFieldSched,
                        jvtl_TBRealFieldSched>,
      json_number_null<"qmin", OptReal>,
      json_number_null<"qmax", OptReal>,
      json_number_null<"power_factor", OptReal>,
      json_number_null<"q_capability_pu", OptReal>,
      json_number_null<"s_rating_pu", OptReal>,
      json_class_null<"volt_var", gtopt::OptVoltVar>,
      json_number_null<"vset", OptReal>,
      json_number_null<"smax", OptReal>,
      json_number_null<"vmin_pu", OptReal>,
      json_number_null<"vmax_pu", OptReal>,
      json_number_null<"inertia_constant", OptReal>,
      json_number_null<"rated_power", OptReal>,
      json_number_null<"lat", OptReal>,
      json_number_null<"lon", OptReal>>;

  constexpr static auto to_json_data(Generator const& generator)
  {
    // `gcost` is serialised through its JSON form (a value, not a
    // reference), so the tuple is spliced around it.
    return std::tuple_cat(std::forward_as_tuple(generator.uid,
                                                generator.name,
                                                generator.active,
                                                generator.type,
                                                generator.description,
                                                generator.bus,
                                                generator.pricing_node,
                                                generator.pmin,
                                                generator.pmax,
                                                generator.lossfactor),
                          gtopt::json_tuple(to_tbstb_json(generator.gcost)),
                          std::forward_as_tuple(generator.pmin_fcost,
                                                generator.fuel,
                                                generator.fuel_per_block,
                                                generator.heat_rate,
                                                generator.pmax_segments,
                                                generator.heat_rate_segments,
                                                generator.capacity,
                                                generator.expcap,
                                                generator.expmod,
                                                generator.capmax,
                                                generator.annual_capcost,
                                                generator.annual_derating,
                                                generator.integer_expmod,
                                                generator.overnight_capcost,
                                                generator.economic_life,
                                                generator.wacc,
                                                generator.fixed_om_cost,
                                                generator.uini,
                                                generator.initial_generation,
                                                generator.cogen_mode,
                                                generator.emission_rate,
                                                generator.emissions,
                                                generator.emission_captures,
                                                generator.fuel_schedule,
                                                generator.outage_fraction,
                                                generator.qmin,
                                                generator.qmax,
                                                generator.power_factor,
                                                generator.q_capability_pu,
                                                generator.s_rating_pu,
                                                generator.volt_var,
                                                generator.vset,
                                                generator.smax,
                                                generator.vmin_pu,
                                                generator.vmax_pu,
                                                generator.inertia_constant,
                                                generator.rated_power,
                                                generator.lat,
                                                generator.lon));
  }
};

}  // namespace daw::json
