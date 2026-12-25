# Small-case solver corpus

The solver corpus is a curated set of small LP and MIP problems. Each one
isolates a solver failure: a crash, a wrong objective, a wrong status or a
stall. The corpus keeps a failure reproducible until it is fixed, and
detects it if it comes back. It lives in
[`test/fixtures/solver_corpus/`](../test/fixtures/solver_corpus/), and
`gtopt_check_solvers --corpus` runs it.

## Running the matrix

```bash
# Every corpus case with every solver gtopt can load on this host
gtopt_check_solvers --corpus --solver all

# Only gtopt's default solver (what the solver_corpus ctest runs)
gtopt_check_solvers --corpus

# Two solvers and one case, with a JSON report
gtopt_check_solvers --corpus --solver highs --solver cplex \
  --case mip_uc_small --json-out ~/tmp/corpus.json

# Also solve the MPS cases with the solvers' own CLIs
export GTOPT_CASES_DIR=...           # eval "$(bash tools/get_cases.sh)"
gtopt_check_solvers --corpus --solver all --native \
  --native-cli highs=$HOME/opt/highs-1.16.1-dse.8-b2/bin/highs
```

Prefix runs with `ulimit -c unlimited` (CLAUDE.md), so a solver crash
leaves a core file.

Solver selection:

- `--solver` is repeatable. `all` means every available solver. `auto`
  means gtopt's default, the first available of
  cplex > highs > mindopt > cbc > clp.
- Without `--solver`, the tool uses `$GTOPT_TEST_SOLVERS` (a comma list,
  or `all`), else `$GTOPT_SOLVER`, else `auto`. These are the variables
  the C++ `solver_matrix` tests read.
- A named solver that gtopt cannot load is an error (exit 2). The one
  exception is cuOpt on a host without a GPU: its runs are skipped with a
  reason.

The output is a case x solver matrix, followed by one line for each run
that did not plainly pass:

```text
case                             cplex  highs  mindopt  cuopt            clp   cbc
-------------------------------  -----  -----  -------  ---------------  ----  ---
cuopt_barrier_interior_ieee_14b  ok     ok     ok       XFAIL wrong_obj  ok    ok
mip_uc_small                     ok     ok     ok       ok               skip  ok

XFAIL cuopt_barrier_interior_ieee_14b / cuopt 26.10.1 (gtopt): wrong_obj
      obj=201124.6022 ref=201124.3968 rel_err=1.02e-06 2.5s [cuopt-barrier-interior-point]
SKIP  mip_uc_small / clp 1.17.10 (gtopt): skip 0.0s -- LP-only solver
```

`--json-out PATH` writes the same results as JSON. Each result has the
case, solver, solver version, path, outcome, verdict, objective, reference,
relative error, wall time, stall flag, exit code and the work directory
with the logs. The work directory is deleted when every run passes. It is
kept on a failure, or with `--keep-work` or `--work-dir DIR`.

### Outcomes and verdicts

| outcome | meaning |
|---------|---------|
| `ok` | expected status; when optimal, the objective is within tolerance |
| `wrong_obj` | optimal, but the objective is outside the tolerance |
| `wrong_bound` | right objective, but the final MIP dual bound in the native log is above the reference optimum: an invalid bound (every corpus problem minimizes) |
| `slow_interrupt` | an `interrupt` case: the run took longer than `max_latency_seconds` to exit after the runner's SIGTERM (gtopt's graceful stop did not reach the solver) |
| `infeasible` / `unbounded` | that status, where the reference says otherwise |
| `not_optimal` | stopped without a proof (limit, unknown status) |
| `error` | error exit and no usable solution |
| `crash` | killed by a signal (SIGSEGV, SIGABRT, ...) |
| `stall` | killed by the opt-in `--kill-after` cap |
| `skip` | not run: solver unavailable, no GPU, LP-only solver on a MIP, MPS case on a gtopt without `--solve-mps`, native path without the solver's CLI, external case missing |

