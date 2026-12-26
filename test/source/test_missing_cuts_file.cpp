// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_missing_cuts_file.cpp
 * @brief A missing FutureCost cuts_file is an error
 * @date      2026-12-05
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Before: SDDP warned and ran with α pinned at 0, monolithic warned and
 * ran without the cuts — a case that names a future-cost function and
 * runs without it gives different results with no error.
 */

#include <filesystem>
#include <optional>
#include <string>

#include <doctest/doctest.h>
#include <gtopt/future_cost.hpp>
#include <gtopt/monolithic_method.hpp>
#include <gtopt/planning_lp.hpp>
#include <gtopt/sddp_method.hpp>

#include "sddp_engine_test_options.hpp"
#include "sddp_helpers.hpp"

using namespace gtopt;

namespace
{

[[nodiscard]] auto missing_cuts_path() -> std::string
{
  return (std::filesystem::temp_directory_path()
          / "gtopt_test_no_such_boundary_cuts.csv")
      .string();
}

/// The 3-phase hydro case with a FutureCost element; its `cuts_file` is
/// the missing file when @p on_element (the monolithic route), else the
/// caller passes it through SDDPOptions (as the SDDP tests do).
[[nodiscard]] auto planning_with_missing_cuts(
    std::optional<MissingCutsFilePolicy> policy, bool on_element) -> Planning
{
  auto planning = make_3phase_hydro_planning();
  planning.system.future_cost_array.push_back(
      FutureCost {.uid = Uid {1}, .name = "fcf"});
  if (on_element) {
    auto& fc = planning.system.future_cost_array.front();
    fc.cuts_file = missing_cuts_path();
    fc.mode = BoundaryCutsMode::combined;
  }
  planning.options.input_options.missing_cuts_file = policy;
  return planning;
}

}  // namespace

TEST_CASE("SDDP: a missing FutureCost cuts_file is an error")  // NOLINT
{
  std::filesystem::remove(missing_cuts_path());
  const auto run = [](std::optional<MissingCutsFilePolicy> policy)
  {
    auto planning = planning_with_missing_cuts(policy, /*on_element=*/false);
    planning.options.method = MethodType::sddp;
    PlanningLP planning_lp(std::move(planning));
    SDDPOptions opts = gtopt::test::engine_sddp_options();
    opts.max_iterations = 2;
    opts.enable_api = false;
    opts.boundary_cuts_file = missing_cuts_path();
    opts.boundary_cuts_mode = BoundaryCutsMode::combined;
    SDDPMethod sddp(planning_lp, opts);
    return sddp.solve();
  };

  SUBCASE("default: error naming the file and the option")
  {
    const auto result = run(std::nullopt);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().message.contains(missing_cuts_path()));
    CHECK(result.error().message.contains("missing_cuts_file"));
  }
  SUBCASE("missing_cuts_file = warn: the legacy run")
  {
    CHECK(run(MissingCutsFilePolicy::warn).has_value());
  }
}

TEST_CASE("Monolithic: a missing FutureCost cuts_file is an error")  // NOLINT
{
  std::filesystem::remove(missing_cuts_path());
  const auto run = [](std::optional<MissingCutsFilePolicy> policy)
  {
    auto planning = planning_with_missing_cuts(policy, /*on_element=*/true);
    planning.options.method = MethodType::monolithic;
    PlanningLP planning_lp(std::move(planning));
    MonolithicMethod mm;
    mm.enable_api = false;
    return mm.solve(planning_lp, SolverOptions {});
  };

  SUBCASE("default: error")
  {
    const auto result = run(std::nullopt);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error().message.contains("missing_cuts_file"));
  }
  SUBCASE("missing_cuts_file = warn: the legacy run")
  {
    CHECK(run(MissingCutsFilePolicy::warn).has_value());
  }
}
