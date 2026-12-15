/**
 * @file      gas_node.hpp
 * @brief     Natural-gas network node (squared pressure + gas balance)
 * @date      Mon Nov 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A ``GasNode`` carries, per block, the squared pressure ``π = p²``
 * [bar²] bounded by ``[pmin², pmax²]`` and a gas balance row [km³/h]
 * whose dual is the nodal gas price [$ / km³].  Pipes, compressors,
 * supplies, demands and gas turbines stamp their flows into the balance.
 *
 * ``pressure_cost`` [$ / (bar² h)] prices π in the objective.  A tiny
 * negative value (e.g. −1e-4) is the "pressure tie-break": among the
 * LP-optimal dispatches it selects the highest pressure profile, i.e.
 * the pressures of the exact Weymouth equation from the sources down,
 * instead of an arbitrary degenerate vertex at ``pmin``.
 *
 * ``combustion_co2_factor`` [tCO2/km³] is the CO2 emitted by burning the
 * gas of this node.  A ``GasTurbine`` whose generator has no emission of
 * its own (no ``Generator.emissions``, ``emission_rate`` or Fuel factor)
 * emits ``heat_rate × combustion_co2_factor`` [tCO2/MWh]
 * (``System::expand_gas_turbine_emission_sources``).  Default
 * 2.113 tCO2/km³ = 56.1 tCO2/TJ (IPCC 2006 natural gas, NET calorific
 * value) × 37.67 GJ/km³ (LHV of the gas, the LNG default 22.6 GJ/m³_LNG
 * / 0.6 km³ per m³_LNG): the same LHV convention as
 * ``LngTerminal::default_combustion_co2_factor`` (1.268 tCO2/m³_LNG =
 * 0.6 × 2.113).  A gas with a known HHV uses LHV ≈ 0.9 HHV.  0 = the
 * turbines of this node emit nothing automatically.
 *
 * ### JSON example
 * ```json
 * {"uid": 1, "name": "S", "pmin": 30, "pmax": 70, "p_init": 70,
 *  "pressure_cost": -1e-4}
 * ```
 *
 * @see gas_pipe.hpp, gas_compressor.hpp, gas_supply.hpp, gas_demand.hpp,
 *      gas_turbine.hpp
 */

#pragma once

#include <gtopt/field_sched.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>

namespace gtopt
{

/**
 * @struct GasNode
 * @brief Gas-network node with a squared-pressure column and a balance row
 */
struct GasNode
{
  /// Canonical class name (LP labels, outputs, PAMPL ``gas_node``).
  static constexpr LPClassName class_name {"GasNode"};

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)
  OptName type {};  ///< Optional tag ("city_gate", "plant", "junction", …)

  /// Minimum pressure [bar abs] per stage.  Default 0.
  OptTRealFieldSched pmin {};
  /// Maximum pressure [bar abs] per stage.  Unset = unbounded π.
  OptTRealFieldSched pmax {};
  /// Objective coefficient of π [$ / (bar² h)].  Negative = reward
  /// (pressure tie-break).  Default 0.
  OptTRealFieldSched pressure_cost {};
  /// Initial pressure [bar abs]: sets the initial line pack of the
  /// pipes attached to this node.
  OptReal p_init {};
  /// Elevation above the datum [m] (default 0): enters the pipe
  /// equation of the attached pipes through ``e^s``.
  OptReal elevation {};
  /// CO2 of burning this node's gas [tCO2/km³, LHV basis].  Unset =
  /// ``default_combustion_co2_factor``; 0 = no automatic emission of
  /// the gas turbines fed from this node.
  OptReal combustion_co2_factor {};

  /// 56.1 tCO2/TJ (IPCC, net calorific value) × 37.67 GJ/km³ (LHV).
  static constexpr Real default_combustion_co2_factor = 2.113;
};

}  // namespace gtopt
