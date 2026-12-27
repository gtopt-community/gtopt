# GTOpt Usage Guide

Detailed usage instructions, examples, and reference for the GTOpt solver.

> **Note**: This guide assumes GTOpt is already installed. If you need build
> instructions, see [Building Guide](../BUILDING.md). For detailed input data
> structure specifications, see [Input Data Reference](input-data.md).

## Table of Contents

- [Basic Usage](#basic-usage)
- [Command-Line Reference](#command-line-reference)
- [Configuration File (`.gtopt.conf`)](#configuration-file-gtoptconf)
- [System Configuration File](#system-configuration-file)
- [Input Data Directory](#input-data-directory)
- [Running the Sample Case](#running-the-sample-case)
- [Output Files](#output-files)
- [Advanced Usage](#advanced-usage)
- [Troubleshooting Solver Issues](#troubleshooting-solver-issues)
  - [Known solver issues](#known-solver-issues)
- [Batch Execution](#batch-execution)

## Basic Usage

The simplest way to run GTOpt is to pass a system JSON file:

```bash
gtopt system_config.json
```

The system file defines the power system (generators, demands, buses, lines),
the simulation parameters (stages, blocks, scenarios), and solver options. By
default, input data is read from the directory specified inside the JSON and
output is written to `output/` next to the JSON file (see
[Where the output goes](#where-the-output-goes)).

### Where the output goes

One rule covers every way of choosing the output directory:

| Given by | Relative to |
| -------- | ----------- |
| the command line: `--set output_directory=DIR` (or the deprecated `-d DIR`) | the current directory |
| `options.output_directory` in the planning JSON | the JSON file's directory |
| nothing (default) | `output/` next to the JSON file; `results/` inside the case directory when gtopt is given a directory (`gtopt case/`) |

The command line wins over the JSON.  `--set output_directory=.` and
`-d .` both write into the current directory, and `gtopt case/` and
`gtopt case/case.json` both honour the case's `options.output_directory`.
`--set input_directory=DIR` follows the same rule (CWD-relative), while
a JSON `input_directory` is relative to the JSON file.

The case argument may take several forms:

| Argument | Planning file used |
|----------|--------------------|
| `case.json` | That file |
| `case` (no such file) | `case.json` |
| `case_dir/` | `case_dir/case_dir.json`; when that file is missing, a sibling `case_dir.json` |
| `.` or `..` | The JSON named after that directory: `gtopt .` inside `ieee_9b/` uses `./ieee_9b.json` |
| *(none)* | `<name of the current directory>.json` in the current directory |
| `case.json.zst` / `case.json.gz` | That file, decompressed in memory |

Wherever a `case.json` is looked up and missing, `case.json.gz` and then
`case.json.zst` are used instead (see
[Compressed JSON files](input-data.md#compressed-json-files)).

With a directory argument, the input directory is the case directory,
results go to `<case_dir>/results` and SDDP cuts to `<case_dir>/cuts`,
unless `input_directory`, `output_directory` or
`sddp_options.cut_directory` is given with `--set`.

### Common patterns

```bash
# Run with a specific output directory
gtopt system_c0.json --set output_directory=results/

# Run with a separate input directory
gtopt --system-file config.json --set input_directory=data/

# Run quietly (no log output)
gtopt system_c0.json --quiet

# Run with verbose logging
gtopt system_c0.json --verbose

# Output results in Parquet format instead of CSV
gtopt system_c0.json --set output_format=parquet
```

## Command-Line Reference

System files can be passed as positional arguments or with `-s`/`--system-file`.
Multiple system files can be provided and will be merged.

| Short | Long Flag | Argument | Description |
| ----- | --------- | -------- | ----------- |
| `-h` | `--help` | | Show help message and exit |
| `-V` | `--version` | | Show the program version and the git revision it was built from (see below), then exit |
| `-v` | `--verbose` | | Activate maximum verbosity (trace-level logging) |
| `-q` | `--quiet` | `[=arg]` | Suppress all log output to stdout |
| `-S` | `--stats` | `[=bool]` | Print LP coefficient statistics and system statistics before and after solving |
| `-s` | `--system-file` | `arg` | System JSON file(s) to process (also accepted as positional args) |
| `-l` | `--lp-file` | `arg` | Save the LP model to a file (stem; `.lp` or `.mps` added; a trailing `.mps` selects MPS) |
| | `--lp-format` | `arg` | Format of the `--lp-file` dump: `lp` (default) or `mps` |
| | `--lp-label-style` | `arg` | Label style of the dumped LP: `compact` (default; element UIDs) or `extended` (ASCII-fied element names). Same as `--set model_options.lp_label_style=<style>` |
| | `--lp-scales` | `[=arg]` | Also write the scale factors of the dumped model: `summary` (JSON `<lp-file>.scales.json` only) or `full` (the default without a value: JSON plus Parquet tables of the scaled columns and rows); see [LP scales](lp-scales.md) |
| `-j` | `--json-file` | `arg` | Save the merged system configuration to a JSON file |
| `-e` | `--matrix-eps` | `arg` | Epsilon for matrix sparsity (coefficients below this are zero) |
| `-c` | `--lp-only` | `[=arg]` | Build the LP model and exit without solving |
| | `--check-options` | `[=arg]` | Resolve the options from every source (`.gtopt.conf`, planning JSON, `--set`, CLI flags), run every input check on the planning and its tables (bounds, values, references), print the effective `options` block as JSON on stdout and exit (0 = valid, 2 = invalid) without loading a solver, building or solving any LP.  run_gtopt and every converter have the same flag (`gtopt_shared.check_options`): parse, validate, print the options as JSON, exit 0 or 2 |
| `-T` | `--trace-log` | `[=FILE]` | Write trace-level log messages to `FILE`; `-T` alone names it `<log_directory>/trace_<N>.log`, paired with the run's `gtopt_<N>.log` |
| | `--solver` | `arg` | LP solver backend: `clp`, `cbc`, `cplex`, `highs`, `gurobi`, `mindopt`, `scip`, `cuopt`. Auto-detected by default (priority `cplex > highs > mindopt > cbc > clp`; override with `GTOPT_SOLVER` or this flag). See [Supported Solvers](solvers.md) for limitations |
| | `--list-linear-solvers` | | List the sparse LU backends of the AC power flow (`model_options.ac_check_linear_solver`) and exit |
| | `--solvers` | | List available LP solver backends and exit; shows each plugin's path, build-id and the solver library version it was compiled against and loaded at run time |
| | `--check-solvers` | `[=solver]` | Run the solver test suite against all (or a named) solver, then exit |
| | `--solve-mps` | `FILE` | Read an MPS file (`.mps`, `.mps.gz`, `.mps.zst`), solve it once with the `--solver` plugin and print the status and objective, then exit; honours `--algorithm`, `--threads`, `--mip-gap`, `--time-limit`. See [gtopt --solve-mps](solver-corpus.md#gtopt---solve-mps) |
| | `--plugin-check` | `warning\|error` | What a failed solver-plugin integrity check does: `error` refuses the plugin, `warning` logs and loads it. Overrides `$GTOPT_PLUGIN_CHECK`; the built-in default is `error` (CMake `GTOPT_PLUGIN_CHECK_DEFAULT`). See [Plugin integrity](solvers.md#plugin-integrity) |
| | `--security-checks` | `auto\|full\|light` | Security-check profile: `full` runs every integrity check including the full-file SHA-256 of the solver plugins / libraries at every start, `light` only the cheap ones, `auto` (default) is `full` for an installed gtopt and `light` in a build tree. Overrides `$GTOPT_SECURITY_CHECKS` and `integrity_options.security_checks`. See [Security-check profile](security.md#security-check-profile---security-checks) |
| | `--verify-binary` | | Before the run, compare the gtopt binary and the solver plugins with the install manifest `<prefix>/share/gtopt/install-manifest.json` (SHA-256 of each file, release signature when present); a difference or a missing manifest stops the run (exit 2).  Same as `$GTOPT_VERIFY_BINARY=1`; always on under `--security-checks full`.  See [Install manifest](security.md#install-manifest---verify-binary) and [certification spec, 4.3](design/certification-spec.md#43-install-manifest) |
| | `--plugin-trust` | `standard\|strict\|permissive` | `strict` (production): load plugins only from the pinned directory, refuse plugin files not owned by root / the running user or writable by group / others, drop solver parameters that name files from every parameter file; every failed plugin check (permissions, allow-list, identity, load, probe) is a hard error with exit code 2, `--plugin-check` is forced to `error` and the overrides are ignored. `permissive` (plugin loading as `standard`) also keeps file-naming solver parameters in CASE parameter files, which the default mode drops. Overrides `$GTOPT_PLUGIN_TRUST`; default `standard` (CMake `GTOPT_PLUGIN_TRUST_DEFAULT`). See [Plugin trust](security.md#solver-plugin-trust---plugin-trust---plugin-allowlist) and [Solver parameter files](security.md#solver-parameter-files) |
| | `--plugin-allowlist` | `FILE` | Load only solver plugins whose SHA-256 is listed in `FILE` (`sha256sum` format); overrides `$GTOPT_PLUGIN_ALLOWLIST` |
| | `--allow-external-plugins` | | Closed by default: solver / NLP / sparse-LU plugins load only from this gtopt's own tree (`<prefix>/lib/gtopt/plugins` of an install, the plugin dirs of a build tree) and a `$GTOPT_PLUGIN_DIR` outside it is ignored with a warning.  This flag (or `GTOPT_ALLOW_EXTERNAL_PLUGINS=1`) searches it anyway, with a warning.  No effect on a sealed gtopt or with `--plugin-trust strict` ([security](security.md#closed-by-default)) |
| | `--strict-loader` | | Refuse to run (exit 2) when `LD_PRELOAD`, `LD_AUDIT` or `LD_LIBRARY_PATH` is set (default: a warning for an installed gtopt, a debug log in a build tree).  Same as `GTOPT_STRICT_LOADER=1` |
| | `--json-lenient` | `[=bool]` | Skip the strict JSON input check and parse planning / user-constraint JSON as before (integer range, value types, number / literal / escape syntax, duplicate members, enum names such as `directive.kind`). By default an invalid value is an error naming the file, the JSON path, the value and its line / column. A number outside the range of a double (`1e309`, `1e-400`) stays an error in lenient mode too (it would parse as infinity). Same as `GTOPT_JSON_LENIENT=1` |
| | `--solver-param-allowlist` | `FILE` | Solver parameter files may set only the names listed in `FILE`; overrides `$GTOPT_SOLVER_PARAM_ALLOWLIST` |
| | `--sandbox-root` | `DIR` | Confine every file the case reads or writes beneath `DIR` (planning JSON, input tables, system / constraint / param files, cuts, basis, outputs, logs, dumps); a path outside it, or escaping it through a symlink, is an input error (exit 2). Overrides `$GTOPT_SANDBOX_ROOT`. Off by default. See [Path sandbox](security.md#path-sandbox---sandbox-root) |
| | `--sandbox-read-root` | `DIR` | Extra read-only directory for `--sandbox-root` (repeatable; `$GTOPT_SANDBOX_READ_ROOTS`, colon-separated) |
| | `--sandbox-no-symlinks` | | With `--sandbox-root`: refuse every symlink below the sandbox roots (`$GTOPT_SANDBOX_NO_SYMLINKS=1`) |
| | `--config` | `FILE` | Read option defaults from this `.gtopt.conf`-style file instead of `$GTOPT_CONFIG` / `~/.gtopt.conf`. A `./.gtopt.conf` is used only when named here (see [Configuration File](#configuration-file-gtoptconf)) |
| | `--list-dialects` | `[=name]` | List the naming-dialect aliases (and units) and exit; with a name, only that dialect (e.g. `plexos`) |
| | `--show-defaults` | | Print the built-in option defaults file this binary reads (`<prefix>/share/gtopt/gtopt-defaults.conf`: path, SHA-256, schema version) and every validated default with its doc, then exit.  `--version` prints the same file identity on one line.  See [Built-in defaults file](planning-options.md#built-in-defaults-file) |
| | `--json-schema` | `[=type]` | Print the JSON Schema (draft 2020-12) of the input model and exit: without a type, the full `Planning` scheme (options, simulation, system and every element type, one `$defs` entry per type); `options` for `PlanningOptions` only; any element or option type by snake_case name (e.g. `--json-schema gas_pipe`). Drives the igtopt template (`igtopt --make-template`) |
| | `--dump-case` | | Merge the case files given as arguments with the one multi-file rule (`gtopt::merge_by_uid`, `include/gtopt/merge_by_uid.hpp`: `*_array` members merged by uid, an identical repeat is one element, a different one or one name on two uids of one array is a conflict, other members merged field by field, later file wins, null never overrides) and print one RFC 8785 JSON object `{elements, issues, merged, ok}`; exit `0` when the files merge, `2` on a conflict. Used by `gtopt_shared.merge_by_uid` (the GUIs) |
| | `--merge-rule` | `legacy\|by-uid` | How the planning files of a run are merged: `legacy` (default; each file parsed and appended, any repeated uid is an error) or `by-uid` (the `--dump-case` rule, then one parse; on inputs `legacy` accepts both give the same planning) |
| | `--sddp-num-apertures` | `arg` | SDDP backward-pass apertures per phase: unset (default) = every aperture in the phase's list, `0` = none (deterministic Benders backward pass), `N > 0` = the first `N` of each phase's list. Same as `--set sddp_options.num_apertures=<n>` |
| | `--aperture-chunk-mode` | `arg` | How backward apertures are grouped into tasks: `per_scene` (default), `per_aperture`, `chunked`. Same as `--set sddp_options.aperture_chunk_mode=<name>`; see [Aperture task grouping](methods/sddp.md#aperture-task-grouping) |
| | `--aperture-chunk-size` | `arg` | Apertures per task for `--aperture-chunk-mode chunked` (`auto` or `0` = automatic). Without `--aperture-chunk-mode`, still accepted as the deprecated mode selector (`-1` = `per_scene`, `1` = `per_aperture`, `K > 1` = `chunked`) |
| | `--hot-start` | `[=arg]` | SDDP hot start: load saved cuts (`sddp_options.cuts_input_file`, else the output cut directory); keeps a JSON/`--set` `cut_recovery_mode`, else `replace`; implies cut-only recovery unless `--recover` is given (`--recover=false` loads nothing) |
| | `--aperture-failure-dump` | `none\|no_cut\|all\|timed_out` | Save the LP of failed SDDP backward apertures to `<log_directory>/aperture_failures/` (zstd + JSON sidecar): `none`, `no_cut` (default; apertures that left no valid cut: timed out, abandoned, non-optimal, infeasible without a feasibility cut) `all` (also proven-infeasible apertures) or `timed_out` (only apertures that hit the aperture timeout, rescued by the elastic retry or not). Shorthand for `--set sddp_options.aperture_failure_dump=<name>` |
| | `--aperture-failure-dump-max` | `N` | Cap of failed-aperture dumps per run (default 20). Shorthand for `--set sddp_options.aperture_failure_dump_max=<n>` |
| | `--aperture-rescue` | `numerics\|none` | Retry of an abandoned / non-optimal aperture solve: `numerics` (default; presolve off, numerical emphasis, another algorithm, within half the aperture timeout) or `none` (the legacy cold barrier retry). Shorthand for `--set sddp_options.aperture_rescue=<name>` |
| | `--aperture-timeout-retry` | `elastic\|none` | Handling of an aperture solve that hit the aperture timeout: `elastic` (default; its elastic clone solved with barrier + crossover in a fresh aperture-timeout window: zero slack = value cut, positive slack = under-estimating value cut (feasibility-cut path on the staged fcut route), failure = dropped) or `none` (dropped). Shorthand for `--set sddp_options.aperture_timeout_retry=<name>` |
| | `--infeasibility-dump-after` | `N` | Dump the LP, trial state and installed feasibility cuts of a (scene, phase[, aperture]) every N infeasibilities to `<log_directory>/infeasibility_loops/`: `-1` = auto (the default, N = ceil(`infeasibility_dump_factor` × state variables)), `0` = off. Shorthand for `--set sddp_options.infeasibility_dump_after=<n>` |
| | `--recover` | `[=arg]` | Enable recovery from a previous SDDP run (loads cuts and state variables) |
| | `--fcut-log` | `[=bool]` | Write the SDDP feasibility-cut debug log `gtopt_fcut.log` to the log directory. Same as `--set sddp_options.fcut_log=true` |
| | `--manifest` | `[=bool]` | Write the run manifest `gtopt_manifest.json` (SHA-256 of every input, binary, plugins, options). Same as `--set integrity_options.manifest=true`. See [IntegrityOptions](planning-options.md#integrityoptions-fields) |
| | `--deterministic` | `[=bool]` | Deterministic audit re-run: one solver thread, fingerprint level 3, manifest on. Same as `--set integrity_options.deterministic=true` |
| | `--policy` | `FILE` | Verify the approver's minisign signature of the run policy `FILE` (`FILE.minisig`) against the trusted key, then enforce it; any failure is fatal. Same as `--set integrity_options.policy_file=FILE`. See [Security](security.md) |
| | `--input-verify` | `off\|warn\|strict` | Check of the input-case credential `gtopt_case.cred.json`: `warn` (default; log an unsigned, tampered or expired credential and continue), `strict` (refuse it, and a case without one) or `off`. Same as `--set integrity_options.input_verify=<mode>` |
| | `--output-cert` | `on\|off` | Write the output certificate `gtopt_output.cert.json` (hashes of every output, the input credential, code and solver identity; signed with `integrity_options.output_sign_key`). Off unless set or implied by `--manifest` / `--input-verify strict`. Same as `--set integrity_options.output_cert=<on\|off>` |
| | `--decrypt-key-file` | `FILE` | Operator X25519 secret key file (`gtopt-seal keygen`; mode 0600, owner-only, no symlink) that opens sealed inputs (`*.gtseal`) in memory and enters confidential market mode.  Default `$GTOPT_DECRYPT_KEY_FILE`, else `integrity_options.decrypt_key_file` ([encrypted inputs](security/encrypted-inputs.md)) |
| | `--bidder-keys-dir` | `DIR` | Directory of the minisign public keys (`*.pub`) of the bidders and the operator: every sealed input must carry a valid signature `<file>.gtseal.minisig` from one of them (`integrity_options.require_bidder_signature`, default `true`).  Same as `integrity_options.bidder_keys_dir` |
| | `--encrypt-outputs` | `[=bool]` | Confidential mode: seal every output file to the operator key (and `integrity_options.seal_recipients`); read them with `gtopt-seal decrypt`.  Same as `--set integrity_options.encrypt_outputs=true` |
| | `--memory-saving` | `off\|compress` | Memory saving for SDDP / cascade (default `compress`): releases the solver between solves and keeps a compressed copy of the LP (`sddp_options.low_memory_mode`). It does not set the solver's own memory mode (`solver_options.memory_emphasis`, a separate opt-in). `rebuild` is accepted as an alias of `compress`. The former `--low-memory` flag is a deprecated alias |
| | `--memory-checksum` | `on\|off` | XXH3-64 integrity checksum of the in-memory LP snapshots (default `on`): a restore whose bytes do not match the hash taken at compress time stops the run instead of solving a corrupt LP. `off` keeps the legacy unchecked buffers (`sddp_options.memory_checksum`) |
| | `--memory-limit` | `arg` | Process memory limit for work-pool throttling (e.g. `4096`, `300M`, `5G`): it gates only the dispatch of new pool tasks; memory already held by built cells is never freed by it |
| | `--memory-quota` | `arg` | Memory budget as a percentage of the host RAM (e.g. `30`), applied as `--memory-limit`; wins over `--memory-limit` |
| | `--swap-limit` | `arg` | Work-pool swap gate: throttle task dispatch while the process `VmSwap` is at/above this size **and still growing** (e.g. `2048`, `300M`, `5G`; `0` = off; default `2048` MB). A large but static `VmSwap` never throttles. Same as `--set sddp_options.pool_max_process_swap_mb=<MB>` |
| | `--swap-growth` | `arg` | `VmSwap` growth per 5 s window that counts as active swapping for `--swap-limit` (e.g. `64`, `256M`; default `64` MB). Same as `--set sddp_options.pool_swap_growth_mb=<MB>` |
| | `--cpu-factor` | `arg` | Work-pool thread over-commit factor (default: `4.0`; the LP-build pool uses `2.0` unless the flag is given) |
| | `--cpu-quota` | `arg` | CPU budget as a percentage of the physical cores (e.g. `30`); scales every work pool down. Does not change the LP solver's own thread count |
| | `--malloc-thp` | `[on\|off]` | Ask jemalloc for transparent huge pages (default `off`): puts `thp:always,metadata_thp:always` in front of `$MALLOC_CONF` and executes the binary once more so jemalloc reads it. Fewer page faults and less kernel time for a larger resident set; see [Allocator tuning](#allocator-tuning). Also `$GTOPT_MALLOC_THP=1`. Linux builds linked with jemalloc only |
| | `--pricing-mode` | `arg` | Nodal prices of a UC (MIP) run: `fixed` (default; integers fixed at the incumbent), `relaxed` (LP relaxation) or `fast_start` (fast-start units relaxed). Dispatch is unchanged; see `pricing.csv` and [Unit Commitment §11.1](unit-commitment.md#111-pricing-modes) |
| | `--price-convention` | `arg` | Market price convention preset: `default`, `cl`, `pe`, `bo`, `pjm`, `nyiso`, `ercot`; selects that market's pricing settings (pjm / nyiso: `fast_start`, the others: `fixed`); an explicit `--pricing-mode` wins. See [Market price conventions](market-price-conventions.md) |
| | `--mip-gap` | `arg` | Target relative MIP gap (e.g. `0.01` = 1 %); ignored on LPs. Same as `--set solver_options.mip_gap=<value>` |
| | `--time-limit` | `arg` | Time limit in seconds per LP / MIP solve (`0` = none); algorithm-fallback retries and the MIP-start stages share the budget. Same as `--set solver_options.time_limit=<value>` |
| | `--no-mip` | `[=bool]` | Relax every integer variable (commitment, integer expansion, integer decision variables) to continuous: a quick LP lower bound of a MIP case. Same as `--set model_options.continuous_phases=all` |
| | `--mip-start` | `[=bool]` | Build a feasible starting solution for the MIP (LP relaxation, propagation dive, fixed-integer LP check, repair) and hand it to the solver. Same as `--set monolithic_options.mip_start.enabled=true`; see [Monolithic method](methods/monolithic.md) |
| | `--root-basis-cache` | `FILE` | CPLEX only: save the root LP basis of the MIP to `FILE` on the first run and reuse it on later runs |
| | `--write-out` | `arg` | Which results to write, comma-separated: `solution` (`sol`), `dual`, `reduced_cost` (`rc`, `rcost`, `cost`), `extras` (`extra`), `all`, `none`, each optionally limited to element classes (`rc:Generator,Line`). Default: every primal solution and dual, reduced costs of Generator and Line only, no extras. E.g. `--write-out sol,dual`. Same as `--set write_out=<spec>` |
| | `--build-mode` | `arg` | LP build parallelism: `serial`, `scene-parallel` (default), `full-parallel`, `direct-parallel` |
| | `--no-scale` | `[=bool]` | Disable every automatic LP scaling (objective, angles, equilibration), to inspect coefficients in physical units |
| | `--lp-reduction` / `--no-lp-reduction` | `[=bool]` | Drop LP columns and rows that are provably zero (e.g. units with `pmax = pmin = 0`). On by default: less memory with CPLEX, faster with HiGHS. Same as `--set model_options.lp_reduction=<bool>` |
| | `--no-line-losses` | `[=bool]` | Run without line losses on every line, also those whose own `use_line_losses` / `line_losses_mode` enable them. Same as `--set model_options.use_line_losses=false --set model_options.line_losses_override=true`. Batteries, other storages, pumps, fuel routes and gas compressors then run without losses too (`model_options.lossless`; `--set model_options.lossless=false` limits the switch to the lines) |
| | `--allow-oversupply` | `[=bool]` | Turn the bus balance into generation ≥ demand, so surplus energy is discarded for free (buses in surplus price at 0). Same as `--set model_options.allow_oversupply=true` |
| | `--naming-dialect` | `arg` | Warn on input keys that are aliases of another naming dialect, and write `planning.json` with this dialect's names (`gtopt`, `plp`, `sddp`, `plexos`, `pypsa`, `pandapower`) |
| | `--constraint-mode` | `arg` | How strictly user-constraint element references are resolved: `strict` (default; error), `normal` (drop a constraint whose terms are all unresolved, with a warning), `debug` (drop unresolved terms) |
| | `--lp-dump-backward` | `DIR` | Write the SDDP backward-pass LP of every (iteration, scene, phase) to `DIR` (debugging) |
| | `--async-logger` / `--no-async-logger` | `[=bool]` | Asynchronous logging (default on; forced off with `--trace-log`) |
| | `--log-async-policy` | `NAME` | What the async logger does when its queue (65536 lines) is full: `nonblocking` (default; no thread waits more than a few ms: lines below warn are dropped and counted, warnings / errors go to stderr instead), `block` (every line waits; can hang the run on a stalled sink), `overrun_oldest` (the oldest queued line is evicted, warnings included: the behaviour before 2026-12) or `sync` (no queue, same as `--no-async-logger`). See [Control logging](#control-logging) |
| | `--log-flush-interval` | `SECONDS` | Flush the log file (`gtopt_N.log`) and the other log sinks every `SECONDS` (default 5), on every warning / error, and at the phase boundaries (LP build done, solve start / end, write-out start / end), so long runs can be followed and a killed run keeps its log. `0` turns this off (the file then grows in stdio-buffer chunks) |
| | `--redact-paths` | `[=bool]` | Rewrite absolute paths in every log sink to their last component (`/data/case/x.parquet` -> `.../x.parquet`); default off. A path containing spaces is only redacted up to the first space |
| | `--set` | `key=value` | Set any planning option (see below) |

> **LP variable/constraint names** are generated automatically whenever
> `--lp-file` or `--lp-debug` is present. There is no separate
> `--lp-names-level` flag: passing either flag turns on all four naming
> fields (`col_with_names`, `row_with_names`, `col_with_name_map`,
> `row_with_name_map`) in `LpMatrixOptions`. See
> [LP variable and row names](#lp-variable-and-row-names) below.
>
> **Flags not in the table above** — `--use-single-bus`, `--use-kirchhoff`,
> `--input-directory`, `--output-directory`, `--input-format`,
> `--output-format`, `--output-compression`, etc. — are still accepted as
> deprecated aliases but emit a warning (full list below); `gtopt --help`
> does not list them. Prefer
> `--set <path>=<value>`.  There are no `--method`, `--demand-fail-cost`
> or `--scale-objective` flags: use `--set method=sddp`,
> `--set model_options.demand_fail_cost=500` and
> `--set model_options.scale_objective=1000`.
> There is no `--log-level` flag either: the gtopt log level is set by
> `-v` (trace) / `-q` and `--trace-log`; the LP solver's own log level is
> `--set solver_options.log_level=N` or the `log-level` key of a
> `[solver.<name>]` section of `.gtopt.conf`.

> **`--set` key=value**: The recommended way to pass planning options
> from the CLI. Any option that can appear in the JSON `"options"`
> section can be set via `--set`. Nested keys use dot notation.
> Examples:
>
> ```bash
> gtopt case.json --set output_directory=results/
> gtopt case.json --set use_single_bus=true
> gtopt case.json --set solver_options.algorithm=barrier
> gtopt case.json --set solver_options.threads=4
> gtopt case.json --set sddp_options.max_iterations=300
> gtopt case.json --set sddp_options.convergence_tol=1e-5
> gtopt case.json --set input_directory=data/ --set input_format=parquet
> gtopt case.json --set lp_debug=true --set log_directory=logs
> # Array-index paths: target one element of a JSON array
> gtopt case.json --set cascade_options.level_array.0.sddp_options.max_iterations=20
> ```
>
> **Array indices** — numeric path components address array elements by
> position (0-based).  For cascade `level_array` entries specifically, an
> index changes only that level and keeps the others; an index past the
> last level of the case is an input error (exit code `2`) that names the
> valid range.  In a second planning file, a `level_array` of another size
> replaces the whole array.
>
> **Deprecated aliases** (still work, emit a warning): `-b`
> (`--use-single-bus`), `-k` (`--use-kirchhoff`), `-D`
> (`--input-directory`), `-F` (`--input-format`), `-d`
> (`--output-directory`), `-f` (`--output-format`), `-C`
> (`--output-compression`), `-a` (`--algorithm`), `-t` (`--threads`),
> `--sddp-max-iterations`, `--sddp-min-iterations`,
> `--sddp-convergence-tol`, `--sddp-elastic-penalty`,
> `--sddp-elastic-mode`,
> `--log-directory`, `--cut-directory`, `--lp-debug`, `--lp-error`,
> `--lp-compression`, `--lp-coeff-ratio`.  `--low-memory` (now
> `--memory-saving`) and `--sddp-cpu-factor` (now `--cpu-factor`) are
> accepted as aliases.

## Configuration File (`.gtopt.conf`)

The C++ binary reads default option values from an INI configuration file.
Config-file values are *defaults*: the planning JSON, `--set` and the CLI
flags all override them (see [Precedence](#precedence)).

### Search order

1. `--config FILE` on the command line (exact path; an error if the file
   does not exist)
2. `$GTOPT_CONFIG` environment variable (exact path)
3. `~/.gtopt.conf` (home directory)

The first file found is used, and the startup log names it
(`config file: /path/to/.gtopt.conf`, or `config file: none loaded`).

The current working directory is **not** searched: a `.gtopt.conf`
shipped inside a case bundle or an uploaded archive must not change how
gtopt runs behind your back.  To use a project-local file, name it
explicitly, e.g. `gtopt case.json --config ./.gtopt.conf` (or export
`GTOPT_CONFIG=$PWD/.gtopt.conf`).  When a `./.gtopt.conf` exists but is
not the file in use, gtopt logs a warning saying it was ignored.

When `$GTOPT_CONFIG` is set but names a file that does not exist, gtopt
logs a warning (`$GTOPT_CONFIG='…' does not exist; falling back to
~/.gtopt.conf`) and continues with the home file — a typo in the path no
longer switches the configuration silently.

### Format

```ini
[gtopt]
solver              = highs
algorithm           = barrier
threads             = 4
output-format       = parquet
output-compression  = zstd
sddp-max-iterations = 200
sddp-convergence-tol = 1e-4
use-single-bus      = false
lp-debug            = false
```

### Supported keys

All keys use kebab-case matching the CLI long flags (without `--`):

| Key | Type | Description |
|-----|------|-------------|
| `solver` | string | LP solver backend |
| `algorithm` | string | LP algorithm (`primal`, `dual`, `barrier`) |
| `threads` | int | Number of solver threads |
| `output-format` | string | Output format (`parquet`, `csv`) |
| `output-compression` | string | Compression codec |
| `sddp-max-iterations` | int | Maximum SDDP iterations |
| `sddp-min-iterations` | int | Minimum SDDP iterations |
| `sddp-convergence-tol` | float | SDDP convergence tolerance |
| `use-single-bus` | bool | Single-bus mode |
| `lp-debug` | bool | Save LP debug files |
| `input-directory` | string | Input data directory (CWD-relative) |
| `output-directory` | string | Output directory (CWD-relative) |
| `log-directory`, `cut-directory` | string | Log / SDDP cut directories |
| `lp-only`, `lp-error`, `lp-compression` | | Same as the CLI flags |

Model options such as `demand_fail_cost`, `scale_objective` or `method`
are not config-file keys: set them in the planning JSON or with `--set`.

Enumerated options are checked by name wherever they come from (JSON,
`--set`, config file): a misspelled `model_options.line_losses_mode`,
`kirchhoff_mode`, `tiny_reactance_mode` or `objective_mode` (global,
`cascade_options.model_options` or a cascade level), a per-element mode
string (`Line.line_losses_mode` / `loss_pwl_layout` /
`loss_allocation_mode`, `Generator.cogen_mode`, `FlowRight.flow_mode`,
`DecisionVariable.cost_type`, `UserConstraint.constraint_type`) or an
unknown `solver_options.log_mode` / `scaling` name is an **error** that
names the field, the bad value and the valid choices.  Such typos used to
fall back silently to the default formulation.
Unknown keys and unparsable values in `[gtopt]` and `[solver.<name>]`
are ignored with a one-line warning naming the file, the section and the
key (the Python tools' sections are not checked).

### Precedence

The rule is *the more explicit, the closer to the run, wins*.  Values are
resolved in this order (highest priority first):

1. **Dedicated CLI flags** (`--solver highs`, `--output-format csv`,
   `--sddp-max-iterations 50`, …)
2. **`--set key=value`** (repeatable; a later `--set` of the same key wins)
3. **JSON files** (`"options"` section; with several `-s` files the last
   file that sets a field wins)
4. **Config file** (`.gtopt.conf` `[gtopt]` section)
5. **Built-in defaults** (the file `gtopt-defaults.conf`, see
   [Built-in defaults file](planning-options.md#built-in-defaults-file))

A config-file value is therefore applied only to the options that neither
the planning JSON, `--set` nor a CLI flag set (`solver` fills
`lp_matrix_options.solver_name`, which beats `$GTOPT_SOLVER`).  Keys with
no JSON counterpart (`lp-file`, `lp-format`, `matrix-eps`, `stats`,
`json-file`, `trace-log`, `async-logger`, `log-async-policy`,
`log-flush-interval`) are plain CLI defaults.  The
`[solver.<name>]` sections sit below the planning `solver_options` too.
This is the same rule the Python tools apply to their own sections
(explicit CLI argument > config file > default).

> **Note**: The Python scripts (`run_gtopt`, `gtopt_check_output`, etc.) also
> read `~/.gtopt.conf` but use different sections (`[global]`,
> `[plp2gtopt]`, `[gtopt_check_output]`, etc.).  The `[gtopt]` section is used exclusively by the C++ binary.  See
> [Scripts Guide](scripts-guide.md#gtopt_config) for Python configuration.

## System Configuration File

The system JSON file is the main input to GTOpt. It has three top-level
sections:

```json
{
  "options": { ... },
  "simulation": { ... },
  "system": { ... }
}
```

### Options

Solver and I/O settings:

```json
"options": {
  "output_format": "csv",
  "input_format": "parquet",
  "input_directory": "system_c0",
  "model_options": {
    "use_single_bus": false,
    "use_kirchhoff": true,
    "demand_fail_cost": 1000,
    "scale_objective": 1000
  },
  "lp_matrix_options": {
    "equilibration_method": "ruiz",
    "compute_stats": true
  }
}
```

| Field | Type | Description |
|-------|------|-------------|
| `lp_matrix_options.equilibration_method` | string | Matrix equilibration: `"none"`, `"row_max"`, `"ruiz"`; default `"ruiz"` for multi-bus Kirchhoff, else `"row_max"` |
| `lp_matrix_options.fast_sqrt_method` | string | Approximate sqrt for Ruiz scaling (see `FastSqrtMethod`) |
| `lp_matrix_options.ruiz_max_iterations` | int | Ruiz iteration cap (default 5) |
| `lp_matrix_options.ruiz_tolerance` | float | Ruiz convergence tolerance (default 1e-3) |
| `lp_matrix_options.pin_logic_rows` | bool | Keep pure commitment-logic rows at row factor 1 in row equilibration (default false) |
| `lp_matrix_options.water_dual_target` | float | Target LP dual magnitude for reservoir energy-balance rows (post-equilibration row factor; off when unset) |
| `lp_matrix_options.compute_stats` | bool | Compute coefficient min/max/ratio during flatten |
| `lp_matrix_options.lp_coeff_ratio_threshold` | float | Ratio threshold above which a per-scene/phase breakdown is printed (default 1e7) |
| `output_format` | string | Output format: `"csv"` or `"parquet"` |
| `input_format` | string | Input data format: `"csv"` or `"parquet"` |
| `input_directory` | string | Path to the data directory (relative to the JSON file) |
| `model_options.use_single_bus` | bool | Ignore network topology |
| `model_options.use_kirchhoff` | bool | Use DC power flow (Kirchhoff's laws) |
| `model_options.demand_fail_cost` | float | Penalty cost for unserved demand ($/MWh) |
| `model_options.scale_objective` | float | Objective function scaling factor |
| `log_directory` | string | Directory for log and error LP files (default: `<output_directory>/logs`) |
| `lp_debug` | bool | Save LP debug files to `log_directory` before solving (see below) |
| `lp_fingerprint` | bool | Write LP structural fingerprint JSON to output directory (see [LP Fingerprint](lp-fingerprint.md)) |
| `solver_options.param_file` | string | Backend-native solver parameter file (see [Solver parameter files](#solver-parameter-files-solverssolverprm)) |

#### `lp_debug` — LP debug file output

When `lp_debug` is set to `true`, GTOpt saves the LP model as a `.lp` text
file to the `log_directory` before solving.  This is useful for diagnosing
unexpected solver behaviour (infeasibility, unboundedness, suspicious
objective values).

- **Monolithic solver**: one file per `(scene, phase)` →
  `logs/gtopt_lp_<scene>_<phase>.lp`
- **SDDP solver**: one file per `(iteration, scene, phase)` →
  `logs/gtopt_iter_<iter>_<scene>_<phase>.lp`

If `output_compression` is set to a codec (e.g. `"zstd"`, `"gzip"`, or any
value other than `"uncompressed"`), the files are compressed and the originals
are removed.  The default codec is `"zstd"`.  Compression runs asynchronously
so it does not add latency to the solve.

Via JSON:
```json
{ "options": { "lp_debug": true, "log_directory": "logs", "output_compression": "zstd" } }
```

Via CLI:
```bash
gtopt mycase --set lp_debug=true --set log_directory=logs \
  --set output_compression=zstd
```

#### LP variable and row names

By default, the flat LP representation is assembled **without** column or row
name metadata — names cost memory and are not needed to solve the problem.
When you ask for an LP dump (via `--lp-file` or `--lp-debug`), GTOpt sets all
four naming fields in `LpMatrixOptions` so the resulting `.lp` file is
readable:

- `col_with_names`
- `row_with_names`
- `col_with_name_map`
- `row_with_name_map`

These fields are toggled together by the internal helper
`make_lp_matrix_options(enable_names, …)` in `main_options.hpp`.  The
`enable_names` flag is derived from:

```cpp
enable_names = opts.lp_file.has_value() || opts.lp_debug.value_or(false);
```

There is **no** `--lp-names-level` CLI flag, and JSON does not expose the
four bool fields (they are internal to the LP builder).  If you need named
LP output, just pass either `--lp-file <path>` or `--lp-debug`:

```bash
# Save a readable LP dump next to the planning file
gtopt mycase --lp-file model

# Save one .lp per (scene, phase) / (iter, scene, phase) to log_directory
gtopt mycase --lp-debug --set log_directory=logs
```

The labels carry the element UID (`generator_generation_7_1_1_1`).  With
`--lp-label-style extended` (`model_options.lp_label_style`) they carry the
element name instead, ASCII-fied (`generator_generation_Pangue_2026_1_1_1`
for `Pangue@2026`); elements without a name keep the UID.  See
[LP label style](design/lp-extended-labels.md).

The JSON-visible fields of `lp_matrix_options` are:

- `equilibration_method` (`"none"`, `"row_max"`, `"ruiz"`; default
  `"ruiz"` for multi-bus Kirchhoff, else `"row_max"`)
- `fast_sqrt_method` (Ruiz only — see `FastSqrtMethod`)
- `ruiz_max_iterations` (int; default 5), `ruiz_tolerance` (float;
  default 1e-3)
- `pin_logic_rows` (bool; default false): commitment-logic rows keep row
  factor 1
- `compute_stats` (bool)
- `lp_coeff_ratio_threshold` (float; default 1e7)

These fields are resolved per LP build by
`PlanningOptionsLP::resolve_lp_matrix_options`, so they apply identically
to the `gtopt` binary, every cascade level, SDDP aperture systems, and a
`PlanningLP` constructed directly from C++ (unit tests, embedders).

```json
{
  "options": {
    "lp_matrix_options": {
      "equilibration_method": "ruiz",
      "compute_stats": true
    }
  }
}
```

### Simulation

Defines the temporal structure of the optimization:

```json
"simulation": {
  "annual_discount_rate": 0.1,
  "block_array": [
    { "uid": 1, "duration": 1 },
    { "uid": 2, "duration": 2 },
    { "uid": 3, "duration": 3 }
  ],
  "stage_array": [
    { "uid": 1, "first_block": 0, "count_block": 1, "active": 1 },
    { "uid": 2, "first_block": 1, "count_block": 1, "active": 1 },
    { "uid": 3, "first_block": 2, "count_block": 1, "active": 1 }
  ],
  "scenario_array": [
    { "uid": 1, "probability_factor": 1 }
  ]
}
```

- **`annual_discount_rate`**: discount rate for multi-stage CAPEX.
- **Blocks**: time subdivisions within a stage (e.g., peak/off-peak hours),
  each with a `duration` in hours.
- **Stages**: planning periods (e.g., years), referencing a range of blocks.
- **Scenarios**: stochastic scenarios with probability weights.

Boundary (future-cost) cuts are not a simulation field: they are configured
on the FutureCost element in `system.future_cost_array` (e.g.
`{"uid": 1, "name": "fcf", "cuts_file": "boundary_cuts.csv"}`), read by
every method.  The former `simulation.boundary_cuts_file` /
`boundary_cuts_valuation` keys are deprecated aliases; see
[Input Data — Future Cost](input-data.md#326-future-cost).

### System

Defines the physical power system components:

```json
"system": {
  "name": "system_c0",
  "bus_array": [
    { "uid": 1, "name": "b1" }
  ],
  "generator_array": [
    {
      "uid": 1, "name": "g1", "bus": "b1",
      "gcost": 100, "capacity": 20,
      "expcap": null, "expmod": null,
      "annual_capcost": null
    }
  ],
  "demand_array": [
    {
      "uid": 1, "name": "d1", "bus": "b1",
      "lmax": "lmax",
      "capacity": 0, "expcap": 20, "expmod": 10,
      "annual_capcost": 8760
    }
  ]
}
```

**Component types:**

| Component | Key Fields | Description |
|-----------|-----------|-------------|
| Bus | `uid`, `name` | Network node |
| Generator | `uid`, `name`, `bus`, `gcost`, `capacity` | Generation unit with cost and capacity |
| Demand | `uid`, `name`, `bus`, `lmax`, `capacity` | Load with optional expansion |
| Line | `uid`, `name`, `bus_from`, `bus_to`, `capacity` | Transmission line (if multi-bus) |

- **`gcost`**: generation cost ($/MWh).
- **`capacity`**: existing installed capacity (MW).
- **`expcap`**: maximum expansion capacity (MW), `null` if no expansion allowed.
- **`expmod`**: expansion module size (MW).
- **`annual_capcost`**: annualized capital cost of expansion ($/MW/year).
- **`lmax`**: references a data file in the input directory for time-varying load.

## Input Data Directory

Time-varying parameters (e.g., load profiles) are stored as data files in the
input directory, organized by component type:

```text
system_c0/
└── Demand/
    └── lmax.parquet      # Load profile for demand "d1"
```

When a field like `"lmax": "lmax"` appears in the system JSON, GTOpt looks for
a file named `lmax.parquet` (or `lmax.csv`) in the
`<input_directory>/<ComponentType>/` subdirectory.

Data files contain columns indexed by `(scenario, stage, block)` with one
column per component UID.

## Running the Sample Case

The repository includes a sample case in `cases/c0/` that models a simple
single-bus system with one generator and one demand with capacity expansion.

### File layout

```text
cases/c0/
├── system_c0.json          # System configuration
├── system_c0/              # Input data directory
│   └── Demand/
│       └── lmax.parquet    # Load profile
├── output/                 # Reference output (for test validation)
│   ├── solution.csv
│   ├── Generator/
│   │   ├── generation_sol.csv
│   │   └── generation_cost.csv
│   ├── Demand/
│   │   ├── load_sol.csv
│   │   ├── fail_sol.csv
│   │   ├── capainst_sol.csv
│   │   └── ...
│   └── Bus/
│       └── balance_dual.csv
└── planning_c0.json        # Alternative planning file
```

### Run the case

```bash
cd cases/c0
gtopt system_c0.json
```

Or specify a separate output directory:

```bash
gtopt system_c0.json --set output_directory=/tmp/c0_results
```

### Expected output

On success, GTOpt logs its progress and exits with code 0:

```text
[info] starting gtopt 1.5.0
[info] parsing input file system_c0.json
[info] parsing all json files 0.001s
[info] creating lp 0.002s
[info] planning  0.010s
[info] writing output  0.001s
```

The solver produces a `solution.csv` summary:

```text
scene,phase,status,status_name,obj_value,kappa,max_kappa,gap,gap_change,solve_ticks,solve_time_s,solve_calls,infeasible_count,scale_objective,best_bound,bound_gap_abs,bound_gap,bound_kind,relaxed_tolerance,gtopt_version,gtopt_revision
0,0,0,optimal,23163.424133184093,284,-1,0,1,0.0016,0.0021,1,0,1000,23163.424133184093,0,0,exact,0,1.5.2,v1.5.2
```

One row per solved `(scene, phase)` cell:

- **`status`** / **`status_name`**: `0` / `optimal` when the cell solved;
  `5` / `limit_polished` when a MIP stopped at a limit (time, node,
  solution, memory) with a feasible incumbent that was then polished —
  integers fixed and the LP re-solved (`solver_options.mip_polish`), so
  the objective, primal and duals are the fixed LP's but optimality of
  the MIP is not proven (also when the gas SLP of a MIP ran out of
  `slp_iterations` before its plan and flows settled, and when the MIP
  failed without a solution and its verified MIP start was kept); `6` /
  `limit_incumbent` when such a stop kept
  an incumbent that was not polished (`mip_polish = false`, or the fixed
  LP failed): the primal is the incumbent's, there are no duals, and
  `obj_value` is the incumbent objective when known (else `nan`); `-1` /
  `unknown` for a cell that was never solved.
- **`obj_value`**: cell objective in **physical cost units** — the LP
  objective with `scale_objective` reversed (LP-raw × `scale_objective`)
  and objective constants included.  The convention is the same for the
  `monolithic`, `sddp` and `cascade` methods.  Changing `scale_objective`
  does not change `obj_value`.
- **`kappa`** / **`max_kappa`**: cell basis condition number and the run-wide
  SDDP maximum (`-1` when unavailable).
- **`gap`**: final SDDP convergence gap (0 for monolithic solver).
- **`gap_change`**: relative gap change over the stationary window (1.0 if
  secondary criterion disabled or for monolithic solver).
- **`solve_ticks`**, **`solve_time_s`**, **`solve_calls`**,
  **`infeasible_count`**: cumulative solver effort on the cell
  (deterministic ticks, wall seconds, solve calls, non-optimal solves).
- **`scale_objective`**: objective scale factor the cell LP was built with
  (`obj_value / scale_objective` is the LP-raw objective).  The default
  is 1000 for every method (monolithic, SDDP, cascade).
- **`best_bound`**, **`bound_gap_abs`**, **`bound_gap`**: the lower bound of
  the cell's optimum given by the solver (best bound of a MIP, dual
  objective of an LP), `obj_value − best_bound`, and that gap relative to
  `|obj_value|` (a fraction, not a percentage).  The first two are in the
  physical cost units of `obj_value`.  Empty, never 0, when there is
  none: the solver reports no bound, stopped before it had one, or
  accepted a relaxed tolerance.  Empty for `sddp` and `cascade`, whose gap
  is `gap`.
- **`bound_kind`**: `exact`, or `approximate` for a bound that holds only
  within the solver's tolerances and is **not** a proof (an interior point
  without crossover, a first-order method, every cuOpt MIP).  Empty without
  a bound.
- **`relaxed_tolerance`**: `1` when the solution was accepted although it
  misses the requested tolerances (CPLEX "optimal with unscaled
  infeasibilities", a cuOpt barrier that only met its relaxed tolerances),
  `0` when not, empty when the solver does not say (CBC, cuOpt MIPs, a cuOpt
  other than the gtopt fork from 26.10.1-plx.2 on) and for `sddp` / `cascade`.
- **`gtopt_version`**, **`gtopt_revision`**: the gtopt build that wrote the
  file, the same on every row: its version (`1.2.0`, or `1.3.0-dev`
  between releases) and the `git describe --always --dirty` of its source
  tree (`unknown` for a build outside a git checkout).  `gtopt --version`
  prints the same pair as `1.2.0 (v1.2.0-20-g5a4fd2ef8abc)`, or just
  `1.2.0` for a clean build of the release tag.

New columns go before the two build columns; read them by name.  The e2e
golden comparison
(`tools/gtopt_compare_csv.py`) compares only the columns present in the
golden, never the run-dependent telemetry (`kappa`, `max_kappa`,
`solve_*`, `infeasible_count`), the lower bound (`best_bound`, `bound_*`,
`relaxed_tolerance`) or the build metadata (`gtopt_version`,
`gtopt_revision`), and compares `obj_value` in physical units
(it is a hard error even for the solver-agnostic `output/` goldens).
Refresh the goldens with `tools/update_solution_goldens.py`.

## Output Files

Output is organized by component type: one directory per element class,
one file per LP variable or row kind.  The suffix says what a file holds:
`_sol` the primal solution of a column, `_dual` the dual value (shadow
price) of a row, and `_cost` the **reduced cost** of a column (the
objective change per unit of the variable, e.g. $/MWh for a dispatch
column), not a cost paid.  By default (`--write-out` /
`options.write_out` unset) gtopt writes every primal solution and dual,
and reduced costs (`_cost`) of Generator and Line only; `--write-out
all` (or `rc:Demand`, ...) adds the other classes.  Every element's
output files are listed in the **Output** subsection of its element
reference section ([generation](elements/generation.md),
[demand](elements/demand.md), [network](elements/network.md),
[storage](elements/storage.md), [hydro](elements/hydro.md), ...).

### Solution summary

`solution.csv` — overall optimization result (objective value, status, SDDP
convergence metrics) and the gtopt version and git revision that produced
it.

`pricing.csv` — written for MIP runs: one row per (scene, phase) with
the requested and applied `pricing_mode`, whether it fell back to
`fixed`, the relaxed / pinned integer column counts, the pricing-LP
status and the reason (see [Unit Commitment §11.1](unit-commitment.md#111-pricing-modes)).

### Generator output

| File | Description |
|------|-------------|
| `Generator/generation_sol.csv` | Generation dispatch per (scenario, stage, block) |
| `Generator/generation_cost.csv` | Reduced cost of the generation column per (scenario, stage, block) [$/MWh] |

Example `generation_sol.csv`:

```csv
"scenario","stage","block","uid","value"
1,1,1,1,10
1,2,2,1,15
1,3,3,1,8
1,4,4,1,20
1,5,5,1,20
```

Output files (CSV and Parquet) use a long layout: one row per
`(scenario, stage, block, uid)` cell where the element has the variable,
0 values included, with the value in `value` (here the dispatch in MW of
the generator with UID 1); see
[Output in Parquet format](#output-in-parquet-format).  The key columns are `int32` (the `Uid` type); uids and block
numbers above 65535 are valid, so readers must not cast them to 16-bit
types.

### Demand output

The `_cost` files below are reduced costs, written only when
`--write-out` asks for Demand reduced costs (e.g. `--write-out
sol,dual,rc:Generator,Line,Demand` or `all`).

| File | Description |
|------|-------------|
| `Demand/load_sol.csv` | Served load per (scenario, stage, block) |
| `Demand/load_cost.csv` | Reduced cost of the load column [$/MWh] (not written by default) |
| `Demand/fail_sol.csv` | Unserved demand (load shedding) per (scenario, stage, block) |
| `Demand/capainst_sol.csv` | Installed capacity per stage |
| `Demand/capainst_cost.csv` | Reduced cost of the installed-capacity column (not written by default) |
| `Demand/capainst_dual.csv` | Dual of capacity installation constraint |
| `Demand/expmod_sol.csv` | Expansion module decisions per stage |
| `Demand/expmod_cost.csv` | Reduced cost of the expansion-module column (not written by default) |
| `Demand/capacost_sol.csv` | Capacity cost allocation |
| `Demand/capacost_cost.csv` | Reduced cost of the capacity-cost column (not written by default) |
| `Demand/capacost_dual.csv` | Dual of capacity cost constraint |
| `Demand/capacity_dual.csv` | Dual of capacity limit constraint |

### Bus output

| File | Description |
|------|-------------|
| `Bus/balance_dual.csv` | Nodal price (dual of bus balance constraint) per (scenario, stage, block) |

Example `Bus/balance_dual.csv`:

```csv
"scenario","stage","block","uid:1"
1,1,1,100
1,2,2,100
1,3,3,100
1,4,4,100
1,5,5,100
```

The bus balance dual represents the marginal cost of energy at each bus
(locational marginal price).

### Usage accounting output (`output_usage_metrics`)

With `options.output_usage_metrics = true` (default `false`; CLI
`--set output_usage_metrics=true`) gtopt also writes the per-block streams
that cannot be rebuilt from aggregates of the standard outputs.  The LP is
not changed.

| File | Value |
|------|-------|
| `Generator/usage_on_sol` | 1 when the unit generates in the block (`p > 1e-6` MW), else 0; × block hours = operating hours |
| `Generator/usage_ramp_sol` | `|p_b − p_{b−1}|` [MW] on chronological stages (ramp mileage); the first block of a stage reads 0 |
| `Commitment/usage_pmin_sol` | Committed floor `max(Generator.pmin, Commitment.pmin)` [MW] of every block with a status column |
| `Commitment/usage_at_pmin_sol` | `u` when the unit sits at its floor (`p ≤ Pmin·u + 1e-6 + 1e-3·Pmin`), else 0 |

Energy, starts / shutdowns (`Commitment/startup_sol`, `shutdown_sol`),
reserve held (`ReserveProvision/uprovision_sol`, `dprovision_sol`) and
battery throughput (`Battery/finp_sol`, `fout_sol`) come from the standard
streams.  [`gtopt_usage`](scripts/gtopt_usage.md) aggregates all of them per
stage / year, turns them into maintenance cost (EOH, HEOM, OEM intervals)
and derives the SSCC wear cost θ from two runs.

## Advanced Usage

### Output in Parquet format

For large cases, Parquet format is more compact and faster to read:

```bash
gtopt system_c0.json --set output_format=parquet
gtopt system_c0.json --set output_format=parquet --set output_compression=zstd
```

Every solution table is in long form: `scenario`, `stage`, `block`,
`uid` (all `int32`) and `value`.  Every table is dense by default: one
row per cell where the variable (or the LP row, for `*_dual`) exists,
zeros included, so averages, minima and counts need no gap filling.  A
missing row means that the element is out of service in that cell.  An
active element whose value is known to be 0 (a unit with `pmax = 0` in the
block, solar at night) has a row with 0 also when `lp_reduction` left its
column out of the LP; only its reduced cost (`*_cost`) has no row there,
because it is not computed.  A stream whose values are all 0 has its rows as
well.

Two options turn the zero rows off, per kind of column.  With
`options.output_dense_continuous = false` the `*_sol` tables of
continuous columns and all the `*_cost` tables are sparse, as before
2026-12-23: zero rows are omitted and a missing row reads as zero.

The `*_sol` tables of integer / binary columns have their own option
(`options.output_dense_integer`, default `true`): `Commitment/status`,
`startup`, `shutdown`, `LineCommitment/status` and its switching
streams, battery mode binaries, integer expansion modules and any other
column the LP declares integer write one row per (scenario, stage,
block) of the element, with explicit `0` rows for an off unit or an
open line.  The choice is keyed on the column's integrality, so new
integer columns follow automatically; the commitment streams of a
relaxed element (`relax: true`) or a continuous phase stay dense as
well.  `--set output_dense_integer=false` writes them sparse; with both
options `false` only the dual tables keep their zeros.  Dense tables are
compressed like every other table with `output_compression`; runs of
zeros cost almost nothing (a CEN case of 36 stages x 8 blocks: 55 % more
rows, the same bytes within 1 %).

### Output layout on disk

Each result stream `<Class>/<field>_<kind>` (`kind` = `sol`, `dual`,
`cost`, `rc`, …) is a hive-partitioned dataset directory.  The option
`output_partition` picks how the (scene, phase) cells are split into files:

| `output_partition` | Parquet | CSV |
|---|---|---|
| `per_scene` (default) | `<field>.parquet/scene=<S>/part.parquet` | `<field>_s<S>.csv` |
| `per_phase` | `<field>.parquet/scene=<S>/phase=<P>/part.parquet` | `<field>_s<S>_p<P>.csv` |

`per_scene` writes one file per stream and scene instead of one per
stream, scene and phase (52× fewer files on a 52-phase case).  It is the
default since 2026-12; `per_phase` was the default before and stays one
option away: `"output_partition": "per_phase"` in the case options, or
`--set output_partition=per_phase` on the command line.  The file
holds its phases in phase order, with an explicit `int32` `phase`
column, in Parquet row groups of WHOLE phases: a row group is closed
once it holds at least `output_row_group_rows` rows (default 65536; `0`
= one row group per phase, the former writer).  The row groups keep
min/max statistics on `phase` and `stage`, so a reader that filters one
phase or stage skips the other row groups without decoding them.  Select a phase by filtering on the
`phase` column (as below), never by row-group index: a phase whose cell
wrote no rows (skipped or all-zero) has no row group, so row group `k` is
not phase `k`.  CSV shards are compressed as a whole with
`output_compression` (`.csv.zst`, `.csv.gz`).

A reader that opens the stream directory as a hive dataset gets the
same columns from both layouts (`scenario, stage, block, uid, value`
plus `scene` and `phase`):

```python
import pyarrow.dataset as ds
lmp = ds.dataset("out/Bus/balance_dual.parquet", partitioning="hive")
lmp.to_table(filter=(ds.field("phase") == 3) & (ds.field("block") == 70))
```

The Python tools read every layout through
`gtopt_shared.output_reader` (`open_results(out_dir).read("Bus/balance_dual",
phase=3, block=70)`), which also handles CSV shards and returns `scene` /
`phase` as `int32` in a fixed column order.  Row order is not part of the
contract: sort by the key columns when it matters.

```bash
gtopt case.json --set output_partition=per_phase   # the former layout
```

How `per_scene` writes: the cells are fed scene by scene, one pool task
per cell, and each file is written by whichever thread finishes the next
phase of THAT file, so different streams of one scene are written in
parallel (a single-scene, many-phase run keeps every core busy).  At
most `output_buffer_cells` cells (default 512; formerly `2 x` physical
cores, at least 4) are pending at once (being produced or queued behind an earlier
phase of their files): this bounds the tables held in memory to that
many cells (plus the two probe cells below), and the files open at once
to `min(scenes, output_buffer_cells + 1) x streams`.  The log line
`write_out per_scene: ... peak N cell(s) pending (cap C), M buffered out
of order, F file(s) open, W written in parallel; dispatcher waited K
time(s), T s` reports the peaks and how often (and how long) the
dispatching thread waited at the cap.  Memory per open file: a Parquet
file holds its column metadata and the current page buffers (small); a
`.csv.zst` file also holds one zstd compression context, about 0.7-0.8
MB, so `F` open CSV+zstd files cost about `0.8 x F` MB.

Open files: at the start of a run gtopt raises its soft open-file limit
towards the hard one (`RLIMIT_NOFILE`), at most to 65536; a soft limit
already higher is kept.  The debug log shows the limit before and
after; a WARNING says when it stays below 4096 (raise the hard limit,
`ulimit -Hn`).  On Windows the C runtime's descriptor table is fixed at
8192 entries, which is the limit used below (the stdio stream limit is
raised to it with `_setmaxstdio`).  Before writing, `per_scene` probes
the first and the last phase of the first scene with output (cells
without output are never probes) to count the streams of a scene; if
the files it would keep open (that count + 25 % + 8, times `min(scenes,
(output_buffer_cells + 1) x` the largest scene merge`)`, plus 256 kept
free) exceed the limit, the run is written as `per_phase` with a
WARNING; raise `ulimit -n` or lower `output_buffer_cells` to keep
`per_scene`.  The run manifest records the layout actually written
(`output_partition_effective`).  The probe cells run on the write-out
pool together with the first cells of the run (`output_probe_overlap`,
default `true`); those cells are queued, not written, until the layout
is decided, so the pool is busy from the start instead of waiting for
two probe cells; once it is decided, their retirement and the queued
backlog are pool tasks, so the dispatcher sends the remaining cells at
once.  `output_flush_parallel = true` (default `false`) writes the ready
files in parallel, one pool task per file; a second log line splits
the write-out time into opening, encoding and closing files (summed over
threads), the time tables waited in the queue, and the wall time of the
final flush.

Staging: every result file is written under a hidden sibling
`.<name>.tmp` (e.g. `scene=1/.part.parquet.tmp`) and renamed to its
final name only after it was closed with all its phases, so a file under
a final name is always complete.  Hidden files are skipped by pyarrow
datasets and by the `<field>_s<S>...` globs.

Rerun into the same directory: a stream written in one layout removes
the leaves the other layout left for that stream and scene
(`scene=<S>/phase=*/part.parquet` / `_s<S>_p<P>.csv*` when writing
`per_scene`, `scene=<S>/part.parquet` / `_s<S>.csv*` when writing
`per_phase`; only those files, never a directory tree).  The Python
reader refuses a stream that still holds both layouts
(`MixedLayoutError`: delete the stale leaves or write into an empty
directory).

Failures: a stream whose file cannot be opened or written is marked
failed for the run and never reopened (a reopen would truncate the
phases already written), and its staging file is deleted, so it leaves
no file at all; every failure is logged at error level and listed in the
run manifest (`output_failures`), and the run exits `7` (output failure)
instead of `0` / `4`.

Interrupted write-out: a first SIGTERM during the write-out lets it
finish (all outputs written); a second one (fast stop) writes no further
cell.  Files with all their phases still get their final names; a
`per_scene` file of a scene cut short is closed (readable) but kept
under its hidden `.<name>.tmp` name and listed in the run manifest
(`output_partial_files`); exit 5.  A third SIGTERM, a second Ctrl-C,
SIGKILL or a crash leaves the open files as unfinished `.tmp` files
(unreadable Parquet without a footer) and never a partial file under a
final name.

### Output file layout and precision

Every option below changes how the result streams are stored, never the
solution: the LP, its solve and the objective are the same.  Each has a
switch back to the former writer (see
[planning options](planning-options.md)).

| Option | Default | Former writer |
|---|---|---|
| `output_row_group_rows` | 65536 (row groups of whole phases) | `0` (one per phase) |
| `output_key_encoding` | `delta` (DELTA_BINARY_PACKED keys) | `dictionary` |
| `output_value_encoding` | `auto` (plain; split only for float64 trimmed to <= 20 bits) | `byte_stream_split` |
| `output_compression_level` | 3 with zstd | `0` (codec default: zstd 1) |
| `output_drop_rounded_zeros` | `true` (sparse streams only) | `false` |
| `output_dense_continuous` | `true` (explicit 0 rows) | `false` |
| `output_write_empty` | `true` (as before; `false` = no footer-only files) | `true` |
| `output_precision` | unset (= `float32`) | unset |
| `output_mantissa_bits` | 24 (only with `bits`) | — |

**What changes for a reader.**  Every stream has a row per cell where the
variable exists, values stored as 0 included.  In a sparse stream
(`output_dense_continuous = false`, `output_dense_integer = false`; duals
are never sparse) rows whose stored value is 0 are not written: read a
missing row as 0.  Code that reads a missing row as 0 is right with both.
Every stream still gets its file, a schema +
footer only (~440 B) when it has no rows; `output_write_empty = false`
(opt-in) skips those files, and the readers above
(`gtopt_shared.output_reader`, `gtopt_compare_runs`, `gtopt_check_output`,
the GUI) then read a missing stream as 0.  A `per_scene` row group may hold
several phases, so select a phase by its `phase` column (statistics
prune it), never by row-group index.

**Measurements** (a 2-year national case, 49 streams x 2 scenes, SDDP simulation pass,
CPLEX; Parquet files only, native writer, sparse continuous streams):

| Layout | Files | Bytes | vs former `per_scene` |
|---|---:|---:|---:|
| former `per_phase` (1.3.0) | 4,578 | 11.86 MB | 0.97 |
| former `per_scene` (1.3.0) | 98 | 12.24 MB | 1.00 |
| new defaults, `per_phase` | 4,578 | 8.06 MB | 0.66 |
| new defaults, `per_scene` | 98 | 4.74 MB | 0.39 |

The default files include the footer-only ones (~440 B each): 392
per_phase cells (279 already empty before, 113 more once their
rounded-zero rows are dropped) and 6 per_scene files (3 all-zero
streams x 2 scenes).  `output_write_empty = false` skips them: 4,186
and 92 files, about 0.17 MB and 3 KB less.

The `per_scene` gain comes mostly from the row groups (one per phase
cost ~120 B of page headers, dictionaries and footer metadata each,
4,299 of them), then plain float32 values (-7 %), zstd level 3 (-3 %)
and the dropped noise rows (42.8k rows, -1 %).  Reading a whole stream
was 4x faster (fewer row groups to decode).  CEN 1y (cen_long_term_1y):
1.60 MB former `per_phase` -> 1.40 MB `per_phase`, 1.08 MB `per_scene`.

**Precision** (`output_precision`, same layout, a 2-year national case):

| Mode | Max relative error | Bytes |
|---|---:|---:|
| `float32` (default: 7-decimal grid + float32) | 6e-8 relative, 5e-8 absolute (the grid) | 4.74 MB |
| `bits`, `output_mantissa_bits = 24` | 2^-24 = 6.0e-8 | 5.21 MB |
| `bits`, `output_mantissa_bits = 20` | 2^-20 = 9.5e-7 | 4.48 MB |
| `full` (float64, unrounded) | 0 | 8.56 MB |

`bits` rounds the float64 mantissa to N significant bits (to nearest,
ties to even; relative error <= 2^-N) and keeps the float64 range, so
it never underflows (float32 flushes values below 1.2e-38 to 0) or
overflows (above 3.4e38).  `output_round_decimals` is then only the
absolute zero floor: |x| < 0.5 x 10^-d is stored as 0.  24 bits is the
float32 precision, a drop-in for the default; 20 bits is the smallest
setting still inside the solver tolerance (below).

**Relation to the solver tolerance.**  The solvers stop at primal
feasibility and dual optimality tolerances of 1e-6 on the scaled rows
(after equilibration and `scale_objective`), so a solution value is only
determined to about 1e-6 relative: any two optimal solves may differ by
that much.  float32 / 24 bits (6e-8) is ~17x below it, 20 bits (9.5e-7)
just inside it; 7 decimals (5e-8 absolute) is below the 1e-6 absolute
noise of a 1 MW / 1 m3/s variable.  Keep `full` for LP debugging and
for duals that feed cuts or prices outside gtopt at full precision.

**Large cases.**  The gains above were measured on a 98-file case.  With
`per_scene` each open file buffers one row group (its encoded pages,
up to `output_row_group_rows` rows) until the next phase closes it; the
peak over the run is reported in the per_scene timing log line ("open
row groups peak N row(s), X MiB").  On a case with many scenes x
streams open at once, lower `output_row_group_rows` if that peak
matters; a phase that alone exceeds the limit gets its own row group,
so very large phases gain only from the encodings and the codec level.

### Export the LP model

Save the linear programming formulation for debugging or external solvers:

```bash
gtopt system_c0.json --lp-file model.lp
```

### MPS output for external solvers

`--lp-file` writes CPLEX LP by default.  Use `--lp-format mps` (or give a
`--lp-file` ending in `.mps`) to write the model as an MPS file instead, with
the same row/column names and `MARKER` sections for integer columns, so
external solvers can read it directly without an `.lp` → `.mps` conversion:

```bash
gtopt system_c0.json --lp-file model.mps --lp-only
gtopt system_c0.json --lp-file model --lp-format mps --lp-only
```

Every backend writes both formats with its own library, keeping the same
row and column names in the `.lp` and the `.mps` file, except cuOpt, which
only writes MPS:

| Backend | `.lp` | `.mps` |
|---------|-------|--------|
| CPLEX, Gurobi, MindOpt, HiGHS, SCIP | yes | yes |
| CBC / CLP (OSI) | yes | yes (binary columns as `BV` bounds) |
| cuOpt | no | yes |

Without an explicit format (`--lp-file model`), gtopt writes LP when the
backend can, and otherwise the format the backend supports (MPS for cuOpt),
logging a warning that names the file written.  A format named explicitly,
with `--lp-format` or a `.lp` / `.mps` extension on `--lp-file`, is strict:
when the backend cannot write it, gtopt reports an error naming the backend
and suggesting the other format, and does not switch format.  With
`--lp-only` that error ends the run with a non-zero status; otherwise the
solve continues without the dump.  The diagnostic dumps (`--lp-debug`, error
and high-kappa LPs) always fall back to the format the backend supports.

Every model file gtopt writes is compressed: the `--lp-file` dump, the
`--lp-debug` / SDDP dumps, the error, elastic and high-kappa LPs and the
aperture-failure dumps.  The codec is `lp_compression` (`--lp-compression`):
`zstd` (default, `model.lp.zst` / `model.mps.zst`), `gzip` (`model.lp.gz`)
or `none` (plain `model.lp`).  gtopt compresses with its built-in libzstd /
zlib only; any other codec name (`lz4`, `xz`, ...) falls back to `zstd`.
The solver writes a raw temporary `.model.lp.<pid>.n<k>.tmp.lp` in the
target directory, which is compressed (or, with `none`, renamed) atomically
into the final name and then removed on every path, so no raw or partial
model file is ever left behind (a forced exit removes it through the
temporary registry; after a `SIGKILL` the start-up sweep does).  A failed
`--lp-file` write is an output write failure (exit code 7); a failed
diagnostic dump only logs a warning.

Reading a compressed model: `zstd -d model.lp.zst` (or `zstdcat`),
`gunzip model.lp.gz`; `gtopt_check_lp` and `run_gtopt` accept the
compressed names directly.

### Build without solving

Create the LP and exit (useful for validation or LP export):

```bash
gtopt system_c0.json --lp-file model.lp --lp-only
```

Add `--lp-scales` to also write `model.scales.json` (objective scale,
block weights, numerics) and `model.scales_{cols,rows}.parquet` (scaled
columns and rows), what is needed to read the dumped model in physical
units; `--lp-scales summary` writes the JSON only.  See
[LP scales](lp-scales.md).

### Single-bus mode

Ignore network topology and solve as a single-bus (copper-plate) system:

```bash
gtopt system_c0.json --set use_single_bus=true
```

### Kirchhoff (DC power flow) mode

Enable DC power flow constraints for multi-bus systems:

```bash
gtopt system_c0.json --set use_kirchhoff=true
```

### Reservoir spill O&M cost

Every reservoir pays a small spill O&M cost (default 1 \$/hm³, at most
0.01 \$/MWh of energy equivalent) on its own spill; it breaks
spill-degenerate SDDP faces.  Change or disable it with:

```bash
gtopt case.json --set model_options.spill_om_cost=0.5   # $/hm3
gtopt case.json --set model_options.spill_om_cost=0     # off (old LP)
```

A per-reservoir `spill_om_cost` overrides the global value.  Validation
logs the reservoirs whose cap binds; see
[input data, Spill O&M cost](input-data.md#spill-om-cost).

The converters that write reservoirs (`plp2gtopt`, `plexos2gtopt` and
its AEMO ISP builders, `sddp2gtopt`, `ose2gtopt`, `sienna2gtopt`,
`tcheby2gtopt`, `gridrecon2gtopt`, `gtopt-daily build`) write
`model_options.spill_om_cost = 0.1` \$/hm³ in the cases they generate
(the shared constant `gtopt_shared.cli_flags.DEFAULT_CONVERTER_SPILL_OM_COST`).
Each takes `--spill-om-cost USD_PER_HM3` (`0` writes `0`, spill O&M
off).  The value is added on top of any spill price of the source data
(`plp2gtopt --plp-spill-costs`, `plexos2gtopt --spill-fcost`,
`sddp2gtopt --spill-cost psr`, a configured `spillway_cost`), never
replaces it.  A value already present (the base case of `gtopt-daily`,
a `gridrecon2gtopt` config) wins over the default, and gtopt's
`--set model_options.spill_om_cost=…` wins over the written value.

### Solver parameter files (`solvers/<solver>.prm`)

A case can carry backend-native solver tuning in
`solver_options.param_file` (CPLEX `.prm`; cuOpt reads it too, and
derives its `cuopt.cfg` sibling from the same directory).  The file is
read by the backend before gtopt applies its typed `solver_options`
fields, so an explicit `optimal_eps`, `threads`, … still wins over the
same parameter in the file.

- **Auto-discovery**: when `param_file` is not set (JSON, `--set`),
  gtopt looks for `<input_directory>/solvers/<solver>.prm`, where
  `<solver>` is the backend the LP is actually built with (`--solver`,
  else the planning pin, else `$GTOPT_SOLVER` / the plugin priority).
  The converters (`plp2gtopt`, `plexos2gtopt`) emit this layout.  A
  `.prm` in the case root or under `<cwd>/input/solvers` is **not**
  picked up.
- **Relative paths**: a relative `param_file` (e.g. the
  `"solvers/cplex.prm"` the converters pin) is case data.  It is
  resolved against `input_directory` **first** — the case directory
  wins — and against the working directory only when the case has no
  such file.  The log names the location used:

  ```text
  solver_options.param_file 'solvers/cplex.prm' resolved against input_directory '<case>': '<case>/solvers/cplex.prm'
  ```

  The same applies to every `SolverOptions` bundle (monolithic, MIP-start
  relaxation, SDDP forward/backward, cascade).
- A file that cannot be found anywhere is reported at WARN and the
  solver runs with its **default** parameters.
- **File-naming entries**: in the default trust mode, entries that make
  the solver itself open a file or server (HiGHS `log_file`,
  `write_model_file`, `read_basis_file`, CPLEX `CPXPARAM_WorkDir`, Gurobi
  `LogFile` / `ResultFile`, ...) are dropped **when the parameter file
  comes from the case** — resolved against `input_directory`, including
  the auto-discovery above, or a warm-start sibling next to such a file.
  Operator-supplied files (absolute paths outside `input_directory`, the
  working-directory fallback) are applied unchanged.
  `GTOPT_PLUGIN_TRUST=strict` drops them from every parameter file;
  `GTOPT_PLUGIN_TRUST=permissive` or `--solver-param-allowlist` keeps
  them (see [Solver parameter files](security.md#solver-parameter-files)).
- The resolved absolute path is recorded in `gtopt_state.json`, so a
  replay of the snapshot uses the same tuning.
- Only CPLEX and cuOpt read the main parameter file; with other backends
  gtopt warns that it is ignored (HiGHS, MindOpt and Gurobi read only a
  `<solver>_warmstart.*` sibling of it).

#### What the CPLEX `.prm` controls, and what it cannot

The CPLEX backend resets every parameter to its default, applies the
`.prm`, then writes the typed `solver_options` on top.  Some typed fields
are always written, so the matching `.prm` lines never take effect:

| `.prm` key | Overwritten by | When |
|------------|----------------|------|
| `CPXPARAM_Preprocessing_Presolve` | `presolve` (a bool, default `true`) | always |
| `CPXPARAM_LPMethod` | `algorithm` | when not `default`; the SDDP forward / backward passes resolve `default` to `barrier`, so only monolithic solves keep the file's method |
| `CPXPARAM_Threads` | `threads` | when `> 0` (SDDP passes: 1) |
| `CPXPARAM_Parallel` | `deterministic_parallel` | always |
| `CPXPARAM_SolutionType`, `CPXPARAM_Barrier_Crossover` | `crossover` | always (so a `.prm` cannot turn barrier crossover back on behind the typed option) |
| `CPXPARAM_Simplex_DGradient` | `dual_pricing` | only when `dual_pricing` is set |

gtopt warns once per file and key when such a line differs from the
typed value.  Keep method / presolve / threads choices in the typed
options (`solver_options`, `sddp_options.forward_solver_options`,
`sddp_options.backward_solver_options`) and use the `.prm` for the
parameters gtopt has no typed field for (tolerances, MIP cuts, ...).

SDDP / cascade solves with CPLEX, the `plp2gtopt` case files and
`basis_cross_mode = off`:

| Solve | Method | Presolve | Comes from |
|-------|--------|----------|------------|
| forward pass | barrier, crossover resolved per run (none when nothing needs a vertex; a following simulation pass needs one unless `forward_crossover_with_simulation: false`), threads 1 | on | SDDP pass defaults (`apply_sddp_pass_defaults`, `sddp_forward_crossover.hpp`); a seeded forward (`basis_cross_mode` `warm` / `backward_to_forward` / `full_cross`; HiGHS and CPLEX default to `full_cross`) is a warm dual simplex off the saved basis under the default `forward_param_profile = warm` (barrier + crossover only on the first, unseeded solve of each cell; `forward_warm_fallback_ratio` guards slow cells); under `forward_param_profile = main` it keeps the pass method, and barrier ignores the seed (warning at the start of the solve, `seed unused by barrier` in the summary) |
| backward, first aperture of a chain | seeded (`backward_seed_source`, `basis_cross_mode`): dual simplex off the saved basis; unseeded: the backward pass method (barrier), or barrier + primal crossover when its basis is captured for the next iteration (cold anchor) | off seeded / on cold | code (`sddp_aperture.cpp`, `sddp_backward_seed.hpp`) + `cplex_warmstart.prm` when seeded |
| backward, warm aperture chain | dual simplex off the resident basis | off | code (`sddp_aperture.cpp`) + `cplex_warmstart.prm` (`CPXPARAM_Advance 1`) |
| simulation pass | barrier + primal crossover (vertex duals); states re-optimised (free); a UB departing from the training one is reported by `simulation_ub_check` | on | `sddp_iteration.cpp` (simulation block) |

Which file applies to which solve class (logged once per process at
info, e.g. `CPLEX: loaded parameter file '.../cplex_warmstart.prm' (1
parameters) for warm (advanced-basis) re-solves, applied last`):

- `cplex.prm` (the `param_file`): every solve, as the base.
- `cplex_warmstart.prm` (sibling of `param_file`): only the warm
  (advanced-basis) re-solves — SDDP apertures 2..N of a chain, the
  backward target re-solve under `forward_to_backward`, the root-basis
  cache solve and the fixed-MILP dual pass; on top of the typed options,
  for the keys it lists.  Formerly the LinearInterface solve
  path dropped the advanced-basis request, so this file never reached the
  SDDP aperture re-solves.

Dual simplex pricing, the measured lever for the warm aperture chain
(devex: -16 to -22 % CPLEX ticks per warm re-solve on a 2-year national case), is either
a line in `cplex_warmstart.prm` (`CPXPARAM_Simplex_DGradient 5`) or the
typed `sddp_options.backward_solver_options.dual_pricing: "devex"`.

The CPLEX parameters are parsed once per process; a live env re-applies
them only when the option bundle of a solve changes (cold → warm: once
per aperture chain, a warm → warm chain writes nothing).  Every clone /
low_memory reload opens a fresh CPLEX env that gets the full set;
`GTOPT_CPLEX_PARAM_STATS=1` logs the env and parameter-application
counts and times every 500 envs.

`plp2gtopt` ships a **method-neutral** `solvers/cplex.prm` for `sddp` /
`cascade` (no `LPMethod`, `Advance`, `Preprocessing_Presolve` or
`MIP_*` line); for `monolithic` it ships the bundled MIP-tuned file
(barrier, Gomory cuts).  The iterative file must still exist: the
backend finds `cplex_warmstart.prm` next to it.  Earlier converter
versions pinned `LPMethod 2` / `Preprocessing_Presolve 0` there; those
lines never reached an SDDP forward solve.  Regenerate
such cases, or delete the three lines, to silence the warning.

**Devex dual pricing for the warm aperture chain (measured in a replay
harness only).**  CPLEX's default dual pricing is steepest edge.  On the
warm aperture re-solves (a few hundred dual iterations each from a
resident basis) devex pricing (`CPXPARAM_Simplex_DGradient 5`) needs more
iterations but far less work per iteration.  On CEN 2-year aperture
chains replayed with CPLEX 22.1.1 outside gtopt (13 phases of one scene,
17 warm solves per chain) it took 16 % fewer deterministic ticks per warm
solve at SDDP iteration 1 and 22 % at iteration 2 (better in 11 and 12 of
the 13 chains); with `aperture_solve_order = reverse` on top, 27 % and
46 %.  Steepest-edge variants (`2`, `3`), standard pricing (`1`), primal
simplex, sifting and `CPXPARAM_Advance 2` were all slower.

It is not yet usable from a case: the line was added to
`solvers/cplex_warmstart.prm` in a full CEN 2-year run and had no effect
(the work per warm iteration stayed at 0.36-0.37 ticks, against 0.25-0.28
with devex in the harness, and the log shows no load of that file), so
the warm-start file does not reach the SDDP warm aperture solves today
(issue on the SDDP / PLP speed work).

### Recommended SDDP solver profiles (measured, 1.4.0)

Benchmarks on MLT cases (sin_2026_sddp L3, cen_long_term_1y;
investigation report 2026-12-13):

| Profile | Where it wins | Measured |
|---------|---------------|----------|
| `forward_solver_options { algorithm: "dual", advanced_basis: true }`, `backward_solver_options { algorithm: "dual" }` | every HiGHS/CPLEX SDDP case | cen 1y: forward −46 %, total −18 % |
| CPLEX backend for small-cell MLT (cells ~1.8k rows) | solver time per iteration | 2.2× less than HiGHS 1.16.1 |

Anti-patterns (measured worse or neutral — do not copy into case files):

- CPLEX `Advance 2` + warm presolve as a blanket preset: **3× worse**
  (7899 s vs 2595 s on sin_2026 L3). The basis crush starts ~7× slower per
  iteration and never amortizes on 40 ms warm re-solves; the resident basis
  is worth more than the reduced model.
- Pinning `CPX_PARAM_DPRIIND` in the warm-start profile: neutral (+1.9 %,
  noise). The default AUTO already selects steepest-edge when it pays.

#### HiGHS DSE fork (optional, per-case activation)

gtopt consumes the tagged public fork
[`gtopt-community/HiGHS-dse`](https://github.com/gtopt-community/HiGHS-dse)
(MIT, like upstream HiGHS), branch `gtopt/dse-carryover-1.16.1`, tags
`gtopt-1.16.1-dse.1` to `gtopt-1.16.1-dse.9`; `dse.9`, built with HiPO, is
the HiGHS gtopt uses and ships (release tarball, sealed package,
`install.sh`, CI; pinned by commit in `tools/highs_pin.sh`):

- `dse.1`: one commit on top of 1.16.1: carry over dual steepest-edge
  weights when rows are added (the re-solve after installing cuts skips
  the DSE weight re-initialization);
- `dse.2`: the same carry-over, default off, when an identical basis is
  set;
- `dse.3`: the MIP user interrupt is forwarded to the inner LP solves, so
  an interrupted MIP stops promptly instead of finishing a long LP
  (measured: 39 s → 0.3 s);
- `dse.4`: HiPO engine `adaptive` (`hipo_engine`, default `v1`; gtopt
  asks for `adaptive`), which finishes weekly unit-commitment LPs where
  `v1` stalls and falls back to the serial IPX, crossover from the last
  interior point when the interior point method makes no progress, the
  user's scaling inside the MIP, `mip_root_user_basis` /
  `mip_restart_root_basis`, and the pluggable basis LU (gtopt-lu, not
  built by default);
- `dse.5`: when HiPO stops optimal just short of IPX's start tolerance,
  crossover starts from HiPO's point (`hipo_crossover_shortcut_tolerance`,
  default 1e-6; the clean-up is bounded by
  `hipo_crossover_shortcut_cleanup_max_work`, default 100, else the LP is
  solved again the old way): a weekly UC relaxation that ran out of 3600 s
  finishes in about 610 s.  Exact dual steepest-edge weights are bounded
  (`dual_steepest_edge_initial_weights_max_work`, default 10; unit weights
  past it), passed to the MIP's LPs too; faster HiPO vector loops and
  ordering.  The new options change `HighsOptions`: install the library
  and the `highs` executable together;
- `dse.6`: the simplex clean-up after an imprecise crossover uses primal
  simplex by default (the default HiPO engine is still `v1`);
- `dse.7`: the dual simplex no longer stalls on infeasible LPs whose rays
  have very large values (new HiGHS options `dual_simplex_stall_limit` and
  `dual_simplex_stall_use_primal`); the clean-up after postsolve does not
  perturb bounds, which could undo the crossover result; HiPO claims
  infeasibility only with a proof;
- `dse.8`: gtopt-lu 0.4.0; a MIP with `simplex_lu_backend = gtlu_basis`
  and scaling on could end as optimal with a wrong objective (the default
  backend `highs` was never affected); the LU backend can be switched
  between two solves of the same LP, which gtopt does when it retries a
  failed LP; optional diving at the root node
  (`mip_heuristic_root_diving`, off by default); fixes of upstream HiGHS
  after 1.16.1 in presolve, MIP cuts and the parallel MIP solver;
- `dse.9`: a thread that had run HiGHS could crash the process when it
  ended (the worker threads are detached before they are told to leave).

- **ABI break, intentional**: the patch adds a member to `HighsOptionsStruct`,
  so the fork is NOT a drop-in `libhighs.so` under a plugin built against
  upstream headers (heap corruption reproduced). Consume by configuring
  gtopt against a prefix installed from this fork (default prefix below,
  or `-DHIGHS_ROOT_DIR=`) and rebuilding it — `FindHiGHS.cmake` resolves headers and library together, and the
  plugin shadowing check passes because RUNPATH and headers coincide.
- Arm an install with `bash tools/build_highs_hipo.sh --fork pinned` (or
  `scripts/install-highs-dse.sh`, same build; `tools/setup_sandbox.sh`
  does it by default): commit-verified clone of the tag, production flags
  incl. HiPO + OpenBLAS, installed to `~/opt/highs-<pin>-dse.9-b2` (`-<HIGHS_RECIPE>` of
  `tools/highs_pin.sh`).  A fresh
  gtopt configure then picks it up: `GTOPT_HIGHS_DSE` (default ON) makes
  the newest `~/opt/highs-<pin>-dse.<N>` with HiPO the default prefix and
  configure prints `Solver plugin: HiGHS DSE fork`; `-DHIGHS_ROOT_DIR=`
  overrides it, `-DGTOPT_HIGHS_DSE=OFF` keeps upstream.  A build dir
  configured before keeps its cached `HIGHS_ROOT_DIR`.
- Measured: −27 % on synthetic warm re-solves ≥ 15k rows, −93 % on the
  feasibility re-solve pattern, neutral (+0.7…+1.8 %) on the MLT cases
  above; identical objectives and iteration counts everywhere.
- Activation is per case: `carry_over_dse_weights_when_adding_rows = true`
  in `solvers/highs_warmstart.opts` (default off, bit-identical without it).

### HiGHS options file (`highs.opts`)

The HiGHS plugin applies a HiGHS options file to **every** solve, LP and
MIP, so any HiGHS option without a typed gtopt field can be set per case,
including the options of the gtopt HiGHS fork:

```ini
# solvers/highs.opts — HiGHS options-file format: name = value
simplex_lu_backend = gtlu_basis        # fork only
mip_root_max_separation_rounds = 10    # fork only
mip_max_nodes = 100000
```

Which file: `solver_options.param_file` itself when its file name starts
with `highs` (`solvers/highs.opts`, or `solvers/highs.prm`, which gtopt
auto-discovers when the case runs with `--solver highs` and sets no
`param_file`); otherwise the sibling `highs.opts` next to `param_file`
(cases usually pin `param_file` to `solvers/cplex.prm`).  Without
`param_file` no file is read.

The file is applied after the per-solve reset of the options gtopt
manages and **before** the typed `solver_options` fields, which win on
conflict (for example `algorithm` sets `solver` / `simplex_strategy`,
`scaling` sets `simplex_scale_strategy`, `time_limit`, `mip_gap`).  On
warm (advanced-basis) re-solves `highs_warmstart.opts` is applied last and
still wins for the keys it lists.  An option the linked HiGHS does not
know (upstream HiGHS lacks the fork's options) or a value it rejects is
skipped with one warning per file and option; the solve proceeds.  As for
every parameter file, entries that name files (`log_file`,
`read_basis_file`, ...) are dropped from case-supplied files (see
[security](security.md#solver-parameter-files)).  The file is read once
per run.

### cuOpt tuning file (`cuopt.cfg`)

When the cuOpt (GPU) backend is selected and the planning option
`solver_options.param_file` points into a `solvers/` directory (GTOpt
cases typically pin it to the CPLEX `solvers/cplex.prm`), the cuOpt
plugin also reads a **sibling** tuning file from that same directory:
`cuopt.cfg` (preferred) or, when no `.cfg` exists, the legacy
`cuopt.prm`. The pairs are applied **last**, so they override every
default the plugin sets — including the algorithm mapping — with one
exception: for an LP a non-zero `presolve` is ignored (warned once)
whenever the version policy runs presolve off (cuOpt < 26.12, 26.12.0
pre-releases, and a lone-barrier LP on >= 26.12; see the `presolve` row
below).

`cuopt.cfg` is standard INI — the same dialect as `.gtopt.conf`
(`key = value`, `#`/`;` comment lines, inline trailing comments,
optional `[cuopt]` section) — and values may be the **documented names**
instead of cuOpt's integer codes (case-insensitive; plain numbers are
always accepted too):

```ini
# solvers/cuopt.cfg — example
[cuopt]
method    = concurrent      ; concurrent | pdlp | dual_simplex | barrier
presolve  = pslp            ; default | off | papilo | pslp
crossover = on              ; booleans: true/false, on/off, yes/no, 1/0
pdlp_solver_mode = stable3  ; stable1 | stable2 | methodical1 | fast1 | stable3
pdlp_precision   = mixed    ; default | single | double | mixed
mip_determinism_mode = deterministic
relative_gap_tolerance = 1e-4
warmstart = on              ; plugin-local: auto warm start
simplex_factor_backend = native ; native | gtlu (pluggable cuOpt build)
crossover_backend = highs       ; native | highs | off (pluggable cuOpt build)
crossover_highs_cleanup = highs ; none | highs | cuopt (with crossover_backend = highs)
```

A symbolic value that matches neither a documented name nor a boolean
is dropped with a warning listing the expected names — never forwarded
as garbage. Legacy `cuopt.prm` files (`<name> <value>` per line) keep
working unchanged and also accept the named values.

Any parameter from cuOpt's `constants.h` is accepted (the string-keyed
setter handles integer- and float-typed parameters too). The most
useful keys:

| Key | Values | Effect |
|-----|--------|--------|
| `presolve` | `default`, `off`, `papilo`, `pslp` (or `-1`/`0`/`1`/`2`) | By default the plugin presolves LPs with `pslp` on cuOpt 26.12 (final) and later and runs them without presolve on older releases and 26.12.0 pre-releases such as the `26.12.0a93` nightly (cuOpt 26.10.1's PSLP can report an infeasible LP as optimal); MIPs keep cuOpt's default.  For an LP the key is **ignored** (warned once) whenever that policy runs presolve off: on cuOpt < 26.12, and for a lone-barrier LP on >= 26.12, whose barrier returns the vertex only without presolve; `off` / `0` always passes.  Avoid `papilo` with crossover on LPs: PDLP + crossover then crashes inside cuOpt (26.10.1, 26.12).  Note any non-`off` value disables the plugin's auto warm start for that solve, and the key is ignored (with a warning) while a MIP start is set |
| `method` | `concurrent`, `pdlp`, `dual_simplex`, `barrier` (or `0`–`3`) | same override as `GTOPT_CUOPT_METHOD` but per-case.  gtopt's `algorithm` maps as named: default / `dual` → `dual_simplex` (a vertex with basic duals), `barrier` → `barrier` (crossover when crossover is on; on a WSL2 host with cuOpt < 26.10 it runs `concurrent` instead, warned once, because that barrier hangs there; on cuOpt >= 26.12 a lone-barrier LP runs without presolve, the only setting that returns the exact vertex), `primal` → `dual_simplex` with a notice (cuOpt has no primal simplex).  `concurrent` and `pdlp` only through this key or `GTOPT_CUOPT_METHOD`; `concurrent` returns the barrier interior point when barrier wins its race (warned once).  This key and `GTOPT_CUOPT_METHOD` pin the method of the **first** solve attempt only: an algorithm-fallback retry runs the method of its own algorithm (barrier, then dual simplex), so a failed PDLP attempt is not just re-run |
| `crossover` | boolean | vertex duals from the PDLP/barrier legs |
| `simplex_factor_backend` | `native`, `gtlu` (or `0`/`1`) | basis LU for dual simplex, primal clean-up and CPU crossover: `native` (default, cuOpt's right-looking LU + MPF) or `gtlu` (`gtopt-lu::BasisLu`, needs a cuOpt build with `CUOPT_GTLU_FACTOR=ON`). Env overrides: `GTOPT_CUOPT_SIMPLEX_FACTOR_BACKEND`, then cuOpt's `CUOPT_SIMPLEX_FACTOR_BACKEND`. Older cuOpt builds reject the key with a warning and keep native LU |
| `crossover_backend` | `native`, `highs`, `off` (or `0`/`1`/`2`) | CPU crossover after PDLP/barrier. Default: `highs` for LPs when the loaded cuOpt has this key and gtopt's libhighs has the crossover (else `native`), `native` for MIPs. `native` (cuOpt crossover with `crossover_cleanup`), `highs` (HiGHS/IPX crossover loaded dynamically via the `highs_xover_*` C ABI v1 from libhighs; degrades to `native` with a warning if libhighs lacks the symbols or fails), or `off` (diagnostic: return the interior point with a non-optimal status). Env overrides: `GTOPT_CUOPT_CROSSOVER_BACKEND`, then cuOpt's `CUOPT_CROSSOVER_BACKEND`. Library lookup: `CUOPT_HIGHS_XOVER_LIBRARY`, process symbols, `libhighs.so` |
| `crossover_highs_cleanup` | `none`, `highs`, `cuopt` (or `0`/`1`/`2`) | only with `crossover_backend = highs`: clean-up of a non-optimal HiGHS crossover vertex: `none`, `highs` (cuOpt default: HiGHS primal simplex inside libhighs, needs the `highs_xover_compute_v2` ABI of the HiGHS fork), `cuopt` (cuOpt primal simplex phase 2 from the returned basis). cuOpt env: `CUOPT_CROSSOVER_HIGHS_CLEANUP` |
| `crossover_highs_library` | absolute path | only with `crossover_backend = highs`: the `libhighs` whose crossover cuOpt loads. Default: the one of gtopt's own HiGHS plugin (cuOpt itself searches nowhere). A file without the `highs_xover_*` symbols, or none found, warns once and cuOpt uses its native crossover |
| `crossover_cleanup` | `0`/`1` (default `1`) | native crossover clean-up: `1` scale-aware (relative cost perturbation + primal-simplex fast path for nearly feasible bases), `0` legacy dual phase 1/2 clean-up |
| `pdlp_solver_mode` | `stable1`, `stable2`, `methodical1`, `fast1`, `stable3` (or `0`–`4`) | PDLP restart strategy |
| `pdlp_precision` | `default`, `single`, `double`, `mixed` (or `-1`/`0`/`1`/`2`) | `single`/`mixed` can help on GeForce GPUs with throttled fp64 |
| `infeasibility_detection`, `strict_infeasibility` | `0`/`1` | PDLP infeasibility-verdict controls (relevant before trusting lone-PDLP verdicts) |
| `time_limit`, `iteration_limit`, `work_limit`, `node_limit` | numeric | solve budgets (MIP: `node_limit`) |
| `absolute_/relative_gap_tolerance`, `absolute_/relative_primal_tolerance`, `absolute_/relative_dual_tolerance` | float | LP convergence tolerances |
| `mip_relative_gap`, `mip_absolute_gap`, `mip_integrality_tolerance` | float | MIP termination |
| `mip_determinism_mode` | `opportunistic`, `deterministic` (or `0`/`1`) | parallel B&B reproducibility |
| `mip_heuristics_only`, `mip_scaling`, `mip_presolve`, `mip_symmetry`, cut-family toggles (`mip_*_cuts`) | int | MIP search shaping |
| `dual_postsolve` | `0`/`1` | recover duals through presolve (on by default) |
| `num_cpu_threads`, `num_gpus`, `random_seed` | int | resources / reproducibility |
| `folding`, `augmented`, `dualize`, `ordering`, `barrier_iterative_refinement`, `eliminate_dense_columns`, `cudss_deterministic` | int | barrier (cuDSS) internals |
| `per_constraint_residual`, `save_best_primal_so_far`, `first_primal_feasible` | `0`/`1` | PDLP residual semantics / stop-early |
| `warmstart` | boolean | **plugin-local** (not forwarded to cuOpt): per-case default for the automatic PDLP warm start on incremental re-solves. Precedence: default (on) < tuning file < `GTOPT_CUOPT_WARMSTART` env |

**Vertex check** (env `GTOPT_CUOPT_VERTEX_CHECK=demote|warn|off`,
default `demote`): cuOpt can report Optimal after a failed crossover
(log "Crossover status: 4") and return the barrier / PDLP interior point
with its objective; the C API has no crossover status.  With crossover
on, the plugin checks every OPTIMAL LP result against its own copy of the
model at O(nnz) cost: at most m columns plus row activities strictly
inside their bounds ("on a bound" = within `1e3 * eps * (1 + |value|)`),
bound and row violations within `1e-6` relative, and `c^T x + offset`
equal to the reported objective within `1e-9` relative.  A result that
fails is logged and, under `demote`, treated as a numerical error so the
fallback chain re-solves it; `warn` keeps it.  The plugin also reads the
primal and reduced-cost vectors into `n + m` entries and keeps `n`:
cuOpt's PDLP + crossover returns `n + m` (its crossover slack columns)
and the getters copy all of them (heap overrun).

**Version gates and pre-releases**: the fixes gated on a release (PSLP
presolve and lone-barrier vertex on 26.12, WSL2 barrier on 26.10) need the
final release.  `cuOptGetVersion` reports only `major.minor.patch` (the
`26.12.0a93` nightly reads `26.12.0`), so the plugin also reads the
`VERSION` file of the pip wheel next to the loaded library and gates a
`26.12.0` pre-release as 26.11.  Without that file (conda or source
installs) the runtime triple gates as a final release.

**Solution after a model edit**: after rows or columns are added or
deleted, `col_solution()`, `row_price()` and `reduced_cost()` return zeros
until the next solve (never the previous solve's values shifted onto other
rows); the cached dual is compacted with deleted rows, so the automatic
warm start stays aligned.

Unknown keys log a warning and are skipped; the solve proceeds.

With `log_mode = detailed` the cuOpt solve log of a cell goes to
`<stem>.log`; each algorithm-fallback retry writes its own
`<stem>.fallback<k>.log` (k = 1, 2, ...), because cuOpt truncates its
log file on every solve and a retry would otherwise erase the log of the
failure it retried.

### Naming and unit dictionaries

The field-name aliases (naming dialects) and the unit dictionary are
compiled into the `gtopt` binary, so they always match its version.  The
copies installed under `<prefix>/share/gtopt/` are reference material
and are never read automatically.  To use a custom dictionary, point an
environment variable at it:

| Variable | File |
|----------|------|
| `GTOPT_NAMING_DIALECTS_FILE` | naming dialects (`naming_dialects.json` format) |
| `GTOPT_UNIT_DIALECTS_FILE` | unit dictionary (`unit_dialects.json` format) |

gtopt logs the override, warns when it lacks entries of the built-in
dictionary (probably a stale copy), and falls back to the built-in one
when the file is missing, empty or invalid.

Every alias is global: the input canonicaliser rewrites it on any element,
and `--naming-dialect <name>` writes each canonical key with the first
alias of that dialect, whatever the element.  The `class` tag of a row is
documentation (and the scope of the `class_aliases[]` section, which only
the AMPL resolver reads).  Besides the classic elements, the dictionary
covers the newer classes where the source tool has a 1:1 name:

| Dialect | Newer-class aliases |
|---------|---------------------|
| `plp` | LNG terminal (`plpcnfgnl.dat`): `VMax` → `emax`, `Vini` → `eini`, `CAlm` → `ecost` (`CVer`, a liquid-side vent cost, has no gtopt field: plp2gtopt maps it to a gas-side flare only under `--legacy-profile`) |
| `pypsa` | carrier stores: `e_initial` → `eini`, `e_cyclic` → `daily_cycle`; carrier converter (Link): `bus0` → `from_node`, `bus1` → `to_node`, `p_nom` → `capacity`; hydrogen demand: `p_set` → `lmax` |
| `plexos` | gas supply (Gas Field): `Production Cost` → `cost`, `Max Production` → `fmax`; gas pipe: `Max Flow Day` → `fmax`; LNG terminal: `Max Volume`, `Initial Volume`; line commitment: `Start Cost`, `Min Up Time`, `Min Down Time`, `Initial State` |

`tools/check_naming_dialects.py` reports stale or colliding rows and the
fields that have no alias.

A field without an alias in a dialect is not an error: the canonical key
passes the input rewrite unchanged, and `--naming-dialect` keeps it on
output.  The dictionary records that absence explicitly in
`passthrough[]` — per `(dialect, class)` the fields that dialect spells
like gtopt, or `["*"]` when the dialect has no counterpart of the class.
The unit test `naming dialects — every dialect decides every element field
and AMPL parameter` requires every element field (read from the JSON
contracts) and every user-constraint parameter to be aliased or passed
through in every dialect, so a new field fails until each dialect has
been decided; the failure message prints the row to paste.

An unknown dialect name in `--naming-dialect` or
`model_options.naming_dialect` is an error that lists the known dialects.

### SI unit catalog

Every unit string that crosses a file boundary (cut files, inputs,
outputs, converter metadata) must be an expression of the SI unit catalog
`share/gtopt/units_catalog.json`, the single source of truth
shared by C++ (`gtopt::units`, `include/gtopt/units.hpp`, compiled in)
and Python (`gtopt_shared.units`).  Symbols are case-sensitive and listed
explicitly — there are no automatic SI prefixes — so `KWh` (K is kelvin)
and `kwh` are errors, never folded onto `kWh`.  Expressions compose
symbols with `*` or `.`, `/`, `^n` and parentheses: `USD/MWh`, `m3/s`,
`MW.s`, `USD/(m3/s)/h`, `1/year`; `1` and the empty string are
dimensionless.

| Mode | Unknown unit | Case-variant (`KWh`) | Deprecated alias (`$`, `hm³`, `tCO2`) |
|------|--------------|----------------------|---------------------------------------|
| `strict` (default) | error | error | error |
| `lenient` | error | error | warning, normalized (`USD`, `hm3`, `tCO2e`) |

Select it with `model_options.units_mode` (`--set
model_options.units_mode=lenient`).  A stored quantity certifies its unit
with a `(unit, scale)` pair, `physical = stored × scale`; the engine
converts between compatible units and refuses incompatible dimensions.
From Python: `python -m gtopt_shared.units 'USD/kWh' --convert 1 MWh GJ`.
The Python side uses pint with a restricted registry; the C++ engine is
checked against LLNL/units as a test oracle.

### Merging multiple system files

Multiple JSON files can be passed and will be merged into a single system.
This allows separating system definition from simulation parameters:

```bash
gtopt base_system.json additional_generators.json scenario_data.json
```

### Save merged configuration

Export the merged system configuration as a single JSON file:

```bash
gtopt base.json extensions.json --json-file merged_system.json
```

### Override input directory

If the data files are in a different location than specified in the JSON:

```bash
gtopt system.json --set input_directory=/data/case_inputs
```

### Control logging

```bash
# Maximum verbosity (trace level)
gtopt system.json --verbose

# No output at all
gtopt system.json --quiet

# Use spdlog environment variable for fine-grained control
SPDLOG_LEVEL=debug gtopt system.json
```

The log file `<log_directory>/gtopt_N.log` is flushed every 5 seconds,
on every warning or error, and at each phase boundary (LP build done,
solve start / end, write-out start / end), so `tail -f` follows a long
solve and a killed run keeps its log up to the last few seconds.  Change
the interval with `--log-flush-interval SECONDS` (or
`log-flush-interval = SECONDS` in `.gtopt.conf`); `0` turns the flushing
off:

```bash
# Flush every second while watching a long MIP
gtopt big_case.json --log-flush-interval 1
```

Log lines go through an asynchronous queue (65536 lines, one writer
thread), so the solver threads never wait for the disk.  What happens
when a burst fills the queue is `--log-async-policy` (or
`log-async-policy = NAME` in `.gtopt.conf`):

| Policy | Lines below warn | Warnings, errors | Can hang? |
|--------|------------------|------------------|-----------|
| `nonblocking` (default) | dropped and counted | wait at most 5 ms for room, else written to stderr (`gtopt: [warning] ...`) and counted | no |
| `block` | wait for room | wait for room | yes, when the sink stalls |
| `overrun_oldest` | evict the oldest queued line | evict the oldest queued line | no |
| `sync` | no queue: the logging thread writes itself | same | yes, when the sink stalls |

`--no-async-logger` is `sync`, and `--trace-log` forces `sync` (every
trace line must reach the file): both write from the logging thread, so
a stalled disk or a full pipe stalls that thread.  One writer thread
keeps the lines of each thread in order.

Logging can never end or hang a run:

- A failing sink (disk full, I/O error, a deleted or stale NFS file, a
  closed stdout or pipe) is counted; one `gtopt: log error #N: ...`
  notice goes to stderr every 10 s at most, and the run goes on.
  SIGPIPE, SIGTTOU and SIGXFSZ are blocked on the log writer thread.
- A log file that cannot be created (missing or read-only directory, a
  directory with the file's name) leaves the run logging to the console
  (to stderr with `--quiet` / stdout reserved) with one warning; a trace
  log that cannot be created turns tracing off with a warning.
- A log call that throws (a bad format string, `bad_alloc`, ...) is
  dropped and counted, never propagated.
- Every wait for the log is bounded: 5 s at exit, 1 s at a cascade /
  phase boundary, 2 s in the crash handlers, 5 ms for a warning waiting
  for room.  After one flush timed out, flushes stop waiting until the
  sink writes again (a notice says so).  The log writer thread is never
  joined at exit.
- When anything was dropped, redirected or failed, the run ends with a
  warning giving the counts.

On every way out of a run the log file keeps its last lines: the normal
end and an error exit wait (at most 5 s) until the queue is written;
a fatal signal (SIGSEGV, SIGABRT, ...), `std::terminate`, a forced exit
(the third SIGTERM, the second SIGINT) and a SIGTERM under
`--signal-handling os` flush the log through a dedicated thread and
wait for it at most 2 s before the default action (core dump), so a
stuck logger can never hang the crash handler.

### Unit commitment

Enable unit commitment for thermal generators by adding a `commitment_array`
to the system and marking stages as `chronological`:

```bash
# Run with LP relaxation (fastest, no branch-and-bound)
gtopt uc_case.json --set model_options.continuous_phases=all

# Run with full MIP (integer binaries)
gtopt uc_case.json --set model_options.continuous_phases=none

# Minimise emissions instead of cost
gtopt uc_case.json --set model_options.objective_mode=emissions
```

Carbon prices and emission caps are not command-line options: they are
set on an `EmissionZone` (`price`, `cap`, `cap_cost`).  To try them
without editing the case, put the emission elements in a second planning
file; gtopt merges the files given on the command line:

```bash
gtopt uc_case.json carbon_price.json
```

```json
{
  "system": {
    "emission_array": [{"uid": 1, "name": "co2"}],
    "emission_zone_array": [
      {"uid": 1, "name": "system_co2",
       "emissions": [{"emission": "co2", "weight": 1.0}],
       "price": 30.0}
    ],
    "emission_source_array": [
      {"uid": 1, "name": "g1_co2", "generator": "g1",
       "zone": "system_co2", "emission": "co2", "rate": 0.9}
    ]
  }
}
```

Replace `"price": 30.0` with `"cap": 500000.0` for a hard cap per stage,
or add `"cap_cost"` for a soft one.  The former
`model_options.emission_cost` / `emission_cap` options were removed; see
[Emissions](emissions.md) and
[Unit Commitment §6](unit-commitment.md#6-emission-cost-and-cap).

> See [Unit Commitment Guide](unit-commitment.md) for the full formulation,
> JSON schema, and worked examples.

## Signals and graceful stop

The standalone `gtopt` binary has a central signal manager (option
`signal_handling`, default `graceful`): every signal has a known,
predictable effect and nothing ends the run by accident.  The handled
signals are blocked in every thread from the first line of `main()` and
taken by one dispatcher thread, so no gtopt code runs inside an
asynchronous signal handler.

| Signal | Effect | Exit code |
|--------|--------|-----------|
| SIGTERM (`kill <pid>`), 1st | Graceful **save and stop** (PLP `userstop`): SDDP stops at the next safe point, runs the simulation pass (none when no iteration completed; scenes that need a forward backtrack are cancelled; `stop_simulation_mode`), saves the cuts (loadable by `--hot-start`), writes outputs and `solver_status.json` = `"stopped"`; during the SDDP setup (before the first iteration) the run ends at once with nothing solved (see below); a cascade stops after the running level; a monolithic LP / MIP is interrupted through the solver and its incumbent written | `4` (`5` when there was nothing to write) |
| SIGTERM, 2nd | **Fast stop**: also skip the optional outputs (SDDP simulation pass, solution files); cuts and status still saved | `5` |
| SIGTERM, 3rd | Exit immediately | `6` |
| SIGINT (Ctrl-C), 1st | Same as the first SIGTERM | `4` / `5` |
| SIGINT, 2nd (or after any SIGTERM) | Exit immediately | `6` |
| SIGHUP (terminal closed) | Same as SIGTERM; under `nohup` it stays ignored | `4` / `5` |
| SIGUSR1 | **Checkpoint**: save the cuts (and the status file) at the end of the current SDDP iteration, keep running (the monolithic method has no safe point and logs that it ignores the request) | — |
| SIGUSR2 | Log one status line (iteration, LB, UB, gap, elapsed, suspended time) | — |
| SIGTSTP (Ctrl-Z) / SIGCONT (`fg`) | Suspend the whole process (default stop) / resume; the log says `resumed after N s suspended` | — |
| SIGPIPE | Ignored: a closed stdout (`gtopt --help \| head`) is a write error, not a kill | `7` if stdout failed and the run had otherwise succeeded |
| SIGALRM | Logged and ignored | — |
| SIGXFSZ | Blocked: the write past `ulimit -f` fails (EFBIG) and is reported as an I/O error; the signal itself is not logged (it is sent to the writing thread) | — |
| SIGQUIT (Ctrl-\\), SIGSEGV, SIGABRT, SIGBUS, SIGFPE, SIGILL | **Default action, core dump kept** (one line on stderr names the crash signal first); run with `ulimit -c unlimited` | `128+N` |
| SIGKILL, SIGSTOP | Cannot be handled: SIGKILL loses the current run (the cuts of the iterations already saved stay on disk) | `137` |

**A stop during the SDDP setup.**  Before the first iteration SDDP adds
the future-cost (α) columns and collects the state links of every
(scene, phase) cell — under `--memory-saving compress` that restores
each cell from its compressed snapshot, minutes on a large case.  A stop
request (signal, sentinel or API stop file) seen there ends the run
right away: the setup skips its remaining cells, nothing is solved, no
simulation pass or solution file is run and the exit code is `5`
(`solver_status` / manifest `stopped`).  There are no cuts yet; the
hot-start cuts of `--hot-start` stay where they were.  The same holds
for a stop that arrives after the setup but before the first iteration.
`--set sddp_options.setup_honours_stop=false` restores the previous
behaviour (the whole setup, then the simulation pass and the output).
A stop after a training iteration is unchanged.

Every stop line is logged, e.g. `SIGTERM received: saving cuts and
outputs, then stopping (send again to stop faster, a third time to exit
immediately)`.

**Why SIGTERM is the "save and stop" signal.** It is what `kill` sends by
default, and it is the signal every supervisor sends before it escalates
to SIGKILL: systemd (`KillSignal=SIGTERM`, then SIGKILL after
`TimeoutStopSec`), Kubernetes (SIGTERM, then SIGKILL after
`terminationGracePeriodSeconds`), Docker (`docker stop`) and Slurm (at
the time limit: SIGTERM, then SIGKILL after `KillWait`; with
`#SBATCH --signal=TERM@600` the job gets SIGTERM ten minutes before the
limit).  Give those grace periods enough time for the cut and output
write of your case.  SIGUSR1 is deliberately *not* the stop signal: it is
the checkpoint, safe to send at any time.

**Ctrl-Z.** The process stops as a whole and resumes with `fg` / `bg` /
SIGCONT.  A SIGTSTP sent to a gtopt without job control (its own
session: `setsid`, a daemon, a wrapper) would be discarded by the
kernel; gtopt then stops itself with SIGSTOP instead, so `kill -TSTP`
always suspends it and `kill -CONT` resumes it.  The time-limit budgets gtopt measures itself (the share of
`solver_options.time_limit` left for MIP-start stages and algorithm
fallbacks) do not count the suspension unless
`time_limits_count_suspended: true`.  A solver's own internal clock
(e.g. CPLEX `TiLim`) keeps running while suspended: a long suspension
during one MIP solve consumes that solve's time limit.  The work-pool
stall detector restarts its count after a resume, so no false "no
progress" warning fires.

**Solver interrupt.** On a stop request during a monolithic solve, the
CPLEX (`CPXsetterminate`), HiGHS (interrupt callbacks), Gurobi
(`GRBterminate` from a callback) and CLP / CBC (event handlers) plugins
return at once with their incumbent; MindOpt (`MDOterminate`) and SCIP
(`SCIPinterruptSolve`, after the current node) are stopped from the
signal thread (plugin export `gtopt_solver_interrupt_notify`);
cuOpt has no interrupt in its C API and finishes the
running solve first.  Known gap: HiGHS 1.16 solves the LP relaxations of
a MIP (root cuts, heuristics, nodes) on an inner HiGHS object that never
sees the interrupt callback, so a MIP stuck in one of them (dual simplex
cycling) ignores the stop until that LP ends.  When a stop has not taken
effect 60 s after it raised the interrupt, gtopt logs a warning saying
so; a third SIGTERM (second Ctrl-C) still exits at once (code `6`, no
solution written).  SDDP never interrupts an LP: it stops between
solves.  After a graceful stop the interrupt is lowered as soon as every
interrupted MIP has returned, so the MIP polish / dual-recovery LP of
the incumbent still runs and exit `4` comes with prices; a fast stop
(second SIGTERM) keeps it raised.

**Robustness.**  The stop lines are logged by a separate thread, so a
stalled log sink (a paused `| less`, a stuck network file system) never
keeps the dispatcher from taking the next signal: the forced exit writes
one line to stderr and exits at once.  A third-party thread that
unblocks the signals (an MPI progress thread, a vendor helper) forwards
them to the dispatcher instead of dying with the default action.  Once
the run is over, during the teardown, SIGTERM / SIGINT / SIGHUP get their
default action back (a teardown of a large run can take minutes) and
SIGUSR1 / SIGUSR2 are ignored.  Library embedders that call
`SignalManager::start` must call `SignalManager::shutdown()` before
returning from `main`.

**Old behaviour.** `--signal-handling os` (or
`GTOPT_SIGNAL_HANDLING=os`) starts no manager at all: SIGTERM / SIGINT
kill the process at once and the cuts of the current run are lost.  The
same value in the planning JSON or `--set signal_handling=os` (read after
the threads exist) makes the dispatcher re-raise each signal with its
default action.

**Child processes.** Tools gtopt spawns (LP compressors, `timeout`
wrappers) and fork()ed children (the solver-plugin probe) get the default
signal mask and dispositions back, so they stay killable.

### Stopping a run gracefully (stop file)

The file-based twin of the first SIGTERM: gtopt stops at its next safe
point when `<output_directory>/sddp_stop_request.json` (the API stop
file) or `sddp_options.sentinel_file` exists.  SDDP and cascade finish
the current iteration and save the cuts; the monolithic method
interrupts the running LP / MIP and writes its incumbent;
`solver_status.json` ends as `"stopped"`.  The content of the file is
never read.  Three ways, in order of preference:

```bash
run_gtopt --stop <output_dir>          # write the file, wait for the end
run_gtopt --stop <pid>                 # same, PID from `run_gtopt --list`
run_gtopt --stop <output_dir> --stop-wait 0   # write it and return
(umask 077; touch <output_dir>/sddp_stop_request.json)   # by hand
kill -TERM <pid>                       # ONCE: a second one is a fast stop
```

In the `run_gtopt` dashboard, `s` writes the same file.  `run_gtopt
--stop` waits until `solver_status.json` reports a terminal status
(`stopped`, `done`, `converged`, `max_iterations`, `stalled`, `error`), then
removes the request so it cannot stop the next run in that directory;
exit `0` when the run ended, `3` when `--stop-wait SECONDS` ran out.
Agents and scripts should use it instead of `kill`.

**Who may stop a run** (`sddp_options.api_stop_auth`).  On a shared host
(a home on NFS, several users or agents) the stop files are an interface
other principals can reach, so by default (`owner`) a stop or sentinel
file is trusted only when it is a **regular file, not a symlink, owned by
the user running gtopt, not writable by others, and writable by its group
only when that group is the user's primary group**.  Anything else is
ignored, with one warning in the log naming the reason.  So `touch` under
a umask of `002` (the Ubuntu default for user private groups: a `0664`
file in the user's own group) works; a group-writable file of a shared
group (`chgrp team`) or a world-writable one does not.  gtopt does not
enumerate group members (not cheap or reliable under NSS/LDAP): it
trusts the primary group as the user's own, so on hosts where the primary
group is shared (e.g. `users`) prefer `run_gtopt --stop`, which writes
`0600`.  `api_stop_auth = any`
restores the legacy existence test (symlinks followed, any owner, any
mode).  With a path sandbox, a `sentinel_file` outside the sandbox is
ignored with a warning.

**Status file mode** (`sddp_options.api_status_mode`).
`solver_status.json` (and its per-level cascade copies) is written with
mode `0600` (`owner`, default), `0640` (`group`) or `0666 & ~umask`
(`umask`, legacy; `0640` under a path sandbox), always through a unique
temporary and a rename, so a symlink planted at the name is replaced,
never followed.  In confidential market mode the objective-valued
members (bounds, gaps, per-scene bounds) are dropped from the document.

### Allocator tuning

The standalone binary links jemalloc with `background_thread:true`
built in.  `$MALLOC_CONF` adds to or overrides that, as in any jemalloc
program.

**Transparent huge pages (opt-in).**  `--malloc-thp` (or
`GTOPT_MALLOC_THP=1`) is the same as starting gtopt with
`MALLOC_CONF=thp:always,metadata_thp:always`: jemalloc asks the kernel
for 2 MiB pages for its memory (`madvise(MADV_HUGEPAGE)`), so a large
SDDP run takes far fewer page faults.  jemalloc reads its options before
`main`, so gtopt sets the variable and executes itself once more (same
pid, same arguments; `GTOPT_MALLOC_THP_APPLIED=1` marks the second
process).  A `thp:` entry already in `$MALLOC_CONF` wins over the switch.

Measured on plp_2y (SDDP, one iteration, CPLEX, a loaded host,
2026-12-07): minor page faults 3.7-5.3 M without the switch, 1.5 M with
it; peak RSS 2.19 GiB -> 2.31 GiB.  Kernel time was 14-36 s without it
and 14 s with it, i.e. within the run-to-run spread on that host, and
wall time was not comparable; an earlier run on a 20-core WSL2 host
(2026-12-04) showed page faults 28.4 M -> 5.1 M and kernel time
161-235 s -> 134 s.  The switch does not change results: two runs with
`sddp_options.basis_cross_mode = off` are identical bit for bit
(`solution.csv` and every Parquet file).  Do not compare runs that use
`basis_cross_mode = full_cross` for this: those differ from run to run
on their own (same printed bounds, per-cell objectives up to 2e-5
relative, about 150 of 357 output files), with or without the switch.

It is off by default because the resident set grows and the gain
depends on the host: it needs
`/sys/kernel/mm/transparent_hugepage/enabled` at `madvise` or `always`
(gtopt warns when it is `never`), and memory-constrained hosts should
keep it off.  `--malloc-thp=off` overrides `GTOPT_MALLOC_THP=1`.

Not offered as a switch: turning jemalloc's purge off
(`MALLOC_CONF=dirty_decay_ms:-1,muzzy_decay_ms:-1`) removes most of the
remaining page faults but doubles the resident set or worse; use it
only on hosts with memory to spare.

**Wrappers.** `run_gtopt` keeps gtopt in a session of its own, so no
terminal signal reaches gtopt twice: every stop request it gets (Ctrl-C,
SIGTERM, SIGHUP, the dashboard `q` key) becomes exactly one SIGTERM to
gtopt, which then counts them as above; only after the third does
run_gtopt arm a SIGKILL (10 s later, or at once on a fourth request).
SIGUSR1 / SIGUSR2 sent to run_gtopt are forwarded.  Ctrl-Z releases the
dashboard, stops gtopt (SIGSTOP to its group) and run_gtopt itself;
`fg` resumes both and redraws.  Run run_gtopt under systemd with
`KillMode=mixed`, otherwise both processes get the SIGTERM and gtopt
counts two requests.  The web GUI "Stop" sends one SIGTERM per click
(graceful, fast, immediate); only "Force Stop" kills.  run_gtopt reports
exit 4 as "Stopped on request — outputs complete".

## Troubleshooting Solver Issues

This section covers common solver problems, their causes, and diagnostic
steps.

### Exit codes

gtopt uses one exit-code table (`gtopt::ExitCode`,
`include/gtopt/exit_code.hpp`):

| Exit code | Meaning |
|-----------|---------|
| `0` | Optimal solution found, or an informational command succeeded |
| `1` | Non-optimal solution (infeasible or abandoned, but no critical error), or a failed informational command (`--check-solvers`, `--json-schema NAME`, `--list-dialects NAME`) |
| `2` | Usage or input error (unknown flag, bad flag value, missing file, invalid JSON, bad options, no planning file), a bad `--set` (unknown key, with the nearest known keys, or invalid value), an unknown enum name of an option (`output_format: "bogus"`; the valid names are listed), an option value out of its range (`scale_objective <= 0`, a negative cost, iteration or thread count; see [Option value ranges](#option-value-ranges)), or an output directory that fails the pre-flight (not writable, a file in its place), before any solve |
| `3` | Internal error (unexpected exception, solver crash) |
| `4` | Stopped on request (SIGTERM / SIGINT / SIGHUP): cuts, outputs and status written |
| `5` | Stopped on request with outputs incomplete: fast stop (second SIGTERM), no incumbent to write, or stopped before the solve; cuts and status saved when the method had any |
| `6` | Forced exit: third SIGTERM or second Ctrl-C; nothing more saved |
| `7` | Output failure: a result file (an output stream, `solution.csv`, `planning.json`, `gtopt_state.json`, the final SDDP cut file, a cascade level output) could not be written on a run that would otherwise exit `0` or `4` (each failure is logged at error level and listed in the run manifest), or stdout closed early (`gtopt --json-schema \| head`); any other code (1-6) is kept |
| `128+N` | Killed by signal N it does not handle (SIGKILL = 137), or by a handled one under `signal_handling: os` |

Usage errors exited with `1` before 2026-12: scripts that tested for `1`
after a mistyped flag must test for `2`.  Since 1.4.0 the same holds for
a bad `--set` (exited `1`) and an unknown enum name of an option
(exited `3`).  Code `8` is reserved for a
solver failure distinct from a non-optimal result.

#### Option value ranges

Before any heavy work gtopt checks every numeric option value a user
gives (planning JSON, `--config` file, `--set`, CLI flags; global groups
and every `cascade_options.level_array.N` override) against the range the
defaults schema declares for it (`include/gtopt/*_defaults.hpp`, the same
ranges `share/gtopt/gtopt-defaults.conf` is checked against).  A value out
of range stops the run with exit code `2` and names the option, the
value, the allowed range and the input that set it:

```text
Invalid option value: model_options.scale_objective = -1 is out of range (allowed: > 0; set by --set)
```

Main ranges: `model_options.scale_objective > 0`,
`model_options.demand_fail_cost` and every other cost option (`$` unit)
in `[0, 1e12]`, the other `model_options` thresholds and segment counts
`>= 0`, `sddp_options.alpha_min` in `[-1e15, 1e15]` (a bound at the
solver's infinity made the phase LP infeasible), `sddp_options.max_iterations`,
`min_iterations` and the other SDDP counts and tolerances `>= 0`
(`-1` = auto where documented), `cvar_alpha` in `[0, 1)`.  Solver options
(`solver_options`, `monolithic_options.solver_options`,
`sddp_options.{forward,backward}_solver_options` and the cascade level
ones): `threads >= 0` (`0` = the backend's automatic choice),
`max_fallbacks >= 0`, `optimal_eps`, `feasible_eps`, `barrier_eps > 0`,
`mip_gap`, `mip_gap_abs`, `time_limit >= 0` (`0` = no limit),
`mip_heuristic_effort` in `[0, 1]`.  A `threads` value above the
machine's logical CPU count is clamped to it with a warning.

Check `solution.csv` (or `solution.parquet`) for the solver `status` field:
`0` = optimal, `1` = infeasible, `2` = unbounded, `5` = MIP limit
reached with a polished incumbent (exit code 1).

### Write failures and the output directory

Every file gtopt writes goes through one layer (`gtopt::fio`,
`include/gtopt/file_io.hpp`), with these guarantees:

- **No truncated file under a final name.**  Each output is written to
  a temporary in its own directory (`.<name>.tmp` for result files, a
  hidden `.<name>.<pid>.XXXXXX.tmp` for the others) and renamed only once
  it is complete and closed without error.  After a failure the previous
  version of the file stays, or there is none.  The rename never
  crosses a file system (EXDEV), because the temporary sits beside the
  target.
- **Errors name the file and the system error** (`cannot write
  out/solution.csv: No space left on device (ENOSPC)`).  A failed file
  never stops the other, independent outputs: each one is logged at
  error level, listed in the run manifest, and the run exits with code
  `7`.  The output certificate lists only files that exist, so it
  never certifies a file that failed.
- **A throw from the writer is a failed stream, not a hang.**  The
  Parquet/CSV result streams open, write and close through Arrow, whose
  API reports failures as `arrow::Status` — but an exception escaping
  the encoding path or the stream close (an allocation failure, a
  filesystem error from the staging open) is handled exactly like a
  failing Status: the stream is marked failed for the rest of the run
  (never reopened, so an earlier phase's data is not truncated), the
  failure is recorded and logged like any other write failure, and the
  sink bookkeeping finishes normally — `finish()` / `discard()` and the
  exit code behave as for a Status failure (exit `7` when nothing else
  failed).  Before 1.4.0 such a throw escaped with the sink state
  corrupted and the run hung at shutdown.
- **Pre-flight** (`output_preflight`, default on, O(1)).  Before the LP
  is built, the output directory is created and a probe file is written,
  fsync'ed and removed.  An unwritable directory, or a file where the
  directory should be, stops the run with exit code `2` before any
  solve.  When the file system has less than `output_min_free_mb`
  (default 1024 MiB) free, a WARNING is logged and the run goes on.
- **Directory removed mid-run.**  Each output re-creates its parent
  directory, so a removed output directory comes back at the write-out.
  The log file keeps writing to its open descriptor.
- **Disk full / quota / NFS.**  ENOSPC, EDQUOT, EFBIG (a write past
  `ulimit -f`; SIGXFSZ is blocked, so the write fails instead of killing
  gtopt) and errors reported only by `close()` / `fsync()` are all
  checked.  The affected file fails as described above.
- **SDDP cuts.**  Every cut save is atomic.  A failed per-iteration
  save is logged, keeps the previous file and never stops the solve.
  A failed final save exits `7`.
- **Durability** (`output_fsync`).  `critical` (default): `solution.csv`,
  `gtopt_state.json`, `planning.json`, the manifest / certificate and
  the final cut file are fsync'ed, and so is their directory (best
  effort: NFS may refuse a directory fsync).  `all`: the bulk result
  streams too.  `none`: no fsync.  This setting does not affect the
  no-truncation guarantee, only what survives a power cut right after
  the write.
- **No temporaries left behind.**  Every temporary is removed on any
  exit, forced exits included, and a result file cut short by an
  interrupted write-out is removed too (`keep_partial_outputs: true`
  keeps it under its hidden staging name).  A run killed with SIGKILL
  leaves its temporaries; the next run on the same output directory
  removes them at start and logs a WARNING.  Details:
  [security.md](security.md#no-file-traces-temporaries-and-partial-outputs).
- **Temporary directory.**  gtopt's own temporaries use `$TMPDIR`.  When
  it is missing or not writable, they use the output directory, with a
  WARNING.

### Infeasible model (status=1)

An infeasible model means no feasible solution exists given the constraints.

**Common causes:**

- **Demand exceeds generation capacity**: total demand in a block exceeds the
  sum of all available generation plus imports.  Check that generator
  `capacity` and `pmax` values are sufficient.
- **Missing bus connection**: a demand bus has no generator or line connecting
  it to the rest of the network.  Verify that every demand bus has at least
  one generator or transmission line.
- **Over-constrained reserves**: spinning reserve requirements that exceed
  available headroom.  Try reducing the reserve requirement or increasing
  `reserve_fail_cost` to allow some unserved reserve.
- **Tight physical bounds on state variables**: reservoir volume or battery
  SoC bounds that are inconsistent across phases (e.g., initial volume
  outside the `[emin, emax]` range).

**Diagnostic steps:**

1. Check `output/Demand/fail_sol.csv` -- if all values are zero but the model
   is infeasible, the issue is likely in network constraints rather than
   generation adequacy.
2. Set `demand_fail_cost` to a high value (e.g., 10000) to allow load
   shedding.  If the model becomes feasible, the infeasibility was caused by
   insufficient generation.
3. Enable LP debug files to inspect the LP formulation:
   ```json
   { "options": { "lp_debug": true, "log_directory": "logs" } }
   ```
4. Try `use_single_bus: true` to eliminate network constraints.  If the model
   becomes feasible, the issue is in the transmission network (missing lines,
   insufficient capacity).
5. For SDDP, check the `logs/` directory for `error_scene_*_phase_*.lp`
   files which indicate which scene/phase is infeasible.

### Unbounded model (status=2)

An unbounded model is rare and typically indicates missing variable bounds.

**Common causes:**

- A generator with negative `gcost` and no `pmax` upper bound.
- A non-positive `scale_theta` (ignored, treated as 1, with a warning).
- Incorrect `scale_objective` value (e.g., 0 or negative).

**Diagnostic steps:**

1. Enable `lp_debug: true` and inspect the LP file for variables with
   infinite bounds and negative objective coefficients.
2. Verify that all generators have a finite `capacity` or `pmax`.
3. Check that `scale_objective` and `scale_theta` are positive numbers.

### Slow convergence (SDDP)

When the SDDP gap does not close within the expected number of iterations:

**Suggestions:**

- **Increase `max_iterations`**: the default of 100 may be insufficient for
  large problems.  Try 200--500.
- **Enable the stationary-gap criterion**: some problems converge to a
  non-zero gap plateau.  Set `stationary_tol` to a small positive value
  (e.g. `0.01` = 1% gap-change threshold) with `stationary_window` (default
  10) to declare convergence when the gap stops improving.  The solver will
  log `[CONVERGED]` with `stationary gap convergence` when this criterion
  triggers.
- **Adjust `elastic_penalty`**: if the elastic filter activates frequently,
  try increasing the penalty (e.g., `1e8`) to discourage elastic slack.
- **Try `cut_sharing_mode: "expected"`**: sharing cuts across scenes can
  accelerate convergence for stochastic problems.
- **Check variable scaling**: poorly scaled variables (e.g., reservoir volumes
  in m3 vs dam3) can cause numerical issues.  Use `variable_scales` to
  normalize large-valued state variables.
- **Try `elastic_mode: "multi_cut"`**: when `single_cut` mode produces
  weak cuts, the `multi_cut` mode adds per-slack bound cuts that can
  tighten the approximation faster.
- **Lower `convergence_tol`**: if the gap oscillates near the tolerance,
  try a slightly larger tolerance (e.g., `1e-3` instead of `1e-4`).
- **Check boundary cuts**: for problems where the planning horizon is too
  short, loading `future_cost_array[].cuts_file` can provide a better terminal
  approximation and speed convergence.
- **Monitor progress**: use the SDDP monitoring API (`api_enabled: true`)
  and the `gtopt_monitor` script to visualize the convergence trajectory.
  Check the `gap_change` column in `solution.csv` to assess whether the
  gap has plateaued.

### Out of memory

When the LP is too large to fit in memory:

**Suggestions:**

- **Reduce the number of blocks/stages**: aggregate time periods or use
  representative days instead of hourly resolution.
- **Use SDDP decomposition**: set `method: "sddp"` to decompose the
  problem into smaller per-phase LPs instead of one large monolithic LP.
- **Use the cascade solver**: set `method: "cascade"` for multi-level
  SDDP that starts with a simplified model and progressively refines.
  See [Cascade Method](methods/cascade.md).
- **Reduce the number of scenes**: fewer scenarios in each scene means
  smaller per-scene LPs.
- **Reduce reserve zones**: spinning reserve constraints add rows per bus
  per block; consolidating reserve zones reduces LP size.
- **SDDP setup memory**: under `--memory-saving compress` (default) the
  α / state-link setup restores each (scene, phase) cell from its
  compressed snapshot one at a time per scene task and releases it right
  after (`sddp_options.release_after_alpha`, default `true`).  The scale
  metadata of the cells is shared between the scenes of a phase
  (`sddp_options.share_cell_scales`, default `true`), so neither the
  setup nor the passes grow by one copy of `9 × (columns + rows)` bytes
  per visited cell (a released cell still keeps its solution,
  `8 × (2 × columns + rows)` bytes, and its forward basis); and
  a compress cell holds no solver backend (no idle CPLEX environment)
  until its first visit.  The log line `SDDP: adding alpha variables and
  collecting state links` marks this step.
- **Don't ask for LP dumps in production**: naming metadata is only generated
  when `--lp-file` or `--lp-debug` is set.  Leaving both off keeps the four
  `col_with_names` / `row_with_names` / `col_with_name_map` /
  `row_with_name_map` fields at `false` and avoids name storage/lookup maps.

### File not found errors

**Common causes and solutions:**

- **Relative path resolution**: `input_directory` is resolved relative to the
  directory containing the JSON file, not the current working directory.
  If the JSON file is at `cases/c0/system.json` and `input_directory` is
  `"system_c0"`, the data files are expected at `cases/c0/system_c0/`.
- **Missing component subdirectory**: data files must be in a subdirectory
  named after the component type (e.g., `Demand/lmax.parquet`,
  `Generator/pmax.parquet`).
- **Format mismatch**: if `input_format: "parquet"` but only CSV files exist
  (or vice versa), the solver will fail to find the data.  GTOpt tries the
  preferred format first, then falls back to the other format.
- **Case sensitivity**: file names and component type subdirectories are
  case-sensitive on Linux (e.g., `Demand/` not `demand/`).
- **CLI override**: use `--set input_directory=<path>` to override the
  directory specified in the JSON file.

### LP debug files

Enable LP debug output to inspect the mathematical formulation:

```json
{
  "options": {
    "lp_debug": true,
    "log_directory": "logs",
    "lp_compression": "none"
  }
}
```

**File locations:**

- **Monolithic solver**: `logs/gtopt_lp_<scene>_<phase>.lp`
- **SDDP solver**: `logs/gtopt_iter_<iter>_<scene>_<phase>.lp`

Unless `lp_compression` is `"none"`, files are compressed (default:
`zstd`, `<file>.lp.zst`; `gzip` gives `<file>.lp.gz`).  Decompress with
`zstd -d <file>.lp.zst`.

**Inspecting LP files:**

The `.lp` format is a standard text format readable by most LP solvers.
You can:

- Open the file in a text editor to inspect variable names, constraints,
  and objective coefficients.
- Load it into an external solver (e.g., GLPK, Gurobi, CPLEX) for
  independent verification.
- Use `grep` to search for specific variable or constraint names.  Column
  and row names are populated automatically when `--lp-file` or `--lp-debug`
  is in effect.

**Additional debug options:**

- `--lp-only` (alias `-c`) builds all LP matrices without solving, useful
  for inspecting the formulation without waiting for the solve.
- `lp_matrix_options.lp_coeff_ratio_threshold` (default: `1e7`) controls
  when per-scene/phase coefficient ratio diagnostics are printed.  Lower
  the threshold to detect numerical conditioning issues.

---

### Known solver issues

#### MindOpt 2.3.0: objective counted the offset twice (fixed)

Status: **fixed**. Affected gtopt builds from the native objective
offset (`e75db122`) up to this fix, with MindOpt 2.3.0.

Before the fix, the MindOpt backend (`--solver mindopt` /
`GTOPT_SOLVER=mindopt`) reported an objective that was too large by the
LP objective constant: `obj_value` in `solution.csv`, the log's `Obj`
lines and every SDDP bound derived from them. The primal dispatch was
correct. For example, `s1b` reported 256000 instead of 6000, and
`ieee_9b` reported 12709996 instead of 794196. The constant is
`demand_fail_cost × Σ demand × duration` from the `fail = lmax − load`
substitution.

Cause: on MindOpt 2.3.0, `MDO_DBL_ATTR_PRIMAL_OBJ_VAL` already includes
`MDO_DBL_ATTR_OBJ_CON`, and `MindOptSolverBackend::obj_value()` added
the stored offset to it a second time. Earlier probes missed this
because they set `OBJ_CON` only after a first solve. A change to
`OBJ_CON` on its own does not invalidate the solution, so the next
`MDOoptimize` does nothing and `PrimalObjVal` keeps the old constant.
The backend now computes the objective as `c·x* + offset` from
MindOpt's primal point and the stored offset. `OBJ_CON` is still set,
but only so that MindOpt's MIP relative gap is measured against the
true objective. Cross-backend regression tests are in
`test/source/test_solver_obj_offset_per_solver.cpp`.

## Batch Execution

### Shell script

```bash
#!/bin/bash
# Run all JSON cases in a directory
for f in cases/*/system_*.json; do
  echo "=== Running $f ==="
  dir=$(dirname "$f")
  name=$(basename "$dir")
  gtopt "$f" --set output_directory="results/$name"
done
```

### Python

```python
import subprocess
from pathlib import Path

def run_case(system_file, output_dir=None):
    """Run a single gtopt case and return the exit code."""
    cmd = ["gtopt", str(system_file)]
    if output_dir:
        cmd += ["--set", f"output_directory={output_dir}"]
    result = subprocess.run(cmd, capture_output=True, text=True)
    if result.returncode != 0:
        print(f"FAILED: {system_file}")
        print(result.stderr)
    return result.returncode

def run_all_cases(cases_dir):
    """Run all cases under a directory."""
    for system_file in Path(cases_dir).glob("*/system_*.json"):
        case_name = system_file.parent.name
        run_case(system_file, output_dir=f"results/{case_name}")

if __name__ == "__main__":
    run_all_cases("cases/")
```

---

## See also

- **[Unit Commitment Guide](unit-commitment.md)** — Three-bin UC
  formulation, emission framework, and worked examples
- **[Mathematical Formulation](formulation/mathematical-formulation.md)**
  — Full LP/MIP optimization formulation with academic references
- **[Planning Options Reference](planning-options.md)** — Full option
  hierarchy, merge semantics, and solver configuration
- **[Planning Guide](planning-guide.md)** — Step-by-step planning guide
  with worked examples
- **[Input Data Reference](input-data.md)** — Input data structure and file format
  reference (complete options reference)
- **[SDDP Method](methods/sddp.md)** — SDDP decomposition algorithm,
  configuration, and convergence details
- **[Cascade Method](methods/cascade.md)** — Multi-level hybrid SDDP
  method with cut inheritance and progressive refinement
- **[Monolithic Method](methods/monolithic.md)** — Default monolithic
  method, boundary cuts, and sequential mode
- **[Scripts Guide](scripts-guide.md)** — Python conversion utilities
