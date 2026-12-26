/**
 * @file      flow_right_lp.cpp
 * @brief     Implementation of FlowRightLP methods
 * @date      Tue Apr  1 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Unified design:
 *   Each FlowRight installs a single LP column `flow_b` per
 *   (scenario, stage, block), bounded by the resolved `[fmin_b, fmax_b]`
 *   band.  When the `target` schedule is resolved and at least one of
 *   `fcost` / `uvalue` is active, the kink at `target` is expressed via
 *   two non-negative slacks and one equality row:
 *
 *       flow_b − excess_b + fail_b = target_b      (`flow_kink` row)
 *       excess_b ≥ 0,  cost(excess_b) = -uvalue·cf
 *       fail_b   ≥ 0,  cost(fail_b)   = +fcost·cf
 *
 *   When `use_average = true`, the kink machinery is applied once at
 *   stage scope to a single `qeh` column instead of per-block (with
 *   stage-aggregate `target_e = Σ_b dur_ratio_b × target_b` and the
 *   stage-level `scenario_stage_ecost` cost helper).
 *
 *   The helper `attach_flow` is the single point of truth: it creates
 *   the primary column (`[fmin, fmax]`, zero cost) and, when a target
 *   is supplied with at least one non-zero slack cost, installs the
 *   kink slacks and equality row.  It is used identically per-block
 *   and once-per-stage on qeh.
 *
 * The flow right is consumptive: the per-block `flow_b` is subtracted
 * (coefficient -1) from the upstream Junction balance row when
 * `flow_right().junction_a` is set.
 */

#include <algorithm>
#include <format>
#include <optional>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <vector>

#include <gtopt/active_ref.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/flow_lp.hpp>
#include <gtopt/flow_right_lp.hpp>
#include <gtopt/junction_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/water_travel.hpp>

