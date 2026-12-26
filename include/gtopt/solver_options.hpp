// SPDX-License-Identifier: Apache-2.0
/**
 * @file      solver_options.hpp
 * @brief     Linear programming solver configuration options
 * @date      Mon Mar 24 10:24:13 2025
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Licensed under the
 *            Apache License 2.0 (GTOpt Extension SDK), see LICENSING.md
 *
 * This module defines options specific to controlling linear programming
 * solvers, including algorithm selection, solver parameters, and tolerances.
 */

#pragma once

#include <algorithm>
#include <optional>
#include <string_view>
#include <utility>

#include <gtopt/solver_enums.hpp>
#include <gtopt/utils.hpp>

namespace gtopt
{

/**
 * @brief Configuration options for linear programming solvers
 *
 * The SolverOptions structure contains parameters that control how linear
 * programming problems are solved, including algorithm selection, parallel
 * processing settings, numerical tolerances, and logging preferences.
 *
 * The three tolerance fields (@c optimal_eps, @c feasible_eps,
 * @c barrier_eps) are **optional**: when they are @c std::nullopt the solver
 * keeps its built-in default values instead of overriding them.
 */
struct SolverOptions
{
  /** @brief The solution algorithm to use (default_algo = use backend optimal)
   */
  LPAlgo algorithm {LPAlgo::default_algo};

  /** @brief Number of parallel threads to use (0 = use backend optimal) */
  int threads {0};

  /** @brief Whether to apply presolve optimizations (default: true).
   *
   * Pass `--set solver_options.presolve=false` on the CLI to disable
   * for SDDP cell-replay runs (the cuts being re-installed were
   * already vetted on first insertion, so presolve has no real
   * reductions to find — only fixed-cost setup overhead per call).
   * Default kept at `true` because:
   *   - HiGHS benchmark regresses 2.5x with presolve off
   *     (`docs/analysis/highs-benchmark-results.md:18, 27`).
   *   - Several SDDP unit tests depend on the presolve-induced LP
   *     basis for their analytical-dual / KKT-prediction checks; these
   *     would need fixture-level opt-in if the default flipped.
   * For PLP-converted-case style hot-start runs, set
   * `--set solver_options.presolve=false` explicitly.
   */
  bool presolve {true};

  /** @brief Optimality tolerance for solution (nullopt = use solver default)
   */
  std::optional<double> optimal_eps {};

  /** @brief Feasibility tolerance for constraints (nullopt = use solver
   * default) */
  std::optional<double> feasible_eps {};

  /** @brief Convergence tolerance for barrier algorithm (nullopt = use solver
   * default) */
  std::optional<double> barrier_eps {};

  /** @brief Target relative MIP optimality gap (nullopt = use solver default).
   *
   *  Backends translate this to their native "stop when
   *  `|best_obj − bound| / |best_obj| ≤ gap`" parameter:
   *  - CPLEX:   `CPX_PARAM_EPGAP`
   *  - HiGHS:   `mip_rel_gap`
   *  - Gurobi:  `MIPGap`
   *  - MindOpt: `MIP/RelGap`
   *  - CBC:     `ratioGap` (Cbc_setAllowableFractionGap)
   *
   *  Has no effect on continuous LPs; safely ignored when no integer or
   *  binary variables are present.  Pair with `time_limit` to bound MIP
   *  wall-clock when gap targets are loose. */
  std::optional<double> mip_gap {};

  /** @brief Target ABSOLUTE MIP optimality gap (nullopt = use solver default).
   *
   *  Backends translate this to their native "stop when
   *  `|best_obj − bound| ≤ gap_abs`" parameter:
   *  - CPLEX:   `CPX_PARAM_EPAGAP`
   *  - HiGHS:   `mip_abs_gap`
   *  - Gurobi:  `MIPGapAbs`
   *  - MindOpt: `MIP/GapAbs`
   *  - SCIP:    `limits/absgap`
   *  - CBC:     `allowableGap`
   *  - cuOpt:   `CUOPT_MIP_ABSOLUTE_GAP`
   *
   *  Unlike the relative `mip_gap`, the absolute gap is INVARIANT to a
   *  constant objective offset — essential when the objective carries a
   *  large baseline (e.g. an FCF cost-to-go) that would otherwise make the
   *  relative gap meaningless (a tiny relative gap masks a large
   *  decision-level absolute gap, or a near-zero objective inflates it).
   *  Expressed in PHYSICAL objective units ($): `LinearInterface`
   *  divides it by `scale_objective` before `apply_options`, because the
   *  backend measures the gap on the scaled objective.  Has no
   *  effect on continuous LPs. */
  std::optional<double> mip_gap_abs {};

  /** @brief MIP integrality tolerance (nullopt = use solver default).
   *
   *  How far an integer / binary column may sit from an integer and still
   *  count as integral.  Solver defaults are loose (CPLEX 1e-5, HiGHS
   *  1e-6): with a big-M row the leak is `M · tolerance`.  In a
   *  `LineCommitment` (switching / OTS) or `candidate_line_kvl_disjunctive`
   *  KVL disjunction `M` is `2 · theta_max` (up to 4π rad), so a closed
   *  line with `u = 1 − 1e-5` may break Kirchhoff by `M · 1e-5 / x_τ`
   *  — several MW on a 110 kV line (#1167).  Set 1e-9 for
   *  switching / transmission-expansion MIPs whose flows are checked by a
   *  power flow.  Backend mapping:
   *  - CPLEX:  `CPX_PARAM_EPINT` (`CPXPARAM_MIP_Tolerances_Integrality`)
   *  - HiGHS:  `mip_feasibility_tolerance` (also the MIP row tolerance)
   *  - Gurobi: `IntFeasTol` (clamped to its 1e-9 minimum)
   *  - others: ignored (set it through `param_file`).
   *  Has no effect on continuous LPs. */
  std::optional<double> integrality_tolerance {};

  /** @brief Verbosity level for solver output (0 = none) */
  int log_level {0};

  /** @brief Controls solver log file generation.
   *
   * - `nolog`:     No log files written (default).
   * - `detailed`:  Separate log file per scene/phase/aperture, named
   *                `<solver>_sc<N>_ph<N>[_ap<N>].log`.
   */
  std::optional<SolverLogMode> log_mode {};

  /** @brief Wall-clock time budget, in seconds, for the whole solve of one
   *  LP / MIP.  0 / unset = no limit (solver default).
   *
   *  The budget covers every attempt gtopt makes for that problem, not
   *  each attempt separately: the algorithm fallback cycle of
   *  `LinearInterface::initial_solve` / `resolve` (see `max_fallbacks`)
   *  hands each retry only the time that is LEFT, and skips the remaining
   *  retries once less than `min_retry_time_slice_s` is left (the last
   *  solver status / incumbent is kept).  For a monolithic solve the
   *  MIP-start pipeline (LP relaxation, repair) also draws from the same
   *  budget: the MIP itself gets what the warm-start stages left over.
   *  The post-MIP polish LP (`mip_polish`) is charged too: the MIP runs
   *  under the budget minus the polish reserve and the polish gets the
   *  rest (at least `min_mip_polish_time_slice_s`).  The caller should
   *  check `is_optimal()` after solve to detect timeouts.
   */
  std::optional<double> time_limit {};

