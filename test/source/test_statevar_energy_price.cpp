// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_statevar_energy_price.cpp
 * @brief     Every energy-carrying SDDP state is priced at VOLL × factor
 *
 * The SDDP elastic slack of a state is priced as energy valued at the
 * VOLL (`StateVarLink::value_cost`, sddp_method_alpha.cpp):
 *
 *   value_cost [obj$ / physical unit] = VOLL × |f| × probability × discount
 *   raw slack coefficient             = value_cost × col_scale / scale_obj
 *
 * with f = the state's `energy_equivalent_factor` [MWh / state unit].
 * Before, two energy-carrying states had no factor (f = 0, priced at the
 * mean price of the other states): the GasPipe line pack (now the mean
 * 1 / heat_rate of the gas turbines [MWh/km³]) and the VolumeRight
 * (now the hydro chain of its source reservoir / flow_conversion_rate
 * [MWh/hm³]).
 *
 * Installed capacity (`capainst`) is not priced as energy: its slack
 * costs the element's own investment cost per MW as the LP books it
 * (`StateVariable::elastic_unit_cost`, `StateVarLink::direct_price`).
 */
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/basic_types.hpp>
#include <gtopt/benders_cut.hpp>
#include <gtopt/bus.hpp>
#include <gtopt/capacity_object_lp.hpp>
#include <gtopt/energy_equivalent_factor.hpp>
#include <gtopt/gas_pipe.hpp>
#include <gtopt/generator.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/json/json_system.hpp>
#include <gtopt/line.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_matrix_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reservoir.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/state_variable.hpp>
#include <gtopt/volume_right.hpp>

#include "require_value.hpp"
#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

/// Raw objective coefficient of the up-lift slack that the elastic value
/// clone gives a state carrying the prices of @p real, on a one-state LP
/// whose dependent column has col_scale @p col_scale, under
/// scale_objective @p scale_obj.  Box [0, 100], trial 10, row x ≥ 50: the
/// clone must lift the state, so the slack is created and priced.
/// @p base is the uniform-price base b of the phase (0 = the mean energy
/// weight of the link set, here the lone link: its own factor).
[[nodiscard]] double svep_raw_slack_cost(const StateVarLink& real,
                                         double col_scale,
                                         double scale_obj,
                                         double base = 0.0)
{
  constexpr double trial = 10.0;
  LinearProblem lp;
  const auto col = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 100.0,
      .scale = col_scale,
  });
  SparseRow row;
  row[col] = 1.0;
  row.lowb = 50.0;
  row.uppb = LinearProblem::DblMax;
  std::ignore = lp.add_row(std::move(row));

  LpMatrixOptions opts;
  opts.scale_objective = scale_obj;
  opts.equilibration_method = LpEquilibrationMethod::none;
  LinearInterface li;
  li.load_flat(lp.flatten(opts));
  li.save_base_numrows();
  REQUIRE(li.initial_solve().has_value());
  li.set_col_low(col, trial);
  li.set_col_upp(col, trial);

  StateVariable svar {
      StateVariable::LPKey {
          .scene_index = first_scene_index(),
          .phase_index = PhaseIndex {0},
      },
      ColIndex {100},
      col_scale,
      LpContext {},
  };
  svar.set_col_sol(trial / col_scale);
  const std::vector<StateVarLink> links {
      StateVarLink {
          .source_col = ColIndex {100},
          .dependent_col = col,
          .target_phase_index = PhaseIndex {1},
          .trial_value = trial / col_scale,
          .source_low = 0.0,
          .source_upp = 100.0,
          .var_scale = col_scale,
          .elastic_cost = real.elastic_cost,
          .elastic_cost_ref = real.elastic_cost_ref,
          .value_cost = real.value_cost,
          .value_cost_ref = real.value_cost_ref,
          .direct_price = real.direct_price,
          .state_var = &svar,
      },
  };
  auto r_opt = elastic_value_solve(
      li, links, 1.0, SolverOptions {}, ElasticCostPolicy {.base_cost = base});
  auto& r = test_support::require_value(r_opt);
  REQUIRE(r.solved);
  REQUIRE(r.link_infos.size() == 1);
  REQUIRE(r.link_infos[0].relaxed);
  return r.clone.get_obj_coeff()[r.link_infos[0].sdn_col];
}

