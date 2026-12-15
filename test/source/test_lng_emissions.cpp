// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lng_emissions.cpp
 * @brief     Emissions of the LNG chain: tank-fed plants emit without a
 *            fuel price, the flare enters the emissions objective, and the
 *            tank value becomes the emission value of the stored LNG
 * @date      Fri Dec 11 2026
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Room case (two 10-h stages, demand 100 MW, tank 900 / 1 000 m³, a
 * 600 m³ cargo lands at the start of stage 2, so 500 m³ must leave the
 * tank in stage 1).  The tank plant `gas` (30 MW, VOM 3 $/MWh, no fuel
 * price) burns 1 m³_LNG/MWh; the `backup` (100 MW, 50 $/MWh) emits
 * nothing.  Emission factors (defaults):
 *
 *   plant combustion   1.268 tCO2/m³_LNG  (56.1 tCO2/TJ × 22.6 GJ/m³)
 *   flare              1.224 tCO2 + 0.0083 tCH4 = 1.47134 tCO2-eq/m³
 *
 * Hand-computed expectations.
 */
#include <algorithm>
#include <format>
#include <string>
#include <string_view>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/emission_source_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/lng_terminal.hpp>
#include <gtopt/lng_terminal_lp.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/reported_emission.hpp>
#include <gtopt/system.hpp>
#include <gtopt/system_lp.hpp>

using namespace gtopt;

namespace
{

constexpr double flare_co2e = LngTerminal::default_flare_co2_factor
    + (ch4_gwp100_fossil * LngTerminal::default_flare_ch4_factor);

/// Room-case planning JSON; @p objective_mode is "cost" or "emissions",
/// @p eini the stage-1 tank level, @p tank_extra goes into the terminal.
std::string room_json(std::string_view objective_mode,
                      double eini = 900.0,
                      std::string_view tank_extra = "",
                      std::string_view gen_extra = "")
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": true,
      "demand_fail_cost": 1.0e4,
      "scale_objective": 1.0,
      "objective_mode": "{}"
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 10}}, {{"uid": 2, "duration": 10}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}},
                    {{"uid": 2, "first_block": 1, "count_block": 1}}],
    "scenario_array": [{{"uid": 1}}]
  }},
  "system": {{
    "name": "lng_emissions",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": 1, "lmax": 100}}],
    "generator_array": [
      {{"uid": 1, "name": "gas", "bus": 1, "gcost": 3, "capacity": 30{}}},
      {{"uid": 2, "name": "backup", "bus": 1, "gcost": 50, "capacity": 100}}
    ],
    "lng_terminal_array": [{{
      "uid": 1, "name": "gnl", "emin": 0, "emax": 1000, "eini": {},
      "annual_standing_loss": 0, "use_state_variable": true,
      "delivery": [0, 600], "delivery_mode": "arrival",
      "surplus_mode": "flare",
      "generators": [{{"generator": 1, "heat_rate": 1.0}}]{}
    }}]
  }}
}})",
      objective_mode,
      gen_extra,
      eini,
      tank_extra);
}

struct LngEmissionsSolved
{
  double obj {0.0};
  double gas {0.0};  ///< stage-1 tank plant [MW]
  double flare {0.0};  ///< stage-1 flare [m³/h]
};

LngEmissionsSolved solve(const std::string& json)
{
  PlanningLP planning_lp(parse_planning_json(json));
  const auto status = planning_lp.resolve();
  REQUIRE(status.has_value());

  auto& sys = planning_lp.systems().front().front();
  auto& li = sys.linear_interface();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto buid = stage.blocks().front().uid();
  const auto sol = li.get_col_sol();

  LngEmissionsSolved r;
  r.obj = li.get_obj_value();
  const auto& tank = sys.elements<LngTerminalLP>().front();
  if (const auto* cols = tank.find_drain_cols(scenario, stage); cols != nullptr)
  {
    r.flare = sol[cols->at(buid)];
  }
  for (const auto& g : sys.elements<GeneratorLP>()) {
    if (g.object().name == "gas") {
      const auto& cols = g.lookup_generation_cols(scenario, stage);
      if (const auto it = cols.find(buid); it != cols.end()) {
        r.gas = sol[it->second];
      }
    }
  }
  return r;
}

