// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_ampl_options.cpp
 * @brief     PAMPL run-time options `ampl.<module>.<param>`
 * @date      2026-12-23
 *
 * Parser (`module`, `default` params, bounds, folds), the option map
 * (JSON, `--set`, merge, cascade level), the checks (unknown key with a
 * suggestion, fixed param, domain, folded param per level) and small
 * end-to-end runs through `gtopt_main`.
 *
 * e2e case: 1 bus, 2 phases of 1 h, 50 MW load; g1 at 10 $/MWh and g2 at
 * 100 $/MWh.  `t.pampl` (module t) caps g1 by the option `cap`
 * (default 10): a phase costs 10 cap + 100 (50 - cap) = 5000 - 90 cap,
 * i.e. 4100 $ (cap 10), 3200 (20), 2300 (30), 1400 (40).
 */

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/ampl_options.hpp>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_options.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/json/json_user_param.hpp>
#include <gtopt/main_options.hpp>
#include <gtopt/pampl_parser.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/system.hpp>
#include <gtopt/system_file_loader.hpp>

#include "sddp_engine_test_options.hpp"
#include "test_csv_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

[[nodiscard]] double ampl_case_cost(double cap)
{
  return 5000.0 - (90.0 * cap);
}

constexpr std::string_view kAmplPampl = R"(module t;
param cap >= 0, <= 50, default 10 "g1 cap [MW]";
param pen >= 0, default 5000;
param fixed_k = 1;
constraint g1_cap "cheap unit capped by the option":
  generator('g1').generation <= cap;
constraint g2_cap "never binding, soft" penalty pen:
  generator('g2').generation <= 100;
)";

/// The same case without `module` and options (the legacy form).
constexpr std::string_view kPlainPampl = R"(param cap = 10;
constraint g1_cap "cheap unit capped":
  generator('g1').generation <= cap;
)";

void ampl_write_text(const fs::path& path, std::string_view text)
{
  fs::create_directories(path.parent_path());
  std::ofstream out(path);
  out << text;
}

/// The planning JSON; @p extra is spliced into `options`.
[[nodiscard]] std::string ampl_main_json(const fs::path& dir,
                                         std::string_view extra)
{
  return std::format(R"({{
  "options": {{
    "input_directory": "{}",
    "output_directory": "{}",
    "output_format": "csv",
    "model_options": {{
      "use_single_bus": true,
      "demand_fail_cost": 1000,
      "scale_objective": 1
    }},
    "sddp_options": {{"max_iterations": 3}}{}
  }},
  "simulation": {{
    "block_array": [{{"uid": 1, "duration": 1}}, {{"uid": 2, "duration": 1}}],
    "stage_array": [
      {{"uid": 1, "first_block": 0, "count_block": 1}},
      {{"uid": 2, "first_block": 1, "count_block": 1}}
    ],
    "scenario_array": [{{"uid": 1}}],
    "phase_array": [
      {{"uid": 1, "first_stage": 0, "count_stage": 1}},
      {{"uid": 2, "first_stage": 1, "count_stage": 1}}
    ]
  }},
  "system": {{
    "name": "ampl",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", "pmax": 100, "gcost": 10}},
      {{"uid": 2, "name": "g2", "bus": "b1", "pmax": 100, "gcost": 100}}
    ],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1", "lmax": 50}}],
    "user_constraint_files": ["t.pampl"]
  }}
}})",
                     dir.string(),
                     (dir / "out").string(),
                     extra);
}

void write_ampl_case(const fs::path& dir,
                     std::string_view extra = "",
                     std::string_view pampl = kAmplPampl)
{
  ampl_write_text(dir / "main.json", ampl_main_json(dir, extra));
  ampl_write_text(dir / "t.pampl", pampl);
}

[[nodiscard]] Planning load_ampl_case(const fs::path& dir)
{
  auto parsed = parse_planning_files({(dir / "main.json").string()});
  REQUIRE(parsed.has_value());
  auto planning = std::move(parsed.value());
  REQUIRE(finish_loading_system(planning).has_value());
  return planning;
}

