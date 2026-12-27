# Validation framework

gtopt checks a case twice before it builds any LP:

- `validate_planning()` — referential integrity, ranges, option
  consistency, model sanity (about 50 check families);
- `check_input_data()` — the checks that read the input tables, each
  table once: `check_bound_consistency()`, the effective per-(stage,
  block) bounds of every element (`sanity_options.bound_check`), and
  `check_input_values()`, the sign and size of the values
  ([value checks](planning-options.md#value-checks)).

`gtopt --check-options` runs both and stops before the LP: exit code 0
when the input is valid, 2 when it is not.  It loads no solver plugin and
writes no result.  Three things are left to the run: the element names in
user constraints (resolved when the LP is built), the case credential and
run policy, and the tables of a sealed case.

Both run on a small, reusable framework (`include/gtopt/validation/`)
that other projects building on gtopt's sources (gtopt-stability, …)
use for their own validators.  It has no dependency on `Planning`.

## Pieces

| Header | What |
|--------|------|
| `validation/diagnostic.hpp` | `Severity`, `DiagnosticMeta`, `Diagnostic`, `ValidationResult` |
| `validation/check_registry.hpp` | `CheckCost`, `CheckFamily<Ctx>`, `CheckRegistry<Ctx>` |
| `validation/check_runner.hpp` | `run_checks()`, `CheckRunOptions`, `CheckRunReport`, `ValidationExecutor` |
| `validation/report.hpp` | `log_validation_result()`, `validation_result_to_json()` |
| `validation/input_table.hpp` | Reads one input table for a check |
| `validation/input_schedules.hpp` | `Resolver` (a field per stage and block, or its lowest and highest value; each table read once), `Sched`, `StageInfo` |
| `validation/input_values.hpp` | `check_input_values()` |
| `json/json_validation.hpp` | daw_json_link contracts of the JSON report |

### Findings

A finding is a message plus optional structure: the check family that
produced it, a rule id, the element class, uid, name, field and value.
`ValidationResult` keeps the historical string API — `errors` and
`warnings` are `std::vector<std::string>` in production order, and every
existing check still does `result.errors.push_back(...)` — and stores
the structure in `error_meta` / `warning_meta`, aligned by index.  A
check that knows more uses `result.add_error(msg, {.element_class =
"Generator", .uid = "3", .field = "pmax"})`.  The runner stamps the
family name on every line that has none, so every finding carries at
least its family.  `diagnostics()` returns both lists as `Diagnostic`s
(warnings first, then errors: the log order).

### Families and the registry

A `CheckRegistry<Ctx>` is an ordered list of named families over a model
of type `Ctx`.  The registration order is the output order.  A family
has exactly one form:

- `run(result, const Ctx&)` — one read-only pass;
- `num_parts(ctx)` + `run_part(result, const Ctx&, part)` — the same
  pass split into independent parts (element ranges, categories,
  (scenario, stage) cells).  Running parts `0..n-1` in order into one
  result must be exactly the unsplit pass;
- `run_exclusive(result, Ctx&)` — a pass that may modify the model (the
  scenario-probability rescale).  It is a sequence point: every family
  before it has finished; every family after it sees the edit.

Each family has a cost class: `cheap` families always run, `costly`
ones only when the caller sets `CheckRunOptions::run_costly` (gtopt's
"cheap checks by default" rule).

### The runner

`run_checks(registry, ctx, opts, &report)`:

1. gives every family (every part) a private `ValidationResult`;
2. runs them on gtopt's `AdaptiveWorkPool` (`make_solver_work_pool`, the
   pool of the AC check and the SDDP passes; never an ad-hoc pool),
   created only for a parallel run;
3. merges the private results in registration, then part, order.

The merged result — order, text and family stamps — is therefore the
same for every thread count.  `threads = 1`, a single task, or a model
smaller than `min_parallel_size` takes the serial path: the families run
in order on the calling thread, exactly as the code ran before the
framework.  `report` gets the wall time of each family, the threads used
and the total.

`ValidationExecutor` exposes the same pool for an index-parallel loop
inside one validator; the bound check uses it for its per-(class,
element range) scans and for reading the input tables concurrently
(each table once, `std::call_once` per table).

**Thread-safety contract of a check:** read-only access to the model, no
shared mutable state (no `static` caches, no writes through `const_cast`),
every lazy cache either private to the check or built before
`run_checks`.  Debug-level log lines emitted inside a check may
interleave between families in a parallel run; the findings never do.

### Reporters

- `log_validation_result(result, "Validation")` writes the historical
  lines: `Validation: <message>` at WARN for each warning, then at ERROR
  for each error.
- `validation_result_to_json(result)` writes

  ```json
  {"ok": false, "num_errors": 1, "num_warnings": 0,
   "diagnostics": [{"severity": "error", "family": "ranges", "rule": "",
                    "element_class": "", "uid": "", "name": "",
                    "field": "", "value": "", "message": "..."}]}
  ```

  through daw_json_link (`json/json_validation.hpp`; never hand-rolled).

### Fuzzing

`fuzz/fuzz_validate_planning.cpp` parses arbitrary bytes as a planning
JSON and runs `validate_planning` on it serially and with 4 threads,
aborting when the two results differ.

## The option

`sanity_options.validation_threads` (default `0`):

| Value | Effect |
|-------|--------|
| `0` | the work pool's physical-core target |
| `1` | serial — the historical path, always reachable |
| `N` | at most `N` workers |

```json
{ "options": { "sanity_options": { "validation_threads": 1 } } }
```

`validate_planning` stays serial below `kValidateMinParallelSize`
(20 000 elements + blocks + scenario-stages): its families take about
2 ms on a CEN 2-year case, less than the pool start-up.  The bound check
goes parallel from `kDefaultMinParallelSize` (2 000): it reads the input
tables, which is where the validation time of a real case goes.

To measure it, use `tools/bench_validators.py` on an optimised build
(RelWithDebInfo / Release, never CIFast).  It runs `gtopt` once per
thread count and repetition, stops it right after the bound check (no LP
is built), and prints the median `validate_planning` and bound-check
times:

```bash
python tools/bench_validators.py --gtopt build/standalone/gtopt \
  --threads 1,8,0 --reps 5 --synthetic 20000 --synthetic 100000 \
  "$GTOPT_CASES_DIR"/chile/medium_long_term/plp_2y/case/gtopt_case_2y.json
```

## How to add a check family to `validate_planning`

1. Write `void check_<name>(ValidationResult& result, const Planning&
   planning)` in `source/validate_planning*.cpp`.  Read only; push
   findings into `result` (`add_error` / `add_warning` with metadata
   when you have it).
2. Register it in `planning_check_registry()`
   (`source/validate_planning.cpp`) at the position where its findings
   should appear:

   ```cpp
   reg.add("my_check",
           [](ValidationResult& r, const Planning& p) { check_my_check(r, p); });
   ```

   For a large loop, register the partitioned form instead
   (`num_parts` / `run_part`, see `referential_integrity`); for a check
   that must edit the planning, `run_exclusive`.  Mark an expensive
   check `CheckCost::costly`.
3. Test it, and add an injected defect of the new family to
   `vpp_synthetic` in `test/source/test_validate_planning_parallel.cpp`
   so the serial == parallel invariant covers it.

## How to write a new validator (another project)

```cpp
#include <gtopt/validation/check_registry.hpp>
#include <gtopt/validation/check_runner.hpp>
#include <gtopt/validation/report.hpp>

struct MyCase { /* the model */ };

const gtopt::CheckRegistry<MyCase>& my_registry()
{
  static const auto reg = []
  {
    gtopt::CheckRegistry<MyCase> r;
    r.add("buses", [](gtopt::ValidationResult& out, const MyCase& c) { /* … */ });
    r.add("dynamics", [](gtopt::ValidationResult& out, const MyCase& c) { /* … */ },
          gtopt::CheckCost::costly);
    return r;
  }();
  return reg;
}

gtopt::ValidationResult validate(MyCase& c, int threads)
{
  auto result = gtopt::run_checks(my_registry(), c,
                                  {.threads = threads, .work_size = /* size */ 0});
  gtopt::log_validation_result(result, "MyCase");
  return result;
}
```

## Python side

The Python check tools share the same model in `gtopt_shared.checks`
(`scripts/gtopt_shared/checks/`): `Severity`, `Finding`, `CheckSpec` /
`CheckRegistry` (ordered, cost class, keyword arguments by need), the
ANSI / Rich terminal report helpers and the JSON summary writer.
`gtopt_check_json` and `gtopt_check_output` use it; new tools
(`gtopt_stability_check_input`, …) import it instead of copying it.
