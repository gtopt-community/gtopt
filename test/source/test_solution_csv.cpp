// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include <doctest/doctest.h>
#include <gtopt/solution_csv.hpp>

using namespace gtopt;

namespace
{
SolutionRow make_row(int status)
{
  return SolutionRow {
      .scene_uid = make_uid<Scene>(3),
      .phase_uid = make_uid<Phase>(7),
      .status = status,
      .obj_value = 1234.5,
      .kappa = 2.0,
      .max_kappa = 9.0,
      .gap = 0.01,
      .gap_change = 0.5,
      .solve_ticks = 100.0,
      .solve_time_s = 0.25,
      .solve_calls = 4,
      .infeasible_count = 0,
      .scale_objective = 1000.0,
      .gtopt_version = "1.2.0-dev",
      .gtopt_revision = "v1.1.0-23-gabc",
  };
}

/// The CSV text Arrow writes for @p rows.
std::string solution_text(const std::vector<SolutionRow>& rows,
                          bool with_kappa = true)
{
  const auto text = solution_csv_table(rows, with_kappa).to_csv();
  REQUIRE(text.has_value());
  return text.value_or("");
}
}  // namespace

TEST_CASE("solution.csv header and row field counts stay in sync")  // NOLINT
{
  // This is the drift guard: adding a SolutionRow field without updating
  // both the columns and the cells would break this invariant.
  for (const bool with_kappa : {true, false}) {
    CAPTURE(with_kappa);
    const auto cols = solution_csv_columns(with_kappa);
    CHECK(cols.size() == (with_kappa ? 21U : 19U));
    CHECK(solution_csv_cells(make_row(0), with_kappa).size() == cols.size());
    const auto table =
        solution_csv_table(std::vector {make_row(0)}, with_kappa);
    CHECK_FALSE(table.ragged());
  }
}

TEST_CASE("solution_status_name maps CLP status codes")  // NOLINT
{
  CHECK(solution_status_name(0) == "optimal");
  CHECK(solution_status_name(1) == "infeasible");
  CHECK(solution_status_name(2) == "unbounded");
  CHECK(solution_status_name(3) == "iteration_limit");
  CHECK(solution_status_name(4) == "error");
  CHECK(solution_status_name(solution_status_limit_polished)
        == "limit_polished");
  CHECK(solution_status_name(solution_status_limit_incumbent)
        == "limit_incumbent");

  SUBCASE("out-of-range and the never-solved sentinel report unknown")
  {
    CHECK(solution_status_name(-1) == "unknown");
    CHECK(solution_status_name(7) == "unknown");
    CHECK(solution_status_name(99) == "unknown");
  }
}

TEST_CASE("solution.csv bytes: plain header and plain rows")  // NOLINT
{
  // Byte compatibility with the historical hand-formatted file: header
  // unquoted, numbers in shortest round-trip form, no quotes anywhere.
  const auto text = solution_text({make_row(0), make_row(-1)});
  CHECK(text
        == "scene,phase,status,status_name,obj_value,kappa,max_kappa,"
           "gap,gap_change,solve_ticks,solve_time_s,solve_calls,"
           "infeasible_count,scale_objective,best_bound,bound_gap_abs,"
           "bound_gap,bound_kind,relaxed_tolerance,gtopt_version,"
           "gtopt_revision\n"
           "3,7,0,optimal,1234.5,2,9,0.01,0.5,100,0.25,4,0,1000,,,,,,"
           "1.2.0-dev,v1.1.0-23-gabc\n"
           "3,7,-1,unknown,1234.5,2,9,0.01,0.5,100,0.25,4,0,1000,,,,,,"
           "1.2.0-dev,v1.1.0-23-gabc\n");
  CHECK(text.starts_with(solution_csv_header()));
  const auto no_kappa = solution_text({make_row(0)}, /*with_kappa=*/false);
  CHECK(no_kappa.starts_with(solution_csv_header(/*with_kappa=*/false)));
  CHECK_FALSE(solution_csv_header(/*with_kappa=*/false).contains("kappa"));
}

