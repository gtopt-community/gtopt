// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_pampl_var_let.cpp
 * @brief     PAMPL `var x binary;` columns and `let class('id').field := v;`
 */

#include <array>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

#include <doctest/doctest.h>
#include <gtopt/element_let.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/pampl_parser.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/solver_registry.hpp>
#include <gtopt/system_file_loader.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace pampl_var_let_test
{
namespace
{

/// Message of the parse error of @p src ("" when it parses).
[[nodiscard]] std::string parse_error(std::string_view src)
{
  try {
    (void)PamplParser::parse(src);
  } catch (const PamplParseError& e) {
    return e.what();
  }
  return {};
}

/// First loaded MIP-capable solver ("" when none).
[[nodiscard]] std::string mip_solver()
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  for (const auto& name : reg.available_solvers()) {
    if (reg.supports_mip(name)) {
      return name;
    }
  }
  return {};
}

/// One bus, one hour, two units: `cheap` 10 USD/MWh, `dear` 50 USD/MWh.
/// With @p committed the cheap unit has a technical minimum of 80 MW.
[[nodiscard]] Planning make_case(double demand, bool committed)
{
  const std::string_view commitment =
      R"("commitment_array": [{"uid": 1, "name": "uc_cheap",
         "generator": "cheap", "pmin": 80}],)";
  // clang-format off
  auto json = std::format(R"({{
    "options": {{
      "annual_discount_rate": 0.0,
      "model_options": {{"use_single_bus": true, "scale_objective": 1,
                         "demand_fail_cost": 1000}}
    }},
    "simulation": {{
      "block_array": [{{"uid": 1, "duration": 1}}],
      "stage_array": [{{"uid": 1, "first_block": 0, "count_block": 1}}],
      "scenario_array": [{{"uid": 1, "probability_factor": 1}}]
    }},
    "system": {{
      "name": "var_let",
      {}
      "bus_array": [{{"uid": 1, "name": "b1"}}],
      "generator_array": [
        {{"uid": 1, "name": "cheap", "bus": "b1", "pmin": 0, "pmax": 100,
          "gcost": 10, "capacity": 100}},
        {{"uid": 2, "name": "dear", "bus": "b1", "pmin": 0, "pmax": 100,
          "gcost": 50, "capacity": 100}}
      ],
      "demand_array": [
        {{"uid": 1, "name": "d1", "bus": "b1", "lmax": [[{}]]}}
      ]
    }}
  }})", committed ? commitment : "", demand);
  // clang-format on
  Planning planning;
  planning.merge(parse_planning_json(json));
  return planning;
}

/// Load @p files (name -> text) as the case's constraint files.
struct Loaded
{
  Planning planning;
  std::string error;
};

[[nodiscard]] Loaded load(Planning planning,
                          std::initializer_list<std::string_view> sources)
{
  const auto dir = gtopt::test::unique_test_dir("pampl_var_let");
  int n = 0;
  for (const auto src : sources) {
    const auto name = std::format("f{}.pampl", ++n);
    std::ofstream(dir / name) << src;
    planning.system.user_constraint_files.push_back(name);
  }
  planning.options.input_directory = dir.string();
  const auto r = finish_loading_system(planning);
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  return {
      .planning = std::move(planning),
      .error = r.has_value() ? std::string {} : r.error(),
  };
}

/// Optimal cost [USD] of the loaded case.
[[nodiscard]] double solve(Loaded loaded)
{
  REQUIRE(loaded.error == "");
  loaded.planning.options.lp_matrix_options.solver_name = mip_solver();
  PlanningLP lp(std::move(loaded.planning));
  REQUIRE(lp.resolve().has_value());
  return lp.systems().front().front().linear_interface().get_obj_value_raw();
}

}  // namespace
}  // namespace pampl_var_let_test

