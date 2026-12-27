// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      uc_attr_fixtures.hpp
 * @brief     Fixtures + helpers of the user-constraint attribute tests
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Five small systems that, together, build at least one element of
 * every PAMPL class with LP variables (see
 * `register_ampl_variable_attributes`), on a two-stage, one-block-per-stage
 * horizon solved with HiGHS (falls back to the default solver).  The
 * helpers enumerate the (class, uid, attribute) references a built
 * PlanningLP registered and evaluate an attribute from the solution the
 * same way the resolver stamps it (Σ weight · primal + offset), so a test
 * can bind any attribute with a user constraint and check the effect.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt::test::uc_attr
{

/// Electric + hydro + emissions (from the AMPL param golden fixture).
inline constexpr std::string_view kElectricHydro = R"({
 "name":"uc_attr_electric_hydro",
 "bus_array":[{"uid":1,"name":"b1"},{"uid":2,"name":"b2"}],
 "generator_array":[
  {"uid":1,"name":"g1","bus":"b1","pmin":11,"pmax":101,"gcost":21,
   "lossfactor":0.031,"heat_rate":9.1,"emission_rate":0.41,
   "initial_generation":41,"fuel":"gas","capacity":101},
  {"uid":2,"name":"g_hydro","bus":"b2","pmax":300,"gcost":0,
   "capacity":300}],
 "demand_array":[{"uid":1,"name":"d1","bus":"b2","lmax":51,"fcost":501,
   "lossfactor":0.021,"capacity":51}],
 "line_array":[{"uid":1,"name":"l1","bus_a":"b1","bus_b":"b2",
   "tmax_ab":201,"tmax_ba":202,"reactance":0.11,"voltage":220,
   "lossfactor":0.012,"resistance":0.013,"tcost":0.7}],
 "flowgate_array":[{"uid":1,"name":"fg1","lines":["l1"],"max_flow":302}],
 "fuel_array":[{"uid":1,"name":"gas","price":5.5,"heat_content":1.1,
   "combustion_emission_factor":0.2,"upstream_emission_factor":0.01,
   "max_offtake":1000,"max_offtake_cost":7,"min_offtake":10,
   "min_offtake_cost":3}],
 "fuel_group_array":[{"uid":1,"name":"fgr1","fuels":["gas"],
   "max_offtake_day":3030}],
 "emission_array":[{"uid":1,"name":"co2"}],
 "emission_zone_array":[{"uid":1,"name":"ez1","emissions":[{"emission":1}],
   "cap":1000,"cap_cost":50,"price":25}],
 "emission_source_array":[{"uid":1,"name":"es1","generator":1,"zone":1,
   "emission":1,"rate":0.4,"upstream_rate":0.05}],
 "junction_array":[{"uid":1,"name":"j_up"},
   {"uid":2,"name":"j_down","drain":true}],
 "waterway_array":[{"uid":1,"name":"ww1","junction_a":1,"junction_b":2,
   "capacity":75,"lossfactor":0.1,"fmin":0,"fmax":50,"fcost":0.4},
   {"uid":2,"name":"ww_filt","junction_a":1,"junction_b":2,"fmin":0,
   "fmax":100}],
 "flow_array":[{"uid":1,"name":"inflow1","direction":1,"junction":1,
   "discharge":20}],
 "reservoir_array":[{"uid":1,"name":"rsv1","junction":1,"capacity":9500,
   "emin":100,"emax":9000,"ecost":0.5,"eini":5000}],
 "reservoir_seepage_array":[{"uid":1,"name":"filt1","waterway":2,
   "reservoir":1,"slope":0.0001,"constant":0.5}],
 "turbine_array":[{"uid":1,"name":"t1","waterway":1,"generator":2,
   "production_factor":2.5,"efficiency":0.95,"capacity":200}],
 "flow_right_array":[{"uid":1,"name":"fr1","junction_a":1,"fmin":0,
   "fmax":20,"target":10,"fcost":3,"uvalue":4}],
 "volume_right_array":[{"uid":1,"name":"vr1","reservoir":1,"emin":0,
   "emax":500,"eini":0,"demand":100,"fmax":30,"saving_rate":0.5,
   "fail_cost":1000}]})";

