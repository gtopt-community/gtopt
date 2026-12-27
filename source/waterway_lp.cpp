/**
 * @file      waterway_lp.cpp
 * @brief     Implementation of waterway LP formulation
 * @date      Wed Jul 30 12:02:36 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module implements WaterwayLP construction and add_to_lp, which
 * builds LP flow variables and constraints between hydro junctions.
 */

#include <algorithm>
#include <format>
#include <stdexcept>
#include <tuple>
#include <vector>

#include <gtopt/active_ref.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/flow_lp.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/spill_om_cost.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/warn_once.hpp>
#include <gtopt/water_travel.hpp>
#include <gtopt/waterway_lp.hpp>

namespace gtopt
{

WaterwayLP::WaterwayLP(const Waterway& pwaterway, const InputContext& ic)
    : ObjectLP<Waterway>(pwaterway, ic, Element::class_name)
    , fmin(ic, Element::class_name, id(), std::move(waterway().fmin))
    , fmin_fcost(
          ic, Element::class_name, id(), std::move(waterway().fmin_fcost))
    , fmax(ic, Element::class_name, id(), std::move(waterway().fmax))
    , capacity(ic, Element::class_name, id(), std::move(waterway().capacity))
    , lossfactor(
          ic, Element::class_name, id(), std::move(waterway().lossfactor))
    , fcost(ic, Element::class_name, id(), std::move(waterway().fcost))
{
  // Guard rail: an invalid travel-time setting must never be silently
  // read as "no delay" (validate_planning reports the same message).
  if (const auto err = water_travel_error(waterway()); !err.empty()) {
    throw std::invalid_argument(err);
  }
}

WaterTravelMode WaterwayLP::travel_mode(const SystemContext& sc,
                                        const StageLP& stage) const
{
  return resolve_water_travel_mode(
      sc, stage, waterway().water_travel(), has_junction_b());
}

bool WaterwayLP::is_built(const SystemContext& sc, const StageLP& stage) const
{
  if (!is_active(stage)
      || !sc.element<JunctionLP>(junction_a_sid()).is_active(stage))
  {
    return false;
  }
  return !has_junction_b()
      || sc.element<JunctionLP>(junction_b_sid()).is_active(stage);
}

bool WaterwayLP::add_to_lp(SystemContext& sc,
                           const ScenarioLP& scenario,
                           const StageLP& stage,
                           LinearProblem& lp)
{
  static constexpr auto ampl_name = Element::class_name.snake_case();

  if (!is_active(stage)) {
    return true;
  }

  // ``junction_b`` is OPTIONAL: when unset the waterway is an outflow,
  // draining its carried flow out of the system at ``junction_a`` (no
  // downstream credit, no synthetic ocean / sink junction needed).
  // Mirrors ``Turbine.junction_b``'s built-in waterway drain mode.
  const auto& junction_a = sc.element<JunctionLP>(junction_a_sid());
  if (!junction_a.is_active(stage)) {
    warn_ref_once(Element::class_name.full_name(),
                  uid(),
                  "waterway (junction_a out of service)",
                  junction_a.uid());
    return true;
  }
  const auto& balance_rows_a = junction_a.balance_rows_at(scenario, stage);

  const BIndexHolder<RowIndex>* balance_rows_b = nullptr;
  if (has_junction_b()) {
    // Resolved element index, not the raw SingleId: `1` and `"j1"` name
    // the same junction (a raw compare missed the self-loop).
    if (sc.element_index(junction_a_sid())
        == sc.element_index(junction_b_sid()))
    {
      return true;
    }
    const auto& junction_b = sc.element<JunctionLP>(junction_b_sid());
    if (!junction_b.is_active(stage)) {
      warn_ref_once(Element::class_name.full_name(),
                    uid(),
                    "waterway (junction_b out of service)",
                    junction_b.uid());
      return true;
    }
    balance_rows_b = &junction_b.balance_rows_at(scenario, stage);
  }

  const auto stage_capacity =
      capacity.at(stage.uid()).value_or(LinearProblem::DblMax);
  // Water lost on the way is hydrology: no price makes it an energy sink,
  // so the lossless mode keeps it (PumpLP clears it on the two arcs of a
  // pump + turbine pair, where it would close a loop).
  const auto stage_lossfactor = sc.options().lossless()
      ? std::max(lossfactor.at(stage.uid()).value_or(0.0), 0.0)
      : sc.stage_lossfactor(stage, lossfactor);
  // A spill arc (`_ver` / `Vert_` / type "spill") leaving a reservoir's
  // junction carries that reservoir's spill: add the spill O&M cost
  // (spill_om_cost.hpp) on top of `fcost`.  0 = option off (unchanged).
  const auto& spill_om = junction_a.spill_om();
  const double spill_om_cost =
      spill_om.has_value() && is_spill_waterway(waterway())
      ? spill_om_flow_cost(*spill_om, sc.options().spill_om_cost())
      : 0.0;
  auto stage_fcost = fcost.optval(stage.uid());
  if (spill_om_cost != 0.0) {
    stage_fcost = stage_fcost.value_or(0.0) + spill_om_cost;
  }

  const auto& blocks = stage.blocks();

  // Water travel time: when active, the downstream credit goes through
  // per-block `arrival` columns built after the block loop (lag or
  // buffer routing) instead of crediting the release directly.
  const auto routing = balance_rows_b != nullptr ? travel_mode(sc, stage)
                                                 : WaterTravelMode::none;
  const bool direct_credit = routing == WaterTravelMode::none;
  // With travel time, `fmin_rule` (and the plain fmin) bound the RELEASE
  // column `flow` at junction_a (the outflow at the source); only the
  // lagged `arrival` columns enter junction_b's balance.  The ecological
  // / irrigation floor is a release obligation at the intake, so the
  // rule's rows and bounds stay on `flow` (fcols) in both modes.

  // Inflow-driven `fmin_rule`: the floor is evaluated from THIS
  // scenario's same-stage inflow (build time); SDDP apertures / sampled
  // realizations re-evaluate it from their own inflow
  // (`update_inflow_rule`).
  const auto& opt_rule = waterway().fmin_rule;
  std::optional<BIndexHolder<double>> rule_fmin;
  if (opt_rule.has_value()) {
    if (!m_fmin_rule_src_.has_value()) {
      m_fmin_rule_src_.emplace(
          sc, *opt_rule, std::format("Waterway {}", uid()));
    }
    rule_fmin = m_fmin_rule_src_->values_from_schedule(sc, scenario, stage);
  }
  BIndexHolder<double> rule_fmax;
  // The block's own fmin, kept only when the rule can fall back to or
  // combine with it (`months` filter, `combine = max`).
  const bool rule_keeps_own = opt_rule.has_value()
      && (opt_rule->combine != RuleCombine::replace
          || rule_has_months(*opt_rule));
  BIndexHolder<double> rule_own_fmin;
  const auto rule_combine =
      opt_rule.has_value() ? opt_rule->combine : RuleCombine::replace;

  BIndexHolder<ColIndex> fcols;
  map_reserve(fcols, blocks.size());
  BIndexHolder<ColIndex> ucols;
  BIndexHolder<RowIndex> srows;

  for (auto&& block : blocks) {
    const auto buid = block.uid();

    auto [block_fmax, block_fmin] =
        sc.block_maxmin_at(stage, block, fmax, fmin, stage_capacity);
    if (rule_fmin.has_value()) {
      // The rule REPLACES `fmin` (`combine = max`: raises it), capped at
      // the block's fmax / capacity.  No value (rule inactive in the
      // stage's month): the own `fmin` stays.
      if (rule_keeps_own) {
        rule_own_fmin[buid] = block_fmin;
      }
      if (const auto it = rule_fmin->find(buid); it != rule_fmin->end()) {
        block_fmin =
            std::min(combine_rule_floor(rule_combine, it->second, block_fmin),
                     block_fmax);
      }
      rule_fmax[buid] = block_fmax;
    }

    // Soft-`fmin`: when `fmin_fcost` is set (> 0) and there is a real floor
    // (`block_fmin > 0`), relax the hard flow lower bound to 0 and enforce
    // the floor via an `unserved` slack + `fmin_soft` row (added below).
    // Under an inflow rule the floor of another aperture may be > 0 even
    // when this scenario's is 0, so the soft structure is always built.
    const auto block_fmin_fcost = fmin_fcost.optval(stage.uid(), buid);
    const bool soft_fmin = (block_fmin > 0.0 || rule_fmin.has_value())
        && block_fmin_fcost.value_or(0.0) > 0.0;

    // `lp_reduction`: when both bounds are zero the flow variable is
    // fixed at zero — the LP column and the two `brow[...] = ...`
    // coefficient writes contribute nothing.  Skip the whole block
    // (saves 1 col per closed-flow block; balance rows are unchanged).
    // Off (the default) the [0, 0] column stays, like every other
    // element's: consumers and outputs see the same cells either way.
    if (sc.options().lp_reduction() && !rule_fmin.has_value()
        && block_fmax == 0.0 && block_fmin == 0.0) [[unlikely]]
    {
      add_zero_cell(zero_cells_, scenario, stage, buid);
      continue;
    }

    const auto balance_row_a = balance_rows_a.at(buid);

    auto& brow_a = lp.row_at(balance_row_a);

    //  adding flow variable

    const auto fc = lp.add_col({
        .lowb = soft_fmin ? 0.0 : block_fmin,
        .uppb = block_fmax,
        .cost = stage_fcost
            ? CostHelper::block_ecost(scenario, stage, block, *stage_fcost)
            : 0.0,
        .class_name = Element::class_name.full_name(),
        .variable_name = FlowName,
        .variable_uid = uid(),
        .context = make_block_context(scenario.uid(), stage.uid(), block.uid()),
    });

    fcols[buid] = fc;

    // adding flow to the junction balances, including the losses.
    // Outflow mode (``junction_b`` unset) skips the downstream credit so
    // the water just leaves the system at ``junction_a``.
    brow_a[fc] = -1.0;
    if (balance_rows_b != nullptr && direct_credit) {
      lp.row_at(balance_rows_b->at(buid))[fc] = 1.0 - stage_lossfactor;
    }

    // ── Soft-`fmin` floor ──────────────────────────────────────────────
    // `flow + unserved ≥ fmin`, `unserved ≥ 0` priced at `fmin_fcost`
    // (mirrors GeneratorLP's soft-pmin).  The flow still routes
    // junction_a → junction_b above; this only relaxes the floor so a
    // water-short forced / ecological flow under-delivers at a penalty
    // instead of going infeasible.
    if (soft_fmin) {
      const auto uc = lp.add_col({
          .lowb = 0.0,
          .uppb = block_fmin,
          .cost = CostHelper::block_ecost(
              scenario, stage, block, block_fmin_fcost.value_or(0.0)),
          .class_name = Element::class_name.full_name(),
          .variable_name = FminUnservedName,
          .variable_uid = uid(),
          .context =
              make_block_context(scenario.uid(), stage.uid(), block.uid()),
      });
      auto srow =
          SparseRow {
              .class_name = Element::class_name.full_name(),
              .constraint_name = FminSoftName,
              .variable_uid = uid(),
              .context =
                  make_block_context(scenario.uid(), stage.uid(), block.uid()),
          }
              .greater_equal(block_fmin);
      srow[fc] = 1.0;
      srow[uc] = 1.0;
      ucols[buid] = uc;
      srows[buid] = lp.add_row(std::move(srow));
    }
  }

  if (spill_om.has_value() && is_spill_waterway(waterway())
      && sc.element<ReservoirLP>(ReservoirLPSId {spill_om->reservoir_uid})
             .spill_is_uniform_at(sc, stage))
  {
    add_uniform_spill(
        lp, Element::class_name.full_name(), uid(), scenario, stage, fcols);
  }

  if (!direct_credit && balance_rows_b != nullptr) {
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
            .buffer_classes = &waterway_buffer_classes,
            .mode = routing,
            .travel_time = waterway().travel_time.value_or(0.0),
            .buffers = waterway().travel_buffers.value_or(1),
            .initial_transit_flow = waterway().initial_transit_flow,
        },
        sources,
        *balance_rows_b,
        1.0 - stage_lossfactor,
        [this, &sc](const StageLP& s) { return is_built(sc, s); });
  }

  // Conditional outer-key insertion (line_lp pattern, commit
  // 4604f4d3): only insert the (s, t) outer key when at least one
  // block populated the inner map.  For active waterways `fcols`
  // is non-empty in practice, but aligning with the rest of the
  // codebase removes the post-insert `at(st_key).empty()` guard.
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  if (!fcols.empty()) {
    flow_cols[st_key] = std::move(fcols);
    // Register PAMPL-visible columns.
    sc.add_ampl_variable(
        ampl_name, uid(), FlowName, scenario, stage, flow_cols.at(st_key));
  }
  // Hydropeaking ramp / daily band of the release (`flow_ramp`).
  if (const auto& ramp = waterway().flow_ramp) {
    if (const auto it = flow_cols.find(st_key); it != flow_cols.end()) {
      const auto* prev = FlowRampRows::linked_prev_stage(sc, stage);
      std::ignore = m_flow_ramp_.add_to_lp(
          sc,
          scenario,
          stage,
          lp,
          *ramp,
          {.class_name = Element::class_name, .uid = uid()},
          it->second,
          prev != nullptr ? &flow_cols_at(scenario, *prev) : nullptr);
    }
  }
  if (!ucols.empty()) {
    fmin_unserved_cols[st_key] = std::move(ucols);
    fmin_soft_rows[st_key] = std::move(srows);
  }
  if (!rule_fmax.empty()) {
    m_rule_fmax_[st_key] = std::move(rule_fmax);
  }
  if (!rule_own_fmin.empty()) {
    m_rule_own_fmin_[st_key] = std::move(rule_own_fmin);
  }

  return true;
}

