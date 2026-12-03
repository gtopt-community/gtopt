# gtopt certification specification

Version: **1** (`format_version: 1` in every file it defines).
Status: normative.  Implemented by gtopt (C++: `source/case_credential.cpp`,
`source/output_cert.cpp`, `source/attestation.cpp`), the converters and
`gtopt-case` (Python: `scripts/gtopt_shared/case_credential.py`,
`scripts/gtopt_check_fingerprint/_case.py`), and the independent reference
verifier `tools/gtopt_verify_standalone.py`.

This document is enough to write a verifier without reading gtopt.  The
words MUST, MUST NOT, SHOULD and MAY are used as in RFC 2119.

## 1. Purpose and scope

Two signed statements tie a gtopt result to what produced it:

| File | Written by | Says |
|------|-----------|------|
| `gtopt_case.cred.json` (case credential) | converters, `gtopt-case certify` | these input files, with these hashes, are the case; made by this tool and author from this source; optionally: these options, this LP fingerprint, these cut files |
| `gtopt_output.cert.json` (run certificate) | gtopt, after a run | these output files, with these hashes, came from a run of this code (version, binary and plugin hashes, solver) on these inputs (credential id, input hashes) with these options and this LP, ending in this status / objective |
| `<prefix>/share/gtopt/install-manifest.json` (install manifest) | `cmake --install` | these installed binary and plugin files, with these hashes and build-ids, are gtopt version V as installed |
| `<export>.derived.json` (derived input) | `run_gtopt --export-json` | this rewritten planning JSON is the certified planning JSON P (credential C) with only these run-environment members changed, or it is NOT certified, for this reason |

Each one comes with:

- `<file>.minisig`: a detached minisign signature (optional; section 5);
- `SHA256SUMS` in the same directory: the GNU coreutils checksum list of
  the statement's subjects, so `sha256sum -c` checks the files without
  any gtopt code; `SHA256SUMS.minisig` when the statement is signed.

Out of scope: the cut-file manifest (`gtopt-cuts-payload/1`,
[Cut auditing](../cut-auditing.md)), whose format is frozen, and the
signed run policy ([Run integrity, section 6](integrity.md)).  A
verifier MAY check them as well; `gtopt-case verify` does for cut files.

## 2. Common conventions

- **Encoding.** Files are UTF-8 JSON (RFC 8259) without a byte-order mark.
  A verifier MUST reject a file that is not a JSON object.
- **Signed bytes.** The signature covers the exact bytes of the file.
  Writers SHOULD pretty-print (2-space indent, one trailing newline) for
  human review; a verifier MUST NOT re-serialize before checking the
  signature or computing an id.
- **Id.** The id of a statement (`case_credential_id`, certificate id) is
  the lower-case hex SHA-256 of its exact bytes.
- **Hashes.** Every `sha256` value is 64 lower-case hex digits.
- **Paths.** Subject names and every `path` member are relative to the
  directory holding the statement, `/`-separated, and MUST NOT be empty,
  start with `/`, contain `\`, a newline or carriage return, an empty
  component (`a//b`) or a `..` component.  A verifier MUST reject (as an
  integrity failure) a subject whose name breaks this rule, before
  opening anything.  Absolute paths never appear: statements are
  portable between machines.
- **Times.** UTC, `YYYY-MM-DDTHH:MM:SSZ`.  Compared as strings.
- **Unknown members.** A verifier MUST ignore members it does not know
  (forward compatibility within a format version).

### 2.1 `SHA256SUMS` text and the digests

Given the subject list, the **sums text** is the concatenation, sorted by
the UTF-8 bytes of the name (byte-wise, unsigned), of one line per subject:

```text
<sha256 hex>  <name>\n
```

(two spaces, i.e. `sha256sum` text mode).  `inputs_digest` (credential)
and `outputs_digest` (certificate) are the SHA-256 of the sums text.  The
`SHA256SUMS` file written next to the statement contains exactly the sums
text, so `sha256sum SHA256SUMS` prints the digest and
`sha256sum -c SHA256SUMS` checks every file.

### 2.2 Canonical JSON (RFC 8785)

