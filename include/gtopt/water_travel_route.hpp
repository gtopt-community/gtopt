/**
 * @file      water_travel_route.hpp
 * @brief     Shared LP routing (travel time) of a water link
 * @date      Tue Dec  8 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One implementation of the water travel-time model for every element
 * that carries water to a downstream junction: Waterway (`junction_b`),
 * Turbine built-in outlet (`junction_b`), Reservoir spill
 * (`spill_junction`) and FlowRight return / bypass (`junction_b`).
 *
 * The owner builds its release columns as before and, when the link is
 * routed, does NOT credit them to the downstream balance; it hands them
 * to `WaterTravelRoute::add_to_lp`, which adds the per-block `arrival`
 * column (credited to the downstream balance instead), the lag /
 * buffer rows and the cross-phase in-transit state variables.
 * Formulation: docs/formulation/mathematical-formulation.md, "Water
 * Travel Time (Routing)".
 */

#pragma once

#include <array>
#include <cstddef>
#include <functional>
#include <optional>
#include <string_view>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>
#include <gtopt/water_travel_buffer.hpp>
#include <gtopt/water_travel_mode.hpp>

namespace gtopt
{

class SystemContext;
class StageLP;
class LinearProblem;
class OutputContext;

/// Column / row / state names of one routed link.  Static storage: the
/// names are kept by reference in StateVariable keys and LP labels.
struct WaterTravelNames
{
  std::string_view arrival;
  std::string_view transit;
  std::string_view transit_ini;
  std::array<std::string_view, max_water_travel_buffers> buffer;
  std::array<std::string_view, max_water_travel_buffers> buffer_ini;
};

/// Names of the link owned by Waterway, Turbine and FlowRight.
inline constexpr WaterTravelNames water_travel_names {
    .arrival = "arrival",
    .transit = "transit",
    .transit_ini = "transit_ini",
    .buffer =
        {
            "buffer_1",
            "buffer_2",
            "buffer_3",
            "buffer_4",
            "buffer_5",
            "buffer_6",
            "buffer_7",
            "buffer_8",
        },
    .buffer_ini =
        {
            "buffer_1_ini",
            "buffer_2_ini",
            "buffer_3_ini",
            "buffer_4_ini",
            "buffer_5_ini",
            "buffer_6_ini",
            "buffer_7_ini",
            "buffer_8_ini",
        },
};

/// Names of the Reservoir spill link (`spill_` prefix: a reservoir has
/// other columns, and its spill is not its only water path).
inline constexpr WaterTravelNames water_travel_spill_names {
    .arrival = "spill_arrival",
    .transit = "spill_transit",
    .transit_ini = "spill_transit_ini",
    .buffer =
        {
            "spill_buffer_1",
            "spill_buffer_2",
            "spill_buffer_3",
            "spill_buffer_4",
            "spill_buffer_5",
            "spill_buffer_6",
            "spill_buffer_7",
            "spill_buffer_8",
        },
    .buffer_ini =
        {
            "spill_buffer_1_ini",
            "spill_buffer_2_ini",
            "spill_buffer_3_ini",
            "spill_buffer_4_ini",
            "spill_buffer_5_ini",
            "spill_buffer_6_ini",
            "spill_buffer_7_ini",
            "spill_buffer_8_ini",
        },
};

/// True when the links of @p stage route with the periodic wrap
/// (`WaterTravelRoute::add_lag_periodic` / `add_buffer_periodic`):
/// `model_options.periodic_water_travel` on (default off) and the stage is a
/// block-sampled periodic stage (`Stage.periodic`, default: `period_hours`
/// set).  Point-sampled stages (`sampling = "point"`) never wrap.
[[nodiscard]] bool periodic_water_travel_stage(const SystemContext& sc,
                                               const StageLP& stage);

/// Effective routing of a link on @p stage: `none` when the global
/// switch `model_options.use_water_travel_time` is off, the link has no
/// downstream junction, or `travel_time <= 0`; `none` too on the
/// non-periodic (load-duration) stages of SDDP / cascade (an INFO line);
/// else the resolved mode (periodic wrap on periodic stages, the
/// chronological chain on the other stages of a monolithic solve).
[[nodiscard]] WaterTravelMode resolve_water_travel_mode(
    const SystemContext& sc,
    const StageLP& stage,
    const WaterTravelFields& f,
    bool has_downstream);

/**
 * @brief LP routing of one water link (lag or linear-reservoir buffer).
 *
 * Member of the owning element's LP object; one instance per link.
 */
class WaterTravelRoute
{
public:
  /// Release columns per block [m³/s]; their sum is the link's release.
  using SourceCols = BIndexHolder<std::vector<ColIndex>>;