/// Gas network + LNG terminal.
inline constexpr std::string_view kGas = R"({
 "name":"uc_attr_gas","bus_array":[{"uid":1,"name":"B"}],
 "generator_array":[
  {"uid":1,"name":"G_T","bus":"B","pmax":600,"capacity":600,"gcost":0},
  {"uid":2,"name":"G_lng","bus":"B","pmax":50,"capacity":50,"gcost":1}],
 "demand_array":[{"uid":1,"name":"D","bus":"B","lmax":100}],
 "gas_node_array":[
  {"uid":1,"name":"S","pmin":30,"pmax":60,"pressure_cost":-0.0001},
  {"uid":2,"name":"T","pmin":40,"pmax":70,"pressure_cost":-0.0002}],
 "gas_supply_array":[{"uid":1,"name":"SUPPLY","gas_node":"S","fmin":5,
   "fmax":1000,"cost":300,"volume":5000}],
 "gas_demand_array":[{"uid":1,"name":"CITY","gas_node":"T","load":50,
   "fail_cost":3000}],
 "gas_pipe_array":[{"uid":1,"name":"S_T","gas_node_a":"S",
   "gas_node_b":"T","weymouth_mode":"none","fmax":300}],
 "gas_compressor_array":[{"uid":1,"name":"CS","gas_node_in":"S",
   "gas_node_out":"T","fmax":310,"max_ratio":1.5,"fuel_model":"none",
   "allow_bypass":true,"power_max":7}],
 "gas_turbine_array":[{"uid":1,"name":"G_T_gas","generator":"G_T",
   "gas_node":"T","heat_rate":0.2}],
 "lng_terminal_array":[{"uid":1,"name":"lng1","emin":10,"emax":1000,
   "ecost":0.6,"eini":100,"delivery":300,
   "spot_cargo_volume":100,"spot_cargo_max":1,"spot_cost":5,
   "spot_integer":false,
   "generators":[{"generator":"G_lng","heat_rate":0.1}]}]})";

/// Multi-carrier storage / conversion + battery + allowance pool.
inline constexpr std::string_view kMultiCarrier = R"({
 "name":"uc_attr_multi_carrier",
 "bus_array":[{"uid":1,"name":"b1"}],
 "generator_array":[{"uid":1,"name":"g1","bus":"b1","pmax":100,
   "gcost":10,"capacity":100}],
 "demand_array":[{"uid":1,"name":"d1","bus":"b1","lmax":20,"capacity":20}],
 "battery_array":[{"uid":1,"name":"bat1","bus":"b1","emin":4,"emax":404,
   "ecost":0.4,"eini":4,"input_efficiency":0.93,"output_efficiency":0.94,
   "capacity":404}],
 "thermal_node_array":[{"uid":31,"name":"th_node"}],
 "thermal_storage_array":[{"uid":1,"name":"tes","thermal_node":31,
   "input_efficiency":0.91,"output_efficiency":0.92,"emin":1,"emax":101,
   "ecost":0.1,"eini":1,"capacity":101}],
 "hydrogen_node_array":[{"uid":11,"name":"h2_node"}],
 "hydrogen_storage_array":[{"uid":1,"name":"h2s","hydrogen_node":11,
   "input_efficiency":0.81,"output_efficiency":0.82,"emin":2,"emax":202,
   "ecost":0.2,"eini":2,"capacity":202}],
 "hydrogen_demand_array":[{"uid":1,"name":"h2d","hydrogen_node":11,
   "lmax":12,"lmin":0,"price":60}],
 "ammonia_node_array":[{"uid":22,"name":"nh3_node"}],
 "ammonia_storage_array":[{"uid":1,"name":"nh3s","ammonia_node":22,
   "input_efficiency":0.71,"output_efficiency":0.72,"emin":3,"emax":303,
   "ecost":0.3,"eini":3,"capacity":303}],
 "carrier_converter_array":[{"uid":1,"name":"electrolyser",
   "from_carrier":"electric","to_carrier":"hydrogen","from_node":1,
   "to_node":11,"efficiency":0.65,"ocost":4,"capacity":50}],
 "commodity_node_array":[{"uid":41,"name":"c_node"}],
 "commodity_storage_array":[{"uid":1,"name":"cs","commodity_node":41,
   "input_efficiency":0.61,"output_efficiency":0.62,"emin":6,"emax":606,
   "ecost":0.6,"eini":6,"capacity":606}],
 "commodity_demand_array":[{"uid":1,"name":"cd","commodity_node":41,
   "lmax":13,"lmin":0,"price":70}],
 "carrier_process_array":[{"uid":1,"name":"proc","vcost":8,
   "capacity_factor":0.55,"capacity_to_activity":31.5,
   "capacity":2,"outputs":[{"node":41}]}],
 "emission_array":[{"uid":1,"name":"co2"}],
 "allowance_pool_array":[{"uid":1,"name":"pool","emission":1,"emin":5,
   "emax":505,"ecost":0.05,"eini":50,"delivery":60}]})";

