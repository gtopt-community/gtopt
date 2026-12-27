// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_uc_idle_provider.cpp
 * @brief     User constraint on an element whose unit is out of service over
 *            a whole stage of a multi-stage LP
 * @date      2026-12-26
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A reserve or inertia provision, the offtake of a fuel, the flows of a
 * converter and the emissions of a source have no column at a stage where
 * their unit has none.  The term of the user constraint is 0 there and the
 * row is built with the other terms.  The build used to stop with "has no
 * LP column" when an earlier stage of the same LP had the column.
 */

#include <cstddef>
#include <format>
#include <stdexcept>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>

#include "sddp_engine_test_options.hpp"

using namespace gtopt;

namespace
{

/// No phases (one LP), one stage per phase, and two stages in the first
/// phase.
constexpr std::string_view one_lp;
constexpr std::string_view phase_per_stage = R"js(
    "phase_array": [ { "uid": 1, "first_stage": 0, "count_stage": 1 },
                     { "uid": 2, "first_stage": 1, "count_stage": 1 },
                     { "uid": 3, "first_stage": 2, "count_stage": 1 } ],)js";
constexpr std::string_view phase_of_two = R"js(
    "phase_array": [ { "uid": 1, "first_stage": 0, "count_stage": 2 },
                     { "uid": 2, "first_stage": 2, "count_stage": 1 } ],)js";

/// Unit g2 out of service in stage 2.
constexpr std::string_view g2_out = R"("pmax": [[100], [0], [100]])";
constexpr std::string_view g2_inactive = R"("active": [1, 0, 1])";
constexpr std::string_view g2_in = R"("pmax": 100)";

/// Three stages of one 1 h block, load 50 MW: g1 10 USD/MWh, g2 20 USD/MWh,
/// unserved energy 1000 USD/MWh.
[[nodiscard]] std::string idle_json(std::string_view phases,
                                    std::string_view g2,
                                    std::string_view elements,
                                    std::string_view expression)
{
  return std::format(R"js({{
  "options": {{
    "annual_discount_rate": 0.0,
    "constraint_mode": "strict",
    "model_options": {{ "use_single_bus": true, "scale_objective": 1,
                        "demand_fail_cost": 1000, "lp_reduction": true }}
  }},
  "simulation": {{ {}
    "block_array": [ {{ "uid": 1, "duration": 1 }},
                     {{ "uid": 2, "duration": 1 }},
                     {{ "uid": 3, "duration": 1 }} ],
    "stage_array": [
      {{ "uid": 1, "first_block": 0, "count_block": 1 }},
      {{ "uid": 2, "first_block": 1, "count_block": 1 }},
      {{ "uid": 3, "first_block": 2, "count_block": 1 }}
    ],
    "scenario_array": [ {{ "uid": 1 }} ]
  }},
  "system": {{
    "name": "uc_idle_provider",
    "bus_array": [ {{ "uid": 1, "name": "b1" }} ],
    "demand_array": [ {{ "uid": 1, "name": "d1", "bus": 1, "lmax": 50 }} ],
    "generator_array": [
      {{ "uid": 1, "name": "g1", "bus": 1, "gcost": 10, "capacity": 100 }},
      {{ "uid": 2, "name": "g2", "bus": 1, "gcost": 20, "capacity": 100,
         {} }}
    ],
    {}
    "user_constraint_array": [
      {{ "uid": 1, "name": "uc", "expression": "{}" }} ]
  }}
}})js",
                     phases,
                     g2,
                     elements,
                     expression);
}

/// 5 MW of up and down reserve (shortage 100 USD/MWh) given by g2.
[[nodiscard]] std::string reserve(std::string_view requirement,
                                  std::string_view limits,
                                  std::string_view zone_active = "1")
{
  return std::format(R"js(
    "reserve_zone_array": [ {{ "uid": 1, "name": "z", "active": {}, {} }} ],
    "reserve_provision_array": [ {{ "uid": 1, "name": "rp",
        "generator": "g2", "reserve_zones": [1], {} }} ],)js",
                     zone_active,
                     requirement,
                     limits);
}