/// System of the room case after the emission expansions of PlanningLP.
System expanded_system(const std::string& json)
{
  auto planning = parse_planning_json(json);
  auto sys = std::move(planning.system);
  sys.fold_legacy_fuel_emission_factors();
  sys.expand_fuel_emission_sources();
  sys.expand_emission_sources();
  sys.fold_legacy_emission_rate();
  sys.expand_lng_plant_emission_sources();
  return sys;
}

/// Sources of generator @p uid.
auto sources_of(const System& sys, Uid uid)
{
  std::vector<EmissionSource> out;
  for (const auto& es : sys.emission_source_array) {
    if (es.generator.has_value() && std::holds_alternative<Uid>(*es.generator)
        && std::get<Uid>(*es.generator) == uid)
    {
      out.push_back(es);
    }
  }
  return out;
}

double scalar_rate(const OptTRealFieldSched& f)
{
  if (!f.has_value()) {
    return -1.0;
  }
  const auto* r = std::get_if<Real>(&*f);
  return r != nullptr ? *r : -2.0;
}

}  // namespace

TEST_CASE("reported_emission_cost switches on the objective mode")  // NOLINT
{
  const ReportedEmission e {
      .co2 = 1.224,
      .ch4 = 0.0083,
  };
  CHECK(e.co2e() == doctest::Approx(1.224 + (29.8 * 0.0083)));
  CHECK(LngTerminal::flare_ch4_gwp == doctest::Approx(ch4_gwp100_fossil));

  PlanningOptions cost_opts;
  const PlanningOptionsLP cost_lp {cost_opts};
  CHECK(reported_emission_cost(cost_lp, 1.1, e) == doctest::Approx(1.1));

  PlanningOptions emis_opts;
  emis_opts.model_options.objective_mode = "emissions";
  const PlanningOptionsLP emis_lp {emis_opts};
  CHECK(reported_emission_cost(emis_lp, 1.1, e) == doctest::Approx(e.co2e()));
  // A money-only flow (fuel purchase, cargo release) costs no tCO2-eq.
  CHECK(reported_emission_cost(emis_lp, 214.0, {}) == doctest::Approx(0.0));
}

