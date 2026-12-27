/**
 * @file      waterway_lp.hpp
 * @brief     LP formulation for waterways between junctions
 * @date      Wed Jul 30 11:48:26 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines the WaterwayLP class, which builds LP variables and
 * constraints for water flow between hydro junctions.
 */

#pragma once

#include <optional>
#include <span>
#include <string_view>

#include <gtopt/flow_ramp_lp.hpp>
#include <gtopt/inflow_bound_rule.hpp>
#include <gtopt/junction_lp.hpp>
#include <gtopt/water_travel_route.hpp>
#include <gtopt/waterway.hpp>

namespace gtopt
{

class WaterwayLP : public ObjectLP<Waterway>
{
public:
  static constexpr std::string_view FlowName {"flow"};
  /// soft-`fmin` slack column ("unserved" forced flow) + its row, used when
  /// `fmin_fcost` is set (mirrors GeneratorLP's UnservedName/PminSoftName).
  static constexpr std::string_view FminUnservedName {"fmin_unserved"};
  static constexpr std::string_view FminSoftName {"fmin_soft"};

  /// Water travel-time names (``Waterway.travel_time``; shared with the
  /// Turbine / FlowRight links, see water_travel_route.hpp).
  static constexpr std::string_view ArrivalName {water_travel_names.arrival};
  static constexpr std::string_view TransitName {water_travel_names.transit};

  explicit WaterwayLP(const Waterway& pwaterway, const InputContext& ic);

  [[nodiscard]] constexpr auto&& waterway(this auto&& self) noexcept
  {
    return self.object();
  }

  [[nodiscard]] constexpr auto junction_a_sid() const noexcept
  {
    return JunctionLPSId {waterway().junction_a};
  }

  /// @return Whether the waterway credits a downstream junction.  False
  /// means outflow mode: the carried flow drains out of the system at
  /// ``junction_a``, no synthetic ocean / sink junction needed.
  [[nodiscard]] constexpr bool has_junction_b() const noexcept
  {
    return waterway().junction_b.has_value();
  }

  [[nodiscard]] auto junction_b_sid() const -> JunctionLPSId
  {
    return JunctionLPSId {require_sid(
        waterway().junction_b, "WaterwayLP::junction_b_sid", "junction_b")};
  }

  /// Active in @p stage AND every part the element needs to build is
  /// active (its bus / junction / node ends).  `add_to_lp` builds
  /// nothing when this is false, and the UserConstraint resolver's
  /// activity probe reads it, so a term on such an element is an
  /// implicit 0 (active audit; extends internal #937).
  [[nodiscard]] bool is_built(const SystemContext& sc,
                              const StageLP& stage) const;

  [[nodiscard]] bool add_to_lp(SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);

  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  /// True when the waterway carries an inflow-driven `fmin_rule`.
  [[nodiscard]] bool has_inflow_rule() const noexcept
  {
    return waterway().fmin_rule.has_value();
  }

  /// Re-evaluate `fmin_rule` from the inflow currently pinned in @p li
  /// (after `FlowLP::update_aperture`) and rewrite the floor of every
  /// block of (scenario, stage): the flow column's lower bound (hard
  /// floor) or the `fmin_soft` row RHS + slack cap (soft floor).
  /// No-op without a rule.  `flows` is the `FlowLP` collection.
  [[nodiscard]] InflowRuleUpdate update_inflow_rule(
      LinearInterface& li,
      std::span<const FlowLP> flows,
      const ScenarioLP& scenario,
      const StageLP& stage) const;

  [[nodiscard]] const auto& flow_cols_at(const ScenarioLP& scenario,
                                         const StageLP& stage) const
  {
    // Conditional-insert in `add_to_lp` (only when fcols is non-
    // empty + waterway+both junctions active) leaves the outer key
    // absent for inactive waterways.  Callers (turbine_lp, pump_lp,
    // reservoir_seepage_lp, reservoir_discharge_limit_lp,
    // reservoir_production_factor_lp) need a graceful empty fallback
    // rather than a throw — pre-fix the throw triggered a NULL-deref
    // during cascade level transitions.
    return find_or_empty_inner(flow_cols, scenario, stage);
  }

