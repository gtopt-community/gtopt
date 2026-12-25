#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Check that every audited dependency is pinned at its audited version.

Reads the CPM pins from the repository's CMake files (static parsing,
nothing is configured or downloaded) and compares them with
``tools/dep_audit.lock``.  A dependency whose pin moved without a new
lock row means the bump skipped its audit::

    daw_json_link 3.31.0 → 3.38.1 not audited: run the daw-json-auditor agent

Lock rows whose repository carries a source prefix are checked against
the version installed on this host instead (a dependency that is not
installed here is skipped, with a note on stdout; one OLDER than its row
is reported as "upgrade this host", the lock having moved past it)::

    pkg-config:arrow     pkg-config --modversion arrow
    pypi:pyarrow         importlib.metadata.version("pyarrow")
    cmd:mdb-ver          first dotted version in `mdb-ver --version`

Recognised pin forms::

    CPMAddPackage("gh:owner/repo@1.2.3")
    CPMAddPackage("gh:owner/repo#<tag-or-sha>")
    CPMAddPackage(NAME x GITHUB_REPOSITORY owner/repo VERSION 1.2.3
                  GIT_TAG <sha> # v1.2.3)

Configure-time mode (``cmake_local/ArrowPin.cmake``)::

    check_dep_audit.py --only arrow,parquet --require \
        --installed arrow=26.0.1 --installed parquet=26.0.1

``--only`` restricts the check to the named lock rows (no CPM pin
scan), ``--installed NAME=VERSION`` takes the version CMake found
instead of asking pkg-config (a library CMake found through its config
package but unknown to pkg-config is still checked), and ``--require``
turns "not installed here" into an error instead of a skip.

Exit status: 0 = every audited dependency matches its lock row,
1 = at least one pin moved (or vanished) without an audit,
2 = usage / lock-file error.  ``--warn`` reports but always exits 0
(the pre-commit hook mode).

Run:  python tools/check_dep_audit.py [--root .] [--lock tools/dep_audit.lock]
"""

from __future__ import annotations

import argparse
import importlib.metadata
import os
import re
import shutil
import subprocess
import sys
from collections.abc import Callable
from dataclasses import dataclass
from pathlib import Path

SKIP_DIRS = {".git", "_deps", "node_modules", ".venv", "venv"}


@dataclass(frozen=True)
class Pin:
    """One CPM pin found in a CMake file."""

    repository: str
    version: str
    git_tag: str
    source: str

    @property
    def label(self) -> str:
        """Human readable version: VERSION, else the tag."""
        return self.version or self.git_tag or "?"


@dataclass(frozen=True)
class LockEntry:
    """One row of dep_audit.lock."""

    repository: str
    version: str
    git_tag: str
    audited: str
    audit_log: str
    agent: str

    @property
    def name(self) -> str:
        """Short dependency name (repository basename, no source prefix)."""
        return self.repository.rsplit("/", 1)[-1].rsplit(":", 1)[-1]


class LockError(ValueError):
    """Malformed dep_audit.lock."""


def _strip_v(version: str) -> str:
    return version[1:] if re.fullmatch(r"v\d[\w.\-]*", version) else version


def read_lock(path: Path) -> list[LockEntry]:
    """Parse the whitespace table of dep_audit.lock."""
    entries: list[LockEntry] = []
    for lineno, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        cols = line.split()
        if len(cols) != 6:
            raise LockError(f"{path}:{lineno}: expected 6 columns, got {len(cols)}")
        entries.append(LockEntry(*cols))
    return entries


def _cmake_files(root: Path) -> list[Path]:
    out: list[Path] = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [
            d
            for d in dirnames
            if d not in SKIP_DIRS and not d.startswith(("build", "cmake-build"))
        ]
        for fname in filenames:
            if fname == "CMakeLists.txt" or fname.endswith(".cmake"):
                out.append(Path(dirpath) / fname)
    return sorted(out)


_CALL_RE = re.compile(r"CPMAddPackage\s*\(", re.IGNORECASE)
_SHORT_RE = re.compile(r'"gh:([\w.\-]+/[\w.\-]+)(?:@([^"#\s]+))?(?:#([^"\s]+))?"')
_KEYS = {"NAME", "GITHUB_REPOSITORY", "VERSION", "GIT_TAG", "GIT_REPOSITORY"}


def _parse_call(body: str, source: str) -> Pin | None:
    short = _SHORT_RE.search(body)
    if short:
        repo, version, tag = short.group(1), short.group(2) or "", short.group(3) or ""
        return Pin(repo, _strip_v(version), tag, source)
    fields: dict[str, str] = {}
    tag_comment = ""
    for line in body.splitlines():
        code, _, comment = line.partition("#")
        words = code.split()
        if len(words) >= 2 and words[0] in _KEYS:
            fields[words[0]] = words[1].strip('"')
            if words[0] == "GIT_TAG" and comment.strip():
                tag_comment = comment.strip().split()[0]
    repo = fields.get("GITHUB_REPOSITORY", "")
    if not repo:
        url = fields.get("GIT_REPOSITORY", "")
        match = re.search(r"github\.com[/:]([\w.\-]+/[\w.\-]+?)(?:\.git)?$", url)
        repo = match.group(1) if match else ""
    if not repo:
        return None
    version = fields.get("VERSION", "") or _strip_v(tag_comment)
    return Pin(repo, _strip_v(version), fields.get("GIT_TAG", ""), source)


def _call_body(text: str, start: int) -> str:
    """Argument text of a call whose ``(`` ends at ``start``.

    Parentheses inside ``#`` comments and quoted strings do not count.
    """
    depth = 1
    i = start
    while i < len(text):
        char = text[i]
        if char == "#":
            newline = text.find("\n", i)
            i = len(text) if newline < 0 else newline
            continue
        if char == '"':
            close = text.find('"', i + 1)
            i = len(text) if close < 0 else close + 1
            continue
        if char == "(":
            depth += 1
        elif char == ")":
            depth -= 1
            if depth == 0:
                return text[start:i]
        i += 1
    return text[start:]


def find_pins(root: Path) -> list[Pin]:
    """Every CPM pin with a GitHub repository in the CMake files under root."""
    pins: list[Pin] = []
    for path in _cmake_files(root):
        text = path.read_text(encoding="utf-8", errors="replace")
        for match in _CALL_RE.finditer(text):
            line = text.count("\n", 0, match.start()) + 1
            body = _call_body(text, match.end())
            pin = _parse_call(body, f"{path.relative_to(root)}:{line}")
            if pin is not None:
                pins.append(pin)
    return pins


INSTALLED_PREFIXES = ("pkg-config", "pypi", "cmd")

Runner = Callable[[list[str]], str]


def run_version_query(cmd: list[str]) -> str:
    """stdout + stderr of a short version query ("" when it cannot run)."""
    try:
        out = subprocess.run(
            cmd, capture_output=True, text=True, check=False, timeout=30
        )
    except (OSError, subprocess.SubprocessError):
        return ""
    return out.stdout + out.stderr


def is_installed_row(entry: LockEntry) -> bool:
    """True for rows checked against the installed version (prefixed)."""
    return ":" in entry.repository


def installed_version(source: str, runner: Runner = run_version_query) -> str | None:
    """Installed version for a prefixed lock row; None = not installed here."""
    kind, _, name = source.partition(":")
    if kind not in INSTALLED_PREFIXES or not name:
        raise LockError(f"unknown source prefix in {source!r}")
    if kind == "pypi":
        try:
            return importlib.metadata.version(name)
        except importlib.metadata.PackageNotFoundError:
            return None
    if kind == "pkg-config":
        exe = shutil.which("pkg-config")
        if exe is None:
            return None
        text = runner([exe, "--modversion", name]).strip()
        return text.split()[0] if text and "not found" not in text else None
    exe = shutil.which(name)
    if exe is None:
        return None
    match = re.search(r"\d+(?:\.\d+)+", runner([exe, "--version"]))
    return match.group(0) if match else None


def _release(version: str) -> tuple[int, ...] | None:
    """Leading dotted integers of ``version`` (None when it has none)."""
    match = re.match(r"\d+(?:\.\d+)*", version)
    return tuple(int(p) for p in match.group(0).split(".")) if match else None


def is_older(installed: str, audited: str) -> bool:
    """True when ``installed`` is a strictly older release than ``audited``."""
    a, b = _release(installed), _release(audited)
    return a is not None and b is not None and a < b


def check_installed(
    entries: list[LockEntry],
    runner: Runner = run_version_query,
    *,
    overrides: dict[str, str] | None = None,
    require: bool = False,
    notes: list[str] | None = None,
) -> list[str]:
    """Problems for prefixed rows whose installed version moved.

    ``overrides`` maps a row name to the version found by another tool
    (CMake) and replaces the host query for that row.  A row that is not
    installed is an error with ``require``, else a line in ``notes``.
    """
    overrides = overrides or {}
    problems: list[str] = []
    for entry in entries:
        if not is_installed_row(entry):
            continue
        version = overrides.get(entry.name)
        if version is None:
            version = installed_version(entry.repository, runner)
        if version is None:
            message = (
                f"{entry.name} {entry.version}: not found on this host "
                f"({entry.repository})"
            )
            if require:
                problems.append(f"{message}; cannot verify the audited version")
            elif notes is not None:
                notes.append(f"{message}, skipped")
            continue
        if version != entry.version and is_older(version, entry.version):
            # The lock moved on (a newer release was audited) and this host
            # kept the old one: nothing to audit, the host must upgrade
            # (nightly 2026-12-18: ~/.local pyarrow 24.0.0, lock 26.0.1).
            problems.append(
                f"{entry.name} {entry.version} → {version} (installed) is older "
                f"than the audited release: upgrade this host to "
                f"{entry.version} ({entry.repository}; audit log "
                f"{entry.audit_log})"
            )
        elif version != entry.version:
            problems.append(
                f"{entry.name} {entry.version} → {version} (installed) not "
                f"audited: run the {entry.agent} agent "
                f"(audit log {entry.audit_log})"
            )
    return problems


def select_entries(entries: list[LockEntry], only: list[str]) -> list[LockEntry]:
    """Rows named in ``only`` (all rows when empty); unknown names fail."""
    if not only:
        return entries
    known = {e.name for e in entries}
    unknown = sorted(set(only) - known)
    if unknown:
        raise LockError(f"--only names not in the lock: {', '.join(unknown)}")
    return [e for e in entries if e.name in only]


def parse_overrides(items: list[str]) -> dict[str, str]:
    """``NAME=VERSION`` pairs from ``--installed``."""
    out: dict[str, str] = {}
    for item in items:
        name, sep, version = item.partition("=")
        if not sep or not name or not version:
            raise LockError(f"--installed expects NAME=VERSION, got {item!r}")
        out[name] = version
    return out


def check(
    root: Path,
    lock: Path,
    *,
    installed: bool = True,
    only: list[str] | None = None,
    overrides: dict[str, str] | None = None,
    require: bool = False,
    notes: list[str] | None = None,
) -> list[str]:
    """Return one problem line per audited dependency that is off its lock."""
    problems: list[str] = []
    entries = select_entries(read_lock(lock), only or [])
    if installed:
        problems += check_installed(
            entries, overrides=overrides, require=require, notes=notes
        )
    cpm_entries = [e for e in entries if not is_installed_row(e)]
    pins = find_pins(root) if cpm_entries else []
    for entry in cpm_entries:
        found = [p for p in pins if p.repository.lower() == entry.repository.lower()]
        if not found:
            problems.append(
                f"{entry.name} {entry.version} → (no CPM pin found) not audited: "
                f"run the {entry.agent} agent (or drop the row from {lock.name})"
            )
            continue
        for pin in found:
            tag_moved = bool(pin.git_tag) and pin.git_tag != entry.git_tag
            version_moved = bool(pin.version) and pin.version != entry.version
            if tag_moved or version_moved:
                problems.append(
                    f"{entry.name} {entry.version} → {pin.label} not audited: "
                    f"run the {entry.agent} agent ({pin.source}; "
                    f"audit log {entry.audit_log})"
                )
    return problems


def main(argv: list[str] | None = None) -> int:
    """CLI entry point."""
    here = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    parser.add_argument("--root", type=Path, default=here.parent)
    parser.add_argument("--lock", type=Path, default=None)
    parser.add_argument(
        "--warn", action="store_true", help="report only, always exit 0"
    )
    parser.add_argument(
        "--no-installed",
        action="store_true",
        help="check the CPM pins only, not the installed versions",
    )
    parser.add_argument(
        "--only",
        default="",
        help="comma-separated lock row names to check (default: all rows)",
    )
    parser.add_argument(
        "--installed",
        action="append",
        default=[],
        metavar="NAME=VERSION",
        help="installed version found by the caller (CMake), repeatable",
    )
    parser.add_argument(
        "--require",
        action="store_true",
        help="an installed row that is not found is an error, not a skip",
    )
    parser.add_argument("files", nargs="*", help="ignored (pre-commit passes them)")
    args = parser.parse_args(argv)
    lock = args.lock or args.root / "tools" / "dep_audit.lock"
    notes: list[str] = []
    try:
        problems = check(
            args.root,
            lock,
            installed=not args.no_installed,
            only=[n for n in args.only.split(",") if n],
            overrides=parse_overrides(args.installed),
            require=args.require,
            notes=notes,
        )
    except (OSError, LockError) as exc:
        print(f"check_dep_audit: {exc}", file=sys.stderr)
        return 0 if args.warn else 2
    for line in notes:
        print(f"note: {line}")
    for line in problems:
        print(f"{'warning' if args.warn else 'error'}: {line}", file=sys.stderr)
    if not problems:
        print("check_dep_audit: all audited dependencies match tools/dep_audit.lock")
        return 0
    return 0 if args.warn else 1


if __name__ == "__main__":
    sys.exit(main())
