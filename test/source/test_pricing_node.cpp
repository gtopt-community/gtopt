// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_pricing_node.cpp
 * @brief     Pricing nodes (Pnode / CEN "barra de transferencia"):
 *            Bus.pricing_node / pricing_node_key and the element
 *            pricing_node reference — JSON round trip, validation, battery
 *            and data-center expansion, and the LP is identical with or
 *            without the metadata.
 */

#include <algorithm>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/json/json_battery.hpp>
#include <gtopt/json/json_bus.hpp>
#include <gtopt/json/json_datacenter.hpp>
#include <gtopt/json/json_demand.hpp>
#include <gtopt/json/json_generator.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

namespace pricing_node_test
{
namespace
{

/// Three-bus DC case.  @p meta adds the pricing-node metadata: bus 1 is an
/// explicit pricing node, bus 2 one by default (key only, field unset),
/// bus 3 is explicitly not; g3 (at bus 3) is priced at bus 2.
/// @p g3_node overrides the pricing node of g3 (raw JSON value).
std::string case_json(bool meta, std::string_view g3_node = "2")
{
  const auto pn = [meta](std::string_view key) -> std::string
  {
    return meta ? std::format(R"(, "pricing_node": true,
                   "pricing_node_key": "{}")",
                              key)
                : std::string {};
  };
  // Bus 2 carries only the key: an unset pricing_node means true.
  const std::string key_only =
      meta ? R"(, "pricing_node_key": "A.JAHUEL______220")" : "";
  const std::string not_pn = meta ? R"(, "pricing_node": false)" : "";
  const std::string g3_meta =
      meta ? std::format(R"(, "pricing_node": {})", g3_node) : std::string {};
  const std::string d_meta = meta ? R"(, "pricing_node": "b1")" : "";
  return std::string {R"({
  "options": {
    "annual_discount_rate": 0.0,
    "model_options": {
      "use_single_bus": false, "use_kirchhoff": true,
      "scale_objective": 1, "demand_fail_cost": 1000
    }
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 2}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
    "scenario_array": [{"uid": 1, "probability_factor": 1}]
  },
  "system": {
    "name": "pnode",
    "bus_array": [
      {"uid": 1, "name": "b1", "voltage": 220)"}
  + pn("QUILLOTA______220") + R"(},
      {"uid": 2, "name": "b2", "voltage": 220)"
      + key_only + R"(},
      {"uid": 3, "name": "b3", "voltage": 110)"
      + not_pn + R"(}
    ],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": 30, "pmax": 200},
      {"uid": 3, "name": "g3", "bus": 3, "gcost": 20, "pmax": 80)"
      + g3_meta + R"(}
    ],
    "demand_array": [
      {"uid": 1, "name": "d2", "bus": 2, "lmax": 150)"
      + d_meta + R"(}
    ],
    "line_array": [
      {"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2,
       "reactance": 0.05, "tmax_ab": 300, "tmax_ba": 300},
      {"uid": 2, "name": "l32", "bus_a": 3, "bus_b": 2,
       "reactance": 0.05, "tmax_ab": 300, "tmax_ba": 300}
    ]
  }
})";
}

struct LpImage
{
  std::size_t ncols {};
  std::size_t nrows {};
  std::vector<double> col_low {};
  std::vector<double> col_upp {};
  std::vector<double> row_low {};
  std::vector<double> row_upp {};
  std::vector<double> cost {};
  double obj {};
};

LpImage build_and_solve(bool meta)
{
  auto planning =
      daw::json::from_json<Planning>(case_json(meta), StrictParsePolicy);
  const auto vr = validate_planning(planning);
  REQUIRE(vr.ok());
  const PlanningOptionsLP options_lp(planning.options);
  SimulationLP simulation_lp(planning.simulation, options_lp);
  SystemLP system_lp(planning.system, simulation_lp);
  auto&& lp = system_lp.linear_interface();
  LpImage img;
  img.ncols = lp.get_numcols();
  img.nrows = lp.get_numrows();
  const auto to_vec = [](auto&& span)
  { return std::vector<double>(span.begin(), span.end()); };
  img.col_low = to_vec(lp.get_col_low_raw());
  img.col_upp = to_vec(lp.get_col_upp_raw());
  img.row_low = to_vec(lp.get_row_low_raw());
  img.row_upp = to_vec(lp.get_row_upp_raw());
  img.cost = to_vec(lp.get_col_cost_raw());
  REQUIRE(lp.resolve().has_value());
  REQUIRE(lp.is_optimal());
  img.obj = lp.get_obj_value();
  return img;
}

