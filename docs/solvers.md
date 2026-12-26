# Supported LP/MIP Solvers

gtopt builds a sparse LP/MIP and hands it to a solver **plugin**
(`libgtopt_solver_<name>.so`) loaded at runtime.  This page lists the
supported solvers, how well each one is tested, and the limitations that
matter when choosing one.

## Summary

| Solver | License | LP | MIP | Basis / warm start | Status | Recommended for |
|--------|---------|----|-----|--------------------|--------|-----------------|
| [CPLEX](https://www.ibm.com/products/ilog-cplex-optimization-studio) | commercial | yes | yes | yes | tested | everything (monolithic, SDDP, cascade, MIP) |
| [HiGHS](https://highs.dev) | MIT | yes | yes | yes | tested | everything; the recommended open-source choice |
| [MindOpt](https://opt.alibabacloud.com) | commercial | yes | yes | yes | tested | everything |
| [SCIP](https://www.scipopt.org) | Apache-2.0 | yes | yes | **no** | tested | MIP; LP works but every re-solve is cold |
| [CBC](https://github.com/coin-or/Cbc) | EPL-2.0 | yes | yes | yes (via CLP) | tested | LP; for MIP prefer HiGHS or a commercial solver |
| [CLP](https://github.com/coin-or/Clp) | EPL-2.0 | yes | **no** | yes | tested | pure LP only |
| [cuOpt](https://github.com/NVIDIA/cuopt) | Apache-2.0 | yes (GPU) | yes (GPU) | **no** | tested, **monolithic only** | large monolithic LPs on an NVIDIA GPU |
| [Gurobi](https://www.gurobi.com) | commercial | yes | yes | yes | **code present, not tested** | — |

"Tested" means the plugin runs the C++ unit tests and the solver-agnostic
test suites (`--solver <name>`), plus end-to-end cases.  Gurobi's plugin
compiles and implements the full backend interface, but no Gurobi license
was available to run the test suites, so treat it as experimental.

> **Tested is not a guarantee.**  Passing the test suites does not mean a
> solver works on every case.  Several backends already needed special
> handling to behave correctly (objective-constant reporting, infinity
> sentinels, presolve and warm-start settings), and
> a particular case — or a new solver version — may still expose a problem
> in the future.  Keep **at least two solvers** available (for example
> HiGHS plus a commercial one) and compare their results from time to
> time — and always when a run looks suspicious: same status and the
> same objective within tolerance (see below for why the rest may differ).

### Why results differ between solvers (degeneracy)

Power-system LPs are highly **degenerate**: they usually have many optimal
solutions, not one.

- **Primal ties (dual degeneracy).** Two units with the same cost, two
  parallel paths with no losses, hydro water that can be used in either of
  two blocks at the same value, an unbinding line — any of these leaves a
  whole set of dispatches with exactly the same total cost.  Each solver
  (and each version, presolve setting, algorithm, thread count or even a
  small change in the case) may return a different vertex of that set.
- **Non-unique duals (primal degeneracy).** When more constraints are
  active than strictly needed — a unit at its limit while a line is also
  at its limit, a reservoir at its bound — the marginal prices (LMPs,
  water values, line duals) are not unique: any value in an interval is
  correct, and different solvers pick different ends of it.
- **Tolerances.** Solvers stop when feasibility and optimality are met
  within tolerances (typically 1e-6 to 1e-9, after scaling), so small
  violations, tiny non-zero flows and last-digit differences in the
  objective are normal.  Barrier and first-order (PDLP) methods without
  crossover return interior or ε-optimal points rather than vertices.

So it is **expected** that two solvers — or the same solver in two
versions, or on two slightly different cases — report the same objective
(within the relative tolerance) but different dispatch, flows or prices.
That is not a bug.  What *is* a warning sign:

- different status (optimal vs. infeasible/unbounded) on the same case;
- objectives that differ by more than the solver tolerance;
- a solution that violates bounds or balances beyond tolerance;
- duals with the wrong sign for the constraint type, or prices far outside
  the range the costs allow.

When comparing, compare the objective first; compare primal and dual
values only where the solution is known to be unique, or through
aggregates that are less sensitive to ties (total cost, energy by
technology, total spill) — these too can move when costs tie exactly.  Small
tie-break costs (for example
`loss_thermal_cost` on line losses) are a deliberate way to make some of these
choices unique.

## Solver versions used in development

The plugins were developed and tested against these versions.  Other
versions of the same API usually work, but they have not been checked;
when you use a different one, compare it against a second solver (see the
note above).

| Solver | Versions developed / tested with | Notes |
|--------|----------------------------------|-------|
| CPLEX | 22.1.1 | |
| HiGHS | 1.16.1; 1.16.0; 1.15.0; 1.12.0 | 1.16.1 is the pin (parallel MIP by default), as the gtopt fork [HiGHS-dse](https://github.com/gtopt-community/HiGHS-dse) tag `gtopt-1.16.1-dse.9` (`tools/highs_pin.sh`): the HiGHS of every release, `install.sh` build and CI job; distribution packages (Ubuntu 26.04 / Debian 13 ship upstream 1.12.0) are not used |
| MindOpt | 2.3.0 | `algorithm: barrier` applies to LP solves only: 2.3.0 crashes with barrier on a model with integer columns, so a MIP solves with MindOpt's automatic method (logged once).  `crossover: none` sets `SolutionTarget = 1` (interior solution, no basis) |
| SCIP | 9.1.1 | `install.sh` installs the SCIP Opt Suite 10.1.0 package, not yet covered by the test suites |
| CBC / CLP | 2.10.12 / 1.17.10 | Ubuntu/Debian `coinor-libcbc-dev` / `coinor-libclp-dev`.  gtopt cannot run the CLP barrier: `algorithm: barrier` runs the primal simplex and ignores `barrier_eps`, with one warning.  The SDDP passes ask for `barrier` when no algorithm is set, so they give this warning too |
| cuOpt | 26.10.1; 26.12 (nightly) | minimum 26.10 (method enum renumbered); the C API ships in the `libcuopt_mathopt` wheel; `install.sh` installs exactly 26.10.1 |
| Gurobi | — | written against the C API of Gurobi 10–14 (`libgurobi100` … `libgurobi140`); not run against any version |

**Tried another version?**  If you run gtopt with a solver version not
listed here — and it works, or it does not — please tell us in the
community
[Discussions](https://github.com/gtopt-community/gtopt/discussions) (or
open an issue for a failure), with the solver, its version and the case
type, so this table can grow.

`gtopt --solvers` lists the plugins that load and, for each, which solver
library it actually uses (see [Plugin integrity](#plugin-integrity)); each
solve logs the solver name and the version of the library loaded at run
time in the run log (for example `solver=highs/1.16.1`).

## Choosing a solver

- **Default**: when `--solver` is not given, gtopt picks the first
  available plugin in the order `cplex > highs > mindopt > cbc > clp`.
  Gurobi, SCIP and cuOpt are opt-in (`--solver gurobi|scip|cuopt` or the
  `GTOPT_SOLVER` environment variable).  A `GTOPT_SOLVER` solver that is
  not installed falls back to this order with a warning; one whose plugin
  was refused by the [integrity check](#plugin-integrity) is an error
  (`GTOPT_SOLVER_FALLBACK_ON_REFUSED=1` falls back instead).
- **Open source**: use **HiGHS**.  It handles LP and MIP and supports the
  basis warm start that SDDP and cascade depend on.
- **Problems with integer variables** (unit commitment, integer expansion
  modules, integer cuts, MIP starts): use HiGHS or a commercial solver
  (CPLEX, MindOpt).  CBC solves MIPs but is much slower and less robust on
  these models; it is not recommended for them.  **Never use CLP**: it is a
  pure LP solver and cannot handle integer variables.
- **SDDP / cascade**: use a solver with basis support (CPLEX, HiGHS,
  MindOpt, CLP/CBC for pure LP).  Backward-pass apertures are dual
  re-solves warm-started from the forward-pass basis; without a basis every
  solve is cold.

List the plugins that load on the current machine with:

```bash
gtopt --solvers
```

## SOS2 (special-ordered sets)

The SOS2 λ-form of the `tangent_signed_flow` loss model
(`loss_use_sos2 = true` with `loss_secant_segments > 1`, see
[the formulation](formulation/mathematical-formulation.md)) needs SOS2
constraints.  Support per backend:

| Solver | Native SOS2 | API | `loss_use_sos2` with default `sos2_fallback: error` | with `sos2_fallback: binary` |
|--------|-------------|-----|--------------------------------------------------|------------------------------|
| CPLEX | yes | `CPXaddsos` (type 2) | native SOS2 | native SOS2 |
| Gurobi | yes (not tested, see below) | `GRBaddsos` (`GRB_SOS_TYPE2`) | native SOS2 | native SOS2 |
| SCIP | yes | `SCIPcreateConsBasicSOS2` | native SOS2 | native SOS2 |
| HiGHS | **no** (HiGHS has no SOS constraints) | — | LP load fails with an error | binary encoding (MIP) |
| CBC | **no** (no SOS entry point on the OSI bridge) | — | LP load fails with an error | binary encoding (MIP) |
| MindOpt | **no** (left out on purpose: 2.3.0 ignores SOS2 or reports false infeasibility) | — | LP load fails with an error | binary encoding (MIP) |
| CLP | no (LP only) | — | LP load fails with an error | not usable (MIP) |
| cuOpt | no | — | LP load fails with an error | binary encoding (MIP) |

- **Never a silent drop.**  With the default `sos2_fallback: error`, a
  backend without SOS2 rejects the LP at load time; the message names
  the fixes (`--solver cplex|gurobi|scip`, `sos2_fallback: binary`, or
  turning `loss_use_sos2` off).
- **`sos2_fallback: binary`** replaces each SOS2 set of `n` weights by
  `n−1` binary segment selectors, `Σ z = 1` and `λ_l ≤ z_{l−1} + z_l`.
  The feasible set and the optimum are the same as with native SOS2;
  only the branching differs.  `binary_always` uses this encoding on
  every backend, which is useful to cross-check a native SOS2 run.
- **Open-source path:** SCIP (native SOS2) or HiGHS with
  `sos2_fallback: binary`.  Both are covered by
  `test/source/test_sos2_backends.cpp`, which also checks them against
  the native CPLEX optimum on the IEEE 4-bus SOS2 fixture.

## Limitations by solver

### CLP

Pure LP solver.  It reports no MIP support, so it must not be used for
cases with integer variables.  For LP-only cases (economic dispatch, DC
OPF, LP relaxations) it works and supports warm starts.

### CBC

CBC handles integer variables and shares the CLP plugin (`osi`), so its LP
behaviour is the same as CLP's.  For MIP it is markedly weaker than HiGHS
and the commercial solvers; prefer those whenever the case has integer
variables.

Two CBC traits are compensated by the plugin so that re-solves give the
same answers as on the other MIP backends:

- CBC's branch-and-bound leaves the integer columns' bounds at their
  final node.  The plugin restores the model's bounds afterwards.
- CBC keeps the cutoff of the previous search, so a re-solve after an edit
  could keep the old plan.  The plugin resets that state before every
  search.

### HiGHS

How gtopt's generic solver options map onto HiGHS (1.16):

| gtopt option | HiGHS setting |
|--------------|---------------|
| `algorithm: default` | `solver=choose` (dual simplex for LPs) |
| `algorithm: dual` / `primal` | `solver=simplex`, `simplex_strategy=1` / `4` |
| `algorithm: barrier` | `solver` from `barrier_solver`: `auto` (default) = `hipo` in the monolithic method, `ipx` in SDDP and cascade; `hipo` = **HiPO** (parallel; IPX if the HiGHS build has none); `ipx` = IPX (serial) |
| `crossover: none` | `run_crossover=off` (any other value: `on`), set on every solve |
| `mip_polish_crossover: none` (MIP) | `run_crossover=off` on the cold barrier fixed-integer LP only (unset: `on` there) |
| `threads: 0` (default) | 4 for an LP, every physical core for a MIP |
| `mip_lp_algorithm` (MIP root LP) | `mip_lp_solver`: unset/`default` = `choose`, `primal`/`dual` = `simplex`, `barrier` = the `barrier_solver` IPM |
| `barrier_solver` (MIP) | `mip_ipm_solver`: as for an LP (`auto` = `hipo` in the monolithic method) |
| `mip_heuristic_effort` | `mip_heuristic_effort` (unset: HiGHS 0.05, or 0.5 under `mip_start_effort: repair`) |
| `mip_root_diving` (MIP) | `mip_heuristic_root_diving` = -1 (`auto`), 0 (`off`), 1 (`early`), 2 (`late`); gtopt fork only |
| `basis_lu` | `simplex_lu_backend` = `gtlu_basis` (`gtlu`, and `auto` on an LP) or `highs` (`native`, and `auto` on a MIP or on the retries of a failed LP); only a gtopt fork built with gtopt-lu. The crossover keeps the LU of HiGHS (`crossover_lu_backend` = `highs`) unless the options file changes it. The static sealed build has no gtopt-lu in HiGHS |
| `advanced_basis` (warm start) | simplex, presolve off, off the resident basis; a solve with no resident basis stays cold, with presolve (`cold_solve_without_basis: false` applies the warm settings anyway) |
| `kappa_mode` | `estimate`: `getKappa(exact=false)`; `exact`: `getKappa(exact=true)`; `off`: not computed nor printed (default: `$GTOPT_KAPPA_MODE`, else the compiled default, `off` in release builds) |
| `dse_carry_over` | the fork's `carry_over_dse_weights_when_adding_rows` / `_adding_cols` / `_when_setting_identical_basis` (gtopt-community/HiGHS-dse only; probe-guarded, upstream HiGHS ignores the flag). Unset: fork default off. See "DSE weight carry-over" below |
| `mip_speed_profile` (MIP) | for the MIP `run()` only, restored after it: `ipm_cleanup_simplex_strategy` = 4, `ipm_cleanup_near_optimal_max_primal_infeasibility` = 1e3, `carry_over_dse_weights_when_adding_rows` / `_deleting_rows` / `_setting_identical_basis` = true; each option only when the loaded libhighs has it. Unset: off. See "MIP speed profile" below |

- **Barrier is parallel only with HiPO.**  `solver=ipm` picks HiPO when
  `libhighs_extras.so` (built with `-DHIPO=ON`, see `BUILDING.md`) sits
  next to `libhighs.so`; HiPO parallelises the ordering, the normal
  equations and the multifrontal factorisation over the HiGHS `threads`.
  Without it HiGHS falls back to IPX, which is essentially serial.
  Crossover (HiPO or IPX) is IPX's crossover and runs serially.
- **Without crossover** (`crossover: none`) HiGHS returns the interior
  point: primal values plus interior row duals and reduced costs, no
  basis.  `LinearInterface` uses those duals directly; they are optimal
  duals up to the barrier tolerance (relative primal-dual gap ~1e-9 with
  IPX, ~5e-9 with HiPO on the CEN SDDP cells), so a Benders cut built
  from them is valid once its intercept is lowered by that gap, which the
  SDDP forward pass already does (`interior_cut_rel_gap`).  The next
  solve of that LP starts cold: there is no basis to warm-start from.
- **SDDP cells: dual simplex is the right HiGHS method.**  On the CEN 2y
  cells (about 10^4 rows, 5 MB LP files) a cold dual simplex takes
  0.9 s, a warm re-solve with the next iteration's cuts 0.6 s and an
  aperture re-solve 0.3 s, while HiPO takes 1.3 s without crossover and
  2.1 s with it, and hardly scales with threads at this size (1.5 s on 1
  thread, 1.3 s on 16).  The barrier-without-crossover forward pass
  therefore pays off with solvers whose barrier is fast on LPs of this
  size, and not with HiGHS.  HiPO pays off on large LPs (monolithic runs,
  big relaxations) — see the benchmark in the HiPO commit message.
- **MIP root with an IPM does not help on gtopt UC MIPs.**  On
  `cuc39_r10_s10` (26 k rows, 2 160 binaries, 8 threads) the default
  root found its first incumbent at 5.5 s (objective 3447) and stopped
  at a 1 % gap after 18 s (985.8); `mip_lp_algorithm: barrier` with
  HiPO found a better first incumbent (997) but later, at 8.0 s, and
  needed 24.7 s; IPX 9.0 s / 25.2 s.  `mip_heuristic_effort: 0.3` and
  1 or 16 threads changed nothing before the 1 % gap.  The defaults
  therefore stay; the options exist for other models.
- **kappa** is the Hager estimate of the basis condition number (as
  CPLEX's `CPX_KAPPA`; `kappa_mode: exact` for the exact value, `off`
  to skip it); it is unavailable after an IPM solve, with or without
  crossover.
- **crossover is applied on every solve**, so a forward solve with
  `crossover: none` does not leave the backward re-solves of the same
  LP without crossover.  Set `none` in every pass to keep it off.
- **DSE weight carry-over** (`dse_carry_over: true`, the gtopt HiGHS fork
  only).  Adding rows to an LP with a useful basis extends the basis with
  basic slacks, so the resident dual steepest-edge weights stay valid; the
  fork can carry them into the next dual simplex solve instead of
  recomputing the O(num_row) weights (measured at 57 % of a warm re-solve
  after `addRows` when the patch landed).  The SDDP optimality-cut loop
  (add cut rows, warm dual re-solve) and the forward-pass coordinated seed
  (an identical-basis `setBasis`) are the target pattern.  Measured on the
  dep86 LP dump with the gtopt warm path (30 rounds of 6 biting cuts,
  7 seeds): a wash on iteration counts, ~25 % median warm-re-solve CPU
  (wins −20…−44 % on 5/7 seeds, one +4 % regression; docs/analysis/
  dse-carryover-ab.md).  The options stay "experimental, default off" in
  the fork, so the gtopt flag is opt-in and unset by default.
- **MIP speed profile** (`mip_speed_profile: true`, the gtopt HiGHS fork).
  HiGHS solves the MIP root LP by dual simplex from a slack basis; on the
  CEN PCP unit-commitment MIP (110 h, 321 k rows) that root alone takes
  hours.  There, `mip_lp_algorithm: barrier` with `barrier_solver: hipo`
  solves the root by HiPO + crossover, and the fork keeps the crossover
  basis for the cut loop.  The profile cleans up an imprecise crossover
  by primal simplex with a relaxed near-optimal test (standalone root:
  1265 s → 785 s) and carries the DSE weights across the cut rows added
  and deleted in every separation round (12 h PCP sub-case to 0.01 %:
  1968 s → 1523 s).  It leaves the root algorithm alone: on the 12 h
  sub-case the dual-simplex root wins (1523 s vs 2339 s with HiPO).  The
  options are written for the MIP `run()` only and restored after it,
  each one only when the loaded libhighs has it, so continuous LP solves
  and upstream HiGHS are unaffected.

### SCIP

SCIP does not expose a simplex basis through the plugin, so basis
round-trips and warm starts are unavailable: each LP re-solve starts from
scratch.  It is correct for SDDP but slow there; it is a reasonable
open-source MIP alternative for monolithic runs.

### cuOpt (NVIDIA GPU)

cuOpt is supported **for the monolithic method only**.  SDDP and cascade
rely on two things cuOpt does not provide:

- **No warm start**: setting a basis or solution hint is a no-op, so every
  re-solve (forward pass, backward-pass apertures) rebuilds from scratch.
- **Duals that are not vertex duals**: the barrier method maps to cuOpt's
  concurrent mode, which can finish with PDLP.  PDLP duals are
  ε-optimal rather than exact basic duals, so Benders cuts built from them
  are not guaranteed valid.

cuOpt needs an NVIDIA GPU and driver; without one the plugin loads but
fails its validation and is skipped.  `install.sh` installs it from the
`libcuopt-cu12` / `libcuopt-cu13` wheels (version 26.10.1) when a GPU is
present.

With the pluggable-backend cuOpt fork (`feat/pluggable-lu-crossover`), the
CPU basis LU and CPU crossover are selectable per case through
`solvers/cuopt.cfg` / `cuopt.prm` (see
[cuOpt tuning file](usage.md#cuopt-tuning-file-cuoptcfg)):
`simplex_factor_backend = native | gtlu` (`gtopt-lu::BasisLu`, also used
inside CPU crossover dual/primal pushes and primal clean-up) and
`crossover_backend = native | highs | off` (HiGHS/IPX crossover loaded at
run time via the `highs_xover_*` C ABI v1, degrading cleanly to native when
libhighs does not export it; gtopt names the libhighs of its own HiGHS
plugin unless `crossover_highs_library` gives another absolute path), with `crossover_highs_cleanup = none | highs |
cuopt` for the clean-up of a non-optimal HiGHS vertex.  Defaults: `native` LU, and for
LPs the `highs` crossover when both libraries support it (faster than
`native` in 12 of 12 runs on four gtopt LPs; `native` for MIPs).  gtopt's
presolve policy and interior-point vertex warnings are unchanged.  See
[analysis/cuopt-pluggable-lu-crossover.md](analysis/cuopt-pluggable-lu-crossover.md)
for the A/B benchmark (`tools/bench_cuopt_pluggable.py`).

### Gurobi

The plugin is implemented (LP, MIP, basis, native SOS2 via `GRBaddsos`)
but has **not been tested** against a real Gurobi installation; the
Gurobi cases in `test/source/test_sos2_backends.cpp` skip when the
plugin is missing.  Reports and fixes are welcome.

### Commercial solvers in general

CPLEX, Gurobi and MindOpt are never installed by gtopt: install them
yourself with a valid license and point the build at them (see
[BUILDING.md](../BUILDING.md); `install.sh` detects CPLEX under
`/opt/cplex`, `~/opt/cplex` and `CPLEX_Studio*` trees, Gurobi under
`/opt/gurobi*` and `~/gurobi*`, MindOpt under `/opt/mindopt` and
`~/mindopt`).

## Plugin search path

Plugins load only from gtopt's own tree (closed by default,
[security.md](security.md#closed-by-default)):

- an **installed** gtopt (install marker present) searches
  `$GTOPT_PLUGIN_DIR` if it lies inside the install prefix, then
  `<prefix>/lib/gtopt/plugins/` only;
- a gtopt in its **build tree** (developer runs, ctest) searches
  `$GTOPT_PLUGIN_DIR` if it lies inside the build directory, then
  `<exe>/../lib/gtopt/plugins/`, `<exe>/plugins/`, `<exe>/../plugins/`
  and `<exe>/`.

A `$GTOPT_PLUGIN_DIR` outside that tree (and the old
`/usr/local/lib/gtopt/plugins/` fallback, unless the prefix is
`/usr/local`) is ignored with a warning; `--allow-external-plugins` (or
`GTOPT_ALLOW_EXTERNAL_PLUGINS=1`) searches it anyway and warns.  A sealed
gtopt and `--plugin-trust strict` keep their stricter rules.

A plugin file that is world-writable, or that sits in a world-writable
directory (such as `/tmp`), is never loaded; the refusal is listed by
`gtopt --solvers`.  Each loaded plugin path is logged at info level, and
every `GTOPT_*` environment variable in effect (including
`GTOPT_PLUGIN_DIR`) is logged at start-up, with secret-like values masked.

Under `security_checks = full` (the default of an installed gtopt; see
[Security-check profile](security.md#security-check-profile---security-checks))
the SHA-256 of every plugin file is computed before it is loaded, logged,
shown by `gtopt --solvers` and recorded in the run's `solver_status.json`
(`solver_plugins`).  For production deployments, `--plugin-trust strict`
pins the plugin directory, refuses plugin files that are not owned by
root or the running user or that are group-writable, and
`--plugin-allowlist FILE` loads only plugins whose hash is listed; see
[Security: plugin trust](security.md#solver-plugin-trust---plugin-trust---plugin-allowlist).

## Plugin integrity

Before and after loading a plugin, gtopt checks that it is the plugin it
expects, linked to the solver library it was compiled against.  This
catches a plugin picked up from another build tree, a stale plugin left in
an install directory, and a different solver library shadowing the one the
plugin was built with (for example an old `~/.local/lib/libhighs.so.1`
found through `LD_LIBRARY_PATH`).

| Check | How |
|-------|-----|
| **Build-id manifest** (before `dlopen`) | The linker writes a GNU build-id note into every plugin; at build and install time CMake writes it to `libgtopt_solver_<name>.so.build-id` next to the plugin.  gtopt compares the two: a mismatch means the `.so` was replaced or copied without its manifest. |
| **Build tag** | The host and every plugin embed `<git describe>+<build-tree id>` (`gtopt_plugin_build_tag`); a different tag means another build tree or a stale install. |
| **Solver library version** | The plugin reports the solver version from the headers it was compiled with and the version of the library loaded at run time (`gtopt_solver_build_info`); gtopt finds that library's path and build-id.  A different major.minor version fails the check; a patch-only difference is logged and accepted. |
| **RUNPATH shadowing** | gtopt compares the loaded solver library with the one the plugin's RUNPATH points to (`LD_LIBRARY_PATH` takes precedence over RUNPATH). |
| **Missing identity** | A plugin without a manifest, a build-id or the identity entry points (built by an older gtopt). |
| **Solver library identity** (every plugin) | At build time CMake records the GNU build-id (else the SHA-256) of every shared library the plugin links and compiles it into the plugin (`gtopt_plugin_linked_libraries`).  At load gtopt reads the build-id of the solver library actually mapped in the process (the object that defines the solver's version function) and compares: a library the plugin was not linked against, or one with another build-id, is **foreign**, even when it reports the right version.  See [Solver library identity](#solver-library-identity). |
| **Solver version pin** (HiGHS) | The plugin reports the release gtopt is pinned to (`gtopt_solver_version_pin`; CMake `GTOPT_HIGHS_PIN_VERSION`, 1.16.1) and gtopt compares it with the version of the library loaded at run time.  Unlike the check above, the patch counts: another release can end on another optimal vertex of a degenerate LP.  See [Solver version pin](#solver-version-pin-highs). |

One option decides what a failed check does:

| Value | Effect |
|-------|--------|
| `error` (default) | Refuse the plugin (or, for a solver-library check, that solver) with an error. |
| `warning` | Log a warning that names the paths and versions involved, and load the plugin. |

The mode comes from, in order of precedence:

1. the command-line flag `--plugin-check warning|error`;
2. the environment variable `GTOPT_PLUGIN_CHECK=warning|error` (an empty
   or invalid value is ignored with a warning);
3. the compiled-in default, set at configure time with the CMake option
   `GTOPT_PLUGIN_CHECK_DEFAULT` (`error` unless configured otherwise;
   any other value fails the configure step):

   ```bash
   cmake -S all -B build -DGTOPT_PLUGIN_CHECK_DEFAULT=warning
   ```

It is not a planning option because plugins can load before the planning
file is read (`--solvers`, `--check-solvers`).  `gtopt --help` shows the
compiled-in default, and `gtopt --version` and `gtopt --solvers` end with
the effective mode and its source, for example:

```text
plugin check: error (compiled default)
plugin check: warning (from $GTOPT_PLUGIN_CHECK; compiled default: error)
```

Plugins built in the same build tree as the binary, or installed with it
by `cmake --install`, always pass.  When you copy plugins by hand (for
example next to the binary), copy each `libgtopt_solver_<name>.so.build-id`
manifest with its plugin, or the plugin is refused as unidentified.  Use
`--plugin-check=warning` to run with a plugin from another build anyway.

The ABI version check is separate and always refuses a plugin built
against an incompatible plugin interface.  CPLEX is linked statically into
its plugin, so its library cannot differ (`linked statically into the
plugin`).  CBC has no run time version query; its library path is shown
and its version is left unchecked.

### Solver library identity

The version checks trust what the solver library reports about itself, so
a fake `libhighs.so.1` that answers "1.16.0" would pass them, and the
RUNPATH check only compares paths.  The identity check does not trust the
library: it compares the GNU build-id of the library mapped at run time
with the one recorded when the plugin was linked (SHA-256 of the file when
the library has no build-id).  It applies to every plugin linked against
a shared solver library (HiGHS, Gurobi, MindOpt, SCIP, cuOpt, CLP/CBC);
a solver linked statically into its plugin (CPLEX) reports `static`.

| Status | Meaning |
|--------|---------|
| `verified` | same build-id (or SHA-256) as at build time |
| `verified, sha256 verified` | full-library hash build: same build-id and same file content |
| `SHA256 MISMATCH` | full-library hash build: the build-id matches but the file content does not (a modified copy that kept the build-id note) |
| `sha256 unverified` | full-library hash build: the loaded file cannot be read |
| `verified (build-id; sha256 skipped: security checks light)` | full-library hash build under `security_checks = light`: build-id checked, content hash deliberately not computed |
| `FOREIGN` | another build-id, or a library the plugin was not linked against (e.g. an `LD_PRELOAD` interposing the solver's functions) |
| `unverified` | the loaded library's identity cannot be read (no build-id) |
| `static` / `unchecked` | nothing to compare (static solver; plugin from an older gtopt) |

Every status but `verified`, `static` and `unchecked` is refused under
plugin check mode `error`, with the loaded and the expected path and
build-id and the values of `LD_LIBRARY_PATH` / `LD_PRELOAD`.  Only two
overrides turn the refusal into a warning: `GTOPT_<SOLVER>_ALLOW_UNPINNED=1`
(e.g. `GTOPT_HIGHS_ALLOW_UNPINNED=1`) and `--plugin-check=warning`.  A
plugin built with `-DGTOPT_HIGHS_ALLOW_UNPINNED=ON` (as `install.sh` does)
accepts another HiGHS *version*, but not another *library*: it still
verifies that it runs with the very library it was linked against, which
an `install.sh` build always does.  A refused solver is unavailable: `--solver` and
`GTOPT_SOLVER` naming it fail with exit code 3.  For example:

```text
Solver 'highs': the loaded library /tmp/fake/libhighs.so.1 (soname libhighs.so.1, build-id 5c0f...) is not the library the plugin was built against (/opt/highs-1.16.0/lib/libhighs.so.1.16.0, build-id 7b9ca7b14efe...); a foreign or replaced solver library (LD_LIBRARY_PATH=/tmp/fake, LD_PRELOAD=<unset>). Fix: remove it from LD_LIBRARY_PATH / LD_PRELOAD, restore /opt/highs-1.16.0/lib/libhighs.so.1.16.0, or rebuild gtopt against the library you want to use. Refused (plugin check mode 'error'; set GTOPT_HIGHS_ALLOW_UNPINNED=1 or use --plugin-check=warning to load it anyway).
```

Upgrading the solver library in place (e.g. a distro package update)
changes its build-id: rebuild gtopt, or set the override.  `gtopt
--solvers` shows the status after the build-id, e.g. `[build-id
7b9ca7b14efe, verified]`.

#### Full-library hash (`-DGTOPT_SOLVER_LIB_FULL_HASH=ON`)

A build-id is a note inside the file, so a modified copy of the library
can keep it (e.g. `objcopy --add-section`, or a patched code byte) and
pass the build-id check.  Configure with `-DGTOPT_SOLVER_LIB_FULL_HASH=ON`
(default `OFF`) to close that gap: each plugin then also records the
SHA-256 of every shared library it links, and at load gtopt hashes the
file of the solver library actually mapped (resolved from the loaded
object, not from a search path) and refuses a different content with
status `SHA256 MISMATCH` (same overrides as above):

```text
Solver 'highs': the loaded library /x/plugins/libhighs.so.1 (soname libhighs.so.1, build-id 7b9ca7b14efe...) has the build-id of the library the plugin was built against (/opt/highs-1.16.0/lib/libhighs.so.1.16.0) but sha256 41c2... (expected sha256 9d07...): its content differs -- a modified or forged copy (LD_LIBRARY_PATH=<unset>, LD_PRELOAD=<unset>). Fix: restore /opt/highs-1.16.0/lib/libhighs.so.1.16.0, or rebuild gtopt against the library you want to use. Refused (plugin check mode 'error'; set GTOPT_HIGHS_ALLOW_UNPINNED=1 or use --plugin-check=warning to load it anyway).
```

The hash runs only under `security_checks = full` (a library without a
build-id is always hashed: that hash is its identity check).  The cost
is one SHA-256 of each loaded solver library per process start,
about 7 ms per MB (logged at info level, e.g. `highs: sha256 of ... in
51.3 ms`).  Measured on a Xeon build host: libhighs 1.16.0 (7.2 MB) 51 ms,
libClp (1.7 MB) 11 ms, libCbc (1.2 MB) 8 ms.  `gtopt
--solvers` prints whether the option is on (`Solver-library full hash
(GTOPT_SOLVER_LIB_FULL_HASH): on`) and the per-library result, e.g.
`[build-id 7b9ca7b14efe, verified, sha256 verified]`.

### Solver version pin (HiGHS)

gtopt pins HiGHS to one release, `GTOPT_HIGHS_PIN_VERSION` (1.16.1): the
version CI builds and the goldens are generated with.  Another HiGHS can
end on another optimal vertex of a degenerate LP, so the duals and costs
differ from the goldens even though both solutions are optimal.  The pin
is enforced twice:

- at **configure** time, a HiGHS other than the pinned release is an error
  unless `-DGTOPT_HIGHS_ALLOW_UNPINNED=ON` (see `BUILDING.md`);
- at **run** time, the HiGHS plugin carries the pin (and whether it was
  built with `GTOPT_HIGHS_ALLOW_UNPINNED=ON`), and gtopt refuses it when the
  `libhighs` loaded at run time is not exactly that release, for example
  a distro `libhighs` 1.12 found instead of `~/opt/highs-1.16.1`.  HiGHS is
  then not available; an explicit `--solver highs` fails with the reason
  instead of switching to another solver:

```text
Solver 'highs' not available.
  Plugin /path/to/libgtopt_solver_highs.so: Solver 'highs': the loaded library /usr/lib/x86_64-linux-gnu/libhighs.so.1.12.0 is highs 1.12.0, but this gtopt pins highs 1.16.1 (the release CI builds and the goldens are generated with; another release can end on another optimal vertex of a degenerate LP and change duals and costs). Fix: rebuild gtopt against a highs 1.16.1 prefix (-DHIGHS_ROOT_DIR=, e.g. ~/opt/highs-1.16.1) and do not shadow that library through LD_LIBRARY_PATH. Refused (plugin check mode 'error'; set GTOPT_HIGHS_ALLOW_UNPINNED=1, rebuild with -DGTOPT_HIGHS_ALLOW_UNPINNED=ON, or use --plugin-check=warning to load it anyway).
Available solvers: clp, cbc
```

The mismatch only warns ("Loading it anyway (...)", naming the reason)
when any of these holds:

| Override | Scope |
|----------|-------|
| `GTOPT_HIGHS_ALLOW_UNPINNED=1` (also `true`/`yes`/`on`) | this process: the pin and the library identity check |
| plugin built with `-DGTOPT_HIGHS_ALLOW_UNPINNED=ON` (`install.sh` does) | that build: the pin check only, never the identity check |
| plugin check mode `warning` (`--plugin-check`, `GTOPT_PLUGIN_CHECK`) | every integrity check |

The same holds for the `GTOPT_SOLVER` environment variable: when the
solver it names belongs to a plugin that was **refused** by any integrity
check (build-id, build tag, library version, shadowing or this pin),
gtopt fails with the same error and exit code 3 instead of falling back.
When the named solver simply has no plugin (not installed), gtopt still
warns and falls back to the automatic choice.  Set
`GTOPT_SOLVER_FALLBACK_ON_REFUSED=1` to fall back on a refused plugin as
well (the behaviour before this check).

A runtime library that does not report its version is treated like a
mismatch (`pin unverified`).  `gtopt --solvers` shows the pin after the
compiled/runtime versions, e.g. `runtime 1.16.0, compiled 1.16.0 (match),
pin 1.16.0 (pinned)`; a refused HiGHS is listed under "Refused plugins".
Plugins without a pin (other solvers, or a HiGHS plugin configured with
an empty `GTOPT_HIGHS_PIN_VERSION`) are not checked.

`gtopt --solvers` prints, after the list of solver names:

```text
Plugin details:
  highs: /path/to/build/plugins/libgtopt_solver_highs.so
    build-id   a3f9b01458f1 (manifest: match)
    build tag  v1.2.0-12-gf0130c3ec2ee+ba9d05d3fbb5 (matches this binary)
    highs      runtime 1.16.0, compiled 1.16.0 (match), pin 1.16.0 (pinned), /opt/highs-1.16.0/lib/libhighs.so.1.16.0 [build-id 7b9ca7b14efe, verified]
  osi: /path/to/build/plugins/libgtopt_solver_osi.so
    build-id   18f2b2bbf9a2 (manifest: match)
    build tag  v1.2.0-12-gf0130c3ec2ee+ba9d05d3fbb5 (matches this binary)
    clp        runtime 1.17.10, compiled 1.17.10 (match), /usr/lib/x86_64-linux-gnu/libClp.so.1.14.10 [build-id 87fe0c060258]
    cbc        runtime not reported, compiled 2.10.12 (unchecked), /usr/lib/x86_64-linux-gnu/libCbc.so.3.10.12 [build-id d60be457ef8f]
  cplex: /path/to/build/plugins/libgtopt_solver_cplex.so
    build-id   6f9a68818dc8 (manifest: match)
    build tag  v1.2.0-12-gf0130c3ec2ee+ba9d05d3fbb5 (matches this binary)
    cplex      runtime not reported, compiled 22.1.1 (static), linked statically into the plugin

plugin check: error (compiled default)
```

A HiGHS 1.15 library picked up through `LD_LIBRARY_PATH` by a plugin
built against HiGHS 1.16 gives:

```text
Solver 'highs': loaded /opt/highs/lib/libhighs.so.1.15.0 but the plugin's RUNPATH points to /opt/highs-1.16.0/lib/libhighs.so.1.16.0 (LD_LIBRARY_PATH=/usr/local/lib). Refused (plugin check mode 'error'; use --plugin-check=warning or GTOPT_PLUGIN_CHECK=warning to load it anyway).
Solver 'highs': plugin was compiled against highs 1.16.0 but the loaded library /opt/highs/lib/libhighs.so.1.15.0 is 1.15.0: ...
```

In mode `error`, `gtopt --solvers` lists refused plugins under
`Refused plugins:` with the reason, also when no plugin loaded at all
(it then starts with `No LP solver available: every solver plugin found
was refused.`).  A run that names the refused solver (`--solver highs`,
`GTOPT_SOLVER=highs`) fails with `Solver 'highs' not available.` and the
refusal; a run with no solver named, where every plugin found was
refused, fails with `No solver available: solver plugins were found,
but every one was refused or failed to load:` and the refusals.  Both
exit with code 3.  `No solver plugins found.` and its install hints are
kept for a run that finds no plugin at all.  The run log shows the same
identity lines when a plugin loads.

### Solver library build (`gtopt --version`)

`gtopt --version` ends with one line per open-source solver naming the
build of its library:

```text
LP solver libraries:
  highs      HiGHS 1.16.1 (gtopt-community/HiGHS-dse gtopt-1.16.1-dse.9, githash 524937470, HiPO)
  clp        CLP 1.17.10
  cbc        CBC 2.10.12 (compiled; on CLP 1.17.10)
  (run `gtopt --solvers` for all solver libraries)
```

`--version` stays cheap and free of side effects: it opens only the
HiGHS and OSI (CLP/CBC) plugins, reads their identity entry points and
runs no validation probe, so no backend, solver environment or licence
check is created.  The commercial plugins (CPLEX, Gurobi, MindOpt,
cuOpt) and SCIP are never opened by `--version`.  `gtopt --solvers`
loads and probes every plugin, as before, and prints the description
above each solver's identity line; there a plugin without a description
shows e.g. `cplex 22.1.2 [build-id 1a2b3c4d5e6f]`.

The description comes from the optional plugin entry point
`gtopt_solver_library_detail` (a bounded, versioned POD like
`gtopt_solver_build_info`; see `include/gtopt/solver_build_info.hpp`).
It is informative only: no check reads it, and a plugin without it
loads as before (no `k_solver_abi_version` bump).  For HiGHS it is
built from the libhighs actually loaded:

- `githash`: `highsGithash()`, the `git describe --always` HiGHS baked
  into the library (gtopt's builds give the 9-character commit);
- the fork: `gtopt-community/HiGHS-dse <tag>` when that githash is the
  commit pinned in `tools/highs_pin.sh` (compiled into the plugin) or the
  exact fork tag, the same test as `tools/release/smoke_test.sh`; a
  library with the fork's DSE options at another commit reads
  `gtopt-community/HiGHS-dse, not the pinned <tag>`; upstream HiGHS
  names no fork;
- `HiPO` / `no HiPO`: whether HiGHS accepts `solver=hipo` (HiPO built in
  and `libhighs_extras` found next to libhighs).

In `--solvers`, plugins without the entry point (CPLEX, Gurobi, MindOpt,
SCIP, cuOpt today) show the version they report through
`gtopt_solver_build_info` (run time, else compiled) and the ELF build-id
of the loaded library.
The run log prints the description when a plugin loads.

### Solver validation probe

Every solver a plugin offers is probed once when the plugin loads (and by
`gtopt --solvers`): a forked child creates a backend and solves a 1x1 LP,
so a plugin that crashes (ABI mismatch, missing GPU, no licence) takes
down the child only and its solver is dropped with the reason.  The
parent waits at most 60 s for each child (one retry for a transient
failure); a child that has not answered by then is killed and its solver
is reported as `validation timed out`, so `--solvers` always finishes.
Set `GTOPT_SOLVER_PROBE_TIMEOUT` to another number of seconds (e.g. for
a slow GPU initialisation); an invalid value is ignored with a warning.
The bound applies only to this probe, never to a solve.

## Adding support for another solver

If you need a solver that is not listed, write a new plugin following the
existing ones.  `plugins/highs/` and `plugins/mindopt/` are the simplest
models; `plugins/cplex/` is the most complete one (basis, MIP starts,
tuning files).  A plugin is self-contained: no change to the gtopt core is
needed.

1. **Backend class** — `plugins/<name>/<name>_solver_backend.{hpp,cpp}`:
   derive from `gtopt::SolverBackend`
   ([include/gtopt/solver_backend.hpp](../include/gtopt/solver_backend.hpp))
   and implement its pure-virtual methods with the solver's C API: load
   the problem (columns, rows, bounds, coefficients), add/modify
   rows and columns, solve and resolve, and return status, objective,
   primal values, duals and reduced costs.  Declare honestly what the
   solver can do through the capability queries (`supports_mip()`,
   `get_basis()` / `set_basis()` — keep the default "unsupported" when the
   solver cannot provide a basis, as SCIP and cuOpt do).
2. **Plugin entry points** — `plugins/<name>/<name>_plugin.cpp`: the
   `extern "C"` functions the registry looks up with `dlsym`:
   `gtopt_plugin_abi_version()` (return `k_solver_abi_version`),
   `gtopt_plugin_name()`, `gtopt_solver_names()` (the names accepted by
   `--solver`), `gtopt_create_backend(name)` and
   `gtopt_solver_infinity(name)`.  Copy them from an existing plugin.
   Optional: `gtopt_solver_set_interrupt_flag(int* word)` receives the
   process-wide interrupt words of the signal manager (`word[0]` != 0 =
   stop requested, CPLEX `CPXsetterminate`-compatible; `word[1]` > 0 = a
   monolithic solve may be interrupted).  Read them through
   `plugin_interrupt_requested()` / `plugin_interrupt_armed()`
   (`solver_backend.hpp`) and make the solver return with its incumbent
   when set (a callback or event handler).  Plugins without it finish
   the running solve before a SIGTERM stop applies.  No ABI bump: the
   symbol is looked up with `dlsym` and may be absent.  Also optional:
   `gtopt_solver_library_detail(name, SolverLibraryDetail*, out_size)`,
   the library's own description of its build for `gtopt --version`
   (see [Solver library build](#solver-library-build-gtopt---version)).
3. **Build** — a `Find<Name>.cmake` module in `cmake_local/` that locates
   headers and libraries (search the usual system paths and the user's
   home, e.g. `/opt/<name>` and `~/opt/<name>`), a three-line
   `plugins/<name>/CMakeLists.txt` calling `gtopt_add_solver_plugin(...)`,
   and an `add_subdirectory(<name>)` block in `plugins/CMakeLists.txt`
   guarded by `find_package`.  The plugin must be optional: when the solver
   is not installed the build skips it with one status line.
4. **Tests** — run `gtopt --check-solvers=<name>` and the C++ test suite
   with `GTOPT_SOLVER=<name>`; the solver-agnostic tests then exercise the
   new backend.  Fix what fails, and note any limitation (no MIP, no basis,
   no warm start) in the table at the top of this page.
5. **Optional** — add the solver to the installer's detection in
   `install.sh` and to `BUILDING.md`.  New solvers are opt-in by default;
   the automatic priority order lives in `source/solver_registry.cpp`.

### MIP backends: the post-fix contract

After a MIP solve, gtopt runs a fixed-integer LP pass
(`SolverBackend::fix_mip_and_resolve_duals`) to publish the polished
dispatch and the committed-solution duals.  Every backend leaves the
same problem behind, so later results never depend on the plugin:

- After a successful pass the live problem is the **frozen-plan LP**.
  Integrality is relaxed, every integer column is pinned to its rounded
  incumbent value, and every SOS member to its incumbent value.
- Adding rows or columns, editing bounds, objective or coefficients,
  and `resolve()` all act on that LP.  The discrete plan stays fixed;
  only the continuous part is re-optimized.  A second pass returns `0`
  (nothing left to fix).
- The MIP comes back only through an explicit
  `SolverBackend::unfix_mip()` (`LinearInterface::unfix_mip()`).  It
  restores the pre-fix bounds of the pinned columns and their
  integrality, so the next `resolve()` re-optimizes the discrete
  decisions.  Edits made in between are kept, except bound edits on the
  pinned columns themselves.  `mip_fixed()` reports whether a pass is
  active.

The portable default implements this with bound pins and
`relax_all_integers`.  A backend that overrides the pass must keep the
contract.  CPLEX does: its pass uses `CPXPROB_FIXEDMILP`, a view in
which CPLEX refuses every modification (`CPXERR_NOT_ONE_PROBLEM`,
status 1023).  So before the first edit the backend turns the view into
the pinned LP, and `unfix_mip()` on an unedited view flips it straight
back to the MIP.  `test_fix_integers_duals.cpp` checks the contract on
every installed MIP plugin.

**Please share it.**  If you write a plugin for a new solver (or improve
an existing one), we would be very grateful if you contributed it back
with a pull request to
[gtopt-community/gtopt](https://github.com/gtopt-community/gtopt) — see
[CONTRIBUTING.md](../CONTRIBUTING.md).  Include the solver version you
tested with and any limitation you found, so this page stays accurate.

Plugins may be distributed under their own terms: the plugin interface
headers are Apache-2.0 (see [LICENSE-EXCEPTION.md](../LICENSE-EXCEPTION.md)).

## See also

- [Solver corpus](solver-corpus.md) — small cases that isolate solver
  failures, and the case x solver matrix (`gtopt_check_solvers --corpus`)
- [Usage Guide](usage.md) — `--solver`, `--solvers` and solver options
- [SDDP Method](methods/sddp.md) — why warm starts matter for apertures
- [Monolithic Method](methods/monolithic.md)