  /** @brief Solver-internal scaling strategy.
   *
   *  Controls how the LP solver scales the constraint matrix before solving.
   *  Unset (nullopt) and `auto_equilibrated` (the JSON default) are the
   *  equilibration-aware auto mode, resolved per solve by
   *  `LinearInterface` (solver_scaling_policy.hpp): `none` on a
   *  gtopt-equilibrated monolithic LP without cut rows where the backend
   *  gains from it (HiGHS simplex, cuOpt PDLP), else the solver's own
   *  default.  `automatic` always keeps the solver's default scaling.
   *  `auto_equilibrated_with_cuts` (opt-in) is the auto mode without the
   *  cut-row condition (monolithic LPs with boundary cuts).
   *
   *  @see SolverScaling for the available strategies and backend mapping.
   */
  std::optional<SolverScaling> scaling {};

  /** @brief Controls barrier crossover — and, with it, which duals the
   *  cut path consumes.
   *
   *  Exposed via JSON (`solver_options.crossover`) since dbeb01cb —
   *  the previous "internal, not user-visible" caveat is obsolete.  Was a
   *  bool (true/false); now a `CrossoverMode` enum
   *  (`auto`/`primal`/`dual`/`none`) so the crossover ALGORITHM is selectable,
   *  not just on/off.  `--set solver_options.crossover=none|primal|dual|auto`.
   *
   *  Crossover converts the interior-point solution into a basic feasible
   *  solution, producing **vertex (basic)** dual values (row prices /
   *  reduced costs).
   *
   *  - `automatic` (default) — cross over to a vertex; let the solver pick the
   *    cheaper of primal/dual crossover.  `get_row_dual` / `get_col_dual`
   *    return basic duals.
   *  - `primal` / `dual` — cross over via the named algorithm.  `primal` is
   *    currently the best for the GTEP barrier solves when a basis is needed.
   *  - `none` — the solve stops at the interior point.  CPLEX/HiGHS still
   *    expose the **interior** reduced costs / row prices, and
   *    `LinearInterface::ensure_duals()` uses them DIRECTLY (no lazy
   *    crossover re-solve).  The interior dual is the unique analytic-center
   *    dual — a valid optimal dual (valid value-function subgradient) — so
   *    SDDP optimality cuts built from it are valid supporting hyperplanes,
   *    AND deterministic: unlike a vertex dual it is NOT basis-dependent, so
   *    `low_memory` off vs compress (which present the LP to the solver
   *    differently) cannot diverge onto different equal-cost vertices.  This
   *    is the off≡compress invariance lever (slower per solve — barrier has
   *    no warm-start — so it is opt-in via `plp2gtopt --solver-invariant`).
   *
   *  The SDDP forward pass and the elastic-filter clone set crossover=none
   *  for speed; the aperture pass sets barrier+crossover=none for the same
   *  reason.  Only meaningful when algorithm == barrier — simplex methods
   *  always produce vertex duals by construction.
   *
   *  Backend mapping (see CrossoverMode):
   *  - CPLEX: none → `SolutionType=NONBASIC`; else `SolutionType=AUTO` +
   *    `BarCrossAlg` = auto(0)/primal(1)/dual(2).  (`BarCrossAlg=-1` is
   *    deprecated/rejected — `none` uses SolutionType, not BarCrossAlg.)
   *  - HiGHS: none → `run_crossover="off"`, else `"on"`
   *  - MindOpt: none → `SolutionTarget=1`, else `SolutionTarget=0`
   *  - CLP / CBC: ignored (they never run a barrier here:
   *    `algorithm = barrier` runs the primal simplex, with a warning)
   *
   *  Applied per solve: every solve (re-)sets the backend's crossover
   *  switch from the options it is given, so a forward solve with `none`
   *  does not leave later solves of the same backend without crossover
   *  (HiGHS used to keep `none` until reloaded).  To keep crossover off
   *  everywhere, set `none` in every pass's options (`solver_options`,
   *  `forward_solver_options`, `backward_solver_options`).
   */
  CrossoverMode crossover {CrossoverMode::automatic};

  /** @brief Warm-start this solve from the resident (advanced) basis.
   *
   *  Cross-solver primitive for re-optimizing a problem object IN PLACE
   *  after a small modification (typically column-bound changes) without
   *  rebuilding or re-solving from scratch.  Changing variable bounds
   *  does NOT invalidate a simplex basis — it stays dual-feasible — so a
   *  warm simplex re-solve off the previous optimal basis is usually a
   *  handful of pivots.  No basis is saved/restored: the backend reuses
   *  whatever basis is currently resident on its problem object.
   *
   *  Only the SIMPLEX methods can warm-start; barrier (interior point)
   *  cannot.  So when this is true the backend forces a simplex method,
   *  taking `algorithm` as the warm method (primal/dual); when
   *  `algorithm` is `default_algo`/`barrier`, the backend picks primal.
   *
   *  Pre-condition for any speedup: the problem object must already hold
   *  an optimal basis from a prior solve (e.g. a barrier solve WITH
   *  crossover, or any simplex solve).  On a cold object it degrades to a
   *  normal (cold) simplex solve.
   *
   *  Backend mapping:
   *  - CPLEX: `CPX_PARAM_ADVIND = 1` + `CPX_PARAM_LPMETHOD = primal|dual`,
   *    applied AFTER any `.prm` file so it wins over a pinned `LPMethod`,
   *    then the `cplex_warmstart.prm` sibling (the warm param file).
   *  - HiGHS: simplex, presolve and crossover off, then
   *    `highs_warmstart.opts` (only when a basis is resident, see
   *    `cold_solve_without_basis`).
   *  - Gurobi / MindOpt / OSI: force a simplex method (their own
   *    `<solver>_warmstart` siblings where supported).
   *  The flag survives `overlay`, so it reaches the backend through every
   *  `LinearInterface` solve (#973: it used to be dropped there).
   *
   *  Default: false (no warm start; preserves legacy behaviour).
   */
  bool advanced_basis {false};

