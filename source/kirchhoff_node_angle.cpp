// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial

#include <cmath>
#include <numbers>

#include <gtopt/bus_lp.hpp>
#include <gtopt/kirchhoff_node_angle.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/utils.hpp>

namespace gtopt::kirchhoff::node_angle
{

BIndexHolder<RowIndex> add_line_kvl_rows(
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
    const BIndexHolder<ColIndex>& fscols)
{
  // Skip Kirchhoff for DC links: reactance unset (HVDC, PLP DC lines),
  // or `X = 0` / sub-threshold under the legacy `tiny_reactance_mode =
  // dc`.  Under `tiny_reactance_mode = tie` (default) `X = 0` or a
  // sub-threshold X is a zero-impedance tie: the row is kept without the
  // flow term (`−θ_a + θ_b = −φ`) — the physical X → 0 limit instead of
  // a free phase shifter.
  const auto kind =
      sc.options().classify_line_reactance(inputs.reactance, inputs.voltage);
  if (kind == LineKvlKind::dc) {
    return {};
  }
  const bool is_tie = kind == LineKvlKind::tie;

  // Degenerate tie: both endpoints pin `reference_theta` to angles the
  // tie cannot satisfy.  `PlanningLP::validate_line_reactance` already
  // clamps such lines to DC (with a warning); this guard covers Planning
  // objects that skipped validation.
  const double phi_rad = inputs.phase_shift_deg * std::numbers::pi / 180.0;
  if (is_tie) {
    const auto ref_a = bus_a_lp.reference_theta();
    const auto ref_b = bus_b_lp.reference_theta();
    constexpr double kAngleTol = 1e-9;
    if (ref_a && ref_b && std::abs(*ref_b - *ref_a + phi_rad) > kAngleTol) {
      SPDLOG_DEBUG(
          "kirchhoff::node_angle: tie line uid={} joins buses with "
          "inconsistent reference_theta — treated as DC",
          inputs.line_uid);
      return {};
    }
  }

  const auto& blocks = stage.blocks();
  const auto& theta_a_cols =
      bus_a_lp.theta_cols_at(sc, scenario, stage, lp, blocks);
  const auto& theta_b_cols =
      bus_b_lp.theta_cols_at(sc, scenario, stage, lp, blocks);

  if (theta_a_cols.empty() || theta_b_cols.empty()) {
    return {};
  }

  // Flow coefficient x_τ = τ · X / V².  V defaults to 1.0 (per-unit
  // mode); when V is in kV, X must be in Ω so that B = V²/X yields
  // consistent susceptance units.  The off-nominal tap ratio τ scales
  // the effective susceptance.  A tie has no flow term (x_τ ≡ 0: τ is
  // irrelevant, the phase shift φ is kept).
  const double X = inputs.reactance.value_or(0.0);  // set: kind != dc
  // V² of the impedance base: kV², or `line_pu_base_mva` of a per-unit
  // line (S_base under line_impedance_units = "pu", so θ is in rad;
  // else 1, the historical V = 1 rule)
  const double x = X / inputs.impedance_v2;
  const double tau = inputs.tap_ratio;
  const double x_tau = is_tie ? 0.0 : tau * x;
  if (!is_tie && x_tau == 0.0) {
    return {};
  }

  // Natural Kirchhoff form (no manual row pre-scaling):
  //
  //   -θ_a + θ_b + x_tau·f_p − x_tau·f_n = −φ_rad
  //
  // Prior versions divided the entire row by |x_tau| so that flow
  // coefficients became ±1, but this required a dual back-scale factor
  // (`theta_row_scale`) to recover physical units on output, and it
  // defeated the LP layer's row-max equilibration (which already
  // handles row norms internally).
  //
  // Writing the row in its natural form hands row scaling back to
  // `linear_problem.cpp` row-max equilibration, which auto-unscales
  // duals.  The theta column is separately col-scaled by `scale_theta`
  // (θ_LP = scale_theta · θ; auto = 1 / (3 · median(|x_tau|)) in
  // `planning_lp.cpp:auto_scale_theta`, so the θ_LP coefficient is
  // ≈ 3 · median(|x_tau|), within a small factor of the flow terms),
  // so after equilibration the median line's row has O(1)
  // coefficients both in the theta and flow directions.
  const double kirchhoff_rhs = -phi_rad;

  BIndexHolder<RowIndex> trows;
  map_reserve(trows, blocks.size());
  const double kvl_factor =
      is_tie ? 1.0 : sc.options().kvl_row_factor(std::abs(x_tau));
  // Row level: the row is in rad (coefficients ±1 on θ, x_τ on f), so
  // its magnitude follows x_τ, i.e. 1/S_base of a per-unit line and
  // 1/kV² of an Ω line, far below the ±1 of the bus
  // balance rows; Ruiz does not fully absorb such a uniform row factor
  // (ieee_14b matrix 0.97 → 2.26 decades).  Store the row in physical
  // units with `SparseRow::scale = 1 / scale_theta` (the cycle_basis
  // row_scale): `flatten()` emits ±1 on θ_LP and x_τ·scale_theta ≈ 1/3
  // on the median line's flow, and the dual reads back in $/rad.
  // `lp_matrix_options.kvl_theta_row_scale` (unset: on only under
  // line_impedance_units = "pu") switches it; off keeps the natural
  // row (scale 1), the pre-#968 stamping.
  const double scale_theta_value = sc.options().scale_theta();
  const double inv_row_scale =
      (scale_theta_value > 0.0 && sc.options().kvl_theta_row_scale())
      ? 1.0 / scale_theta_value
      : 1.0;

  for (const auto& block : blocks) {
    const auto buid = block.uid();
    // Skip the KVL row for any block with no flow column.  LineLP omits
    // the flow column when the line is open for this block (e.g. out of
    // service via ``Line.in_service`` / ``Lin_Units.csv``).  Emitting the
    // row anyway would leave ``-θ_a + θ_b = -φ``, forcing θ_a = θ_b — a
    // zero-impedance short instead of an open circuit.  Skipping it keeps
    // the two bus angles decoupled (true open line).
    const bool has_flow = fpcols.contains(buid) || fncols.contains(buid)
        || fpsegcols.contains(buid) || fnsegcols.contains(buid)
        || fscols.contains(buid);
    if (!has_flow) {
      continue;
    }
    auto trow =
        SparseRow {
            .scale = inv_row_scale,
            .class_name = inputs.class_name,
            .constraint_name = inputs.theta_constraint_name,
            .variable_uid = inputs.line_uid,
            .context =
                make_block_context(scenario.uid(), stage.uid(), block.uid()),
        }
            .equal(kirchhoff_rhs);

    // piecewise_direct mode stamps each segment column directly with
    // ±x_τ (PLP genpdlin.f); other modes stamp the aggregator.  Per
    // block, exactly one of {segs, aggregator} is populated per
    // direction.  Pre-reserve roughly: 2 thetas + segs + aggregator.
    const auto fp_seg_it = fpsegcols.find(buid);
    const auto fn_seg_it = fnsegcols.find(buid);
    const auto fp_seg_n =
        (fp_seg_it != fpsegcols.end()) ? fp_seg_it->second.size() : 0;
    const auto fn_seg_n =
        (fn_seg_it != fnsegcols.end()) ? fn_seg_it->second.size() : 0;
    trow.reserve(2 + fp_seg_n + fn_seg_n + 2);
    trow.post_scale = kvl_factor;

    trow[theta_a_cols.at(buid)] = -1.0;
    trow[theta_b_cols.at(buid)] = +1.0;

    // Controllable PST: the angle column α [deg] replaces the fixed φ
    // (RHS 0): −θ_a + θ_b + x_τ·f + (π/180)·α = 0.
    if (inputs.phase_shift_cols != nullptr) {
      if (const auto ait = inputs.phase_shift_cols->find(buid);
          ait != inputs.phase_shift_cols->end())
      {
        trow[ait->second] = std::numbers::pi / 180.0;
      }
    }

    if (is_tie) {
      // Zero-impedance tie: θ_b − θ_a = −φ, no flow term.  The flow
      // column stays free within ±tmax and still enters both bus
      // balances (stamped by LineLP).
      trows[buid] = lp.add_row(std::move(trow));
      continue;
    }

    if (fp_seg_n != 0) {
      for (const auto& col : fp_seg_it->second) {
        trow[col] = +x_tau;
      }
    } else if (const auto fit = fpcols.find(buid); fit != fpcols.end()) {
      trow[fit->second] = +x_tau;
    }
    if (fn_seg_n != 0) {
      for (const auto& col : fn_seg_it->second) {
        trow[col] = -x_tau;
      }
    } else if (const auto fit = fncols.find(buid); fit != fncols.end()) {
      trow[fit->second] = -x_tau;
    }
    // ``tangent_signed_flow`` mode: single signed flow column carries
    // its own sign, so stamp a single ``+x_τ`` coefficient (no ``−x_τ``
    // pair).  Mutually exclusive with the fp/fn aggregator + seg paths
    // above — at most one of {fp, fn, segs, signed} is populated on
    // any given block per line.
    if (const auto fit = fscols.find(buid); fit != fscols.end()) {
      trow[fit->second] = +x_tau;
    }

    trows[buid] = lp.add_row(std::move(trow));
  }

  return trows;
}

}  // namespace gtopt::kirchhoff::node_angle

