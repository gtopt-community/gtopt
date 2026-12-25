/**
 * @file      diesel_tank.hpp
 * @brief     Diesel tank (terminal, plant tank, cargo at the berth)
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Defines the ``DieselTank`` element: peer of ``HydrogenStorage`` /
 * ``ThermalStorage`` on the ``StorageLP<>`` framework (through
 * ``CarrierStorageLP``).  Volumes in m³, fill / draw rates in m³/h.
 * A terminal, a plant tank and the cargo of a ship waiting at the
 * berth are all tanks.  The level is an SDDP state by default, so the
 * diesel stock carries across stages and phases like stored water.
 *
 * @see diesel_node.hpp     balance node
 * @see hydrogen_storage.hpp peer carrier storage
 */

#pragma once

#include <gtopt/carrier.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>

namespace gtopt
{

/**
 * @struct DieselTank
 * @brief Diesel storage tank attached to a ``DieselNode``.
 */
struct DieselTank
{
  static constexpr LPClassName class_name {"DieselTank"};
  /// Carrier of the tank (checked against its node's carrier).
  static constexpr Carrier carrier = Carrier::Diesel;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Operational status (default: active)
  OptName type {};  ///< Optional tag ("terminal", "plant", "berth", …)

  /// Reference to a ``DieselNode`` (resolved only against
  /// ``diesel_node_array``).
  OptSingleId diesel_node {};

  OptTBRealFieldSched input_efficiency {};  ///< Fill efficiency [p.u.]
  OptTBRealFieldSched output_efficiency {};  ///< Draw efficiency [p.u.]
  OptTRealFieldSched annual_standing_loss {};  ///< Evaporation [p.u./year]

  OptTBRealFieldSched emin {};  ///< Minimum level (heel, security) [m³]
  OptTBRealFieldSched emax {};  ///< Maximum level [m³]
  OptTBRealFieldSched ecost {};  ///< Holding cost [$/m³]

  OptReal eini {};  ///< Initial level [m³]
  OptReal efin {};  ///< Minimum level at the end of the horizon [m³]
  OptReal efin_cost {};  ///< Penalty per m³ of efin shortfall [$/m³]
  OptName efin_mode {};  ///< "hard" | "soft" (#1104); unset: soft
                         ///< when efin_cost > 0, else hard

  OptTBRealFieldSched soft_emin {};  ///< Soft minimum level [m³]
  OptTBRealFieldSched soft_emin_cost {};  ///< Penalty below soft_emin [$/m³]

  OptTRealFieldSched capacity {};  ///< Installed tank size [m³]
  OptTRealFieldSched expcap {};  ///< Size per expansion module [m³]
  OptTRealFieldSched expmod {};  ///< Maximum number of modules
  OptTRealFieldSched capmax {};  ///< Absolute maximum size [m³]
  OptTRealFieldSched annual_capcost {};  ///< Annualised cost [$/m³-year]
  OptTRealFieldSched annual_derating {};  ///< Annual derating factor
  OptBool integer_expmod {};  ///< Integer-constrain the modules

  OptBool use_state_variable {};  ///< Carry the level across phases
                                  ///< (default true)
  OptBool daily_cycle {};  ///< PLP-style daily cycle (default false)

  /// Deliverable electric energy per stored unit [MWh/m³].  Prices
  /// the SDDP elastic slack (VOLL = `demand_fail_cost` × factor) and
  /// picks the LP energy scale.  Unset: validation fills it from the
  /// heat rates of the diesel generator links
  /// (energy_equivalent_factor.hpp).
  OptReal energy_equivalent_factor {};
};

}  // namespace gtopt