  /** @brief Force barrier + primal-crossover for this solve, overriding any
   *  `.prm`-pinned `LPMethod`.  Internal (not JSON-exposed): set in-code on a
   *  local options copy by the SDDP aperture pass for the cold-canonical
   *  first-aperture solve (no resident basis) under the coordinated
   *  `aperture_seed_basis` scheme — a fast cold solve that lands on a
   *  deterministic vertex basis to anchor the subsequent dual warm starts.
   *
   *  Backend mapping (applied AFTER the `.prm`, like `advanced_basis`):
   *  - CPLEX: `CPX_PARAM_LPMETHOD = barrier` + `CPX_PARAM_BARCROSSALG =
   * primal`.
   *  - HiGHS: `solver = ipm` + `run_crossover = on`.
   *  - Others: ignored (the prm/default method stands — still correct).
   *
   *  Mutually exclusive with `advanced_basis` (a cold solve has no basis to
   *  advance from); if both are set, `advanced_basis` wins (warm beats cold).
   *  Default: false.
   */
  bool force_barrier_crossover {false};

  /** @brief Path to a backend-native parameter file applied before the
   *  fields above (so the typed gtopt fields keep priority on conflict).
   *
   *  Consequence for CPLEX: `presolve` is a plain bool, so it ALWAYS
   *  overwrites a `.prm` `CPXPARAM_Preprocessing_Presolve`; a typed
   *  `algorithm` other than `default` (the SDDP forward / backward passes
   *  resolve `default` to `barrier`) overwrites `CPXPARAM_LPMethod`; and
   *  `threads > 0` / `deterministic_parallel` overwrite `CPXPARAM_Threads` /
   *  `CPXPARAM_Parallel`.  The backend warns once per file and key about
   *  such dead lines (`cplex_param_file_overrides`).  Keep method /
   *  presolve / threads choices in the typed options and the `.prm` for
   *  the parameters gtopt has no typed field for (tolerances, cuts, ...).
   *
   *  Backend mapping:
   *  - CPLEX: the standard CPLEX ``.prm`` format (one
   *    ``CPXPARAM_<Name> <value>`` pair per line, ``#`` for comments),
   *    parsed once per run and applied like ``CPXreadcopyparam`` (every
   *    parameter reset to its CPLEX default, then the file's values).
   *    Lets users pin the full ~150 CPLEX parameter surface without
   *    growing this struct further.
   *  - HiGHS: a HiGHS options file (`name = value`) applied to every
   *    solve, LP and MIP, after the per-bundle reset and before the typed
   *    fields: `param_file` itself when its name starts with `highs`,
   *    else the `highs.opts` sibling (highs_param_file.hpp).  Options the
   *    linked HiGHS lacks are skipped with a warning.
   *  - MindOpt / CLP: ignored (each has its own native parser that we
   *    may wire later via the same field).
   *
   *  Warm-start siblings (``cplex_warmstart.prm``, ``highs_warmstart.opts``,
   *  ``gurobi_warmstart.prm``, ``mindopt_warmstart.prm``) are applied LAST
   *  on advanced-basis solves and override only the keys they list.  Every
   *  file is read once per run (later edits are not picked up).
   *
   *  Unset (``nullopt``, default) ⇒ no file is read, backend defaults
   *  apply as before.
   *
   *  A relative path is resolved like the case's other input files before
   *  any plugin sees it (`resolve_solver_param_files`): first relative to
   *  `input_directory` (the case directory wins, so the conventional
   *  ``"solvers/cplex.prm"`` works when gtopt runs from an output
   *  directory), and only when no such file exists there relative to the
   *  working directory.  The resolved path, and which of the two locations
   *  supplied it, is logged; a file found nowhere is
   *  reported at WARN and the solver runs with its defaults.  Sibling files
   *  derived from its directory (``cplex_warmstart.prm``, ``cuopt.cfg``,
   *  ``highs_warmstart.opts``, …) follow the resolved location.
   */
  std::optional<std::string> param_file {};

  /** @brief Maximum algorithm fallback attempts on non-optimal solve.
   *
   *  When a solve returns non-optimal, the solver cycles through
   *  alternative algorithms (barrier → dual → primal → barrier) up to
   *  this many times.  0 = no fallback (fail immediately).
   *  Default: 2 (try all three algorithms).  A proof of infeasibility is
   *  always checked by one other algorithm (presolve off); when that one
   *  proves it too, the cycle ends.
   */
  int max_fallbacks {2};

  /** @brief Check a proof of infeasibility with one more algorithm.
   *
   *  Internal, not read from JSON nor carried by `overlay` / `merge`:
   *  the caller's value is read directly.  `false` ends the solve at the
   *  first proof (status 2) when the caller judges the verdict itself:
   *  the SDDP forward pass, whose elastic filter repairs the phase and
   *  accepts a numerically zero repair as feasible (`NUMERICAL_ACCEPT`),
   *  a better test of a numerical verdict than a second algorithm.
   *  Verdicts other than a proof keep the whole fallback cycle.
   */
  bool confirm_infeasibility {true};

  /** @brief Request a solver-native memory-saving mode.
   *
   *  Named after CPLEX's `CPX_PARAM_MEMORYEMPHASIS`.  Independent of gtopt's
   *  own `sddp_options.low_memory_mode` (which controls backend release +
   *  flat-LP snapshot between phases).
   *
   *  - `nullopt` (default): do not touch the backend's memory parameter —
   *    each solver keeps its built-in default.
   *  - `true`: ask the backend to compact internal data structures at the
   *    cost of solve time.
   *  - `false`: explicitly disable the backend's memory-emphasis mode.
   *
   *  Unsupported backends silently ignore this hint regardless of value.
   *
   *  Backend mapping:
   *  - CPLEX:   CPX_PARAM_MEMORYEMPHASIS = 1 / 0 (only set when specified).
   *  - HiGHS:   no direct equivalent (ignored).
   *  - MindOpt: no direct equivalent (ignored).
   *  - OSI/CLP: no direct equivalent (ignored).
   *  - Gurobi:  no direct equivalent (ignored).
   */
  std::optional<bool> memory_emphasis {};

  /** @brief Polish a MIP incumbent: fix its integers and re-solve the LP.
   *
   *  After every MIP solve that holds an integer-feasible incumbent —
   *  proven optimal OR stopped early by `time_limit`, a node / memory /
   *  solution limit or an abort — gtopt pins every integer column (and
   *  SOS2 member) to the incumbent, relaxes integrality and re-solves the
   *  resulting LP.  The reported objective, primal and duals are those of
   *  that fixed-integer LP: the best dispatch for the incumbent's
   *  commitment decisions.  A MIP stopped at its limit typically returns
   *  an incumbent whose CONTINUOUS part is far from optimal for its own
   *  integers (heuristic incumbents are not re-optimised), so without the
   *  polish the published dispatch and cost can be much worse than the
   *  commitment deserves.
   *
   *  The polish shares the `time_limit` budget: when a limit is set the
   *  MIP gets the budget minus a polish reserve
   *  (`mip_polish_reserve_fraction` of the limit, at most
   *  `max_mip_polish_reserve_s`), and the polish LP gets what is left —
   *  never less than `min_mip_polish_time_slice_s`.  A polish that fails
   *  (fixed LP not solved) falls back to the incumbent with a warning.
   *  A non-optimal MIP stays reported as non-optimal (solution.csv status
   *  `limit_polished`).
   *
   *  - `nullopt` / `true` (default): polish.
   *  - `false`: publish the solver's incumbent untouched; the fixed-LP
   *    pass then only runs to recover duals of a proven-optimal MIP when
   *    dual / reduced-cost output is requested (the pre-polish
   *    behaviour).
   *
   *  No effect on pure LPs. */
  std::optional<bool> mip_polish {};