namespace gtopt::kirchhoff
{

BIndexHolder<RowIndex> add_line_kvl_rows(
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
    const BIndexHolder<ColIndex>& fscols)
{
  switch (sc.options().kirchhoff_mode()) {
    case KirchhoffMode::node_angle: {
      // The dispatcher only fires when `use_kirchhoff` is true, so
      // `sc.stage_reactance` (which gates on `use_kirchhoff`) would
      // be redundant — call `param_reactance` directly.
      const node_angle::LineKvlInputs inputs {
          .line_uid = line.uid(),
          .class_name = Line::class_name.full_name(),
          .theta_constraint_name = LineLP::ThetaName,
          .reactance = line.param_reactance(stage.uid()),
          .voltage = line.kvl_class_voltage(stage.uid()),
          .impedance_v2 =
              line.impedance_v2(stage.uid(), sc.options().line_pu_base_mva()),
          .tap_ratio = line.param_tap_ratio(stage.uid()).value_or(1.0),
          .phase_shift_deg = line.is_controllable_pst()
              ? 0.0
              : line.param_phase_shift_deg(stage.uid()).value_or(0.0),
          .phase_shift_cols = line.is_controllable_pst()
              ? &line.phase_shift_cols_at(scenario, stage)
              : nullptr,
      };
      return node_angle::add_line_kvl_rows(sc,
                                           scenario,
                                           stage,
                                           lp,
                                           bus_a_lp,
                                           bus_b_lp,
                                           inputs,
                                           fpcols,
                                           fncols,
                                           fpsegcols,
                                           fnsegcols,
                                           fscols);
    }
    case KirchhoffMode::cycle_basis:
      // Loop-flow formulation: KVL rows are emitted at the system
      // level by `kirchhoff::cycle_basis::add_kvl_rows` after every
      // line has finished creating its flow vars.  Per-line dispatch
      // is therefore a no-op here.
      return {};
  }
  return {};  // unreachable, silences -Wreturn-type on some compilers
}

}  // namespace gtopt::kirchhoff
