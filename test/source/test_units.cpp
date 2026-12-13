// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_units.cpp
 * @brief     SI unit catalog + strict unit engine
 *
 * Covers the compiled-in catalog, strict / lenient parsing, ambiguity
 * rejection (`KWh`, `kwh`), conversions, dimension checks, (unit,
 * scale) certificates, the unit-dialect migration (every registry unit
 * string validates) and the C++/Python parity golden.  The LLNL/units
 * oracle lives in test_units_llnl_oracle.cpp.
 */

#include <algorithm>
#include <charconv>
#include <clocale>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include <daw/daw_read_file.h>
#include <daw/json/daw_json_link.h>
#include <doctest/doctest.h>
#include <gtopt/json/json_parse_policy.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/platform/process.hpp>
#include <gtopt/unit_registry.hpp>
#include <gtopt/units.hpp>
#include <gtopt/units_catalog_builtin.hpp>
#include <gtopt/validate_planning.hpp>

#include "test_paths.hpp"
#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace gtopt::units_test
{

// External linkage for the daw contracts below.
// NOLINTBEGIN(misc-use-internal-linkage)
struct GoldenExpr
{
  std::string expr;
  std::string mode;
  std::optional<std::string> canonical;
  std::optional<std::string> factor;
  std::optional<std::string> offset;
  std::optional<std::vector<int>> dimension;
  std::optional<std::string> error;
};

struct GoldenConv
{
  std::string value;
  std::string from;
  std::string to;
  std::optional<std::string> result;
  std::optional<std::string> error;
};

struct Golden
{
  std::string doc;
  std::vector<GoldenExpr> expressions;
  std::vector<GoldenConv> conversions;
};
// NOLINTEND(misc-use-internal-linkage)

}  // namespace gtopt::units_test

namespace daw::json
{

template<>
struct json_data_contract<gtopt::units_test::GoldenExpr>
{
  using type = json_member_list<
      json_string<"expr", std::string>,
      json_string<"mode", std::string>,
      json_string_null<"canonical", std::optional<std::string>>,
      json_string_null<"factor", std::optional<std::string>>,
      json_string_null<"offset", std::optional<std::string>>,
      json_array_null<"dimension", std::optional<std::vector<int>>, int>,
      json_string_null<"error", std::optional<std::string>>>;
};

template<>
struct json_data_contract<gtopt::units_test::GoldenConv>
{
  using type =
      json_member_list<json_string<"value", std::string>,
                       json_string<"from", std::string>,
                       json_string<"to", std::string>,
                       json_string_null<"result", std::optional<std::string>>,
                       json_string_null<"error", std::optional<std::string>>>;
};

template<>
struct json_data_contract<gtopt::units_test::Golden>
{
  using type =
      json_member_list<json_string<"doc", std::string>,
                       json_array<"expressions",
                                  gtopt::units_test::GoldenExpr,
                                  std::vector<gtopt::units_test::GoldenExpr>>,
                       json_array<"conversions",
                                  gtopt::units_test::GoldenConv,
                                  std::vector<gtopt::units_test::GoldenConv>>>;
};

}  // namespace daw::json

namespace
{

using gtopt::units::ScaledUnit;
using gtopt::units::UnitCatalog;
using gtopt::units::UnitErrorCode;
using gtopt::units::UnitMode;

/// Python `float.hex()` text → double (exact).
[[nodiscard]] double from_hex(std::string_view s)
{
  bool negative = false;
  if (!s.empty() && s.front() == '-') {
    negative = true;
    s.remove_prefix(1);
  }
  if (s.starts_with("0x")) {
    s.remove_prefix(2);
  }
  double v = 0.0;
  const auto [ptr, ec] =
      std::from_chars(s.data(), s.data() + s.size(), v, std::chars_format::hex);
  REQUIRE(ec == std::errc {});
  REQUIRE(ptr == s.data() + s.size());
  return negative ? -v : v;
}

[[nodiscard]] UnitErrorCode code_of(std::string_view expr,
                                    UnitMode mode = UnitMode::strict)
{
  const auto r = UnitCatalog::instance().parse(expr, mode);
  REQUIRE_FALSE(r.has_value());
  return r.error().code;
}

[[nodiscard]] double conv(double v, std::string_view from, std::string_view to)
{
  const auto r = UnitCatalog::instance().convert(v, from, to);
  REQUIRE(r.has_value());
  return r.value_or(0.0);
}

}  // namespace