TEST_CASE("PAMPL var - attributes declare a column")  // NOLINT
{
  using namespace pampl_var_let_test;

  const auto r = PamplParser::parse(
      "var on binary \"unit runs high\";\n"
      "var n >= 0, <= 3, integer, y >= -5 <= 5 scope stage, z <= 7;\n"
      "var slack_cap;\n"
      "constraint cap: generator('G1').generation - 90 * on <= 10;");
  REQUIRE(r.decision_vars.size() == 4);
  const auto& on = r.decision_vars[0];
  CHECK(on.name == "on");
  CHECK(on.integer.value_or(false));
  CHECK(on.lower_bound.value_or(-1.0) == doctest::Approx(0.0));
  CHECK(on.upper_bound.value_or(-1.0) == doctest::Approx(1.0));
  CHECK(on.description.value_or("") == "unit runs high");
  const auto& n = r.decision_vars[1];
  CHECK(n.name == "n");
  CHECK(n.integer.value_or(false));
  CHECK(n.upper_bound.value_or(-1.0) == doctest::Approx(3.0));
  const auto& y = r.decision_vars[2];
  CHECK(y.name == "y");
  CHECK_FALSE(y.integer.has_value());
  CHECK(y.lower_bound.value_or(0.0) == doctest::Approx(-5.0));
  CHECK(y.scope.value_or("") == "stage");
  const auto& z = r.decision_vars[3];
  CHECK_FALSE(z.lower_bound.has_value());
  CHECK(z.upper_bound.value_or(0.0) == doctest::Approx(7.0));

  // A name without attributes is still only a slack label.
  REQUIRE(r.declared_vars.size() == 1);
  REQUIRE(r.constraints.size() == 1);
  CHECK(r.constraints[0].slack_name.value_or("") == "slack_cap");
  CHECK(r.constraints[0].expression
        == "generator('G1').generation - 90 * decision_variable('on').value "
           "<= 10");
}

TEST_CASE("PAMPL var - only bare names are replaced")  // NOLINT
{
  const auto r = PamplParser::parse(
      "module m;\n"
      "var u binary;\n"
      "param k >= 0, default 2;\n"
      "constraint c: generator('u').generation - k*u  # u in a comment\n"
      "  + sum{b in stage} u + 1e2 * u <= 5, for(block in 1..24);");
  REQUIRE(r.decision_vars.size() == 1);
  CHECK(r.decision_vars[0].name == "m.u");
  REQUIRE(r.constraints.size() == 1);
  const auto& e = r.constraints[0].expression;
  CHECK(e.contains("generator('u').generation - k*decision_variable('m.u')"));
  CHECK(e.contains("# u in a comment"));
  CHECK(e.contains("sum{b in stage} decision_variable('m.u').value"));
  CHECK(e.contains("1e2 * decision_variable('m.u').value <= 5"));
}

TEST_CASE("PAMPL var - errors")  // NOLINT
{
  using pampl_var_let_test::parse_error;

  CHECK(parse_error("var x binary, x binary;").contains("already declared"));
  CHECK(parse_error("var x; var x binary;").contains("already declared"));
  CHECK(parse_error("var x binary; var x;").contains("already declared"));
  CHECK(parse_error("param x = 1; var x binary;").contains("already declared"));
  CHECK(parse_error("var x binary; param x = 1;").contains("both a var"));
  CHECK(parse_error("var x binary integer;").contains("duplicate domain"));
  CHECK(parse_error("var x >= 1 >= 2;").contains("duplicate '>=' bound"));
  CHECK(parse_error("var x > 1;").contains("expected '>='"));
  CHECK(parse_error("var x >= 0 <= 2 binary;").contains("within 0 and 1"));
  CHECK(parse_error("var x >= 4 <= 2;").contains("lower bound 4"));
  CHECK(parse_error("var x <= -2;").contains("without `>=`"));
  CHECK(parse_error("var x scope week;").contains("invalid scope 'week'"));
  CHECK(parse_error("var x free;").contains("got 'free'"));
  CHECK(parse_error("var x binary constraint c: x <= 1;") != "");

  // The position is the one in the file, not in the rewritten text.
  const auto msg = parse_error("var x binary;\nconstraint c: x + ) <= 1;");
  CHECK(msg.contains(":2:19:"));
}

TEST_CASE("PAMPL let - statement")  // NOLINT
{
  using pampl_var_let_test::parse_error;

  const auto r = PamplParser::parse(
      "param p = 20;\n"
      "let commitment('uc_U1').pmin := p / 2;\n"
      "let generator(7).pmax := 140;");
  REQUIRE(r.lets.size() == 2);
  CHECK(r.lets[0].element_class == "commitment");
  CHECK(r.lets[0].id == "uc_U1");
  CHECK(r.lets[0].field == "pmin");
  CHECK(r.lets[0].value == doctest::Approx(10.0));
  CHECK(r.lets[0].origin.contains(":2"));
  CHECK(r.lets[1].id == "uid:7");
  CHECK(r.constraints.empty());

  CHECK(parse_error("let bus('B').pmin := 1;").contains("cannot change a"));
  CHECK(parse_error("let generator('G').gcost := 1;")
            .contains("it can change: pmin, pmax"));
  CHECK(parse_error("let generator('G').pmin = 1;").contains("expected ':='"));
  CHECK(parse_error("let generator('G') := 1;").contains("use `let class"));
  CHECK(parse_error("let generator('G').pmin := 1").contains("expected ';'"));

  // `let` is not reserved.
  CHECK(PamplParser::parse("param let = 3;").params.size() == 1);
}

