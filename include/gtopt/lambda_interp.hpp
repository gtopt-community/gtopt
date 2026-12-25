/**
 * @file      lambda_interp.hpp
 * @brief     λ-weights of a point in an n-D table (the shared λ helper)
 * @date      Mon Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A table is a set of points on a tensor grid (one sorted list of
 * breakpoints per axis).  The grid may be incomplete: a missing node is
 * absent, never zero (the ADS map is a trapezoid of 1000 of 1287 nodes).
 * For a state ``s`` the helper returns the convex weights
 *
 *     s = Σ_k λ_k · x_k,   Σ_k λ_k = 1,   λ_k ≥ 0
 *
 * over the table points ``x_k`` of the cell that contains ``s``:
 *
 * - **multilinear** when every corner with a non-zero weight is present
 *   (a complete cell, or ``s`` on a face whose corners are present);
 * - **Kuhn simplex** (barycentric on the Freudenthal triangulation of
 *   the cell, or on one of its reflections when the plain split's
 *   simplex needs a missing corner) otherwise, when the n + 1 vertices
 *   of that simplex exist;
 * - an error that names the coordinate when neither is available.
 *
 * Every consumer goes through this one function: the ``OperatingMap``
 * formulations (``fixed``, ``indexed``, ``modes``), the PAMPL
 * ``interp()`` / ``pwl()`` functions and, from stage 2, the λ columns of
 * ``hull`` / ``sos2`` / ``simplex``.  A value computed by two of them is
 * therefore bit-identical.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace gtopt
{

/// Weight of one table point in an interpolation.
struct LambdaWeight
{
  std::size_t point {0};  ///< Index of the point in the table
  double weight {0.0};  ///< Convex weight, in (0, 1]
};

/// Domain shape of a table.
enum class LambdaDomain : uint8_t
{
  rectangular = 0,  ///< Every grid node is a point
  partial = 1,  ///< Some grid nodes are absent (sos2 not allowed)
};

/**
 * @brief A table's grid and its node → point index.
 *
 * Built once from the point coordinates; pure, no LP.
 */
class LambdaGrid
{
public:
  /// Largest number of grid nodes (product of the axis sizes).
  static constexpr std::size_t max_nodes = 10'000'000;

  /**
   * @brief Build the grid of @p coords (K points × n axes, row-major).
   *
   * @param num_axes  n ≥ 1.
   * @param coords    K·n coordinates.
   * @param declared  Optional declared grid per axis (empty = derive the
   *                  sorted distinct coordinates).  A declared grid must
   *                  be strictly increasing and contain every coordinate.
   * @param axis_names  Axis names for the error messages (may be empty).
   * @return The grid, or an error: a non-monotone declared grid, a
   *         coordinate off the declared grid, a duplicate point, a
   *         non-finite coordinate, or too many nodes.
   */
  [[nodiscard]] static std::expected<LambdaGrid, std::string> build(
      std::size_t num_axes,
      std::span<const double> coords,
      std::span<const std::vector<double>> declared = {},
      std::span<const std::string> axis_names = {});

  [[nodiscard]] std::size_t num_axes() const noexcept
  {
    return m_grids_.size();
  }
  [[nodiscard]] std::size_t num_points() const noexcept
  {
    return m_num_points_;
  }
  [[nodiscard]] std::span<const double> grid(std::size_t axis) const
  {
    return m_grids_.at(axis);
  }
  [[nodiscard]] LambdaDomain domain() const noexcept
  {
    return m_num_points_ == m_node_point_.size() ? LambdaDomain::rectangular
                                                 : LambdaDomain::partial;
  }
  /// Point at the grid node of multi-index @p node; nullopt if absent.
  [[nodiscard]] std::optional<std::size_t> point_at(
      std::span<const std::size_t> node) const;

  /**
   * @brief λ-weights of the state @p s (one coordinate per axis).
   *
   * @param clamp  Clamp each coordinate to its axis range instead of
   *               failing (`extrapolate: "clamp"`).  A missing cell
   *               inside the range is an error even with clamp.
   * @return Weights in increasing point order, summing to 1 (each > 0),
   *         or an error naming the coordinate.
   */
  [[nodiscard]] std::expected<std::vector<LambdaWeight>, std::string> weights(
      std::span<const double> s, bool clamp = false) const;

private:
  std::vector<std::vector<double>> m_grids_ {};
  std::vector<std::string> m_axis_names_ {};
  /// Node (row-major over the grids) → point index, -1 when absent.
  std::vector<std::int64_t> m_node_point_ {};
  std::vector<std::size_t> m_strides_ {};
  std::size_t m_num_points_ {0};
};

/// Σ_k λ_k · values[point_k · stride + offset]: the interpolated value.
[[nodiscard]] double lambda_dot(std::span<const LambdaWeight> lambdas,
                                std::span<const double> values,
                                std::size_t stride,
                                std::size_t offset) noexcept;

}  // namespace gtopt
