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

  /**
   * @brief Explicitly request the solver's own automatic / concurrent LP
   *        method (CPLEX `CPX_ALG_AUTOMATIC`, HiGHS `solver = choose`,
   *        Gurobi / MindOpt `Method = -1`, cuOpt CONCURRENT).
   *
   * Unlike @c default_algo (unset: the backend's `optimal_options()`
   * decide, barrier for CPLEX) this is an explicit user choice and
   * survives the overlay on the backend defaults.  CLP / CBC and SCIP
   * have no automatic method and run their default (noted once).
   */
  automatic = 4,

  /** @brief Sentinel value for iteration/validation */
  last_algo = 5,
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
    {.name = "automatic", .value = LPAlgo::automatic},
});

/// ADL customization point for NamedEnum concept
[[nodiscard]] constexpr auto enum_entries(LPAlgo /*tag*/) noexcept
{
  return std::span {lp_algo_entries};
}

/// True when @p algo may solve an LP by barrier: `barrier`, the unset
/// default (which picks barrier on the SDDP / CPLEX LPs) or the solver's
/// own `automatic` choice (which may pick barrier or concurrent).  Used
/// to decide whether a pass needs crossover for a vertex.
[[nodiscard]] constexpr bool may_run_barrier(LPAlgo algo) noexcept
{
  return algo == LPAlgo::barrier || algo == LPAlgo::default_algo
      || algo == LPAlgo::automatic;
}

/// Return the next algorithm in the LP fallback cycle:
/// barrier → dual → primal → barrier.  `default_algo`, `automatic` and
/// `last_algo` map to `dual` (the cycle starts as if the input were
/// barrier): a failed automatic solve falls back to an explicit method.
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
    case LPAlgo::automatic:
    case LPAlgo::last_algo:
      return LPAlgo::dual;
  }
  return LPAlgo::dual;
}