TEST_CASE("apply_element_lets - checks everything first")  // NOLINT
{
  using namespace pampl_var_let_test;

  const auto let = [](std::string cls,
                      std::string id,
                      std::string field,
                      double value) -> ElementLet
  {
    return {
        .element_class = std::move(cls),
        .id = std::move(id),
        .field = std::move(field),
        .value = value,
        .origin = "f:1",
    };
  };
  auto planning = make_case(40, /*committed=*/true);
  auto& sys = planning.system;
  const auto pmax = [&]
  {
    const auto& f = sys.generator_array[0].pmax;
    return f ? std::get<Real>(*f) : -1.0;
  };

  SUBCASE("changes the field")
  {
    const auto lets = std::to_array({
        let("generator", "cheap", "pmax", 60),
        let("generator", "uid:1", "pmax", 60),
        let("commitment", "uc_cheap", "min_up_time", 8),
        let("commitment", "uc_cheap", "must_run", 1),
    });
    REQUIRE(apply_element_lets(sys, lets).has_value());
    CHECK(pmax() == doctest::Approx(60.0));
    const auto& uc = sys.commitment_array[0];
    CHECK(uc.min_up_time.value_or(0.0) == doctest::Approx(8.0));
    CHECK(uc.must_run.value_or(false));
  }
  SUBCASE("output range of a reserve provision")
  {
    sys.reserve_provision_array.push_back(ReserveProvision {
        .uid = Uid {1},
        .name = "cheap_agc",
        .generator = SingleId {Name {"cheap"}},
    });
    const auto lets = std::to_array({
        let("reserve_provision", "cheap_agc", "output_min", 35),
        let("reserve_provision", "cheap_agc", "output_max", 90),
    });
    REQUIRE(apply_element_lets(sys, lets).has_value());
    const auto value = [](const OptTBRealFieldSched& f)
    { return f ? std::get<Real>(*f) : -1.0; };
    const auto& rp = sys.reserve_provision_array.back();
    CHECK(value(rp.output_min) == doctest::Approx(35.0));
    CHECK(value(rp.output_max) == doctest::Approx(90.0));
  }
  SUBCASE("member of a configuration commitment")
  {
    sys.commitment_array = {
        {
            .uid = Uid {1},
            .name = "uc_cfg",
            .members =
                {
                    {
                        .generator = SingleId {Name {"cheap"}},
                        .name = "uc_gas",
                        .pmin = 80.0,
                    },
                    {
                        .generator = SingleId {Name {"dear"}},
                    },
                },
        },
    };
    const auto lets = std::to_array({
        let("commitment", "uc_gas", "pmin", 20),
        let("commitment", "uc_cfg:dear", "startup_cost", 500),
        let("commitment", "uc_cfg", "min_up_time", 4),
    });
    REQUIRE(apply_element_lets(sys, lets).has_value());
    const auto value = [](const OptTBRealFieldSched& f)
    { return f ? std::get<Real>(*f) : -1.0; };
    const auto& cfg = sys.commitment_array[0];
    CHECK(value(cfg.members[0].pmin) == doctest::Approx(20.0));
    CHECK(value(cfg.members[1].pmin) == doctest::Approx(-1.0));
    CHECK(value(cfg.members[1].startup_cost) == doctest::Approx(500.0));
    CHECK(cfg.min_up_time.value_or(0.0) == doctest::Approx(4.0));

    const auto fails = [&](const ElementLet& a, const ElementLet& b)
    {
      const auto r = apply_element_lets(sys, std::to_array({a, b}));
      return r.has_value() ? std::string {} : r.error();
    };
    const auto first = let("commitment", "uc_gas", "pmin", 30);
    CHECK(fails(first, let("commitment", "uc_gas", "pmin", 40))
              .contains("contradicts"));
    CHECK(fails(first, let("commitment", "uc_gas", "min_up_time", 3))
              .contains("a member of a configuration commitment"));
    CHECK(fails(first, let("commitment", "uc_none", "pmin", 3))
              .contains("there is no commitment 'uc_none'"));
    CHECK(value(cfg.members[0].pmin) == doctest::Approx(20.0));
  }
  SUBCASE("an error changes nothing")
  {
    const auto first = let("generator", "cheap", "pmax", 60);
    const auto fails = [&](const ElementLet& bad)
    {
      const auto r = apply_element_lets(sys, std::to_array({first, bad}));
      CHECK(pmax() == doctest::Approx(100.0));
      return r.has_value() ? std::string {} : r.error();
    };
    CHECK(fails(let("generator", "none", "pmax", 1))
              .contains("there is no generator 'none'"));
    CHECK(fails(let("generator", "uid:1", "pmax", 70)).contains("contradicts"));
    CHECK(
        fails(let("commitment", "uc_cheap", "must_run", 2)).contains("0 or 1"));
    CHECK(fails(let("generator", "cheap", "bus", 1)).contains("cannot change"));
    CHECK(fails(let("bus", "b1", "pmin", 1)).contains("cannot change a 'bus'"));
  }
}

