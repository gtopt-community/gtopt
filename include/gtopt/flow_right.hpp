/**
 * @file      flow_right.hpp
 * @brief     Flow-based water right (derechos de caudal)
 * @date      Tue Apr  1 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Defines the FlowRight structure representing a flow-based water right.
 * It tracks the required extraction rate (m³/s) that right holders are
 * entitled to.  When a junction is set, the flow is always consumptive:
 * it subtracts from the junction's physical water balance.
 *
 * The direction is always outflow (consumptive extraction from the
 * river system), fixed and not configurable.
 *
 * A `purpose` field indicates the right's use case (irrigation,
 * generation, environmental, etc.) — all share the same LP structure.
 *
 * ### Unified bounds + cost model
 * The bound triple (`fmin`, `target`, `fmax`) selects the LP shape:
 *
 *   - `fmin` is a hard lower bound on the served flow.  Default 0.
 *   - `fmax` is a hard upper bound on the served flow.  Defaults to
 *     `target` when `target` is set, else to `fmin` (i.e. a forced flow).
 *   - `target` is the soft kink point.  Below the target, `fcost`
 *     penalises shortfall; above the target, `uvalue` rewards excess.
 *     When `target` is unset, no kink exists and the column is a plain
 *     hard band `[fmin, fmax]`.
 *
 * The legacy `discharge` field is preserved as an alias of `target` for
 * back-compat with existing fixture JSONs.  Setting both `discharge`
 * and `target` is an error.
 *
 * ### Unit conventions
 * - Flow fields (`fmin`, `target`, `fmax`): **m³/s**
 * - Cost fields (`fcost`, `uvalue`): **$/m³/s·h** (penalty / reward
 *   per unit of unmet / excess flow per hour)
 *
 * ### JSON Example
 * ```json
 * {
 *   "uid": 1,
 *   "name": "laja_nuevo_riego",
 *   "purpose": "irrigation",
 *   "junction_a": "laja_downstream",
 *   "target": [0, 0, 0, 0, 19.5, 42.25, 55.25, 65, 65, 52, 32.5, 13],
 *   "fcost": 5000
 * }
 * ```
 */

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>

#include <gtopt/enum_option.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>
#include <gtopt/right_bound_rule.hpp>
#include <gtopt/water_travel_mode.hpp>

namespace gtopt
{

/**
 * @brief Time resolution of a FlowRight (``flow_mode``).
 *
 * - `per_block` (default): per-block flow column, per-block kink.
 * - `stage_average`: per-block flow column + stage `qeh` column; the kink
 *   and costs apply to `qeh`.
 * - `stage_uniform`: one stage `qeh` column used in every block balance.
 */
enum class FlowRightMode : std::uint8_t
{
  per_block = 0,
  stage_average = 1,
  stage_uniform = 2,
};

inline constexpr auto flow_right_mode_entries =
    std::to_array<EnumEntry<FlowRightMode>>({
        {.name = "per_block", .value = FlowRightMode::per_block},
        {.name = "stage_average", .value = FlowRightMode::stage_average},
        {.name = "stage_uniform", .value = FlowRightMode::stage_uniform},
    });

[[nodiscard]] constexpr auto enum_entries(FlowRightMode /*tag*/) noexcept
{
  return std::span {flow_right_mode_entries};
}

/**
 * @brief Flow-based water right (derechos de caudal)
 *
 * Models the flow entitlement of a right holder at a river point.
 * Always represents a consumptive outflow (direction = -1, fixed).
 * When a junction is referenced, the flow variable is subtracted
 * from the junction's physical balance row.
 *
 * The (fmin, target, fmax, fcost, uvalue) tuple selects one of the
 * 7 unified-mode LP shapes documented in `flow_right_lp.cpp`.
 *
 * The `purpose` field indicates the use case: "irrigation",
 * "generation", "environmental", etc.
 *
 * @see Junction for the reference extraction point
 * @see FlowRightLP for the LP formulation
 */
struct FlowRight
{
  /// Canonical class-name constant used in LP row labels and config
  /// fields like `VariableScale::class_name`.  Single source of truth —
  /// `FlowRightLP` exposes no separate `ClassName` member; callers reach
  /// the constant via `FlowRight::class_name` directly (or
  /// `FlowRightLP::Element::class_name` in generic contexts).
  static constexpr LPClassName class_name {"FlowRight"};

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)

