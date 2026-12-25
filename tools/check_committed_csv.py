#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Guard (and fixer) of the committed-CSV format.

Rule (``docs/input-data.md``, "Compressed CSV files"):

* a committed CSV whose raw size is >= ``MIN_ZST_BYTES`` (4 KiB) is stored
  as ``<name>.csv.zst`` (zstd level 19, default window);
* a smaller one stays plain ``<name>.csv`` (readable in diffs; the gain
  would be negligible), so a ``.csv.zst`` holding < 4 KiB is refused too;
* ``.csv.gz``, ``.csv.xz``, ``.csv.bz2`` and ``.csv.lz4`` are refused at
  any size (zstd is the one codec: best ratio, decode speed of gzip, and
  Arrow streams it; xz cannot be streamed by Arrow).

Exceptions live in ``tools/csv_uncompressed_allow.txt``: one
``<path or glob> | <reason>`` per line (``*`` also matches ``/``).  An
entry without a reason, or (on a full-tree run) one matching no tracked
file, is an error.

Usage::

    python3 tools/check_committed_csv.py [FILES...]   # pre-commit: staged
    python3 tools/check_committed_csv.py              # every tracked file
    python3 tools/check_committed_csv.py --fix        # apply the rule (git)
    python3 tools/check_committed_csv.py --stats      # counts / bytes
    python3 tools/check_committed_csv.py -C ../other-repo --allow FILE

