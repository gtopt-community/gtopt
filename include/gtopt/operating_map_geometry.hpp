/**
 * @file      operating_map_geometry.hpp
 * @brief     Pure preprocessing of an OperatingMap table (no LP)
 * @date      Mon Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Built once per map: the grid and domain shape (``LambdaGrid``), the
 * value columns, an affine least-squares fit of every value with its
 * errors, and the local noise of every value (the largest deviation of
 * a node from the straight line through its two neighbours along an
 * axis, which is also the midpoint error of linear interpolation).  The
 * report is logged at INFO when the map is built.
 */

#pragma once

#include <cstddef>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/lambda_interp.hpp>

namespace gtopt
{

/// Fit and noise summary of one value column.
struct MapValueFit
{
  double min {0.0};  ///< Smallest value
  double max {0.0};  ///< Largest value
  double affine_max_abs {0.0};  ///< Largest |v − affine fit|
  double affine_rms {0.0};  ///< RMS of v − affine fit
  double noise_max_abs {0.0};  ///< Largest second-difference deviation
  /// Coefficients of the affine fit in normalised coordinates
  /// u_j = (s_j − min_j) / (max_j − min_j): c0 + Σ c_j u_j.
  std::vector<double> coeffs {};

  /// @p abs relative to max(|min|, |max|) (0 for an all-zero column).
  [[nodiscard]] double relative(double abs) const noexcept;
};

/// Inputs of `MapGeometry::build` (row-major, K points).
struct MapGeometryInput
{
  std::vector<std::string> axis_names {};
  std::vector<std::string> value_names {};
  std::vector<double> coords {};  ///< K × axes
  std::vector<double> values {};  ///< K × values
  std::vector<std::vector<double>> declared_grids {};  ///< empty = derive
};

/**
 * @brief Grid, values, fits and report of one map table.
 */
class MapGeometry
{
public:
  [[nodiscard]] static std::expected<MapGeometry, std::string> build(
      MapGeometryInput input);

  [[nodiscard]] const LambdaGrid& grid() const noexcept { return m_grid_; }
  [[nodiscard]] std::size_t num_axes() const noexcept
  {
    return m_axis_names_.size();
  }
  [[nodiscard]] std::size_t num_values() const noexcept
  {
    return m_value_names_.size();
  }
  [[nodiscard]] std::size_t num_points() const noexcept
  {
    return m_grid_.num_points();
  }
  [[nodiscard]] double coord(std::size_t point, std::size_t axis) const
  {
    return m_coords_.at((point * num_axes()) + axis);
  }
  [[nodiscard]] double value(std::size_t point, std::size_t value) const
  {
    return m_values_.at((point * num_values()) + value);
  }
  [[nodiscard]] std::span<const std::string> axis_names() const noexcept
  {
    return m_axis_names_;
  }
  [[nodiscard]] std::span<const std::string> value_names() const noexcept
  {
    return m_value_names_;
  }
  [[nodiscard]] std::span<const MapValueFit> fits() const noexcept
  {
    return m_fits_;
  }

  /// Index of the value column @p name, or nullopt.
  [[nodiscard]] std::optional<std::size_t> value_index(
      std::string_view name) const noexcept;

  /// Value column @p value interpolated at @p s (the `lambda_interp`
  /// weights); an error names the state when it is out of the domain.
  [[nodiscard]] std::expected<double, std::string> eval(
      std::span<const double> s, std::size_t value, bool clamp = false) const;

  /// One-paragraph report: points, grid sizes, domain shape, and per
  /// value its range, affine-fit error and local noise (relative %).
  [[nodiscard]] std::string report() const;

private:
  LambdaGrid m_grid_ {};
  std::vector<std::string> m_axis_names_ {};
  std::vector<std::string> m_value_names_ {};
  std::vector<double> m_coords_ {};
  std::vector<double> m_values_ {};
  std::vector<MapValueFit> m_fits_ {};
};

}  // namespace gtopt
