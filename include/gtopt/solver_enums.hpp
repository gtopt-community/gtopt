// SPDX-License-Identifier: Apache-2.0
/**
 * @file      solver_enums.hpp
 * @brief     Named enum types for LP solver options
 * @date      2026-03-29
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Licensed under the
 *            Apache License 2.0 (GTOpt Extension SDK), see LICENSING.md
 *
 * Defines all enum types used by SolverOptions.  Extracted from
 * solver_options.hpp so that the struct definition stays focused on
 * the option fields.
 */

#pragma once

#include <array>
#include <cstdint>
#include <format>
#include <optional>
#include <span>
#include <string_view>

#include <gtopt/enum_option.hpp>

namespace gtopt
{

// --- SolverLogMode ----------------------------------------------------------

/**
 * @brief Controls whether and how solver log files are written.
 *
 * - `nolog`:    No solver log files are written (default).
 * - `detailed`: Separate log files per scene/phase/aperture, using the
 *               naming pattern `<solver>_sc<N>_ph<N>[_ap<N>].log`.
 *               Each thread writes to its own file -- no locking required.
 */
enum class SolverLogMode : uint8_t
{
  nolog = 0,  ///< No solver log files (default)
  detailed = 1,  ///< Separate log files per scene/phase/aperture
};

inline constexpr auto log_mode_entries =
    std::to_array<EnumEntry<SolverLogMode>>({
        {.name = "nolog", .value = SolverLogMode::nolog},
        {.name = "detailed", .value = SolverLogMode::detailed},
    });

/// ADL customization point for NamedEnum concept
[[nodiscard]] constexpr auto enum_entries(SolverLogMode /*tag*/) noexcept
{
  return std::span {log_mode_entries};
}

// --- LPAlgo -----------------------------------------------------------------

/**
 * @brief Enumeration of linear programming solution algorithms
 */
enum class LPAlgo : uint8_t
{
  /** @brief Use the solver's default algorithm */
  default_algo = 0,

  /** @brief Use the primal simplex algorithm */
  primal = 1,

  /** @brief Use the dual simplex algorithm */
  dual = 2,

  /** @brief Use the interior point (barrier) algorithm */
  barrier = 3,