constexpr std::string_view up_requirement = R"("urreq": 5, "urcost": 100)";
constexpr std::string_view dn_requirement = R"("drreq": 5, "drcost": 100)";
constexpr std::string_view both_limits = R"("urmax": 50, "drmax": 50)";

[[nodiscard]] double lp_cost(const std::string& json)
{
  PlanningLP plp(parse_planning_json(json));
  REQUIRE(plp.resolve().has_value());
  return plp.systems().front().front().linear_interface().get_obj_value();
}

[[nodiscard]] double sddp_cost(const std::string& json)
{
  PlanningLP plp(parse_planning_json(json));
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 3;
  SDDPMethod sddp(plp, opts);
  const auto results = sddp.solve();
  REQUIRE(results.has_value());
  REQUIRE_FALSE(results->empty());
  return results->back().upper_bound;
}

[[nodiscard]] std::size_t zero_capacity_drops(const PlanningLP& plp)
{
  const auto counts = plp.simulation().dropped_term_counts();
  const auto it = counts.find("uc");
  if (it == counts.end()) {
    return 0;
  }
  const auto kind = it->second.find("zero capacity");
  return kind == it->second.end() ? 0 : kind->second;
}

}  // namespace

TEST_CASE(  // NOLINT
    "UC idle provider: reserve of a unit out for a stage is 0, row kept")
{
  // `r + g1 <= 40`.  With g2: r = 5 MW, g1 = 35 MW, g2 = 15 MW: 650 USD.
  // Without g2 the row is `g1 <= 40`: 400 USD + 10 MWh unserved
  // (10 000 USD) + 5 MW of reserve short (500 USD) = 10 900 USD.  A lost
  // row would give 1 000 USD there.
  constexpr double expected = 650.0 + 10900.0 + 650.0;
  struct Item
  {
    std::string_view direction;
    std::string_view requirement;
  };
  for (const auto& item :
       {
           Item {.direction = "up", .requirement = up_requirement},
           Item {.direction = "dn", .requirement = dn_requirement},
       })
  {
    for (const auto g2 : {g2_out, g2_inactive}) {
      CAPTURE(item.direction);
      CAPTURE(g2);
      const auto elements = reserve(item.requirement, both_limits);
      const auto expression = std::format(
          "reserve_provision('rp').{} + generator('g1').generation"
          " <= 40",
          item.direction);
      CHECK(lp_cost(idle_json(one_lp, g2, elements, expression))
            == doctest::Approx(expected));
      CHECK(sddp_cost(idle_json(phase_per_stage, g2, elements, expression))
            == doctest::Approx(expected));
      CHECK(sddp_cost(idle_json(phase_of_two, g2, elements, expression))
            == doctest::Approx(expected));
    }
  }
}

TEST_CASE(  // NOLINT
    "UC idle provider: reserve maximum or factor 0 over a stage is 0")
{
  // Stage 2: g2 generates but gives no reserve.  `g1 <= 40`: 400 + 200 USD
  // + 500 USD of reserve short = 1 100 USD.
  constexpr double expected = 650.0 + 1100.0 + 650.0;
  for (const std::string_view limits :
       {
           R"("urmax": [[50], [0], [50]])",
           R"("urmax": 50, "ur_provision_factor": [[1], [0], [1]])",
       })
  {
    CAPTURE(limits);
    const auto elements = reserve(up_requirement, limits);
    constexpr std::string_view expression =
        "reserve_provision('rp').up + generator('g1').generation <= 40";
    CHECK(lp_cost(idle_json(one_lp, g2_in, elements, expression))
          == doctest::Approx(expected));
    CHECK(sddp_cost(idle_json(phase_per_stage, g2_in, elements, expression))
          == doctest::Approx(expected));
  }
}

