// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_validate_carrier_gaps.cpp
 * @brief     validate_planning: carrier checks added in 1.5.0 that no test
 *            reached (coal grades / blends, cargo arrivals, generator-link
 *            and thermal-fuel references, fuel_schedule blocks)
 * @date      2026-12-16
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every SUBCASE starts from one valid case (a 30 MW load served by a
 * unit burning plain coal from one node) and breaks one rule; the error
 * must name the element and the rule.
 */

#include <algorithm>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/elastic_demand.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

namespace val_carrier_gaps_test
{

/// One stage of two 1 h blocks, one scenario.
[[nodiscard]] Simulation val_carrier_sim()
{
  return {
      .block_array =
          {
              {.uid = Uid {1}, .duration = 1.0},
              {.uid = Uid {2}, .duration = 1.0},
          },
      .stage_array =
          {
              {.uid = Uid {1}, .first_block = 0, .count_block = 2},
          },
      .scenario_array =
          {
              {.uid = Uid {1}},
          },
  };
}

/// Valid: u1 burns plain coal (0.5 t/MWh) from node "plant".
[[nodiscard]] Planning val_carrier_planning()
{
  Planning p;
  p.simulation = val_carrier_sim();
  auto& sys = p.system;
  sys.name = "carrier_gaps";
  sys.bus_array = {
      {.uid = Uid {1}, .name = "b1"},
  };
  sys.demand_array = {
      {.uid = Uid {1}, .name = "d1", .bus = Uid {1}, .capacity = 30.0},
  };
  sys.generator_array = {
      {
          .uid = Uid {1},
          .name = "u1",
          .bus = Uid {1},
          .pmin = 0.0,
          .pmax = 40.0,
          .gcost = 2.0,
          .capacity = 40.0,
      },
  };
  sys.coal_node_array = {
      {{.uid = Uid {1}, .name = "plant"}},
  };
  sys.coal_supply_array = {
      {.uid = Uid {1}, .name = "mine", .coal_node = Uid {1}, .cost = 40.0},
  };
  sys.coal_generator_link_array = {
      {
          .uid = Uid {1},
          .name = "u1_burn",
          .generator = Uid {1},
          .coal_node = SingleId {Uid {1}},
          .heat_rate = 0.5,
      },
  };
  return p;
}

/// Two graded plant nodes (sub 20 GJ/t, bit 25 GJ/t) for blend cases.
void val_carrier_add_grades(System& sys)
{
  sys.coal_grade_array = {
      {.uid = Uid {1}, .name = "sub", .heating_value = 20.0},
      {.uid = Uid {2}, .name = "bit", .heating_value = 25.0},
  };
  sys.coal_node_array = {
      {{.uid = Uid {1}, .name = "plant_sub"}, SingleId {Name {"sub"}}},
      {{.uid = Uid {2}, .name = "plant_bit"}, SingleId {Name {"bit"}}},
  };
}

[[nodiscard]] bool val_carrier_has(const ValidationResult& r,
                                   std::string_view a,
                                   std::string_view b)
{
  return std::ranges::any_of(r.errors,
                             [a, b](const std::string& m)
                             { return m.contains(a) && m.contains(b); });
}

[[nodiscard]] long val_carrier_count(const ValidationResult& r,
                                     std::string_view a)
{
  return static_cast<long>(std::ranges::count_if(
      r.errors, [a](const std::string& m) { return m.contains(a); }));
}

}  // namespace val_carrier_gaps_test