[[nodiscard]] bool any_contains(const std::vector<std::string>& msgs,
                                std::string_view needle)
{
  return std::ranges::any_of(
      msgs, [needle](const std::string& m) { return m.contains(needle); });
}

}  // namespace
}  // namespace pricing_node_test

using namespace pricing_node_test;

TEST_CASE(
    "Pricing node fields are optional and not written when unset")  // NOLINT
{
  const auto bus = daw::json::from_json<Bus>(R"({"uid": 1, "name": "b"})");
  CHECK_FALSE(bus.pricing_node.has_value());
  CHECK_FALSE(bus.pricing_node_key.has_value());
  CHECK_FALSE(daw::json::to_json(bus).contains("pricing_node"));

  const auto gen =
      daw::json::from_json<Generator>(R"({"uid": 1, "name": "g", "bus": 1})");
  CHECK_FALSE(gen.pricing_node.has_value());
  CHECK_FALSE(daw::json::to_json(gen).contains("pricing_node"));
}

TEST_CASE("Pricing node JSON round trip")  // NOLINT
{
  SUBCASE("bus")
  {
    const auto bus = daw::json::from_json<Bus>(
        R"({"uid": 7, "name": "aj220", "pricing_node": true,
            "pricing_node_key": "A.JAHUEL______220"})");
    CHECK(bus.pricing_node.value_or(false));
    CHECK(bus.pricing_node_key.value_or("") == "A.JAHUEL______220");
    const auto again = daw::json::from_json<Bus>(daw::json::to_json(bus));
    CHECK(again.pricing_node == bus.pricing_node);
    CHECK(again.pricing_node_key == bus.pricing_node_key);
  }
  SUBCASE("generator by uid, demand by name")
  {
    const auto gen = daw::json::from_json<Generator>(
        R"({"uid": 1, "name": "g", "bus": 3, "pricing_node": 2})");
    REQUIRE(gen.pricing_node.has_value());
    CHECK(std::get<Uid>(gen.pricing_node.value_or(SingleId {Uid {0}}))
          == Uid {2});
    const auto g2 = daw::json::from_json<Generator>(daw::json::to_json(gen));
    CHECK(g2.pricing_node == gen.pricing_node);

    const auto dem = daw::json::from_json<Demand>(
        R"({"uid": 1, "name": "d", "bus": 3, "pricing_node": "b2"})");
    REQUIRE(dem.pricing_node.has_value());
    CHECK(std::get<Name>(dem.pricing_node.value_or(SingleId {Name {}}))
          == "b2");
    const auto d2 = daw::json::from_json<Demand>(daw::json::to_json(dem));
    CHECK(d2.pricing_node == dem.pricing_node);
  }
  SUBCASE("battery and data center")
  {
    const auto bat = daw::json::from_json<Battery>(
        R"({"uid": 1, "name": "x", "bus": 3, "pricing_node": 2})");
    CHECK(daw::json::from_json<Battery>(daw::json::to_json(bat)).pricing_node
          == bat.pricing_node);
    const auto dc = daw::json::from_json<DataCenter>(
        R"({"uid": 1, "name": "x", "bus": 3, "pricing_node": "b2"})");
    CHECK(daw::json::from_json<DataCenter>(daw::json::to_json(dc)).pricing_node
          == dc.pricing_node);
  }
}