  /// Tolerant lookup over `flow_cols` — see `lookup_inner`
  /// (`index_holder.hpp`).  Consumers (turbine_lp, pump_lp, etc.)
  /// use this to skip the matching constraint row when the P1
  /// zero-bound skip (waterway_lp.cpp:72) elided the flow column,
  /// instead of throwing `flat_map::at`.
  [[nodiscard]] std::optional<ColIndex> lookup_flow_col(
      const ScenarioLP& scenario,
      const StageLP& stage,
      BlockUid buid) const noexcept
  {
    return lookup_inner(flow_cols, scenario, stage, buid);
  }

  /// Resolved travel-time model of this waterway (``none`` when the
  /// global switch ``use_water_travel_time`` is off, ``travel_time`` is
  /// unset / 0, or the waterway is an outflow without ``junction_b``)
  /// on @p stage (``none`` on the non-periodic stages of SDDP /
  /// cascade; see resolve_water_travel_mode).
  [[nodiscard]] WaterTravelMode travel_mode(const SystemContext& sc,
                                            const StageLP& stage) const;

  /// Flow-ramp rows of `Waterway.flow_ramp` (empty when unset).
  [[nodiscard]] const FlowRampRows& flow_ramp_rows() const noexcept
  {
    return m_flow_ramp_;
  }

  /// Routing of the `junction_a → junction_b` link (empty unless a
  /// travel time is active).
  [[nodiscard]] const WaterTravelRoute& route() const noexcept
  {
    return m_route_;
  }
  [[nodiscard]] const auto& arrival_cols() const noexcept
  {
    return m_route_.arrival_cols();
  }
  [[nodiscard]] const auto& transit_cols() const noexcept
  {
    return m_route_.transit_cols();
  }

  /// @name Parameter accessors for user constraint resolution.
  /// Per-(stage, block) and per-stage Waterway schedules.  Returned by
  /// the ``ampl_dispatch_registry`` shims so PAMPL constraints can
  /// reference ``waterway('X').<field>`` as a constant scalar.
  /// @{
  [[nodiscard]] auto param_fmin(StageUid s, BlockUid b) const
  {
    return fmin.at(s, b);
  }
  [[nodiscard]] auto param_fmax(StageUid s, BlockUid b) const
  {
    return fmax.at(s, b);
  }
  [[nodiscard]] auto param_capacity(StageUid s) const { return capacity.at(s); }
  [[nodiscard]] auto param_lossfactor(StageUid s) const
  {
    return lossfactor.at(s);
  }
  [[nodiscard]] auto param_fcost(StageUid s) const { return fcost.at(s); }
  /// @}

private:
  OptTBRealSched fmin;
  OptTBRealSched fmin_fcost;  // soft-`fmin` penalty ($/(m³/s)/h); empty ⇒ hard
  OptTBRealSched fmax;
  OptTRealSched capacity;
  OptTRealSched lossfactor;
  OptTRealSched fcost;

  STBIndexHolder<ColIndex> flow_cols;
  /// Blocks with fmax = fmin = 0 and no flow column (`lp_reduction`).
  ZeroCells zero_cells_;
  /// Soft-`fmin` shortfall columns and floor rows (only blocks with
  /// `fmin > 0` and `fmin_fcost > 0`).
  STBIndexHolder<ColIndex> fmin_unserved_cols;
  STBIndexHolder<RowIndex> fmin_soft_rows;

  /// Water travel-time routing of the junction_a → junction_b link.
  WaterTravelRoute m_route_;
  FlowRampRows m_flow_ramp_;
  /// `fmin_rule` (inflow axis): resolved rule (first `add_to_lp`) and the
  /// per-block `fmax` cap the rule value is clamped to.
  std::optional<InflowRuleSource> m_fmin_rule_src_;
  STBIndexHolder<double> m_rule_fmax_;
  /// The block's own `fmin` under the rule; kept only when the rule has a
  /// `months` filter or `combine = max` (else unused).
  STBIndexHolder<double> m_rule_own_fmin_;
};

using WaterwayLPId = ObjectId<class WaterwayLP>;
using WaterwayLPSId = ObjectSingleId<class WaterwayLP>;

// Pin the data-struct constant value so an accidental rename of the
// `Waterway::class_name` literal fails the build (LP row labels and
// CSV outputs depend on the exact string `"Waterway"`).
static_assert(WaterwayLP::Element::class_name == LPClassName {"Waterway"},
              "Waterway::class_name must remain \"Waterway\"");

}  // namespace gtopt
