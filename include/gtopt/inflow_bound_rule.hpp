/**
 * @file      inflow_bound_rule.hpp
 * @brief     Inflow-driven (hydrology-dependent) bound rules
 * @date      Sun Dec  6 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A `RightBoundRule` with `axis = "inflow"` (carried by
 * `Waterway.fmin_rule` / `FlowRight.fmin_rule`) maps the SAME-STAGE
 * natural inflow — the summed `discharge` of named Flows — to a minimum
 * flow:
 *
 *   fmin_b = clamp(constant_i + slope_i · Q_b, floor, cap)
 *
 * with `Q_b` the per-block inflow (`aggregate = "block"`) or the stage
 * duration-weighted mean (`aggregate = "stage_mean"`).
 *
 * ### Why this is admissible under SDDP
 *
 * The inflow is exogenous data: in every LP gtopt builds, a Flow's
 * `discharge` column is pinned by its bounds (lb = ub), and the SDDP
 * backward apertures / sampled forward realizations overwrite those
 * bounds (`FlowLP::update_aperture`).  The rule is evaluated as DATA
 * after that overwrite (`apply_inflow_bound_rules`), so each LP sees the
 * fmin consistent with its OWN inflow.  The rule never becomes a row in
 * Q, hence any function of Q — including the capped / clamped ramp,
 * which is non-convex as a constraint in Q — keeps every LP convex.  It
 * is non-anticipative because Q is the realization of the current
 * stage, which the stage decision observes (hazard–decision timing,
 * the same information structure as the inflow itself); it is never
 * indexed by scenario id, which would leak the future of a scenario
 * into the policy.  A Flow with `inflow_model` (AR inflow) is refused:
 * its inflow is then an LP variable driven by the lagged-inflow state,
 * the rule would become a non-convex function of the state, and the
 * Benders cuts would be invalid.
 *
 * Month filter and combination: segments may carry `months` (the rule
 * of a stage is the function of the segments listed for its month; a
 * month without one leaves the rule inactive, the element's own `fmin`
 * applies), and `combine = "max"` takes `max(fmin, rule)` instead of
 * replacing `fmin`.  Both are per-stage data choices: the rule stays a
 * bound delta, convexity and non-anticipativity are unchanged.
 *
 * PLP precedent: genpdmaule.f `friego_corr = min(1, …QAflMaule…)`,
 * recomputed per aperture and applied in the RHS.
 */

#pragma once

#include <concepts>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/right_bound_rule.hpp>
#include <gtopt/sparse_col.hpp>

namespace gtopt
{

class FlowLP;
class LinearInterface;
class ScenarioLP;
class StageLP;
class SystemContext;

/// Per-block inflow expression of one (scenario, stage): `Q_b =
/// constant_b + Σ_{c ∈ cols_b} lowb(c)`, where `cols_b` are the pinned
/// Flow discharge columns and `constant_b` collects the flows that have
/// no column in the cell (folded by `lp_reduction`).
struct InflowTerm
{
  std::vector<ColIndex> cols {};
  double constant {0.0};
};

using InflowTerms = BIndexHolder<InflowTerm>;

/// Resolved, validated inflow-axis rule of one LP element.
///
/// Holds a COPY of the rule (LP elements live in vectors and move) and
/// the positions of the referenced Flows in the `FlowLP` collection.
class InflowRuleSource
{
public:
  /// Resolve the rule's Flows and validate it.
  ///
  /// @throws std::invalid_argument when the axis is not `inflow`, the
  ///         flow list is empty, a Flow does not exist, or a Flow has
  ///         `inflow_model` (state-dependent AR inflow — non-convex).
  InflowRuleSource(const SystemContext& sc,
                   RightBoundRule rule,
                   std::string owner);

  /// Rule value per block, the inflow taken from the scenario's
  /// `discharge` schedules (LP build time).
  /// @throws std::invalid_argument when an active Flow has no
  ///         `discharge` at a block (the inflow would be undefined).
  [[nodiscard]] auto values_from_schedule(const SystemContext& sc,
                                          const ScenarioLP& scenario,
                                          const StageLP& stage) const
      -> BIndexHolder<double>;

  /// Inflow expression of (scenario, stage): the Flows' pinned discharge
  /// columns (from @p flows, the `FlowLP` collection) plus a constant
  /// for the blocks whose flow has no column.
  [[nodiscard]] auto terms(std::span<const FlowLP> flows,
                           const ScenarioLP& scenario,
                           const StageLP& stage) const -> InflowTerms;

  /// Rule value per block, the inflow read from the CURRENT column
  /// bounds of @p li (post `update_aperture`).
  [[nodiscard]] auto values_from_lp(const InflowTerms& terms,
                                    const LinearInterface& li,
                                    const StageLP& stage) const
      -> BIndexHolder<double>;

  [[nodiscard]] const RightBoundRule& rule() const noexcept { return m_rule_; }

  /// Rule evaluation from per-block inflows (applies `aggregate`).
  ///
  /// Every `values_*` / `evaluate` result is EMPTY when the rule is
  /// inactive in the stage (`RightBoundSegment::months`: no segment for
  /// the stage's month); callers then keep the element's own `fmin`.
  /// Otherwise it holds one value per block, to be combined with the
  /// own `fmin` per `RightBoundRule::combine` (`combine_rule_floor`).
  [[nodiscard]] auto evaluate(const StageLP& stage,
                              const BIndexHolder<double>& inflow) const
      -> BIndexHolder<double>;

private:
  RightBoundRule m_rule_;
  std::vector<std::size_t> m_flow_pos_;
  std::string m_owner_;
};

/// Outcome of one `update_inflow_rule` call.
struct InflowRuleUpdate
{
  int bound_writes {0};  ///< column-bound writes (pure bound deltas)
  int row_writes {0};  ///< row-RHS writes (soft `fmin_fcost` floors)
};

/// An LP element that re-evaluates an inflow-driven rule from the
/// inflow currently pinned in an LP (`apply_inflow_bound_rules`).
template<typename T>
concept HasInflowRuleUpdate = requires(const T& e,
                                       LinearInterface& li,
                                       std::span<const FlowLP> flows,
                                       const ScenarioLP& scenario,
                                       const StageLP& stage) {
  { e.has_inflow_rule() } -> std::same_as<bool>;
  {
    e.update_inflow_rule(li, flows, scenario, stage)
  } -> std::same_as<InflowRuleUpdate>;
};

/// Throws std::invalid_argument unless @p rule is a well-formed inflow
/// rule (axis, non-empty flows, sorted segments).  Shared with the
/// planning validator.
void check_inflow_rule_shape(const RightBoundRule& rule,
                             std::string_view owner);

}  // namespace gtopt
