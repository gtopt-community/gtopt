/**
 * @file      reservoir.hpp
 * @brief     Defines the Reservoir structure representing a water reservoir
 * @date      Wed Jul 30 23:11:55 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This file defines the `gtopt::Reservoir` structure, which models a water
 * reservoir within a hydro-thermal power system. A reservoir stores water
 * that drives turbines, subject to volume limits, spill constraints, and
 * evaporation losses.
 *
 * ### Unit conventions
 * - Volume fields (`emin`, `emax`, `eini`, `efin`, `capacity`): **hm³**
 *   (cubic hectometre = 10⁶ m³).  Legacy comments may say "dam³"
 *   but the actual unit is hm³, as demonstrated by
 *   `flow_conversion_rate = 0.0036`: `3600 m³ / 10⁶ = 0.0036`.
 * - Flow fields (`spillway_capacity`, `fmin`, `fmax`): **m³/s**
 * - The default `flow_conversion_rate = 0.0036` converts m³/s × h → hm³:
 *   `volume = 0.0036 × flow_m3s × duration_h`
 *
 * ### Scaling
 * LP variable scaling for reservoir energy/volume variables is controlled via
 * `PlanningOptions::variable_scales`.  No per-element `energy_scale` field is
 * exposed — use the `variable_scales` option array instead:
 * ```json
 * "variable_scales": [
 *   {"class_name": "Reservoir", "variable": "energy", "uid": 1, "scale": 1000}
 * ]
 * ```
 *
 * ### JSON Example
 * ```json
 * {
 *   "uid": 1,
 *   "name": "res1",
 *   "junction": "j1",
 *   "emin": 100,
 *   "emax": 5000,
 *   "eini": 2500
 * }
 * ```
 *
 * Fields that accept a `number/array/string` value can hold:
 * - A scalar constant
 * - A 1-D inline array indexed by `[stage]`
 * - A filename string referencing a Parquet/CSV schedule in
 *   `input_directory/Reservoir/`
 */

#pragma once

#include <array>

#include <gtopt/cycle_close.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>
#include <gtopt/reservoir_discharge_limit.hpp>
#include <gtopt/reservoir_enums.hpp>
#include <gtopt/reservoir_production_factor.hpp>
#include <gtopt/reservoir_seepage.hpp>
#include <gtopt/water_travel_mode.hpp>

namespace gtopt
{

/**
 * @brief Water reservoir in a hydro cascade system
 *
 * The reservoir accumulates and releases water between time blocks. The
 * volume balance per block is:
 *
 * ```text
 * V[t+1] = V[t] × (1 − annual_standing_loss/8760 × duration)
 *        + flow_conversion_rate × (inflows − outflows) × duration
 * ```
 *
 * where inflows/outflows include waterway flows, turbine discharges, natural
 * inflows (Flow), and seepage (ReservoirSeepage).
 *
 * @see Junction for the hydraulic node the reservoir is attached to
 * @see ReservoirLP for the LP formulation
 */
struct Reservoir
{
  /// Canonical class-name constant used in LP row labels and config
  /// fields like `VariableScale::class_name`.  Single source of truth —
  /// `ReservoirLP` exposes no separate `ClassName` member; callers
  /// reach the constant via `Reservoir::class_name` directly (or
  /// `ReservoirLP::Element::class_name` in generic contexts).
  static constexpr LPClassName class_name {"Reservoir"};

  /// @name Default physical constants
  /// @{
  static constexpr Real default_flow_conversion_rate =
      0.0036;  ///< [hm³/(m³/s·h)]
  /// Legacy energy factor [MWh/hm³] of the reservoir's water-value dual
  /// hint (`water_value_hint` unset); kept so the balance-row scaling of
  /// existing cases does not change with the energy-factor fill.
  static constexpr Real default_mean_production_factor = 5.0;
  /// Energy-equivalent ceiling [USD/MWh] of the GLOBAL spill O&M cost:
  /// `model_options.spill_om_cost` is capped per reservoir at
  /// `spill_om_max_energy_cost × E_chain / 0.0036` [USD per physical hm³],
  /// `E_chain` the downstream chain [MW/(m³/s)] (no cap when no plant lies
  /// downstream).
  static constexpr Real spill_om_max_energy_cost = 0.01;
  /// @}

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)
  OptName type {};  ///< Optional element type/category tag
  OptName description {};  ///< Optional free-text description (e.g. conversion
                           ///< provenance)

