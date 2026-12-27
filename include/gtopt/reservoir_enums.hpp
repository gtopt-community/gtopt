/**
 * @file      reservoir_enums.hpp
 * @brief     Enumerations for reservoir / storage configuration
 * @date      2026-03-30
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include <gtopt/cycle_close.hpp>
#include <gtopt/enum_option.hpp>

namespace gtopt
{

// ─── EnergyScaleMode ────────────────────────────────────────────────────────

/**
 * @brief How the LP energy-variable scaling factor is determined for storage
 *        elements (reservoirs, batteries).
 *
 * - `manual` (0): Use the explicit `energy_scale` field (default 1.0 if
 *   unset).  This is the legacy behaviour.
 * - `auto_scale` (1, default): Compute energy_scale by rounding emax/1000
 *   up to the next power of 10, so LP variables stay in a well-conditioned
 *   range regardless of physical reservoir size.
 *   Formula: `energy_scale = 10^ceil(log10(emax / 1000))` when emax > 1000,
 *   else 1.0.
 *   An explicit `variable_scales` entry for the element overrides auto.
 */
enum class EnergyScaleMode : uint8_t
{
  manual = 0,  ///< Use explicit energy_scale field (legacy, 1.0 default)
  auto_scale = 1,  ///< Compute from emax: max(1.0, emax / 1000) (default)
};

inline constexpr auto energy_scale_mode_entries =
    std::to_array<EnumEntry<EnergyScaleMode>>({
        {.name = "manual", .value = EnergyScaleMode::manual},
        {.name = "auto", .value = EnergyScaleMode::auto_scale},
    });

[[nodiscard]] constexpr auto enum_entries(EnergyScaleMode /*tag*/) noexcept
{
  return std::span {energy_scale_mode_entries};
}

// ─── SpillMode ──────────────────────────────────────────────────────────────

/**
 * @brief How a reservoir's drain (spillway) column may be used.
 *
 * - `free` (0, default): the drain is a controlled outlet usable at any
 *   storage level, up to `spillway_capacity` (the historical behaviour).
 * - `overflow` (1): the drain models an uncontrolled overflow spillway.
 *   The storage is capped at `spill_crest` and the drain of block `b` is
 *   bounded by the convex hull of the overflow law
 *   `spill = 0 below the crest`:
 *   `drain_b · (crest_b − L_b) ≤ Q · (e_b − L_b)`, with `Q` the spillway
 *   capacity and `L_b` the lower bound of `e_b`.  No cost is added.
 *   See docs/formulation/mathematical-formulation.md ("Overflow-only
 *   spill") for the exactness argument.
 * - `overflow_mip` (2): the exact law with a binary `y_b` per block:
 *   `drain_b ≤ Q · y_b`, `e_b ≥ L_b + (crest_b − L_b) · y_b` — spill only
 *   at the crest.  Its LP relaxation is exactly the `overflow` hull, so
 *   `overflow` is the ideal LP of this disjunction.  Makes the LP a MIP:
 *   meant for monolithic / unit-commitment runs, not SDDP.
 */
enum class SpillMode : uint8_t
{
  free = 0,  ///< Drain usable at any level (legacy default)
  overflow = 1,  ///< Drain only through the overflow hull at the crest
  overflow_mip = 2,  ///< Exact overflow law with one binary per block
};

inline constexpr auto spill_mode_entries = std::to_array<EnumEntry<SpillMode>>({
    {.name = "free", .value = SpillMode::free},
    {.name = "overflow", .value = SpillMode::overflow},
    {.name = "overflow_mip", .value = SpillMode::overflow_mip},
});

[[nodiscard]] constexpr auto enum_entries(SpillMode /*tag*/) noexcept
{
  return std::span {spill_mode_entries};
}

// ─── SpillProfile ───────────────────────────────────────────────────────────

