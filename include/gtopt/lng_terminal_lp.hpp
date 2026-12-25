/**
 * @file      lng_terminal_lp.hpp
 * @brief     Defines the LngTerminalLP class for linear programming
 *            representation
 * @date      Sun Apr 13 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines the LngTerminalLP class which provides the linear
 * programming representation of LNG storage terminals, including their
 * volume balance constraints and generator fuel consumption coupling.
 */

#pragma once

#include <map>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/lng_terminal.hpp>
#include <gtopt/reported_emission.hpp>
#include <gtopt/storage_lp.hpp>

namespace gtopt
{

using LngTerminalLPId = ObjectId<class LngTerminalLP>;
using LngTerminalLPSId = ObjectSingleId<class LngTerminalLP>;

/**
 * @brief Linear programming representation of an LNG storage terminal
 *
 * This class extends StorageLP to provide LP-specific functionality for
 * LNG terminals, including:
 * - Tank volume balance with boil-off losses
 * - Regasification (send-out) flow variables
 * - Delivery inflow schedule
 * - Generator fuel consumption coupling via heat rates
 * - Optional gas-network send-out (`gas_node`): a `regas` column per
 *   block (the vaporizers) that drains the tank and injects into the
 *   GasNode balance
 * - The gas-side flare (``surplus_mode = "flare"``): a `flare` column
 *   per block withdrawing vapour from that GasNode balance
 */
class LngTerminalLP : public StorageLP<ObjectLP<LngTerminal>>
{
public:
  static constexpr std::string_view DeliveryName {"delivery"};
  /// PAMPL alias of the storage `energy` columns (tank level, m³).
  static constexpr std::string_view VolumeName {"volume"};
  /// PAMPL-only weighted reference: generator fuel draw [m³/h].
  static constexpr std::string_view FuelName {"fuel"};
  /// Per-block regasification (vaporizer) capacity row on the liquid
  /// vaporized ``Σ_g heat_rate_g · P_g + regas`` [m³_LNG/h]; its dual is
  /// the regas capacity rent (`sendout_dual`).
  static constexpr std::string_view SendoutName {"sendout"};
  /// Gas backing of up reserve ``V − fcr·T·Σ hr·r_up >= emin``.
  static constexpr std::string_view ReserveUpEnergyName {"reserve_up_energy"};
  /// Send-out headroom ``Σ hr·(P + r_up) <= sendout_max``.
  static constexpr std::string_view ReserveUpSendoutName {"reserve_up_sendout"};
  /// Hard room bound of a landing cargo (``delivery_mode = "arrival"``):
  /// ``V_start + fcr·(cargo + spot) ≤ emax_b1`` [m³].
  static constexpr std::string_view RoomName {"room"};
  /// Per-stage rerouted share of the delivery [p.u.] (diversion).
  static constexpr std::string_view DiversionName {"diversion"};
  /// Gas-side flare: vapour withdrawn from the terminal's GasNode
  /// [km³/h] (``surplus_mode = "flare"``).
  static constexpr std::string_view FlareName {"flare"};
  /// Per-stage spot cargo count column [cargoes].
  static constexpr std::string_view SpotName {"spot"};
  /// Per-year spot cargo cap row (keyed by the year's first stage).
  static constexpr std::string_view SpotAnnualName {"spot_annual"};
  /// Per-block send-out into the attached GasNode [m³_LNG/h]
  /// (``gas_node`` set); injects ``regas_factor · regas`` [km³/h].
  static constexpr std::string_view RegasName {"regas"};
  /// Output only: the gas injected into the node [km³/h].
  static constexpr std::string_view GasInjectionName {"gas_injection"};
  /// Output only — flare emissions per block [t]: ``factor · duration ·
  /// flare`` (flare in km³/h).  No row or emission-zone term; the
  /// emissions objective counts their CO₂-eq (`reported_emission_cost`).
  static constexpr std::string_view FlareCo2Name {"flare_co2"};
  static constexpr std::string_view FlareCh4Name {"flare_ch4"};
  /// ``flare_co2 + flare_ch4_gwp · flare_ch4`` [tCO₂-eq].
  static constexpr std::string_view FlareCo2eName {"flare_co2e"};
  /// Output only — regasification emissions per block [t] (counted
  /// only in the emissions objective), on the gas regasified
  /// ``G = ρ · Δ · (LNG vaporized)``:
  /// CO₂ ``α · regas_co2_factor · G``; CH₄ ``(α · regas_ch4_factor +
  /// regas_fugitive_factor) · G`` (burner slip + terminal fugitives).
  static constexpr std::string_view RegasCo2Name {"regas_co2"};
  static constexpr std::string_view RegasCh4Name {"regas_ch4"};
  static constexpr std::string_view RegasCo2eName {"regas_co2e"};
  /// Hours of one planning year for ``spot_annual_max``.
  static constexpr double hours_per_year = 8760.0;

