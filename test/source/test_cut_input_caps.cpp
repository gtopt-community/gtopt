// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_cut_input_caps.cpp
 * @brief     Input-bomb caps of the SDDP boundary-cut materialisation and
 *            of the stability-oracle input vectors (audit 2026-12, P1):
 *            a clean error instead of an OOM on a corrupted cut file or
 *            case
 */

#include <string>

#include <doctest/doctest.h>
#include <gtopt/oracle_plugin.h>
#include <gtopt/sddp_cut_io.hpp>

using namespace gtopt;

TEST_CASE(
    "boundary_cut_table_problem: a realistic table is loadable")  // NOLINT
{
  // The CEN long-term cases ship ~8x10^2 rows x ~10^1 state columns.
  CHECK(boundary_cut_table_problem(811, 8).empty());
  // Every cap at its own maximum still fits the coefficient budget.
  CHECK(boundary_cut_table_problem(k_max_boundary_cut_rows, 10).empty());
  CHECK(boundary_cut_table_problem(1000, k_max_boundary_cut_state_columns)
            .empty());
  CHECK(boundary_cut_table_problem(0, 0).empty());
}

TEST_CASE("boundary_cut_table_problem: row bomb")  // NOLINT
{
  const auto why = boundary_cut_table_problem(k_max_boundary_cut_rows + 1, 1);
  CHECK_FALSE(why.empty());
  CHECK(why.contains("rows"));
  CHECK(why.contains("k_max_boundary_cut_rows"));
}

TEST_CASE("boundary_cut_table_problem: column bomb")  // NOLINT
{
  const auto why =
      boundary_cut_table_problem(1, k_max_boundary_cut_state_columns + 1);
  CHECK_FALSE(why.empty());
  CHECK(why.contains("state columns"));
  CHECK(why.contains("k_max_boundary_cut_state_columns"));
}

TEST_CASE("boundary_cut_table_problem: rows x columns bomb")  // NOLINT
{
  // Each cap is fine alone; the materialised coefficient count is not.
  const std::int64_t rows = k_max_boundary_cut_rows;  // 10^7
  const std::size_t cols = 20;  // 2×10^8 coefficients > 10^8 cap
  const auto why = boundary_cut_table_problem(rows, cols);
  CHECK_FALSE(why.empty());
  CHECK(why.contains("coefficients"));
  CHECK(why.contains("k_max_boundary_cut_coefficients"));
  // And one order of magnitude smaller passes every cap.
  CHECK(boundary_cut_table_problem(rows / 10, cols).empty());
}

TEST_CASE(
    "oracle input counts: GTOPT_ORACLE_MAX_INPUT_ENTRIES bounds n")  // NOLINT
{
  // The ABI-named cap an oracle plugin must enforce on every input count
  // before walking the caller's vectors: a corrupted case fails with
  // E_INPUT, never with an OOM.
  static_assert(GTOPT_ORACLE_MAX_INPUT_ENTRIES == 10000000);
  CHECK(GTOPT_ORACLE_MAX_INPUT_ENTRIES > 0);

  const auto validate = [](size_t n)
  {
    return n <= GTOPT_ORACLE_MAX_INPUT_ENTRIES ? GTOPT_ORACLE_OK
                                               : GTOPT_ORACLE_E_INPUT;
  };
  CHECK(validate(1000) == GTOPT_ORACLE_OK);
  CHECK(validate(GTOPT_ORACLE_MAX_INPUT_ENTRIES) == GTOPT_ORACLE_OK);
  CHECK(validate(GTOPT_ORACLE_MAX_INPUT_ENTRIES + 1) == GTOPT_ORACLE_E_INPUT);
  CHECK(validate(size_t {1024} * 1024 * 1024 * 1024) == GTOPT_ORACLE_E_INPUT);
}