/**
 * @brief How a reservoir's own spill may vary over the blocks of a stage.
 *
 * Applies to the spill works of the reservoir (its drain, the drain of its
 * junction, its spill waterways; the set of spill_om_cost.hpp).
 *
 * - `automatic` ("auto", default): `uniform` on a non-chronological stage,
 *   `free` on a chronological one.  The blocks of a non-chronological
 *   stage have no order in time, so a spill placed in chosen blocks has no
 *   meaning (PLP spills one flow per stage).  A `daily_cycle` reservoir
 *   is `free` too: its blocks are the hours of a typical day, and it may
 *   spill at night what the day can use.  So is a reservoir whose
 *   usable volume in the stage cannot absorb the change of its inflow
 *   between blocks: one spill flow would have no solution.
 * - `uniform`: one spill flow [m³/s] in every block, on every stage.
 * - `free`: one independent spill per block.
 *
 * One flow per stage applies only to a reservoir with a state variable.
 * Without one (`daily_cycle`, or `use_state_variable = false`) the level
 * closes inside the stage and the spill is `free` under every profile.
 *
 * The overflow spill modes (`SpillMode`) are laws of each block: the
 * reservoir drain stays per block under them.
 */
enum class SpillProfile : uint8_t
{
  automatic = 0,
  uniform = 1,
  free = 2,
};

inline constexpr auto spill_profile_entries =
    std::to_array<EnumEntry<SpillProfile>>({
        {.name = "auto", .value = SpillProfile::automatic},
        {.name = "uniform", .value = SpillProfile::uniform},
        {.name = "free", .value = SpillProfile::free},
    });

[[nodiscard]] constexpr auto enum_entries(SpillProfile /*tag*/) noexcept
{
  return std::span {spill_profile_entries};
}

/// `Reservoir.periodic_bounds`: one name for every stage, or one per active
/// stage (the same form as `cycle_close`).
using PeriodicBoundsSched = CycleCloseSched;
using OptPeriodicBoundsSched = OptCycleCloseSched;

// ─── PeriodicBounds ─────────────────────────────────────────────────────────

/**
 * @brief Cycles of a periodic stage that hold the volume limits of a
 *        reservoir with a state variable (`periodic_storage`).
 *
 * The stage repeats one typical cycle (a day) n times, so the level moves
 * by the same amount in each cycle and is linear in the cycle number.
 *
 * - `first_last` ("first_last"): the limits hold on the first and on the
 *   last cycle, so on all of them.
 * - `last` ("last", default): they hold on the last cycle only; the
 *   stage-end level always keeps its own limits.  A reservoir that starts the
 * stage full can only make room on the first cycle by a release repeated on all
 * n cycles, which gives its water a large negative value.  The first cycle may
 * leave the limits by no more than its own swing inside the cycle. With
 * `first_last` it has to, and the cuts carry that value.
 * - `none` ("none"): only the stage start and end levels keep the limits,
 *   as when the blocks are not chronological; the levels inside the stage
 *   are free.
 *
 * `Reservoir.periodic_bounds` sets it per reservoir and per stage.
 *
 * The overflow spill modes (`SpillMode`) read the level of the same cycle
 * (`none`: the stage-end level).
 */
enum class PeriodicBounds : uint8_t
{
  first_last = 0,
  last = 1,
  none = 2,
};

inline constexpr auto periodic_bounds_entries =
    std::to_array<EnumEntry<PeriodicBounds>>({
        {.name = "first_last", .value = PeriodicBounds::first_last},
        {.name = "last", .value = PeriodicBounds::last},
        {.name = "none", .value = PeriodicBounds::none},
    });

[[nodiscard]] constexpr auto enum_entries(PeriodicBounds /*tag*/) noexcept
{
  return std::span {periodic_bounds_entries};
}

/// `Reservoir.periodic_bounds` at the active stage of position
/// @p stage_index: `nullopt` when unset there (the model option applies) or
/// when the name is not valid (`validate_planning` reports it).
[[nodiscard]] inline std::optional<PeriodicBounds> periodic_bounds_at(
    const OptPeriodicBoundsSched& sched, std::size_t stage_index) noexcept
{
  const auto name = cycle_close_name_at(sched, stage_index);
  if (name.empty()) {
    return std::nullopt;
  }
  return enum_from_name<PeriodicBounds>(name);
}

