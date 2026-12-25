/**
 * @file      lng_terminal.hpp
 * @brief     Defines the LngTerminal structure representing an LNG storage
 *            terminal
 * @date      Sun Apr 13 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This file defines the `gtopt::LngTerminal` structure, which models a
 * Liquefied Natural Gas (LNG) storage terminal within a power system.
 * An LNG terminal stores fuel that is regasified and consumed by linked
 * thermal generators, subject to tank volume limits, boil-off losses,
 * delivery schedules, and regasification capacity constraints.
 *
 * ### Unit conventions
 *
 * - `emin`, `emax`, `eini`, `efin` [m³]: LNG volume in the tank.
 * - `ecost` [$/m³]: holding cost, charged on every block's end volume.
 * - `annual_standing_loss` [p.u./year]: boil-off gas (BOG) rate;
 *   0.05 %/day = 0.1825 p.u./year.
 * - `boil_off_handling_cost` [$/m³_LNG boiled off]: cost of handling
 *   the boil-off (recondensed into the send-out or flared at worst);
 *   unset = the flare O&M per m³ of LNG (`flare_cost · regas_factor`,
 *   1.1 $/m³ by default).  Charged on the BOG volume lost each block,
 *   so a full tank is no longer a free sink.
 * - `sendout_max`, `sendout_min` [m³_LNG/h]: regasification (vaporizer)
 *   capacity limits on the total liquid vaporized per block: the linked
 *   plants' draw plus the send-out into the gas node.
 * - `delivery` [m³/stage]: contracted LNG landed in the stage;
 *   `delivery_mode` says when (spread over the stage or at its start).
 * - `delivery_cost`, `spot_cost` [$/m³]: purchase price of the cargo.
 * - `surplus_mode`: the outlet of the gas the plants / network cannot
 *   take before a ship, set by the contract, never by a penalty:
 *   ``"hard"`` (take-or-pay: must be used, else infeasible; the
 *   default when unset), ``"reroute"`` (the cargo is sold elsewhere:
 *   resale `diversion_value` net of `diversion_cost`) or ``"flare"``
 *   (vaporized and flared at the gas node, O&M `flare_cost` only).
 * - `flare_cost` [$/km³ gas], `flare_capacity` [km³ gas/h]: the
 *   terminal flare, a sink of the terminal's `gas_node` balance
 *   (required in flare mode), downstream of the vaporizers (unset cost =
 *   `default_flare_cost`, unset capacity = `default_flare_capacity`).
 *   Terminals never cold-vent.
 * - `flare_co2_factor`, `flare_ch4_factor` [t per km³ of gas flared]:
 *   the flare's combustion CO₂ and unburnt-methane slip, reported
 *   (`flare_co2_sol`, `flare_ch4_sol`, `flare_co2e_sol` [t/block]) in
 *   the cost objective and counted (CO₂-eq, `reported_emission_cost`)
 *   under `objective_mode = emissions`; never priced, capped or pooled
 *   by an emission zone.
 *
 * Use comes first: burn the gas in the linked plants / send it into the
 * gas network (it was paid on the ship; a plant's `gcost` is only its
 * non-fuel VOM); the surplus they cannot take goes out by the
 * `surplus_mode` outlet.
 * - `energy_equivalent_factor` [MWh/m³]: the SDDP elastic slack is
 *   priced at VOLL (`demand_fail_cost`) × this factor.
 * - `soft_emin` [m³], `soft_emin_cost` [$/m³]: soft lower bound.
 * - `flow_conversion_rate` [m³/(m³/h · h)]: default 1.0 (identity).
 * - `LngGeneratorLink::heat_rate` [m³_LNG/MWh]: fuel per MWh of output.
 * - `gas_node`: the `GasNode` the regasified send-out feeds (optional;
 *   required with ``surplus_mode = "flare"``: the flare burns vapour).
 * - `regas_factor` [km³ gas / m³ LNG]: gas volume of one m³ of LNG
 *   regasified; default 0.6 (1 m³ LNG ≈ 600 Sm³ of natural gas).
 *
 * The default `flow_conversion_rate = 1.0` means flow [m³/h] × hours
 * → m³ (no unit conversion needed).  Set to a different value when using
 * energy-based units (e.g. MMBtu) instead of volumetric (m³).
 *
 * ### JSON Example
 * ```json
 * {
 *   "uid": 1,
 *   "name": "GNL_Quintero",
 *   "emin": 5000,
 *   "emax": 150000,
 *   "eini": 80000,
 *   "sendout_max": 2000,
 *   "delivery": [50000, 0, 50000, 0],
 *   "delivery_mode": "arrival",
 *   "annual_standing_loss": 0.1825,
 *   "use_state_variable": true,
 *   "generators": [
 *     {"generator": 10, "heat_rate": 0.18},
 *     {"generator": 11, "heat_rate": 0.20}
 *   ]
 * }
 * ```
 */