namespace gtopt
{

namespace
{

using FlowMode = FlowRightMode;

/// Resolve the FlowMode once, at construction.  An unknown explicit
/// `flow_mode` is a validate_planning error; when validation is bypassed
/// the LP keeps the historical fallback (legacy `use_average` /
/// per_block) with one warning.
[[nodiscard]] FlowMode resolve_flow_mode(const FlowRight& fr)
{
  if (const auto mode = fr.flow_mode_enum()) {
    return *mode;
  }
  SPDLOG_WARN(
      "FlowRight uid={}: unknown flow_mode '{}'; falling back "
      "to use_average / per_block",
      fr.uid,
      fr.flow_mode.value_or(""));
  return fr.use_average.value_or(false) ? FlowMode::stage_average
                                        : FlowMode::per_block;
}

/// True for a set, strictly positive requirement.  The global
/// `hydro_spill_cost` / `hydro_use_value` fallbacks only apply to
/// such blocks (or, for the use value, to a withdrawing right).
[[nodiscard]] constexpr bool has_positive_target(
    std::optional<Real> target) noexcept
{
  return target.has_value() && *target > 0.0;
}

struct ResolvedBounds
{
  Real fmin {0.0};
  std::optional<Real> target {};
  Real fmax {0.0};
};

/// Resolve the `(fmin, target, fmax)` triple for one scope (a block or
/// a stage).  Defaults:
///   - `fmin` defaults to 0.  When `target` is set and no slack cost is
///     active (neither fcost nor uvalue), `fmin` defaults to `target`
///     so the column collapses to a forced-exact `[target, target]`.
///   - `fmax` defaults to `target` when set, else `fmin` -- EXCEPT for a
///     per-unit usage cost (`target == 0`, negative `uvalue`, no
///     `fcost`; `usage_cost == true`), whose `fmax` defaults to
///     unbounded (`LinearProblem::DblMax`).  Such a flow is a priced
///     use of water (PLP CostoCanelon / CQVar: a positive FO coefficient
///     on an otherwise unbounded column, genpdmaule.f:186-202), not a
///     requirement; defaulting its cap to the zero target silently
///     forbade the flow (and, through an anchor row, the physical arc
///     it prices).  Rewards (`uvalue > 0`) and fcost kinks keep the
///     `target` default -- an unbounded reward would make the LP
///     unbounded, and a target used as the cap stays a cap.
///   - The `rule_cap` parameter clamps fmax (and pulls target / fmin
///     down with it when they exceed the cap).  Pass `LinearProblem::
///     DblMax` to skip the cap.
///
/// Also applies the back-compat reset: a literal `target == 0` with no
/// slack cost on either side (neither fcost nor uvalue) is
/// reinterpreted as "no soft requirement".  A zero target with an
/// active `uvalue` is kept: `target = 0` + negative `uvalue` is the
/// canonical encoding of a plain per-unit usage cost on the whole
/// flow (PLP's CQVar coefficients on the Laja/Maule rights flows),
/// and `target = 0` + positive `uvalue` a per-unit reward (PLP's
/// ValorRiego on delivered irrigation).
ResolvedBounds resolve_bounds(std::optional<Real> raw_fmin,
                              std::optional<Real> raw_target,
                              std::optional<Real> raw_fmax,
                              Real rule_cap,
                              bool fcost_active,
                              bool uvalue_active,
                              bool usage_cost = false)
{
  std::optional<Real> target = raw_target;
  if (target.has_value() && *target == 0.0 && !fcost_active && !uvalue_active) {
    target.reset();
  }
  const bool any_slack_cost = fcost_active || uvalue_active;
  const Real fmin_default =
      (target.has_value() && !any_slack_cost) ? *target : 0.0;
  Real fmin = raw_fmin.value_or(fmin_default);
  const bool unbounded_usage_cost =
      usage_cost && target.has_value() && *target == 0.0;
  Real fmax = raw_fmax.value_or(unbounded_usage_cost ? LinearProblem::DblMax
                                                     : target.value_or(fmin));

  fmax = std::min(fmax, rule_cap);
  if (target.has_value()) {
    target = std::min(*target, fmax);
  }
  fmin = std::min(fmin, fmax);
  if (target.has_value()) {
    fmin = std::min(fmin, *target);
  }
  return ResolvedBounds {
      .fmin = fmin,
      .target = target,
      .fmax = fmax,
  };
}

/// Naming bundle for a flow point's LP entities.  Lets `attach_flow`
/// be invoked identically per-block (`{flow, excess, fail, flow_kink}`)
/// and per-stage (`{qeh, qeh_sp, qeh_sn, qkink}`).
struct FlowNames
{
  std::string_view class_name;
  std::string_view flow_name;
  std::string_view sp_name;
  std::string_view sn_name;
  std::string_view kink_name;
};

/// Output of `attach_flow`.  The kink row is present iff the call passed
/// a target and at least one non-zero slack cost that was not
/// substituted; each slack iff its own cost is non-zero.
/// One-sided substitution (fcost-only or uvalue-only, target fixed at
/// build) folds the slack + row into the primary flow column and
/// reports the elision via `substituted_target` +
/// `substituted_fcost_only` so the caller can cache the target for
/// downstream reconstruction.
struct FlowAttachment
{
  ColIndex flow_col;
  std::optional<ColIndex> excess_col;
  std::optional<ColIndex> fail_col;
  std::optional<RowIndex> kink_row;
  /// Resolved target value used during the one-sided substitution.
  /// `nullopt` when the full-kink path fired or no target was given.
  std::optional<Real> substituted_target;
  /// True iff fcost-only substitution fired (caller reconstructs
  /// `fail = max(0, target − flow)`).  False iff uvalue-only
  /// substitution fired (caller reconstructs
  /// `excess = max(0, flow − target)`).
  bool substituted_fcost_only {false};
};

/// Upper bounds of the two kink slacks.
struct SlackCaps
{
  Real excess {LinearProblem::DblMax};
  Real fail {LinearProblem::DblMax};
};

/// Cap each kink slack at its physically reachable maximum.  The kink
/// `flow − excess + fail = target` only models excess = max(0, flow −
/// target) and fail = max(0, target − flow) when at most one slack is
/// nonzero.  With BOTH slacks unbounded above, the solver can inflate
/// excess and fail together (flow fixed: Δexcess = Δfail) for a net
/// per-unit cost of `sp_cost_cf + sn_cost_cf = (fcost − uvalue)·cf`,
/// which is negative — an UNBOUNDED ray — whenever the excess reward
/// `uvalue` exceeds the shortfall penalty `fcost` (a real PLP datum:
/// e.g. maule_gasto_normal_riego ships uvalue=1100 > fcost=1000).
/// Since flow ∈ [fmin, fmax], excess ≤ fmax − target and fail ≤ target
/// − fmin; bounding the slacks at those caps removes the spurious ray
/// while leaving the true kink optimum untouched.  When fmax is +∞ the
/// flow itself is unbounded (a separate modelling choice), so the
/// excess cap stays +∞ too.  A slack without its twin has no such ray
/// (the row fixes it from the flow) and needs no cap.
[[nodiscard]] constexpr SlackCaps slack_caps(Real fmin,
                                             Real target,
                                             Real fmax,
                                             bool both_slacks,
                                             bool fmax_unbounded) noexcept
{
  SlackCaps caps;
  if (both_slacks) {
    if (!fmax_unbounded) {
      caps.excess = std::max(0.0, fmax - target);
    }
    caps.fail = std::max(0.0, target - fmin);
  }
  return caps;
}

/// Single point of truth for installing one "flow point" into the LP.
/// Used identically in three call sites:
///
///   * per-block, non-avg mode (`fcol = flow_b`, target = target_b,
///     costs from `CostHelper::block_ecost`),
///   * per-block, use_average mode (`fcol = flow_b`, target = nullopt,
///     no kink installed at the block scope),
///   * once-per-stage, use_average mode (`fcol = qeh`, target = target_e,
///     costs from `CostHelper::scenario_stage_ecost`).
///
/// Creates the primary column with `[fmin, fmax]` bounds and zero cost.
/// If `target` is set AND at least one of `sp_cost_cf` / `sn_cost_cf`
/// is non-zero, installs the kink:
///
///     flow_col − excess_col + fail_col = target
///     excess_col ≥ 0,  cost = sp_cost_cf   (negative ⇒ bonus above target)
///     fail_col   ≥ 0,  cost = sn_cost_cf   (positive ⇒ penalty below target)
///
/// With only one slack cost active the slack is substituted into the
/// flow column, unless @p target_moves: a target that a rule cap
/// rewrites after the build (`reapply_bounds`) keeps its row, so the
/// refresh is a right-hand-side write.  The substituted form would also
/// need a new objective constant in every LP (forward, aperture clone,
/// reloaded snapshot), and the aperture clones share the element.
///
/// `fmax` may be `LinearProblem::DblMax` (unbounded above).
template<typename Context>
[[nodiscard]] FlowAttachment attach_flow(LinearProblem& lp,
                                         Real fmin,
                                         Real fmax,
                                         std::optional<Real> target,
                                         Real sp_cost_cf,
                                         Real sn_cost_cf,
                                         bool target_moves,
                                         Uid variable_uid,
                                         FlowNames names,
                                         Context ctx)
{
  // One-sided kink elision (same pattern as DemandLP's failure
  // substitution): when only sn_cost is active (fcost-only soft
  // floor), `fail = target − flow` is the slack; substituting it
  // into the objective folds the slack col + kink row into the
  // primary flow column with cost `−... +obj_constant` baked in.
  // Mirror for sp_cost-only (uvalue-only soft cap).
  //
  // Algebra (fcost-only):
  //   row    : flow + fail = target,  fail ≥ 0,  cost(fail) = sn
  //   substitute fail = target − flow:
  //     cost(fail) × fail = sn × (target − flow)
  //                       = sn × target − sn × flow
  //                         \________/   \_______/
  //                         constant    coef on flow
  //   flow.uppb shrinks to min(fmax, target) since fail ≥ 0 forces
  //   flow ≤ target; the inequality is now expressed as a column
  //   bound rather than as a row.  Saves 1 col + 1 row per scope.
  //
  // The full-kink case (both sp and sn active) still emits the
  // explicit slacks + equality row — the two-sided substitution
  // would conflict and require both bounds to align with target.
  // So does a target that moves after the build (see above).
  Real flow_lowb = fmin;
  Real flow_uppb = fmax;
  Real flow_cost = 0.0;
  const bool has_fail = target.has_value() && sn_cost_cf != 0.0;
  const bool has_excess = target.has_value() && sp_cost_cf != 0.0;
  const bool fcost_only = has_fail && !has_excess && !target_moves;
  const bool uvalue_only = has_excess && !has_fail && !target_moves;
  std::optional<Real> substituted_target;
  bool substituted_fcost_only = false;
  if (fcost_only) {
    flow_uppb = std::min(fmax, *target);
    flow_cost = -sn_cost_cf;  // see derivation above
    lp.add_obj_constant(sn_cost_cf * *target);
    substituted_target = target;
    substituted_fcost_only = true;
  } else if (uvalue_only) {
    // Symmetric mirror: excess = flow − target.
    //   cost(excess) × excess = sp × (flow − target)
    //                         = sp × flow − sp × target
    flow_lowb = std::max(fmin, *target);
    flow_cost = sp_cost_cf;  // sp_cost_cf is negative (bonus)
    lp.add_obj_constant(-sp_cost_cf * *target);
    substituted_target = target;
    substituted_fcost_only = false;
  }
  const auto flow_col = lp.add_col(SparseCol {
      .lowb = flow_lowb,
      .uppb = flow_uppb,
      .cost = flow_cost,
      .class_name = names.class_name,
      .variable_name = names.flow_name,
      .variable_uid = variable_uid,
      .context = ctx,
  });
  FlowAttachment out {
      .flow_col = flow_col,
      .excess_col = std::nullopt,
      .fail_col = std::nullopt,
      .kink_row = std::nullopt,
      .substituted_target = substituted_target,
      .substituted_fcost_only = substituted_fcost_only,
  };

  // Explicit kink: slack column(s) + equality row.  Skipped when the
  // one-sided substitution above folded the kink into the primary column.
  // With one cost only its own slack exists: `flow + fail = target`
  // (flow <= target) or `flow - excess = target` (flow >= target), the
  // same feasible set as the substituted form.
  if ((has_fail || has_excess) && !fcost_only && !uvalue_only) {
    const auto caps = slack_caps(fmin,
                                 *target,
                                 fmax,
                                 has_fail && has_excess,
                                 is_infinity(fmax, lp.infinity()));
    auto row =
        SparseRow {
            .class_name = names.class_name,
            .constraint_name = names.kink_name,
            .variable_uid = variable_uid,
            .context = ctx,
        }
            .equal(*target);
    row[flow_col] = 1.0;
    if (has_excess) {
      const auto excess_col = lp.add_col(SparseCol {
          .lowb = 0.0,
          .uppb = caps.excess,
          .cost = sp_cost_cf,
          .class_name = names.class_name,
          .variable_name = names.sp_name,
          .variable_uid = variable_uid,
          .context = ctx,
      });
      row[excess_col] = -1.0;
      out.excess_col = excess_col;
    }
    if (has_fail) {
      const auto fail_col = lp.add_col(SparseCol {
          .lowb = 0.0,
          .uppb = caps.fail,
          .cost = sn_cost_cf,
          .class_name = names.class_name,
          .variable_name = names.sn_name,
          .variable_uid = variable_uid,
          .context = ctx,
      });
      row[fail_col] = 1.0;
      out.fail_col = fail_col;
    }
    out.kink_row = lp.add_row(std::move(row));
  }
  return out;
}

}  // namespace

FlowRightLP::FlowRightLP(const FlowRight& pflow, const InputContext& ic)
    : ObjectLP<FlowRight>(pflow, ic, Element::class_name)
    , fmin_sched(ic, Element::class_name, id(), std::move(flow_right().fmin))
    , fmax_sched(ic, Element::class_name, id(), std::move(flow_right().fmax))
    , target_sched(
          ic, Element::class_name, id(), std::move(flow_right().target))
    , direction(flow_right().direction.value_or(-1))
    , fcost(ic, Element::class_name, id(), std::move(flow_right().fcost))
    , uvalue_sched(
          ic, Element::class_name, id(), std::move(flow_right().uvalue))
    , m_flow_mode_(resolve_flow_mode(flow_right()))
{
  // Guard rail: an invalid travel-time setting must never be silently
  // read as "no delay" (validate_planning reports the same message).
  if (const auto err = water_travel_error(flow_right()); !err.empty()) {
    throw std::invalid_argument(err);
  }
}

WaterTravelMode FlowRightLP::travel_mode(const SystemContext& sc,
                                         const StageLP& stage) const
{
  return resolve_water_travel_mode(sc,
                                   stage,
                                   flow_right().water_travel(),
                                   flow_right().junction_a.has_value()
                                       && flow_right().junction_b.has_value());
}

bool FlowRightLP::target_follows_rule() const noexcept
{
  // `fmin_rule` never moves the target (resolve_bounds clamps the floor
  // to it), and a `stage_month` cap is the same number at every refresh.
  const auto& rule = flow_right().bound_rule;
  return flow_right().fmax_rule.has_value()
      || (rule.has_value() && axis_uses_reservoir(rule->axis));
}

FlowRightLP::BlockPoint FlowRightLP::resolve_block(
    const StageLP& stage,
    BlockUid buid,
    Real rule_cap,
    const BIndexHolder<double>* rule_fmin,
    const BIndexHolder<double>* rule_fmax) const
{
  // `fcost` / `uvalue` are per-(stage, block), in raw $/(m³/s·h) so that
  // `CostHelper::*_ecost` (which multiplies by block / stage duration)
  // produces $/m³ × m³ totals consistent with `Demand::fcost`.  An unset
  // cell falls back to the global hydro_spill_cost / hydro_use_value
  // ($/m³, ×3600 to share units).
  //
  // The activity flags treat any schedule / non-zero global fallback as
  // "active"; a literal `0.0` global (e.g. test fixtures explicitly
  // zeroing `hydro_spill_cost`) leaves the kink machinery dormant —
  // preserving the legacy `stage_fcost_val > 0.0` decision boundary.
  //
  // The GLOBAL fallbacks are scoped (Maule review R2):
  //   * `hydro_spill_cost` prices an unmet REQUIREMENT, so it only
  //     applies to blocks whose target is > 0.  On a target-0 right it
  //     made the target a hard zero cap (fcost-only kink substitution),
  //     pinning every anchored physical arc to 0.
  //   * `hydro_use_value` values water actually USED, so it only
  //     applies to a right that withdraws water (`junction_a` set) or
  //     carries a requirement (target > 0).  On a target-0
  //     accounting-only right it paid for flow with no water behind
  //     it.
  // Explicit per-element `fcost` / `uvalue` cells are unaffected.
  BlockPoint pt;
  pt.raw_target = target_sched.at(stage.uid(), buid);

  const double global_fc = m_global_fc_.value_or(0.0);
  const double global_uv = m_global_uv_.value_or(0.0);
  const bool global_fc_applies =
      global_fc != 0.0 && has_positive_target(pt.raw_target);
  const bool global_uv_applies = global_uv != 0.0
      && (flow_right().junction_a.has_value()
          || has_positive_target(pt.raw_target));
  pt.fcost = fcost.optval(stage.uid(), buid)
                 .value_or(global_fc_applies ? global_fc * 3600.0 : 0.0);
  pt.uvalue = uvalue_sched.optval(stage.uid(), buid)
                  .value_or(global_uv_applies ? global_uv * 3600.0 : 0.0);
  const bool fcost_active = fcost.has_value() || global_fc_applies;
  const bool uvalue_active = uvalue_sched.has_value() || global_uv_applies;

  auto raw_fmin = fmin_sched.at(stage.uid(), buid);
  if (rule_fmin != nullptr && m_fmin_rule_src_.has_value()) {
    // Rule value combined with the own fmin (`combine`); none (rule
    // inactive in the stage's month): the own fmin.
    if (const auto it = rule_fmin->find(buid); it != rule_fmin->end()) {
      raw_fmin = combine_rule_floor(
          m_fmin_rule_src_->rule().combine, it->second, raw_fmin);
    }
  }
  auto raw_fmax = fmax_sched.at(stage.uid(), buid);
  if (rule_fmax != nullptr) {
    // Rule value, never above the own fmax; none (rule inactive in the
    // stage's month): the own fmax.
    if (const auto it = rule_fmax->find(buid); it != rule_fmax->end()) {
      raw_fmax = combine_rule_cap(it->second, raw_fmax);
    }
  }

  const auto rb = resolve_bounds(raw_fmin,
                                 pt.raw_target,
                                 raw_fmax,
                                 rule_cap,
                                 fcost_active,
                                 uvalue_active,
                                 !fcost_active && pt.uvalue < 0.0);
  pt.fmin = rb.fmin;
  pt.target = rb.target;
  pt.fmax = rb.fmax;
  return pt;
}

bool FlowRightLP::add_to_lp(SystemContext& sc,
                            const ScenarioLP& scenario,
                            const StageLP& stage,
                            LinearProblem& lp)
{
  static constexpr auto ampl_name = Element::class_name.snake_case();
  static constexpr auto cname = Element::class_name.full_name();

  if (!is_active(stage)) {
    return true;
  }

  const auto& blocks = stage.blocks();
  const auto& options = sc.options();

  BIndexHolder<ColIndex> fcols;
  BIndexHolder<ColIndex> bfail_cols;
  BIndexHolder<ColIndex> bexcess_cols;
  BIndexHolder<RowIndex> bkink_rows;
  // Per-block one-sided-substitution cache (see
  // `block_target_values_` doc in `flow_right_lp.hpp`).  One entry
  // per block where attach_flow elided the explicit fail/excess
  // slack into the primary flow column.
  BIndexHolder<double> btarget_values;
  BIndexHolder<std::uint8_t> bfcost_only;
  map_reserve(fcols, blocks.size());

  // Evaluate initial bound rule if present.
  const auto& opt_rule = flow_right().bound_rule;
  auto initial_rule_bound = LinearProblem::DblMax;
  if (opt_rule.has_value()) {
    const auto axis_value = resolve_bound_rule_axis_value(
        *opt_rule,
        stage.month(),
        [&] -> Real
        {
          if (!axis_uses_reservoir(opt_rule->axis)) {
            return 0.0;
          }
          return build_time_rule_volume(sc, scenario, stage, *opt_rule);
        });
    initial_rule_bound = evaluate_bound_rule(*opt_rule, axis_value);
  }

  // Global cost fallbacks read by `resolve_block`, here and in every
  // later refresh.
  m_global_fc_ = options.hydro_spill_cost();
  m_global_uv_ = options.hydro_use_value();

  // Resolve the time-resolution mode (see `FlowMode` doc).
  const auto mode = m_flow_mode_;
  const bool emit_block_flow = (mode != FlowMode::stage_uniform);
  const bool emit_stage_qeh = (mode != FlowMode::per_block);
  const bool block_kink_active = (mode == FlowMode::per_block);

  // Stage-aggregate accumulators consumed by the stage-scope
  // `attach_flow` call (used by both stage_average and stage_uniform).
  Real fmin_e = 0.0;
  Real fmax_e = 0.0;
  Real target_e = 0.0;
  bool has_target_e = false;
  // A positive target under a cap that is re-evaluated after the build:
  // its kink keeps the explicit row (see `attach_flow`).
  const bool follows_rule = target_follows_rule();
  bool target_e_moves = false;
  // Duration-weighted mean of fcost / uvalue across the stage's
  // blocks; consumed by stage-scope `attach_flow` for stage_average
  // and stage_uniform modes (mirrors the rb.fmin / rb.target volume-
  // weighted aggregation already in place).
  Real fcost_e = 0.0;
  Real uvalue_e = 0.0;

  // Inflow-driven `fmin_rule`: evaluated from THIS scenario's same-stage
  // inflow (build time).  The per-cell inflow expression (the pinned
  // Flow columns — FlowLP builds before FlowRightLP in the cell) is kept
  // so SDDP apertures / sampled realizations re-evaluate it from their
  // own inflow (`update_inflow_rule`, `update_lp`).
  std::optional<BIndexHolder<double>> rule_fmin;
  if (const auto& fr = flow_right().fmin_rule; fr.has_value()) {
    if (!m_fmin_rule_src_.has_value()) {
      m_fmin_rule_src_.emplace(sc, *fr, std::format("FlowRight {}", uid()));
    }
    rule_fmin = m_fmin_rule_src_->values_from_schedule(sc, scenario, stage);
    m_inflow_terms_[std::tuple {scenario.uid(), stage.uid()}] =
        m_fmin_rule_src_->terms(sc.elements<FlowLP>(), scenario, stage);
  }
  // Inflow-driven `fmax_rule`: the cap twin of `fmin_rule`, same data
  // path (build time here, apertures / realizations in
  // `update_inflow_rule` / `update_lp`).
  std::optional<BIndexHolder<double>> rule_fmax;
  if (const auto& fr = flow_right().fmax_rule; fr.has_value()) {
    if (!m_fmax_rule_src_.has_value()) {
      m_fmax_rule_src_.emplace(
          sc, *fr, std::format("FlowRight {} fmax_rule", uid()));
    }
    rule_fmax = m_fmax_rule_src_->values_from_schedule(sc, scenario, stage);
    m_fmax_inflow_terms_[std::tuple {scenario.uid(), stage.uid()}] =
        m_fmax_rule_src_->terms(sc.elements<FlowLP>(), scenario, stage);
  }

  for (auto&& block : blocks) {
    const auto buid = block.uid();

    const auto rb = resolve_block(stage,
                                  buid,
                                  initial_rule_bound,
                                  rule_fmin ? &*rule_fmin : nullptr,
                                  rule_fmax ? &*rule_fmax : nullptr);
    const bool target_moves =
        follows_rule && has_positive_target(rb.raw_target);

    // Accumulate stage-aggregate triple (used by `stage_average` and
    // `stage_uniform` modes).  Any infinite `fmax_b` propagates
    // `fmax_e → +inf` without overflow.  `is_infinity` consults
    // `lp.infinity()` so the comparison matches the solver-backend
    // convention rather than the raw DblMax sentinel.
    if (emit_stage_qeh) {
      const auto dur_ratio = block.duration() / stage.duration();
      fmin_e += dur_ratio * rb.fmin;
      if (is_infinity(rb.fmax, lp.infinity())) {
        fmax_e = lp.infinity();
      } else if (!is_infinity(fmax_e, lp.infinity())) {
        fmax_e += dur_ratio * rb.fmax;
      }
      if (rb.target.has_value()) {
        target_e += dur_ratio * *rb.target;
        has_target_e = true;
        target_e_moves = target_e_moves || target_moves;
      }
      fcost_e += dur_ratio * rb.fcost;
      uvalue_e += dur_ratio * rb.uvalue;
    }

    if (!emit_block_flow) {
      continue;  // `stage_uniform`: no per-block flow column.
    }

    const auto block_ctx =
        make_block_context(scenario.uid(), stage.uid(), block.uid());

    // Per-block flow column.  Kink/target are attached at the block
    // scope only in `per_block` mode; in `stage_average` the kink
    // moves to qeh (target = nullopt at block scope).
    const auto block_target =
        block_kink_active ? rb.target : std::optional<Real> {};
    const Real sn_cost_cf = (block_kink_active && rb.fcost > 0.0)
        ? CostHelper::block_ecost(scenario, stage, block, rb.fcost)
        : 0.0;
    const Real sp_cost_cf = (block_kink_active && rb.uvalue != 0.0)
        ? -CostHelper::block_ecost(scenario, stage, block, rb.uvalue)
        : 0.0;

    const auto fa = attach_flow(lp,
                                rb.fmin,
                                rb.fmax,
                                block_target,
                                sp_cost_cf,
                                sn_cost_cf,
                                target_moves,
                                uid(),
                                FlowNames {
                                    .class_name = cname,
                                    .flow_name = FlowName,
                                    .sp_name = ExcessName,
                                    .sn_name = FailName,
                                    .kink_name = FlowKinkName,
                                },
                                block_ctx);

    fcols[buid] = fa.flow_col;
    if (fa.excess_col) {
      bexcess_cols[buid] = *fa.excess_col;
    }
    if (fa.fail_col) {
      bfail_cols[buid] = *fa.fail_col;
    }
    if (fa.kink_row) {
      bkink_rows[buid] = *fa.kink_row;
    }
    if (fa.substituted_target.has_value()) {
      btarget_values[buid] = *fa.substituted_target;
      bfcost_only[buid] =
          fa.substituted_fcost_only ? std::uint8_t {1} : std::uint8_t {0};
    }
  }

  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  flow_cols[st_key] = std::move(fcols);
  if (!bfail_cols.empty()) {
    fail_cols[st_key] = std::move(bfail_cols);
  }
  if (!bexcess_cols.empty()) {
    excess_cols[st_key] = std::move(bexcess_cols);
  }
  if (!bkink_rows.empty()) {
    flow_kink_rows[st_key] = std::move(bkink_rows);
  }
  if (!btarget_values.empty()) {
    block_target_values_[st_key] = std::move(btarget_values);
    block_fcost_only_[st_key] = std::move(bfcost_only);
  }

  // PAMPL-visible registration: a single `flow` column per block.
  if (!flow_cols.at(st_key).empty()) {
    sc.add_ampl_variable(
        ampl_name, uid(), FlowName, scenario, stage, flow_cols.at(st_key));
  }

  // Store bound rule state for `update_lp`.
  //
  // Tolerant reference (see active_ref.hpp): a rule reservoir inactive in
  // this cell has no eini / efin column — the build-time bound stays (no
  // state ⇒ `update_lp` no-op for the cell).
  if (opt_rule.has_value()) {
    BoundState bs {.current_bound = initial_rule_bound};
    bool has_state = true;
    // A `reservoirs` sum: the first reservoir's cache lives in the
    // (trivially copyable) state, the further ones in a side holder;
    // every one must be active in the cell.
    std::vector<ReservoirRefCache> extra_caches;
    if (axis_uses_reservoir(opt_rule->axis)) {
      const auto sids = rule_reservoirs(*opt_rule);
      for (std::size_t i = 0; i < sids.size() && has_state; ++i) {
        const auto& rsv = sc.element<ReservoirLP>(ReservoirLPSId(sids[i]));
        if (auto cache = find_reservoir_ref_cache(rsv, scenario, stage)) {
          if (i == 0) {
            bs.reservoir_cache = *cache;
          } else {
            extra_caches.push_back(*cache);
          }
        } else {
          warn_ref_once(cname, uid(), "bound-rule update", rsv.uid());
          has_state = false;
        }
      }
    }
    if (has_state) {
      m_bound_states_[st_key] = bs;
      if (!extra_caches.empty()) {
        m_bound_extra_caches_[st_key] = std::move(extra_caches);
      }
    }
  }

  // ── Stage-scope qeh (stage_average / stage_uniform modes) ────────
  if (emit_stage_qeh) {
    const auto stage_dur = stage.duration();
    const auto stage_ctx = make_stage_context(scenario.uid(), stage.uid());

    // The stage-scope `attach_flow` is identical to the per-block one;
    // the only differences are scope-appropriate cost factors and the
    // chosen name bundle (`qeh`, `qeh_sp`, `qeh_sn`, `qkink`).  Per-
    // block fcost / uvalue are duration-weighted into the stage-level
    // `fcost_e` / `uvalue_e` aggregates above so the qeh kink sees a
    // single representative cost per scope.
    const auto stage_target =
        has_target_e ? std::optional<Real> {target_e} : std::optional<Real> {};
    // `fcost_e` is already zero when neither an explicit cell nor the
    // (target > 0) global fallback applies to any block.
    const Real sn_cost_cf = (fcost_e > 0.0)
        ? CostHelper::scenario_stage_ecost(scenario, stage, fcost_e)
        : 0.0;
    const Real sp_cost_cf = (uvalue_e != 0.0)
        ? -CostHelper::scenario_stage_ecost(scenario, stage, uvalue_e)
        : 0.0;
    const auto fa = attach_flow(lp,
                                fmin_e,
                                fmax_e,
                                stage_target,
                                sp_cost_cf,
                                sn_cost_cf,
                                target_e_moves,
                                uid(),
                                FlowNames {
                                    .class_name = cname,
                                    .flow_name = QehName,
                                    .sp_name = QehSpName,
                                    .sn_name = QehSnName,
                                    .kink_name = QkinkName,
                                },
                                stage_ctx);
    qeh_cols[st_key] = fa.flow_col;
    // `stage_uniform`: the single qeh column IS the served flow of every
    // block (constant rate across the stage).  Expose it to PAMPL as the
    // per-block `flow` attribute so user constraints reference a
    // constant-rate right exactly like a per-block one.
    if (mode == FlowMode::stage_uniform) {
      BIndexHolder<ColIndex> uniform_cols;
      map_reserve(uniform_cols, blocks.size());
      for (auto&& block : blocks) {
        uniform_cols[block.uid()] = fa.flow_col;
      }
      sc.add_ampl_variable(
          ampl_name, uid(), FlowName, scenario, stage, uniform_cols);
    }
    if (fa.excess_col) {
      qeh_sp_cols[st_key] = *fa.excess_col;
    }
    if (fa.fail_col) {
      qeh_sn_cols[st_key] = *fa.fail_col;
    }
    if (fa.kink_row) {
      qkink_rows[st_key] = *fa.kink_row;
    }
    // qeh-scope substitution cache: consumed by `reapply_bounds` to keep
    // the target-side clamp on a re-clamp (there is still no stage-scope
    // output reconstruction path).
    if (fa.substituted_target.has_value()) {
      qeh_target_values_[st_key] = *fa.substituted_target;
      qeh_fcost_only_[st_key] =
          fa.substituted_fcost_only ? std::uint8_t {1} : std::uint8_t {0};
    }

    // `stage_average` mode: install the qavg row that links qeh to the
    // per-block flow columns.  `stage_uniform` skips this — there are
    // no per-block flow columns and qeh is itself the served flow.
    if (mode == FlowMode::stage_average) {
      auto avg_row =
          SparseRow {
              .class_name = cname,
              .constraint_name = QavgName,
              .variable_uid = uid(),
              .context = stage_ctx,
          }
              .equal(0.0);
      avg_row[fa.flow_col] = 1.0;
      const auto& my_fcols = flow_cols.at(st_key);
      for (auto&& block : blocks) {
        const auto buid = block.uid();
        const auto dur_ratio = block.duration() / stage_dur;
        avg_row[my_fcols.at(buid)] = -dur_ratio;
      }
      avg_rows[st_key] = lp.add_row(std::move(avg_row));
    }
  }

  // Consumptive coupling: subtract the served flow from each block of
  // the upstream Junction balance row.  In `per_block` / `stage_average`
  // the per-block `flow_b` is subtracted; in `stage_uniform` the same
  // `qeh` column is subtracted from every block's balance row (the
  // right's flow is uniform across the stage).
  // Water travel time of the water credited to `junction_b` (return +
  // bypass): the credits are collected as route sources and the
  // arrival credits `junction_b` (WaterTravelRoute, end of add_to_lp).
  const auto routing = travel_mode(sc, stage);
  WaterTravelRoute::SourceCols route_sources;
  const BIndexHolder<RowIndex>* route_rows = nullptr;
  const auto credit_b =
      [&](const BIndexHolder<RowIndex>& rows, BlockUid buid, ColIndex col)
  {
    const auto rit = rows.find(buid);
    if (rit == rows.end()) {
      return;
    }
    if (routing == WaterTravelMode::none) {
      lp.row_at(rit->second)[col] = +1.0;
    } else {
      route_sources[buid].push_back(col);
      route_rows = &rows;
    }
  };

  if (const auto& j_ref = flow_right().junction_a; j_ref.has_value()) {
    const JunctionLPSId j_sid(*j_ref);
    const auto& j_lp = sc.element(j_sid);
    // A `junction_a` inactive in this cell has no balance row: the right
    // would be served without water (and a return credit to `junction_b`
    // would create it).  Rejected up front by validate_planning
    // (check_water_right_sources); this is the backstop with full context
    // instead of an opaque .at().
    static const BIndexHolder<RowIndex> no_rows {};
    const auto* j_brows_ptr = j_lp.find_balance_rows(scenario, stage);
    if (j_brows_ptr == nullptr) {
      fail_lp(*this,
              scenario,
              stage,
              {
                  .field = "junction_a",
                  .value = std::format("uid={} (inactive)", j_lp.uid()),
                  .expected = "an active source junction wherever the right "
                              "is active",
              });
    }
    const auto& j_brows = *j_brows_ptr;

    // Non-consumptive mode: the served flow is NOT lost at `junction_a` —
    // it is also credited (+1) to `junction_b`, so the right keeps the
    // water in the river (debit `junction_a`, credit `junction_b`, like
    // a Waterway/Turbine arc) while still enforcing its [fmin,fmax]/target
    // band.  Default (`consumptive` unset/true) keeps the legacy
    // pure-consumer behaviour.  Requires `junction_b`.
    const auto& ret_ref = flow_right().junction_b;
    const bool return_flow = !flow_right().consumptive.value_or(true);
    // An inactive `junction_b` has no balance row: the credit is omitted
    // (the water leaves at `junction_a`, never created).
    const auto ret_rows = [&] -> const BIndexHolder<RowIndex>&
    {
      const auto& ret_lp = sc.element(JunctionLPSId(*ret_ref));
      const auto* rows = ret_lp.find_balance_rows(scenario, stage);
      if (rows == nullptr) {
        warn_ref_once(cname, uid(), "junction_b return credit", ret_lp.uid());
        return no_rows;
      }
      return *rows;
    };

    if (mode == FlowMode::stage_uniform) {
      // Same qeh column subtracted from every block's balance row —
      // physically: the right takes a constant rate `qeh` across the
      // entire stage.
      const auto qeh_it = qeh_cols.find(st_key);
      if (qeh_it != qeh_cols.end()) {
        for (auto&& block : blocks) {
          const auto brow_it = j_brows.find(block.uid());
          if (brow_it != j_brows.end()) {
            lp.row_at(brow_it->second)[qeh_it->second] = -1.0;
          }
        }
        if (return_flow && ret_ref.has_value()) {
          const auto& ret_brows = ret_rows();
          for (auto&& block : blocks) {
            credit_b(ret_brows, block.uid(), qeh_it->second);
          }
        }
      }
    } else {
      const auto& my_fcols = flow_cols_at(scenario, stage);
      for (auto&& block : blocks) {
        const auto buid = block.uid();
        const auto brow_it = j_brows.find(buid);
        const auto fcol_it = my_fcols.find(buid);
        if (brow_it != j_brows.end() && fcol_it != my_fcols.end()) {
          lp.row_at(brow_it->second)[fcol_it->second] = -1.0;
        }
      }
      if (return_flow && ret_ref.has_value()) {
        const auto& ret_brows = ret_rows();
        for (auto&& block : blocks) {
          const auto buid = block.uid();
          const auto fcol_it = my_fcols.find(buid);
          if (fcol_it != my_fcols.end()) {
            credit_b(ret_brows, buid, fcol_it->second);
          }
        }
      }
    }
  }

  // Opt-in pass-through bypass arc ``junction_a → junction_b``.  Only
  // emitted when explicitly requested (``use_bypass``, or the legacy
  // implicit opt-in via ``bypass_cost`` / ``bypass_fmax``) — a bare
  // ``junction_b`` (e.g. a carry-mode right) must not open a hidden
  // water path.  One ``bypass_b`` column per block, bounded by
  // ``[0, bypass_fmax]``, priced at ``bypass_cost·cf``, contributing −1
  // to ``junction_a``'s balance and +1 to ``junction_b``'s.  Only active
  // for per-block / stage_average modes; stage_uniform is typically used
  // for steady environmental releases that don't need a pass-through.
  const auto& bypass_ref = flow_right().junction_b;
  const auto& junction_ref = flow_right().junction_a;
  if (flow_right().bypass_requested() && bypass_ref.has_value()
      && mode != FlowMode::stage_uniform && junction_ref.has_value())
  {
    const JunctionLPSId src_sid(*junction_ref);
    const JunctionLPSId dst_sid(*bypass_ref);
    const auto& src_lp = sc.element(src_sid);
    const auto& dst_lp = sc.element(dst_sid);
    // Tolerant references (see active_ref.hpp): the bypass is an arc, so
    // it needs BOTH ends — with either junction inactive in this cell the
    // arc is not built (one-sided it would create or destroy water).
    const auto* src_rows = src_lp.find_balance_rows(scenario, stage);
    const auto* dst_rows = dst_lp.find_balance_rows(scenario, stage);
    if (src_rows == nullptr || dst_rows == nullptr) {
      warn_ref_once(cname,
                    uid(),
                    "bypass arc",
                    src_rows == nullptr ? src_lp.uid() : dst_lp.uid());
      return true;
    }
    const auto& src_brows = *src_rows;
    const auto& dst_brows = *dst_rows;
    const Real bypass_cost_raw = flow_right().bypass_cost.value_or(0.0);
    const Real bypass_uppb =
        flow_right().bypass_fmax.value_or(LinearProblem::DblMax);

    BIndexHolder<ColIndex> bcols;
    map_reserve(bcols, blocks.size());
    for (auto&& block : blocks) {
      const auto buid = block.uid();
      const auto block_ctx =
          make_block_context(scenario.uid(), stage.uid(), buid);
      const Real bypass_cost_cf = bypass_cost_raw != 0.0
          ? CostHelper::block_ecost(scenario, stage, block, bypass_cost_raw)
          : 0.0;
      const auto bypass_col = lp.add_col(SparseCol {
          .lowb = 0.0,
          .uppb = bypass_uppb,
          .cost = bypass_cost_cf,
          .class_name = cname,
          .variable_name = BypassName,
          .variable_uid = uid(),
          .context = block_ctx,
      });
      bcols[buid] = bypass_col;
      if (const auto src_it = src_brows.find(buid); src_it != src_brows.end()) {
        lp.row_at(src_it->second)[bypass_col] = -1.0;
      }
      credit_b(dst_brows, buid, bypass_col);
    }
    sc.add_ampl_variable(ampl_name, uid(), BypassName, scenario, stage, bcols);
    bypass_cols[st_key] = std::move(bcols);
  }

  if (const auto& jb = flow_right().junction_b; routing != WaterTravelMode::none
      && route_rows != nullptr && jb.has_value())
  {
    const auto b_sid = JunctionLPSId {*jb};
    m_route_.add_to_lp(
        sc,
        scenario,
        stage,
        lp,
        {
            .class_name = Element::class_name,
            .uid = uid(),
            .names = &water_travel_names,
            .buffer_classes = &flow_right_buffer_classes,
            .mode = routing,
            .travel_time = flow_right().travel_time.value_or(0.0),
            .buffers = flow_right().travel_buffers.value_or(1),
            .initial_transit_flow = flow_right().initial_transit_flow,
        },
        route_sources,
        *route_rows,
        1.0,
        [this, &sc, b_sid](const StageLP& s)
        { return is_active(s) && sc.element(b_sid).is_active(s); });
  }

  return true;
}

namespace
{
/// Which side of the one-sided kink substitution to reconstruct.
enum class SlackSide : std::uint8_t
{
  Fail,  ///< fcost-only ⇒ `max(0, target − flow)`
  Excess,  ///< uvalue-only ⇒ `max(0, flow − target)`
};

/// Look up the LP primal of an explicit slack column at (s, t, b).
/// Returns `nullopt` when the (s, t) or block entry is absent — the
/// caller (fail_sol_at / excess_sol_at / add_to_output) then falls
/// back to substitution reconstruction.
[[nodiscard]] std::optional<double> primal_at_block(
    const STBIndexHolder<ColIndex>& cols,
    const std::tuple<ScenarioUid, StageUid>& st_key,
    BlockUid buid,
    const ScaledView& col_sol) noexcept
{
  const auto stt_it = cols.find(st_key);
  if (stt_it == cols.end()) {
    return std::nullopt;
  }
  const auto b_it = stt_it->second.find(buid);
  if (b_it == stt_it->second.end()) {
    return std::nullopt;
  }
  return std::max(0.0, col_sol[b_it->second]);
}

/// Reconstruct the slack value at (s, t, b) under one-sided
/// substitution.  Returns 0 when the cache is absent or the cell
/// belongs to the other side.  Centralises the `fcost_only` /
/// target / flow lookup so `fail_sol_at`, `excess_sol_at`, and the
/// `add_to_output` reconstruction path share a single
/// implementation.
[[nodiscard]] double reconstruct_substituted_slack_at_block(
    SlackSide side,
    const std::tuple<ScenarioUid, StageUid>& st_key,
    BlockUid buid,
    double flow_primal,
    const STBIndexHolder<double>& block_target_values,
    const STBIndexHolder<std::uint8_t>& block_fcost_only) noexcept
{
  const auto tgt_it = block_target_values.find(st_key);
  if (tgt_it == block_target_values.end()) {
    return 0.0;
  }
  const auto fc_it = block_fcost_only.find(st_key);
  if (fc_it == block_fcost_only.end()) {
    return 0.0;
  }
  const auto fc_b_it = fc_it->second.find(buid);
  if (fc_b_it == fc_it->second.end()) {
    return 0.0;
  }
  const bool is_fcost_side = fc_b_it->second != 0;
  if ((side == SlackSide::Fail) != is_fcost_side) {
    return 0.0;
  }
  const auto t_b_it = tgt_it->second.find(buid);
  if (t_b_it == tgt_it->second.end()) {
    return 0.0;
  }
  const double target_v = t_b_it->second;
  return side == SlackSide::Fail ? std::max(0.0, target_v - flow_primal)
                                 : std::max(0.0, flow_primal - target_v);
}
}  // namespace

namespace
{
/// Shared dispatcher: full-kink primal first, then substituted
/// reconstruction.  Used by both `fail_sol_at` and `excess_sol_at`
/// so the lookup chain lives in exactly one place.
[[nodiscard]] double slack_sol_at_impl(
    SlackSide side,
    const std::tuple<ScenarioUid, StageUid>& st_key,
    BlockUid buid,
    const STBIndexHolder<ColIndex>& explicit_cols,
    const STBIndexHolder<ColIndex>& flow_cols_in,
    const STBIndexHolder<double>& target_values,
    const STBIndexHolder<std::uint8_t>& fcost_only,
    const ScaledView& col_sol) noexcept
{
  if (auto v = primal_at_block(explicit_cols, st_key, buid, col_sol)) {
    return *v;
  }
  const auto flow_v_opt = primal_at_block(flow_cols_in, st_key, buid, col_sol);
  if (!flow_v_opt) {
    return 0.0;
  }
  return reconstruct_substituted_slack_at_block(
      side, st_key, buid, *flow_v_opt, target_values, fcost_only);
}
}  // namespace

double FlowRightLP::fail_sol_at(const ScenarioLP& scenario,
                                const StageLP& stage,
                                const BlockLP& block,
                                const ScaledView& col_sol) const noexcept
{
  return slack_sol_at_impl(SlackSide::Fail,
                           {scenario.uid(), stage.uid()},
                           block.uid(),
                           fail_cols,
                           flow_cols,
                           block_target_values_,
                           block_fcost_only_,
                           col_sol);
}

double FlowRightLP::excess_sol_at(const ScenarioLP& scenario,
                                  const StageLP& stage,
                                  const BlockLP& block,
                                  const ScaledView& col_sol) const noexcept
{
  return slack_sol_at_impl(SlackSide::Excess,
                           {scenario.uid(), stage.uid()},
                           block.uid(),
                           excess_cols,
                           flow_cols,
                           block_target_values_,
                           block_fcost_only_,
                           col_sol);
}

bool FlowRightLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();

