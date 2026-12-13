/**
 * @file      signal_handling.hpp
 * @brief     `SignalHandling` option enum (graceful | os), planning-free
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Standalone home of `SignalHandling` so that `signal_manager.hpp` (and
 * any other program built on gtopt's process infrastructure) needs no
 * planning header.  `planning_enums.hpp` includes this header, so every
 * existing user keeps seeing the enum under the same name; the names
 * `graceful` / `os` (JSON, CLI, options catalog) are unchanged.
 */

#pragma once

#include <array>
#include <cstdint>
#include <span>

#include <gtopt/enum_option.hpp>

namespace gtopt
{

// --- SignalHandling ----------------------------------------------------------

/**
 * @brief How the standalone `gtopt` binary reacts to process signals.
 *
 * - `graceful` (default): a central signal manager turns SIGTERM / SIGINT /
 *   SIGHUP into a cooperative "save and stop" (PLP `userstop`), SIGUSR1
 *   into a checkpoint, SIGUSR2 into a status line, keeps Ctrl-Z working
 *   and ignores SIGPIPE.  See docs/usage.md "Signals and graceful stop".
 * - `os`: the operating-system defaults (SIGTERM / SIGINT kill the
 *   process at once, losing the cuts of the current run).  Given on the
 *   command line (`--signal-handling os`) or in `$GTOPT_SIGNAL_HANDLING`
 *   no manager is started at all; given in the planning JSON or `--set`
 *   (read after the threads exist) each signal is re-raised with its
 *   default action.
 */
enum class SignalHandling : uint8_t
{
  graceful = 0,  ///< central signal manager (default)
  os = 1,  ///< operating-system default dispositions
};

inline constexpr auto signal_handling_entries =
    std::to_array<EnumEntry<SignalHandling>>({
        {.name = "graceful", .value = SignalHandling::graceful},
        {.name = "os", .value = SignalHandling::os},
    });

[[nodiscard]] constexpr auto enum_entries(SignalHandling /*tag*/) noexcept
{
  return std::span {signal_handling_entries};
}

}  // namespace gtopt
