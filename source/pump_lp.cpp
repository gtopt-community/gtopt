/**
 * @file      pump_lp.cpp
 * @brief     Implementation of PumpLP class
 * @date      Sat Apr 12 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module implements the PumpLP class which provides the linear
 * programming representation of hydraulic pumps, including their
 * constraints and relationships with other system components.
 */

#include <algorithm>

#include <gtopt/coupler_fail_closed.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/pump_lp.hpp>
#include <gtopt/system_context.hpp>

namespace gtopt
{
PumpLP::PumpLP(const Pump& ppump, InputContext& ic)
    : ObjectLP<Pump>(ppump, ic, Element::class_name)
    , pump_factor(ic, Element::class_name, id(), std::move(pump().pump_factor))
    , efficiency(ic, Element::class_name, id(), std::move(pump().efficiency))
    , capacity(ic, Element::class_name, id(), std::move(pump().capacity))
{
}

/**
 * @brief Adds pump constraints to the linear problem
 *
 * @param sc System context containing component relationships
 * @param scenario Current scenario being processed
 * @param stage Current stage being processed
 * @param lp Linear problem to add constraints to
 * @return true if successful, false on error
 *
 * Adds constraints that enforce the relationship between electrical power
 * consumed by the pump and water flow through the waterway.
 *
 * Conversion constraint (per block):
 *   pump_factor × flow - load <= 0
 *
 * This means: load >= pump_factor × flow, i.e. the pump must consume
 * at least pump_factor MW per m³/s of water pumped.
 *
 * Optional capacity constraint (per block):
 *   flow <= capacity
 */
bool PumpLP::add_to_lp(const SystemContext& sc,
                       const ScenarioLP& scenario,
                       const StageLP& stage,
                       LinearProblem& lp)
{
  const auto& waterway = sc.element<WaterwayLP>(waterway_sid());

  // Fail-closed coupler (R2): water is lifted through the pump waterway
  // only by paying the pump load.  An inactive pump closes the pumping
  // (positive) direction of its waterway; a reverse-flow lower bound is
  // kept.
  if (!is_active(stage)) {
    for (const auto& block : stage.blocks()) {
      if (const auto fcol =
              waterway.lookup_flow_col(scenario, stage, block.uid()))
      {
        close_producing_col(lp, *fcol);
      }
    }
    return true;
  }

  const auto stage_pump_factor = pump_factor.at(stage.uid()).value_or(1.0);
  const auto stage_efficiency = efficiency.at(stage.uid()).value_or(1.0);

  // Effective conversion: MW consumed per m³/s pumped, adjusted by efficiency.
  // Higher efficiency means less power per unit flow.
  const auto stage_conversion_rate = stage_pump_factor / stage_efficiency;

  const auto stage_capacity = capacity.at(stage.uid());

  auto&& blocks = stage.blocks();

  const auto& flow_cols = waterway.flow_cols_at(scenario, stage);

  const auto& demand = sc.element<DemandLP>(demand_sid());
  // Tolerant lookup: a pump load whose lmax is 0 over the whole stage
  // (unit not yet commissioned) has no load columns there.
  const auto& load_cols = demand.lookup_load_cols(scenario, stage);

  BIndexHolder<RowIndex> rrows;
  BIndexHolder<RowIndex> crows;
  map_reserve(rrows, blocks.size());
  map_reserve(crows, blocks.size());

  for (auto&& block : blocks) {
    const auto buid = block.uid();

    // LP-size / robustness: the upstream waterway may have P1-elided a
    // zero-flow block (waterway_lp zero-bound skip): without a flow
    // column the conversion row ``rate · flow − load ≤ 0`` reduces to
    // ``−load ≤ 0`` (always true) and the capacity row is vacuous — skip
    // both.  Write-out rule: an absent conversion/capacity row has a 0
    // dual (never bound).
    const auto fcol_it = flow_cols.find(buid);
    if (fcol_it == flow_cols.end()) {
      continue;
    }
    // Fail-closed (R2): no pump load column (lmax = 0 or demand
    // inactive) means no power to pump with — close the pumping
    // direction instead of dropping the row (free lifted water).
    const auto lcol_it = load_cols.find(buid);
    if (lcol_it == load_cols.end()) {
      close_producing_col(lp, fcol_it->second);
      continue;
    }
    const auto fcol = fcol_it->second;
    const auto lcol = lcol_it->second;

    // Conversion constraint: pump_factor/efficiency × flow - load <= 0
    // Equivalently: load >= (pump_factor / efficiency) × flow
    auto rrow = SparseRow {
        .class_name = Element::class_name.full_name(),
        .constraint_name = ConversionName,
        .variable_uid = uid(),
        .context = make_block_context(scenario.uid(), stage.uid(), block.uid()),
    };
    rrow[fcol] = stage_conversion_rate;
    // Stepwise-failure demand: the served load is Σ tranche columns.
    if (const auto segs = demand.load_segment_cols(scenario, stage, buid);
        !segs.empty())
    {
      for (const auto& scol : segs) {
        rrow[scol] = -1;
      }
    } else {
      rrow[lcol] = -1;
    }

    rrows[buid] = lp.add_row(std::move(rrow.less_equal(0)));

    if (stage_capacity && sc.options().lp_reduction()) {
      // ``lp_reduction``: the single-variable ``flow ≤ capacity`` row is
      // a column bound in disguise — tighten the waterway column's upper
      // bound instead, as TurbineLP does (same feasible set and optimum;
      // the shadow price moves to the column reduced cost, so no
      // ``capacity_dual`` output).  ``min`` keeps a tighter fmax or a
      // turbine's / second pump's capacity on the same waterway.
      auto& fc = lp.col_at(fcol);
      fc.uppb = std::min(fc.uppb, *stage_capacity);
    } else if (stage_capacity) {
      auto crow =
          SparseRow {
              .class_name = Element::class_name.full_name(),
              .constraint_name = CapacityName,
              .variable_uid = uid(),
              .context =
                  make_block_context(scenario.uid(), stage.uid(), block.uid()),
          }
              .less_equal(*stage_capacity);
      crow[fcol] = 1;

      crows[buid] = lp.add_row(std::move(crow));
    }
  }

  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  conversion_rows[st_key] = std::move(rrows);
  capacity_rows[st_key] = std::move(crows);

  return true;
}

/**
 * @brief Adds pump dual variables to the output context
 *
 * @param out Output context to write results to
 * @return true if successful, false on error
 *
 * Outputs the dual variables associated with the pump's conversion
 * rate constraints for sensitivity analysis.
 */
bool PumpLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();

  out.add_row_dual(cname, ConversionName, id(), conversion_rows);
  out.add_row_dual(cname, CapacityName, id(), capacity_rows);

  return true;
}

}  // namespace gtopt
