/**
 * @file      reported_emission.hpp
 * @brief     Objective cost of a column whose emissions are only reported
 *            in the cost objective and counted in the emissions objective
 * @date      Fri Dec 11 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Some physical flows emit but are not generators, so no
 * `EmissionSource` carries their emissions: the LNG flare (CO₂ of the
 * burnt gas plus the unburnt methane slip), the fuel gas of a
 * regasifier, ...  Nobody is charged for them, so the COST objective
 * only reports them (output streams), never prices them.  The
 * EMISSIONS objective (`model_options.objective_mode = "emissions"`)
 * minimizes the physical tCO₂-eq, so there they must enter: a flare
 * seen as emission-free would be preferred to burning the same gas in a
 * plant, which inverts the result.
 *
 * `reported_emission_cost` is the single switch every such column uses
 * for its objective coefficient (per unit of the column, before the
 * block / stage factors of `CostHelper`):
 *
 *   cost mode:       money_cost                   [$ / unit]
 *   emissions mode:  co2 + gwp_ch4 · ch4          [tCO₂-eq / unit]
 *
 * In the emissions objective the money cost is dropped, like a
 * generator's `gcost` and fuel price (`GeneratorLP`): the objective is
 * in tonnes of the reference emission zone (`emission_slack_zone`), and
 * a flow outside every zone is counted with weight 1 — one tonne of
 * the reference zone per physical tonne.  Under `emission_slack_zone =
 * "none"` (every zone at its absolute price) the weight stays 1.
 */

#pragma once

#include <gtopt/planning_options_lp.hpp>

namespace gtopt
{

/// GWP100 of fossil methane [tCO₂-eq/tCH₄] (IPCC AR6 WG1 Table 7.15),
/// the CO₂-eq weight of every reported methane stream.
inline constexpr double ch4_gwp100_fossil = 29.8;

/// Physical emissions of one unit of an LP column [t / column unit].
struct ReportedEmission
{
  double co2 {0.0};  ///< [tCO₂ / unit]
  double ch4 {0.0};  ///< [tCH₄ / unit]

  /// CO₂-equivalent [tCO₂-eq / unit] with the GWP100 of fossil CH₄.
  [[nodiscard]] constexpr double co2e() const noexcept
  {
    return co2 + (ch4_gwp100_fossil * ch4);
  }
};

/// Objective coefficient per unit of a column whose emissions are
/// REPORTED in the cost objective and COUNTED in the emissions
/// objective (see the file comment): @p money_cost [$ / unit] under the
/// cost objective, the CO₂-eq of @p emission [tCO₂-eq / unit] under
/// `objective_mode = "emissions"`.  Pass an empty `ReportedEmission` for
/// a money-only flow (a fuel purchase, a cargo release): it then costs
/// nothing in the emissions objective, like a generator's fuel price.
[[nodiscard]] constexpr double reported_emission_cost(
    const PlanningOptionsLP& options,
    double money_cost,
    const ReportedEmission& emission)
{
  return options.is_emissions_objective() ? emission.co2e() : money_cost;
}

}  // namespace gtopt
