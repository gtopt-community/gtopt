/**
 * @file      line_lindistflow.cpp
 * @brief     LinDistFlow rows of a line (`network_model = "lindistflow"`)
 * @date      2026-11-27
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Per block, with P the signed active flow A→B (the line's flow
 * columns), Q a free reactive-flow column, w the buses' squared
 * voltages (BusLP), r/x the series ohms at the line's `voltage` V [kV]
 * (`line_impedance_units = "pu"`, no voltage: r/x in p.u., V² = S_base):
 *
 *   Q balance:   −Q at bus A, +Q at bus B
 *   voltage:     w_a/t² − w_b − (2r/V²)·P − (2x/V²)·Q = 0
 *   taps:        fixed t = tap_ratio, or y = w_a/t² with
 *                w_a/t_max² ≤ y ≤ w_a/t_min²   (exact for continuous t)
 *   MVA polygon: cos θ_k·P + sin θ_k·Q ≤ S,   θ_k = 2πk/n, k = 0..n−1
 *                (S = capacity column when the line expands, else the
 *                forward thermal limit of the flow columns)
 *   candidates:  a line with no installed capacity and an expansion
 *                column C relaxes the drop row to
 *                |drop| ≤ M·(1 − C/C_max), M from the voltage bounds,
 *                plus |(2r/V²)·P + (2x/V²)·Q| ≤ M·C/C_max.  With
 *                α = C/C_max the pair is the McCormick hull of the
 *                bilinear "drop of a fraction α of the circuit"
 *                z = α·(w_a/t² − w_b): exact with integer modules, and
 *                the LP relaxation lets a fractional build carry only
 *                the flow its fraction of the voltage band allows
 *
 * Units: kV² = Ω·MW, so 2(rP + xQ)/V² is in p.u.² of the bus base.
 * The model neglects the series losses r·(P² + Q²)/V² (the P-loss
 * modes of `use_line_losses` still apply to the active balance).
 *
 * AC correction terms (`Line::ldf_*`, all optional, per block; set by
 * the sequential-LP loop `gtopt2opendss slp` from an AC power flow):
 *
 *   voltage:     w_a/t² − w_b − (2r/V²)·P − (2x/V²)·Q = −δ
 *                (δ = ldf_drop_offset; the disjunctive / switch /
 *                replacement forms relax |drop + δ| instead of |drop|)
 *   losses:      fixed withdrawals ldf_ploss_{a,b} in the active and
 *                ldf_qloss_{a,b} in the reactive balance of bus A / B;
 *                on a candidate line scaled by α = C/C_max
 */

#include <algorithm>
#include <cmath>
#include <format>
#include <numbers>
#include <optional>
#include <stdexcept>
#include <tuple>

#include <gtopt/builtin_defaults.hpp>
#include <gtopt/bus_lp.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/expansion_capacity_bound.hpp>
#include <gtopt/lindistflow.hpp>
#include <gtopt/line_direction.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/linear_problem.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lp_build_error.hpp>
#include <gtopt/system_context.hpp>