/// Unit commitment, line switching, reserves, inertia, a converter-coupled
/// battery and generation expansion.
inline constexpr std::string_view kCommitReserve = R"({
 "name":"uc_attr_commit_reserve",
 "bus_array":[{"uid":1,"name":"b1"},{"uid":2,"name":"b2"}],
 "generator_array":[
  {"uid":1,"name":"g_base","bus":"b1","pmin":20,"pmax":200,"gcost":10,
   "capacity":200},
  {"uid":2,"name":"g_peak","bus":"b2","pmax":100,"gcost":50,
   "capacity":100},
  {"uid":3,"name":"g_exp","bus":"b2","gcost":5,"capacity":0,
   "expcap":50,"expmod":2,"annual_capcost":10},
  {"uid":4,"name":"bgen","bus":"b1","pmax":50,"capacity":50,"gcost":0}],
 "demand_array":[
  {"uid":1,"name":"d1","bus":"b2","lmax":120,"capacity":120},
  {"uid":2,"name":"bdem","bus":"b1","lmax":50,"fcost":0}],
 "line_array":[{"uid":1,"name":"l12","bus_a":"b1","bus_b":"b2",
   "tmax_ab":150,"tmax_ba":150,"reactance":0.1}],
 "line_commitment_array":[{"uid":1,"name":"l12_ots","line":"l12",
   "relax":true,"fixed_status":-1}],
 "battery_array":[{"uid":1,"name":"bat","emin":0,"emax":100,"eini":10,
   "input_efficiency":1,"output_efficiency":1}],
 "converter_array":[{"uid":1,"name":"conv","battery":"bat",
   "generator":"bgen","demand":"bdem"}],
 "commitment_array":[{"uid":1,"name":"uc_base","generator":"g_base",
   "relax":true}],
 "reserve_zone_array":[{"uid":1,"name":"rz","urreq":10,"urcost":1000,
   "drreq":5,"drcost":1000}],
 "reserve_provision_array":[{"uid":1,"name":"g_base_rp",
   "generator":"g_base","reserve_zones":["rz"],"urmax":30,"drmax":30,
   "ur_provision_factor":1,"dr_provision_factor":1}],
 "inertia_zone_array":[{"uid":1,"name":"iz","requirement":300,
   "cost":1000}],
 "inertia_provision_array":[{"uid":1,"name":"ip_base",
   "generator":"g_base","inertia_zones":[1],"inertia_constant":5,
   "rated_power":100,"cost":0.01}],
 "decision_variable_array":[{"uid":1,"name":"dv1","lower_bound":0,
   "upper_bound":1000,"cost":0.001}]})";

