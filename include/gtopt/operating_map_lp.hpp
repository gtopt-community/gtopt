/**
 * @file      operating_map_lp.hpp
 * @brief     LP side of an OperatingMap (stage 1: fixed, indexed, modes)
 * @date      Mon Dec 14 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The map adds no column and no row in stage 1.  It owns the table
 * (``MapGeometry``) and the per-block state of its ``schedule`` axes,
 * and gives the host ``CarrierProcessLP`` the ratio of every bound flow
 * per block (``flow_ratio``):
 *
 * - ``indexed``: r_f(b) = value_f(s_b) · factor_f, one host mode;
 * - ``modes`` with ``schedule`` axes: mode k of the host is the k-th
 *   ``choice`` tuple c_k (in `map_choice_tuples` order) and
 *   r_{f,k}(b) = value_f(c_k, s_b) · factor_f;
 * - ``fixed`` and ``modes`` without ``schedule`` axes: constant ratios,
 *   written into the host flows by ``System::expand_operating_maps``.
 *
 * AMPL params (per block): ``ratio_1`` … ``ratio_8`` (binding i),
 * ``state_1`` … ``state_4`` (axis j, schedule axes) and
 * ``capacity_value``.  Outputs: ``ratio_<i>_sol``, ``state_<j>_sol`` and,
 * for ``modes``, ``error_<i>_sol`` = |Σ_k r_k a_k − r(s̄)·Σ_k a_k| with
 * s̄ the activity-weighted mean state (the distance of the time-shared
 * mix from the interpolant at the mean state).
 *
 * Hydro hosts (`host_class` `turbine` / `pump`): the map owns the
 * volume-dependent coefficient of the host's conversion row through a
 * `HeadFactorLink` (the engine of `ReservoirProductionFactor`).  At
 * build it writes `∓k·pf(V_ref[, q_ref])` (the axes' `reference`, else
 * the reservoir `eini` and the flow grid midpoint); `update_lp` then
 * applies `iterative` / `taylor` exactly as RPF does.  Outputs:
 * `state_<j>_sol` (the solved `(eini + efin)/2`, and the flow on a
 * `load` axis) and `ratio_1_sol` (the table at that state × factor).
 */

#pragma once

#include <array>
#include <cstddef>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/head_factor_link.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/object_lp.hpp>
#include <gtopt/operating_map.hpp>
#include <gtopt/operating_map_geometry.hpp>
#include <gtopt/schedule.hpp>
#include <gtopt/user_table.hpp>

namespace gtopt
{

class InputContext;
class LinearProblem;
class OutputContext;
class ReservoirLP;
class ScenarioLP;
class StageLP;
class SystemContext;
class SystemLP;

/// The choice tuples of @p map (coordinates of its `choice` axes, in
/// axis order), sorted lexicographically and unique: mode k of a
/// `modes` host is tuple k.  One empty tuple when the map has no
/// `choice` axis.
[[nodiscard]] std::vector<std::vector<double>> map_choice_tuples(
    const OperatingMap& map, const MapGeometry& geometry);

/// Build the geometry of @p map from its inline `points` (the data of
/// AMPL params is copied into `points` by `System::expand_operating_maps`);
/// an axis with `grid: "set:NAME"` takes the elements of that set in
/// @p sets as its declared grid.
[[nodiscard]] std::expected<MapGeometry, std::string> build_map_geometry(
    const OperatingMap& map, std::span<const UserSet> sets = {});

/// Geometry of the multi-dimensional param @p table (one value column,
/// axes = its index sets; a set in @p sets with elements is the declared
/// grid of its axis).  Used by PAMPL `interp()`: the same grid and the
/// same weights as an OperatingMap built from that param.
[[nodiscard]] std::expected<MapGeometry, std::string> build_user_table_geometry(
    const UserTable& table, std::span<const UserSet> sets);

class OperatingMapLP : public ObjectLP<OperatingMap>
{
public:
  using Base = ObjectLP<OperatingMap>;