  SingleId junction {unknown_uid};  ///< ID of the associated hydraulic junction

  /// Optional downstream junction for spill routing.  When set, the
  /// reservoir's drain (spillway) variable is also added with coefficient
  /// `+1.0` (m³/s as inflow) to that junction's balance row, so spilled
  /// water flows downstream instead of vanishing.  Mirrors PLP's `qv` chain
  /// where the vertimiento variable appears in BOTH the source reservoir's
  /// balance AND the downstream junction's balance (PLP `SerVer` field in
  /// `plpcnfce.dat`).  When unset (default), drain depletes storage only —
  /// matches the behaviour for reservoirs whose `SerVer = 0` (spill to sea).
  OptSingleId spill_junction {};

  OptReal spillway_capacity {};  ///< Maximum uncontrolled spill capacity
                                 ///< [m³/s].  When unset, ``StorageLP``
                                 ///< falls back to ``+DblMax`` (clamped to
                                 ///< solver +inf at flatten time), so the
                                 ///< drain teleport is unbounded.
  OptReal spillway_cost {};  ///< Penalty cost per unit of spillway flow
                             ///< [$/(m³/s)/h] — applied via
                             ///< CostHelper::block_ecost(...) on the drain
                             ///< column (m³/s), so the LP pays
                             ///< ``spillway_cost · q · duration`` per block.
                             ///< Same unit convention as ``Waterway.fcost``.
  /// Spill operation & maintenance cost [USD/hm³] of this reservoir's OWN
  /// spill (operating / maintaining / cleaning the spill gates and the
  /// spill tunnel).  Priced per spilled volume, not an opportunity cost.
  /// Added on top of any user cost on every column that carries the
  /// reservoir's spill: the storage drain (``spillway_cost``), the drain
  /// of the reservoir's junction and its spill waterways (``_ver`` /
  /// ``Vert_`` / ``type = "spill"``; see spill_om_cost.hpp).  Unset: the
  /// global ``model_options.spill_om_cost`` (default 1 USD/hm³), capped so
  /// its energy equivalent stays below ``spill_om_max_energy_cost``.  An
  /// explicit value (0 disables) is used as given, never capped.
  OptReal spill_om_cost {};

  /// Use of the drain (spillway) column: `"free"` (drain usable at any
  /// storage level, up to `spillway_capacity`) or `"overflow"` (an
  /// uncontrolled overflow spillway: storage capped at `spill_crest`,
  /// drain bounded by the convex hull of "no spill below the crest";
  /// no cost added).  Unset: `model_options.reservoir_spill_mode`
  /// (default `"free"`).  See `SpillMode`.
  OptName spill_mode {};
  /// Spill over the blocks of a stage: `"auto"` (uniform on a
  /// non-chronological stage, free on a chronological one and for a
  /// `daily_cycle` reservoir), `"uniform"` or
  /// `"free"`.  Unset: `model_options.reservoir_spill_profile`.  Always
  /// free without a state variable.  See `SpillProfile`.
  OptName spill_profile {};
  /// Storage level [hm³] at which the overflow spillway starts to
  /// discharge (`spill_mode = "overflow"` only).  Unset: the block's
  /// `emax`.  A crest below `emax` also caps the storage at the crest
  /// (water above it would spill).  PLP: `VolReb` of `plpvrebemb.dat`.
  OptReal spill_crest {};