TEST_CASE("validate_planning carrier gaps: coal grades and links")  // NOLINT
{
  using namespace val_carrier_gaps_test;

  SUBCASE("the reference case validates")
  {
    auto p = val_carrier_planning();
    const auto r = validate_planning(p);
    CHECK(r.errors.empty());
  }

  SUBCASE("a grade needs heating_value > 0 and sulfur in [0, 1]")
  {
    auto p = val_carrier_planning();
    p.system.coal_grade_array = {
        {.uid = Uid {9}, .name = "bad", .heating_value = 0.0, .sulfur = 1.5},
    };
    const auto r = validate_planning(p);
    CHECK(val_carrier_has(r, "CoalGrade 'bad'", "heating_value must be > 0"));
    CHECK(val_carrier_has(r, "CoalGrade 'bad'", "sulfur must be in [0, 1]"));
  }

  SUBCASE("a coal demand on a missing node is rejected")
  {
    auto p = val_carrier_planning();
    p.system.coal_demand_array = {
        {.uid = Uid {1}, .name = "cement", .coal_node = Uid {42}},
    };
    const auto r = validate_planning(p);
    CHECK(val_carrier_has(r, "CoalDemand 'cement'", "non-existent CoalNode"));
  }

  SUBCASE("a coal link on a missing generator and fuel is rejected")
  {
    auto p = val_carrier_planning();
    auto& link = p.system.coal_generator_link_array.front();
    link.generator = Uid {99};
    link.fuel = SingleId {Name {"anthracite"}};
    const auto r = validate_planning(p);
    CHECK(val_carrier_has(
        r, "CoalGeneratorLink 'u1_burn'", "non-existent Generator"));
    CHECK(
        val_carrier_has(r, "CoalGeneratorLink 'u1_burn'", "non-existent Fuel"));
  }

  SUBCASE("a blend holds at most 8 nodes, all graded")
  {
    auto p = val_carrier_planning();
    auto& link = p.system.coal_generator_link_array.front();
    link.coal_node = {};
    link.blend.assign(9, CoalBlendShare {.coal_node = Uid {1}});
    const auto r = validate_planning(p);
    CHECK(val_carrier_has(r, "u1_burn", "at most 8 grade nodes (got 9)"));
    CHECK(val_carrier_has(r, "u1_burn", "needs a grade"));
  }

  SUBCASE("blend shares: bounds per node and the sum of minima")
  {
    auto p = val_carrier_planning();
    val_carrier_add_grades(p.system);
    auto& link = p.system.coal_generator_link_array.front();
    link.coal_node = {};
    link.heat_rate = 10.0;  // GJ/MWh
    link.blend = {
        {.coal_node = Uid {1}, .min_share = 0.7, .max_share = 0.6},
        {.coal_node = Uid {2}, .min_share = 0.5},
    };
    const auto r = validate_planning(p);
    CHECK(val_carrier_has(r, "u1_burn", "min_share <= max_share"));
    CHECK(val_carrier_has(r, "u1_burn", "min_share values add up to"));
    CHECK(val_carrier_count(r, "mixes graded and ungraded") == 0);
  }

  SUBCASE("a graded node burnt needs the grade's heating_value")
  {
    auto p = val_carrier_planning();
    p.system.coal_grade_array = {
        {.uid = Uid {3}, .name = "ash"},
    };
    p.system.coal_node_array = {
        {{.uid = Uid {1}, .name = "plant"}, SingleId {Name {"ash"}}},
    };
    const auto r = validate_planning(p);
    CHECK(val_carrier_has(r, "grade 'ash'", "has no heating_value"));
  }

  SUBCASE("max_sulfur needs graded nodes")
  {
    auto p = val_carrier_planning();
    p.system.coal_generator_link_array.front().max_sulfur = 0.01;
    const auto r = validate_planning(p);
    CHECK(val_carrier_has(r, "u1_burn", "need graded coal nodes"));
  }
}

TEST_CASE("validate_planning carrier gaps: cargo arrivals")  // NOLINT
{
  using namespace val_carrier_gaps_test;

  auto p = val_carrier_planning();
  p.system.diesel_node_array = {
      {{.uid = Uid {1}, .name = "tank"}},
  };
  p.system.diesel_supply_array = {
      {
          .uid = Uid {1},
          .name = "ship",
          .diesel_node = Uid {1},
          .cost = 800.0,
          .arrivals =
              {
                  {
                      .name = "late",
                      .cargo = 0.0,
                      .arrival = -1.0,
                      .unloading_rate = 10.0,
                      .delay = {{.scenario = Uid {1}, .hours = -2.0}},
                  },
                  {
                      .name = "fine",
                      .cargo = 100.0,
                      .arrival = 3.0,
                      .unloading_rate = 10.0,
                      .delay = {{.scenario = Uid {1}, .hours = 1.0}},
                  },
              },
      },
  };
  const auto r = validate_planning(p);
  CHECK(val_carrier_has(r, "arrival 'late'", "needs cargo > 0"));
  CHECK(val_carrier_has(r, "arrival 'late'", "negative arrival hour"));
  CHECK(val_carrier_has(r, "arrival 'late'", "negative delay in scenario 1"));
  CHECK(val_carrier_count(r, "arrival 'fine'") == 0);
}

