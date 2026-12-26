// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cascade_level_file_filter.cpp
 * @brief     Element origins, `system.system_files` fragments and the
 *            cascade level `exclude_files` / `only_files` filter.
 * @date      2026-12-22
 *
 * Case: 1 bus, 2 phases of 1 h, 50 MW load; g1 at 10 $/MWh and g2 at
 * 100 $/MWh in `main.json`.  The "agreement" is a self-contained pair:
 * `agree.json` (a `system_files` fragment of `main.json`: generator g3
 * at 50 $/MWh and `user_constraint_files: ["agree.pampl"]`) and
 * `agree.pampl` (`param cap_mw = 10`, `g1 <= cap_mw`, `g3 >= 1`).
 *
 * With the agreement a phase costs 10*10 + 40*50 = 2100 $; without it
 * (g3 and the cap gone) 50*10 = 500 $.
 */

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <doctest/doctest.h>
#include <gtopt/cascade_method.hpp>
#include <gtopt/cascade_options.hpp>
#include <gtopt/case_file_filter.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/element_origin.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/main_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_options.hpp>
#include <gtopt/system_arrays.hpp>
#include <gtopt/system_file_loader.hpp>
#include <gtopt/user_constraint_lp.hpp>

#include "sddp_engine_test_options.hpp"
#include "test_csv_helpers.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

constexpr double kFilterCostWithAgreement = 2100.0;
constexpr double kFilterCostWithout = 500.0;

constexpr std::string_view kAgreePampl = R"(param cap_mw = 10;
constraint g1_cap "cheap unit capped by the agreement":
  generator('g1').generation <= cap_mw;
constraint g3_min "agreement unit runs":
  generator('g3').generation >= 1;
)";

constexpr std::string_view kAgreeJson = R"({"system": {
  "generator_array": [
    {"uid": 3, "name": "g3", "bus": "b1", "pmax": 100, "gcost": 50}
  ],
  "user_constraint_files": ["agree.pampl"]
}})";

void filter_write_text(const fs::path& path, std::string_view text)
{
  fs::create_directories(path.parent_path());
  std::ofstream out(path);
  out << text;
}

/// The main planning JSON.  @p method_block is spliced into `options`;
/// @p system_files is the body of `system.system_files`.
std::string filter_main_json(const fs::path& dir,
                             const fs::path& output_dir,
                             std::string_view method_block,
                             std::string_view system_files)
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
    "sddp_options": {{"max_iterations": 3}},
    {}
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
    "name": "filter",
    "bus_array": [{{"uid": 1, "name": "b1"}}],
    "generator_array": [
      {{"uid": 1, "name": "g1", "bus": "b1", "pmax": 100, "gcost": 10}},
      {{"uid": 2, "name": "g2", "bus": "b1", "pmax": 100, "gcost": 100}}
    ],
    "demand_array": [{{"uid": 1, "name": "d1", "bus": "b1", "lmax": 50}}],
    "system_files": [{}]
  }}
}})",
                     dir.string(),
                     output_dir.string(),
                     method_block,
                     system_files);
}

/// Write main.json + agree.json + agree.pampl into @p dir.
void write_filter_case(const fs::path& dir,
                       std::string_view method_block = R"("method": "sddp")",
                       std::string_view system_files = R"("agree.json")")
{
  filter_write_text(
      dir / "main.json",
      filter_main_json(dir, dir / "out", method_block, system_files));
  filter_write_text(dir / "agree.json", kAgreeJson);
  filter_write_text(dir / "agree.pampl", kAgreePampl);
}

/// main.json parsed through the planning-file path and finished, exactly
/// as `gtopt_main` prepares it.
Planning load_filter_case(const fs::path& dir)
{
  auto parsed = parse_planning_files({(dir / "main.json").string()});
  REQUIRE(parsed.has_value());
  auto planning = std::move(parsed.value());
  const auto fin = finish_loading_system(planning);
  REQUIRE(fin.has_value());
  return planning;
}

[[nodiscard]] bool filter_has_generator(const System& sys,
                                        std::string_view name)
{
  return std::ranges::any_of(
      sys.generator_array, [&](const Generator& g) { return g.name == name; });
}

[[nodiscard]] std::string filter_first_origin(const System& sys,
                                              std::string_view array,
                                              Uid uid,
                                              std::string_view name)
{
  const auto* files = sys.element_origins.files_of(array, uid, name);
  return files == nullptr || files->empty() ? std::string {} : files->front();
}

