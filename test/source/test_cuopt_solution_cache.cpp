// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cuopt_solution_cache.cpp
 * @brief     cuOpt plugin solution reads and cache, with fake getters (no
 *            GPU).
 * @date      2026-12-16
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 *  - cuopt_read_vector(): a fake `cuOptGetPrimalSolution` /
 *    `cuOptGetReducedCosts` writes n + m entries, as cuOpt's PDLP +
 *    crossover does; the read must not overrun (run under ASan,
 *    `-DUSE_SANITIZER=Address`, to see an overrun as a hard error) and
 *    keeps the n model entries.
 *  - CuOptSolutionCache: after delete-then-add of rows the getters see no
 *    stale duals and the warm-start dual stays aligned.
 */

#include <array>
#include <cstddef>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/cuopt_solution_cache.hpp>
#include <gtopt/cuopt_solution_read.hpp>

using namespace gtopt;

namespace
{

/// A cuOpt getter that copies everything its "solution" holds: n columns
/// plus one crossover slack per row (PDLP + crossover, cuOpt 26.12).
struct FakeCrossoverGetter
{
  std::vector<double> held;  // n + m values
  int calls {0};

  int operator()(double* dst)
  {
    ++calls;
    for (std::size_t k = 0; k < held.size(); ++k) {
      dst[k] =
          held[k];  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    }
    return 0;  // CUOPT_SUCCESS
  }
};

}  // namespace

TEST_CASE(
    "cuopt_read_vector - getter writing n + m does not overrun")  // NOLINT
{
  constexpr std::size_t n = 3;
  constexpr std::size_t m = 4;
  FakeCrossoverGetter getter {
      .held = {1.0, 2.0, 3.0, 10.0, 20.0, 30.0, 40.0},
  };
  REQUIRE(getter.held.size() == n + m);

  std::vector<double> out;
  const int status = cuopt_read_vector(out, n, m, getter);
  CHECK(status == 0);
  CHECK(getter.calls == 1);
  REQUIRE(out.size() == n);  // the model's columns only
  CHECK(out[0] == doctest::Approx(1.0));
  CHECK(out[1] == doctest::Approx(2.0));
  CHECK(out[2] == doctest::Approx(3.0));
}

TEST_CASE(
    "cuopt_read_vector - a smaller write keeps zeros and status")  // NOLINT
{
  // A simplex solve writes exactly n entries; a failing getter none.
  std::vector<double> out {9.0, 9.0};
  FakeCrossoverGetter exact {.held = {5.0, 6.0}};
  CHECK(cuopt_read_vector(out, 2, 3, exact) == 0);
  REQUIRE(out.size() == 2);
  CHECK(out[1] == doctest::Approx(6.0));

  const auto failing = [](double* /*dst*/) { return 7; };
  CHECK(cuopt_read_vector(out, 2, 3, failing) == 7);
  REQUIRE(out.size() == 2);
  CHECK(out[0] == doctest::Approx(0.0));  // reset, not the stale 5.0
}

TEST_CASE(
    "CuOptSolutionCache - delete then add rows leaves no stale duals")  // NOLINT
{
  CuOptSolutionCache c;
  c.solved = true;
  c.primal = {1.0, 2.0};
  c.dual = {10.0, 11.0, 12.0, 13.0};  // rows r0..r3
  c.reduced = {0.0, 0.5};

  REQUIRE(c.vector_readable(c.dual, 4));

  // delete rows 1 and 3 (descending, as delete_rows passes them) ...
  const std::array<int, 2> drop {3, 1};
  c.on_rows_deleted(drop);
  // ... then add two rows: 4 rows again, the old dual length.
  c.on_structure_edited();

  SUBCASE("the getters return zeros, not misaligned old duals")
  {
    CHECK_FALSE(c.vector_readable(c.dual, 4));
    CHECK_FALSE(c.vector_readable(c.primal, 2));
    CHECK_FALSE(c.vector_readable(c.reduced, 2));
  }
  SUBCASE("the warm-start dual follows the remaining rows")
  {
    REQUIRE(c.dual.size() == 2);  // r0, r2; the new rows get 0 at seed time
    CHECK(c.dual[0] == doctest::Approx(10.0));
    CHECK(c.dual[1] == doctest::Approx(12.0));
  }
}

TEST_CASE(
    "CuOptSolutionCache - delete of rows added after the solve")  // NOLINT
{
  CuOptSolutionCache c;
  c.solved = true;
  c.dual = {10.0, 11.0};  // rows r0, r1 at solve time
  c.on_structure_edited();  // add rows r2, r3 (no dual yet)
  const std::array<int, 2> drop {3, 0};
  c.on_rows_deleted(drop);  // model now r1, r2
  REQUIRE(c.dual.size() == 1);
  CHECK(c.dual[0] == doctest::Approx(11.0));  // r1; r2 is padded with 0
}

TEST_CASE(
    "CuOptSolutionCache - readable only when solved and unedited")  // NOLINT
{
  CuOptSolutionCache c;
  c.primal = {1.0};
  CHECK_FALSE(c.vector_readable(c.primal, 1));  // no solve yet
  c.solved = true;
  CHECK(c.vector_readable(c.primal, 1));
  CHECK_FALSE(c.vector_readable(c.primal, 2));  // size mismatch
  c.on_structure_edited();
  CHECK_FALSE(c.vector_readable(c.primal, 1));
  c = CuOptSolutionCache {};  // a new solve resets the cache
  CHECK_FALSE(c.structure_edited);
}