  /** @brief Stop a MIP after this many integer-feasible solutions.
   *  Internal (not JSON-exposed): a deterministic way to make a MIP stop
   *  at a limit while holding an incumbent — used by the `mip_polish`
   *  tests on every MIP backend.  Unset ⇒ the backend's default (no limit).
   *
   *  Backend mapping: CPLEX `CPX_PARAM_INTSOLLIM`, HiGHS
   *  `mip_max_improving_sols`, Gurobi `SolutionLimit`, MindOpt
   *  `MIP/MaxSols`, SCIP `limits/solutions`, CBC
   *  `CbcModel::setMaximumSolutions`; ignored by LP-only backends. */
  std::optional<int> mip_solution_limit {};

  /** @brief Interior-point implementation for `algorithm = barrier`.
   *
   *  Unset ⇒ `auto`: HiPO in the monolithic method, IPX in SDDP and
   *  cascade.  See `BarrierSolver`.
   *
   *  Backend mapping:
   *  - HiGHS: `solver` = `ipx` / `hipo` on barrier LP
   *    solves, and `mip_ipm_solver` = `ipx` / `hipo` for the
   *    IPM a MIP falls back to (and for `mip_lp_algorithm = barrier`).
   *  - Every other backend: ignored (one barrier implementation).
   */
  std::optional<BarrierSolver> barrier_solver {};

  /** @brief HiPO engine of a `barrier_solver = hipo` solve.
   *
   *  Unset ⇒ `auto` = `adaptive`.  See `HipoEngine`.  A `hipo_engine` line
   *  in the HiGHS options file wins over `auto`; an explicit `v1` /
   *  `adaptive` here wins over the file.
   *
   *  Backend mapping: the `hipo_engine` option of the gtopt HiGHS fork, on
   *  LP and MIP solves; a HiGHS without it warns once when an engine was
   *  asked for.  Every other backend: ignored. */
  std::optional<HipoEngine> hipo_engine {};

  /** @brief LP algorithm of a MIP's root relaxation.
   *
   *  Unset ⇒ the backend's default (no parameter is touched).
   *  `default` asks the backend to choose explicitly.
   *
   *  Backend mapping:
   *  - HiGHS: `mip_lp_solver` = `choose` (default) / `simplex` (primal,
   *    dual) / the `barrier_solver` IPM (`ipm`, `ipx`, `hipo`).  HiGHS
   *    uses it only for the first LP solved without a basis (the root).
   *  - CPLEX: `CPX_PARAM_STARTALG` = 0 / 1 / 2 / 4.
   *  - Every other backend: ignored.
   *  No effect on pure LPs.
   */
  std::optional<LPAlgo> mip_lp_algorithm {};

  /** @brief LP method of the fixed-integer polish / dual-recovery LP
   *  (`mip_polish`, the pass that fixes the incumbent's integers and
   *  re-solves the LP for the published duals).
   *
   *  Unset ⇒ automatic: `barrier` when the LP has at least
   *  `mip_polish_barrier_min_rows` rows, else the warm simplex.
   *  - `barrier`: cold barrier + crossover with presolve, the method of
   *    the MIP-start verify LP.  With every integer fixed, presolve removes
   *    most of a UC model; on a national weekly UC (1.16 M rows) the same
   *    fixed LP is more than ten times faster this way than warm.
   *  - `primal` / `dual`: warm simplex off the incumbent basis (CPLEX
   *    `CPXPROB_FIXEDMILP` installs it; an advanced basis skips presolve).
   *    Faster on small models (PCP 12 h / 24 h slices, 104 k / 211 k
   *    rows: 0.9 s vs 5.2 s, 8.4 s vs 22.6 s).
   *  - `default`: the former behaviour at every size — warm simplex,
   *    primal unless `algorithm = dual`.
   *
   *  Backend mapping: the CPLEX `CPXPROB_FIXEDMILP` pass, and the portable
   *  fixed LP of every backend (`cold_fixed_lp_options`), where the
   *  size-based `barrier` applies to HiGHS and CPLEX when `algorithm` is
   *  unset.  HiGHS, 8 threads, PCP week 2025-10-05: 112 s by barrier
   *  (HiPO) vs 879 s with its own choice. */
  std::optional<LPAlgo> mip_polish_algorithm {};

  /** @brief Crossover of the cold barrier fixed-integer LP (the polish /
   *  dual-recovery LP after a MIP, and the fixed LP of a verified MIP start
   *  whose MIP is skipped, `mip_start.skip_proven`).
   *
   *  Unset ⇒ today's behaviour: a barrier fixed LP always crosses over
   *  (vertex duals, a basis left on the problem).  When set, it decides the
   *  crossover whenever that fixed LP is solved COLD by barrier — the
   *  barrier picked by `mip_polish_algorithm` or its size rule, and a
   *  caller `algorithm = barrier` kept as is:
   *  - `none`: barrier without crossover — the interior optimal point and
   *    its duals are published, no basis is left (and
   *    `force_barrier_crossover` is cleared for that solve).  Duals of
   *    dual-degenerate rows may be an interior (analytic-centre) price
   *    between two vertex duals instead of one of them.  On a national
   *    weekly UC (1.38 M rows) the crossover takes most of the fixed LP.
   *  - `auto` / `primal` / `dual`: cross over with that algorithm.
   *
   *  Backend mapping: the portable fixed LP of every backend
   *  (`cold_fixed_lp_options`) and the CPLEX `CPXPROB_FIXEDMILP` cold
   *  barrier pass (`CPX_PARAM_SOLUTIONTYPE` / `BARCROSSALG`; HiGHS
   *  `run_crossover`).  A warm simplex fixed LP is unaffected. */
  std::optional<CrossoverMode> mip_polish_crossover {};

  /** @brief Share of MIP effort spent in primal heuristics, in [0, 1].
   *
   *  Unset ⇒ the backend's default (HiGHS 0.05), except under
   *  `mip_start_effort = repair`, where HiGHS gets 0.5 unless this is set.
   *
   *  Backend mapping:
   *  - HiGHS: `mip_heuristic_effort`.
   *  - Every other backend: ignored (their heuristic-effort parameters use
   *    other scales; set them through `param_file`).
   *  No effect on pure LPs.
   */
  std::optional<double> mip_heuristic_effort {};

