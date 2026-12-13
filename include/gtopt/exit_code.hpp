/**
 * @file      exit_code.hpp
 * @brief     The one table of process exit codes of the gtopt binary
 * @date      2026-12-04
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every exit status of `gtopt` comes from `ExitCode` (documented in
 * docs/usage.md "Exit codes").  0-3 keep their historical meaning; 4-6
 * belong to the signal manager (graceful stop); 7 is the output-health
 * code (a result file could not be written); 8 is reserved for the
 * solver-failure split of and is not returned yet. A process
 * killed by a signal it does not handle exits with the shell's 128+N, which no
 * code here collides with.
 */

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

namespace gtopt
{

enum class ExitCode : std::uint8_t
{
  /// Optimal solution, or an informational command that succeeded.
  success = 0,
  /// Non-optimal solution (infeasible, abandoned, limit), or a failed
  /// informational command (`--check-solvers`, `--json-schema NAME`).
  non_optimal = 1,
  /// Command-line usage error (unknown flag, bad value, missing file of a
  /// flag).  Same value as `input_error`, as documented since 1.0.
  usage = 2,
  /// Input error (missing / invalid planning file, bad options).
  input_error = 2,
  /// Unexpected exception, solver crash.
  internal_error = 3,
  /// Stopped on request (SIGTERM / SIGINT / SIGHUP): cuts, outputs and
  /// status written.
  stopped = 4,
  /// Stopped on request with outputs incomplete: fast stop (2nd SIGTERM)
  /// skipped the optional outputs, the solver had no incumbent, or the
  /// stop came before the solve.  Cuts and status are written whenever
  /// the method had any.
  stopped_incomplete = 5,
  /// Forced exit: 3rd SIGTERM / 2nd SIGINT.  Nothing more is saved.
  forced_exit = 6,
  /// Output / I/O failure: a result file (stream, planning.json, cascade
  /// level output) recorded as not written during the solve or the
  /// write-out, on a run that would otherwise exit 0 or 4; also stdout
  /// closed early (e.g. `| head`).
  output_failure = 7,
  /// Reserved: solver failure distinct from non-optimal.
  solver_failure = 8,
};

/// The process exit status of @p code.
[[nodiscard]] constexpr int exit_status(ExitCode code) noexcept
{
  return std::to_underlying(code);
}

/// Integer constants of `ExitCode` for the `int`-returning entry points.
namespace exit_code
{
inline constexpr int success = exit_status(ExitCode::success);
inline constexpr int non_optimal = exit_status(ExitCode::non_optimal);
inline constexpr int usage = exit_status(ExitCode::usage);
inline constexpr int input_error = exit_status(ExitCode::input_error);
inline constexpr int internal_error = exit_status(ExitCode::internal_error);
inline constexpr int stopped = exit_status(ExitCode::stopped);
inline constexpr int stopped_incomplete =
    exit_status(ExitCode::stopped_incomplete);
inline constexpr int forced_exit = exit_status(ExitCode::forced_exit);
inline constexpr int output_failure = exit_status(ExitCode::output_failure);
inline constexpr int solver_failure = exit_status(ExitCode::solver_failure);
}  // namespace exit_code

/// One row of the exit-code table (docs/usage.md "Exit codes").
struct ExitCodeInfo
{
  ExitCode code;
  std::string_view name;
  std::string_view meaning;
};

/// The one table of exit codes, in value order.  `usage` and
/// `input_error` share 2; every NAME is unique, so a name lookup is never
/// ambiguous.
inline constexpr auto exit_code_table = std::to_array<ExitCodeInfo>({
    {
        .code = ExitCode::success,
        .name = "success",
        .meaning = "optimal solution, or an informational command succeeded",
    },
    {
        .code = ExitCode::non_optimal,
        .name = "non_optimal",
        .meaning = "non-optimal solution, or a failed informational command",
    },
    {
        .code = ExitCode::usage,
        .name = "usage",
        .meaning = "command-line usage error",
    },
    {
        .code = ExitCode::input_error,
        .name = "input_error",
        .meaning = "missing or invalid input",
    },
    {
        .code = ExitCode::internal_error,
        .name = "internal_error",
        .meaning = "unexpected exception, solver crash",
    },
    {
        .code = ExitCode::stopped,
        .name = "stopped",
        .meaning = "stopped on request; cuts, outputs and status written",
    },
    {
        .code = ExitCode::stopped_incomplete,
        .name = "stopped_incomplete",
        .meaning = "stopped on request; outputs incomplete",
    },
    {
        .code = ExitCode::forced_exit,
        .name = "forced_exit",
        .meaning = "forced exit (3rd SIGTERM / 2nd SIGINT); nothing saved",
    },
    {
        .code = ExitCode::output_failure,
        .name = "output_failure",
        .meaning = "output / I/O failure (also stdout closed early)",
    },
    {
        .code = ExitCode::solver_failure,
        .name = "solver_failure",
        .meaning = "reserved: solver failure distinct from non-optimal",
    },
});

/// The table row named @p name, if any.
[[nodiscard]] constexpr auto exit_code_info(std::string_view name) noexcept
    -> std::optional<ExitCodeInfo>
{
  for (const auto& row : exit_code_table) {
    if (row.name == name) {
      return row;
    }
  }
  return std::nullopt;
}

/// The final exit status of the binary, given the status @p rc of the
/// run and whether stdout was flushed without error (@p output_ok).  A
/// lost stdout (`gtopt ... | head`) turns only a SUCCESS into
/// `output_failure`: a stopped run, an input or internal error keeps its
/// own, more specific code.
[[nodiscard]] constexpr int final_exit_status(int rc, bool output_ok) noexcept
{
  if (!output_ok && rc == exit_code::success) {
    return exit_code::output_failure;
  }
  return rc;
}

}  // namespace gtopt