Where a JSON value is hashed (`options_sha256`, `model_options_sha256`), the input to SHA-256 is
its RFC 8785 JSON Canonicalization Scheme (JCS) form:

- no insignificant whitespace;
- object members sorted by the UTF-16 code units of their names;
  duplicate names are an error;
- strings: `"` and `\` escaped, `\b \t \n \f \r` as two-character escapes,
  other code points below U+0020 as `\u00xx` (lower-case hex), all others
  as literal UTF-8;
- numbers: IEEE-754 doubles printed as ECMAScript
  `Number.prototype.toString` (e.g. `1000`, `0.1`, `1e+21`, `1e-7`,
  `0.000001`); integers outside +-2^53 lose precision as in JavaScript;
- `true`, `false`, `null` as is.

Reference implementations: `gtopt::attestation::jcs_canonicalize`
(C++), `gtopt_shared.jcs` and `jcs()` in the standalone verifier (Python).

### 2.3 Model options

`case.model_options_sha256` pins the planning options that define the
model, not the ones that only describe where and how a run executes.  Its
input is the JCS form (2.2) of the resolved planning options with these
members removed (dotted paths from the root object; matched through
nested objects only, never inside arrays):

| Member | Why it is left out |
|--------|--------------------|
| `input_directory`, `output_directory`, `log_directory` | host paths; gtopt resolves relative ones against the planning JSON's directory |
| `output_compression`, `lp_compression` | file encoding only |
| `solver_options.threads` | parallelism, not the model |
| `integrity_options` | the verification and signing setup itself |

Every other member, including solver tolerances and method options,
is pinned.  A run may therefore change the removed members (`--set`,
`run_gtopt -C/-t`, `--sign-run`) without breaking the pin, and the run
certificate still records the complete resolved options in
`run.options`.  Reference implementations:
`gtopt::attestation::jcs_model_options` (C++) and
`gtopt_shared.jcs.model_options` (Python).

## 3. in-toto Statement envelope

Both files are in-toto Statement v1 documents:

```json
{
  "_type": "https://in-toto.io/Statement/v1",
  "subject": [{"name": "<path>", "digest": {"sha256": "<hex>"}}, ...],
  "predicateType": "<URI below>",
  "predicate": { "format": "...", "format_version": 1, ... }
}
```

| Statement | `predicateType` | `predicate.format` |
|-----------|-----------------|--------------------|
| case credential | `https://github.com/gtopt-community/gtopt/blob/master/docs/design/certification-spec.md#case-credential-v1` | `gtopt-case-credential` |
| run certificate | `https://github.com/gtopt-community/gtopt/blob/master/docs/design/certification-spec.md#run-certificate-v1` | `gtopt-output-certificate` |

Subjects are sorted by name (UTF-8 bytes); names are unique.  A verifier
MUST reject a document whose `_type`, `predicateType` or `format` differ,
or whose `format_version` is not an integer it supports (section 9).

The statement is signed directly with minisign, not wrapped in a DSSE
envelope (rationale in section 10).

## 4. Formats

<a id="case-credential-v1"></a>

### 4.1 Case credential (`case-credential-v1`)

Subjects: every input file of the case -- the planning JSON(s), every file
under the input directory, `solvers/*.prm`, and every file a string of the
planning names (PAMPL, system files, boundary cuts) -- relative to the
directory of the credential (the case root).

`predicate` members:

| Member | Type | Meaning |
|--------|------|---------|
| `format`, `format_version` | string, int | `gtopt-case-credential`, `1` |
| `status` | string | `uncertified` (written unsigned) or `certified` (signed) |
| `certification` | `{level, key_id}` | `converter`, `reviewed`, ...; minisign key id of the signer (informative: the signature is authoritative) |
| `producer` | `{tool, version, git_sha, created_at, author[, edited_by, edited_at]}` | who made the case and with what; `edited_*` after a reviewed `--update` |
| `source` | `{description, source_hash}` | the source data (e.g. "PLP case X"); `source_hash` = SHA-256 of the sorted `name NUL sha256 LF` lines of the source files (informative) |
| `case` | `{name, planning_files[], model_options_sha256}` | `model_options_sha256`: when not empty, the SHA-256 of the model options (2.3) a run must have (gtopt checks it) |
| `expires_at` | time or `""` | after it the credential is void |
| `inputs` | `[{path, role, size}]` | one per subject, same names; `role` in `planning_json`, `system_file`, `pampl`, `solver_param_file`, `input_table`, `boundary_cuts`, `fingerprint_reference`, `data_file` |
| `inputs_digest` | sha256 | SHA-256 of the sums text of `subject` (2.1) |
| `sums_file` | string | `SHA256SUMS` |
| `lp_fingerprint` | `{level, cells[]}` | optional expected LP fingerprint per (scene, phase): `{scene_uid, phase_uid, structural, values_exact, values_rounded, flat, classes{Class: sha256}, reference}` ([Run integrity, section 3](integrity.md)) |
| `cuts` | `[{cut_manifest_id, payload_sha256, path}]` | when not empty, the only boundary-cut files a run may load |
| `state_variables` | `[{class, name, uid, attribute, unit}]` | optional: the units of the case's state variables (`attribute` `efin`; `unit` a symbol of the strict unit catalog, e.g. `hm3` for a `Reservoir` / `VolumeRight`, `MWh` for a `Battery`, or `unknown`); every cut file a run loads must give a pinned state in that unit.  Written by `gtopt-case certify` and the converters when the case has storage (`certify --no-state-units` leaves it out); absent in older credentials, which still verify |

Roles `planning_json`, `system_file`, `pampl` and `solver_param_file` are
the **cheap** roles (small text files, hashed in every gtopt security
tier); the others are data tables.

<a id="run-certificate-v1"></a>

### 4.2 Run certificate (`run-certificate-v1`)

Subjects: every regular file of the output directory whose hash is
recorded, relative to it, except the certificate, `SHA256SUMS` and their
`.minisig` files.

`predicate` members:

| Member | Meaning |
|--------|---------|
| `format`, `format_version` | `gtopt-output-certificate`, `1` |
| `created_at` | time the certificate was written |
| `signer` | `{signed, key_id, public_key, note}`: `public_key` is the base64 line of the minisign public key that signed it (section 6.2) |
| `inputs` | `case_credential_id` (ids of the credentials read, `,`-joined), `credential_mode` (`off`/`warn`/`strict`), `case_credentials[]` (per credential: id, `path` relative to the case root, `signature` state at run time, `key_id`, `trusted`, `tool`, `version`, `author`, `created_at`, `source`, `source_hash`, `inputs_digest`, `files[] {role, path, sha256}`), `manifest_inputs_digest` and `files[] {role, path, sha256}` from the run manifest when it was on (paths relative to the case root) |
| `code` | `gtopt_version`, `git_revision`, `build_tag`, `binary {name, build_id, sha256}`, `plugins[] {name, build_id, sha256}`, `solver {name, version}`; `build_id` is the GNU build-id (Linux), `sha256` is filled in the `full` tier |
| `run` | `manifest_id`, `status` (`optimal`, `partial`, `infeasible`, `case_credential_violation`, ...), `method`, `solver_status {status, lower_bound, upper_bound, gap, iterations, ...}`, `solution[]` (rows of `solution.csv`: scene, phase, status, objective), `lp_fingerprints[] {scene_uid, phase_uid, structural, values_exact}`, `options` (resolved options, JCS form), `options_sha256` (SHA-256 of the JCS form of `options`) |
| `outputs` | `tier` (`light`/`full`), `sums_file`, `outputs_digest` (2.1), `skipped[]` (paths not hashed: large files in the light tier, and the run's own `*.log` files under its log directory, which are still being written when the certificate is made), `unlisted_unsafe_names[]` (files whose names cannot be listed, 2), `files[] {path, size, hash}` where `hash` says how it was obtained: `streamed` (while written), `post` (after the run), `small` (control file) |

A file present in the output directory but neither a subject nor in
`skipped` was added after the certificate was written.

### 4.3 Install manifest

`<prefix>/<datadir>/gtopt/install-manifest.json`, written by the install
step (`cmake_local/WriteInstallManifest.cmake`).  An in-toto Statement
(section 3) whose `predicateType` is the SLSA provenance v1 URI
`https://slsa.dev/provenance/v1`; the gtopt format and version sit in
`buildDefinition.internalParameters`, since the SLSA schema owns the
predicate's top level.

Subjects: the installed executable (`bin/gtopt`) and every solver plugin
(`lib/gtopt/plugins/libgtopt_*.so`), relative to the install **prefix**
(not to the manifest's directory).

| Member | Meaning |
|--------|---------|
| `buildDefinition.buildType` | `<this spec>#install-v1` |
| `buildDefinition.externalParameters.version` | gtopt version (`gtopt --version`) |
| `buildDefinition.internalParameters` | `format` = `gtopt-install-manifest`, `format_version` = `1`, `prefix_relpath` (manifest directory -> prefix, e.g. `../..`), `binary` (subject name of the executable), `sums_file` (`install-SHA256SUMS`), `build_ids {subject name: GNU build-id}`, `build` (below) |
| `buildDefinition.internalParameters.build` | `compiler` (`<CMAKE_CXX_COMPILER_ID> <version>`), `build_type`, `cxx_flags` (`CMAKE_CXX_FLAGS` + the build type's flags), `system` (`<OS>-<CPU>`), `needed {subject name: [DT_NEEDED sonames]}` |
| `buildDefinition.resolvedDependencies` | build provenance (below); may be empty (older manifests) |
| `runDetails.builder` | `id` = `<this spec>#cmake-install`, `version.cmake` |
| `runDetails.metadata.finishedOn` | install time (UTC) |

**Build provenance**: SLSA `ResourceDescriptor`s, computed at
configure / install time (`cmake_local/Provenance.cmake`,
`WriteInstallManifest.cmake`); no verifier step depends on them, they
are recorded so an auditor can rebuild and compare.

- `gtopt-source` (first): `uri` (`git+https://github.com/gtopt-community/gtopt`,
  overridable), `digest.sha256` = the **source-tree digest**
  `gtopt-source-tree-v1`: SHA-256 of the sums text (2.1) of every regular
  file (symlinks skipped) under the roots in `annotations.source_roots`
  (`CMakeLists.txt`, `all`, `cmake`, `cmake_local`, `include`,
  `plugins`, `source`, `standalone`, those that exist), paths relative to
  the source directory; in a git checkout also `digest.gitCommit`,
  `digest.gitTree` and `annotations.git_describe`, `git_dirty`
  (tracked files differ from `HEAD`) and `git_diff_sha256` (SHA-256 of
  `git diff HEAD --binary` when dirty).  Reproduce the tree digest with

  ```bash
  cd SRC && find CMakeLists.txt all cmake cmake_local include plugins \
      source standalone -type f -print0 | LC_ALL=C sort -z \
      | xargs -0 sha256sum | sha256sum
  ```

  The digest is taken from the source tree at install time; a tree edited
  between build and install records the edited state.  The git tree hash
  is used instead of `git archive | sha256sum`, whose tar bytes depend on
  the git version.
- one entry per dependency recorded at configure time (CPM source
  packages, Arrow / Parquet, Boost, zlib, zstd, lz4, snappy, libsodium,
  the solver libraries): `name`, `uri` = purl `pkg:generic/<name>@<version>`,
  `annotations.version`, and `digest.gitCommit` for a CPM git checkout.

`gtopt --verify-binary` logs the source commit; `gtopt-case verify
PREFIX` adds it to its verdict and `gtopt-case inspect PREFIX` prints the
whole provenance.

`install-SHA256SUMS` next to it holds the sums text (2.1) of the
subjects, so `cd <prefix> && sha256sum -c share/gtopt/install-SHA256SUMS`
checks the files.  With a release key both files have a `.minisig`.

Verification (gtopt `--verify-binary`, the `full` tier, `run_gtopt
--verify-binary`, `gtopt-case verify <prefix>`, the standalone
verifier): steps 1-3 of section 6 with the prefix as the base directory;
the sums file's SHA-256 MUST equal the SHA-256 of the sums text of
`subject`; gtopt additionally requires that the running executable is
`<prefix>/<binary>`.  Release keys live in their own trust directory
(`$GTOPT_RELEASE_TRUST_DIR`, default `/etc/gtopt/release_keys.d`).

### 4.4 Derived input (`derived-input-v1`)

`run_gtopt --export-json FILE` writes a rewritten copy of the planning
JSON (sanitizer fixes, `-C` / `-t`, absolute directories).  Its bytes
differ from the certified planning JSON, so the case credential does not
cover it.  When the source case has a credential, run_gtopt also writes
`<stem>.derived.json` next to `FILE` (`--export-provenance derived`, the
default; `none` writes only the copy, as before).  An in-toto Statement
(section 3) with `predicateType` `<this spec>#derived-input-v1`, one
subject (the copy, by file name) and no signature: every claim in it is
recomputed by the verifier, so its trust comes only from the source
credential.

| Member | Meaning |
|--------|---------|
| `format` / `format_version` | `gtopt-derived-input` / `1` |
| `certified` | `true` when the copy keeps the certification (rules below) |
| `reason` | why it does not (empty when `certified`) |
| `source.planning_json` | `{path, digest.sha256}` of the source planning JSON |
| `source.case_credential` | `{path, digest.sha256}` of its credential (= the credential id) |
| `transformation` | `name` (`run_gtopt.sanitize_json`), `parameters` (`output_compression`, `threads`), `changed_members` |
| `producer` | `tool`, `version`, `created_at` |

Paths are relative to the statement's directory, so a copy and its case
can move together.  `changed_members` is the sorted list of dotted paths
of the JSON members that differ: objects are compared member by member,
a member present on one side only is listed by its leaves, and arrays
and scalars are compared whole (a type change, `1` vs `true`, is a
change).

The copy is `certified` when:

1. every changed member is `options.<m>` or below it, `m` one of the
   run-environment members of section 2.3 (so the model-options pin is
   the same), and
2. it resolves to the same set of input files as the source (input
   directory, `solvers/*.prm`, referenced files; the planning JSON itself
   left out).  A copy in another directory with a relative
   `input_directory` reaches other data and is not certified.

Verification (`gtopt-case verify FILE` or `.derived.json`):

1. The copy hashes to the subject digest; otherwise **FAIL** (edited
   after the export).
2. `certified: false`: the verdict is **UNCERTIFIED** (exit 1, no
   problems listed); the copy is intact but carries no certification.
3. The source planning JSON and the credential hash to the recorded
   digests; the credential verifies (section 6); its `subject` lists the
   source planning JSON with that hash.
4. The recomputed changed-member set equals `changed_members` and both
   rules above hold.

`integrity_ok` = steps 1, 3 and 4 pass and the credential is
`integrity_ok`; `trusted` = also the credential is `trusted`.  gtopt
itself does not follow the chain: `input_verify = strict` needs the
original case, which `run_gtopt` passes unchanged (section 6.1).  The
standalone verifier does not implement this kind (version 1).

## 5. Signatures and keys

### 5.1 Scheme

minisign (<https://jedisct1.github.io/minisign/>), Ed25519:

- public key file: `untrusted comment: ...` line, then base64 of
  `"Ed" || key_id[8] || public_key[32]`;
- signature file (4 lines): `untrusted comment: ...`, base64 of
  `alg[2] || key_id[8] || sig[64]`, `trusted comment: <text>`, base64 of
  the 64-byte global signature;
- `alg = "ED"`: `sig = Ed25519(BLAKE2b-512(file bytes))` (writers MUST use
  this); `alg = "Ed"`: `sig = Ed25519(file bytes)` (verifiers MUST accept);
- global signature = `Ed25519(sig || trusted comment bytes)`; a verifier
  MUST check it;
- the trusted comment written by gtopt is
  `timestamp:<unix seconds>\tfile:<file name>\thashed`.

The **key id** is the 8 bytes of the key file; it is printed as 16
upper-case hex digits of the little-endian 64-bit integer (as `minisign`
prints it).

### 5.2 Trust directory

A verifier is given a trust directory:

- every `*.pub` file in it is a trusted public key (minisign format);
- `revoked.list` (optional): one `KEYID [date] [reason]` per line, `#`
  comments.  A signature by a listed key MUST NOT be accepted as trusted,
  whatever its timestamp (a compromised key can back-date).

Defaults in gtopt: cases `integrity_options.case_trust_dir`,
`$GTOPT_CASE_TRUST_DIR`, `/etc/gtopt/case_keys.d`; outputs
`$GTOPT_OUTPUT_TRUST_DIR`, `/etc/gtopt/output_keys.d`.  They are separate
from the cut-key directory on purpose: a key trusted to vouch for cuts
does not automatically vouch for cases or results.

### 5.3 Publishing keys (key transparency without a service)

An organisation that signs cases or results SHOULD publish, in a
version-controlled place its auditors already trust (its own website,
a signed git repository, a regulator's register):

- each public key file, its key id, the SHA-256 of the `.pub` file
  (fingerprint), the holder (role, not necessarily a person), and the
  validity period;
- `revoked.list`, append-only, with the date and reason of every
  revocation.

Auditors copy those files into their trust directory.  Rotation = publish
the new key, keep the old one until its signed material is no longer
relied upon, then list it in `revoked.list` if it was compromised.

## 6. Verification algorithm

Input: the statement path, a trust directory, the verification time
`now`.  Output: `integrity_ok` and `trusted` (and the list of problems).

1. Read the file bytes `B`; parse JSON; check `_type`, `predicateType`,
   `predicate.format`, `format_version` (section 3).  Failure: unusable
   input (exit 2), no verdict.
2. **Signature.** If `<file>.minisig` is absent: `signed = false`.
   Otherwise parse it; failure = **broken**.  Let `k` be its key id.
   - `k` in `revoked.list`: not trusted, not broken.
   - `k` among the trusted keys: verify (5.1); failure = **broken**,
     success = **trusted signer**.
   - otherwise, certificate only (6.2): if `signer.public_key` decodes to
     a key with id `k`, verify with it; failure = **broken**, success =
     **run key** (integrity since signing; signer unidentified).
   - otherwise: not trusted, not broken.
3. **Subjects.** Names unique and safe (section 2).  Re-hash each file
   under the statement's directory; a missing file or a different hash is
   a problem.
4. **Digest.** Recompute the sums text of `subject`; its SHA-256 MUST equal
   `inputs_digest` / `outputs_digest`.  When `SHA256SUMS` exists next to
   the statement, its SHA-256 MUST equal the digest too.
5. **Credential only.** The `path` set of `predicate.inputs` MUST equal the
   subject names; when `expires_at` is set, `now` MUST NOT be after it.
6. **Certificate only.** When `run.options` is an object,
   `SHA-256(JCS(run.options))` MUST equal `run.options_sha256`; when
   `signer.key_id` is set and the file is signed, it MUST equal `k`; for
   each `inputs.case_credentials[i]` whose `path` exists under the case
   root (by default the parent of the output directory), the SHA-256 of
   that file MUST equal its `case_credential_id`.
7. **Verdict.** `integrity_ok` = no problem in steps 3-6 and the signature
   not broken.  `trusted` = `integrity_ok` and a trusted signer.

`gtopt-case verify --strict` and `gtopt_verify_standalone.py --strict`
pass only when `trusted`; without `--strict` they pass when
`integrity_ok`.  Exit codes: 0 pass, 1 fail, 2 unusable input.

### 6.1 What gtopt checks at run time

`integrity_options.input_verify` (`off` / `warn` default / `strict`)
applies steps 1-5 to the credential next to each planning file before the
LP is built, then:

- `case.model_options_sha256` against the resolved model options (2.3);
- `lp_fingerprint` cells against the LP actually built, before the solve
  (a mismatch names the class and element uid);
- `cuts` against every boundary-cut file loaded;
- `state_variables` against the state table of the manifest of every cut
  file loaded (boundary and hot-start cuts): a state the credential pins
  (same name and attribute; same class when both name one) in another
  unit is a mismatch.  A credential without `state_variables`, a cut file
  without a manifest or a state without a unit is only noted;
- in the `light` security tier the data tables are not re-hashed in step 3
  (the cheap roles always are); with the run manifest on, the manifest's
  hashes of the files the run actually read are compared instead.

`warn` logs and continues; `strict` stops with exit 2.

### 6.2 Ephemeral run keys vs long-term keys

`run_gtopt --sign-run` signs each certificate with a fresh key made for
that run and embeds its public key in `signer.public_key`.  This proves
the outputs have not changed since the certificate was signed (by whoever
held the key, i.e. that run), which catches later edits and transmission
errors.  It does **not** identify the signer: anyone can make a key and
sign a forged certificate.  **Non-repudiation needs a long-term key**
whose public half the auditor obtained independently (section 5.3) -- a
certificate signed with such a key verifies as *trusted*.

## 7. Audit chain

From an output directory alone (plus the case directory and the trust
directory), every question has a verifiable answer:

| Question | Where | Checked by |
|----------|-------|-----------|
| what outputs | `subject`, `SHA256SUMS` | steps 3-4, `sha256sum -c` |
| when, by which key | `.minisig` trusted comment, `signer.key_id` | step 2, `minisign -V` |
| what options | `run.options`, `run.options_sha256` | step 6 |
| what LP | `run.lp_fingerprints` (roots) | compare with the credential's `lp_fingerprint` or a re-build (`gtopt_check_fingerprint`) |
| what code | `code` (version, git revision, build-ids, binary/plugin SHA-256 in `full`) | compare with the install manifest (4.3) of that host, or the release `SHA256SUMS` / SBOM of that version |
| what inputs | `inputs.case_credentials[].case_credential_id` -> the credential, then its subjects | step 6, then steps 1-5 on the credential |
| who made the inputs | credential `producer`, `source`, `certification` + its signature | steps 1-5 |

## 8. Test vectors

`test/fixtures/certification/` (generated by
`tools/make_certification_vectors.py`, byte-for-byte reproducible):

- `keys/*.key` -- **TEST-ONLY secret keys** derived from public seeds; they
  protect nothing and MUST NOT be trusted anywhere else;
- `trust/` -- `org.pub`, `revoked.pub` and a `revoked.list` revoking the
  latter;
- `vectors/<name>/` -- a case (`case_*`), a case with an `output/`
  directory (`output_*`) or an install prefix (`install_*`; the trust
  dir doubles as the release trust dir);
- `expected.json` -- for each vector: `kind`, `integrity_ok`, `trusted`,
  and a description, at `now = 2026-12-01T00:00:00Z` with `trust/`.

A conforming verifier MUST reach the expected `integrity_ok` and
`trusted` for every vector.  CI checks the standalone verifier, gtopt's
Python verifier and, when installed, `sha256sum` and `minisign`.

## 9. Versioning and compatibility

- `format_version` is bumped for any change a version-1 verifier would
  misjudge: a new required check, a changed hash input, a changed meaning.
  A verifier MUST refuse a version it does not know.
- Adding optional members does not bump the version; verifiers ignore
  unknown members.
- The `predicateType` URI ends in `-v<N>`, `N` = `format_version`.
- gtopt reads every version up to its own; writers always write the
  newest.

## 10. Design choices

- **minisign directly on the statement, no DSSE envelope.**  The design
  requirement is that a third party verifies with off-the-shelf tools and
  without network services.  minisign is a single static binary
  (Linux, macOS, Windows, BSD), and the same scheme already signs gtopt
  releases, run policies and cut files; `minisign -Vm FILE -p KEY.pub`
  checks any gtopt statement.  A DSSE envelope would add a second
  signature format and a second key format (cosign's PEM keys) for the
  same guarantee.  The statement body is a plain in-toto Statement v1, so
  wrapping it in DSSE later (e.g. for `cosign verify-blob-attestation`)
  is mechanical; that is not done by default.
- **No transparency log by default.**  Sigstore keyless signing publishes
  identities and hashes in a public log; case data can be private.  Only
  offline key-based signing is implemented.
- **Plain SHA-256 + `SHA256SUMS`.**  Checkable with `sha256sum`, `shasum
  -a 256` (macOS) or `Get-FileHash` (Windows) alone.
