/**
 * @file      boundary_cut_reduce.cpp
 * @brief     Boundary-cut set reductions: per-iteration average and
 *            dominated-cut filter
 * @date      2026-12-19
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/boundary_cut_reduce.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/solver_options.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>

namespace gtopt
{

BoundaryCutAverage average_boundary_cuts(std::span<const BoundaryCutRow> rows)
{
  BoundaryCutAverage out;
  std::set<int> planes;
  std::size_t ncoeffs = 0;
  // iteration → the rows of that iteration (indices into `rows`).
  std::map<int, std::vector<std::size_t>> by_iteration;
  for (std::size_t i = 0; i < rows.size(); ++i) {
    planes.insert(rows[i].plane);
    ncoeffs = std::max(ncoeffs, rows[i].coeffs.size());
    by_iteration[rows[i].iteration].push_back(i);
  }
  out.num_planes = planes.size();
  if (planes.empty()) {
    return out;
  }
  const double inv_n = 1.0 / static_cast<double>(planes.size());
  out.cuts.reserve(by_iteration.size());
  for (const auto& [iteration, idx] : by_iteration) {
    std::set<int> seen;
    bool complete = idx.size() == planes.size();
    for (const auto i : idx) {
      if (!seen.insert(rows[i].plane).second) {
        complete = false;  // a plane twice in one iteration
      }
    }
    if (!complete || seen.size() != planes.size()) {
      out.skipped_iterations.push_back(iteration);
      continue;
    }
    BoundaryCutRow avg {
        .iteration = iteration,
        .plane = 0,
        .rhs = 0.0,
        .coeffs = std::vector<double>(ncoeffs, 0.0),
    };
    // Sum in ascending plane order: the result does not depend on the
    // file's row order.
    std::vector<std::size_t> ordered(idx);
    std::ranges::sort(ordered,
                      [&rows](std::size_t a, std::size_t b)
                      { return rows[a].plane < rows[b].plane; });
    for (const auto i : ordered) {
      avg.rhs += rows[i].rhs;
      const auto& coeffs = rows[i].coeffs;
      for (std::size_t ci = 0; ci < coeffs.size(); ++ci) {
        avg.coeffs[ci] += coeffs[ci];
      }
    }
    avg.rhs *= inv_n;
    for (auto& v : avg.coeffs) {
      v *= inv_n;
    }
    out.cuts.push_back(std::move(avg));
  }
  return out;
}

namespace
{

constexpr double kBcrInf = std::numeric_limits<double>::infinity();

[[nodiscard]] double bcr_coeff(const BoundaryCutRow& cut,
                               std::size_t i) noexcept
{
  return i < cut.coeffs.size() ? cut.coeffs[i] : 0.0;
}

[[nodiscard]] bool bcr_finite(double v) noexcept
{
  return std::isfinite(v) && std::abs(v) < 0.5 * LinearProblem::DblMax;
}

/// Per-coordinate data of the box, shared by every test of a group.
struct BcrCoord
{
  double low {-kBcrInf};
  double upp {kBcrInf};
  bool low_finite {false};
  bool upp_finite {false};
  /// max(|lo|, |hi|) when both are finite, else 1 (scale only).
  double weight {1.0};
  /// A point of the box (midpoint, else the finite bound, else 0).
  double point {0.0};
};

[[nodiscard]] std::vector<BcrCoord> bcr_coords(const StateBox& box,
                                               std::size_t ncols)
{
  std::vector<BcrCoord> out(ncols);
  for (std::size_t i = 0; i < ncols; ++i) {
    auto& c = out[i];
    const double lo = i < box.low.size() ? box.low[i] : -kBcrInf;
    const double hi = i < box.upp.size() ? box.upp[i] : kBcrInf;
    c.low_finite = bcr_finite(lo);
    c.upp_finite = bcr_finite(hi);
    c.low = c.low_finite ? lo : -kBcrInf;
    c.upp = c.upp_finite ? hi : kBcrInf;
    if (c.low_finite && c.upp_finite) {
      c.weight = std::max(std::abs(lo), std::abs(hi));
      c.point = 0.5 * (lo + hi);
    } else if (c.low_finite) {
      c.point = lo;
    } else if (c.upp_finite) {
      c.point = hi;
    }
  }
  return out;
}

/// `M = |b| + Σᵢ |aᵢ|·wᵢ`.
[[nodiscard]] double bcr_magnitude(const BoundaryCutRow& cut,
                                   std::span<const BcrCoord> coords) noexcept
{
  double m = std::abs(cut.rhs);
  for (std::size_t i = 0; i < coords.size(); ++i) {
    m += std::abs(bcr_coeff(cut, i)) * coords[i].weight;
  }
  return m;
}

/// `f(x) = rhs + Σ coeffᵢ·xᵢ`.
[[nodiscard]] double bcr_value(const BoundaryCutRow& cut,
                               std::span<const double> x) noexcept
{
  double v = cut.rhs;
  for (std::size_t i = 0; i < x.size(); ++i) {
    v += bcr_coeff(cut, i) * x[i];
  }
  return v;
}

/// Cuts @p a and @p b are copies within roundoff.
[[nodiscard]] bool bcr_copies(const BoundaryCutRow& a,
                              const BoundaryCutRow& b,
                              double ma,
                              double mb,
                              std::span<const BcrCoord> coords) noexcept
{
  double diff = std::abs(a.rhs - b.rhs);
  for (std::size_t i = 0; i < coords.size(); ++i) {
    const double d = std::abs(bcr_coeff(a, i) - bcr_coeff(b, i));
    if (d == 0.0) {
      continue;
    }
    if (!(coords[i].low_finite && coords[i].upp_finite)) {
      return false;  // a slope difference on an unbounded coordinate
    }
    diff += d * coords[i].weight;
  }
  constexpr double eps = std::numeric_limits<double>::epsilon();
  return diff <= boundary_cut_roundoff_c * eps * std::max(ma, mb);
}

/// `max_{x ∈ box} (f_k − f_o)(x)`; +∞ when unbounded.
[[nodiscard]] double bcr_max_diff(const BoundaryCutRow& k,
                                  const BoundaryCutRow& o,
                                  std::span<const BcrCoord> coords) noexcept
{
  double v = k.rhs - o.rhs;
  for (std::size_t i = 0; i < coords.size(); ++i) {
    const double d = bcr_coeff(k, i) - bcr_coeff(o, i);
    if (d > 0.0) {
      if (!coords[i].upp_finite) {
        return kBcrInf;
      }
      v += d * coords[i].upp;
    } else if (d < 0.0) {
      if (!coords[i].low_finite) {
        return kBcrInf;
      }
      v += d * coords[i].low;
    }
  }
  return v;
}

}  // namespace

DominanceFilterResult filter_dominated_cuts(
    std::span<const BoundaryCutRow> cuts,
    const StateBox& box,
    std::string_view solver_name,
    const SolverOptions& opts)
{
  DominanceFilterResult out;
  out.stats.before = cuts.size();
  if (cuts.empty()) {
    return out;
  }
  std::size_t ncols = 0;
  for (const auto& cut : cuts) {
    ncols = std::max(ncols, cut.coeffs.size());
  }
  const auto coords = bcr_coords(box, ncols);
  std::vector<double> mag(cuts.size());
  for (std::size_t k = 0; k < cuts.size(); ++k) {
    mag[k] = bcr_magnitude(cuts[k], coords);
  }

  // ── 1. Collapse copies to their first occurrence ──────────────────
  std::vector<std::size_t> reps;
  reps.reserve(cuts.size());
  for (std::size_t k = 0; k < cuts.size(); ++k) {
    const bool copy = std::ranges::any_of(
        reps,
        [&](std::size_t r)
        { return bcr_copies(cuts[k], cuts[r], mag[k], mag[r], coords); });
    if (copy) {
      ++out.stats.duplicates;
    } else {
      reps.push_back(k);
    }
  }
  if (reps.size() <= 1) {
    out.keep = std::move(reps);
    out.stats.kept = out.keep.size();
    return out;
  }

  double m_group = 0.0;
  for (const auto r : reps) {
    m_group = std::max(m_group, mag[r]);
  }
  constexpr double eps = std::numeric_limits<double>::epsilon();
  const double tol = boundary_cut_roundoff_c * eps * m_group;
  // LP normalisation: rows divided by S, finite coordinates mapped onto
  // [0, 1] (xᵢ = loᵢ + rᵢ·yᵢ), so the auxiliary LP is O(1).
  const double scale = m_group > 0.0 ? m_group : 1.0;

  // Coordinates any representative uses (the others do not move t).
  std::vector<std::size_t> used;
  for (std::size_t i = 0; i < ncols; ++i) {
    const bool any = std::ranges::any_of(
        reps, [&](std::size_t r) { return bcr_coeff(cuts[r], i) != 0.0; });
    if (any) {
      used.push_back(i);
    }
  }
  std::vector<double> point(ncols, 0.0);
  for (std::size_t i = 0; i < ncols; ++i) {
    point[i] = coords[i].point;
  }

  // t(x) = min_o (f_k − f_o)(x), a lower bound of t* at any x of the box.
  const auto t_at = [&](std::size_t k, std::span<const double> x)
  {
    const double fk = bcr_value(cuts[k], x);
    double t = kBcrInf;
    for (const auto o : reps) {
      if (o != k) {
        t = std::min(t, fk - bcr_value(cuts[o], x));
      }
    }
    return t;
  };

  auto lp_opts = opts;
  lp_opts.threads = 1;
  lp_opts.presolve = false;

  std::vector<bool> dominated(cuts.size(), false);
  for (const auto k : reps) {
    // Midpoint screen: k is within tol of the envelope there → kept.
    if (t_at(k, point) >= -tol) {
      continue;
    }
    // Pairwise box test: one other cut lies above k on the whole box.
    const bool by_one = std::ranges::any_of(
        reps,
        [&](std::size_t o)
        { return o != k && bcr_max_diff(cuts[k], cuts[o], coords) < -tol; });
    if (by_one) {
      dominated[k] = true;
      continue;
    }

    // Exact test: max t s.t. t − Σ dᵢ·xᵢ ≤ Δb for every other cut o.
    LinearProblem lp("boundary_cut_dominance");
    std::vector<std::pair<std::size_t, ColIndex>> ycols;  // (coord, col)
    std::vector<double> offset(ncols, 0.0);
    std::vector<double> range(ncols, 1.0);
    for (const auto i : used) {
      const auto& c = coords[i];
      if (c.low_finite && c.upp_finite) {
        offset[i] = c.low;
        range[i] = c.upp - c.low;
        if (range[i] <= 0.0) {
          continue;  // fixed coordinate: folded into the row bound
        }
        ycols.emplace_back(i,
                           lp.add_col(SparseCol {
                               .lowb = 0.0,
                               .uppb = 1.0,
                           }));
      } else {
        ycols.emplace_back(
            i,
            lp.add_col(SparseCol {
                .lowb = c.low_finite ? c.low : -LinearProblem::DblMax,
                .uppb = c.upp_finite ? c.upp : LinearProblem::DblMax,
            }));
      }
    }
    // t (in units of S): free, maximised.
    const auto tcol = lp.add_col(SparseCol {
        .lowb = -LinearProblem::DblMax,
        .uppb = LinearProblem::DblMax,
        .cost = -1.0,
    });
    for (const auto o : reps) {
      if (o == k) {
        continue;
      }
      double bound = cuts[k].rhs - cuts[o].rhs;
      for (const auto i : used) {
        bound += (bcr_coeff(cuts[k], i) - bcr_coeff(cuts[o], i)) * offset[i];
      }
      SparseRow row {
          .lowb = -LinearProblem::DblMax,
          .uppb = bound / scale,
      };
      row[tcol] = 1.0;
      for (const auto& [i, col] : ycols) {
        const double d = bcr_coeff(cuts[k], i) - bcr_coeff(cuts[o], i);
        if (d != 0.0) {
          row[col] = -d * range[i] / scale;
        }
      }
      std::ignore = lp.add_row(std::move(row));
    }
    LpMatrixOptions mopts;
    mopts.scale_objective = 1.0;
    mopts.equilibration_method = LpEquilibrationMethod::none;
    LinearInterface li(solver_name, lp.flatten(mopts));
    std::ignore = li.initial_solve(lp_opts);
    ++out.stats.lp_solves;
    if (!li.is_optimal()) {
      ++out.stats.lp_not_optimal;
      continue;  // unbounded / not solved: keep (safe side)
    }
    const auto sol = li.get_col_sol();
    const double t_lp = sol[tcol] * scale;
    // Re-evaluate t at the LP's x in exact arithmetic: t(x*) is a valid
    // lower bound of t*, so a cut the evaluation shows within tol of the
    // envelope is kept whatever the LP tolerance says.
    std::vector<double> x(point);
    for (const auto& [i, col] : ycols) {
      const auto& c = coords[i];
      x[i] = (c.low_finite && c.upp_finite) ? offset[i] + (range[i] * sol[col])
                                            : sol[col];
    }
    for (const auto i : used) {
      if (coords[i].low_finite && coords[i].upp_finite && range[i] <= 0.0) {
        x[i] = coords[i].low;
      }
    }
    if (t_lp < -tol && t_at(k, x) < -tol) {
      dominated[k] = true;
    }
  }

  for (const auto r : reps) {
    if (dominated[r]) {
      ++out.stats.dominated;
    } else {
      out.keep.push_back(r);
    }
  }
  out.stats.kept = out.keep.size();
  return out;
}

}  // namespace gtopt
