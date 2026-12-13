// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// Tests for the opt-in build retirement of `Demand` capacity
// (`Demand.lifetime`, build_lifetime.hpp): each vintage leaves
// `capainst` — and its annuity leaves `capacost` — at the first stage
// past its lifetime.  Unset lifetime keeps today's LP (builds never
// retire).

#include <string_view>
#include <utility>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/demand_lp.hpp>
#include <gtopt/json/json_system.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

#include "json_parse_helpers.hpp"

using namespace gtopt;

namespace
{

Planning make_demand_life_planning(std::string_view planning_json,
                                   std::string_view system_json)
{
  auto planning = gtopt::test_json::planning_from_json_strict(planning_json);
  planning.system = gtopt::test_json::system_from_json_strict(system_json);
  return planning;
}

struct SolvedDemandCase
{
  Planning planning;
  PlanningOptionsLP options;
  SimulationLP simulation;
  SystemLP system;
  std::vector<double> sol;
  double obj {0.0};

  explicit SolvedDemandCase(Planning pplanning)
      : planning(std::move(pplanning))
      , options(planning.options)
      , simulation(planning.simulation, options)
      , system(planning.system, simulation)
  {
    auto&& li = system.linear_interface();
    const auto result = li.resolve();
    REQUIRE(result.has_value());
    REQUIRE(result.value() == 0);
    const auto view = li.get_col_sol();
    sol.assign(view.begin(), view.end());
    obj = li.get_obj_value();
  }

  [[nodiscard]] const DemandLP& demand(std::string_view name) const
  {
    for (const auto& d : system.elements<DemandLP>()) {
      if (d.demand().name == name) {
        return d;
      }
    }
    FAIL("no demand " << name);
    return system.elements<DemandLP>().front();
  }

  [[nodiscard]] double col_value(std::optional<ColIndex> col) const
  {
    REQUIRE(col.has_value());
    return sol[col.value_or(ColIndex {0})];
  }

  [[nodiscard]] double capainst(std::string_view name, std::size_t idx) const
  {
    const auto& stage = system.phase().stages()[idx];
    return col_value(demand(name).capacity_col_at(stage));
  }

  [[nodiscard]] double expmod(std::string_view name, std::size_t idx) const
  {
    const auto& stage = system.phase().stages()[idx];
    return col_value(demand(name).expmod_col_at(stage));
  }
};

/// Three one-year stages, undiscounted.
constexpr std::string_view three_years = R"({
  "options": {"model_options": {"scale_objective": 1, "use_single_bus": true}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 8760}, {"uid": 2, "duration": 8760},
                    {"uid": 3, "duration": 8760}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1},
                    {"uid": 2, "first_block": 1, "count_block": 1},
                    {"uid": 3, "first_block": 2, "count_block": 1}],
    "scenario_array": [{"uid": 1}],
    "annual_discount_rate": 0
  }
})";

/// A free generator and a 1 MW sink demand that must be served
/// (lmin = lmax = 1) and so needs 1 MW of built capacity every year.
/// Annuity 1 $/MW-yr in years 1-2 and 5 $/MW-yr in year 3.
constexpr std::string_view vintage_system = R"({
  "name": "demand_vintages",
  "bus_array": [{"uid": 1, "name": "b1"}],
  "generator_array": [{"uid": 1, "name": "g1", "bus": "b1",
                       "pmax": 10, "gcost": 0}],
  "demand_array": [{"uid": 1, "name": "dc", "bus": "b1", "type": "datacenter",
                    "lmin": 1, "lmax": 1, "sink_price": 0,
                    "capacity": 0, "expcap": 1, "expmod": 10,
                    "annual_capcost": [1, 1, 5]}]
})";

}  // namespace