| verdict | meaning | fails the run |
|---------|---------|:---:|
| `PASS` | `ok` | no |
| `FAIL` | a bad outcome that no `known_failures` record predicts | yes |
| `XFAIL` | the outcome a `known_failures` record predicts | no |
| `XPASS` | `ok`, although a known failure is recorded: **the bug looks fixed** | yes (`--no-strict-xpass` turns it off) |
| `SKIP` | not run | no |

When a solver upgrade fixes a recorded bug, the run reports XPASS and
fails. Update the case's `known_failures` record: remove it, or narrow its
`versions` list.

### No timeouts

Solves are never timed out (owner rule). A run that takes longer than the
case's `stall_seconds` (default 60 s; `--stall-seconds` overrides it)
only gets the `+stall` flag in the matrix. A case whose known failure is a
hang (`"hang": true`) is skipped, unless `--kill-after S` is given. That
flag is an explicit administrative cap: the run is killed after S seconds
and its outcome is `stall`.

## Two solve paths

- **gtopt path** (`"kind": "gtopt"`, the default). The case is a gtopt
  planning JSON, run as
  `gtopt <case> --solver <s> --set output_directory=...`. The solver
  plugin is what is tested: option mapping, status handling, objective
  offset, the fallback chain. The objective is the sum of `obj_value`
  over the rows of `solution.csv`, in physical units. The solver version
  comes from `solver_status.json`.
- **gtopt path for MPS** (`"kind": "mps"`, the default for these cases).
  The MPS file is solved through the plugin with
  `gtopt --solve-mps <file> --solver <s>` (see below). A `.xz` file is
  decompressed into the work directory first. The objective and the
  status come from the `key: value` report gtopt prints. A gtopt binary
  without `--solve-mps` skips these runs with a reason.
- **native path** (`"kind": "mps"`, opt-in with `--native`, in addition to
  the gtopt path). The MPS file also goes to the solver's own CLI:
  `highs`, `cplex` (Interactive Optimizer) or `cuopt_cli`. The CLI is
  found on `PATH`, or given by `--native-cli SOLVER=PATH`. Comparing the
  two paths separates bugs inside the solver from bugs in our plugin. The
  invalid-bound check (`wrong_bound`) needs the dual bound of the native
  log, so it runs on this path only.

The objective of an MPS case is the MPS objective: with gtopt's
`scale_objective`, an MPS written by `gtopt --lp-file` has its objective
divided by 1000. The reference in `meta.json` must use the same units.

A `known_failures` record can name one path (`"path": "native"` or
`"gtopt"`); without `path` it applies to both. An example is the cuOpt
knapsack-cut bug: the gtopt plugin turns knapsack cuts off by default,
so only `cuopt_cli` with its defaults still shows it.

## gtopt --solve-mps

`gtopt --solve-mps FILE` reads an MPS file, loads it into the selected
solver plugin through the same `LinearInterface` path a gtopt run uses
(option mapping, integer columns, objective offset, the algorithm
fallback cycle), solves it once and exits:

```bash
gtopt --solve-mps tiny.mps --solver highs --threads 1
```

For the problem min x + 2y + 5 subject to x + y >= 2, 0 <= x <= 1.5,
y >= 0 (the unit test `test_mps_reader.cpp`), the report is:

```text
file: tiny.mps
problem: SOLVE LP rows=1 cols=2 nnz=2 integers=0
solver: highs/1.16.1
status: optimal
objective: 7.5
solve_seconds: <wall time of the solve>
```

- Files: `.mps`, `.mps.gz`, `.mps.zst` (any other name is read as plain
  text). `.xz` and `.bz2` are refused with a hint.
- Options: `--solver` (default: the priority default), `--algorithm`,
  `--threads`, `--mip-gap`, `--time-limit` (only when given; there is no
  default limit). Other solver options keep their defaults.
- Status: `optimal`, `infeasible`, `unbounded` or `not_optimal`; the
  objective is printed when optimal, and for a MIP stopped at a limit
  (`--time-limit`, `--mip-gap`) that holds a feasible incumbent (its value,
  with status `not_optimal`).
