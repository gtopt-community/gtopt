// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_compressed_json_input.cpp
 * @brief     JSON input read from `.json.zst` / `.json.gz` (#857)
 * @date      2026-12-05
 *
 * Every JSON input reader accepts a compressed file: planning files
 * (`-s case`, `case.json.zst`, `gtopt dir/`), `system_file` and the JSON
 * `user_constraint_file`.  A plain file wins over `.gz`, which wins over
 * `.zst`; an explicit compressed name is read as given.  The text is
 * decompressed in memory, so strict validation, error positions, the run
 * manifest and the solve are those of the plain file.  Policy files are
 * never read compressed.
 */

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <arrow/api.h>
#include <arrow/io/compressed.h>
#include <arrow/io/file.h>
#include <arrow/util/compression.h>
#include <doctest/doctest.h>
#include <gtopt/compressed_text_file.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/resolve_planning_args.hpp>
#include <gtopt/resource_limits.hpp>
#include <gtopt/run_manifest.hpp>
#include <gtopt/run_policy.hpp>
#include <gtopt/system_file_loader.hpp>

#include "test_paths.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

/// Write @p content to @p path compressed with @p codec (Arrow streams).
void cjson_write_packed(
    const std::filesystem::path& path,
    std::string_view content,
    arrow::Compression::type codec = arrow::Compression::ZSTD)
{
  auto file = arrow::io::FileOutputStream::Open(path.string());
  REQUIRE(file.ok());
  auto maybe_codec = arrow::util::Codec::Create(codec);
  REQUIRE(maybe_codec.ok());
  auto out = arrow::io::CompressedOutputStream::Make(maybe_codec->get(), *file);
  REQUIRE(out.ok());
  REQUIRE(
      (*out)->Write(content.data(), static_cast<int64_t>(content.size())).ok());
  REQUIRE((*out)->Close().ok());
}

void cjson_write_plain(const std::filesystem::path& path,
                       std::string_view content)
{
  std::ofstream out {path, std::ios::binary};
  out << content;
}

[[nodiscard]] std::string cjson_slurp(const std::filesystem::path& path)
{
  const std::ifstream in {path, std::ios::binary};
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

constexpr std::string_view kPlanning = R"({
  "options": {
    "output_compression": "uncompressed",
    "model_options": {"demand_fail_cost": 1000}
  },
  "simulation": {
    "block_array": [{"uid": 1, "duration": 1}],
    "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
    "scenario_array": [{"uid": 1}]
  },
  "system": {
    "name": "packed",
    "bus_array": [{"uid": 1, "name": "b1"}],
    "generator_array": [
      {"uid": 1, "name": "g1", "bus": 1, "gcost": 10.0, "capacity": 200.0}
    ],
    "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "capacity": 50.0}]
  }
})";

/// `kPlanning` with a different system name (to see which file was read).
[[nodiscard]] std::string cjson_named(std::string_view name)
{
  std::string text {kPlanning};
  const auto pos = text.find("\"packed\"");
  text.replace(pos, 8, std::format("\"{}\"", name));
  return text;
}

}  // namespace

