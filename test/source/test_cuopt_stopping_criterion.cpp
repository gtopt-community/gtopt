// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cuopt_stopping_criterion.cpp
 * @brief     cuOpt's LP stopping criterion as `accepted_relaxed_tolerance`
 *            (pure mapping, no GPU).
 * @date      2026-12-26
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <optional>

#include <doctest/doctest.h>
#include <gtopt/cuopt_stopping_criterion.hpp>

using namespace gtopt;

TEST_CASE("cuOpt stopping criterion - every value")  // NOLINT
{
  const std::optional<bool> unknown {};
  const std::optional<bool> met {false};
  const std::optional<bool> relaxed {true};

  // Only `default` depends on what was requested.
  for (const auto beyond : {unknown, met, relaxed}) {
    CAPTURE(beyond.has_value());
    CAPTURE(beyond.value_or(false));
    CHECK(cuopt_accepted_relaxed_tolerance(0, beyond) == unknown);
    CHECK(cuopt_accepted_relaxed_tolerance(1, beyond) == met);
    CHECK(cuopt_accepted_relaxed_tolerance(3, beyond) == relaxed);
    CHECK(cuopt_accepted_relaxed_tolerance(4, beyond) == met);
    // Attribute not known to this cuOpt, and values it may add later.
    CHECK(cuopt_accepted_relaxed_tolerance(std::nullopt, beyond) == unknown);
    CHECK(cuopt_accepted_relaxed_tolerance(5, beyond) == unknown);
    CHECK(cuopt_accepted_relaxed_tolerance(-1, beyond) == unknown);
  }
  CHECK(cuopt_accepted_relaxed_tolerance(2, true) == relaxed);
  CHECK(cuopt_accepted_relaxed_tolerance(2, false) == unknown);
  CHECK(cuopt_accepted_relaxed_tolerance(2, std::nullopt) == unknown);
}

TEST_CASE("cuOpt stopping criterion - precision asked of barrier")  // NOLINT
{
  using Asked = CuOptBarrierTolerances;
  const auto asked = [](double feasibility, double complementarity, double gap)
  {
    return cuopt_asked_beyond_default(Asked {
        .feasibility = feasibility,
        .complementarity = complementarity,
        .objective_gap = gap,
    });
  };
  // cuOpt's defaults: the gap of an LP is checked at relative_gap_tolerance.
  CHECK(asked(1e-8, 1e-8, 0.0) == std::optional {true});
  CHECK(asked(1e-8, 1e-8, 1e-6) == std::optional {true});
  // Gap check off: the residual tolerances decide.
  CHECK(asked(1e-8, 1e-8, -1.0) == std::optional {false});
  CHECK(asked(1e-6, 1e-6, -1.0) == std::optional {false});
  CHECK(asked(1e-10, 1e-8, -1.0) == std::optional {true});
  CHECK(asked(1e-8, 1e-10, -1.0) == std::optional {true});

  // Parameters this cuOpt does not have.
  CHECK_FALSE(cuopt_asked_beyond_default(Asked {}).has_value());
  CHECK_FALSE(cuopt_asked_beyond_default(Asked {
                                             .feasibility = 1e-8,
                                             .complementarity = 1e-8,
                                         })
                  .has_value());
  CHECK(cuopt_asked_beyond_default(Asked {.feasibility = 1e-9})
        == std::optional {true});
}

TEST_CASE("cuOpt stopping criterion - warning of a relaxed end")  // NOLINT
{
  const auto measured = cuopt_relaxed_end_warning(5.6e-5);
  CHECK(measured.contains("relaxed tolerances"));
  CHECK(measured.contains("5.6e-05"));
  CHECK(measured.contains("duals"));
  CHECK(measured.contains("SDDP cuts"));
  CHECK(cuopt_relaxed_end_warning(std::nullopt).contains("not reported"));
}
