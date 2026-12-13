# gtopt-cuts — inspect, verify, certify and transform cut files

`gtopt-cuts` works on auditable gtopt Benders cut files: a text cut
file `<cuts>.csv` with its manifest `<cuts>.csv.manifest.json` and the
minisign (Ed25519) signature of the manifest, or a Parquet cut file with
the manifest and signature embedded.  Both formats share one canonical
payload hash, computed the same way by gtopt (C++) and by this tool.

The file format, the manifest, the verification policy of gtopt
(`integrity_options.cut_verify`) and the splice arithmetic are described
in [Cut auditing](../cut-auditing.md).

## Installation

```bash
pip install ./scripts
gtopt-cuts --help
```

Only `certify --validate` runs the compiled `gtopt` binary.

## Sub-commands

| Sub-command | Purpose |
|-------------|---------|
| `keygen --secret K.key --public K.pub` | New Ed25519 key pair (minisign format).  The secret key is written with mode 0600; never commit it |
| `inspect CUTS [--json]` | Manifest summary, state table and lineage chain (`--json`: the raw manifest) |
| `verify CUTS [--trust-dir DIR] [--strict]` | Payload hash and signature; exit 1 under `--strict` if the file is not trusted |
| `certify CUTS --key K.key [...]` | Check the states against a case, optionally validate, then sign |
| `transform CUTS -o OUT [...]` | Write a transformed copy (`origin = transform`, uncertified until certified) |
| `convert CUTS OUT [--to text\|parquet]` | Text <-> Parquet; the manifest and signature are copied byte for byte |

`-v`, `--verbose` (before the sub-command) enables INFO logs.

## `certify` options

| Option | Meaning |
|--------|---------|
| `--key FILE` | Unencrypted minisign secret key (required) |
| `--case JSON` | Planning JSON the cuts must fit (states must exist) |
| `--allow-missing` | Certify despite compatibility issues with `--case` |
| `--origin NAME` | Origin recorded for a file without a manifest |
| `--validate` | Costly lower-bound check: solve the tail case at sampled storage states and check that no cut exceeds the cost-to-go |
| `--tail-case JSON` | Tail planning JSON for `--validate` |
| `--gtopt BIN` | gtopt binary for `--validate` |
| `--samples N` | Sampled states for `--validate` (default 3) |

## `transform` options

| Option | Meaning |
|--------|---------|
| `-o`, `--output FILE` | Output file (required) |
| `--auto` | Splice from the manifests (the same plan gtopt applies on load) |
| `--target JSON ...` | Target planning JSON file(s) |
| `--scale F` | Manual factor on rhs and coefficients |
| `--phase-map P` | Source phase to use (`"5"` or `"5:2"`) |
| `--state-map M` | Renames `src:tgt,...`; `src:-` drops a state |
| `--source-discount-rate R` | Source annual discount rate |
| `--target-discount-rate R` | Target annual discount rate |
| `--target-discount {stage,annual}` | Target PV factor: the annual factor times the stage `discount_factor` override (`stage`, default) or the annual factor only (`annual`) |
| `--pv-offset-hours H` | Hours from the source start to the target start |
| `--target-currency C` | Target currency |
| `--missing-state {drop,fail}` | Unmatched source states: drop with a warning, or fail |
| `--role {boundary,hot-start}` | `boundary`: select one phase; `hot-start`: keep and map every phase |
| `--to {text,parquet}` | Output format (default: from the suffix) |

## Example

```bash
gtopt-cuts keygen --secret me.key --public me.pub
gtopt-cuts inspect boundary_cuts.csv
gtopt-cuts certify boundary_cuts.csv --key me.key --case case.json
gtopt-cuts verify boundary_cuts.csv --trust-dir keys/ --strict
gtopt-cuts transform src_cuts.csv -o boundary.csv --auto --target case.json
gtopt-cuts convert boundary.csv boundary.parquet
```

## See also

- [Cut auditing](../cut-auditing.md)
- [Security](../security.md)
