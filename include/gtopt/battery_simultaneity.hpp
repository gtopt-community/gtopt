/**
 * @file      battery_simultaneity.hpp
 * @brief     Post-solve check of simultaneous battery charge + discharge
 * @date      2026-11-30
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Without `commitment` a Battery is a pure LP: the power envelope
 * `p_c/Pc + p_d/Pd ≤ 1` is the convex hull of exclusive operation in the
 * (p_c, p_d) plane, so partial simultaneous charge + discharge stays
 * LP-feasible.  With η < 1 it is never optimal at positive prices, but
 * under negative prices (or binding must-run / reserve rows) the LP burns
 * energy through the round-trip losses (Prat, Lusby & Pinson 2025).
 * This header holds the O(1)-per-block arithmetic of the
 * report-only check (`model_options.battery_simultaneity_check`).
 *
 * Energy burned by the overlap: with the same net bus flow n = p_c − p_d,
 * an exclusive schedule loses (1−η_in)·n·Δ (n > 0) or (1/η_out−1)·(−n)·Δ
 * (n < 0); the simultaneous one loses
 * (1−η_in)·p_c·Δ + (1/η_out−1)·p_d·Δ.  The difference is, in both cases,
 *
 *     loss = min(p_c, p_d) · (1/η_out − η_in) · Δ     [MWh].
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <vector>

#include <gtopt/block.hpp>
#include <gtopt/scenario.hpp>
#include <gtopt/stage.hpp>

namespace gtopt
{

/// Overlap power [MW] of one block: `min(charge, discharge)` when it
/// exceeds `tol`, else 0 (the block is not flagged).
[[nodiscard]] constexpr double simultaneous_overlap(double charge,
                                                    double discharge,
                                                    double tol) noexcept
{
  const double m = std::min(charge, discharge);
  return m > tol ? m : 0.0;
}

/// MWh burned per MW of overlap per hour: `1/η_out − η_in`, clamped at 0
/// (a lossless or gain-free pair burns nothing).
[[nodiscard]] constexpr double simultaneous_loss_coef(double eta_in,
                                                      double eta_out) noexcept
{
  if (eta_out <= 0.0) {
    return 0.0;
  }
  return std::max(0.0, (1.0 / eta_out) - eta_in);
}

/// One flagged block.
struct SimultaneousBlock
{
  ScenarioUid scenario {};
  StageUid stage {};
  BlockUid block {};
  double charge {0.0};  ///< p_c [MW]
  double discharge {0.0};  ///< p_d [MW]
  double overlap {0.0};  ///< min(p_c, p_d) [MW]
  double loss {0.0};  ///< energy burned [MWh]
};

/// Streaming summary of one battery: count, energies, worst blocks.
struct SimultaneityReport
{
  /// Worst blocks kept (by burned MWh, then overlap).
  static constexpr std::size_t max_worst = 3;

  std::size_t blocks {0};
  double overlap_mwh {0.0};  ///< Σ min(p_c, p_d)·Δ
  double loss_mwh {0.0};  ///< Σ burned energy
  std::vector<SimultaneousBlock> worst {};

  /// Account one flagged block of duration `duration` [h].
  void add(const SimultaneousBlock& b, double duration)
  {
    ++blocks;
    overlap_mwh += b.overlap * duration;
    loss_mwh += b.loss;
    const auto worse =
        [](const SimultaneousBlock& x, const SimultaneousBlock& y)
    { return x.loss != y.loss ? x.loss > y.loss : x.overlap > y.overlap; };
    if (worst.size() == max_worst && !worse(b, worst.back())) {
      return;
    }
    worst.insert(std::ranges::upper_bound(worst, b, worse), b);
    if (worst.size() > max_worst) {
      worst.pop_back();
    }
  }

  [[nodiscard]] constexpr bool empty() const noexcept { return blocks == 0; }
};

}  // namespace gtopt
