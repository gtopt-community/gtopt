// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdlib>
#include <numeric>
#include <optional>
#include <ranges>
#include <span>
#include <utility>
#include <vector>

#include <gtopt/builtin_defaults.hpp>
#include <gtopt/constraint_names.hpp>
#include <gtopt/cost_helper.hpp>
#include <gtopt/gtopt_main.hpp>
#include <gtopt/line.hpp>
#include <gtopt/line_losses.hpp>
#include <gtopt/line_lp.hpp>
#include <gtopt/logging.hpp>
#include <gtopt/lossless_mode.hpp>
#include <gtopt/model_options.hpp>
#include <gtopt/planning_options_lp.hpp>
#include <gtopt/std_compat.hpp>
#include <gtopt/system_context.hpp>
#include <gtopt/utils.hpp>
#include <gtopt/warn_once.hpp>

namespace gtopt::line_losses
{

// TODO(issue #504 follow-up): this ~2900-LOC TU holds every loss mode
// plus the geometry helpers and the add_block dispatcher.  Split it
// (non-functional, its own commit) into a `line_losses_detail.hpp`
// with the shared `detail::` helpers and one .cpp per mode family
// (linear, piecewise, bidirectional, piecewise_direct,
// tangent_signed_flow).

// ─── Mode resolution ────────────────────────────────────────────────

namespace
{

/// Map `adaptive` → piecewise/bidirectional; `dynamic` → piecewise;
/// demote `piecewise_direct` → `piecewise` if expansion is active.
///
/// `adaptive` now always picks `piecewise` (which itself wraps
/// `bidirectional` for every non-`tangent` layout — see `add_piecewise`
/// in this file).  Both KVL formulations get the same self-penalizing
/// LP shape — NOT arbitrage-free: circulation is still profitable
/// whenever the bus-dual PAIR-SUM goes negative (π_a + π_b < −2ε; one
/// strongly negative bus suffices, e.g. under KVL congestion — see
/// `test_line_losses_negative_lmp_kvl.cpp`) — 2K+4 cols and 4 rows per
/// (line, block, scenario, stage):
///   - has expansion              → `bidirectional` (2K+4 cols, 4 rows)
///   - no expansion + cycle_basis → `piecewise`    (2K+4 cols, 4 rows)
///   - no expansion + node_angle  → `piecewise`    (2K+4 cols, 4 rows)
///
/// Prior `adaptive` routed `cycle_basis` + no-expansion to
/// `piecewise_direct` (2K cols, 0 rows — the smallest-LP option).  That
/// choice has been retired because `piecewise_direct` has no link row
/// and no `fp`/`fn` aggregator, so the LP can dump quadratic loss into
/// fictitious bidirectional flow at any meshed line whose receiving bus
/// has a negative LMP.  Verified empirically on a large national test case
/// LP-relax: `piecewise_direct` produced ~1500 GWh of fictitious bidirectional
/// flow vs ~130 GWh under `piecewise` (which is itself 99 % cleaner
/// after the `piecewise` → `bidirectional` wrapping).  The 4-row cost
/// of `piecewise` is worth the arbitrage immunity in any case where
/// curtailment-priced demand or must-dispatch surplus can drive
/// receivers negative — i.e. virtually every realistic GTEP case.
///
/// `piecewise_direct` remains selectable explicitly when the caller
/// can guarantee non-negative receiver LMPs (PLP's historical
/// operating regime: no congestion + no curtailment pricing).
constexpr LineLossesMode resolve_adaptive_dynamic(
    LineLossesMode mode, bool has_expansion, KirchhoffMode /*kirchhoff_mode*/)
{
  switch (mode) {
    case LineLossesMode::adaptive:
      return has_expansion ? LineLossesMode::bidirectional
                           : LineLossesMode::piecewise;
    case LineLossesMode::dynamic:
      return LineLossesMode::piecewise;
    case LineLossesMode::piecewise_direct:
      return has_expansion ? LineLossesMode::piecewise
                           : LineLossesMode::piecewise_direct;
    default:
      return mode;
  }
}

}  // namespace

std::optional<LineLossesMode> explicit_global_mode(const ModelOptions& mo)
{
  if (!mo.use_line_losses.has_value() && !mo.line_losses_mode.has_value()
      && !mo.lossless.value_or(DefaultRef<Bool> {"model", "lossless"}))
  {
    return std::nullopt;
  }
  return PlanningOptionsLP::line_losses_mode_of(mo);
}

LineLossesMode line_own_mode(const Line& line, LineLossesMode global)
{
  if (!line.use_line_losses.value_or(true)) {
    return LineLossesMode::none;
  }
  if (auto m = line.line_losses_mode_enum()) {
    return *m;
  }
  if (line.use_line_losses.has_value()) {
    // Per-line enables losses: use global mode, but if global is also
    // none fall back to the compiled default (adaptive).
    return (global != LineLossesMode::none)
        ? global
        : PlanningOptionsLP::default_line_losses_mode.value();
  }
  return global;
}

LossPrecedence check_precedence(std::span<const Line> lines,
                                const ModelOptions& mo)
{
  LossPrecedence out {};
  const auto forced = explicit_global_mode(mo);
  const bool override_on =
      mo.lossless.value_or(DefaultRef<Bool> {"model", "lossless"})
      || mo.line_losses_override.value_or(
          PlanningOptionsLP::default_line_losses_override);
  const auto global = PlanningOptionsLP::line_losses_mode_of(mo);
  const auto own_values = [](const Line& line)
  {
    return line.use_line_losses.has_value()
        || line.line_losses_mode.has_value();
  };

  if (override_on) {
    if (!forced.has_value()) {
      static WarnOnceFlag warned;
      warn_once(warned,
                "model_options.line_losses_override = true but neither "
                "use_line_losses nor line_losses_mode is set globally: "
                "nothing to force, per-line values apply");
      return out;
    }
    for (const auto& line : lines) {
      if (own_values(line) && line_own_mode(line, global) != *forced) {
        ++out.overridden;
      }
    }
    SPDLOG_INFO(
        "  line_losses_override: global '{}' overrides per-line settings "
        "on {} line(s)",
        enum_name(*forced),
        out.overridden);
    return out;
  }

  if (!forced.has_value() || *forced != LineLossesMode::none) {
    return out;
  }
  for (const auto& line : lines) {
    if (own_values(line) && line_own_mode(line, global) != LineLossesMode::none)
    {
      ++out.shadowed;
    }
  }
  if (out.shadowed > 0) {
    static WarnOnceFlag warned;
    warn_once(warned,
              "global line losses are off (use_line_losses = false or "
              "line_losses_mode = none) but {} line(s) still get losses "
              "from their own use_line_losses / line_losses_mode; set "
              "model_options.line_losses_override=true to force",
              out.shadowed);
  }
  return out;
}

LineLossesMode resolve_mode(const Line& line,
                            const PlanningOptionsLP& options,
                            bool has_expansion)
{
  LineLossesMode mode {};

  // an explicit `use_line_losses = false` wins over a loss mode of the
  // same scope (the line, else the model options)
  const auto& mo = options.model_options();
  if (const auto gm = mo.line_losses_mode.value_or("none");
      !mo.use_line_losses.value_or(true) && gm != "none")
  {
    static WarnOnceFlag warned;
    warn_once(warned,
              "model_options.use_line_losses = false: line_losses_mode "
              "'{}' is ignored (no losses on lines without their own "
              "use_line_losses / line_losses_mode; "
              "model_options.line_losses_override = true forces it on "
              "every line)",
              gm);
  }
  if (options.line_losses_override() && explicit_global_mode(mo).has_value()) {
    // the global switch beats every per-line value
    mode = options.line_losses_mode();
  } else {
    if (!line.use_line_losses.value_or(true)) {
      if (const auto lm = line.line_losses_mode.value_or("none"); lm != "none")
      {
        static WarnOnceFlag warned;
        warn_once(warned,
                  "line '{}': use_line_losses = false, its line_losses_mode "
                  "'{}' is ignored (no losses)",
                  line.name,
                  lm);
      }
    }
    mode = line_own_mode(line, options.line_losses_mode());
  }

  if (mode == LineLossesMode::dynamic) {
    static WarnOnceFlag warned;
    warn_once(warned,
              "line_losses_mode 'dynamic' is not yet implemented; "
              "falling back to 'piecewise'");
  }

  if (mode == LineLossesMode::piecewise_direct && has_expansion) {
    static WarnOnceFlag warned;
    warn_once(warned,
              "line_losses_mode 'piecewise_direct' requires no capacity "
              "column; falling back to 'piecewise' on expandable lines");
  }

  return resolve_adaptive_dynamic(
      mode, has_expansion, options.kirchhoff_mode());
}

// ─── Config builder ─────────────────────────────────────────────────

LossConfig make_config(LineLossesMode mode,
                       const Line& line,
                       LossAllocationMode allocation,
                       double lossfactor,
                       double resistance,
                       double voltage,
                       int loss_segments,
                       double fmax,
                       double loss_row_scale,
                       double loss_envelope,
                       double loss_thermal_cost,
                       int nseg_secant,
                       bool use_sos2,
                       double loss_overflow_cost,
                       std::optional<double> loss_flow_abs_cost)
{
  const double V2 = voltage * voltage;
  // Honour the caller's ``loss_segments`` verbatim (no ``max(1, …)``
  // clamp).  ``nseg = 0`` is a legitimate "no PWL segments" input
  // that the dispatcher (``add_block``) routes to the lossless
  // ``none`` formulation for PWL-required modes; ``nseg = 1`` still
  // falls back to ``linear`` below (one segment is degenerate as a
  // quadratic approximation).
  const int nseg = loss_segments;
  // Effective PWL envelope: explicit `loss_envelope` (decoupled from
  // the flow cap) when positive, else the flow cap `fmax`.  Used both
  // for the per-line `loss_row_scale` recipe below (so the scale
  // matches the actually-stamped coefficients) and stored on the
  // config for `add_piecewise`/`add_direction` to spread the segments.
  const double envelope = (loss_envelope > 0.0) ? loss_envelope : fmax;

  // Validate PWL prerequisites; fall back gracefully.
  if (mode == LineLossesMode::piecewise || mode == LineLossesMode::bidirectional
      || mode == LineLossesMode::piecewise_direct
      || mode == LineLossesMode::tangent_signed_flow)
  {
    if (nseg <= 0) {
      // "No PWL segments" → no loss approximation at all.  The
      // dispatcher would also fall back to ``none``; setting it
      // here keeps the per-mode add_* implementations from ever
      // seeing ``nseg = 0``.
      mode = LineLossesMode::none;
    } else if (resistance <= 0.0 || V2 <= 0.0 || nseg < 2) {
      if (lossfactor > 0.0) {
        mode = LineLossesMode::linear;
      } else if (resistance > 0.0 && V2 > 0.0 && fmax > 0.0) {
        mode = LineLossesMode::linear;
        lossfactor = resistance * fmax / V2;
      } else {
        mode = LineLossesMode::none;
      }
    }
  }

  // For linear mode, auto-compute lossfactor from R/V if missing.
  // Linearization at rated flow: λ = R · f_max / V²  [2].
  if (mode == LineLossesMode::linear && lossfactor <= 0.0) {
    if (resistance > 0.0 && V2 > 0.0 && fmax > 0.0) {
      lossfactor = resistance * fmax / V2;
    } else {
      mode = LineLossesMode::none;
    }
  }

  // Per-line override.  Defaults to `uniform` when the field is unset
  // (current behaviour, no regression).
  //
  // Layout semantics:
  //   * ``uniform`` (default): equal-width secant chords.  Minimax for
  //     chord error on a convex quadratic (chord error scales as
  //     `width²/4`, minimized by equal widths).  ALWAYS overestimates
  //     loss; LP underdispatches lossy lines slightly.
  //   * ``equal_error``: documented alias for ``uniform`` — for a
  //     convex quadratic, equalising max chord error IS the uniform
  //     partition.  Kept as a named option so future schedulers can
  //     express the intent (e.g. weighted-by-flow-distribution
  //     adaptive partition) without a JSON-schema change once that
  //     variant lands.  See ``seg_geom`` for the rationale.
  //   * ``tangent``: K outer-approximation tangent inequalities on
  //     the existing flow + loss columns (no per-segment vars).
  //     UNDER-estimates loss; LP picks the binding tangent at its
  //     operating point and gets it exact there.  Structurally
  //     different LP — see ``add_tangents`` and the early-return in
  //     ``add_piecewise``.
  const auto requested = line.loss_pwl_layout_enum();

  // Per-line `loss_row_scale` override.
  //
  // A single global `loss_row_scale` (from
  // `ModelOptions.scale_loss_link` or auto-derived from the median
  // R/V² across all lines) is a compromise: it lifts the typical
  // line's seg coefficients to ~O(1) but lines whose R/V² is far
  // from the median end up with row coefs spread by many orders of
  // magnitude, driving κ up via the global min/max coefficient
  // ratio.
  //
  // For PWL modes, when all the per-line geometry is available
  // (R > 0, V² > 0, fmax > 0, nseg ≥ 2), pick a per-line scale so
  // the LARGEST per-segment loss coefficient lands at ~1.0 in the
  // LP matrix.  Concretely, the largest uniform-secant slope is
  //   max_k(loss_k) = (fmax/K)·(2K−1)·R/V²
  // so we use
  //   s_line = 1 / [ (fmax/K)·(2K−1)·R/V² ]
  //         = K·V² / [ fmax · R · (2K−1) ].
  //
  // The pre-scale `kLossCoeffTolerance` and post-scale
  // `kLossLpRowTolerance` checks in `add_segments` / `add_tangents`
  // continue to drop the tail-end seg/tangent stamps if the
  // per-line scale still leaves them below the LP-numerical-noise
  // floor.
  //
  // Falls back to the caller-supplied global `loss_row_scale` when
  // the per-line recipe isn't applicable (linear mode, no R/V, no
  // fmax, single-segment PWL).  This preserves prior behaviour for
  // the linear-loss path and for any line that can't supply enough
  // geometry to be self-scaled.
  double effective_scale = (loss_row_scale > 0.0) ? loss_row_scale : 1.0;
  const bool is_pwl = mode == LineLossesMode::piecewise
      || mode == LineLossesMode::bidirectional
      || mode == LineLossesMode::piecewise_direct;
  if (is_pwl && resistance > 0.0 && V2 > 0.0 && envelope > 0.0 && nseg >= 2) {
    // The PWL envelope is ``loss_envelope`` when decoupled (else the
    // flow cap ``fmax``) and is INDEPENDENT of EL: ``add_piecewise`` /
    // ``add_direction`` / ``add_piecewise_direct`` build the segments on
    // the same envelope whether or not the cap is enforced (EL=0
    // releases only the *bounds*, not the loss coefficients).  So the
    // per-line scale here matches the actual stamped coefs and a line
    // keeps the same loss approximation across EL transitions.
    const double max_slope = (envelope / static_cast<double>(nseg))
        * static_cast<double>((2 * nseg) - 1) * resistance / V2;
    if (max_slope > 0.0) {
      effective_scale = 1.0 / max_slope;
    }
  }

  // Sanitize the L-secant inputs: ``nseg_secant <= 0`` is treated as
  // ``1`` (single-secant chord, current production behaviour).
  // ``use_sos2 = true`` with ``nseg_secant <= 1`` would emit a vacuous
  // SOS2 declaration over a single column; we collapse to off here
  // rather than at the LP-build site so the per-line invariant is
  // visible in one place.
  const int nseg_secant_eff = std::max(1, nseg_secant);
  const bool use_sos2_eff = use_sos2 && nseg_secant_eff > 1;

  // The |f| proxy ``v`` (segment form, no SOS2) is NOT built by default:
  // only an explicitly set ``loss_flow_abs_cost`` (any value ≥ 0, the
  // cost on ``Σ v_l``) builds it.  Projected on ``(f, ℓ)`` the proxy never
  // cut anything (``v`` can always sit at its upper bounds, where the
  // chord equals ``ℓ``'s column bound ``c·F²``); only a positive cost made
  // the ``Σ v_l = |f|`` corner cost-preferred, at a toll of that cost per
  // MWh of |f|.  Without it, an L > 1 request without SOS2 gives the
  // single-piece LP (one signed flow, ``ℓ`` capped by ``c·F²``): say so
  // once.
  if (mode == LineLossesMode::tangent_signed_flow && nseg_secant_eff > 1
      && !use_sos2 && !loss_flow_abs_cost.has_value())
  {
    static WarnOnceFlag warned_l_no_proxy;
    warn_once(warned_l_no_proxy,
              "line_losses: tangent_signed_flow with "
              "loss_secant_segments={} without loss_use_sos2 and without "
              "loss_flow_abs_cost: no |f| proxy is built (default), the "
              "line keeps one signed flow and the loss is capped by its "
              "column bound c·F² (same LP as loss_secant_segments=1).",
              nseg_secant_eff);
  }

  // Overflow-sink exposure (see ``Line.loss_overflow_cost``).  A flow cap
  // above a decoupled envelope opens an overflow tier; without its price
  // the tier is a free energy sink of up to ``R·fmax²/V²`` MW whenever a
  // bus price goes negative.  ``linear`` has no loss column to price
  // (its sink is circulation ``λ·(fp + fn)`` up to ``2·tmax``), so it is
  // exposed whatever the guard; warn once in both situations.
  //
  // An UNLIMITED line (no tmax / capacity: ``fmax`` is 0 here, the
  // per-block cap ``DblMax``) with a decoupled envelope has an unbounded
  // overflow tier: flow past the envelope is priced the same way, by an
  // unbounded overflow column (see ``unlimited_overflow`` in the emitters).
  const bool unlimited_flow =
      !(fmax > 0.0) || !std::isfinite(fmax) || fmax >= LinearProblem::DblMax;
  const bool has_overflow_tier = loss_envelope > 0.0
      && (unlimited_flow || fmax > loss_envelope * (1.0 + 1e-9));
  // Formatted only for the two warnings below (make_config runs per
  // line and stage; the text is never needed without an overflow tier).
  const auto tmax_text = [&]
  {
    return unlimited_flow ? std::string {"unlimited"}
                          : std::format("{:.6g}", fmax);
  };
  if (has_overflow_tier && mode == LineLossesMode::linear) {
    static WarnOnceFlag warned_linear_overflow;
    warn_once(
        warned_linear_overflow,
        "line_losses: line '{}' uses 'linear' losses with tmax {} "
        "> loss_envelope {:.6g}.  Linear losses have no loss column, "
        "so neither loss_thermal_cost nor loss_overflow_cost applies: under "
        "negative bus prices the LP can circulate fp = fn up to tmax "
        "and burn lossfactor·(fp + fn) MW of fictitious loss.  Use "
        "tangent_signed_flow / bidirectional, or tmax ≤ loss_envelope.",
        line.name,
        tmax_text(),
        loss_envelope);
  }
  if (has_overflow_tier && loss_overflow_cost <= 0.0
      && mode != LineLossesMode::none && mode != LineLossesMode::linear)
  {
    static WarnOnceFlag warned_free_overflow;
    warn_once(warned_free_overflow,
              "line_losses: line '{}' has tmax {} > loss_envelope {:.6g} "
              "with loss_overflow_cost = 0: the overflow tier is a FREE "
              "energy sink of up to R·tmax²/V² MW under negative bus prices.",
              line.name,
              tmax_text(),
              loss_envelope);
  }

  return {
      .mode = mode,
      .allocation = allocation,
      .lossfactor = lossfactor,
      .resistance = resistance,
      .V2 = V2,
      .nseg = nseg,
      .loss_row_scale = effective_scale,
      .pwl_layout = requested,
      .loss_envelope = (loss_envelope > 0.0) ? loss_envelope : 0.0,
      .loss_thermal_cost = (loss_thermal_cost > 0.0) ? loss_thermal_cost : 0.0,
      .loss_flow_abs_cost = loss_flow_abs_cost.transform(
          [](double c) { return std::max(c, 0.0); }),
      .nseg_secant = nseg_secant_eff,
      .use_sos2 = use_sos2_eff,
      .loss_overflow_cost =
          (loss_overflow_cost > 0.0) ? loss_overflow_cost : 0.0,
  };
}

// ─── Shared helpers (C++26 style) ───────────────────────────────────

namespace
{

/// Apply linear loss allocation to bus-balance rows for a single direction.
/// `sending` is the bus where power originates; `receiving` is where it
/// arrives.  The loss factor `lf` is allocated per [2].
void apply_linear_allocation(SparseRow& sending,
                             SparseRow& receiving,
                             ColIndex col,
                             double lf,
                             LossAllocationMode allocation)
{
  switch (allocation) {
    case LossAllocationMode::sender:
      sending.set_coeff_back(col, -(1.0 + lf));
      receiving.set_coeff_back(col, +1.0);
      break;
    case LossAllocationMode::split:
      sending.set_coeff_back(col, -(1.0 + (lf / 2.0)));
      receiving.set_coeff_back(col, +(1.0 - (lf / 2.0)));
      break;
    case LossAllocationMode::receiver:
    default:
      sending.set_coeff_back(col, -1.0);
      receiving.set_coeff_back(col, +(1.0 - lf));
      break;
  }
}

/// Apply loss-variable allocation to bus-balance rows.
/// Used by piecewise (on shared loss) and bidirectional (per-direction loss).
void apply_loss_allocation(SparseRow& sending,
                           SparseRow& receiving,
                           ColIndex loss_col,
                           LossAllocationMode allocation)
{
  switch (allocation) {
    case LossAllocationMode::sender:
      sending.set_coeff_back(loss_col, -1.0);
      break;
    case LossAllocationMode::split:
      sending.set_coeff_back(loss_col, -0.5);
      receiving.set_coeff_back(loss_col, -0.5);
      break;
    case LossAllocationMode::receiver:
    default:
      receiving.set_coeff_back(loss_col, -1.0);
      break;
  }
}

/// Add a capacity constraint: capacity_col − flow_col ≥ 0.
auto add_capacity_row(LinearProblem& lp,
                      const ScenarioLP& scenario,
                      const StageLP& stage,
                      const BlockLP& block,
                      std::string_view label,
                      Uid uid,
                      ColIndex capacity_col,
                      ColIndex flow_col) -> RowIndex
{
  auto row =
      SparseRow {
          .class_name = Line::class_name.full_name(),
          .constraint_name = label,
          .variable_uid = uid,
          .context =
              make_block_context(scenario.uid(), stage.uid(), block.uid()),
      }
          .greater_equal(0);
  row[capacity_col] = 1;
  row[flow_col] = -1;
  return lp.add_row(std::move(row));
}

/// Tolerance below which a segment's loss coefficient is treated as
/// numerically negligible and the segment is skipped from the
/// lossrow.  Mirrors the
/// `PlanningOptionsLP::default_dc_line_reactance_threshold` pattern (1e-6 p.u.)
/// used by `validate_line_reactance` — when the LP coefficient is this small,
/// it adds no measurable physical effect and just pollutes the matrix
/// coefficient-range statistics.
///
/// The minimum representative segment-1 loss coefficient on
/// realistic transmission inputs is several orders of magnitude
/// above this threshold (a 500 kV line with R=0.1 Ω and tmax≈1000 MW
/// gives `loss_k_1 = (tmax/nseg)·R/V² ≈ 1.3e-6 · k_factor` — well
/// above 1e-6 for any non-degenerate input).  Lines that fall below
/// it are virtually-lossless transformers / busbar segments / data
/// errors where the loss model contributes nothing.
constexpr double kLossCoeffTolerance = 1e-6;

/// Post-scale (LP-coefficient) noise floor: drop the seg/tangent stamp
/// when its stamped coefficient — `loss_k * loss_row_scale` (segments)
/// or `2·k_loss·t_k * loss_row_scale` (tangents) — would land below
/// this threshold in the assembled LP matrix.
///
/// Rationale: a coefficient below this magnitude in the constraint
/// matrix sits in LP solver presolve noise and adds nothing the dual
/// can distinguish, but it does bloat the matrix coefficient range
/// (min/max ratio drives κ).  Raised from 1e-6 to 5e-5 after the CEN
/// PCP LPs (2024–2025) showed the smallest matrix entries were
/// tangent slopes of ~3.5e-5 on short, nearly lossless lines; with
/// the largest loss-row entries ~1.3 that alone set a 3.6e4 range.
///
/// The pre-scale `kLossCoeffTolerance` check already catches the
/// truly-zero physical case; this is a separate LP-numerical-noise
/// floor that fires AFTER `loss_row_scale` is applied (so it scales
/// with the chosen row scaling and doesn't require retuning per
/// case).
constexpr double kLossLpRowTolerance = 5e-5;

/// Maximum ratio between consecutive OVERFLOW breakpoints past a
/// decoupled ``loss_envelope`` (see ``overflow_breakpoints``).  For a
/// convex quadratic ``c·f²`` the tangent lower envelope between two
/// tangent points ``a < b`` is worst at ``(a+b)/2`` with relative error
/// ``((b−a)/(b+a))²``, and the secant upper envelope on ``[a, b]`` has
/// the same worst relative error.  A ratio of 1.4 bounds both at
/// ``(0.4/2.4)² ≈ 2.8 %`` of the true loss at every flow past the
/// envelope.
constexpr double kOverflowBreakpointRatio = 1.4;

/// Cap on the number of overflow breakpoints per (line, block).  Only
/// reached for ``fmax / envelope > 1.4^16 ≈ 218`` (the ratio then widens
/// uniformly in log space; still a valid outer approximation).
constexpr int kMaxOverflowBreakpoints = 16;

/// Overflow breakpoints past a DECOUPLED loss envelope.
///
/// ``Line.loss_envelope`` concentrates the K loss-PWL segments over the
/// realistic loading range ``[0, envelope]`` while the flow cap stays at
/// ``fmax`` (e.g. PLEXOS ``Enforce Limits = 0`` lines emitted with
/// ``tmax = 10 × rating`` and ``loss_envelope = rating``).  The envelope
/// must NOT cap the flow, and losses past it must stay QUADRATIC (PLEXOS
/// keeps ``R·f²/V²`` above the rating — a linear extrapolation on the
/// last segment's slope under-states the loss by ~2× at 3× rating).
///
/// Returns the geometric ladder ``b_1 < … < b_M = fmax`` with
/// ``b_j = envelope · (fmax/envelope)^(j/M)`` and
/// ``M = ⌈log(fmax/envelope) / log(kOverflowBreakpointRatio)⌉`` (capped
/// at ``kMaxOverflowBreakpoints``), so every ratio ``b_j / b_{j−1}`` is
/// ≤ ``kOverflowBreakpointRatio`` (``b_0 = envelope``).  The loss
/// emitters use it for extra tangent points (lower envelope) and extra
/// secant segments / λ breakpoints (upper envelope) over
/// ``[envelope, fmax]``.  Empty when ``fmax ≤ envelope`` (no headroom:
/// the LP is then byte-identical to the non-decoupled formulation) or
/// when either bound is non-finite.
/// True when the flow cap @p cap is unlimited (no tmax / capacity: the
/// per-block cap is ``DblMax``, or non-finite).
[[nodiscard]] bool unlimited_cap(double cap) noexcept
{
  return !std::isfinite(cap) || cap >= LinearProblem::DblMax;
}

/// Unbounded overflow tier of a DECOUPLED envelope on an UNLIMITED line.
///
/// ``overflow_breakpoints`` needs a finite flow cap to end its geometric
/// ladder on; with no cap at all (``tmax`` / capacity unset) it is empty
/// and, before this tier existed, the flow past the envelope was carried
/// by an unbounded inner segment / an unbounded loss column priced only
/// at ``loss_thermal_cost``: a fictitious-loss sink under bus prices below
/// ``−loss_thermal_cost``.  Every PWL / tangent emitter now adds ONE
/// unbounded overflow column past the envelope, priced at
/// ``loss_overflow_cost`` per MWh of loss it carries (the same price as
/// the finite ladder).  True only for a decoupled envelope, an enforced
/// cap and an unlimited flow cap — finite-cap LPs are unchanged.
[[nodiscard]] bool unlimited_overflow(const LossConfig& config,
                                      bool enforce_capacity,
                                      double cap) noexcept
{
  return config.loss_envelope > 0.0 && enforce_capacity
      && (config.placeholder_cap || unlimited_cap(cap));
}

[[nodiscard]] std::vector<double> overflow_breakpoints(double envelope,
                                                       double fmax)
{
  std::vector<double> out;
  if (!(envelope > 0.0) || !(fmax > envelope * (1.0 + 1e-9))
      || fmax >= LinearProblem::DblMax || !std::isfinite(fmax))
  {
    return out;
  }
  const double log_ratio = std::log(fmax / envelope);
  const int m = std::clamp(
      static_cast<int>(
          std::ceil((log_ratio / std::log(kOverflowBreakpointRatio)) - 1e-9)),
      1,
      kMaxOverflowBreakpoints);
  out.reserve(static_cast<std::size_t>(m));
  for (int j = 1; j < m; ++j) {
    out.push_back(envelope
                  * std::exp(log_ratio * static_cast<double>(j)
                             / static_cast<double>(m)));
  }
  out.push_back(fmax);  // exact last breakpoint
  return out;
}

/// Analytic loss cap at the rated flow ``f`` of one direction: the
/// LARGER of the true quadratic ``k·f²`` and the model's own secant PWL
/// (``nseg`` equal chords on ``[0, envelope]``, ordered fill) evaluated
/// at ``f``.
///
/// Every loss model in this file is a convex, non-decreasing function of
/// ``|f|`` whose upper side is either the quadratic itself (tangent
/// families: tangents lie BELOW ``k·f²``) or the secant PWL (secant
/// families: chords lie ABOVE it, exact at the breakpoints; the
/// geometric overflow ladder past a decoupled envelope ends exactly at
/// the flow cap, so the secant there is ``k·f²``).  Capping the loss
/// column at this value therefore never cuts a point the model reaches
/// with ``|f| ≤ f`` and ordered (physical) segment fill, but it does cut
/// fictitious loss — out-of-order segment fill or an inflated loss
/// variable — beyond the loss the line can physically carry at its
/// limit.  When the envelope is ≥ ``f`` this is tighter than the
/// previous ``k·envelope²`` bound.
/// Ordered-fill upper bound of a PWL segment column starting at
/// breakpoint ``lo``: ``min(uppb, max(0, flow_cap − lo))``.  ``flow_cap``
/// = ``DblMax`` (no enforced cap, or ``loss_segment_bound = false``)
/// returns ``uppb`` unchanged.
[[nodiscard]] double ordered_fill_cap(double uppb,
                                      double lo,
                                      double flow_cap) noexcept
{
  if (!(flow_cap < LinearProblem::DblMax) || !std::isfinite(flow_cap)) {
    return uppb;
  }
  return std::min(uppb, std::max(0.0, flow_cap - lo));
}

[[nodiscard]] double rated_loss_cap(double k_loss,
                                    double envelope,
                                    int nseg,
                                    double f) noexcept
{
  if (!(k_loss > 0.0) || !(f > 0.0) || !std::isfinite(f)
      || f >= LinearProblem::DblMax)
  {
    return LinearProblem::DblMax;
  }
  const double quad = k_loss * f * f;
  if (!(envelope > f) || nseg <= 0) {
    return quad;  // f is a breakpoint of the (overflow) secant ladder
  }
  const double w = envelope / static_cast<double>(nseg);
  const double m = std::floor(f / w);
  const double b = m * w;
  const double secant = k_loss * ((b * b) + (((2.0 * m) + 1.0) * w * (f - b)));
  return std::max(quad, secant);
}

/// Objective cost of ONE unit of an overflow-tier column that adds
/// ``marginal_loss`` MW of loss per unit (``c·(b_{j−1}+b_j)`` for an |f|
/// ladder column or overflow secant segment, ``c·(b²−env²)`` for an SOS2
/// λ weight, ``1`` for the split overflow loss column of the ``tangent``
/// layout): ``loss_overflow_cost · marginal_loss``, block-duration
/// weighted like any energy cost.  Zero when the guard is disabled.
///
/// Why: a pure-LP loss hull that reaches ``±fmax`` on the quadratic
/// contains ``(f, c·fmax²)`` for every ``|f| ≤ fmax`` (midpoint of the two
/// extreme points), so no chord can stop the overflow tier from burning
/// energy under a negative bus price.  Pricing the tier at
/// ``loss_overflow_cost`` per MWh of loss it carries makes every burned
/// MWh cost that much — and, by the same midpoint argument, it is the
/// least a genuine overload must pay for such a guard to hold.
[[nodiscard]] double overflow_unit_cost(const LossConfig& config,
                                        const ScenarioLP& scenario,
                                        const StageLP& stage,
                                        const BlockLP& block,
                                        double marginal_loss)
{
  if (config.loss_overflow_cost <= 0.0 || marginal_loss <= 0.0) {
    return 0.0;
  }
  return CostHelper::block_ecost(
      scenario, stage, block, config.loss_overflow_cost * marginal_loss);
}

/// Add piecewise-linear segment variables to linking and loss rows.
///
/// Segment k (1-based) has:
///   width      = seg_width
///   loss_coeff = seg_width · R · (2k−1) / V²   [1]
///
/// This approximates P_loss = R · f² / V² via a piecewise affine function.
///
/// `loss_row_scale` multiplies the segment coefficients in `lossrow`
/// only (the link row is untouched, so the bus-balance stamp on each
/// seg variable is unaffected).  Caller must apply the same scale to
/// `lossrow[loss_col]` so `s · loss − Σ s · loss_k · seg_k = 0` stays
/// consistent.
///
/// Per-segment dropout: when `|loss_k| < kLossCoeffTolerance` the
/// segment column is still created and stamped into the link row
/// (preserving the line's full piecewise capacity) but is NOT
/// stamped into the loss row.  Folding a `~1e-7`-scale coefficient
/// into the LP matrix would just pollute the row coefficient-range
/// statistics without contributing measurable physical loss.  See
/// the `kLossCoeffTolerance` block above for the rationale and the
/// matching `validate_line_reactance` clamp pattern in
/// `planning_lp.cpp`.
/// Compute (width_k, slope_k) for segment k under a given layout.
///
/// `envelope` is the upper bound of the PWL (typically `tmax` for EL≥1
/// or `2·tmax` for EL=0).  `K` is the segment count; `k` is 1-based.
///
/// All layouts approximate the convex `ℓ(f) = (R/V²)·f²` on `[0, B]`.
/// The returned width feeds the seg col's upper bound; the returned
/// slope (× R/V²) feeds the loss-row coefficient.
///
/// `uniform` (default; current behavior):
///   width_k = B/K           (equal widths)
///   slope_k = B·(2k−1)/K    (chord slope on segment [(k−1)B/K, kB/K])
///   chord error peaks at the outer segment: ≤ (B/K)²/4.
///
/// `equal_error` (sqrt-spaced minimax):
///   b_k     = √(k/K)·B
///   width_k = B·(√(k/K) − √((k−1)/K))
///   slope_k = b_k + b_{k−1} = B·(√(k/K) + √((k−1)/K))
///   max chord error is the same across all segments — falls as 1/K
///   instead of peaking on the outer segment.  Same K, same LP row
///   count, ~√K × better worst-case error.
///
/// `tangent` falls back to `uniform` here with a one-time warning at
/// the caller; the alternate LP structure (1 col + K tangent rows
/// instead of K cols + 1 row) is not yet wired.
// SegGeom now lives in line_losses.hpp so unit tests can reach it
// via the exposed ``loss_segment_geometry`` thin wrapper (defined
// below the anonymous namespace block).

/// De-bias offset for the ``midpoint`` layout.
///
/// The ``uniform`` secant chords lie ABOVE the convex quadratic
/// ``ℓ(f)=(R/V²)·f²`` (overstate loss by up to ``(w/2)²·R/V²`` at the
/// segment midpoints, zero at the breakpoints — a strictly positive,
/// systematic overstatement).  The ``midpoint`` layout keeps the SAME
/// chord slopes ``w·(2k−1)`` but shifts the whole PWL DOWN by the flat
/// constant ``(w/2)²·R/V²`` so each chord becomes the TANGENT to the
/// curve at its segment midpoint ``m_k=(2k−1)w/2``.
///
/// Crucially this offset is a SINGLE flat constant (it does NOT
/// accumulate per segment): adjacent midpoint tangents
/// ``ℓ(m_k)+ℓ'(m_k)(f−m_k)`` intersect EXACTLY at the breakpoints
/// ``b_k=kw``, so the max-of-tangents reconstruction is a continuous PWL
/// whose value at any flow ``f>0`` is ``secant(f) − (w/2)²·R/V²``.  The
/// loss row is therefore built as the inequality
///   ``s·loss − Σ s·loss_k·seg_k ≥ −s·(w/2)²·R/V²``
/// (vs the ``uniform`` equality with RHS 0).  Since ``loss`` is
/// minimised on the bus balance the inequality binds whenever the RHS is
/// positive and otherwise leaves ``loss`` at its ``0`` lower bound —
/// matching the curve clamped at 0 near ``f=0``.  Result: an UNBIASED
/// estimator (exact at midpoints, ≤ that constant UNDER at breakpoints)
/// instead of the all-positive secant overstatement.
[[nodiscard]] inline double midpoint_debias_offset(double envelope,
                                                   int nseg,
                                                   double resistance,
                                                   double V2) noexcept
{
  const double w = envelope / static_cast<double>(nseg);
  const double half_w = w / 2.0;
  return half_w * half_w * resistance / V2;
}

[[nodiscard]] inline SegGeom seg_geom(double envelope,
                                      int nseg,
                                      int k,
                                      LinePwlLayout layout) noexcept
{
  // For a convex quadratic ℓ(f) = (R/V²)·f², the chord-error on a
  // segment of width `w` is `w²/4` (max at midpoint).  Minimizing the
  // maximum error across K segments on a fixed envelope therefore
  // calls for **equal segment widths** = uniform partition — the
  // mathematically optimal static PWL.  Any other layout (including
  // the √-spaced "equal contribution" variant earlier explored under
  // the equal_error name) increases max chord error somewhere along
  // the curve, with measurable LP-feasibility consequences when low-
  // flow segments get steep slopes (verified: nseg=6 √-spaced
  // produced 213 GWh unserved on CEN PCP weekly).
  //
  // ``equal_error`` here is therefore a documented alias for
  // ``uniform`` — same geometry, same numerics — preserved as a
  // named option so future schedulers can express the intent without
  // a code change if a meaningful equal-error variant lands (e.g.
  // weighted by an empirical flow-distribution measure).
  //
  // ``tangent`` does NOT call seg_geom() at all — it builds a
  // structurally different LP (K outer-approximation rows on the
  // existing flow + loss columns; no per-segment variables).  See
  // add_piecewise_tangent().
  const double w = envelope / static_cast<double>(nseg);
  const double slope = w * static_cast<double>((2 * k) - 1);
  (void)layout;  // Reserved for future per-layout geometry overrides.
  (void)k;  // Used above; kept for symmetry once more modes are added.
  return {.width = w, .slope = slope};
}

/// Stamp the K outer-approximation tangent rows for the convex
/// quadratic loss ℓ(f) = k_loss · f² on `[0, envelope]`.  Adds K rows
/// of the form
///
///     s · loss − 2 · s · k_loss · t_k · f ≥ −s · k_loss · t_k²
///
/// (`s = loss_row_scale`), where `t_k = (2k−1)·envelope/(2K)` are the
/// midpoints of K uniform partitions.  Each tangent touches the curve
/// at `f = t_k` and lies BELOW the curve everywhere else (outer
/// approximation of a convex function).  The LP minimises `loss`, so
/// it drives `loss` down to `max_k(tangent_k(f))` at the chosen
/// operating point — exact at one tangent point, otherwise within
/// `(envelope/(2K))²·k_loss` of the true curve at the partition
/// boundaries.
///
/// LP-structure contrast with the secant-PWL path (`add_segments`):
///   * `add_segments`: K seg cols + 1 link row + 1 loss row.
///   * `add_tangents`: 0 seg cols + K tangent rows on existing flow
///     and loss cols.  Slightly fewer variables, similar row count
///     for moderate K, gives an **underestimate** of losses (LP picks
///     marginally too much flow on lossy lines) vs the secant
///     **overestimate**.  Reference: Zhao, Tanneau & Van Hentenryck,
///     *Line Loss Outer Approximation*, arXiv:2112.10975.
///
/// Reuses the existing `loss_col` already stamped by the caller into
/// the receiver-bus row (so loss is consumed on the bus balance as
/// in the secant path).  No `linkrow`/`lossrow` equalities — the K
/// tangent inequalities subsume both.
void add_tangents(LinearProblem& lp,
                  const ScenarioLP& scenario,
                  const StageLP& stage,
                  const BlockLP& block,
                  Uid uid,
                  double envelope,
                  double resistance,
                  double V2,
                  int nseg,
                  ColIndex loss_col,
                  std::optional<ColIndex> fp_col,
                  std::optional<ColIndex> fn_col,
                  double loss_row_scale,
                  std::span<const double> overflow_points = {},
                  bool envelope_tangent = false)
{
  const double k_loss = quadratic_loss_coeff(resistance, V2);
  if (k_loss < kLossCoeffTolerance / std::max(envelope, 1.0)) {
    // Same dropout policy as add_segments: a tangent stamp at this
    // scale just pollutes coefficient statistics without contributing
    // measurable physical loss.  No rows added; loss col stays at its
    // [0, ∞) default and the bus balance simply sees loss = 0 (the
    // LP's natural optimum for an unconstrained minimised variable).
    return;
  }
  // Tangent points on |f|: the K inner points ``t_k`` (k = 1..K) and,
  // for a DECOUPLED envelope with headroom (``overflow_points`` non-
  // empty, see ``overflow_breakpoints``), the envelope itself plus the
  // geometric overflow ladder up to the flow cap — tangent index
  // ``K + 1 + j``.  The extra rows keep ``ℓ`` on the quadratic past the
  // envelope (within ≈ 2.8 %) instead of extrapolating the last inner
  // tangent linearly.  ``envelope_tangent`` (unlimited line, no
  // ladder) adds the envelope tangent alone, so the loss reaches
  // ``c·env²`` exactly at the envelope and the overflow column above it.
  int n_extra = envelope_tangent ? 1 : 0;
  if (!overflow_points.empty()) {
    n_extra = static_cast<int>(overflow_points.size()) + 1;
  }
  for (const auto k : iota_range(1, nseg + n_extra + 1)) {
    double t_k = 0.0;
    if (k <= nseg) {
      t_k = envelope * static_cast<double>((2 * k) - 1)
          / (2.0 * static_cast<double>(nseg));
    } else if (k == nseg + 1) {
      t_k = envelope;
    } else {
      t_k = overflow_points[static_cast<std::size_t>(k - nseg - 2)];
    }
    // Per-tangent dropout, analogous to ``add_segments``'s per-segment
    // ``|loss_k| < kLossCoeffTolerance`` skip (see ``add_segments``
    // docstring + the ``kLossCoeffTolerance`` comment).  The slope of
    // tangent ``k`` on |f| is ``2 · k_loss · t_k`` (pre-scaling); when
    // it falls below the tolerance the row degenerates to
    // ``loss ≥ −k_loss · t_k² ≈ 0`` (always satisfied by ``loss ≥ 0``).
    // Stamping it would just pollute the coefficient-range statistics
    // and risk presolve numerical artifacts (suspected root cause of
    // the K=4 tangent MIP infeasibility on the CEN PCP bundle, where
    // a sub-set of lines had ``2 · k_loss · t_1`` near the tolerance).
    const double slope_coef = 2.0 * k_loss * t_k;
    const double scaled_slope = slope_coef * loss_row_scale;
    if (std::abs(slope_coef) < kLossCoeffTolerance
        || std::abs(scaled_slope) < kLossLpRowTolerance)
    {
      // Two-floor dropout matching `add_segments`: pre-scale
      // physical-noise floor + post-scale LP-coefficient noise floor.
      // See `kLossLpRowTolerance` comment for the rationale.
      continue;
    }
    auto trow =
        SparseRow {
            .class_name = Line::class_name.full_name(),
            .constraint_name = loss_link_constraint_name,
            .variable_uid = uid,
            .context =
                make_block_context(scenario.uid(), stage.uid(), block.uid(), k),
        }
            .greater_equal(-k_loss * t_k * t_k * loss_row_scale);
    trow.reserve(3);
    trow[loss_col] = +loss_row_scale;
    const double coef = -slope_coef * loss_row_scale;
    if (fp_col) {
      trow[*fp_col] = coef;
    }
    if (fn_col) {
      trow[*fn_col] = coef;
    }
    [[maybe_unused]] const auto idx = lp.add_row(std::move(trow));
  }
}

void add_segments(LinearProblem& lp,
                  const ScenarioLP& scenario,
                  const StageLP& stage,
                  const BlockLP& block,
                  std::string_view seg_label,
                  Uid uid,
                  double envelope,
                  double resistance,
                  double V2,
                  int nseg,
                  SparseRow& linkrow,
                  SparseRow& lossrow,
                  double loss_row_scale,
                  double seg_uppb,
                  LinePwlLayout layout = LinePwlLayout::uniform,
                  double flow_cap = LinearProblem::DblMax)
{
  // Left breakpoint ``b_{k−1}`` of the current segment (ordered fill).
  double seg_lo = 0.0;
  for (const auto k : iota_range(1, nseg + 1)) {
    const auto geom = seg_geom(envelope, nseg, k, layout);
    // loss_k matches the legacy uniform formula
    //   loss_k = seg_width · R · (2k−1) / V²
    // and generalises to `equal_error` via the chord slope formula
    // `loss_k = R/V² × (b_k + b_{k−1})`, where the previous code's
    // (2k−1) is the special case for uniform breakpoints `b_k = kB/K`.
    const double loss_k = geom.slope * resistance / V2;

    // Per-segment column upper bound.  Two regimes:
    //
    // (a) Bounded caller (``seg_uppb < DblMax`` — EL≥1 + no envelope
    //     decoupling): each segment is naturally capped at its own
    //     physical width ``geom.width``.  For ``uniform`` /
    //     ``midpoint`` all widths equal ``seg_width``, so ``min`` is a
    //     no-op; for ``equal_error`` widths differ, so cap at
    //     ``geom.width`` (tighter than ``seg_uppb`` for non-uniform).
    //
    // (b) Unbounded caller (``seg_uppb == DblMax`` — EL=0 OR
    //     ``decoupled_envelope = true`` WITHOUT headroom past the
    //     envelope; with headroom ``add_direction`` caps every inner
    //     segment and appends the quadratic overflow segments instead):
    //     ONLY the last segment (``k == nseg``) keeps ``DblMax`` so it
    //     can absorb any flow past ``envelope`` at its steep slope.
    //     Segments 1..K−1 are STILL capped at ``geom.width`` to
    //     prevent the LP from stuffing low-slope segments (seg_1
    //     stuffing).  Without this cap the LP under-charges losses by
    //     3× on CEN PCP decoupled-envelope lines: it packs all flow
    //     into seg_1 (lowest slope) and pays near-zero loss instead of
    //     the convex-quadratic value.  Verified empirically:
    //     ``loss_sol`` per-cell ratio LP/analytic went from 0.087 on
    //     NvaPAzucar500→Polpaico500_I (f=1407, env=1000, K=8) up to
    //     the expected midpoint+debias value after capping.
    const bool overflow_segment = (k == nseg) && (seg_uppb >= DblMax);
    double col_uppb = DblMax;
    if (!overflow_segment) {
      // Default: cap at the segment's own width.  For ``uniform`` /
      // ``midpoint`` widths equal ``seg_width`` everywhere; for
      // ``equal_error`` widths differ across segments.
      col_uppb = std::min(seg_uppb, geom.width);
    }
    // Ordered-fill cap (``loss_segment_bound``): with ``|f| ≤ flow_cap``
    // the physical fill puts at most ``flow_cap − b_{k−1}`` on segment
    // k.  A valid tightening cut — it only bites when the segments cover
    // more than the cap (envelope above tmax, or ``fp + fn``
    // circulation) and then limits the non-physical loss the LP can book
    // on the steep segments to the ordered secant at the cap.
    col_uppb = ordered_fill_cap(col_uppb, seg_lo, flow_cap);
    seg_lo += geom.width;

    const auto seg_col = lp.add_col({
        .lowb = 0,
        // ``seg_uppb`` is normally ``seg_width`` (binding the
        // segment to its share of the total rating), but the caller
        // can pass ``DblMax`` when ``Line.enforce_level = 0`` to
        // let the LP discard the per-segment cap while keeping
        // ``loss_k`` (computed from the segment slope · R/V²)
        // numerically sensible.  Passing DblMax for both would
        // explode the loss-tracking row coefficients to ~1e+306
        // and break solver presolve.
        .uppb = col_uppb,
        .class_name = Line::class_name.full_name(),
        .variable_name = seg_label,
        .variable_uid = uid,
        .context =
            make_block_context(scenario.uid(), stage.uid(), block.uid(), k),
    });

    linkrow.set_coeff_back(seg_col, -1.0);
    const double scaled_loss = loss_k * loss_row_scale;
    if (std::abs(loss_k) < kLossCoeffTolerance
        || std::abs(scaled_loss) < kLossLpRowTolerance)
    {
      // Skip the lossrow stamp — segment still participates in the
      // link row above (capacity preserved) but contributes zero
      // loss approximation.  Two independent floors:
      //   * pre-scale `kLossCoeffTolerance` (1e-6) — physical-noise
      //     floor: R/V² × seg_width below this is a virtually-
      //     lossless line (transformer / busbar / data outlier).
      //   * post-scale `kLossLpRowTolerance` (5e-5) — LP-coefficient
      //     noise floor: `loss_k × loss_row_scale` below this would
      //     add a sub-millis. matrix entry that the solver presolve
      //     drops anyway and that bloats κ via min/max coef spread.
      // No log here: the validation-time `validate_line_reactance`
      // warn covers the data-entry outlier case at the line level.
      continue;
    }
    lossrow.set_coeff_back(seg_col, -scaled_loss);
  }
}

/// Column / row label of the split overflow loss of the ``tangent``
/// layout (``add_piecewise_shared``).
inline constexpr std::string_view loss_overflow_name = "loss_overflow";

/// Column label of the unbounded |f| overflow of the λ-form
/// ``tangent_signed_flow`` on an unlimited line (one per live direction).
inline constexpr std::string_view flow_overflow_name = "flow_overflow";

/// Labels for one direction of the bidirectional model.
struct DirLabels
{
  std::string_view flow;
  std::string_view seg;
  std::string_view loss;
  std::string_view link;
  std::string_view loss_link;
  std::string_view cap;
};

inline constexpr DirLabels positive_labels {
    .flow = LineLP::FlowpName,
    .seg = "flowp_seg",
    .loss = LineLP::LosspName,
    .link = "flowp_link",
    .loss_link = "lossp_link",
    .cap = LineLP::CapacitypName,
};

inline constexpr DirLabels negative_labels {
    .flow = LineLP::FlownName,
    .seg = "flown_seg",
    .loss = LineLP::LossnName,
    .link = "flown_link",
    .loss_link = "lossn_link",
    .cap = LineLP::CapacitynName,
};

// ─── Per-mode implementations ───────────────────────────────────────

/// `tcost · |f|` of a line with ONE signed flow column.  The plain column
/// cost `tcost · f` would PAY for the reverse flow (f < 0).
void add_line_flow_cost(LinearProblem& lp,
                        ColIndex flow,
                        double block_tcost,
                        const ScenarioLP& scenario,
                        const StageLP& stage,
                        const BlockLP& block,
                        Uid uid)
{
  if (block_tcost <= 0.0) {
    // The envelope of a negative cost would grow for free.
    if (block_tcost < 0.0
        && first_time_key(std::format("line:negative_tcost:{}", uid)))
    {
      SPDLOG_WARN(
          "Line uid={}: negative tcost ignored on a signed flow (it would "
          "pay for the flow in one direction or both)",
          uid);
    }
    return;
  }
  auto& col = lp.col_at(flow);
  if (col.lowb >= 0.0) {
    col.cost = block_tcost;
    return;
  }
  if (col.uppb <= 0.0) {
    col.cost = -block_tcost;
    return;
  }
  add_signed_flow_cost(lp,
                       flow,
                       block_tcost,
                       block_tcost,
                       {
                           .class_name = Line::class_name.full_name(),
                           .uid = uid,
                           .context = make_block_context(
                               scenario.uid(), stage.uid(), block.uid()),
                       });
}

/// No losses: single bidirectional flow variable.
/// Flow balance: P_send = P_recv (no dissipation).
BlockResult add_none(const ScenarioLP& scenario,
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
                     bool enforce_capacity)
{
  // ``enforce_capacity = false`` (PLEXOS ``Enforce Limits = 0``):
  // do NOT enforce any cap on the bidirectional flow — release the
  // bounds to ``±DblMax``.  ``add_none`` has no loss model, so the
  // ``2 × original`` segment-discretization rule does not apply here.
  const double lowb =
      enforce_capacity ? -block_tmax_ba : -LinearProblem::DblMax;
  const double uppb = enforce_capacity ? block_tmax_ab : LinearProblem::DblMax;
  const auto fpc = lp.add_col({
      .lowb = lowb,
      .uppb = uppb,
      .class_name = Line::class_name.full_name(),
      .variable_name = LineLP::FlowpName,
      .variable_uid = uid,
      .context = make_block_context(scenario.uid(), stage.uid(), block.uid()),
  });
  add_line_flow_cost(lp, fpc, block_tcost, scenario, stage, block, uid);
  brow_a[fpc] = -1.0;
  brow_b[fpc] = +1.0;

  // Expandable lossless line: the installed capacity caps the signed
  // flow in both directions (``capainst − f ≥ 0``, ``capainst + f ≥ 0``),
  // as every lossy mode does.  Without these rows an expandable line
  // with no loss model was limited only by ``tmax`` and its expansion
  // never bound (nothing was ever built).
  std::optional<RowIndex> capp_row;
  std::optional<RowIndex> capn_row;
  if (capacity_col && enforce_capacity) {
    capp_row = add_capacity_row(lp,
                                scenario,
                                stage,
                                block,
                                LineLP::CapacitypName,
                                uid,
                                *capacity_col,
                                fpc);
    auto neg_cap_row =
        SparseRow {
            .class_name = Line::class_name.full_name(),
            .constraint_name = LineLP::CapacitynName,
            .variable_uid = uid,
            .context =
                make_block_context(scenario.uid(), stage.uid(), block.uid()),
        }
            .greater_equal(0);
    neg_cap_row[*capacity_col] = 1;
    neg_cap_row[fpc] = +1;
    capn_row = lp.add_row(std::move(neg_cap_row));
  }

  return {
      .fp_col = fpc,
      .fn_col = {},
      .fp_loss = {},
      .fn_loss = {},
      .lossp_col = {},
      .lossn_col = {},
      .capp_row = capp_row,
      .capn_row = capn_row,
      .seg_p_cols = {},
      .seg_n_cols = {},
      .seg_p_loss = {},
      .seg_n_loss = {},
      .flow_col = {},
      .f_abs_col = {},
      .thermalp_row = {},
      .thermaln_row = {},
  };
}

/// Linear loss factor: P_loss = λ · |f|.
/// Ref: Wood & Wollenberg [2], Ch. 13.
BlockResult add_linear(const LossConfig& config,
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
                       bool enforce_capacity)
{
  BlockResult result;
  // ``enforce_capacity = false`` (PLEXOS ``Enforce Limits = 0``):
  // do NOT enforce any cap on the directional flows — release the
  // upper bounds to ``DblMax``.  ``add_linear`` uses a per-line
  // ``λ`` (not segment widths), so the ``2 × original`` PWL
  // discretization rule does not apply here.
  const double flow_uppb_ab =
      enforce_capacity ? block_tmax_ab : LinearProblem::DblMax;
  const double flow_uppb_ba =
      enforce_capacity ? block_tmax_ba : LinearProblem::DblMax;

  // A→B direction: bus_a sends, bus_b receives.
  if (block_tmax_ab > 0.0) {
    const auto fpc = lp.add_col({
        .lowb = 0.0,
        .uppb = flow_uppb_ab,
        .cost = block_tcost,
        .class_name = Line::class_name.full_name(),
        .variable_name = LineLP::FlowpName,
        .variable_uid = uid,
        .context = make_block_context(scenario.uid(), stage.uid(), block.uid()),
    });
    result.fp_col = fpc;
    // Capture the linear loss factor stamped on this column so
    // `LineLP::add_to_output` can reconstruct the per-cell loss
    // `fp_loss · primal(fp_col)` (linear mode has no loss/seg column).
    result.fp_loss = config.lossfactor;
    apply_linear_allocation(
        brow_a, brow_b, fpc, config.lossfactor, config.allocation);

    if (capacity_col) {
      result.capp_row = add_capacity_row(lp,
                                         scenario,
                                         stage,
                                         block,
                                         LineLP::CapacitypName,
                                         uid,
                                         *capacity_col,
                                         fpc);
    }
  }

  // B→A direction: bus_b sends, bus_a receives.
  if (block_tmax_ba > 0.0) {
    const auto fnc = lp.add_col({
        .lowb = 0.0,
        .uppb = flow_uppb_ba,
        .cost = block_tcost,
        .class_name = Line::class_name.full_name(),
        .variable_name = LineLP::FlownName,
        .variable_uid = uid,
        .context = make_block_context(scenario.uid(), stage.uid(), block.uid()),
    });
    result.fn_col = fnc;
    result.fn_loss = config.lossfactor;
    apply_linear_allocation(
        brow_b, brow_a, fnc, config.lossfactor, config.allocation);

    if (capacity_col) {
      result.capn_row = add_capacity_row(lp,
                                         scenario,
                                         stage,
                                         block,
                                         LineLP::CapacitynName,
                                         uid,
                                         *capacity_col,
                                         fnc);
    }
  }

  return result;
}

/// Piecewise-linear (per-direction): delegates to the bidirectional
/// per-direction PWL.
///
/// Historical (pre-2026-05-31) `piecewise` used a SINGLE shared-segment
/// formulation:
///   Linking:    fp + fn − Σ seg_k = 0
///   Loss track: loss − Σ loss_k · seg_k = 0
/// with a single `loss` column consumed (allocation-aware) on one bus.
///
/// That formulation is structurally vulnerable to a phantom-flow
/// arbitrage: nothing in the LP forces `fp · fn = 0`, and because the
/// link row uses `fp + fn` (not `|fp − fn|`), the LP can inflate both
/// directions while only paying loss on ONE bus.  In meshed networks
/// with periods of negative LMP at the receiver, the LP profits by
/// inflating `fp + fn` and dumping the resulting quadratic loss "for
/// free" at the negative-LMP bus.  Verified empirically on a large
/// national test case: 99 % of dispatched blocks had both fp > 0 AND fn > 0,
/// producing 220 GWh of fictitious "waste" energy system-wide and a
/// 6× overstatement of `loss_sol` vs the physical reference.
///
/// The bidirectional formulation (per-direction segments + per-
/// direction loss column consumed at each direction's own receiver)
/// weakens this arbitrage: setting fp = fn = X pays loss on BOTH
/// receivers, instead of being a single-bus free dump.  Verified
/// empirically on the same case: bidirectional held the dual-direction
/// rate to 1.5 % of blocks.  CAUTION — this is self-penalization, not
/// immunity: circulation turns profitable again whenever the bus-dual
/// PAIR-SUM goes negative (π_a + π_b < −2ε).  One strongly negative
/// bus suffices — "both buses negative" is NOT required — and KVL
/// congestion with all-positive costs produces exactly that
/// (demonstrated in `test_line_losses_negative_lmp_kvl.cpp`, where
/// bidirectional and piecewise_direct circulate equally).
///
/// We therefore implement `piecewise` as a thin wrapper around
/// `bidirectional`.  This roughly doubles the per-line PWL row /
/// column count vs the historical `piecewise` (2 × (K cols + 2 rows
/// + 1 loss col) instead of K cols + 2 rows + 1 loss col), but the
/// LP is physically correct.  The historical single-direction
/// behaviour has no use case — it was always either fine (network
/// with no negative-LMP buses, where the LP self-organised to one
/// direction) or broken (the documented case).
///
/// Recommended modern default for new cases is
/// `LineLossesMode::tangent_signed_flow` (Coffrin outer-approx on a
/// single signed flow column + |f|-aux chord upper bound); see
/// `add_tangent_signed_flow` below.  Use `bidirectional` when an
/// explicit per-direction loss accounting (separate `loss_p` /
/// `loss_n` columns at each receiver) is required.
///
/// Ref: dos Santos & Diniz [1], single-direction formulation (historical);
///      FERC [3], bidirectional decomposition (fallback);
///      Coffrin & Van Hentenryck [4], tangent_signed_flow (default).
BlockResult add_piecewise(const LossConfig& config,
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
                          bool enforce_capacity);

/// Coffrin-style outer-approximation loss model on a SINGLE signed
/// flow column `f ∈ [−tmax_ba, +tmax_ab]`.  Emits, per (line, block):
///   - 1 loss col `ℓ ≥ 0`
///   - 1 abs-value aux col `v ∈ [0, fmax_phys]`     (task #102)
///   - K tangent rows `ℓ ≥ R/V²·(2 f_k f − f_k²)`   (k = 1..K)
///   - 2 abs-value rows `v ≥ +f` and `v ≥ −f`       (task #102)
///   - 1 chord upper-bound row `ℓ ≤ (R·fmax_phys/V²)·v`  (task #102)
/// Phantom-flow proof: structurally impossible — only one signed `f`
/// variable, so `fp · fn > 0` cannot arise.  Forward-declared here so
/// the `add_piecewise` dispatcher (below) can route to it on
/// `LineLossesMode::tangent_signed_flow` even though the body lives
/// after `add_bidirectional`.  See the definition for the math.
BlockResult add_tangent_signed_flow(const LossConfig& config,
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
                                    bool enforce_capacity);

/// Legacy single-direction PWL implementation, kept behind the
/// `tangent` layout path which still relies on the shared-loss column
/// + per-direction `fp/fn` aggregator (tangent rows reference both
/// `fp_col` and `fn_col` symmetrically; it has no per-direction
/// counterpart in the current code).  All other layouts now route
/// through `add_bidirectional` for the phantom-flow fix.
BlockResult add_piecewise_shared(const LossConfig& config,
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
                                 bool enforce_capacity)
{
  BlockResult result;
  const double fmax = std::max(block_tmax_ab, block_tmax_ba);
  if (fmax <= 0.0) {
    return result;
  }

  const int nseg = config.nseg;
  assert(nseg > 0 && "line_losses: nseg must be positive");
  // linkrow non-zeros: fp + fn + K segs ≤ K + 2.
  // lossrow non-zeros: loss + K segs    ≤ K + 1 (tighter, separate var).
  const auto link_reserve_sz = static_cast<size_t>(nseg) + 2;
  const auto loss_reserve_sz = static_cast<size_t>(nseg) + 1;
  // ``enforce_capacity = false`` (PLEXOS-mirror ``Enforce Limits = 0``):
  // two separate dials at work here.
  //
  //   1. ``seg_width`` — per-segment ``Δf`` used to compute the loss
  //      coefficient ``loss_k = seg_width · R · (2k−1) / V²``:
  //      WIDENED to ``2 × original / nseg`` so the PWL approximation
  //      covers the lifted dispatch range instead of being tuned for
  //      ``[0, original_tmax]``.  Without this widening the LP would
  //      see steeply ramping losses past the original cap because
  //      all flow above it would fall into the highest-loss segment.
  //
  //   2. ``seg_uppb`` (segment column upper bounds) and the
  //      directional ``fp / fn`` flow-column upper bounds:
  //      RELEASED to ``DblMax`` so the cap is NOT enforced.  The
  //      loss-PWL approximation past the original cap continues
  //      linearly with the segment-K slope (steepest), which is the
  //      "natural" extrapolation of a convex quadratic.
  //
  // The PWL envelope is ``fmax`` regardless of ``enforce_capacity``:
  // toggling a line from ``Enforce Limits = 1`` (EL=1) to
  // ``Enforce Limits = 0`` (EL=0) MUST keep the loss segment /
  // tangent geometry identical so the loss approximation doesn't
  // jump when the cap is relaxed.  Earlier versions widened the
  // envelope to ``2 × fmax`` for EL=0 — that broke EL-symmetry,
  // doubled the per-line ``loss_row_scale``, and (with uniform PWL)
  // halved every segment's loss slope vs the equivalent EL=1 line.
  //
  // ENVELOPE DECOUPLING: when the line supplies an explicit
  // ``config.loss_envelope`` (e.g. the ORIGINAL rating of a soft-cap /
  // ``enforce_level``-lifted line whose ``fmax`` flow cap is inflated),
  // spread the K loss segments over THAT range instead of ``fmax``.
  // The flow cap (``fp``/``fn`` upper bounds, capacity rows) stays on
  // ``fmax`` — only the loss approximation tightens.  This function is
  // reached only for the ``tangent`` layout (every other layout routes
  // through ``add_bidirectional``), where flow past the envelope is
  // handled by the overflow tangents passed to ``add_tangents`` and the
  // ``max(fmax, envelope)`` loss bound below.  (The secant branch
  // further down keeps the legacy ``seg_uppb = DblMax`` overflow.)
  const bool decoupled_envelope = config.loss_envelope > 0.0;
  const double effective_fmax =
      decoupled_envelope ? config.loss_envelope : fmax;
  const double seg_width = effective_fmax / nseg;
  const double seg_uppb = (enforce_capacity && !decoupled_envelope)
      ? seg_width
      : LinearProblem::DblMax;

  // Hoisted once per (block, line): the AMPL/PAMPL block context is
  // identical for fp_col, fn_col, loss_col, linkrow and lossrow.
  // Pre-2026-05-14 each site rebuilt it from (scenario.uid(),
  // stage.uid(), block.uid()) — 5× per block, ≈ 5×K-of-segments calls
  // are similarly hoisted inside ``add_segments`` via the caller.
  const auto block_ctx =
      make_block_context(scenario.uid(), stage.uid(), block.uid());

  // Directional flow variables (for bus balance + Kirchhoff).
  if (block_tmax_ab > 0.0) {
    const auto fpc = lp.add_col({
        .lowb = 0,
        // No cap enforced when ``enforce_capacity = false``: release
        // to DblMax.  The ``2 ×`` widening lives in ``seg_width``
        // (loss-coefficient discretization), not in the flow bound.
        .uppb = enforce_capacity ? block_tmax_ab : LinearProblem::DblMax,
        .cost = block_tcost,
        .class_name = Line::class_name.full_name(),
        .variable_name = LineLP::FlowpName,
        .variable_uid = uid,
        .context = block_ctx,
    });
    result.fp_col = fpc;
    brow_a[fpc] = -1.0;
    brow_b[fpc] = +1.0;
  }

  if (block_tmax_ba > 0.0) {
    const auto fnc = lp.add_col({
        .lowb = 0,
        .uppb = enforce_capacity ? block_tmax_ba : LinearProblem::DblMax,
        .cost = block_tcost,
        .class_name = Line::class_name.full_name(),
        .variable_name = LineLP::FlownName,
        .variable_uid = uid,
        .context = block_ctx,
    });
    result.fn_col = fnc;
    brow_b[fnc] = -1.0;
    brow_a[fnc] = +1.0;
  }

  // Loss variable: tracks total power dissipated.
  //
  // ``loss_thermal_cost`` (resolved by ``LineLP``, 0.1 $/MWh unless
  // overridden) stamps a small per-MWh cost on the
  // loss column so the LP strictly prefers single-direction dispatch
  // among otherwise-degenerate solutions.  ``add_piecewise_shared`` has
  // ONE shared loss column for both directions (``tangent`` layout only
  // post-2026-05-31), so the cost still applies — the LP minimises
  // ``loss`` which equals ``ε·(loss)`` here vs ``ε·(loss_p + loss_n)``
  // in the bidirectional path; either way it picks the smallest loss.
  const double loss_block_cost = config.loss_thermal_cost > 0.0
      ? CostHelper::block_ecost(
            scenario, stage, block, config.loss_thermal_cost)
      : 0.0;
  // Cap the loss variable at the physical maximum: R × fmax² / V².
  // Without this, the LP relaxation can push loss beyond the quadratic
  // envelope — the piecewise tangent/secant constraints are outer
  // approximations that do not prevent over-estimation when the solver
  // benefits from absorbing power (loss acts as a free energy sink
  // under split/sender allocation).
  //
  // The bound is anchored at the FLOW cap ``fmax`` (not the envelope):
  // the tangent rows only lower-bound ``loss`` by values ≤ ``R·f²/V²``, so
  // ``R·fmax²/V²`` never cuts a reachable point, and a decoupled envelope
  // above ``fmax`` no longer loosens it (``rated_loss_cap``).  Flow past a
  // decoupled envelope below ``fmax`` still reaches ``R·fmax²/V²``.
  const double loss_ub =
      (config.resistance > 0.0 && config.V2 > 0.0 && effective_fmax > 0.0)
      ? rated_loss_cap(config.resistance / config.V2, 0.0, 0, fmax)
      : LinearProblem::DblMax;
  const auto loss_col = lp.add_col({
      .lowb = 0,
      .uppb = loss_ub,
      .cost = loss_block_cost,
      .class_name = Line::class_name.full_name(),
      .variable_name = LineLP::LosspName,
      .variable_uid = uid,
      .context = block_ctx,
  });
  result.lossp_col = loss_col;

  apply_loss_allocation(brow_a, brow_b, loss_col, config.allocation);

  // Tangent (outer-approximation) PWL: K tangent inequalities on the
  // existing flow + loss columns, no per-segment variables.  Returns
  // early because the flow columns already carry the capacity bound
  // (``enforce_capacity ? block_tmax_{ab,ba} : DblMax``) — no need
  // for a separate sum-of-segments link row.  See ``add_tangents``
  // for the math.
  if (config.pwl_layout == LinePwlLayout::tangent) {
    const std::vector<double> overflow_bp =
        (decoupled_envelope && !config.placeholder_cap)
        ? overflow_breakpoints(effective_fmax, fmax)
        : std::vector<double> {};
    // Unlimited line (no flow cap): no ladder, one unbounded overflow
    // column above the envelope's loss (see ``unlimited_overflow``).
    const bool unbounded_tier =
        unlimited_overflow(config, enforce_capacity, fmax);
    add_tangents(lp,
                 scenario,
                 stage,
                 block,
                 uid,
                 effective_fmax,
                 config.resistance,
                 config.V2,
                 nseg,
                 loss_col,
                 result.fp_col,
                 result.fn_col,
                 config.loss_row_scale,
                 overflow_bp,
                 unbounded_tier);

    // Overflow price.  The tangent rows only LOWER-bound ``loss``; its
    // sole upper bound is the column bound ``c·fmax²``, so with headroom
    // past the envelope the column is a sink of up to ``c·fmax²`` MW at
    // ANY flow under a negative bus price.  Split off the loss above the
    // envelope level into ``loss_ov`` priced at ``loss_overflow_cost``:
    //   s·loss − s·loss_ov ≤ s·c·env²,   loss_ov ∈ [0, c·(fmax² − env²)].
    // A genuine overload pays ``loss_overflow_cost`` on its loss above
    // ``c·env²`` — the same price as the other modes' overflow tier.
    // An unlimited line (``unbounded_tier``) has the same split with an
    // unbounded ``loss_ov``: its ``loss`` column is unbounded too.
    const double k_loss = quadratic_loss_coeff(config.resistance, config.V2);
    if (((!overflow_bp.empty() && loss_ub < LinearProblem::DblMax)
         || unbounded_tier)
        && config.loss_overflow_cost > 0.0 && k_loss > 0.0)
    {
      const double env_loss = k_loss * effective_fmax * effective_fmax;
      const auto ov_col = lp.add_col({
          .lowb = 0,
          .uppb = unbounded_tier ? LinearProblem::DblMax
                                 : std::max(0.0, loss_ub - env_loss),
          .cost = overflow_unit_cost(config, scenario, stage, block, 1.0),
          .class_name = Line::class_name.full_name(),
          .variable_name = loss_overflow_name,
          .variable_uid = uid,
          .context = block_ctx,
      });
      auto ovrow =
          SparseRow {
              .class_name = Line::class_name.full_name(),
              .constraint_name = loss_overflow_name,
              .variable_uid = uid,
              .context = block_ctx,
          }
              .less_equal(env_loss * config.loss_row_scale);
      ovrow.reserve(2);
      ovrow[loss_col] = +config.loss_row_scale;
      ovrow[ov_col] = -config.loss_row_scale;
      [[maybe_unused]] const auto idx = lp.add_row(std::move(ovrow));
    }
    // Capacity rows (expandable lines): the tangent path returns before
    // the segment path's rows below, so emit them here too — otherwise
    // an expandable ``tangent``-layout line ignores its installed
    // capacity.
    if (capacity_col) {
      if (result.fp_col) {
        result.capp_row = add_capacity_row(lp,
                                           scenario,
                                           stage,
                                           block,
                                           LineLP::CapacitypName,
                                           uid,
                                           *capacity_col,
                                           *result.fp_col);
      }
      if (result.fn_col) {
        result.capn_row = add_capacity_row(lp,
                                           scenario,
                                           stage,
                                           block,
                                           LineLP::CapacitynName,
                                           uid,
                                           *capacity_col,
                                           *result.fn_col);
      }
    }
    return result;
  }

  // Linking: fp + fn − Σ seg_k = 0
  auto linkrow =
      SparseRow {
          .class_name = Line::class_name.full_name(),
          .constraint_name = flow_link_constraint_name,
          .variable_uid = uid,
          .context = block_ctx,
      }
          .equal(0);
  linkrow.reserve(link_reserve_sz);
  if (result.fp_col) {
    linkrow[*result.fp_col] = +1.0;
  }
  if (result.fn_col) {
    linkrow[*result.fn_col] = +1.0;
  }

  // Loss tracking: s · loss − Σ s · loss_k · seg_k {= 0 | ≥ −s·offset}
  // (s = loss_row_scale).  ``uniform`` keeps the equality (RHS 0,
  // strict secant upper bound); ``midpoint`` uses the de-biased
  // inequality with RHS ``−s·(w/2)²·R/V²`` so the PWL becomes the
  // midpoint-tangent estimator (see ``midpoint_debias_offset``).
  const bool debias = config.pwl_layout == LinePwlLayout::midpoint;
  const double debias_rhs = debias ? -config.loss_row_scale
          * midpoint_debias_offset(
              effective_fmax, nseg, config.resistance, config.V2)
                                   : 0.0;
  auto lossrow_proto = SparseRow {
      .class_name = Line::class_name.full_name(),
      .constraint_name = loss_link_constraint_name,
      .variable_uid = uid,
      .context = block_ctx,
  };
  // Ranged for ``midpoint`` (secant upper bound kept; see
  // ``add_direction``).
  auto lossrow =
      debias ? lossrow_proto.bound(debias_rhs, 0.0) : lossrow_proto.equal(0);
  lossrow.reserve(loss_reserve_sz);
  lossrow[loss_col] = +config.loss_row_scale;

  // Pass ``seg_uppb`` separately from ``seg_width``: the loss
  // coefficients computed inside ``add_segments`` use ``seg_width``
  // (always the real value derived from the rating), while the
  // per-segment column upper bound is ``seg_uppb`` (``= seg_width``
  // when enforcing, ``= DblMax`` when ``Line.enforce_level = 0``).
  add_segments(
      lp,
      scenario,
      stage,
      block,
      "seg",
      uid,
      effective_fmax,  // full envelope (seg_geom divides by nseg internally)
      config.resistance,
      config.V2,
      nseg,
      linkrow,
      lossrow,
      config.loss_row_scale,
      seg_uppb,
      config.pwl_layout,
      // Σ seg = fp + fn ≤ the larger direction cap on a physical
      // (one-direction) flow.
      (config.segment_flow_cap && enforce_capacity)
          ? std::max(block_tmax_ab, block_tmax_ba)
          : LinearProblem::DblMax);

  [[maybe_unused]] const auto linkrow_idx = lp.add_row(std::move(linkrow));
  [[maybe_unused]] const auto lossrow_idx = lp.add_row(std::move(lossrow));

  // Capacity constraints (only for expansion lines).
  if (capacity_col) {
    if (result.fp_col) {
      result.capp_row = add_capacity_row(lp,
                                         scenario,
                                         stage,
                                         block,
                                         LineLP::CapacitypName,
                                         uid,
                                         *capacity_col,
                                         *result.fp_col);
    }
    if (result.fn_col) {
      result.capn_row = add_capacity_row(lp,
                                         scenario,
                                         stage,
                                         block,
                                         LineLP::CapacitynName,
                                         uid,
                                         *capacity_col,
                                         *result.fn_col);
    }
  }

  return result;
}

/// Add PWL loss model for one direction of the bidirectional model.
///
/// Creates K segment variables, 1 linking row, 1 loss-tracking row.
/// Ref: FERC [3], bidirectional decomposition.
struct DirResult
{
  std::optional<ColIndex> flow_col;
  std::optional<ColIndex> loss_col;
  std::optional<RowIndex> capacity_row;
};

DirResult add_direction(const LossConfig& config,
                        const ScenarioLP& scenario,
                        const StageLP& stage,
                        const BlockLP& block,
                        LinearProblem& lp,
                        SparseRow& sending_brow,
                        SparseRow& receiving_brow,
                        double block_tmax,
                        double block_tcost,
                        std::optional<ColIndex> capacity_col,
                        Uid uid,
                        const DirLabels& labels,
                        bool enforce_capacity)
{
  if (block_tmax <= 0.0) {
    return {};
  }

  const int nseg = config.nseg;
  assert(nseg > 0 && "line_losses: nseg must be positive");
  const auto reserve_sz = static_cast<size_t>(nseg) + 1;
  // EL-symmetric envelope: PWL uses ``block_tmax`` regardless of
  // ``enforce_capacity``.  EL=0 releases only the *bounds* (seg cols
  // and the directional flow col), keeping the loss coefficients
  // identical to the EL=1 case so flipping the EL value doesn't
  // alter the PWL approximation.  See ``add_piecewise`` for the
  // rationale.
  // ENVELOPE DECOUPLING (see ``add_piecewise``): spread the loss
  // segments over ``config.loss_envelope`` when set, else ``block_tmax``.
  // The flow cap stays on ``block_tmax``; only the loss approximation
  // tightens.  Overflow past the envelope accrues on the steepest
  // segment, so release ``seg_uppb`` to DblMax under decoupling.
  //
  // Past the envelope the loss must stay QUADRATIC (PLEXOS keeps
  // ``R·f²/V²`` above the rating), so when the flow cap leaves headroom
  // (``block_tmax > envelope``) the overflow ``[envelope, block_tmax]``
  // is covered by extra secant segments on the geometric ladder of
  // ``overflow_breakpoints`` (slope ``(R/V²)·(b_{j−1} + b_j)``, width
  // ``b_j − b_{j−1}``), and ALL K inner segments keep their width cap.
  // Convex slopes ⇒ the LP fills them in order, so ``loss`` tracks the
  // secant of ``R·f²/V²`` within ≈ 2.8 % up to the flow cap.  With no
  // headroom (``envelope ≥ block_tmax``) or EL=0 (``enforce_capacity =
  // false``, legacy no-op path) the last inner segment keeps ``DblMax``
  // as before.
  const bool decoupled_envelope = config.loss_envelope > 0.0;
  const double effective_envelope =
      decoupled_envelope ? config.loss_envelope : block_tmax;
  const double seg_width = effective_envelope / nseg;
  const std::vector<double> overflow_bp =
      (decoupled_envelope && enforce_capacity && !config.placeholder_cap)
      ? overflow_breakpoints(effective_envelope, block_tmax)
      : std::vector<double> {};
  // Unlimited line (no flow cap): the K inner segments keep their width
  // cap and ONE unbounded overflow segment past the envelope takes the
  // flow above it at the last inner segment's slope (the loss the old
  // unbounded last segment gave), priced at ``loss_overflow_cost`` per
  // MWh of loss (see ``unlimited_overflow``).
  const bool unbounded_tier =
      unlimited_overflow(config, enforce_capacity, block_tmax);
  const double seg_uppb =
      (enforce_capacity
       && (!decoupled_envelope || !overflow_bp.empty() || unbounded_tier))
      ? seg_width
      : LinearProblem::DblMax;

  const auto block_ctx =
      make_block_context(scenario.uid(), stage.uid(), block.uid());
  const auto flow_col = lp.add_col({
      .lowb = 0,
      .uppb = enforce_capacity ? block_tmax : LinearProblem::DblMax,
      .cost = block_tcost,
      .class_name = Line::class_name.full_name(),
      .variable_name = labels.flow,
      .variable_uid = uid,
      .context = block_ctx,
  });

  // ``loss_thermal_cost`` (resolved by ``LineLP``, 0.1 $/MWh unless
  // overridden) stamps a small per-MWh cost on each
  // per-direction loss column so the LP strictly prefers single-
  // direction dispatch.  The per-direction loss curve is convex; with
  // ε > 0 on both ``loss_p`` and ``loss_n`` the LP picks the unique
  // ``fn = 0`` (or ``fp = 0``) solution for any required net flow
  // ``f = fp − fn ≥ 0``, eliminating the LP-degeneracy phantom
  // bidirectional flow without SOS1, MIP, or binaries.
  const double loss_block_cost = config.loss_thermal_cost > 0.0
      ? CostHelper::block_ecost(
            scenario, stage, block, config.loss_thermal_cost)
      : 0.0;
  // Cap loss at the loss this direction's model gives at its rated flow
  // ``block_tmax`` (``rated_loss_cap``): ``R·tmax²/V²`` when the secant
  // ladder ends at ``tmax`` (envelope = tmax, or a decoupled envelope
  // below it plus the overflow segments), and the secant value at
  // ``tmax`` when a decoupled envelope lies ABOVE the cap — tighter than
  // the old ``R·envelope²/V²``, which out-of-order segment fill could
  // reach as fictitious loss.
  const double dir_loss_ub = (config.resistance > 0.0 && config.V2 > 0.0)
      ? rated_loss_cap(
            config.resistance / config.V2, effective_envelope, nseg, block_tmax)
      : LinearProblem::DblMax;
  const auto loss_col = lp.add_col({
      .lowb = 0,
      .uppb = dir_loss_ub,
      .cost = loss_block_cost,
      .class_name = Line::class_name.full_name(),
      .variable_name = labels.loss,
      .variable_uid = uid,
      .context = block_ctx,
  });

  // Bus balance: flow and loss allocation.
  sending_brow.set_coeff_back(flow_col, -1.0);
  receiving_brow.set_coeff_back(flow_col, +1.0);
  apply_loss_allocation(
      sending_brow, receiving_brow, loss_col, config.allocation);

  // Linking: f_total − Σ f_seg_k = 0
  // `block_ctx` already hoisted at top of function — reuse here
  // instead of rebuilding it twice more (linkrow + lossrow).
  auto linkrow =
      SparseRow {
          .class_name = Line::class_name.full_name(),
          .constraint_name = labels.link,
          .variable_uid = uid,
          .context = block_ctx,
      }
          .equal(0);
  linkrow.reserve(reserve_sz);
  linkrow.set_coeff_back(flow_col, +1.0);

  // Loss tracking: s · loss − Σ s · loss_k · f_seg_k {= 0 | ≥ −s·offset}
  // (s = loss_row_scale).  ``midpoint`` uses the de-biased inequality;
  // see ``midpoint_debias_offset`` / ``add_piecewise``.
  const bool debias = config.pwl_layout == LinePwlLayout::midpoint;
  const double debias_rhs = debias ? -config.loss_row_scale
          * midpoint_debias_offset(
              effective_envelope, nseg, config.resistance, config.V2)
                                   : 0.0;
  auto lossrow_proto = SparseRow {
      .class_name = Line::class_name.full_name(),
      .constraint_name = labels.loss_link,
      .variable_uid = uid,
      .context = block_ctx,
  };
  // ``midpoint`` keeps the secant as an UPPER bound too (ranged row
  // ``−s·offset ≤ s·loss − Σ s·loss_k·seg_k ≤ 0``): a one-sided ``≥``
  // leaves ``loss`` free up to its column bound, an energy sink of
  // ``R·m²/V²`` MW at any flow under a negative receiver price.  With
  // ``loss`` minimised the upper side is never active, so results
  // without a negative price are unchanged.
  auto lossrow =
      debias ? lossrow_proto.bound(debias_rhs, 0.0) : lossrow_proto.equal(0);
  lossrow.reserve(reserve_sz);
  lossrow.set_coeff_back(loss_col, +config.loss_row_scale);

  add_segments(lp,
               scenario,
               stage,
               block,
               labels.seg,
               uid,
               effective_envelope,  // PWL envelope; seg_geom divides by nseg
               config.resistance,
               config.V2,
               nseg,
               linkrow,
               lossrow,
               config.loss_row_scale,
               seg_uppb,
               config.pwl_layout,
               (config.segment_flow_cap && enforce_capacity)
                   ? block_tmax
                   : LinearProblem::DblMax);

  // Overflow secant segments past a decoupled envelope (see above).
  // Segment index ``K + j`` keeps the column names distinct from the
  // inner ``1..K``.  Each is priced at ``loss_overflow_cost`` per MWh of
  // the loss it carries (``overflow_unit_cost``): otherwise a phantom
  // circulation ``fp = fn`` past the envelope is a free sink of up to
  // ``2·R·tmax²/V²`` MW under a negative bus price.
  {
    const double k_loss = quadratic_loss_coeff(config.resistance, config.V2);
    double lo = effective_envelope;
    int j = 0;
    for (const double hi : overflow_bp) {
      ++j;
      const auto ocol = lp.add_col({
          .lowb = 0,
          .uppb = hi - lo,
          .cost = overflow_unit_cost(
              config, scenario, stage, block, k_loss * (lo + hi)),
          .class_name = Line::class_name.full_name(),
          .variable_name = labels.seg,
          .variable_uid = uid,
          .context = make_block_context(
              scenario.uid(), stage.uid(), block.uid(), nseg + j),
      });
      linkrow.set_coeff_back(ocol, -1.0);
      const double loss_j = k_loss * (lo + hi);
      const double scaled_loss = loss_j * config.loss_row_scale;
      if (std::abs(loss_j) >= kLossCoeffTolerance
          && std::abs(scaled_loss) >= kLossLpRowTolerance)
      {
        lossrow.set_coeff_back(ocol, -scaled_loss);
      }
      lo = hi;
    }
    if (unbounded_tier) {
      const double loss_o = k_loss
          * seg_geom(effective_envelope, nseg, nseg, config.pwl_layout).slope;
      const auto ocol = lp.add_col({
          .lowb = 0,
          .uppb = LinearProblem::DblMax,
          .cost = overflow_unit_cost(config, scenario, stage, block, loss_o),
          .class_name = Line::class_name.full_name(),
          .variable_name = labels.seg,
          .variable_uid = uid,
          .context = make_block_context(
              scenario.uid(), stage.uid(), block.uid(), nseg + 1),
      });
      linkrow.set_coeff_back(ocol, -1.0);
      const double scaled_loss = loss_o * config.loss_row_scale;
      if (std::abs(loss_o) >= kLossCoeffTolerance
          && std::abs(scaled_loss) >= kLossLpRowTolerance)
      {
        lossrow.set_coeff_back(ocol, -scaled_loss);
      }
    }
  }

  [[maybe_unused]] const auto linkrow_idx = lp.add_row(std::move(linkrow));
  [[maybe_unused]] const auto lossrow_idx = lp.add_row(std::move(lossrow));

  std::optional<RowIndex> cap_row;
  if (capacity_col) {
    cap_row = add_capacity_row(
        lp, scenario, stage, block, labels.cap, uid, *capacity_col, flow_col);
  }

  return {
      .flow_col = flow_col,
      .loss_col = loss_col,
      .capacity_row = cap_row,
  };
}

/// Bidirectional piecewise-linear: independent segments per direction.
/// Total: 4 rows + 2(K+2) columns per block.
/// Ref: FERC [3].
BlockResult add_bidirectional(const LossConfig& config,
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
                              bool enforce_capacity)
{
  auto [fp, lsp, capp] = add_direction(config,
                                       scenario,
                                       stage,
                                       block,
                                       lp,
                                       brow_a,
                                       brow_b,
                                       block_tmax_ab,
                                       block_tcost,
                                       capacity_col,
                                       uid,
                                       positive_labels,
                                       enforce_capacity);

  auto [fn, lsn, capn] = add_direction(config,
                                       scenario,
                                       stage,
                                       block,
                                       lp,
                                       brow_b,
                                       brow_a,
                                       block_tmax_ba,
                                       block_tcost,
                                       capacity_col,
                                       uid,
                                       negative_labels,
                                       enforce_capacity);

  return {
      .fp_col = fp,
      .fn_col = fn,
      .fp_loss = {},
      .fn_loss = {},
      .lossp_col = lsp,
      .lossn_col = lsn,
      .capp_row = capp,
      .capn_row = capn,
      .seg_p_cols = {},
      .seg_n_cols = {},
      .seg_p_loss = {},
      .seg_n_loss = {},
      .flow_col = {},
      .f_abs_col = {},
      .thermalp_row = {},
      .thermaln_row = {},
  };
}

/// Price of the loss ``ℓ`` above ``loss_env = c·envelope²`` on an
/// UNLIMITED signed flow, whose loss column has no finite bound: one column ``o
/// ≥ ℓ − loss_env``, ``o ≥ 0``, charged ``loss_overflow_cost`` per MWh.  ``o``
/// is free above, so the row prices ``ℓ`` and never limits it.  Same cost as
/// the former overflow |f| columns, for a genuine overload and for a fictitious
/// loss under a negative bus price.  Nothing is emitted at price 0.
void add_loss_overflow_cost(LinearProblem& lp,
                            const LossConfig& config,
                            const ScenarioLP& scenario,
                            const StageLP& stage,
                            const BlockLP& block,
                            Uid uid,
                            ColIndex loss_col,
                            double loss_env)
{
  const double cost = overflow_unit_cost(config, scenario, stage, block, 1.0);
  if (cost <= 0.0) {
    return;
  }
  const auto ctx = make_block_context(scenario.uid(), stage.uid(), block.uid());
  const auto over_col = lp.add_col({
      .lowb = 0.0,
      .uppb = LinearProblem::DblMax,
      .cost = cost,
      .pin_scale = true,
      .class_name = Line::class_name.full_name(),
      .variable_name = loss_overflow_name,
      .variable_uid = uid,
      .context = ctx,
  });
  auto row =
      SparseRow {
          .class_name = Line::class_name.full_name(),
          .constraint_name = loss_overflow_name,
          .variable_uid = uid,
          .context = ctx,
      }
          .greater_equal(-loss_env);
  row[over_col] = +1.0;
  row[loss_col] = -1.0;
  [[maybe_unused]] const auto idx = lp.add_row(std::move(row));
}

/// Secant lower bound of ``tangent_signed_flow``
/// (``line_losses_pwl = secant``).
///
/// One row per piece ``[lo, hi]`` of ``|f|``: the inner pieces between
/// consecutive ``nodes`` (``x_j = j·F/m``) and, past a decoupled
/// envelope, the overflow pieces ``[F, b_1], …, [b_{M−1}, b_M]``:
///
///     ℓ ≥ c·(lo + hi)·X − c·lo·hi
///
/// i.e. the line through ``(lo, c·lo²)`` and ``(hi, c·hi²)``.  Under
/// ``centered`` (``shift = 1/8``) every row is lowered by
/// ``shift·c·(hi − lo)²``, the piece's own width, so unequal pieces (the
/// overflow ladder, the L > 1 rounding) each get their minimax shift.  Their
/// max is the convex secant PWL of ``c·|f|²``: exact at every node (0 and
/// ``F`` included), above the curve in between by at most
/// ``c·(hi − lo)²/4`` (``c·F²/(4m²)`` on the inner pieces).  ``X`` is
///   * ``Σ abs_cols`` (the |f| proxy ``v ≥ |f|``) when the segment-form
///     chord exists (explicit L > 1) — one row
///     per piece;
///   * ``s·f`` on a one-way line without |f| columns — one row per piece;
///   * ``±f`` otherwise (λ-form chord, and the two-sided single piece,
///     which has no |f| proxy — ``signed_footprint``) — a row pair per
///     piece.
/// The rows take the tangent rows' context indices (``1..``, skipping the
/// chord's ``K + 1``) and the same per-row slope dropout.
void add_tsf_secant_rows(LinearProblem& lp,
                         const LossConfig& config,
                         const ScenarioLP& scenario,
                         const StageLP& stage,
                         const BlockLP& block,
                         Uid uid,
                         int nseg,
                         double k_loss,
                         std::span<const double> nodes,
                         std::span<const double> overflow_bp,
                         std::span<const ColIndex> abs_cols,
                         ColIndex flow_col,
                         ColIndex loss_col,
                         double one_way_sign,
                         double shift)
{
  std::vector<std::pair<double, double>> pieces;
  pieces.reserve(nodes.size() + overflow_bp.size());
  for (std::size_t j = 1; j < nodes.size(); ++j) {
    pieces.emplace_back(nodes[j - 1], nodes[j]);
  }
  double lo_over = nodes.empty() ? 0.0 : nodes.back();
  for (const double b : overflow_bp) {
    pieces.emplace_back(lo_over, b);
    lo_over = b;
  }

  const double scale = config.loss_row_scale;
  int k = 0;
  const auto emit = [&](double slope, double intercept, auto&& stamp_x)
  {
    ++k;
    const int ctx_k = (k <= nseg) ? k : k + 1;
    auto row =
        SparseRow {
            .class_name = Line::class_name.full_name(),
            .constraint_name = loss_link_constraint_name,
            .variable_uid = uid,
            .context = make_block_context(
                scenario.uid(), stage.uid(), block.uid(), ctx_k),
        }
            .greater_equal(-intercept * scale);
    row.reserve(abs_cols.size() + 1);
    row[loss_col] = +scale;
    stamp_x(row, -slope * scale);
    [[maybe_unused]] const auto idx = lp.add_row(std::move(row));
  };

  for (const auto& [lo, hi] : pieces) {
    const double slope = k_loss * (lo + hi);
    const double width = hi - lo;
    const double intercept = k_loss * ((lo * hi) + (shift * width * width));
    if (std::abs(slope) < kLossCoeffTolerance
        || std::abs(slope * scale) < kLossLpRowTolerance)
    {
      continue;
    }
    if (!abs_cols.empty()) {
      emit(slope,
           intercept,
           [&](SparseRow& row, double coef)
           {
             for (const auto& vc : abs_cols) {
               row[vc] = coef;
             }
           });
    } else if (one_way_sign != 0.0) {
      emit(slope,
           intercept,
           [&](SparseRow& row, double coef)
           { row[flow_col] = coef * one_way_sign; });
    } else {
      emit(slope,
           intercept,
           [&](SparseRow& row, double coef) { row[flow_col] = -coef; });
      emit(slope,
           intercept,
           [&](SparseRow& row, double coef) { row[flow_col] = coef; });
    }
  }
}

/// Coffrin-style outer approximation on a SINGLE signed flow column.
///
/// Per (line, block) this creates:
///   * 1 signed flow column `f ∈ [−tmax_ba, +tmax_ab]`
///     (`enforce_capacity == false` releases bounds to `±DblMax`).
///   * 1 loss column `ℓ ∈ [0, (R/V²)·fmax²]` — the quadratic upper
///     envelope on `[−fmax, +fmax]`, exact at `f = ±fmax` and a
///     strict over-estimate for `|f| < fmax`.  Without this upper
///     bound the LP can inflate `ℓ` arbitrarily whenever the
///     receiver-bus LMP propagates negative (same arbitrage we
///     observed on the `midpoint` layout in negative-LMP networks).
///   * K tangent inequalities `ℓ ≥ (2·R/V²)·f_k·f − (R/V²)·f_k²` at
///     tangent points `f_k = fmax · (2k − K − 1) / K`, k = 1..K
///     (uniform spacing centred on `[−fmax, +fmax]`, NOT touching
///     the endpoints).  Each tangent is the gradient of the convex
///     quadratic at `f_k`; the K-fold maximum is a piecewise-affine
///     LOWER envelope, exact at every tangent point and within
///     `(fmax/K)² · R/V²` at the partition boundaries.
///     ``config.tangent_points`` moves them (``rating``: ``±j·F/m``,
///     ``minimax``: ``±j·F/(m + ½)``, m = ⌈K/2⌉; see
///     ``tsf_tangent_points``), and ``config.pwl = secant``
///     replaces them by ⌈K/2⌉ secants per direction on the |f| proxy
///     (``add_tsf_secant_rows``: exact at 0 and F, an overestimate of
///     at most ``c·F²/(4m²)``).
///
/// Bus balance: `sender = −f`, `receiver = +f` (with loss allocated
/// per the standard `apply_loss_allocation` rule on `loss_col`).  KVL
/// uses the signed `f` column directly with a single `+x_τ`
/// coefficient — no `fp/fn` decomposition needed.
///
/// Phantom BIDIRECTIONAL flow is impossible by construction (one signed
/// variable per (line, block)), but FICTITIOUS LOSS is not: ``ℓ`` is only
/// upper-bounded by its column bound / the chord on the |f| proxy ``v``
/// (``v`` only lower-bounded by ``±f``).  Under a negative bus price the
/// LP burns energy in ``ℓ`` — up to ``c·env²`` in the in-envelope tier
/// (closed only by ``loss_thermal_cost`` above the incentive or by SOS2) and
/// up to ``c·fmax²`` through the overflow tier unless that tier is priced
/// (``loss_overflow_cost``, default the case's ``demand_fail_cost``; see
/// ``overflow_unit_cost``).  No pure-LP chord can do better: the hull of
/// ``(±fmax, c·fmax²)`` contains ``(0, c·fmax²)``.
///
/// LP size: 2 cols + (K + 1) rows + 1 col upper-bound (the quadratic
/// envelope).  At K = 5 → 2 + 6 = 8 non-zero matrix entries per
/// (line, block); compare `bidirectional` at K = 5 (~18 non-zeros).
///
/// Refs: Coffrin & Van Hentenryck, *A Linear-Programming
///       Approximation of AC Power Flows*, INFORMS J. Computing
///       (2014); Zhao, Tanneau & Van Hentenryck, arXiv:2112.10975 (2022).
BlockResult add_tangent_signed_flow(const LossConfig& config,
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
                                    bool enforce_capacity)
{
  BlockResult result;

  // Effective flow envelope: ``loss_envelope`` (when explicitly set;
  // typically the ORIGINAL rating of a soft-cap / lifted line) else the
  // max of the per-direction physical caps.  Used both for the quadratic
  // upper bound on ``ℓ`` and for the tangent point placement.
  const double fmax_phys = std::max(block_tmax_ab, block_tmax_ba);
  const bool decoupled_envelope = config.loss_envelope > 0.0;
  const double effective_fmax =
      decoupled_envelope ? config.loss_envelope : fmax_phys;

  if (effective_fmax <= 0.0) {
    return result;
  }

  // Unlimited line (no flow cap) with a decoupled envelope: no overflow
  // ladder can end on the cap, so ONE unbounded |f| overflow column past
  // the envelope (segment form: ``u`` in the abs rows; λ-form: ``u±`` in
  // the flow row) carries the flow above it.  Its chord slope is the
  // envelope tangent's ``2·c·env`` (never below any tangent row, so the
  // chord stays feasible) and it is priced at ``loss_overflow_cost`` per
  // MWh of that chord loss (see ``unlimited_overflow``).  Without it the
  // |f| ladder stopped at the envelope (the envelope capped the flow) and
  // ``ℓ`` had a non-finite column bound.
  const bool unbounded_tier =
      unlimited_overflow(config, enforce_capacity, fmax_phys);

  const int nseg = config.nseg;
  assert(nseg > 0 && "line_losses: nseg must be positive");

  const double k_loss = quadratic_loss_coeff(config.resistance, config.V2);
  // One-way line (``LossConfig::one_way_sign``): the flow keeps the sign
  // ``s`` (the reverse cap is 0), so ``|f| = s·f`` is linear — no abs
  // rows, no tangents on the dead side, and no SOS2 breakpoints there.
  // ``s = 0`` (default) is the two-sided legacy formulation.
  int one_way_sign = 0;
  if (config.one_way_sign > 0 && block_tmax_ba <= 0.0 && block_tmax_ab > 0.0) {
    one_way_sign = +1;
  } else if (config.one_way_sign < 0 && block_tmax_ab <= 0.0
             && block_tmax_ba > 0.0)
  {
    one_way_sign = -1;
  }
  const bool one_sided = one_way_sign != 0 && enforce_capacity;
  const auto s_dir = static_cast<double>(one_way_sign);
  // Skip the entire model if R/V² is effectively zero — same physical-
  // noise floor used by ``add_segments`` / ``add_tangents``.  Falls
  // through to ``add_none`` semantics: a single bidirectional flow
  // column without any loss approximation.  Returning empty here lets
  // the caller decide whether to fall back; for symmetry with
  // ``add_segments`` we still create the signed flow column below if
  // possible so the line participates in KCL / KVL.
  // Note: we deliberately mirror the dropout policy of ``add_tangents``:
  // the col is still created so KVL has something to stamp.

  // ── Signed flow column ──────────────────────────────────────────────
  // Sign convention: positive = A→B, negative = B→A (matches the
  // ``fp``/``fn`` aggregator semantics in the other modes).
  const double flow_lowb =
      enforce_capacity ? -block_tmax_ba : -LinearProblem::DblMax;
  const double flow_uppb =
      enforce_capacity ? block_tmax_ab : LinearProblem::DblMax;

  const auto block_ctx =
      make_block_context(scenario.uid(), stage.uid(), block.uid());

  const auto flow_col = lp.add_col({
      .lowb = flow_lowb,
      .uppb = flow_uppb,
      // Pin the Ruiz column scale: the loss apparatus (the |f| abs rows +
      // chord/tangent rows carrying ``R/V²`` / ``1/x`` coefficients) otherwise
      // drives this signed-flow column's Ruiz scale down to ≈ reactance, so
      // its SCALED bound balloons to ~tmax/reactance (e.g. 3480 → 89,450).
      // That wide column bound is what cuOpt's Dual-Simplex basis chokes on.
      // Pinning keeps the bound at its physical ±tmax; the row equilibration
      // is unaffected, so the optimum and duals are unchanged.
      .pin_scale = true,
      .class_name = Line::class_name.full_name(),
      .variable_name = LineLP::FlowsName,
      .variable_uid = uid,
      .context = block_ctx,
  });
  result.flow_col = flow_col;
  add_line_flow_cost(lp, flow_col, block_tcost, scenario, stage, block, uid);

  // Bus balance: sender contributes -f, receiver contributes +f.  The
  // loss column (created below) absorbs the dissipated power via
  // ``apply_loss_allocation``.  ``f`` carries its own sign, so the
  // bus-balance stamp does NOT change sign per direction — exactly
  // what the loss allocation expects from a unified flow column.
  brow_a[flow_col] = -1.0;
  brow_b[flow_col] = +1.0;

  // ── Loss column ─────────────────────────────────────────────────────
  // NOTE (2026-12): no line builds an |f| proxy by default.  Only an
  // explicitly set ``loss_flow_abs_cost`` (opt-in, any value ≥ 0) still
  // builds ``v``; SOS2 uses λ weights, not ``v``.  By default
  // (``signed_footprint``) no line has ``v``, its abs rows or
  // the ``v`` chord -- two-sided, one-way, overflow ladder or unlimited:
  // the loss rows sit on ``f``, ``ℓ``'s column bound is its upper limit
  // and the fictitious-loss guard is the loss cost ε on ``ℓ``
  // (``loss_thermal_cost``).  Projected on ``(f, ℓ)`` the ``v`` chord only
  // re-stated that bound (``v`` can always sit at its upper bound).  The
  // history below describes the ``v`` form (regime B).
  //
  // Upper bound: a LINEAR-IN-|f| chord rather than the loose constant
  // ``(R/V²) · fmax²``.  Concretely we introduce an auxiliary
  // ``v ≥ |f|`` column (``f_abs_col`` below, bounded ``[0, fmax]``) tied
  // to the signed flow column by two rows
  //
  //     v − f ≥ 0      (so v ≥ +f)
  //     v + f ≥ 0      (so v ≥ −f)
  //
  // and replace the previous constant column bound with the row
  //
  //     ℓ ≤ (R · fmax / V²) · v
  //
  // i.e. the secant chord of the convex quadratic ``R·v²/V²`` between
  // ``(0, 0)`` and ``(fmax, R·fmax²/V²)``.  Because the curve is convex
  // the secant lies ABOVE it on ``[0, fmax]``, so the row is a valid
  // upper bound on ``ℓ`` for any ``|f| ∈ [0, fmax]``.  It is tight at
  // both endpoints (``v = 0`` ⇒ ``ℓ ≤ 0``; ``v = fmax`` ⇒
  // ``ℓ ≤ R·fmax²/V²``, matching the legacy constant bound) and
  // linearly interpolates in between — so for intermediate ``|f|`` it is
  // 2–4× tighter than the constant bound.  This closes the 0.3 %
  // CEN-PCP objective gap vs ``bidirectional`` where the LP was
  // previously free to inflate ``ℓ`` up to ``R·fmax²/V²`` regardless of
  // how small ``|f|`` was.
  //
  // The chord anchors ``ℓ`` to ``v``, NOT to ``|f|`` — and ``v`` is
  // only LOWER-bounded by ``±f``, so under a negative bus-dual
  // pair-sum the LP inflates ``v`` past ``|f|`` and rides ``ℓ`` up the
  // chord: an idle line becomes a sink of up to ``c·env²`` MW (on a
  // single piece the chord at ``v = fmax`` equals ``ℓ``'s column bound,
  // so the chord adds nothing — hence ``signed_footprint``).  The
  // ONLY monetization of this channel is ``ℓ`` itself (``v`` never
  // touches a bus balance), so the guard is the user ε on the LOSS
  // column below: ``ℓ``-dumping earns |π_a + π_b|/2 per MWh, hence
  //   ε > ½·|worst credible pair-sum|  closes the channel COMPLETELY
  // (v-sink and chord residual alike) — and its incidence on
  // legitimate operation is loss-scaled (ε·dℓ/df ≈ 2λ·ε per marginal
  // MWh, centavos), NOT a flow toll.  ``v`` itself is kept at
  // ``Σ v = |f|`` by the ``loss_flow_abs_cost`` degeneracy pin.
  // Demonstrated in `test_line_losses_negative_lmp_kvl.cpp` and
  // `test_line_losses_commitment_leak.cpp`.
  // The exact fix is the SOS2 λ-form (``loss_use_sos2`` +
  // ``loss_secant_segments ≥ 2``), which brackets ``ℓ`` to the
  // per-segment secant of ``|f|`` for ANY price signs.  With
  // non-negative pair-sums the chord row is benign: ``ℓ`` cannot
  // exceed ``(R·fmax/V²) · |f|`` at the optimum.  The K tangent LOWER
  // bounds remain unchanged.
  //
  // Asymmetric ratings (``tmax_ab ≠ tmax_ba``): we anchor the chord at
  // ``fmax = max(tmax_ab, tmax_ba)`` (via ``fmax_phys`` above), so the
  // chord remains a valid upper bound across the FULL signed flow range.
  // The chord is slightly loose at ``|f| > min(tmax_ab, tmax_ba)``
  // (lives in the unreachable half-space for the smaller direction) but
  // never violates feasibility.

  // Per-MWh ε on the loss column — THE arbitrage guard for this mode
  // (see the chord comment above): under ordinary (non-negative
  // pair-sum) conditions the LP already drives ``ℓ`` to its tangent
  // envelope and ε only adds the loss-scaled overhead ε·ℓ; under a
  // negative pair-sum it blocks ℓ-dumping once
  // ε > ½·|worst credible pair-sum|.
  const double loss_block_cost = config.loss_thermal_cost > 0.0
      ? CostHelper::block_ecost(
            scenario, stage, block, config.loss_thermal_cost)
      : 0.0;

  // Physical upper bound on ℓ instead of an unbounded (``DblMax``) column.
  // ℓ is only LOWER-bounded by the tangents (all ≤ ``(R/V²)·f²``) and
  // ``|f| ≤ fmax_phys``, so ``ℓ ≤ k_loss·fmax_phys²`` (the loss at the
  // rated flow, ``rated_loss_cap``) never cuts a reachable point — the
  // chord / λ rows are upper bounds too.  A decoupled envelope ABOVE the
  // flow cap no longer loosens it to ``k_loss·envelope²``: that headroom
  // was pure fictitious-loss room (``v`` inflated past ``|f|``).  Leaving it at
  // +∞ instead hands first-order / dual-simplex solvers (cuOpt PDLP) an unboxed
  // direction: the iterate escapes to ~1e22 and the solve diverges.  The
  // optimum and all duals are unchanged (CPLEX value identical).  When
  // ``k_loss == 0`` (lossless line) the bound is 0, pinning the vestigial
  // column at ℓ = 0, which the zero-slope chord already implies.
  //
  // Secant lower bound (``pwl = secant``): the secant PWL lies
  // ABOVE ``c·f²``, so with a decoupled envelope beyond the flow cap
  // (``fmax_phys < envelope``) its value at ``|f| = fmax_phys`` exceeds
  // ``k_loss·fmax_phys²``; the bound is raised to exactly that value
  // (the minimum that keeps every ``|f| ≤ fmax_phys`` feasible).
  //
  // ``centered`` lowers every secant row by ``c·w²/8`` (``w`` its own
  // piece width); the bound at the cap uses the shifted value.
  //
  // ``mean_value`` (``tsf_signed_flow_only``) lowers them by ``c·w²/6``
  // and always takes the signed-flow footprint below, whatever
  // ``loss_secant_segments`` / ``loss_use_sos2`` say.
  const bool secant_lower = tsf_uses_secant_rows(config.pwl);
  const double secant_shift = tsf_secant_shift(config.pwl);
  const bool strict_signed = tsf_signed_flow_only(config.pwl);
  if (strict_signed && (config.use_sos2 || config.nseg_secant > 1)) {
    static WarnOnceFlag warned_strict_chord;
    warn_once(warned_strict_chord,
              "tangent_signed_flow: line_losses_pwl = {} ignores "
              "loss_secant_segments = {} / loss_use_sos2 = {}: no chord and "
              "no lambda ladder, the pieces sit on the signed flow.",
              enum_name(config.pwl),
              config.nseg_secant,
              config.use_sos2);
  }
  // An L-piece chord exists only under the λ-form (SOS2) or the opt-in
  // |f| proxy (``loss_flow_abs_cost`` set); otherwise the secant pieces
  // need not be a multiple of any chord pieces.
  const bool pieced_chord = !strict_signed && config.nseg_secant > 1
      && (config.use_sos2 || config.loss_flow_abs_cost.has_value());
  const int m_secant = secant_lower
      ? tsf_pieces_per_direction(
            nseg, config.pwl, pieced_chord ? config.nseg_secant : 1)
      : 0;
  if (secant_lower && m_secant != (nseg + 1) / 2) {
    static WarnOnceFlag warned_secant_l;
    warn_once(warned_secant_l,
              "tangent_signed_flow: line_losses_pwl = {} with "
              "loss_secant_segments = {} raises the secant pieces per "
              "direction from {} to {} (a multiple of the chord pieces, so "
              "the secant rows never exceed the chord).",
              enum_name(config.pwl),
              config.nseg_secant,
              (nseg + 1) / 2,
              m_secant);
  }
  // Quadratic nodes do not contain the uniform chord nodes ``l·F/L`` of an
  // L > 1 chord (segment form or λ ladder), so the secant pieces could
  // rise above that chord (an infeasible LP): there the nodes stay
  // uniform.  The strict footprint has no chord, and a single chord
  // (``L = 1``, from 0 to F) is above every secant PWL on [0, F].
  LineLossSecantNodes node_spacing = config.secant_nodes;
  if (secant_lower && node_spacing != LineLossSecantNodes::uniform
      && pieced_chord)
  {
    static WarnOnceFlag warned_quadratic_chord;
    warn_once(warned_quadratic_chord,
              "tangent_signed_flow: line_losses_secant_nodes = {} with "
              "loss_secant_segments = {} under line_losses_pwl = {}: the "
              "nodes stay uniform (the chord nodes must be secant nodes).",
              enum_name(node_spacing),
              config.nseg_secant,
              enum_name(config.pwl));
    node_spacing = LineLossSecantNodes::uniform;
  }
  const std::vector<double> secant_nodes = secant_lower
      ? tsf_secant_nodes(effective_fmax, m_secant, node_spacing)
      : std::vector<double> {};
  double loss_uppb =
      unbounded_tier ? LinearProblem::DblMax : k_loss * fmax_phys * fmax_phys;
  if (secant_lower && fmax_phys < effective_fmax) {
    for (std::size_t j = 1; j < secant_nodes.size(); ++j) {
      const double lo = secant_nodes[j - 1];
      const double hi = secant_nodes[j];
      const double w = hi - lo;
      loss_uppb = std::max(
          loss_uppb,
          k_loss
              * (((lo + hi) * fmax_phys) - (lo * hi) - (secant_shift * w * w)));
    }
  }

  const auto loss_col = lp.add_col({
      .lowb = 0.0,
      .uppb = loss_uppb,
      .cost = loss_block_cost,
      // Pin the Ruiz column scale (see ``flow_col`` above): the chord/tangent
      // ``R/V²`` coefficients otherwise inflate this column's scaled bound.
      .pin_scale = true,
      .class_name = Line::class_name.full_name(),
      .variable_name = LineLP::LosspName,
      .variable_uid = uid,
      .context = block_ctx,
  });
  result.lossp_col = loss_col;

  // ── Loss allocation (forced ``split`` for signed flow) ─────────────
  // The signed-flow formulation has ONE loss column ``ℓ ≥ 0`` and
  // ONE flow column ``f ∈ [−tmax_ba, +tmax_ab]``.  The per-direction
  // ``sender`` and ``receiver`` allocation modes assume a FIXED
  // physical direction (sender = bus_a, receiver = bus_b) — but for
  // signed flow the actual physical sender/receiver SWAP when f<0.
  // ``apply_loss_allocation`` cannot express direction-dependent
  // allocation in pure LP (would need binary indicators or SOS1).
  // Concretely, emitting ``-1·ℓ`` on bus_a (sender mode) is WRONG
  // when f<0 because bus_a is the actual receiver in that block:
  // the LP gets a free arbitrage channel at the misallocated bus
  // whenever it has negative LMP, inflating ``ℓ`` asymmetrically
  // between the two flow directions.  Empirically (the reference case K=12 L=3
  // ε=0.01): allocation=receiver showed R/A=1.86× for A→B blocks
  // but R/A=2.57× for B→A blocks, with some lines giving R/A=0.8×
  // in one direction and R/A=18× in the other.
  //
  // The only sign-symmetric allocation is ``split`` (each bus pays
  // 50% of ℓ regardless of flow direction), so we force it here.
  // ``LineLP`` resolves the allocation before this point: an unset
  // ``loss_allocation_mode`` already arrives as ``split`` for this mode,
  // and an EXPLICIT ``receiver`` / ``sender`` is reported there (once
  // per line, or once for the global option) — the cure for the R/A
  // asymmetry observed in the reference case (task #107).  Per-direction loss
  // accounting for signed flow would require splitting ℓ into ℓ_p + ℓ_n
  // with SOS1-style mutual exclusion — out of scope for pure LP.
  apply_loss_allocation(brow_a, brow_b, loss_col, LossAllocationMode::split);

  // ── |f|-envelope columns + chord upper bound ───────────────────────
  //
  // Three regimes, all converging to a tight piecewise-linear over-
  // approximation of the quadratic loss ``c·f²`` (``c = R/V²``):
  //
  //   (A) **Coffrin classic (default, any L)**.  No |f| proxy: the
  //       lower rows (tangents or secant row pairs) sit on ``f``, the
  //       overflow pieces past a decoupled envelope included, and the
  //       upper limit is ``ℓ``'s column bound (a one-way line without
  //       overflow keeps the chord ``ℓ ≤ c·fmax·s·f`` on ``f``).
  //
  //   (B) **|f|-proxy L-secant, !use_sos2, OPT-IN via an explicitly
  //       set ``loss_flow_abs_cost`` (unset = default: same LP as (A))**.
  //       Natural extension of (A) to ``L`` segment cols
  //       ``v_l ∈ [0, w]``,  ``w = fmax/L``, tied to ``|f|`` via the
  //       same two abs rows ``Σ v_l ≥ ±f``.  Chord becomes the
  //       piecewise secant ``ℓ ≤ Σ chord_slope_l · v_l``  with
  //       ``chord_slope_l = c·w·(2l−1)``.  With ``loss_thermal_cost > 0``
  //       on Σ v_l, the LP picks ``Σ v_l = |f|`` at LP optimum (the
  //       cheapest feasible Σ).  The v distribution is then **LP-
  //       indifferent**: the chord row is INACTIVE at LP optimum
  //       (the K-tangent lower bound on ℓ binds first), so the LP
  //       has no obj preference between e.g. ``v = {50, 25, 0, 0}``
  //       (bottom-up secant, chord_min) and ``v = {0, 25, 50, 0}``
  //       (degenerate, chord ≫ secant).  Both deliver the same ℓ_LP
  //       = max_tangent(f).  What ``ε > 0``  buys is purely
  //       structural: keeps ``Σ v_l``  bounded at ``|f|``  rather
  //       than letting it inflate to ``L·w = envelope``  (which
  //       would push the chord up to the loose constant ceiling
  //       ``c·envelope²·(2L−1)`` — STRICTLY WORSE than L=1).
  //       Pure LP, full envelope reachable, no MIP.  Worst-case
  //       overstatement (over the LP-indifferent set of v
  //       distributions) drops to ``c·fmax²/(4·L²)`` (O(1/L²)) at
  //       the bottom-up corner — the lambda-form (regime C) attains
  //       the same tightness structurally on every solve.
  //
  //   (C) **Lambda-form SOS2, L > 1, use_sos2 (issue #504 SOS2 path,
  //       lambda-form refactor)**.  Symmetric ``2L+1`` breakpoint
  //       weight cols ``λ_l ∈ [0, 1]``  at ``b_l = (l-L)·w``  for
  //       l = 0..2L (covers [-fmax, +fmax] including the sign).
  //       Convexity row ``Σ λ_l = 1``,  flow row ``f = Σ b_l · λ_l``,
  //       chord row ``ℓ ≤ Σ c·b_l² · λ_l``,  SOS2 on ``{λ_0, …,
  //       λ_{2L}}``.  Canonical Beale–Tomlin: at most two adjacent λ_l
  //       non-zero ⇒ LP lands on or between two adjacent breakpoints
  //       ⇒ piecewise-linear interpolation reaching ``|f| ≤ fmax``.
  //       MIP because of SOS2, slightly more cols (2L+1 vs L), but no
  //       ε needed and no flow cap.  Same O(1/L²) chord tightness as
  //       (B).
  //
  // STRUCTURAL CAVEAT — opt-in regime (B) at zero cost.  ``Σ v_l ≥ |f|``
  // is only a lower bound, so without the pin the LP inflates every
  // ``v_l`` to ``w`` and the chord reaches ``Σ c·w²·(2l−1) = c·F²`` —
  // ``ℓ``'s own column bound, i.e. no tighter than (A).  ``make_config``
  // warns one-shot when ``L > 1 && !use_sos2`` with the proxy off.
  const int L = std::max(1, config.nseg_secant);
  const double seg_width = effective_fmax / static_cast<double>(L);

  // ── Overflow past a DECOUPLED envelope ─────────────────────────────
  // ``loss_envelope`` only shapes the loss approximation; it must never
  // cap the flow.  The regimes above build their |f| ladder on
  // ``[0, effective_fmax]`` only, so with ``effective_fmax <
  // fmax_phys`` they need an extension over ``[envelope, fmax_phys]``
  // (``overflow_bp`` = geometric ladder ``b_1 < … < b_M = fmax_phys``,
  // ``b_0 = envelope``, ratio ≤ 1.4, see ``overflow_breakpoints``):
  //   * segment form (A/B): M extra |f| columns ``u_j ∈ [0, b_j −
  //     b_{j−1}]`` in both abs rows, with chord slope ``c·(b_{j−1} +
  //     b_j)`` = the SECANT of ``c·f²`` on ``[b_{j−1}, b_j]``;
  //   * λ-form (C): breakpoints ``±b_j`` with chord ``c·b_j²``;
  //   * tangent rows at ``±envelope`` and ``±b_j``.
  // LP validity: slopes increase, so for any ``|f|`` the SMALLEST chord
  // value reachable by a feasible (v, u) is the bottom-up fill = the
  // piecewise secant, which lies ABOVE ``c·f²`` and therefore above
  // every tangent row — the chord can never conflict with the tangent
  // lower envelope (no infeasibility for any |f| ≤ fmax_phys).  Losses
  // past the envelope stay within ≈ 2.8 % of the true quadratic on both
  // sides (PLEXOS keeps ``R·f²/V²`` above the rating; a linear
  // extrapolation would under-state it ~2× at 3× rating).  With no
  // headroom (``fmax_phys ≤ envelope``) or no decoupling, ``overflow_bp``
  // is empty and the LP is byte-identical to the legacy formulation.
  // ``enforce_capacity = false`` (retired EL=0 path) keeps the ladder
  // at ``fmax_phys``: the loss column bound ``c·fmax_phys²`` already
  // limits the free flow column there.
  const std::vector<double> overflow_bp =
      (decoupled_envelope && !config.placeholder_cap)
      ? overflow_breakpoints(effective_fmax, fmax_phys)
      : std::vector<double> {};
  const auto n_over = static_cast<int>(overflow_bp.size());
  // Chord slope and per-MW price of the unbounded overflow |f| column.
  const double over_slope = 2.0 * k_loss * effective_fmax;
  const double over_cost = unbounded_tier
      ? overflow_unit_cost(config, scenario, stage, block, over_slope)
      : 0.0;
  // No |f| proxy at all — the DEFAULT for every line and L — unless the
  // user opts in by setting ``loss_flow_abs_cost`` (regime B, any L, cost
  // ≥ 0 on ``Σ v``).  ``mean_value`` never has one.
  // (The λ-form keeps its own priced overflow ladder, so it is never a
  // signed footprint.)
  const bool signed_footprint = strict_signed
      || (!config.use_sos2 && !config.loss_flow_abs_cost.has_value());

  // |f| proxy columns of the segment form (regimes A/B: the inner
  // ``v_l`` plus the overflow ``u_j``); empty under the λ-form (C) and
  // the one-way single-secant substitution.  The secant lower bound
  // stamps its rows on ``Σ`` of them when present.
  std::vector<ColIndex> abs_cols;

  // Regime dispatch — see the doc block above for (A)/(B)/(C):
  //   * default (option unset) → signed footprint, no |f| proxy (A)
  //   * loss_flow_abs_cost set → segment-form |f| proxy, any L (B)
  //   * L > 1 &&  use_sos2     → lambda-form SOS2 (regime C)
  // ``make_config`` already sanitises ``use_sos2 && L<=1`` → false
  // so ``config.use_sos2`` here implies L > 1.
  if (strict_signed) {
    // ``mean_value``: no |f| proxy, no chord, no λ ladder (see
    // ``strict_signed`` above).  ``abs_cols`` stays empty, so
    // ``add_tsf_secant_rows`` stamps the pieces (inner and overflow) on
    // ``±f`` (``s·f`` one-way) and ``ℓ``'s column bound is its only upper
    // limit.
  } else if (config.use_sos2) {
    // ── Regime (C): Lambda-form SOS2 L-secant ────────────────────────
    //
    // ``2L+1`` breakpoint weight cols ``λ_l ∈ [0, 1]`` placed at
    // ``b_l = (l − L) · seg_width``  for ``l = 0..2L``:
    //   l=0  → b = -fmax  (lower envelope)
    //   l=L  → b = 0      (zero-flow breakpoint)
    //   l=2L → b = +fmax  (upper envelope)
    //
    // Rows:
    //   convexity   :  Σ λ_l = 1
    //   flow link   :  Σ b_l · λ_l − f = 0
    //   chord (≤)   :  Σ c·b_l² · λ_l − ℓ ≥ 0   ⇒  ℓ ≤ Σ c·b_l² · λ_l
    //   SOS2        :  on {λ_0, …, λ_{2L}}
    //
    // SOS2's "at most 2 adjacent non-zero" property combined with
    // convexity makes the LP land between two adjacent breakpoints
    // ``b_l ≤ f ≤ b_{l+1}`` with chord = secant(c·f²) on that
    // segment.  Tight at every breakpoint.  Reaches |f| = fmax at
    // both ends — NO ``2w`` segment cap.
    //
    // The legacy segment-form ``f_abs_col`` hook is not populated
    // under this regime (no segment col exists); downstream consumers
    // that need ``|f|`` should sum the SOS2-active lambdas weighted
    // by ``|b_l|``.
    // Breakpoint ladder: ``−b_M … −b_1`` (overflow, B→A), the inner
    // ``(l − L)·w`` for ``l = 0..2L``, then ``b_1 … b_M`` (overflow,
    // A→B).  Without overflow this is exactly the legacy ``2L+1``
    // ladder (same values, same column order).
    std::vector<double> bps;
    bps.reserve((2 * static_cast<std::size_t>(L + n_over)) + 1);
    for (const double b : std::views::reverse(overflow_bp)) {
      bps.push_back(-b);
    }
    for (int l = 0; l <= 2 * L; ++l) {
      bps.push_back(static_cast<double>(l - L) * seg_width);
    }
    for (const double b : overflow_bp) {
      bps.push_back(b);
    }
    if (one_sided) {
      // One-way: keep the breakpoints on the live side (and 0).
      std::erase_if(bps, [&](double b) { return s_dir * b < 0.0; });
    }
    const auto lambda_count = static_cast<int>(bps.size());
    std::vector<ColIndex> lambda_cols;
    lambda_cols.reserve(static_cast<std::size_t>(lambda_count));
    for (int l = 0; l < lambda_count; ++l) {
      // Breakpoints past the envelope are priced at ``loss_overflow_cost``
      // per MWh of loss above ``c·env²`` (``overflow_unit_cost``), so the
      // LP RELAXATION — which can mix ``±b_M`` at ``f = 0`` and reach
      // ``c·fmax²`` — cannot use the overflow tier as a free sink either.
      const double b_l = bps[static_cast<std::size_t>(l)];
      const double over_loss = std::abs(b_l) > effective_fmax * (1.0 + 1e-9)
          ? k_loss * ((b_l * b_l) - (effective_fmax * effective_fmax))
          : 0.0;
      lambda_cols.push_back(lp.add_col({
          .lowb = 0.0,
          .uppb = 1.0,
          .cost = overflow_unit_cost(config, scenario, stage, block, over_loss),
          // SOS2 lambda weight — keep the [0,1] convex weight scale-exempt
          // (pin_scale) so Ruiz/equilibration cannot expand its bound and
          // distort the SOS2 ladder.
          .pin_scale = true,
          .class_name = Line::class_name.full_name(),
          .variable_name = LineLP::FlowLambdaName,
          .variable_uid = uid,
          .context =
              make_block_context(scenario.uid(), stage.uid(), block.uid(), l),
      }));
    }

    // Unbounded overflow past ``±env`` (unlimited line): ``u⁺`` / ``u⁻``
    // extend the flow row ``f = Σ b_l·λ_l + u⁺ − u⁻`` and the chord
    // ``ℓ ≤ Σ c·b_l²·λ_l + 2c·env·(u⁺ + u⁻)``; dead side skipped one-way.
    std::vector<std::pair<ColIndex, double>> lambda_over;
    if (unbounded_tier) {
      for (const double sign : {+1.0, -1.0}) {
        if (one_sided && s_dir * sign < 0.0) {
          continue;
        }
        lambda_over.emplace_back(
            lp.add_col({
                .lowb = 0.0,
                .uppb = LinearProblem::DblMax,
                .cost = over_cost,
                .pin_scale = true,
                .class_name = Line::class_name.full_name(),
                .variable_name = flow_overflow_name,
                .variable_uid = uid,
                .context = make_block_context(scenario.uid(),
                                              stage.uid(),
                                              block.uid(),
                                              sign > 0.0 ? 1 : 2),
            }),
            sign);
      }
    }

    // Convexity row: Σ λ_l = 1
    {
      auto crow =
          SparseRow {
              .class_name = Line::class_name.full_name(),
              .constraint_name = loss_lambda_convex_constraint_name,
              .variable_uid = uid,
              .context = make_block_context(
                  scenario.uid(), stage.uid(), block.uid(), 0),
          }
              .equal(1.0);
      crow.reserve(static_cast<std::size_t>(lambda_count));
      for (const auto& lc : lambda_cols) {
        crow[lc] = +1.0;
      }
      [[maybe_unused]] const auto idx = lp.add_row(std::move(crow));
    }

    // Flow row: Σ b_l · λ_l − f = 0   ⇔   Σ b_l · λ_l = f
    {
      auto frow =
          SparseRow {
              .class_name = Line::class_name.full_name(),
              .constraint_name = loss_lambda_flow_constraint_name,
              .variable_uid = uid,
              .context = make_block_context(
                  scenario.uid(), stage.uid(), block.uid(), 1),
          }
              .equal(0.0);
      frow.reserve(static_cast<std::size_t>(lambda_count) + 1);
      for (int l = 0; l < lambda_count; ++l) {
        const double b_l = bps[static_cast<std::size_t>(l)];
        if (std::abs(b_l) > 0.0) {
          frow[lambda_cols[static_cast<std::size_t>(l)]] = b_l;
        }
      }
      for (const auto& [uc, sign] : lambda_over) {
        frow[uc] = sign;
      }
      frow[flow_col] = -1.0;
      [[maybe_unused]] const auto idx = lp.add_row(std::move(frow));
    }

    // Chord row: Σ c·b_l² · λ_l − ℓ ≥ 0   (ℓ ≤ Σ c·b_l² · λ_l).
    // Same row orientation and ``loss_row_scale`` as the K tangent
    // rows below.  Context tag matches the segment-form chord row
    // (``nseg + 1``) so write-out keeps a single "chord upper bound"
    // label regardless of which regime emitted it.
    {
      auto ubrow =
          SparseRow {
              .class_name = Line::class_name.full_name(),
              .constraint_name = loss_link_constraint_name,
              .variable_uid = uid,
              .context = make_block_context(
                  scenario.uid(), stage.uid(), block.uid(), nseg + 1),
          }
              .greater_equal(0.0);
      ubrow.reserve(static_cast<std::size_t>(lambda_count) + 1);
      for (int l = 0; l < lambda_count; ++l) {
        const double b_l = bps[static_cast<std::size_t>(l)];
        const double coef = k_loss * b_l * b_l;
        if (coef > 0.0) {
          ubrow[lambda_cols[static_cast<std::size_t>(l)]] =
              +coef * config.loss_row_scale;
        }
      }
      for (const auto& [uc, sign] : lambda_over) {
        ubrow[uc] = +over_slope * config.loss_row_scale;
      }
      ubrow[loss_col] = -config.loss_row_scale;
      [[maybe_unused]] const auto idx = lp.add_row(std::move(ubrow));
    }

    if (config.sos2_binary) {
      // Binary SOS2 encoding (``sos2_fallback = binary`` on a backend
      // without native SOS2, or ``binary_always``).  Segment selectors
      // ``z_s ∈ {0,1}`` for ``s = 0..n−2`` (segment ``[b_s, b_{s+1}]``):
      //   select    :  Σ z_s = 1
      //   adjacency :  λ_l − z_{l−1} − z_l ≤ 0     (z_{−1} = z_{n−1} = 0)
      // With convexity this is exactly the SOS2 feasible set: only the
      // two endpoints of the selected segment may carry weight
      // (Vielma 2015 §3).  ``n−1`` binaries + ``n+1`` rows per
      // (line, block); no ``add_sos2`` call, so any MIP backend works.
      const int seg_count = lambda_count - 1;
      std::vector<ColIndex> seg_cols;
      seg_cols.reserve(static_cast<std::size_t>(seg_count));
      for (int sg = 0; sg < seg_count; ++sg) {
        seg_cols.push_back(lp.add_col({
            .lowb = 0.0,
            .uppb = 1.0,
            .is_integer = true,
            .pin_scale = true,
            .class_name = Line::class_name.full_name(),
            .variable_name = LineLP::FlowLambdaSegName,
            .variable_uid = uid,
            .context = make_block_context(
                scenario.uid(), stage.uid(), block.uid(), sg),
        }));
      }
      {
        auto srow =
            SparseRow {
                .class_name = Line::class_name.full_name(),
                .constraint_name = loss_lambda_select_constraint_name,
                .variable_uid = uid,
                .context = make_block_context(
                    scenario.uid(), stage.uid(), block.uid(), 0),
            }
                .equal(1.0);
        srow.reserve(static_cast<std::size_t>(seg_count));
        for (const auto& zc : seg_cols) {
          srow[zc] = +1.0;
        }
        [[maybe_unused]] const auto idx = lp.add_row(std::move(srow));
      }
      for (int l = 0; l < lambda_count; ++l) {
        auto arow =
            SparseRow {
                .class_name = Line::class_name.full_name(),
                .constraint_name = loss_lambda_adj_constraint_name,
                .variable_uid = uid,
                .context = make_block_context(
                    scenario.uid(), stage.uid(), block.uid(), l),
            }
                .less_equal(0.0);
        arow[lambda_cols[static_cast<std::size_t>(l)]] = +1.0;
        if (l > 0) {
          arow[seg_cols[static_cast<std::size_t>(l - 1)]] = -1.0;
        }
        if (l < seg_count) {
          arow[seg_cols[static_cast<std::size_t>(l)]] = -1.0;
        }
        [[maybe_unused]] const auto idx = lp.add_row(std::move(arow));
      }
    } else {
      // SOS2 on the full lambda ladder.  Backends without SOS2 (HiGHS,
      // CBC, MindOpt) raise a structured error from
      // ``SolverBackend::add_sos2`` at ``load_flat`` time — never a
      // silent drop (``sos2_fallback = error``).
      lp.add_sos2(
          std::span<const ColIndex> {lambda_cols.data(), lambda_cols.size()});
    }
  } else {
    // ── Regimes (A) and (B): Segment-form L-secant ───────────────────
    //
    // L cols ``v_l ∈ [0, w]`` with ``w = fmax/L``, tied to ``|f|`` via
    // the two abs rows ``Σ v_l ≥ ±f``.  Chord ``ℓ ≤ Σ chord_slope_l ·
    // v_l`` with ``chord_slope_l = c·w·(2l−1)``.
    //
    // Regime B is OPT-IN: built only when ``loss_flow_abs_cost`` is set
    // (unset = default = no proxy, ``signed_footprint`` above).  The notes
    // below describe the opt-in form.
    //
    // A tiny cost on Σ v_l is REQUIRED for L > 1 to pin
    // ``Σ v_l = |f|`` at the LP optimum (the v distribution is then
    // LP-indifferent — the chord row is INACTIVE at the optimum, the
    // K-tangent lower bound binds first — but ``Σ v_l = |f|`` alone
    // keeps the chord bounded by the piecewise secant rather than
    // the loose constant ceiling).  On a two-sided single piece the
    // pin buys nothing but a toll of ``loss_flow_abs_cost`` per MWh
    // of |f| (sitting at the solvers' optimality tolerance, it made
    // CPLEX crossover push ``v`` onto |f| in thousands of line-blocks);
    // that is why the proxy is off unless the option is set.
    //
    // The pin is ``loss_flow_abs_cost`` (``Line`` / ``model_options``,
    // unset by default = no proxy; 0.001 $/MWh in real cost units is
    // 1e-6 in the LP after ``scale_objective = 1000``), NOT the user ε
    // — the user ``loss_thermal_cost`` lands on the LOSS column only (the
    // arbitrage guard; see the chord comment).  The pin value is a
    // KNOWN toll: at an optimum with ``Σ v_l = |f|`` its marginal is
    // the pin itself, so the LMP difference across the lossy line
    // shifts by at most ≈ ``loss_flow_abs_cost`` in the flow
    // direction.  It must stay ABOVE the solver dual tolerances after
    // ``scale_objective`` to be effective: the pre-option internal
    // constant 1e-6 $/MWh became 1e-9 in the LP (below every
    // solver's optimality tolerance, and it stretched the objective
    // range to 9 decades).  ``loss_flow_abs_cost = 1e-6`` reproduces
    // that legacy LP exactly; ``0`` keeps the proxy at zero cost; unset
    // (default) drops the proxy entirely.
    // Charging the user ε here (pre-2026-07 behaviour) turned it
    // into a transport toll of ε $/MWh per lossy line on ALL
    // legitimate flow — measured ≈0.8ε per lossy line crossed on
    // ieee_14b LMPs, +33% physical OPEX at ε=20 — while STILL not
    // closing the chord residual (that needs the loss-side
    // ε ≥ ½|π_sum|, cheap precisely because its incidence is
    // loss-scaled).  The cost is the set value as is (no longer gated
    // on ε > 0: setting the option is the explicit request).
    const auto& pin = config.loss_flow_abs_cost;
    const double v_cost = (pin.has_value() && *pin > 0.0)
        ? CostHelper::block_ecost(scenario, stage, block, *pin)
        : 0.0;

    // The 1-based segment index distinguishes the L columns
    // (``…flow_abs_l1`` / ``…flow_abs_l2`` / ….).
    const auto v_ctx_for = [&](int l) -> LpContext
    { return make_block_context(scenario.uid(), stage.uid(), block.uid(), l); };

    // Signed footprint (the default, any L): no ``v``, abs rows or ``v``
    // chord on any line.  Projected on ``(f, ℓ)`` the
    // proxy never cut anything, for ANY L: a feasible ``v`` exists iff
    // ``ℓ`` is above its lower envelope and below the chord at ``v_l = w``
    // for every ``l``, i.e. ``Σ_l c·w²·(2l−1) = c·w²·L² = c·F²`` (plus the
    // overflow secants, which telescope to ``c·fmax_phys²``) — exactly
    // ``ℓ``'s column bound.  Only a positive pin (opt-in
    // ``loss_flow_abs_cost``) made the ``Σ v_l = |f|`` corner
    // cost-preferred.
    // The secant rows go on ``±f`` as a row pair per piece; tangent rows
    // already sit on ``f``.  Past a decoupled envelope the same rows
    // continue on the overflow ladder up to the flow cap.  One-way without
    // overflow: ``|f| = s·f``, so the chord ``ℓ ≤ c·fmax·s·f`` sits on the flow
    // column.
    if (signed_footprint) {
      if (one_sided && n_over == 0 && !unbounded_tier) {
        auto ubrow =
            SparseRow {
                .class_name = Line::class_name.full_name(),
                .constraint_name = loss_link_constraint_name,
                .variable_uid = uid,
                .context = make_block_context(
                    scenario.uid(), stage.uid(), block.uid(), nseg + 1),
            }
                .greater_equal(0.0);
        ubrow[flow_col] =
            s_dir * k_loss * effective_fmax * config.loss_row_scale;
        ubrow[loss_col] = -config.loss_row_scale;
        [[maybe_unused]] const auto idx = lp.add_row(std::move(ubrow));
      }
    } else {
      std::vector<ColIndex> v_cols;
      v_cols.reserve(static_cast<std::size_t>(L));
      for (int l = 1; l <= L; ++l) {
        // Ordered-fill cap (``loss_segment_bound``): |f| ≤ fmax_phys puts at
        // most ``fmax_phys − b_{l−1}`` on v_l — bites only when a decoupled
        // envelope spreads the L segments past the flow cap.
        const double v_uppb = (config.segment_flow_cap && enforce_capacity)
            ? ordered_fill_cap(
                  seg_width, static_cast<double>(l - 1) * seg_width, fmax_phys)
            : seg_width;
        v_cols.push_back(lp.add_col({
            .lowb = 0.0,
            .uppb = v_uppb,
            .cost = v_cost,
            // Pin the Ruiz column scale (see ``flow_col``): the |f| abs column
            // sits in the same chord/tangent loss rows that otherwise inflate
            // its scaled bound far past the physical ``fmax``.
            .pin_scale = true,
            .class_name = Line::class_name.full_name(),
            .variable_name = LineLP::FlowAbsName,
            .variable_uid = uid,
            .context = v_ctx_for(l),
        }));
      }
      // FIRST segment col is the public ``f_abs_col`` (back-compat with
      // legacy L=1 tests; gives downstream code a hook to reach the
      // segment family on L > 1).
      result.f_abs_col = v_cols.front();

      // Overflow |f| columns past a decoupled envelope (see the
      // ``overflow_bp`` block above): ``u_j ∈ [0, b_j − b_{j−1}]``,
      // context index ``L + j`` (distinct from the inner ``v_l``).  They
      // join ``v_cols`` so the abs rows and the chord row below pick them
      // up; their chord slope is set from ``overflow_bp``.
      {
        double lo = effective_fmax;
        for (int j = 1; j <= n_over; ++j) {
          const double hi = overflow_bp[static_cast<std::size_t>(j - 1)];
          v_cols.push_back(lp.add_col({
              .lowb = 0.0,
              .uppb = hi - lo,
              // Overflow price (``overflow_unit_cost``): ``u_j`` carries
              // ``c·(b_{j−1}+b_j)`` MW of chord loss per MW, so burning
              // through an inflated ``u_j`` costs ``loss_overflow_cost``
              // per MWh; a genuine overload pays the same on its loss above
              // ``c·env²``.  Rising prices also fix the bottom-up fill.
              .cost = v_cost
                  + overflow_unit_cost(
                          config, scenario, stage, block, k_loss * (lo + hi)),
              .pin_scale = true,
              .class_name = Line::class_name.full_name(),
              .variable_name = LineLP::FlowAbsName,
              .variable_uid = uid,
              .context = make_block_context(
                  scenario.uid(), stage.uid(), block.uid(), L + j),
          }));
          lo = hi;
        }
        if (unbounded_tier) {
          v_cols.push_back(lp.add_col({
              .lowb = 0.0,
              .uppb = LinearProblem::DblMax,
              .cost = v_cost + over_cost,
              .pin_scale = true,
              .class_name = Line::class_name.full_name(),
              .variable_name = LineLP::FlowAbsName,
              .variable_uid = uid,
              .context = make_block_context(
                  scenario.uid(), stage.uid(), block.uid(), L + 1),
          }));
        }
      }

      // Helper: emit one abs row ``Σ v_l + flow_sign · f ≥ 0``.
      //   flow_sign = -1  ⇒  Σ v_l ≥ +f  (seg tag 1)
      //   flow_sign = +1  ⇒  Σ v_l ≥ −f  (seg tag 2)
      const auto emit_abs_row = [&](int seg_tag, double flow_sign)
      {
        auto row =
            SparseRow {
                .class_name = Line::class_name.full_name(),
                .constraint_name = flow_abs_constraint_name,
                .variable_uid = uid,
                .context = make_block_context(
                    scenario.uid(), stage.uid(), block.uid(), seg_tag),
            }
                .greater_equal(0.0);
        row.reserve(v_cols.size() + 1);
        for (const auto vc : v_cols) {
          row[vc] = +1.0;
        }
        row[flow_col] = flow_sign;
        [[maybe_unused]] const auto idx = lp.add_row(std::move(row));
      };
      if (one_sided) {
        // One-way: ``Σ v_l = s·f`` (exact |f|; no inflation of v past |f|).
        auto row =
            SparseRow {
                .class_name = Line::class_name.full_name(),
                .constraint_name = flow_abs_constraint_name,
                .variable_uid = uid,
                .context = make_block_context(
                    scenario.uid(), stage.uid(), block.uid(), 1),
            }
                .equal(0.0);
        row.reserve(v_cols.size() + 1);
        for (const auto vc : v_cols) {
          row[vc] = +1.0;
        }
        row[flow_col] = -s_dir;
        [[maybe_unused]] const auto idx = lp.add_row(std::move(row));
      } else {
        emit_abs_row(1, -1.0);  // Σ v_l ≥ +f
        emit_abs_row(2, +1.0);  // Σ v_l ≥ −f
      }
      abs_cols = v_cols;

      // Chord row: ℓ ≤ Σ chord_slope_l · v_l ⇔ Σ chord_slope_l · v_l − ℓ ≥ 0.
      // L = 1 reduces to the legacy ``ℓ ≤ (R·fmax/V²) · v`` chord
      // (chord_slope_1 = k_loss · fmax · 1 = k_loss · effective_fmax).
      // L > 1 emits the per-segment chord slopes
      //   chord_slope_l = k_loss · seg_width · (2l − 1)
      // matching the secant of the convex quadratic on
      // ``[(l−1)w, l·w]``.
      {
        auto ubrow =
            SparseRow {
                .class_name = Line::class_name.full_name(),
                .constraint_name = loss_link_constraint_name,
                .variable_uid = uid,
                .context = make_block_context(
                    scenario.uid(), stage.uid(), block.uid(), nseg + 1),
            }
                .greater_equal(0.0);
        ubrow.reserve(v_cols.size() + 1);
        for (int l = 1; l <= L; ++l) {
          const double chord_slope =
              k_loss * seg_width * static_cast<double>((2 * l) - 1);
          ubrow[v_cols[static_cast<std::size_t>(l - 1)]] =
              +chord_slope * config.loss_row_scale;
        }
        // Overflow columns: secant slope ``c·(b_{j−1} + b_j)``.
        double lo = effective_fmax;
        for (int j = 1; j <= n_over; ++j) {
          const double hi = overflow_bp[static_cast<std::size_t>(j - 1)];
          ubrow[v_cols[static_cast<std::size_t>(L + j - 1)]] =
              +k_loss * (lo + hi) * config.loss_row_scale;
          lo = hi;
        }
        if (unbounded_tier) {
          ubrow[v_cols.back()] = +over_slope * config.loss_row_scale;
        }
        ubrow[loss_col] = -config.loss_row_scale;
        [[maybe_unused]] const auto idx = lp.add_row(std::move(ubrow));
      }
    }  // regime B (opt-in |f| proxy)
  }

  // Finite cap past a decoupled envelope: the loss rows simply continue on
  // ``±f`` up to the cap and ``ℓ ≤ c·fmax_phys²``; no overflow tier, so no
  // ``loss_overflow_cost`` (ε on ``ℓ`` is the guard).  Unlimited line:
  // ``ℓ`` has no finite bound, so the loss above ``c·env²`` stays priced.
  if (signed_footprint && unbounded_tier) {
    add_loss_overflow_cost(lp,
                           config,
                           scenario,
                           stage,
                           block,
                           uid,
                           loss_col,
                           k_loss * effective_fmax * effective_fmax);
  }

  // ── K tangent inequalities ──────────────────────────────────────────
  // Tangent points: f_k = fmax · (2k − K − 1) / K, k = 1..K.
  // For K=5 / fmax=10: f_k ∈ {−8, −4, 0, +4, +8}.  Uniform spacing on
  // (−fmax, +fmax) excluding the endpoints (the col bound on ``ℓ``
  // already pins the quadratic at f = ±fmax).
  //
  // Row form (after row scaling ``s = loss_row_scale``):
  //   s · ℓ − 2 · s · k_loss · f_k · f ≥ −s · k_loss · f_k²
  // i.e. ``loss ≥ (2·R/V²)·f_k·f − (R/V²)·f_k²``.
  //
  // Per-tangent dropout (matches ``add_tangents`` / ``add_segments``):
  // if the slope coefficient ``2·k_loss·f_k`` lands below the pre-scale
  // or post-scale numerical noise floor, the row degenerates to
  // ``loss ≥ −k_loss·f_k² ≤ 0`` (always satisfied by ``loss ≥ 0``).
  // Stamping it just pollutes the coefficient-range statistics.
  //
  // Overflow tangents (decoupled envelope with headroom): extra points
  // ``±envelope`` and ``±b_j`` (``overflow_bp``), context index after
  // the chord row's ``K + 1``.  They keep ``ℓ`` on the quadratic past
  // the envelope instead of extrapolating the outermost inner tangent
  // linearly.
  //
  // ``tangent_points`` (``LineLossTangentPoints``) moves the inner
  // points: ``midpoint`` is the historical list above, ``rating`` /
  // ``minimax`` put ``m = ⌈K/2⌉`` points per direction at ``j·F/m`` /
  // ``j·F/(m + ½)`` (``ℓ ≥ 0`` is the free tangent at 0).  Under
  // ``rating`` the inner list already holds ``±envelope``, so the
  // overflow tier does not repeat them.
  //
  // ``pwl = secant`` replaces the whole tangent family, overflow
  // tangents included, by the secant rows of ``add_tsf_secant_rows``
  // (``tangent_points`` then stays empty).
  if (secant_lower) {
    add_tsf_secant_rows(lp,
                        config,
                        scenario,
                        stage,
                        block,
                        uid,
                        nseg,
                        k_loss,
                        secant_nodes,
                        overflow_bp,
                        abs_cols,
                        flow_col,
                        loss_col,
                        one_sided ? s_dir : 0.0,
                        secant_shift);
  }
  std::vector<double> tangent_points;
  if (!secant_lower) {
    tangent_points =
        tsf_tangent_points(effective_fmax, nseg, config.tangent_points);
  }
  tangent_points.reserve(tangent_points.size()
                         + (2 * static_cast<std::size_t>(n_over + 1)));
  if (!secant_lower && n_over > 0) {
    if (config.tangent_points != LineLossTangentPoints::rating) {
      tangent_points.push_back(-effective_fmax);
      tangent_points.push_back(+effective_fmax);
    }
    for (const double b : overflow_bp) {
      tangent_points.push_back(-b);
      tangent_points.push_back(+b);
    }
  } else if (!secant_lower && unbounded_tier
             && config.tangent_points != LineLossTangentPoints::rating)
  {
    // Unlimited line: the envelope tangents put ``ℓ`` on ``c·env²`` at
    // the envelope, the overflow column's chord slope continues them.
    tangent_points.push_back(-effective_fmax);
    tangent_points.push_back(+effective_fmax);
  }
  for (const auto [ti, f_k] : gtopt::compat::enumerate(tangent_points)) {
    const int k = static_cast<int>(ti) + 1;
    // Context index: inner tangents keep ``k = 1..K``; overflow ones
    // skip ``K + 1`` (the chord row).
    const int ctx_k = (k <= nseg) ? k : k + 1;
    // One-way: a tangent on the dead side is dominated by ``ℓ ≥ 0``
    // (its RHS ``2c·f_k·f − c·f_k²`` is negative for ``s·f ≥ 0``).
    if (one_sided && s_dir * f_k <= 0.0) {
      continue;
    }
    const double slope_coef = 2.0 * k_loss * f_k;
    const double scaled_slope = slope_coef * config.loss_row_scale;
    if (std::abs(slope_coef) < kLossCoeffTolerance
        || std::abs(scaled_slope) < kLossLpRowTolerance)
    {
      continue;
    }
    auto trow =
        SparseRow {
            .class_name = Line::class_name.full_name(),
            .constraint_name = loss_link_constraint_name,
            .variable_uid = uid,
            .context = make_block_context(
                scenario.uid(), stage.uid(), block.uid(), ctx_k),
        }
            .greater_equal(-k_loss * f_k * f_k * config.loss_row_scale);
    trow.reserve(2);
    trow[loss_col] = +config.loss_row_scale;
    trow[flow_col] = -scaled_slope;
    [[maybe_unused]] const auto idx = lp.add_row(std::move(trow));
  }

  // ── Capacity row (expandable lines only) ────────────────────────────
  // Two-sided capacity: ``capacity − |f| ≥ 0`` is non-linear, so we
  // express it via two one-sided rows ``capacity − f ≥ 0`` and
  // ``capacity + f ≥ 0`` reusing ``add_capacity_row`` for the +
  // direction and an inline mirror for the − direction.
  if (capacity_col) {
    // +direction: capacity_col − flow_col ≥ 0  (binds when f > 0)
    result.capp_row = add_capacity_row(lp,
                                       scenario,
                                       stage,
                                       block,
                                       LineLP::CapacitypName,
                                       uid,
                                       *capacity_col,
                                       flow_col);
    // −direction: capacity_col + flow_col ≥ 0  (binds when f < 0)
    auto neg_cap_row =
        SparseRow {
            .class_name = Line::class_name.full_name(),
            .constraint_name = LineLP::CapacitynName,
            .variable_uid = uid,
            .context =
                make_block_context(scenario.uid(), stage.uid(), block.uid()),
        }
            .greater_equal(0);
    neg_cap_row[*capacity_col] = 1;
    neg_cap_row[flow_col] = +1;
    result.capn_row = lp.add_row(std::move(neg_cap_row));
  }

  return result;
}

/// `add_piecewise` definition — see forward declaration above.
///
/// For every non-`tangent` layout (uniform / equal_error / midpoint)
/// we delegate to `add_bidirectional` to defuse the phantom-flow
/// arbitrage of the legacy single-direction formulation (see the
/// forward declaration's docstring for the empirical evidence on the
/// a large national test case).  The bidirectional structure prevents the LP
/// from inflating `fp + fn` to dump quadratic loss at a single
/// negative-LMP bus, because each direction's loss is paid at its
/// own direction's receiver.
///
/// The `tangent` layout is preserved on the legacy single-direction
/// shared-loss path (`add_piecewise_shared`): the tangent
/// inequalities reference both `fp_col` and `fn_col` symmetrically on
/// a single shared `loss_col`, and the outer-approximation math has
/// no obvious per-direction counterpart in the current code base.
/// The phantom-flow risk for tangent layout is bounded structurally:
/// the tangent rows enforce `loss ≥ 2 · k · t · (fp + fn) − k · t²`
/// (with the LP minimising `loss`), so inflating `fp + fn` can only
/// raise the binding tangent's lower bound on `loss`.  Combined with
/// the fact that `tangent` is currently a documented placeholder
/// (`add_tangents` is the only non-`add_segments` PWL path), the
/// single-direction route is acceptable for that mode.
BlockResult add_piecewise(const LossConfig& config,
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
                          bool enforce_capacity)
{
  if (config.pwl_layout == LinePwlLayout::tangent) {
    return add_piecewise_shared(config,
                                scenario,
                                stage,
                                block,
                                lp,
                                brow_a,
                                brow_b,
                                block_tmax_ab,
                                block_tmax_ba,
                                block_tcost,
                                capacity_col,
                                uid,
                                enforce_capacity);
  }
  return add_bidirectional(config,
                           scenario,
                           stage,
                           block,
                           lp,
                           brow_a,
                           brow_b,
                           block_tmax_ab,
                           block_tmax_ba,
                           block_tcost,
                           capacity_col,
                           uid,
                           enforce_capacity);
}

/// PLP-direct per-direction helper.
///
/// For one direction (positive: a=sending, b=receiving; negative:
/// a=receiving, b=sending) builds K segment cols + 1 aggregation col +
/// 1 linking row.  Each segment is stamped directly into the bus rows
/// with its per-segment loss factor λ_k baked into the coefficients
/// (PLP `genpdlin.f:107-164`).
///
/// Returns the per-segment column list for one direction (PLP-faithful):
///   - K segment columns, each bounded `[0, w = tmax/K]`
///   - Per-segment bus-balance stamps with allocation-aware loss factor
///     `λ_k = w · (2k−1) · R / V²` (PLP `genpdlin.f:107-114`).
///
/// **No aggregator column, no link row.**  The Kirchhoff (KVL) row stamps
/// each segment with `±x_τ` so the algebraic identity `Σ seg_k = |f|` is
/// recovered without an explicit equality row.  This is what halves the
/// row count vs the older `piecewise` mode, and matches PLP exactly.
///
/// Per-segment transmission cost: every segment carries the FULL per-MWh
/// line tcost (`tcost_k = block_tcost`).  Since `Σ_k seg_k = |f|`, the
/// charged cost is `Σ_k tcost · seg_k = tcost · |f|`, the same as the
/// aggregator-based modes (fp/fn columns carry `block_tcost`).  Dividing
/// by K here (pre-fix) charged only `tcost · |f| / K`.
/// @param lf_out  Out-param filled (cleared first) with the per-segment
///                physical loss factor `lf_k`, parallel to the returned
///                segment columns.  Used by `add_piecewise_direct` so
///                the output layer can reconstruct the exact
///                LP-consistent loss `Σ_k lf_k · seg_k_sol`.
[[nodiscard]] std::vector<ColIndex> add_direct_direction(
    const LossConfig& config,
    const ScenarioLP& scenario,
    const StageLP& stage,
    const BlockLP& block,
    LinearProblem& lp,
    SparseRow& sending_brow,
    SparseRow& receiving_brow,
    double block_tmax,
    double block_tcost,
    Uid uid,
    const DirLabels& labels,
    bool enforce_capacity,
    std::vector<double>& lf_out)
{
  lf_out.clear();
  if (block_tmax <= 0.0) {
    return {};
  }

  const int nseg = config.nseg;
  assert(nseg > 0 && "line_losses: nseg must be positive");
  // EL-symmetric envelope: PWL uses ``block_tmax`` regardless of
  // ``enforce_capacity``.  EL=0 releases only the per-segment upper
  // bound, keeping the loss coefficients identical to the EL=1 case
  // so flipping the EL value doesn't alter the PWL approximation.
  // See ``add_piecewise`` for the rationale.
  //
  // DECOUPLED ENVELOPE with headroom (``loss_envelope < block_tmax``,
  // cap enforced): the K segments cover ``[0, envelope]`` and the
  // geometric overflow ladder (``overflow_breakpoints``) covers
  // ``[envelope, block_tmax]`` with secant loss factors
  // ``c·(b_{j−1}+b_j)``, each priced at ``loss_overflow_cost`` per MWh of
  // the loss it carries (``overflow_unit_cost``) — otherwise a phantom
  // circulation over the full ``tmax`` is a free sink of ``2·c·tmax²``.
  // Σ widths = ``block_tmax``, so the flow cap is unchanged.  Without
  // headroom the legacy ``tmax``-anchored segments are kept.
  const std::vector<double> overflow_bp =
      (config.loss_envelope > 0.0 && enforce_capacity
       && !config.placeholder_cap)
      ? overflow_breakpoints(config.loss_envelope, block_tmax)
      : std::vector<double> {};
  // Unlimited line (no flow cap): the K segments cover the envelope and
  // ONE unbounded overflow segment past it carries the last segment's
  // loss factor, priced at ``loss_overflow_cost`` per MWh of loss (see
  // ``unlimited_overflow``).  Without it the segments were spread over
  // ``DblMax`` (non-finite loss factors).
  const bool unbounded_tier =
      unlimited_overflow(config, enforce_capacity, block_tmax);
  const double inner_envelope = (overflow_bp.empty() && !unbounded_tier)
      ? block_tmax
      : config.loss_envelope;
  const double seg_width = inner_envelope / nseg;
  const double seg_tcost = block_tcost;
  const double seg_uppb = enforce_capacity ? seg_width : LinearProblem::DblMax;

  std::vector<ColIndex> seg_cols;
  seg_cols.reserve(static_cast<size_t>(nseg) + overflow_bp.size());

  for (const auto k : iota_range(1, nseg + 1)) {
    const double lf_k = seg_width * config.resistance
        * static_cast<double>((2 * k) - 1) / config.V2;

    // Per-segment column upper bound (same shape as ``add_segments``).
    // When ``seg_uppb == DblMax`` (EL=0 unbounded flow) only the LAST
    // segment keeps ``DblMax`` so it absorbs flow past the envelope at
    // its steepest slope; segs 1..K−1 stay capped at ``seg_width`` so
    // the LP can't pack everything into seg_1 (lowest slope) and
    // under-charge the convex-quadratic loss.  See ``add_segments``
    // for the rationale.
    const bool overflow_segment =
        (k == nseg) && (seg_uppb >= LinearProblem::DblMax);
    const double col_uppb = overflow_segment ? LinearProblem::DblMax
                                             : std::min(seg_uppb, seg_width);

    const auto seg_col = lp.add_col({
        .lowb = 0,
        .uppb = col_uppb,
        .cost = seg_tcost,
        .class_name = Line::class_name.full_name(),
        .variable_name = labels.seg,
        .variable_uid = uid,
        .context =
            make_block_context(scenario.uid(), stage.uid(), block.uid(), k),
    });

    apply_linear_allocation(
        sending_brow, receiving_brow, seg_col, lf_k, config.allocation);
    seg_cols.push_back(seg_col);
    lf_out.push_back(lf_k);
  }

  {
    const double k_loss = quadratic_loss_coeff(config.resistance, config.V2);
    double lo = inner_envelope;
    int j = 0;
    for (const double hi : overflow_bp) {
      ++j;
      const double lf_j = k_loss * (lo + hi);
      const auto ocol = lp.add_col({
          .lowb = 0,
          .uppb = hi - lo,
          .cost = seg_tcost
              + overflow_unit_cost(config, scenario, stage, block, lf_j),
          .class_name = Line::class_name.full_name(),
          .variable_name = labels.seg,
          .variable_uid = uid,
          .context = make_block_context(
              scenario.uid(), stage.uid(), block.uid(), nseg + j),
      });
      apply_linear_allocation(
          sending_brow, receiving_brow, ocol, lf_j, config.allocation);
      seg_cols.push_back(ocol);
      lf_out.push_back(lf_j);
      lo = hi;
    }
    if (unbounded_tier) {
      const double lf_o = seg_width * config.resistance
          * static_cast<double>((2 * nseg) - 1) / config.V2;
      const auto ocol = lp.add_col({
          .lowb = 0,
          .uppb = LinearProblem::DblMax,
          .cost = seg_tcost
              + overflow_unit_cost(config, scenario, stage, block, lf_o),
          .class_name = Line::class_name.full_name(),
          .variable_name = labels.seg,
          .variable_uid = uid,
          .context = make_block_context(
              scenario.uid(), stage.uid(), block.uid(), nseg + 1),
      });
      apply_linear_allocation(
          sending_brow, receiving_brow, ocol, lf_o, config.allocation);
      seg_cols.push_back(ocol);
      lf_out.push_back(lf_o);
    }
  }

  return seg_cols;
}

/// PLP-direct piecewise-linear: no loss variables, no loss-tracking
/// rows, no aggregator columns, no link rows.  Per-segment bus
/// stamps encode the quadratic loss curve directly.  Requires no
/// capacity column.
///
/// Variables per block: 2·K segment cols (K positive + K negative).
/// Constraints per block: 0 extra rows (segments stamp directly into
///                        the existing sending/receiving bus-balance
///                        rows).
///
/// ⚠ Phantom-flow caveat: with no link row and no fp/fn aggregator,
/// the LP can have BOTH positive- and negative-direction segments
/// non-zero simultaneously.  In meshed networks with negative-LMP
/// receiving buses this is exploited to dump quadratic loss "for
/// free" at the cheap bus.  Use ``add_bidirectional`` (per-direction
/// loss column at each direction's OWN receiver) when phantom-flow
/// purity matters; ``piecewise_direct`` is only safe in networks
/// that never see negative LMPs at receiving buses.  See
/// ``LineLossesMode::piecewise_direct`` in include/gtopt/line_enums.hpp
/// for full discussion.
///
/// Ref: PLP Fortran `genpdlin.f` (GenPDLinA).
BlockResult add_piecewise_direct(const LossConfig& config,
                                 const ScenarioLP& scenario,
                                 const StageLP& stage,
                                 const BlockLP& block,
                                 LinearProblem& lp,
                                 SparseRow& brow_a,
                                 SparseRow& brow_b,
                                 double block_tmax_ab,
                                 double block_tmax_ba,
                                 double block_tcost,
                                 Uid uid,
                                 bool enforce_capacity)
{
  std::vector<double> seg_p_loss;
  auto seg_p_cols = add_direct_direction(config,
                                         scenario,
                                         stage,
                                         block,
                                         lp,
                                         brow_a,
                                         brow_b,
                                         block_tmax_ab,
                                         block_tcost,
                                         uid,
                                         positive_labels,
                                         enforce_capacity,
                                         seg_p_loss);

  std::vector<double> seg_n_loss;
  auto seg_n_cols = add_direct_direction(config,
                                         scenario,
                                         stage,
                                         block,
                                         lp,
                                         brow_b,
                                         brow_a,
                                         block_tmax_ba,
                                         block_tcost,
                                         uid,
                                         negative_labels,
                                         enforce_capacity,
                                         seg_n_loss);

  return {
      .fp_col = {},
      .fn_col = {},
      .fp_loss = {},
      .fn_loss = {},
      .lossp_col = {},
      .lossn_col = {},
      .capp_row = {},
      .capn_row = {},
      .seg_p_cols = std::move(seg_p_cols),
      .seg_n_cols = std::move(seg_n_cols),
      .seg_p_loss = std::move(seg_p_loss),
      .seg_n_loss = std::move(seg_n_loss),
      .flow_col = {},
      .f_abs_col = {},
      .thermalp_row = {},
      .thermaln_row = {},
  };
}

}  // namespace

// ─── Public PWL geometry wrappers (unit-test entry points) ─────────

SegGeom loss_segment_geometry(double envelope,
                              int nseg,
                              int k,
                              LinePwlLayout layout) noexcept
{
  return seg_geom(envelope, nseg, k, layout);
}

TangentGeom loss_tangent_geometry(double envelope,
                                  int nseg,
                                  int k,
                                  LinePwlLayout layout) noexcept
{
  // Documented as meaningful only for ``layout = tangent``; return
  // an all-zero struct otherwise so callers (typically unit tests)
  // can assert on the precondition without throwing.
  if (layout != LinePwlLayout::tangent || nseg <= 0 || k < 1 || k > nseg) {
    return {.touch_point = 0.0, .slope_coef = 0.0, .intercept_coef = 0.0};
  }
  const double t_k = envelope * static_cast<double>((2 * k) - 1)
      / (2.0 * static_cast<double>(nseg));
  return {
      .touch_point = t_k,
      .slope_coef = 2.0 * t_k,
      .intercept_coef = -t_k * t_k,
  };
}

// ─── tangent_signed_flow lower-bound geometry ──────────────────────

int tsf_pieces_per_direction(int nseg,
                             LineLossPwl pwl,
                             int nseg_secant) noexcept
{
  if (nseg < 1) {
    return 0;
  }
  const int m = (nseg + 1) / 2;
  const int L = std::max(1, nseg_secant);
  if (!tsf_uses_secant_rows(pwl) || L <= 1 || m % L == 0) {
    return m;
  }
  return ((m + L - 1) / L) * L;
}

std::vector<double> tsf_tangent_points(double envelope,
                                       int nseg,
                                       LineLossTangentPoints placement)
{
  std::vector<double> pts;
  if (nseg < 1 || !(envelope > 0.0)) {
    return pts;
  }
  if (placement == LineLossTangentPoints::midpoint) {
    pts.reserve(static_cast<std::size_t>(nseg));
    for (const auto k : iota_range(1, nseg + 1)) {
      pts.push_back(envelope * static_cast<double>((2 * k) - nseg - 1)
                    / static_cast<double>(nseg));
    }
    return pts;
  }
  const int m = (nseg + 1) / 2;
  const double step = (placement == LineLossTangentPoints::rating)
      ? envelope / static_cast<double>(m)
      : envelope / (static_cast<double>(m) + 0.5);
  pts.reserve(2 * static_cast<std::size_t>(m));
  for (int j = m; j >= 1; --j) {
    pts.push_back(-static_cast<double>(j) * step);
  }
  for (int j = 1; j <= m; ++j) {
    pts.push_back(static_cast<double>(j) * step);
  }
  // ``rating``: pin the outermost points to ``±envelope`` exactly.
  if (placement == LineLossTangentPoints::rating) {
    pts.front() = -envelope;
    pts.back() = +envelope;
  }
  return pts;
}

std::vector<double> tsf_secant_nodes(double envelope,
                                     int m,
                                     LineLossSecantNodes spacing)
{
  std::vector<double> nodes;
  if (m < 1 || !(envelope > 0.0)) {
    return nodes;
  }
  nodes.reserve(static_cast<std::size_t>(m) + 1);
  for (int j = 0; j < m; ++j) {
    if (spacing == LineLossSecantNodes::quadratic) {
      const double frac = static_cast<double>(j) / static_cast<double>(m);
      nodes.push_back(envelope * frac * frac);
    } else {
      // Historical expression (``envelope·j/m``), kept bit-for-bit.
      nodes.push_back(envelope * static_cast<double>(j)
                      / static_cast<double>(m));
    }
  }
  nodes.push_back(envelope);  // exact last node
  return nodes;
}

// ─── Adaptive per-line K allocation (cube-root rule) ───────────────

std::vector<int> compute_adaptive_loss_segments(
    std::span<const double> resistances,
    std::span<const double> peak_flows,
    const AdaptiveSegmentsOpts& opts)
{
  assert(resistances.size() == peak_flows.size());
  assert(opts.floor >= 1);
  assert(opts.ceiling >= opts.floor);

  const auto n = resistances.size();
  std::vector<int> K(n, 0);
  if (n == 0) {
    return K;
  }

  // Per-line peak loss L_max,i = R_i · f_max,i².  Lossless lines
  // (R ≤ 0 or fmax ≤ 0) keep K = 0 so the PWL builder can skip them.
  // Track total Σ L and Σ L^(1/3) on the lossy subset only.
  double L_total = 0.0;
  double S = 0.0;
  std::vector<double> L_cbrt(n, 0.0);
  for (std::size_t i = 0; i < n; ++i) {
    const double R = resistances[i];
    const double fmax = peak_flows[i];
    if (R > 0.0 && fmax > 0.0) {
      const double L = R * fmax * fmax;
      L_total += L;
      const double cb = std::cbrt(L);
      L_cbrt[i] = cb;
      S += cb;
    }
  }

  // No lossy lines → nothing to allocate.
  if (L_total <= 0.0) {
    return K;
  }

  // Uniform-K fallback: err_pct ≤ 0 means "don't try to be adaptive";
  // every lossy line gets the ceiling.  Matches the Python wrapper's
  // ``GTOPT_LOSS_ERROR_PCT=0`` contract.
  if (opts.err_pct <= 0.0) {
    for (std::size_t i = 0; i < n; ++i) {
      if (L_cbrt[i] > 0.0) {
        K[i] = opts.ceiling;
      }
    }
    return K;
  }

  // KKT cube-root rule:
  //   K_i ∝ L_i^(1/3) with constant c = √(S / (4·B)),  B = err_pct·Σ L.
  const double B = opts.err_pct * L_total;
  const double c = std::sqrt(S / (4.0 * B));
  for (std::size_t i = 0; i < n; ++i) {
    if (L_cbrt[i] > 0.0) {
      const double k_raw = c * L_cbrt[i];
      const auto k_int = static_cast<int>(std::ceil(k_raw));
      K[i] = std::clamp(k_int, opts.floor, opts.ceiling);
    }
  }
  return K;
}

// ─── Dynamic per-line PWL layout selection ─────────────────────────

std::vector<DynamicAssignment> compute_dynamic_loss_layout(
    std::span<const double> resistances,
    std::span<const double> peak_flows,
    const DynamicLayoutOpts& opts)
{
  assert(resistances.size() == peak_flows.size());
  assert(opts.floor >= 1);
  assert(opts.ceiling >= opts.floor);

  // Phase 1 — K via cube-root rule.  Reuse the existing function so
  // the two rules stay in lock-step: any improvement to the K
  // allocator flows through here automatically.
  const AdaptiveSegmentsOpts seg_opts {
      .err_pct = opts.err_pct,
      .floor = opts.floor,
      .ceiling = opts.ceiling,
  };
  const auto K =
      compute_adaptive_loss_segments(resistances, peak_flows, seg_opts);

  const auto n = resistances.size();
  std::vector<DynamicAssignment> out(n);
  for (std::size_t i = 0; i < n; ++i) {
    out[i] = {.K = K[i], .layout = LinePwlLayout::uniform};
  }

  // Uniform-K fallback: err_pct ≤ 0 means "don't try to be adaptive";
  // every lossy line gets the ceiling K with uniform layout.  Matches
  // ``compute_adaptive_loss_segments``'s behaviour and the Python
  // wrapper's ``GTOPT_LOSS_ERROR_PCT=0`` contract.
  if (opts.err_pct <= 0.0) {
    return out;
  }

  // Build the working set: index, L_max, K  for every lossy line.
  // Skip lossless (K == 0) — Phase 1 already marked them.
  struct Lossy
  {
    std::size_t idx;
    double L;
    int K;
  };
  std::vector<Lossy> lossy;
  lossy.reserve(n);
  double L_total = 0.0;
  for (std::size_t i = 0; i < n; ++i) {
    if (out[i].K > 0) {
      const double L = resistances[i] * peak_flows[i] * peak_flows[i];
      lossy.push_back({.idx = i, .L = L, .K = out[i].K});
      L_total += L;
    }
  }
  if (lossy.empty() || L_total <= 0.0) {
    return out;
  }

  const double budget = opts.err_pct * L_total;

  // ── Phase 1' — recompute K under the two-sided budget ────────────
  // The two-sided worst-case bound (Σ_uniform L/(4K²) ≤ budget AND
  // Σ_midpoint L/(4K²) ≤ budget) gives 2× total worst-case headroom
  // vs the unsigned single-sided budget the cube-root rule used in
  // ``compute_adaptive_loss_segments`` (Phase 1).  Re-run the cube-
  // root rule here with the effective ``2 × budget``: KKT gives
  //
  //     K_i = ⌈c · L_i^(1/3)⌉,  c = √(S / (4·2·budget))
  //         ≈ K_i_old / √2  ≈ 71 % of Phase 1's K
  //
  // — i.e. ~29 % fewer LP segments per line on the unclamped middle
  // band.  Measured 30 % Σ K savings on CEN PCP weekly at err_pct
  // = 0.01 default.  Floor / ceiling clamps still bound K.
  double S_dyn = 0.0;
  for (const auto& ln : lossy) {
    S_dyn += std::cbrt(ln.L);
  }
  const double B_dyn = 2.0 * budget;
  const double c_dyn = (B_dyn > 0.0) ? std::sqrt(S_dyn / (4.0 * B_dyn)) : 0.0;
  for (auto& ln : lossy) {
    const double k_raw = c_dyn * std::cbrt(ln.L);
    const int k = std::clamp(
        static_cast<int>(std::ceil(k_raw)), opts.floor, opts.ceiling);
    ln.K = k;
    out[ln.idx].K = k;
  }

  // Phase 2 — system-wide signed mean error, all-uniform initial.
  //   E_sys = Σ_uniform L_i / (6 K_i²)  −  Σ_midpoint L_i / (12 K_i²)
  double running = 0.0;
  double all_uniform_worst = 0.0;
  for (const auto& ln : lossy) {
    const double kk = static_cast<double>(ln.K) * static_cast<double>(ln.K);
    running += ln.L / (6.0 * kk);
    all_uniform_worst += ln.L / (4.0 * kk);
  }
  // Early return: all-uniform satisfies BOTH the mean budget AND the
  // one-sided worst-case budget (refined 2026-05-29 — without the
  // worst-case check the all-uniform path returned even when worst_uni
  // was over budget, violating the documented two-sided budget invariant).
  if (running <= budget && all_uniform_worst <= budget) {
    return out;
  }

  // Sort by mean-error contribution descending so the heaviest is
  // first.  ``L / K²`` is monotone in ``L_max,i / (6 K_i²)`` so it
  // gives the same ordering with one fewer division.
  std::ranges::sort(lossy,
                    [](const Lossy& a, const Lossy& b) noexcept
                    {
                      const auto ka = static_cast<double>(a.K);
                      const auto kb = static_cast<double>(b.K);
                      return (a.L / (ka * ka)) > (b.L / (kb * kb));
                    });

  // Two-sided worst-case tracking: each layout's error has a fixed
  // sign so the system-wide worst-case bound becomes
  //   Σ_uniform L/(4K²) ≤ budget  AND  Σ_midpoint L/(4K²) ≤ budget
  // (each side ≤ budget independently — see the Python
  // ``_apply_dynamic_loss_layout`` docstring for the full derivation).
  double worst_uni = all_uniform_worst;
  double worst_mid = 0.0;

  // Phase 2 — original mean-budget-driven flipping (unchanged contract;
  // pins the existing dynamic-mode tests).  Each flip subtracts its
  // worst-case contribution from worst_uni and adds it to worst_mid.
  for (const auto& ln : lossy) {
    if (std::abs(running) <= budget) {
      break;
    }
    const double contribution =
        ln.L / (4.0 * static_cast<double>(ln.K) * static_cast<double>(ln.K));
    const double next_running = running - contribution;
    if (std::abs(next_running) >= std::abs(running)) {
      // Flip would not help — current state is the local minimum.
      break;
    }
    out[ln.idx].layout = LinePwlLayout::midpoint;
    running = next_running;
    worst_uni -= contribution;
    worst_mid += contribution;
  }

  // Phase 2.5 — extra flips to balance worst-case across layouts so
  // Phase 1.5 below has uniform-side headroom for K reduction.  Only
  // flips that (a) don't burst the mean budget AND (b) strictly
  // reduce |worst_uni − worst_mid| are accepted.
  for (const auto& ln : lossy) {
    if (out[ln.idx].layout == LinePwlLayout::midpoint) {
      continue;
    }
    const double contribution =
        ln.L / (4.0 * static_cast<double>(ln.K) * static_cast<double>(ln.K));
    const double next_running = running - contribution;
    if (std::abs(next_running) > budget) {
      continue;  // would burst mean budget
    }
    const double old_imbalance = std::abs(worst_uni - worst_mid);
    const double new_imbalance =
        std::abs((worst_uni - contribution) - (worst_mid + contribution));
    if (new_imbalance >= old_imbalance) {
      continue;  // would not improve worst-case balance
    }
    out[ln.idx].layout = LinePwlLayout::midpoint;
    running = next_running;
    worst_uni -= contribution;
    worst_mid += contribution;
  }

  // ── Phase 1.5: try to reduce K on individual lines ───────────────
  // Two-sided worst-case bound (refined 2026-05-29): each layout's
  // error sign is fixed, so the signed system-wide error is bounded
  // by ``max(worst_uni, worst_mid) ≤ budget`` — i.e. each side
  // independently.  This gives ``2 × budget`` total worst-case
  // headroom vs the prior unsigned ``Σ_all L/(4K²) ≤ budget``
  // formulation.  Phase 1.5 exploits the headroom by reducing K_i
  // on the side that still has slack.
  //
  // Reductions only fire when both Phase 2 + Phase 2.5 left actual
  // headroom on one side — typically when the K distribution avoids
  // ceiling clamps.  On CEN-PCP-shape bundles where Phase 1's KKT
  // cube-root rule already lands within both sides' budgets, this is
  // a cheap no-op (the early-return catches the all-uniform case
  // above, and Phase 2/2.5 already balanced when needed).
  //
  // ``worst_uni`` and ``worst_mid`` are already maintained by the
  // Phase 2 + Phase 2.5 flipping loops above — reuse them as the
  // starting state for Phase 1.5.
  bool changed = true;
  while (changed) {
    changed = false;
    // Stable rebuild of the descending-K order each pass.
    std::vector<std::size_t> order(lossy.size());
    std::ranges::iota(order, std::size_t {0});
    std::ranges::sort(order,
                      [&](std::size_t a, std::size_t b) noexcept
                      { return out[lossy[a].idx].K > out[lossy[b].idx].K; });
    for (const auto pos : order) {
      const auto& ln = lossy[pos];
      auto& dst = out[ln.idx];
      const int k = dst.K;
      if (k <= opts.floor) {
        continue;
      }
      const int new_k = k - 1;
      const double new_kk =
          static_cast<double>(new_k) * static_cast<double>(new_k);
      const double old_kk = static_cast<double>(k) * static_cast<double>(k);
      const double delta_worst =
          (ln.L / (4.0 * new_kk)) - (ln.L / (4.0 * old_kk));
      // Per-side worst-case check: only the side this line lives on
      // grows; the other side is unchanged.
      if (dst.layout == LinePwlLayout::midpoint) {
        if (worst_mid + delta_worst > budget) {
          continue;  // negative-side budget would burst
        }
      } else {
        if (worst_uni + delta_worst > budget) {
          continue;  // positive-side budget would burst
        }
      }
      const double old_m = (dst.layout == LinePwlLayout::midpoint)
          ? (-ln.L / (12.0 * old_kk))
          : (+ln.L / (6.0 * old_kk));
      const double new_m = (dst.layout == LinePwlLayout::midpoint)
          ? (-ln.L / (12.0 * new_kk))
          : (+ln.L / (6.0 * new_kk));
      const double new_running = running - old_m + new_m;
      if (std::abs(new_running) > budget) {
        continue;  // mean budget would burst
      }
      // Commit
      dst.K = new_k;
      if (dst.layout == LinePwlLayout::midpoint) {
        worst_mid += delta_worst;
      } else {
        worst_uni += delta_worst;
      }
      running = new_running;
      changed = true;
    }
  }

  return out;
}

// ─── Thermal limit with losses ──────────────────────────────────────

double thermal_loss_share(const LossConfig& config) noexcept
{
  if (config.mode == LineLossesMode::none) {
    return 0.0;
  }
  switch (config.thermal_limit) {
    case LineThermalLimitMode::full:
      return 1.0;
    case LineThermalLimitMode::sending:
      if (config.mode == LineLossesMode::tangent_signed_flow) {
        return 0.5;
      }
      switch (config.allocation) {
        case LossAllocationMode::sender:
          return 1.0;
        case LossAllocationMode::split:
          return 0.5;
        case LossAllocationMode::receiver:
        default:
          return 0.0;
      }
    case LineThermalLimitMode::flow:
    default:
      return 0.0;
  }
}

std::vector<std::pair<ColIndex, double>> limit_terms(const LossConfig& config,
                                                     const BlockResult& result,
                                                     bool forward)
{
  const double a = thermal_loss_share(config);
  std::vector<std::pair<ColIndex, double>> terms;

  // ``piecewise_direct``: Σ_k (1 + a·lf_k)·seg_k.
  const auto& segs = forward ? result.seg_p_cols : result.seg_n_cols;
  if (!segs.empty()) {
    const auto& lfs = forward ? result.seg_p_loss : result.seg_n_loss;
    terms.reserve(segs.size());
    for (const auto [i, col] : gtopt::compat::enumerate(segs)) {
      const auto idx = static_cast<std::size_t>(i);
      const double lf = idx < lfs.size() ? lfs[idx] : 0.0;
      terms.emplace_back(col, 1.0 + (a * lf));
    }
    return terms;
  }

  // Signed flow (``tangent_signed_flow``): ±f + a·ℓ.
  if (result.flow_col) {
    terms.emplace_back(*result.flow_col, forward ? +1.0 : -1.0);
    if (a > 0.0 && result.lossp_col) {
      terms.emplace_back(*result.lossp_col, a);
    }
    return terms;
  }

  const auto flow = forward ? result.fp_col : result.fn_col;
  if (!flow) {
    return terms;
  }
  // ``linear``: the loss is λ·f on the flow column itself.
  const double lf = forward ? result.fp_loss : result.fn_loss;
  if (config.mode == LineLossesMode::linear) {
    terms.emplace_back(*flow, 1.0 + (a * lf));
    return terms;
  }
  terms.emplace_back(*flow, 1.0);
  // Per-direction loss column; the shared ``tangent`` layout has only
  // ``lossp_col``, which serves both directions.
  auto loss = result.lossp_col;
  if (!forward && result.lossn_col) {
    loss = result.lossn_col;
  }
  if (a > 0.0 && loss) {
    terms.emplace_back(*loss, a);
  }
  return terms;
}

namespace
{

/// Add one thermal-limit row ``Σ coef_j · col_j ≤ tmax``.
[[nodiscard]] RowIndex add_thermal_row(
    LinearProblem& lp,
    const ScenarioLP& scenario,
    const StageLP& stage,
    const BlockLP& block,
    std::string_view label,
    Uid uid,
    double tmax,
    std::span<const std::pair<ColIndex, double>> terms)
{
  auto row =
      SparseRow {
          .class_name = Line::class_name.full_name(),
          .constraint_name = label,
          .variable_uid = uid,
          .context =
              make_block_context(scenario.uid(), stage.uid(), block.uid()),
      }
          .less_equal(tmax);
  row.reserve(terms.size());
  for (const auto& [col, coef] : terms) {
    row[col] = coef;
  }
  return lp.add_row(std::move(row));
}

/// Apply ``line_thermal_limit_mode = sending | full`` to the columns one
/// ``add_*`` emitter produced for a block:
///
///   f_dir + a·ℓ_dir ≤ T_dir                      (each direction)
///   capacity − f_dir − a·ℓ_dir ≥ 0               (expandable lines)
///
/// with ``a`` from ``thermal_loss_share``.  Per mode:
///   * PWL modes with a per-direction loss column (``bidirectional``,
///     ``piecewise``): one row per direction on ``fp + a·loss_p``;
///   * shared-loss ``piecewise`` + ``tangent`` layout: the single loss
///     column ``ℓ`` serves both directions (``fp + a·ℓ``, ``fn + a·ℓ``);
///   * ``tangent_signed_flow``: ``+f + a·ℓ ≤ tmax_ab`` and
///     ``−f + a·ℓ ≤ tmax_ba`` on the signed flow column;
///   * ``piecewise_direct``: ``Σ_k (1 + a·lf_k)·seg_k ≤ T_dir``;
///   * ``linear``: the loss is ``λ·f``, so the row collapses to a tighter
///     flow bound ``f ≤ T_dir / (1 + a·λ)`` and capacity coefficient
///     ``−(1 + a·λ)`` — no row;
///   * ``none`` (and lossless lines): nothing.
/// Directions whose limit is not finite (``T ≥ DblMax``) get no row.
void apply_thermal_limit(const LossConfig& config,
                         const ScenarioLP& scenario,
                         const StageLP& stage,
                         const BlockLP& block,
                         LinearProblem& lp,
                         double block_tmax_ab,
                         double block_tmax_ba,
                         Uid uid,
                         BlockResult& result)
{
  const double a = thermal_loss_share(config);
  if (a <= 0.0 || config.mode == LineLossesMode::none) {
    return;
  }
  const auto finite = [](double t)
  { return t > 0.0 && t < LinearProblem::DblMax && std::isfinite(t); };

  // ``linear``: f + a·λ·f ≤ T  ⇔  f ≤ T / (1 + a·λ).
  if (config.mode == LineLossesMode::linear) {
    const auto tighten = [&](std::optional<ColIndex> col,
                             double lf,
                             double tmax,
                             std::optional<RowIndex> cap_row)
    {
      if (!col || lf <= 0.0) {
        return;
      }
      const double k = 1.0 + (a * lf);
      if (finite(tmax)) {
        lp.set_col_uppb(*col, std::min(lp.get_col_uppb(*col), tmax / k));
      }
      if (cap_row) {
        lp.set_coeff(*cap_row, *col, -k);
      }
    };
    tighten(result.fp_col, result.fp_loss, block_tmax_ab, result.capp_row);
    tighten(result.fn_col, result.fn_loss, block_tmax_ba, result.capn_row);
    return;
  }

  // ``piecewise_direct``: no flow / loss column, the segments carry both.
  if (config.mode == LineLossesMode::piecewise_direct) {
    const auto direct_row =
        [&](const std::vector<ColIndex>& segs,
            const std::vector<double>& lfs,
            double tmax,
            std::string_view label) -> std::optional<RowIndex>
    {
      if (segs.empty() || !finite(tmax)) {
        return std::nullopt;
      }
      std::vector<std::pair<ColIndex, double>> terms;
      terms.reserve(segs.size());
      for (const auto [i, col] : gtopt::compat::enumerate(segs)) {
        const auto idx = static_cast<std::size_t>(i);
        const double lf = idx < lfs.size() ? lfs[idx] : 0.0;
        terms.emplace_back(col, 1.0 + (a * lf));
      }
      return add_thermal_row(
          lp, scenario, stage, block, label, uid, tmax, terms);
    };
    result.thermalp_row = direct_row(result.seg_p_cols,
                                     result.seg_p_loss,
                                     block_tmax_ab,
                                     LineLP::ThermalpName);
    result.thermaln_row = direct_row(result.seg_n_cols,
                                     result.seg_n_loss,
                                     block_tmax_ba,
                                     LineLP::ThermalnName);
    return;
  }

  // Signed flow (``tangent_signed_flow``): ±f + a·ℓ ≤ T_dir.
  if (result.flow_col) {
    if (!result.lossp_col) {
      return;
    }
    const auto f = *result.flow_col;
    const auto l = *result.lossp_col;
    if (finite(block_tmax_ab)) {
      const std::array terms {std::pair {f, +1.0}, std::pair {l, a}};
      result.thermalp_row = add_thermal_row(lp,
                                            scenario,
                                            stage,
                                            block,
                                            LineLP::ThermalpName,
                                            uid,
                                            block_tmax_ab,
                                            terms);
    }
    if (finite(block_tmax_ba)) {
      const std::array terms {std::pair {f, -1.0}, std::pair {l, a}};
      result.thermaln_row = add_thermal_row(lp,
                                            scenario,
                                            stage,
                                            block,
                                            LineLP::ThermalnName,
                                            uid,
                                            block_tmax_ba,
                                            terms);
    }
    if (result.capp_row) {
      lp.set_coeff(*result.capp_row, l, -a);
    }
    if (result.capn_row) {
      lp.set_coeff(*result.capn_row, l, -a);
    }
    return;
  }

  // Directional flow + loss columns (``bidirectional`` / ``piecewise``;
  // the shared-loss ``tangent`` layout has only ``lossp_col``, which then
  // serves both directions).
  const auto dir_limit = [&](std::optional<ColIndex> flow,
                             std::optional<ColIndex> loss,
                             double tmax,
                             std::optional<RowIndex> cap_row,
                             std::string_view label) -> std::optional<RowIndex>
  {
    if (!flow || !loss) {
      return std::nullopt;
    }
    if (cap_row) {
      lp.set_coeff(*cap_row, *loss, -a);
    }
    if (!finite(tmax)) {
      return std::nullopt;
    }
    const std::array terms {std::pair {*flow, 1.0}, std::pair {*loss, a}};
    return add_thermal_row(lp, scenario, stage, block, label, uid, tmax, terms);
  };
  const auto lossn = result.lossn_col ? result.lossn_col : result.lossp_col;
  result.thermalp_row = dir_limit(result.fp_col,
                                  result.lossp_col,
                                  block_tmax_ab,
                                  result.capp_row,
                                  LineLP::ThermalpName);
  result.thermaln_row = dir_limit(result.fn_col,
                                  lossn,
                                  block_tmax_ba,
                                  result.capn_row,
                                  LineLP::ThermalnName);
}

}  // namespace

// ─── Dispatcher ─────────────────────────────────────────────────────

namespace
{

BlockResult dispatch_block(const LossConfig& config,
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
                           bool enforce_capacity)
{
  // ``nseg <= 0`` is a degenerate PWL configuration (no segments to
  // approximate the quadratic).  Rather than asserting deep in the
  // per-mode implementations, dispatch to the lossless ``none``
  // formulation so the LP stays well-formed: directional flow
  // variables get created, capacity is enforced as usual, but no
  // loss column or PWL row is added.  Matches the semantic that
  // "zero PWL segments → no loss approximation".  PWL-required
  // modes (``piecewise`` / ``bidirectional`` / ``piecewise_direct``)
  // share this fallback so the caller can pass ``nseg = 0`` without
  // tripping the per-mode ``assert(nseg > 0)``.
  const bool envelope_mode = config.mode == LineLossesMode::piecewise
      || config.mode == LineLossesMode::bidirectional
      || config.mode == LineLossesMode::piecewise_direct
      || config.mode == LineLossesMode::tangent_signed_flow;
  // An unrated line (no ``tmax`` / capacity: the block cap is
  // ``DblMax``) without an explicit ``loss_envelope`` has no finite
  // range to spread the PWL over: ``width = DblMax / K`` overflows the
  // segment slopes to ``inf`` and the per-line row scale to 0, stamping
  // ``NaN`` loss coefficients that each solver reads differently (CPLEX
  // and HiGHS then return different "optimal" objectives).  ``LineLP``
  // normally gives such a line the physical range of the system as its
  // envelope; only when that is undefined (no
  // generator capacity, no demand) does it get here.  Model it lossless
  // and say so; rate it or set ``loss_envelope`` to keep its losses.
  const auto unbounded = [](double cap)
  { return !std::isfinite(cap) || cap >= LinearProblem::DblMax; };
  const bool no_envelope = envelope_mode && config.nseg > 0
      && !(config.loss_envelope > 0.0)
      && (unbounded(block_tmax_ab) || unbounded(block_tmax_ba));
  if (no_envelope) {
    static WarnOnceFlag warned_unrated;
    warn_once(warned_unrated,
              "line_losses: line uid {} has resistance but no flow rating "
              "(tmax/capacity) nor loss_envelope; its losses are not "
              "modelled.  Set tmax or loss_envelope to keep them.",
              uid);
  }
  if (no_envelope || (config.nseg <= 0 && envelope_mode)) {
    return add_none(scenario,
                    stage,
                    block,
                    lp,
                    brow_a,
                    brow_b,
                    block_tmax_ab,
                    block_tmax_ba,
                    block_tcost,
                    capacity_col,
                    uid,
                    enforce_capacity);
  }
  switch (config.mode) {
    case LineLossesMode::none:
      return add_none(scenario,
                      stage,
                      block,
                      lp,
                      brow_a,
                      brow_b,
                      block_tmax_ab,
                      block_tmax_ba,
                      block_tcost,
                      capacity_col,
                      uid,
                      enforce_capacity);

    case LineLossesMode::linear:
      return add_linear(config,
                        scenario,
                        stage,
                        block,
                        lp,
                        brow_a,
                        brow_b,
                        block_tmax_ab,
                        block_tmax_ba,
                        block_tcost,
                        capacity_col,
                        uid,
                        enforce_capacity);

    case LineLossesMode::piecewise:
      return add_piecewise(config,
                           scenario,
                           stage,
                           block,
                           lp,
                           brow_a,
                           brow_b,
                           block_tmax_ab,
                           block_tmax_ba,
                           block_tcost,
                           capacity_col,
                           uid,
                           enforce_capacity);

    case LineLossesMode::bidirectional:
      return add_bidirectional(config,
                               scenario,
                               stage,
                               block,
                               lp,
                               brow_a,
                               brow_b,
                               block_tmax_ab,
                               block_tmax_ba,
                               block_tcost,
                               capacity_col,
                               uid,
                               enforce_capacity);

    case LineLossesMode::piecewise_direct:
      // `resolve_mode` demotes direct + expansion to `piecewise`,
      // so capacity_col must be empty here.  This is a **hard**
      // contract — if a future code path bypasses `resolve_mode`
      // and reaches `piecewise_direct` with `capacity_col` set,
      // the segments would be created without any capacity row to
      // constrain them, silently producing a model where flow can
      // exceed line capacity.  The Release build compiles asserts
      // out, so the prior `assert(!capacity_col, ...)` would have
      // missed it.  Promote to a runtime check that survives
      // -DNDEBUG.
      if (capacity_col) [[unlikely]] {
        SPDLOG_CRITICAL(
            "line_losses: piecewise_direct dispatcher reached with "
            "capacity_col (line uid={}); resolve_mode demotion was "
            "bypassed.  Aborting to avoid silently producing an "
            "unconstrained-capacity LP.",
            uid);
        flush_default_logger_best_effort();
        std::abort();
      }
      return add_piecewise_direct(config,
                                  scenario,
                                  stage,
                                  block,
                                  lp,
                                  brow_a,
                                  brow_b,
                                  block_tmax_ab,
                                  block_tmax_ba,
                                  block_tcost,
                                  uid,
                                  enforce_capacity);

    case LineLossesMode::tangent_signed_flow:
      return add_tangent_signed_flow(config,
                                     scenario,
                                     stage,
                                     block,
                                     lp,
                                     brow_a,
                                     brow_b,
                                     block_tmax_ab,
                                     block_tmax_ba,
                                     block_tcost,
                                     capacity_col,
                                     uid,
                                     enforce_capacity);

    default:
      return add_none(scenario,
                      stage,
                      block,
                      lp,
                      brow_a,
                      brow_b,
                      block_tmax_ab,
                      block_tmax_ba,
                      block_tcost,
                      capacity_col,
                      uid,
                      enforce_capacity);
  }
}

}  // namespace

BlockResult add_block(const LossConfig& config,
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
                      bool enforce_capacity)
{
  auto result = dispatch_block(config,
                               scenario,
                               stage,
                               block,
                               lp,
                               brow_a,
                               brow_b,
                               block_tmax_ab,
                               block_tmax_ba,
                               block_tcost,
                               capacity_col,
                               uid,
                               enforce_capacity);
  // The thermal limit is a flow cap: only meaningful while the cap is
  // enforced (``LineLP`` always enforces it).
  if (enforce_capacity) {
    apply_thermal_limit(config,
                        scenario,
                        stage,
                        block,
                        lp,
                        block_tmax_ab,
                        block_tmax_ba,
                        uid,
                        result);
  }
  return result;
}

}  // namespace gtopt::line_losses
