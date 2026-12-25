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
#include <array>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <gtopt/active_ref.hpp>
#include <gtopt/input_context.hpp>
#include <gtopt/linear_interface.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/output_context.hpp>
#include <gtopt/reservoir_seepage_check.hpp>
#include <gtopt/reservoir_seepage_hull.hpp>
#include <gtopt/reservoir_seepage_lp.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/system_lp.hpp>
#include <gtopt/warn_once.hpp>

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

SeepageMode effective_seepage_mode(
    SeepageMode mode,
    const std::optional<std::vector<SingleId>>& reservoirs,
    Uid reservoir_uid,
    std::string_view reservoir_name,
    SeepageMode others) noexcept
{
  if (!reservoirs || reservoirs->empty()) {
    return mode;
  }
  const auto listed = [&](const SingleId& id)
  {
    if (const auto* uid = std::get_if<Uid>(&id)) {
      return *uid == reservoir_uid;
    }
    const auto* name = std::get_if<Name>(&id);
    return name != nullptr && (*name == "all" || *name == reservoir_name);
  };
  return std::ranges::any_of(*reservoirs, listed) ? mode : others;
}

bool ReservoirSeepageLP::add_to_lp(SystemContext& sc,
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

  // Every mode but `segment_at_start` (and the first stage of a phase
  // under `segment_at_start_hull`) evaluates the piecewise curve at efin
  // with fixed rows (`max_of_lines`, `convex_hull`, `exact_mip`).
  // `model_options.seepage_mode_reservoirs` scopes the mode to a list of
  // reservoirs; the others keep the built-in default (`convex_hull`).
  auto mode = seepage().segments.empty()
      ? SeepageMode::segment_at_start
      : effective_seepage_mode(
            sc.options().seepage_mode(),
            sc.options().model_options().seepage_mode_reservoirs,
            reservoir.uid(),
            reservoir.reservoir().name,
            PlanningOptionsLP::default_seepage_mode.value());
  // segment_at_start_hull: the PLP equality where the start volume is
  // known (first stage of the phase), the convex hull on later stages.
  // exact_mip adds binaries: never in an SDDP / cascade phase LP (the
  // validation refuses it; this guards paths that skip validation).
  if (mode == SeepageMode::exact_mip
      && sc.options().method_type_enum() != MethodType::monolithic)
  {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = "seepage_mode",
                .value = "exact_mip",
                .expected = "method = monolithic",
                .detail = std::format(
                    "reservoir '{}': exact_mip adds integer variables, which "
                    "an SDDP phase LP must not have; use convex_hull",
                    reservoir.reservoir().name),
            });
  }
  if (mode == SeepageMode::segment_at_start_hull) {
    mode = stage.is_phase_first() ? SeepageMode::segment_at_start
                                  : SeepageMode::convex_hull;
  }
  const bool curve_rows =
      !seepage().segments.empty() && seepage_mode_uses_curve_at_efin(mode);
  const bool max_of_lines = curve_rows && mode == SeepageMode::max_of_lines;

  if (!seepage().segments.empty()) {
    const auto eini_vol = reservoir.reservoir().eini.value_or(0.0);
    const auto coeffs = select_seepage_coeffs(seepage().segments, eini_vol);
    effective_slope = coeffs.slope;
    effective_rhs = coeffs.intercept;
  }
  // No roundoff residual (a slope of 1e-19, say) in the row.
  {
    const auto line = seepage_drop_residual(
        {.slope = effective_slope, .constant = effective_rhs},
        seepage().segments);
    effective_slope = line.slope;
    effective_rhs = line.constant;
  }

  // Physical slope — flatten() applies col_scale to matrix coefficients.
  const Real lp_slope = effective_slope;

  const auto& blocks = stage.blocks();

  BIndexHolder<RowIndex> frows;
  BIndexHolder<ColIndex> fcols;
  BIndexHolder<std::vector<RowIndex>> segment_rows;
  map_reserve(frows, blocks.size());
  map_reserve(fcols, blocks.size());
  if (max_of_lines) {
    map_reserve(segment_rows, blocks.size());
  }

  // `convex_hull` / `exact_mip`: the curve over the stage's efin range,
  // clipped at the smallest fmin of the stage's seepage columns.
  std::optional<SeepageStageCurve> curve;
  if (curve_rows && !max_of_lines) {
    curve = build_stage_curve(sc,
                              mode,
                              scenario,
                              stage,
                              lp,
                              efin_col,
                              flow_cols,
                              reservoir.reservoir().name);
  }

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

    if (curve) {
      segment_rows[buid] =
          add_curve_rows(*curve, scenario, stage, block, efin_col, fcol, lp);
      fcols[buid] = fcol;
      continue;
    }

    if (max_of_lines) {
      // q_filt >= c_k + s_k · efin for every segment k: the curve at the
      // end-of-stage volume.  With convex segments and a cost on the
      // seepage (water value) the envelope is tight; the column bound
      // q_filt >= fmin (0) closes it from below.  No segment is selected
      // at vini, so there is no per-stage floor and nothing to update.
      std::vector<RowIndex> rows;
      rows.reserve(seepage().segments.size());
      for (const auto& [k, raw] : enumerate(seepage().segments)) {
        const auto seg = seepage_drop_residual(
            {.slope = raw.slope, .constant = raw.constant}, seepage().segments);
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
                          curve_rows,
                          curve
                              ? std::span<const SeepageLine> {curve->hull.lower}
                              : std::span<const SeepageLine> {},
                          scenario,
                          stage,
                          lp,
                          reservoir.reservoir().name,
                          effective_slope,
                          effective_rhs,
                          efin_col,
                          fcols);
    if (max_of_lines) {
      log_chord_gap_once(
          sc, lp, efin_col, fcols.begin()->second, reservoir.reservoir().name);
    }
  }

  // storing the indices for this scenario and stage
  const auto st_key = std::tuple {scenario.uid(), stage.uid()};
  seepage_rows[st_key] = std::move(frows);
  seepage_cols[st_key] = std::move(fcols);
  if (curve_rows) {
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
      .max_of_lines = curve_rows,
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
  const auto line = seepage_drop_residual(
      {.slope = slope, .constant = envelope(lo) - (slope * lo)},
      seepage().segments);
  return ReservoirSeepageCoeffs {
      .slope = line.slope,
      .intercept = line.constant,
  };
}

