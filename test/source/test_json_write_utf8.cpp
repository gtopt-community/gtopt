// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_json_write_utf8.cpp
 * @brief JSON writers repair invalid UTF-8 (follow-up)
 * @date      2026-12-07
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * daw_json_link's writer over-reads a string that ends in a truncated
 * UTF-8 sequence.  The loaders refuse invalid UTF-8, but paths, argv,
 * environment values and names read from Parquet reach the writers too.
 * `to_json_text` (json_write.hpp) and the hand-escaping writers
 * (`json_escape_string`) replace invalid sequences by U+FFFD.  Under ASan
 * the over-read fails these tests on the old code.  The strings below
 * are longer than the small-string buffer, so they live on the heap and
 * a read past the end hits the redzone.
 */

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <tuple>
#include <variant>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <doctest/doctest.h>
#include <gtopt/cascade_progress.hpp>
#include <gtopt/constraint_parser.hpp>
#include <gtopt/cut_audit.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json/json_planning.hpp>
#include <gtopt/json/json_write.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/solver_status_document.hpp>
#include <parquet/arrow/writer.h>

#include "log_capture.hpp"
#include "test_paths.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr std::string_view wu_fffd {"\xEF\xBF\xBD"};

[[nodiscard]] bool wu_valid(std::string_view text)
{
  return !find_invalid_utf8(text).has_value();
}

