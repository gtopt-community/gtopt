// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_emission_objective.cpp
 * @brief     Emissions objective with tCO2-eq slacks
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Under `objective_mode = "emissions"` the converters stamp every
 * non-emission cost in tCO2-eq (unserved demand 4.286 tCO2-eq/MWh) and
 * the zone `price` carries the carbon price.  The objective is
 * `(1 / price_ref) · [Σ_z price_z · E_z + price_ref · S]`: tonnes of
 * the reference zone, so dispatch and duals do not depend on the
 * carbon price, and a tonne of emissions is never cheaper than a tonne
 * of slack-equivalent.
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/bus_lp.hpp>
#include <gtopt/emission_zone_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

namespace
{

// clang-format off

/// One 1 h block, 50 MW load with unserved energy at 4.286 tCO2-eq/MWh,
/// a coal unit (1 tCO2/MWh, gcost ignored in the emissions objective)
/// and a gas unit in a second zone (0.4 tCO2/MWh) capped at 20 MW.
/// ZONES / OPTS are substituted.
constexpr std::string_view objective_case = R"({
  "options": {"output_format": "csv",
              "model_options": {"use_single_bus": true,
                                "objective_mode": "emissions",
                                "scale_objective": 1OPTS}},
  "simulation": {
    "annual_discount_rate": 0.0,
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]},
  "system": {
    "name": "emission_objective",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": 50,
                      "fcost": 4.286}],
    "generator_array": [
      {"uid": 1, "name": "coal", "bus": "b1", "gcost": 40,
       "pmax": 100, "capacity": 100},
      {"uid": 2, "name": "gas", "bus": "b1", "gcost": 70,
       "pmax": 20, "capacity": 20}],
    "emission_array": [{"uid": 1, "name": "co2"}],
    "emission_zone_array": [ZONES],
    "emission_source_array": [
      {"uid": 1, "name": "coal_co2", "generator": "coal", "zone": "home",
       "emission": "co2", "rate": 1.0},
      {"uid": 2, "name": "gas_co2", "generator": "gas", "zone": "ZGAS",
       "emission": "co2", "rate": 0.4}]}
})";

// clang-format on

std::string objective_json(std::string_view zones,
                           std::string_view gas_zone,
                           std::string_view opts)
{
  std::string s {objective_case};
  s.replace(s.find("OPTS"), 4, opts);
  s.replace(s.find("ZONES"), 5, zones);
  s.replace(s.find("ZGAS"), 4, gas_zone);
  return s;
}

Planning objective_planning(std::string_view zones,
                            std::string_view gas_zone = "home",
                            std::string_view opts = "")
{
  Planning base;
  base.merge(parse_planning_json(objective_json(zones, gas_zone, opts)));
  return base;
}

struct Solved
{
  double obj {0.0};
  double unserved {0.0};
  double coal {0.0};
  double gas {0.0};
};

Solved solve(std::string_view zones,
             std::string_view gas_zone = "home",
             std::string_view opts = "")
{
  PlanningLP plp(objective_planning(zones, gas_zone, opts));
  const auto res = plp.resolve();
  REQUIRE(res.has_value());
  REQUIRE(*res == 1);
  auto& sys = plp.systems().front().front();
  auto&& li = sys.linear_interface();
  const auto sol = li.get_col_sol();
  const auto& scen = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto block = stage.blocks().front().uid();
  Solved out;
  out.obj = li.get_obj_value();
  const auto& gens = sys.elements<GeneratorLP>();
  out.coal = sol[gens[0].generation_cols_at(scen, stage).at(block)];
  out.gas = sol[gens[1].generation_cols_at(scen, stage).at(block)];
  out.unserved = 50.0 - out.coal - out.gas;
  return out;
}

std::string one_zone(double price)
{
  return std::format(
      R"({{"uid": 1, "name": "home", "emission": "co2", "price": {}}})", price);
}

}  // namespace