[[nodiscard]] double ampl_phase_obj(const fs::path& out_dir, int phase_uid)
{
  auto table = read_csv_table_file(out_dir / "solution.csv");
  REQUIRE(table.has_value());
  const auto tbl = table.value_or(nullptr);
  REQUIRE(tbl != nullptr);
  const auto phase = tbl->GetColumnByName("phase");
  const auto obj = tbl->GetColumnByName("obj_value");
  REQUIRE(phase != nullptr);
  REQUIRE(obj != nullptr);
  for (int64_t i = 0; i < tbl->num_rows(); ++i) {
    if (static_cast<int>(test_helpers::chunk_value_at(phase->chunk(0), i))
        == phase_uid)
    {
      return test_helpers::chunk_value_at(obj->chunk(0), i);
    }
  }
  FAIL("phase not found in solution.csv");
  return 0.0;
}

[[nodiscard]] const UserParam* ampl_param(const System& sys,
                                          std::string_view name)
{
  for (const auto& p : sys.user_param_array) {
    if (p.name == name) {
      return &p;
    }
  }
  return nullptr;
}

[[nodiscard]] std::string ampl_parse_error(std::string_view source,
                                           const AmplOptionMap* ampl = nullptr)
{
  try {
    (void)PamplParser::parse(source, Uid {1}, {}, "<test>", ampl);
  } catch (const std::exception& e) {
    return e.what();
  }
  return {};
}

}  // namespace

// ── Parser ────────────────────────────────────────────────────────────

TEST_CASE("PAMPL module: params qualified, constraints tagged")  // NOLINT
{
  const auto r = PamplParser::parse(kAmplPampl);
  REQUIRE(r.params.size() == 3);
  REQUIRE(r.constraints.size() == 2);

  const auto& cap = r.params[0];
  CHECK(cap.name == "t.cap");
  CHECK(cap.module.value_or("") == "t");
  CHECK(cap.option.value_or(false));
  CHECK(cap.value.value_or(-1.0) == doctest::Approx(10.0));
  CHECK(cap.option_default.value_or(-1.0) == doctest::Approx(10.0));
  CHECK(cap.lower.value_or(-1.0) == doctest::Approx(0.0));
  CHECK(cap.upper.value_or(-1.0) == doctest::Approx(50.0));
  CHECK(cap.doc.value_or("") == "g1 cap [MW]");
  CHECK_FALSE(cap.domain.has_value());
  CHECK(ampl_bare_name(cap) == "cap");

  const auto& fixed = r.params[2];
  CHECK(fixed.name == "t.fixed_k");
  CHECK(fixed.module.value_or("") == "t");
  CHECK_FALSE(fixed.option.has_value());
  CHECK_FALSE(fixed.option_default.has_value());

  for (const auto& uc : r.constraints) {
    CAPTURE(uc.name);
    CHECK(uc.module.value_or("") == "t");
  }
  // The penalty folded the option `pen` (named use), `cap` is resolved
  // at LP build (no fold).
  const auto& pen = r.params[1];
  REQUIRE(pen.folded.has_value());
  CHECK(pen.folded.value_or(std::vector<Name> {})
        == std::vector<Name> {"penalty of constraint 'g2_cap'"});
  CHECK_FALSE(cap.folded.has_value());
  CHECK(r.constraints[1].penalty.value_or(-1.0) == doctest::Approx(5000.0));
}

TEST_CASE("PAMPL module: a file without one is unchanged")  // NOLINT
{
  const auto r = PamplParser::parse(kPlainPampl);
  REQUIRE(r.params.size() == 1);
  const auto& p = r.params[0];
  CHECK(p.name == "cap");
  CHECK_FALSE(p.module.has_value());
  CHECK_FALSE(p.option.has_value());
  CHECK_FALSE(p.folded.has_value());
  REQUIRE(r.constraints.size() == 1);
  CHECK_FALSE(r.constraints[0].module.has_value());
  // Its JSON image has no new member (byte-identical gtopt_state.json).
  const auto text = daw::json::to_json(p);
  CHECK(text.contains(R"("name":"cap")"));
  for (const std::string_view key : {"module",
                                     "option",
                                     "default",
                                     "lower",
                                     "upper",
                                     "domain",
                                     "doc",
                                     "folded",
                                     "source"})
  {
    CAPTURE(key);
    CHECK_FALSE(text.contains(std::format(R"("{}")", key)));
  }
}

