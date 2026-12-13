// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_geo_metadata.cpp
 * @brief     Optional geographic metadata (WGS84 lat / lon, line
 *            waypoints of points and towers): JSON round trip, validation,
 *            and the LP is identical with or without it.
 */

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/geo_point.hpp>
#include <gtopt/json/json_battery.hpp>
#include <gtopt/json/json_bus.hpp>
#include <gtopt/json/json_capacitor.hpp>
#include <gtopt/json/json_demand.hpp>
#include <gtopt/json/json_generator.hpp>
#include <gtopt/json/json_geo_point.hpp>
#include <gtopt/json/json_junction.hpp>
#include <gtopt/json/json_line.hpp>
#include <gtopt/json/json_line_dlr.hpp>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/json/json_reservoir.hpp>
#include <gtopt/json/json_turbine.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

namespace geo_metadata_test
{
namespace
{

/// Two-bus DC case; @p geo = true adds every geo field the contract has.
std::string case_json(bool geo)
{
  const std::string bus1 =
      geo ? R"(, "lat": -33.4489, "lon": -70.6693)" : std::string {};
  const std::string bus2 =
      geo ? R"(, "lat": -36.8201, "lon": -73.0444)" : std::string {};
  const std::string point =
      geo ? R"(, "lat": -35.0, "lon": -71.5)" : std::string {};
  const std::string route = geo
      ? R"(, "waypoints": [{"lat": -34.5, "lon": -71.0},
                      {"lat": -35.2, "lon": -71.6, "kind": "tower",
                       "name": "T-101", "elevation": 512.0,
                       "structure_type": "22AD+3", "attachment": 21.5,
                       "structure_height": 38.0},
                      {"lat": -35.9, "lon": -72.2}])"
      : std::string {};
  return R"({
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
    "name": "geo",
    "bus_array": [
      {"uid": 1, "name": "scl", "voltage": 220)"
      + bus1 + R"(},
      {"uid": 2, "name": "ccp", "voltage": 220)"
      + bus2 + R"(}
    ],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": 30, "pmax": 200)"
      + point + R"(},
      {"uid": 2, "name": "g2", "bus": 2, "gcost": 80, "pmax": 200)"
      + point + R"(}
    ],
    "demand_array": [
      {"uid": 1, "name": "d2", "bus": 2, "lmax": 150)"
      + point + R"(}
    ],
    "line_array": [
      {"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2,
       "reactance": 0.05, "tmax_ab": 100, "tmax_ba": 100)"
      + route + R"(}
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

LpImage build_and_solve(bool geo)
{
  auto planning =
      daw::json::from_json<Planning>(case_json(geo), StrictParsePolicy);
  REQUIRE(validate_planning(planning).ok());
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

}  // namespace
}  // namespace geo_metadata_test

using namespace geo_metadata_test;

TEST_CASE("GeoPoint validity helper")  // NOLINT
{
  CHECK(is_valid_geo(-33.45, -70.67));
  CHECK(is_valid_geo(GeoPoint {
      .lat = 90.0,
      .lon = -180.0,
  }));
  CHECK_FALSE(is_valid_geo(-91.0, 0.0));
  CHECK_FALSE(is_valid_geo(0.0, 180.5));
  CHECK_FALSE(is_valid_geo(GeoPoint {
      .lat = 0.0,
      .lon = -181.0,
  }));
}

TEST_CASE("Geo fields are optional and default to unset")  // NOLINT
{
  const auto bus = daw::json::from_json<Bus>(R"({"uid": 1, "name": "b"})");
  CHECK_FALSE(bus.lat.has_value());
  CHECK_FALSE(bus.lon.has_value());
  const auto line = daw::json::from_json<Line>(
      R"({"uid": 1, "name": "l", "bus_a": 1, "bus_b": 2})");
  CHECK(line.waypoints.empty());
  // Absent geo fields are not written back.
  const auto out = daw::json::to_json(bus);
  CHECK(out.find("lat") == std::string::npos);
  CHECK(out.find("lon") == std::string::npos);
  // Like the other optional arrays (fail_segments, ...), an empty route
  // is written as [] and reads back as empty.
  const auto again = daw::json::from_json<Line>(daw::json::to_json(line));
  CHECK(again.waypoints.empty());
}

