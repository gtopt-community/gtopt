# tools/

This directory contains **agent and developer tools** that are NOT installed
as part of the `gtopt` user-facing distribution.

These scripts must **not** be added to `scripts/pyproject.toml` (as
`py-modules` or `packages.find.include`) and must **not** be added to any
`cmake install` target.

## Tools

### `setup_sandbox.sh`

Bootstrap a fresh Ubuntu 24.04 sandbox for building gtopt.  Installs all
required build dependencies in the same order as `.github/workflows/ubuntu.yml`:

1. ccache + base APT packages (COIN-OR, Boost, spdlog, LAPACK)
2. Arrow/Parquet — tries the Apache Arrow APT repository first; falls back to
   conda-forge if `packages.apache.org` is unreachable
3. Clang 21 from the LLVM APT repository (with retry logic)
4. Python scripts dev dependencies (pre-installed before cmake configure)
5. (Optional) cmake configure + build + test

**Quick start (from repo root):**

```bash
# Install all dependencies only (no build)
bash tools/setup_sandbox.sh

# Install deps + configure + build + test
bash tools/setup_sandbox.sh --build

# Skip Clang 21 install (use GCC 14 instead)
bash tools/setup_sandbox.sh --no-clang --build

# Release build
bash tools/setup_sandbox.sh --build --build-type Release

# Help
bash tools/setup_sandbox.sh --help
```

**Options:**

| Option | Description |
|--------|-------------|
| `--no-clang` | Skip Clang 21; use GCC 14 instead |
| `--no-python` | Skip Python scripts pre-install |
| `--configure` | Run cmake configure after deps |
| `--build` | Run cmake --build + ctest (implies `--configure`) |
| `--build-type T` | CMake build type: `Debug` (default) / `Release` / `RelWithDebInfo` |
| `--help` | Show usage and exit |

---

### `clang-tidy`

Transparent wrapper that forwards every invocation to `run-clang-tidy`
(the parallel driver), injecting `-j $(nproc)` when the caller did not
specify a jobs flag.  Shadows the system `clang-tidy` when placed first
on `PATH`, so developers and LLM agents who type `clang-tidy <file>`
out of habit automatically get the same parallel execution that CI and
the pre-commit hook use.

**Quick start (from repo root):**

```bash
# One-off symlink (auto-updates on git pull):
ln -s "$(pwd)/tools/clang-tidy" ~/.local/bin/clang-tidy

# Or prepend tools/ to PATH:
export PATH="$(pwd)/tools:$PATH"

# Verify the wrapper wins over /usr/bin/clang-tidy:
command -v clang-tidy     # must print the wrapper path
```

**Behaviour:**

| Caller invocation | Forwarded invocation |
|---|---|
| `clang-tidy foo.cpp` | `run-clang-tidy -j $(nproc) foo.cpp` |
| `clang-tidy -j 4 foo.cpp` | `run-clang-tidy -j 4 foo.cpp` (preserved) |
| `clang-tidy --jobs=8 foo.cpp` | `run-clang-tidy --jobs=8 foo.cpp` (preserved) |

**Bypass:** call the real binary by absolute path, e.g. `/usr/bin/clang-tidy`.

---

### `get_gtopt_binary.py`

Standalone helper for developer and CI sessions that need the compiled `gtopt`
binary without waiting for a full 5–10 minute build from source.

**Quick start (from repo root):**

```bash
# Print the path to a working gtopt binary (downloads CI artifact if needed)
export GTOPT_BIN=$(python tools/get_gtopt_binary.py)

# Also build from source as a last resort
python tools/get_gtopt_binary.py --build --verbose

# Force a fresh download even if a binary is already present
python tools/get_gtopt_binary.py --force-download
```

**Strategy (in order):**

1. `GTOPT_BIN` environment variable.
2. `gtopt` on `PATH`.
3. Standard build directories (`build/standalone/gtopt`, etc.).
4. `~/.cache/gtopt/ci-bin/gtopt` – previously downloaded CI artifact
   (per-user, `$XDG_CACHE_HOME` honoured; never a shared `/tmp` path).
