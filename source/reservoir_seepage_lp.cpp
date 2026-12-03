/**
 * @file      reservoir_seepage_lp.cpp
 * @brief     Implementation of ReservoirSeepageLP methods
 * @date      Thu Jul 31 23:33:04 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Implements the linear programming formulation for seepage systems.
 * Per-stage slope/constant schedules (from plpmanfi.dat Parquet files) are
 * read at construction time and applied directly as LP matrix coefficients
 * during add_to_lp() for each stage.  When piecewise-linear segments are
 * present, the LP constraint coefficients are updated dynamically based on
 * the reservoir volume via update_lp().
 */

#include <algorithm>
#include <format>
#include <optional>
#include <string>
#include <vector>

#include <gtopt/active_ref.hpp>
#include <gtopt/input_context.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reservoir_seepage_check.hpp>
#include <gtopt/reservoir_seepage_lp.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/warn_once.hpp>
#include <spdlog/spdlog.h>

namespace gtopt
{

ReservoirSeepageLP::ReservoirSeepageLP(const ReservoirSeepage& pseepage,
                                       InputContext& ic)
    : ObjectLP<ReservoirSeepage>(pseepage, ic, Element::class_name)
    , m_slope_sched_(ic, Element::class_name, id(), std::move(seepage().slope))
    , m_constant_sched_(
          ic, Element::class_name, id(), std::move(seepage().constant))
{
}

bool ReservoirSeepageLP::add_to_lp(const SystemContext& sc,
                                   const ScenarioLP& scenario,
                                   const StageLP& stage,
                                   LinearProblem& lp)
{
  // Intentional exception: the PAMPL class name here is SeepageName
  // ("seepage") rather than Element::class_name.snake_case()
  // ("reservoir_seepage"). Matching the downstream PAMPL convention that names
  // this element after the seepage constraint — not the ObjectLP wrapper — so
  // `seepage.flow` remains the canonical variable path.  Element-name
  // registration is hoisted into
  // `system_lp.cpp::register_all_ampl_element_names`.
  static constexpr std::string_view ampl_name = SeepageName;

  if (!is_active(stage)) {
    return true;
  }

  // Tolerant references (see active_ref.hpp): an inactive waterway or
  // reservoir has no flow / efin column in this cell, so there is no
  // seepage relation to write — omit the row instead of throwing.
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto* waterway = active_ref(sc, waterway_sid(), stage);
  if (waterway == nullptr) {
    warn_ref_once(
        cname, uid(), "seepage row", sc.element(waterway_sid()).uid());
    return true;
  }
  const auto& reservoir = sc.element(reservoir_sid());
  const auto reservoir_cache =
      find_reservoir_ref_cache(reservoir, scenario, stage);
  if (!reservoir_cache) {
    warn_ref_once(cname, uid(), "seepage row", reservoir.uid());
    return true;
  }

  const auto& flow_cols = waterway->flow_cols_at(scenario, stage);
  const auto eini_col = reservoir_cache->eini_col;
  const auto efin_col = reservoir_cache->efin_col;

  // Determine effective slope and intercept (RHS).
  // Priority: piecewise segments (volume-dependent) > per-stage schedule >
  // scalar default 0.0.
  Real effective_slope = m_slope_sched_.at(stage.uid()).value_or(0.0);
  Real effective_rhs = m_constant_sched_.at(stage.uid()).value_or(0.0);

  // `max_of_lines`: the piecewise curve is evaluated at
  // efin as the upper envelope of its lines, one `>=` row per segment.
  const bool max_of_lines = !seepage().segments.empty()
      && sc.options().seepage_mode() == SeepageMode::max_of_lines;

  if (!seepage().segments.empty()) {
    const auto eini_vol = reservoir.reservoir().eini.value_or(0.0);
    const auto coeffs = select_seepage_coeffs(seepage().segments, eini_vol);
    effective_slope = coeffs.slope;
    effective_rhs = coeffs.intercept;
  }

  // Physical slope — flatten() applies col_scale to matrix coefficients.
  const Real lp_slope = effective_slope;

  const auto& blocks = stage.blocks();

  BIndexHolder<RowIndex> frows;
  BIndexHolder<ColIndex> fcols;
  BIndexHolder<std::vector<RowIndex>> segment_rows;
  map_reserve(frows, blocks.size());
  map_reserve(fcols, blocks.size());

  for (auto&& block : blocks) {
    const auto buid = block.uid();
    // The waterway elides its flow column for a block whose flow is fixed
    // at 0 (fmin = fmax = 0, waterway_lp.cpp).  No seepage flow ⇒ no
    // seepage relation for that block: omit the row.
    const auto fcol_it = flow_cols.find(buid);
    if (fcol_it == flow_cols.end()) {
      warn_ref_once(
          cname, uid(), "seepage row (elided flow block)", waterway->uid());
      continue;
    }
    const auto fcol = fcol_it->second;

    if (max_of_lines) {
      // q_filt >= c_k + s_k · efin for every segment k: the curve at the
      // end-of-stage volume.  With convex segments and a cost on the
      // seepage (water value) the envelope is tight; the column bound
      // q_filt >= fmin (0) closes it from below.  No segment is selected
      // at vini, so there is no per-stage floor and nothing to update.
      std::vector<RowIndex> rows;
      rows.reserve(seepage().segments.size());
      for (const auto& [k, seg] : enumerate(seepage().segments)) {
        auto srow =
            SparseRow {
                .class_name = Element::class_name.full_name(),
                .constraint_name = SeepageName,
                .variable_uid = uid(),
                .context = make_block_context(scenario.uid(),
                                              stage.uid(),
                                              block.uid(),
                                              static_cast<int>(k)),
            }
                .greater_equal(seg.constant);
        srow[efin_col] = -seg.slope;
        srow[fcol] = 1;
        rows.push_back(lp.add_row(std::move(srow)));
      }
      // Upper cap: the chord of the (convex) envelope over the stage's
      // efin range.  Without it the seepage outlet is a free bypass
      // whenever the water is worth more downstream than in the
      // reservoir (the `>=` rows alone leave q unbounded up to fmax);
      // with it the slack is at most the gap between the convex curve
      // and its chord.
      if (const auto cap = seepage_chord_cap(lp, efin_col, fcol)) {
        auto crow =
            SparseRow {
                .class_name = Element::class_name.full_name(),
                .constraint_name = SeepageName,
                .variable_uid = uid(),
                .context = make_block_context(
                    scenario.uid(),
                    stage.uid(),
                    block.uid(),
                    static_cast<int>(seepage().segments.size())),
            }
                .less_equal(cap->intercept);
        crow[efin_col] = -cap->slope;
        crow[fcol] = 1;
        rows.push_back(lp.add_row(std::move(crow)));
      }
      segment_rows[buid] = std::move(rows);
      fcols[buid] = fcol;
      continue;
    }

    auto frow =
        SparseRow {
            .class_name = Element::class_name.full_name(),
            .constraint_name = SeepageName,
            .variable_uid = uid(),
            .context =
                make_block_context(scenario.uid(), stage.uid(), block.uid()),
        }
            .equal(effective_rhs);

    // Anchor seepage to vfin only: q_filt = constant + slope · efin.
    // This makes the linearised constraint physically consistent at the
    // segment endpoints — in particular, when vfin → 0 in Tramo 1
    // (constant = 0, slope = first-segment slope), the row forces
    // q_filt → 0 as required by the PLP physics.  The previous
    // mid-stage average form (-0.5·slope on each of eini and efin)
    // pinned q_filt to a non-zero value even at vfin = 0 because of
    // the eini contribution.
    frow[efin_col] = -lp_slope;

    frow[fcol] = 1;

    frows[buid] = lp.add_row(std::move(frow));
    fcols[buid] = fcol;
  }

  // Seepage-line check: the flow bounds of the seepage
  // column restrict efin through the row.  O(segments) per stage.
  if (!fcols.empty()) {
    check_seepage_line_at(sc,
                          max_of_lines,
                          scenario,
                          stage,
                          lp,
                          reservoir.reservoir().name,
                          effective_slope,
                          effective_rhs,
                          efin_col,
                          fcols);
  }

  // storing the indices for this scenario and stage
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  seepage_rows[st_key] = std::move(frows);
  seepage_cols[st_key] = std::move(fcols);
  if (max_of_lines) {
    seepage_segment_rows[st_key] = std::move(segment_rows);
  }

  // Register PAMPL-visible column under the canonical `flow` name
  // (matching waterway/flow_right).  The seepage constant/slope row is
  // exposed as a dual via add_to_output.
  if (!seepage_cols.at(st_key).empty()) {
    sc.add_ampl_variable(ampl_name,
                         uid(),
                         WaterwayLP::FlowName,
                         scenario,
                         stage,
                         seepage_cols.at(st_key));
  }

  // Store the coefficient state for later updates.  The reservoir cache
  // captures everything `update_lp` reads from `ReservoirLP` so that
  // path no longer needs `sys.element<ReservoirLP>(reservoir_sid())`.
  m_states_[st_key] = ReservoirSeepageState {
      .eini_col = eini_col,
      .efin_col = efin_col,
      .current_slope = effective_slope,
      .current_rhs = effective_rhs,
      .reservoir_cache = *reservoir_cache,
      .max_of_lines = max_of_lines,
  };

  return true;
}

std::optional<ReservoirSeepageCoeffs> ReservoirSeepageLP::seepage_chord_cap(
    const LinearProblem& lp, ColIndex efin_col, ColIndex fcol) const
{
  const auto& efin = lp.col_at(efin_col);
  const Real lo = efin.lowb;
  const Real hi = efin.uppb;
  constexpr Real big = 1e20;
  if (lo <= -big || hi >= big || hi - lo <= 1e-9) {
    return std::nullopt;
  }
  const Real qlow = std::max(lp.col_at(fcol).lowb, -big);
  const auto envelope = [&](Real v)
  {
    Real q = qlow;
    for (const auto& seg : seepage().segments) {
      q = std::max(q, seg.constant + (seg.slope * v));
    }
    return q;
  };
  const Real slope = (envelope(hi) - envelope(lo)) / (hi - lo);
  return ReservoirSeepageCoeffs {
      .slope = slope,
      .intercept = envelope(lo) - (slope * lo),
  };
}

void ReservoirSeepageLP::check_seepage_line_at(
    const SystemContext& sc,
    bool max_of_lines,
    const ScenarioLP& scenario,
    const StageLP& stage,
    const LinearProblem& lp,
    std::string_view reservoir_name,
    Real slope,
    Real constant,
    ColIndex efin_col,
    const BIndexHolder<ColIndex>& fcols) const
{
  const auto mode = sc.options().seepage_check_mode();
  if (mode == SeepageCheckMode::off) {
    return;
  }
  const auto tol = sc.options().seepage_tolerance();

  // Strictest flow bounds over the stage's blocks (every block row
  // shares the same efin column) and the stage's efin bounds.
  Real qmin = -LinearProblem::DblMax;
  Real qmax = LinearProblem::DblMax;
  for (const auto& [buid, fcol] : fcols) {
    const auto& col = lp.col_at(fcol);
    qmin = std::max(qmin, col.lowb);
    qmax = std::min(qmax, col.uppb);
  }
  const auto& efin = lp.col_at(efin_col);

  std::vector<SeepageFinding> findings;
  if (max_of_lines) {
    // q >= every line: no floor from the lines (q is free above them);
    // a finite fmax caps efin for every segment (hidden vmax / empty
    // band).  The column bound q >= fmin restricts nothing.
    for (const auto& [k, seg] : enumerate(seepage().segments)) {
      check_seepage_line(findings,
                         seg.slope,
                         seg.constant,
                         -LinearProblem::DblMax,
                         qmax,
                         efin.lowb,
                         efin.uppb,
                         tol,
                         static_cast<std::size_t>(k),
                         /*check_slope=*/false);
    }
  } else if (!seepage().segments.empty()) {
    findings = check_seepage_segments_band(
        seepage().segments, qmin, qmax, efin.lowb, efin.uppb, tol);
  } else {
    check_seepage_line(
        findings, slope, constant, qmin, qmax, efin.lowb, efin.uppb, tol);
  }

  std::string errors;
  for (const auto& f : findings) {
    const auto text = describe_seepage_finding(f);
    if (f.always_error() || mode == SeepageCheckMode::strict) {
      errors += errors.empty() ? "" : "; ";
      errors += text;
      continue;
    }
    if (first_time_key(std::format("seepage_check:{}:{}:{}:{}",
                                   uid(),
                                   seepage().name,
                                   static_cast<int>(f.issue),
                                   f.segment)))
    {
      spdlog::warn(
          "ReservoirSeepage '{}' (reservoir '{}', first at scenario {}, "
          "stage {}): {}.  Logged once per element; set "
          "sanity_options.seepage_check = off to disable, strict to make "
          "it an error.",
          seepage().name,
          reservoir_name,
          scenario.uid(),
          stage.uid(),
          text);
    }
  }
  if (!errors.empty()) {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = "seepage",
                .value = std::format("reservoir '{}'", reservoir_name),
                .expected = "a seepage line that keeps [emin, emax] feasible",
                .detail = std::format(
                    "Invalid seepage line (sanity_options.seepage_check = "
                    "{}): {}",
                    enum_name(mode),
                    errors),
            });
  }
}

