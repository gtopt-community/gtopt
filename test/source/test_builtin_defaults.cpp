// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_builtin_defaults.cpp
 * @brief     Unit tests of the built-in option defaults file
 * @date      2026-11-29
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include <doctest/doctest.h>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/config_file.hpp>
#include <gtopt/line_enums.hpp>
#include <gtopt/planning_enums.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/platform/platform.hpp>
#include <gtopt/sha256.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

namespace fs = std::filesystem;

/// A small schema independent of the real one.
constexpr std::array k_test_specs {
    defaults_spec::boolean("alpha", "flag", "a flag"),
    defaults_spec::integer(
        "alpha", "count", defaults_range::between(1, 10), "", "a count"),
    defaults_spec::real(
        "beta", "ratio", defaults_range::positive, "p.u.", "a ratio"),
    defaults_spec::string("beta", "dir", "a directory"),
    defaults_spec::enumeration<DataFormat>("beta", "format", "a format"),
};

constexpr std::string_view k_valid_body =
    "# comment\n"
    "[defaults]\n"
    "schema-version = 1\n"
    "\n"
    "[alpha]\n"
    "flag = true\n"
    "count = 4\n"
    "[beta]\n"
    "ratio = 0.25\n"
    "dir = output\n"
    "format = csv\n";

[[nodiscard]] fs::path write_file(const fs::path& dir,
                                  std::string_view body,
                                  std::string_view name = "defaults.conf")
{
  const auto path = dir / name;
  std::ofstream f(path, std::ios::binary);
  f << body;
  return path;
}

[[nodiscard]] std::string load_error(std::string_view body)
{
  const auto dir = gtopt::test::unique_test_dir("defaults_err");
  const auto path = write_file(dir, body);
  const auto r = load_defaults_file(path, {}, k_test_specs);
  fs::remove_all(dir);
  return r ? std::string {} : r.error();
}

[[nodiscard]] std::string replace_line(std::string_view body,
                                       std::string_view from,
                                       std::string_view to)
{
  std::string s {body};
  const auto pos = s.find(from);
  REQUIRE(pos != std::string::npos);
  s.replace(pos, from.size(), to);
  return s;
}

}  // namespace