5. Download the `gtopt-binary-debug` CI artifact via `gh` CLI or
   `GITHUB_TOKEN`.  Only the artifact of the latest successful `ubuntu.yml`
   **push** run on `master` of this repository is used (never a pull
   request or fork build), and the downloaded archive must match the
   SHA-256 digest the GitHub API reports for it.
6. Build from source with `cmake` (requires build dependencies).

See the full module docstring for detailed usage and CI artifact download
step-by-step instructions.

---

### `affected_tests.py`

Selects the tests (and lint targets) affected by a change, so agents and
developers run an incremental pass instead of the full suite.  Pure
stdlib, no compiler needed (~1 s).

```bash
python tools/affected_tests.py                    # vs origin/master...HEAD
python tools/affected_tests.py --worktree -v      # + uncommitted; why each pick
python tools/affected_tests.py --files source/battery_lp.cpp
python tools/affected_tests.py --format json      # or shell / github / markdown
python tools/affected_tests.py --run -B build -n auto     # build + run subset
python tools/affected_tests.py --run --lint -B build      # + scoped lints
python tools/affected_tests.py --run --dry-run -B build   # print commands only
```

`--run` rebuilds `gtoptTests` (all targets when integration tests are
selected), raises `RLIMIT_CORE` (`ulimit -c unlimited`), lists the doctest
cases of the selected files with `gtoptTests --list-test-cases -sf=...`,
adds the selected integration entries and runs them all by exact name
through `ctest --tests-from-file` (parallel, ctest timeouts kept).  Test
cases CTest cannot address (doctest names containing `;`, which
`doctest_discover_tests` truncates at the `;` into a filter that matches
nothing, so plain `ctest` reports them passed without running them) are
run directly with `gtoptTests --test-case=...`.  Python
runs through pytest.  Exit status is non-zero when anything failed.
`--suites cpp,python,guiservice,tools` restricts what runs;
`--ctest-arg=...` forwards extra ctest options.

**Mapping rules** (each pick carries its reason; `-v` prints them):

| changed path | selected |
|---|---|
| `test/source/**/test_*.cpp` | that file |
| `include/**.hpp`, `test/source/*.hpp` | test files that include it transitively (`#include` graph of `include/` + `test/source/`), plus `test_<stem>*` name matches; a header no test includes follows the `source/` files that use it |
| `source/**.cpp` | tests of the same-stem header (`battery_lp.cpp` -> `battery_lp.hpp`) or the longest prefix header (`sddp_method_iteration.cpp` -> `sddp_method.hpp`), plus `test_<stem>*` / `test_<stem minus _lp>*` |
| `include/`, `source/` (any) | all C++ integration tests (e2e smoke) |
| `cases/<dir>/**` | the CTest entries registered for `<dir>` in `integration_test/CMakeLists.txt`, plus tests that reference the case (`"<dir>"` / `/<dir>/` in a file mentioning `cases`) |
| `scripts/<pkg>/tests/test_*.py` | that file |
| `scripts/<pkg>/**` | **direct**: `scripts/<pkg>/tests`; **dependents**: tests of every package importing `<pkg>` (static, transitive over library imports; test-only imports are leaves); `guiservice/tests` and `tools/test_*.py` when they import it; `scripts/tests/test_cli_help.py` when the file is a `[project.scripts]` entry point |
| `scripts/cases/<dir>`, `tools/test_data/<x>` | tests referencing `<dir>` / `<x>` |
| `guiservice/**` | `guiservice/tests` (only the changed test file when that is all that changed) |
| `tools/<x>.py` | `tools/test_<x>.py` and tools tests importing `<x>` |
| docs, `*.md`, `webservice/`, `guiservice-plus/`, other `.github/` | nothing (listed as "no tests needed") |

**Escalation to the full suite** (always printed, with the reason):

- C++ unit + integration: `CMakeLists.txt`, `all/`, `cmake/`,
  `cmake_local/`, `test/CMakeLists.txt`, `test/source/main.cpp`,
  `plugins/` (solver backends), unknown files under `test/`, a `source/`
  file no test maps to, and every *core* header: the hubs
  `linear_interface`, `linear_problem`, `planning_lp`, `system_lp`,
  `simulation_lp`, `system_context`, `basic_types`, `json_planning`,
  `json_system`, `json_options`, `gtopt_json_io`, `solver_backend`,
  `solver_registry`, `lp_matrix`, `flat_linear_problem`, plus any header
  included by more than `--core-threshold` (50 %) of the test files
  (today ~25 headers: `enum_option`, `uid`, `phase`, `block`, `utils`,
  ...).  The include walk does not descend into hubs, so a test that only
  sees `battery.hpp` through `system_lp.hpp` is not selected for it.