TEST_CASE("units catalog - compiled-in catalog parses")  // NOLINT
{
  const auto& cat = UnitCatalog::instance();
  CHECK(cat.version() == 1);
  CHECK(cat.base_dimensions().size() >= 8);
  CHECK(cat.entries().size() >= 50);
  for (const auto* sym : {"MW",
                          "MWh",
                          "GWh",
                          "kWh",
                          "hm3",
                          "Mm3",
                          "m3",
                          "USD",
                          "tCO2e",
                          "h",
                          "%",
                          "p.u.",
                          "rad",
                          "kV",
                          "MVA",
                          "year",
                          "GJ",
                          "MMBtu"})
  {
    CAPTURE(sym);
    CHECK(cat.find_symbol(sym) != nullptr);
  }
  CHECK(cat.find_symbol("pu") == nullptr);  // alias, not a symbol
}

TEST_CASE(
    "units catalog - a sub-view is parsed through json_document")  // NOLINT
{
  // UnitCatalog(std::string_view) copies the view into a NUL-backed,
  // newline-terminated document: bytes after the view are never read and
  // a comment running to the end of a truncated input stays in bounds.
  const std::string good =
      R"({"version": 1, "base_dimensions": [{"name": "length", "symbol": "m"}],
          "units": [{"symbol": "m", "dimension": {"length": 1}, "factor": 1,
                     "description": "", "aliases": []}]})";
  const std::string buffer = good + "GARBAGE-NOT-JSON";
  const UnitCatalog cat {std::string_view {buffer}.substr(0, good.size())};
  CHECK(cat.find_symbol("m") != nullptr);
  const std::string truncated = R"({"version": 1, "base_dimensions": [#x)";
  CHECK_THROWS_AS(UnitCatalog {std::string_view {truncated}},
                  std::runtime_error);
}

TEST_CASE("units catalog - inconsistent catalogs are rejected")  // NOLINT
{
  const auto bad = [](std::string_view units_json)
  {
    const auto json = std::format(
        R"({{"version": 1, "base_dimensions": [{{"name": "length", "symbol": "m"}}],
            "units": [{}]}})",
        units_json);
    CHECK_THROWS_AS(UnitCatalog {json}, std::runtime_error);
  };
  SUBCASE("case-insensitive collision between two units")
  {
    bad(R"({"symbol": "mW", "dimension": {}, "factor": 1, "description": "", "aliases": []},
           {"symbol": "MW", "dimension": {}, "factor": 2, "description": "", "aliases": []})");
  }
  SUBCASE("duplicate symbol")
  {
    bad(R"({"symbol": "m", "dimension": {"length": 1}, "factor": 1, "description": "", "aliases": []},
           {"symbol": "m", "dimension": {"length": 1}, "factor": 1, "description": "", "aliases": []})");
  }
  SUBCASE("unknown dimension")
  {
    bad(R"({"symbol": "s", "dimension": {"time": 1}, "factor": 1, "description": "", "aliases": []})");
  }
  SUBCASE("non-positive factor")
  {
    bad(R"({"symbol": "m", "dimension": {"length": 1}, "factor": 0, "description": "", "aliases": []})");
  }
  SUBCASE("operator inside a symbol")
  {
    bad(R"({"symbol": "m/s", "dimension": {"length": 1}, "factor": 1, "description": "", "aliases": []})");
  }
  SUBCASE("bad alias status")
  {
    bad(R"({"symbol": "m", "dimension": {"length": 1}, "factor": 1, "description": "",
            "aliases": [{"symbol": "metre", "status": "maybe"}]})");
  }
  SUBCASE("wrong version")
  {
    CHECK_THROWS_AS(
        UnitCatalog {
            R"({"version": 2, "base_dimensions": [{"name": "l", "symbol": "m"}], "units": []})"},
        std::runtime_error);
  }
  SUBCASE("no base dimension")
  {
    CHECK_THROWS_AS(
        UnitCatalog {R"({"version": 1, "base_dimensions": [], "units": []})"},
        std::runtime_error);
  }
  SUBCASE("malformed JSON")
  {
    CHECK_THROWS_AS(UnitCatalog {"{"}, std::runtime_error);
  }
}