  using StorageBase = StorageLP<ObjectLP<LngTerminal>>;

  explicit LngTerminalLP(const LngTerminal& pterminal, const InputContext& ic);

  [[nodiscard]] constexpr auto&& terminal(this auto&& self) noexcept
  {
    return self.object();
  }

  [[nodiscard]] constexpr auto flow_conversion_rate() const noexcept
  {
    return terminal().flow_conversion_rate.value_or(
        LngTerminal::default_flow_conversion_rate);
  }

  /// The send-out feeds a gas network (`gas_node` set).
  [[nodiscard]] constexpr bool has_gas_node() const noexcept
  {
    return terminal().gas_node.has_value();
  }

  /// Gas per m³ of LNG regasified [km³/m³] (default 0.6).
  [[nodiscard]] constexpr auto regas_factor() const noexcept
  {
    return terminal().regas_factor.value_or(LngTerminal::default_regas_factor);
  }

  /// Vaporizer own gas use α [p.u.] (`default_regas_fuel_share` = 0).
  [[nodiscard]] constexpr auto regas_fuel_share() const noexcept
  {
    return terminal().regas_fuel_share.value_or(
        LngTerminal::default_regas_fuel_share);
  }

  /// Vaporizer fuel CO₂ [tCO₂/km³ fuel gas] (reporting only).
  [[nodiscard]] constexpr auto regas_co2_factor() const noexcept
  {
    return terminal().regas_co2_factor.value_or(
        LngTerminal::default_regas_co2_factor);
  }

  /// Vaporizer burner methane slip [tCH₄/km³ fuel gas] (reporting only).
  [[nodiscard]] constexpr auto regas_ch4_factor() const noexcept
  {
    return terminal().regas_ch4_factor.value_or(
        LngTerminal::default_regas_ch4_factor);
  }

  /// Terminal fugitive methane [tCH₄/km³ gas regasified] (reporting).
  [[nodiscard]] constexpr auto regas_fugitive_factor() const noexcept
  {
    return terminal().regas_fugitive_factor.value_or(
        LngTerminal::default_regas_fugitive_factor);
  }

  /// The tank has a flare (`LngTerminal::flare_enabled`).
  [[nodiscard]] constexpr bool flare_enabled() const noexcept
  {
    return terminal().flare_enabled();
  }

  /// Flare operating cost [$/km³ gas] (`default_flare_cost` when unset).
  [[nodiscard]] constexpr auto flare_cost() const noexcept
  {
    return terminal().flare_cost.value_or(LngTerminal::default_flare_cost);
  }

  /// Boil-off handling cost [$/m³_LNG lost]; unset = the flare O&M per
  /// m³ of LNG, ``flare_cost · regas_factor`` (1.1 $/m³ by default).
  [[nodiscard]] constexpr auto boil_off_handling_cost() const noexcept
  {
    return terminal().boil_off_handling_cost.value_or(flare_cost()
                                                      * regas_factor());
  }

  /// The release (reroute) column exists (resolved at build).
  [[nodiscard]] constexpr bool reroute() const noexcept { return m_reroute_; }

  /// Send-out limits are enforced unless ``enforce_sendout = false``.
  /// The cargo lands at the start of the stage (`delivery_mode`).
  [[nodiscard]] constexpr bool arrival_mode() const noexcept
  {
    return terminal().delivery_mode_enum() == LngDeliveryMode::arrival;
  }

  /// Hard room row before each landing cargo (arrival mode only).
  [[nodiscard]] constexpr bool room_bound() const noexcept
  {
    return arrival_mode() && terminal().room_bound.value_or(true);
  }

  [[nodiscard]] constexpr auto enforce_sendout() const noexcept
  {
    return terminal().enforce_sendout.value_or(true);
  }

  /// Planning-year index of a stage: the 8760-h window of its midpoint.
  [[nodiscard]] static auto spot_year_of(const StageLP& stage) noexcept -> int;

  /// Sustained flare capacity [km³ gas/h] (`default_flare_capacity`
  /// when unset).
  [[nodiscard]] constexpr auto flare_capacity() const noexcept
  {
    return terminal().flare_capacity.value_or(
        LngTerminal::default_flare_capacity);
  }

  /// The terminal has a flare column (enabled, a gas node to draw from).
  [[nodiscard]] constexpr bool has_flare() const noexcept
  {
    return flare_enabled() && has_gas_node();
  }

  /// Flare CO₂ [tCO₂/km³ gas] (reporting only).
  [[nodiscard]] constexpr auto flare_co2_factor() const noexcept
  {
    return terminal().flare_co2_factor.value_or(
        LngTerminal::default_flare_co2_factor);
  }