TEST_CASE("parse_ini_file_strict - entries, lines and errors")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("ini_strict");

  SUBCASE("valid file keeps order and line numbers")
  {
    const auto path =
        write_file(dir, "; c\n[a]\nx = 1\r\n\n[b]\n y =  two words \n");
    const auto r = parse_ini_file_strict(path);
    REQUIRE(r.has_value());
    REQUIRE(r->size() == 2);
    CHECK((*r)[0].section == "a");
    CHECK((*r)[0].key == "x");
    CHECK((*r)[0].value == "1");
    CHECK((*r)[0].line == 3);
    CHECK((*r)[1].section == "b");
    CHECK((*r)[1].value == "two words");
    CHECK((*r)[1].line == 6);
  }

  SUBCASE("malformed lines are errors naming path and line")
  {
    const auto check_err = [&](std::string_view body, std::string_view what)
    {
      const auto path = write_file(dir, body, "bad.conf");
      const auto r = parse_ini_file_strict(path);
      REQUIRE_FALSE(r.has_value());
      CHECK(r.error().contains(path.string()));
      CHECK(r.error().contains(what));
    };
    check_err("[a]\nnot a pair\n", ":2: expected 'key = value'");
    check_err("[a\nx = 1\n", ":1: malformed section header");
    check_err("[ ]\n", "empty section name");
    check_err("x = 1\n", "outside of any [section]");
    check_err("[a]\n = 1\n", "empty key");
    check_err("[a]\nx = 1\nx = 2\n", ":3: duplicate key 'x' in [a]");
    check_err("[a]\nx = 1\n[b]\n[a]\nx = 2\n", "duplicate key 'x' in [a]");
  }

  SUBCASE("in-memory text parses like the file")
  {
    // builtin_defaults hashes and parses the SAME bytes (one read): the
    // text parser must agree with the file parser line for line.
    constexpr std::string_view body = "; c\n[a]\nx = 1\r\n\n[b]\n y = 2";
    const auto path = write_file(dir, body, "same.conf");
    const auto from_file = parse_ini_file_strict(path);
    const auto from_text = parse_ini_text_strict(body, "mem.conf");
    REQUIRE(from_file.has_value());
    REQUIRE(from_text.has_value());
    REQUIRE(from_text->size() == from_file->size());
    for (std::size_t i = 0; i < from_text->size(); ++i) {
      CHECK((*from_text)[i].section == (*from_file)[i].section);
      CHECK((*from_text)[i].key == (*from_file)[i].key);
      CHECK((*from_text)[i].value == (*from_file)[i].value);
      CHECK((*from_text)[i].line == (*from_file)[i].line);
    }
    const auto bad = parse_ini_text_strict("[a]\nnot a pair\n", "mem.conf");
    REQUIRE_FALSE(bad.has_value());
    CHECK(bad.error().contains("mem.conf:2: expected 'key = value'"));
  }

  SUBCASE("size cap: 4 MiB accepted, one byte more refused")
  {
    // Sparse files: only the size matters, the cap is checked first.
    constexpr std::uintmax_t cap = std::uintmax_t {4} * 1024 * 1024;
    const auto at_cap = write_file(dir, "[a]\nx = 1\n", "at_cap.conf");
    fs::resize_file(at_cap, cap);
    const auto ok = parse_ini_file_strict(at_cap);
    // At the cap the file is read (NUL padding is not a valid line, so
    // the parse error, not the size refusal, is what comes back).
    CHECK_FALSE((!ok.has_value() && ok.error().contains("-byte limit")));

    const auto over = write_file(dir, "[a]\nx = 1\n", "over_cap.conf");
    fs::resize_file(over, cap + 1);
    const auto r = parse_ini_file_strict(over);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains(std::format("over the {}-byte limit", cap)));
  }

  SUBCASE("missing file")
  {
    const auto r = parse_ini_file_strict(dir / "nope.conf");
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("cannot open"));
  }

  fs::remove_all(dir);
}

TEST_CASE("load_defaults_file - valid file")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("defaults_ok");
  const auto path = write_file(dir, k_valid_body);
  const auto digest = sha256_file_hex(path).value_or("");

  const auto r = load_defaults_file(path, {}, k_test_specs);
  REQUIRE(r.has_value());
  CHECK(r->schema_version() == k_defaults_schema_version);
  CHECK(r->size() == k_test_specs.size());
  CHECK(r->sha256() == digest);
  CHECK_FALSE(r->hash_verified());
  CHECK(r->source() == DefaultsSource::explicit_path);
  CHECK(std::get<bool>(r->value(0)));
  CHECK(std::get<std::int64_t>(r->value(1)) == 4);
  CHECK(std::get<double>(r->value(2)) == doctest::Approx(0.25));
  CHECK(std::get<std::string>(r->value(3)) == "output");
  CHECK(std::get<std::int64_t>(r->value(4))
        == static_cast<std::int64_t>(DataFormat::csv));
  CHECK(r->text(2) == "0.25");
  CHECK(r->find("beta", "format").value_or(99) == 4);
  CHECK_FALSE(r->find("beta", "nope").has_value());

  SUBCASE("matching hash is verified")
  {
    const auto v =
        load_defaults_file(path, {.expected_sha256 = digest}, k_test_specs);
    REQUIRE(v.has_value());
    CHECK(v->hash_verified());
  }

  SUBCASE("hash mismatch is fatal")
  {
    const std::string wrong(64, '0');
    const auto v =
        load_defaults_file(path, {.expected_sha256 = wrong}, k_test_specs);
    REQUIRE_FALSE(v.has_value());
    CHECK(v.error().contains(path.string()));
    CHECK(v.error().contains("SHA-256"));
    CHECK(v.error().contains(wrong));
  }

  SUBCASE("hash mismatch allowed by the dev escape")
  {
    const auto v =
        load_defaults_file(path,
                           {
                               .expected_sha256 = std::string(64, '0'),
                               .allow_hash_mismatch = true,
                           },
                           k_test_specs);
    REQUIRE(v.has_value());
    CHECK_FALSE(v->hash_verified());
  }

  SUBCASE("booleans accept the .gtopt.conf spellings")
  {
    for (const auto* spelling : {"false", "no", "0"}) {
      const auto p2 = write_file(
          dir,
          replace_line(
              k_valid_body, "flag = true", std::string {"flag = "} + spelling),
          "b.conf");
      const auto v = load_defaults_file(p2, {}, k_test_specs);
      REQUIRE(v.has_value());
      CHECK_FALSE(std::get<bool>(v->value(0)));
    }
  }

  fs::remove_all(dir);
}