TEST_CASE(
    "units - case-typo hint of a non-ASCII symbol is locale-independent")  // NOLINT
{
  // ascii_lower folds A-Z only; std::tolower under a single-byte locale
  // (es_CL.ISO-8859-1) rewrote the UTF-8 lead byte 0xC2 of "°", so "°c"
  // lost its "did you mean" hint.  Checked in the C locale and, when the
  // host has one, under an ISO-8859-1 locale.
  const auto check_hints = []
  {
    const auto deg = UnitCatalog::instance().parse("\u00b0c");  // °c
    REQUIRE_FALSE(deg.has_value());
    CHECK(deg.error().code == UnitErrorCode::case_mismatch);
    CHECK(deg.error().message.contains("'\u00b0c'"));
    CHECK(deg.error().message.contains("did you mean 'degC'"));
    const auto ohm = UnitCatalog::instance().parse("OHM");
    REQUIRE_FALSE(ohm.has_value());
    CHECK(ohm.error().message.contains("did you mean 'ohm'"));
    CHECK(UnitCatalog::instance().is_valid("\u03a9"));  // Ω
  };
  check_hints();
  const std::string saved = std::setlocale(LC_CTYPE, nullptr);
  for (const auto* loc : {"es_CL.ISO-8859-1",
                          "es_ES.ISO-8859-1",
                          "en_US.ISO-8859-1",
                          "es_CL.iso88591",
                          "en_US.iso88591"})
  {
    if (std::setlocale(LC_CTYPE, loc) != nullptr) {
      CAPTURE(loc);
      check_hints();
      break;
    }
  }
  (void)std::setlocale(LC_CTYPE, saved.c_str());
}

TEST_CASE("units - strict mode rejects ambiguous and unknown units")  // NOLINT
{
  // K is kelvin: KWh / kwh must never silently become kWh.
  CHECK(code_of("KWh") == UnitErrorCode::case_mismatch);
  CHECK(code_of("kwh") == UnitErrorCode::case_mismatch);
  CHECK(code_of("KWh", UnitMode::lenient) == UnitErrorCode::case_mismatch);
  CHECK(code_of("kwh", UnitMode::lenient) == UnitErrorCode::case_mismatch);
  CHECK(code_of("Mw") == UnitErrorCode::case_mismatch);
  CHECK(code_of("MWH") == UnitErrorCode::case_mismatch);
  CHECK(code_of("foo") == UnitErrorCode::unknown_symbol);
  CHECK(code_of("kJ") == UnitErrorCode::unknown_symbol);  // no auto prefix

  const auto err = UnitCatalog::instance().parse("KWh");
  REQUIRE_FALSE(err.has_value());
  CHECK(err.error().message.find("did you mean 'kWh'") != std::string::npos);

  SUBCASE("syntax errors")
  {
    for (const auto* bad : {"USD/(m3/s",
                            "USD/",
                            "MW^",
                            "MW^100",
                            "a b",
                            "MW..s",
                            "()",
                            "*MW",
                            "MW)"})
    {
      CAPTURE(bad);
      CHECK(code_of(bad) == UnitErrorCode::syntax);
    }
  }

  SUBCASE("offset units only standalone")
  {
    CHECK(UnitCatalog::instance().is_valid("degC"));
    CHECK(code_of("degC/h") == UnitErrorCode::offset_unit);
    CHECK(code_of("degC^2") == UnitErrorCode::offset_unit);
  }
}

TEST_CASE(
    "units - deprecated aliases: strict error, lenient normalize")  // NOLINT
{
  const auto& cat = UnitCatalog::instance();
  CHECK(code_of("pu") == UnitErrorCode::deprecated_alias);
  CHECK(code_of("$/MWh") == UnitErrorCode::deprecated_alias);
  CHECK(code_of("hm³") == UnitErrorCode::deprecated_alias);
  CHECK(code_of("tCO2") == UnitErrorCode::deprecated_alias);

  const auto lenient = cat.parse("$/MWh", UnitMode::lenient);
  REQUIRE(lenient.has_value());
  CHECK(lenient.value_or(units::Unit {}).canonical == "USD/MWh");
  CHECK(lenient.value_or(units::Unit {}).warnings.size() == 1);

  // Accepted aliases normalize silently in strict mode too.
  const auto yr = cat.parse("USD/kW/yr");
  REQUIRE(yr.has_value());
  CHECK(yr.value_or(units::Unit {}).canonical == "USD/kW/year");
  CHECK(yr.value_or(units::Unit {}).warnings.empty());
}

