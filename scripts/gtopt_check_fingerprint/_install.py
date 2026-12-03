# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Verify a gtopt install against its install manifest.

``cmake --install`` writes ``<prefix>/share/gtopt/install-manifest.json``:
an in-toto Statement v1 with a SLSA provenance v1 predicate whose
subjects are the installed binary and solver plugins (paths relative to
the prefix), plus ``install-SHA256SUMS`` and, with a release key,
``.minisig`` files.  This module is the pure-Python twin of
``gtopt::install_manifest`` (``source/install_manifest.cpp``); the format
is docs/design/certification-spec.md, section 4.3.
"""

from __future__ import annotations

import hashlib
import json
import os
import shutil
import subprocess
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared.case_credential import STATEMENT_TYPE, sums_safe_path, sums_text

from ._case import CredentialError, SigCheck, TrustStore, check_signature, load_trust

MANIFEST_NAME = "install-manifest.json"
SUMS_NAME = "install-SHA256SUMS"
PREDICATE_TYPE = "https://slsa.dev/provenance/v1"
FORMAT = "gtopt-install-manifest"
FORMAT_VERSION = 1
RELEASE_TRUST_ENV = "GTOPT_RELEASE_TRUST_DIR"
RELEASE_TRUST_DEFAULT = "/etc/gtopt/release_keys.d"
#: ``resolvedDependencies`` entry of the gtopt source itself.
SOURCE_DEPENDENCY = "gtopt-source"
#: Roots of the source-tree digest (``gtopt-source-tree-v1``).
SOURCE_ROOTS = (
    "CMakeLists.txt",
    "all",
    "cmake",
    "cmake_local",
    "include",
    "plugins",
    "source",
    "standalone",
)


def load_release_trust_dir(trust_dir: str | Path | None) -> TrustStore:
    """Trusted release keys (default ``$GTOPT_RELEASE_TRUST_DIR``)."""
    return load_trust(trust_dir, RELEASE_TRUST_ENV, RELEASE_TRUST_DEFAULT)


def find_manifest(path: str | Path) -> Path | None:
    """The install manifest for *path*.

    *path* may be the manifest itself, an install prefix, or the gtopt
    binary (``<prefix>/bin/gtopt``).
    """
    p = Path(path)
    if p.is_file() and p.name == MANIFEST_NAME:
        return p
    candidates = []
    if p.is_dir():
        candidates.append(p / "share" / "gtopt" / MANIFEST_NAME)
    if p.is_file():
        real = Path(os.path.realpath(p))
        candidates.append(real.parent.parent / "share" / "gtopt" / MANIFEST_NAME)
    for c in candidates:
        if c.is_file():
            return c
    return None


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def load_manifest(path: Path) -> tuple[dict[str, Any], bytes]:
    """Parse and check an install manifest; returns ``(doc, raw bytes)``."""
    try:
        raw = path.read_bytes()
        doc = json.loads(raw)
    except OSError as exc:
        raise CredentialError(f"{path}: {exc.strerror or exc}") from exc
    except ValueError as exc:
        raise CredentialError(f"{path}: malformed JSON ({exc})") from exc
    if (
        not isinstance(doc, dict)
        or doc.get("_type") != STATEMENT_TYPE
        or doc.get("predicateType") != PREDICATE_TYPE
    ):
        raise CredentialError(f"{path}: not a gtopt install manifest")
    internal = ((doc.get("predicate") or {}).get("buildDefinition") or {}).get(
        "internalParameters"
    ) or {}
    if internal.get("format") != FORMAT:
        raise CredentialError(f"{path}: not a gtopt install manifest")
    if internal.get("format_version") != FORMAT_VERSION:
        raise CredentialError(
            f"{path}: unsupported format_version {internal.get('format_version')} "
            f"(this tool reads {FORMAT_VERSION}: upgrade gtopt-scripts)"
        )
    if not isinstance(doc.get("subject"), list) or not doc["subject"]:
        raise CredentialError(f"{path}: no subject")
    return doc, raw


def source_tree_digest(
    source_dir: str | Path, roots: tuple[str, ...] | list[str] = SOURCE_ROOTS
) -> str:
    """``gtopt-source-tree-v1`` digest of a gtopt source tree.

    SHA-256 of the sums text (spec 2.1) of every regular file (symlinks
    skipped) under *roots*, paths relative to *source_dir*.  Same as
    ``find ROOTS -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum |
    sha256sum`` run in *source_dir*.
    """
    base = Path(source_dir)
    pairs: list[tuple[str, str]] = []
    for root in roots:
        top = base / root
        files = [top] if top.is_file() else sorted(top.rglob("*"))
        for f in files:
            if f.is_symlink() or not f.is_file():
                continue
            rel = f.relative_to(base).as_posix()
            if "\n" in rel or "\\" in rel:
                continue
            pairs.append((rel, _sha256_file(f)))
    return hashlib.sha256(sums_text(pairs).encode("utf-8")).hexdigest()


def provenance(doc: dict[str, Any]) -> dict[str, Any]:
    """Build provenance of an install manifest, flattened.

    ``source`` (the ``gtopt-source`` dependency: tree digest, git commit /
    tree / describe / dirty), ``dependencies`` (``name`` -> ``version``
    or commit) and ``build`` (compiler, build type, flags, system).
    Empty members when the manifest predates these fields.
    """
    bd = (doc.get("predicate") or {}).get("buildDefinition") or {}
    deps = bd.get("resolvedDependencies") or []
    source: dict[str, Any] = {}
    others: dict[str, str] = {}
    for d in deps if isinstance(deps, list) else []:
        if not isinstance(d, dict):
            continue
        digest = d.get("digest") or {}
        notes = d.get("annotations") or {}
        if d.get("name") == SOURCE_DEPENDENCY:
            source = {
                "uri": d.get("uri", ""),
                "tree_sha256": digest.get("sha256", ""),
                "git_commit": digest.get("gitCommit", ""),
                "git_tree": digest.get("gitTree", ""),
                "git_describe": notes.get("git_describe", ""),
                "git_dirty": bool(notes.get("git_dirty", False)),
                "roots": list(notes.get("source_roots") or []),
            }
        elif d.get("name"):
            others[str(d["name"])] = str(
                notes.get("version") or digest.get("gitCommit", "")
            )
    build = (bd.get("internalParameters") or {}).get("build") or {}
    return {
        "source": source,
        "dependencies": others,
        "build": build if isinstance(build, dict) else {},
    }


@dataclass
class InstallReport:  # pylint: disable=too-many-instance-attributes
    """Outcome of an install-manifest verification."""

    path: Path
    prefix: Path = Path()
    version: str = ""
    files_verified: int = 0
    problems: list[str] = field(default_factory=list)
    sig: SigCheck = field(default_factory=SigCheck)
    binary: str = ""
    provenance: dict[str, Any] = field(default_factory=dict)
    #: Subject names (relative to ``prefix``) of the manifest.
    subjects: list[str] = field(default_factory=list)

    @property
    def integrity_ok(self) -> bool:
        """Every file matches and the signature (if any) is not broken."""
        return not self.problems and not self.sig.broken

    @property
    def trusted(self) -> bool:
        """Intact and signed by a trusted release key."""
        return self.integrity_ok and self.sig.ok


def verify_install(
    path: str | Path,
    keys: TrustStore | None = None,
    binary: str | Path | None = None,
) -> InstallReport:
    """Verify the install at *path* (prefix, manifest or gtopt binary).

    *binary*, when given, must be the manifest's executable (the check
    ``run_gtopt --verify-binary`` makes for the gtopt it is about to run).
    """
    manifest = find_manifest(path)
    if manifest is None:
        raise CredentialError(
            f"{path}: no {MANIFEST_NAME} (a build tree, or an install made "
            "before the manifest existed): reinstall with `cmake --install`"
        )
    doc, raw = load_manifest(manifest)
    internal = doc["predicate"]["buildDefinition"]["internalParameters"]
    r = InstallReport(path=manifest)
    r.version = str(
        (doc["predicate"]["buildDefinition"].get("externalParameters") or {}).get(
            "version", ""
        )
    )
    r.prefix = Path(
        os.path.normpath(manifest.parent / str(internal.get("prefix_relpath", "")))
    )
    r.binary = str(internal.get("binary", ""))
    r.provenance = provenance(doc)
    names: set[str] = set()
    pairs: list[tuple[str, str]] = []
    for s in doc["subject"]:
        name = str((s or {}).get("name", ""))
        sha = str(((s or {}).get("digest") or {}).get("sha256", ""))
        if not sums_safe_path(name) or len(sha) != 64 or name in names:
            r.problems.append(f"malformed or duplicate subject {name!r}")
            continue
        names.add(name)
        pairs.append((name, sha))
        f = r.prefix / name
        if not f.is_file():
            r.problems.append(f"{name}: missing")
            continue
        r.files_verified += 1
        got = _sha256_file(f)
        if got != sha:
            r.problems.append(
                f"{name}: SHA-256 {got[:12]} differs from the installed {sha[:12]}"
            )
    r.subjects = sorted(names)
    if r.binary not in names:
        r.problems.append("internalParameters.binary is not a subject")
    sums = manifest.parent / str(internal.get("sums_file", SUMS_NAME))
    if sums.is_file():
        if sums.read_bytes() != sums_text(pairs).encode("utf-8"):
            r.problems.append(f"{sums.name} does not match the manifest subjects")
    if binary is not None:
        want = Path(os.path.realpath(r.prefix / r.binary))
        if Path(os.path.realpath(binary)) != want:
            r.problems.append(f"{binary} is not the installed {want}")
    r.sig = check_signature(
        raw, Path(str(manifest) + ".minisig"), keys or load_release_trust_dir(None)
    )
    return r


def install_verdict(r: InstallReport) -> str:
    """One-line human summary."""
    if r.sig.ok:
        sig = f"signed by release key {r.sig.key_id}"
    elif r.sig.present:
        sig = f"signature {r.sig.state.upper()} (key {r.sig.key_id})"
    else:
        sig = "unsigned"
    src = (r.provenance or {}).get("source") or {}
    built = ""
    if src.get("git_commit"):
        dirty = ", dirty" if src.get("git_dirty") else ""
        built = (
            f", built from {src.get('git_describe') or src['git_commit'][:12]} "
            f"(commit {src['git_commit'][:12]}{dirty})"
        )
    elif src.get("tree_sha256"):
        built = f", built from source tree {src['tree_sha256'][:12]}"
    return (
        f"install {r.prefix}: gtopt {r.version or '?'}, {r.files_verified} "
        f"file(s) verified, {sig}{built}"
    )


def unresolved_libraries(
    files: list[Path], env: dict[str, str] | None = None
) -> dict[str, list[str]]:
    """Shared libraries of *files* the dynamic loader cannot find.

    Runs ``ldd`` on each file in *env* (default: this process's
    environment, the one gtopt will get) and collects the ``=> not found``
    sonames, direct (the manifest's ``build.needed``) and indirect.  A
    missing library makes the loader abort before gtopt's ``main``, so
    gtopt cannot report it itself.  ``{}`` without ``ldd`` (non-Linux).
    """
    ldd = shutil.which("ldd")
    if ldd is None:
        return {}
    out: dict[str, list[str]] = {}
    for f in files:
        try:
            res = subprocess.run(  # noqa: S603 - fixed tool, a file argument
                [ldd, str(f)],
                capture_output=True,
                text=True,
                env=env,
                timeout=60,  # admin probe, not a solve
                check=False,
            )
        except (OSError, subprocess.SubprocessError):
            continue
        missing = sorted(
            {
                line.split("=>", 1)[0].strip()
                for line in res.stdout.splitlines()
                if "=> not found" in line
            }
        )
        if missing:
            out[str(f)] = missing
    return out
