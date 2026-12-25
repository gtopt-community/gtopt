# Cut auditing: signed, traceable Benders cut files

Boundary cuts (the future-cost function a run adds after its last phase)
often come from another run: a longer gtopt SDDP study, an earlier cascade
level, or a PLP run converted by `plp2gtopt`.  A cut file is therefore an
input with a provenance.  gtopt records it next to the file, can sign it,
checks it on load, and adapts it to the case that uses it.

A cut file stays a plain text CSV.  Two sidecars travel with it:

| File | Content |
|------|---------|
| `<cuts>.csv` | the cuts: `[phase,][iteration,]scene,rhs,<state>...` |
| `<cuts>.csv.manifest.json` | provenance, units, state identity, payload hash, lineage |
| `<cuts>.csv.manifest.json.minisig` | minisign (Ed25519) signature of the manifest |

The signature covers the manifest, and the manifest holds the hash of the
cuts, so one signature certifies both.

Every row has exactly as many fields as the header, and `rhs` and every
coefficient must be a number: a short or long row, or an empty number
field, is an error (it is never read as 0).  Only the `phase`,
`iteration` and `scene` cells may be empty.  Names with commas or quotes
are quoted (standard CSV, read and written by Arrow / Python `csv`).

## Cut form and units

Each row is the cut `alpha >= rhs + sum_i coef_i * x_i`, with physical
coefficients:

- `rhs` is in the objective currency (`units.currency`, default `USD`),
  with `scale_objective` undone.
- each `coef_i` is in currency per state unit (for example `USD/hm3` for
  a reservoir volume, `USD/MWh` for a battery state of charge).
- `-coef_i` is the marginal value of state `i`.

Every number carries `{"unit": ..., "scale": ...}` in the manifest, with
physical = stored x scale.  Units come from gtopt's strict SI catalog
(`share/gtopt/units_catalog.json`): case-sensitive symbols, so `KWh` is
refused.  Conversions within one dimension
(`USD` / `kUSD` / `MUSD`, `hm3` / `Mm3` / `CMD`, `MWh` / `GWh`) are
applied automatically.  A splice between incompatible dimensions is
refused.

## The manifest

`format = "gtopt-cuts-manifest"`, `format_version = 1`.  Members:

- **`origin`**: `gtopt`, `plp`, `plexos` or `transform`.
- **`status`**: one of
  - `uncertified`: written, not signed;
  - `imported`: signed after the compatibility checks;
  - `validated`: signed after the costly lower-bound check.
- **`certification`**: the level and the id of the signing key.
- **`payload`**: the file name, the canonicalization id, the
  `canonical_sha256` of the cuts, the `file_sha256` of the bytes as
  written, and the cut count.
- **`producer`**: the tool, version, git sha, run id (the run manifest
  id), creation time and method.
- **`case`**: the case name, the case hash (the run manifest's input
  hash), and the planning and options SHA-256.
- **`horizon`**: time origin, start date, hours / years, stage and phase
  counts, and per phase its uid, stages, start and end hours,
  `discount_factor_end` and `discount_factor_last`.
  - `discount_factor_end` is the present-value factor that the cost after
    the phase end carries in the source run: the annual factor at the end
    times the stage `discount_factor` override of the first stage after
    the phase.  At the horizon end it uses the override of the phase's
    last stage.  A hot start compares it with a non-last target phase.
  - `discount_factor_last` is the same annual factor times the override
    of the phase's OWN last stage: the rule a target applies at its
    horizon end.  For the last phase both factors are equal.
  - When the target is the source run **truncated at a phase boundary**
    (every target phase is a source phase with the same uid, end time and
    `discount_factor_last`, no PV offset), a boundary splice, and a hot
    start into the target's last phase, compare against
    `discount_factor_last`.  The cuts then load with a shift of exactly
    1.  Any other target (another rate, other overrides, an offset) uses
    `discount_factor_end`, the factor the source applied to the first
    cost after the phase (e.g. a PLP-style source into a rate-based
    target).
  - Manifests written before 1.4.0 have no `discount_factor_last`; a
    target then matches on the phase times alone.  For the source's last
    phase (every plp2gtopt boundary file) `discount_factor_end` is the
    same factor.  For an earlier phase gtopt uses `discount_factor_end`
    and warns: the shift may be off by the ratio of the two stage
    overrides.  Regenerate the cuts or set `cut_scale` then.
