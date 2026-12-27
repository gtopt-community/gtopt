/**
 * @file      carrier_demand_lp.hpp
 * @brief     Shared LP wrapper for the carrier offtakes (H₂, commodity)
 * @date      Fri Dec  4 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * ``HydrogenDemandLP`` and ``CommodityDemandLP`` are one element on two
 * carriers.  Per (scenario, stage, block): one ``load`` column in
 * ``[lmin, lmax]`` with cost ``−price · dur`` stamped with coefficient
 * ``−1`` into the carrier node's balance row.  Per (scenario, stage):
 * optional ``min_energy`` (≥, with an optional shortfall slack priced at
 * ``min_energy_cost``) and ``max_energy`` (≤) rows on
 * ``Σ_b dur_b · load_b``.  Only the data struct, the node LP type and the
 * node-reference field differ; they are the template arguments.
 *
 * The member functions are defined in ``carrier_demand_lp.cpp`` and
 * explicitly instantiated for the two demands.
 */

#pragma once

#include <concepts>
#include <string_view>

#include <gtopt/index_holder.hpp>
#include <gtopt/object_lp.hpp>
#include <gtopt/scenario_lp.hpp>
#include <gtopt/schedule.hpp>
#include <gtopt/single_id.hpp>
#include <gtopt/stage_lp.hpp>

namespace gtopt
{

class InputContext;
class LinearProblem;
class OutputContext;
class SystemContext;

/// @tparam Demand   data struct (``HydrogenDemand``, ``CommodityDemand``)
/// @tparam NodeLP   carrier node LP (``HydrogenNodeLP``, ...)
/// @tparam NodeRef  pointer to the ``OptSingleId`` node field
template<typename Demand, typename NodeLP, auto NodeRef>
  requires std::same_as<decltype(NodeRef), OptSingleId Demand::*>
class CarrierDemandLP : public ObjectLP<Demand>
{
public:
  using Base = ObjectLP<Demand>;
  using typename Base::Element;

  static constexpr std::string_view LoadName {"load"};
  static constexpr std::string_view MinEnergyName {"min_energy"};
  static constexpr std::string_view MaxEnergyName {"max_energy"};
  static constexpr std::string_view MinEnergySlackName {"min_energy_slack"};

  explicit CarrierDemandLP(const Demand& demand, const InputContext& ic);

  [[nodiscard]] bool add_to_lp(SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);

  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  [[nodiscard]] const auto& load_cols_at(const ScenarioLP& scenario,
                                         const StageLP& stage) const
  {
    return load_cols_.at({scenario.uid(), stage.uid()});
  }

  /// @name Parameter accessors for PAMPL user-constraint resolution
  /// @{
  [[nodiscard]] auto param_lmax(StageUid s, BlockUid b) const
  {
    return lmax_.at(s, b);
  }
  [[nodiscard]] auto param_lmin(StageUid s, BlockUid b) const
  {
    return lmin_.at(s, b);
  }
  [[nodiscard]] auto param_price(StageUid s, BlockUid b) const
  {
    return price_.at(s, b);
  }
  [[nodiscard]] auto param_min_energy(StageUid s) const
  {
    return min_energy_.at(s);
  }
  [[nodiscard]] auto param_max_energy(StageUid s) const
  {
    return max_energy_.at(s);
  }
  [[nodiscard]] auto param_min_energy_cost(StageUid s) const
  {
    return min_energy_cost_.at(s);
  }
  /// @}

private:
  OptTBRealSched lmax_;
  OptTBRealSched lmin_;
  OptTBRealSched price_;
  OptTRealSched min_energy_;
  OptTRealSched max_energy_;
  OptTRealSched min_energy_cost_;

  STBIndexHolder<ColIndex> load_cols_;
  /// Blocks with lmax = 0 and no load column (`lp_reduction`).
  ZeroCells zero_cells_;
  STIndexHolder<RowIndex> min_energy_rows_;
  STIndexHolder<RowIndex> max_energy_rows_;
  STIndexHolder<ColIndex> min_energy_slack_cols_;
};

}  // namespace gtopt