[[nodiscard]] std::string wu_slurp(const std::filesystem::path& p)
{
  std::ifstream in(p, std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

}  // namespace

TEST_CASE("repair_utf8 replaces each maximal ill-formed subpart")  // NOLINT
{
  const auto rep = [](std::string_view s) { return repaired_utf8(s); };
  const std::string r {wu_fffd};

  std::string ok = "Central \xC3\x91uble \xE2\x82\xAC";
  CHECK_FALSE(repair_utf8(ok));
  CHECK(ok == "Central \xC3\x91uble \xE2\x82\xAC");

  CHECK(rep("ab\xE2") == "ab" + r);
  CHECK(rep("\xE2\x82") == r);  // truncated 3-byte: one U+FFFD
  CHECK(rep("\xF0\x9F\x98") == r);  // truncated 4-byte: one U+FFFD
  CHECK(rep("x\xC3"
            "ab")
        == "x" + r + "ab");  // the ASCII is kept
  CHECK(rep("\xFF\xFE") == r + r);
  CHECK(rep("\xC0\x80") == r + r);  // overlong
  CHECK(rep("\xED\xA0\x80")
        == std::format("{0}{0}{0}", wu_fffd));  // encoded surrogate
  CHECK(rep("\x80z") == r + "z");  // stray continuation
  CHECK(wu_valid(rep("a\xE2\x82\xFF\xC3")));
}

TEST_CASE("to_json_text repairs strings before daw's writer")  // NOLINT
{
  SUBCASE("a plain string and a vector")
  {
    const std::string bad = "output_dir_long_enough_for_the_heap_\xE2";
    const auto one = to_json_text(bad, "test");
    CHECK(wu_valid(one));
    CHECK(one.contains(wu_fffd));

    const std::vector<std::string> files {"a.parquet", bad};
    const auto many = to_json_text(files, "test");
    CHECK(wu_valid(many));
    CHECK(many.contains("a.parquet"));
  }

  SUBCASE("map keys and values")
  {
    const std::map<std::string, std::string> m {
        {"key_long_enough_for_the_heap_\xE2", "value_long_enough_heap_\xC3"},
    };
    CHECK(find_invalid_utf8_fields(m).size() == 2);
    const auto js = to_json_text(m, "test");
    CHECK(wu_valid(js));
  }

  SUBCASE("a Planning: field paths, members of make_tuple contracts")
  {
    Planning p;
    p.system.name = "system_name_long_enough_for_the_heap_\xE2";
    p.simulation.stage_array.push_back({
        .uid = Uid {1},
        .name = "stage_name_long_enough_for_the_heap_\xE2",
        .first_block = 0,
        .count_block = 1,
    });
    const auto fields = find_invalid_utf8_fields(p);
    REQUIRE(fields.size() == 2);
    CHECK(std::ranges::find(fields, std::string {"system.name"})
          != fields.end());
    CHECK(std::ranges::find(fields,
                            std::string {"simulation.stage_array[0].name"})
          != fields.end());

    const auto js = planning_to_json_string(p);
    CHECK(wu_valid(js));
    CHECK(js.contains(
        std::format("system_name_long_enough_for_the_heap_{}", wu_fffd)));
    CHECK(js.contains(
        std::format("stage_name_long_enough_for_the_heap_{}", wu_fffd)));
    // the source is not modified (the repair works on a copy)
    CHECK(p.system.name.ends_with('\xE2'));
  }

  SUBCASE("valid text is written unchanged")
  {
    Planning p;
    p.system.name = "Central \xC3\x91uble";
    CHECK(find_invalid_utf8_fields(p).empty());
    CHECK(planning_to_json_string(p).contains("Central \xC3\x91uble"));
  }
}

TEST_CASE("to_json_text skips what can hold no string")  // NOLINT
{
  using json_write_detail::may_hold_string;
  // numbers, and ranges / optionals / tuples of them: never walked
  static_assert(!may_hold_string<double>());
  static_assert(!may_hold_string<std::vector<double>>());
  static_assert(!may_hold_string<std::vector<std::vector<double>>>());
  static_assert(!may_hold_string<std::optional<std::vector<int>>>());
  static_assert(!may_hold_string<std::variant<double, std::vector<double>>>());
  static_assert(!may_hold_string<std::map<int, std::vector<double>>>());
  static_assert(!may_hold_string<std::tuple<int, double>>());
  static_assert(!may_hold_string<Uid>());
  // anything that may reach a string: walked
  static_assert(may_hold_string<std::string>());
  static_assert(may_hold_string<std::filesystem::path>());
  static_assert(may_hold_string<std::vector<std::optional<std::string>>>());
  static_assert(may_hold_string<
                std::variant<double, std::vector<double>, std::string>>());
  static_assert(may_hold_string<std::map<std::string, double>>());
  static_assert(may_hold_string<std::map<int, std::string>>());
  static_assert(may_hold_string<std::tuple<int, std::string>>());
  static_assert(may_hold_string<Planning>());
  static_assert(may_hold_string<OptRealFieldSched>());  // file name

  // a large numeric range costs no walk and is written unchanged
  const std::vector<std::vector<double>> profile(
      100, std::vector<double>(1000, 0.25));
  CHECK(find_invalid_utf8_fields(profile).empty());
  CHECK(to_json_text(profile, "test") == daw::json::to_json(profile));
}

TEST_CASE("to_json_text: field paths of the lazy walk")  // NOLINT
{
  const std::string bad = "value_long_enough_for_the_heap_\xE2";

  // the value itself
  CHECK(find_invalid_utf8_fields(bad) == std::vector<std::string> {"<value>"});

  // nested indices
  const std::vector<std::vector<std::string>> nested {
      {"ok"},
      {bad, "ok"},
  };
  CHECK(find_invalid_utf8_fields(nested)
        == std::vector<std::string> {"[1][0]"});

  // an invalid key, then a value under it: the path shows the key repaired
  const std::map<std::string, std::vector<std::string>> m {
      {"key_long_enough_for_the_heap_\xE2", {"fine", bad}},
      {"good", {bad}},
  };
  const auto fields = find_invalid_utf8_fields(m);
  REQUIRE(fields.size() == 3);
  CHECK(std::ranges::find(fields, std::string {"good[0]"}) != fields.end());
  CHECK(std::ranges::find(fields, std::string {"<key>"}) != fields.end());
  CHECK(std::ranges::find(
            fields, std::format("key_long_enough_for_the_heap_{}[1]", wu_fffd))
        != fields.end());

  // a contracted value: member names and indices
  Planning p;
  p.simulation.stage_array.push_back({
      .uid = Uid {1},
      .first_block = 0,
  });
  p.simulation.stage_array.push_back({
      .uid = Uid {2},
      .name = bad,
      .first_block = 1,
  });
  CHECK(find_invalid_utf8_fields(p)
        == std::vector<std::string> {"simulation.stage_array[1].name"});
}

TEST_CASE("to_json_text: valid planning is written byte for byte")  // NOLINT
{
  // the fast path: one read-only walk, then daw on the value itself
  const auto file =
      std::filesystem::path {GTOPT_TEST_CASES_DIR} / "ieee_9b" / "ieee_9b.json";
  auto parsed = parse_planning_files({file.string()});
  REQUIRE_MESSAGE(parsed.has_value(), parsed.error_or(""));
  const auto& planning = *parsed;
  CHECK(find_invalid_utf8_fields(planning).empty());

  const test::LogCapture logs;
  const auto plain = daw::json::to_json(planning);
  CHECK(to_json_text(planning, "planning JSON") == plain);
  CHECK(planning_to_json_string(planning) == plain);
  CHECK_FALSE(logs.contains("invalid UTF-8"));
}

TEST_CASE("to_json_text: invalid text is repaired with a warning")  // NOLINT
{
  Planning p;
  p.system.name = "system_name_long_enough_for_the_heap_\xE2";
  p.simulation.stage_array.push_back({
      .uid = Uid {1},
      .name = "stage_name_long_enough_\xC3"
              "ab",
      .first_block = 0,
      .count_block = 1,
  });
  const test::LogCapture logs;
  const auto js = to_json_text(p, "planning JSON");
  CHECK(wu_valid(js));
  CHECK(js.contains(
      std::format("system_name_long_enough_for_the_heap_{}", wu_fffd)));
  CHECK(js.contains(std::format("stage_name_long_enough_{}ab", wu_fffd)));
  CHECK(logs.contains(
      "planning JSON: invalid UTF-8 in 'system.name' replaced by U+FFFD"));
  CHECK(
      logs.contains("planning JSON: invalid UTF-8 in "
                    "'simulation.stage_array[0].name' replaced by U+FFFD"));
  // the source is untouched, the output equals daw on a repaired copy
  CHECK(p.system.name.ends_with('\xE2'));
  Planning fixed = p;
  repair_utf8(fixed.system.name);
  fixed.simulation.stage_array[0].name =
      repaired_utf8(p.simulation.stage_array[0].name.value_or(""));
  CHECK(js == daw::json::to_json(fixed));
}

TEST_CASE("solver status with a non-UTF-8 plugin path")  // NOLINT
{
  SolverStatusDocument doc;
  doc.status = "running";
  doc.solver_plugins = std::vector<StatusPluginReport> {{
      .name = "highs",
      .path = "/opt/gtopt/lib/plugins_long_enough_\xE2/libgtopt_solver.so\xE2",
  }};
  const auto js = solver_status_to_json(doc);
  REQUIRE_FALSE(js.empty());
  CHECK(wu_valid(js));
  CHECK(js.contains(wu_fffd));
}

TEST_CASE("cascade progress in a non-UTF-8 directory, end to end")  // NOLINT
{
  // A real directory whose name is not UTF-8 (Linux paths are bytes):
  // the checkpoint lives there and records its cuts file path.
  const auto root = test::unique_test_dir("json_write_utf8");
  const auto dir = root / "cascade_run_long_enough_\xE2\x82";
  std::filesystem::create_directories(dir);
  const auto progress_path = dir / "cascade_progress.json";

  CascadeProgress progress;
  progress.run_id = "run_id_long_enough_for_the_heap";
  progress.levels.push_back({
      .index = 0,
      .name = "L0",
      .status = CascadeLevelStatus::done,
      .converged = true,
      .iters = 3,
      .global_iter_after = 3,
      .cuts_file = (dir / "cuts_level_0.parquet").string(),
  });
  REQUIRE(save_cascade_progress(progress, progress_path).has_value());

  const auto text = wu_slurp(progress_path);
  CHECK(wu_valid(text));
  CHECK(text.contains(wu_fffd));
  const auto back = load_cascade_progress(progress_path);
  REQUIRE(back.has_value());
  CHECK(back->levels.size() == 1);
  std::filesystem::remove_all(root);
}

TEST_CASE("hand-escaped writers repair too (run manifest)")  // NOLINT
{
  const auto esc = json_escape_string("argv_long_enough_for_the_heap_\xE2");
  CHECK(wu_valid(esc));
  CHECK(esc.contains(wu_fffd));
  CHECK(json_escape_string("a\"b") == "a\\\"b");
}

TEST_CASE("a Parquet column name that is not UTF-8, end to end")  // NOLINT
{
  // A certified cut file whose column name is not UTF-8 and has the
  // wrong type: the reader's error names it, and the verify report (a
  // JSON output) carries that message.
  const auto dir = test::unique_test_dir("json_write_utf8_pq");
  const auto file = dir / "cuts.parquet";
  const std::string bad_name = "Reservoir:state_long_enough_\xE2";
  arrow::Int64Builder b;
  REQUIRE(b.Append(1).ok());
  std::shared_ptr<arrow::Array> col;
  REQUIRE(b.Finish(&col).ok());
  const auto table = arrow::Table::Make(
      arrow::schema({arrow::field(bad_name, arrow::int64())}), {col});
  {
    auto out = arrow::io::FileOutputStream::Open(file.string());
    REQUIRE(out.ok());
    REQUIRE(parquet::arrow::WriteTable(
                *table, arrow::default_memory_pool(), *out, 1024)
                .ok());
    REQUIRE((*out)->Close().ok());
  }

  const auto report = cuts::verify_cut_file(file, {});
  REQUIRE_FALSE(report.problems.empty());
  const auto js = report.to_json();
  CHECK(wu_valid(js));
  CHECK(js.contains(std::format("state_long_enough_{}", wu_fffd)));
  std::filesystem::remove_all(dir);
}

TEST_CASE("daw's writer is reached only through to_json_text")  // NOLINT
{
  // The choke point: a direct daw::json::to_json bypasses the UTF-8
  // repair.  Scan the sources (not the tests) for one.
  const auto root = std::filesystem::path {GTOPT_TEST_FIXTURES_DIR}
                        .parent_path()
                        .parent_path();
  std::vector<std::string> offenders;
  for (const auto* sub : {"source", "include", "standalone", "plugins"}) {
    if (!std::filesystem::exists(root / sub)) {
      continue;
    }
    for (const auto& e :
         std::filesystem::recursive_directory_iterator(root / sub))
    {
      const auto ext = e.path().extension();
      if (!e.is_regular_file() || (ext != ".cpp" && ext != ".hpp")
          || e.path().filename() == "json_write.hpp")
      {
        continue;
      }
      const auto text = wu_slurp(e.path());
      if (text.contains("daw::json::to_json(")
          || text.contains("daw::json::to_json<"))
      {
        offenders.push_back(e.path().string());
      }
    }
  }
  CAPTURE(offenders);
  CHECK(offenders.empty());
}