Standalone on purpose (standard library + the ``zstd`` command or the
``zstandard`` / ``compression.zstd`` modules), so the same file serves
the case repositories.  Exit 0 = clean, 1 = violations, 2 = usage.
"""

from __future__ import annotations

import argparse
import bz2
import fnmatch
import gzip
import importlib
import io
import lzma
import os
import shutil
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path

#: Raw size from which a committed CSV is stored as .csv.zst.  Keep equal to
#: gtopt_shared.committed_csv.MIN_ZST_BYTES (tools/test_check_committed_csv.py
#: pins it).
MIN_ZST_BYTES = 4096
#: zstd level of committed files.
ZSTD_LEVEL = 19
#: Trees the rule does not cover.  ``studies/`` holds study inputs and
#: results committed as their authors wrote them (owner, 2026-12-16).
EXCLUDED_DIRS = ("studies/",)
ALLOW_FILE = "tools/csv_uncompressed_allow.txt"
ZST = ".csv.zst"
FORBIDDEN = (".csv.gz", ".csv.xz", ".csv.bz2", ".csv.lz4")
CSV_SUFFIXES = (".csv", ZST, *FORBIDDEN)


def csv_suffix(name: str) -> str | None:
    """The CSV suffix of *name* (``.csv``, ``.csv.zst``, ...) or ``None``."""
    for suffix in sorted(CSV_SUFFIXES, key=len, reverse=True):
        if name.endswith(suffix) and len(name) > len(suffix):
            return suffix
    return None


# ── codecs ───────────────────────────────────────────────────────────────


def _module(name: str) -> object | None:
    try:
        return importlib.import_module(name)
    except ImportError:
        return None


def zstd_decompress(data: bytes) -> bytes:
    """Decompress zstd frames (stdlib, zstandard, or the zstd command)."""
    std = _module("compression.zstd")
    if std is not None:
        return bytes(std.decompress(data))  # type: ignore[attr-defined]
    zst = _module("zstandard")
    if zst is not None:
        reader = zst.ZstdDecompressor().stream_reader(io.BytesIO(data))  # type: ignore[attr-defined]
        return bytes(reader.read())
    return _zstd_cli(["-d", "-c", "-q"], data)


def zstd_compress(data: bytes, level: int = ZSTD_LEVEL) -> bytes:
    """One zstd frame at *level* (content size recorded, default window)."""
    zst = _module("zstandard")
    if zst is not None:
        cctx = zst.ZstdCompressor(level=level, write_content_size=True)  # type: ignore[attr-defined]
        return bytes(cctx.compress(data))
    std = _module("compression.zstd")
    if std is not None:
        return bytes(std.compress(data, level=level))  # type: ignore[attr-defined]
    return _zstd_cli([f"-{level}", "-c", "-q"], data)


def _zstd_cli(args: list[str], data: bytes) -> bytes:
    exe = shutil.which("zstd")
    if exe is None:
        raise RuntimeError(
            "zstd needs Python >= 3.14, the zstandard package or the zstd command"
        )
    return subprocess.run(
        [exe, *args], input=data, capture_output=True, check=True
    ).stdout


def _lz4_decompress(data: bytes) -> bytes:
    lz4 = _module("lz4.frame")
    if lz4 is None:
        raise RuntimeError("the lz4 package is needed for .csv.lz4")
    return bytes(lz4.decompress(data))  # type: ignore[attr-defined]


_DECODERS = {
    ZST: zstd_decompress,
    ".csv.gz": gzip.decompress,
    ".csv.xz": lzma.decompress,
    ".csv.bz2": bz2.decompress,
    ".csv.lz4": _lz4_decompress,
}


def raw_bytes(path: Path) -> bytes:
    """The uncompressed content of a CSV file in any committed form."""
    data = path.read_bytes()
    decode = _DECODERS.get(csv_suffix(path.name) or "")
    return decode(data) if decode is not None else data


# ── allow list ───────────────────────────────────────────────────────────


@dataclass
class AllowList:
    """``<glob> | <reason>`` entries; ``errors`` holds malformed lines."""

    entries: list[tuple[str, str]] = field(default_factory=list)
    errors: list[str] = field(default_factory=list)

    @classmethod
    def load(cls, path: Path) -> AllowList:
        out = cls()
        if not path.exists():
            return out
        for no, line in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
            text = line.strip()
            if not text or text.startswith("#"):
                continue
            pattern, sep, reason = text.partition("|")
            if not sep or not reason.strip() or not pattern.strip():
                out.errors.append(f"{path}:{no}: want '<path or glob> | <reason>'")
                continue
            out.entries.append((pattern.strip(), reason.strip()))
        return out

    def match(self, rel: str) -> str | None:
        """The first pattern matching *rel*, or ``None``."""
        for pattern, _ in self.entries:
            if fnmatch.fnmatchcase(rel, pattern):
                return pattern
        return None


# ── the rule ─────────────────────────────────────────────────────────────


def verdict(path: Path, min_bytes: int = MIN_ZST_BYTES) -> str | None:
    """Why *path* breaks the rule, or ``None`` when it follows it."""
    suffix = csv_suffix(path.name)
    why: str | None = None
    if suffix in FORBIDDEN:
        why = f"{suffix} is never committed: store it as .csv.zst (or plain .csv)"
    elif suffix == ".csv":
        size = path.stat().st_size
        if size >= min_bytes:
            why = f"plain CSV of {size} bytes >= {min_bytes}: store it as .csv.zst"
    elif suffix == ZST:
        try:
            size = len(raw_bytes(path))
        except Exception as exc:  # noqa: BLE001  # pylint: disable=broad-exception-caught
            return f"not a valid zstd file ({exc})"
        if size < min_bytes:
            why = f".csv.zst holding {size} bytes < {min_bytes}: store it plain"
    return why


def target_name(path: Path, raw_size: int, min_bytes: int = MIN_ZST_BYTES) -> Path:
    """Where the rule puts a CSV of *raw_size* bytes now at *path*."""
    suffix = csv_suffix(path.name)
    assert suffix is not None
    stem = path.name[: -len(suffix)]
    return path.with_name(stem + (ZST if raw_size >= min_bytes else ".csv"))


def fix(root: Path, rel: str, min_bytes: int = MIN_ZST_BYTES) -> str:
    """Rewrite one tracked file by the rule with git rm / git add."""
    path = root / rel
    raw = raw_bytes(path)
    new = target_name(path, len(raw), min_bytes)
    new_rel = new.relative_to(root).as_posix()
    if new.exists() and new != path:
        raise RuntimeError(f"{rel}: {new_rel} exists too; resolve by hand")
    _git(root, "rm", "-q", "--cached", "--", rel)
    path.unlink()
    new.write_bytes(zstd_compress(raw) if new.name.endswith(ZST) else raw)
    # -f: golden dirs (cases/*/out*/) are git-ignored, their files
    # force-added; the new file replaces a tracked one.
    _git(root, "add", "-f", "--", new_rel)
    return new_rel


def link_verdict(link: Path) -> str | None:
    """Why the CSV symlink *link* is wrong, or ``None``.

    A link is not judged by size (its tracked target is); it must not
    dangle and its name carries the target's suffix, so readers that
    pick the codec by extension decode it right.
    """
    target = os.readlink(link)
    if not link.exists():
        return f"dangling symlink to {target}"
    want = csv_suffix(Path(target).name)
    if want is not None and csv_suffix(link.name) != want:
        return f"symlink to {target}: name it with the target's {want} suffix"
    return None


def fix_link(root: Path, rel: str) -> str:
    """Point a CSV symlink at the current form of its target (after
    :func:`fix` renamed it) and give the link the target's suffix."""
    link = root / rel
    target = Path(os.readlink(link))
    if not link.exists():
        suffix = csv_suffix(target.name)
        stem = target.name[: -len(suffix)] if suffix else target.name
        found = [
            target.with_name(stem + s)
            for s in (".csv", ZST)
            if (link.parent / target.with_name(stem + s)).exists()
        ]
        if not found:
            raise RuntimeError(f"{rel}: dangling symlink to {target}")
        target = found[0]
    want = csv_suffix(target.name) or ".csv"
    have = csv_suffix(link.name) or ".csv"
    new = link.with_name(link.name[: -len(have)] + want)
    new_rel = new.relative_to(root).as_posix()
    if new != link and (new.exists() or new.is_symlink()):
        raise RuntimeError(f"{rel}: {new_rel} exists too; resolve by hand")
    _git(root, "rm", "-q", "--cached", "--", rel)
    link.unlink()
    new.symlink_to(target)
    _git(root, "add", "-f", "--", new_rel)
    return new_rel