- Exit codes: 0 optimal, 1 not optimal, 2 unreadable or invalid file,
  unknown solver, bad option or a MIP given to an LP-only solver (`clp`),
  8 the solver raised an error.
- MPS dialect: free format, fields split on blanks (names without
  blanks; a fixed-format file whose names hold no blanks reads the same).
  Sections NAME, OBJSENSE (`MAX`/`MIN`, inline or on the next line),
  OBJNAME, ROWS, COLUMNS with the `'MARKER'` `'INTORG'`/`'INTEND'`
  integer markers, RHS, RANGES, BOUNDS (`UP`, `LO`, `FX`, `FR`, `MI`,
  `PL`, `BV`, `LI`, `UI`) and ENDATA. An RHS entry on the objective row
  is the negated objective constant. Free rows other than the objective
  are dropped. Columns, integer ones too, default to `[0, +inf)`; a
  negative `UP` on a column whose lower bound is still the default 0
  makes the lower bound `-inf`. Values of magnitude `1e30` or more are
  infinite. Quadratic, SOS, semi-continuous and indicator sections are
  refused.

## Layout of a case

```text
test/fixtures/solver_corpus/<id>/
  meta.json        # required, schema below
  README.md        # required: origin, symptom, reference, how to run
  case.json        # a small gtopt case ("problem": "case.json"), or
  problem.mps.zst  # a small MPS ("kind": "mps"), or nothing when the
                   # case is referenced (problem_ref / external)
```

Files in the repository must stay small: a few KB each, and under 256 KB
(a pytest checks this). Larger reproducers go to the case repository
(`GTOPT_CASES_DIR`, pinned in `tools/cases.lock`), under
`misc/solver_corpus/<id>/`. They are referenced through `external` and
skipped -- with the reason in the report, never a failure -- when
`GTOPT_CASES_DIR` is unset or its checkout has no `misc/solver_corpus/`
(the public case repository does not carry them). A checked-in gtopt case under
`cases/` is referenced through `problem_ref`, not copied.

### meta.json

```json
{
  "schema": 1,
  "id": "cuopt_barrier_interior_ieee_14b",
  "class": "LP",
  "kind": "gtopt",
  "problem_ref": "cases/ieee_14b/ieee_14b.json",
  "origin": "where the case comes from and how it was reduced",
  "symptom": "what goes wrong, with numbers",
  "issues": ["cuopt-barrier-interior-point"],
  "args": ["--set", "solver_options.algorithm=barrier"],
  "solver_env": {"cuopt": {"GTOPT_CUOPT_METHOD": "barrier"}},
  "reference": {
    "status": "optimal",
    "objective": 201124.39683564668,
    "rel_tol": 1e-9,
    "abs_tol": 1e-4,
    "source": "HiGHS 1.16.1 ..., CPLEX 22.1.1 ... (host, date)"
  },
  "stall_seconds": 60,
  "known_failures": [
    {"solver": "cuopt", "versions": ["26.10"], "outcome": "wrong_obj",
     "issue": "cuopt-barrier-interior-point", "note": "measured value, host, build"}
  ]
}
```

