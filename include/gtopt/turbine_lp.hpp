/**
 * @file      turbine_lp.hpp
 * @brief     Defines the TurbineLP class for linear programming representation
 * @date      Thu Jul 31 01:50:54 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module defines the TurbineLP class which provides the linear programming
 * representation of a hydroelectric turbine, including its constraints and
 * relationships with waterways and generators.
 */
#pragma once

#include <gtopt/bound_fold.hpp>
#include <gtopt/flow_lp.hpp>
#include <gtopt/generator_lp.hpp>
#include <gtopt/junction_lp.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/turbine.hpp>
#include <gtopt/utils.hpp>
#include <gtopt/water_travel_route.hpp>
#include <gtopt/waterway_lp.hpp>

namespace gtopt
{

// Forward declaration to avoid circular includes (system_lp.hpp includes
// turbine_lp.hpp).
class SystemLP;

/// Single-ID alias for referencing a TurbineLP in other LP elements
using TurbineLPSId = ObjectSingleId<class TurbineLP>;

/**
 * @brief Linear programming representation of a hydroelectric turbine
 *
 * This class extends ObjectLP to provide LP-specific functionality for
 * turbines, including:
 * - Conversion rate constraints between water flow and power generation
 * - Relationships with connected waterways and generators
 * - Output of dual variables for sensitivity analysis
 */
class TurbineLP : public ObjectLP<Turbine>
{
public:
  static constexpr std::string_view ConversionName {"conversion"};
  static constexpr std::string_view CapacityName {"capacity"};
  /// Name of the turbine-owned flow column emitted in built-in waterway mode.
  static constexpr std::string_view FlowName {"flow"};

  /**
   * @brief Construct a TurbineLP from a Turbine and input context
   * @param pturbine The turbine to represent
   * @param ic Input context containing system configuration
   */
  explicit TurbineLP(const Turbine& pturbine, InputContext& ic);

  [[nodiscard]] constexpr auto&& turbine(this auto&& self) noexcept
  {
    return self.object();
  }

  /// @return Whether this turbine uses a flow reference (not a waterway)
  [[nodiscard]] constexpr bool uses_flow() const noexcept
  {
    return turbine().flow.has_value();
  }

  /// @return Whether this turbine carries its own flow arc between junctions
  /// (built-in waterway mode), enabled when `junction_a` is set.  In this mode
  /// the turbine owns a flow column that debits `junction_a`, optionally
  /// credits `junction_b` (when set), and converts the flow to power — no
  /// separate Waterway element is needed.
  [[nodiscard]] constexpr bool uses_junctions() const noexcept
  {
    return turbine().junction_a.has_value();
  }

  /// @return Whether the built-in waterway mode credits a downstream junction.
  /// When false (junction_b unset), the turbined flow drains out of the system
  /// — used for terminal (run-to-sea) plants.
  [[nodiscard]] constexpr bool has_junction_b() const noexcept
  {
    return turbine().junction_b.has_value();
  }

  [[nodiscard]] auto junction_a_sid() const -> JunctionLPSId
  {
    return JunctionLPSId {require_sid(
        turbine().junction_a, "TurbineLP::junction_a_sid", "junction_a")};
  }

  [[nodiscard]] auto junction_b_sid() const -> JunctionLPSId
  {
    return JunctionLPSId {require_sid(
        turbine().junction_b, "TurbineLP::junction_b_sid", "junction_b")};
  }

  [[nodiscard]] auto waterway_sid() const -> WaterwayLPSId
  {
    return WaterwayLPSId {
        require_sid(turbine().waterway, "TurbineLP::waterway_sid", "waterway")};
  }

  [[nodiscard]] auto flow_sid() const -> FlowLPSId
  {
    return FlowLPSId {
        require_sid(turbine().flow, "TurbineLP::flow_sid", "flow")};
  }

  [[nodiscard]] constexpr auto generator_sid() const noexcept
  {
    return GeneratorLPSId {turbine().generator};
  }

  /// @return Whether this turbine has drainage enabled
  [[nodiscard]] constexpr auto drain() const noexcept
  {
    return turbine().drain.value_or(false);
  }

  /// @return Power per unit of turbined flow [MW/(m³/s)] in the stage
  /// (efficiency × production factor), as the conversion row uses it.
  [[nodiscard]] auto stage_conversion_rate(StageUid tuid) const -> Real
  {
    return efficiency.at(tuid).value_or(1.0)
        * production_factor.at(tuid).value_or(1.0);
  }

