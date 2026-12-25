/**
 * @file      battery.hpp
 * @brief     Header for battery energy storage components
 * @date      Wed Apr  2 01:40:47 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines data structures for representing battery energy storage
 * systems (BESS) in power system planning models. A battery stores and
 * releases electrical energy between time blocks, subject to capacity and
 * efficiency constraints. It is coupled to the electrical network through a
 * Converter that links it to a discharge Generator and a charge Demand.
 *
 * ### Standalone battery (unified definition)
 *
 * When the optional `bus` field is set (without `source_generator`), the
 * system automatically generates the associated Generator (discharge path),
 * Demand (charge path), and Converter during preprocessing — no separate
 * elements are needed.  Both charge and discharge connect to the same
 * external bus:
 *
 * ```json
 * {
 *   "uid": 1,
 *   "name": "bess1",
 *   "bus": 3,
 *   "input_efficiency": 0.95,
 *   "output_efficiency": 0.95,
 *   "emin": 0,
 *   "emax": 100,
 *   "capacity": 100,
 *   "pmax_charge": 60,
 *   "pmax_discharge": 60,
 *   "discharge_cost": 0
 * }
 * ```
 *
 * ### Generation-coupled battery (hybrid / behind-the-meter)
 *
 * When both `bus` and `source_generator` are set, the battery is in
 * *generation-coupled* mode: the `source_generator` directly feeds the
 * battery charge path through an auto-created internal bus.
 * `System::expand_batteries()` will:
 *  - Create an internal bus (name = battery.name + "_int_bus")
 *  - Connect the discharge Generator to the external `bus`
 *  - Connect the charge Demand to the internal bus
 *  - Set the `source_generator`'s bus to the internal bus
 *
 * The `source_generator` should have no `bus` set, or its `bus` will be
 * overwritten with the internal bus.
 *
 * ```json
 * {
 *   "uid": 1,
 *   "name": "bess1",
 *   "bus": 3,
 *   "source_generator": "solar1",
 *   "input_efficiency": 0.95,
 *   "output_efficiency": 0.95,
 *   "emin": 0,
 *   "emax": 100,
 *   "capacity": 100,
 *   "pmax_charge": 60,
 *   "pmax_discharge": 60,
 *   "discharge_cost": 0
 * }
 * ```
 *
 * ### Traditional multi-element definition
 *
 * Without the `bus` field, a separate Converter, Generator, and Demand must
 * be defined manually to couple the battery to the electrical network:
 *
 * ```json
 * {
 *   "uid": 1,
 *   "name": "bess1",
 *   "input_efficiency": 0.95,
 *   "output_efficiency": 0.95,
 *   "emin": 0,
 *   "emax": 100,
 *   "capacity": 100
 * }
 * ```
 *
 * Fields that accept a `number/array/string` value can hold:
 * - A scalar constant
 * - A 1-D inline array indexed by `[stage]`
 * - A filename string referencing a Parquet/CSV schedule in
 *   `input_directory/Battery/`
 */

#pragma once

#include <optional>

#include <gtopt/cycle_close.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>

namespace gtopt
{
/**
 * @struct Battery
 * @brief Represents a battery energy storage system (BESS)
 *
 * @details A battery can charge (absorb energy) and discharge (deliver
 * energy) within its operational constraints. The state of charge (SoC)
 * is tracked between time blocks, accounting for round-trip efficiency
 * losses.
 *
 * The energy balance per block is:
 *
 * ```text
 * SoC[t+1] = SoC[t] × (1 − annual_standing_loss/8760 × Δt) + input_efficiency ×
 * charge − discharge / output_efficiency
 * ```
 *
 * When `annual_standing_loss` is unset the planning-wide default
 * `model_options.battery_annual_standing_loss` applies — 0.24 p.u./year
 * (2 %/month, lithium-ion cell; see
 * `PlanningOptionsLP::default_battery_annual_standing_loss`).  An explicit
 * value, including 0, always wins.
 *
 * When the `bus` field is set, `System::expand_batteries()` auto-generates
 * the corresponding Generator, Demand, and Converter elements so the user
 * only needs to define a single Battery object.  This approach follows the
 * convention used by PyPSA `StorageUnit` and pandapower `storage`.
 *
 * When `source_generator` is also set, the battery operates in
 * *generation-coupled* mode: a dedicated internal bus is created for the
 * charge path so that the source generator feeds the battery directly.
 *
 * @see Converter for the generator/demand coupling
 * @see BatteryLP for the LP formulation
 */
struct Battery
{
  /// Canonical class-name constant used in LP row labels and config
  /// fields like `VariableScale::class_name`.  Single source of truth —
  /// `BatteryLP` exposes no separate `ClassName` member; callers reach
  /// the constant via `Battery::class_name` directly (or
  /// `BatteryLP::Element::class_name` in generic contexts).
  static constexpr LPClassName class_name {"Battery"};