// ─── DischargeLimitScope ────────────────────────────────────────────────────

/**
 * @brief Which flow a `ReservoirDischargeLimit` caps.
 *
 * - `turbine` (0, default): the per-block flow of the referenced waterway
 *   or turbine (`flow_b − slope · efin ≤ intercept`), the historical
 *   behaviour.  The reservoir's drain (spill) is NOT capped.
 * - `net_drawdown` (1): the stage-average net storage drawdown rate
 *   `qe = Σ_b (dur_b / dur_stage) · (extraction_b + drain_b)`, i.e.
 *   turbine + spill + every other release net of the arrivals — PLP's
 *   `qe` of `genpdralco.f`.  `qe − slope · efin ≤ intercept`.  Spill can
 *   no longer bypass the cap.
 * - `net_rise` (2): the opposite, the net storage rise rate `−qe`
 *   (arrivals net of every release).  Limits how fast the reservoir fills.
 */
enum class DischargeLimitScope : uint8_t
{
  turbine = 0,  ///< Cap the waterway / turbine flow per block (legacy)
  net_drawdown = 1,  ///< Cap the net drawdown (PLP `qe`)
  net_rise = 2,  ///< Cap the net rise (`−qe`)
};

inline constexpr auto discharge_limit_scope_entries =
    std::to_array<EnumEntry<DischargeLimitScope>>({
        {.name = "turbine", .value = DischargeLimitScope::turbine},
        {.name = "net_drawdown", .value = DischargeLimitScope::net_drawdown},
        {.name = "net_rise", .value = DischargeLimitScope::net_rise},
    });

[[nodiscard]] constexpr auto enum_entries(DischargeLimitScope /*tag*/) noexcept
{
  return std::span {discharge_limit_scope_entries};
}

// ─── DischargeLimitPeriod ───────────────────────────────────────────────────

/**
 * @brief Over which time a `ReservoirDischargeLimit` holds.
 *
 * - `stage` (0, default): the rows of `DischargeLimitScope` as they are,
 *   every block for `turbine` and the stage mean for `net_drawdown` and
 *   `net_rise`.
 * - `day` (1): the mean of each day, one row per window of
 *   `day_windows.hpp` (the stage mean on a stage of load blocks).
 * - `block` (2): every block, for example a limit in hm³/h or cm/h.  The
 *   row is on the flow of the block, which does not depend on the block
 *   before it, so it holds in the three kinds of stage and needs no value
 *   from the previous stage or phase.
 */
enum class DischargeLimitPeriod : uint8_t
{
  stage = 0,  ///< Rows of the scope (default)
  day = 1,  ///< Mean flow of each day
  block = 2,  ///< Flow of each block
};

inline constexpr auto discharge_limit_period_entries =
    std::to_array<EnumEntry<DischargeLimitPeriod>>({
        {.name = "stage", .value = DischargeLimitPeriod::stage},
        {.name = "day", .value = DischargeLimitPeriod::day},
        {.name = "block", .value = DischargeLimitPeriod::block},
    });

[[nodiscard]] constexpr auto enum_entries(DischargeLimitPeriod /*tag*/) noexcept
{
  return std::span {discharge_limit_period_entries};
}

// ─── ProductionFactorMode ───────────────────────────────────────────────────