TEST_CASE("PAMPL option attributes and errors")  // NOLINT
{
  SUBCASE("binary / integer domains, commas optional, any order")
  {
    const auto r = PamplParser::parse(R"(module m;
param sw binary default 1;
param n default 3, integer, >= 1;
)");
    REQUIRE(r.params.size() == 2);
    CHECK(r.params[0].domain.value_or("") == "binary");
    CHECK(r.params[0].value.value_or(-1.0) == doctest::Approx(1.0));
    CHECK(r.params[1].domain.value_or("") == "integer");
    CHECK(r.params[1].lower.value_or(-1.0) == doctest::Approx(1.0));
  }
  SUBCASE("a default needs a module")
  {
    CHECK(ampl_parse_error("param x default 1;").contains("module"));
  }
  SUBCASE("attributes without a default")
  {
    CHECK(ampl_parse_error("module m; param x >= 0;").contains("no 'default'"));
  }
  SUBCASE("no '=' and no attribute keeps the old message")
  {
    CHECK(ampl_parse_error("param x;").contains("expected '='"));
  }
  SUBCASE("a default outside its own bounds")
  {
    CHECK(ampl_parse_error("module m; param x >= 0, default -1;")
              .contains("lower bound"));
    CHECK(ampl_parse_error("module m; param x binary, default 0.5;")
              .contains("binary"));
  }
  SUBCASE("lower above upper")
  {
    CHECK(ampl_parse_error("module m; param x >= 2, <= 1, default 1.5;")
              .contains("lower bound 2 > upper bound 1"));
  }
  SUBCASE("module must be first and only once")
  {
    CHECK(ampl_parse_error("param a = 1; module m;").contains("first"));
    CHECK(ampl_parse_error("module m; module n;").contains("second"));
  }
  SUBCASE("`module` stays usable as a name")
  {
    const auto r = PamplParser::parse("param module = 3;");
    REQUIRE(r.params.size() == 1);
    CHECK(r.params[0].name == "module");
  }
}

TEST_CASE("PAMPL option: global override before the folds")  // NOLINT
{
  AmplOptionMap ampl;
  ampl["t"]["cap"] = 25.0;
  ampl["t"]["pen"] = 7000.0;
  const auto r = PamplParser::parse(kAmplPampl, Uid {1}, {}, "<t>", &ampl);
  REQUIRE(r.params.size() == 3);
  CHECK(r.params[0].value.value_or(-1.0) == doctest::Approx(25.0));
  CHECK(r.params[0].option_default.value_or(-1.0) == doctest::Approx(10.0));
  // reaches the folded penalty too
  CHECK(r.constraints[1].penalty.value_or(-1.0) == doctest::Approx(7000.0));

  SUBCASE("a fixed param cannot be overridden")
  {
    AmplOptionMap bad;
    bad["t"]["fixed_k"] = 2.0;
    const auto err = ampl_parse_error(kAmplPampl, &bad);
    CHECK(err.contains("not an option"));
    CHECK(err.contains("fixed_k"));
  }
  SUBCASE("an override outside the declared bounds")
  {
    AmplOptionMap bad;
    bad["t"]["cap"] = 60.0;
    CHECK(ampl_parse_error(kAmplPampl, &bad).contains("upper bound"));
  }
  SUBCASE("another module's keys do not apply")
  {
    AmplOptionMap other;
    other["u"]["cap"] = 30.0;
    const auto r2 = PamplParser::parse(kAmplPampl, Uid {1}, {}, "<t>", &other);
    CHECK(r2.params[0].value.value_or(-1.0) == doctest::Approx(10.0));
  }
}