TEST_CASE("load_defaults_file - invalid files are fatal")  // NOLINT
{
  SUBCASE("unknown key")
  {
    const auto e = load_error(std::string {k_valid_body} + "[alpha]\n");
    CHECK(e.empty());  // re-opening a section is fine
    const auto e2 = load_error(
        replace_line(k_valid_body, "count = 4", "count = 4\nextra = 1"));
    CHECK(e2.contains("[alpha] extra: unknown key"));
  }

  SUBCASE("unknown section")
  {
    const auto e = load_error(std::string {k_valid_body} + "[gamma]\nx = 1\n");
    CHECK(e.contains("unknown section [gamma]"));
  }

  SUBCASE("missing key names section, key and type")
  {
    const auto e = load_error(replace_line(k_valid_body, "count = 4\n", ""));
    CHECK(e.contains("missing key [alpha] count (integer)"));
  }

  SUBCASE("wrong type")
  {
    CHECK(load_error(replace_line(k_valid_body, "flag = true", "flag = maybe"))
              .contains("[alpha] flag: 'maybe' is not a boolean"));
    CHECK(load_error(replace_line(k_valid_body, "count = 4", "count = 4.5"))
              .contains("[alpha] count: '4.5' is not an integer"));
    CHECK(load_error(replace_line(k_valid_body, "ratio = 0.25", "ratio = abc"))
              .contains("[beta] ratio: 'abc' is not a finite number"));
    CHECK(load_error(replace_line(k_valid_body, "ratio = 0.25", "ratio = inf"))
              .contains("not a finite number"));
    CHECK(load_error(replace_line(k_valid_body, "dir = output", "dir ="))
              .contains("[beta] dir: empty value"));
  }

  SUBCASE("out of range")
  {
    CHECK(load_error(replace_line(k_valid_body, "count = 4", "count = 11"))
              .contains("[alpha] count: 11 is out of range [1, 10]"));
    CHECK(load_error(replace_line(k_valid_body, "count = 4", "count = 0"))
              .contains("out of range"));
    // open lower bound: 0 itself is rejected
    CHECK(load_error(replace_line(k_valid_body, "ratio = 0.25", "ratio = 0"))
              .contains("[beta] ratio: 0 is out of range (0, inf]"));
  }

  SUBCASE("bad enum value lists the choices")
  {
    const auto e =
        load_error(replace_line(k_valid_body, "format = csv", "format = xlsx"));
    CHECK(e.contains("[beta] format: 'xlsx' is not one of: parquet, csv"));
    // canonical spelling only
    CHECK(load_error(replace_line(k_valid_body, "format = csv", "format = CSV"))
              .contains("is not one of"));
  }

  SUBCASE("schema version")
  {
    CHECK(load_error(replace_line(k_valid_body,
                                  "schema-version = 1",
                                  "schema-version = 99"))
              .contains("schema version 99 is not supported"));
    CHECK(load_error(replace_line(
                         k_valid_body, "[defaults]\nschema-version = 1\n", ""))
              .contains("missing [defaults] schema-version"));
    CHECK(load_error(replace_line(k_valid_body,
                                  "schema-version = 1",
                                  "schema-version = 1\nauthor = x"))
              .contains("[defaults] author: unknown key"));
  }

  SUBCASE("every problem is reported, each with path and line")
  {
    auto body = replace_line(k_valid_body, "count = 4", "count = 40");
    body = replace_line(body, "format = csv", "format = xml");
    const auto e = load_error(body);
    CHECK(e.contains(":7: [alpha] count"));
    CHECK(e.contains(":11: [beta] format"));
  }

  SUBCASE("INI syntax error")
  {
    CHECK(load_error(std::string {k_valid_body} + "garbage\n")
              .contains("expected 'key = value'"));
  }
}