TEST_CASE(  // NOLINT
    "emissions objective: tCO2-eq slacks compete with emissions tonne for "
    "tonne")
{
  // Serving 50 MWh: gas 20 MW (8 t) + coal 30 MW (30 t) = 38 t, against
  // 4.286 · 50 = 214.3 t-eq for shedding.  Under the earlier objective
  // the coal tonne cost price (35) while unserved energy cost 4.286, so
  // the LP shed load.
  const auto r = solve(one_zone(35.0));
  CHECK(r.unserved == doctest::Approx(0.0).epsilon(1e-9));
  CHECK(r.gas == doctest::Approx(20.0));
  CHECK(r.obj == doctest::Approx(38.0).epsilon(1e-9));
}

TEST_CASE("emissions objective is invariant to the carbon price")  // NOLINT
{
  for (const double price : {1.0, 35.0, 50.0, 100.0}) {
    CAPTURE(price);
    const auto r = solve(one_zone(price));
    CHECK(r.obj == doctest::Approx(38.0).epsilon(1e-9));
    CHECK(r.coal == doctest::Approx(30.0));
  }
}

TEST_CASE(  // NOLINT
    "emissions objective: emission_slack_zone=none keeps the absolute price")
{
  // Legacy objective: coal costs 35 per tonne, shedding 4.286 per MWh,
  // gas 0.4 · 35 = 14 per MWh — the gas unit runs, the rest is shed.
  const auto r =
      solve(one_zone(35.0), "home", R"(, "emission_slack_zone": "none")");
  CHECK(r.coal == doctest::Approx(0.0).epsilon(1e-9));
  CHECK(r.gas == doctest::Approx(0.0).epsilon(1e-9));
  CHECK(r.unserved == doctest::Approx(50.0));
  CHECK(r.obj == doctest::Approx(4.286 * 50.0).epsilon(1e-9));
}

TEST_CASE(  // NOLINT
    "emissions objective: zone weights are relative to the reference zone")
{
  // Gas in a second zone priced 4× the home zone: its tonne weighs 4, so
  // gas costs 1.6 t-eq/MWh > coal 1.0 — the LP runs coal only.
  constexpr std::string_view zones =
      R"({"uid": 1, "name": "home", "emission": "co2", "price": 35},
         {"uid": 2, "name": "abroad", "emission": "co2", "price": 140})";
  const auto r = solve(zones, "abroad", R"(, "emission_slack_zone": "home")");
  CHECK(r.gas == doctest::Approx(0.0).epsilon(1e-9));
  CHECK(r.coal == doctest::Approx(50.0));
  CHECK(r.obj == doctest::Approx(50.0).epsilon(1e-9));

  // Referenced to the expensive zone, home tonnes weigh 1/4: same
  // dispatch, objective in tonnes of the "abroad" zone.
  const auto r2 =
      solve(zones, "abroad", R"(, "emission_slack_zone": "abroad")");
  CHECK(r2.coal == doctest::Approx(50.0));
  CHECK(r2.obj == doctest::Approx(12.5).epsilon(1e-9));
}

TEST_CASE("emission_slack_zone validation")  // NOLINT
{
  auto bad = objective_planning(
      one_zone(35.0), "home", R"(, "emission_slack_zone": "elsewhere")");
  const auto r = validate_planning(bad);
  CHECK(std::ranges::any_of(r.errors,
                            [](const auto& e)
                            { return e.contains("emission_slack_zone"); }));

  for (const std::string_view ok : {R"(, "emission_slack_zone": "none")",
                                    R"(, "emission_slack_zone": "home")"})
  {
    auto good = objective_planning(one_zone(35.0), "home", ok);
    const auto rg = validate_planning(good);
    CHECK_FALSE(std::ranges::any_of(
        rg.errors,
        [](const auto& e) { return e.contains("emission_slack_zone"); }));
  }
}