TEST_CASE("units - canonical form and dimensions")  // NOLINT
{
  const auto& cat = UnitCatalog::instance();
  const auto check = [&](std::string_view expr,
                         std::string_view canonical,
                         std::string_view dim)
  {
    CAPTURE(expr);
    const auto u = cat.parse(expr);
    REQUIRE(u.has_value());
    CHECK(u.value_or(units::Unit {}).canonical == canonical);
    CHECK(cat.dimension_string(u.value_or(units::Unit {}).dimension) == dim);
  };
  check("", "1", "1");
  check("1/year", "1/year", "time^-1");
  check("MW.s", "MW.s", "length^2.mass.time^-2");
  check("USD/(m3/s)/h", "USD/(m3/s)/h", "length^-3.currency");
  check("p.u.", "p.u.", "1");
  check("(m3/s)^-1", "(m3/s)^-1", "length^-3.time");
  check("tCO2e/MWh", "tCO2e/MWh", "length^-2.mass^-1.time^2.emission");
}

TEST_CASE("units - conversions")  // NOLINT
{
  CHECK(conv(1.0, "MWh", "kWh") == doctest::Approx(1000.0));
  CHECK(conv(1000.0, "kWh", "MWh") == doctest::Approx(1.0));
  CHECK(conv(1.0, "MWh", "GJ") == doctest::Approx(3.6));
  CHECK(conv(3.6, "GJ", "MWh") == doctest::Approx(1.0));
  CHECK(conv(1.0, "kWh", "GJ") == doctest::Approx(0.0036));
  CHECK(conv(1.0, "hm3", "m3") == doctest::Approx(1e6));
  CHECK(conv(1e6, "m3", "hm3") == doctest::Approx(1.0));
  CHECK(conv(1.0, "hm3", "Mm3") == doctest::Approx(1.0));
  CHECK(conv(1.0, "USD/MWh", "USD/kWh") == doctest::Approx(0.001));
  CHECK(conv(1.0, "USD/kWh", "USD/MWh") == doctest::Approx(1000.0));
  CHECK(conv(1.0, "m3/s", "hm3/h") == doctest::Approx(0.0036));
  CHECK(conv(1.0, "MW/min", "MW/h") == doctest::Approx(60.0));
  CHECK(conv(20.0, "degC", "K") == doctest::Approx(293.15));
  CHECK(conv(300.0, "K", "degC") == doctest::Approx(26.85));

  const auto k = UnitCatalog::instance().conversion_factor("MWh", "GJ");
  CHECK(k.value_or(0.0) == doctest::Approx(3.6));
  CHECK_FALSE(UnitCatalog::instance().conversion_factor("degC", "K"));
}

TEST_CASE("units - dimension mismatch is an error")  // NOLINT
{
  const auto& cat = UnitCatalog::instance();
  for (const auto& [from, to] :
       std::vector<std::pair<std::string, std::string>> {
           {"MW", "MWh"},
           {"USD", "AUD"},
           {"t", "tCO2e"},
           {"hm3", "m3/s"},
           {"USD/MWh", "USD/MW"},
       })
  {
    CAPTURE(from);
    CAPTURE(to);
    const auto r = cat.convert(1.0, from, to);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().code == UnitErrorCode::dimension_mismatch);
  }
  CHECK(cat.check_dimension("GWh", "MWh").has_value());
  const auto bad = cat.check_dimension("MW", "MWh");
  REQUIRE_FALSE(bad.has_value());
  CHECK(bad.error().code == UnitErrorCode::dimension_mismatch);
}

TEST_CASE("units - (unit, scale) certificates")  // NOLINT
{
  const auto& cat = UnitCatalog::instance();
  // stored values in (MWh, scale 1000) → GWh, scale 1: × 1000 / 1000.
  const auto r = cat.rescale_factor(ScaledUnit {.unit = "MWh", .scale = 1000.0},
                                    ScaledUnit {.unit = "GWh", .scale = 1.0});
  CHECK(r.value_or(0.0) == doctest::Approx(1.0));

  // A volume stored in hm3 with scale 1e-3 is 2.5 * 1e-3 hm3 = 2500 m3.
  const auto p =
      cat.to_physical(2.5, ScaledUnit {.unit = "hm3", .scale = 1e-3}, "m3");
  CHECK(p.value_or(0.0) == doctest::Approx(2500.0));

  const auto zero = cat.rescale_factor(ScaledUnit {.unit = "MW", .scale = 0.0},
                                       ScaledUnit {.unit = "MW"});
  REQUIRE_FALSE(zero.has_value());
  CHECK(zero.error().code == UnitErrorCode::invalid_scale);

  const auto inf = cat.rescale_factor(
      ScaledUnit {.unit = "MW"},
      ScaledUnit {.unit = "MW",
                  .scale = std::numeric_limits<double>::infinity()});
  CHECK_FALSE(inf.has_value());

  const auto dim =
      cat.rescale_factor(ScaledUnit {.unit = "MW"}, ScaledUnit {.unit = "MWh"});
  REQUIRE_FALSE(dim.has_value());
  CHECK(dim.error().code == UnitErrorCode::dimension_mismatch);
}

