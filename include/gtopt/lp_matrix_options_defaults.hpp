/**
 * @file      lp_matrix_options_defaults.hpp
 * @brief     Defaults-file schema of the `[lp-matrix]` and
 * `[lp-matrix.validation]` option group
 * @date      2026-12-25
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One DefaultSpec per entry of the `[lp-matrix]` and `[lp-matrix.validation]`
 * sections of `share/gtopt/gtopt-defaults.conf`: type, range,
 * accepted values, unit and a one-line doc.  The values live in that file
 * only; see builtin_defaults.hpp.  Keep the order of the file.
 */

#pragma once

#include <array>

#include <gtopt/defaults_schema.hpp>
#include <gtopt/lp_matrix_enums.hpp>

namespace gtopt
{

// clang-format off
inline constexpr std::array k_lp_matrix_default_specs {
    defaults_spec::real("lp-matrix", "lp-coeff-ratio-threshold", defaults_range::positive, "p.u.", "Ratio of the largest to the smallest coefficient above which a report is printed"),
    defaults_spec::enumeration<FastSqrtMethod>("lp-matrix", "fast-sqrt-method", "Square root used by the Ruiz equilibration"),
    defaults_spec::integer("lp-matrix", "ruiz-max-iterations", defaults_range::non_negative, "", "Most Ruiz equilibration rounds"),
    defaults_spec::real("lp-matrix", "ruiz-tolerance", defaults_range::non_negative, "p.u.", "Deviation from 1 at which the Ruiz equilibration stops"),
    defaults_spec::boolean("lp-matrix", "pin-logic-rows", "Keep the commitment-logic rows out of the equilibration"),
    defaults_spec::boolean("lp-matrix", "drop-tiny-cut-coeffs", "Drop cut coefficients below the validation threshold and relax the row"),
    defaults_spec::real("lp-matrix", "cut-coeff-raw-rel-eps", defaults_range::non_negative, "p.u.", "Drop scaled cut coefficients below this fraction of the largest one (0 = off)"),
    defaults_spec::real("lp-matrix", "water-dual-target", defaults_range::any, "", "Target size of the scaled water-balance duals (0 or less = off)"),
    defaults_spec::real("lp-matrix", "water-dual-clamp", defaults_range::at_least(1.0), "p.u.", "Largest row factor of water_dual_target"),
    defaults_spec::boolean("lp-matrix", "kvl-row-scale", "Scale the voltage-law rows after the equilibration (experimental)"),
    defaults_spec::real("lp-matrix", "kvl-row-clamp", defaults_range::at_least(1.0), "p.u.", "Largest row factor of kvl_row_scale"),
    defaults_spec::boolean("lp-matrix", "compute-stats", "Compute the coefficient statistics of each LP"),
    defaults_spec::boolean("lp-matrix", "label-meta-without-names", "Keep the label data of the LP when names are off"),
    defaults_spec::boolean("lp-matrix", "share-label-meta", "Share the label data between a cell and its snapshot"),
    defaults_spec::boolean("lp-matrix", "deferred-label-check", "Check duplicate labels once per LP instead of at each insertion"),
    defaults_spec::boolean("lp-matrix", "drop-element-collections", "Drop the element objects after the build under SDDP"),
    defaults_spec::integer("lp-matrix", "output-plan-max-cells", defaults_range::non_negative, "", "Most cells for output_plan = capture (0 = no limit)"),
    defaults_spec::enumeration<ResidentStorage>("lp-matrix", "output-plan-storage", "Where a captured output plan waits"),
    defaults_spec::boolean("lp-matrix", "aperture-resident-collections", "Keep the element types that an aperture updates"),
    defaults_spec::boolean("lp-matrix.validation", "enable", "Check the coefficients of every LP"),
    defaults_spec::real("lp-matrix.validation", "coeff-warn-max", defaults_range::any, "", "Warn above this absolute coefficient"),
    defaults_spec::real("lp-matrix.validation", "coeff-warn-min", defaults_range::any, "", "Warn below this absolute coefficient"),
    defaults_spec::real("lp-matrix.validation", "bound-warn-max", defaults_range::any, "", "Warn above this finite absolute bound"),
    defaults_spec::real("lp-matrix.validation", "rhs-warn-max", defaults_range::any, "", "Warn above this finite absolute right-hand side"),
    defaults_spec::real("lp-matrix.validation", "obj-warn-max", defaults_range::any, "", "Warn above this absolute objective coefficient"),
    defaults_spec::integer("lp-matrix.validation", "max-warnings-per-kind", defaults_range::non_negative, "", "Warnings of one kind before the rest is only counted"),
    defaults_spec::boolean("lp-matrix.validation", "non-finite-fatal", "Refuse to solve an LP with a NaN or infinite entry"),
    defaults_spec::boolean("lp-matrix.validation", "aggregate-warnings", "One summary line per kind of finding"),
    defaults_spec::boolean("lp-matrix.validation", "warn-structural-free", "Also report columns that are free by design"),
};
// clang-format on

}  // namespace gtopt