  /// Flare methane slip [tCH₄/km³ gas] (reporting only).
  [[nodiscard]] constexpr auto flare_ch4_factor() const noexcept
  {
    return terminal().flare_ch4_factor.value_or(
        LngTerminal::default_flare_ch4_factor);
  }

  /// Gas-side flare columns [km³/h] per (scenario, stage, block).
  [[nodiscard]] constexpr const auto& flare_cols() const noexcept
  {
    return m_flare_cols_;
  }

  /// Gas volumes behind the terminal emissions per block, as linear
  /// terms ``(col, km³ of gas per unit of col)`` (block duration
  /// included): the gas flared (``Δ_b · flare``) and the gas regasified
  /// (``ρ · Δ_b · LNG vaporized``: the send-out row terms).  With
  /// `flare_emission` / `regas_emission` [t per km³] they are the single
  /// source of the terminal emissions: reported in the cost objective
  /// (`flare_*` / `regas_*` outputs) and counted, through
  /// `reported_emission_cost`, in the emissions objective.
  struct GasEmissionLegs
  {
    STBIndexHolder<std::vector<std::pair<ColIndex, double>>> flare;
    STBIndexHolder<std::vector<std::pair<ColIndex, double>>> regas;
  };

  /// Flare emissions per km³ of gas flared [t/km³].
  [[nodiscard]] constexpr auto flare_emission() const noexcept
      -> ReportedEmission
  {
    return {
        .co2 = flare_co2_factor(),
        .ch4 = flare_ch4_factor(),
    };
  }

  /// Regasification emissions per km³ of gas regasified [t/km³]: the
  /// vaporizer fuel ``α · (regas_co2, regas_ch4)`` plus the terminal
  /// fugitive methane.
  [[nodiscard]] constexpr auto regas_emission() const noexcept
      -> ReportedEmission
  {
    const double alpha = regas_fuel_share();
    return {
        .co2 = alpha * regas_co2_factor(),
        .ch4 = (alpha * regas_ch4_factor()) + regas_fugitive_factor(),
    };
  }

  [[nodiscard]] constexpr const auto& gas_emission_legs() const noexcept
  {
    return m_gas_emission_legs_;
  }

  [[nodiscard]] bool add_to_lp(SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);

  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  /// @name Parameter accessors for PAMPL user-constraint resolution
  /// @{
  /// Scheduled LNG delivery per stage [m³/stage]; the LP per-block
  /// inflow rate = ``delivery / stage_duration``.
  [[nodiscard]] auto param_delivery(StageUid s) const { return delivery.at(s); }
  /// Contract price of the scheduled deliveries [$/m³].
  [[nodiscard]] auto param_delivery_cost(StageUid s) const
  {
    return delivery_cost.at(s);
  }
  /// Spot arrival slots per stage [cargoes/stage].
  /// Avoidable release cost per stage [$/m³].
  [[nodiscard]] auto param_diversion_cost(StageUid s) const
  {
    return diversion_cost.at(s);
  }
  /// Resale net-back of a released cargo per stage [$/m³].
  [[nodiscard]] auto param_diversion_value(StageUid s) const
  {
    return diversion_value.at(s);
  }
  [[nodiscard]] auto param_spot_cargo_max(StageUid s) const
  {
    return spot_cargo_max.at(s);
  }
  /// Spot purchase cost per stage [$/m³].
  [[nodiscard]] auto param_spot_cost(StageUid s) const
  {
    return spot_cost.at(s);
  }
  /// Tank level bounds / holding cost (StorageLP schedules) are exposed
  /// as `emin` / `emax` / `ecost` through the inherited `param_*`.
  /// @}

  /// @name LP index accessors (tests / diagnostics)
  /// @{
  [[nodiscard]] constexpr const auto& spot_cols() const noexcept
  {
    return m_spot_cols_;
  }
  [[nodiscard]] constexpr const auto& spot_annual_rows() const noexcept
  {
    return m_spot_annual_rows_;
  }
  [[nodiscard]] constexpr const auto& diversion_cols() const noexcept
  {
    return m_diversion_cols_;
  }
  [[nodiscard]] constexpr const auto& room_rows() const noexcept
  {
    return m_room_rows_;
  }
  /// Send-out columns into the attached GasNode (``gas_node`` set).
  [[nodiscard]] constexpr const auto& regas_cols() const noexcept
  {
    return m_regas_cols_;
  }
  [[nodiscard]] constexpr const auto& sendout_rows() const noexcept
  {
    return m_sendout_rows_;
  }
  [[nodiscard]] constexpr const auto& reserve_up_energy_rows() const noexcept
  {
    return m_reserve_energy_rows_;
  }
  [[nodiscard]] constexpr const auto& reserve_up_sendout_rows() const noexcept
  {
    return m_reserve_sendout_rows_;
  }
  /// @}

private:
  /// Closes the linked generators that no other fuel source feeds in a
  /// stage where the terminal is inactive (`nofuel` rows).
  void pin_unfed_generators(const SystemContext& sc,
                            const ScenarioLP& scenario,
                            const StageLP& stage,
                            LinearProblem& lp);

