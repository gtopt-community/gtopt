/**
 * @file      line_losses.hpp
 * @brief     Modular transmission line losses engine
 * @date      2026-04-03
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * Provides a pluggable loss-model dispatch for transmission lines.
 * Each LineLossesMode has its own implementation function that adds
 * the appropriate variables and constraints to the LP.
 *
 * ### Supported modes
 *
 * Counts are PER LOSSY LINE, PER BLOCK — a mode's LP footprint is
 * `count × n_lossy_lines × n_blocks`.  (`K` = number of segments / tangents.)
 *
 * (`K` = segments/tangents, `L` = `loss_secant_segments`, default 1.)
 *
 *   - `none`                 — 0 rows, 1 col  (signed flow)
 *   - `linear`               — 0 rows, 2 cols (flow per dir)
 *   - `piecewise` (≠tangent) — wraps `bidirectional`: 4 rows, 2K+4 cols
 *   - `piecewise` (tangent layout, legacy shared) — K rows, 3 cols
 *   - `bidirectional`        — 4 rows, 2K+4 cols (per-dir segs)
 *   - `piecewise_direct`     — 0 rows, 2K cols (per-dir segs only)
 *   - `tangent_signed_flow`  — K rows (K tangents, one dropped when K
 *     is odd — prefer EVEN K — or ±f secant pairs), 2 cols (signed flow,
 *     loss); an explicit L > 1 adds L abs-flow `v` cols, 2 abs rows and
 *     1 chord
 *   - `tangent_signed_flow` + SOS2 λ-form — K+3 rows + 1 SOS2 set,
 *     2L+3 cols
 *   - `adaptive` / `dynamic` — resolved at config time (piecewise /
 *     bidirectional)
 *
 * `tangent_signed_flow` (Coffrin outer-approximation; `LinePwlLayout::tangent`)
 * is the plexos2gtopt DEFAULT (eps=0.1, K=6) and is BOTH the most compact
 * (2 cols) AND the most accurate: its K tangent inequalities form a LOWER
 * outer envelope of `(R/V²)·f²`, exact at every tangent point.  CAVEAT — it
 * never over-states loss ONLY while the bus-dual pair-sum stays
 * non-negative: under a negative pair-sum the LP raises the loss column
 * up to its bound `c·F²` (see
 * `test_line_losses_negative_lmp_kvl.cpp` and the ε-threshold notes in
 * `line.hpp::loss_thermal_cost`); the exact fix is the SOS2 λ-form
 * (`loss_use_sos2` + `loss_secant_segments ≥ 2`).  Example footprint
 * (10-05, 278 lossy lines × 168 blocks): `tangent K=6` → 93,408 cols /
 * 326,928 rows, vs the regressed `piecewise uniform/midpoint K=2–5` mix
 * → 284,088 cols / 93,408 rows.
 *
 * ### Mathematical background
 *
 * Quadratic loss: `P_loss = R · f² / V²`  [MW], with R [Ω], f [MW], V [kV].
 *
 * Piecewise-linear approximation with K segments over `[0, f_max]`:
 *   - Segment width: `w = f_max / K`
 *   - Segment k (1-based) loss coefficient: `loss_k = w · R · (2k−1) / V²`
 *   - Total: `loss = Σ_k loss_k · seg_k`, with `Σ_k seg_k = |f|`
 *
 * PWL layout (`LinePwlLayout`, line_enums.hpp) controls ACCURACY at fixed K:
 *   - `uniform`  — equal-width SECANT chords.  A chord is an UPPER bound of the
 *     convex quadratic: exact at the segment endpoints, over-stating between
 *     them, worst near `f = 0`.  On a lightly-loaded line (`f ≪ f_max`) with
 *     few segments the first chord (constant slope `R·w/V²`) sits far above the
 *     true `R·f²/V²`, over-stating loss by ≈ `w/f`.  Aggregated this is why the
 *     uniform mix booked 93.3 GWh of loss against only ~40 GWh that the flows
 *     physically support (10-05).
 *   - `midpoint` — each chord shifted to the segment midpoint → de-biased.
 *   - `tangent`  — Coffrin tangents: a LOWER outer envelope, exact at the
 *     tangent points, never over-states.  Preferred (and the intended default).
 *
 * References:
 * - [1] dos Santos & Diniz, "A Dynamic Piecewise Linear Model
 *       for DC Transmission Losses in Optimal Scheduling Problems",
 *       IEEE Trans. Power Syst., vol. 26, no. 2, pp. 508–519, 2011.
 * - [2] Wood & Wollenberg, "Power Generation, Operation and Control",
 *       3rd ed., Wiley, Ch. 13 (incremental transmission losses).
 * - [3] FERC Staff Paper, "Optimal Power Flow Paper 2: Linearization",
 *       December 2012.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <gtopt/line.hpp>
#include <gtopt/linear_problem.hpp>

namespace gtopt
{

class PlanningOptionsLP;
struct ModelOptions;
class SystemContext;
class ScenarioLP;
class StageLP;
class BlockLP;

namespace line_losses
{

// ─── Configuration ──────────────────────────────────────────────────

/**
 * @brief Resolved loss parameters for LP construction.
 *
 * Built once per (line, stage) and used for every block in that stage.
 */
/// Single-secant loss factor (``R·fmax/V²``, p.u. of the flow) at or
/// above which `LineLP` warns that the secant is sized by an unrated
/// line: 20 % of every MW booked as loss, far above any real
/// line at its rating.
inline constexpr double secant_lossfactor_warn = 0.2;

