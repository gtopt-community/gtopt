/**
 * @file      firewood_generator_link.hpp
 * @brief     A generator burning firewood drawn from a firewood node
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A ``FirewoodGeneratorLink`` (biomass power plant) makes ``generator`` draw
 * its fuel from
 * ``firewood_node`` in every block:
 *
 *   * ``heat_rate`` set [t/MWh]: draw = heat_rate · P;
 *   * ``heat_rate`` unset: draw along the generator's **own fuel
 *     curve** — scalar ``Generator.heat_rate``, piecewise
 *     ``heat_rate_segments`` and committed ``Commitment.noload_fuel`` —
 *     which must then be in t/MWh (the same legs as ``Fuel`` offtake).
 *
 * The firewood price is paid on the supplies and reaches the
 * generator through the node dual; the generator's ``gcost`` should
 * carry non-fuel VOM only.
 *
 * ``fuel`` names a ``Fuel`` whose ``emission_factors`` [t / t] apply
 * to the firewood drawn (one synthesized ``EmissionSource`` per covering
 * zone and pollutant).  With a ``Generator.fuel_schedule`` the link
 * draws only in the periods whose declared fuel is firewood.
 *
 * ### JSON example
 * ```json
 * {"uid": 1, "name": "bio1_burn", "generator": "bio1",
 *  "firewood_node": "araucania", "heat_rate": 1.6}
 * ```
 */

#pragma once

#include <gtopt/carrier.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>
#include <gtopt/single_id.hpp>

namespace gtopt
{

/**
 * @struct FirewoodGeneratorLink
 * @brief Fuel draw of a generator from an ``FirewoodNode``.
 */
struct FirewoodGeneratorLink
{
  static constexpr LPClassName class_name {"FirewoodGeneratorLink"};
  static constexpr Carrier carrier = Carrier::Firewood;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)
  OptName type {};  ///< Optional tag

  SingleId generator {unknown_uid};  ///< The burning ``Generator``
  SingleId firewood_node {unknown_uid};  ///< The ``FirewoodNode`` it draws from
  /// Firewood per MWh [t/MWh].  Unset = the generator's own fuel curve.
  OptReal heat_rate {};
  /// ``Fuel`` whose emission factors [t / t] apply to the draw.
  OptSingleId fuel {};
};

}  // namespace gtopt