  /** @brief Root dive of a MIP solve: `auto`, `off`, `early` or `late`.
   *
   *  Unset ⇒ `auto`: the solver decides from the structure of the model.
   *  See `MipRootDiving`.  A `mip_heuristic_root_diving` line in the HiGHS
   *  options file wins over `auto`; an explicit value here wins over the
   *  file.
   *
   *  Backend mapping: `mip_heuristic_root_diving` of the gtopt HiGHS fork;
   *  a HiGHS without it warns once when a dive was asked for.  Every other
   *  backend: ignored.  No effect on pure LPs. */
  std::optional<MipRootDiving> mip_root_diving {};

  /** @brief Sparse LU of the simplex basis: `auto`, `native` or `gtlu`.
   *
   *  Unset ⇒ `auto` = `gtlu` for an LP where the solver has it, `native`
   *  for a MIP and for the retries of an LP that failed.  See
   *  `BasisLu`.  A `simplex_lu_backend` line in the HiGHS options file wins
   * over `auto`; an explicit value here wins over the file.
   *
   *  Backend mapping: `simplex_lu_backend` of a gtopt HiGHS fork built with
   *  gtopt-lu, on LP and MIP solves; a HiGHS without it warns once when
   *  `gtlu` was asked for.  Every other backend: ignored. */
  std::optional<BasisLu> basis_lu {};

  /** @brief How kappa (basis condition number) is obtained.
   *
   *  Unset ⇒ `$GTOPT_KAPPA_MODE`, else the compiled default
   *  (`GTOPT_KAPPA_MODE_DEFAULT`; `auto` = `off` in release / NDEBUG
   *  builds, `estimate` otherwise).  `LinearInterface` resolves an unset
   *  value with `resolve_kappa_mode()` before every solve, so backends
   *  normally see it set.  See `KappaMode` for the per-backend mapping.
   */
  std::optional<KappaMode> kappa_mode {};

  /** @brief Advanced-basis request on a backend that holds no basis.
   *
   *  `advanced_basis` asks for a warm re-solve (HiGHS: simplex, presolve
   *  off, crossover off, off the resident basis).  When the backend has
   *  no basis yet (the first SDDP forward solve of a cell, a reloaded
   *  backend):
   *  - `true` / unset (default): solve cold with the normal settings
   *    (`algorithm`, `presolve`).  CEN 2y cell: 0.9 s instead of 2.1 s.
   *  - `false`: apply the warm settings anyway (presolve off, simplex) —
   *    the behaviour before 2026-11.
   *
   *  HiGHS only (CPLEX decides this itself from ADVIND); other backends
   *  ignore it.
   */
  std::optional<bool> cold_solve_without_basis {};

  /** @brief Reproducible multi-threaded solves.
   *
   *  - unset / `false` (default): opportunistic parallel mode — fastest,
   *    but thread timing decides the solve path, so the same LP can end
   *    on a different optimal basis from run to run, and a degenerate LP
   *    then reports different duals / reduced costs (seen under machine
   *    load).  The behaviour before this option.
   *  - `true`: deterministic parallel mode — the same LP, thread count
   *    and machine always give the same solution, whatever the load.
   *    The e2e golden tests run with it.
   *
   *  Backend mapping:
   *  - CPLEX:   CPX_PARAM_PARALLELMODE = 1 (`true`) / -1 (unset, `false`).
   *  - HiGHS, Gurobi, MindOpt, OSI/CLP: ignored (no opportunistic mode
   *    enabled by gtopt).
   */
  std::optional<bool> deterministic_parallel {};

  [[nodiscard]] constexpr bool deterministic_parallel_enabled() const noexcept
  {
    return deterministic_parallel.value_or(false);
  }

  /** @brief Accept an LP "optimal with unscaled infeasibilities" status.
   *
   *  CPLEX ends some numerically hard LPs with CPX_STAT_OPTIMAL_INFEAS
   *  (5): optimal for the scaled problem, but the unscaled solution
   *  violates a primal or dual tolerance.
   *
   *  - unset / `true` (default): accepted as optimal, with one warning
   *    per solve carrying the max unscaled primal and dual infeasibility
   *    (CPX_MAX_PRIMAL_INFEAS / CPX_MAX_DUAL_INFEAS); no fallback
   *    re-solve runs.
   *  - `false`: not optimal — the LinearInterface algorithm-fallback
   *    cycle re-solves (barrier → dual → primal) and the cell fails when
   *    no attempt ends OPTIMAL.  The behaviour before this option (on
   *    the CEN PCP corridor LPs the presolve-off fallbacks then stalled
   *    or ended in a numerical "infeasible").
   *
   *  Backend mapping: CPLEX only (LP solves; the MIP-dual fixed-LP pass
   *  always accepted status 5).  Other solvers ignore it.
   */
  std::optional<bool> accept_optimal_infeas {};

  [[nodiscard]] constexpr bool accept_optimal_infeas_enabled() const noexcept
  {
    return accept_optimal_infeas.value_or(true);
  }

  /** @brief Dual simplex pricing rule (`DualPricing`).
   *
   *  Unset (default) ⇒ no parameter is written: the backend default, or
   *  the value a `param_file` / warm-start sibling sets, stands — the
   *  behaviour before this option.  Set ⇒ written with the typed fields,
   *  on every solve this bundle reaches (cold and warm), i.e. after the
   *  main `param_file` and BEFORE the warm-start sibling, which still wins
   *  for the keys it lists.  Only dual simplex reads it, so a barrier
   *  cold solve is unaffected; to confine it to the SDDP aperture chain
   *  set it in `sddp_options.backward_solver_options` only.
   *
   *  Backend mapping:
   *  - CPLEX: `CPXPARAM_Simplex_DGradient` (auto 0, dantzig 1, steepest
   *    2, devex 5).
   *  - HiGHS: `simplex_dual_edge_weight_strategy` (auto -1, dantzig 0,
   *    devex 1, steepest 2).  Unset, a warm (`advanced_basis`) solve
   *    from a set basis skips the exact initial dual steepest edge
   *    weights (one BTRAN per row, the bulk of a short warm solve on a
   *    freshly loaded LP): HiGHS-dse `dual_steepest_edge_initial_weights
   *    = 2` (Devex when no weights are known), or Devex pricing on a
   *    HiGHS without that option.  `auto` keeps the exact weights.
   *  - Every other backend: ignored, one warning per process.
   */
  std::optional<DualPricing> dual_pricing {};

