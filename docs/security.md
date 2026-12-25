# Security and hardening

This page describes the hardening features of the `gtopt` binary and
its Python tools.  gtopt and its tools are **closed by default**: they
do not pick up code from outside their own install (or checkout) unless
someone opens them by hand, on purpose, with a flag or variable that
prints a warning ([Closed by default](#closed-by-default)).  Beyond that,
gtopt trusts its input: it is a tool a modeller runs on their own cases.
The opt-in features below are for operators who run cases supplied by
other people (a shared service, a web front end, a batch queue) and want
one case to stay away from the files of another.

- [Closed by default](#closed-by-default)
- [Path sandbox (`--sandbox-root`)](#path-sandbox---sandbox-root)
- [Solver plugin trust (`--plugin-trust`, `--plugin-allowlist`)](#solver-plugin-trust---plugin-trust---plugin-allowlist)
- [Solver parameter files](#solver-parameter-files)
- [Input and output caps (2026-12 audit)](#input-and-output-caps-2026-12-audit)
- [Fuzzing and sanitizers](#fuzzing-and-sanitizers)
- [Supply chain](#supply-chain), [Release signing](#release-signing)
- [Signed run policies (`--policy`)](#signed-run-policies---policy)

## Closed by default

Since 1.4.0, scripts, installed
launchers, tests and the gtopt binary do **not** pick up external
elements by default: foreign Python packages, the user or system
site-packages, `PYTHONPATH`, plugins outside the install, a `gtopt`
found on `PATH`.  Opening is possible only by hand and on purpose, and
every opening prints a warning.  (Trigger: a stale `gtopt_scripts 1.1.0`
installed with `pip --user` shadowed the checkout's `gtopt_shared` and
broke the `e2e_*_sddp_validate` tests.)

| Site | What it resolves | Before | Default now | Open it with (warns) |
|------|------------------|--------|-------------|----------------------|
| `install.sh --python` / `--ai` launchers in `$GTOPT_HOME/bin` (`~/.local/bin` with `--legacy-layout`) | the Python of the tools | symlink to the venv console script; `PYTHONPATH`, `PYTHONHOME`, user site, cwd honoured | `exec <venv>/bin/python3 -I <script>` (also the `--ai` GUI launcher) | `GTOPT_ALLOW_EXTERNAL_PYTHON=1` (one run); `install.sh --open-launchers` (old launchers, warning at every run) |
| `gtopt_shared.gtopt_binary` (run_gtopt, gtopt_check_solvers, gtopt_sced, gtopt_opsim, gtopt_emission_dual, ...) | `gtopt`, `plp2gtopt`, `plexos2gtopt` | `GTOPT_BIN` > `PATH` > build dirs > CI cache | `GTOPT_BIN` > `<venv>/gtopt-bindir` (written by `install.sh`) > the checkout's build tree > the scripts dir of the install the packages belong to | `GTOPT_ALLOW_PATH_TOOLS=1` |
| run_gtopt pre-checks / error-LP report | `gtopt_check_json`, `gtopt_check_lp` | `shutil.which` | same install (`find_gtopt_tool`) | `GTOPT_ALLOW_PATH_TOOLS=1` |
| gtopt_check_json, gtopt_check_cases, gtopt2opendss, gtopt_check_fingerprint `--lp-only`, plexos2gtopt auto-lift and cut validation, plp2gtopt cut validation, gtopt_mcp, gtopt_reduce_network, the GUI | `gtopt` | `GTOPT_BIN` or `PATH` (the GUI also `/usr/local/bin`, `/usr/bin`, `~/.local/bin`; gtopt_reduce_network also imported the checkout's `tools/` through `sys.path`) | the shared resolver above (the GUI: `GTOPT_BIN`, its own install prefix, its venv) | `GTOPT_ALLOW_PATH_TOOLS=1`, or an explicit `--gtopt` / `GTOPT_BIN` |
| gtopt_unit_study, opendss2gtopt `atd_study` / `vad_stochastic` | `gtopt` | `--gtopt` default `"gtopt"`, a `PATH` lookup at exec | the shared resolver | `--gtopt PATH` |
| `gtopt_operators` | operator packages (code) from `gtopt.operators` entry points | every entry point in the environment | built-in operators only; entry points ignored with a warning | `GTOPT_ALLOW_EXTERNAL_OPERATORS=1` |
| gtopt: solver, NLP and sparse-LU plugin search | `libgtopt_*.so` | `$GTOPT_PLUGIN_DIR`, exe-relative dirs, `/usr/local/lib/gtopt/plugins` | own tree only: `<prefix>/lib/gtopt/plugins` for an install; the build-tree dirs in a build tree; `$GTOPT_PLUGIN_DIR` only inside it | `--allow-external-plugins` / `GTOPT_ALLOW_EXTERNAL_PLUGINS=1` |
| gtopt: `LD_PRELOAD`, `LD_AUDIT`, `LD_LIBRARY_PATH` | shared libraries | silent (per-plugin shadowing check only) | installed gtopt: warning on stderr; build tree: debug log | stricter: `--strict-loader` / `GTOPT_STRICT_LOADER=1` (exit 2) |
| pytest (`scripts/conftest.py`, `tools/conftest.py`) | gtopt packages in tests and their subprocesses | `sys.path` order | every gtopt package must resolve in the checkout and no gtopt distribution may be installed outside it (an editable install of the same checkout is fine); `PYTHONPATH` exported to subprocesses; interpreter printed in the header | `GTOPT_TEST_ALLOW_EXTERNAL=1` |
| CTest registrations | `PYTHONPATH` of the Python tools tests run | set per registration (only `add_sddp_case`) | every test: `PYTHONPATH=path_list_prepend:<checkout>/scripts` (`cmake_local/TestHermeticPython.cmake`) | `-DGTOPT_TEST_HERMETIC_PYTHON=OFF` |
| `install.sh --check`, `tools/setup_sandbox.sh --check` | — | — | report stray gtopt distributions in the user / system site-packages and open launchers; exit 1 | — |

**Own tree of the binary.**  An installed gtopt (install marker
`<prefix>/share/gtopt/gtopt-installed`) owns its prefix.  A gtopt inside
the build directory it was built in owns that build directory: the build
tree is its own "install", so developer runs and ctest keep loading the
plugins built next to the binary, and a `$GTOPT_PLUGIN_DIR` inside the
build tree (the canary test) still counts.  `LD_LIBRARY_PATH` in a build
tree is only logged at debug level: the TSan stage needs it for the
instrumented snappy (`tools/build_tsan_snappy.sh`), and developers point
it at solver builds on purpose.  Any other copy of the binary owns the
parent of its directory.

**`GTOPT_HOME` is not a search path.**  `install.sh`'s env scripts
export `GTOPT_HOME` (the install dir, `~/opt/gtopt` by default).  Neither
the gtopt binary (plugins: its own tree, above) nor the Python tools
(`<venv>/gtopt-bindir`) read it, so pointing it elsewhere opens nothing;
only `install.sh` uses it, as the default `--prefix`
([install-layout.md](install-layout.md)).

**Not closed, on purpose.**  Third-party programs (git, pdftotext,
mdb-export, the highs / cbc / cplex command lines, ldd, node) are still
found on `PATH`: they are not gtopt code.  `~/.gtopt.conf` /
`$GTOPT_CONFIG` are the user's own option files (data); the current
directory's `.gtopt.conf` is already read only when named with
`--config`.  The system libraries gtopt links (Arrow, Boost, ...) are
resolved by the dynamic loader and pinned by the dependency audit
(`tools/dep_audit.lock`); the loader variables that redirect them now
warn.  The developer scripts under `tools/` run from a checkout by hand
and are not installed.  The test runs pin gtopt's own packages to the
checkout; the third-party packages (numpy, pandas, ...) still come from
the system or user site the developer installed them in (no project
venv for CTest yet).

The [sealed install](security/sealed-install.md) adds signatures and
verification on top of this default: a signed manifest re-verified at
every start, `-I -S` launchers, plugins loaded from the verified
descriptor, refusal instead of warnings.

**Boolean environment flags.**  Every `$GTOPT_*` switch above that the
gtopt binary reads parses its value as a boolean, case-insensitively:
`1` / `true` / `yes` / `on` turn it on, `0` / `false` / `no` / `off`
(and an empty or unset value) turn it off, and any other text is **off
with a warning naming the variable** — a garbage value must never act as
an opt-in, because these flags steer security switches
(`source/closed_runtime.cpp::parse_env_flag`, shared by
`$GTOPT_ALLOW_EXTERNAL_PLUGINS`, `$GTOPT_STRICT_LOADER`,
`$GTOPT_SOLVER_FALLBACK_ON_REFUSED`, `$GTOPT_<SOLVER>_ALLOW_UNPINNED`,
`$GTOPT_SANDBOX_NO_SYMLINKS`).  `$GTOPT_SEALED_REQUIRE_SIGNATURE` is the
one opt-OUT among them: a sealed install requires a verified install
manifest signature when it is unset, empty or unparsable (fail closed,
since 1.5.0, #1214 H11), and only `0` / `false` / `no` / `off` accepts an
unsigned or untrusted manifest, with a warning.
Before 1.4.0 anything but `""` and `0` counted as on, so
`GTOPT_STRICT_LOADER=false` enabled strict mode.  `$GTOPT_VERIFY_BINARY`
and `$GTOPT_JSON_LENIENT` accept the same true-spellings and treat
everything else as off (silently — they are conveniences, not security
switches).

## Path sandbox (`--sandbox-root`)

A case names many files: the planning JSON, the `input_directory`
tables, `system_file`, `user_constraint_file`, the solver `param_file`,
SDDP cut and boundary-cut files, `mip_start.from_file`, basis caches,
and every output, log, LP dump and trace file.  Without a sandbox any of
them may be an absolute path or contain `..`, so a case can read or
overwrite any file the gtopt process can reach.  That is the intended
behaviour for a single user and stays the default.

With a sandbox, every one of those paths must resolve beneath the
sandbox root.  A violation is a hard error that names the path; the run
stops with exit code 2 (input error).

```bash
gtopt --sandbox-root /srv/jobs/1234 /srv/jobs/1234/case.json \
      --output-directory /srv/jobs/1234/out
```

| CLI flag | Environment variable | Effect |
|----------|----------------------|--------|
| `--sandbox-root DIR` | `GTOPT_SANDBOX_ROOT` | Read-write root; every case path must lie beneath it. The CLI flag wins over the variable |
| `--sandbox-read-root DIR` (repeatable) | `GTOPT_SANDBOX_READ_ROOTS` (colon-separated) | Extra directories that may only be read, e.g. shared reference data |
| `--sandbox-no-symlinks` | `GTOPT_SANDBOX_NO_SYMLINKS=1` | Refuse every symlink below the roots, even one that stays inside |

The environment variables let a service enable the sandbox for every run
without touching the command line it builds.

**Command line and environment only.**  The sandbox has no key in the
planning JSON, in `options`, in `--set`, or in `.gtopt.conf`, and none will
be added: those are inputs the case (or whoever supplied it) controls, and
a case must not be able to relax, move or switch off its own sandbox.  Only
the process that launches gtopt -- the operator or the service -- sets it,
through `--sandbox-*` or the `GTOPT_SANDBOX_*` variables.  Relative paths are resolved
against the current directory, so a service usually starts gtopt with the
job directory as both the current directory and the sandbox root.

What the sandbox enforces:

- **Containment.**  The path is made absolute and normalised; it must lie
  beneath a root (writes: beneath the read-write root only).  Then every
  symlink is resolved and the real location must still lie beneath an
  allowed root, so a symlink that points out of the root is refused.
- **Race-free opens.**  Input and output tables (CSV / Parquet, including
  the compressed variants), SDDP cut files and the LP-name spill files
  are opened with `openat2(2)` and `RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS`
  on the already-resolved path, relative to a directory descriptor of the
  root opened at start-up.  A symlink swapped in after the check is
  refused by the kernel.  On kernels without `openat2` (Linux < 5.6) the
  resolved-path check is the guard.  Files written through C++ streams,
  solver plugins or the log sinks are checked by path.
- **No writes through symlinks.**  A file that is written is never a
  symlink (`O_NOFOLLOW` semantics on the last component).
- **Atomic replacement.**  Files that are rewritten while others may read
  them (SDDP status, cascade progress, run manifest, output certificate,
  cut-audit outputs, cascade hand-offs) go through one helper
  (`include/gtopt/atomic_file.hpp`): an anonymous `O_TMPFILE` or a unique
  `mkostemps` temporary `.<name>.<pid>.XXXXXX.tmp` in the target's own
  directory, `fsync`, then `rename`.  Under the sandbox the final path
  and its directory are checked before the temporary is created (the
  temporary lives in that checked directory and is created exclusively,
  never through a symlink) and the file gets mode `0640`.  A reader
  never sees an empty or partial file, two writers never share a
  temporary, and a failure removes the temporary and leaves the target
  untouched.
- **Explicit modes.**  Files created under the sandbox get mode `0640`
  and directories `0750`, whatever the umask.  Output files are still
  truncated and rewritten on a rerun; exclusive creation (`O_EXCL`) is
  used only for gtopt's private temporary files, which are created with
  `mkdtemp(3)` as before.
- **No file content in errors.**  A JSON parse error reports the line and
  column but not the bytes around the error position.

What it does not cover:

- Files gtopt itself owns: `/proc` readings, the installed resources under
  `share/gtopt`, the solver plugins (see
  [Plugin integrity](solvers.md#plugin-integrity)) and gtopt's private
  temporary directories.
- Files a solver library opens on its own behalf (for example a HiGHS
  options file naming further files).  gtopt confines the `param_file` it
  hands to the plugin and drops the entries that name files or servers
  from every parameter file of the case (see
  [Solver parameter files](#solver-parameter-files)).
- Process isolation.  The sandbox confines the paths gtopt opens; run each
  tenant under its own user, container or namespace for isolation of CPU,
  memory and the rest of the file system.

## Signed cut files

Boundary cuts loaded from another run are an input that changes every
result.  A cut file can carry a manifest (provenance, payload
SHA-256, units, state identity) and a minisign signature of that manifest
([Cut auditing](cut-auditing.md)).  Under
`integrity_options.cut_verify = strict` gtopt refuses a file that has no
manifest, whose cuts do not match the manifest's payload hash, or whose
signature does not verify against a key in the trust directory
(`cut_trust_dir`, `$GTOPT_CUT_TRUST_DIR`, `/etc/gtopt/cut_keys.d`).
Neither this directory nor `case_trust_dir` can come from the planning
JSON (ignored with a warning): use `--set` or the environment.
Group/world-writable key files, or key files owned by another user, are
ignored.  The default `warn` logs the same findings and loads the file.

- **Keys.**  `gtopt-cuts keygen` writes the secret key with mode 0600.
  Never commit a private key; the tests generate throwaway keys.  One
  signing stack is shared with run policies and releases: minisign
  Ed25519, verified with libsodium in C++ and with
  `gtopt_check_fingerprint._minisign` in Python.
- **What a signature means.**  `imported` means the file was checked
  against a case and signed.  `validated` additionally means it passed
  the sampled lower-bound check (`gtopt-cuts certify --validate`).  Even
  a signed file says nothing about cuts that are valid for a *different*
  system; the splice reports every state it could not match.
- **Formats.**  The payload hash does not depend on the format: a
  Parquet cut file carries the same manifest (key `gtopt.cut_manifest`)
  and signature (`gtopt.cut_manifest.minisig`), and `gtopt-cuts convert`
  keeps the signature valid.  Hot-start files are checked by
  `hot_start_cut_verify` (default `warn`).
- **Cascade hand-off files.**  Cuts passed between cascade levels are
  written with mode 0600 in the private `mkdtemp` directory through a
  temporary, `fsync` and `rename` (never a partial file under the final
  name; a symlink there is refused).  Each file is sealed under a
  per-run key that lives only in memory and is wiped at the end, plus a
  random run id: by default (`cascade_cut_seal_digest = file`) a keyed
  BLAKE2b of the exact file bytes in a 0600 `<file>.seal` sidecar,
  checked before the file is parsed; with `rows` the previous SHA-256 row
  digest + HMAC-SHA256 in the Parquet metadata.  A stale file from
  another run, an edited, truncated or extended file, a wrong digest kind
  or a file forged without the key is refused
  (`integrity_options.cascade_cut_seal`, default on).  Cut files also
  carry Parquet page CRC32s (`cut_page_checksum`, default on) against
  accidental corruption.
- **Limits.**  The splice writes its adapted copy under the run's output
  directory.  The HMAC protects against files planted or edited on disk
  during the run; it does not protect against a compromised gtopt
  process.

## Case credentials and run certificates

The credential, its signature and the files it certifies are read through
the [path sandbox](#path-sandbox---sandbox-root), must be regular files,
and the credential is limited to 64 MiB (the signature to 64 KiB).

Converters write a case credential `gtopt_case.cred.json` that
lists the SHA-256 of every input file and its provenance; gtopt checks it
before building the LP (`integrity_options.input_verify`, default `warn`,
`strict` refuses).  After a run gtopt can write a run certificate
`gtopt_output.cert.json` that binds the outputs to the inputs, options,
LP fingerprint and code.  Both are in-toto Statements signed with
minisign, with a `SHA256SUMS` next to them, verifiable offline with
`gtopt-case verify PATH`, with the independent single-file
`tools/gtopt_verify_standalone.py`, or with `minisign -Vm` and
`sha256sum -c` alone.  Published test vectors for independent
verifiers are in `test/fixtures/certification/`.  Activation table,
commands and the auditor guide:
[Run integrity, section 7](design/integrity.md#7-case-credentials-and-run-certificates);
normative format: [Certification specification](design/certification-spec.md).

- **Run-policy rules.**  A signed run policy can require
  `input_verify = strict` (`integrity.min_input_verify`) and pin the
  case-signing keys (`case_signing_keys`): a credential signed by any
  other key is then refused even when that key is in the case trust
  directory, so a key planted in `case_keys.d` does not make a case
  acceptable.  Both are part of the signed policy, so they are
  tamper-evident; without them nothing changes.  Draft them with
  `gtopt_check_fingerprint policy init --min-input-verify strict
  --pin-case-keys` from the manifest of a reviewed run.
- **State-variable units.**  The credential records the units of the
  case's state variables (`state_variables`: reservoir and volume-right
  volumes in `hm3`, battery energy in `MWh`).  Every cut file the run
  loads must give those states in the same units: under `strict` a
  mismatch stops the run, under `warn` it is logged, under `off` it is
  not checked.  Credentials written before this field existed still
  verify (a note says the units are not checked); re-certify the case to
  pin them, or pass `certify --no-state-units` to leave them out.
  `gtopt-case verify CUTS.csv --case CASE` runs the same check offline.
- **Keys.**  `gtopt-case keygen` makes a long-term key (secret 0600 in
  `~/.config/gtopt/keys`).  Trusted keys live in a trust directory per
  purpose (`case_keys.d`, `output_keys.d`, separate from `cut_keys.d`)
  with an optional `revoked.list`; a revoked key is never trusted.
- **Ephemeral run keys** (`run_gtopt --sign-run`) prove that outputs did
  not change after the run; they do not identify the signer.  Only a
  long-term key whose public half the auditor obtained independently
  gives non-repudiation.
- **Not protected:** a compromised host or a dishonest holder of a
  trusted key (it can sign anything); solver nondeterminism (compare
  with `gtopt_check_fingerprint reproduce`, within tolerance); files
  added to the output directory after the certificate (they are neither
  subjects nor `skipped`, so a verifier can list them).
- **No network.**  Nothing is uploaded or looked up; Sigstore keyless
  signing (public transparency log) is deliberately not used, because
  case data can be private.

## No file traces (temporaries and partial outputs)

gtopt removes every temporary it creates:

| Temporary | Name | Removed |
|-----------|------|---------|
| Result-stream staging | `.<name>.tmp` beside the target | at the commit / abandon; on any exit |
| Atomic writer (state, manifests, cuts, basis, ...) | `.<name>.<pid>.XXXXXX.tmp`, or an anonymous `O_TMPFILE` inode | at the rename / failure; on any exit |
| Cascade hand-off (sealed cuts) | `gtopt_cascade_<pid>_XXXXXX/` | when the cascade returns; on any exit |
| Partial result file of an interrupted write-out | `.<name>.tmp` | removed by default; kept only with `keep_partial_outputs: true` (refused in confidential mode) |

"On any exit" covers: a normal or error return, `std::terminate`, a
forced exit (third SIGTERM / second Ctrl-C) and the `signal_handling =
os` pass-through.  The last two run the cleanup in the signal
dispatcher thread right before `_exit` / the re-raise.  Nothing can
run code at a SIGKILL, a power loss or a crash signal.  For those:

- the next gtopt run on the same output directory removes, at start,
  the named temporaries whose pid is dead, and the pid-less staging
  files `.<name>.tmp` while it holds an exclusive `flock` on the output
  directory (no lock file is created; a file system without directory
  locks, such as some NFS mounts, skips the pid-less part);
- with anonymous `O_TMPFILE` staging (`output_anonymous_staging`,
  always on in confidential mode) a file has no name until it is
  complete, so a kill leaves nothing in the output tree.

Files gtopt does not control, and how to contain them:

- solver logs: every plugin (CPLEX, HiGHS, Gurobi, MindOpt, SCIP,
  CLP/CBC) writes its log only to the path gtopt passes, inside the log
  directory, and only when solver logging is on.  CPLEX's own fallbacks
  (`./cplex.log`, the per-clone `clone<N>.log`) are switched off.
- solver work files: CPLEX node files (`WorkDir`, default the working
  directory) appear only when node files are sent to disk
  (`NodeFileInd >= 2` in a solver parameter file); Gurobi's node files
  only when `NodefileStart` is set.  gtopt never sets either, and does
  not track or remove these files.  In confidential mode, do not set
  them, or point `WorkDir` / `NodefileDir` at a private directory.
- the log file and the log directory are kept on purpose (they are
  outputs).
- core dumps follow `ulimit -c` and the system `core_pattern`.

## Run-control API

gtopt is driven and watched through files in its output directory:
`solver_status.json` (written by gtopt), `sddp_stop_request.json` (the
API stop file) and `sddp_options.sentinel_file` (graceful stop when
present), plus the run registry `$XDG_CACHE_HOME/gtopt/runs/`.
Consumers: `run_gtopt` (dashboard, `--list`, `--attach`, `--stop`),
`gtopt_monitor`, the web service / GUI, `gtopt_unit_study`.

**Threat model.** A shared host: the home is on NFS and shared by several
hosts, several users or agents run gtopt there, and output directories
may be group-writable.  Another principal must not be able to stop a run,
read its telemetry, or make gtopt / the tools write through a planted
symlink.

**Controls** (2026-12, audit below):

- `sddp_options.api_stop_auth` (default `owner`): a stop / sentinel file
  is trusted only when it is a regular file (lstat: no symlink), owned
  by the uid running gtopt, not world-writable, and group-writable only
  when its gid is the euid's primary gid (user private groups: `touch`
  under umask 002 gives 0664); anything else is ignored with one
  warning.  `any` = the legacy
  existence test.  The content is never read.
- `sddp_options.api_status_mode` (default `owner` = 0600; `group` = 0640;
  `umask` = legacy): the mode of `solver_status.json` and its per-level
  cascade copies.  Every status write goes through `write_file_atomic`
  (unique temporary + `rename(2)`: a symlink at the name is replaced,
  never followed).
- Confidential market mode drops the objective-valued members of the
  status document (`redact_confidential_status`).
- With a path sandbox, a `sentinel_file` outside it is ignored.
- Every tool writes the stop file through
  `gtopt_shared.status.write_stop_request` (mkstemp 0600 + fsync +
  `os.replace`) and reads the status through `read_status` (regular
  file, non-blocking open, 64 MiB cap, `json` only).
- `run_gtopt --stop <dir|pid>` is the supported graceful stop for
  people and agents (writes the request, waits for the terminal status,
  removes the request).

### Audit (2026-12-08, #1008)

Line numbers refer to the code before the fixes (`wip/all-int`
d9a76076ca).

| # | Location | Finding | Severity | Fix |
|---|----------|---------|----------|-----|
| 1 | `source/sddp_method.cpp:613-627` | Stop / sentinel test was `std::filesystem::exists`: follows symlinks, any owner, any mode.  Anyone able to create an entry in the output directory (group-writable dirs on the shared NFS home) or point the sentinel at a path they control could stop another user's run. | Medium | `api_stop_auth = owner` (lstat, own uid, no world write, group write only by the own primary group); `any` keeps the old test |
| 2 | `source/sddp_method.cpp:613-627`, web service | The stop files' content is never parsed (existence only). | Info | none needed; documented |
| 3 | `source/planning_method.cpp:202` | `sentinel_file` taken verbatim (relative to the CWD, `..` allowed); under a path sandbox it could probe the existence of a file outside the sandbox. | Low | ignored with a warning when outside the sandbox (`confined_sentinel_file`) |
| 4 | `source/monolithic_method.cpp:51-56, 343-386` | The monolithic method honoured only signals; the API stop file and the sentinel were ignored (`run_gtopt` `s` did nothing; docs said "cannot stop early"). | Medium (functional) | poller thread raises a graceful `ProcessControl` stop: the running LP / MIP returns its incumbent, status `stopped`; off with `api_enabled = false` |
| 5 | `source/atomic_file.cpp:468-476` via `include/gtopt/solver_monitor.hpp:350`, `source/solver_status_document.cpp:119` | `solver_status.json` got `0666 & ~umask` (0644 / 0664) without a sandbox: pid, version / revision, absolute plugin paths + SHA-256, run-manifest id and input hash, solver, method, SDDP bounds and gap readable by every user of the host. | Low | `api_status_mode` (default 0600) applied by every status writer |
| 6 | `source/atomic_file.cpp` | Write through a symlink planted at `solver_status.json`: not possible (unique `O_EXCL` / `O_TMPFILE` temporary, then `rename(2)` replaces the link). | Info (OK) | regression test |
| 7 | `source/cascade_method.cpp:2501-2512` | Per-level status copy with `std::filesystem::copy_file(overwrite_existing)`: opens the destination with `O_TRUNC` and **follows a symlink planted at `<level>/solver_status.json`**, so whoever can write the level directory could make the run overwrite any file the user may write.  The copy also inherited the source mode. | Medium | read without following (`read_file_nofollow`, 64 MiB cap) + `write_file_atomic` with `api_status_mode` |
| 8 | `source/confidential_mode.cpp:608-690`, `source/solver_status.cpp` | Confidential mode: no leak found.  SDDP / cascade (the only writers of bounds) are refused; the monolithic status carries counts and times only; `model_input_hash` is the hash of the redacted snapshot.  No guard if that ever changes. | Info | defence in depth: `solver_status_to_json` drops bounds, gaps, per-scene bounds, boundary accounting while the mode is on |
| 9 | `source/solver_status.cpp:72-120`, `scripts/run_gtopt/_attach.py:75-118` | Run registry `~/.cache/gtopt/runs/<pid>` under an NFS home shared by hosts: pids collide across hosts; `run_gtopt --list` on one host pruned the **live** runs of another (`kill(pid, 0)` is local); `--attach PID` could pick another host's run.  The entry was written with the umask mode, following a symlink. | Medium (fragile) | entries `<pid>@<host>`, other hosts listed but never pruned, legacy `<pid>` still read; written atomically, mode 0600 |
| 10 | `scripts/gtopt_shared/status.py:186-202` | `read_status`: `json` (good) but no size cap and a blocking `read_text`: a FIFO planted at the name hangs the dashboard / monitor; a huge file is loaded whole. | Low | non-blocking open, regular files only, `MAX_STATUS_BYTES` = 64 MiB, `RecursionError` / bad UTF-8 handled |
| 11 | `scripts/run_gtopt/_paths.py:178-191` | `write_stop_request`: `Path.write_text` (not atomic, mode from the umask, **follows a symlink planted at the name**: truncates and rewrites the target).  Under a 002 umask the file was 0664, which the new default policy would ignore. | Medium | shared `gtopt_shared.status.write_stop_request`: mkstemp (0600, `O_EXCL`) + fsync + `os.replace` |
| 12 | `tools/run_emissions_lt.py:529-531`, `webservice/src/lib/jobs.ts:363` | Same non-atomic, umask-mode, symlink-following stop-file writes. | Low | shared writer; web service: 0600 temporary (`wx`) + rename |
| 13 | `scripts/gtopt_unit_study/convergence.py:108-110` | `json.load` without cap; a half-written file raised. | Low | `read_status` (status `unreadable`) |
| 14 | consumers | No `eval`, `pickle`, `yaml.load` or shell on status / stop data. | Info (OK) | — |
| 15 | `include/gtopt/sddp_types.hpp:139` | gtopt never removes `sddp_stop_request.json`: a leftover file stops the next plain `gtopt` run after its first iteration (`run_gtopt` removes it before its own runs). | Low (fragile) | `run_gtopt --stop` removes the request once the run has ended and writes nothing for an ended run; open: no start-time rule in gtopt (NFS clock skew makes an mtime test unreliable) |
| 16 | `source/sddp_method.cpp:629-664`, `source/cascade_method.cpp:2166-2320` | Graceful-stop coverage: SDDP stops at the next safe point and saves cuts (resumable with `--hot-start`); cascade leaves the level `in_progress` in `cascade_progress.json` (resumable), every level (including a MIP / commitment level, which is an `SDDPMethod`) uses the same check; the simulation pass ignores a graceful stop by design (`stop_simulation_mode`), a fast stop ends it; monolithic: see 4 (incumbent written, nothing to resume). | Info | — |
| 17 | readers | TOCTOU between reading and a concurrent rewrite: harmless, the writer renames a complete file; a reader sees the old or the new document. | Info (OK) | — |

Owner decision (2026-12-09): under the default `owner` policy a 0664 stop
file (`touch` with a 002 umask) is accepted when its group is the user's
private group.  Rule implemented (the simpler one): owner == euid, not
world-writable, and, when group-writable, gid == the euid's primary gid
(`getpwuid_r`, looked up once).  Group membership is NOT enumerated:
`getgrgid` / `getpwent` are neither cheap nor reliable under NSS/LDAP, so
the primary group is trusted as the user's own.  Hosts whose primary group
is shared (e.g. `users`) should use `run_gtopt --stop` (0600) or
`api_stop_auth` unchanged and `chmod 600`.  Still rejected: world-writable
files, symlinks, non-regular files, files of another owner, and
group-writable files of any other group.

## Related controls

- `options.resource_limits` rejects oversized cases (blocks, LP size,
  input file size) before they are built; see
  [ResourceLimits Fields](planning-options.md#resourcelimits-fields).
- `--redact-paths` rewrites absolute paths in every log sink to their
  last component, so logs handed back to a tenant do not reveal the
  host's directory layout ([Usage](usage.md)).

## Input and output caps (2026-12 audit)

Findings of the 1.4.0 security audit on the input/output file surface,
all merged fixes; none changes how a legitimate case runs.

- **Decompression caps on every text reader.**  A planning JSON, a
  `system_file`, a JSON user constraint, a merged case and a CSV are read
  whole and may be stored compressed (`.gz` / `.zst`); the readers cap
  the DECOMPRESSED content at 8 GiB when
  `options.resource_limits.max_input_file_size` is unset (the
  decompression-bomb default), honour `--set
  resource_limits.max_input_file_size=N` at read time, and treat an
  explicit `<= 0` as unlimited.  Past the cap the read fails with a
  capacity error naming the limit and how to raise it.  See
  [ResourceLimits Fields](planning-options.md#resourcelimits-fields).
  `gtopt --solve-mps` (`.mps.gz` / `.mps.zst`, new in 1.5.0) applies the
  same 8 GiB cap to the decompressed model (`fio::read_file_decompressed`).
- **SDDP cut files.**  A cut Parquet file is capped at 1 GiB of bytes
  and the materialised table at 50 million rows before a byte reaches
  the decoder; the Parquet magic sniff and the CSV text reads go through
  the same capped readers.
- **Operator configuration reads.**  `read_matpower` input is capped at
  64 MiB; the plugin / solver-parameter allow-lists at 1 MiB; `.prm` and
  solver `cfg` files at 1 MiB; the INI config (`--config`) at 4 MiB; the
  units and naming-dialects override JSONs at 8 MiB.
- **Install manifest paths.**  `internalParameters.prefix_relpath` of
  `install-manifest.json` must be a relative path (no backslash, no
  CR/LF, at most 8 `..` climbs): the standard `../..` layout stays
  legal, an absolute or wandering value no longer hijacks the path join
  (`--verify-binary` / the `full` security tier refuse the manifest).
- **Run certificate.**  A signing key handed over an inherited
  descriptor (`$GTOPT_OUTPUT_SIGN_KEY=fd:N` /
  `integrity_options.output_sign_key=fd:N`, the fd handoff used for an
  ephemeral run key, never argv or the environment) is capped at 64 KiB;
  `solution.csv` / `solver_status.json` are embedded into the
  certificate only up to 64 MiB each (a larger file degrades the
  certificate to "no data" with a warning note instead of being hashed
  whole); a stream whose close failed never has its digest recorded, so
  the certificate cannot certify a truncated output; a file that cannot
  be sized mid-walk is skipped with a note instead of being hashed at a
  bogus size.
- **Domain rules.**  Min-up/down, peak-injection, commitment-logic and
  seed-commitment rules never index outside a status column's value
  vector: an out-of-range status skips the unit like the sibling guards
  do, instead of reading out of bounds.

## Security-check profile (`--security-checks`)

Some integrity checks are cheap (O(1) per plugin, or done at build
time); others hash whole files at every start and cost tens of MB of
SHA-256 per run (about 0.7 s of a 0.8 s small solve in the nightly
profile).  `security_checks` selects which ones run:

| Mode | Checks |
|------|--------|
| `full` | Every check, including the costly ones (the behaviour before this option) |
| `light` | Only the cheap checks |
| `auto` (default) | `full` for an **installed** gtopt, `light` in a build tree |

| Check | Class | Runs in `light` |
|-------|-------|-----------------|
| Plugin location / ownership / permissions, `--plugin-trust strict` | cheap | yes |
| Plugin ELF build-id vs build manifest, build tag | cheap | yes |
| Solver library identity by build-id, version pins, RUNPATH / `LD_LIBRARY_PATH` shadowing | cheap | yes |
| Defaults file hash (small file) | cheap | yes |
| Signed run policy (Ed25519 over a small file) and its binary / plugin / input hashes | explicit | yes (asked for by `--policy`) |
| Run manifest hashes (`integrity_options.manifest`) | explicit | yes (asked for) |
| Cut-file verification (`cut_verify`) | explicit, per loaded file | yes |
| Full-file SHA-256 of every loaded solver plugin `.so` (log, `--solvers`, `solver_status.json`) | **costly** | no (computed anyway when `--plugin-allowlist` needs it) |
| Full-library SHA-256 of solver libraries (`GTOPT_SOLVER_LIB_FULL_HASH=ON`) | **costly** | no when the library has a build-id (identity is then checked by build-id only and reported as such); yes when it has none |

**Install detection** is not a guess from the path name: `cmake
--install` writes the marker `<prefix>/share/gtopt/gtopt-installed`,
and gtopt checks for it at the fixed install-relative path next to its
executable (`<bindir>/../share/gtopt/gtopt-installed`).  A build tree
never contains it (its source lives outside `share/`), so neither a
build tree nor a copy of one is taken for an install.  A binary copied
somewhere without `cmake --install` runs `light`; set
`--security-checks full` (or the environment variable) there.

Precedence: `--security-checks` > `$GTOPT_SECURITY_CHECKS` >
`options.integrity_options.security_checks` > `auto`.  The resolved mode
is logged at start-up, e.g.

```text
security checks: light (auto: no install marker; --security-checks full to force)
```

and printed by `gtopt --version` and `gtopt --solvers`.  The line never
contains the path of the install marker (that output ends up in bug
reports); the path checked is logged at debug level only (`--verbose`:
`security checks: install marker <path> (absent)`).  In `light` mode
nothing claims a full verification: the plugin hash shows as `not
computed (security checks light)` and a solver library is reported as
`verified (build-id; sha256 skipped: security checks light)`.  Code that
adds a costly check asks `gtopt::costly_security_checks_enabled()`
(`include/gtopt/security_checks.hpp`).

### Install manifest (`--verify-binary`)

`cmake --install` also writes `<prefix>/share/gtopt/install-manifest.json`
(an in-toto Statement with a SLSA provenance predicate: the SHA-256 and
GNU build-id of the installed `bin/gtopt` and of every solver plugin)
and `install-SHA256SUMS` next to it.  Configure with
`-DGTOPT_INSTALL_SIGN_KEY=<key>` (or set `$GTOPT_INSTALL_SIGN_KEY` at
install time) to sign both with a release key through `minisign -S`.

Before a run, `gtopt --verify-binary` (`$GTOPT_VERIFY_BINARY=1`,
`run_gtopt --verify-binary`) and every run in the `full` tier re-hash the
files and refuse to run (exit 2, "Invalid installation: ...; reinstall")
when one differs, is missing, or the running binary is not the installed
one.  A `.minisig` is verified with the release keys in
`$GTOPT_RELEASE_TRUST_DIR` (default `/etc/gtopt/release_keys.d`): a broken
signature stops the run, an unknown signer is logged.  Without a manifest
`--verify-binary` is an error, the `full` tier warns for an installed
gtopt and says nothing in a build tree.  The same check without gtopt:

```bash
cd <prefix> && sha256sum -c share/gtopt/install-SHA256SUMS
minisign -Vm share/gtopt/install-manifest.json -p release.pub
gtopt-case verify <prefix>          # or the manifest path
```

`run_gtopt --verify-binary` additionally checks with `ldd` that every
shared library of the binary resolves in the run's environment (exit 2
naming the missing soname) and warns for a plugin whose libraries do not.

The manifest also records where the binary came from: the git
commit, tree and dirty flag of the source checkout, a digest of the
source tree, the compiler, build type and flags, the versions (and CPM
commits) of the dependencies and the shared libraries each file needs.
`gtopt-case inspect <prefix>` prints them; an auditor rebuilds that
commit with that toolchain and compares.

The check proves the files match what the install step hashed; it does
not prove the install step itself ran on an honest host (sign the
manifest in the release pipeline for that).  Format:
[certification spec, 4.3](design/certification-spec.md#43-install-manifest).

## Solver plugin trust (`--plugin-trust`, `--plugin-allowlist`)

Solver backends are shared libraries loaded at run time, so whoever can
place a file on the plugin search path can run code inside gtopt.  The
checks that are always on are described in
[Plugin integrity](solvers.md#plugin-integrity): world-writable plugins
are refused, the ELF build-id must match the manifest written at build
time, and the solver library must be the one the plugin was linked
against.  In addition, under `security_checks = full` (the default of an
installed gtopt, see above) gtopt computes the SHA-256 of every plugin
file before `dlopen`, logs it, prints it in `gtopt --solvers` and records it
in `solver_status.json` (`solver_plugins`: name, path, `sha256`,
`build_id`), so a run documents exactly which binaries produced it.

Two opt-in controls tighten this for production:

They cover every plugin kind gtopt loads, not only the LP/MIP solvers:
the NLP (`libgtopt_nlp_*`), sparse-LU and stability-oracle plugins go
through the same `strict` owner / mode rule, the same allow-list and the
signed run policy's `plugin_sha256` before `dlopen` (1.5.0,
internal #1214; before, they only refused a world-writable file or
directory).

| CLI flag | Environment variable | Effect |
|----------|----------------------|--------|
| `--plugin-trust strict` | `GTOPT_PLUGIN_TRUST=strict` | Load plugins only from the pinned directory; refuse a plugin whose file or directory is not owned by root or the running user, or is group- or world-writable; drop file-naming solver parameters from every parameter file (below) |
| `--plugin-trust permissive` | `GTOPT_PLUGIN_TRUST=permissive` | Plugin loading as `standard`, and solver parameter files keep even the entries that name files or servers (the old default; the escape hatch for deployments whose own files set `log_file` and similar) |
| `--plugin-allowlist FILE` | `GTOPT_PLUGIN_ALLOWLIST` | Load only plugins whose SHA-256 is listed in `FILE` (any trust mode) |

**Strict mode makes every plugin check fatal.**  Under
`--plugin-trust strict` a failed check is a hard error, not a skipped
plugin: the run stops with exit code 2 and an error that starts with
`plugin trust 'strict' refused the solver plugins` and lists every
failure.  This covers file and directory permissions and ownership, the
allow-list (hash not listed, list unreadable), the plugin identity checks
(build-id vs manifest, missing manifest, build tag, solver-library
identity and version, version pin), load errors (`dlopen`, missing
symbols, ABI) and a failed or license-less solver probe.  There is no
fallback to another solver, and the escape hatches of standard mode are
ignored: `--plugin-check` / `GTOPT_PLUGIN_CHECK` are forced to `error`
(`gtopt --version` and `--solvers` show `forced by plugin trust
'strict'`), and `GTOPT_<SOLVER>_ALLOW_UNPINNED`,
`-DGTOPT_<SOLVER>_ALLOW_UNPINNED=ON` and
`GTOPT_SOLVER_FALLBACK_ON_REFUSED` have no effect.  `gtopt --solvers` and
`--check-solvers` print the listing and also exit 2.  Plugins are loaded
lazily, so a check fails the run only for plugins gtopt tries to load (the
requested solver, or the auto-detection order); keep only the plugins you
use, and licenses for them, in the pinned directory.  Standard mode is
unchanged: a refused plugin is skipped (exit 3 only when no requested
solver is left).

The pinned directory is the CMake cache value `GTOPT_PLUGIN_PINNED_DIR`
when the build sets one, else `<exe>/../lib/gtopt/plugins` (the installed
layout).  Under `strict`, `$GTOPT_PLUGIN_DIR` and the build-tree
directories next to the executable are not searched (a warning names an
ignored `$GTOPT_PLUGIN_DIR`).  The compiled-in default is `standard`;
a build for a service can make `strict` the default with
`-DGTOPT_PLUGIN_TRUST_DEFAULT=strict`.  An unrecognised
`$GTOPT_PLUGIN_TRUST` value selects `strict` for plugin loading; the
solver-parameter side falls back to its default mode (file/server
parameters dropped from case-supplied parameter files only, see
[Solver parameter files](#solver-parameter-files)).

The allow-list uses the `sha256sum` format, so it can be generated at
install time:

```bash
sha256sum /opt/gtopt/lib/gtopt/plugins/libgtopt_solver_*.so > plugins.sha256
gtopt --plugin-trust strict --plugin-allowlist plugins.sha256 case.json
```

A line `<sha256>  <file name>` allows that hash for that file name only;
a line with a hash and no name allows the hash under any name.  A plugin
not in the list is refused in every `--plugin-check` mode, and an
allow-list that cannot be read refuses every plugin.  The hash is taken
from the file just before it is loaded; protect the plugin directory
itself (`strict` checks owner and permissions) so the file cannot be
replaced in between.

### Plugin ABI hardening (audit 2026-12)

Three P1 findings of the 2026-12 audit are fixed in the loader itself:

- **Verify→dlopen TOCTOU.**  The pre-load checks read the plugin file by
  path, and the historic `dlopen(path)` re-resolved it — a file swapped
  in between loaded attacker code.  The standard loader now ports the
  sealed loader's pattern on Linux: a `stat` snapshot before the checks,
  then `open(O_RDONLY | O_CLOEXEC | O_NOFOLLOW)`, an inode comparison
  against the snapshot, and the `dlopen` on the pinned descriptor
  `/proc/self/fd/<n>` — a swap after the open cannot change what is
  mapped.  The pinning descriptor stays open for the process lifetime
  (deliberately leaked, like plugin handles): the mapping's link-map
  name IS the `/proc` path, and the identity checks resolve it through
  the descriptor — a closed one would dangle and the statically-linked
  solver library of e.g. the CPLEX plugin would misidentify as a foreign
  library.  (The sealed loader gets the same fix; residual: macOS has no
  dlopen-able `/proc/self/fd` equivalent — its by-path `dlopen` keeps
  the historic window.)
- **Plugin→host POD writes.**  `gtopt_solver_build_info`,
  `gtopt_solver_version_pin` and `gtopt_solver_library_detail` (its
  text fields are fixed arrays the host reads only up to their size)
  take the HOST's struct size
  (`int out_size`) and write at most that many bytes
  (`versioned_pod_write`); the host accepts only the `struct_version`
  values it knows.  A plugin built against newer headers can no longer
  overflow the host's smaller buffer before any check runs
  (`k_solver_abi_version` 24 carries the signature change; every in-tree
  plugin ships in the same build).
- **Versioned oracle table.**  `gtopt_oracle_ops` begins with
  `size_t struct_size` (set by the plugin to its `sizeof`, validated by
  the host before any op is called, ABI 2) — a table from an older
  header reads its old `abi` as a tiny `struct_size` and is refused
  instead of being called through garbage pointers.  Future ops append
  to the struct and are gated per op on `struct_size`.

## NVML (GPU monitor)

`GpuMonitor` loads the NVIDIA driver library at run time — never a
link-time dependency — but a bare-soname `dlopen("libnvidia-ml.so.1")`
resolves through `LD_LIBRARY_PATH`/`LD_PRELOAD`: env-controlled code
injection at every gtopt startup (the same audit's P1).  The load is
therefore restricted: absolute candidates in root-owned system
directories only (`/usr/lib*`, `/lib*`, `/usr/local/cuda*/compat`), each
verified regular, root-owned and not group/other-writable after
`realpath` resolution (a symlink escape is refused), and the loaded
library must pass a canary — `nvmlSystemGetNVMLVersion` must exist and
report a parseable version string — before any device handle is touched.

The monitor is advisory (work-pool admission tokens); a host whose
driver libraries live elsewhere — NixOS, hand-built containers —
degrades to "no GPU" instead of loading an unverifiable library, and
solves are unaffected.  The solver plugins' GPU libraries (cuOpt's own
NVML use, e.g.) are the plugins' responsibility and keep their own
verification.

## Solver parameter files

`solver_options.param_file` (and the `*_warmstart` sibling files next to
it) are parsed by gtopt and applied by the plugin with the solver's typed
setters.  Some solver parameters name files or servers: HiGHS
`log_file` / `write_model_file` / `solution_file` / `read_basis_file`,
CPLEX `CPXPARAM_WorkDir`, Gurobi `LogFile` / `ResultFile` /
`ComputeServer`, cuOpt `user_problem_file` / `presolve_file`, and similar (the full list is
`k_solver_file_params` in `solver_cfg.hpp`).  HiGHS opens `log_file` the
moment the option is set — outside gtopt's path sandbox — and
`read_basis_file` makes the solver read an arbitrary file during
`run()`.

The default policy mode (no `$GTOPT_PLUGIN_TRUST`, or
`GTOPT_PLUGIN_TRUST=standard`) drops those entries **from case-supplied
parameter files only**: a file resolved against the case
`input_directory` (including an auto-discovered
`<input_directory>/solvers/<solver>.prm`) or any sibling a plugin derives
from it (`highs_warmstart.opts`, `cuopt.cfg`, ...).  Without a path sandbox,
parameter files outside `input_directory` (absolute paths, the
working-directory fallback) are the user's own and are applied unchanged.  The classification
is recorded in `$GTOPT_CASE_SOLVER_PARAM_DIRS` during option resolution
and read by the solver plugins.

- `GTOPT_PLUGIN_TRUST=strict` (or `--plugin-trust strict`) drops
  file/server parameters from EVERY parameter file, whatever its source,
  along with the plugin-loading checks above.
- `GTOPT_PLUGIN_TRUST=permissive` (accepted by `--plugin-trust` as
  `standard` for plugin loading) restores the old behaviour: nothing is
  dropped.  Use it only when the deployment's own parameter files
  legitimately set `log_file` and friends.
- `--solver-param-allowlist FILE` (`$GTOPT_SOLVER_PARAM_ALLOWLIST`), in
  any trust mode, keeps only the parameter names listed in `FILE`, one
  per line (`#` comments; case-insensitive) — the per-name escape hatch
  for a case that needs one specific file parameter.  An allow-list that
  cannot be read drops every entry.
- Under a [path sandbox](#path-sandbox---sandbox-root) the `param_file`
  itself, and the siblings the plugins read next to it, must lie inside
  the sandbox, and every parameter file is case data, however the planning
  JSON names it (relative, absolute, found through the working directory,
  or in a cascade level).  The one exception is a file the operator names
  with `--set <...>.param_file=` or in `.gtopt.conf` that lies outside
  both the read-write root and `input_directory`, i.e. under a
  `--sandbox-read-root`: the case cannot write there.

## cuOpt remote execution

cuOpt's C library (>= 26.08) embeds a gRPC client: with
`CUOPT_REMOTE_HOST` / `CUOPT_REMOTE_PORT` in the environment,
`cuOptSolve` sends the whole problem (matrix, bounds, costs) to that
server and takes the solution back from it, in plaintext unless
`CUOPT_TLS_ENABLED` is set, and even on a host without a GPU.  The cuOpt
plugin refuses to create a backend or to solve while either variable is
set (`SolverUnavailableError`: the validation probe drops cuOpt without a
retry).  `GTOPT_CUOPT_ALLOW_REMOTE=1` is the explicit opt-in; the plugin
then logs a warning.

## Fuzzing and sanitizers

The parsers that read case or deployment input (planning JSON, PAMPL,
CSV / Parquet tables, basis files, `.gtopt.conf`, solver parameter files
and allow-lists, the ELF reader of the plugin identity check) have
libFuzzer targets in [`fuzz/`](../fuzz/README.md), built with
`-DGTOPT_BUILD_FUZZERS=ON` (clang) and run by `tools/run_fuzzers.sh`
under AddressSanitizer and UndefinedBehaviorSanitizer.

The maintainers' nightly run executes, every night: the full
C++ test suite under ThreadSanitizer, the full suite under ASan + UBSan,
and a short fuzzing session per target with a persisted corpus.  Public
CI stays light (HiGHS only); the sanitizer and fuzzing stages are local.

## Supply chain

- GitHub Actions are pinned by commit SHA; CPM source dependencies are
  pinned by commit SHA (`python tools/generate_sbom.py --check-pins`
  enforces it); the shipped HiGHS, the gtopt fork
  [gtopt-community/HiGHS-dse](https://github.com/gtopt-community/HiGHS-dse)
  tag `gtopt-1.16.1-dse.8`, is pinned in one place (`tools/highs_pin.sh`;
  `install.sh` carries a tested copy) and checked against its commit
  after the clone (CI, the release, the sealed dependencies and
  `install.sh`); the release smoke test checks that the packaged
  `libhighs.so.1` carries that commit; Python dependencies come from
  hash-pinned lock files.
- `python tools/generate_sbom.py [--build-dir build] -o gtopt.cdx.json`
  writes a CycloneDX 1.5 SBOM: the pinned source dependencies with their
  commits, HiGHS (component `HiGHS-dse`: fork tag, commit, MIT, with
  upstream ERGO-Code HiGHS as its pedigree ancestor), the Python lock
  entries with hashes and, with a build
  directory, the system library versions and the SHA-256 of `gtopt` and
  every solver plugin.  The output is deterministic (`SOURCE_DATE_EPOCH`).
  CI attaches it to the binary artifact.
- The OpenSSF Scorecard workflow runs on the public repository.
- Release assets are hashed, attested and (once the key is configured)
  signed; see [Release signing](#release-signing).
- How to report a vulnerability: [SECURITY.md](../SECURITY.md) (GitHub
  private vulnerability reporting).
- Hardened deployment: a sealed gtopt (`-DGTOPT_SEALED=ON`) that loads
  plugins only after verifying them against its signed install manifest
  (from the verified file descriptor), an optional static variant, plus
  a sealed, signed install of the Python tools that refuses to run when a
  file changed;
  see [security/sealed-install.md](security/sealed-install.md).

### Release signing

A pushed version tag (`v*`) on the public repository runs
`.github/workflows/release.yml`.  It builds gtopt with the
HiGHS plugin against the pinned HiGHS fork (with HiPO), packs `gtopt-<tag>-linux-x86_64.tar.gz`, writes the
SBOM `gtopt.cdx.json`, relinks the same objects into the sealed variant
`gtopt-<tag>-linux-x86_64-sealed.tar.zst` (install tree with a
minisign-signed install manifest when the key is set;
[security/sealed-install.md](security/sealed-install.md#36-published-variants)),
and then:

1. `tools/sign_release.sh` writes `SHA256SUMS` over the assets and, when
   the signing key is configured, a [minisign](https://jedisct1.github.io/minisign/)
   signature `<asset>.minisig` for `SHA256SUMS` and every asset (Ed25519,
   the same tool as the [signed run policies](#signed-run-policies---policy);
   the trusted comment names the tag, commit and workflow run);
2. everything is uploaded to a **draft** GitHub release, which the
   maintainer reviews and publishes.

The minisign signatures are optional: without the secret the signing step
writes `SHA256SUMS` only, says "assets NOT signed" in the log and the job
summary, and the release continues.  A sealed, signed install variant of
the release is planned for a later release;
see [security/sealed-install.md](security/sealed-install.md#36-published-variants).

**Owner set-up** (once; no key is ever created or stored by the
workflow or committed to the repository):

```bash
minisign -G -p minisign.pub -s minisign.key   # offline machine; set a password
```

| Where | Name | Value |
|-------|------|-------|
| public repository -> Settings -> Secrets and variables -> Actions -> *Repository secret* | `GTOPT_RELEASE_MINISIGN_KEY` | the full content of `minisign.key` |
| same | `GTOPT_RELEASE_MINISIGN_PASSWORD` | its password (leave unset for a key made with `-W`) |
| repository file | `.github/release-signing/minisign.pub` | the public key `minisign.pub` (commit it) |

Keep an offline copy of `minisign.key`.  Rotation: generate a new pair,
replace the secrets and the committed public key; releases signed with the
old key keep verifying with the old public key.

**Verification** (users):

```bash
gh release download v1.4.0 -R gtopt-community/gtopt -D rel
tools/verify_release.sh -p minisign.pub rel
#  hashes: SHA256SUMS lists every file and every hash matches
#  -p / -P "RW...": every <asset>.minisig verifies with that key
#    (default: .github/release-signing/minisign.pub of the checkout)
```

Without a key only the hashes are checked,
which proves the download is complete but not where it came from; the
script prints a note saying so.  Manual equivalents:
`sha256sum -c SHA256SUMS`, `minisign -Vm <asset> -x <asset>.minisig -p minisign.pub`.

**Release key** (releases from 1.4.0 on; `.github/release-signing/minisign.pub`):

| Key id | Public key |
|--------|------------|
| `0E5F35563492AE23` | `RWQjrpI0VjVfDi/Vsdjy9oG1N5JGyCXOjDPT61r78pDv9GYEQPM4KM+j` |

Releases up to 1.3.0 carry no minisign signatures and no SBOM
(`SHA256SUMS` only).

## Signed run policies (`--policy`)

gtopt can refuse to run unless an **approver** has signed a policy that
the run satisfies: allowed solvers, the hashes of the solver plugins, the
gtopt binary and every input file, pinned options, the integrity level
and limits.  The approver signs with the stock
[minisign](https://jedisct1.github.io/minisign/) tool; gtopt verifies
the Ed25519 signature (libsodium) before anything is solved and records
the result in the run manifest; an auditor checks the run with
`gtopt_check_fingerprint policy check` without trusting gtopt.

Off by default: a run without `--policy` behaves exactly as before.
The run manifest and the other integrity options are described in
[IntegrityOptions](planning-options.md#integrityoptions-fields).

### Roles

| Role | Holds | Does |
|---|---|---|
| Editor | the case | prepares inputs |
| Approver | the **secret key** (offline machine or hardware token) | reviews a reference run, drafts and signs the policy |
| Runner | nothing secret | runs `gtopt --policy policy.json`; cannot change what the policy allows |
| Auditor | the approver's **public key** | `policy check` the run against the policy |

The runner never signs, and gtopt never reads a secret key.

### 1. Approver: create the key pair (once)

```bash
minisign -G -p approver.pub -s ~/.minisign/approver.key
#   prompts for a password protecting the secret key (-W would skip it:
#   throw-away test keys only); keep the secret key offline
gtopt_check_fingerprint policy keyid approver.pub  # e.g. BD74F9719C402B7E
```

Publish `approver.pub` (it is not secret).  Keep `approver.key` off the
compute hosts.

### 2. Install the trusted public key

The trusted key is **never** taken from the case directory,
`.gtopt.conf` or an environment variable.  Two ways:

**Compiled in (default for release builds).**

```bash
cmake -S all -B build -DGTOPT_POLICY_PUBKEY_FILE=/path/to/approver.pub ...
# several keys in the file (or ';'-separated -DGTOPT_POLICY_PUBKEY="RW...;RW...")
# = rotation: a signature names its key id, any listed key verifies it
```

**Root-owned override** (replaces the compiled-in keys when present):

```bash
sudo install -d -o root -g root -m 0755 /etc/gtopt
sudo install -o root -g root -m 0644 approver.pub /etc/gtopt/policy.pub
```

gtopt refuses (fatal error, no fallback) a `/etc/gtopt/policy.pub` that is
a symlink, sits in a symlinked directory, is not owned by root, or whose
file or directory is group- or world-writable.  The file is opened
without following symlinks (`O_NOFOLLOW`) and must be the same file the
checks saw.

On Windows (not built or tested in CI) the same reader refuses a
symlink, junction or other reparse point (`FILE_FLAG_OPEN_REPARSE_POINT`
plus an attribute check on the opened handle), but there is no POSIX
owner to check: the owner / permission check is skipped and a warning
says so once per run.  Protect the key file and its directory with ACLs
there (writable only by Administrators).

Test builds only: with the `GTOPT_TEST_*` hooks compiled in (CMake
`GTOPT_TEST_HOOKS`, never in `Release`), `GTOPT_TEST_POLICY_PUBKEY_FILE`
names a test key; the manifest then records
`key_source: "test-hook:<path>"`.  A release build ignores the variable.

### 3. Approver: draft and sign a policy

Review a reference run of the approved case (with `--manifest`), then:

```bash
gtopt case.json --manifest --set output_directory=ref
gtopt_check_fingerprint policy init --from-manifest ref/gtopt_manifest.json \
    --policy-id cen-pcp-2027-03 --expires-at 2027-04-01T00:00:00Z \
    -o policy.json
# review / edit policy.json (the JSON written by `policy init`)
minisign -S -s ~/.minisign/approver.key -m policy.json \
    -t "approved by J. Doe for PCP March 2027"
# -> policy.json.minisig ; ship policy.json + policy.json.minisig to the runner
minisign -V -p approver.pub -m policy.json        # stock-tool check
gtopt_check_fingerprint policy verify policy.json --pubkey approver.pub
```

The draft pins the solver, the fingerprint level and the SHA-256 of
every input file, solver plugin and the gtopt binary of the reference
run.  `--pin-model-input` also pins `gtopt_state.json` (the whole
merged model, which includes the absolute input and output directories).
`--min-input-verify strict` adds `integrity.min_input_verify` (every run must verify its case
credential strictly) and `--pin-case-keys` pins the keys that signed the
reference run's case credentials (`case_signing_keys`).  The trusted comment
(`-t`) is signed too; it is shown in the logs and the manifest.

### 4. Runner: run under the policy

```bash
gtopt case.json --policy policy.json            # signature: policy.json.minisig
gtopt case.json --set integrity_options.policy_file=policy.json \
                --set integrity_options.policy_signature=sig/policy.minisig
```

A bad signature, an unknown key, a tampered policy or a broken rule stops
the run with a clear error before anything is solved (manifest status
`policy_rejected` / `policy_violation`); an input read during the solve
that the policy does not allow makes the run fail at the end
(`policy_violation`, non-zero exit).  The manifest's `policy` member
records the policy hash, the signer key id, the trusted comment and every
violation.

### 5. Auditor: check the run

```bash
gtopt_check_fingerprint policy check policy.json \
    --manifest out/gtopt_manifest.json --pubkey approver.pub --rehash
```

PASS requires: a valid signature by the given key; the manifest names
exactly that policy (SHA-256) and key id with no violation; every rule
holds for what the manifest recorded; with `--rehash` every recorded
file still has its recorded hash.

### Threat model and limits

- Protected: running an unapproved case, solver, plugin or binary
  without it showing; silently changed options; a tampered or re-signed
  policy (wrong key); a key planted by the runner (case dir, config,
  environment, symlink or writable `/etc/gtopt`).
- Not protected: a root-level attacker on the compute host; a manifest
  forged after the run by someone with write access to the output
  directory (the policy signs the rules, not the run).
  The run certificate (below) signs the outputs themselves.
- The policy is opt-in per run; it is the auditor's `policy check` that
  rejects a run made without it.
