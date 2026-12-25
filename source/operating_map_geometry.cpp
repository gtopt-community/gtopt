/**
 * @file      operating_map_geometry.cpp
 * @brief     Grid, fits and report of an OperatingMap table
 * @date      Mon Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <format>
#include <limits>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

#include <gtopt/operating_map_geometry.hpp>

namespace gtopt
{

namespace
{

/// Solve the dense system A x = b (n × n, row-major) by Gaussian
/// elimination with partial pivoting; a singular pivot leaves that
/// unknown at 0 (an axis with no spread).
[[nodiscard]] std::vector<double> map_solve_dense(std::vector<double> a,
                                                  std::vector<double> b)
{
  const std::size_t n = b.size();
  std::vector<std::size_t> pivot_col(n, n);
  std::size_t row = 0;
  for (std::size_t col = 0; col < n && row < n; ++col) {
    std::size_t best = row;
    for (std::size_t r = row + 1; r < n; ++r) {
      if (std::abs(a[(r * n) + col]) > std::abs(a[(best * n) + col])) {
        best = r;
      }
    }
    constexpr double singular = 1e-14;
    if (std::abs(a[(best * n) + col]) <= singular) {
      continue;
    }
    for (std::size_t c = 0; c < n; ++c) {
      std::swap(a[(row * n) + c], a[(best * n) + c]);
    }
    std::swap(b[row], b[best]);
    for (std::size_t r = 0; r < n; ++r) {
      if (r == row) {
        continue;
      }
      const double f = a[(r * n) + col] / a[(row * n) + col];
      if (f == 0.0) {
        continue;
      }
      for (std::size_t c = col; c < n; ++c) {
        a[(r * n) + c] -= f * a[(row * n) + c];
      }
      b[r] -= f * b[row];
    }
    pivot_col[row] = col;
    ++row;
  }
  std::vector<double> x(n, 0.0);
  for (std::size_t r = 0; r < row; ++r) {
    const auto col = pivot_col[r];
    x[col] = b[r] / a[(r * n) + col];
  }
  return x;
}

}  // namespace

double MapValueFit::relative(double abs) const noexcept
{
  const double scale = std::max(std::abs(min), std::abs(max));
  return scale > 0.0 ? abs / scale : 0.0;
}

std::expected<MapGeometry, std::string> MapGeometry::build(
    MapGeometryInput input)
{
  const std::size_t n = input.axis_names.size();
  const std::size_t nv = input.value_names.size();
  if (n == 0) {
    return std::unexpected {std::string {"the map has no axes"}};
  }
  if (input.coords.size() % n != 0) {
    return std::unexpected {std::format(
        "{} coordinates do not form points of {} axes (ragged table)",
        input.coords.size(),
        n)};
  }
  const std::size_t k = input.coords.size() / n;
  if (input.values.size() != k * nv) {
    return std::unexpected {
        std::format("{} values for {} points of {} value columns (ragged "
                    "table)",
                    input.values.size(),
                    k,
                    nv)};
  }
  for (const auto [i, v] : std::views::enumerate(input.values)) {
    if (!std::isfinite(v)) {
      const auto ui = static_cast<std::size_t>(i);
      return std::unexpected {
          std::format("value '{}' of point {} is not finite",
                      input.value_names[ui % nv],
                      (ui / nv) + 1)};
    }
  }

  auto grid = LambdaGrid::build(
      n, input.coords, input.declared_grids, input.axis_names);
  if (!grid) {
    return std::unexpected {std::move(grid.error())};
  }

  MapGeometry g;
  g.m_grid_ = std::move(*grid);
  g.m_axis_names_ = std::move(input.axis_names);
  g.m_value_names_ = std::move(input.value_names);
  g.m_coords_ = std::move(input.coords);
  g.m_values_ = std::move(input.values);

  // Normalised coordinates for the affine fit.
  std::vector<double> lo(n, 0.0);
  std::vector<double> span(n, 0.0);
  for (std::size_t j = 0; j < n; ++j) {
    const auto axis = g.m_grid_.grid(j);
    lo[j] = axis.front();
    span[j] = axis.back() - axis.front();
  }
  const auto u = [&](std::size_t p, std::size_t j)
  { return span[j] > 0.0 ? (g.coord(p, j) - lo[j]) / span[j] : 0.0; };

  g.m_fits_.resize(nv);
  const std::size_t m = n + 1;
  for (std::size_t v = 0; v < nv; ++v) {
    auto& fit = g.m_fits_[v];
    fit.min = std::numeric_limits<double>::max();
    fit.max = std::numeric_limits<double>::lowest();
    std::vector<double> ata(m * m, 0.0);
    std::vector<double> atb(m, 0.0);
    std::vector<double> row(m, 1.0);
    for (std::size_t p = 0; p < k; ++p) {
      const double y = g.value(p, v);
      fit.min = std::min(fit.min, y);
      fit.max = std::max(fit.max, y);
      for (std::size_t j = 0; j < n; ++j) {
        row[j + 1] = u(p, j);
      }
      for (std::size_t r = 0; r < m; ++r) {
        atb[r] += row[r] * y;
        for (std::size_t c = 0; c < m; ++c) {
          ata[(r * m) + c] += row[r] * row[c];
        }
      }
    }
    fit.coeffs = map_solve_dense(std::move(ata), std::move(atb));
    double sq = 0.0;
    for (std::size_t p = 0; p < k; ++p) {
      double yhat = fit.coeffs[0];
      for (std::size_t j = 0; j < n; ++j) {
        yhat += fit.coeffs[j + 1] * u(p, j);
      }
      const double e = g.value(p, v) - yhat;
      fit.affine_max_abs = std::max(fit.affine_max_abs, std::abs(e));
      sq += e * e;
    }
    fit.affine_rms = std::sqrt(sq / static_cast<double>(k));
  }

  // Local noise: |y_i − linear interpolation of its two axis neighbours|.
  std::vector<std::size_t> node(n, 0);
  for (std::size_t p = 0; p < k; ++p) {
    for (std::size_t j = 0; j < n; ++j) {
      const auto axis = g.m_grid_.grid(j);
      const auto it = std::ranges::lower_bound(axis, g.coord(p, j));
      node[j] = static_cast<std::size_t>(it - axis.begin());
    }
    for (std::size_t j = 0; j < n; ++j) {
      const auto axis = g.m_grid_.grid(j);
      const auto i = node[j];
      if (i == 0 || i + 1 >= axis.size()) {
        continue;
      }
      auto left = node;
      auto right = node;
      --left[j];
      ++right[j];
      const auto pl = g.m_grid_.point_at(left);
      const auto pr = g.m_grid_.point_at(right);
      if (!pl || !pr) {
        continue;
      }
      const double w = (axis[i] - axis[i - 1]) / (axis[i + 1] - axis[i - 1]);
      for (std::size_t v = 0; v < nv; ++v) {
        const double mid =
            ((1.0 - w) * g.value(*pl, v)) + (w * g.value(*pr, v));
        auto& fit = g.m_fits_[v];
        fit.noise_max_abs =
            std::max(fit.noise_max_abs, std::abs(g.value(p, v) - mid));
      }
    }
  }
  return g;
}

std::optional<std::size_t> MapGeometry::value_index(
    std::string_view name) const noexcept
{
  const auto it = std::ranges::find(m_value_names_, name);
  if (it == m_value_names_.end()) {
    return std::nullopt;
  }
  return static_cast<std::size_t>(it - m_value_names_.begin());
}

std::expected<double, std::string> MapGeometry::eval(std::span<const double> s,
                                                     std::size_t value,
                                                     bool clamp) const
{
  if (value >= num_values()) {
    return std::unexpected {std::format(
        "value column {} out of range ({} columns)", value, num_values())};
  }
  const auto w = m_grid_.weights(s, clamp);
  if (!w) {
    return std::unexpected {w.error()};
  }
  return lambda_dot(*w, m_values_, num_values(), value);
}

std::string MapGeometry::report() const
{
  std::string grids;
  for (std::size_t j = 0; j < num_axes(); ++j) {
    const auto axis = m_grid_.grid(j);
    grids += std::format("{}{} {} [{}, {}]",
                         j == 0 ? "" : " x ",
                         m_axis_names_[j],
                         axis.size(),
                         axis.front(),
                         axis.back());
  }
  const bool rect = m_grid_.domain() == LambdaDomain::rectangular;
  std::string out = std::format(
      "{} points on {} ({}{})",
      num_points(),
      grids,
      rect ? "rectangular" : "partial domain",
      rect ? "" : ": sos2 not allowed, simplex/select interpolate it");
  constexpr double pct = 100.0;
  for (std::size_t v = 0; v < num_values(); ++v) {
    const auto& f = m_fits_[v];
    out += std::format(
        "; {} [{:.6g}, {:.6g}] affine fit max {:.2f} % rms {:.2f} %, local "
        "noise {:.2f} %",
        m_value_names_[v],
        f.min,
        f.max,
        pct * f.relative(f.affine_max_abs),
        pct * f.relative(f.affine_rms),
        pct * f.relative(f.noise_max_abs));
  }
  return out;
}

}  // namespace gtopt
