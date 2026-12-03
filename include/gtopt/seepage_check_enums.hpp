/**
 * @file      seepage_check_enums.hpp
 * @brief     Mode of the reservoir seepage-line check
 * @date      2026-11-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `sanity_options.seepage_check` selects how the seepage-line check
 * (`reservoir_seepage_check.hpp`) reports what it finds:
 *
 * - `off`    — no check (the earlier behaviour).
 * - `warn`   — DEFAULT.  Hidden vmin / vmax, negative slopes and
 *              ill-formed segments are warnings; a line that leaves no
 *              feasible volume in [emin, emax] is an input error.
 * - `strict` — every finding is an input error.
 */

#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string_view>

#include <gtopt/basic_types.hpp>
#include <gtopt/enum_option.hpp>

namespace gtopt
{

enum class SeepageCheckMode : uint8_t
{
  off = 0,  ///< No seepage-line check.
  warn = 1,  ///< Findings are warnings; an empty band is an error. DEFAULT.
  strict = 2,  ///< Every finding is an error.
};

inline constexpr auto seepage_check_mode_entries =
    std::to_array<EnumEntry<SeepageCheckMode>>({
        {.name = "off", .value = SeepageCheckMode::off},
        {.name = "warn", .value = SeepageCheckMode::warn},
        {.name = "strict", .value = SeepageCheckMode::strict},
    });

[[nodiscard]] constexpr auto enum_entries(SeepageCheckMode /*tag*/) noexcept
{
  return std::span {seepage_check_mode_entries};
}

/// Seepage-row formulation of a piecewise `ReservoirSeepage`
/// (`model_options.seepage_mode`).
enum class SeepageMode : uint8_t
{
  /// PLP form: one equality row `q = c_k + s_k · efin` per block, with
  /// the segment `k` selected at the start-of-stage volume and frozen
  /// for the stage (`update_lp` re-selects it).  `q >= fmin` turns a
  /// negative `c_k` into a per-stage floor `efin >= -c_k / s_k`.
  segment_at_start = 0,
  /// Curve evaluated at `efin`: one row `q >= c_k + s_k · efin` per
  /// segment and block (plus the column bound `q >= fmin`).  Exact for
  /// a convex curve while the seepage has a cost (water value); no
  /// per-stage floor and no stage-dependent coefficients.  DEFAULT.
  max_of_lines = 1,
};

inline constexpr auto seepage_mode_entries =
    std::to_array<EnumEntry<SeepageMode>>({
        {.name = "segment_at_start", .value = SeepageMode::segment_at_start},
        {.name = "max_of_lines", .value = SeepageMode::max_of_lines},
    });

[[nodiscard]] constexpr auto enum_entries(SeepageMode /*tag*/) noexcept
{
  return std::span {seepage_mode_entries};
}

// The default of `seepage_mode` (max_of_lines) is the `[model]
// seepage-mode` entry of the built-in defaults file
// (`PlanningOptionsLP::default_seepage_mode`).

/// THE single default of `sanity_options.seepage_check`.
inline constexpr auto default_seepage_check_mode = SeepageCheckMode::warn;

/// THE single default of `sanity_options.seepage_tolerance`: the slack
/// used for volume comparisons [hm³] and for the continuity of the
/// piecewise line at its break-points [m³/s].
inline constexpr Real default_seepage_tolerance = 1e-3;

}  // namespace gtopt
