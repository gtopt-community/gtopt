// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_merge_by_uid.cpp
 * @brief     The multi-file merge rule: shared fixture, canonical JSON tree,
 *            planning --merge-rule parity
 */

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <format>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/attestation.hpp>
#include <gtopt/gtopt_cli.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/json_canonical.hpp>
#include <gtopt/merge_by_uid.hpp>

#include "test_paths.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

[[nodiscard]] std::string slurp(const fs::path& p)
{
  std::ifstream in(p, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void spit(const fs::path& p, std::string_view text)
{
  std::ofstream out(p, std::ios::binary);
  out << text;
}

/// The node at the dotted @p path of @p root, or nullptr.
[[nodiscard]] const jcs::JsonNode* at_path(const jcs::JsonNode& root,
                                           std::string_view path)
{
  const jcs::JsonNode* cur = &root;
  while (cur != nullptr && !path.empty()) {
    const auto dot = path.find('.');
    cur = cur->find(path.substr(0, dot));
    path = dot == std::string_view::npos ? std::string_view {}
                                         : path.substr(dot + 1);
  }
  return cur;
}

[[nodiscard]] CaseMerger merge_texts(const std::vector<std::string>& texts)
{
  CaseMerger m;
  for (std::size_t i = 0; i < texts.size(); ++i) {
    std::ignore = m.add_text(texts[i], std::format("f{}.json", i));
  }
  return m;
}

}  // namespace

TEST_CASE("merge_by_uid shared fixture")  // NOLINT
{
  const auto text =
      slurp(fs::path {GTOPT_TEST_FIXTURES_DIR} / "merge_by_uid" / "cases.json");
  const auto fixture = jcs::parse(text);
  REQUIRE(fixture.has_value());
  const auto* cases = fixture->find("cases");
  REQUIRE(cases != nullptr);
  REQUIRE(cases->items.size() >= 20);

  for (const auto& c : cases->items) {
    const auto* name = c.find("name");
    REQUIRE(name != nullptr);
    CAPTURE(name->text);
    std::vector<std::string> files;
    for (const auto& f : c.find("files")->items) {
      files.push_back(jcs::write(f));
    }
    const auto m = merge_texts(files);
    const auto* ok = c.find("ok");
    REQUIRE(ok != nullptr);
    CHECK(m.ok() == ok->boolean);
    if (const auto* count = c.find("count"); count != nullptr) {
      const auto* arr = at_path(m.merged(), c.find("array")->text);
      REQUIRE(arr != nullptr);
      CHECK(arr->items.size() == std::stoul(count->text));
    }
    if (const auto* kinds = c.find("kinds"); kinds != nullptr) {
      REQUIRE(m.issues().size() == kinds->items.size());
      for (std::size_t i = 0; i < kinds->items.size(); ++i) {
        CHECK(to_string(m.issues()[i].kind) == kinds->items[i].text);
      }
    }
    if (const auto* merged = c.find("merged"); merged != nullptr) {
      CHECK(m.merged_text() == merged->text);
    }
  }
}

TEST_CASE("merge_by_uid rule details")  // NOLINT
{
  SUBCASE("a name is unique per array, not across arrays")
  {
    const auto m = merge_texts({
        R"({"bus_array":[{"uid":1,"name":"x"}],
            "generator_array":[{"uid":1,"name":"x"}]})",
        R"({"generator_array":[{"uid":2,"name":"x"}]})",
    });
    REQUIRE(m.issues().size() == 1);
    CHECK(m.issues()[0].kind == MergeIssueKind::name_conflict);
    CHECK(m.issues()[0].path == "generator_array");
    CHECK(m.issues()[0].name == "x");
    CHECK(m.issues()[0].first_file == "f0.json");
    CHECK(m.issues()[0].second_file == "f1.json");
  }

  SUBCASE("a name repeated inside one file is not a conflict")
  {
    // block names repeat per stage (cases/unit_study_demo)
    const auto m = merge_texts({
        R"({"block_array":[{"uid":1,"name":"night"},
                           {"uid":2,"name":"night"}]})",
        R"({"block_array":[{"uid":3,"name":"day"}]})",
    });
    CHECK(m.ok());
    CHECK(m.merged().find("block_array")->items.size() == 3);
  }

  SUBCASE("numbers: exact canonical value, input token in the output")
  {
    const auto m = merge_texts({
        R"({"x":0.23076923076923078,"y":0.00017123287671232877,)"
        R"("z":1.1415525114155253e-09,"w":1.0})",
    });
    REQUIRE(m.ok());
    // canonical: shortest round trip of the correctly rounded value
    CHECK(jcs::write(m.merged())
          == R"({"w":1,"x":0.23076923076923078,)"
             R"("y":0.00017123287671232877,"z":1.1415525114155253e-9})");
    // merged output: the tokens as written
    CHECK(m.merged_text()
          == R"({"w":1.0,"x":0.23076923076923078,)"
             R"("y":0.00017123287671232877,"z":1.1415525114155253e-09})");
  }

  SUBCASE("the same uid in two arrays is two elements")
  {
    const auto m = merge_texts({
        R"({"bus_array":[{"uid":1,"name":"a"}]})",
        R"({"line_array":[{"uid":1,"name":"a","bus_a":1}]})",
    });
    CHECK(m.ok());
    CHECK(m.elements().size() == 2);
  }

  SUBCASE("conflict messages name both files")
  {
    const auto m = merge_texts({
        R"({"bus_array":[{"uid":7,"name":"a","v":1}]})",
        R"({"bus_array":[{"uid":7,"name":"a","v":2}]})",
    });
    REQUIRE(m.issues().size() == 1);
    CHECK(m.issues()[0].uid == "7");
    CHECK(m.issues()[0].message.contains("f0.json"));
    CHECK(m.issues()[0].message.contains("f1.json"));
    // the first definition is kept
    CHECK(m.merged_text() == R"({"bus_array":[{"name":"a","uid":7,"v":1}]})");
  }

  SUBCASE("uid 1 and 1.0 are one uid; a string uid is another")
  {
    const auto m = merge_texts({
        R"({"a_array":[{"uid":1}]})",
        R"({"a_array":[{"uid":1.0},{"uid":"1"}]})",
    });
    CHECK(m.ok());
    CHECK(at_path(m.merged(), "a_array")->items.size() == 2);
  }

  SUBCASE("a null uid is no uid")
  {
    const auto m = merge_texts({
        R"({"a_array":[{"uid":null,"v":1},{"uid":null,"v":1}]})",
    });
    CHECK(m.ok());
    CHECK(at_path(m.merged(), "a_array")->items.size() == 2);
  }

  SUBCASE("default annotation arrays repeat a uid on purpose")
  {
    // gtopt-stability side-cars: the uid of a provenance / repair record
    // is the uid of the element it describes; one line repaired twice
    // (line_data + z_floor) and a bus and a line with one uid are legal
    const auto m = merge_texts({
        R"({"network_repair_array":[
              {"element":"line","uid":240,"kind":"line_data"},
              {"element":"line","uid":240,"kind":"z_floor"},
              {"element":"bus","uid":240,"kind":"outside_island"}],
            "provenance_array":[{"array":"gencls_array","uid":1}],
            "unmapped_array":[{"block":"X","uid":1}]})",
        R"({"network_repair_array":[
              {"element":"line","uid":240,"kind":"z_floor","detail":"b"}],
            "provenance_array":[{"array":"genrou_array","uid":1}],
            "unmapped_array":[{"block":"Y","uid":1}]})",
    });
    CHECK(m.ok());
    CHECK(at_path(m.merged(), "network_repair_array")->items.size() == 4);
    CHECK(at_path(m.merged(), "provenance_array")->items.size() == 2);
    CHECK(at_path(m.merged(), "unmapped_array")->items.size() == 2);
    const MergeByUidOptions dflt;
    CHECK(std::ranges::contains(dflt.annotation_arrays,
                                std::string {"network_repair_array"}));
  }

  SUBCASE("custom annotation arrays")
  {
    CaseMerger m {MergeByUidOptions {.annotation_arrays = {"note_array"}}};
    CHECK(m.add_text(R"({"note_array":[{"uid":1,"t":"a"}]})", "a").has_value());
    CHECK(m.add_text(R"({"note_array":[{"uid":1,"t":"b"}]})", "b").has_value());
    CHECK(m.add_text(R"({"provenance_array":[{"uid":1,"t":"a"}]})", "c")
              .has_value());
    CHECK(m.add_text(R"({"provenance_array":[{"uid":1,"t":"b"}]})", "d")
              .has_value());
    // provenance_array is no annotation array any more: a uid conflict
    REQUIRE(m.issues().size() == 1);
    CHECK(m.issues()[0].path == "provenance_array");
    CHECK(at_path(m.merged(), "note_array")->items.size() == 2);
  }

  SUBCASE("a malformed file is an issue and an error, the merge goes on")
  {
    CaseMerger m;
    CHECK_FALSE(m.add_text("{\"a\": ", "bad.json").has_value());
    CHECK(m.add_text(R"({"a":1})", "good.json").has_value());
    REQUIRE(m.issues().size() == 1);
    CHECK(m.issues()[0].kind == MergeIssueKind::invalid_json);
    CHECK(m.issues()[0].second_file == "bad.json");
    CHECK(m.merged_text() == R"({"a":1})");
  }

  SUBCASE("a type conflict keeps the first value")
  {
    const auto m = merge_texts({
        R"({"options":{"x":[1,2]}})",
        R"({"options":{"x":{"y":1}}})",
    });
    REQUIRE(m.issues().size() == 1);
    CHECK(m.issues()[0].kind == MergeIssueKind::type_conflict);
    CHECK(m.issues()[0].path == "options.x");
    CHECK(m.issues()[0].first_file == "f0.json");
    CHECK(m.merged_text() == R"({"options":{"x":[1,2]}})");
  }

  SUBCASE("a plain array member is replaced, not merged")
  {
    const auto m = merge_texts({
        R"({"files":["a","b"]})",
        R"({"files":["c"]})",
    });
    CHECK(m.ok());
    CHECK(m.merged_text() == R"({"files":["c"]})");
  }

  SUBCASE("a value after a null in an earlier file is taken")
  {
    const auto m = merge_texts({
        R"({"o":{"a":null}})",
        R"({"o":{"a":{"b":1}}})",
    });
    CHECK(m.ok());
    CHECK(m.merged_text() == R"({"o":{"a":{"b":1}}})");
  }

  SUBCASE("file order does not change an accepted element")
  {
    const std::vector<std::string> a {
        R"({"x_array":[{"uid":1,"name":"p","v":1.0}]})",
        R"({"x_array":[{"name":"p","v":1,"uid":1},{"uid":2,"name":"q"}]})",
    };
    const auto ab = merge_texts(a);
    const auto ba = merge_texts({a[1], a[0]});
    CHECK(ab.ok());
    CHECK(ba.ok());
    // same set of elements (the array order follows the files)
    CHECK(ab.elements().size() == ba.elements().size());
  }
}

