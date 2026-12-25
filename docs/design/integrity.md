# Run integrity: manifest, fingerprint v2, reproducibility, signing

Status: implemented -- run manifest, fingerprint levels 1-3,
deterministic mode, independent Python verifier, the signed run policy
(section 6), case credentials and the run certificate (section 7;
normative format: [Certification specification](certification-spec.md)).

Related issues: run manifest and audit block; fingerprint v2; signed
model policy; output attestation and reproducibility.

## 1. Goal

An operator, reviewer or auditor must be able to answer, for any gtopt
result, without trusting the machine that produced it:

1. **What was read?**  Every input file, byte for byte, plus the program
   (binary, solver plugins) and the resolved options.
2. **What was solved?**  The LP that reached the solver, down to the
   element whose values changed between two runs.
3. **Can it be reproduced?**  A re-run reads the same inputs, builds the
   same LP (exact hash) and lands on the same results (within tolerance).
4. **Who vouches for it?**  The approver's signature on the run policy
   the run had to satisfy (section 6).

Everything is **opt-in**.  With the options unset, a run writes the same
files as before and pays one mutex-guarded set insert per input file.

## 2. Run manifest (`integrity_options.manifest`, `--manifest`)

`gtopt_manifest.json` in the output directory:

| Member | Content |
|---|---|
| `manifest_id` | 128-bit random id of the run (an identifier, not a digest) |
| `parent_manifest_id` | id found in the input planning's `provenance` (the run that wrote a reloaded `planning.json`) |
| `status` | `solving` (written after the LP build), then `optimal` / `partial` / `failed` / `lp_only` / `output_failed` |
| `gtopt` | version, git revision, build tag |
| `argv`, `cwd`, `pid`, `environment` | the invocation; `GTOPT_*` variables, secret-like values masked |
| `solver` | backend name and library version |
| `model_input`, `model_input_hash` | SHA-256 of `gtopt_state.json`, the fully merged pre-solve planning |
| `options`, `options_sha256` | the resolved `PlanningOptions` (canonical JSON) |
| `model_signature` | RFC 8785 SHA-256 of the `model` options only (`method`, `build_mode`, `annual_discount_rate`, `model_options`, `monolithic_options`, `cascade_options`, `gas_options`, `reserve_market_options`, `input_options` null/missing-cell policies, `variable_scales`, `constraint_mode`; #1103) |
| `result_signature` | RFC 8785 SHA-256 of the defaults SHA-256 plus the `model` + `numerical` options (`solver_options`, `sddp_options` algorithm/tolerances, `lp_matrix_options` coefficients/scaling, `lp_scales`, `model_options` scaling/tolerances); invariant to cosmetic options |
| `config_signature` | RFC 8785 SHA-256 of the defaults SHA-256 plus every resolved option (including cosmetic output/log/pool/sanity settings and security settings) |
| `inputs` | `{role, path, abs_path, variant, size, sha256}` per file read |
| `process_inputs` | the gtopt binary (`/proc/self/exe`) and every solver plugin |
| `inputs_digest` | SHA-256 over the sorted `role NUL abs_path NUL sha256 LF` lines |
| `fingerprints` | per (scene, phase): structural / value / flat-LP hashes |

Roles: `planning_json`, `config_file`, `system_file`, `pampl`,
`input_table` (variant = `parquet`, `csv`, `parquet.zst`, ... -- the file
actually opened after the format fallback), `aperture_table`,
`mip_start`, `cuts`, `boundary_cuts`, `solver_param_file` (the `.prm`
and its sibling files, which plugins derive implicitly), `solver_plugin`,
`binary`.  Internal spill files (LP name spill, saved bases) are not
inputs and are not recorded.

**Option classes and signatures (#1103).**  `include/gtopt/option_class.hpp`
classifies every `PlanningOptions` JSON path as `model`, `numerical`,
`cosmetic` or `security` (a unit test fails when a new option is not
classified).  `model_signature` hashes the `model` options as resolved
from the planning JSON, `.gtopt.conf` and the command line; it does not
include the defaults file, so a model default changed in
`gtopt-defaults.conf` leaves it unchanged (compare `result_signature`
when the defaults may differ); `result_signature` also changes with solver / SDDP numerical
settings or the defaults file, but not with output format, compression,
rounding, directories, logging, pools or I/O threads; `config_signature`
changes with any option or the defaults file.  Unlike
`case.model_options_sha256` (certification-spec §2.3, which pins solver
tolerances and SDDP settings too), these three signatures separate model,
numerical and cosmetic changes; they are recorded whenever the manifest is
enabled, without changing any run behaviour.

**Hashing.**  The pinned in-tree SHA-256 (`include/gtopt/sha256.hpp`,
FIPS 180-4 vectors in `test_sha256.cpp`), streamed in 1 MiB chunks.
Files recorded before the option is known (planning JSON, PAMPL, config,
plugins) are hashed when the manifest is enabled; every later file is
hashed on the reading thread right after it is opened.  Plugins are
recorded (and, with the manifest on, hashed) before `dlopen`.

**Cut hash chain.**  With the manifest on, every SDDP / cascade cut
Parquet file carries `gtopt.cut_chain` and `gtopt.cut_count`:
`head_0 = SHA-256("gtopt-cut-chain-v1" NUL manifest_id)`,
`head_i = SHA-256(head_{i-1} || row_i)`, `row_i` =
`type|scene|phase|iteration|extra|<rhs bits>|cls:var:uid=<bits>;...LF`
(IEEE-754 bits as 16 hex digits), rows in file order.  Cut files are
rewritten in append order, so the chain of an earlier save is a prefix
of a later one; `manifest verify --check-outputs` recomputes it from the
Parquet rows.  CSV cut files carry no metadata and no chain.

**Audit block.**  `solver_status.json` gains
`"audit": {"manifest_id", "manifest_file", "model_input_hash"}`.
Parquet outputs and SDDP cut files carry the file key-value metadata
`gtopt.manifest_id`.  The post-solve `planning.json` carries a
`provenance` member (`manifest_id`, `model_input_hash`, `gtopt_version`);
it is part of the JSON schema so `StrictParsePolicy` accepts a reloaded
sidecar, and it is dropped before the model input hash is taken.

**Verification** (independent, Python `hashlib`, no gtopt code):

```bash
gtopt_check_fingerprint manifest verify out/gtopt_manifest.json \
    [--check-outputs] [--inputs-only] [--rebase OLD=NEW]
gtopt_check_fingerprint manifest show out/gtopt_manifest.json
gtopt_check_fingerprint manifest diff runA/gtopt_manifest.json runB/gtopt_manifest.json
```

`verify` re-hashes every input, the binary and the plugins, recomputes
`inputs_digest`, checks `model_input_hash` against `gtopt_state.json` and
the embedded options against it, and with `--check-outputs` the
`gtopt.manifest_id` of every Parquet output and the audit block.  Exit
0 = all verified, 1 = differences (listed), 2 = unreadable manifest.

**Limits.**  The manifest proves consistency, not authenticity: whoever
can write the output directory can rewrite the manifest too.  The signed
policy (section 6) makes gtopt refuse to run on anything the approver did
not approve, but it signs the *rules*, not the run: a manifest forged
after the fact is caught only as far as `policy check --rehash` can
re-hash the files.  Binding outputs to a run needs a signature made by a
trusted runner (a DSSE / in-toto attestation, a possible follow-up) or
an append-only run log (section 5).  The window between the read and the
hash of a pre-enable file (planning JSON, config) is small but not zero.

## 3. Fingerprint v2 (`integrity_options.fingerprint_level`)

| Level | Adds | Cost |
|---|---|---|
| 1 | structural template (class, variable, context type) -- the v1 file, unchanged | one pass over the column / row metadata |
| 2 | row-class x column-class nonzero incidence; per-element Merkle digests of the values | one SHA-256 leaf per column and row, coefficients sorted by column identity |
| 3 | exact SHA-256 of the flat LP at `flatten()` (dimensions, CSC matrix, bounds, objective, integrality, scale factors) | one pass over the flat arrays |

`lp_fingerprint = true` alone is level 1.  A level >= 1 implies
`lp_fingerprint`.  Level 2 files are `"version": 2`.

**Level-2 tree.**  Leaves are keyed by the LP label of the column / row
(`class_variable_uid_ctx...`), so renumbering the columns (adding an
element earlier in the arrays) does not change the digest of any other
element.  Per element `(class, uid)`: SHA-256 over its columns (bounds,
cost, integrality) and rows (bounds, coefficients sorted by column
label), in build order.  `exact` hashes the IEEE-754 bits; `rounded`
the values at 12 significant digits, so last-bit noise from a compiler
or library change shows up in `exact` only.  Class node = SHA-256 of the
`uid:digest LF` lines; root = SHA-256 of the `Class:digest LF` lines.
Values are physical (before scaling), so a change of `scale_objective`
or of the equilibration does not move level 2 -- it moves level 3.

```bash
gtopt_check_fingerprint values-check out/lp_fingerprint_scene_1_phase_1.json
gtopt_check_fingerprint values-diff runA/lp_fingerprint_...json runB/lp_fingerprint_...json [--rounded]
```

`values-check` recomputes the class nodes and roots from the element
digests (a hand-edited file fails).  `values-diff` names the element
that changed, e.g. `CHANGED Generator uid=1` or `ADDED UserConstraint`.
Size: two 64-hex digests per element per (scene, phase) file -- a 10 000
element system writes about 1.3 MB per cell; use level 2 for audits, not
for every production run.

## 4. Deterministic mode and `reproduce`

`integrity_options.deterministic` (`--deterministic`) sets one solver
thread on every solver option set, raises the fingerprint level to at
least 3 and turns the manifest on.  The SDDP scene / aperture dispatch
stays parallel: SDDP (and any parallel solver) is reproducible only
within a tolerance, while the LP is reproducible exactly.

```bash
gtopt case.json --deterministic --set output_directory=runA
gtopt case.json --deterministic --set output_directory=runB
gtopt_check_fingerprint reproduce runA runB [--rtol 1e-6] [--atol 1e-9]
```

`reproduce` checks: same inputs (role, path, SHA-256), solver and gtopt
revision; equal options ignoring output locations; equal structural,
value and flat-LP hashes per (scene, phase); `solution.csv` objectives
and the SDDP bounds of `solver_status.json` within tolerance.

## 5. Review process (recommendation; no code)

- **Four-eyes on case changes.**  The approver reviews
  `manifest diff` (which files changed) and `values-diff` (which elements
  changed in the LP) of the proposed run against the approved baseline,
  not the raw JSON diff.
- **Separated roles.**  Editor (prepares the case), approver (signs the
  manifest / policy of the approved case), runner (executes, cannot
  change inputs; runs `manifest verify` and `reproduce`).
- **Append-only run log.**  One line per official run (`manifest_id`,
  `model_input_hash`, `inputs_digest`, signature), kept outside the run
  directories (an append-only file on a separate host, or a git
  repository with protected history).

## 6. Signed run policy (`--policy FILE`)

Implemented.  Design choices: libsodium Ed25519; the **approver**
signs, the runner never does, gtopt only verifies; the trusted public key
is compiled into the release binary, optionally replaced by a root-owned
`/etc/gtopt/policy.pub`; signatures are minisign-compatible detached
files.  No crypto beyond the pinned SHA-256 is hand-rolled: Ed25519 and
BLAKE2b come from libsodium (C++) and PyNaCl / `hashlib` (Python).  How
to install keys and sign: [Security](../security.md#signed-run-policies---policy).

### 6.1 Library and format

| Choice | Why |
|---|---|
| libsodium `crypto_sign_verify_detached` (Ed25519), `crypto_generichash` (BLAKE2b-512) | small, misuse-resistant, constant-time, packaged everywhere (`libsodium-dev`, required build dependency) |
| minisign detached signature (`POLICY.minisig`) | the approver signs with the stock `minisign -S`; an auditor verifies with `minisign -V`, with `gtopt_check_fingerprint policy verify` (PyNaCl) or with gtopt -- never needing gtopt |

Both minisign algorithms verify: `ED` (default since minisign 0.8,
Ed25519 over BLAKE2b-512 of the file) and the legacy `Ed` (`minisign -l`,
Ed25519 over the file).  The global signature over the trusted comment
is always checked, so the trusted comment (by default the signing time
and file name) cannot be changed without the secret key.  The signature
names its key by id; a key list (several lines in the key file, or
several compiled-in keys) supports rotation.

Rejected / later: OpenSSL (large API surface), external signer only (no
fail-fast enforcement inside gtopt), HMAC (symmetric: whoever verifies
can forge).  **DSSE / in-toto attestations** of the outputs (an in-toto
v1 `Statement` whose subjects are the output files, written and signed
by a separate step so the key never sits on the compute host) and
Sigstore for release binaries are possible follow-ups; the manifest
already holds every field such a statement needs.

### 6.2 Trusted key

The trusted key never comes from anything the runner can edit: not the
case directory, not `.gtopt.conf`, not a `GTOPT_*` variable.  Resolution:

1. `GTOPT_TEST_POLICY_PUBKEY_FILE` -- **test builds only**: honoured only
   when the `GTOPT_TEST_*` hooks are compiled in (`GTOPT_TEST_HOOKS`, off
   in Release / MinSizeRel), and recorded as
   `key_source: "test-hook:<path>"` in the manifest;
2. `/etc/gtopt/policy.pub`, when it exists: it must be a regular file
   (`lstat`; a symlink is refused, and so is a symlinked `/etc/gtopt`),
   the file and its directory owned by root and neither group- nor
   world-writable; it is opened with `O_NOFOLLOW` and the `fstat` of the
   open descriptor must be the inode that was checked.  An existing but
   insecure file is a fatal error -- never silently skipped in favour of
   the compiled-in key, since it signals tampering or a broken install;
3. the key(s) compiled in with `-DGTOPT_POLICY_PUBKEY_FILE=approver.pub`
   (or `-DGTOPT_POLICY_PUBKEY="RW..."`).

No key at all is an error naming both ways to provide one.  gtopt never
reads, stores or needs a secret key.

### 6.3 Policy format

A JSON document, format `gtopt-policy`, version 1.  Strict: an unknown or
duplicate member, a wrong type or a malformed hash is an error (a typo
must not silently drop a rule; duplicate members would let two JSON
readers see different policies).  The file is parsed only **after** its
signature verified, and the bytes verified are the bytes parsed (read
once).

```json
{
  "format": "gtopt-policy",
  "version": 1,
  "policy_id": "cen-pcp-2027-03",
  "description": "PCP March 2027, approved case",
  "expires_at": "2027-04-01T00:00:00Z",
  "integrity": {"min_fingerprint_level": 2, "deterministic": false,
                "min_input_verify": "strict"},
  "case_signing_keys": ["<base64 key line of the case owner's .pub>"],
  "solvers": ["highs"],
  "plugin_sha256": ["<sha256 of libgtopt_solver_highs.so>"],
  "binary_sha256": ["<sha256 of the gtopt binary>"],
  "input_sha256": ["<sha256 of every approved input file>", "..."],
  "model_input_hash": ["<sha256 of gtopt_state.json>"],
  "options": {"method": "sddp", "model_options.demand_fail_cost": 1000},
  "limits": {"max_input_files": 5000, "max_input_bytes": 2e10},
  "allow_test_hooks": false
}
```

| Member | Rule (unset = no rule) |
|---|---|
| `format`, `version`, `policy_id` | required |
| `expires_at` | UTC `YYYY-MM-DDTHH:MM:SSZ`; the policy is void after it |
| `integrity.min_fingerprint_level` | effective `fingerprint_level` >= N (0..3) |
| `integrity.deterministic` | `true`: the run must be `--deterministic` |
| `integrity.min_input_verify` | the weakest accepted `integrity_options.input_verify` (`off` < `warn` < `strict`); `"strict"` makes every run verify its case credential ("run policy requires input_verify=strict, got warn") |
| `case_signing_keys` | minisign public key lines (the base64 line of a `.pub`, the format of the case trust directory; at least one): every case credential of the run must be signed by one of them.  A credential signed by another key is refused even when that key is in `case_trust_dir`; so are an unsigned or missing credential and `input_verify = off`.  The full key is compared, not only the key id |
| `solvers` | the LP solver backend is one of these |
| `plugin_sha256` | every loaded solver plugin hashes to one of these; checked **before `dlopen`** |
| `binary_sha256` | `/proc/self/exe` hashes to one of these |
| `input_sha256` | every run-scope input of the manifest (planning JSON, PAMPL, tables, cuts, `.prm`, `.gtopt.conf`, ...) hashes to one of these; path-independent, so the case may move |
| `model_input_hash` | `gtopt_state.json` hashes to one of these (pins the whole merged model, including the output directory, so reruns use the same paths) |
| `options` | dotted key of the resolved options -> scalar (string, number, boolean); an unset option breaks the rule |
| `limits.max_input_files`, `limits.max_input_bytes` | count / total size of the run-scope inputs |
| `allow_test_hooks` | default `false`: any live `GTOPT_TEST_*` variable (hooks compiled in) breaks the rule; the test key override itself is reported as the key source instead |

The manifest is always on with a policy (it is where the result goes).

### 6.4 Enforcement

`integrity_options.policy_file` (CLI `--policy`, signature
`integrity_options.policy_signature`, default `<policy_file>.minisig`).
Unset by default: without a policy nothing changes.  The checks are a
comparison against data the manifest already collects:

| Stage | When | Checks | On failure |
|---|---|---|---|
| `activation` | after the options are final and the solver is resolved (and the case credential is verified), before the JSON dump, the snapshot and the LP build | key, signature, format; expiry, test hooks, integrity (incl. `min_input_verify`), options, binary, inputs read so far (planning JSON, PAMPL, config, `.prm`), `case_signing_keys` | error, manifest status `policy_rejected`, nothing solved |
| plugin load | `SolverRegistry::load_plugin`, before `dlopen` | `plugin_sha256` | plugin refused (a policy violation) |
| `pre_solve` | after the LP build, before any solve | every input read by the build, plugins, solver name, `model_input_hash`, limits | error, manifest status `policy_violation`, nothing solved |
| `final` | at the final manifest write | inputs read during the solve (e.g. SDDP cut / aperture files) | status `policy_violation`, exit code non-zero |

The manifest's `policy` member records `policy_id`, `file`, `sha256`
(of the verified bytes), `signature_file`, `signature_sha256`, `key_id`,
`key_source`, `algorithm`, `trusted_comment`, `verified`,
`test_hooks_compiled`, `result` (`pass` / `violated`), `checked` (the
stages run) and `violations`.

Simplifications, on purpose: a policy violation is always fatal (no
`warn` mode -- an approver tries a draft with
`gtopt_check_fingerprint policy check` against a manifest instead); the
policy is opt-in per run, so it is the **auditor's** check
(`policy check`: the manifest names the approved policy and verified it)
that makes it binding, not gtopt alone -- a runner who omits `--policy`
produces a run without a `policy` member, which the check rejects.  A
mandatory-policy switch in `/etc/gtopt` is a possible follow-up.  The
plugin and binary hashes are taken right before use; a race between the
hash and `dlopen` needs write access to the plugin directory, which the
plugin-location check already refuses for world-writable directories.

### 6.5 Independent verification

```bash
gtopt_check_fingerprint policy verify policy.json --pubkey approver.pub
gtopt_check_fingerprint policy check policy.json \
    --manifest out/gtopt_manifest.json --pubkey approver.pub [--rehash]
gtopt_check_fingerprint policy init --from-manifest ref/gtopt_manifest.json \
    --policy-id ID [--expires-at T] [--pin-model-input] -o policy.json
gtopt_check_fingerprint policy keyid approver.pub
```

`check` verifies the signature with the key given on the command line
(never one from the run directory), requires the manifest's `policy`
member to name the same policy bytes and key id with no violation,
re-evaluates every rule from the manifest (same semantics as gtopt), and
with `--rehash` re-hashes every listed file (`manifest verify`).  `init`
drafts a policy that the reference run satisfies (input, plugin and
binary hashes, solver, fingerprint level).  Exit 0 = pass, 1 = findings
or a bad signature, 2 = unreadable input.

## 7. Case credentials and run certificates

The normative formats, hash inputs and verification algorithm are in the
[Certification specification](certification-spec.md); this section is
the user view.

- **Case credential** `gtopt_case.cred.json`, written by every
  converter next to the planning JSON (unsigned by default, signed with
  `--case-sign-key KEY`; `--author NAME`, `--no-case-credential`), or by
  `gtopt-case certify CASE [--key KEY]`.  It lists the SHA-256 of every
  input file plus who made the case, with which tool and version, from
  which source; optionally the resolved options, the expected LP
  fingerprint (`certify --lp-only` or `--from-manifest`) and the allowed
  boundary-cut files.  `SHA256SUMS` is written next to it.
- **Run certificate** `gtopt_output.cert.json` in the output directory,
  written by gtopt after the run when activated (table below): the
  SHA-256 of every output (hashed while written), the credential ids, the
  input hashes the run already computed, the gtopt version, build-ids and
  (full tier) SHA-256 of the binary and plugins, the solver, the resolved
  options and their hash, the LP fingerprint roots, the status, objective
  and bounds.  Signed when `integrity_options.output_sign_key` /
  `$GTOPT_OUTPUT_SIGN_KEY` names a key (a file, or `fd:N` for an
  inherited descriptor; `run_gtopt --sign-run` passes a private 0600 file
  it deletes after the run); otherwise written unsigned and says so.
  `SHA256SUMS` (+ `.minisig`) next to it.

### 7.1 Activation and cost (one table)

| Check | Default | Turned on by | Cost |
|-------|---------|--------------|------|
| `cut_verify` (cut manifests) | `warn` | always on; `strict` refuses | one hash per cut file |
| `input_verify` (case credential) | `warn` | always on; `strict` refuses a missing, unsigned, untrusted, expired or mismatching credential (exit 2); `off` skips | signature + planning JSON / PAMPL / `.prm` hashes always (cheap) |
| credential data-table hashes | per tier | `security_checks = full`; with `manifest = true` the manifest's hashes are reused (no second read); `light` logs "tables not verified" | one read of every table (`full` only) |
| credential options pin | when pinned | `case.model_options_sha256` set (`certify --from-manifest`) | one JCS hash |
| credential state units | when pinned | credential `state_variables` (written by `certify` / the converters for cases with storage); each loaded cut file's state units are compared with them (`warn` logs, `strict` refuses); an older credential without units is noted | a lookup per cut state |
| policy rules on the credential | off | a signed policy with `integrity.min_input_verify` and / or `case_signing_keys` | none (facts already collected) |
| online LP fingerprint check | when pinned | credential `lp_fingerprint` (`certify --lp-only`); raises `fingerprint_level` to 2 (logged); explicit `fingerprint_level = 0` with `strict` is a configuration error | the level-2 fingerprint at LP build, before the solve |
| `manifest` (run manifest) | off | `integrity_options.manifest = true`, `--manifest`, a signed policy | hashes of every file read |
| `output_cert` (run certificate) | off | explicit `on` / `--output-cert on`; implied by `manifest = true`, `input_verify = strict` or a policy that requires it; an explicit `off` always wins | streaming SHA-256 of the outputs; post-run hashes only in `full` (light: recorded as `skipped`); one Ed25519 signature |
| output signing | unsigned | `output_sign_key` / `$GTOPT_OUTPUT_SIGN_KEY`; `run_gtopt --sign-run` (ephemeral key) | one signature |
| install manifest check | off | `--verify-binary` / `$GTOPT_VERIFY_BINARY=1` (a missing manifest is an error), `run_gtopt --verify-binary`; always under `security_checks = full` (a missing manifest is a warning) | SHA-256 of the binary and every plugin |
| install manifest signing | unsigned | `-DGTOPT_INSTALL_SIGN_KEY=K` / `$GTOPT_INSTALL_SIGN_KEY` at install (`minisign -S`) | one signature per install |
| exported copy provenance | `derived` | `run_gtopt --export-json` of a certified case writes `<export>.derived.json`; `--export-provenance none` skips it | one hash per file + one JSON diff |
| converter credential | on, unsigned | `--case-sign-key` signs; `--no-case-credential` turns it off | one hash per written file |

`security_checks` (`light` for developer builds, `full` otherwise;
`$GTOPT_SECURITY_CHECKS`) decides only the costly whole-file hashes.

### 7.2 Verify with gtopt-case

```bash
gtopt-case verify CASE_DIR|CASE.json|OUT_DIR|PREFIX|EXPORT.json|CUTS.csv [--trust-dir D] [--strict] [--json]
gtopt-case certify CASE.json [--key K] [--update] [--lp-only] [--from-manifest M]
gtopt-case inspect PATH
gtopt-case keygen [NAME]          # ~/.config/gtopt/keys/NAME.{key,pub}
```

`verify` auto-detects what `PATH` is and prints one line, e.g.
`OK: outputs signed by key 0123ABCD...; 41 output(s) verified; inputs
certified by plp2gtopt for Ana (credential verified, key 4567...); gtopt
1.4.0 build-id 9f2c...; run optimal`.  Exit 0 pass, 1 fail, 2 unusable.

### 7.3 Verify without gtopt

Every check has a stock-tool equivalent (Linux, macOS, Windows):

```bash
cd OUT_DIR                                        # or the case directory
minisign -Vm gtopt_output.cert.json -p org.pub    # the certificate is signed by org.pub
minisign -Vm SHA256SUMS -p org.pub                # the checksum list too
sha256sum -c SHA256SUMS                           # every listed file is intact
#   macOS: shasum -a 256 -c SHA256SUMS
sha256sum SHA256SUMS                              # = predicate.outputs.outputs_digest
python3 tools/gtopt_verify_standalone.py OUT_DIR --trust-dir TRUST --strict

cd PREFIX                                         # an installed gtopt
sha256sum -c share/gtopt/install-SHA256SUMS       # binary + plugins intact
minisign -Vm share/gtopt/install-manifest.json -p release.pub
python3 tools/gtopt_verify_standalone.py PREFIX --trust-dir RELEASE_TRUST
```

`tools/gtopt_verify_standalone.py` is a single file (standard library +
PyNaCl or `cryptography`) that implements the whole algorithm of the
specification, including the JCS options hash and the credential link,
without importing gtopt.  CI runs it, gtopt's verifier, `sha256sum` and
(when installed) `minisign` on the published test vectors
(`tools/test_gtopt_verify_standalone.py`); all must agree.

The statements are in-toto Statements v1 but are not wrapped in DSSE, so
`cosign verify-blob-attestation` / `in-toto-verify` do not apply directly;
see the specification, section 10, for why minisign was kept as the one
signature scheme.

### 7.4 Auditor guide

Given an output directory `OUT`, the case directory `CASE` and the
published keys of the organisation in `TRUST/` (section 5.3 of the
specification):

1. `python3 gtopt_verify_standalone.py OUT --case CASE --trust-dir TRUST
   --strict` -- the outputs are the ones the signed run wrote; the
   options hash matches the recorded options; the credential the run used
   is the one in `CASE`.
2. `python3 gtopt_verify_standalone.py CASE --trust-dir TRUST --strict` --
   the inputs are the certified ones, by whom and from what source.
3. Compare `code.gtopt_version`, `binary.sha256`, `plugins[].sha256` with
   the release `SHA256SUMS` / SBOM of that version
   ([Security, Release signing](../security.md#release-signing)).
4. Compare `run.lp_fingerprints` with the credential's `lp_fingerprint`,
   or rebuild: `gtopt_check_fingerprint reproduce` re-runs the case and
   compares the LP exactly and the results within tolerance.

What this proves: the files are the ones the signer certified, and the
links between inputs, options, LP, code and outputs hold.  What it does
**not** prove:

- that the host was honest -- a compromised host (or a malicious signer
  with a trusted key) can run anything and sign it;
- that a different solver run gives the same numbers -- solvers are not
  bit-reproducible across versions or thread counts; use `reproduce`
  with its tolerance;
- who signed, for run-key (ephemeral) signatures -- only a long-term key
  in `TRUST/` identifies the signer;
- anything about files not listed (a file in `OUT` that is neither a
  subject nor `skipped` was added later).