/// The outgoing link of phase 0 whose state belongs to @p class_name.
[[nodiscard]] const StateVarLink* svep_find_link(const SDDPMethod& sddp,
                                                 const LPClassName& class_name)
{
  const auto& states = sddp.phase_states(first_scene_index());
  for (const auto& link : states[PhaseIndex {0}].outgoing_links) {
    if (link.state_var != nullptr && link.class_name == class_name) {
      return &link;
    }
  }
  return nullptr;
}

/// Check one link: factor @p f, value_cost = VOLL × f × prob × discount,
/// and the raw slack coefficient = value_cost × col_scale / scale_obj.
void svep_check_link(const PlanningLP& plp,
                     const StateVarLink& link,
                     double expected_factor)
{
  const auto& sim = plp.simulation();
  const double voll = plp.options().elastic_voll();
  const double prob = sim.scenarios().front().probability_factor();
  const double discount =
      sim.phases()[PhaseIndex {1}].stages().front().discount_factor();

  REQUIRE(link.state_var != nullptr);
  CHECK(link.state_var->energy_equivalent_factor()
        == doctest::Approx(expected_factor));
  CHECK(link.value_cost_ref == doctest::Approx(voll * prob * discount));
  CHECK(link.value_cost
        == doctest::Approx(voll * expected_factor * prob * discount));

  for (const double so : {1.0, 1000.0}) {
    for (const double s : {1.0, 10.0}) {
      CAPTURE(so);
      CAPTURE(s);
      CHECK(svep_raw_slack_cost(link, s, so)
            == doctest::Approx(voll * expected_factor * prob * discount * s
                               / so));
    }
  }
}

// clang-format off

/// Two phases of one 4-block stage; one linepack pipe, one gas turbine
/// with heat_rate 0.2 km³/MWh (factor 1 / 0.2 = 5 MWh/km³).
constexpr std::string_view svep_gas_case = R"({
 "options": {"output_format": "csv",
             "model_options": {"demand_fail_cost": 1000,
                               "scale_objective": 1000,
                               "elastic_cost_model": "energy"}},
 "simulation": {
  "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1},
                  {"uid": 3, "duration": 1}, {"uid": 4, "duration": 1},
                  {"uid": 5, "duration": 1}, {"uid": 6, "duration": 1},
                  {"uid": 7, "duration": 1}, {"uid": 8, "duration": 1}],
  "stage_array": [{"uid": 1, "first_block": 0, "count_block": 4},
                  {"uid": 2, "first_block": 4, "count_block": 4}],
  "phase_array": [{"uid": 1, "first_stage": 0, "count_stage": 1},
                  {"uid": 2, "first_stage": 1, "count_stage": 1}],
  "scenario_array": [{"uid": 1}]},
 "system": {
  "name": "svep_linepack", "bus_array": [{"uid": 1, "name": "B"}],
  "generator_array": [
   {"uid": 1, "name": "G_T", "bus": "B", "pmax": 600, "capacity": 600,
    "gcost": 0},
   {"uid": 2, "name": "DIESEL", "bus": "B", "pmax": 2000,
    "capacity": 2000, "gcost": 220}],
  "demand_array": [{"uid": 1, "name": "D", "bus": "B", "lmax": 500}],
  "gas_node_array": [
   {"uid": 1, "name": "S", "pmin": 30, "pmax": 60, "p_init": 55},
   {"uid": 2, "name": "T", "pmin": 35, "pmax": 60, "p_init": 40}],
  "gas_supply_array": [{"uid": 1, "name": "SUPPLY", "gas_node": "S",
                        "fmax": 1000, "cost": 300}],
  "gas_demand_array": [{"uid": 1, "name": "CITY", "gas_node": "T",
                        "load": 40, "fail_cost": 3000}],
  "gas_pipe_array": [{"uid": 1, "name": "S_T", "gas_node_a": "S",
                      "gas_node_b": "T", "length": 80, "diameter": 406,
                      "fmax": 300, "segments": 8, "linepack": true}],
  "gas_turbine_array": [{"uid": 1, "name": "G_T_gas", "generator": "G_T",
                         "gas_node": "T", "heat_rate": 0.2}]}
})";