namespace gtopt
{

namespace
{

/// A bound read back from the LP is unbounded when it reached the
/// solver's infinity: add_col clamps DblMax to it (inf for HiGHS, 1e20
/// for CPLEX), so `DblMax / 2` alone misses a CPLEX "infinite" rating.
/// A finite huge bound counts as unbounded too, from the same 1e20 on
/// every solver (`expansion_unbounded_threshold`): an expansion ceiling
/// `expcap·expmod = 5e30` stays 5e30 under HiGHS (infinity = inf) and
/// slipped past the check, while CPLEX caught it at 1e20.
[[nodiscard]] constexpr bool unbounded(double v,
                                       const LinearProblem& lp) noexcept
{
  return !(v < std::min({lp.infinity(),
                         expansion_unbounded_threshold,
                         LinearProblem::DblMax / 2}));
}

/// Slope of the export term of a `pf_band` boundary branch under
/// `ldf_boundary_export_q = free`: |Q_in| ≤ 100·p⁻ (pf ≥ 0.01), so only
/// the MVA polygon binds once the export exceeds 1 % of the rating.
/// Large enough to leave Q free, small enough to keep the band rows'
/// coefficient range at ~1e2 / tan(acos pf) (#1044).
constexpr double ldf_boundary_free_export_slope = 100.0;

}  // namespace

void LineLP::add_lindistflow(
    const SystemContext& sc,
    const ScenarioLP& scenario,
    const StageLP& stage,
    LinearProblem& lp,
    const BusLP& bus_a_lp,
    const BusLP& bus_b_lp,
    const BIndexHolder<std::vector<std::pair<ColIndex, double>>>& flow,
    std::optional<ColIndex> capacity_col,
    const BIndexHolder<double>& dlr_rating)
{
  // `continuous_phases`: an LP-relaxed phase keeps the tap selectors
  // and the switch status continuous in [0, 1].
  const bool ldf_integer = !sc.simulation().phase_is_continuous(stage);
  // Mixed per-zone model: a DC-zone end (a boundary branch) gets `w`
  // fixed at its set point and no reactive balance.
  const auto& wa_cols = bus_a_lp.ldf_vsq_cols(sc, scenario, stage, lp);
  const auto& wb_cols = bus_b_lp.ldf_vsq_cols(sc, scenario, stage, lp);
  const auto& qa_rows = bus_a_lp.qbalance_rows_at(scenario, stage);
  const auto& qb_rows = bus_b_lp.qbalance_rows_at(scenario, stage);
  if (wa_cols.empty() || wb_cols.empty()) {
    return;
  }

  const auto suid = stage.uid();
  // V² of the impedance base: the line's kV², S_base of a line without
  // voltage under `line_impedance_units = "pu"` (as KVL and the losses,
  // `impedance_v2`), else the receiving bus's kV².
  const double v2 = [&]
  {
    const auto& opts = sc.options();
    const auto line_kv = param_voltage(suid);
    if (!line_kv && opts.line_impedance_units() == LineImpedanceUnits::pu) {
      return opts.line_pu_base_mva();
    }
    const double vkv = line_kv.value_or(bus_b_lp.voltage());
    return vkv > 0.0 ? vkv * vkv : 1.0;
  }();
  // Series impedance in p.u. on a 1 MVA base at the line's V, kept
  // physical for the AC check (a tie is a small-impedance branch there).
  const double r_pu = param_resistance(suid).value_or(0.0) / v2;
  const double x_pu = param_reactance(suid).value_or(0.0) / v2;
  // Zero-impedance tie (`tiny_reactance_mode = tie`, the Kirchhoff tie
  // rule on |R|/V² and |X|/V²): the drop terms vanish, so the voltage
  // row is w_a/t² − w_b = −δ; the flows stay free, rated and in both
  // balances, the line still joins its buses.  `dc` (legacy) keeps the
  // full row.
  const bool tie = ldf_tie(suid, sc.options(), bus_a_lp.bus(), bus_b_lp.bus());
  const double kr = tie ? 0.0 : 2.0 * r_pu;
  const double kx = tie ? 0.0 : 2.0 * x_pu;
  // Reactive-loss secants: a tie is lossless unless `tie_line_losses`
  // keeps its loss model (as the active-loss model, `resolve_loss_config`).
  // Lossless mode drops them too: a negative price would inflate the
  // segments to burn power.  The fixed `ldf_ploss` is no sink and stays.
  const double kr_loss =
      sc.options().lossless() || (tie && !sc.options().tie_line_losses())
      ? 0.0
      : 2.0 * r_pu;
  const double tap = param_tap_ratio(suid).value_or(1.0);
  const auto& ln = line();
  const bool tap_var =
      ln.tap_ratio_min.has_value() || ln.tap_ratio_max.has_value();
  const double tmin = ln.tap_ratio_min.value_or(tap);
  const double tmax = ln.tap_ratio_max.value_or(tap);
  const int nsides = sc.options().mva_polygon_sides();
  // Certified reactive direction (`line_direction_mode`, see
  // `compute_line_decisions`): `ab` → Q ≥ 0, `ba` → Q ≤ 0.
  const auto q_dir = sc.line_decision(uid()).q_verdict;
  const bool q_one_way = q_dir == line_direction::Verdict::ab
      || q_dir == line_direction::Verdict::ba;
  // `mva_polygon_inscribed`: cos(π/n), else 1 (circumscribed polygon)
  const double inscribe = sc.options().mva_polygon_radius_factor(nsides);
  const auto cname = Element::class_name.full_name();
  const auto& mopts = sc.options().model_options();
  // MVA polygon radius from `Line::smax` instead of the active limit
  const bool use_smax =
      mopts.ldf_use_smax.value_or(DefaultRef<Bool> {"model", "ldf-use-smax"})
      && ln.smax.has_value();
  // `ldf_qflow_bound = rating`: bound Line.qflow by the MVA polygon's
  // extent along Q (set with the polygon rows below); a one-way Q
  // column (`q_dir`) takes that box too ([0, Qmax] / [−Qmax, 0]).
  const bool qflow_rating =
      q_one_way || sc.options().ldf_qflow_bound() == LdfQflowBound::rating;

  // Candidate (expansion-only) line: disjunctive big-M drop rows.
  const bool candidate =
      capacity_col.has_value() && capacity_at(stage, 0.0) <= 0.0;
  const double charging = candidate || ln.switchable.value_or(false)
      ? 0.0
      : ln.shunt_q.value_or(0.0);
  const double cap_max =
      capacity_col ? std::max(lp.get_col_uppb(*capacity_col), 1e-9) : 1.0;
  // A candidate's rows scale by α = C / C_max (drop big-M, AC loss
  // booking, hull rows): with an unbounded expansion C_max is the
  // DblMax / solver-infinity sentinel, every C / C_max coefficient
  // collapses to ~0 and the built line's voltage drop is never
  // enforced.  Require a finite expansion ceiling.
  if (candidate && unbounded(cap_max, lp)) {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = "capmax",
                .value = "unbounded",
                .expected = "a finite expansion ceiling (capmax, or "
                            "expcap·expmod) for a LinDistFlow candidate",
                .detail = "the candidate's LinDistFlow rows scale by "
                          "C / C_max and need a finite C_max",
            });
  }
  // Three-phase coupling (`ldf_phase_model = coupled`): a phase line
  // records its flow terms for the partners' drop rows; a line with
  // partners of its own must keep an exact drop row (the disjunctive
  // forms would need the partners' status in their big-M).
  const bool phase_rec = sc.options().use_ldf_coupled() && ln.ldf_phase;
  if (phase_rec && !ln.ldf_mutual_lines.empty()
      && (candidate || ln.switchable.value_or(false)
          || ln.replaces.has_value()))
  {
    fail_lp(*this,
            scenario,
            stage,
            {
                .field = "ldf_mutual_lines",
                .value = "coupled",
                .expected = "an existing line (not a candidate, a "
                            "replacement alternative or switchable)",
                .detail = "ldf_phase_model = coupled keeps the drop row of "
                          "a coupled phase line exact",
            });
  }
  // Tightest M from the w bounds; an unbounded w falls back to
  // (1.5 p.u.)² (no feeder runs above 1.5 p.u.).
  constexpr double w_cap = 2.25;
  const auto big_m = [&](ColIndex wa, ColIndex wb, double offset = 0.0)
  {
    const double wa_lo = lp.get_col_lowb(wa);
    const double wa_hi = std::min(lp.get_col_uppb(wa), w_cap);
    const double wb_lo = lp.get_col_lowb(wb);
    const double wb_hi = std::min(lp.get_col_uppb(wb), w_cap);
    const double ta = tap_var ? tmin : tap;
    const double tb = tap_var ? tmax : tap;
    return std::max(
               {(wa_hi / (ta * ta)) - wb_lo, wb_hi - (wa_lo / (tb * tb)), 1e-6})
        + std::abs(offset);
  };

  // AC correction terms: losses booked as fixed withdrawals in the
  // balance rows of bus A / B (scaled by α = C/C_max on a candidate).
  const auto& pa_rows = bus_a_lp.balance_rows_at(scenario, stage);
  const auto& pb_rows = bus_b_lp.balance_rows_at(scenario, stage);
  // Recorded for `ldf_ac_check` and for the whole-system `ac_check`
  // (`ac_check_lindistflow = system`); no LP change.
  const auto& ac_mo = sc.options().model_options();
  const bool ac_rec = ac_mo.ldf_ac_check.value_or(
                          DefaultRef<std::string> {"model", "ldf-ac-check"})
          != "off"
      || (ac_mo.ac_check.value_or(DefaultRef<std::string> {"model", "ac-check"})
              != "off"
          && ac_mo.ac_check_lindistflow.value_or(
                 DefaultRef<std::string> {"model", "ac-check-lindistflow"})
              == "system");
  LdfAcRec ac {};
  const auto book = [&](const BIndexHolder<RowIndex>& rows,
                        BlockUid buid,
                        const OptTBRealSched& sched,
                        bool reactive,
                        double& booked)
  {
    const auto v = sched.at(suid, buid);
    if (!v || *v == 0.0 || !std::isfinite(*v)) {
      return;
    }
    const auto it = rows.find(buid);
    if (it == rows.end()) {
      return;
    }
    auto& row = lp.row_at(it->second);
    if (candidate) {
      row[*capacity_col] -= *v / cap_max;
      return;
    }
    row.lowb += *v;
    if (reactive || row.uppb < LinearProblem::DblMax) {
      row.uppb += *v;
    }
    booked = *v;
  };
  // (column, coefficient at A, at B) of the line's columns in two rows
  const auto coefs = [&](const BIndexHolder<RowIndex>& ra,
                         const BIndexHolder<RowIndex>& rb,
                         BlockUid buid,
                         ColIndex col)
  {
    const auto get = [&](const BIndexHolder<RowIndex>& rows)
    {
      const auto it = rows.find(buid);
      if (it == rows.end()) {
        return 0.0;
      }
      const auto& cm = lp.row_at(it->second).cmap;
      const auto c = cm.find(col);
      return c == cm.end() ? 0.0 : c->second;
    };
    return std::tuple {col, get(ra), get(rb)};
  };

  // Discrete taps (Line::tap_steps): one binary δ_k per position t_k,
  // |y − w_a/t_k²| ≤ M·(1 − δ_k), Σ δ_k = 1, with
  // M = w_a,max·(1/t_min² − 1/t_max²) (the range of y around w_a/t_k²).
  const int tap_steps = tap_var ? ln.tap_steps.value_or(0) : 0;
  const auto add_discrete_taps = [&](ColIndex y, ColIndex wa_col, auto buid)
  {
    const double w_hi = std::min(lp.get_col_uppb(wa_col), w_cap);
    const double m_tap = w_hi * ((1.0 / (tmin * tmin)) - (1.0 / (tmax * tmax)));
    SparseRow one {
        .class_name = cname,
        .constraint_name = TapSelName,
        .variable_uid = uid(),
        .context = make_block_context(scenario.uid(), suid, buid),
    };
    for (int k = 0; k <= tap_steps; ++k) {
      const double tk = tmin + ((tmax - tmin) * k / tap_steps);
      const double inv = 1.0 / (tk * tk);
      const auto dcol = lp.add_col({
          .lowb = 0.0,
          .uppb = 1.0,
          .is_integer = ldf_integer,
          .class_name = cname,
          .variable_name = TapSelName,
          .variable_uid = uid(),
          .context = make_block_context(scenario.uid(), suid, buid, k),
      });
      one[dcol] = 1.0;
      for (const double sgn : {1.0, -1.0}) {
        // sgn·(y − w_a/t_k²) + M·δ_k ≤ M
        SparseRow row {
            .class_name = cname,
            .constraint_name = TapStepName,
            .variable_uid = uid(),
            .context = make_block_context(
                scenario.uid(), suid, buid, (2 * k) + (sgn > 0 ? 0 : 1)),
        };
        row[y] = sgn;
        row[wa_col] = -sgn * inv;
        row[dcol] = m_tap;
        row.less_equal(m_tap);
        std::ignore = lp.add_row(std::move(row));
      }
    }
    one.equal(1.0);
    std::ignore = lp.add_row(std::move(one));
  };

  // Loop rows (`ldf_loop_rows`): the angle drop (x·P − r·Q)/(V²·v0²)
  // of each block [rad, with Ω, MW, kV], kx / 2 = x/V², kr / 2 = r/V²,
  // the impedance referred to the side whose voltage V the line
  // carries.  The tap enters only the w row (Farivar–Low); the phase
  // shift φ enters the angle row.  The bound comes from the MVA
  // rating, |x·P − r·Q| ≤ (|x| + |r|)·S; an unrated line gets π/2 (a
  // distribution section never turns the angle by more).
  const double v0 = ln.ldf_v0_pu.value_or(1.0);
  const double inv_v02 = v0 > 0.0 ? 1.0 / (v0 * v0) : 1.0;
  const bool loop_rows = sc.options().ldf_loop_rows() != LdfLoopRows::off;
  const double phi_rad =
      param_phase_shift_deg(suid).value_or(0.0) * std::numbers::pi / 180.0;
  // Flow rating of the line [MW]: the capacity column's upper bound,
  // else the larger direction (a one-way B→A line has only reverse
  // columns).
  const auto flow_rating =
      [&](const std::vector<std::pair<ColIndex, double>>& pterms)
  {
    if (capacity_col) {
      return lp.get_col_uppb(*capacity_col);
    }
    double fwd = 0.0;
    double rev = 0.0;
    for (const auto& [col, sign] : pterms) {
      (sign > 0.0 ? fwd : rev) += lp.get_col_uppb(col);
    }
    return std::max(fwd, rev);
  };
  const auto angle_bound =
      [&](const std::vector<std::pair<ColIndex, double>>& pterms)
  {
    const double rating = flow_rating(pterms);
    if (unbounded(rating, lp) || pterms.empty()) {
      return std::numbers::pi / 2.0;
    }
    return inv_v02 * (std::abs(kx) + std::abs(kr)) / 2.0 * rating;
  };

  // Replacement alternative in the hull form (`ldf_disjunction = hull`):
  // only with fixed, equal taps on the alternative and the replaced line.
  // Per-circuit big-M (`ldf_big_m = circuit`): same condition.
  bool hull = false;
  bool circuit_m = false;
  const bool want_hull = sc.options().ldf_disjunction() == LdfDisjunction::hull;
  const bool want_circuit = sc.options().ldf_big_m() == LdfBigM::circuit;
  if (candidate && ln.replaces.has_value() && (want_hull || want_circuit)) {
    const auto& old_lp = sc.element(LineLPSId {*ln.replaces});
    const auto& old = old_lp.line();
    const bool old_tap_var =
        old.tap_ratio_min.has_value() || old.tap_ratio_max.has_value();
    const double old_tap = old_lp.param_tap_ratio(suid).value_or(1.0);
    const bool fixed_pair = !tap_var && !old_tap_var
        && std::abs(old_tap - tap) <= 1e-12 && !old.switchable.value_or(false);
    hull = want_hull && fixed_pair;
    circuit_m = !hull && want_circuit && fixed_pair && nsides >= 3;
    if (!fixed_pair) {
      SPDLOG_INFO(
          "Line '{}': ldf_disjunction = hull / ldf_big_m = circuit need "
          "fixed, equal taps on the alternative and '{}'; big_m from the "
          "voltage bounds used",
          ln.name,
          old.name);
    }
  }
  // Largest |drop| per MVA of flow through this circuit: the polygon
  // circumscribes the circle (radius ≤ S/cos(π/n)).
  const double drop_per_mva = nsides >= 3
      ? std::hypot(kr, kx) / std::cos(std::numbers::pi / nsides)
      : 0.0;

  BIndexHolder<ColIndex> qcols;
  BIndexHolder<ColIndex> ycols;
  BIndexHolder<RowIndex> drows;
  map_reserve(qcols, stage.blocks().size());
  if (tap_var) {
    map_reserve(ycols, stage.blocks().size());
  }
  if (!hull) {  // hull lines join the replaced line's drop row
    map_reserve(drows, stage.blocks().size());
  }
  // Boundary branch of the mixed per-zone model: +1 when the DC end is
  // bus a (P a→b flows into the LinDistFlow zone), −1 when it is bus b.
  const bool dc_a = bus_a_lp.ldf_dc_zone(sc);
  const bool dc_b = bus_b_lp.ldf_dc_zone(sc);
  int boundary_dir = 0;
  if (dc_a != dc_b) {
    boundary_dir = dc_a ? 1 : -1;
  }
  const auto& opts = sc.options();
  const bool q_band = opts.ldf_boundary_q() == LdfBoundaryQ::pf_band;
  // tan(acos pf), pf clamped to (0, 1]
  const auto pf_slope = [](double pf)
  {
    const double c = std::clamp(pf, 1e-6, 1.0);
    return std::sqrt(1.0 - (c * c)) / c;
  };
  const double k_ind = pf_slope(opts.ldf_boundary_pf_ind());
  const double k_cap = pf_slope(opts.ldf_boundary_pf_cap());
  const double k_sym = pf_slope(opts.ldf_boundary_pf());
  // Export term of the band (`ldf_boundary_export_q`): `band` keeps the
  // symmetric band on export; `free` a cone of slope
  // `ldf_boundary_free_export_slope` that only the MVA polygon binds
  // once the export exceeds 1 % of the rating.
  const double k_exp = opts.ldf_boundary_export_q() == LdfBoundaryExportQ::band
      ? k_sym
      : ldf_boundary_free_export_slope;
  const bool export_guard = opts.ldf_boundary_export_guard();
  const double q_cost = opts.ldf_boundary_q_cost();
  // Power-factor band of a boundary branch (#1044).  With
  // Q_in = boundary_dir·Q the reactive flow into the LinDistFlow zone
  // and p⁺ / p⁻ ≥ 0 the import / export of active power into it:
  //
  //   Q_in ≤  k_ind·p⁺ + k_exp·p⁻,   −Q_in ≤ k_cap·p⁺ + k_exp·p⁻
  //
  // A directional flow column (lower bound ≥ 0) is p⁺ or p⁻ by its
  // orientation; signed columns get p⁺ − p⁻ = Σ d·P.  The band is not
  // convex: without a binary the LP can raise p⁺ and p⁻ together and
  // void the band.  `ldf_boundary_export_guard` (default) adds z per
  // block, p⁺ ≤ R⁺·z, p⁻ ≤ R⁻·(1 − z), with R± the flow ratings (the
  // pattern of `ldf_q_loss_guard`).  A branch whose rating is not
  // finite cannot be guarded: it keeps the pre-#1044 LP, P_in ≥ 0 on a
  // signed column (no export) and the symmetric export term on a
  // directional one.  Optional |Q| cost through q_abs ≥ ±Q.
  const auto add_boundary_q =
      [&](ColIndex qcol,
          const std::vector<std::pair<ColIndex, double>>& pterms,
          const BlockLP& block)
  {
    const auto buid = block.uid();
    if (q_band) {
      // (column, coefficient) of p⁺ and p⁻, the signed terms (col, d)
      // and the ratings of each side.
      std::vector<std::pair<ColIndex, double>> imp_terms;
      std::vector<std::pair<ColIndex, double>> exp_terms;
      std::vector<std::pair<ColIndex, double>> sgn;
      double r_imp = 0.0;
      double r_exp = 0.0;
      double rs_imp = 0.0;
      double rs_exp = 0.0;
      for (const auto& [col, sign] : pterms) {
        const double d = sign * boundary_dir;
        const double lo = lp.get_col_lowb(col);
        const double hi = lp.get_col_uppb(col);
        if (lo >= 0.0) {
          (d > 0.0 ? imp_terms : exp_terms).emplace_back(col, 1.0);
          (d > 0.0 ? r_imp : r_exp) += hi;
        } else {
          sgn.emplace_back(col, d);
          rs_imp += d > 0.0 ? hi : -lo;
          rs_exp += d > 0.0 ? -lo : hi;
        }
      }
      r_imp += rs_imp;
      r_exp += rs_exp;
      if (capacity_col) {  // |P| ≤ C ≤ C_max (the capacity rows)
        const double cmax = lp.get_col_uppb(*capacity_col);
        r_imp = std::min(r_imp, cmax);
        r_exp = std::min(r_exp, cmax);
        rs_imp = std::min(rs_imp, cmax);
        rs_exp = std::min(rs_exp, cmax);
      }
      const bool two_way = r_imp > 0.0 && r_exp > 0.0;
      const bool rated = !unbounded(r_imp, lp) && !unbounded(r_exp, lp);
      const bool guard = export_guard && two_way && rated;
      // Unguardable (unrated) two-way branch under the guard option:
      // the pre-#1044 LP (see above).
      const bool legacy = export_guard && two_way && !rated;
      if (legacy && !m_ldf_boundary_unrated_logged_) {
        m_ldf_boundary_unrated_logged_ = true;
        SPDLOG_WARN(
            "Line '{}': boundary pf band without a finite flow rating: no "
            "import/export guard, the head cannot export on a signed flow "
            "column (set tmax_ab / tmax_ba)",
            ln.name);
      }
      const double k_e = legacy ? k_sym : k_exp;
      if (!sgn.empty()) {
        if (legacy) {
          imp_terms.insert(imp_terms.end(), sgn.begin(), sgn.end());
        } else {
          const auto pin = [&](double ub, int k)
          {
            return lp.add_col({
                .lowb = 0.0,
                .uppb = unbounded(ub, lp) ? LinearProblem::DblMax : ub,
                .class_name = cname,
                .variable_name = BoundaryPinName,
                .variable_uid = uid(),
                .context = make_block_context(scenario.uid(), suid, buid, k),
            });
          };
          const auto pp = pin(rs_imp, 0);
          const auto pn = pin(rs_exp, 1);
          auto split =
              SparseRow {
                  .class_name = cname,
                  .constraint_name = BoundaryPinName,
                  .variable_uid = uid(),
                  .context = make_block_context(scenario.uid(), suid, buid),
              }
                  .equal(0.0);
          split.reserve(2 + sgn.size());
          split[pp] = 1.0;
          split[pn] = -1.0;
          for (const auto& [col, d] : sgn) {
            split[col] -= d;
          }
          std::ignore = lp.add_row(std::move(split));
          imp_terms.emplace_back(pp, 1.0);
          exp_terms.emplace_back(pn, 1.0);
        }
      }
      for (const int side : {+1, -1}) {
        // side·Q ≤ …: an upper bound of Q_in when side·boundary_dir > 0
        const double k_p = side * boundary_dir > 0 ? k_ind : k_cap;
        auto row =
            SparseRow {
                .class_name = cname,
                .constraint_name = BoundaryQName,
                .variable_uid = uid(),
                .context = make_block_context(
                    scenario.uid(), suid, buid, side > 0 ? 0 : 1),
            }
                .less_equal(0.0);
        row.reserve(1 + imp_terms.size() + exp_terms.size());
        row[qcol] = side;
        for (const auto& [col, coef] : imp_terms) {
          row[col] -= k_p * coef;
        }
        for (const auto& [col, coef] : exp_terms) {
          row[col] -= k_e * coef;
        }
        std::ignore = lp.add_row(std::move(row));
      }
      if (guard) {
        const auto z = lp.add_col({
            .lowb = 0.0,
            .uppb = 1.0,
            .is_integer = ldf_integer,
            .class_name = cname,
            .variable_name = BoundaryDirName,
            .variable_uid = uid(),
            .context = make_block_context(scenario.uid(), suid, buid),
        });
        // Σ p⁺ − R⁺·z ≤ 0,   Σ p⁻ + R⁻·z ≤ R⁻
        for (const int k : {0, 1}) {
          const auto& terms = k == 0 ? imp_terms : exp_terms;
          const double r = k == 0 ? r_imp : r_exp;
          auto row =
              SparseRow {
                  .class_name = cname,
                  .constraint_name = BoundaryDirName,
                  .variable_uid = uid(),
                  .context = make_block_context(scenario.uid(), suid, buid, k),
              }
                  .less_equal(k == 0 ? 0.0 : r);
          row.reserve(1 + terms.size());
          for (const auto& [col, coef] : terms) {
            row[col] += coef;
          }
          row[z] = k == 0 ? -r : r;
          std::ignore = lp.add_row(std::move(row));
        }
      }
    }
    if (q_cost > 0.0) {
      const auto qabs = lp.add_col({
          .lowb = 0.0,
          .uppb = LinearProblem::DblMax,
          .cost = CostHelper::block_ecost(scenario, stage, block, q_cost),
          .class_name = cname,
          .variable_name = BoundaryQAbsName,
          .variable_uid = uid(),
          .context = make_block_context(scenario.uid(), suid, buid),
      });
      for (const int side : {+1, -1}) {
        auto row =
            SparseRow {
                .class_name = cname,
                .constraint_name = BoundaryQAbsName,
                .variable_uid = uid(),
                .context = make_block_context(
                    scenario.uid(), suid, buid, side > 0 ? 0 : 1),
            }
                .greater_equal(0.0);
        row.reserve(2);
        row[qabs] = 1.0;
        row[qcol] = -side;
        std::ignore = lp.add_row(std::move(row));
      }
    }
  };

  // Reactive series losses r·Q²/V² (`ldf_q_loss_segments`): secant
  // segments of |Q| = q⁺ + q⁻, q⁺ − q⁻ = Q, slopes (k_r/2)·h·(2s − 1)
  // on segments of width h = S/n; half of the loss is drawn at each
  // end's active balance.  With `ldf_q_loss_guard` a binary z keeps
  // q⁺ ≤ S·z, q⁻ ≤ S·(1 − z), so |Q| is exact.
  const int q_segments = opts.ldf_q_loss_segments();
  const bool q_guard = opts.ldf_q_loss_guard();
  // Returns the segment columns: they draw active power at both ends,
  // so the AC check must count them as the line's own loss.
  const auto add_q_losses = [&](ColIndex qcol, double rating, const auto& block)
  {
    std::vector<ColIndex> segs;
    const auto buid = block.uid();
    if (unbounded(rating, lp) || rating <= 0.0) {
      // Once per line, not per (stage, block): the rating is usually
      // unbounded on every block of an unrated line.
      if (!m_ldf_q_loss_unrated_logged_) {
        m_ldf_q_loss_unrated_logged_ = true;
        SPDLOG_WARN(
            "Line '{}': ldf_q_loss_segments needs a finite rating; "
            "no reactive losses",
            ln.name);
      }
      return segs;
    }
    const auto col = [&](std::string_view name, double ub, bool integer, int k)
    {
      return lp.add_col({
          .lowb = 0.0,
          .uppb = ub,
          .is_integer = integer,
          .class_name = cname,
          .variable_name = name,
          .variable_uid = uid(),
          .context = make_block_context(scenario.uid(), suid, buid, k),
      });
    };
    // A one-way Q keeps only its direction's piece: |Q| = ±Q, no
    // guard binary.
    const bool keep_p = q_dir != line_direction::Verdict::ba;
    const bool keep_n = q_dir != line_direction::Verdict::ab;
    const auto qp = keep_p ? std::optional {col(QLossDirName, rating, false, 0)}
                           : std::nullopt;
    const auto qn = keep_n ? std::optional {col(QLossDirName, rating, false, 1)}
                           : std::nullopt;
    auto split =
        SparseRow {
            .class_name = cname,
            .constraint_name = QLossDirName,
            .variable_uid = uid(),
            .context = make_block_context(scenario.uid(), suid, buid, 0),
        }
            .equal(0.0);
    if (qp) {
      split[*qp] = 1.0;
    }
    if (qn) {
      split[*qn] = -1.0;
    }
    split[qcol] = -1.0;
    std::ignore = lp.add_row(std::move(split));
    auto sum =
        SparseRow {
            .class_name = cname,
            .constraint_name = QLossSegName,
            .variable_uid = uid(),
            .context = make_block_context(scenario.uid(), suid, buid),
        }
            .equal(0.0);
    if (qp) {
      sum[*qp] = -1.0;
    }
    if (qn) {
      sum[*qn] = -1.0;
    }
    const double h = rating / q_segments;
    const auto pa = pa_rows.find(buid);
    const auto pb = pb_rows.find(buid);
    for (int s = 1; s <= q_segments; ++s) {
      const auto seg = col(QLossSegName, h, false, s);
      segs.push_back(seg);
      sum[seg] = 1.0;
      const double slope = kr_loss / 2.0 * h * ((2.0 * s) - 1.0);
      if (pa != pa_rows.end()) {
        lp.row_at(pa->second)[seg] = -slope / 2.0;
      }
      if (pb != pb_rows.end()) {
        lp.row_at(pb->second)[seg] = -slope / 2.0;
      }
    }
    std::ignore = lp.add_row(std::move(sum));
    if (q_guard && qp && qn) {
      const auto z = col(QLossDirName, 1.0, true, 2);
      for (const int side : {0, 1}) {
        auto row =
            SparseRow {
                .class_name = cname,
                .constraint_name = QLossDirName,
                .variable_uid = uid(),
                .context =
                    make_block_context(scenario.uid(), suid, buid, side + 1),
            }
                .less_equal(side == 0 ? 0.0 : rating);
        row[side == 0 ? *qp : *qn] = 1.0;
        row[z] = side == 0 ? -rating : rating;
        std::ignore = lp.add_row(std::move(row));
      }
    }
    return segs;
  };

  for (const auto& block : stage.blocks()) {
    const auto buid = block.uid();
    const auto wa = wa_cols.find(buid);
    const auto wb = wb_cols.find(buid);
    if (wa == wa_cols.end() || wb == wb_cols.end()) {
      continue;
    }
    // Open line (``in_service`` / ``scenario_in_service`` = 0): no Q
    // column and no voltage-drop row, so the two bus voltages decouple.
    if (!is_in_service(scenario, stage, buid)) {
      continue;
    }
    const auto ctx = make_block_context(scenario.uid(), suid, buid);
    ac = LdfAcRec {};
    book(pa_rows, buid, ldf_ploss_a, false, ac.booked_pa);
    book(pb_rows, buid, ldf_ploss_b, false, ac.booked_pb);
    book(qa_rows, buid, ldf_qloss_a, true, ac.booked_qa);
    book(qb_rows, buid, ldf_qloss_b, true, ac.booked_qb);
    const double offset = [&]
    {
      const auto v = ldf_drop_offset.at(suid, buid);
      return v && std::isfinite(*v) ? *v : 0.0;
    }();
    const double rhs = -offset;
    const auto qcol = lp.add_col({
        .lowb =
            q_dir == line_direction::Verdict::ab ? 0.0 : -LinearProblem::DblMax,
        .uppb =
            q_dir == line_direction::Verdict::ba ? 0.0 : LinearProblem::DblMax,
        .class_name = cname,
        .variable_name = QflowName,
        .variable_uid = uid(),
        .context = ctx,
    });
    qcols[buid] = qcol;
    if (const auto it = qa_rows.find(buid); it != qa_rows.end()) {
      lp.row_at(it->second)[qcol] = -1.0;
    }
    if (const auto it = qb_rows.find(buid); it != qb_rows.end()) {
      lp.row_at(it->second)[qcol] = 1.0;
    }

    static const std::vector<std::pair<ColIndex, double>> no_flow {};
    const auto fit = flow.find(buid);
    const auto& pterms = fit == flow.end() ? no_flow : fit->second;

    if (phase_rec) {
      m_ldf_phase_[{scenario.uid(), suid, buid}] = LdfPhaseTerms {
          .pterms = pterms,
          .qcol = qcol,
          .inv_v2 = 1.0 / v2,
          .inv_v02 = inv_v02,
          .rx_abs = (std::abs(r_pu) + std::abs(x_pu)) * v2,
          .tie = tie,
      };
    }

    if (boundary_dir != 0) {
      add_boundary_q(qcol, pterms, block);
    }
    std::vector<ColIndex> qloss_segs;
    if (q_segments > 0 && kr_loss != 0.0) {
      qloss_segs = add_q_losses(qcol, flow_rating(pterms), block);
    }

    if (loop_rows) {
      LdfAngle ang {.phi_rad = phi_rad, .bound = angle_bound(pterms)};
      for (const auto& [col, sign] : pterms) {
        if (kx != 0.0) {
          ang.terms.emplace_back(col, inv_v02 * kx / 2.0 * sign);
        }
      }
      if (kr != 0.0) {
        ang.terms.emplace_back(qcol, -inv_v02 * kr / 2.0);
      }
      m_ldf_angle_[{scenario.uid(), suid, buid}] = std::move(ang);
    }

    // Sending voltage seen through the tap: w_a/t² or the y column.
    std::optional<ColIndex> ycol;
    if (tap_var) {
      ycol = lp.add_col({
          .lowb = 0.0,
          .uppb = LinearProblem::DblMax,
          .class_name = cname,
          .variable_name = VsqTapName,
          .variable_uid = uid(),
          .context = ctx,
      });
      ycols[buid] = *ycol;
      auto lo =
          SparseRow {
              .class_name = cname,
              .constraint_name = TapName,
              .variable_uid = uid(),
              .context = make_block_context(scenario.uid(), suid, buid, 0),
          }
              .greater_equal(0.0);
      lo.reserve(2);
      lo[*ycol] = 1.0;
      lo[wa->second] = -1.0 / (tmax * tmax);
      std::ignore = lp.add_row(std::move(lo));
      auto hi =
          SparseRow {
              .class_name = cname,
              .constraint_name = TapName,
              .variable_uid = uid(),
              .context = make_block_context(scenario.uid(), suid, buid, 1),
          }
              .less_equal(0.0);
      hi.reserve(2);
      hi[*ycol] = 1.0;
      hi[wa->second] = -1.0 / (tmin * tmin);
      std::ignore = lp.add_row(std::move(hi));
      if (tap_steps > 0 && tmax > tmin) {
        add_discrete_taps(*ycol, wa->second, buid);
      }
    }

    // Line charging (`Line::shunt_q`, MVAr at 1 p.u.): (b/2)·|V|² at
    // each end, the sending one seen through the tap (series side,
    // MATPOWER convention).  Fixed lines only: a candidate / switchable
    // line would inject it unbuilt / open.
    if (charging != 0.0) {
      if (const auto it = qa_rows.find(buid); it != qa_rows.end()) {
        auto& row = lp.row_at(it->second);
        if (ycol) {
          row[*ycol] += 0.5 * charging;
        } else {
          row[wa->second] += 0.5 * charging / (tap * tap);
        }
      }
      if (const auto it = qb_rows.find(buid); it != qb_rows.end()) {
        lp.row_at(it->second)[wb->second] += 0.5 * charging;
      }
      ac.charging = charging;
    }

    SparseRow drow {
        .class_name = cname,
        .constraint_name = VdropName,
        .variable_uid = uid(),
        .context = ctx,
    };
    // One allocation per row instead of a 1, 2, 4, ... regrowth of both
    // flat_map vectors (the rows of a 22 M-column LDF build).
    drow.reserve(4 + pterms.size());
    if (ycol) {
      drow[*ycol] = 1.0;
    } else {
      drow[wa->second] = 1.0 / (tap * tap);
    }
    drow[wb->second] = -1.0;
    for (const auto& [col, sign] : pterms) {
      if (kr != 0.0) {
        drow[col] = -kr * sign;
      }
    }
    if (kx != 0.0) {
      drow[qcol] = -kx;
    }
    if (candidate) {
      // Candidate line (no installed capacity): the drop holds only when
      // built.  |drop| ≤ M·(1 − C/C_max); unbuilt (C = 0) the capacity
      // and polygon rows already force P = Q = 0, so M only has to cover
      // |w_a/t² − w_b| from the voltage bounds.
      const double m_big = big_m(wa->second, wb->second, offset);
      const double coef = m_big / cap_max;
      if (hull) {
        // Hull: no drop row of its own; its drop terms join the exact
        // drop row of the replaced line (add_ldf_replacement).
        auto& terms = m_ldf_hull_terms_[{scenario.uid(), suid, buid}];
        for (const auto& [col, c] : drow.cmap) {
          if (col != wa->second && col != wb->second) {
            terms.emplace_back(col, c);
          }
        }
      } else {
        auto upper = drow;
        upper[*capacity_col] = coef;
        upper.less_equal(m_big + rhs);
        drows[buid] = lp.add_row(std::move(upper));
        drow[*capacity_col] = -coef;
        drow.greater_equal(-m_big + rhs);
        drow.context = make_block_context(scenario.uid(), suid, buid, 1);
        const auto lo_row = lp.add_row(std::move(drow));
        ac.drop_rows.push_back(lo_row);
        if (circuit_m) {
          // provisional; add_ldf_replacement sets the circuit M
          m_ldf_alt_rows_[{scenario.uid(), suid, buid}] = LdfAltRows {
              .up = drows[buid],
              .lo = lo_row,
              .cap = *capacity_col,
              .cap_max = cap_max,
              .m_bounds = m_big,
              .d_max = drop_per_mva * cap_max,
              .rhs = rhs,
          };
        }
      }
      // Hull rows: |(2r/V²)·P + (2x/V²)·Q| ≤ M·C/C_max.  Redundant at
      // C ∈ {0, C_max}; they tighten the LP relaxation of fractional
      // builds (a partial circuit cannot carry a full circuit's flow
      // with a voltage drop that is not there).  A tie has no drop
      // terms: the rows would read 0 ≤ M·C/C_max.
      for (const double sgn : {1.0, -1.0}) {
        if (tie) {
          break;
        }
        SparseRow zrow {
            .class_name = cname,
            .constraint_name = VdropCapName,
            .variable_uid = uid(),
            .context =
                make_block_context(scenario.uid(), suid, buid, sgn > 0 ? 0 : 1),
        };
        zrow.reserve(2 + pterms.size());
        for (const auto& [col, sign] : pterms) {
          if (kr != 0.0) {
            zrow[col] = sgn * kr * sign;
          }
        }
        if (kx != 0.0) {
          zrow[qcol] = sgn * kx;
        }
        zrow[*capacity_col] = -coef;
        zrow.less_equal(0.0);
        std::ignore = lp.add_row(std::move(zrow));
      }
      if (nsides < 3) {
        // keep Q = 0 on an unbuilt line without the polygon
        for (const double sgn : {1.0, -1.0}) {
          auto qrow =
              SparseRow {
                  .class_name = cname,
                  .constraint_name = MvaName,
                  .variable_uid = uid(),
                  .context = make_block_context(
                      scenario.uid(), suid, buid, sgn > 0 ? 0 : 1),
              }
                  .less_equal(0.0);
          qrow[qcol] = sgn;
          qrow[*capacity_col] = -1.0;
          std::ignore = lp.add_row(std::move(qrow));
        }
      }
    } else {
      if (offset != 0.0) {
        drow.equal(rhs);
      }
      drows[buid] = lp.add_row(std::move(drow));
    }
    LdfReplaceRows* rec = nullptr;
    if (!candidate) {
      rec = &m_ldf_replace_rows_[{scenario.uid(), suid, buid}];
      rec->drop = drows[buid];
      rec->big_m = big_m(wa->second, wb->second, offset);
      rec->drop_per_mva = drop_per_mva;
      rec->rhs = rhs;
    }
    if (ac_rec) {
      ac.bus_a = bus_a_lp.uid();
      ac.bus_b = bus_b_lp.uid();
      // A hull-form alternative has no drop row of its own (its terms
      // sit in the replaced line's row), so it records none.
      if (const auto dit = drows.find(buid); dit != drows.end()) {
        ac.drop_rows.insert(ac.drop_rows.begin(), dit->second);
      }
      ac.ycol = ycol;
      ac.tap = tap;
      ac.r_pu = r_pu;
      ac.x_pu = x_pu;
      ac.cap_max = candidate ? cap_max : 0.0;
      ac.offset = offset;
      std::vector<ColIndex> cols;
      for (const auto& [col, sign] : pterms) {
        cols.push_back(col);
        ac.drop_p.emplace_back(col, sign);
      }
      ac.drop_q = qcol;
      for (const auto* h : {&lossp_cols, &lossn_cols}) {
        const auto& inner = find_or_empty_inner(*h, scenario, stage);
        if (const auto it = inner.find(buid); it != inner.end()) {
          cols.push_back(it->second);
        }
      }
      // The reactive-loss secants draw active power at both ends: part of
      // the line's own LP loss, which the SLP replaces by r·ℓ (left out,
      // the r·Q²/V² part was paid twice).  Kept apart from the flow
      // terms: the SLP moves the sending-end half to the receiving end
      // so the drop row's P stays the AC sending power.
      for (const auto col : qloss_segs) {
        ac.lossterms.push_back(coefs(pa_rows, pb_rows, buid, col));
      }
      if (capacity_col) {
        cols.push_back(*capacity_col);
        ac.qterms.push_back(coefs(qa_rows, qb_rows, buid, *capacity_col));
      }
      for (const auto col : cols) {
        ac.pterms.push_back(coefs(pa_rows, pb_rows, buid, col));
      }
      ac.qterms.push_back(coefs(qa_rows, qb_rows, buid, qcol));
      m_ldf_ac_[{scenario.uid(), suid, buid}] = std::move(ac);
    }

    // ── MVA polygon ──────────────────────────────────────────────────
    if (nsides < 3 || pterms.empty()) {
      continue;
    }
    double rating = 0.0;
    if (!capacity_col && use_smax) {
      rating = *ln.smax;
    } else if (!capacity_col) {
      // Max of the two directions: an asymmetric rating (a prosumer tie
      // with tmax_ba > tmax_ab, or a one-way B→A line) must not cap the
      // reverse flow at the forward limit; the flow bounds keep each
      // direction's own limit.
      double fwd = 0.0;
      double rev = 0.0;
      for (const auto& [col, sign] : pterms) {
        if (sign > 0.0) {
          fwd += lp.get_col_uppb(col);
          // a signed flow column carries the reverse limit as −lowb
          rev += std::max(-lp.get_col_lowb(col), 0.0);
        } else {
          rev += lp.get_col_uppb(col);
        }
      }
      // An unbounded reverse (tmax_ba unset) keeps the forward rating;
      // a one-way B→A line (no forward capacity) uses its reverse rating
      // (unbounded → no polygon), never a zero rating that would force
      // P = Q = 0 (`line_direction_mode`).
      if (unbounded(rev, lp)) {
        rating = fwd > 0.0 ? fwd : rev;
      } else {
        rating = std::max(fwd, rev);
      }
    }
    // Dynamic line rating of the block: the thermal (MVA) limit, which
    // the column bounds may not carry (loss modes put it in rows) and a
    // capacity column does not see at all.
    const auto dit = dlr_rating.find(buid);
    const std::optional<double> dlr_cap = dit != dlr_rating.end()
        ? std::optional<double> {dit->second}
        : std::nullopt;
    if (dlr_cap && !capacity_col) {
      rating = unbounded(rating, lp) ? *dlr_cap : std::min(rating, *dlr_cap);
    }
    if (!capacity_col && unbounded(rating, lp)) {
      continue;
    }
    // Thermal derate of the block (unset = 1): scales the rating, or the
    // capacity column's coefficient of an expandable line.
    const double rfac_in = ldf_rating_factor.at(suid, buid).value_or(1.0);
    if (rfac_in < 0.0) {
      throw std::runtime_error(
          std::format("Line '{}': ldf_rating_factor must be >= 0 (got {})",
                      ln.name,
                      rfac_in));
    }
    // An inscribed polygon shrinks the radius by cos(π/n).
    const double rfac = rfac_in * inscribe;
    if (rec != nullptr) {
      rec->rating =
          rfac * (capacity_col ? lp.get_col_uppb(*capacity_col) : rating);
      rec->mva_count = nsides;
    }
    for (int k = 0; k < nsides; ++k) {
      const double th = 2.0 * std::numbers::pi * k / nsides;
      const double c = std::cos(th);
      const double s = std::sin(th);
      auto prow =
          SparseRow {
              .class_name = cname,
              .constraint_name = MvaName,
              .variable_uid = uid(),
              .context = make_block_context(scenario.uid(), suid, buid, k),
          }
              .less_equal(capacity_col ? 0.0 : rfac * rating);
      for (const auto& [col, sign] : pterms) {
        if (std::abs(c) > 1e-12) {
          prow[col] = c * sign;
        }
      }
      if (std::abs(s) > 1e-12) {
        prow[qcol] = s;
      }
      if (capacity_col) {
        prow[*capacity_col] = -rfac;
      }
      const auto prow_idx = lp.add_row(std::move(prow));
      if (rec != nullptr && k == 0) {
        rec->mva_first = prow_idx;
      }
    }
    // `ldf_qflow_bound = rating`: |Q| ≤ the polygon's extent along Q,
    // R = rfac·rating (rfac·C_max with a capacity column), times the
    // exact factor `ldf_polygon_q_factor(n)` = max_k sin(2π(k+½)/n) /
    // cos(π/n) of the polygon's vertices: 1 when 4 | n (a side normal to
    // the Q axis), 1/cos(π/n) for n ≡ 2 (mod 4) (a vertex on the Q axis),
    // in between for odd n.  Attained at a vertex and implied by the
    // polygon rows, so
    // the bound never cuts a feasible point (the DLR polygon, switch
    // and replacement rows only tighten it); it only removes a free
    // column.  An unbounded or non-positive radius keeps Q free.
    if (qflow_rating) {
      const double radius =
          rfac * (capacity_col ? lp.get_col_uppb(*capacity_col) : rating);
      if (!unbounded(radius, lp) && radius > 0.0) {
        const double qmax = radius * ldf_polygon_q_factor(nsides);
        lp.set_col_lowb(qcol, std::max(lp.get_col_lowb(qcol), -qmax));
        lp.set_col_uppb(qcol, std::min(lp.get_col_uppb(qcol), qmax));
      }
    }
    // Expandable line under DLR: the conductor's per-block rating caps
    // the MVA too (a second polygon at min(DLR, C_max)), so the derate
    // reaches the reactive flow and not only the active flow bound.
    if (capacity_col && dlr_cap && *dlr_cap < lp.get_col_uppb(*capacity_col)) {
      for (int k = 0; k < nsides; ++k) {
        const double th = 2.0 * std::numbers::pi * k / nsides;
        const double c = std::cos(th);
        const double s = std::sin(th);
        auto drow =
            SparseRow {
                .class_name = cname,
                .constraint_name = MvaName,
                .variable_uid = uid(),
                .context =
                    make_block_context(scenario.uid(), suid, buid, nsides + k),
            }
                .less_equal(*dlr_cap * inscribe);
        for (const auto& [col, sign] : pterms) {
          if (std::abs(c) > 1e-12) {
            drow[col] = c * sign;
          }
        }
        if (std::abs(s) > 1e-12) {
          drow[qcol] = s;
        }
        std::ignore = lp.add_row(std::move(drow));
      }
    }
  }

  if (candidate && ln.replaces.has_value()) {
    add_ldf_replacement(sc, scenario, stage, lp, *capacity_col, cap_max);
  }

  // Reconfiguration switch: one binary x per (scenario, stage);
  // |drop| ≤ M·(1 − x) and the MVA polygon ≤ rating·x.
  if (ln.switchable.value_or(false) && !qcols.empty()) {
    if (candidate || capacity_col || ln.replaces.has_value()) {
      throw std::runtime_error(
          std::format("Line '{}': a switchable line must be an existing, "
                      "non-expandable line (not a candidate or an alternative)",
                      line().name));
    }
    const auto xcol = lp.add_col({
        .lowb = 0.0,
        .uppb = 1.0,
        .is_integer = ldf_integer,
        .class_name = cname,
        .variable_name = SwitchName,
        .variable_uid = uid(),
        .context = make_stage_context(scenario.uid(), suid),
    });
    m_ldf_switch_cols_[{scenario.uid(), suid}] = xcol;
    for (const auto& block : stage.blocks()) {
      const auto buid = block.uid();
      const auto it = m_ldf_replace_rows_.find({scenario.uid(), suid, buid});
      if (it == m_ldf_replace_rows_.end()) {
        continue;
      }
      auto& rec = it->second;
      if (rec.mva_count < 3 || unbounded(rec.rating, lp)) {
        throw std::runtime_error(std::format(
            "Line '{}': a switchable line needs a finite rating and "
            "`mva_polygon_sides` >= 3",
            line().name));
      }
      auto lo = lp.row_at(rec.drop);  // copy
      lo.context = make_block_context(scenario.uid(), suid, buid, 1);
      lo[xcol] = -rec.big_m;
      lo.greater_equal(-rec.big_m + rec.rhs);
      rec.drop_lo = lp.add_row(std::move(lo));
      auto& up = lp.row_at(rec.drop);
      up[xcol] = rec.big_m;
      up.lowb = -lp.infinity();
      up.uppb = rec.big_m + rec.rhs;
      for (int k = 0; k < rec.mva_count; ++k) {
        auto& prow = lp.row_at(RowIndex {rec.mva_first.value_of() + k});
        prow[xcol] = -rec.rating;
        prow.uppb = 0.0;
      }
    }
  }

  const auto st_key = std::tuple {scenario.uid(), suid};
  if (!qcols.empty()) {
    qflow_cols[st_key] = std::move(qcols);
    vdrop_rows[st_key] = std::move(drows);
  }
  if (!ycols.empty()) {
    vsqtap_cols[st_key] = std::move(ycols);
  }
}

