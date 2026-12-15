// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_utf8_names.cpp
 * @brief     Spanish UTF-8 element names end to end: JSON in, exact-name
 *            references (JSON and PAMPL user constraints), LP labels,
 *            the planning JSON written back, the CSV output, and the
 *            "did you mean ...?" hint of an unknown name
 *
 * Names are compared byte for byte: "Colbún" and "COLBÚN", the NFC and
 * NFD spellings of "Concepción", and "Peñuelas" / "Peñuelas " (trailing
 * space) are six different elements.  Each pair is built with two
 * generators of different cost and a user constraint `<= 0` on one of
 * them: the objective says which element the reference resolved to.
 */

#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/constraint_parser.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/pampl_parser.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/utf8_names.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace utf8_names_test  // unique outer namespace (unity-build safe)
{
namespace
{

constexpr std::string_view colbun = "Colb\u00fan";
constexpr std::string_view colbun_upper = "COLB\u00daN";
constexpr std::string_view concepcion_nfc = "Concepci\u00f3n";
constexpr std::string_view concepcion_nfd = "Concepcio\u0301n";
constexpr std::string_view penuelas = "Pe\u00f1uelas";
constexpr std::string_view penuelas_space = "Pe\u00f1uelas ";
constexpr std::string_view nuble = "\u00d1uble";

/// One bus ("Alto Jahuel"), a 50 MW demand ("Los Ángeles"), generator
/// @p a (10 $/MWh) and @p b (20 $/MWh), and the user constraint
/// `generator('<target>').generation <= 0`.  @p uc_extra is appended to
/// the user constraint object.
[[nodiscard]] std::string pair_json(std::string_view a,
                                    std::string_view b,
                                    std::string_view target,
                                    std::string_view uc_extra = {})
{
  return std::format(R"json({{
  "options": {{
    "annual_discount_rate": 0.0,
    "output_format": "csv",
    "output_compression": "uncompressed",
    "constraint_mode": "strict",
    "model_options": {{
      "use_single_bus": true,
      "scale_objective": 1,
      "demand_fail_cost": 1000
    }}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}],
    "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
    "scenario_array": [{{"uid": 1}}]
  }},
  "system": {{
    "name": "nombres_utf8",
    "bus_array": [{{"uid": 1, "name": "Alto Jahuel"}}],
    "generator_array": [
      {{"uid": 1, "name": "{0}", "bus": "Alto Jahuel",
        "pmin": 0, "pmax": 100, "gcost": 10, "capacity": 100}},
      {{"uid": 2, "name": "{1}", "bus": "Alto Jahuel",
        "pmin": 0, "pmax": 100, "gcost": 20, "capacity": 100}}
    ],
    "demand_array": [
      {{"uid": 1, "name": "Los \u00c1ngeles", "bus": "Alto Jahuel",
        "lmax": [[50.0]]}}
    ],
    "user_constraint_array": [
      {{"uid": 1, "name": "L\u00edmite {2}",
        "expression": "generator('{2}').generation <= 0"{3}}}
    ]
  }}
}})json",
                     a,
                     b,
                     target,
                     uc_extra);
}

struct Solved
{
  double obj {};
  bool names_utf8 {};  ///< every LP column / row label is valid UTF-8
  bool has_col {};  ///< a column label contains `col_part`
};

[[nodiscard]] Solved solve(const Planning& planning,
                           std::string_view col_part = {})
{
  const PlanningOptionsLP options(planning.options);
  SimulationLP simulation_lp(planning.simulation, options);
  LpMatrixOptions flat_opts {};
  flat_opts.row_with_name_map = true;
  flat_opts.col_with_names = true;
  SystemLP system_lp(planning.system, simulation_lp, flat_opts);
  auto&& lp = system_lp.linear_interface();
  const auto result = lp.resolve();
  REQUIRE(result.has_value());
  REQUIRE(result.value() == 0);
  Solved out {
      .obj = lp.get_obj_value(),
      .names_utf8 = true,
      .has_col = false,
  };
  for (const auto& [name, col] : lp.col_name_map()) {
    out.names_utf8 = out.names_utf8 && !find_invalid_utf8(name).has_value();
    out.has_col = out.has_col || (!col_part.empty() && name.contains(col_part));
  }
  for (const auto& [name, row] : lp.row_name_map()) {
    out.names_utf8 = out.names_utf8 && !find_invalid_utf8(name).has_value();
  }
  return out;
}