  /// @name Default physical constants
  /// @{
  /// @}

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable battery name
  OptActive active {};  ///< Activation status (default: active)
  OptName
      type {};  ///< Optional battery type tag (e.g. "li-ion", "flow", "pumped")
  OptName description {};  ///< Optional free-text description (e.g. conversion
                           ///< provenance)

  /// External bus connection for the unified battery definition.
  /// When set, System::expand_batteries() auto-generates a discharge
  /// Generator, a charge Demand, and a linking Converter.
  OptSingleId bus {};
  /// Pricing node (Pnode) whose marginal cost values this element's
  /// energy (CEN "barra de transferencia", ERCOT settlement point).
  /// Unset: the connection `bus`.  Pure metadata: never read by the LP.
  OptSingleId pricing_node {};

  /// Optional reference to a co-located generator that directly charges the
  /// battery (generation-coupled / hybrid battery configuration).
  /// When set together with `bus`, expand_batteries() creates an internal
  /// bus so that:
  ///  - The discharge Generator connects to the external `bus`
  ///  - The charge Demand connects to the internal bus
  ///  - The source generator's bus is set to the internal bus
  /// The source generator's own `bus` field is overwritten.
  /// Without `source_generator` the battery is standalone: both charge
  /// and discharge connect to the same external `bus`.
  OptSingleId source_generator {};

  /// Optional co-located generator whose output bounds the charge
  /// (AC-coupled hybrid: the battery may charge only from its plant).
  /// The LP adds one ``battery_charge_source_<uid>`` row per block:
  /// ``charge[b] ≤ generation[b]`` of that generator.  Unlike
  /// `source_generator`, no bus is rewired: the plant keeps injecting
  /// into its own bus, the battery charges from its `bus`, and only the
  /// charged power is capped by the plant output in the same block
  /// (PLEXOS CRCA / PLP DCMod = 1 rows).  A generator that is inactive
  /// or not built in a block closes the charge there (charge ≤ 0).
  /// Requires flow_mode = split.
  OptSingleId charge_source {};

  OptTBRealFieldSched input_efficiency {};  ///< Charging efficiency [p.u.]
                                            ///< per-(stage, block).
  OptTBRealFieldSched output_efficiency {};  ///< Discharging efficiency [p.u.]
                                             ///< per-(stage, block).
  OptTRealFieldSched
      annual_standing_loss {};  ///< Annual self-discharge rate [p.u./year].
                                ///< Unset →
                                ///< `model_options.battery_annual_standing_loss`
                                ///< (default 0.24 = 2 %/month).

