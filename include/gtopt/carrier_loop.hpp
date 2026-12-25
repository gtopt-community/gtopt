/**
 * @file      carrier_loop.hpp
 * @brief     Opposite conversions between two carrier nodes (lossless mode)
 * @date      2026-12-16
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * An electrolyser and a fuel cell, or a heat pump and a power block,
 * between the same two nodes form a loop that burns (1 − η₁·η₂) of the
 * energy: the free sink of a lossy battery.  Under
 * `model_options.lossless` the conversion that comes later in the case
 * returns exactly what the earlier one took, and the two are ONE signed
 * column, the one of the earlier element.
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <optional>
#include <vector>

#include <gtopt/carrier_arc.hpp>
#include <gtopt/carrier_node_visit.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lossless_mode.hpp>
#include <gtopt/scenario_lp.hpp>
#include <gtopt/stage_lp.hpp>
#include <gtopt/system_context.hpp>

namespace gtopt
{

[[nodiscard]] inline Uid carrier_node_uid(const SystemContext& sc,
                                          Carrier carrier,
                                          const SingleId& sid)
{
  return visit_carrier_node(
      sc, carrier, sid, [](const auto& node) -> Uid { return node.uid(); });
}

/// The conversions built before @p self that run against its arc.
class CarrierLoop
{
public:
  /// Scan the elements of class @p LP up to @p self (all of them when
  /// @p self is of another class).
  template<typename LP>
  void scan(const SystemContext& sc,
            const ScenarioLP& scenario,
            const StageLP& stage,
            const CarrierArc& arc,
            const void* self)
  {
    const auto back = arc.reversed();
    for (const auto& e : sc.elements<LP>()) {
      if (static_cast<const void*>(&e) == self) {
        break;
      }
      const auto* cols = e.find_loop_columns(scenario, stage);
      if (cols == nullptr || !e.loop_arc()) {
        continue;
      }
      if (*e.loop_arc() == arc) {
        ++m_same_;
      } else if (*e.loop_arc() == back) {
        m_back_.push_back(cols);
      }
    }
  }

  /// Output per unit of input that closes every loop without a loss or a
  /// gain: the inverse of the best opposite rate.
  [[nodiscard]] std::optional<double> return_rate(BlockUid buid) const
  {
    double best = 0.0;
    for (const auto* cols : m_back_) {
      if (const auto it = cols->find(buid); it != cols->end()) {
        best = std::max(best, it->second.rate());
      }
    }
    return best > 0.0 ? std::optional {1.0 / best} : std::nullopt;
  }

  /// Fold @p own into the column of its partner (the n-th conversion of an
  /// arc pairs with the n-th opposite one).  Nothing when it has none, or
  /// when their rates are not the inverse of each other.
  [[nodiscard]] std::optional<CarrierLoopFold> fold(
      LinearProblem& lp,
      BlockUid buid,
      const CarrierLoopColumn& own,
      const SignedFlowLabels& labels) const
  {
    if (m_same_ >= m_back_.size()) {
      return std::nullopt;
    }
    const auto it = m_back_[m_same_]->find(buid);
    if (it == m_back_[m_same_]->end()) {
      return std::nullopt;
    }
    const auto& lead = it->second;
    const double product = lead.rate() * own.rate();
    if (product < 1.0 - 1e-9 || product > 1.0 + 1e-9) {
      return std::nullopt;
    }
    const double ratio = lead.output / own.input;
    auto& flow = lp.col_at(lead.col);
    auto& closed = lp.col_at(own.col);
    static constexpr double unrated = 1e20;
    const auto [low, upp] = signed_flow_bounds(
        flow.lowb, flow.uppb, closed.lowb, closed.uppb / ratio);
    const double pos = flow.cost;
    const double neg = std::max({closed.cost * ratio, 0.0, -pos});
    flow.lowb = low <= -unrated ? -lp.infinity() : low;
    flow.uppb = upp >= unrated ? lp.infinity() : upp;
    closed.lowb = 0.0;
    closed.uppb = 0.0;
    closed.cost = 0.0;
    add_signed_flow_cost(lp, lead.col, pos, neg, labels);
    lp.add_signed_flow({
        .flow = lead.col,
        .closed = own.col,
        .ratio = ratio,
        .labels = labels,
    });
    return CarrierLoopFold {
        .lead = lead.col,
        .ratio = ratio,
    };
  }

private:
  std::vector<const BIndexHolder<CarrierLoopColumn>*> m_back_ {};
  std::size_t m_same_ {0};
};

/// Solution of a conversion whose column may be signed or folded.
template<typename Primal>
[[nodiscard]] STBIndexHolder<double> carrier_loop_solution(
    const Primal& primal,
    const STBIndexHolder<ColIndex>& cols,
    const STBIndexHolder<CarrierLoopFold>& folds)
{
  STBIndexHolder<double> out;
  map_reserve(out, cols.size());
  for (const auto& [key, at] : cols) {
    auto& values = out[key];
    for (const auto& [buid, col] : at) {
      values[buid] = std::max(primal(col), 0.0);
    }
  }
  for (const auto& [key, at] : folds) {
    auto& values = out[key];
    for (const auto& [buid, fold] : at) {
      values[buid] += fold.ratio * std::max(-primal(fold.lead), 0.0);
    }
  }
  return out;
}

}  // namespace gtopt
