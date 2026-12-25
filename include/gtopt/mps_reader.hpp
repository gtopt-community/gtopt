/**
 * @file      mps_reader.hpp
 * @brief     MPS reader and plugin solve for `gtopt --solve-mps`
 * @date      2026-12-14
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Reads an LP/MIP in MPS format (plain, `.gz` or `.zst`) into a
 * `FlatLinearProblem` and solves it with a solver plugin through
 * `LinearInterface`: the same load, option mapping and solve path a gtopt
 * run uses.  Used by the solver corpus (docs/solver-corpus.md) so MPS
 * reproducers test the plugins, not only the solvers' own CLIs.
 *
 * Supported MPS: free format (fields split on blanks, names without
 * blanks; a fixed-format file whose names hold no blanks reads the same),
 * sections NAME, OBJSENSE, OBJNAME, ROWS, COLUMNS (with the `'MARKER'`
 * `'INTORG'` / `'INTEND'` integer markers), RHS, RANGES, BOUNDS (UP, LO,
 * FX, FR, MI, PL, BV, LI, UI) and ENDATA.  Conventions:
 * - an RHS entry on the objective row is the negated objective constant;
 * - free rows other than the objective are dropped;
 * - columns default to [0, +inf), integer columns too (no implicit
 *   binary upper bound);
 * - `UP` with a negative value on a column whose lower bound is still the
 *   default 0 makes the lower bound -inf (the classic MPS rule);
 * - quadratic, SOS, semi-continuous and indicator sections are refused.
 */

#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/linear_problem.hpp>
#include <gtopt/solver_options.hpp>

namespace gtopt
{

/// A problem read from an MPS file.  Infinite bounds are ±`DblMax`.
struct MpsModel
{
  std::string name {};
  bool maximize {false};
  /// Objective constant (from the RHS of the objective row, negated).
  double obj_constant {0.0};

  std::vector<std::string> col_names {};
  std::vector<std::string> row_names {};
  std::vector<double> obj {};
  std::vector<double> col_lb {};
  std::vector<double> col_ub {};
  std::vector<double> row_lb {};
  std::vector<double> row_ub {};
  std::vector<std::int32_t> int_cols {};  ///< sorted integer columns

  /// Compressed sparse columns (sorted rows, no duplicate entries).
  std::vector<std::int32_t> matbeg {};
  std::vector<std::int32_t> matind {};
  std::vector<double> matval {};

  [[nodiscard]] int ncols() const noexcept
  {
    return static_cast<int>(col_names.size());
  }
  [[nodiscard]] int nrows() const noexcept
  {
    return static_cast<int>(row_names.size());
  }
  [[nodiscard]] bool is_mip() const noexcept { return !int_cols.empty(); }
};

/// The text of @p path: `.gz` through zlib, `.zst` through zstd, anything
/// else read as is.  `.xz` and `.bz2` are refused with a hint.
[[nodiscard]] std::expected<std::string, std::string> read_mps_text(
    const std::filesystem::path& path);

/// Parse MPS text (see the file comment for the dialect).
[[nodiscard]] std::expected<MpsModel, std::string> parse_mps(
    std::string_view text);

/// `read_mps_text` + `parse_mps`; errors name the file.
[[nodiscard]] std::expected<MpsModel, std::string> read_mps(
    const std::filesystem::path& path);

/// The flat problem for `LinearInterface::load_flat`: a minimisation
/// (a maximisation is negated), ±`DblMax` bounds mapped to ±@p infinity.
[[nodiscard]] FlatLinearProblem mps_to_flat(const MpsModel& model,
                                            double infinity);

/// Outcome of `solve_mps`.
struct MpsSolveResult
{
  std::string solver {};  ///< "name/version" of the backend
  /// optimal | infeasible | unbounded | not_optimal
  std::string status {};
  int raw_status {-1};  ///< LinearInterface::get_status()
  /// Objective in the MPS sense (constant included); set when optimal or
  /// when a solve stopped at a limit holds a feasible MIP incumbent (the
  /// incumbent's value; `status` then stays `not_optimal`).
  std::optional<double> objective {};
  double solve_seconds {0.0};
};

/// The objective `solve_mps` reports (MPS sense: @p minimized_obj is the
/// value of the minimisation `mps_to_flat` built, negated back for a
/// maximisation): the optimum, or the incumbent of a solve stopped at a
/// limit that holds a feasible (integer-feasible) point; nullopt when the
/// solve ended with no feasible point.
[[nodiscard]] constexpr std::optional<double> mps_reported_objective(
    bool optimal, bool has_incumbent, double minimized_obj, bool maximize)
{
  if (!optimal && !has_incumbent) {
    return std::nullopt;
  }
  return maximize ? -minimized_obj : minimized_obj;
}

/// Load @p model into a fresh `LinearInterface` of @p solver and solve it
/// once with @p options.  Errors: unknown solver, a MIP on an LP-only
/// solver (`SolverRegistry::supports_mip`), or a solve that raised an
/// error.
[[nodiscard]] std::expected<MpsSolveResult, std::string> solve_mps(
    const MpsModel& model,
    std::string_view solver,
    const SolverOptions& options);

}  // namespace gtopt
