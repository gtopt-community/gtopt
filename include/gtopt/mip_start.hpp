/**
 * @file      mip_start.hpp
 * @brief     Initial-MIP-solution (warm-start) generation & injection pipeline
 * @date      2026-06-23
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * A generalized, solver-agnostic framework that, before the monolithic MIP
 * solve, runs two independently-toggleable stages:
 *
 *   A. **Relaxation analysis** — solve the LP relaxation (under its own solver
 *      options), check feasibility, optionally report the saturated / binding
 *      constraints, and apply the `on_infeasible` policy (stop / warn /
 *      feasopt-diagnose).
 *   B. **Integer injection** — when `mip_start.enabled`, compute a starting
 *      integer solution from the relaxation via a pluggable
 *      `MipStartGenerator` and inject it as a backend MIP start.
 *
 * The pipeline operates IN PLACE on the live `LinearInterface` (relax → solve →
 * round → restore integrality), never cloning — see the design note in
 * `apply_mip_start`.  All start vectors are dense and in RAW LP column space.
 */

#pragma once

#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtopt/basis.hpp>
#include <gtopt/builtin_defaults.hpp>
#include <gtopt/domain_rules.hpp>
#include <gtopt/error.hpp>
#include <gtopt/mip_start_dive.hpp>
#include <gtopt/monolithic_options.hpp>
#include <gtopt/solver_options.hpp>