/// Flow cap [MW] at or above which a line counts as UNRATED for the
/// loss model: ``tmax = 9999`` (and larger round numbers) is the
/// "unlimited" placeholder of MATPOWER / PSS/E / PLP style data, never a
/// physical range.  Such a line, like one with no ``tmax`` at all, gets
/// its loss PWL spread over `physical_loss_range` instead.
/// The flow cap itself is not changed.
inline constexpr double tmax_placeholder = 9999.0;

/// True when the flow cap @p fmax [MW] gives no physical range for the
/// loss model: unset (0), non-finite, or a placeholder
/// (≥ `tmax_placeholder`).
[[nodiscard]] constexpr bool is_unrated_flow_cap(double fmax) noexcept
{
  return !(fmax > 0.0) || !(fmax < tmax_placeholder);
}

/// Physical flow range [MW] of an unrated line in one stage
///: ``min(G, D)`` with
///   - ``G = Σ_g max_b pmax_g`` (generator ``pmax``, else ``capacity``):
///     no line carries more than every unit together injects;
///   - ``D = kLossRangeDemandMargin · max_b Σ_d lmax_d``: in a DC
///     network without circulation (no phase shifter loops) every MW on
///     a line is delivered to a load or lost on the way, so no line
///     carries more than the peak system demand plus the losses (the
///     margin, 20 %, bounds them).
/// A side that is not defined (≤ 0 or non-finite) is skipped; ``0``
/// (no range) when neither is.  Flow above the range (a phase-shifter
/// loop, storage charging) keeps a quadratic loss through the overflow
/// ladder of the decoupled envelope, priced at ``loss_overflow_cost``.
inline constexpr double kLossRangeDemandMargin = 1.2;

[[nodiscard]] inline double physical_loss_range(double gen_mw,
                                                double peak_demand_mw) noexcept
{
  const auto ok = [](double v) { return v > 0.0 && std::isfinite(v); };
  const double demand_mw = kLossRangeDemandMargin * peak_demand_mw;
  if (ok(gen_mw) && ok(demand_mw)) {
    return std::min(gen_mw, demand_mw);
  }
  if (ok(gen_mw)) {
    return gen_mw;
  }
  return ok(demand_mw) ? demand_mw : 0.0;
}

/// Coefficient k [1/MW] of the quadratic line loss `P_loss = k · f²`:
/// `R/V²` with R [Ω] and V² [kV²] (`LineLP::impedance_v2`); 0 without a
/// voltage base.  R is the line's own (its parallel circuits already in
/// one equivalent); the tap ratio does not enter.
[[nodiscard]] constexpr double quadratic_loss_coeff(double resistance,
                                                    double V2) noexcept
{
  return V2 > 0.0 ? resistance / V2 : 0.0;
}

/// Loss of a flow outside any LP: `quadratic·f² + linear·|f|` [MW].
struct AnalyticLoss
{
  double quadratic {0.0};  ///< [1/MW]
  double linear {0.0};  ///< [p.u.]

  [[nodiscard]] constexpr double operator()(double flow) const noexcept
  {
    return (quadratic * flow * flow) + (linear * (flow < 0.0 ? -flow : flow));
  }
  [[nodiscard]] constexpr bool operator==(const AnalyticLoss&) const noexcept =
      default;
};

/// `R/V²·f²` when the line has a resistance, else `lossfactor·|f|` (a DC
/// link or a converter station given by its lumped factor).  The same
/// precedence as `make_config`: a PWL mode uses R, and falls back to
/// `lossfactor`.
[[nodiscard]] constexpr AnalyticLoss analytic_loss(double resistance,
                                                   double V2,
                                                   double lossfactor) noexcept
{
  if (resistance > 0.0 && V2 > 0.0) {
    return {.quadratic = quadratic_loss_coeff(resistance, V2)};
  }
  return {.linear = lossfactor > 0.0 ? lossfactor : 0.0};
}