TEST_CASE("emission_objective_weight")  // NOLINT
{
  // Directly on the LP elements of a two-zone system.
  constexpr std::string_view zones =
      R"({"uid": 1, "name": "home", "emission": "co2", "price": 35},
         {"uid": 2, "name": "abroad", "emission": "co2", "price": 70},
         {"uid": 3, "name": "free", "emission": "co2"})";
  const auto weights = [&](std::string_view opts)
  {
    PlanningLP plp(objective_planning(zones, "abroad", opts));
    auto& sys = plp.systems().front().front();
    const auto stage = make_uid<Stage>(Uid {1});
    std::vector<double> w;
    for (const auto& z : sys.elements<EmissionZoneLP>()) {
      w.push_back(emission_objective_weight(sys.system_context(), z, stage));
    }
    return w;
  };
  const auto home = weights(R"(, "emission_slack_zone": "home")");
  REQUIRE(home.size() == 3);
  CHECK(home[0] == doctest::Approx(1.0));
  CHECK(home[1] == doctest::Approx(2.0));
  CHECK(home[2] == doctest::Approx(1.0));  // unpriced zone: one tonne

  const auto legacy = weights(R"(, "emission_slack_zone": "none")");
  CHECK(legacy[0] == doctest::Approx(35.0));
  CHECK(legacy[1] == doctest::Approx(70.0));
  CHECK(legacy[2] == doctest::Approx(1.0));

  // Several zones and no reference: absolute prices (and a warning).
  const auto unset = weights("");
  CHECK(unset[1] == doctest::Approx(70.0));
}

namespace
{

// clang-format off

/// Hydro-thermal pair (two 1 h blocks, 6 MW load, 4 m³/s inflow into an
/// 8-unit reservoir, thermal 5 $/MWh at 0.5 tCO2/MWh): the thermal unit is
/// marginal, so stored water is worth the thermal cost in the cost
/// objective and the thermal emission rate in the emissions objective.
constexpr std::string_view hydro_case = R"({
  "options": {"output_format": "csv",
              "model_options": {"use_single_bus": true,
                                "scale_objective": 1,
                                "demand_fail_cost": 1000MODE}},
  "simulation": {
    "annual_discount_rate": 0.0,
    "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]},
  "system": {
    "name": "hydro_emission_dual",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "junction_array": [{"uid": 1, "name": "j_top"},
                       {"uid": 2, "name": "j_bot", "drain": true}],
    "waterway_array": [
      {"uid": 1, "name": "ww_turb", "junction_a": 1, "junction_b": 2,
       "fmin": 0, "fmax": 100},
      {"uid": 2, "name": "ww_spill", "junction_a": 1, "junction_b": 2,
       "fmin": 0, "fmax": 10000}],
    "reservoir_array": [{"uid": 1, "name": "rsv", "junction": 1,
                         "capacity": 8, "emin": 0, "emax": 8, "eini": 0,
                         "flow_conversion_rate": 3.6}],
    "flow_array": [{"uid": 1, "name": "rain", "direction": 1, "junction": 1,
                    "discharge": 4}],
    "generator_array": [
      {"uid": 1, "name": "g_hydro", "bus": 1, "gcost": 0, "capacity": 100},
      {"uid": 2, "name": "g_thermal", "bus": 1, "gcost": 5,
       "capacity": 100}],
    "turbine_array": [{"uid": 1, "name": "t", "waterway": 1, "generator": 1,
                       "production_factor": 1}],
    "demand_array": [{"uid": 1, "name": "d", "bus": 1, "capacity": 6}],
    "emission_array": [{"uid": 1, "name": "co2"}],
    "emission_zone_array": [{"uid": 1, "name": "z", "emission": "co2"}],
    "emission_source_array": [{"uid": 1, "name": "thermal_co2",
                               "generator": "g_thermal", "zone": "z",
                               "emission": "co2", "rate": 0.5}]}
})";

// clang-format on

struct HydroSolved
{
  Index cols {0};
  Index rows {0};
  double obj {0.0};
  double water_value {0.0};  ///< |dual| of the last-block energy row
};

HydroSolved solve_hydro(std::string_view mode)
{
  std::string s {hydro_case};
  s.replace(s.find("MODE"), 4, mode);
  Planning base;
  base.merge(parse_planning_json(s));
  PlanningLP plp(std::move(base));
  const auto res = plp.resolve();
  REQUIRE(res.has_value());
  REQUIRE(*res == 1);
  auto& sys = plp.systems().front().front();
  auto&& li = sys.linear_interface();
  const auto& scen = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto& rsv = sys.elements<ReservoirLP>().front();
  const auto row =
      rsv.energy_rows_at(scen, stage).at(stage.blocks().back().uid());
  return {
      .cols = li.get_numcols(),
      .rows = li.get_numrows(),
      .obj = li.get_obj_value(),
      .water_value = std::abs(li.get_row_dual()[row]),
  };
}

}  // namespace

