# Fuzz targets

libFuzzer targets for the parsers that read case-supplied or
deployment-supplied bytes.  Each target feeds the fuzz input to one parser
and treats an exception as the expected rejection of bad input; a crash,
a sanitizer report (ASan / UBSan), a timeout or running out of memory is a
finding.

| Target | Parser |
|--------|--------|
| `fuzz_planning_json` | planning JSON (`parse_planning_json`: key canonicalisation + daw_json_link) |
| `fuzz_validate_planning` | parse + `validate_planning` from bytes (`validate_planning_bytes`); aborts when the parallel findings differ from the serial ones |
| `fuzz_pampl` | PAMPL user constraints (`PamplParser::parse`, default and disabled `PamplLimits`) |
| `fuzz_constraint_expr` | user-constraint expressions (`ConstraintParser::parse`, default and disabled `PamplLimits`) |
| `fuzz_table_csv` | CSV input tables (`csv_read_table`, Arrow CSV) |
| `fuzz_table_parquet` | Parquet input tables (`parquet_read_table`) |
| `fuzz_basis` | binary LP basis files (`load_basis`) |
| `fuzz_config` | `.gtopt.conf` (`parse_ini_file`, `load_gtopt_config_from`) |
| `fuzz_solver_params` | solver parameter files (`parse_solver_param_file`, `load_solver_cfg`), plugin / parameter allow-lists, build-id manifests |
| `fuzz_solver_options_apply` | option APPLICATION: `cached_solver_param_file` / `filter_solver_params` (case-supplied file-parameter filter, every policy mode) feeding a real `Highs::setOptionValue` + a tiny solve.  Needs HiGHS (built only when found); the harness never applies file-naming options (HiGHS would open the path) and clamps `threads` like the gtopt backend |
| `fuzz_elf_identity` | the ELF reader of the plugin identity check (`read_elf_identity`) |

## Build and run

The targets need clang (libFuzzer) and are built only with
`-DGTOPT_BUILD_FUZZERS=ON` in the `all/` super-project.
`tools/run_fuzzers.sh` configures a dedicated build directory with
clang + ASan + UBSan, builds the targets and runs each one for a fixed time:

```bash
tools/run_fuzzers.sh -t 60                  # every target, 60 s each
tools/run_fuzzers.sh -t 600 pampl planning_json
tools/run_fuzzers.sh --replay               # replay the corpora only
```

New interesting inputs are kept in a persisted corpus directory (`-c`,
default `~/.cache/gtopt-fuzz/corpus/<target>`); crashing inputs go to the
`artifacts/` directory next to it, named `<target>-crash-<sha1>` etc.
Reproduce one with `<build>/fuzz/fuzz_<target> <artifact>`.

The maintainers' nightly run fuzzes every target
for `$GTOPT_NIGHTLY_FUZZ_SECONDS` (default 120) against its own persisted
corpus.  Public CI fuzzes with ClusterFuzzLite (below).

## Corpus replay in the regular build

Without `GTOPT_BUILD_FUZZERS`, `-DGTOPT_FUZZ_REPLAY=ON` (the default when
the tests are built, any compiler) links each harness to
`fuzz/replay_main.cpp`, a plain driver that calls `LLVMFuzzerInitialize`
(when the harness has one) and then `LLVMFuzzerTestOneInput` once per
file of `fuzz/corpus/<target>`, in name order.  Each corpus is the
ordinary ctest `fuzz.<target>.replay` (label `fuzz`):

```bash
ctest -L fuzz --output-on-failure
```

A crash, a sanitizer report or an escaping exception fails it, so every
committed seed and past finding stays fixed in the normal suite and a
harness that no longer compiles breaks the build.  There is no mutation:
fuzzing itself stays in the clang build above.  gtopt-stability links
the same `replay_main.cpp` to its harnesses (no copy).

## Seed corpus

`fuzz/corpus/<target>/` holds small, committed seeds (small cases, PAMPL
examples, a table, a basis file, a config sample, solver parameter files).
In a fuzz build each seed directory is also replayed as a ctest
(`fuzz.<target>.corpus`, label `fuzz`).  When a finding is fixed, add the
minimised input (`fuzz_<target> -minimize_crash=1 <artifact>`) to the seed
directory so the replay keeps it fixed.

`fuzz/pampl.dict` is a libFuzzer dictionary of the PAMPL / expression
grammar (keywords, operators, edge literals such as `0..2147483647` or a
byte-order mark); `run_fuzzers.sh` passes it to `fuzz_pampl` and
`fuzz_constraint_expr`.  `fuzz/planning_json.dict` (member names of the
planning JSON, JSON tokens and escapes) goes to `fuzz_planning_json`.

