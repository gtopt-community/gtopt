/**
 * @file      lp_matrix_enums.hpp
 * @brief     Named enum types for LP matrix options
 * @date      2026-03-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Defines all enum types used by LpMatrixOptions.  Extracted from
 * lp_matrix_options.hpp so that the struct definition stays focused on
 * the option fields.
 */

#pragma once

#include <array>
#include <cstdint>
#include <span>

#include <gtopt/enum_option.hpp>

namespace gtopt
{

// --- LpNamesLevel -----------------------------------------------------------

/**
 * @brief LP variable/constraint naming level for matrix assembly.
 *
 * Controls whether naming information is generated during LP construction.
 * When enabled (`all`), column and row names, name-to-index maps, and
 * duplicate-name error checking are all active.  State variable I/O uses
 * the StateVariable map (ColIndex-based) directly and does not need
 * column name strings.
 *
 * - `none`: No names generated (default, lowest memory).
 * - `all`:  All column + row names + name-to-index maps; duplicates throw.
 */
enum class LpNamesLevel : int8_t
{
  none = 0,  ///< No names generated (lowest memory, default)
  all = 1,  ///< All column + row names + name maps; duplicates throw
};

// --- LpLabelStyle -----------------------------------------------------------

/**
 * @brief Render style of LP column / row labels (issue #508).
 *
 * Only matters when labels are rendered (`write_lp`, `lp_debug`, or
 * `LpNamesLevel::all`); a run that renders none pays nothing.
 *
 * - `compact`  : element UID in the id segment, e.g.
 *                `line_overloadp_307_1_1_111` (default; the pre-#508
 *                labels, byte-identical).
 * - `extended` : the ASCII-fied element name in the id segment, e.g.
 *                `line_overloadp_Jadresic220_II___MonteMina220_1_1_111`;
 *                a column / row whose element has no registered name
 *                keeps the compact form.
 *
 * Design: the LP extended-labels design note.
 */
enum class LpLabelStyle : uint8_t
{
  compact = 0,  ///< UID in the id segment (default)
  extended = 1,  ///< ASCII-fied element name in the id segment
};

inline constexpr auto lp_label_style_entries =
    std::to_array<EnumEntry<LpLabelStyle>>({
        {.name = "compact", .value = LpLabelStyle::compact},
        {.name = "extended", .value = LpLabelStyle::extended},
    });

[[nodiscard]] constexpr auto enum_entries(LpLabelStyle /*tag*/) noexcept
{
  return std::span {lp_label_style_entries};
}

// --- LpEquilibrationMethod --------------------------------------------------

/**
 * @brief LP matrix equilibration method for numerical conditioning.
 *
 * Controls how the constraint matrix is scaled before being sent to the
 * LP solver.  Better-conditioned matrices produce more accurate solutions
 * and reduce solver iterations.
 *
 * - `none`:    No equilibration (default).
 * - `row_max`: Per-row max-abs normalization.  Each row is divided by its
 *              largest |coefficient| so that every row's infinity-norm
 *              becomes 1.0.
 * - `ruiz`:    Ruiz geometric-mean iterative scaling.  Alternately
 *              normalizes rows and columns by sqrt(infinity-norm) until
 *              convergence.  Produces a better-conditioned matrix than
 *              single-pass row_max, especially for problems with
 *              heterogeneous variable scales.
 *              Ref: Ruiz, D. (2001) "A scaling algorithm to equilibrate
 *              both rows and columns norms in matrices".
 */
enum class LpEquilibrationMethod : uint8_t
{
  none = 0,  ///< No equilibration (default)
  row_max = 1,  ///< Per-row max-abs normalization
  ruiz = 2,  ///< Ruiz geometric-mean iterative scaling
};

inline constexpr auto lp_equilibration_method_entries =
    std::to_array<EnumEntry<LpEquilibrationMethod>>({
        {.name = "none", .value = LpEquilibrationMethod::none},
        {.name = "row_max", .value = LpEquilibrationMethod::row_max},
        {.name = "ruiz", .value = LpEquilibrationMethod::ruiz},
    });

[[nodiscard]] constexpr auto enum_entries(
    LpEquilibrationMethod /*tag*/) noexcept
{
  return std::span {lp_equilibration_method_entries};
}

// --- FastSqrtMethod ---------------------------------------------------------

/**
 * @brief Fast approximate sqrt method for Ruiz equilibration.
 *
 * Controls which sqrt implementation is used inside the Ruiz scaling
 * loop.  Since Ruiz is iterative and self-correcting, an approximate
 * sqrt only affects convergence speed, not final accuracy.
 *
 * - `ieee_halve`:  IEEE 754 exponent halving (~2-3% accuracy, ~1 cycle).
 * - `newton1`:     ieee_halve + one Newton-Raphson step (~0.1% accuracy).
 * - `std_sqrt`:    Standard library std::sqrt (exact, ~10-20 cycles).
 */
enum class FastSqrtMethod : uint8_t
{
  ieee_halve = 0,  ///< IEEE 754 exponent halving (default)
  newton1 = 1,  ///< ieee_halve + one Newton-Raphson refinement
  std_sqrt = 2,  ///< Standard library std::sqrt
};

inline constexpr auto fast_sqrt_method_entries =
    std::to_array<EnumEntry<FastSqrtMethod>>({
        {.name = "ieee_halve", .value = FastSqrtMethod::ieee_halve},
        {.name = "newton1", .value = FastSqrtMethod::newton1},
        {.name = "std_sqrt", .value = FastSqrtMethod::std_sqrt},
    });

[[nodiscard]] constexpr auto enum_entries(FastSqrtMethod /*tag*/) noexcept
{
  return std::span {fast_sqrt_method_entries};
}

// --- OutputPlanMode ---------------------------------------------------------

/**
 * @brief How `SystemLP::write_out` gets the element output streams of a
 *        cell whose element collections were dropped after the build
 *        (SDDP / cascade, `low_memory = compress` or
 *        `drop_element_collections`).
 */
enum class OutputPlanMode : uint8_t
{
  /// Rebuild the dropped collections with a throw-away flatten at
  /// write-out (the original behaviour; selectable).
  rebuild = 0,
  /// Record a compact per-cell output plan right after the first build
  /// (stream keys, element uids, grid slots, LP column / row indices,
  /// factor family) and replay it against the solved LP at write-out.
  /// Element types whose output reads solution values are kept resident
  /// instead of dropped; anything the plan cannot express falls back to
  /// `rebuild` for that cell.  The default.
  capture = 1,
};

inline constexpr auto output_plan_mode_entries =
    std::to_array<EnumEntry<OutputPlanMode>>({
        {.name = "rebuild", .value = OutputPlanMode::rebuild},
        {.name = "capture", .value = OutputPlanMode::capture},
    });

[[nodiscard]] constexpr auto enum_entries(OutputPlanMode /*tag*/) noexcept
{
  return std::span {output_plan_mode_entries};
}

// --- ResidentStorage --------------------------------------------------------

/**
 * @brief Where per-cell state kept between the LP build and its later use
 *        is held (`lp_matrix_options.output_plan_storage`: the captured
 *        output plan; `aperture_resident_storage`: the aperture state of
 *        the aperture-resident element types).
 */
enum class ResidentStorage : uint8_t
{
  /// Resident in RAM as before (the output plan's entry arrays compressed
  /// only under `low_memory = compress`).
  memory = 0,
  /// Packed per cell with the low_memory snapshot codec (`memory_codec`)
  /// and its XXH3-64 checksum (`memory_checksum`), in RAM.
  compressed = 1,
  /// Packed as `compressed`, then written to the run's spill directory
  /// (`SpillStore`) and read back on demand; files removed at the end.
  disk = 2,
};

inline constexpr auto resident_storage_entries =
    std::to_array<EnumEntry<ResidentStorage>>({
        {.name = "memory", .value = ResidentStorage::memory},
        {.name = "compressed", .value = ResidentStorage::compressed},
        {.name = "disk", .value = ResidentStorage::disk},
    });

[[nodiscard]] constexpr auto enum_entries(ResidentStorage /*tag*/) noexcept
{
  return std::span {resident_storage_entries};
}

}  // namespace gtopt