struct LossConfig
{
  LineLossesMode mode {};  ///< Fully resolved (no `adaptive`)
  LossAllocationMode allocation {};
  double lossfactor {};  ///< Effective linear loss [p.u.]
  double resistance {};  ///< R [Ω]
  double V2 {};  ///< V² [kV²]
  int nseg {1};  ///< Segment count for PWL modes
  /// Row-scale multiplier for the loss-link constraint
  /// (`s · loss − Σ s · loss_k · seg_k = 0`).  Default `1.0` (no
  /// scaling).  Lifts the smallest segment coefficient
  /// `seg_width · R / V²` (typically ~1e-6 for HV lines) toward O(1)
  /// so simplex pivoting doesn't see microscopic nonzeros.  Set
  /// globally via `model_options.scale_loss_link`; `PlanningLP`
  /// auto-computes from `median(R/V²)` when unset.
  double loss_row_scale {1.0};
  /// Segment-layout strategy for the PWL loss approximation.  See
  /// `LinePwlLayout` (line_enums.hpp): `uniform` (default; equal-
  /// width secant chords — preserves pre-2026-05 behaviour),
  /// `equal_error` (√-spaced minimax: same K and LP row count, ~√K
  /// better worst-case chord error), `tangent` (outer approximation,
  /// reserved for future).  Per-line override via
  /// `Line.loss_pwl_layout`; otherwise inherits from
  /// `ModelOptions.loss_pwl_layout` (TBD) — default `uniform`.
  LinePwlLayout pwl_layout {LinePwlLayout::uniform};
  /// Upper envelope [MW] over which the K PWL segments are spread.
  /// DECOUPLED from the flow cap: when the caller supplies a positive
  /// value (typically the ORIGINAL line rating for a soft-cap /
  /// `enforce_level`-lifted line whose `fmax` flow cap is inflated),
  /// the loss segments concentrate over THIS range rather than `fmax`.
  /// `0.0` (default) means "use the per-direction `fmax`/`block_tmax`"
  /// — i.e. the legacy flow-cap-anchored envelope, fully backward
  /// compatible.  The envelope never caps the flow: past it (up to the
  /// flow cap) every PWL mode adds a geometric ladder of extra tangent
  /// points / secant segments (`overflow_breakpoints`, ratio ≤ 1.4) so
  /// the loss stays within ≈ 2.8 % of the quadratic `R·f²/V²`.
  double loss_envelope {0.0};
  /// Per-MWh cost stamped on the per-direction loss columns
  /// (``loss_p`` / ``loss_n``) in ``piecewise``/``bidirectional`` modes.
  /// Strictly breaks LP-relax bidirectional-flow degeneracy: among all
  /// primal-feasible solutions sharing the same net dispatch the LP
  /// picks the one with single-direction flow.  ``0.0`` here means no
  /// ε; ``LineLP`` passes the resolved value (per-line override, else
  /// ``model_options.loss_thermal_cost``, else 0.1 $/MWh; an explicit 0
  /// disables it).  The $/MWh value is block-duration weighted
  /// (``CostHelper::block_ecost``) like any energy cost.  Inert for
  /// ``none``, ``linear``,
  /// ``piecewise_direct``, and ``tangent`` layouts.
  double loss_thermal_cost {0.0};
  /// Opt-in gate + cost [$/MWh] of the ``tangent_signed_flow`` abs-flow
  /// proxy ``v_l`` (segment form, no SOS2).  Unset (default, and the
  /// struct default) = no ``v`` column, abs row or ``v`` chord.  Set
  /// (any value ≥ 0) builds them, with this cost on every ``v_l`` (via
  /// ``CostHelper::block_ecost``; ``0`` = zero cost).  ``LineLP`` passes
  /// the resolved value (per-line ``Line.loss_flow_abs_cost``, else
  /// ``model_options.loss_flow_abs_cost``, else unset).  Inert outside
  /// ``tangent_signed_flow``, under SOS2 and under ``mean_value``.
  std::optional<double> loss_flow_abs_cost {};
  /// L-secant pieces of the ``tangent_signed_flow`` chord upper bound
  /// (issue #504).  ``1`` (default): no |f| proxy, ``ℓ`` capped by its
  /// column bound.  ``L > 1`` matters only with ``use_sos2`` (λ-form) or
  /// an explicitly set ``loss_flow_abs_cost`` (``L`` columns
  /// ``v_l ∈ [0, envelope/L]``, chord ``ℓ ≤ Σ chord_slope_l · v_l``,
  /// ``chord_slope_l = (R/V²)·(envelope/L)·(2l − 1)``); otherwise it
  /// gives the same LP as ``L = 1``.  Inert outside
  /// ``tangent_signed_flow`` mode.
  int nseg_secant {1};
  /// Toggle SOS2 enforcement on the ``L`` secant-segment columns
  /// emitted when ``nseg_secant > 1`` (issue #504).  Without SOS2 the
  /// LP exploits the segment freedom to maximise the chord ceiling;
  /// with SOS2 at most two consecutive ``v_l`` are non-zero, forcing
  /// fill order ``v_1`` → … → ``v_L``.  Requires a MIP-capable LP
  /// backend with native SOS2 (CPLEX / Gurobi / SCIP) unless
  /// ``sos2_binary`` is set; see ``SolverBackend::add_sos2`` for the
  /// support matrix.  Inert outside ``tangent_signed_flow`` mode or
  /// when ``nseg_secant ≤ 1``.
  bool use_sos2 {false};
  /// Encode the λ-ladder SOS2 with binaries instead of a native SOS2
  /// set (``model_options.sos2_fallback``, resolved by ``LineLP``
  /// against the backend's ``supports_sos2``): ``n−1`` segment
  /// selectors ``z_s ∈ {0,1}``, ``Σ z_s = 1`` and
  /// ``λ_l ≤ z_{l−1} + z_l``.  Same feasible set, so the same
  /// optimum.  Inert unless ``use_sos2``.
  bool sos2_binary {false};
  /// Price [$/MWh] on the loss carried by the OVERFLOW tier past a
  /// decoupled ``loss_envelope`` (flow in ``(envelope, fmax]``).  Each
  /// overflow column is charged this price times its marginal loss —
  /// ``c·(b_{j−1}+b_j)`` per MW on |f| ladder columns and overflow
  /// secant segments, ``c·(b²−envelope²)`` per unit on SOS2 λ weights,
  /// ``1`` per MW on the split overflow loss column of the ``tangent``
  /// layout — so the tier costs exactly this price per MWh of loss
  /// above ``c·envelope²``.  Closes the overflow energy sink (see
  /// ``Line.loss_overflow_cost``).  ``0.0`` (default here; ``LineLP``
  /// passes the resolved value, default the case's
  /// ``demand_fail_cost``) disables it.  Inert when
  /// there is no overflow tier (no envelope or ``fmax ≤ envelope``).
  double loss_overflow_cost {0.0};
  /// The flow cap is a PLACEHOLDER, not a rating (no
  /// ``tmax`` or one >= `tmax_placeholder`, loss envelope from
  /// `physical_loss_range`).  The overflow tier past the envelope is
  /// then the ONE unbounded column of an unlimited line, never a
  /// geometric ladder ending on the placeholder: a ladder to 1e6 / 1e30
  /// MW put chord slopes ``c·(b_{j−1}+b_j)`` up to ~1e26 and loss
  /// bounds ``c·F²`` into the matrix (1e30: the solve failed).  The flow
  /// column keeps the placeholder bound.  Set by `LineLP`.
  bool placeholder_cap {false};
  /// How the thermal limit treats the loss (see ``LineThermalLimitMode``,
  /// line_enums.hpp).  ``flow`` (default) leaves the LP untouched;
  /// ``sending`` / ``full`` bound ``f_dir + a·ℓ_dir ≤ T_dir`` per
  /// direction (``a`` = sending-bus loss share, resp. ``1``) and fold
  /// the same ``a·ℓ_dir`` into the capacity rows of expandable lines.
  /// ``LineLP`` resolves it (per-line override, else
  /// ``model_options.line_thermal_limit_mode``, else ``flow``).
  LineThermalLimitMode thermal_limit {LineThermalLimitMode::flow};
  /// PWL shape of the ``tangent_signed_flow`` loss rows
  /// (``LineLossPwl``): ``tangent`` (default, the K tangents, outer
  /// approximation) or ``secant`` (⌈K/2⌉ secants of ``c·|f|²`` per
  /// direction, inner approximation).  ``LineLP`` resolves it (per-line
  /// override, else ``model_options.line_losses_pwl``).
  LineLossPwl pwl {LineLossPwl::tangent};
  /// Tangent points of ``tangent_signed_flow`` under
  /// ``pwl = tangent`` (``LineLossTangentPoints``): ``midpoint``
  /// (default, historical), ``rating`` or ``minimax``.
  LineLossTangentPoints tangent_points {LineLossTangentPoints::midpoint};
  /// Breakpoints of the secant-family pieces under ``pwl = secant /
  /// centered / mean_value`` (``LineLossSecantNodes``): ``uniform``
  /// (default, historical) or ``quadratic`` (``x_j = F·(j/m)²``).
  LineLossSecantNodes secant_nodes {LineLossSecantNodes::uniform};
  /// Ordered-fill cap on the PWL segment columns
  /// (`model_options.loss_segment_bound`, default `true`).
  bool segment_flow_cap {true};
  /// One-way line (`Line.flow_direction` / `line_direction_mode`):
  /// `+1` = only A→B, `-1` = only B→A, `0` = both directions (default,
  /// today's LP).  The two-column modes need nothing extra (the reverse
  /// direction gets a zero limit and emits no column); it switches
  /// `tangent_signed_flow` to its ONE-SIDED form: only the tangents on
  /// the live side, `Σ v_l = ±f` as one equality instead of the two abs
  /// rows (with `L = 1` and no overflow tier the `v` column is
  /// substituted out and the chord sits on `f`), and the SOS2 ladder
  /// keeps only the live-side breakpoints.
  int one_way_sign {0};
};

