/**
 * @file      emin_ramp.hpp
 * @brief     emin ramp from eini: the deliverable hard floor of a storage
 *            that starts below its minimum level
 * @date      2026-12-06
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Under `model_options.strict_storage_emin = true` the per-(stage, block)
 * `emin` is a HARD lower bound of every volume column.  A storage that
 * starts below it (`eini < emin`, e.g. a reservoir after a dry year) makes
 * the first blocks infeasible.  `emin_ramp = from_eini` replaces the floor
 * by the level the storage can actually deliver, rising from `eini`:
 *
 *     floor_b = max(0, min(emin_b, L_b))      while the ramp is on
 *     L_b     = L_{b-1} + Δ_b(L_{b-1}),       L_{-1} = eini
 *
 * with `Δ_b` the ramp increment of block b (mode `rate`: `rate · dur_b`;
 * mode `inflow`: the scenario-minimum net exogenous inflow of the block,
 * see `ReservoirLP`).  The ramp ends at the first block where
 * `L_b >= emin_b`; from there on the floor is `emin` again.  No penalty,
 * no slack column: the floor is simply the deliverable level.
 *
 * SDDP: the schedule is evaluated ONCE from the case `eini` (the initial
 * condition of the first stage the element is active in), never from a
 * phase's trial state, and its inputs are scenario-independent, so the
 * same floor holds in every scene, phase and iteration — the bound is
 * input data, not a state-dependent constraint.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

#include <gtopt/enum_option.hpp>

namespace gtopt
{

/// Whether the hard `emin` floor ramps up from `eini`.
enum class EminRamp : uint8_t
{
  none = 0,  ///< No ramp: the floor is `emin` (historical behaviour)
  from_eini = 1,  ///< Floor = min(emin, deliverable level from eini)
};

inline constexpr auto emin_ramp_entries = std::to_array<EnumEntry<EminRamp>>({
    {.name = "none", .value = EminRamp::none},
    {.name = "from_eini", .value = EminRamp::from_eini},
});

[[nodiscard]] constexpr auto enum_entries(EminRamp /*tag*/) noexcept
{
  return std::span {emin_ramp_entries};
}

/// How the ramp level grows.
enum class EminRampMode : uint8_t
{
  /// `L = eini + rate · elapsed_hours` (`emin_ramp_rate`, energy units
  /// per hour).  Data-driven, non-anticipative.
  rate = 0,
  /// `L = eini + Σ (min over ALL scenarios of the exogenous inflow at the
  /// storage − mandatory outflow) · fcr · duration` (reservoirs only).
  /// The scenario minimum keeps it non-anticipative under SDDP.
  inflow = 1,
};

inline constexpr auto emin_ramp_mode_entries =
    std::to_array<EnumEntry<EminRampMode>>({
        {.name = "rate", .value = EminRampMode::rate},
        {.name = "inflow", .value = EminRampMode::inflow},
    });

[[nodiscard]] constexpr auto enum_entries(EminRampMode /*tag*/) noexcept
{
  return std::span {emin_ramp_mode_entries};
}

/// The ramp schedule of one storage over its blocks (in time order, from
/// the first block the element is active in).
struct EminRampSchedule
{
  /// Cap on the floor of each block: the ramp level at the END of the
  /// block while the ramp is on, +inf after it ends (floor = emin).
  std::vector<double> caps {};
  /// First block whose level reaches its `emin` (the ramp ends there);
  /// nullopt when it never does within the horizon.  0 with
  /// `eini >= emin_0` (no ramp needed).
  std::optional<std::size_t> end_block {};
  /// `eini < emin` at the first block: the ramp is active at all.
  bool active {false};

  /// Cap on the floor at the START of block @p k (the level at the end of
  /// block k − 1; `eini` itself for k = 0 while the ramp is on).
  [[nodiscard]] double start_cap(std::size_t k, double eini) const noexcept
  {
    if (!active) {
      return std::numeric_limits<double>::infinity();
    }
    return k == 0 ? eini : caps[k - 1];
  }
};

/**
 * @brief Build the ramp schedule.
 *
 * @param eini   initial level of the storage (physical units)
 * @param emin   per-block `emin` (time order), physical units
 * @param delta  `delta(k, level)` → ramp increment of block k from
 *               `level` (physical units; may be negative in `inflow`
 *               mode when the mandatory outflows exceed the inflows)
 *
 * `eini >= emin[0]` is a no-op (all caps +inf).  The level is clamped at
 * 0 (a storage cannot hold less than nothing), so a cap is never
 * negative.
 */
template<typename DeltaFn>
[[nodiscard]] EminRampSchedule build_emin_ramp(double eini,
                                               std::span<const double> emin,
                                               DeltaFn&& delta)
{
  constexpr double inf = std::numeric_limits<double>::infinity();
  constexpr double tol = 1e-9;
  EminRampSchedule out;
  out.caps.assign(emin.size(), inf);
  if (emin.empty() || eini >= emin.front() - tol) {
    out.end_block = 0;
    return out;
  }
  out.active = true;
  double level = std::max(0.0, eini);
  for (std::size_t k = 0; k < emin.size(); ++k) {
    level = std::max(0.0, level + delta(k, level));
    if (level >= emin[k] - tol) {
      out.end_block = k;
      break;
    }
    out.caps[k] = level;
  }
  return out;
}

}  // namespace gtopt
