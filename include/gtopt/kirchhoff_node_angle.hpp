/**
 * @file      kirchhoff_node_angle.hpp
 * @brief     B–θ (node-angle) Kirchhoff Voltage Law row assembly
 * @date      2026-04-28
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * One of two strategies for emitting DC-OPF KVL constraints — selected
 * via `KirchhoffMode::node_angle`.  The global default is
 * `KirchhoffMode::cycle_basis` (since 2026-05-14); `node_angle` is
 * required for per-stage topology changes and phase-shift transformers.
 * The classical B–θ form: one bus angle (theta) variable per active
 * bus + one KVL equality per active line per block:
 *
 *   −θ_a + θ_b + x_τ · f_p − x_τ · f_n  =  −φ
 *
 * (a controllable PST moves φ to the LHS as the column α:
 * `−θ_a + θ_b + x_τ·f + α = 0`, α ∈ [α_min, α_max]).
 *
 * where `x_τ = τ · X / V²` is the off-nominal-tap-corrected susceptance
 * and `φ` is the line's phase-shift angle (radians).  In
 * `piecewise_direct` line-loss mode the `f_p` / `f_n` aggregator
 * columns are absent and each segment is stamped directly with `±x_τ`
 * — the per-block segment lists are passed via `seg_p_cols` /
 * `seg_n_cols` and the function picks the right path automatically.
 *
 * This is the default form.  The sibling `KirchhoffMode::cycle_basis`
 * strategy eliminates theta entirely and emits per-cycle
 * equalities — see `kirchhoff_cycle_basis.hpp`.
 */

#pragma once

#include <optional>
#include <string_view>
#include <vector>

#include <gtopt/basic_types.hpp>
#include <gtopt/index_holder.hpp>
#include <gtopt/sparse_col.hpp>  // ColIndex
#include <gtopt/sparse_row.hpp>  // RowIndex

namespace gtopt
{
class BusLP;
class LineLP;
class LinearProblem;
class ScenarioLP;
class StageLP;
class SystemContext;
}  // namespace gtopt

namespace gtopt::kirchhoff
{

/// Per-line KVL row emission, dispatched by
/// `model_options.kirchhoff_mode`:
///
///   * `node_angle`: forwards to
///     `kirchhoff::node_angle::add_line_kvl_rows` and returns the
///     per-block row-index map for the caller (LineLP) to store.
///   * `cycle_basis`: returns an empty map.  KVL rows in cycle_basis
///     mode are emitted at the system level by
///     `kirchhoff::cycle_basis::add_kvl_rows` after every line has
///     finished creating its flow vars.
///
/// Reads per-stage scalars (`reactance`, `voltage`, `tap_ratio`,
/// `phase_shift_deg`) directly from the `LineLP` via its `param_*`
/// accessors, so the dispatcher carries no per-line state.
[[nodiscard]] BIndexHolder<RowIndex> add_line_kvl_rows(
    const SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp,
    const LineLP& line,
    const BusLP& bus_a_lp,
    const BusLP& bus_b_lp,
    const BIndexHolder<ColIndex>& fpcols,
    const BIndexHolder<ColIndex>& fncols,
    const BIndexHolder<std::vector<ColIndex>>& fpsegcols,
    const BIndexHolder<std::vector<ColIndex>>& fnsegcols,
    const BIndexHolder<ColIndex>& fscols = {});

}  // namespace gtopt::kirchhoff

namespace gtopt::kirchhoff::node_angle
{

/// Per-line scalars resolved at the (line, stage) level — extracted by
/// `LineLP::add_kirchhoff_rows` and passed in so the row-assembly
/// helper stays free of `LineLP` private state.
struct LineKvlInputs
{
  Uid line_uid;  ///< the line's strong-typed Uid
  std::string_view class_name;  ///< `Line::class_name.full_name()` ("Line")
  std::string_view theta_constraint_name;  ///< `LineLP::ThetaName` ("theta")
  std::optional<double> reactance;  ///< `sc.stage_reactance(stage, …)`
  double voltage;  ///< per-stage V (default 1.0 if unset; classification)
  /// Impedance base V² of `x_τ = τ·X/V²`: `voltage²`, or
  /// `PlanningOptionsLP::line_pu_base_mva` [MVA] of a per-unit line
  /// (`LineLP::impedance_v2`)
  double impedance_v2;
  double tap_ratio;  ///< per-stage τ (default 1.0)
  double phase_shift_deg;  ///< per-stage φ in degrees (default 0.0)
  /// Controllable PST: per-block angle columns α [deg] stamped with
  /// `+π/180` in place of the fixed φ (`phase_shift_deg` is then 0).
  /// nullptr / empty → fixed-angle line.
  const BIndexHolder<ColIndex>* phase_shift_cols {nullptr};
};

/// Emit one KVL equality row per block for a single line.  Returns
/// the per-block `RowIndex` map so the caller can store it (typically
/// in `LineLP::theta_rows[(scenario, stage)]`) for later dual output.
/// Returns an empty map when the line is a DC link (reactance unset, or
/// `X = 0` / sub-threshold `X` under `tiny_reactance_mode = dc`), or
/// when either bus has no theta column for this `(scenario, stage)`.
/// A zero-impedance tie (`X = 0` / sub-threshold `X` under
/// `tiny_reactance_mode = tie`) gets the row without the flow term:
/// `−θ_a + θ_b = −φ`.
[[nodiscard]] BIndexHolder<RowIndex> add_line_kvl_rows(
    const SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp,
    const BusLP& bus_a_lp,
    const BusLP& bus_b_lp,
    const LineKvlInputs& inputs,
    const BIndexHolder<ColIndex>& fpcols,
    const BIndexHolder<ColIndex>& fncols,
    const BIndexHolder<std::vector<ColIndex>>& fpsegcols,
    const BIndexHolder<std::vector<ColIndex>>& fnsegcols,
    const BIndexHolder<ColIndex>& fscols = {});

}  // namespace gtopt::kirchhoff::node_angle
