/**
 * @file      inflow_bound_rule.cpp
 * @brief     Inflow-driven (hydrology-dependent) bound rules
 * @date      Sun Dec  6 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * See inflow_bound_rule.hpp for the semantics and the
 * non-anticipativity / convexity argument.
 */

#include <algorithm>
#include <format>
#include <optional>
#include <stdexcept>
#include <utility>

#include <gtopt/flow_lp.hpp>
#include <gtopt/inflow_bound_rule.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

void check_inflow_rule_shape(const RightBoundRule& rule, std::string_view owner)
{
  if (rule.axis != BoundRuleAxis::inflow) {
    throw std::invalid_argument(std::format(
        "{}: fmin_rule requires axis = \"inflow\" (got \"{}\"); volume / "
        "month rules belong in FlowRight.bound_rule",
        owner,
        enum_name(rule.axis)));
  }
  if (rule.flows.empty()) {
    throw std::invalid_argument(std::format(
        "{}: fmin_rule with axis = \"inflow\" needs a non-empty \"flows\" "
        "list (the Flows whose same-stage discharge drives the rule)",
        owner));
  }
  if (!std::ranges::is_sorted(rule.segments, {}, &RightBoundSegment::volume)) {
    throw std::invalid_argument(std::format(
        "{}: fmin_rule segments must be sorted ascending by their inflow "
        "breakpoint (\"volume\" field)",
        owner));
  }
  for (const auto& seg : rule.segments) {
    for (auto it = seg.months.begin(); it != seg.months.end(); ++it) {
      if (std::ranges::find(seg.months.begin(), it, *it) != it) {
        throw std::invalid_argument(std::format(
            "{}: fmin_rule segment at breakpoint {} lists month '{}' more "
            "than once",
            owner,
            seg.volume,
            enum_name(*it)));
      }
    }
  }
}

InflowRuleSource::InflowRuleSource(const SystemContext& sc,
                                   RightBoundRule rule,
                                   std::string owner)
    : m_rule_(std::move(rule))
    , m_owner_(std::move(owner))
{
  check_inflow_rule_shape(m_rule_, m_owner_);

  const auto& all_flows = sc.elements<FlowLP>();
  m_flow_pos_.reserve(m_rule_.flows.size());
  for (const auto& sid : m_rule_.flows) {
    const FlowLP* flow = nullptr;
    try {
      flow = &sc.element<FlowLP>(FlowLPSId {sid});
    } catch (const std::exception& /*ex*/) {
      throw std::invalid_argument(std::format(
          "{}: fmin_rule references an unknown Flow '{}'",
          m_owner_,
          std::holds_alternative<Uid>(sid) ? std::to_string(std::get<Uid>(sid))
                                           : std::get<Name>(sid)));
    }
    if (flow->flow().inflow_model.has_value()) {
      // An AR inflow is an LP variable driven by the lagged-inflow state:
      // the rule would be a (capped => non-convex) function of the state
      // and the Benders cuts of the phase would be invalid.
      throw std::invalid_argument(std::format(
          "{}: fmin_rule references Flow {} which has an inflow_model (AR "
          "state-dependent inflow).  An inflow-driven bound is only valid "
          "on exogenous (bound-pinned) inflows; remove the inflow_model or "
          "the rule",
          m_owner_,
          flow->uid()));
    }
    if (flow->is_priced()) {
      // A priced Flow (`fcost`) is the decision band [0, discharge]
      // (#1161), not an exogenous inflow: its column's lower
      // bound (what `values_from_lp` reads) is 0, not the inflow.
      throw std::invalid_argument(std::format(
          "{}: fmin_rule references Flow {} which has an fcost (a priced "
          "inflow slack, a decision variable).  An inflow-driven bound is "
          "only valid on exogenous (bound-pinned) inflows; remove the fcost "
          "or the Flow from the rule",
          m_owner_,
          flow->uid()));
    }
    m_flow_pos_.push_back(static_cast<std::size_t>(flow - all_flows.data()));
  }
}

