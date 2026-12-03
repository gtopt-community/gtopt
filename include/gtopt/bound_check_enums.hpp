/**
 * @file      bound_check_enums.hpp
 * @brief     Mode of the load-time bound-consistency check
 * @date      2026-11-30
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `sanity_options.bound_check` selects how the bound-consistency check
 * (`check_bound_consistency`, validate_planning.hpp) reports what it
 * finds:
 *
 * - `off`    — no check.
 * - `warn`   — every finding is a warning; the run goes on.
 * - `strict` — DEFAULT.  A bound inversion (pmin > pmax, lmin > lmax,
 *              emin > emax, a must-run unit whose committed floor
 *              exceeds its pmax, ...) is an input error: the LP would be
 *              infeasible by construction, so the run stops before any
 *              LP is built.  Suspicious but feasible data (pmax above
 *              capacity, a commitment that can never start in a block)
 *              stays a warning.
 */

#pragma once

#include <array>
#include <cstdint>
#include <span>

#include <gtopt/basic_types.hpp>
#include <gtopt/enum_option.hpp>

namespace gtopt
{

enum class BoundCheckMode : uint8_t
{
  off = 0,  ///< No bound-consistency check.
  warn = 1,  ///< Inversions are warnings.
  strict = 2,  ///< Inversions are input errors.  DEFAULT.
};

inline constexpr auto bound_check_mode_entries =
    std::to_array<EnumEntry<BoundCheckMode>>({
        {.name = "off", .value = BoundCheckMode::off},
        {.name = "warn", .value = BoundCheckMode::warn},
        {.name = "strict", .value = BoundCheckMode::strict},
    });

[[nodiscard]] constexpr auto enum_entries(BoundCheckMode /*tag*/) noexcept
{
  return std::span {bound_check_mode_entries};
}

// The defaults of `sanity_options.bound_check` / `bound_check_max_lines`
// are `[sanity] bound-check` / `bound-check-max-lines` of the built-in
// defaults file (sanity_options.hpp `default_bound_check_mode`).

}  // namespace gtopt