void LineLP::add_ldf_replacement(const SystemContext& sc,
                                 const ScenarioLP& scenario,
                                 const StageLP& stage,
                                 LinearProblem& lp,
                                 ColIndex capacity_col,
                                 double cap_max) const
{
  const auto& replaces = line().replaces;
  if (!replaces) {
    return;
  }
  const auto& old_lp = sc.element(LineLPSId {*replaces});
  if (old_lp.line().switchable.value_or(false)) {
    throw std::runtime_error(std::format(
        "Line '{}' replaces '{}', a switchable line (not supported)",
        line().name,
        old_lp.line().name));
  }
  if (old_lp.uid() == uid()) {
    throw std::runtime_error(std::format(
        "Line '{}': `replaces` names the line itself", line().name));
  }
  if (sc.options().use_ldf_coupled() && !old_lp.line().ldf_mutual_lines.empty())
  {
    throw std::runtime_error(std::format(
        "Line '{}' replaces '{}', a phase line coupled by "
        "ldf_mutual_lines (not supported under ldf_phase_model = coupled)",
        line().name,
        old_lp.line().name));
  }
  const auto suid = stage.uid();
  const auto cname = Element::class_name.full_name();
  const double inv_cap = 1.0 / cap_max;

  // Σ α ≤ 1 over the alternatives of the replaced line.
  const auto st_key = std::tuple {scenario.uid(), suid};
  auto sit = old_lp.m_ldf_replace_sum_rows_.find(st_key);
  if (sit == old_lp.m_ldf_replace_sum_rows_.end()) {
    auto srow =
        SparseRow {
            .class_name = cname,
            .constraint_name = ReplaceName,
            .variable_uid = old_lp.uid(),
            .context = make_stage_context(scenario.uid(), suid),
        }
            .less_equal(1.0);
    sit = old_lp.m_ldf_replace_sum_rows_
              .emplace(st_key, lp.add_row(std::move(srow)))
              .first;
  }
  lp.row_at(sit->second)[capacity_col] = inv_cap;
  old_lp.m_ldf_alt_terms_[st_key].emplace_back(capacity_col, inv_cap);

  bool any = false;
  for (const auto& block : stage.blocks()) {
    const auto buid = block.uid();
    const auto it =
        old_lp.m_ldf_replace_rows_.find({scenario.uid(), suid, buid});
    if (it == old_lp.m_ldf_replace_rows_.end()) {
      continue;
    }
    auto& rec = it->second;
    if (rec.mva_count < 3 || unbounded(rec.rating, lp)) {
      throw std::runtime_error(std::format(
          "Line '{}' replaces '{}', which needs a finite rating and "
          "`mva_polygon_sides` >= 3",
          line().name,
          old_lp.line().name));
    }
    any = true;
    if (const auto hit = m_ldf_hull_terms_.find({scenario.uid(), suid, buid});
        hit != m_ldf_hull_terms_.end())
    {
      // Hull: the replaced line's drop row stays exact and takes this
      // alternative's drop terms (in its ≥ copy too, once one exists).
      const auto drop_lo = rec.drop_lo;
      for (const auto& [col, coef] : hit->second) {
        lp.row_at(rec.drop)[col] += coef;
        if (drop_lo.has_value()) {
          lp.row_at(drop_lo.value())[col] += coef;
        }
      }
      for (int k = 0; k < rec.mva_count; ++k) {
        lp.row_at(RowIndex {rec.mva_first.value_of() + k})[capacity_col] =
            rec.rating * inv_cap;
      }
      continue;
    }
    // |drop_old| ≤ M·Σα: the equality becomes a pair of inequalities.
    // Per-circuit M: once this alternative carries the section, the
    // old row is off by this alternative's drop, ≤ its d_max.
    double m_old = rec.big_m;
    if (const auto ait = m_ldf_alt_rows_.find({scenario.uid(), suid, buid});
        ait != m_ldf_alt_rows_.end())
    {
      const auto& alt = ait->second;
      m_old = std::min(rec.big_m, alt.d_max);
      rec.alts.push_back(alt);
      // Each alternative's rows are off, when it is not built, by the
      // drop of the circuit in service: the old line or another one.
      const double d_old = rec.drop_per_mva * rec.rating;
      for (std::size_t k = 0; k < rec.alts.size(); ++k) {
        double d = d_old;
        for (std::size_t j = 0; j < rec.alts.size(); ++j) {
          if (j != k) {
            d = std::max(d, rec.alts[j].d_max);
          }
        }
        const auto& a = rec.alts[k];
        const double m = std::min(a.m_bounds, d);
        auto& up = lp.row_at(a.up);
        up[a.cap] = m / a.cap_max;
        up.uppb = m + a.rhs;
        auto& lo = lp.row_at(a.lo);
        lo[a.cap] = -m / a.cap_max;
        lo.lowb = -m + a.rhs;
      }
    }
    const double m_coef = m_old * inv_cap;
    const auto prev_lo = rec.drop_lo;
    RowIndex drop_lo = prev_lo.value_or(RowIndex {});
    if (!prev_lo.has_value()) {
      auto lo = lp.row_at(rec.drop);  // copy
      lo.context = make_block_context(scenario.uid(), suid, buid, 1);
      lo.greater_equal(rec.rhs);
      drop_lo = lp.add_row(std::move(lo));
      rec.drop_lo = drop_lo;
      auto& up = lp.row_at(rec.drop);
      up.lowb = -lp.infinity();
      up.uppb = rec.rhs;
    }
    lp.row_at(rec.drop)[capacity_col] = -m_coef;
    lp.row_at(drop_lo)[capacity_col] = m_coef;
    // MVA polygon of the old line: ≤ rating·(1 − Σα).
    for (int k = 0; k < rec.mva_count; ++k) {
      lp.row_at(RowIndex {rec.mva_first.value_of() + k})[capacity_col] =
          rec.rating * inv_cap;
    }
  }
  if (!any) {
    throw std::runtime_error(std::format(
        "Line '{}' replaces '{}', which has no LinDistFlow rows here "
        "(it must be an existing line listed before its alternatives)",
        line().name,
        old_lp.line().name));
  }
}

