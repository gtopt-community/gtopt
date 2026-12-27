/**
 * @file      flowgate_lp.hpp
 * @brief     LP row of a Flowgate (joint limits on several line flows)
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One ranged row per (scenario, stage, block), on the flow columns that
 * `LineLP` already built:
 *
 *     min_flow <= sum_l c_l * flow_l - slack_pos + slack_neg <= max_flow
 *
 * The slacks exist only with a soft limit.  No other column is added, and
 * a system without flowgates builds the same LP as before.
 */

#pragma once

#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/element_index.hpp>
#include <gtopt/flowgate.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/object_lp.hpp>
#include <gtopt/schedule.hpp>
#include <gtopt/slack_mode.hpp>

namespace gtopt
{

using FlowgateLPSId = ObjectSingleId<class FlowgateLP>;

class FlowgateLP : public ObjectLP<Flowgate>
{
public:
  /// Row, primal output and PAMPL attribute: the flowgate flow [MW].
  static constexpr std::string_view FlowName {"flow"};
  /// Flow above `max_flow` [MW] (soft limits only).
  static constexpr std::string_view SlackPosName {"slack_pos"};
  /// Flow below `min_flow` [MW] (soft limits only).
  static constexpr std::string_view SlackNegName {"slack_neg"};

  explicit FlowgateLP(const Flowgate& flowgate, const InputContext& ic);

  [[nodiscard]] constexpr auto&& flowgate(this auto&& self) noexcept
  {
    return self.object();
  }

  [[nodiscard]] bool add_to_lp(const SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);

  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  [[nodiscard]] std::optional<double> param_min_flow(StageUid s,
                                                     BlockUid b) const
  {
    return min_flow_.optval(s, b);
  }
  [[nodiscard]] std::optional<double> param_max_flow(StageUid s,
                                                     BlockUid b) const
  {
    return max_flow_.optval(s, b);
  }

  /// The limit rows per (scenario, stage) and block; no entry for a block
  /// without a limit or without a line in service.
  [[nodiscard]] const auto& flow_rows() const noexcept { return flow_rows_; }

private:
  /// Member lines and their coefficients, in the order of the input.
  std::vector<std::pair<ElementIndex<LineLP>, double>> lines_;

  OptTBRealSched min_flow_;  ///< Lower limit [MW]
  OptTBRealSched max_flow_;  ///< Upper limit [MW]
  ResolvedSlack slack_;  ///< Hard, or soft at a cost [$/MWh]

  STBIndexHolder<RowIndex> flow_rows_;
  STBIndexHolder<ColIndex> slack_pos_cols_;
  STBIndexHolder<ColIndex> slack_neg_cols_;
  /// Columns whose weighted sum is the flowgate flow (output only).
  STBIndexHolder<std::vector<std::pair<ColIndex, double>>> flow_terms_;
};

}  // namespace gtopt
