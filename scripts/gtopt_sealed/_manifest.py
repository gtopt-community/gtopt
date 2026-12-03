# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Manifest of a sealed install tree: write it, verify it.

Standard library only: this module runs in every launcher BEFORE anything
else of the tree is imported.

The manifest is an in-toto Statement v1 whose subjects are every regular
file under the prefix (path relative to the prefix, SHA-256), with a SLSA
provenance v1 predicate (``internalParameters.format`` =
``gtopt-sealed-python``), the same shape as the C++ install manifest
(docs/design/certification-spec.md, section 4.3).  ``SEALED-SHA256SUMS``
holds the same digests in GNU ``sha256sum`` format, so an auditor can check
the tree with ``cd <prefix> && sha256sum -c share/gtopt-python/SEALED-SHA256SUMS``
and the signature with ``minisign -V``.

Verification is one pass over the tree: every file is re-hashed (several
threads; ``hashlib`` releases the GIL), and any modified, missing or extra
file, symbolic link, special file, group/world-writable entry or entry
owned by another user than the prefix is a problem.
"""

from __future__ import annotations

import hashlib
import json
import multiprocessing
import os
import stat
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

STATEMENT_TYPE = "https://in-toto.io/Statement/v1"
PREDICATE_TYPE = "https://slsa.dev/provenance/v1"
FORMAT = "gtopt-sealed-python"
FORMAT_VERSION = 1
SPEC_URL = (
    "https://github.com/gtopt-community/gtopt/blob/master/docs/security/"
    "sealed-install.md"
)
STATE_DIR = "share/gtopt-python"
MANIFEST_NAME = "sealed-manifest.json"
SUMS_NAME = "SEALED-SHA256SUMS"
CONFIG_NAME = "sealed.json"
SIG_SUFFIX = ".minisig"

_CHUNK = 1 << 20


class ManifestError(ValueError):
    """The manifest is missing, unreadable or malformed."""


def manifest_path(prefix: Path) -> Path:
    """``<prefix>/share/gtopt-python/sealed-manifest.json``."""
    return prefix / STATE_DIR / MANIFEST_NAME


def unmanifested() -> frozenset[str]:
    """Files under the prefix that the manifest cannot list (itself, ...)."""
    names = (MANIFEST_NAME, SUMS_NAME)
    out = set()
    for n in names:
        out.add(f"{STATE_DIR}/{n}")
        out.add(f"{STATE_DIR}/{n}{SIG_SUFFIX}")
    return frozenset(out)


def safe_rel(name: str) -> bool:
    """Relative ``/`` path without backslash, control character or ``..``."""
    if not name or name.startswith("/"):
        return False
    if any(c in name for c in "\\\n\r\t\0"):
        return False
    return all(part not in ("", ".", "..") for part in name.split("/"))


@dataclass
class Scan:
    """Files of a tree plus what makes the tree unacceptable."""

    files: list[str] = field(default_factory=list)
    problems: list[str] = field(default_factory=list)


def _mode_problem(rel: str, st: os.stat_result, owner: int | None) -> str:
    if st.st_mode & (stat.S_IWGRP | stat.S_IWOTH):
        return (
            f"{rel or '.'}: writable by group or others (mode {st.st_mode & 0o7777:o})"
        )
    if owner is not None and st.st_uid != owner:
        return f"{rel or '.'}: owned by uid {st.st_uid}, the prefix by uid {owner}"
    return ""


def scan_tree(prefix: Path, check_modes: bool = True) -> Scan:
    """Every regular file under *prefix* (sorted relative ``/`` paths).

    Symbolic links and special files are problems (a sealed tree holds
    regular files and directories only); with *check_modes*, so are
    group/world-writable entries and entries not owned by the prefix's
    owner.
    """
    out = Scan()
    try:
        root_st = prefix.stat()
    except OSError as exc:
        raise ManifestError(f"cannot read the install prefix {prefix}: {exc}") from exc
    owner = root_st.st_uid if check_modes else None
    if check_modes:
        why = _mode_problem("", root_st, None)
        if why:
            out.problems.append(why)
    stack = [(prefix, "")]
    while stack:
        directory, rel_dir = stack.pop()
        try:
            entries = list(os.scandir(directory))
        except OSError as exc:
            out.problems.append(f"{rel_dir or '.'}: unreadable ({exc.strerror})")
            continue
        for entry in entries:
            rel = f"{rel_dir}/{entry.name}" if rel_dir else entry.name
            st = entry.stat(follow_symlinks=False)
            if stat.S_ISLNK(st.st_mode):
                out.problems.append(f"{rel}: symbolic link (not allowed)")
                continue
            if check_modes:
                why = _mode_problem(rel, st, owner)
                if why:
                    out.problems.append(why)
            if stat.S_ISDIR(st.st_mode):
                stack.append((Path(entry.path), rel))
            elif stat.S_ISREG(st.st_mode):
                out.files.append(rel)
            else:
                out.problems.append(f"{rel}: not a regular file")
    out.files.sort(key=lambda s: s.encode("utf-8"))
    return out


def hash_file(path: Path) -> str:
    """SHA-256 (hex) of a file, streamed."""
    digest = hashlib.sha256()
    buf = bytearray(_CHUNK)
    view = memoryview(buf)
    with open(path, "rb", buffering=0) as fh:
        while n := fh.readinto(view):
            digest.update(view[:n])
    return digest.hexdigest()


#: Below this many files the hashing stays in-process.
PARALLEL_MIN_FILES = 512


def _hash_chunk(prefix: Path, names: list[str]) -> list[tuple[str, str]]:
    out = []
    for name in names:
        try:
            out.append((name, hash_file(prefix / name)))
        except OSError:
            out.append((name, ""))
    return out


def hash_files(prefix: Path, names: list[str], workers: int = 0) -> dict[str, str]:
    """``{name: sha256}`` of files relative to *prefix* (unreadable: "").

    A full install holds ~25 000 files (~750 MB): SHA-256 is CPU bound and
    the per-file Python work holds the GIL, so threads do not scale.  Large
    sets are hashed by *workers* forked processes (about 6x faster at 8
    workers on a CPU without SHA extensions); a failure to fork falls back
    to hashing in-process.
    """
    if workers <= 0:
        workers = min(8, os.cpu_count() or 1)
    if workers == 1 or len(names) < PARALLEL_MIN_FILES:
        return dict(_hash_chunk(prefix, names))
    chunks = [names[i :: workers * 4] for i in range(workers * 4)]
    try:
        ctx = multiprocessing.get_context("fork")
        with ctx.Pool(workers) as pool:
            parts = pool.starmap(_hash_chunk, [(prefix, c) for c in chunks if c])
    except (OSError, ValueError):
        return dict(_hash_chunk(prefix, names))
    return {name: digest for part in parts for name, digest in part}


def sums_text(digests: dict[str, str]) -> str:
    """GNU ``sha256sum`` text, lines sorted by the paths' UTF-8 bytes."""
    rows = sorted(digests.items(), key=lambda kv: kv[0].encode("utf-8"))
    return "".join(f"{sha}  {name}\n" for name, sha in rows)