std::optional<ReservoirSeepageLP::SeepageStageCurve>
ReservoirSeepageLP::build_stage_curve(SystemContext& sc,
                                      SeepageMode mode,
                                      const ScenarioLP& scenario,
                                      const StageLP& stage,
                                      LinearProblem& lp,
                                      ColIndex efin_col,
                                      const BIndexHolder<ColIndex>& flow_cols,
                                      std::string_view reservoir_name) const
{
  if (flow_cols.empty()) {
    return std::nullopt;
  }
  const auto& efin = lp.col_at(efin_col);
  const Real lo = efin.lowb;
  const Real hi = efin.uppb;
  constexpr Real big = 1e20;
  if (lo <= -big || hi >= big) {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = "seepage_mode",
                .value = std::string {enum_name(mode)},
                .expected = "finite efin bounds (emin / emax)",
                .detail = std::format(
                    "reservoir '{}': the convex hull of the seepage curve "
                    "needs a finite volume range",
                    reservoir_name),
            });
  }
  // The smallest fmin of the stage's seepage columns clips the curve; a
  // larger per-block fmin stays a column bound on top of it.
  Real qlow = big;
  for (const auto& [buid, fcol] : flow_cols) {
    qlow = std::min(qlow, lp.col_at(fcol).lowb);
  }
  qlow = std::max(qlow, -big);

  auto pieces = seepage_curve_pieces(seepage().segments, qlow, lo, hi);
  auto hull = seepage_convex_hull(pieces);
  SeepageStageCurve curve {
      .mode = mode,
      .pieces = std::move(pieces),
      .hull = std::move(hull),
      .piece_cols = {},
      .big_m = {},
  };

  const auto tol = sc.options().seepage_tolerance();
  const auto shape = seepage_curvature(curve.pieces, tol);
  static constexpr std::array shape_names {
      "linear", "convex", "concave", "mixed"};
  const bool exact = mode == SeepageMode::exact_mip
      && !sc.simulation().phase_is_continuous(stage);
  if (!exact && (curve.hull.above_gap > tol || curve.hull.below_gap > tol)
      && first_time_key(
          std::format("seepage_hull:{}:{}", uid(), seepage().name)))
  {
    SPDLOG_INFO(
        "ReservoirSeepage '{}' (reservoir '{}', {} curve, seepage_mode = "
        "{}, first at scenario {}, stage {}): the convex hull over efin "
        "[{:.4g}, {:.4g}] hm³ lets the seepage sit up to {:.4g} m³/s above "
        "the curve (at {:.4g} hm³) and {:.4g} m³/s below it (at {:.4g} "
        "hm³).  seepage_mode = exact_mip (monolithic MIP) or "
        "segment_at_start keep it on the curve.",
        seepage().name,
        reservoir_name,
        shape_names.at(static_cast<std::size_t>(shape)),
        enum_name(mode),
        scenario.uid(),
        stage.uid(),
        lo,
        hi,
        curve.hull.above_gap,
        curve.hull.above_volume,
        curve.hull.below_gap,
        curve.hull.below_volume);
  }

  if (mode != SeepageMode::exact_mip || curve.pieces.size() <= 1) {
    return curve;  // the hull alone (exact for a single piece)
  }

  // exact_mip: one binary per piece, Σ z = 1, and efin inside the range
  // of the selected piece: Σ v0_p·z_p ≤ efin ≤ Σ v1_p·z_p.
  const auto domain = sc.simulation().phase_is_continuous(stage)
      ? IntegerDomain::Relaxed
      : IntegerDomain::Binary;
  std::vector<BlockUid> stage_blocks;
  stage_blocks.reserve(stage.blocks().size());
  for (const auto& block : stage.blocks()) {
    stage_blocks.push_back(block.uid());
  }
  const auto first_block = stage_blocks.front();
  static constexpr std::string_view cname = Element::class_name.full_name();

  auto pick =
      SparseRow {
          .class_name = cname,
          .constraint_name = SeepagePickName,
          .variable_uid = uid(),
          .context =
              make_block_context(scenario.uid(), stage.uid(), first_block, 0),
      }
          .equal(1.0);
  auto vlo =
      SparseRow {
          .class_name = cname,
          .constraint_name = SeepagePickName,
          .variable_uid = uid(),
          .context =
              make_block_context(scenario.uid(), stage.uid(), first_block, 1),
      }
          .greater_equal(0.0);
  auto vhi =
      SparseRow {
          .class_name = cname,
          .constraint_name = SeepagePickName,
          .variable_uid = uid(),
          .context =
              make_block_context(scenario.uid(), stage.uid(), first_block, 2),
      }
          .less_equal(0.0);
  vlo[efin_col] = 1.0;
  vhi[efin_col] = 1.0;

  curve.piece_cols.reserve(curve.pieces.size());
  curve.big_m.reserve(curve.pieces.size());
  for (const auto& [p, piece] : enumerate(curve.pieces)) {
    const auto group = static_cast<GroupUid>(p);
    const auto zcol = sc.add_integer_col(
        lp,
        IntegerVariable::key(scenario,
                             stage,
                             Element::class_name,
                             uid(),
                             SeepagePieceName,
                             IntegerScope::Group,
                             group),
        SparseCol {
            .lowb = 0.0,
            .uppb = 1.0,
            .cost = 0.0,
            .pin_scale = true,
            .class_name = cname,
            .variable_name = SeepagePieceName,
            .variable_uid = uid(),
            .context = make_block_context(
                scenario.uid(), stage.uid(), first_block, static_cast<int>(p)),
        },
        domain,
        IntegerScope::Group,
        group,
        std::span<const BlockUid> {stage_blocks});
    pick[zcol] = 1.0;
    vlo[zcol] = -piece.v0;
    vhi[zcol] = -piece.v1;
    curve.piece_cols.push_back(zcol);
    curve.big_m.push_back(
        seepage_piece_big_m(curve.pieces, static_cast<std::size_t>(p)));
  }
  std::ignore = lp.add_row(std::move(pick));
  std::ignore = lp.add_row(std::move(vlo));
  std::ignore = lp.add_row(std::move(vhi));
  return curve;
}

