/**
 * @file      carrier_process_lp.cpp
 * @brief     Implementation of CarrierProcessLP (multi-carrier technology)
 * @date      Fri Dec  4 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <ranges>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/carrier_converter_lp.hpp>
#include <gtopt/carrier_loop.hpp>
#include <gtopt/carrier_node_visit.hpp>
#include <gtopt/carrier_process_lp.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/operating_map_lp.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reported_emission.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>  // sc.system().scene() needs the full definition
#include <gtopt/utils.hpp>

namespace gtopt
{

namespace
{

/// Number of modes used by the flows of @p process (≥ 1); throws on a
/// mode outside [1, @p limit] (the backstop of validate_planning).
[[nodiscard]] std::size_t process_modes(const CarrierProcess& process,
                                        int limit)
{
  std::size_t modes = 1;
  const auto scan = [&](const std::vector<ProcessFlow>& flows)
  {
    for (const auto& flow : flows) {
      const int m = flow.mode_or_default();
      if (!flow.mode_in_range() || m > limit) {
        throw std::invalid_argument {
            std::format("CarrierProcess '{}' (uid {}): mode {} out of range "
                        "[1, {}]",
                        process.name,
                        process.uid,
                        m,
                        limit)};
      }
      modes = std::max(modes, mode_slot(flow) + 1);
    }
  };
  scan(process.inputs);
  scan(process.outputs);
  return modes;
}

/// Largest mode of @p process: `model_options.process_max_modes`, or
/// the structural ceiling when an active OperatingMap hosts it (the
/// map generates one mode per point).
[[nodiscard]] int process_mode_limit(const CarrierProcess& process,
                                     const InputContext& ic)
{
  const auto& sc = ic.system_context();
  const auto& maps = sc.system().system().operating_map_array;
  const bool hosted = std::ranges::any_of(
      maps,
      [&](const OperatingMap& map)
      { return map_hosts_process(map, process.uid, process.name); });
  return hosted ? CarrierProcess::max_modes : sc.options().process_max_modes();
}

}  // namespace

std::string_view CarrierProcessLP::mode_activity_name(std::size_t slot)
{
  if (slot < ModeActivityNames.size()) {
    return ModeActivityNames.at(slot);
  }
  // Thread-safe one-time initialisation; stable storage for the
  // string_view column labels of the generated modes.
  static const std::vector<std::string> names = []
  {
    std::vector<std::string> out;
    out.reserve(static_cast<std::size_t>(CarrierProcess::max_modes));
    for (int m = 1; m <= CarrierProcess::max_modes; ++m) {
      out.push_back(std::format("activity_{}", m));
    }
    return out;
  }();
  return names.at(slot);
}

const BIndexHolder<ColIndex>& CarrierProcessLP::empty_activity_cols()
{
  static const BIndexHolder<ColIndex> empty {};
  return empty;
}

CarrierProcessLP::CarrierProcessLP(const CarrierProcess& pprocess,
                                   const InputContext& ic)
    : CapacityBase(pprocess, ic, Element::class_name)
    , m_vcost_(ic, Element::class_name, id(), std::move(object().vcost))
    , m_capacity_factor_(
          ic, Element::class_name, id(), std::move(object().capacity_factor))
    , m_annual_fixed_cost_(
          ic, Element::class_name, id(), std::move(object().annual_fixed_cost))
    , m_capmin_(ic, Element::class_name, id(), std::move(object().capmin))
    , m_modes_(process_modes(object(), process_mode_limit(object(), ic)))
    , m_lossless_(ic.system_context().options().lossless())
{
  m_activity_cols_.resize(m_modes_);
}

bool CarrierProcessLP::is_built(const SystemContext& sc,
                                const StageLP& stage) const
{
  const auto& process = carrier_process();
  const auto node_active = [&](const ProcessFlow& flow)
  { return carrier_node_is_active(sc, flow.node_carrier, flow.node, stage); };
  return is_active(stage) && std::ranges::all_of(process.inputs, node_active)
      && std::ranges::all_of(process.outputs, node_active);
}

bool CarrierProcessLP::add_to_lp(SystemContext& sc,
                                 const ScenarioLP& scenario,
                                 const StageLP& stage,
                                 LinearProblem& lp)
{
  static constexpr auto ampl_name = Element::class_name.snake_case();
  static constexpr std::string_view cname = Element::class_name.full_name();

  const auto& process = carrier_process();

  // Cheap guards (validate_planning reports the same values up front;
  // these catch a Planning built in C++ or a file-backed schedule).
  if (const auto& life = process.lifetime;
      life && (std::isnan(*life) || *life <= 0.0))
  {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = "lifetime",
                .value = std::format("{}", *life),
                .expected = "> 0 years (unset or +inf = never retires)",
            });
  }
  const double cta = process.capacity_to_activity.value_or(1.0);
  if (!is_finite_positive(cta)) {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = "capacity_to_activity",
                .value = std::format("{}", cta),
                .expected = "finite, > 0",
            });
  }

  if (!CapacityBase::add_to_lp(sc, ampl_name, scenario, stage, lp)) [[unlikely]]
  {
    return false;
  }

  const auto node_active = [&](const ProcessFlow& flow)
  { return carrier_node_is_active(sc, flow.node_carrier, flow.node, stage); };
  // Out of service, or a node of a flow out of service: no activity in
  // this stage (no columns, nothing stamped) — as CarrierConverterLP.
  if (!is_active(stage) || !std::ranges::all_of(process.inputs, node_active)
      || !std::ranges::all_of(process.outputs, node_active))
  {
    return true;
  }

  sc.register_ampl_type_metadata(ampl_name, uid(), process.type);

  const auto stage_uid = stage.uid();
  auto&& [opt_capacity, capacity_col] = capacity_and_col(stage, lp);

  // Stage-level capacity terms, once per stage (the capacity columns are
  // shared by the scenarios of the cell, see CapacityObjectBase).
  if (scenario.is_first()) {
    // `capmin` above a finite capacity bound (relative tolerance):
    // the capainst column bound, or the fixed capacity.  An unset fixed
    // capacity is unbounded, so `capmin` holds trivially there.
    const auto above = [](double lo, double hi)
    { return lo > hi + (1e-9 * std::max(1.0, std::abs(hi))); };
    const auto capmin = m_capmin_.at(stage_uid);
    if (capmin && capacity_col) {
      const double uppb = lp.get_col_uppb(*capacity_col);
      if (uppb < LinearProblem::DblMax / 2 && above(*capmin, uppb)) {
        fail_lp(*this,
                scenario,
                stage,
                {
                    .field = "capmin",
                    .value = std::format("{}", *capmin),
                    .expected = "at most capmax",
                    .detail = std::format("capacity upper bound {}", uppb),
                });
      }
      lp.set_col_lowb(*capacity_col,
                      std::max(lp.get_col_lowb(*capacity_col), *capmin));
    } else if (capmin && opt_capacity
               && *opt_capacity < LinearProblem::DblMax / 2
               && above(*capmin, *opt_capacity))
    {
      fail_lp(*this,
              scenario,
              stage,
              {
                  .field = "capmin",
                  .value = std::format("{}", *capmin),
                  .expected = "at most the fixed capacity, or an expandable "
                              "process (expcap · expmod > 0)",
                  .detail = std::format("fixed capacity {}", *opt_capacity),
              });
    }
    if (const auto fixed_cost = m_annual_fixed_cost_.at(stage_uid)) {
      const auto scene_prob = sc.system().scene().probability_factor();
      const double per_unit = *fixed_cost
          * CostHelper::stage_ecost(stage, 1.0, scene_prob) / hours_per_year;
      if (capacity_col) {
        lp.col_at(*capacity_col).cost += per_unit;
      } else if (opt_capacity && *opt_capacity < LinearProblem::DblMax / 2) {
        lp.add_obj_constant(per_unit * *opt_capacity);
      }
    }
  }

  const bool bounded = capacity_col.has_value()
      || (opt_capacity && *opt_capacity < LinearProblem::DblMax / 2);
  const auto& blocks = stage.blocks();
  const auto st_key = std::tuple {scenario.uid(), stage_uid};

  std::vector<BIndexHolder<ColIndex>> acts(m_modes_);
  BIndexHolder<RowIndex> crows;
  for (auto& cols : acts) {
    map_reserve(cols, blocks.size());
  }

  for (const auto& block : blocks) {
    const auto buid = block.uid();
    const auto ctx = make_block_context(scenario.uid(), stage_uid, buid);
    // vcost is money (an import / purchase price, a VOM): 0 tCO₂-eq under
    // objective_mode = emissions, like Generator.gcost.
    const double cost_b = CostHelper::block_ecost(
        scenario,
        stage,
        block,
        reported_emission_cost(
            sc.options(), m_vcost_.at(stage_uid, buid).value_or(0.0), {}));
    const double cf = m_capacity_factor_.at(stage_uid, buid).value_or(1.0);
    const double avail = cf * cta;
    if (cf < 0.0 || cf > 1.0 || !std::isfinite(avail)) {
      fail_lp(*this,
              scenario,
              stage,
              {
                  .field = "capacity_factor",
                  .value = std::format("{}", cf),
                  .expected = "in [0, 1]",
                  .detail = std::format("available activity per unit of "
                                        "capacity {}",
                                        avail),
                  .block = value_of(buid),
              });
    }
    // One mode on a fixed capacity: the limit is the column bound.
    const bool col_bound = bounded && !capacity_col && m_modes_ == 1;
    const double uppb =
        col_bound ? avail * opt_capacity.value_or(0.0) : LinearProblem::DblMax;

    for (auto&& [slot, cols] : enumerate(acts)) {
      cols[buid] = lp.add_col(SparseCol {
          .lowb = 0.0,
          .uppb = uppb,
          .cost = cost_b,
          .class_name = cname,
          .variable_name = mode_activity_name(slot),
          .variable_uid = uid(),
          .context = ctx,
      });
    }

    // Capacity row in the Generator / CarrierConverter sense
    // (`avail · capainst − Σ_m act_m ≥ 0`, fixed: `−Σ_m act_m ≥
    // −avail · capacity`), so its dual is ≥ 0 — the value of one more
    // unit of activity rate in the block — with the same sign as the
    // capacity duals of the other expansion elements.
    if (bounded && !col_bound) {
      auto crow = SparseRow {
          .class_name = cname,
          .constraint_name = CapacityName,
          .variable_uid = uid(),
          .context = ctx,
      };
      for (const auto& cols : acts) {
        crow[cols.at(buid)] = -1.0;
      }
      if (capacity_col) {
        crow[*capacity_col] = avail;
        crows[buid] = lp.add_row(std::move(crow).greater_equal(0.0));
      } else {
        crows[buid] =
            lp.add_row(std::move(crow).greater_equal(-avail * *opt_capacity));
      }
    }
  }

  // OperatingMaps on this process (`indexed`, schedule-sliced `modes`)
  // give per-block ratios to the flows they bind; none in a case
  // without maps, so the stamps are the scalar `ratio` as before.
  std::vector<const OperatingMapLP*> maps;
  for (const auto& map : sc.elements<OperatingMapLP>()) {
    if (map.is_active(stage) && map.hosts(uid(), process.name)
        && map.has_block_ratios())
    {
      maps.push_back(&map);
    }
  }

  // Lossless mode: a one-input, one-output process that runs against an
  // earlier conversion returns exactly what that one took
  // (carrier_loop.hpp).  Not with an OperatingMap: the map gives the
  // ratios.
  CarrierLoop loop;
  if (m_lossless_ && maps.empty() && m_modes_ == 1 && process.inputs.size() == 1
      && process.outputs.size() == 1 && process.inputs.front().ratio > 0.0
      && process.outputs.front().ratio > 0.0)
  {
    const auto& in = process.inputs.front();
    const auto& ex = process.outputs.front();
    if (!m_loop_arc_) {
      m_loop_arc_ = CarrierArc {
          .from_carrier = in.node_carrier,
          .from = carrier_node_uid(sc, in.node_carrier, in.node),
          .to_carrier = ex.node_carrier,
          .to = carrier_node_uid(sc, ex.node_carrier, ex.node),
      };
    }
    loop.scan<CarrierConverterLP>(sc, scenario, stage, *m_loop_arc_, nullptr);
    loop.scan<CarrierProcessLP>(sc, scenario, stage, *m_loop_arc_, this);
  }
  const auto output_ratio = [&](const ProcessFlow& flow, BlockUid buid)
  {
    const auto rate = loop.return_rate(buid);
    return rate ? *rate * process.inputs.front().ratio : flow.ratio;
  };

  // Stamp the flows into their nodes' balance rows.
  const auto stamp =
      [&](const ProcessFlow& flow, bool output, std::size_t index, double sign)
  {
    const auto& brows = carrier_node_balance_rows(
        sc, flow.node_carrier, flow.node, scenario, stage);
    const auto& cols = acts.at(mode_slot(flow));
    const auto num_flows =
        output ? process.outputs.size() : process.inputs.size();
    for (const auto& block : blocks) {
      const auto buid = block.uid();
      double ratio = output ? output_ratio(flow, buid) : flow.ratio;
      for (const auto* map : maps) {
        auto r = map->flow_ratio(output, index, num_flows, stage_uid, buid);
        if (!r) {
          fail_lp(*this,
                  scenario,
                  stage,
                  {
                      .field = output ? "outputs" : "inputs",
                      .value = std::format(
                          "{}[{}]", output ? "outputs" : "inputs", index),
                      .expected = "a map state inside the table domain",
                      .detail = std::format("OperatingMap '{}': {}",
                                            map->operating_map().name,
                                            r.error()),
                      .block = value_of(buid),
                  });
        }
        if (*r) {
          ratio = **r;
        }
      }
      auto& brow = lp.row_at(brows.at(buid));
      brow[cols.at(buid)] += sign * ratio;
    }
  };
  for (auto&& [index, flow] : enumerate(process.inputs)) {
    stamp(flow, false, index, -1.0);
  }
  for (auto&& [index, flow] : enumerate(process.outputs)) {
    stamp(flow, true, index, +1.0);
  }

  if (m_loop_arc_ && maps.empty()) {
    auto& columns = m_loop_columns_[st_key];
    for (const auto& [buid, col] : acts.front()) {
      const CarrierLoopColumn own {
          .col = col,
          .input = process.inputs.front().ratio,
          .output = output_ratio(process.outputs.front(), buid),
      };
      columns[buid] = own;
      if (const auto fold = loop.fold(lp,
                                      buid,
                                      own,
                                      {
                                          .class_name = cname,
                                          .uid = uid(),
                                          .context = make_block_context(
                                              scenario.uid(), stage_uid, buid),
                                      }))
      {
        m_loop_folds_[st_key][buid] = *fold;
      }
    }
  }

  for (auto&& [uslot, cols] : enumerate(acts)) {
    const auto& stored = m_activity_cols_[uslot]
                             .insert_or_assign(st_key, std::move(cols))
                             .first->second;
    // Only modes 1..8 have an AMPL name in the attribute catalogue.
    if (uslot < ModeActivityNames.size()) {
      sc.add_ampl_variable(ampl_name,
                           uid(),
                           ModeActivityNames.at(uslot),
                           scenario,
                           stage,
                           stored);
    }
  }
  if (!crows.empty()) {
    m_capacity_rows_[st_key] = std::move(crows);
  }

  return true;
}

bool CarrierProcessLP::add_to_output(OutputContext& out) const
{
  static constexpr const auto& cname = Element::class_name;
  for (auto&& [slot, holder] : enumerate(m_activity_cols_)) {
    const auto name = mode_activity_name(slot);
    if (m_loop_arc_) {
      out.add_col_sol_values(
          cname.full_name(),
          name,
          id(),
          carrier_loop_solution([&](ColIndex c) { return out.primal(c); },
                                holder,
                                m_loop_folds_));
    } else {
      out.add_col_sol(cname, name, id(), holder);
    }
    out.add_col_cost(cname, name, id(), holder);
  }
  out.add_row_dual(cname, CapacityName, id(), m_capacity_rows_);
  return CapacityBase::add_to_output(out);
}

}  // namespace gtopt