  /** @brief Sentinel value for iteration/validation */
  last_algo = 4,
};

/**
 * @brief Compile-time table mapping each LPAlgo enumerator to its name.
 *
 * Excludes the sentinel @c last_algo value.
 */
inline constexpr auto lp_algo_entries = std::to_array<EnumEntry<LPAlgo>>({
    {.name = "default", .value = LPAlgo::default_algo},
    {.name = "primal", .value = LPAlgo::primal},
    {.name = "dual", .value = LPAlgo::dual},
    {.name = "barrier", .value = LPAlgo::barrier},
});

/// ADL customization point for NamedEnum concept
[[nodiscard]] constexpr auto enum_entries(LPAlgo /*tag*/) noexcept
{
  return std::span {lp_algo_entries};
}

/// Return the next algorithm in the LP fallback cycle:
/// barrier → dual → primal → barrier.  `default_algo` and `last_algo`
/// both map to `dual` (the cycle starts as if the input were barrier).
///
/// Used by `LinearInterface::initial_solve` / `resolve` to walk the
/// algorithm space when the primary algorithm fails to reach optimal.
/// Lives in this header so it is `constexpr`-testable in isolation
/// without spinning up an LP backend.
[[nodiscard]] constexpr LPAlgo next_fallback_algo(LPAlgo current) noexcept
{
  switch (current) {
    case LPAlgo::barrier:
      return LPAlgo::dual;
    case LPAlgo::dual:
      return LPAlgo::primal;
    case LPAlgo::primal:
      return LPAlgo::barrier;
    case LPAlgo::default_algo:
    case LPAlgo::last_algo:
      return LPAlgo::dual;
  }
  return LPAlgo::dual;
}

// --- SolverScaling -----------------------------------------------------------

/**
 * @brief Solver-internal scaling strategy.
 *
 * Controls whether and how the LP solver applies matrix scaling before
 * solving.  Each backend maps these values to its native parameter:
 *
 * | SolverScaling | CPLEX SCAIND      | HiGHS simplex_scale_strategy | CLP |
 * |---------------|-------------------|------------------------------|-----|
 * | none          | -1                | 0 (off)                      | 0   |
 * | automatic     |  0 (equilibration)| default (2, equilibration)   | 3   |
 * | aggressive    |  1 (aggressive)   | 3 (forced equilibration)     | 2   |
 *
 * HiGHS `automatic` restores HiGHS's own default value instead of writing
 * a number.  Gurobi, MindOpt, SCIP and cuOpt ignore the option.
 */
enum class SolverScaling : uint8_t
{
  none = 0,  ///< Disable solver-internal scaling
  automatic = 1,  ///< Solver's default/auto strategy (recommended)
  aggressive = 2,  ///< Aggressive equilibration (for high-kappa LPs)
};

inline constexpr auto solver_scaling_entries =
    std::to_array<EnumEntry<SolverScaling>>({
        {.name = "none", .value = SolverScaling::none},
        {.name = "automatic", .value = SolverScaling::automatic},
        {.name = "aggressive", .value = SolverScaling::aggressive},
    });

/// ADL customization point for NamedEnum concept
[[nodiscard]] constexpr auto enum_entries(SolverScaling /*tag*/) noexcept
{
  return std::span {solver_scaling_entries};
}

// --- CrossoverMode -----------------------------------------------------------

/**
 * @brief Barrier crossover strategy after an interior-point (barrier) solve.
 *
 * Decides whether the solver crosses over from the barrier interior point to a
 * basic (vertex) solution, and — when it does — which crossover runs.  Each
 * backend maps these to its native parameters:
 *
 * | CrossoverMode | CPLEX SolutionType + BarCrossAlg | HiGHS run_crossover |
 * |---------------|----------------------------------|---------------------|
 * | automatic     | AUTO(0) + automatic(0)           | on                  |
 * | primal        | AUTO(0) + primal(1)              | on                  |
 * | dual          | AUTO(0) + dual(2)                | on                  |
 * | none          | NONBASIC(2) — keep interior pt   | off                 |
 *
 * `automatic` (default) lets the solver pick the cheaper of primal/dual.
 * `primal` is currently the best crossover for the GTEP barrier solves when a
 * basis IS needed, so the internal vertex-dual paths request it explicitly.
 * `none` keeps the interior point (no crossover) for speed — its duals are the
 * analytic-center multipliers.  Note: CPLEX's deprecated `BarCrossAlg = -1`
 * ("no crossover") is NOT how `none` is expressed — `CPXsetintparam` rejects
 * that value; `none` maps to `SolutionType = NONBASIC` instead.
 */
enum class CrossoverMode : uint8_t
{
  automatic = 0,  ///< Cross over; let the solver choose primal/dual (default)
  primal = 1,  ///< Cross over via primal crossover
  dual = 2,  ///< Cross over via dual crossover
  none = 3,  ///< No crossover — keep the barrier interior (non-basic) point
};

inline constexpr auto crossover_mode_entries =
    std::to_array<EnumEntry<CrossoverMode>>({
        {.name = "auto", .value = CrossoverMode::automatic},
        {.name = "primal", .value = CrossoverMode::primal},
        {.name = "dual", .value = CrossoverMode::dual},
        {.name = "none", .value = CrossoverMode::none},
    });

/// ADL customization point for NamedEnum concept
[[nodiscard]] constexpr auto enum_entries(CrossoverMode /*tag*/) noexcept
{
  return std::span {crossover_mode_entries};
}

// --- KappaMode ---------------------------------------------------------------

/**
 * @brief How the basis condition number (kappa) is obtained after a solve.
 *
 * gtopt reads kappa after every solve (logs, SDDP numerics monitoring).
 *
 * - `estimate` (default): the solver's cheap estimate.  HiGHS: Hager
 *   estimate (`getKappa(exact=false)`); CPLEX: `CPX_KAPPA`.
 * - `exact`: the exact value, for diagnostics.  HiGHS:
 *   `getKappa(exact=true)`, one FTRAN per basis row (the plugin's
 *   behaviour before 2026-11; ~75 % of HiGHS CPU on CEN SDDP cells);
 *   CPLEX: `CPX_EXACT_KAPPA`.
 * - `off`: never computed (kappa reported as unavailable).
 *
 * - Gurobi: `Kappa` / `KappaExact`.  OSI/CLP: estimate and exact both
 *   return its dual-error proxy.  MindOpt, SCIP, cuOpt: no kappa query
 *   (always unavailable).
 *
 * `off` is honoured above the backend too: LinearInterface does not call
 * the backend at all.  With any mode, kappa is read once per solve.
 */
enum class KappaMode : uint8_t
{
  estimate = 0,  ///< Cheap estimate (default)
  exact = 1,  ///< Exact condition number (expensive)
  off = 2,  ///< Not computed
};

inline constexpr auto kappa_mode_entries = std::to_array<EnumEntry<KappaMode>>({
    {.name = "estimate", .value = KappaMode::estimate},
    {.name = "exact", .value = KappaMode::exact},
    {.name = "off", .value = KappaMode::off},
});

/// ADL customization point for NamedEnum concept
[[nodiscard]] constexpr auto enum_entries(KappaMode /*tag*/) noexcept
{
  return std::span {kappa_mode_entries};
}

// --- BarrierSolver -----------------------------------------------------------

/**
 * @brief Which interior-point implementation runs `algorithm = barrier`.
 *
 * Only backends that ship more than one IPM read it; the others ignore it.
 *
 * - `auto` (default): IPX on HiGHS, in every method (monolithic, SDDP,
 *   cascade): the barrier gtopt ran before HiPO was shipped.  HiPO is an
 *   opt-in (under `auto` = HiPO the eflow SDDP forward
 *   pass stalled at a lower bound of 11.6111 vs the 11.7222 golden).
 * - `ipx`: HiGHS IPX (serial, basis-preconditioned CG).
 * - `hipo`: HiGHS HiPO (multithreaded), shipped with gtopt since 1.4.0.
 *   Falls back to IPX when the HiGHS build has no HiPO.
 */
enum class BarrierSolver : uint8_t
{
  automatic = 0,  ///< gtopt default: IPX (HiPO only on request, #1111)
  ipx = 1,  ///< HiGHS IPX
  hipo = 2,  ///< HiGHS HiPO
};

inline constexpr auto barrier_solver_entries =
    std::to_array<EnumEntry<BarrierSolver>>({
        {.name = "auto", .value = BarrierSolver::automatic},
        {.name = "ipx", .value = BarrierSolver::ipx},
        {.name = "hipo", .value = BarrierSolver::hipo},
    });

/// ADL customization point for NamedEnum concept
[[nodiscard]] constexpr auto enum_entries(BarrierSolver /*tag*/) noexcept
{
  return std::span {barrier_solver_entries};
}

/// The IPM a barrier solve runs: `auto` (or unset) is IPX, in every
/// method; HiPO only when asked for.
[[nodiscard]] constexpr BarrierSolver resolve_barrier_solver(
    std::optional<BarrierSolver> bs) noexcept
{
  const auto v = bs.value_or(BarrierSolver::automatic);
  return v == BarrierSolver::automatic ? BarrierSolver::ipx : v;
}

// --- DualPricing -------------------------------------------------------------

/**
 * @brief Dual simplex pricing (edge-weight) rule.
 *
 * Picks how the dual simplex chooses the leaving row.  Acts on dual simplex
 * solves only (barrier and primal simplex ignore it), so on the SDDP passes
 * it matters for the warm aperture / forward re-solves, which are dual
 * simplex.  Backend mapping:
 *
 * | DualPricing | CPLEX `Simplex_DGradient` | HiGHS dual edge weight |
 * |-------------|---------------------------|------------------------|
 * | automatic   | 0                         | -1 (choose)            |
 * | dantzig     | 1 (standard)              | 0                      |
 * | devex       | 5                         | 1                      |
 * | steepest    | 2                         | 2                      |
 *
 * (HiGHS: `simplex_dual_edge_weight_strategy`.)  Other backends ignore it
 * (one warning per process).  Unset, the `SolverOptions` default, touches
 * no parameter.
 */
enum class DualPricing : uint8_t
{
  automatic = 0,  ///< Solver's own choice (explicitly requested)
  dantzig = 1,  ///< Dantzig (largest infeasibility), cheapest per pivot
  devex = 2,  ///< Devex approximate steepest edge
  steepest = 3,  ///< Steepest edge (exact norms)
};

inline constexpr auto dual_pricing_entries =
    std::to_array<EnumEntry<DualPricing>>({
        {.name = "auto", .value = DualPricing::automatic},
        {.name = "dantzig", .value = DualPricing::dantzig},
        {.name = "devex", .value = DualPricing::devex},
        {.name = "steepest", .value = DualPricing::steepest},
    });

/// ADL customization point for NamedEnum concept
[[nodiscard]] constexpr auto enum_entries(DualPricing /*tag*/) noexcept
{
  return std::span {dual_pricing_entries};
}

// --- MipStartEffort ----------------------------------------------------------

/**
 * @brief Effort level applied to an injected MIP-start (warm incumbent).
 *
 * Controls how hard the backend works to validate / complete / repair a
 * supplied starting integer solution before branch-and-cut.  Mirrors the
 * CPLEX `CPX_MIPSTART_*` effort levels; other backends map it as closely
 * as their native start API allows (or ignore it).
 *
 * - `check_feasibility` (default): the backend tests the start and keeps it
 *   only if it is feasible — a discarded start costs nothing, so this is the
 *   zero-risk default.  CPLEX: `CPX_MIPSTART_CHECKFEAS`.
 * - `solve_fixed`: fix the supplied integer values and solve the residual LP
 *   (the dispatch) to complete the start.  CPLEX: `CPX_MIPSTART_SOLVEFIXED`.
 * - `solve_mip`: solve a bounded sub-MIP around the start.  CPLEX:
 *   `CPX_MIPSTART_SOLVEMIP`.
 * - `repair`: run the backend's start-repair heuristic on a slightly
 *   infeasible start.  CPLEX: `CPX_MIPSTART_REPAIR`.
 * - `no_check`: trust the start verbatim (fastest, unsafe).  CPLEX:
 *   `CPX_MIPSTART_NOCHECK`.
 */
enum class MipStartEffort : uint8_t
{
  check_feasibility = 0,  ///< Test feasibility, keep only if feasible (default)
  solve_fixed = 1,  ///< Fix integers, solve the residual dispatch LP
  solve_mip = 2,  ///< Solve a bounded sub-MIP around the start
  repair = 3,  ///< Repair a slightly-infeasible start
  no_check = 4,  ///< Trust the start verbatim (fastest, unsafe)
};

inline constexpr auto mip_start_effort_entries =
    std::to_array<EnumEntry<MipStartEffort>>({
        {.name = "check_feasibility",
         .value = MipStartEffort::check_feasibility},
        {.name = "solve_fixed", .value = MipStartEffort::solve_fixed},
        {.name = "solve_mip", .value = MipStartEffort::solve_mip},
        {.name = "repair", .value = MipStartEffort::repair},
        {.name = "no_check", .value = MipStartEffort::no_check},
    });

/// ADL customization point for NamedEnum concept
[[nodiscard]] constexpr auto enum_entries(MipStartEffort /*tag*/) noexcept
{
  return std::span {mip_start_effort_entries};
}

}  // namespace gtopt