#pragma once

#include <array>
#include <cstdint>
#include <span>

#include <gtopt/enum_option.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>
#include <gtopt/single_id.hpp>

namespace gtopt
{

/**
 * @brief When the contracted `delivery` of a stage lands in the tank
 *        (`LngTerminal::delivery_mode`)
 */
enum class LngDeliveryMode : uint8_t
{
  /// Constant rate `delivery / stage_duration` over every block of the
  /// stage (the former, default behaviour): the cargo trickles in.
  uniform = 0,
  /// The whole stage volume lands at the start of the stage (ship
  /// arrival): it enters the balance of the stage's first block and,
  /// with `room_bound` (default on), the tank must have room for it
  /// before the ship berths, `V_start + cargo ≤ emax`.
  arrival = 1,
};

/**
 * @brief Outlet of surplus tank LNG (`surplus_mode`)
 *
 * Chosen by the contract / operation, never by a penalty: the gas the
 * plants and the gas network cannot take before a ship goes out by
 */
enum class LngSurplusMode : uint8_t
{
  /// Hard take-or-pay (the default): no reroute, no flare.  The gas must
  /// be used by
  /// the linked plants and / or the gas network; more than they can take
  /// before the room bound = infeasible LP (a real data / physics
  /// signal; SDDP's elastic filter handles it as usual).
  hard = 0,
  /// The cargo may be rerouted (sold elsewhere) before it lands: a
  /// share of the stage delivery earns its net-back `diversion_value`
  /// (REQUIRED) less an optional separate `diversion_cost` (default 0).
  /// The gas then has a positive opportunity cost, the net-back
  /// ``v − c ≥ 0``: rerouting never makes the tank value or a bus price
  /// negative.  No flare.  The decision is taken with the foresight of
  /// the arrival stage (no `diversion_notice` lag yet; see gas.md).
  reroute = 1,
  /// The surplus is vaporized and flared at the terminal flare, a sink
  /// of the terminal's `gas_node` (required), at its O&M cost only
  /// (`flare_cost` [$/km³], default `LngTerminal::default_flare_cost`;
  /// emissions reported, not priced) and up to its sustained capacity
  /// (`flare_capacity`).  While neither the flare nor the vaporizers
  /// bind, the room dual is ≥ −flare_cost · regas_factor [$/m³_LNG], so
  /// the bus price of a linked unit stays ≥ VOM − flare_cost ·
  /// regas_factor · heat_rate.  No reroute.
  flare = 2,
};

inline constexpr auto lng_surplus_mode_entries =
    std::to_array<EnumEntry<LngSurplusMode>>({
        {.name = "hard", .value = LngSurplusMode::hard},
        {.name = "reroute", .value = LngSurplusMode::reroute},
        {.name = "flare", .value = LngSurplusMode::flare},
    });

[[nodiscard]] constexpr auto enum_entries(LngSurplusMode /*tag*/) noexcept
{
  return std::span {lng_surplus_mode_entries};
}

inline constexpr auto lng_delivery_mode_entries =
    std::to_array<EnumEntry<LngDeliveryMode>>({
        {.name = "uniform", .value = LngDeliveryMode::uniform},
        {.name = "arrival", .value = LngDeliveryMode::arrival},
    });

[[nodiscard]] constexpr auto enum_entries(LngDeliveryMode /*tag*/) noexcept
{
  return std::span {lng_delivery_mode_entries};
}

/**
 * @brief Link between an LNG terminal and a thermal generator
 *
 * Defines the fuel consumption coupling: the generator consumes LNG at a
 * rate of `heat_rate` m³ per MWh of electrical output.
 */
struct LngGeneratorLink
{
  SingleId generator {unknown_uid};  ///< UID of the linked generator
  /// Fuel consumption rate [m³_LNG/MWh].  With the terminal's
  /// ``use_generator_fuel_curve`` and a generator that has its own fuel
  /// curve, the volume per fuel unit of that curve [m³_LNG/fuel-unit]
  /// (1 when the curve is already in m³/MWh).
  Real heat_rate {1.0};
};

/**
 * @brief LNG storage terminal in a power system
 *
 * The terminal accumulates and releases LNG between time blocks. The
 * volume balance per block is:
 *
 * ```text
 * V[t+1] = V[t] × (1 − annual_standing_loss/8760 × duration)
 *        + delivery_rate × duration
 *        − sendout × duration
 *        − flare × duration
 * ```
 *
 * where sendout feeds linked generators via heat-rate coupling,
 * `sendout = Σ_g (heat_rate_g × P_g)` over each block, bounded by
 * `[sendout_min, sendout_max]` when set (`enforce_sendout`, default on).
 * Optional spot cargoes (`spot_cargo_volume`, `spot_cargo_max`,
 * `spot_cost`, `spot_integer`, `spot_annual_max`) add
 * `spot_cargo_volume × n_spot` to the first block of a stage.
 *
 * With `gas_node` set the terminal also feeds a gas network: one
 * send-out column `regas[b]` [m³_LNG/h] per block drains the tank (an
 * outflow of the balance above, `− fcr·regas·duration`) and injects
 * `regas_factor · regas[b]` [km³/h] into the node's gas balance.  The
 * column is bounded by `[0, sendout_max]` (`enforce_sendout`); with
 * linked generators the per-block send-out row caps the total
 * `Σ_g heat_rate_g · P_g + regas[b]`.  It carries no cost: the gas is
 * priced on the ship delivery (`delivery_cost`, `spot_cost`) and valued
 * through the tank balance dual.
 *
 * @see LngTerminalLP for the LP formulation
 */
struct LngTerminal
{
  /// Canonical class-name constant used in LP row labels and config
  /// fields like `VariableScale::class_name`.  Single source of truth —
  /// `LngTerminalLP` exposes no separate `ClassName` member; callers
  /// reach the constant via `LngTerminal::class_name` directly (or
  /// `LngTerminalLP::Element::class_name` in generic contexts).
  static constexpr LPClassName class_name {"LngTerminal"};