TEST_CASE("PAMPL option: parse-time folds name their use")  // NOLINT
{
  const auto r = PamplParser::parse(R"(module m;
param a default 2;
param b = a * 3;
constraint c rhs [a, 1]: generator('g').generation <= 0;
)");
  REQUIRE(r.params.size() == 2);
  const auto uses = r.params[0].folded.value_or(std::vector<Name> {});
  CHECK(uses.size() == 2);
  CHECK(std::ranges::contains(uses, Name {"value of param 'b'"}));
  CHECK(std::ranges::contains(uses, Name {"'rhs' of constraint 'c'"}));
  CHECK(r.params[1].value.value_or(-1.0) == doctest::Approx(6.0));
}

// ── UserParam JSON ────────────────────────────────────────────────────

TEST_CASE("UserParam option fields JSON round trip")  // NOLINT
{
  const UserParam p {
      .name = "t.cap",
      .value = 20.0,
      .module = "t",
      .option = true,
      .option_default = 10.0,
      .lower = 0.0,
      .upper = 50.0,
      .domain = "integer",
      .doc = "g1 cap",
      .folded = std::vector<Name> {"penalty of constraint 'c'"},
      .source = "cli",
  };
  const auto text = daw::json::to_json(p);
  CHECK(text.contains(R"("default":10)"));
  const auto back = daw::json::from_json<UserParam>(text);
  CHECK(back == p);
  CHECK(back.doc == p.doc);
  CHECK(back.folded == p.folded);
  CHECK(back.source == p.source);
  // option metadata takes part in the identical re-declaration test
  auto other = p;
  other.upper = 60.0;
  CHECK_FALSE(other == p);
}

// ── The option map ────────────────────────────────────────────────────

TEST_CASE("options.ampl: JSON, merge, --set, level")  // NOLINT
{
  auto planning = parse_planning_json(R"({"options": {
    "ampl": {"t": {"cap": 20, "pen": 6000}},
    "method": "cascade",
    "cascade_options": {"level_array": [
      {"uid": 1, "name": "L0"},
      {"uid": 2, "name": "L1", "ampl": {"t": {"cap": 40}}}
    ]}
  }})");
  const auto& ampl = planning.options.ampl;
  REQUIRE(ampl.has_value());
  CHECK(ampl.value_or(AmplOptionMap {}).at("t").at("cap")
        == doctest::Approx(20.0));
  const auto& levels = planning.options.cascade_options.level_array;
  REQUIRE(levels.size() == 2);
  CHECK_FALSE(levels[0].ampl.has_value());
  CHECK(levels[1].ampl.value_or(AmplOptionMap {}).at("t").at("cap")
        == doctest::Approx(40.0));

  // --set: key by key over the JSON map
  REQUIRE(
      apply_set_options_checked(planning,
                                {"ampl.t.cap=30",
                                 "options.ampl.u.x=1",
                                 "cascade_options.level_array.0.ampl.t.cap=35"})
          .has_value());
  const auto merged = planning.options.ampl.value_or(AmplOptionMap {});
  CHECK(merged.at("t").at("cap") == doctest::Approx(30.0));
  CHECK(merged.at("t").at("pen") == doctest::Approx(6000.0));
  CHECK(merged.at("u").at("x") == doctest::Approx(1.0));
  REQUIRE(planning.options.cascade_options.level_array.size() == 2);
  CHECK(planning.options.cascade_options.level_array[0]
            .ampl.value_or(AmplOptionMap {})
            .at("t")
            .at("cap")
        == doctest::Approx(35.0));
  CHECK(planning.options.cascade_options.level_array[1]
            .ampl.value_or(AmplOptionMap {})
            .at("t")
            .at("cap")
        == doctest::Approx(40.0));

  const std::vector<std::string> set_args {
      "ampl.t.cap=30",
      "options.ampl.u.x=1",
      "planning_options.ampl.v.y=2",
      "model_options.demand_fail_cost=5",
  };
  CHECK(ampl_keys_of_set_options(set_args)
        == std::vector<std::string> {"t.cap", "u.x", "v.y"});

  // The serialised options carry the map; a plain case has none.
  CHECK(planning_to_json_string(planning).contains(R"("ampl")"));
  CHECK_FALSE(planning_to_json_string(parse_planning_json(R"({"options": {}})"))
                  .contains(R"("ampl")"));

  CascadeLevel base {.ampl = AmplOptionMap {{"t", {{"cap", 1.0}}}}};
  base.merge(CascadeLevel {.ampl = AmplOptionMap {{"t", {{"pen", 2.0}}}}});
  CHECK(base.ampl.value_or(AmplOptionMap {}).at("t").size() == 2);

  PlanningOptions opts;
  opts.method = MethodType::cascade;
  opts.cascade_options.level_array = {
      CascadeLevel {
          .name = OptName {"L0"},
          .ampl = AmplOptionMap {{"t", {{"cap", 1.0}}}},
      },
  };
  CHECK(cascade_deferred_base_reason(opts, 2).value_or("").contains("ampl"));
}

