/**
 * @file      coal_grade.hpp
 * @brief     Coal grade: heating value, sulfur and emissions per tonne
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Bituminous, sub-bituminous, … coals differ in heating value, sulfur
 * and CO₂ per tonne.  A ``CoalGrade`` carries those properties; a
 * ``CoalNode`` holds one grade, and a ``CoalGeneratorLink`` with a
 * ``blend`` burns several grades at the burner with
 *
 *   Σ_g HV_g · t_g = heat input of the unit       [GJ/h]
 *
 * plus optional linear blend limits (shares, maximum sulfur, minimum
 * average heating value).  Emissions are counted per grade:
 * ``emission_factors[]`` [t pollutant / t coal] × the tonnes of that
 * grade burnt (the existing ``EmissionSource`` / ``EmissionZone``
 * accounting).  Grades never mix before the burner: the quality of a
 * mixed pile (pooling) is out of scope.
 *
 * No LP rows of its own.
 *
 * ### JSON example
 * ```json
 * {"uid": 1, "name": "bituminous", "heating_value": 25.8,
 *  "sulfur": 0.008,
 *  "emission_factors": [{"emission": "co2", "combustion": 2.44}]}
 * ```
 */

#pragma once

#include <gtopt/fuel.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/object.hpp>

namespace gtopt
{

/**
 * @struct CoalGrade
 * @brief Properties of one coal quality (per tonne as received).
 */
struct CoalGrade
{
  static constexpr LPClassName class_name {"CoalGrade"};

  Uid uid {unknown_uid};  ///< Unique identifier
  Name name {};  ///< Human-readable name
  OptActive active {};  ///< Activation status (default: active)
  OptName type {};  ///< "bituminous", "sub_bituminous", "lignite", …

  /// Net (lower) heating value [GJ/t], as received.  Required for a
  /// grade burnt in a blend.
  OptReal heating_value {};
  /// Sulfur content [p.u. by mass].  Default 0.
  OptReal sulfur {};
  /// Emission factors per tonne of this grade [t pollutant / t]
  /// (stack: ``combustion``; well-to-stack chain: ``upstream``).
  Array<FuelEmissionFactor> emission_factors {};
};

}  // namespace gtopt
