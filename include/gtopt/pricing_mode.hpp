/**
 * @file      pricing_mode.hpp
 * @brief     Post-MIP pricing methods (fixed / relaxed / fast-start)
 * @date      2026-11-23
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A MIP (unit-commitment) solve carries no LP duals.  gtopt recovers nodal
 * prices with a separate pricing LP solved after the MIP; the reported
 * dispatch is always the MIP solution, only the duals differ per method:
 *
 *  - `fixed` (default): every integer pinned at the MIP incumbent — the
 *    restricted ("IP") pricing of O'Neill et al.  The classic
 *    fix-and-resolve dual-recovery pass.
 *  - `relaxed`: LP relaxation of the full MIP (every integer continuous in
 *    its bounds).  Approximates convex-hull pricing when the UC
 *    formulation is tight.
 *  - `fast_start`: integers pinned at the incumbent except the commitment
 *    columns (u/v/w) of fast-start units, which are relaxed to [0,1]
 *    (PJM / NYISO "integer relaxation" fast-start pricing).
 *
 * See `ModelOptions::pricing_mode` and
 * `LinearInterface::solve_pricing_lp`.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/csv_table_writer.hpp>
#include <gtopt/enum_option.hpp>

namespace gtopt
{

/// Post-MIP pricing method — see the file header.
enum class PricingMode : std::uint8_t
{
  fixed = 0,  ///< Integers pinned at the incumbent (default)
  relaxed = 1,  ///< LP relaxation of the full MIP
  fast_start = 2,  ///< Fast-start commitment relaxed, the rest pinned
};

inline constexpr auto pricing_mode_entries =
    std::to_array<EnumEntry<PricingMode>>({
        {.name = "fixed", .value = PricingMode::fixed},
        {.name = "relaxed", .value = PricingMode::relaxed},
        {.name = "fast_start", .value = PricingMode::fast_start},
        {.name = "fast-start",
         .value = PricingMode::fast_start,
         .is_alias = true},
    });

[[nodiscard]] constexpr auto enum_entries(PricingMode /*tag*/) noexcept
{
  return std::span {pricing_mode_entries};
}

/// Market price convention: a named preset of the pricing settings, so a
/// case can say "price like market X" (`model_options.price_convention`,
/// CLI `--price-convention`).  Only conventions gtopt implements are
/// listed; each preset maps to existing settings and an explicit
/// `model_options.pricing_mode` always wins over the preset.  Sources
/// and the dimensions gtopt does not reproduce (LMP decomposition,
/// regional / zonal prices, price caps / floors, scarcity adders) are in
/// docs/market-price-conventions.md.
enum class PriceConvention : std::uint8_t
{
  standard = 0,  ///< gtopt defaults (no preset)
  cl = 1,  ///< Chile, CEN: restricted pricing, marginal unit reported
  pe = 2,  ///< Peru, COES PR-07: OPF of the real dispatch (restricted)
  bo = 3,  ///< Bolivia, CNDC: restricted short-run marginal cost
  pjm = 4,  ///< PJM: fast-start pricing (Sept 2021)
  nyiso = 5,  ///< NYISO: fast-start pricing (Dec 2020)
  ercot = 6,  ///< ERCOT: SCED LP on the committed units (restricted)
};

inline constexpr auto price_convention_entries =
    std::to_array<EnumEntry<PriceConvention>>({
        {.name = "default", .value = PriceConvention::standard},
        {.name = "cl", .value = PriceConvention::cl},
        {.name = "pe", .value = PriceConvention::pe},
        {.name = "bo", .value = PriceConvention::bo},
        {.name = "pjm", .value = PriceConvention::pjm},
        {.name = "nyiso", .value = PriceConvention::nyiso},
        {.name = "ercot", .value = PriceConvention::ercot},
        {.name = "chile", .value = PriceConvention::cl, .is_alias = true},
        {.name = "peru", .value = PriceConvention::pe, .is_alias = true},
        {.name = "bolivia", .value = PriceConvention::bo, .is_alias = true},
    });

[[nodiscard]] constexpr auto enum_entries(PriceConvention /*tag*/) noexcept
{
  return std::span {price_convention_entries};
}

/// Post-MIP pricing method of a market convention; `standard` returns
/// @p fallback (the configured default).
[[nodiscard]] constexpr PricingMode convention_pricing_mode(
    PriceConvention convention, PricingMode fallback) noexcept
{
  switch (convention) {
    case PriceConvention::pjm:
    case PriceConvention::nyiso:
      return PricingMode::fast_start;
    case PriceConvention::cl:
    case PriceConvention::pe:
    case PriceConvention::bo:
    case PriceConvention::ercot:
      return PricingMode::fixed;
    case PriceConvention::standard:
      break;
  }
  return fallback;
}

