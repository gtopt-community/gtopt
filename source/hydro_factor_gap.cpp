/**
 * @file      hydro_factor_gap.cpp
 * @brief     End-of-run check of the volume-dependent hydro conversion
 * @date      2026-12-21
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <format>
#include <functional>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include <gtopt/hydro_factor_gap.hpp>

namespace gtopt
{

double HydroFactorGap::relative() const noexcept
{
  const auto mismatch = over + under;
  if (mismatch <= 0.0) {
    return 0.0;
  }
  return energy > 0.0 ? mismatch / energy
                      : std::numeric_limits<double>::infinity();
}

HydroFactorReport summarize_hydro_factor_gaps(const HydroFactorGapMap& gaps,
                                              double tolerance,
                                              std::size_t max_offenders)
{
  HydroFactorReport report;
  if (gaps.empty()) {
    return report;
  }

  std::map<std::string, HydroFactorGap> by_element;
  for (const auto& [key, gap] : gaps) {
    report.total += gap;
    by_element[std::format("{} '{}'", std::get<2>(key), std::get<3>(key))] +=
        gap;
  }
  report.exceeds = report.total.relative() > tolerance;

  report.message = std::format(
      "hydro production factor check: generation is {:.1f} MWh above and "
      "{:.1f} MWh below eff·pf(V)·q at the final volumes, {:.2f} % of "
      "{:.1f} MWh (sum over scenes and phases)",
      report.total.over,
      report.total.under,
      100.0 * report.total.relative(),
      report.total.energy);
  if (!report.exceeds) {
    return report;
  }

  std::vector<std::pair<std::string, HydroFactorGap>> worst(by_element.begin(),
                                                            by_element.end());
  std::ranges::stable_sort(worst,
                           std::ranges::greater {},
                           [](const auto& item)
                           { return item.second.over + item.second.under; });
  worst.resize(std::min(worst.size(), max_offenders));
  report.message +=
      std::format(", tolerance {:.2f} %.  Largest:", 100.0 * tolerance);
  for (const auto& [name, gap] : worst) {
    report.message += std::format(" {} +{:.1f}/-{:.1f} MWh ({:.2f} %);",
                                  name,
                                  gap.over,
                                  gap.under,
                                  100.0 * gap.relative());
  }
  report.message +=
      " the curve is linearised at the previous solve's volumes: under SDDP "
      "more iterations (min_iterations) let them settle, a monolithic LP "
      "keeps its build-time factor";
  return report;
}

}  // namespace gtopt
