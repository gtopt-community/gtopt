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
| `fuzz_planning_json_roundtrip` | planning JSON parse -> write (`planning_to_json_string`, the writer of `--json-file` / the pre-solve snapshot) -> parse -> write; optional `--set` overrides (`apply_set_options`) after the first NUL byte; traps when the writer's output does not parse or the rewrites do not reach a fixed point (`GTOPT_FUZZ_ROUNDTRIP_STRICT=1`: when the second write differs from the first) |
| `fuzz_json_number` | differential: one JSON number token read by the typed planning parse (`StrictParsePolicy`) and by the document walkers' lazy value (`gtopt::JsonValue`), bit-compared with `std::from_chars` |
| `fuzz_pampl` | PAMPL user constraints (`PamplParser::parse`, default and disabled `PamplLimits`) |
| `fuzz_constraint_expr` | user-constraint expressions (`ConstraintParser::parse`, default and disabled `PamplLimits`) |
| `fuzz_table_csv` | CSV input tables (`csv_read_table`, Arrow CSV) |
| `fuzz_table_parquet` | Parquet input tables (`parquet_read_table`) |
| `fuzz_basis` | binary LP basis files (`load_basis`) |
| `fuzz_config` | `.gtopt.conf` (`parse_ini_file`, `load_gtopt_config_from`) |
| `fuzz_solver_params` | solver parameter files (`parse_solver_param_file`, `load_solver_cfg`), plugin / parameter allow-lists, build-id manifests |
| `fuzz_solver_options_apply` | option APPLICATION: `cached_solver_param_file` / `filter_solver_params` (case-supplied file-parameter filter, every policy mode) feeding a real `Highs::setOptionValue` + a tiny solve.  Needs HiGHS (built only when found); the harness never applies file-naming options (HiGHS would open the path) and clamps `threads` like the gtopt backend |
| `fuzz_elf_identity` | the ELF reader of the plugin identity check (`read_elf_identity`) |
| `fuzz_fast_float` | `fast_float::from_chars` as used by the no-Arrow CSV layer (`.` and `,` decimal marks), differential-checked bit-for-bit against `std::from_chars`, plus the in-memory `parse_csv_table` / `parse_csv_text` readers |

## Standalone fast_float fuzzer

`fuzz_fast_float` can also be built and run **without building gtopt**
(no CMake configure, no Arrow / Boost / LP solver): `fuzz/run_fast_float.sh`
compiles `fuzz/fuzz_fast_float.cpp` directly against the pinned `fast_float`
v9.0.0 header (from `FAST_FLOAT_INCLUDE`, the CPM cache, or fetched from
GitHub) with clang + libFuzzer + ASan + UBSan in a couple of seconds:

```bash
fuzz/run_fast_float.sh --replay    # validate the committed CSV corpus only
fuzz/run_fast_float.sh -t 300      # 5 min fuzz with fuzz/fast_float.dict
fuzz/run_fast_float.sh --gcc       # replay-only build with g++ + ASan/UBSan
```

## What the fuzzers cannot see

libFuzzer reports crashes, sanitizer findings, timeouts and memory
exhaustion.  Two classes of bug stay invisible to a parse-only target:

- **Writers.**  A bug in code that runs only when gtopt *writes* JSON (a
  daw writer over-read on a parsed string holding a truncated UTF-8
  sequence) is unreachable from a target that never writes.
  `fuzz_planning_json_roundtrip` writes every accepted planning.
- **Silent wrong values.**  A real read off by an ulp, a string rewritten
  on output, a member dropped: no crash, so no finding.  These need an
  oracle the target checks and traps on: a round trip (write -> parse ->
  write must be stable, `fuzz_planning_json_roundtrip`) or a
  differential against a reference implementation (`fuzz_json_number`
  against `std::from_chars`).

A new reader or writer gets a round-trip or differential target, not
only a parse target.

`fuzz_planning_json_roundtrip` checks by default that write -> parse ->
write reaches a fixed point within 8 rounds (and that every written text
parses).  It does not yet require the *first* write to be the fixed
point: re-reading a written planning materialises omitted per-pass
`solver_options` and `mip_start` blocks with their default values, one
nesting level per round (`"monolithic_options":{}` reads back with a full
`solver_options`).  `GTOPT_FUZZ_ROUNDTRIP_STRICT=1` turns on the strict
check (first write == second write); make it the default once that is
fixed.  `GTOPT_FUZZ_ROUNDTRIP_DUMP=<prefix>` writes the two differing
texts to `<prefix>.first.json` / `<prefix>.second.json`.