  /// @name Default physical constants
  /// @{
  static constexpr Real default_sendout_max = 10'000.0;  ///< [m³/h]
  /// Gas volume of one m³ of LNG regasified [km³/m³]: 1 m³ LNG ≈ 600 Sm³.
  static constexpr Real default_regas_factor = 0.6;
  /// SUSTAINED flare capacity [km³ gas/h] when `flare_capacity` is
  /// unset: 12 km³/h = 20 m³_LNG/h ≈ 9 t/h, the operational scale of a
  /// terminal flare, not its emergency relief rating.  An import terminal
  /// flares vapour only (tank boil-off and ship-unloading vapour the
  /// recondenser / BOG compressors cannot take); the flare is rated for
  /// short upset relief and its permit restricts sustained use (KBR,
  /// Tarlowski et al., "LNG Import Terminals – Recent Developments": the
  /// flare takes the vapour beyond the recondenser in "upset, extreme
  /// turndown or emergency"; SMA DFZ fiscalisation of GNL Quintero 2022:
  /// "solo con pilotos encendidos", the flare only in critical
  /// situations).  Scale: tank BOG 0.05 %/day of the tank volume (KOGAS
  /// 200 000 m³ full-containment design; Panigaglia datasheet) = 7
  /// m³_LNG/h for 334 000 m³ (GNL Quintero), 10 m³_LNG/h for Freeport's
  /// ~5 MMscf/d of BOG (DOE/EA-1650, 2009), plus the unloading vapour
  /// (displacement, pump heat, flash) of a ship berthing.  Sources:
  /// docs/elements/gas.md.
  static constexpr Real default_flare_capacity = 12.0;
  /// Separate reroute cost [$/m³_LNG] when `diversion_cost` is unset: 0.
  /// The reroute economics are carried by the net-back `diversion_value`
  /// (resale / destination price − freight and regas differential − the
  /// seller's profit share, per the SPA); no published source fixes a
  /// physical "diversion cost" constant (the 0.15 $/MMBtu once used here
  /// had none), so a separate cost is data, never a default.
  static constexpr Real default_diversion_cost = 0.0;
  static constexpr Real default_flow_conversion_rate = 1.0;  ///< [m³/(m³/h·h)]
  /// Flare operating cost [$/km³ gas] when `flare_cost` is unset (the
  /// whole LP cost of the flare: its emissions are only reported):
  /// 0.05 $/MMBtu × 21.4 MMBtu/m³_LNG = 1.1 $/m³_LNG, ÷ 0.6 km³/m³_LNG.
  /// A small marginal O&M tie-break (pilot, purge and labour are fixed
  /// costs; EPA Air Pollution Control Cost Manual, Flares, 2019), NOT
  /// the value of the gas burnt (paid on the ship delivery).  Sources:
  /// docs/elements/gas.md.
  static constexpr Real default_flare_cost = 1.1 / default_regas_factor;
  /// Flare CO₂ [tCO₂/km³ gas]: IPCC 2006 natural gas 56.1 tCO₂/TJ ×
  /// 37.7 GJ/km³ (22.6 GJ/m³_LNG ÷ 0.6) at full combustion, × 96.5 %
  /// combustion efficiency (EPA 40 CFR 98.233(n), AP-42 §13.5: 98 %
  /// destruction) = 1.224 tCO₂/m³_LNG ÷ 0.6.
  static constexpr Real default_flare_co2_factor = 1.224 / default_regas_factor;
  /// Flare methane slip [tCH₄/km³ gas]: the unburnt 2 % (98 % destruction
  /// efficiency, 40 CFR 98.233(n)) of the ≈ 690 kg CH₄ in one km³ of gas
  /// (414 kg CH₄ per m³_LNG ÷ 0.6) = 0.0083 tCH₄/m³_LNG ÷ 0.6.
  /// Sensitivity: Plant et al. 2022 (Science 377:1566,
  /// doi:10.1126/science.abq0385) measured ≈ 91 % effective destruction
  /// in the field (upstream flares, unlit included): 9 % slip =
  /// 0.037 tCH₄/m³_LNG = 0.062 tCH₄/km³; set `flare_ch4_factor` for it.
  static constexpr Real default_flare_ch4_factor =
      0.0083 / default_regas_factor;
  /// GWP100 of fossil CH₄ (IPCC AR6 WG1 Table 7.15) for the REPORTED
  /// `flare_co2e` / `regas_co2e` outputs.
  static constexpr Real flare_ch4_gwp = 29.8;
  /// CO₂ of burning one m³ of LNG in a linked plant [tCO₂/m³_LNG]
  /// when `combustion_co2_factor` is unset: IPCC 2006 natural gas
  /// 56.1 tCO₂/TJ × 22.6 GJ/m³_LNG (full combustion).  A plant at
  /// `heat_rate` 0.292 m³/MWh (6.6 GJ/MWh, a CCGT) emits
  /// 0.37 tCO₂/MWh.
  static constexpr Real default_combustion_co2_factor = 1.268;
  /// Vaporizer own gas use [p.u. of the gas regasified] when
  /// `regas_fuel_share` is unset: 0, the open-rack seawater vaporizer
  /// (ORV) of base-load terminals, which uses electricity for its
  /// seawater pumps (≈ 3.5 kWh/t LNG) and no gas.  A submerged
  /// combustion vaporizer (SCV) burns 1.5–2.0 % of the send-out
  /// (Sea-Man / industry literature; docs/elements/gas.md): set it.
  static constexpr Real default_regas_fuel_share = 0.0;
  /// CO₂ of the vaporizer fuel gas [tCO₂/km³ of fuel gas]: IPCC 2006
  /// 56.1 tCO₂/TJ × 37.7 GJ/km³ (22.6 GJ/m³_LNG ÷ 0.6) × 99.86 % burnt
  /// (0.14 % methane slip of an SCV burner).
  static constexpr Real default_regas_co2_factor =
      0.0561 * (22.6 / default_regas_factor) * 0.9986;
  /// Methane slip of the vaporizer burner [tCH₄/km³ of fuel gas]: the
  /// unburnt 0.14 % of ≈ 690 kg CH₄ per km³ of gas.
  static constexpr Real default_regas_ch4_factor =
      0.0014 * (0.414 / default_regas_factor);
  /// Fugitive methane of the import terminal [tCH₄/km³ of gas
  /// regasified]: 0.018 % of the throughput (Innocenti et al. 2023,
  /// ES&T 57(8):3301, DIAL, whole-site mean of two regasification
  /// terminals incl. tanks, BOG handling and vaporizers; their
  /// liquefaction sites: 0.070 %) of ≈ 690 kg CH₄ per km³ of gas.
  static constexpr Real default_regas_fugitive_factor =
      0.00018 * (0.414 / default_regas_factor);
  /// @}

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)

