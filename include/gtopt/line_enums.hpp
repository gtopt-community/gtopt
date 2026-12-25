/**
 * @file      line_enums.hpp
 * @brief     Enumerations for transmission line configuration
 * @date      2026-03-30
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#pragma once

#include <cmath>
#include <cstdint>
#include <optional>

#include <gtopt/enum_option.hpp>

namespace gtopt
{

// ─── LossAllocationMode ──────────────────────────────────────────────

/**
 * @brief How transmission losses are allocated between sender and
 *        receiver buses in the nodal power balance equation.
 *
 * The total loss is always `λ·f` (conserving energy).  The allocation
 * determines which bus "absorbs" the loss in the KCL equation via
 * emission (PerdEms) and reception (PerdRec) fractions where
 * PerdEms + PerdRec = 1:
 *
 * - `receiver` (0, default): sender = −f, receiver = +(1 − λ)f.
 *   PerdEms=0, PerdRec=1.
 * - `sender` (1): sender = −(1 + λ)f, receiver = +f.
 *   PerdEms=1, PerdRec=0.  (PLP FPerdLin = 'E')
 * - `split` (2): sender = −(1 + λ/2)f, receiver = +(1 − λ/2)f.
 *   PerdEms=0.5, PerdRec=0.5.  (PLP FPerdLin = 'M')
 */
enum class LossAllocationMode : uint8_t
{
  receiver = 0,  ///< 100% losses at receiving bus (default)
  sender = 1,  ///< 100% losses at sending bus (PLP 'E')
  split = 2,  ///< 50/50 between sender and receiver (PLP 'M')
};

inline constexpr auto loss_allocation_mode_entries =
    std::to_array<EnumEntry<LossAllocationMode>>({
        {.name = "receiver", .value = LossAllocationMode::receiver},
        {.name = "sender", .value = LossAllocationMode::sender},
        {.name = "split", .value = LossAllocationMode::split},
    });

[[nodiscard]] constexpr auto enum_entries(LossAllocationMode /*tag*/) noexcept
{
  return std::span {loss_allocation_mode_entries};
}

// ─── LineThermalLimitMode ────────────────────────────────────────────

/**
 * @brief How a line's thermal limit interacts with its loss variable.
 *
 * The thermal limit `T_dir` of one flow direction is `tmax_ab` /
 * `tmax_ba` (and, on expandable lines, the installed capacity).  With
 * losses the power entering the line at the sending bus and the power
 * leaving it at the receiving bus differ by the loss `ℓ_dir`; which of
 * them the limit applies to is what this mode selects:
 *
 * - `flow` (0, default): the limit bounds the flow variable only,
 *   `f_dir ≤ T_dir` (column bound / capacity row).  No extra row.
 *   Historical behaviour.  Under the default `receiver` loss allocation
 *   the flow variable already IS the sending-end power, so this is the
 *   physical sending-end limit there.
 * - `sending` (1): the SENDING-END power stays within the limit,
 *   `f_dir + a_s·ℓ_dir ≤ T_dir`, with `a_s` the share of the loss that
 *   `loss_allocation_mode` books at the sending bus (`receiver` 0,
 *   `split` ½, `sender` 1; `tangent_signed_flow` always books ½).
 *   Exactly the physical limit on the larger (sending) end of the line
 *   whatever the allocation; a no-op under `receiver` allocation.
 * - `full` (2): flow plus the WHOLE loss stays within the limit,
 *   `f_dir + ℓ_dir ≤ T_dir`.  Allocation-independent and the most
 *   conservative variant (equals `sending` under `sender` allocation).
 *
 * The extra rows only apply to modes with a loss term (`linear`
 * tightens the flow bound / capacity-row coefficient to `1 + a·λ`,
 * the PWL modes add one row per direction and block, `none` is
 * unaffected).  Resolution: per-line `Line.line_thermal_limit_mode`,
 * else `model_options.line_thermal_limit_mode`, else `flow`.
 */
enum class LineThermalLimitMode : uint8_t
{
  flow = 0,  ///< limit on the flow variable only (default)
  sending = 1,  ///< limit on the sending-end power f + a_s·ℓ
  full = 2,  ///< limit on f + ℓ (whole loss)
};

inline constexpr auto line_thermal_limit_mode_entries =
    std::to_array<EnumEntry<LineThermalLimitMode>>({
        {.name = "flow", .value = LineThermalLimitMode::flow},
        {.name = "sending", .value = LineThermalLimitMode::sending},
        {.name = "full", .value = LineThermalLimitMode::full},
    });

[[nodiscard]] constexpr auto enum_entries(LineThermalLimitMode /*tag*/) noexcept
{
  return std::span {line_thermal_limit_mode_entries};
}

// ─── UnlimitedLineLosses ─────────────────────────────────────────────

/**
 * @brief Loss model of an UNLIMITED line: no flow cap (``tmax`` /
 *        capacity unset) or a placeholder cap (at or above
 *        `line_losses::tmax_placeholder`, e.g. PLP's 9999 / 99999).
 *
 * "If you don't care about the limit, why care about the losses": a
 * loss model needs a physical flow range, and an unlimited line has
 * none.  Lines with an explicit ``Line.loss_envelope`` (a declared
 * range) and expandable lines (their range is the installed capacity)
 * are never unlimited.
 *
 * - `none` (0, default): the line is built LOSSLESS, whatever its loss
 *   mode, as ONE free signed flow column (no fp/fn pair, so no
 *   circulating flow), exactly like `line_losses_mode = none`.
 * - `tangent_signed_flow` (1): the losses are kept with the
 *   `tangent_signed_flow` model (single signed flow column: phantom
 *   flow impossible) over the physical range of the system
 *   (`line_losses::physical_loss_range`), plus the unbounded overflow
 *   tier priced at `loss_overflow_cost`.  The loss model proven
 *   without a cap by `test_unlimited_capacity_matrix.cpp`.
 * - `keep` (2): the historical behaviour (before 2026-12): the line's
 * own loss mode over the physical range. Not every
 *   mode is phantom-loss-free there (see the matrix test).
 *
 * Resolution: ``model_options.unlimited_line_losses``, else `none`.
 */
enum class UnlimitedLineLosses : uint8_t
{
  none = 0,  ///< unlimited lines are lossless (default)
  tangent_signed_flow = 1,  ///< losses via tangent_signed_flow
  keep = 2,  ///< the line's own loss mode (historical)
};

inline constexpr auto unlimited_line_losses_entries =
    std::to_array<EnumEntry<UnlimitedLineLosses>>({
        {.name = "none", .value = UnlimitedLineLosses::none},
        {.name = "tangent_signed_flow",
         .value = UnlimitedLineLosses::tangent_signed_flow},
        {.name = "keep", .value = UnlimitedLineLosses::keep},
    });

[[nodiscard]] constexpr auto enum_entries(UnlimitedLineLosses /*tag*/) noexcept
{
  return std::span {unlimited_line_losses_entries};
}

// ─── LineLossPwl ──────────────────────────────────────────────

/**
 * @brief PWL shape of the `tangent_signed_flow` loss rows
 *        (`line_losses_pwl`; formerly `line_losses_lower_bound`).
 *
 * `tangent_signed_flow` bounds the loss `ℓ` of a line from above by a
 * chord on the |f| proxy `v` and from below by K rows, K =
 * `loss_segments` counted over the WHOLE signed range `[−F, +F]`
 * (K = 8 means 4 pieces per flow direction).  Both shapes are stamped as
 * `ℓ ≥ …` rows and, since `ℓ` is minimized, `ℓ` equals the chosen PWL;
 * only `tangent` is a lower bound of the physics `c·f²`:
 *
 * - `tangent` (0, default): outer approximation.  K tangents
 *   `ℓ ≥ 2c·t_k·f − c·t_k²` at `t_k = F·(2k − K − 1)/K` (placement:
 *   `line_losses_tangent_points`).  The max of the tangents lies BELOW
 *   `c·f²`: it underestimates by at most `c·(F/K)²` and is not exact at
 *   `0` (even K) nor at `±F`.  Historical LP, unchanged.
 * - `secant` (1): inner approximation.  Per direction `m = ⌈K/2⌉`
 *   equal pieces of `[0, F]` with nodes `x_j = j·F/m` and rows
 *   `ℓ ≥ c·(x_{j−1} + x_j)·v − c·x_{j−1}·x_j`, j = 1..m: the lines
 *   through consecutive nodes of `c·v²`, whose max is the convex
 *   secant PWL.  It overestimates by at most `c·F²/(4m²)` (at the piece
 *   midpoints) and is exact at `0`, at the nodes and at the rating `F`.
 * - `centered` (2): the `secant` rows shifted down by `c·w_j²/8`,
 *   `w_j` the width of piece j (`w = F/m` on the uniform inner
 *   pieces): `ℓ ≥ c·(x_{j−1} + x_j)·v − c·x_{j−1}·x_j − c·w_j²/8`.
 *   With the `ℓ ≥ 0` floor it stays exact at `0`; elsewhere the error
 *   equi-oscillates at `±c·w²/8 = ±c·F²/(8m²)` (over at the piece
 *   midpoints, under at the nodes and at `F`), half the bound of
 *   `secant` or of the `midpoint` tangents.  Same rows and columns as
 *   `secant`.  Shifting by `c·w²/4` would give exactly the midpoint
 *   tangents; `c·w²/8` is the minimax in absolute error.
 * - `mean_value` (3): the `secant` rows shifted down by `c·w_j²/6`,
 *   the least-squares (mean-value, L2) line of `c·f²` on each piece:
 *   `ℓ ≥ c·(x_{j−1} + x_j)·|f| − c·x_{j−1}·x_j − c·w_j²/6`.  Zero mean
 *   error for flows spread uniformly inside a piece (the centred shift
 *   keeps a bias of `+c·w²/24` per piece); the error lies in
 *   `[−c·w²/6, +c·w²/12]` on each piece: the PWL falls BELOW `c·f²`
 *   near the nodes (by up to `c·w²/6`, at the node itself, and at `F`)
 *   and lies above it by up to `c·w²/12` at the piece midpoints (an
 *   inner/outer mix, neither bound holds).  `ℓ ≥ 0` keeps it exact at
 *   `0`.  The pieces always sit on the signed flow `f` as a `±f` row
 *   pair (one-way lines: `s·f`): no |f| proxy `v`, chord or SOS2 λ
 *   ladder (`loss_secant_segments` / `loss_use_sos2` are ignored), and
 *   the loss column's only upper limit is its bound `c·F²`.
 *   With `line_losses_secant_nodes = quadratic` this is the "P2L" layout.
 *
 * Resolution: per-line `Line.line_losses_pwl`, else
 * `model_options.line_losses_pwl`, else `tangent`.  Only
 * `tangent_signed_flow` reads it.  The breakpoints of the
 * secant-family shapes come from `LineLossSecantNodes`.
 */