TEST_CASE("check_ampl_options: keys, sources, errors")  // NOLINT
{
  const auto dir = test::unique_test_dir("ampl_check");
  write_ampl_case(dir);
  auto planning = load_ampl_case(dir);

  SUBCASE("no map: every option at its default")
  {
    REQUIRE(check_ampl_options(planning.system, {}).has_value());
    const auto* cap = ampl_param(planning.system, "t.cap");
    REQUIRE(cap != nullptr);
    CHECK(cap->source.value_or("") == "default");
    CHECK(ampl_param(planning.system, "t.fixed_k")->source.has_value()
          == false);
  }
  SUBCASE("json and cli sources")
  {
    const OptAmplOptions ampl = AmplOptionMap {
        {"t", {{"cap", 10.0}, {"pen", 5000.0}}},
    };
    const std::vector<std::string> cli {"t.pen"};
    REQUIRE(check_ampl_options(planning.system, ampl, cli).has_value());
    CHECK(ampl_param(planning.system, "t.cap")->source.value_or("") == "json");
    CHECK(ampl_param(planning.system, "t.pen")->source.value_or("") == "cli");
  }
  SUBCASE("unknown key: an error with the nearest name")
  {
    const OptAmplOptions ampl = AmplOptionMap {{"t", {{"cpa", 1.0}}}};
    const auto r = check_ampl_options(planning.system, ampl);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("unknown AMPL option 'ampl.t.cpa'"));
    CHECK(r.error().contains("did you mean 'ampl.t.cap'"));
  }
  SUBCASE("unknown module")
  {
    const OptAmplOptions ampl = AmplOptionMap {{"conv_x", {{"cap", 1.0}}}};
    const auto r = check_ampl_options(planning.system, ampl);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("ampl.conv_x.cap"));
  }
  SUBCASE("fixed param")
  {
    const OptAmplOptions ampl = AmplOptionMap {{"t", {{"fixed_k", 1.0}}}};
    const auto r = check_ampl_options(planning.system, ampl);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("not an option"));
  }
  SUBCASE("domain")
  {
    const OptAmplOptions ampl = AmplOptionMap {{"t", {{"pen", -1.0}}}};
    const auto r = check_ampl_options(planning.system, ampl);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("lower bound"));
  }
  SUBCASE("a changed value of a param already folded into a number")
  {
    // `pen` (5000) is the penalty of g2_cap, a number since the parse.  A
    // case reloaded from gtopt_state.json has no PAMPL file to parse again,
    // so --set ampl.t.pen=6000 would be recorded and not applied.
    const OptAmplOptions pen = AmplOptionMap {{"t", {{"pen", 6000.0}}}};
    const auto r = check_ampl_options(planning.system, pen);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("ampl.t.pen"));
    CHECK(r.error().contains("penalty of constraint 'g2_cap'"));
    CHECK(ampl_param(planning.system, "t.pen")->value.value_or(-1.0)
          == doctest::Approx(5000.0));

    // `cap` is resolved when the LP is built: it can change.
    const OptAmplOptions cap = AmplOptionMap {{"t", {{"cap", 20.0}}}};
    REQUIRE(check_ampl_options(planning.system, cap).has_value());
    CHECK(ampl_param(planning.system, "t.cap")->value.value_or(-1.0)
          == doctest::Approx(20.0));
  }
  SUBCASE("the listing")
  {
    const auto list = list_ampl_options(planning.system);
    REQUIRE(list.size() == 2);
    CHECK(list[0].module == "t");
    CHECK(list[0].name == "cap");
    CHECK(list[1].name == "pen");
    CHECK(list[1].folded.size() == 1);
    const auto text = format_ampl_options(list);
    CHECK(text.contains("ampl.t.cap"));
    CHECK(text.contains("g1 cap [MW]"));
    CHECK(format_ampl_options({}).contains("no AMPL options"));
  }

  test::remove_test_path(dir);
}

