/**
 * @file      ampl_dispatch_registry.cpp
 * @brief     AMPL parameter + iterator dispatch table population
 * @date      2026-05-19
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `register_ampl_param_dispatchers` fills the `(class, attribute) ->
 * AmplParamFn` table with one row per user-facing PAMPL attribute.  A
 * row names the LP class and the `param_X` accessor; `param_shim`
 * generates the resolver: `sc.get_element(ObjectSingleId<LP>{uid})`
 * followed by the accessor call.  The user-constraint resolver in
 * `element_column_resolver.cpp` reaches it through a single
 * `find_ampl_param` probe.
 *
 * The resolver signature is uniform `(sc, uid, scenario, stage, block)`;
 * `(stage, block)` accessors ignore the scenario, per-stage accessors
 * `param_X(s)` also ignore the block and scalar ones `param_X()` ignore
 * all three — `param_shim` picks the call form from the
 * accessor's signature at compile time.
 *
 * Adding a new (class, attribute) is one table row — no resolver edit.
 * `test_ampl_param_registry_golden.cpp` pins the registered set and the
 * value every resolver returns on a fixture.
 */

#include <array>
#include <cstddef>
#include <functional>
#include <initializer_list>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

#include <gtopt/allowance_pool_lp.hpp>
#include <gtopt/ammonia_node_lp.hpp>
#include <gtopt/ammonia_storage_lp.hpp>
#include <gtopt/ampl_dispatch_registry.hpp>
#include <gtopt/ampl_variable.hpp>
#include <gtopt/battery_lp.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/capacitor_lp.hpp>
#include <gtopt/carrier_converter_lp.hpp>
#include <gtopt/carrier_process_lp.hpp>
#include <gtopt/coal_demand_lp.hpp>
#include <gtopt/coal_generator_link_lp.hpp>
#include <gtopt/coal_node_lp.hpp>
#include <gtopt/coal_route_lp.hpp>
#include <gtopt/coal_stockpile_lp.hpp>
#include <gtopt/coal_supply_lp.hpp>
#include <gtopt/commitment_lp.hpp>
#include <gtopt/commodity_demand_lp.hpp>
#include <gtopt/commodity_node_lp.hpp>
#include <gtopt/commodity_storage_lp.hpp>
#include <gtopt/converter_lp.hpp>
#include <gtopt/decision_variable_lp.hpp>
#include <gtopt/demand_lp.hpp>
#include <gtopt/diesel_demand_lp.hpp>
#include <gtopt/diesel_generator_link_lp.hpp>
#include <gtopt/diesel_node_lp.hpp>
#include <gtopt/diesel_route_lp.hpp>
#include <gtopt/diesel_supply_lp.hpp>
#include <gtopt/diesel_tank_lp.hpp>
#include <gtopt/emission_source_lp.hpp>
#include <gtopt/emission_zone_lp.hpp>
#include <gtopt/firewood_demand_lp.hpp>
#include <gtopt/firewood_generator_link_lp.hpp>
#include <gtopt/firewood_node_lp.hpp>
#include <gtopt/firewood_supply_lp.hpp>
#include <gtopt/flow_lp.hpp>
#include <gtopt/flow_right_lp.hpp>
#include <gtopt/flowgate_lp.hpp>
#include <gtopt/fuel_group_lp.hpp>
#include <gtopt/fuel_lp.hpp>
#include <gtopt/fuel_oil_demand_lp.hpp>
#include <gtopt/fuel_oil_generator_link_lp.hpp>
#include <gtopt/fuel_oil_node_lp.hpp>
#include <gtopt/fuel_oil_route_lp.hpp>
#include <gtopt/fuel_oil_supply_lp.hpp>
#include <gtopt/fuel_oil_tank_lp.hpp>
#include <gtopt/gas_compressor_lp.hpp>
#include <gtopt/gas_demand_lp.hpp>
#include <gtopt/gas_node_lp.hpp>
#include <gtopt/gas_pipe_lp.hpp>
#include <gtopt/gas_supply_lp.hpp>
#include <gtopt/gas_turbine_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/hydrogen_demand_lp.hpp>
#include <gtopt/hydrogen_node_lp.hpp>
#include <gtopt/hydrogen_storage_lp.hpp>
#include <gtopt/inertia_provision_lp.hpp>
#include <gtopt/inertia_zone_lp.hpp>
#include <gtopt/junction_lp.hpp>
#include <gtopt/kerosene_demand_lp.hpp>
#include <gtopt/kerosene_node_lp.hpp>
#include <gtopt/kerosene_supply_lp.hpp>
#include <gtopt/line_commitment_lp.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/lng_terminal_lp.hpp>
#include <gtopt/lpg_demand_lp.hpp>
#include <gtopt/lpg_node_lp.hpp>
#include <gtopt/lpg_supply_lp.hpp>
#include <gtopt/operating_map_lp.hpp>
#include <gtopt/reliability_zone_lp.hpp>
#include <gtopt/reserve_provision_lp.hpp>
#include <gtopt/reserve_zone_lp.hpp>
#include <gtopt/reservoir_discharge_limit_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/reservoir_seepage_lp.hpp>
#include <gtopt/simple_commitment.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/single_id.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/thermal_demand_lp.hpp>
#include <gtopt/thermal_node_lp.hpp>
#include <gtopt/thermal_storage_lp.hpp>
#include <gtopt/turbine_lp.hpp>
#include <gtopt/user_constraint_lp.hpp>
#include <gtopt/volume_right_lp.hpp>
#include <gtopt/waterway_lp.hpp>