// ─── PWL geometry (exposed for unit testing) ────────────────────────

/// Geometry of one piecewise-linear segment built by ``add_segments``
/// for the static PWL approximation of the convex loss curve
/// ``ℓ(f) = (R/V²)·f²`` on ``[0, envelope]``.
///
///   * ``width``  — Δf covered by this segment (becomes the seg col's
///                  upper bound when caps are enforced; the LP picks
///                  ``Σ seg_k = |f|``).
///   * ``slope``  — chord slope of ``ℓ/(R/V²)`` on this segment, i.e.
///                  the geometric pre-factor.  The actual loss-row
///                  coefficient is ``slope × R / V²``.
struct SegGeom
{
  double width;
  double slope;
};

/// Compute the per-segment ``(width, slope)`` for the static PWL
/// approximation of the line-loss curve.  ``layout = uniform`` (the
/// default and currently the only mode with a meaningful per-segment
/// distribution — ``equal_error`` aliases to it for convex quadratic;
/// ``tangent`` uses a structurally different LP, not this function)
/// gives equal-width chords:
///
///   width_k  = envelope / K
///   slope_k  = (envelope / K) × (2k − 1)              ← chord (a + b)
///
/// so the loss-row coefficient on ``seg_k`` is
/// ``loss_k = slope_k × R / V²``.  Caller (``add_segments``) must
/// pass the FULL envelope (``effective_fmax`` = ``tmax`` when
/// ``enforce_level ≥ 1``, ``2·tmax`` when ``enforce_level = 0``);
/// passing ``seg_width = envelope/K`` by mistake makes every slope
/// shrink by ``1/K`` and the LP underestimate loss accordingly.
/// Exposed via this public header so unit tests can pin the formula.
[[nodiscard]] SegGeom loss_segment_geometry(
    double envelope,
    int nseg,
    int k,
    LinePwlLayout layout = LinePwlLayout::uniform) noexcept;

/// Geometry of one tangent line in the outer-approximation PWL
/// formulation (``layout = tangent``).  Tangent ``k`` touches the
/// convex quadratic ``ℓ(f) = (R/V²)·f²`` at ``touch_point = t_k``
/// and forms the LP inequality
///
///     loss ≥ slope_coef · |f| + intercept_coef       (pre-`R/V²`)
///
/// i.e. ``loss ≥ R/V² · (2·t_k · |f| − t_k²)``.
///
/// Fields are the GEOMETRIC pre-``R/V²`` values, so unit tests can
/// validate the curve math independently of any specific line's
/// resistance / voltage.  ``add_tangents`` multiplies both by
/// ``R/V²`` (and by ``loss_row_scale``) when stamping rows.
struct TangentGeom
{
  double touch_point;  ///< t_k where the tangent meets the curve
  double slope_coef;  ///< 2 · t_k (pre-R/V²); coef on |f| in `loss ≥ …`
  double intercept_coef;  ///< -t_k² (pre-R/V²); intercept in `loss ≥ …`
};

