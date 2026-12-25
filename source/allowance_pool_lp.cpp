/**
 * @file      allowance_pool_lp.cpp
 * @brief     Implementation of AllowancePoolLP (Phase 2 — banking only)
 * @date      Sun May 24 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Mirror of ``source/lng_terminal_lp.cpp``, retargeted to tCO₂
 * allowances.  Phase 2 wires only the free-allocation inflow + the
 * StorageLP banking carry; emissions-consumption coupling
 * (Phase 3) and auction purchases (Phase 4) land in follow-ups.
 */

#include <gtopt/allowance_pool_lp.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/storage_state_defaults.hpp>
#include <gtopt/system_context.hpp>

namespace gtopt
{

AllowancePoolLP::AllowancePoolLP(const AllowancePool& pool,
                                 const InputContext& ic)
    : StorageBase(pool, ic, Element::class_name)
    , delivery(ic, Element::class_name, id(), std::move(object().delivery))
    , auction_price_(
          ic, Element::class_name, id(), std::move(object().auction_price))
    , auction_cap_(
          ic, Element::class_name, id(), std::move(object().auction_cap))
{
}

bool AllowancePoolLP::add_to_lp(SystemContext& sc,
                                const ScenarioLP& scenario,
                                const StageLP& stage,
                                LinearProblem& lp)
{
  static constexpr const auto& cname = Element::class_name;
  static constexpr auto ampl_name = Element::class_name.snake_case();
  // tCO₂ is a stock, not a rate — no flow-conversion gymnastics
  // needed.  Free allocation is delivered as ``delivery / duration``
  // each hour and accumulates as banked allowances exactly as LNG
  // accumulates in a tank.
  static constexpr double flow_conversion_rate = 1.0;

  if (!is_active(stage)) {
    return true;
  }

  const auto& blocks = stage.blocks();
  if (blocks.empty()) {
    return true;
  }

  const auto energy_scale = sc.options().variable_scale_map().lookup(
      Element::class_name.full_name(), StorageBase::EnergyName, uid());

  // ── Free-allocation inflow columns ────────────────────────────────────
  // Total tCO₂ delivered per stage = ``delivery``.  Convert to a
  // constant per-block rate by dividing by stage duration, then bound
  // the column at that rate (lowb = uppb = rate) so the inflow is
  // an equality, not a free decision — the LP cannot "refuse"
  // allocated allowances.
  const auto stage_delivery = delivery.at(stage.uid()).value_or(0.0);
  const auto stage_duration = stage.duration();

  BIndexHolder<ColIndex> fa_cols;
  map_reserve(fa_cols, blocks.size());
  // ``lp_reduction``: the free allocation is a constant (a column pinned
  // at ``[rate, rate]``, cost 0, entering only the bank rows), so it is
  // substituted out — folded into the balance-row RHS
  // (`StorageOptions::fixed_finp`).  Same feasible set, optimum and bank
  // duals; ``free_allocation_sol`` / the PAMPL attribute report the
  // constant rate.
  const bool fold_allocation = sc.options().lp_reduction();
  BIndexHolder<double> fa_fixed;

  if (stage_delivery > 0.0 && stage_duration > 0.0) {
    const auto rate = stage_delivery / stage_duration;
    if (fold_allocation) {
      map_reserve(fa_fixed, blocks.size());
    }
    for (auto&& block : blocks) {
      const auto buid = block.uid();
      if (fold_allocation) {
        fa_fixed[buid] = rate;
        continue;
      }
      const auto col = lp.add_col(SparseCol {
          .lowb = rate,
          .uppb = rate,
          .class_name = Element::class_name.full_name(),
          .variable_name = FreeAllocationName,
          .variable_uid = uid(),
          .context =
              make_block_context(scenario.uid(), stage.uid(), block.uid()),
      });
      fa_cols[buid] = col;
    }
  }

  // ── StorageLP banking call ────────────────────────────────────────────
  // finp = free-allocation columns (inflow to the bank).
  // fout = empty — Phase 3 will stamp ``EmissionZone.production`` cols
  //                into the per-block energy rows directly, after the
  //                StorageBase call (same pattern as LngTerminalLP's
  //                generator coupling).
  // drain = unused for allowance pools.
  const BIndexHolder<ColIndex> empty_fout;

  const StorageOptions opts {
      .use_state_variable = allowance_pool().use_state_variable.value_or(
          storage_state_defaults::allowance_pool.use_state_variable),
      .daily_cycle = allowance_pool().daily_cycle.value_or(
          storage_state_defaults::allowance_pool.daily_cycle),
      .class_name = Element::class_name.full_name(),
      .variable_uid = uid(),
      .energy_scale = energy_scale,
      // Allowances: no energy meaning, never relaxed by the elastic clones.
      .elastic_relax = false,
      .fixed_finp = fa_fixed.empty() ? nullptr : &fa_fixed,
  };

  if (!StorageBase::add_to_lp(
          cname,
          ampl_name,
          sc,
          scenario,
          stage,
          lp,
          flow_conversion_rate,
          fa_cols,
          [](BlockUid) { return 1.0; },
          empty_fout,
          [](BlockUid) { return 1.0; },
          LinearProblem::DblMax,
          std::nullopt,
          {},
          {},
          opts))
  {
    SPDLOG_CRITICAL("Failed to add storage constraints for allowance pool {}",
                    uid());
    return false;
  }

  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  free_allocation_cols[st_key] = std::move(fa_cols);
  if (!fa_fixed.empty()) {
    // Folded free allocation: `allowance_pool.free_allocation` resolves
    // to the constant rate (offset, no column); `free_allocation_sol`
    // is written from it.
    sc.add_ampl_variable(ampl_name,
                         uid(),
                         FreeAllocationName,
                         scenario,
                         stage,
                         BIndexHolder<ColIndex> {},
                         fa_fixed);
    m_free_allocation_fixed_[st_key] = std::move(fa_fixed);
  }

  // ── Auction-purchase columns ──────────────────────────────────────────
  // When ``auction_price`` is set on a (stage, block), add an ``auction``
  // column (absolute tCO₂, ``[0, auction_cap]``) that the LP may buy to
  // top up the bank instead of abating emissions.  Injected as a ``-1``
  // inflow into the StorageLP energy rows (mirrors the EmissionZone
  // production drawdown with the opposite sign).  Priced at
  // ``auction_price · probability · discount`` — NO duration, because
  // the column is an absolute tonnage (contrast the ``delivery`` rate,
  // which carries duration via the StorageLP ``finp`` path).
  BIndexHolder<ColIndex> au_cols;
  if (auction_price_.has_value()) {
    map_reserve(au_cols, blocks.size());
  }
  const auto& energy_rows = energy_rows_at(scenario, stage);
  // one-cycle balance on periodic stages (see balance_time_scale_at)
  const double pool_ts = balance_time_scale_at(scenario, stage);
  const auto disc_prob = CostHelper::cost_factor(
      scenario.probability_factor(), stage.discount_factor(), 1.0);
  for (auto&& block : blocks) {
    const auto buid = block.uid();
    const auto price = auction_price_.at(stage.uid(), buid);
    if (!price.has_value()) {
      continue;
    }
    const auto cap =
        auction_cap_.at(stage.uid(), buid).value_or(LinearProblem::DblMax);
    const auto col = lp.add_col(SparseCol {
        .lowb = 0.0,
        .uppb = cap,
        .cost = *price * disc_prob,
        .cost_scale_type = ConstraintScaleType::Energy,
        .class_name = Element::class_name.full_name(),
        .variable_name = AuctionName,
        .variable_uid = uid(),
        .context = make_block_context(scenario.uid(), stage.uid(), buid),
    });
    au_cols[buid] = col;
    lp.set_coeff(energy_rows.at(buid), col, -pool_ts);
  }
  if (!au_cols.empty()) {
    auction_cols[st_key] = std::move(au_cols);
  }

  // Register PAMPL-visible columns.
  if (!free_allocation_cols.at(st_key).empty()) {
    sc.add_ampl_variable(ampl_name,
                         uid(),
                         FreeAllocationName,
                         scenario,
                         stage,
                         free_allocation_cols.at(st_key));
  }
  if (auction_cols.contains(st_key) && !auction_cols.at(st_key).empty()) {
    sc.add_ampl_variable(ampl_name,
                         uid(),
                         AuctionName,
                         scenario,
                         stage,
                         auction_cols.at(st_key));
  }

  return true;
}

bool AllowancePoolLP::add_to_output(OutputContext& out) const
{
  static constexpr const auto& cname = Element::class_name;

  if (m_free_allocation_fixed_.empty() && !free_allocation_cols.empty()) {
    out.add_col_sol(cname, FreeAllocationName, id(), free_allocation_cols);
    out.add_col_cost(cname, FreeAllocationName, id(), free_allocation_cols);
  }

  if (!m_free_allocation_fixed_.empty()) {
    // `lp_reduction`: folded constant — same `free_allocation_sol`
    // values, no reduced cost (no column).
    out.add_col_sol_values(
        cname, FreeAllocationName, id(), m_free_allocation_fixed_);
  }

  if (!auction_cols.empty()) {
    out.add_col_sol(cname, AuctionName, id(), auction_cols);
    out.add_col_cost(cname, AuctionName, id(), auction_cols);
  }

  return StorageBase::add_to_output(out, cname);
}

}  // namespace gtopt
