/**
 * @file      thermal_demand.hpp
 * @brief     Thermal demand (fail-priced or elastic) at a thermal_node
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Offtake of useful heat at ``thermal_node``: the scheduled ``load``
 * [MW_th] rides on the node balance right-hand side; ``fail_cost``
 * [$/MWh_th] prices its curtailment (unset = hard), and the optional
 * ``elastic`` curve (``elastic_demand.hpp``) makes it price
 * responsive with TIMES-style steps.  Shared ``CarrierFailDemandLP``.
 *
 * The useful-heat demand of a heat node (region × sector × end use):
 * the technologies that serve it are ``CarrierConverter``s into the
 * node (stoves from the fuel nodes, heat pumps from a ``Bus``).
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

/// Scheduled useful heat offtake; fail-priced or elastic.
struct ThermalDemand
{
  static constexpr LPClassName class_name {"ThermalDemand"};
  static constexpr Carrier carrier = Carrier::Thermal;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)
  OptName type {};  ///< "space_heating", "water_heating", "cooking", …

  /// The ``ThermalNode`` the demand draws from (uid or name).
  SingleId thermal_node {unknown_uid};
  /// Scheduled (reference) offtake [MW_th] per (stage, block).
  OptTBRealFieldSched load {};
  /// Curtailment cost [$/MWh_th] per stage.  Unset = hard (no fail column).
  OptTRealFieldSched fail_cost {};
  /// Optional stepwise demand curve (unset = fail-priced shape).
  OptElasticDemand elastic {};

  /// End-use metadata (LEAP / TIMES demand-tree vocabulary; report
  /// only, no LP effect).  ``sector``: "residential", "commercial",
  /// "public", "industry"; ``end_use``: "space_heating",
  /// "water_heating", "cooking"; ``region``: free text (e.g. "araucania").
  OptName sector {};
  OptName end_use {};
  OptName region {};
};

}  // namespace gtopt
