/**
 * @file      cascade_options_defaults.hpp
 * @brief     Defaults-file schema of the `[cascade]` option group
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One DefaultSpec per entry of the `[cascade]` section of
 * `share/gtopt/gtopt-defaults.conf`: type, range, enum values, unit and a
 * one-line doc.  The values live in that file only; see
 * builtin_defaults.hpp.  Keep the order of the file.
 */

#pragma once

#include <array>

#include <gtopt/defaults_schema.hpp>
#include <gtopt/sddp_enums.hpp>

namespace gtopt
{

// clang-format off
inline constexpr std::array k_cascade_default_specs {
    defaults_spec::boolean("cascade", "write-level-outputs", "Write the outputs of every cascade level"),
    defaults_spec::boolean("cascade", "reenter-changed-levels", "Restart re-enters a done level whose stopping options changed"),
    defaults_spec::enumeration<ModelOptionsInherit>("cascade", "model-options-inherit", "What a level's model_options merge onto"),
    defaults_spec::integer("cascade", "inherit-optimality-cuts", defaults_range::any, "", "Optimality cuts a level inherits from the previous one (0 = none)"),
    defaults_spec::integer("cascade", "inherit-feasibility-cuts", defaults_range::any, "", "Feasibility cuts a level inherits from the previous one (0 = none)"),
    defaults_spec::enumeration<CutMissingKeyMode>("cascade", "inherit-cuts-missing-key", "Inherited cut with an unresolved state key"),
    defaults_spec::boolean("cascade", "lazy-base-build", "Build the base LP only at the first level that solves the full system"),
};
// clang-format on

}  // namespace gtopt
