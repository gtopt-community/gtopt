// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      annual_discount_rate.hpp
 * @brief     The annual discount rate a run uses (one rule for every reader)
 * @date      2026-12-13
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <gtopt/planning_options_lp.hpp>
#include <gtopt/simulation.hpp>

namespace gtopt
{

/// The annual discount rate a run uses: the canonical
/// `simulation.annual_discount_rate`, else the deprecated
/// `options.annual_discount_rate` (default 0).  Every reader (stage
/// discount factors, annuities, the PAMPL scalar
/// `options.annual_discount_rate`, the cut manifest) goes through here.
[[nodiscard]] constexpr Real effective_annual_discount_rate(
    const Simulation& simulation, const PlanningOptionsLP& options) noexcept
{
  return simulation.annual_discount_rate.value_or(
      options.annual_discount_rate());
}

}  // namespace gtopt
