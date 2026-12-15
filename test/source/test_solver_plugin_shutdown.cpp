// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_solver_plugin_shutdown.cpp
 * @brief     SolverRegistry::shutdown_plugins and the optional
 *            gtopt_plugin_shutdown export (runs on every platform)
 * @date      2026-12-10
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * On Windows the test binaries hung at exit in a few random processes:
 * ExitProcess terminated HiGHS' task-executor workers, then libhighs'
 * detach-time destructor joined them forever (gdb: ExitProcess ->
 * LdrShutdownProcess -> libhighs -> winpthread join).  The executables
 * now call shutdown_plugins() before returning from main; the HiGHS
 * plugin releases the executor there.
 */

#include <optional>

#include <doctest/doctest.h>
#include <gtopt/linear_interface.hpp>
#include <gtopt/platform/dynlib.hpp>
#include <gtopt/solver_registry.hpp>

using namespace gtopt;

namespace
{

/// min x  s.t.  x >= 2,  0 <= x <= 10: optimum 2.  Returns the
/// objective, or nullopt when the solve is not optimal (no REQUIRE here:
/// the callers wrap it in CHECK).
[[nodiscard]] std::optional<double> plugin_shutdown_solve_once()
{
  LinearInterface li("highs");
  const auto x = li.add_col(SparseCol {
      .lowb = 0.0,
      .uppb = 10.0,
      .cost = 1.0,
  });
  SparseRow row;
  row[x] = 1.0;
  row.greater_equal(2.0);  // SparseRow's default uppb is 0, not +inf
  (void)li.add_row(row);  // NOLINT
  const auto r = li.resolve(SolverOptions {});
  if (!r.has_value() || !li.is_optimal()) {
    return std::nullopt;
  }
  return li.get_obj_value();
}

}  // namespace

TEST_CASE(  // NOLINT
    "SolverRegistry - shutdown_plugins releases, solving still works")
{
  auto& reg = SolverRegistry::instance();
  reg.load_all_plugins();
  if (!reg.has_solver("highs")) {
    MESSAGE("HiGHS plugin not available - skipping");
    return;
  }

  SUBCASE("the HiGHS plugin exports gtopt_plugin_shutdown")
  {
    bool found = false;
    for (const auto& rep : reg.plugin_reports()) {
      if (rep.plugin_name != "highs") {
        continue;
      }
      // Already loaded by the registry: this only takes another reference
      // (never closed, like the registry's own handle).
      auto* handle = platform::dynlib_open(rep.path);
      REQUIRE(handle != nullptr);
      CHECK(platform::dynlib_symbol(handle, "gtopt_plugin_shutdown")
            != nullptr);
      found = true;
    }
    CHECK(found);
  }

  SUBCASE("solve, shut down (twice), solve again")
  {
    CHECK(plugin_shutdown_solve_once().value_or(-1.0) == doctest::Approx(2.0));
    reg.shutdown_plugins();
    reg.shutdown_plugins();  // idempotent
    // Not terminal: HiGHS rebuilds its scheduler on the next run().
    CHECK(plugin_shutdown_solve_once().value_or(-1.0) == doctest::Approx(2.0));
    reg.shutdown_plugins();
  }
}
