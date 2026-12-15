/**
 * @file      spawn.hpp
 * @brief     Run an external program and wait for it (Windows backend)
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * POSIX call sites keep their `posix_spawn` code (check_lp.cpp,
 * lp_debug_writer.cpp); this header is the Windows half:
 * `CreateProcessW` of an absolute program path, never `cmd /c`, with
 * the command line quoted by the rules of the Microsoft C runtime
 * (`CommandLineToArgvW`), so every argument reaches the child verbatim.
 * The child is put in a Job object with `KILL_ON_JOB_CLOSE`, so it dies
 * with gtopt, and inherits only the handles named for it.
 *
 * `windows_quote_arg` / `windows_command_line` are pure functions,
 * compiled and unit-tested on every platform.
 */

#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/platform/platform.hpp>

namespace gtopt::platform
{

/// @p arg quoted for a Windows command line: unchanged when it needs no
/// quotes, else wrapped in `"` with backslashes doubled before a quote
/// or the closing quote (MSVC CRT / `CommandLineToArgvW` rules).
[[nodiscard]] std::string windows_quote_arg(std::string_view arg);

/// The command line of @p argv (argv[0] included), each argument
/// quoted with `windows_quote_arg` and separated by one space.
[[nodiscard]] std::string windows_command_line(
    const std::vector<std::string>& argv);

/// What the child's stdin/stdout/stderr are bound to.
enum class SpawnStdio : unsigned char
{
  inherit,  ///< the parent's standard handles
  null,  ///< the null device (NUL) for all three
  capture,  ///< stdin NUL, stdout+stderr captured into `output`
};

struct SpawnOutcome
{
  bool started {false};  ///< the process was created
  int exit_code {-1};  ///< its exit code (valid when started)
  std::string output;  ///< captured stdout+stderr (SpawnStdio::capture)
  std::string error;  ///< why it could not be started
};

#if GTOPT_PLATFORM_WINDOWS
/// Run @p program (absolute path) with arguments @p args (argv[1..];
/// argv[0] is @p program) and wait for it, with no timeout.  At most
/// @p max_output bytes of output are kept (a note marks the cut).
[[nodiscard]] SpawnOutcome spawn_and_wait(const std::filesystem::path& program,
                                          const std::vector<std::string>& args,
                                          SpawnStdio stdio,
                                          std::size_t max_output = 1U
                                              << 20U) noexcept;
#endif

}  // namespace gtopt::platform
