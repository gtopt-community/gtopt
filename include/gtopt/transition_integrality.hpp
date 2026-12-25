/**
 * @file      transition_integrality.hpp
 * @brief     Integrality of the commitment startup / shutdown / tier columns
 * @date      2026-11-25
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A Commitment has status u, startup v and shutdown w per period.  u is
 * always integer on a MIP build.  The logic row
 * `u[p] − u[p−1] = v[p] − w[p]` and the exclusion `v + w ≤ 1` alone admit
 * v = w = ½ for a unit that stays on (or off), which the start / stop ramp
 * terms (SU·v, SD·w) and user rows on startup / shutdown reward, so v / w
 * must be integer for the formulation to be exact (UnitCommitment.jl's
 * Gar1962 model: binary `switch_on` / `switch_off`).
 *
 * `transition_integrality`:
 *  - `auto` (default): binary (exact).
 *  - `continuous`: always continuous in [0, 1] (smaller MIP, not exact
 *    with start / stop ramps).
 *  - `binary`: always binary.
 *  - `selective`: binary only for the units that need it, continuous
 *    elsewhere (see below).
 *
 * `selective` (2026-12-17, CEN PCP 12 h UC: 3,984 binaries instead of
 * 10,344, HiGHS 1,200 s instead of 3,038 s at the same 0.5 % gap):
 * v / w are built continuous and, once the whole (scene, phase) LP is
 * assembled, `promote_selective_transitions` declares binary every v / w
 * of a unit whose start / stop columns enter any row other than its own
 * logic, exclusion, min up / down (incl. cross-stage) and max-starts
 * rows, or carry a negative cost: ramp rows with SU·v / SD·w, startup
 * tier rows, power-based rows, min-starts rows, user / PAMPL rows.  The
 * decision reads the finished LP, so it does not depend on the order in
 * which elements and user constraints are assembled.  For the other
 * units, with u binary, C1 and C3 give v − w ∈ {−1, 0, 1}: v − w = ±1
 * forces the pair integral, and v − w = 0 leaves v = w = x ∈ [0, ½].
 * Lowering both to 0 keeps C1 (difference unchanged), C3 and every
 * min up / down / max-starts row feasible (lowering v or w only relaxes
 * them: Σu − n·v ≥ 0, Σu + n·w ≤ n, Σv ≤ N) and changes the objective by
 * −(c_v + c_w)·x ≤ 0, so such a tie is a solution of the exact model with
 * the same or a lower cost.  The output (`add_transition_sol_integer`)
 * removes the common part min(v, w) of every pair before snapping, so the
 * written startup / shutdown are the exact model's 0 / 1.
 *
 * History: on 2026-11-25 the rows `v ≤ u`, `w ≤ 1 − u`
 * (`transition_status_rows`) were added and `auto` kept v / w continuous
 * while they were on.  They were removed on 2026-11-26 (redundant in a
 * MIP with binary v / w; on the CEN PCP case they made the relaxed LP
 * degenerate with a near-singular basis, and CPLEX declared feasible LPs
 * infeasible), so `auto` is binary again, as it was with the rows off.
 * The key `transition_status_rows` is still parsed and ignored with a
 * warning.
 *
 * `startup_tier_integrality` (hot / warm / cold start selectors y):
 *  - `continuous` (default): with v / w integral, the tier rows
 *    (Σ y = v, cumulative offline-window rows) form an interval matrix,
 *    hence totally unimodular, so the optimal vertices are integral.
 *  - `integer`: declared binary.
 *
 * `relax`, `continuous_phases` and `--no-mip` relax every one of them
 * whatever the mode.  Set globally in `model_options` or per unit in
 * `Commitment`; the per-unit value wins.
 */

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <variant>

#include <gtopt/basic_types.hpp>
#include <gtopt/enum_option.hpp>

namespace gtopt
{

/// Integrality of the commitment startup / shutdown columns.
enum class TransitionIntegrality : std::uint8_t
{
  automatic = 0,  ///< Binary (default; exact)
  continuous = 1,  ///< Always continuous in [0, 1]
  binary = 2,  ///< Always binary
  /// Binary only where a non-structural row or a negative cost needs it
  selective = 3,
};

inline constexpr auto transition_integrality_entries =
    std::to_array<EnumEntry<TransitionIntegrality>>({
        {.name = "auto", .value = TransitionIntegrality::automatic},
        {.name = "continuous", .value = TransitionIntegrality::continuous},
        {.name = "binary", .value = TransitionIntegrality::binary},
        {.name = "selective", .value = TransitionIntegrality::selective},
    });

[[nodiscard]] constexpr auto enum_entries(
    TransitionIntegrality /*tag*/) noexcept
{
  return std::span {transition_integrality_entries};
}

/// Whether v / w are declared integer when built (before any relax) for
/// the mode: `auto` and `binary` → binary, `continuous` → continuous,
/// `selective` → continuous at build, binary later for the units that
/// need it (`transition_cols_selective`).
[[nodiscard]] constexpr bool transition_cols_binary(
    TransitionIntegrality mode) noexcept
{
  return mode != TransitionIntegrality::continuous
      && mode != TransitionIntegrality::selective;
}

/// Whether v / w are built continuous and promoted to binary per unit
/// after the LP assembly (`selective`).
[[nodiscard]] constexpr bool transition_cols_selective(
    TransitionIntegrality mode) noexcept
{
  return mode == TransitionIntegrality::selective;
}

/// JSON value of the removed `transition_status_rows` key (a bool or a
/// name): still parsed so old inputs load, then ignored with a warning.
using BoolOrName = std::variant<bool, Name>;
using OptBoolOrName = std::optional<BoolOrName>;

/// Integrality of the hot / warm / cold startup-tier selectors.
enum class StartupTierIntegrality : std::uint8_t
{
  continuous = 0,  ///< Continuous in [0, 1] (default; TU tier rows)
  integer = 1,  ///< Binary
};

inline constexpr auto startup_tier_integrality_entries =
    std::to_array<EnumEntry<StartupTierIntegrality>>({
        {.name = "continuous", .value = StartupTierIntegrality::continuous},
        {.name = "integer", .value = StartupTierIntegrality::integer},
    });

[[nodiscard]] constexpr auto enum_entries(
    StartupTierIntegrality /*tag*/) noexcept
{
  return std::span {startup_tier_integrality_entries};
}

}  // namespace gtopt
