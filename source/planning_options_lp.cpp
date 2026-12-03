// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      planning_options_lp.cpp
 * @brief     Out-of-line PlanningOptionsLP members.
 *
 * Holds the few PlanningOptionsLP methods whose bodies pull in
 * runtime-only dependencies (here `<cstdlib>` for the environment read),
 * keeping them out of the otherwise header-only, mostly-constexpr
 * `planning_options_lp.hpp`.
 */

#include <cstdlib>

#include <gtopt/enum_option.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/sddp_enums.hpp>

namespace gtopt
{

auto PlanningOptionsLP::sddp_low_memory() const -> LowMemoryMode
{
  // Environment override GTOPT_MEMORY_MODE (see the header docstring):
  // `normal|compress` (with aliases), precedence over the per-run option;
  // an unset or unrecognised value falls back to the option / default.
  if (const char* const v = std::getenv("GTOPT_MEMORY_MODE"); v != nullptr) {
    if (const auto forced = enum_from_name<LowMemoryMode>(v)) {
      return *forced;
    }
  }
  const auto mode = m_options_.sddp_options.low_memory_mode.value_or(
      default_sddp_low_memory_mode);
  // `release_backends` under `off`: release every backend after its solve
  // exactly as `compress` does, but keep the snapshot uncompressed (see
  // `sddp_memory_codec`).
  if (mode == LowMemoryMode::off && sddp_release_backends()) {
    return LowMemoryMode::compress;
  }
  return mode;
}

auto PlanningOptionsLP::effective_low_memory() const -> LowMemoryMode
{
  return method_type_enum() == MethodType::monolithic ? LowMemoryMode::off
                                                      : sddp_low_memory();
}

}  // namespace gtopt