TEST_CASE("Demand lifetime - each vintage retires after its life")  // NOLINT
{
  SUBCASE("lifetime 2: a second vintage replaces the first")
  {
    // Build 1 MW in year 1 (serves years 1-2) and 1 MW in year 2
    // (serves years 2-3): 1 + (1 + 1) + 1 = 4 $.
    auto planning = make_demand_life_planning(three_years, vintage_system);
    planning.system.demand_array.front().lifetime = 2.0;
    const SolvedDemandCase c(std::move(planning));
    CHECK(c.expmod("dc", 0) == doctest::Approx(1.0));
    CHECK(c.expmod("dc", 1) == doctest::Approx(1.0));
    CHECK(c.expmod("dc", 2) == doctest::Approx(0.0));
    CHECK(c.capainst("dc", 0) == doctest::Approx(1.0));
    CHECK(c.capainst("dc", 1) == doctest::Approx(2.0));
    CHECK(c.capainst("dc", 2) == doctest::Approx(1.0));
    CHECK(c.obj == doctest::Approx(4.0));
  }

  SUBCASE("lifetime 1: a new vintage every year")
  {
    // 1 + 1 + 5 = 7 $: the annuity is paid only while the build lives.
    auto planning = make_demand_life_planning(three_years, vintage_system);
    planning.system.demand_array.front().lifetime = 1.0;
    const SolvedDemandCase c(std::move(planning));
    CHECK(c.expmod("dc", 0) == doctest::Approx(1.0));
    CHECK(c.expmod("dc", 1) == doctest::Approx(1.0));
    CHECK(c.expmod("dc", 2) == doctest::Approx(1.0));
    CHECK(c.capainst("dc", 2) == doctest::Approx(1.0));
    CHECK(c.obj == doctest::Approx(7.0));
  }

  SUBCASE("lifetime longer than the horizon = today's LP")
  {
    auto planning = make_demand_life_planning(three_years, vintage_system);
    planning.system.demand_array.front().lifetime = 10.0;
    const SolvedDemandCase c(std::move(planning));
    CHECK(c.expmod("dc", 0) == doctest::Approx(1.0));
    CHECK(c.capainst("dc", 2) == doctest::Approx(1.0));
    CHECK(c.obj == doctest::Approx(3.0));
  }

  SUBCASE("unset lifetime: the build never retires (default)")
  {
    const SolvedDemandCase c(
        make_demand_life_planning(three_years, vintage_system));
    CHECK(c.expmod("dc", 0) == doctest::Approx(1.0));
    CHECK(c.expmod("dc", 1) == doctest::Approx(0.0));
    CHECK(c.capainst("dc", 2) == doctest::Approx(1.0));
    CHECK(c.obj == doctest::Approx(3.0));
  }
}

TEST_CASE("Demand lifetime - JSON and validation")  // NOLINT
{
  SUBCASE("JSON round trip")
  {
    const auto sys = gtopt::test_json::system_from_json_strict(R"({
      "name": "j",
      "demand_array": [{"uid": 1, "name": "d", "bus": 1, "lifetime": 5}]
    })");
    REQUIRE(sys.demand_array.size() == 1);
    CHECK(sys.demand_array.front().lifetime.value_or(0.0)
          == doctest::Approx(5.0));
    const auto plain = gtopt::test_json::system_from_json_strict(R"({
      "name": "j", "demand_array": [{"uid": 1, "name": "d", "bus": 1}]
    })");
    CHECK_FALSE(plain.demand_array.front().lifetime.has_value());
  }

  SUBCASE("lifetime <= 0 is an error")
  {
    auto planning = make_demand_life_planning(three_years, vintage_system);
    planning.system.demand_array.front().lifetime = 0.0;
    const auto r = validate_planning(planning);
    CHECK(std::ranges::any_of(
        r.errors,
        [](const std::string& e)
        { return e.contains("Demand 'dc'") && e.contains("lifetime"); }));
  }

  SUBCASE("lifetime with annual_derating is an error")
  {
    auto planning = make_demand_life_planning(three_years, vintage_system);
    auto& d = planning.system.demand_array.front();
    d.lifetime = 2.0;
    d.annual_derating = 0.01;
    const auto r = validate_planning(planning);
    CHECK(std::ranges::any_of(r.errors,
                              [](const std::string& e)
                              { return e.contains("annual_derating"); }));
  }

  SUBCASE("a valid lifetime raises no error")
  {
    auto planning = make_demand_life_planning(three_years, vintage_system);
    planning.system.demand_array.front().lifetime = 2.0;
    const auto r = validate_planning(planning);
    CHECK(std::ranges::none_of(
        r.errors, [](const std::string& e) { return e.contains("lifetime"); }));
  }

  SUBCASE("a retirement in another phase is an error")
  {
    auto planning = make_demand_life_planning(three_years, vintage_system);
    planning.system.demand_array.front().lifetime = 1.0;
    planning.simulation.phase_array = {
        {.uid = Uid {1}, .first_stage = 0, .count_stage = 1},
        {.uid = Uid {2}, .first_stage = 1, .count_stage = 2},
    };
    const auto r = validate_planning(planning);
    CHECK(std::ranges::any_of(
        r.errors,
        [](const std::string& e)
        { return e.contains("Demand 'dc'") && e.contains("same phase"); }));
  }
}
