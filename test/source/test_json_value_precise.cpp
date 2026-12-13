// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_json_value_precise.cpp
 * @brief gtopt::JsonValue reads every real exactly 
 *
 * daw's default policy is not correctly rounded: a plain
 * ``daw::json::json_value`` read 0.86 % of the numbers in cases/ off by an
 * ulp or more.  gtopt::JsonValue sets ``IEEE754Precise::yes``; this pins
 * every number of every case under cases/ bit-exactly against
 * ``std::from_chars`` (the correctly rounded value).
 */

#include <bit>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/json/json_parse_policy.hpp>

#include "test_paths.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] double exact_real(std::string_view lit)
{
  double v = 0.0;
  const auto res = std::from_chars(lit.data(), lit.data() + lit.size(), v);
  REQUIRE(res.ec == std::errc {});
  return v;
}

struct RealCount
{
  std::size_t numbers {0};
  std::size_t wrong {0};
  std::string first_wrong {};
};

// NOLINTNEXTLINE(misc-no-recursion)
void check_reals(const JsonValue& v, RealCount& c)
{
  if (v.is_class() || v.is_array()) {
    for (const auto& m : v) {
      check_reals(m.value, c);
    }
    return;
  }
  if (!v.is_number()) {
    return;
  }
  const auto sv = v.get_string_view();
  const std::string_view raw {sv.data(), sv.size()};
  ++c.numbers;
  const bool same = std::bit_cast<std::uint64_t>(v.as<double>())
      == std::bit_cast<std::uint64_t>(exact_real(raw));
  if (!same && c.wrong++ == 0) {
    c.first_wrong = std::string {raw};
  }
}

}  // namespace

TEST_CASE("JsonValue reads reals exactly")  // NOLINT
{
  SUBCASE("the reproducer")
  {
    std::string doc = R"({"x":0.23076923076923078,"y":364.30678733031675})";
    const JsonValue v {json_document(doc)};
    CHECK(std::bit_cast<std::uint64_t>(v["x"].as<double>())
          == std::bit_cast<std::uint64_t>(0.23076923076923078));
    CHECK(std::bit_cast<std::uint64_t>(v["y"].as<double>())
          == std::bit_cast<std::uint64_t>(364.30678733031675));
  }

  SUBCASE("every number in cases/")
  {
    namespace fs = std::filesystem;
    RealCount count;
    for (const auto& e : fs::directory_iterator {GTOPT_TEST_CASES_DIR}) {
      const auto file = e.path() / (e.path().filename().string() + ".json");
      if (!e.is_directory() || !fs::is_regular_file(file)) {
        continue;
      }
      std::ifstream in {file};
      std::stringstream ss;
      ss << in.rdbuf();
      auto text = ss.str();
      try {
        check_reals(JsonValue {json_document(text)}, count);
      } catch (const daw::json::json_exception&) {
        continue;  // not JSON this walker reads (none today)
      }
    }
    CAPTURE(count.first_wrong);
    CHECK(count.numbers > 50000);
    CHECK(count.wrong == 0);
  }
}
