/**
 * @file      fuel_group_lp.cpp
 * @brief     LP rows of a FuelGroup (daily cap on several fuels)
 * @date      2026-12-26
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cstddef>
#include <exception>
#include <format>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <variant>

#include <gtopt/day_cap_lp.hpp>
#include <gtopt/fuel_group_lp.hpp>
#include <gtopt/input_context.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>

namespace gtopt
{

FuelGroupLP::FuelGroupLP(const FuelGroup& group, const InputContext& ic)
    : ObjectLP<FuelGroup>(group, ic, Element::class_name)
    , max_offtake_day_(
          ic, Element::class_name, id(), std::move(object().max_offtake_day))
    , max_offtake_day_cost_(ic,
                            Element::class_name,
                            id(),
                            std::move(object().max_offtake_day_cost))
{
  const auto& fg = fuel_group();
  if (!fg.coefficients.empty() && fg.coefficients.size() != fg.fuels.size()) {
    throw std::runtime_error(std::format(
        "FuelGroup '{}': {} coefficients for {} fuels (give one per fuel, or "
        "none for 1 each)",
        fg.name,
        fg.coefficients.size(),
        fg.fuels.size()));
  }

  // An unknown fuel is an error: without it the cap would hold for the
  // other fuels only, which is a different (looser) constraint.
  fuels_.reserve(fg.fuels.size());
  for (std::size_t i = 0; i < fg.fuels.size(); ++i) {
    const double coeff = fg.coefficients.empty() ? 1.0 : fg.coefficients[i];
    try {
      fuels_.emplace_back(ic.element_index(FuelLPSId {fg.fuels[i]}), coeff);
    } catch (const std::exception&) {
      const auto& sid = fg.fuels[i];
      throw std::runtime_error(
          std::format("FuelGroup '{}': unknown fuel {}",
                      fg.name,
                      std::holds_alternative<Uid>(sid)
                          ? std::format("uid {}", std::get<Uid>(sid))
                          : std::format("'{}'", std::get<Name>(sid))));
    }
  }
}

bool FuelGroupLP::add_to_lp(const SystemContext& sc,
                            const ScenarioLP& scenario,
                            const StageLP& stage,
                            LinearProblem& lp)
{
  if (!is_active(stage) || stage.blocks().empty()) {
    return true;
  }

  BurnLegs burn;
  for (const auto& [index, coeff] : fuels_) {
    const auto& fuel = sc.element(index);
    if (!fuel.is_active(stage)) {
      continue;
    }
    for (const auto& [buid, legs] : fuel.burn_legs(sc, scenario, stage)) {
      auto& dst = burn[buid];
      for (const auto& [col, coef] : legs) {
        dst.emplace_back(col, coeff * coef);
      }
    }
  }
  if (burn.empty()) {
    return true;  // no active generator burns these fuels here
  }

  sc.add_ampl_variable(Element::class_name.snake_case(),
                       uid(),
                       OfftakeName,
                       scenario,
                       stage,
                       burn);

  if (!max_offtake_day_.has_value()) {
    return true;
  }
  auto [rows, slacks] = add_day_cap_rows(
      {
          .class_name = Element::class_name.full_name(),
          .row_name = MaxOfftakeDayName,
          .slack_name = MaxOfftakeDaySlackName,
          .uid = uid(),
          .day_start = fuel_group().offtake_day_start_hour.value_or(0.0),
          .cost = param_max_offtake_day_cost(stage.uid()).value_or(0.0),
      },
      max_offtake_day_,
      scenario,
      stage,
      burn,
      lp);

  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  if (!rows.empty()) {
    max_offtake_day_rows_[st_key] = std::move(rows);
  }
  if (!slacks.empty()) {
    max_offtake_day_slack_cols_[st_key] = std::move(slacks);
  }
  return true;
}

bool FuelGroupLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto pid = id();

  if (!max_offtake_day_rows_.empty()) {
    out.add_row_dual(cname, MaxOfftakeDayName, pid, max_offtake_day_rows_);
  }
  if (!max_offtake_day_slack_cols_.empty()) {
    out.add_col_sol(
        cname, MaxOfftakeDaySlackName, pid, max_offtake_day_slack_cols_);
    out.add_col_cost(
        cname, MaxOfftakeDaySlackName, pid, max_offtake_day_slack_cols_);
  }
  return true;
}

}  // namespace gtopt
