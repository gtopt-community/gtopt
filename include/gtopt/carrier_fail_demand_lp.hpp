/**
 * @file      carrier_fail_demand_lp.hpp
 * @brief     Shared LP wrapper for a scheduled carrier offtake with a
 *            curtailment price
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Generalisation of ``GasDemandLP``.  Per (scenario, stage, block):
 *
 *   node balance row b:  … = load[b]   (the load shifts the row bounds)
 *   fail[b] ∈ [0, load[b]], cost fail_cost · Δt, +1 in the node row
 *                                           (only when fail_cost is set)
 *   PAMPL ``served`` = load − fail          (no column)
 *
 * Optional elastic demand (``Demand::elastic``, see
 * ``elastic_demand.hpp``): stepwise down / up columns around the load
 * (TIMES-style demand curve).  Unset = the shape above, LP unchanged.
 *
 * @tparam Demand   data struct (``DieselDemand``)
 * @tparam NodeLP   node LP of the demand's carrier (``DieselNodeLP``);
 *                  must expose ``NodeKey`` / ``TypeKey`` metadata keys
 * @tparam NodeRef  pointer to the ``SingleId`` node member
 */

#pragma once

#include <string_view>
#include <vector>

#include <gtopt/elastic_demand.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/object_lp.hpp>
#include <gtopt/schedule.hpp>

namespace gtopt
{

/// A demand struct with the optional ``elastic`` curve member.
template<typename Demand>
concept DemandWithElastic = requires(const Demand& d) { d.elastic; };

class InputContext;
class LinearProblem;
class OutputContext;
class SystemContext;

template<typename Demand, typename NodeLP, auto NodeRef>
class CarrierFailDemandLP : public ObjectLP<Demand>
{
public:
  using Base = ObjectLP<Demand>;
  using typename Base::Element;

  static constexpr std::string_view LoadName {"load"};
  static constexpr std::string_view FailName {"fail"};
  static constexpr std::string_view ServedName {"served"};
  /// Elastic down steps (curtailment below the load), summed in output.
  static constexpr std::string_view ElasticDownName {"elastic_down"};
  /// Elastic up steps (extra consumption above the load).
  static constexpr std::string_view ElasticUpName {"elastic_up"};

  explicit CarrierFailDemandLP(const Demand& demand, const InputContext& ic);

  /// Active in @p stage AND every part the element needs to build is
  /// active (its node ends).  `add_to_lp` builds nothing when this is
  /// false, and the UserConstraint resolver's activity probe reads it,
  /// so a term on such an element is an implicit 0 (internal #937).
  [[nodiscard]] bool is_built(const SystemContext& sc,
                              const StageLP& stage) const;

  [[nodiscard]] bool add_to_lp(SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);

  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  [[nodiscard]] const auto& fail_cols_at(const ScenarioLP& scenario,
                                         const StageLP& stage) const
  {
    return fail_cols_.at({scenario.uid(), stage.uid()});
  }

  /// Plain fail columns (empty when the load is hard).
  [[nodiscard]] const auto& fail_cols() const noexcept { return fail_cols_; }

  /// Steps of the elastic curve (empty = not elastic).
  [[nodiscard]] const ElasticSteps& elastic_steps() const noexcept
  {
    return steps_;
  }
  [[nodiscard]] const auto& elastic_down_cols() const noexcept
  {
    return down_cols_;
  }
  [[nodiscard]] const auto& elastic_up_cols() const noexcept
  {
    return up_cols_;
  }

  [[nodiscard]] auto param_load(StageUid s, BlockUid b) const
  {
    return load_.at(s, b);
  }
  [[nodiscard]] auto param_fail_cost(StageUid s) const
  {
    return fail_cost_.at(s);
  }

private:
  OptTBRealSched load_;
  OptTRealSched fail_cost_;

  ElasticSteps steps_;

  STBIndexHolder<ColIndex> fail_cols_;
  STBIndexHolder<std::vector<ColIndex>> down_cols_;
  STBIndexHolder<std::vector<ColIndex>> up_cols_;
  STBIndexHolder<double> load_values_;
};

}  // namespace gtopt
