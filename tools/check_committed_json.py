#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Guard (and fixer) of the committed-JSON format.

gtopt and the Python readers accept ``<name>.json.zst`` / ``.json.gz``
input (docs/input-data.md, "Compressed JSON files").  The rule for
COMMITTED JSON, sibling of ``tools/check_committed_csv.py``:

* a committed JSON whose raw size is >= ``MIN_JSON_ZST_BYTES`` is stored
  as ``<name>.json.zst`` (zstd level 19, default window);
* a smaller one stays plain ``<name>.json``, so a ``.json.zst`` holding
  less is refused too;
* ``.json.gz`` is refused at any size (zstd is the one codec);
* signed / hashed / tool-owned JSON (``NEVER_COMPRESS``) stays plain,
  but under the same size cap: one >= ``MIN_JSON_ZST_BYTES`` is refused
  (it cannot be compressed, so it must shrink or be allow-listed), and
  ``--fix`` never compresses it.

``MIN_JSON_ZST_BYTES`` is 1 MiB (owner decision, 2026-12-05).  Why so
much higher than the 4 KiB of CSV: a planning JSON is the file people
read and review most (``git diff``, GitHub, ``jq``), and below 1 MiB it
still diffs and renders well, while the few files above it are machine
generated (MATPOWER / GIS conversions, daily PCP cases) and gain
16-25x (this repo: 3 files, 3.9 MB -> 0.24 MB; the case repository: 18 files,
118 MB -> 5.2 MB).  Released gtopt versions before the compressed-JSON
reader cannot read ``.json.zst``, so repositories consumed by released
binaries (the public gtopt-cases) do not apply the rule.
``--stats --threshold N`` measures the rule at another threshold.

Exceptions live in ``tools/json_uncompressed_allow.txt`` (same format as
``tools/csv_uncompressed_allow.txt``).

Usage::

    python3 tools/check_committed_json.py [FILES...]   # pre-commit: staged
    python3 tools/check_committed_json.py              # every tracked file
    python3 tools/check_committed_json.py --fix        # apply (when enabled)
    python3 tools/check_committed_json.py --stats --threshold 1048576
    python3 tools/check_committed_json.py -C ../gtopt-cases --stats ...