  out.add_col_sol(cname, FlowName, id(), flow_cols);
  out.add_col_cost(cname, FlowName, id(), flow_cols);

  // Opt-in pass-through bypass arc (visible water path a → b).
  if (!bypass_cols.empty()) {
    out.add_col_sol(cname, BypassName, id(), bypass_cols);
    out.add_col_cost(cname, BypassName, id(), bypass_cols);
  }

  // Per-block kink slacks (primal = deficit / surplus quantity).
  // Full-kink path emits the explicit slack-column primals directly.
  if (!fail_cols.empty()) {
    out.add_col_sol(cname, FailName, id(), fail_cols);
    out.add_col_cost(cname, FailName, id(), fail_cols);
  }
  if (!excess_cols.empty()) {
    out.add_col_sol(cname, ExcessName, id(), excess_cols);
    out.add_col_cost(cname, ExcessName, id(), excess_cols);
  }
  if (!flow_kink_rows.empty()) {
    out.add_row_dual(cname, FlowKinkName, id(), flow_kink_rows);
  }
  m_route_.add_to_output(out, cname, id(), water_travel_names);

  // ── One-sided-substitution reconstruction (per-block) ────────────
  // Mirrors `DemandLP::add_to_output`'s fail_sol reconstruction: the
  // explicit fail/excess slack columns were folded into the primary
  // flow column, so the per-block primal values are reconstructed
  // from the cached target + flow primal.  The branching
  // (`fcost_only` ⇒ fail; else excess) reuses the same
  // `reconstruct_substituted_slack_at_block` helper that
  // `fail_sol_at` / `excess_sol_at` use, keeping a single source
  // of truth for the algebra.  `Demand/load_cost`-style reduced
  // costs are NOT emitted: the (now-elided) slack column's reduced
  // cost was a duplicate of `−flow_cost` in the substituted form
  // and has no downstream consumer.
  if (!block_target_values_.empty()) {
    const bool keep_zeros = out.options().output_dense_continuous();
    STBIndexHolder<double> fail_recon;
    STBIndexHolder<double> excess_recon;
    for (const auto& [st_key, target_block] : block_target_values_) {
      const auto fl_it = flow_cols.find(st_key);
      if (fl_it == flow_cols.end()) {
        continue;
      }
      BIndexHolder<double> fail_block;
      BIndexHolder<double> excess_block;
      for (const auto& [buid, target_v] : target_block) {
        const auto fl_b_it = fl_it->second.find(buid);
        if (fl_b_it == fl_it->second.end()) {
          continue;
        }
        const double flow_v = out.primal(fl_b_it->second);
        // Dense output: the side folded into this flow column gets its
        // 0 row too; the other side has no slack here, so no row.
        const auto side_kept = [&](SlackSide side)
        {
          if (!keep_zeros) {
            return false;
          }
          const auto fc_it = block_fcost_only_.find(st_key);
          if (fc_it == block_fcost_only_.end()) {
            return false;
          }
          const auto fc_b_it = fc_it->second.find(buid);
          return fc_b_it != fc_it->second.end()
              && (fc_b_it->second != 0) == (side == SlackSide::Fail);
        };
        // Try both sides — the helper returns 0 for the side that
        // doesn't match the cached `fcost_only` flag, so exactly one
        // call produces a non-zero contribution per (s, t, b).
        if (const double fv =
                reconstruct_substituted_slack_at_block(SlackSide::Fail,
                                                       st_key,
                                                       buid,
                                                       flow_v,
                                                       block_target_values_,
                                                       block_fcost_only_);
            fv > 0.0 || side_kept(SlackSide::Fail))
        {
          fail_block[buid] = fv;
        }
        if (const double ev =
                reconstruct_substituted_slack_at_block(SlackSide::Excess,
                                                       st_key,
                                                       buid,
                                                       flow_v,
                                                       block_target_values_,
                                                       block_fcost_only_);
            ev > 0.0 || side_kept(SlackSide::Excess))
        {
          excess_block[buid] = ev;
        }
      }
      if (!fail_block.empty()) {
        fail_recon[st_key] = std::move(fail_block);
      }
      if (!excess_block.empty()) {
        excess_recon[st_key] = std::move(excess_block);
      }
    }
    if (!fail_recon.empty()) {
      out.add_col_sol_values(cname, FailName, id(), fail_recon);
    }
    if (!excess_recon.empty()) {
      out.add_col_sol_values(cname, ExcessName, id(), excess_recon);
    }
  }

