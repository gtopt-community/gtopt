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
 * - `sendout_max`, `sendout_min` [m³/h]: regasification rate limits.
 * - `delivery` [m³/stage]: contracted LNG landed in the stage;
 *   `delivery_mode` says when (spread over the stage or at its start).
 * - `delivery_cost`, `spot_cost` [$/m³]: purchase price of the cargo.
 * - `surplus_mode`: the outlet of the gas the plants / network cannot
 *   take before a ship, set by the contract, never by a penalty:
 *   ``"hard"`` (take-or-pay: must be used, else infeasible),
 *   ``"reroute"`` (release column at `diversion_cost`) or ``"flare"``
 *   (flare at its O&M `spillway_cost`).  Unset: the former LP (a
 *   release column iff `diversion_*` is set, a flare column iff
 *   `spillway_cost` is set or `spillway_capacity > 0`; none = hard).
 * - `spillway_cost` [$/m³_LNG], `spillway_capacity` [m³/h]: the flare
 *   (unset cost = `default_flare_cost`, unset capacity =
 *   `default_spillway_capacity`).  Terminals never cold-vent.
 * - `flare_co2_factor`, `flare_ch4_factor` [t per m³_LNG flared]: the
 *   flare's combustion CO₂ and unburnt-methane slip.  REPORTED ONLY
 *   (`flare_co2_sol`, `flare_ch4_sol`, `flare_co2e_sol` [t/block]);
 *   never priced, capped or pooled by an emission zone.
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
 * - `gas_node`: the `GasNode` the regasified send-out feeds (optional).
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
  /// Hard take-or-pay: no reroute, no flare.  The gas must be used by
  /// the linked plants and / or the gas network; more than they can take
  /// before the room bound = infeasible LP (a real data / physics
  /// signal; SDDP's elastic filter handles it as usual).
  hard = 0,
  /// The cargo may be rerouted at its contract cost (`diversion_cost`,
  /// default `LngTerminal::default_diversion_cost`): the release column.
  /// No flare.
  reroute = 1,
  /// The surplus is flared at its O&M cost only (`spillway_cost`,
  /// default `LngTerminal::default_flare_cost`; emissions reported, not
  /// priced).  The room dual is then ≥ −spillway_cost, so the bus price
  /// of a linked unit stays ≥ VOM − spillway_cost · heat_rate.  No
  /// reroute.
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
  /// Flare capacity [m³/h] when `spillway_capacity` is unset.
  static constexpr Real default_spillway_capacity = 1'000.0;
  /// Reroute cost of a cargo [$/m³_LNG] under ``surplus_mode = "reroute"``
  /// when `diversion_cost` is unset: 0.15 $/MMBtu × 21.4 MMBtu/m³, the
  /// middle of the 0.05–0.25 $/MMBtu physical-diversion range (extra
  /// voyage days, boil-off, port fees) of the LNG trading literature.
  static constexpr Real default_diversion_cost = 3.21;
  static constexpr Real default_flow_conversion_rate = 1.0;  ///< [m³/(m³/h·h)]
  /// Gas volume of one m³ of LNG regasified [km³/m³]: 1 m³ LNG ≈ 600 Sm³.
  static constexpr Real default_regas_factor = 0.6;
  /// Flare operating cost [$/m³_LNG] when `spillway_cost` is unset (the
  /// whole LP cost of the flare: its emissions are only reported):
  /// 0.05 $/MMBtu × 21.4 MMBtu/m³_LNG.  A small marginal O&M tie-break
  /// (pilot, purge and labour are fixed costs; EPA Air Pollution Control
  /// Cost Manual, Flares, 2019), NOT the value of the gas burnt (paid on
  /// the ship delivery).  Sources: docs/elements/gas.md.
  static constexpr Real default_flare_cost = 1.1;
  /// Flare CO₂ [tCO₂/m³_LNG]: IPCC 2006 natural gas 56.1 tCO₂/TJ ×
  /// 22.6 GJ/m³_LNG = 1.268 t at full combustion, × 96.5 % combustion
  /// efficiency (EPA 40 CFR 98.233(n), AP-42 §13.5: 98 % destruction).
  static constexpr Real default_flare_co2_factor = 1.224;
  /// Flare methane slip [tCH₄/m³_LNG]: the unburnt 2 % (98 % destruction
  /// efficiency, 40 CFR 98.233(n)) of the ≈ 414 kg CH₄ in one m³ of LNG
  /// (450 kg/m³, 92 % methane by mass).
  static constexpr Real default_flare_ch4_factor = 0.0083;
  /// GWP100 of fossil CH₄ (IPCC AR6 WG1 Table 7.15) for the REPORTED
  /// `flare_co2e` output.
  static constexpr Real flare_ch4_gwp = 29.8;
  /// CO₂ of burning one m³ of LNG in a linked plant [tCO₂/m³_LNG]
  /// when `combustion_co2_factor` is unset: IPCC 2006 natural gas
  /// 56.1 tCO₂/TJ × 22.6 GJ/m³_LNG (full combustion).  A plant at
  /// `heat_rate` 0.292 m³/MWh (6.6 GJ/MWh, a CCGT) emits
  /// 0.37 tCO₂/MWh.
  static constexpr Real default_combustion_co2_factor = 1.268;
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
  /// network), releasing the cargo (``diversion_*``) or, for what the
  /// plants cannot take, flaring it (O&M cost only); the row dual
  /// (``LngTerminal/room_dual``) is the value of one more m³ of room.
  /// ``false`` keeps only the end-of-block ``emax`` bound (room net of
  /// the first block's burn).
  OptBool room_bound {};

  // ── Cargo release (diversion / cancellation) ───────────────────────────
  /// Avoidable cost of NOT landing the stage's `delivery` [$/m³] per
  /// stage: reroute (extra voyage days + boil-off), cancellation fee or
  /// the profit share of a DES diversion.  Never the purchase price
  /// (`delivery_cost`, sunk under take-or-pay).  Set (or
  /// `diversion_value` set) = a release column ``x ∈ [0, diversion_max]``
  /// per stage with a delivery; ``fcr·delivery·x`` leaves the tank
  /// balance (and the room row).  Unset = no column (former LP).
  OptTRealFieldSched diversion_cost {};
  /// Resale net-back of a released cargo [$/m³] per stage (default 0):
  /// the column cost is ``(diversion_cost − diversion_value)·D·x``.
  OptTRealFieldSched diversion_value {};
  /// Largest releasable share of the stage delivery [p.u.] (default 1).
  OptReal diversion_max {};
  /// All-or-nothing release (binary ``x``, MIP) when true; continuous
  /// (default) otherwise.
  OptBool diversion_integer {};
  /// Outlet of the surplus (`LngSurplusMode`): ``"hard"``, ``"reroute"``
  /// or ``"flare"``.  Unset: the former LP (columns from the
  /// `diversion_*` / `spillway_*` data; none = hard).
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

  // ── Flaring (the tank drain) ───────────────────────────────────────────
  /// Flare operating cost [$/m³_LNG] (O&M only); unset =
  /// `default_flare_cost`.  Used in ``surplus_mode = "flare"`` (or, mode
  /// unset, it enables the flare as in the former LP).
  OptReal spillway_cost {};
  /// Max flaring rate [m³_LNG/h]; unset = `default_spillway_capacity`,
  /// 0 = no flare column.
  OptReal spillway_capacity {};
  /// CO₂ of the flare [tCO₂/m³_LNG]; unset = `default_flare_co2_factor`.
  /// Reported (`flare_co2_sol`), never priced.
  OptReal flare_co2_factor {};
  /// Methane slip of the flare [tCH₄/m³_LNG]; unset =
  /// `default_flare_ch4_factor`.  Reported (`flare_ch4_sol`), never
  /// priced.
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

  /// The release (reroute) column exists: ``reroute`` mode, or the former
  /// LP's `diversion_*` data when the mode is unset.
  [[nodiscard]] constexpr bool reroute_enabled() const noexcept
  {
    if (const auto m = surplus_mode_enum(); m.has_value()) {
      return *m == LngSurplusMode::reroute;
    }
    return !surplus_mode.has_value()
        && (diversion_cost.has_value() || diversion_value.has_value());
  }

  /// The flare column exists: ``flare`` mode (and `spillway_capacity`
  /// not 0), or the former LP's `spillway_cost` set / `spillway_capacity
  /// > 0` when the mode is unset.
  [[nodiscard]] constexpr bool flare_enabled() const noexcept
  {
    if (const auto m = surplus_mode_enum(); m.has_value()) {
      return *m == LngSurplusMode::flare
          && spillway_capacity.value_or(1.0) > 0.0;
    }
    return !surplus_mode.has_value()
        && (spillway_cost.has_value() || spillway_capacity.value_or(0.0) > 0.0);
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
  Array<LngGeneratorLink> generators {};  ///< Linked generators with heat rates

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
  /// of natural gas); only read when `gas_node` is set.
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
};

}  // namespace gtopt