// clang-format on

}  // namespace

// ─── 1. Validation fill ────────────────────────────────────────────────────

TEST_CASE("energy_equivalent_factor - GasPipe line pack")  // NOLINT
{
  auto sys = daw::json::from_json<System>(R"({
    "name": "gas",
    "gas_pipe_array": [
      {"uid": 1, "name": "pack", "gas_node_a": 1, "gas_node_b": 2,
       "linepack": true},
      {"uid": 2, "name": "no_pack", "gas_node_a": 1, "gas_node_b": 2},
      {"uid": 3, "name": "explicit", "gas_node_a": 1, "gas_node_b": 2,
       "linepack": true, "energy_equivalent_factor": 7.5}
    ],
    "gas_turbine_array": [
      {"uid": 1, "name": "gt1", "generator": 1, "gas_node": 2,
       "heat_rate": 0.2},
      {"uid": 2, "name": "gt2", "generator": 2, "gas_node": 2,
       "heat_rate": 0.25}
    ]
  })");
  const auto summary = fill_energy_equivalent_factors(sys);
  // mean(1 / 0.2, 1 / 0.25) = mean(5, 4) MWh/km³.
  CHECK(sys.gas_pipe_array[0].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(4.5));
  // No line pack: no state, nothing filled.
  CHECK_FALSE(sys.gas_pipe_array[1].energy_equivalent_factor.has_value());
  CHECK(sys.gas_pipe_array[2].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(7.5));
  CHECK(summary.filled == 1);
  CHECK(summary.explicit_set == 1);
  CHECK(summary.fallback == 0);
}

TEST_CASE("energy_equivalent_factor - GasPipe without gas turbines")  // NOLINT
{
  auto sys = daw::json::from_json<System>(R"({
    "name": "gas",
    "gas_pipe_array": [
      {"uid": 1, "name": "lonely_pack", "gas_node_a": 1, "gas_node_b": 2,
       "linepack": true}
    ]
  })");
  const auto summary = fill_energy_equivalent_factors(sys);
  // Fallback 1 with a warning naming the pipe.
  CHECK(sys.gas_pipe_array[0].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(1.0));
  REQUIRE(summary.warnings.size() == 1);
  CHECK(summary.warnings[0].find("lonely_pack") != std::string::npos);
}

TEST_CASE(
    "energy_equivalent_factor - VolumeRight from its reservoir")  // NOLINT
{
  // j1 (r1) --ww1[t1 pf 2]--> j2 --ww2[t2 pf 3]--> sink: chain 5
  // MW/(m³/s).  j3 (r_dry) drains with no plant: chain 0.
  auto sys = daw::json::from_json<System>(R"({
    "name": "rights",
    "junction_array": [{"uid": 1, "name": "j1"}, {"uid": 2, "name": "j2"},
                       {"uid": 3, "name": "j3"}],
    "waterway_array": [
      {"uid": 1, "name": "ww1", "junction_a": 1, "junction_b": 2},
      {"uid": 2, "name": "ww2", "junction_a": 2},
      {"uid": 3, "name": "ww3", "junction_a": 3}
    ],
    "turbine_array": [
      {"uid": 1, "name": "t1", "waterway": 1, "generator": 1,
       "production_factor": 2.0},
      {"uid": 2, "name": "t2", "waterway": 2, "generator": 2,
       "production_factor": 3.0}
    ],
    "reservoir_array": [
      {"uid": 1, "name": "r1", "junction": 1},
      {"uid": 2, "name": "r_dry", "junction": 3}
    ],
    "volume_right_array": [
      {"uid": 1, "name": "irr", "reservoir": "r1"},
      {"uid": 2, "name": "irr_fcr", "reservoir": 1,
       "flow_conversion_rate": 0.5},
      {"uid": 3, "name": "child", "right_reservoir": "irr_fcr"},
      {"uid": 4, "name": "ledger"},
      {"uid": 5, "name": "dry", "reservoir": "r_dry"},
      {"uid": 6, "name": "explicit", "reservoir": 1,
       "energy_equivalent_factor": 9.0},
      {"uid": 7, "name": "loop_a", "right_reservoir": "loop_b"},
      {"uid": 8, "name": "loop_b", "right_reservoir": "loop_a"}
    ]
  })");
  const auto summary = fill_energy_equivalent_factors(sys);
  const auto& vr = sys.volume_right_array;
  // Chain 5 MW/(m³/s) over the default 0.0036 hm³/(m³/s·h).
  CHECK(vr[0].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(5.0 / 0.0036));
  // The right's own flow_conversion_rate.
  CHECK(vr[1].energy_equivalent_factor.value_or(-1.0) == doctest::Approx(10.0));
  // A child right takes its parent's source reservoir, over its own
  // (default) flow_conversion_rate.
  CHECK(vr[2].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(5.0 / 0.0036));
  // Pure ledger, dry reservoir, cyclic chain: no energy conversion.
  CHECK_FALSE(vr[3].energy_equivalent_factor.has_value());
  CHECK_FALSE(vr[4].energy_equivalent_factor.has_value());
  CHECK_FALSE(vr[6].energy_equivalent_factor.has_value());
  CHECK_FALSE(vr[7].energy_equivalent_factor.has_value());
  CHECK(vr[5].energy_equivalent_factor.value_or(-1.0) == doctest::Approx(9.0));

  // Idempotent: a second pass fills nothing new.
  const auto second = fill_energy_equivalent_factors(sys);
  CHECK(second.filled == 0);
  CHECK(sys.volume_right_array[0].energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(5.0 / 0.0036));
  CHECK(summary.exempt >= 4);
}

