// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      option_class.hpp
 * @brief     Option classes (model / numerical / cosmetic / security) used by
 *            the run-configuration signatures of the manifest (#1103)
 * @date      2026-12-15
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Every `PlanningOptions` JSON path belongs to one class:
 *
 * - `model`: changes the mathematical problem (method, `model_options`,
 *   `simulation`-level discount rate, `cascade_options`, `input_options`
 *   null/missing-cell policies, ...).
 * - `numerical`: leaves the mathematical problem unchanged but can change
 *   the solver's trajectory or answer (`solver_options`, `sddp_options`
 *   algorithm / tolerances, `lp_matrix_options` coefficients / scaling,
 *   scaling factors).
 * - `cosmetic`: output layout / compression / rounding, logs, LP debug
 *   dumps, pools and I/O threads, memory storage, sanity checks.
 * - `security`: integrity / sealing / API authentication settings.
 *
 * The run manifest hashes the canonical (RFC 8785) `PlanningOptions` JSON
 * into three signatures:
 * - `model_signature`: `model` options only;
 * - `result_signature`: `model` + `numerical` options + defaults SHA-256;
 * - `config_signature`: every option + defaults SHA-256.
 */

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include <gtopt/enum_option.hpp>

namespace gtopt
{

/// What an option can change (#1103).
enum class OptionClass : std::uint8_t
{
  cosmetic = 0,  ///< Logs, dumps, memory / pool tuning: never the result
  numerical = 1,  ///< Solver / algorithm tuning: the result within tolerances
  model = 2,  ///< The optimisation problem itself
  security = 3,  ///< Trust and permission decisions
};

inline constexpr auto option_class_entries =
    std::to_array<EnumEntry<OptionClass>>({
        {.name = "cosmetic", .value = OptionClass::cosmetic},
        {.name = "numerical", .value = OptionClass::numerical},
        {.name = "model", .value = OptionClass::model},
        {.name = "security", .value = OptionClass::security},
    });

[[nodiscard]] constexpr auto enum_entries(OptionClass /*tag*/) noexcept
{
  return std::span {option_class_entries};
}

/// One per-option exception to its group's default class.
struct OptionClassOverride
{
  std::string_view group {};
  std::string_view leaf {};
  OptionClass cls {OptionClass::model};
};

/// The exception table (exposed so tests can verify every entry names a
/// real serialized option and differs from its group's default).
[[nodiscard]] std::span<const OptionClassOverride>
option_class_overrides() noexcept;

/// Default class of an option group (`model_options`, `sddp_options`,
/// `solver_options`, ...), or `std::nullopt` for an unknown group.
[[nodiscard]] std::optional<OptionClass> option_group_class(
    std::string_view group) noexcept;

/// Class of a `PlanningOptions` JSON path (`output_directory`,
/// `model_options.demand_fail_cost`, `sddp_options.max_iterations`, ...),
/// or `std::nullopt` when @p path is not a known `PlanningOptions` option.
[[nodiscard]] std::optional<OptionClass> option_class_for_path(
    std::string_view path) noexcept;

}  // namespace gtopt