/// A 3-bus loop with a controllable phase-shifting transformer on l13
/// (`phase_shift_mode = controllable`): the only fixture that builds the
/// `line.phase_shift_angle` column.
inline constexpr std::string_view kPhaseShifter = R"({
 "name":"uc_attr_phase_shifter",
 "bus_array":[{"uid":1,"name":"b1"},{"uid":2,"name":"b2"},
   {"uid":3,"name":"b3"}],
 "generator_array":[
  {"uid":1,"name":"g_cheap","bus":"b1","pmax":200,"gcost":10,
   "capacity":200},
  {"uid":2,"name":"g_dear","bus":"b3","pmax":200,"gcost":40,
   "capacity":200}],
 "demand_array":[{"uid":1,"name":"d3","bus":"b3","lmax":120,
   "capacity":120}],
 "line_array":[
  {"uid":1,"name":"l12","bus_a":"b1","bus_b":"b2","tmax_ab":150,
   "tmax_ba":150,"reactance":0.1},
  {"uid":2,"name":"l23","bus_a":"b2","bus_b":"b3","tmax_ab":150,
   "tmax_ba":150,"reactance":0.1},
  {"uid":3,"name":"l13","bus_a":"b1","bus_b":"b3","tmax_ab":150,
   "tmax_ba":150,"reactance":0.1,"phase_shift_mode":"controllable",
   "phase_shift_min_deg":-30,"phase_shift_max_deg":30,
   "phase_shift_cost":0.01}]})";

/// Every fixture, labelled.
inline constexpr std::array kFixtures {
    std::pair {std::string_view {"electric_hydro"}, kElectricHydro},
    std::pair {std::string_view {"gas"}, kGas},
    std::pair {std::string_view {"multi_carrier"}, kMultiCarrier},
    std::pair {std::string_view {"commit_reserve"}, kCommitReserve},
    std::pair {std::string_view {"phase_shifter"}, kPhaseShifter},
};

/// Planning around @p system_json: two stages of one 1-h block each, one
/// scenario, strict constraint mode, physical objective (scale 1).
[[nodiscard]] inline Planning make_planning(std::string_view system_json)
{
  const auto json = std::format(R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "constraint_mode": "strict",
    "model_options": {{ "scale_objective": 1, "demand_fail_cost": 1000 }}
  }},
  "simulation": {{
    "block_array": [ {{ "uid": 1, "duration": 1 }},
                     {{ "uid": 2, "duration": 1 }} ],
    "stage_array": [ {{ "uid": 1, "first_block": 0, "count_block": 1 }},
                     {{ "uid": 2, "first_block": 1, "count_block": 1 }} ],
    "scenario_array": [ {{ "uid": 1 }} ]
  }},
  "system": {}
}})",
                                system_json);
  Planning base;
  base.merge(parse_planning_json(json));
  if (SolverRegistry::instance().has_solver("highs")) {
    base.options.lp_matrix_options.solver_name = "highs";
  }
  return base;
}

/// Append a user constraint (uid from 900) to @p planning.
inline void add_uc(Planning& planning, std::string name, std::string expression)
{
  auto& ucs = planning.system.user_constraint_array;
  ucs.push_back(UserConstraint {
      .uid = Uid {static_cast<int>(900 + ucs.size())},
      .name = std::move(name),
      .expression = std::move(expression),
  });
}

/// Build + solve; nullptr when the build throws or the solve fails.
/// @p error receives the build exception message.
[[nodiscard]] inline std::unique_ptr<PlanningLP> build_and_solve(
    Planning planning, std::string* error = nullptr)
{
  try {
    auto plp = std::make_unique<PlanningLP>(std::move(planning));
    const auto res = plp->resolve();
    if (!res.has_value()) {
      if (error != nullptr) {
        *error = "solve failed";
      }
      return nullptr;
    }
    return plp;
  } catch (const std::exception& ex) {
    if (error != nullptr) {
      *error = ex.what();
    }
    return nullptr;
  }
}

