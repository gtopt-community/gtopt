/**
 * @file      lambda_interp.cpp
 * @brief     λ-weights of a point in an n-D table
 * @date      Mon Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <iterator>
#include <numeric>
#include <ranges>
#include <string>
#include <vector>

#include <gtopt/lambda_interp.hpp>

namespace gtopt
{

namespace
{

/// Relative tolerance of a coordinate on a grid breakpoint.
constexpr double lambda_grid_rtol = 1e-12;

[[nodiscard]] bool lambda_same_coord(double a, double b) noexcept
{
  return std::abs(a - b)
      <= lambda_grid_rtol * std::max({1.0, std::abs(a), std::abs(b)});
}

[[nodiscard]] std::string lambda_axis_label(std::span<const std::string> names,
                                            std::size_t axis)
{
  if (axis < names.size() && !names[axis].empty()) {
    return std::format("axis '{}'", names[axis]);
  }
  return std::format("axis {}", axis + 1);
}

/// Index of @p c on the sorted grid @p g (tolerant), or nullopt.
[[nodiscard]] std::optional<std::size_t> lambda_find_breakpoint(
    std::span<const double> g, double c)
{
  const auto it = std::ranges::lower_bound(g, c);
  if (it != g.end() && lambda_same_coord(*it, c)) {
    return static_cast<std::size_t>(it - g.begin());
  }
  if (it != g.begin() && lambda_same_coord(*std::prev(it), c)) {
    return static_cast<std::size_t>(std::prev(it) - g.begin());
  }
  return std::nullopt;
}

}  // namespace

std::expected<LambdaGrid, std::string> LambdaGrid::build(
    std::size_t num_axes,
    std::span<const double> coords,
    std::span<const std::vector<double>> declared,
    std::span<const std::string> axis_names)
{
  if (num_axes == 0) {
    return std::unexpected {std::string {"a table needs at least one axis"}};
  }
  if (coords.empty() || coords.size() % num_axes != 0) {
    return std::unexpected {std::format(
        "{} coordinates do not form points of {} axes (ragged table)",
        coords.size(),
        num_axes)};
  }
  if (!declared.empty() && declared.size() != num_axes) {
    return std::unexpected {std::format(
        "{} declared grids for {} axes", declared.size(), num_axes)};
  }
  const std::size_t num_points = coords.size() / num_axes;

  LambdaGrid g;
  g.m_axis_names_.assign(axis_names.begin(), axis_names.end());
  g.m_num_points_ = num_points;
  g.m_grids_.resize(num_axes);
  for (std::size_t j = 0; j < num_axes; ++j) {
    auto& grid = g.m_grids_[j];
    if (!declared.empty() && !declared[j].empty()) {
      grid = declared[j];
      for (std::size_t i = 0; i < grid.size(); ++i) {
        if (!std::isfinite(grid[i])) {
          return std::unexpected {std::format("{}: grid value {} is not finite",
                                              lambda_axis_label(axis_names, j),
                                              grid[i])};
        }
        if (i > 0 && !(grid[i] > grid[i - 1])) {
          return std::unexpected {
              std::format("{}: grid is not strictly increasing ({} after {})",
                          lambda_axis_label(axis_names, j),
                          grid[i],
                          grid[i - 1])};
        }
      }
    } else {
      grid.reserve(num_points);
      for (std::size_t k = 0; k < num_points; ++k) {
        const double c = coords[(k * num_axes) + j];
        if (!std::isfinite(c)) {
          return std::unexpected {
              std::format("{}: coordinate {} of point {} is not finite",
                          lambda_axis_label(axis_names, j),
                          c,
                          k + 1)};
        }
        grid.push_back(c);
      }
      std::ranges::sort(grid);
      const auto dup = std::ranges::unique(grid, lambda_same_coord);
      grid.erase(dup.begin(), dup.end());
    }
  }

  // Node index (row-major): strides and the node → point map.
  g.m_strides_.assign(num_axes, 1);
  std::size_t nodes = 1;
  for (std::size_t j = num_axes; j-- > 0;) {
    g.m_strides_[j] = nodes;
    const auto size = g.m_grids_[j].size();
    if (size != 0 && nodes > max_nodes / size) {
      return std::unexpected {std::format(
          "the grid has more than {} nodes; resample the table", max_nodes)};
    }
    nodes *= size;
  }
  g.m_node_point_.assign(nodes, -1);
  for (std::size_t k = 0; k < num_points; ++k) {
    std::size_t node = 0;
    for (std::size_t j = 0; j < num_axes; ++j) {
      const double c = coords[(k * num_axes) + j];
      const auto pos = lambda_find_breakpoint(g.m_grids_[j], c);
      if (!pos) {
        return std::unexpected {
            std::format("{}: coordinate {} of point {} is not on the declared "
                        "grid",
                        lambda_axis_label(axis_names, j),
                        c,
                        k + 1)};
      }
      node += *pos * g.m_strides_[j];
    }
    if (g.m_node_point_[node] >= 0) {
      return std::unexpected {
          std::format("point {} duplicates point {} (same coordinates)",
                      k + 1,
                      g.m_node_point_[node] + 1)};
    }
    g.m_node_point_[node] = static_cast<std::int64_t>(k);
  }
  return g;
}

std::optional<std::size_t> LambdaGrid::point_at(
    std::span<const std::size_t> node) const
{
  if (node.size() != m_grids_.size()) {
    return std::nullopt;
  }
  std::size_t flat = 0;
  for (std::size_t j = 0; j < node.size(); ++j) {
    if (node[j] >= m_grids_[j].size()) {
      return std::nullopt;
    }
    flat += node[j] * m_strides_[j];
  }
  const auto p = m_node_point_[flat];
  if (p < 0) {
    return std::nullopt;
  }
  return static_cast<std::size_t>(p);
}

std::expected<std::vector<LambdaWeight>, std::string> LambdaGrid::weights(
    std::span<const double> s, bool clamp) const
{
  const std::size_t n = m_grids_.size();
  if (s.size() != n) {
    return std::unexpected {
        std::format("{} coordinates for a table of {} axes", s.size(), n)};
  }

  // Per axis: the lower breakpoint of the cell and the local coordinate.
  std::vector<std::size_t> lo(n, 0);
  std::vector<double> t(n, 0.0);
  for (std::size_t j = 0; j < n; ++j) {
    const auto& g = m_grids_[j];
    double c = s[j];
    if (!std::isfinite(c)) {
      return std::unexpected {std::format("{}: state {} is not finite",
                                          lambda_axis_label(m_axis_names_, j),
                                          c)};
    }
    const double first = g.front();
    const double last = g.back();
    const bool below = c < first && !lambda_same_coord(c, first);
    const bool above = c > last && !lambda_same_coord(c, last);
    if (below || above) {
      if (!clamp) {
        return std::unexpected {
            std::format("{}: state {} is outside the table range [{}, {}]",
                        lambda_axis_label(m_axis_names_, j),
                        c,
                        first,
                        last)};
      }
      c = below ? first : last;
    }
    if (g.size() == 1) {
      continue;  // lo 0, t 0: the single breakpoint
    }
    const auto it = std::ranges::upper_bound(g, c);
    auto cell = static_cast<std::size_t>(it - g.begin());
    cell = std::clamp<std::size_t>(cell, 1, g.size() - 1) - 1;
    lo[j] = cell;
    t[j] = std::clamp((c - g[cell]) / (g[cell + 1] - g[cell]), 0.0, 1.0);
    if (lambda_same_coord(c, g[cell])) {
      t[j] = 0.0;
    } else if (lambda_same_coord(c, g[cell + 1])) {
      t[j] = 1.0;
    }
  }

  std::vector<LambdaWeight> out;
  const auto finish = [&]
  {
    std::ranges::sort(out, {}, &LambdaWeight::point);
    return out;
  };

  // Multilinear: every corner with a non-zero weight must be present.
  {
    const std::size_t corners = std::size_t {1} << n;
    bool complete = true;
    std::vector<std::size_t> node(n, 0);
    for (std::size_t mask = 0; mask < corners && complete; ++mask) {
      double w = 1.0;
      for (std::size_t j = 0; j < n; ++j) {
        const bool up = ((mask >> j) & 1U) != 0U;
        w *= up ? t[j] : 1.0 - t[j];
        node[j] = lo[j] + (up ? 1 : 0);
      }
      if (w <= 0.0) {
        continue;
      }
      const auto p = point_at(node);
      if (!p) {
        complete = false;
        break;
      }
      out.push_back({.point = *p, .weight = w});
    }
    if (complete) {
      return finish();
    }
    out.clear();
  }

  // Kuhn simplex: axes by decreasing local coordinate (ties by index).
  // The Freudenthal triangulation of the cell splits it along the
  // diagonal lo -> lo + 1; a cell missing that far corner (the edge of a
  // trapezoid table) has no complete simplex on it.  The reflected
  // triangulations (axis j flipped: local coordinate 1 - t_j, walking
  // down from lo_j + 1) split along the other diagonals; the first one
  // whose simplex around s has every vertex present is used.  Mask 0 is
  // the plain Kuhn split, so a cell it covers is unchanged.
  const std::size_t reflections = std::size_t {1} << n;
  std::vector<double> tr(n, 0.0);
  std::vector<std::size_t> order(n);
  std::vector<std::size_t> node(n, 0);
  for (std::size_t mask = 0; mask < reflections; ++mask) {
    const auto flipped = [&](std::size_t j)
    { return ((mask >> j) & 1U) != 0U; };
    for (std::size_t j = 0; j < n; ++j) {
      tr[j] = flipped(j) ? 1.0 - t[j] : t[j];
      node[j] = lo[j] + (flipped(j) ? 1 : 0);
    }
    std::ranges::iota(order, std::size_t {0});
    std::ranges::stable_sort(
        order, [&](std::size_t a, std::size_t b) { return tr[a] > tr[b]; });
    bool complete = true;
    for (std::size_t i = 0; i <= n; ++i) {
      // Vertex i = base + e_{order[0]} + ... + e_{order[i-1]} (each step
      // towards the far side of a reflected axis is a step down).
      if (i > 0) {
        const auto j = order[i - 1];
        if (flipped(j)) {
          --node[j];
        } else {
          ++node[j];
        }
      }
      const double upper = i == 0 ? 1.0 : tr[order[i - 1]];
      const double lower = i == n ? 0.0 : tr[order[i]];
      const double w = upper - lower;
      if (w <= 0.0) {
        continue;
      }
      const auto p = point_at(node);
      if (!p) {
        complete = false;
        break;
      }
      out.push_back({.point = *p, .weight = w});
    }
    if (complete) {
      return finish();
    }
    out.clear();
  }

  std::string coords;
  for (std::size_t j = 0; j < n; ++j) {
    coords += std::format("{}{}", j == 0 ? "" : ", ", s[j]);
  }
  return std::unexpected {
      std::format("state ({}) is outside the table domain (the cell around "
                  "it has missing points)",
                  coords)};
}

double lambda_dot(std::span<const LambdaWeight> lambdas,
                  std::span<const double> values,
                  std::size_t stride,
                  std::size_t offset) noexcept
{
  double v = 0.0;
  for (const auto& l : lambdas) {
    v += l.weight * values[(l.point * stride) + offset];
  }
  return v;
}

}  // namespace gtopt