/// Compute the ``k``-th tangent's geometry for the outer-approximation
/// PWL loss model.  Tangent touch points are uniform partition
/// midpoints on ``[0, envelope]``:
///
///     t_k = envelope · (2k − 1) / (2K)
///
/// giving a max chord-error of ``(envelope/(2K))²`` at partition
/// boundaries — same magnitude as the secant overestimate (uniform
/// mode) but BELOW the curve (LP underestimates loss).  ``k`` is
/// 1-based; ``layout`` accepted only as ``tangent`` (other layouts
/// return ``{0, 0, 0}`` since this geometry is meaningless for them).
[[nodiscard]] TangentGeom loss_tangent_geometry(
    double envelope,
    int nseg,
    int k,
    LinePwlLayout layout = LinePwlLayout::tangent) noexcept;

// ─── tangent_signed_flow lower-bound geometry ──────────────────────

/// Per-direction piece count ``m = ⌈K/2⌉`` of the ``tangent_signed_flow``
/// lower bound for ``K = nseg`` pieces over the signed range (K = 8 →
/// 4 per direction).  Under ``pwl = secant`` / ``centered`` with a segment-form
/// or SOS2 chord of ``nseg_secant = L > 1`` pieces, ``m`` is rounded up
/// to a multiple of ``L`` so that every chord node is a secant node:
/// the secant PWL then never exceeds the L-piece chord (otherwise the
/// LP would be infeasible at some flows).  ``nseg < 1`` → 0.
[[nodiscard]] int tsf_pieces_per_direction(int nseg,
                                           LineLossPwl pwl,
                                           int nseg_secant = 1) noexcept;

/// Signed tangent points ``t`` of the ``tangent_signed_flow`` tangent
/// lower bound on ``[−F, +F]`` (``F = envelope``) for ``K = nseg``:
///   * ``midpoint``: ``F·(2k − K − 1)/K``, k = 1..K (historical order);
///   * ``rating``:   ``∓j·F/m``, j = 1..m (exact at 0 via ``ℓ ≥ 0`` and
///     at ``±F``);
///   * ``minimax``:  ``∓j·F/(m + ½)`` (max error ``c·F²/(2m + 1)²``).
/// ``m = ⌈K/2⌉``; the non-midpoint lists run from ``−t_m`` up to
/// ``+t_m``.  Empty when ``nseg < 1`` or ``envelope ≤ 0``.
[[nodiscard]] std::vector<double> tsf_tangent_points(
    double envelope, int nseg, LineLossTangentPoints placement);

/// Nodes ``0 = x_0 < x_1 < … < x_m = envelope`` of the secant lower
/// bound of one direction: ``x_j = j·F/m`` (``uniform``, default) or
/// ``x_j = F·(j/m)²`` (``quadratic``).  Each consecutive pair
/// ``(x_{j−1}, x_j)`` gives the row
/// ``ℓ ≥ c·(x_{j−1} + x_j)·|f| − c·x_{j−1}·x_j − δ·c·(x_j − x_{j−1})²``
/// (``δ = tsf_secant_shift(pwl)``).  The last node is ``envelope``
/// exactly.
[[nodiscard]] std::vector<double> tsf_secant_nodes(
    double envelope,
    int m,
    LineLossSecantNodes spacing = LineLossSecantNodes::uniform);

// ─── Adaptive per-line K allocation (cube-root rule) ───────────────

/// Options for ``compute_adaptive_loss_segments``.
///
/// Defaults track the Python plexos2gtopt converter (see
/// ``scripts/plexos2gtopt/parsers.py::_apply_adaptive_loss_segments``):
/// 1 % worst-case error budget, floor of 2 segments (one segment is a
/// degenerate single secant), ceiling of 6 (hard LP-cost cap so the
/// rule never explodes K on extreme lines).
struct AdaptiveSegmentsOpts
{
  /// Worst-case PWL secant-error budget, as a fraction of the sum of
  /// per-line analytical peak losses ``Σ_i L_max,i`` with
  /// ``L_max,i = R_i · f_max,i²``.  When the raw KKT solution lands
  /// inside ``[floor, ceiling]`` for every line, the realised total
  /// error satisfies ``Σ_i L_max,i / (4 K_i²) ≤ err_pct · Σ_i L_max,i``.
  /// Set ≤ 0 to disable adaptive mode (every lossy line gets ``ceiling``).
  double err_pct {0.01};
  /// Minimum K per lossy line.  Floor=2 because a single secant
  /// reduces to a linear approximation, which collapses to ``linear``
  /// loss mode and is handled elsewhere.
  int floor {2};
  /// Maximum K per lossy line.  Acts as a hard LP-cost cap so the
  /// rule never spends >ceiling segments on an outlier line whose
  /// ``L_max`` would otherwise demand K≫6 under a tight budget.
  int ceiling {6};
};

