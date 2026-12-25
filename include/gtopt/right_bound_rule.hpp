/**
 * @file      right_bound_rule.hpp
 * @brief     Volume-dependent piecewise-linear bound rule for water rights
 * @date      Tue Apr  1 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Defines the RightBoundRule structure for dynamically computing
 * FlowRight/VolumeRight upper bounds based on a referenced reservoir's
 * current volume.  Used by FlowRightLP::update_lp and
 * VolumeRightLP::update_lp to implement PLP-style cushion zone logic
 * (Laja 4-zone, Maule 3-zone).
 *
 * The piecewise-linear function maps reservoir volume to a max bound:
 *   bound = constant_i + slope_i * V   (for active segment i)
 *
 * Segment format matches ReservoirSeepageSegment: each segment's
 * `constant` is the y-intercept at V=0, with continuity at breakpoints.
 *
 * ### Laja cushion zone example
 *
 * ```text
 * Rights_irr = 570 + 0.00*min(V,1200) + 0.40*min(max(V-1200,0),700)
 *            + 0.25*max(V-1900,0)
 * ```
 *
 * maps to segments:
 *
 * ```json
 * [
 *   {"volume": 0,    "slope": 0.00, "constant": 570},
 *   {"volume": 1200, "slope": 0.40, "constant": 90},
 *   {"volume": 1900, "slope": 0.25, "constant": 375}
 * ]
 * ```
 *
 * with `cap = 5000`.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/enum_option.hpp>
#include <gtopt/single_id.hpp>
#include <gtopt/stage_enums.hpp>

namespace gtopt
{

/**
 * @brief The driving axis for a `RightBoundRule` piecewise function.
 *
 * - `reservoir_volume` (default): the rule input is a referenced
 *   reservoir's current volume in `hm³`, or the SUM of the volumes of
 *   the reservoirs listed in `RightBoundRule::reservoirs`.  This preserves the
 *   Maule/Laja cushion-zone behaviour and is the only axis required by
 *   existing test fixtures.
 * - `stage_month`: the rule input is the calendar month of the active
 *   stage (1=Jan..12=Dec).  Allows a single FlowRight/VolumeRight to
 *   carry a 12-segment monthly modulation table directly, without
 *   precomputing per-stage schedules.  Future: per-block axes such as
 *   `demand_minus_inflow` for La Invernada conditional rules.
 * - `inflow`: the rule input is the SAME-STAGE natural inflow, the sum
 *   of the `discharge` of the Flows named in `RightBoundRule::flows`
 *   (per block, or the stage duration-weighted mean; see
 *   `InflowAggregate`).  The inflow is exogenous data, so the rule is
 *   evaluated as DATA (a column-bound / RHS delta) per scenario, per
 *   SDDP aperture and per sampled forward realization — any function of
 *   it, capped or not, keeps every LP convex and non-anticipative.
 *   Only valid on the inflow-rule fields (`Waterway.fmin_rule`,
 *   `FlowRight.fmin_rule`, `FlowRight.fmax_rule`); see
 *   `inflow_bound_rule.hpp`.
 */
enum class BoundRuleAxis : uint8_t
{
  reservoir_volume = 0,
  stage_month = 1,
  inflow = 2,
};

inline constexpr auto bound_rule_axis_entries =
    std::to_array<EnumEntry<BoundRuleAxis>>({
        {.name = "reservoir_volume", .value = BoundRuleAxis::reservoir_volume},
        {.name = "stage_month", .value = BoundRuleAxis::stage_month},
        {.name = "inflow", .value = BoundRuleAxis::inflow},
    });

[[nodiscard]] constexpr auto enum_entries(BoundRuleAxis /*tag*/) noexcept
{
  return std::span {bound_rule_axis_entries};
}

/**
 * @brief How the `inflow` axis aggregates the named Flows over a stage.
 *
 * - `block` (default): the rule input of block b is Σ_f discharge_f(b);
 *   every block gets its own bound.
 * - `stage_mean`: the rule input is the stage duration-weighted mean
 *   Σ_b (dur_b / dur_stage) Σ_f discharge_f(b); every block of the stage
 *   gets the same bound.
 */
enum class InflowAggregate : uint8_t
{
  block = 0,
  stage_mean = 1,
};

inline constexpr auto inflow_aggregate_entries =
    std::to_array<EnumEntry<InflowAggregate>>({
        {.name = "block", .value = InflowAggregate::block},
        {.name = "stage_mean", .value = InflowAggregate::stage_mean},
    });