  OptTRealFieldSched capacity {};  ///< Total usable storage capacity [hm³]
  OptTRealFieldSched
      annual_standing_loss {};  ///< Annual fractional evaporation/seepage
                                ///< loss [p.u./year]
  /// PHYSICAL floor vmin [hm³]: the lowest volume the reservoir can
  /// reach (e.g. the intake level the turbines need); PLP's `vmin`
  /// (plpcnfce), overwritten per stage by plpmanem.  Per-(stage, block);
  /// accepts a scalar (broadcasts), a 2-D nested array, or a file-backed
  /// schedule.  Under `strict_storage_emin = true` (default) it is a hard
  /// column bound of sini, every block and the stage end; no slack ever
  /// relaxes it (the `efin` slack is capped at `efin − vmin`).
  /// `strict_storage_emin = false` drops it in every stage but the last
  /// (iteration-0 relaxation, not physical).
  OptTBRealFieldSched emin {};
  OptTBRealFieldSched emax {};  ///< Maximum allowed stored volume [hm³] —
                                ///< same shapes as ``emin``.
  OptTBRealFieldSched
      ecost {};  ///< Shadow cost of stored water (water value) [$/hm³]
                 ///< per-(stage, block); accepts a scalar (broadcasts),
                 ///< a 2-D nested array, or a file-backed schedule.
  OptReal eini {};  ///< Initial stored volume at start of horizon [hm³].
                    ///< Sets an equality constraint vol_start = eini in the
                    ///< first stage of the first phase only.
  /// END-OF-HORIZON TARGET vfin [hm³] (physical floor vs end-of-horizon
  /// target: `emin` is the floor, `efin` the target).  Sets a >= row
  /// `vol_end >= efin` in the last stage of the last phase (not an
  /// equality).  `efin >= vmin` (the last block's `emin`) is an input
  /// invariant: a lower `efin` is treated as vmin (validate_planning
  /// warns).
  OptReal efin {};
  OptReal efin_cost {};  ///< Penalty cost per unit of `efin` shortfall
                         ///< [$/hm³].  When set (and > 0), the hard
                         ///< ``vol_end >= efin`` row becomes soft:
                         ///< ``vol_end + slack >= efin`` with `slack`
                         ///< priced at `efin_cost` in the objective.
                         ///< This mirrors PLP's per-stage rebalse-cost
                         ///< slack on the end-of-horizon volume target,
                         ///< letting the LP miss `efin` at a cost rather
                         ///< than going infeasible when upstream Benders
                         ///< cuts have clamped `sini` below what one
                         ///< stage of inflows can recover.  Without this
                         ///< field, ``efin`` is enforced as a hard >=
                         ///< constraint (the historical behaviour).  The
                         ///< slack is capped at ``max(0, efin − vmin)``:
                         ///< the target may be missed, the physical
                         ///< floor ``emin`` never.
  OptName efin_mode {};  ///< "hard" | "soft" (#1104); unset: soft
                         ///< when efin_cost > 0, else hard

  /// Energy-equivalent factor [MWh/hm³]: the electricity the released
  /// water still produces on its way to the sink.  Prices the SDDP
  /// elastic slack (VOLL = `demand_fail_cost` × factor, $/hm³) and
  /// picks the LP energy scale (`energy_scale_mode = energy`).  Unset:
  /// validation fills it from the downstream hydro chain (sum of the
  /// average production factor of every plant the water passes through,
  /// largest branch at a split; see `fill_energy_equivalent_factors`).
  /// The legacy JSON key `mean_production_factor` is a deprecated alias.
  OptReal energy_equivalent_factor {};
  OptTBRealFieldSched
      soft_emin {};  ///< Soft minimum volume [hm³] — per-(stage, block);
                     ///< accepts a scalar (broadcasts), a 2-D nested
                     ///< array, or a file-backed schedule.
                     ///< Creates a penalized constraint: efin + slack >=
                     ///< soft_emin, where the slack variable has a penalty cost
                     ///< (soft_emin_cost) in the objective.  Unlike emin (a
                     ///< hard variable bound), this allows the volume to drop
                     ///< below the threshold at a cost.  Corresponds to PLP's
                     ///< plpminembh.dat "holgura" (slack) constraint.
  OptTBRealFieldSched
      soft_emin_cost {};  ///< Penalty cost per unit of soft_emin
                          ///< violation [$/hm³] — per-(stage, block).
                          ///< Applied to the slack variable that relaxes
                          ///< the soft_emin constraint.  Must be > 0 for
                          ///< the constraint to be active.

