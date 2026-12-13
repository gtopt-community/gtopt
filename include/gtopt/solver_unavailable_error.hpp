/**
 * @file      solver_unavailable_error.hpp
 * @brief     Typed "solver unavailable on this host" error for plugins.
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A solver plugin throws `SolverUnavailableError` from its backend
 * constructor when the solver cannot run on this host for a reason that
 * no retry will fix — e.g. cuOpt on a host with no usable NVIDIA GPU.
 * The solver-validation probe (`SolverRegistry`) catches the TYPE (not a
 * substring of the message) and classifies the outcome as the definitive
 * `solver_probe::unavailable`: the solver is removed from the registry
 * without a retry, exactly like a missing license, so `--solver <name>`
 * fails with the plugin's message and auto-selection skips it.
 *
 * The type has default visibility and vague linkage, so a throw from a
 * dlopen'd plugin matches the catch in gtopt (libstdc++ compares the
 * mangled type names across shared objects).
 */

#pragma once

#include <stdexcept>
#include <string>
#include <utility>

#include <gtopt/logging.hpp>

namespace gtopt
{

/// The solver cannot run on this host (missing hardware or driver).
class SolverUnavailableError : public std::runtime_error
{
public:
  using std::runtime_error::runtime_error;
};

/// Log @p msg at error level, then throw it as a `SolverUnavailableError`
/// (the `log_and_throw` convention, with the typed exception).
[[noreturn]] inline void log_and_throw_unavailable(std::string msg)
{
  SPDLOG_ERROR("{}", msg);
  throw SolverUnavailableError(std::move(msg));
}

}  // namespace gtopt
