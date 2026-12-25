/**
 * @file      elastic_demand.cpp
 * @brief     Steps of a stepwise elastic demand curve (TIMES form)
 * @date      Fri Dec 04 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <cmath>
#include <format>

#include <gtopt/elastic_demand.hpp>

namespace gtopt
{

double elastic_curve_price(double p0, double elasticity, double x)
{
  return p0 * std::pow(x, -1.0 / std::abs(elasticity));
}

namespace
{

[[nodiscard]] std::expected<std::vector<ElasticStep>, std::string>
explicit_steps(const Array<Real>& shares,
               const Array<Real>& prices,
               std::string_view side)
{
  if (shares.size() != prices.size()) {
    return std::unexpected(
        std::format("elastic: {}_shares ({}) and {}_prices ({}) differ in "
                    "length",
                    side,
                    shares.size(),
                    side,
                    prices.size()));
  }
  std::vector<ElasticStep> out;
  out.reserve(shares.size());
  for (std::size_t k = 0; k < shares.size(); ++k) {
    if (!(shares[k] >= 0.0) || !(prices[k] >= 0.0) || !std::isfinite(prices[k]))
    {
      return std::unexpected(std::format(
          "elastic: {} step {} needs share >= 0 and a finite price >= 0",
          side,
          k + 1));
    }
    out.push_back({.share = shares[k], .price = prices[k]});
  }
  return out;
}

/// TIMES mid-point steps of one side: n steps of width V/n, step j
/// priced at P0 (1 + sign (j − ½) V/n)^(1/E).
[[nodiscard]] std::vector<ElasticStep> times_steps(
    double p0, double elasticity, Int n, double v, double sign)
{
  std::vector<ElasticStep> out;
  const auto nd = static_cast<double>(n);
  for (Int j = 1; j <= n; ++j) {
    const double x = 1.0 + (sign * (static_cast<double>(j) - 0.5) * v / nd);
    out.push_back(
        {.share = v / nd, .price = elastic_curve_price(p0, elasticity, x)});
  }
  return out;
}

}  // namespace

std::expected<ElasticSteps, std::string> make_elastic_steps(
    const ElasticDemand& e)
{
  ElasticSteps st;
  auto down = explicit_steps(e.down_shares, e.down_prices, "down");
  if (!down) {
    return std::unexpected(down.error());
  }
  auto up = explicit_steps(e.up_shares, e.up_prices, "up");
  if (!up) {
    return std::unexpected(up.error());
  }
  st.down = std::move(*down);
  st.up = std::move(*up);

  const bool curve = e.reference_price.has_value() || e.elasticity.has_value();
  if (curve) {
    if (!e.reference_price || !e.elasticity) {
      return std::unexpected(
          std::string {"elastic: reference_price and elasticity go together"});
    }
    const double p0 = *e.reference_price;
    const double el_down = *e.elasticity;
    const double el_up = e.elasticity_up.value_or(el_down);
    if (!(p0 > 0.0) || !std::isfinite(p0) || el_down == 0.0 || el_up == 0.0
        || !std::isfinite(el_down) || !std::isfinite(el_up))
    {
      return std::unexpected(std::format(
          "elastic: needs reference_price > 0 and a non-zero elasticity "
          "(got {}, {}, up {})",
          p0,
          el_down,
          el_up));
    }
    const auto n_down = e.steps.value_or(default_elastic_steps);
    const auto n_up = e.steps_up.value_or(n_down);
    if (n_down < 1 || n_up < 1) {
      return std::unexpected(std::format(
          "elastic: steps must be >= 1 (got {}, up {})", n_down, n_up));
    }
    const double vd = e.max_down.value_or(default_elastic_max_down);
    const double vu = e.max_up.value_or(0.0);
    // isfinite first: NaN fails every comparison and must be rejected.
    if (!std::isfinite(vd) || vd < 0.0 || vd > 1.0 || !std::isfinite(vu)
        || vu < 0.0)
    {
      return std::unexpected(std::format(
          "elastic: needs 0 <= max_down <= 1 and max_up >= 0 (got {}, {})",
          vd,
          vu));
    }
    if (st.down.empty() && vd > 0.0) {
      st.down = times_steps(p0, el_down, n_down, vd, -1.0);
    }
    if (st.up.empty() && vu > 0.0) {
      st.up = times_steps(p0, el_up, n_up, vu, +1.0);
    }
  }

  double sum_down = 0.0;
  for (const auto& s : st.down) {
    sum_down += s.share;
  }
  if (sum_down > 1.0 + 1e-9) {
    return std::unexpected(std::format(
        "elastic: down shares sum to {} > 1 (a demand cannot be cut by "
        "more than its load)",
        sum_down));
  }
  return st;
}

}  // namespace gtopt