/**
 * @brief How a `ReservoirProductionFactor` curve `pf(V)` enters the
 *        turbine conversion row `gen = eff · pf · q`
 *        (`model_options.production_factor_mode`).
 *
 * - `fixed`: the coefficient stays the turbine's `production_factor`
 *   (no volume dependence; `update_lp` leaves it alone).
 * - `iterative` (default): successive linearisation.  `update_lp` sets
 *   `pf(V0)` with `V0 = (vini + vfin) / 2` of the last solve; within one
 *   LP the factor is constant, so stored water carries no head value.
 * - `taylor`: first-order Taylor plane of the bilinear `pf(V) · q` at
 *   the operating point `(V0, q0)` of the last solve, written into the
 *   same conversion row on the existing reservoir volume columns:
 *   `gen ≤ eff·pf(V0)·q + eff·pf'(V0)·q0·(V − V0)` with
 *   `V = (eini + efin) / 2`, plus the guard row `gen ≤ eff·pf_max·q`.
 *   Stored water gets the marginal head value `eff·pf'(V0)·q0`.
 * - `stage_start`: like `iterative`, with `V0 = vini`, the volume at the
 *   start of the stage in the current pass (PLP's `Rendim`,
 *   `plp-rendim.f`, evaluated at `VolIni`).
 */
enum class ProductionFactorMode : uint8_t
{
  fixed = 0,
  iterative = 1,
  taylor = 2,
  stage_start = 3,
};

inline constexpr auto production_factor_mode_entries =
    std::to_array<EnumEntry<ProductionFactorMode>>({
        {.name = "fixed", .value = ProductionFactorMode::fixed},
        {.name = "iterative", .value = ProductionFactorMode::iterative},
        {.name = "taylor", .value = ProductionFactorMode::taylor},
        {.name = "stage_start", .value = ProductionFactorMode::stage_start},
    });

[[nodiscard]] constexpr auto enum_entries(ProductionFactorMode /*tag*/) noexcept
{
  return std::span {production_factor_mode_entries};
}

// ─── StorageEcostMode ───────────────────────────────────────────────────────

/**
 * @brief How a storage element's `ecost` ($/stored-unit) enters the
 *        objective.
 *
 * - `per_block` (0): every block's energy column carries `ecost`, so a
 *   stage of N blocks charges N times the held stock (a holding cost per
 *   block).  The historical behaviour and still the default of Reservoir,
 *   Battery and the other storages.
 * - `per_stage` (1): only the stage-end stock (the `efin` column) carries
 *   `ecost`, once per stage — PLP's `FVol · EconInvernCosto` on the
 *   stage-final Maule Invernada economy volume (genpdmaule.f:529).  The
 *   default of VolumeRight.
 */
enum class StorageEcostMode : uint8_t
{
  per_block = 0,  ///< ecost on every block's energy column (legacy)
  per_stage = 1,  ///< ecost once per stage on the stage-end stock
};

inline constexpr auto storage_ecost_mode_entries =
    std::to_array<EnumEntry<StorageEcostMode>>({
        {.name = "per_block", .value = StorageEcostMode::per_block},
        {.name = "per_stage", .value = StorageEcostMode::per_stage},
    });

[[nodiscard]] constexpr auto enum_entries(StorageEcostMode /*tag*/) noexcept
{
  return std::span {storage_ecost_mode_entries};
}

// ─── ResetDebitMode ─────────────────────────────────────────────────────────

/**
 * @brief How a VolumeRight's `reset_debit_right` state is counted in the
 *        reset row `reset_debit`.
 *
 * - `spent` (0, default): the debit right is an UP-COUNTER of early
 *   spending g (reset to 0); the row is `eini + g = provision`.
 * - `remaining` (1): the debit right is a REMAINING allowance
 *   a = A − g (reset to A, its `emax`); the row is
 *   `eini − a = provision − A`, the same feasible set as `spent` under
 *   the substitution g = A − a.  The remaining form has the reservoir
 *   sign (more state = more future value) in SDDP cuts.
 */
enum class ResetDebitMode : uint8_t
{
  spent = 0,  ///< debit state = early spending (up-counter, legacy)
  remaining = 1,  ///< debit state = remaining allowance A − spending
};

inline constexpr auto reset_debit_mode_entries =
    std::to_array<EnumEntry<ResetDebitMode>>({
        {.name = "spent", .value = ResetDebitMode::spent},
        {.name = "remaining", .value = ResetDebitMode::remaining},
    });

[[nodiscard]] constexpr auto enum_entries(ResetDebitMode /*tag*/) noexcept
{
  return std::span {reset_debit_mode_entries};
}

}  // namespace gtopt
