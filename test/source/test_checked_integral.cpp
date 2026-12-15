// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
//
// checked_integral (utils.hpp): untrusted number -> integer without UB,
// and the MATPOWER reader that uses it (bus numbers, NCOST, baseMVA).

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/matpower_case.hpp>
#include <gtopt/utils.hpp>

#include "tmp_dir_helpers.hpp"

using namespace gtopt;

namespace
{

constexpr double ci_nan = std::numeric_limits<double>::quiet_NaN();
constexpr double ci_inf = std::numeric_limits<double>::infinity();

/// Two buses (bus 1 slack), one generator on bus 1, one branch 1-2.
[[nodiscard]] std::string ci_case(const std::string& base = "100.0",
                                  const std::string& bus1 = "1",
                                  const std::string& gen_bus = "1",
                                  const std::string& ncost = "3",
                                  const std::string& fbus = "1")
{
  return std::format(R"(
function mpc = ci
mpc.baseMVA = {};
mpc.bus = [
	{} 3 0 0 0 0 1 1 0 230 1 1.1 0.9;
	2 1 50 0 0 0 1 1 0 230 1 1.1 0.9;
];
mpc.gen = [
	{} 0 0 10 -10 1 100 1 100 0;
];
mpc.gencost = [
	2 0 0 {} 0 10 0 0 0 0;
];
mpc.branch = [
	{} 2 0.01 0.1 0 100 100 100 0 0 1;
];
)",
                     base,
                     bus1,
                     gen_bus,
                     ncost,
                     fbus);
}

}  // namespace

TEST_CASE("checked_integral - floating point to int32")  // NOLINT
{
  using I = std::int32_t;
  constexpr auto lo = std::numeric_limits<I>::min();
  constexpr auto hi = std::numeric_limits<I>::max();

  CHECK(checked_integral<I>(0.0).value_or(-1) == 0);
  CHECK(checked_integral<I>(-0.0).value_or(-1) == 0);
  CHECK(checked_integral<I>(42.0).value_or(-1) == 42);
  CHECK(checked_integral<I>(-7.0).value_or(0) == -7);
  // exact limits are accepted, one past them is not
  CHECK(checked_integral<I>(static_cast<double>(lo)).value_or(0) == lo);
  CHECK(checked_integral<I>(static_cast<double>(hi)).value_or(0) == hi);
  CHECK_FALSE(checked_integral<I>(2147483648.0).has_value());  // 2^31
  CHECK_FALSE(checked_integral<I>(-2147483649.0).has_value());
  // non-finite, huge, fractional
  CHECK_FALSE(checked_integral<I>(ci_nan).has_value());
  CHECK_FALSE(checked_integral<I>(ci_inf).has_value());
  CHECK_FALSE(checked_integral<I>(-ci_inf).has_value());
  CHECK_FALSE(checked_integral<I>(1e300).has_value());
  CHECK_FALSE(checked_integral<I>(-1e300).has_value());
  CHECK_FALSE(checked_integral<I>(1.5).has_value());
  CHECK_FALSE(checked_integral<I>(-0.5).has_value());
  CHECK_FALSE(checked_integral<I>(1e-300).has_value());
  // float input
  CHECK(checked_integral<I>(3.0F).value_or(0) == 3);
  CHECK_FALSE(checked_integral<I>(3e9F).has_value());
}

TEST_CASE("checked_integral - unsigned and 64-bit targets")  // NOLINT
{
  using U = std::uint64_t;
  CHECK_FALSE(checked_integral<U>(-1.0).has_value());
  CHECK_FALSE(checked_integral<unsigned>(-1.0).has_value());
  CHECK(checked_integral<U>(0.0).value_or(1) == 0);
  // 2^64 is out of range; the largest double below it is not
  CHECK_FALSE(checked_integral<U>(18446744073709551616.0).has_value());
  CHECK(checked_integral<U>(18446744073709549568.0).value_or(0)
        == 18446744073709549568ULL);
  CHECK_FALSE(checked_integral<U>(ci_nan).has_value());
  CHECK_FALSE(checked_integral<U>(ci_inf).has_value());

  using L = std::int64_t;
  CHECK_FALSE(checked_integral<L>(9223372036854775808.0).has_value());  // 2^63
  CHECK(checked_integral<L>(-9223372036854775808.0).value_or(0)
        == std::numeric_limits<L>::min());
}