  OptTBRealFieldSched
      emin {};  ///< Minimum state of charge [MWh] — per-(stage, block).
                ///< Accepts a scalar (broadcast), a 2-D nested-array
                ///< ``[[block0, block1, ...], ...]`` indexed by stage and
                ///< block, or a file-backed schedule.  The 2-D form lets
                ///< UC.jl-style ``Last period minimum level`` tighten the
                ///< SoC bound on a single block (typically the last) of a
                ///< stage without affecting the others.
  OptTBRealFieldSched emax {};  ///< Maximum state of charge (usable capacity)
                                ///< [MWh] — per-(stage, block); see ``emin``
                                ///< for the accepted JSON / C++ shapes.
  OptTBRealFieldSched
      ecost {};  ///< Storage usage cost (penalty for SoC) [$/MWh] —
                 ///< per-(stage, block); accepts a scalar (broadcasts),
                 ///< a 2-D nested array, or a file-backed schedule.
  OptReal eini {};  ///< Initial state of charge [MWh].  Sets an equality
                    ///< constraint SoC_start = eini in the first stage of the
                    ///< first phase only.
  OptReal efin {};  ///< Minimum required terminal state of charge [MWh].
                    ///< Sets a >= constraint SoC_end >= efin in the last stage
                    ///< of the last phase (not an equality).
  OptReal efin_cost {};  ///< Penalty cost per unit of `efin` shortfall
                         ///< [$/MWh].  When set (and > 0) the hard
                         ///< ``SoC_end >= efin`` row becomes soft:
                         ///< ``SoC_end + slack >= efin`` with the slack
                         ///< priced at `efin_cost` in the objective.
                         ///< Mirrors the `Reservoir.efin_cost`
                         ///< mechanism (see storage_lp.hpp).  Mostly
                         ///< relevant for very large batteries / LNG-
                         ///< like seasonal storage; daily-cycle BESS
                         ///< typically leave it unset.
  OptName efin_mode {};  ///< "hard" | "soft" (#1104); unset: soft
                         ///< when efin_cost > 0, else hard

  OptTBRealFieldSched
      soft_emin {};  ///< Soft minimum SoC [MWh] — per-(stage, block);
                     ///< accepts a scalar (broadcasts), a 2-D nested
                     ///< array, or a file-backed schedule.  Creates a
                     ///< penalized constraint: efin + slack >= soft_emin.
                     ///< @see Reservoir::soft_emin for full documentation.
  OptTBRealFieldSched
      soft_emin_cost {};  ///< Penalty cost per unit of soft_emin
                          ///< violation [$/MWh] — per-(stage, block).

  OptTBRealFieldSched
      pmax_charge {};  ///< Max charging power [MW] (unified definition).
                       ///< Per-(stage, block); accepts scalar, 2-D
                       ///< ``[[block0, ...], ...]``, or file-backed.
                       ///< Forwarded to the synthetic charge ``Demand.lmax``
                       ///< by ``System::expand_batteries()``.
  OptTBRealFieldSched
      pmax_discharge {};  ///< Max discharging power [MW]
                          ///< per-(stage, block).  Forwarded to the
                          ///< synthetic discharge ``Generator.pmax``.
  OptTBRealFieldSched
      pmin_charge {};  ///< Minimum charging power [MW] per-(stage, block).
                       ///< Forwarded to the synthetic charge ``Demand.lmin``.
                       ///< By default a HARD floor every block; when
                       ///< ``Battery.commitment`` is set, the synthetic
                       ///< ``Converter`` gates the floor with a per-block
                       ///< binary so the bound only fires when the
                       ///< battery is actively charging.  Mirrors UC.jl
                       ///< ``Minimum charge rate (MW)`` and PLEXOS
                       ///< ``Battery.Min Charge Rate``.
  OptTBRealFieldSched
      pmin_discharge {};  ///< Minimum discharging power [MW] per-(stage,
                          ///< block).  HARD floor on the synthetic
                          ///< discharge ``Generator.pmin``; with
                          ///< ``commitment`` set it becomes the
                          ///< when-discharging ``Commitment.pmin`` of
                          ///< ``uc_<bat>_gen`` instead.  Mirrors
                          ///< UC.jl ``Minimum discharge rate (MW)`` and
                          ///< PLEXOS ``Battery.Min Generation``.
  OptTBRealFieldSched
      discharge_cost {};  ///< Per-MWh cost paid when discharging the
                          ///< battery (energy injected into the grid)
                          ///< [$/MWh] per-(stage, block).  Mirrors
                          ///< UC.jl ``Discharge cost ($/MW)`` and
                          ///< PLEXOS ``Battery.Generation Cost``.
                          ///< Forwarded to the synthetic discharge
                          ///< ``Generator.gcost`` (also TB) by
                          ///< ``System::expand_batteries()``.