// Specialize std::formatter for LPAlgo using its canonical name
namespace std
{
template<>
struct formatter<gtopt::LPAlgo> : formatter<string_view>
{
  template<typename FormatContext>
  auto format(gtopt::LPAlgo algo, FormatContext& ctx) const
  {
    return formatter<string_view>::format(gtopt::enum_name(algo), ctx);
  }
};
template<>
struct formatter<gtopt::SolverLogMode> : formatter<string_view>
{
  template<typename FormatContext>
  auto format(gtopt::SolverLogMode mode, FormatContext& ctx) const
  {
    return formatter<string_view>::format(gtopt::enum_name(mode), ctx);
  }
};
template<>
struct formatter<gtopt::SolverScaling> : formatter<string_view>
{
  template<typename FormatContext>
  auto format(gtopt::SolverScaling scaling, FormatContext& ctx) const
  {
    return formatter<string_view>::format(gtopt::enum_name(scaling), ctx);
  }
};
template<>
struct formatter<gtopt::MipStartEffort> : formatter<string_view>
{
  template<typename FormatContext>
  auto format(gtopt::MipStartEffort effort, FormatContext& ctx) const
  {
    return formatter<string_view>::format(gtopt::enum_name(effort), ctx);
  }
};
template<>
struct formatter<gtopt::CrossoverMode> : formatter<string_view>
{
  template<typename FormatContext>
  auto format(gtopt::CrossoverMode mode, FormatContext& ctx) const
  {
    return formatter<string_view>::format(gtopt::enum_name(mode), ctx);
  }
};
}  // namespace std