TEST_CASE("checked_integral - integer to integer")  // NOLINT
{
  CHECK(checked_integral<std::int32_t>(std::int64_t {5}).value_or(0) == 5);
  CHECK_FALSE(
      checked_integral<std::int32_t>(std::int64_t {4294967297}).has_value());
  CHECK_FALSE(
      checked_integral<std::int32_t>(std::int64_t {2147483648}).has_value());
  CHECK(checked_integral<std::int32_t>(std::int64_t {-2147483648}).value_or(0)
        == std::numeric_limits<std::int32_t>::min());
  CHECK_FALSE(checked_integral<std::uint64_t>(-1).has_value());
  CHECK_FALSE(
      checked_integral<std::int32_t>(std::numeric_limits<std::uint64_t>::max())
          .has_value());
  CHECK(checked_integral<std::int64_t>(std::uint64_t {1} << 62U).value_or(0)
        == static_cast<std::int64_t>(std::uint64_t {1} << 62U));
}

TEST_CASE("MATPOWER reader rejects non-integer numbers")  // NOLINT
{
  using acopf::parse_matpower;

  SUBCASE("a well-formed case parses")
  {
    const auto mc = parse_matpower(ci_case(), "ci");
    REQUIRE_MESSAGE(mc.has_value(), mc.error_or(""));
    CHECK(mc->bus_id.size() == 2);
    CHECK(mc->base_mva == doctest::Approx(100.0));
  }

  SUBCASE("fractional / huge / non-finite bus numbers")
  {
    for (const auto* bad : {"1.5", "1e300", "Inf", "-Inf", "nan"}) {
      CAPTURE(bad);
      const auto mc = parse_matpower(ci_case("100", bad), "ci");
      REQUIRE_FALSE(mc.has_value());
      CHECK(mc.error().contains("bus number"));
    }
  }

  SUBCASE("a fractional gen bus does not alias bus 1")
  {
    const auto mc = parse_matpower(ci_case("100", "1", "1.9"), "ci");
    REQUIRE_FALSE(mc.has_value());
    CHECK(mc.error().contains("gen bus"));
  }

  SUBCASE("a branch bus out of int range")
  {
    const auto mc = parse_matpower(ci_case("100", "1", "1", "3", "3e9"), "ci");
    REQUIRE_FALSE(mc.has_value());
    CHECK(mc.error().contains("branch from bus"));
  }

  SUBCASE("negative NCOST is an error, not a length_error")
  {
    const auto mc = parse_matpower(ci_case("100", "1", "1", "-5"), "ci");
    REQUIRE_FALSE(mc.has_value());
    CHECK(mc.error().contains("NCOST"));
  }

  SUBCASE("NCOST that is not an integer")
  {
    const auto mc = parse_matpower(ci_case("100", "1", "1", "1e300"), "ci");
    REQUIRE_FALSE(mc.has_value());
    CHECK(mc.error().contains("NCOST"));
  }

  SUBCASE("baseMVA without a value or with garbage")
  {
    for (const auto* bad : {"", "abc", "0", "-100"}) {
      CAPTURE(bad);
      const auto mc = parse_matpower(ci_case(bad), "ci");
      REQUIRE_FALSE(mc.has_value());
      CHECK(mc.error().contains("baseMVA"));
    }
  }

  SUBCASE("baseMVA as the last token, no '=' at all")
  {
    CHECK_FALSE(parse_matpower("mpc.baseMVA", "ci").has_value());
    CHECK_FALSE(parse_matpower("mpc.baseMVA =", "ci").has_value());
    CHECK_FALSE(parse_matpower("x mpc.baseMVA 100", "ci").has_value());
  }
}

TEST_CASE("MATPOWER reader refuses a file over the 64 MiB cap")  // NOLINT
{
  // Sparse files: only the size matters, the cap is checked before the
  // read.  At the cap the file is read (and rejected as a case, not as
  // too large); one byte more is refused by size.
  constexpr std::uintmax_t cap = std::uintmax_t {64} * 1024 * 1024;
  const auto dir = gtopt::test::unique_test_dir("matpower_cap");
  const auto path = dir / "case.m";
  {
    std::ofstream out {path};
    out << "function mpc = case\n";
  }
  std::filesystem::resize_file(path, cap);
  const auto at_cap = acopf::read_matpower(path);
  CHECK_FALSE((!at_cap.has_value() && at_cap.error().contains("-byte limit")));

  std::filesystem::resize_file(path, cap + 1);
  const auto over = acopf::read_matpower(path);
  REQUIRE_FALSE(over.has_value());
  CHECK(over.error().contains(std::format("over the {}-byte limit", cap)));
  std::filesystem::remove_all(dir);
}
