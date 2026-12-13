/**
 * @file      solver_probe_markers.hpp
 * @brief     Fixed texts of the "solver cannot run here" probe outcomes.
 * @date      2026-12-05
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The solver-validation probe (`SolverRegistry`) writes these texts into
 * the load error of a solver it drops; `env_solver_must_fail` and
 * `classify_error_exit_code` match them.  They are gtopt's own wording,
 * never a solver's.  Kept in this tiny header so `gtopt_main.hpp` need not
 * include the registry.
 */

#pragma once

#include <string_view>

namespace gtopt
{

/// Text of the probe outcome "solver cannot run on this host" (e.g. cuOpt
/// with no NVIDIA GPU); every load error of such a solver contains it.
inline constexpr std::string_view k_solver_unavailable_marker =
    "unavailable on this host";

/// Text of the probe outcome "license missing / invalid" (e.g. gurobi with
/// no gurobi.lic); every load error of such a solver contains it.
inline constexpr std::string_view k_solver_license_marker =
    "license unavailable";

}  // namespace gtopt
