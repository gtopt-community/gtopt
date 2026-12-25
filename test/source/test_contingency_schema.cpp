// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_contingency_schema.cpp
 * @brief     Contingency element, Line post-contingency ratings and the
 *            `contingency_*` model options: JSON round trip, option
 *            parsing and validation
 */

#include <algorithm>
#include <string>
#include <string_view>

#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/contingency.hpp>
#include <gtopt/contingency_check.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_contingency.hpp>
#include <gtopt/json/json_line.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/model_options.hpp>
#include <gtopt/planning.hpp>
#include <gtopt/validate_planning.hpp>

using namespace gtopt;

namespace
{
namespace ctg_schema_test
{

std::string planning_json(std::string_view model_extra,
                          std::string_view system_extra,
                          std::string_view method = "monolithic")
{
  return std::string {R"({"options": {"method": ")"} + std::string {method}
  + R"(", "model_options": {"use_kirchhoff": true)" + std::string {model_extra}
  + R"(}},
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "bus_array": [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"}],
    "generator_array": [{"uid": 1, "name": "g1", "bus": 1, "pmax": 100,
                         "gcost": 1}],
    "demand_array": [{"uid": 1, "name": "d2", "bus": 2, "lmax": 50}],
    "line_array": [
      {"uid": 1, "name": "l1", "bus_a": 1, "bus_b": 2, "reactance": 0.1,
       "tmax_ab": 100, "tmax_ba": 100},
      {"uid": 2, "name": "l2", "bus_a": 1, "bus_b": 2, "reactance": 0.1,
       "tmax_ab": 100, "tmax_ba": 100}
    ])"
      + std::string {system_extra} + "}}";
}

bool has_error(const ValidationResult& r, std::string_view what)
{
  return std::ranges::any_of(r.errors,
                             [&](const auto& e) { return e.contains(what); });
}

}  // namespace ctg_schema_test
}  // namespace

TEST_CASE("Contingency JSON round trip")  // NOLINT
{
  constexpr std::string_view json = R"({
    "uid": 7, "name": "DC_5_6", "lines": ["l5_6a", 12],
    "rating": "lte", "penalty": 5000, "active": 1
  })";
  const auto c = daw::json::from_json<Contingency>(json);
  CHECK(c.uid == 7);
  CHECK(c.name == "DC_5_6");
  REQUIRE(c.lines.size() == 2);
  CHECK(std::get<Name>(c.lines[0]) == "l5_6a");
  CHECK(std::get<Uid>(c.lines[1]) == 12);
  CHECK(c.generators.empty());
  CHECK(c.rating.value_or("") == "lte");
  CHECK(c.penalty.value_or(0.0) == doctest::Approx(5000.0));

  const auto out = daw::json::to_json(c);
  const auto c2 = daw::json::from_json<Contingency>(out);
  CHECK(c2.uid == c.uid);
  CHECK(c2.name == c.name);
  CHECK(c2.lines == c.lines);
  CHECK(c2.rating == c.rating);
  CHECK(c2.penalty == c.penalty);
}

TEST_CASE("Line post-contingency rating fields round trip")  // NOLINT
{
  constexpr std::string_view json = R"({
    "uid": 1, "name": "l1", "bus_a": 1, "bus_b": 2,
    "ste_rating_ab": 120, "ste_rating_ba": 110,
    "lte_rating_ab": 105, "lte_rating_ba": 100, "monitored": false
  })";
  const auto line = daw::json::from_json<Line>(json);
  CHECK(line.ste_rating_ab.has_value());
  CHECK(line.lte_rating_ba.has_value());
  CHECK(line.monitored.value_or(true) == false);
  const auto out = daw::json::to_json(line);
  CHECK(out.contains("\"ste_rating_ab\""));
  CHECK(out.contains("\"lte_rating_ba\""));
  CHECK(out.contains("\"monitored\":false"));
}

TEST_CASE("contingency_array in the planning JSON and system merge")  // NOLINT
{
  auto planning = parse_planning_json(ctg_schema_test::planning_json(
      "",
      R"(, "contingency_array": [{"uid": 1, "name": "c1", "lines": ["l1"]}])"));
  REQUIRE(planning.system.contingency_array.size() == 1);
  CHECK(planning.system.contingency_array[0].name == "c1");

  // a second system file adds its own contingencies
  System extra;
  extra.contingency_array.push_back(Contingency {
      .uid = Uid {2},
      .name = "c2",
      .lines = {SingleId {Uid {2}}},
  });
  planning.system.merge(std::move(extra));
  CHECK(planning.system.contingency_array.size() == 2);
}

