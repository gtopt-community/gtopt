/**
 * @file      fuel_oil_generator_link.hpp
 * @brief     A generator burning fuel oil drawn from a fuel-oil node
 * @date      Sun Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A ``FuelOilGeneratorLink`` makes ``generator`` draw its fuel from
 * ``fuel_oil_node`` in every block:
 *
 *   * ``heat_rate`` set [m³/MWh]: draw = heat_rate · P;
 *   * ``heat_rate`` unset: draw along the generator's **own fuel
 *     curve** — scalar ``Generator.heat_rate``, piecewise
 *     ``heat_rate_segments`` and committed ``Commitment.noload_fuel`` —
 *     which must then be in m³/MWh (the same legs as ``Fuel`` offtake).
 *
 * The fuel-oil price is paid on the supplies and routes and reaches
 * the generator through the node dual; the generator's ``gcost``
 * should carry non-fuel VOM only.
 *
 * ``fuel`` names a ``Fuel`` whose ``emission_factors`` [t / m³] apply
 * to the fuel oil drawn (one synthesized ``EmissionSource`` per
 * covering zone and pollutant).  With a ``Generator.fuel_schedule``
 * the link draws only in the periods whose declared fuel is fuel oil.
 * A dual-fuel unit (e.g. diesel + fuel oil) has one generator link
 * per carrier and declares the active fuel with ``fuel_schedule``.
 *
 * ### JSON example
 * ```json
 * {"uid": 1, "name": "g1_fo", "generator": "g1",
 *  "fuel_oil_node": "plant", "heat_rate": 0.27}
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
 * @struct FuelOilGeneratorLink
 * @brief Fuel draw of a generator from a ``FuelOilNode``.
 */
struct FuelOilGeneratorLink
{
  static constexpr LPClassName class_name {"FuelOilGeneratorLink"};
  static constexpr Carrier carrier = Carrier::FuelOil;

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)
  OptName type {};  ///< Optional tag

  SingleId generator {unknown_uid};  ///< The burning ``Generator``
  SingleId fuel_oil_node {unknown_uid};  ///< The ``FuelOilNode`` it draws from
  /// Fuel oil per MWh [m³/MWh].  Unset = the generator's own fuel curve.
  OptReal heat_rate {};
  /// ``Fuel`` whose emission factors [t / m³] apply to the draw.
  OptSingleId fuel {};
};

}  // namespace gtopt
