// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_carrier_link_single_count.cpp
 * @brief     One burn = one fuel draw = one fuel cost = one emission
 * @date      Wed Dec 16 2026
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Regression tests of the carrier generator links (diesel, fuel oil,
 * coal, firewood; an internal design note §3, §4c):
 *
 * - a link (or its node) out of service leaves the unit without fuel:
 *   it is pinned to 0 instead of burning fuel that is never drawn;
 * - a coal blend node out of service draws nothing, the other grades
 *   carry the burn (no out_of_range on the missing balance row);
 * - a unit with a link and a Generator.fuel emits once; a dual LNG /
 *   diesel unit keeps its LNG CO2;
 * - validation: one link per (unit, carrier), no LNG / gas draw beside
 *   an active carrier link, heat_rate > 0, route efficiency in (0, 1],
 *   a warning for a priced Generator.fuel on a linked unit;
 * - tanks / stockpiles carry their stock across SDDP phases; a cargo
 *   window spanning a stage and a phase boundary injects its whole
 *   cargo;
 * - unused carrier arrays change nothing in the LP.
 */
#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/diesel_supply_lp.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/validate_planning.hpp>

#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace
{

/// Planning with @p blocks / @p stages (JSON arrays) and @p system;
/// cost objective, demand_fail_cost 1e4, scale 1.
std::string clsc_planning(
    std::string_view system,
    std::string_view blocks = R"([{"uid": 1, "duration": 1}])",
    std::string_view stages =
        R"([{"uid": 1, "first_block": 0,
                                   "count_block": 1}])",
    std::string_view extra_sim = "")
{
  return std::format(
      R"({{
  "options": {{
    "annual_discount_rate": 0.0,
    "model_options": {{"use_single_bus": true, "demand_fail_cost": 1.0e4,
                      "scale_objective": 1.0}}
  }},
  "simulation": {{
    "block_array": {},
    "stage_array": {},
    "scenario_array": [{{"uid": 1}}]{}
  }},
  "system": {}
}})",
      blocks,
      stages,
      extra_sim,
      system);
}

/// Monolithic objective; NaN when not optimal.
double clsc_obj(const std::string& json)
{
  PlanningLP planning_lp(parse_planning_json(json));
  const auto res = planning_lp.resolve();
  if (!res.has_value() || *res != 1) {
    return std::numeric_limits<double>::quiet_NaN();
  }
  return planning_lp.systems()
      .front()
      .front()
      .linear_interface()
      .get_obj_value();
}

/// 10 MW load (shed at 1e4 $/MWh), one free unit G drawing fuel through
/// a link of carrier @p p (diesel / fuel_oil / firewood) at node "plant"
/// (supply 800 $/unit, heat rate 0.25).  NODE_ACTIVE / LINK_ACTIVE are
/// the `active` values of the node and the link.
std::string clsc_link_system(std::string_view p,
                             std::string_view node_active,
                             std::string_view link_active)
{
  return std::format(
      R"({{
    "name": "pin",
    "bus_array": [{{"uid": 1, "name": "B"}}],
    "demand_array": [{{"uid": 1, "name": "D", "bus": "B", "lmax": 10}}],
    "generator_array": [{{"uid": 1, "name": "G", "bus": "B", "pmax": 200,
                         "capacity": 200, "gcost": 0}}],
    "{0}_node_array": [{{"uid": 1, "name": "plant", "active": {1}}}],
    "{0}_supply_array": [{{"uid": 1, "name": "s", "{0}_node": "plant",
                          "fmax": 1000, "cost": 800}}],
    "{0}_generator_link_array": [{{"uid": 1, "name": "L", "generator": "G",
                                  "{0}_node": "plant", "heat_rate": 0.25,
                                  "active": {2}}}]
  }})",
      p,
      node_active,
      link_active);
}

bool clsc_has(const std::vector<std::string>& msgs,
              std::string_view a,
              std::string_view b = "")
{
  return std::ranges::any_of(msgs,
                             [&](const std::string& m)
                             { return m.contains(a) && m.contains(b); });
}

/// A digest of the whole LP of the first cell: sizes, bounds, costs and
/// every matrix entry (raw LP units).
std::string clsc_lp_digest(const std::string& json)
{
  PlanningLP planning_lp(parse_planning_json(json));
  const auto& li = planning_lp.systems().front().front().linear_interface();
  std::string out = std::format("{}x{}\n", li.get_numrows(), li.get_numcols());
  for (const double v : li.get_col_low_raw()) {
    out += std::format("{:.17g},", v);
  }
  out += '\n';
  for (const double v : li.get_col_upp_raw()) {
    out += std::format("{:.17g},", v);
  }
  out += '\n';
  for (const double v : li.get_obj_coeff()) {
    out += std::format("{:.17g},", v);
  }
  out += '\n';
  for (const double v : li.get_row_low_raw()) {
    out += std::format("{:.17g},", v);
  }
  out += '\n';
  for (const double v : li.get_row_upp_raw()) {
    out += std::format("{:.17g},", v);
  }
  out += '\n';
  const auto rows = li.get_rows_raw(0, li.get_numrows());
  for (std::size_t r = 0; r < rows.size(); ++r) {
    const auto cols = rows.cols(r);
    for (std::size_t k = 0; k < cols.size(); ++k) {
      out +=
          std::format("{}:{}:{:.17g};", r, cols[k], rows.val[rows.beg[r] + k]);
    }
  }
  return out;
}

}  // namespace

// ── 1. A link or node out of service: no free fuel ───────────────────

TEST_CASE("carrier link - node or link out of service pins the unit")  // NOLINT
{
  for (const std::string_view p : {"diesel", "fuel_oil", "firewood"}) {
    CAPTURE(p);
    // In service: 10 MW · 0.25 · 800 = 2000.
    CHECK(clsc_obj(clsc_planning(clsc_link_system(p, "1", "1")))
          == doctest::Approx(2000.0));
    // Node out of service: no fuel, the unit is pinned, the load is
    // shed: 10 MWh · 1e4.  Before the fix the unit ran on free fuel (0).
    CHECK(clsc_obj(clsc_planning(clsc_link_system(p, "0", "1")))
          == doctest::Approx(1.0e5));
    // The link itself out of service: the same.
    CHECK(clsc_obj(clsc_planning(clsc_link_system(p, "1", "0")))
          == doctest::Approx(1.0e5));
  }
}

