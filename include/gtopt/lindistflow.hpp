/**
 * @file      lindistflow.hpp
 * @brief     Shared helpers of the LinDistFlow network model
 * @date      2026-11-27
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `model_options.network_model = "lindistflow"` (see `NetworkModel`)
 * adds, per block: a squared-voltage column `w = |V|²` and a reactive
 * balance row per bus (BusLP), reactive injections of generators and
 * demands, and per line a reactive flow column, the voltage-drop row
 * `w_a/t² − w_b − 2(r·P + x·Q)/V² = 0` and the MVA polygon (LineLP).
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <numbers>

namespace gtopt
{

/// Reactive-to-active ratio `Q/P = sign(pf)·tan(acos|pf|)` of a signed
/// power factor (negative = leading / absorbing).  `|pf| ≥ 1` or `0`
/// (undefined) → 0 (unity).
[[nodiscard]] inline double reactive_ratio(double power_factor) noexcept
{
  const double a = std::abs(power_factor);
  if (a >= 1.0 || a <= 0.0) {
    return 0.0;
  }
  const double t = std::sqrt((1.0 / (a * a)) - 1.0);
  return power_factor < 0.0 ? -t : t;
}

/// Largest `|Q| / R` over the MVA polygon `cos θ_k·P + sin θ_k·Q ≤ R`,
/// `θ_k = 2πk/n`, k = 0..n−1 (`Line.mva`): the polygon's vertices sit at
/// `2π(k + ½)/n`, at a distance `R / cos(π/n)`, so the factor is
/// `max_k sin(2π(k + ½)/n) / cos(π/n)` — 1 when 4 divides n (a vertex
/// row at θ = π/2 caps Q at R), `1/cos(π/n)` for even n not divisible
/// by 4 (a vertex on the Q axis).  0 for n < 3 (no polygon).
[[nodiscard]] inline double ldf_polygon_q_factor(int nsides) noexcept
{
  if (nsides < 3) {
    return 0.0;
  }
  const double n = nsides;
  double best = 0.0;
  for (int k = 0; k < nsides; ++k) {
    best = std::max(best, std::sin(2.0 * std::numbers::pi * (k + 0.5) / n));
  }
  return best / std::cos(std::numbers::pi / n);
}

}  // namespace gtopt