  /** @brief Reset the native parameters before each apply (default true).
   *
   *  A backend keeps one native parameter set per solver instance, and
   *  one instance runs many solves (SDDP passes, MIP then fixed-LP duals,
   *  robust retries).  `apply_options` writes only the parameters these
   *  options name, so a setting an earlier bundle wrote and this one
   *  leaves unset (a MIP gap, a time limit, a barrier tolerance, a
   *  scaling or memory switch, a MIP root algorithm) stays in force.
   *
   *  - `true` (default): every apply first restores the solver defaults,
   *    then applies the `param_file` and the typed fields, so each solve
   *    runs exactly the bundle it was given.  Plugin session settings
   *    (screen output, an engaged robust solve) are kept.
   *  - `false`: the behaviour before this option: no reset unless a
   *    `param_file` is set (#1007).
   *
   *  Backend mapping: CPLEX (`CPXsetdefaults`, keeping the screen
   *  indicator and the disabled clone log); HiGHS (the options a bundle
   *  may leave unset, back to their HiGHS defaults; `mip_heuristic_effort`
   *  (a repair MIP start raises it) and `simplex_strategy` (the SDDP
   *  aperture chain depends on it, #1014) stay).
   */
  std::optional<bool> reset_native_params {};

  /** @brief Dual steepest-edge weight carry-over on the gtopt HiGHS fork
   * (default off — the fork's own default).
   *
   * The pinned HiGHS build (gtopt-community/HiGHS-dse) can carry the dual
   * steepest-edge (DSE) weights of the resident basis across model edits
   * instead of recomputing them at the next dual simplex solve:
   *
   * - `carry_over_dse_weights_when_adding_rows` — new rows join the basis
   *   as basic slacks, so the existing weights stay valid and the new ones
   *   get the unit weight of a logical (the SDDP optimality-cut loop:
   *   add cut rows, warm dual re-solve).
   * - `carry_over_dse_weights_when_adding_cols` — same when columns are
   *   added (the new columns nonbasic).
   * - `carry_over_dse_weights_when_setting_identical_basis` — same when a
   *   basis is set whose basic variables match the resident basis (the
   *   SDDP forward-pass coordinated seed).
   *
   * One gtopt flag maps to all three fork options (they share the
   * "experimental, default off" status upstream).  Measured on gtopt LP
   * dumps (dep86 cell pattern, 30 rounds of 6 biting cuts): ~30-45% fewer
   * warm dual-simplex iterations (see an internal design note).
   *
   * Unset (default) ⇒ the fork options are not written: the fork default
   * (off) or the value a `highs_warmstart.opts` sibling lists stands.  Set ⇒
   * written on every apply this bundle reaches, BEFORE the warm-start
   * sibling, which still wins for a key it lists.
   *
   * Backend mapping:
   * - HiGHS (gtopt-community/HiGHS-dse fork only): the three
   *   `carry_over_dse_weights_*` options, probed once per process
   *   (`carry_over_dse_weights_when_adding_rows` exists only in the fork;
   *   upstream HiGHS ignores this flag).
   * - Every other backend: ignored (CPLEX keeps DSE weights natively
   *   across `addRows`-equivalent warm starts).
   */
  std::optional<bool> dse_carry_over {};

  /**
   * @brief HiGHS MIP speed profile (gtopt HiGHS fork only).
   *
   * `true` ⇒ every MIP solve of the HiGHS backend runs with the option
   * set measured fastest on the CEN PCP unit-commitment MIP:
   * - `ipm_cleanup_simplex_strategy = 4` (primal),
   *   `ipm_cleanup_near_optimal_max_primal_infeasibility = 1e3`: the
   *   clean-up of an imprecise crossover after an IPM root LP;
   * - `carry_over_dse_weights_when_adding_rows`, `_deleting_rows` and
   *   `_setting_identical_basis` = true: the DSE weights survive the
   *   cut rows added and removed in every separation round.
   *
   * The root LP algorithm stays `mip_lp_algorithm` / `barrier_solver`:
   * an IPM root (`mip_lp_algorithm: barrier`, `barrier_solver: hipo`;
   * the fork keeps its crossover basis for the cut loop) wins on the
   * full 110 h MIP, whose dual-simplex root takes hours, and loses on a
   * 12 h one (2339 s vs 1523 s to 0.01 %).
   *
   * Each option is written only when the loaded libhighs has it (probed
   * by option type); the others are skipped silently, so upstream HiGHS
   * runs unchanged.  The options are set right before a MIP `run()` and
   * restored right after it: continuous LP solves of the same backend
   * never see them.
   *
   * Unset / `false` (default) ⇒ HiGHS's own MIP defaults.  Every other
   * backend ignores it.
   */
  std::optional<bool> mip_speed_profile {};

  /** @brief Algorithm-fallback attempt this option bundle belongs to.
   *
   *  0 = the first attempt of a solve; k > 0 = the k-th retry of
   *  `LinearInterface`'s algorithm-fallback cycle (`initial_solve` /
   *  `resolve`).  Set by `LinearInterface` only: not a user option, not
   *  in JSON, never merged or overlaid.  Lets a backend scope a triage
   *  override to the first attempt (cuOpt `GTOPT_CUOPT_METHOD`, so the
   *  fallbacks run their own algorithm) and keep one solver log per
   *  attempt (cuOpt `<stem>.fallback<k>.log`).  Plugin ABI 26.
   */
  int fallback_attempt {0};

  [[nodiscard]] constexpr bool reset_native_params_enabled() const noexcept
  {
    return reset_native_params.value_or(true);
  }

  /// Backend-side fallback only: options that reach a backend through
  /// `LinearInterface` already carry the resolved mode
  /// (`resolve_kappa_mode`: env / compiled default, `off` in release
  /// builds).  `estimate` applies only to options applied directly.
  [[nodiscard]] constexpr KappaMode effective_kappa_mode() const noexcept
  {
    return kappa_mode.value_or(KappaMode::estimate);
  }

  /// Member-wise equality.  Lets a backend skip re-applying an identical
  /// option bundle (e.g. CPLEX re-reading the `.prm` file before every
  /// solve).
  [[nodiscard]] constexpr bool operator==(const SolverOptions&) const = default;

  /** @brief Effective `mip_polish` (unset ⇒ enabled). */
  [[nodiscard]] constexpr bool mip_polish_enabled() const noexcept
  {
    return mip_polish.value_or(true);
  }