[[nodiscard]] constexpr auto enum_entries(InflowAggregate /*tag*/) noexcept
{
  return std::span {inflow_aggregate_entries};
}

/**
 * @brief How an `fmin_rule` value combines with the element's own `fmin`.
 *
 * - `replace` (default): the rule value IS the floor (the element's
 *   `fmin` is ignored wherever the rule is active).
 * - `max`: the floor is `max(fmin, rule value)` — the rule can only
 *   raise the element's own minimum.
 *
 * Either way the floor stays capped by the block's `fmax` / capacity,
 * and in a stage where the rule is inactive (`RightBoundSegment::months`)
 * the element's own `fmin` applies unchanged.
 */
enum class RuleCombine : uint8_t
{
  replace = 0,
  max = 1,
};

inline constexpr auto rule_combine_entries =
    std::to_array<EnumEntry<RuleCombine>>({
        {.name = "replace", .value = RuleCombine::replace},
        {.name = "max", .value = RuleCombine::max},
    });

[[nodiscard]] constexpr auto enum_entries(RuleCombine /*tag*/) noexcept
{
  return std::span {rule_combine_entries};
}

/**
 * @brief One segment of a piecewise-linear bound function
 *
 * Each segment defines a linear function `bound = constant + slope * V`
 * that is active when the reservoir volume is in range
 * `[volume, next_segment.volume)`.  `constant` is the **y-intercept**
 * at V = 0 (same convention as ReservoirSeepageSegment).
 *
 * For a continuous piecewise function the constants are chosen so that
 * adjacent segments agree at the breakpoint:
 * `constant_i = constant_{i-1} + slope_{i-1} * volume_i - slope_i * volume_i`
 */
struct RightBoundSegment
{
  Real volume {
      0.0,
  };  ///< Volume breakpoint [hm³] -- segment active when V >= volume
  Real slope {0.0};  ///< d(bound)/d(V)
  Real constant {
      0.0,
  };  ///< Y-intercept: bound at V=0 for this segment's linear equation

  /// `fmin_rule` only: calendar months in which this segment exists
  /// (empty = every month).  The rule of a stage is the piecewise
  /// function of the segments listed for the stage's month; a month
  /// with no segment leaves the rule INACTIVE there (the element's own
  /// `fmin` applies).  Requires `Stage.month` on every stage.
  std::vector<MonthType> months {};
};

/**
 * @brief Volume-dependent bound rule for water rights
 *
 * Defines a piecewise-linear function from a reservoir's volume to
 * the maximum allowed flow/extraction bound.  When attached to a
 * FlowRight or VolumeRight, the LP column upper bound is dynamically
 * updated via `update_lp` using this rule.
 */
struct RightBoundRule
{
  /// Reference reservoir whose volume drives the bound computation.
  /// Required when `axis == BoundRuleAxis::reservoir_volume` (the
  /// default).  Ignored when the axis does not consume reservoir state.
  SingleId reservoir {unknown_uid};

  /// Piecewise-linear segments (sorted ascending by the axis input).
  /// The `volume` field is the segment's lower breakpoint regardless
  /// of which axis is in use — it is the input value at which the
  /// segment becomes active, not necessarily a reservoir volume.
  /// When empty, the bound rule has no effect.
  std::vector<RightBoundSegment> segments {};

  /// Maximum cap on the computed bound (e.g., 5000 m³/s for Laja
  /// irrigation rights).  When unset, no upper cap is applied.
  OptReal cap {};

  /// Minimum floor on the computed bound.  When unset, defaults to 0.
  OptReal floor {};

  /// Axis driving the rule.  Defaults to `reservoir_volume` so that
  /// existing fixtures (Laja, Maule) continue to use the source
  /// reservoir's volume without explicit opt-in.
  BoundRuleAxis axis {BoundRuleAxis::reservoir_volume};

  /// `axis == inflow` only: the Flows (uid or name) whose same-stage
  /// `discharge` is summed into the rule input.  Must be non-empty for
  /// the inflow axis; ignored otherwise.  A Flow with `inflow_model`
  /// (AR state-dependent inflow) is refused.
  Array<SingleId> flows {};

  /// `axis == inflow` only: per-block input or stage duration-weighted
  /// mean (see `InflowAggregate`).
  InflowAggregate aggregate {InflowAggregate::block};

