/**
 * @file      fuel_oil_tank.hpp
 * @brief     Fuel-oil tank (refinery crude-style heated tank, plant tank)
 * @date      Sun Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Defines the ``FuelOilTank`` element: peer of ``DieselTank`` on the
 * ``StorageLP<>`` framework (through ``CarrierStorageLP``).  Volumes
 * in m³, fill / draw rates in m³/h.  A refinery heated tank, a port
 * tank and a plant day-tank are all tanks; the heating energy keeping
 * N°6 pumpable is a holding cost, so ``ecost`` carries it (the design
 * alternative — an explicit heating converter — is not built).
 * The level is an SDDP state by default, so the fuel-oil stock carries
 * across stages and phases like stored water.
 *
 * @see fuel_oil_node.hpp  balance node
 * @see diesel_tank.hpp    peer carrier storage
 */

#pragma once

#include <gtopt/carrier.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>

namespace gtopt
{

/**
 * @struct FuelOilTank
 * @brief Fuel-oil storage tank attached to a ``FuelOilNode``.
 */
struct FuelOilTank
{
  static constexpr LPClassName class_name {"FuelOilTank"};
  /// Carrier of the tank (checked against its node's carrier).
  static constexpr Carrier carrier = Carrier::FuelOil;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Operational status (default: active)
  OptName type {};  ///< Optional tag ("refinery", "port", "plant", …)

  /// Reference to a ``FuelOilNode`` (resolved only against
  /// ``fuel_oil_node_array``).
  OptSingleId fuel_oil_node {};

  OptTBRealFieldSched input_efficiency {};  ///< Fill efficiency [p.u.]
  OptTBRealFieldSched output_efficiency {};  ///< Draw efficiency [p.u.]
  OptTRealFieldSched annual_standing_loss {};  ///< Stock loss [p.u./year]

  OptTBRealFieldSched emin {};  ///< Minimum level (heel, security) [m³]
  OptTBRealFieldSched emax {};  ///< Maximum level [m³]
  OptTBRealFieldSched ecost {};  ///< Holding cost (incl. heating) [$/m³]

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
  /// heat rates of the fuel-oil generator links
  /// (energy_equivalent_factor.hpp).
  OptReal energy_equivalent_factor {};
};

}  // namespace gtopt