- C++ integration only: `integration_test/`, `standalone/`,
  `tools/validate_solution.py`, `tools/validate_sddp_output.py`,
  `tools/gtopt_compare_csv.py`, `tools/check_case_conditioning.py`.
- Python: `scripts/pyproject.toml`, `scripts/conftest.py`,
  `scripts/requirements*.txt`, `scripts/CMakeLists.txt`,
  `scripts/cmake/`, root `pyproject.toml`, `.pylintrc`; the dependents
  run as the full suite when the selection touches >= 75 %
  (`--py-full-threshold`) of the test dirs.
- Everything: `.github/workflows/{ubuntu,scripts,guiservice,tsan}.yml`,
  `.github/actions/`.

**pytest-testmon for the dependents.**  Package-level reverse
dependencies are coarse (the scripts import graph is dense: a
`gtopt_shared` change reaches 24 of 40 test dirs).  When
`pytest-testmon` is installed and `scripts/.testmondata` exists,
`--run` (`--py-engine auto`, the default) runs the *dependents* with
`--testmon --testmon-forceselect`, which keeps only the tests whose
recorded coverage touches a changed code block; the *direct* targets
always run in full (with `--testmon` to refresh the database).  Without a
database it falls back to the static selection.  Build one with
`cd scripts && pytest -n auto --testmon` (records only; ~1.5x a plain
run, ~4 MB).  testmon tracks Python only — data files (`scripts/cases`,
templates, JSON) are covered by the static rules above.

Measured on `scripts/` (one 40-core host, `-n 8`): plain full run 36 s, full run
recording the database 57 s; after editing one function in
`gtopt_check_lp` testmon selects 62 tests (static: 16 dirs / 5646
tests), after editing `gtopt_shared.compressed_open` 205 tests (static:
24 dirs / 6019).  Works with pytest-xdist and pytest-cov (the database
stays correct); `-m` silently disables testmon's selection unless
`--testmon-forceselect` is given.

**CI.**  `.github/actions/affected-tests` runs the selector against the
PR base (`pull_request.base.sha`) or the previous push
(`github.event.before`) with `--two-dot` (shallow clones) and exposes the
selection as step outputs plus a job-summary table with the reasons.  It
falls back to the full selection on `workflow_dispatch` (input
`full_run`, default on), on schedules, on the first push of a branch, or
when the base commit cannot be fetched (force-push).  Workflows using it:
`ubuntu.yml` (doctest + integration subset through
`ctest --tests-from-file`; full when coverage is enabled), `scripts.yml` (direct
targets with coverage, dependents through testmon with the database
cached via `actions/cache` keyed on the commit, scoped pylint / mypy,
integration job limited to the selected converters) and `guiservice.yml`
(skipped when nothing reaches guiservice).  In affected runs the Python
coverage gate is enforced per package for the packages whose own test
dir ran (`--filter-coverage` + `tools/check_coverage_per_package.py
--total-min 0`), never on the total.

**Limits.**  The C++ mapping is static: a behaviour change in a `.cpp`
reached only through a hub (e.g. an element `_lp.cpp` exercised by a
planning test that includes only `planning_lp.hpp`) is caught by the
e2e smoke and the full runs, not by the unit subset.  Python
tests that run the `gtopt` binary are not selected by C++ changes.

---

### `update_python_locks.sh`

Regenerates the hash-pinned Python lock files from the loosely specified
dependency lists:

| Lock | Source |
|------|--------|
| `scripts/requirements-lock.txt` | `scripts/pyproject.toml` (runtime + `dev` extra) |
| `guiservice/requirements-lock.txt` | `guiservice/requirements.txt` |

```bash
tools/update_python_locks.sh            # refresh after a pyproject change
tools/update_python_locks.sh --upgrade  # move every pin to the newest version
tools/update_python_locks.sh --check    # exit 1 when a lock is stale
```

