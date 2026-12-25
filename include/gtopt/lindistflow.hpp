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
 * `model_options.ldf_phase_model = "coupled"` adds the mutual impedance
 * of the phase lines of a section to their drop rows (three-phase
 * LinDistFlow, `ldf_mutual_coef`).
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <numbers>
#include <optional>
#include <string_view>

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

/// Index 0/1/2 of a phase label `"a"`/`"b"`/`"c"` (either case) of
/// `Line.ldf_phase`; nullopt for anything else.
[[nodiscard]] constexpr std::optional<int> ldf_phase_index(
    std::string_view label) noexcept
{
  if (label.size() != 1) {
    return std::nullopt;
  }
  switch (label.front()) {
    case 'a':
    case 'A':
      return 0;
    case 'b':
    case 'B':
      return 1;
    case 'c':
    case 'C':
      return 2;
    default:
      return std::nullopt;
  }
}

/// Balanced phase angle θ [rad] of phase index 0/1/2: 0, −2π/3, +2π/3.
[[nodiscard]] constexpr double ldf_phase_angle(int phase) noexcept
{
  constexpr double third = 2.0 * std::numbers::pi / 3.0;
  return phase == 1 ? -third : (phase == 2 ? third : 0.0);
}

/// Coefficients of a partner phase's flows in the three-phase
/// LinDistFlow rows of phase φ (`ldf_phase_model = coupled`), for the
/// mutual impedance `Z_φψ = r + jx` and δ = θ_ψ − θ_φ, before the
/// `1/V²` (drop) or `1/(V²·v0²)` (angle) factor:
///
///   drop  2·Re[Z·conj(S)·e^{jδ}]:  P → 2(r cos δ − x sin δ),
///                                   Q → 2(x cos δ + r sin δ)
///   angle   Im[Z·conj(S)·e^{jδ}]:  P → x cos δ + r sin δ,
///                                   Q → x sin δ − r cos δ
///
/// δ = 0 gives the self terms 2r, 2x and x, −r of the balanced rows.
struct LdfMutualCoef
{
  double drop_p {0.0};
  double drop_q {0.0};
  double angle_p {0.0};
  double angle_q {0.0};
};

[[nodiscard]] inline LdfMutualCoef ldf_mutual_coef(double r,
                                                   double x,
                                                   double delta) noexcept
{
  const double c = std::cos(delta);
  const double s = std::sin(delta);
  return {
      .drop_p = 2.0 * ((r * c) - (x * s)),
      .drop_q = 2.0 * ((x * c) + (r * s)),
      .angle_p = (x * c) + (r * s),
      .angle_q = (x * s) - (r * c),
  };
}

}  // namespace gtopt