TEST_CASE("PAMPL var and let - loader")  // NOLINT
{
  using namespace pampl_var_let_test;

  SUBCASE("a file with only `let` is not an empty file")
  {
    const auto r = load(make_case(40, /*committed=*/true),
                        {"let commitment('uc_cheap').pmin := 20;"});
    CHECK(r.error == "");
  }
  SUBCASE("uids follow the ones of the case")
  {
    auto planning = make_case(40, /*committed=*/false);
    planning.system.decision_variable_array = {
        {
            .uid = Uid {5},
            .name = "other",
        },
    };
    const auto r = load(std::move(planning),
                        {"var a binary, b binary; constraint c: a + b <= 1;"});
    REQUIRE(r.error == "");
    const auto& dvs = r.planning.system.decision_variable_array;
    REQUIRE(dvs.size() == 3);
    CHECK(dvs[1].uid == Uid {6});
    CHECK(dvs[2].uid == Uid {7});
    CHECK(dvs[2].name == "b");
  }
  SUBCASE("one name in two files")
  {
    constexpr std::string_view src = "var a binary; a <= 1;";
    CHECK(load(make_case(40, /*committed=*/false), {src, src})
              .error.contains("already defined"));
    // ... unless each file is its own module.
    CHECK(load(make_case(40, /*committed=*/false),
               {"module m1; var a binary; constraint c1: a <= 1;",
                "module m2; var a binary; constraint c2: a <= 1;"})
              .error
          == "");
  }
  SUBCASE("two files that contradict each other")
  {
    CHECK(load(make_case(40, /*committed=*/true),
               {"let commitment('uc_cheap').pmin := 20;",
                "let commitment('uc_cheap').pmin := 30;"})
              .error.contains("contradicts"));
  }
}

TEST_CASE("PAMPL let - a lower technical minimum lets the unit run")  // NOLINT
{
  using namespace pampl_var_let_test;
  if (mip_solver().empty()) {
    MESSAGE("Skipping: no MIP-capable solver loaded");
    return;
  }
  // 40 MW of demand is below the 80 MW minimum: `dear` serves it.
  CHECK(solve({.planning = make_case(40, /*committed=*/true), .error = {}})
        == doctest::Approx(40 * 50.0));
  CHECK(solve(load(make_case(40, /*committed=*/true),
                   {"let commitment('uc_cheap').pmin := 20;"}))
        == doctest::Approx(40 * 10.0));

  // The same for a unit that is a member of a configuration commitment.
  const auto member_case = []
  {
    auto planning = make_case(40, /*committed=*/true);
    auto& uc = planning.system.commitment_array[0];
    uc.name = "uc_cfg";
    uc.generator = SingleId {unknown_uid};
    uc.pmin = {};
    uc.members = {
        {
            .generator = SingleId {Name {"cheap"}},
            .name = "uc_cheap",
            .pmin = 80.0,
        },
    };
    return planning;
  };
  CHECK(solve({.planning = member_case(), .error = {}})
        == doctest::Approx(40 * 50.0));
  CHECK(solve(load(member_case(), {"let commitment('uc_cheap').pmin := 20;"}))
        == doctest::Approx(40 * 10.0));
}

TEST_CASE("PAMPL var binary - either below 10 MW or above 30 MW")  // NOLINT
{
  using namespace pampl_var_let_test;
  if (mip_solver().empty()) {
    MESSAGE("Skipping: no MIP-capable solver loaded");
    return;
  }
  constexpr std::string_view rows =
      "constraint low: generator('cheap').generation - 90 * high <= 10;\n"
      "constraint top: generator('cheap').generation - 30 * high >= 0;\n";
  // 20 MW of demand is inside the band: 10 MW cheap + 10 MW dear.
  const auto mip = std::format("var high binary;\n{}", rows);
  CHECK(solve(load(make_case(20, /*committed=*/false), {mip}))
        == doctest::Approx((10 * 10.0) + (10 * 50.0)));
  // The same rows with a continuous variable do not hold the band.
  const auto lp = std::format("var high >= 0, <= 1;\n{}", rows);
  CHECK(solve(load(make_case(20, /*committed=*/false), {lp}))
        == doctest::Approx(20 * 10.0));
  // Outside the band the cheap unit serves everything.
  CHECK(solve(load(make_case(35, /*committed=*/false), {mip}))
        == doctest::Approx(35 * 10.0));
}
