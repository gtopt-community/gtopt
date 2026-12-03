# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Verify a cut file: manifest, canonical payload hash, signature.

Same checks and messages as ``verify_cut_file`` in ``source/cut_audit.cpp``.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from .canonical import CutFormatError, payload_sha256
from .manifest import (
    ManifestError,
    manifest_path_for,
    parse_manifest,
    sha256_bytes,
    signature_path_for,
)
from .parquet_io import load_cut_file
from .signing import MinisignError, PublicKey, parse_signature, verify
from .units import UnitError, validate_unit


@dataclass
class VerifyReport:  # pylint: disable=too-many-instance-attributes
    """Outcome of :func:`verify_cut_file`."""

    path: Path
    has_manifest: bool = False
    payload_ok: bool = False
    has_signature: bool = False
    signature_ok: bool = False
    key_id: str = ""
    manifest_sha256: str = ""
    payload_sha256: str = ""
    manifest: dict[str, Any] | None = None
    problems: list[str] = field(default_factory=list)
    notes: list[str] = field(default_factory=list)

    @property
    def trusted(self) -> bool:
        """What ``cut_verify = strict`` accepts."""
        return self.has_manifest and self.payload_ok and self.signature_ok

    @property
    def signature_state(self) -> str:
        """no-manifest | unsigned | verified | invalid."""
        if not self.has_manifest:
            return "no-manifest"
        if not self.has_signature:
            return "unsigned"
        return "verified" if self.signature_ok else "invalid"


def verify_cut_file(
    path: str | Path, trusted: list[PublicKey], case_hash: str = ""
) -> VerifyReport:
    """Check the manifest, the payload hash and the manifest signature.

    Works identically on the text CSV, the certified Parquet layout and an
    internal SDDP Parquet file (format auto-detected); the manifest and its
    signature come from the Parquet metadata first, then from the sidecars.
    """
    path = Path(path)
    r = VerifyReport(path=path)
    mpath = manifest_path_for(path)
    try:
        loaded = load_cut_file(path)
    except (OSError, CutFormatError) as exc:
        r.problems.append(str(exc))
        return r
    if loaded.manifest_embedded:
        mpath = Path(f"{path}[gtopt.cut_manifest]")
    if loaded.table is not None:
        r.payload_sha256 = payload_sha256(loaded.table)
    raw = loaded.manifest_raw
    if raw is None:
        r.problems.append(f"no provenance manifest ({mpath}): the file is unaudited")
        return r
    r.has_manifest = True
    r.manifest_sha256 = sha256_bytes(raw)
    try:
        m = parse_manifest(raw.decode("utf-8"))
    except (ManifestError, UnicodeDecodeError) as exc:
        r.problems.append(f"{mpath}: {exc}")
        return r
    r.manifest = m
    pinned = m.get("payload", {}).get("canonical_sha256", "")
    r.payload_ok = loaded.table is not None and pinned == r.payload_sha256
    if not r.payload_ok:
        r.problems.append(
            f"payload hash mismatch: the manifest pins {pinned} but the file "
            f"hashes to {r.payload_sha256} (a coefficient, rhs or row was changed)"
        )
    for problem in _unit_problems(m):
        r.problems.append(problem)
    sraw = loaded.signature_raw
    spath = signature_path_for(path)
    if sraw is None:
        r.problems.append(f"unsigned: no signature {spath}")
    else:
        r.has_signature = True
        try:
            sig = parse_signature(sraw.decode("utf-8", errors="replace"))
            r.key_id = sig.key_id[::-1].hex().upper()
            if not trusted:
                r.problems.append(
                    f"signed by key {r.key_id} but no trusted cut key is configured"
                )
            else:
                verify(raw, sig, trusted)
                r.signature_ok = True
        except MinisignError as exc:
            r.problems.append(f"manifest signature: {exc}")
    other = m.get("case", {}).get("case_hash", "")
    if case_hash and other and other != case_hash:
        r.notes.append(
            "cuts were produced by another case; fine for boundary cuts from "
            "another system"
        )
    return r


def _unit_problems(m: dict[str, Any]) -> list[str]:
    """Manifest unit strings that are not strict catalog expressions."""
    units = m.get("units", {}) or {}
    cands = [("units.currency", str(units.get("currency", "USD") or "USD"))]
    for s in m.get("states", []) or []:
        h = s.get("header", "?")
        for part in ("state", "coefficient"):
            u = (s.get(part) or {}).get("unit")
            if u:
                cands.append((f"state '{h}' {part} unit", str(u)))
    out = []
    for where, u in cands:
        try:
            validate_unit(u)
        except UnitError as exc:
            out.append(f"manifest {where} is not a catalog unit: {exc}")
    return out