  // ── Storage parameters ─────────────────────────────────────────────────
  OptTBRealFieldSched emin {};  ///< Minimum tank level [m³] — per-(stage,
                                ///< block); accepts a scalar (broadcasts),
                                ///< a 2-D nested array, or a file-backed
                                ///< schedule.
  OptTBRealFieldSched emax {};  ///< Maximum tank level [m³] — same shapes
                                ///< as ``emin``.
  OptTBRealFieldSched ecost {};  ///< Storage holding cost [$/m³] —
                                 ///< per-(stage, block); accepts a scalar
                                 ///< (broadcasts), a 2-D nested array,
                                 ///< or a file-backed schedule.
  OptReal eini {};  ///< Initial tank level [m³]
  OptReal efin {};  ///< End-of-horizon minimum level [m³]
  OptReal efin_cost {};  ///< Penalty cost per unit of `efin` shortfall
                         ///< [$/m³].  When set (and > 0) the hard
                         ///< ``vol_end >= efin`` row becomes soft:
                         ///< ``vol_end + slack >= efin`` with the slack
                         ///< priced at `efin_cost`.  Mirrors the
                         ///< `Reservoir.efin_cost` mechanism (see
                         ///< storage_lp.hpp).
  OptName efin_mode {};  ///< "hard" | "soft" (#1104); unset: soft
                         ///< when efin_cost > 0, else hard