TEST_CASE("compressed_text_file: names, variants, precedence")  // NOLINT
{
  const auto dir = test::unique_test_dir("cjson_names");

  CHECK(is_compressed_text_file("a/x.json.zst"));
  CHECK(is_compressed_text_file("a/x.json.gz"));
  CHECK_FALSE(is_compressed_text_file("a/x.json"));
  CHECK_FALSE(is_compressed_text_file("a/x.zstd"));
  // the suffix of the native name, case sensitive (as on every platform)
  CHECK(is_compressed_text_file("a/.gz"));
  CHECK(is_compressed_text_file("x.zst"));
  CHECK_FALSE(is_compressed_text_file("a/x.json.GZ"));
  CHECK_FALSE(is_compressed_text_file("gz"));
  CHECK_FALSE(is_compressed_text_file(""));

  CHECK(text_file_stem("d/x.json", ".json").value_or("") == "d/x");
  CHECK(text_file_stem("d/x.json.gz", ".json").value_or("") == "d/x");
  CHECK(text_file_stem("d/x.json.zst", ".json").value_or("") == "d/x");
  CHECK_FALSE(text_file_stem("d/x.csv", ".json").has_value());
  CHECK_FALSE(text_file_stem("d/.json", ".json").has_value());
  CHECK(text_file_stem("d/x.csv.zst", ".csv").value_or("") == "d/x");

  SUBCASE("only .json.zst: the named .json reads it")
  {
    cjson_write_packed(dir / "a.json.zst", kPlanning);
    CHECK(resolve_json_file(dir / "a.json") == dir / "a.json.zst");
    CHECK(read_text_file(dir / "a.json.zst").value_or("") == kPlanning);
    CHECK(read_json_input_text(dir / "a.json.zst").value_or("") == kPlanning);
  }

  SUBCASE("only .json.gz")
  {
    cjson_write_packed(dir / "g.json.gz", kPlanning, arrow::Compression::GZIP);
    CHECK(resolve_json_file(dir / "g.json") == dir / "g.json.gz");
    CHECK(read_text_file(dir / "g.json.gz").value_or("") == kPlanning);
  }

  SUBCASE("plain wins over .gz, .gz over .zst; explicit names as given")
  {
    cjson_write_plain(dir / "p.json", "plain");
    cjson_write_packed(dir / "p.json.gz", "gz", arrow::Compression::GZIP);
    cjson_write_packed(dir / "p.json.zst", "zst");
    CHECK(existing_text_file_variants(dir / "p", ".json").size() == 3);
    CHECK(resolve_json_file(dir / "p.json") == dir / "p.json");
    CHECK(resolve_json_file(dir / "p.json.zst") == dir / "p.json.zst");
    CHECK(read_json_input_text(dir / "p.json.zst").value_or("") == "zst");
    std::filesystem::remove(dir / "p.json");
    CHECK(resolve_json_file(dir / "p.json") == dir / "p.json.gz");
  }

  SUBCASE("other names and missing files are returned unchanged")
  {
    CHECK(resolve_json_file(dir / "none.json") == dir / "none.json");
    CHECK(resolve_json_file(dir / "x.pampl") == dir / "x.pampl");
    CHECK_FALSE(read_text_file(dir / "none.json.zst").has_value());
    CHECK_FALSE(read_json_input_text(dir / "none.json").has_value());
  }

  SUBCASE("the size cap applies to the decompressed content")
  {
    const std::string big(8192, ' ');
    cjson_write_packed(dir / "bomb.json.zst", big);
    CHECK(std::filesystem::file_size(dir / "bomb.json.zst") < 1024);
    const auto capped = read_text_file(dir / "bomb.json.zst", 4096);
    REQUIRE_FALSE(capped.has_value());
    CHECK(capped.error().contains("4096"));
    CHECK(read_text_file(dir / "bomb.json.zst", 8192).has_value());
    const auto slurped = slurp_text_file(dir / "bomb.json.zst", 4096);
    CHECK(slurped.status().IsCapacityError());
  }

  SUBCASE("a corrupt .json.zst is an error, not a crash")
  {
    cjson_write_plain(dir / "bad.json.zst", "not zstd at all");
    CHECK_FALSE(read_json_input_text(dir / "bad.json.zst").has_value());
  }

  std::filesystem::remove_all(dir);
}

