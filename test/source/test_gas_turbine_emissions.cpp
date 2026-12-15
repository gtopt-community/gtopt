// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_gas_turbine_emissions.cpp
 * @brief     Gas turbines fed from a GasNode emit without a Fuel
 * @date      Fri Dec 11 2026
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One bus, demand 100 MW for 1 h, turbine `G_T` (heat_rate 0.2 km³/MWh,
 * no Fuel, no emission data) fed from node `T` (free supply).  The gas
 * carrier factor is GasNode.combustion_co2_factor (default 2.113
 * tCO2/km³ = 56.1 tCO2/TJ × 37.67 GJ/km³, LHV), so the turbine emits
 * 0.2 × 2.113 = 0.4226 tCO2/MWh.
 */
#include <algorithm>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gas_node.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/lng_terminal.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/system.hpp>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

namespace
{

constexpr double hr = 0.2;  // km³/MWh

/// @p node_extra goes into node T, @p gen_extra into generator G_T,
/// @p sys_extra at the end of the system (zones, fuels, sources).
std::string gas_json(std::string_view node_extra = "",
                     std::string_view gen_extra = "",
                     std::string_view sys_extra = "",
                     std::string_view hr_json = "0.2")
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{"use_single_bus": true, "demand_fail_cost": 1.0e4,
                      "scale_objective": 1.0}}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1}}]
  }},
  "system": {{
    "name": "gas_turbine_emissions",
    "bus_array": [{{"uid": 1, "name": "B"}}],
    "demand_array": [{{"uid": 1, "name": "D", "bus": "B", "lmax": 100}}],
    "generator_array": [
      {{"uid": 1, "name": "G_T", "bus": "B", "pmax": 200, "capacity": 200,
        "gcost": 0{}}}
    ],
    "gas_node_array": [{{"uid": 1, "name": "T", "pmin": 30, "pmax": 70{}}}],
    "gas_supply_array": [{{"uid": 1, "name": "S", "gas_node": "T",
                          "fmax": 1000, "cost": 0}}],
    "gas_turbine_array": [{{"uid": 1, "name": "G_T_gas", "generator": "G_T",
                           "gas_node": "T", "heat_rate": {}}}]{}
  }}
}})",
      gen_extra,
      node_extra,
      hr_json,
      sys_extra);
}

/// System after the emission expansions of PlanningLP, in order.
System expanded(const std::string& json)
{
  auto planning = parse_planning_json(json);
  auto sys = std::move(planning.system);
  sys.fold_legacy_fuel_emission_factors();
  sys.expand_fuel_emission_sources();
  sys.expand_emission_sources();
  sys.fold_legacy_emission_rate();
  sys.expand_lng_plant_emission_sources();
  sys.expand_gas_turbine_emission_sources();
  return sys;
}

double scalar_rate(const OptTRealFieldSched& f)
{
  if (!f.has_value()) {
    return -1.0;
  }
  const auto* r = std::get_if<Real>(&*f);
  return r != nullptr ? *r : -2.0;
}

constexpr std::string_view priced_zone = R"(,
    "emission_array": [{"uid": 1, "name": "co2"}],
    "emission_zone_array": [{"uid": 1, "name": "z",
      "emissions": [{"emission": "co2", "weight": 1.0}], "price": 10}])";

}  // namespace

TEST_CASE("GasNode default combustion factor is the LNG one per km3")  // NOLINT
{
  // 56.1 tCO2/TJ × 37.67 GJ/km³ (LHV), and 0.6 km³ per m³_LNG.
  CHECK(GasNode::default_combustion_co2_factor
        == doctest::Approx(56.1 * 37.67 / 1000.0).epsilon(1e-3));
  CHECK(GasNode::default_combustion_co2_factor * 0.6
        == doctest::Approx(LngTerminal::default_combustion_co2_factor)
               .epsilon(1e-3));
}

