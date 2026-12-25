/**
 * @file      reservoir_production_factor_lp.hpp
 * @brief     LP representation of reservoir-dependent turbine production factor
 * @date      Mon Mar 10 17:00:00 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Provides the `ReservoirProductionFactorLP` class which manages the LP
 * coefficient update for turbines whose conversion rate varies with
 * the hydraulic head (reservoir volume).
 *
 * During the initial LP build (`add_to_lp`), this class locates the
 * turbine's conversion-rate constraint row and the waterway flow column,
 * stores their indices, and computes the initial conversion rate from
 * the reservoir's initial volume (`eini`).
 *
 * During SDDP forward-pass iterations, `update_conversion_coeff()`
 * recomputes the conversion rate from the current reservoir volume and
 * calls `LinearInterface::set_coeff()` to update the LP matrix in-place.
 *
 * `model_options.production_factor_mode` (`ProductionFactorMode`):
 *   * `fixed`: `update_lp` is a no-op (the turbine's `production_factor`).
 *   * `iterative` (default): the coefficient above.
 *   * `taylor`: `add_to_lp` turns the conversion row into `gen ≤ …` and
 *     adds the guard row `gen ≤ eff·pf_cap·q`; `update_taylor_plane()`
 *     writes the first-order plane of `pf(V)·q` at `(V0, q0)` into the
 *     conversion row on the reservoir's own `eini` / `efin` columns
 *     (`V = (eini + efin) / 2`, the volume the iterative mode evaluates):
 *     ```text
 *     gen − eff·pf(V0)·q − ½·eff·pf'(V0)·q0·(eini + efin)
 *         ≤ −eff·pf'(V0)·q0·V0
 *     ```
 *     In SDDP the `eini` column of a phase's first stage is the incoming
 *     state column, so the head term is part of its reduced cost and the
 *     existing cut code carries it into the cut coefficient.
 *
 * `model_options.lossless`, turbine paired with a pump: `taylor` runs as
 * `iterative` on one signed flow, and any mode as `fixed` on two columns
 * (the pump converts at the build-time rate of the turbine).
 *
 * The LP side lives in `HeadFactorLink` (head_factor_link.hpp), shared
 * with the hydro `OperatingMap` hosts; this class supplies the curve
 * (`SegmentHeadCurve`) and the turbine / reservoir lookups.
 */

#pragma once

#include <gtopt/head_factor_link.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/reservoir_enums.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/reservoir_production_factor.hpp>
#include <gtopt/sddp_common.hpp>
#include <gtopt/turbine_lp.hpp>
#include <gtopt/update_context.hpp>

namespace gtopt
{

class LinearInterface;
class SimulationLP;
class SystemLP;

/**
 * @brief LP representation of a ReservoirProductionFactor element
 *
 * Stores per-(scenario,stage,block) row/column indices for the turbine
 * conversion-rate constraint so that the coefficient can be updated
 * when the reservoir volume changes during SDDP iterations.
 */
class ReservoirProductionFactorLP : public ObjectLP<ReservoirProductionFactor>
{
public:
  explicit ReservoirProductionFactorLP(const ReservoirProductionFactor& pre,
                                       InputContext& ic)
      : ObjectLP<ReservoirProductionFactor>(pre, ic, Element::class_name)
  {
  }

  [[nodiscard]] constexpr auto&& production_factor(this auto&& self) noexcept
  {
    return self.object();
  }

  [[nodiscard]] constexpr auto turbine_sid() const noexcept
  {
    return TurbineLPSId {production_factor().turbine};
  }

  [[nodiscard]] constexpr auto reservoir_sid() const noexcept
  {
    return ReservoirLPSId {production_factor().reservoir};
  }

  /// Evaluate the piecewise-linear production factor at the given volume
  [[nodiscard]] auto compute_production_factor(Real volume) const noexcept
      -> Real
  {
    return evaluate_production_factor(production_factor().segments, volume);
  }

  /// Return the mean (fallback) production factor value
  [[nodiscard]] constexpr auto mean_production_factor() const noexcept -> Real
  {
    return production_factor().mean_production_factor_or_default();
  }