  // ── Losses ─────────────────────────────────────────────────────────────
  OptTRealFieldSched
      annual_standing_loss {};  ///< Boil-off gas rate [p.u./year]

  // ── Send-out (regasification) ──────────────────────────────────────────
  OptReal sendout_max {};  ///< Max regasification rate [m³/h]
  OptReal sendout_min {};  ///< Min regasification rate [m³/h]
  /// Enforce ``sendout_min ≤ Σ_g heat_rate_g · P_g ≤ sendout_max`` per
  /// block (default true).  The limits apply only when set; ``false``
  /// restores the former behaviour (limits parsed but ignored).
  OptBool enforce_sendout {};

  /// Draw the linked generators' tank gas along their own fuel curve
  /// (default false = the link's scalar ``heat_rate`` × P).  When true and
  /// the generator has a curve — ``pmax_segments`` / ``heat_rate_segments``
  /// (convex piecewise incremental), a scalar ``Generator.heat_rate``, or a
  /// committed ``Commitment.noload_fuel`` — the tank balance, the send-out
  /// rows and the PAMPL ``fuel`` draw use
  /// ``heat_rate_link × (h₁·P + Σₖ Δhₖ·sₖ + noload_fuel·u)`` (the same
  /// legs as ``Fuel`` offtake), so part-load burn (no-load fuel per MWh)
  /// and the steeper upper segments cost gas.  The up-reserve backing
  /// (``reserve_sustain_hours``) then values r_up at the top segment's
  /// heat rate (the most a deployed MW can burn on a convex curve).
  /// Without a ``Fuel`` on the generator the segment slacks are priced
  /// only through the tank balance dual.
  OptBool use_generator_fuel_curve {};

  // ── Reserve deliverability (opt-in) ────────────────────────────────────
  /// Gas backing of the linked generators' reserves [h].  Unset
  /// (default) => no coupling, the LP is unchanged.  When set (``>= 0``),
  /// per block, with ``r_up_g`` the sum of generator ``g``'s up-reserve
  /// provisions:
  ///
  /// ```text
  /// reserve_up_energy:   V_b − fcr·T·Σ_g hr_g·r_up_g >= emin_b   (T > 0)
  /// reserve_up_sendout:  Σ_g hr_g·(P_g + r_up_g)    <= sendout_max
  /// ```
  ///
  /// ``V_b`` is the end-of-block tank level (it already nets the block's
  /// deliveries and burn), so up reserve is offered only with gas in
  /// stock to sustain it ``T`` hours.  The send-out row is emitted only
  /// when ``sendout_max`` is set and ``enforce_sendout`` is on.  Down
  /// reserve is gas-limited through the generic provision row
  /// ``r_dn <= P − Pmin``: with no gas ``P = 0`` and ``r_dn = 0``.
  OptReal reserve_sustain_hours {};
  /// Expected up-reserve deployment [MWh per MW of provision per hour],
  /// burnt from the tank: ``+ fcr·a·hr_g·Δ·r_up_g`` in the tank balance.
  /// Only read when ``reserve_sustain_hours`` is set (default 0).
  OptReal reserve_gas_usage {};