TEST_CASE(
    "carrier link - scheduled fuel whose node is out of service")  // NOLINT
{
  // Dual coal / diesel unit, two 1-h stages: diesel declared in both, the
  // diesel node out of service in stage 2.  Stage 1 burns diesel (2.5 m³
  // · 800 = 2000); stage 2 has no diesel and must not burn coal (not
  // declared): the load is shed (1e5).  Before the fix stage 2 ran free.
  const std::string system = R"({
    "name": "sched",
    "bus_array": [{"uid": 1, "name": "B"}],
    "demand_array": [{"uid": 1, "name": "D", "bus": "B", "lmax": 10}],
    "generator_array": [{"uid": 1, "name": "G", "bus": "B", "pmax": 200,
      "capacity": 200, "gcost": 0,
      "fuel_schedule": [{"stage": 1, "fuel_carrier": "diesel"}]}],
    "diesel_node_array": [{"uid": 1, "name": "dp", "active": [1, 0]}],
    "diesel_supply_array": [{"uid": 1, "name": "ds", "diesel_node": "dp",
                             "fmax": 1000, "cost": 800}],
    "diesel_generator_link_array": [{"uid": 1, "name": "LD",
      "generator": "G", "diesel_node": "dp", "heat_rate": 0.25}],
    "coal_node_array": [{"uid": 1, "name": "cp"}],
    "coal_supply_array": [{"uid": 1, "name": "cs", "coal_node": "cp",
                           "fmax": 1000, "cost": 1}],
    "coal_generator_link_array": [{"uid": 1, "name": "LC",
      "generator": "G", "coal_node": "cp", "heat_rate": 0.5}]
  })";
  const auto json =
      clsc_planning(system,
                    R"([{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}])",
                    R"([{"uid": 1, "first_block": 0, "count_block": 1},
          {"uid": 2, "first_block": 1, "count_block": 1}])");
  CHECK(clsc_obj(json) == doctest::Approx(2000.0 + 1.0e5));
}

TEST_CASE("carrier link - unit with a commitment is pinned off")  // NOLINT
{
  // A committed unit with a no-load cost: with its diesel node out of
  // service it must neither generate nor commit (the u column is in the
  // nofuel row): the objective is the shed load only.
  const std::string system = R"({
    "name": "uc",
    "bus_array": [{"uid": 1, "name": "B"}],
    "demand_array": [{"uid": 1, "name": "D", "bus": "B", "lmax": 10}],
    "generator_array": [{"uid": 1, "name": "G", "bus": "B", "pmax": 200,
                         "capacity": 200, "gcost": 0}],
    "commitment_array": [{"uid": 1, "name": "C", "generator": "G",
                          "noload_cost": 5, "relax": true,
                          "must_run": true}],
    "diesel_node_array": [{"uid": 1, "name": "dp", "active": 0}],
    "diesel_generator_link_array": [{"uid": 1, "name": "LD",
      "generator": "G", "diesel_node": "dp", "heat_rate": 0.25}]
  })";
  // must_run with no fuel: infeasible (the unit cannot commit) — the
  // pin is not silently dropped.
  CHECK(std::isnan(clsc_obj(clsc_planning(system))));
}

// ── 2. Coal: a blend node out of service ─────────────────────────────

TEST_CASE("carrier link - coal blend node out of service")  // NOLINT
{
  // Two graded yards (25 GJ/t), link heat rate 10 GJ/MWh: 10 MW burn
  // 100 GJ = 4 t.  Yard "a" (100 $/t) in service, yard "b" (50 $/t) out
  // of service: the blend draws only from "a" — 400.  Before the fix the
  // build threw std::out_of_range on b's missing balance row.
  const auto system = [](std::string_view a_active, std::string_view blend)
  {
    return std::format(
        R"({{
    "name": "blend",
    "bus_array": [{{"uid": 1, "name": "B"}}],
    "demand_array": [{{"uid": 1, "name": "D", "bus": "B", "lmax": 10}}],
    "generator_array": [{{"uid": 1, "name": "G", "bus": "B", "pmax": 200,
                         "capacity": 200, "gcost": 0}}],
    "coal_grade_array": [{{"uid": 1, "name": "bit", "heating_value": 25}}],
    "coal_node_array": [
      {{"uid": 1, "name": "a", "grade": "bit", "active": {}}},
      {{"uid": 2, "name": "b", "grade": "bit", "active": 0}}],
    "coal_supply_array": [
      {{"uid": 1, "name": "sa", "coal_node": "a", "fmax": 1000, "cost": 100}},
      {{"uid": 2, "name": "sb", "coal_node": "b", "fmax": 1000, "cost": 50}}],
    "coal_generator_link_array": [{{"uid": 1, "name": "L", "generator": "G",
      "blend": {}, "heat_rate": 10}}]
  }})",
        a_active,
        blend);
  };
  const std::string both = R"([{"coal_node": "a"}, {"coal_node": "b"}])";
  CHECK(clsc_obj(clsc_planning(system("1", both))) == doctest::Approx(400.0));
  // Every node of the link out of service: the unit is pinned.
  CHECK(clsc_obj(clsc_planning(system("0", both))) == doctest::Approx(1.0e5));
  CHECK(clsc_obj(clsc_planning(system("1", R"([{"coal_node": "b"}])")))
        == doctest::Approx(1.0e5));
  // A min_share on the missing grade cannot be met: the unit is off.
  CHECK(clsc_obj(clsc_planning(system(
            "1",
            R"([{"coal_node": "a"}, {"coal_node": "b", "min_share": 0.5}])")))
        == doctest::Approx(1.0e5));
}

// ── 3./4. Single counting of cost and emissions ──────────────────────

namespace
{

constexpr std::string_view clsc_emission_arrays = R"(
    "emission_array": [{"uid": 1, "name": "co2"}],
    "emission_zone_array": [{"uid": 1, "name": "z",
                             "emissions": [{"emission": "co2"}],
                             "price": 10}],)";

}  // namespace

