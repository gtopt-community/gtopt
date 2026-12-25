/**
 * @file      flow_ramp_lp.hpp
 * @brief     LP rows of a FlowRamp (hydro outflow ramp / daily band)
 * @date      Mon Dec 21 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `FlowRampRows` is a member helper of the elements that own a flow
 * column (`WaterwayLP`, `TurbineLP`).  It writes, on chronological
 * stages only, the ramp and daily-band rows of a `FlowRamp` over the
 * owner's per-block flow columns:
 *
 * ```text
 *   ramp_up:    q_b − q_prev − s⁺_b ≤  R_up · Δh_b
 *   ramp_down:  q_prev − q_b − s⁻_b ≤  R_dn · Δh_b
 *   band_max:   q_b − M_d ≤ 0,   band_min:  q_b − m_d ≥ 0   (b ∈ day d)
 *   daily_band: M_d − m_d − s_d ≤ B
 * ```
 *
 * `q_prev` of the first block: the last block of the same stage on a
 * periodic stage (wrap), the last block of the previous stage when that
 * stage is in the same LP (monolithic / same phase), the constant
 * `initial_flow` at the horizon start, nothing at a phase boundary.
 * The slacks exist only in soft mode.
 */

#pragma once

#include <string_view>

#include <gtopt/basic_types.hpp>
#include <gtopt/flow_ramp.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/lp_class_name.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/sparse_row.hpp>

namespace gtopt
{

class SystemContext;
class ScenarioLP;
class StageLP;
class LinearProblem;
class OutputContext;

/// Per-owner inputs of `FlowRampRows::add_to_lp`.
struct FlowRampOwner
{
  LPClassName class_name;  ///< Owner class (row labels / outputs)
  Uid uid {unknown_uid};  ///< Owner uid
  /// Default energy factor [MW per m³/s] of the owner (turbine conversion
  /// rate; 1 for a waterway) when `FlowRamp.energy_factor` is unset.
  double energy_factor {1.0};
};

class FlowRampRows
{
public:
  static constexpr std::string_view RampUpName {"flow_ramp_up"};
  static constexpr std::string_view RampDownName {"flow_ramp_down"};
  static constexpr std::string_view RampUpSlackName {"flow_ramp_up_slack"};
  static constexpr std::string_view RampDownSlackName {"flow_ramp_down_slack"};
  static constexpr std::string_view BandMaxName {"flow_band_max"};
  static constexpr std::string_view BandMinName {"flow_band_min"};
  static constexpr std::string_view BandName {"flow_daily_band"};
  static constexpr std::string_view BandSlackName {"flow_daily_band_slack"};

  /// The previous stage whose flow columns live in the same LP (same
  /// phase, chronological), or nullptr (horizon start, phase boundary).
  [[nodiscard]] static const StageLP* linked_prev_stage(
      const SystemContext& sc, const StageLP& stage) noexcept;

  /// True when this is the first stage of the horizon (the only stage
  /// whose first block ramps from `initial_flow`).
  [[nodiscard]] static bool is_horizon_start(const SystemContext& sc,
                                             const StageLP& stage) noexcept;

  /// Write the rows of @p ramp over @p cols (the owner's per-block flow
  /// columns of this cell).  @p prev_cols: the owner's flow columns of
  /// `linked_prev_stage(sc, stage)`, or nullptr.  Returns the number of
  /// rows written (0 when the option is off, the stage is not
  /// chronological or the ramp has no limit).
  int add_to_lp(const SystemContext& sc,
                const ScenarioLP& scenario,
                const StageLP& stage,
                LinearProblem& lp,
                const FlowRamp& ramp,
                const FlowRampOwner& owner,
                const BIndexHolder<ColIndex>& cols,
                const BIndexHolder<ColIndex>* prev_cols);

  /// Emit the row duals / slack solutions (empty when nothing was built).
  void add_to_output(OutputContext& out,
                     std::string_view cname,
                     const Id& pid) const;

  [[nodiscard]] const auto& ramp_up_rows() const noexcept { return m_up_rows_; }
  [[nodiscard]] const auto& ramp_down_rows() const noexcept
  {
    return m_dn_rows_;
  }
  [[nodiscard]] const auto& band_rows() const noexcept { return m_band_rows_; }
  [[nodiscard]] const auto& band_max_cols() const noexcept
  {
    return m_band_max_cols_;
  }
  [[nodiscard]] const auto& band_min_cols() const noexcept
  {
    return m_band_min_cols_;
  }
  [[nodiscard]] const auto& ramp_up_slack_cols() const noexcept
  {
    return m_up_slack_;
  }
  [[nodiscard]] const auto& ramp_down_slack_cols() const noexcept
  {
    return m_dn_slack_;
  }
  [[nodiscard]] const auto& band_slack_cols() const noexcept
  {
    return m_band_slack_;
  }

private:
  STBIndexHolder<RowIndex> m_up_rows_;
  STBIndexHolder<RowIndex> m_dn_rows_;
  STBIndexHolder<ColIndex> m_up_slack_;
  STBIndexHolder<ColIndex> m_dn_slack_;
  /// Daily band: keyed by the first block of each day.
  STBIndexHolder<RowIndex> m_band_rows_;
  STBIndexHolder<ColIndex> m_band_max_cols_;
  STBIndexHolder<ColIndex> m_band_min_cols_;
  STBIndexHolder<ColIndex> m_band_slack_;
};

}  // namespace gtopt