InflowRuleUpdate WaterwayLP::update_inflow_rule(LinearInterface& li,
                                                std::span<const FlowLP> flows,
                                                const ScenarioLP& scenario,
                                                const StageLP& stage) const
{
  InflowRuleUpdate out;
  if (!m_fmin_rule_src_.has_value() || !is_active(stage)) {
    return out;
  }
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  const auto fmax_it = m_rule_fmax_.find(st_key);
  const auto fcol_it = flow_cols.find(st_key);
  if (fmax_it == m_rule_fmax_.end() || fcol_it == flow_cols.end()) {
    return out;  // cell not built (inactive waterway / junction)
  }
  const auto terms = m_fmin_rule_src_->terms(flows, scenario, stage);
  const auto values = m_fmin_rule_src_->values_from_lp(terms, li, stage);

  const auto ucol_it = fmin_unserved_cols.find(st_key);
  const auto srow_it = fmin_soft_rows.find(st_key);
  const bool has_soft =
      ucol_it != fmin_unserved_cols.end() && srow_it != fmin_soft_rows.end();

  const auto own_it = m_rule_own_fmin_.find(st_key);
  const auto own_fmin = [&](BlockUid buid) -> std::optional<double>
  {
    if (own_it == m_rule_own_fmin_.end()) {
      return std::nullopt;
    }
    const auto it = own_it->second.find(buid);
    return it != own_it->second.end() ? std::optional {it->second}
                                      : std::nullopt;
  };
  const auto combine = m_fmin_rule_src_->rule().combine;

  for (const auto& [buid, block_fmax] : fmax_it->second) {
    const auto v_it = values.find(buid);
    // Rule inactive in this stage's month: the own fmin.
    const double v =
        std::min(v_it != values.end()
                     ? combine_rule_floor(combine, v_it->second, own_fmin(buid))
                     : own_fmin(buid).value_or(0.0),
                 block_fmax);
    if (has_soft) {
      const auto uc = ucol_it->second.find(buid);
      const auto sr = srow_it->second.find(buid);
      if (uc != ucol_it->second.end() && sr != srow_it->second.end()) {
        // Soft floor: `flow + unserved ≥ v`, `unserved ∈ [0, v]`.
        li.set_row_low(sr->second, v);
        li.set_col_upp(uc->second, v);
        ++out.row_writes;
        continue;
      }
    }
    const auto fc = fcol_it->second.find(buid);
    if (fc != fcol_it->second.end()) {
      li.set_col_low(fc->second, v);
      ++out.bound_writes;
    }
  }
  return out;
}

