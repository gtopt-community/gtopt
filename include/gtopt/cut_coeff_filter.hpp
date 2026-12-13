/**
 * @file      cut_coeff_filter.hpp
 * @brief     Validity-preserving removal of tiny cut coefficients
 * @date      Sun Dec  6 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A Benders / feasibility cut `lowb <= sum_i a_i x_i <= uppb` with a
 * negligible term a_i x_i is cleaned by dropping that term.  A plain
 * drop can make the cut invalid (it cuts off points the original cut
 * accepts); the safe drop also relaxes the bounds by the worst case of
 * the dropped term over the column box [l_i, u_i]:
 *
 *   lowb' = lowb - max(a_i l_i, a_i u_i),
 *   uppb' = uppb - min(a_i l_i, a_i u_i),
 *
 * so every point the original cut accepts inside the box is still
 * accepted.  Two criteria select the terms:
 *
 *   - absolute: |a_i| < abs_eps (`sddp_options.cut_coeff_eps`);
 *   - relative: |a_i| (u_i - l_i) < rel_eps max_j |a_j| (u_j - l_j)
 *     over the terms with a finite box (`cut_coeff_rel_eps`).
 *
 * A term on a column with an unbounded box (e.g. alpha) is never
 * dropped by the relative rule and never relaxed; the absolute rule
 * drops it plainly only when `safe_drop` is off or the coefficient is
 * exactly zero.
 *
 * A term on a FIXED column (zero-width box, l = u) is treated like an
 * unbounded one: never dropped by the safe or relative rule and never
 * part of the relative reference.  A fixed box in an SDDP LP is
 * transient — the bootstrap pin alpha = [0, 0] released right after the
 * first cut, a state column pinned at the trial value — so a relaxation
 * computed over it would make the cut invalid once the column is freed
 * (gtopt-93 tanda15: alpha dropped from every first optimality cut).
 *
 * INVARIANT: the box of a dropped term is the column's box at install
 * time; the relaxed cut stays valid only while the column's box stays
 * inside it.  `LinearInterface` records that box per column and logs a
 * later bound write that widens past it (`check_cut_drop_box`).
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <utility>

#include <gtopt/linear_problem.hpp>
#include <gtopt/sparse_row.hpp>

namespace gtopt
{

/// What `filter_cut_coefficients` removed from one row.
struct CutCoeffFilterStats
{
  int dropped_abs {0};  ///< terms dropped by the absolute rule
  int dropped_rel {0};  ///< terms dropped by the relative rule
  int kept_unbounded {0};  ///< tiny terms kept: unbounded/fixed box, safe
  int dropped_unsafe {0};  ///< tiny terms dropped plainly (legacy mode)
};

/// Process-wide settings of the cut coefficient filter (set from
/// `sddp_options` by `SDDPMethod`; the defaults keep the legacy
/// absolute-only, plain-drop behaviour for non-SDDP callers).
struct CutCoeffFilterSettings
{
  double rel_eps {0.0};
  bool safe_drop {false};
};

namespace detail
{
[[nodiscard]] inline std::atomic<double>& cut_coeff_rel_eps_ref() noexcept
{
  static std::atomic<double> value {0.0};
  return value;
}
[[nodiscard]] inline std::atomic<bool>& cut_coeff_safe_drop_ref() noexcept
{
  static std::atomic<bool> value {false};
  return value;
}
}  // namespace detail

[[nodiscard]] inline CutCoeffFilterSettings cut_coeff_filter_settings() noexcept
{
  return {
      .rel_eps =
          detail::cut_coeff_rel_eps_ref().load(std::memory_order_relaxed),
      .safe_drop =
          detail::cut_coeff_safe_drop_ref().load(std::memory_order_relaxed),
  };
}

inline void set_cut_coeff_filter_settings(CutCoeffFilterSettings s) noexcept
{
  detail::cut_coeff_rel_eps_ref().store(s.rel_eps, std::memory_order_relaxed);
  detail::cut_coeff_safe_drop_ref().store(s.safe_drop,
                                          std::memory_order_relaxed);
}

/// Move the finite bounds of a row out by the worst case of a dropped
/// term `a·x`, `x ∈ [lo, hi]` (both finite): `lowb -= max(a·lo, a·hi)`,
/// `uppb -= min(a·lo, a·hi)`.  The relaxed row is implied by the
/// original on the box.  The single rule shared by
/// `filter_cut_coefficients` (physical space) and the LP-space backstop
/// of `LinearInterface::add_row` / `add_rows`.
inline void relax_row_for_dropped_term(double a,
                                       double lo,
                                       double hi,
                                       bool low_finite,
                                       bool upp_finite,
                                       double& lowb,
                                       double& uppb) noexcept
{
  const double t_lo = std::min(a * lo, a * hi);
  const double t_hi = std::max(a * lo, a * hi);
  if (low_finite) {
    lowb -= t_hi;
  }
  if (upp_finite) {
    uppb -= t_lo;
  }
}

/// Remove the negligible terms of @p row (see the file comment).
/// @p bounds is a callable `ColIndex -> std::pair<double, double>`
/// returning the physical box [l, u] of a column.
template<typename BoundsFn>
CutCoeffFilterStats filter_cut_coefficients(SparseRow& row,
                                            BoundsFn&& bounds,
                                            double abs_eps,
                                            double rel_eps,
                                            bool safe_drop)
{
  CutCoeffFilterStats stats;
  constexpr double kInf = 0.5 * LinearProblem::DblMax;
  const auto finite = [](double v) noexcept
  { return std::isfinite(v) && std::abs(v) < kInf; };
  // A droppable box is finite AND of positive width: a fixed column is
  // a transient pin (alpha bootstrap, trial state), never a box to relax
  // over (see the file comment).
  const auto droppable_box = [&](double lo, double hi) noexcept
  { return finite(lo) && finite(hi) && hi > lo; };

  double ref = 0.0;
  if (rel_eps > 0.0) {
    for (const auto& [col, a] : row.cmap) {
      const auto [lo, hi] = bounds(col);
      if (droppable_box(lo, hi) && std::isfinite(a)) {
        ref = std::max(ref, std::abs(a) * (hi - lo));
      }
    }
  }

  const bool low_finite = finite(row.lowb);
  const bool upp_finite = finite(row.uppb);
  for (auto it = row.cmap.begin(); it != row.cmap.end();) {
    const auto [col, a] = *it;
    if (a == 0.0) {
      it = row.cmap.erase(it);
      continue;
    }
    if (!std::isfinite(a)) {
      ++it;
      continue;
    }
    const auto [lo, hi] = bounds(col);
    const bool boxed = droppable_box(lo, hi);
    const bool tiny_abs = abs_eps > 0.0 && std::abs(a) < abs_eps;
    const bool tiny_rel =
        boxed && ref > 0.0 && std::abs(a) * (hi - lo) < rel_eps * ref;
    if (!tiny_abs && !tiny_rel) {
      ++it;
      continue;
    }
    if (boxed && (safe_drop || tiny_rel)) {
      relax_row_for_dropped_term(
          a, lo, hi, low_finite, upp_finite, row.lowb, row.uppb);
      ++(tiny_abs ? stats.dropped_abs : stats.dropped_rel);
      it = row.cmap.erase(it);
    } else if (!safe_drop) {
      ++stats.dropped_unsafe;  // legacy: plain drop, bounds untouched
      it = row.cmap.erase(it);
    } else {
      ++stats.kept_unbounded;
      ++it;
    }
  }
  return stats;
}

}  // namespace gtopt