TEST_CASE("ContingencyConfig parses the model options")  // NOLINT
{
  SUBCASE("defaults")
  {
    const auto c = ContingencyConfig::from(ModelOptions {});
    REQUIRE(c.has_value());
    CHECK(c->mode == ContingencyMode::off);
    CHECK(c->auto_list == ContingencyAuto::none);
    CHECK(c->screening == ContingencyScreening::lazy);
    CHECK(c->rating == ContingencyRating::ste);
    CHECK(c->penalty == doctest::Approx(0.0));
    CHECK(c->tolerance == doctest::Approx(0.1));
    CHECK(c->max_rows_per_round == 5);
    CHECK(c->max_rounds == 20);
    CHECK(c->lodf_threshold == doctest::Approx(1e-4));
    CHECK(c->islanding == ContingencyIslanding::skip);
    CHECK(c->corrective_minutes == doctest::Approx(0.0));
    CHECK(c->post_rating == ContingencyRating::ste);
  }
  SUBCASE("corrective NTSyCS options")
  {
    ModelOptions mo;
    mo.contingency_mode = "corrective";
    mo.contingency_auto = "all";
    mo.contingency_rating = "ste";
    const auto market = ContingencyConfig::from(mo);
    REQUIRE(market.has_value());
    CHECK(market->mode == ContingencyMode::corrective);
    CHECK(market->auto_list == ContingencyAuto::all);
    CHECK(market->post_rating == ContingencyRating::ste);

    mo.contingency_corrective_minutes = 15.0;
    const auto ntsycs = ContingencyConfig::from(mo);
    REQUIRE(ntsycs.has_value());
    CHECK(ntsycs->corrective_minutes == doctest::Approx(15.0));
    CHECK(ntsycs->post_rating == ContingencyRating::lte);

    mo.contingency_post_rating = "normal";
    const auto explicit_post = ContingencyConfig::from(mo);
    REQUIRE(explicit_post.has_value());
    CHECK(explicit_post->post_rating == ContingencyRating::normal);

    mo.contingency_islanding = "shed";
    const auto shed = ContingencyConfig::from(mo);
    REQUIRE(shed.has_value());
    CHECK(shed->islanding == ContingencyIslanding::shed);
  }
  SUBCASE("explicit values")
  {
    ModelOptions mo;
    mo.contingency_mode = "preventive";
    mo.contingency_auto = "lines";
    mo.contingency_min_kv = 220.0;
    mo.contingency_screening = "full";
    mo.contingency_rating = "lte";
    mo.contingency_penalty = 3000.0;
    mo.contingency_tolerance = 0.5;
    mo.contingency_max_rows_per_round = 2;
    mo.contingency_max_rounds = 3;
    mo.contingency_lodf_threshold = 1e-3;
    mo.contingency_islanding = "error";
    mo.contingency_phases = "all";
    const auto c = ContingencyConfig::from(mo);
    REQUIRE(c.has_value());
    CHECK(c->mode == ContingencyMode::preventive);
    CHECK(c->auto_list == ContingencyAuto::lines);
    CHECK(c->min_kv == doctest::Approx(220.0));
    CHECK(c->screening == ContingencyScreening::full);
    CHECK(c->rating == ContingencyRating::lte);
    CHECK(c->penalty == doctest::Approx(3000.0));
    CHECK(c->max_rows_per_round == 2);
    CHECK(c->max_rounds == 3);
    CHECK(c->islanding == ContingencyIslanding::error);
  }
  SUBCASE("reserved and invalid values are rejected clearly")
  {
    const auto err = [](auto set)
    {
      ModelOptions mo;
      set(mo);
      const auto c = ContingencyConfig::from(mo);
      REQUIRE_FALSE(c.has_value());
      return c.error();
    };
    CHECK(err([](ModelOptions& m) { m.contingency_islanding = "shed"; })
              .contains("corrective"));
    CHECK(err([](ModelOptions& m) { m.contingency_mode = "on"; })
              .contains("contingency_mode"));
    CHECK(err([](ModelOptions& m) { m.contingency_auto = "branches"; })
              .contains("contingency_auto"));
    CHECK(err([](ModelOptions& m) { m.contingency_rating = "emergency"; })
              .contains("contingency_rating"));
    CHECK(err([](ModelOptions& m) { m.contingency_post_rating = "emergency"; })
              .contains("contingency_post_rating"));
    CHECK(err([](ModelOptions& m) { m.contingency_copy = "dense_ptdf"; })
              .contains("contingency_copy"));
    CHECK(err([](ModelOptions& m) { m.contingency_corrective_minutes = -5.0; })
              .contains("contingency_corrective_minutes"));
    CHECK(err([](ModelOptions& m) { m.contingency_penalty = -1.0; })
              .contains("contingency_penalty"));
    CHECK(err([](ModelOptions& m) { m.contingency_max_rows_per_round = 0; })
              .contains("max_rows_per_round"));
    CHECK(err([](ModelOptions& m) { m.contingency_phases = "hourly"; })
              .contains("contingency_phases"));
  }
  SUBCASE("rating names")
  {
    ContingencyRating r {};
    CHECK(parse_rating("normal", r));
    CHECK(r == ContingencyRating::normal);
    CHECK(rating_name(ContingencyRating::lte) == "lte");
    CHECK_FALSE(parse_rating("STE", r));
  }
}

