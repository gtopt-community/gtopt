/**
 * @file      solution_csv.hpp
 * @brief     Row model + formatting for the solver-diagnostics `solution.csv`.
 * @date      2026-07-12
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `PlanningLP::write_out()` emits one `solution.csv` per run summarising, for
 * every solved `(scene, phase)` cell, the terminal status and the accumulated
 * solver-effort counters.  The column layout is defined once here so the
 * header and the per-row cells cannot drift apart (a mismatch would
 * silently shift every column and break the downstream `gtopt_compare`
 * reader); the CSV itself is written by Arrow (`CsvTable`).  Keeping the model
 * + formatters header-visible also lets them be unit-tested without standing up
 * a full `PlanningLP`.
 */

#pragma once

#include <cstddef>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/csv_table_writer.hpp>
#include <gtopt/phase.hpp>
#include <gtopt/scene.hpp>

namespace gtopt
{

/// One `solution.csv` row: per-`(scene, phase)` status plus the cumulative
/// solver-effort counters harvested from that cell's `SolverStats`.
struct SolutionRow
{
  SceneUid scene_uid;
  PhaseUid phase_uid;
  int status;  ///< CLP status code, or -1 for a never-solved cell
  /// Cell objective in PHYSICAL cost units (`LinearInterface::
  /// get_obj_value()`: the LP-raw objective × `scale_objective`, constants
  /// included).  Same convention for monolithic, SDDP and cascade — all
  /// three go through `PlanningLP::write_out()`.
  double obj_value;
  double kappa;  ///< Cell condition number, or -1 when unavailable
  double max_kappa;  ///< Run-wide max kappa (SDDP summary; -1 for monolithic)
  double gap;  ///< Final SDDP gap (0.0 for monolithic)
  double gap_change;  ///< Final SDDP stationary gap-change (1.0 for monolithic)
  double solve_ticks;  ///< Cumulative deterministic solver ticks on this cell
  double solve_time_s;  ///< Cumulative solve wall seconds on this cell
  std::size_t solve_calls;  ///< initial_solve + resolve count on this cell
  std::size_t
      infeasible_count;  ///< Non-optimal solves (feasibility-cut hotspots)
  /// Objective scale factor of the cell LP: `obj_value / scale_objective`
  /// is the LP-raw objective the solver reported.  Emitted so consumers
  /// (e.g. the golden comparator `tools/gtopt_compare_csv.py`) can convert
  /// between raw and physical units without re-reading the case options.
  double scale_objective;
  /// Lower bound of the cell's optimum that the solver gives, in the units
  /// of `obj_value`, its distance to `obj_value` (same units) and that
  /// distance relative to |obj_value|.  Empty cells when there is none,
  /// and for SDDP / cascade cells (a cell's bound says nothing about the
  /// policy; the run's is `gap`).
  std::optional<double> best_bound {};
  std::optional<double> bound_gap_abs {};
  std::optional<double> bound_gap {};
  /// The bound holds only within the solver's tolerances, it is no proof
  /// (`SolverBound::approximate`); meaningful with `best_bound`.
  bool bound_approximate {false};
  /// The solution was accepted at a relaxed tolerance; empty: unknown.
  std::optional<bool> relaxed_tolerance {};
  /// The gtopt build that wrote the file (`build_info()`): the version,
  /// e.g. "1.1.0" or "1.2.0-dev", and the `git describe` revision of its
  /// source tree ("unknown" outside a git checkout).  Same on every row.
  std::string_view gtopt_version {};
  std::string_view gtopt_revision {};
};

/// solution.csv status of a cell proven primal infeasible (CLP code 1).
inline constexpr int solution_status_infeasible = 1;

/// solution.csv status of a cell proven dual infeasible (unbounded, CLP
/// code 2).
inline constexpr int solution_status_unbounded = 2;

/// solution.csv status of a MIP that stopped at a limit (time / node /
/// memory) WITHOUT proving optimality and whose incumbent was then
/// polished (integers fixed, LP re-solved — `SolverOptions::mip_polish`).
/// The published objective / primal / duals are the polished LP's, but the
/// cell is not optimal for the MIP: it gets its own code rather than 0.
/// Also a MIP whose gas SLP did not settle (`SystemLP::mip_unsettled`).
inline constexpr int solution_status_limit_polished = 5;

/// solution.csv status of a MIP that stopped at a limit holding a feasible
/// incumbent that was NOT polished (`mip_polish = false`, or the fixed LP
/// failed): the published primal is the incumbent itself and the cell has
/// no duals (#1131).  `obj_value` is the incumbent objective when the
/// polish recorded it, NaN otherwise.
inline constexpr int solution_status_limit_incumbent = 6;

/// CLP status-code → human name.  Values follow the CLP convention
/// (0=optimal, 1=primal infeasible, 2=dual infeasible/unbounded,
/// 3=iteration limit, 4=error), plus gtopt's 5=limit_polished (see
/// `solution_status_limit_polished`) and 6=limit_incumbent (see
/// `solution_status_limit_incumbent`); anything else (incl. the -1
/// never-solved sentinel) reports "unknown".
[[nodiscard]] constexpr std::string_view solution_status_name(
    int status) noexcept
{
  switch (status) {
    case 0:
      return "optimal";
    case solution_status_infeasible:
      return "infeasible";
    case solution_status_unbounded:
      return "unbounded";
    case 3:
      return "iteration_limit";
    case 4:
      return "error";
    case solution_status_limit_polished:
      return "limit_polished";
    case solution_status_limit_incumbent:
      return "limit_incumbent";
    default:
      return "unknown";
  }
}

/// The single source of truth for the CSV column order/names.
/// `solution_csv_cells` emits one cell per column (`test_solution_csv`
/// pins that invariant); the file itself is written by Arrow
/// (`CsvTable`), so a cell with a comma or a quote (e.g. a `git describe`
/// revision) is quoted instead of shifting every later column.
///
/// @p with_kappa = false (`kappa_mode = off` everywhere) drops the `kappa`
/// and `max_kappa` columns: kappa is neither queried nor printed.
[[nodiscard]] inline std::vector<CsvColumn> solution_csv_columns(
    bool with_kappa = true)
{
  constexpr auto N = CsvKind::number;
  constexpr auto T = CsvKind::text;
  std::vector<CsvColumn> cols {
      {.name = "scene", .kind = N},
      {.name = "phase", .kind = N},
      {.name = "status", .kind = N},
      {.name = "status_name", .kind = T},
      {.name = "obj_value", .kind = N},
  };
  if (with_kappa) {
    cols.push_back({.name = "kappa", .kind = N});
    cols.push_back({.name = "max_kappa", .kind = N});
  }
  for (const auto* const name : {"gap",
                                 "gap_change",
                                 "solve_ticks",
                                 "solve_time_s",
                                 "solve_calls",
                                 "infeasible_count",
                                 "scale_objective",
                                 "best_bound",
                                 "bound_gap_abs",
                                 "bound_gap"})
  {
    cols.push_back({.name = name, .kind = N});
  }
  cols.push_back({.name = "bound_kind", .kind = T});
  cols.push_back({.name = "relaxed_tolerance", .kind = N});
  cols.push_back({.name = "gtopt_version", .kind = T});
  cols.push_back({.name = "gtopt_revision", .kind = T});
  return cols;
}

/// The header line of `solution.csv` (column names, comma-joined, trailing
/// newline): what Arrow writes for `solution_csv_columns`, whose names
/// need no quoting.
[[nodiscard]] inline std::string solution_csv_header(bool with_kappa = true)
{
  std::string out;
  for (const auto& col : solution_csv_columns(with_kappa)) {
    if (!out.empty()) {
      out += ',';
    }
    out += col.name;
  }
  out += '\n';
  return out;
}

/// The text of each cell of @p row, in the order of
/// `solution_csv_columns(with_kappa)`.  Numbers use `std::format("{}")`
/// (shortest round-trip), as `solution.csv` always did.  A missing bound is
/// an empty cell, never 0; `bound_kind` is `exact`, `approximate` or empty.
/// @p omit_objective leaves `obj_value`, `best_bound` and `bound_gap_abs`
/// empty (confidential market mode: the objective holds
/// the offer-cost term, docs/security/encrypted-inputs.md).
[[nodiscard]] inline std::vector<std::string> solution_csv_cells(
    const SolutionRow& row, bool with_kappa = true, bool omit_objective = false)
{
  const auto f = [](const auto& v) { return std::format("{}", v); };
  const auto opt = [&](const std::optional<double>& v)
  { return v.has_value() ? f(*v) : std::string {}; };
  std::vector<std::string> cells {
      f(row.scene_uid),
      f(row.phase_uid),
      f(row.status),
      std::string {solution_status_name(row.status)},
      omit_objective ? std::string {} : f(row.obj_value),
  };
  if (with_kappa) {
    cells.push_back(f(row.kappa));
    cells.push_back(f(row.max_kappa));
  }
  cells.push_back(f(row.gap));
  cells.push_back(f(row.gap_change));
  cells.push_back(f(row.solve_ticks));
  cells.push_back(f(row.solve_time_s));
  cells.push_back(f(row.solve_calls));
  cells.push_back(f(row.infeasible_count));
  cells.push_back(f(row.scale_objective));
  cells.push_back(omit_objective ? std::string {} : opt(row.best_bound));
  cells.push_back(omit_objective ? std::string {} : opt(row.bound_gap_abs));
  cells.push_back(opt(row.bound_gap));
  cells.emplace_back(!row.best_bound.has_value() ? ""
                         : row.bound_approximate ? "approximate"
                                                 : "exact");
  cells.emplace_back(!row.relaxed_tolerance.has_value() ? ""
                         : *row.relaxed_tolerance       ? "1"
                                                        : "0");
  cells.emplace_back(row.gtopt_version);
  cells.emplace_back(row.gtopt_revision);
  return cells;
}

/// The `solution.csv` table of @p rows (write it with `CsvTable::write`);
/// @p omit_objective as in `solution_csv_cells`.
[[nodiscard]] inline CsvTable solution_csv_table(
    std::span<const SolutionRow> rows,
    bool with_kappa = true,
    bool omit_objective = false)
{
  CsvTable table {solution_csv_columns(with_kappa)};
  for (const auto& row : rows) {
    table.add_row(solution_csv_cells(row, with_kappa, omit_objective));
  }
  return table;
}

}  // namespace gtopt
