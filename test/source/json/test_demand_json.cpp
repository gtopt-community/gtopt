#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/json/json_demand.hpp>

#include "../require_value.hpp"

using namespace gtopt;

TEST_CASE("Demand daw json test")
{
  using gtopt::Uid;

  const std::string_view json_data = R"({
    "uid":5,
    "name":"GUACOLDA",
    "bus":10,
    "capacity":300
    })";

  gtopt::Demand dem = daw::json::from_json<gtopt::Demand>(json_data);

  REQUIRE(dem.uid == 5);
  REQUIRE(dem.name == "GUACOLDA");
  REQUIRE(std::get<Uid>(dem.bus) == 10);
  if (dem.capacity) {
    REQUIRE(std::get<double>(dem.capacity.value()) == doctest::Approx(300));
  }
}

TEST_CASE("Demand daw json test 2")
{
  const std::string_view json_data = R"({
    "uid":5,
    "name":"GUACOLDA",
    "bus":10,
    "capacity":300
    })";

  gtopt::Demand dem = daw::json::from_json<gtopt::Demand>(json_data);

  REQUIRE(dem.uid == 5);
  REQUIRE(dem.name == "GUACOLDA");

  REQUIRE(std::get<gtopt::Uid>(dem.bus) == 10);
  if (dem.capacity) {
    REQUIRE(std::get<double>(dem.capacity.value()) == doctest::Approx(300));
  }
}

TEST_CASE("Demand daw json test 3")
{
  using gtopt::Name;

  const std::string_view json_data = R"({
    "uid":5,
    "name":"GUACOLDA",
    "bus":"GOLDA",
    "capacity":300
    })";

  gtopt::Demand dem = daw::json::from_json<gtopt::Demand>(json_data);

  REQUIRE(dem.uid == 5);
  REQUIRE(dem.name == "GUACOLDA");
  REQUIRE(std::get<Name>(dem.bus) == "GOLDA");
  if (dem.capacity) {
    REQUIRE(std::get<double>(dem.capacity.value()) == doctest::Approx(300));
  }
}

TEST_CASE("Demand daw json test 4")
{
  std::string_view json_data = R"([{
    "uid":5,
    "name":"CRUCERO",
    "active": [0,0,1,1],
    "bus":"GOLDA"
    },{
    "uid":10,
    "name":"PTOMONTT",
    "bus":"GOLDA",
    }])";

  std::vector<gtopt::Demand> demand_a =
      daw::json::from_json_array<gtopt::Demand>(json_data);

  REQUIRE(demand_a[0].uid == 5);
  REQUIRE(demand_a[0].name == "CRUCERO");

  REQUIRE(demand_a[1].uid == 10);
  REQUIRE(demand_a[1].name == "PTOMONTT");

  using gtopt::False;
  using gtopt::True;

  const std::vector<gtopt::IntBool> empty;
  const std::vector<gtopt::IntBool> active = {False, False, True, True};

  REQUIRE(
      std::get<std::vector<gtopt::IntBool>>(demand_a[0].active.value_or(empty))
      == active);
}

TEST_CASE("Demand zip parses, defaults to a fixed PQ load, round-trips")
{
  const std::string_view json_data = R"({
    "uid": 7,
    "name": "d_zip",
    "bus": 1,
    "lmax": 100,
    "zip": {"pz": 0.3, "pi": 0.2, "pp": 0.5, "qz": 0.1, "qi": 0.4, "qp": 0.5}
  })";

  const auto dem = daw::json::from_json<gtopt::Demand>(json_data);
  const auto& zip = gtopt::test_support::require_value(dem.zip);
  CHECK(zip.pz == doctest::Approx(0.3));
  CHECK(zip.pi == doctest::Approx(0.2));
  CHECK(zip.pp == doctest::Approx(0.5));
  CHECK(zip.qz == doctest::Approx(0.1));
  CHECK(zip.qi == doctest::Approx(0.4));
  CHECK(zip.qp == doctest::Approx(0.5));

  const auto roundtrip =
      daw::json::from_json<gtopt::Demand>(daw::json::to_json(dem));
  const auto& rt_zip = gtopt::test_support::require_value(roundtrip.zip);
  CHECK(rt_zip.pz == doctest::Approx(0.3));
  CHECK(rt_zip.qp == doctest::Approx(0.5));
}

TEST_CASE("Demand zip: empty object is all-zero (fixed PQ), absent is nullopt")
{
  const auto empty_zip = daw::json::from_json<gtopt::Demand>(R"({
    "uid": 7,
    "name": "d_zip0",
    "bus": 1,
    "zip": {}
  })");
  const auto& ez = gtopt::test_support::require_value(empty_zip.zip);
  CHECK(ez.pz == 0.0);
  CHECK(ez.pi == 0.0);
  CHECK(ez.pp == 0.0);
  CHECK(ez.qz == 0.0);
  CHECK(ez.qi == 0.0);
  CHECK(ez.qp == 0.0);

  const auto no_zip = daw::json::from_json<gtopt::Demand>(R"({
    "uid": 7,
    "name": "d_plain",
    "bus": 1
  })");
  CHECK_FALSE(no_zip.zip.has_value());
}