TEST_CASE("merge_by_uid report and files")  // NOLINT
{
  SUBCASE("report_json is canonical and complete")
  {
    const auto m = merge_texts({
        R"({"b_array":[{"uid":1,"name":"a"}]})",
        R"({"b_array":[{"uid":1,"name":"a","z":2}]})",
    });
    const auto report = jcs::parse(m.report_json());
    REQUIRE(report.has_value());
    CHECK_FALSE(report->find("ok")->boolean);
    CHECK(report->find("issues")->items.size() == 1);
    CHECK(report->find("elements")->items.size() == 1);
    CHECK(report->find("elements")->items[0].find("file")->text == "f0.json");
    CHECK(report->find("merged")->find("b_array")->items.size() == 1);
    // the writer output re-parses to the same bytes
    CHECK(jcs::write(*report) == m.report_json());
  }

  SUBCASE("merge_case_files and gtopt --dump-case")
  {
    const auto dir = gtopt::test::unique_test_dir("merge_by_uid");
    const auto a = dir / "a.json";
    const auto b = dir / "b.json";
    spit(a, R"({"system":{"bus_array":[{"uid":1,"name":"b1"}]}})");
    spit(b,
         R"({"system":{"bus_array":[{"uid":1,"name":"b1"},
                                    {"uid":2,"name":"b2"}]}})");
    const std::vector<fs::path> files {a, b};
    const auto merged = merge_case_files(files);
    REQUIRE(merged.has_value());
    CHECK(merged->ok());
    CHECK(merged->elements().size() == 2);

    std::ostringstream out;
    std::ostringstream err;
    CHECK(dump_case({a.string(), b.string()}, out, err) == 0);
    CHECK(out.str() == merged->report_json() + "\n");

    spit(b, R"({"system":{"bus_array":[{"uid":1,"name":"other"}]}})");
    std::ostringstream out2;
    CHECK(dump_case({a.string(), b.string()}, out2, err) == 2);
    CHECK(out2.str().contains("uid_conflict"));

    std::ostringstream out3;
    CHECK(dump_case({}, out3, err) != 0);
    CHECK(dump_case({(dir / "missing.json").string()}, out3, err) == 2);
    fs::remove_all(dir);
  }
}