/// One (class, element uid, attribute) reference.
struct AttrRef
{
  std::string class_name;
  Uid uid {unknown_uid};
  std::string attribute;

  [[nodiscard]] std::string pampl() const
  {
    return std::format("{}({}).{}", class_name, uid, attribute);
  }
};

[[nodiscard]] inline const SystemLP& first_system(const PlanningLP& plp)
{
  return plp.systems().front().front();
}

/// Every element uid of @p class_name in the first cell.
[[nodiscard]] inline std::vector<Uid> class_uids(const SystemContext& sc,
                                                 std::string_view class_name)
{
  std::vector<Uid> uids;
  if (const auto fn = sc.find_ampl_iter(class_name)) {
    fn(sc,
       &uids,
       [](void* state, Uid uid)
       { static_cast<std::vector<Uid>*>(state)->push_back(uid); });
  }
  return uids;
}

/// Every (class, uid, attribute) registered at stage index @p stage_index
/// of the first cell — catalogued classes only, user constraints excluded.
[[nodiscard]] inline std::vector<AttrRef> registered_refs(
    const PlanningLP& plp, std::size_t stage_index = 0)
{
  const auto& sys = first_system(plp);
  const auto& sc = sys.system_context();
  const auto& sim = plp.simulation();
  const auto scen = sim.scenarios().front().uid();
  const auto stage = sim.stages().at(stage_index).uid();
  std::vector<AttrRef> out;
  for (const auto& key : sim.ampl_variable_attributes()) {
    if (key.class_name == "user_constraint") {
      continue;
    }
    for (const auto uid : class_uids(sc, key.class_name)) {
      if (sc.find_ampl_variable(key.class_name, uid, key.attribute, scen, stage)
          != nullptr)
      {
        out.push_back(AttrRef {
            .class_name = std::string {key.class_name},
            .uid = uid,
            .attribute = std::string {key.attribute},
        });
      }
    }
  }
  return out;
}

/// Physical value of @p ref at (stage @p stage_index, its first block)
/// from the solution: Σ weight · primal + offset, or the folded constant.
/// nullopt when the reference has no registration there.
[[nodiscard]] inline std::optional<double> eval_ref(const PlanningLP& plp,
                                                    const AttrRef& ref,
                                                    std::size_t stage_index = 0)
{
  const auto& sys = first_system(plp);
  const auto& sc = sys.system_context();
  const auto& sim = plp.simulation();
  const auto& stage = sim.stages().at(stage_index);
  const auto buid = stage.blocks().front().uid();
  const auto* var = sc.find_ampl_variable(ref.class_name,
                                          ref.uid,
                                          ref.attribute,
                                          sim.scenarios().front().uid(),
                                          stage.uid());
  if (var == nullptr) {
    return std::nullopt;
  }
  const auto sol = sys.linear_interface().get_col_sol();
  if (const auto weighted = var->weighted_cols_at(buid); !weighted.empty()) {
    double v = var->offset_at(buid);
    for (const auto& [col, w] : weighted) {
      v += w * sol[col];
    }
    return v;
  }
  if (const auto cols = var->cols_at(buid); !cols.empty()) {
    double v = 0.0;
    for (const auto& col : cols) {
      v += sol[col];
    }
    return v;
  }
  if (const auto col = var->col_at(buid)) {
    return sol[*col] + var->offset_at(buid);
  }
  if (const auto c = var->constant_at(buid)) {
    return *c;
  }
  return std::nullopt;
}

/// `|a − b| ≤ tol · max(1, |b|)`.
[[nodiscard]] inline bool near(double a, double b, double tol = 1e-6)
{
  return std::abs(a - b) <= tol * std::max(1.0, std::abs(b));
}

}  // namespace gtopt::test::uc_attr