  // ── Delivery schedule ──────────────────────────────────────────────────
  OptTRealFieldSched delivery {};  ///< Scheduled LNG arrival [m³/stage]
  /// Purchase (contract) price of the scheduled deliveries [$/m³] per
  /// stage.  Priced on the fixed delivery columns, so for must-take
  /// cargoes it is a constant of the objective (total cost right, no
  /// effect on dispatch).  Unset = costless (former behaviour).  The
  /// linked generators' ``gcost`` must then carry only non-fuel VOM: the
  /// tank gas is priced by the tank balance dual (its shadow value).
  OptTRealFieldSched delivery_cost {};
  /// When `delivery` lands: ``"uniform"`` (default; constant rate over
  /// the stage's blocks) or ``"arrival"`` (the whole stage volume in the
  /// first block: a ship berthing at the start of the stage).
  OptName delivery_mode {};
  /// Hard room bound of a landing cargo (``delivery_mode = "arrival"``
  /// only; default true): ``V_start + fcr·(cargo + spot) ≤ emax_b1`` with
  /// ``V_start`` the tank level when the stage starts.  The room is made
  /// before the ship arrives by using the gas earlier (plants, gas
  /// network), rerouting the cargo (``diversion_*``) or, for what the
  /// plants cannot take, flaring it (O&M cost only); the row dual
  /// (``LngTerminal/room_dual``) is the value of one more m³ of room.
  /// ``false`` keeps only the end-of-block ``emax`` bound (room net of
  /// the first block's burn).
  OptBool room_bound {};

  // ── Cargo reroute (``surplus_mode = "reroute"``) ───────────────────────
  /// Optional separate cost of rerouting the stage's `delivery` [$/m³]
  /// per stage, a component of the net-back split out as data (e.g. a
  /// freight differential); unset = 0 (`default_diversion_cost`), the
  /// net-back `diversion_value` then carries everything.  Never the
  /// purchase price (`delivery_cost`, a sunk fixed fee under
  /// take-or-pay; a cancelled FOB cargo saves only its variable part,
  /// which belongs in `diversion_value`).  In reroute mode a
  /// column ``x ∈ [0, diversion_max]`` per stage with a delivery
  /// reduces the landed cargo by ``fcr·delivery·x`` (tank balance and
  /// room row) BEFORE it enters the tank.
  OptTRealFieldSched diversion_cost {};
  /// Net-back of a rerouted cargo [$/m³] per stage, REQUIRED in reroute
  /// mode (validation): resale or destination price − freight / regas
  /// differential − the seller's profit share (DES / FOB SPA terms);
  /// for a cancelled FOB cargo the variable part saved (≈ 115 % HH +
  /// liquefaction-to-ship freight), the fixed fee being sunk.  Never
  /// defaulted to the historical cargo price.  The column cost is
  /// ``(diversion_cost − diversion_value)·D·x ≤ 0``: a legitimate resale
  /// revenue, and the gas used here carries its net-back ``diversion_value −
  /// diversion_cost ≥ 0`` as opportunity cost (bus price of a linked unit = VOM
  /// + heat_rate × net-back when gas is marginal).
  OptTRealFieldSched diversion_value {};
  /// Largest releasable share of the stage delivery [p.u.] (default 1).
  OptReal diversion_max {};
  /// All-or-nothing release (binary ``x``, MIP) when true; continuous
  /// (default) otherwise.
  OptBool diversion_integer {};
  /// Outlet of the surplus (`LngSurplusMode`): ``"hard"`` (default),
  /// ``"reroute"`` or ``"flare"``.  The `diversion_*` / `flare_*` data
  /// of another outlet are rejected by validation.
  OptName surplus_mode {};