TEST_CASE("load_defaults_file - missing and unsafe files")  // NOLINT
{
  const auto dir = gtopt::test::unique_test_dir("defaults_unsafe");

  SUBCASE("missing file names the path")
  {
    const auto r = load_defaults_file(dir / "gone.conf", {}, k_test_specs);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains((dir / "gone.conf").string()));
    CHECK(r.error().contains("not found"));
  }

  // The two chmod cases are POSIX-only: on Windows fs::permissions does
  // not touch the DACL that platform::others_can_write inspects there.
  SUBCASE("world-writable file is refused")
  {
    if constexpr (gtopt::platform::is_windows) {
      return;
    }
    const auto path = write_file(dir, k_valid_body);
    fs::permissions(path, fs::perms::others_write, fs::perm_options::add);
    const auto r = load_defaults_file(path, {}, k_test_specs);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("writable by others"));
  }

  SUBCASE("file in a world-writable directory is refused")
  {
    if constexpr (gtopt::platform::is_windows) {
      return;
    }
    const auto sub = dir / "open";
    fs::create_directories(sub);
    const auto path = write_file(sub, k_valid_body);
    fs::permissions(sub, fs::perms::others_write, fs::perm_options::add);
    const auto r = load_defaults_file(path, {}, k_test_specs);
    fs::permissions(sub, fs::perms::others_write, fs::perm_options::remove);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().contains("directory writable by others"));
  }

  fs::remove_all(dir);
}

TEST_CASE("locate_defaults_file - fixed install-relative path only")  // NOLINT
{
  const auto root = gtopt::test::unique_test_dir("defaults_locate");
  const fs::path rel {"../share/gtopt/gtopt-defaults.conf"};
  const auto prefix = root / "prefix";
  const auto bin = prefix / "bin";
  fs::create_directories(bin);
  fs::create_directories(prefix / "share" / "gtopt");

  const auto build = root / "build";
  const auto build_file = build / "share" / "gtopt" / "gtopt-defaults.conf";
  fs::create_directories(build_file.parent_path());
  std::ofstream(build_file) << k_valid_body;

  SUBCASE("installed layout")
  {
    std::ofstream(prefix / "share" / "gtopt" / "gtopt-defaults.conf")
        << k_valid_body;
    const auto r = locate_defaults_file(bin, rel, build, build_file);
    REQUIRE(r.has_value());
    CHECK(r->source == DefaultsSource::install);
    CHECK(r->path
          == (prefix / "share" / "gtopt" / "gtopt-defaults.conf")
                 .lexically_normal());
  }

  SUBCASE("missing install file is an error naming the expected path")
  {
    // A file in the current directory or next to the case is never used.
    const auto r = locate_defaults_file(bin, rel, build, build_file);
    REQUIRE_FALSE(r.has_value());
    CHECK(
        r.error().contains((prefix / "share" / "gtopt" / "gtopt-defaults.conf")
                               .lexically_normal()
                               .string()));
  }

  SUBCASE("build-tree copy only for executables inside the build dir")
  {
    const auto exe_dir = build / "standalone";
    fs::create_directories(exe_dir);
    const auto r = locate_defaults_file(exe_dir, rel, build, build_file);
    REQUIRE(r.has_value());
    CHECK(r->source == DefaultsSource::build_tree);
    CHECK(r->path == build_file);

    // Same build file, executable outside the build dir: refused.
    CHECK_FALSE(locate_defaults_file(bin, rel, build, build_file).has_value());
    // A sibling whose name only starts like the build dir is outside.
    const auto sibling = root / "build-other" / "bin";
    fs::create_directories(sibling);
    CHECK_FALSE(
        locate_defaults_file(sibling, rel, build, build_file).has_value());
  }

  SUBCASE("unknown executable directory")
  {
    CHECK_FALSE(locate_defaults_file({}, rel, build, build_file).has_value());
  }

  fs::remove_all(root);
}

