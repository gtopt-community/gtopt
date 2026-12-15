// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>

#include <doctest/doctest.h>
#include <gtopt/json/json_ammonia_storage.hpp>
#include <gtopt/json/json_battery.hpp>
#include <gtopt/json/json_commodity_storage.hpp>
#include <gtopt/json/json_hydrogen_storage.hpp>
#include <gtopt/json/json_lng_terminal.hpp>
#include <gtopt/json/json_reservoir.hpp>
#include <gtopt/json/json_thermal_storage.hpp>

using namespace gtopt;

TEST_CASE("energy_equivalent_factor JSON - Reservoir canonical key")  // NOLINT
{
  const auto r = daw::json::from_json<Reservoir>(
      R"({"uid": 1, "name": "r", "junction": 1,
          "energy_equivalent_factor": 420.5})");
  CHECK(r.energy_equivalent_factor.value_or(-1.0) == doctest::Approx(420.5));
}

TEST_CASE(
    "energy_equivalent_factor JSON - mean_production_factor alias")  // NOLINT
{
  SUBCASE("Reservoir")
  {
    const auto r = daw::json::from_json<Reservoir>(
        R"({"uid": 1, "name": "r", "junction": 1, "eini": 10,
            "mean_production_factor": 3.5, "emax": 99})");
    CHECK(r.energy_equivalent_factor.value_or(-1.0) == doctest::Approx(3.5));
    // The fields around the alias keep their positions.
    CHECK(r.eini.value_or(-1.0) == doctest::Approx(10.0));
    CHECK(r.name == "r");
  }
  SUBCASE("LngTerminal")
  {
    const auto t = daw::json::from_json<LngTerminal>(
        R"({"uid": 2, "name": "lng", "mean_production_factor": 6.25,
            "generators": [{"generator": 3, "heat_rate": 0.2}]})");
    CHECK(t.energy_equivalent_factor.value_or(-1.0) == doctest::Approx(6.25));
    REQUIRE(t.generators.size() == 1);
    CHECK(t.generators[0].heat_rate == doctest::Approx(0.2));
  }
  SUBCASE("unset stays unset")
  {
    const auto r = daw::json::from_json<Reservoir>(
        R"({"uid": 1, "name": "r", "junction": 1})");
    CHECK_FALSE(r.energy_equivalent_factor.has_value());
  }
}

TEST_CASE("energy_equivalent_factor JSON - both keys is an error")  // NOLINT
{
  CHECK_THROWS_AS(std::ignore = daw::json::from_json<Reservoir>(
                      R"({"uid": 1, "name": "r", "junction": 1,
                          "energy_equivalent_factor": 1.0,
                          "mean_production_factor": 2.0})"),
                  std::invalid_argument);
  CHECK_THROWS_AS(std::ignore = daw::json::from_json<LngTerminal>(
                      R"({"uid": 1, "name": "t",
                          "energy_equivalent_factor": 1.0,
                          "mean_production_factor": 2.0})"),
                  std::invalid_argument);
}

TEST_CASE(
    "energy_equivalent_factor JSON - round trip emits canonical key")  // NOLINT
{
  const auto r = daw::json::from_json<Reservoir>(
      R"({"uid": 1, "name": "r", "junction": 1,
          "mean_production_factor": 7.0})");
  const auto out = daw::json::to_json(r);
  CHECK(out.find("energy_equivalent_factor") != std::string::npos);
  CHECK(out.find("mean_production_factor") == std::string::npos);
  const auto back = daw::json::from_json<Reservoir>(out);
  CHECK(back.energy_equivalent_factor.value_or(-1.0) == doctest::Approx(7.0));
}

TEST_CASE("energy_equivalent_factor JSON - storage elements")  // NOLINT
{
  const auto b = daw::json::from_json<Battery>(
      R"({"uid": 1, "name": "b", "energy_equivalent_factor": 0.9})");
  CHECK(b.energy_equivalent_factor.value_or(-1.0) == doctest::Approx(0.9));
  const auto ts = daw::json::from_json<ThermalStorage>(
      R"({"uid": 1, "name": "t", "energy_equivalent_factor": 0.4})");
  CHECK(ts.energy_equivalent_factor.value_or(-1.0) == doctest::Approx(0.4));
  const auto hs = daw::json::from_json<HydrogenStorage>(
      R"({"uid": 1, "name": "h", "energy_equivalent_factor": 0.55})");
  CHECK(hs.energy_equivalent_factor.value_or(-1.0) == doctest::Approx(0.55));
  const auto as = daw::json::from_json<AmmoniaStorage>(
      R"({"uid": 1, "name": "a", "energy_equivalent_factor": 0.3})");
  CHECK(as.energy_equivalent_factor.value_or(-1.0) == doctest::Approx(0.3));
  const auto cs = daw::json::from_json<CommodityStorage>(
      R"({"uid": 1, "name": "c", "energy_equivalent_factor": 2.0})");
  CHECK(cs.energy_equivalent_factor.value_or(-1.0) == doctest::Approx(2.0));
  // Round trip keeps the value.
  const auto b2 = daw::json::from_json<Battery>(daw::json::to_json(b));
  CHECK(b2.energy_equivalent_factor.value_or(-1.0) == doctest::Approx(0.9));
}