enum class LineLossPwl : uint8_t
{
  tangent = 0,  ///< K tangent rows (underestimate; default)
  secant = 1,  ///< ⌈K/2⌉ secant rows per direction (overestimate)
  centered = 2,  ///< secants shifted down by c·w²/8 (± c·w²/8 error)
  mean_value = 3,  ///< secants shifted down by c·w²/6 (zero mean error)
};

inline constexpr auto line_loss_pwl_entries =
    std::to_array<EnumEntry<LineLossPwl>>({
        {.name = "tangent", .value = LineLossPwl::tangent},
        {.name = "secant", .value = LineLossPwl::secant},
        {.name = "centered", .value = LineLossPwl::centered},
        {.name = "mean_value", .value = LineLossPwl::mean_value},
    });

[[nodiscard]] constexpr auto enum_entries(LineLossPwl /*tag*/) noexcept
{
  return std::span {line_loss_pwl_entries};
}

/// Downward shift of a `tangent_signed_flow` secant row, in units of
/// `c·w²` for a piece of width `w`: 0 for `secant`, 1/8 for `centered`
/// (the minimax shift), 1/6 for `mean_value` (the least-squares shift),
/// unused for `tangent`.
[[nodiscard]] constexpr double tsf_secant_shift(LineLossPwl pwl) noexcept
{
  if (pwl == LineLossPwl::centered) {
    return 0.125;
  }
  return pwl == LineLossPwl::mean_value ? 1.0 / 6.0 : 0.0;
}

/// True when `pwl` stamps secant-family rows (`secant`, `centered` or
/// `mean_value`) instead of the K tangents.
[[nodiscard]] constexpr bool tsf_uses_secant_rows(LineLossPwl pwl) noexcept
{
  return pwl == LineLossPwl::secant || pwl == LineLossPwl::centered
      || pwl == LineLossPwl::mean_value;
}

/// True when `pwl` uses the strict signed-flow footprint: the pieces on
/// `±f` only, no |f| proxy, chord or λ ladder, the loss column bound as
/// the only upper limit (`mean_value`).
[[nodiscard]] constexpr bool tsf_signed_flow_only(LineLossPwl pwl) noexcept
{
  return pwl == LineLossPwl::mean_value;
}

// ─── LineLossSecantNodes ─────────────────────────────────────────────

/**
 * @brief Breakpoints of the `tangent_signed_flow` secant-family pieces
 *        (`line_losses_secant_nodes`).  Applies to `line_losses_pwl =
 *        secant | centered | mean_value`; ignored under `tangent`.
 *
 * Per direction `m = ⌈K/2⌉` pieces of `[0, F]` (K = `loss_segments`):
 *
 * - `uniform` (0, default): `x_j = j·F/m`.  Historical LP, unchanged.
 * - `quadratic` (1): `x_j = F·(j/m)²`, piece widths growing linearly
 *   `w_j = F·(2j − 1)/m²`.  Narrow pieces near zero flow, where most
 *   line-hours sit, so the per-piece error `∝ c·w_j²` is small where the
 *   flows are; the last piece is `(2m − 1)/m` times as wide as a uniform
 *   one.  With `mean_value` this is the "P2L" layout.
 *
 * Resolution: per-line `Line.line_losses_secant_nodes`, else
 * `model_options.line_losses_secant_nodes`, else `uniform`.
 */
enum class LineLossSecantNodes : uint8_t
{
  uniform = 0,  ///< x_j = j·F/m (default)
  quadratic = 1,  ///< x_j = F·(j/m)²: narrow pieces near zero flow
};

inline constexpr auto line_loss_secant_nodes_entries =
    std::to_array<EnumEntry<LineLossSecantNodes>>({
        {.name = "uniform", .value = LineLossSecantNodes::uniform},
        {.name = "quadratic", .value = LineLossSecantNodes::quadratic},
    });

[[nodiscard]] constexpr auto enum_entries(LineLossSecantNodes /*tag*/) noexcept
{
  return std::span {line_loss_secant_nodes_entries};
}

// ─── LineLossTangentPoints ───────────────────────────────────────────

/**
 * @brief Tangent points of the `tangent_signed_flow` tangent PWL.
 *        Applies only with `line_losses_pwl = tangent`; ignored under
 *        `secant`.
 *
 * `ℓ ≥ 0` already is the tangent of `c·f²` at `f = 0`, so a placement
 * that leaves 0 out gets that tangent for free.  With K =
 * `loss_segments` (whole signed range) and `m = ⌈K/2⌉` points per
 * direction on `[0, F]`:
 *
 * - `midpoint` (0, default): `t_k = F·(2k − K − 1)/K`, k = 1..K (per
 *   direction `(2j − 1)·F/(2m)` for even K).  Max underestimate
 *   `c·(F/K)²`, also at `F`.  Historical LP, unchanged.
 * - `rating` (1): `t_j = ±j·F/m`, j = 1..m.  Exact at 0 (the free
 *   tangent) and at the rating `F`, where congested lines sit; max
 *   underestimate `c·(F/(2m))²` (same as `midpoint` for even K).
 * - `minimax` (2): `t_j = ±j·F/(m + ½)`, j = 1..m.  Together with the
 *   free tangent at 0 the error equi-oscillates: max underestimate
 *   `c·F²/(2m + 1)²` at every tangent intersection and at `F`
 *   (K = 8: 1/81 of `c·F²` vs 1/64; K = 16: 1/289 vs 1/256).
 *
 * Resolution: per-line `Line.line_losses_tangent_points`, else
 * `model_options.line_losses_tangent_points`, else `midpoint`.
 */
enum class LineLossTangentPoints : uint8_t
{
  midpoint = 0,  ///< t_k = F·(2k − K − 1)/K (default)
  rating = 1,  ///< t_j = ±j·F/m: exact at 0 and at F
  minimax = 2,  ///< t_j = ±j·F/(m + ½): equi-oscillating error
};

inline constexpr auto line_loss_tangent_points_entries =
    std::to_array<EnumEntry<LineLossTangentPoints>>({
        {.name = "midpoint", .value = LineLossTangentPoints::midpoint},
        {.name = "rating", .value = LineLossTangentPoints::rating},
        {.name = "minimax", .value = LineLossTangentPoints::minimax},
    });

[[nodiscard]] constexpr auto enum_entries(
    LineLossTangentPoints /*tag*/) noexcept
{
  return std::span {line_loss_tangent_points_entries};
}

// ─── Sos2Fallback ────────────────────────────────────────────────────

/**
 * @brief What the LP build does with an SOS2 set when the LP backend
 *        has no native SOS2 (`model_options.sos2_fallback`).
 *
 * Native SOS2: CPLEX, Gurobi, SCIP (`SolverBackend::supports_sos2`).
 * HiGHS, CBC and MindOpt have none.  Consumed by the SOS2 λ-form of
 * the `tangent_signed_flow` loss model (`loss_use_sos2`).
 *
 * - `error` (0, default): always declare the native SOS2 set; a backend
 *   without SOS2 rejects it at LP-load time with a structured error
 *   (never a silent drop).
 * - `binary` (1): on a backend WITHOUT native SOS2, emit the equivalent
 *   binary segment-selector encoding instead: for the `n` ladder
 *   weights `λ_0..λ_{n−1}` add `n−1` binaries `z_s` (segment `s` =
 *   `[b_s, b_{s+1}]`), `Σ z_s = 1` and `λ_l ≤ z_{l−1} + z_l`.  Exactly
 *   the SOS2 feasible set (Vielma 2015 §3, "convex combination with
 *   binaries"); a MIP, so it still needs a MIP backend (HiGHS, CBC).
 *   Backends WITH native SOS2 keep the native declaration.
 * - `binary_always` (2): emit the binary encoding on every backend
 *   (cross-checks native vs binary on one solver).
 */
enum class Sos2Fallback : uint8_t
{
  error = 0,  ///< native SOS2; unsupporting backend errors (default)
  binary = 1,  ///< binary encoding on backends without native SOS2
  binary_always = 2,  ///< binary encoding on every backend
};

inline constexpr auto sos2_fallback_entries =
    std::to_array<EnumEntry<Sos2Fallback>>({
        {.name = "error", .value = Sos2Fallback::error},
        {.name = "binary", .value = Sos2Fallback::binary},
        {.name = "binary_always", .value = Sos2Fallback::binary_always},
    });

[[nodiscard]] constexpr auto enum_entries(Sos2Fallback /*tag*/) noexcept
{
  return std::span {sos2_fallback_entries};
}

// ─── LineFlowDirection ───────────────────────────────────────────────

/**
 * @brief Allowed flow direction of a line (`Line.flow_direction`).
 *
 * - `both` (default when unset and the global mode is off): the line
 *   carries flow in both directions — today's LP.
 * - `ab` / `ba`: user-asserted one-way line.  The opposite direction is
 *   given a zero limit (exactly as `tmax_ba = 0` / `tmax_ab = 0`), so the
 *   reverse flow column(s), loss segments and rows are not emitted and
 *   `tangent_signed_flow` builds its one-sided form.
 * - `auto`: use the structural certificate of `line_direction.hpp`
 *   (radial line whose cut-off side can only withdraw or only inject),
 *   even when `model_options.line_direction_mode` is `off`.
 *
 * Unset → follows `model_options.line_direction_mode` (`structural`
 * behaves as `auto`, `off` / `report` as `both`).
 */
