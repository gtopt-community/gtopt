/**
 * @file      emission_zone.hpp
 * @brief     Pollutant constraint zone — optional cap / price / pool
 * @date      2026-05-18
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `EmissionZone` is the LP-active constraint owner for one or more
 * pollutants within a regulatory / geographic scope.  Mirrors the
 * `InertiaZone` / `ReserveZone` pattern, but builds no per-block
 * balance row or production column: the zone owns only the optional
 * per-(scenario, stage) **cap row** (hard or soft) and the per-ton
 * **price**, which `EmissionSourceLP` applies directly to each
 * generator dispatch column (cap-row coefficient, allowance-pool
 * drawdown, and price adder).
 *
 * ## Multi-pollutant aggregation (GHG basket / CO₂-equivalent)
 *
 * A zone may cover several pollutants by listing them in
 * `emissions[]`, each with a `weight` (GWP — Global Warming
 * Potential, per IPCC AR6 100-year convention).  The zone's cap /
 * price act on CO₂-equivalent tonnage
 * `Σ weight_p · rate_{s,p} · gen_s · dur_b` across every
 * `EmissionSource` pointing at this zone.
 *
 * Common GWP-100 (IPCC AR6, AR5 in parentheses):
 *   - CO₂      :    1
 *   - CH₄      :   27.9  ( 28)
 *   - N₂O      :  273   (265)
 *   - HFC-134a : 1530   (1300)
 *   - SF₆      :22 800  (23500)
 *
 * For single-pollutant zones (the common case — a pure CO₂ cap),
 * provide a one-element `emissions = [{emission: "co2", weight: 1.0}]`
 * or use the JSON-only legacy shortcut `"emission": "co2"`.
 *
 * ## Constraint flavors
 *
 * | Configuration                  | Effect                            |
 * |--------------------------------|-----------------------------------|
 * | `cap` unset, `price` unset     | Pure reporting — no LP rows       |
 * | `cap` set, `cap_cost` unset    | Hard cap (no slack)               |
 * | `cap` set, `cap_cost` set      | Soft cap (slack with penalty)     |
 * | `price` set                    | Per-ton tax on dispatch columns   |
 *
 * Cap and price may both be set; they wire independently.  In a
 * multi-pollutant zone the cap and tax are both expressed in the
 * weighted (CO₂-eq) unit.
 *
 * @see Emission for the pollutant type registry
 * @see EmissionSource — the generator → zone bridge carries its own
 *      `emission` FK to disambiguate which pollutant in a
 *      multi-pollutant zone the rate is for.
 */

#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>

namespace gtopt
{

/**
 * @struct EmissionZoneFactor
 * @brief One row of an `EmissionZone.emissions[]` table: the
 *        pollutant kind plus its CO₂-equivalent weight (GWP).
 *
 * `weight` defaults to 1.0 — the correct value for CO₂ itself and
 * for any single-pollutant zone where the cap unit equals the
 * pollutant unit.
 *
 * Naming aligns with IPCC AR6 / PLEXOS "Emissions Constraint with
 * weights" / PSR SDDP's per-emission GWP column.
 */
struct EmissionZoneFactor
{
  /// FK to the `Emission` pollutant kind (e.g. `"co2"`, `"ch4"`).
  SingleId emission {unknown_uid};

  /// CO₂-equivalent weight (GWP-100 per IPCC).  Defaults to 1.0.
  /// Multiplied into the cap-row / pool coefficient and price adder
  /// of every `EmissionSource` pointing at this zone for this
  /// pollutant.  The pollutant may be referenced by uid or name.
  OptReal weight {};
};

/**
 * @struct EmissionZone
 * @brief A pollutant cap / price constraint scope, possibly
 *        covering multiple pollutants (GHG basket).
 */
struct EmissionZone
{
  /// Canonical class-name constant used in LP row labels and the
  /// per-element output directory `Output/EmissionZone/*.parquet`.
  static constexpr LPClassName class_name {"EmissionZone"};

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name (e.g. "global_co2", "ghg_basket")
  OptActive active {};  ///< Activation status

  /// List of pollutants covered by this zone, each with a GWP weight.
  /// One pollutant per `EmissionZoneFactor` row; the cap / price
  /// act on the weighted (CO₂-eq) sum `Σ_p weight_p · tonnes_p`.
  /// Legacy JSON `"emission": "<name>"`
  /// (singular) is auto-folded into a single-element list with
  /// weight 1.0 by the JSON constructor.
  Array<EmissionZoneFactor> emissions {};

