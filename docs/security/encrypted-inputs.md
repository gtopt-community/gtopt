# Encrypted (sealed) market inputs

gtopt can read the confidential inputs of a reserve auction — the
`ReserveMarket` offer book and the operator margin δ — from **sealed**
files: encrypted to the market operator's public key, decrypted only in
memory with the operator's secret key, never written back in plaintext.

**Plaintext is the default and the validation mode; encryption is the
production option.**  Every input can be given in the clear (synthetic
offers, studies, validation), and then every feature stays available
and unchanged: `lp_debug`, `write_lp` / LP / MPS export, solver logs and
IIS, diagnostics, core dumps, low-memory spill, full outputs including
duals.  Confidential market mode starts ONLY when a sealed (`*.gtseal`)
input is actually loaded; nothing in sections 5 and 6 applies to a run
without one.  The raw-offer path below works the same with a plaintext
raw table, so the whole production pipeline can be validated in the
clear (the e2e tests run the same case as a gtopt-form book, as a
plaintext raw table and as a sealed raw table, and compare).

Contents:

1. [Threat model](#1-threat-model)
2. [Workflow](#2-workflow)
3. [The `gtseal` container](#3-the-gtseal-container)
4. [Keys](#4-keys)
5. [Confidential market mode](#5-confidential-market-mode)
6. [Outputs](#6-outputs)
7. [Integrity: manifest and certificates](#7-integrity-manifest-and-certificates)
8. [Options](#8-options)
9. [Best practices and references](#9-best-practices-and-references)
10. [Limitations and decisions](#10-limitations-and-decisions)

## 1. Threat model

**Protected asset.**  The bid prices of individual offers (and which
configurations bid but were not awarded), the offered capacities, and
the operator margin δ, and every output from which one of them can be
recovered (directly or by inference).  The awarded quantities, the
requirements and the energy LMPs are public results; the clearing price
(pay-as-bid: the marginal offer price), the payments, the reserve
requirement duals and the objective are sealed by default (§6).

**Adversaries.**

| Adversary | Can | Mitigation |
|-----------|-----|------------|
| Anyone who can read the case directory, a backup, a shared drive or a CI artefact | read every input file | sealed files: XChaCha20-Poly1305 under a per-file key wrapped to the operator key |
| Same, for the output directory | read every output file | confidential mode: no prices, δ or non-awarded offers in public outputs; the audit is sealed; optionally every output sealed (`encrypt_outputs`) |
| Someone who reads logs, solver logs, core dumps, temp files | read process by-products | no model / IIS / solver-log files, no debug logging, core dumps disabled, plaintext only in guarded memory |
| Someone who tampers with a sealed file or swaps two of them | modify inputs | AEAD on every chunk, header MAC, role (logical file name) bound in the header; the manifest hashes the ciphertext |
| A bidder trying to show the operator and a regulator different books | craft a two-recipient file | the header MAC commits to the file key (key commitment) |
| Someone who submits a book in a bidder's name, or swaps a bidder's file | write a sealed file (the operator key is public) | bidder Ed25519 signature over the ciphertext, verified against the operator's allow-list before decryption |

**Out of scope.**  A user who holds the operator secret key, root on the
machine that runs gtopt (it can read process memory), side channels of the
solver, and the aggregate information a public result necessarily reveals
(the awarded MW, the requirements, the energy LMPs — under
co-optimization an LMP carries an indirect reserve signal, see §6).

**Sender authentication.**  The container itself does not say *who*
produced a sealed file (anyone with the operator public key can make
one).  Each bidder therefore signs its sealed file with its own Ed25519
key (minisign format, `<file>.gtseal.minisig`, over the ciphertext, so the
role and the recipients are covered too).  gtopt verifies the signature
against the operator's allow-list of bidder public keys
(`integrity_options.bidder_keys_dir` / `--bidder-keys-dir`) BEFORE
decrypting; with `require_bidder_signature` (default true) an unsigned
file, an unknown key or a file changed after signing is rejected.  The
message names the file and the key id, never the content.  The operator
signs its own sealed files (e.g. the δ file) with its own minisign key in
the same allow-list.

## 2. Workflow

```bash
# Operator, once: an X25519 keypair (secret key 0600).
gtopt-seal keygen --out operator          # operator.key + operator.pub

# Bidders / the operator's intake tool: seal each confidential file to the
# operator's PUBLIC key.  The role is derived from the path.
# Each bidder, once: a minisign signing key; the .pub goes to the operator,
# who keeps every bidder (and its own) public key in an allow-list dir.
gtopt-seal signkey --out bidder           # bidder.minisign.key + .pub
cp bidder.minisign.pub /etc/gtopt/bidder_keys.d/bidder-a.pub   # operator

# Bidders: seal to the operator's PUBLIC key and sign the ciphertext
# (writes <file>.gtseal.minisig; `minisign -S` on the .gtseal works too).
gtopt-seal encrypt --to operator.pub --sign bidder.minisign.key \
    input/ReserveMarket/offers.parquet
gtopt-seal encrypt --to operator.pub --sign operator.minisign.key delta.json
rm input/ReserveMarket/offers.parquet delta.json    # keep only *.gtseal

# Operator: run with the secret key FILE (never the key on the command
# line) and the signer allow-list.
gtopt case.json delta.json.gtseal --decrypt-key-file operator.key \
    --bidder-keys-dir /etc/gtopt/bidder_keys.d

# Audits (operator only): header without content, or the plaintext.
gtopt-seal inspect output/ReserveMarket/sscc_offer_audit.csv.gtseal
gtopt-seal decrypt --key operator.key output/ReserveMarket/sscc_offer_audit.csv.gtseal
```

What can be sealed:

| Input | Sealed file | Role |
|-------|-------------|------|
| a book table (`offer_table`, `capacity_table`, …, any `*_table` of a `ReserveMarket`) | `<input_directory>/ReserveMarket/<name>.parquet.gtseal` | `table:ReserveMarket/<name>.parquet` |
| `reserve_market_options.delta_table` | `<input_directory>/ReserveMarket/<name>.parquet.gtseal` | same |
| a planning file (e.g. the δ file with `delta_array`, or a whole book inline) | `<file>.json.gtseal`, listed like any planning file (`-s delta` also finds `delta.json.gtseal`) | `planning:<file>.json` |

Sealed tables are Parquet (book tables have text columns, which gtopt's
CSV reader does not take).  A plaintext table and its sealed twin side by
side are refused as ambiguous.

### Raw offers and the plaintext mapping (recommended)

In production the confidential part is kept as small as possible: only
the bidders' **raw offers** — prices and quantities, in the market's own
identifiers — are sealed.  Everything else is a plaintext, reviewable
**mapping** that Python tools prepare and check without ever seeing an
offer:

| Plaintext mapping | Where | Maps |
|-------------------|-------|------|
| configurations | `configuration_array` / `configuration_table` (+ `market_id`) | bidder configuration id → configuration → gtopt `generator` / `reserve_provision`, technology, status |
| services | `service_array` (+ `market_id`) | market service code → ReserveMarket service (zone, direction, γ) |
| participants | `participant_array` / `participant_table` | participant → business group |
| θ / γ | `theta_array` / `theta_table`, `service_array.gamma` | caps and price multipliers |
| time | `block_array` (or `rules: "cen"`) | market blocks B1..Bn ↔ clock hours of the case |
| capacity (availability) | `capacity_array` / `capacity_table` | the computed availability Ō = `max_mw − limitation` and `enabled` per (configuration, service, day?): the quantity of a price-only offer |

The raw table is named by `ReserveMarket.raw_offer_table` and read from
`<input_directory>/ReserveMarket/<name>.parquet` or `<name>.csv`, each
optionally sealed (`<name>.parquet.gtseal`, role
`table:ReserveMarket/<name>.parquet`; `<name>.csv.gtseal`, role
`table:ReserveMarket/<name>.csv`).  gtopt joins it with the mapping in
memory (C++ only), so the gtopt-form book never exists in a file.

**Raw offer schemas**, one row per (configuration id, service, hour or
block, band, day), chosen by `reserve_market_options.offer_quantity_source`
([offer quantity](../reserve-market.md#offer-quantity-offer_quantity_source)):

- `reserve_market_raw_prices/1` (default `"availability"`, as CEN SSCC):
  **price only**, no `mw` column.  The quantity is the computed
  availability of the plaintext capacity rows; a raw row without a
  capacity row of its (configuration, service, day) is invalid
  (`no_capacity`).  An `mw` column is a schema error that names
  `offer_quantity_source = "offer"`.
- `reserve_market_raw_offers/1` (`"offer"`): `mw` is required, the
  divisible maximum offered in each hour of the block; the award is
  bounded by min(`mw`, computed availability).  All-or-nothing (block)
  offers are not modelled.

| Column | Type | Required | Meaning |
|--------|------|----------|---------|
| `config_id` | string | yes | the market's configuration id (`configuration.market_id`, else its `name`) |
| `service` | string | yes | the market's service code (`service.market_id`, else its `name`) |
| `hour` | integer | one of `hour` / `block` | clock hour of the offer; `reserve_market_options.raw_hour_base = 1` for hour-ending numbering 1..24 |
| `block` | string | one of `hour` / `block` | market block name (`block_array`, B1..B5 under `rules: "cen"`, or `ALL`) |
| `band` | integer | no (1) | offer band; band 1 is the offer, see `raw_bands` |
| `mw` | number | `offer` mode only (required); a schema error otherwise | offered maximum [MW] in each hour of the block; all hours of one block must agree; rows with 0 MW are dropped |
| `price` | number | yes | offer price (as `offer_array.price`) |
| `day` | integer | no | 0-based auction-day index (the audit's `day`, the book's per-day scope); unset = every day.  Offers are expanded per day |
| `owner` | string | no | participant name; must match the configuration's participant |

Other columns are ignored.  The schema tag is the Parquet key-value
metadata `gtopt_schema`, or a first CSV line
`# gtopt_schema: <tag>`; when present it must be the tag of the run's
`offer_quantity_source` (the other tag is an error naming the option).
A CEN-style table (configuration, service, day, hour, band, price,
owner) maps column for column.

Expansion: each row joins on `config_id` / `service`; its hour falls in
one block; all rows of one (configuration, service, block, day) must
carry the same price (that is the offer price) and, in `offer` mode, the
same `mw`.  The capacity rows are never written by the expansion.
Invalid rows: unmapped configuration / service / hour / block, duplicate
(same configuration, service, slot, band and day), owner mismatch,
negative or non-finite values, a price (or `mw`) that varies inside a
block, a price-only row without a capacity row (`no_capacity`), a row
of the other schema (`missing_mw` / `unexpected_mw`) and, with
`raw_bands = "error"`, bands above 1.  Offers of a
configuration not in force or not enabled pass to the clearing, which
discards them in the audit (as for a gtopt-form book); offers above
their θ are counted and capped by the clearing.

Messages name ids and counts, never prices or quantities.  In
confidential mode they hold counts only; the rejected rows (row, ids,
slot, band, reason) go to `<market>_raw_offer_rejects.csv`, sealed like
the audit (plaintext in the clear).  Options (`reserve_market_options`):

| Option | Default | Meaning |
|--------|---------|---------|
| `raw_bands` | `first` | `first`: rows of band > 1 are dropped (counted); `error`: they are invalid |
| `raw_zero_price` | `keep` | `drop`: rows priced 0 (e.g. an empty band 2) are dropped |
| `raw_invalid_rows` | `error` in the clear, `discard` in confidential mode | `error`: invalid rows stop the run; `discard`: they are dropped and listed in the rejects file |
| `raw_hour_base` | 0 | first hour number of the `hour` column (0 or 1) |

The direct form, a gtopt-form book (`offer_array` / `offer_table`,
`capacity_array` / `capacity_table`) sealed as a whole, keeps working;
`raw_offer_table` and an offer book in gtopt form are exclusive.

Python tools only produce and check the plaintext mapping
(`gtopt-rm-mapping check case.json`: schema, unique `market_id`s, references,
coverage against the case's generators and provisions); they refuse
`*.gtseal` files.  `gtopt-seal decrypt` is for the operator's audits
only.

## 3. The `gtseal` container

Little-endian, versioned, implemented twice (C++ `sealed_file.hpp`,
Python `gtopt_shared/sealed_file.py`) and tested in both directions:

```
magic "GTSEAL\0" + version 0x01            8 bytes
suite 0x01, flags 0x00                     2 bytes
role length (u16) + role (UTF-8)           2 + n bytes   (<= 1024)
recipient count (u8)                       1 byte        (1..16)
per recipient: key id (8) + crypto_box_seal(file key) (80)
payload chunk size (u32)                   4 bytes       (default 64 KiB)
secretstream header                        24 bytes
header MAC = BLAKE2b-256 keyed with KDF(file key, 1, "gtsealhd")
             over every preceding byte     32 bytes
payload: crypto_secretstream_xchacha20poly1305 chunks keyed with
         KDF(file key, 2, "gtsealpl"), AAD = header MAC,
         the last chunk tagged FINAL, no trailing bytes
```

- **File key**: 32 random bytes per file; never stored, only wrapped.
- **Wrapping**: `crypto_box_seal` (ephemeral X25519 + XSalsa20-Poly1305)
  to each recipient; a recipient finds its stanza by key id and confirms it
  by unwrapping (the key id is a hint, never an identity).
- **KDF**: `crypto_kdf_derive_from_key` (BLAKE2b, context + subkey id):
  the header-MAC key and the payload key are separate subkeys (key
  separation).
- **Header MAC**: authenticates every header byte (version, role,
  recipients, chunk size, stream header) and commits to the file key, so
  a file cannot decrypt to different plaintexts for different recipients.
- **Payload**: libsodium secretstream (XChaCha20-Poly1305, automatic
  rekeying); every chunk carries the header MAC as AAD; a missing FINAL
  tag (truncation), a chunk after it (extension), reordering or any bit
  flip is refused.
- **Role**: the logical file name the file was sealed for; gtopt refuses a
  file whose role differs from the one it is reading (no swapping the δ
  file for an offer table, or one market's table for another's).
- **Errors** name the file, the reason and the key ids, never content.

## 4. Keys

- One **X25519 keypair per market operator**, made by `gtopt-seal keygen`.
  It is used only to unwrap file keys: signing (minisign Ed25519 case
  credentials, run policies, output certificates) uses separate keys,
  never this one (key-usage separation, NIST SP 800-57 §5.2).
- Key files are text: a comment line and `gtseal-sk1:<base64>` /
  `gtseal-pk1:<base64>`.
- The secret key file is read with `read_file_nofollow` (`secure_file.hpp`):
  no symlink, a regular file, owned by the running user, **no group or
  world permission bit** (0600 / 0400).  Its text is zeroed after parsing;
  the key lives in `sodium_malloc` memory (guard pages, `mlock`,
  `MADV_DONTDUMP`) and is zeroed when the run ends.
- Sources, highest first: `--decrypt-key-file FILE`,
  `$GTOPT_DECRYPT_KEY_FILE` (a file name, not the key),
  `integrity_options.decrypt_key_file` (a plaintext planning file listed
  before the sealed one, or `--set`).  The key material itself can never
  be given on the command line or in an environment variable.
- **Rotation**: seal new files to both the old and the new public key
  (two stanzas) during the overlap; retire the old secret key once no
  stored file needs it.  Recommended cryptoperiod: at most two years
  (SP 800-57).  **Compromise**: files already sealed to a compromised key
  are exposed; re-seal what is still confidential to a new key, and keep a
  written recovery plan (who is notified, which files, which keys).

## 5. Confidential market mode

Opening the first sealed input switches the process into **confidential
market mode** (`ConfidentialMode`, one flag every sink checks).  It cannot
be turned off from the command line or the JSON.

| Sink | Behaviour in confidential mode |
|------|--------------------------------|
| `lp_debug`, `--lp-debug`, `--lp-dump-backward`, SDDP `lp_debug_passes` | **refused** at start-up (error, exit 2) |
| `--lp-file` (LP / MPS export), `lp_only` / `--lp-only`, `lp_scales` | **refused** |
| `lp_error` (error LP on infeasibility) | **refused** when requested; off by default |
| `LinearInterface::write_lp` (every model file: lp_debug, error LPs, check tools) | returns an error, writes nothing (defence in depth) |
| solver log files (`solver_options.log_mode`, also SDDP / monolithic overrides) | **refused** when requested; forced off |
| solver console echo (`log_level > 0`; coefficient ranges could show a price) | **refused** when requested; forced to 0 |
| infeasibility diagnosis / conflict refinement (IIS rows and bounds in logs) | not run |
| `sddp_options.fcut_log` / `--fcut-log` | **refused** |
| `fingerprint_level >= 2`, `deterministic` (value digests of the LP) | **refused**; level 1 (structure only) is allowed |
| debug / trace logging (`-v`/`--verbose`, `SPDLOG_LEVEL=debug`, `-T`/`--trace-log`) | **refused** (start-up error when the first sealed file is opened) |
| validation and book errors that would print a price, a capacity, θ or δ | the value is printed as `<redacted>` |
| JSON parse errors of a sealed planning file | position and reason only, no context snippet |
| Arrow errors on a decrypted table | the status code only |
| core dumps | **disabled** for the process (`RLIMIT_CORE = 0`, `PR_SET_DUMPABLE = 0`): an intentional exception to the "core dumps always on" rule; plaintext buffers are also `MADV_DONTDUMP` |
| temp files | none: tables and planning files are decrypted into guarded memory and parsed from there (`arrow::io::BufferReader`) |
| low-memory LP snapshots | in memory (compressed) as always; the only disk spill (`LpNameSpillStore`) needs LP names, i.e. one of the refused options |
| `gtopt_state.json`, `planning.json`, `--json-file` | written without the reserve markets and δ; the removed part goes to `<stem>.confidential.json.gtseal` (or is omitted, `confidential_audit: omit`) |
| options JSON in the manifest, the certificate and the run policy | δ rows removed |
| run manifest | records the CIPHERTEXT path and hash, variant `parquet+gtseal:<key id>` / `json+gtseal:<key id>` |
| price-revealing solution outputs (every reduced cost, every dual but the bus / line duals, the clearing price, the payments; §6) | sealed (`<file>.gtseal`) or omitted, whatever `encrypt_outputs` says |
| `solution.csv` `obj_value`, `best_bound`, `bound_gap_abs` (the objective holds the offer-cost term) | left empty; the full file is `solution_full.csv.gtseal` |
| objective values in log lines (post-solve statistics, MIP start, MIP polish, unserved check, AC check / LinDistFlow iterations) | printed as `<redacted>` |
| `obj_value` of the AC check / LinDistFlow iteration tables (`ac_check_s<scene>_p<phase>.csv`, …) | left empty |
| small CSV tables (`risk_measure.csv`, `block_time.csv`, AC check reports) | same output policy as every output: sealed under `encrypt_outputs`; `pricing.csv` is run metadata (plaintext, reason cut to its category) |
| `method` `sddp` / `cascade` (per-iteration bounds in logs, `solver_status.json`, convergence files, cut intercepts) | **refused**; the market settlement is monolithic anyway |
| priority-cut duals (`priority_dual`) | sealed audit only |
| per-offer `payment` (price × MW) | sealed audit only |
| `award` / `stage1_award` | public for awarded offers only; non-awarded offers in the sealed audit |
| `offer_audit` (prices, θ, δ, decisions) | sealed (default) or omitted |
| SDDP cut files, saved bases | not produced (SDDP / cascade refused) |
| TUI / `gtopt_monitor` / `run_gtopt` | read status and logs only, which carry no offer data; give the key to `run_gtopt` after `--` (`run_gtopt case -- --decrypt-key-file operator.key`), or through `GTOPT_DECRYPT_KEY_FILE`; `run_gtopt` forwards the key FILE path (never its content) to its `check_output` post-check |
| `gtopt_check_output` (also as the `run_gtopt` post-check) | with the operator key file (`--decrypt-key-file`, `$GTOPT_DECRYPT_KEY_FILE`; 0600, no symlink) decrypts sealed outputs IN MEMORY only (role `output:<rel>` checked, parsed from the buffer, no temp file) and prints / writes no value read from a sealed price-revealing file (those checks are redacted; bus LMPs and line flows are public); under `encrypt_outputs` it shows no dual value at all in plaintext (stdout, logs, unsealed summary): binding reserve zones and user constraints may be named with counts / hours, and bus LMPs appear only as averages (mean over the negative bus-hours, system mean) with counts and shares of negative bus-hours and bus names, never a per-bus value, the minimum or a quantile; the summary JSON is sealed to the run's recipients under `encrypt_outputs`; without the key every check that needs a sealed or omitted file is reported `SKIPPED` ([scripts guide](../scripts-guide.md#sealed-outputs-confidential-market-mode)) |
| Other Python tools (`gtopt_check_json`, `gtopt_check_lp`, …, guiservice upload / preview) | never decrypt: they see ciphertext only; `gtopt-seal decrypt` and `gtopt_check_output` (above) are the tools that do |

**Classification of derived data.**  A dual or a reduced cost is a price
of the LP: with the market co-optimized, the dual of a reserve
requirement IS the marginal offer price (pay-as-bid), and every row a
reserve column enters (headroom, commitment, battery energy) carries a
share of it.  Hence the rule of §6: in confidential mode every dual and
every reduced cost is sealed, except the energy LMPs (bus balance duals)
and the line duals (their differences).  Bases are row / column statuses
only and carry no value.

## 6. Outputs

In confidential mode, by default (the market's own tables are `.csv`
files written by Arrow; the solution tables follow `output_format`;
sealed, the payload is those bytes):

| Output | Public | Sealed (operator + `seal_recipients`) |
|--------|--------|----------------------------------------|
| `award_sol`, `stage1_award_sol` | awarded offers | — |
| `requirement_sol`, `bidder_mw_sol` | yes | — |
| `clearing_price_sol`, `payment_total_sol` | — (`publish_requirement_dual`: clearing price public) | `.gtseal` |
| `<market>_public_summary` (without `offered_mw`) | yes | — |
| `<market>_offered_mw` (offered MW per day, service, block) | — | `.gtseal` |
| `<market>_offer_audit` | — | `.gtseal` |
| `<market>_raw_offer_rejects` (raw offers only: ids and reasons) | — | `.gtseal` |
| `<market>_offer_results_s<scene>_p<phase>` (model price, stage-1 / stage-2 award, payment, reduced cost of every bidder term) | — | `.gtseal` |
| `<market>_priority_dual_s<scene>_p<phase>` (raw LP duals) | — | `.gtseal` |
| `gtopt_state.confidential.json`, `planning.confidential.json` (the reserve markets and δ) | — | `.gtseal` |
| `solution_full.csv` (with `obj_value`) | — (`solution.csv` has it empty) | `.gtseal` |
| `payment_sol`, `priority_dual` | not written | (in the files above) |

**Output audit.**  Every output, whether it can reveal an offer price
(P) or δ directly or by inference, and its treatment in confidential
mode.  "LP dual" / "reduced cost" outputs are the `<field>_dual` /
`<field>_cost` files of every class.

| File / column | Reveals P or δ? | Confidential-mode treatment |
|---------------|-----------------|-----------------------------|
| `ReserveMarket/award_sol`, `stage1_award_sol` (MW) | quantities only; non-awarded offers would reveal who bid above the margin | awarded offers public, the rest sealed (`offer_results`) |
| `ReserveMarket/requirement_sol`, `bidder_mw_sol` (MW) | no | public |
| `ReserveMarket/clearing_price_sol` ($/MW·h) | directly: the highest awarded model price (pay-as-bid) | sealed; public with `publish_requirement_dual` |
| `ReserveMarket/payment_total_sol`, `payment_sol` ($) | directly: Σ price × MW × h; with one award per hour, ÷ public MW = P | sealed |
| `ReserveMarket/priority_dual` | by inference: the priority cut prices the bidder margin | sealed (`priority_dual` file) |
| `ReserveZone/urequirement_dual`, `drequirement_dual` | by inference: = marginal offer price | sealed; public with `publish_requirement_dual` |
| `ReserveZone`, `ReserveProvision`, `Commitment`, `Generator`, `Converter`, `Battery`, … `*_dual` | by inference: rows coupled to the reserve columns (headroom, commitment, energy) carry the reserve price | sealed |
| every `*_cost` (reduced costs, any class) | by inference: c − Σ dual·a includes the reserve rows | sealed |
| `Bus/balance_dual` (LMP), `Bus/qbalance_dual` | indirect only: under co-optimization the LMP of a bus whose marginal unit also gives reserve moves with the reserve price (opportunity cost) | public (design decision): a reserve price cannot be isolated from an LMP alone |
| `Line/*_dual` | differences of LMPs | public |
| every `*_sol` of the physical system (dispatch, flows, storage, commitments) | no price | public |
| `solution.csv` `obj_value`, `best_bound`, `bound_gap_abs` | by inference: objective − public costs = offer-cost term | empty; full value in `solution_full.csv.gtseal` |
| `solution.csv` other columns (status, kappa, relative gaps, timings, counts, build) | no | public |
| `solver_status.json` (monolithic: status, solver, times, scene counts) | no objective | public |
| SDDP / cascade bounds, convergence files, cut files | the objective | not produced: SDDP / cascade refused |
| `pricing.csv` reason | a solver message could quote a value | category only, `<redacted>` if a digit remains |
| logs (info and above: the highest level allowed) | objective values of the post-solve statistics and of MIP-start / polish / unserved-check / AC-check lines | `<redacted>`; book errors print ids and counts, never a value |
| `<market>_public_summary` (requirement, kept / removed / discarded counts, pivotal groups of blocks with removals) | no price; pivotal groups only | public |
| offered MW per (day, service, block) (`offered_mw`) | bidder data: with one bidder in a block it is that bidder's quantity (`mw` in offer mode) | sealed like a price (design decision): out of the public summary, in `<market>_offered_mw.csv.gtseal`; in the clear it stays a summary column |
| `<market>_offer_audit`, `_raw_offer_rejects`, `_offer_results` | directly | sealed |
| `gtopt_state.json`, `planning.json`, manifest, certificate, run policy | the markets and δ | written without them; the removed part sealed |
| `gtopt_manifest.json` input hashes | the ciphertext hash only | public |
| TUI / `gtopt_monitor` / `run_gtopt` | read `solution.csv`, `solver_status.json`, logs | inherit the rows above (no objective shown) |

`tools/check_sealed_reserve_market.py` and the C++ test
"confidential mode: no plaintext output lets a sentinel be inferred"
check this table: a case where one bidder offer per service and hour is
awarded, priced at a sentinel, must leave neither the sentinel, nor the
sentinel × γ, × MW or × duration, nor the objective in any plaintext file
or log line.

`confidential_audit: omit` writes none of the sealed files.

With **`encrypt_outputs: true`** (`--encrypt-outputs`) every output file —
the solution tables (Parquet / CSV), the reserve-market files and the
planning snapshots — is written as `<file>.gtseal`, sealed to the same
operator key that opened the inputs (plus `seal_recipients`): whoever can
read the inputs can read the outputs, no other key is needed.  Bytes go
straight through the stream cipher into the final file; no plaintext
output is ever written.  Run metadata stays plaintext: `solution.csv`
(status, objective), `solver_status.json`, `pricing.csv` (MIP pricing
provenance per cell: scene, phase, pricing_mode, applied_mode, fallback,
attempted, relaxed / pinned column counts, status and a reason; in
confidential mode the reason is reduced to its fixed category, and to
`<redacted>` if even that holds a digit, so a solver message cannot carry
a value), the manifest, the certificate,
`README.md` and the logs.  The role of an output is
`output:<path relative to the output directory>`.  Read them with
`gtopt-seal decrypt --key operator.key …`; Python code reads them in
memory with `gtopt_shared.sealed_file.read_maybe_sealed(path, key)`
(`tools/check_sealed_reserve_market.py` does so for its checks).  The
results tools (`gtopt_compare`, `gtopt_results_summary`, …) read
plaintext only: decrypt first, in a private directory.
`gtopt_check_output` is the exception: given the key file it decrypts
in memory (see the §5 table).

## 7. Integrity: manifest and certificates

- The run manifest hashes the **ciphertext** of every sealed input and
  records the key id; it never hashes the plaintext (a hash of a small
  book could be brute-forced).
- The output certificate hashes the files as written, i.e. the
  ciphertext of sealed outputs, so `gtopt_check_fingerprint` and
  `SHA256SUMS` verify them without the key.  With `encrypt_outputs`,
  `model_input_hash` is the hash of the sealed `gtopt_state.json.gtseal`,
  different on every run (fresh file key).
- Case credentials sign the ciphertext like any input file.

## 8. Options

| Option | CLI | Default | Meaning |
|--------|-----|---------|---------|
| `integrity_options.decrypt_key_file` | `--decrypt-key-file` | `$GTOPT_DECRYPT_KEY_FILE`, else unset | operator secret key file (0600, owner-only, no symlink) |
| `integrity_options.encrypt_outputs` | `--encrypt-outputs` | `false` | seal every output (confidential mode only; an error otherwise) |
| `integrity_options.seal_recipients` | — | `[]` | extra recipient public key files (e.g. a regulator) of sealed outputs |
| `integrity_options.confidential_audit` | — | `sealed` | `sealed` or `omit` the confidential audit and snapshot parts |
| `integrity_options.bidder_keys_dir` | `--bidder-keys-dir` | unset | allow-list of signer public keys (minisign `*.pub`: one per bidder, one for the operator) |
| `integrity_options.require_bidder_signature` | — | `true` | every sealed input needs a valid signature from the allow-list; a signature that is present is always verified |
| `reserve_market_options.publish_requirement_dual` | — | `false` | confidential mode only: publish the reserve-requirement duals and the clearing price in plaintext (markets that must publish a uniform price) |

Confidential market mode itself has no option: it starts with the first
sealed input and covers the whole run.

## 9. Best practices and references

| Practice | Source | How gtopt follows it |
|----------|--------|----------------------|
| Sealed boxes: ephemeral X25519, anonymous sender, recipient-only decryption | [libsodium sealed boxes](https://doc.libsodium.org/public-key_cryptography/sealed_boxes) | the file key is wrapped with `crypto_box_seal`; sender authentication is left to signatures (§10) |
| Chunked AEAD with truncation / reordering detection; loop until `TAG_FINAL`, refuse early end or trailing data; AAD per chunk; automatic rekeying | [libsodium secretstream](https://doc.libsodium.org/secret-key_cryptography/secretstream) | payload is secretstream, FINAL enforced, no trailing bytes, header MAC as AAD, no manual rekey |
| Secret material in `sodium_malloc` (guard pages, excluded from dumps); `mlock` can fail; disable core dumps and swap | [libsodium memory management](https://doc.libsodium.org/memory_management) | keys and plaintext in `sodium_malloc`; core dumps disabled in confidential mode; swap is an operator matter (§10) |
| Subkeys from one master key with distinct contexts | [libsodium key derivation](https://doc.libsodium.org/key_derivation) | header-MAC and payload keys are KDF subkeys of the file key |
| Random nonces are safe with XChaCha20's 192-bit nonce | [XChaCha20-Poly1305 construction](https://doc.libsodium.org/secret-key_cryptography/aead/chacha20-poly1305/xchacha20-poly1305_construction) | secretstream draws its nonce at random per file key |
| One file key per file, one stanza per recipient, header MAC derived from the file key, chunked payload with a last-chunk flag | [age format (C2SP)](https://github.com/C2SP/C2SP/blob/main/age.md) | same structure; libsodium primitives instead of HKDF / ChaCha20-Poly1305 / HMAC-SHA-256 because libsodium is already linked and audited in gtopt; a recipient id is kept (age warns it removes recipient anonymity — acceptable: the recipients are known parties) |
| Key-usage separation, cryptoperiods (≤ 2 years for a key-transport private key), documented compromise recovery | [NIST SP 800-57 Part 1 Rev. 5](https://nvlpubs.nist.gov/nistpubs/SpecialPublications/NIST.SP.800-57pt1r5.pdf) | encryption key separate from every signing key; rotation and compromise guidance in §4 |
| AEAD nonce uniqueness; deterministic key wrap as an alternative | [NIST SP 800-38D](https://csrc.nist.gov/pubs/sp/800/38/d/final), [NIST SP 800-38F](https://csrc.nist.gov/pubs/sp/800/38/f/final) | fresh random file key per file; XChaCha20-Poly1305 is not a NIST-approved algorithm ([IETF draft](https://datatracker.ietf.org/doc/draft-irtf-cfrg-xchacha/)): a FIPS profile (AES-256-GCM / HPKE) would be a new suite id |
| Envelope encryption: per-object data key wrapped by a long-lived key, stored with the data; rotate the wrapping key; re-wrap rather than re-encrypt | [AWS KMS cryptography](https://docs.aws.amazon.com/kms/latest/developerguide/kms-cryptography.html), [Google Cloud envelope encryption](https://docs.cloud.google.com/kms/docs/envelope-encryption) | the file key is the data key, the operator key the key-encryption key; overlap during rotation with two stanzas |
| Multi-recipient: encrypt once, wrap the content key per recipient | [RFC 5652 (CMS)](https://www.rfc-editor.org/rfc/rfc5652.html), [RFC 9180 (HPKE)](https://www.rfc-editor.org/rfc/rfc9180.html), age | one file, up to 16 stanzas (operator + regulator), not one file per recipient |
| Key commitment: a non-committing AEAD lets one ciphertext open differently under two wrapped keys ("invisible salamanders") | [Salamanders in S/MIME](https://lutrasecurity.com/en/articles/salamander-mime/), [CVE-2025-14763](https://www.miggo.io/vulnerability-database/cve/CVE-2025-14763) | the keyed header MAC commits to the file key and is checked before any chunk |
| Bid data: confidential to the submitter, released masked and late; market monitors and regulators may see it | [PJM data availability](https://www.pjm.com/markets-and-operations/etools/data-miner-2/data-availability), [CAISO bid data release](https://www.caiso.com/Documents/PublicRelease-ISOBidData.pdf), [AEMO MMS data model](https://nemweb.com.au/Reports/Current/MMSDataModelReport/Electricity/Electricity%20Data%20Model%20Report_files/Elec10.htm), [ERCOT reports](https://www.ercot.com/mktinfo/reports), [EU REMIT / ACER confidentiality](https://edps.europa.eu/sites/edp/files/publication/15-10-02_exchange_of_information_acer_en.pdf) | prices and non-awarded offers sealed, awarded MW and clearing prices public; a regulator is an optional recipient; a delayed / masked release is an operator process on top of the sealed audit (§10) |

## 10. Limitations and decisions

Design decisions:

- **Regulator access**: a regulator is an optional `seal_recipients`
  entry and then reads every sealed output (audit, rejects, snapshots,
  and all outputs with `encrypt_outputs`).  gtopt has no delayed or
  masked public release.
- **Sender authentication**: bidder Ed25519 (minisign) signatures over
  the ciphertext against an operator allow-list
  ([threat model](#1-threat-model)).  Signing keys and encryption keys
  are separate.
- **No override of confidential market mode**: no option, CLI flag or
  JSON setting writes an LP / MPS file, a solver log or an IIS of a run
  with sealed inputs.  Debug a case in the clear (plaintext is the
  validation mode).
- **Run metadata stays in plaintext** under `encrypt_outputs`
  (`solution.csv`, `solver_status.json`, `pricing.csv`, manifest,
  certificate, logs); none holds an offer value.
- **Price-derived outputs are sealed by default**: requirement duals,
  reduced costs, priority / cap-penalty duals, payments, the clearing
  price and the objective (`solution.csv` keeps the column empty).
  Awarded MW, requirements and energy LMPs stay public; under
  co-optimization an LMP carries an indirect reserve signal.
  `reserve_market_options.publish_requirement_dual: true` publishes the
  requirement duals and the clearing price for markets with a uniform
  published price.
- **Every dual is sealed, deny-by-default, except the Bus and Line
  duals** (energy LMPs and their differences).  This also seals water
  values, emission duals and every other dual of a confidential run;
  there is no exception list (an exception mechanism, if ever added, is
  an explicit opt-in list option, off by default).  Every reduced cost
  is sealed too.
- **SDDP and cascade are refused** in confidential mode (start-up
  error): they print and store per-iteration bounds and cut intercepts
  (the objective).  Only the monolithic method runs with sealed inputs.
- **The key never comes from an environment variable**: the environment
  may name the key FILE (`GTOPT_DECRYPT_KEY_FILE`), never hold the key.
- **`gtopt_check_output` may decrypt**: with the
  operator key file it reads sealed outputs in memory, so the post-run
  validation (negative LMPs and their A / B attribution) also covers
  confidential runs.  It shows no value read from a sealed
  price-revealing file in the clear; under `encrypt_outputs` no dual
  value at all and no per-bus LMP (bus LMPs only as averages, counts and
  shares; binding reserve zones / user constraints named, never their
  duals), and it seals its summary JSON under `encrypt_outputs` (to the
  operator + `seal_recipients`, matched to the key ids of a sealed
  output; else a redacted summary).  Without the key it reports each
  check it cannot run as `SKIPPED`.

Limitations:

- **Swap and hibernation** can still page plaintext to disk when `mlock`
  fails (RLIMIT_MEMLOCK); run on hosts with encrypted swap or none.
- **Process memory**: the parsed book (offer arrays, LP coefficients) lives
  in ordinary heap memory for the whole run; only the decrypted file
  buffers are guarded.
- **Core dumps** come back for a later run of the same process only (a
  library host); the gtopt binary exits after one run.
- The SDDP / cascade methods skip the stage-2 settlement (as without
  encryption); their stage-1 awards follow the same public / sealed split.
