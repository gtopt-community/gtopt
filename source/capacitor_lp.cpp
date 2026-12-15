/**
 * @file      capacitor_lp.cpp
 * @brief     Implementation of CapacitorLP (switched shunt capacitor bank)
 * @date      Fri Nov 28 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cmath>

#include <gtopt/capacitor_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/system_context.hpp>

namespace gtopt
{

CapacitorLP::CapacitorLP(const Capacitor& capacitor, const InputContext& ic)
    : CapacityBase(capacitor, ic, Element::class_name)
    , ldf_vsq_(
          ic, Element::class_name, id(), std::move(this->capacitor().ldf_vsq))
{
}

bool CapacitorLP::is_built(const SystemContext& sc, const StageLP& stage) const
{
  return is_active(stage) && sc.element<BusLP>(bus_sid()).is_active(stage);
}

bool CapacitorLP::add_to_lp(SystemContext& sc,
                            const ScenarioLP& scenario,
                            const StageLP& stage,
                            LinearProblem& lp)
{
  static constexpr auto ampl_name = Element::class_name.snake_case();
  if (!CapacityBase::add_to_lp(sc, ampl_name, scenario, stage, lp)) [[unlikely]]
  {
    return false;
  }
  const auto& bus = sc.element<BusLP>(bus_sid());
  if (!is_active(stage) || !bus.is_active(stage)) [[unlikely]] {
    return true;
  }
  // Only the LinDistFlow model has a reactive balance.
  const auto& qrows = bus.qbalance_rows_at(scenario, stage);
  if (qrows.empty()) {
    return true;
  }

  auto&& [opt_capacity, capacity_col] = capacity_and_col(stage, lp);
  const double cap_hi = opt_capacity.value_or(0.0);
  if (!(cap_hi > 0.0) || !std::isfinite(cap_hi)) {
    return true;
  }
  const auto& c = capacitor();
  // signed step: negative = a shunt reactor (capacity is the magnitude)
  const double q_step = c.q_step.value_or(cap_hi);
  const double step = std::abs(q_step);
  if (!(step > 0.0) || !std::isfinite(step)) {
    return true;
  }
  const bool switched = c.switched.value_or(false);
  const bool integer_steps = switched && c.integer_steps.value_or(true);
  // `continuous_phases`: an LP-relaxed phase keeps the step count
  // continuous (same bound n_max as the integer bank).
  const bool integer =
      integer_steps && !sc.simulation().phase_is_continuous(stage);
  const double vmin = bus.bus().vmin_pu.value_or(1.0);
  const double kappa = vmin * vmin;
  const double nmax =
      integer_steps ? std::floor((cap_hi / step) + 1e-9) : cap_hi / step;

  const auto cname = Element::class_name.full_name();
  const auto suid = stage.uid();
  BIndexHolder<ColIndex> scols;
  BIndexHolder<RowIndex> crows;
  map_reserve(scols, stage.blocks().size());
  if (capacity_col) {
    map_reserve(crows, stage.blocks().size());
  }
  for (const auto& block : stage.blocks()) {
    const auto buid = block.uid();
    const auto qit = qrows.find(buid);
    if (qit == qrows.end()) {
      continue;
    }
    const auto ctx = make_block_context(scenario.uid(), suid, buid);
    const bool fixed_n = !switched && !capacity_col;
    const auto ncol = lp.add_col({
        .lowb = fixed_n ? nmax : 0.0,
        .uppb = nmax,
        .is_integer = integer,
        .class_name = cname,
        .variable_name = StepsName,
        .variable_uid = uid(),
        .context = ctx,
    });
    scols[buid] = ncol;
    const auto vsq = ldf_vsq_.at(suid, buid);
    lp.row_at(qit->second)[ncol] =
        q_step * (vsq && std::isfinite(*vsq) ? *vsq : kappa);
    if (capacity_col) {
      // |q_step|·n ≤ K (switched) or = K (fixed bank).
      auto crow = SparseRow {
          .class_name = cname,
          .constraint_name = CapacityName,
          .variable_uid = uid(),
          .context = ctx,
      };
      crow[ncol] = step;
      crow[*capacity_col] = -1.0;
      if (switched) {
        crow.less_equal(0.0);
      } else {
        crow.equal(0.0);
      }
      crows[buid] = lp.add_row(std::move(crow));
    }
  }
  const auto st_key = std::tuple {scenario.uid(), suid};
  q_steps_[st_key] = q_step;
  steps_cols_[st_key] = std::move(scols);
  if (!crows.empty()) {
    qinj_rows_[st_key] = std::move(crows);
  }
  return true;
}

bool CapacitorLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto pid = id();
  if (!steps_cols_.empty()) {
    out.add_col_sol(cname, StepsName, pid, steps_cols_);
  }
  if (!qinj_rows_.empty()) {
    out.add_row_dual_extras(cname, CapacityName, pid, qinj_rows_);
  }
  return CapacityBase::add_to_output(out);
}

}  // namespace gtopt
