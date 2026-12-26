/**
 * @file      mip_start_dive.hpp
 * @brief     Relaxation-guided propagation dive + verify/repair MIP start
 * @date      2026-11-23
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * The default MIP-start generator.  It turns the solved LP relaxation into a
 * start that is FEASIBLE for the MIP (not merely "near-feasible"), in three
 * generic, solver-agnostic stages:
 *
 *   1. **Dive** (`propagation_dive`): fix the integer columns one at a time
 *      in relaxation-confidence order (integral cells first, then fractional
 *      cells by decreasing distance from 1/2) to their rounded relaxation
 *      value, running activity-based bound propagation over EVERY row of the
 *      flat LP after each fixing.  A fixing that propagates to a conflict is
 *      undone and the opposite value tried; a cell where both values conflict
 *      is deferred.  Pure-integer structure — configuration exclusivity
 *      (Σ u ≤ 1), plant-config ⇒ unit rows, min up/down windows, u/v/w
 *      logic, fixed status, `u ≤ 0` operational rows — is thus satisfied by
 *      construction, with no element names or PAMPL knowledge.  Mixed rows
 *      (reserve gated by u, Pmin·u ≤ p) propagate through the continuous
 *      bounds.
 *   2. **Verify** (`solve_fixed_integer_lp`): fix every integer column to the
 *      candidate and solve the continuous LP.  Optimal ⇒ the start is a
 *      feasible MIP solution and its objective is the start's TRUE cost.
 *   3. **Repair** when the fixed LP is infeasible: an *elastic* LP (integer
 *      columns relaxed back to their bounds, objective + M·|x − candidate|)
 *      names the integer cells that must move; they are re-targeted and
 *      re-dived first, for a bounded number of rounds.  If that still fails,
 *      a bounded sub-MIP frees only those cells and the integer columns of
 *      the still-violated pure-integer rows (+ their short-row neighbours)
 *      and keeps the rest fixed.
 *
 * Every LP/MIP solve goes through `LinearInterface` (bounds, objective,
 * `resolve`), so the stage works on every backend; the propagation needs the
 * retained flat LP (`LinearInterface::flat_lp_snapshot`) and degrades to the
 * legacy round + domain rules when it is absent.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <expected>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <gtopt/basis.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/error.hpp>
#include <gtopt/solver_backend.hpp>
#include <gtopt/solver_enums.hpp>

namespace gtopt
{

class LinearInterface;
struct FlatLinearProblem;
struct MipStartContext;
struct MipStartDive;
struct SolverOptions;

/// Input of `propagation_dive`.  All dense spans are in RAW LP space.
struct DiveInput
{
  const FlatLinearProblem* flat {nullptr};  ///< CSC matrix (required)
  std::span<const double> col_low {};  ///< live column lower bounds
  std::span<const double> col_upp {};  ///< live column upper bounds
  std::span<const double> row_low {};  ///< live row lower bounds
  std::span<const double> row_upp {};  ///< live row upper bounds
  std::span<const int> int_cols {};  ///< integer column indices
  /// Dense target vector (size ncols): integer entries are the values the
  /// dive tries first; continuous entries are copied to the output.
  std::span<const double> target {};
  /// Dense priority (size ncols): integer columns are fixed in DECREASING
  /// priority order (ties by index).
  std::span<const double> priority {};
  /// Solver infinity: |bound| >= this is treated as unbounded.
  double infinity {1e20};
  /// Rows longer than this are not propagated (aggregate rows — propagating
  /// them per fixing is quadratic and they rarely carry combinatorial
  /// structure).  The fixed-LP verify still checks them.
  std::size_t max_row_length {2000};
  /// Propagation work budget in matrix-entry visits; 0 ⇒ 200 × nnz.
  std::size_t work_limit {0};
};

/// Outcome of `propagation_dive`.
struct DiveOutput
{
  /// Dense candidate (size ncols): integer columns fixed, continuous copied
  /// from `DiveInput::target`.
  std::vector<double> values {};
  int fixed {0};  ///< cells fixed to their target by the dive
  int flipped {0};  ///< cells fixed to the opposite value (target conflicted)
  int forced {0};  ///< cells fixed by propagation of other fixings
  int deferred {0};  ///< cells where both values conflicted (set blindly)
  int ignored_rows {0};  ///< rows dropped (root conflict / too long)
  bool budget_exhausted {false};  ///< propagation stopped on the work limit
  std::size_t work {0};  ///< matrix-entry visits spent
};

/// Relaxation-guided fix-and-propagate dive (stage 1).  See the file header.
[[nodiscard]] DiveOutput propagation_dive(const DiveInput& in);

/// Rows of `flat` whose nonzeros are ALL integer columns ("pure-integer"
/// rows: exclusivity, min up/down, logic, …) violated by `values` beyond
/// `tol · max(1, |rhs|)`.  A cheap exact check of the combinatorial part of
/// a candidate — the rows the legacy rounded start broke on PCP.
[[nodiscard]] std::vector<int> violated_integer_rows(
    const FlatLinearProblem& flat,
    std::span<const double> row_low,
    std::span<const double> row_upp,
    std::span<const int> int_cols,
    std::span<const double> values,
    double infinity = 1e20,
    double tol = 1e-6);

/// Group `rows` by their label family (`class:constraint`), for logging.
/// Rows without a label land in `"unlabeled"`.
[[nodiscard]] std::map<std::string, int> row_families(
    const LinearInterface& li, std::span<const int> rows);

/// Default `dive.verify_accept_tol`: relative primal infeasibility, i.e.
/// the measured max violation over max(1, max|x|).
inline constexpr DefaultRef<double> dive_default_verify_accept_tol {
    "monolithic.mip-start.dive",
    "verify-accept-tol",
};

/// Largest |x| that may loosen the relative test of
/// `fixed_lp_point_acceptable`: a feasible week of the CEN has max|x| of
/// about 2e6; the point of a diverging barrier reaches 4e12 and would make
/// any violation look small.
inline constexpr double dive_accept_max_scale = 1e7;
/// Complementarity bound of `fixed_lp_point_acceptable`, relative to
/// max(1, |objective|).
inline constexpr double dive_accept_comp_tol = 1e-6;

/// Is the measured point of an unclear fixed-integer LP a feasible, nearly
/// optimal one?  Primal violation <= @p tol x max(1, min(max|x|,
/// `dive_accept_max_scale`)) and, when reported, complementarity <=
/// `dive_accept_comp_tol` x max(1, |obj|).  Measured on CEN weeks: stalled
/// feasible points 5.9e-5 / 7.3e-3 over 1.8e6 with complementarity below
/// 1e-4; diverged ones on infeasible LPs 1.3e3 over 3.7e12 and 4.2e5 over
/// 5.1e6, with complementarity 7e12 and 3e20.
[[nodiscard]] inline bool fixed_lp_point_acceptable(const SolutionQuality& q,
                                                    double tol) noexcept
{
  const double scale = std::max(1.0, std::min(q.max_x, dive_accept_max_scale));
  if (!(q.primal_infeas <= tol * scale)) {
    return false;  // also a NaN
  }
  return !q.comp_slack
      || *q.comp_slack <= dive_accept_comp_tol * std::max(1.0, std::abs(q.obj));
}

/// Duals of a fixed-integer LP solved to optimality (raw LP units).
struct FixedLpDuals
{
  std::vector<double> row_dual {};
  std::vector<double> col_cost {};
  double obj_raw {0.0};  ///< raw objective of the same solve
};

/// Result of a fixed-integer LP solve.
struct FixedLpResult
{
  bool feasible {false};  ///< the fixed LP solved to optimality
  /// A stop was requested (`mip_start_stop_requested`) and the solve did not
  /// end optimal: neither feasible nor infeasible, no crossover retry.
  bool interrupted {false};
  /// A no-crossover barrier ended neither optimal nor proven infeasible
  /// and was not retried (`unclear_retry` false): not feasible, repair.
  bool unclear {false};
  /// `feasible` by the measured quality of an unclear interior point
  /// (`accept_primal_tol`), not by the solver's status: the objective is that
  /// of a feasible but not optimal point.
  bool accepted_by_quality {false};
  std::optional<double> obj {};  ///< physical objective when feasible
  std::vector<double> solution {};  ///< complete raw primal when feasible
  /// Optimal basis of the fixed LP when feasible (unset: backend without
  /// basis I/O).  Read before the integer bounds are restored.
  std::optional<Basis> basis {};
  /// Duals of the fixed LP; set only when the solver ended optimal (never
  /// for a point accepted by quality).
  std::optional<FixedLpDuals> duals {};
};

/// Whether the MIP-start pipeline must stop at once: a process stop was
/// requested (SIGTERM / SIGINT / API stop, `ProcessControl::stop_requested`)
/// or the solver interrupt word is raised.  An interrupted solve is never an
/// infeasibility verdict and never retried; every stage returns no start, so
/// the monolithic MIP solve that follows sees the stop and ends.
[[nodiscard]] bool mip_start_stop_requested() noexcept;

/// Fix every `int_cols` column of `li` to `round(candidate[j])` (clamped to
/// its bounds), solve the continuous LP with `opts`, and restore the original
/// bounds.  Precondition: integrality is RELAXED on `li`.
///
/// The verify needs only the status, the objective and the primal, never a
/// basis, so the default options (`make_verify_lp_options`) solve by barrier
/// WITHOUT crossover.  Status classification of such a no-basis solve:
///  - optimal (CPLEX `CPX_STAT_OPTIMAL`, HiGHS `kOptimal`, ...) ⇒ feasible;
///    CPLEX `CPX_STAT_OPTIMAL_INFEAS` counts as optimal under
///    `accept_optimal_infeas` (default true), as on every other gtopt LP;
///  - proven primal infeasible ⇒ infeasible (the candidate needs repair);
///  - a stop request (`mip_start_stop_requested`) after a non-optimal
///    solve ⇒ `interrupted`, never infeasible, no retry;
///  - anything else (an interior point that missed its tolerances: HiGHS
///    `kUnknown`, a CPLEX numerical / abort status) sets `unclear`.  With
///    `unclear_retry` false (the default, `dive.verify_unclear_retry`
///    unset) it is returned as not feasible, so the caller repairs the
///    candidate (the elastic LP decides); on the daily weekly UC the
///    barrier diverged on an infeasible fixed LP and the crossover retry
///    then ran a primal phase I for more than 95 min.  With
///    `unclear_retry` true the LP is re-solved ONCE with barrier + primal
///    crossover (`force_barrier_crossover`) and that solve decides (the
///    behaviour before 2026-12-20).
/// Before either, an unclear point whose MEASURED primal infeasibility
/// (`SolverBackend::solution_quality`: max violation of every row and bound)
/// passes `fixed_lp_point_acceptable` with `accept_primal_tol` (> 0; 0 = off)
/// is a feasible start: a start needs primal feasibility only, never optimality
/// or duals (`FixedLpResult::accepted_by_quality`; its objective is an upper
/// bound of the fixed LP's optimum).  No dual of such a point is ever
/// published.
[[nodiscard]] FixedLpResult solve_fixed_integer_lp(
    LinearInterface& li,
    std::span<const int> int_cols,
    std::span<const double> candidate,
    const SolverOptions& opts,
    bool unclear_retry = false,
    double accept_primal_tol = 0.0);

/// Solve the LP relaxation of the MIP start with @p opts.  A barrier WITHOUT
/// crossover that ends not optimal is solved again by barrier + primal
/// crossover, and only that solve may enter the algorithm-fallback ladder of
/// @p opts.  The ladder itself goes on with a simplex from scratch and without
/// presolve: on a CEN 24 h unit commitment (211 k rows) HiPO was optimal in
/// 21 s, the postsolved duals missed the tolerance (6e-4 relative), and the
/// simplex was still in phase 1 after minutes; the crossover takes seconds.
/// Not solved again after a stop request or a time-out.
/// @return the result of the last solve; `li.is_optimal()` has its verdict.
[[nodiscard]] std::expected<int, Error> solve_relaxation_lp(
    LinearInterface& li, const SolverOptions& opts);

/// Free also the integer cells that share a row of at most 64 columns with a
/// cell free on entry (@p free_mask, 1 = free): the neighbourhood of the repair
/// sub-MIP, one row further per call.  @return whether a cell was added.
[[nodiscard]] bool widen_free_cells(const FlatLinearProblem& flat,
                                    std::span<const char> is_int,
                                    std::span<char> free_mask);

/// Solves made by one `solve_elastic_lp` call, and whether the last one was
/// stopped by its time limit.
struct ElasticLpStats
{
  int solves {0};
  bool timed_out {false};
  /// The returned point comes from a solve that ended neither optimal nor
  /// at its time limit, taken by its measured quality (`accept_primal_tol`).
  bool accepted_by_quality {false};
};

/// Elastic LP: keep integrality relaxed, add `penalty · |x_j − candidate_j|`
/// for every integer column at a bound in the candidate (as a linear
/// objective term toward that bound) to the original objective, solve, and
/// restore the objective.  `penalty <= 0` solves a PURE feasibility LP
/// instead (original costs zeroed, unit deviation weights) — the default:
/// better conditioned, and primal feasible from the relaxation basis.
/// A barrier solve without crossover that ends not optimal is re-solved once
/// with barrier + primal crossover, except when it was stopped by its
/// `opts.time_limit` (`stopped_by_time_limit`): the limit keeps the MIP's
/// time, so a time-out goes straight to the next stage.
/// Before that re-solve, a point whose measured primal infeasibility passes
/// `fixed_lp_point_acceptable` with @p accept_primal_tol (> 0; 0 = off) is
/// used as it is: the repair reads the column values only.  HiGHS HiPO
/// solves the presolved elastic LP of a CEN 24 h unit commitment to
/// optimality, and the postsolved point has dual infeasibilities of 0.03
/// but primal ones below 2e-6: its status became "Unknown", and each
/// re-solve with crossover took 106-120 s against 19-41 s.
/// @param stats when given, receives the number of solves and whether the
///   last one was stopped by the time limit.
/// @param held integer cells (1 = held, by column) fixed at the candidate in
///   place of being moved; empty = none.
/// @return the raw primal of the elastic LP, or empty on failure.
[[nodiscard]] std::vector<double> solve_elastic_lp(
    LinearInterface& li,
    std::span<const int> int_cols,
    std::span<const double> candidate,
    double penalty,
    const SolverOptions& opts,
    ElasticLpStats* stats = nullptr,
    double accept_primal_tol = 0.0,
    std::span<const char> held = {});

/// Solver options of the elastic repair LP, derived from `lp_opts` (the
/// verify LP's options before their barrier override: no fallback ladder,
/// no `.prm`) and `dopts.elastic_algorithm`.  `barrier` (default): cold
/// barrier (no advanced basis), WITHOUT crossover unless
/// `dopts.elastic_crossover` (then `force_barrier_crossover`, the previous
/// behaviour); the repair reads only the column values, and a no-crossover
/// result that is not optimal is re-solved once with barrier + primal
/// crossover (`solve_elastic_lp`).  `primal` / `dual`: that simplex, warm from
/// the basis resident on the LP (the relaxation's; the previous behaviour was
/// `primal`).  `default`: the backend's own choice, cold.
[[nodiscard]] SolverOptions elastic_lp_options(SolverOptions lp_opts,
                                               const MipStartDive& dopts);

/// Solver options of the fixed-integer verify LP, derived from `relax_opts`
/// (the LP relaxation's options): no algorithm-fallback ladder, no `.prm`,
/// cold (no advanced basis).  `dopts.verify_crossover` unset / false
/// (default): barrier WITHOUT crossover (`crossover = none`) — the verify
/// needs no basis, and on the daily weekly UC (CPLEX, ~950 k rows, ~70 k
/// binaries) the forced primal crossover ended with primal infeasibility
/// ~900 and a devex simplex cleanup of more than 50 min after a fast
/// barrier.  true: the previous options, dual simplex overridden by
/// `force_barrier_crossover` (barrier + primal crossover, vertex solution),
/// with `crossover = primal` even when `relax_opts` says `none`.
[[nodiscard]] SolverOptions make_verify_lp_options(SolverOptions relax_opts,
                                                   const MipStartDive& dopts);

/// Solver options of the vertex polish (`dive.polish_vertex`), derived from
/// `relax_opts`, by `algo` (`dive.polish_algorithm`, default dual):
///  - dual / primal: WARM simplex (`advanced_basis = true`, the relaxation
///    basis is re-installed first; fixing integer bounds keeps it dual
///    feasible), no barrier crossover;
///  - barrier: cold barrier with FORCED crossover (the relaxation's
///    threads; the crossover delivers the vertex), no basis;
///  - default: the backend's choice, cold.
/// Always: no algorithm-fallback ladder, no `.prm`.  Its optimal answer is
/// a vertex, exact to the solver tolerances.
[[nodiscard]] SolverOptions make_polish_lp_options(SolverOptions relax_opts,
                                                   LPAlgo algo = LPAlgo::dual);

/// True when the polish under `algo` starts from the relaxation basis
/// (dual / primal simplex).
[[nodiscard]] constexpr bool polish_uses_basis(LPAlgo algo) noexcept
{
  return algo == LPAlgo::dual || algo == LPAlgo::primal;
}

/// Default floor [s] of the repair sub-MIP time limit.
inline constexpr double kSubMipTimeLimitFloor = 120.0;
/// Default repair sub-MIP time limit, in multiples of the LP relaxation
/// solve time.  The sub-MIP's root LP is that relaxation with most integers
/// fixed, which barely shrinks a network UC (on the CEN PCP day the root LP
/// took 98-119 s against 127 s for the relaxation), so a fixed limit below
/// the relaxation time stops the sub-MIP before its root is solved.
inline constexpr double kSubMipRelaxFactor = 4.0;

/// Time limit [s] of the repair sub-MIP: `configured` when set (the user's
/// explicit `dive.sub_mip_time_limit`), else
/// `max(kSubMipTimeLimitFloor, kSubMipRelaxFactor × relax_seconds)`.
[[nodiscard]] double repair_sub_mip_time_limit(std::optional<double> configured,
                                               double relax_seconds) noexcept;

/// Default floor [s] of the elastic repair LP time limit.
inline constexpr double kElasticTimeLimitFloor = 120.0;
/// Default elastic repair LP time limit, in multiples of the LP relaxation
/// solve time.  The elastic LP is the relaxation's matrix with another
/// objective; a cold barrier + crossover solves it in about one relaxation
/// time on a national weekly UC, so a solve still running after twice
/// that is stalled (HiGHS, same week: HiPO "no progress", then a primal
/// clean-up from the interior point that ran for 3 h).
inline constexpr double kElasticRelaxFactor = 2.0;

/// Time limit [s] of one elastic repair LP solve (dive and unserved guard).
///  - `configured` > 0: that value (the user's `dive.elastic_time_limit`);
///  - `configured` <= 0: no own limit, the solve inherits `inherited` (the
///    relaxation's `time_limit`; the behaviour before the option);
///  - unset (default): `max(kElasticTimeLimitFloor, kElasticRelaxFactor ×
///    relax_seconds)`.
/// An own limit never exceeds `inherited` when that is set (> 0): the
/// solve's whole budget still caps every stage.  @return nullopt = no limit.
[[nodiscard]] std::optional<double> repair_elastic_lp_time_limit(
    std::optional<double> configured,
    double relax_seconds,
    std::optional<double> inherited) noexcept;

struct CommitmentRunInfo;

/// Elastic-repair targets rounded PER UNIT (`dive.repair_by_unit`, default).
///
/// The elastic LP is a relaxation: on a commitment unit it moves the status
/// (u), startup (v) and shutdown (w) cells by small fractions (on the CEN
/// PCP week: u +0.15, +0.11, +0.05 over three hours, with fractional
/// shutdowns in between).  Rounding each moved cell on its own (ceil up,
/// floor down) gives a pattern that breaks `u[t] - u[t-1] = v[t] - w[t]`;
/// the propagation dive then undoes part of it, and the repair needs another
/// round.  Per unit, only u is rounded (a u cell the elastic LP raises goes
/// to ceil, one it lowers to floor, the rest keep the candidate), and v / w
/// are DERIVED from the rounded u (v = max(0, u[t] - u[t-1]),
/// w = max(0, u[t-1] - u[t]), u[-1] = `initial_status`).  All the unit's
/// cells get priority `2 + max |el - cand|` over the unit, so the dive fixes
/// the unit as a whole before other cells.
///
/// For every unit with a moved u, v or w cell whose rounded u differs from
/// the candidate, writes `target` / `priority` of its u, v, w cells and sets
/// `handled` on them (the caller rounds the other moved cells per cell).  A
/// unit whose moved cells are only v / w with u unchanged after rounding is
/// left to the per-cell rounding.  Column indices outside the spans are
/// skipped.  A cell counts as moved only when |elastic - cand| exceeds
/// `move_tol` (`dive.repair_move_tol`): smaller moves are the elastic LP's
/// residual, not a repair.  @return the number of units rounded.
[[nodiscard]] int unit_repair_targets(std::span<const CommitmentRunInfo> units,
                                      std::span<const double> cand,
                                      std::span<const double> elastic,
                                      std::span<double> target,
                                      std::span<double> priority,
                                      std::span<char> handled,
                                      double move_tol = 1e-6);

/// Default of `dive.repair_move_tol`.
inline constexpr DefaultRef<double> k_default_repair_move_tol {
    "monolithic.mip-start.dive",
    "repair-move-tol",
};

/// `dive.repair_move_tol` resolved: unset or not a positive finite number
/// gives the default.
[[nodiscard]] double resolve_repair_move_tol(std::optional<double> v) noexcept;

/// Integer target of one cell from its elastic-LP value: `cand` when the
/// move is at most `move_tol`, else ceil(el - 1e-6) for a raise and
/// floor(el + 1e-6) for a lowering.
[[nodiscard]] double repair_cell_target(double cand,
                                        double el,
                                        double move_tol) noexcept;

/// Summary of a dive run, for the pipeline report and logs.
struct DiveSummary
{
  bool verified {false};  ///< the returned start's fixed LP is feasible
  std::optional<double> start_obj {};  ///< its physical objective
  int repair_rounds {0};  ///< elastic repair rounds run
  bool sub_mip_used {false};  ///< the bounded sub-MIP produced the start
  int sub_mip_widenings {0};  ///< times its free cells were proven too few
  /// Integer cells held at the candidate, proven unable to repair it, while
  /// the elastic LP repaired the others (0 = not needed).
  int held_cells {0};
  /// `dive.polish_vertex`: the verified start is the optimal VERTEX of its
  /// fixed-integer LP (warm dual simplex), exact to the solver tolerances.
  bool vertex {false};
  /// Seconds of the vertex polish (unset = it did not run).
  std::optional<double> polish_seconds {};
  /// Time limit [s] the repair sub-MIP ran with (unset = it did not run).
  std::optional<double> sub_mip_time_limit {};
  /// Time limit [s] of each elastic repair LP solve (unset = no elastic
  /// round ran, or it ran without a limit).
  std::optional<double> elastic_time_limit {};
  int violated_int_rows_rounded {-1};  ///< plain rounding (−1 = unchecked)
  int violated_int_rows_dive {-1};  ///< after the dive (−1 = unchecked)
  bool propagated {false};  ///< the dive ran with propagation
  /// A stop was requested: the dive returned no start at once.
  bool interrupted {false};
  /// The first dive candidate (dense raw, before any verify / repair); empty
  /// when the dive produced none.  The unserved-energy guard compares it
  /// with an unguarded dive to tell whether its floors changed the dive.
  std::vector<double> first_candidate {};
  /// Optimal basis of the verified start's fixed-integer LP (unset when not
  /// verified or the backend has no basis I/O).
  std::optional<Basis> verify_basis {};
  /// Duals of the same LP as the returned start (`mip_start.
  /// reuse_verify_solution`); unset when that LP did not end optimal.
  std::optional<FixedLpDuals> verify_duals {};
};

/// Run the full dive → verify → repair stage on a solved, integrality-relaxed
/// LP relaxation.  @return the dense raw start (verified feasible when
/// `summary.verified`), or `std::nullopt` when the relaxation has no primal.
[[nodiscard]] std::optional<std::vector<double>> dive_mip_start(
    MipStartContext& ctx, DiveSummary& summary);

}  // namespace gtopt