  OptTBRealFieldSched charge_cost {};
  ///< Per-MWh cost paid when charging the battery [$/MWh]
  ///< per-(stage, block).  Mirrors UC.jl's per-hour ``Charge cost
  ///< ($/MW)`` and PLEXOS's battery charge cost.
  ///< Counterpart to ``discharge_cost``: ``discharge_cost`` prices
  ///< energy injected into the grid, ``charge_cost`` prices energy
  ///< absorbed from it.  Wired through ``System::expand_batteries()``
  ///< onto the synthetic charge-side Demand element as a negative
  ///< ``Demand.sink_price``: the sink column pays ``+charge_cost`` per
  ///< MWh charged, with no failure variable and no objective constant.
  ///< When unset (default), charging is free at the LP level (only the
  ///< discharge cost is paid).

  OptTRealFieldSched capacity {};  ///< Installed energy capacity [MWh]
  OptTRealFieldSched expcap {};  ///< Energy capacity per expansion module [MWh]
  OptTRealFieldSched
      expmod {};  ///< Maximum number of expansion modules [dimensionless]
  OptTRealFieldSched capmax {};  ///< Absolute maximum energy capacity [MWh]
  OptTRealFieldSched
      annual_capcost {};  ///< Annualized investment cost [$/MWh-year]
  OptTRealFieldSched
      annual_derating {};  ///< Annual capacity derating factor [p.u./year]
  OptBool integer_expmod {};  ///< Integer-constrain the expmod variable

  /// @name Annuity from overnight cost (per-candidate private rate)
  /// Used only when ``annual_capcost`` is unset: the LP charges
  /// ``annual_capcost = overnight_capcost × CRF(wacc, economic_life)``,
  /// CRF(r, n) = r(1+r)^n / ((1+r)^n − 1).  ``wacc`` unset → the social
  /// ``annual_discount_rate`` (the stage discount factors are never
  /// changed).  All unset (default) → today's LP.
  /// @{
  OptTRealFieldSched overnight_capcost {};  ///< Overnight investment cost
                                            ///< per unit of capacity [$/MWh]
  OptTRealFieldSched economic_life {};  ///< Annuity life [years]
  OptTRealFieldSched wacc {};  ///< Private discount rate of the annuity
                               ///< (WACC / hurdle rate) [p.u./year]
  /// Fixed O&M of the expansion capacity [$/unit-year], charged on the
  /// capacity built from this stage on, next to the annuity and with
  /// the same stage discounting.  Unset → no fixed O&M.
  OptTRealFieldSched fixed_om_cost {};
  /// @}

  /// Whether to propagate SoC state across stage/phase boundaries via
  /// StateVariables (SDDP-style coupling). When false (the default for
  /// batteries), each phase is solved independently with no state carry-over;
  /// an efin==eini constraint is added automatically to close each phase.
  OptBool use_state_variable {};

  /// Enable PLP-style daily cycle operation: block durations in the energy
  /// balance are scaled by 24/stage_duration so that emin/emax constraints
  /// represent a daily cycle regardless of the stage length. Implies
  /// decoupled stage/phase behaviour (use_state_variable forced false).
  /// Default for batteries is true (enabled); a long-duration / state
  /// battery (pumped hydro, large BESS carried across stages like a
  /// reservoir) must set it false explicitly (and `use_state_variable`
  /// true): `use_state_variable` alone has no effect while daily_cycle
  /// is on (validate_planning warns).
  OptBool daily_cycle {};

  /// Form of the per-stage `storage_close` row of a battery without a
  /// state variable (`daily_cycle`, or `use_state_variable = false`):
  /// `equal` (default, `efin == eini`), `le` (`efin <= eini`: the stored
  /// energy may only decay or be discharged) or `none` (no close).  One
  /// name for every stage, or an array with one name per active stage
  /// (empty entry = default).  Unset keeps today's `equal` close, unless
  /// `model_options.auto_relax_unchargeable_close` relaxes a stage with
  /// no charging capability (see cycle_close.hpp).
  OptCycleCloseSched cycle_close {};

  /// Point-stage storage integration rule of this element (`block` = `cc` |
  /// `trapezoid` | `lg4` | `lg6` | `lg4_pos` | `lg6_pos`); unset: the
  /// per-type / global model option (see ModelOptions).
  OptName storage_integration {};