enum class LineFlowDirection : uint8_t
{
  both = 0,  ///< flow in both directions (default)
  ab = 1,  ///< one-way bus_a → bus_b
  ba = 2,  ///< one-way bus_b → bus_a
  automatic = 3,  ///< structural detection (JSON name "auto")
};

inline constexpr auto line_flow_direction_entries =
    std::to_array<EnumEntry<LineFlowDirection>>({
        {.name = "both", .value = LineFlowDirection::both},
        {.name = "ab", .value = LineFlowDirection::ab},
        {.name = "ba", .value = LineFlowDirection::ba},
        {.name = "auto", .value = LineFlowDirection::automatic},
    });

[[nodiscard]] constexpr auto enum_entries(LineFlowDirection /*tag*/) noexcept
{
  return std::span {line_flow_direction_entries};
}

// ─── LineDirectionMode ───────────────────────────────────────────────

/**
 * @brief Global radial-line detection (`model_options.line_direction_mode`).
 *
 * - `off` (default): no detection; the LP is unchanged.
 * - `report`: detect radial (bridge) lines and their structural flow
 *   direction and log the classification; the LP is unchanged.
 * - `structural`: as `report`, and apply the certified one-way and
 *   dead-end lines (lines without an explicit `flow_direction`).  KVL
 *   rows of radial lines are kept (with angle bounds they still cap the
 *   flow under `node_angle`).  Lines referenced by user constraints and
 *   switchable (line-commitment) lines are excluded.
 */
enum class LineDirectionMode : uint8_t
{
  off = 0,  ///< no detection (default)
  report = 1,  ///< detect and log only
  structural = 2,  ///< detect and apply the certified directions
};

inline constexpr auto line_direction_mode_entries =
    std::to_array<EnumEntry<LineDirectionMode>>({
        {.name = "off", .value = LineDirectionMode::off},
        {.name = "report", .value = LineDirectionMode::report},
        {.name = "structural", .value = LineDirectionMode::structural},
    });

[[nodiscard]] constexpr auto enum_entries(LineDirectionMode /*tag*/) noexcept
{
  return std::span {line_direction_mode_entries};
}

// ─── LineDlrSpanMode ─────────────────────────────────────────────────

/**
 * @brief How the critical spans of a dynamic line rating (`Line.dlr`)
 *        limit the line flow.
 *
 * - `min` (0, default): per block, the effective rating is the minimum
 *   over the spans (and the static `tmax`), applied where `tmax` is
 *   applied today (flow-column bound or thermal-limit row).  Smallest
 *   LP; the argmin span is recorded.
 * - `rows` (1): one thermal-limit row pair per critical span and block,
 *   `f_dir + a·ℓ_dir ≤ T_k,b`.  Rows of spans dominated in a block are
 *   dropped at build time.  Same optimum as `min`; the per-span duals
 *   come straight from the solver.
 */
enum class LineDlrSpanMode : uint8_t
{
  min = 0,  ///< effective rating = min over spans (default)
  rows = 1,  ///< one row pair per non-dominated span
};

inline constexpr auto line_dlr_span_mode_entries =
    std::to_array<EnumEntry<LineDlrSpanMode>>({
        {.name = "min", .value = LineDlrSpanMode::min},
        {.name = "rows", .value = LineDlrSpanMode::rows},
    });

[[nodiscard]] constexpr auto enum_entries(LineDlrSpanMode /*tag*/) noexcept
{
  return std::span {line_dlr_span_mode_entries};
}

// ─── LineDlrLimitMode ────────────────────────────────────────────────

/**
 * @brief How a dynamic line rating (`Line.dlr`) combines with the static
 *        conductor rating of the line.
 *
 * - `replace` (0): the DLR rating IS the conductor's thermal capacity
 *   and replaces `conductor_rating_*`; on a line without a conductor
 *   rating it replaces `max_rating` / `min_rating` instead.  Flow,
 *   outage, equipment and security limits always apply.
 * - `min` (1): `min(static limits, DLR)` in every block.
 *
 * Unset (per line and in `model_options`): `replace` on lines with a
 * `conductor_rating_*`, `min` otherwise (the historical
 * `min(tmax, DLR)`).
 */
enum class LineDlrLimitMode : uint8_t
{
  replace = 0,  ///< DLR replaces the static thermal rating
  min = 1,  ///< min(static tmax, DLR rating)
};

inline constexpr auto line_dlr_limit_mode_entries =
    std::to_array<EnumEntry<LineDlrLimitMode>>({
        {.name = "replace", .value = LineDlrLimitMode::replace},
        {.name = "min", .value = LineDlrLimitMode::min},
    });

[[nodiscard]] constexpr auto enum_entries(LineDlrLimitMode /*tag*/) noexcept
{
  return std::span {line_dlr_limit_mode_entries};
}

// ─── CandidateKvlIndicator ──────────────────────────────────────────

/**
 * @brief Build indicator `u` of the disjunctive candidate-line KVL
 *        (`model_options.candidate_line_kvl_indicator`).
 *
 * `integer_expmod` candidates always use the binary.  For continuous
 * modules: `fraction` (default) keeps a pure LP with
 * `u = capainst / C_max` (a partly built line relaxes its voltage law in
 * proportion to the unbuilt fraction); `binary` adds the `kvlbuild`
 * binary with `capainst ≤ C_max·u`, so the law is exact once built.
 */
enum class CandidateKvlIndicator : uint8_t
{
  fraction = 0,  ///< u = capainst / C_max (LP)
  binary = 1,  ///< u ∈ {0,1}, capainst ≤ C_max·u (MIP)
};

inline constexpr auto candidate_kvl_indicator_entries =
    std::to_array<EnumEntry<CandidateKvlIndicator>>({
        {.name = "fraction", .value = CandidateKvlIndicator::fraction},
        {.name = "binary", .value = CandidateKvlIndicator::binary},
    });

[[nodiscard]] constexpr auto enum_entries(
    CandidateKvlIndicator /*tag*/) noexcept
{
  return std::span {candidate_kvl_indicator_entries};
}

// ─── ExpansionCapacityBoundMode ─────────────────────────────────────

/**
 * @brief Finite bound of an expansion line whose `capacity` is unset
 *        and whose expansion has no finite limit
 *        (`model_options.expansion_capacity_bound_mode`).
 *
 * Used only where the formulation needs a finite number (today the
 * `C_max` of the disjunctive candidate KVL):
 * - `by_voltage` (default): the loadability of one circuit at the
 *   line's kV (3·SIL, `loadability_bound_mw`), else
 *   `default_expansion_capacity_bound` when no kV is known;
 * - `fixed`: always `default_expansion_capacity_bound`;
 * - `off`: no bound (the candidate keeps its plain KVL equality, the
 *   behaviour before the option).
 */
enum class ExpansionCapacityBoundMode : uint8_t
{
  by_voltage = 0,  ///< 3·SIL at the line kV, else the fixed fallback
  fixed = 1,  ///< default_expansion_capacity_bound
  off = 2,  ///< no bound (plain KVL equality kept)
};

inline constexpr auto expansion_capacity_bound_mode_entries =
    std::to_array<EnumEntry<ExpansionCapacityBoundMode>>({
        {.name = "by_voltage", .value = ExpansionCapacityBoundMode::by_voltage},
        {.name = "fixed", .value = ExpansionCapacityBoundMode::fixed},
        {.name = "off", .value = ExpansionCapacityBoundMode::off},
    });

[[nodiscard]] constexpr auto enum_entries(
    ExpansionCapacityBoundMode /*tag*/) noexcept
{
  return std::span {expansion_capacity_bound_mode_entries};
}

// ─── LineDlrSolarMode ────────────────────────────────────────────────

/**
 * @brief How the DLR heat balance treats the `solar_irradiance` input.
 *
 * - `ghi` (0, default): the input is the global horizontal irradiance
 *   and is used directly as the absorbed flux, `q_s = α·S·D` — the
 *   conservative "full sun on the conductor" convention, shared with the
 *   Python critical-span tooling (no sun-geometry model).
 * - `none` (1): the solar gain is ignored, `q_s = 0` (night-time /
 *   sensitivity runs); `solar_irradiance` becomes optional.
 */
enum class LineDlrSolarMode : uint8_t
{
  ghi = 0,  ///< q_s = α·S·D with S = GHI (default)
  none = 1,  ///< q_s = 0
};

inline constexpr auto line_dlr_solar_mode_entries =
    std::to_array<EnumEntry<LineDlrSolarMode>>({
        {.name = "ghi", .value = LineDlrSolarMode::ghi},
        {.name = "none", .value = LineDlrSolarMode::none},
    });

[[nodiscard]] constexpr auto enum_entries(LineDlrSolarMode /*tag*/) noexcept
{
  return std::span {line_dlr_solar_mode_entries};
}

// ─── LineOverloadSlackBound ──────────────────────────────────────────

/**
 * @brief Upper bound of the overload slack (the `overload_penalty` band
 *        between the normal threshold and the hard cap).
 *
 * - `thermal` (0, default): the conductor's thermal headroom capped by
 *   the ratio, `min(hard − normal, max_overload_ratio × normal)` — on
 *   DLR lines `hard` is the IEEE 738 emergency rating (at
 *   `tmax_conductor_emergency`) and `normal` the rating at
 *   `tmax_conductor`; on static lines `tmax` and `tmax_normal`.  Without
 *   a finite hard cap (no emergency data) it is `ratio`.
 * - `ratio` (1): `max_overload_ratio × normal` (default ratio 1.5, i.e.
 *   slack ≤ +150 %, flow ≤ 2.5 × normal).
 * - `unbounded` (2): no bound on the slack; the hard cap is enforced only
 *   by the flow bound / thermal rows (previous DLR behaviour).
 */
