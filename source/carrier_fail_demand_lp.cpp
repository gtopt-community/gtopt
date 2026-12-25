/**
 * @file      carrier_fail_demand_lp.cpp
 * @brief     CarrierFailDemandLP — scheduled offtake with curtailment
 * @date      Thu Dec 03 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Same LP as ``GasDemandLP`` (see ``carrier_fail_demand_lp.hpp``).
 */

#include <algorithm>
#include <format>
#include <stdexcept>
#include <utility>
#include <vector>

#include <gtopt/ampl_variable.hpp>
#include <gtopt/carrier_fail_demand_lp.hpp>
#include <gtopt/coal_demand_lp.hpp>
#include <gtopt/coal_node_lp.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/diesel_demand_lp.hpp>
#include <gtopt/diesel_node_lp.hpp>
#include <gtopt/firewood_demand_lp.hpp>
#include <gtopt/firewood_node_lp.hpp>
#include <gtopt/fuel_oil_demand_lp.hpp>
#include <gtopt/fuel_oil_node_lp.hpp>
#include <gtopt/kerosene_demand_lp.hpp>
#include <gtopt/kerosene_node_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lpg_demand_lp.hpp>
#include <gtopt/lpg_node_lp.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/thermal_demand_lp.hpp>
#include <gtopt/thermal_node_lp.hpp>

namespace gtopt
{

template<typename Demand, typename NodeLP, auto NodeRef>
CarrierFailDemandLP<Demand, NodeLP, NodeRef>::CarrierFailDemandLP(
    const Demand& demand, const InputContext& ic)
    : Base(demand, ic, Element::class_name)
    , load_(ic, Element::class_name, this->id(), std::move(this->object().load))
    , fail_cost_(ic,
                 Element::class_name,
                 this->id(),
                 std::move(this->object().fail_cost))
{
  static_assert(SameCarrier<Demand, typename NodeLP::Element>,
                "CarrierFailDemandLP: the demand and its node must share a "
                "carrier");
  if constexpr (DemandWithElastic<Demand>) {
    if (const auto& e = this->object().elastic) {
      auto st = make_elastic_steps(*e);
      if (!st) {
        throw std::invalid_argument {
            std::format("{} '{}': {}",
                        Element::class_name.full_name(),
                        this->object().name,
                        st.error())};
      }
      steps_ = std::move(*st);
    }
  }
}

template<typename Demand, typename NodeLP, auto NodeRef>
bool CarrierFailDemandLP<Demand, NodeLP, NodeRef>::is_built(
    const SystemContext& sc, const StageLP& stage) const
{
  using NodeSId = ObjectSingleId<NodeLP>;
  return this->is_active(stage)
      && sc.element<NodeLP>(NodeSId {this->object().*NodeRef}).is_active(stage);
}

template<typename Demand, typename NodeLP, auto NodeRef>
bool CarrierFailDemandLP<Demand, NodeLP, NodeRef>::add_to_lp(
    SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp)
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  static constexpr auto ampl_name = Element::class_name.snake_case();
  using NodeSId = ObjectSingleId<NodeLP>;

  if (!this->is_active(stage)) {
    return true;
  }
  const auto& data = this->object();
  const auto& node = sc.element<NodeLP>(NodeSId {data.*NodeRef});
  if (!node.is_active(stage)) {
    return true;
  }
  const auto& brows = node.balance_rows_at(scenario, stage);
  const auto& blocks = stage.blocks();
  const auto stage_uid = stage.uid();
  const auto scen_uid = scenario.uid();
  const auto fail_cost = fail_cost_.at(stage_uid);