  /**
   * @brief Register this production factor element in the LP
   *
   * Locates the turbine's conversion rows and the waterway's flow columns,
   * stores their indices for later coefficient updates.  The initial
   * conversion-rate coefficient is set during TurbineLP::add_to_lp().
   */
  [[nodiscard]] bool add_to_lp(const SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);

  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  /**
   * @brief Update the conversion-rate LP coefficient based on reservoir volume
   *
   * Determines the current reservoir volume from the previous LP solution
   * (`vavg = (vini + vfin) / 2`), falling back to the JSON `eini` value when
   * no previous solution is available (first stage of first phase).
   *
   * Evaluates the piecewise-linear production factor at that volume and sets
   * the turbine conversion coefficient to `-prod_factor` for every (row, col)
   * pair stored for the given (scenario, stage).
   *
   * @return Number of LP coefficients modified (0 if unchanged or skipped)
   */
  [[nodiscard]] int update_lp(SystemLP& sys,
                              const ScenarioLP& scenario,
                              const StageLP& stage);

  /**
   * @brief Update the conversion-rate LP coefficient for a given volume
   *
   * Evaluates the piecewise-linear production factor at @p volume and sets
   * the coefficient to `-prod_factor` for every (row, col) pair stored for the
   * given (scenario, stage).  The negative sign matches the turbine
   * conversion-row convention: `generation − efficiency × prod_factor × flow =
   * 0`.
   *
   * @param li   The linear interface to modify
   * @param suid Scenario UID
   * @param tuid Stage UID
   * @param volume Current reservoir volume [hm³]
   * @return Number of coefficients updated
   */
  auto update_conversion_coeff(LinearInterface& li,
                               ScenarioUid suid,
                               StageUid tuid,
                               Real volume) -> int
  {
    return m_link_.update_conversion_coeff(li, suid, tuid, volume, curve());
  }

  /**
   * @brief Write the Taylor plane of `pf(V)·q` at `(volume, q0)` (taylor
   *        mode)
   *
   * `q0` per block is the turbine flow of the last optimal solve of
   * @p li (kept from the previous update when no solution is available;
   * 0 before the first solve, i.e. the plane starts as `pf(V0)·q`).
   * Sets, for every block of the (scenario, stage):
   * `coef(q) = −eff·pf(V0)`, `coef(eini) = coef(efin) = −½·eff·pf'(V0)·q0`
   * and the row upper bound `−eff·pf'(V0)·q0·V0`.
   *
   * @return Number of blocks updated
   */
  auto update_taylor_plane(LinearInterface& li,
                           ScenarioUid suid,
                           StageUid tuid,
                           Real volume,
                           const ReservoirRefCache& rc) -> int
  {
    return m_link_.update_taylor_plane(li, suid, tuid, volume, rc, curve());
  }

  /// Per-block conversion row and flow column indices for coefficient updates
  using CoeffIndex = HeadCoeffIndex;

  /// Name of the taylor-mode guard row `gen ≤ eff·pf_cap·q`.
  static constexpr std::string_view HeadCapName = HeadFactorLink::HeadCapName;

  using BCoeffMap = HeadFactorLink::BCoeffMap;

  /// Access stored coefficient indices for a given (scenario, stage)
  [[nodiscard]] auto coeff_indices_at(ScenarioUid suid, StageUid tuid) const
      -> const BCoeffMap&
  {
    return m_link_.coeff_indices_at(suid, tuid);
  }

  /// Check if coefficient indices are available for a given (scenario, stage)
  [[nodiscard]] auto has_coeff_indices(ScenarioUid suid, StageUid tuid) const
      -> bool
  {
    return m_link_.has_coeff_indices(suid, tuid);
  }

private:
  /// The curve of this element (a view of its segments; built per call,
  /// so it never dangles when the collection moves the element).
  [[nodiscard]] SegmentHeadCurve curve() const noexcept
  {
    return SegmentHeadCurve {production_factor().segments};
  }

  /// Rows, columns, reservoir caches and mode (shared engine).
  HeadFactorLink m_link_ {HeadSide::turbine};
};

// Pin the data-struct constant value so an accidental rename of the
// `ReservoirProductionFactor::class_name` literal fails the build (LP row
// labels and CSV outputs depend on the exact string
// `"ReservoirProductionFactor"`).
static_assert(ReservoirProductionFactorLP::Element::class_name
                  == LPClassName {"ReservoirProductionFactor"},
              "ReservoirProductionFactor::class_name must remain "
              "\"ReservoirProductionFactor\"");

}  // namespace gtopt