TEST_CASE("carrier link - Generator.fuel + link emit once")  // NOLINT
{
  // 10 MW · 0.25 m³/MWh = 2.5 m³ diesel at 800 = 2000.  The link fuel
  // emits 2.68 t/m³ → 6.7 t at 10 $/t = 67.  The generator's own Fuel
  // (0.0741 tCO₂/GJ · 36 GJ/m³ on its 0.25 m³/MWh heat rate) describes
  // the same burn: it must not emit a second time (it added 66.69).
  const std::string system = std::format(
      R"({{
    "name": "once",{}
    "fuel_array": [
      {{"uid": 1, "name": "dsl_gen", "heat_content": 36,
        "emission_factors": [{{"emission": "co2", "combustion": 0.0741}}]}},
      {{"uid": 2, "name": "dsl",
        "emission_factors": [{{"emission": "co2", "combustion": 2.68}}]}}],
    "bus_array": [{{"uid": 1, "name": "B"}}],
    "demand_array": [{{"uid": 1, "name": "D", "bus": "B", "lmin": 10,
                      "lmax": 10}}],
    "generator_array": [{{"uid": 1, "name": "G", "bus": "B", "pmax": 200,
      "capacity": 200, "gcost": 0, "fuel": "dsl_gen", "heat_rate": 0.25}}],
    "diesel_node_array": [{{"uid": 1, "name": "dp"}}],
    "diesel_supply_array": [{{"uid": 1, "name": "ds", "diesel_node": "dp",
                             "fmax": 1000, "cost": 800}}],
    "diesel_generator_link_array": [{{"uid": 1, "name": "LD",
      "generator": "G", "diesel_node": "dp", "heat_rate": 0.25,
      "fuel": "dsl"}}]
  }})",
      clsc_emission_arrays);
  CHECK(clsc_obj(clsc_planning(system)) == doctest::Approx(2067.0));
}

TEST_CASE("carrier link - multi-fuel unit emits the declared fuel only")
// NOLINT
{
  // Block 1 coal (0.5 t/MWh, 50 $/t, 2.4 tCO₂/t): 5 t → 250 + 120.
  // Block 2 diesel (0.25 m³/MWh, 800 $/m³, 2.68 tCO₂/m³): 2000 + 67.
  // The unit's own Fuel factors apply to its output in every block and
  // must be ignored for a scheduled unit (they added 66.69 per block).
  const std::string system = std::format(
      R"({{
    "name": "multi",{}
    "fuel_array": [
      {{"uid": 1, "name": "own", "heat_content": 36,
        "emission_factors": [{{"emission": "co2", "combustion": 0.0741}}]}},
      {{"uid": 2, "name": "dsl",
        "emission_factors": [{{"emission": "co2", "combustion": 2.68}}]}},
      {{"uid": 3, "name": "coal",
        "emission_factors": [{{"emission": "co2", "combustion": 2.4}}]}}],
    "bus_array": [{{"uid": 1, "name": "B"}}],
    "demand_array": [{{"uid": 1, "name": "D", "bus": "B", "lmin": 10,
                      "lmax": 10}}],
    "generator_array": [{{"uid": 1, "name": "G", "bus": "B", "pmax": 200,
      "capacity": 200, "gcost": 0, "fuel": "own", "heat_rate": 0.25,
      "fuel_schedule": [{{"stage": 1, "fuel_carrier": "coal"}},
                        {{"stage": 1, "block": 2,
                          "fuel_carrier": "diesel"}}]}}],
    "diesel_node_array": [{{"uid": 1, "name": "dp"}}],
    "diesel_supply_array": [{{"uid": 1, "name": "ds", "diesel_node": "dp",
                             "fmax": 1000, "cost": 800}}],
    "diesel_generator_link_array": [{{"uid": 1, "name": "LD",
      "generator": "G", "diesel_node": "dp", "heat_rate": 0.25,
      "fuel": "dsl"}}],
    "coal_node_array": [{{"uid": 1, "name": "cp"}}],
    "coal_supply_array": [{{"uid": 1, "name": "cs", "coal_node": "cp",
                           "fmax": 1000, "cost": 50}}],
    "coal_generator_link_array": [{{"uid": 1, "name": "LC",
      "generator": "G", "coal_node": "cp", "heat_rate": 0.5,
      "fuel": "coal"}}]
  }})",
      clsc_emission_arrays);
  const auto json =
      clsc_planning(system,
                    R"([{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}])",
                    R"([{"uid": 1, "first_block": 0, "count_block": 2}])");
  CHECK(clsc_obj(json) == doctest::Approx(250.0 + 120.0 + 2000.0 + 67.0));
}

TEST_CASE("carrier link - own EmissionSource wins over the link factor")
// NOLINT
{
  System sys;
  sys.emission_array = {{.uid = Uid {1}, .name = "co2"}};
  sys.emission_zone_array = {
      {
          .uid = Uid {1},
          .name = "z",
          .emissions = {{.emission = Name {"co2"}}},
      },
  };
  sys.bus_array = {{.uid = Uid {1}, .name = "B"}};
  sys.generator_array = {{.uid = Uid {1}, .name = "G", .bus = Uid {1}}};
  sys.fuel_array = {
      {
          .uid = Uid {1},
          .name = "dsl",
          .emission_factors = {{.emission = Name {"co2"}, .combustion = 2.68}},
      },
  };
  sys.diesel_node_array = {{{.uid = Uid {1}, .name = "dp"}}};
  sys.diesel_generator_link_array = {
      {
          .uid = Uid {1},
          .name = "LD",
          .generator = Uid {1},
          .diesel_node = Uid {1},
          .heat_rate = 0.25,
          .fuel = SingleId {Name {"dsl"}},
      },
  };

  SUBCASE("no own source: the link emits")
  {
    sys.expand_fuel_emission_sources();
    sys.expand_link_emission_sources();
    REQUIRE(sys.emission_source_array.size() == 1);
    CHECK(sys.emission_source_array.front().diesel_generator_link.has_value());
  }
  SUBCASE("an explicit CO2 source on the unit: the link adds none")
  {
    sys.emission_source_array = {
        {
            .uid = Uid {7},
            .name = "G_co2_own",
            .generator = SingleId {Uid {1}},
            .zone = Uid {1},
            .emission = Name {"co2"},
            .rate = 0.7,
        },
    };
    sys.expand_fuel_emission_sources();
    sys.expand_link_emission_sources();
    CHECK(sys.emission_source_array.size() == 1);
  }
}