// Module t in two files, both declaring `cap`.  a.pampl uses it in a row
// (resolved at LP build), b.pampl also as a penalty (a number since the
// parse).  The second declaration is skipped as identical; its fold must
// still be known, or a level value would leave the penalty at 10.
TEST_CASE("PAMPL option declared in two files keeps both folds")  // NOLINT
{
  const auto dir = test::unique_test_dir("ampl_two_files");
  write_ampl_case(dir);
  ampl_write_text(dir / "a.pampl", R"(module t;
param cap >= 0, <= 50, default 10;
constraint g1_cap:
  generator('g1').generation <= cap;
)");
  ampl_write_text(dir / "b.pampl", R"(module t;
param cap >= 0, <= 50, default 10;
constraint g2_cap penalty cap:
  generator('g2').generation <= 100;
)");
  auto parsed = parse_planning_files({(dir / "main.json").string()});
  REQUIRE(parsed.has_value());
  auto planning = std::move(parsed.value());
  planning.system.user_constraint_files = std::vector<Name> {
      "a.pampl",
      "b.pampl",
  };
  REQUIRE(finish_loading_system(planning).has_value());

  const auto* cap = ampl_param(planning.system, "t.cap");
  REQUIRE(cap != nullptr);
  CHECK(cap->folded.value_or(std::vector<Name> {})
        == std::vector<Name> {"penalty of constraint 'g2_cap'"});

  auto sys = planning.system;
  const AmplOptionMap level {{"t", {{"cap", 40.0}}}};
  const auto r = apply_level_ampl_options(sys, planning.system, level, "L1");
  REQUIRE_FALSE(r.has_value());
  CHECK(r.error().contains("penalty of constraint 'g2_cap'"));

  test::remove_test_path(dir);
}

TEST_CASE("apply_level_ampl_options: per level checks")  // NOLINT
{
  const auto dir = test::unique_test_dir("ampl_level");
  write_ampl_case(dir);
  const auto full = load_ampl_case(dir);

  SUBCASE("a value resolved at LP build is set")
  {
    auto sys = full.system;
    const AmplOptionMap level {{"t", {{"cap", 40.0}}}};
    const auto r = apply_level_ampl_options(sys, full.system, level, "L1");
    REQUIRE(r.has_value());
    CHECK(r.value_or(0) == 1);
    const auto* cap = ampl_param(sys, "t.cap");
    REQUIRE(cap != nullptr);
    CHECK(cap->value.value_or(-1.0) == doctest::Approx(40.0));
    CHECK(cap->source.value_or("") == "level:L1");
    // the full case is untouched
    CHECK(ampl_param(full.system, "t.cap")->value.value_or(-1.0)
          == doctest::Approx(10.0));
  }
  SUBCASE("a folded param is an error naming its use")
  {
    auto sys = full.system;
    const AmplOptionMap level {{"t", {{"pen", 6000.0}}}};
    const auto r = apply_level_ampl_options(sys, full.system, level, "L1");
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("penalty of constraint 'g2_cap'"));
    CHECK(r.error().contains("cascade level 'L1'"));
  }
  SUBCASE("a folded param at its current value is accepted")
  {
    auto sys = full.system;
    const AmplOptionMap level {{"t", {{"pen", 5000.0}}}};
    CHECK(apply_level_ampl_options(sys, full.system, level, "L1").has_value());
  }
  SUBCASE("a module the level's filter dropped is a warning")
  {
    System sys = full.system;
    sys.user_param_array.clear();
    sys.user_constraint_array.clear();
    const AmplOptionMap level {{"t", {{"cap", 40.0}}}};
    const auto r = apply_level_ampl_options(sys, full.system, level, "L0");
    REQUIRE(r.has_value());
    CHECK(r.value_or(9) == 0);
  }
  SUBCASE("an unknown key is an error")
  {
    auto sys = full.system;
    const AmplOptionMap level {{"t", {{"caq", 40.0}}}};
    const auto r = apply_level_ampl_options(sys, full.system, level, "L1");
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("did you mean 'ampl.t.cap'"));
  }

  test::remove_test_path(dir);
}