  /// `axis == reservoir_volume` only: several reservoirs (uid or name)
  /// whose volumes are SUMMED into the rule input, in `hm³` — e.g. a
  /// basin release plan driven by the total storage of a reservoir
  /// chain.  Unset = the single `reservoir` field drives the rule
  /// (legacy form); a one-element list is the same rule as that
  /// reservoir alone.  Setting both `reservoir` and `reservoirs`, an
  /// empty list, a duplicate or an unknown reservoir is a validation
  /// error.  The sum is evaluated exactly like the single volume: the
  /// sum of the reservoirs' stage-start volumes (see
  /// `rule_reservoirs`).
  std::optional<Array<SingleId>> reservoirs {};

  /// `fmin_rule` only: how the rule value combines with the element's
  /// own `fmin` (see `RuleCombine`; default `replace`).
  RuleCombine combine {RuleCombine::replace};
};

/// Whether any segment of @p rule carries a `months` filter.
[[nodiscard]] inline auto rule_has_months(const RightBoundRule& rule) noexcept
    -> bool
{
  return std::ranges::any_of(rule.segments,
                             [](const RightBoundSegment& seg)
                             { return !seg.months.empty(); });
}

/// Whether segment @p seg exists in calendar month @p month.
[[nodiscard]] inline auto segment_in_month(const RightBoundSegment& seg,
                                           MonthType month) noexcept -> bool
{
  return seg.months.empty() || std::ranges::contains(seg.months, month);
}

/// Floor of an `fmin_rule`: the rule value @p rule_value combined with
/// the element's own floor @p own (unset = no own floor) per @p mode.
[[nodiscard]] constexpr auto combine_rule_floor(
    RuleCombine mode, Real rule_value, std::optional<Real> own) noexcept -> Real
{
  if (mode == RuleCombine::max && own.has_value()) {
    return std::max(rule_value, *own);
  }
  return rule_value;
}

/// Cap of an `fmax_rule`: the rule value @p rule_value, never above the
/// element's own cap @p own (unset = no own cap).
[[nodiscard]] constexpr auto combine_rule_cap(Real rule_value,
                                              std::optional<Real> own) noexcept
    -> Real
{
  return own.has_value() ? std::min(rule_value, *own) : rule_value;
}

/// The reservoirs whose volumes drive a `reservoir_volume` rule: the
/// `reservoirs` list when set, else the single `reservoir`.
[[nodiscard]] inline auto rule_reservoirs(const RightBoundRule& rule) noexcept
    -> std::span<const SingleId>
{
  if (rule.reservoirs.has_value()) {
    return std::span<const SingleId> {*rule.reservoirs};
  }
  return std::span<const SingleId> {&rule.reservoir, 1};
}

// -- Piecewise-linear evaluation ----------------------------------------

/**
 * @brief Find the active segment for a given reservoir volume
 *
 * Returns a pointer to the last segment whose volume breakpoint
 * is <= `volume` (range selection).  Returns the first segment when
 * `volume` is below all breakpoints.
 *
 * @pre `segments` must be non-empty and sorted ascending by volume.
 */
[[nodiscard]] inline auto find_active_bound_segment(
    const std::vector<RightBoundSegment>& segments, Real volume) noexcept
    -> const RightBoundSegment*
{
  const RightBoundSegment* active = &segments.front();
  for (const auto& seg : segments) {
    if (seg.volume <= volume) {
      active = &seg;
    } else {
      break;
    }
  }
  return active;
}

/**
 * @brief Evaluate the piecewise-linear bound function
 *
 * Computes: `result = constant_i + slope_i * volume` for the active
 * segment, then clamps to [floor, cap].
 *
 * @param rule The bound rule with segments, cap, and floor
 * @param volume Current reservoir volume [hm³]
 * @return The computed bound value (clamped)
 */
[[nodiscard]] inline auto evaluate_bound_rule(const RightBoundRule& rule,
                                              Real volume) noexcept -> Real
{
  if (rule.segments.empty()) {
    return rule.cap.value_or(0.0);
  }

  const auto* active = find_active_bound_segment(rule.segments, volume);
  auto result = active->constant + (active->slope * volume);

  const auto floor_val = rule.floor.value_or(0.0);
  result = std::max(result, floor_val);

  if (rule.cap.has_value()) {
    result = std::min(result, *rule.cap);
  }

  return result;
}