TEST_CASE("parse_planning_files: .json.zst / .json.gz planning")  // NOLINT
{
  const auto dir = test::unique_test_dir("cjson_parse");

  SUBCASE("bare stem falls back to case.json.zst, same Planning as plain")
  {
    cjson_write_plain(dir / "plain.json", kPlanning);
    cjson_write_packed(dir / "packed.json.zst", kPlanning);
    const auto plain = parse_planning_files({(dir / "plain").string()});
    const auto packed = parse_planning_files({(dir / "packed").string()});
    REQUIRE_MESSAGE(plain.has_value(), plain.error_or(""));
    REQUIRE_MESSAGE(packed.has_value(), packed.error_or(""));
    CHECK(packed->system.name == plain->system.name);
    CHECK(packed->system.generator_array.size() == 1);
    CHECK(packed->simulation.block_array.size()
          == plain->simulation.block_array.size());
    // `case.json` named but only `case.json.zst` stored.
    CHECK(parse_planning_files({(dir / "packed.json").string()}).has_value());
  }

  SUBCASE("explicit .json.zst and .json.gz names")
  {
    cjson_write_packed(dir / "z.json.zst", cjson_named("zst"));
    cjson_write_packed(
        dir / "g.json.gz", cjson_named("gz"), arrow::Compression::GZIP);
    const auto z = parse_planning_files({(dir / "z.json.zst").string()});
    const auto g = parse_planning_files({(dir / "g.json.gz").string()});
    REQUIRE_MESSAGE(z.has_value(), z.error_or(""));
    REQUIRE_MESSAGE(g.has_value(), g.error_or(""));
    CHECK(z->system.name == "zst");
    CHECK(g->system.name == "gz");
  }

  SUBCASE("plain wins over the compressed variants")
  {
    cjson_write_plain(dir / "c.json", cjson_named("plain"));
    cjson_write_packed(
        dir / "c.json.gz", cjson_named("gz"), arrow::Compression::GZIP);
    cjson_write_packed(dir / "c.json.zst", cjson_named("zst"));
    auto r = parse_planning_files({(dir / "c").string()});
    REQUIRE(r.has_value());
    CHECK(r->system.name == "plain");
    std::filesystem::remove(dir / "c.json");
    r = parse_planning_files({(dir / "c").string()});
    REQUIRE(r.has_value());
    CHECK(r->system.name == "gz");
    // The explicit name still reads the zstd one.
    r = parse_planning_files({(dir / "c.json.zst").string()});
    REQUIRE(r.has_value());
    CHECK(r->system.name == "zst");
  }

  SUBCASE("input_directory fallback finds the compressed file")
  {
    std::filesystem::create_directories(dir / "in");
    cjson_write_packed(dir / "in" / "case.json.zst", kPlanning);
    const auto r = parse_planning_files({"case"}, (dir / "in").string());
    REQUIRE_MESSAGE(r.has_value(), r.error_or(""));
    CHECK(r->system.name == "packed");
  }

  SUBCASE("JSON errors in a compressed file keep their position")
  {
    cjson_write_packed(dir / "bad.json.zst", "{\n  \"options\": {\n    oops\n");
    const auto r = parse_planning_files({(dir / "bad").string()});
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("bad.json.zst"));
    CHECK(r.error().contains("line"));
  }

  SUBCASE("unknown fields are still rejected (strict validation)")
  {
    std::string text {kPlanning};
    text.insert(text.find("\"options\""), "\"no_such_field\": 1,\n  ");
    cjson_write_packed(dir / "strict.json.zst", text);
    const auto r = parse_planning_files({(dir / "strict").string()});
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("strict.json.zst"));
  }

  SUBCASE("the run manifest records the compressed file actually read")
  {
    cjson_write_packed(dir / "m.json.zst", kPlanning);
    auto& m = RunManifest::instance();
    m.begin_run();
    m.enable();
    REQUIRE(parse_planning_files({(dir / "m").string()}).has_value());
    bool found = false;
    for (const auto& e : m.entries()) {
      if (e.role == manifest_role::planning_json
          && e.abs_path.ends_with("m.json.zst"))
      {
        found = true;
        // The hash is of the bytes on disk (the compressed bytes).
        CHECK(e.size == std::filesystem::file_size(dir / "m.json.zst"));
        CHECK_FALSE(e.sha256.empty());
      }
    }
    CHECK(found);
    m.begin_run();
  }

  SUBCASE("peek_planning_directories reads a compressed file")
  {
    std::string text {kPlanning};
    text.insert(text.find("\"output_compression\""),
                "\"output_directory\": \"peek_out\",\n    ");
    cjson_write_packed(dir / "peek.json.zst", text);
    const auto peek = peek_planning_directories({(dir / "peek").string()});
    CHECK(peek.output_directory.value_or("") == "peek_out");
  }

  std::filesystem::remove_all(dir);
}

TEST_CASE("resolve_planning_args: compressed planning files")  // NOLINT
{
  const auto dir = test::unique_test_dir("cjson_args");

  SUBCASE("directory argument -> dir/dir.json.zst")
  {
    const auto case_dir = dir / "my_case";
    std::filesystem::create_directories(case_dir);
    cjson_write_packed(case_dir / "my_case.json.zst", "{}");
    const auto r = resolve_planning_args(MainOptions {
        .planning_files = {case_dir.string()},
    });
    REQUIRE_MESSAGE(r.has_value(), r.error_or(""));
    REQUIRE(r->planning_files.size() == 1);
    CHECK(r->planning_files.front()
          == (case_dir / "my_case.json.zst").string());
    CHECK(r->input_directory.value_or("") == case_dir.string());
  }

  SUBCASE("bare stem and missing case.json -> case.json.gz")
  {
    cjson_write_packed(dir / "s.json.gz", "{}", arrow::Compression::GZIP);
    for (const auto& name : {std::string {"s"}, std::string {"s.json"}}) {
      const auto r = resolve_planning_args(MainOptions {
          .planning_files = {(dir / name).string()},
      });
      REQUIRE(r.has_value());
      CHECK(r->planning_files.front() == (dir / "s.json.gz").string());
    }
  }

  std::filesystem::remove_all(dir);
}