auto InflowRuleSource::evaluate(const StageLP& stage,
                                const BIndexHolder<double>& inflow) const
    -> BIndexHolder<double>
{
  BIndexHolder<double> out;
  // `months` filter: a stage whose month has no segment leaves the rule
  // inactive there — an EMPTY result, so the element keeps its own fmin.
  std::optional<MonthType> month;
  if (rule_has_months(m_rule_)) {
    month = stage.month();
    if (!month.has_value()) {
      throw std::invalid_argument(std::format(
          "{}: fmin_rule segments with a \"months\" filter need every stage "
          "to carry a calendar month, but stage {} has none",
          m_owner_,
          stage.uid()));
    }
    if (std::ranges::none_of(m_rule_.segments,
                             [&month](const RightBoundSegment& seg)
                             { return segment_in_month(seg, *month); }))
    {
      return out;
    }
  }
  const auto eval = [&](double q) -> double
  {
    return month.has_value()
        ? evaluate_bound_rule_in_month(m_rule_, q, month).value_or(0.0)
        : evaluate_bound_rule(m_rule_, q);
  };
  map_reserve(out, stage.blocks().size());
  if (m_rule_.aggregate == InflowAggregate::stage_mean) {
    const double stage_dur = stage.duration();
    double mean = 0.0;
    for (const auto& block : stage.blocks()) {
      const auto it = inflow.find(block.uid());
      const double q = it != inflow.end() ? it->second : 0.0;
      mean += stage_dur > 0.0 ? (block.duration() / stage_dur) * q : 0.0;
    }
    const double v = eval(mean);
    for (const auto& block : stage.blocks()) {
      out[block.uid()] = v;
    }
    return out;
  }
  for (const auto& block : stage.blocks()) {
    const auto it = inflow.find(block.uid());
    const double q = it != inflow.end() ? it->second : 0.0;
    out[block.uid()] = eval(q);
  }
  return out;
}

auto InflowRuleSource::values_from_schedule(const SystemContext& sc,
                                            const ScenarioLP& scenario,
                                            const StageLP& stage) const
    -> BIndexHolder<double>
{
  const auto& flows = sc.elements<FlowLP>();
  BIndexHolder<double> inflow;
  map_reserve(inflow, stage.blocks().size());
  for (const auto& block : stage.blocks()) {
    double q = 0.0;
    for (const auto pos : m_flow_pos_) {
      const auto& flow = flows[pos];
      if (!flow.is_active(stage)) {
        continue;  // out of service: contributes no inflow
      }
      const auto d =
          flow.aperture_value(scenario.uid(), stage.uid(), block.uid());
      if (!d.has_value()) {
        throw std::invalid_argument(std::format(
            "{}: fmin_rule Flow {} has no discharge at (scenario {}, stage "
            "{}, block {}); an inflow-driven rule needs an exogenous "
            "inflow in every block",
            m_owner_,
            flow.uid(),
            scenario.uid(),
            stage.uid(),
            block.uid()));
      }
      q += *d;
    }
    inflow[block.uid()] = q;
  }
  return evaluate(stage, inflow);
}

auto InflowRuleSource::terms(std::span<const FlowLP> flows,
                             const ScenarioLP& scenario,
                             const StageLP& stage) const -> InflowTerms
{
  InflowTerms out;
  map_reserve(out, stage.blocks().size());
  for (const auto& block : stage.blocks()) {
    InflowTerm term;
    for (const auto pos : m_flow_pos_) {
      if (pos >= flows.size()) {
        continue;  // collection not resident: caller guarantees it is
      }
      const auto& flow = flows[pos];
      if (!flow.is_active(stage)) {
        continue;
      }
      if (const auto col = flow.lookup_flow_col(scenario, stage, block.uid())) {
        term.cols.push_back(*col);
      } else {
        // No column (folded by lp_reduction): the schedule constant.
        term.constant +=
            flow.aperture_value(scenario.uid(), stage.uid(), block.uid())
                .value_or(0.0);
      }
    }
    out[block.uid()] = std::move(term);
  }
  return out;
}

auto InflowRuleSource::values_from_lp(const InflowTerms& terms,
                                      const LinearInterface& li,
                                      const StageLP& stage) const
    -> BIndexHolder<double>
{
  const auto low = li.get_col_low();
  BIndexHolder<double> inflow;
  map_reserve(inflow, terms.size());
  for (const auto& [buid, term] : terms) {
    double q = term.constant;
    for (const auto& col : term.cols) {
      // A plain Flow column is pinned (lb = ub = discharge); its lower
      // bound IS the realized inflow of this LP (scenario / aperture /
      // sampled realization).
      q += low[col];
    }
    inflow[buid] = q;
  }
  return evaluate(stage, inflow);
}

}  // namespace gtopt