namespace gtopt
{

class LinearInterface;
struct FlatLinearProblem;
struct MipStartContext;

namespace detail
{
/// Round `v` to the nearest integer biased by `threshold` (a relaxed binary at
/// `v` rounds up iff `v >= threshold`), then clamp to `[lb, ub]`.  The generic,
/// domain-agnostic rounding step (stage 1) — any solver does this.
[[nodiscard]] double round_with_threshold(double v,
                                          double threshold,
                                          double lb,
                                          double ub) noexcept;

/// Stage 1 + 2 of the MIP-start pipeline: round the relaxation's integer
/// columns (`round_with_threshold`) and apply the default domain commitment-
/// repair pipeline (`make_default_domain_rules`, built per-call from
/// `ctx.opts.domain_rules`) to the result.  Continuous columns are kept at
/// their relaxation value.  Returns the dense raw candidate start (empty iff
/// the relaxation has no primal).  Used by the default round+rules generator.
[[nodiscard]] std::vector<double> rounded_start_with_rules(
    const MipStartContext& ctx, std::string_view generator_name);

/// Load `ctx.opts.seed_solution_file` (when set) and apply it to `values`
/// through `SeedCommitmentRule` (clamped to the column bounds of `ctx.li`),
/// logging one summary: "MIP-start seed: loaded N statuses (G by generator,
/// C by commitment), overrode K targets", plus one warning with the counts
/// of rows that matched nothing / a non-integer commitment.  A seed that
/// cannot be loaded is a warning, never an error.  @return K (0 when no
/// seed).
int apply_commitment_seed(const MipStartContext& ctx,
                          std::span<double> values,
                          std::string_view generator_name);

/// Why the stage-A LP relaxation ended without an optimum.
struct RelaxationFailure
{
  /// Primal infeasibility was proven (the only case where a conflict
  /// diagnosis, `on_infeasible = feasopt`, makes sense).
  bool proven_infeasible {false};
  /// Verdict and solver status, e.g. "was abandoned by the solver (cuopt
  /// status 6 'numerical error')"; completes "MIP-start: LP relaxation ".
  std::string reason {};
};

/// Describe a relaxation solve that ended without an optimum from the
/// `LinearInterface` status (@p status: 1 abandoned, 2 infeasible, 3 other
/// non-optimal), the proven primal / dual infeasibility flags, the solver
/// name and its native status @p raw (`raw_solver_status`; a negative code
/// is left out) and the resolve error text @p error_message (appended when
/// not empty).  Before, every such outcome was reported as "infeasible",
/// also a crossover numerical error or a time limit.
[[nodiscard]] RelaxationFailure describe_relaxation_failure(
    int status,
    bool prim_infeasible,
    bool dual_infeasible,
    std::string_view solver,
    const std::pair<int, std::string>& raw,
    std::string_view error_message);

/// Outcome of `check_start_proves_mip`.
struct ProvenStartCheck
{
  bool proven {false};  ///< the MIP solve can be skipped
  double gap_abs {0.0};  ///< start_obj − lower_bound (physical units)
  double gap_rel {0.0};  ///< gap_abs / |start_obj| (0 when start_obj = 0)
  double tolerance {0.0};  ///< accepted gap_abs (after the safety factor)
  double margin {0.0};  ///< error of the bound, added to gap_abs in the test
  std::string reason {};  ///< why not proven (empty when proven)
};

/// Whether the relaxation bound proves a verified start optimal within the
/// MIP gap (`MipStartSkipProven`).  Minimisation, physical objective units.
/// @p lower_bound is the bound the SOLVER proved for the relaxation
/// (`LinearInterface::best_bound`: its dual objective), solved WITHOUT the
/// unserved-guard floors (Stage 0) — never the primal objective of the
/// relaxation, which at a loose tolerance can lie above the bound.
/// @p start_obj comes from the start's fixed-integer LP.  Proven iff both
/// are finite, `start_obj − lower_bound ≥ −1e-9 · max(1, |start_obj|)` (a
/// bound above the start means inconsistent numbers: no skip) and
/// `start_obj − lower_bound + bound_error ≤ gap_factor · max(rel_tol ·
/// |start_obj|, abs_tol)` (@p rel_tol / @p abs_tol: the MIP's `mip_gap` /
/// `mip_gap_abs`, physical units), the unset gaps counting as 0.  Not
/// proven without a bound, when neither gap is set, or when @p gap_factor
/// is outside (0, 1].  @p bound_error (>= 0) is the estimated error of an
/// approximate bound (`SolverBound::error`): the gap must hold with the
/// bound that much lower.
[[nodiscard]] ProvenStartCheck check_start_proves_mip(
    std::optional<double> lower_bound,
    std::optional<double> start_obj,
    std::optional<double> rel_tol,
    std::optional<double> abs_tol,
    double gap_factor,
    double bound_error = 0.0);

/// Move every NONBASIC column status of @p basis to the bound its value
/// @p x sits at under the bounds @p lb / @p ub (at_upper when `x` is within
/// @p tol of `ub` and not of `lb`, at_lower when within @p tol of `lb`,
/// unchanged otherwise; a fixed column `lb == ub` is at_lower).  Basic
/// columns and rows are kept.  Used to carry the verify LP's basis, solved
/// under the unserved-guard floors, over to the LP without them: a column
/// nonbasic at its floor whose value equals its upper bound becomes
/// nonbasic at that upper bound instead of dropping to the lifted lower
/// bound.  @return the number of statuses changed.
std::size_t adapt_basis_to_values(Basis& basis,
                                  std::span<const double> x,
                                  std::span<const double> lb,
                                  std::span<const double> ub,
                                  double tol = 1e-9);

/// Outcome of `check_floor_multipliers`.
struct FloorMultiplierCheck
{
  bool negligible {true};  ///< the floors do not price anything
  int priced {0};  ///< floors with a multiplier above the tolerance
  double max_multiplier {0.0};  ///< largest floor multiplier (raw)
  /// Largest objective decrease that lifting the floors can give (raw):
  /// the sum of multiplier x (floor - original lower bound).
  double obj_bound {0.0};
};

/// Whether the optimal primal-dual point of an LP solved with the lower
/// bound of the columns @p cols raised from @p old_low to @p floor is also
/// optimal for the LP without the floors (minimisation, raw LP units).
///
/// The multiplier of a lower bound is the positive part of the reduced cost
/// @p col_cost.  Lifting the floors keeps the point primal feasible and the
/// duals dual feasible, and lowers the dual objective by `obj_bound`, so the
/// point is optimal within `obj_bound`.  An objective bound alone would let
/// a small load carry a wrong price, so EACH multiplier must also be within
/// @p tol x (1 + @p max_obj_coeff), the dual feasibility test of an
/// interior point method.  Negligible iff both hold (the bound against
/// @p tol x max(1, |@p obj_raw|)).  A column whose floor is not above its
/// original lower bound is skipped.
[[nodiscard]] FloorMultiplierCheck check_floor_multipliers(
    std::span<const int> cols,
    std::span<const double> old_low,
    std::span<const double> floor,
    std::span<const double> col_cost,
    double obj_raw,
    double max_obj_coeff,
    double tol);

/// @p relax_opts with the optimality, feasibility and barrier tolerances of
/// @p solve_opts (the options of the MIP solve; unset = backend default).
/// A loose `mip_start.relax.solver_options.barrier_eps` is fine for a
/// relaxation that only guides the rounding, not for the fixed-integer LPs
/// of the start, whose solution can be the published one.
[[nodiscard]] SolverOptions with_solve_tolerances(
    SolverOptions relax_opts, const SolverOptions& solve_opts);

/// Whether the objective of the start's verify LP is the objective of the
/// MIP incumbent with the same integers, within 1e-4 x max(1, |incumbent|)
/// (an interior solution is that far from the vertex at most).  If not, one
/// of the two solutions is not optimal for the fixed-integer LP.
[[nodiscard]] bool start_matches_incumbent(double start_obj,
                                           double incumbent_obj) noexcept;
}  // namespace detail

/// Tolerance of `detail::check_floor_multipliers` in the pipeline.
inline constexpr double mip_start_floor_multiplier_tolerance = 1e-6;

/// Outcome of the MIP-start pipeline (for logging / tests).
/// Default `unserved_guard.tolerance` (raw LP units of a served-load column,
/// MW for a demand column): the shedding the start may add per column above
/// the relaxation's.  1e-6 (the barrier's own feasibility tolerance) left
/// the verify LP with ZERO slack on 23 212 fixed floors: CPLEX's barrier
/// without crossover ended CPX_STAT_NUM_BEST on a feasible start.  1e-3 MW
/// per column-block is 0.1 kW: at most ~23 MWh of shedding over the 23 212
/// columns of the CEN 168 h week (1e-6 of its ~2.4e7 MWh demand, ~1e4 USD
/// at the 467 USD/MWh failure cost, 1e-5 of the objective), far below the
/// MIP gap.
inline constexpr DefaultRef<double> mip_start_default_floor_tolerance {
    "monolithic.mip-start.unserved-guard",
    "tolerance",
};

struct MipStartReport
{
  bool relaxation_solved {false};  ///< stage A solved the LP relaxation
  bool relaxation_feasible {false};  ///< the relaxation was feasible
  bool injected {false};  ///< a start was accepted by the backend
  /// The relaxation's optimal basis was handed to the MIP solve with the
  /// start (`inject.root_basis`): it gives the MIP its first dual bound.
  bool root_basis_set {false};
  /// PRIMAL objective of the LP relaxation (if solved), physical units: an
  /// estimate, not a bound (see `relax_bound`).
  std::optional<double> relax_obj {};
  /// Lower bound of the MIP that the relaxation proved (its dual
  /// objective), physical units; empty when the solver proved none.
  std::optional<SolverBound> relax_bound {};
  std::string source {};  ///< generator name that produced the start
  /// The injected start was VERIFIED feasible (its fixed-integer LP solved to
  /// optimality) — only the `dive` generator verifies.
  bool start_verified {false};
  /// Physical objective of the verified start (its fixed-integer LP).
  std::optional<double> start_obj {};
  int repair_rounds {0};  ///< dive elastic-repair rounds run
  bool sub_mip_used {false};  ///< the dive's repair sub-MIP produced the start
  int sub_mip_widenings {0};  ///< times its free cells were proven too few
  int held_cells {0};  ///< cells proven useless and held in the last rounds
  /// The verified start is an exact vertex (`dive.polish_vertex`).
  bool start_vertex {false};
  /// Seconds of the vertex polish (unset = it did not run).
  std::optional<double> polish_seconds {};
  /// Time limit [s] the dive's repair sub-MIP ran with (unset = it did not
  /// run).
  std::optional<double> sub_mip_time_limit {};
  /// Wall-clock seconds of the LP relaxation solve (0 = not solved).
  double relax_seconds {0.0};
  /// Violated pure-integer rows of the plain rounded relaxation / of the dive
  /// candidate (−1 = not checked: no retained flat LP).
  int violated_int_rows_rounded {-1};
  int violated_int_rows_dive {-1};
  /// Unserved-energy guard outcome: unset = the guard did not run (off,
  /// no served-load columns, file replay); true = the injected start sheds no
  /// more load than the LP relaxation; false = no such start was found (the
  /// unguarded start was injected, or nothing under `drop_on_fail`).
  std::optional<bool> unserved_guard_ok {};
  /// The guard failed and the whole start pipeline was re-run without the
  /// floors (`unserved_guard.rerun_unguarded`, or no guarded candidate).
  bool guard_rerun {false};
  /// A stop was requested (SIGTERM / API stop) during the pipeline: it
  /// returned at once, nothing was injected and no verdict on the start was
  /// drawn; the MIP solve that follows sees the same stop.
  bool interrupted {false};
  /// LP-relaxation values (raw) of the served-load columns handed to
  /// `apply_mip_start`, in the same order; empty when no relaxation was
  /// solved.  The post-MIP unserved check (`check_unserved_after_mip`) uses
  /// them as the reference of avoidable shedding.
  std::vector<double> relax_served_load {};
  /// The relaxation bound proves the verified start within the MIP gap
  /// (`skip_proven`, see `detail::check_start_proves_mip`): the caller may
  /// skip the MIP solve.  Set only with `skip_proven.enabled`.
  bool mip_proven {false};
  /// The caller skipped the MIP solve (`SystemLP::resolve`; false when the
  /// start's final fixed-integer LP failed and the MIP ran after all).
  bool mip_skipped {false};
  /// The start's verify LP solution was published as the final one
  /// (`reuse_verify_solution`): no final fixed-integer LP was solved.
  bool solution_reused {false};
  /// Relative gap start vs relaxation (unset = not computed).
  std::optional<double> proven_gap_rel {};
  /// Error of the relaxation bound added to that gap in the test, relative
  /// to the start's objective; 0 for a bound that is not approximate.
  double proven_margin_rel {0.0};
  /// The verified start, dense raw (the primal of its fixed-integer LP),
  /// kept for the final fixed-integer LP (`skip_proven` /
  /// `reuse_verify_basis`); empty when the start is not verified or both
  /// options are off.  The caller releases it after use.
  std::vector<double> start_solution {};
  /// Optimal basis of the start's fixed-integer LP, adapted to the bounds
  /// without the unserved-guard floors (`detail::adapt_basis_to_values`);
  /// unset when the backend has no basis I/O or `reuse_verify_basis` is
  /// off.  The caller releases it after use.
  std::optional<Basis> start_basis {};
  /// Duals of the start's fixed-integer LP, valid WITHOUT the
  /// unserved-guard floors (`detail::check_floor_multipliers`); unset when
  /// `reuse_verify_solution` is off, the verify did not end optimal or a
  /// floor carries a multiplier.  The caller releases it after use.
  std::optional<FixedLpDuals> start_duals {};
};

/// Outcome of the post-MIP unserved-energy check.
struct UnservedCheckReport
{
  bool ran {false};  ///< the check measured a MIP result
  /// The reference was the LP relaxation (else: the load upper bounds).
  bool relaxation_reference {false};
  double initial_unserved_mwh {0.0};  ///< excess unserved energy, first MIP
  double initial_cost {0.0};  ///< its objective cost (physical units)
  double final_unserved_mwh {0.0};  ///< excess unserved energy, final MIP
  double final_cost {0.0};  ///< its objective cost (physical units)
  int rounds {0};  ///< tightened re-solves run
  std::optional<double> final_mip_gap {};  ///< last relative gap applied
  /// The final result still sheds load the gap could hide (reported).
  bool accepted_with_unserved {false};
};

/// Context handed to a generator.  Precondition: `li` holds an OPTIMAL
/// LP-relaxation solution and its integer columns are currently relaxed to
/// continuous; `int_cols` is the snapshot of those columns' raw indices.
struct MipStartContext
{
  LinearInterface& li;
  const SolverOptions& relax_opts;
  std::span<const int> int_cols;
  const MipStartOptions& opts;
  std::span<const CommitmentRunInfo> commitments;
  /// Per storage-injection unit (reservoir-fed hydro / battery discharge) the
  /// `PeakInjectionRule` reads — status columns + per-block peak flags.  Empty
  /// unless `mip_start.domain_rules.peak_injection.enabled` is on (the
  /// `SystemLP::resolve` hook fills it).
  std::span<const PeakInjectionInfo> injections;
  /// The flattened LP (CSC matrix + bounds + objective + integer markers),
  /// supplied for generators that build a *second* solver model in process
  /// (e.g. `scip_repair`).  Column index j here equals raw LP column j, so the
  /// produced start maps 1:1 onto the dense start vector.  `nullptr` for
  /// generators that operate purely on `li` (the round+rules / file paths).
  const FlatLinearProblem* flat_lp {nullptr};
  /// RAW indices of the penalised served-load columns (demand `load` /
  /// failure-curve tranche columns; failure = upper bound − value) the
  /// unserved-energy guard floors at their relaxation value.  Empty ⇒ the
  /// guard is a no-op.  Filled by the `SystemLP::resolve` hook.
  std::span<const int> served_load_cols {};
  /// Snapshot of the LP-relaxation primal (raw).  When non-empty the
  /// generators read the relaxation from here instead of `li`, so bound edits
  /// made before they run (the unserved-energy guard's floors) cannot
  /// invalidate it.  Empty ⇒ read `li.get_col_sol_raw()`.
  std::span<const double> relax_sol {};
  /// Wall-clock seconds the LP relaxation solve took (0 = not measured).
  /// The dive's repair sub-MIP re-solves that relaxation as its root LP, so
  /// its default time limit scales with this (`repair_sub_mip_time_limit`).
  double relax_seconds {0.0};
};

/// Pluggable strategy that turns the solved LP relaxation into a dense
/// raw-space starting column vector (size == `get_numcols()`).
class MipStartGenerator
{
public:
  MipStartGenerator() = default;
  virtual ~MipStartGenerator() = default;
  MipStartGenerator(const MipStartGenerator&) = delete;
  MipStartGenerator& operator=(const MipStartGenerator&) = delete;
  MipStartGenerator(MipStartGenerator&&) = delete;
  MipStartGenerator& operator=(MipStartGenerator&&) = delete;