  BIndexHolder<ColIndex> cols;
  BIndexHolder<double> loads;
  map_reserve(loads, blocks.size());
  // PAMPL `served = load − fail`: the scheduled load rides as the
  // per-block offset, the fail column (when built) as a −1 leg.
  BIndexHolder<std::vector<std::pair<ColIndex, double>>> served_terms;
  BIndexHolder<std::vector<ColIndex>> down_cols;
  BIndexHolder<std::vector<ColIndex>> up_cols;
  // Elastic curve: the remainder of the load beyond the down steps
  // keeps the plain fail column (``fail_cost``; unset = hard).
  double down_total = 0.0;
  for (const auto& st : steps_.down) {
    down_total += st.share;
  }
  const double fail_share = std::max(0.0, 1.0 - down_total);
  for (const auto& block : blocks) {
    const auto buid = block.uid();
    const double load = std::max(0.0, load_.at(stage_uid, buid).value_or(0.0));
    loads[buid] = load;
    auto& brow = lp.row_at(brows.at(buid));
    // The balance row is an equality: shift both bounds by the load.
    brow.lowb += load;
    brow.uppb += load;
    if (fail_cost && fail_share > 0.0) {
      const auto col = lp.add_col(SparseCol {
          .lowb = 0.0,
          .uppb = steps_.down.empty() ? load : fail_share * load,
          .cost = CostHelper::block_ecost(scenario, stage, block, *fail_cost),
          .class_name = cname,
          .variable_name = FailName,
          .variable_uid = this->uid(),
          .context = make_block_context(scen_uid, stage_uid, buid),
      });
      cols[buid] = col;
      brow[col] = 1.0;
      served_terms[buid] = {{col, -1.0}};
    }
    // Elastic steps (empty unless ``elastic`` is set).
    const auto add_steps = [&](const std::vector<ElasticStep>& steps,
                               double sign,
                               std::string_view vname,
                               std::vector<ColIndex>& out)
    {
      for (std::size_t k = 0; k < steps.size(); ++k) {
        const auto col = lp.add_col(SparseCol {
            .lowb = 0.0,
            .uppb = steps[k].share * load,
            .cost = sign
                * CostHelper::block_ecost(
                        scenario, stage, block, steps[k].price),
            .class_name = cname,
            .variable_name = vname,
            .variable_uid = this->uid(),
            .context = make_block_context(
                scen_uid, stage_uid, buid, static_cast<int>(k)),
        });
        brow[col] = sign;
        served_terms[buid].emplace_back(col, -sign);
        out.push_back(col);
      }
    };
    if (!steps_.down.empty()) {
      add_steps(steps_.down, 1.0, ElasticDownName, down_cols[buid]);
    }
    if (!steps_.up.empty()) {
      add_steps(steps_.up, -1.0, ElasticUpName, up_cols[buid]);
    }
  }

  const auto st_key = std::tuple {scen_uid, stage_uid};
  sc.add_ampl_variable(
      ampl_name, this->uid(), ServedName, scenario, stage, served_terms, loads);
  if (sc.need_ampl_element_metadata(ampl_name, this->uid())) {
    AmplElementMetadata metadata;
    metadata.reserve(2);
    if (const auto& t = data.type) {
      metadata.emplace_back(NodeLP::TypeKey, *t);
    }
    metadata.emplace_back(NodeLP::NodeKey, ampl_metadata_uid(node.uid()));
    sc.register_ampl_element_metadata(
        ampl_name, this->uid(), std::move(metadata));
  }
  load_values_[st_key] = std::move(loads);
  if (!down_cols.empty()) {
    down_cols_[st_key] = std::move(down_cols);
  }
  if (!up_cols.empty()) {
    up_cols_[st_key] = std::move(up_cols);
  }
  if (!cols.empty()) {
    fail_cols_[st_key] = std::move(cols);
    sc.add_ampl_variable(ampl_name,
                         this->uid(),
                         FailName,
                         scenario,
                         stage,
                         fail_cols_.at(st_key));
  }
  return true;
}

template<typename Demand, typename NodeLP, auto NodeRef>
bool CarrierFailDemandLP<Demand, NodeLP, NodeRef>::add_to_output(
    OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  out.add_col_sol_values(cname, LoadName, this->id(), load_values_);
  if (!fail_cols_.empty()) {
    out.add_col_sol(cname, FailName, this->id(), fail_cols_);
    out.add_col_cost(cname, FailName, this->id(), fail_cols_);
  }
  if (!down_cols_.empty()) {
    out.add_col_sol(cname, ElasticDownName, this->id(), down_cols_);
  }
  if (!up_cols_.empty()) {
    out.add_col_sol(cname, ElasticUpName, this->id(), up_cols_);
  }
  return true;
}

template class CarrierFailDemandLP<DieselDemand,
                                   DieselNodeLP,
                                   &DieselDemand::diesel_node>;
template class CarrierFailDemandLP<FuelOilDemand,
                                   FuelOilNodeLP,
                                   &FuelOilDemand::fuel_oil_node>;
template class CarrierFailDemandLP<CoalDemand,
                                   CoalNodeLP,
                                   &CoalDemand::coal_node>;
template class CarrierFailDemandLP<FirewoodDemand,
                                   FirewoodNodeLP,
                                   &FirewoodDemand::firewood_node>;
template class CarrierFailDemandLP<LpgDemand, LpgNodeLP, &LpgDemand::lpg_node>;
template class CarrierFailDemandLP<KeroseneDemand,
                                   KeroseneNodeLP,
                                   &KeroseneDemand::kerosene_node>;
template class CarrierFailDemandLP<ThermalDemand,
                                   ThermalNodeLP,
                                   &ThermalDemand::thermal_node>;

}  // namespace gtopt