CI installs from the locks with `--require-hashes` (then the package
itself with `--no-deps`), and a light `pip-audit` job scans both locks
for known vulnerabilities.  The nightly run repeats the scan, audits its
venv (newest allowed versions) and checks lock freshness.  Both feed the
JSON reports to `pip_audit_gate.py`, which fails only on advisories with
a fixed release (run `--upgrade` above) and lists the ones without a
fix as warnings (and in the GitHub job summary); a missing or broken
report fails too.
`gtopt_shared/tests/test_requirements_sync.py` fails when a lock no
longer satisfies the `pyproject.toml` / `requirements.txt` specifiers.
Needs `uv` and network access to PyPI.

---

### `run_cppcheck.sh`

Optional [cppcheck](https://cppcheck.sourceforge.io/) pass, a second
static analyser next to clang-tidy (not a per-commit requirement; the
nightly runs it advisory, stage 5a).  It reuses the configure-only
compile DB of `run_tidy.sh` (`./build-tidy`, or `-p DIR`), hands cppcheck
a filtered copy (selected TUs, project `-I` paths only: the CPM
third-party `-isystem` paths are dropped, so their headers are neither
parsed nor reported), and runs
`--enable=warning,performance,portability --std=c++26 --inline-suppr
--suppressions-list=tools/cppcheck.supp`.  `style`, `information` and
`unusedFunction` are off on purpose (reasons in the script header).
Results are cached per checkout in `--cppcheck-build-dir`
(`${TMPDIR}/cppcheck-$USER/<hash>`).

```bash
tools/run_cppcheck.sh                      # *.cpp changed vs HEAD
tools/run_cppcheck.sh --base origin/master # changed on the branch
tools/run_cppcheck.sh --all -j 16          # every library TU
tools/run_cppcheck.sh --all --tests        # + test/source/*.cpp
tools/run_cppcheck.sh --all --fail-on none --report findings.txt
```

Exit status 1 only for findings of a `--fail-on` severity (default
`error,warning`; `performance` / `portability` are advisory), 2 on a
setup error.  A per-id count is printed.  Silence a false positive with
`// cppcheck-suppress <id>` on the line before, or an entry in
`tools/cppcheck.supp` with a one-line reason; never a blanket id.

---

### `nightly_full.sh`

Nightly FULL run of `origin/master` on a local box, the
backstop for the incremental CI: fetches `origin/master` into a dedicated
worktree (`$TMPDIR/gtopt-nightly-src`), builds
incrementally in `$TMPDIR/gtopt-nightly-build`, runs the
full ctest (unit + integration), the full Python suite (unit with the
coverage gate, integration, guiservice, tools) in its own venv, and the
full lints (clang-format, clang-tidy via `run_tidy.sh`, ruff, pylint,
mypy).  Everything runs under `nice -n 19`, `ulimit -c unlimited`,
`TMPDIR` on local disk, at most 16 jobs, and a `flock` keeps
two runs from overlapping.  The report (commit, per-stage pass/fail and
duration, ctest / pytest summaries, failing tests) goes to
`~/tmp/nightly/YYYY-MM-DD.md`; the last 14 reports and log
dirs are kept.  Stage 5e runs the dependency security monitor
(`dep_monitor.py` below; report in `~/tmp/nightly/YYYY-MM-DD/`).

Every night (`--skip-tsan` skips it) it also builds the
ThreadSanitizer variant in `$TMPDIR/gtopt-nightly-build-tsan`
(clang, RelWithDebInfo `-O1 -g`, `-DUSE_SANITIZER=Thread
-DGTOPT_USE_JEMALLOC=OFF`, integration tests on) and runs the full C++
ctest with `GTOPT_SOLVER=highs` and `TSAN_OPTIONS` as in CLAUDE.md
(`suppressions=tools/tsan.supp`, `log_path=logs/<day>/tsan/tsan`).  The
report gets a "ThreadSanitizer (clang)" section with the ctest summary,
the failing tests and the unsuppressed reports.  This replaces the
GitHub TSan workflow's push/nightly triggers (`tsan.yml` is now
`workflow_dispatch` only).  It is also the nightly's clang build: the
plain clang build + ctest (stage 3b) is off unless `--clang` is passed.