def build_statement(
    digests: dict[str, str], params: dict[str, Any], finished_on: str
) -> dict[str, Any]:
    """The in-toto Statement of a sealed tree."""
    subjects = [
        {"name": name, "digest": {"sha256": sha}}
        for name, sha in sorted(digests.items(), key=lambda kv: kv[0].encode())
    ]
    return {
        "_type": STATEMENT_TYPE,
        "subject": subjects,
        "predicateType": PREDICATE_TYPE,
        "predicate": {
            "buildDefinition": {
                "buildType": f"{SPEC_URL}#sealed-python-v1",
                "externalParameters": dict(params.get("external", {})),
                "internalParameters": {
                    "format": FORMAT,
                    "format_version": FORMAT_VERSION,
                    "sums_file": SUMS_NAME,
                    **dict(params.get("internal", {})),
                },
                "resolvedDependencies": list(params.get("dependencies", [])),
            },
            "runDetails": {
                "builder": {"id": f"{SPEC_URL}#gtopt-sealed-install"},
                "metadata": {"finishedOn": finished_on},
            },
        },
    }


def _write_atomic(path: Path, data: bytes) -> None:
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_bytes(data)
    os.chmod(tmp, 0o644)  # never the umask's group-write bit
    os.replace(tmp, path)


def write_manifest(
    prefix: Path, params: dict[str, Any], finished_on: str, workers: int = 0
) -> Path:
    """Hash the tree and write the manifest and the sums file.

    Raises :class:`ManifestError` when the tree holds a symbolic link, a
    special file or a name that cannot be listed safely.
    """
    scan = scan_tree(prefix, check_modes=False)
    if scan.problems:
        raise ManifestError("; ".join(scan.problems))
    skip = unmanifested()
    names = [n for n in scan.files if n not in skip]
    bad = [n for n in names if not safe_rel(n)]
    if bad:
        raise ManifestError(f"unsafe file names: {', '.join(map(repr, bad))}")
    digests = hash_files(prefix, names, workers)
    unreadable = [n for n, sha in digests.items() if not sha]
    if unreadable:
        raise ManifestError(f"unreadable files: {', '.join(unreadable)}")
    doc = build_statement(digests, params, finished_on)
    state = prefix / STATE_DIR
    state.mkdir(parents=True, exist_ok=True)
    for name in (MANIFEST_NAME, SUMS_NAME):
        sig = state / (name + SIG_SUFFIX)
        if sig.exists():
            sig.unlink()
    path = state / MANIFEST_NAME
    _write_atomic(path, (json.dumps(doc, indent=2) + "\n").encode("utf-8"))
    _write_atomic(state / SUMS_NAME, sums_text(digests).encode("utf-8"))
    return path