  /**
   * @brief Merge the OPTIONAL fields of another SolverOptions into this
   * one: a field set in @p other wins, an unset one keeps this value.
   *
   * The non-optional fields (algorithm, threads, presolve, log_level,
   * crossover, ...) are not changed — they keep their already-set
   * values.  Use `merge_pass` to layer those too (per-pass blocks and the
   * multi-file `PlanningOptions::merge`).
   */
  void merge(const SolverOptions& other)
  {
    merge_opt(optimal_eps, other.optimal_eps);
    merge_opt(feasible_eps, other.feasible_eps);
    merge_opt(barrier_eps, other.barrier_eps);
    merge_opt(mip_gap, other.mip_gap);
    merge_opt(mip_gap_abs, other.mip_gap_abs);
    merge_opt(integrality_tolerance, other.integrality_tolerance);
    merge_opt(time_limit, other.time_limit);
    merge_opt(log_mode, other.log_mode);
    merge_opt(scaling, other.scaling);
    merge_opt(memory_emphasis, other.memory_emphasis);
    merge_opt(mip_polish, other.mip_polish);
    merge_opt(mip_solution_limit, other.mip_solution_limit);
    merge_opt(barrier_solver, other.barrier_solver);
    merge_opt(hipo_engine, other.hipo_engine);
    merge_opt(mip_lp_algorithm, other.mip_lp_algorithm);
    merge_opt(mip_polish_algorithm, other.mip_polish_algorithm);
    merge_opt(mip_polish_crossover, other.mip_polish_crossover);
    merge_opt(mip_heuristic_effort, other.mip_heuristic_effort);
    merge_opt(mip_root_diving, other.mip_root_diving);
    merge_opt(basis_lu, other.basis_lu);
    merge_opt(kappa_mode, other.kappa_mode);
    merge_opt(cold_solve_without_basis, other.cold_solve_without_basis);
    merge_opt(deterministic_parallel, other.deterministic_parallel);
    merge_opt(accept_optimal_infeas, other.accept_optimal_infeas);
    merge_opt(dual_pricing, other.dual_pricing);
    merge_opt(reset_native_params, other.reset_native_params);
    merge_opt(dse_carry_over, other.dse_carry_over);
    merge_opt(mip_speed_profile, other.mip_speed_profile);
    merge_opt(param_file, other.param_file);
  }

  /**
   * @brief Layer a PER-PASS block (SDDP forward / backward, monolithic,
   *        cascade per-level) on top of these options.
   *
   * `merge` carries only the optional fields, so the per-pass
   * `algorithm`, `crossover`, `presolve`, … were silently dropped.  This
   * adds the non-optional fields with `overlay` sentinel semantics — a
   * per-pass value wins only when it is not at its struct sentinel:
   *  - `algorithm != default_algo`, `threads != 0`, `presolve == false`,
   *    `crossover != automatic`, `log_level != 0`, `max_fallbacks != 2`,
   *    `force_barrier_crossover == true`;
   *  - `advanced_basis == true` also wins (explicit per-pass intent; unlike
   *    the backend `overlay`, which leaves it to the `.prm` ADVIND).
   *
   * Per-pass JSON blocks are parsed with `PassSolverOptionsConstructor`
   * (omitted fields stay at the sentinels), and `--set
   * <pass>.solver_options.<field>` writes into a default-constructed
   * struct, so an omitted field never overrides the base.
   */
  void merge_pass(const SolverOptions& pass)
  {
    merge(pass);
    if (pass.algorithm != LPAlgo::default_algo) {
      algorithm = pass.algorithm;
    }
    if (pass.threads != 0) {
      threads = pass.threads;
    }
    if (!pass.presolve) {
      presolve = false;
    }
    if (pass.crossover != CrossoverMode::automatic) {
      crossover = pass.crossover;
    }
    if (pass.log_level != 0) {
      log_level = pass.log_level;
    }
    if (pass.max_fallbacks != 2) {
      max_fallbacks = pass.max_fallbacks;
    }
    if (pass.force_barrier_crossover) {
      force_barrier_crossover = true;
    }
    if (pass.advanced_basis) {
      advanced_basis = true;
    }
  }

