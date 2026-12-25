/**
 * @file      coal_generator_link.hpp
 * @brief     A generator burning coal (one grade or a blend) from coal nodes
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A ``CoalGeneratorLink`` makes ``generator`` burn coal drawn from
 * ``coal_node`` (one node) or from the nodes of ``blend`` (one node per
 * grade).  Per block it has one draw column t_n [t/h] per node, stamped
 * −1 into that node's balance row, and one heat row
 *
 *   Σ_n w_n · t_n = Σ_legs coef · col        (heat input of the unit)
 *
 * where the legs are ``heat_rate · P`` when the link sets ``heat_rate``,
 * else the generator's own fuel curve (``Generator.heat_rate``,
 * ``heat_rate_segments``, committed ``Commitment.noload_fuel``):
 *
 *   * graded nodes (``CoalNode.grade`` set on every node): w_n = the
 *     grade's ``heating_value`` [GJ/t] and the curve is in GJ/MWh;
 *   * one ungraded node: w = 1 and the curve is in t/MWh.
 *
 * Optional blend limits, all linear: per node ``min_share`` /
 * ``max_share`` of the tonnes, ``max_sulfur`` (Σ S_n t_n ≤ S̄ Σ t_n) and
 * ``min_heating_value`` (Σ HV_n t_n ≥ H̲ Σ t_n).
 *
 * Emissions per grade: the grade's ``emission_factors`` [t / t coal] on
 * its draw column, or the link ``fuel``'s factors for a node whose grade
 * has none.  With a ``Generator.fuel_schedule`` the link draws only in
 * the periods whose declared fuel is coal.
 *
 * The coal price is paid on the supplies and routes and reaches the
 * generator through the node duals; ``gcost`` should carry non-fuel
 * VOM only.
 *
 * ### JSON example
 * ```json
 * {"uid": 1, "name": "u1_burn", "generator": "u1", "heat_rate": 9.5,
 *  "blend": [{"coal_node": "plant_bit"},
 *            {"coal_node": "plant_sub", "max_share": 0.6}],
 *  "max_sulfur": 0.01}
 * ```
 */

#pragma once

#include <gtopt/carrier.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>
#include <gtopt/single_id.hpp>

namespace gtopt
{

/// One grade node of a burner blend.
struct CoalBlendShare
{
  SingleId coal_node {unknown_uid};  ///< ``CoalNode`` (one grade)
  OptReal min_share {};  ///< Minimum share of the tonnes [p.u.]
  OptReal max_share {};  ///< Maximum share of the tonnes [p.u.]
};

/**
 * @struct CoalGeneratorLink
 * @brief Fuel draw of a generator from one or several ``CoalNode``s.
 */
struct CoalGeneratorLink
{
  static constexpr LPClassName class_name {"CoalGeneratorLink"};
  static constexpr Carrier carrier = Carrier::Coal;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)
  OptName type {};  ///< Optional tag

  SingleId generator {unknown_uid};  ///< The burning ``Generator``
  /// The ``CoalNode`` it draws from (exclusive with ``blend``).
  OptSingleId coal_node {};
  /// Grade nodes burnt together (exclusive with ``coal_node``).
  Array<CoalBlendShare> blend {};
  /// Heat input per MWh: [GJ/MWh] on graded nodes, [t/MWh] on one
  /// ungraded node.  Unset = the generator's own fuel curve.
  OptReal heat_rate {};
  /// Maximum sulfur of the blend [p.u. by mass].
  OptReal max_sulfur {};
  /// Minimum average heating value of the blend [GJ/t].
  OptReal min_heating_value {};
  /// ``Fuel`` whose emission factors [t / t] apply to the draw of nodes
  /// whose grade has no emission factors of its own.
  OptSingleId fuel {};
};

}  // namespace gtopt