  /// AMPL params of the flow bindings (`ratio_1` … `ratio_8`).
  static constexpr std::array<std::string_view, operating_map_max_flows>
      RatioNames {
          "ratio_1",
          "ratio_2",
          "ratio_3",
          "ratio_4",
          "ratio_5",
          "ratio_6",
          "ratio_7",
          "ratio_8",
      };
  /// AMPL params of the axes (`state_1` … `state_4`).
  static constexpr std::array<std::string_view, operating_map_max_axes>
      StateNames {
          "state_1",
          "state_2",
          "state_3",
          "state_4",
      };
  /// Output streams of the `modes` interpolation error per binding.
  static constexpr std::array<std::string_view, operating_map_max_flows>
      ErrorNames {
          "error_1",
          "error_2",
          "error_3",
          "error_4",
          "error_5",
          "error_6",
          "error_7",
          "error_8",
      };
  static constexpr std::string_view CapacityValueName {"capacity_value"};

  explicit OperatingMapLP(const OperatingMap& pmap, const InputContext& ic);

  [[nodiscard]] constexpr auto&& operating_map(this auto&& self) noexcept
  {
    return self.object();
  }

  [[nodiscard]] MapFormulation formulation() const noexcept
  {
    return m_formulation_;
  }
  [[nodiscard]] MapHostClass host_class() const noexcept
  {
    return m_host_class_;
  }
  /// The hydro engine (rows, columns, reservoir caches); empty for a
  /// `carrier_process` map.
  [[nodiscard]] const HeadFactorLink& head_link() const noexcept
  {
    return m_link_;
  }
  [[nodiscard]] const MapGeometry& geometry() const noexcept
  {
    return m_geometry_;
  }

  /// True when the map is on the `CarrierProcess` @p host_uid /
  /// @p host_name (never for a hydro map).
  [[nodiscard]] bool hosts(Uid host_uid, std::string_view host_name) const;

  /// True when the map gives per-block ratios (`indexed`, or `modes`
  /// with a `schedule` axis); otherwise the host flows already carry
  /// the ratios.
  [[nodiscard]] bool has_block_ratios() const noexcept
  {
    return m_block_ratios_;
  }

  /**
   * @brief Ratio of the host flow @p index on side @p output at block
   *        @p b, or nullopt when no binding covers that flow.
   *
   * @param num_flows Number of host flows on that side (after the mode
   *                  expansion: original flows × modes).
   * @return The ratio, nullopt, or an error naming the state when it is
   *         outside the table's domain.
   */
  [[nodiscard]] std::expected<std::optional<double>, std::string> flow_ratio(
      bool output,
      std::size_t index,
      std::size_t num_flows,
      StageUid s,
      BlockUid b) const;

  /// State of block @p b (one coordinate per axis; `choice` axes take
  /// the coordinate of choice tuple @p mode).
  [[nodiscard]] std::vector<double> state_at(StageUid s,
                                             BlockUid b,
                                             std::size_t mode = 0) const;

  bool add_to_lp(SystemContext& sc,
                 const ScenarioLP& scenario,
                 const StageLP& stage,
                 LinearProblem& lp);

  bool add_to_output(OutputContext& out) const;

  /// `iterative` / `taylor` on a hydro host (`HeadFactorLink::update_lp`);
  /// 0 for every other map.
  [[nodiscard]] int update_lp(SystemLP& sys,
                              const ScenarioLP& scenario,
                              const StageLP& stage);

  /// The table as a hydro curve `pf(V, q) = value(V, q) × factor`, with
  /// exact slopes of the interpolant (one-sided at a grid line, the
  /// smaller of the two).  Only for a hydro map.
  class HydroCurve final : public HeadFactorCurve
  {
  public:
    explicit HydroCurve(const OperatingMapLP& map) noexcept
        : m_map_(&map)
    {
    }
    [[nodiscard]] double value(double volume, double flow) const override;
    [[nodiscard]] double volume_slope(double volume,
                                      double flow) const override;
    [[nodiscard]] double flow_slope(double volume, double flow) const override;
    [[nodiscard]] double max_value(double lo, double hi) const override;
    [[nodiscard]] double max_breakpoint() const override;
    [[nodiscard]] bool has_volume_slope() const override;
    [[nodiscard]] bool depends_on_flow() const override;