  // Stage-scope qeh + qavg + (optional) stage-level kink slacks.
  if (!qeh_cols.empty()) {
    out.add_col_sol(cname, QehName, id(), qeh_cols);
    out.add_row_dual(cname, QavgName, id(), avg_rows);
  }
  if (!qeh_sp_cols.empty()) {
    out.add_col_sol(cname, QehSpName, id(), qeh_sp_cols);
    out.add_col_cost(cname, QehSpName, id(), qeh_sp_cols);
  }
  if (!qeh_sn_cols.empty()) {
    out.add_col_sol(cname, QehSnName, id(), qeh_sn_cols);
    out.add_col_cost(cname, QehSnName, id(), qeh_sn_cols);
  }
  if (!qkink_rows.empty()) {
    out.add_row_dual(cname, QkinkName, id(), qkink_rows);
  }
  // Stage-scope (qeh) one-sided-substitution reconstruction is
  // intentionally not emitted: no downstream consumer reads
  // `FlowRight/qeh_sp_sol.csv` / `_sn_sol.csv` at stage scope, and
  // `add_col_sol_values` has no stage-keyed overload.  The LP-side
  // elision still happens inside `attach_flow` (col bounds + cost
  // + obj_constant); the algebraic objective is preserved.

  return true;
}

int FlowRightLP::update_lp(SystemLP& sys,
                           const ScenarioLP& scenario,
                           const StageLP& stage)
{
  const auto& opt_rule = flow_right().bound_rule;
  const bool has_fmin_rule = m_fmin_rule_src_.has_value();
  const bool has_fmax_rule = m_fmax_rule_src_.has_value();
  if (!opt_rule.has_value() && !has_fmin_rule && !has_fmax_rule) {
    return 0;
  }

  auto& li = sys.linear_interface();
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};

  // Inflow-driven fmin of the cell, re-read from the CURRENT pinned
  // inflow (the forward pass may hold a sampled realization): a re-clamp
  // from the static `fmin` schedule would silently drop the rule.
  std::optional<BIndexHolder<double>> rule_fmin;
  if (has_fmin_rule) {
    const auto terms_it = m_inflow_terms_.find(st_key);
    if (terms_it == m_inflow_terms_.end()) {
      return 0;  // cell not built
    }
    rule_fmin = m_fmin_rule_src_->values_from_lp(terms_it->second, li, stage);
  }
  std::optional<BIndexHolder<double>> rule_fmax;
  if (has_fmax_rule) {
    const auto terms_it = m_fmax_inflow_terms_.find(st_key);
    if (terms_it == m_fmax_inflow_terms_.end()) {
      return 0;  // cell not built
    }
    rule_fmax = m_fmax_rule_src_->values_from_lp(terms_it->second, li, stage);
  }

  Real rule_cap = LinearProblem::DblMax;
  double axis_value = 0.0;
  BoundState* state = nullptr;
  if (opt_rule.has_value()) {
    // No cached state ⇒ the cell was not built (right inactive) or its
    // rule reservoir was inactive (see add_to_lp): keep the build-time
    // bound.
    const auto state_it = m_bound_states_.find(st_key);
    if (state_it == m_bound_states_.end()) {
      if (!rule_fmin.has_value() && !rule_fmax.has_value()) {
        return 0;
      }
    } else {
      state = &state_it->second;
      axis_value = resolve_bound_rule_axis_value(
          *opt_rule,
          stage.month(),
          [&] -> Real
          {
            // Stage-start volume, as PLP's FijaMaule zone test
            // (`VolMauleUtil = VarMaulePrev(IVMUTIL)`, genpdmaule.f:757).
            // The (vini + vfin) / 2 average read the stage's own previous
            // vfin — or the case eini when the LP was not optimal — and
            // opened gates the stage-start state does not reach.
            return physical_eini_sum_from_caches(sys,
                                                 scenario,
                                                 stage,
                                                 state->reservoir_cache,
                                                 extra_bound_caches(st_key));
          });
      rule_cap = evaluate_bound_rule(*opt_rule, axis_value);
    }
  }

  // No in-memory short-circuit: under `LowMemoryMode::compress` /
  // `snapshot` the LP bounds revert to construction time on every
  // reload while `state.current_bound` survives (see
  // reservoir_discharge_limit_lp.cpp::update_lp).
  const int total = reapply_bounds(li,
                                   scenario,
                                   stage,
                                   rule_cap,
                                   rule_fmin ? &*rule_fmin : nullptr,
                                   rule_fmax ? &*rule_fmax : nullptr);

  SPDLOG_TRACE(
      "FlowRightLP uid={}: updated flow bounds "
      "(axis_value={:.1f}, bound={:.1f})",
      uid(),
      axis_value,
      rule_cap);

  if (state != nullptr) {
    state->current_bound = rule_cap;
  }
  return total;
}

