/**
 * @file      test_cascade_progress_parser.cpp
 * @brief     cascade_progress.json reader: escapes, unknown keys, errors
 * @date      2026-11-22
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `test_cascade_progress.cpp` covers the plain round-trip.  The file is
 * the cascade's restart record, so the reader must (a) round-trip any
 * name / cuts path, including characters that need escaping, (b) ignore
 * keys written by a newer schema whatever their JSON type, and (c) turn
 * every malformed token into an InvalidInput error instead of a bogus
 * restart state.  The reader is daw_json_link after the strict RFC 8259
 * check (`JsonStrictRoot::syntax`).  Helpers are prefixed `cpp_` for
 * unity builds.
 */

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <limits>
#include <random>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/cascade_progress.hpp>

using namespace gtopt;

namespace
{

struct CppTempDir
{
  std::filesystem::path path {
      std::filesystem::temp_directory_path() / "gtopt_cascade_progress_parser"
          / std::to_string(std::random_device {}()),
  };

  CppTempDir() { std::filesystem::create_directories(path); }

  ~CppTempDir()
  {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }

  CppTempDir(const CppTempDir&) = delete;
  CppTempDir(CppTempDir&&) = delete;
  auto operator=(const CppTempDir&) -> CppTempDir& = delete;
  auto operator=(CppTempDir&&) -> CppTempDir& = delete;
};

auto cpp_load_text(const CppTempDir& tmp, std::string_view text)
{
  const auto file = tmp.path / "progress.json";
  {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << text;
  }
  return load_cascade_progress(file);
}

}  // namespace

TEST_CASE("CascadeProgress round-trips strings that need escaping")  // NOLINT
{
  CppTempDir tmp;
  const auto file = tmp.path / "p.json";

  const std::string tricky_name = "L0 \"fast\"\tpass\\x\nnext\r\x01";
  const std::string tricky_cuts = R"(C:\cuts\level "0".parquet)";

  CascadeProgress p;
  p.run_id = "run/with\\slash";
  p.levels.resize(1);
  p.levels[0].index = 4;
  p.levels[0].name = tricky_name;
  p.levels[0].cuts_file = tricky_cuts;
  p.levels[0].status = CascadeLevelStatus::in_progress;
  p.levels[0].converged = false;
  p.levels[0].iters = -1;
  p.levels[0].global_iter_after = 12;

  REQUIRE(save_cascade_progress(p, file).has_value());
  const auto loaded = load_cascade_progress(file);
  REQUIRE(loaded.has_value());
  CHECK(loaded->run_id == p.run_id);
  REQUIRE(loaded->levels.size() == 1);
  const auto& l = loaded->levels[0];
  CHECK(l.index == 4);
  CHECK(l.name == tricky_name);
  CHECK(l.cuts_file == tricky_cuts);
  CHECK(l.status == CascadeLevelStatus::in_progress);
  CHECK_FALSE(l.converged);
  CHECK(l.iters == -1);
  CHECK(l.global_iter_after == 12);
}

TEST_CASE("CascadeProgress reader decodes hand-written escapes")  // NOLINT
{
  CppTempDir tmp;
  const auto res = cpp_load_text(tmp, R"({
    "run_id": "a\/b\u0041\u00e9",
    "levels": []
  })");
  REQUIRE(res.has_value());
  // '/' unescaped, \u0041 -> 'A', \u00e9 -> UTF-8 "\xc3\xa9".
  CHECK(res->run_id == "a/bA\xc3\xa9");
}