/**
 * @brief Evaluate a rule whose segments may carry `months` filters.
 *
 * Without any `months` filter this is exactly `evaluate_bound_rule`.
 * Otherwise only the segments existing in @p month take part (same
 * range selection, floor and cap); when none does, the rule is inactive
 * in that month and `std::nullopt` is returned.
 *
 * @throws std::runtime_error when the rule has a `months` filter and
 *         @p month is unset (the stage carries no calendar month).
 */
[[nodiscard]] inline auto evaluate_bound_rule_in_month(
    const RightBoundRule& rule, Real input, std::optional<MonthType> month)
    -> std::optional<Real>
{
  if (!rule_has_months(rule)) {
    return evaluate_bound_rule(rule, input);
  }
  if (!month.has_value()) {
    throw std::runtime_error(
        "RightBoundRule segments with a \"months\" filter require every "
        "stage to carry a calendar month, but stage.month is unset. Fix: "
        "add `month` to the Stages of the simulation, or drop the filter.");
  }
  const RightBoundSegment* active = nullptr;
  for (const auto& seg : rule.segments) {
    if (!segment_in_month(seg, *month)) {
      continue;
    }
    if (active == nullptr || seg.volume <= input) {
      active = &seg;
    } else {
      break;
    }
  }
  if (active == nullptr) {
    return std::nullopt;
  }
  auto result = active->constant + (active->slope * input);
  result = std::max(result, rule.floor.value_or(0.0));
  if (rule.cap.has_value()) {
    result = std::min(result, *rule.cap);
  }
  return result;
}

/**
 * @brief Resolve the rule's input value by axis dispatch.
 *
 * Each axis is sourced differently and the call sites in
 * `FlowRightLP` / `VolumeRightLP` should not have to know about the
 * dispatch table.  The reservoir-volume axis pulls from a caller-supplied
 * callable so this header stays free of `SystemContext` coupling.
 *
 * @param rule              The configured rule.
 * @param stage_month       Active stage's calendar month, when set.
 * @param volume_getter     Callable returning the reservoir volume in
 *                          `hm³`.  Invoked only when the axis is
 *                          `reservoir_volume`, so the caller can defer
 *                          any expensive lookup work behind it.
 * @return The numeric input to feed into `evaluate_bound_rule`.
 * @throws std::runtime_error when `rule.axis == stage_month` and the
 *         active stage has no calendar month assigned.  The previous
 *         silent `0.0` fallback produced a wrong but feasible LP that
 *         was nearly impossible to diagnose from the output; we now
 *         fail loudly and tell the caller exactly how to fix the
 *         Simulation definition.
 */
template<typename VolumeGetter>
[[nodiscard]] inline auto resolve_bound_rule_axis_value(
    const RightBoundRule& rule,
    const std::optional<MonthType>& stage_month,
    VolumeGetter&& volume_getter) -> Real
{
  switch (rule.axis) {
    case BoundRuleAxis::stage_month:
      if (!stage_month.has_value()) {
        throw std::runtime_error(std::format(
            "RightBoundRule with axis=stage_month requires the active "
            "stage to carry a calendar month, but stage.month is unset. "
            "Fix: add `.month = MonthType::<jan..dec>` to the Stage in "
            "the Simulation's stage_array, or change the rule's axis to "
            "`reservoir_volume`."));
      }
      return static_cast<Real>(std::to_underlying(*stage_month));
    case BoundRuleAxis::inflow:
      // The inflow axis is per-(scenario, stage, block) DATA and is
      // evaluated by `InflowRuleSource` (inflow_bound_rule.hpp), never
      // through this scalar per-stage dispatch.
      throw std::runtime_error(
          "RightBoundRule with axis=inflow is only supported on "
          "inflow rules (Waterway.fmin_rule, FlowRight.fmin_rule / fmax_rule); "
          "`bound_rule` accepts axis=reservoir_volume or stage_month.");
    case BoundRuleAxis::reservoir_volume:
      return std::forward<VolumeGetter>(volume_getter)();
  }
  return Real {0.0};
}

/**
 * @brief Whether this axis depends on a reservoir reference.
 *
 * Call sites use this to skip the reservoir element lookup entirely
 * when the configured axis does not consume reservoir state, so the
 * `reservoir` field can be left unset on stage-month rules.
 */
[[nodiscard]] constexpr auto axis_uses_reservoir(BoundRuleAxis axis) noexcept
    -> bool
{
  return axis == BoundRuleAxis::reservoir_volume;
}

}  // namespace gtopt