bool WaterwayLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto pid = id();

  // `flow:cost` is **not** emitted — the waterway flow variable's
  // reduced cost has no dispatch-cost interpretation (unlike a
  // generator) and no downstream tooling consumes
  // `Waterway/flow_cost.*` (verified by grep across scripts/ /
  // guiservice/ / integration_test/, 2026-05-14).  Mirrors the
  // bus.theta:cost / junction.drain:cost drops.
  out.add_col_sol(cname, FlowName, pid, flow_cols);
  out.add_col_sol_zeros(cname, FlowName, pid, zero_cells_);
  // Soft-`fmin` floor: shortfall, its reduced cost and the floor dual
  // (only blocks with a priced floor; empty otherwise).
  out.add_col_sol(cname, FminUnservedName, pid, fmin_unserved_cols);
  out.add_col_cost(cname, FminUnservedName, pid, fmin_unserved_cols);
  out.add_row_dual(cname, FminSoftName, pid, fmin_soft_rows);
  // Water travel time (empty unless a travel time is active).
  m_route_.add_to_output(out, cname, pid, water_travel_names);
  // Flow ramp / daily band (empty unless `flow_ramp` is set).
  m_flow_ramp_.add_to_output(out, cname, pid);

  return true;
}

}  // namespace gtopt