TEST_CASE("carrier link - dual LNG / diesel unit keeps its LNG CO2")  // NOLINT
{
  // Stage 1 the terminal feeds the unit (link inactive), stage 2 the
  // diesel link (terminal inactive).  LNG: 10 MW · 0.18 m³/MWh = 1.8 m³
  // from the tank (eini, no price) · 1 tCO₂/m³ = 1.8 t → 18.  Diesel:
  // 2.5 m³ · 800 = 2000, 6.7 t → 67.  Before the fix the diesel link's
  // source made the LNG expansion skip the unit (its CO₂ lost: 2067).
  const std::string system = std::format(
      R"({{
    "name": "dual",{}
    "fuel_array": [{{"uid": 2, "name": "dsl",
      "emission_factors": [{{"emission": "co2", "combustion": 2.68}}]}}],
    "bus_array": [{{"uid": 1, "name": "B"}}],
    "demand_array": [{{"uid": 1, "name": "D", "bus": "B", "lmin": 10,
                      "lmax": 10}}],
    "generator_array": [{{"uid": 1, "name": "G", "bus": "B", "pmax": 200,
      "capacity": 200, "gcost": 0}}],
    "lng_terminal_array": [{{"uid": 1, "name": "T", "emax": 100,
      "eini": 50, "active": [1, 0], "combustion_co2_factor": 1.0,
      "generators": [{{"generator": "G", "heat_rate": 0.18}}]}}],
    "diesel_node_array": [{{"uid": 1, "name": "dp"}}],
    "diesel_supply_array": [{{"uid": 1, "name": "ds", "diesel_node": "dp",
                             "fmax": 1000, "cost": 800}}],
    "diesel_generator_link_array": [{{"uid": 1, "name": "LD",
      "generator": "G", "diesel_node": "dp", "heat_rate": 0.25,
      "fuel": "dsl", "active": [0, 1]}}]
  }})",
      clsc_emission_arrays);
  const auto json =
      clsc_planning(system,
                    R"([{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}])",
                    R"([{"uid": 1, "first_block": 0, "count_block": 1},
          {"uid": 2, "first_block": 1, "count_block": 1}])");
  auto planning = parse_planning_json(json);
  CHECK_FALSE(clsc_has(validate_planning(planning).errors, "Generator 'G'"));
  CHECK(clsc_obj(json) == doctest::Approx(18.0 + 2000.0 + 67.0));
}

// ── 5./8. Validation ─────────────────────────────────────────────────

TEST_CASE("carrier link - validation rules")  // NOLINT
{
  const auto base = []
  {
    return parse_planning_json(
        clsc_planning(clsc_link_system("diesel", "1", "1")));
  };

  SUBCASE("the reference case has no carrier-link finding")
  {
    auto planning = base();
    const auto r = validate_planning(planning);
    CHECK_FALSE(clsc_has(r.errors, "DieselGeneratorLink"));
    CHECK_FALSE(clsc_has(r.warnings, "pay its fuel twice"));
  }
  SUBCASE("heat_rate must be > 0")
  {
    auto p = base();
    p.system.diesel_generator_link_array.front().heat_rate = 0.0;
    CHECK(clsc_has(validate_planning(p).errors, "'L'", "heat_rate must be"));
  }
  SUBCASE("route efficiency in (0, 1]")
  {
    for (const double eff : {0.0, 1.5}) {
      auto p = base();
      p.system.diesel_node_array.push_back({{.uid = Uid {2}, .name = "t"}});
      p.system.diesel_route_array = {
          {
              .uid = Uid {1},
              .name = "R",
              .diesel_node_a = Uid {2},
              .diesel_node_b = Uid {1},
              .efficiency = eff,
          },
      };
      CHECK(clsc_has(validate_planning(p).errors, "DieselRoute 'R'", "(0, 1]"));
    }
  }
  SUBCASE("two links of one carrier on one unit")
  {
    auto p = base();
    auto second = p.system.diesel_generator_link_array.front();
    second.uid = Uid {2};
    second.name = "L2";
    p.system.diesel_generator_link_array.push_back(second);
    p.system.generator_array.front().fuel_schedule = {
        {.stage = 1, .fuel_carrier = "diesel"},
    };
    CHECK(clsc_has(validate_planning(p).errors, "two diesel links", "'L2'"));
  }
  SUBCASE("an LNG terminal and a carrier link active together")
  {
    auto p = base();
    p.system.lng_terminal_array = {
        {
            .uid = Uid {1},
            .name = "T",
            .generators = {{.generator = Name {"G"}, .heat_rate = 0.18}},
        },
    };
    CHECK(clsc_has(
        validate_planning(p).errors, "LngTerminal 'T'", "DieselGeneratorLink"));
    // Disjoint activity: accepted.
    p.system.lng_terminal_array.front().active = std::vector<IntBool> {0};
    CHECK_FALSE(clsc_has(validate_planning(p).errors, "LngTerminal 'T'"));
  }
  SUBCASE("a priced Generator.fuel on a linked unit is an error")
  {
    // The link pays the fuel on its supplies; Fuel.price · heat_rate on
    // the dispatch column would pay it again (was only a warning).
    for (const std::string_view c : {"diesel", "fuel_oil", "firewood"}) {
      CAPTURE(c);
      auto p =
          parse_planning_json(clsc_planning(clsc_link_system(c, "1", "1")));
      p.system.fuel_array = {{.uid = Uid {1}, .name = "f", .price = 5.0}};
      p.system.generator_array.front().fuel = SingleId {Name {"f"}};
      CHECK(clsc_has(validate_planning(p).errors, "pay its fuel twice"));
    }
  }
  SUBCASE("a priced fuel_per_block fuel on a linked unit is an error")
  {
    // Before: fuel_per_block was not looked at (no finding at all).
    auto p = base();
    p.system.fuel_array = {
        {.uid = Uid {1}, .name = "free"},
        {.uid = Uid {2}, .name = "priced", .price = 5.0},
    };
    p.system.generator_array.front().fuel_per_block =
        std::vector<std::vector<Uid>> {{Uid {1}}};
    CHECK_FALSE(clsc_has(validate_planning(p).errors, "pay its fuel twice"));
    p.system.generator_array.front().fuel_per_block =
        std::vector<std::vector<Uid>> {{Uid {2}}};
    CHECK(clsc_has(
        validate_planning(p).errors, "'priced' (fuel_per_block)", "twice"));
  }
  SUBCASE("an unpriced Generator.fuel (emission data only) is fine")
  {
    auto p = base();
    p.system.fuel_array = {{.uid = Uid {1}, .name = "f", .price = 0.0}};
    p.system.generator_array.front().fuel = SingleId {Name {"f"}};
    CHECK_FALSE(clsc_has(validate_planning(p).errors, "pay its fuel twice"));
  }
  SUBCASE("the multi-link error names every carrier family")
  {
    auto p = base();
    p.system.coal_node_array = {{{.uid = Uid {1}, .name = "cp"}}};
    p.system.coal_generator_link_array = {
        {
            .uid = Uid {1},
            .name = "LC",
            .generator = Name {"G"},
            .coal_node = SingleId {Uid {1}},
            .heat_rate = 0.5,
        },
    };
    CHECK(clsc_has(validate_planning(p).errors,
                   "diesel / fuel oil / coal / firewood"));
  }
}