/// Allocate per-line PWL segment counts using the KKT cube-root rule.
///
/// Given parallel ``resistances`` and ``peak_flows`` for ``N`` lines
/// and a worst-case error budget ``err_pct``, returns a length-``N``
/// vector of segment counts ``K_i`` minimising the total LP cost
/// ``Σ K_i`` subject to
///
///     Σ_i L_max,i / (4 K_i²)  ≤  err_pct · Σ_i L_max,i,
///         L_max,i  =  R_i · f_max,i²,        floor ≤ K_i ≤ ceiling.
///
/// The KKT-optimal allocation is ``K_i ∝ L_max,i^(1/3)``; concretely
///
///     S  = Σ_i L_max,i^(1/3)
///     B  = err_pct · Σ_i L_max,i
///     c  = √(S / (4·B))
///     K_i = clamp(⌈c · L_max,i^(1/3)⌉, floor, ceiling)
///
/// Lossless lines (``R_i ≤ 0`` OR ``f_max,i ≤ 0``) get ``K_i = 0`` so
/// the caller's PWL builder can omit them entirely.
///
/// Empirically on a national-grid-sized system (281 lossy lines, L spans 5
/// orders of magnitude), this Pareto-dominates uniform-K=4 on every
/// axis at ``err_pct ≥ 0.02``: 39 % fewer LP variables, $1.73 M lower
/// LP cost (tighter PWL upper bound), and comparable CPLEX time —
/// because uniform K wastes segments on small lines whose true loss is
/// already negligible.
///
/// When ``opts.err_pct ≤ 0`` returns ``opts.ceiling`` for every lossy
/// line (uniform-K fallback).
///
/// @param resistances  R_i for each line (any unit, must match peak_flows)
/// @param peak_flows   f_max,i for each line (any unit, must match)
/// @param opts         budget + floor + ceiling
/// @return             K_i for each line (length == resistances.size())
/// @pre                ``resistances.size() == peak_flows.size()``
/// @pre                ``opts.floor ≥ 1`` and ``opts.ceiling ≥ opts.floor``
[[nodiscard]] std::vector<int> compute_adaptive_loss_segments(
    std::span<const double> resistances,
    std::span<const double> peak_flows,
    const AdaptiveSegmentsOpts& opts = {});

// ─── Dynamic per-line PWL layout selection ─────────────────────────

/// Result of ``compute_dynamic_loss_layout`` per line.
///
/// Encodes the two outputs of the dynamic rule:
///   * ``K``         segment count assigned by the cube-root rule
///                   (Phase 1 — identical to
///                   ``compute_adaptive_loss_segments``)
///   * ``layout``    PWL layout chosen by the mean-error allocator
///                   (Phase 2 — ``uniform`` for most lines, ``midpoint``
///                   for the heaviest mean-error contributors).
///
/// ``K = 0`` and ``layout = LinePwlLayout::uniform`` signals a lossless
/// line (R ≤ 0 or fmax ≤ 0); the caller's PWL builder should omit it.
struct DynamicAssignment
{
  int K {0};
  LinePwlLayout layout {LinePwlLayout::uniform};
};

/// Options for ``compute_dynamic_loss_layout``.  Reuses the same
/// ``err_pct`` budget that drives the adaptive K rule — the single
/// user-facing knob controls both per-line K (worst-case bound) AND
/// per-line layout (mean-error cancellation).
struct DynamicLayoutOpts
{
  double err_pct {0.01};  ///< same single budget as AdaptiveSegmentsOpts
  int floor {2};
  int ceiling {6};
};

/// Allocate per-line ``(K, layout)`` jointly under the same
/// ``err_pct`` budget that drives the adaptive K rule.
///
/// **Phase 1 — K allocation** (identical to
/// ``compute_adaptive_loss_segments``): cube-root rule
/// ``K_i ∝ L_max,i^(1/3)`` clamped to ``[floor, ceiling]``, bounding
/// the worst-case PWL secant error
/// ``Σ L_max,i / (4 K_i²) ≤ err_pct · Σ L_max,i``.
///
/// **Phase 2 — layout selection**: start every line at ``uniform``
/// (presolve eliminates the loss column → fastest LP).  Compute the
/// system-wide signed mean error
///
///     E_sys  =  Σ_uniform L_max,i / (6 K_i²)
///               − Σ_midpoint L_max,i / (12 K_i²)
///
/// (uniform overstates by +L/(6K²); midpoint understates by −L/(12K²)).
/// If ``E_sys ≤ err_pct · Σ L_max,i`` ⇒ keep all uniform; done.
/// Otherwise greedily flip the line with the largest mean-error
/// contribution (``L_i / K_i²``, highest first) to midpoint.  Each
/// flip reduces E_sys by ``L_i / (4 K_i²)`` (= the worst-case error
/// of that line).  Stop when either:
///   1. ``|E_sys| ≤ err_pct · Σ L_max,i`` (budget met), OR
///   2. the next flip would move ``E_sys`` further from zero than its
///      current value (greedy local optimum reached — typically when a
///      single heavy line's contribution exceeds the budget on its own).
///
/// The latter stop condition prevents overshoot into the negative
/// budget zone: without it, the greedy would happily keep flipping
/// past E_sys = 0 and land at -|E_sys| of the same magnitude.
///
/// When ``opts.err_pct ≤ 0`` returns ``{K = ceiling, layout = uniform}``
/// for every lossy line (uniform-K fallback; no layout decision needed).
///
/// @param resistances  R_i for each line (any unit, must match peak_flows)
/// @param peak_flows   f_max,i for each line (any unit, must match)
/// @param opts         budget + floor + ceiling
/// @return             per-line ``(K_i, layout_i)`` (length == size())
/// @pre                ``resistances.size() == peak_flows.size()``
/// @pre                ``opts.floor ≥ 1`` and ``opts.ceiling ≥ opts.floor``
[[nodiscard]] std::vector<DynamicAssignment> compute_dynamic_loss_layout(
    std::span<const double> resistances,
    std::span<const double> peak_flows,
    const DynamicLayoutOpts& opts = {});