  // ── Optional spot cargoes ──────────────────────────────────────────────
  /// Volume of one spot cargo [m³] (same unit as ``delivery``).  Spot
  /// cargoes are modelled only when this and ``spot_cargo_max`` are > 0.
  OptReal spot_cargo_volume {};
  /// Spot arrival slots per stage [cargoes/stage] (0 = none).
  OptTRealFieldSched spot_cargo_max {};
  /// Purchase cost of spot LNG [$/m³] per stage (default 0).
  OptTRealFieldSched spot_cost {};
  /// Whole cargoes (integer slots → MIP) when true; continuous
  /// (fractional cargoes, LP) when unset / false.
  OptBool spot_integer {};
  /// Cap on spot cargoes per planning year [cargoes/year]: one row per
  /// 8760-h window of the horizon (a stage belongs to the window of its
  /// midpoint) within each LP (phase).
  OptReal spot_annual_max {};

  // ── Flare (gas side, ``surplus_mode = "flare"``) ──────────────────────
  /// Flare operating cost [$/km³ gas] (O&M only); unset =
  /// `default_flare_cost`.
  OptReal flare_cost {};
  /// Sustained flaring rate [km³ gas/h]; unset =
  /// `default_flare_capacity`, 0 = no flare column.  The flare draws
  /// from the terminal's `gas_node`, so flared LNG is vaporized first
  /// and shares the regasification capacity (`sendout_max`) with the
  /// send-out.
  OptReal flare_capacity {};
  /// CO₂ of the flare [tCO₂/km³ gas]; unset = `default_flare_co2_factor`.
  /// Reported (`flare_co2_sol`) in the cost objective, counted under
  /// `objective_mode = emissions` (`reported_emission_cost`).
  OptReal flare_co2_factor {};
  /// Methane slip of the flare [tCH₄/km³ gas]; unset =
  /// `default_flare_ch4_factor`.  Reported (`flare_ch4_sol`) in the cost
  /// objective, counted in the emissions objective.
  OptReal flare_ch4_factor {};

  // ── SDDP state coupling ────────────────────────────────────────────────
  OptBool use_state_variable {};  ///< Propagate tank level across stages
  /// Energy-equivalent factor [MWh/m³]: electricity per m³ of LNG.
  /// Unset: validation fills it with the mean over the linked
  /// generators of 1 / heat_rate.  Legacy JSON alias:
  /// `mean_production_factor` (deprecated).
  OptReal energy_equivalent_factor {};

  // ── Soft minimum ───────────────────────────────────────────────────────
  OptTBRealFieldSched soft_emin {};  ///< Soft minimum tank level [m³] —
                                     ///< per-(stage, block); accepts a
                                     ///< scalar (broadcasts), a 2-D
                                     ///< nested array, or a file-backed
                                     ///< schedule.
  OptTBRealFieldSched soft_emin_cost {};  ///< Penalty for soft_emin [$/m³] —
                                          ///< per-(stage, block).

  // ── Flow conversion ────────────────────────────────────────────────────
  OptReal flow_conversion_rate {};  ///< Converts m³/h × h → m³ (default 1.0)

  /// Parsed `delivery_mode` (nullopt = unknown value; unset = uniform).
  /// Explicit `surplus_mode`; nullopt when unset or unknown (see
  /// `surplus_mode_valid`).
  [[nodiscard]] constexpr std::optional<LngSurplusMode> surplus_mode_enum()
      const noexcept
  {
    if (!surplus_mode.has_value()) {
      return std::nullopt;
    }
    return enum_from_name<LngSurplusMode>(*surplus_mode);
  }

  /// `surplus_mode` is unset or a known name.
  [[nodiscard]] constexpr bool surplus_mode_valid() const noexcept
  {
    return !surplus_mode.has_value() || surplus_mode_enum().has_value();
  }

  /// The reroute column exists: ``surplus_mode = "reroute"``.
  [[nodiscard]] constexpr bool reroute_enabled() const noexcept
  {
    return surplus_mode_enum() == LngSurplusMode::reroute;
  }

  /// The gas-side flare column exists: ``surplus_mode = "flare"`` and
  /// `flare_capacity` not 0 (the terminal needs a `gas_node`).
  [[nodiscard]] constexpr bool flare_enabled() const noexcept
  {
    return surplus_mode_enum() == LngSurplusMode::flare
        && flare_capacity.value_or(1.0) > 0.0;
  }

  [[nodiscard]] constexpr std::optional<LngDeliveryMode> delivery_mode_enum()
      const noexcept
  {
    if (!delivery_mode.has_value()) {
      return LngDeliveryMode::uniform;
    }
    return enum_from_name<LngDeliveryMode>(*delivery_mode);
  }