enum class LineOverloadSlackBound : uint8_t
{
  thermal = 0,  ///< min(hard − normal, ratio × normal); default
  ratio = 1,  ///< max_overload_ratio × normal
  unbounded = 2,  ///< no slack bound
};

inline constexpr auto line_overload_slack_bound_entries =
    std::to_array<EnumEntry<LineOverloadSlackBound>>({
        {.name = "thermal", .value = LineOverloadSlackBound::thermal},
        {.name = "ratio", .value = LineOverloadSlackBound::ratio},
        {.name = "unbounded", .value = LineOverloadSlackBound::unbounded},
    });

[[nodiscard]] constexpr auto enum_entries(
    LineOverloadSlackBound /*tag*/) noexcept
{
  return std::span {line_overload_slack_bound_entries};
}

// ─── LineLossesMode ─────────────────────────────────────────────────

/**
 * @brief Selects the mathematical model for transmission line losses.
 *
 * Each mode trades off accuracy, LP size, and solver compatibility:
 *
 * - `none` (0): No losses.  Flow balance: `P_send = P_recv`.
 *   Simplest model; suitable when losses are negligible or handled
 *   externally.
 *
 * - `linear` (1): Lumped linear loss factor `λ`.
 *   `P_loss = λ · |f|`.  If the line has `resistance > 0` and
 *   `voltage > 0` but no explicit `lossfactor`, one is auto-computed
 *   as `λ = R · f_max / V²` (linearization at rated flow of the
 *   quadratic curve `P_loss = R · f² / V²`).
 *   Zero extra LP rows; loss enters as bus-balance coefficients.
 *   Ref: Wood & Wollenberg, "Power Generation, Operation and Control",
 *        Ch. 13, incremental transmission losses.
 *
 * - `piecewise` (2): Piecewise-linear approximation of
 *   `P_loss = R · f² / V²`.  The historical single-direction
 *   implementation used one shared K-segment set covering `[0, f_max]`
 *   with link row `fp + fn − Σ seg_k = 0` and a single shared `loss`
 *   column charged once to one bus.  As of 2026-05-31 `piecewise` is
 *   implemented as a thin wrapper around `bidirectional` for every
 *   non-`tangent` PWL layout: the single-direction shared-loss
 *   formulation is structurally vulnerable to a phantom-flow
 *   arbitrage (`fp · fn > 0` while only one bus pays loss) that
 *   inflates total system loss in meshed networks with negative-LMP
 *   receiving buses.  Selecting `piecewise` therefore now produces
 *   the same LP shape as `bidirectional` (2 × K segment columns,
 *   per-direction link + loss-tracking rows, per-direction loss
 *   column).  The legacy single-direction code path is kept only for
 *   `LinePwlLayout::tangent`, which has no per-direction counterpart.
 *   Segment k (1-based) has loss coefficient
 *   `(f_max/K) · R · (2k−1) / V²` (`uniform` layout).
 *   Ref: dos Santos & Diniz, "A Dynamic Piecewise Linear
 *        Model for DC Transmission Losses in Optimal Scheduling
 *        Problems", IEEE Trans. Power Syst., vol. 26, no. 2, 2011;
 *        FERC Staff Paper, "Optimal Power Flow Paper 2:
 *        Linearization", December 2012 (bidirectional shape).
 *
 * - `bidirectional` (3): Two independent piecewise-linear models,
 *   one per flow direction (A→B and B→A).  Each direction gets its
 *   own K segment variables + linking + loss-tracking rows.
 *   Produces 2× the rows and columns of `piecewise` but explicitly
 *   prevents simultaneous bidirectional flow through non-negative
 *   variable bounds.
 *   Ref: FERC Staff Paper, "Optimal Power Flow Paper 2: Linearization",
 *        December 2012.
 *
 * - `adaptive` (4): Automatically selects an arbitrage-free PWL mode
 *   based on whether the line carries capacity expansion:
 *     - has expansion              → `bidirectional` (capacity rows
 *                                     need the per-direction decomposition)
 *     - no expansion + any KVL     → `piecewise` (which itself wraps
 *                                     `bidirectional` for non-tangent
 *                                     layouts; both produce identical LP).
 *   The previous shortcut that routed `cycle_basis + no-expansion` to
 *   `piecewise_direct` has been retired because `piecewise_direct` is
 *   not phantom-flow safe on meshed networks with negative-LMP
 *   receivers (see `piecewise_direct` docstring below).  Recommended
 *   default for any GTEP case that may produce negative receiver LMPs
 *   (curtailment-priced demand, must-dispatch surplus, congestion).
 *
 * - `dynamic` (5): Iteratively adjusted piecewise-linear segments
 *   that track the current operating point.  Achieves higher accuracy
 *   with fewer segments than static PWL.  Currently a placeholder
 *   that falls back to `piecewise` with a log warning.
 *   Ref: dos Santos & Diniz (2011) — dynamic cut adjustment.
 *
 * - `piecewise_direct` (6): PLP-faithful two-direction piecewise-linear
 *   model for lines **without capacity expansion**.  Per direction, K
 *   segment variables (bound `[0, tmax_dir/K]`) inject directly into
 *   the bus-balance rows with the per-segment loss factor
 *   `λ_k = (tmax_dir/K) · (2k−1) · R / V²` baked into the coefficients
 *   (PLP `genpdlin.f`).  There is no loss variable, no loss-tracking
 *   row, no aggregator column, and no flow-link row: each segment also
 *   stamps directly into the Kirchhoff (KVL) row with `±x_τ`.
 *   This produces the most compact LP (2K cols, 0 extra rows per block
 *   per line) and matches the row count of PLP exactly.
 *
 *   ⚠ Phantom-flow caveat: because there is NO link row and NO
 *   `fp/fn` aggregator, the LP has no structural barrier preventing
 *   simultaneous non-zero positive- AND negative-direction segments.
 *   Empirically on a large national test case, `piecewise_direct` is the WORST
 *   mode for phantom bidirectional flow.  In meshed networks with
 *   blocks where the receiving bus has negative LMP, the LP can
 *   inflate both directions to dump quadratic loss "for free" at the
 *   negative-LMP bus.  Use `bidirectional` (or `piecewise`, which now
 *   wraps `bidirectional`) instead when phantom-flow purity matters
 *   more than LP row count.  `piecewise_direct` is only safe in
 *   networks that never see negative LMPs at receiving buses (PLP's
 *   historical operating regime).
 *
 *   Trade-off: the `line.flowp` / `line.flown` solution columns are
 *   *not emitted* for piecewise_direct lines — the AMPL compound
 *   `line.flow` is unavailable for these lines (use `piecewise` if you
 *   need it).
 *   Activation: opt-in only — `adaptive` prefers `piecewise` (smaller
 *   LP per block, but more *rows*).  Select explicitly for PLP-diff
 *   parity or to halve the LP size on transmission-heavy cases.  On
 *   expandable lines this mode falls back to `piecewise` with a
 *   warning.
 *   Ref: PLP Fortran `genpdlin.f` (GenPDLinA).
 *
 * - `tangent_signed_flow` (7): Coffrin-style outer approximation on a
 *   SINGLE signed flow variable.  Per (line, block) the LP carries:
 *     * one signed flow column `f ∈ [−tmax_ba, +tmax_ab]` (no
 *       `flowp`/`flown` decomposition; KVL uses `f` directly);
 *     * one loss column `ℓ ∈ [0, (R/V²)·fmax²]` (the quadratic upper
 *       envelope on `[−fmax, +fmax]`, exact at the rated flow);
 *     * `K` tangent inequalities of the form
 *         `ℓ ≥ (2·R/V²)·f_k·f − (R/V²)·f_k²`,    k = 1..K
 *       where `f_k` are uniformly spread (midpoint placement)
 *       across `[−fmax, +fmax]`:
 *         `f_k = fmax · (2k − K − 1) / K`.
 *
 *   Each tangent is the gradient of the quadratic loss curve at
 *   `f = f_k`; the K-fold maximum is a piecewise-affine LOWER
 *   approximation of `ℓ(f) = (R/V²)·f²`, exact at every tangent point
 *   and within `(fmax/K)²·R/V²` of the curve at the partition
 *   boundaries.  Combined with the upper bound on `ℓ`, the LP's
 *   feasible loss region tightly brackets the true quadratic.
 *
 *   ✔ **Phantom-flow IMPOSSIBLE by construction**: there is no
 *   `fp`/`fn` decomposition, so the LP has no way to express
 *   simultaneous bidirectional flow on a line.  KVL stamps the single
 *   signed `f` column with its natural `±x_τ` coefficient.
 *   ⚠ Loss-side arbitrage is still OPEN under a negative bus-dual
 *   pair-sum: the abs-flow proxy `v` is only lower-bounded by `±f`,
 *   so the LP can inflate `v` past `|f|` and ride the loss up the
 *   chord row (idle line → sink of `c·env²` MW).  `loss_thermal_cost`
 *   (on the loss column, ≥ ½·|worst pair-sum|) closes it at
 *   loss-scaled cost (see `line.hpp`); the exact fix is the SOS2
 *   λ-form.  Demonstrated in
 *   `test_line_losses_negative_lmp_kvl.cpp`.
 *
 *   LP size (per line per block): **(2+L) cols + (K+3) rows**
 *   (signed flow, loss column, L abs-flow `v` cols; K tangent rows —
 *   the zero-slope middle tangent is DROPPED when K is odd, so prefer
 *   EVEN K — plus 2 abs rows and 1 chord row).  At K=5, L=1 that's
 *   `3 + 7 = 10` elements vs `bidirectional` at K=5 (`14 + 4 = 18`)
 *   — roughly 44 % fewer while preserving the convex-quadratic shape.
 *
 *   Works with BOTH `node_angle` and `cycle_basis` Kirchhoff modes
 *   (the signed `f` column drops directly into the KVL row with
 *   `+x_τ` instead of the `+x_τ·fp − x_τ·fn` pair).
 *
 *   Activation: opt-in only via explicit `line_losses_mode =
 *   "tangent_signed_flow"`.  The `adaptive` resolver does NOT route
 *   here (its decision tree is unchanged); a future PR can lift the
 *   constraint after wider-system validation on negative-LMP and
 *   expansion-line workloads.
 *
 *   Refs:
 *   - Coffrin & Van Hentenryck, *A Linear-Programming Approximation of
 *     AC Power Flows*, INFORMS J. Computing, 2014 (arXiv:1206.3614).
 *   - Zhao, Tanneau & Van Hentenryck, *Line Loss Outer Approximation*,
 *     arXiv:2112.10975 (2022).
 */