  /// emin ramp from eini (emin_ramp.hpp): `none` (default: the
  /// `model_options.emin_ramp` value, else none) or `from_eini`.  With
  /// `strict_storage_emin = true` and `eini` below `emin`, the hard floor
  /// of each block becomes `min(emin, ramp level)`: the level the
  /// reservoir can deliver, rising from `eini` until it reaches `emin`.
  /// No penalty, no slack.  Requires `eini`.
  OptName emin_ramp {};
  /// Growth of the ramp level: `rate` (`eini + emin_ramp_rate · hours`)
  /// or `inflow` (`eini` + the scenario-minimum exogenous inflow of the
  /// reservoir's junction minus its mandatory outflows: waterway `fmin`
  /// and seepage).  Unset: `rate` when `emin_ramp_rate` is set, else
  /// `inflow`.
  OptName emin_ramp_mode {};
  /// Ramp rate of mode `rate` [hm³/h] (> 0).
  OptReal emin_ramp_rate {};

  OptReal fmin {};  ///< Minimum net flow into the reservoir junction [m³/s].
                    ///< When unset, ``ReservoirLP::add_to_lp`` falls back to
                    ///< ``-DblMax`` (clamped to solver -inf at flatten time).
  OptReal fmax {};  ///< Maximum net flow into the reservoir junction [m³/s].
                    ///< When unset, ``ReservoirLP::add_to_lp`` falls back to
                    ///< ``+DblMax`` (clamped to solver +inf at flatten time).

  OptReal flow_conversion_rate {
      default_flow_conversion_rate};  ///< Converts m³/s × hours into hm³
                                      ///< [hm³/(m³/s·h)]

  /// Whether to propagate volume state across stage/phase boundaries via
  /// StateVariables (SDDP-style coupling). When true (the default for
  /// reservoirs), the final volume of one phase is carried over as the initial
  /// volume of the next. When false, an efin==eini constraint is added to close
  /// each phase independently.
  OptBool use_state_variable {};

  /// Enable PLP-style daily cycle operation (see Battery::daily_cycle).
  /// Default for reservoirs is false (disabled); can be enabled explicitly
  /// for small reservoirs that operate on a daily cycle.  With `eini`,
  /// every stage starts and ends at that volume (limited to the band of
  /// the stage); without it the level of each stage is free.  The
  /// reservoir is not a state: cuts do not carry a coefficient on it.
  OptBool daily_cycle {};

  /// Form of the per-stage `storage_close` row of a reservoir without a
  /// state variable (`daily_cycle`, or `use_state_variable = false`):
  /// `equal` (default), `le` or `none` (see Battery::cycle_close and
  /// cycle_close.hpp).
  OptCycleCloseSched cycle_close {};

  /// Cycles of a periodic stage that hold the volume limits of this reservoir
  /// (`periodic_storage`, state variable): `first_last`, `last` or
  /// `none`.  One name, or one per active stage ("" = the model option).
  /// Unset: `model_options.reservoir_periodic_bounds`.  See `PeriodicBounds`.
  OptPeriodicBoundsSched periodic_bounds {};

  /// Point-stage storage integration rule of this element (`block` = `cc` |
  /// `trapezoid` | `lg4` | `lg6` | `lg4_pos` | `lg6_pos`); unset: the
  /// per-type / global model option (see ModelOptions).
  OptName storage_integration {};

  // ── Inline reservoir constraints (optional) ───────────────────────────
  // These can be defined here instead of in separate system-level arrays.
  // During expand_reservoir_constraints(), embedded entries are extracted
  // into the flat System arrays with auto-generated uids and the
  // reservoir field set from the parent.

  /// Inline seepage definitions for this reservoir.
  /// Each entry needs only `waterway` (and optionally slope/constant/segments);
  /// `reservoir` is set automatically from this reservoir's uid.
  Array<ReservoirSeepage> seepage {};