def _git(root: Path, *args: str) -> str:
    return subprocess.run(
        ["git", "-C", str(root), *args], capture_output=True, text=True, check=True
    ).stdout


def tracked_csvs(root: Path) -> list[str]:
    """Every tracked file with a CSV suffix, sorted."""
    out = _git(
        root,
        "ls-files",
        "-z",
        "--",
        *(f"*{s}" for s in CSV_SUFFIXES),
        *(f":(exclude){d}" for d in EXCLUDED_DIRS),
    )
    return sorted(
        p
        for p in out.split("\0")
        if p and ((root / p).is_file() or (root / p).is_symlink())
    )


@dataclass
class Stats:
    """File counts and byte totals on each side of the threshold."""

    plain_n: int = 0
    plain_bytes: int = 0
    zst_n: int = 0
    zst_raw: int = 0
    zst_stored: int = 0
    allowed_n: int = 0
    allowed_bytes: int = 0

    def lines(self) -> list[str]:
        return [
            (
                f"plain .csv (< {MIN_ZST_BYTES} B): {self.plain_n} files, "
                f"{self.plain_bytes} bytes"
            ),
            (
                f".csv.zst (>= {MIN_ZST_BYTES} B raw): {self.zst_n} files, "
                f"{self.zst_raw} bytes raw -> {self.zst_stored} bytes stored"
            ),
            f"allow-listed: {self.allowed_n} files, {self.allowed_bytes} bytes",
        ]


@dataclass
class Run:
    """One pass over the tracked CSVs: allow list, fix mode, results."""

    root: Path
    allow: AllowList
    fix: bool
    stats: Stats = field(default_factory=Stats)
    errors: list[str] = field(default_factory=list)
    used: set[str] = field(default_factory=set)
    links: int = 0

    def allowed(self, rel: str) -> bool:
        pattern = self.allow.match(rel)
        if pattern is not None:
            self.used.add(pattern)
        return pattern is not None

    def file(self, rel: str) -> None:
        path = self.root / rel
        if self.allowed(rel):
            self.stats.allowed_n += 1
            self.stats.allowed_bytes += path.stat().st_size
            return
        why = verdict(path)
        if why is not None and self.fix:
            rel = fix(self.root, rel)
            path = self.root / rel
            print(f"fixed: {rel}")
            why = None
        if why is not None:
            self.errors.append(f"{rel}: {why}")
        elif rel.endswith(ZST):
            self.stats.zst_n += 1
            self.stats.zst_raw += len(raw_bytes(path))
            self.stats.zst_stored += path.stat().st_size
        else:
            self.stats.plain_n += 1
            self.stats.plain_bytes += path.stat().st_size

    def link(self, rel: str) -> None:
        if self.allowed(rel):
            return
        why = link_verdict(self.root / rel)
        if why is not None and self.fix:
            rel = fix_link(self.root, rel)
            print(f"fixed: {rel}")
            why = None
        if why is not None:
            self.errors.append(f"{rel}: {why}")
        else:
            self.links += 1


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    ap.add_argument("files", nargs="*", help="files to check (default: tracked)")
    ap.add_argument("-C", dest="root", type=Path, default=None, help="repository")
    ap.add_argument("--allow", type=Path, default=None, help="allow-list file")
    ap.add_argument("--fix", action="store_true", help="apply the rule (git)")
    ap.add_argument("--stats", action="store_true", help="print counts / bytes")
    args = ap.parse_args(argv)

    root = (
        args.root or Path(_git(Path.cwd(), "rev-parse", "--show-toplevel").strip())
    ).resolve()
    run = Run(root, AllowList.load(args.allow or root / ALLOW_FILE), args.fix)
    run.errors += run.allow.errors
    rels = (
        tracked_csvs(root)
        if not args.files
        else [
            Path(f).resolve().relative_to(root).as_posix()
            for f in args.files
            if csv_suffix(Path(f).name) is not None
            and (Path(f).is_file() or Path(f).is_symlink())
        ]
    )
    # Regular files first: a symlink is fixed after its target moved.
    links = [rel for rel in rels if (root / rel).is_symlink()]
    for rel in rels:
        if rel not in links:
            run.file(rel)
    for rel in links:
        run.link(rel)
    if not args.files:
        run.errors += [
            f"{args.allow or ALLOW_FILE}: entry '{p}' matches no tracked CSV"
            for p, _ in run.allow.entries
            if p not in run.used
        ]
    if args.stats:
        print("\n".join(run.stats.lines()))
        print(f"symlinks (follow their target): {run.links}")
    for e in run.errors:
        print(f"check_committed_csv: {e}", file=sys.stderr)
    if run.errors:
        print(
            "check_committed_csv: committed CSVs >= 4 KiB are .csv.zst, smaller "
            "ones plain (docs/input-data.md); fix with "
            "python3 tools/check_committed_csv.py --fix",
            file=sys.stderr,
        )
    return 1 if run.errors else 0


if __name__ == "__main__":
    sys.exit(main())