TEST_CASE(
    "builtin_defaults - the installed schema file of this build")  // NOLINT
{
  const auto& r = try_builtin_defaults();
  REQUIRE_MESSAGE(r.has_value(),
                  (r ? std::string {} : std::string {r.error()}));
  CHECK(r->size() == k_default_specs.size());
  CHECK(r->schema_version() == k_defaults_schema_version);
  CHECK(r->sha256().size() == 64);
  CHECK(embedded_defaults_sha256().size() == 64);
  if (r->source() != DefaultsSource::test_override) {
    CHECK(r->hash_verified());
    CHECK(r->sha256() == embedded_defaults_sha256());
  }
  // Every spec is well formed.
  for (const auto& spec : k_default_specs) {
    CAPTURE(spec.section);
    CAPTURE(spec.key);
    CHECK_FALSE(spec.key.empty());
    CHECK_FALSE(spec.doc.empty());
    CHECK_FALSE(spec.key.contains('_'));  // kebab-case keys
    CHECK(spec.min <= spec.max);
    if (spec.type == DefaultType::enumeration) {
      CHECK(spec.parse_enum != nullptr);
      CHECK(spec.enum_choices != nullptr);
    }
  }
}

TEST_CASE("builtin_defaults - DefaultRef reads the loaded file")  // NOLINT
{
  const auto& d = builtin_defaults();
  const auto real_of = [&](std::string_view sec, std::string_view key)
  {
    const auto i = d.find(sec, key);
    REQUIRE(i.has_value());
    return std::get<double>(d.value(i.value_or(0)));
  };

  SUBCASE("implicit conversion and value() agree with the table")
  {
    const double fail_cost = PlanningOptionsLP::default_demand_fail_cost;
    CHECK(fail_cost == doctest::Approx(real_of("model", "demand-fail-cost")));
    CHECK(PlanningOptionsLP::default_demand_fail_cost.value()
          == doctest::Approx(fail_cost));
    const std::optional<double> unset;
    CHECK(unset.value_or(PlanningOptionsLP::default_demand_fail_cost)
          == doctest::Approx(fail_cost));
  }

  SUBCASE("std::format uses the value and the spec of the value type")
  {
    CHECK(std::format("{:.6g}", PlanningOptionsLP::default_loss_thermal_cost)
          == std::format("{:.6g}", real_of("model", "loss-thermal-cost")));
    CHECK(
        std::format("{}", PlanningOptionsLP::default_use_kirchhoff)
        == std::format("{}", PlanningOptionsLP::default_use_kirchhoff.value()));
  }

  SUBCASE("enum handles convert to the enum type")
  {
    const KirchhoffMode mode = PlanningOptionsLP::default_kirchhoff_mode;
    const auto i = d.find("model", "kirchhoff-mode");
    REQUIRE(i.has_value());
    CHECK(enum_name(mode) == d.text(i.value_or(0)));
    const std::string ramp = PlanningOptionsLP::default_ramp_formula;
    const auto j = d.find("model", "ramp-formula");
    REQUIRE(j.has_value());
    CHECK(ramp == d.text(j.value_or(0)));
  }
}