enum class LineLossesMode : uint8_t
{
  none = 0,  ///< No losses modeled
  linear = 1,  ///< Lumped linear loss factor
  piecewise = 2,  ///< Per-direction PWL (wraps bidirectional; PLP-named)
  bidirectional = 3,  ///< Two-direction piecewise-linear
  adaptive = 4,  ///< Piecewise if fixed capacity, bidirectional if expandable
  dynamic = 5,  ///< Dynamic piecewise-linear (future; falls back to piecewise)
  piecewise_direct =
      6,  ///< PLP-style compact PWL (NOT arbitrage-proof, see docstring)
  tangent_signed_flow =
      7,  ///< Coffrin outer-approximation; single signed flow column
          ///< (NO fp/fn) + K tangent rows; phantom-flow impossible.
};

inline constexpr auto line_losses_mode_entries =
    std::to_array<EnumEntry<LineLossesMode>>({
        {.name = "none", .value = LineLossesMode::none},
        {.name = "linear", .value = LineLossesMode::linear},
        {.name = "piecewise", .value = LineLossesMode::piecewise},
        {.name = "bidirectional", .value = LineLossesMode::bidirectional},
        {.name = "adaptive", .value = LineLossesMode::adaptive},
        {.name = "dynamic", .value = LineLossesMode::dynamic},
        {.name = "piecewise_direct", .value = LineLossesMode::piecewise_direct},
        {.name = "tangent_signed_flow",
         .value = LineLossesMode::tangent_signed_flow},
    });

[[nodiscard]] constexpr auto enum_entries(LineLossesMode /*tag*/) noexcept
{
  return std::span {line_losses_mode_entries};
}

// ─── LinePwlLayout ──────────────────────────────────────────────────

/**
 * @brief Segment-layout strategy for the piecewise-linear loss model.
 *
 * Applies only when `line_losses_mode` is `piecewise`, `bidirectional`,
 * `adaptive`, `dynamic`, or `piecewise_direct`.  Controls **where the
 * breakpoints are placed** along `[0, envelope]` and **what kind of
 * lines** (secant chords vs. tangent supports) approximate the
 * quadratic loss curve `ℓ(f) = (R/V²)·f²`.
 *
 * - `uniform` (0, default): equal-width secant chords.  Breakpoints at
 *   `b_k = (k/K)·envelope`; each segment's chord slope is
 *   `(R/V²)·width·(2k−1)`.  Backwards-compatible with all bundles
 *   that don't carry `loss_pwl_layout`.  Worst-case chord error scales
 *   as `(envelope/K)²/4`, peaking on the OUTER segment.
 *
 * - `equal_error` (1): √-spaced secant chords (minimax).  Breakpoints
 *   at `b_k = √(k/K)·envelope`; each segment carries the SAME max
 *   chord error.  Drop-in replacement for `uniform`: same K, same LP
 *   row count, but max chord error drops by a factor of ~√K.
 *   Recommended when you want better accuracy at no LP-size cost.
 *
 * - `tangent` (2): outer-approximation via K tangent lines (future).
 *   Loss is bounded below by the maximum of K tangents at points
 *   `t_k = ((2k−1)/(2K))·envelope`.  Yields a LOWER bound on losses
 *   that's tight at the LP's chosen operating point.  Currently
 *   reserved; falls back to `uniform` with a one-time log warning
 *   until the alternative LP structure (1 col + K rows per (line,
 *   block) instead of K cols + 1 row) is wired up.
 *
 * - `midpoint` (3): de-biased secant chords.  Same K segment columns,
 *   same chord SLOPES `(R/V²)·width·(2k−1)`, and the same single
 *   loss-tracking row as `uniform` — but the row is an INEQUALITY
 *   `loss ≥ Σ loss_k·seg_k − (R/V²)·(width/2)²` so the whole PWL is
 *   shifted DOWN by the constant `(R/V²)·width²/4`.  This turns each
 *   secant chord into the tangent of `ℓ(f)=(R/V²)·f²` at the segment
 *   MIDPOINT `m_k=(2k−1)·width/2`.  Because adjacent midpoint tangents
 *   intersect EXACTLY at the breakpoints `b_k=k·width`, the offset is a
 *   FLAT constant `(R/V²)·width²/4` for every flow `f>0` (it does NOT
 *   accumulate per segment).  Result: an UNBIASED estimator — exact at
 *   the segment midpoints, at most `(R/V²)·width²/4` UNDER at the
 *   breakpoints — versus `uniform`'s strict (all-positive) overstatement
 *   of up to `(R/V²)·width²/4` at the midpoints.  Removes the systematic
 *   loss-overstatement of the secant layout while keeping the exact LP
 *   structure (K cols + 1 row).  `uniform` is preserved as the default
 *   for callers that need a guaranteed upper bound on losses.
 *
 *   ⚠ Negative-LMP caveat: the inequality `loss ≥ …` makes `loss` a
 *   free variable above its lower bound, so in blocks where the
 *   receiver bus has a NEGATIVE LMP the LP can pick `loss` arbitrarily
 *   high (up to whatever upstream generation can supply) to gain on
 *   the dual.  Empirically on a large national test case this inflates
 *   `loss_sol` reporting by ~6× system-wide on lines whose receivers see
 *   periodic negative-LMP excursions (must-dispatch wind, fixed-load
 *   exports), but the LP-objective impact is bounded by the gen
 *   merit-order at the sender so the SOLVE stays well-conditioned.
 *   Use `uniform` (strict equality) when the reported `loss_sol`
 *   values matter for downstream accounting and your network has
 *   recurring negative-LMP receivers.
 *
 * Theory references:
 *   - Imamura et al., *On piecewise linear approximation of quadratic
 *     functions* (2003).
 *   - Zhao, Tanneau & Van Hentenryck, *Line Loss Outer Approximation*,
 *     arXiv:2112.10975 (2022) — for the `tangent` mode.
 *   - Fitiwi et al., *Dynamic PWL DC Transmission Losses*, IEEE 2010.
 */
enum class LinePwlLayout : uint8_t
{
  uniform = 0,  ///< Equal-width secant chords (default; current behavior)
  equal_error = 1,  ///< √-spaced secant chords (minimax error)
  tangent =
      2,  ///< Outer-approximation tangents (future; falls back to uniform)
  midpoint = 3,  ///< De-biased secant chords (midpoint-tangent shift)
};

inline constexpr auto line_pwl_layout_entries =
    std::to_array<EnumEntry<LinePwlLayout>>({
        {.name = "uniform", .value = LinePwlLayout::uniform},
        {.name = "equal_error", .value = LinePwlLayout::equal_error},
        {.name = "tangent", .value = LinePwlLayout::tangent},
        {.name = "midpoint", .value = LinePwlLayout::midpoint},
    });

[[nodiscard]] constexpr auto enum_entries(LinePwlLayout /*tag*/) noexcept
{
  return std::span {line_pwl_layout_entries};
}

// ─── KirchhoffMode ──────────────────────────────────────────────────

/**
 * @brief Selects the Kirchhoff Voltage Law (KVL) formulation.
 *
 * - `node_angle` (0): the classical B–θ form.  One bus angle
 *   (theta) variable per active bus, plus one KVL equality per active
 *   line per block:
 *     `−θ_a + θ_b + x_τ · f_p − x_τ · f_n = −φ`
 *   where `x_τ = τ · X / V²`.  A reference bus per island has its
 *   theta pinned at 0 to fix the gauge.  Required for line expansion
 *   that changes topology per stage and for phase-shift transformers.
 *
 * - `cycle_basis` (1): the loop-flow form — eliminates theta
 *   entirely and replaces per-line KVL with one equality per
 *   fundamental cycle:
 *     `Σ_{l∈C} ε_l · x_l · (f_p − f_n)  =  Σ_{l∈C} ε_l · φ_l`
 *   with `ε_l ∈ {+1,−1}` the cycle direction sign.  No reference-bus
 *   pin, no theta column scale to tune, typically `(|L| − |B| + #islands)`
 *   rows per block instead of `|L|` — strictly smaller LP for meshed
 *   grids.  PyPSA-style; reference: Hörsch et al., "PyPSA: Python for
 *   Power System Analysis", 2018.
 *
 * Default: `node_angle`.  Selected via `model_options.kirchhoff_mode`
 * (string) or the `--kirchhoff-mode` CLI flag.  See
 * `kirchhoff_node_angle.hpp` for the row-assembly helper.
 */
enum class KirchhoffMode : uint8_t
{
  node_angle = 0,  ///< B–θ formulation (per-line KVL row, gauge-pinned)
  cycle_basis = 1,  ///< Loop-flow formulation (per-cycle KVL row, no theta)
};

inline constexpr auto kirchhoff_mode_entries =
    std::to_array<EnumEntry<KirchhoffMode>>({
        {.name = "node_angle", .value = KirchhoffMode::node_angle},
        {.name = "cycle_basis", .value = KirchhoffMode::cycle_basis},
    });

[[nodiscard]] constexpr auto enum_entries(KirchhoffMode /*tag*/) noexcept
{
  return std::span {kirchhoff_mode_entries};
}

// ─── NetworkModel ────────────────────────────────────────────────────

