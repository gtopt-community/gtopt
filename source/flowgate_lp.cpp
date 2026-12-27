/**
 * @file      flowgate_lp.cpp
 * @brief     LP row of a Flowgate (joint limits on several line flows)
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cmath>
#include <cstddef>
#include <exception>
#include <format>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/cost_helper.hpp>
#include <gtopt/flowgate_lp.hpp>
#include <gtopt/input_context.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/warn_once.hpp>

namespace gtopt
{

FlowgateLP::FlowgateLP(const Flowgate& flowgate, const InputContext& ic)
    : ObjectLP<Flowgate>(flowgate, ic, Element::class_name)
    , min_flow_(ic, Element::class_name, id(), std::move(object().min_flow))
    , max_flow_(ic, Element::class_name, id(), std::move(object().max_flow))
{
  const auto& fg = this->flowgate();

  auto resolved = resolve_slack(std::format("Flowgate '{}'", fg.name),
                                {.mode = "penalty_mode", .cost = "penalty"},
                                fg.penalty_mode,
                                fg.penalty);
  if (!resolved.has_value()) {
    throw std::runtime_error(resolved.error());
  }
  slack_ = *resolved;

  if (!fg.coefficients.empty() && fg.coefficients.size() != fg.lines.size()) {
    throw std::runtime_error(std::format(
        "Flowgate '{}': {} coefficients for {} lines (give one per line, or "
        "none for 1 each)",
        fg.name,
        fg.coefficients.size(),
        fg.lines.size()));
  }

  // An unknown line is an error: without it the limit would hold for the
  // other lines only, which is a different (looser) constraint.
  lines_.reserve(fg.lines.size());
  for (std::size_t i = 0; i < fg.lines.size(); ++i) {
    const double coeff = fg.coefficients.empty() ? 1.0 : fg.coefficients[i];
    try {
      lines_.emplace_back(ic.element_index(LineLPSId {fg.lines[i]}), coeff);
    } catch (const std::exception&) {
      const auto& sid = fg.lines[i];
      throw std::runtime_error(
          std::format("Flowgate '{}': unknown line {}",
                      fg.name,
                      std::holds_alternative<Uid>(sid)
                          ? std::format("uid {}", std::get<Uid>(sid))
                          : std::format("'{}'", std::get<Name>(sid))));
    }
  }
}

bool FlowgateLP::add_to_lp(const SystemContext& sc,
                           const ScenarioLP& scenario,
                           const StageLP& stage,
                           LinearProblem& lp)
{
  if (!is_active(stage) || lines_.empty()) {
    return true;
  }

  static constexpr std::string_view cname = Element::class_name.full_name();
  static constexpr auto ampl_name = Element::class_name.snake_case();

  if (sc.options().use_single_bus()) {
    if (first_time_key(WarnKey {"flowgate_single_bus"})) {
      SPDLOG_WARN(
          "flowgate_array: with use_single_bus there are no line flows; the "
          "flowgate limits are not applied in this run or cascade level "
          "(first one: '{}').  Logged once.",
          flowgate().name);
    }
    return true;
  }

  const auto& blocks = stage.blocks();

  BIndexHolder<RowIndex> rows;
  BIndexHolder<ColIndex> pos_cols;
  BIndexHolder<ColIndex> neg_cols;
  BIndexHolder<std::vector<std::pair<ColIndex, double>>> flow;
  map_reserve(flow, blocks.size());

  for (const auto& block : blocks) {
    const auto buid = block.uid();

    // The flow columns of every member line, whichever its loss model
    // built; none for a line out of service in this stage.
    std::vector<std::pair<ColIndex, double>> terms;
    for (const auto& [index, coeff] : lines_) {
      for (const auto& [col, sign] :
           sc.element(index).signed_flow_terms(scenario, stage, buid))
      {
        terms.emplace_back(col, coeff * sign);
      }
    }

    const auto lo = min_flow_.optval(stage.uid(), buid);
    const auto up = max_flow_.optval(stage.uid(), buid);
    if (!std::isfinite(lo.value_or(0.0)) || !std::isfinite(up.value_or(0.0))) {
      throw std::runtime_error(
          std::format("Flowgate '{}': a limit is not a finite number at stage "
                      "uid={} block uid={}; leave the field out for no limit",
                      flowgate().name,
                      stage.uid(),
                      buid));
    }
    if (lo && up && *lo > *up) {
      throw std::runtime_error(std::format(
          "Flowgate '{}': min_flow = {:g} MW is above max_flow = {:g} MW at "
          "stage uid={} block uid={}",
          flowgate().name,
          *lo,
          *up,
          stage.uid(),
          buid));
    }

    if (terms.empty()) {
      // Every line is out of service: the flow is 0.
      if ((lo.value_or(0.0) > 0.0 || up.value_or(0.0) < 0.0)
          && first_time_key(WarnKey {"flowgate_no_line", uid()}))
      {
        SPDLOG_WARN(
            "Flowgate '{}': the limits [{:g}, {:g}] MW need a flow at stage "
            "uid={} block uid={}, but none of its lines is in service there; "
            "no row is built.  Logged once per flowgate.",
            flowgate().name,
            lo.value_or(-SparseRow::DblMax),
            up.value_or(SparseRow::DblMax),
            stage.uid(),
            buid);
      }
      continue;
    }

    if (lo || up) {
      const auto ctx = make_block_context(scenario.uid(), stage.uid(), buid);
      SparseRow row {
          .class_name = cname,
          .constraint_name = FlowName,
          .variable_uid = uid(),
          .context = ctx,
      };
      row.bound(lo.value_or(-SparseRow::DblMax),
                up.value_or(SparseRow::DblMax));
      for (const auto& [col, coeff] : terms) {
        row[col] += coeff;
      }

      if (slack_.is_soft()) {
        const auto add_slack = [&](std::string_view name)
        {
          return lp.add_col(SparseCol {
              .cost =
                  CostHelper::block_ecost(scenario, stage, block, slack_.cost),
              .class_name = cname,
              .variable_name = name,
              .variable_uid = uid(),
              .context = ctx,
          });
        };
        if (up) {
          const auto col = add_slack(SlackPosName);
          row[col] = -1.0;
          pos_cols[buid] = col;
        }
        if (lo) {
          const auto col = add_slack(SlackNegName);
          row[col] = 1.0;
          neg_cols[buid] = col;
        }
      }
      rows[buid] = lp.add_row(std::move(row));
    }
    flow[buid] = std::move(terms);
  }

  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  if (!flow.empty()) {
    sc.add_ampl_variable(ampl_name, uid(), FlowName, scenario, stage, flow);
    flow_terms_[st_key] = std::move(flow);
  }
  if (!rows.empty()) {
    flow_rows_[st_key] = std::move(rows);
  }
  if (!pos_cols.empty()) {
    sc.add_ampl_variable(
        ampl_name, uid(), SlackPosName, scenario, stage, pos_cols);
    slack_pos_cols_[st_key] = std::move(pos_cols);
  }
  if (!neg_cols.empty()) {
    sc.add_ampl_variable(
        ampl_name, uid(), SlackNegName, scenario, stage, neg_cols);
    slack_neg_cols_[st_key] = std::move(neg_cols);
  }
  return true;
}

bool FlowgateLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto pid = id();

  STBIndexHolder<double> flow_sol;
  for (const auto& [st_key, block_terms] : flow_terms_) {
    auto& dst = flow_sol[st_key];
    map_reserve(dst, block_terms.size());
    for (const auto& [buid, terms] : block_terms) {
      double value = 0.0;
      for (const auto& [col, coeff] : terms) {
        value += coeff * out.primal(col);
      }
      dst[buid] = value;
    }
  }
  out.add_col_sol_values(cname, FlowName, pid, flow_sol);
  out.add_row_dual(cname, FlowName, pid, flow_rows_);

  if (!slack_pos_cols_.empty()) {
    out.add_col_sol(cname, SlackPosName, pid, slack_pos_cols_);
    out.add_col_cost(cname, SlackPosName, pid, slack_pos_cols_);
  }
  if (!slack_neg_cols_.empty()) {
    out.add_col_sol(cname, SlackNegName, pid, slack_neg_cols_);
    out.add_col_cost(cname, SlackNegName, pid, slack_neg_cols_);
  }
  return true;
}

}  // namespace gtopt
