/**
 * @file      turbine_lp.cpp
 * @brief     Implementation of TurbineLP class
 * @date      Thu Jul 31 02:05:38 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module implements the TurbineLP class which provides the linear
 * programming representation of hydroelectric turbines, including their
 * constraints and relationships with other system components.
 */

#include <algorithm>
#include <format>
#include <stdexcept>
#include <tuple>

#include <gtopt/coupler_fail_closed.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/turbine_lp.hpp>
#include <gtopt/water_travel.hpp>

namespace gtopt
{
TurbineLP::TurbineLP(const Turbine& pturbine, InputContext& ic)
    : ObjectLP<Turbine>(pturbine, ic, Element::class_name)
    , production_factor(
          ic, Element::class_name, id(), std::move(turbine().production_factor))
    , efficiency(ic, Element::class_name, id(), std::move(turbine().efficiency))
    , capacity(ic, Element::class_name, id(), std::move(turbine().capacity))
{
  // Guard rail: an invalid travel-time setting must never be silently
  // read as "no delay" (validate_planning reports the same message).
  if (const auto err = water_travel_error(turbine()); !err.empty()) {
    throw std::invalid_argument(err);
  }
}

WaterTravelMode TurbineLP::travel_mode(const SystemContext& sc,
                                       const StageLP& stage) const
{
  return resolve_water_travel_mode(sc,
                                   stage,
                                   turbine().water_travel(),
                                   uses_junctions() && has_junction_b());
}

bool TurbineLP::outlet_active(const SystemContext& sc,
                              const StageLP& stage) const
{
  return is_active(stage)
      && sc.element<JunctionLP>(junction_a_sid()).is_active(stage)
      && sc.element<JunctionLP>(junction_b_sid()).is_active(stage);
}

/**
 * @brief Adds turbine constraints to the linear problem
 *
 * @param sc System context containing component relationships
 * @param scenario Current scenario being processed
 * @param stage Current stage being processed
 * @param lp Linear problem to add constraints to
 * @return true if successful, false on error
 *
 * Adds constraints that enforce the relationship between water flow through
 * the turbine and electrical power generation based on the conversion rate.
 */
bool TurbineLP::add_to_lp(SystemContext& sc,
                          const ScenarioLP& scenario,
                          const StageLP& stage,
                          LinearProblem& lp)
{
  static constexpr auto ampl_name = Element::class_name.snake_case();

  const auto& generator = sc.element<GeneratorLP>(generator_sid());

  // Fail-closed coupler (R2): the generator's power exists only through
  // this turbine.  When the turbine cannot write its conversion row
  // (turbine inactive, inactive junction, missing flow / waterway column)
  // the generation column is closed instead of being left free.
  const auto close_generation = [&]
  {
    close_producing_cols(lp, generator.lookup_generation_cols(scenario, stage));
  };

  if (!is_active(stage)) {
    close_generation();
    return true;
  }

  const auto stage_production_factor =
      production_factor.at(stage.uid()).value_or(1.0);
  const auto stage_efficiency = efficiency.at(stage.uid()).value_or(1.0);
  const auto stage_conversion_rate = stage_efficiency * stage_production_factor;

  const auto stage_capacity = capacity.at(stage.uid());

  auto&& blocks = stage.blocks();

  BIndexHolder<RowIndex> rrows;
  BIndexHolder<BoundFold> folds;
  BIndexHolder<RowIndex> crows;
  map_reserve(rrows, blocks.size());
  map_reserve(crows, blocks.size());

  if (uses_flow()) {
    // ── Flow-connected turbine ─────────────────────────────────────
    // Use the FlowLP's column variable directly.  The flow column has
    // lowb == uppb == discharge[block], so the constraint:
    //   gen_power <= efficiency × production_factor × flow_col
    // automatically adapts when FlowLP::update_aperture changes
    // the flow column bounds — no separate aperture update needed.
    const auto& flow_lp = sc.element<FlowLP>(flow_sid());

    for (auto&& block : blocks) {
      const auto buid = block.uid();
      // Optional lookups so the zero-bound P1 skip in generator_lp /
      // flow_lp doesn't trip a `flat_map::at` here.  When either the
      // generation column or the flow column is missing for this
      // block, the conversion row would have no LP unknown to bind —
      // skip the row entirely (no constraint required when the
      // producer dropped its variable).
      const auto gcol_opt =
          generator.lookup_generation_col(scenario, stage, buid);
      const auto dcol_opt = flow_lp.lookup_flow_col(scenario, stage, buid);
      if (!gcol_opt) {
        continue;
      }
      if (!dcol_opt) {
        // `lp_reduction`: the flow is the constant d, not a column, and
        // the conversion row is `gen ≤ rate · d`.
        if (const auto d =
                flow_lp.lookup_folded_discharge(scenario, stage, buid))
        {
          const double available = stage_conversion_rate * *d;
          if (const auto fold = generator.fold_upper_bound(
                  sc, scenario, stage, buid, available, lp))
          {
            folds[buid] = *fold;
          } else {
            auto row = SparseRow {
                .class_name = Element::class_name.full_name(),
                .constraint_name = ConversionName,
                .variable_uid = uid(),
                .context =
                    make_block_context(scenario.uid(), stage.uid(), buid),
            };
            row[*gcol_opt] = 1.0;
            rrows[buid] = lp.add_row(std::move(row.less_equal(available)));
          }
          continue;
        }
        // No flow column (flow inactive or without data): no water.
        close_producing_col(lp, *gcol_opt);
        continue;
      }
      const auto gcol = *gcol_opt;
      const auto dcol = *dcol_opt;

      auto rrow = SparseRow {
          .class_name = Element::class_name.full_name(),
          .constraint_name = ConversionName,
          .variable_uid = uid(),
          .context =
              make_block_context(scenario.uid(), stage.uid(), block.uid()),
      };
      rrow[gcol] = 1.0;
      rrow[dcol] = -stage_conversion_rate;

      rrows[buid] = lp.add_row(std::move(rrow.less_equal(0)));
    }
  } else if (uses_junctions()) {
    // ── Built-in waterway turbine ──────────────────────────────────
    // The turbine owns its flow arc: a per-block flow column debits
    // `junction_a`, optionally credits `junction_b` (drains out of the
    // system when unset, for terminal run-to-sea plants), and is
    // converted to power at the linked generator.  This subsumes the
    // separate penstock Waterway + the conversion row into one element.
    const auto& junction_a = sc.element<JunctionLP>(junction_a_sid());
    if (!junction_a.is_active(stage)) {
      close_generation();
      return true;
    }
    const auto& balance_rows_a = junction_a.balance_rows_at(scenario, stage);

    // `junction_b` is optional: present ⇒ credit the downstream balance;
    // absent ⇒ drain (the turbined flow leaves the modelled system).
    const BIndexHolder<RowIndex>* balance_rows_b = nullptr;
    if (has_junction_b()) {
      const auto& junction_b = sc.element<JunctionLP>(junction_b_sid());
      if (!junction_b.is_active(stage)) {
        close_generation();
        return true;
      }
      balance_rows_b = &junction_b.balance_rows_at(scenario, stage);
    }

    BIndexHolder<ColIndex> fcols;
    map_reserve(fcols, blocks.size());

    // Water travel time of the outlet: the arrival (not the release)
    // credits `junction_b` (WaterTravelRoute, after the block loop).
    const auto routing = balance_rows_b != nullptr ? travel_mode(sc, stage)
                                                   : WaterTravelMode::none;
    const auto use_drain = drain();
    const bool generator_active = generator.is_active(stage);
    for (auto&& block : blocks) {
      const auto buid = block.uid();
      // Tolerate the zero-pmax P1 skip in generator_lp: no generation
      // column means gen = 0.  A non-drain turbine (`gen = rate * flow`)
      // then passes no water, so the whole flow arc + conversion row for
      // this block is dropped.  A drain turbine (`gen <= rate * flow`)
      // may still pass water with gen = 0, exactly as in the un-reduced
      // LP: keep its flow column, without the (vacuous) conversion row.
      // An INACTIVE generator keeps the old behaviour (no water through
      // the turbine) in both modes.
      const auto gcol_opt =
          generator.lookup_generation_col(scenario, stage, buid);
      if (!gcol_opt && !(use_drain && generator_active)) {
        continue;
      }

      // Turbine-owned flow variable.  Turbines have no expansion model
      // (plain ObjectLP, no CapacityBase), so the fixed per-stage capacity
      // is imposed directly as the column upper bound rather than a separate
      // single-variable CapacityName row.  This keeps turbine_flow in only
      // the conversion + junction-balance equalities so presolve can
      // substitute it out; the capacity shadow price becomes the column
      // reduced cost instead of a row dual.
      const auto fc = lp.add_col({
          .lowb = 0.0,
          .uppb = stage_capacity ? *stage_capacity : LinearProblem::DblMax,
          .cost = 0.0,
          .class_name = Element::class_name.full_name(),
          .variable_name = FlowName,
          .variable_uid = uid(),
          .context =
              make_block_context(scenario.uid(), stage.uid(), block.uid()),
      });
      fcols[buid] = fc;

      // hydraulic balance: debit junction_a, credit junction_b (if any)
      lp.row_at(balance_rows_a.at(buid))[fc] = -1.0;
      if (balance_rows_b != nullptr && routing == WaterTravelMode::none) {
        lp.row_at(balance_rows_b->at(buid))[fc] = 1.0;
      }

      if (!gcol_opt) {
        continue;  // drain turbine, gen = 0: `0 <= rate * flow` holds
      }
      const auto gcol = *gcol_opt;

      // conversion: gen_power == conversion_rate × flow (≤ when draining)
      auto rrow = SparseRow {
          .class_name = Element::class_name.full_name(),
          .constraint_name = ConversionName,
          .variable_uid = uid(),
          .context =
              make_block_context(scenario.uid(), stage.uid(), block.uid()),
      };
      rrow[fc] = -stage_conversion_rate;
      rrow[gcol] = 1.0;
      rrows[buid] =
          lp.add_row(std::move(use_drain ? rrow.less_equal(0) : rrow.equal(0)));
    }

    if (routing != WaterTravelMode::none) {
      WaterTravelRoute::SourceCols sources;
      map_reserve(sources, fcols.size());
      for (const auto& [buid, col] : fcols) {
        sources[buid] = {col};
      }
      m_route_.add_to_lp(
          sc,
          scenario,
          stage,
          lp,
          {
              .class_name = Element::class_name,
              .uid = uid(),
              .names = &water_travel_names,
              .buffer_classes = &turbine_buffer_classes,
              .mode = routing,
              .travel_time = turbine().travel_time.value_or(0.0),
              .buffers = turbine().travel_buffers.value_or(1),
              .initial_transit_flow = turbine().initial_transit_flow,
          },
          sources,
          *balance_rows_b,
          1.0,
          [this, &sc](const StageLP& s) { return outlet_active(sc, s); });
    }

    const auto st_key = std::tuple {scenario.uid(), stage.uid()};
    if (!fcols.empty()) {
      flow_cols[st_key] = std::move(fcols);
      sc.add_ampl_variable(
          ampl_name, uid(), FlowName, scenario, stage, flow_cols.at(st_key));
    }
  } else if (turbine().waterway.has_value()) {
    // ── Waterway-connected turbine (traditional) ───────────────────
    const auto& waterway = sc.element<WaterwayLP>(waterway_sid());

    const auto use_drain = drain();
    const bool reduce_capacity_row = sc.options().lp_reduction();
    for (auto&& block : blocks) {
      const auto buid = block.uid();
      // Same rationale as the flow-connected branch: tolerate
      // zero-bound P1 skips in waterway_lp / generator_lp.
      const auto fcol_opt = waterway.lookup_flow_col(scenario, stage, buid);
      const auto gcol_opt =
          generator.lookup_generation_col(scenario, stage, buid);
      if (!gcol_opt) {
        // Generator elided (zero pmax, P1 skip): the conversion row
        // `gen = rate * flow` with gen = 0 used to force the turbine flow
        // to zero.  Keep that implication: without it the waterway turns
        // into a free spillway and the solver may route water through an
        // offline turbine (a tie that HiGHS 1.16 breaks that way).  A
        // drain turbine (`gen <= rate * flow`) may still pass water.
        //
        // A positive waterway `fmin` is never silently dropped: with
        // gen = 0 the row `gen = rate * flow` makes it infeasible in the
        // un-reduced LP, so the reduced LP rejects it at build time with
        // the turbine, waterway and block named.
        if (fcol_opt && !use_drain && stage_conversion_rate > 0.0) {
          auto& fc = lp.col_at(*fcol_opt);
          if (fc.lowb > 0.0) {
            fail_lp(*this,
                    scenario,
                    stage,
                    {
                        .field = "waterway.fmin",
                        .value = std::format("{}", fc.lowb),
                        .expected = "0 when the generator has no capacity",
                        .detail = std::format(
                            "waterway '{}' requires a minimum flow, but "
                            "generator '{}' has zero capacity in this block "
                            "and a non-drain turbine converts all of its "
                            "flow (gen = rate * flow); set drain = true or "
                            "lower fmin",
                            std::get<1>(waterway.id()),
                            std::get<1>(generator.id())),
                        .block = buid.value(),
                    });
          }
          fc.uppb = std::min(fc.uppb, 0.0);
          fc.lowb = 0.0;
        }
        continue;
      }
      if (!fcol_opt) {
        // Waterway elided (fmin = fmax = 0) or inactive: no water.
        close_producing_col(lp, *gcol_opt);
        continue;
      }
      const auto fcol = *fcol_opt;
      const auto gcol = *gcol_opt;

      auto rrow = SparseRow {
          .class_name = Element::class_name.full_name(),
          .constraint_name = ConversionName,
          .variable_uid = uid(),
          .context =
              make_block_context(scenario.uid(), stage.uid(), block.uid()),
      };
      rrow[fcol] = -stage_conversion_rate;
      rrow[gcol] = 1.0;

      rrows[buid] =
          lp.add_row(std::move(use_drain ? rrow.less_equal(0) : rrow.equal(0)));

      if (stage_capacity && reduce_capacity_row) {
        // ``lp_reduction``: the single-variable ``flow ≤ capacity`` row is
        // a column bound in disguise — tighten the waterway column's upper
        // bound instead (same feasible set and optimum; the capacity
        // shadow price moves to the column reduced cost, so no
        // ``capacity_dual`` output).  ``min`` keeps a tighter fmax or a
        // second turbine's capacity on the same waterway.
        auto& fc = lp.col_at(fcol);
        fc.uppb = std::min(fc.uppb, *stage_capacity);
      } else if (stage_capacity) {
        auto crow =
            SparseRow {
                .class_name = Element::class_name.full_name(),
                .constraint_name = CapacityName,
                .variable_uid = uid(),
                .context = make_block_context(
                    scenario.uid(), stage.uid(), block.uid()),
            }
                .less_equal(*stage_capacity);
        crow[fcol] = 1;

        crows[buid] = lp.add_row(std::move(crow));
      }
    }
  } else {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = "waterway/flow/junction_a",
                .value = "unset",
                .expected = "one of waterway, flow or junction_a",
                .detail = "a turbine needs a water source",
            });
  }

  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  conversion_rows[st_key] = std::move(rrows);
  if (!folds.empty()) {
    conversion_folds_[st_key] = std::move(folds);
  }
  capacity_rows[st_key] = std::move(crows);

  // Hydropeaking ramp / daily band of the turbined flow (`flow_ramp`):
  // the turbine's own flow (built-in waterway) or its Waterway's flow.
  // A flow-connected turbine follows a fixed inflow: nothing to ramp.
  if (const auto& ramp = turbine().flow_ramp; ramp && !uses_flow()) {
    const auto* prev = FlowRampRows::linked_prev_stage(sc, stage);
    const auto ramp_cols = [&](const StageLP& s) -> const auto&
    {
      return uses_junctions()
          ? flow_cols_at(scenario, s)
          : sc.element<WaterwayLP>(waterway_sid()).flow_cols_at(scenario, s);
    };
    std::ignore =
        m_flow_ramp_.add_to_lp(sc,
                               scenario,
                               stage,
                               lp,
                               *ramp,
                               {
                                   .class_name = Element::class_name,
                                   .uid = uid(),
                                   .energy_factor = stage_conversion_rate,
                               },
                               ramp_cols(stage),
                               prev != nullptr ? &ramp_cols(*prev) : nullptr);
  }

  // Register the turbine's "generation" attribute under the turbine's own
  // uid + ampl_name, pointing at the associated generator's per-block
  // generation column map.  Safe: the generator's generation_cols map is
  // owned by the GeneratorLP instance and persists for the full solve.
  // `lookup_generation_cols` returns an empty map (not a throw) when
  // every block of (scenario, stage) was skipped by the P1 zero-pmax
  // optimization — registering an empty ampl variable would no-op,
  // so the `!empty()` guard skips the call entirely.
  const auto& gen_cols = generator.lookup_generation_cols(scenario, stage);
  if (!gen_cols.empty()) {
    sc.add_ampl_variable(ampl_name,
                         uid(),
                         GeneratorLP::GenerationName,
                         scenario,
                         stage,
                         gen_cols);
  }

  return true;
}