// ── (a) Stock carried across SDDP phases ──────────────────────────────

namespace
{

/// Two 1-h stages (one per phase with @p phases), 20 MW load each; a
/// unit at 0.25 per MWh draws from a tank of 6 holding no supply:
/// 5 + 5 needed, 4 short = 16 MWh at the 1000 $/MWh backup → 16000.
std::string clsc_carry_json(std::string_view p,
                            std::string_view tank_array,
                            bool phases)
{
  const std::string system = std::format(
      R"({{
    "name": "carry",
    "bus_array": [{{"uid": 1, "name": "B"}}],
    "demand_array": [{{"uid": 1, "name": "D", "bus": "B", "lmin": 20,
                      "lmax": 20}}],
    "generator_array": [
      {{"uid": 1, "name": "G", "bus": "B", "pmax": 200, "capacity": 200,
        "gcost": 0}},
      {{"uid": 2, "name": "backup", "bus": "B", "pmax": 200,
        "capacity": 200, "gcost": 1000}}],
    "{0}_node_array": [{{"uid": 1, "name": "plant"}}],
    "{1}": [{{"uid": 1, "name": "tank", "{0}_node": "plant", "emin": 0,
               "emax": 10, "eini": 6, "capacity": 10,
               "use_state_variable": true, "daily_cycle": false}}],
    "{0}_generator_link_array": [{{"uid": 1, "name": "L", "generator": "G",
                                  "{0}_node": "plant", "heat_rate": 0.25}}]
  }})",
      p,
      tank_array);
  return clsc_planning(
      system,
      R"([{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}])",
      R"([{"uid": 1, "first_block": 0, "count_block": 1},
          {"uid": 2, "first_block": 1, "count_block": 1}])",
      phases ? R"(,
    "phase_array": [{"uid": 1, "first_stage": 0, "count_stage": 1},
                    {"uid": 2, "first_stage": 1, "count_stage": 1}])"
             : "");
}

double clsc_carry_sddp(const std::string& json)
{
  PlanningLP plp(parse_planning_json(json));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 10;
  opts.convergence_tol = 1.0e-9;
  opts.stationary_tol = 0.0;
  opts.apertures = std::vector<Uid> {};
  opts.enable_api = false;
  SDDPMethod sddp(plp, opts);
  const auto results = sddp.solve();
  if (!results.has_value() || results->empty()) {
    return std::numeric_limits<double>::quiet_NaN();
  }
  CHECK(results->back().lower_bound
        == doctest::Approx(results->back().upper_bound).epsilon(1e-6));
  return results->back().upper_bound;
}

}  // namespace

TEST_CASE("carrier stock - tank / stockpile carried across SDDP phases")
// NOLINT
{
  struct Family
  {
    std::string_view prefix;
    std::string_view tank_array;
  };
  for (const auto& f :
       {
           Family {.prefix = "diesel", .tank_array = "diesel_tank_array"},
           Family {.prefix = "fuel_oil", .tank_array = "fuel_oil_tank_array"},
           Family {.prefix = "coal", .tank_array = "coal_stockpile_array"},
       })
  {
    CAPTURE(f.prefix);
    const double mono =
        clsc_obj(clsc_carry_json(f.prefix, f.tank_array, /*phases=*/false));
    CHECK(mono == doctest::Approx(16000.0));
    // Phase 2 must start from the stage-1 closing stock (1), not from
    // eini again (that would cost 0) nor a free initial stock.
    CHECK(clsc_carry_sddp(
              clsc_carry_json(f.prefix, f.tank_array, /*phases=*/true))
          == doctest::Approx(16000.0));
  }
}

// ── (b) A cargo window spanning a stage and a phase boundary ─────────

