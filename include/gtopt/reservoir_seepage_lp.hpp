/**
 * @file      reservoir_seepage_lp.hpp
 * @brief     Linear Programming representation of a ReservoirSeepage system
 * @date      Thu Jul 31 01:49:05 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The ReservoirSeepageLP class provides a linear programming (LP) compatible
 * representation of a ReservoirSeepage system for optimization problems.
 *
 * Per-stage slope/constant schedules (from plpmanfi.dat Parquet files)
 * are read at construction time and applied directly to the LP matrix
 * coefficients and RHS during add_to_lp() — analogous to how
 * ReservoirProductionFactor updates the turbine conversion-rate coefficient.
 *
 * When the ReservoirSeepage has piecewise-linear segments, update_lp() selects
 * the active segment based on the reservoir's current volume (vini from
 * the previous phase) and updates the LP constraint coefficients and RHS.
 */

#pragma once

#include <algorithm>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/reservoir_lp.hpp>
#include <gtopt/reservoir_seepage.hpp>
#include <gtopt/reservoir_seepage_hull.hpp>
#include <gtopt/schedule.hpp>
#include <gtopt/sddp_common.hpp>
#include <gtopt/seepage_check_enums.hpp>
#include <gtopt/update_context.hpp>
#include <gtopt/waterway_lp.hpp>

namespace gtopt
{

// Forward declaration to avoid circular includes (system_lp.hpp includes
// reservoir_seepage_lp.hpp).
class SystemLP;
class SimulationLP;

/**
 * @brief Seepage formulation of one reservoir's piecewise seepage
 *
 * `mode` (`model_options.seepage_mode`) applies to the reservoir when
 * `reservoirs` (`model_options.seepage_mode_reservoirs`) is unset, empty,
 * holds the entry `"all"`, or lists the reservoir by uid or name; any
 * other reservoir gets @p others (the built-in default
 * `PlanningOptionsLP::default_seepage_mode`, `convex_hull`).
 */
[[nodiscard]] SeepageMode effective_seepage_mode(
    SeepageMode mode,
    const std::optional<std::vector<SingleId>>& reservoirs,
    Uid reservoir_uid,
    std::string_view reservoir_name,
    SeepageMode others) noexcept;

/**
 * @brief LP wrapper for ReservoirSeepage systems
 *
 * Provides methods for LP formulation of seepage constraints while
 * maintaining connections to waterways and reservoirs.
 *
 * Per-stage slope/constant schedules are applied directly as LP matrix
 * coefficients during add_to_lp() for each stage.  When the ReservoirSeepage
 * also has piecewise-linear segments, update_lp() is called by the SDDP
 * solver (or monolithic solver between phases) to re-evaluate the
 * seepage function at the current reservoir volume and override the
 * constraint coefficients.
 */
class ReservoirSeepageLP : public ObjectLP<ReservoirSeepage>
{
public:
  static constexpr std::string_view SeepageName {"seepage"};
  /// `seepage_mode = exact_mip`: piece-selection binary (one per piece of
  /// the curve and stage) and its stage rows (`Σ z = 1`, efin range).
  static constexpr std::string_view SeepagePieceName {"seepage_piece"};
  static constexpr std::string_view SeepagePickName {"seepage_pick"};

  /// Constructs a ReservoirSeepageLP from a ReservoirSeepage and input context.
  /// Initialises per-stage slope/constant schedules from the seepage
  /// object's `slope` and `constant` FieldSched fields.
  explicit ReservoirSeepageLP(const ReservoirSeepage& pseepage,
                              InputContext& ic);

  [[nodiscard]] constexpr auto&& seepage(this auto&& self) noexcept
  {
    return self.object();
  }

  [[nodiscard]] constexpr auto reservoir_sid() const noexcept
  {
    return ReservoirLPSId {seepage().reservoir};
  }
  [[nodiscard]] constexpr auto waterway_sid() const noexcept
  {
    return WaterwayLPSId {seepage().waterway};
  }

  [[nodiscard]] bool add_to_lp(SystemContext& sc,
                               const ScenarioLP& scenario,
                               const StageLP& stage,
                               LinearProblem& lp);

  [[nodiscard]] bool add_to_output(OutputContext& out) const;