TEST_CASE(
    "check_planning_file_sizes: limit on the decompressed size")  // NOLINT
{
  const auto dir = test::unique_test_dir("cjson_limits");
  const std::string big(8192, ' ');
  cjson_write_packed(dir / "big.json.zst", big);
  REQUIRE(std::filesystem::file_size(dir / "big.json.zst") < 1024);

  const std::vector<std::string> named {(dir / "big.json.zst").string()};
  const std::vector<std::string> stem {(dir / "big").string()};
  for (const auto& files : {named, stem}) {
    CHECK(check_planning_file_sizes(
              files, {"resource_limits.max_input_file_size=4096"})
              .value_or("")
              .contains("decompresses"));
    CHECK_FALSE(check_planning_file_sizes(
        files, {"resource_limits.max_input_file_size=100000"}));
    CHECK_FALSE(check_planning_file_sizes(files, {}));
  }
  // A corrupt file is the parser's error, not a size error.
  cjson_write_plain(dir / "bad.json.zst", "not zstd");
  CHECK_FALSE(
      check_planning_file_sizes({(dir / "bad.json.zst").string()},
                                {"resource_limits.max_input_file_size=10"}));

  std::filesystem::remove_all(dir);
}

TEST_CASE("system_file and user_constraint_file: compressed JSON")  // NOLINT
{
  const auto dir = test::unique_test_dir("cjson_includes");

  SUBCASE("system_file named sys.json, stored as sys.json.zst")
  {
    cjson_write_packed(dir / "sys.json.zst", kPlanning);
    CHECK(resolve_system_file("sys.json", dir.string())
          == dir / "sys.json.zst");
    const auto loaded =
        load_system_with_model_options("sys.json", dir.string());
    CHECK(loaded.system.name == "packed");
    CHECK(loaded.system.bus_array.size() == 1);
    // An absolute name resolves too.
    CHECK(resolve_system_file((dir / "sys.json").string(), "")
          == dir / "sys.json.zst");
  }

  SUBCASE("JSON user_constraint_file stored as .json.gz")
  {
    cjson_write_packed(dir / "uc.json.gz",
                       R"([
      {"uid": 10, "name": "ucA", "expression": "0 <= 100"},
      {"uid": 11, "name": "ucB", "expression": "0 <= 200"}
    ])",
                       arrow::Compression::GZIP);
    Planning planning {};
    planning.options.input_directory = dir.string();
    planning.system.user_constraint_file = "uc.json";
    const auto r = load_user_constraints(planning);
    REQUIRE_MESSAGE(r.has_value(), r.error_or(""));
    CHECK(planning.system.user_constraint_array.size() == 2);

    Planning absolute {};
    absolute.system.user_constraint_file = (dir / "uc.json.gz").string();
    REQUIRE(load_user_constraints(absolute).has_value());
    CHECK(absolute.system.user_constraint_array.size() == 2);
  }

  std::filesystem::remove_all(dir);
}

TEST_CASE(  // NOLINT
    "[regression] plain system_file / user_constraint_file honour "
    "max_input_file_size")
{
  // #1214: a PLAIN .json system_file or user-constraint file was
  // read whole whatever resource_limits.max_input_file_size said (only
  // .gz / .zst content was capped), and both loaders ignored the case's
  // own option.
  const auto dir = test::unique_test_dir("cjson_plain_cap");
  cjson_write_plain(dir / "sys.json", kPlanning);
  cjson_write_plain(dir / "uc.json",
                    R"([{"uid": 10, "name": "ucA", "expression": "0 <= 1"}])");

  // The reader itself: a plain file over the cap is refused.
  CHECK_FALSE(read_json_input_text(dir / "sys.json", 10).has_value());
  CHECK(read_json_input_text(dir / "sys.json", std::nullopt).value_or("")
        == kPlanning);

  PlanningOptions capped {};
  capped.resource_limits.max_input_file_size = 10.0;
  CHECK_THROWS_AS(
      (void)load_system_with_model_options("sys.json", dir.string(), capped),
      std::runtime_error);
  // Unset: the 8 GiB default applies, the small file loads.
  CHECK(load_system_with_model_options("sys.json", dir.string())
            .system.bus_array.size()
        == 1);

  Planning planning {};
  planning.options.input_directory = dir.string();
  planning.options.resource_limits.max_input_file_size = 10.0;
  planning.system.user_constraint_file = "uc.json";
  CHECK_FALSE(load_user_constraints(planning).has_value());
  planning.options.resource_limits.max_input_file_size = 0.0;  // unlimited
  CHECK(load_user_constraints(planning).has_value());

  std::filesystem::remove_all(dir);
}