TEST_CASE("carrier supply - cargo window across a stage and phase boundary")
// NOLINT
{
  // Four 1-h blocks, two stages of two blocks, one phase per stage.  A
  // 30 m³ cargo at 10 m³/h arriving at hour 1 unloads over blocks 2, 3,
  // 4: 10 m³/h each, split across the stage / phase boundary.
  const std::string system = R"({
    "name": "cargo",
    "bus_array": [{"uid": 1, "name": "B"}],
    "demand_array": [{"uid": 1, "name": "D", "bus": "B", "lmax": 1}],
    "generator_array": [{"uid": 1, "name": "G", "bus": "B", "pmax": 10,
                         "capacity": 10, "gcost": 1}],
    "diesel_node_array": [{"uid": 1, "name": "port"}],
    "diesel_tank_array": [{"uid": 1, "name": "tank", "diesel_node": "port",
                           "emin": 0, "emax": 100, "eini": 0,
                           "capacity": 100}],
    "diesel_supply_array": [{"uid": 1, "name": "ship", "diesel_node": "port",
      "cost": 500,
      "arrivals": [{"name": "c1", "cargo": 30, "arrival": 1,
                    "unloading_rate": 10}]}]
  })";
  const auto json =
      clsc_planning(system,
                    R"([{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1},
          {"uid": 3, "duration": 1}, {"uid": 4, "duration": 1}])",
                    R"([{"uid": 1, "first_block": 0, "count_block": 2},
          {"uid": 2, "first_block": 2, "count_block": 2}])",
                    R"(,
    "phase_array": [{"uid": 1, "first_stage": 0, "count_stage": 1},
                    {"uid": 2, "first_stage": 1, "count_stage": 1}])");
  PlanningLP plp(parse_planning_json(json));
  const auto& phases = plp.systems().front();
  REQUIRE(phases.size() == 2);
  std::vector<double> injected;
  for (const auto& sys_lp : phases) {
    const auto& li = sys_lp.linear_interface();
    const auto lo = li.get_col_low();
    const auto hi = li.get_col_upp();
    const auto& sc = sys_lp.system_context();
    const auto& supply =
        sc.element<DieselSupplyLP>(DieselSupplyLPSId {Uid {1}});
    for (const auto& stage : sys_lp.phase().stages()) {
      const auto& cols =
          supply.flow_cols_at(sys_lp.scene().scenarios().front(), stage);
      for (const auto& block : stage.blocks()) {
        const auto col = cols.at(block.uid());
        CHECK(lo[col] == doctest::Approx(hi[col]));
        injected.push_back(lo[col]);
      }
    }
  }
  REQUIRE(injected.size() == 4);
  CHECK(injected[0] == doctest::Approx(0.0));
  CHECK(injected[1] == doctest::Approx(10.0));
  CHECK(injected[2] == doctest::Approx(10.0));
  CHECK(injected[3] == doctest::Approx(10.0));
}

// ── (f) Unused carrier arrays change nothing ──────────────────────────

TEST_CASE("carrier arrays - an unused carrier changes no LP entry")  // NOLINT
{
  // A plain electric case, and the same case with every carrier family
  // present but out of service and unlinked: the LP (sizes, bounds,
  // costs, every coefficient) must be identical.
  constexpr std::string_view electric = R"(
    "bus_array": [{"uid": 1, "name": "B"}],
    "demand_array": [{"uid": 1, "name": "D", "bus": "B", "lmax": 50}],
    "generator_array": [
      {"uid": 1, "name": "G1", "bus": "B", "pmax": 30, "capacity": 30,
       "gcost": 10},
      {"uid": 2, "name": "G2", "bus": "B", "pmax": 40, "capacity": 40,
       "gcost": 30}],
    "battery_array": [{"uid": 1, "name": "bat", "bus": "B", "emax": 20,
                       "capacity": 20, "pmax_charge": 10,
                       "pmax_discharge": 10}])";
  const auto with = [&](std::string_view extra)
  {
    return clsc_planning(
        std::format(R"({{"name": "e", {}{}}})", electric, extra),
        R"([{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}])",
        R"([{"uid": 1, "first_block": 0, "count_block": 2}])");
  };
  const auto base = clsc_lp_digest(with(""));
  CHECK(base == clsc_lp_digest(with(R"(,
    "diesel_node_array": [], "diesel_generator_link_array": [],
    "fuel_oil_node_array": [], "coal_node_array": [],
    "firewood_node_array": [])")));
  CHECK(base == clsc_lp_digest(with(R"(,
    "diesel_node_array": [{"uid": 1, "name": "dn", "active": 0}],
    "diesel_tank_array": [{"uid": 1, "name": "dt", "diesel_node": "dn",
                           "emax": 5, "active": 0}],
    "diesel_supply_array": [{"uid": 1, "name": "ds", "diesel_node": "dn",
                             "fmax": 1, "active": 0}],
    "fuel_oil_node_array": [{"uid": 1, "name": "fn", "active": 0}],
    "fuel_oil_supply_array": [{"uid": 1, "name": "fs",
                               "fuel_oil_node": "fn", "fmax": 1,
                               "active": 0}],
    "coal_node_array": [{"uid": 1, "name": "cn", "active": 0}],
    "coal_supply_array": [{"uid": 1, "name": "cs", "coal_node": "cn",
                           "fmax": 1, "active": 0}])")));
}

// ── Coal grade with a partial emission table ─────────────────────────

namespace
{

/// 30 MW load (lmin = lmax) burnt by G (VOM 2) from one graded yard
/// (20 GJ/t, supply 40 $/t) at 10 GJ/MWh: 15 t of coal, 660 $ before
/// emissions.  Zones: CO₂ 10 $/t, SO₂ 100 $/t, CH₄ 100 $/t.
/// @p grade_factors / @p fuel_factors are the grade's and the link
/// fuel's `emission_factors` arrays.
std::string clsc_grade_system(std::string_view grade_factors,
                              std::string_view fuel_factors)
{
  return std::format(
      R"({{
    "name": "grade_partial",
    "emission_array": [{{"uid": 1, "name": "co2"}}, {{"uid": 2, "name": "so2"}},
                       {{"uid": 3, "name": "ch4"}}],
    "emission_zone_array": [
      {{"uid": 1, "name": "zc", "emissions": [{{"emission": "co2"}}],
        "price": 10}},
      {{"uid": 2, "name": "zs", "emissions": [{{"emission": "so2"}}],
        "price": 100}},
      {{"uid": 3, "name": "zm", "emissions": [{{"emission": "ch4"}}],
        "price": 100}}],
    "fuel_array": [{{"uid": 1, "name": "cf", "emission_factors": {}}}],
    "bus_array": [{{"uid": 1, "name": "B"}}],
    "demand_array": [{{"uid": 1, "name": "D", "bus": "B", "lmin": 30,
                      "lmax": 30}}],
    "generator_array": [{{"uid": 1, "name": "G", "bus": "B", "pmax": 200,
                         "capacity": 200, "gcost": 2}}],
    "coal_grade_array": [{{"uid": 1, "name": "g", "heating_value": 20,
                          "emission_factors": {}}}],
    "coal_node_array": [{{"uid": 1, "name": "plant", "grade": "g"}}],
    "coal_supply_array": [{{"uid": 1, "name": "s", "coal_node": "plant",
                           "fmax": 1000, "cost": 40}}],
    "coal_generator_link_array": [{{"uid": 1, "name": "L", "generator": "G",
      "coal_node": "plant", "heat_rate": 10, "fuel": "cf"}}]
  }})",
      fuel_factors,
      grade_factors);
}

}  // namespace

