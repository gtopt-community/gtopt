/**
 * @file      future_cost_defaults.hpp
 * @brief     Defaults-file schema of the `[future-cost]` option group
 * @date      2026-12-25
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One DefaultSpec per entry of the `[future-cost]`
 * section of `share/gtopt/gtopt-defaults.conf`: type, range,
 * accepted values, unit and a one-line doc.  The values live in that file
 * only; see builtin_defaults.hpp.  Keep the order of the file.
 */

#pragma once

#include <array>

#include <gtopt/defaults_schema.hpp>
#include <gtopt/planning_enums.hpp>
#include <gtopt/sddp_enums.hpp>

namespace gtopt
{

// clang-format off
inline constexpr std::array k_future_cost_default_specs {
    defaults_spec::enumeration<BoundaryCutsMode>("future-cost", "mode", "How the terminal cuts are loaded"),
    defaults_spec::enumeration<BoundaryCutSharingMode>("future-cost", "sharing", "Sharing of the terminal cuts between scenes (mode = combined and average use shared)"),
    defaults_spec::integer("future-cost", "iteration-limit", defaults_range::non_negative, "", "Load the cuts of the last N iterations of the file only (0 = all)"),
    defaults_spec::enumeration<BoundaryCutFilter>("future-cost", "cut-filter", "Filter of redundant terminal cuts"),
    defaults_spec::enumeration<MissingCutVarMode>("future-cost", "missing-cut-var-mode", "A cut coefficient of a state this case does not have"),
    defaults_spec::enumeration<BoundaryCutsValuation>("future-cost", "valuation", "Date of the money of the cuts"),
    defaults_spec::boolean("future-cost", "mean-shift", "Subtract the mean of the cut constants to keep them small"),
    defaults_spec::boolean("future-cost", "single-cut-equality", "One terminal cut fixes the future cost instead of bounding it"),
    defaults_spec::boolean("future-cost", "use-user-alpha", "The future cost is a user decision variable"),
    defaults_spec::choice("future-cost", "cut-splice", "auto, off", "Adapt the terminal cuts to this case from their manifest"),
    defaults_spec::choice("future-cost", "cut-missing-state", "drop, fail", "A state of the cut file that this case does not have"),
    defaults_spec::choice("future-cost", "cut-target-discount", "stage, annual", "Present-value factor of the cut splice"),
    defaults_spec::boolean("future-cost", "load-feasibility-cuts", "Load the feasibility cuts of the file too"),
};
// clang-format on

}  // namespace gtopt