### UTF-8 element names

Element names are UTF-8 and often Spanish.  The `utf8-*` seeds of
`planning_json`, `pampl`, `constraint_expr`, `table_csv`,
`table_parquet` (column names), `config` and `solver_params` use real
Chilean names ("Colbún", "Ñuble", "Peñuelas", "Charrúa", "Los Ángeles",
"Río Malleco", "Güemes", capitals "ÁÉÍÓÚ") and the edge cases of exact
byte comparison: the NFC and NFD spellings of "Concepción", a name with
a trailing space, and one name in two case variants.  Both dictionaries
end with the same block of names, accents, combining marks, JSON
`\u` escapes and invalid UTF-8 byte sequences (truncated, overlong,
surrogate, above U+10FFFF).  `regress-invalid-utf8-name.json` and
`regress-utf8-excerpt-cut.json` keep two fixed findings (JSON that is
not UTF-8 is refused; a diagnostic excerpt never cuts a multibyte
character).

`fuzz_elf_identity` has only a regression seed: the runner copies
`/bin/true` and a built solver plugin into its persisted corpus.

## ClusterFuzzLite

[ClusterFuzzLite](https://google.github.io/clusterfuzzlite/) runs every
target above in GitHub Actions:

| Workflow | When | Mode | Fuzzing time |
|----------|------|------|--------------|
| `.github/workflows/cflite_pr.yml` | pull requests touching C++ sources, `fuzz/`, the build or `.clusterfuzzlite/` | `code-change` | 300 s in total |
| `.github/workflows/cflite_batch.yml` | weekly (Sunday) and `workflow_dispatch` | `batch` | 1800 s in total |

Both build with AddressSanitizer (+ libFuzzer) and split the time among the
targets.  The PR job fails when a target crashes; the crashing input and
the stack trace are uploaded as workflow artifacts.  Batch runs keep the
grown corpus in the GitHub Actions artifacts and start the next run from
it.  There is no storage repository, no continuous
build and no corpus-pruning / coverage job: they would need a token with
write access to another repository or more CI time than the project wants
to spend; the local nightly keeps the long runs.

The build integration is in `.clusterfuzzlite/`:

- `project.yaml`: `language: c++`, `base_os_version: ubuntu-24-04`.
- `Dockerfile`: the OSS-Fuzz `base-builder:ubuntu-24-04` image pinned by
  digest, plus `g++-14` (libstdc++ 14), CMake 3.31 (Kitware tarball,
  SHA-256 checked), Boost, zlib / zstd / lz4 / snappy, libsodium and
  exactly the audited Arrow/Parquet (`libarrow-dev` / `libparquet-dev`
  24.0.0 from the Apache APT repository; the configure refuses any other,
  see `tools/dep_audit.lock`).  No LP solver: the targets parse, they do
  not solve, so no solver plugin is built.
- `build.sh`: configures `all/` with `-DGTOPT_BUILD_FUZZERS=ON
  -DGTOPT_FUZZ_ENGINE=$LIB_FUZZING_ENGINE` and the engine's `$CC` /
  `$CXX` / `$CFLAGS` / `$CXXFLAGS` (minus `-stdlib=libc++`: Arrow, Boost
  and spdlog are libstdc++ builds), builds `gtopt_fuzzers`, and copies
  each `fuzz_<target>` to `$OUT` with `fuzz_<target>_seed_corpus.zip`
  from `fuzz/corpus/<target>` (`/bin/true` is added to the
  `elf_identity` seeds).  The shared libraries the runner image lacks
  (Arrow/Parquet and their dependencies, spdlog, Boost, libsodium,
  libstdc++, ...) go to `$OUT/lib`, found through an RPATH of
  `$ORIGIN/lib`.

`GTOPT_FUZZ_ENGINE` (default empty) is the OSS-Fuzz style switch of
`fuzz/CMakeLists.txt`: when set, the instrumentation comes from the
caller's flags and the targets link that engine instead of
`-fsanitize=fuzzer`.

Reproduce the CI build locally with the OSS-Fuzz helper (needs Docker):

```bash
git clone --depth 1 https://github.com/google/oss-fuzz.git
cd oss-fuzz
python3 infra/helper.py build_image --external <gtopt checkout>
python3 infra/helper.py build_fuzzers --external <gtopt checkout> \
  --sanitizer address
python3 infra/helper.py check_build --external <gtopt checkout>
python3 infra/helper.py run_fuzzer --external <gtopt checkout> \
  fuzz_pampl -- -max_total_time=60
```

The fuzzers land in `oss-fuzz/build/out/<checkout dir name>/`.