Before it (`--skip-noarrow` skips it) comes a build without Arrow
(`-DGTOPT_USE_ARROW=OFF`, `$TMPDIR/gtopt-nightly-build-noarrow`) and its
ctest minus the `slow` label: public CI only runs a smoke test of that
configuration.

After it (`--skip-asan` skips it) comes an AddressSanitizer +
UndefinedBehaviorSanitizer build in
`$TMPDIR/gtopt-nightly-build-asan` (same clang,
`-DUSE_SANITIZER='Address;Undefined'`, `GTOPT_HARDENING` on as by default,
jemalloc off) with the full C++ ctest (`detect_leaks=0`, UBSan halts on
the first report); the report gets an "AddressSanitizer +
UndefinedBehaviorSanitizer (clang)" section.

After the lints (`--skip-cppcheck` skips it) an advisory cppcheck pass
(`run_cppcheck.sh --all --fail-on none` on the clang-tidy DB) logs to
`cppcheck.log`, writes `cppcheck-findings.txt`, and adds a "cppcheck
(advisory)" section with the per-id counts; findings never fail the
night, only a cppcheck setup error does.

After the C++ coverage (lcov) stage it profiles a few small full solves
(`profiling/` sub-project, RelWithDebInfo g++ build, callgrind +
`/usr/bin/time`; LP, expansion, battery, UC/MIP and SDDP cases; cases
via `GTOPT_NIGHTLY_PROF_CASES`) and cross-checks the two with
`tools/nightly_crosscheck.py`: hot lines with no test coverage, lines
used by the profiled runs but never tested, lines tested but unused by
the runs, and the hottest functions with their coverage.  The report
also shows wall time, peak RSS and callgrind Ir per case and the C++ /
Python coverage totals, each with its change vs the previous night
(regressions > 10 % and coverage drops are flagged); CSV/JSON land in
`logs/<day>/{profiling,crosscheck}/`.  Callgrind needs `valgrind`
(`sudo apt install valgrind`); without it only timing/RSS are reported.

```bash
tools/nightly_full.sh                 # full run
tools/nightly_full.sh --skip-lint     # tests only
tools/nightly_full.sh --skip-profiling --skip-crosscheck
tools/nightly_full.sh --clang         # also the plain clang build + ctest
# The report ends with "Builds kept": every build dir persists, with the
# commands to re-run tests / coverage / profiling without recompiling.
# crontab (02:00 daily) -- not installed automatically:
# 0 2 * * * $TMPDIR/gtopt-nightly-src/tools/nightly_full.sh >> ~/tmp/nightly/cron.log 2>&1
```

Exit status 1 only for findings of a `--fail-on` severity (default
`error,warning`; `performance` / `portability` are advisory), 2 on a
setup error.  A per-id count is printed.  Silence a false positive with
`// cppcheck-suppress <id>` on the line before, or an entry in
`tools/cppcheck.supp` with a one-line reason; never a blanket id.

The report header shows the date of the previous report (in bold with the
number of missing nights when there is a gap), and a "Leftover broken
worktrees" section lists the `gtopt-nightly-src.broken-*` directories a
past run moved aside, with their sizes; nothing deletes them.

### `check_nightly.py`

Warns when the nightly did not finish; independent of it, so run it from
cron on another host that sees the report directory.  It warns (exit 1)
when the report of the last night is missing and its run wrote nothing
for 6 hours (`--stale-hours`), or when `cron.log` ends in a fatal error.
`--issue N --repo owner/name` also posts the warning as an issue comment.

```bash
python3 tools/check_nightly.py          # check now
# crontab, once a day -- not installed automatically:
# 0 14 * * * python3 <checkout>/tools/check_nightly.py --issue <N> --repo <owner/name> >> ~/tmp/nightly-check.log 2>&1
```

---

### `dep_monitor.py`

Dependency security monitor for what GitHub Dependabot does not cover.
Dependabot runs on the public repo only (pip, npm, github-actions;
`.github/dependabot.yml` stays out of the public port), and the dev
repo has no Actions, so this runs in the nightly (stage 5e).