[[nodiscard]] std::size_t filter_uc_count(SystemLP& system_lp)
{
  system_lp.rebuild_collections_if_needed();
  return system_lp.elements<UserConstraintLP>().size();
}

double filter_solution_obj(const fs::path& out_dir, int phase_uid)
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

auto filter_level_method() -> CascadeLevelMethod
{
  return CascadeLevelMethod {
      .max_iterations = OptInt {5},
      .apertures = Array<Uid> {},
      .convergence_tol = OptReal {1e-6},
  };
}

auto filter_sddp_opts() -> SDDPOptions
{
  SDDPOptions opts = gtopt::test::engine_sddp_options();
  opts.max_iterations = 5;
  opts.convergence_tol = 1e-6;
  opts.apertures = std::vector<Uid> {};
  return opts;
}

}  // namespace

TEST_CASE("case_file_pattern_matches: exact names and globs")  // NOLINT
{
  CHECK(case_file_pattern_matches("laja.pampl", "laja.pampl"));
  CHECK_FALSE(case_file_pattern_matches("laja.pampl", "maule.pampl"));
  CHECK_FALSE(case_file_pattern_matches("laja", "laja.pampl"));
  CHECK(case_file_pattern_matches("laja*", "laja_water_rights.json"));
  CHECK(case_file_pattern_matches("laja*", "laja.pampl"));
  CHECK(case_file_pattern_matches("*_water_rights.json",
                                  "maule_water_rights.json"));
  CHECK_FALSE(case_file_pattern_matches("*_water_rights.json", "maule.pampl"));
  CHECK(case_file_pattern_matches("*", "anything.json"));
  CHECK(case_file_pattern_matches("?aja.pampl", "laja.pampl"));
  CHECK_FALSE(case_file_pattern_matches("?laja.pampl", "laja.pampl"));
  CHECK(case_file_pattern_matches("[lm]*.pampl", "maule.pampl"));
  CHECK_FALSE(case_file_pattern_matches("[!lm]*.pampl", "maule.pampl"));
  CHECK(case_file_pattern_matches("[a-z]aja.pampl", "laja.pampl"));
  // an unterminated class is a literal '['
  CHECK(case_file_pattern_matches("[x", "[x"));
  CHECK(case_file_pattern_matches("a*b*c", "aXXbYYc"));
  CHECK_FALSE(case_file_pattern_matches("a*b*c", "aXXbYY"));
}

TEST_CASE("ElementOrigins: add, lookup, merge, basename")  // NOLINT
{
  ElementOrigins origins;
  CHECK(origins.empty());
  origins.add("flow_right_array", Uid {5}, "fr", "dir/laja_water_rights.json");
  origins.add("flow_right_array", Uid {5}, "fr", "laja_water_rights.json");
  origins.add("user_param_array", unknown_uid, "p", "laja.pampl");
  CHECK(origins.size() == 2);
  const auto* fr = origins.files_of("flow_right_array", Uid {5}, "fr");
  REQUIRE(fr != nullptr);
  CHECK(fr->size() == 1);
  CHECK(fr->front() == "laja_water_rights.json");
  CHECK(origins.files_of("flow_right_array", Uid {6}, "fr") == nullptr);
  CHECK(origins.files_of("volume_right_array", Uid {5}, "fr") == nullptr);

  ElementOrigins other;
  other.add("user_param_array", unknown_uid, "p", "maule.pampl");
  other.add("bus_array", Uid {1}, "b1", "main.json");
  origins.merge(std::move(other));
  const auto* p = origins.files_of("user_param_array", unknown_uid, "p");
  REQUIRE(p != nullptr);
  CHECK(*p == std::vector<std::string> {"laja.pampl", "maule.pampl"});
  CHECK(origins.files()
        == std::set<std::string> {
            "laja.pampl",
            "laja_water_rights.json",
            "main.json",
            "maule.pampl",
        });
  CHECK(ElementOrigins::basename("/a/b/c.json") == "c.json");

  // set() replaces; no files = no origin (a synthesised element)
  origins.set("bus_array", Uid {1}, "b1", {"net.json"});
  const auto* b1 = origins.files_of("bus_array", Uid {1}, "b1");
  REQUIRE(b1 != nullptr);
  CHECK(*b1 == std::vector<std::string> {"net.json"});
  origins.set("bus_array", Uid {1}, "b1", {});
  CHECK(origins.files_of("bus_array", Uid {1}, "b1") == nullptr);
}

