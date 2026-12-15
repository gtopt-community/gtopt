# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Compressed CSV tables in converter output (``--compress-csv``).

Converters that write case inputs as CSV store each table by the
committed-CSV size rule of :mod:`gtopt_shared.committed_csv`, so a
generated case can be committed as written:

* ``auto`` (default): a table of >= 4 KiB raw becomes ``<name>.csv.zst``
  (zstd level 19), a smaller one stays plain ``<name>.csv``;
* ``always``: every table becomes ``<name>.csv.zst``;
* ``never``: plain ``<name>.csv`` as before (the pre-option output).

gtopt reads ``x.csv.zst`` wherever ``x.csv`` is named (FieldSched tables,
cut files, MIP starts), and so do the Python readers
(:func:`gtopt_shared.committed_csv.resolve_csv_path`,
:mod:`gtopt_shared.field_sched`), so the JSON keeps naming the logical
tables.  Parquet tables are not touched.

The mode is process-wide: a converter's CLI adds the option with
:func:`add_compress_csv_argument` and calls :func:`configure` with the
parsed arguments; library callers pass ``mode=`` explicitly.  Without
either, ``$GTOPT_COMPRESS_CSV`` (one of the modes) and then ``auto``
apply.  :func:`gtopt_shared.json_planning.write_planning` compresses the
tables of the case's input directories before it writes the case
credential, so every converter that writes its planning through it gets
the rule; converters with their own writers call
:func:`compress_planning_tables` or :func:`store_csv`.
"""

from __future__ import annotations

import argparse
import logging
import os
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from gtopt_shared.committed_csv import (
    MIN_ZST_BYTES,
    csv_stem,
    store_for_commit,
)

logger = logging.getLogger(__name__)

#: Accepted modes, in ``--help`` order.
MODES = ("auto", "never", "always")

#: Default mode.
DEFAULT_MODE = "auto"

#: Environment override of the default (a CLI option wins).
ENV_VAR = "GTOPT_COMPRESS_CSV"

#: FieldSched tables of an input directory: ``<Class>/<field>.csv``
#: (gtopt's ``build_table_path``).
TABLE_PATTERN = "*/*.csv"

#: Sidecars that pin a CSV's bytes (cut-file manifest, signatures): such
#: a CSV is never rewritten.
_PINNING_SIDECARS = (".manifest.json", ".minisig", ".sig")


@dataclass
class CompressStats:
    """What a compression pass did."""

    compressed: int = 0
    plain: int = 0
    skipped: int = 0
    raw_bytes: int = 0
    stored_bytes: int = 0

    def add(self, other: CompressStats) -> None:
        """Accumulate *other* into this one."""
        self.compressed += other.compressed
        self.plain += other.plain
        self.skipped += other.skipped
        self.raw_bytes += other.raw_bytes
        self.stored_bytes += other.stored_bytes


_mode: str | None = None


def check_mode(mode: str) -> str:
    """*mode* when valid, else :class:`ValueError`."""
    if mode not in MODES:
        raise ValueError(f"compress-csv mode '{mode}' is not one of {', '.join(MODES)}")
    return mode


def current_mode() -> str:
    """The mode in effect: :func:`configure`, else ``$GTOPT_COMPRESS_CSV``,
    else ``auto``."""
    if _mode is not None:
        return _mode
    env = os.environ.get(ENV_VAR, "").strip().lower()
    return check_mode(env) if env else DEFAULT_MODE


def configure(args: argparse.Namespace | str | None) -> str:
    """Set the process-wide mode from parsed args (``compress_csv``) or a
    mode string; ``None`` / a missing attribute keeps the current one."""
    global _mode  # pylint: disable=global-statement
    value = getattr(args, "compress_csv", None) if not isinstance(args, str) else args
    if value is not None:
        _mode = check_mode(str(value))
    return current_mode()


def reset() -> None:
    """Back to the default (tests)."""
    global _mode  # pylint: disable=global-statement
    _mode = None


def add_compress_csv_argument(parser: argparse.ArgumentParser) -> None:
    """``--compress-csv {auto,never,always}``."""
    parser.add_argument(
        "--compress-csv",
        dest="compress_csv",
        choices=MODES,
        default=None,
        help=(
            "Store written CSV tables as .csv.zst: 'auto' (default) for "
            f"tables of >= {MIN_ZST_BYTES} bytes raw, 'always' for every "
            "table, 'never' keeps plain .csv.  gtopt reads .csv.zst where "
            f"x.csv is named.  Default from ${ENV_VAR}, else auto."
        ),
    )


def _pinned(path: Path) -> bool:
    return any(path.with_name(path.name + side).exists() for side in _PINNING_SIDECARS)


def store_csv(path: str | Path, mode: str | None = None) -> Path:
    """Apply *mode* (default :func:`current_mode`) to the written CSV *path*.

    Returns the file that remains (``x.csv`` or ``x.csv.zst``).  A CSV with
    a manifest / signature sidecar is left as it is (its bytes are pinned).
    """
    p = Path(path)
    mode = check_mode(mode or current_mode())
    if mode == "never" or csv_stem(p) is None or _pinned(p):
        return p
    return store_for_commit(p, min_bytes=0 if mode == "always" else MIN_ZST_BYTES)


def compress_tree(
    directory: str | Path,
    mode: str | None = None,
    *,
    exclude: set[Path] | frozenset[Path] = frozenset(),
    pattern: str = "**/*.csv",
) -> CompressStats:
    """Apply *mode* to every plain CSV of *directory* matching *pattern*
    (default: all, recursive).

    *exclude* holds resolved paths left untouched (files the planning
    names explicitly, whose bytes other tools pin).  Symlinks are skipped.
    """
    stats = CompressStats()
    root = Path(directory)
    mode = check_mode(mode or current_mode())
    if mode == "never" or not root.is_dir():
        return stats
    for f in sorted(root.glob(pattern)):
        if not f.is_file() or f.is_symlink():
            continue
        if f.resolve() in exclude or _pinned(f):
            stats.skipped += 1
            continue
        raw = f.stat().st_size
        out = store_csv(f, mode)
        stats.raw_bytes += raw
        stats.stored_bytes += out.stat().st_size
        if out.name.endswith(".csv.zst"):
            stats.compressed += 1
        else:
            stats.plain += 1
    return stats


def _strings(node: Any, key: str = "") -> list[tuple[str, str]]:
    out: list[tuple[str, str]] = []
    if isinstance(node, dict):
        for k, v in node.items():
            out += _strings(v, str(k))
    elif isinstance(node, list):
        for v in node:
            out += _strings(v, key)
    elif isinstance(node, str):
        out.append((key, node))
    return out


def planning_table_dirs(planning_json: Path, planning: dict[str, Any]) -> list[Path]:
    """Input directories of a planning: ``options.input_directory`` (default
    ``input``) plus every other ``input_directory`` / ``aperture_directory``
    value (scenario and aperture overrides), resolved against the JSON
    directory as gtopt does."""
    base = planning_json.parent
    names = []
    options = planning.get("options", {}) if isinstance(planning, dict) else {}
    names.append(str(options.get("input_directory", "input")))
    names += [
        v
        for k, v in _strings(planning)
        if k in ("input_directory", "aperture_directory") and v
    ]
    dirs: list[Path] = []
    for name in names:
        d = (Path(name) if Path(name).is_absolute() else base / name).resolve()
        if d not in dirs:
            dirs.append(d)
    return dirs


def planning_named_files(planning_json: Path, planning: dict[str, Any]) -> set[Path]:
    """Resolved CSV files the planning names by file name (``cuts_file``,
    ``mip_start_file``, ...): left plain, since other tools pin them."""
    base = planning_json.parent
    roots = [base, *planning_table_dirs(planning_json, planning)]
    named: set[Path] = set()
    for _, value in _strings(planning):
        if not value.lower().endswith(".csv") or len(value) > 4096:
            continue
        for root in roots:
            cand = Path(value) if Path(value).is_absolute() else root / value
            if cand.is_file():
                named.add(cand.resolve())
    return named


def compress_planning_tables(
    planning_json: str | Path,
    planning: dict[str, Any],
    mode: str | None = None,
) -> CompressStats:
    """Apply *mode* to the CSV tables of a written planning.

    The FieldSched tables gtopt reads, ``<input dir>/<Class>/<field>.csv``,
    of every input directory of the planning (scenario and aperture
    directories included), except files the planning names explicitly.
    Files at the top of a directory (cut files, busmaps, reports) and the
    output directory are never touched.
    """
    path = Path(planning_json).resolve()
    mode = check_mode(mode or current_mode())
    stats = CompressStats()
    if mode == "never":
        return stats
    options = planning.get("options", {}) if isinstance(planning, dict) else {}
    out_dir = (path.parent / str(options.get("output_directory", "output"))).resolve()
    exclude = planning_named_files(path, planning)
    for d in planning_table_dirs(path, planning):
        if d == out_dir or out_dir in d.parents:
            continue
        stats.add(
            compress_tree(
                d,
                mode,
                exclude=frozenset(exclude | _under(out_dir, d)),
                pattern=TABLE_PATTERN,
            )
        )
    if stats.compressed:
        logger.info(
            "compress-csv %s: %d table(s) -> .csv.zst, %d plain (%d -> %d bytes)",
            mode,
            stats.compressed,
            stats.plain,
            stats.raw_bytes,
            stats.stored_bytes,
        )
    return stats


def _under(out_dir: Path, root: Path) -> set[Path]:
    """CSV files of *out_dir* when it sits inside *root* (never touched)."""
    if root not in out_dir.parents or not out_dir.is_dir():
        return set()
    return {f.resolve() for f in out_dir.rglob("*.csv")}