auto LineLP::ldf_status(const ScenarioLP& scenario,
                        const StageLP& stage,
                        const LinearProblem& lp) const
    -> std::optional<LdfStatus>
{
  if (qflow_cols_at(scenario, stage).empty()) {
    return std::nullopt;
  }
  if (const auto x = ldf_switch_col(scenario, stage)) {
    return LdfStatus {.terms = {{*x, 1.0}}};
  }
  if (const auto c = capacity_col_at(stage);
      c && capacity_at(stage, 0.0) <= 0.0)
  {
    const double cap_max = std::max(lp.get_col_uppb(*c), 1e-9);
    return LdfStatus {.terms = {{*c, 1.0 / cap_max}}};
  }
  LdfStatus st {.constant = 1.0};
  if (const auto it =
          m_ldf_replace_sum_rows_.find({scenario.uid(), stage.uid()});
      it != m_ldf_replace_sum_rows_.end())
  {
    for (const auto& [col, coef] : lp.row_at(it->second).cmap) {
      st.terms.emplace_back(col, -coef);
    }
  }
  return st;
}

auto LineLP::ldf_ac_drop_rows(const ScenarioLP& scenario,
                              const StageLP& stage,
                              BlockUid block) const -> std::vector<RowIndex>
{
  std::vector<RowIndex> rows;
  const auto key = std::tuple {scenario.uid(), stage.uid(), block};
  if (const auto it = m_ldf_ac_.find(key); it != m_ldf_ac_.end()) {
    rows = it->second.drop_rows;
  }
  if (const auto it = m_ldf_replace_rows_.find(key);
      it != m_ldf_replace_rows_.end())
  {
    if (const auto& lo = it->second.drop_lo; lo.has_value()) {
      rows.push_back(*lo);
    }
  }
  return rows;
}

double LineLP::ldf_ac_status(const ScenarioLP& scenario,
                             const StageLP& stage,
                             BlockUid block,
                             std::span<const double> sol) const
{
  const auto* rec = ldf_ac_rec(scenario, stage, block);
  if (rec == nullptr) {
    return 0.0;
  }
  const auto at = [&](ColIndex c)
  { return sol[static_cast<std::size_t>(c.value_of())]; };
  if (const auto x = ldf_switch_col(scenario, stage)) {
    return std::clamp(at(*x), 0.0, 1.0);
  }
  if (rec->cap_max > 0.0) {
    const auto c = capacity_col_at(stage);
    return c ? std::clamp(at(*c) / rec->cap_max, 0.0, 1.0) : 0.0;
  }
  double st = 1.0;
  if (const auto it = m_ldf_alt_terms_.find({scenario.uid(), stage.uid()});
      it != m_ldf_alt_terms_.end())
  {
    for (const auto& [col, coef] : it->second) {
      st -= coef * at(col);
    }
  }
  return std::clamp(st, 0.0, 1.0);
}

}  // namespace gtopt