  // ── Generator coupling ─────────────────────────────────────────────────
  /// Linked generators with heat rates.  In a stage where the terminal is
  /// inactive they have no gas and are closed, unless another active
  /// terminal, gas turbine or carrier link feeds them.
  Array<LngGeneratorLink> generators {};

  // ── Gas-network coupling ───────────────────────────────────────────────
  /// `GasNode` the regasified send-out is injected into (uid or name).
  /// Unset (default): no gas-network link, the LP is unchanged (the tank
  /// feeds only its linked generators).  Set: one `regas` column per
  /// block drains the tank and injects `regas_factor · regas` into the
  /// node's gas balance.  Do not also model the same send-out as a
  /// `GasSupply` of type `lng_regas` at that node (rejected by
  /// validation: the gas would be counted twice).
  OptSingleId gas_node {};
  /// Gas volume of one m³ of LNG regasified [km³ gas / m³ LNG] (the
  /// gas-balance unit per tank unit).  Default 0.6 (1 m³ LNG ≈ 600 Sm³
  /// of natural gas); only read when `gas_node` is set.  Also converts
  /// the gas-side flare to tank units (``flare_cost · regas_factor``
  /// [$/m³_LNG]).
  OptReal regas_factor {};

  // ── Combustion emissions of the linked plants ─────────────────────────
  /// CO₂ of burning one m³ of the tank's LNG [tCO₂/m³_LNG]; unset =
  /// `default_combustion_co2_factor`.  A physical property of the gas,
  /// independent of any price: the cargo is paid on the ship, so the
  /// linked plants carry no fuel PRICE, but they still emit.  A linked
  /// generator without emission data of its own (no `emission_rate`,
  /// no `EmissionSource`, no `Fuel` emission factor with a
  /// `heat_rate`) gets an `EmissionSource` of rate
  /// ``link.heat_rate × combustion_co2_factor`` [tCO₂/MWh] in every CO₂
  /// zone covering its bus (`System::expand_lng_plant_emission_sources`).
  OptReal combustion_co2_factor {};
  /// Vaporizer own gas use α [p.u.]: the regasification delivers
  /// ``(1 − α) · regas_factor`` km³ per m³ of LNG vaporized (the plants
  /// linked to the tank draw ``heat_rate / (1 − α)`` m³_LNG per MWh);
  /// unset = `default_regas_fuel_share` (0, seawater ORV).  The burnt
  /// fuel gas ``α · regas_factor · LNG vaporized`` is reported as
  /// `regas_co2_sol` / `regas_ch4_sol` / `regas_co2e_sol` [t/block]:
  /// reported in the cost objective, counted in the emissions
  /// objective.  In [0, 0.1).
  OptReal regas_fuel_share {};
  /// CO₂ of the vaporizer fuel [tCO₂/km³ fuel gas]; unset =
  /// `default_regas_co2_factor`.  Reported in the cost objective,
  /// counted in the emissions objective.
  OptReal regas_co2_factor {};
  /// Methane slip of the vaporizer burner [tCH₄/km³ fuel gas]; unset =
  /// `default_regas_ch4_factor`.  Reported in the cost objective,
  /// counted in the emissions objective.
  OptReal regas_ch4_factor {};
  /// Fugitive methane of the terminal (leaks, vents of the tanks, BOG
  /// handling and vaporizers) [tCH₄/km³ of gas regasified]; unset =
  /// `default_regas_fugitive_factor` (0.018 % of the throughput), 0 =
  /// none.  Added to `regas_ch4_sol` / `regas_co2e_sol`; reported in
  /// the cost objective, counted in the emissions objective.
  OptReal regas_fugitive_factor {};

  // ── Boil-off handling ──────────────────────────────────────────────────
  /// Handling cost of the boil-off [$/m³_LNG boiled off]: the BOG is
  /// recondensed into the send-out or, at worst, flared, so each m³ lost
  /// by `annual_standing_loss` costs the flare O&M.  Unset = the flare
  /// O&M per m³ of LNG, ``flare_cost · regas_factor`` (1.1 $/m³ with the
  /// defaults); 0 = the former free sink.  Charged on the volume the
  /// tank holds at the start of each block (the boil-off term of the
  /// balance), which breaks the timing degeneracy of a full tank towards
  /// early use.  Money only: 0 under `objective_mode = emissions`.
  OptReal boil_off_handling_cost {};
};

}  // namespace gtopt
