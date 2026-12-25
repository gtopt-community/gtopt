/**
 * @file      coal_demand.hpp
 * @brief     Non-power coal offtake at a coal node
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A ``CoalDemand`` withdraws the scheduled ``load`` [t/h] from
 * ``coal_node`` (cement, industry, other plants): the load
 * rides on the node balance right-hand side, and with ``fail_cost``
 * [$/t] a ``fail`` column in ``[0, load]`` lets the model curtail it
 * at that price (unset = hard).  Same fields and LP as ``GasDemand``
 * (shared ``CarrierFailDemandLP``).  A high ``fail_cost`` gives the
 * non-power users priority over the power plants; a lower one makes
 * them compete for the same stockpiles and conveyors.
 */

#pragma once

#include <gtopt/carrier.hpp>
#include <gtopt/field_sched.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>
#include <gtopt/single_id.hpp>

namespace gtopt
{

/**
 * @struct CoalDemand
 * @brief Scheduled coal offtake with an optional curtailment price.
 */
struct CoalDemand
{
  static constexpr LPClassName class_name {"CoalDemand"};
  static constexpr Carrier carrier = Carrier::Coal;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)
  OptName type {};  ///< "transport", "heating", "industry", …

  /// The ``CoalNode`` the demand draws from (uid or name).
  SingleId coal_node {unknown_uid};
  /// Scheduled offtake [t/h] per (stage, block).  Default 0.
  OptTBRealFieldSched load {};
  /// Curtailment cost [$/t] per stage.  Unset = hard (no fail column).
  OptTRealFieldSched fail_cost {};
};

}  // namespace gtopt
