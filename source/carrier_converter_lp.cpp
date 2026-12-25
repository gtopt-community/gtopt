/**
 * @file      carrier_converter_lp.cpp
 * @brief     Implementation of CarrierConverterLP (multi-carrier converter)
 * @date      Sat May 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <utility>

#include <gtopt/carrier_converter_lp.hpp>
#include <gtopt/carrier_loop.hpp>
#include <gtopt/carrier_node_visit.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reported_emission.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

namespace
{

[[nodiscard]] bool node_is_active(const SystemContext& sc,
                                  Carrier carrier,
                                  const SingleId& sid,
                                  const StageLP& stage)
{
  return carrier_node_is_active(sc, carrier, sid, stage);
}

}  // namespace

CarrierConverterLP::CarrierConverterLP(const CarrierConverter& pcc,
                                       const InputContext& ic)
    : CapacityBase(pcc, ic, Element::class_name)
    , efficiency(ic, Element::class_name, id(), std::move(object().efficiency))
    , ocost(ic, Element::class_name, id(), std::move(object().ocost))
    , m_lossless_(ic.system_context().options().lossless())
{
}

bool CarrierConverterLP::is_built(const SystemContext& sc,
                                  const StageLP& stage) const
{
  const auto& cc = carrier_converter();
  return is_active(stage)
      && (!cc.from_node.has_value()
          || node_is_active(sc, cc.from_carrier, *cc.from_node, stage))
      && (!cc.to_node.has_value()
          || node_is_active(sc, cc.to_carrier, *cc.to_node, stage));
}

bool CarrierConverterLP::add_to_lp(SystemContext& sc,
                                   const ScenarioLP& scenario,
                                   const StageLP& stage,
                                   LinearProblem& lp)
{
  static constexpr auto ampl_name = Element::class_name.snake_case();

  if (!CapacityBase::add_to_lp(sc, ampl_name, scenario, stage, lp)) [[unlikely]]
  {
    return false;
  }

  // Out of service, or an endpoint node out of service: no conversion
  // in this stage (no columns, nothing stamped).  Before this gate an
  // inactive converter kept converting and an inactive endpoint node
  // threw from its balance-row lookup.
  const auto& cc = carrier_converter();
  if (!is_active(stage)
      || (cc.from_node.has_value()
          && !node_is_active(sc, cc.from_carrier, *cc.from_node, stage))
      || (cc.to_node.has_value()
          && !node_is_active(sc, cc.to_carrier, *cc.to_node, stage)))
  {
    return true;
  }

  sc.register_ampl_type_metadata(ampl_name, uid(), carrier_converter().type);

  auto&& [opt_capacity, capacity_col] = capacity_and_col(stage, lp);
  const double stage_capacity = opt_capacity.value_or(LinearProblem::DblMax);

  const auto& blocks = stage.blocks();

  // Lossless mode: a conversion that runs against an earlier one returns
  // exactly what that one took (carrier_loop.hpp).
  CarrierLoop loop;
  if (m_lossless_ && cc.from_node.has_value() && cc.to_node.has_value()) {
    if (!m_loop_arc_) {
      m_loop_arc_ = CarrierArc {
          .from_carrier = cc.from_carrier,
          .from = carrier_node_uid(sc, cc.from_carrier, *cc.from_node),
          .to_carrier = cc.to_carrier,
          .to = carrier_node_uid(sc, cc.to_carrier, *cc.to_node),
      };
    }
    loop.scan<CarrierConverterLP>(sc, scenario, stage, *m_loop_arc_, this);
  }
  const auto efficiency_at = [&](BlockUid b)
  {
    return loop.return_rate(b).value_or(
        efficiency.optval(stage.uid(), b).value_or(1.0));
  };
  // Operating money: 0 tCO₂-eq under objective_mode = emissions (the
  // emissions are those of the burning element, not this price).
  const auto ocost_at = [&](BlockUid b)
  {
    return reported_emission_cost(
        sc.options(), ocost.optval(stage.uid(), b).value_or(0.0), {});
  };

  const bool has_from = cc.from_node.has_value();
  const bool has_to = cc.to_node.has_value();

  BIndexHolder<ColIndex> inputs;
  BIndexHolder<RowIndex> crows;
  map_reserve(inputs, blocks.size());
  if (capacity_col) {
    map_reserve(crows, blocks.size());
  }

  for (auto&& block : blocks) {
    const auto buid = block.uid();
    const double cost_b =
        CostHelper::block_ecost(scenario, stage, block, ocost_at(buid));
    inputs[buid] = lp.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = stage_capacity,
        .cost = cost_b,
        .class_name = Element::class_name.full_name(),
        .variable_name = InputName,
        .variable_uid = uid(),
        .context = make_block_context(scenario.uid(), stage.uid(), block.uid()),
    });

    // Expandable converter: `input ≤ capainst` (the column bound above
    // only caps it by `capmax`).  Same row as GeneratorLP's capacity
    // row.
    if (capacity_col) {
      auto crow =
          SparseRow {
              .class_name = Element::class_name.full_name(),
              .constraint_name = CapacityName,
              .variable_uid = uid(),
              .context =
                  make_block_context(scenario.uid(), stage.uid(), block.uid()),
          }
              .greater_equal(0);
      crow[*capacity_col] = 1;
      crow[inputs[buid]] = -1;
      crows[buid] = lp.add_row(std::move(crow));
    }
  }

  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  input_cols[st_key] = std::move(inputs);
  if (!crows.empty()) {
    capacity_rows[st_key] = std::move(crows);
  }
  const auto& inputs_at = input_cols.at(st_key);

  // Stamp into the from-node balance row: −1 × input (withdrawal).
  if (has_from) {
    const auto& brows_from = carrier_node_balance_rows(
        sc, cc.from_carrier, cc.from_node.value(), scenario, stage);
    for (auto&& block : blocks) {
      const auto buid = block.uid();
      auto& brow = lp.row_at(brows_from.at(buid));
      brow[inputs_at.at(buid)] = -1.0;
    }
  }

  // Stamp into the to-node balance row: +efficiency × input (injection).
  if (has_to) {
    const auto& brows_to = carrier_node_balance_rows(
        sc, cc.to_carrier, cc.to_node.value(), scenario, stage);
    for (auto&& block : blocks) {
      const auto buid = block.uid();
      auto& brow = lp.row_at(brows_to.at(buid));
      brow[inputs_at.at(buid)] = +efficiency_at(buid);
    }
  }

  if (m_loop_arc_) {
    auto& columns = m_loop_columns_[st_key];
    for (const auto& [buid, col] : inputs_at) {
      const CarrierLoopColumn own {
          .col = col,
          .input = 1.0,
          .output = efficiency_at(buid),
      };
      columns[buid] = own;
      if (const auto fold =
              loop.fold(lp,
                        buid,
                        own,
                        {
                            .class_name = Element::class_name.full_name(),
                            .uid = uid(),
                            .context = make_block_context(
                                scenario.uid(), stage.uid(), buid),
                        }))
      {
        m_loop_folds_[st_key][buid] = *fold;
      }
    }
  }

  sc.add_ampl_variable(
      ampl_name, uid(), InputName, scenario, stage, input_cols.at(st_key));

  return true;
}

bool CarrierConverterLP::add_to_output(OutputContext& out) const
{
  static constexpr const auto& cname = Element::class_name;
  if (m_lossless_) {
    out.add_col_sol_values(
        cname.full_name(),
        InputName,
        id(),
        carrier_loop_solution([&](ColIndex c) { return out.primal(c); },
                              input_cols,
                              m_loop_folds_));
  } else {
    out.add_col_sol(cname, InputName, id(), input_cols);
  }
  out.add_col_cost(cname, InputName, id(), input_cols);
  out.add_row_dual(cname, CapacityName, id(), capacity_rows);
  return CapacityBase::add_to_output(out);
}

}  // namespace gtopt
