// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_lng_terminal_flare.cpp
 * @brief     LngTerminal gas-side flare (``surplus_mode = "flare"``, at
 *            the terminal GasNode, in km³ of gas): priced at its O&M
 *            cost only; its emissions (CO₂ of the combustion, CH₄ slip)
 *            and the regasification emissions (vaporizer fuel, terminal
 *            fugitive methane) are reported in the cost objective, never
 *            priced by an emission zone (the emissions objective is in
 *            test_lng_emissions.cpp)
 *
 * Room case of `lng_room_2s` / `lng_flare_2s` (two 10-h stages, demand
 * 100 MW, tank unit `gas` with gcost = VOM 3 $/MWh at 1 m³/MWh — the tank
 * gas is paid on the ship —, `backup` 50 $/MWh; tank 900 / 1000 m³, a
 * 600 m³ cargo lands at the start of stage 2): 500 m³ must leave the tank
 * in stage 1.  A 30 MW plant burns 300 m³ and the vaporizers send the
 * other 200 m³ (120 km³ of gas) to the flare at `gnl_gas` (capacity
 * 600 km³/h, never binding here); a 500 MW plant burns them all and
 * nothing is flared.
 * Hand-computed expectations.
 */
#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>

#include <doctest/doctest.h>
#include <gtopt/generator_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/lng_terminal.hpp>
#include <gtopt/lng_terminal_lp.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// Planning JSON of the room case with a @p gas_capacity MW tank plant,
/// outlet @p mode and the gas-side flare at @p flare_capacity km³/h;
/// @p tank_extra goes into the terminal, @p system_extra after the
/// terminal array (emission elements).
std::string flare_room_json(std::string_view tank_extra,
                            std::string_view system_extra,
                            double gas_capacity = 30.0,
                            double flare_capacity = 600.0,
                            std::string_view mode = "flare")
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{
      "use_single_bus": true,
      "demand_fail_cost": 1.0e4,
      "scale_objective": 1.0
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 10}}, {{"uid": 2, "duration": 10}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}},
                    {{"uid": 2, "first_block": 1, "count_block": 1}}],
    "scenario_array": [{{"uid": 1}}]
  }},
  "system": {{
    "name": "lng_flare",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": 1, "lmax": 100}}],
    "generator_array": [
      {{"uid": 1, "name": "gas", "bus": 1, "gcost": 3, "capacity": {}}},
      {{"uid": 2, "name": "backup", "bus": 1, "gcost": 50, "capacity": 100}}
    ],
    "gas_node_array": [{{"uid": 1, "name": "gnl_gas"}}],
    "lng_terminal_array": [{{
      "uid": 1, "name": "gnl", "emin": 0, "emax": 1000, "eini": 900,
      "annual_standing_loss": 0, "use_state_variable": true,
      "delivery": [0, 600], "delivery_mode": "arrival",
      "gas_node": "gnl_gas", "surplus_mode": "{}", "flare_capacity": {},
      "generators": [{{"generator": 1, "heat_rate": 1.0}}]{}
    }}]{}
  }}
}})",
      gas_capacity,
      mode,
      flare_capacity,
      tank_extra,
      system_extra);
}

/// Terminal field that leaves the linked plant's combustion CO₂ out.
constexpr std::string_view no_plant_co2 = R"(, "combustion_co2_factor": 0)";

/// `co2` + `ch4` (GWP100 29.8, AR6 fossil) basket priced at @p price.
std::string ghg_zone(double price)
{
  return std::format(
      R"(,
    "emission_array": [{{"uid": 1, "name": "co2"}}, {{"uid": 2, "name": "ch4"}}],
    "emission_zone_array": [{{"uid": 1, "name": "ghg",
      "emissions": [{{"emission": "co2", "weight": 1.0}},
                    {{"emission": "ch4", "weight": 29.8}}],
      "price": {}}}])",
      price);
}

/// Sum of the last CSV column over every `<prefix>*.csv` under @p dir.
double sum_output(const std::filesystem::path& dir, std::string_view prefix)
{
  double total = 0.0;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(dir)) {
    if (!entry.is_regular_file()
        || !entry.path().filename().string().starts_with(prefix))
    {
      continue;
    }
    std::ifstream in(entry.path());
    std::string line;
    std::getline(in, line);  // header
    while (std::getline(in, line)) {
      total += std::stod(line.substr(line.find_last_of(',') + 1));
    }
  }
  return total;
}