- **`representative`**: the phase and hours the cuts belong to, and
  `cost_to_go_to_source_end` (whether the cuts value the cost up to the
  source horizon end).
- **`discount`**:
  - the annual rate;
  - the convention (`stage_start_annual_compound`: `df(t) = (1+r)^(-t/8760)`
    at the stage start);
  - the PV reference (the simulation start);
  - whether stage discount overrides were present
    (`stage_discount_overrides`; with them a splice takes the source
    factor from the phase table, see below);
  - `probability_folded` (whether a per-scene alpha carries the scene
    probability).
- **`units`**:
  - the currency;
  - the rhs unit and scale;
  - `scale_objective`;
  - the cut form.
- **`states`**: one entry per CSV state column, holding:
  - the header;
  - class, element name, uid and attribute (`efin`, `sini`, ...);
  - the state unit and scale, and the coefficient unit and scale;
  - a meaning text with the sign convention;
  - the source variable (for imports);
  - per phase, the LP column name exactly as gtopt writes it, and the LP
    scale.
- **`scenarios`**: the cut sharing, the layout, and the scene uids with
  their probabilities.
- **`lineage`**: the manifest SHA-256 and role (`boundary`, `parent`,
  `hot_start`) of every cut file the producing run loaded.
- **`transform`**: the parent manifest hash and the operations applied.
- **`source`**: for imports, the SHA-256 of every source file and where
  each value came from.

### Canonical payload hash

The hash covers the cuts, not their formatting.  The canonical text
(`gtopt-cuts-payload/1`) is built as follows:

1. The first line is `gtopt-cuts-payload/1`.
2. The second line is `states`, then the state headers sorted bytewise,
   all tab-separated.
3. Then one line per cut, `phase<TAB>scene<TAB>iteration<TAB>rhs<TAB>coefs...`.
   The coefficients follow the sorted state order, `-` marks an absent
   integer, and numbers use `%.17g` with `-0` written as `0`.
4. The cut lines are sorted bytewise.

`canonical_sha256` is the SHA-256 of that text (UTF-8, `\n` line ends).
Reordering the columns or the rows, or reformatting the numbers, keeps
the hash; changing any value changes it.  C++ (`gtopt::cuts`) and Python
(`gtopt_cuts`) share fixtures (`test/fixtures/cuts/expected.json`) that
pin both implementations to the same bytes.

### Stable identity (for case credentials)

A cut file is identified by two hashes:

- `cut_manifest_id`: the SHA-256 of the manifest bytes.  Lineage entries
  record it as `manifest_sha256`.
- `payload_sha256`: the canonical payload hash
  (`payload.canonical_sha256`).

Both are frozen for `gtopt-cuts-manifest` v1 and `gtopt-cuts-payload/1`.
A change to either format gets a new version id and never reinterprets
an old one.  They are exposed by:

- C++: `gtopt::cuts::verify_cut_file(...)`, as `.manifest_sha256` and
  `.payload_sha256` (`include/gtopt/cut_audit.hpp`), and
  `gtopt::cuts::payload_sha256(table)`.
- Python: `gtopt_cuts.verify.verify_cut_file(...)`, with the same two
  attributes, and `gtopt_cuts.canonical.payload_sha256(table)`.

## Writing audited cuts

- **gtopt SDDP**: `integrity_options.cut_text_output = true` writes
  `<cuts>.csv` and its manifest next to the Parquet cut file.  The file
  holds the optimality cuts of every phase with a `phase` column.  The
  run manifest (`gtopt_manifest.json`) gets a `cut_audit` member listing
  every cut file read and written, with hashes, verification results and
  the transforms applied.