// ── End to end ────────────────────────────────────────────────────────

TEST_CASE("gtopt_main: AMPL option precedence JSON < --set")  // NOLINT
{
  SUBCASE("the PAMPL default")
  {
    const auto dir = test::unique_test_dir("ampl_e2e_default");
    write_ampl_case(dir);
    const auto rc = gtopt_main(MainOptions {
        .planning_files = {(dir / "main.json").string()},
    });
    REQUIRE(rc.has_value());
    CHECK(rc.value_or(-1) == 0);
    CHECK(ampl_phase_obj(dir / "out", 2)
          == doctest::Approx(ampl_case_cost(10.0)));
    test::remove_test_path(dir);
  }
  SUBCASE("the case JSON")
  {
    const auto dir = test::unique_test_dir("ampl_e2e_json");
    write_ampl_case(dir, R"(, "ampl": {"t": {"cap": 20}})");
    const auto rc = gtopt_main(MainOptions {
        .planning_files = {(dir / "main.json").string()},
    });
    REQUIRE(rc.has_value());
    CHECK(rc.value_or(-1) == 0);
    CHECK(ampl_phase_obj(dir / "out", 2)
          == doctest::Approx(ampl_case_cost(20.0)));
    test::remove_test_path(dir);
  }
  SUBCASE("--set wins over the case JSON")
  {
    const auto dir = test::unique_test_dir("ampl_e2e_cli");
    write_ampl_case(dir, R"(, "ampl": {"t": {"cap": 20}})");
    const auto rc = gtopt_main(MainOptions {
        .planning_files = {(dir / "main.json").string()},
        .set_options = {"ampl.t.cap=30"},
    });
    REQUIRE(rc.has_value());
    CHECK(rc.value_or(-1) == 0);
    CHECK(ampl_phase_obj(dir / "out", 2)
          == doctest::Approx(ampl_case_cost(30.0)));
    test::remove_test_path(dir);
  }
  SUBCASE("a case without module and options is unchanged")
  {
    const auto dir = test::unique_test_dir("ampl_e2e_plain");
    write_ampl_case(dir, "", kPlainPampl);
    const auto rc = gtopt_main(MainOptions {
        .planning_files = {(dir / "main.json").string()},
    });
    REQUIRE(rc.has_value());
    CHECK(rc.value_or(-1) == 0);
    CHECK(ampl_phase_obj(dir / "out", 2)
          == doctest::Approx(ampl_case_cost(10.0)));
    const auto planning = load_ampl_case(dir);
    const auto text = planning_to_json_string(planning);
    CHECK_FALSE(text.contains(R"("ampl":)"));
    CHECK_FALSE(text.contains(R"("module":)"));
    CHECK_FALSE(text.contains(R"("option":)"));
    test::remove_test_path(dir);
  }
}

TEST_CASE("gtopt_main: AMPL option errors")  // NOLINT
{
  SUBCASE("unknown key: input error with the nearest name")
  {
    const auto dir = test::unique_test_dir("ampl_e2e_unknown");
    write_ampl_case(dir, R"(, "ampl": {"t": {"cpa": 20}})");
    const auto rc = gtopt_main(MainOptions {
        .planning_files = {(dir / "main.json").string()},
    });
    REQUIRE_FALSE(rc.has_value());
    CHECK(rc.error().contains("ampl.t.cpa"));
    CHECK(rc.error().contains("ampl.t.cap"));
    CHECK(classify_error_exit_code(rc.error()) == exit_code::input_error);
    test::remove_test_path(dir);
  }
  SUBCASE("--list-ampl-options exits before any LP")
  {
    const auto dir = test::unique_test_dir("ampl_e2e_list");
    write_ampl_case(dir);
    const auto rc = gtopt_main(MainOptions {
        .planning_files = {(dir / "main.json").string()},
        .list_ampl_options = true,
    });
    REQUIRE(rc.has_value());
    CHECK(rc.value_or(-1) == 0);
    CHECK_FALSE(fs::exists(dir / "out" / "solution.csv"));
    test::remove_test_path(dir);
  }
}