struct FlareResult
{
  double obj {0.0};
  double flare {0.0};  ///< stage-1 flare [km³/h of gas]
  double gas {0.0};  ///< stage-1 tank unit [MW]
  double co2 {0.0};  ///< reported flare CO₂ over the horizon [t]
  double ch4 {0.0};  ///< reported flare CH₄ over the horizon [t]
  double co2e {0.0};  ///< reported flare CO₂-eq over the horizon [t]
  double regas_co2 {0.0};  ///< reported regas CO₂ over the horizon [t]
  double regas_ch4 {0.0};  ///< reported regas CH₄ over the horizon [t]
  double regas_co2e {0.0};  ///< reported regas CO₂-eq [t]
};

FlareResult solve_flare(const std::string& json)
{
  const auto out = gtopt::test::unique_test_dir("lng_flare_out");
  auto planning = parse_planning_json(json);
  planning.options.output_directory = out.string();
  planning.options.output_format = DataFormat::csv;
  planning.options.output_compression = CompressionCodec::uncompressed;
  PlanningLP planning_lp(std::move(planning));
  const auto status = planning_lp.resolve();
  REQUIRE(status.has_value());

  auto& sys = planning_lp.systems().front().front();
  auto& li = sys.linear_interface();
  const auto& scenario = sys.scene().scenarios().front();
  const auto& stage = sys.phase().stages().front();
  const auto buid = stage.blocks().front().uid();
  const auto sol = li.get_col_sol();

  FlareResult r;
  r.obj = li.get_obj_value();
  const auto& tank = sys.elements<LngTerminalLP>().front();
  if (const auto it = tank.flare_cols().find({scenario.uid(), stage.uid()});
      it != tank.flare_cols().end())
  {
    r.flare = sol[it->second.at(buid)];
  }
  for (const auto& g : sys.elements<GeneratorLP>()) {
    if (g.object().name == "gas") {
      const auto& cols = g.lookup_generation_cols(scenario, stage);
      if (const auto it = cols.find(buid); it != cols.end()) {
        r.gas = sol[it->second];
      }
    }
  }
  sys.write_out();
  if (std::filesystem::exists(out / "LngTerminal")) {
    r.co2 = sum_output(out / "LngTerminal", "flare_co2_sol");
    r.ch4 = sum_output(out / "LngTerminal", "flare_ch4_sol");
    r.co2e = sum_output(out / "LngTerminal", "flare_co2e_sol");
    r.regas_co2 = sum_output(out / "LngTerminal", "regas_co2_sol");
    r.regas_ch4 = sum_output(out / "LngTerminal", "regas_ch4_sol");
    r.regas_co2e = sum_output(out / "LngTerminal", "regas_co2e_sol");
  }
  std::filesystem::remove_all(out);
  return r;
}

/// CO₂-eq of one km³ of gas flared with the default factors [t/km³].
constexpr double default_co2e = LngTerminal::default_flare_co2_factor
    + (LngTerminal::flare_ch4_gwp * LngTerminal::default_flare_ch4_factor);

}  // namespace

