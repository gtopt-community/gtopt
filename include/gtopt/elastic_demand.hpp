/**
 * @file      elastic_demand.hpp
 * @brief     Stepwise price-responsive (elastic) demand curve of a
 *            carrier demand
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Optional ``elastic`` member of a carrier demand (``DieselDemand``,
 * ``FirewoodDemand``, ``LpgDemand``, ``KeroseneDemand``,
 * ``ThermalDemand``, …; read by ``CarrierFailDemandLP``).  Without it
 * the demand keeps its fail-priced shape (``load`` on the balance row,
 * one ``fail`` column at ``fail_cost``) and the LP is unchanged.
 *
 * The scheduled ``load`` is the **reference quantity** D0 of the
 * demand curve (per block).  The curve is approximated by steps, as
 * in the TIMES elastic-demand (partial-equilibrium) formulation:
 *
 *  - **down steps** (curtailment below D0): column
 *    ``c_k ∈ [0, share_k · D0]``, cost ``price_k · Δt``, +1 in the node
 *    balance (it relieves the withdrawal).  ``price_k`` is the marginal
 *    willingness to pay of that slice of the demand [$/unit];
 *  - **up steps** (extra consumption above D0 when the commodity is
 *    cheap): column ``x_k ∈ [0, share_k · D0]``, cost ``−price_k · Δt``
 *    (a benefit), −1 in the node balance;
 *  - the rest of D0 (``1 − Σ down shares``) keeps the demand's own
 *    ``fail`` column at ``fail_cost`` (unset = hard).
 *
 * The node balance dual is then the marginal willingness to pay of the
 * step that is at the margin: the price of a partly served step.
 *
 * Steps are given explicitly (``down_shares`` / ``down_prices``,
 * ``up_shares`` / ``up_prices``) or generated exactly as TIMES does
 * (ETSAP TIMES documentation Part II, "Demand functions", and the
 * ``ELASTCOST`` / ``BND_ELAST`` terms of ``eqobjels.mod``), from
 *
 *   | gtopt                         | TIMES        |
 *   |-------------------------------|--------------|
 *   | ``reference_price`` P0        | COM_BPRICE   |
 *   | the ``load`` D0               | COM_PROJ·COM_FR |
 *   | ``elasticity`` / ``elasticity_up`` E | COM_ELAST LO / UP |
 *   | ``steps`` / ``steps_up`` n    | COM_STEP LO / UP |
 *   | ``max_down`` / ``max_up`` V   | COM_VOC LO / UP |
 *
 * The curve is P(D) = P0 · (D / D0)^(1/E) with E < 0 (a positive input
 * is negated, as TIMES does).  Each side is split into n equal steps of
 * width V·D0/n; step j is priced at the curve **mid-point**:
 * down P0·(1 − (j − ½)·V/n)^(1/E), up P0·(1 + (j − ½)·V/n)^(1/E).
 * Explicit steps win over generated ones on the same side.
 */

#pragma once

#include <expected>
#include <string>
#include <utility>
#include <vector>

#include <gtopt/basic_types.hpp>

namespace gtopt
{

/**
 * @struct ElasticDemand
 * @brief Demand-curve parameters (explicit steps or TIMES-style).
 */
struct ElasticDemand
{
  /// Reference price P0 [$/unit] at the reference quantity (the load).
  OptReal reference_price {};
  /// Own-price elasticity E of the down side (e.g. -0.5; the sign is
  /// ignored, as in TIMES).  0 is not allowed (leave ``elastic`` unset).
  OptReal elasticity {};
  /// Elasticity of the up side.  Default: ``elasticity``.
  OptReal elasticity_up {};
  /// Number of equal-width down steps (TIMES COM_STEP LO).  Default 1.
  OptInt steps {};
  /// Number of up steps (COM_STEP UP).  Default: ``steps``.
  OptInt steps_up {};
  /// Maximum relative reduction below the load, 0..1 (COM_VOC LO).
  /// Default 0.5.
  OptReal max_down {};
  /// Maximum relative increase above the load, >= 0 (COM_VOC UP).
  /// Default 0 (no up steps).
  OptReal max_up {};

  /// Explicit down steps: shares of the load (Σ <= 1) and their prices.
  Array<Real> down_shares {};
  Array<Real> down_prices {};  ///< [$/unit], one per down share.
  /// Explicit up steps: shares of the load and their prices.
  Array<Real> up_shares {};
  Array<Real> up_prices {};  ///< [$/unit], one per up share.
};

using OptElasticDemand = std::optional<ElasticDemand>;

/// One step of the stepwise demand curve.
struct ElasticStep
{
  double share {0.0};  ///< Width as a fraction of the load.
  double price {0.0};  ///< Marginal willingness to pay [$/unit].
};

/// Down and up steps of a demand curve.
struct ElasticSteps
{
  std::vector<ElasticStep> down;
  std::vector<ElasticStep> up;
};

inline constexpr Int default_elastic_steps = 1;
inline constexpr double default_elastic_max_down = 0.5;

/// P(D) = P0 (D/D0)^(-1/|E|) at the relative quantity @p x = D/D0.
[[nodiscard]] double elastic_curve_price(double p0,
                                         double elasticity,
                                         double x);

/// The steps of @p e (explicit or generated); an error string when the
/// parameters are inconsistent (lengths, signs, Σ down shares > 1).
[[nodiscard]] std::expected<ElasticSteps, std::string> make_elastic_steps(
    const ElasticDemand& e);

}  // namespace gtopt