TEST_CASE("jcs tree parse and write")  // NOLINT
{
  SUBCASE("numbers")
  {
    CHECK(jcs::number_text("1.0") == "1");
    CHECK(jcs::number_text("-0") == "0");
    CHECK(jcs::number_text("1e21") == "1e+21");
    CHECK(jcs::number_text("12345678901234567890") == "12345678901234567890");
    CHECK(jcs::number_text("0.000001") == "0.000001");
    CHECK(jcs::number_text("1e-7") == "1e-7");
  }

  SUBCASE("members are sorted, arrays keep their order")
  {
    const auto n = jcs::parse(R"({"b":[3,1,2],"a":"x\ny","c":true})");
    REQUIRE(n.has_value());
    CHECK(jcs::write(*n) == R"({"a":"x\ny","b":[3,1,2],"c":true})");
  }

  SUBCASE("drop_null_members")
  {
    const auto n = jcs::parse(R"({"a":null,"b":{"c":null,"d":[null]}})");
    REQUIRE(n.has_value());
    CHECK(jcs::write(*n, {.drop_null_members = true})
          == R"({"b":{"d":[null]}})");
    CHECK(jcs::write(*n) == R"({"a":null,"b":{"c":null,"d":[null]}})");
  }

  SUBCASE("errors")
  {
    CHECK(jcs::parse("").error() == "empty JSON text");
    CHECK(jcs::parse(R"({"a":1,"a":2})").error().contains("duplicate member"));
    CHECK_FALSE(jcs::parse(R"({"a":})").has_value());
    std::string deep(300, '[');
    deep += std::string(300, ']');
    CHECK(jcs::parse(deep).error().contains("nested too deeply"));
  }

  SUBCASE("order and duplicates, few and many members, UTF-16 order")
  {
    // U+E000 sorts after U+10000 in UTF-16 (surrogates), before in UTF-8
    const auto u = jcs::parse("{\"\uE000\":1,\"\U00010000\":2,\"z\":3}");
    REQUIRE(u.has_value());
    CHECK(jcs::write(*u) == "{\"z\":3,\"\U00010000\":2,\"\uE000\":1}");
    for (const int n : {3, 24, 25, 60}) {
      CAPTURE(n);
      std::string doc = "{";
      std::string sorted = "{";
      for (int k = 0; k < n; ++k) {
        doc += std::format("\"m{:02}\":{},", n - 1 - k, n - 1 - k);
        sorted += std::format("{}\"m{:02}\":{}", k == 0 ? "" : ",", k, k);
      }
      const auto ok = jcs::parse(doc + "\"m99\":0}");
      REQUIRE(ok.has_value());
      CHECK(jcs::write(*ok) == sorted + ",\"m99\":0}");
      const auto dup = jcs::parse(doc + "\"m01\":0}");
      REQUIRE_FALSE(dup.has_value());
      CHECK(dup.error().contains("duplicate member"));
      CHECK(dup.error().contains("m01"));
    }
  }

  SUBCASE("strings: escapes inside and at the ends")
  {
    const auto n = jcs::parse(R"({"a":"\"x\\y\u0001\u00f1\t"})");
    REQUIRE(n.has_value());
    CHECK(jcs::write(*n) == "{\"a\":\"\\\"x\\\\y\\u0001\u00f1\\t\"}");
  }

  SUBCASE("integer_digits off = the attestation layout")
  {
    const auto n =
        jcs::parse(R"({"a":12345678901234567890})", {.integer_digits = false});
    REQUIRE(n.has_value());
    CHECK(jcs::write(*n) == R"({"a":12345678901234567000})");
    CHECK(attestation::jcs_canonicalize(R"({"a":12345678901234567890})")
              .value_or("")
          == R"({"a":12345678901234567000})");
  }

  SUBCASE("erase_member_paths does not enter arrays")
  {
    auto n = jcs::parse(R"({"a":{"b":1,"c":2},"d":[{"b":1}]})");
    REQUIRE(n.has_value());
    const std::vector<std::string_view> paths {"a.b", "d.b"};
    jcs::erase_member_paths(*n, paths);
    CHECK(jcs::write(*n) == R"({"a":{"c":2},"d":[{"b":1}]})");
  }

  SUBCASE("find")
  {
    const auto n = jcs::parse(R"({"a":1})");
    REQUIRE(n.has_value());
    CHECK(n->find("a") != nullptr);
    CHECK(n->find("z") == nullptr);
    CHECK(n->find("a")->find("x") == nullptr);
  }
}