def load_manifest(prefix: Path) -> tuple[dict[str, Any], bytes, dict[str, str]]:
    """``(statement, raw bytes, {name: sha256})`` of the tree's manifest."""
    path = manifest_path(prefix)
    try:
        raw = path.read_bytes()
    except OSError as exc:
        raise ManifestError(f"no sealed manifest {path}: {exc.strerror}") from exc
    try:
        doc = json.loads(raw)
    except ValueError as exc:
        raise ManifestError(f"{path}: not JSON ({exc})") from exc
    if not isinstance(doc, dict) or doc.get("_type") != STATEMENT_TYPE:
        raise ManifestError(f"{path}: not an in-toto Statement v1")
    if doc.get("predicateType") != PREDICATE_TYPE:
        raise ManifestError(f"{path}: unexpected predicateType")
    try:
        internal = doc["predicate"]["buildDefinition"]["internalParameters"]
    except (KeyError, TypeError) as exc:
        raise ManifestError(f"{path}: no internalParameters") from exc
    if not isinstance(internal, dict) or internal.get("format") != FORMAT:
        raise ManifestError(f"{path}: not a {FORMAT} manifest")
    if internal.get("format_version") != FORMAT_VERSION:
        raise ManifestError(
            f"{path}: format_version {internal.get('format_version')!r}, "
            f"this verifier reads {FORMAT_VERSION}"
        )
    digests: dict[str, str] = {}
    subjects = doc.get("subject")
    if not isinstance(subjects, list) or not subjects:
        raise ManifestError(f"{path}: no subjects")
    for s in subjects:
        try:
            name = s["name"]
            sha = s["digest"]["sha256"]
        except (KeyError, TypeError) as exc:
            raise ManifestError(f"{path}: malformed subject {s!r}") from exc
        if not isinstance(name, str) or not safe_rel(name):
            raise ManifestError(f"{path}: unsafe subject name {name!r}")
        if not isinstance(sha, str) or len(sha) != 64:
            raise ManifestError(f"{path}: bad digest for {name}")
        if name in digests:
            raise ManifestError(f"{path}: duplicate subject {name}")
        digests[name] = sha.lower()
    return doc, raw, digests


@dataclass
class Report:
    """Outcome of :func:`verify_tree`."""

    prefix: Path
    checked: int = 0
    problems: list[str] = field(default_factory=list)
    statement: dict[str, Any] = field(default_factory=dict)
    raw: bytes = b""

    @property
    def ok(self) -> bool:
        """No difference found."""
        return not self.problems


def verify_tree(prefix: Path, workers: int = 0, check_modes: bool = True) -> Report:
    """Re-hash the tree under *prefix* and compare it with its manifest."""
    prefix = Path(prefix)
    rep = Report(prefix=prefix)
    try:
        doc, raw, digests = load_manifest(prefix)
    except ManifestError as exc:
        rep.problems.append(str(exc))
        return rep
    rep.statement, rep.raw = doc, raw
    sums = prefix / STATE_DIR / SUMS_NAME
    try:
        if sums.read_text(encoding="utf-8") != sums_text(digests):
            rep.problems.append(f"{STATE_DIR}/{SUMS_NAME}: differs from the manifest")
    except (OSError, UnicodeDecodeError):
        rep.problems.append(f"{STATE_DIR}/{SUMS_NAME}: missing or unreadable")
    try:
        scan = scan_tree(prefix, check_modes=check_modes)
    except ManifestError as exc:
        rep.problems.append(str(exc))
        return rep
    rep.problems.extend(scan.problems)
    skip = unmanifested()
    present = [n for n in scan.files if n not in skip]
    for name in present:
        if name not in digests:
            rep.problems.append(f"{name}: not in the manifest (added after sealing)")
    present_set = set(present)
    for name in digests:
        if name not in present_set:
            rep.problems.append(f"{name}: missing")
    common = [n for n in present if n in digests]
    actual = hash_files(prefix, common, workers)
    for name in common:
        got = actual[name]
        if not got:
            rep.problems.append(f"{name}: unreadable")
        elif got != digests[name]:
            rep.problems.append(f"{name}: modified (sha256 {got[:16]}...)")
    rep.checked = len(common)
    return rep
