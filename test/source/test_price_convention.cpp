/**
 * @file      test_price_convention.cpp
 * @brief     Market price convention presets (model_options.price_convention)
 * @date      2026-12-06
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A preset only selects an existing pricing setting (today the post-MIP
 * `pricing_mode`); an explicit `pricing_mode` always wins.  The solve
 * cases reuse `cases/uc_pricing_fixed` (two units, two hours; prices
 * fixed (10, 10), fast_start (60, 10), see test_pricing_mode.cpp).
 */

// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/bus_lp.hpp>
#include <gtopt/json/json_model_options.hpp>
#include <gtopt/main_options.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/pricing_mode.hpp>
#include <gtopt/validate_planning.hpp>

#include "json_parse_helpers.hpp"
#include "solver_test_helpers.hpp"
#include "test_paths.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] PlanningOptionsLP options_with(OptName convention, OptName mode)
{
  PlanningOptions po;
  po.model_options.price_convention = std::move(convention);
  po.model_options.pricing_mode = std::move(mode);
  return PlanningOptionsLP {std::move(po)};
}

/// `cases/uc_pricing_fixed` with its `pricing_mode` replaced by @p mode
/// (unset when empty) and the preset @p convention.
[[nodiscard]] Planning uc_case(OptName convention,
                               OptName mode,
                               const std::string& solver)
{
  const auto path = std::filesystem::path {GTOPT_TEST_CASES_DIR}
      / "uc_pricing_fixed" / "uc_pricing_fixed.json";
  std::ifstream in(path);
  REQUIRE(in.good());
  const std::string json {std::istreambuf_iterator<char> {in},
                          std::istreambuf_iterator<char> {}};
  auto planning = gtopt::test_json::planning_from_json(json);
  planning.options.model_options.pricing_mode = std::move(mode);
  planning.options.model_options.price_convention = std::move(convention);
  planning.options.lp_matrix_options.solver_name = solver;
  return planning;
}

/// Hour prices at bus b2 of the solved case.
[[nodiscard]] std::vector<double> b2_prices(PlanningLP& planning_lp)
{
  auto result = planning_lp.resolve();
  REQUIRE(result.has_value());
  auto& system = planning_lp.system(SceneIndex {0}, PhaseIndex {0});
  auto& li = system.linear_interface();
  REQUIRE(li.is_optimal());
  const auto& scenario = planning_lp.simulation().scenarios().front();
  const auto& stage = planning_lp.simulation().stages().front();
  const auto duals = li.get_row_dual();
  const auto& buses = system.elements<BusLP>();
  REQUIRE(buses.size() == 2);
  std::vector<double> out;
  for (const auto& row :
       buses[1].balance_rows_at(scenario, stage) | std::views::values)
  {
    out.push_back(duals[row]);
  }
  return out;
}

}  // namespace

TEST_CASE("PriceConvention names and pricing modes")  // NOLINT
{
  CHECK(enum_from_name<PriceConvention>("default")
        == PriceConvention::standard);
  CHECK(enum_from_name<PriceConvention>("cl") == PriceConvention::cl);
  CHECK(enum_from_name<PriceConvention>("chile") == PriceConvention::cl);
  CHECK(enum_from_name<PriceConvention>("peru") == PriceConvention::pe);
  CHECK(enum_from_name<PriceConvention>("bolivia") == PriceConvention::bo);
  CHECK(enum_from_name<PriceConvention>("pjm") == PriceConvention::pjm);
  CHECK(enum_from_name<PriceConvention>("nyiso") == PriceConvention::nyiso);
  CHECK(enum_from_name<PriceConvention>("ercot") == PriceConvention::ercot);
  // Markets whose convention gtopt does not reproduce are not presets.
  CHECK_FALSE(enum_from_name<PriceConvention>("aemo").has_value());
  CHECK_FALSE(enum_from_name<PriceConvention>("sem").has_value());
  CHECK(enum_name(PriceConvention::standard) == "default");
  CHECK(enum_name(PriceConvention::cl) == "cl");

  constexpr auto fb = PricingMode::relaxed;  // a non-default fallback
  CHECK(convention_pricing_mode(PriceConvention::standard, fb) == fb);
  CHECK(convention_pricing_mode(PriceConvention::pjm, fb)
        == PricingMode::fast_start);
  CHECK(convention_pricing_mode(PriceConvention::nyiso, fb)
        == PricingMode::fast_start);
  for (const auto c : {PriceConvention::cl,
                       PriceConvention::pe,
                       PriceConvention::bo,
                       PriceConvention::ercot})
  {
    CHECK(convention_pricing_mode(c, fb) == PricingMode::fixed);
  }
  // Seven canonical (non-alias) entries.
  CHECK(std::ranges::count_if(price_convention_entries,
                              [](const auto& e) { return !e.is_alias; })
        == 7);
}