TEST_CASE("system_arrays: visitor and element identity")  // NOLINT
{
  System sys;
  std::size_t visited = 0;
  bool all_arrays = true;
  for_each_system_array(sys,
                        [&](std::string_view key, const auto& /*array*/)
                        {
                          ++visited;
                          all_arrays = all_arrays && key.ends_with("_array");
                        });
  CHECK(visited == system_array_count);
  CHECK(all_arrays);

  const UserParam param {.name = "p"};
  CHECK(element_identity(param).first == unknown_uid);
  CHECK(element_identity(param).second == "p");
}

TEST_CASE("system_files: fragments merged and every element tagged")  // NOLINT
{
  const auto dir = test::unique_test_dir("filter_origins");
  write_filter_case(dir);

  const auto planning = load_filter_case(dir);
  const auto& sys = planning.system;
  CHECK(filter_has_generator(sys, "g1"));
  CHECK(filter_has_generator(sys, "g3"));
  CHECK(sys.user_constraint_array.size() == 2);
  CHECK(filter_first_origin(sys, "generator_array", Uid {1}, "g1")
        == "main.json");
  CHECK(filter_first_origin(sys, "generator_array", Uid {3}, "g3")
        == "agree.json");
  CHECK(filter_first_origin(sys, "bus_array", Uid {1}, "b1") == "main.json");
  CHECK(filter_first_origin(sys, "user_param_array", unknown_uid, "cap_mw")
        == "agree.pampl");
  for (const auto& uc : sys.user_constraint_array) {
    CAPTURE(uc.name);
    CHECK(filter_first_origin(sys, "user_constraint_array", uc.uid, uc.name)
          == "agree.pampl");
  }
  CHECK(sys.element_origins.files()
        == std::set<std::string> {"agree.json", "agree.pampl", "main.json"});
  // merged: no pending fragment is left for a re-serialised planning
  CHECK(sys.system_files.empty());

  SUBCASE("a fragment also given on the command line is an error")
  {
    const auto twice = parse_planning_files({
        (dir / "main.json").string(),
        (dir / "agree.json").string(),
    });
    REQUIRE_FALSE(twice.has_value());
    CHECK(twice.error().contains("read twice"));
  }

  SUBCASE("a missing fragment is an error naming it")
  {
    filter_write_text(
        dir / "ghost.json",
        filter_main_json(
            dir, dir / "out", R"("method": "sddp")", R"("no.json")"));
    const auto missing = parse_planning_files({(dir / "ghost.json").string()});
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error().contains("no.json"));
  }

  test::remove_test_path(dir);
}