TEST_CASE("policy files are never read compressed")  // NOLINT
{
  const auto dir = test::unique_test_dir("cjson_policy");
  cjson_write_packed(dir / "policy.json.zst", "{}");
  auto& guard = PolicyGuard::instance();
  guard.reset();
  for (const auto* name : {"policy.json.zst", "policy.json.gz"}) {
    const auto r = guard.activate(dir / name, {}, TrustedPolicyKeys {});
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("compressed"));
    CHECK_FALSE(guard.active());
  }
  guard.reset();
  std::filesystem::remove_all(dir);
}

TEST_CASE("gtopt_main: a .json.zst case solves like the plain one")  // NOLINT
{
  const auto json = cjson_slurp(std::filesystem::path {GTOPT_TEST_CASES_DIR}
                                / "ieee_9b" / "ieee_9b.json");
  REQUIRE_FALSE(json.empty());
  const auto dir = test::unique_test_dir("cjson_solve");
  std::filesystem::create_directories(dir / "plain");
  std::filesystem::create_directories(dir / "zst");
  cjson_write_plain(dir / "plain" / "ieee_9b.json", json);
  cjson_write_packed(dir / "zst" / "ieee_9b.json.zst", json);

  const auto solve = [&](const std::string& sub)
  {
    const auto out = dir / sub / "out";
    auto r = gtopt_main(MainOptions {
        .planning_files = {(dir / sub / "ieee_9b").string()},
        .output_directory = out.string(),
    });
    REQUIRE_MESSAGE(r.has_value(), r.error_or(""));
    CHECK(*r == 0);
    return out;
  };
  const auto plain_out = solve("plain");
  const auto zst_out = solve("zst");

  // solution.csv: status and objective only (solve time, ticks and kappa
  // vary from run to run).
  const auto read = [](const std::filesystem::path& file)
  {
    auto t = read_csv_table_file(file);
    REQUIRE_MESSAGE(t.has_value(), t.error_or(""));
    return *t;
  };
  const auto plain_sol = read(plain_out / "solution.csv");
  const auto zst_sol = read(zst_out / "solution.csv");
  REQUIRE(plain_sol->num_rows() == 1);
  REQUIRE(zst_sol->num_rows() == 1);
  for (const auto* col : {"status", "status_name"}) {
    REQUIRE(plain_sol->GetColumnByName(col) != nullptr);
    REQUIRE(zst_sol->GetColumnByName(col) != nullptr);
    CHECK(
        zst_sol->GetColumnByName(col)->Equals(plain_sol->GetColumnByName(col)));
  }
  const auto obj = [](const std::shared_ptr<arrow::Table>& t)
  {
    const auto col = t->GetColumnByName("obj_value");
    REQUIRE(col != nullptr);
    const auto value = col->GetScalar(0);
    REQUIRE(value.ok());
    const auto as_double = (*value)->CastTo(arrow::float64());
    REQUIRE(as_double.ok());
    return std::static_pointer_cast<arrow::DoubleScalar>(*as_double)->value;
  };
  CHECK(obj(zst_sol) == doctest::Approx(obj(plain_sol)));
  const auto status_name =
      plain_sol->GetColumnByName("status_name")->GetScalar(0);
  REQUIRE(status_name.ok());
  CHECK((*status_name)->ToString() == "optimal");

  // Every Generator result stream, whatever the output layout
  // (output_partition per_scene / per_phase): same files, same values.
  std::size_t streams = 0;
  bool has_generation = false;
  for (const auto& entry :
       std::filesystem::directory_iterator(plain_out / "Generator"))
  {
    if (!entry.is_regular_file()) {
      continue;
    }
    const auto name = entry.path().filename();
    has_generation |= name.string().starts_with("generation_sol");
    REQUIRE(std::filesystem::is_regular_file(zst_out / "Generator" / name));
    CHECK_MESSAGE(
        read(zst_out / "Generator" / name)->Equals(*read(entry.path())),
        name.string());
    ++streams;
  }
  CHECK(streams > 0);
  CHECK(has_generation);

  std::filesystem::remove_all(dir);
}