TEST_CASE("Point element lat/lon JSON round trip")  // NOLINT
{
  SUBCASE("bus")
  {
    const auto bus = daw::json::from_json<Bus>(
        R"({"uid": 1, "name": "b", "lat": -33.4489, "lon": -70.6693})");
    CHECK(bus.lat.value_or(0.0) == doctest::Approx(-33.4489));
    CHECK(bus.lon.value_or(0.0) == doctest::Approx(-70.6693));
    const auto again = daw::json::from_json<Bus>(daw::json::to_json(bus));
    CHECK(again.lat == bus.lat);
    CHECK(again.lon == bus.lon);
  }
  SUBCASE("generator")
  {
    const auto gen = daw::json::from_json<Generator>(
        R"({"uid": 1, "name": "g", "bus": 1, "lat": -23.6, "lon": -70.4})");
    const auto again = daw::json::from_json<Generator>(daw::json::to_json(gen));
    CHECK(again.lat.value_or(0.0) == doctest::Approx(-23.6));
    CHECK(again.lon.value_or(0.0) == doctest::Approx(-70.4));
  }
  SUBCASE("demand")
  {
    const auto dem = daw::json::from_json<Demand>(
        R"({"uid": 1, "name": "d", "bus": 1, "lat": 10.5, "lon": 20.25})");
    const auto again = daw::json::from_json<Demand>(daw::json::to_json(dem));
    CHECK(again.lat.value_or(0.0) == doctest::Approx(10.5));
    CHECK(again.lon.value_or(0.0) == doctest::Approx(20.25));
  }
  SUBCASE("battery, capacitor, reservoir, junction, turbine")
  {
    const std::string geo = R"("lat": -40.0, "lon": -72.0)";
    const auto bat = daw::json::from_json<Battery>(
        R"({"uid": 1, "name": "x", "bus": 1, )" + geo + "}");
    const auto cap = daw::json::from_json<Capacitor>(
        R"({"uid": 1, "name": "x", "bus": 1, )" + geo + "}");
    const auto res = daw::json::from_json<Reservoir>(
        R"({"uid": 1, "name": "x", "junction": 1, )" + geo + "}");
    const auto jun = daw::json::from_json<Junction>(
        R"({"uid": 1, "name": "x", )" + geo + "}");
    const auto tur = daw::json::from_json<Turbine>(
        R"({"uid": 1, "name": "x", "generator": 1, )" + geo + "}");
    CHECK(daw::json::from_json<Battery>(daw::json::to_json(bat)).lat
          == bat.lat);
    CHECK(daw::json::from_json<Capacitor>(daw::json::to_json(cap)).lon
          == cap.lon);
    CHECK(daw::json::from_json<Reservoir>(daw::json::to_json(res)).lat
          == res.lat);
    CHECK(daw::json::from_json<Junction>(daw::json::to_json(jun)).lon
          == jun.lon);
    CHECK(daw::json::from_json<Turbine>(daw::json::to_json(tur)).lat
          == tur.lat);
    CHECK(tur.lat.value_or(0.0) == doctest::Approx(-40.0));
  }
}