/**
 * @brief Power-flow model of the network (`model_options.network_model`).
 *
 * - `dc` (default): the transmission model -- transport, or the DC
 *   power flow (B–θ / cycle basis) when `use_kirchhoff` is on.  Today's
 *   LP, byte-identical.
 * - `lindistflow`: the linearised DistFlow model of radial distribution
 *   feeders (Baran & Wu 1989): squared bus voltage `w = |V|²`, reactive
 *   power balance, `w_b = w_a/t² − 2(r·P + x·Q)/V²` per branch, MVA
 *   polygon limits.  Replaces the DC angle rows (no θ columns).
 */
enum class NetworkModel : uint8_t
{
  dc = 0,
  lindistflow = 1,
};

inline constexpr auto network_model_entries =
    std::to_array<EnumEntry<NetworkModel>>({
        {.name = "dc", .value = NetworkModel::dc},
        {.name = "lindistflow", .value = NetworkModel::lindistflow},
    });

[[nodiscard]] constexpr auto enum_entries(NetworkModel /*tag*/) noexcept
{
  return std::span {network_model_entries};
}

// ─── PowerScaleMode ──────────────────────────────────────────────────

/**
 * @brief Per-area power base for LinDistFlow zones
 *        (`model_options.power_scale_mode`).
 *
 * - `off` (0, default): every power column in MW (column scale 1).
 * - `area` (1): each LinDistFlow area gets the column scale
 *   `s_a = 1 / median(|kr| + |kx|)` (power of two, clamped to
 *   [1e-4, 1e3]) on its power columns, so the median voltage-drop
 *   coefficient is O(1).  Only columns are scaled, so duals and outputs
 *   keep their units.
 */
enum class PowerScaleMode : uint8_t
{
  off = 0,
  area = 1,
};

inline constexpr auto power_scale_mode_entries =
    std::to_array<EnumEntry<PowerScaleMode>>({
        {.name = "off", .value = PowerScaleMode::off},
        {.name = "area", .value = PowerScaleMode::area},
    });

[[nodiscard]] constexpr auto enum_entries(PowerScaleMode /*tag*/) noexcept
{
  return std::span {power_scale_mode_entries};
}

// ─── LdfLoopRows ─────────────────────────────────────────────────────

/**
 * @brief Loop (KVL) rows of the LinDistFlow model on meshed networks
 *        (`model_options.ldf_loop_rows`).
 *
 * LinDistFlow has no angle variables: on a radial feeder the flows
 * follow from the balances alone, but around a loop the split between
 * the parallel paths is undetermined.  `auto` adds the linearised angle
 * drop `θ_a − θ_b = (x·P − r·Q)/(V²·v0²) + φ` on the lines of the
 * loops (form: `ldf_mesh_form`; disjunctive big-M for candidate,
 * switchable or replaced lines).
 *
 * - `off` (default): no loop rows; today's LP.
 * - `auto`: loop rows on every cycle (none on a radial network).
 */
enum class LdfLoopRows : uint8_t
{
  off = 0,  ///< no loop rows (default)
  automatic = 1,  ///< one row per fundamental cycle and block
};

inline constexpr auto ldf_loop_rows_entries =
    std::to_array<EnumEntry<LdfLoopRows>>({
        {.name = "off", .value = LdfLoopRows::off},
        {.name = "auto", .value = LdfLoopRows::automatic},
    });

[[nodiscard]] constexpr auto enum_entries(LdfLoopRows /*tag*/) noexcept
{
  return std::span {ldf_loop_rows_entries};
}

// ─── LdfQflowBound ───────────────────────────────────────────────────

/**
 * @brief Bounds of the LinDistFlow reactive-flow column `Line.qflow`
 *        (`model_options.ldf_qflow_bound`).
 *
 * - `free` (default): the column is free (−∞, +∞); today's LP.
 * - `rating`: bounded by the extent of the line's MVA polygon,
 *   `|Q| ≤ S·f(n)` (S = the polygon radius, `f(n)` =
 *   `ldf_polygon_q_factor(n)`, the exact extent of its vertices: 1 when
 *   4 divides n).  The bound is implied by the
 *   polygon rows, so it never cuts a feasible point; it only removes a
 *   free column (free columns slow down the barrier).  A line without
 *   a finite positive rating, or without the polygon, stays free.
 */
enum class LdfQflowBound : uint8_t
{
  free = 0,  ///< free column (default)
  rating = 1,  ///< |Q| bounded by the MVA polygon extent
};

inline constexpr auto ldf_qflow_bound_entries =
    std::to_array<EnumEntry<LdfQflowBound>>({
        {.name = "free", .value = LdfQflowBound::free},
        {.name = "rating", .value = LdfQflowBound::rating},
    });

[[nodiscard]] constexpr auto enum_entries(LdfQflowBound /*tag*/) noexcept
{
  return std::span {ldf_qflow_bound_entries};
}

// ─── LdfMeshForm ─────────────────────────────────────────────────────

/**
 * @brief Form of the LinDistFlow loop (KVL) rows
 *        (`model_options.ldf_mesh_form`, with `ldf_loop_rows = auto`).
 *
 * - `angle` (default): an angle column per meshed bus and block and one
 *   row per meshed line, `θ_a − θ_b = (x·P − r·Q)/(V²·v0²) + φ`
 *   (disjunctive big-M for candidate / switchable / replaced lines, as
 *   in DC transmission expansion).  A candidate that opens or closes a
 *   loop touches only its own rows [Kocuk et al. 2016].
 * - `cycle`: one row per fundamental cycle (no angle columns), the
 *   smaller form for LPs without candidates [Hörsch et al. 2018]; a
 *   cycle through a non-fixed line is disjunctive.
 */
enum class LdfMeshForm : uint8_t
{
  angle = 0,  ///< node angles on meshed buses (default)
  cycle = 1,  ///< one row per fundamental cycle
};

inline constexpr auto ldf_mesh_form_entries =
    std::to_array<EnumEntry<LdfMeshForm>>({
        {.name = "angle", .value = LdfMeshForm::angle},
        {.name = "cycle", .value = LdfMeshForm::cycle},
    });

[[nodiscard]] constexpr auto enum_entries(LdfMeshForm /*tag*/) noexcept
{
  return std::span {ldf_mesh_form_entries};
}

// ─── LdfBoundaryQ ───────────────────────────────────────────────────

/**
 * @brief Reactive power at the DC / LinDistFlow boundary branches of the
 *        mixed per-zone model (`model_options.ldf_boundary_q`).
 *
 * - `pf_band` (default): `−k_cap·p⁺ − k_e·p⁻ ≤ Q_in ≤ k_ind·p⁺ + k_e·p⁻`
 *   per boundary branch, with p⁺ / p⁻ the import / export into the
 *   zone, k = tan(acos pf), pf = `ldf_boundary_pf_ind` /
 *   `ldf_boundary_pf_cap` (both default `ldf_boundary_pf`, 0.95) and
 *   k_e from `ldf_boundary_export_q` (see LdfBoundaryExportQ).
 * - `free`: no limit beyond the branch MVA polygon.
 */
enum class LdfBoundaryQ : uint8_t
{
  pf_band = 0,  ///< power-factor band (default)
  free = 1,  ///< unlimited reactive exchange
};

inline constexpr auto ldf_boundary_q_entries =
    std::to_array<EnumEntry<LdfBoundaryQ>>({
        {.name = "pf_band", .value = LdfBoundaryQ::pf_band},
        {.name = "free", .value = LdfBoundaryQ::free},
    });

[[nodiscard]] constexpr auto enum_entries(LdfBoundaryQ /*tag*/) noexcept
{
  return std::span {ldf_boundary_q_entries};
}

// ─── LdfBoundaryExportQ ─────────────────────────────────────────────

/**
 * @brief Reactive power of a `pf_band` boundary branch while the
 *        LinDistFlow zone exports (`model_options.ldf_boundary_export_q`,
 *        #1044).
 *
 * The band is a withdrawal requirement (NTSyCS 2026, Art. 5-18): on
 * import `−k_cap·p⁺ ≤ Q_in ≤ k_ind·p⁺`.  The export term `k_e·p⁻` is
 * added to both rows:
 * - `free` (default): `k_e` = 100, a cone that only the MVA polygon
 *   binds once the export exceeds 1 % of the rating.
 * - `band`: `k_e` = `tan(acos ldf_boundary_pf)`, the symmetric band on
 *   export (the pre-#1044 LP of a directional-flow branch).
 */
enum class LdfBoundaryExportQ : uint8_t
{
  free = 0,  ///< on export only the MVA polygon bounds Q (default)
  band = 1,  ///< the symmetric band also on export
};

inline constexpr auto ldf_boundary_export_q_entries =
    std::to_array<EnumEntry<LdfBoundaryExportQ>>({
        {.name = "free", .value = LdfBoundaryExportQ::free},
        {.name = "band", .value = LdfBoundaryExportQ::band},
    });

[[nodiscard]] constexpr auto enum_entries(LdfBoundaryExportQ /*tag*/) noexcept
{
  return std::span {ldf_boundary_export_q_entries};
}

// ─── LdfPhaseModel ──────────────────────────────────────────────────

/**
 * @brief Phase model of the LinDistFlow rows
 *        (`model_options.ldf_phase_model`).
 *
 * - `balanced` (default): one drop row per line on its own flows; the
 *   `Line.ldf_mutual_*` fields are ignored and the LP is unchanged.
 * - `coupled`: three-phase LinDistFlow (Gan & Low 2014, Arnold et al.
 *   2016) on a per-phase network: the drop row of a phase line also
 *   takes the partner phases' flows through the mutual impedance,
 *   rotated by the balanced-voltage phase angles (±120°).
 */
enum class LdfPhaseModel : uint8_t
{
  balanced = 0,  ///< self impedance only (default)
  coupled = 1,  ///< mutual impedance between phase lines
};

inline constexpr auto ldf_phase_model_entries =
    std::to_array<EnumEntry<LdfPhaseModel>>({
        {.name = "balanced", .value = LdfPhaseModel::balanced},
        {.name = "coupled", .value = LdfPhaseModel::coupled},
    });

