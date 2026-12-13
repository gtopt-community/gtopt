/**
 * @file      spill_om_cost.cpp
 * @brief     Spill operation & maintenance cost of a reservoir's own spill
 * @date      Tue Dec  8 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * See spill_om_cost.hpp for the rules.
 */

#include <algorithm>
#include <format>
#include <string_view>

#include <gtopt/logging.hpp>
#include <gtopt/spill_om_cost.hpp>
#include <gtopt/system.hpp>

namespace gtopt
{

namespace
{

[[nodiscard]] constexpr bool spill_om_ieq(char a, char b) noexcept
{
  const auto lower = [](char c) noexcept
  { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; };
  return lower(a) == lower(b);
}

[[nodiscard]] constexpr bool spill_om_iequal(std::string_view a,
                                             std::string_view b) noexcept
{
  return std::ranges::equal(a, b, spill_om_ieq);
}

}  // namespace

SpillOmRef SpillOmRef::from(const Reservoir& rsv) noexcept
{
  return SpillOmRef {
      .reservoir_uid = rsv.uid,
      .element_cost = rsv.spill_om_cost,
      .cap = rsv.spill_om_cost_cap,
  };
}

double spill_om_cost_hm3(const SpillOmRef& ref, double global_cost) noexcept
{
  if (ref.element_cost.has_value()) {
    return std::max(*ref.element_cost, 0.0);
  }
  if (global_cost <= 0.0) {
    return 0.0;
  }
  if (ref.cap.has_value() && *ref.cap > 0.0) {
    return std::min(global_cost, *ref.cap);
  }
  return global_cost;
}

double spill_om_flow_cost(const SpillOmRef& ref, double global_cost) noexcept
{
  return spill_om_cost_hm3(ref, global_cost) * spill_om_hm3_per_flow_hour;
}

bool is_spill_waterway(const Waterway& ww) noexcept
{
  if (ww.type.has_value() && spill_om_iequal(*ww.type, "spill")) {
    return true;
  }
  const std::string_view name = ww.name;
  constexpr std::string_view suffix = "_ver";
  constexpr std::string_view infix = "_ver_";
  constexpr std::string_view prefix = "vert_";
  return (name.size() >= suffix.size()
          && spill_om_iequal(name.substr(name.size() - suffix.size()), suffix))
      || !std::ranges::search(name, infix, spill_om_ieq).empty()
      || (name.size() >= prefix.size()
          && spill_om_iequal(name.substr(0, prefix.size()), prefix));
}

SpillOmSummary summarize_spill_om(const System& sys, double global_cost)
{
  SpillOmSummary summary;
  if (global_cost < 0.0) {
    summary.errors.push_back(std::format(
        "model_options.spill_om_cost ({}) must be >= 0 [$/hm3]", global_cost));
  }
  for (const auto& rsv : sys.reservoir_array) {
    if (const double own = rsv.spill_om_cost.value_or(0.0); own < 0.0) {
      summary.errors.push_back(
          std::format("Reservoir '{}' (uid {}): spill_om_cost ({}) must be "
                      ">= 0 [$/hm3]",
                      rsv.name,
                      rsv.uid,
                      own));
    }
    const auto ref = SpillOmRef::from(rsv);
    const double cost = spill_om_cost_hm3(ref, global_cost);
    if (cost > 0.0) {
      ++summary.priced;
    }
    // E [MWh per physical hm3] = cap / 0.01 (0: no plant downstream).
    const double e =
        ref.cap.value_or(0.0) / Reservoir::spill_om_max_energy_cost;
    if (!rsv.spill_om_cost.has_value() && global_cost > 0.0) {
      if (e <= 0.0) {
        summary.no_energy.push_back(rsv.name);
      } else if (cost < global_cost) {
        summary.capped.push_back(
            std::format("{} ({:.4g} $/hm3 = {} $/MWh x E {:.4g} MWh/hm3)",
                        rsv.name,
                        cost,
                        Reservoir::spill_om_max_energy_cost,
                        e));
      }
    }
    SPDLOG_DEBUG(
        "spill_om_cost Reservoir '{}' (uid {}): E {:.6g} MWh/hm3, "
        "1 $/hm3 = {:.6g} $/MWh, applied {:.6g} $/hm3 = {:.6g} $/MWh{}",
        rsv.name,
        rsv.uid,
        e,
        e > 0.0 ? 1.0 / e : 0.0,
        cost,
        e > 0.0 ? cost / e : 0.0,
        rsv.spill_om_cost.has_value() ? " (element value)" : "");
  }
  return summary;
}

}  // namespace gtopt