1. **Inventory**: CPM pins (static CMake parsing: `daw_json_link`,
   `header_libraries`, `utf_range`, spdlog, doctest, strong_type,
   cmake-scripts, m.css), Python lock pins (`requirements*.txt`) and the
   versions installed in the running interpreter, every
   `package-lock.json` entry, dpkg / conda C++ libraries (Arrow/Parquet,
   Boost, zstd, lz4, snappy, zlib, libsodium, jemalloc, CBC/CLP, LAPACK,
   mdbtools, graphviz), HiGHS / SCIP from their version headers
   (`~/opt/highs-<pin>`, `~/.local/opt/scip`).
2. **Vulnerabilities** from OSV.dev (`/v1/querybatch`): PyPI, npm and the
   distro (`Ubuntu:<rel>[:LTS]` / `Debian:<rel>`, source package +
   version) directly; GitHub-hosted C++ libraries by pinned commit or
   `GIT` tag; plus the GitHub repository security advisories
   (`gh api repos/<o>/<r>/security-advisories`).  Only package names,
   versions and public upstream commit ids leave the box.  Upstream-tag
   matches of a distro/conda build are informational (`upstream` scope:
   the package may carry a backported fix).
3. **Outdated**: latest upstream release (`gh api`, pre-releases
   skipped), PyPI / npm latest for direct dependencies.
4. **Unaudited pins**: `tools/dep_audit.lock` via
   `tools/check_dep_audit.py` (compatible built-in reader when that
   module is absent; a missing lock is a warning).

Report: `$GTOPT_NIGHTLY_REPORTS/<day>/dep_monitor.{md,json}`
(default `~/tmp/nightly/<day>/`), excerpted in the nightly report.
Exit 1 only on a known vulnerability **with a fixed version** or an
unaudited pin; network / gh errors are warnings (bounded timeouts).

```bash
python tools/dep_monitor.py                # report only
python tools/dep_monitor.py --offline      # inventory + audit lock, no network
python tools/dep_monitor.py --issues       # + sync the development-tracker issues
python tools/dep_monitor.py --propose      # + bump/test branches (weekly)
```

- `--propose`: for each vulnerable or outdated **CPM or pip** dependency
  (pip: direct ones, or any vulnerable one) a local branch
  `deps/<name>-<version>` in a scratch worktree from `origin/master`:
  CPM pin bumped to the latest release (commit-pinned, tag in the
  comment), pip lock refreshed with `uv pip compile --upgrade-package`
  (security floor raised in `pyproject.toml` when vulnerable).  The
  affected tests run (`affected_tests.py --run`; CPM in a fresh CIFast
  build, pip in a fresh venv from the lock); green sets
  `ready/deps-<name>-<version>`, red keeps the branch and puts the log
  tail in the report.  Dependencies in `tools/dep_audit.lock` (e.g.
  daw_json_link) stop at **needs audit**: run the named auditor agent
  and update the lock before setting `ready/`.  Never pushes, forces or
  stashes; existing branches are not redone.  System / conda libraries
  and solvers only get the recommended command (`apt-get` / `conda` /
  rebuild into `~/opt`); nothing runs with sudo.
- `--issues`: one issue per vulnerable dependency on the origin repo
  (the development repository; the public `gtopt-community/gtopt` is refused), labels
  `security` + `dependencies`, deduplicated by advisory id / alias,
  commented + edited when its advisory set changes, reopened on
  regression, closed when fixed; plus the tracking issue "Dependency
  security status" with the report summary.
- Nightly: every night with `--issues`; `--propose` on Sundays
  (`GTOPT_NIGHTLY_DEPS_PROPOSE_DAY`, `--propose-deps` forces it,
  `--skip-deps` skips the stage).

---

### `make_interface_screenshots.py`

Regenerates the six screenshots of [`docs/interfaces.md`](../docs/interfaces.md)
(`docs/images/screenshots/`): the `run_gtopt` dashboard and convergence
view (an SDDP demo case built by `figures/make_sddp_demo_case.py`, replayed
through the dashboard and recorded with Rich), the web service page and
three GUI views of `cases/ieee_9b` (Playwright on local `127.0.0.1`
services).  Open-source solver only (`--solver highs|clp|cbc`).

```bash
python tools/make_interface_screenshots.py --gtopt build/standalone/gtopt
python tools/make_interface_screenshots.py tui     # one part: tui | webservice | gui
```

