/**
 * @file      sddp_nested_cvar.cpp
 * @brief     Nested (stage-wise) mean-CVaR cuts of the SDDP backward pass
 * @date      2026-12-16
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * See include/gtopt/sddp_nested_cvar.hpp for the formulation.
 */

#include <algorithm>
#include <cmath>
#include <ranges>
#include <stdexcept>

#include <gtopt/benders_cut.hpp>
#include <gtopt/risk_measure.hpp>
#include <gtopt/risk_measure_lp.hpp>
#include <gtopt/sddp_nested_cvar.hpp>

namespace gtopt
{

auto nested_cvar_cut_value(const SparseRow& cut,
                           ColIndex alpha_col,
                           std::span<const std::pair<ColIndex, double>> trial)
    -> std::optional<double>
{
  double alpha_coef = 0.0;
  double value = cut.lowb;
  for (const auto& [col, coef] : cut.cmap) {
    if (col == alpha_col) {
      alpha_coef = coef;
      continue;
    }
    if (coef == 0.0) {
      continue;
    }
    const auto it =
        std::ranges::find(trial, col, &std::pair<ColIndex, double>::first);
    if (it == trial.end()) {
      return std::nullopt;
    }
    value -= coef * it->second;
  }
  if (!(alpha_coef > 0.0) || !std::isfinite(value)) {
    return std::nullopt;
  }
  return value / alpha_coef;
}

auto nested_cvar_weights(std::span<const double> values,
                         std::span<const double> probabilities,
                         double alpha,
                         double weight) -> std::vector<double>
{
  if (values.size() != probabilities.size()) {
    throw std::invalid_argument(
        "nested CVaR: one probability per aperture value is required");
  }
  double mass = 0.0;
  for (const double p : probabilities) {
    if (!std::isfinite(p) || p < 0.0) {
      throw std::invalid_argument(
          "nested CVaR: aperture probabilities must be finite and >= 0");
    }
    mass += p;
  }
  if (!(mass > 0.0)) {
    throw std::invalid_argument(
        "nested CVaR: no aperture carries positive probability");
  }
  std::vector<double> normalised;
  normalised.reserve(probabilities.size());
  for (const double p : probabilities) {
    normalised.push_back(p / mass);
  }
  // `tail_risk_weights` ranks by @p values (descending, ties in input
  // order), takes the first (1 − α) of the mass as the tail (boundary
  // split) and returns (1 − λ) p + λ t / (1 − α): exactly w above.
  return tail_risk_weights(
      normalised, values, alpha, weight, RiskMeasure::cvar, RiskTail::upper);
}

auto nested_cvar_value(std::span<const double> values,
                       std::span<const double> probabilities,
                       double alpha,
                       double weight) -> double
{
  const auto w = nested_cvar_weights(values, probabilities, alpha, weight);
  double rho = 0.0;
  for (const auto& [wa, va] : std::views::zip(w, values)) {
    rho += wa * va;
  }
  return rho;
}

auto nested_cvar_aperture_cut(
    const std::vector<SparseRow>& cuts,
    std::span<const double> probabilities,
    ColIndex alpha_col,
    std::span<const std::pair<ColIndex, double>> trial,
    const NestedCvarSpec& spec) -> std::optional<SparseRow>
{
  if (cuts.empty() || cuts.size() != probabilities.size()) {
    return std::nullopt;
  }
  std::vector<double> values;
  values.reserve(cuts.size());
  for (const auto& cut : cuts) {
    const auto v = nested_cvar_cut_value(cut, alpha_col, trial);
    if (!v.has_value()) {
      return std::nullopt;
    }
    values.push_back(*v);
  }
  std::vector<double> weights;
  try {
    weights =
        nested_cvar_weights(values, probabilities, spec.alpha, spec.weight);
  } catch (const std::invalid_argument&) {
    return std::nullopt;
  }
  auto cut = weighted_average_benders_cut(cuts, weights);
  if (cut.cmap.empty()) {
    return std::nullopt;
  }
  return cut;
}

}  // namespace gtopt