namespace gtopt
{

namespace
{

/// Resolver for one (LP class, attribute): look the element up by uid
/// and call its `Accessor` — a pointer to a const member function of
/// `LP` (or of a base of `LP`) taking `(StageUid, BlockUid)`,
/// `(StageUid)` or nothing.  The element type comes from `LP`, never
/// from the accessor, so an inherited accessor (e.g. StorageLP's
/// `param_emin`) still looks up the derived class's collection.
template<typename LP, auto Accessor>
std::optional<double> param_shim(const SystemContext& sc,
                                 Uid uid,
                                 [[maybe_unused]] ScenarioUid sc_uid,
                                 [[maybe_unused]] StageUid s,
                                 [[maybe_unused]] BlockUid b)
{
  using A = decltype(Accessor);
  static_assert(std::is_member_function_pointer_v<A>,
                "Accessor must be &LP::param_X");
  const auto& element = sc.get_element(ObjectSingleId<LP> {uid});
  if constexpr (
      std::is_invocable_v<A, const LP&, ScenarioUid, StageUid, BlockUid>)
  {
    return std::invoke(Accessor, element, sc_uid, s, b);
  } else if constexpr (std::is_invocable_v<A, const LP&, StageUid, BlockUid>) {
    return std::invoke(Accessor, element, s, b);
  } else if constexpr (std::is_invocable_v<A, const LP&, StageUid>) {
    return std::invoke(Accessor, element, s);
  } else {
    static_assert(std::is_invocable_v<A, const LP&>,
                  "Accessor must take (ScenarioUid, StageUid, BlockUid), "
                  "(StageUid, BlockUid), (StageUid) or nothing");
    return std::invoke(Accessor, element);
  }
}

/// `param_shim<LP, Accessor>` as an `AmplParamFn` table entry.
template<typename LP, auto Accessor>
constexpr AmplParamFn shim = &param_shim<LP, Accessor>;

/// One row of a per-class parameter table: (attribute, resolver).
using ParamEntry = std::pair<std::string_view, AmplParamFn>;

/// Register every row of @p entries under the snake_case class name of
/// `LP::Element` (e.g. "generator", "flow_right").
template<typename LP>
void register_params(SimulationLP& sim,
                     std::initializer_list<ParamEntry> entries)
{
  constexpr auto class_name = LP::Element::class_name.snake_case();
  for (const auto& [attribute, fn] : entries) {
    sim.register_ampl_param(class_name, attribute, fn);
  }
}

/// Storage peers of Battery / Reservoir (thermal, hydrogen, ammonia,
/// commodity): emin / emax / ecost from the StorageLP base plus the
/// Battery-pattern efficiencies.  One table for every carrier storage.
template<typename LP>
void register_carrier_storage_params(SimulationLP& sim)
{
  register_params<LP>(
      sim,
      {
          {"emin", shim<LP, &LP::param_emin>},
          {"emax", shim<LP, &LP::param_emax>},
          {"ecost", shim<LP, &LP::param_ecost>},
          {"input_efficiency", shim<LP, &LP::param_input_efficiency>},
          {"output_efficiency", shim<LP, &LP::param_output_efficiency>},
      });
}

/// The CarrierDemandLP instances (HydrogenDemand, CommodityDemand): one
/// table for both.
template<typename LP>
void register_carrier_demand_params(SimulationLP& sim)
{
  register_params<LP>(
      sim,
      {
          {"lmax", shim<LP, &LP::param_lmax>},
          {"lmin", shim<LP, &LP::param_lmin>},
          {"price", shim<LP, &LP::param_price>},
          {"min_energy", shim<LP, &LP::param_min_energy>},
          {"max_energy", shim<LP, &LP::param_max_energy>},
          {"min_energy_cost", shim<LP, &LP::param_min_energy_cost>},
      });
}

/// ``generator.initial_generation`` — the scalar ``t = 0⁻`` dispatch
/// (``Generator.initial_generation``), stage/block independent.  Read by
/// the ``_prev`` boundary rule in ``resolve_single_param`` as the value
/// of ``generation_prev`` at the horizon start (``initial_<attr>``).
/// Hand-written: it reads an input field, not a `param_X` accessor.
std::optional<double> gen_param_initial_generation(const SystemContext& sc,
                                                   Uid uid,
                                                   ScenarioUid /*sc_uid*/,
                                                   StageUid /*s*/,
                                                   BlockUid /*b*/)
{
  return sc.get_element(ObjectSingleId<GeneratorLP> {uid})
      .generator()
      .initial_generation;
}

/// Class iterator: walks `sc.elements<LP>()` and emits every element's
/// uid to the supplied captureless callback.  One instantiation per LP
/// class that participates in `sum(class(all)...)`.
template<class LP>
void iter_class(const SystemContext& sc, void* state, AmplIterCallback cb)
{
  for (const auto& el : sc.elements<LP>()) {
    cb(state, el.uid());
  }
}

}  // namespace

void register_ampl_param_dispatchers(SimulationLP& sim)
{
  {
    using L = GeneratorLP;
    register_params<L>(
        sim,
        {
            {"pmax", shim<L, &L::param_pmax>},
            {"pmin", shim<L, &L::param_pmin>},
            {"gcost", shim<L, &L::param_gcost>},
            {"lossfactor", shim<L, &L::param_lossfactor>},
            {"heat_rate", shim<L, &L::param_heat_rate>},
            {"emission_rate", shim<L, &L::param_emission_rate>},
            {"initial_generation", &gen_param_initial_generation},
        });
  }
  {
    using L = FuelLP;
    register_params<L>(
        sim,
        {
            {"price", shim<L, &L::param_price>},
            {"heat_content", shim<L, &L::param_heat_content>},
            {"combustion_emission_factor",
             shim<L, &L::param_combustion_emission_factor>},
            {"upstream_emission_factor",
             shim<L, &L::param_upstream_emission_factor>},
            // max_offtake cap row (PR #487 / #492) and the symmetric
            // min_offtake floor (PLEXOS take-or-pay; pids 595-602): the
            // stage-level parameters of FuelLP's offtake rows, exposed so
            // compliance / audit UCs can reference them.
            {"max_offtake", shim<L, &L::param_max_offtake>},
            {"max_offtake_cost", shim<L, &L::param_max_offtake_cost>},
            {"min_offtake", shim<L, &L::param_min_offtake>},
            {"min_offtake_cost", shim<L, &L::param_min_offtake_cost>},
            {"max_offtake_day", shim<L, &L::param_max_offtake_day>},
            {"max_offtake_day_cost", shim<L, &L::param_max_offtake_day_cost>},
        });
  }
  {
    using L = DemandLP;
    register_params<L>(sim,
                       {
                           {"lmax", shim<L, &L::param_lmax>},
                           {"fcost", shim<L, &L::param_fcost>},
                           {"lossfactor", shim<L, &L::param_lossfactor>},
                           // LinDistFlow reactive load [MVAr].
                           {"qload", shim<L, &L::param_qload>},
                       });
  }
  {
    using L = LineLP;
    register_params<L>(
        sim,
        {
            {"tmax_ab", shim<L, &L::param_tmax_ab>},
            {"tmax_ba", shim<L, &L::param_tmax_ba>},
            // `max_flow` is the PAMPL alias of the A->B thermal limit.
            {"max_flow", shim<L, &L::param_tmax_ab>},
            {"min_flow", shim<L, &L::param_min_flow>},
            {"max_rating", shim<L, &L::param_max_rating>},
            {"min_rating", shim<L, &L::param_min_rating>},
            {"overload_max_rating", shim<L, &L::param_overload_max_rating>},
            {"overload_min_rating", shim<L, &L::param_overload_min_rating>},
            {"outage_max_rating", shim<L, &L::param_outage_max_rating>},
            {"outage_min_rating", shim<L, &L::param_outage_min_rating>},
            {"units_out", shim<L, &L::param_units_out>},
            {"conductor_rating_ab", shim<L, &L::param_conductor_rating_ab>},
            {"conductor_rating_ba", shim<L, &L::param_conductor_rating_ba>},
            {"equipment_rating_ab", shim<L, &L::param_equipment_rating_ab>},
            {"equipment_rating_ba", shim<L, &L::param_equipment_rating_ba>},
            {"security_limit_ab", shim<L, &L::param_security_limit_ab>},
            {"security_limit_ba", shim<L, &L::param_security_limit_ba>},
            // N-1 short-term / long-term emergency ratings and the
            // loss-model upper envelope [MW].
            {"ste_rating_ab", shim<L, &L::param_ste_rating_ab>},
            {"ste_rating_ba", shim<L, &L::param_ste_rating_ba>},
            {"lte_rating_ab", shim<L, &L::param_lte_rating_ab>},
            {"lte_rating_ba", shim<L, &L::param_lte_rating_ba>},
            {"loss_envelope", shim<L, &L::param_loss_envelope>},
            {"tcost", shim<L, &L::param_tcost>},
            {"reactance", shim<L, &L::param_reactance>},
            {"voltage", shim<L, &L::param_voltage>},
            {"tap_ratio", shim<L, &L::param_tap_ratio>},
            {"phase_shift_deg", shim<L, &L::param_phase_shift_deg>},
            {"lossfactor", shim<L, &L::param_lossfactor>},
            {"resistance", shim<L, &L::param_resistance>},
        });
  }
  {
    using F = FlowgateLP;
    register_params<F>(sim,
                       {
                           {"min_flow", shim<F, &F::param_min_flow>},
                           {"max_flow", shim<F, &F::param_max_flow>},
                       });
  }
  {
    using G = FuelGroupLP;
    register_params<G>(
        sim,
        {
            {"max_offtake_day", shim<G, &G::param_max_offtake_day>},
            {"max_offtake_day_cost", shim<G, &G::param_max_offtake_day_cost>},
        });
  }
  {
    using L = BatteryLP;
    register_params<L>(
        sim,
        {
            {"emin", shim<L, &L::param_emin>},
            {"emax", shim<L, &L::param_emax>},
            {"ecost", shim<L, &L::param_ecost>},
            {"input_efficiency", shim<L, &L::param_input_efficiency>},
            {"output_efficiency", shim<L, &L::param_output_efficiency>},
        });
  }
  {
    using L = ReservoirLP;
    register_params<L>(sim,
                       {
                           {"emin", shim<L, &L::param_emin>},
                           {"emax", shim<L, &L::param_emax>},
                           {"ecost", shim<L, &L::param_ecost>},
                           {"capacity", shim<L, &L::param_capacity>},
                       });
  }
  {
    using L = FlowRightLP;
    register_params<L>(sim,
                       {
                           {"fmin", shim<L, &L::param_fmin>},
                           {"fmax", shim<L, &L::param_fmax>},
                           {"target", shim<L, &L::param_target>},
                           {"fcost", shim<L, &L::param_fcost>},
                           {"uvalue", shim<L, &L::param_uvalue>},
                       });
  }
  {
    // Per-stage hydro conversion schedules and flow cap, readable as
    // constants in `turbine('X').<field>` expressions.
    using L = TurbineLP;
    register_params<L>(
        sim,
        {
            {"production_factor", shim<L, &L::param_production_factor>},
            {"efficiency", shim<L, &L::param_efficiency>},
            {"capacity", shim<L, &L::param_capacity>},
        });
  }
  {
    // Per-(stage, block) fmin/fmax + per-stage capacity, lossfactor,
    // fcost of the channel.
    using L = WaterwayLP;
    register_params<L>(sim,
                       {
                           {"fmin", shim<L, &L::param_fmin>},
                           {"fmax", shim<L, &L::param_fmax>},
                           {"capacity", shim<L, &L::param_capacity>},
                           {"lossfactor", shim<L, &L::param_lossfactor>},
                           {"fcost", shim<L, &L::param_fcost>},
                       });
  }
  {
    using L = VolumeRightLP;
    register_params<L>(sim,
                       {
                           {"fmax", shim<L, &L::param_fmax>},
                           {"emin", shim<L, &L::param_emin>},
                           {"emax", shim<L, &L::param_emax>},
                           {"demand", shim<L, &L::param_demand>},
                           {"saving_rate", shim<L, &L::param_saving_rate>},
                           {"fail_cost", shim<L, &L::param_fail_cost>},
                       });
  }
  {
    using L = EmissionZoneLP;
    register_params<L>(sim,
                       {
                           {"cap", shim<L, &L::param_cap>},
                           {"cap_cost", shim<L, &L::param_cap_cost>},
                           {"price", shim<L, &L::param_price>},
                       });
  }
  {
    using L = EmissionSourceLP;
    register_params<L>(
        sim,
        {
            {"rate", shim<L, &L::param_rate>},
            {"upstream_rate", shim<L, &L::param_upstream_rate>},
            {"fuel_rate", shim<L, &L::param_fuel_rate>},
            {"upstream_fuel_rate", shim<L, &L::param_upstream_fuel_rate>},
        });
  }
  {
    // Per-(stage, block) RHS override, readable from other constraints'
    // expressions as `user_constraint("X").rhs`.
    using L = UserConstraintLP;
    register_params<L>(sim,
                       {
                           {"rhs", shim<L, &L::param_rhs>},
                       });
  }
  {
    // Scheduled LNG delivery per stage (the LP per-block inflow rate is
    // `delivery / stage_duration`) and the tank-level bounds / holding
    // cost.
    using L = LngTerminalLP;
    register_params<L>(
        sim,
        {
            {"delivery", shim<L, &L::param_delivery>},
            {"emin", shim<L, &L::param_emin>},
            {"emax", shim<L, &L::param_emax>},
            {"ecost", shim<L, &L::param_ecost>},
            // Contract cargo cost and the spot market.
            {"delivery_cost", shim<L, &L::param_delivery_cost>},
            {"spot_cargo_max", shim<L, &L::param_spot_cargo_max>},
            {"spot_cost", shim<L, &L::param_spot_cost>},
            // Cargo release (diversion / cancellation).
            {"diversion_cost", shim<L, &L::param_diversion_cost>},
            {"diversion_value", shim<L, &L::param_diversion_value>},
        });
  }
  // Gas network: node pressure limits [bar] and pressure cost; supply
  // offtake limits [km³/h], unit cost and stage volume cap; scheduled
  // load and shedding cost; pipe / compressor capacity, compression
  // ratio and electric power cap; turbine heat rate [km³/MWh].
  {
    using L = GasNodeLP;
    register_params<L>(sim,
                       {
                           {"pmin", shim<L, &L::param_pmin>},
                           {"pmax", shim<L, &L::param_pmax>},
                           {"pressure_cost", shim<L, &L::param_pressure_cost>},
                       });
  }
  {
    using L = GasSupplyLP;
    register_params<L>(sim,
                       {
                           {"fmin", shim<L, &L::param_fmin>},
                           {"fmax", shim<L, &L::param_fmax>},
                           {"cost", shim<L, &L::param_cost>},
                           {"volume", shim<L, &L::param_volume>},
                       });
  }
  {
    using L = GasDemandLP;
    register_params<L>(sim,
                       {
                           {"load", shim<L, &L::param_load>},
                           {"fail_cost", shim<L, &L::param_fail_cost>},
                       });
  }
  {
    using L = GasPipeLP;
    register_params<L>(sim,
                       {
                           {"fmax", shim<L, &L::param_fmax>},
                       });
  }
  {
    using L = GasCompressorLP;
    register_params<L>(sim,
                       {
                           {"fmax", shim<L, &L::param_fmax>},
                           {"max_ratio", shim<L, &L::param_max_ratio>},
                           {"power_max", shim<L, &L::param_power_max>},
                       });
  }
  {
    using L = GasTurbineLP;
    register_params<L>(sim,
                       {
                           {"heat_rate", shim<L, &L::param_heat_rate>},
                       });
  }
  // Storage peers of Battery / Reservoir (PR #483): emin / emax / ecost
  // from the StorageLP base plus the Battery-pattern efficiencies.
  register_carrier_storage_params<ThermalStorageLP>(sim);
  register_carrier_storage_params<HydrogenStorageLP>(sim);
  register_carrier_storage_params<AmmoniaStorageLP>(sim);
  // Diesel carrier (an internal design note): tank stock bounds
  // and efficiencies [m³], route / supply limits [m³/h] and costs
  // [$/m³], non-power load and its shedding cost, burner heat rate
  // [m³/MWh].
  {
    using L = DieselTankLP;
    register_params<L>(
        sim,
        {
            {"emin", shim<L, &L::param_emin>},
            {"emax", shim<L, &L::param_emax>},
            {"ecost", shim<L, &L::param_ecost>},
            {"input_efficiency", shim<L, &L::param_input_efficiency>},
            {"output_efficiency", shim<L, &L::param_output_efficiency>},
        });
  }
  {
    using L = DieselRouteLP;
    register_params<L>(sim,
                       {
                           {"fmin", shim<L, &L::param_fmin>},
                           {"fmax", shim<L, &L::param_fmax>},
                           {"cost", shim<L, &L::param_cost>},
                           {"efficiency", shim<L, &L::param_efficiency>},
                       });
  }
  {
    using L = DieselSupplyLP;
    register_params<L>(sim,
                       {
                           {"fmin", shim<L, &L::param_fmin>},
                           {"fmax", shim<L, &L::param_fmax>},
                           {"cost", shim<L, &L::param_cost>},
                           {"volume", shim<L, &L::param_volume>},
                       });
  }
  {
    using L = DieselDemandLP;
    register_params<L>(sim,
                       {
                           {"load", shim<L, &L::param_load>},
                           {"fail_cost", shim<L, &L::param_fail_cost>},
                       });
  }
  {
    using L = DieselGeneratorLinkLP;
    register_params<L>(sim,
                       {
                           {"heat_rate", shim<L, &L::param_heat_rate>},
                           {"fuel_active", shim<L, &L::param_fuel_active>},
                       });
  }
  // Fuel-oil carrier (an internal design note §0): heated tank
  // stock bounds and efficiencies [m³], tanker / pipeline route and
  // supply limits [m³/h] and costs [$/m³], non-power load and its
  // shedding cost, burner heat rate [m³/MWh].
  {
    using L = FuelOilTankLP;
    register_params<L>(
        sim,
        {
            {"emin", shim<L, &L::param_emin>},
            {"emax", shim<L, &L::param_emax>},
            {"ecost", shim<L, &L::param_ecost>},
            {"input_efficiency", shim<L, &L::param_input_efficiency>},
            {"output_efficiency", shim<L, &L::param_output_efficiency>},
        });
  }
  {
    using L = FuelOilRouteLP;
    register_params<L>(sim,
                       {
                           {"fmin", shim<L, &L::param_fmin>},
                           {"fmax", shim<L, &L::param_fmax>},
                           {"cost", shim<L, &L::param_cost>},
                           {"efficiency", shim<L, &L::param_efficiency>},
                       });
  }
  {
    using L = FuelOilSupplyLP;
    register_params<L>(sim,
                       {
                           {"fmin", shim<L, &L::param_fmin>},
                           {"fmax", shim<L, &L::param_fmax>},
                           {"cost", shim<L, &L::param_cost>},
                           {"volume", shim<L, &L::param_volume>},
                       });
  }
  {
    using L = FuelOilDemandLP;
    register_params<L>(sim,
                       {
                           {"load", shim<L, &L::param_load>},
                           {"fail_cost", shim<L, &L::param_fail_cost>},
                       });
  }
  {
    using L = FuelOilGeneratorLinkLP;
    register_params<L>(sim,
                       {
                           {"heat_rate", shim<L, &L::param_heat_rate>},
                           {"fuel_active", shim<L, &L::param_fuel_active>},
                       });
  }
  // Thermal-use fuels (firewood, LPG, kerosene) and useful heat.
  {
    using L = FirewoodSupplyLP;
    register_params<L>(sim,
                       {
                           {"fmin", shim<L, &L::param_fmin>},
                           {"fmax", shim<L, &L::param_fmax>},
                           {"cost", shim<L, &L::param_cost>},
                           {"volume", shim<L, &L::param_volume>},
                       });
  }
  {
    using L = LpgSupplyLP;
    register_params<L>(sim,
                       {
                           {"fmin", shim<L, &L::param_fmin>},
                           {"fmax", shim<L, &L::param_fmax>},
                           {"cost", shim<L, &L::param_cost>},
                           {"volume", shim<L, &L::param_volume>},
                       });
  }
  {
    using L = KeroseneSupplyLP;
    register_params<L>(sim,
                       {
                           {"fmin", shim<L, &L::param_fmin>},
                           {"fmax", shim<L, &L::param_fmax>},
                           {"cost", shim<L, &L::param_cost>},
                           {"volume", shim<L, &L::param_volume>},
                       });
  }
  {
    using L = FirewoodDemandLP;
    register_params<L>(sim,
                       {
                           {"load", shim<L, &L::param_load>},
                           {"fail_cost", shim<L, &L::param_fail_cost>},
                       });
  }
  {
    using L = LpgDemandLP;
    register_params<L>(sim,
                       {
                           {"load", shim<L, &L::param_load>},
                           {"fail_cost", shim<L, &L::param_fail_cost>},
                       });
  }
  {
    using L = KeroseneDemandLP;
    register_params<L>(sim,
                       {
                           {"load", shim<L, &L::param_load>},
                           {"fail_cost", shim<L, &L::param_fail_cost>},
                       });
  }
  {
    using L = ThermalDemandLP;
    register_params<L>(sim,
                       {
                           {"load", shim<L, &L::param_load>},
                           {"fail_cost", shim<L, &L::param_fail_cost>},
                       });
  }
  {
    using L = FirewoodGeneratorLinkLP;
    register_params<L>(sim,
                       {
                           {"heat_rate", shim<L, &L::param_heat_rate>},
                           {"fuel_active", shim<L, &L::param_fuel_active>},
                       });
  }
  // LNG carrier (phase 3): the diesel parameters in m³ of liquid,
  // plus the regasification send-out limits, cost and expansion
  // ratio [gas units per m³].
  // Coal carrier (an internal design note §7.3c): stockpile bounds
  // [t], route / supply limits [t/h] and costs [$/t], non-power load,
  // burner heat rate and blend limits.
  {
    using L = CoalStockpileLP;
    register_params<L>(
        sim,
        {
            {"emin", shim<L, &L::param_emin>},
            {"emax", shim<L, &L::param_emax>},
            {"ecost", shim<L, &L::param_ecost>},
            {"input_efficiency", shim<L, &L::param_input_efficiency>},
            {"output_efficiency", shim<L, &L::param_output_efficiency>},
        });
  }
  {
    using L = CoalRouteLP;
    register_params<L>(sim,
                       {
                           {"fmin", shim<L, &L::param_fmin>},
                           {"fmax", shim<L, &L::param_fmax>},
                           {"cost", shim<L, &L::param_cost>},
                           {"efficiency", shim<L, &L::param_efficiency>},
                       });
  }
  {
    using L = CoalSupplyLP;
    register_params<L>(sim,
                       {
                           {"fmin", shim<L, &L::param_fmin>},
                           {"fmax", shim<L, &L::param_fmax>},
                           {"cost", shim<L, &L::param_cost>},
                           {"volume", shim<L, &L::param_volume>},
                       });
  }
  {
    using L = CoalDemandLP;
    register_params<L>(sim,
                       {
                           {"load", shim<L, &L::param_load>},
                           {"fail_cost", shim<L, &L::param_fail_cost>},
                       });
  }
  {
    using L = CoalGeneratorLinkLP;
    register_params<L>(
        sim,
        {
            {"heat_rate", shim<L, &L::param_heat_rate>},
            {"max_sulfur", shim<L, &L::param_max_sulfur>},
            {"min_heating_value", shim<L, &L::param_min_heating_value>},
            {"fuel_active", shim<L, &L::param_fuel_active>},
        });
  }
  {
    // Multi-carrier converter (PR #485).
    using L = CarrierConverterLP;
    register_params<L>(sim,
                       {
                           {"efficiency", shim<L, &L::param_efficiency>},
                           {"ocost", shim<L, &L::param_ocost>},
                       });
  }
  register_carrier_storage_params<CommodityStorageLP>(sim);
  // Commodity demand: the hydrogen offtake on the generic carrier.
  register_carrier_demand_params<CommodityDemandLP>(sim);
  {
    // Multi-input / multi-output technology.
    using L = CarrierProcessLP;
    register_params<L>(
        sim,
        {
            {"vcost", shim<L, &L::param_vcost>},
            {"capacity_factor", shim<L, &L::param_capacity_factor>},
            {"capacity_to_activity", shim<L, &L::param_capacity_to_activity>},
            {"annual_fixed_cost", shim<L, &L::param_annual_fixed_cost>},
            {"capmin", shim<L, &L::param_capmin>},
        });
  }
  {
    // OperatingMap (stage 1): per-block effective ratio of binding i,
    // state of schedule axis j, capacity value.
    using L = OperatingMapLP;
    register_params<L>(
        sim,
        {
            {"ratio_1", shim<L, &L::param_ratio_n<0>>},
            {"ratio_2", shim<L, &L::param_ratio_n<1>>},
            {"ratio_3", shim<L, &L::param_ratio_n<2>>},
            {"ratio_4", shim<L, &L::param_ratio_n<3>>},
            {"ratio_5", shim<L, &L::param_ratio_n<4>>},
            {"ratio_6", shim<L, &L::param_ratio_n<5>>},
            {"ratio_7", shim<L, &L::param_ratio_n<6>>},
            {"ratio_8", shim<L, &L::param_ratio_n<7>>},
            {"state_1", shim<L, &L::param_state_n<0>>},
            {"state_2", shim<L, &L::param_state_n<1>>},
            {"state_3", shim<L, &L::param_state_n<2>>},
            {"state_4", shim<L, &L::param_state_n<3>>},
            {"capacity_value", shim<L, &L::param_capacity_value>},
        });
  }
  // Hydrogen offtake with per-stage energy targets.
  register_carrier_demand_params<HydrogenDemandLP>(sim);
  {
    // CO₂ cap-and-trade pool (PR #495 / #496): StorageLP emin / emax /
    // ecost plus the per-stage free allocation `delivery`.
    using L = AllowancePoolLP;
    register_params<L>(sim,
                       {
                           {"emin", shim<L, &L::param_emin>},
                           {"emax", shim<L, &L::param_emax>},
                           {"ecost", shim<L, &L::param_ecost>},
                           {"delivery", shim<L, &L::param_delivery>},
                           // Auction market price / purchase cap.
                           {"auction_price", shim<L, &L::param_auction_price>},
                           {"auction_cap", shim<L, &L::param_auction_cap>},
                       });
  }
}

namespace
{
/// Capacity of a row of the attribute catalogue (the widest class,
/// `battery`, has 12); a longer row does not compile.
constexpr std::size_t k_max_ampl_class_attributes = 12;
}  // namespace

void register_ampl_variable_attributes(SimulationLP& sim)
{
  // One row per class: every attribute some `add_ampl_variable` call
  // registers (canonical names; the parser folds the accepted aliases of
  // ampl_attribute_aliases.hpp onto these).  `test_user_constraint_attr_
  // catalogue.cpp` checks that every registration a fixture makes is
  // catalogued here and that docs/user-constraints.md §3 lists exactly
  // this set.  Storage classes share the StorageLP columns (energy, eini,
  // efin, soft_emin); `drain` only where StorageLP builds a drain column
  // (a spillway: reservoir; plus the junction drain; an LNG terminal
  // never drains liquid, its flare is the gas-side `flare`), so
  // `<storage>.drain` on any other class is an unknown attribute, never a
  // silent 0.  Capacity classes add the CapacityObject columns (capainst,
  // capacost, expmod).
  //
  // Static storage, no allocation: each row is a fixed-capacity array
  // whose unused tail stays empty.  (A nested std::initializer_list here
  // dangled: the inner lists' backing arrays die at the end of the
  // initialisation, so the loop read dead stack.)
  using ClassAttributes =
      std::pair<std::string_view,
                std::array<std::string_view, k_max_ampl_class_attributes>>;
  // clang-format off
  static constexpr auto table = std::to_array<ClassAttributes>({
      {"allowance_pool", {"energy", "eini", "efin", "soft_emin", "free_allocation", "auction"}},
      {"ammonia_storage", {"energy", "eini", "efin", "soft_emin", "charge", "discharge", "capainst", "capacost", "expmod"}},
      {"battery", {"energy", "eini", "efin", "soft_emin", "charge", "discharge", "flow", "throughput", "capainst", "capacost", "expmod"}},
      {"bus", {"theta", "vsq"}},
      {"capacitor", {"capainst", "capacost", "expmod"}},
      {"carrier_converter", {"input", "capainst", "capacost", "expmod"}},
      {"carrier_process", {"activity", "activity_2", "activity_3", "activity_4",
                            "activity_5", "activity_6", "activity_7", "activity_8",
                            "capainst", "capacost", "expmod"}},
      {"commitment", {"status", "startup", "shutdown", "power"}},
      {"commodity_demand", {"load"}},
      {"commodity_storage", {"energy", "eini", "efin", "soft_emin", "charge", "discharge", "capainst", "capacost", "expmod"}},
      {"converter", {"charge", "discharge", "capainst", "capacost", "expmod"}},
      {"decision_variable", {"value", "value_in"}},
      {"demand", {"load", "fail", "capainst", "capacost", "expmod"}},
      {"emission_source", {"emissions"}},
      {"flow", {"flow"}},
      {"flow_right", {"flow", "bypass"}},
      {"flowgate", {"flow", "slack_pos", "slack_neg"}},
      {"fuel", {"offtake"}},
      {"fuel_group", {"offtake"}},
      {"gas_compressor", {"flow", "fuel", "power"}},
      {"gas_demand", {"served", "fail"}},
      {"gas_node", {"pi"}},
      {"gas_pipe", {"flow", "flow_in", "flow_out", "linepack"}},
      {"gas_supply", {"flow"}},
      {"gas_turbine", {"generation", "fuel"}},
      {"generator", {"generation", "qgen", "capainst", "capacost", "expmod"}},
      {"hydrogen_demand", {"load"}},
      {"hydrogen_storage", {"energy", "eini", "efin", "soft_emin", "charge", "discharge", "capainst", "capacost", "expmod"}},
      {"inertia_provision", {"prov"}},
      {"inertia_zone", {"req"}},
      {"junction", {"drain"}},
      {"line", {"flow", "loss", "phase_shift_angle", "capainst", "capacost", "expmod"}},
      {"line_commitment", {"status"}},
      {"lng_terminal", {"energy", "eini", "efin", "soft_emin", "volume", "delivery", "fuel", "spot", "diversion", "regas", "flare"}},
      {"reliability_zone", {"eens", "saidi", "saifi"}},
      {"reserve_provision", {"up", "dn"}},
      {"reserve_zone", {"up", "dn"}},
      {"reservoir", {"energy", "drain", "eini", "efin", "soft_emin", "volume", "extraction"}},
      {"seepage", {"flow"}},
      {"thermal_storage", {"energy", "eini", "efin", "soft_emin", "charge", "discharge", "capainst", "capacost", "expmod"}},
      {"turbine", {"generation", "flow"}},
      {"user_constraint", {"slack", "slack_pos", "slack_neg"}},
      {"volume_right", {"energy", "eini", "efin", "soft_emin", "extraction", "flow", "forfeit", "saving"}},
      {"waterway", {"flow"}},
  });
  // clang-format on
  for (const auto& [class_name, attributes] : table) {
    for (const auto attribute : attributes) {
      if (!attribute.empty()) {
        sim.register_ampl_variable_attribute(class_name, attribute);
      }
    }
  }
}

void register_ampl_iterator_dispatchers(SimulationLP& sim)
{
  sim.register_ampl_iter(Generator::class_name.snake_case(),
                         &iter_class<GeneratorLP>);
  sim.register_ampl_iter(Demand::class_name.snake_case(),
                         &iter_class<DemandLP>);
  sim.register_ampl_iter(Line::class_name.snake_case(), &iter_class<LineLP>);
  sim.register_ampl_iter(Battery::class_name.snake_case(),
                         &iter_class<BatteryLP>);
  sim.register_ampl_iter(Reservoir::class_name.snake_case(),
                         &iter_class<ReservoirLP>);
  sim.register_ampl_iter(Waterway::class_name.snake_case(),
                         &iter_class<WaterwayLP>);
  sim.register_ampl_iter(Turbine::class_name.snake_case(),
                         &iter_class<TurbineLP>);
  sim.register_ampl_iter(Converter::class_name.snake_case(),
                         &iter_class<ConverterLP>);
  sim.register_ampl_iter(Junction::class_name.snake_case(),
                         &iter_class<JunctionLP>);
  sim.register_ampl_iter(Flow::class_name.snake_case(), &iter_class<FlowLP>);
  sim.register_ampl_iter(FlowRight::class_name.snake_case(),
                         &iter_class<FlowRightLP>);
  sim.register_ampl_iter(VolumeRight::class_name.snake_case(),
                         &iter_class<VolumeRightLP>);
  sim.register_ampl_iter(ReservoirSeepageLP::SeepageName,
                         &iter_class<ReservoirSeepageLP>);
  // Unlocks ``sum(reservoir_discharge_limit(all).…)`` enumeration
  // patterns over the volume-dependent discharge caps.
  sim.register_ampl_iter(ReservoirDischargeLimit::class_name.snake_case(),
                         &iter_class<ReservoirDischargeLimitLP>);
  sim.register_ampl_iter(ReserveProvision::class_name.snake_case(),
                         &iter_class<ReserveProvisionLP>);
  sim.register_ampl_iter(ReserveZone::class_name.snake_case(),
                         &iter_class<ReserveZoneLP>);
  sim.register_ampl_iter(Bus::class_name.snake_case(), &iter_class<BusLP>);
  sim.register_ampl_iter(LngTerminal::class_name.snake_case(),
                         &iter_class<LngTerminalLP>);
  sim.register_ampl_iter(Fuel::class_name.snake_case(), &iter_class<FuelLP>);
  sim.register_ampl_iter(EmissionZone::class_name.snake_case(),
                         &iter_class<EmissionZoneLP>);
  sim.register_ampl_iter(EmissionSource::class_name.snake_case(),
                         &iter_class<EmissionSourceLP>);
  // Commitment exposes status/startup/shutdown PAMPL variables and must be
  // iterable for `sum(commitment(all).status)` (the deprecated
  // `simple_commitment(...)` spelling is folded onto it by the parser).
  sim.register_ampl_iter(Commitment::class_name.snake_case(),
                         &iter_class<CommitmentLP>);
  // Deprecated alias (the parser folds it onto `commitment`; registered so
  // the Python PAMPL validator and the runtime agree on accepted names).
  sim.register_ampl_iter(SimpleCommitment::class_name.snake_case(),
                         &iter_class<CommitmentLP>);
  // Inertia: zone-level requirement column + per-generator provision
  // columns; both register AMPL variables on every (scenario, stage).
  sim.register_ampl_iter(InertiaZone::class_name.snake_case(),
                         &iter_class<InertiaZoneLP>);
  sim.register_ampl_iter(InertiaProvision::class_name.snake_case(),
                         &iter_class<InertiaProvisionLP>);
  // Reliability indices (EENS / SAIDI / SAIFI) of a distribution zone.
  sim.register_ampl_iter(ReliabilityZone::class_name.snake_case(),
                         &iter_class<ReliabilityZoneLP>);
  // Free continuous decision variable referenced via
  // `decision_variable("X").value` from PAMPL constraints.
  sim.register_ampl_iter(DecisionVariable::class_name.snake_case(),
                         &iter_class<DecisionVariableLP>);
  // UserConstraint: enables `sum(user_constraint(all).rhs)` and other
  // class-level iteration patterns over user constraints.
  sim.register_ampl_iter(UserConstraint::class_name.snake_case(),
                         &iter_class<UserConstraintLP>);

  // Multi-carrier element family (PR #483 / #484 / #485) — typed
  // balance nodes + their storage peers + the cross-carrier
  // converter.  Each gets ``sum(<class>(all).<attr>)`` support
  // via class-level iteration.
  sim.register_ampl_iter(ThermalNode::class_name.snake_case(),
                         &iter_class<ThermalNodeLP>);
  sim.register_ampl_iter(ThermalStorage::class_name.snake_case(),
                         &iter_class<ThermalStorageLP>);
  sim.register_ampl_iter(HydrogenNode::class_name.snake_case(),
                         &iter_class<HydrogenNodeLP>);
  sim.register_ampl_iter(HydrogenStorage::class_name.snake_case(),
                         &iter_class<HydrogenStorageLP>);
  sim.register_ampl_iter(HydrogenDemand::class_name.snake_case(),
                         &iter_class<HydrogenDemandLP>);
  sim.register_ampl_iter(AmmoniaNode::class_name.snake_case(),
                         &iter_class<AmmoniaNodeLP>);
  sim.register_ampl_iter(AmmoniaStorage::class_name.snake_case(),
                         &iter_class<AmmoniaStorageLP>);
  sim.register_ampl_iter(CarrierConverter::class_name.snake_case(),
                         &iter_class<CarrierConverterLP>);
  sim.register_ampl_iter(CommodityNode::class_name.snake_case(),
                         &iter_class<CommodityNodeLP>);
  sim.register_ampl_iter(CommodityStorage::class_name.snake_case(),
                         &iter_class<CommodityStorageLP>);
  sim.register_ampl_iter(CommodityDemand::class_name.snake_case(),
                         &iter_class<CommodityDemandLP>);
  sim.register_ampl_iter(CarrierProcess::class_name.snake_case(),
                         &iter_class<CarrierProcessLP>);
  sim.register_ampl_iter(OperatingMap::class_name.snake_case(),
                         &iter_class<OperatingMapLP>);

  // AllowancePool — CO₂ cap-and-trade pool (PR #495 / #496).
  sim.register_ampl_iter(AllowancePool::class_name.snake_case(),
                         &iter_class<AllowancePoolLP>);

  // Gas network: `sum(gas_supply(all).flow)` and friends.
  sim.register_ampl_iter(GasNode::class_name.snake_case(),
                         &iter_class<GasNodeLP>);
  sim.register_ampl_iter(GasSupply::class_name.snake_case(),
                         &iter_class<GasSupplyLP>);
  sim.register_ampl_iter(GasDemand::class_name.snake_case(),
                         &iter_class<GasDemandLP>);
  sim.register_ampl_iter(GasPipe::class_name.snake_case(),
                         &iter_class<GasPipeLP>);
  sim.register_ampl_iter(GasCompressor::class_name.snake_case(),
                         &iter_class<GasCompressorLP>);
  sim.register_ampl_iter(GasTurbine::class_name.snake_case(),
                         &iter_class<GasTurbineLP>);

  // Capacitor: its expansion columns (capainst / capacost / expmod) sum
  // like any other capacity class's.
  sim.register_ampl_iter(Capacitor::class_name.snake_case(),
                         &iter_class<CapacitorLP>);
  // Diesel carrier: `sum(diesel_route(all).flow)` and friends.
  sim.register_ampl_iter(DieselNode::class_name.snake_case(),
                         &iter_class<DieselNodeLP>);
  sim.register_ampl_iter(DieselTank::class_name.snake_case(),
                         &iter_class<DieselTankLP>);
  sim.register_ampl_iter(DieselRoute::class_name.snake_case(),
                         &iter_class<DieselRouteLP>);
  sim.register_ampl_iter(DieselSupply::class_name.snake_case(),
                         &iter_class<DieselSupplyLP>);
  sim.register_ampl_iter(DieselDemand::class_name.snake_case(),
                         &iter_class<DieselDemandLP>);
  sim.register_ampl_iter(DieselGeneratorLink::class_name.snake_case(),
                         &iter_class<DieselGeneratorLinkLP>);
  // Fuel-oil carrier: `sum(fuel_oil_route(all).flow)` and friends.
  sim.register_ampl_iter(FuelOilNode::class_name.snake_case(),
                         &iter_class<FuelOilNodeLP>);
  sim.register_ampl_iter(FuelOilTank::class_name.snake_case(),
                         &iter_class<FuelOilTankLP>);
  sim.register_ampl_iter(FuelOilRoute::class_name.snake_case(),
                         &iter_class<FuelOilRouteLP>);
  sim.register_ampl_iter(FuelOilSupply::class_name.snake_case(),
                         &iter_class<FuelOilSupplyLP>);
  sim.register_ampl_iter(FuelOilDemand::class_name.snake_case(),
                         &iter_class<FuelOilDemandLP>);
  sim.register_ampl_iter(FuelOilGeneratorLink::class_name.snake_case(),
                         &iter_class<FuelOilGeneratorLinkLP>);
  // Thermal-use fuels and useful heat.
  sim.register_ampl_iter(FirewoodNode::class_name.snake_case(),
                         &iter_class<FirewoodNodeLP>);
  sim.register_ampl_iter(FirewoodSupply::class_name.snake_case(),
                         &iter_class<FirewoodSupplyLP>);
  sim.register_ampl_iter(FirewoodDemand::class_name.snake_case(),
                         &iter_class<FirewoodDemandLP>);
  sim.register_ampl_iter(LpgNode::class_name.snake_case(),
                         &iter_class<LpgNodeLP>);
  sim.register_ampl_iter(LpgSupply::class_name.snake_case(),
                         &iter_class<LpgSupplyLP>);
  sim.register_ampl_iter(LpgDemand::class_name.snake_case(),
                         &iter_class<LpgDemandLP>);
  sim.register_ampl_iter(KeroseneNode::class_name.snake_case(),
                         &iter_class<KeroseneNodeLP>);
  sim.register_ampl_iter(KeroseneSupply::class_name.snake_case(),
                         &iter_class<KeroseneSupplyLP>);
  sim.register_ampl_iter(KeroseneDemand::class_name.snake_case(),
                         &iter_class<KeroseneDemandLP>);
  sim.register_ampl_iter(FirewoodGeneratorLink::class_name.snake_case(),
                         &iter_class<FirewoodGeneratorLinkLP>);
  sim.register_ampl_iter(ThermalDemand::class_name.snake_case(),
                         &iter_class<ThermalDemandLP>);
  // Coal carrier: `sum(coal_route(all).flow)` and friends.
  sim.register_ampl_iter(CoalNode::class_name.snake_case(),
                         &iter_class<CoalNodeLP>);
  sim.register_ampl_iter(CoalStockpile::class_name.snake_case(),
                         &iter_class<CoalStockpileLP>);
  sim.register_ampl_iter(CoalRoute::class_name.snake_case(),
                         &iter_class<CoalRouteLP>);
  sim.register_ampl_iter(CoalSupply::class_name.snake_case(),
                         &iter_class<CoalSupplyLP>);
  sim.register_ampl_iter(CoalDemand::class_name.snake_case(),
                         &iter_class<CoalDemandLP>);
  sim.register_ampl_iter(CoalGeneratorLink::class_name.snake_case(),
                         &iter_class<CoalGeneratorLinkLP>);

  // LineCommitment registers `status` per (scenario, stage); iterable so
  // `sum(line_commitment(all).status)` resolves.
  sim.register_ampl_iter(LineCommitment::class_name.snake_case(),
                         &iter_class<LineCommitmentLP>);
  sim.register_ampl_iter(Flowgate::class_name.snake_case(),
                         &iter_class<FlowgateLP>);
  sim.register_ampl_iter(FuelGroup::class_name.snake_case(),
                         &iter_class<FuelGroupLP>);

  register_ampl_filter_key_schemas(sim);
}

void register_ampl_filter_key_schemas(SimulationLP& sim)
{
  // Filter-key schema of `sum(class(all : key ...))`: every metadata key
  // the class's `add_to_lp` may register, set or not on a given element.
  // A predicate on any other key is a build error (element_column_resolver
  // `check_filter_keys`).  Keep equal to the docs/user-constraints.md §5
  // metadata table (test_pampl_filter_keys.cpp checks both).
  using SV = std::string_view;
  static constexpr std::array<SV, 3> generator_keys {
      GeneratorLP::TypeKey,
      GeneratorLP::BusKey,
      GeneratorLP::FuelKey,
  };
  static constexpr std::array<SV, 2> demand_keys {
      DemandLP::TypeKey,
      DemandLP::BusKey,
  };
  static constexpr std::array<SV, 3> line_keys {
      LineLP::TypeKey,
      LineLP::BusAKey,
      LineLP::BusBKey,
  };
  static constexpr std::array<SV, 1> type_keys {
      GasNodeLP::TypeKey,
  };
  static constexpr std::array<SV, 2> gas_node_ref_keys {
      GasNodeLP::TypeKey,
      GasNodeLP::GasNodeKey,
  };
  static constexpr std::array<SV, 3> gas_pipe_keys {
      GasNodeLP::TypeKey,
      GasPipeLP::GasNodeAKey,
      GasPipeLP::GasNodeBKey,
  };
  static constexpr std::array<SV, 3> gas_compressor_keys {
      GasNodeLP::TypeKey,
      GasCompressorLP::GasNodeInKey,
      GasCompressorLP::GasNodeOutKey,
  };
  static constexpr std::array<SV, 3> gas_turbine_keys {
      GasNodeLP::TypeKey,
      GasNodeLP::GasNodeKey,
      GasTurbineLP::GeneratorKey,
  };

  sim.register_ampl_filter_keys(Generator::class_name.snake_case(),
                                generator_keys);
  sim.register_ampl_filter_keys(Demand::class_name.snake_case(), demand_keys);
  sim.register_ampl_filter_keys(Line::class_name.snake_case(), line_keys);
  for (const auto cls :
       {
           Battery::class_name.snake_case(),
           Bus::class_name.snake_case(),
           GasNode::class_name.snake_case(),
           CarrierConverter::class_name.snake_case(),
           CarrierProcess::class_name.snake_case(),
           ThermalStorage::class_name.snake_case(),
           HydrogenStorage::class_name.snake_case(),
           AmmoniaStorage::class_name.snake_case(),
           CommodityStorage::class_name.snake_case(),
       })
  {
    sim.register_ampl_filter_keys(cls, type_keys);
  }
  sim.register_ampl_filter_keys(GasSupply::class_name.snake_case(),
                                gas_node_ref_keys);
  sim.register_ampl_filter_keys(GasDemand::class_name.snake_case(),
                                gas_node_ref_keys);
  sim.register_ampl_filter_keys(GasPipe::class_name.snake_case(),
                                gas_pipe_keys);
  sim.register_ampl_filter_keys(GasCompressor::class_name.snake_case(),
                                gas_compressor_keys);
  sim.register_ampl_filter_keys(GasTurbine::class_name.snake_case(),
                                gas_turbine_keys);
}

}  // namespace gtopt