// ─── 2. SDDP: the links carry VOLL × factor ────────────────────────────────

TEST_CASE(  // NOLINT
    "SDDP link - GasPipe line pack priced at VOLL x 1/heat_rate")
{
  Planning planning;
  planning.merge(parse_planning_json(svep_gas_case));
  PlanningLP plp(std::move(planning));
  CHECK(plp.planning()
            .system.gas_pipe_array.front()
            .energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(5.0));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 1;
  opts.apertures = std::vector<Uid> {};
  opts.cut_sharing = CutSharingMode::none;
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  std::ignore = sddp.solve();

  const auto* link = svep_find_link(sddp, GasPipe::class_name);
  REQUIRE(link != nullptr);
  svep_check_link(plp, *link, 5.0);
}

TEST_CASE(  // NOLINT
    "SDDP link - VolumeRight priced at VOLL x source reservoir chain")
{
  auto planning = make_forced_infeasibility_planning();
  planning.options.model_options.elastic_cost_model = Name {"energy"};
  // Pure accounting right on rsv1 (no extraction): its state is the
  // accumulated volume.  Chain of rsv1 = pf 1 MW/(m³/s); the right's
  // flow_conversion_rate 0.5 → factor 2 MWh per right unit.
  planning.system.volume_right_array.push_back(VolumeRight {
      .uid = Uid {1},
      .name = "vr1",
      .reservoir = Uid {1},
      .emax = 100.0,
      .eini = 10.0,
      .fmax = 0.0,
      .flow_conversion_rate = 0.5,
  });
  PlanningLP plp(std::move(planning));
  CHECK(plp.planning()
            .system.volume_right_array.front()
            .energy_equivalent_factor.value_or(-1.0)
        == doctest::Approx(2.0));

  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 1;
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  std::ignore = sddp.solve();

  const auto* link = svep_find_link(sddp, VolumeRight::class_name);
  REQUIRE(link != nullptr);
  svep_check_link(plp, *link, 2.0);

  // The reservoir keeps its own chain factor (pf 1 / fcr 1).
  const auto* rlink = svep_find_link(sddp, Reservoir::class_name);
  REQUIRE(rlink != nullptr);
  svep_check_link(plp, *rlink, 1.0);
}

// ─── 3. Energy model: each state at its own factor ─────────────────────────