TEST_CASE("LNG tank-fed plant emits without a fuel price")  // NOLINT
{
  SUBCASE("no emission data: link heat_rate x combustion_co2_factor")
  {
    const auto sys = expanded_system(room_json("cost"));
    const auto srcs = sources_of(sys, Uid {1});
    REQUIRE(srcs.size() == 1);
    CHECK(scalar_rate(srcs.front().rate)
          == doctest::Approx(LngTerminal::default_combustion_co2_factor));
    CHECK_FALSE(srcs.front().fuel_rate.has_value());
    // The pure-reporting default CO2 zone is created.
    REQUIRE(sys.emission_zone_array.size() == 1);
    CHECK(sys.emission_zone_array.front().name == "default_co2");
    CHECK_FALSE(sys.emission_zone_array.front().price.has_value());
    // The backup is not tank-fed: no source.
    CHECK(sources_of(sys, Uid {2}).empty());
  }

  SUBCASE("a CCGT: 0.292 m3/MWh x 1.268 = 0.37 tCO2/MWh")
  {
    std::string json = room_json("cost");
    const std::string from = R"("heat_rate": 1.0)";
    json.replace(json.find(from), from.size(), R"("heat_rate": 0.292)");
    const auto srcs = sources_of(expanded_system(json), Uid {1});
    REQUIRE(srcs.size() == 1);
    CHECK(scalar_rate(srcs.front().rate)
          == doctest::Approx(0.37).epsilon(1e-3));
  }

  SUBCASE("terminal combustion_co2_factor overrides the default")
  {
    const auto srcs =
        sources_of(expanded_system(room_json(
                       "cost", 900.0, R"(, "combustion_co2_factor": 2)")),
                   Uid {1});
    REQUIRE(srcs.size() == 1);
    CHECK(scalar_rate(srcs.front().rate) == doctest::Approx(2.0));
  }

  SUBCASE("factor 0: no source")
  {
    const auto sys = expanded_system(
        room_json("cost", 900.0, R"(, "combustion_co2_factor": 0)"));
    CHECK(sources_of(sys, Uid {1}).empty());
  }

  SUBCASE("the plant's own emission_rate wins (no double count)")
  {
    const auto sys = expanded_system(
        room_json("cost", 900.0, "", R"(, "emission_rate": 0.4)"));
    const auto srcs = sources_of(sys, Uid {1});
    REQUIRE(srcs.size() == 1);
    CHECK(scalar_rate(srcs.front().rate) == doctest::Approx(0.4));
  }

  SUBCASE("idempotent")
  {
    auto sys = expanded_system(room_json("cost"));
    sys.expand_lng_plant_emission_sources();
    CHECK(sources_of(sys, Uid {1}).size() == 1);
  }

  SUBCASE("own fuel curve: fuel basis")
  {
    const auto sys =
        expanded_system(room_json("cost",
                                  900.0,
                                  R"(, "use_generator_fuel_curve": true)",
                                  R"(, "heat_rate": 2.0)"));
    const auto srcs = sources_of(sys, Uid {1});
    REQUIRE(srcs.size() == 1);
    CHECK_FALSE(srcs.front().rate.has_value());
    CHECK(scalar_rate(srcs.front().fuel_rate)
          == doctest::Approx(LngTerminal::default_combustion_co2_factor));
  }

  SUBCASE("the cost objective is unchanged (emissions only reported)")
  {
    // 30 MW burn 300 m³, 200 m³ flared at 1.1 $/m³:
    // 3·600 + 50·1 400 + 1.1·200 = 72 020 $.
    const auto r = solve(room_json("cost"));
    CHECK(r.gas == doctest::Approx(30.0));
    CHECK(r.flare == doctest::Approx(20.0));
    CHECK(r.obj == doctest::Approx(72'020.0));
  }
}

TEST_CASE("LNG flare enters the emissions objective")  // NOLINT
{
  // Emissions objective: burning one m³ in `gas` emits 1.268 t (the
  // backup emits nothing), flaring it 1.47134 tCO2-eq, so the plant
  // burns all it can (300 m³) and 200 m³ are flared; in stage 2 the
  // backup (0 t) serves the load and the gas stays in the tank:
  //   1.268·300 + 1.47134·200 = 674.668 tCO2-eq.
  // Had the flare been emission-free (its 1.1 $/m³ O&M read as
  // tCO2-eq), all 500 m³ would be flared (1.1 < 1.268) — inverted.
  const auto r = solve(room_json("emissions"));
  CHECK(r.gas == doctest::Approx(30.0));
  CHECK(r.flare == doctest::Approx(20.0));
  CHECK(
      r.obj
      == doctest::Approx((1.268 * 300.0) + (flare_co2e * 200.0)).epsilon(1e-6));
  CHECK(r.obj == doctest::Approx(674.668).epsilon(1e-4));

  SUBCASE("cargo purchases cost 0 tCO2-eq")
  {
    // The 600 m³ cargo at 200 $/m³ (and a spot price) is money: read as
    // tCO2-eq it would add 120 000 to the objective.
    const auto c = solve(room_json(
        "emissions", 900.0, R"(, "delivery_cost": 200, "spot_cost": 214)"));
    CHECK(c.obj == doctest::Approx(674.668).epsilon(1e-4));
  }

  SUBCASE("a dirtier plant flares instead")
  {
    // 2 tCO2/m³ in the plant > 1.47134 at the flare: flare all 500 m³.
    const auto d =
        solve(room_json("emissions", 900.0, R"(, "combustion_co2_factor": 2)"));
    CHECK(d.gas == doctest::Approx(0.0).epsilon(1e-9));
    CHECK(d.flare == doctest::Approx(50.0));
    CHECK(d.obj == doctest::Approx(flare_co2e * 500.0).epsilon(1e-6));
  }
}

TEST_CASE(
    "LNG tank value in emissions mode = emission value of the LNG")  // NOLINT
{
  // Ten more m³ in the tank at stage 1 must leave before the cargo: the
  // plant is at its cap, so they are flared — the stored LNG is worth
  // +1.47134 tCO2-eq/m³ (the dual of the tank balance in emissions mode).
  const auto base = solve(room_json("emissions", 900.0));
  const auto more = solve(room_json("emissions", 910.0));
  CHECK((more.obj - base.obj) / 10.0 == doctest::Approx(flare_co2e));
  CHECK(more.flare == doctest::Approx(21.0));

  SUBCASE("cost mode: the same m³ is worth the flare O&M only")
  {
    const auto cb = solve(room_json("cost", 900.0));
    const auto cm = solve(room_json("cost", 910.0));
    CHECK((cm.obj - cb.obj) / 10.0
          == doctest::Approx(LngTerminal::default_flare_cost));
  }
}

TEST_CASE(  // NOLINT
    "LNG tank-fed CCGT beside legacy emission_rate units (LMEF case shape)")
{
  // The scripts/gtopt_marginal_units/tests/test_lng_lmef.py cases: no
  // emission or zone arrays, coal and diesel with a legacy
  // `emission_rate`, the CCGT fed from the tank with none.  The legacy
  // fold creates the `default_co2` zone first; the tank-fed CCGT must
  // still get its own source there (0.3 × 1.268 = 0.3804 tCO2/MWh).
  constexpr std::string_view json = R"({
  "options": {"annual_discount_rate": 0.0,
    "model_options": {"use_single_bus": true, "scale_objective": 1.0}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 168}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "lmef_shape",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": [[300]],
                      "capacity": 301}],
    "generator_array": [
      {"uid": 1, "name": "ccgt", "bus": "b1", "gcost": 3, "capacity": 400},
      {"uid": 2, "name": "coal", "bus": "b1", "gcost": 40, "capacity": 300,
       "emission_rate": 0.95},
      {"uid": 3, "name": "diesel", "bus": "b1", "gcost": 200,
       "capacity": 300, "emission_rate": 0.75}
    ],
    "lng_terminal_array": [{
      "uid": 1, "name": "gnl", "emin": 0, "emax": 2e5, "eini": 1e5,
      "annual_standing_loss": 0, "delivery": [0], "delivery_mode": "arrival",
      "surplus_mode": "flare", "use_state_variable": true,
      "combustion_co2_factor": 1.268,
      "generators": [{"generator": "ccgt", "heat_rate": 0.3}]
    }]
  }
})";
  const auto sys = expanded_system(std::string {json});
  REQUIRE(sys.emission_zone_array.size() == 1);
  CHECK(sys.emission_zone_array.front().name == "default_co2");
  const auto ccgt = sources_of(sys, Uid {1});
  REQUIRE(ccgt.size() == 1);
  CHECK(ccgt.front().name.contains("via_lng"));
  CHECK(scalar_rate(ccgt.front().rate) == doctest::Approx(0.3 * 1.268));
  CHECK(sources_of(sys, Uid {2}).size() == 1);
  CHECK(sources_of(sys, Uid {3}).size() == 1);
  CHECK(sys.emission_source_array.size() == 3);

  // The same through PlanningLP: the source survives into the LP system.
  PlanningLP planning_lp(parse_planning_json(json));
  REQUIRE(planning_lp.resolve().has_value());
  const auto& sources =
      planning_lp.systems().front().front().elements<EmissionSourceLP>();
  CHECK(sources.size() == 3);
  CHECK(std::ranges::count_if(sources,
                              [](const EmissionSourceLP& es)
                              { return es.object().name.contains("via_lng"); })
        == 1);
}