  /// Upper estimate of the seepage rate [m³/s] at volume @p volume [hm³]
  /// in stage @p stage: the largest line of `segments` (max over
  /// `c_k + s_k·V`, ≥ the range-selected segment), else the per-stage
  /// `constant + slope·V`; never negative.  Used by the emin ramp
  /// (`Reservoir.emin_ramp_mode = inflow`) as a mandatory outflow.
  [[nodiscard]] double max_rate_at(StageUid stage, double volume) const
  {
    double rate = 0.0;
    if (!seepage().segments.empty()) {
      for (const auto& seg : seepage().segments) {
        rate = std::max(rate, seg.constant + (seg.slope * volume));
      }
      return rate;
    }
    const double slope = m_slope_sched_.at(stage).value_or(0.0);
    const double constant = m_constant_sched_.at(stage).value_or(0.0);
    return std::max(rate, constant + (slope * volume));
  }

  /**
   * @brief Get seepage variable columns for a scenario/stage combination
   *
   * Returns the column indices for the seepage flow variables.  These
   * reference the waterway flow columns associated with this seepage.
   */
  [[nodiscard]] const auto& seepage_cols_at(const ScenarioLP& scenario,
                                            const StageLP& stage) const
  {
    return seepage_cols.at({scenario.uid(), stage.uid()});
  }

  /// Public accessor for the per-block row indices.  Mirrors
  /// `seepage_cols_at`; surfaced for diagnostic / unit-test access to
  /// the seepage constraint's row bounds (e.g. to confirm
  /// segment-driven RHS updates landed via `update_lp`).
  [[nodiscard]] const auto& seepage_rows_at(const ScenarioLP& scenario,
                                            const StageLP& stage) const
  {
    return seepage_rows.at({scenario.uid(), stage.uid()});
  }

  /// Per-block curve rows under `seepage_mode = max_of_lines` (one
  /// `q >= c_k + s_k · efin` row per segment, plus the chord cap),
  /// `convex_hull` (the hull's lower and upper lines) or `exact_mip`
  /// (hull lines plus two big-M rows per piece); an empty holder for a
  /// cell built in `segment_at_start` form (or not built).
  [[nodiscard]] const BIndexHolder<std::vector<RowIndex>>&
  seepage_segment_rows_at_or_empty(const ScenarioLP& scenario,
                                   const StageLP& stage) const
  {
    static const BIndexHolder<std::vector<RowIndex>> empty {};
    const auto it = seepage_segment_rows.find({scenario.uid(), stage.uid()});
    return it == seepage_segment_rows.end() ? empty : it->second;
  }

  /**
   * @brief Update reservoir-dependent LP coefficients for this seepage.
   *
   * When the ReservoirSeepage has piecewise-linear segments, selects the
   * active segment from the *end-of-stage* volume (vfin) — vfin is the
   * SDDP cut anchor and the LP's free decision variable, so anchoring
   * the segment choice to it keeps the linearised seepage curve
   * consistent with the regime where the LP is operating.  Updates:
   * - The coefficient on the efin column: -slope_i  (efin-only form,
   *   so q_filt = constant_i + slope_i * efin → 0 when vfin = 0 in
   *   Tramo 1).
   * - The RHS (row bounds): intercept = constant_i - slope_i * volume_i
   *
   * Only dispatches set_coeff/set_rhs calls when the new value differs
   * from the previously stored value.
   *
   * @return Number of LP coefficients/bounds modified (0 if unchanged)
   */
  [[nodiscard]] int update_lp(SystemLP& sys,
                              const ScenarioLP& scenario,
                              const StageLP& stage);

  /// Tracks the volume columns and current LP state for coefficient updates
  struct ReservoirSeepageState
  {
    ColIndex eini_col {};  ///< Stage eini column
    ColIndex efin_col {};  ///< Stage efin column
    Real current_slope {0.0};  ///< Current physical slope in the LP constraint
    Real current_rhs {0.0};  ///< Current RHS in the LP constraint
    /// Cached reservoir refs so `update_lp` doesn't need
    /// `sys.element<ReservoirLP>(reservoir_sid())` on the current sys.
    ReservoirRefCache reservoir_cache {};
    /// Curve-at-efin modes (`max_of_lines`, `convex_hull`, `exact_mip`):
    /// fixed rows, `update_lp` no-op.
    bool max_of_lines {false};
  };

