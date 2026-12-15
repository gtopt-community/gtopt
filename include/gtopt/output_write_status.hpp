/**
 * @file      output_write_status.hpp
 * @brief     Process-wide record of whole-file output writes that failed
 * @date      2026-12-04
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The sidecar files of a run (`planning.json`, `gtopt_state.json`,
 * `README.md`) are written with `write_file_atomic()`, so a full disk
 * never leaves a truncated file.  Their failure does not stop the solve
 * (the solution tables matter more), but it must not be invisible either
 *: every writer returns its error as a value and the
 * caller records it here.  The run result / exit-code table reads
 * `output_write_failure_count()`; nothing here changes the exit code.
 */

#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace gtopt
{

/// Record that writing @p what failed with @p error (also logged at error
/// level).  Thread-safe; never throws.
void record_output_write_failure(std::string_view what,
                                 std::string_view error) noexcept;

/// Number of output writes recorded as failed since start (or the last
/// reset).
[[nodiscard]] std::size_t output_write_failure_count() noexcept;

/// `"<what>: <error>"` of every recorded failure, in order.
[[nodiscard]] std::vector<std::string> output_write_failures();

/// Record a result file left under its hidden staging name `.<name>.tmp`
/// because it holds only part of its phases (a fast stop during the
/// write-out). Not a failure: the run is already "stopped".
/// Thread-safe; never throws.
void record_partial_output(std::string_view path) noexcept;

/// Every path recorded by `record_partial_output`, in order.
[[nodiscard]] std::vector<std::string> partial_outputs();

/// Forget the recorded failures and partial outputs (tests; a new run in
/// the same process).
void reset_output_write_failures() noexcept;

}  // namespace gtopt