namespace
{

/// Forced-infeasibility hydro case plus a pure accounting VolumeRight on
/// rsv1 (factor 2 MWh/unit) next to the reservoir (factor 1 MWh/hm³);
/// @p cost_model unset = the default `elastic_cost_model`.
[[nodiscard]] std::pair<double, double> svep_default_prices(
    std::optional<std::string_view> cost_model)
{
  auto planning = make_forced_infeasibility_planning();
  if (cost_model) {
    planning.options.model_options.elastic_cost_model = Name {*cost_model};
  }
  planning.system.volume_right_array.push_back(VolumeRight {
      .uid = Uid {1},
      .name = "vr1",
      .reservoir = Uid {1},
      .emax = 100.0,
      .eini = 10.0,
      .fmax = 0.0,
      .flow_conversion_rate = 0.5,
  });
  PlanningLP plp(std::move(planning));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 1;
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  std::ignore = sddp.solve();

  const auto* vlink = svep_find_link(sddp, VolumeRight::class_name);
  const auto* rlink = svep_find_link(sddp, Reservoir::class_name);
  REQUIRE(vlink != nullptr);
  REQUIRE(rlink != nullptr);
  // Both states share the phase's uniform-price base b (the mean energy
  // weight of its links), as in the SDDP clones: priced one by one, each
  // lone link would take its own factor as b.
  const std::vector<StateVarLink> phase_links {
      *vlink,
      *rlink,
  };
  const double base = mean_value_energy_weight(phase_links);
  return {
      svep_raw_slack_cost(*vlink, 1.0, 1.0, base),
      svep_raw_slack_cost(*rlink, 1.0, 1.0, base),
  };
}

}  // namespace

TEST_CASE(  // NOLINT
    "elastic_cost_model energy - states with different factors differ")
{
  // The opt-in `energy` model prices each slack at VOLL x its own
  // factor, so the right (f = 2) costs twice the reservoir (f = 1) per
  // physical unit.
  const auto [right, reservoir] = svep_default_prices("energy");
  CHECK(right > 0.0);
  CHECK(reservoir > 0.0);
  CHECK(right != doctest::Approx(reservoir));
  CHECK(right == doctest::Approx(2.0 * reservoir));

  // `penalty` (the default): one uniform price on both states.
  const auto [p_right, p_reservoir] = svep_default_prices("penalty");
  CHECK(p_right == doctest::Approx(p_reservoir));
  const auto [d_right, d_reservoir] = svep_default_prices(std::nullopt);
  CHECK(d_right == doctest::Approx(d_reservoir));
  CHECK(d_right == doctest::Approx(p_right));
}

// ─── 4. Installed capacity: its own investment cost ────────────────────────