// The default auto-rule threshold [h] for fast-start classification
// (`ModelOptions::fast_start_max_hours`) is `[model] fast-start-max-hours`
// of share/gtopt/gtopt-defaults.conf (handle
// `default_fast_start_max_hours`, option_defaults.hpp).

/// Fast-start classification of one commitment.
///
/// An explicit `fast_start` flag wins.  Otherwise the auto rule holds when
/// `min_up_time <= max_hours` and `min_down_time <= max_hours` (unset = 0).
/// gtopt has no startup-time / notification-time field, so the rule uses
/// min up/down only.
[[nodiscard]] constexpr bool is_fast_start(OptBool explicit_flag,
                                           OptReal min_up_time,
                                           OptReal min_down_time,
                                           double max_hours) noexcept
{
  if (explicit_flag.has_value()) {
    return *explicit_flag;
  }
  return min_up_time.value_or(0.0) <= max_hours
      && min_down_time.value_or(0.0) <= max_hours;
}

/// Outcome of the pricing pass of one solved cell — recorded on the
/// `LinearInterface` (`last_pricing()`) and written to `pricing.csv`.
struct PricingOutcome
{
  PricingMode requested {PricingMode::fixed};  ///< `model_options` value
  PricingMode applied {PricingMode::fixed};  ///< Duals actually published
  bool attempted {false};  ///< A separate pricing LP was solved
  bool fallback {false};  ///< Pricing LP failed → fixed prices kept
  Index relaxed_columns {0};  ///< Integer columns left continuous
  Index pinned_columns {0};  ///< Integer + SOS columns pinned
  int status {-1};  ///< Pricing LP status (0 = optimal; -1 = not solved)
  std::string reason {};  ///< Fallback / skip reason (empty when none)
};

/// Column layout of `pricing.csv` (one row per solved MIP cell; written
/// by `PlanningLP::write_out` next to `solution.csv` through `CsvTable`,
/// so the CSV structure and the quoting of the free-text `reason` belong
/// to Arrow).
[[nodiscard]] inline std::vector<CsvColumn> pricing_csv_columns()
{
  return {
      {.name = "scene", .kind = CsvKind::number},
      {.name = "phase", .kind = CsvKind::number},
      {.name = "pricing_mode", .kind = CsvKind::text},
      {.name = "applied_mode", .kind = CsvKind::text},
      {.name = "fallback", .kind = CsvKind::number},
      {.name = "attempted", .kind = CsvKind::number},
      {.name = "relaxed_columns", .kind = CsvKind::number},
      {.name = "pinned_columns", .kind = CsvKind::number},
      {.name = "status", .kind = CsvKind::number},
      {.name = "reason", .kind = CsvKind::text},
  };
}

/// True when @p o carries anything worth a `pricing.csv` row (a MIP cell
/// whose duals were recovered, or a non-default mode request).
[[nodiscard]] constexpr bool pricing_outcome_reportable(
    const PricingOutcome& o) noexcept
{
  return o.attempted || o.fallback || o.requested != PricingMode::fixed;
}

/// The `reason` of a pricing outcome as confidential market mode may
/// publish it: the fixed category before the first ':' or '(' (solver
/// messages after it may quote values), and "<redacted>" when even that
/// holds a digit.  Unchanged when @p confidential is false.
[[nodiscard]] inline std::string pricing_reason_text(std::string_view reason,
                                                     bool confidential)
{
  if (!confidential) {
    return std::string {reason};
  }
  auto head = reason.substr(0, reason.find_first_of(":("));
  while (!head.empty() && head.back() == ' ') {
    head.remove_suffix(1);
  }
  if (std::ranges::any_of(head, [](char ch) { return ch >= '0' && ch <= '9'; }))
  {
    return "<redacted>";
  }
  return std::string {head};
}

/// The `pricing.csv` cells of cell (@p scene_uid, @p phase_uid), in
/// `pricing_csv_columns()` order.  With @p confidential (confidential
/// market mode) the reason is reduced by pricing_reason_text().
[[nodiscard]] inline std::vector<std::string> pricing_csv_cells(
    int scene_uid,
    int phase_uid,
    const PricingOutcome& o,
    bool confidential = false)
{
  return {
      std::format("{}", scene_uid),
      std::format("{}", phase_uid),
      std::string {enum_name(o.requested)},
      std::string {enum_name(o.applied)},
      o.fallback ? "1" : "0",
      o.attempted ? "1" : "0",
      std::format("{}", o.relaxed_columns),
      std::format("{}", o.pinned_columns),
      std::format("{}", o.status),
      pricing_reason_text(o.reason, confidential),
  };
}

}  // namespace gtopt