TEST_CASE("units - mode names and error codes")  // NOLINT
{
  CHECK(units::parse_unit_mode("strict") == UnitMode::strict);
  CHECK(units::parse_unit_mode("lenient") == UnitMode::lenient);
  CHECK_FALSE(units::parse_unit_mode("Strict").has_value());
  CHECK(units::to_string(UnitMode::lenient) == "lenient");
  CHECK(units::to_string(UnitErrorCode::case_mismatch) == "case_mismatch");
  CHECK(units::to_string(UnitErrorCode::invalid_scale) == "invalid_scale");
}

TEST_CASE("units - model_options.units_mode option")  // NOLINT
{
  PlanningOptions opts;
  CHECK(PlanningOptionsLP {opts}.units_mode() == UnitMode::strict);
  opts.model_options.units_mode = OptName {"lenient"};
  CHECK(PlanningOptionsLP {opts}.units_mode() == UnitMode::lenient);
  opts.model_options.units_mode = OptName {"strict"};
  CHECK(PlanningOptionsLP {opts}.units_mode() == UnitMode::strict);

  SUBCASE("merge propagates units_mode")
  {
    ModelOptions base;
    ModelOptions other;
    other.units_mode = OptName {"lenient"};
    base.merge(other);
    CHECK(base.units_mode.value_or("") == "lenient");
  }

  SUBCASE("validate_planning rejects an unknown mode")
  {
    Planning p;
    p.system.bus_array = {
        {
            .uid = Uid {1},
            .name = "b1",
        },
    };
    p.simulation.block_array = {
        {
            .uid = Uid {1},
            .duration = 1.0,
        },
    };
    p.simulation.stage_array = {
        {
            .uid = Uid {1},
            .count_block = 1,
        },
    };
    p.options.model_options.units_mode = OptName {"loose"};
    const auto r = validate_planning(p);
    CHECK(std::ranges::any_of(r.errors,
                              [](const std::string& m)
                              { return m.contains("units_mode"); }));
    p.options.model_options.units_mode = OptName {"lenient"};
    const auto ok = validate_planning(p);
    CHECK_FALSE(std::ranges::any_of(ok.errors,
                                    [](const std::string& m)
                                    { return m.contains("units_mode"); }));
  }
}

TEST_CASE("units - every unit-dialect string validates")  // NOLINT
{
  const auto& registry = UnitRegistry::instance();
  REQUIRE(registry.size() > 0);
  const auto errors = registry.validate(UnitCatalog::instance());
  for (const auto& e : errors) {
    INFO(e);
  }
  CHECK(errors.empty());

  const auto gcost = registry.resolve("generator", "gcost", "gtopt");
  REQUIRE(gcost.has_value());
  CHECK(gcost.value_or(units::Unit {}).canonical == "USD/MWh");
  CHECK_FALSE(registry.resolve("generator", "nope", "gtopt").has_value());

  // The PLEXOS ramp unit converts to gtopt's with factor 60.
  const auto plexos = registry.unit_for("commitment", "ramp_up", "plexos");
  const auto native = registry.unit_for("commitment", "ramp_up", "gtopt");
  REQUIRE((plexos && native));
  CHECK(UnitCatalog::instance()
            .conversion_factor(plexos.value_or(""), native.value_or(""))
            .value_or(0.0)
        == doctest::Approx(60.0));

  const UnitRegistry bad {std::string_view {
      R"({"version": 1, "units": [{"class": "x", "canonical": "y", "dialect": "gtopt", "unit": "KWh"}]})"}};
  CHECK(bad.validate(UnitCatalog::instance()).size() == 1);
}