  /// Purpose of the water right: "irrigation", "generation",
  /// "environmental", etc.  Metadata only — does not affect LP.
  OptName purpose {};

  /// Source junction where the right is exercised (the extraction point).
  /// When set, the FlowRight's flow is subtracted from this junction's
  /// balance row (consumptive extraction).  Named `junction_a` for parity
  /// with Waterway/Turbine's upstream endpoint.
  OptSingleId junction_a {};

  /// Direction sign for LP coupling:
  ///  +1 = supply (inflow to balance point)
  ///  -1 = withdrawal (outflow / consumptive extraction)
  OptInt direction {};

  /// Hard lower bound on the served flow [m³/s].
  /// Default 0.  Below this no shortfall is admissible — the bound is
  /// always enforced regardless of `fcost`.
  /// Per-stage-block scheduling (mirrors `Demand::lmax`): the value can
  /// vary hourly within a stage (e.g. PLP's hourly pmin obligations).
  OptTBRealFieldSched fmin {};

  /// Hard upper bound on the served flow [m³/s].
  /// When unset, defaults to `target` when `target` is set, else to
  /// `fmin` (yielding a forced exact flow).
  /// Per-stage-block scheduling.
  OptTBRealFieldSched fmax {};

  /// Soft kink point [m³/s].
  /// Below `target`: `fcost` penalty applies (irrigation-style soft
  ///   demand).  Above `target`: `uvalue` bonus / penalty applies
  ///   (variable-allocation style).
  /// When unset, the column reduces to a plain hard band [fmin, fmax]
  /// with no slack-side costs.
  /// Aliases legacy `discharge` for back-compat.
  /// Per-stage-block scheduling so hourly irrigation/forced-flow
  /// profiles round-trip through parquet without duplicate-uid warnings.
  OptTBRealFieldSched target {};

  /// Time-resolution mode for the flow LP variables and constraints.
  /// One of:
  ///  - `"per_block"`     (default): one LP `flow_b` per block; all
  ///                      bounds and the kink (target / fcost / uvalue)
  ///                      are applied per-block.
  ///  - `"stage_average"`: one LP `flow_b` per block (hard
  ///                      `[fmin_b, fmax_b]` bounds only), plus a
  ///                      stage-level `qeh = Σ_b dur_ratio_b × flow_b`
  ///                      column.  The kink and all costs are applied
  ///                      to `qeh` at stage scope.  Mirrors PLP's `H`-
  ///                      suffix stage-average variables (IQDRH, IQDEH).
  ///  - `"stage_uniform"`: a single stage-level `qeh` column is created
  ///                      and used in every block's junction balance —
  ///                      no per-block `flow_b`.  All bounds and the
  ///                      kink are applied to `qeh`.  Use when the
  ///                      right's flow is required to be constant
  ///                      across the stage (e.g. steady environmental
  ///                      releases).
  OptName flow_mode {};

  /// **Deprecated** legacy boolean that maps to `flow_mode`:
  ///  - `true`  → `flow_mode = "stage_average"`
  ///  - `false` → `flow_mode = "per_block"`
  /// Ignored when `flow_mode` is set explicitly.
  OptBool use_average {};

  /// Parsed ``flow_mode``: the explicit name when set (``std::nullopt``
  /// for an unknown name, reported by validate_planning), else the
  /// legacy ``use_average`` mapping (``true`` → `stage_average`,
  /// unset / ``false`` → `per_block`).
  [[nodiscard]] constexpr auto flow_mode_enum() const noexcept
      -> std::optional<FlowRightMode>
  {
    if (flow_mode.has_value()) {
      return enum_from_name<FlowRightMode>(*flow_mode);
    }
    return use_average.value_or(false) ? FlowRightMode::stage_average
                                       : FlowRightMode::per_block;
  }

