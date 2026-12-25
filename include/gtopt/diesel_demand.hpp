/**
 * @file      diesel_demand.hpp
 * @brief     Non-power diesel offtake at a diesel node
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A ``DieselDemand`` withdraws the scheduled ``load`` [m³/h] from
 * ``diesel_node`` (transport, heating, industry, mining): the load
 * rides on the node balance right-hand side, and with ``fail_cost``
 * [$/m³] a ``fail`` column in ``[0, load]`` lets the model curtail it
 * at that price (unset = hard).  Same fields and LP as ``GasDemand``
 * (shared ``CarrierFailDemandLP``).  A high ``fail_cost`` gives the
 * non-power users priority over the power plants; a lower one makes
 * them compete for the same terminals and trucks.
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
 * @struct DieselDemand
 * @brief Scheduled diesel offtake with an optional curtailment price.
 */
struct DieselDemand
{
  static constexpr LPClassName class_name {"DieselDemand"};
  static constexpr Carrier carrier = Carrier::Diesel;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)
  OptName type {};  ///< "transport", "heating", "industry", …

  /// The ``DieselNode`` the demand draws from (uid or name).
  SingleId diesel_node {unknown_uid};
  /// Scheduled offtake [m³/h] per (stage, block).  Default 0.
  OptTBRealFieldSched load {};
  /// Curtailment cost [$/m³] per stage.  Unset = hard (no fail column).
  OptTRealFieldSched fail_cost {};
  /// Optional stepwise demand curve (``elastic_demand.hpp``); unset =
  /// the fail-priced shape above.
  OptElasticDemand elastic {};
};

}  // namespace gtopt
