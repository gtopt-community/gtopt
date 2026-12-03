# Security and hardening

This page describes the opt-in hardening features of the `gtopt` binary.
By default gtopt trusts its input: it is a tool a modeller runs on their
own cases.  The features below are for operators who run cases supplied
by other people (a shared service, a web front end, a batch queue) and
want one case to stay away from the files of another.

- [Path sandbox (`--sandbox-root`)](#path-sandbox---sandbox-root)
- [Solver plugin trust (`--plugin-trust`, `--plugin-allowlist`)](#solver-plugin-trust---plugin-trust---plugin-allowlist)
- [Solver parameter files](#solver-parameter-files)
- [Fuzzing and sanitizers](#fuzzing-and-sanitizers)
- [Supply chain](#supply-chain), [Release signing](#release-signing)
- [Signed run policies (`--policy`)](#signed-run-policies---policy)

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
  hands to the plugin, not what the solver does with its contents.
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

## Related controls

- `options.resource_limits` rejects oversized cases (blocks, LP size,
  input file size) before they are built; see
  [ResourceLimits Fields](planning-options.md#resourcelimits-fields).
- `--redact-paths` rewrites absolute paths in every log sink to their
  last component, so logs handed back to a tenant do not reveal the
  host's directory layout ([Usage](usage.md)).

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

| CLI flag | Environment variable | Effect |
|----------|----------------------|--------|
| `--plugin-trust strict` | `GTOPT_PLUGIN_TRUST=strict` | Load plugins only from the pinned directory; refuse a plugin whose file or directory is not owned by root or the running user, or is group- or world-writable; drop file-naming solver parameters (below) |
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
`$GTOPT_PLUGIN_TRUST` value selects `strict`.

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

## Solver parameter files

`solver_options.param_file` (and the `*_warmstart` sibling files next to
it) are parsed by gtopt and applied by the plugin with the solver's typed
setters.  Some solver parameters name files or servers: HiGHS
`log_file` / `write_model_file` / `solution_file`, CPLEX
`CPXPARAM_WorkDir`, Gurobi `LogFile` / `ResultFile` / `ComputeServer`,
cuOpt `user_problem_file`, and similar.

- Under `--plugin-trust strict` those parameters are dropped with a
  warning (the list is `k_solver_file_params` in `solver_cfg.hpp`).
- `--solver-param-allowlist FILE` (`$GTOPT_SOLVER_PARAM_ALLOWLIST`), in
  any trust mode, keeps only the parameter names listed in `FILE`, one per
  line (`#` comments; case-insensitive).  An allow-list that cannot be read
  drops every entry.
- Under a [path sandbox](#path-sandbox---sandbox-root) the `param_file`
  itself must lie inside the sandbox.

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
  enforces it); the pinned HiGHS release is checked against its commit
  after the clone (CI and `install.sh`); Python dependencies come from
  hash-pinned lock files.
- `python tools/generate_sbom.py [--build-dir build] -o gtopt.cdx.json`
  writes a CycloneDX 1.5 SBOM: the pinned source dependencies with their
  commits, HiGHS, the Python lock entries with hashes and, with a build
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
pinned HiGHS plugin, packs `gtopt-<tag>-linux-x86_64.tar.gz`, writes the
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
2. GitHub artifact attestations (Sigstore keyless, the workflow's OIDC
   identity, recorded in the public Rekor log): build provenance for both
   tarballs, the SBOM and `SHA256SUMS`, and an SBOM attestation binding
   `gtopt.cdx.json` to each tarball;
3. everything is uploaded to a **draft** GitHub release, which the
   maintainer reviews and publishes.

The attestations need no key and are always produced.  The minisign
signatures are optional: without the secret the signing step writes
`SHA256SUMS` only, says "assets NOT signed" in the log and the job summary,
and the release continues.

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
gh release download v1.3.0 -R gtopt-community/gtopt -D rel
tools/verify_release.sh -p minisign.pub --attestation rel
#  hashes: SHA256SUMS lists every file and every hash matches
#  -p / -P "RW...": every <asset>.minisig verifies with that key
#    (default: .github/release-signing/minisign.pub of the checkout)
#  --attestation: gh attestation verify <asset> -R gtopt-community/gtopt
```

Without a key and without `--attestation` only the hashes are checked,
which proves the download is complete but not where it came from; the
script prints a note saying so.  Manual equivalents:
`sha256sum -c SHA256SUMS`, `minisign -Vm <asset> -p minisign.pub`,
`gh attestation verify <asset> -R gtopt-community/gtopt`.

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
merged model, which includes the output directory).  `--min-input-verify
strict` adds `integrity.min_input_verify` (every run must verify its case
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