  /// Penalty cost for unmet flow below `target` [$/m³/s·h].
  /// Analogous to Demand::fcost for electrical load curtailment.
  /// Higher values give this right higher priority in the LP.
  /// Per-(stage, block) scheduling (mirrors Demand::fcost since PR-A).
  /// Accepts a scalar (broadcasts), a 2-D nested array, or a
  /// file-backed schedule.
  OptTBRealFieldSched fcost {};

  /// Value of exercising the right above `target` [$/m³/s·h].
  /// Subtracted from the objective (benefit): positive = incentivizes
  /// flow above target, negative = penalizes flow above target.
  /// Renamed from legacy `use_value` for naming parity with `fcost`.
  /// Per-(stage, block) scheduling.
  OptTBRealFieldSched uvalue {};

  /// Priority level for allocation ordering [dimensionless].
  OptReal priority {};

  /// Volume-dependent bound rule for dynamic fmax adjustment.
  /// When set, update_lp evaluates the piecewise-linear function
  /// at the referenced reservoir's current volume and updates the
  /// flow column upper bound to min(fmax, rule_value).
  /// This implements PLP cushion zone logic (Laja/Maule).
  std::optional<RightBoundRule> bound_rule {};

  /// Optional downstream junction (the return / pass-through point).
  /// Named `junction_b` for parity with Waterway/Turbine's downstream
  /// endpoint.  It is used by two independent, explicit mechanisms:
  ///
  ///   * ``consumptive = false`` — the SERVED flow is credited (+1) to
  ///     ``junction_b`` (carry mode, see ``consumptive``);
  ///   * the optional pass-through ``bypass`` arc (see ``use_bypass``).
  ///
  /// Setting ``junction_b`` alone does NOT create any extra water path:
  /// the bypass arc is opt-in.
  OptSingleId junction_b {};

  /// Opt-in pass-through ``bypass`` arc ``junction_a → junction_b``.
  ///
  /// When enabled (and both junctions are set, in ``per_block`` /
  /// ``stage_average`` mode) the LP adds one ``bypass_b`` column per
  /// block, bounded by ``[0, bypass_fmax]`` and priced at
  /// ``bypass_cost·cf``, contributing −1 to ``junction_a``'s balance and
  /// +1 to ``junction_b``'s balance (mass-conserving).  It models
  /// PLEXOS-style rights where the river continues downstream after the
  /// offtake regardless of how much the right consumes.  The primal is
  /// written to the output as ``FlowRight/bypass_sol``.
  ///
  /// Resolution: an explicit value wins; when unset the arc is enabled
  /// iff ``bypass_cost`` or ``bypass_fmax`` is set (legacy implicit
  /// opt-in).  A ``junction_b`` with none of the three emits no arc.
  OptBool use_bypass {};

  /// Per-unit cost on the bypass column ($/m³/s·h).  Defaults to 0
  /// (free pass-through).  Set a small positive value to prefer
  /// consumption (``flow_col``) over pass-through, or a large value to
  /// make the bypass a last-resort pressure release.  Only meaningful
  /// when the bypass is enabled (see ``use_bypass``).
  OptReal bypass_cost {};

  /// Upper bound on the bypass column [m³/s] (the pass-through channel
  /// capacity).  Unset ⇒ unbounded.  Only meaningful when the bypass is
  /// enabled (see ``use_bypass``).
  OptReal bypass_fmax {};