InflowRuleUpdate FlowRightLP::update_inflow_rule(
    LinearInterface& li,
    std::span<const FlowLP> /*flows*/,
    const ScenarioLP& scenario,
    const StageLP& stage) const
{
  InflowRuleUpdate out;
  if (!m_fmin_rule_src_.has_value() && !m_fmax_rule_src_.has_value()) {
    return out;
  }
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  std::optional<BIndexHolder<double>> fmin_values;
  if (m_fmin_rule_src_.has_value()) {
    const auto terms_it = m_inflow_terms_.find(st_key);
    if (terms_it == m_inflow_terms_.end()) {
      return out;  // cell not built
    }
    fmin_values = m_fmin_rule_src_->values_from_lp(terms_it->second, li, stage);
  }
  std::optional<BIndexHolder<double>> fmax_values;
  if (m_fmax_rule_src_.has_value()) {
    const auto terms_it = m_fmax_inflow_terms_.find(st_key);
    if (terms_it == m_fmax_inflow_terms_.end()) {
      return out;  // cell not built
    }
    fmax_values = m_fmax_rule_src_->values_from_lp(terms_it->second, li, stage);
  }
  // Keep the cell's volume `bound_rule` cap (last `update_lp`).
  Real rule_cap = LinearProblem::DblMax;
  if (const auto it = m_bound_states_.find(st_key); it != m_bound_states_.end())
  {
    rule_cap = it->second.current_bound;
  }
  int kink_rows = 0;
  out.bound_writes = reapply_bounds(li,
                                    scenario,
                                    stage,
                                    rule_cap,
                                    fmin_values ? &*fmin_values : nullptr,
                                    fmax_values ? &*fmax_values : nullptr,
                                    &kink_rows);
  // Only `fmax_rule` moves the target with the inflow.  With `fmin_rule`
  // alone the kink rows are rewritten with the value they already have
  // (the volume cap is the cell's own), which is no data change.
  if (m_fmax_rule_src_.has_value()) {
    out.row_writes = kink_rows;
  }
  return out;
}

