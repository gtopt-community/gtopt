/**
 * @file      simulation_defaults.hpp
 * @brief     Defaults-file schema of the `[simulation]` option group
 * @date      2026-12-25
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One DefaultSpec per entry of the `[simulation]`
 * section of `share/gtopt/gtopt-defaults.conf`: type, range,
 * accepted values, unit and a one-line doc.  The values live in that file
 * only; see builtin_defaults.hpp.  Keep the order of the file.
 */

#pragma once

#include <array>

#include <gtopt/defaults_schema.hpp>
#include <gtopt/planning_enums.hpp>

namespace gtopt
{

// clang-format off
inline constexpr std::array k_simulation_default_specs {
    defaults_spec::enumeration<KappaWarningMode>("simulation", "kappa-warning", "What a condition number above the threshold does"),
    defaults_spec::real("simulation", "kappa-threshold", defaults_range::positive, "p.u.", "LP condition number above which kappa_warning acts"),
};
// clang-format on

}  // namespace gtopt