TEST_CASE("CascadeProgress reader skips unknown keys of any type")  // NOLINT
{
  CppTempDir tmp;
  const auto res = cpp_load_text(tmp, R"({
    "schema_version": 2,
    "future_object": { "a": [1, 2, {"b": null}], "c": "x", "d": true },
    "future_array": [ "s", false, null, -1.5e3, [ ] , { } ],
    "future_null": null,
    "future_number": 3.25,
    "run_id": "r",
    "levels": [
      { "index": 1, "extra": { "nested": [ true ] }, "name": "L1",
        "status": "done", "converged": true, "iters": 7,
        "global_iter_after": 9, "cuts_file": "c.parquet",
        "another": "ignored" },
      { "index": 2, "status": "bogus_status" }
    ]
  })");
  REQUIRE(res.has_value());
  CHECK(res->schema_version == 2);
  CHECK(res->run_id == "r");
  REQUIRE(res->levels.size() == 2);
  CHECK(res->levels[0].name == "L1");
  CHECK(res->levels[0].status == CascadeLevelStatus::done);
  CHECK(res->levels[0].converged);
  CHECK(res->levels[0].iters == 7);
  CHECK(res->levels[0].global_iter_after == 9);
  CHECK(res->levels[0].cuts_file == "c.parquet");
  // An unrecognised status string falls back to pending.
  CHECK(res->levels[1].index == 2);
  CHECK(res->levels[1].status == CascadeLevelStatus::pending);
}

TEST_CASE("CascadeProgress reader rejects malformed tokens")  // NOLINT
{
  CppTempDir tmp;
  const auto rejected = [&](std::string_view text)
  {
    const auto res = cpp_load_text(tmp, text);
    CAPTURE(text);
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().code == ErrorCode::InvalidInput);
    CHECK(res.error().message.find("CascadeProgress") != std::string::npos);
  };

  SUBCASE("unknown escape")
  {
    rejected(R"({ "run_id": "a\qb" })");
  }
  SUBCASE("truncated \\u escape")
  {
    rejected(R"({ "run_id": "\u00)");
  }
  SUBCASE("non-hex \\u escape")
  {
    rejected(R"({ "run_id": "\uZZZZ" })");
  }
  SUBCASE("unterminated string")
  {
    rejected(R"({ "run_id": "abc)");
  }
  SUBCASE("escape at end of input")
  {
    rejected(R"({ "run_id": "abc\)");
  }
  SUBCASE("key is not a string")
  {
    rejected(R"({ run_id: "x" })");
  }
  SUBCASE("missing colon")
  {
    rejected(R"({ "run_id" "x" })");
  }
  SUBCASE("non-integer schema_version")
  {
    rejected(R"({ "schema_version": "one" })");
  }
  SUBCASE("integer out of range")
  {
    rejected(R"({ "schema_version": 99999999999999999999999 })");
  }
  SUBCASE("bad bool")
  {
    rejected(R"({ "levels": [ { "converged": yes } ] })");
  }
  SUBCASE("bad null in skipped value")
  {
    rejected(R"({ "future": nul })");
  }
  SUBCASE("bad number in skipped value")
  {
    rejected(R"({ "future": 1e999999 })");
  }
  SUBCASE("levels is not an array")
  {
    rejected(R"({ "levels": { } })");
  }
  SUBCASE("level is not an object")
  {
    rejected(R"({ "levels": [ 3 ] })");
  }
  SUBCASE("top level is not an object")
  {
    rejected("[]");
  }
  SUBCASE("empty file")
  {
    rejected("");
  }
  SUBCASE("whitespace only")
  {
    rejected(" \n");
  }
  SUBCASE("UTF-8 byte order mark")
  {
    rejected("\xEF\xBB\xBF{ \"run_id\": \"r\" }");
  }
  SUBCASE("duplicate key")
  {
    rejected(R"({ "run_id": "a", "run_id": "b" })");
  }
  SUBCASE("duplicate key inside a level")
  {
    rejected(R"({ "levels": [ { "index": 1, "index": 2 } ] })");
  }
  SUBCASE("lone surrogate escape")
  {
    rejected(R"({ "run_id": "\ud800" })");
  }
}

