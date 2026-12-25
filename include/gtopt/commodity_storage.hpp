/**
 * @file      commodity_storage.hpp
 * @brief     Store of a generic commodity (tank, stockpile, reservoir)
 * @date      Fri Dec  4 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * ``CommodityStorage`` is the ``HydrogenStorage`` / ``ThermalStorage``
 * element on the generic commodity carrier: the same ``StorageLP<>``
 * energy balance (charge / discharge efficiencies, standing loss, energy
 * bounds, optional expansion of the energy capacity), coupled to a
 * ``CommodityNode`` (``−finp`` / ``+fout`` in its balance row).  The
 * level is carried between stages by default (``use_state_variable``),
 * so a multi-year case keeps its stock from year to year — the
 * OSeMOSYS ``StorageLevelYearStart`` chain.
 *
 * Energy unit: the node's rate unit × hours.
 *
 * @see CommodityStorageLP
 */

#pragma once

#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>

namespace gtopt
{

/**
 * @struct CommodityStorage
 * @brief Store of one commodity on a CommodityNode
 */
struct CommodityStorage
{
  /// Canonical class-name constant used in LP row labels and PAMPL
  /// element resolution.  Matches ``commodity_storage_array`` in JSON.
  static constexpr LPClassName class_name {"CommodityStorage"};

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Operational status (default: active)
  OptName type {};  ///< Optional tag ("tank", "reservoir", "stockpile", ...)

  /// Reference to a ``CommodityNode``.  The validator resolves this
  /// against ``system.commodity_node_array``.
  OptSingleId commodity_node {};

  // ── Efficiencies ────────────────────────────────────────────────
  OptTBRealFieldSched input_efficiency {};  ///< Charge efficiency [p.u.]
  OptTBRealFieldSched output_efficiency {};  ///< Discharge efficiency [p.u.]
  OptTRealFieldSched annual_standing_loss {};  ///< Self-discharge
                                               ///< [p.u./year]

  // ── Energy bounds (rate unit × hours) ───────────────────────────
  OptTBRealFieldSched emin {};  ///< Minimum stored energy [energy]
  OptTBRealFieldSched emax {};  ///< Maximum stored energy [energy]
  OptTBRealFieldSched ecost {};  ///< Holding cost [$/energy] (optional)

  OptReal eini {};  ///< Initial stored energy [energy]
  OptReal efin {};  ///< Minimum terminal stored energy [energy]
  OptReal efin_cost {};  ///< Penalty per unit of efin shortfall [$/energy]
  OptName efin_mode {};  ///< "hard" | "soft" (#1104); unset: soft
                         ///< when efin_cost > 0, else hard

  OptTBRealFieldSched soft_emin {};  ///< Soft minimum level [energy]
  OptTBRealFieldSched soft_emin_cost {};  ///< Penalty on soft-emin shortfall

  // ── Capacity expansion ──────────────────────────────────────────
  OptTRealFieldSched capacity {};  ///< Installed storage size [energy]
  OptTRealFieldSched expcap {};  ///< Capacity per expansion module
  OptTRealFieldSched expmod {};  ///< Maximum number of expansion modules
  OptTRealFieldSched capmax {};  ///< Absolute maximum capacity
  OptTRealFieldSched annual_capcost {};  ///< Annualised investment cost
                                         ///< [$/energy-year]
  OptTRealFieldSched annual_derating {};  ///< Annual derating factor
  OptBool integer_expmod {};  ///< Integer-constrain the expmod variable

  // ── State-variable / cycle policy ───────────────────────────────
  OptBool use_state_variable {};  ///< Carry the level across stages
                                  ///< (default true)
  OptBool daily_cycle {};  ///< PLP-style daily-cycle scaling (default
                           ///< false)

  /// Energy-equivalent factor [MWh per stored unit]: deliverable MWh per stored
  /// unit. Prices the SDDP elastic slack (VOLL =
  /// `demand_fail_cost` × factor) and picks the LP energy scale.  Unset:
  /// validation fills it with the discharge (output) efficiency.
  OptReal energy_equivalent_factor {};
};

}  // namespace gtopt
