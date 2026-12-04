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
#include <vector>

#include <gtopt/domain_rules.hpp>
#include <gtopt/error.hpp>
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
}  // namespace detail

/// Outcome of the MIP-start pipeline (for logging / tests).
struct MipStartReport
{
  bool relaxation_solved {false};  ///< stage A solved the LP relaxation
  bool relaxation_feasible {false};  ///< the relaxation was feasible
  bool injected {false};  ///< a start was accepted by the backend
  std::optional<double> relax_obj {};  ///< LP-relaxation objective (if solved)
  std::string source {};  ///< generator name that produced the start
  /// The injected start was VERIFIED feasible (its fixed-integer LP solved to
  /// optimality) — only the `dive` generator verifies.
  bool start_verified {false};
  /// Physical objective of the verified start (its fixed-integer LP).
  std::optional<double> start_obj {};
  int repair_rounds {0};  ///< dive elastic-repair rounds run
  bool sub_mip_used {false};  ///< the dive's repair sub-MIP produced the start
  /// Violated pure-integer rows of the plain rounded relaxation / of the dive
  /// candidate (−1 = not checked: no retained flat LP).
  int violated_int_rows_rounded {-1};
  int violated_int_rows_dive {-1};
  /// Unserved-energy guard outcome: unset = the guard did not run (off,
  /// no served-load columns, file replay); true = the injected start sheds no
  /// more load than the LP relaxation; false = no such start was found (the
  /// unguarded start was injected, or nothing under `drop_on_fail`).
  std::optional<bool> unserved_guard_ok {};
  /// LP-relaxation values (raw) of the served-load columns handed to
  /// `apply_mip_start`, in the same order; empty when no relaxation was
  /// solved.  The post-MIP unserved check (`check_unserved_after_mip`) uses
  /// them as the reference of avoidable shedding.
  std::vector<double> relax_served_load {};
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
/// reader (the same path as boundary_cuts.csv).  Required header + columns:
/// `generator_uid` (int), `block_uid` (int), `u` (0/1 status, thresholded at
/// 0.5 by `SeedCommitmentRule`); extra columns are ignored.  The PRODUCER owns
/// cross-day alignment — it must emit keys in the TARGET case's (generator,
/// block) uid space; gtopt matches purely by identity, so any strategy
/// (previous-day PLEXOS / gtopt, nearest-historical, an ML predictor) is just a
/// producer of this CSV.
///
/// @return the `(generator,block) → u` seed map, a `FileIOError` when the path
///         cannot be opened / parsed, or an `InvalidInput` error when a
///         required column is missing (a header-only file yields an empty map,
///         which the pipeline treats as "no seed").
[[nodiscard]] std::expected<SeedCommitmentMap, Error> load_seed_commitment(
    const std::string& path);

}  // namespace gtopt