TEST_CASE("UC idle provider: drop counted as zero capacity")  // NOLINT
{
  // Single term, sum(...) and the other classes that follow a unit.
  struct Item
  {
    std::string_view g2;
    std::string elements;
    std::string_view expression;
  };
  constexpr std::string_view inertia = R"js(
    "inertia_zone_array": [ {{ "uid": 1, "name": "iz", "requirement": 5,
                               "cost": 100 }} ],
    "inertia_provision_array": [ {{ "uid": 1, "name": "ip",
        "generator": "g2", "inertia_zones": [1], "provision_factor": 2,
        "provision_max": {} }} ],)js";
  constexpr std::string_view fuel = R"js(
    "fuel_array": [ { "uid": 1, "name": "f", "price": 3 } ],
    "fuel_group_array": [ { "uid": 1, "name": "fg", "fuels": ["f"] } ],)js";
  constexpr std::string_view g2_fuel =
      R"("pmax": [[100], [0], [100]], "fuel": "f", "heat_rate": 2)";
  constexpr std::string_view emission = R"js(
    "emission_array": [ {{ "uid": 1, "name": "co2" }} ],
    "emission_zone_array": [ {{ "uid": 1, "name": "ez", "price": 1,
                                "emissions": [ {{ "emission": "co2" }} ] }} ],
    "emission_source_array": [ {{ "uid": 1, "name": "es", "zone": "ez",
        "emission": "co2", "generator": "g2", "rate": {} }} ],)js";
  constexpr std::string_view converter = R"js(
    "battery_array": [ { "uid": 1, "name": "bat", "emin": 0, "emax": 100,
                         "eini": 0, "capacity": 100 } ],
    "converter_array": [ { "uid": 1, "name": "cv", "battery": "bat",
        "generator": "g2", "demand": "d1", "capacity": 100 } ],)js";

  for (const auto& item :
       {
           Item {.g2 = g2_out,
                 .elements = reserve(up_requirement, both_limits),
                 .expression = "reserve_provision('rp').up <= 30"},
           Item {.g2 = g2_out,
                 .elements = reserve(up_requirement, both_limits),
                 .expression = "sum(reserve_provision('rp').up) <= 30"},
           Item {.g2 = g2_out,
                 .elements = std::format(inertia, "5"),
                 .expression = "inertia_provision('ip').prov <= 30"},
           Item {.g2 = g2_in,
                 .elements = std::format(inertia, "[[5], [0], [5]]"),
                 .expression = "inertia_provision('ip').prov <= 30"},
           Item {.g2 = g2_fuel,
                 .elements = std::string {fuel},
                 .expression = "fuel('f').offtake <= 1000"},
           Item {.g2 = g2_fuel,
                 .elements = std::string {fuel},
                 .expression = "fuel_group('fg').offtake <= 1000"},
           Item {.g2 = g2_out,
                 .elements = std::format(emission, "0.5"),
                 .expression = "emission_source('es').emissions <= 1000"},
           Item {.g2 = g2_in,
                 .elements = std::format(emission, "[0.5, 0, 0.5]"),
                 .expression = "emission_source('es').emissions <= 1000"},
           Item {.g2 = g2_out,
                 .elements = std::string {converter},
                 .expression = "converter('cv').discharge <= 30"},
       })
  {
    CAPTURE(item.expression);
    CAPTURE(item.g2);
    PlanningLP plp(parse_planning_json(
        idle_json(one_lp, item.g2, item.elements, item.expression)));
    CHECK(zero_capacity_drops(plp) == 1);
    CHECK(plp.resolve().has_value());
  }
}

TEST_CASE("UC idle provider: wrong references stay errors")  // NOLINT
{
  // The unit can give reserve in stage 2, but the zone is inactive there.
  CHECK_THROWS_WITH_AS(PlanningLP(parse_planning_json(idle_json(
                           one_lp,
                           g2_in,
                           reserve(up_requirement, both_limits, "[1, 0, 1]"),
                           "reserve_provision('rp').up <= 30"))),
                       doctest::Contains("registration / scope mismatch"),
                       std::runtime_error);
  for (const std::string_view expression :
       {
           "reserve_provision('nope').up <= 30",
           "reserve_provision('rp').upp <= 30",
       })
  {
    CAPTURE(expression);
    CHECK_THROWS_AS(
        PlanningLP(parse_planning_json(idle_json(
            one_lp, g2_out, reserve(up_requirement, both_limits), expression))),
        std::runtime_error);
  }
}