TEST_CASE("apply_case_file_filter: what is left out")  // NOLINT
{
  const auto dir = test::unique_test_dir("filter_apply");
  write_filter_case(dir);

  SUBCASE("no list: nothing changes")
  {
    auto planning = load_filter_case(dir);
    const auto before = planning.system.generator_array.size();
    const auto ucs = planning.system.user_constraint_array.size();
    const auto r = apply_case_file_filter(planning.system, {}, {});
    REQUIRE(r.has_value());
    CHECK(r.value_or(CaseFileFilterReport {.total = 9}).total == 0);
    CHECK(planning.system.generator_array.size() == before);
    CHECK(planning.system.user_constraint_array.size() == ucs);
  }

  SUBCASE("exclude the agreement pair")
  {
    auto planning = load_filter_case(dir);
    const std::vector<Name> exclude {"agree.json", "agree.pampl"};
    const auto r = apply_case_file_filter(planning.system, exclude, {});
    REQUIRE(r.has_value());
    const auto report = r.value_or(CaseFileFilterReport {});
    CHECK(filter_has_generator(planning.system, "g1"));
    CHECK(filter_has_generator(planning.system, "g2"));
    CHECK_FALSE(filter_has_generator(planning.system, "g3"));
    CHECK(planning.system.user_constraint_array.empty());
    CHECK(planning.system.user_param_array.empty());
    CHECK(planning.system.bus_array.size() == 1);
    CHECK(planning.system.demand_array.size() == 1);
    CHECK(report.total == 4);
    CHECK(report.files
          == std::vector<std::string> {"agree.json", "agree.pampl"});
    CHECK(report.dropped.at("agree.json").at("generator_array") == 1);
    CHECK(report.dropped.at("agree.pampl").at("user_constraint_array") == 2);
    CHECK(report.dropped.at("agree.pampl").at("user_param_array") == 1);
    const auto lines = format_case_file_filter_report(report);
    REQUIRE(lines.size() == 2);
    CHECK(lines[0] == "agree.json: 1 generator_array");
    CHECK(lines[1].contains("2 user_constraint_array"));
  }

  SUBCASE("a glob selects the same pair")
  {
    auto planning = load_filter_case(dir);
    const std::vector<Name> exclude {"agree*"};
    const auto r = apply_case_file_filter(planning.system, exclude, {});
    REQUIRE(r.has_value());
    CHECK(r.value_or(CaseFileFilterReport {}).total == 4);
    CHECK_FALSE(filter_has_generator(planning.system, "g3"));
  }

  SUBCASE("only_files keeps the main file alone")
  {
    auto planning = load_filter_case(dir);
    const std::vector<Name> only {"main.json"};
    const auto r = apply_case_file_filter(planning.system, {}, only);
    REQUIRE(r.has_value());
    CHECK(r.value_or(CaseFileFilterReport {}).total == 4);
    CHECK(filter_has_generator(planning.system, "g1"));
    CHECK_FALSE(filter_has_generator(planning.system, "g3"));
    CHECK(planning.system.user_constraint_array.empty());
  }

  SUBCASE("both lists set is an error")
  {
    auto planning = load_filter_case(dir);
    const std::vector<Name> exclude {"agree.json"};
    const std::vector<Name> only {"main.json"};
    const auto r = apply_case_file_filter(planning.system, exclude, only);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("both"));
    CHECK(filter_has_generator(planning.system, "g3"));
  }

  SUBCASE("an entry that matches no case file is an error")
  {
    auto planning = load_filter_case(dir);
    const std::vector<Name> exclude {"agre.json"};
    const auto r = apply_case_file_filter(planning.system, exclude, {});
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("agre.json"));
    CHECK(r.error().contains("matches no case file"));
  }

  SUBCASE("dangling: the kept PAMPL names the left-out generator")
  {
    auto planning = load_filter_case(dir);
    const std::vector<Name> exclude {"agree.json"};
    const auto r = apply_case_file_filter(planning.system, exclude, {});
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("g3_min"));
    CHECK(r.error().contains("'g3'"));
    CHECK(r.error().contains("agree.json"));
    CHECK(r.error().contains("agree.pampl"));
  }

  test::remove_test_path(dir);
}

TEST_CASE("apply_case_file_filter: dangling references")  // NOLINT
{
  // A JSON element and a user-constraint param, origins set by hand.
  auto planning = parse_planning_json(R"({"system": {
    "bus_array": [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"}],
    "generator_array": [
      {"uid": 1, "name": "gx", "bus": "b2", "pmax": 10, "gcost": 1}
    ],
    "user_param_array": [{"name": "k_frag", "value": 2}],
    "user_constraint_array": [
      {"uid": 1, "name": "uses_k",
       "expression": "k_frag * generator('gx').generation <= 10"}
    ]
  }})");
  auto& sys = planning.system;
  sys.element_origins.add("bus_array", Uid {1}, "b1", "main.json");
  sys.element_origins.add("bus_array", Uid {2}, "b2", "frag.json");
  sys.element_origins.add("generator_array", Uid {1}, "gx", "main.json");
  sys.element_origins.add(
      "user_param_array", unknown_uid, "k_frag", "frag.json");
  sys.element_origins.add(
      "user_constraint_array", Uid {1}, "uses_k", "main.json");

  const std::vector<Name> exclude {"frag.json"};
  const auto r = apply_case_file_filter(sys, exclude, {});
  REQUIRE_FALSE(r.has_value());
  const auto& err = r.error();
  CAPTURE(err);
  // the JSON element: generator gx -> bus b2
  CHECK(err.contains("generator_array 'gx'"));
  CHECK(err.contains("'b2' via 'bus'"));
  // the user constraint: param identifier k_frag
  CHECK(err.contains("user_constraint_array 'uses_k'"));
  CHECK(err.contains("'k_frag'"));
  CHECK(err.contains("2 kept element reference(s)"));
}