Needs `playwright` (Python package; the system Chrome is used), the
scripts and GUI requirements, and a built `webservice/`
(`npm ci && npm run build`).  See the last section of `docs/interfaces.md`.

### `run_emissions_lt.py`

Long-term emissions runs of a PLP case: converts the case
twice with `plp2gtopt` (cost mode and `--only-emissions`, both with
`--plexos-overlay-mode emissions` so the PLP costs stay as they are and
the fossil units get heat rates, fuels and emission factors from a
PLEXOS conversion), writes annual-cap variants of the cost case, solves
with gtopt, post-processes (`gtopt_check_output`, `gtopt_marginal_units`
sensitivity / walk_up, `gtopt_emission_dual`) and summarises.

```bash
eval "$(bash tools/get_cases.sh)"
C=$GTOPT_CASES_DIR/<PLP case>               # a PLP case of the case data
OV=<PLEXOS daily case>.json                  # plexos2gtopt output (overlay)
O=<out dir>                                  # outside the repository
T=tools/run_emissions_lt.py
export GTOPT_BIN=<build>/standalone/gtopt
$T convert --source $C/source --out $O --plexos-overlay $OV \
    -- -y 16,17,19,48 -a all --method sddp
$T solve --out $O --case cost --solver cplex
$T solve --out $O --case emis --solver cplex
$T caps  --out $O --levels 0.9,0.75          # from the solved cost run
$T solve --out $O --case cost_cap90 --solver cplex
$T solve --out $O --case cost_cap75 --solver cplex
$T post  --out $O
$T summary --out $O                          # summary.json + summary.md
```

`solve` runs gtopt under `ulimit -c unlimited` and `/usr/bin/time -v`
into `<out>/runs/<name>`; extra `--set` options and gtopt arguments
(after `--`) pass through; `stop --out $O --name <run>` asks a running
SDDP solve to stop after its current iteration (it still writes the
outputs).  The cap variants put a soft annual
`cap_window` (default `cap_cost` 2000 USD/tCO2e) on the CO2-eq zone at
the given fractions of the cost run's yearly emissions; the carbon price
is `-cap_dual`.  The cap binds per hydrology, so a fraction of the
*expected* emissions that a dry hydrology cannot meet prices at
`cap_cost` there.  Emission totals weight each source by its zone weight
(GWP-100); `caps` / `summary --ghg-weights gwp100` re-account
a run converted with unit weights (exact for cost-mode runs), and
`summary --runs a,b` restricts the runs.  Units are catalog symbols
(tCO2e, USD/tCO2e, tCO2e/MWh).  The summary has emissions per
year, the cap price per
window, generation by fuel family, the marginal-emission-factor
distribution, the carbon value of reservoirs and batteries, and the
SDDP bounds, wall time and memory of every run.  The outputs are CEN
study-scale data: keep them private.

Social prices ([Social costs](../docs/emissions.md#social-costs)):
`social` writes `cost_carbon` (the `global_ghg` zone priced per stage at
the Chilean social price of carbon, `--schedule psc-cl`, or `constant`
with `--carbon-price`), `cost_carbon_local` (plus the green-tax MP / NOx
/ SO2 price per commune) and `emis_social` (the emissions case with
both) from the converted cases; `--start-year` is the calendar year of
the first stage.  The commune map comes from `build_commune_map.py`:

```bash
tools/build_commune_map.py --planning $O/cost/cost.json --out $O/communes.csv
$T social --out $O --start-year 2025 --commune-map $O/communes.csv
$T solve --out $O --case cost_carbon_local --solver cplex
```

When `cost_carbon_local` exists, `summary` values every run ex post at
its prices (`--social-reference`): GHG tonnes and discounted carbon
cost, local-pollutant tonnes and cost, the top communes and units.
GHG totals count only the `global_ghg` sources (the local and per-gas
zones are left out).

### `build_commune_map.py`

`generator,commune` CSV of the fuel units of a planning, for
`--local-pollutants green-tax`: each unit name is matched to the CEN
Infotécnica plant list (`/v1/centrales/`, downloaded unless
`--centrales FILE`) by the longest plant-name prefix, after the CEN
alias rewrites (`--alias PREFIX=PLANT` adds more).  Unmatched units are
written with an empty commune and listed on stderr.  The map is
plant-level operator data: keep it with the private study files.
