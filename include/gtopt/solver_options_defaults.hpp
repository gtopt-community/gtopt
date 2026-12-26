/**
 * @file      solver_options_defaults.hpp
 * @brief     Defaults-file schema of the `[solver]` option group
 * @date      2026-12-25
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One DefaultSpec per entry of the `[solver]`
 * section of `share/gtopt/gtopt-defaults.conf`: type, range,
 * accepted values, unit and a one-line doc.  The values live in that file
 * only; see builtin_defaults.hpp.  Keep the order of the file.
 */

#pragma once

#include <array>

#include <gtopt/defaults_schema.hpp>
#include <gtopt/solver_enums.hpp>

namespace gtopt
{

// clang-format off
inline constexpr std::array k_solver_default_specs {
    defaults_spec::enumeration<SolverLogMode>("solver", "log-mode", "Solver log files"),
    defaults_spec::enumeration<SolverScaling>("solver", "scaling", "Scaling done by the solver"),
    defaults_spec::boolean("solver", "mip-polish", "Solve the LP with the integers fixed after a MIP"),
    defaults_spec::enumeration<BarrierSolver>("solver", "barrier-solver", "Interior-point code of HiGHS"),
    defaults_spec::enumeration<HipoEngine>("solver", "hipo-engine", "Engine of the HiPO solver"),
    defaults_spec::enumeration<MipRootDiving>("solver", "mip-root-diving", "Root diving of the HiGHS MIP solver"),
    defaults_spec::enumeration<BasisLu>("solver", "basis-lu", "Basis factorisation of the HiGHS simplex"),
    defaults_spec::boolean("solver", "cold-solve-without-basis", "HiGHS: a warm request without a basis runs the chosen cold algorithm"),
    defaults_spec::boolean("solver", "deterministic-parallel", "Ask for deterministic parallel algorithms"),
    defaults_spec::boolean("solver", "accept-optimal-infeas", "CPLEX: accept an optimal status with unscaled infeasibilities"),
    defaults_spec::boolean("solver", "reset-native-params", "Reset the solver parameters to their defaults before each solve"),
    defaults_spec::boolean("solver", "mip-speed-profile", "HiGHS-dse: apply the fast MIP parameter profile"),
};
// clang-format on

}  // namespace gtopt