namespace
{

/// The phase-0 state @p col_name of element @p uid of @p class_name.
[[nodiscard]] const StateVariable* svep_state(const PlanningLP& plp,
                                              const LPClassName& class_name,
                                              Uid uid,
                                              std::string_view col_name)
{
  for (const auto& [key, svar] :
       plp.simulation().state_variables(first_scene_index(), PhaseIndex {0}))
  {
    if (key.uid == uid && key.col_name == col_name
        && key.class_name == class_name)
    {
      return &svar;
    }
  }
  return nullptr;
}

/// The 5-phase expansion case with the demand moved to a second bus fed
/// only by an expandable line (capacity 0, 40 MW × 5 modules,
/// 300 $/MW-year).
[[nodiscard]] Planning svep_line_expansion_planning()
{
  auto planning = make_5phase_expansion_planning();
  planning.options.model_options.use_single_bus = OptBool {false};
  planning.options.model_options.use_kirchhoff = OptBool {false};
  planning.system.bus_array.push_back(Bus {
      .uid = Uid {2},
      .name = "bus2",
  });
  planning.system.demand_array.front().bus = Uid {2};
  planning.system.line_array.push_back(Line {
      .uid = Uid {1},
      .name = "l12",
      .bus_a = Uid {1},
      .bus_b = Uid {2},
      .tmax_ba = 1000.0,
      .tmax_ab = 1000.0,
      .capacity = 0.0,
      .expcap = 40.0,
      .expmod = 5.0,
      .annual_capcost = 300.0,
  });
  return planning;
}

/// The `capainst` state of (@p class_name, @p uid) carries the
/// expansion cost of one MW exactly as the phase-0 LP books it, and
/// every SDDP elastic clone prices its slack at that money price (×
/// col_scale / scale_objective), never at VOLL × an energy factor.
void svep_check_capainst_cost(Planning planning,
                              const LPClassName& class_name,
                              Uid uid,
                              double annual_capcost)
{
  PlanningLP plp(std::move(planning));
  const auto* capainst =
      svep_state(plp, class_name, uid, CapacityObjectBase::CapainstName);
  const auto* capacost =
      svep_state(plp, class_name, uid, CapacityObjectBase::CapacostName);
  REQUIRE(capainst != nullptr);
  REQUIRE(capacost != nullptr);

  // Booked by the LP: capacost row coefficient of one built MW
  // (annual / 8760) × capacost objective coefficient (probability ×
  // discount × stage duration).
  const auto& sim = plp.simulation();
  const auto& stage = sim.phases()[PhaseIndex {0}].stages().front();
  const double prob = sim.scenarios().front().probability_factor();
  const double expected = annual_capcost / hours_per_year * prob
      * stage.discount_factor() * stage.duration();
  CHECK(stage.duration() == doctest::Approx(24.0));

  const auto& li = plp.systems().front().front().linear_interface();
  const double scale_obj = plp.options().scale_objective();
  const double capacost_obj = li.get_obj_coeff()[capacost->col()] * scale_obj
      / li.get_col_scale(capacost->col());
  CHECK(capacost_obj
        == doctest::Approx(prob * stage.discount_factor() * stage.duration()));

  CHECK(capainst->elastic_relax());
  CHECK(capainst->energy_equivalent_factor() == doctest::Approx(0.0));
  CHECK(capainst->elastic_unit_cost() == doctest::Approx(expected));
  CHECK(capainst->elastic_unit_cost()
        == doctest::Approx(capacost_obj * annual_capcost / hours_per_year));

  // The outgoing SDDP link: a direct money price, not VOLL × factor.
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 1;
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  std::ignore = sddp.solve();
  // The SDDP run re-registers the state variables (low-memory rebuild of
  // the phase LPs): the links point at the new entries, so look the
  // state up again.
  const auto* capainst_sddp =
      svep_state(plp, class_name, uid, CapacityObjectBase::CapainstName);
  REQUIRE(capainst_sddp != nullptr);
  const StateVarLink* link = nullptr;
  for (const auto& l :
       sddp.phase_states(first_scene_index())[PhaseIndex {0}].outgoing_links)
  {
    if (l.state_var == capainst_sddp) {
      link = &l;
    }
  }
  REQUIRE(link != nullptr);
  CHECK(link->direct_price);
  CHECK(link->value_cost == doctest::Approx(expected));
  CHECK(link->value_cost_ref > 0.0);
  const double voll_price = link->value_cost_ref;  // VOLL × cf per MWh
  CHECK(link->value_cost != doctest::Approx(voll_price));

  for (const double so : {1.0, 1000.0}) {
    for (const double s : {1.0, 10.0}) {
      CAPTURE(so);
      CAPTURE(s);
      CHECK(svep_raw_slack_cost(*link, s, so)
            == doctest::Approx(expected * s / so));
    }
  }
}

}  // namespace

TEST_CASE("capainst elastic price - generator investment cost")  // NOLINT
{
  // expandable_gen: 500 $/MW-year.
  svep_check_capainst_cost(
      make_5phase_expansion_planning(), Generator::class_name, Uid {1}, 500.0);
}

TEST_CASE("capainst elastic price - line investment cost")  // NOLINT
{
  svep_check_capainst_cost(
      svep_line_expansion_planning(), Line::class_name, Uid {1}, 300.0);
}

TEST_CASE("capainst elastic price - non-expandable capacity")  // NOLINT
{
  SUBCASE("fixed capacity registers no capainst state")
  {
    PlanningLP plp(make_5phase_expansion_planning());
    // backup_gen (uid 2): capacity 200, no expansion.
    CHECK(svep_state(plp,
                     Generator::class_name,
                     Uid {2},
                     CapacityObjectBase::CapainstName)
          == nullptr);
  }
  SUBCASE("expansion without investment cost is not relaxed")
  {
    auto planning = make_5phase_expansion_planning();
    planning.system.generator_array.front().annual_capcost = {};
    PlanningLP plp(std::move(planning));
    const auto* capainst = svep_state(
        plp, Generator::class_name, Uid {1}, CapacityObjectBase::CapainstName);
    REQUIRE(capainst != nullptr);
    CHECK_FALSE(capainst->elastic_relax());
    CHECK(capainst->elastic_unit_cost() == doctest::Approx(0.0));
  }
}