TEST_CASE("Line waypoints of plain points JSON round trip")  // NOLINT
{
  const auto line = daw::json::from_json<Line>(
      R"({"uid": 1, "name": "l", "bus_a": 1, "bus_b": 2,
          "waypoints": [{"lat": -34.5, "lon": -71.0},
                    {"lat": -35.9, "lon": -72.2}]})");
  REQUIRE(line.waypoints.size() == 2);
  CHECK(line.waypoints[0].lat == doctest::Approx(-34.5));
  CHECK(line.waypoints[1].lon == doctest::Approx(-72.2));
  // A bare {lat, lon} is a plain point with every optional field unset.
  for (const auto& p : line.waypoints) {
    CHECK_FALSE(p.kind.has_value());
    CHECK_FALSE(p.name.has_value());
    CHECK_FALSE(p.elevation.has_value());
    CHECK_FALSE(p.structure_type.has_value());
    CHECK_FALSE(p.attachment.has_value());
    CHECK_FALSE(p.structure_height.has_value());
    CHECK(p.point_kind() == std::optional {GeoPointKind::point});
    CHECK_FALSE(p.is_tower());
  }
  const auto out = daw::json::to_json(line);
  CHECK(out.find("kind") == std::string::npos);
  CHECK(out.find("attachment") == std::string::npos);
  CHECK(out.find("structure") == std::string::npos);
  CHECK(out.find("elevation") == std::string::npos);
  const auto again = daw::json::from_json<Line>(out);
  CHECK(again.waypoints == line.waypoints);
}

TEST_CASE("Line waypoints of towers JSON round trip")  // NOLINT
{
  const auto line = daw::json::from_json<Line>(
      R"({"uid": 1, "name": "l", "bus_a": 1, "bus_b": 2,
          "waypoints": [{"lat": -34.5, "lon": -71.0, "kind": "tower",
                     "name": "T-1", "elevation": 120.5,
                     "structure_type": "22AD+3", "attachment": 21.5,
                     "structure_height": 38.0},
                    {"lat": -34.6, "lon": -71.1, "kind": "tower",
                     "name": "T-2"}]})",
      StrictParsePolicy);
  REQUIRE(line.waypoints.size() == 2);
  const auto& t1 = line.waypoints[0];
  CHECK(t1.is_tower());
  CHECK(t1.name.value_or("") == "T-1");
  CHECK(t1.elevation.value_or(0.0) == doctest::Approx(120.5));
  CHECK(t1.structure_type.value_or("") == "22AD+3");
  CHECK(t1.attachment.value_or(0.0) == doctest::Approx(21.5));
  CHECK(t1.structure_height.value_or(0.0) == doctest::Approx(38.0));
  const auto& t2 = line.waypoints[1];
  CHECK(t2.is_tower());
  CHECK(t2.name.value_or("") == "T-2");
  CHECK_FALSE(t2.elevation.has_value());
  CHECK_FALSE(t2.structure_type.has_value());
  CHECK_FALSE(t2.attachment.has_value());
  CHECK_FALSE(t2.structure_height.has_value());
  const auto again = daw::json::from_json<Line>(daw::json::to_json(line));
  CHECK(again.waypoints == line.waypoints);
}

TEST_CASE("Line waypoints mix points and towers")  // NOLINT
{
  const auto line = daw::json::from_json<Line>(
      R"({"uid": 1, "name": "l", "bus_a": 1, "bus_b": 2,
          "waypoints": [{"lat": -34.5, "lon": -71.0},
                    {"lat": -34.7, "lon": -71.2, "kind": "tower",
                     "name": "42", "attachment": 30},
                    {"lat": -34.9, "lon": -71.4, "kind": "point"},
                    {"lat": -35.1, "lon": -71.6, "kind": "TOWER"}]})",
      StrictParsePolicy);
  REQUIRE(line.waypoints.size() == 4);
  CHECK_FALSE(line.waypoints[0].is_tower());
  CHECK(line.waypoints[1].is_tower());
  CHECK_FALSE(line.waypoints[2].is_tower());
  CHECK(line.waypoints[2].point_kind() == std::optional {GeoPointKind::point});
  CHECK(line.waypoints[3].is_tower());  // kind names are case-insensitive
  const auto again = daw::json::from_json<Line>(daw::json::to_json(line));
  CHECK(again.waypoints == line.waypoints);
}

