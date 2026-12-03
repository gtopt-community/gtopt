# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Independent verifier for the gtopt run manifest (``gtopt_manifest.json``).

The C++ side records the SHA-256 of every file a run read (see
``include/gtopt/run_manifest.hpp``).  This module re-hashes those files
with :mod:`hashlib` (no gtopt code involved) and reports every
difference: a changed, missing or unhashed input, a model input
(``gtopt_state.json``) whose hash no longer matches ``model_input_hash``,
an ``inputs_digest`` that does not follow from the listed hashes, and --
with ``check_outputs`` -- Parquet outputs or a ``solver_status.json``
that carry another run's ``manifest_id``.
"""

from __future__ import annotations

import hashlib
import json
import struct
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

MANIFEST_FORMAT = "gtopt-run-manifest"
MANIFEST_FILE = "gtopt_manifest.json"
METADATA_KEY = "gtopt.manifest_id"
CUT_CHAIN_KEY = "gtopt.cut_chain"
_CHUNK = 1 << 20


class ManifestError(ValueError):
    """A manifest that cannot be read or is not a gtopt run manifest."""


@dataclass(frozen=True)
class Finding:
    """One verification result."""

    status: str  # ok | changed | missing | unhashed | mismatch
    role: str
    path: str
    expected: str = ""
    actual: str = ""

    @property
    def ok(self) -> bool:
        """True when the item verified."""
        return self.status == "ok"


@dataclass
class VerifyReport:
    """Result of :func:`verify_manifest`."""

    manifest_id: str
    findings: list[Finding] = field(default_factory=list)

    @property
    def ok(self) -> bool:
        """True when every finding verified."""
        return all(f.ok for f in self.findings)

    def problems(self) -> list[Finding]:
        """Findings that did not verify."""
        return [f for f in self.findings if not f.ok]


def sha256_file(path: Path) -> str:
    """SHA-256 of a file, streamed in 1 MiB chunks."""
    h = hashlib.sha256()
    with path.open("rb") as fh:
        while chunk := fh.read(_CHUNK):
            h.update(chunk)
    return h.hexdigest()


def load_manifest(path: Path) -> dict[str, Any]:
    """Read and sanity-check a manifest file."""
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except json.JSONDecodeError as exc:
        raise ManifestError(f"{path}: not valid JSON ({exc})") from exc
    if not isinstance(data, dict) or data.get("format") != MANIFEST_FORMAT:
        raise ManifestError(f"{path}: not a gtopt run manifest")
    if not data.get("manifest_id"):
        raise ManifestError(f"{path}: empty manifest_id")
    for key in ("inputs", "process_inputs"):
        if not isinstance(data.get(key, []), list):
            raise ManifestError(f"{path}: '{key}' is not a list")
    return data


def inputs_digest(entries: list[dict[str, Any]]) -> str:
    """Recompute ``inputs_digest`` from run-scope entries.

    Same canonical form as ``RunManifest::inputs_digest``: lines
    ``role NUL abs_path NUL sha256 LF`` sorted by ``role NUL abs_path``
    (byte order).
    """
    keyed = sorted(
        entries,
        key=lambda e: (str(e["role"]) + "\0" + str(e["abs_path"])).encode(),
    )
    h = hashlib.sha256()
    for e in keyed:
        h.update(f"{e['role']}\0{e['abs_path']}\0{e['sha256']}\n".encode())
    return h.hexdigest()


def _rebase(path: str, rebase: list[tuple[str, str]]) -> str:
    for old, new in rebase:
        if path == old or path.startswith(old.rstrip("/") + "/"):
            return new + path[len(old) :]
    return path


def _resolve(entry: dict[str, Any], rebase: list[tuple[str, str]]) -> Path:
    return Path(_rebase(str(entry.get("abs_path") or entry["path"]), rebase))


def _check_file(
    role: str, path: Path, expected: str, label: str | None = None
) -> Finding:
    shown = label if label is not None else str(path)
    if not expected:
        return Finding("unhashed", role, shown)
    if not path.is_file():
        return Finding("missing", role, shown, expected)
    actual = sha256_file(path)
    if actual != expected:
        return Finding("changed", role, shown, expected, actual)
    return Finding("ok", role, shown, expected, actual)


def _bits(value: float) -> str:
    return f"{struct.unpack('<Q', struct.pack('<d', value))[0]:016x}"


def cut_chain(rows: list[dict[str, Any]], manifest_id: str) -> str:
    """Recompute the cut hash chain of a cut file (see sddp_cut_parquet.cpp).

    ``head_0 = SHA-256("gtopt-cut-chain-v1" NUL manifest_id)`` and
    ``head_i = SHA-256(head_{i-1} || row_i)`` over the rows in file order.
    """
    head = hashlib.sha256(f"gtopt-cut-chain-v1\0{manifest_id}".encode()).hexdigest()
    for r in rows:
        row = (
            f"{int(r['type'])}|{int(r['scene'])}|{int(r['phase'])}|"
            f"{int(r['iteration'])}|{int(r['extra'])}|{_bits(float(r['rhs']))}|"
        )
        for c in r["coeffs"] or []:
            row += f"{c['cls']}:{c['var']}:{int(c['uid'])}={_bits(float(c['val']))};"
        row += "\n"
        head = hashlib.sha256((head + row).encode()).hexdigest()
    return head


def _check_outputs(
    data: dict[str, Any], output_dir: Path, findings: list[Finding]
) -> None:
    """Parquet ``gtopt.manifest_id`` metadata, cut chains, the audit block."""
    manifest_id = str(data["manifest_id"])
    import pyarrow.parquet as pq  # pylint: disable=import-outside-toplevel

    # Hive-partitioned outputs are directories named ``*.parquet``; only
    # the data files carry metadata.
    for pq_file in sorted(p for p in output_dir.rglob("*.parquet") if p.is_file()):
        meta = pq.read_metadata(pq_file).metadata or {}
        got = meta.get(METADATA_KEY.encode(), b"").decode()
        status = "ok" if got == manifest_id else "mismatch"
        findings.append(Finding(status, "output", str(pq_file), manifest_id, got))
        chain = meta.get(CUT_CHAIN_KEY.encode(), b"").decode()
        if chain:
            actual = cut_chain(pq.read_table(pq_file).to_pylist(), got)
            findings.append(
                Finding(
                    "ok" if actual == chain else "mismatch",
                    "cut_chain",
                    str(pq_file),
                    chain,
                    actual,
                )
            )

    status_file = output_dir / "solver_status.json"
    if status_file.is_file():
        audit = json.loads(status_file.read_text(encoding="utf-8")).get("audit", {})
        got = str(audit.get("manifest_id", ""))
        status = "ok" if got == manifest_id else "mismatch"
        findings.append(
            Finding(status, "solver_status", str(status_file), manifest_id, got)
        )


def verify_manifest(
    manifest_path: Path,
    *,
    rebase: list[tuple[str, str]] | None = None,
    check_process: bool = True,
    check_outputs: bool = False,
) -> VerifyReport:
    """Re-hash every file listed in a manifest and report differences.

    Args:
        manifest_path: the ``gtopt_manifest.json`` to verify.
        rebase: ``(old_prefix, new_prefix)`` pairs applied to recorded
            absolute paths (a case copied to another machine).
        check_process: also verify the gtopt binary and solver plugins.
        check_outputs: also check that the Parquet outputs and the
            ``solver_status.json`` next to the manifest carry its id.
    """
    rebase = rebase or []
    data = load_manifest(manifest_path)
    report = VerifyReport(manifest_id=str(data["manifest_id"]))
    findings = report.findings

    entries = list(data.get("inputs", []))
    for e in entries:
        findings.append(
            _check_file(str(e["role"]), _resolve(e, rebase), str(e["sha256"]))
        )
    if check_process:
        for e in data.get("process_inputs", []):
            findings.append(
                _check_file(str(e["role"]), _resolve(e, rebase), str(e["sha256"]))
            )

    # The digest must follow from the listed hashes (a hand-edited list
    # with a stale digest is caught here).
    recorded = str(data.get("inputs_digest", ""))
    actual_digest = inputs_digest(entries)
    findings.append(
        Finding(
            "ok" if recorded == actual_digest else "mismatch",
            "inputs_digest",
            str(manifest_path),
            recorded,
            actual_digest,
        )
    )

    model = data.get("model_input") or {}
    if model.get("path"):
        state = Path(_rebase(str(model["path"]), rebase))
        findings.append(
            _check_file("model_input", state, str(data.get("model_input_hash", "")))
        )
        if state.is_file() and isinstance(data.get("options"), dict):
            state_options = json.loads(state.read_text(encoding="utf-8")).get(
                "options", {}
            )
            same = state_options == data["options"]
            findings.append(
                Finding(
                    "ok" if same else "mismatch",
                    "options",
                    str(state),
                    "manifest options",
                    "equal" if same else "differ",
                )
            )

    if check_outputs:
        _check_outputs(data, manifest_path.parent, findings)
    return report


def _entry_map(data: dict[str, Any]) -> dict[tuple[str, str], str]:
    return {
        (str(e["role"]), str(e["path"])): str(e["sha256"])
        for e in data.get("inputs", [])
    }


def diff_manifests(a_path: Path, b_path: Path) -> list[Finding]:
    """Input-level differences between two manifests (run A vs run B).

    Inputs are matched on ``(role, path as opened)``, so two runs of the
    same case from different directories compare.  Only differences are
    returned; ``expected`` is A's hash, ``actual`` B's.
    """
    a = load_manifest(a_path)
    b = load_manifest(b_path)
    ma, mb = _entry_map(a), _entry_map(b)
    out: list[Finding] = []
    for key in sorted(ma.keys() | mb.keys()):
        role, path = key
        if key not in mb:
            out.append(Finding("removed", role, path, ma[key], ""))
        elif key not in ma:
            out.append(Finding("added", role, path, "", mb[key]))
        elif ma[key] != mb[key]:
            out.append(Finding("changed", role, path, ma[key], mb[key]))
    for name in ("model_input_hash", "options_sha256"):
        va, vb = str(a.get(name, "")), str(b.get(name, ""))
        if va != vb:
            out.append(Finding("changed", name, "", va, vb))
    sa = a.get("solver") or {}
    sb = b.get("solver") or {}
    if sa != sb:
        out.append(Finding("changed", "solver", "", json.dumps(sa), json.dumps(sb)))
    ga = (a.get("gtopt") or {}).get("revision", "")
    gb = (b.get("gtopt") or {}).get("revision", "")
    if ga != gb:
        out.append(Finding("changed", "gtopt_revision", "", str(ga), str(gb)))
    return out
