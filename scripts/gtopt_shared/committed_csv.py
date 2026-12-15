# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Committed CSV files: the size rule, the resolver and the readers.

A CSV file committed to a gtopt repository (inputs, reference data and
stored verification outputs / goldens) is stored as

* plain ``<name>.csv`` when the raw file is smaller than
  :data:`MIN_ZST_BYTES` (4 KiB): it stays readable in diffs and the gain
  would be negligible;
* ``<name>.csv.zst`` (zstd, level :data:`ZSTD_LEVEL`, default window, so
  Arrow / pyarrow / pandas read it without options) when it is
  >= :data:`MIN_ZST_BYTES`.

Other codecs (``.csv.gz``, ``.csv.xz``, ``.csv.bz2``, ``.csv.lz4``) are
never committed; readers still accept them for backward compatibility.
See ``docs/input-data.md`` ("Compressed CSV files") for the measurement
behind the choice and ``tools/check_committed_csv.py`` for the guard.

Readers resolve a named ``x.csv`` that does not exist to ``x.csv.gz`` /
``x.csv.zst`` (the C++ precedence: plain, gzip, zstd), so code and JSON
cases keep naming the logical ``.csv`` whichever form is committed.

Every compressed read is capped at the decompressed-size limit
(:mod:`gtopt_shared.input_limits`, ``$GTOPT_MAX_INPUT_FILE_SIZE``).
"""

from __future__ import annotations

import csv
import io
import logging
from pathlib import Path
from typing import IO, Any

from gtopt_shared.compressed_open import compressed_open, open_binary
from gtopt_shared.input_limits import limit_stream

logger = logging.getLogger(__name__)

#: Raw size from which a committed CSV is stored as ``.csv.zst``.  4 KiB:
#: below it zstd saves a few hundred bytes per file while the file stops
#: being readable in ``git diff`` / the web UI (owner decision 2026-12-05).
MIN_ZST_BYTES = 4096

#: zstd level of committed files (best ratio; decode speed is the same at
#: every level).
ZSTD_LEVEL = 19

#: Suffix of a committed compressed CSV.
ZST_SUFFIX = ".csv.zst"

#: CSV variants a reader accepts, in precedence order (gtopt's C++
#: ``csv_file_suffixes`` + the legacy Python-only codecs).
CSV_VARIANT_SUFFIXES = (
    ".csv",
    ".csv.gz",
    ".csv.zst",
    ".csv.xz",
    ".csv.bz2",
    ".csv.lz4",
)

#: Compressed CSV suffixes that must never be committed (only ``.csv.zst``).
FORBIDDEN_CSV_SUFFIXES = (".csv.gz", ".csv.xz", ".csv.bz2", ".csv.lz4")


def csv_stem(path: Path) -> Path | None:
    """``x`` for ``x.csv`` / ``x.csv.zst`` / ..., ``None`` for other names."""
    name = path.name
    for suffix in sorted(CSV_VARIANT_SUFFIXES, key=len, reverse=True):
        if name.endswith(suffix) and len(name) > len(suffix):
            return path.with_name(name[: -len(suffix)])
    return None


def csv_variants(stem: Path) -> list[Path]:
    """The existing ``<stem>.csv*`` variants, in reader precedence."""
    out = []
    for suffix in CSV_VARIANT_SUFFIXES:
        cand = stem.with_name(stem.name + suffix)
        if cand.exists():
            out.append(cand)
    return out


def resolve_csv_path(path: str | Path) -> Path:
    """The CSV file to read for *path*.

    *path* itself when it exists, else the first existing variant of the
    same stem (``x.csv`` named, ``x.csv.zst`` committed).  When several
    variants exist a warning names the ignored ones.  Non-CSV names and
    names with no existing variant come back unchanged (the caller's open
    then reports the missing file).
    """
    p = Path(path)
    stem = csv_stem(p)
    if stem is None:
        return p
    variants = csv_variants(stem)
    if not variants:
        return p
    chosen = p if p in variants else variants[0]
    if len(variants) > 1:
        logger.warning(
            "CSV %s: reading it and ignoring %s; remove the stale variant(s)",
            chosen,
            ", ".join(v.name for v in variants if v != chosen),
        )
    return chosen


def open_csv_text(
    path: str | Path, newline: str | None = "", encoding: str = "utf-8-sig"
) -> IO[str]:
    """Open a (possibly compressed) CSV for text reading (strict decoding).

    ``newline=""`` is what the :mod:`csv` module wants; ``encoding`` is
    UTF-8 by default and a byte-order mark is dropped (``"utf-8-sig"``:
    with plain ``"utf-8"`` the BOM stays glued to the first header, so
    ``DictReader`` rows had a ``"\ufeffuid"`` key and ``row["uid"]``
    missed --).
    """
    resolved = resolve_csv_path(path)
    if resolved.name.endswith(".csv"):
        return open(resolved, encoding=encoding, newline=newline)  # noqa: SIM115
    stream = compressed_open(resolved, encoding=encoding, errors="strict")
    if newline == "" and isinstance(stream, io.TextIOWrapper):
        stream.reconfigure(newline="")
    return stream


def read_csv_text(path: str | Path) -> str:
    """The whole text of a (possibly compressed) CSV file."""
    with open_csv_text(path, newline=None) as fh:
        return fh.read()


def read_csv_dicts(path: str | Path) -> list[dict[str, str]]:
    """``csv.DictReader`` rows of a (possibly compressed) CSV file."""
    with open_csv_text(path) as fh:
        return list(csv.DictReader(fh))


def read_csv_frame(path: str | Path, **kwargs: Any) -> Any:
    """``pandas.read_csv`` of the resolved file (codec from its extension).

    A compressed file is decompressed by :func:`open_binary` (size-capped)
    and handed to pandas as a stream; a plain ``.csv`` is read by path.
    """
    import pandas as pd  # pylint: disable=import-outside-toplevel

    resolved = resolve_csv_path(path)
    if resolved.name.endswith(".csv"):
        return pd.read_csv(resolved, **kwargs)
    with open_binary(resolved) as fh:
        return pd.read_csv(fh, **kwargs)


def zstd_compress(data: bytes, level: int = ZSTD_LEVEL) -> bytes:
    """One zstd frame (content size recorded, default window)."""
    import zstandard  # pylint: disable=import-outside-toplevel

    return zstandard.ZstdCompressor(level=level, write_content_size=True).compress(data)


def zstd_decompress(data: bytes) -> bytes:
    """Decompress one or more zstd frames."""
    import zstandard  # pylint: disable=import-outside-toplevel

    reader = zstandard.ZstdDecompressor().stream_reader(io.BytesIO(data))
    with limit_stream(reader, "zstd data") as fh:
        return fh.read()


def store_for_commit(path: str | Path, min_bytes: int = MIN_ZST_BYTES) -> Path:
    """Apply the committed-CSV size rule to the CSV *path*; return the result.

    * a plain ``x.csv`` >= *min_bytes* becomes ``x.csv.zst`` (level 19);
    * a ``x.csv.zst`` whose content is < *min_bytes* becomes plain ``x.csv``;
    * ``x.csv.gz`` / ``.xz`` / ``.bz2`` / ``.lz4`` are re-encoded by the
      same rule (zstd or plain).

    Any other variant of the same stem is removed, so exactly one file
    remains.  Writers that put CSV files into a committed tree (case
    generators, golden regenerators) call this after writing.
    """
    p = Path(path)
    stem = csv_stem(p)
    if stem is None:
        raise ValueError(f"{p}: not a CSV file name")
    with open_binary(p) as fh:
        raw = fh.read()
    plain = stem.with_name(stem.name + ".csv")
    packed = stem.with_name(stem.name + ZST_SUFFIX)
    target = packed if len(raw) >= min_bytes else plain
    for other in csv_variants(stem):
        if other != target:
            other.unlink()
    if target == packed:
        target.write_bytes(zstd_compress(raw))
    else:
        target.write_bytes(raw)
    return target