std::vector<RowIndex> ReservoirSeepageLP::add_curve_rows(
    const SeepageStageCurve& curve,
    const ScenarioLP& scenario,
    const StageLP& stage,
    const BlockLP& block,
    ColIndex efin_col,
    ColIndex fcol,
    LinearProblem& lp) const
{
  static constexpr std::string_view cname = Element::class_name.full_name();
  std::vector<RowIndex> rows;
  rows.reserve(curve.hull.lower.size() + curve.hull.upper.size()
               + (2 * curve.piece_cols.size()));
  int extra = 0;
  const auto make_row = [&]
  {
    return SparseRow {
        .class_name = cname,
        .constraint_name = SeepageName,
        .variable_uid = uid(),
        .context = make_block_context(
            scenario.uid(), stage.uid(), block.uid(), extra++),
    };
  };
  // Hull: q >= lower lines, q <= upper lines (q − s·efin vs c).
  for (const auto& line : curve.hull.lower) {
    auto row = make_row().greater_equal(line.constant);
    row[fcol] = 1.0;
    row[efin_col] = -line.slope;
    rows.push_back(lp.add_row(std::move(row)));
  }
  for (const auto& line : curve.hull.upper) {
    auto row = make_row().less_equal(line.constant);
    row[fcol] = 1.0;
    row[efin_col] = -line.slope;
    rows.push_back(lp.add_row(std::move(row)));
  }
  // exact_mip: z_p = 1 ⇒ q = c_p + s_p·efin, relaxed by the piece's
  // big-M (the curve's own distance to the line) when z_p = 0.
  for (std::size_t p = 0; p < curve.piece_cols.size(); ++p) {
    const auto& piece = curve.pieces[p];
    const auto [m_above, m_below] = curve.big_m[p];
    const auto zcol = curve.piece_cols[p];
    auto up = make_row().less_equal(piece.constant + m_above);
    up[fcol] = 1.0;
    up[efin_col] = -piece.slope;
    up[zcol] = m_above;
    rows.push_back(lp.add_row(std::move(up)));
    auto down = make_row().greater_equal(piece.constant - m_below);
    down[fcol] = 1.0;
    down[efin_col] = -piece.slope;
    down[zcol] = -m_below;
    rows.push_back(lp.add_row(std::move(down)));
  }
  return rows;
}

