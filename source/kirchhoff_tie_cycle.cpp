/**
 * @file      kirchhoff_tie_cycle.cpp
 * @brief Cycles of zero-impedance ties: split rows 
 * @date      2026-12-10
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * See kirchhoff_tie_cycle.hpp.
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <ranges>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <gtopt/ac_network.hpp>
#include <gtopt/constraint_names.hpp>
#include <gtopt/kirchhoff_cycle_basis.hpp>
#include <gtopt/kirchhoff_tie_cycle.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/utils.hpp>

namespace gtopt::kirchhoff::tie_cycle
{

namespace
{

/// One tie that may circulate: its signed flow column and rating
/// (`+inf` when unbounded) per block, its reactive flow column per
/// block (LinDistFlow; empty otherwise).
struct TieEdge
{
  const LineLP* line {nullptr};
  std::vector<ColIndex> flow {};
  std::vector<double> rating {};
  std::vector<ColIndex> qflow {};
};

/// The signed flow column of @p line at @p buid: the `flows` column
/// (`tangent_signed_flow`), else the `flowp` column of a lossless line
/// (no `flown`, no segments).  nullopt for a two-column (lossy) flow.
[[nodiscard]] std::optional<ColIndex> signed_flow_col(
    const LineLP& line,
    const ScenarioLP& scenario,
    const StageLP& stage,
    BlockUid buid)
{
  if (const auto& m = line.flows_cols_at(scenario, stage); m.contains(buid)) {
    return m.at(buid);
  }
  if (line.flown_cols_at(scenario, stage).contains(buid)
      || line.flowp_seg_cols_at(scenario, stage).contains(buid)
      || line.flown_seg_cols_at(scenario, stage).contains(buid))
  {
    return std::nullopt;
  }
  if (const auto& m = line.flowp_cols_at(scenario, stage); m.contains(buid)) {
    return m.at(buid);
  }
  return std::nullopt;
}

/// The tie edge of @p line, or nullopt when the line is not a tie that
/// circulates for free (see the file comment).
[[nodiscard]] std::optional<TieEdge> resolve_tie(const SystemContext& sc,
                                                 const ScenarioLP& scenario,
                                                 const StageLP& stage,
                                                 const LinearProblem& lp,
                                                 const LineLP& line)
{
  const auto& opts = sc.options();
  if (line.is_loop() || !line.is_built(sc, stage) || line.expansion_marked()
      || line.effective_flow_direction(sc) == line_direction::Verdict::dead_end)
  {
    return std::nullopt;
  }
  const auto& bus_a = sc.element<BusLP>(line.bus_a_sid()).bus();
  const auto& bus_b = sc.element<BusLP>(line.bus_b_sid()).bus();
  const bool ldf = opts.ldf_branch(bus_a, bus_b);
  // A Kirchhoff tie only means "zero impedance" when KVL is on; the
  // transport model has no angle coupling at all.
  if (!ldf && !opts.use_kirchhoff()) {
    return std::nullopt;
  }
  if (!acpf::is_lp_tie(line, stage, opts, bus_a, bus_b)) {
    return std::nullopt;
  }

  const auto& blocks = stage.blocks();
  const double inf = std::min(lp.infinity(), LinearProblem::DblMax / 2);
  const auto& qcols = line.qflow_cols_at(scenario, stage);
  TieEdge edge {.line = &line};
  edge.flow.reserve(blocks.size());
  edge.rating.reserve(blocks.size());
  for (const auto& block : blocks) {
    const auto col = signed_flow_col(line, scenario, stage, block.uid());
    if (!col) {
      return std::nullopt;
    }
    const double up = lp.get_col_uppb(*col);
    const double lo = lp.get_col_lowb(*col);
    const bool up_inf = !(up < inf);
    const bool lo_inf = !(-lo < inf);
    if (up_inf != lo_inf) {
      return std::nullopt;  // one-sided rating: not a proportional split
    }
    const double rating = up_inf ? std::numeric_limits<double>::infinity() : up;
    if (!up_inf && std::abs(up + lo) > 1e-9 * std::max(1.0, std::abs(up))) {
      return std::nullopt;  // asymmetric rating
    }
    edge.flow.push_back(*col);
    edge.rating.push_back(rating);
    if (!qcols.empty()) {
      const auto it = qcols.find(block.uid());
      if (it == qcols.end()) {
        return std::nullopt;
      }
      edge.qflow.push_back(it->second);
    }
  }
  return edge;
}

}  // namespace

TieCycleReport add_split_rows(const SystemContext& sc,
                              const ScenarioLP& scenario,
                              const StageLP& stage,
                              LinearProblem& lp,
                              const Collection<BusLP>& buses,
                              const Collection<LineLP>& lines,
                              const std::vector<bool>& switchable)
{
  TieCycleReport report;
  const auto& opts = sc.options();
  if (opts.use_single_bus() || !stage.is_active() || stage.blocks().empty()) {
    return report;
  }
  const auto& line_elements = lines.elements();

  std::vector<TieEdge> ties;
  std::vector<cycle_basis::Edge> edges;
  for (std::size_t li = 0; li < line_elements.size(); ++li) {
    if (li < switchable.size() && switchable[li]) {
      continue;
    }
    auto tie = resolve_tie(sc, scenario, stage, lp, line_elements[li]);
    if (!tie) {
      continue;
    }
    const auto& line = line_elements[li];
    edges.push_back({
        .line_index = ties.size(),
        .bus_a = to_size(buses.element_index(line.bus_a_sid())),
        .bus_b = to_size(buses.element_index(line.bus_b_sid())),
    });
    ties.push_back(std::move(*tie));
  }
  if (edges.size() < 2) {
    return report;
  }

  const auto cycles =
      cycle_basis::build_fundamental_cycles(buses.elements().size(), edges);
  if (cycles.empty()) {
    return report;
  }
  report.cycles.reserve(cycles.size());
  for (const auto& cycle : cycles) {
    report.cycles.push_back(
        cycle
        | std::views::transform(
            [&](const cycle_basis::CycleEdge& ce)
            { return std::string {ties[ce.line_index].line->line().name}; })
        | std::ranges::to<std::vector>());
  }
  if (opts.tie_cycle_mode() != TieCycleMode::split) {
    return report;
  }

  const auto& blocks = stage.blocks();
  for (const auto& cycle : cycles) {
    // the closing tie names the row (unique per stage)
    const auto row_uid = ties[cycle.back().line_index].line->uid();
    for (std::size_t bi = 0; bi < blocks.size(); ++bi) {
      // weights 1 / w_e normalised by the smallest rating; equal weights
      // when a rating is unbounded.  A tie rated 0 carries no flow: the
      // rest of the cycle is a path, nothing circulates.
      double w_min = std::numeric_limits<double>::infinity();
      bool all_finite = true;
      bool zero = false;
      for (const auto& ce : cycle) {
        const double w = ties[ce.line_index].rating[bi];
        all_finite = all_finite && std::isfinite(w);
        zero = zero || w <= 0.0;
        w_min = std::min(w_min, w);
      }
      if (zero) {
        continue;
      }
      const auto coef = [&](const cycle_basis::CycleEdge& ce)
      {
        const double w = ties[ce.line_index].rating[bi];
        return ce.sign * (all_finite ? w_min / w : 1.0);
      };
      const auto ctx =
          make_block_context(scenario.uid(), stage.uid(), blocks[bi].uid());
      SparseRow prow {
          .class_name = kirchhoff_class_name,
          .constraint_name = kirchhoff_tie_split_constraint_name,
          .variable_uid = row_uid,
          .context = ctx,
      };
      bool has_q = true;
      for (const auto& ce : cycle) {
        prow[ties[ce.line_index].flow[bi]] += coef(ce);
        has_q = has_q && !ties[ce.line_index].qflow.empty();
      }
      prow.equal(0.0);
      std::ignore = lp.add_row(std::move(prow));
      ++report.rows;
      if (has_q) {
        SparseRow qrow {
            .class_name = kirchhoff_class_name,
            .constraint_name = kirchhoff_tie_split_q_constraint_name,
            .variable_uid = row_uid,
            .context = ctx,
        };
        for (const auto& ce : cycle) {
          qrow[ties[ce.line_index].qflow[bi]] += coef(ce);
        }
        qrow.equal(0.0);
        std::ignore = lp.add_row(std::move(qrow));
        ++report.rows;
      }
    }
  }
  return report;
}

void log_report(const TieCycleReport& report, bool split, const StageLP& stage)
{
  if (report.cycles.empty()) {
    return;
  }
  constexpr std::size_t max_listed = 10;
  std::string listing;
  for (const auto& [i, cycle] : enumerate(report.cycles)) {
    if (i >= max_listed) {
      listing += ", ...";
      break;
    }
    listing += std::format("{}[{}]",
                           i == 0 ? "" : ", ",
                           std::ranges::to<std::string>(std::views::join_with(
                               cycle, std::string_view {" + "})));
  }
  if (split) {
    SPDLOG_INFO(
        "  Zero-impedance tie cycles (tie_cycle_mode=split): {} cycle(s) at "
        "stage {}, {} split row(s) — tie flows shared by rating, no "
        "circulation: {}",
        report.cycles.size(),
        stage.uid(),
        report.rows,
        listing);
  } else {
    SPDLOG_WARN(
        "  Zero-impedance tie cycles (tie_cycle_mode=keep): {} cycle(s) at "
        "stage {} admit a free circulating flow (degenerate LP; reported "
        "tie flows are arbitrary; tie_cycle_mode=split removes it): {}",
        report.cycles.size(),
        stage.uid(),
        listing);
  }
}

}  // namespace gtopt::kirchhoff::tie_cycle