TEST_CASE("LngTerminal flare: default factors")  // NOLINT
{
  // Per km³ of gas (1 m³_LNG = 0.6 km³): IPCC 2006 56.1 tCO₂/TJ ×
  // 22.6 GJ/m³ × 96.5 % combustion and the 2 % unburnt of 414 kg CH₄/m³
  // (98 % destruction, 40 CFR 98.233(n)).
  CHECK(LngTerminal::default_flare_co2_factor
        == doctest::Approx(0.0561 * 22.6 * 0.965 / 0.6).epsilon(1e-3));
  CHECK(LngTerminal::default_flare_ch4_factor
        == doctest::Approx(0.02 * 0.414 / 0.6).epsilon(1e-2));
  CHECK(LngTerminal::flare_ch4_gwp == doctest::Approx(29.8));
  // O&M only: 1.1 $/m³_LNG (0.05 $/MMBtu at 21.4 MMBtu/m³) per km³.
  CHECK(LngTerminal::default_flare_cost * 0.6
        == doctest::Approx(0.05 * 21.4).epsilon(3e-2));
  // BOG / upset scale: 20 m³_LNG/h.
  CHECK(LngTerminal::default_flare_capacity / 0.6 == doctest::Approx(20.0));
  // Regasification: ORV (no fuel gas) by default; terminal fugitive
  // methane 0.018 % of the throughput (Innocenti et al. 2023).
  CHECK(LngTerminal::default_regas_fuel_share == doctest::Approx(0.0));
  CHECK(LngTerminal::default_regas_fugitive_factor
        == doctest::Approx(0.00018 * 0.414 / 0.6));
  const LngTerminal t;
  CHECK_FALSE(t.flare_co2_factor.has_value());
  CHECK_FALSE(t.flare_ch4_factor.has_value());
  CHECK_FALSE(t.regas_fuel_share.has_value());
  CHECK_FALSE(t.regas_fugitive_factor.has_value());
}

TEST_CASE("LngTerminal flare: JSON round trip of the flare fields")  // NOLINT
{
  const auto planning = parse_planning_json(flare_room_json(
      R"(, "flare_cost": 2.5, "flare_co2_factor": 1.1,
        "flare_ch4_factor": 0.004, "regas_fuel_share": 0.015,
        "regas_co2_factor": 2.0, "regas_ch4_factor": 0.001,
        "regas_fugitive_factor": 0.0002)",
      ""));
  const auto& t = planning.system.lng_terminal_array.front();
  CHECK(t.flare_cost.value_or(-1.0) == doctest::Approx(2.5));
  CHECK(t.flare_co2_factor.value_or(-1.0) == doctest::Approx(1.1));
  CHECK(t.flare_ch4_factor.value_or(-1.0) == doctest::Approx(0.004));
  CHECK(t.flare_capacity.value_or(-1.0) == doctest::Approx(600.0));
  CHECK(t.surplus_mode.value_or("") == "flare");
  CHECK(t.regas_fuel_share.value_or(-1.0) == doctest::Approx(0.015));
  CHECK(t.regas_co2_factor.value_or(-1.0) == doctest::Approx(2.0));
  CHECK(t.regas_ch4_factor.value_or(-1.0) == doctest::Approx(0.001));
  CHECK(t.regas_fugitive_factor.value_or(-1.0) == doctest::Approx(0.0002));
  // The fields after the flare block keep their positions.
  CHECK(t.use_state_variable.value_or(false));
  CHECK(t.generators.size() == 1);
}