  /// `convex_hull` / `exact_mip` curve of one (scenario, stage) cell.
  struct SeepageStageCurve
  {
    SeepageMode mode {SeepageMode::convex_hull};
    std::vector<SeepagePiece> pieces;
    SeepageHull hull;
    /// `exact_mip` with more than one piece: one binary per piece.
    std::vector<ColIndex> piece_cols;
    /// Big-M pair (above, below) of each piece (`seepage_piece_big_m`).
    std::vector<std::pair<Real, Real>> big_m;
  };

private:
  /// Curve, hull (and `exact_mip` binaries + stage rows) of a cell; logs
  /// the hull gaps once per element.  nullopt when the waterway has no
  /// flow column in the stage.
  [[nodiscard]] std::optional<SeepageStageCurve> build_stage_curve(
      SystemContext& sc,
      SeepageMode mode,
      const ScenarioLP& scenario,
      const StageLP& stage,
      LinearProblem& lp,
      ColIndex efin_col,
      const BIndexHolder<ColIndex>& flow_cols,
      std::string_view reservoir_name) const;

  /// Per-block rows of a `convex_hull` / `exact_mip` curve.
  [[nodiscard]] std::vector<RowIndex> add_curve_rows(
      const SeepageStageCurve& curve,
      const ScenarioLP& scenario,
      const StageLP& stage,
      const BlockLP& block,
      ColIndex efin_col,
      ColIndex fcol,
      LinearProblem& lp) const;

  /// `max_of_lines`: log once per element the most seepage the chord cap
  /// allows above the curve (fictitious seepage, m³/s).
  void log_chord_gap_once(const SystemContext& sc,
                          const LinearProblem& lp,
                          ColIndex efin_col,
                          ColIndex fcol,
                          std::string_view reservoir_name) const;

  /// Seepage-line check of one (scenario, stage) cell: the
  /// implied efin band of the row against the efin column bounds, per
  /// `sanity_options.seepage_check`.  Warnings are logged once per
  /// (element, finding, segment); errors throw an `LpBuildError`.
  void check_seepage_line_at(const SystemContext& sc,
                             bool curve_rows,
                             std::span<const SeepageLine> hull_lower,
                             const ScenarioLP& scenario,
                             const StageLP& stage,
                             const LinearProblem& lp,
                             std::string_view reservoir_name,
                             Real slope,
                             Real constant,
                             ColIndex efin_col,
                             const BIndexHolder<ColIndex>& fcols) const;

  /// `max_of_lines` upper cap: the chord of the convex envelope
  /// `max(q_lowb, max_k(c_k + s_k·V))` over the efin column range
  /// (`slope`, `intercept`); nullopt when the range is unbounded.
  [[nodiscard]] std::optional<ReservoirSeepageCoeffs> seepage_chord_cap(
      const LinearProblem& lp, ColIndex efin_col, ColIndex fcol) const;

  STBIndexHolder<ColIndex> seepage_cols;
  STBIndexHolder<RowIndex> seepage_rows;
  /// `seepage_mode = max_of_lines`: one `>=` row per segment and block.
  STBIndexHolder<std::vector<RowIndex>> seepage_segment_rows;

  /// Per-stage slope schedule (from ReservoirSeepage::slope FieldSched)
  OptTRealSched m_slope_sched_;
  /// Per-stage constant schedule (from ReservoirSeepage::constant FieldSched)
  OptTRealSched m_constant_sched_;

  /// Per-(scenario, stage) state for coefficient tracking
  IndexHolder2<ScenarioUid, StageUid, ReservoirSeepageState> m_states_;
};

// Pin the data-struct constant value so an accidental rename of the
// `ReservoirSeepage::class_name` literal fails the build (LP row labels and
// CSV outputs depend on the exact string `"ReservoirSeepage"`).
static_assert(ReservoirSeepageLP::Element::class_name
                  == LPClassName {"ReservoirSeepage"},
              "ReservoirSeepage::class_name must remain \"ReservoirSeepage\"");

}  // namespace gtopt