TEST_CASE("CascadeLevel: exclude_files / only_files JSON and merge")  // NOLINT
{
  const auto planning = parse_planning_json(R"({"options": {
    "method": "cascade",
    "cascade_options": {"level_array": [
      {"uid": 1, "name": "L0",
       "exclude_files": ["laja_water_rights.json", "laja.pampl"]},
      {"uid": 2, "name": "L1", "only_files": ["main.json"]},
      {"uid": 3, "name": "L2"}
    ]}
  }})");
  const auto& levels = planning.options.cascade_options.level_array;
  REQUIRE(levels.size() == 3);
  CHECK(levels[0].exclude_files
        == std::vector<Name> {"laja_water_rights.json", "laja.pampl"});
  CHECK(levels[0].only_files.empty());
  CHECK(levels[1].only_files == std::vector<Name> {"main.json"});
  CHECK(levels[2].exclude_files.empty());
  CHECK(levels[2].only_files.empty());

  CascadeLevel base {.exclude_files = {"a.json"}};
  base.merge(CascadeLevel {.name = OptName {"x"}});
  CHECK(base.exclude_files == std::vector<Name> {"a.json"});
  base.merge(CascadeLevel {.exclude_files = {"b.json"}});
  CHECK(base.exclude_files == std::vector<Name> {"b.json"});

  PlanningOptions opts;
  opts.method = MethodType::cascade;
  opts.cascade_options.level_array = {
      CascadeLevel {
          .name = OptName {"L0"},
          .exclude_files = {"agree.json"},
      },
  };
  const auto reason = cascade_deferred_base_reason(opts, 2).value_or("");
  CHECK(reason.contains("L0"));
  CHECK(reason.contains("exclude_files"));
}

TEST_CASE(  // NOLINT
    "Cascade: L0 without the agreement files, the next level with them")
{
  const auto dir = test::unique_test_dir("filter_cascade");
  write_filter_case(dir, R"("method": "cascade")");

  PlanningLP planning_lp(load_filter_case(dir));
  // The caller LP is the full case: both agreement rules.
  CHECK(filter_uc_count(planning_lp.system(SceneIndex {0}, PhaseIndex {0}))
        == 2);

  CascadeOptions cascade;
  cascade.level_array = {
      CascadeLevel {
          .name = OptName {"L0_no_agreement"},
          .exclude_files = {"agree.json", "agree.pampl"},
          .sddp_options = filter_level_method(),
      },
      CascadeLevel {
          .name = OptName {"L1_full"},
          .sddp_options = filter_level_method(),
      },
  };
  CascadePlanningMethod solver(filter_sddp_opts(), std::move(cascade));
  REQUIRE(solver.solve(planning_lp, SolverOptions {}).has_value());
  const auto& stats = solver.level_stats();
  REQUIRE(stats.size() == 2);
  // L0: no g3, no cap (no agreement rows); L1: the full case again.
  CHECK(stats[0].upper_bound == doctest::Approx(2.0 * kFilterCostWithout));
  CHECK(stats[1].upper_bound
        == doctest::Approx(2.0 * kFilterCostWithAgreement));
  // The level filter worked on a copy: the caller's planning is whole.
  CHECK(filter_has_generator(planning_lp.planning().system, "g3"));
  CHECK(planning_lp.planning().system.user_constraint_array.size() == 2);

  test::remove_test_path(dir);
}

TEST_CASE(  // NOLINT
    "gtopt_main: cascade level exclude_files from the case JSON")
{
  const auto dir = test::unique_test_dir("filter_main");
  write_filter_case(dir,
                    R"("method": "cascade",
    "cascade_options": {"level_array": [
      {"uid": 1, "name": "L0", "exclude_files": ["agree.json", "agree.pampl"],
       "sddp_options": {"max_iterations": 3}},
      {"uid": 2, "name": "L1", "sddp_options": {"max_iterations": 3}}
    ]})");

  const auto rc = gtopt_main(MainOptions {
      .planning_files = {(dir / "main.json").string()},
  });
  REQUIRE(rc.has_value());
  CHECK(rc.value_or(-1) == 0);
  // The last level ran the full case: the agreement rules are binding.
  // Phase 1's objective also holds alpha, the future cost of phase 2.
  CHECK(filter_solution_obj(dir / "out", 1)
        == doctest::Approx(2.0 * kFilterCostWithAgreement));
  CHECK(filter_solution_obj(dir / "out", 2)
        == doctest::Approx(kFilterCostWithAgreement));
  CHECK(fs::is_directory(dir / "out" / "UserConstraint"));

  test::remove_test_path(dir);
}