The `regress-977-*` seeds of `planning_json_roundtrip` (daw writer
over-read on invalid UTF-8, through the planning writer and through
`--set`) and the `regress-976-*` seeds of `json_number` (inexact real
through the walkers' lazy value) keep two fixed findings.  The new
targets found both on their own before the fixes (`json_number` in
about 2,500 executions, the round trip in about 2 minutes from the
`planning_json` seeds without the UTF-8 seeds).

## Build and run

The targets need clang (libFuzzer) and are built only with
`-DGTOPT_BUILD_FUZZERS=ON` in the `all/` super-project.
`tools/run_fuzzers.sh` configures a dedicated build directory with
clang + ASan + UBSan, builds the targets and runs each one for a fixed time:

```bash
tools/run_fuzzers.sh -t 60                  # every configured target, 60 s each
tools/run_fuzzers.sh -t 600 pampl planning_json
tools/run_fuzzers.sh --replay               # replay the corpora only
```

"Every target" is the list the configure wrote to
`<build>/gtopt_fuzz_targets.txt`: a harness the configure left out (e.g.
`solver_options_apply` when HiGHS is not found) is reported and skipped,
and an existing build directory is re-configured when its cache disagrees
with the `-D` values asked for (`GTOPT_FUZZ_CMAKE_ARGS`, the HiGHS pin).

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
`fuzz/fast_float.dict` (number syntax, overflow / subnormal boundaries,
special tokens, Spanish names and invalid UTF-8) goes to `fuzz_fast_float`.

### Permanent CSV corpus for fast_float (`fuzz/corpus/fast_float/`)

`fuzz/corpus/fast_float/*.csv` is the committed regression corpus of the
numeric CSV layer, replayed on every `ctest -L fuzz` (`fuzz.fast_float.replay`
/ `fuzz.fast_float.corpus`) in both Arrow ON and OFF builds:

- `01_float_boundaries.csv`: `DBL_MAX` and its overflow neighbour, `DBL_MIN`,
  min / half-min subnormals, overflow (`1e999`) and underflow (`1e-999`),
  >300-digit significands and >int32 exponents.
- `02_special_tokens.csv`: `nan` / `NaN` / `-nan` / `nan(123)`, `inf` /
  `-INF` / `infinity`, leading `+`, hex `0x1p3`, dangling `1e+`, whitespace,
  underscores and the default null tokens.
- `03_spanish_names.csv`, `04_mixed_numeric_utf8.csv`: Chilean / Spanish
  names with accents and ñ (NFC and NFD `Concepción`, trailing spaces, case
  variants) and numeric prefixes glued to UTF-8 (`1.5Ñ`, `3.14Colbún`,
  `1e999Colbún`) that must never parse as complete numbers.
- `05_decimal_comma.csv`: `;`-delimited CSV with `,` decimal marks, mixed
  `.` / `,` cells and quoted commas.
- `06_invalid_utf8.csv`, `07_nul_quotes_newlines.csv`,
  `09_ragged_headers_delimiters.csv`: raw invalid / truncated / overlong /
  surrogate UTF-8 bytes, embedded NULs, CR / CRLF, escaped quotes,
  unterminated quotes, duplicate / empty headers and ragged rows.
- `08_sddp_cuts_flat.csv`: the flat SDDP cut CSV layout with extreme
  coefficients and Spanish state-variable names.

### UTF-8 element names

Element names are UTF-8 and often Spanish.  The `utf8-*` seeds of
`planning_json`, `pampl`, `constraint_expr`, `table_csv`,
`table_parquet` (column names), `config` and `solver_params` use real
Chilean names ("Colbún", "Ñuble", "Peñuelas", "Charrúa", "Los Ángeles",
"Río Malleco", "Güemes", capitals "ÁÉÍÓÚ") and the edge cases of exact
byte comparison: the NFC and NFD spellings of "Concepción", a name with
a trailing space, and one name in two case variants.  Both dictionaries
and `fast_float.dict` end with the same block of names, accents, combining
marks, JSON `\u` escapes and invalid UTF-8 byte sequences (truncated,
overlong, surrogate, above U+10FFFF).  `regress-invalid-utf8-name.json` and
`regress-utf8-excerpt-cut.json` keep two fixed findings (JSON that is
not UTF-8 is refused; a diagnostic excerpt never cuts a multibyte
character).

`fuzz/planning_json.dict` also serves `fuzz_planning_json_roundtrip`
and `fuzz_json_number`: it ends with number edge literals (17
significant digits, subnormals, range ends, integers past 2^53 / 2^64)
and the `--set` keys of the round trip.  The `planning_json_roundtrip`
seeds include truncated / overlong / lone-continuation UTF-8 names,
valid multibyte names, 17-significant-digit reals, subnormals and
`1e308`; `json_number` holds the matching number tokens.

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
  from the Apache APT repository, version read from the
  `pkg-config:arrow` / `pkg-config:parquet` rows of
  `tools/dep_audit.lock`; the configure refuses any other).  The image
  reads the lock instead of carrying its own copy of the version: a
  hard-coded `24.0.0-1` outlived the move of the pin to 26.0.1, so every
  ClusterFuzzLite build failed at configure (`cmake_local/ArrowPin.cmake`)
  and no fuzzing ran.  The fuzz build keeps Arrow (the library and the
  `table_csv` / `table_parquet` targets link it) and keeps the pin: it
  never passes `-DGTOPT_ALLOW_UNPINNED_ARROW=ON`.  No LP solver: the
  targets parse, they do not solve, so no solver plugin is built.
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
