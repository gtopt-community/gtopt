# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_cuts -- auditable, signed Benders cut files.

A text cut file is ``<cuts>.csv`` (payload), ``<cuts>.csv.manifest.json``
(provenance) and ``<cuts>.csv.manifest.json.minisig`` (minisign Ed25519
signature of the manifest).  The same cuts can live in a certified Parquet
file with the manifest and signature in its key-value metadata; both
formats share one canonical payload hash (:mod:`gtopt_cuts.parquet_io`).
The canonical payload hash, the manifest and the splice arithmetic are
byte-compatible with the C++ side
(``include/gtopt/cut_audit.hpp``); both are pinned to the fixtures in
``test/fixtures/cuts``.  See ``docs/cut-auditing.md``.
"""

from .canonical import (
    PAYLOAD_SPEC,
    CutRow,
    CutTable,
    StateKey,
    canonical_number,
    canonical_payload,
    parse_cut_csv,
    parse_state_header,
    payload_sha256,
    read_cut_csv,
    write_cut_csv,
)
from .manifest import (
    MANIFEST_FORMAT,
    manifest_path_for,
    new_manifest,
    signature_path_for,
)
from .emit import write_cut_file
from .parquet_io import detect_format, load_cut_file, read_cut_file, write_cut_parquet

__all__ = [
    "PAYLOAD_SPEC",
    "MANIFEST_FORMAT",
    "CutRow",
    "CutTable",
    "StateKey",
    "canonical_number",
    "canonical_payload",
    "detect_format",
    "load_cut_file",
    "manifest_path_for",
    "new_manifest",
    "parse_cut_csv",
    "parse_state_header",
    "payload_sha256",
    "read_cut_csv",
    "read_cut_file",
    "signature_path_for",
    "write_cut_csv",
    "write_cut_file",
    "write_cut_parquet",
]
