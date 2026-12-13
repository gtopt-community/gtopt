// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_set_option_root_prefix.cpp
 * @brief     `--set` accepts the paths the help text advertises, spelled
 *            from the planning root (`planning_options.X`, `options.X`)
 * @date      2026-12-09
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `--help` documents `--constraint-mode` as shorthand for `--set
 * planning_options.constraint_mode=...`, but the `--set` paths are
 * relative to `planning.options`, so that spelling was rejected as
 * "unknown option" (also `planning_options.model_options.X`).
 */

#include <string>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/gtopt_json_io.hpp>
#include <gtopt/planning.hpp>

using namespace gtopt;

TEST_CASE("--set: planning_options. / options. root prefix")  // NOLINT
{
  SUBCASE("constraint_mode, as the --constraint-mode help says")
  {
    Planning planning;
    REQUIRE(apply_set_options(planning,
                              {"planning_options.constraint_mode=normal"}));
    CHECK(planning.options.constraint_mode == ConstraintMode::normal);
    REQUIRE(apply_set_options(planning, {"options.constraint_mode=debug"}));
    CHECK(planning.options.constraint_mode == ConstraintMode::debug);
    REQUIRE(apply_set_options(planning, {"constraint_mode=strict"}));
    CHECK(planning.options.constraint_mode == ConstraintMode::strict);
  }
  SUBCASE("model_options keys under the root prefix")
  {
    Planning planning;
    REQUIRE(apply_set_options(planning,
                              {
                                  "planning_options.model_options.lp_reduction="
                                  "true",
                                  "options.model_options.use_single_bus=true",
                              }));
    CHECK(planning.options.model_options.lp_reduction.value_or(false));
    CHECK(planning.options.model_options.use_single_bus.value_or(false));
  }
  SUBCASE("solver_options setter under the root prefix")
  {
    Planning planning;
    REQUIRE(apply_set_options(planning,
                              {"planning_options.solver_options.threads=3"}));
    CHECK(planning.options.solver_options.threads == 3);
  }
  SUBCASE("model_options keys advertised by --help")
  {
    const std::vector<std::string> keys {
        "model_options.allow_oversupply=true",
        "model_options.continuous_phases=all",
        "model_options.demand_fail_cost=5000",
        "model_options.hydro_use_value=1",
        "model_options.kirchhoff_mode=node_angle",
        "model_options.line_losses_override=true",
        "model_options.lp_reduction=true",
        "model_options.naming_dialect=gtopt",
        "model_options.price_convention=default",
        "model_options.pricing_mode=fixed",
        "model_options.scale_objective=1000",
        "model_options.use_kirchhoff=true",
        "model_options.use_line_losses=false",
        "model_options.use_single_bus=false",
        "model_options.battery_annual_standing_loss=0.01",
    };
    for (const auto& k : keys) {
      CAPTURE(k);
      Planning planning;
      CHECK(apply_set_options(planning, {k}));
    }
  }
  SUBCASE("a bare root is still an error")
  {
    Planning planning;
    CHECK_FALSE(apply_set_options(planning, {"planning_options.=1"}));
  }
}
