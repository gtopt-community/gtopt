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
  /// per-stage floor and no stage-dependent coefficients.  The default
  /// until 2026-12-06; still available explicitly.
  max_of_lines = 1,
  /// Convex hull of the curve's graph over the stage's efin range:
  /// `q >= ` its lower lines and `q <= ` its upper lines
  /// (`reservoir_seepage_hull.hpp`).  The tightest LP form of any curve,
  /// convex (= `max_of_lines`), concave (`chord <= q <= curve`) or mixed;
  /// exact for a linear curve.  The seepage can leave the curve by at
  /// most the hull's gaps (logged at build).  Fixed rows: SDDP-valid.
  /// DEFAULT (owner decision 2026-12-06).
  convex_hull = 2,
  /// `q = curve(efin)` exactly: the convex-hull rows plus one binary per
  /// piece of the curve selecting the piece efin lies on (big-M rows
  /// from the curve's own range).  A MIP: `method = monolithic` only;
  /// a continuous (relaxed) phase falls back to the convex hull.
  exact_mip = 3,
  /// `segment_at_start` where the start-of-stage volume is known when
  /// the rows are written or updated (the first stage of each phase:
  /// the case `eini`, or the previous phase's solved `efin` through
  /// `update_lp`), `convex_hull` on the later stages of a phase, whose
  /// start volume is a column of the same LP.  Plain `segment_at_start`
  /// selects those stages' segment from the case `eini` too, which in a
  /// one-phase monolithic run freezes one segment for the whole horizon.
  segment_at_start_hull = 4,
};

inline constexpr auto seepage_mode_entries =
    std::to_array<EnumEntry<SeepageMode>>({
        {.name = "segment_at_start", .value = SeepageMode::segment_at_start},
        {.name = "max_of_lines", .value = SeepageMode::max_of_lines},
        {.name = "convex_hull", .value = SeepageMode::convex_hull},
        {.name = "exact_mip", .value = SeepageMode::exact_mip},
        {.name = "segment_at_start_hull",
         .value = SeepageMode::segment_at_start_hull},
    });

[[nodiscard]] constexpr auto enum_entries(SeepageMode /*tag*/) noexcept
{
  return std::span {seepage_mode_entries};
}

/// True for the modes whose rows do not depend on the trial state
/// (every mode but `segment_at_start` / `segment_at_start_hull`):
/// `update_lp` is a no-op.
[[nodiscard]] constexpr bool seepage_mode_uses_curve_at_efin(
    SeepageMode mode) noexcept
{
  return mode != SeepageMode::segment_at_start
      && mode != SeepageMode::segment_at_start_hull;
}

// The default of `seepage_mode` (convex_hull) is the `[model]
// seepage-mode` entry of the built-in defaults file
// (`PlanningOptionsLP::default_seepage_mode`).

/// THE single default of `sanity_options.seepage_check`.
inline constexpr auto default_seepage_check_mode = SeepageCheckMode::warn;

/// THE single default of `sanity_options.seepage_tolerance`: the slack
/// used for volume comparisons [hm³] and for the continuity of the
/// piecewise line at its break-points [m³/s].
inline constexpr Real default_seepage_tolerance = 1e-3;

}  // namespace gtopt