- **plp2gtopt** writes `boundary_cuts.csv.manifest.json` for the
  converted PLP planes with `origin = plp`.  The manifest records:
  - the SHA-256 of `plpplem1/2.dat` (or `plpplaem1/2.dat`), `plpeta.dat`,
    `plpemb.dat`, `plpcnfce.dat` and the other inputs found;
  - the horizon and the phase table of the generated case;
  - the discount: the `--discount-rate` (`source.discount_rate_from`
    names where the rate came from).  PLP keeps its discount in the stage
    `discount_factor = 1/FactTasa` and discounts its planes with the
    last stage's factor, so the phase table records that factor and
    `stage_discount_overrides` is set.  plexos2gtopt writes the same rate
    and phase metadata from its generated case;
  - the `$/dam3 -> USD/hm3` gradient conversion;
  - the PLP embalse behind each column.

  Options:

  | Option | Effect |
  |--------|--------|
  | `--cut-sign-key KEY` | sign the manifest (`imported`) |
  | `--cut-validate TAIL_CASE` | run the lower-bound check first (`validated`) |
  | `--no-cut-manifest` | skip the manifest |

  Without a key the file is written `uncertified`, with a warning.
  `--cut-format parquet` (plp2gtopt and plexos2gtopt) also writes
  `boundary_cuts.parquet` with the manifest and signature embedded, and
  points the FutureCost element at it.

## Verifying on load

`integrity_options.cut_verify` sets the policy:

| Value | Behaviour |
|-------|-----------|
| `off` | no check |
| `warn` (default) | recompute the payload hash, check the signature, log any problem, load anyway |
| `strict` | refuse a file without a manifest, a payload hash mismatch, a missing or bad signature, or a key that is not trusted |

Trusted public keys are minisign `.pub` files in
`--set integrity_options.cut_trust_dir=DIR`.  When that option is unset,
gtopt uses `$GTOPT_CUT_TRUST_DIR`, then `/etc/gtopt/cut_keys.d`.  A value
in the planning JSON is ignored with a warning: a case cannot choose the
keys it is checked against.  A key file that is
group- or world-writable, or owned by someone other than the user or
root, is refused, and so is a key file that is a symlink.  On Windows,
which has no POSIX owner to compare with, the owner / permission check
is skipped and a warning says so once per run: protect the trust
directory with ACLs there.  A symlink, junction or other reparse point
is refused there too.  These checks are cheap (one hash and one
signature);
the default is on.

## Splicing cuts into another case

A cut file made by a long run, used as the boundary of a shorter one,
needs adapting.  The present-value reference, the phase the cuts belong
to, the units and the state names can all differ.  The FutureCost
element controls this:

| Field | Default | Effect |
|-------|---------|--------|
| `cut_splice` | `auto` | Adapt the cuts from their manifest. `off` loads them as written |
| `cut_phase_map` | - | Source phase to use (`"5"` or `"5:2"`) |
| `cut_scale` | - | Manual factor on rhs and coefficients (replaces the automatic PV factor) |
| `cut_state_map` | - | Renames `src:tgt,...`; `src:-` drops a state |
| `cut_source_discount_rate` | manifest | Source annual discount rate |
| `cut_pv_offset_hours` | 0 | Hours from the source start to this case's start |
| `cut_missing_state` | `drop` | Unmatched states: `drop` (warning) or `fail` |
| `cut_target_discount` | `stage` | Target PV factor: `stage` (annual factor x the target's stage `discount_factor` override) or `annual` (annual factor only, the behaviour before 1.4.0) |

With `auto`, gtopt does the following:

1. **Phase.** It selects the source phase whose end matches this case's
   horizon end on the source clock, or the closest phase with a
   "representative-date mismatch" warning.
2. **Present-value shift.** It multiplies by
   `df_target(T_target) / df_source(T_cuts)`.  The source cuts are
   discounted to the source start and the target's alpha sits at the
   target horizon end.  `df_source` is `(1+r_s)^(-T/8760)` unless the
   source overrides stage discount factors: then it is the manifest's
   `discount_factor_end` of the phase ending at `T_cuts`, or its
   `discount_factor_last` when this case is the source truncated at that
   phase boundary (see `horizon` above).  If no such
   factor is recorded, the annual rate is used with a warning.  An
   explicit `cut_source_discount_rate` always uses the rate.
   `df_target` is the factor this case's LP applies after its horizon:
   `(1+r_t)^(-T/8760)` times the last stage's `discount_factor` override
   (1 when the stage sets none; `cut_target_discount = stage`).  It is
   the same rule as the manifest's `discount_factor_last`, so cuts of the
   **same case**, including a case truncated at a phase boundary that
   loads its own phase cuts, (e.g. plp2gtopt boundary cuts, whose manifest records
   PLP's last-stage `1/FactTasa`) are loaded as written: the shift is
   exactly 1.  `cut_target_discount = annual` drops the target override
   (before 1.4.0 this was the only behaviour: a plp2gtopt case at
   rate 0 got `1 / 0.7633 = 1.31` on a 2-year national case).  A
   target whose discount lives in stage overrides has no factor beyond
   its horizon;
   the last stage's override is used (PLP discounts its planes the same
   way).  A change in the discount rate is logged.  Costs beyond the
   boundary stay discounted at the source rate inside the cuts.
3. **Scene probabilities.** If the source folded scene probabilities into
   a per-scene alpha, it re-weights by `p_target / p_source`.
4. **Units.** It converts the currency and state units to the target's.
5. **States.** It matches states by class + element name, then by uid,
   with the LP name kept for diagnostics.  Renames go through
   `cut_state_map`.  Unmatched source states are listed and dropped, or
   fail the run under `cut_missing_state = fail`.  Target states with no
   coefficient get 0, with a warning.

If the plan is the identity, the file is loaded as is.  Otherwise gtopt
writes `<output>/cuts_audit/<stem>.spliced.csv`, with a manifest of
`origin = transform` that holds the parent hash and the operations, and
loads that file.  Every step is logged and recorded in the run
manifest's `cut_audit` member.

A file without a manifest gets no automatic adaptation.  Under `warn` it
is loaded as written, with a warning; under `strict` it is refused.  A
multi-phase file with `cut_splice = off` needs `cut_phase_map`.

The same plan is available offline:

```bash
gtopt-cuts transform src_cuts.csv -o boundary.csv --auto --target case.json
```

It gives the same cuts (the same `canonical_sha256`) as the load-time
splice, because the C++ and Python implementations share fixtures.

## The `gtopt-cuts` tool

| Command | Purpose |
|---------|---------|
| `gtopt-cuts keygen --secret k.key --public k.pub` | New Ed25519 key pair (minisign format).  The secret key is written with mode 0600; never commit it |
| `gtopt-cuts inspect cuts.csv` | Manifest summary, the state table (header, LP name, class, element, attribute, units, meaning) and the lineage chain (`--json`: the raw manifest) |
| `gtopt-cuts verify cuts.csv --trust-dir DIR [--strict]` | Payload hash and signature; exit 1 under `--strict` if the file is not trusted |
| `gtopt-cuts certify cuts.csv --key k.key [--case case.json] [--validate --tail-case tail.json --gtopt BIN]` | Check that the states exist in the case, optionally validate, then sign (`imported` / `validated`) |
| `gtopt-cuts transform cuts.csv -o out.csv [--auto --target case.json] [--role boundary\|hot-start] [--scale F] [--phase-map P] [--state-map M] ...` | Write a transformed copy (`origin = transform`, uncertified until certified); the output format follows the suffix (`.parquet`) or `--to` |
| `gtopt-cuts convert IN OUT [--to text\|parquet]` | Text <-> Parquet with the manifest and signature copied byte for byte (the signature stays valid) |

`--validate` is the costly, opt-in check.  It solves a tail case (the
system after the boundary) with gtopt at sampled storage states: the
midpoint plus random draws within the reservoir bounds.  It then checks
that no cut exceeds the cost-to-go:
`rhs + coef . x <= Q(x) (1 + tol)`.  It is a sampling test: it can miss
an invalid region, but it never rejects a valid cut.

## Parquet cut files

The same logical cuts can be stored in Parquet.  The payload hash is
format-independent: a text file and a Parquet file holding the same cuts
have the same `canonical_sha256`, and one manifest (byte for byte) and one
signature certify both.

**Certified Parquet layout** (`gtopt-cuts-parquet/1`):

| Column | Type | Present when |
|--------|------|--------------|
| `phase` | int32, nullable | the cuts carry a phase |
| `iteration` | int32, nullable | the cuts carry an iteration |
| `scene` | int32, nullable | the cuts carry a scene |
| `rhs` | float64 | always |
| one column per state header (`Reservoir:rsv1`, ...) | float64 | in table order |

The columns appear in this order.  A null integer is an absent value
(`-` in the canonical form); readers also accept int64 integer columns.
Non-finite numbers are refused, as in the text form.  The key-value
metadata holds:

| Key | Value |
|-----|-------|
| `gtopt.cut_format` | `gtopt-cuts-parquet/1` |
| `gtopt.cut_manifest` | the manifest JSON, the exact bytes that are signed |
| `gtopt.cut_manifest.minisig` | the minisign signature of those bytes (optional) |

The manifest and the signature are read from the metadata first.  When a
key is absent, the sidecars `<file>.manifest.json` and
`<file>.manifest.json.minisig` are used, as for the text form.  The
manifest members `payload.file` and `payload.file_sha256` describe the
file the manifest was first written for.  They are informational: the
binding between the manifest and the cuts is `canonical_sha256`.

**Format detection.**  A file whose first four bytes are `PAR1` is
Parquet; anything else is the text CSV.  `gtopt-cuts` (inspect, verify,
certify, transform) and gtopt (boundary and hot-start cuts) detect the
format on load, and verification gives the same report for both.

**Conversion.**

```bash
gtopt-cuts convert cuts.csv cuts.parquet        # text -> Parquet
gtopt-cuts convert cuts.parquet cuts.csv        # Parquet -> text
gtopt-cuts convert IN OUT --to parquet|text     # explicit target format
```

`convert` copies the manifest and the signature unchanged, so the
signature stays valid and the payload hash is identical.  Text output
writes the CSV plus the two sidecars; Parquet output embeds both.

**Internal SDDP Parquet files.**  The SDDP cut file
(`cuts_output_file`, typed coefficient schema v4) carries the manifest
under `gtopt.cut_manifest` when `integrity_options.cut_parquet_manifest`
is on (unset: follows `cut_text_output`).  Its logical payload is derived
from the rows: every optimality row (`type = 0`) with exactly one
`Sddp`/`alpha` coefficient `a != 0` and every other coefficient listed in
the manifest state table (`class`, `attribute` = `var`, `uid`) becomes
`rhs = rhs / a`, `coef[state] += -val / a`, with `phase`, `scene` and
`iteration` copied.  Other rows are skipped.  The hash equals the text
twin's.

## Hot-start cuts

`sddp_options.cuts_input_file` accepts, besides the internal SDDP file, a
certified text or Parquet cut file with a `phase` column.  gtopt
verifies it (`integrity_options.hot_start_cut_verify`, default `warn`;
same checks as `cut_verify`), splices it per phase and converts it to the
internal layout under `<output>/cuts_audit/<stem>.hotstart.parquet`
before loading.  An internal SDDP file without a manifest is loaded as
before.  An internal file with a manifest is verified, and is rewritten
only when the splice is not the identity.

| Option (`integrity_options`) | Default | Effect |
|--------|---------|--------|
| `hot_start_cut_verify` | `warn` | `off`, `warn` or `strict` for hot-start files |
| `hot_start_cut_splice` | `auto` | `off` loads the cuts as written |
| `hot_start_cut_phase_map` | - | `src:dst,...`; when set, the phases not listed are dropped |
| `hot_start_cut_state_map` | - | as `cut_state_map` |
| `hot_start_cut_source_discount_rate` | manifest | source annual rate |
| `hot_start_cut_pv_offset_hours` | 0 | hours from the source start to this case's start |
| `hot_start_cut_target_discount` | `stage` | as `cut_target_discount`, per phase end |

The hot-start plan differs from the boundary plan only in its phase
handling:

1. No phase is selected: every source phase `p` maps to `dst(p)` (the
   phase map, else `p`).  Rows whose `dst(p)` is not a phase of the
   target are dropped (`drop_phase`).
2. The present-value shift is per phase:
   `f(p) = df_target(r_t, E_t(dst(p))) / df_source(r_s, E_s(p))`, with
   `E` the phase end hours (target: from its stages; source: the
   manifest phase table, else `E_t(dst(p)) + pv_offset`; under stage
   discount overrides `df_source` is the recorded `discount_factor_end`;
   `df_target` includes the target's stage override after `dst(p)`, the
   first stage of the next phase, unless
   `hot_start_cut_target_discount = annual`.  When the target is the
   source truncated at a phase boundary, its last phase has no next
   stage: both sides then use the override of the phase's own last
   stage, `discount_factor_last` on the source side).  A difference
   `|E_s(p) - (E_t(dst(p)) + offset)| > 1 h` is a
   representative-date warning.
3. Scene re-weighting, units, rhs currency and states are as for the
   boundary.  Every row is multiplied by `scene_factor * f(p)` (or the
   manual scale), then by the rhs / unit factors.

The rows of a target phase without a future-cost column (the last phase)
are skipped at conversion with a warning.  The operations list adds
`{"op": "map_phase", "from": p, "to": q}` (only `p != q`),
`{"op": "drop_phase", "phase": p}` and, instead of the single
`discount_shift`, one `{"op": "discount_shift", "phase": p,
"time_factor": f, "scene_factor": {...}}` per source phase whose factor
is not 1 (or whose scene factors are not empty).  Offline:

```bash
gtopt-cuts transform cuts.csv -o hot.csv --auto --target case.json --role hot-start
```

## Cascade hand-off files

Between cascade levels the optimality cuts travel in a private Parquet
file (CSV in a build without Arrow, `GTOPT_USE_ARROW=OFF`, where only the
`file` digest below is available).  With `integrity_options.cascade_cut_seal` (default on):

- the file is written in the cascade's private `mkdtemp` directory (0700)
  with mode 0600, through a temporary file, `fsync` and `rename`, so no
  partial file is ever visible under the final name; a symlink at the
  final name is refused;
- a per-run key (32 random bytes, in memory only, wiped at the end) and a
  random run id are created when the cascade starts;
- the file is sealed with the digest kind
  `integrity_options.cascade_cut_seal_digest`:
  - **`file`** (default): a keyed BLAKE2b-256 (libsodium
    `crypto_generichash`) over the exact bytes of the file, computed on
    the private temporary right after it is written (before the rename),
    streamed in 1 MiB chunks.  A digest of the whole file cannot live
    inside it, so it is kept in a 0600 sidecar `<file>.seal`, written
    the same atomic way:

    ```text
    gtopt-cut-seal-v2
    kind=file-blake2b256
    run_id=<run id>
    size=<bytes>
    mac=<64 hex digits>
    ```

    `mac` = BLAKE2b-256 keyed with a subkey derived from the run key
    (`crypto_kdf_derive_from_key`, context `gtcutsl2`) over
    `gtopt-cut-seal-file-v1` NUL run_id NUL kind NUL file bytes, followed
    by the size as 8 little-endian bytes.  The next level reads the file
    once into memory, checks the sidecar (kind, run id, size, MAC) over
    those bytes and only then parses the same bytes.  Every byte of the
    file is covered: header, data pages, footer and metadata;
  - **`rows`**: the key-value metadata holds `gtopt.cut_seal.run_id`,
    `gtopt.cut_seal.digest` (SHA-256 of `gtopt-cut-seal-v1\n` followed by
    one line per row in the `gtopt.cut_chain` row form),
    `gtopt.cut_seal.count` and `gtopt.cut_seal.hmac` =
    HMAC-SHA256(key, `gtopt-cut-seal-v1` NUL run_id NUL digest NUL count),
    checked after parsing.  It hashes the decoded rows, so it survives a
    re-encoding (the form `gtopt-cuts convert` and the exchanged
    manifests use), but it formats one text line per cut and does not
    cover bytes with no row content (the leading `PAR1` magic, which the
    Parquet reader never checks, and the footer's `created_by`);
- the digest kind is recorded with the digest (`kind=` in the sidecar;
  the `gtopt.cut_seal.*` keys for `rows`), and a loader refuses a file
  whose kind is unknown or is not the kind its run seals with;
- the next level refuses the file on any mismatch: a stale file from
  another run, an edited, truncated or extended file, a wrong key or
  digest kind, or a forged file never reaches the LP.  A seal failure is
  never downgraded to a warning.

Any internal cut file that carries a `gtopt.cut_seal.digest` has its
digest checked on load, with or without the key.

Cost of the check for 20 000 cuts x 50 coefficients (7.4 MB file,
`test_cut_seal.cpp`): `rows` 5.6 s in a CIFast (-O0) build,
`file` 9 ms (the BLAKE2b pass runs in the optimised libsodium
whatever the gtopt build type).  `cascade_cut_seal = false` restores the
unsealed hand-off.

### Parquet page checksums

`integrity_options.cut_page_checksum` (default on) writes the SDDP and
cascade Parquet cut files with a CRC32 per page and verifies it on load,
so a corrupted data page is reported as `Parquet page CRC32 mismatch in
cut file <path>` instead of loading wrong numbers.  It catches accidental
corruption only (a CRC is not a MAC); files written without page CRCs
still load.  `false` writes no CRC and skips the check.

See [Security](security.md#signed-cut-files) for the threat model.