  /// Inline discharge limit definitions for this reservoir.
  /// Each entry needs only `waterway` and `segments`;
  /// `reservoir` is set automatically.
  Array<ReservoirDischargeLimit> discharge_limit {};

  /// Inline production factor definitions for this reservoir.
  /// Each entry needs only `turbine` and `segments`;
  /// `reservoir` is set automatically.
  Array<ReservoirProductionFactor> production_factor {};

  /// Expected magnitude of the reservoir's water value `|dual|` [$/hm³]
  /// (e.g. from PLP boundary cuts).  Only used when
  /// `lp_matrix_options.water_dual_target > 0`: the energy-balance row is
  /// multiplied post-equilibration by `c = expected|y_LP| / target` so its LP
  /// dual lands near the target.  Unset = VOLL (`demand_fail_cost`) × 5
  /// MWh/hm³.
  OptReal water_value_hint {};
  /// Explicit post-equilibration row factor `c` for the energy-balance row
  /// (overrides `water_value_hint` / auto).  LP dual becomes `y_LP / c`;
  /// physical duals, cuts and outputs are unchanged.  Unset/1 = off.
  OptReal dual_scale {};

  /// Optional geographic position, WGS84 decimal degrees (EPSG:4326).
  /// Pure metadata for maps and exports: never read by the LP.
  OptReal lat {};  ///< Latitude [deg], -90..90 (north positive)
  OptReal lon {};  ///< Longitude [deg], -180..180 (east positive)

  /// @name Water travel time of the spill (`spill_junction`)
  /// Same model as `Waterway.travel_time` (water_travel_mode.hpp): the
  /// water spilled at this reservoir reaches `spill_junction`
  /// `spill_travel_time` hours later.  Needs `spill_junction`.
  /// @{
  OptReal spill_travel_time {};  ///< Travel time to `spill_junction` [h]
  OptName spill_travel_mode {};  ///< `none` / `lag` / `buffer`
  OptInt spill_travel_buffers {};  ///< Buffers of the `buffer` mode (1..8)
  OptReal spill_initial_transit_flow {};  ///< Steady spill before t = 0
                                          ///< [m³/s]
  /// @}

  /// Cyclic window [h] inside a closing stage (no state variable): the
  /// volume at every window boundary returns to the stage start volume,
  /// e.g. 24 = one cycle per day inside a chronological week
  /// (StorageOptions::cycle_window_hours).  Unset / 0 = stage close only.
  OptReal cycle_window {};

  /// Documents that the reservoir has NO spill route on purpose (no
  /// spillway / storage drain, no spill waterway): the text is the
  /// reason, e.g. a natural lake that cannot fill.  Pure metadata, never
  /// read by the LP (byte-identical LP with or without it); hydro checks
  /// (`gtopt-net hydro-check`, `reservoir_spill`) report such a reservoir
  /// as an intentional design (info) instead of a modelling gap.  Unset
  /// or empty = no statement (a missing spill route is flagged).
  OptName no_spill_reason {};

  /// Travel-time fields of the spill link.
  [[nodiscard]] constexpr WaterTravelFields spill_water_travel() const noexcept
  {
    return {
        .travel_time = spill_travel_time,
        .travel_mode = spill_travel_mode,
        .travel_buffers = spill_travel_buffers,
        .initial_transit_flow = spill_initial_transit_flow,
    };
  }
  /// Internal, not part of the JSON contract: ceiling [USD/hm³] of the
  /// global `spill_om_cost` for this reservoir [USD per physical hm³],
  /// filled by validation (`fill_energy_equivalent_factors`) as
  /// `spill_om_max_energy_cost × E_chain / 0.0036`, E_chain [MW/(m³/s)] =
  /// (explicit `energy_equivalent_factor` or the downstream-chain value)
  /// × `flow_conversion_rate`, so it does not depend on the volume unit.  0 =
  /// no energy downstream (no cap); unset = not validated (no cap).
  OptReal spill_om_cost_cap {};
};

}  // namespace gtopt