TEST_CASE("gtopt_main: cascade level AMPL options")  // NOLINT
{
  SUBCASE("JSON < --set < level")
  {
    const auto dir = test::unique_test_dir("ampl_e2e_level");
    write_ampl_case(dir,
                    R"(, "method": "cascade",
    "ampl": {"t": {"cap": 20}},
    "cascade_options": {"level_array": [
      {"uid": 1, "name": "L0", "sddp_options": {"max_iterations": 3}},
      {"uid": 2, "name": "L1", "ampl": {"t": {"cap": 40}},
       "sddp_options": {"max_iterations": 3}}
    ]})");
    const auto rc = gtopt_main(MainOptions {
        .planning_files = {(dir / "main.json").string()},
        .set_options = {"ampl.t.cap=30"},
    });
    REQUIRE(rc.has_value());
    CHECK(rc.value_or(-1) == 0);
    // The last level wrote the outputs with its own cap.
    CHECK(ampl_phase_obj(dir / "out", 2)
          == doctest::Approx(ampl_case_cost(40.0)));
    test::remove_test_path(dir);
  }
  SUBCASE("a level override of a folded param fails")
  {
    const auto dir = test::unique_test_dir("ampl_e2e_folded");
    write_ampl_case(dir,
                    R"(, "method": "cascade",
    "cascade_options": {"level_array": [
      {"uid": 1, "name": "L0", "sddp_options": {"max_iterations": 3}},
      {"uid": 2, "name": "L1", "ampl": {"t": {"pen": 6000}},
       "sddp_options": {"max_iterations": 3}}
    ]})");
    const auto rc = gtopt_main(MainOptions {
        .planning_files = {(dir / "main.json").string()},
    });
    // Either an error result or a non-zero exit code: never a silent run.
    const bool failed = !rc.has_value() || rc.value_or(0) != 0;
    CHECK(failed);
    if (!rc.has_value()) {
      CHECK(rc.error().contains("penalty of constraint"));
    }
    test::remove_test_path(dir);
  }
}

TEST_CASE("CascadePlanningMethod: level ampl rebuilds level 0")  // NOLINT
{
  const auto dir = test::unique_test_dir("ampl_cascade_l0");
  write_ampl_case(dir);
  PlanningLP planning_lp(load_ampl_case(dir));

  CascadeOptions cascade;
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"L0_cap40"},
          .ampl = AmplOptionMap {{"t", {{"cap", 40.0}}}},
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {5},
                  .apertures = Array<Uid> {},
                  .convergence_tol = OptReal {1e-6},
              },
      },
      CascadeLevel {
          .name = OptName {"L1_default"},
          .sddp_options =
              CascadeLevelMethod {
                  .max_iterations = OptInt {5},
                  .apertures = Array<Uid> {},
                  .convergence_tol = OptReal {1e-6},
              },
      },
  };
  SDDPOptions sddp = gtopt::test::engine_sddp_options();
  sddp.max_iterations = 5;
  sddp.convergence_tol = 1e-6;
  sddp.apertures = std::vector<Uid> {};
  CascadePlanningMethod solver(sddp, std::move(cascade));
  REQUIRE(solver.solve(planning_lp, SolverOptions {}).has_value());
  const auto& stats = solver.level_stats();
  REQUIRE(stats.size() == 2);
  CHECK(stats[0].upper_bound == doctest::Approx(2.0 * ampl_case_cost(40.0)));
  // the next level starts again from the global values
  CHECK(stats[1].upper_bound == doctest::Approx(2.0 * ampl_case_cost(10.0)));
  CHECK(ampl_param(planning_lp.planning().system, "t.cap")->value.value_or(-1.0)
        == doctest::Approx(10.0));

  test::remove_test_path(dir);
}
