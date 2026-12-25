// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <cmath>
#include <limits>
#include <optional>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/slack_mode.hpp>

using namespace gtopt;

namespace
{
constexpr SlackFieldNames k_names {
    .mode = "efin_mode",
    .cost = "efin_cost",
};

[[nodiscard]] auto resolve(const std::optional<std::string>& mode,
                           std::optional<double> cost)
{
  return resolve_slack("Reservoir 'r1'", k_names, mode, cost);
}
}  // namespace

TEST_CASE("SlackMode names round-trip")  // NOLINT
{
  CHECK(enum_from_name<SlackMode>("hard") == SlackMode::hard);
  CHECK(enum_from_name<SlackMode>("soft") == SlackMode::soft);
  CHECK_FALSE(enum_from_name<SlackMode>("inf").has_value());
}

TEST_CASE("resolve_slack: no mode infers from the cost")  // NOLINT
{
  SUBCASE("no cost -> hard")
  {
    const auto r = resolve(std::nullopt, std::nullopt);
    REQUIRE(r.has_value());
    CHECK(r->mode == SlackMode::hard);
    CHECK_FALSE(r->soft_cost().has_value());
  }
  SUBCASE("positive cost -> soft at the cost")
  {
    const auto r = resolve(std::nullopt, 5000.0);
    REQUIRE(r.has_value());
    CHECK(r->is_soft());
    CHECK(r->soft_cost().value_or(-1.0) == doctest::Approx(5000.0));
  }
  SUBCASE("explicit 0 without a mode is an error that asks for the mode")
  {
    const auto r = resolve(std::nullopt, 0.0);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().find("efin_mode") != std::string::npos);
    CHECK(r.error().find("Reservoir 'r1'") != std::string::npos);
  }
  SUBCASE("an empty mode string counts as unset")
  {
    const auto r = resolve(std::string {}, 7.0);
    REQUIRE(r.has_value());
    CHECK(r->is_soft());
  }
}

TEST_CASE("resolve_slack: explicit modes")  // NOLINT
{
  SUBCASE("hard without cost")
  {
    const auto r = resolve("hard", std::nullopt);
    REQUIRE(r.has_value());
    CHECK(r->mode == SlackMode::hard);
  }
  SUBCASE("hard with a cost is a contradiction")
  {
    CHECK_FALSE(resolve("hard", 10.0).has_value());
    CHECK_FALSE(resolve("hard", 0.0).has_value());
  }
  SUBCASE("soft with 0 is a free slack (0 means 0)")
  {
    const auto r = resolve("soft", 0.0);
    REQUIRE(r.has_value());
    CHECK(r->is_soft());
    CHECK(r->soft_cost().value_or(-1.0) == doctest::Approx(0.0));
  }
  SUBCASE("soft with a cost")
  {
    const auto r = resolve("soft", 12.5);
    REQUIRE(r.has_value());
    CHECK(r->soft_cost().value_or(-1.0) == doctest::Approx(12.5));
  }
  SUBCASE("soft without a cost is an error")
  {
    const auto r = resolve("soft", std::nullopt);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().find("efin_cost") != std::string::npos);
  }
  SUBCASE("unknown mode word")
  {
    const auto r = resolve("unlimited", std::nullopt);
    REQUIRE_FALSE(r.has_value());
    CHECK(r.error().find("unlimited") != std::string::npos);
  }
}

TEST_CASE("resolve_slack: bad costs under every mode")  // NOLINT
{
  const double inf = std::numeric_limits<double>::infinity();
  const double nan = std::numeric_limits<double>::quiet_NaN();
  for (const auto& mode : {std::optional<std::string> {},
                           std::optional<std::string> {"soft"},
                           std::optional<std::string> {"hard"}})
  {
    CAPTURE(mode.value_or("<unset>"));
    CHECK_FALSE(resolve(mode, -1.0).has_value());
    CHECK_FALSE(resolve(mode, inf).has_value());
    CHECK_FALSE(resolve(mode, nan).has_value());
  }
  // An infinite cost is never read as "hard": the message names the mode
  // field to write instead.
  const auto r = resolve(std::nullopt, inf);
  REQUIRE_FALSE(r.has_value());
  CHECK(r.error().find("efin_mode") != std::string::npos);
}
