// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      test_input_options.cpp
 * @brief options.input_options: defaults, JSON, merge 
 * @date      2026-12-05
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <string_view>

#include <doctest/doctest.h>
#include <gtopt/input_options.hpp>
#include <gtopt/json/json_options.hpp>
#include <gtopt/planning_options_lp.hpp>

using namespace gtopt;

TEST_CASE("InputOptions: defaults")  // NOLINT
{
  const InputOptions opts;
  CHECK(opts.effective_csv_delimiter() == CsvDelimiter::auto_detect);
  CHECK(opts.effective_csv_decimal() == CsvDecimal::auto_detect);
  CHECK(opts.effective_null_cells() == NullCellPolicy::error);
  CHECK(opts.effective_missing_rows() == MissingRowsPolicy::warn);
  CHECK(opts.effective_missing_cuts_file() == MissingCutsFilePolicy::error);

  const PlanningOptionsLP lp_opts {PlanningOptions {}};
  CHECK(lp_opts.input_options().effective_null_cells()
        == NullCellPolicy::error);
}

TEST_CASE("InputOptions: JSON round trip")  // NOLINT
{
  constexpr std::string_view json = R"({
      "input_options": {
        "csv_delimiter": "semicolon",
        "csv_decimal": "comma",
        "null_cells": "zero",
        "missing_rows": "error",
        "missing_cuts_file": "warn"
      }
  })";
  const auto options = daw::json::from_json<PlanningOptions>(json);
  const auto& io = options.input_options;
  CHECK(io.effective_csv_delimiter() == CsvDelimiter::semicolon);
  CHECK(io.effective_csv_decimal() == CsvDecimal::comma);
  CHECK(io.effective_null_cells() == NullCellPolicy::zero);
  CHECK(io.effective_missing_rows() == MissingRowsPolicy::error);
  CHECK(io.effective_missing_cuts_file() == MissingCutsFilePolicy::warn);

  const auto out = daw::json::to_json(options);
  CHECK(out.contains(R"("csv_delimiter":"semicolon")"));
  const auto back = daw::json::from_json<PlanningOptions>(out);
  CHECK(back.input_options.effective_csv_decimal() == CsvDecimal::comma);
  CHECK(back.input_options.effective_null_cells() == NullCellPolicy::zero);
}

TEST_CASE("InputOptions: a typo is a hard error")  // NOLINT
{
  CHECK_THROWS((void)daw::json::from_json<PlanningOptions>(
      R"({"input_options": {"csv_delimiter": "semicolom"}})"));
  CHECK_THROWS((void)daw::json::from_json<PlanningOptions>(
      R"({"input_options": {"null_cells": "ignore"}})"));
}

TEST_CASE("InputOptions: merge keeps the set fields")  // NOLINT
{
  InputOptions base;
  base.csv_delimiter = CsvDelimiter::semicolon;
  InputOptions over;
  over.null_cells = NullCellPolicy::zero;
  base.merge(over);
  CHECK(base.effective_csv_delimiter() == CsvDelimiter::semicolon);
  CHECK(base.effective_null_cells() == NullCellPolicy::zero);

  PlanningOptions popts;
  PlanningOptions other;
  other.input_options.missing_rows = MissingRowsPolicy::zero;
  popts.merge(std::move(other));
  CHECK(popts.input_options.effective_missing_rows()
        == MissingRowsPolicy::zero);
}

TEST_CASE("InputOptions: long_index_build")  // NOLINT
{
  CHECK(InputOptions {}.effective_long_index_build() == LongIndexBuild::sorted);

  const auto options = daw::json::from_json<PlanningOptions>(
      R"({"input_options": {"long_index_build": "incremental"}})");
  CHECK(options.input_options.effective_long_index_build()
        == LongIndexBuild::incremental);
  const auto out = daw::json::to_json(options);
  CHECK(out.contains(R"("long_index_build":"incremental")"));
  const auto back = daw::json::from_json<PlanningOptions>(out);
  CHECK(back.input_options.effective_long_index_build()
        == LongIndexBuild::incremental);

  const PlanningOptionsLP lp_opts {options};
  CHECK(lp_opts.input_options().effective_long_index_build()
        == LongIndexBuild::incremental);

  CHECK_THROWS((void)daw::json::from_json<PlanningOptions>(
      R"({"input_options": {"long_index_build": "sort"}})"));
}

TEST_CASE(
    "InputOptions: schedule_value_cache and uc_expression_cache")  // NOLINT
{
  const InputOptions defaults {};
  CHECK(defaults.effective_schedule_value_cache());
  CHECK(defaults.effective_uc_expression_cache());

  const auto options = daw::json::from_json<PlanningOptions>(
      R"({"input_options": {"schedule_value_cache": false,)"
      R"( "uc_expression_cache": false}})");
  CHECK_FALSE(options.input_options.effective_schedule_value_cache());
  CHECK_FALSE(options.input_options.effective_uc_expression_cache());

  const auto out = daw::json::to_json(options);
  CHECK(out.contains(R"("schedule_value_cache":false)"));
  CHECK(out.contains(R"("uc_expression_cache":false)"));
  const auto back = daw::json::from_json<PlanningOptions>(out);
  CHECK_FALSE(back.input_options.effective_schedule_value_cache());
  CHECK_FALSE(back.input_options.effective_uc_expression_cache());

  const PlanningOptionsLP lp_opts {options};
  CHECK_FALSE(lp_opts.input_options().effective_schedule_value_cache());
  CHECK_FALSE(lp_opts.input_options().effective_uc_expression_cache());

  // merge: the merged-in set value wins; an unset one keeps ours.
  InputOptions merged {};
  merged.merge(options.input_options);
  CHECK_FALSE(merged.effective_schedule_value_cache());
  CHECK_FALSE(merged.effective_uc_expression_cache());
  InputOptions on {};
  on.uc_expression_cache = true;
  on.merge(InputOptions {});
  CHECK(on.effective_uc_expression_cache());
  on.merge(options.input_options);
  CHECK_FALSE(on.effective_uc_expression_cache());
}