// ─── Results ────────────────────────────────────────────────────────

/**
 * @brief LP indices produced by add_block() for one block.
 */
struct BlockResult
{
  std::optional<ColIndex> fp_col;  ///< A→B flow column (aggregator)
  std::optional<ColIndex> fn_col;  ///< B→A flow column (aggregator)
  /// Per-direction LINEAR loss factor stamped on `fp_col` / `fn_col`
  /// (`config.lossfactor`).  Non-zero ONLY under `LineLossesMode::
  /// linear`, where the line's loss is `fp_loss · primal(fp_col) +
  /// fn_loss · primal(fn_col)` — there is no explicit loss column or
  /// per-segment col in that mode.  Default `0` for every other mode
  /// (their loss is carried by `lossp_col` / `lossn_col` or the
  /// `seg_*_loss` vectors instead).
  double fp_loss {};
  double fn_loss {};
  std::optional<ColIndex> lossp_col;  ///< A→B loss column (PWL modes)
  std::optional<ColIndex> lossn_col;  ///< B→A loss column (PWL modes)
  std::optional<RowIndex> capp_row;  ///< A→B capacity constraint
  std::optional<RowIndex> capn_row;  ///< B→A capacity constraint
  /// Per-segment columns for the A→B direction.  Populated only by
  /// `piecewise_direct` mode, which has no aggregator (`fp_col` is
  /// empty).  Each segment carries its own bus-balance stamp with the
  /// per-segment loss factor; the Kirchhoff (KVL) row sums them with
  /// `+x_τ` per segment to recover `x_τ · f_p`.
  std::vector<ColIndex> seg_p_cols;
  /// Per-segment columns for the B→A direction.  Same semantics as
  /// `seg_p_cols`; KVL stamps each with `−x_τ`.
  std::vector<ColIndex> seg_n_cols;
  /// Per-segment physical loss factor `lf_k` for the A→B direction,
  /// parallel to `seg_p_cols` (same length / order).  Populated only by
  /// `piecewise_direct` mode.  `lf_k` is the exact coefficient stamped
  /// into the bus-balance rows for segment `k` (`seg_width · R ·
  /// (2k−1) / V²`), so the LP-consistent A→B loss is
  /// `Σ_k seg_p_loss[k] · primal(seg_p_cols[k])` in physical MW — there
  /// is NO extra column scale on this coefficient in direct mode.
  std::vector<double> seg_p_loss;
  /// Per-segment physical loss factor `lf_k` for the B→A direction,
  /// parallel to `seg_n_cols`.  Same semantics as `seg_p_loss`.
  std::vector<double> seg_n_loss;
  /// Single SIGNED flow column used by `tangent_signed_flow` mode
  /// (Coffrin outer approximation; no `fp`/`fn` decomposition).  When
  /// populated, `fp_col` / `fn_col` are empty and KVL stamps `+x_τ` on
  /// `flow_col` directly (sign comes from `f` itself).  Combined with
  /// `lossp_col` (a single quadratic-upper-bounded loss column).
  std::optional<ColIndex> flow_col;
  /// Auxiliary `|f|`-envelope column used by `tangent_signed_flow` to
  /// tighten the loss upper bound from the loose constant `R·fmax²/V²`
  /// to the linear-in-`|f|` chord `(R·fmax/V²) · v` (with `v ≥ |f|`).
  /// Internal to the loss model — KVL / bus balance do NOT stamp it.
  /// Set only with an explicit ``nseg_secant > 1`` without SOS2; every
  /// other line has no ``v`` (the loss rows sit on ``flow_col`` and the
  /// guard is ``loss_thermal_cost`` on the loss column).
  std::optional<ColIndex> f_abs_col;
  /// Thermal-limit rows ``f_dir + a·ℓ_dir ≤ T_dir`` added under
  /// ``LineThermalLimitMode::sending`` / ``full`` (A→B / B→A).  Empty
  /// under ``flow``, for lossless lines, when the coefficient ``a`` is 0
  /// or when ``T_dir`` is not finite.  ``linear`` mode never adds a row:
  /// it tightens the flow-column bound to ``T_dir / (1 + a·λ)`` instead.
  std::optional<RowIndex> thermalp_row;
  std::optional<RowIndex> thermaln_row;
};

// ─── Thermal limit with losses ──────────────────────────────────────

/// Share ``a`` of a direction's loss counted against its thermal limit
/// (``f_dir + a·ℓ_dir``): ``full`` → 1; ``sending`` → the loss share
/// booked at the sending bus (``receiver`` 0, ``split`` ½, ``sender`` 1;
/// ``tangent_signed_flow`` always ½); ``flow`` and ``none`` mode → 0.
[[nodiscard]] double thermal_loss_share(const LossConfig& config) noexcept;

/// Linear terms ``Σ coef·col`` of the loaded quantity ``f_dir + a·ℓ_dir``
/// of one direction (``forward`` = A→B) for the columns ``add_block``
/// produced, with ``a = thermal_loss_share(config)``:
///   * directional flow + loss columns: ``{(f, 1), (ℓ, a)}`` (``ℓ`` the
///     shared loss column for the ``tangent`` layout);
///   * ``tangent_signed_flow``: ``{(f, ±1), (ℓ, a)}``;
///   * ``piecewise_direct``: ``{(seg_k, 1 + a·lf_k)}``;
///   * ``linear``: ``{(f, 1 + a·λ)}``.
/// Loss terms are omitted when ``a = 0``, so the ``flow`` mode yields
/// the bare flow.  Empty when the direction has no flow column (e.g.
/// ``tmax_dir = 0``).  Used by the soft-cap (overload) band rows.
[[nodiscard]] std::vector<std::pair<ColIndex, double>> limit_terms(
    const LossConfig& config, const BlockResult& result, bool forward);

