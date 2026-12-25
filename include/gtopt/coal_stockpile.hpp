/**
 * @file      coal_stockpile.hpp
 * @brief     Coal stockpile (port yard, plant yard: cancha de acopio)
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Defines the ``CoalStockpile`` element: peer of ``HydrogenStorage`` /
 * ``ThermalStorage`` on the ``StorageLP<>`` framework (through
 * ``CarrierStorageLP``).  Volumes in t, fill / draw rates in t/h.
 * A port yard and a plant yard are stockpiles; a stockpile holds the
 * grade of its node.  Pile losses (self-heating, wind, run-off) go
 * through ``annual_standing_loss`` (default 0).  The level is an SDDP
 * state by default, so the coal stock carries across stages and
 * phases like stored water.  One yard holding two grades is two
 * stockpiles (one per grade node); their shared area is a PAMPL row
 * Σ_g stock_g ≤ capacity (an internal design note §7.3c).
 *
 * @see coal_node.hpp     balance node
 * @see hydrogen_storage.hpp peer carrier storage
 */

#pragma once

#include <gtopt/carrier.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>

namespace gtopt
{

/**
 * @struct CoalStockpile
 * @brief Coal stockpile attached to a ``CoalNode``.
 */
struct CoalStockpile
{
  static constexpr LPClassName class_name {"CoalStockpile"};
  /// Carrier of the stockpile (checked against its node's carrier).
  static constexpr Carrier carrier = Carrier::Coal;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Operational status (default: active)
  OptName type {};  ///< Optional tag ("port", "plant", …)

  /// Reference to a ``CoalNode`` (resolved only against
  /// ``coal_node_array``).
  OptSingleId coal_node {};

  OptTBRealFieldSched input_efficiency {};  ///< Fill efficiency [p.u.]
  OptTBRealFieldSched output_efficiency {};  ///< Draw efficiency [p.u.]
  OptTRealFieldSched annual_standing_loss {};  ///< Evaporation [p.u./year]

  OptTBRealFieldSched emin {};  ///< Minimum level (heel, security) [t]
  OptTBRealFieldSched emax {};  ///< Maximum level [t]
  OptTBRealFieldSched ecost {};  ///< Holding cost [$/t]

  OptReal eini {};  ///< Initial level [t]
  OptReal efin {};  ///< Minimum level at the end of the horizon [t]
  OptReal efin_cost {};  ///< Penalty per t of efin shortfall [$/t]
  OptName efin_mode {};  ///< "hard" | "soft" (#1104); unset: soft
                         ///< when efin_cost > 0, else hard

  OptTBRealFieldSched soft_emin {};  ///< Soft minimum level [t]
  OptTBRealFieldSched soft_emin_cost {};  ///< Penalty below soft_emin [$/t]

  OptTRealFieldSched capacity {};  ///< Installed yard size [t]
  OptTRealFieldSched expcap {};  ///< Size per expansion module [t]
  OptTRealFieldSched expmod {};  ///< Maximum number of modules
  OptTRealFieldSched capmax {};  ///< Absolute maximum size [t]
  OptTRealFieldSched annual_capcost {};  ///< Annualised cost [$/t-year]
  OptTRealFieldSched annual_derating {};  ///< Annual derating factor
  OptBool integer_expmod {};  ///< Integer-constrain the modules

  OptBool use_state_variable {};  ///< Carry the level across phases
                                  ///< (default true)
  OptBool daily_cycle {};  ///< PLP-style daily cycle (default false)

  /// Deliverable electric energy per stored unit [MWh/t].  Prices
  /// the SDDP elastic slack (VOLL = `demand_fail_cost` × factor) and
  /// picks the LP energy scale.  Unset: validation fills it from the
  /// heat rates of the coal generator links
  /// (energy_equivalent_factor.hpp).
  OptReal energy_equivalent_factor {};
};

}  // namespace gtopt