  /// Daily energy-throughput limit — PLEXOS ``Battery.Max Cycles Day``.
  /// Sets the HARD constraint ``Σ_blocks discharge·Δt ≤ N · capacity`` per
  /// day, where ``N = max_cycles_day`` and ``capacity`` is the usable energy
  /// (one full discharge of the usable capacity = one cycle).  The
  /// discharge throughput is measured cell-side, i.e. the coefficient
  /// includes the ``1/output_efficiency`` drain term (identical to the
  /// SoC-drain coefficient in the energy balance), so losses count toward a
  /// cycle.  This is a constraint, NOT an objective cost: it never enters
  /// the objective and therefore does not distort marginal / LMP /
  /// operational costs.  Unset ⇒ no constraint.  The time-model branch
  /// (single per-day row for PLP-style daily-cycle stages vs. a rolling
  /// 24 h window per day for chronological stages) is selected by the
  /// existing ``daily_cycle`` flag, mirroring ``storage_lp.hpp``.
  OptReal max_cycles_day {};

  /// Gate the synthetic charge ``Demand`` and discharge ``Generator``
  /// floors with per-block INTEGER commitment binaries on the linking
  /// ``Converter``.  When unset (default), ``pmin_charge`` /
  /// ``pmin_discharge`` are HARD floors that fire every block — correct
  /// for must-run batteries and LP-only solves.  When set, the
  /// ``Converter`` LP adds a per-block charge-mode binary ``u_charge``
  /// with the C2-style rows ``load ≥ lmin × u_charge``,
  /// ``load ≤ lmax × u_charge``; the discharge side gets the analogous
  /// pair on the status ``u`` of the synthesised ``uc_<bat>_gen``
  /// commitment.  The two mode binaries are independent, so each
  /// floor only fires WHEN the battery is actively charging /
  /// discharging.  Mirrors UC.jl's conditional
  /// ``Minimum charge/discharge rate (MW)`` semantics and PLEXOS
  /// ``Battery.Commitment Status``.  Always introduces integer
  /// columns — if you need LP-relax behaviour leave ``commitment``
  /// unset (hard floors), which is the natural LP-only mode.
  /// Propagated by ``System::expand_batteries()`` onto
  /// ``Converter.commitment``.
  OptBool commitment {};

  /// Charge/discharge exclusivity constraint — only meaningful with
  /// ``commitment = true``.  When true (the default when unset) the
  /// synthetic ``Converter`` adds, per block, ``u_charge + u_discharge
  /// ≤ 1`` on the two mode binaries (``u_discharge`` is the status of
  /// the synthesised ``uc_<bat>_gen`` commitment), so the battery is
  /// never charging and discharging in the same block (PLEXOS / UC.jl
  /// storage semantics).  ``false`` drops the row: both modes may be on
  /// at once, limited only by the power envelope.  Ignored when
  /// ``commitment`` is unset (no mode binaries; ``validate_planning``
  /// warns when it is set to true there).  Propagated by
  /// ``System::expand_batteries()`` onto
  /// ``Converter.exclusive_charge_discharge``.
  OptBool exclusive_charge_discharge {};

  /// Single charge/discharge mode binary (opt-in).  When true, the
  /// linking ``Converter`` adds ONE per-block mode column ``z`` (binary
  /// where commitments are integer) and the rows
  ///
  ///     p_discharge ≤ Pd_max · z          (mode_discharge)
  ///     p_charge    ≤ Pc_max · (1 − z)    (mode_charge)
  ///
  /// so the battery never charges and discharges in the same block, at
  /// half the integer count of ``commitment`` (two binaries + ``u_charge
  /// + u_discharge ≤ 1``).  Idle (both 0) is feasible for either z.
  /// One integer is enough only WITHOUT minimum charge / discharge
  /// levels: a positive ``pmin_charge`` / ``pmin_discharge`` needs
  /// ``commitment`` (two independent mode binaries) and is rejected
  /// here, as is ``commitment = true``.  Unset: follows
  /// ``model_options.battery_mode_binary`` (default false); an explicit
  /// value always wins.  A no-op under one signed flow
  /// (``model_options.lossless`` / ``flow_mode = "single"``), where
  /// there is nothing to exclude.  Propagated by
  /// ``System::expand_batteries()`` onto ``Converter.mode_binary``.
  OptBool mode_binary {};

  /// @name Native BESS reserve deliverability (opt-in)
  /// @{