TEST_CASE("units - catalog source file matches the compiled-in copy")  // NOLINT
{
  const auto path =
      std::filesystem::path {GTOPT_TEST_SHARE_DIR} / "units_catalog.json";
  const auto content = daw::read_file(path.string());
  REQUIRE(content.has_value());
  CHECK(content.value_or("") == kBuiltinUnitsCatalogJson);
}

TEST_CASE("units - test loader honours GTOPT_UNITS_CATALOG_FILE")  // NOLINT
{
  // Unset → compiled-in catalog.
  platform::unset_env("GTOPT_UNITS_CATALOG_FILE");
  CHECK(units::load_units_catalog_for_tests().entries().size()
        == UnitCatalog::instance().entries().size());

  // A private dir: a fixed name in temp_directory_path() collided
  // between concurrent test processes.
  const auto dir = gtopt::test::unique_test_dir("units_catalog_override");
  const auto file = dir / "gtopt_units_catalog_override_test.json";
  {
    std::ofstream out(file, std::ios::binary);
    REQUIRE(out.good());
    out << R"({"version": 1, "base_dimensions": [{"name": "length", "symbol": "m"}],
            "units": [{"symbol": "m", "dimension": {"length": 1}, "factor": 1, "description": "", "aliases": []}]})";
    out.close();
    CHECK_FALSE(out.fail());
  }
  platform::set_env("GTOPT_UNITS_CATALOG_FILE", file.string());
  CHECK(units::load_units_catalog_for_tests().entries().size() == 1);
  // The production singleton never reads the environment.
  CHECK(UnitCatalog::instance().entries().size() > 1);

  platform::set_env("GTOPT_UNITS_CATALOG_FILE",
                    (dir / "missing.json").string());
  CHECK_THROWS_AS(std::ignore = units::load_units_catalog_for_tests(),
                  std::runtime_error);
  platform::unset_env("GTOPT_UNITS_CATALOG_FILE");
  std::filesystem::remove_all(dir);
}

TEST_CASE("units - C++/Python parity golden (bit-exact)")  // NOLINT
{
  using gtopt::units_test::Golden;
  const auto path = std::filesystem::path {GTOPT_TEST_FIXTURES_DIR}
      / "units_parity_golden.json";
  const auto content = daw::read_file(path.string());
  REQUIRE(content.has_value());
  const auto golden =
      daw::json::from_json<Golden>(content.value_or("{}"), StrictParsePolicy);
  const auto& cat = UnitCatalog::instance();

  // Every catalog symbol and alias is covered by the golden.
  std::size_t spellings = 0;
  for (const auto& e : cat.entries()) {
    spellings += 1 + e.aliases.size();
  }
  CHECK(golden.expressions.size() >= 2 * spellings);

  for (const auto& row : golden.expressions) {
    CAPTURE(row.expr);
    CAPTURE(row.mode);
    const auto mode = units::parse_unit_mode(row.mode);
    REQUIRE(mode.has_value());
    const auto u = cat.parse(row.expr, mode.value_or(UnitMode::strict));
    if (row.error.has_value()) {
      REQUIRE_FALSE(u.has_value());
      CHECK(units::to_string(u.error().code) == row.error.value_or(""));
      continue;
    }
    REQUIRE(u.has_value());
    const auto unit = u.value_or(units::Unit {});
    CHECK(unit.canonical == row.canonical.value_or(""));
    CHECK(unit.factor == from_hex(row.factor.value_or("nan")));  // exact
    CHECK(unit.offset == from_hex(row.offset.value_or("nan")));  // exact
    const auto dim = row.dimension.value_or(std::vector<int> {});
    REQUIRE(dim.size() == cat.base_dimensions().size());
    for (std::size_t i = 0; i < dim.size(); ++i) {
      CHECK(unit.dimension.exponents.at(i) == dim[i]);
    }
  }
  for (const auto& c : golden.conversions) {
    CAPTURE(c.from);
    CAPTURE(c.to);
    const auto r = cat.convert(from_hex(c.value), c.from, c.to);
    if (c.error.has_value()) {
      REQUIRE_FALSE(r.has_value());
      CHECK(units::to_string(r.error().code) == c.error.value_or(""));
    } else {
      REQUIRE(r.has_value());
      CHECK(r.value_or(0.0) == from_hex(c.result.value_or("nan")));  // exact
    }
  }
}