void ReservoirSeepageLP::log_chord_gap_once(
    const SystemContext& sc,
    const LinearProblem& lp,
    ColIndex efin_col,
    ColIndex fcol,
    std::string_view reservoir_name) const
{
  const auto cap = seepage_chord_cap(lp, efin_col, fcol);
  if (!cap) {
    return;
  }
  const auto& efin = lp.col_at(efin_col);
  const auto pieces = seepage_curve_pieces(
      seepage().segments, lp.col_at(fcol).lowb, efin.lowb, efin.uppb);
  Real gap = 0.0;
  Real at = efin.lowb;
  for (const auto& piece : pieces) {
    for (const Real v : {piece.v0, piece.v1}) {
      const Real d = cap->intercept + (cap->slope * v) - piece.at(v);
      if (d > gap) {
        gap = d;
        at = v;
      }
    }
  }
  if (gap <= sc.options().seepage_tolerance()
      || !first_time_key(
          std::format("seepage_chord:{}:{}", uid(), seepage().name)))
  {
    return;
  }
  SPDLOG_INFO(
      "ReservoirSeepage '{}' (reservoir '{}', seepage_mode = max_of_lines): "
      "the chord cap over efin [{:.4g}, {:.4g}] hm³ lets the seepage sit up "
      "to {:.4g} m³/s above the curve (at {:.4g} hm³) when the water is "
      "worth more downstream.  seepage_mode = exact_mip (monolithic MIP) "
      "or segment_at_start keep it on the curve.",
      seepage().name,
      reservoir_name,
      efin.lowb,
      efin.uppb,
      gap,
      at);
}

void ReservoirSeepageLP::check_seepage_line_at(
    const SystemContext& sc,
    bool curve_rows,
    std::span<const SeepageLine> hull_lower,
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
  if (curve_rows && !hull_lower.empty()) {
    // convex_hull / exact_mip: q >= every lower hull line, so a finite
    // fmax caps efin through each of them (hidden vmax / empty band).
    for (const auto& [k, line] : enumerate(hull_lower)) {
      check_seepage_line(findings,
                         line.slope,
                         line.constant,
                         -LinearProblem::DblMax,
                         qmax,
                         efin.lowb,
                         efin.uppb,
                         tol,
                         static_cast<std::size_t>(k),
                         /*check_slope=*/false);
    }
  } else if (curve_rows) {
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
      SPDLOG_WARN(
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
    map_reserve(duals, seepage_segment_rows.size());
    for (const auto& [st, blocks] : seepage_segment_rows) {
      auto& per_block = duals[st];
      map_reserve(per_block, blocks.size());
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
    return 0;  // fixed curve-at-efin rows: nothing depends on vini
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

  // Same residual filter as `add_to_lp`.
  const auto line = seepage_drop_residual(
      {.slope = coeffs.slope, .constant = coeffs.intercept},
      seepage().segments);
  const auto new_slope = line.slope;
  const auto new_rhs = line.constant;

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