  /// Reserve sustain duration ``T`` [h].  When set (``>= 0``), every
  /// ``ReserveProvision`` whose generator is this battery's discharge
  /// generator is modelled with the native BESS rows emitted by the
  /// linking ``Converter`` instead of the generic generator rows
  /// (``g + r_up <= Pd``, ``g - r_dn >= 0``):
  ///
  /// ```text
  /// reserve_up_headroom:  pd - pc + sum r_up <= Pd_max
  /// reserve_dn_headroom:  pc + sum r_dn      <= Pc_max  (+ pd, see below)
  /// reserve_up_energy:    e - (T/eta_d) sum r_up >= e_min   (T > 0)
  /// reserve_dn_energy:    e + T eta_c sum r_dn   <= e_max   (T > 0)
  /// ```
  ///
  /// ``e`` is the end-of-block state of charge.  No reserve term ever
  /// enters a bus balance, so the rows cannot create a forced injection
  /// (the mechanism by which CEN's PLEXOS ``BAT_*_CF_GEN_COMP`` + AUX
  /// battery formulation produces negative marginal costs).  ``T = 0``
  /// keeps only the power-headroom rows.  Unset (default) => legacy
  /// generic generator rows, no change to existing cases.
  OptReal reserve_sustain_hours {};

  /// Credit discharge in the down-reserve headroom
  /// (``pc - pd + sum r_dn <= Pc_max``, the full physical inverter range).
  /// Default ``false`` uses the charge-side headroom only
  /// (``pc + sum r_dn <= Pc_max``), which never rewards an injection.
  /// ``true`` is the physical upper bound but reintroduces the classical
  /// down-reserve negative-price channel (a unit must inject to offer
  /// down reserve).  Only read when ``reserve_sustain_hours`` is set.
  OptBool reserve_discharge_credit {};

  /// Expected reserve deployment energy [MWh per MW of provision per
  /// hour], charged to this battery's own state of charge:
  /// `e_b = … − (a_up/ηd)·Δ·Σr_up + a_dn·ηc·Δ·Σr_dn`.  The physical
  /// replacement for CEN's PLEXOS `BAT_*_CF_GEN_COMP` /
  /// `BAT_*_CF_LOAD_COMP` (an AUX battery whose generation / load =
  /// 0.3 × provision, i.e. a bus injection).  The same energy crosses the
  /// battery's bus balance with the physical sign (down = withdrawal
  /// `a_dn·Σr_dn`, up = injection `a_up·Σr_up`), so a deployment never
  /// creates or destroys energy.  Only read when ``reserve_sustain_hours``
  /// is set.
  OptReal reserve_energy_usage_up {};
  OptReal reserve_energy_usage_down {};  ///< Down analogue [MWh/MW/h]
  /// @}

  // ── Power-axis expansion ─────────────────────────────────────────────
  //
  // ``capacity`` / ``expcap`` / ``expmod`` / ``capmax`` /
  // ``annual_capcost`` above expand the ENERGY axis [MWh].  The fields
  // below expand the POWER axis [MW]: ``System::expand_batteries()``
  // forwards them onto the synthetic ``Converter`` (its own
  // ``capainst`` / ``capacost`` / ``expmod`` columns, SDDP state
  // variables like every capacity object), whose per-block row
  // ``discharge + charge ≤ capainst`` caps both directions.  User
  // constraints reach it as ``converter("<battery>_conv").capainst``.
  // ``pmax_charge`` / ``pmax_discharge`` remain the operational
  // ceilings — set them ≥ ``power_capmax`` for a candidate battery.

  OptTRealFieldSched power_capacity {};  ///< Installed power [MW]
  OptTRealFieldSched power_expcap {};  ///< Power per expansion module [MW]
  OptTRealFieldSched power_expmod {};  ///< Max number of power modules
  OptTRealFieldSched power_capmax {};  ///< Absolute max power [MW]
  OptTRealFieldSched
      power_annual_capcost {};  ///< Annualized power cost [$/MW-year]
  OptTRealFieldSched power_annual_derating {};  ///< Power derating [p.u./year]
  OptTRealFieldSched
      power_overnight_capcost {};  ///< Overnight power cost [$/MW]; annuity
                                   ///< at the battery's ``wacc`` /
                                   ///< ``economic_life`` (see above)
  OptTRealFieldSched
      power_fixed_om_cost {};  ///< Fixed O&M of expansion power
                               ///< [$/MW-year]; forwarded to the converter

