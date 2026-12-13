/**
 * @file      commodity_demand.hpp
 * @brief     Exogenous demand (sink) at a CommodityNode
 * @date      Fri Dec  4 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * ``CommodityDemand`` withdraws a commodity from a ``CommodityNode``.
 * It is the ``HydrogenDemand`` element on the generic commodity carrier
 * (same LP, the shared ``CarrierDemandLP`` template), with the two
 * demand forms of the energy-system models:
 *
 *   * a per-block withdrawal rate window ``[lmin, lmax]``; ``lmin =
 *     lmax`` is a fixed load profile (OSeMOSYS
 *     ``SpecifiedAnnualDemand × SpecifiedDemandProfile / YearSplit``);
 *   * a per-stage energy requirement ``[min_energy, max_energy]`` on
 *     ``Σ_b dur_b · load_b`` that may be served in any block (OSeMOSYS
 *     ``AccumulatedAnnualDemand``).  ``min_energy_cost`` makes the
 *     minimum soft; unset = hard.
 *
 * ``price`` values the withdrawal (adds ``−price · dur · load`` to the
 * objective): a price-responsive buyer.
 */

#pragma once

#include <gtopt/field_sched.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>
#include <gtopt/single_id.hpp>

namespace gtopt
{

/**
 * @struct CommodityDemand
 * @brief Exogenous withdrawal of a commodity (rate window and energy)
 */
struct CommodityDemand
{
  /// Canonical class-name used in LP row labels and PAMPL element
  /// resolution.  Matches the JSON ``commodity_demand_array`` entry name.
  static constexpr LPClassName class_name {"CommodityDemand"};

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Operational status (default: active)
  OptName type {};  ///< Optional tag ("service", "final_energy", ...)

  /// Reference to the ``CommodityNode`` the demand withdraws from.
  OptSingleId commodity_node {};

  /// Maximum withdrawal rate per (stage, block).  Unset = unbounded.
  OptTBRealFieldSched lmax {};
  /// Minimum withdrawal rate per (stage, block).  Default 0.
  OptTBRealFieldSched lmin {};

  /// Minimum energy withdrawn per stage: ``Σ_b dur_b · load_b ≥
  /// min_energy`` (rate × hours).
  OptTRealFieldSched min_energy {};
  /// Maximum energy withdrawn per stage: ``Σ_b dur_b · load_b ≤
  /// max_energy``.
  OptTRealFieldSched max_energy {};
  /// Shortfall penalty below ``min_energy`` [$ / energy unit].  Set and
  /// > 0 ⇒ soft minimum; unset ⇒ hard.
  OptTRealFieldSched min_energy_cost {};

  /// Value of the withdrawal [$ / energy unit]: adds
  /// ``−price · dur · load`` to the objective.  Default 0.
  OptTBRealFieldSched price {};
};

}  // namespace gtopt