TEST_CASE("price_convention option resolution")  // NOLINT
{
  SUBCASE("unset: standard, pricing_mode default fixed")
  {
    const PlanningOptionsLP opts {PlanningOptions {}};
    CHECK(opts.price_convention() == PriceConvention::standard);
    CHECK(opts.pricing_mode() == PricingMode::fixed);
  }

  SUBCASE("preset supplies pricing_mode")
  {
    CHECK(options_with("pjm", {}).pricing_mode() == PricingMode::fast_start);
    CHECK(options_with("nyiso", {}).pricing_mode() == PricingMode::fast_start);
    CHECK(options_with("cl", {}).pricing_mode() == PricingMode::fixed);
    CHECK(options_with("default", {}).pricing_mode() == PricingMode::fixed);
    CHECK(options_with("chile", {}).price_convention() == PriceConvention::cl);
  }

  SUBCASE("explicit pricing_mode wins over the preset")
  {
    CHECK(options_with("pjm", "fixed").pricing_mode() == PricingMode::fixed);
    CHECK(options_with("cl", "relaxed").pricing_mode() == PricingMode::relaxed);
    CHECK(options_with({}, "fast_start").pricing_mode()
          == PricingMode::fast_start);
  }

  SUBCASE("unknown names fall through (validation rejects them)")
  {
    CHECK(options_with("bogus", {}).price_convention()
          == PriceConvention::standard);
    CHECK(options_with("bogus", {}).pricing_mode() == PricingMode::fixed);
    CHECK(options_with("pjm", "bogus").pricing_mode()
          == PricingMode::fast_start);
  }

  SUBCASE("model_options JSON round trip and merge")
  {
    const auto mo =
        daw::json::from_json<ModelOptions>(R"({"price_convention": "pjm"})");
    CHECK(mo.price_convention.value_or("") == "pjm");
    CHECK(mo.has_any());
    CHECK(daw::json::to_json(mo).contains(R"("price_convention":"pjm")"));

    ModelOptions base;
    base.price_convention = "cl";
    ModelOptions over;
    over.price_convention = "nyiso";
    base.merge(over);
    CHECK(base.price_convention.value_or("") == "nyiso");
  }

  SUBCASE("--price-convention CLI shortcut")
  {
    Planning planning;
    apply_cli_options(planning, MainOptions {.price_convention = "PJM"});
    CHECK(planning.options.model_options.price_convention.value_or("")
          == "pjm");
    // Aliases are canonicalised.
    apply_cli_options(planning, MainOptions {.price_convention = "chile"});
    CHECK(planning.options.model_options.price_convention.value_or("") == "cl");
    // The preset does not touch an explicit pricing_mode.
    planning.options.model_options.pricing_mode = "relaxed";
    apply_cli_options(planning, MainOptions {.price_convention = "nyiso"});
    CHECK(planning.options.model_options.pricing_mode.value_or("")
          == "relaxed");
    CHECK_THROWS(
        apply_cli_options(planning, MainOptions {.price_convention = "aemo"}));
  }

  SUBCASE("validate_planning rejects an unknown preset")
  {
    Planning planning;
    planning.options.model_options.price_convention = "sem";
    const auto result = validate_planning(planning);
    CHECK(std::ranges::any_of(result.errors,
                              [](const std::string& e)
                              { return e.contains("price_convention"); }));
  }
}

TEST_CASE("price_convention drives the UC pricing LP")  // NOLINT
{
  // One solver by default; GTOPT_TEST_SOLVERS=all sweeps every backend.
  for (const auto& solver : solver_test::sweep_mip_solvers({"cbc", "gurobi"})) {
    CAPTURE(solver);
    SUBCASE("pjm: fast-start prices")
    {
      PlanningLP lp(uc_case("pjm", {}, solver));
      CHECK(lp.options().pricing_mode() == PricingMode::fast_start);
      const auto p = b2_prices(lp);
      REQUIRE(p.size() == 2);
      CHECK(p[0] == doctest::Approx(60.0));
      CHECK(p[1] == doctest::Approx(10.0));
    }
    SUBCASE("cl: restricted (fixed) prices")
    {
      PlanningLP lp(uc_case("cl", {}, solver));
      const auto p = b2_prices(lp);
      REQUIRE(p.size() == 2);
      CHECK(p[0] == doctest::Approx(10.0));
      CHECK(p[1] == doctest::Approx(10.0));
    }
    SUBCASE("pjm with an explicit pricing_mode=fixed: fixed prices")
    {
      PlanningLP lp(uc_case("pjm", "fixed", solver));
      const auto p = b2_prices(lp);
      REQUIRE(p.size() == 2);
      CHECK(p[0] == doctest::Approx(10.0));
    }
  }
}