TEST_CASE("Line waypoint needs both lat and lon")  // NOLINT
{
  const auto parse = []
  {
    return daw::json::from_json<Line>(
        R"({"uid": 1, "name": "l", "bus_a": 1, "bus_b": 2,
            "waypoints": [{"lat": -34.5}]})",
        StrictParsePolicy);
  };
  CHECK_THROWS(static_cast<void>(parse()));
}

TEST_CASE("Line waypoints validation")  // NOLINT
{
  const auto result_for = [](const std::string& vertex)
  {
    auto json = case_json(/*geo=*/false);
    const std::string key = R"("tmax_ba": 100)";
    const auto at = json.find(key);
    REQUIRE(at != std::string::npos);
    json.insert(
        at + key.size(),
        R"(, "waypoints": [{"lat": -34.5, "lon": -71.0}, )" + vertex + "]");
    auto planning = daw::json::from_json<Planning>(json, StrictParsePolicy);
    return validate_planning(planning);
  };
  const auto errors_for = [&](const std::string& vertex)
  { return result_for(vertex).errors; };
  const auto has =
      [](const std::vector<std::string>& errs, std::string_view needle)
  {
    return std::ranges::any_of(
        errs, [&](const std::string& e) { return e.contains(needle); });
  };

  SUBCASE("valid mixed route passes")
  {
    CHECK(errors_for(R"({"lat": -35.0, "lon": -71.5, "kind": "tower",
                         "name": "T-9", "attachment": 0})")
              .empty());
  }
  SUBCASE("invalid position names the line and the index")
  {
    const auto errs = errors_for(R"({"lat": -95.0, "lon": -71.5})");
    REQUIRE(errs.size() == 1);
    CHECK(has(errs, "Line 'l12' (uid 1): waypoints[1]"));
    CHECK(has(errs, "waypoints[1]"));
    CHECK(has(errs, "invalid WGS84"));
    CHECK(errors_for(R"({"lat": -35.0, "lon": 200.0})").size() == 1);
  }
  SUBCASE("unknown kind")
  {
    const auto errs =
        errors_for(R"({"lat": -35.0, "lon": -71.5, "kind": "pole"})");
    REQUIRE(errs.size() == 1);
    CHECK(has(errs, "waypoints[1]: unknown kind 'pole'"));
    CHECK(has(errs, "point, tower"));
  }
  SUBCASE("negative attachment height")
  {
    const auto errs = errors_for(
        R"({"lat": -35.0, "lon": -71.5, "kind": "tower", "attachment": -3})");
    REQUIRE(errs.size() == 1);
    CHECK(has(errs, "waypoints[1]: attachment = -3 must be >= 0 m"));
  }
  SUBCASE("negative structure height")
  {
    const auto errs = errors_for(R"({"lat": -35.0, "lon": -71.5,
                                     "structure_height": -0.5})");
    REQUIRE(errs.size() == 1);
    CHECK(has(errs, "waypoints[1]: structure_height = -0.5 must be >= 0 m"));
  }
  SUBCASE("every problem reported")
  {
    CHECK(errors_for(R"({"lat": 91.0, "lon": 0.0, "kind": "x",
                         "attachment": -1, "structure_height": -2})")
              .size()
          == 4);
  }
  SUBCASE("attachment above the structure is a warning")
  {
    const auto r = result_for(R"({"lat": -35.0, "lon": -71.5,
                                  "kind": "tower", "attachment": 40,
                                  "structure_height": 35})");
    CHECK(r.errors.empty());
    CHECK(has(r.warnings,
              "waypoints[1]: attachment = 40 m is above "
              "structure_height = 35 m"));
    CHECK_FALSE(has(result_for(R"({"lat": -35.0, "lon": -71.5,
                                    "attachment": 20,
                                    "structure_height": 35})")
                        .warnings,
                    "attachment"));
  }
}

