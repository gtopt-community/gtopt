/**
 * @file      gtopt_lp_runner.hpp
 * @brief     LP build, solve, stats, and output writing
 * @date      2026-04-08
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Separated from gtopt_main.cpp so that the heavy Arrow/Parquet headers
 * (pulled in via planning_lp.hpp) compile in their own translation unit.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>

#include <gtopt/planning.hpp>
#include <gtopt/sddp_enums.hpp>

namespace gtopt
{

struct MainOptions;

/// Resolve the solver the run will use and apply its configuration to
/// @p planning: pin the effective solver name (`--solver` > planning pin >
/// GTOPT_SOLVER / plugin priority) on
/// `planning.options.lp_matrix_options.solver_name`, overlay the
/// `.gtopt.conf [solver.<name>]` section under `solver_options`, and
/// auto-discover `<input_directory>/solvers/<name>.prm` into
/// `solver_options.param_file` when unset.  Idempotent; gtopt_main runs it
/// before writing the pre-solve snapshot (gtopt_state.json) so the
/// snapshot records the solver and the resolved parameter file.
void resolve_solver_setup(Planning& planning, const MainOptions& opts);

/// Verdict of the post-solve `low_memory` usage check.
enum class LowMemoryUsageVerdict : std::uint8_t
{
  ok = 0,  ///< Counts consistent with the mode
  /// `low_memory = off` but a backend was loaded more than once (WARN)
  unexpected_rebuild,
  /// `low_memory != off` but no backend was ever reconstructed (WARN)
  not_effective,
};

/// Result of `classify_low_memory_usage`.
struct LowMemoryUsageCheck
{
  LowMemoryUsageVerdict verdict {LowMemoryUsageVerdict::ok};
  /// Backend solves that ran on an already-loaded backend
  /// (`backend_solves - load_calls`, 0 when not positive).  Not a fault
  /// under `low_memory != off`: the synchronized backward pass keeps cell
  /// (s, k) live from its use as cut source at phase k+1 to its use as
  /// target at phase k, and solver fallbacks / MIP fix-and-resolve
  /// re-solve the loaded backend.  Reported at INFO.
  std::size_t reused_solves {0};
};

/// Pure classification behind the end-of-run `low_memory` line: the
/// counts summed over every (scene, phase) cell of the run.
/// `backend_solves == 0` (nothing solved in the counted window, e.g. a
/// cascade final-level write-out LP) is always `ok`: no usage to judge.
[[nodiscard]] LowMemoryUsageCheck classify_low_memory_usage(
    LowMemoryMode mode,
    std::size_t num_cells,
    std::size_t load_calls,
    std::size_t backend_solves) noexcept;

/// Build the LP model, solve it, and write output.
///
/// Wraps the full LP pipeline: matrix construction, optional LP-file dump,
/// coefficient stats, solver invocation, post-solve stats, and output
/// writing.  Returns 0 on success, 1 when the solver finds no optimal
/// solution, or an error string on hard failures.
[[nodiscard]] std::expected<int, std::string> build_solve_and_output(
    Planning&& planning, const MainOptions& opts);

}  // namespace gtopt