  /// Consumptive flag for the SERVED flow (``flow_b`` / ``qeh``).
  ///
  /// Unset / ``true`` (default, backward-compatible): the served flow is
  /// consumed — subtracted (−1) from ``junction_a``'s balance and returned
  /// nowhere (irrigation / filtration offtake).
  ///
  /// ``false``: NON-consumptive — the served flow is ALSO credited (+1) to
  /// ``junction_b``'s balance, so the right keeps the water in the
  /// river: it debits ``junction_a`` and credits ``junction_b`` exactly
  /// like a Waterway/Turbine arc, while still enforcing the ``[fmin,fmax]``
  /// / ``target`` / ``fcost`` band on the carried flow.  Models a minimum
  /// river / turbined flow (cf. SDDP "minimum turbined/total outflow").
  /// Requires ``junction_b``.  Water above the served band needs its own
  /// outlet at ``junction_a`` (e.g. a spill waterway, or the opt-in
  /// ``use_bypass`` arc).
  OptBool consumptive {};

  /// @name Water travel time of the water credited to `junction_b`
  /// Same model as `Waterway.travel_time` (water_travel_mode.hpp): the
  /// non-consumptive return (`consumptive = false`) and the `bypass`
  /// arc reach `junction_b` `travel_time` hours after leaving
  /// `junction_a`.
  /// @{
  OptReal travel_time {};  ///< Travel time to `junction_b` [h]
  OptName travel_mode {};  ///< `none` / `lag` / `buffer`
  OptInt travel_buffers {};  ///< Buffers of the `buffer` mode (1..8)
  OptReal initial_transit_flow {};  ///< Steady flow before t = 0 [m³/s]
  /// @}

  /// Travel-time fields of the `junction_a → junction_b` water.
  [[nodiscard]] constexpr WaterTravelFields water_travel() const noexcept
  {
    return {
        .travel_time = travel_time,
        .travel_mode = travel_mode,
        .travel_buffers = travel_buffers,
        .initial_transit_flow = initial_transit_flow,
    };
  }

  /// Resolved opt-in for the pass-through ``bypass`` arc (see
  /// ``use_bypass``).  Does not check that the junctions are set.
  [[nodiscard]] constexpr bool bypass_requested() const noexcept
  {
    return use_bypass.value_or(bypass_cost.has_value()
                               || bypass_fmax.has_value());
  }

  /// Hydrology-dependent hard minimum (opt-in).  A `RightBoundRule` with
  /// ``axis = "inflow"``: the per-block ``fmin`` becomes
  /// ``clamp(constant_i + slope_i · Q, floor, cap)`` with ``Q`` the
  /// SAME-STAGE natural inflow (summed ``discharge`` of ``flows``, per
  /// block or the stage mean).  Replaces ``fmin`` when set; the usual
  /// ``(fmin, target, fmax)`` resolution (and a volume ``bound_rule``
  /// cap) still applies on top.  Re-evaluated as data per SDDP aperture
  /// and per sampled forward realization (see `inflow_bound_rule.hpp`).
  std::optional<RightBoundRule> fmin_rule {};

  /// Hydrology-dependent cap (opt-in), the upper-bound twin of
  /// ``fmin_rule``.  A `RightBoundRule` with ``axis = "inflow"``: the
  /// per-block cap becomes ``min(fmax, clamp(constant_i + slope_i · Q,
  /// floor, cap))`` with ``Q`` the SAME-STAGE natural inflow.  The
  /// element's own ``fmax`` (capacity) always stays a bound, so the rule
  /// can only lower it (``combine`` is refused); in a month without a
  /// segment the own ``fmax`` applies.  Re-evaluated as data per SDDP
  /// aperture and per sampled forward realization.  Example: the Maule
  /// irrigation deficit ``max(QRiego − QHoyaInter, 0)`` of each
  /// hydrology (PLP GetQsMaule, genpdmaule.f:597-634).
  std::optional<RightBoundRule> fmax_rule {};

  /// Operation-table outputs (`table.output`, see OperationTable) that
  /// replace the bounds of the flow, set before every solve from the
  /// stage-start state and the stage's own inflow.  Not combinable with
  /// `bound_rule` / `fmin_rule` / `fmax_rule`, `fcost` or `uvalue`.
  OptName fmin_table {};
  OptName fmax_table {};
};

}  // namespace gtopt