// ─── Mode resolution ────────────────────────────────────────────────

/**
 * @brief Resolve the effective LineLossesMode for a line.
 *
 * Fallback chain:
 *   0. `model_options.line_losses_override = true` and the global
 *      options set `use_line_losses` or `line_losses_mode`: the global
 *      `line_losses_mode()` on every line (per-line values ignored)
 *   1. Per-line `line_losses_mode` (string → enum)
 *   2. Per-line `use_line_losses` (deprecated bool: false → none)
 *   3. Global `line_losses_mode()` from PlanningOptionsLP
 *
 * If the resolved mode is `adaptive`, it is mapped to:
 *   - `bidirectional` if the line has expansion modules (`has_expansion`)
 *   - `piecewise` otherwise (smallest-LP shared-segment model)
 *
 * If the resolved mode is `dynamic`, it falls back to `piecewise`
 * (with a log warning on first call).
 *
 * If the resolved mode is `piecewise_direct` **and** the line has
 * expansion (`has_expansion`), it falls back to `piecewise` with a
 * one-shot warning — the direct model bakes the per-segment bound
 * `tmax/K` into variable bounds and cannot be linked to a capacity
 * column.
 *
 * @param line            The line data (per-element overrides)
 * @param options         Global planning options
 * @param has_expansion   Whether the line has capacity expansion (expcap)
 */
[[nodiscard]] LineLossesMode resolve_mode(const Line& line,
                                          const PlanningOptionsLP& options,
                                          bool has_expansion);

/// The global loss mode set explicitly by the model options:
/// `line_losses_mode_of(mo)` when `use_line_losses` or
/// `line_losses_mode` is set, `std::nullopt` when neither is (the
/// compiled default then applies, and there is nothing to override).
[[nodiscard]] std::optional<LineLossesMode> explicit_global_mode(
    const ModelOptions& mo);

/// The mode a line gets from its own `use_line_losses` /
/// `line_losses_mode` (steps 1-3 of `resolve_mode`, before the
/// adaptive / dynamic mapping), with `global` the global mode.
[[nodiscard]] LineLossesMode line_own_mode(const Line& line,
                                           LineLossesMode global);

/// Counts of the precedence check between the global loss switch and
/// the per-line values (`check_precedence`).
struct LossPrecedence
{
  /// Lines whose own values resolve to another mode than the global
  /// one forced by `line_losses_override = true`.
  std::size_t overridden {0};
  /// `line_losses_override = false` and the global switch is off
  /// (`use_line_losses = false` or mode `none`): lines that still get
  /// losses from their own values.
  std::size_t shadowed {0};
};

/// O(lines) build-time check of the global-vs-per-line loss precedence.
/// Logs one INFO line with the count of overridden lines
/// (`line_losses_override = true`) or one warn-once line with the count
/// of lines whose own values still enable losses while the global
/// switch is off (`line_losses_override = false`).
LossPrecedence check_precedence(std::span<const Line> lines,
                                const ModelOptions& mo);

/**
 * @brief Build a LossConfig for the given line and stage parameters.
 *
 * Combines mode resolution with physical parameter extraction.
 * For `linear` mode, auto-computes lossfactor from R/V if needed:
 *   `λ = R · f_max / V²`  (linearization at rated flow [2]).
 *
 * For PWL modes, validates that R > 0 and V > 0 and nseg > 1;
 * falls back to `linear` or `none` if insufficient.
 */
[[nodiscard]] LossConfig make_config(
    LineLossesMode mode,
    const Line& line,
    LossAllocationMode allocation,
    double lossfactor,
    double resistance,
    double voltage,
    int loss_segments,
    double fmax,
    double loss_row_scale = 1.0,
    double loss_envelope = 0.0,
    double loss_thermal_cost = 0.0,
    int nseg_secant = 1,
    bool use_sos2 = false,
    double loss_overflow_cost = 0.0,
    std::optional<double> loss_flow_abs_cost = std::nullopt);

// ─── LP construction ────────────────────────────────────────────────

/**
 * @brief Add loss model variables and constraints for one block.
 *
 * Dispatches to the appropriate mode implementation:
 *   - `none`:             single bidirectional flow, no loss
 *   - `linear`:           directional flows with loss coefficients
 *   - `piecewise`:        shared segments for |f| = fp + fn [1]
 *   - `bidirectional`:    independent segments per direction [3]
 *   - `piecewise_direct`: PLP-faithful, per-segment bus stamps, no
 *                         loss var/row (requires no capacity column)
 *
 * @return LP indices for the created variables and constraints.
 */
[[nodiscard]] BlockResult add_block(const LossConfig& config,
                                    const ScenarioLP& scenario,
                                    const StageLP& stage,
                                    const BlockLP& block,
                                    LinearProblem& lp,
                                    SparseRow& brow_a,
                                    SparseRow& brow_b,
                                    double block_tmax_ab,
                                    double block_tmax_ba,
                                    double block_tcost,
                                    std::optional<ColIndex> capacity_col,
                                    Uid uid,
                                    bool enforce_capacity = true);

}  // namespace line_losses
}  // namespace gtopt