int FlowRightLP::reapply_bounds(LinearInterface& li,
                                const ScenarioLP& scenario,
                                const StageLP& stage,
                                Real rule_cap,
                                const BIndexHolder<double>* rule_fmin,
                                const BIndexHolder<double>* rule_fmax,
                                int* kink_rows_written) const
{
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  int total = 0;

  // Rewrite one flow point of the LP from its freshly resolved
  // `(fmin, target, fmax)`: the flow column bounds and, for an explicit
  // kink, the row right-hand side and the slack caps.  Nothing here is
  // cached between refreshes.
  const auto write_point = [&](ColIndex flow_col,
                               std::optional<ColIndex> excess_col,
                               std::optional<ColIndex> fail_col,
                               std::optional<RowIndex> kink_row,
                               Real fmin,
                               std::optional<Real> target,
                               Real fmax)
  {
    li.set_col_low(flow_col, fmin);
    li.set_col_upp(flow_col, fmax);
    ++total;
    if (!kink_row.has_value() || !target.has_value()) {
      return;
    }
    li.set_row_bounds(*kink_row, *target, *target);
    if (kink_rows_written != nullptr) {
      ++*kink_rows_written;
    }
    if (excess_col.has_value() && fail_col.has_value()) {
      const bool unbounded = li.is_pos_inf(fmax);
      const auto caps =
          slack_caps(fmin, *target, fmax, /*both_slacks=*/true, unbounded);
      li.set_col_upp(*excess_col, unbounded ? li.infinity() : caps.excess);
      li.set_col_upp(*fail_col, caps.fail);
    }
  };
  // A substituted one-sided kink (target fixed since the build): the
  // folded slack cost on the flow column is only valid on its own side of
  // the target, so the clamp keeps uppb = min(fmax, target) under
  // fcost-only and lowb = max(fmin, target) under uvalue-only.
  const auto clamp_substituted =
      [](bool fcost_only, Real target, Real& fmin, Real& fmax)
  {
    if (fcost_only) {
      fmax = std::min(fmax, target);
    } else {
      fmin = std::max(fmin, target);
    }
  };
  const auto stage_entry = [&st_key](const auto& holder)
  {
    using IndexT = std::remove_cvref_t<decltype(holder)>::mapped_type;
    const auto it = holder.find(st_key);
    return it != holder.end() ? std::optional<IndexT> {it->second}
                              : std::optional<IndexT> {};
  };

  // Stage aggregates used by stage_average and stage_uniform.
  Real fmin_e = 0.0;
  Real fmax_e = 0.0;
  Real target_e = 0.0;
  bool has_target_e = false;
  const bool has_qeh = m_flow_mode_ != FlowMode::per_block;
  for (auto&& block : stage.blocks()) {
    const auto buid = block.uid();
    auto pt = resolve_block(stage, buid, rule_cap, rule_fmin, rule_fmax);
    if (has_qeh) {
      const auto dur_ratio = block.duration() / stage.duration();
      fmin_e += dur_ratio * pt.fmin;
      // Mirror add_to_lp: route the unboundedness check through the
      // backend's infinity sentinel rather than the raw DblMax.
      if (li.is_pos_inf(pt.fmax)) {
        fmax_e = li.infinity();
      } else if (!li.is_pos_inf(fmax_e)) {
        fmax_e += dur_ratio * pt.fmax;
      }
      if (pt.target.has_value()) {
        target_e += dur_ratio * *pt.target;
        has_target_e = true;
      }
    }
    // Absent in `stage_uniform` mode: no per-block flow column.
    const auto flow_col = lookup_inner(flow_cols, scenario, stage, buid);
    if (!flow_col.has_value()) {
      continue;
    }
    if (const auto side =
            lookup_inner(block_fcost_only_, scenario, stage, buid);
        side.has_value() && pt.target.has_value())
    {
      clamp_substituted(*side != 0, *pt.target, pt.fmin, pt.fmax);
    }
    write_point(*flow_col,
                lookup_inner(excess_cols, scenario, stage, buid),
                lookup_inner(fail_cols, scenario, stage, buid),
                lookup_inner(flow_kink_rows, scenario, stage, buid),
                pt.fmin,
                pt.target,
                pt.fmax);
  }
  if (const auto qeh_col = stage_entry(qeh_cols); qeh_col.has_value()) {
    if (const auto side = stage_entry(qeh_fcost_only_);
        side.has_value() && has_target_e)
    {
      clamp_substituted(*side != 0, target_e, fmin_e, fmax_e);
    }
    write_point(
        *qeh_col,
        stage_entry(qeh_sp_cols),
        stage_entry(qeh_sn_cols),
        stage_entry(qkink_rows),
        fmin_e,
        has_target_e ? std::optional<Real> {target_e} : std::optional<Real> {},
        fmax_e);
  }
  return total;
}