bool ReservoirSeepageLP::add_to_output(OutputContext& out) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  const auto pid = id();

  out.add_col_sol(cname, SeepageName, pid, seepage_cols);
  out.add_col_cost(cname, SeepageName, pid, seepage_cols);
  out.add_row_dual(cname, SeepageName, pid, seepage_rows);

  // max_of_lines: the `seepage` dual is the sum of the per-segment row
  // duals of the block (∂obj/∂q of the envelope; only binding segments
  // carry a nonzero dual).
  if (!seepage_segment_rows.empty() && out.has_row_duals()) {
    STBIndexHolder<double> duals;
    for (const auto& [st, blocks] : seepage_segment_rows) {
      auto& per_block = duals[st];
      for (const auto& [buid, rows] : blocks) {
        double sum = 0.0;
        for (const auto& row : rows) {
          sum += out.dual(row);
        }
        per_block[buid] = sum;
      }
    }
    out.add_row_dual_values(cname, SeepageName, pid, duals);
  }

  return true;
}

int ReservoirSeepageLP::update_lp(SystemLP& sys,
                                  const ScenarioLP& scenario,
                                  const StageLP& stage)
{
  if (seepage().segments.empty()) {
    return 0;
  }

  auto& li = sys.linear_interface();

  // Cells that `add_to_lp` did not build (seepage, waterway or reservoir
  // inactive in the stage) have no state and no rows: nothing to update.
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  const auto state_it = m_states_.find(st_key);
  const auto frows_it = seepage_rows.find(st_key);
  if (state_it == m_states_.end() || frows_it == seepage_rows.end()) {
    return 0;
  }
  auto& state = state_it->second;
  if (state.max_of_lines) {
    return 0;  // fixed envelope rows: nothing depends on vini
  }

  // Segment selection uses the *start-of-stage* volume (vini), which by
  // the time `update_lp` runs has already been propagated from the
  // predecessor phase's solved efin via `physical_eini`'s cross-phase
  // lookup (storage_lp.hpp::physical_eini(sys,...,sid) walks back to
  // `prev_sys->element(...).physical_efin(...)`).  Using vini matches
  // PLP's filtration construction, which evaluates the segment at the
  // start-of-stage state — the only volume value that is actually known
  // at the moment we build / update the stage's LP, since the
  // current-stage `efin` is still a free variable awaiting solve.
  //
  // Routed through `physical_eini_from_cache` against `state.reservoir_cache`
  // (populated in `add_to_lp`) so this path no longer touches the current
  // SystemLP's `Collection<ReservoirLP>`.  Cross-phase predecessor lookup
  // continues to work either via the pre-bound `prev_phase_efin_col`
  // (production path) or the element-lookup fallback (test paths).
  const auto vini =
      physical_eini_from_cache(sys, scenario, stage, state.reservoir_cache);
  const auto coeffs = select_seepage_coeffs(seepage().segments, vini);

  const auto new_slope = coeffs.slope;
  const auto new_rhs = coeffs.intercept;

  // No in-memory short-circuit: under `LowMemoryMode::compress` /
  // `snapshot`, `load_flat` reverts the LP's structural matval and
  // RHS to the snapshot's construction-time values on every
  // reconstruct, but `state.current_slope` / `state.current_rhs`
  // (in-memory) survive the reconstruct unchanged.  A
  // `new_slope == state.current_slope && new_rhs == state.current_rhs`
  // early-return then skipped re-issuing the writes — leaving the
  // live LP with construction-time (slope, rhs) while the cuts that
  // backward built had assumed the updated (slope, rhs).  Result:
  // primal-infeasible target re-solves under compress, while off
  // (live backend retains every previous mutation) ran clean.
  // Always re-issue both `set_coeff` and `set_rhs`; the per-call
  // cost (one solver-side O(1) write each) is negligible against
  // the LP solve, and correctness in both modes is restored.
  int total = 0;
  const auto& frows = frows_it->second;

  for (const auto& [buid, row] : frows) {
    // Anchor on efin only — see add_to_lp() above for rationale.
    li.set_coeff(row, state.efin_col, -new_slope);
    // Equality row (constructed with ``.equal(effective_rhs)`` above).
    // Use the explicit ``set_row_equal_to`` form; the legacy
    // ``set_rhs`` API was removed because the same call on a
    // ``<=`` row silently force-equality'd it (the RALCO discharge-
    // limit regression in commit 488555548).
    li.set_row_equal_to(row, new_rhs);
    ++total;
  }

  SPDLOG_TRACE(
      "ReservoirSeepageLP uid={}: updated constraints "
      "(vini={:.1f}, slope={:.6f}, rhs={:.6f})",
      uid(),
      vini,
      new_slope,
      new_rhs);

  state.current_slope = new_slope;
  state.current_rhs = new_rhs;

  return total;
}

}  // namespace gtopt