/// The next algorithm of the fallback cycle (next_fallback_algo()) that
/// the backend runs differently from @p current: @p native maps a gtopt
/// algorithm to the one the backend actually runs
/// (`SolverBackend::native_lp_algo`).  Skips the steps that would repeat
/// the method that just failed: cuOpt runs `default`, `dual` and `primal`
/// all as dual simplex, so a failed default solve goes to `barrier`
/// instead of re-running dual simplex twice (#1214).  With the
/// identity map this is next_fallback_algo().
template<class NativeAlgo>
[[nodiscard]] constexpr LPAlgo next_distinct_fallback_algo(
    LPAlgo current, const NativeAlgo& native) noexcept
{
  const LPAlgo ran = native(current);
  LPAlgo next = next_fallback_algo(current);
  // the cycle has three algorithms: at most two steps to leave `ran`
  for (int step = 0; step < 2 && native(next) == ran; ++step) {
    next = next_fallback_algo(next);
  }
  return next;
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
 * a number.  cuOpt maps only `none` with the PDLP method (Curtis-Reid
 * scaling off, `pdlp_hyper_enable_curtis_reid_scaling = false`); Gurobi,
 * MindOpt and SCIP ignore the option.
 *
 * `auto_equilibrated` is the default (an unset `solver_options.scaling`
 * means the same).  It never reaches a backend: `LinearInterface` resolves
 * it per solve (`resolve_solver_scaling`, solver_scaling_policy.hpp) to
 * `none` when gtopt equilibrated the LP, the LP carries no cut rows, the
 * planning method is monolithic and the backend reports a measured gain
 * (`SolverBackend::skip_scaling_when_equilibrated`: HiGHS simplex, cuOpt
 * PDLP), else to the backend's default (`automatic`).  A fallback retry
 * of an LP whose auto mode gave `none` runs with `automatic`.  Explicit
 * `automatic` keeps the behaviour before the auto mode.
 *
 * `auto_equilibrated_with_cuts` (opt-in) is `auto_equilibrated` without
 * the cut-row exception: a monolithic LP that carries boundary / hot-start
 * cut rows (normalised by `add_row` on their alpha pivot) still gets
 * `none` when the other conditions hold.  Measured on cuOpt PDLP (CEN PCP
 * week 2026-05-17 with boundary cuts: optimal in 24 s with Curtis-Reid
 * off, still at 1e-3 relative gap after 1300 s with it on).  SDDP /
 * cascade phase LPs are unaffected (they never skip).
 */
enum class SolverScaling : uint8_t
{
  none = 0,  ///< Disable solver-internal scaling
  automatic = 1,  ///< Solver's default/auto strategy
  aggressive = 2,  ///< Aggressive equilibration (for high-kappa LPs)
  /// Default: `none` where gtopt's equilibration makes the solver's own
  /// scaling a measured loss (monolithic, equilibrated, no cut rows,
  /// HiGHS simplex / cuOpt PDLP), else `automatic`.
  auto_equilibrated = 3,
  /// `auto_equilibrated` that also skips the solver's scaling on a
  /// monolithic LP carrying (boundary / hot-start) cut rows.
  auto_equilibrated_with_cuts = 4,
};

inline constexpr auto solver_scaling_entries =
    std::to_array<EnumEntry<SolverScaling>>({
        {.name = "none", .value = SolverScaling::none},
        {.name = "automatic", .value = SolverScaling::automatic},
        {.name = "aggressive", .value = SolverScaling::aggressive},
        {.name = "auto_equilibrated",
         .value = SolverScaling::auto_equilibrated},
        {.name = "auto_equilibrated_with_cuts",
         .value = SolverScaling::auto_equilibrated_with_cuts},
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
 * - Gurobi: `Kappa` / `KappaExact`.  MindOpt, SCIP, cuOpt and OSI
 *   (CLP / CBC): no kappa query (always unavailable; CLP's
 *   largestDualError() is a dual error, not a condition number).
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
 * - `auto` (default): on HiGHS, HiPO in the monolithic method
 *   (`PlanningOptionsLP::monolithic_solver_options` writes it) and IPX in
 *   SDDP and cascade (#1111: with HiPO the eflow SDDP forward pass
 *   stalled at a lower bound of 11.6111 vs the 11.7222 golden).
 * - `ipx`: HiGHS IPX (serial, basis-preconditioned CG).
 * - `hipo`: HiGHS HiPO (multithreaded), shipped with gtopt since 1.4.0.
 *   Falls back to IPX when the HiGHS build has no HiPO.
 */
enum class BarrierSolver : uint8_t
{
  automatic = 0,  ///< HiPO in the monolithic method, else IPX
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

/// The IPM a barrier solve runs: `auto` (or unset) is IPX (#1111).  The
/// monolithic options never get here with `auto`: they carry `hipo`.
[[nodiscard]] constexpr BarrierSolver resolve_barrier_solver(
    std::optional<BarrierSolver> bs) noexcept
{
  const auto v = bs.value_or(BarrierSolver::automatic);
  return v == BarrierSolver::automatic ? BarrierSolver::ipx : v;
}

// --- HipoEngine --------------------------------------------------------------

/**
 * @brief Which engine of HiGHS HiPO runs (`barrier_solver = hipo`).
 *
 * Only the gtopt HiGHS fork ships two engines (its option `hipo_engine`,
 * whose own default is `v1`); any other HiGHS has one and ignores this.
 *
 * - `auto` (default): `adaptive`, gtopt's choice for its LPs and MIPs.
 * - `v1`: the HiPO of HiGHS 1.16.1 (fixed regularisation).  Stalls on
 *   large unit-commitment LPs and leaves the end of the solve to IPX.
 * - `adaptive`: the HiPO after HiGHS 1.16.1 (regularisation adapted to the
 *   accuracy of each Newton system).
 */
enum class HipoEngine : uint8_t
{
  automatic = 0,  ///< gtopt default: adaptive
  v1 = 1,  ///< HiPO of HiGHS 1.16.1
  adaptive = 2,  ///< HiPO after HiGHS 1.16.1
};

inline constexpr auto hipo_engine_entries =
    std::to_array<EnumEntry<HipoEngine>>({
        {.name = "auto", .value = HipoEngine::automatic},
        {.name = "v1", .value = HipoEngine::v1},
        {.name = "adaptive", .value = HipoEngine::adaptive},
    });

/// ADL customization point for NamedEnum concept
[[nodiscard]] constexpr auto enum_entries(HipoEngine /*tag*/) noexcept
{
  return std::span {hipo_engine_entries};
}

/// The HiPO engine gtopt asks for: `auto` (or unset) is `adaptive`.
[[nodiscard]] constexpr HipoEngine resolve_hipo_engine(
    std::optional<HipoEngine> engine) noexcept
{
  const auto v = engine.value_or(HipoEngine::automatic);
  return v == HipoEngine::automatic ? HipoEngine::adaptive : v;
}

// --- MipRootDiving -----------------------------------------------------------

/**
 * @brief Whether HiGHS dives for a first MIP solution at the root node.
 *
 * Only the gtopt HiGHS fork (option `mip_heuristic_root_diving`) has it.
 * The values are the fork's own; `auto` leaves the choice to the fork,
 * which decides from the structure of the model.
 */
enum class MipRootDiving : int8_t
{
  automatic = -1,  ///< the fork decides (gtopt default)
  off = 0,  ///< no root dive
  early = 1,  ///< before the root separation
  late = 2,  ///< after the other root heuristics
};

inline constexpr auto mip_root_diving_entries =
    std::to_array<EnumEntry<MipRootDiving>>({
        {.name = "auto", .value = MipRootDiving::automatic},
        {.name = "off", .value = MipRootDiving::off},
        {.name = "early", .value = MipRootDiving::early},
        {.name = "late", .value = MipRootDiving::late},
    });

/// ADL customization point for NamedEnum concept
[[nodiscard]] constexpr auto enum_entries(MipRootDiving /*tag*/) noexcept
{
  return std::span {mip_root_diving_entries};
}

// --- BasisLu -----------------------------------------------------------------

/**
 * @brief Which sparse LU factorises the simplex basis.
 *
 * Only a gtopt HiGHS fork built with gtopt-lu has a choice.
 *
 * - `auto` (default): `gtlu` for an LP where the solver has it; `native`
 *   for a MIP and for every other solver.
 * - `native`: the solver's own LU (HiGHS: HFactor).
 * - `gtlu`: gtopt-lu.
 */
enum class BasisLu : uint8_t
{
  automatic = 0,  ///< gtlu for an LP, native for a MIP
  native = 1,  ///< the solver's own LU
  gtlu = 2,  ///< gtopt-lu
};

inline constexpr auto basis_lu_entries = std::to_array<EnumEntry<BasisLu>>({
    {.name = "auto", .value = BasisLu::automatic},
    {.name = "native", .value = BasisLu::native},
    {.name = "gtlu", .value = BasisLu::gtlu},
});

/// ADL customization point for NamedEnum concept
[[nodiscard]] constexpr auto enum_entries(BasisLu /*tag*/) noexcept
{
  return std::span {basis_lu_entries};
}

/// The LU gtopt asks for: `auto` (or unset) is `gtlu` for an LP and
/// `native` for a MIP: a fuzz of small MIPs found one where HiGHS with
/// gtopt-lu proved a wrong optimum.
[[nodiscard]] constexpr BasisLu resolve_basis_lu(std::optional<BasisLu> lu,
                                                 bool is_mip) noexcept
{
  const auto v = lu.value_or(BasisLu::automatic);
  if (v != BasisLu::automatic) {
    return v;
  }
  return is_mip ? BasisLu::native : BasisLu::gtlu;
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