double FlowRightLP::reward_objective(const ScenarioLP& scenario,
                                     const StageLP& stage,
                                     const LinearInterface& li) const
{
  const auto obj = li.get_obj_coeff();
  const auto sol = li.get_col_sol();
  const double scale_obj = li.scale_objective();
  // Physical-$ contribution of a negatively priced column measured
  // from `base` (the cached target of a uvalue-only substitution, else
  // 0): obj_phys = c_raw * scale_obj, x_raw = x_phys / col_scale.
  const auto term = [&](ColIndex col, double base) -> double
  {
    const double c_raw = obj[to_size(col)];
    if (c_raw >= 0.0) {
      return 0.0;
    }
    return scale_obj * c_raw * (sol[col] - base) / li.get_col_scale(col);
  };

  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  double total = 0.0;

  if (const auto fit = flow_cols.find(st_key); fit != flow_cols.end()) {
    const auto tgt_it = block_target_values_.find(st_key);
    for (const auto& [buid, col] : fit->second) {
      double base = 0.0;
      if (tgt_it != block_target_values_.end()) {
        if (const auto t = tgt_it->second.find(buid); t != tgt_it->second.end())
        {
          if (block_fcost_only_.at(st_key).at(buid) != 0) {
            continue;  // refunded shortfall penalty, not a reward
          }
          base = t->second;
        }
      }
      total += term(col, base);
    }
  }
  if (const auto eit = excess_cols.find(st_key); eit != excess_cols.end()) {
    for (const auto& [buid, col] : eit->second) {
      total += term(col, 0.0);
    }
  }
  if (const auto qit = qeh_cols.find(st_key); qit != qeh_cols.end()) {
    double base = 0.0;
    bool skip = false;
    if (const auto t = qeh_target_values_.find(st_key);
        t != qeh_target_values_.end())
    {
      skip = qeh_fcost_only_.at(st_key) != 0;
      base = t->second;
    }
    if (!skip) {
      total += term(qit->second, base);
    }
  }
  if (const auto sit = qeh_sp_cols.find(st_key); sit != qeh_sp_cols.end()) {
    total += term(sit->second, 0.0);
  }
  return total;
}

}  // namespace gtopt