  /// Fixed storage duration [h]: when set, the LP adds per stage
  /// ``energy capainst = energy_power_ratio × power capainst`` (installed
  /// totals, existing capacity included), so energy and power are built
  /// together as one technology with a fixed duration (e.g. 2 h, 4 h, 8 h
  /// battery candidates).  Leave unset to optimise the two axes
  /// independently, each with its own cost.
  OptReal energy_power_ratio {};

  /// Exogenous energy withdrawn from the state of charge [MW = MWh/h]
  /// per (stage, block), e.g. the driving consumption of an EV fleet
  /// (V2G): `e_b = e_{b−1} + η_in·c·Δt − d·Δt/η_out − offtake·Δt`.
  /// It never passes through the bus.  Unset → none (legacy LP).
  OptTBRealFieldSched offtake {};

  /// Per-MWh throughput cost ε_b [$/MWh] on both this battery's charge
  /// and discharge columns (`split`), or on |p| through one extra column
  /// u ≥ ±p per block (`single`, built only when ε_b > 0; a spill then
  /// pays only below a bus price of −ε_b, battery_flow_mode.hpp).
  /// Unset → the planning-wide ``model_options.battery_cost_eps``
  /// (default 0, off; 0.1 $/MWh recommended); ``0`` disables it for
  /// this battery.
  OptReal cost_eps {};

  /// Charge/discharge formulation of this battery: `"split"` or
  /// `"single"` (see `model_options.battery_flow_mode` and
  /// battery_flow_mode.hpp).  Unset → the planning-wide option.
  OptName flow_mode {};

  /// Optional geographic position, WGS84 decimal degrees (EPSG:4326).
  /// Pure metadata for maps and exports: never read by the LP.
  OptReal lat {};  ///< Latitude [deg], -90..90 (north positive)
  OptReal lon {};  ///< Longitude [deg], -180..180 (east positive)

  /// Cyclic window [h] inside a closing stage (no state variable): the
  /// level at every window boundary returns to the stage start level,
  /// e.g. 24 = one cycle per day inside a chronological week
  /// (StorageOptions::cycle_window_hours).  Unset / 0 = stage close only.
  OptReal cycle_window {};
  /// Energy-equivalent factor [MWh/MWh]: deliverable MWh per stored unit.
  /// Prices the SDDP elastic slack (VOLL =
  /// `demand_fail_cost` × factor) and picks the LP energy scale.  Unset:
  /// validation fills it with the discharge (output) efficiency.
  OptReal energy_equivalent_factor {};
};

/**
 * @brief Finite discharge-power ceiling [MW] of a bus-form battery, from
 *        its power axis, for a battery that sets no ``pmax_discharge``.
 *
 * ``System::expand_batteries()`` gives the synthetic ``<bat>_gen`` this
 * value as ``Generator.pmax`` when ``pmax_discharge`` is unset.  The
 * synthesised ``uc_<bat>_gen`` Commitment uses the generator's upper
 * bound as the big-M of ``gen ≤ Pmax·u``: an unbounded generator would
 * stamp the DblMax sentinel into a matrix coefficient.
 *
 * The bound is the largest per-stage ceiling of the converter's power
 * capacity, so it never binds where the converter capacity row
 * ``discharge + charge ≤ capainst`` already holds:
 *
 *   * ``power_capmax`` set: its value (the capacity column bound);
 *   * expandable (``power_expcap·power_expmod > 0`` in some stage):
 *     ``power_capacity`` (0 when unset) ``+ power_expcap·power_expmod``;
 *   * otherwise the fixed ``power_capacity``.
 *
 * Only inline schedules (scalar, or one value per stage) are read.
 * Returns nullopt when no finite bound follows from the inline data: a
 * stage without any rating, a file-backed field, or a non-finite value.
 * The caller must then not invent a number (validate_planning reports
 * the battery and the missing field).
 */
[[nodiscard]] std::optional<double> battery_discharge_power_bound(
    const Battery& battery);

}  // namespace gtopt