Standalone like its sibling (standard library + the zstd helpers of
``check_committed_csv``).  Exit 0 = clean, 1 = violations, 2 = usage.
"""

from __future__ import annotations

import argparse
import gzip
import importlib
import io
import os
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

# pylint: disable-next=wrong-import-position
from check_committed_csv import (
    AllowList,
    _git,
    zstd_compress,
    zstd_decompress,
)

#: Raw size from which a committed JSON is stored as .json.zst: 1 MiB
#: (owner decision 2026-12-05; see the module docstring for the reason).
#: ``None`` would disable the rule (the guard then always passes).
MIN_JSON_ZST_BYTES: int | None = 1 << 20
#: zstd level of committed files (same as the CSV rule).
ZSTD_LEVEL = 19
#: Trees the rule does not cover.  ``studies/`` holds study inputs and
#: results committed as their authors wrote them (owner, 2026-12-16).
EXCLUDED_DIRS = ("studies/",)
ALLOW_FILE = "tools/json_uncompressed_allow.txt"
ZST = ".json.zst"
FORBIDDEN = (".json.gz",)
JSON_SUFFIXES = (".json", ZST, *FORBIDDEN)
#: JSON that always stays plain: signed / hashed artefacts (the signature
#: or digest covers the plain bytes) and files other tools read by name.
NEVER_COMPRESS = (
    ".cred.json",
    ".cert.json",
    ".manifest.json",
    ".derived.json",
    "package.json",
    "package-lock.json",
    "tsconfig.json",
    "element_catalog.json",
    "units_catalog.json",
    "install-manifest.json",
)


def json_suffix(name: str) -> str | None:
    """The JSON suffix of *name* (``.json``, ``.json.zst``, ...) or ``None``."""
    for suffix in sorted(JSON_SUFFIXES, key=len, reverse=True):
        if name.endswith(suffix) and len(name) > len(suffix):
            return suffix
    return None


def never_compress(name: str) -> bool:
    """True for JSON that must stay plain whatever its size.

    Entries starting with ``.`` are suffixes (``x.cred.json``); the others
    are exact file names, so ``options-catalog.json`` (committed as
    ``.json.zst``) is not mistaken for the GUI's ``element_catalog.json``.
    """
    return any(
        name.endswith(s) if s.startswith(".") else name == s for s in NEVER_COMPRESS
    )


#: Ceiling on the DECOMPRESSED size of a committed ``.json.zst`` /
#: ``.json.gz`` the guard reads (the largest committed JSON is a few MB):
#: a small crafted file expanding to gigabytes fails the check instead of
#: exhausting the memory of the pre-commit hook or CI.
MAX_RAW_JSON_BYTES = 1 << 30


def _read_capped(stream: io.RawIOBase | io.BufferedIOBase, max_bytes: int) -> bytes:
    """Read *stream* to its end, refusing past *max_bytes*."""
    out = bytearray()
    while len(out) <= max_bytes:
        chunk = stream.read(min(1 << 20, max_bytes + 1 - len(out)))
        if not chunk:
            return bytes(out)
        out += chunk
    raise ValueError(f"decompresses past the {max_bytes} byte cap")


def _zstd_decompress_capped(data: bytes, max_bytes: int) -> bytes:
    """zstd frames of *data*, decoded incrementally under *max_bytes*."""
    try:
        std = importlib.import_module("compression.zstd")
    except ImportError:
        std = None
    if std is not None:
        with std.ZstdFile(io.BytesIO(data)) as f:  # type: ignore[attr-defined]
            return _read_capped(f, max_bytes)
    try:
        zst = importlib.import_module("zstandard")
    except ImportError:
        zst = None
    if zst is not None:
        dctx = zst.ZstdDecompressor()  # type: ignore[attr-defined]
        with dctx.stream_reader(io.BytesIO(data), read_across_frames=True) as f:
            return _read_capped(f, max_bytes)
    if shutil.which("zstd") is None:  # the shared helper's error message
        return zstd_decompress(data)
    with subprocess.Popen(
        ["zstd", "-d", "-c", "-q"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
    ) as proc:
        assert proc.stdin is not None and proc.stdout is not None
        try:
            proc.stdin.write(data)
            proc.stdin.close()
        except BrokenPipeError:
            pass
        try:
            out = _read_capped(proc.stdout, max_bytes)
        except ValueError:
            proc.kill()
            raise
        if proc.wait() != 0:
            raise ValueError("zstd -d failed")
        return out


def raw_bytes(path: Path, max_bytes: int = MAX_RAW_JSON_BYTES) -> bytes:
    """The uncompressed content of a JSON file in any committed form
    (decompressed under *max_bytes*: ``ValueError`` past it)."""
    data = path.read_bytes()
    suffix = json_suffix(path.name)
    if suffix == ZST:
        return _zstd_decompress_capped(data, max_bytes)
    if suffix == ".json.gz":
        with gzip.GzipFile(fileobj=io.BytesIO(data)) as f:
            return _read_capped(f, max_bytes)
    return data


def verdict(  # pylint: disable=too-many-return-statements
    path: Path, min_bytes: int | None = MIN_JSON_ZST_BYTES
) -> str | None:
    """Why *path* breaks the rule, or ``None`` (always ``None`` when off)."""
    if min_bytes is None:
        return None
    suffix = json_suffix(path.name)
    if suffix in FORBIDDEN:
        return f"{suffix} is never committed: store it as .json.zst (or plain)"
    if never_compress(path.name.removesuffix(".zst")):
        if suffix == ZST:
            return "signed / tool-owned JSON is committed plain"
        size = path.stat().st_size
        if size >= min_bytes:
            return (
                f"signed / tool-owned JSON of {size} bytes >= {min_bytes}: it "
                f"stays plain, so shrink it or list it in {ALLOW_FILE}"
            )
        return None
    if suffix == ".json":
        size = path.stat().st_size
        if size >= min_bytes:
            return f"plain JSON of {size} bytes >= {min_bytes}: store it as .json.zst"
    elif suffix == ZST:
        try:
            size = len(raw_bytes(path, MAX_RAW_JSON_BYTES))
        except Exception as exc:  # noqa: BLE001  # pylint: disable=broad-exception-caught
            return f"not a valid zstd file ({exc})"
        if size < min_bytes:
            return f".json.zst holding {size} bytes < {min_bytes}: store it plain"
    return None


def fix(root: Path, rel: str, min_bytes: int) -> str:
    """Rewrite one tracked file by the rule with git rm / git add."""
    path = root / rel
    raw = raw_bytes(path)
    suffix = json_suffix(path.name)
    assert suffix is not None
    stem = path.name[: -len(suffix)]
    new = path.with_name(stem + (ZST if len(raw) >= min_bytes else ".json"))
    new_rel = new.relative_to(root).as_posix()
    if new.exists() and new != path:
        raise RuntimeError(f"{rel}: {new_rel} exists too; resolve by hand")
    _git(root, "rm", "-q", "--cached", "--", rel)
    path.unlink()
    new.write_bytes(zstd_compress(raw, ZSTD_LEVEL) if new.name.endswith(ZST) else raw)
    _git(root, "add", "-f", "--", new_rel)
    return new_rel


def tracked_jsons(root: Path) -> list[str]:
    """Every tracked regular file with a JSON suffix, sorted."""
    out = _git(
        root,
        "ls-files",
        "-z",
        "--",
        *(f"*{s}" for s in JSON_SUFFIXES),
        *(f":(exclude){d}" for d in EXCLUDED_DIRS),
    )
    return sorted(
        p
        for p in out.split("\0")
        if p and (root / p).is_file() and not (root / p).is_symlink()
    )


@dataclass
class Candidate:
    """A plain tracked JSON the rule would compress."""

    rel: str
    raw: int
    packed: int


@dataclass
class Measure:
    """What the rule would compress at *threshold* (``--stats``)."""

    threshold: int
    candidates: list[Candidate] = field(default_factory=list)

    @property
    def raw(self) -> int:
        """Bytes of the candidates as plain JSON."""
        return sum(c.raw for c in self.candidates)

    @property
    def packed(self) -> int:
        """Bytes of the candidates as .json.zst (level 19)."""
        return sum(c.packed for c in self.candidates)

    def lines(self, top: int = 5) -> list[str]:
        out = [
            (
                f"threshold {self.threshold} B: {len(self.candidates)} files, "
                f"{self.raw} bytes plain -> {self.packed} bytes .json.zst "
                f"(zstd -{ZSTD_LEVEL})"
            )
        ]
        for c in sorted(self.candidates, key=lambda c: c.raw, reverse=True)[:top]:
            out.append(f"  {c.rel}: {c.raw} -> {c.packed}")
        return out


def measure(
    root: Path, rels: list[str], threshold: int, allow: AllowList, jobs: int = 0
) -> Measure:
    """Candidates: plain, allowed-to-compress JSON >= *threshold*."""
    todo = [
        rel
        for rel in rels
        if json_suffix(rel) == ".json"
        and not never_compress(Path(rel).name)
        and allow.match(rel) is None
        and (root / rel).stat().st_size >= threshold
    ]

    def one(rel: str) -> Candidate:
        raw = (root / rel).read_bytes()
        return Candidate(rel, len(raw), len(zstd_compress(raw, ZSTD_LEVEL)))

    with ThreadPoolExecutor(max_workers=jobs or os.cpu_count() or 1) as pool:
        return Measure(threshold, list(pool.map(one, todo)))


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    ap.add_argument("files", nargs="*", help="files to check (default: tracked)")
    ap.add_argument("-C", dest="root", type=Path, default=None, help="repository")
    ap.add_argument("--allow", type=Path, default=None, help="allow-list file")
    ap.add_argument("--fix", action="store_true", help="apply the rule (git)")
    ap.add_argument("--stats", action="store_true", help="what the rule compresses")
    ap.add_argument(
        "--threshold",
        type=int,
        default=None,
        help="bytes for --stats (default: MIN_JSON_ZST_BYTES)",
    )
    ap.add_argument("-j", "--jobs", type=int, default=0, help="--stats threads")
    args = ap.parse_args(argv)

    root = (
        args.root or Path(_git(Path.cwd(), "rev-parse", "--show-toplevel").strip())
    ).resolve()
    allow = AllowList.load(args.allow or root / ALLOW_FILE)
    rels = (
        tracked_jsons(root)
        if not args.files
        else [
            Path(f).resolve().relative_to(root).as_posix()
            for f in args.files
            if json_suffix(Path(f).name) is not None and Path(f).is_file()
        ]
    )
    if args.stats:
        threshold = args.threshold or MIN_JSON_ZST_BYTES
        if threshold is None:
            print("check_committed_json: --stats needs --threshold (rule disabled)")
            return 2
        print("\n".join(measure(root, rels, threshold, allow, args.jobs).lines()))
        return 0
    if MIN_JSON_ZST_BYTES is None:
        return 0  # rule disabled
    errors = list(allow.errors)
    for rel in rels:
        if allow.match(rel) is not None:
            continue
        why = verdict(root / rel, MIN_JSON_ZST_BYTES)
        # --fix never compresses a NEVER_COMPRESS file: reported instead.
        if why is not None and args.fix and not never_compress(Path(rel).name):
            print(f"fixed: {fix(root, rel, MIN_JSON_ZST_BYTES)}")
        elif why is not None:
            errors.append(f"{rel}: {why}")
    for e in errors:
        print(f"check_committed_json: {e}", file=sys.stderr)
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
