/**
 * @file      sddp_iteration_detail.hpp
 * @brief     Log helpers shared by the synchronous and asynchronous SDDP
 *            iteration loops (internal to sddp_iteration*.cpp)
 * @date      2026-12-18
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Not part of the public API: only sddp_iteration.cpp (definitions,
 * `SDDPMethod::solve`) and sddp_iteration_async.cpp
 * (`SDDPMethod::solve_async`) include it.
 */

#pragma once

#include <string>
#include <string_view>
#include <vector>

#include <gtopt/sddp_aperture_drops.hpp>
#include <gtopt/sddp_convergence_check.hpp>
#include <gtopt/sddp_types.hpp>

namespace gtopt::sddp_iteration_detail
{

/// Suffix for the stop-reason lines when the last backward pass dropped
/// apertures (empty when nothing was dropped or @p last is null).
[[nodiscard]] auto aperture_drop_stop_note(const SDDPIterationResult* last)
    -> std::string;

/// One line when a convergence stop went through with infeasible aperture
/// solves (`aperture_drop_tolerance` or `stationary_stop_with_fcuts`).
void log_aperture_accept(std::string_view who,
                         IterationIndex iteration_index,
                         const ConvergenceCheck& check,
                         const SDDPIterationResult& ir,
                         double tolerance);

/// `aperture_drop_weighting = renormalise` installed renormalised
/// (possibly invalid) expected cuts: clears every `converged` flag of
/// @p results; true when one was set.
[[nodiscard]] bool demote_renormalised_convergence(
    const ApertureSummary& summary,
    std::vector<SDDPIterationResult>& results,
    std::string_view who);

}  // namespace gtopt::sddp_iteration_detail