// The snapshot is one file, so without the recorded origins every element
// of the replay came from `gtopt_state.json` and the L0 patterns matched no
// case file (an error).
TEST_CASE(  // NOLINT
    "gtopt_main: gtopt_state.json replays a case with exclude_files")
{
  const auto dir = test::unique_test_dir("filter_replay");
  write_filter_case(dir,
                    R"("method": "cascade",
    "cascade_options": {"level_array": [
      {"uid": 1, "name": "L0", "exclude_files": ["agree.json", "agree.pampl"],
       "sddp_options": {"max_iterations": 3}},
      {"uid": 2, "name": "L1", "sddp_options": {"max_iterations": 3}}
    ]})");
  const auto rc = gtopt_main(MainOptions {
      .planning_files = {(dir / "main.json").string()},
  });
  REQUIRE(rc.has_value());
  REQUIRE(rc.value_or(-1) == 0);
  const auto state = (dir / "out" / "gtopt_state.json").string();

  // The elements read back name their original files, not the snapshot.
  auto parsed = parse_planning_files({state});
  REQUIRE(parsed.has_value());
  const auto planning = std::move(parsed.value());
  CHECK_FALSE(planning.element_origins.has_value());
  const auto& sys = planning.system;
  CHECK(filter_first_origin(sys, "generator_array", Uid {1}, "g1")
        == "main.json");
  CHECK(filter_first_origin(sys, "generator_array", Uid {3}, "g3")
        == "agree.json");
  CHECK(filter_first_origin(sys, "user_param_array", unknown_uid, "cap_mw")
        == "agree.pampl");
  CHECK(sys.element_origins.files()
        == std::set<std::string> {"agree.json", "agree.pampl", "main.json"});

  const auto rc2 = gtopt_main(MainOptions {
      .planning_files = {state},
      .output_directory = (dir / "out2").string(),
  });
  REQUIRE(rc2.has_value());
  CHECK(rc2.value_or(-1) == 0);
  // The last level is the full case again: 2 phases of 2100 $.
  CHECK(filter_solution_obj(dir / "out2", 1)
        == doctest::Approx(2.0 * kFilterCostWithAgreement));

  test::remove_test_path(dir);
}

// `main.json` is given by a path relative to the current directory and names
// its directories relative to itself.  Written as `<dir>/input` relative to
// the current directory, the replay resolved it again against `<dir>/out`.
TEST_CASE(  // NOLINT
    "gtopt_main: gtopt_state.json holds absolute directories")
{
  const auto dir = test::unique_test_dir("snapshot_dirs");
  fs::create_directories(dir / "input");
  filter_write_text(
      dir / "main.json",
      filter_main_json("input", "out", R"("method": "monolithic")", ""));
  const auto rc = gtopt_main(MainOptions {
      .planning_files = {fs::relative(dir / "main.json").string()},
  });
  REQUIRE(rc.has_value());
  CHECK(rc.value_or(-1) == 0);

  const auto parsed =
      parse_planning_files({(dir / "out" / "gtopt_state.json").string()});
  REQUIRE(parsed.has_value());
  const auto root = fs::weakly_canonical(dir);
  const auto& options = parsed->options;
  CHECK(fs::path {options.input_directory.value_or("")} == root / "input");
  CHECK(fs::path {options.output_directory.value_or("")} == root / "out");
  // no exclude_files: the snapshot has no origin table
  CHECK(filter_first_origin(parsed->system, "generator_array", Uid {1}, "g1")
        == "gtopt_state.json");

  test::remove_test_path(dir);
}

TEST_CASE(  // NOLINT
    "gtopt_main: a dangling reference fails the cascade level")
{
  const auto dir = test::unique_test_dir("filter_main_dangling");
  write_filter_case(dir,
                    R"("method": "cascade",
    "cascade_options": {"level_array": [
      {"uid": 1, "name": "L0", "exclude_files": ["agree.json"],
       "sddp_options": {"max_iterations": 3}},
      {"uid": 2, "name": "L1", "sddp_options": {"max_iterations": 3}}
    ]})");

  const auto rc = gtopt_main(MainOptions {
      .planning_files = {(dir / "main.json").string()},
  });
  // Either an error result or a non-zero exit code: never a silent run.
  const bool failed = !rc.has_value() || rc.value_or(0) != 0;
  CHECK(failed);

  test::remove_test_path(dir);
}