  /**
   * @brief Overlay user-supplied options on top of backend defaults.
   *
   * Start from backend optimal defaults (this), then apply any user
   * option that is not at its sentinel/default value.  User settings
   * always win over backend defaults.
   *
   * Sentinels: algorithm=default_algo, threads=0, log_level=0,
   * max_fallbacks=2, presolve=true, crossover=automatic,
   * force_barrier_crossover=false, advanced_basis=false.
   * Optional fields: has_value() means user specified.
   */
  void overlay(const SolverOptions& user)
  {
    if (user.algorithm != LPAlgo::default_algo) {
      algorithm = user.algorithm;
    }
    if (user.threads != 0) {
      threads = user.threads;
    }
    if (!user.presolve) {
      presolve = user.presolve;
    }
    if (user.crossover != CrossoverMode::automatic) {
      // `crossover` defaults to `automatic` on both sides (struct default
      // for `user` and backend-optimal default).  Mirror the presolve
      // sentinel: only an explicit non-default choice (none/primal/dual)
      // overrides the base — e.g. the SDDP forward pass
      // (`sddp_iteration.cpp fwd_opts.crossover = CrossoverMode::none`) and
      // the elastic-filter clone solve.  Without this the user's
      // `crossover = none` was silently dropped during the overlay, leaving
      // crossover ON on every forward solve — observed on the large
      // hydrothermal case 2026-05-15 in every one of 4 K cplex_*.log files
      // including pure forward passes.
      crossover = user.crossover;
    }
    // Cold-canonical flag (default false): only the explicit "user wants ON"
    // case overrides the base, mirroring the bool sentinels above.  Without
    // this the aperture pass's force_barrier_crossover request was silently
    // dropped during overlay.
    if (user.force_barrier_crossover) {
      force_barrier_crossover = user.force_barrier_crossover;
    }
    // Warm (advanced-basis) request, same "user wants ON" sentinel.  Every
    // LinearInterface solve builds its options as
    // `optimal_options().overlay(user)`, so a flag dropped here never
    // reaches the backend: until #973 the SDDP warm aperture /
    // seeded-forward / backward-target re-solves and the root-basis cache
    // lost `advanced_basis`, and with it the backend's warm path — CPLEX
    // `apply_cplex_warmstart` (ADVIND, STARTALG and the
    // `cplex_warmstart.prm` sibling), HiGHS's warm block and
    // `highs_warmstart.opts`.  Those callers all pin `algorithm`, so the
    // warm method does not change.
    if (user.advanced_basis) {
      advanced_basis = true;
    }
    if (user.log_level != 0) {
      log_level = user.log_level;
    }
    if (user.max_fallbacks != 2) {
      max_fallbacks = user.max_fallbacks;
    }
    // optional fields: user wins if specified
    merge_opt(optimal_eps, user.optimal_eps);
    merge_opt(feasible_eps, user.feasible_eps);
    merge_opt(barrier_eps, user.barrier_eps);
    merge_opt(mip_gap, user.mip_gap);
    merge_opt(mip_gap_abs, user.mip_gap_abs);
    merge_opt(integrality_tolerance, user.integrality_tolerance);
    merge_opt(time_limit, user.time_limit);
    merge_opt(log_mode, user.log_mode);
    merge_opt(scaling, user.scaling);
    merge_opt(memory_emphasis, user.memory_emphasis);
    merge_opt(mip_polish, user.mip_polish);
    merge_opt(mip_solution_limit, user.mip_solution_limit);
    merge_opt(barrier_solver, user.barrier_solver);
    merge_opt(hipo_engine, user.hipo_engine);
    merge_opt(mip_lp_algorithm, user.mip_lp_algorithm);
    merge_opt(mip_polish_algorithm, user.mip_polish_algorithm);
    merge_opt(mip_polish_crossover, user.mip_polish_crossover);
    merge_opt(mip_heuristic_effort, user.mip_heuristic_effort);
    merge_opt(mip_root_diving, user.mip_root_diving);
    merge_opt(basis_lu, user.basis_lu);
    merge_opt(kappa_mode, user.kappa_mode);
    merge_opt(cold_solve_without_basis, user.cold_solve_without_basis);
    merge_opt(deterministic_parallel, user.deterministic_parallel);
    merge_opt(accept_optimal_infeas, user.accept_optimal_infeas);
    merge_opt(dual_pricing, user.dual_pricing);
    merge_opt(reset_native_params, user.reset_native_params);
    merge_opt(dse_carry_over, user.dse_carry_over);
    merge_opt(mip_speed_profile, user.mip_speed_profile);
    merge_opt(param_file, user.param_file);
  }
};

/// A retry that would get less than this many seconds of the remaining
/// `SolverOptions::time_limit` budget is skipped (no solver makes useful
/// progress on a large LP / MIP in under a second, and a zero / negative
/// limit is "no limit" for several backends).
inline constexpr double min_retry_time_slice_s = 1.0;

/// Slack below a positive @p limit_s within which a non-optimal stop counts
/// as a stop by that time limit: 5 % of the limit, but at least two
/// `min_retry_time_slice_s` (and at most half the limit).  The fallback cycle
/// of `LinearInterface::resolve` stops once less than `min_retry_time_slice_s`
/// is left, so a solve whose budget ran out can end up to that much short of
/// the limit, with the status of its last attempt.
[[nodiscard]] constexpr double time_limit_slack_s(double limit_s) noexcept
{
  return std::min(std::max(0.05 * limit_s, 2.0 * min_retry_time_slice_s),
                  0.5 * limit_s);
}

/// Whether a non-optimal solve that took @p solve_s seconds was stopped by
/// its time limit @p limit_s (unset or <= 0: no limit, never).  Status codes
/// cannot tell (CPLEX reports the time-limit stop as abandoned, HiGHS and CLP
/// in a catch-all status), so the measured time decides.
[[nodiscard]] constexpr bool stopped_by_time_limit(
    double solve_s, std::optional<double> limit_s) noexcept
{
  return limit_s.has_value() && *limit_s > 0.0
      && solve_s >= *limit_s - time_limit_slack_s(*limit_s);
}

/// Row count from which an unset `SolverOptions::mip_polish_algorithm`
/// runs the fixed-integer polish LP by cold barrier instead of the warm
/// simplex (CPLEX, 6 threads).  Measured warm vs barrier: PCP 12 h slice
/// (104 k rows) 0.9 s vs 5.2 s; PCP 24 h slice with line losses (211 k
/// rows) 8.4-9.2 s vs 22.6-27.9 s; PCP week 2025-10-05 (1.16 M rows)
/// 686 s vs 47 s; PCP week 2026-05-17 ~400 s (wall-time remainder) vs
/// 147 s (its verify LP).  Log-interpolated crossover ~0.3-0.5 M rows.
inline constexpr int mip_polish_barrier_min_rows = 500'000;

/// Options of a COLD re-solve of the fixed-integer LP on the portable path
/// (`SolverBackend::fix_at_values_and_resolve`).  `mip_polish_algorithm`
/// wins when set (its `default` keeps @p opts).  Unset: cold barrier +
/// crossover from `mip_polish_barrier_min_rows` rows when the caller chose
/// no `algorithm` and the backend is HiGHS or CPLEX, the measured ones;
/// otherwise @p opts unchanged.  A barrier picked here crosses over (the
/// published duals are vertex duals) unless `mip_polish_crossover` says
/// otherwise.  `mip_polish_crossover`, when set, decides the crossover of
/// every barrier fixed LP, the caller's `algorithm = barrier` included;
/// `none` also clears `force_barrier_crossover`.
[[nodiscard]] inline SolverOptions cold_fixed_lp_options(
    SolverOptions opts, std::string_view solver, int num_rows)
{
  const bool auto_barrier = opts.algorithm == LPAlgo::default_algo
      && num_rows >= mip_polish_barrier_min_rows
      && (solver == "highs" || solver == "cplex");
  const auto algo = opts.mip_polish_algorithm.value_or(
      auto_barrier ? LPAlgo::barrier : LPAlgo::default_algo);
  if (algo != LPAlgo::default_algo) {
    opts.algorithm = algo;
    if (algo == LPAlgo::barrier) {
      opts.advanced_basis = false;
      if (opts.crossover == CrossoverMode::none) {
        opts.crossover = CrossoverMode::automatic;
      }
    }
  }
  if (opts.algorithm == LPAlgo::barrier
      && opts.mip_polish_crossover.has_value())
  {
    opts.crossover = *opts.mip_polish_crossover;
    if (opts.crossover == CrossoverMode::none) {
      opts.force_barrier_crossover = false;
    }
  }
  return opts;
}

/// Share of `SolverOptions::time_limit` held back from the MIP for the
/// post-MIP polish LP (see `SolverOptions::mip_polish`), capped at
/// `max_mip_polish_reserve_s`.
inline constexpr double mip_polish_reserve_fraction = 0.05;

/// Upper bound, in seconds, of the polish reserve taken from the MIP.
inline constexpr double max_mip_polish_reserve_s = 300.0;

/// The polish LP always gets at least this many seconds, even when the MIP
/// consumed the whole `time_limit` budget (a fixed-integer LP warm-started
/// from the incumbent basis is usually a few pivots; a cold barrier on a
/// large UC needs more — the reserve above is what normally covers it).
inline constexpr double min_mip_polish_time_slice_s = 10.0;

/// Polish reserve for a MIP solve under @p time_limit:
/// `min(mip_polish_reserve_fraction * limit, max_mip_polish_reserve_s)`,
/// or 0 when no limit is set.
[[nodiscard]] constexpr double mip_polish_reserve(
    std::optional<double> time_limit) noexcept
{
  if (!time_limit.has_value() || *time_limit <= 0.0) {
    return 0.0;
  }
  const double share = mip_polish_reserve_fraction * *time_limit;
  return share < max_mip_polish_reserve_s ? share : max_mip_polish_reserve_s;
}

/// Remaining wall-clock budget of @p time_limit after @p elapsed_s seconds.
///
/// `std::nullopt` when no limit is set (unset or <= 0 ⇒ unlimited);
/// otherwise `time_limit - elapsed_s`, which may be zero or negative once
/// the budget is exhausted.
[[nodiscard]] constexpr std::optional<double> remaining_time_limit(
    std::optional<double> time_limit, double elapsed_s) noexcept
{
  if (!time_limit.has_value() || *time_limit <= 0.0) {
    return std::nullopt;
  }
  return *time_limit - elapsed_s;
}

}  // namespace gtopt
