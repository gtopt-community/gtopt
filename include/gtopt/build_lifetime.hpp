/**
 * @file      build_lifetime.hpp
 * @brief     Lifetime of the capacity built: opt-in trait and age test
 * @date      Sat Dec  5 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * An expansion element whose data struct declares
 * `static constexpr bool has_build_lifetime = true` and an `OptReal
 * lifetime` field retires each build after `lifetime` years (OSeMOSYS
 * `OperationalLife` of new capacity).  The opt-in is explicit: a field
 * that merely happens to be called `lifetime` (a battery cycle life, say)
 * does not turn retirement on.
 *
 * Age is measured on the stage calendar of the discount factor and of
 * the annuity: `Δtimeinit / hours_per_year` (8760 h a year).  A build of
 * the stage starting at τ_s leaves service at the first stage that
 * starts at τ ≥ τ_s + lifetime · 8760 h.  Annual stages of 8760, 8766
 * (Julian) or 8784 h (leap) all retire a build after exactly `lifetime`
 * stages; a shorter calendar year (52 weeks = 8736 h) retires it one
 * stage later — set `lifetime` in 8760-h years there.  The comparison
 * carries a relative tolerance (1e-9 of the lifetime) so a `timeinit`
 * that is a long sum of fractional block durations does not move the
 * boundary.  `CapacityObjectBase::add_to_lp` and `validate_planning`
 * share this test.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <concepts>

#include <gtopt/basic_types.hpp>

namespace gtopt
{

/// Elements that opt in to build retirement (see the file header).
template<typename Object>
concept HasBuildLifetime = requires { requires Object::has_build_lifetime; }
    && requires(const Object& o) {
         { o.lifetime } -> std::convertible_to<OptReal>;
       };

/// True when a build of age @p age_h [h] has reached @p lifetime_years.
/// A non-finite lifetime (or ≤ 0, rejected by validation) never does.
[[nodiscard]] constexpr bool lifetime_reached(double age_h,
                                              double lifetime_years) noexcept
{
  if (!(lifetime_years > 0.0) || !std::isfinite(lifetime_years)) {
    return false;
  }
  const double life_h = lifetime_years * hours_per_year;
  const double tol_h = 1e-9 * std::max(1.0, life_h);
  return age_h + tol_h >= life_h;
}

/// True when a build leaves service at a stage: its age at the start
/// of the stage (@p age_now_h) reaches the lifetime and its age at the
/// start of the previous stage (@p age_prev_h) did not.
[[nodiscard]] constexpr bool lifetime_retires_at(double age_now_h,
                                                 double age_prev_h,
                                                 double lifetime_years) noexcept
{
  return lifetime_reached(age_now_h, lifetime_years)
      && !lifetime_reached(age_prev_h, lifetime_years);
}

}  // namespace gtopt
