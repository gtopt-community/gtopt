/**
 * @file      firewood_demand.hpp
 * @brief     Firewood demand (fail-priced or elastic) at a firewood_node
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Offtake of firewood (leña) at ``firewood_node``: the scheduled ``load``
 * [t/h] rides on the node balance right-hand side; ``fail_cost``
 * [$/t] prices its curtailment (unset = hard), and the optional
 * ``elastic`` curve (``elastic_demand.hpp``) makes it price
 * responsive with TIMES-style steps.  Shared ``CarrierFailDemandLP``.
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

/// Scheduled firewood (leña) offtake; fail-priced or elastic.
struct FirewoodDemand
{
  static constexpr LPClassName class_name {"FirewoodDemand"};
  static constexpr Carrier carrier = Carrier::Firewood;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)
  OptName type {};  ///< "residential", "commercial", "industry", …

  /// The ``FirewoodNode`` the demand draws from (uid or name).
  SingleId firewood_node {unknown_uid};
  /// Scheduled (reference) offtake [t/h] per (stage, block).
  OptTBRealFieldSched load {};
  /// Curtailment cost [$/t] per stage.  Unset = hard (no fail column).
  OptTRealFieldSched fail_cost {};
  /// Optional stepwise demand curve (unset = fail-priced shape).
  OptElasticDemand elastic {};
};

}  // namespace gtopt
