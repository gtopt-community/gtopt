/**
 * @file      sanity_options_defaults.hpp
 * @brief     Defaults-file schema of `[sanity]` and `[sanity.pampl-limits]`
 * @date      2026-11-30
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One DefaultSpec per entry of the `[sanity]` section of
 * `share/gtopt/gtopt-defaults.conf`: type, range, enum values, unit and a
 * one-line doc.  The values live in that file only; see
 * builtin_defaults.hpp.  Keep the order of the file.
 */

#pragma once

#include <array>

#include <gtopt/bound_check_enums.hpp>
#include <gtopt/defaults_schema.hpp>
#include <gtopt/seepage_check_enums.hpp>

namespace gtopt
{

// clang-format off
inline constexpr std::array k_sanity_default_specs {
    defaults_spec::enumeration<BoundCheckMode>("sanity", "bound-check", "Load-time bound-consistency check (off, warn, or strict: an inversion is an input error)"),
    defaults_spec::integer("sanity", "bound-check-max-lines", defaults_range::at_least(1.0), "", "Bound-check offenders listed one per line before the rest is a count"),
    defaults_spec::boolean("sanity", "enable", "Run the input sanity checks"),
    defaults_spec::real("sanity", "reward-fail-cost-ratio", defaults_range::any, "p.u.", "Warn when a reward exceeds this fraction of the failure cost"),
    defaults_spec::real("sanity", "profile-tolerance", defaults_range::any, "p.u.", "Tolerance of the profile range check"),
    defaults_spec::real("sanity", "line-x-outlier-factor", defaults_range::any, "p.u.", "Warn when a line reactance is this many times away from its class median"),
    defaults_spec::integer("sanity", "line-x-min-class-size", defaults_range::any, "", "Fewest lines of a voltage class for the outlier check"),
    defaults_spec::real("sanity", "line-x-pu-max", defaults_range::any, "p.u.", "Warn above this line reactance"),
    defaults_spec::real("sanity", "line-xr-max", defaults_range::any, "p.u.", "Warn above this X/R ratio of a line"),
    defaults_spec::real("sanity", "transformer-xr-max", defaults_range::any, "p.u.", "Warn above this X/R ratio of a transformer"),
    defaults_spec::integer("sanity", "max-offenders", defaults_range::any, "", "Offenders named in one warning"),
    defaults_spec::enumeration<SeepageCheckMode>("sanity", "seepage-check", "End-of-run check of the seepage against its curve"),
    defaults_spec::real("sanity", "seepage-tolerance", defaults_range::any, "p.u.", "Relative seepage error above which the check reports"),
    defaults_spec::real("sanity", "hydro-factor-tolerance", defaults_range::any, "p.u.", "Relative generation error of volume-dependent turbines above which the run warns"),
    defaults_spec::boolean("sanity", "state-bound-rule-check", "Warn about bound rules driven by a reservoir volume under SDDP"),
    defaults_spec::integer("sanity", "validation-threads", defaults_range::any, "", "Threads of the input validation (0 = physical cores)"),
    defaults_spec::boolean("sanity.pampl-limits", "enable", "Apply the limits of the PAMPL parser"),
    defaults_spec::integer("sanity.pampl-limits", "max-file-bytes", defaults_range::positive, "byte", "Largest PAMPL file"),
    defaults_spec::integer("sanity.pampl-limits", "max-statements", defaults_range::positive, "", "Most statements of one file"),
    defaults_spec::integer("sanity.pampl-limits", "max-expression-tokens", defaults_range::positive, "", "Most tokens of one constraint expression"),
    defaults_spec::integer("sanity.pampl-limits", "max-nesting-depth", defaults_range::between(1.0, 1024.0), "", "Deepest nesting of an expression"),
    defaults_spec::integer("sanity.pampl-limits", "max-identifier-length", defaults_range::positive, "char", "Longest identifier"),
    defaults_spec::integer("sanity.pampl-limits", "max-string-length", defaults_range::positive, "char", "Longest quoted string"),
    defaults_spec::integer("sanity.pampl-limits", "max-expansion-size", defaults_range::between(1.0, 1e7), "", "Most entries an index set may expand to"),
    defaults_spec::real("sanity.pampl-limits", "max-abs-value", defaults_range::positive, "", "Largest absolute numeric value"),
    defaults_spec::boolean("sanity.pampl-limits", "reject-reserved-names", "Reject names that are PAMPL keywords"),
    defaults_spec::boolean("sanity.pampl-limits", "reject-trivial-constraints", "Reject a constraint without variables"),
    defaults_spec::boolean("sanity.pampl-limits", "require-utf8", "Reject input that is not valid UTF-8"),
};
// clang-format on

}  // namespace gtopt