  [[nodiscard]] virtual std::string_view name() const noexcept = 0;

  /// Produce the dense raw-space start vector, or `std::nullopt` to skip.
  [[nodiscard]] virtual std::optional<std::vector<double>> generate(
      MipStartContext& ctx) = 0;
};

/// Factory: build the candidate generator for these options.  When
/// `opts.from_file` is set, the file-replay generator; otherwise the default
/// `dive` generator (propagation dive + verify + repair, see
/// mip_start_dive.hpp), or the legacy round + domain-rules `warmstart`
/// generator when `opts.dive.enabled` is false.  Never returns `nullptr`.
[[nodiscard]] std::unique_ptr<MipStartGenerator> make_mip_start_generator(
    const MipStartOptions& opts);

/// Optional SCIP repair STAGE (stage 3 of the pipeline) — composable with any
/// base method and any active solver via `mip_start.scip_repair=true`.  Build a
/// SCIP backend from `ctx.flat_lp`, hand it the `candidate` commitment through
/// `set_mip_start(repair)` (→ the SCIP plugin's completesol/repair), and return
/// the candidate with SCIP's repaired integer columns overlaid.  Returns
/// `std::nullopt` (caller keeps the pre-SCIP candidate) when the SCIP plugin or
/// the flat LP is absent, or SCIP finds nothing feasible.  Defined in
/// `mip_start_scip.cpp` — the core links no SCIP headers.
[[nodiscard]] std::optional<std::vector<double>> scip_repair_candidate(
    const MipStartContext& ctx, std::vector<double> candidate);

/// Run the two-stage MIP-start pipeline on `li` immediately before its MIP
/// solve.  `base_opts` are the effective monolithic solver options (the
/// relaxation solve overlays `opts.relax.solver_options` on top).
///
/// @return A report on success (including the relaxation-only / no-op cases),
///         or an `Error` when the relaxation is infeasible and the policy is
///         `stop` or `feasopt` (the caller must NOT proceed to the MIP solve).
/// `flat_lp` (optional) is the flattened LP that the active backend was loaded
/// from — required only by `scip_repair`, which builds a second backend from
/// it; `nullptr` for every other method.
/// `served_load_cols` (optional) are the penalised served-load columns the
/// unserved-energy guard (`opts.unserved_guard`) floors at their
/// relaxation value while the start is built; empty disables the guard.
[[nodiscard]] std::expected<MipStartReport, Error> apply_mip_start(
    LinearInterface& li,
    const SolverOptions& base_opts,
    const MipStartOptions& opts,
    std::span<const CommitmentRunInfo> commitments = {},
    std::span<const PeakInjectionInfo> injections = {},
    const FlatLinearProblem* flat_lp = nullptr,
    std::span<const int> served_load_cols = {});

/// Post-MIP unserved-energy check (`opts.unserved_check`).
///
/// Precondition: `li` holds an optimal (within-gap) MIP solution solved with
/// `mip_opts`.  `served_load_cols` are the penalised served-load columns
/// (failure = upper bound − value), `durations` their block durations (h),
/// `relax_ref` their LP-relaxation values (raw; empty = use the upper
/// bounds).  Measures the shedding below the reference and, while its cost
/// could hide inside the gap, re-solves the MIP with the gap tightened (see
/// `MipUnservedCheck`).  The previous incumbent is injected before each
/// re-solve; when a re-solve fails it is re-solved once more under
/// `mip_opts` from that incumbent.  @return the report, or the error of a
/// failed re-solve that could not be restored.
[[nodiscard]] std::expected<UnservedCheckReport, Error>
check_unserved_after_mip(LinearInterface& li,
                         const SolverOptions& mip_opts,
                         const MipUnservedCheck& opts,
                         std::span<const int> served_load_cols,
                         std::span<const double> durations,
                         std::span<const double> relax_ref = {});

/// Dump the live MIP solution's COMPLETE RAW column values to `path` — one
/// `<index> <value>` line per column, integer AND continuous — preceded by
/// `ncols` / `nint` headers (`ncols` is a structural sanity check on replay;
/// `nint` is informational).  Call AFTER a successful MIP solve (integrality
/// intact, before any dual-recovery relaxation).  A later run replays the
/// dump as a MIP start via `mip_start.from_file` (`FileMipStart`): both runs
/// build the identical deterministic flat LP, so raw column indices line up
/// 1:1, and the replayed start is the complete, CONSISTENT solution — the
/// exact optimum round-trips through a strict backend feasibility check
/// (CPLEX CHECKFEAS) instead of being rejected for carrying relaxation
/// continuous values under optimal integers.
///
/// @return Empty on success, or a `FileIOError` if the file cannot be written.
[[nodiscard]] std::expected<void, Error> dump_integer_solution(
    const LinearInterface& li, const std::string& path);

/// Load an external commitment seed from a CSV read through the Arrow CSV
/// reader (the same path as boundary_cuts.csv).  Columns: `block_uid` (int),
/// `u` (0/1 status, thresholded at 0.5 by `SeedCommitmentRule`) and at least
/// one key column: `generator_uid` (int; the commitment gating that
/// generator) and/or `commitment_uid` (int; that commitment element's own
/// integer status — for a configuration commitment its y).  Both key columns
/// may be present in one file: each row is keyed by its non-empty key, a row
/// with both is commitment-keyed, a row with neither is dropped.  Extra
/// columns are ignored.  The PRODUCER owns cross-day alignment — it must emit
/// keys in the TARGET case's uid space; gtopt matches purely by identity, so
/// any strategy (previous-day PLEXOS / gtopt, nearest-historical, an ML
/// predictor) is just a producer of this CSV.
///
/// @return the seed maps, a `FileIOError` when the path cannot be opened /
///         parsed, or an `InvalidInput` error when `block_uid`, `u` or both
///         key columns are missing (a header-only file yields an empty seed,
///         which the pipeline treats as "no seed").
[[nodiscard]] std::expected<CommitmentSeed, Error> load_seed_commitment(
    const std::string& path);

/// Whether the verified start of @p rep serves, on every served-load
/// column of @p served_load_cols, at least the relaxation's load minus
/// @p tol (`rep.relax_served_load`, `rep.start_solution`): decided from the
/// start's own primal, with no MIP solve.  False when either is missing.
[[nodiscard]] bool start_serves_relaxation_load(
    const MipStartReport& rep,
    std::span<const int> served_load_cols,
    double tol) noexcept;

}  // namespace gtopt