/**
 * @brief Adds turbine dual variables to the output context
 *
 * @param out Output context to write results to
 * @return true if successful, false on error
 *
 * Outputs the dual variables associated with the turbine's conversion
 * rate constraints for sensitivity analysis.
 */
bool TurbineLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();

  if (conversion_folds_.empty() || !out.has_col_costs() || !out.has_row_duals())
  {
    out.add_row_dual(cname, ConversionName, id(), conversion_rows);
  } else {
    // `lp_reduction`: some rows are bounds of the generation column.
    STBIndexHolder<double> duals;
    for (const auto& [st_key, rows] : conversion_rows) {
      auto& values = duals[st_key];
      for (const auto& [buid, row] : rows) {
        values[buid] = out.dual(row);
      }
    }
    for (const auto& [st_key, folds] : conversion_folds_) {
      auto& values = duals[st_key];
      for (const auto& [buid, fold] : folds) {
        values[buid] = fold.row_dual(out.primal(fold.col), out.cost(fold.col));
      }
    }
    out.add_row_dual_values(cname, ConversionName, id(), duals);
  }
  out.add_row_dual(cname, CapacityName, id(), capacity_rows);

  // Built-in waterway mode: emit the turbine-owned flow solution (empty
  // for waterway/flow-connected turbines, which own no flow column).
  out.add_col_sol(cname, FlowName, id(), flow_cols);
  // Outlet travel time (empty unless a travel time is active).
  m_route_.add_to_output(out, cname, id(), water_travel_names);
  // Flow ramp / daily band (empty unless `flow_ramp` is set).
  m_flow_ramp_.add_to_output(out, cname, id());

  return true;
}

}  // namespace gtopt