TEST_CASE(  // NOLINT
    "emissions objective: the water value becomes the carbon value of water")
{
  const auto cost = solve_hydro("");
  const auto emis = solve_hydro(R"(, "objective_mode": "emissions")");
  // Same LP shape: only objective coefficients change.
  CHECK(emis.cols == cost.cols);
  CHECK(emis.rows == cost.rows);
  REQUIRE(cost.water_value > 0.0);
  // Thermal marginal in both: 5 $/MWh vs 0.5 tCO2/MWh per stored unit.
  CHECK(emis.water_value / cost.water_value
        == doctest::Approx(0.5 / 5.0).epsilon(1e-6));
  // 12 MWh load, 8 MWh of water: 4 MWh thermal = 20 $ = 2 tCO2.
  CHECK(cost.obj == doctest::Approx(20.0).epsilon(1e-9));
  CHECK(emis.obj == doctest::Approx(2.0).epsilon(1e-9));
}

namespace
{

// clang-format off

/// Surplus renewables: 80 MW of solar bid at -10 $/MWh (a production
/// subsidy) against a 50 MW load, and a coal unit (1 tCO2/MWh).  The
/// solar unit is curtailed at the margin, so the cost-mode LMP is
/// negative.  MODE is substituted.
constexpr std::string_view surplus_case = R"({
  "options": {"output_format": "csv",
              "model_options": {"use_single_bus": true,
                                "objective_mode": "MODE",
                                "scale_objective": 1}},
  "simulation": {
    "annual_discount_rate": 0.0,
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]},
  "system": {
    "name": "emission_negative_lmp",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": 50,
                      "fcost": 4.286}],
    "generator_array": [
      {"uid": 1, "name": "solar", "bus": "b1", "gcost": -10,
       "pmax": 80, "capacity": 80},
      {"uid": 2, "name": "coal", "bus": "b1", "gcost": 40,
       "pmax": 100, "capacity": 100}],
    "emission_array": [{"uid": 1, "name": "co2"}],
    "emission_zone_array": [
      {"uid": 1, "name": "home", "emission": "co2", "price": 35}],
    "emission_source_array": [
      {"uid": 1, "name": "coal_co2", "generator": "coal", "zone": "home",
       "emission": "co2", "rate": 1.0}]}
})";

// clang-format on

struct SurplusSolved
{
  double lmp {0.0};
  double coal {0.0};
  double obj {0.0};
};

SurplusSolved solve_surplus(std::string_view mode)
{
  std::string s {surplus_case};
  s.replace(s.find("MODE"), 4, mode);
  Planning base;
  base.merge(parse_planning_json(s));
  PlanningLP plp(std::move(base));
  const auto res = plp.resolve();
  REQUIRE(res.has_value());
  REQUIRE(*res == 1);
  auto& sys = plp.systems().front().front();
  auto&& li = sys.linear_interface();
  const auto sol = li.get_col_sol();
  const auto dual = li.get_row_dual();
  const auto& scen = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto block = stage.blocks().front().uid();
  const auto& bus = sys.elements<BusLP>().front();
  const auto& coal = sys.elements<GeneratorLP>()[1];
  return {
      .lmp = dual[bus.balance_rows_at(scen, stage).at(block)],
      .coal = sol[coal.generation_cols_at(scen, stage).at(block)],
      .obj = li.get_obj_value(),
  };
}

}  // namespace

TEST_CASE(  // NOLINT
    "emissions objective: the bus dual of a surplus-renewable "
    "(negative-LMP) cell is 0 tCO2/MWh")
{
  // Cost mode: the curtailed solar unit sets a negative price.
  const auto cost = solve_surplus("cost");
  CHECK(cost.lmp == doctest::Approx(-10.0).epsilon(1e-6));
  CHECK(cost.coal == doctest::Approx(0.0));

  // Emissions mode: the curtailed renewable is still at the margin, so
  // the LP's marginal emission factor of the bus is 0 tCO2/MWh (an LP
  // property; the post-processing rule for cost-mode negative LMPs is an
  // option of gtopt_marginal_units, default walk_up).
  const auto emis = solve_surplus("emissions");
  CHECK(emis.lmp == doctest::Approx(0.0));
  CHECK(emis.coal == doctest::Approx(0.0));
  CHECK(emis.obj == doctest::Approx(0.0));
}
