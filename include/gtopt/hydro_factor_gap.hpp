/**
 * @file      hydro_factor_gap.hpp
 * @brief     End-of-run check of the volume-dependent hydro conversion
 * @date      2026-12-21
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A `ReservoirProductionFactor` curve or a hydro `OperatingMap` enters
 * the LP linearised at the volume of the PREVIOUS solve (`HeadFactorLink`,
 * `production_factor_mode = iterative | taylor | stage_start`).  When the run
 * stops before the volumes settle, or the LP is solved once (monolithic), the
 * generation written to the output does not equal `eff · pf(V, q) · q` at
 * the final volumes and flows.  This check measures that difference:
 *
 * ```text
 * over  = Σ Δt · max(0, gen − eff·pf(V,q)·q)   power without water   [MWh]
 * under = Σ Δt · max(0, eff·pf(V,q)·q − gen)   (equality rows only)  [MWh]
 * ```
 *
 * It costs one curve evaluation per turbine and block while the output is
 * written, changes nothing in the solution and never affects the stopping
 * rule.  `production_factor_mode = fixed` is a modelling choice and is not
 * checked; pumps are not either.
 */

#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <tuple>

#include <gtopt/basic_types.hpp>

namespace gtopt
{

/// Difference between the LP generation and the curve, summed [MWh].
struct HydroFactorGap
{
  double over {0.0};  ///< generation above `eff·pf(V,q)·q`
  double under {0.0};  ///< generation below it (equality rows only)
  double energy {0.0};  ///< generation of the checked turbines

  /// Add one block: LP power and curve power [MW], duration [h].
  /// @p equality: the conversion row forces both to be equal, so a
  /// shortfall is an error too (a `≤` row may waste water).
  constexpr void add(double power,
                     double curve_power,
                     double duration,
                     bool equality) noexcept
  {
    const auto diff = (power - curve_power) * duration;
    if (diff > 0.0) {
      over += diff;
    } else if (equality) {
      under -= diff;
    }
    energy += power * duration;
  }

  constexpr HydroFactorGap& operator+=(const HydroFactorGap& other) noexcept
  {
    over += other.over;
    under += other.under;
    energy += other.energy;
    return *this;
  }

  /// Total mismatch over the generation [p.u.]; 0 without generation
  /// and without mismatch.
  [[nodiscard]] double relative() const noexcept;
};

/// One owner of a curve in one LP cell: (scene uid, phase uid, class name,
/// element name).  A cell written again replaces its own entry.
using HydroFactorGapKey = std::tuple<Uid, Uid, std::string, std::string>;
using HydroFactorGapMap = std::map<HydroFactorGapKey, HydroFactorGap>;

/// The run's check, ready to log.
struct HydroFactorReport
{
  HydroFactorGap total {};
  bool exceeds {false};  ///< `total.relative() > tolerance`
  std::string message {};  ///< one line; empty when nothing was checked
};

/// Sum @p gaps and name the @p max_offenders elements with the largest
/// mismatch.  The sums run over every scene and phase, unweighted.
[[nodiscard]] HydroFactorReport summarize_hydro_factor_gaps(
    const HydroFactorGapMap& gaps, double tolerance, std::size_t max_offenders);

}  // namespace gtopt