/// The exception message of building + solving @p json, or "".
[[nodiscard]] std::string build_error(std::string_view json)
{
  try {
    auto planning = parse_planning_json(json);
    PlanningLP planning_lp(std::move(planning));
    [[maybe_unused]] const auto result = planning_lp.resolve();
  } catch (const std::exception& ex) {
    return ex.what();
  }
  return {};
}

}  // namespace
}  // namespace utf8_names_test

using namespace utf8_names_test;

TEST_CASE("utf8 names - JSON names are kept byte for byte")  // NOLINT
{
  const auto planning =
      parse_planning_json(pair_json(concepcion_nfc, concepcion_nfd, nuble));
  REQUIRE(planning.system.generator_array.size() == 2);
  CHECK(planning.system.generator_array[0].name == concepcion_nfc);
  CHECK(planning.system.generator_array[1].name == concepcion_nfd);
  CHECK(planning.system.generator_array[0].name
        != planning.system.generator_array[1].name);
  REQUIRE(planning.system.demand_array.size() == 1);
  CHECK(planning.system.demand_array[0].name == "Los \u00c1ngeles");
  CHECK(planning.system.bus_array[0].name == "Alto Jahuel");
  REQUIRE(planning.system.user_constraint_array.size() == 1);
  CHECK(planning.system.user_constraint_array[0].name
        == "L\u00edmite \u00d1uble");

  SUBCASE("a \\u escape decodes to the same bytes as the raw character")
  {
    const auto escaped =
        parse_planning_json(pair_json("\\u00d1uble", "Pehuenche", "Pehuenche"));
    CHECK(escaped.system.generator_array[0].name == nuble);
    const auto nfd = parse_planning_json(
        pair_json("Concepcio\\u0301n", "Pehuenche", "Pehuenche"));
    CHECK(nfd.system.generator_array[0].name == concepcion_nfd);
  }

  SUBCASE("the planning JSON written back (planning.json) round-trips")
  {
    const auto text = planning_to_json_string(planning);
    CHECK_FALSE(find_invalid_utf8(text).has_value());
    const auto again = parse_planning_json(text);
    REQUIRE(again.system.generator_array.size() == 2);
    CHECK(again.system.generator_array[0].name == concepcion_nfc);
    CHECK(again.system.generator_array[1].name == concepcion_nfd);
    CHECK(again.system.demand_array[0].name == "Los \u00c1ngeles");
    CHECK(again.system.user_constraint_array[0].expression
          == planning.system.user_constraint_array[0].expression);
  }
}

TEST_CASE("utf8 names - a reference resolves to the exact name only")  // NOLINT
{
  // generator a costs 10, b costs 20, demand 50: capping a gives 1000,
  // capping b gives 500
  const auto obj =
      [](std::string_view a, std::string_view b, std::string_view t)
  { return solve(parse_planning_json(pair_json(a, b, t))).obj; };

  SUBCASE("case variants")
  {
    CHECK(obj(colbun, colbun_upper, colbun) == doctest::Approx(1000.0));
    CHECK(obj(colbun, colbun_upper, colbun_upper) == doctest::Approx(500.0));
  }
  SUBCASE("NFC and NFD spellings are different names")
  {
    CHECK(obj(concepcion_nfc, concepcion_nfd, concepcion_nfc)
          == doctest::Approx(1000.0));
    CHECK(obj(concepcion_nfc, concepcion_nfd, concepcion_nfd)
          == doctest::Approx(500.0));
  }
  SUBCASE("a trailing space is part of the name")
  {
    CHECK(obj(penuelas, penuelas_space, penuelas) == doctest::Approx(1000.0));
    CHECK(obj(penuelas, penuelas_space, penuelas_space)
          == doctest::Approx(500.0));
  }
  SUBCASE("\u00d1 and capital accents")
  {
    CHECK(obj(nuble, "Los \u00c1ngeles", nuble) == doctest::Approx(1000.0));
    CHECK(obj("R\u00edo Malleco",
              "\u00c1\u00c9\u00cd\u00d3\u00da",
              "\u00c1\u00c9\u00cd\u00d3\u00da")
          == doctest::Approx(500.0));
  }
}

TEST_CASE("utf8 names - LP labels and a UTF-8 slack name")  // NOLINT
{
  // a soft constraint with a Spanish slack name: the slack column is
  // labelled with it, and every LP label stays valid UTF-8
  const auto planning = parse_planning_json(
      pair_json(nuble,
                "Charr\u00faa",
                nuble,
                R"(, "penalty": 5000, "slack_name": "holgura_\u00d1uble")"));
  const auto solved = solve(planning, "holgura_\u00d1uble");
  CHECK(solved.names_utf8);
  CHECK(solved.has_col);
  CHECK(solved.obj == doctest::Approx(1000.0));
}