  /// Identity and parameters of the link.
  struct Link
  {
    LPClassName class_name;
    Uid uid {unknown_uid};
    const WaterTravelNames* names {&water_travel_names};
    /// Class names of the buffer storages (buffer mode).
    const WaterTravelBufferClasses* buffer_classes {&waterway_buffer_classes};
    WaterTravelMode mode {WaterTravelMode::none};
    double travel_time {0.0};
    int buffers {1};
    OptReal initial_transit_flow {};
  };

  /// Stage-activity predicate of the link (both ends in service), used
  /// for the stages before this one.
  using ActiveFn = std::function<bool(const StageLP&)>;

  /// Add the routing of (scenario, stage): arrival columns credited
  /// `credit` × arrival to `balance_rows_b`, plus lag / buffer rows and
  /// the in-transit state.  `link.mode` must be lag or buffer.
  void add_to_lp(SystemContext& sc,
                 const ScenarioLP& scenario,
                 const StageLP& stage,
                 LinearProblem& lp,
                 const Link& link,
                 const SourceCols& sources,
                 const BIndexHolder<RowIndex>& balance_rows_b,
                 double credit,
                 const ActiveFn& active);

  /// Emit `<arrival>_sol`, `<transit>_sol` and `<buffer_i>_sol`.
  void add_to_output(OutputContext& out,
                     std::string_view cname,
                     const Id& id,
                     const WaterTravelNames& names) const;

  [[nodiscard]] const auto& arrival_cols() const noexcept
  {
    return m_arrival_cols_;
  }
  [[nodiscard]] const auto& transit_cols() const noexcept
  {
    return m_transit_cols_;
  }
  /// Buffer `i` (0-based) contents per block [hm³].
  [[nodiscard]] const auto& buffer_cols(std::size_t i) const
  {
    return m_buffer_cols_.at(i);
  }
  /// Buffer `i` (0-based) as a storage of the common base (buffer mode;
  /// empty before the first build).
  [[nodiscard]] const auto& buffers() const noexcept { return m_buffers_; }

private:
  struct TransitIn
  {
    std::optional<ColIndex> col {};
    double value {0.0};
  };

  void add_lag(SystemContext& sc,
               const ScenarioLP& scenario,
               const StageLP& stage,
               LinearProblem& lp,
               const Link& link,
               const SourceCols& sources,
               const BIndexHolder<RowIndex>& balance_rows_b,
               double credit,
               const ActiveFn& active);
  void add_buffer(SystemContext& sc,
                  const ScenarioLP& scenario,
                  const StageLP& stage,
                  LinearProblem& lp,
                  const Link& link,
                  const SourceCols& sources,
                  const BIndexHolder<RowIndex>& balance_rows_b,
                  double credit,
                  const ActiveFn& active);
  /// Lag wrapped around the period of a periodic stage (no state).
  void add_lag_periodic(SystemContext& sc,
                        const ScenarioLP& scenario,
                        const StageLP& stage,
                        LinearProblem& lp,
                        const Link& link,
                        const SourceCols& sources,
                        const BIndexHolder<RowIndex>& balance_rows_b,
                        double credit);
  /// Buffers in their periodic steady state on a periodic stage
  /// (stage-local levels, no StorageLP, no state).
  void add_buffer_periodic(SystemContext& sc,
                           const ScenarioLP& scenario,
                           const StageLP& stage,
                           LinearProblem& lp,
                           const Link& link,
                           const SourceCols& sources,
                           const BIndexHolder<RowIndex>& balance_rows_b,
                           double credit);

  /// Release columns of every routed (scenario, stage) of this LP; the
  /// presence of a key marks the stage as built (lag look-back).
  STBIndexHolder<std::vector<ColIndex>> m_sources_;
  STBIndexHolder<ColIndex> m_arrival_cols_;
  STBIndexHolder<RowIndex> m_arrival_rows_;
  STIndexHolder<ColIndex> m_transit_cols_;
  STIndexHolder<RowIndex> m_transit_rows_;
  STIndexHolder<TransitIn> m_transit_in_;
  /// Steady transit X of the periodic stages (lag mode): not a state;
  /// marks the stage as periodic for the look-back of a following
  /// chronological stage, which takes X as its incoming transit.
  STIndexHolder<ColIndex> m_periodic_transit_cols_;
  /// Level columns / balance rows of each buffer, copied from its
  /// StorageLP for the `<buffer_i>` outputs.
  std::array<STBIndexHolder<ColIndex>, max_water_travel_buffers> m_buffer_cols_;
  std::array<STBIndexHolder<RowIndex>, max_water_travel_buffers> m_buffer_rows_;
  /// Outflow law rows `Q_i − S_i / (0.0036·k) = 0` of each buffer.
  std::array<STBIndexHolder<RowIndex>, max_water_travel_buffers>
      m_outflow_rows_;
  /// Buffer storages (StorageLP), built on the first buffer-mode call.
  std::vector<WaterTravelBufferLP> m_buffers_;
};

}  // namespace gtopt
