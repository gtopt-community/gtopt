/**
 * @file      fuel_oil_demand.hpp
 * @brief     Non-power fuel-oil offtake at a fuel-oil node
 * @date      Sun Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A ``FuelOilDemand`` withdraws the scheduled ``load`` [m³/h] from
 * ``fuel_oil_node`` (industry, marine bunkering): the load rides on
 * the node balance right-hand side, and with ``fail_cost`` [$/m³] a
 * ``fail`` column in ``[0, load]`` lets the model curtail it at that
 * price (unset = hard).  Same fields and LP as ``GasDemand`` /
 * ``DieselDemand`` (shared ``CarrierFailDemandLP``).  A high
 * ``fail_cost`` gives the non-power users priority over the power
 * plants; a lower one makes them compete for the same terminals and
 * tankers.
 */

#pragma once

#include <gtopt/carrier.hpp>
#include <gtopt/elastic_demand.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>
#include <gtopt/single_id.hpp>

namespace gtopt
{

/**
 * @struct FuelOilDemand
 * @brief Scheduled fuel-oil offtake with an optional curtailment price.
 */
struct FuelOilDemand
{
  static constexpr LPClassName class_name {"FuelOilDemand"};
  static constexpr Carrier carrier = Carrier::FuelOil;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)
  OptName type {};  ///< "industry", "marine", …

  /// The ``FuelOilNode`` the demand draws from (uid or name).
  SingleId fuel_oil_node {unknown_uid};
  /// Scheduled offtake [m³/h] per (stage, block).  Default 0.
  OptTBRealFieldSched load {};
  /// Curtailment cost [$/m³] per stage.  Unset = hard (no fail column).
  OptTRealFieldSched fail_cost {};
  /// Optional stepwise demand curve (``elastic_demand.hpp``); unset =
  /// the fail-priced shape above.
  OptElasticDemand elastic {};
};

}  // namespace gtopt