TEST_CASE("Contingency validation")  // NOLINT
{
  using ctg_schema_test::has_error;
  using ctg_schema_test::planning_json;

  SUBCASE("a valid explicit list passes")
  {
    auto p = parse_planning_json(planning_json(
        R"(, "contingency_mode": "preventive")",
        R"(, "contingency_array": [{"uid": 1, "name": "c1", "lines": [1]}])"));
    const auto r = validate_planning(p);
    CHECK_FALSE(has_error(r, "Contingency"));
    CHECK_FALSE(has_error(r, "contingency"));
  }
  SUBCASE("unknown line, empty lines, generators, rating, penalty")
  {
    auto p = parse_planning_json(
        planning_json(R"(, "contingency_mode": "preventive")",
                      R"(, "contingency_array": [
          {"uid": 1, "name": "c_unknown", "lines": ["nope"]},
          {"uid": 2, "name": "c_empty"},
          {"uid": 3, "name": "c_gen", "lines": ["l1"], "generators": ["g1"]},
          {"uid": 6, "name": "c_bad_gen", "generators": ["nope"]},
          {"uid": 4, "name": "c_rating", "lines": ["l1"], "rating": "x"},
          {"uid": 5, "name": "c_pen", "lines": ["l1"], "penalty": -2}])"));
    const auto r = validate_planning(p);
    CHECK(has_error(r, "Contingency 'c_unknown': unknown line 'nope'"));
    CHECK(has_error(r, "Contingency 'c_empty': 'lines' is empty"));
    CHECK(has_error(r, "Contingency 'c_gen': generator contingencies"));
    CHECK(has_error(r, "Contingency 'c_bad_gen': unknown generator 'nope'"));
    CHECK(has_error(r, "Contingency 'c_rating': rating must be"));
    CHECK(has_error(r, "Contingency 'c_pen': penalty must be"));
  }
  SUBCASE("non-monolithic methods are refused")
  {
    auto p = parse_planning_json(
        planning_json(R"(, "contingency_mode": "report")", "", "sddp"));
    const auto r = validate_planning(p);
    CHECK(has_error(r, "method = 'monolithic' only"));
  }
  SUBCASE("corrective mode and generator-only contingencies are accepted")
  {
    auto p = parse_planning_json(planning_json(
        R"(, "contingency_mode": "corrective", "contingency_corrective_minutes": 15)",
        R"(, "contingency_array": [{"uid": 1, "name": "cg", "generators": ["g1"]}])"));
    const auto r = validate_planning(p);
    CHECK_FALSE(has_error(r, "Contingency"));
    CHECK_FALSE(has_error(r, "contingency"));
  }
  SUBCASE("negative post-contingency rating is refused")
  {
    auto p = parse_planning_json(planning_json(
        "",
        R"(, "contingency_array": [{"uid": 1, "name": "c1", "lines": [1]}])"));
    p.system.line_array[0].ste_rating_ab = -5.0;
    const auto r = validate_planning(p);
    CHECK(has_error(r, "ste_rating_ab"));
  }
}