TEST_CASE("carrier link - coal grade with a partial factor table")  // NOLINT
{
  SUBCASE("grade lists only SO2: CO2 comes from the link fuel")
  {
    // 15 t · 2.0 tCO₂/t · 10 = 300; 15 t · 0.02 tSO₂/t · 100 = 30.
    // Before the fix the grade table replaced the link's: CO₂ = 0 (690).
    const auto system =
        clsc_grade_system(R"([{"emission": "so2", "combustion": 0.02}])",
                          R"([{"emission": "co2", "combustion": 2.0}])");
    CHECK(clsc_obj(clsc_planning(system)) == doctest::Approx(990.0));
  }
  SUBCASE("grade CO2 + link upstream CH4: both, once")
  {
    // CO₂ from the grade 15 · 1.9 · 10 = 285; CH₄ upstream from the link
    // fuel 15 · 0.01 · 100 = 15 (before: 0, the grade table hid it).
    const auto system = clsc_grade_system(
        R"([{"emission": "co2", "combustion": 1.9}])",
        R"([{"emission": "ch4", "combustion": 0, "upstream": 0.01}])");
    CHECK(clsc_obj(clsc_planning(system)) == doctest::Approx(960.0));
  }
  SUBCASE("a pollutant in both tables: the grade wins, counted once")
  {
    // 15 · 1.9 · 10 = 285, not 285 + 300.
    const auto system =
        clsc_grade_system(R"([{"emission": "co2", "combustion": 1.9}])",
                          R"([{"emission": "co2", "combustion": 2.0}])");
    CHECK(clsc_obj(clsc_planning(system)) == doctest::Approx(945.0));
  }
}

// ── Own-source suppression is per pollutant and per zone ─────────────

namespace
{

/// The emission sources of @p system after the expansions PlanningLP
/// runs, in order.  Two CO₂ zones `z1` and `z2` (both cover the bus) and
/// a NOx tag are declared; @p system adds the generator data.
System clsc_expanded(std::string_view system_body)
{
  const auto json = clsc_planning(std::format(R"({{
    "name": "own_zone",
    "emission_array": [{{"uid": 1, "name": "co2"}}, {{"uid": 2, "name": "nox"}}],
    "emission_zone_array": [
      {{"uid": 1, "name": "z1", "emissions": [{{"emission": "co2"}},
                                             {{"emission": "nox"}}]}},
      {{"uid": 2, "name": "z2", "emissions": [{{"emission": "co2"}}]}}],
    "bus_array": [{{"uid": 1, "name": "B"}}],
    "demand_array": [{{"uid": 1, "name": "D", "bus": "B", "lmax": 10}}],
    "generator_array": [{{"uid": 1, "name": "G", "bus": "B", "pmax": 200,
                         "capacity": 200, "gcost": 0}}]{}
  }})",
                                              system_body));
  auto sys = parse_planning_json(json).system;
  sys.fold_legacy_fuel_emission_factors();
  sys.expand_fuel_emission_sources();
  sys.expand_link_emission_sources();
  sys.expand_emission_sources();
  sys.fold_legacy_emission_rate();
  sys.expand_lng_plant_emission_sources();
  sys.expand_gas_turbine_emission_sources();
  return sys;
}

/// Number of expanded sources whose name contains @p tag in zone uid @p z.
std::size_t clsc_count(const System& sys, std::string_view tag, Uid z)
{
  return static_cast<std::size_t>(std::ranges::count_if(
      sys.emission_source_array,
      [&](const EmissionSource& es)
      { return es.name.contains(tag) && es.zone == SingleId {z}; }));
}

constexpr std::string_view clsc_own_co2_z1 = R"(,
    "emission_source_array": [{"uid": 9, "name": "G_own", "generator": "G",
      "zone": "z1", "emission": "co2", "rate": 0.5}])";
constexpr std::string_view clsc_own_nox = R"(,
    "emission_source_array": [{"uid": 9, "name": "G_own", "generator": "G",
      "zone": "z1", "emission": "nox", "rate": 0.001}])";

}  // namespace

TEST_CASE(  // NOLINT
    "carrier link - an own source suppresses only its pollutant and zone")
{
  const std::string diesel = R"(,
    "fuel_array": [{"uid": 1, "name": "dsl",
      "emission_factors": [{"emission": "co2", "combustion": 2.68}]}],
    "diesel_node_array": [{"uid": 1, "name": "dp"}],
    "diesel_generator_link_array": [{"uid": 1, "name": "LD",
      "generator": "G", "diesel_node": "dp", "heat_rate": 0.25,
      "fuel": "dsl"}])";
  const std::string gas = R"(,
    "gas_node_array": [{"uid": 1, "name": "T"}],
    "gas_turbine_array": [{"uid": 1, "name": "GT", "generator": "G",
                           "gas_node": "T", "heat_rate": 0.2}])";
  const std::string lng = R"(,
    "lng_terminal_array": [{"uid": 1, "name": "LT", "emax": 100,
      "eini": 50, "generators": [{"generator": "G", "heat_rate": 0.18}]}])";

  SUBCASE("link CO2: an own CO2 source in z1 leaves the z2 link source")
  {
    // Before: the z1 source suppressed the link's CO2 everywhere.
    const auto sys = clsc_expanded(diesel + std::string {clsc_own_co2_z1});
    CHECK(clsc_count(sys, "via_LD", Uid {1}) == 0);
    CHECK(clsc_count(sys, "via_LD", Uid {2}) == 1);
  }
  SUBCASE("gas turbine CO2: a NOx-only source does not suppress it")
  {
    // Before: any non-link source (NOx) of the unit dropped its gas CO2.
    const auto sys = clsc_expanded(gas + std::string {clsc_own_nox});
    CHECK(clsc_count(sys, "via_gas", Uid {1}) == 1);
    CHECK(clsc_count(sys, "via_gas", Uid {2}) == 1);
  }
  SUBCASE("gas turbine CO2: an own CO2 source suppresses its zone only")
  {
    const auto sys = clsc_expanded(gas + std::string {clsc_own_co2_z1});
    CHECK(clsc_count(sys, "via_gas", Uid {1}) == 0);
    CHECK(clsc_count(sys, "via_gas", Uid {2}) == 1);
  }
  SUBCASE("gas turbine CO2: a Fuel with only NOx factors does not suppress")
  {
    // Before: any factor of the unit's Fuel (here NOx only) dropped its
    // gas CO2.
    auto with_fuel = parse_planning_json(clsc_planning(std::format(R"({{
    "name": "fuel_nox",
    "emission_array": [{{"uid": 1, "name": "co2"}}, {{"uid": 2, "name": "nox"}}],
    "emission_zone_array": [{{"uid": 1, "name": "z1",
      "emissions": [{{"emission": "co2"}}]}}],
    "fuel_array": [{{"uid": 1, "name": "ng",
      "emission_factors": [{{"emission": "nox", "combustion": 0.001}}]}}],
    "bus_array": [{{"uid": 1, "name": "B"}}],
    "demand_array": [{{"uid": 1, "name": "D", "bus": "B", "lmax": 10}}],
    "generator_array": [{{"uid": 1, "name": "G", "bus": "B", "pmax": 200,
                         "capacity": 200, "gcost": 0, "fuel": "ng"}}]{}
  }})",
                                                                   gas)))
                         .system;
    with_fuel.expand_fuel_emission_sources();
    with_fuel.expand_gas_turbine_emission_sources();
    CHECK(clsc_count(with_fuel, "via_gas", Uid {1}) == 1);
  }
  SUBCASE("LNG plant CO2: a NOx-only source does not suppress it")
  {
    const auto sys = clsc_expanded(lng + std::string {clsc_own_nox});
    CHECK(clsc_count(sys, "via_lng", Uid {1}) == 1);
    CHECK(clsc_count(sys, "via_lng", Uid {2}) == 1);
  }
  SUBCASE("LNG plant CO2: an own CO2 source suppresses its zone only")
  {
    const auto sys = clsc_expanded(lng + std::string {clsc_own_co2_z1});
    CHECK(clsc_count(sys, "via_lng", Uid {1}) == 0);
    CHECK(clsc_count(sys, "via_lng", Uid {2}) == 1);
  }
}

