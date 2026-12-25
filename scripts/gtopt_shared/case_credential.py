# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Input-case credential ``gtopt_case.cred.json``: writer side.

Every converter writes, next to the planning JSON, a credential that pins
the SHA-256 of every input file of the case plus its provenance (tool,
version, author, creation time, source data), optionally signed with a
minisign Ed25519 key (``--case-sign-key``).  gtopt verifies it on load
(``integrity_options.input_verify``); ``gtopt-case`` certifies, verifies
and inspects it.  The format is the twin of the cut-file manifest
(same ``producer`` / ``certification`` member names, same signature
stack); the full definition is in ``docs/design/certification-spec.md``.

Converters get the credential for free: :func:`gtopt_shared.json_planning.
write_planning` calls :func:`emit_case_credential` after writing the JSON,
with the process-wide settings of :func:`configure` (defaults: unsigned,
tool = the program name, author from ``git config user.name`` or
``$USER``).  ``--no-case-credential`` turns it off.
"""

from __future__ import annotations

import argparse
import getpass
import hashlib
import json
import logging
import os
import shutil
import subprocess
import sys
from dataclasses import dataclass, field
from datetime import datetime, timezone
from importlib import metadata
from pathlib import Path
from typing import Any, Iterable

from gtopt_shared.atomic_write import write_bytes_atomic
from gtopt_shared.json_input import is_json_name, load_json, resolve_json_path

logger = logging.getLogger(__name__)

CREDENTIAL_FORMAT = "gtopt-case-credential"
CREDENTIAL_FORMAT_VERSION = 1
CREDENTIAL_FILE_NAME = "gtopt_case.cred.json"
SIGNATURE_SUFFIX = ".minisig"
SUMS_FILE_NAME = "SHA256SUMS"
STATEMENT_TYPE = "https://in-toto.io/Statement/v1"
_SPEC_URL = (
    "https://github.com/gtopt-community/gtopt/blob/master/docs/design/"
    "certification-spec.md"
)
CREDENTIAL_PREDICATE_TYPE = _SPEC_URL + "#case-credential-v1"
RUN_PREDICATE_TYPE = _SPEC_URL + "#run-certificate-v1"
DERIVED_PREDICATE_TYPE = _SPEC_URL + "#derived-input-v1"

#: Roles hashed by gtopt in every security tier (small text files); the
#: others are data tables, hashed only in the ``full`` tier or compared
#: with the run-manifest hashes.  Mirrors ``case_cred::cheap_role``.
CHEAP_ROLES = frozenset({"planning_json", "system_file", "pampl", "solver_param_file"})

_TABLE_SUFFIXES = (
    ".parquet",
    ".csv",
    ".csv.gz",
    ".csv.zst",
    ".parquet.zst",
    ".csv.lz4",
    ".feather",
    ".arrow",
)
_REF_SUFFIXES = (
    ".pampl",
    ".json",
    ".json.gz",
    ".json.zst",
    ".csv",
    ".parquet",
    ".prm",
)


def sha256_file(path: Path) -> str:
    """SHA-256 (hex) of a file, streamed in 1 MiB chunks."""
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def utc_now() -> str:
    """Current UTC time as ``YYYY-MM-DDTHH:MM:SSZ``."""
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def sums_text(path_sha: Iterable[tuple[str, str]]) -> str:
    """GNU ``sha256sum`` text: ``<sha256>  <path>\\n`` lines sorted by path.

    Paths are sorted by their UTF-8 bytes (``attestation::sha256sums_text``).
    """
    rows = sorted(path_sha, key=lambda t: t[0].encode("utf-8"))
    return "".join(f"{sha}  {path}\n" for path, sha in rows)


def sums_safe_path(path: str) -> bool:
    """Relative ``/`` path with no backslash, newline or ``..`` component."""
    if not path or path.startswith("/") or any(c in path for c in "\\\n\r"):
        return False
    return all(part not in ("", "..") for part in path.split("/"))


def inputs_digest(subjects: Iterable[dict[str, Any]]) -> str:
    """SHA-256 of the ``SHA256SUMS`` text of the in-toto ``subject`` list."""
    text = sums_text((e["name"], e["digest"]["sha256"]) for e in subjects)
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def source_hash(files: Iterable[Path], root: Path | None = None) -> str:
    """SHA-256 over the sorted ``name NUL sha256 LF`` lines of source files.

    ``name`` is the path relative to ``root`` (default: the file name).
    """
    lines = []
    for f in files:
        name = f.relative_to(root).as_posix() if root else f.name
        lines.append(f"{name}\0{sha256_file(f)}\n")
    h = hashlib.sha256()
    for line in sorted(lines):
        h.update(line.encode())
    return h.hexdigest()


def default_author() -> str:
    """``git config user.name``, else ``$USER`` (never an e-mail address)."""
    git = shutil.which("git")
    try:
        out = subprocess.run(  # noqa: S603 - fixed argument list, no shell
            [git or "git", "config", "user.name"],
            capture_output=True,
            text=True,
            timeout=5,
            check=False,
        ).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        out = ""
    if out and "@" not in out:
        return out
    try:
        return getpass.getuser()
    except (OSError, KeyError):
        return os.environ.get("USER", "unknown")


def tool_version(base: str | None = None) -> str:
    """Package version, plus ``git describe`` of the scripts checkout."""
    if base is None:
        try:
            base = metadata.version("gtopt-scripts")
        except metadata.PackageNotFoundError:
            base = "unknown"
    git = shutil.which("git")
    try:
        desc = subprocess.run(  # noqa: S603 - fixed argument list, no shell
            # --dirty refreshes the index under index.lock; killed by the
            # timeout it would leave the lock behind and block the checkout.
            [
                git or "git",
                "--no-optional-locks",
                "describe",
                "--always",
                "--dirty",
                "--tags",
            ],
            cwd=Path(__file__).resolve().parent,
            capture_output=True,
            text=True,
            timeout=5,
            check=False,
        ).stdout.strip()
    except (OSError, subprocess.SubprocessError):
        desc = ""
    return f"{base}+{desc}" if desc else base


@dataclass
class CredentialSettings:
    """Process-wide credential settings of a converter run."""

    enabled: bool = True
    tool: str = ""
    version: str = ""
    author: str = ""
    source: str = ""
    source_files: list[Path] = field(default_factory=list)
    source_root: Path | None = None
    sign_key: str | None = None
    expires_at: str = ""


_SETTINGS = CredentialSettings()


def settings() -> CredentialSettings:
    """The current process-wide settings."""
    return _SETTINGS


def reset_settings() -> None:
    """Back to the defaults (tests)."""
    global _SETTINGS  # pylint: disable=global-statement
    _SETTINGS = CredentialSettings()


def add_case_credential_arguments(parser: argparse.ArgumentParser) -> None:
    """``--author``, ``--case-sign-key``, ``--no-case-credential``."""
    group = parser.add_argument_group("case credential")
    group.add_argument(
        "--author",
        default=None,
        help=(
            "Author recorded in the case credential gtopt_case.cred.json "
            "(default: git config user.name, else $USER)."
        ),
    )
    group.add_argument(
        "--case-sign-key",
        dest="case_sign_key",
        metavar="PATH",
        default=None,
        help=(
            "Unencrypted minisign secret key (gtopt-case keygen): sign the "
            "case credential (status 'certified').  Without it the "
            "credential is written unsigned.  Never commit the key."
        ),
    )
    group.add_argument(
        "--no-case-credential",
        dest="case_credential",
        action="store_false",
        default=True,
        help="Do not write the case credential gtopt_case.cred.json.",
    )


def configure(
    args: argparse.Namespace | dict[str, Any] | None = None,
    **overrides: Any,
) -> CredentialSettings:
    """Set the process-wide settings from parsed args and keyword overrides.

    Recognised keys: ``author``, ``case_sign_key``, ``case_credential``
    (enabled) and every :class:`CredentialSettings` field as override.
    """
    data = vars(args) if isinstance(args, argparse.Namespace) else dict(args or {})
    s = _SETTINGS
    if data.get("author"):
        s.author = str(data["author"])
    if data.get("case_sign_key"):
        s.sign_key = str(data["case_sign_key"])
    if "case_credential" in data and data["case_credential"] is not None:
        s.enabled = bool(data["case_credential"])
    for key, value in overrides.items():
        if not hasattr(s, key):
            raise TypeError(f"unknown credential setting '{key}'")
        setattr(s, key, value)
    return s


def _role_for(path: Path) -> str:
    name = path.name.lower()
    if name.endswith(".pampl"):
        return "pampl"
    if name.endswith(".prm"):
        return "solver_param_file"
    if is_json_name(name):
        return "system_file"
    if name.endswith(_TABLE_SUFFIXES):
        return "input_table"
    return "data_file"


def _iter_strings(node: Any, key: str = "") -> Iterable[tuple[str, str]]:
    if isinstance(node, dict):
        for k, v in node.items():
            yield from _iter_strings(v, str(k))
    elif isinstance(node, list):
        for v in node:
            yield from _iter_strings(v, key)
    elif isinstance(node, str):
        yield key, node


def _skip(path: Path) -> bool:
    name = path.name
    return name in (
        CREDENTIAL_FILE_NAME,
        CREDENTIAL_FILE_NAME + SIGNATURE_SUFFIX,
        SUMS_FILE_NAME,
        SUMS_FILE_NAME + SIGNATURE_SUFFIX,
    ) or name.endswith(".tmp")


def collect_case_files(
    planning_json: Path, planning: dict[str, Any] | None = None
) -> list[tuple[str, Path]]:
    """``(role, absolute path)`` of every input file of the case.

    The planning JSON, every file under its ``input_directory`` (resolved
    against the JSON directory, as gtopt does), the ``solvers/*.prm`` next
    to it, and every existing file a string value of the planning names
    (PAMPL, ``system_file``, ``cuts_file``, ...).
    """
    planning_json = planning_json.resolve()
    base = planning_json.parent
    if planning is None:
        planning = load_json(planning_json)
    options = planning.get("options", {}) if isinstance(planning, dict) else {}
    input_dir = base / str(options.get("input_directory", "input"))
    out_dir = base / str(options.get("output_directory", "output"))

    found: dict[Path, str] = {planning_json: "planning_json"}
    if input_dir.is_dir():
        for f in sorted(input_dir.rglob("*")):
            if not f.is_file() or _skip(f):
                continue
            rf = f.resolve()
            if out_dir.is_dir() and out_dir.resolve() in rf.parents:
                continue
            if rf == planning_json:
                continue
            found.setdefault(rf, _role_for(rf))
    solvers = base / "solvers"
    if solvers.is_dir():
        for f in sorted(solvers.glob("*.prm")):
            found.setdefault(f.resolve(), "solver_param_file")
    for key, value in _iter_strings(planning):
        if not value.lower().endswith(_REF_SUFFIXES) or len(value) > 4096:
            continue
        for root in (base, input_dir):
            cand = Path(value) if Path(value).is_absolute() else root / value
            # A named x.json stored as x.json.zst: certify the file gtopt
            # reads (its bytes on disk, compressed).
            cand = resolve_json_path(cand)
            if cand.is_file() and not _skip(cand):
                role = "boundary_cuts" if key == "cuts_file" else _role_for(cand)
                found[cand.resolve()] = role
                break
    return sorted(((role, p) for p, role in found.items()), key=lambda t: str(t[1]))


def _cut_entry(csv_path: Path, rel: str) -> dict[str, Any] | None:
    manifest = Path(str(csv_path) + ".manifest.json")
    if not manifest.is_file():
        return None
    raw = manifest.read_bytes()
    try:
        payload = json.loads(raw).get("payload", {}).get("canonical_sha256", "")
    except (ValueError, AttributeError):
        return None
    if not payload:
        return None
    return {
        "cut_manifest_id": hashlib.sha256(raw).hexdigest(),
        "payload_sha256": payload,
        "path": rel,
    }


#: Storage classes whose end-of-phase state (``efin``) is a cut state, by
#: planning array, with the unit gtopt writes in its cut manifests
#: (``cuts::state_unit`` in ``source/cut_audit.cpp``).
STATE_UNIT_CLASSES = (
    ("reservoir_array", "Reservoir", "hm3"),
    ("volume_right_array", "VolumeRight", "hm3"),
    ("battery_array", "Battery", "MWh"),
)


def state_variables(planning: dict[str, Any]) -> list[dict[str, Any]]:
    """``predicate.state_variables`` of a planning: the cut states + units.

    One entry per reservoir, volume right and battery of ``system``
    (``class``, ``name``, ``uid``, ``attribute`` = ``efin``, ``unit``); a
    gtopt run with ``input_verify = warn | strict`` compares the state
    units of every cut file it loads with these.
    """
    system = planning.get("system") if isinstance(planning, dict) else None
    out: list[dict[str, Any]] = []
    if not isinstance(system, dict):
        return out
    for array, cls, unit in STATE_UNIT_CLASSES:
        for e in system.get(array) or []:
            if not isinstance(e, dict) or not e.get("name"):
                continue
            out.append(
                {
                    "class": cls,
                    "name": str(e["name"]),
                    "uid": e.get("uid", -1),
                    "attribute": "efin",
                    "unit": unit,
                }
            )
    return out


def _relpath(path: Path, base: Path) -> str:
    return os.path.relpath(path, base).replace(os.sep, "/")


# pylint: disable-next=too-many-arguments,too-many-locals
def build_credential(
    planning_json: Path,
    *,
    tool: str,
    version: str,
    author: str,
    source: str = "",
    source_hash_value: str = "",
    planning: dict[str, Any] | None = None,
    extra_files: Iterable[tuple[str, Path]] = (),
    expires_at: str = "",
    created_at: str | None = None,
    state_units: bool = True,
) -> dict[str, Any]:
    """Credential dict for the case of ``planning_json`` (not written).

    ``state_units`` records the units of the case's state variables
    (``predicate.state_variables``, see :func:`state_variables`) when the
    case has any; without it (or without storage) the member is left out,
    as in credentials written before it existed.
    """
    planning_json = Path(planning_json).resolve()
    base = planning_json.parent
    if planning is None:
        planning = load_json(planning_json)
    files = collect_case_files(planning_json, planning)
    seen = {p for _, p in files}
    for role, p in extra_files:
        rp = Path(p).resolve()
        if rp not in seen:
            files.append((role, rp))
            seen.add(rp)
    inputs: list[dict[str, Any]] = []
    subject: list[dict[str, Any]] = []
    cuts: list[dict[str, Any]] = []
    for role, p in files:
        rel = _relpath(p, base)
        if not sums_safe_path(rel):
            logger.warning("case credential: %s left out (unsafe name)", rel)
            continue
        sha = sha256_file(p)
        inputs.append({"path": rel, "role": role, "size": p.stat().st_size})
        subject.append({"name": rel, "digest": {"sha256": sha}})
        if role == "boundary_cuts":
            entry = _cut_entry(p, rel)
            if entry is not None:
                cuts.append(entry)
    inputs.sort(key=lambda e: str(e["path"]).encode("utf-8"))
    subject.sort(key=lambda e: str(e["name"]).encode("utf-8"))
    predicate: dict[str, Any] = {
        "format": CREDENTIAL_FORMAT,
        "format_version": CREDENTIAL_FORMAT_VERSION,
        "status": "uncertified",
        "certification": {"level": "", "key_id": ""},
        "producer": {
            "tool": tool,
            "version": version,
            "git_sha": "",
            "created_at": created_at or utc_now(),
            "author": author,
        },
        "source": {"description": source, "source_hash": source_hash_value},
        "case": {
            "name": planning_json.stem,
            "planning_files": [_relpath(planning_json, base)],
            "model_options_sha256": "",
        },
        "expires_at": expires_at,
        "inputs": inputs,
        "inputs_digest": inputs_digest(subject),
        "sums_file": SUMS_FILE_NAME,
        "lp_fingerprint": {"level": 0, "cells": []},
        "cuts": cuts,
    }
    states = state_variables(planning or {}) if state_units else []
    if states:  # a case without storage stays byte-identical to before
        predicate["state_variables"] = states
    return {
        "_type": STATEMENT_TYPE,
        "subject": subject,
        "predicateType": CREDENTIAL_PREDICATE_TYPE,
        "predicate": predicate,
    }


def refresh_digest(cred: dict[str, Any]) -> None:
    """Recompute ``predicate.inputs_digest`` after editing ``subject``."""
    cred["subject"].sort(key=lambda e: e["name"].encode("utf-8"))
    cred["predicate"]["inputs"].sort(key=lambda e: e["path"].encode("utf-8"))
    cred["predicate"]["inputs_digest"] = inputs_digest(cred["subject"])


def credential_bytes(cred: dict[str, Any]) -> bytes:
    """Serialised credential (2-space indent, trailing newline)."""
    return (json.dumps(cred, indent=2, ensure_ascii=False) + "\n").encode()


def credential_path_for(planning_json: Path) -> Path:
    """``<dir of planning_json>/gtopt_case.cred.json``."""
    return Path(planning_json).parent / CREDENTIAL_FILE_NAME


def write_credential(
    cred: dict[str, Any],
    path: Path,
    sign_key: str | Path | None = None,
    level: str = "converter",
) -> Path:
    """Write ``cred`` to ``path``; sign it when ``sign_key`` is given.

    Signing sets ``status = certified`` and the ``certification`` member
    before the bytes are signed (the signature covers them).  The
    ``SHA256SUMS`` file of the subjects is written next to it (and signed
    with the same key), so ``minisign -Vm SHA256SUMS`` + ``sha256sum -c
    SHA256SUMS`` check the inputs without gtopt.  Stale signatures of an
    earlier credential are removed.
    """
    path = Path(path)
    sig_path = Path(str(path) + SIGNATURE_SUFFIX)
    sums_path = path.parent / SUMS_FILE_NAME
    sums_sig = Path(str(sums_path) + SIGNATURE_SUFFIX)
    pred = cred["predicate"]
    key = None
    if sign_key:
        # pylint: disable-next=import-outside-toplevel
        from gtopt_cuts.signing import parse_secret_key

        key = parse_secret_key(Path(sign_key).read_text(encoding="ascii"))
        pred["status"] = "certified"
        pred["certification"] = {"level": level, "key_id": key.key_id_hex}
    data = credential_bytes(cred)
    sums = sums_text(
        (e["name"], e["digest"]["sha256"]) for e in cred["subject"]
    ).encode("utf-8")
    path.parent.mkdir(parents=True, exist_ok=True)
    _atomic_write(sums_path, sums)
    _atomic_write(path, data)
    if key is not None:
        # pylint: disable-next=import-outside-toplevel
        from gtopt_cuts.signing import sign

        _atomic_write(sig_path, sign(data, key, path.name).encode("ascii"))
        _atomic_write(sums_sig, sign(sums, key, sums_path.name).encode("ascii"))
    else:
        for stale in (sig_path, sums_sig):
            if stale.exists():
                stale.unlink()
    return path


def _atomic_write(path: Path, data: bytes) -> None:
    write_bytes_atomic(path, data)


def emit_case_credential(
    planning_json: str | Path,
    planning: dict[str, Any] | None = None,
    **overrides: Any,
) -> Path | None:
    """Write the credential of the case at ``planning_json`` per settings.

    ``overrides`` replace :class:`CredentialSettings` fields for this call.
    Returns the credential path, or None when disabled.
    """
    s = CredentialSettings(**{**vars(_SETTINGS), **overrides})
    if not s.enabled:
        return None
    planning_json = Path(planning_json)
    tool = s.tool or Path(sys.argv[0]).name or "unknown"
    src_hash = source_hash(s.source_files, s.source_root) if s.source_files else ""
    cred = build_credential(
        planning_json,
        tool=tool,
        version=s.version or tool_version(),
        author=s.author or default_author(),
        source=s.source,
        source_hash_value=src_hash,
        planning=planning,
        expires_at=s.expires_at,
    )
    path = write_credential(cred, credential_path_for(planning_json), s.sign_key)
    logger.info(
        "wrote case credential %s (%d files, %s)",
        path,
        len(cred["subject"]),
        "signed" if s.sign_key else "unsigned",
    )
    return path
