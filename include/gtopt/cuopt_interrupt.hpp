/**
 * @file      cuopt_interrupt.hpp
 * @brief     cuOpt solve interrupt: register the host's stop word with
 *            `cuOptSetInterruptFlag` when the loaded libcuopt has it
 * @date      2026-12-23
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * gtopt's signal manager raises `word[0]` of its interrupt words when the
 * user asks a monolithic solve to stop (`plugin_interrupt_requested()`).
 * Upstream cuOpt has no interrupt in its C API, so a cuOpt solve always
 * ran to its end.  The gtopt cuOpt fork (`fix/barrier-interrupt`) adds
 * `cuOptSetInterruptFlag(settings, const int* flag)`: barrier, crossover,
 * the simplex methods and PDLP poll the caller's int and return
 * `CUOPT_TERMINATION_STATUS_INTERRUPTED` (12) once it is non-zero.
 *
 * The symbol is looked up at run time (`dlsym`), never linked: a libcuopt
 * without it keeps today's behaviour (the solve finishes, the stop takes
 * effect after it).  The host word is process-wide and outlives every
 * solve, as the flag must.  An interrupted solve is not abandoned: the
 * fallback chain must not retry a solve the user stopped.
 *
 * Header-only and free of cuOpt headers, so the gate is unit-tested on any
 * host.
 */

#pragma once

namespace gtopt
{

/// `CUOPT_TERMINATION_STATUS_INTERRUPTED` of the cuOpt fork (constants.h of
/// a libcuopt that exports `cuOptSetInterruptFlag`).
inline constexpr int k_cuopt_termination_interrupted = 12;

/// Name of the optional C-API symbol.
inline constexpr const char* k_cuopt_set_interrupt_flag_symbol =
    "cuOptSetInterruptFlag";

/// `cuopt_int_t cuOptSetInterruptFlag(cuOptSolverSettings, const int*)`
/// (`cuopt_int_t` is a 32-bit int, `cuOptSolverSettings` a `void*`).
using cuopt_set_interrupt_flag_fn = int (*)(void* settings, const int* flag);

/// Whether a solve registers the host word: the loaded libcuopt exports
/// the setter, the host passed its interrupt words, and the solve is
/// interruptible (`plugin_interrupt_armed()`).
[[nodiscard]] constexpr bool cuopt_interrupt_applies(
    cuopt_set_interrupt_flag_fn setter,
    const int* host_word,
    bool armed) noexcept
{
  return setter != nullptr && host_word != nullptr && armed;
}

/// Register @p host_word (the host's `word[0]`) on @p settings when
/// `cuopt_interrupt_applies`.  Returns true when it was registered and the
/// setter returned success (0).
[[nodiscard]] inline bool cuopt_register_interrupt(
    cuopt_set_interrupt_flag_fn setter,
    void* settings,
    const int* host_word,
    bool armed) noexcept
{
  if (!cuopt_interrupt_applies(setter, host_word, armed)) {
    return false;
  }
  return setter(settings, host_word) == 0;
}

}  // namespace gtopt
