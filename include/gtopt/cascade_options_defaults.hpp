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
    defaults_spec::enumeration<DemandLossEstimateMode>("cascade", "demand-loss-estimate", "Losses added to the demand of a level without line losses"),
    defaults_spec::real("cascade", "demand-loss-scale", defaults_range::file_only(defaults_range::non_negative), "p.u.", "Factor on the estimated losses"),
    defaults_spec::enumeration<CutKeyMatchMode>("cascade", "inherit-cuts-key-match", "How the state keys of inherited cuts are matched"),
    defaults_spec::enumeration<CutKeyMismatchMode>("cascade", "inherit-cuts-key-mismatch", "What inherited cuts with a wrong state key do"),
    defaults_spec::enumeration<InheritCutsLbFailedMode>("cascade", "inherit-cuts-lb-failed", "What a level does when the inherited cuts exceed the last lower bound"),
    defaults_spec::real("cascade", "inherit-cuts-lb-tol", defaults_range::any, "p.u.", "Relative tolerance of the lower-bound check of inherited cuts"),
    defaults_spec::real("cascade", "inherit-cuts-max-loss", defaults_range::file_only(defaults_range::unit_interval), "p.u.", "Largest fraction of inherited cuts that may be lost"),
};
// clang-format on

}  // namespace gtopt