TEST_CASE("CascadeProgress reader rejects out-of-range integers")  // NOLINT
{
  // daw_json_link alone wraps these (4294967303 -> 7, 2147483648 ->
  // INT_MIN, 2^64 -> 0, -1 -> SIZE_MAX through a cast): each must be
  // InvalidInput, never a bogus resume state.
  CppTempDir tmp;
  const auto rejected = [&](std::string_view text)
  {
    const auto res = cpp_load_text(tmp, text);
    CAPTURE(text);
    REQUIRE_FALSE(res.has_value());
    CHECK(res.error().code == ErrorCode::InvalidInput);
    CHECK(res.error().message.find("CascadeProgress") != std::string::npos);
  };

  SUBCASE("negative index")
  {
    rejected(R"({ "levels": [ { "index": -1 } ] })");
  }
  SUBCASE("index above 2^64")
  {
    rejected(R"({ "levels": [ { "index": 18446744073709551616 } ] })");
  }
  SUBCASE("fractional index")
  {
    rejected(R"({ "levels": [ { "index": 1.5 } ] })");
  }
  SUBCASE("index with an exponent")
  {
    rejected(R"({ "levels": [ { "index": 1e2 } ] })");
  }
  SUBCASE("index as a string")
  {
    rejected(R"({ "levels": [ { "index": "1" } ] })");
  }
  SUBCASE("iters above the 32-bit range")
  {
    rejected(R"({ "levels": [ { "iters": 4294967303 } ] })");
  }
  SUBCASE("iters just above INT_MAX")
  {
    rejected(R"({ "levels": [ { "iters": 2147483648 } ] })");
  }
  SUBCASE("iters below INT_MIN")
  {
    rejected(R"({ "levels": [ { "iters": -2147483649 } ] })");
  }
  SUBCASE("global_iter_after just above INT_MAX")
  {
    rejected(R"({ "levels": [ { "global_iter_after": 2147483648 } ] })");
  }
  SUBCASE("fractional schema_version")
  {
    rejected(R"({ "schema_version": 1.5 })");
  }
  SUBCASE("schema_version just above INT_MAX")
  {
    rejected(R"({ "schema_version": 2147483648 })");
  }
  SUBCASE("converged is a number")
  {
    rejected(R"({ "levels": [ { "converged": 1 } ] })");
  }
}

TEST_CASE("CascadeProgress reader accepts the integer limits")  // NOLINT
{
  CppTempDir tmp;
  const auto res = cpp_load_text(tmp, R"({
    "schema_version": 1,
    "levels": [
      { "index": 18446744073709551615, "iters": -2147483648,
        "global_iter_after": 2147483647 },
      { "index": 0, "iters": 2147483647, "global_iter_after": -1,
        "name": null, "converged": null }
    ]
  })");
  REQUIRE(res.has_value());
  REQUIRE(res->levels.size() == 2);
  CHECK(res->levels[0].index == std::numeric_limits<std::size_t>::max());
  CHECK(res->levels[0].iters == std::numeric_limits<int>::min());
  CHECK(res->levels[0].global_iter_after == std::numeric_limits<Index>::max());
  CHECK(res->levels[1].index == 0);
  CHECK(res->levels[1].iters == std::numeric_limits<int>::max());
  CHECK(res->levels[1].global_iter_after == -1);
  CHECK(res->levels[1].name.empty());
  CHECK_FALSE(res->levels[1].converged);
}

TEST_CASE("save_cascade_progress reports an uncreatable directory")  // NOLINT
{
  CppTempDir tmp;
  // The parent "directory" is a regular file.
  const auto blocker = tmp.path / "not_a_dir";
  {
    std::ofstream out(blocker);
    out << "x";
  }
  CascadeProgress p;
  p.run_id = "r";
  const auto res = save_cascade_progress(p, blocker / "progress.json");
  REQUIRE_FALSE(res.has_value());
  CHECK(res.error().code == ErrorCode::FileIOError);
  CHECK(res.error().message.contains("cannot create the directory"));
}

TEST_CASE(  // NOLINT
    "save_cascade_progress onto a directory fails instead of faking success")
{
  CppTempDir tmp;
  // The target path is an existing, non-empty directory: rename() fails
  // and the temp-file cleanup succeeds.  The error must survive the
  // cleanup.
  const auto target = tmp.path / "progress.json";
  std::filesystem::create_directories(target / "occupied");
  CascadeProgress p;
  p.run_id = "r";
  const auto res = save_cascade_progress(p, target);
  REQUIRE_FALSE(res.has_value());
  CHECK(res.error().code == ErrorCode::FileIOError);
  CHECK(res.error().message.contains("cannot rename"));
  CHECK(std::filesystem::is_directory(target));
  for (const auto& e : std::filesystem::directory_iterator(tmp.path)) {
    CHECK(e.path().extension() != ".tmp");
  }
}
