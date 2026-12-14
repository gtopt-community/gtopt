// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cuopt_solution_read.cpp
 * @brief     cuOpt solution-read policy, no GPU needed
 * @date      2026-12-13
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <array>

#include <doctest/doctest.h>
#include <gtopt/cuopt_solution_read.hpp>

using namespace gtopt;

TEST_CASE("cuOpt solution read - numerical error is never read")  // NOLINT
{
  // The status whose cuOptGetDualSolution crashed.
  CHECK_FALSE(
      cuopt_termination_has_readable_solution(k_cuopt_term_numerical_error));
  CHECK_FALSE(
      cuopt_termination_has_readable_solution(k_cuopt_term_no_termination));
  // The codes mirror cuOpt 26.10's constants.h.
  CHECK(k_cuopt_term_no_termination == 0);
  CHECK(k_cuopt_term_numerical_error == 6);
  static_assert(!cuopt_termination_has_readable_solution(6));
}

TEST_CASE("cuOpt solution read - solution statuses are read")  // NOLINT
{
  // optimal 1, infeasible 2, unbounded 3, iteration_limit 4, time_limit 5,
  // primal_feasible 7, feasible_found 8, concurrent_limit 9, work_limit 10,
  // unbounded_or_infeasible 11: unchanged behaviour (read).
  constexpr std::array readable {
      1,
      2,
      3,
      4,
      5,
      7,
      8,
      9,
      10,
      11,
  };
  for (const int term : readable) {
    CAPTURE(term);
    CHECK(cuopt_termination_has_readable_solution(term));
  }
  static_assert(cuopt_termination_has_readable_solution(1));
}
