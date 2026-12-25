/**
 * @file      kerosene_demand.hpp
 * @brief     Kerosene demand (fail-priced or elastic) at a kerosene_node
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Offtake of kerosene (parafina) at ``kerosene_node``: the scheduled ``load``
 * [m³/h] rides on the node balance right-hand side; ``fail_cost``
 * [$/m³] prices its curtailment (unset = hard), and the optional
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

/// Scheduled kerosene (parafina) offtake; fail-priced or elastic.
struct KeroseneDemand
{
  static constexpr LPClassName class_name {"KeroseneDemand"};
  static constexpr Carrier carrier = Carrier::Kerosene;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)
  OptName type {};  ///< "residential", "commercial", "industry", …

  /// The ``KeroseneNode`` the demand draws from (uid or name).
  SingleId kerosene_node {unknown_uid};
  /// Scheduled (reference) offtake [m³/h] per (stage, block).
  OptTBRealFieldSched load {};
  /// Curtailment cost [$/m³] per stage.  Unset = hard (no fail column).
  OptTRealFieldSched fail_cost {};
  /// Optional stepwise demand curve (unset = fail-priced shape).
  OptElasticDemand elastic {};
};

}  // namespace gtopt
