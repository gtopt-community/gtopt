/**
 * @file      flow_ramp_lp.cpp
 * @brief     LP rows of a FlowRamp (hydro outflow ramp / daily band)
 * @date      Mon Dec 21 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cmath>
#include <format>
#include <optional>
#include <tuple>
#include <vector>

#include <gtopt/cost_helper.hpp>
#include <gtopt/flow_ramp_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/simulation_lp.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/warn_once.hpp>

namespace gtopt
{

const StageLP* FlowRampRows::linked_prev_stage(const SystemContext& sc,
                                               const StageLP& stage) noexcept
{
  const auto [prev, prev_phase] = sc.simulation().prev_stage(stage);
  if (prev == nullptr || prev_phase != nullptr || !prev->is_chronological()) {
    return nullptr;  // horizon start, phase boundary or block stage
  }
  return prev;
}

bool FlowRampRows::is_horizon_start(const SystemContext& sc,
                                    const StageLP& stage) noexcept
{
  return sc.simulation().prev_stage(stage).first == nullptr;
}

namespace
{

/// One block of the cell, in block order.  No column = no flow (the
/// owner elided a block that cannot pass water): q_b = 0.
struct FlowRampNode
{
  const BlockLP* block {nullptr};
  std::optional<ColIndex> col {};
  double dt {0.0};  ///< real block length [h]
  double t0 {0.0};  ///< real start time from the stage start [h]
};

}  // namespace

int FlowRampRows::add_to_lp(const SystemContext& sc,
                            const ScenarioLP& scenario,
                            const StageLP& stage,
                            LinearProblem& lp,
                            const FlowRamp& ramp,
                            const FlowRampOwner& owner,
                            const BIndexHolder<ColIndex>& cols,
                            const BIndexHolder<ColIndex>* prev_cols)
{
  if (!ramp.has_limits() || !sc.options().use_flow_ramp() || cols.empty()) {
    return 0;
  }
  const auto cname = owner.class_name.full_name();
  if (!stage.is_chronological()) {
    // A load-duration (block) stage has no block order: a ramp between
    // its blocks has no meaning.
    if (first_time_key(std::format("{}:{}:flow_ramp_block", cname, owner.uid)))
    {
      SPDLOG_INFO(
          "{} uid={}: flow_ramp ignored on non-chronological stages "
          "(no block order)",
          cname,
          owner.uid);
    }
    return 0;
  }

  // Cell nodes in block order.  A block without a flow column is a zero
  // flow, not a gap: the next block ramps from 0.
  std::vector<FlowRampNode> nodes;
  nodes.reserve(stage.blocks().size());
  {
    double clock = 0.0;
    for (const auto& block : stage.blocks()) {
      const double dt = stage.real_duration(block);
      nodes.push_back({
          .block = &block,
          .col = get_optvalue(cols, block.uid()),
          .dt = dt,
          .t0 = clock,
      });
      clock += dt;
    }
  }

  const bool soft = ramp.is_soft();
  const double energy_factor = ramp.energy_factor.value_or(owner.energy_factor);
  // Energy value of the water: VOLL [$/MWh] × MW per m³/s.  A system
  // without any curtailment price falls back to the default VOLL (a free
  // slack would switch the limit off).
  const double system_voll = sc.options().system_voll();
  const double default_voll = PlanningOptionsLP::default_demand_fail_cost;
  const double voll = system_voll > 0.0 ? system_voll : default_voll;
  const double penalty = ramp.penalty.value_or(voll * energy_factor);

  const auto ctx = [&](const BlockLP& block)
  { return make_block_context(scenario.uid(), stage.uid(), block.uid()); };
  const auto add_slack = [&](std::string_view name, const BlockLP& block)
  {
    return lp.add_col({
        .lowb = 0.0,
        .uppb = LinearProblem::DblMax,
        .cost = CostHelper::block_ecost(scenario, stage, block, penalty),
        .class_name = cname,
        .variable_name = name,
        .variable_uid = owner.uid,
        .context = ctx(block),
    });
  };

  int nrows = 0;
  BIndexHolder<RowIndex> up_rows;
  BIndexHolder<RowIndex> dn_rows;
  BIndexHolder<ColIndex> up_slack;
  BIndexHolder<ColIndex> dn_slack;

  // ── Per-block ramp rows ─────────────────────────────────────────────
  // The predecessor of a block: a column, or a constant flow when there
  // is none (elided block: 0; horizon start: initial_flow).
  struct Previous
  {
    std::optional<ColIndex> col {};
    double value {0.0};
  };
  std::optional<Previous> previous;
  if (stage.is_periodic() && nodes.size() >= 2) {
    previous = Previous {.col = nodes.back().col};
  } else if (const auto* prev_stage = linked_prev_stage(sc, stage)) {
    // An owner out of service in the previous stage has no column at all
    // there: its first block back in service is free.
    if (prev_cols != nullptr && !prev_cols->empty()) {
      previous = Previous {
          .col = get_optvalue(*prev_cols, prev_stage->blocks().back().uid()),
      };
    }
  } else if (is_horizon_start(sc, stage)) {
    if (const auto q0 = ramp.initial_flow) {
      previous = Previous {.value = *q0};
    }
  }

  const auto add_ramp =
      [&](const FlowRampNode& node, const Previous& prev, bool up, double rate)
  {
    if (!node.col && !prev.col) {
      return;  // two constants: no unknown to bind
    }
    // up: q_b − q_prev ≤ R·Δh  ;  down: q_prev − q_b ≤ R·Δh.  A constant
    // predecessor moves to the right-hand side.
    const double sign = up ? 1.0 : -1.0;
    auto row =
        SparseRow {
            .class_name = cname,
            .constraint_name = up ? RampUpName : RampDownName,
            .variable_uid = owner.uid,
            .context = ctx(*node.block),
        }
            .less_equal((rate * node.dt) + (sign * prev.value));
    if (node.col) {
      row[*node.col] = sign;
    }
    if (prev.col) {
      row[*prev.col] = -sign;
    }
    const auto buid = node.block->uid();
    if (soft) {
      const auto s =
          add_slack(up ? RampUpSlackName : RampDownSlackName, *node.block);
      row[s] = -1.0;
      (up ? up_slack : dn_slack)[buid] = s;
    }
    (up ? up_rows : dn_rows)[buid] = lp.add_row(std::move(row));
    ++nrows;
  };

  for (const auto& node : nodes) {
    if (previous) {
      if (const auto rate = ramp.ramp_up) {
        add_ramp(node, *previous, true, *rate);
      }
      if (const auto rate = ramp.ramp_down) {
        add_ramp(node, *previous, false, *rate);
      }
    }
    previous = Previous {.col = node.col};
  }

  // ── Daily band ──────────────────────────────────────────────────────
  // Day d = floor((stage start hour + block start) / 24).
  BIndexHolder<RowIndex> band_rows;
  BIndexHolder<ColIndex> band_max;
  BIndexHolder<ColIndex> band_min;
  BIndexHolder<ColIndex> band_slack;
  if (ramp.daily_band.has_value()) {
    const double band_limit = *ramp.daily_band;
    const double start_hour = stage.start_hour();
    size_t k = 0;
    while (k < nodes.size()) {
      const auto day = std::floor((start_hour + nodes[k].t0) / 24.0);
      size_t end = k;
      while (end < nodes.size()
             && std::floor((start_hour + nodes[end].t0) / 24.0) == day)
      {
        ++end;
      }
      const auto& first = *nodes[k].block;
      const auto fuid = first.uid();
      const auto mx = lp.add_col({
          .lowb = -LinearProblem::DblMax,
          .uppb = LinearProblem::DblMax,
          .class_name = cname,
          .variable_name = BandMaxName,
          .variable_uid = owner.uid,
          .context = ctx(first),
      });
      const auto mn = lp.add_col({
          .lowb = -LinearProblem::DblMax,
          .uppb = LinearProblem::DblMax,
          .class_name = cname,
          .variable_name = BandMinName,
          .variable_uid = owner.uid,
          .context = ctx(first),
      });
      for (size_t j = k; j < end; ++j) {
        auto rmax =
            SparseRow {
                .class_name = cname,
                .constraint_name = BandMaxName,
                .variable_uid = owner.uid,
                .context = ctx(*nodes[j].block),
            }
                .less_equal(0.0);
        if (const auto col = nodes[j].col) {
          rmax[*col] = 1.0;
        }
        rmax[mx] = -1.0;
        std::ignore = lp.add_row(std::move(rmax));
        auto rmin =
            SparseRow {
                .class_name = cname,
                .constraint_name = BandMinName,
                .variable_uid = owner.uid,
                .context = ctx(*nodes[j].block),
            }
                .greater_equal(0.0);
        if (const auto col = nodes[j].col) {
          rmin[*col] = 1.0;
        }
        rmin[mn] = -1.0;
        std::ignore = lp.add_row(std::move(rmin));
        nrows += 2;
      }
      auto band =
          SparseRow {
              .class_name = cname,
              .constraint_name = BandName,
              .variable_uid = owner.uid,
              .context = ctx(first),
          }
              .less_equal(band_limit);
      band[mx] = 1.0;
      band[mn] = -1.0;
      if (soft) {
        // The violation [m³/s] is held over the whole day: priced on
        // every block of the day.
        double cost = 0.0;
        for (size_t j = k; j < end; ++j) {
          cost += CostHelper::block_ecost(
              scenario, stage, *nodes[j].block, penalty);
        }
        const auto s = lp.add_col({
            .lowb = 0.0,
            .uppb = LinearProblem::DblMax,
            .cost = cost,
            .class_name = cname,
            .variable_name = BandSlackName,
            .variable_uid = owner.uid,
            .context = ctx(first),
        });
        band[s] = -1.0;
        band_slack[fuid] = s;
      }
      band_rows[fuid] = lp.add_row(std::move(band));
      band_max[fuid] = mx;
      band_min[fuid] = mn;
      ++nrows;
      k = end;
    }
  }

  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  const auto store = [&st_key](auto& holder, auto&& inner)
  {
    if (!inner.empty()) {
      holder[st_key] = std::forward<decltype(inner)>(inner);
    }
  };
  store(m_up_rows_, std::move(up_rows));
  store(m_dn_rows_, std::move(dn_rows));
  store(m_up_slack_, std::move(up_slack));
  store(m_dn_slack_, std::move(dn_slack));
  store(m_band_rows_, std::move(band_rows));
  store(m_band_max_cols_, std::move(band_max));
  store(m_band_min_cols_, std::move(band_min));
  store(m_band_slack_, std::move(band_slack));
  return nrows;
}

void FlowRampRows::add_to_output(OutputContext& out,
                                 std::string_view cname,
                                 const Id& pid) const
{
  out.add_row_dual(cname, RampUpName, pid, m_up_rows_);
  out.add_row_dual(cname, RampDownName, pid, m_dn_rows_);
  out.add_col_sol(cname, RampUpSlackName, pid, m_up_slack_);
  out.add_col_sol(cname, RampDownSlackName, pid, m_dn_slack_);
  out.add_row_dual(cname, BandName, pid, m_band_rows_);
  out.add_col_sol(cname, BandMaxName, pid, m_band_max_cols_);
  out.add_col_sol(cname, BandMinName, pid, m_band_min_cols_);
  out.add_col_sol(cname, BandSlackName, pid, m_band_slack_);
}

}  // namespace gtopt