TEST_CASE("Bearing helpers follow the dlr2gtopt convention")  // NOLINT
{
  const GeoPoint origin {
      .lat = -34.0,
      .lon = -71.0,
  };
  const auto at = [](Real lat, Real lon)
  {
    return GeoPoint {
        .lat = lat,
        .lon = lon,
    };
  };
  CHECK(geo_bearing_deg(origin, at(-33.9, -71.0)) == doctest::Approx(0.0));
  CHECK(geo_bearing_deg(origin, at(-34.1, -71.0)) == doctest::Approx(180.0));
  CHECK(geo_bearing_deg(origin, at(-34.0, -70.9))
        == doctest::Approx(90.0).epsilon(1e-3));
  CHECK(geo_bearing_deg(origin, at(-34.0, -71.1))
        == doctest::Approx(270.0).epsilon(1e-3));
  // Axes compare modulo 180.
  CHECK(axis_angle_diff_deg(2.0, 182.0) == doctest::Approx(0.0));
  CHECK(axis_angle_diff_deg(179.0, 1.0) == doctest::Approx(2.0));
  CHECK(axis_angle_diff_deg(10.0, 100.0) == doctest::Approx(90.0));
}

TEST_CASE("DLR critical span azimuth vs route towers")  // NOLINT
{
  // Towers 1 -> 2 run due south (axis 0 deg); a plain point in between
  // does not count as a tower.
  auto planning = daw::json::from_json<Planning>(case_json(/*geo=*/false),
                                                 StrictParsePolicy);
  auto& line = planning.system.line_array.front();
  line.waypoints = {
      GeoPoint {
          .lat = -34.0,
          .lon = -71.0,
          .kind = "tower",
          .name = "T-1",
      },
      GeoPoint {
          .lat = -34.05,
          .lon = -71.3,
      },
      GeoPoint {
          .lat = -34.1,
          .lon = -71.0,
          .kind = "tower",
          .name = "T-2",
      },
  };
  const auto warnings_with = [&](OptReal azimuth, OptInt span)
  {
    line.dlr = LineDlr {
        .critical_spans = {CriticalSpan {
            .azimuth = azimuth,
            .span = span,
        }},
    };
    return validate_planning(planning).warnings;
  };
  const auto has_span_warning = [](const std::vector<std::string>& ws)
  {
    return std::ranges::any_of(ws,
                               [](const std::string& w)
                               { return w.contains("critical_spans[0]"); });
  };
  CHECK_FALSE(has_span_warning(warnings_with(3.0, 1)));
  CHECK_FALSE(has_span_warning(warnings_with(178.0, 1)));  // same axis
  CHECK_FALSE(has_span_warning(warnings_with(40.0, std::nullopt)));
  const auto off = warnings_with(40.0, 1);
  REQUIRE(has_span_warning(off));
  CHECK(std::ranges::any_of(
      off,
      [](const std::string& w)
      { return w.contains("azimuth = 40 deg differs by 40.0 deg"); }));
  const auto missing = warnings_with(0.0, 2);
  CHECK(std::ranges::any_of(
      missing,
      [](const std::string& w)
      { return w.contains("the route has no towers 2 and 3"); }));
  // The span link is metadata: it round-trips through JSON.
  const auto json = daw::json::to_json(line.dlr.value_or(LineDlr {}));
  CHECK(json.contains(R"("span":2)"));
  CHECK(daw::json::from_json<LineDlr>(json).critical_spans.front().span
        == OptInt {2});
}

TEST_CASE("Geo metadata leaves the LP unchanged")  // NOLINT
{
  const auto plain = build_and_solve(/*geo=*/false);
  const auto geo = build_and_solve(/*geo=*/true);
  CHECK(geo.ncols == plain.ncols);
  CHECK(geo.nrows == plain.nrows);
  CHECK(geo.col_low == plain.col_low);
  CHECK(geo.col_upp == plain.col_upp);
  CHECK(geo.row_low == plain.row_low);
  CHECK(geo.row_upp == plain.row_upp);
  CHECK(geo.cost == plain.cost);
  CHECK(geo.obj == doctest::Approx(plain.obj));
  // Sanity: the case is not trivial (100 MW import cap binds).
  CHECK(plain.obj > 0.0);
}
