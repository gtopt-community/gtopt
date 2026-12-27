# Planning Options Reference

Comprehensive reference for the gtopt option hierarchy, JSON interface,
merge semantics, and solver configuration.

## Option Class Hierarchy

```text
MainOptions                    (CLI-only, not in JSON)
  |
  +-- PlanningOptions          (JSON key: "options")
        |
        +-- ModelOptions           (JSON key: "model_options")
        +-- MonolithicOptions      (JSON key: "monolithic_options")
        |     +-- SolverOptions        (JSON key: "solver_options")
        +-- SddpOptions            (JSON key: "sddp_options")
        |     +-- SolverOptions        (JSON key: "forward_solver_options")
        |     +-- SolverOptions        (JSON key: "backward_solver_options")
        +-- CascadeOptions         (JSON key: "cascade_options")
        |     +-- CascadeLevel[]       (JSON key: "level_array")
        |           +-- CascadeLevelMethod   (JSON key: "sddp_options")
        |           +-- CascadeTransition    (JSON key: "transition")
        +-- SolverOptions          (JSON key: "solver_options")
        +-- LpMatrixOptions        (JSON key: "lp_matrix_options")
        +-- SanityOptions          (JSON key: "sanity_options")
        |     +-- PamplLimits          (JSON key: "pampl_limits")
        +-- ResourceLimits         (JSON key: "resource_limits")
        +-- InputOptions           (JSON key: "input_options")
        +-- IntegrityOptions       (JSON key: "integrity_options")
        +-- ReserveMarketOptions   (JSON key: "reserve_market_options")
        +-- GasOptions             (JSON key: "gas_options")
        +-- VariableScale[]        (JSON key: "variable_scales")
```

**C++ headers:**

| Class | Header |
|-------|--------|
| `PlanningOptions` | `planning_options.hpp` |
| `PlanningOptionsLP` | `planning_options_lp.hpp` |
| `MainOptions` | `main_options.hpp` |
| `SolverOptions` | `solver_options.hpp` |
| `SddpOptions` | `sddp_options.hpp` |
| `MonolithicOptions` | `monolithic_options.hpp` |
| `CascadeOptions` | `cascade_options.hpp` |
| `ModelOptions` | `model_options.hpp` |
| `LpMatrixOptions` | `lp_matrix_options.hpp` |
| `SanityOptions` | `sanity_options.hpp` |
| `ResourceLimits` | `resource_limits.hpp` |
| `InputOptions` | `input_options.hpp` |
| `IntegrityOptions` | `integrity_options.hpp` |
| `GasOptions` | `gas_options.hpp` |
| `ReserveMarketOptions` | `reserve_market_options.hpp` |
| `PamplLimits` | `pampl_limits.hpp` |
| `VariableScale` | `variable_scale.hpp` |

> **Backward-compatibility aliases**: `Options` = `PlanningOptions`,
> `OptionsLP` = `PlanningOptionsLP`.  The JSON key `"options"` is unchanged.

## Built-in Defaults File

The value of every built-in option default is an entry of one file,
`share/gtopt/gtopt-defaults.conf`, installed to
`<prefix>/share/gtopt/gtopt-defaults.conf`.  There are no
default literals in the code: `PlanningOptionsLP::default_*` and the
other `default_*` names are handles into this file.

Precedence for users is unchanged:

```text
CLI flag > --set > planning JSON (last -s wins) > .gtopt.conf > defaults file
```

`.gtopt.conf` stays the user override layer; it never replaces the
defaults file.  To change a default for your runs, use `.gtopt.conf` or
the planning JSON.  To change gtopt's built-in default, edit its line under
`share/gtopt/defaults/` (a reviewed change: CHANGELOG entry, docs tables),
run `python tools/defaults_tree.py`, rebuild and reinstall; no code edit is
needed.

**Groups.**  In the source tree the defaults are ordered by what they
control: `share/gtopt/defaults/<group>/<subgroup>.conf`, for example
`model/losses.conf` or `sddp/apertures.conf`.  `tools/defaults_tree.py`
assembles these files into `gtopt-defaults.conf`, the only file that gtopt
reads and that is installed.  Above each option the line
`# at: forward, simulation` says when a run uses it.
[Options by group](reference/options/README.md) lists every option with its
group, its moments and its name in the JSON, `--set`, the command line,
igtopt and PAMPL.  A test fails when an option has no group or no moments,
or when the assembled file or these pages are stale.

**Format.**  The INI dialect of `.gtopt.conf`: one `[section]` per option
group, keys are the JSON field names in kebab-case, full-line `#` / `;`
comments only.

| Section | JSON sub-object | Example key | JSON / CLI spelling |
|---------|-----------------|-------------|---------------------|
| `[defaults]` | -- | `schema-version = 1` | -- |
| `[model]` | `model_options` | `demand-fail-cost = 1000.0` | `model_options.demand_fail_cost` |
| `[sddp]` | `sddp_options` | `max-iterations = 100` | `sddp_options.max_iterations`, `--sddp-max-iterations` |
| `[sddp]` | -- | `max-iterations-level0 = 500` | none: the cap of cascade level 0 when `max_iterations` is not given |
| `[cascade]` | `cascade_options` (incl. `level_array[].transition`) | `inherit-cuts-missing-key = drop` | `cascade_options.level_array.N.transition.inherit_cuts_missing_key` |
| `[planning]` | -- (top level of `options`) | `output-format = parquet` | `output_format`, `--output-format` |
| `[solver]` | `solver_options` | `mip-polish = true` | `solver_options.mip_polish` |
| `[monolithic]`, `[monolithic.mip-start]`, `[monolithic.mip-start.dive]`, ... | `monolithic_options` and its nested objects | `[monolithic.mip-start.unserved-guard] tolerance = 1e-3` | `monolithic_options.mip_start.unserved_guard.tolerance` |
| `[lp-matrix]`, `[lp-matrix.validation]` | `lp_matrix_options` | `ruiz-max-iterations = 5` | `lp_matrix_options.ruiz_max_iterations` |
| `[sanity]`, `[sanity.pampl-limits]` | `sanity_options` | `bound-check = strict` | `sanity_options.bound_check` |
| `[input]` | `input_options` | `missing-rows = warn` | `input_options.missing_rows` |
| `[integrity]` | `integrity_options` | `confidential-audit = sealed` | `integrity_options.confidential_audit` |
| `[gas]` | `gas_options` | see the file | `gas_options.*` |
| `[reserve-market]` | `reserve_market_options` | see the file | `reserve_market_options.*` |
| `[future-cost]` | `FutureCost` elements of the system | `mean-shift = true` | field of the element |
| `[simulation]` | `simulation` | see the file | `simulation.*` |

Booleans are `true` / `false`, real values carry a decimal point or an
exponent, enum values use the canonical name (no aliases).

**The file is the complete catalogue.**  An option without a built-in
value has a comment line instead of an entry, after the entries of its
section:

```text
# <key>: unset = <what gtopt does when the option is not given>
# <key>: structured = <list or sub-object: its section or its empty value>
# <key>: fixed = <value that is part of the code>
```

`unset` matters: the option has no value to write (for example, an unset
`num_apertures` means every aperture), and writing one would change the
result.  `fixed` is used only by seven `[solver]` options (`algorithm`,
`threads`, `presolve`, `log-level`, `crossover`, `advanced-basis`,
`max-fallbacks`): their value in the C++ struct means "not given" for the
solver plugins, which do not read this file.

**Schema and validation.**  INI cannot say what a value may be, so every
entry has a C++ descriptor next to its option group
(`include/gtopt/model_options_defaults.hpp`, `sddp_options_defaults.hpp`,
`cascade_options_defaults.hpp`, ...): type, numeric range, enum values
(the option's own enum table), unit and a one-line doc.  The file is
checked against it at start-up; an unknown section or key, a missing key,
a wrong type, a value out of range, an unknown enum name, a wrong
`schema-version` or a syntax error is a fatal error naming the path, the
line and the key (exit code 2).  There is no fallback to compiled-in
values.

**Where it is read from.**  Only from a path fixed when gtopt is built
and installed: `<dir of the gtopt executable>/../share/gtopt/gtopt-defaults.conf`
(the relative path follows `CMAKE_INSTALL_BINDIR` / `CMAKE_INSTALL_DATADIR`),
or, for an executable inside its own build directory, the build tree's
copy `<build>/share/gtopt/gtopt-defaults.conf`.  Never from the current
directory, the case directory or an environment variable.  The test hook
`GTOPT_TEST_DEFAULTS_FILE=<path>` (loads another file, hash not checked)
is compiled only into builds with the `GTOPT_TEST_*` hooks (CMake
`GTOPT_TEST_HOOKS`, default: every build type except Release /
MinSizeRel).

**Integrity.**  The build embeds the SHA-256 of the file
(`cmake` prints it at configure time) and gtopt refuses a file whose hash
differs, or a file / directory writable by "others".  Development escape,
test-hook builds only: `GTOPT_TEST_DEFAULTS_ALLOW_MISMATCH=1` turns the
mismatch into a warning.  An edit of `share/gtopt/gtopt-defaults.conf` in
the source tree re-runs CMake configure on the next build, which refreshes
the build-tree copy and the embedded hash.

**Seeing it.**  `gtopt --show-defaults` prints the file in use (path,
source `install` / `build_tree`, SHA-256, schema version) and every
default with its doc and unit; `gtopt --version` prints the file identity
on one line; the run log records it, and the run manifest
(`integrity_options.manifest`) has a `defaults` block with the path,
`sha256`, `schema_version`, `source` and `hash_verified`, so a result can
be tied to the exact defaults it used.

**Option registry.**  `gtopt --options-registry-json` prints every option
of this file as JSON: section, key, JSON path in the planning `options`
(`[model] demand-fail-cost` -> `model_options.demand_fail_cost`; empty
for the few options with no single planning-file member: the CLI-only
pool sizes and `max-iterations-level0`, and the per-level
`cascade_options.level_array.N.transition.inherit_*`), type,
class, default, range (`min` / `max`, `null` = unbounded), enum choices,
unit and doc.  The class says what an option can change: `cosmetic`
(logs, dumps, memory and pool tuning: never a result), `numerical`
(solver / algorithm tuning: a result within tolerances), `model` (the
optimisation problem) or `security` (trust and permission decisions).
Each option takes the default class of its section (`[model]`,
`[cascade]`: model; `[sddp]`: numerical; `[sanity]`: cosmetic) unless
`k_option_class_overrides` (`include/gtopt/option_registry.hpp`) names
it.  The classes feed the run-configuration signatures and secure-mode
rules of the central registry.

**Python tools** read the same values from the byte-identical copy bundled
in `gtopt_shared` (`gtopt_shared.builtin_defaults.builtin_default(group,
field)`); the igtopt options sheet takes its default column from it.
`python -m gtopt_shared.builtin_defaults --update` refreshes the bundled
copy; `gtopt_shared/tests/test_builtin_defaults_sync.py` fails when the
copy, the C++ schema, the JSON contract, the options sheet or the default
column of this page disagree with the file.

**No second source.**  `test_builtin_defaults_sync.py` fails when an
option of the JSON contract is not in the file (as an entry or as one of
the comment lines above), and when the C++ code holds a default of its
own: `option.value_or(<literal>)`, a `default_*` constant with a literal,
or a literal member initializer of `SDDPOptions`.  Fields of elements
(`Line`, `Generator`, `Battery`, ...) are data, not options, and are not
in the file.  Two things depend on the build or on another option and stay
in the code: a build without Arrow writes CSV by default, and the storage
of the resident LP parts follows `low_memory`.

## PlanningOptions Fields

All fields are `std::optional` -- absent fields inherit built-in defaults
(see [Built-in Defaults File](#built-in-defaults-file) and
`PlanningOptionsLP` for resolved values).

### Input/Output

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `input_directory` | string | `"input"` | Root directory for external data files |
| `input_format` | string | `"parquet"` | Input format: `"parquet"` or `"csv"` |
| `output_directory` | string | `"output"` | Root directory for result files |
| `output_format` | string | `"parquet"` | Output format: `"parquet"` or `"csv"`.  A build without Arrow (`GTOPT_USE_ARROW=OFF`) defaults to `"csv"`, and an explicit `"parquet"` is an error there |
| `output_compression` | string | `"zstd"` | Compression codec for output files |
| `use_uid_fname` | bool | `true` | Use UIDs instead of names in filenames |
| `output_compression_level` | int | `3` with zstd | Level of the output codec, for the Parquet result streams and the compressed CSV files.  Unset = 3 for zstd (Arrow's own default is 1; on CEN 2y level 3 was 5 % smaller at the same write time, level 19 12 % smaller at 2.6x the time) and the codec's default for any other codec; `0` = the codec's default (the former writer); other values are clamped to the codec's range.  Ignored by codecs without levels (snappy, lz4). CLI: `--set output_compression_level=9` |
| `output_round_decimals` | int | `7` | Round the written value columns to N decimals (better zstd ratio); `0` or a negative value writes full precision. CLI: `--set output_round_decimals=N` |
| `output_drop_rounded_zeros` | bool | `true` | Acts on sparse result streams only (`_sol` / `_cost` with `output_dense_continuous = false` or `output_dense_integer = false`): drop a row whose stored value is 0 after rounding / narrowing, not only an exact solver 0.  A dense stream, the default, keeps the row with value 0.  Solver noise below the rounding grid (CEN 2y: 24.7k `_sol` and 18.1k `_cost` rows, e.g. `Demand/fail_sol` at 1e-13 MW) otherwise became explicit 0 rows.  `false` = the former writer. CLI: `--set output_drop_rounded_zeros=false` |
| `output_precision` | string | unset (= `float32`) | How result values are stored. `float32`: round to `output_round_decimals` decimals, store float32 (24 significant bits, relative error <= 6e-8; today's behaviour). `bits`: float64 with the mantissa rounded (to nearest, ties to even) to `output_mantissa_bits` significant bits; `output_round_decimals` is then only an absolute zero floor (\|x\| < 0.5·10^-d stored as 0). `full`: float64, unrounded. Unset = the former rule of `output_round_decimals` alone (1..7 float32, >= 8 rounded float64, <= 0 full). See [Output file layout and precision](usage.md#output-file-layout-and-precision). CLI: `--set output_precision=bits` |
| `output_mantissa_bits` | int | `24` | Significant mantissa bits kept with `output_precision = bits`, counting the implicit 1, clamped to [1, 53].  24 = the float32 precision (relative error <= 2^-24 ~ 6e-8) with the float64 range (no underflow / overflow); 20 = 9.5e-7, the smallest still inside the solver's 1e-6 tolerances (CEN 2y, new layout: 5 % smaller than the float32 default). CLI: `--set output_mantissa_bits=20` |
| `output_write_empty` | bool | `true` | Write a result file for a stream without rows (a Parquet file of a schema and a footer only, ~440 B; CEN 2y with the new defaults: 392 of its 4,578 per_phase files, 6 of 98 per_scene files), as the former writer did; downstream tools expect every stream's file.  `false` (opt-in): such a stream gets no file, and a file an earlier run left for the same leaf is removed; `gtopt_shared.output_reader`, `gtopt_compare_runs`, `gtopt_check_output` and the GUI read a missing stream as all zeros. CLI: `--set output_write_empty=false` |
| `output_partition` | string | `"per_scene"` | On-disk layout of the result streams: `per_scene` (one file per stream and scene, one row group per phase, explicit `phase` column; the default since 2026-12) or `per_phase` (one file per stream, scene and phase; the former default).  See [Output layout on disk](usage.md#output-layout-on-disk). CLI: `--set output_partition=per_phase` |
| `output_buffer_cells` | int | `512` | `per_scene` layout: most (scene, phase) cells pending at once during the write-out (dispatched and not yet fully written).  Bounds the tables queued in memory (at most this many cells' worth) and the files open at once (at most `min(scenes, N + 1)` x streams).  Unset or `<= 0` = 512 (the former default was `2 x` physical cores, at least 4; set it explicitly to restore).  CLI: `--set output_buffer_cells=N` |
| `output_row_group_rows` | int | `65536` | `per_scene` layout: rows of a Parquet row group.  A row group holds whole phases and is closed once it has at least this many rows, so small phases share one compression context and one set of column dictionaries; the `phase` / `stage` statistics of each row group still let a filtered read skip it.  The write-out logs the peak rows / MiB held in open row groups.  `0` = one row group per phase (the former writer).  See [Output file layout and precision](usage.md#output-file-layout-and-precision). CLI: `--set output_row_group_rows=0` |
| `output_key_encoding` | string | `"delta"` | Parquet encoding of the int32 key columns (`scenario`, `stage`, `block`, `uid`, `phase`) of the result streams, both layouts: `delta` (`DELTA_BINARY_PACKED`, no dictionary) or `dictionary` (dictionary + RLE, the former writer; every row group repeats its dictionary pages).  Readable by pyarrow, polars, DuckDB and Arrow C++. CLI: `--set output_key_encoding=dictionary` |
| `output_value_encoding` | string | `"auto"` | Parquet encoding of the result-stream `value` column (never a dictionary): `auto` = `plain`, except `byte_stream_split` for a float64 column trimmed to <= 20 mantissa bits (`output_precision = bits`); `plain`; `byte_stream_split` (the former writer, for every type).  CEN 2y: on float32 plain was 10 % smaller (element-major rows repeat whole 4-byte words that zstd matches; the split cuts them into four streams), on full float64 16 % and on 24-bit trimmed values 3 % smaller; the split wins (1 %) only at 20 bits, where the low mantissa bytes are zero runs. CLI: `--set output_value_encoding=byte_stream_split` |
| `output_probe_overlap` | bool | `true` | `per_scene` layout: the first cells of the write-out (up to `min(output_buffer_cells, physical cores)`) are dispatched together with the probe cells, which learn the streams per scene for the open-file budget, so the pool works while the probes run.  None of them is retired before the layout is decided; a `per_phase` fallback writes them again.  `false` = the probes alone, before any other cell (the former behaviour).  CLI: `--set output_probe_overlap=false` |
| `output_flush_parallel` | bool | `false` | `per_scene` layout: the files that are ready to take their next phase are written in parallel, one write-out pool task per file (ahead of the queued cells), instead of one after the other by the thread that finished the cell and, at the end, by `finish`.  Files are byte-for-byte the same.  Off by default: on CEN 2y the encoding is 1-3 thread-seconds in all and the parallel drain gained nothing measurable.  CLI: `--set output_flush_parallel=true` |
| `output_fsync` | string | `"critical"` | fsync policy of the output files.  Every output is written to a temporary in its directory and renamed only when complete, so a write error never leaves a truncated file; this knob only sets durability against a crash or power cut after a successful write.  `critical`: `solution.csv`, `gtopt_state.json`, the run manifest / output certificate and the final cut save get fsync(file) + fsync(directory, best effort); the bulk result streams do not.  `all`: every result stream too (slower write-out).  `none`: no fsync.  See [Write failures](usage.md#write-failures-and-the-output-directory).  CLI: `--set output_fsync=all` |
| `output_preflight` | bool | `true` | Before the LP build, create the output directory and write, fsync and remove a probe file there.  An unwritable output directory stops the run with exit code 2 before any solve.  O(1).  CLI: `--set output_preflight=false` |
| `output_min_free_mb` | int | `1024` | The pre-flight logs a WARNING when the output file system has less free space (MiB).  Never fatal; `0` = no check.  CLI: `--set output_min_free_mb=10000` |
| `keep_partial_outputs` | bool | `false` | A result file cut short by an interrupted write-out (fast stop) is removed like every other temporary.  `true` keeps it under its hidden staging name `.<name>.tmp` (the behaviour before 2026-12); it is listed in the log and the run manifest either way.  Refused in confidential mode.  CLI: `--set keep_partial_outputs=true` |
| `output_anonymous_staging` | bool | `false` | Stage the result files as anonymous `O_TMPFILE` inodes that get a name only at the commit: nothing is visible before a file is complete, and a SIGKILL or power loss leaves no trace.  Always on in confidential mode.  Where the file system lacks `O_TMPFILE` (NFS), named staging is used, with one WARNING.  CLI: `--set output_anonymous_staging=true` |
| `signal_handling` | string | `"graceful"` | Signal handling of the standalone binary: `graceful` (SIGTERM / SIGINT / SIGHUP save cuts, outputs and status, then stop; SIGUSR1 checkpoint; SIGUSR2 status line; Ctrl-Z suspends) or `os` (operating-system defaults).  See [Signals and graceful stop](usage.md#signals-and-graceful-stop). CLI: `--signal-handling os` (also `$GTOPT_SIGNAL_HANDLING`) |
| `time_limits_count_suspended` | bool | `false` | Whether the time-limit budgets gtopt measures itself (MIP-start stages, algorithm fallbacks) count time spent suspended (Ctrl-Z / SIGSTOP).  CLI: `--set time_limits_count_suspended=true` |
| `output_usage_metrics` | bool | `false` | Write the per-block usage-accounting streams (`Generator/usage_on`, `Generator/usage_ramp`, `Commitment/usage_pmin`, `Commitment/usage_at_pmin`) read by `gtopt_usage`; output only, the LP is unchanged. See [usage.md](usage.md#usage-accounting-output-output_usage_metrics). CLI: `--set output_usage_metrics=true` |
| `output_dense_integer` | bool | `true` | Write the `_sol` streams of integer / binary LP columns (`Commitment/status`, `startup`, `shutdown`, `LineCommitment/status`, battery mode binaries, any column declared integer) dense, with explicit `0` rows; the other streams follow `output_dense_continuous`. `false` writes them sparse (zero rows omitted). See [usage.md](usage.md#output-in-parquet-format). CLI: `--set output_dense_integer=false` |
| `output_dense_continuous` | bool | `true` | Write every other `_sol` stream (continuous columns, derived quantities) and every `_cost` stream dense: one row per (scenario, stage, block) cell where the variable exists, `0` values included, also when the value only rounds to 0.  An active element whose value `lp_reduction` fixed at 0 without a column (a unit with `pmax = 0` in the block, solar at night) has its `0` rows too; its reduced cost is not computed, so the `_cost` stream has no row there.  An element out of service has no row in any stream.  `false` restores the former sparse streams byte for byte (zero rows omitted; a missing row reads as 0). See [usage.md](usage.md#output-in-parquet-format). CLI: `--set output_dense_continuous=false` |
| `write_out` | string | `sol,dual,rc:Generator,Line` | Which result kinds to write: comma list of `solution` (`sol`), `dual`, `reduced_cost` (`rc`, `rcost`, `cost`), `extras` (`extra`: Generator `capacity_dual`, heat-rate slacks, VOM / fuel cost split; Line segment flows, `loss_sol`, overload slacks), `all` (the four) or `none`, each optionally restricted to element classes, e.g. `"sol,dual,rc:Generator,Line"`.  Unset: every primal solution and dual, reduced costs of Generator and Line only, no extras. CLI: `--write-out` |

### Model parameters (moved to `model_options`)

The flat model keys that used to live directly under `options`
(`demand_fail_cost`, `reserve_fail_cost`, `hydro_fail_cost`,
`hydro_use_value`, `use_line_losses`, `loss_segments`, `use_kirchhoff`,
`use_single_bus`, `kirchhoff_threshold`, `scale_objective`,
`scale_theta`) were **removed** from the JSON contract: a planning file
that still places them at the top level of `options` is rejected.  Put
them inside `options.model_options` (see
[ModelOptions Fields](#modeloptions-fields)).  Two of them were also
renamed: `reserve_fail_cost` → `reserve_shortage_cost` and
`hydro_fail_cost` → `hydro_spill_cost`.

On the command line the short keys keep working: `--set
demand_fail_cost=5000` is rewritten to
`--set model_options.demand_fail_cost=5000` (and `reserve_fail_cost` /
`hydro_fail_cost` to the new names).

> **Note**: `annual_discount_rate` belongs in the `simulation` section.
> For backward compatibility it is still accepted as a flat field in
> `options`, but emits a deprecation warning.

`annual_discount_rate` is the planning-wide (social) rate of the stage
discount factors.  It is also the fallback annuity rate of a capacity
element priced by `overnight_capcost` without its own `wacc`; an element
with `wacc` set annualises its overnight cost at that private rate while
present values stay at the social rate (see
[investment economics](methods/investment-economics.md#7-social-vs-private-discount-rates)).

### Solver Selection

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `method` | string | `"monolithic"` | Planning method: `monolithic`, `sddp`, `cascade` |
| `build_mode` | string | `"scene-parallel"` | How per-cell `SystemLP` objects are assembled: `"serial"`, `"scene-parallel"`, `"full-parallel"`, `"direct-parallel"`. `serial` skips the `AdaptiveWorkPool` / build-buffer for apples-to-apples comparison against the pre-parallel code path |

### Logging and Debug

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `log_directory` | string | `<output_directory>/logs` | Directory for log and trace files (unset: the `logs` subdirectory of `output_directory`) |
| `lp_debug` | bool | `false` | Save LP debug files before solving |
| `lp_error` | bool | `false` | Write an error LP file to `log_directory` when a cell is infeasible, and keep the row / column name metadata needed for it; independent of `lp_debug` |
| `lp_compression` | string | `zstd` | Codec of EVERY LP / MPS model file gtopt writes (`--lp-file`, `lp_debug`, error / elastic / kappa / aperture-failure dumps): `zstd` (`.lp.zst`), `gzip` (`.lp.gz`), `none` / `uncompressed` (plain `.lp`); other names fall back to `zstd`.  Written atomically through the file layer; no raw temporary is ever left |
| `lp_only` | bool | `false` | Build LP matrices without solving (CLI: `--lp-only` / `-c`) |
| `lp_scales` | string | `none` | Write the [LP scales](lp-scales.md) next to each LP file written by `--lp-file`: `summary` (JSON) or `full` (JSON plus Parquet tables); `true`/`false` mean `full`/`none` (CLI: `--lp-scales`) |
| `lp_fingerprint` | bool | `false` | Write [LP fingerprint](lp-fingerprint.md) JSON for formulation audit |
| `lp_debug_scene_min` | int | -- | Minimum scene UID (inclusive) for LP debug file saving |
| `lp_debug_scene_max` | int | -- | Maximum scene UID (inclusive) for LP debug file saving |
| `lp_debug_phase_min` | int | -- | Minimum phase UID (inclusive) for LP debug file saving |
| `lp_debug_phase_max` | int | -- | Maximum phase UID (inclusive) for LP debug file saving |

### Constraint Handling

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `constraint_mode` | string | `"strict"` | User-constraint runtime error policy: `"normal"` (warn + drop offending constraint), `"strict"` (default; abort with diagnostic), `"debug"` (strict + verbose per-row lowering trace). See [User Constraints → constraint_mode](user-constraints.md#constraint_mode--runtime-error-policy) |
| `ampl` | object | unset | PAMPL run-time options, module -> param -> value (`{"conv_laja": {"costo_x": 100}}`), for the `param p default v;` options of files with a `module` line; merged key by key; an unknown key is an error. CLI: `--set ampl.<module>.<param>=v`; per cascade level: `level_array[i].ampl`. See [User Constraints → Run-time options](user-constraints.md#run-time-options-module-and-default-params) |

### Grouped Sub-objects

| Field | Type | Description |
|-------|------|-------------|
| `model_options` | `ModelOptions` | Power system model configuration (**canonical location** for model fields) |
| `monolithic_options` | `MonolithicOptions` | Monolithic solver settings |
| `sddp_options` | `SddpOptions` | SDDP solver settings |
| `cascade_options` | `CascadeOptions` | Cascade solver settings |
| `solver_options` | `SolverOptions` | Global LP solver configuration |
| `lp_matrix_options` | `LpMatrixOptions` | LP assembly / equilibration / stats configuration |
| `sanity_options` | `SanityOptions` | Thresholds of the data-quality warnings emitted at load time |
| `resource_limits` | `ResourceLimits` | Opt-in size limits for services running untrusted cases (all unset = unlimited); see [ResourceLimits Fields](#resourcelimits-fields) |
| `input_options` | `InputOptions` | How input tables are read: empty cells, CSV dialect of spreadsheet exports, holes in long tables, a missing FutureCost `cuts_file`; strict by default (see [InputOptions Fields](#inputoptions-fields)) |
| `integrity_options` | `IntegrityOptions` | Opt-in run manifest, LP fingerprint level, deterministic mode (see [Security](security.md) and [Cut auditing](cut-auditing.md)) |
| `reserve_market_options` | `ReserveMarketOptions` | Clearing rule (`hard_priority` / `cap_penalty`), priority right-hand side, stage-1 costs, operator δ, stage-2 settlement of `ReserveMarket` elements (see [ReserveMarketOptions Fields](#reservemarketoptions-fields) and [Reserve Market](reserve-market.md#4-engine-options-optionsreserve_market_options)) |
| `gas_options` | `GasOptions` | Gas-network physical constants and the Weymouth SLP loop (see [Input Data — Gas Network](input-data.md#327-gas-network)) |
| `variable_scales` | `VariableScale[]` | Per-class/variable LP scale overrides |

> **Migration**: model parameter fields (`use_kirchhoff`, `use_single_bus`,
> etc.) belong in the `model_options` sub-object; the former flat copies at
> the top level of `options` are rejected (see
> [Model parameters](#model-parameters-moved-to-model_options)).

## ModelOptions Fields

The `model_options` sub-object is the **canonical location** for
LP-construction parameters.  It enables per-level overrides in cascade
solver configurations.

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `use_single_bus` | bool | `false` | Collapse network to single bus (copper-plate) |
| `use_kirchhoff` | bool | `true` | Apply DC Kirchhoff voltage-law constraints |
| `use_line_losses` | bool | `true` | **Deprecated** — use `line_losses_mode` instead. Model resistive line losses (on/off).  An explicit `false` always means no losses: it wins over a `line_losses_mode` of the same scope (a warning names the ignored mode); a per-line `line_losses_mode` or `use_line_losses = true` still enables that line |
| `line_losses_override` | bool | `false` | Precedence of the global loss switch.  `false`: per-line `use_line_losses` / `line_losses_mode` win over the global ones (a case may switch the global off and enable losses on selected lines; when the global is off and lines still enable losses, one warning counts them).  `true`: the global `use_line_losses` / `line_losses_mode`, when either is set, applies to every line and the per-line values are ignored: `use_line_losses = false` (or mode `none`) runs the case without losses, a global mode is forced on every line (one INFO line counts the overridden lines).  CLI `--no-line-losses` = `use_line_losses = false` + `line_losses_override = true` |
| `lossless` | bool | derived | Lossless verification run: nothing that converts energy both ways may burn it.  Lines run as under `--no-line-losses`; batteries and the other storages convert at 100 % and the standing (self-discharge) loss of batteries and of every non-water storage is off (CarrierStorage family, LNG boil-off and its handling cost, the `battery_annual_standing_loss` default); a pump converts at the rate of the turbine on the same (reversed) arc, or at 100 % efficiency; the later of two opposite `CarrierConverter` / `CarrierProcess` returns what the earlier one took; fuel routes have no shrinkage, and two opposite routes between the same two nodes are one signed flow; gas compressors have no own use.  A charge / discharge (pump / turbine) pair is one signed flow: reserves, commitments, cycle limits and user constraints on one side are rewritten on it, and the cycling costs, which must be >= 0, become an envelope of it.  A battery's discharge generator is then negative while charging.  Water losses (reservoir evaporation / seepage, `ReservoirSeepage`, `Waterway.lossfactor`) and generator / demand `lossfactor` stay.  Unset: on when the line losses are forced off on every line (`use_line_losses = false` or mode `none` with `line_losses_override = true`).  `false`: only the lines follow the line switch.  See [formulation §5.5](formulation/mathematical-formulation.md) |
| `line_losses_mode` | string | `"adaptive"` | Line loss formulation: `"none"`, `"linear"`, `"piecewise"`, `"bidirectional"`, `"adaptive"` (piecewise for fixed lines, bidirectional for expandable ones), `"dynamic"` (falls back to piecewise), `"piecewise_direct"`, `"tangent_signed_flow"`. Per-line `Line.line_losses_mode` overrides. See [formulation §5.5](formulation/mathematical-formulation.md) |
| `kirchhoff_threshold` | float | `0.0` | Min bus voltage [kV] for Kirchhoff activation |
| `kirchhoff_mode` | string | `"node_angle"` | KVL formulation: `"node_angle"` (B–θ) or `"cycle_basis"` (loop flow) |
| `dc_line_reactance_threshold` | float | `1e-6` | Per-unit floor `\|X/V²\|` below which a line's KVL flow term is dropped (see `tiny_reactance_mode`); `0` disables. Under LinDistFlow the same floor applies to `\|R/V²\|` and `\|X/V²\|` (V = line voltage, else the receiving bus voltage): both below → zero-impedance tie |
| `tiny_reactance_mode` | string | `"tie"` | Lines with `reactance` 0 or below `dc_line_reactance_threshold`: `"tie"` = zero-impedance tie, KVL forces the two bus angles equal (`θ_a − θ_b = φ`), flow free within `tmax`; `"dc"` = legacy free-flow DC link. Lines without `reactance` are always DC links. An exact `reactance: 0` is a declared tie (bus coupler, auxiliary-bus link) and is logged at info; a nonzero value below the floor is warned about as ambiguous data. LinDistFlow lines: `"tie"` collapses a line whose `\|R/V²\|` and `\|X/V²\|` are both below `dc_line_reactance_threshold` to `w_a/t² = w_b` (no drop terms, lossless unless `tie_line_losses`, merged by the AC check); `"dc"` keeps the full drop row |
| `line_impedance_units` | string | unset | Declared unit convention of `Line.resistance`/`reactance`: `"ohm_kv"` = Ω on `Line.voltage` [kV] (every AC line must have `voltage` > 0); `"pu"` = per unit on the system base (`ac_check_base_mva`; no line may set `voltage`): the DC LP then stamps `x_τ = X/S_base`, the loss `R·f²/S_base`, the LinDistFlow voltage drop and `angle_max_deg` / `phase_shift_deg` in rad on that base; otherwise a line without voltage uses V = 1 (a 1 MVA base). Unset = per-line rule (voltage set → Ω/kV, else p.u.) plus the mixed-units diagnostic (V ≤ 2 kV next to V ≥ 10 kV). Merged files declaring different values are an error. The network fingerprint and the coherence validators work in physical units (Ω, S, kV, MVA) either way |
| `tiny_reactance_rel_threshold` | float | `0.01` | Relative tie floor: tie when `\|X/V²\|` < max(`dc_line_reactance_threshold`, this × median `\|X/V²\|` of its voltage level, see `tiny_reactance_rel_scope`); `0` = absolute floor only |
| `tiny_reactance_rel_scope` | string | `"voltage_level"` | Median population of `tiny_reactance_rel_threshold`: `"voltage_level"` compares a line with the median `\|X/V²\|` of the lines of its own voltage (an LV cable or a distribution transformer sits decades above an MV section, so a pooled median ties real MV sections); `"global"` (legacy) takes one median over every line. |
| `tie_cycle_mode` | string | `"split"` | Cycles of zero-impedance ties (two parallel ties, a loop of ties; Kirchhoff and LinDistFlow ties alike): `"split"` adds one row per tie cycle and block, `Σ ε·f/w = 0` with `w` the tie rating, so the tie flows are unique — parallel ties share in proportion to their ratings, no free circulation; `"keep"` (legacy) leaves the degenerate LP and warns once with the list of cycles. Angles, balances and LMPs are the same in both modes. |
| `tie_line_losses` | bool | `false` | `false`: zero-impedance ties are lossless; `true`: legacy, ties keep their loss model |
| `loss_segment_bound` | bool | `true` | Ordered-fill upper bound on PWL loss segment columns (valid tightening cut); `false` = width-only bounds |
| `loss_segments` | int | `4` | Piecewise-linear segments (tangents under `tangent_signed_flow`) for the quadratic loss `R·f²/V²`. `1` is the previous default: one secant `R·fmax·\|f\|/V²`, which books 2-3× the AC loss at usual loadings ([line-loss accuracy](methods/line-loss-accuracy.md)). Per-line `Line.loss_segments` overrides. Unit depends on the mode: under `tangent_signed_flow` K counts pieces in total over the signed range, K = 8 (4 per direction); under `piecewise` / `bidirectional` / `adaptive` it counts segments **per direction**. |
| `loss_thermal_cost` | float | `0.1` | Loss thermal cost, USD/MWh of losses, on the line-loss columns: the cost of the heat the losses dissipate. It also prevents fictitious losses under negative LMPs and breaks the LP-relax bidirectional-flow degeneracy. In the literature this objective term is called a "loss penalty" (it prevents fictitious losses under negative LMPs); gtopt treats it as the cost of the heat the losses dissipate. Per-line `Line.loss_thermal_cost` overrides; `0` disables. Inert for `none`/`linear`/`piecewise_direct`. |
| `loss_flow_abs_cost` | float | unset | Opt-in abs-flow proxy of `tangent_signed_flow`, $/MWh (real units, before `scale_objective`). **Unset (default, no default value): no proxy** — no `v` column, abs row or `v` chord on any line, for any `loss_secant_segments`; one signed flow per line and the loss capped by its column bound c·F². **Set (any value ≥ 0, `0` allowed):** every non-SOS2 `tangent_signed_flow` line builds the proxy `v_l` (Σv ≥ \|f\|, chord ℓ ≤ Σ c·w·(2l−1)·v_l) with this cost on Σv — a degeneracy pin making Σv = \|f\|, shifting LMP differences by at most ≈ its value per lossy line; `0` = proxy at zero cost. Per-line `Line.loss_flow_abs_cost` overrides; `1e-6` reproduces the pre-option internal pin, `0.001` the 2026-07..12 default. The fictitious-loss guard is `loss_thermal_cost` on the loss column either way |
| `loss_overflow_cost` | float | `demand_fail_cost` | $/MWh on the loss carried by the overflow tier past a decoupled `Line.loss_envelope` (flow between the envelope and `tmax`); stops the tier from being a free energy sink under negative bus prices. Genuine overloads pay it on their loss above `R·env²/V²`. Per-line `Line.loss_overflow_cost` overrides; `0` disables. Unset default: the case's system VOLL: the global `demand_fail_cost` (itself 1000 when unset; a positive global value wins over per-demand `fcost`), with an explicit `demand_fail_cost: 0` the largest per-demand `fcost`; 1000 with a warning when no demand is priced either. Inert without headroom past the envelope Not charged on `tangent_signed_flow` lines with a finite `tmax` and one chord piece: their loss rows go on up to `tmax`. |
| `prev_stage_link` | string | `stage` | What a user-constraint `<attr>_prev` term reads at the first block of a stage whose previous stage is in the same phase: `stage` = that stage's last block; `none` = the constant 0 (legacy); `period` = as `stage`, except on a periodic stage (`Stage.periodic`, ≥ 2 blocks) the first block reads the LAST block of the same stage (the typical period wraps); `phase` = as `stage`, and at the first block of a later phase chain to the previous phase's terminal value through a cross-phase state link (monolithic / cascade / SDDP; opt-in because each chained attribute adds a cut dimension). The horizon start always reads `initial_<attr>` (e.g. `Generator.initial_generation`); with `stage`/`none`/`period` a later-phase start has no previous value: a `_prev` row is not emitted there, so the boundary is free (see user-constraints.md). Also `--set model_options.prev_stage_link=none` |
| `loss_allocation_mode` | string | follows the losses mode | Default loss allocation of every line: `receiver`, `sender` or `split` (50/50).  Unset: `split` for `tangent_signed_flow` (the only sign-symmetric allocation of a single signed flow column) and `receiver` for the other modes.  An explicit `receiver` / `sender` with `tangent_signed_flow` is overridden to `split` with one warning.  Per-line `Line.loss_allocation_mode` overrides |
| `line_thermal_limit_mode` | string | `flow` | How the line thermal limit treats losses: `flow` (flow variable only, no extra row), `sending` (sending-end power `f + a·ℓ ≤ tmax`, `a` = sending-bus loss share), `full` (`f + ℓ ≤ tmax` per direction; PyPSA convention). Per-line `Line.line_thermal_limit_mode` overrides. Also `--set model_options.line_thermal_limit_mode=full` |
| `unlimited_line_losses` | string | `none` | Loss model of an unlimited line (no `tmax` / capacity, or a cap >= the 9999 MW placeholder; no `loss_envelope`; not expandable): `none` (lossless, one free signed flow column, whatever the loss mode; one info line per run lists them), `tangent_signed_flow` (losses with `tangent_signed_flow` over the physical range of the system, the mode proven without a cap), `keep` (the line's own loss mode over the physical range; historical) |
| `line_losses_pwl` | string | `tangent` | PWL shape of the `tangent_signed_flow` loss rows: `tangent` (outer approximation, underestimates by at most `c·(F/K)²`) \| `secant` (inner approximation, overestimates by at most `c·F²/(4m²)`; exact at 0, at the nodes and at the rating) \| `centered` (the secant rows shifted down by `c·w²/8`, `w = F/m`; error ±`c·F²/(8m²)` equi-oscillating, exact at 0 via `ℓ ≥ 0`, under by `c·w²/8` at the rating; same rows as `secant`; targets `c·f²`, which on IEEE 118 / 300 is 0.91–0.95× the AC loss) \| `mean_value` (secants lowered by `c·w²/6`: zero mean error per piece, error in `[−c·w²/6, +c·w²/12]`, below `c·f²` near the nodes; pieces always on the signed flow, no \|f\| proxy / chord / λ ladder, the loss bound `c·F²` the only upper limit; with `line_losses_secant_nodes = quadratic` = P2L); ⌈K/2⌉ secants per direction on the \|f\| proxy. All are stamped as `ℓ ≥` rows; since `ℓ` is minimized it equals the chosen PWL. Deprecated alias: `line_losses_lower_bound` (warning; both keys on one object is an error). `loss_segments` = K counts pieces over the whole signed range (K = 8 (4 per direction)). Per-line `Line.line_losses_pwl` overrides |
| `line_losses_tangent_points` | string | `midpoint` | Tangent points of `tangent_signed_flow` (only with `line_losses_pwl = tangent`), m = ⌈K/2⌉ per direction: `midpoint` (`F·(2k−K−1)/K`, error `c·(F/K)²`), `rating` (`±j·F/m`: exact at 0 and at F), `minimax` (`±j·F/(m+½)`: error `c·F²/(2m+1)²`). Per-line `Line.line_losses_tangent_points` overrides |
| `line_losses_secant_nodes` | string | `uniform` | Breakpoints of the `tangent_signed_flow` secant-family pieces (`line_losses_pwl = secant \| centered \| mean_value`), m = ⌈K/2⌉ per direction: `uniform` (`x_j = j·F/m`) or `quadratic` (`x_j = F·(j/m)²`, narrow pieces near zero flow; with `mean_value` the P2L layout). Per-line `Line.line_losses_secant_nodes` overrides |
| `line_direction_mode` | string | `off` | Radial-line flow-direction certificate. `off` (default) builds today's LP; `report` logs the classification of radial lines (bridges of the transport graph) as one-way `ab`/`ba`, dead-end or both; `structural` applies it: certified one-way lines lose their reverse columns and dead-end lines are not built; under `lindistflow` the reactive flow of radial lines is certified the same way on the buses' reactive-sign classes (Q one-way: `qflow` in [0, Qmax] or [−Qmax, 0], one reactive-loss piece; off under `ldf_ac_check = slp` / `ac_check = derate`). Lines in user constraints / line commitments stay untouched. Per-line `Line.flow_direction` overrides. Preview with `gtopt_check_topology --directions`. Also `--set model_options.line_direction_mode=structural` |
| `production_factor_mode` | string | `iterative` | How a `ReservoirProductionFactor` curve `pf(V)` enters the turbine conversion row. `iterative` (default): `update_lp` sets the coefficient `pf(V0)`, `V0 = (vini + vfin)/2` of the last solve; constant inside one LP (no head value). `stage_start`: the same with `V0 = vini`, the volume the stage starts with (PLP). `fixed`: the turbine's `production_factor`, the curve is ignored. `taylor`: first-order plane `gen ≤ pf(V0)·q + pf'(V0)·q0·(V − V0)` on the reservoir volume `V = (eini + efin)/2` (`q0` = last solved flow) plus the guard row `gen ≤ pf_max·q`; stored water gets the head value `pf'(V0)·q0` per hm³ and the SDDP cuts carry it through the state column. See formulation §5.10. |
| `seepage_mode` | string | `convex_hull` | Piecewise `ReservoirSeepage` formulation. `convex_hull` (default since 2026-12-06) is described below. `max_of_lines`: one row `q ≥ c_k + s_k·efin` per segment, the curve evaluated at the end-of-stage volume as the upper envelope of its lines; no per-stage volume floor, no state-dependent coefficients. `segment_at_start`: PLP form, the segment selected at the start-of-stage volume and frozen for the stage (one equality row; a negative constant is a per-stage floor). `convex_hull` (default): the convex hull of the curve over the stage's efin range (any curve shape; for a convex curve the same rows as `max_of_lines`, for a concave one `chord ≤ q ≤ curve`; fixed rows, SDDP-valid; the hull gaps are logged). `exact_mip`: `q = curve(efin)` with one binary per piece of the curve (monolithic only). `segment_at_start_hull`: `segment_at_start` on the first stage of each phase, `convex_hull` on its later stages (a one-phase monolithic run otherwise freezes the segment of the case `eini` for every stage). See [§ Filtration](formulation/mathematical-formulation.md#filtration-water-seepage). Also `--set model_options.seepage_mode=segment_at_start` |
| `seepage_mode_reservoirs` | array of uid \| name | all | Reservoirs that `seepage_mode` applies to: unset, `[]` or an entry `"all"` = every reservoir; any other reservoir keeps `max_of_lines`.  An entry that is not a reservoir is an input error.  See [Input Data §3.12](input-data.md#312-reservoir-seepage-formerly-filtration) |
| `network_model` | string | `dc` | Network power-flow model. `dc` (default) builds today's transport / DC power-flow LP; `lindistflow` adds squared bus voltages, reactive power, the voltage-drop rows, optimised taps and MVA polygons for radial distribution feeders and turns the DC angle rows off ([§5.6 bis](formulation/mathematical-formulation.md#56-bis-lindistflow-distribution-network)). |
| `mva_polygon_sides` | integer | `8` | Sides of the polygon approximating the line MVA circle under `lindistflow`; it circumscribes the circle (over-estimate ≤ 1/cos(π/n) − 1); `0` keeps only the active-power `tmax`. |
| `mva_polygon_inscribed` | bool | `false` | Inscribe the `lindistflow` MVA polygons (line, `Generator.smax`, `s_rating_pu`) in the circle: radius × cos(π/n), so √(P²+Q²) ≤ S holds exactly (costs up to 1 − cos(π/n) of the rating, 7.6 % at n = 8). `false` keeps the circumscribed polygon. |
| `ldf_radiality` | bool | `false` | Radiality under `lindistflow`: the in-service lines (switchable lines, built candidates, replaced lines) form a spanning forest rooted at the source buses (single-commodity-flow rows). |
| `ldf_loop_rows` | string | `"off"` | Loop (KVL) rows under `lindistflow` on meshed networks: `"auto"` imposes the linearised angle drop `θ_a − θ_b = (x·P − r·Q)/(V²·v0²) + φ` on the lines of every loop (none on a radial network), so the flow split around a loop follows the impedances. |
| `ldf_qflow_bound` | string | `"free"` | Bounds of the reactive-flow column `Line.qflow` under `lindistflow`: `"free"` (default, today's LP) or `"rating"`, `−S_Q ≤ Q ≤ S_Q` with `S_Q` the MVA polygon's extent along Q (the radius `S`, i.e. `smax` / direction rating / capacity upper bound times `ldf_rating_factor`, times `f(n) = max_k sin(2π(k+½)/n)/cos(π/n)`, the polygon's exact extent: 1 when 4 divides n, `1/cos(π/n)` for n ≡ 2 mod 4, in between for odd n).  The bound is implied by the polygon rows, so the optimum is unchanged; it removes free columns, which hurt barrier solvers.  A line with an unbounded or non-positive rating, or with no polygon (`mva_polygon_sides < 3`), keeps Q free. |
| `ldf_mesh_form` | string | `"angle"` | Form of the loop rows: `"angle"` (an angle column per meshed bus and block, one row per meshed line; disjunctive big-M per candidate / switchable line, the MIP form) or `"cycle"` (one row per fundamental cycle, no angle columns; exact only when every line in a loop is fixed: with candidate or switchable lines in loops it is a relaxation, so keep `"angle"` for MIPs). |
| `ldf_voltage_max` | real | unset | Mixed per-zone model under `lindistflow`: buses above this nominal voltage [kV] keep the DC model (angles, KVL rows), the others LinDistFlow; a line between the zones is a boundary branch (`Bus.network_model` overrides per bus).  Unset: every bus is LinDistFlow. |
| `ldf_boundary_q` | string | `"pf_band"` | Reactive power of the mixed-model boundary branches: `"pf_band"` (`−k_cap·p⁺ − k_e·p⁻ ≤ Q_in ≤ k_ind·p⁺ + k_e·p⁻`, p⁺ / p⁻ the import / export into the LinDistFlow zone, `k = tan(acos pf)`) or `"free"` (only the MVA polygon). See [§5.6 bis](formulation/mathematical-formulation.md#56-bis-lindistflow-distribution-network). |
| `ldf_boundary_pf` | real | `0.95` | Power factor of the boundary band (an assumption: set it from the grid code of the connection point). |
| `ldf_boundary_q_cost` | real | `0` | Cost of `\|Q\|` at the boundary branches [$/MVArh]. |
| `ldf_boundary_export_q` | string | `"free"` | Reactive power of a `pf_band` boundary branch while the zone exports (the band is a withdrawal requirement, e.g. NTSyCS 2026 Art. 5-18): `"free"` (export term `k_e = 100`, only the MVA polygon binds above 1 % of the rating) or `"band"` (`k_e = tan(acos ldf_boundary_pf)`, the symmetric band on export; with `ldf_boundary_export_guard = false` and directional flow columns this is the LP of 1.4.0).  Up to 1.4.0 a signed (lossless / `tangent_signed_flow`) boundary column could not export at all. |
| `ldf_boundary_pf_ind` | real | `ldf_boundary_pf` | Inductive power factor of the import band, `Q_in ≤ tan(acos pf)·p⁺` (NTSyCS < 30 kV: 0.93). |
| `ldf_boundary_pf_cap` | real | `ldf_boundary_pf` | Capacitive power factor of the import band, `−Q_in ≤ tan(acos pf)·p⁺` (NTSyCS < 30 kV: 0.96). |
| `ldf_boundary_export_guard` | bool | `true` | Import / export binary per boundary branch and block (`p⁺ ≤ R⁺·z`, `p⁻ ≤ R⁻·(1 − z)`, R the flow ratings) so the band is exact.  `false` keeps an LP, but the band is not convex and the LP relaxation can void it (p⁺ and p⁻ rise together); an unrated branch cannot be guarded and keeps the LP of 1.4.0 (no export on a signed column, with a warning). |
| `ldf_phase_model` | string | `"balanced"` | LinDistFlow phase model: `"balanced"` (default; the LP is unchanged) or `"coupled"` — three-phase LinDistFlow on a per-phase network: the drop row of each phase line adds `2·Re[Z_φψ·conj(S_ψ)·e^{j(θ_ψ−θ_φ)}]/V²` for the partner phases of `Line.ldf_mutual_*` (mutual impedance, neutral shift). See [design](design/three-phase-lindistflow.md) and [formulation §5.6 bis](formulation/mathematical-formulation.md#56-bis-lindistflow-distribution-network). |
| `ldf_big_m` | string | `"bounds"` | Big-M of the LinDistFlow replacement drop rows: `"bounds"` (from the voltage bounds) or `"circuit"`: while an alternative carries the section, the replaced line's row is off by at most that alternative's largest drop `S·√(k_r² + k_x²)/cos(π/n)`, and an unbuilt alternative's row by the largest drop of the other circuits (equal fixed taps only; assumes whole builds).  Under `ldf_radiality` it also bounds the fictitious flow per edge (exact on bridges). |
| `ldf_isolated_bus_mode` | string | `"drop"` | LinDistFlow buses with no electrical path to a voltage source (no bus with `reference_voltage` / `reference_theta`, no generator and no DC-zone bus in their island): `"drop"` keeps their active balance (load unserved through `demand_fail`, as an islanded bus of the DC model) but builds no `w` column, voltage bounds, reactive balance or voltage-drop rows for them, and warns once with the count and up to 10 names; `"keep"` (legacy) builds the full rows, which are infeasible when such a bus has `vmin_pu` and a shunt or a reactive load. |
| `ldf_q_loss_segments` | integer | `0` | Reactive series losses `r·Q²/V²` under `lindistflow`: this many secant segments of \|Q\| up to the line rating, half the loss at each end's active balance (0: off; the P part is `use_line_losses`). |
| `ldf_q_loss_guard` | boolean | `false` | With `ldf_q_loss_segments`: a direction binary per line and block so \|Q\| is exact (no fictitious two-way Q that inflates the losses at negative prices). |
| `ldf_radiality_form` | string | `"scf"` | Radiality rows with `ldf_radiality`: `"scf"` (single-commodity flow + edge count), `"st_scf"` (spanning-tree parent rows + directed SCF) or `"mcf_st"` (spanning tree + one commodity per bus). Unset under `reliability_mode = "radial_flow"`: `"st_scf"` |
| `reliability_mode` | string | `"none"` | Distribution reliability indices: `"none"` or `"radial_flow"` (EENS [MWh/yr], SAIDI [h/(cust·yr)], SAIFI [int./(cust·yr)] of the radial topology from the line `failure_rate`, `repair_time`, `switching_time` and the demand `customers`; needs `network_model = "lindistflow"`, `ldf_radiality` and exactly one `ReliabilityZone`, [input-data §3.43](input-data.md#343-reliability-zone)). |
| `reliability_upstream_form` | string | `"feeder_label"` | Upstream load of a section under `reliability_mode`: `"feeder_label"` (feeder totals propagated down the tree) or `"first_branch"` (Jooshaki et al. TSG 2020 path form, at most 10 000 paths; same indices). |
| `ldf_disjunction` | string | `"big_m"` | Replacement alternatives (`Line.replaces`) under `lindistflow`: `"big_m"` (each line's drop row relaxed by big-M when not in service) or `"hull"` (one exact drop row over the replaced line and its alternatives: the convex hull, a tighter LP bound).  The hull needs fixed, equal taps on the alternative and the replaced line; elsewhere, and for parallel candidates and switchable lines, big-M stays. |
| `ldf_tie_floor` | string | `"absolute"` | Floor of the LinDistFlow zero-impedance tie test (a line ties when \|R\|/V² and \|X\|/V² are both below it): `"absolute"` (`dc_line_reactance_threshold`) or `"level"` (per voltage level, `max(dc_line_reactance_threshold, tiny_reactance_rel_threshold × median \|Z\|/V²)` of the LinDistFlow lines of the level; the floors are logged) |
| `ldf_vmin_margin` | real | `0` | Margin [p.u.] added to every bus `vmin_pu` under `lindistflow`, to cover the LinDistFlow far-end optimism (no series losses in the drop). |
| `ldf_vmax_margin` | real | `0` | Margin [p.u.] subtracted from every bus `vmax_pu` under `lindistflow`, to cover the AC voltage rise LinDistFlow misses (the series-loss term). Calibrate it from the AC check of a first solve (`tools/der_vad_study.py --vmax-margin auto`). |
| `ldf_ac_check` | string | `off` | In-process AC power flow of the LinDistFlow solution: `off`, `report` (AC check: Bus `vac_sol`, Line `iac_sol`/`lossac_sol`, `ac_check_*.csv`), `slp` (sequential LP to AC agreement). Runs from ONE slack: on a case with several radial islands, each with its own reference bus, `report` checks the slack's island and warns how many buses it left unchecked, and `slp` stops with an error naming the slack and a bus off its island (1.4.0 fed the other islands' NaN AC terms into the LP).  Split such a case into one case per island. |
| `ldf_ac_method` | string | `auto` | AC power flow: `auto` (sweep, loop compensation when meshed, Newton fallback), `sweep`, `newton`. |
| `ldf_ac_tolerance` | real | `1e-10` | AC power-flow tolerance [p.u.]. |
| `ldf_ac_fractional` | string | `scale` | Fractional lines in the AC check: `scale` (admittance x built fraction) or `skip`. |
| `ldf_slp_iterations` | int | `8` | Max re-solves of `ldf_ac_check = slp`. |
| `ldf_use_smax` | bool | `false` | LinDistFlow: `Line.smax` as the MVA polygon radius, `Generator.smax` as a (P, Q) capability polygon. |
| `ldf_use_vset` | bool | `false` | LinDistFlow: fix the bus `w = vset²` of a generator with `vset`. |
| `ac_check` | string | `off` | AC validation of the DC dispatch (blocks of `ac_check_blocks`): `off`, `report`, `derate` (derate line limits by the AC Q flow, book the AC losses, re-solve). |
| `ac_check_slack` | string | `headroom` | AC mismatch participation: `single`, `headroom` (pmax − p), `pmax`. |
| `ac_check_q_limits` | bool | `true` | PV → PQ switching at the unit Q limits. |
| `ac_check_emit_operating_points` | bool | `false` | Write the AC operating point of every checked block for gtopt-stability: `ac_check_op_{bus,generator,demand,line,capacitor,meta}_s<scene>_p<phase>` (`output_format`), keyed by scenario / stage / block / planning uid, with the stage's network fingerprint (see docs/gtopt-stability-coherence.md). |
| `ac_check_shunt_control` | bool | `true` | Switch Capacitor steps within their vmin_pu/vmax_pu band. |
| `ac_check_shunt_dispatch` | string | `auto` | `auto`: a switched Capacitor with `integer_steps: false` is dispatched continuously, Q ∈ [0, capacity]·\|V\|² (a reactor: [−capacity, 0]), holding its bus at the band edge (vmin of a capacitor, vmax of a reactor) like an SVC and backing off to 0 inside the band; the other banks switch steps. `steps`: every bank switches `q_step` steps (the previous behaviour). Per-block Q in `ac_check_shunts_s*_p*.csv`. |
| `ac_check_tolerance` | real | `1e-8` | AC power-flow tolerance [MVA]. |
| `ac_check_threads` | int | `0` | Block pool threads: `0` = the LP solver pool's count and CPU factor (2 × physical cores, memory limit, CPU-load gate), `1` = sequential, `N` = N threads.  The results are bit-identical for any value. |
| `ac_check_chunk_mode` | string | `chunked` | Pool tasks of the blocks: `chunked` (`ac_check_chunk_size` blocks per task), `per_scene` (one task per (scenario, stage)), `per_block`.  The blocks of a task go by net load on one solver workspace.  Fixed by the case, so the results do not depend on the thread count. |
| `ac_check_chunk_size` | int | auto | Blocks per task of `chunked` (n = blocks of the (scenario, stage)); unset: K = max(⌈n / (4·threads)⌉, min(8, n)), about 4 tasks per pool thread.  The automatic K depends on the thread count; set it for results that are bit-identical across `ac_check_threads`. |
| `ac_check_warm_start` | string | `none` | Newton start: `none` (flat), `previous_iteration` (the same block of the previous derate check), `scenario` (the first scenario's same block), `neighbor_block` (the previous block of the task), `auto` (the first that exists).  A warm start that diverges, exceeds `ac_check_warm_max_iterations` or ends below 0.5 p.u. is redone flat. |
| `ac_check_warm_max_iterations` | int | `30` | Newton iterations after which a warm start is redone from a flat start. |
| `ac_check_vmin_floor` | real | `0.7` | A Newton solution with an energised bus below this \|V\| [p.u.] is a low-voltage branch (the lower power-flow solution of a loaded corridor): it is redone from the next, higher-voltage start (warm → DC → flat, shunt banks all in) and, when every start lands there, the block is AC-unsolvable, so it never feeds the derate, the loss targets or the voltage rows. `0` accepts it (the previous behaviour, which only redid warm starts below 0.5 p.u.). |
| `ac_check_cold_start` | string | `dc` (`ldf` with `ac_check_lindistflow = system`) | Newton start of a block without a warm start: `dc` (the DC power-flow angles, B'·θ = P on the island, with flat magnitudes and the PV setpoints), `flat` (θ = 0) or `ldf` (the DC angles on the LP's LinDistFlow magnitudes √w at the PQ buses of the LinDistFlow zone; then `dc`, then flat).  A DC start that fails (as a suspicious warm start) is redone flat.  The flat start diverges on large meshed networks with wide angle spreads (ACTIVSg10k: 0/24 blocks flat, 24/24 from DC). |
| `ac_check_validator` | string | `power_flow` | Who solves a checked block: `power_flow` (a Newton power flow at the LP dispatch: the AC check and the derate loop as described here) or `opf` (a per-block AC-OPF through the same block pool: its redispatch cost, binding limits and multipliers, the OPF point to re-linearise at and its infeasibility slack feed the loop).  `opf` is the minimal-redispatch AC-OPF with the `ac_opf_*` solver options (unit P/Q limits and bus \|V\| bands enforced, line ratings left to the derate).  The final validation of a plan is a power flow on every block (`ac_check_blocks = all`); it can also be `opf` on every block. |
| `ac_check_linear_solver` | string | `auto` | Sparse LU of the Newton Jacobian (also `ldf_ac_check`): `builtin`, `klu`, `eigen`, `superlu` (`gtopt --list-linear-solvers`; an unavailable one is an input error).  Only `builtin` is always built: `klu`, `superlu` and `eigen` are opt-in at configure time (`-DGTOPT_SPARSE_LU_KLU=ON`, `-DGTOPT_SPARSE_LU_SUPERLU=ON`, `-DGTOPT_SPARSE_LU_EIGEN=ON`; BUILDING.md).  `auto` = `builtin` at every size and thread count: see the rule below. |
| `ac_check_lu_pivot_mode` | string | `relative` | Pivot test of the `builtin` LU (also `ldf_ac_check`): `relative` = a pivot fails when `\|d_k\| <= 1e-12 · s_k`, `s_k` the largest entry of row k of the Jacobian and of the reduced row k of U (invariant under row scaling); `absolute` = `\|d_k\| <= 1e-12` (the behaviour before `relative`).  Both keep the gtopt-lu roundoff floor: a pivot with `\|d_k\| <= 1e3·eps·s_k` fails whatever the mode and tolerance.  A failing (or NaN / Inf) pivot takes the dense-LU fallback.  See the paragraph below |
| `ac_check_tie_mode` | string | `merge` | The lines the LP treats as zero-impedance ties (`tiny_reactance_mode = tie`, X = 0 or \|X/V²\| below the resolved tie floor; the one test `PlanningOptionsLP::classify_line_reactance`): `merge` joins their buses before the Newton solve, so the AC network is the LP's network, and reports each tie's AC flow from the bus balance of its two planning buses (`Line/op_line`, `p_ac`; `q_ac` NaN; a tie closing a loop of ties gets 0); `floor` stamps them with their own impedance, \|z\| floored at 1e-9 p.u. (the behaviour before: a near-singular Jacobian that diverges or stalls on large networks with many ties) |
| `ac_check_lindistflow` | string | `skip` | `ac_check` under `network_model = "lindistflow"`.  `skip` (default, the behaviour before): skipped with a warning; LinDistFlow has `ldf_ac_check`, which in the mixed model checks the LinDistFlow areas only, each from a reference bus.  `system`: one AC power flow per checked block over the whole network — the DC zone and the LinDistFlow zone together, with the boundary transformers.  P of every bus comes from the LP's balance rows (the lines' own terms removed, as for the DC model); the reactive load of a LinDistFlow bus is the LP's reactive balance (demand Q, PQ units' LP Q, shunts and line charging given back to the AC model), a DC-zone bus takes `qload` / `power_factor` as in the DC check; a transformer with an optimised tap (`tap_ratio_min`/`max`) is at its solved tap √(w_a/y).  Units with `vset` are PV buses in both zones.  Block selection, the slack, the pool and the outputs are those of `ac_check`; `derate` and `ac_check_calibrate` run as `report` (they act on the DC LP).  With `ldf_ac_check = slp` the SLP's booked loss corrections would be read as bus loads (warned): use `report` or `off` there.  No LP change. |
| `ac_check_slack_buses` | string | — | Comma-separated bus names / uids.  The slack of each AC island is the first listed bus in it (held at its unit's `vset`, else its `reference_voltage`, else 1 p.u.); an island without a listed bus takes the `reference_theta` bus, then the PV bus with the most capacity, then the bus with the most generation.  The log names each island's slack and why (`AC check: island of N bus(es): slack 'X' (reason)`). |
| `ac_check_voltage_control` | bool | `true` | Units with `Generator::vset` are PV buses (Q within `qmin`/`qmax`, else ±√(smax² − P²), switched to PQ at the limit with `ac_check_q_limits`).  `false` treats every unit as PQ: the no-voltage-control reference of a study. |
| `ac_check_pv_dispatched` | bool | `false` | A unit with `vset` holds its bus only when dispatched (P > 0); an offline unit is PQ at Q = 0.  Default `false`: every unit with a generation column in the block holds its bus (the behaviour before). |
| `ac_check_q_limits_retry` | bool | system: `true`, else `false` | With `ac_check_q_limits`: a power flow that fails with every PV bus at its set point is re-solved with the PV buses beyond their Q range at the best Newton iterate held at that limit (PQ), round after round.  A PV bus at the receiving end of a resistive line cannot hold its \|V\| and import its P whatever Q it injects; switching only after convergence (MATPOWER, pandapower; `false`) leaves such a flow without a solution.  Default on under `ac_check_lindistflow = system`, off otherwise (the behaviour before). |
| `ac_check_lu_growth_limit` | number | `1e8` | Element-growth check of the `builtin` LU: `max\|U\| > limit · max\|J\|` takes the dense-LU fallback (catches Wilkinson-type growth).  `0` = off, else >= 1.  Every builtin pivot test also has an always-on roundoff floor, \|d_k\| <= 1e3·eps·s_k (`absolute` mode included), so no option combination reproduces the builtin of 1.4.0 and earlier exactly |
| `ac_check_lu_threshold_fallback` | bool | `true` | A static-order failure of the `builtin` LU (tiny pivot, growth) re-pivots the Jacobian with threshold pivoting (`sparse_lu::Options::threshold_fallback`, btf_amd, u = 0.1) before the dense-LU fallback (also `ldf_ac_check`).  `false` = straight to the dense LU, the behaviour in 1.4.0 and earlier |
| `ac_check_base_mva` | real | `100` | Base [MVA] of per-unit line impedances (lines without a voltage). |
| `f_base` | real | unset | Nominal system frequency [Hz] published in the operating-point hand-off (column `f_base` of `ac_check_op_meta_*`), so gtopt-stability does not fall back to its built-in default. Unset or `0` = not fixed (the emitted value is NaN). |
| `ac_check_iterations` | int | `5` | Max re-solves of `ac_check = derate`. |
| `ac_check_derate_tolerance` | real | `0.1` | `derate` stop: max limit / loss change [MW]. |
| `ac_check_derate_damping` | real | `0.5` | `derate` step after the first iteration in (0, 1]; halved while the change grows. |
| `ac_check_derate_strategy` | string | `monotone` | `derate` with expansion: `monotone`, `free`, `freeze`, `capacity_cuts`. |
| `ac_check_derate_freeze_after` | int | `2` | Re-solves before `freeze` fixes the investment. |
| `ac_check_reactive_candidates` | bool | `false` | Size shunt support at the AC-infeasible blocks; writes `ac_check_capacitors_s*_p*.json`. |
| `ac_check_reactive_step` | real | `10` | Step [MVAr] of the reactive candidates. |
| `ac_check_reactive_candidate_model` | string | `switched` | Banks written to `ac_check_capacitors_*.json`: `switched` (continuous, band 0.95–1.05), `stepped` (integer `reactive_step` steps, the previous banks) or `fixed` (always in service). A bus above its `vmax_pu` (1.1 when unset) at a converged block gets a reactor (negative `q_step`, `ac_r_<bus>`). |
| `ac_check_reactive_candidates_pv` | bool | `true` | A PV bus whose units hit a Q limit (it lost its \|V\| control) is a reactive candidate site, like a PQ bus: a capacitor at qmax, a reactor at qmin, emitted switched (it widens the units' Q range). `false`: PQ buses only (the previous search). |
| `ac_check_reactive_invest` | bool | `ac_check_reoptimize_investment` | With `ac_check_voltage_rows`: a voltage row whose deficit stays positive (no reactive source with headroom; a unit at its Q limit counts as none) gets a switched reactive investment column at the row's bus with the largest \|∂\|V\|/∂Q\| (a capacitor for a row below the band, a reactor above), capacity in [0, 100·`ac_check_reactive_step`] MVAr at `ac_check_reactive_candidate_cost` $/MVAr-year (2000 when 0) over the stage's hours; a bank persists into the later stages (C_t ≥ C_{t−1}, each stage paying the annuity of the installed size, as Capacitor `capacost`); the support the reactive candidates size at an AC-infeasible block becomes such a column too, with that size (on top of what is built) as its floor; once the block has an AC solution the floor follows what its banks dispatch there, and goes when they dispatch nothing. A re-solved plan that loses AC-feasible blocks gets up to three iterations for their floors before the rollback, and the loop converges only with every block AC-feasible. The LP is re-solved (re-optimising the investments) until no row asks for a new site. Built sizes go to `ac_check_reactive_invest_s*_p*.csv`; dispatch to `ac_check_shunts_s*_p*.csv`. |
| `ac_check_reactive_candidate_cost` | real | `0` | > 0: the emitted banks are expansion candidates (capacity 0, `expcap` = the sized MVAr, `expmod` 1) at this `annual_capcost` [$/MVAr-year]; 0 installs them at the sized MVAr. |
| `ac_check_loss_update` | string | `constant` | `derate` loss booking: `constant`, `tangent` (iterative loss factors at the LP flow) or `loss_factors` (the marginal loss factors 2 r \|P\| t²/\|V\|² of the AC point, less the LP's own R f² slope: the V² correction of DCOPF-L, Eldridge et al. 2018; `cases/ac_lmp_ieee300`). |
| `ac_check_mva_update` | string | `constant` | `derate` limit of an overloaded expandable line: `constant` (the capacity rows C − f ≥ δ, δ = C\* − √(C\*² − Q²) at the built C\*) or `tangent` (the first-order MVA row a·C − f ≥ Q²/P_max at the AC reactive flow Q, a = C\*/P_max = dP_max/dC: an upgrade relieves P by a MW per MVA, so the row's dual prices the MVA rating; needs in-place coefficient updates). |
| `ac_check_voltage_rows` | boolean | `false` | `derate`: lazy linear voltage rows at the PQ buses whose AC \|V\| left their band (`vmin_pu` / `vmax_pu`): \|V_i⁰\| + Σ_j ∂\|V_i\|/∂P_j·ΔP_j + ∂\|V_i\|/∂Q_j·ΔQ_j ∈ [vmin, vmax], the sensitivities one row of the inverse Newton Jacobian at the AC point (`acpf::voltage_sensitivities`; Yang et al., TPWRS 33(2), 2018), over the units' and demands' P (a demand's Q follows its P at qload / lmax or its power factor, a PQ unit's at its power factor) and the capacitor capacity columns (Q at 1 p.u.).  The rows are hard: an LP they make infeasible is rolled back to the last plan.  A flagged bus keeps a row, re-linearised at every AC point (the previous one released).  The duals price voltage support: a capacitor candidate earns ∂\|V\|/∂Q × the row dual. |
| `ac_check_voltage_row_cost` | number | `0` | `voltage_rows`: penalty of a voltage deficit [$/p.u.·h] × block duration.  `0`: hard rows (an LP they make infeasible is rolled back); `> 0`: each row gets a priced slack on both band edges (a deficit towards the band, an overshoot past its other edge, so a soft row never makes the LP infeasible), so a deficit no reactive source can close is reported (`voltage deficit … p.u.` in the derate log, `AcCheckStats::voltage_deficit`) and the loop does not claim convergence.  An AC-infeasible block made solvable by the reactive candidates (`ac_check_reactive_candidates`) gets its rows at that supported point, the support taken out of V⁰ (−Σ ∂\|V\|/∂Q · added), so the LP must procure it. A rollback whose restored LP is not optimal releases the voltage rows, then the derate bounds; it never errors while the original LP solves. |
| `ac_check_voltage_trust_region` | number | `0` | `voltage_rows`: trust region [p.u.].  Each row asks for a voltage change of at most this much from the AC point per derate iteration, both ways: a bus far below `vmin` asks for `+tr` now and the rest at the next AC point.  The ∂\|V\|/∂Q linearisation loses accuracy far from its point, so a full step can overshoot and make the AC power flow diverge.  `0`: no limit. |
| `ac_check_reoptimize_investment` | bool | `false` | `derate` on a MIP: re-optimize the discrete (investment) decisions at every AC iteration.  By default the post-MIP polish leaves the plan fixed (the post-fix contract, see [solvers.md](solvers.md#mip-backends-the-post-fix-contract)) and the loop only re-dispatches.  With `true`, each re-solve first releases the plan (`unfix_mip`), re-solves the full MIP with the new AC rows, warm-started from the incumbent (MIP start, `repair`), then fixes it again for the duals.  Ignored with `ac_check_derate_strategy = freeze`. |
| `ac_check_max_mip_resolves` | integer | `40` | Cap on the MIP re-solves of `ac_check_reoptimize_investment`; later iterations keep the last plan fixed.  The derate log reports the count. |
| `ac_check_blocks` | string | `selected` | `selected`: only the representative blocks of `ac_check_block_selectors` (for iterating); `all`: every (scenario, stage, block), the **final validation**.  Iterate with the subset; run with `all` once before reporting results. |
| `ac_check_block_selectors` | string | `peak_net_demand,solar_peak,night` | Comma-separated: `peak_demand`, `peak_net_demand` (demand − VRE), `solar_peak` (PV, else VRE), `night` = `min_net_demand`, `min_demand`, `max_flow` (Σ \|f\|/rating), `hours`, `uids`.  From gtopt's own DC dispatch of the first solve; ties by block uid. |
| `ac_check_blocks_per_selector` | int | `1` | Top-k blocks of each selector. |
| `ac_check_selection_scope` | string | `stage` | Top-k per (scenario, stage), or `global` over the (scene, phase). |
| `ac_check_subset_apply` | string | `checked` | Reach of a derate found on the selected blocks: `checked` (only them), `stage` (the tightest Q/rating of a line to every block of its (scenario, stage)), `all` (to the whole horizon).  A tightening only; losses stay on the checked blocks. |
| `ac_check_block_hours` | string | — | Comma-separated hours of day (0–23) of the `hours` selector: the block start, cumulative duration from the stage start mod 24. |
| `ac_check_block_uids` | string | — | Comma-separated block uids of the `uids` selector. |
| `ac_opf_mode` | string | `off` | `off`; `validate` (minimal MW redispatch for AC feasibility), `redispatch` (cheapest AC-feasible move from the dispatch, `ac_opf_redispatch_premium` per MW moved), `cost` (economic AC-OPF).  Per selected block, after the AC check; outputs in `<output>/AcOpf/`.  See [docs/methods/ac-opf.md](methods/ac-opf.md). |
| `ac_opf_solver` | string | `slp` | `slp`: trust-region sequential LP on the `--solver` LP plugin (basis reuse, ℓ1 merit); `ipopt`: the NLP plugin `libgtopt_nlp_ipopt.so` (falls back to `slp` with a warning when missing). |
| `ac_opf_blocks` | string | `selected` | `selected`: the AC check's representative blocks (`ac_check_block_selectors`); `all`: every (scenario, stage, block). |
| `ac_opf_warm_start` | string | `automatic` | `none` (DC angles), `power_flow` (NR of the dispatch), `previous_iteration` (the same block's last AC-OPF, by uid), `scenario`, `neighbor_block`, `automatic` (the first that exists). |
| `ac_opf_nlp_linear_solver` | string | `auto` | Ipopt linear solver: `auto` (`spral` when built in, else `mumps`), `mumps`, `spral`, `ma27`, … |
| `ac_opf_tolerance` | real | `1e-6` | Mismatch / KKT tolerance [p.u. of 100 MVA]. |
| `ac_opf_max_iterations` | int | `300` | Max SLP iterations per block. |
| `ac_opf_nlp_max_iterations` | int | `3000` | Max Ipopt iterations per block (Ipopt `max_iter`). |
| `ac_opf_load_shed` | bool | `false` | Offer load shedding at `demand_fail_cost` (else infeasibility shows as P/Q slack).  When VOLL is absent or below 1 USD/MWh (`demand_fail_cost: 0`) shedding uses the 1 USD/MWh fallback price (one warning), so the shed columns exist instead of disappearing. |
| `ac_opf_redispatch_premium` | real | `1` | `redispatch`: cost [$/MWh] of each MW moved. |
| `ac_opf_vmin` | real | `0.9` | Bus |V| minimum [p.u.] where `Bus.vmin_pu` is unset. |
| `ac_opf_vmax` | real | `1.1` | Bus |V| maximum [p.u.] where `Bus.vmax_pu` is unset. |
| `ac_check_calibrate` | string | `off` | Calibrate the ReserveZone reactive / fault-level requirements from the AC check: `off`, `voltage` (virtual-SVC deficit, monotone), `strength` (Z-bus fault-level data), `both`. |
| `ac_check_calibrate_zones` | string | `reserve` | Zones when none has an explicit reactive requirement: `reserve` (the case's reserve zones, else one system-wide zone), `system`, `explicit`. |
| `ac_check_calibrate_margin` | real | `0` | Margin [MVAr] added to every calibrated reactive requirement. |
| `ac_check_calibrate_slack_q` | bool | `false` | Also raise the reactive requirement, at the zone's weakest bus, by the injection that brings a slack unit beyond its qmax back to it (only while every \|V\| is in band and the excess falls by ≥ 10 % per pass). |
| `contingency_mode` | string | `off` | Security-constrained dispatch, monolithic method only: `off` (LP and outputs untouched), `report` (post-solve DC check of the listed contingencies, no row added), `preventive` (lazy branch N-1 LODF rows and a warm re-solve until no violation; on a MIP the commitment is re-optimized with the rows) or `corrective` (post-outage redispatch C84–C87 bounded by spinning reserves + per-contingency DC angles).  See [Input Data §3.37 Contingency](input-data.md#337-contingency) |
| `contingency_auto` | string | `none` | Contingency list: `none` (only `contingency_array`), `lines` (also every AC branch, filtered by `contingency_min_kv`), `generators` (also every generator) or `all` (both); generator outages in `report` / `corrective` |
| `contingency_min_kv` | real [kV] | unset | `contingency_auto = lines`: only branches with `Line.voltage` at or above this value; unset = every branch |
| `contingency_phases` | string | `operational` | Phases screened under SDDP / cascade: `operational` or `all`.  Reserved: the check runs on the monolithic method only |
| `contingency_screening` | string | `lazy` | `lazy` (violated rows added round by round) or `full` (a row for every checked (contingency, monitored line, block) pair before the first re-solve; same optimum, for tests and small cases) |
| `contingency_rating` | string | `ste` | Post-contingency rating: `normal`, `lte` or `ste`; per line the fallback is ste → lte → normal limit.  `Contingency.rating` overrides |
| `contingency_penalty` | real [$/MWh] | unset | Soft-row price of a post-contingency overload; unset (or `0`) = hard rows.  `Contingency.penalty` overrides |
| `contingency_tolerance` | real [MW] | `0.1` | Overload above which a (contingency, monitored line, block) pair is a violation |
| `contingency_max_rows_per_round` | int | `5` | Rows added per block and round, worst first (one per monitored line); must be ≥ 1 |
| `contingency_max_rounds` | int | `20` | Re-solve cap of `preventive`; residual violations are reported when it is hit |
| `contingency_lodf_threshold` | real | `1e-4` | \|LODF\| below which the check skips a pair; added rows keep the exact factors |
| `contingency_islanding` | string | `skip` | A contingency that splits an island: `skip` (warn), `error`, or `shed` (`corrective` only: balance each island with its own reserves and price any deficit — and any surplus an island cannot absorb, free under `allow_oversupply` — at `demand_fail_cost`; with `contingency_corrective_minutes > 0` the immediate STE check of an islanding outage is skipped, with a warning) |
| `contingency_corrective_minutes` | real [min] | `0` | `corrective` redispatch window τ: `0` = reserve-only recourse under `contingency_rating` (Arroyo & Galiana 2005); `> 0` (NTSyCS Art. 5-30: `15`) enforces the immediate (`t = 0+`) STE rating and caps recourse by `Commitment.ramp_up` / `ramp_down` × min(block hours, τ/60) (tightest active Commitment), offline (cold) reserve by `Commitment.startup_ramp` |
| `contingency_post_rating` | string | unset | `corrective` rating after the recourse window (default `lte` when τ > 0, else `contingency_rating`); per line lte → normal fallback |
| `contingency_copy` | string | `angles` | `corrective` post-outage network copy: `angles` (sparse DC angle network per contingency) |
| `ldf_slp_tolerance` | real | `1e-4` | SLP stop: max \|V_LDF − V_AC\| [p.u.]. |
| `ldf_slp_obj_tolerance` | real | `1e-4` | SLP stop: relative objective change. |
| `ldf_slp_damping` | real | `1` | SLP under-relaxation of the AC terms in (0, 1]. |
| `ldf_slp_trust_region` | real | `0` | SLP trust region on every bus w [p.u.^2] (0 = off). |
| `ldf_slp_fix_integers` | bool | `true` | SLP: fix the integer columns at the first MIP solution (false re-solves the MIP). |
| `ldf_calibrate` | bool | `false` | SLP: re-fit the LinDistFlow drop coefficients per line and stage from the AC points (calibrated LinDistFlow). |
| `ldf_ac_slack` | string | `single` | Who takes the AC-minus-scheduled P mismatch (the extra losses): `single` (the reference bus: a radial feeder's substation), `headroom`, `pmax` or `marginal` (distributed over the units by pmax − p, by pmax, or over the block's marginal units; Newton). |
| `ldf_ac_threads` | int | `0` | Threads of the AC check (blocks solved in parallel; 0 = hardware). |
| `ldf_ac_block_stride` | int | `1` | AC-check every k-th block of each stage (1 = every block; > 1 only for quick runs). |
| `overload_slack_bound` | string | `thermal` | Upper bound of the line overload slack (`overload_penalty` band): `thermal` = `min(hard − normal, max_overload_ratio × normal)` (DLR: IEEE 738 emergency − normal rating), `ratio` = `max_overload_ratio × normal`, `unbounded` = no bound. Per-line `Line.overload_slack_bound` overrides |
| `max_overload_ratio` | number | `1.5` | Overload headroom as a fraction of the normal threshold (slack ≤ +150 %, flow ≤ 2.5 × normal). Per-line `Line.max_overload_ratio` overrides |
| `candidate_line_kvl_disjunctive` | bool | `false` | DC voltage law of candidate lines (no installed capacity + `expcap`/`expmod`): `false` keeps the plain KVL equality, which makes an UNBUILT candidate an angle tie (`θ_a = θ_b`) that also blocks any existing circuit in parallel with it (validation warns when candidate lines exist under Kirchhoff, unless you set it explicitly); `true` writes the disjunctive big-M form `\|−θ_a + θ_b + x·f + φ\| ≤ M·(1 − u)` (`u = capainst/C_max`, or a binary `kvlbuild` under `integer_expmod`), in both `kirchhoff_mode`s. `M` = `Line.kvl_big_m` or the shortest existing-line path bound. See [formulation §5.6](formulation/mathematical-formulation.md#candidate-line-kvl-new-corridors) |
| `kvl_big_m_mode` | string | `shortest_path` | Big-M of the disjunctive KVL rows of switchable `LineCommitment` lines and disjunctive candidates, both `kirchhoff_mode`s: `shortest_path` = `min(per_cycle, P_l)` with `P_l` the shortest path between the line ends over the always-on existing lines, edge length `\|x_τ\|·F + \|φ\|` (Binato, Pereira, Granville 2001; `per_cycle` value when no path exists); `per_cycle` = in `cycle_basis` `M_l = Σ_{e∈C, e≠l} \|x_τ,e\|·F_e + \|Σ ε φ\|` from the cycle's own flow bounds, in `node_angle` the angle span `2·θ_max + \|φ\|`; `global_theta` = legacy `2·θ_max·\|C\| + Σ \|φ\|` from the global `theta_max` (1e6-1e7 on a 118-bus case). `LineCommitment.kvl_big_m` / `Line.kvl_big_m` cap `M_l`. See [formulation §OTS](formulation/mathematical-formulation.md) |
| `power_scale_mode` | string | `off` | Per-area power base under `network_model = lindistflow`: `off` = every power column in MW; `area` = each LinDistFlow area (connected zone buses) gets the column scale `s_a = 1/median(\|kr\|+\|kx\|)` (power of two, clamped to [1e-4, 1e3]) on line P/Q flows, generation, load and battery flows, a boundary line `max(s_a, 1)`, and scalar bound sentinels above 100× the area load + generation are clamped. Exact change of variable: duals (LMPs) and outputs keep $/MWh and MW. See [distribution expansion](methods/distribution-expansion.md#numerics-per-area-power-base) |
| `expansion_capacity_bound_mode` | string | `by_voltage` | Finite bound of an expansion line with `capacity` unset and no finite expansion limit (`expmod` / `capmax` ≥ 1e20), used only where the formulation needs one: the `C_max` of the disjunctive candidate KVL and the loss range `F`.  `by_voltage` = 3·SIL at the line kV (`Line.voltage`, else the lower bus kV), else `default_expansion_capacity_bound`; `fixed` = `default_expansion_capacity_bound`; `off` = no bound.  The bound becomes the line's `capainst` upper bound and is warned once per line.  See [input data](input-data.md#unset-capacity-on-an-expansion-line) |
| `default_expansion_capacity_bound` | float | `5000` | Bound [MW] of `expansion_capacity_bound_mode = fixed`, and the no-kV fallback of `by_voltage` |
| `candidate_line_kvl_indicator` | string | `fraction` | Build indicator `u` of the disjunctive candidate KVL for **continuous** modules (`integer_expmod` lines always use a binary): `fraction` keeps a pure LP with `u = capainst/C_max`, so a partly built line relaxes its voltage law in proportion to the unbuilt fraction (an LP lower bound; gtopt warns once per case naming the continuous candidates that lie in a loop); `binary` adds the `kvlbuild` binary with `capainst ≤ C_max·u`, exact once built (makes the problem a MIP). See [formulation §5.6](formulation/mathematical-formulation.md#candidate-line-kvl-new-corridors) |
| `use_line_dlr` | bool | `true` | Global switch for the dynamic line rating: `false` ignores every `Line.dlr` block and the lines keep their static `tmax` (static-vs-DLR comparisons). DLR via critical spans (Matus et al. 2012, DOI [10.1109/TPWRD.2012.2185254](https://doi.org/10.1109/TPWRD.2012.2185254); Open access: [ResearchGate](https://www.researchgate.net/publication/254057820_Identification_of_Critical_Spans_for_Monitoring_Systems_in_Dynamic_Thermal_Rating), [PDF (Universidad de Chile)](https://www.cec.uchile.cl/~dsaez/wp-content/uploads/2011/09/06163401.pdf)) and IEEE Std 738-2012 ampacity. Also `--set model_options.use_line_dlr=false` |
| `dlr_limit_mode` | string | unset | How a `Line.dlr` rating combines with the static limits: `replace` = the DLR rating replaces `conductor_rating_*` (without one, `max_rating`/`min_rating`) and `tmax_normal_*`; `min` = `min(static, DLR rating)` in every block. Unset: `replace` on lines with a `conductor_rating_*`, `min` otherwise (historical `min(tmax, DLR)`). Flow, outage, equipment and security limits always apply. Per-line `Line.dlr.limit_mode` overrides |
| `scale_objective` | float | `1000` | Objective coefficient divisor, the same default for every method (monolithic, SDDP, cascade).  `1` turns the division off (the SDDP / cascade default from 2026-05 to 2026-11; lower basis kappa on some cut-heavy SDDP runs, same solution) |
| `scale_theta` | float | auto | Voltage-angle enlargement: θ_LP = scale_theta · θ (rad); auto = 1/(3·median(X/V²)); 1 = radians; 1000 = milliradians. `auto_scale = false` and unset ⇒ 1. Values < 1 shrink θ and log a warning (the meaning was inverted before 2026-11). A manual value always wins over auto (`theta_max` is still auto-computed); set it with `--set model_options.scale_theta=1000` or the converters' opt-in `--scale-theta FACTOR` (`plp2gtopt`, `plexos2gtopt`), which emit nothing by default |
| `demand_fail_cost` | float | `1000` | Penalty $/MWh for unserved demand (value of lost load) for every demand without its own `fcost`. `0` = unpenalized (freely sheddable) load; for non-sheddable load set `Demand.forced = true`. It is also the VOLL that prices the SDDP elastic slacks; when it is absent or below 1 USD/MWh they use the 1 USD/MWh fallback price, `max(1, demand_fail_cost)`, not a default of this option.  E.g. hard demand (`Demand.forced`) with `demand_fail_cost: 0`: the elastic slacks still need a price, so the 1 USD/MWh fallback applies (one validation warning; the demand is not affected). See [Unserved-demand cost](input-data.md#unserved-demand-cost-and-hard-demand) |
| `demand_fail_segments` | array | -- | Default stepwise curtailment curve `[{fraction, cost}, …]` (scalar costs) for demands with neither `fcost` nor `fail_segments`; takes precedence over `demand_fail_cost`. See input-data §3.3 |
| `battery_cost_eps` | float | `0` | 0 (off); 0.1 \$/MWh recommended to suppress simultaneous charge/discharge under negative prices.  \$/MWh on BOTH the charge and the discharge column of every Battery without its own `cost_eps` (block-duration weighted, like `loss_thermal_cost`). Simultaneous charge + discharge is unprofitable while the bus price stays above `−ε·(1+η_rt)/(1−η_rt)` (−0.95 \$/MWh at η_rt = 0.81). `0` is the model without the cost.  Under `battery_flow_mode = single` it prices \|p\| through one `throughput` column u ≥ ±p per block (+1 column, +2 rows, built only when > 0): charging to spill pays only below a bus price of −ε |
| `battery_annual_standing_loss` | float | `0.24` | Self-discharge [p.u./year] for every Battery whose `annual_standing_loss` is unset (2 %/month, Li-ion cell; linear hourly drain = value/8760). `0` restores the legacy lossless default. Explicit per-battery values win; Reservoir/other storage unaffected |
| `reserve_coupling` | string | `"warn"` | How `validate_planning` treats a ReserveZone requirement coupled to dispatch (endogenous load term, `flow_coef`, endogenous inertia, commitment inertia with a relaxed Commitment, line contingencies, `contingency_includes_reserve`): `"warn"`, `"error"` (reject the case) or `"off"`.  Such a coupling puts a $\beta\mu$ credit into the LMPs and can price buses negative (formulation §5.9) |
| `outage_reserve_mode` | string | `"none"` | Reserve reaction to `Generator.outage_fraction` (maintenance): `"none"` (the headroom rows follow the outage-scaled generation bounds; `urmax` / `drmax` untouched), `"proportional"` (`urmax` / `drmax` also scaled by `1 − f`: the unit offers reserve only for the share of the block it is in service) or `"exclude"` (no reserve in a block with `f > 0`; a `urmin` floor is clamped to 0). Inert without an outage schedule. CLI: `--set model_options.outage_reserve_mode=NAME` |
| `battery_power_envelope` | bool | `true` | Emit `p_charge/Pc_max + p_discharge/Pd_max ≤ 1` per block on every battery converter (`Converter/power_envelope`), cutting simultaneous full-power charge + discharge |
| `battery_energy_envelope` | bool | `false` | Emit the single-period convex-hull facets `a·e_{k−1} + η_in·Δ·p_charge ≤ emax` and `a·e_{k−1} − Δ·p_discharge/η_out ≥ emin` per battery block (`Battery/envelope_up`, `Battery/envelope_dn`; Elgersma et al. 2024).  Valid for every non-simultaneous schedule; removes simultaneous charge + discharge when one direction alone would overflow / underflow the store (formulation §5.7) |
| `battery_simultaneity_check` | bool | `true` | Post-solve report of battery blocks with `min(p_charge, p_discharge) > battery_simultaneity_tol`: warning with count, MWh cycled / burned and worst blocks, plus `Battery/simultaneous_sol` [MW] and `Battery/simultaneous_loss_sol` [MWh] for the flagged blocks.  Report-only |
| `battery_simultaneity_tol` | float | `1e-4` | Tolerance [MW] of `battery_simultaneity_check` |
| `battery_mode_binary` | bool | `false` | Single charge/discharge mode binary on every battery without its own `Battery.mode_binary`: one integer `z` per block, `p_discharge ≤ Pd·z`, `p_charge ≤ Pc·(1 − z)` (`Converter/mode_sol`, `mode_discharge_dual`, `mode_charge_dual`).  Batteries with `commitment`, a mode Commitment or a positive `pmin_*` keep their form.  Integer only where commitments are integer (formulation §5.7) |
| `battery_flow_mode` | string | `split` | Battery formulation: `split` (charge + discharge columns, SoC equality) or `single` (one signed flow in the bus balance, two SoC rows; exact at non-negative prices, may spill energy under negative prices; `battery_cost_eps` = ε > 0 stops the spill while prices stay ≥ −ε).  Per-battery `Battery.flow_mode` overrides.  Features `single` cannot represent are rejected by validation |
| `battery_spill_check` | string | `warn` | Post-solve energy-spill check of `single` batteries: `warn` (log count, worst block and bus LMP; write `Battery/spill_sol` [MWh]), `error` (also fail the run) or `off`; spills at a zero bus price are degenerate (no cost impact), logged at info level and never fail the run |
| `battery_spill_tol` | float | `1e-6` | Tolerance of `battery_spill_check`, relative to the block energy capacity `max(emax, 1 MWh)` |
| `demand_emin_mode` | string | `served` | Demand `emin` formulation: `served` (the floor acts on the served load, `Σ Δ·load + eshort ≥ emin` per stage or day, the shortfall priced at `ecost`, hard without `ecost`) or `lman` (the legacy PLP extra load `lman`, independent of `lmax`, rewarded at `ecost` with the fallback `fcost` → `demand_fail_cost`; when that is below 1 USD/MWh, e.g. `demand_fail_cost: 0` and no `ecost` / `fcost`, the emin uses the 1 USD/MWh fallback price, one warning, instead of being vacuous).  Per-demand `Demand.emin_mode` overrides; a demand with `emin_period` is `served`.  `plp2gtopt` emits `lman` |
| `reserve_shortage_cost` | float | -- | Penalty $/MWh for unserved reserve (formerly `reserve_fail_cost`) |
| `hydro_spill_cost` | float | -- | Default penalty $/m³ for unmet hydro rights (falls back to `0.0` when unset; formerly `hydro_fail_cost`). Overridden by per-element `fail_cost` |
| `hydro_use_value` | float | -- | Default benefit $/m³ for exercising hydro rights (falls back to `0.0` when unset). Overridden by per-element `use_value` |
| `spill_om_cost` | float | `1` | Spill O&M cost [\$/hm³] of each reservoir's own spill (gates, tunnel): added to its spill column, the drain of its junction and its `_ver` / `Vert_` / `type = "spill"` waterways (on top of any user cost), as `c × 0.0036` \$/(m³/s)·h per block (physical hm³, whatever the reservoir's `flow_conversion_rate` / volume unit). Capped per reservoir at `0.01 \$/MWh × E_chain / 0.0036` (`E_chain` = downstream production-factor sum, MW/(m³/s)) so its energy equivalent `c × 0.0036 / E_chain` stays below 0.01 \$/MWh; no cap when no plant is downstream. Per-reservoir `Reservoir.spill_om_cost` overrides (uncapped). `0` = off (byte-identical LP). Breaks spill-degenerate SDDP faces. Default from the defaults-file line `[model] spill-om-cost`. Cases written by the converters carry `0.1` (their `--spill-om-cost`, see [usage](usage.md#reservoir-spill-om-cost)) |
| `elastic_cost_model` | string | `penalty` | Weighting of the SDDP elastic slacks between states.  Every elastic slack, in every elastic filter (forward filter, aperture feasibility cuts, chinneck) and in the elastic value cut (`sddp_options.aperture_failure_value = elastic`), is priced in money as energy valued at VOLL: `demand_fail_cost`, or the 1 USD/MWh fallback price when VOLL is absent or below 1 USD/MWh (e.g. hard demand with `demand_fail_cost: 0`; one validation warning; the demand itself is unchanged) × `energy_equivalent_factor` × cost_factor(probability, discount) per physical unit (÷ `scale_objective` × col_scale on the raw LP), the same units as every other objective coefficient.  `energy` = per-state price, α-blended with the uniform price by `sddp_options.elastic_energy_alpha`; `penalty` (default) = the uniform price `b` × VOLL × cost_factor on every state (b = `elastic_base_cost`, default the mean energy factor of the phase's states).  A state without an energy factor takes the phase's mean energy price (warned once).  Phase-1 cuts are homogeneous in the price, so their rows are unchanged; the elastic value cut changes.  `elastic_mode = state_repair` / `farkas_recursive` use the same money scale (z slacks too); their cuts are divided by κ, so under `penalty` they equal the PLP / Füllner–Rebennack unit-price cuts |
| `demand_fail_rhs_shift` | bool | `false` | Write unserved demand as `load − lmax ∈ [−lmax, 0]` and move the `fail_cost·lmax` baseline into the bus-balance / capacity right-hand sides instead of the objective constant (same optimum, no large constant). Legacy alias `demand_option_c` |
| `allow_oversupply` | bool | `false` | Relax the bus balance to `≥` (free disposal of surplus energy): over-supplied buses price at 0 instead of negative. Changes the reported LMPs |
| `strict_storage_emin` | bool | `true` | Enforce the per-stage reservoir `emin` as a hard bound on the stage-start and stage-end volumes; `false` = PLP style (only the energy balance, SDDP keeps the trajectory above `emin`) |
| `use_water_travel_time` | bool | `false` | Apply the water travel times of the hydro links (`Waterway` / `Turbine` / `FlowRight` `travel_*`, `Reservoir.spill_travel_*`; lag / buffer routing) in `method = monolithic` solves; periodic stages under `sddp` / `cascade` need `periodic_water_travel = true` as well. **Off by default: the travel times are unvalidated (own calculations only).** `false` keeps every link instantaneous: the travel-time data stays in the case but the LP is unchanged. The load-duration (non-periodic) stages of `sddp` / `cascade` are always instantaneous (one info line; validation warns when the option has no effect at all) |
| `periodic_water_travel` | bool | `false` | Read with `use_water_travel_time = true`. `true`: on a periodic stage (`Stage.periodic`, default `period_hours` set; block sampling) the delay wraps around the period inside the stage — the arrival of block b is the release `τ` real hours earlier modulo the period, `τ ≥` period folds — exact for the steady periodic regime, no in-transit state, so it applies under `sddp` / `cascade` too. **Off by default: unvalidated, own calculations only.** `false` = the earlier rules: a periodic stage is routed as a chronological one in `monolithic` (chained, `initial_transit_flow`, transit state) and not at all under `sddp` / `cascade` |
| `use_flow_ramp` | bool | `true` | Build the hydro `flow_ramp` rows (`Waterway` / `Turbine` ramp rates and daily band) on chronological stages. `false` keeps the data in the case but builds no row (the LP without ramps) |
| `regulation_ponds` | string | `off` | Regulation ponds of the hydro plants (`Turbine.regulation_*`): `off` keeps every plant run-of-river; `cyclic` turns each pond whose energy reaches `regulation_pond_min_mwh` into a cyclic storage (a Reservoir `<turbine>_pond` on the plant intake: volume balance, bounds and daily / weekly / stage close from the storage base). No cross-phase state, so it is valid under SDDP too |
| `regulation_pond_min_mwh` | number | `0.5` | Pond energy threshold [MWh] of `regulation_ponds = cyclic`; smaller ponds stay run-of-river |
| `emin_ramp` | string | `"none"` | Default `Reservoir.emin_ramp`: `none` or `from_eini`. With `strict_storage_emin`, a reservoir starting below `emin` gets the deliverable hard floor `min(emin, ramp level from eini)` (no penalty); see [emin ramp](formulation/mathematical-formulation.md#emin-ramp-from-eini) |
| `periodic_storage` | bool | `false` | Storages on periodic stages (`Stage.periodic`, default `period_hours` set or point sampling): `daily_cycle` storages start each typical period free and close on themselves; state storages run one real cycle and move by `n · Δ_cycle` (`n = duration / period_hours`); a `VolumeRight` keeps its balance over the whole stage. `false` keeps the legacy chain / stretched balance |
| `auto_relax_unchargeable_close` | bool | `false` | A battery stage that cannot meet `efin == eini` for lack of charging (charge capability `min(pmax_charge, co-located source pmax)` 0 on every block, or a full start: none in the trailing blocks with `eini` near `emax`) and `eini > 0` closes with `efin <= eini` (the equal close is infeasible there under a standing loss). Only where the battery gives no explicit `Battery.cycle_close` for the stage and its start level is pinned by `eini`; each relaxed (battery, stage) is logged. `false` keeps the equal close |
| `lp_reduction` | bool | `true` | Build a smaller LP, with every method and solver: skip provably-zero columns / rows at assembly (e.g. a generator with `pmax = pmin = 0`; one with a commitment only when it is out for the whole phase, or for a whole non-chronological stage; it is then off, and no shutdown cost is charged for a unit that was on before). With the monolithic method it also writes the rows of generator profiles and of turbines fed by a fixed `Flow` as column bounds, and builds no column where a profile is 0; the outputs keep the duals of those rows. CPLEX needs less memory and HiGHS is faster. `false` builds the full LP. CLI: `--lp-reduction`, `--no-lp-reduction` |
| `auto_scale` | bool | `true` | Automatic per-element scaling (reservoir energy, LNG energy, battery / storage energy, bus angle). `false` (CLI `--no-scale`) keeps raw physical units (debugging; much higher kappa) and disables the two switches below |
| `auto_scale_batteries` | bool | `true` | Battery energy auto-scale: `s = 10^ceil(log10(E/1000))` above 1000 MWh, `s = 10^floor(log10(E))` below 1 MWh, `s = 1` in between, clamped to [1e-3, 1e6]; `E` = `emax`, else `capacity`, else `capmax` (file-backed values are not read). An explicit `variable_scales` energy entry (per element or class-wide) wins. Only LP conditioning changes; solutions, duals, outputs and cuts stay physical. `false` = no battery scale (pre-2026-11 behaviour) |
| `auto_scale_storage` | bool | `true` | The same rule for ThermalStorage, HydrogenStorage, AmmoniaStorage and AllowancePool. Reservoirs and LNG terminals keep their own rule (above 1000 only) under `auto_scale` |
| `energy_scale_mode` | string | `energy` | Carrier scaling of the storage energy columns under `auto_scale`. `energy`: the power of ten `s` nearest to `1 / energy_equivalent_factor`, so one LP unit ≈ one MWh for every carrier (water at ~1000 MWh/hm³ → `s = 1e-3`, LNG at ~5 MWh/m³ → `s = 0.1`, batteries → 1); `band`: the size rules above, clamped so `energy_equivalent_factor × s` stays in [0.1, 100]; `magnitude`: the size rules only (pre-2026-12 behaviour). An explicit `variable_scales` entry wins; AllowancePool (no energy factor) keeps the size rule. After the scales are set, every storage whose effective factor `energy_equivalent_factor × s` is outside [0.1, 100] gets a warning. Inputs and outputs stay in physical units |
| `theta_max` | float | auto | Bound of the voltage-angle columns, `θ ∈ [−theta_max, theta_max]`. Auto: `Σ tmax·abs(x_τ)` over the lines (never caps a flow below `tmax`); `2π` when `auto_scale = false` |
| `dc_line_resistance_threshold` | float | `1e-7` | Per-unit floor `\|R/V²\|` below which a line is lossless (its loss model is dropped). `0` disables |
| `scale_loss_link` | float | auto | Row factor of the loss link row `loss − Σ loss_k·seg_k = 0`; auto = a power of 10 from `median(R/V²)`; `1` disables. Not used by `linear`, `piecewise_direct`, `none` |
| `loss_secant_segments` | int | `1` | `tangent_signed_flow` only: secant segments per line and block (with `loss_use_sos2`). Per-line `Line.loss_secant_segments` overrides |
| `loss_use_sos2` | bool | `false` | `tangent_signed_flow` only: SOS2 ordering of the secant segments (needs a solver with native SOS2 — CPLEX, Gurobi, SCIP — or `sos2_fallback: binary`). Per-line `Line.loss_use_sos2` overrides |
| `sos2_fallback` | string | `error` | SOS2 on a solver without native SOS2 (HiGHS, CBC, MindOpt): `error` = LP load fails with a clear message; `binary` = equivalent binary segment-selector encoding (a MIP); `binary_always` = binary encoding on every solver. See [solvers](solvers.md#sos2-special-ordered-sets) |
| `units_mode` | string | `strict` | Strictness of unit strings read from files (SI unit catalog `share/gtopt/units_catalog.json`): `strict` rejects unknown units, case-variants (`KWh`, `kwh`) and deprecated aliases; `lenient` accepts deprecated aliases (`$`, `hm³`, `tCO2`, …) with a warning and normalizes them. Case-variants are rejected in both modes. CLI: `--set model_options.units_mode=lenient` |
| `naming_dialect` | string | -- | Naming dialect to enforce (`gtopt`, `plp`, `sddp`, `plexos`, `pypsa`, `pandapower`; see `share/gtopt/naming_dialects.json`): warns on keys from another dialect and writes `planning.json` keys in that dialect. CLI: `--naming-dialect` |
| `lp_label_style` | string | `compact` | Render style of LP column / row labels: `compact` puts the element UID in the id segment (`line_flowp_307_1_1_111`, the labels of earlier versions, byte-identical); `extended` puts the ASCII-fied element name there (`[A-Za-z0-9_]` kept, every other byte → `_`, case kept: `line_flowp_Jadresic220_II___MonteMina220_1_1_111`); an element without a name keeps the UID. Only rendered labels change (`--lp-file`, `--lp-debug`); a run that renders none pays nothing. See [design](design/lp-extended-labels.md). CLI: `--lp-label-style` |
| `objective_mode` | string | `"cost"` | `"emissions"` minimises total emissions: generator dispatch cost coefficients (`gcost`, fuel, piecewise heat-rate segments) are zeroed and each emission source is charged at its zone weight `price_z / price_ref` (1 when unset); every other cost is read as tCO₂-eq of the reference zone (`emission_slack_zone`), so the objective and all duals are in tCO₂-eq. Emissions that the cost objective only reports (the LNG flare: CO₂ + 29.8 × CH₄ slip) are counted here, and the carrier purchase / conversion money costs (`GasSupply.cost`, `CarrierProcess.vcost`, `CarrierConverter.ocost`, LNG cargo / spot / reroute) count 0: fuels emit where they are burnt. Emission prices and caps are not model options; set `price`, `cap` and `cap_cost` on an `EmissionZone` (see [Emissions](emissions.md)). The former `emission_cost` / `emission_cap` options were removed |
| `emission_slack_zone` | string | auto | Reference `EmissionZone` of the emissions objective: unset = the only zone of a one-zone system; a zone name; `"none"` = absolute zone prices and segment fuel cost kept (the earlier objective) |
| `continuous_phases` | string | `"none"` | Phase-range expression controlling which phases run LP-relaxed (integers become continuous: expansion modules, commitments, and under `lindistflow` the discrete tap selectors, switched capacitor steps, switch status and radiality edges). Syntax: `"all"`, `"none"`, `"0"`, `"1,3:5,8:"`, `":3"`. Settable per cascade level |
| `skip_commitment` | bool | `false` | No commitment at all: no u/v/w variables, no C1/C3 logic, no ramp / min up-down / startup rows — and not even `Commitment.pmin` as a restored floor (that would drag the u-gating back in). Only `Generator.pmin` applies, exactly as if the element had no commitment (classic SDDP: thermal units dispatchable in [`Generator.pmin`, pmax]). Intended for long-term LP/SDDP levels ahead of a short UC MIP (gtopt-daily writes it on every LP cascade level and runs the week as a monolithic MIP with the commitment, `gtopt-daily run --stage all`). Caveat: reserves / inertia / PAMPL accessors that read commitment state find none in a skipped level; a user constraint with a `commitment(...)` term is not built at all there (a row without those terms would constrain the rest on its own, e.g. an inertia equality pinning its total), with one WARN per constraint in the run summary |
| `pricing_mode` | string | `"fixed"` | MIP only: which LP supplies the duals (nodal prices) after the MIP; the dispatch is the same in every mode. `"fixed"` = all integers fixed at the incumbent (the polish LP); `"relaxed"` = LP relaxation of the full MIP; `"fast_start"` (alias `"fast-start"`) = integers fixed except fast-start commitments, whose status is relaxed to [0, 1]. A non-optimal pricing LP falls back to `fixed` with a warning; every (scene, phase) is recorded in `pricing.csv`. CLI: `--pricing-mode`. See formulation §5.15 "Pricing" |
| `price_convention` | string | — | Market price convention preset: `"default"`, `"cl"` (Chile, CEN), `"pe"` (Peru, COES), `"bo"` (Bolivia, CNDC), `"pjm"`, `"nyiso"`, `"ercot"` (aliases `chile`, `peru`, `bolivia`). Supplies `pricing_mode` when that is unset (`pjm` / `nyiso`: `"fast_start"`, the others: `"fixed"`); an explicit `pricing_mode` wins. CLI: `--price-convention`. Sources and unsupported dimensions: [Market price conventions](market-price-conventions.md) |
| `transition_integrality` | string | `"auto"` | Integrality of the commitment startup / shutdown columns (v / w) on a MIP build: `"auto"` = binary (exact); `"continuous"` = always continuous in [0, 1] (not exact with start / stop ramps); `"binary"` = always binary; `"selective"` = continuous, and binary only for the units whose v / w enter a ramp, start-up tier, power-based, min-starts or user / PAMPL row or carry a negative cost (decided after the LP is assembled; same optimum as `"auto"`, v = w ties written as 0 / 0; CEN PCP 12 h: 3,984 instead of 10,344 binaries, HiGHS 2.5x faster). CLI: `--set model_options.transition_integrality=selective`. The status u is always integer; `relax`, `continuous_phases` and `--no-mip` relax u, v, w together. `Commitment.transition_integrality` overrides it per unit |
| `startup_tier_integrality` | string | `"continuous"` | Integrality of the commitment hot / warm / cold start selectors: `"continuous"` (the tier rows are totally unimodular once v / w are integral) or `"integer"`. Integer selectors are relaxed with u in `pricing_mode = "fast_start"`. `Commitment.startup_tier_integrality` overrides it per unit |
| `fast_start_max_hours` | float | `1` | Auto rule for `pricing_mode = "fast_start"`: a commitment without an explicit `fast_start` is fast-start when `min_up_time` (the longest one, with times by start type) and `min_down_time` are both ≤ this value [h] (unset = 0). Must be ≥ 0 |
| `risk_measure` | string | `"expected"` | **Social CVaR** — the planner's / regulator's risk measure of the scenario costs: `"expected"` (risk-neutral, LP byte-identical), `"cvar"` = (1 − λ)·E[C] + λ·(mean of the tail) or `"trim"` = (1 − λ)·E[C] + λ·(mean outside the tail), λ = `cvar_weight`, tail mass 1 − `cvar_alpha`, tail chosen by `risk_rank_by` / `risk_tail`. Investment is first-stage; only operating cost is risk-adjusted. Monolithic: single-phase only (end-of-horizon CVaR over the scenarios). **SDDP / cascade (experimental, `cvar` with `risk_rank_by = "cost"` only)**: the *nested* mean-CVaR — every backward cell weights its aperture cuts by ρ = (1 − λ)·E + λ·CVaR_α over its apertures; the LB is the risk-adjusted value, the forward UB the simulated expected cost (not a bound), so the run stops when the bounds named by `stationary_bound` stall (default: best simulated cost and LB) or at `max_iterations`, never on the gap; set once in the top-level `model_options` (see [SDDP §4.17](methods/sddp.md#417-risk-averse-sddp-nested-mean-cvar)). Monolithic: duals become risk-adjusted; `risk_measure.csv` holds the risk-adjusted scenario probabilities. Use it instead of a risk premium in `wacc`, never on top. The investor's (private) risk belongs in the ex-post evaluation, not here. See formulation §4.5 |
| `cvar_alpha` | float | `0.95` | Tail level α ∈ [0, 1): the tail is the (1 − α) share of probability mass. `cvar`: 0 = expectation, → 1 = worst scenario. `trim`: must be > 0 |
| `cvar_weight` | float | `0.5` | Weight λ ∈ [0, 1] of the tail term. 0 = expected cost; 1 = pure tail measure (`cvar` then gives the scenarios outside the tail zero weight and unpriced dispatch) |
| `risk_rank_by` | string | `"cost"` | How the tail is ranked: `"cost"` = endogenous system cost at the optimum (Rockafellar–Uryasev rows; only `cvar` with `risk_tail = "upper"` is convex and allowed); `"index"` = exogenous `Scenario.risk_index` (e.g. a hydrology index wet → dry, or a supply-risk metric), fixed risk-adjusted weights, no extra rows |
| `datacenter_priority` | string | `"below_public"` | Priority of `DataCenter` load against public demand. `"below_public"`: the LP values data-center energy below 0.9 × `demand_fail_cost` (token prices clipped to 0.9·`demand_fail_cost` / max `tokens_per_mwh`; firm-share and curtailment-budget rows soft at that price per MWh), so public demand is never curtailed while a data center is served. `"economic"`: token prices and firm rows as given — a data center may outbid public load. No effect without a `DataCenter`. See formulation §5.21 |
| `operating_map_mode` | string | unset | Global override of every `OperatingMap.formulation`: `fixed`, `indexed` or `modes` (CarrierProcess hosts), `fixed`, `iterative` or `taylor` (Turbine hosts; Pump: `fixed`, `iterative`); a formulation a host does not have is a load error. Unset = each map's own, else the default by its axis sources (all `schedule` → `indexed`, `choice` → `modes`, `attribute` → `iterative`). No effect without an `OperatingMap`. See formulation §5.22 |
| `process_max_modes` | integer | `8` | Largest number of hand-written `CarrierProcess` modes (`activity` … `activity_<n>`); a mode above it is an input error. A process that hosts an `OperatingMap` may have up to 4096 generated modes. Modes 1–8 have AMPL names (`activity`, `activity_2` … `activity_8`); higher modes write `activity_<m>_sol` only |
| `risk_tail` | string | `"upper"` | Side of the ranking that forms the tail: `"upper"` (highest cost / index) or `"lower"` (lowest index). With `"index"` the user decides which hydrologies are the supply risk (e.g. the dry tail) |
| `uc_formulation` | string | `"energy_block"` | Unit-commitment formulation: `"energy_block"` (block-average power) or `"power_based"` (power at block boundaries, trapezoid energy, start-up / shut-down trajectories; Morales-España et al.). `Commitment.uc_formulation` overrides it per unit. See [Unit Commitment §4.6](unit-commitment.md#46-power-based-formulation-uc_formulation--power_based) |
| `uc_nonchronological_data` | string | `"warn"` | How `validate_planning` treats a Commitment that carries inter-block data (`ramp_up` / `ramp_down`, `startup_ramp` / `shutdown_ramp`, non-zero `startup_cost` / `shutdown_cost` / `startup_wear_cost`, start tiers, `min_up_time` / `min_down_time`, `max_starts` / `min_starts`, `commitment_period`, `initial_power`) while a stage is not `chronological`: that stage builds the per-block formulation and ignores the data.  `"warn"`: one warning per run with the count and the first five commitments (and their fields); `"error"`: reject the case; `"ignore"`: silent.  It also covers LineCommitment, which builds no switching at all on a non-chronological stage (the line stays closed in every block): one more warning with the count and the first five LineCommitments.  CLI: `--set model_options.uc_nonchronological_data=error` |
| `ramp_formula` | string | `"backward"` | Ramp discretisation: `"backward"` (interval slope; on point stages the step is the node spacing `t_k − t_{k−1}`) or `"central2"` (second-order node derivative; opt-in, not recommended, warns) |
| `ramp_wrap` | bool | `false` | `central2` only: wrap the first / last node around the period |
| `use_prohibited_zones` | bool | `true` | `Commitment.prohibited_zones` emitted on integer commitments (band binaries, band envelope and in-band reserve headroom rows).  `false` = every zone ignored (the LP before the field) |
| `commitment_cross_stage` | bool | `true` | Commitment status carried across consecutive stages of the same phase: the first period continues the previous stage's last one (no restart from `initial_status`), a boundary that is not a `commitment_breaks` hour is one cell (no start / stop there), min up / down and ramps look back; never across a phase.  `false` = per-stage restart (old LP) |
| `long_transition` | string | -- | Planning default of `Commitment.long_transition` (`"on"`, `"off"`, `"no_uc"`) for cyclic units whose min up / down time or start window exceeds the typical period. Unset: such undeclared units are a validation error |
| `battery_commitment_model` | string | `"converter"` | Expansion of `Battery.commitment = true`: `"converter"` = discharge Commitment `uc_<bat>_gen` + the Converter's per-block `u_charge` binary (legacy LP); `"commitment"` = two binary battery-mode Commitments `uc_<bat>_gen` / `uc_<bat>_dem`, so every Commitment option applies to both modes |
| `battery_commitment_synthetic` | bool | `false` | Legacy always-on battery commitment: synthesise the LP-relaxed, cost-free discharge Commitment `uc_<bat>_gen` (u ∈ [0, 1], `gen_upper` / `gen_lower` rows every block) for **every** bus-form battery. Default `false`: battery unit commitment is opt-in — a battery gets `uc_<bat>_gen` only with `Battery.commitment = true`, an explicit battery-mode Commitment, or this option. Use it for inputs whose user constraints reference `commitment("uc_<bat>_gen")` of plain batteries (PLEXOS *Units*; `plexos2gtopt` sets it when it emits such a reference). `method = monolithic` only: under `sddp` / `cascade` it is ignored with a warning. See formulation §5.8 *Charge / Discharge Rate Floors* |
| `commitment_breaks` | number[] | -- | Planning default of the daily (non-uniform) commitment grid: cell boundaries in hours of the day, [0, 24), strictly increasing (e.g. `[3.5, 7.5, 10.5, 14.5, 17.5, 23.5]`), for units without their own `commitment_breaks` / `commitment_period` / `commitment_grid` `"block"` / `"cells"`; `Stage.commitment_breaks` overrides it per stage. Nodes map by their clock time `Stage.start_hour + t`. See [Typical-week sampling §4c](methods/typical-week-sampling.md) |
| `transition_status_rows` | bool | -- | **Removed**: the rows `v ≤ u` / `w ≤ 1 − u` no longer exist (binary v / w make them redundant). Still parsed so old files load; a warning is logged and the value ignored |
| `storage_integration` | string | per type | Point-sampled stages only (`Stage.sampling = "point"`; block stages always use `block`): storage-balance time integration. `block` (alias `cc` / `clenshaw_curtis`: block weights, which are the Clenshaw–Curtis weights on a Chebyshev grid), `trapezoid`, `lg4` / `lg6` (banded Lagrange rules), `lg4_pos` / `lg6_pos` (same with non-negative weights). Resolution: element `storage_integration` → `reservoir_storage_integration` / `battery_storage_integration` → this value → `lg4_pos` (reservoirs) / `block` (other storages). See [Typical-week sampling](methods/typical-week-sampling.md) |
| `reservoir_storage_integration` | string | `"lg4_pos"` | Point-stage rule of reservoirs (see `storage_integration`) |
| `reservoir_spill_mode` | string | `"free"` | Default `Reservoir.spill_mode`: `free` (spill at any level), `overflow` (uncontrolled overflow spillway at `spill_crest`: LP hull, no cost) or `overflow_mip` (exact, binaries; monolithic only) |
| `reservoir_spill_profile` | string | `"auto"` | Default `Reservoir.spill_profile`: `auto` (one spill flow per non-chronological stage, as PLP; free by block on chronological stages, with `daily_cycle` or `cycle_window`, in regulation ponds, and when the usable volume cannot absorb the inflow changes between blocks), `uniform` or `free`. One flow per stage only applies to a reservoir with a state variable; without one the spill is always free by block. The overflow spill modes keep the drain per block |
| `reservoir_periodic_bounds` | string | `"last"` | Cycles of a periodic stage that hold the volume limits of a reservoir with a state variable (needs `periodic_storage`): `last` (the last cycle only), `first_last` or `none` (no cycle, as for blocks that are not chronological). The stage start and end always keep their limits. With `last` a reservoir that starts the stage full does not have to repeat on every day the release that makes room on the first one, which gives its water a negative value; the first cycle may leave the limits by its own swing inside the cycle. `first_last` has that effect, larger the longer the stage. `Reservoir.periodic_bounds` sets it per reservoir and per stage; gtopt has no rule by the length of the stage or the size of the reservoir, the converters write it (`plp2gtopt --typical-day-volume auto`). An overflow `spill_mode` reads the level of the same cycle (`none`: the stage end) |
| `storage_cap_margin` | float | `0` | Margin [hm³] over the volume cap of reservoirs and water rights inside a stage (at most 0.1 % of the cap; the stage-end cap of a reservoir stays exact), so that a full storage has one water value. With `0.01` the cuts of a full reservoir or right do not carry the value of overfilling it; `0` is off |
| `battery_storage_integration` | string | `"block"` | Point-stage rule of batteries and the hydrogen / thermal / ammonia storages (see `storage_integration`) |

**The sparse LU library.**  The builtin LU, the backend interface and the
Eigen backend are the library gtopt-lu (namespace `gtlu`, MIT OR
Apache-2.0, pinned in `CMakeLists.txt`; `<gtopt/sparse_lu.hpp>` gives its
types their gtopt names).  The KLU and SuperLU plugins and their loader
stay in gtopt.  The `test_sparse_lu_*` files named below and
`tools/get_lu_test_matrices.sh` are in the gtopt-lu repository (`test/`,
`tools/`); gtopt's own `test/source/test_sparse_lu.cpp` covers the
adapter, the plugin loader and every configured backend.

**`ac_check_linear_solver = auto`.**  The rule comes from the bake-off of
the four backends through the AC check's block loop (Newton from a flat
start, one cached `Symbolic` + `Numeric` per task, 168 hourly load levels,
1 / 4 / 8 / 16 threads; IEEE 118 and the synthetic Texas ACTIVSg2000).
Every backend gives the same Newton iterations and voltages within
1e-14 p.u. / 2e-13 rad, and TSan (instrumented KLU and SuperLU, 16
threads on one shared `Symbolic`) reports nothing.  `builtin` is chosen
because it is never slower end to end (ACTIVSg2000: 2.50 s builtin, 2.60 s
KLU, 7.4 s SuperLU, 9.2 s Eigen at 1 thread; 1.13 / 1.17 / 5.4 / 3.9 s at
16), it uses the least memory per thread (its index structure lives in the
shareable `Symbolic`: 0.72 MB numeric per thread vs 1.21 MB KLU, 1.7 MB
SuperLU, 12.9 MB Eigen on ACTIVSg2000), and it allocates nothing after
the first factor (Eigen and SuperLU allocate per call).  KLU refactors
1.75× faster in isolation (1.06 ms vs 1.86 ms on ACTIVSg2000) but the
Newton loop's assembly and mismatch dominate; choose it with
`ac_check_linear_solver = klu` where the factorisation is the bottleneck.
Because the builtin LU is never slower, the external backends are not
built by default: a build has them only when configured with
`-DGTOPT_SPARSE_LU_KLU=ON`, `-DGTOPT_SPARSE_LU_SUPERLU=ON` or
`-DGTOPT_SPARSE_LU_EIGEN=ON` (asking for one that is not built is an
input error that names the option).

**Builtin LU pivot test (`ac_check_lu_pivot_mode`,
`ac_check_lu_growth_limit`).**  The builtin LU never exchanges rows: it
eliminates in the minimum-degree order and only *judges* each pivot d_k.
`relative` (default) fails d_k when `|d_k| <= tol · s_k`, tol = 1e-12 and
`s_k = max(max_j |a_kj|, max_{j>k} |u_kj|)`, the largest entry of row k of
the Jacobian and of the reduced row k of U.  Both maxima are read while
the up-looking factorisation scatters and copies row k anyway, so the
test costs one `|·|` and `max` per entry of J and of L + U and no
memory.  It is invariant under row scaling (an equation written in MW
instead of p.u.), and it bounds `|u_kj / d_k| <= 1/tol`, so x_k is never
recovered from a cancellation of entries 10^12 times larger than the
pivot — the absolute test let a pivot of 1e-11 under off-diagonals of
1e6 through with an O(1) error at κ ≈ 1.  It is not invariant under
column scaling (no O(nnz) local test is; that needs equilibration).  A
NaN or Inf pivot fails in both modes, and in `relative` mode any NaN /
Inf in row k fails row k.  `ac_check_lu_growth_limit` (default 1e8)
fails the factor when `max|U| > limit · max|J|` (Wilkinson's 2^{n−1}
growth passes every single-pivot test); with `relative` it costs one
comparison per row, since the row maxima are already there, so it is on
by default.  A failed builtin factor is never an error: the Newton step
is solved by the dense LU with partial pivoting
(`NewtonWorkspace::dense_fallbacks`).  On IEEE 14 / 118 and ACTIVSg the
Jacobian pivots are of the order of their rows, so neither test fires
and the results do not change.  `absolute` with `ac_check_lu_growth_limit
= 0` comes closest to the builtin of 1.4.0 and earlier, but is not it:
a NaN / Inf pivot now fails, and the pinned gtopt-lu adds an always-on
roundoff floor to every pivot test (`|d_k| <= 1e3·eps·s_k` fails, s_k
the magnitude the test reads, in both modes and whatever the
tolerance), so a pivot left by cancellation is refused where the old
absolute test with a tiny tolerance factored on it.

**Transpose solve (`Numeric::solve_transpose`).**  The sparse LU API
solves A^T x = b on the factors of the last `factor` / `refactor`: the
transposed triangular sweeps (U^T, then L^T) with the row and column
permutations applied in reverse, O(nnz(L + U)), no new factor and no
allocation.  Backends: builtin, KLU (`klu_tsolve`), SuperLU (a
transposed supernodal sweep on the same workspace as `solve`); Eigen
returns `unavailable`.  The backend table gained the entry
(`Symbolic::Ops::solve_transpose`, `k_backend_abi` 2: a v1 plugin is
refused).  Used by condition estimators (Hager–Higham needs A^-T) and
adjoints (gtopt-stability `--newton-condest`).  Tests:
gtopt-lu `test/test_sparse_lu_transpose.cpp`.

**Iterative refinement (`Options::refine_max_iter`, `refine_tol`).**
`Numeric::solve(values, rhs)` and `solve_transpose(values, rhs)` refine
the solution on the factors in place, for every backend: at most
`refine_max_iter` corrections x += A^-1 (b − A x), each judged by the
componentwise backward error berr = max_i |r_i| / (|A||x| + |b|)_i
(Oettli–Prager; Arioli, Demmel and Duff 1989).  The loop stops when berr
<= `refine_tol` (default 4·eps, see below), when a correction does not halve berr, or
after `refine_max_iter`; a correction that does not lower berr is undone,
so the returned x never has a larger berr than the plain solve.  One step
in working precision gives componentwise stability when the factors are
not too bad (Skeel 1980): it repairs the element growth of the static
pivot order (berr ~ eps·growth) and, with `values` newer than the
factored matrix, it is a Richardson iteration on the new matrix.  Cost per
step: one O(nnz) residual and one solve; workspace 4·n doubles,
allocated on the first refined solve.  `NumericStats` reports the refined
solves, the steps, and the berr before and after of the last one.
`refine_max_iter = 0` (default) is off: the two-argument solves are the
plain ones bit for bit.  `sparse_lu::multiply` (A x, A^T x) and
`sparse_lu::backward_error` are public.  Tests:
gtopt-lu `test/test_sparse_lu_refine.cpp`.

**Static-pivot perturbation (`Options::pivot_perturbation`,
`perturbation_limit`, `caller_refines`).**  Builtin only (Li and Demmel,
SuperLU_DIST).  A finite pivot that fails the `relative` test
(`|d_k| <= tol · s_k`) is replaced by `copysign(sqrt(eps) · s_k, d_k)`,
s_k the row scale of that test, instead of failing the factor; at most
`perturbation_limit` (default 32) pivots per factor.  Past the cap, and
for a NaN / Inf pivot or an all-zero row (s_k = 0), the factor fails as
without the option, so a structurally rank-deficient matrix (an island
without a voltage former, a collapse point) is still reported.  The
factors are then those of A + E, E diagonal with |e_kk| <= sqrt(eps)·s_k:
the solves need a correction, so `analyze` rejects the option (status
`invalid`, the message says why) unless `refine_max_iter >= 1` or
`caller_refines` (the caller corrects every solve itself, e.g. FGMRES
preconditioned by these factors); it also needs `pivot_mode = relative`
and `pivot_tolerance < sqrt(eps)`.  `NumericStats::last_perturbations` /
`perturbations` count them.  Off by default: the factor of before.
Tests: gtopt-lu `test/test_sparse_lu_perturbation.cpp`.

**2x2 block pivots (`Options::block_pivot_starts`).**  Builtin only.
The caller declares pairs (k, k+1) of its static order (gtopt-stability:
each bus's Vr / Vi, a machine's delta / omega).  When the scalar pivot d_k
of a pair fails the `relative` test, row k+1 is eliminated by the rows
before k only and the 2x2 block B of rows k, k+1 becomes the pivot if
`|det B| > pivot_tolerance · s_k · s_{k+1}` (row scales of the relative
test, so the test stays row-scale invariant).  The block is factored with
partial pivoting inside it (the real form of the complex Y_kk pivot of
the classic network solvers, a local Bunch–Kaufman step); later rows
eliminate both columns at once.  A block that fails its test hands over
to the scalar remedies (perturbation if on, else the factor fails at k).
`analyze` puts the union of each pair's patterns into the symbolic
structure (a row that reaches k or k+1 reaches both), so the fill may
grow a little even when no block is ever used; the values do not change.
Requirements (`invalid` otherwise): increasing starts in [0, n − 2],
disjoint pairs, `pivot_mode = relative`.  `NumericStats::
last_block_pivots` / `block_pivots` count them.  Empty (default): off,
the LU of before.  Tests: gtopt-lu `test/test_sparse_lu_block_pivots.cpp`.

**Growth statistics (`NumericStats::last_growth`, `max_growth`,
`last_row_growth`).**  Every builtin factor reports its element growth
max|U| / max|A| (U with its diagonal; a 2x2 block counts its entries) and
the worst per-row ratio max(|d_k|, max_j |u_kj|) / max_j |a_kj| with its
row (row-scale invariant, as the relative pivot test).  They come from the
row maxima the pivot tests take anyway: no extra pass and no memory, so
they are always on when `pivot_mode = relative` or `growth_limit > 0`
(the defaults); otherwise -1.  A factor that fails its growth test still
reports the growth; one that fails a pivot first reports -1.  A per-column
maximum is not offered: the up-looking LU works by rows, and the column
maxima would need an n-vector updated on every U entry.  Tests:
gtopt-lu `test/test_sparse_lu_growth_stats.cpp`.

**Threshold pivoting (`Options::pivoting`, `ordering`, `threshold_u`;
1.5.0).**  Builtin only.  With `pivoting = threshold` the builtin LU no
longer needs a pivot order from the caller: it factors left-looking
(Gilbert–Peierls: per column a sparse triangular solve on the reach of
its pattern) and picks each pivot by the threshold rule of KLU /
UMFPACK: the preferred row (the diagonal, or the BTF matching) when
`|x_pref| >= threshold_u · max_i |x_i|` over the rows not yet pivoted,
else the largest.  `threshold_u` defaults to 0.1 (multipliers bounded by
10; KLU's 0.001 gave element growth 1e2–1e6 on the bake-off below, 0.1
kept it at 1–300).  The columns are pre-ordered by `ordering`:
`natural` (the caller's), `btf` (a maximum transversal and Tarjan's
strongly connected components: block upper-triangular, the matched row
preferred; an LP basis of m = 146,796 becomes 135,000–140,000 blocks,
the largest 500–2,500 columns), `btf_md` (`btf`, then an exact
minimum-degree order of the symmetrised pattern inside every block) or
`btf_amd` (default since gtopt-lu after 0.1.0: `btf`, then an
approximate minimum-degree order inside every block, Amestoy, Davis and
Duff 1996, as KLU does with AMD; 10-36x faster analysis on Jacobian-like
matrices, slightly more fill on nearly triangular LP bases).  The result is handed to the
static up-looking kernel in its row layout, so `refactor` keeps the
pivots of the last `factor` and costs what a static-order refactor
costs, with the same pivot and growth tests; when they fail, the next
`factor` re-pivots (the AC Newton step does that by itself).  The column
of an error is in the caller's order.  `NumericStats`:
`last_off_preferred`, `btf_blocks`, `btf_largest_block`.  Excludes
`pivot_perturbation` and `block_pivot_starts` (`invalid`).  Default
`static_order`: the LU of before.

**Threshold fallback (`Options::threshold_fallback`; 1.5.0).**  With the
static order, a factor that fails (`singular`, `tiny_pivot`, `growth`,
or a structurally zero diagonal at `analyze`) is redone with threshold
pivoting on the same matrix instead of failing; later refactors keep
those pivots and re-pivot inside the call when they no longer fit
(static order first).  It is still the builtin LU, never another
backend.  Off in the library (a failure is returned, as before); **on in
the AC check and `ldf_ac_check`** (`AcCheckConfig::lu_threshold_fallback`),
where the Newton step re-pivots the sparse Jacobian before it falls back
to the O(n³) dense LU.  On the caller's own order nothing changes
(identical fill, times and berr below); on a Jacobian with its columns
scrambled the static analysis fails at column 0 and the fallback factors
it.  `NumericStats::last_threshold_fallback`, `threshold_fallbacks`.

**Equilibration (`Options::scaling = max`; 1.5.0).**  Builtin, both
pivot strategies: rows and then columns scaled by powers of two so that
every row and column maximum lies in [1/2, 1) (LAPACK `dgeequb`),
recomputed by every factor and refactor and applied inside the kernels
and the solves.  Powers of two scale exactly: the static-order LU is
bit for bit the same (only the pivot tests see the scaled rows), so the
option matters for threshold pivoting, whose column test is not
row-scale invariant: on `[[1.1, 1.3e10], [0.7, 0.9]]` it moves the pivot
of column 0 to row 1 and lowers the backward error by more than three
orders of magnitude.  On the
LP bases and AC Jacobians it changed nothing that refinement did not
already give and made refactors 2–3x slower: default `none` (it is what
lets threshold pivoting factor the graded matrices of the bake-off).

**Diagnostics (1.5.0).**  `NumericStats::last_pivot_ratio` = min |d_k| /
max |d_k| of every builtin factor (KLU's rcond; free, always on).
`Numeric::condest(values)` estimates κ1(A) = ‖A‖1 ‖A⁻¹‖1 by Hager's
method as refined by Higham (LAPACK `dlacn2`): 2–5 solve / transpose
solve pairs, a lower bound within a factor 3 (exact on a diagonal), any
backend with a transpose solve; on demand only.  The backward error of
a solve and its refinement are the existing `refine_max_iter` path,
whose target `refine_tol` is now 4·eps (c measured: one correction
brought berr to 0.9–1.7 eps on every bake-off matrix with growth up
to 1e6; with a bare eps the
loop always tried a second step that could not halve a berr at the
rounding floor).

**`Status::invalid_value` (1.5.0).**  A NaN or Inf in the matrix values
is reported as `invalid_value` (with the row / column where it showed)
instead of `tiny_pivot`, in `relative` mode and whenever a growth limit
is set (the row maxima read every value anyway), and always with
threshold pivoting; the fallback does not try to repair it.  A NaN or
Inf made by the elimination itself (an overflow) is still `tiny_pivot`.
`absolute` mode without a growth limit reads no row maxima and keeps its
behaviour (a non-finite pivot is `tiny_pivot`, one off the pivots
propagates to the solution).

**Bake-off (1.5.0).**  `lu_stab_bench` (offline, not part of the tree),
Release `-O3 -g`, g++-15, one thread, best of 5, on a shared host under
load (absolute times are inflated; the ratios hold).  berr is the
componentwise backward error of one solve, `+ref` after refinement
(`refine_max_iter = 3`).  Fill = nnz(L + U) with the diagonal once (KLU:
plus its off-diagonal blocks).

| Matrix (n) | Config | Factor s | Refactor s | Fill | Growth | berr | +ref |
|---|---|---|---|---|---|---|---|
| cuOpt B_1 natural (146,796) | static | fails (singular col 0) | | | | | |
| | static + fallback (btf_md) | 0.033 | 0.0026 | 272k | 1 | 5e-12 | 2.2e-16 |
| | threshold natural u=0.1 | 1.36 | 0.15 | 5.2M | 2 | 1e-7 | 2.2e-16 |
| | threshold btf u=0.1 | 0.087 | 0.0026 | 288k | 1.0 | 4e-13 | 2.2e-16 |
| | threshold btf_md u=0.1 | 0.022 | 0.0026 | 272k | 1 | 5e-12 | 2.2e-16 |
| | threshold btf_md u=0.001 | 0.021 | 0.0024 | 266k | 57 | 2e-11 | 2.2e-16 |
| | KLU tol 0.001 | 0.0075 | 0.0034 | 256k | 1.4e4 | 1e-11 | 2.2e-16 |
| | KLU tol 0.1 | 0.016 | 0.012 | 260k | 38 | 2e-12 | 2.2e-16 |
| cuOpt B_1 own order | static | 0.014 | 0.0030 | 261k | 2 | 8e-13 | 2.1e-16 |
| | static + fallback | 0.0043 | 0.0025 | 261k | 2 | 8e-13 | 2.1e-16 |
| | KLU tol 0.001 | 0.0084 | 0.0030 | 256k | 3.3e5 | 4e-11 | 2.1e-16 |
| AC Jacobian 2,025 buses own MD order (3,759) | static | 0.0059 | 0.0054 | 193k | 1 | 9e-16 | 2.7e-16 |
| | threshold btf | 0.25 | 0.12 | 885k | 1.0 | 2e-15 | 2.7e-16 |
| | threshold btf_md | 0.020 | 0.0052 | 187k | 1.0 | 8e-16 | 2.6e-16 |
| | KLU tol 0.001 | 0.015 | 0.0074 | 174k | 1.0 | 8e-16 | 2.8e-16 |
| same, columns scrambled | static | fails (singular col 0) | | | | | |
| | static + fallback (btf_md) | 0.22 | 0.098 | 852k | 80 | 7e-14 | 2.7e-16 |
| | threshold btf_md u=0.001 | 0.19 | 0.081 | 668k | 1.3e6 | 5e-10 | 2.6e-16 |
| | KLU tol 0.001 | 0.050 | 0.036 | 492k | 9e8 | 9e-8 | 3.0e-15 |
| | KLU tol 0.1 | 0.12 | 0.091 | 828k | 666 | 4e-13 | 3.0e-16 |
| AC 10,000 buses own order (18,569) | static | 0.083 | 0.081 | 1.38M | 1 | 1.5e-15 | 2.9e-16 |
| | threshold btf_md | 0.22 | 0.079 | 1.33M | 1.0 | 1.4e-15 | 3.1e-16 |
| | KLU tol 0.001 | 0.10 | 0.077 | 1.31M | 1.1 | 1.5e-15 | 3.7e-16 |
| same, columns scrambled | static + fallback (btf_md) | 153 | 61 | 32.8M | 266 | 7e-13 | 3.0e-16 |
| | threshold btf u=0.1 | 25 | 12 | 21.6M | 157 | 3e-13 | 2.8e-16 |
| | threshold btf u=0.001 | fails (growth) | | | | | |

Analysis times (not in the table): `btf_md` is a minimum degree on an
explicit elimination graph, 0.02 s on the LP bases, 0.06 s / 0.8 s on
the 2,025 / 10,000-bus Jacobians (KLU's AMD: 0.005 / 0.015 s); a
quotient-graph AMD of our own is the next step, and with it a column
order that survives off-diagonal pivots (the scrambled 10,000-bus
Jacobian shows that the symmetric order inside one big block is not
that: 33M fill).  Refinement takes every matrix to 0.9–1.7 eps in one
step (largest 3.0e-16 after refinement, 13.5 eps only for KLU 0.001 with
growth 9e8), which is where `refine_tol = 4·eps` comes from.  Scaling
(not shown) changed no berr after refinement and made refactors 2–3x
slower.

Synthetic matrices (n = 1,000, ~1 % dense): diagonally dominant and
near-singular to 1e-10, every configuration solves (btf_md: fill 191k vs
KLU 179k, berr after refinement eps).  Rows permuted: the static order
fails at column 0, the fallback solves (growth 147, KLU 0.1: 66).
Near-singular to 1e-14: the builtin refuses it (`tiny_pivot`,
`pivot_tolerance` 1e-12) where KLU, which only refuses exact zeros,
returns berr 2e-8.  Rows and columns graded over 1e-8 .. 1e8 (entries
over 1e32): the builtin refuses most configurations (`tiny_pivot`: the
relative test compares the pivot with the largest entry of its column
in U, which a row grading of 1e16 dwarfs); with `scaling = max`, `btf`
and `btf_md` factor it (growth 8, berr 2e-16 after refinement), KLU
factors all of them.  A refusal, never a wrong solution; a pivot test
that is invariant to row scaling is a follow-up.

Defaults chosen (stable first, then fastest): `threshold_u = 0.1`,
`ordering = btf_md` at the time of this bake-off (the pinned gtopt-lu
defaults to `btf_amd` since: same failures as `btf_md` on 792 real
matrices, 1.2–2.3x faster analysis + factor for 0.1–5 % more fill),
`scaling = none`, `threshold_retry_partial = true` (a threshold factor
failing with `tiny_pivot` or `growth` at u < 1 is retried once with
u = 1); `pivoting = static_order` stays
the default of the library (the callers' own orders are the fastest and
as accurate); `threshold_fallback` on in the AC check.  The test
`sparse LU adapter: the pinned gtopt-lu defaults` (test_sparse_lu.cpp)
pins these defaults: a repin that changes one of them fails it.

**Testing the builtin LU against external matrices.**  Besides the
generated cases of gtopt-lu `test/test_sparse_lu_builtin.cpp`, the test
`sparse LU builtin: SuiteSparse power matrices` runs the builtin on
power-network matrices of the SuiteSparse Matrix Collection (the
smallest TSOPF matrices with values, and the HB/bcspwr01–10 patterns
with seeded dominant and scaled B-matrix values).  They are not shipped
with gtopt-lu: its `tools/get_lu_test_matrices.sh` downloads them from
<https://sparse.tamu.edu> (Matrix Market format, a few MB) into
`$GTLU_TEST_MATRICES_DIR` (default `~/data/fuentes/suitesparse`), checks
their SHA-256 and writes `SOURCES.txt`.  The test runs only when
`GTLU_TEST_MATRICES_DIR` is exported and skips otherwise.  License of the
collection: CC-BY 4.0; cite T. A. Davis and Y. Hu, "The University of
Florida Sparse Matrix Collection", ACM TOMS 38(1), 2011,
<https://doi.org/10.1145/2049662.2049663>.

## SolverOptions Fields

The `solver_options` sub-object (also embedded in `monolithic_options`,
`sddp_options.forward_solver_options`, and `sddp_options.backward_solver_options`)
configures the LP backend.

A `solver_options` object read from JSON fills its omitted plain fields
with `algorithm = "barrier"`, `threads = 2`, `presolve = true`,
`log_level = 0`, `crossover = "auto"`, `max_fallbacks = 2` and
`scaling = "automatic"`; without any `solver_options` object the
backend chooses (`algorithm = "default"`, `threads = 0`).  The SDDP
forward / backward passes turn a remaining `"default"` algorithm into
`"barrier"` and `threads = 0` into `1`.

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `algorithm` | string | `"barrier"` | LP algorithm: `"default"` (backend choice), `"primal"`, `"dual"`, `"barrier"`, `"automatic"`.  JSON takes the name only (the old integer codes are not accepted).  `"automatic"` explicitly asks for the solver's own automatic method; unlike an unset algorithm it is not replaced by the backend default (barrier for CPLEX) or the SDDP pass default, and with CPLEX it is written after the `param_file`.  What it runs: CPLEX `LPMethod 0`, which for an LP with several threads is the concurrent race (dual simplex on 1 thread, barrier on N-2, primal on 1); the first to finish wins, the others are stopped.  It changes nothing in scaling or presolve, and the race spends threads that the winner does not use (on the VAD typical day dual simplex wins: 1.86k ticks vs 1.85k for `dual`, 2.72k for barrier + crossover).  HiGHS `solver = choose`, which with the default `solver_select_strategy = 0` means simplex only: no race.  Gurobi / MindOpt `Method = -1` (crossover / solution target as for barrier); cuOpt CONCURRENT (a barrier win returns the interior point, warned); CLP / CBC and SCIP have no automatic method and run their default (one INFO note).  In the fallback cycle a failed `automatic` solve continues with `dual`, like `default`; the SDDP forward crossover rules treat it like barrier (it may run barrier).  `mip_lp_algorithm = "automatic"` keeps the solver default |
| `threads` | int | `2` | Solver threads per LP (`0` = solver default; see above) |
| `presolve` | bool | `true` | Apply LP presolve before solving |
| `log_level` | int | `0` | Solver output verbosity (0 = none) |
| `log_mode` | string | `"nolog"` | Solver log-file policy: `"nolog"` or `"detailed"` (per-scene/phase/aperture file); the legacy numeric codes `0` / `1` are also accepted |
| `optimal_eps` | float | -- | Optimality (reduced-cost) tolerance, passed to the solver as given.  Unset: the solver parameter file's value if it sets one (e.g. `CPXPARAM_Simplex_Tolerances_Optimality` in `solvers/cplex.prm`), else `1e-6 / scale_objective` (clamped to [1e-9, 1e-1]) when `scale_objective != 1`, else the solver default.  cuOpt gets it as its dual tolerance on LPs; the relative gap it is asked for is never below 1e-6, which its barrier does not reach on large LPs (`relative_gap_tolerance` in `cuopt.cfg` changes it).  The value used and why is logged once |
| `feasible_eps` | float | -- | Feasibility tolerance (nullopt = solver default) |
| `barrier_eps` | float | -- | Barrier convergence tolerance (nullopt = solver default) |
| `mip_gap` | float | -- | MIP only: target relative optimality gap (unset = solver default; `0` turns the relative test off, e.g. to stop on `mip_gap_abs` alone; HiGHS `mip_rel_gap`, CPLEX `EPGAP`, CBC `ratioGap`, …) |
| `mip_gap_abs` | float | -- | MIP only: target absolute gap in physical objective units, $ (divided by `scale_objective` before it reaches the solver; unset = solver default). Unlike `mip_gap`, insensitive to a large constant in the objective (e.g. a future-cost term) |
| `integrality_tolerance` | float | -- | MIP only: how far from an integer a value may be and still count as integral (unset = solver default, 1e-5 on CPLEX / Gurobi).  A big-M row leaks `M ·` tolerance: with a `LineCommitment` or `candidate_line_kvl_disjunctive` the KVL `M` is `2 · theta_max`, so a closed line at `u = 1 − 1e-5` can break Kirchhoff by several MW; set `1e-9` on switching / transmission-expansion MIPs whose flows are checked by a power flow.  CPLEX `EPINT`, HiGHS `mip_feasibility_tolerance` (also its MIP row tolerance), Gurobi `IntFeasTol` (clamped to 1e-9); other plugins ignore it (use `param_file`).  CPLEX's fixed-LP dual pass re-solves at the rounded integers when the incumbent is off the lattice |
| `memory_emphasis` | bool | -- | Ask the backend for its memory-saving mode (CPLEX `MEMORYEMPHASIS`; other solvers ignore it). Unset leaves the solver default. Independent of `sddp_options.low_memory_mode`. Measured on plp_2y SDDP (CPLEX 22.1.1, one iteration, two runs each way, 2026-12-05): peak RSS 2.53-2.55 GiB with it vs 2.50-2.57 GiB without, instructions +0.3 %, same lower bound and a slightly different upper bound (another vertex of degenerate LPs): no gain under `low_memory_mode = compress`, where the solver's copy of each LP is short-lived, so it stays an opt-in for runs that keep LPs loaded |
| `time_limit` | float | -- | Wall-clock budget in seconds for the whole solve of one LP/MIP (0 = no limit): MIP-start stages and algorithm-fallback retries share it — each retry gets the remaining time and retries stop once < 1 s is left.  For a MIP with `mip_polish` on, min(5 % of the budget, 300 s) is reserved for the integer-fixed LP re-solve (the polish gets the remaining time, at least 10 s) |
| `mip_polish` | bool | `true` | MIP only.  After the MIP stops — optimal, or non-optimal at a time / node / solution / memory limit or abort while holding a feasible incumbent — fix every integer column at its incumbent value and re-solve the remaining LP (CPLEX: `CPXPROB_FIXEDMILP`).  The reported objective, primal and duals are those of the fixed LP, which is never worse than the incumbent.  Runs whether or not duals are written.  A limit stop stays non-optimal: the run still exits 1 and `solution.csv` reports status `5` / `limit_polished`; the log prints the incumbent and polished objectives.  If the fixed LP fails, the incumbent is kept and a warning is logged.  `false` reports the raw incumbent (and, on a limit stop, no duals) |
| `scaling` | string | `"auto_equilibrated"` | Internal solver scaling strategy: `"none"`, `"automatic"` (the solver's default scaling), `"aggressive"`, `"auto_equilibrated"`, `"auto_equilibrated_with_cuts"` (or the codes `0` / `1` / `2` / `3` / `4`).  Default (also when unset): `"auto_equilibrated"`, resolved per LP solve to `"none"` when gtopt equilibrated the LP (`lp_matrix_options.equilibration_method` not `none`), the method is `monolithic`, the LP has no cut rows and the solver gains from it: HiGHS dual / primal / default simplex (1.6-2.8x faster on CEN PCP and Santiago VAD, far fewer "possibly dual unbounded" rejections) and cuOpt PDLP (`pdlp_hyper_enable_curtis_reid_scaling = false`; converges where Curtis-Reid on did not).  Everywhere else — SDDP / cascade passes (cut and `pin_scale` rows are not equilibrated), HiGHS barrier / MIP, CPLEX, Gurobi, MindOpt, CLP / CBC, SCIP, cuOpt dual simplex / barrier — it is the solver default, i.e. `"automatic"`.  An algorithm-fallback retry of an LP the auto mode set to `"none"` runs with `"automatic"`.  `"automatic"` restores the behaviour before the auto mode (gtopt 1.4.x).  `"auto_equilibrated_with_cuts"` (opt-in) is the same auto mode without the cut-row condition: a monolithic LP that carries boundary / hot-start cut rows (normalised by gtopt on their alpha pivot) still gets `"none"`; on cuOpt PDLP with the CEN PCP week and its boundary cuts it reached optimal in 24 s, against a 1e-3 relative gap after 1300 s with the default |
| `crossover` | string | `"auto"` | Barrier only. `"auto"`, `"primal"`, `"dual"`: cross over to a vertex (basis, vertex duals); `"none"`: keep the interior point (interior duals, no basis, the next solve starts cold). HiGHS has one crossover, so `primal` / `dual` act like `auto` there. The SDDP forward pass picks `none` itself when nothing needs its basis (see `docs/solvers.md`); an explicit value always wins. Applied per solve: a `none` solve does not leave later solves of the same LP without crossover; set `none` in every pass's options to keep it off everywhere |
| `barrier_solver` | string | `"auto"` | Which interior-point code runs `algorithm=barrier` (HiGHS only; other solvers ignore it). `"auto"` (default): HiPO in the monolithic method, IPX in SDDP and cascade, where HiPO stalled the forward pass of a small case with tied optima; `"hipo"`: HiPO (parallel; falls back to IPX when the HiGHS build has none); `"ipx"`: IPX (serial). Also selects the IPM a HiGHS MIP falls back to (`mip_ipm_solver`) |
| `hipo_engine` | string | `"auto"` | HiPO engine of a `barrier_solver: hipo` solve, LP or MIP (gtopt HiGHS fork only; other solvers ignore it, a HiGHS with one engine warns). `"auto"` (default): `adaptive`; `"v1"`: the HiPO of HiGHS 1.16.1; `"adaptive"`: the later one, which adapts its regularisation. On the relaxation of a 168 h unit-commitment week (1.16 M rows, 8 threads) `v1` stalls and finishes with IPX (745 s), `adaptive` converges (312 s). A `hipo_engine` line in the HiGHS options file wins over `auto`; an explicit value here wins over the file |
| `mip_lp_algorithm` | string | -- | MIP only: algorithm of the root LP relaxation, `"default"`, `"primal"`, `"dual"` or `"barrier"` (the `barrier_solver` IPM on HiGHS). Unset: the solver default (HiGHS `mip_lp_solver=choose`; CPLEX `StartAlgorithm` untouched). HiGHS `mip_lp_solver`, CPLEX `CPX_PARAM_STARTALG`; other solvers ignore it |
| `mip_polish_algorithm` | string | -- | MIP only: LP method of the fixed-integer polish / dual-recovery LP (`mip_polish`). `"barrier"`: cold barrier + crossover with presolve (the MIP-start verify LP's method); `"primal"` / `"dual"`: warm simplex off the incumbent basis (`CPXPROB_FIXEDMILP`, no presolve); `"default"`: the former warm primal at every size. Unset: barrier from 500 000 rows (`mip_polish_barrier_min_rows`), else warm. Other backends apply the method to the pinned LP; unset, HiGHS also uses barrier from 500 000 rows when `algorithm` is not set (HiGHS, 8 threads, a national week of 1.16 M rows: 112 s vs 879 s). Barrier also wins by a wide margin on that week with the commercial backends, while the warm simplex is faster on its 24 h and 12 h slices (211 k and 104 k rows). LMPs of dual-degenerate buses may move to another optimal dual vertex (24 h slice: 35 of 6024 bus-blocks, at most 3.6 USD/MWh) |
| `mip_polish_crossover` | string | -- | MIP only: crossover of the cold barrier fixed-integer LP (the `mip_polish` / dual-recovery LP after a MIP, and the fixed LP of a verified start whose MIP `mip_start.skip_proven` skips). Unset: such a barrier always crosses over (vertex duals). `"none"`: barrier without crossover, the interior optimum and its duals are published (no basis; duals of dual-degenerate rows may be an interior price between vertex duals; `force_barrier_crossover` is cleared for that solve). `"auto"` / `"primal"` / `"dual"`: cross over with that algorithm. Applies whenever the fixed LP runs cold by barrier: `mip_polish_algorithm` / its size rule, or the caller's `algorithm: barrier`; the CPLEX `CPXPROB_FIXEDMILP` barrier pass too (`SolutionType`). A warm simplex fixed LP is unaffected. On a national weekly UC (1.38 M rows) the crossover takes most of the fixed LP. CLI: `--set solver_options.mip_polish_crossover=none` |
| `kappa_mode` | string | compiled default | Basis condition number read after each solve: `"estimate"` (HiGHS Hager estimate, CPLEX `CPX_KAPPA`), `"exact"` (HiGHS exact, one FTRAN per row, very slow on large LPs; CPLEX `CPX_EXACT_KAPPA`; for verification and studies), `"off"` (kappa is neither queried nor printed: no solver call, no `kappa` / `max_kappa` columns in `solution.csv`, no kappa in logs, stats or high-kappa warnings). Gurobi: `Kappa` / `KappaExact`; MindOpt, SCIP, cuOpt, CLP and CBC have no kappa (CLP/CBC's dual error is not a condition number). Read once per solve. When unset: `$GTOPT_KAPPA_MODE`, else the compiled default (CMake `GTOPT_KAPPA_MODE_DEFAULT`; `auto` = `off` in release builds, `estimate` in Debug / CIFast; shown by `gtopt --version`). `run_gtopt --kappa-mode MODE` forwards it |
| `advanced_basis` | bool | `false` | Warm re-solve from the basis resident on the backend (simplex only: `primal` / `dual` from `algorithm`, primal for `default` / `barrier`).  CPLEX: `CPX_PARAM_ADVIND = 1` + `LPMETHOD`, applied after the parameter file; HiGHS: simplex, presolve and crossover off (see `cold_solve_without_basis`); Gurobi, MindOpt and CLP / CBC use their own warm-start settings.  On a backend without a basis it is a cold solve.  Set internally only (SDDP warm re-solves, root-basis cache, MIP start): a value in a case's `solver_options` or a per-pass block is dropped with a warning |
| `cold_solve_without_basis` | bool | `true` | HiGHS: when `advanced_basis` is requested but the LP holds no basis yet (first SDDP forward solve of a cell), solve cold with the normal settings (`algorithm`, `presolve`). `false` applies the warm settings anyway (simplex, presolve off), the behaviour before 2026-11, several times slower on the first solve of a cell |
| `deterministic_parallel` | bool | `false` | Reproducible multi-threaded solves. CPLEX: `true` sets `CPX_PARAM_PARALLELMODE` to deterministic, so the same LP, thread count and machine always give the same solution whatever the machine load; unset / `false` keeps opportunistic mode (faster, but on a degenerate LP the optimal basis, hence duals and reduced costs, can change from run to run under load). The e2e golden tests set it (`integration_test/cmake/run_gtopt.cmake`). Other solvers ignore it |
| `dual_pricing` | string | -- | Dual simplex pricing rule: `auto`, `dantzig`, `devex`, `steepest`. CPLEX `CPXPARAM_Simplex_DGradient` (0 / 1 / 5 / 2), HiGHS `simplex_dual_edge_weight_strategy` (-1 / 0 / 1 / 2); other solvers ignore it with one warning. Unset: no parameter written (the `param_file` / solver default stands). HiGHS exception: unset, a warm (advanced-basis) solve from a set basis skips the exact initial dual steepest edge weights (HiGHS-dse `dual_steepest_edge_initial_weights = 2`, else Devex); `auto` keeps them. Written after `param_file` and before the warm-start sibling, which still wins for the keys it lists. Only dual simplex reads it, so barrier solves are unaffected; for the SDDP aperture warm re-solves set it in `sddp_options.backward_solver_options`. Devex cut CPLEX ticks per warm aperture re-solve by 16-22 % on CEN 2y |
| `accept_optimal_infeas` | bool | `true` | CPLEX LP status `CPX_STAT_OPTIMAL_INFEAS` (5, "optimal with unscaled infeasibilities"). Unset / `true`: accepted as optimal with one warning per solve giving the max unscaled primal / dual infeasibility, no fallback re-solve. `false`: not optimal, so the `max_fallbacks` cycle re-solves and the cell fails when no attempt reaches OPTIMAL (the behaviour before this option). Other solvers ignore it |
| `reset_native_params` | bool | `true` | Reset the solver's native parameters to their defaults before every option apply, then apply `param_file` and the typed fields. One solver instance runs many solves (a MIP then its fixed-LP duals, SDDP passes, robust retries); without the reset a field an earlier bundle set and a later one leaves unset (MIP gap, time limit, barrier tolerance, scaling, memory emphasis, MIP root algorithm) stays in force. Screen output and an engaged robust solve are kept. `false`: the behaviour before this option (CPLEX reset only with a `param_file`). CPLEX `CPXsetdefaults`, HiGHS the options a bundle may leave unset; other solvers ignore it |
| `mip_heuristic_effort` | float | -- | MIP only, HiGHS only: share of the MIP effort spent in primal heuristics, 0–1 (HiGHS default 0.05; 0.5 under `monolithic_options.mip_start.inject.effort = repair` unless this is set). Other solvers ignore it (use `param_file`) |
| `mip_root_diving` | string | `"auto"` | MIP only, gtopt HiGHS fork `dse.8` or later (other solvers ignore it; a HiGHS without it warns when a dive is asked for): dive in the LP at the root node for a first solution. `"auto"` (default): the choice of the fork, no dive in `dse.8`; `"off"`: no dive; `"early"`: before the root cuts; `"late"`: after the other root heuristics. A `mip_heuristic_root_diving` line in the HiGHS options file wins over `auto`; an explicit value here wins over the file |
| `basis_lu` | string | `"auto"` | Sparse LU of the simplex basis, LP and MIP (gtopt HiGHS fork `dse.8` or later built with gtopt-lu; other solvers ignore it, a HiGHS without it warns when `gtlu` is asked for). `"auto"` (default): `gtlu` for an LP where available, `native` for a MIP and for the retries of an LP that failed; `"native"`: the LU of HiGHS; `"gtlu"`: gtopt-lu. Whole dual simplex solves over six seeds took 8 to 18 % fewer cycles with gtopt-lu on an SDDP phase, two stages of a two-year hydrothermal case and a unit commitment relaxation, about the same on two distribution LPs, and 2 % and 12 % more on two Netlib LPs. Where an LP has several optimal vertices the two may stop at different ones. A `simplex_lu_backend` line in the HiGHS options file wins over `auto`; an explicit value here wins over the file |
| `dse_carry_over` | bool | -- | HiGHS fork only (gtopt-community/HiGHS-dse): carry the dual steepest-edge weights of the resident basis across added rows / columns and identical-basis sets on warm dual re-solves, instead of recomputing them (`carry_over_dse_weights_when_adding_rows` / `_adding_cols` / `_when_setting_identical_basis`). The SDDP cut loop (add cut rows, warm dual re-solve) and the forward-pass coordinated seed are the target pattern; measured ~30-45 % fewer warm dual-simplex iterations on gtopt LP dumps (an internal design note). One flag sets all three fork options, written after `param_file` and before `highs_warmstart.opts`, which still wins for a key it lists. Unset: the fork default (off) stands. Upstream HiGHS and every other backend ignore it (CPLEX keeps DSE weights natively) |
| `mip_speed_profile` | bool | -- | MIP only, HiGHS fork only: the MIP `run()` uses the option set measured fastest on the CEN PCP unit-commitment MIP and restores the previous values after it: `ipm_cleanup_simplex_strategy` = 4, `ipm_cleanup_near_optimal_max_primal_infeasibility` = 1e3, `carry_over_dse_weights_when_adding_rows` / `_deleting_rows` / `_setting_identical_basis` = true. Each option only when the loaded libhighs has it (probed once per process). The root LP stays `mip_lp_algorithm` / `barrier_solver` (`barrier` + `hipo` for large MIPs). Upstream HiGHS and every other backend ignore it (docs/solvers.md, "MIP speed profile") |
| `max_fallbacks` | int | `2` | On non-optimal exit, cycle through barrier → dual → primal up to this many times. `0` disables fallback. Each cycle logs one WARN line with every attempt's algorithm and native solver status (code and name) and the outcome |
| `param_file` | string | -- | Backend-native parameter file (CPLEX `.prm`, …), read before the typed fields above, which win.  HiGHS applies a HiGHS options file to every LP and MIP solve: `param_file` itself when its name starts with `highs`, else the `highs.opts` sibling; options the linked HiGHS lacks are skipped with a warning (see [usage](usage.md#highs-options-file-highsopts)): with CPLEX a `.prm` `Preprocessing_Presolve` never takes effect (`presolve` is always written), nor `LPMethod` on any LP solve (an unset `algorithm` reaches CPLEX as `barrier`, monolithic and SDDP alike: the backend default); gtopt warns once about such lines (see [usage](usage.md#what-the-cplex-prm-controls-and-what-it-cannot)). A relative path is resolved against `input_directory` first (the case directory wins, so `"solvers/cplex.prm"` works when gtopt runs from an output directory); the working directory is only a fallback when the case has no such file.  The resolved path and which location supplied it are logged; a missing file is reported at WARN.  Unset: `<input_directory>/solvers/<solver>.prm` is used when it exists (auto-discovery).  Warm-start siblings in the same directory (`cplex_warmstart.prm`, `gurobi_warmstart.prm`, `mindopt_warmstart.prm`, `highs_warmstart.opts`) are applied last on advanced-basis solves; one that pins a simplex method (`CPXPARAM_LPMethod`, `Method`, `simplex_strategy`, `solver = ipm`) differing from the method the configured `algorithm` selects (dual for `dual`, primal otherwise) is reported at WARN at startup, per options bundle.  Entries that name files or servers (HiGHS `log_file`, `read_basis_file`, CPLEX `CPXPARAM_WorkDir`, Gurobi `LogFile`, ...) are dropped from case-supplied parameter files by default — files resolved against `input_directory` (including the auto-discovery) and warm-start siblings next to them; files outside `input_directory` (absolute paths, working-directory fallback) keep them, except under `--sandbox-root`, where every file the planning JSON names is case data.  `GTOPT_PLUGIN_TRUST=strict` drops them from every parameter file, `GTOPT_PLUGIN_TRUST=permissive` / `--solver-param-allowlist` keep them (see [security.md](security.md#solver-parameter-files)) |

## MonolithicOptions Fields

> **Boundary cuts**: configure them on the FutureCost element
> (`system.future_cost_array`, see
> [Input Data — Future Cost](input-data.md#326-future-cost)).  The
> `boundary_*` keys below are deprecated aliases, honoured only when
> `method` is `monolithic`.  The monolithic solver never reads
> `sddp_options`.

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `solve_mode` | string | `"monolithic"` | Solve mode: `"monolithic"` or `"sequential"` |
| `solver_options` | `SolverOptions` | -- | Per-method LP solver configuration |
| `boundary_cuts_file` | string | -- | Deprecated alias → `future_cost_array[].cuts_file` |
| `boundary_cuts_mode` | string | -- | Deprecated alias → `future_cost_array[].mode` |
| `boundary_cut_sharing_mode` | string | -- | Deprecated alias → `future_cost_array[].sharing` |
| `boundary_max_iterations` | int | -- | Deprecated alias → `future_cost_array[].iteration_limit` |
| `mip_start` | `MipStartOptions` | off | Feasible MIP starting point for unit-commitment MIPs (LP relaxation, rounding, propagation dive, repair, injection; `enabled`, `relax`, `round`, `domain_rules`, `dive`, `scip_repair`, `unserved_guard`, `unserved_check`, `inject`, `from_file`, `dump_file`, `seed_solution_file`, `skip_relaxation`, `root_basis_cache_file`, `root_basis_cache_refresh` (re-save after a warm run: rolling windows start from the previous basis), `root_basis_cache_algorithm` (`primal` default / `dual` on the loaded basis), `skip_proven`, `reuse_verify_basis`). CLI: `--mip-start`. See [Monolithic §4.5](methods/monolithic.md#45-mip-warm-start-pipeline-mip_start) |

### MipStartOptions (`monolithic_options.mip_start`)

Every field is optional; the defaults below apply at the point of use.
`--set monolithic_options.mip_start.<path>=<value>` reaches any of them.

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `enabled` | bool | `false` | Run the start pipeline (relaxation, candidate, repair, injection) |
| `relax.solver_options` | `SolverOptions` | -- | Solver options of the LP-relaxation solve only, overlaid on the monolithic ones.  Its `optimal_eps`, `feasible_eps` and `barrier_eps` do not reach the later LPs of the start (verify, polish, elastic) |
| `relax.check` | bool | `false` | Run the relaxation feasibility analysis even when `enabled` is off (diagnosis only) |
| `relax.report_saturated` | bool | `false` | Log the binding rows (nonzero dual) of the relaxation |
| `relax.on_infeasible` | string | `"stop"` | Infeasible relaxation: `"stop"`, `"warn"` (go on to the MIP) or `"feasopt"` (alias `"diagnose"`: diagnose, then stop) |
| `round.threshold` | float | `0.5` | Relaxed binary rounded up to 1 at or above this value |
| `domain_rules.min_up_down` | bool | `true` | Min up / down run-length rule of the legacy candidate |
| `domain_rules.commitment_logic` | bool | `true` | Commitment-logic rule of the legacy candidate |
| `domain_rules.peak_injection.enabled` | bool | `true` | Peak-injection rule; windows `peak_window` / `solar_window` = `{start, end}` hours (default 18–23 and 9–17) |
| `domain_rules.peak_injection.peak_window.start` / `peak_window.end` | float | `18` / `23` | Evening peak window `[start, end)` in hours of the day (`[0, 24)`, end exclusive, up to 24; the hour of a block is its start time mod 24, the horizon starting at hour 0): the rounded MIP start commits reservoir hydro and battery discharge units ON there (it only flips status binaries toward ON) |
| `domain_rules.peak_injection.solar_window.start` / `solar_window.end` | float | `9` / `17` | Solar window `[start, end)` in hours of the day: battery units are also seeded active there (charging), for one daily charge → evening discharge cycle |
| `dive.enabled` | bool | `true` | Propagation dive generator; `false` = legacy round + domain rules |
| `dive.propagate` | bool | `true` | Bound propagation over every LP row during the dive |
| `dive.verify` | bool | `true` | Solve the fixed-integer LP of the candidate (verification, continuous dispatch) |
| `dive.repair_rounds` | int | `3` | Elastic repair rounds when the fixed-integer LP is infeasible (`0` off) |
| `dive.sub_mip` | bool | `true` | Bounded sub-MIP over the still-violating integers when the repair rounds fail; while it is proven infeasible, the integers one row further are freed too; when none is left, they are held and the repair rounds run once more on the others |
| `dive.sub_mip_time_limit` | float [s] | unset | Wall-clock limit of that sub-MIP; unset = max(120 s, 4 × the LP relaxation solve time), since the sub-MIP's root LP costs about one relaxation solve |
| `dive.penalty` | float | unset | Elastic deviation penalty in raw objective units added to the original objective; unset = pure feasibility elastic LP |
| `dive.elastic_algorithm` | string | `"barrier"` | LP algorithm of the elastic repair LP (also the `unserved_guard` repair): `barrier` = cold barrier, crossover per `dive.elastic_crossover`; `primal` / `dual` = that simplex warm from the relaxation basis (`primal` was the behaviour before 2026-12-18; it ran > 30 min per round on the CEN PCP week); `default` = the backend's choice |
| `dive.verify_crossover` | bool | `false` | Crossover of the fixed-integer verify LP (also the `unserved_guard` verify and the sub-MIP's fixed-LP check): `false` = cold barrier without crossover, the verify needs no basis (a result neither optimal nor proven infeasible is re-solved once with crossover); `true` = cold barrier + primal crossover on every verify (behaviour before 2026-12-19: > 50 min of crossover cleanup on the daily weekly UC) |
| `dive.repair_by_unit` | bool | `true` | Elastic repair moves rounded per commitment unit: the status u rounded (raised cells up, lowered cells down), startup / shutdown derived from it, all the unit's cells decided first by the dive; `false` = each moved cell rounded on its own (behaviour before 2026-12-21; on the CEN PCP week it set a status and a shutdown of the same hour to 1, the dive undid three of 25 moves and a second repair round was needed) |
| `dive.repair_move_tol` | float | `1e-4` | Smallest elastic-LP move of an integer cell that is rounded to a new integer (absolute). The elastic LP is solved by barrier without crossover, so cells it keeps at their candidate come back a few 1e-6 off; with the old 1e-6 threshold those were rounded too (CEN PCP week, cuOpt: 3075 cells rounded where 18 really moved, and no feasible start). Values <= 0 = the default; `1e-6` = behaviour before 2026-12-21 |
| `dive.verify_accept_tol` | float | `1e-8` | Verify LP neither optimal nor proven infeasible, but the interior point it returned has a measured primal infeasibility (max violation of every row and bound) at or below this times max(1, max abs value, the latter capped at 1e7) and, when the solver reports it, a complementarity <= 1e-6 x max(1, abs objective) (CEN week: feasible 3e-11, diverged infeasible 3e-2): a feasible start (the objective is an upper bound; no dual of the point is published); `<= 0` = off. The same test, before its re-solve with crossover, lets an elastic repair LP use the point of a barrier that ended not optimal |
| `dive.verify_unclear_retry` | bool | `false` | Fixed-integer verify LP (no crossover) that ends neither optimal nor proven infeasible: `false` = not feasible, the candidate goes to the next elastic repair round (the daily weekly UC spent > 95 min in a primal phase I after a diverged barrier); `true` = one re-solve with barrier + primal crossover decides (behaviour before 2026-12-20) |
| `dive.elastic_crossover` | bool | `false` | Crossover of the elastic repair LP under `dive.elastic_algorithm = barrier` (also the `unserved_guard` repair): `false` = cold barrier without crossover, the repair reads only the column values (a non-optimal result is re-solved once with crossover); `true` = cold barrier + primal crossover every round (behaviour before 2026-12-19). Warm `primal` / `dual` unaffected |
| `dive.polish_vertex` | bool | `false` | Vertex polish of a VERIFIED start: `true` = once, after the verdict, re-solve its fixed-integer LP by a warm dual simplex from the relaxation basis; an optimal vertex replaces the barrier start and is injected complete with `check_feasibility` (the backend runs no fixed-integer LP of its own; with `solve_fixed` CPLEX re-solves the fixed LP single-threaded, hours on a national weekly UC, and may then discard the start).  Any other result keeps the barrier start and `solve_fixed`; an explicit `inject.effort` wins |
| `dive.polish_algorithm` | string | `dual` | LP of the vertex polish: `dual` / `primal` = warm simplex from the relaxation basis (one thread on CPLEX; slow on a national weekly UC), `barrier` = cold parallel barrier with forced crossover (no basis needed), `default` = backend choice, cold. |
| `dive.elastic_time_limit` | float [s] | unset | Wall-clock limit of EACH elastic repair LP solve (dive and `unserved_guard` repair); unset = max(120 s, 2 × the LP relaxation solve time), capped by the solve's `time_limit`; `> 0` = that limit (capped too); `<= 0` = no own limit, the relaxation's `time_limit` (the behaviour before the option, under which a stalled HiGHS elastic LP ran 3 h of a 4 h budget).  An elastic LP stopped by this limit is not re-solved with crossover: the repair stops and the pipeline goes on |
| `scip_repair.enabled` | bool | `false` | Hand the candidate to SCIP's repair heuristics before injection (needs the SCIP plugin; skipped without it) |
| `unserved_guard.enabled` | bool | `true` | Build the start with served load floored at the relaxation's, so the start does not shed load the relaxation serves |
| `unserved_guard.drop_on_fail` | bool | `false` | No such start found: `false` injects the unguarded start, `true` injects nothing |
| `unserved_guard.rerun_unguarded` | bool | `false` | No such start found: `false` re-runs the pipeline without the floors only when they may be the cause (the guarded candidate feasible without the floors is injected verified; an infeasible one is injected for backend repair when a dive without the floors reproduces the guarded first dive); `true` always re-runs it (behaviour before 2026-12-18) |
| `unserved_guard.tolerance` | float | `1e-3` | Allowed extra shedding per served-load column [raw LP units] |
| `unserved_guard.repair_rounds` | int | `3` | Elastic repair rounds of the legacy candidate's guard |
| `unserved_check.enabled` | bool | `true` | After an optimal MIP, measure unserved energy the MIP gap could hide (runs without a start too) |
| `unserved_check.tighten` | bool | `true` | Re-solve with a tightened gap (and the incumbent as start); `false` only warns |
| `unserved_check.max_rounds` | int | `3` | Maximum tightened re-solves |
| `unserved_check.gap_fraction` | float | `0.5` | Target absolute gap as a fraction of the unserved-energy cost |
| `unserved_check.min_gap` | float | `1e-6` | Floor of the tightened relative gap |
| `unserved_check.min_unserved` | float [MWh] | `1e-3` | Unserved energy below this is ignored |
| `unserved_check.tolerance` | float | `1e-6` | Per-column shedding below the reference that is ignored [raw LP units] |
| `inject.effort` | string | `"solve_fixed"` (verified start), else `"repair"` | Backend effort for the injected start: `"check_feasibility"`, `"solve_fixed"`, `"solve_mip"`, `"repair"`, `"no_check"` |
| `inject.root_basis` | bool | unset: `true` on HiGHS, `false` elsewhere | Hand the relaxation's optimal basis to the MIP with the start: its relaxation bound is known before MIP presolve (HiGHS-dse `mip_root_user_basis` = 1), so a start within the MIP gap of it ends the MIP at once instead of after solving the relaxation again. `true` forces it on any backend that takes a basis; plain HiGHS ignores it |
| `from_file` | string | -- | Replay a complete solution dumped by `dump_file` instead of building a candidate (cross-solver hand-off; never guarded) |
| `dump_file` | string | -- | Write this solve's complete solution (every column) for a later `from_file` replay |
| `skip_proven.enabled` | bool | `true` | Skip the MIP when the verified start is within `gap_factor` × the MIP gap of the LP-relaxation bound; the estimated error of an approximate bound is added to that distance (`solver_options.mip_gap` / `mip_gap_abs`, explicit only); the start's fixed-integer LP gives the solution and duals. See [Monolithic §4.5](methods/monolithic.md#skipping-a-proven-mip-and-reusing-the-verify-lp-skip_proven-reuse_verify_basis) |
| `skip_proven.gap_factor` | float | `0.5` | Safety factor on the MIP gap tolerance, in (0, 1] |
| `reuse_verify_basis` | bool | `true` | Warm-start the final fixed-integer LP (skipped MIP, or a MIP whose incumbent has the start's integers) from the verify LP's basis by dual simplex; cold fallback.  The default barrier verify (no crossover) has no basis: the basis then comes from `dive.polish_vertex` or `dive.verify_crossover = true`, else the LP is solved cold |
| `reuse_verify_solution` | bool | `true` | Publish the verify LP's primal and duals as the final ones, without solving the final fixed-integer LP, when no floor of the unserved guard carries a multiplier and its objective is the MIP incumbent's within 1e-4 (else it is solved as usual).  A verify without crossover is reused only with `solver_options.mip_polish_crossover = "none"` |
| `seed_solution_file` | string | -- | External commitment seed, CSV `generator_uid,block_uid,u` and/or `commitment_uid,block_uid,u`: a generator row seeds the commitment gating that generator, a commitment row that commitment's own integer status (a configuration's y, never the member shares; it wins over a generator row).  Both key columns may share one file (empty cell = the other key).  Blocks are the first block of each commitment period / cell.  A seeded value never overrides a fixed column bound (`fixed_status`, the `initial_hours` carry-over window, must-run); rows of unknown uids or non-integer (`relax`) commitments are counted in one warning.  The domain rules then repair transitions and run lengths |
| `skip_relaxation` | bool | `false` | With a full `seed_solution_file` or a `from_file` replay: skip the relaxation and inject the start directly (default effort then `solve_fixed`) |
| `root_basis_cache_file` | string | -- | Cache / reuse the root LP basis across runs. CLI: `--root-basis-cache` |
| `root_basis_cache_refresh` | bool | `false` | Re-save the cache after a warm run (rolling windows start from the previous basis) |
| `root_basis_cache_algorithm` | string | `"primal"` | Simplex on the loaded basis: `"primal"` or `"dual"` |

## CascadeOptions Fields

`options.cascade_options` configures the cascade method (see
[Cascade Method §4](methods/cascade.md#4-configuration-reference)).

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `model_options` | `ModelOptions` | -- | Model defaults of every level |
| `sddp_options` | `SddpOptions` | -- | SDDP defaults of every level; `max_iterations` is the global budget |
| `level_array` | `CascadeLevel[]` | `[]` | One entry per level, run in order (fields below) |
| `write_level_outputs` | bool | `false` | Write a full output set per intermediate level to `<output_directory>/<level name>/` ([Cascade §2.6](methods/cascade.md#26-per-level-outputs)) |
| `model_options_inherit` | string | `cumulative` | Default of every level's `model_options_inherit` |
| `reenter_changed_levels` | bool | `true` | Restart (`--recover` / `--hot-start`) on a checkpoint whose `done` level ran with other stopping options: `true` re-enters the first such level with its own cuts, `false` skips it; the changed options are logged either way |
| `lazy_base_build` | bool | `true` | No full-system base LP when level 0 has a `system_file` or is inactive: each level builds its own LP ([Cascade §2.5](methods/cascade.md#25-reduced-networks-per-level)); `false` restores the eager base build |

**`CascadeLevel` fields** (`cascade_options.level_array[]`):

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `uid` | int | auto | Level identifier |
| `name` | string | auto | Level name (logs, per-level output directory) |
| `active` | bool | `true` | `false` skips the level |
| `model_options` | `ModelOptions` | -- | LP formulation overrides of the level; absent = reuse the previous level's LP |
| `model_options_inherit` | string | `cascade_options.model_options_inherit` | `"cumulative"`: merge the level's `model_options` onto the previous level's effective options and warn, per level, naming every option inherited from an earlier override; `"base"`: merge onto the cascade base only ([Cascade §4.6](methods/cascade.md#46-level-model-options-cumulative-or-base)) |
| `system_file` | string | -- | Planning JSON whose `system` replaces the network of the level ([Cascade §2.5](methods/cascade.md#25-reduced-networks-per-level)) |
| `aperture_system_file` | string | -- | Simplified system of the level's backward-pass apertures |
| `sddp_options` | `CascadeLevelMethod` | -- | Per-level SDDP fields: `max_iterations`, `min_iterations`, the `aperture_*` fields, `convergence_tol`, the `stationary_*` fields, `elastic_mode`, `elastic_penalty`, `forward_solver_options`, `backward_solver_options`, `cuts_input_file`; unset fields come from `cascade_options.sddp_options` (meaning as in [SddpOptions Fields](#sddpoptions-fields); [Cascade §4.4](methods/cascade.md#44-cascadelevelmethod-fields)) |
| `transition` | `CascadeTransition` | -- | Transfer rules from the previous level (fields below) |

**`CascadeTransition` fields**
(`cascade_options.level_array[].transition`; [Cascade §4.5](methods/cascade.md#45-cascadetransition-fields)
and [§4.7](methods/cascade.md#47-inherited-cut-transfer-keys-report-and-checks)):

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `inherit_optimality_cuts` | int | `0` | Carry the previous level's optimality cuts into this level: `0` does not inherit, `-1` inherits and keeps them, `N > 0` drops them after `N` training iterations |
| `inherit_feasibility_cuts` | int | `0` | Carry the previous level's feasibility cuts (elastic-filter fcuts of hard rules) into this level, installed on the state variables with no α; same values as `inherit_optimality_cuts` (two positive values must be equal) |
| `inherit_cuts_missing_key` | string | `skip_cut` | Inherited cut whose state key `(class, var, uid)` does not resolve in the level (renumbered, aggregated or dropped element): `skip_cut` leaves the whole cut out (the inherited set stays a valid relaxation), `drop` drops only the coefficient (can over-tighten the bound), `error` fails the level |
| `inherit_cuts_key_match` | string | `uid_or_name` | How a state key is matched: `uid_or_name` (by uid, then by the element name recorded in the cut file, so a renumbered element keeps its cuts) or `uid` |
| `inherit_cuts_key_mismatch` | string | `error` | A uid that resolves to an element of another name (a reused uid): `error` fails the level, `warn` re-resolves it by name |
| `inherit_cuts_state_map_file` | string | -- | CSV state map `x_prev = M · x_this` of the transition for aggregated or split elements (relative paths resolve against the input directory; `gtopt-net reduce` writes `<out>.state_map.csv`); [Cascade §4.8](methods/cascade.md#48-state-maps-between-levels) |
| `inherit_cuts_max_loss` | real | `0.10` | Fraction of the inherited cuts that may be lost (unresolved keys, unknown phases or scenes) before the transfer report is logged at ERROR level |
| `inherit_cuts_lb_tol` | real | `1e-4` | Inherited-bound check: after the level's first iteration, an inherited lower bound above the upper bound by more than this (relative to \|UB\|) is reported as a WARNING naming the transition; negative disables the check |
| `inherit_cuts_lb_failed` | string | `warn` | What the level does when that check fails: `warn` keeps the cuts and the level iterates on (its gap may be negative; never an error, never a stop), `purge` removes every cut of the level (the inherited ones and the ones its first iteration built on them; its own `cuts_input_file` cuts stay) and re-solves it with its own cuts only. LB above UB never stops a run nor marks its result invalid. Under `purge` a level without a forget pass runs its first iteration alone, then continues |
| `demand_loss_estimate` | string | `none` | `previous_level`: the line flows of the previous (lossless) level give its losses `R/V²·f²`, and one factor per (stage, block) is added to the `lossfactor` of every demand of this level (battery-charge and pump loads excluded); ignored with a warning when this level's lines model losses ([Cascade §3.4](methods/cascade.md#34-line-losses-of-a-lossless-level-served-as-demand)) |
| `demand_loss_scale` | real | `1.0` | Multiplier (>= 0) of the `demand_loss_estimate` factor |

Full reference: [Cascade Method §4](methods/cascade.md#42-cascadeoptions-fields).

## GasOptions Fields

Network-wide defaults of the gas-network model (`options.gas_options`);
a `GasPipe` may override the first three (`gravity`, `temperature`,
`z`).  See [Gas network](gas-network.md).

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `gas_specific_gravity` | float | `0.6` | Gas specific gravity G (air = 1) |
| `gas_temperature` | float [K] | `288.15` | Flowing gas temperature |
| `compressibility` | float | `0.9` | Compressibility factor Z |
| `slp_iterations` | int | `0` | Sequential-LP passes re-linearising `weymouth_mode: linearized` pipes at the last solution (monolithic; `0` = single pass) |
| `slp_tolerance` | float | `1e-4` | SLP stop: max \|f − f₀\| / max(\|f₀\|, f_min) |
| `slp_damping` | float | `0.5` | Damping ω of f₀ ← f₀ + ω (f − f₀) (`1` = none) |
| `slp_min_flow` | float | `1e-3` | Minimum \|f₀\| as a fraction of the pipe's `fmax` |
| `slp_initial_flow` | float | `0.1` | First-pass \|f₀\| as a fraction of `fmax` for a pipe without `reference_flow` |
| `slp_proximal_cost` | float | `1e-6` | Cost ρ of the proximal term ρ\|f̄ − f₀\| (`0` off): picks the equal-cost vertex nearest f₀ |
| `linepack_cyclic` | bool | `true` | Line pack closes each stage at least at its initial value; `false` lets it be drawn down (single-stage cases only) |

## LpMatrixOptions Fields

The `lp_matrix_options` sub-object configures how the flat (column-major)
LP representation is built and conditioned before being handed to the
backend.  Only the fields listed below are exposed in JSON; the
coefficient epsilon `eps` (|v| <= eps is dropped, 0) is internal, and the
four name
flags (`col_with_names`, `row_with_names`, `col_with_name_map`,
`row_with_name_map`) are set internally and are enabled together when
`--lp-file` is given or `lp_debug` / `lp_error` is on (CLI flag, `--set`
or JSON).

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `equilibration_method` | string | topology | Matrix scaling: `"none"`, `"row_max"`, `"ruiz"`.  Unset ⇒ `"ruiz"` for multi-bus Kirchhoff models (`use_kirchhoff` and not `use_single_bus`), else `"row_max"` |
| `fast_sqrt_method` | string | `"ieee_halve"` | Approximate sqrt used by Ruiz scaling; see `FastSqrtMethod` enum |
| `ruiz_max_iterations` | int | `5` | Ruiz iteration cap |
| `ruiz_tolerance` | float | `1e-3` | Ruiz convergence tolerance |
| `pin_logic_rows` | bool | `false` | Keep pure commitment-logic rows (u / v / w transition, exclusion, start-up tiers, start limits, converter charge / discharge exclusivity, plant unit counts with unit coefficients: ±1 rows on binary columns; not min up / down, whose window-length coefficient still needs balancing) out of row equilibration: their row factor stays 1 under `row_max`, `ruiz` and incremental `add_row`. Column scales still apply. Off by default: it left kappa unchanged on the benchmark cases and slowed some MIPs down considerably |
| `drop_tiny_cut_coeffs` | bool | `true` | Post-build cut rows (SDDP optimality / feasibility and boundary cuts, which normalise on the α pivot): drop a non-pivot coefficient whose LP-space magnitude is below `validation.coeff_warn_min` (1e-10) and move the row's finite side by `\|a\| · max(\|lb\|, \|ub\|)` of that column, so the installed row is implied by the original (valid, marginally weaker). Such coefficients are dual noise below every solver tolerance, e.g. a 3e-6 $/hm³ water value under an α scale of 1e5; they used to raise one `LP_VALIDATION tiny coefficient` warning per scene LP. Kept when the column has an infinite bound or the row is ranged / equality. `false` installs every coefficient as before |
| `cut_coeff_raw_rel_eps` | float | `1e-9` | Every cut install (loaded boundary / hot-start cuts, generated SDDP optimality / feasibility cuts, shared cuts; SDDP and monolithic): drop a term whose coefficient AFTER scaling, `\|a·col_scale\|`, is below this fraction of the row's largest scaled coefficient, and move the row's finite side by the term's worst case over the column box, so the installed cut stays implied by the original. The physical filters (`sddp_options.cut_coeff_eps` / `cut_coeff_rel_eps`) look at the unscaled row, where such a term can look fine. Kept when the column box is unbounded or fixed. The 1e-9 default is measured on the CEN daily UC week (gas-tank terms of the loaded cuts at 7e-15..7e-11 of the row maximum, smallest real term 2e-5; HiGHS's `small_matrix_value` default is 1e-9 too). `0` = off (previous behaviour) |
| `water_dual_target` | float | unset (off) | Target `\|y_LP\|` for reservoir energy-balance rows; see below |
| `water_dual_clamp` | float | `1e3` | Symmetric clamp `c in [1/k, k]` for the water-row factor (finite, >= 1) |
| `kvl_row_scale` | bool | off | EXPERIMENTAL: post-equilibration factor on node-angle KVL rows; see below |
| `kvl_theta_row_scale` | bool | unset | node_angle KVL rows stored in rad with row scale `1/scale_theta` (LP coefficients ±1 on θ, ≈1/3 on the median flow, any impedance base); `false` = natural row, numerics only (a degenerate LP may pick another optimal vertex).  Unset = `true` under `model_options.line_impedance_units = "pu"`, else `false` |
| `kvl_row_clamp` | float | `100` | Clamp `c in [1/k, k]` of the KVL row factor (finite, >= 1) |
| `kvl_x_ref` | float | median(X/V²) | Reference `x_tau` of the KVL factor `c = x_ref / x_tau` (setting it also enables the factor) |
| `compute_stats` | bool | `false` | Compute and log coefficient min/max/ratio during `flatten()` |
| `label_meta_without_names` | bool | `false` | Keep each cell's label metadata even when LP names are off. Default drops it (diagnostics fall back to row / column indices); `true` restores the previous behaviour |
| `share_label_meta` | bool | `true` | Share the label metadata between a cell's LP and its flat-LP snapshot; `false` restores the previous per-LP copy |
| `deferred_label_check` | bool | `true` | Run the duplicate LP label check once at `flatten()` (sorted 64-bit label hashes, exact compare on equal hashes) instead of a label hash-map insert per column / row; same detected set and message.  `false` restores the eager per-insert check |
| `lp_build_threads` | int | auto | Threads of the CSC passes of `flatten()` and of the Ruiz equilibration of one LP cell, over fixed row / column chunks: bit-identical to the serial loops.  Auto = physical cores / cells built at once (all cores for a single-cell run, 1 when cells >= cores); `1` = the serial loops; a loop splits only with >= 262144 nonzeros per thread |
| `drop_element_collections` | bool | `true` | SDDP / cascade under `low_memory_mode = off`: drop the disposable element wrappers after the build and rebuild them for output, as `compress` does; `false` keeps them resident (previous behaviour). Monolithic always keeps them |
| `output_plan` | string | `capture` (`rebuild` under `low_memory = compress`; `off` with `release_backends`, which runs as `compress` with an uncompressed snapshot, keeps `capture`) | Write-out source of a cell whose element wrappers were dropped (SDDP / cascade, `compress`): `capture` (default, except under `compress`, where the kept types cost ~12 MB per CEN cell; the "Resident after LP build" log line reports them) records a compact output plan (stream keys, uids, grid slots, LP indices, factor family) at the first build and replays it against the solved LP; `rebuild` re-creates the wrappers with a throw-away flatten at write-out (the previous behaviour). Types whose output reads solution values stay resident and are visited live; a cell whose plan cannot be used (cross-element lookups, evicted cell) falls back to `rebuild`. Same tables either way. CEN 2y (104 cells): write-out 2.7–4.2 s → 0.8–1.5 s, write-out rebuild 51–72 → ~0.1 thread-s, peak RSS 1.40 → 1.27–1.32 GB, plan 47.3 MiB, all 147 Parquet files identical at 1e-12 |
| `output_plan_max_cells` | int | `1024` | `output_plan = capture` applies only to runs with at most this many (scene, phase) cells; above it every cell writes out through `rebuild` (one INFO line says so).  A captured cell keeps the element types its plan cannot replay (those whose output reads the solution: generators, demands, lines, ...) resident from the build until write-out, so that memory grows with the cell count: PNCP 2024-1 (4998 cells) kept ~53 MB per cell, ~260 GB in all, and was killed at 75.6 GB.  A 60-cell sub-case of it, SDDP `compress`, after the LP build: 3.9 GiB with `capture`, 0.76 GiB with `rebuild`.  `0` = no cap (capture on every cell, the previous behaviour).  Same tables either way |
| `output_plan_storage` | string | `compressed` | Where a captured output plan (`output_plan = capture`) waits between the cell's LP build and its write-out.  `memory` = the previous behaviour (resident; its entry arrays zstd-packed only under `low_memory = compress`).  `compressed` = the whole plan (stream keys, element names, streams, entry arrays) packed per cell with the low_memory snapshot codec (`memory_codec`, zstd level 1 by default) and its XXH3-64 checksum (`memory_checksum`).  `disk` = packed the same way, then written to the run's spill directory `<output_directory>/.gtopt-spill-<pid>-<n>/` by the shared spill store's background thread, and read back at write-out.  Disk data are always compressed.  A corrupted buffer or file stops the run with `MemoryChecksumError`.  The spill directory is removed when the run ends, including on an error and on a forced exit.  Same tables in every mode.  The element types the plan cannot replay stay resident in every mode (see `output_plan_max_cells`) |
| `aperture_resident_storage` | string | `compressed` under `low_memory = compress`, else `memory` | Where the aperture state of the aperture-resident element types (`aperture_resident_collections`: `Flow` and the generator / demand / capacity profiles) waits between SDDP aperture visits.  `memory` = the previous behaviour (their column / row index maps resident).  `compressed` = after the build the index maps of those elements are written to one buffer per cell, zstd-packed with an XXH3-64 checksum, and freed.  The element objects are dropped with them (since 1.5.0; on CEN 3y they alone were ~0.7 MB per cell).  Before each aperture visit, sampled forward realization or write-out the objects are rebuilt from the input and their maps read back, and both are dropped again afterwards.  `disk` = the same buffer kept as a file in the run's spill directory.  Unset, it follows the resolved `low_memory`: `compressed` under `compress` (since 1.5.0; about 0.8 MB per cell on CEN), `memory` under `off`; an explicit value, `memory` included, always wins.  Same cuts, bounds and tables in every mode |
| `solution_cache_storage` | string | `compressed` under `low_memory = compress`, else `memory` | Where the solution cache of a released SDDP cell waits under `low_memory = compress / snapshot` (col_sol, reduced costs, row duals and the clamp bounds, kept for the readers that run while the solver backend is gone: cut pruning, write-out, the investment master, the `update_lp` fallbacks).  `memory` = the previous behaviour.  `compressed` = at each release point the five vectors are packed into one buffer (`memory_codec`, XXH3-64 checksum with `memory_checksum`) and freed; the first read restores them, the next release frees them again.  `disk` = the same buffer kept as a file in the run's spill directory.  No effect under `low_memory = off` (the backend stays).  Unset, it is `compressed` under `low_memory = compress` (since 1.5.0; about 1.2 MB per cell on CEN) and `memory` otherwise; an explicit value, `memory` included, always wins.  Same cuts, bounds and tables in every mode |
| `basis_storage` | string | `compressed` under `low_memory = compress`, else `memory` | Where the saved SDDP warm-start bases of each (scene, phase) cell wait between iterations: the forward basis, the backward basis and the first-aperture basis (`basis_cross_mode`, `backward_seed_source`, `aperture_seed_basis`).  `memory` = the previous behaviour (one byte per column and row each, about 175 KB per cell on CEN with all three).  `compressed` = two bits per status, packed with `memory_codec` and an XXH3-64 checksum (`memory_checksum`), unpacked for the solve it seeds; a first-aperture or backward basis equal to the forward basis shares its payload.  `disk` packs them like `compressed` (bases are small).  An explicit value, `memory` included, always wins.  The unpacked basis is the stored one bit for bit: same warm starts, cuts and bounds in every mode |
| `aperture_resident_collections` | bool | `true` | When the disposable element wrappers are dropped (SDDP / cascade, `compress`), keep the types an SDDP aperture step updates (`Flow` incl. its AR rows, generator / demand / capacity profiles) resident, so the backward aperture pass needs no per-visit collection rebuild; an evicted cell still rebuilds. `false` drops them too and rebuilds on every aperture visit (previous behaviour). Same cuts and bounds either way. Estimate (to be measured) for CEN 2y, 1 SDDP iteration, `compress`: removes the 102 aperture rebuilds per iteration, ≈ 47–76 thread-s at -O0 on the backward pass's critical path (≈ 25–35 s wall per iteration at -O0, ≈ 3–7 s optimised), for an RSS cost of the kept types, logged as `Collections: … aperture-resident types kept on N cells (X MiB, Y KiB/cell)` |
| `lp_coeff_ratio_threshold` | float | `1e7` | When global max/min coefficient ratio exceeds this, print a per-scene/phase breakdown |
| `solver_name` | string | -- | Solver backend pin (`--solver` wins; beats `.gtopt.conf` `solver`, `$GTOPT_SOLVER` and plugin priority).  gtopt writes the solver it resolved here in `gtopt_state.json`, so replaying the snapshot uses the same backend |
| `validation` | `LpValidationOptions` | on | Incremental checks while the LP is assembled; one warning per offending entry, at most `max_warnings_per_kind` per kind. Fields: `enable` (`true`), `coeff_warn_max` (`1e10`), `coeff_warn_min` (`1e-10`, non-zero coefficients below it), `bound_warn_max` (`1e12`, finite bounds), `rhs_warn_max` (`1e12`), `obj_warn_max` (`1e10`), `max_warnings_per_kind` (`50`), `non_finite_fatal` (`true`: an LP holding a NaN anywhere, or `±Inf` in a coefficient / objective cost, is logged at ERROR and its solve is refused with an error naming the first offenders; `false` logs and solves anyway (the previous behaviour); `±Inf` bounds / RHS are the normal no-bound sentinel and never count), `aggregate_warnings` (`true`: every LP_VALIDATION finding and every LP_QUALITY verdict of the cell build — FREE column, large bound, max \|coeff\| / ratio over threshold — is logged per cell at DEBUG and summarised as ONE warning per kind and run, "N in M cell(s) — first: ...", after the build and after the solve; coefficients dropped by `cut_coeff_eps` are an intended action and are summarised at INFO; `false`: one warning per entry and cell, the previous behaviour), `warn_structural_free` (`false`: columns that are free by design, today `Reservoir.extraction` with `fmin` / `fmax` unset, are not reported as FREE columns; `true` reports them). CLI: `--set lp_matrix_options.validation.non_finite_fatal=false` |

These fields are resolved for every LP build
(`PlanningOptionsLP::resolve_lp_matrix_options`): the `gtopt` binary,
each cascade level, SDDP aperture systems and a `PlanningLP` built
directly from C++ all use the same options.  The topology default of
`equilibration_method` follows the `model_options` of the LP being
built, so a cascade level that rebuilds its LP with
`use_single_bus = true` defaults to `"row_max"` and a multi-bus
Kirchhoff level to `"ruiz"`; an explicit `equilibration_method` applies
to every level.

> **LP naming**: There is **no** `names_level` field or `--lp-names-level`
> flag.  Pass `--lp-file <path>` or `--lp-debug` to have gtopt enable all
> four naming fields on `LpMatrixOptions` so the generated `.lp` dump is
> human-readable.

## SanityOptions Fields

`validate_planning` runs data-quality checks on every case at load time.
They **never** reject a case (the bound-consistency check below, which can,
is a separate scan): each category emits ONE `Validation:
Sanity: ...` warning with the count and the top offenders; the full list
is logged at debug level (`--log-level debug`).  These rules inspect
inline values; the [value checks](#value-checks) below read the input
tables too, and one info line counts the table fields that no rule reads
(the converters' post-conversion report, `gtopt_shared.sanity_report`,
also reads the files).

| Category | Flags |
|----------|-------|
| phantom reward | `FlowRight.uvalue > 0`, `FlowRight.fcost < 0` or `model_options.hydro_use_value` above `reward_fail_cost_ratio` × demand fail cost (global `demand_fail_cost`, else the cheapest per-demand `fcost`) — the LP sheds load to collect it (Maule Res. 105: reward 1100 > deficit 1000 gave −2.1 G\$ of phantom reward) |
| coupled phantom reward | a `FlowRight` with `uvalue > 0` that shares a user constraint (inline or loaded from PAMPL) with a right whose shortfall penalty (`fcost > 0`, or `uvalue < 0` on a target-0 deficit right) is below `reward_fail_cost_ratio` × the reward — the LP books shortfall to collect the reward (Maule Res. 105: reward 1100 vs `deficit_Melado` 1000) |
| profile range | `GeneratorProfile` / `DemandProfile` / `CapacityProfile` values outside `[0, 1]` (per-unit factors) |
| dead commitment | generators with `pmax` (or `capacity`, no `expcap`) `<= 0` over the whole horizon that still have a `Commitment` or `pmin > 0`; batteries with zero `pmax_charge` and `pmax_discharge` that keep `commitment` or a `pmin_*` |
| negative pmin | generators with `pmin < 0`: the LP clamps it to 0 (a generator cannot absorb power), so an intended export direction is lost; model export with a `Demand` whose `sink_price` is the export price.  The LP build also warns once per generator, file-backed `pmin` included |
| line X/R | `\|X\| / R > line_xr_max` (same-kV branches) |
| transformer X/R | `\|X\| / R > transformer_xr_max` (`type: "transformer"`, or both bus voltages set and different: R carries only the copper loss, so large units exceed the line ceiling) |
| line x p.u. | `100·\|X\|/V² > line_x_pu_max` (100 MVA base; lines with `voltage` set) |
| line x outlier | `\|X\|/V²` more than `line_x_outlier_factor` times off the median of its kV class (bus voltage, else line voltage; both bus voltages set and different = `transformer` class) — mistyped kV, impedance read in the wrong unit |
| reserve level | a reservoir without `emin` (unset or 0) whose volume drives a `FlowRight` / `VolumeRight` `bound_rule` with a breakpoint above 0 (an agreement reserve level the LP may cross) |

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `enable` | bool | `true` | Master switch |
| `reward_fail_cost_ratio` | float | `1.0` | Reward / demand-fail-cost ratio above which a reward is flagged |
| `profile_tolerance` | float | `1e-6` | Slack on `[0, 1]` |
| `line_x_outlier_factor` | float | `50` | Allowed ratio to the kV-class median of `\|X\|/V²` |
| `line_x_min_class_size` | int | `5` | Minimum lines in a kV class for the outlier test |
| `line_x_pu_max` | float | `5.0` | Reactance ceiling [p.u., 100 MVA base] |
| `line_xr_max` | float | `100` | X/R ceiling of same-kV branches |
| `transformer_xr_max` | float | `300` | X/R ceiling of transformers (`type: "transformer"`, or bus voltages differ > 5 %) |
| `max_offenders` | int | `5` | Offenders named per summary line |
| `seepage_check` | string | `"warn"` | Reservoir seepage-line check: `off`, `warn` or `strict` (see [input-data](input-data.md#312-reservoir-seepage-formerly-filtration)).  Independent of `enable`: an empty volume band is an input error under `warn` too |
| `seepage_tolerance` | float | `1e-3` | Slack of the seepage-line check: volume comparisons [hm³] and continuity at the break-points [m³/s] |
| `bound_check` | string | `"strict"` | Load-time bound-consistency check: `off`, `warn` or `strict` (see [Bound-consistency check](#bound-consistency-check)).  Independent of `enable` |
| `bound_check_max_lines` | int | `20` | Bound-check offenders listed one per line before the rest is summarised as a count |
| `state_bound_rule_check` | bool | `true` | Under `method = sddp` / `cascade`, warn once when FlowRight / VolumeRight `bound_rule`s are driven by a reservoir volume: the cuts do not see that state dependence, so LB > UB can appear (see [SDDP §8.1](methods/sddp.md#81-hydrothermal-coordination-with-non-convex-irrigation-rules)).  `false` for cases that use such rules on purpose |
| `validation_threads` | int | `0` | Worker threads of the load-time validation passes (`validate_planning`, the bound check): `0` = the work pool's physical-core target, `1` = serial (the historical path), `N` = at most `N`.  The findings, their order and their text do not depend on it; small cases stay serial (see [Validation framework](validation-framework.md)).  Independent of `enable` |
| `hydro_factor_tolerance` | float | `0.01` | End-of-run hydro check: relative difference between the generation of the turbines with a volume-dependent production factor (`iterative` / `taylor`) and `eff·pf(V)·q` at the final volumes above which the log carries a warning with the largest elements (an info line below it).  Report only: it never changes the solution or the SDDP stopping rule.  Not checked: `production_factor_mode = fixed`, pumps, runs with `write_out = none` |
| `pampl_limits` | object | all on | Limits and checks of the PAMPL / user-constraint expression parsers (file size, statements, tokens, nesting, identifier / string length, expansion, value magnitude, reserved names, trivial constraints, UTF-8); `enable = false` keeps only the crash / NaN guards.  Fields: [PamplLimits](#pampllimits-sanity_optionspampl_limits); details: [User constraints, Limits and validation](user-constraints.md#limits-and-validation) |

```json
{ "options": { "sanity_options": { "line_xr_max": 200, "max_offenders": 10 } } }
```

### PamplLimits (`sanity_options.pampl_limits`)

Size, depth and value limits of the PAMPL and user-constraint expression
parsers, which treat their input as untrusted.  Every field is optional;
a non-positive size value means the default.  `enable = false` lifts the
size limits and the semantic checks but keeps the guards whose absence
is a crash or a poisoned LP (nesting-depth cap, expansion cap, NaN / Inf,
trailing input).  Details and diagnostics:
[User Constraints — Limits and validation](user-constraints.md#limits-and-validation).

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `enable` | bool | `true` | Master switch of the limits and checks below |
| `max_file_bytes` | int [bytes] | `67108864` | Largest `.pampl` file (or in-memory source), checked before it is read (64 MiB) |
| `max_statements` | int | `1000000` | Most statements (constraints + params + sets + var names) per file |
| `max_expression_tokens` | int | `1000000` | Most tokens of one constraint expression |
| `max_nesting_depth` | int | `256` | Deepest expression nesting (parentheses, unary signs, `abs` / `min` / `max` / `if` / `sum` bodies, param value expressions); clamped to 1..1024, also with `enable = false` |
| `max_identifier_length` | int | `256` | Longest param, set, var, constraint or attribute name |
| `max_string_length` | int [bytes] | `4096` | Longest quoted string (element names, descriptions) |
| `max_expansion_size` | int | `1000000` | Most entries an index range, an `if ... in {a..b}` set, a stage set, a coefficient profile or an `rhs [...]` list may expand to; clamped to 10000000, also with `enable = false` |
| `max_abs_value` | real | `1e15` | Largest absolute value of a literal, a folded coefficient, an RHS / bound or a param value (NaN and Inf are always rejected) |
| `reject_reserved_names` | bool | `true` | Reject a param / set / var named after a keyword, an element type or a singleton class |
| `reject_trivial_constraints` | bool | `true` | Reject a constraint without any variable or param term, and a range whose lower bound exceeds its upper bound |
| `require_utf8` | bool | `true` | Reject input that is not valid UTF-8 |

### Bound-consistency check

`sanity_options.bound_check` scans the **effective**
per-(stage, block) bounds of every element once, after the planning is
loaded and `input_directory` is resolved and before any LP is built.
Scalar, inline and **file-backed** schedules are resolved alike (one read
per input table; an absent cell of a listed uid is 0, as in the LP
reader).  `gtopt --check-options` runs every input check, this one
included, and stops before the LP; `--lp-only` also builds the LP.

Inversions — the LP would be infeasible by construction:

| Element | Check |
|---------|-------|
| Generator | `Generator.pmin > min(Generator.capacity, Generator.pmax)` — the unconditional column lower bound (hard pmin; a soft pmin with `pmin_fcost > 0` is skipped; `capacity` only when not expandable); `Generator.pmax < 0` |
| Commitment | the conditional floor `Commitment.pmin` (`gen ≥ pmin·u`) above the effective Generator pmax `min(Generator.capacity, Generator.pmax)` on a block where the unit is forced on (`must_run`, or `fixed_status` = 1); `Generator.pmin > 0` on a committed generator in a block where `fixed_status` pins the unit off (`gen ≥ Generator.pmin` and `gen ≤ Pmax·u` force `u = 1`); `Commitment.initial_power < 0`; `Commitment.initial_power` above the first-block effective pmax by more than `Commitment.ramp_down × duration` on a forced-on unit |
| Demand | `Demand.lmin > min(Demand.capacity, Demand.lmax)` on blocks with `lmax > 0` |
| Line | `-tmax_ba > tmax_ab` (flow in `[-tmax_ba, tmax_ab]`); `min_flow > max_flow`; `min_rating > max_rating` (normal, overload and outage ratings); blocks with `in_service = 0` skipped |
| Reservoir / Battery | `emin > min(capacity, emax)`; hard `efin` above the last-block `emax`; Reservoir `fmin > fmax`; Battery `pmin_charge > pmax_charge`, `pmin_discharge > pmax_discharge`; `efin == eini` at the end of every stage (`cycle_close = equal`, no state variable) with `Battery.eini` above the last-block `emax` of an active stage |
| Waterway | `Waterway.fmin > min(Waterway.capacity, Waterway.fmax)` (hard fmin) |
| ReserveProvision | `urmin > urmax`, `drmin > drmax` |

Under `strict` (default) each inversion is an input error — element
type, name, uid, the first offending stage / block, both values and
their source (`scalar`, `inline`, `file <Class>/<field>`); every message
names the exact field (`Generator.pmin`, `Commitment.pmin`,
`Generator.capacity`, ...),
plus the number of offending blocks and the largest gap — capped at
`bound_check_max_lines` lines plus a count; gtopt exits with code 2
before the LP build.  `warn` logs the same lines as warnings; `off`
skips the scan.

Feasible but suspicious data are warnings in both modes (one summary per
category): `Generator.pmax` above `Generator.capacity` (the LP takes the
minimum), `Generator.pmin > 0` on a committed thermal generator
("Generator.pmin
forces the unit on (hidden must-run); use Commitment.pmin for a
conditional minimum"; hydro generators — the generator of a Turbine —
are exempt, PLP uses `Generator.pmin` for a minimum downstream flow), a
`Commitment.pmin` above the effective Generator
pmax on a block where the unit may stay off (it can never start there),
a forced-on unit with effective pmax = 0, `Commitment.initial_power`
above the first-block pmax, a block-1 floor out of `ramp_up` reach of
`initial_power` on a hot start, `eini` outside `[emin, emax]` (the start
volume can spill or discharge in block 1), `efin` above `emax`
with a soft `efin_cost`.

Bounds are per (stage, block).  A `scenario` column is ignored, as the LP
reader does; uids absent from their table are skipped.  Tables that
cannot be used (missing, not in long layout, or with two rows for the
same uid, stage and block) are named in one warning, `Input check: N
input table(s) not checked: ...`; the LP build refuses them.  Output on the synthetic case
`integration_test/cases/bound_check_4b`:

```text
gtopt: [error] Validation: Bound check: Generator 'g_thermal_1' (uid 3): Generator.pmin > Generator.pmax — Generator.pmin 30 [file Generator/pmin] > Generator.pmax 0 [file Generator/pmax] at stage 1 block 3 (2 block(s) in total, largest gap 30)
gtopt: [error] Validation: Bound check: Commitment 'uc_g_thermal_2' (uid 2): Commitment.pmin > effective Generator pmax (forced on) — Commitment.pmin 26 [scalar] > effective Generator pmax 25 of 'g_thermal_2' (Generator.capacity [scalar]) at stage 1 block 1 while forced on (must_run) (4 block(s) in total, largest gap 1)
gtopt: [error] Validation: Bound check: 2 element bound inversion(s) make the LP infeasible by construction; fix the data, or set sanity_options.bound_check = warn (or off) to build the LP anyway
gtopt: [critical] Invalid planning: bound check failed with 2 bound inversion(s) (sanity_options.bound_check = strict)
```

### Value checks

The same pass looks at the sign and size of the values, inline or in
tables: one line per rule, with the count and the first three names.

| Rule | Severity |
|------|----------|
| `Battery.input_efficiency` / `output_efficiency` outside [0, 1] p.u. | error |
| `lossfactor` of a Line, Generator or Demand outside [0, 1) p.u. | error |
| Negative cost: `Generator.gcost`, `Demand.fcost` / `ecost`, `Line.tcost`, `Battery.charge_cost` / `discharge_cost`, `Commitment.startup_cost` / `shutdown_cost` / `noload_cost`, `Fuel.price`, `GasSupply.cost` | warning |
| `Line.resistance < 0` (normal only in the star equivalent of a transformer) | warning |
| `Line` with both ends at the same bus | warning |
| `Demand.lmax < 0` | warning |
| Table profiles outside [0, 1] p.u., negative `Generator.pmin` in a table (the inline ones are `Sanity:` lines) | warning |
| Input price below zero against the cost of losses (below) | warning |

`sanity_options.enable = false` silences the warnings, not the errors.

**Input price below zero.**  A negative price pays for any use of energy,
also for losses that do not exist: a line can book more loss than its
flow gives, and a battery can charge and discharge at the same time.  The
check takes the lowest price that the input can set (generator cost with
its fuel, `Demand.fcost`, the flare of an LNG terminal) and counts the
lines and batteries whose own cost is lower than that gain:

```text
Validation: Input check: 1 input price(s) below 0, the lowest Generator 'g1' at -20 $/MWh: the LP can collect it with fictitious losses in 1 line(s) ('l1'; needs loss_thermal_cost >= 20 $/MWh) and in 1 battery(ies) ('bess'; needs battery_cost_eps >= 2.099 $/MWh). Not covered: negative prices from the angular coupling of the network or from must-run surplus
```

With a price `-g`, a line needs `loss_thermal_cost >= g`; a battery with
round-trip efficiency `η` needs a cost of
`(g (1 − η) − charge_cost − η discharge_cost) / (1 + η)` on both flows, and
`g` when `flow_mode = single`.  No default changes.  Batteries with mode
binaries and lines with SOS2 losses are not exposed.  Negative prices also
come from the network itself (angular coupling) or from must-run surplus:
the input does not show them, so this check does not cover them.

## ResourceLimits Fields

`options.resource_limits` rejects an oversized case with a clear error
instead of letting it exhaust memory or disk.  It is meant for services
that run user-submitted cases.  **Every limit is unset by default
(unlimited)**, and a value `<= 0` also means unlimited, so no legitimate
run is cut short unless the operator asks for it.  There is no time
limit.  The one exception is the read-time cap on a single input text
file described below: an unset limit there means a finite
decompression-bomb cap, not unlimited.

| Field | Type | Default | Checked |
|-------|------|---------|---------|
| `max_scenarios` | int | unset | `scenario_array` size, by case validation (error) |
| `max_stages` | int | unset | `stage_array` size, by case validation (error) |
| `max_blocks` | int | unset | `block_array` size, by case validation (error) |
| `max_lp_rows` | int | unset | Rows of each (scene, phase) LP, right after it is assembled (the build fails) |
| `max_lp_cols` | int | unset | Columns of each (scene, phase) LP |
| `max_lp_nonzeros` | int | unset | Matrix non-zeros of each (scene, phase) LP |
| `max_input_file_size` | float [bytes] | unset (read-time cap 8 GiB, below) | Every Parquet / CSV input data file (each `.parquet[.gz\|.zst]` / `.csv[.gz\|.zst]` candidate) before it is read. Given on the command line it also covers the planning JSON files, which are read before the case options are known |

**Read-time cap on one input text file.**  A planning JSON, a
`system_file`, a JSON `user_constraint_file`, a merged case
(`--dump-case`) and a CSV are read into memory whole and may be stored
compressed (`.gz` / `.zst`), so at read time an unset
`max_input_file_size` does **not** mean unlimited: the readers cap the
DECOMPRESSED content at 8 GiB (`ResourceLimits::default_max_input_file_size`,
generous on purpose — the cap only stops decompression bombs, where a
~1 KB `.gz` / `.zst` expands towards 1 TB).  Setting
`max_input_file_size` overrides the default; an explicit value `<= 0`
(or beyond `uint64`) restores the historical unlimited behaviour.
Because the case options are only known after the JSON is parsed, the
command-line form is what a read-time override uses:

```bash
gtopt case.json --set resource_limits.max_input_file_size=16e9
```

A file past the cap stops the read with a capacity error that names the
limit and how to raise it, e.g.
`case.json: content exceeds the input size limit of 8589934592 bytes
(options.resource_limits.max_input_file_size; raise it, or set it to
<= 0 for unlimited)`.  An explicit `<= 0` also skips the pre-read size
check of the planning files (it used to be an error).

```json
{ "options": { "resource_limits": { "max_blocks": 100000, "max_lp_nonzeros": 50000000 } } }
```

```bash
gtopt case.json --set resource_limits.max_input_file_size=2e9 \
                --set resource_limits.max_lp_rows=20000000
```

The Python tools (converters, checkers, `gtopt_shared`) apply the same
idea to every compressed input they read (`.gz` / `.xz` / `.bz2` /
`.zst` / `.lz4`, split parts included): the DECOMPRESSED size is counted
while reading and capped at `$GTOPT_MAX_INPUT_FILE_SIZE` bytes (default
16 GiB, since they hold the file in memory; `0` = unlimited).  Past it
they stop with `DecompressedSizeError` naming the file and the limit.
Plain files are not capped there.

```bash
GTOPT_MAX_INPUT_FILE_SIZE=64e9 plp2gtopt -i plp_case -o gtopt_case
```

Memory and CPU time are best bounded by the operating system, outside
gtopt: `prlimit --as=<bytes> gtopt ...` (address space), or a systemd
unit / cgroup with `MemoryMax=` and `CPUQuota=` for a service
(`systemd-run --scope -p MemoryMax=32G gtopt ...`).

## InputOptions Fields

`options.input_options` says how gtopt reads its input tables.  By
default an input that does not say what gtopt should read is an error
or a warning naming the file, never a silent 0.  Each option keeps the
former behaviour reachable.

| Field | Type | Default | Effect |
|-------|------|---------|--------|
| `csv_delimiter` | string | `"auto"` | Field separator of CSV input tables.  `auto`: `,` silently; `;` = the semicolon / decimal-comma dialect, read with one warning naming the file; a header with both (or neither while the rows have `;`) is an error.  `comma` / `semicolon` force one (`semicolon` implies a decimal comma).  See [CSV dialect](input-data.md#csv-dialect) |
| `csv_decimal` | string | `"auto"` | Decimal mark of CSV input tables.  `auto`: comma in a `;` file when its numbers use one, point otherwise; a decimal comma in a `,` file is an error.  `point` / `comma` force one.  A thousands separator (`1.234,5`) and mixed marks are always errors |
| `null_cells` | string | `"error"` | An empty, `NA` or `NaN` cell of an input table (CSV or Parquet null).  `error` names the file, column and data row; `zero` = the legacy read (the cell silently became 0) |
| `missing_rows` | string | `"warn"` | An element of a long input table with fewer (scenario, stage, block) rows than the file has keys.  Its absent cells read as 0 (the long format drops exact zeros); `warn` names the file and an example uid once per file, `error` rejects the table, `zero` is silent |
| `missing_cuts_file` | string | `"error"` | A FutureCost `cuts_file` (relative to `input_directory`) that does not exist or cannot be read: the run fails naming it.  `warn` = the legacy run without a future-cost function (SDDP: α of the last phase pinned at 0).  To run without the cuts on purpose, set the FutureCost's `boundary_cuts_mode` to `noload` |
| `long_index_build` | string | `"sorted"` | How the per-element row index of a long input table is built.  The index is built once per file and shared by every (scene, phase) cell.  `sorted` buckets the rows by element `uid` and sorts each bucket once: *O(rows · log rows)* for any row order.  Once every uid is indexed it releases the `scenario` / `stage` / `block` / `uid` columns; only `value` stays resident.  `incremental` = the legacy row-by-row insert that keeps the whole table.  It is quadratic per element when the file is not written in (scenario, stage, block) order per element: a 34 M-row inflow table took ~25 min under the build lock.  Both build the same index and read the same values |
| `schedule_value_cache` | boolean | `true` | Resolve the value column of a file schedule (chunk 0, type check) once, when the schedule is built, and keep a pointer into the column the schedule's row index already holds (8 bytes per schedule; float columns are not cached).  `false` = the legacy path that fetches and type-checks the column on every read.  Same values and LP either way.  The 8-byte pointer field is part of every schedule whether the option is on or off, so `false` restores the legacy reads but not the legacy memory layout (uc1k_p52, 52 cells: +3.9 MB heap) |
| `uc_expression_cache` | boolean | `true` | Parse each user-constraint expression once per run and share the immutable parse tree across every (scene, phase) cell.  `false` = the legacy per-cell parse.  Same LP either way |

```json
{ "options": { "input_options": { "null_cells": "error" } } }
```

## IntegrityOptions Fields

Opt-in records that tie a result to exactly what produced it.  All unset
by default: a run without them writes the same files as before.  See
[Security](security.md), [Cut auditing](cut-auditing.md) and
[LP fingerprint](lp-fingerprint.md); the run is checked with
`gtopt_check_fingerprint manifest | values-diff | reproduce`.

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `manifest` | bool | `false` | Write `gtopt_manifest.json` (SHA-256 of every input file, binary, solver plugins, resolved options, argv, `GTOPT_*` environment), an `audit` block in `solver_status.json`, `gtopt.manifest_id` in Parquet outputs and cut files, and `provenance` in `planning.json`.  CLI: `--manifest` |
| `fingerprint_level` | int | unset (1 with `lp_fingerprint`, else 0) | LP fingerprint depth: 1 structural, 2 + per-element value Merkle digests and class incidence, 3 + exact flat-LP hash.  Implies `lp_fingerprint` |
| `deterministic` | bool | `false` | One solver thread per LP, `fingerprint_level >= 3`, manifest on — for audit re-runs compared with `gtopt_check_fingerprint reproduce`.  CLI: `--deterministic` |
| `policy_file` | string | unset | Signed run policy (JSON, format `gtopt-policy`) the run must satisfy.  Its minisign signature is verified against the trusted key (compiled in, or a root-owned `/etc/gtopt/policy.pub`; never the case, `.gtopt.conf` or the environment) before anything is solved, and its rules (solvers, plugin / binary / input hashes, pinned options, integrity level, limits, expiry, test hooks) are enforced; any failure is fatal.  Turns the manifest on; the manifest's `policy` member records the policy hash, signer key id and result.  Relative paths are relative to the current directory.  CLI: `--policy`.  See [Security](security.md) |
| `policy_signature` | string | `<policy_file>.minisig` | Detached minisign signature of `policy_file` |
| `cut_verify` | string | `warn` | Audit of boundary-cut files (`<cuts>.manifest.json` + `.minisig`): `off`, `warn` (log payload / signature problems, load anyway) or `strict` (refuse unsigned, untrusted, tampered or manifest-less files).  See [Cut auditing](cut-auditing.md) |
| `cut_trust_dir` | string | `$GTOPT_CUT_TRUST_DIR`, else `/etc/gtopt/cut_keys.d` | Directory of trusted minisign public keys (`*.pub`) for cut signatures; only from `--set` (a planning-JSON value is ignored with a warning); group/world-writable key files are refused |
| `cut_text_output` | bool | `false` | SDDP also writes its saved cuts as audited text: `<cuts>.csv` + `<cuts>.csv.manifest.json` next to the Parquet cut file |
| `cut_parquet_manifest` | bool | follows `cut_text_output` | Embed the cut manifest in the SDDP Parquet cut file (key `gtopt.cut_manifest`); its logical payload hash equals the text twin's |
| `cascade_cut_seal` | bool | `true` | Seal the cascade level-to-level cut files: per-run ephemeral key, run-id guard (stale files of another run are refused), digest (`cascade_cut_seal_digest`), atomic 0600 writes.  `false` restores the unsealed hand-off |
| `cascade_cut_seal_digest` | string | `file` | Digest kind of the cascade cut seal: `file` = keyed BLAKE2b over the exact file bytes in a 0600 `<file>.seal` sidecar, checked before parsing (milliseconds); `rows` = SHA-256 over one canonical line per cut + HMAC in the Parquet metadata (the previous seal; survives a re-encoding, seconds on large cut sets).  A file of another or an unknown kind is refused.  See [Cut auditing](cut-auditing.md#cascade-hand-off-files) |
| `cut_page_checksum` | bool | `true` | Write the SDDP / cascade Parquet cut files with page CRC32s and verify them on load (a corrupted page is reported as a CRC mismatch) |
| `hot_start_cut_verify` | string | `warn` | Audit of hot-start cut files (`sddp_options.cuts_input_file`) that are certified text / Parquet or carry a manifest: `off`, `warn` or `strict` |
| `hot_start_cut_splice` | string | `auto` | Per-phase splice of hot-start cuts from their manifest (PV shift, units, states); `off` converts them as written |
| `hot_start_cut_phase_map` | string | unset | `src:dst,...`; phases not listed are dropped |
| `hot_start_cut_state_map` | string | unset | State renames `old:new,...` (empty new = drop) |
| `hot_start_cut_source_discount_rate` | number | manifest | Source annual discount rate of the hot-start cuts |
| `hot_start_cut_pv_offset_hours` | number | `0` | Hours from the source start to this case's start |
| `hot_start_cut_target_discount` | string | `"stage"` | Target PV factor: `"stage"` (annual factor x the stage `discount_factor` override at each phase end) or `"annual"` (the behaviour before 1.4.0) |
| `security_checks` | string | `auto` | Security-check profile: `full` (every integrity check, including the full-file SHA-256 of the solver plugins and libraries at every start), `light` (only the cheap checks) or `auto` (`full` for an installed gtopt, detected by the `share/gtopt/gtopt-installed` marker `cmake --install` writes; `light` in a build tree).  `--security-checks` and `$GTOPT_SECURITY_CHECKS` take precedence.  See [Security](security.md#security-check-profile---security-checks) |
| `input_verify` | string | `warn` | Case credential check: `off`, `warn` (log a missing, unsigned, untrusted, expired or mismatching `gtopt_case.cred.json`, continue) or `strict` (refuse; exit 2).  CLI: `--input-verify`.  See [Run integrity, section 7](design/integrity.md#7-case-credentials-and-run-certificates) |
| `case_trust_dir` | string | `$GTOPT_CASE_TRUST_DIR`, else `/etc/gtopt/case_keys.d` | Trusted minisign public keys (`*.pub`, optional `revoked.list`) for case credentials; separate from `cut_trust_dir`; only from `--set` (a planning-JSON value is ignored with a warning) |
| `case_credential` | string | `gtopt_case.cred.json` next to each planning file | Explicit credential file for every planning file |
| `output_cert` | string | unset (on with `manifest` or `input_verify = strict`) | Run certificate `gtopt_output.cert.json` + `SHA256SUMS`: `on` / `off`; an explicit `off` always wins.  CLI: `--output-cert` |
| `output_sign_key` | string | `$GTOPT_OUTPUT_SIGN_KEY`, else unsigned | minisign secret key signing the run certificate; `fd:N` reads it from an inherited descriptor (`run_gtopt --sign-run`) |
| `decrypt_key_file` | string | `--decrypt-key-file`, else `$GTOPT_DECRYPT_KEY_FILE`, else unset | Operator X25519 secret key file (`gtopt-seal keygen`) that opens sealed inputs (`*.gtseal`) in memory; must be owned by the running user, mode 0600 / 0400, not a symlink.  The key itself is never given on the command line.  Opening a sealed input enters **confidential market mode**.  See [Encrypted inputs](security/encrypted-inputs.md) |
| `encrypt_outputs` | bool | `false` | Confidential mode only: seal every output file (solution tables, reserve-market files, planning snapshots) to the operator key + `seal_recipients` as `<file>.gtseal`; run metadata (`solution.csv`, `solver_status.json`, manifest, certificate, logs) stays plaintext.  An error without a sealed input.  CLI: `--encrypt-outputs` |
| `seal_recipients` | string array | `[]` | Extra recipients (public key files) of the sealed outputs and the confidential audit, e.g. a regulator; the operator key is always one (at most 15 extra) |
| `confidential_audit` | string | `sealed` | Confidential mode: the per-offer audit (prices, δ, non-awarded offers, offer reduced costs, priority duals) and the confidential part of the planning snapshots are `sealed` (written as `*.gtseal`) or `omit`ted |
| `bidder_keys_dir` | string | unset | Allow-list directory of signer public keys (minisign `*.pub`: one per bidder, one for the operator); every sealed input is verified against it before decryption.  CLI `--bidder-keys-dir`.  See [Encrypted inputs](security/encrypted-inputs.md) |
| `require_bidder_signature` | bool | `true` | Every sealed input needs a valid `<file>.gtseal.minisig` from the allow-list; a signature that is present is always verified |

```json
{ "options": { "integrity_options": { "manifest": true, "fingerprint_level": 2 } } }
```

## ReserveMarketOptions Fields

Engine options of the reserve auction (`options.reserve_market_options`),
applied to every `ReserveMarket` element of the case; none belongs to an
offer book.  Full description, the two clearing rules and the stage-2
settlement: [Reserve Market §4](reserve-market.md#4-engine-options-optionsreserve_market_options).

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `clearing_rule` | string | `hard_priority` | How bidders get priority over non-bidders: `hard_priority` (priority cut Σ r_bidders ≥ min(Σ Ō·d·u, Req) with one binary per (service, hour); non-bidders cost ε, bidders a discounted ε·b/T_max) or `cap_penalty` (soft priority: non-bidders priced at the cap θ of their technology, bidders at their offer price; no cut, no binary) |
| `priority_rhs` | string | `committed` | `hard_priority` only: right-hand side of the priority cut, `committed` (A = Σ Ō·d·u: no unit is switched on just because it bids) or `constant` (A = Σ Ō·d: forces commitment) |
| `epsilon` | real [$/MW·h] | `0.1` | ε of the stage-1 reserve cost |
| `bid_cost` | string | `scaled` | `hard_priority` stage-1 cost of a bidder: `scaled` (ε·b/T_max: merit order kept, below every non-bidder) or `price` (the offer price b) |
| `semicontinuous` | bool | `true` | Model the service minimum `min_mw` as semi-continuous (a binary per column and hour); `false` drops the binaries (LP) |
| `settlement` | bool | `true` | Run the stage-2 pay-as-bid settlement after the stage-1 solve (monolithic method only; SDDP / cascade skip it with a warning) |
| `settlement_nonbidder_cost` | real [$/MW·h] | `1e-3` | Stage-2 cost of a non-bidder's reserve (tie-break: non-bidders are never paid) |
| `cap_margin` | real | `0` | Margin m of the non-pivotal cap VMres = θ·(1 + m) + δ |
| `delta_array` | `ReserveMarketDelta[]` | `[]` | Operator margins δ [offer price units], rows `{market?, service, block, delta}` (`market` unset = every market); confidential operator input, keep it in its own planning file.  Without it δ = 0 |
| `delta_table` | string | -- | Input table of more δ rows, read from `<input_directory>/ReserveMarket/<name>` (columns `service`, `block`, `delta`, optional `market`) |
| `offer_time_scope` | bool | `true` | Honour the `day` of offers, capacities and pivotal flags; `false` applies every row to every day |
| `offer_quantity_source` | string | `availability` | `availability` (price-only offers, quantity = the computed availability Ō·d) or `offer` (each offer carries `mw`, the maximum per hour; award ≤ min(mw, availability)) |
| `raw_bands` | string | `first` | Raw offers (`ReserveMarket.raw_offer_table`): rows of a band above 1 are dropped (`first`) or invalid (`error`) |
| `raw_zero_price` | string | `keep` | Raw offers priced 0: `keep` or `drop` |
| `raw_invalid_rows` | string | `error` (`discard` in confidential mode) | Invalid raw rows: `error` stops the run, `discard` drops them into the rejects audit |
| `raw_hour_base` | int | `0` | First hour number of the raw `hour` column: `0` or `1` |
| `publish_requirement_dual` | bool | `false` | Confidential market mode only: publish the reserve-requirement duals and the clearing price in plaintext (otherwise sealed: they reveal the marginal offer price); see [Encrypted inputs §6](security/encrypted-inputs.md#6-outputs) |

## SddpOptions Fields

See [SDDP Method](methods/sddp.md) for full documentation with examples.

### Iteration Control

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `max_iterations` | int | `100` | Maximum forward/backward iterations. In a cascade, level 0 with no explicit cap and no global budget falls back to `[sddp] max-iterations-level0` (500) |
| `min_iterations` | int | `1` | Minimum iterations before convergence is checked |
| `convergence_tol` | float | `0.01` | Relative gap tolerance; the stop criterion only when ΔUB stationarity is disabled (`stationary_tol = 0`) |

### Convergence Criteria

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `convergence_mode` | string | `"gap_stationary"` | Criterion mode: `"gap_only"`, `"gap_stationary"`, `"statistical"` (opt-in; needs `convergence_confidence > 0`) |
| `stationary_tol` | float | `0.005` | Relative move of the upper bound over `stationary_window` iterations below which it has stalled (0 = stationary stop off) |
| `stationary_window` | int | `4` | Look-back window (iterations) for the stationarity check |
| `stationary_lb_tol` | float | `0.02` | LB tolerance of the default `ub_lb` stationary stop: the LB need only be moderately stationary, `lb_change < max(stationary_tol, stationary_lb_tol)`. The UB-LB gap (either sign) is not a stop criterion |
| `stationary_stop_with_fcuts` | bool | `true` | Accept a stationary stop on an iteration whose backward pass built aperture feasibility cuts: with UB and LB stationary, the cuts are no reason to iterate on. The stop logs their count (WARNING above 5 % of the aperture solves). Dropped apertures beyond `aperture_drop_tolerance` still refuse it. `false` = the rule before 2026-12-21: a cut aperture blocks the stop like a dropped one. The gap test, the statistical CI test and the stateless `LB = UB` stop always count the cuts |
| `stationary_bound` | string | `"ub_lb"` | Signal the stationary stop watches: `"ub_lb"` (default since 2026-12-18) stops when the current UB has not moved by more than `stationary_tol` (relative) over the last `stationary_window` iterations AND the LB is moderately stationary (`stationary_lb_tol`): the last iteration's UB is the one the run saves; `"ub_best_lb"` (alias `"ub_best_and_lb"`, default 2026-12-07 .. 2026-12-18) stops when the best (minimum) UB seen so far has not improved by more than `stationary_tol` AND the LB has stalled; `"ub_best"` watches the best UB alone (robust to a noisy UB, ignores the LB and the gap sign); `"ub"` is the pre-2026-12 `\|ΔUB\|` rule; `"lb"` (LB stalled), `"either"` (UB or LB stalled), `"both"`; `"off"` disables the stationary stop (`convergence_tol` decides). The window, the opt-in gap floor and `min_iterations` gate every mode; the UB-LB gap is not a criterion. Per cascade level: `cascade_options.level_array.N.sddp_options.stationary_bound` |
| `stationary_ub_best_filter` | string | `"none"` | Iterations the best-UB signal ranks: `"none"` = raw minimum over every iteration; `"clean"` = only iterations with no lost scene probability, an effective gap `<= stationary_ub_best_max_gap` and a UB not below the current LB (eviction skipped when the gap is `<= stationary_gap_floor` or LB is above UB), ranked on the effective (boundary-corrected) UB. Unset with a sampled forward pass (`forward_sampling_mode` `apertures` / `resampled`): `"clean"`. Per cascade level: `cascade_options.level_array.N.sddp_options.stationary_ub_best_filter` |
| `stationary_ub_best_max_gap` | number | `0.10` | Largest effective gap of a best-UB eligible iteration under `stationary_ub_best_filter = "clean"`; `<= 0` disables the clause. Per cascade level likewise |
| `stationary_window_scope` | string | `"cumulative"` | Which iterations a cascade level's `stationary_window` counts: `"cumulative"` = the (UB, LB) pairs seeded from the previous levels count toward the minimum and the look-back (the best-UB signal is two-sided across the level boundary); `"level"` = the level's own iterations with cuts only (pre-2026-12-07). No effect outside a cascade. Per cascade level likewise |
| `cut_sharing_sync` | string | `"barrier"` | With `cut_sharing_mode = "one_phi"` / `"exchangeable"`: `"barrier"` synchronises the backward pass per phase (every scene finishes phase t+1 and the cuts are copied before phase t starts); `"lagged"` lets every scene run its backward pass without waiting and copies the iteration's cuts when the pass ends (the other scenes see them one iteration late; reproducible; cuts stay valid). See [cut sharing note](formulation/sddp-cut-sharing.md) |
| `exchangeability_check` | string | `"input"` | Check that the scenes share the same future under `cut_sharing_mode = "one_phi"` / `"exchangeable"`. `"input"` (default): decided from the input data before the LP is built (scene-indexed fields of phases >= 1 not overwritten by the apertures, deshielo phases, in-scene probabilities, user-constraint scenario domains, per-scene boundary cuts) and written to `Scene.exchange_group`; declared groups are verified; `one_phi` over several groups is a validation warning naming field, scenes and phase (the run goes on: the cuts are shared across all scenes, an approximation, PLP-like).  Volume-dependent coefficients re-linearised during the run (a `ReservoirProductionFactor` curve with `production_factor_mode` not `fixed`, `ReservoirSeepage` / `ReservoirDischargeLimit` curves of two or more segments) make the scenes' LPs drift apart even on equal input: `one_phi` then gets a validation warning (kept, approximation) and `exchangeable` gives every scene its own group, with a warning.  `"full"` / `"sample"`: the former LP comparison only (every aperture / first, middle and last aperture of every phase).  `"both"`: input check, then the LP `full` comparison as an audit (groups intersected).  `"off"` skips it (`one_phi` only, with a warning).  Under `one_phi` the LP comparison never runs (too costly; the user's choice): `"full"` / `"sample"` are ignored with a warning, `"both"` keeps only its input check, and every check result is a warning, never a refusal. See [cut validity](formulation/sddp-cut-validity.md#71-one_phi-cross-scene-sharing-under-exchangeability) |
| `shared_root_phase` | string | `"off"` | `"auto"`: when the scenes' phase-0 LPs are identical (start-up check: bounds, right-hand sides, coefficients, costs up to the probability ratio, initial state) and `cut_sharing_mode` is `"multicut"` or `"one_phi"`, each training forward pass solves phase 0 in the first scene only and the other scenes adopt its solution; otherwise a warning and `"off"`.  The simulation pass solves every scene. See [SDDP §4.6.1](methods/sddp.md#461-shared-root-phase-shared_root_phase) |
| `cut_audit_oracle` | string | `"off"` | Independent cut-validity oracle (diagnostic, never changes a cut or a bound): `"sample"` compares each new cut with the expected value of the next-phase LPs over all apertures at sampled states (forward trial point, state-box corners, random points; about one extra backward pass per sampled state); `"full"` checks every cut against the exact deterministic equivalent of the backward tree and the lower bound against its optimum (small cases only). Violations are logged at WARNING and counted per iteration. See [SDDP §4.16](methods/sddp.md#416-cut-validity-oracle-cut_audit_oracle) |
| `stationary_gap_floor` | float | `-1e30` (off) | A stationary stop needs signed gap above this; e.g. `-0.05` refuses LB more than 5 % above UB (opt-in) and keeps iterating. LB above UB is expected when the loaded cuts come from a different system (foreign boundary / hot-start base cuts); a stationary stop with LB more than 5 % above UB logs an INFO note |
| `convergence_confidence` | float | `0.0` | Confidence level for the PLP-style statistical criterion (0 = disabled) |

### Cuts and Recovery

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `cut_directory` | string | `"cuts"` | Directory for Benders cut files |
| `cut_sharing_mode` | string | `"none"` | Cut sharing between scenes: `"none"`, `"multicut"` (one α per source scene), `"markov"` (experimental; see `markov_states` / `markov_transition` and [SDDP Markov](formulation/sddp-markov.md)) or `"one_phi"` (PLP one-phi: a single α per scene and every scene's cut installed on every other scene's α, rescaled by the probability ratio; exact only when the scenes share the same future — same backward apertures and stage data — which the solver checks at start-up; otherwise a warning and the cuts are still shared across all scenes, an approximation as in PLP (refused only without backward apertures); see [SDDP §4.6](methods/sddp.md#46-cut-sharing-optional)) or `"exchangeable"` (the `one_phi` copy restricted to the groups of scenes the check proves exchangeable; never refuses). The removed `"expected"`, `"broadcast_mean"`, `"accumulate"`, `"max"` names are rejected |
| `markov_states` | int array | -- | `markov` only: Markov state of each scene, in `[0, M)` |
| `markov_transition` | float array | -- | `markov` only: row-major M×M row-stochastic transition matrix |
| `forward_sampling_mode` | string | `"persistent"` | `"persistent"` (each scene follows its own path), `"resampled"` (probability-weighted re-draw at each phase boundary, matching the `multicut` bound) or `"apertures"` (one aperture of the phase drawn at each phase boundary, so the forward pass visits the states the backward apertures reach; needs the aperture backward pass).  A cut is built only from the data of its own realization: under `resampled` / `apertures` a cut whose re-solve at that data is not run or fails is dropped and counted per iteration (`foreign_cuts_dropped`, INFO).  1.4.0 `resampled` bounds are invalid and must be rerun.  The simulation pass evaluates the model that was iterated: under `apertures`, a phase with ONE drawable aperture (a deterministic one-scenario level, e.g. `num_apertures = 1`) is simulated on that aperture's hydrology; with several it keeps each scene's own data; see [SDDP §4.2](methods/sddp.md) |
| `integer_cuts_mode` | string | `"none"` | Cuts on cells with integer columns: `"none"` or `"strengthened"` (LP-relaxation cut with a Lagrangian intercept from one MIP; needs a MIP-capable solver).  Under `"none"` an integer-bearing pure-Benders cell gets the strengthened cut anyway (one warning): the flat cut of a MIP re-solve is not valid |
| `strengthened_mip_time_limit` | real (s) | `30` | Time limit of the auxiliary Lagrangian MIP of each strengthened cut.  An administrative limit on that one sub-solve, not on the forward or backward solves: on expiry the cell keeps the valid LP-relaxation cut and the iteration goes on.  Unset: 30 s, or the backward `solver_options.time_limit` when set; `0` (or negative): no limit |
| `cut_drain_mode` | string | `"iteration"` | Asynchronous runs: which in-flight cuts are kept after the stop signal: `"iteration"` (cuts of certified iterations; deterministic), `"count"`, `"all"` |
| `stop_simulation_mode` | string | `"no_backtrack"` | Simulation pass after a graceful stop (first SIGTERM, sentinel, API stop): `"no_backtrack"` (no pass when no training iteration completed; otherwise a scene that needs a forward backtrack under the pending stop is cancelled, so the first stop ends within one forward attempt), `"full"` (legacy: the pass ignores a graceful stop), `"skip"` (no pass after a stop); cuts and status are saved in every mode |
| `stateless_mode` | string | `"auto"` | Problem without state variables (no state link in any scene or phase: no storage, no expansion, nothing carried between phases): `"auto"` skips the training when no cut is loaded either (hot start, boundary, inherited cascade cuts), `max_iterations > 0`, the backward pass sees the forward's own distribution (no explicit apertures, no dependent hydrology, persistent forward sampling), the level runs its simulation pass and no iteration is resumed; it then solves every (scene, phase) once in the simulation pass, the phases in parallel, and reports LB = UB = the sum of the phase costs (gap 0, converged; no cuts).  Otherwise it trains as `"train"`.  `"train"` iterates; without state links and loaded cuts an exact zero gap stops it.  `"stationary"` (legacy) iterates and stops only by the configured rules |
| `cut_dedup` | string | `"stateless"` | Skip a backward optimality cut equal (c·eps relative, c = 1e3) to one the scene already installed on that phase (a parallel copy of a row): `"stateless"` only in a problem without state variables (its constant cuts repeat every iteration), `"all"` in every problem (an iteration whose cuts were all skipped leaves none in the checkpoint, so a resumed level counts fewer iterations done), `"off"` installs every cut.  Never under cut sharing across scenes (shared and averaged cuts are built from each iteration's stored cuts) |
| `cut_coeff_eps` | float | `1e-8` | Drop cut coefficients below this absolute value; with `cut_coeff_safe_drop` the row bound is relaxed by the term's worst case over the column box (kept when the box is unbounded) |
| `cut_coeff_rel_eps` | float | `1e-9` | Drop a cut term when abs(coef) × box width is below this fraction of the row's largest such product (terms with a finite box), relaxing the row bound by the term's worst case over the box so the cut stays valid; `0` disables |
| `cut_coeff_safe_drop` | bool | `true` | Validity-preserving drop of tiny cut coefficients (see `cut_coeff_eps`); `false`: the legacy plain drop, which can cut off feasible points |
| `scale_alpha` | float | `0` (auto) | Divisor of the future-cost column α (auto = the largest state-variable scale) |
| `alpha_min` | float | -- | Lower bound on α [$]; set `0` when every stage cost is non-negative. Not valid with negative-cost elements or `boundary_cuts_mean_shift` |
| `alpha_floor_mode` | string | `"auto"` | α floor after a cut: `"auto"` = max(0, cut box minimum) when the future cost is provably ≥ 0 (no negative objective term in later phases, no terminal FutureCost, no user α), else the box minimum; `"box_min"` = box minimum only. See [SDDP](methods/sddp.md) |
| `lower_bound_mode` | string | `"best"` | Reported SDDP LB: `"best"` = running maximum of the master values (monotone), `"last"` = current master value. The raw value is `lower_bound_raw` |
| `max_cuts_per_phase` | int | `0` | Maximum stored cuts per (scene, phase) (0 = unlimited) |
| `cut_prune_interval` | int | `10` | Iterations between cut pruning passes |
| `prune_dual_threshold` | float | `1e-8` | Dual threshold for inactive cut detection |
| `single_cut_storage` | bool | `false` | Use single-cut storage mode |
| `max_stored_cuts` | int | `0` | Maximum total stored cuts per scene (0 = unlimited) |
| `cut_filter_mode` | string | `"off"` | `"dominance"`: every `cut_filter_interval` iterations, delete the optimality cuts of a (scene, phase) cell whose hyperplane lies below another same-pivot cut on the whole frozen state box (exact: the future-cost approximation and the lower bound do not move on any feasible state).  Feasibility and boundary cuts and the cuts of the last `cut_filter_keep_recent_iters` iterations are never deleted |
| `cut_filter_interval` | int | `10` | Iterations between dominance-filter sweeps; cells above the threshold are visited round-robin |
| `cut_filter_keep_recent_iters` | int | `10` | Never delete cuts younger than this many iterations |
| `cut_filter_min_cell_cuts` | int | `50` | Only cells holding more than this many stored optimality cuts are swept |
| `cut_filter_tol` | float | `1e-7` | Dominance tolerance: a cut is deleted when its box-test margin against a kept cut is `>= -cut_filter_tol` (absorbs roundoff only) |
| `save_per_iteration` | bool | `true` | Save cuts after every iteration (not just at end) |
| `cut_recovery_mode` | string | `"none"` | Cut persistence: `"none"`, `"keep"`, `"append"`, `"replace"` |
| `recovery_mode` | string | `"full"` | Recovery from a previous run (with `cut_recovery_mode`): `"none"`, `"cuts"`, `"full"` |
| `cuts_input_file` | string | -- | Hot-start cut file (Parquet), loaded under `--recover` (`recovery_mode >= cuts`); in a cascade at every level. Per cascade level: `cascade_options.level_array.N.sddp_options.cuts_input_file` loads into that level only, without `--recover`, and replaces the base file there (`""` = none); see [Cascade §2.5](methods/cascade.md#25-reduced-networks-per-level) |
| `boundary_cuts_file` | string | -- | Deprecated alias → `future_cost_array[].cuts_file` (sddp/cascade only) |
| `boundary_cuts_mode` | string | -- | Deprecated alias → `future_cost_array[].mode` (sddp/cascade only) |
| `boundary_cut_sharing_mode` | string | -- | Deprecated alias → `future_cost_array[].sharing` (sddp/cascade only) |
| `boundary_cuts_mean_shift` | bool | -- | Deprecated alias → `future_cost_array[].mean_shift` (sddp/cascade only) |
| `boundary_max_iterations` | int | -- | Deprecated alias → `future_cost_array[].iteration_limit` (sddp/cascade only) |
| `missing_cut_var_mode` | string | -- | Deprecated alias → `future_cost_array[].missing_cut_var_mode` (sddp/cascade only) |

The FCF boundary cuts are configured on the FutureCost element
(`system.future_cost_array`, see
[Input Data — Future Cost](input-data.md#326-future-cost)).

### Feasibility and Elastic Filter

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `elastic_penalty` | float | `1.0` | Penalty for elastic slack variables in feasibility |
| `elastic_mode` | string | `"elastic_recursive"` | Elastic filter mode: `"chinneck"` (alias `"iis"`), `"single_cut"` (alias `"cut"`), `"multi_cut"`, `"state_repair"` (alias `"plp"`), `"elastic_recursive"` (see `docs/methods/sddp.md` §5.4) |
| `fact_eps` | float | `1e-8` | PLP FactEPS tolerance for `state_repair` / `elastic_recursive` |
| `fact_max_cycles` | int | `500` | PLP FactMXC per-(scene, phase) solve-cycle cap for `state_repair` / `elastic_recursive`; also the per-(scene, phase, iteration) aperture cut-cycle cap of `aperture_infeasibility = "feasibility_cut_reforward"` (PLP's compiled default is 5000; CEN runs use 500) |
| `fcut_log` | bool | `false` | Write the PLP-style feasibility-cut debug log `gtopt_fcut.log` (`plpfact.log` analogue) to `log_directory`; CLI shorthand `--fcut-log` (see `docs/methods/sddp.md` §5.4) |
| `multi_cut_threshold` | int | `100` | Persistent cumulative infeasibility count at a (scene, phase) before switching to multi_cut (0 = always; <0 = disabled) |
| `feasibility_cut_links` | string | `"all"` | State links in the aggregated forward-pass feasibility cut (`single_cut`, and the aggregated fallback of `multi_cut` / `chinneck`): `"all"` keeps every link with a nonzero fixing-row dual (the classical L-shaped cut, valid with coupled reservoirs); `"plp"` (PLP parity) also drops links whose slack barely moved, valid only with a single reservoir (see `docs/methods/sddp.md` §5.4) |
| `terminal_failure_threshold` | int | `2` | Consecutive iterations in which the elastic filter produced no feasibility cut for a scene before that scene's forward pass is skipped until new cuts arrive (0 = off) |
| `forward_fail_stop` | bool | `false` | `true`: an infeasible phase installs its feasibility cut and ends the scene's forward pass for this iteration; `false`: PLP-style backtracking (re-solve the previous phase under the new cut) |
| `forward_no_progress_stop` | bool | `true` | Backtracking forward pass (`forward_fail_stop = false`): declare the scene infeasible for the iteration when a feasibility cut cannot move the previous phase's trial state (no installed row cuts it off, or the trial repeats); the warning names the phase and the required state values. `false`: loop until `forward_max_attempts` (see `docs/methods/sddp.md` §5.7) |
| `forward_snap_tol` | float | `1e-6` | Tolerance snap of a no-progress backtrack: when the elastic repair of an infeasible forward phase moves every state link by at most `forward_snap_tol × max(1, box width)`, the phase is re-solved once, cold, at the repaired state before `forward_no_progress_stop` may declare the scene infeasible; `0` disables (see `docs/methods/sddp.md` §5.7) |
| `forward_tolerance_factor` | float | `10` | Numerical accept, solver-tolerance factor k (the `forward_` name is kept; it governs the backward apertures too): a forward phase or aperture the solver declares infeasible whose elastic repair V, in the units of the feasibility cut it would emit, is at most `max(forward_roundoff_factor · eps · \|rhs\|, k · feasible_eps)` is feasible within tolerance — no fcut, no backtrack, no re-solve: the real-cost elastic solution (original costs + priced state slacks) is the phase's solution, or values the aperture; log `NUMERICAL_ACCEPT`, counted as `numerical_accepted=` in the iteration line; while it can run, a phase the solver proves infeasible goes straight to the elastic filter (no confirming second algorithm); `0` drops this part (see `docs/methods/sddp.md` §5.7) |
| `forward_roundoff_factor` | float | `1000` | Numerical accept, roundoff factor c (forward phases and apertures): V ≤ c · eps · \|rhs\| is roundoff of the cut itself (it cannot separate its trial); `0` drops this part, both factors `0` disable the accept |
| `fcut_inward_margin` | float | `0` | Inward safety margin of forward feasibility cuts, in solver feasibility tolerances ε: the cut bound moves inward by `margin × ε × max(1, max abs(π_i)·col_scale_i)`, capped at the row's maximum over the state box, so the next trial state lands strictly inside instead of ε short; cuts off only states within that margin of the boundary, so a case whose only feasible state lies on the boundary becomes infeasible (opt-in; the tolerance snap handles such cycles by default); `plp2gtopt` writes `10` in cases with a Laja or Maule agreement; `0` disables (see `docs/methods/sddp.md` §5.7) |
| `multi_cut_projection` | bool | `true` | Make the `multi_cut` per-state feasibility bounds valid: each bound is replaced by the min / max of that state over the infeasible phase's feasible region with every other incoming state free in its box, and dropped when it no longer cuts off the trial state (another state can supply the shortfall). `false`: the legacy bounds at the elastic repair's values, which can cut off feasible states (see `docs/methods/sddp.md` §5.7) |
| `fcut_deepen` | bool | `true` | Raise the right-hand side of every aggregated forward feasibility cut `π·x ≥ r` to `min π·x` over the infeasible phase's feasible region with every incoming state free in its source box (one LP re-solve per cut): the cut then supports that region instead of shaving the current vertex, which ends the vertex-by-vertex backtrack over many substitutable states; `false` keeps the elastic right-hand side (see `docs/methods/sddp.md` §5.7) |
| `fcut_skip_implied` | bool | `true` | Skip a forward feasibility-cut row an installed fcut on the same phase already implies (same columns, proportional coefficients, right-hand side no tighter than 1e-7 relative); it is neither installed nor counted as backtrack progress, so the aggregated fallback and the no-progress escalation still act when the previous phase keeps the installed row only to its solver tolerance.  `false` = legacy (see `docs/methods/sddp.md` §5.7) |
| `cut_sign_check` | bool | `true` | Cheap sign check of the optimality cuts after each backward pass (O(nnz) per new cut, no solve): warn when a cut has a positive future-cost slope `d(alpha)/d(state) = −a_x / a_alpha` on a volume-like state (`efin` of Reservoir, VolumeRight, Battery and the other storages: more stored volume should not cost more), above the roundoff floor `1e3·eps·max |slope|` over the cut's volume-like coefficients.  A slope up to the state's own spill cost per unit (Reservoir `spillway_cost` + spill O&M over `flow_conversion_rate`; VolumeRight forfeit is free) is `spill-cost bound (expected)`, on a separate INFO line.  One WARNING per iteration lists the top 10 states above their bound (class, name, purpose — e.g. `up-counter (reset_value)` —, cut count, max slope in USD/hm3, USD/MWh, ...); one INFO line when all slopes are <= 0, and the solve totals at the end.  With `max_async_spread > 0` it runs once at the end of the solve over the whole cut store.  `false` = off.  See [SDDP §4.16.1](methods/sddp.md#4161-cut-sign-check-cut_sign_check). |
| `elastic_energy_alpha` | float | `1.0` | Energy share α ∈ [0, 1] of the elastic slack price under `model_options.elastic_cost_model = energy`, blended WITHIN money units: state i's slack costs `max((1 − α)·b·VOLL + α·VOLL·|f_i|, 1e-3·b·VOLL)` × cost_factor per physical unit (VOLL = `max(1 USD/MWh, demand_fail_cost)`, f_i its energy_equivalent_factor, b = `elastic_base_cost`).  `1` = the per-state energy price, `0` = the uniform price (the `penalty` model); the same price in the Phase-1 filters and the elastic value cut; validated in [0, 1] |
| `elastic_base_cost` | float | unset | Dimensionless uniform weight b of the elastic slack price: the uniform price is `b × VOLL × cost_factor` per physical unit (one scalar shared by all states, > 0).  Unset: the mean |energy_equivalent_factor| over the phase's incoming states with a factor (computed per elastic solve), so the uniform price is VOLL × the mean energy factor; an explicit number overrides it |
| `fcut_box_check` | string | `"clip"` | Box limit of new forward feasibility-cut rows before they are installed on phase p−1. `"clip"`: a row `σᵀx ≥ r` whose coordinate-wise maximum M over p−1's physical state box is below r is installed as `σᵀx ≥ M` (every state with σ ≠ 0 at its favourable bound; state_repair per-link bounds become emin / emax); a set of rows (multi_cut, or new rows plus the fcuts already on p−1) infeasible over that box gets each new bound shifted by its minimal violation (small box LP, min Σ w_k v_k, w_k = 1/‖σ_k‖₁). The residual r − M is the physical shortfall the box cannot cover; it is logged as `BOX_CLIPPED` in `gtopt_fcut.log` (cut units, physical, MWh). `"off"`: install unchanged (legacy) |
| `elastic_algorithm` | string | `"dual"` | LP algorithm of pass 1 of the forward elastic (Phase-1) clone, independent of the forward algorithm: `"dual"` simplex (default; a vertex — barrier's analytic centre of the degenerate bus-dual face prices every electrically coupled basin and spreads the cut over disconnected reservoirs), `"inherit"` (the forward algorithm), `"primal"` simplex, `"barrier"` (primal crossover; then no `elastic_second_pass`), `"auto"` (solver default) |
| `elastic_second_pass` | string | `"dual"` | Second solve of the elastic clones (forward, aperture, accept repair; cold after a barrier-without-crossover or `auto` pass 1 — a warm start keeps the interior point and its dense central duals —, warm after a simplex pass 1); the cut's duals and V are read from it. Not run when pass 1 already was a cold barrier + crossover (`algorithm = barrier` with `crossover` not `none`, or forced barrier + crossover, without a warm start): that pass ends on a vertex and the second pass was another full barrier + crossover of the same clone (owner decision 2026-12-20; e.g. `elastic_algorithm = "barrier"`, the aperture time-out elastic retry). The consumed-nudge retries run with it, and the consumed-nudge retries run with it, never a cold barrier. Barrier + crossover locates a tiny repair V only to its convergence tolerance (~1e-8 relative; Colombia s3 p43 V = 1.2e-8 LP units) and its vertex on a degenerate dual face is arbitrary. `"dual"`: warm dual simplex; `"crossover"`: warm primal simplex; `"none"`: single solve (legacy) |
| `forward_accept_elastic` | string | `"box_clipped"` | What the forward pass does at a no-progress point (`forward_no_progress_stop`: the new fcut on p−1 repeats a trial already seen or does not cut it off). The phase is re-solved once at the incoming state repaired by an elastic clone that keeps the objective. The incoming states stay inside their box [emin, emax]; the shortfall no in-box state can cover is put on the requirement that cannot be met — the phase's installed feasibility cuts (the next phases' requirements, e.g. a withdrawal) get a `+z` slack — so the reading is "the requirement is short by X (Y MWh)", never water above emax. State moves and requirement shortfalls are priced at `demand_fail_cost` × `energy_equivalent_factor` per physical unit (× probability, discount; a requirement row at its cheapest state); the requirement rows are relaxed for the re-solve only, the next phase then repairs the short incoming state without paying that water twice. The penalty is added to the phase opex, so it enters the upper bound (the lower bound is unaffected). Logged as `ELASTIC_ACCEPT` in `gtopt_fcut.log` (physical, MWh, cost). `"box_clipped"`: accept only when this event's fcut was limited to the box of p−1 (`fcut_box_check = clip`, a `BOX_CLIPPED` record: no state of the box repairs p). `"always"`: every no-progress point. `"never"`: declare the scene infeasible (legacy) |
| `fcut_strip_edge_duals` | bool | `true` | Keep box-edge degenerate duals out of the elastic feasibility cuts: a state whose trial sits exactly at its emin / emax is evaluated just inside its box in the elastic clone (1e-5 of the box width). At the edge every dual between 0 and the slack price is optimal and CPLEX / HiGHS return the slack price, so the cut priced states whose move repairs nothing and the previous phase met it by moving one of them (500 fcut cycles on the XM weekly case). The cut stays valid. Not applied under `elastic_mode = state_repair` (PLP parity). `false` = legacy clone |
| `fcut_slack_cost_factor` | float | `2` | Cost factor of the elastic slacks on the phase's installed feasibility-cut rows, relative to the state slack (`row_scale`).  At `1` a cut the incoming state relieves 1:1 ties with the state slack, the fixing-row dual is degenerate (zero) and the scene can end with no usable cut; any factor > 1 breaks the tie and the cut stays valid.  Applied with `fcut_strip_edge_duals`, not under `state_repair`.  `1` = legacy. |
| `fcut_edge_dual_mode` | string | `"nudge"` | Box-edge dual handling of the elastic feasibility cuts (with `fcut_strip_edge_duals`, not under `state_repair`). A state whose trial sits on an edge of its source box has a degenerate fixing-row dual `σ = aᵀλ + μ` (μ = the dependent column's box reduced cost); solvers return the slack price, so every state parked at emin / emax entered the cut. `"nudge"` (default): evaluate edge states just inside the box (`fcut_edge_nudge_shrink`, κ = 0.05: separation ≥ 0.9·V, one extra solve); the only mode with sparse support under every solver (the exact modes below can still return the degenerate bus-balance duals of the electrical coupling: CPLEX dual simplex, any barrier). `"free_bound"`: drop that bound in the clone (redundant there: the outward slack is capped at 0), so μ = 0; same primal and V, no extra solve. `"rc_strip"`: post-process σ − rc(dep) with the corrected intercept; no extra solve. `"both"`: nudge + rc_strip. `"off"`: legacy, also with trial-capped slacks (every other mode leaves the slacks uncapped: a binding cap gives \|σ\| > c and a cut that may not cut its trial). |
| `fcut_edge_nudge_shrink` | float ≥ 0 | `0.05` | When the `fcut_strip_edge_duals` nudge covers the whole elastic repair (a deficit smaller than the nudge), re-solve the clone at the trial for the true repair V, then inside the box with one uniform nudge `max(κ·V / Σ c_k, 10 × feasible_eps)` (LP units; `c_k` the slack prices of the edge states, `feasible_eps` 1e-6 when unset); kept when it still repairs ≥ V/2; the cut cuts the trial by at least (1 − 2κ)·V (0.9·V at the default). The duals are then the interior sensitivities and the cut prices only the states that can repair. Used by `fcut_edge_dual_mode = "nudge"`. `0` = keep the at-trial clone, whose box-edge duals price every state parked at emin / emax (Colombia s3: a 24-reservoir cut met by raising unrelated reservoirs, `forward_no_progress_stop`). Set with `--set sddp_options.fcut_edge_nudge_shrink=K` |
| `share_cut_own_scene` | bool | `false` | `cut_sharing_mode = multicut` / `markov`: the broadcast also re-installs each backward cut on the scene that produced it, which already has it (a repeated row); `false` skips that copy, `true` restores the legacy duplicate |
| `forward_infeas_rollback` | bool | `true` | Delete the cuts of a scene declared infeasible in the forward pass; the run aborts if every failed scene stalls without new cuts |
| `forward_infeas_rollback_scope` | string | `"all"` | Cuts the rollback deletes: `"all"` (every cut of the scene; its master restarts from the α floor, so its raw LB falls) or `"fcuts_only"` (only the feasibility cuts; the optimality cuts come from valid subproblem duals and stay valid whatever the trajectory).  The reported LB is already monotone under `lower_bound_mode = "best"`; `fcuts_only` keeps the master itself from losing its cuts |
| `forward_max_fallbacks` | int | `solver_options.max_fallbacks` | Algorithm-fallback attempts for forward-pass solves |
| `backward_max_fallbacks` | int | `0` | Algorithm-fallback attempts for backward-pass and aperture solves (0 = fail at once) |
| `backward_resolve_target` | bool | `true` | Re-solve phase t at the trial state before building the cut for phase t−1, so cuts added earlier in the same backward pass are reflected.  Keep it on with `forward_sampling_mode = "resampled"`: without the re-solve a cell whose forward pass drew another scene has no cut data at its own realization and its cut is dropped (about (N−1)/N of the cells; warned at start-up) |
| `max_async_spread` | int | `0` | **Experimental**: a graceful stop (SIGTERM, stop file) loses the output of the scenes that have not run their simulation pass, and runs are not reproducible; keep `0` for production.  Asynchronous scenes (with `cut_sharing_mode = none`): maximum iteration spread between the fastest and slowest scene; `0` = synchronous.  The stop rule is the synchronous one; a scene stops on its own gap only when stationarity is disabled and the run is risk neutral ([SDDP §convergence](methods/sddp.md)) |

### Apertures (Backward-Pass Sampling)

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `apertures` | array of UIDs | -- | Aperture UIDs (absent = from Phase, `[]` = pure Benders) |
| `aperture_directory` | string | -- | Alternate data directory for aperture scenarios.  A table there that cannot be converted (e.g. a text `value` or a non-integer `uid`) is an input error that names the file |
| `num_apertures` | int | -- | Keeps N apertures per phase out of its wettest → driest order (`aperture_order`; unset = all, `0` = pure Benders); `aperture_selection_mode` says which N |
| `aperture_selection_mode` | string | `"strata"` | How `num_apertures` picks from the M ordered apertures: `"head"` (alias `first`: the N wettest), `"stride"` (alias `spread` / `interleave`: positions `round(i·(M−1)/(N−1))`, the wettest and the driest included, N = 1 the middle entry; rounded since 1.5.0, truncated before), `"tail"` (alias `last`: the N driest), `"strata"` (default since 1.5.0, plain SDDP and every [cascade](methods/cascade.md) level: N ranges around the quantile points of the wetness order at cumulative water Σ p·E = j/(N−1) of the list's water (cumulative probability when the phase has no positive water; two quantiles in one wet aperture count once); each range weighted by its own probability (never moved or rescaled) and represented by its median aperture, moved to wetter apertures of the same range only when the subset would be drier than the whole list, at the least excess — never drier, as close as possible; the wettest/driest are not forced in and subsets are not nested in general; N = 1 is the wettest with the whole probability; needs `aperture_order = "auto"` energies, else it selects like `stride`), `"strata_probability"` (as `strata`, the points at cumulative probability j/(N−1)). The picked entries keep their own weights (`Phase.aperture_probabilities`, else `probability_factor`), renormalised over the picks |
| `aperture_quantile` | number | -- | Quantile selection: with `num_apertures = N`, keep the N entries of the wettest → driest `Phase.apertures` list nearest this exceedance probability in [0, 1] (`0.10` = the P10 hydrology, `0` = the wettest = `head`, `1` = the driest). Each entry covers its share of the cumulative weight (`Phase.aperture_probabilities` when given, equal weights otherwise); the centre is the entry whose interval holds the quantile, and the window grows to the neighbour whose interval midpoint is nearer (ties to the wetter side). Replaces `aperture_selection_mode` when set; no effect without `num_apertures`. Like the other selections it relies on the wettest-first order of `Phase.apertures`. Per cascade level too (`level_array[i].sddp_options.aperture_quantile`) |
| `aperture_order_check` | string | `"warn"` | Wetness-order safeguard for the sub-selection above: `head` / `tail` / `stride` assume `Phase.apertures` is written wettest → driest (the documented contract; `plp2gtopt` sorts it that way). An arbitrary-order list silently makes `head` train on the driest opening (gtopt_upme_e12: LB 3× UB from exactly this). When sub-selection is active, the validation pass scores each listed aperture by its per-phase inflow energy (Σ `Flow.discharge` over the phase's blocks, by the aperture's `source_scenario`) and warns per offending phase — naming the phase, the selected aperture and its inflow-energy ratio vs the wettest/driest — when the picked extreme is not the wetness extreme. `"off"` disables. Advisory only: the check itself never changes the selection. With `aperture_order = "auto"` (default since 1.5.0) a phase list gtopt can rank is selected through its own index, so the per-phase warning is only issued for `"given"` cases (and phases without a list of their own); the "could not verify" warning stays. Only inline per-scenario inflow arrays can be scored; a phase whose active inflows are file-backed cannot be ranked, and when the check is on (not `"off"`) that unrankable case is reported once as a warning instead of passing silently — converted cases are file-backed almost always, and a silent skip hides exactly the misordered `Phase.apertures` the check exists to catch. The warning names the phase and suggests sorting the aperture list by per-phase inflow energy in the converter or silencing it with `aperture_order_check="off"` |
| `aperture_order` | string | `"auto"` | Whose wetness order `num_apertures`, `aperture_solve_order` and `aperture_failure_value = wettest` follow. `"auto"`: gtopt ranks each phase's own `Phase.apertures` list (2+ entries) wettest → driest by the inflow energy of `aperture_order_check` (equal energies by ascending uid) and keeps the ranking as a per-phase index — the list and the aperture data are never reordered; a phase it cannot rank (no scenario-varying inflow, unreadable data, no spread) or without a list of its own keeps its order. One INFO line per LP build names how many phases were re-ranked. `"auto"` is the default for every case (the converters do not write the option); set `"given"` by hand to keep a list's order as written |
| `aperture_solve_order` | string | `"reverse"` | Order in which the picked apertures of a (scene, phase) are solved (the warm chain): `"given"` (the wetness order, wettest first), `"reverse"` (driest first), `"uid"` (ascending uid, PLP's order). `given` / `reverse` are monotone sweeps of the wetness order: each re-solve after a chunk's first is a dual-simplex warm start from the previous aperture's basis, and parallel chunks are contiguous slices, so neighbouring hydrologies should need fewer pivots. Same aperture set and weights; only the pivot path changes |
| `dependent_hydrology_mode` | string | `"apertures"` | How the backward pass treats stages flagged `Stage.dependent_hydrology` (PLP `FDesh`): `"apertures"` re-draws only the flows marked `Flow.independent_hydrology` there, every other flow keeps the scene's forward inflow; `"off"` ignores the flag (every flow follows the aperture in every stage). No effect without flagged stages; `persistent` = `apertures` plus PLP's pricing of a dependent phase (only the scene's own future-cost column under `multicut`) |
| `aperture_system_file` | string | -- | Planning JSON whose `system` replaces the forward system in the backward aperture solves (a cheaper model with the same state elements). Overridden by `CascadeLevel` / `Phase.aperture_system_file` |
| `aperture_solve_mode` | string | `"warm"` | Per-aperture solve and cut recovery: `"cold"`, `"warm"` (re-optimise the chunk-resident basis), `"reduced_cost"` (barrier without crossover), `"dual_shared"` (one representative solve, the other cuts synthesised), `"screened"` (`dual_shared` plus exact re-solves of the loosest cuts). `cold` / `reduced_cost` clear the basis between apertures, so HiGHS solves them really cold (bounds and paths can differ from releases before 1.4). Under `warm`, `aperture_dedup` and `aperture_solve_order` change the warm-start chain and can change the SDDP path at dual-degenerate trial states; the cuts stay valid. See [SDDP §4.4](methods/sddp.md) |
| `aperture_screen_count` | int | `2` | `screened` only: synthesised cuts re-solved exactly |
| `aperture_seed_basis` | bool | `false` | Seed each iteration's first aperture from the previous iteration's basis (vertex modes only; read by `backward_seed_source = auto`) |
| `aperture_warm_presolve` | bool | `false` | Keep solver presolve on for the warm aperture re-solves (apertures 2..N of a chunk). CPLEX crushes the resident basis through presolve; HiGHS drops it, so keep `false` there. Measured 2026-12-06 with CPLEX 22.1.1 on CEN 2y (2 iterations, `basis_cross_mode = off`; two hosts, CPLEX calls logged): `true` does set `PREIND = 1` on every warm solve, but the deterministic work is identical to `false` (same ticks, same simplex iterations per aperture, same bounds to the last digit): with `ADVIND = 1` and a resident basis CPLEX re-optimizes without presolving. Neutral, so the default stays `false` |
| `backward_update_lp` | bool | `false` | Re-evaluate the volume-dependent coefficients (turbine production factor, seepage, discharge limit) at the forward solution before the backward / aperture solves of the same iteration (legacy). Default `false`: the backward LPs keep the coefficients the forward LP solved with, so each cut is built from the LP the forward solved; they are refreshed by the next forward pass, like PLP `Rendim` |
| `aperture_dedup` | bool | `true` | Solve identical backward apertures of a (scene, phase) once, with the summed weight of the copies (same expected cut; exact comparison of every value the aperture writes, after the dependent-hydrology rule). Phases whose aperture list repeats a hydrology are reported (N apertures, K distinct): a modelling problem of the case. `false` solves every listed aperture and reports nothing |
| `aperture_infeasibility` | string | `"feasibility_cut"` | Proven-infeasible backward aperture: `"feasibility_cut"` (alias `"fcut"`): elastic feasibility cut built at phase s and installed on phase s-1 at the iteration boundary (active from the next forward pass); the cell's optimality cut follows `aperture_fcut_cell_cut`; when the cut cannot be built the aperture falls back to drop with a WARNING.  `"feasibility_cut_reforward"` (alias `"reforward"`): PLP `plp-fasedual.f` handling — the cut is installed at once on phase s-1 of the same scene, the scene's forward pass is re-run (s-1..s, or s-1..T after `aperture_fcut_reduced_iterations`) and the apertures of s are re-solved before the optimality cut is built; capped by `fact_max_cycles`, then drop.  `"drop"`: drop the aperture; the cell's expected cut follows `aperture_drop_weighting` (the 1.2.0 behaviour renormalised it). See [SDDP §4.4](methods/sddp.md#feasibility-cuts-for-infeasible-apertures-aperture_infeasibility) |
| `aperture_fcut_reduced_iterations` | int | `10` | With `feasibility_cut_reforward`: iterations (0-based, counted from the solve's first) whose re-forward covers phases s-1..s only (PLP `DualFactIter`); later iterations re-forward s-1..T and restart the scene's backward at T.  `0` = always the full window |
| `aperture_fcut_after_drops` | int | `0` | With `feasibility_cut`: an aperture is dropped on its first N proven infeasibilities in a (scene, phase) and gets feasibility cuts from the (N+1)-th on (INFO when it switches); `0` (default since 2026-12, was `2`) = the L-shaped rule from the first infeasibility. The dropped cells of the soft window follow `aperture_drop_weighting`. Counters restart per solve / cascade level |
| `aperture_failure_value` | string | `"wettest"` | Value of an aperture that stays failed (no optimality cut: proven infeasible, past the repeat cap, timed out, abandoned).  `"wettest"` (default since 1.4, alias `"cheapest"`): a PROVEN-infeasible aperture TRANSFERS its whole probability to the per-aperture cut of the nearest FEASIBLE aperture on the wet side of its cell's ordered wetness list — the feasible aperture with the greatest rank strictly smaller than the failed one's in the wettest → driest `Phase.apertures` list — by ADDING its probability to that cut's weight in the cell's expected optimality cut: no new row, no renormalisation, the cell keeps its full mass (several failures may collapse on one target, accumulating there; a memo-hit duplicate uid transfers once).  A proven-infeasible aperture still gets its feasibility cut in the same iteration; the infeasibility is the feasibility cut's job, the optimality cut keeps the low feasible values, never a value inflated by elastic penalties or a pessimistic guess.  Valid under-estimator: the cost-to-go is non-increasing in the inflow, so for a wetter target t c_t(x) ≤ Q_t(x) ≤ Q_k(x) and the transferred expectation stays below the true cell cost-to-go; tighter than the 1.4.0 wet fill, which valued every failure with the cut of the WETTEST feasible aperture — the nearest wetter one carries a higher valid cut.  When no feasible aperture is wetter than the failed one (it is the cell's wettest, or nothing solved): `stale`, else `drop_weighting` (WARNING per cell).  `"drop_weighting"` (before 1.4): dropped, cell cut per `aperture_drop_weighting`.  `"elastic"`: every failed aperture left without a feasibility cut (proven infeasible past `aperture_fcut_max_repeats` or with an unbuildable cut, in the `aperture_fcut_after_drops` soft window, timed out, abandoned, non-optimal) is solved elastic (state links relaxed with slacks priced in money at VOLL = `demand_fail_cost` × energy factor × probability × discount, the `elastic_cost_model` / `elastic_energy_alpha` price, original objective kept) and its value + fixing-row duals give a valid cut (the elastic LP is a relaxation); else `"stale"`; else `drop_weighting`.  While the aperture still gets a feasibility cut it is not valued (no double cut); a valued soft-window infeasibility still counts toward `aperture_fcut_after_drops`.  `"stale"`: the last optimality cut of the same (scene, phase, aperture); else `drop_weighting`.  **Unrecoverable apertures (any value of this option):** with feasibility cuts active (`aperture_infeasibility = feasibility_cut*`), a failed aperture that no feasibility cut can recover — proven infeasible and already hard (past `aperture_fcut_after_drops`) with no cut built (null cut, repeat cap, unbuildable), or timed out / abandoned / non-optimal — always takes the real-cost elastic value cut described under `"elastic"` (null feasibility cuts included: with a repair V ≈ 0 that cut is the aperture's true cost); `"wettest"`, `"stale"` and `"drop_weighting"` apply only while feasibility cuts are still in progress (soft window) or when that elastic solve fails.  A valued aperture keeps its full probability and is not counted as dropped (`aperture_drop_tolerance`, weight lost); the run summary counts them.  Default = the `aperture-failure-value` line of `gtopt-defaults.conf` |
| `aperture_drop_weighting` | string | `"lower_bound"` | Expected optimality cut of a (scene, phase) cell with dropped apertures (`drop` mode, the soft window of `aperture_fcut_after_drops`, and every fallback: cut not buildable, time-out, abandoned solve). `"lower_bound"`: keep the probability mass, α ≥ Σ_F pₖcₖ + Σ_D pₖ·L, L = 0 when `alpha_floor_mode = "auto"` proves the future cost ≥ 0 (`alpha_min` too, the larger that holds, only with `aperture_drop_floor_alpha_min`); without a floor the cell installs no cut that iteration.  Apertures with no source scenario count as dropped mass.  `"skip_cut"`: no optimality cut.  `"renormalise"` (alias `"renormalize"`): the pre-2026-12 cut renormalised over the feasible apertures — possibly invalid (overestimates Q when the cheap apertures are the infeasible ones), tagged `rcut`, counted in the run summary / `solver_status.json`, WARNING once per run. See [SDDP §4.4](methods/sddp.md#infeasible-apertures-drop-and-rescale) |
| `aperture_fcut_cell_cut` | string | `"lower_bound"` | Optimality cut of a (scene, phase) cell whose infeasible apertures produced feasibility cuts.  `"lower_bound"`: with `aperture_drop_weighting = "lower_bound"`, the cell ALSO installs α ≥ Σ_F pₖcₖ(x) + Σ_D pₖ·L next to its feasibility cuts — original probabilities, every failed aperture (infeasible with or without a cut, timed out, abandoned, non-optimal) at the floor L (0 when `alpha_floor_mode = "auto"` proves the future cost ≥ 0; `alpha_min` only with `aperture_drop_floor_alpha_min`); valid under the expected value.  `"skip"`: feasibility cuts only (the L-shaped rule before 2026-12). See [SDDP §4.4](methods/sddp.md#feasibility-cuts-for-infeasible-apertures-aperture_infeasibility) |
| `aperture_fcut_eps` | real | `0` | With `feasibility_cut` / `feasibility_cut_reforward`: outward margin of repeated aperture feasibility cuts (PLP `FactEPS` style).  Only a cut that repeats the previous cut of its (scene, phase, aperture) within `aperture_fcut_repeat_tol` is relaxed: its k-th consecutive repeat, `Σ πᵢxᵢ ≥ r`, gets `r + k·eps·max(1, \|r\|)` (r already holds the elastic repair of the trial state on that aperture; a heuristic that can remove states feasible by less than the margin), so the next trial lands strictly inside the aperture's feasible set; a changed cut is a new cut (no margin, k restarts).  A repeated cut with separation ~0 is kept once the margin separates it.  `0` = off (the cut unchanged). See [SDDP §4.4](methods/sddp.md#feasibility-cuts-for-infeasible-apertures-aperture_infeasibility) |
| `aperture_fcut_max_repeats` | int | `-1` | With `aperture_fcut_eps > 0`: feasibility cuts per (scene, phase, aperture); past it the aperture is dropped (`aperture_drop_weighting`, fallback reason `repetition cap`), or valued by its elastic solve under `"elastic"`.  Counts every proven infeasibility of the triple, changed cut or not; past the cap nothing more is added (no cut, margin or dump).  `-1` = auto = state variables coupling into the phase × 2; `0` = never cut |
| `aperture_fcut_repeat_tol` | real | `1e-4` | With `aperture_fcut_eps > 0`: max normalised distance between a new aperture feasibility cut and the previous one of the same aperture for the new cut to count as a repeat (each row divided by its largest \|coefficient\|; max of the coefficient differences and the relative rhs difference).  1e-4 (to be tuned on real dumps): above the solvers' 1e-6 feasibility tolerance, so cuts from the same elastic vertex are one cut while a vertex change stays a new cut |
| `aperture_fcut_dump_after` | int | `-1` | With `aperture_fcut_eps > 0`: the aperture LP and trial state are saved to `log_directory/aperture_failures` on every proven infeasibility from this count up to `aperture_fcut_max_repeats` (sidecar field `infeasible_repeats`).  `-1` = auto = floor(state variables / 2) + 1; `0` = off.  Independent of `aperture_failure_dump`; same `aperture_failure_dump_max` caps |
| `aperture_drop_tolerance` | real | `0` | Largest fraction of an iteration's backward aperture solves that may be infeasible — dropped (any failure) or replaced by a feasibility cut — and still let a convergence stop (gap, stationary, statistical) through; the stationary stop counts the dropped ones only unless `stationary_stop_with_fcuts` is `false`; the stop is logged with the count and fraction.  `0` = strict (any infeasible aperture blocks the stop); e.g. `0.001` = 0.1 % |
| `aperture_drop_floor_alpha_min` | bool | `false` | Use `alpha_min` as the per-aperture floor L of the probability-preserving cut (`aperture_drop_weighting`, `aperture_fcut_cell_cut`).  Off by default: `alpha_min` bounds the EXPECTED cost-to-go, not each aperture's (two apertures at 0.5 with Q = 0 and 100: α ≥ 50 holds, yet the dropped cheap one at 50 gives 75 > 50), and it is not folded by the scene probability.  Set it only when `alpha_min` ≤ Qₖ(x) for every aperture k and state x |
| `aperture_fcut_sharing` | bool | `false` | With `feasibility_cut`: install each aperture feasibility cut on the scenes of its exchange group (synchronous path only; groups from the exchangeability check — switched off with a warning when no two scenes share one, with `exchangeability_check = off`, or with volume-dependent coefficients) |
| `aperture_rescue` | string | `"numerics"` | Retry of an `abandoned` / `non_optimal` aperture solve: `"numerics"` = one rescue solve on the same clone with presolve off, the backend's robust mode (CPLEX: numerical emphasis, aggressive scaling, Markowitz 0.9, looser tolerances; restored afterwards) and the other algorithm family (barrier + crossover after simplex, dual simplex after barrier), within min(`aperture_timeout` - elapsed, `aperture_timeout` / 2); `"none"` = the legacy cold barrier retry. A timed-out aperture is handled by `aperture_timeout_retry` instead. CLI: `--aperture-rescue` |
| `aperture_timeout_retry` | string | `"elastic"` | Handling of an aperture solve that hit `aperture_timeout`: `"elastic"` = its real-cost elastic clone (original objective, state slacks priced at the elastic energy value) solved cold with ONE barrier + crossover solve (no `elastic_second_pass`), presolve on, in a fresh `aperture_timeout` window (default 30 s, not raised: owner decision 2026-12-20) — zero slack: its value cut is the aperture's cut; positive slack: the same cut as a valid under-estimate (the feasibility-cut path for an aperture already on the staged fcut route); the elastic solve fails: dropped (`timed_out_after_elastic`); `"none"` = dropped (legacy). Saving a time-out LP follows `aperture_failure_dump` (`"no_cut"`: only when left without a cut; `"all"`: also the resolved ones; `"timed_out"`: every time-out and nothing else; the retry outcome is in the sidecar). CLI: `--aperture-timeout-retry`; per level `--set cascade_options.level_array.N.sddp_options.aperture_timeout_retry=none` |
| `aperture_failure_dump` | string | `"no_cut"` | Failed apertures whose clone LP (as solved) is saved to `<log_directory>/aperture_failures/i<it>_s<scene>_p<phase>_a<ap>.lp.zst` with a JSON sidecar (kind, solver, status, solve time, limit, rescue, solver options, trial state, repetition count): `"no_cut"` = apertures that left no valid cut (timed out, abandoned / non-optimal after the rescue, proven infeasible without a feasibility cut); `"all"` = also proven-infeasible apertures; `"timed_out"` = ONLY apertures that hit `aperture_timeout`, whether the elastic retry (`aperture_timeout_retry`) gave them a cut or not (sidecar `elastic_retry` / `elastic_retry_s` / `elastic_retry_solves`), nothing else (no fcut / abandoned / non-optimal apertures, no `aperture_fcut_dump_after` repeat dumps), so the cap is not used up by apertures a feasibility cut fixes; `"none"` = off. Confidential mode writes no dump whatever the mode. CLI: `--aperture-failure-dump` |
| `aperture_failure_dump_max` | int | `20` | Aperture-failure dumps per run (one WARNING when reached), counted separately for the apertures without a valid cut and (`all`) the cut infeasible ones; also the separate count cap of the infeasibility-loop dumps. CLI: `--aperture-failure-dump-max` |
| `infeasibility_dump_after` | int | `-1` (auto) | Infeasibility-loop dumps: a (scene, phase) with T forward elastic events, or a (scene, phase, aperture) with T proven-infeasible solves, is dumped at T, 2T, 3T, ... to `<log_directory>/infeasibility_loops/<pass>_s<scene>_p<phase>[_a<ap>]/n<count>_i<it>/` (compressed LP with the trial state fixed, JSON sidecar with the trial state, the feasibility cuts installed on the source phase and whether the trial state violates each, CPLEX conflict refiner rows). `-1` = auto, T = ceil(`infeasibility_dump_factor` x M), M = the state variables coupling into the phase; N > 0 = explicit T; `0` = off. CLI: `--infeasibility-dump-after` |
| `infeasibility_dump_factor` | float | `1.0` | k of the auto threshold ceil(k x M): a cut loop that has already produced M feasibility cuts for an M-dimensional state is not converging |
| `infeasibility_dump_keep` | int | `3` | Loop dumps kept per key: the first plus the latest K-1 (older ones are deleted) |
| `infeasibility_dump_max_mb` | int | `2048` | Size cap of all loop dumps of a run, MiB; past it (or the count cap) one WARNING, loops are still counted and logged but not written |
| `infeasibility_dump_iis` | bool | `true` | Add the conflict refiner output (CPLEX `CPXrefineconflict`) to the loop dump sidecar |
| `aperture_use_manual_clone` | bool | `true` | Build aperture clones from the flat-LP snapshot (`load_flat`) instead of the backend's native clone, so clones are built in parallel; falls back to the native clone when no snapshot is held |
| `aperture_drop_fcuts` | bool | -- | Deprecated and ignored (a warning is logged) |
| `aperture_timeout` | float | `30.0` | Per-aperture LP solve timeout in seconds (0 = no limit) |
| `aperture_timeout_barrier_factor` | float | `0` | Adaptive time-out of the warm aperture solves: with k > 0 a warm (dual simplex) aperture solve of a (scene, phase) cell gets min(`aperture_timeout`, max(2 s, k x T_ref)), T_ref = wall seconds of a cold barrier + crossover solve of the cell's aperture LP (measured on the cell's first chain start, which is then solved cold instead of from its seed; refreshed as (old + new) / 2 by every optimal barrier + crossover aperture solve of the cell: cold anchors, barrier rescues, the elastic retry). A warm solve stopped by it is a time-out and takes the time-out rescue (`aperture_timeout_retry = "elastic"`: the elastic retry in a fresh `aperture_timeout` window; `"none"`: one cold barrier + crossover re-solve in what is left of `aperture_timeout`). Until a cell has a T_ref its warm solves keep `aperture_timeout`. One INFO line per backward pass (`adaptive aperture time-out ... effective warm limit min / median / max`); the failure sidecars carry `effective_limit_s`. Candidates k = 0.5 or 1; `0` = off (the fixed `aperture_timeout` only). Per level: `--set cascade_options.level_array.N.sddp_options.aperture_timeout_barrier_factor=0.5` |
| `aperture_barrier_after_timeouts` | int | `0` | Warm aperture time-outs of a (scene, phase) cell after which all its apertures are solved directly with barrier + crossover (0 = off) |
| `aperture_timeout_floor` | float | `2` | Shortest adaptive warm aperture time-out in s: the limit is max(floor, k x T_ref) |
| `aperture_barrier_reset` | bool | `true` | A cell on barrier (`aperture_barrier_after_timeouts`) tries one warm dual solve per backward pass and returns to the simplex when it is optimal |
| `save_aperture_lp` | bool | `false` | Save LP files for infeasible apertures to log directory |
| `aperture_chunk_mode` | string | `"per_scene"` | Backward aperture grouping into pool tasks: `"per_scene"` (all apertures of a (scene, phase) in series on one LP clone, warm-start reuse; parallelism capped at the scene count), `"per_aperture"` (one task per aperture, fresh clone, cold solve), `"chunked"` (`aperture_chunk_size` = K per task). CLI: `--aperture-chunk-mode` (see `docs/methods/sddp.md`, "Aperture task grouping") |
| `aperture_chunk_size` | int | -- | K apertures per task for `aperture_chunk_mode = "chunked"` (unset = auto formula). Deprecated as a mode selector when no mode is set: `-1` → `per_scene`, `1` → `per_aperture`, `K > 1` → `chunked` (warning logged); `0` → default `per_scene`. CLI: `--aperture-chunk-size` |
| `aperture_cut_resolve` | bool | `false` | Re-solve the source phase LP after installing each aperture-built cut (an optimality check only; nothing reads that solution). Off by default since 1.2.0 |

**Infeasible apertures.**  By default a proven-infeasible aperture
yields a feasibility cut on the previous phase (see below).  With
`aperture_infeasibility = "drop"`, for a timed-out aperture, and for an
infeasible aperture whose cut cannot be built (WARNING, counted as an
fcut fallback in the end-of-run aperture summary) the aperture is
dropped and the cell's expected cut follows `aperture_drop_weighting`
(default `lower_bound`: dropped apertures enter at `alpha_min`, or the
cut is skipped; the legacy renormalised cut is not a valid lower bound).
With a hard terminal target (`efin` without `efin_cost`) the model lacks
relatively complete recourse and the same aperture is dropped every
iteration.  gtopt warns once
per (scene, phase, aperture) after 3 consecutive drops, reports
`apertures_dropped` per iteration, and never reports `converged` for an
iteration that dropped apertures.  For aperture runs prefer a soft `efin`
(`efin_cost`) — but a meaningful penalty may not be available, and with a
soft target the solution may never reach `efin` (it just pays the
penalty, so the target is silently unmet).  The default
`aperture_infeasibility = "feasibility_cut"` keeps a hard target: once
an aperture has been dropped `aperture_fcut_after_drops` times (default
0, so from its first infeasibility) the backward pass emits feasibility
cuts for it that steer the policy
to states from which every aperture is feasible.  Details:
[SDDP §4.4, *Infeasible apertures*](methods/sddp.md#infeasible-apertures-drop-and-rescale).

Apertures that fail without proving anything (abandoned, non-optimal)
are retried once (`aperture_rescue`); a time-out goes to the elastic
filter with barrier + crossover (`aperture_timeout_retry`); every
failure that leaves the cell
without a valid cut can be saved for debugging (`aperture_failure_dump`),
and a (scene, phase) whose feasibility cuts do not remove the trial state
is dumped with its cuts (`infeasibility_dump_after`).  Taxonomy:
[SDDP §4.4, *Aperture failures, rescue and dumps*](methods/sddp.md#aperture-failures-rescue-and-dumps).

### LP Updates and State Variables

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `update_lp_skip` | int | `0` | Iterations to skip between LP coefficient updates (0 = every iteration) |
| `low_memory_mode` | string | `"compress"` (SDDP/cascade) / `"off"` (monolithic) | One of `off` (aliases `normal`, `uncompress`) or `compress` (`snapshot` and `rebuild` are back-compat aliases for `compress`; see SDDP docs §7.6). CLI: `--memory-saving` |
| `memory_codec` | string | `"auto"` | Compression codec for `compress` mode: `auto` (= zstd level 1), `zstd`, `lz4`, `snappy`, `gzip`, `uncompressed` (alias `none`) |
| `memory_checksum` | bool | `true` | Integrity checksum of the in-memory LP snapshots: each compressed snapshot stores the XXH3-64 of its original bytes (before the cross-scene XOR delta and the codec), and every restore re-hashes the reconstructed bytes and stops the run on a mismatch (RAM bit flip, dedup bug) instead of solving a different LP. `false` keeps the legacy unchecked buffers. CLI: `--memory-checksum on\|off` |
| `release_backends` | bool | `true` | Under `low_memory_mode = off`, release each solver backend after its solve and rebuild it from an uncompressed flat-LP snapshot on the next visit, warm-starting from the saved basis (same as `compress` with `memory_codec = uncompressed`). `false` keeps every LP live (the behaviour before this became the default) |
| `hot_start_cuts_persist` | bool | `true` | The cuts a directory hot start loads (`cut_recovery_mode` != `none`, no `cuts_input_file`) enter the cut store, so `replace` rewrites them into the cut files and the cascade transition hands them over. `false`: LP rows only (the previous behaviour). Never under `append` |
| `setup_honours_stop` | bool | `true` | A stop request (SIGTERM / SIGINT / SIGHUP, sentinel or API stop file) during the α / state-link setup, or between it and the first iteration, ends the run at once: the remaining cells are skipped, nothing is solved, no simulation pass or solution output (exit 5). `false` restores the previous behaviour (the setup runs to completion, then the simulation pass and the output) |
| `release_after_alpha` | bool | `true` | Release each low-memory backend right after α registration; `false` keeps them live until the post-initialisation sweep (previous behaviour) |
| `share_cell_scales` | bool | `true` | Under `compress`, the scenes of a phase share one copy of the cell scale metadata (column / row scale vectors, objective scale types) instead of one private copy per (scene, phase) cell, which each cell's first restore used to create and keep. Every pass hands a released cell's copy back at once. Same values and results; `false` restores one copy per cell |
| `free_solver_scratch` | bool | `true` | Under `off`, free the CPLEX / Gurobi / MindOpt copy-out getter buffers after each forward solve and each iteration; `false` keeps them (previous behaviour) |
| `forward_param_profile` | string | `"warm"` | Solver parameters of a forward solve that got a seed basis (`basis_cross_mode` `warm` / `backward_to_forward` / `full_cross`). `warm` (default since 2026-12-18): dual simplex, presolve off and the warm-start sibling (`cplex_warmstart.prm`, `highs_warmstart.opts`) — the first forward solve of each (scene, phase) has no seed and stays cold (the pass method: barrier + crossover), every later one is a dual simplex off the saved basis (with cut rows appended since, slack basic), so the run is "barrier + crossover once, then basis + dual". The seeds are kept per cell in memory, so they survive a `low_memory_mode = compress` reload. Measured on Guatemala `sddp_plp_2025-2026` (36 phases, iterations 2-4, forward solver seconds, HiGHS 1.16.1-dse.3): 569 → 202 (-65 %), identical lower bounds ([SDDP, Warm forward pass](methods/sddp.md#warm-forward-pass)). `main`: the forward pass's own method and parameters (main `param_file`, e.g. `solvers/cplex.prm`, plus the typed `forward_solver_options`); a barrier forward (the SDDP pass default) never reads the seed, so the run warns and the warm-start summary counts it as `seed unused by barrier` |
| `forward_warm_fallback_ratio` | real | `0` | Warm forward guard. Per (scene, phase) cell each warm forward solve (seed basis + simplex) is timed against the cell's last cold forward solve; after two consecutive warm solves slower than this factor times the cold one, the cell's next forward solve skips the seed (cold: barrier + crossover), which re-captures a fresh basis and cold reference, and the warm solves resume. One slow warm solve never trips it. An INFO line `SDDP Forward [iN]: warm forward guard: K cell(s) ...` reports the trips. `0` = off (default since 2026-12-19: the guard decides on wall seconds, so with it on two runs of the same case can take different forward vertices and cuts — not reproducible bit for bit; it was `2.0`) |
| `backward_seed_source` | string | `"auto"` | Seed basis of the first solve of each backward aperture chain (the later apertures of a chain re-solve warm off the resident basis anyway). `auto`: the previous first-aperture basis under `aperture_seed_basis` (unless `basis_cross_mode` is `forward_to_backward` / `full_cross`), else the cell's forward basis when the forward solve is a vertex (the default; `auto` never turns the forward crossover on itself, an interior forward leaves the chain start unseeded) — since 2026-12-19; before, `basis_cross_mode = off` (the CPLEX default) left the chain start unseeded (barrier), what `none` keeps. `forward`: the cell's forward basis of this iteration whatever `basis_cross_mode` is (the forward pass captures it; it is not seeded itself unless the mode says so). `previous`: the previous iteration's first-aperture basis (iteration 1: barrier + primal crossover). `none`: no seed (the backward pass method, barrier by default). A seeded start is a dual simplex, cut rows appended since the capture enter slack basic; the bases survive a `low_memory_mode = compress` reload ([SDDP, Warm backward chain start](methods/sddp.md#warm-backward-chain-start)) |
| `backward_warm_fallback_ratio` | real | `0` | Backward warm guard: per cell, each seeded backward chain start is timed against the cell's last cold one (or its cold forward solve while there is none); two seeded starts in a row slower than this factor make the next one cold. An INFO line `SDDP Backward [iN]: backward warm guard: K cell(s) ...` reports the trips. `0` = off |
| `forward_crossover_with_simulation` | bool | `true` | Training forward pass crosses over (`auto`) when a simulation pass follows, so training and simulation walk the same vertex (the 2026-12-06 behaviour, default). `false`: barrier without crossover unless the vertex is consumed (see [Forward-pass crossover](#forward-pass-crossover)); the final simulation pass always crosses over |
| `algorithm_switch_iteration` | int | `0` | Mixed LP algorithm schedule. `N > 0`: the first `N` training iterations of the run (of each cascade level: the count restarts at every level) solve with the configured forward / backward algorithms (e.g. barrier); from iteration `N` on both passes solve with `algorithm_after_switch` and `advanced_basis` on, warm-started from the bases saved per (scene, phase) cell. With `basis_cross_mode = off` the run uses `full_cross` from iteration `N - 1` on, and that iteration crosses over when its solve would stay interior, so the first post-switch solves start from a vertex basis. One INFO line marks the switch; the `SDDP Effort` lines name the algorithm of each pass. `0` = off. See [SDDP, Mixed algorithm schedule](methods/sddp.md#mixed-algorithm-schedule) |
| `algorithm_after_switch` | string | `"dual"` | LP algorithm of both passes from `algorithm_switch_iteration` on: `dual` (default), `primal`, `barrier`, `default` |
| `simulation_state_mode` | string | — | Removed in 1.5.0 (1.4.0 option): still parsed so 1.4 inputs load, ignored with a validation warning.  The simulation pass re-optimises its states; see [Simulation pass states](#simulation-pass-states) |
| `simulation_ub_check` | string | `"warn_and_unconverge"` | Simulation vs last training upper bound: a relative departure above `convergence_tol` warns; `warn_and_unconverge` also reports the run as not converged (`solver_status.json` `converged: false`, `simulation_ub_mismatch: true`), `warn` keeps the status, `off` skips the check |
| `basis_cross_mode` | string | `"off"`, except HiGHS and CPLEX, where an unset value defaults to `"full_cross"` (CPLEX since 2026-12-19) | Simplex-basis reuse between the forward and backward solves of a (scene, phase): `off`, `warm`, `forward_to_backward`, `backward_to_forward`, `full_cross`. Correctness-neutral. The HiGHS-conditional default: with `off` HiGHS re-solves every pass cold (`choose` → IPM+crossover, ~2 s per phase cell on guatemala sddp_plp) while a cross-pass seed makes the same solve a warm dual re-solve — measured -30..-32 % solver time, identical convergence (gtopt 1.4 + HiGHS 1.16.1 A/B, unit_study_demo and emin_ramp inflow_sddp); CPLEX: the backward chain start is seeded from the forward basis whatever the mode (`backward_seed_source = auto`), so the mode only decides the forward solve, and a warm dual simplex off the backward basis (`forward_param_profile = warm`) costs less solver time than a cold barrier + crossover, with the same bounds (national 2y case, 3 iterations). The `off` default stays for the other backends, which have no basis save/restore. An explicit value, even `off`, always wins |
| `lp_debug_passes` | string | `"forward,aperture"` | With `lp_debug = true`: SDDP passes whose LPs are dumped (`forward`, `backward`, `aperture`, `all`) |

### Work Pool Swap Gate

These two fields live in `sddp_options` but apply to **every** work pool
of the run (LP build, SDDP forward/backward, monolithic, output writing).
The other pool limits are command-line only: `--cpu-factor` (thread
over-commit, default 4), `--cpu-quota`, `--memory-limit` and
`--memory-quota` (see [Usage](usage.md#command-line-reference)).

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `pool_max_process_swap_mb` | float | `2048` | Process swap usage (`VmSwap`, MB) at/above which the pool throttles task dispatch — but **only while `VmSwap` is still growing** (see next field). `0` = gate off. CLI: `--swap-limit` |
| `pool_swap_growth_mb` | float | `64` | `VmSwap` growth (MB per 5 s window) above which the process counts as actively swapping. `0` = any net growth counts. CLI: `--swap-growth` |

`VmSwap` counts pages that *are* on swap, not pages being moved.  Cold
pages the kernel evicted because of other load on the host stay there
with no swap I/O at all, so the gate looks at the growth of `VmSwap`
rather than its level: a process with a large but static `VmSwap` is
never throttled.  The pool logs one `swap gate ENGAGED` line (info) when
the gate closes and one `swap gate RELEASED` line, with the reason, when
it opens again (one quiet 5 s window).  Growth is a per-process signal,
so paging caused by other tenants of a shared host does not throttle
this run; the host-wide swap I/O rate is not used.

### Monitoring and Control

| Field | Type | Default | Description |
|-------|------|---------|-------------|
| `api_enabled` | bool | `true` | Write JSON status file each iteration (for monitoring tools) |
| `sentinel_file` | string | -- | File path; if it exists, solver stops gracefully after current iteration |
| `api_stop_auth` | string | `owner` | Which stop files are trusted (`sentinel_file`, `<output>/sddp_stop_request.json`, every method): `owner` = an own regular file, not a symlink, not world-writable, group-writable only when its group is the user's primary group (others are ignored with one warning); `any` = legacy existence test. See [usage.md](usage.md#stopping-a-run-gracefully-stop-file) |
| `api_status_mode` | string | `owner` | Mode of `solver_status.json`: `owner` = 0600, `group` = 0640, `umask` = legacy (`0666 & ~umask`, 0640 under a path sandbox) |
| `simulation_mode` | bool | `false` | Skip training (max_iterations=0), run forward-only policy evaluation |

### Per-Pass Solver Options

| Field | Type | Description |
|-------|------|-------------|
| `forward_solver_options` | `SolverOptions` | LP solver overrides for SDDP forward pass |
| `backward_solver_options` | `SolverOptions` | LP solver overrides for SDDP backward pass |

#### Forward-pass crossover

With a barrier (or solver-default) forward algorithm, the forward pass
runs crossover (`auto`) only where its vertex solution is consumed:

- **plain Benders** (no aperture set resolves: `apertures: []`, or no
  `aperture_array` / per-phase apertures): the cut comes from the forward
  duals or, with `backward_resolve_target: true` (default), from the
  backward re-solve at the forward trial state.  The trial states, the
  upper bound and the re-solve fallback are still the forward solution,
  so the forward stays at the vertex: with an interior forward a CPLEX
  cascade stalled at a 1e-8 gap (UB 0.5 % above the optimum after 200
  iterations);
- **forward basis capture**: `basis_cross_mode` is `warm`,
  `forward_to_backward` or `full_cross`;
- **simulation pass** (default): with
  `sddp_options.forward_crossover_with_simulation: true` and a final
  simulation pass, the training forward pass crosses over too, so it
  walks the same vertex trajectory as the simulation.  On a degenerate
  phase the barrier centre and the crossover vertex are different
  optimal points, and cuts built only around the centre can
  under-estimate the future cost at the vertex: the simulation upper
  bound then overshoots the converged training bound (gtopt2sddp round
  trip: +26.7 % with an interior training forward).  Default `true`;
  `false` (crossover is the expensive part of the forward solve) lets
  the simulation vertex leave the interior training trajectory on a
  degenerate phase (reported by `simulation_ub_check`, see below), and the
  interior forward gives
  weaker cuts on degenerate cases (hydro_thermal_eflow fixed_soft SDDP,
  30 iterations: gap 18.06 % and a −5.22 % simulation/training mismatch,
  vs 13.01 % and 0 % with crossover).

Otherwise (aperture cuts with `basis_cross_mode` `off` or
`backward_to_forward`) the training forward pass is barrier with
`crossover: none`, whether or not a simulation pass follows.  An explicit non-`auto` crossover (`primal` / `dual` / `none`)
in the global `solver_options` (the forward pass takes `crossover` from
it, see [Solver Options Precedence](#solver-options-precedence)) always
wins; simplex algorithms are left
untouched.  With `basis_cross_mode` `warm` / `full_cross` the forward
pass is seeded from a captured basis from iteration 2 on and solved by
warm dual simplex (a vertex anyway); an interior forward solve leaves
no basis to capture, so `crossover: none` there only affects cold
solves — pair it with `basis_cross_mode: off` to run the forward pass
by barrier throughout.  The final simulation pass always crosses over (output duals).
The rule applies per cascade level.

### Simulation pass states

The final simulation pass writes the solution and its duals.  Each
(scene, phase) is solved with crossover from the state its previous phase
left: the simulation re-optimises its states (free).  Its upper bound can
then depart from the last training one, for structural reasons that the
simulation does not repair:

- a phase with a face of equally optimal end states (a spilling
  reservoir: any end volume above some level costs the same against the
  current cuts).  An interior training forward lands in the middle of
  the face and the cuts are built there; a crossover vertex can land on
  its edge, where the cuts still underestimate the future cost.  On the
  gtopt2sddp tiny round trip (2 phases, phase 1 spills) with an interior
  training forward, the training converged to LB = UB = 690,563.10 USD
  while the simulation, at `efin = 100.98`, reported 875,234.83 USD
  (+27 %).  The default `forward_crossover_with_simulation: true` makes
  the training walk the same vertices;
- a sampled training forward pass (`forward_sampling_mode` `apertures` /
  `resampled`): the training UB estimates the cost under drawn inflows,
  the simulation runs on each scene's own inflows;
- infeasible scenes the simulation weights out.

1.4.0 had `simulation_state_mode: training`, which re-ran a departing
simulation with its end states fixed to the last training trajectory.
It did not always work (with a sampled forward pass the fixed states are
unreachable with the scene's own inflows and the pinned phases were
infeasible) and only hid the difference, so 1.5.0 removed it; the key is
still parsed and ignored with a warning.

`simulation_ub_check` (default `warn_and_unconverge`) compares the
simulation upper bound with the last training one: a relative departure
above `convergence_tol` is a warning, and the default also reports the
run as not converged (`solver_status.json`: `"converged": false`,
`"simulation_ub_mismatch": true`).  `warn` keeps the convergence status;
`off` skips the check.

Cuts built from interior forward data — the aperture pass's fallback
cut, or Benders cuts under an explicit `crossover: none` — have their
intercept lowered by `1e-8 · max(1, |z|)` (the barrier relative gap), so
primal–dual gap noise cannot lift the lower bound above the upper bound.

## Solver Options Precedence

Each planning method can specify per-pass solver options that override the
global `solver_options`.  The merge chain (highest priority first):

| Method | Merge chain |
|--------|-------------|
| Monolithic | `monolithic_options.solver_options` -> `solver_options` |
| SDDP forward | `sddp_options.forward_solver_options` -> `solver_options` |
| SDDP backward | `sddp_options.backward_solver_options` -> `solver_options` |

Every field is layered per pass.  The optional fields — tolerances
(`optimal_eps`, `feasible_eps`, `barrier_eps`), `mip_gap`, `mip_gap_abs`,
`time_limit`, `log_mode`, `scaling`, `memory_emphasis`, `mip_polish`,
`barrier_solver`, `hipo_engine`, `mip_lp_algorithm`, `mip_heuristic_effort`,
`mip_root_diving`, `basis_lu`,
`kappa_mode`, `cold_solve_without_basis`, `deterministic_parallel`,
`accept_optimal_infeas`, `dual_pricing`, `dse_carry_over`,
`mip_speed_profile` and `param_file` — win when set.  The plain
fields win when they differ from their "unset" value: `algorithm` other
than `default`, `threads` other than 0, `presolve: false`, `crossover`
other than `auto`, `log_level` other than 0, `max_fallbacks` other than
2, `advanced_basis: true` and `force_barrier_crossover: true`.  A field
omitted in a per-pass block keeps the global value (and, for the SDDP
passes, the pass defaults: barrier, 1 thread).  The SDDP passes take
their fallback counts from `sddp_options.forward_max_fallbacks` /
`backward_max_fallbacks` when set.  The same rule applies to the
per-level `forward_solver_options` / `backward_solver_options` of a
cascade level, and to `--set <pass>.solver_options.<field>=…`.  SDDP logs
the resolved options of each pass at start (`SDDP: forward solver
options: …`).

Before 1.4.0 the plain fields of a per-pass block were silently
ignored.  A case that carries an old plp2gtopt block such as
`forward_solver_options: {algorithm: dual, advanced_basis: true}` now
runs that pass by dual simplex; drop the block to keep the previous
(barrier) behaviour.

### JSON Example

```json
{
  "options": {
    "solver_options": {
      "algorithm": "barrier",
      "threads": 4,
      "optimal_eps": 1e-8
    },
    "sddp_options": {
      "forward_solver_options": {
        "time_limit": 600
      },
      "backward_solver_options": {
        "optimal_eps": 1e-7
      }
    }
  }
}
```

In this example both passes run barrier with 4 threads (from the global
options); the forward pass adds a 600 s time limit and keeps the 1e-8
tolerance, the backward pass uses a 1e-7 tolerance and no time limit.

## Variable Scales Precedence

Variable scaling factors are resolved in this order (highest priority first):

1. Global options (`scale_theta` for bus voltage angles; it ENLARGES θ,
   θ_LP = scale_theta · θ, so its `Bus.theta` entry is `1 / scale_theta`)
2. `variable_scales` entries matching by `(class_name, variable, uid)`
3. `variable_scales` entries matching by `(class_name, variable, uid=-1)` (wildcard)
4. The automatic storage energy scales (`auto_scale`, `auto_scale_batteries`,
   `auto_scale_storage`): added only for elements without an entry of
   rank 2 or 3, so an explicit entry always wins
5. Default scale = 1.0

### JSON Example

```json
{
  "options": {
    "model_options": {
      "scale_theta": 1000
    },
    "variable_scales": [
      {"class_name": "Reservoir", "variable": "energy", "uid": -1, "scale": 1000.0},
      {"class_name": "Battery", "variable": "energy", "uid": 1, "scale": 10.0}
    ]
  }
}
```

## Merge Semantics

When multiple JSON files are passed to gtopt, their `"options"` sections are
merged left to right.  For each field:

- **Optional scalars**: the last file that sets the field wins
  (unset fields in later files leave earlier values alone)
- **Sub-objects**: merged recursively (same rule per field)
- **Non-optional `solver_options` fields** (`algorithm`, `threads`,
  `presolve`, `log_level`, `crossover`, `max_fallbacks`): the first file
  wins
- **`variable_scales`**: appended (later files add entries, earlier entries
  take precedence for the same key)

### Precedence layers

The more explicit, the closer to the run, wins:

1. **Dedicated CLI flags** (`--solver highs`, `--output-format csv`)
2. **`--set`** (`--set use_single_bus=true`; the last `--set` of a key wins)
3. **JSON files** (last file that sets a field wins, see above)
4. **Config file** (`.gtopt.conf` `[gtopt]` section; only fills fields the
   layers above left unset)
5. **Built-in defaults** ([the defaults file](#built-in-defaults-file))

## MainOptions (CLI-only)

`MainOptions` is used only by the standalone binary and is not part of the
JSON interface.  It carries all CLI-parsed values plus the list of planning
files.

| Field | CLI flag | Description |
|-------|----------|-------------|
| `planning_files` | positional / `-s` | System JSON file paths |
| `solver` | `--solver` | LP solver backend |
| *(start-up only)* | `--plugin-check` | What a failed solver-plugin integrity check does (`error` / `warning`) |
| `policy_file` | `--policy FILE` | Signed run policy to verify and enforce (`integrity_options.policy_file`) |
| `decrypt_key_file` | `--decrypt-key-file FILE` | Operator key file that opens sealed inputs (`integrity_options.decrypt_key_file`) |
| `encrypt_outputs` | `--encrypt-outputs` | Seal every output in confidential mode (`integrity_options.encrypt_outputs`) |
| `bidder_keys_dir` | `--bidder-keys-dir DIR` | Allow-list of signer public keys of sealed inputs (`integrity_options.bidder_keys_dir`) |
| *(start-up only)* | `--config FILE` | Option-defaults file (instead of `$GTOPT_CONFIG` / `~/.gtopt.conf`) |
| *(any option)* | `--set key=value` | Set any planning option (see below) |

The full flag list is in the [Usage Guide](usage.md#command-line-reference).
There are no `--method`, `--demand-fail-cost` or `--scale-objective`
flags: use `--set method=sddp`, `--set model_options.demand_fail_cost=500`
or `--set model_options.scale_objective=1000`.

> **`--set` key=value**: all other options are now set via `--set`.
> Examples: `--set use_single_bus=true`, `--set output_directory=results/`,
> `--set solver_options.algorithm=barrier`,
> `--set sddp_options.max_iterations=300`.
>
> **Deprecated aliases** (still work, emit a warning): `-b`, `-k`,
> `-D`, `-F`, `-d`, `-f`, `-C` / `--output-compression`, `-a` /
> `--algorithm`, `-t` / `--threads`, `--sddp-cpu-factor`,
> `--sddp-max-iterations`, `--sddp-min-iterations`,
> `--sddp-convergence-tol`, `--sddp-elastic-penalty`,
> `--sddp-elastic-mode`, `--lp-debug`, `--lp-error`, `--log-directory`,
> `--cut-directory`, `--lp-compression`, `--lp-coeff-ratio`.

## Full JSON Example

```json
{
  "options": {
    "input_directory": "system_data",
    "input_format": "parquet",
    "output_directory": "output",
    "output_format": "parquet",
    "output_compression": "zstd",
    "method": "sddp",
    "lp_debug": false,
    "model_options": {
      "demand_fail_cost": 1000,
      "use_kirchhoff": true,
      "use_single_bus": false,
      "use_line_losses": true,
      "scale_objective": 1000
    },
    "solver_options": {
      "algorithm": "barrier",
      "threads": 4,
      "optimal_eps": 1e-8,
      "feasible_eps": 1e-8
    },
    "sddp_options": {
      "max_iterations": 200,
      "convergence_tol": 1e-4,
      "forward_solver_options": {
        "time_limit": 600
      }
    },
    "lp_matrix_options": {
      "equilibration_method": "ruiz",
      "compute_stats": true
    },
    "variable_scales": [
      {"class_name": "Reservoir", "variable": "energy", "uid": -1, "scale": 1000.0}
    ]
  },
  "simulation": {
    "annual_discount_rate": 0.1
  },
  "system": {
    "future_cost_array": [
      {
        "uid": 1,
        "name": "fcf",
        "cuts_file": "boundary_cuts.csv",
        "valuation": "end_of_horizon"
      }
    ]
  }
}
```

## See Also

- [Usage Guide](usage.md) -- CLI reference and examples
- [Planning Guide](planning-guide.md) -- Step-by-step planning guide
- [SDDP Method](methods/sddp.md) -- SDDP solver configuration
- [Cascade Method](methods/cascade.md) -- Cascade solver configuration
- [Monolithic Method](methods/monolithic.md) -- Monolithic solver configuration

### Water-row dual conditioning (`water_dual_target`) — EXPERIMENTAL

**Experimental, off by default.**  Measured on a 5-year hydrothermal case
(3 SDDP iterations): exact (same LB at iteration 1, unit tests over
none/row_max/ruiz) but no gain in kappa or solver effort with one factor
per reservoir, and a clamp of 1e3 raises the coefficient ratio from ~5e5
to ~5e8.  Keep `k` small.

Reservoir energy-balance rows carry the water value, typically 1e3-1e5
`$/hm3` once boundary / Benders cuts are present, i.e. LP duals 2-3 decades
above the `[1, 100]` band solvers handle best.  Row-max / Ruiz scale rows
by their *coefficients*, not by dual size, and undo any pre-scaling, so the
correction is applied **after equilibration**: the row is multiplied by `c`
(coefficients and bounds) and its stored row scale divided by `c`.

- LP dual becomes `y_LP / c`; the physical dual
  `y_LP * scale_objective / row_scale`, SDDP cut coefficients, outputs and
  saved cuts are unchanged (exactness tests in
  `test_sddp_cut_exactness.cpp`).
- `c = clamp(expected|y_LP| / water_dual_target, 1/k, k)` with
  `expected|y_LP| = water_value_hint * prob*disc * row_scale / scale_objective`.
- Per reservoir: `water_value_hint` (`$/hm3`, default = the state-violation
  cost) and `dual_scale` (explicit `c`, overrides the auto rule).
- Trade-off: the row's coefficients now have max `c` instead of 1 after
  equilibration (spread vs. the junction rows grows by `c`); keep `k`
  small (default 1e3 is an upper bound, 1e1-1e2 is safer).

### KVL row dual conditioning (`kvl_row_scale`) — EXPERIMENTAL

Node-angle KVL rows (`Line.theta`) have duals `dLMP / x_tau`
(1e5-1e7 on congested 220/500 kV corridors).  With `kvl_row_scale` each row
is multiplied after equilibration by `c = clamp(x_ref / x_tau, 1/k, k)`
(same exact mechanism as `water_dual_target`: stored row scale divided by
`c`, physical duals / cuts / outputs unchanged).  Because `y * x_tau` is
invariant per flow column, shrinking the dual by `1/x_tau` inflates the
row's coefficients by the same factor, so only a mild `x_ref` is useful.
**Measured on the same case, the first-order lever is not this option but
`scale_theta`: leave it UNSET (auto = 1 / (3 median(X/V²))).**  A case that
pins `scale_theta: 1` (older plp2gtopt conversions) runs with ~10x higher
kappa.