[[nodiscard]] constexpr auto enum_entries(LdfPhaseModel /*tag*/) noexcept
{
  return std::span {ldf_phase_model_entries};
}

// ─── LdfDisjunction ─────────────────────────────────────────────────

/**
 * @brief Formulation of the LinDistFlow replacement disjunction
 *        (`model_options.ldf_disjunction`).
 *
 * - `big_m` (default): each alternative and the replaced line keep their
 *   own drop row, relaxed by big-M when not in service.
 * - `hull`: one exact drop row over the replaced line and its
 *   alternatives, `w_a/t² − w_b = Σ_k (2r_k P_k + 2x_k Q_k)/V²`; with
 *   Σ y_k = 1 and the per-alternative polygons scaled by y_k this is the
 *   convex hull.  Needs equal fixed taps; elsewhere (tap variables,
 *   parallel candidates, switchable lines) `big_m` applies.
 */
enum class LdfDisjunction : uint8_t
{
  big_m = 0,  ///< big-M drop pairs (default)
  hull = 1,  ///< convex hull of the replacement
};

inline constexpr auto ldf_disjunction_entries =
    std::to_array<EnumEntry<LdfDisjunction>>({
        {.name = "big_m", .value = LdfDisjunction::big_m},
        {.name = "hull", .value = LdfDisjunction::hull},
    });

[[nodiscard]] constexpr auto enum_entries(LdfDisjunction /*tag*/) noexcept
{
  return std::span {ldf_disjunction_entries};
}

// ─── ReliabilityMode ────────────────────────────────────────────────

/**
 * @brief Reliability indices of a radial distribution network
 *        (`model_options.reliability_mode`; see `reliability_radial.hpp`).
 *
 * - `none` (default): no reliability rows; the reliability fields of
 *   `Line`, `Demand` and `ReliabilityZone` are not read.
 * - `radial_flow`: expected energy not supplied, SAIDI and SAIFI as
 *   linear expressions of the LinDistFlow radial topology (Jooshaki et
 *   al., IEEE TSG 2020 and IEEE TPWRS 2022), priced by the
 *   `ReliabilityZone`.  Needs `network_model = "lindistflow"` and
 *   `ldf_radiality`.
 */
enum class ReliabilityMode : uint8_t
{
  none = 0,  ///< no reliability rows (default)
  radial_flow = 1,  ///< flow-based indices of the radial topology
};

inline constexpr auto reliability_mode_entries =
    std::to_array<EnumEntry<ReliabilityMode>>({
        {.name = "none", .value = ReliabilityMode::none},
        {.name = "radial_flow", .value = ReliabilityMode::radial_flow},
    });

[[nodiscard]] constexpr auto enum_entries(ReliabilityMode /*tag*/) noexcept
{
  return std::span {reliability_mode_entries};
}

// ─── ReliabilityUpstreamForm ────────────────────────────────────────

/**
 * @brief How the reliability rows write the load and customers upstream
 *        of a section (`model_options.reliability_upstream_form`).
 *
 * - `feeder_label` (default): the feeder totals are propagated down the
 *   spanning tree, O(edges) rows.
 * - `first_branch`: the first-branch variables of Jooshaki et al. (IEEE
 *   TSG 2020, eqs. (17)-(21)) over every path from a section to a head
 *   section; exponential in meshed networks, kept to validate
 *   `feeder_label` on small cases.
 */
enum class ReliabilityUpstreamForm : uint8_t
{
  feeder_label = 0,  ///< feeder totals down the tree (default)
  first_branch = 1,  ///< path enumeration of the paper
};

inline constexpr auto reliability_upstream_form_entries =
    std::to_array<EnumEntry<ReliabilityUpstreamForm>>({
        {.name = "feeder_label",
         .value = ReliabilityUpstreamForm::feeder_label},
        {.name = "first_branch",
         .value = ReliabilityUpstreamForm::first_branch},
    });

[[nodiscard]] constexpr auto enum_entries(
    ReliabilityUpstreamForm /*tag*/) noexcept
{
  return std::span {reliability_upstream_form_entries};
}

// ─── LdfTieFloor ────────────────────────────────────────────────────

/**
 * @brief Floor of the LinDistFlow zero-impedance tie test
 *        (`model_options.ldf_tie_floor`).
 *
 * A LinDistFlow line ties when |R|/V² and |X|/V² are both below the
 * floor (`PlanningOptionsLP::ldf_tie`).
 *
 * - `absolute` (default): `dc_line_reactance_threshold`.
 * - `level`: per line voltage level, `max(dc_line_reactance_threshold,
 *   tiny_reactance_rel_threshold × median |Z|/V²)` of the LinDistFlow
 *   lines of that level, as the Kirchhoff `tie_floor_levels`.
 */
enum class LdfTieFloor : uint8_t
{
  absolute = 0,  ///< the scalar dc_line_reactance_threshold (default)
  level = 1,  ///< relative floor per voltage level
};

inline constexpr auto ldf_tie_floor_entries =
    std::to_array<EnumEntry<LdfTieFloor>>({
        {.name = "absolute", .value = LdfTieFloor::absolute},
        {.name = "level", .value = LdfTieFloor::level},
    });

[[nodiscard]] constexpr auto enum_entries(LdfTieFloor /*tag*/) noexcept
{
  return std::span {ldf_tie_floor_entries};
}

// ─── LdfBigM ────────────────────────────────────────────────────────

/// Big-M of the LinDistFlow replacement drop rows
/// (`model_options.ldf_big_m`).
enum class LdfBigM : uint8_t
{
  bounds = 0,  ///< from the w bounds (default)
  circuit = 1,  ///< the largest drop of the circuit in service instead
};

inline constexpr auto ldf_big_m_entries = std::to_array<EnumEntry<LdfBigM>>({
    {.name = "bounds", .value = LdfBigM::bounds},
    {.name = "circuit", .value = LdfBigM::circuit},
});

[[nodiscard]] constexpr auto enum_entries(LdfBigM /*tag*/) noexcept
{
  return std::span {ldf_big_m_entries};
}

// ─── LdfIsolatedBusMode ─────────────────────────────────────────────

/// LinDistFlow buses with no electrical path to a voltage source
/// (`model_options.ldf_isolated_bus_mode`).  A source is a bus with
/// `reference_voltage` / `reference_theta`, a bus with a generator, or a
/// DC-zone bus of the mixed model.
enum class LdfIsolatedBusMode : uint8_t
{
  /// The bus keeps its P balance (its load is unserved through
  /// `demand_fail`, as in the DC model) but gets no `w = |V|²` column,
  /// no voltage bounds and no reactive balance; its lines get no
  /// voltage-drop rows (Matpower / PowerModels isolated bus, default).
  drop = 0,
  /// Legacy: full LinDistFlow rows; `vmin_pu` / `vmax_pu` with a shunt
  /// or a reactive load make the LP infeasible.
  keep = 1,
};

inline constexpr auto ldf_isolated_bus_mode_entries =
    std::to_array<EnumEntry<LdfIsolatedBusMode>>({
        {.name = "drop", .value = LdfIsolatedBusMode::drop},
        {.name = "keep", .value = LdfIsolatedBusMode::keep},
    });

[[nodiscard]] constexpr auto enum_entries(LdfIsolatedBusMode /*tag*/) noexcept
{
  return std::span {ldf_isolated_bus_mode_entries};
}

// ─── LdfRadialityForm ───────────────────────────────────────────────

/// Radiality rows (`model_options.ldf_radiality_form`).
enum class LdfRadialityForm : uint8_t
{
  scf = 0,  ///< single-commodity flow + edge count (default)
  st_scf = 1,  ///< spanning-tree parent rows + directed SCF
  mcf_st = 2,  ///< spanning tree + multi-commodity flow
};

inline constexpr auto ldf_radiality_form_entries =
    std::to_array<EnumEntry<LdfRadialityForm>>({
        {.name = "scf", .value = LdfRadialityForm::scf},
        {.name = "st_scf", .value = LdfRadialityForm::st_scf},
        {.name = "mcf_st", .value = LdfRadialityForm::mcf_st},
    });

[[nodiscard]] constexpr auto enum_entries(LdfRadialityForm /*tag*/) noexcept
{
  return std::span {ldf_radiality_form_entries};
}

// ─── LineImpedanceUnits ──────────────────────────────────────────────

/**
 * @brief Declared unit convention of `Line.resistance` / `reactance`
 * (`model_options.line_impedance_units`).
 *
 * Unset keeps the historical rule: a line with `voltage` > 0 carries
 * Ω on that kV, a line without one per-unit values, and the
 * "mixed unit systems" diagnostic flags lines with V ≤ 2 kV next to
 * lines with V ≥ 10 kV.
 *
 * - `ohm_kv`: every AC line (one with a `reactance`) must have a
 *   `voltage` > 0 kV; R / X are in Ω.  Low-voltage lines (e.g. 0.38 kV)
 *   are genuine, so the per-unit heuristic is skipped.
 * - `pu`: R / X are per unit on the system base
 *   (`ac_check_base_mva`); no line may carry a `voltage` (it would
 *   rescale X by 1/V²).
 *
 * Both are the same physics, converted to Ω/S/kV by the network
 * fingerprint and the coherence validators.  Merged planning files
 * that declare different conventions are an error.
 */
enum class LineImpedanceUnits : uint8_t
{
  ohm_kv = 0,  ///< R/X [Ω] on `Line.voltage` [kV] (voltage required)
  pu = 1,  ///< R/X [p.u.] on the system base (no `voltage`)
};

inline constexpr auto line_impedance_units_entries =
    std::to_array<EnumEntry<LineImpedanceUnits>>({
        {.name = "ohm_kv", .value = LineImpedanceUnits::ohm_kv},
        {.name = "pu", .value = LineImpedanceUnits::pu},
    });

[[nodiscard]] constexpr auto enum_entries(LineImpedanceUnits /*tag*/) noexcept
{
  return std::span {line_impedance_units_entries};
}

// ─── TinyReactanceRelScope ──────────────────────────────────────────