TEST_CASE(  // NOLINT
    "LngTerminal flare: only what the plant cannot burn, emissions reported")
{
  // 30 MW plant: 300 m³ burnt, 200 m³ = 120 km³ of gas flared
  // (12 km³/h × 10 h).  3·600 + 50·1 400 + 120·1.1/0.6 = 72 020 $.
  // Reported: 120·2.04 = 244.8 tCO₂, 120·0.01383 = 1.66 tCH₄,
  // 244.8 + 29.8·1.66 = 294.268 tCO₂-eq.  Regasification (ORV): no
  // fuel gas, fugitive CH₄ on the 0.6·(500 + 300) = 480 km³ regasified.
  const double f = LngTerminal::default_flare_cost;
  const auto r = solve_flare(flare_room_json("", ""));
  CHECK(r.flare == doctest::Approx(12.0));
  CHECK(r.gas == doctest::Approx(30.0));
  CHECK(r.obj == doctest::Approx(71'800.0 + (120.0 * f)));
  CHECK(r.obj == doctest::Approx(72'020.0));
  CHECK(r.co2
        == doctest::Approx(120.0 * LngTerminal::default_flare_co2_factor));
  CHECK(r.ch4
        == doctest::Approx(120.0 * LngTerminal::default_flare_ch4_factor));
  CHECK(r.co2e == doctest::Approx(120.0 * default_co2e));
  CHECK(r.co2e == doctest::Approx(294.268).epsilon(1e-3));
  CHECK(r.regas_co2 == doctest::Approx(0.0).epsilon(1e-9));
  CHECK(r.regas_ch4
        == doctest::Approx(480.0 * LngTerminal::default_regas_fugitive_factor));
  CHECK(r.regas_co2e
        == doctest::Approx(LngTerminal::flare_ch4_gwp * r.regas_ch4));
}

TEST_CASE(  // NOLINT
    "LngTerminal flare: SCV fuel gas, the plant draws 1/(1 - alpha)")
{
  // regas_fuel_share 2 %: the plant (1 m³/MWh delivered) draws 1/0.98
  // m³ of LNG per MWh; stage 1 still sends 500 m³ out of the tank: the
  // plant takes 300/0.98, the rest is vaporized to the node and flared
  // net of the fuel: 0.98·0.6·(500 − 300/0.98) km³.  Gas regasified
  // G = 0.6·(500 + 300/0.98) km³; CO₂ = α·regas_co2·G, CH₄ = (α·
  // regas_ch4 + fugitive)·G.  The objective changes only by the flare
  // cost of the smaller flare.
  const double a = 0.02;
  const double flared = (1.0 - a) * 0.6 * (500.0 - (300.0 / (1.0 - a)));
  const double g = 0.6 * (500.0 + (300.0 / (1.0 - a)));
  const auto r =
      solve_flare(flare_room_json(R"(, "regas_fuel_share": 0.02)", ""));
  CHECK(r.gas == doctest::Approx(30.0));
  CHECK(r.flare * 10.0 == doctest::Approx(flared));
  CHECK(r.obj
        == doctest::Approx(71'800.0
                           + (flared * LngTerminal::default_flare_cost)));
  CHECK(r.regas_co2
        == doctest::Approx(a * LngTerminal::default_regas_co2_factor * g));
  CHECK(r.regas_ch4
        == doctest::Approx(((a * LngTerminal::default_regas_ch4_factor)
                            + LngTerminal::default_regas_fugitive_factor)
                           * g));
}

TEST_CASE(  // NOLINT
    "LngTerminal flare: zero when the plants absorb the surplus")
{
  // 500 MW plant: the gas displaces the 50 $/MWh backup (47 $/m³ saved
  // against a 1.1 $/m³ flare): all 1 500 m³ are burnt, nothing flared,
  // whatever the zone price.  3·1 500 + 50·500 = 29 500 $.
  for (const double price : {0.0, 10.0, 100.0}) {
    CAPTURE(price);
    // The plant's own combustion CO₂ is left out (factor 0) so the zone
    // price cannot make burning dearer than the backup.
    const auto r = solve_flare(flare_room_json(
        no_plant_co2, price > 0.0 ? ghg_zone(price) : std::string {}, 500.0));
    CHECK(r.flare == doctest::Approx(0.0).epsilon(1e-9));
    CHECK(r.obj == doctest::Approx(29'500.0));
    CHECK(r.co2 == doctest::Approx(0.0).epsilon(1e-9));
  }
}

TEST_CASE(  // NOLINT
    "LngTerminal flare: an emission zone price leaves the flare unpriced")
{
  // The flare emissions are reported, never priced: a 100 $/t zone does
  // not change the flare decision or the objective (72 020 $), and the
  // reported tonnes stay the same.
  // The plant's own combustion CO₂ (priced by the zone) is left out
  // (factor 0) to isolate the flare.
  const auto base = solve_flare(flare_room_json(no_plant_co2, ""));
  const auto priced =
      solve_flare(flare_room_json(no_plant_co2, ghg_zone(100.0)));
  CHECK(priced.flare == doctest::Approx(base.flare));
  CHECK(priced.gas == doctest::Approx(base.gas));
  CHECK(priced.obj == doctest::Approx(base.obj));
  CHECK(priced.obj == doctest::Approx(72'020.0));
  CHECK(priced.co2 == doctest::Approx(base.co2));
  CHECK(priced.co2e == doctest::Approx(120.0 * default_co2e));

  SUBCASE("per-terminal factors scale the report only")
  {
    const auto r = solve_flare(
        flare_room_json(R"(, "flare_co2_factor": 2.0, "flare_ch4_factor": 0,
                           "combustion_co2_factor": 0)",
                        ghg_zone(100.0)));
    CHECK(r.obj == doctest::Approx(72'020.0));
    CHECK(r.co2 == doctest::Approx(240.0));
    CHECK(r.ch4 == doctest::Approx(0.0).epsilon(1e-9));
    CHECK(r.co2e == doctest::Approx(240.0));
  }

  SUBCASE("no flare column, no flare output")
  {
    // With a 500 MW plant (no flare needed) and flare_capacity 0.
    const auto r =
        solve_flare(flare_room_json(no_plant_co2, ghg_zone(10.0), 500.0, 0.0));
    CHECK(r.flare == doctest::Approx(0.0));
    CHECK(r.co2 == doctest::Approx(0.0));
    CHECK(r.obj == doctest::Approx(29'500.0));
  }
}

TEST_CASE("validate_planning - LngTerminal flare")  // NOLINT
{
  const auto has_error = [](const ValidationResult& r, std::string_view needle)
  {
    return std::ranges::any_of(r.errors,
                               [needle](const std::string& m)
                               { return m.contains(needle); });
  };
  const auto has_warning =
      [](const ValidationResult& r, std::string_view needle)
  {
    return std::ranges::any_of(r.warnings,
                               [needle](const std::string& m)
                               { return m.contains(needle); });
  };

  SUBCASE("a negative flare factor")
  {
    auto p =
        parse_planning_json(flare_room_json(R"(, "flare_ch4_factor": -1)", ""));
    CHECK(has_error(validate_planning(p), "flare_ch4_factor: -1"));
  }

  SUBCASE("a negative flare cost")
  {
    auto p = parse_planning_json(flare_room_json(R"(, "flare_cost": -2)", ""));
    CHECK(has_error(validate_planning(p), "flare_cost: -2"));
  }

  SUBCASE("a priced Fuel on a tank-fed plant is charged twice")
  {
    auto p = parse_planning_json(flare_room_json("", ""));
    p.system.fuel_array = {
        {
            .uid = Uid {1},
            .name = "lng",
            .price = 8.0,
        },
    };
    p.system.generator_array.front().fuel = SingleId {Name {"lng"}};
    CHECK(has_warning(validate_planning(p), "would pay its fuel twice"));
  }

  SUBCASE("an unknown surplus_mode")
  {
    auto p = parse_planning_json(flare_room_json("", "", 30.0, 600.0, "maybe"));
    CHECK(has_error(validate_planning(p), "surplus_mode: 'maybe'"));
  }

  SUBCASE("one outlet per terminal")
  {
    auto p = parse_planning_json(
        flare_room_json(R"(, "diversion_cost": 2.0)", "", 30.0, 600.0, "hard"));
    CHECK(has_error(validate_planning(p), "conflicts with the diversion_*"));
    // The JSON sets flare_capacity: reroute clashes with it.
    auto q = parse_planning_json(flare_room_json(
        R"(, "diversion_value": 20)", "", 30.0, 600.0, "reroute"));
    CHECK(has_error(validate_planning(q), "conflicts with the diversion_*"));
    auto ok = parse_planning_json(flare_room_json("", ""));
    CHECK_FALSE(has_error(validate_planning(ok), "surplus_mode"));
  }

  SUBCASE("flare mode needs the gas node")
  {
    auto p = parse_planning_json(flare_room_json("", ""));
    p.system.lng_terminal_array.front().gas_node.reset();
    CHECK(has_error(validate_planning(p), "unset with surplus_mode 'flare'"));
  }

  SUBCASE("a vaporizer fuel share of 10 % or more is a unit error")
  {
    auto p = parse_planning_json(
        flare_room_json(R"(, "regas_fuel_share": 0.15)", ""));
    CHECK(has_error(validate_planning(p), "regas_fuel_share: 0.15"));
  }

  SUBCASE("the default flare passes")
  {
    auto p = parse_planning_json(flare_room_json("", ghg_zone(10.0)));
    const auto r = validate_planning(p);
    CHECK_FALSE(has_error(r, "flare"));
    CHECK_FALSE(has_error(r, "LngTerminal"));
    CHECK_FALSE(has_warning(r, "fuel twice"));
  }
}
