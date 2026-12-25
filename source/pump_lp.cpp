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
#include <array>
#include <tuple>
#include <variant>

#include <gtopt/coupler_fail_closed.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lossless_mode.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/pump_lp.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/turbine_lp.hpp>

namespace gtopt
{
PumpLP::PumpLP(const Pump& ppump, InputContext& ic)
    : ObjectLP<Pump>(ppump, ic, Element::class_name)
    , pump_factor(ic, Element::class_name, id(), std::move(pump().pump_factor))
    , efficiency(ic, Element::class_name, id(), std::move(pump().efficiency))
    , capacity(ic, Element::class_name, id(), std::move(pump().capacity))
{
}

const PumpLP::Twin& PumpLP::twin(const SystemContext& sc)
{
  if (m_twin_) {
    return *m_twin_;
  }
  auto& out = m_twin_.emplace();

  const auto& ww = sc.element<WaterwayLP>(waterway_sid());
  if (!ww.has_junction_b()) {
    return out;
  }
  const auto from = sc.element<JunctionLP>(ww.junction_a_sid()).uid();
  const auto to = sc.element<JunctionLP>(ww.junction_b_sid()).uid();

  // The first turbine of the arc: units of one arc work on one head.
  std::size_t units = 0;
  const TurbineLP* found = nullptr;
  const WaterwayLP* found_ww = nullptr;
  for (const auto& t : sc.elements<TurbineLP>()) {
    const WaterwayLP* tw = nullptr;
    Uid ta {unknown_uid};
    Uid tb {unknown_uid};
    if (t.uses_flow()) {
      continue;
    }
    if (t.uses_junctions()) {
      if (!t.has_junction_b()) {
        continue;
      }
      ta = sc.element<JunctionLP>(t.junction_a_sid()).uid();
      tb = sc.element<JunctionLP>(t.junction_b_sid()).uid();
    } else if (t.turbine().waterway.has_value()) {
      tw = &sc.element<WaterwayLP>(t.waterway_sid());
      if (!tw->has_junction_b()) {
        continue;
      }
      ta = sc.element<JunctionLP>(tw->junction_a_sid()).uid();
      tb = sc.element<JunctionLP>(tw->junction_b_sid()).uid();
    } else {
      continue;
    }
    if (ta != to || tb != from) {
      continue;
    }
    ++units;
    if (found == nullptr) {
      found = &t;
      found_ww = tw;
    }
  }
  if (found == nullptr) {
    return out;
  }
  out.turbine = found->uid();

  // One signed flow needs a plain pair on one bus: no spill through the
  // turbine, no travel time, one unit each way, and no floor rule that
  // rewrites the column bound of an arc between iterations.
  const auto& dem = sc.element<DemandLP>(demand_sid());
  const auto& gen = sc.element<GeneratorLP>(found->generator_sid());
  const auto pumps_here = std::ranges::count_if(
      sc.elements<PumpLP>(),
      [&](const PumpLP& p)
      {
        return sc.element<WaterwayLP>(p.waterway_sid()).uid() == ww.uid()
            || sc.element<DemandLP>(p.demand_sid()).uid() == dem.uid();
      });
  const auto turbines_on_generator = std::ranges::count_if(
      sc.elements<TurbineLP>(),
      [&](const TurbineLP& t)
      {
        return sc.element<GeneratorLP>(t.generator_sid()).uid() == gen.uid();
      });
  const auto delayed = [](const auto& e)
  { return e.travel_time.value_or(0.0) > 0.0; };
  const auto ruled = [](const WaterwayLP* w)
  { return w != nullptr && w->waterway().fmin_rule.has_value(); };
  out.signed_flow = units == 1 && pumps_here == 1 && turbines_on_generator == 1
      && !found->drain() && !delayed(found->turbine())
      && !delayed(ww.waterway())
      && (found_ww == nullptr || !delayed(found_ww->waterway())) && !ruled(&ww)
      && !ruled(found_ww) && same_bus(sc, gen, dem);
  return out;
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
 *   pump_factor × flow - load = 0
 *
 * A load with a floor, or with a credit for the energy it takes, keeps
 * `<= 0`: it may consume without pumping.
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
  if (sc.options().lossless()) {
    // Known from the first cell on: ReservoirProductionFactorLP asks for it.
    std::ignore = twin(sc);
  }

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
  auto stage_conversion_rate = stage_pump_factor / stage_efficiency;

  // Lossless mode: pumping costs the power the twin turbine gives back (a
  // pump + turbine cycle then burns nothing), or the 100 % efficient
  // consumption without a twin.
  const TurbineLP* twin_turbine = nullptr;
  bool signed_flow = false;
  if (sc.options().lossless()) {
    stage_conversion_rate = stage_pump_factor;
    if (const auto& tw = twin(sc); tw.turbine.has_value()) {
      const auto& turbine = sc.element<TurbineLP>(TurbineLPSId {*tw.turbine});
      const auto rate = turbine.stage_conversion_rate(stage.uid());
      if (turbine.is_active(stage) && rate > 0.0) {
        twin_turbine = &turbine;
        stage_conversion_rate = rate;
        signed_flow = tw.signed_flow;
      }
    }
  }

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
    const bool stepwise =
        !demand.load_segment_cols(scenario, stage, buid).empty();

    if (signed_flow && !stepwise
        && fold_into_turbine(
            sc,
            scenario,
            stage,
            lp,
            *twin_turbine,
            buid,
            {
                .flow = fcol,
                .load = lcol,
                .rate = stage_conversion_rate,
                .capacity = stage_capacity.value_or(LinearProblem::DblMax),
            }))
    {
      continue;
    }

    // Conversion constraint: load = (pump_factor / efficiency) × flow.
    // An inequality would let the load take power without pumping, a free
    // sink at a negative price.  It is kept only where the load may have
    // to, or is paid to, consume on its own: a floor, a served-energy
    // credit (cost < 0), or a stepwise failure curve.
    const auto& load = lp.col_at(lcol);
    const bool exact = !stepwise && load.lowb <= 0.0 && load.cost >= 0.0;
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

    rrows[buid] =
        lp.add_row(std::move(exact ? rrow.equal(0) : rrow.less_equal(0)));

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

bool PumpLP::fold_into_turbine(const SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp,
                               const TurbineLP& turbine,
                               BlockUid buid,
                               const PumpSide& side) const
{
  const auto& generator = sc.element<GeneratorLP>(turbine.generator_sid());
  const auto& demand = sc.element<DemandLP>(demand_sid());
  const auto gcol = generator.lookup_generation_col(scenario, stage, buid);
  std::optional<ColIndex> tcol;
  if (turbine.uses_junctions()) {
    const auto& cols = turbine.flow_cols_at(scenario, stage);
    if (const auto it = cols.find(buid); it != cols.end()) {
      tcol = it->second;
    }
  } else {
    tcol = sc.element<WaterwayLP>(turbine.waterway_sid())
               .lookup_flow_col(scenario, stage, buid);
  }
  if (!gcol || !tcol) {
    return false;
  }
  auto& pump_flow = lp.col_at(side.flow);
  auto& load = lp.col_at(side.load);
  auto& flow = lp.col_at(*tcol);
  auto& gen = lp.col_at(*gcol);
  // An arc that may run backwards on its own is no plain direction.
  if (pump_flow.lowb < 0.0 || flow.lowb < 0.0) {
    return false;
  }
  static constexpr double unrated = 1e20;
  const double rate = side.rate;
  auto [low, upp] = signed_flow_bounds(
      std::max(flow.lowb, gen.lowb / rate),
      std::min(flow.uppb, gen.uppb / rate),
      std::max(pump_flow.lowb, load.lowb / rate),
      std::min({pump_flow.uppb, side.capacity, load.uppb / rate}));
  const bool no_low = low <= -unrated;
  const bool no_upp = upp >= unrated;
  const double pos = flow.cost + (rate * gen.cost);
  // A credit for the energy the pump takes would pay for a loop: none.
  const double neg = std::max({
      pump_flow.cost + (rate * load.cost),
      0.0,
      -pos,
  });

  flow.lowb = no_low ? -lp.infinity() : low;
  flow.uppb = no_upp ? lp.infinity() : upp;
  flow.cost = 0.0;
  // The generation follows the flow; its own rating stays.
  gen.lowb = no_low ? -lp.infinity() : std::min(low * rate, 0.0);
  gen.cost = 0.0;
  for (auto* col : {&pump_flow, &load}) {
    col->lowb = 0.0;
    col->uppb = 0.0;
    col->cost = 0.0;
  }

  const auto ctx = make_block_context(scenario.uid(), stage.uid(), buid);
  const SignedFlowLabels labels {
      .class_name = Element::class_name.full_name(),
      .uid = uid(),
      .context = ctx,
  };
  add_signed_flow_cost(lp, *tcol, pos, neg, labels);
  const SignedFlowPair power {
      .flow = *gcol,
      .closed = side.load,
      .labels = labels,
  };
  lp.add_signed_flow(power);
  lp.add_signed_flow({
      .flow = *tcol,
      .closed = side.flow,
      .labels =
          {
              .class_name = WaterwayLP::Element::class_name.full_name(),
              .uid = sc.element<WaterwayLP>(waterway_sid()).uid(),
              .context = ctx,
          },
  });
  add_signed_flow_headroom(sc, scenario, stage, lp, generator, demand, power);

  // No water lost on the two arcs of the pair: the credit at the receiving
  // junction of one direction is the debit of the other.
  const auto clear_loss = [&](const WaterwayLP& ww, ColIndex col)
  {
    if (!ww.has_junction_b()) {
      return;
    }
    const auto* rows = sc.element<JunctionLP>(ww.junction_b_sid())
                           .find_balance_rows(scenario, stage);
    if (rows == nullptr) {
      return;
    }
    if (const auto it = rows->find(buid); it != rows->end()) {
      lp.set_coeff(it->second, col, 1.0);
    }
  };
  clear_loss(sc.element<WaterwayLP>(waterway_sid()), side.flow);
  if (!turbine.uses_junctions()) {
    clear_loss(sc.element<WaterwayLP>(turbine.waterway_sid()), *tcol);
  }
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