TEST_CASE("Pricing node validation")  // NOLINT
{
  SUBCASE("valid metadata: no error, no pricing-node warning")
  {
    auto planning = daw::json::from_json<Planning>(case_json(/*meta=*/true),
                                                   StrictParsePolicy);
    const auto vr = validate_planning(planning);
    CHECK(vr.ok());
    CHECK_FALSE(any_contains(vr.warnings, "pricing_node"));
  }
  SUBCASE("unknown bus is an error")
  {
    auto planning = daw::json::from_json<Planning>(
        case_json(/*meta=*/true, "99"), StrictParsePolicy);
    const auto vr = validate_planning(planning);
    CHECK_FALSE(vr.ok());
    CHECK(any_contains(vr.errors, "pricing_node uid=99 is not a bus"));
  }
  SUBCASE("bus that is not a pricing node is a warning")
  {
    auto planning = daw::json::from_json<Planning>(
        case_json(/*meta=*/true, "3"), StrictParsePolicy);
    const auto vr = validate_planning(planning);
    CHECK(vr.ok());
    CHECK(any_contains(vr.warnings,
                       "has pricing_node = false (not a pricing node)"));
  }
  SUBCASE("unset Bus.pricing_node means true: no warning")
  {
    auto planning = daw::json::from_json<Planning>(case_json(/*meta=*/false),
                                                   StrictParsePolicy);
    // No bus carries the field: every bus is a pricing node, so pricing
    // g3 at its own bus 3 is fine.
    planning.system.generator_array[1].pricing_node = SingleId {Uid {3}};
    REQUIRE_FALSE(planning.system.bus_array[2].pricing_node.has_value());
    const auto vr = validate_planning(planning);
    CHECK(vr.ok());
    CHECK_FALSE(any_contains(vr.warnings, "pricing_node"));
  }
  SUBCASE("shared key is fine, key on a non-pricing bus is a warning")
  {
    auto planning = daw::json::from_json<Planning>(case_json(/*meta=*/true),
                                                   StrictParsePolicy);
    planning.system.bus_array[1].pricing_node_key = "QUILLOTA______220";
    planning.system.bus_array[2].pricing_node_key = "LOOSE";
    const auto vr = validate_planning(planning);
    CHECK(vr.ok());
    // Two bus sections of one billing bar share its key: no warning.
    CHECK_FALSE(any_contains(vr.warnings, "QUILLOTA______220"));
    CHECK(any_contains(vr.warnings,
                       "'LOOSE' is set but the bus has pricing_node = false"));
  }
}

TEST_CASE("Battery and data-center expansion carry the pricing node")  // NOLINT
{
  System system;
  system.bus_array = {
      {.uid = Uid {1}, .name = "b1", .pricing_node = true},
      {.uid = Uid {2}, .name = "b2"},
  };
  system.battery_array = {
      {
          .uid = Uid {1},
          .name = "bat1",
          .bus = Uid {2},
          .pricing_node = Uid {1},
          .emax = 100.0,
          .pmax_charge = 10.0,
          .pmax_discharge = 10.0,
      },
  };
  system.expand_batteries();
  REQUIRE(system.generator_array.size() == 1);
  REQUIRE(system.demand_array.size() == 1);
  CHECK(system.generator_array.front().pricing_node == OptSingleId {Uid {1}});
  CHECK(system.demand_array.front().pricing_node == OptSingleId {Uid {1}});

  system.datacenter_array = {
      {
          .uid = Uid {1},
          .name = "dc",
          .bus = Uid {2},
          .pricing_node = Name {"b1"},
          .cohort_array = {{.uid = Uid {1}, .name = "c1", .capacity = 5.0}},
      },
  };
  system.expand_datacenters();
  REQUIRE(system.demand_array.size() == 2);
  CHECK(system.demand_array.back().pricing_node == OptSingleId {Name {"b1"}});
}

TEST_CASE("Pricing node metadata leaves the LP unchanged")  // NOLINT
{
  const auto plain = build_and_solve(/*meta=*/false);
  const auto meta = build_and_solve(/*meta=*/true);
  CHECK(plain.ncols == meta.ncols);
  CHECK(plain.nrows == meta.nrows);
  CHECK(plain.col_low == meta.col_low);
  CHECK(plain.col_upp == meta.col_upp);
  CHECK(plain.row_low == meta.row_low);
  CHECK(plain.row_upp == meta.row_upp);
  CHECK(plain.cost == meta.cost);
  CHECK(plain.obj == doctest::Approx(meta.obj));
}