  /// Optional cap on total emissions across all sources in this zone,
  /// per stage `[CO₂-eq tons / stage]`.  When set, a per-stage cap row
  /// is built that aggregates the per-block production over all
  /// blocks.  Hard by default; soft if `cap_cost` is also set.
  OptTRealFieldSched cap {};

  /// Optional penalty `[$/CO₂-eq ton]` on slack above `cap` — converts
  /// the cap from hard to soft.  Stage-schedulable.
  OptTRealFieldSched cap_cost {};

  /// Optional per-ton tax / permit price `[$/CO₂-eq ton]`,
  /// stage-schedulable.  Adds `price · production_b` to the objective
  /// for every block.
  OptTRealFieldSched price {};

  /// Optional FK to an `AllowancePool` that banks this zone's
  /// allowances (cap-and-trade with banking, EU-ETS style).  When set:
  ///   * each per-block `production` column is injected as a drawdown
  ///     (coefficient `+1`, in tCO₂) into the pool's energy-balance
  ///     rows, so the pool's banked SoC — not a fixed per-stage figure
  ///     — becomes the binding multi-stage cap; and
  ///   * the zone's own standalone per-stage `cap` row is SKIPPED
  ///     (the pool's `emin` / `efin` / `efin_cost` mediate compliance).
  /// When unset, the standalone `cap` row (if any) applies as before.
  OptSingleId allowance_pool {};

  /// Optional bus scope for the fuel-derived sources synthesised by
  /// `System::expand_fuel_emission_sources`: when non-empty, only
  /// generators connected to one of these buses get a source in this
  /// zone.  Empty (default) = every bus.  Lets a converter keep, e.g.,
  /// interconnector import proxies out of a market's own total while
  /// tracking them in a separate zone.  Explicit `EmissionSource` rows
  /// are not filtered.
  Array<SingleId> buses {};

  /// Optional multi-stage window of `cap`.  When set, `cap`
  /// is a budget per WINDOW instead of per stage: the zone carries a
  /// cumulative-emissions state `C_t = C_{t-1} + Σ_b Σ_s α_{s,b}·gen_{s,b}`
  /// [tCO₂-eq] that resets to 0 at the first stage of every window, and
  /// one cap row `C_t ≤ cap` (soft with `cap_cost`) at the window's last
  /// stage.  Across SDDP phases `C_t` is a state variable, so the
  /// backward pass builds cuts on it.  Values:
  ///   * `"annual"` — calendar years (a new window when the stage
  ///     month wraps; every 8760 h of stage duration when the stages
  ///     carry no month);
  ///   * `"monthly"` — calendar months (every 730 h without months);
  ///   * `"horizon"` — one window over the whole horizon;
  ///   * an integer N — consecutive groups of N stages.
  /// Unset (default) keeps the per-stage cap.  Incompatible with
  /// `allowance_pool` (the pool's bank already carries the multi-stage
  /// budget).
  OptSingleId cap_window {};
};

/// Kind of an `EmissionZone.cap_window`.
enum class CapWindowKind : uint8_t
{
  stages,  ///< consecutive groups of `count` stages
  annual,  ///< calendar years
  monthly,  ///< calendar months
  horizon,  ///< the whole horizon
};

/// Parsed `EmissionZone.cap_window`.
struct CapWindowSpec
{
  CapWindowKind kind {CapWindowKind::horizon};
  Int count {1};  ///< stage count for `CapWindowKind::stages`
};

/// Parse a `cap_window` value: a positive integer (stage count, also as
/// a digit string) or one of `annual` / `year` / `yearly`, `monthly` /
/// `month`, `horizon`.  Error text names the accepted values.
[[nodiscard]] std::expected<CapWindowSpec, std::string> parse_cap_window(
    const SingleId& spec);

/// Calendar facts of one stage needed to place it in a window.
struct StageCalendar
{
  std::optional<int> month {};  ///< 1..12 when the stage carries one
  double hours {0.0};  ///< stage duration [h]
};

/// Window index of every stage (same order as @p stages).  Years /
/// months follow the stage months when EVERY stage carries one (a new
/// year when the month decreases, a new month when it changes);
/// otherwise the stage start time from the accumulated durations
/// (8760 h per year, 730 h per month).
[[nodiscard]] std::vector<int> cap_window_indices(
    const CapWindowSpec& spec, std::span<const StageCalendar> stages);

}  // namespace gtopt