  private:
    /// Slope of the interpolant along axis @p axis at (V, q).
    [[nodiscard]] double slope_along(std::size_t axis,
                                     double volume,
                                     double flow) const;
    const OperatingMapLP* m_map_;
  };

  /// The hydro curve of this map (a view; build per use).
  [[nodiscard]] HydroCurve hydro_curve() const noexcept
  {
    return HydroCurve {*this};
  }

  /// @name Parameter accessors for PAMPL user-constraint resolution
  /// @{
  [[nodiscard]] std::optional<double> param_ratio(std::size_t binding,
                                                  StageUid s,
                                                  BlockUid b) const;
  [[nodiscard]] std::optional<double> param_state(std::size_t axis,
                                                  StageUid s,
                                                  BlockUid b) const;
  [[nodiscard]] std::optional<double> param_capacity_value(StageUid s,
                                                           BlockUid b) const;
  /// `ratio_<I+1>` as a fixed-arity accessor (AMPL registry shims).
  template<std::size_t I>
  [[nodiscard]] std::optional<double> param_ratio_n(StageUid s,
                                                    BlockUid b) const
  {
    return param_ratio(I, s, b);
  }
  /// `state_<J+1>` as a fixed-arity accessor (AMPL registry shims).
  template<std::size_t J>
  [[nodiscard]] std::optional<double> param_state_n(StageUid s,
                                                    BlockUid b) const
  {
    return param_state(J, s, b);
  }
  /// @}

private:
  bool add_hydro_to_lp(SystemContext& sc,
                       const ScenarioLP& scenario,
                       const StageLP& stage,
                       LinearProblem& lp);
  bool add_hydro_output(OutputContext& out) const;
  /// Hydro: the table value × factor at (V, q), coordinates clamped to
  /// the grid.
  [[nodiscard]] double hydro_value(double volume, double flow) const;
  void init_hydro(const InputContext& ic);

  /// Effective ratio of binding @p binding at block @p b, choice tuple
  /// @p mode (value × factor).
  [[nodiscard]] std::expected<double, std::string> binding_ratio(
      std::size_t binding, std::size_t mode, StageUid s, BlockUid b) const;

  MapGeometry m_geometry_ {};
  MapFormulation m_formulation_ {MapFormulation::indexed};
  bool m_clamp_ {false};
  bool m_block_ratios_ {false};
  std::vector<MapAxisSource> m_sources_ {};
  std::vector<OptTBRealSched> m_axis_values_ {};
  std::vector<std::vector<double>> m_choices_ {};
  /// Per binding: the value column, the factor and the host flow.
  struct Binding
  {
    std::size_t value {0};
    double factor {1.0};
    MapFlowRef flow {};
  };
  std::vector<Binding> m_bindings_ {};
  std::optional<std::size_t> m_capacity_value_ {};

  /// Hydro hosts: the host class, the volume / flow axes, the bound
  /// value and its factor, the sorted axis grids, and the engine.
  MapHostClass m_host_class_ {MapHostClass::carrier_process};
  std::size_t m_volume_axis_ {0};
  std::optional<std::size_t> m_flow_axis_ {};
  std::size_t m_hydro_value_ {0};
  double m_hydro_factor_ {1.0};
  std::vector<std::vector<double>> m_axis_grids_ {};
  bool m_volume_slope_ {false};
  HeadFactorLink m_link_ {};

  /// Host activity columns per mode, copied at `add_to_lp` (outputs).
  std::vector<STBIndexHolder<ColIndex>> m_host_cols_ {};
  /// Scenario / stage / block cells the map was built for (outputs).
  STBIndexHolder<double> m_cells_ {};
};

using OperatingMapLPSId = ObjectSingleId<OperatingMapLP>;

static_assert(OperatingMapLP::Element::class_name
                  == LPClassName {"OperatingMap"},
              "OperatingMap::class_name must remain \"OperatingMap\"");

}  // namespace gtopt
