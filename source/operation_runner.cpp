// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      operation_runner.cpp
 * @brief     Applies the operation tables of a system to its LP
 * @date      Wed Dec 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <set>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <gtopt/flow_lp.hpp>
#include <gtopt/flow_right_lp.hpp>
#include <gtopt/inflow_bound_rule.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/operation_runner.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reservoir_lp.hpp>
#include <gtopt/system.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/user_constraint_lp.hpp>
#include <gtopt/user_model_lp.hpp>
#include <gtopt/volume_right_lp.hpp>

namespace gtopt
{

namespace
{

using OpNameSet = std::set<std::string, std::less<>>;

/// `table.output` and `table.input` names that depend on the inflow of
/// the stage itself.  `prev` breaks the dependency.
[[nodiscard]] OpNameSet op_inflow_outputs(const OperationTableSet& tables)
{
  OpNameSet global;
  for (const auto& table : tables.tables()) {
    OpNameSet local;
    for (const auto& input : table.inputs) {
      if (!input.inflow.empty()) {
        local.insert(input.name);
      }
    }
    for (const auto& output : table.outputs) {
      const auto expr = OperationExpr::parse(output.expr);
      if (expr
          && std::ranges::any_of(
              expr->names(),
              [&](std::string_view name)
              { return local.contains(name) || global.contains(name); }))
      {
        local.insert(output.name);
        global.insert(std::format("{}.{}", table.name, output.name));
      }
    }
  }
  return global;
}

[[nodiscard]] double op_value(const OperationValues& values,
                              std::string_view key)
{
  const auto it = values.find(key);
  if (it == values.end()) {
    throw std::runtime_error(
        std::format("operation_table output '{}' has no value", key));
  }
  return it->second;
}

/// The output @p key names, or nullopt without a key.
[[nodiscard]] std::optional<double> op_bound(const OperationValues& values,
                                             const OptName& key)
{
  return key ? std::optional {op_value(values, *key)} : std::nullopt;
}

/// `class('name').attribute` -> its three parts; nullopt on other text.
[[nodiscard]] std::optional<std::array<std::string, 3>> op_split_reference(
    std::string_view text)
{
  const auto open = text.find("('");
  const auto close = text.find("').");
  if (open == std::string_view::npos || close == std::string_view::npos
      || open == 0 || close <= open + 2 || close + 3 >= text.size())
  {
    return std::nullopt;
  }
  return std::array {
      std::string {text.substr(0, open)},
      std::string {text.substr(open + 2, close - open - 2)},
      std::string {text.substr(close + 3)},
  };
}

/// True when @p bound is no limit: `DblMax` or the infinity of the solver
/// (1e20 in CPLEX), which is a finite number.
[[nodiscard]] bool op_unbounded(double bound, double solver_infinity)
{
  return std::abs(bound) >= std::min(solver_infinity, LinearProblem::DblMax);
}

/// @p bound of a user constraint row less its table terms; an infinite
/// bound stays.  Moving it would leave a finite side of about 1e20, and a
/// solver that stores the row as a range then loses the other side.
[[nodiscard]] double op_row_bound(
    double bound,
    const std::vector<std::pair<std::string, double>>& terms,
    const OperationValues& values,
    double solver_infinity)
{
  if (op_unbounded(bound, solver_infinity)) {
    return bound;
  }
  for (const auto& [key, coef] : terms) {
    bound -= coef * op_value(values, key);
  }
  return bound;
}

/// PLP FactTiempo: hm³ per (m³/s x hour).
constexpr double op_hm3_per_m3s_hour = 0.0036;

}  // namespace

OperationRunner::LedgerStart OperationRunner::ledger_start(
    const LedgerWrite& write,
    const OperationValues& values,
    double debit_in,
    double volume_in)
{
  LedgerStart start;
  start.keeps = !write.set.has_value()
      || (write.set_if.has_value() && op_value(values, *write.set_if) == 0.0);
  if (!start.keeps) {
    const double granted = op_value(values, *write.set);
    start.volume = std::clamp(granted, 0.0, write.cap);
    if (write.volume_col.has_value() && write.slope.has_value() && granted > 0.0
        && granted < write.cap)
    {
      start.volume_slope = op_value(values, *write.slope);
    }
    if (write.debit_col.has_value()) {
      // PLP keeps the debited counter in the row of the reset stage, so the
      // cuts see it (genpdlajam.f:234-239).  At zero nothing is left to take
      // and the slope is zero.
      const bool remaining = write.debit_mode == ResetDebitMode::remaining;
      const double used = remaining ? write.debit_cap - debit_in : debit_in;
      if (start.volume > used) {
        start.volume -= remaining ? write.debit_cap : 0.0;
        start.debit_slope = remaining ? 1.0 : -1.0;
      } else {
        start.volume = 0.0;
        start.volume_slope = 0.0;
      }
    }
    // The volume column brings slope x V: take slope x V0 off the constant.
    start.volume -= start.volume_slope * volume_in;
  }
  if (write.add.has_value()) {
    start.volume += op_value(values, *write.add);
  }
  return start;
}

void OperationRunner::write_row(LinearInterface& li,
                                const RowWrite& write,
                                const OperationValues& values)
{
  const double inf = li.infinity();
  const double low = op_row_bound(write.low, write.terms, values, inf);
  const double upp = op_row_bound(write.upp, write.terms, values, inf);
  const bool has_low = !op_unbounded(low, inf);
  const bool has_upp = !op_unbounded(upp, inf);
  if (has_low && has_upp) {
    li.set_row_bounds(write.row, low, upp);
  } else if (has_low) {
    li.set_row_low(write.row, low);
  } else if (has_upp) {
    li.set_row_upp(write.row, upp);
  }
}

OperationRunner::OperationRunner(const System& system)
    : m_tables_(
          std::vector<OperationTable>(system.operation_table_array.begin(),
                                      system.operation_table_array.end()))
{
  for (const auto& table : m_tables_.tables()) {
    for (const auto& input : table.inputs) {
      if (!input.prev_sol.has_value()) {
        continue;
      }
      auto parts = op_split_reference(*input.prev_sol);
      if (!parts) {
        throw std::invalid_argument(std::format(
            "operation_table '{}': input '{}': `prev_sol` must read "
            "class('name').attribute, got '{}'",
            table.name,
            input.name,
            *input.prev_sol));
      }
      if (input.aggregate.has_value() && *input.aggregate != "mean"
          && *input.aggregate != "volume")
      {
        throw std::invalid_argument(
            std::format("operation_table '{}': input '{}': `aggregate` is "
                        "'mean' or 'volume', not '{}'",
                        table.name,
                        input.name,
                        *input.aggregate));
      }
      m_solved_refs_.insert_or_assign(*input.prev_sol,
                                      SolvedRef {
                                          .class_name = std::move((*parts)[0]),
                                          .element = std::move((*parts)[1]),
                                          .attribute = std::move((*parts)[2]),
                                      });
    }
  }

  const auto check = [&](std::string_view owner, const OptName& key)
  {
    if (key.has_value() && !m_tables_.has_output(*key)) {
      throw std::invalid_argument(
          std::format("{}: unknown operation_table output '{}'", owner, *key));
    }
  };
  for (const auto& fr : system.flow_right_array) {
    const auto owner = std::format("FlowRight '{}'", fr.name);
    check(owner, fr.fmin_table);
    check(owner, fr.fmax_table);
    if ((fr.fmin_table || fr.fmax_table)
        && (fr.bound_rule || fr.fmin_rule || fr.fmax_rule || fr.fcost
            || fr.uvalue))
    {
      throw std::invalid_argument(
          std::format("{}: `fmin_table` / `fmax_table` replace the bounds of "
                      "a right without rules, `fcost` or `uvalue`",
                      owner));
    }
  }

  m_inflow_outputs_ = op_inflow_outputs(m_tables_);
  for (const auto& vr : system.volume_right_array) {
    const auto owner = std::format("VolumeRight '{}'", vr.name);
    for (const auto& key :
         {vr.start_set_if, vr.start_set, vr.start_add, vr.start_set_slope})
    {
      check(owner, key);
      if (key.has_value() && m_inflow_outputs_.contains(*key)) {
        throw std::invalid_argument(std::format(
            "{}: '{}' depends on the inflow of its own stage; a ledger start "
            "may only use the state and the previous stage",
            owner,
            *key));
      }
    }
    if (vr.start_set_if.has_value() && !vr.start_set.has_value()) {
      throw std::invalid_argument(
          std::format("{}: `start_set_if` needs `start_set`", owner));
    }
    if (vr.start_set_volume.has_value() != vr.start_set_slope.has_value()
        || (vr.start_set_slope.has_value() && !vr.start_set.has_value()))
    {
      throw std::invalid_argument(
          std::format("{}: `start_set_volume` and `start_set_slope` go "
                      "together, with `start_set`",
                      owner));
    }
    if ((vr.start_set || vr.start_add)
        && (vr.reset_month || vr.reset_monthly.value_or(false)))
    {
      throw std::invalid_argument(std::format(
          "{}: use either `reset_month` / `reset_monthly` or `start_set` / "
          "`start_add`",
          owner));
    }
  }
}

template<typename LowerBound>
OperationValues OperationRunner::evaluate(const Cell& cell,
                                          const LowerBound& col_low) const
{
  const auto read = [&](const OperationInput& input) -> double
  {
    if (!input.inflow.empty()) {
      const auto it =
          std::ranges::find(cell.inflows, &input, &InflowRead::input);
      double mean = it->constant;
      for (const auto& [col, weight] : it->terms) {
        mean += weight * col_low(col);
      }
      return mean;
    }
    if (input.prev_sol.has_value()) {
      // 0 in the first stage and until the previous stage is solved.
      const auto it = cell.previous_solved.find(*input.prev_sol);
      const double mean = it != cell.previous_solved.end() ? it->second : 0.0;
      return input.aggregate.value_or("mean") == "volume"
          ? mean * op_hm3_per_m3s_hour * cell.stage.prev_hours
          : mean;
    }
    return cell.state
        .find(input.volume.has_value() ? *input.volume : *input.right_in)
        ->second;
  };
  return m_tables_.evaluate(
      cell.stage, read, cell.previous ? &*cell.previous : nullptr);
}

void OperationRunner::build(const SystemContext& sc,
                            const ScenarioLP& scenario,
                            const StageLP& stage,
                            LinearProblem& lp)
{
  const auto [prev, prev_phase] = sc.prev_stage(stage);
  Cell cell;
  cell.stage = {
      .index = to_size(stage.stage_index()),
      .month = stage.month() ? static_cast<int>(*stage.month()) : 0,
      .first_stage = prev == nullptr,
      .month_start = prev != nullptr && prev->month() != stage.month(),
      .hours = stage.duration(),
      .prev_hours = prev != nullptr ? prev->duration() : 0.0,
  };

  const auto add_volume = [&](const Name& name)
  {
    const auto& rsv = sc.element<ReservoirLP>(ReservoirLPSId {name});
    const auto cache = find_reservoir_ref_cache(rsv, scenario, stage);
    if (!cache) {
      throw std::invalid_argument(
          std::format("operation_table: Reservoir '{}' is inactive in stage {}",
                      name,
                      stage.uid()));
    }
    if (cell.state.emplace(name, cache->default_volume).second) {
      cell.volumes.push_back({.reservoir = name, .cache = *cache});
    }
  };
  const auto add_state =
      [&](const VolumeRightLP& vr, std::string key, std::optional<ColIndex> col)
  {
    const double initial = vr.volume_right().eini.value_or(0.0);
    if (cell.state.emplace(key, initial).second) {
      cell.rights.push_back({
          .right = std::move(key),
          .uid = vr.uid(),
          .eini_col = col,
          .initial = initial,
      });
    }
  };
  // `right_in` is what the previous stage left.  In a stage that renews the
  // right, its initial volume is the new provision, so the previous final
  // volume is read instead (PLP VarMaulePrev, genpdmaule.f:942-957).
  const auto add_right =
      [&, prev = prev, prev_phase = prev_phase](const Name& name)
  {
    const auto& vr = sc.element<VolumeRightLP>(VolumeRightLPSId {name});
    auto col = vr.find_eini_col(scenario, stage);
    if (prev != nullptr && vr.renews_at(stage, prev, "right_in")) {
      col = prev_phase == nullptr ? vr.find_efin_col(scenario, *prev)
                                  : std::nullopt;
    }
    add_state(vr, name, col);
  };
  for (const auto& table : m_tables_.tables()) {
    for (const auto& input : table.inputs) {
      if (input.volume.has_value()) {
        add_volume(*input.volume);
      } else if (input.seepage.has_value()) {
        add_volume(*input.seepage);
      } else if (input.right_in.has_value()) {
        add_right(*input.right_in);
      } else if (!input.inflow.empty()) {
        // The rule only carries the flow list; its inflow terms are the
        // pinned Flow columns that apertures rewrite.
        RightBoundRule rule;
        rule.axis = BoundRuleAxis::inflow;
        for (const auto& flow : input.inflow) {
          rule.flows.emplace_back(flow);
        }
        rule.segments.push_back({
            .volume = 0.0,
            .slope = 1.0,
            .constant = 0.0,
        });
        const InflowRuleSource source(
            sc, rule, std::format("operation_table '{}'", table.name));
        InflowRead read {.input = &input};
        const auto terms = source.terms(sc.elements<FlowLP>(), scenario, stage);
        for (const auto& block : stage.blocks()) {
          const double weight = block.duration() / stage.duration();
          const auto it = terms.find(block.uid());
          if (it == terms.end()) {
            continue;
          }
          read.constant += weight * it->second.constant;
          for (const auto& col : it->second.cols) {
            read.terms.emplace_back(col, weight);
          }
        }
        cell.inflows.push_back(std::move(read));
      }
    }
  }

  for (const auto& fr : sc.elements<FlowRightLP>()) {
    const auto& right = fr.flow_right();
    if ((!right.fmin_table && !right.fmax_table) || !fr.is_active(stage)) {
      continue;
    }
    FlowWrite write {.fmin = right.fmin_table, .fmax = right.fmax_table};
    if (const auto* cols = fr.find_flow_cols(scenario, stage)) {
      for (const auto& [buid, col] : *cols) {
        write.cols.push_back(col);
      }
    }
    if (fr.has_qeh(scenario, stage)) {
      write.cols.push_back(fr.qeh_col_at(scenario, stage));
    }
    cell.flow_writes.push_back(std::move(write));
  }

  const auto add_rows = [&](const UserConstraintLP& uc)
  {
    for (const auto& source : uc.operation_rows_at(scenario, stage)) {
      const auto& row = lp.row_at(source.row);
      cell.row_writes.push_back({
          .row = source.row,
          .low = row.lowb,
          .upp = row.uppb,
          .terms = source.terms,
          .uses_inflow = std::ranges::any_of(
              source.terms,
              [&](const auto& term)
              { return m_inflow_outputs_.contains(term.first); }),
      });
    }
  };
  for (const auto& uc : sc.elements<UserConstraintLP>()) {
    add_rows(uc);
  }
  for (const auto& model : sc.elements<UserModelLP>()) {
    std::ranges::for_each(model.constraints(), add_rows);
  }

  for (const auto& vr : sc.elements<VolumeRightLP>()) {
    const auto& right = vr.volume_right();
    const auto start_col = vr.find_start_col(scenario, stage);
    if (!start_col) {
      continue;
    }
    const auto buid = stage.blocks().front().uid();
    const auto row = vr.energy_rows_at(scenario, stage).at(buid);
    const auto eini_col = vr.eini_col_at(scenario, stage);
    LedgerWrite write {
        .row = row,
        .eini_col = eini_col,
        .start_col = *start_col,
        .coeff = lp.row_at(row).get_coeff(eini_col),
        .cap = vr.param_emax(stage.uid(), buid).value_or(LinearProblem::DblMax),
        .set_if = right.start_set_if,
        .set = right.start_set,
        .add = right.start_add,
    };
    if (right.start_set.has_value() && right.reset_debit_right.has_value()) {
      const auto& debit = sc.element<VolumeRightLP>(
          VolumeRightLPSId {*right.reset_debit_right});
      write.debit_col = debit.find_eini_col(scenario, stage);
      // Its own key: the debit is the initial volume in this LP, also when
      // the stage renews the right.
      write.debit_right = std::format("{} (debit)", debit.volume_right().name);
      add_state(debit, write.debit_right, write.debit_col);
      write.debit_mode = right.reset_debit_mode.value_or(ResetDebitMode::spent);
      const auto cap = debit.param_emax(stage.uid(), buid);
      if (write.debit_mode == ResetDebitMode::remaining && !cap.has_value()) {
        throw std::invalid_argument(
            std::format("VolumeRight '{}': reset_debit_mode 'remaining' needs "
                        "an emax on '{}'",
                        right.name,
                        debit.volume_right().name));
      }
      write.debit_cap = cap.value_or(0.0);
    }
    if (right.start_set_volume.has_value()) {
      add_volume(*right.start_set_volume);
      write.volume_name = *right.start_set_volume;
      write.slope = right.start_set_slope;
      write.volume_col =
          std::ranges::find(
              cell.volumes, write.volume_name, &VolumeRead::reservoir)
              ->cache.eini_col;
    }
    cell.ledger_writes.push_back(std::move(write));
  }

  for (const auto& [key, ref] : m_solved_refs_) {
    const auto uid = sc.lookup_ampl_element_uid(ref.class_name, ref.element);
    if (!uid) {
      throw std::invalid_argument(std::format(
          "operation_table: `prev_sol` {} names an unknown element", key));
    }
    SolvedMean mean {.key = key};
    // Absent in a stage where the element is inactive: it reads 0.
    if (const auto* const var = sc.find_ampl_variable(
            ref.class_name, *uid, ref.attribute, scenario.uid(), stage.uid()))
    {
      for (const auto& block : stage.blocks()) {
        const double weight = block.duration() / stage.duration();
        mean.constant += weight * var->offset_at(block.uid());
        if (const auto weighted = var->weighted_cols_at(block.uid());
            !weighted.empty())
        {
          for (const auto& [col, factor] : weighted) {
            mean.terms.emplace_back(col, weight * factor);
          }
        } else if (const auto cols = var->cols_at(block.uid()); !cols.empty()) {
          for (const auto& col : cols) {
            mean.terms.emplace_back(col, weight);
          }
        } else if (const auto col = var->col_at(block.uid())) {
          mean.terms.emplace_back(*col, weight);
        }
      }
    } else {
      SPDLOG_DEBUG(
          "operation_table: {} has no variable in stage {}; it reads 0",
          key,
          stage.uid());
    }
    cell.solved_means.push_back(std::move(mean));
  }

  // A previous stage of the same LP has its build-time values; across a
  // phase boundary they are unknown until the first `update`, and `prev`
  // takes its `initial`.
  if (prev != nullptr) {
    if (const auto* values = this->values(scenario.uid(), prev->uid())) {
      cell.previous = *values;
    }
  }
  cell.values =
      evaluate(cell, [&](ColIndex col) { return lp.col_at(col).lowb; });

  for (const auto& write : cell.flow_writes) {
    for (const auto& col : write.cols) {
      if (write.fmin) {
        lp.col_at(col).lowb = op_value(cell.values, *write.fmin);
      }
      if (write.fmax) {
        lp.col_at(col).uppb = op_value(cell.values, *write.fmax);
      }
    }
  }
  const auto debit_in = [&](const LedgerWrite& write)
  { return write.debit_col ? cell.state.at(write.debit_right) : 0.0; };
  const auto volume_in = [&](const LedgerWrite& write)
  { return write.volume_col ? cell.state.at(write.volume_name) : 0.0; };
  for (auto& write : cell.ledger_writes) {
    const auto start =
        ledger_start(write, cell.values, debit_in(write), volume_in(write));
    auto& row = lp.row_at(write.row);
    row[write.eini_col] = start.keeps ? write.coeff : 0.0;
    if (write.debit_col && start.debit_slope != 0.0) {
      row[*write.debit_col] = write.coeff * start.debit_slope;
      write.debit_active = true;
    }
    if (write.volume_col && start.volume_slope != 0.0) {
      row[*write.volume_col] = write.coeff * start.volume_slope;
      write.volume_active = true;
    }
    lp.col_at(write.start_col).lowb = start.volume;
    lp.col_at(write.start_col).uppb = start.volume;
  }
  for (const auto& write : cell.row_writes) {
    auto& row = lp.row_at(write.row);
    row.lowb = op_row_bound(write.low, write.terms, cell.values, lp.infinity());
    row.uppb = op_row_bound(write.upp, write.terms, cell.values, lp.infinity());
  }
  m_cells_.insert_or_assign(Key {scenario.uid(), stage.uid()}, std::move(cell));
}

int OperationRunner::update(SystemLP& sys,
                            const ScenarioLP& scenario,
                            const StageLP& stage)
{
  const auto it = m_cells_.find(Key {scenario.uid(), stage.uid()});
  if (it == m_cells_.end()) {
    return 0;
  }
  auto& cell = it->second;
  auto& li = sys.linear_interface();
  const auto [prev_stage, prev_phase] =
      sys.system_context().simulation().prev_stage(stage);

  for (const auto& read : cell.volumes) {
    cell.state.insert_or_assign(
        read.reservoir,
        physical_eini_from_cache(sys, scenario, stage, read.cache));
  }
  static constexpr auto right_class = VolumeRightLP::Element::class_name;
  for (const auto& read : cell.rights) {
    double value = read.initial;
    if (prev_stage != nullptr) {
      const double low = read.eini_col ? li.get_col_low()[*read.eini_col] : 0.0;
      if (read.eini_col && prev_phase != nullptr
          && low == li.get_col_upp()[*read.eini_col])
      {
        value = low;  // pinned to the forward trial value
      } else if (const auto solved = solved_stage_state(sys,
                                                        scenario,
                                                        *prev_stage,
                                                        right_class,
                                                        read.uid,
                                                        "efin",
                                                        read.eini_col))
      {
        value = *solved;
      } else {
        value = initial_state_fallback(
            sys, scenario, stage, right_class, read.uid, "efin", read.initial);
      }
    }
    cell.state.insert_or_assign(read.right, value);
  }

  if (prev_stage != nullptr) {
    const auto* const owner =
        prev_phase == nullptr || sys.prev_phase_sys() == nullptr
        ? this
        : sys.prev_phase_sys()->operation_runner();
    if (const auto* values = owner != nullptr
            ? owner->values(scenario.uid(), prev_stage->uid())
            : nullptr)
    {
      cell.previous = *values;
      cell.previous_solved =
          owner->m_cells_.at(Key {scenario.uid(), prev_stage->uid()}).solved;
    }
  }

  const auto low = li.get_col_low();
  cell.values = evaluate(cell, [&](ColIndex col) { return low[col]; });

  int total = 0;
  for (const auto& write : cell.flow_writes) {
    const auto lower = op_bound(cell.values, write.fmin);
    const auto upper = op_bound(cell.values, write.fmax);
    for (const auto& col : write.cols) {
      if (lower) {
        li.set_col_low(col, *lower);
      }
      if (upper) {
        li.set_col_upp(col, *upper);
      }
      ++total;
    }
  }
  for (auto& write : cell.ledger_writes) {
    const auto start =
        ledger_start(write,
                     cell.values,
                     write.debit_col ? cell.state.at(write.debit_right) : 0.0,
                     write.volume_col ? cell.state.at(write.volume_name) : 0.0);
    // Always written: `low_memory = compress` reloads the built LP.
    li.set_coeff(write.row, write.eini_col, start.keeps ? write.coeff : 0.0);
    write.debit_active = write.debit_active || start.debit_slope != 0.0;
    if (write.debit_col && write.debit_active) {
      li.set_coeff(
          write.row, *write.debit_col, write.coeff * start.debit_slope);
    }
    write.volume_active = write.volume_active || start.volume_slope != 0.0;
    if (write.volume_col && write.volume_active) {
      li.set_coeff(
          write.row, *write.volume_col, write.coeff * start.volume_slope);
    }
    li.set_col_low(write.start_col, start.volume);
    li.set_col_upp(write.start_col, start.volume);
    ++total;
  }
  for (const auto& write : cell.row_writes) {
    write_row(li, write, cell.values);
    ++total;
  }
  return total;
}

bool OperationRunner::apply_inflows(LinearInterface& li) const
{
  bool rows_written = false;
  for (const auto& [key, cell] : m_cells_) {
    if (cell.inflows.empty()
        || (cell.flow_writes.empty() && cell.row_writes.empty()))
    {
      continue;
    }
    const auto low = li.get_col_low();
    const auto values = evaluate(cell, [&](ColIndex col) { return low[col]; });
    for (const auto& write : cell.flow_writes) {
      const auto lower = op_bound(values, write.fmin);
      const auto upper = op_bound(values, write.fmax);
      for (const auto& col : write.cols) {
        if (lower) {
          li.set_col_low(col, *lower);
        }
        if (upper) {
          li.set_col_upp(col, *upper);
        }
      }
    }
    for (const auto& write : cell.row_writes) {
      if (!write.uses_inflow) {
        continue;
      }
      write_row(li, write, values);
      rows_written = true;
    }
  }
  return rows_written;
}

void OperationRunner::capture_solution(const ScaledView& sol)
{
  for (auto& [key, cell] : m_cells_) {
    for (const auto& mean : cell.solved_means) {
      double value = mean.constant;
      for (const auto& [col, weight] : mean.terms) {
        value += weight * sol[col];
      }
      cell.solved.insert_or_assign(mean.key, value);
    }
  }
}

void OperationRunner::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = "OperationTable";
  for (const auto& table : m_tables_.tables()) {
    for (const auto& output : table.outputs) {
      const auto name = std::format("{}.{}", table.name, output.name);
      STIndexHolder<double> holder;
      for (const auto& [key, cell] : m_cells_) {
        if (const auto it = cell.values.find(name); it != cell.values.end()) {
          holder.insert_or_assign(key, it->second);
        }
      }
      out.add_stage_sol_values(
          cname, output.name, Id {table.uid, table.name}, holder);
    }
  }
}

const OperationValues* OperationRunner::values(ScenarioUid scenario,
                                               StageUid stage) const
{
  const auto it = m_cells_.find(Key {scenario, stage});
  return it != m_cells_.end() ? &it->second.values : nullptr;
}

}  // namespace gtopt