TEST_CASE(  // NOLINT
    "validate_planning carrier gaps: link and demand references")
{
  using namespace val_carrier_gaps_test;

  SUBCASE("diesel link on a missing fuel")
  {
    auto p = val_carrier_planning();
    p.system.diesel_node_array = {
        {{.uid = Uid {1}, .name = "tank"}},
    };
    p.system.diesel_generator_link_array = {
        {
            .uid = Uid {1},
            .name = "u1_diesel",
            .generator = Uid {1},
            .diesel_node = Uid {1},
            .heat_rate = 0.25,
            .fuel = SingleId {Name {"no_such_fuel"}},
        },
    };
    const auto r = validate_planning(p);
    CHECK(val_carrier_has(
        r, "DieselGeneratorLink 'u1_diesel'", "non-existent Fuel"));
  }

  SUBCASE("firewood link on a missing generator and fuel")
  {
    auto p = val_carrier_planning();
    p.system.firewood_node_array = {
        {{.uid = Uid {1}, .name = "yard"}},
    };
    p.system.firewood_generator_link_array = {
        {
            .uid = Uid {1},
            .name = "fw",
            .generator = Uid {99},
            .firewood_node = Uid {1},
            .heat_rate = 1.2,
            .fuel = SingleId {Name {"no_such_fuel"}},
        },
    };
    const auto r = validate_planning(p);
    CHECK(val_carrier_has(
        r, "FirewoodGeneratorLink 'fw'", "non-existent Generator"));
    CHECK(
        val_carrier_has(r, "FirewoodGeneratorLink 'fw'", "non-existent Fuel"));
  }

  SUBCASE("LPG and kerosene demands: node references and the curve")
  {
    auto p = val_carrier_planning();
    p.system.lpg_demand_array = {
        {
            .uid = Uid {1},
            .name = "gas_users",
            .lpg_node = Uid {5},
            .elastic =
                ElasticDemand {
                    .reference_price = 1.0,
                    .elasticity = 0.0,
                },
        },
    };
    p.system.kerosene_demand_array = {
        {.uid = Uid {1}, .name = "stoves", .kerosene_node = Uid {6}},
    };
    const auto r = validate_planning(p);
    CHECK(val_carrier_has(r, "LpgDemand 'gas_users'", "non-existent LpgNode"));
    // the node error and the elastic-curve error
    CHECK(val_carrier_count(r, "LpgDemand 'gas_users'") >= 2);
    CHECK(val_carrier_has(
        r, "KeroseneDemand 'stoves'", "non-existent KeroseneNode"));
  }
}

TEST_CASE("validate_planning carrier gaps: fuel_schedule blocks")  // NOLINT
{
  using namespace val_carrier_gaps_test;

  SUBCASE("a block of the stage is accepted")
  {
    auto p = val_carrier_planning();
    p.system.generator_array.front().fuel_schedule = {
        {.stage = Uid {1}, .block = Uid {2}, .fuel_carrier = "coal"},
    };
    const auto r = validate_planning(p);
    CHECK(val_carrier_count(r, "fuel_schedule") == 0);
  }

  SUBCASE("a block outside the stage is rejected")
  {
    auto p = val_carrier_planning();
    p.system.generator_array.front().fuel_schedule = {
        {.stage = Uid {1}, .block = Uid {9}, .fuel_carrier = "coal"},
    };
    const auto r = validate_planning(p);
    CHECK(val_carrier_has(
        r, "Generator 'u1'", "fuel_schedule block 9 is not in stage 1"));
  }
}
