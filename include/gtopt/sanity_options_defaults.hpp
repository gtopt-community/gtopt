/**
 * @file      sanity_options_defaults.hpp
 * @brief     Defaults-file schema of the `[sanity]` option group
 * @date      2026-11-30
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One DefaultSpec per entry of the `[sanity]` section of
 * `share/gtopt/gtopt-defaults.conf`: type, range, enum values, unit and a
 * one-line doc.  The values live in that file only; see
 * builtin_defaults.hpp.  Keep the order of the file.  Only the
 * bound-consistency check is migrated; the other `sanity_options`
 * defaults still live in the code (sanity_options.hpp).
 */

#pragma once

#include <array>

#include <gtopt/bound_check_enums.hpp>
#include <gtopt/defaults_schema.hpp>

namespace gtopt
{

// clang-format off
inline constexpr std::array k_sanity_default_specs {
    defaults_spec::enumeration<BoundCheckMode>("sanity", "bound-check", "Load-time bound-consistency check (off, warn, or strict: an inversion is an input error)"),
    defaults_spec::integer("sanity", "bound-check-max-lines", defaults_range::at_least(1.0), "", "Bound-check offenders listed one per line before the rest is a count"),
};
// clang-format on

}  // namespace gtopt