TEST_CASE("GasTurbine without emission data gets one CO2 source")  // NOLINT
{
  SUBCASE("default factor, default zone")
  {
    const auto sys = expanded(gas_json());
    REQUIRE(sys.emission_source_array.size() == 1);
    const auto& es = sys.emission_source_array.front();
    CHECK(es.name.contains("via_gas"));
    CHECK(scalar_rate(es.rate)
          == doctest::Approx(hr * GasNode::default_combustion_co2_factor));
    CHECK(scalar_rate(es.rate) == doctest::Approx(0.4226));
  }

  SUBCASE("node factor override")
  {
    const auto sys = expanded(gas_json(R"(, "combustion_co2_factor": 2.0)"));
    REQUIRE(sys.emission_source_array.size() == 1);
    CHECK(scalar_rate(sys.emission_source_array.front().rate)
          == doctest::Approx(0.4));
  }

  SUBCASE("factor 0: no source")
  {
    const auto sys = expanded(gas_json(R"(, "combustion_co2_factor": 0)"));
    CHECK(sys.emission_source_array.empty());
  }

  SUBCASE("the generator's own emission_rate wins")
  {
    const auto sys = expanded(gas_json("", R"(, "emission_rate": 0.37)"));
    REQUIRE(sys.emission_source_array.size() == 1);
    CHECK(scalar_rate(sys.emission_source_array.front().rate)
          == doctest::Approx(0.37));
  }

  SUBCASE("a Fuel with emission factors wins")
  {
    const auto sys = expanded(gas_json("",
                                       R"(, "fuel": "ng", "heat_rate": 7.0)",
                                       R"(,
    "fuel_array": [{"uid": 1, "name": "ng", "heat_content": 1.0,
      "emission_factors": [{"emission": "co2", "combustion": 0.05}]}])"));
    for (const auto& es : sys.emission_source_array) {
      CHECK_FALSE(es.name.contains("via_gas"));
    }
  }

  SUBCASE("a scheduled heat rate is skipped")
  {
    const auto sys = expanded(gas_json("", "", "", "[[0.2]]"));
    CHECK(sys.emission_source_array.empty());
  }

  SUBCASE("idempotent")
  {
    auto sys = expanded(gas_json());
    sys.expand_gas_turbine_emission_sources();
    CHECK(sys.emission_source_array.size() == 1);
  }
}

TEST_CASE("GasTurbine CO2 is priced by a priced zone")  // NOLINT
{
  // 100 MWh × 0.4226 tCO2/MWh × 10 $/tCO2 = 422.6 $.
  PlanningLP planning_lp(parse_planning_json(gas_json("", "", priced_zone)));
  REQUIRE(planning_lp.resolve().has_value());
  auto& sys = planning_lp.systems().front().front();
  CHECK(sys.linear_interface().get_obj_value()
        == doctest::Approx(100.0 * hr * GasNode::default_combustion_co2_factor
                           * 10.0));
}

TEST_CASE("validate_planning - gas turbine emissions")  // NOLINT
{
  const auto has =
      [](const std::vector<std::string>& msgs, std::string_view needle)
  {
    return std::ranges::any_of(
        msgs, [needle](const std::string& m) { return m.contains(needle); });
  };

  SUBCASE("a negative node factor")
  {
    auto p = parse_planning_json(gas_json(R"(, "combustion_co2_factor": -1)"));
    CHECK(has(validate_planning(p).errors, "combustion_co2_factor: -1"));
  }

  SUBCASE("a priced Fuel on a gas turbine is charged twice")
  {
    auto p = parse_planning_json(gas_json());
    p.system.fuel_array = {
        {
            .uid = Uid {1},
            .name = "ng",
            .price = 8.0,
        },
    };
    p.system.generator_array.front().fuel = SingleId {Name {"ng"}};
    const auto r = validate_planning(p);
    CHECK(has(r.warnings, "would pay its fuel twice"));
    CHECK(has(r.warnings, "GasNode.combustion_co2_factor"));
  }

  SUBCASE("no Fuel: no warning")
  {
    auto p = parse_planning_json(gas_json());
    CHECK_FALSE(has(validate_planning(p).warnings, "fuel twice"));
  }
}