// ── Up-reserve activation energy of a carrier-fuelled unit (#1214) ────

namespace
{

/// 10 MW load and a 5 MW up-reserve requirement on the free unit G,
/// whose provision carries @p rp_extra.  @p fuel_side is the JSON of the
/// unit's fuel path (node + supply at 800 $/unit + link or turbine with
/// heat rate 0.25: 200 $/MWh of fuel, VOM 0).
std::string clsc_reserve_system(std::string_view fuel_side,
                                std::string_view rp_extra)
{
  return std::format(
      R"({{
    "name": "srmc",
    "bus_array": [{{"uid": 1, "name": "B"}}],
    "demand_array": [{{"uid": 1, "name": "D", "bus": "B", "lmax": 10}}],
    "generator_array": [{{"uid": 1, "name": "G", "bus": "B", "pmax": 200,
                         "capacity": 200, "gcost": 0}}],
    "reserve_zone_array": [{{"uid": 1, "name": "z", "urreq": 5,
                            "urcost": 1.0e4}}],
    "reserve_provision_array": [{{"uid": 1, "name": "rp", "generator": "G",
      "reserve_zones": ["z"], "urmax": 50, "ur_provision_factor": 1,
      "urcost": 0{}}}],
    {}
  }})",
      rp_extra,
      fuel_side);
}

std::string clsc_link_fuel_side(std::string_view p)
{
  return std::format(
      R"("{0}_node_array": [{{"uid": 1, "name": "plant"}}],
    "{0}_supply_array": [{{"uid": 1, "name": "s", "{0}_node": "plant",
                          "fmax": 1000, "cost": 800}}],
    "{0}_generator_link_array": [{{"uid": 1, "name": "L", "generator": "G",
                                  "{0}_node": "plant", "heat_rate": 0.25}}])",
      p);
}

constexpr std::string_view clsc_gas_turbine_fuel_side =
    R"("gas_node_array": [{"uid": 1, "name": "T", "pmin": 30, "pmax": 70}],
    "gas_supply_array": [{"uid": 1, "name": "S", "gas_node": "T",
                          "fmax": 1000, "cost": 800}],
    "gas_turbine_array": [{"uid": 1, "name": "GT", "generator": "G",
                           "gas_node": "T", "heat_rate": 0.25}])";

}  // namespace

TEST_CASE(  // NOLINT
    "carrier link - up-reserve activation energy pays the carrier fuel")
{
  // Energy: 10 MW · 0.25 · 800 = 2000.  γ = 0.5 of the 5 MW up reserve
  // is deployed at the unit's SRMC; the SRMC of a carrier-fuelled unit
  // holds no fuel (VOM 0 here), so the deployed fuel 0.5 · 0.25 · 5 =
  // 0.625 units is drawn from the node: + 0.625 · 800 = 500.  Before the
  // fix the activation adder read the fuel-less SRMC: 2000.
  const auto gamma = std::string_view {R"(, "ur_activation_factor": 0.5)"};
  for (const std::string_view p : {"diesel", "fuel_oil", "firewood"}) {
    CAPTURE(p);
    const auto side = clsc_link_fuel_side(p);
    CHECK(clsc_obj(clsc_planning(clsc_reserve_system(side, "")))
          == doctest::Approx(2000.0));
    CHECK(clsc_obj(clsc_planning(clsc_reserve_system(side, gamma)))
          == doctest::Approx(2500.0));
    // An explicit activation cost is the whole price of the deployed
    // energy: no fuel drawn for it (2000 + 0.5 · 10 · 5 = 2025).
    CHECK(clsc_obj(clsc_planning(
              clsc_reserve_system(side,
                                  R"(, "ur_activation_factor": 0.5,
                 "ur_activation_cost": 10)")))
          == doctest::Approx(2025.0));
  }
  SUBCASE("gas turbine")
  {
    CHECK(clsc_obj(clsc_planning(
              clsc_reserve_system(clsc_gas_turbine_fuel_side, "")))
          == doctest::Approx(2000.0));
    CHECK(clsc_obj(clsc_planning(
              clsc_reserve_system(clsc_gas_turbine_fuel_side, gamma)))
          == doctest::Approx(2500.0));
  }
}
