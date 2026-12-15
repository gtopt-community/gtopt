/**
 * @file      signals.hpp
 * @brief     Signal numbers of the signal manager on every platform
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * POSIX: `<csignal>` as is.
 *
 * Windows: the C runtime defines only SIGINT, SIGILL, SIGFPE, SIGSEGV,
 * SIGTERM, SIGBREAK and SIGABRT.  The signal manager keeps its POSIX
 * vocabulary (`decide_signal_action`, `signal_name`, the log lines), so
 * the other names it uses are defined here as *virtual* signals with
 * their Linux numbers.  The operating system never raises them; the
 * Windows backend of the manager delivers them from its own sources:
 *
 * | Source                                     | Virtual signal |
 * |--------------------------------------------|----------------|
 * | Ctrl-C (CTRL_C_EVENT)                      | SIGINT         |
 * | Ctrl-Break, console close, logoff, shutdown | SIGTERM        |
 * | event `Local\gtopt-stop-<pid>`             | SIGTERM        |
 * | event `Local\gtopt-checkpoint-<pid>`       | SIGUSR1        |
 * | event `Local\gtopt-status-<pid>`           | SIGUSR2        |
 *
 * None of them is ever passed to the C runtime's `signal` / `raise`
 * (the UCRT treats an unknown number as an invalid parameter).
 */

#pragma once

#include <csignal>

#include <gtopt/platform/platform.hpp>

#if GTOPT_PLATFORM_WINDOWS
// Linux numbers; none collides with the UCRT ones (2, 4, 8, 11, 15, 21,
// 22).
#  ifndef SIGHUP
#    define SIGHUP 1
#  endif
#  ifndef SIGBUS
#    define SIGBUS 7
#  endif
#  ifndef SIGUSR1
#    define SIGUSR1 10
#  endif
#  ifndef SIGUSR2
#    define SIGUSR2 12
#  endif
#  ifndef SIGPIPE
#    define SIGPIPE 13
#  endif
#  ifndef SIGALRM
#    define SIGALRM 14
#  endif
#  ifndef SIGCONT
#    define SIGCONT 18
#  endif
#  ifndef SIGSTOP
#    define SIGSTOP 19
#  endif
#  ifndef SIGTSTP
#    define SIGTSTP 20
#  endif
#  ifndef SIGXFSZ
#    define SIGXFSZ 25
#  endif
#  ifndef SIGKILL
#    define SIGKILL 9
#  endif
#endif

namespace gtopt::platform
{

/// Whether @p sig is a signal the C runtime itself knows (always true on
/// POSIX; on Windows only the UCRT ones, not the virtual ones above).
[[nodiscard]] constexpr bool is_native_signal(int sig) noexcept
{
#if GTOPT_PLATFORM_WINDOWS
  return sig == SIGINT || sig == SIGILL || sig == SIGFPE || sig == SIGSEGV
      || sig == SIGTERM || sig == SIGBREAK || sig == SIGABRT;
#else
  return sig > 0;
#endif
}

}  // namespace gtopt::platform