TEST_CASE("capacost state is never relaxed by the elastic clone")  // NOLINT
{
  PlanningLP plp(make_5phase_expansion_planning());
  const auto* capacost = svep_state(
      plp, Generator::class_name, Uid {1}, CapacityObjectBase::CapacostName);
  REQUIRE(capacost != nullptr);
  CHECK(capacost->energy_equivalent_factor() == doctest::Approx(0.0));
  CHECK(capacost->elastic_unit_cost() == doctest::Approx(0.0));
  CHECK_FALSE(capacost->elastic_relax());
}

// ─── 5. Non-relaxable states get no slack in the elastic clone ─────────────

TEST_CASE(  // NOLINT
    "elastic clone - a state with elastic_relax false gets no slack")
{
  // Two states, trial 10 each, row x0 + x1 ≥ 50: the clone must lift
  // by 30.  State 1 is registered non-relaxable (as attr_prev,
  // DecisionVariable, AR inflow lag, EmissionZone, AllowancePool and
  // capacost are): it stays fixed, only state 0 gets slacks.
  constexpr double trial = 10.0;
  LinearProblem lp;
  const auto c0 = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 100.0,
  });
  const auto c1 = lp.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 100.0,
  });
  SparseRow row;
  row[c0] = 1.0;
  row[c1] = 1.0;
  row.lowb = 50.0;
  row.uppb = LinearProblem::DblMax;
  std::ignore = lp.add_row(std::move(row));
  LpMatrixOptions mopts;
  mopts.equilibration_method = LpEquilibrationMethod::none;
  LinearInterface li;
  li.load_flat(lp.flatten(mopts));
  li.save_base_numrows();
  REQUIRE(li.initial_solve().has_value());
  for (const auto& c : {c0, c1}) {
    li.set_col_low(c, trial);
    li.set_col_upp(c, trial);
  }
  const auto base_cols = li.get_numcols();

  const StateVariable::LPKey key {
      .scene_index = first_scene_index(),
      .phase_index = PhaseIndex {0},
  };
  StateVariable relaxable {
      key, ColIndex {100}, 1.0, LpContext {}, 1.0, /*elastic_relax=*/true};
  StateVariable fixed {
      key, ColIndex {101}, 1.0, LpContext {}, 0.0, /*elastic_relax=*/false};
  relaxable.set_col_sol(trial);
  fixed.set_col_sol(trial);
  const std::vector<StateVarLink> links {
      StateVarLink {
          .source_col = ColIndex {100},
          .dependent_col = c0,
          .target_phase_index = PhaseIndex {1},
          .trial_value = trial,
          .source_low = 0.0,
          .source_upp = 100.0,
          .var_scale = 1.0,
          .value_cost = 1000.0,
          .value_cost_ref = 1000.0,
          .state_var = &relaxable,
      },
      StateVarLink {
          .source_col = ColIndex {101},
          .dependent_col = c1,
          .target_phase_index = PhaseIndex {1},
          .trial_value = trial,
          .source_low = 0.0,
          .source_upp = 100.0,
          .var_scale = 1.0,
          .value_cost = 0.0,
          .value_cost_ref = 1000.0,
          .state_var = &fixed,
      },
  };
  auto r_opt = elastic_value_solve(li, links, 1.0, SolverOptions {});
  auto& r = test_support::require_value(r_opt);
  REQUIRE(r.solved);
  REQUIRE(r.link_infos.size() == 2);
  CHECK(r.link_infos[0].relaxed);
  CHECK_FALSE(r.link_infos[1].relaxed);
  // Only the relaxable state's two slacks were added.
  CHECK(r.clone.get_numcols() == base_cols + 2);
  // The non-relaxed state stays at its trial; the other is lifted.
  const auto sol = r.clone.get_col_sol();
  CHECK(sol[c1] == doctest::Approx(trial));
  CHECK(sol[c0] == doctest::Approx(40.0));
}
