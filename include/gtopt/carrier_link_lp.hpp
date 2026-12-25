/**
 * @file      carrier_link_lp.hpp
 * @brief     Shared LP wrapper for links between two nodes of one carrier
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * ``CarrierLinkLP`` is the generic directed link of a carrier network
 * (a diesel truck route today).  Per (scenario, stage, block):
 *
 *   flow[b] ∈ [max(0, fmin), min(fmax, capacity)]      cost = cost · Δt
 *   node_a balance row b:  … − flow[b]
 *   node_b balance row b:  … + efficiency · flow[b]
 *   capainst − flow[b] ≥ 0                              (expandable only)
 *
 * The physics of the carrier (Kirchhoff, gas flow, water losses, …) is
 * the carrier's transport law (``transport_law.hpp``), selected from
 * the node carrier at compile time.
 *
 * Lossless mode (``model_options.lossless``): efficiency 1, and a link
 * that runs against an earlier link of the same class between the same
 * two nodes is folded into that link's column (``carrier_loop.hpp``):
 * ONE signed flow per block, the later column closed at 0, its freight
 * on the negative part of the signed flow, the output split by sign.
 *
 * @tparam Link    data struct (``DieselRoute``)
 * @tparam NodeLP  node LP of the link's carrier (``DieselNodeLP``)
 * @tparam NodeA   pointer to the origin-node ``SingleId`` member
 * @tparam NodeB   pointer to the end-node ``SingleId`` member
 */

#pragma once

#include <optional>
#include <string_view>

#include <gtopt/capacity_object_lp.hpp>
#include <gtopt/carrier_arc.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/scenario_lp.hpp>
#include <gtopt/schedule.hpp>
#include <gtopt/stage_lp.hpp>
#include <gtopt/transport_law.hpp>

namespace gtopt
{

class InputContext;
class LinearProblem;
class OutputContext;
class SystemContext;

template<typename Link, typename NodeLP, auto NodeA, auto NodeB>
class CarrierLinkLP : public CapacityObjectLP<Link>
{
public:
  static constexpr std::string_view FlowName {"flow"};
  /// Expansion row `capainst − flow ≥ 0` (only when expandable).
  static constexpr std::string_view CapacityName {"capacity"};
  static constexpr std::string_view TypeKey {"type"};

  using CapacityBase = CapacityObjectLP<Link>;
  using typename CapacityBase::Element;
  using Law = transport_law_t<Link::carrier>;

  explicit CarrierLinkLP(const Link& plink, const InputContext& ic);

  /// Active in @p stage AND every part the element needs to build is
  /// active (its node ends).  `add_to_lp` builds nothing when this is
  /// false, and the UserConstraint resolver's activity probe reads it,
  /// so a term on such an element is an implicit 0 (internal #937).
  [[nodiscard]] bool is_built(const SystemContext& sc,
                              const StageLP& stage) const;

  bool add_to_lp(SystemContext& sc,
                 const ScenarioLP& scenario,
                 const StageLP& stage,
                 LinearProblem& lp);

  bool add_to_output(OutputContext& out) const;

  /// Flow columns of a cell; empty when the link (or an end node) is
  /// out of service there.
  [[nodiscard]] const auto& flow_cols_at(const ScenarioLP& scenario,
                                         const StageLP& stage) const
  {
    return find_or_empty_inner(flow_cols_, scenario, stage);
  }

  /// Arc of the link under the lossless mode (unset otherwise) and its
  /// columns in a cell, read by `CarrierLoop` (carrier_loop.hpp).
  [[nodiscard]] const std::optional<CarrierArc>& loop_arc() const noexcept
  {
    return m_loop_arc_;
  }
  [[nodiscard]] const BIndexHolder<CarrierLoopColumn>* find_loop_columns(
      const ScenarioLP& scenario, const StageLP& stage) const
  {
    const auto it = m_loop_columns_.find({scenario.uid(), stage.uid()});
    return it != m_loop_columns_.end() ? &it->second : nullptr;
  }

  /// @name Parameter accessors for PAMPL user-constraint resolution
  /// @{
  [[nodiscard]] auto param_fmin(StageUid s, BlockUid b) const
  {
    return fmin_.at(s, b);
  }
  [[nodiscard]] auto param_fmax(StageUid s, BlockUid b) const
  {
    return fmax_.at(s, b);
  }
  [[nodiscard]] auto param_cost(StageUid s, BlockUid b) const
  {
    return cost_.at(s, b);
  }
  [[nodiscard]] auto param_efficiency(StageUid s, BlockUid b) const
  {
    return efficiency_.at(s, b);
  }
  /// @}

private:
  OptTBRealSched fmin_;
  OptTBRealSched fmax_;
  OptTBRealSched cost_;
  OptTBRealSched efficiency_;

  STBIndexHolder<ColIndex> flow_cols_;
  STBIndexHolder<RowIndex> capacity_rows_;

  bool m_lossless_ {false};
  std::optional<CarrierArc> m_loop_arc_ {};
  STBIndexHolder<CarrierLoopColumn> m_loop_columns_ {};
  STBIndexHolder<CarrierLoopFold> m_loop_folds_ {};
};

}  // namespace gtopt