TEST_CASE("utf8 names - PAMPL references and quoted names resolve")  // NOLINT
{
  const auto parsed = PamplParser::parse(
      "# L\u00edmites de las centrales del Maule y del Biob\u00edo\n"
      "constraint lim_nuble \"L\u00edmite \u00d1uble \u2014 Charr\u00faa\":\n"
      "  generator(\"\u00d1uble\").generation <= 0;\n"
      "constraint lim_colbun: generator('Colb\u00fan').generation"
      " + generator('COLB\u00daN').generation <= 1000;\n");
  REQUIRE(parsed.constraints.size() == 2);
  CHECK(parsed.constraints[0].name == "lim_nuble");
  CHECK(parsed.constraints[0].description.value_or("")
        == "L\u00edmite \u00d1uble \u2014 Charr\u00faa");
  CHECK(parsed.constraints[0].expression.contains(nuble));
  CHECK(parsed.constraints[1].expression.contains(colbun));
  CHECK(parsed.constraints[1].expression.contains(colbun_upper));

  auto planning = parse_planning_json(pair_json(nuble, colbun, colbun_upper));
  planning.system.user_constraint_array = parsed.constraints;
  auto upper = planning.system.generator_array[1];
  upper.uid = Uid {3};
  upper.name = std::string {colbun_upper};
  upper.gcost = 30.0;
  planning.system.generator_array.push_back(std::move(upper));
  // Ñuble (10 $/MWh) capped at 0: Colbún (20 $/MWh) serves the 50 MW
  CHECK(solve(planning).obj == doctest::Approx(1000.0));

  SUBCASE("an accented bare identifier is a clean error")
  {
    std::string msg;
    try {
      (void)PamplParser::parse(
          "constraint l\u00edmite: generator('a').generation <= 1;");
    } catch (const std::exception& ex) {
      msg = ex.what();
    }
    CHECK_FALSE(msg.empty());
    CHECK_FALSE(find_invalid_utf8(msg).has_value());
  }
}

TEST_CASE("utf8 names - did you mean suggests the accented name")  // NOLINT
{
  for (const auto* typo : {"Colbun", "colb\u00fan", "colbun", "Colbu\u0301n"}) {
    CAPTURE(typo);
    const auto msg = build_error(pair_json(colbun, "Pehuenche", typo));
    REQUIRE_FALSE(msg.empty());
    CHECK(msg.contains(std::format("unknown generator name '{}'", typo)));
    CHECK(msg.contains("did you mean: Colb\u00fan, Pehuenche?"));
    CHECK_FALSE(find_invalid_utf8(msg).has_value());
  }
  // the closer case variant first
  const auto upper = build_error(pair_json(colbun, colbun_upper, "COLBUN"));
  CHECK(upper.contains("did you mean: COLB\u00daN, Colb\u00fan?"));
  const auto plain =
      build_error(pair_json(concepcion_nfc, "Antuco", "Concepcion"));
  CHECK(plain.contains("did you mean: Concepci\u00f3n, Antuco?"));
}

TEST_CASE("utf8 names - CSV output of a case with Spanish names")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("utf8_names_out");
  auto planning = parse_planning_json(pair_json(colbun, nuble, nuble));
  planning.options.output_directory = dir.string();
  for (const bool use_uid : {true, false}) {
    CAPTURE(use_uid);
    planning.options.use_uid_fname = use_uid;
    const PlanningOptionsLP options(planning.options);
    SimulationLP simulation_lp(planning.simulation, options);
    SystemLP system_lp(planning.system, simulation_lp);
    const auto result = system_lp.linear_interface().resolve();
    REQUIRE(result.has_value());
    system_lp.write_out();
    std::size_t files = 0;
    for (const auto& e : std::filesystem::recursive_directory_iterator(dir)) {
      if (!e.is_regular_file() || e.path().extension() != ".csv") {
        continue;
      }
      ++files;
      std::ifstream in(e.path(), std::ios::binary);
      const std::string text {std::istreambuf_iterator<char> {in},
                              std::istreambuf_iterator<char> {}};
      CAPTURE(e.path().string());
      CHECK_FALSE(find_invalid_utf8(text).has_value());
    }
    CHECK(files > 0);
  }
  std::filesystem::remove_all(dir);
}