  /// @return The turbine efficiency [p.u.] for the given stage (default 1.0)
  [[nodiscard]] auto stage_efficiency(StageUid tuid) const -> Real
  {
    return efficiency.at(tuid).value_or(1.0);
  }

  /// @name Parameter accessors for user constraint resolution.
  /// Per-stage Turbine schedules — discard the block argument.  Returned
  /// by the ``ampl_dispatch_registry`` shims so PAMPL constraints can
  /// reference ``turbine('X').<field>`` as a constant scalar.
  /// @{
  [[nodiscard]] auto param_production_factor(StageUid s) const
  {
    return production_factor.at(s);
  }
  [[nodiscard]] auto param_efficiency(StageUid s) const
  {
    return efficiency.at(s);
  }
  [[nodiscard]] auto param_capacity(StageUid s) const { return capacity.at(s); }
  /// @}

  [[nodiscard]] bool add_to_lp(SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);

  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  /// Resolved travel-time model of the built-in outlet (``none`` unless
  /// the turbine uses junctions, has ``junction_b`` and ``travel_time >
  /// 0`` with ``use_water_travel_time`` on)
  /// on @p stage (``none`` on the non-periodic stages of SDDP /
  /// cascade; see resolve_water_travel_mode).
  [[nodiscard]] WaterTravelMode travel_mode(const SystemContext& sc,
                                            const StageLP& stage) const;

  /// Routing of the built-in outlet `junction_a → junction_b` (empty
  /// unless a travel time is active).
  [[nodiscard]] const WaterTravelRoute& route() const noexcept
  {
    return m_route_;
  }

  /// Flow-ramp rows of `Turbine.flow_ramp` (empty when unset).
  [[nodiscard]] const FlowRampRows& flow_ramp_rows() const noexcept
  {
    return m_flow_ramp_;
  }

  /// Access conversion-rate constraint row indices for a (scenario, stage)
  [[nodiscard]] auto conversion_rows_at(const ScenarioLP& scenario,
                                        const StageLP& stage) const
      -> const BIndexHolder<RowIndex>&
  {
    return conversion_rows.at({scenario.uid(), stage.uid()});
  }

  /// Non-throwing `conversion_rows_at`: nullptr when (scenario, stage) was
  /// not built (turbine inactive, or no conversion row in the cell).
  [[nodiscard]] const BIndexHolder<RowIndex>* find_conversion_rows(
      const ScenarioLP& scenario, const StageLP& stage) const noexcept
  {
    const auto it = conversion_rows.find({scenario.uid(), stage.uid()});
    return it != conversion_rows.end() ? &it->second : nullptr;
  }

  /// Per-block ``flow ≤ capacity`` rows of a (scenario, stage) (waterway
  /// mode).  Empty when no capacity is set, or under ``lp_reduction``
  /// (the capacity is then the waterway column's upper bound).
  [[nodiscard]] const auto& capacity_rows_at(const ScenarioLP& scenario,
                                             const StageLP& stage) const
  {
    return find_or_empty_inner(capacity_rows, scenario, stage);
  }

  /// Access the turbine-owned flow columns (built-in waterway mode) for a
  /// (scenario, stage).  Returns an empty inner map when the turbine does not
  /// use junctions or every block was elided by the zero-bound skip.
  [[nodiscard]] const auto& flow_cols_at(const ScenarioLP& scenario,
                                         const StageLP& stage) const
  {
    return find_or_empty_inner(flow_cols, scenario, stage);
  }

private:
  OptTRealSched production_factor;
  OptTRealSched efficiency;
  OptTRealSched capacity;

  STBIndexHolder<RowIndex> conversion_rows;
  /// Conversion rows `gen ≤ rate · d` of a constant flow taken as bounds
  /// of the generation column (`lp_reduction`, see bound_fold.hpp).
  STBIndexHolder<BoundFold> conversion_folds_;
  STBIndexHolder<RowIndex> capacity_rows;
  STBIndexHolder<ColIndex> flow_cols;
  WaterTravelRoute m_route_;
  FlowRampRows m_flow_ramp_;

  /// Built-in outlet in service on `stage` (turbine and both junctions).
  [[nodiscard]] bool outlet_active(const SystemContext& sc,
                                   const StageLP& stage) const;
};

// Pin the data-struct constant value so an accidental rename of the
// `Turbine::class_name` literal fails the build (LP row labels and
// CSV outputs depend on the exact string `"Turbine"`).
static_assert(TurbineLP::Element::class_name == LPClassName {"Turbine"},
              "Turbine::class_name must remain \"Turbine\"");

}  // namespace gtopt