  /// Adds the send-out columns into the attached GasNode balance
  /// (`gas_node`); empty when unset or the node is inactive.
  [[nodiscard]] BIndexHolder<ColIndex> add_regas_cols(
      SystemContext& sc,
      const ScenarioLP& scenario,
      const StageLP& stage,
      LinearProblem& lp);

  /// Adds the gas-side flare columns on the attached GasNode balance
  /// (``surplus_mode = "flare"``); empty without a flare or an active
  /// node.
  [[nodiscard]] BIndexHolder<ColIndex> add_flare_cols(
      const ScenarioLP& scenario,
      const StageLP& stage,
      LinearProblem& lp,
      const SystemContext& sc);

  /// Adds the per-block send-out limit rows (`enforce_sendout`).
  void add_sendout_rows(
      const ScenarioLP& scenario,
      const StageLP& stage,
      LinearProblem& lp,
      const BIndexHolder<std::vector<std::pair<ColIndex, double>>>& draw);

  /// Adds the gas-backing rows of the linked units' up reserve
  /// (`reserve_sustain_hours`).  ``draw``: ``(P col, hr)``; ``reserve``:
  /// ``(r_up col, hr)`` per block.
  void add_reserve_rows(
      const ScenarioLP& scenario,
      const StageLP& stage,
      LinearProblem& lp,
      const BIndexHolder<std::vector<std::pair<ColIndex, double>>>& draw,
      const BIndexHolder<std::vector<std::pair<ColIndex, double>>>& reserve);

  /// Adds the hard room row of the stage's landing cargo (arrival mode):
  /// ``V_start ≤ emax_b1 − fcr·cargo``; spot cargoes stamp into it.
  void add_room_row(const ScenarioLP& scenario,
                    const StageLP& stage,
                    LinearProblem& lp,
                    double cargo);

  /// Adds the reroute column of the stage's delivery: the cargo sold
  /// elsewhere before it lands (out of the tank balance and the room
  /// row), at ``diversion_cost − diversion_value``.
  void add_diversion(SystemContext& sc,
                     const ScenarioLP& scenario,
                     const StageLP& stage,
                     LinearProblem& lp,
                     double cargo,
                     bool arrival);

  /// Adds the spot cargo column, its tank inflow and the annual cap.
  void add_spot_cargoes(SystemContext& sc,
                        const ScenarioLP& scenario,
                        const StageLP& stage,
                        LinearProblem& lp);

  OptTRealSched delivery;
  OptTRealSched delivery_cost;
  OptTRealSched diversion_cost;
  OptTRealSched diversion_value;
  OptTRealSched spot_cargo_max;
  OptTRealSched spot_cost;
  STBIndexHolder<ColIndex> delivery_cols;
  /// Folded delivery rates (`lp_reduction`), written as `delivery_sol`.
  STBIndexHolder<double> m_delivery_fixed_;
  STIndexHolder<ColIndex> m_spot_cols_;
  STIndexHolder<RowIndex> m_spot_annual_rows_;
  STIndexHolder<RowIndex> m_room_rows_;
  STIndexHolder<ColIndex> m_diversion_cols_;
  STBIndexHolder<RowIndex> m_sendout_rows_;
  STBIndexHolder<ColIndex> m_regas_cols_;
  STBIndexHolder<ColIndex> m_flare_cols_;  ///< gas-side flare [km³/h]
  GasEmissionLegs m_gas_emission_legs_;  ///< flare + vaporizer fuel gas
  bool m_reroute_ {false};  ///< `LngTerminal::reroute_enabled`
  bool m_pin_warned_ {false};  ///< `pin_unfed_generators` warned once
  STBIndexHolder<RowIndex> m_reserve_energy_rows_;
  STBIndexHolder<RowIndex> m_reserve_sendout_rows_;

  /// Open annual-cap row per (scenario, phase, year): the stage that
  /// created it and its index.  A rebuild re-creates the row when it
  /// reaches that same first stage again.
  std::map<std::tuple<ScenarioUid, PhaseIndex, int>,
           std::pair<StageUid, RowIndex>>
      m_spot_year_rows_;
};

// Pin the data-struct constant value so an accidental rename of the
// `LngTerminal::class_name` literal fails the build (LP row labels and
// CSV outputs depend on the exact string `"LngTerminal"`).
static_assert(LngTerminalLP::Element::class_name == LPClassName {"LngTerminal"},
              "LngTerminal::class_name must remain \"LngTerminal\"");

}  // namespace gtopt