TEST_CASE("--merge-rule by-uid gives the legacy planning")  // NOLINT
{
  CHECK(parse_planning_merge_rule("legacy") == PlanningMergeRule::legacy);
  CHECK(parse_planning_merge_rule("by-uid") == PlanningMergeRule::by_uid);
  CHECK(parse_planning_merge_rule("by_uid") == PlanningMergeRule::by_uid);
  CHECK_FALSE(parse_planning_merge_rule("append").has_value());

  SUBCASE("every case under cases/")
  {
    std::size_t compared = 0;
    for (const auto& e : fs::directory_iterator {GTOPT_TEST_CASES_DIR}) {
      const auto file = e.path() / (e.path().filename().string() + ".json");
      if (!e.is_directory() || !fs::is_regular_file(file)) {
        continue;
      }
      CAPTURE(file.string());
      const std::vector<std::string> files {file.string()};
      const auto legacy = parse_planning_files(files);
      if (!legacy) {
        continue;  // not a planning legacy accepts: nothing to compare
      }
      const auto by_uid =
          parse_planning_files(files, {}, {}, PlanningMergeRule::by_uid);
      REQUIRE(by_uid.has_value());
      const auto a = planning_to_json_string(*by_uid);
      const auto b = planning_to_json_string(*legacy);
      if (a != b) {
        // the first difference, with context
        const auto [ia, ib] = std::ranges::mismatch(a, b);
        const auto at = static_cast<std::size_t>(ia - a.begin());
        const auto from = at > 120 ? at - 120 : 0;
        CAPTURE(a.substr(from, 240));
        CAPTURE(b.substr(from, 240));
        FAIL_CHECK("by-uid planning differs from legacy at byte " << at);
      }
      ++compared;
    }
    CHECK(compared >= 50);
  }

  SUBCASE("a split case")
  {
    const auto dir = gtopt::test::unique_test_dir("merge_rule_split");
    const auto opts = dir / "opts.json";
    const auto sys = dir / "sys.json";
    const auto extra = dir / "extra.json";
    spit(
        opts,
        R"({"options":{"model_options":{"demand_fail_cost":500,"use_single_bus":true}},
             "simulation":{"block_array":[{"uid":1,"duration":1}],
                           "stage_array":[{"uid":1,"first_block":0,
                                           "count_block":1}],
                           "scenario_array":[{"uid":1}]}})");
    spit(sys,
         R"({"system":{"name":"s","bus_array":[{"uid":1,"name":"b1"}],
             "generator_array":[{"uid":1,"name":"g1","bus":1,"gcost":10,
                                 "capacity":100}]}})");
    spit(extra,
         R"({"options":{"model_options":{"demand_fail_cost":700}},
             "system":{"demand_array":[{"uid":1,"name":"d1","bus":1,
                                        "capacity":50}]}})");
    const std::vector<std::string> files {
        opts.string(), sys.string(), extra.string()};
    const auto legacy = parse_planning_files(files);
    const auto by_uid =
        parse_planning_files(files, {}, {}, PlanningMergeRule::by_uid);
    if (!legacy) {
      FAIL_CHECK(legacy.error());
    }
    if (!by_uid) {
      FAIL_CHECK(by_uid.error());
    }
    REQUIRE(legacy.has_value());
    REQUIRE(by_uid.has_value());
    CHECK(planning_to_json_string(*by_uid) == planning_to_json_string(*legacy));
    CHECK(by_uid->system.demand_array.size() == 1);

    SUBCASE("an identical repeat is accepted by by-uid only")
    {
      const std::vector<std::string> twice {
          opts.string(), sys.string(), sys.string()};
      const auto rep =
          parse_planning_files(twice, {}, {}, PlanningMergeRule::by_uid);
      REQUIRE(rep.has_value());
      CHECK(rep->system.bus_array.size() == 1);
      const auto leg = parse_planning_files(twice);
      REQUIRE(leg.has_value());
      CHECK(leg->system.bus_array.size() == 2);  // fails later, at LP build
    }

    SUBCASE("a different repeat is an error naming both files")
    {
      const auto other = dir / "other.json";
      spit(other,
           R"({"system":{"bus_array":[{"uid":1,"name":"b1","voltage":220}]}})");
      const std::vector<std::string> bad {
          opts.string(), sys.string(), other.string()};
      const auto rep =
          parse_planning_files(bad, {}, {}, PlanningMergeRule::by_uid);
      REQUIRE_FALSE(rep.has_value());
      CHECK(rep.error().contains("uid_conflict"));
      CHECK(rep.error().contains("sys.json"));
      CHECK(rep.error().contains("other.json"));
    }
    fs::remove_all(dir);
  }
}