TEST_CASE("solution.csv ends with the gtopt build columns")  // NOLINT
{
  const auto header = solution_csv_header();
  CHECK(header.ends_with(",gtopt_version,gtopt_revision\n"));
  const auto text = solution_text({make_row(0)});
  CHECK(text.ends_with(",1000,,,,,,1.2.0-dev,v1.1.0-23-gabc\n"));
}

TEST_CASE("solution.csv publishes the proven bound, empty when none")
// NOLINT
{
  const auto cell = [](const SolutionRow& row,
                       std::string_view name,
                       bool omit_objective = false)
  {
    const auto cols = solution_csv_columns(/*with_kappa=*/true);
    const auto cells =
        solution_csv_cells(row, /*with_kappa=*/true, omit_objective);
    REQUIRE(cells.size() == cols.size());
    for (std::size_t i = 0; i < cols.size(); ++i) {
      if (cols[i].name == name) {
        return cells[i];
      }
    }
    return std::string {"no such column"};
  };

  SUBCASE("no bound: empty cells, never 0")
  {
    const auto row = make_row(0);
    for (const auto* name : {"best_bound",
                             "bound_gap_abs",
                             "bound_gap",
                             "bound_kind",
                             "relaxed_tolerance"})
    {
      CAPTURE(name);
      CHECK(cell(row, name).empty());
    }
  }
  SUBCASE("a bound and its gap")
  {
    auto row = make_row(0);
    row.best_bound = 1200.0;
    row.bound_gap_abs = 34.5;
    row.bound_gap = 0.028;
    row.relaxed_tolerance = false;
    CHECK(cell(row, "best_bound") == "1200");
    CHECK(cell(row, "bound_gap_abs") == "34.5");
    CHECK(cell(row, "bound_gap") == "0.028");
    CHECK(cell(row, "bound_kind") == "exact");
    CHECK(cell(row, "relaxed_tolerance") == "0");
    row.bound_approximate = true;
    row.relaxed_tolerance = true;
    CHECK(cell(row, "bound_kind") == "approximate");
    CHECK(cell(row, "relaxed_tolerance") == "1");
    // Confidential mode: the bound gives the objective away.
    CHECK(cell(row, "obj_value", true).empty());
    CHECK(cell(row, "best_bound", true).empty());
    CHECK(cell(row, "bound_gap_abs", true).empty());
    CHECK(cell(row, "bound_gap", true) == "0.028");
  }
}

TEST_CASE("solution.csv quotes a revision with a comma or quote")  // NOLINT
{
  auto row = make_row(0);
  row.gtopt_version = "1.2.0,dirty";
  row.gtopt_revision = R"(v1 "x")";
  const auto text = solution_text({row});
  const auto back = read_csv_strings(text);
  REQUIRE(back.has_value());
  REQUIRE(back->rows.size() == 1);
  CHECK(back->rows[0].size() == back->header.size());
  CHECK(back->at(0, "gtopt_version") == "1.2.0,dirty");
  CHECK(back->at(0, "gtopt_revision") == R"(v1 "x")");
  CHECK(back->at(0, "status_name") == "optimal");
  CHECK(back->at(0, "obj_value") == "1234.5");
}

TEST_CASE("solution.csv omit_objective leaves obj_value empty")  // NOLINT
{
  // Confidential market mode: the objective holds the offer-cost term.
  const auto cells = solution_csv_cells(
      make_row(0), /*with_kappa=*/true, /*omit_objective=*/true);
  CHECK(cells.at(4).empty());
  const auto text = solution_csv_table(std::vector {make_row(0)},
                                       /*with_kappa=*/true,
                                       /*omit_objective=*/true)
                        .to_csv();
  REQUIRE(text.has_value());
  CHECK_FALSE(text.value_or("").contains("1234.5"));
  const auto back = read_csv_strings(text.value_or(""));
  REQUIRE(back.has_value());
  CHECK(back->at(0, "obj_value").empty());
  CHECK(back->at(0, "status_name") == "optimal");
  // Without the flag the value is there.
  CHECK(solution_text({make_row(0)}).contains("1234.5"));
}
