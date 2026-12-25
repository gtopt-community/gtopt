/**
 * @file      demand_loss_estimate.hpp
 * @brief     Analytic line losses of a solved cascade level, handed to the
 *            next level as a demand loss factor
 * @date      2026-12-21
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * `cascade_options.level_array[].transition.demand_loss_estimate =
 * previous_level`: the previous level runs WITHOUT line losses; from its
 * last forward pass (or simulation pass) the cascade computes
 *
 *   loss_l = R_l / V_l² · f_l²   [MW]     (`line_losses::analytic_loss`)
 *
 * and one factor per (stage, block)
 *
 *   ε_tb = scale · Σ_s p_s Σ_l loss_lstb / Σ_s p_s Σ_d served_dstb
 *
 * which the level adds to the `Demand.lossfactor` of every electrical
 * demand (battery-charge and pump loads excluded), so it serves the losses
 * without any loss variable or row.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <gtopt/block.hpp>
#include <gtopt/error.hpp>
#include <gtopt/line_losses.hpp>
#include <gtopt/lp_scaling.hpp>
#include <gtopt/sparse_col.hpp>
#include <gtopt/stage.hpp>
#include <gtopt/uid.hpp>

namespace gtopt
{

/// Analytic losses and served demand of one (scenario, stage, block) of a
/// solved LP (`SystemLP::capture_demand_losses`).
struct DemandLossCell
{
  StageUid stage {};
  BlockUid block {};
  double probability {0.0};  ///< scenario probability
  double duration {0.0};  ///< block duration [h]
  double loss {0.0};  ///< Σ_l analytic loss [MW]
  double demand {0.0};  ///< Σ_d served load, synthetic loads excluded [MW]
  std::size_t flows {0};  ///< lines with a flow variable
};

/// What a forward solve needs to compute its `DemandLossCell`s from the
/// primal alone.  Recorded once per LP, right after the build, while every
/// element still exists: SDDP / cascade cells drop their `LineLP` /
/// `DemandLP` / `BusLP` wrappers afterwards.  Columns are 4-byte indices
/// and the loss coefficients are shared by the blocks (12 bytes per line
/// and block for a lossless line).
class DemandLossPlan
{
public:
  /// Start a (scenario, stage, block); the `add_*` calls below fill it.
  void begin_cell(StageUid stage,
                  BlockUid block,
                  double probability,
                  double duration);
  /// A line of the current cell: its flow is `Σ sign·x[col]`.
  void add_line(std::span<const std::pair<ColIndex, double>> flow,
                const line_losses::AnalyticLoss& loss);
  /// A demand of the current cell: its load is `Σ x[col] + offset`.
  void add_demand(std::span<const ColIndex> cols, double offset);
  void shrink_to_fit();

  /// The cells of the primal solution @p col_sol.
  [[nodiscard]] std::vector<DemandLossCell> evaluate(
      const ScaledView& col_sol) const;

  [[nodiscard]] std::size_t bytes() const noexcept;

private:
  struct Cell
  {
    StageUid stage {};
    BlockUid block {};
    double probability {0.0};
    double duration {0.0};
    double load_offset {0.0};
    std::uint32_t lines_end {0};  ///< end in `m_lines_`
    std::uint32_t loads_end {0};  ///< end in `m_load_cols_`
  };
  struct LineRef
  {
    std::uint32_t loss {0};  ///< index in `m_losses_`
    std::uint32_t flow_end {0};  ///< end in `m_flow_cols_`
  };
  std::vector<Cell> m_cells_ {};
  std::vector<LineRef> m_lines_ {};
  std::vector<line_losses::AnalyticLoss> m_losses_ {};  ///< distinct values
  /// Position in `m_losses_` by value, used while recording.
  std::map<std::pair<double, double>, std::uint32_t> m_loss_index_ {};
  std::vector<Index> m_flow_cols_ {};  ///< col, or `-col - 1` for a minus sign
  std::vector<Index> m_load_cols_ {};
};

/// Expected analytic losses per (stage, block) and the factor they give.
class DemandLossEstimate
{
public:
  /// Probability-weighted sums of one (stage, block).
  struct Entry
  {
    double probability {0.0};
    double duration {0.0};  ///< [h]
    double loss {0.0};  ///< Σ_s p_s · loss [MW]
    double demand {0.0};  ///< Σ_s p_s · served demand [MW]
  };
  using Key = std::pair<StageUid, BlockUid>;

  /// Factors over the horizon [p.u.], `scale` included.
  struct Summary
  {
    double mean {0.0};  ///< energy-weighted
    double min {0.0};
    double max {0.0};
  };

  DemandLossEstimate() = default;
  /// @p scale multiplies every factor (negative or non-finite: 1).
  explicit DemandLossEstimate(double scale) noexcept;

  /// Add the cells of one solved LP.
  void add(std::span<const DemandLossCell> cells);

  /// The factor added to `Demand.lossfactor` [p.u.]; 0 for an unknown
  /// (stage, block) or one without served demand.
  [[nodiscard]] double factor(StageUid stage, BlockUid block) const noexcept;

  /// Copy of the estimate with another scale.
  [[nodiscard]] DemandLossEstimate with_scale(double scale) const;

  [[nodiscard]] double scale() const noexcept { return m_scale_; }
  [[nodiscard]] bool empty() const noexcept { return m_entries_.empty(); }
  /// True when some line of the source level had a flow variable (false
  /// for a single-bus level).
  [[nodiscard]] bool has_flows() const noexcept { return m_has_flows_; }
  [[nodiscard]] const std::map<Key, Entry>& entries() const noexcept
  {
    return m_entries_;
  }
  [[nodiscard]] Summary summary() const noexcept;
  /// Expected served energy over the horizon [MWh].
  [[nodiscard]] double expected_demand() const noexcept;

  /// Write `stage,block,duration,probability,loss_mw,demand_mw,scale,
  /// lossfactor` (one row per block; loss and demand are expected values).
  [[nodiscard]] std::expected<void, std::string> write_csv(
      const std::filesystem::path& path) const;

  /// Read a table written by `write_csv`; the factors are recomputed from
  /// `loss_mw` / `demand_mw` with @p scale (a restart may change it).
  [[nodiscard]] static std::expected<DemandLossEstimate, Error> load_csv(
      const std::filesystem::path& path, double scale);

private:
  std::map<Key, Entry> m_entries_ {};
  double m_scale_ {1.0};
  bool m_has_flows_ {false};
};

}  // namespace gtopt
