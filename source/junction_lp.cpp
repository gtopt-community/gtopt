/**
 * @file      junction_lp.cpp
 * @brief     Implementation of junction LP formulation
 * @date      Tue Jul 29 23:08:29 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This file implements the linear programming formulation for power system
 * junctions, including flow balance constraints and drain effects.
 */

#include <gtopt/cost_helper.hpp>
#include <gtopt/junction_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

void JunctionLP::resolve_spill_om(const SystemContext& sc)
{
  m_spill_om_resolved_ = true;
  for (const auto& rsv : sc.elements<ReservoirLP>()) {
    if (sc.element<JunctionLP>(rsv.junction_sid()).uid() == uid()) {
      m_spill_om_ = SpillOmRef::from(rsv.reservoir());
      return;
    }
  }
}

bool JunctionLP::add_to_lp(const SystemContext& sc,
                           const ScenarioLP& scenario,
                           const StageLP& stage,
                           LinearProblem& lp)
{
  static constexpr auto ampl_name = Element::class_name.snake_case();

  if (!m_spill_om_resolved_) {
    resolve_spill_om(sc);
  }

  // Skip inactive junctions for this stage
  if (!is_active(stage)) {
    return true;
  }

  const auto& blocks = stage.blocks();
  if (blocks.empty()) {
    return true;  // nothing to build (not a failure)
  }

  // Reserve space for balance rows and drain columns
  BIndexHolder<RowIndex> brows;
  BIndexHolder<ColIndex> dcols;
  map_reserve(brows, blocks.size());
  map_reserve(dcols, blocks.size());

  // ``lp_reduction``: a drain with ``drain_capacity = 0`` is a column
  // pinned at [0, 0] — no drain at all.  Not built (optimum-neutral; the
  // drain output and the PAMPL ``junction.drain`` read 0, an implicit-0
  // user-constraint term).
  const bool zero_drain = sc.options().lp_reduction()
      && junction().drain_capacity.value_or(DblMax) == 0.0;
  const bool add_drain_col = drain() && !zero_drain;
  // Optional Junction fields ``drain_capacity`` / ``drain_cost`` let
  // plp2gtopt / plexos2gtopt encode PLP's ``VertMax`` / ``CVert``
  // (and PLEXOS's ``Storage.Max Spill`` / ``Spill Penalty``)
  // directly on the central's own junction, collapsing the legacy
  // synthetic ``<central>_ocean`` Junction + ``_ver`` Waterway pair
  // into a single ``Junction{drain: true, drain_capacity,
  // drain_cost}`` row.  Defaults (uppb = +∞, cost = 0) preserve the
  // legacy free-drain behaviour for junctions that don't carry the
  // new fields.
  //
  // ``drain_cost`` is priced like ``Waterway.fcost`` and
  // ``Reservoir.spillway_cost``: $/(m³/s)·h through
  // ``CostHelper::block_ecost`` (× probability × discount × duration), so
  // the junction-level drain and the ``_ver`` waterway encoding really
  // build the same LP.  It used to enter the objective raw, i.e. without
  // the block duration and the scenario/stage cost factor.
  const double drain_uppb = junction().drain_capacity.value_or(DblMax);
  //
  // The drain of a reservoir's own junction is that reservoir's spill:
  // the spill O&M cost (spill_om_cost.hpp) is added on top of
  // `drain_cost` (0 when the option is off: byte-identical LP).
  const double drain_cost = junction().drain_cost.value_or(0.0)
      + (m_spill_om_.has_value()
             ? spill_om_flow_cost(*m_spill_om_, sc.options().spill_om_cost())
             : 0.0);

  for (auto&& block : blocks) {
    const auto buid = block.uid();

    // Create balance row for this block
    auto brow = SparseRow {
        .class_name = Element::class_name.full_name(),
        .constraint_name = BalanceName,
        .variable_uid = uid(),
        .context = make_block_context(scenario.uid(), stage.uid(), block.uid()),
    };

    // Add drain column if needed
    if (add_drain_col) {
      const auto dcol = lp.add_col({
          .uppb = drain_uppb,
          .cost = drain_cost != 0.0
              ? CostHelper::block_ecost(scenario, stage, block, drain_cost)
              : 0.0,
          .class_name = Element::class_name.full_name(),
          .variable_name = DrainName,
          .variable_uid = uid(),
          .context =
              make_block_context(scenario.uid(), stage.uid(), block.uid()),
      });
      dcols[buid] = dcol;
      brow[dcol] = -1.0;  // Drain coefficient
    } else if (drain()) {
      add_zero_cell(zero_cells_, scenario, stage, buid);
    }

    brows[buid] = lp.add_row(std::move(brow));
  }

  // Store indices for this scenario and stage.  The outer-key
  // insertion for ``drain_cols`` is conditional on a non-empty inner
  // map — mirrors the line_lp pattern (commit 4604f4d3) so the
  // ``add_to_output`` and AMPL-registration paths can short-circuit
  // for junctions where ``drain()`` is false.  ``balance_rows`` is
  // always populated for active junctions, so its outer-key
  // assignment stays unconditional.
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  balance_rows[st_key] = std::move(brows);
  if (dcols.size() > 1 && m_spill_om_.has_value()
      && sc.element<ReservoirLP>(ReservoirLPSId {m_spill_om_->reservoir_uid})
             .spill_is_uniform_at(sc, stage))
  {
    add_uniform_spill(
        lp, Element::class_name.full_name(), uid(), scenario, stage, dcols);
  }
  if (!dcols.empty()) {
    drain_cols[st_key] = std::move(dcols);
    // Register PAMPL-visible columns — drain only exists when enabled.
    sc.add_ampl_variable(
        ampl_name, uid(), DrainName, scenario, stage, drain_cols.at(st_key));
  }

  return true;
}

bool JunctionLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto pid = id();

  // `drain:cost` is **not** emitted — the drain column is free unless
  // `drain_cost` is set, and no downstream tooling consumes
  // `Junction/drain_cost.*` (verified by grep across scripts/ /
  // guiservice/ / integration_test/, 2026-05-14).  Mirrors the
  // line.flow:cost / bus.theta:cost drops.
  out.add_col_sol(cname, DrainName, pid, drain_cols);
  out.add_col_sol_zeros(cname, DrainName, pid, zero_cells_);
  out.add_row_dual(cname, BalanceName, pid, balance_rows);

  return true;
}

}  // namespace gtopt