| key | required | meaning |
|-----|:---:|---------|
| `schema` | yes | `1` |
| `id` | yes | equal to the directory name |
| `class` | yes | `LP` or `MIP`. MIP cases skip LP-only solvers (`clp`) |
| `kind` | no | `gtopt` (default) or `mps` |
| `problem` | one of three | file in the case directory |
| `problem_ref` | one of three | path relative to the checkout root |
| `external` | one of three | `{"path": <relative to $GTOPT_CASES_DIR>, "sha256": ..., "bytes": ...}`. The sha256 is checked before the run |
| `origin`, `symptom`, `issues` | yes (by convention) | provenance, failure description, issue references (a public issue link or a short topic tag) |
| `reference.status` | no | `optimal` (default), `infeasible`, `unbounded` or `not_optimal` |
| `reference.objective` | when optimal | from CPLEX and HiGHS (both, when they agree) |
| `reference.rel_tol`, `abs_tol` | no | pass when \|obj - ref\| <= abs_tol + rel_tol \|ref\|. Defaults 1e-6 / 1e-6. MIP: at least the MIP gap |
| `reference.source` | by convention | the solvers, versions, host and date the reference comes from |
| `args` | no | extra gtopt arguments for every solver |
| `solver_args` | no | `{solver: [args]}`, extra gtopt arguments for one solver |
| `solver_env` | no | `{solver: {VAR: value}}`, environment for one solver |
| `native_args` | no | `{solver: [args]}` for the native CLI (`cplex`: interactive commands placed before `optimize`) |
| `unsupported` | no | solvers that cannot run this case (skipped) |
| `stall_seconds` | no | the stall-flag threshold of this case |
| `interrupt` | no | `{after_seconds, max_latency_seconds}` (gtopt cases only): send SIGTERM after `after_seconds` and require an exit within `max_latency_seconds`; the objective is not checked |
| `known_failures` | no | list of `{solver, outcome, versions?, path?, issue, note, hang?}`. `outcome` is one outcome or a list (any of them gives XFAIL): an invalid bound shows as `wrong_obj` or, when a heuristic finds the optimum first, only as `wrong_bound`. `versions` holds version prefixes (`"26.10"` matches 26.10.1); empty means every version |

## Adding a case

1. **Reduce first.** A failing national case is not a reproducer. Shrink
   it until it solves in seconds and still fails: fewer stages, blocks
   and scenarios, drop elements, delta-debug rows of the MPS.
2. Prefer a gtopt JSON case: it tests the whole gtopt path, not only the
   plugin. Use MPS (`gtopt --lp-file x.mps`, which writes `x.mps.zst`)
   when the problem cannot be written as a small case, or when the bug
   must also be shown with the solver's own CLI (`--native`).
3. Get the reference from CPLEX and from HiGHS 1.16.1. The published value
   is HiGHS's; record both in `reference.source`.
4. Run the case and check that it reproduces on the affected solver:
   `gtopt_check_solvers --corpus --case <id> --solver <s>`. Add the
   `known_failures` record, then check that the verdict is XFAIL.
5. Write `README.md` (origin, symptom, reference, known failures, how to
   run).
6. A large file goes to `misc/solver_corpus/<id>/` of the case repository, with
   its sha256 in `external`.
7. Comment on the issue with the case id.

Agents drop reproducers in `~/tmp/solver-corpus-inbox/<solver>/<name>/`,
with a `README.txt` (symptom, expected values from CPLEX and HiGHS,
command, solver version, host) and the minimization history. The corpus
maintainer verifies each reproducer and turns it into a case.

## CTest

`solver_corpus` (labels `solver_corpus;integration`, registered with
`GTOPT_BUILD_INTEGRATION_TESTS=ON`) runs every case with the default
solver through the build's own `gtopt`:

```bash
ulimit -c unlimited
ctest -L solver_corpus --output-on-failure
GTOPT_TEST_SOLVERS=all ctest -L solver_corpus   # the full matrix
```

`solver_corpus_matrix_fast` (labels `solver_corpus;solver_plugins;integration`)
runs the five tiny gtopt cases (`cuopt_barrier_interior_ieee_9b`,
`cuopt_barrier_interior_ieee_14b`, `mip_ieee_24b_tep`, `mip_uc_small`,
`mip_uc_daily_breaks`) with `--solver all`, `--stall-seconds 10` and
`--kill-after 60`: every available plugin through the real binary, in
seconds. The interrupt-latency case and the large MPS cases stay out of
it. Neither corpus test is `slow`: both belong to the fast gate.

cuOpt runs only on a GPU host. MPS cases run through
`--solve-mps` when `GTOPT_CASES_DIR` is set (the large ones live in
the case repository); the native path is never used under CTest.

## See also

- [Supported solvers](solvers.md)
- [gtopt_check_solvers](scripts-guide.md#gtopt_check_solvers)
