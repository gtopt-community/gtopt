// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_json_real_parse_exact.cpp
 * @brief     Reals parse bit-exactly through every daw input mode gtopt
 *            and its tests use (std::string and json_document() views)
 * @date      2026-12-02
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * daw_json_link 3.38.1 mis-parses, in its zero-terminated
 * mode (a ``std::string`` passed to ``from_json``), a variant real met out
 * of order (cached) whose long significand has leading fractional zeros:
 * ``"reactance": 0.00089999999999999998`` came back as 0.9 and
 * ``0.050000000000000003`` as 0.5 (audit D-15).  daw 3.31.0 parses them
 * exactly.  The suite builds cases with ``std::format("{:.17g}")`` and
 * parses ``std::string``s, so the bump silently changed the tie-LP, AC
 * check and LinDistFlow inputs.  These checks pin the exact values on
 * both input modes, in and out of member order, for the edge literals
 * those tests use (small, exponent, near the zero-impedance floor).
 * daw stays at 3.31.0 until a release passes this test.
 */

#include <array>
#include <bit>
#include <charconv>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/json/json_line.hpp>
#include <gtopt/json/json_parse_policy.hpp>

using namespace gtopt;

namespace
{

[[nodiscard]] double exact(std::string_view lit)
{
  double v = 0.0;
  const auto res = std::from_chars(lit.data(), lit.data() + lit.size(), v);
  REQUIRE(res.ec == std::errc {});
  return v;
}

/// Bit pattern: the check is bit-exact, not approximate.
[[nodiscard]] std::uint64_t bits(double v)
{
  return std::bit_cast<std::uint64_t>(v);
}

[[nodiscard]] double scalar(const OptTRealFieldSched& f)
{
  REQUIRE(f.has_value());
  const auto v = f.value_or(TRealFieldSched {-1.0});
  REQUIRE(std::holds_alternative<Real>(v));
  return std::get<Real>(v);
}

/// The literals: `{:.17g}` forms of the tie-LP sweep (0.9e-3 below the
/// floor, 1.1e-3 above, 1e-6 / 1e-12 near ties), the plain line values
/// and a few short forms.
constexpr auto k_literals = std::to_array<std::string_view>({
    "0.00089999999999999998",
    "0.0011000000000000001",
    "0.050000000000000003",
    "0.10000000000000001",
    "0.14999999999999999",
    "0.20000000000000001",
    "9.9999999999999995e-07",
    "9.9999999999999998e-13",
    "1.0000000000000001e-05",
    "0.0009",
    "0.9e-3",
    "1e-06",
    "0.01",
    "30",
});

}  // namespace

TEST_CASE("JSON reals parse exactly in every input mode"  // NOLINT
          * doctest::test_suite("daw_regression"))
{
  for (const auto lit : k_literals) {
    CAPTURE(lit);
    const double want = exact(lit);
    // In declaration order (voltage, resistance, reactance, tmax_*) and
    // reversed, so the variant members are also reached through daw's
    // out-of-order cache.
    const std::string in_order =
        std::format(R"({{"uid": 1, "name": "l", "bus_a": 1, "bus_b": 2,)"
                    R"( "voltage": {0}, "resistance": {0}, "reactance": {0},)"
                    R"( "tmax_ba": {0}, "tmax_ab": {0}}})",
                    lit);
    const std::string reversed = std::format(
        R"({{"tmax_ab": {0}, "tmax_ba": {0}, "reactance": {0},)"
        R"( "resistance": {0}, "voltage": {0}, "bus_b": 2, "bus_a": 1,)"
        R"( "name": "l", "uid": 1}})",
        lit);
    for (const auto& doc : {in_order, reversed}) {
      CAPTURE(doc);
      // std::string: daw's zero-terminated mode (what the tests use).
      const auto by_string =
          daw::json::from_json<Line>(std::string {doc}, StrictParsePolicy);
      // json_document(): a view (the production path).
      std::string text = doc;
      const auto by_view =
          daw::json::from_json<Line>(json_document(text), StrictParsePolicy);
      for (const auto* l : {&by_string, &by_view}) {
        CHECK(bits(scalar(l->voltage)) == bits(want));
        CHECK(bits(scalar(l->resistance)) == bits(want));
        CHECK(bits(scalar(l->reactance)) == bits(want));
      }
    }
  }
}