/**
 * @brief Population of the median behind the relative tie floor
 *        (`model_options.tiny_reactance_rel_scope`).
 *
 * - `voltage_level` (default): one median of `|X/V²|` per line voltage
 *   level; a line is compared with the lines of its own level.  The
 *   per-unit impedance of a class scales with its voltage (an LV cable
 *   or a distribution transformer sits decades above an MV section),
 *   so a pooled median is driven by the most numerous class and ties
 *   real sections of the others.
 * - `global` (legacy): one median over every line.
 */
enum class TinyReactanceRelScope : uint8_t
{
  voltage_level = 0,
  global = 1,
};

inline constexpr auto tiny_reactance_rel_scope_entries =
    std::to_array<EnumEntry<TinyReactanceRelScope>>({
        {.name = "voltage_level",
         .value = TinyReactanceRelScope::voltage_level},
        {.name = "global", .value = TinyReactanceRelScope::global},
    });

[[nodiscard]] constexpr auto enum_entries(
    TinyReactanceRelScope /*tag*/) noexcept
{
  return std::span {tiny_reactance_rel_scope_entries};
}

// ─── TinyReactanceMode ───────────────────────────────────────────────

/**
 * @brief What to do with a line whose reactance is set but is `0` or
 *        has a per-unit `|X/V²|` below
 *        `model_options.dc_line_reactance_threshold` (default 1e-6).
 *
 * Such lines are bus-bar segments, couplers, series-compensation
 * auxiliary nodes or near-zero-impedance branches.  Physically they
 * force `θ_a ≈ θ_b`, but their `x_τ` coefficient is zero or
 * numerically negligible.
 *
 * - `tie` (0, default): **zero-impedance tie**.  The KVL relation is
 *   kept without the flow term — `node_angle` emits
 *   `−θ_a + θ_b = −φ` (the off-nominal tap `τ` multiplies `x` and is
 *   therefore irrelevant; the phase shift `φ` is kept) and
 *   `cycle_basis` keeps the line as a cycle edge with `x = 0`.  The
 *   flow stays a free variable bounded by `tmax` and still enters both
 *   bus balances.  The line connects its buses for island detection
 *   and reference-angle pinning, like any AC line.
 * - `dc` (1): legacy behaviour — sub-threshold reactances are clamped
 *   to `0` and `X = 0` lines are DC links (no KVL row at all), so the
 *   LP can use them as free phase shifters.
 *
 * Only lines with NO `reactance` (unset; HVDC and PLP DC lines are
 * emitted that way) are DC links in `tie` mode.
 */
enum class TinyReactanceMode : uint8_t
{
  tie = 0,  ///< zero-impedance tie: θ_a − θ_b = φ, no flow term (default)
  dc = 1,  ///< legacy: X = 0 / tiny X is a free-flow DC link
};

inline constexpr auto tiny_reactance_mode_entries =
    std::to_array<EnumEntry<TinyReactanceMode>>({
        {.name = "tie", .value = TinyReactanceMode::tie},
        {.name = "dc", .value = TinyReactanceMode::dc},
    });

[[nodiscard]] constexpr auto enum_entries(TinyReactanceMode /*tag*/) noexcept
{
  return std::span {tiny_reactance_mode_entries};
}

// ─── TieCycleMode ────────────────────────────────────────────────────

/**
 * @brief Cycles of zero-impedance ties.
 *
 * A tie (Kirchhoff `LineKvlKind::tie` or LinDistFlow `LineLP::ldf_tie`;
 * the one test `acpf::is_lp_tie`, also the AC check merge) has a free,
 * costless flow column in both bus balances.  Two parallel ties, or any
 * loop of ties, then admit a free circulating flow: the LP is
 * degenerate in that direction and the solver's vertex reports
 * arbitrary opposite flows up to the ties' ratings (objective and
 * duals unchanged).
 *
 * - `split` (0, default): per stage, every fundamental cycle of the
 *   tie subgraph (lossless fixed ties: no expansion, no switching, not
 *   a dead end) gets one row per block `Σ_{e ∈ C} ε_e · f_e / w_e = 0`
 *   (`w_e` the tie's flow bound at the block; equal weights when one
 *   is unbounded), and the same row on the LinDistFlow reactive flows.
 *   The tie flows are then those of a network with impedances
 *   `∝ 1 / w_e`: parallel ties share a transfer in proportion to their
 *   ratings (equal ratings: equal shares) and keep their summed
 *   capacity; no circulation is left.  Angles, balances and duals are
 *   unchanged.
 * - `keep` (1): legacy LP (no row); one build-time warning lists the
 *   tie cycles.
 */
enum class TieCycleMode : uint8_t
{
  split = 0,  ///< one split row per tie cycle per block (default)
  keep = 1,  ///< legacy: degenerate, warn only
};

inline constexpr auto tie_cycle_mode_entries =
    std::to_array<EnumEntry<TieCycleMode>>({
        {.name = "split", .value = TieCycleMode::split},
        {.name = "keep", .value = TieCycleMode::keep},
    });

[[nodiscard]] constexpr auto enum_entries(TieCycleMode /*tag*/) noexcept
{
  return std::span {tie_cycle_mode_entries};
}

/**
 * @brief Big-M rule of the disjunctive KVL rows of switchable
 *        (`LineCommitment`) and candidate lines.
 *
 * `M_l` [rad] bounds the KVL deviation of line `l` while it is open
 * (`u_l = 0`, `f_l = 0`).  `Line.kvl_big_m` / `LineCommitment.kvl_big_m`
 * cap it in every mode.  `P_l` below is the shortest path between the
 * ends of `l` in the always-on existing network (lines that are neither
 * switchable nor candidates, in service in every block of the stage)
 * with edge length `|x_τ_e|·F_e + |φ_e|`, plus `|φ_l|`
 * (Binato, Pereira, Granville 2001; Fattahi, Lavaei, Atamtürk 2019);
 * `P_l = +inf` when no such path exists.
 *
 * - `per_cycle` (0): `cycle_basis`: `M_l = Σ_{e ∈ C, e ≠ l} |x_τ_e|·F_e +
 *   |Σ_e ε_e φ_e|` (`F_e` the flow-column bound of edge `e` at the
 *   block).  `node_angle`: the bus-angle span `2·θ_max + |φ_l|`.
 * - `global_theta` (1): legacy `cycle_basis` `M_C = 2·θ_max·|C| +
 *   Σ_e |φ_e|`; `node_angle` `2·θ_max + |φ_l|`.
 * - `shortest_path` (2, default): `min(per_cycle rule, P_l)`; the
 *   `per_cycle` value when `P_l` is infinite.
 */
enum class KvlBigMMode : uint8_t
{
  per_cycle = 0,  ///< cycle's own Σ |x_τ|·F (cycle_basis), angle span
  global_theta = 1,  ///< legacy 2·θ_max·|C| + Σ|φ|
  shortest_path = 2,  ///< min(per_cycle, existing-network path bound)
};

inline constexpr auto kvl_big_m_mode_entries =
    std::to_array<EnumEntry<KvlBigMMode>>({
        {.name = "per_cycle", .value = KvlBigMMode::per_cycle},
        {.name = "global_theta", .value = KvlBigMMode::global_theta},
        {.name = "shortest_path", .value = KvlBigMMode::shortest_path},
    });

[[nodiscard]] constexpr auto enum_entries(KvlBigMMode /*tag*/) noexcept
{
  return std::span {kvl_big_m_mode_entries};
}

/// How the Kirchhoff assemblers treat one line at one stage.
enum class LineKvlKind : uint8_t
{
  dc,  ///< no KVL coupling (reactance unset, or zero / tiny in `dc` mode)
  tie,  ///< zero-impedance tie: KVL row without the flow term
  ac,  ///< regular AC line: full KVL row with `x_τ = τ·X/V²`
};

/**
 * @brief Classify a line's stage reactance for KVL assembly.
 *
 * @param reactance  stage reactance `X` (nullopt = unset)
 * @param voltage    stage voltage `V` (1.0 in per-unit mode)
 * @param threshold  `dc_line_reactance_threshold` (`≤ 0` disables)
 * @param mode       `tiny_reactance_mode`
 */
[[nodiscard]] constexpr LineKvlKind classify_line_reactance(
    std::optional<double> reactance,
    double voltage,
    double threshold,
    TinyReactanceMode mode) noexcept
{
  if (!reactance.has_value()) {
    return LineKvlKind::dc;
  }
  if (*reactance == 0.0
      || (threshold > 0.0 && voltage != 0.0
          && std::abs(*reactance / (voltage * voltage)) < threshold))
  {
    return mode == TinyReactanceMode::tie ? LineKvlKind::tie : LineKvlKind::dc;
  }
  return LineKvlKind::ac;
}

// ─── PhaseShiftMode ──────────────────────────────────────────────────

/**
 * @brief How a line's phase-shift angle enters the DC KVL row
 *        (`Line.phase_shift_mode`).
 *
 * - `fixed` (default): the angle is the input `phase_shift_deg`, a
 *   constant (or per-stage) RHS of the KVL row.  The LP is unchanged.
 * - `controllable`: a phase-shifting transformer (PST) whose angle `α`
 *   is a per-block LP column bounded by
 *   `[phase_shift_min_deg, phase_shift_max_deg]`; it replaces the fixed
 *   `phase_shift_deg` in the KVL row (node_angle and cycle_basis).
 */
enum class PhaseShiftMode : uint8_t
{
  fixed = 0,  ///< constant angle `phase_shift_deg` (default)
  controllable = 1,  ///< per-block angle column within a range
};

inline constexpr auto phase_shift_mode_entries =
    std::to_array<EnumEntry<PhaseShiftMode>>({
        {.name = "fixed", .value = PhaseShiftMode::fixed},
        {.name = "controllable", .value = PhaseShiftMode::controllable},
    });

[[nodiscard]] constexpr auto enum_entries(PhaseShiftMode /*tag*/) noexcept
{
  return std::span {phase_shift_mode_entries};
}

}  // namespace gtopt
