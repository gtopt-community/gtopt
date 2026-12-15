# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Read JSON input that may be stored compressed (``.json.gz`` / ``.json.zst``).

The Python twin of gtopt's C++ JSON input resolution
(``include/gtopt/compressed_text_file.hpp``, docs/input-data.md,
"Compressed input files"):

* a logical ``<name>.json`` is read from the first existing of
  ``<name>.json``, ``<name>.json.gz``, ``<name>.json.zst`` (plain wins);
  a warning names the ignored variants when several exist;
* a name given with an explicit ``.json.gz`` / ``.json.zst`` suffix is read
  as given;
* the text is decompressed in memory and parsed by :mod:`json`, so the
  document seen by the caller is byte-identical to the plain file;
* the decompressed size is capped while it is read
  (:mod:`gtopt_shared.input_limits`, ``$GTOPT_MAX_INPUT_FILE_SIZE``,
  default 16 GiB): a ``.json.zst`` bomb raises
  :class:`~gtopt_shared.input_limits.DecompressedSizeError`.

Writers stay plain: nothing here writes compressed JSON.
"""

from __future__ import annotations

import gzip
import io
import json
import logging
from pathlib import Path
from typing import IO, Any, cast

from gtopt_shared.compressed_variants import (
    existing_variants,
    resolve_variant,
    variant_stem,
    variant_suffixes,
)
from gtopt_shared.input_limits import DecompressedSizeError, limit_stream

logger = logging.getLogger(__name__)

#: JSON variants a reader accepts, in precedence order (plain, gzip, zstd).
JSON_VARIANT_SUFFIXES = variant_suffixes(".json")

#: The compressed JSON suffixes.
COMPRESSED_JSON_SUFFIXES = JSON_VARIANT_SUFFIXES[1:]


def json_stem(path: str | Path) -> Path | None:
    """``x`` for ``x.json`` / ``x.json.gz`` / ``x.json.zst``, else ``None``."""
    return variant_stem(Path(path), JSON_VARIANT_SUFFIXES)


def is_json_name(path: str | Path) -> bool:
    """True when *path* names a (possibly compressed) JSON file."""
    return json_stem(path) is not None


def is_compressed_json_name(path: str | Path) -> bool:
    """True for ``x.json.gz`` / ``x.json.zst``."""
    name = Path(path).name
    return any(
        name.endswith(s) and len(name) > len(s) for s in COMPRESSED_JSON_SUFFIXES
    )


def logical_json_path(path: str | Path) -> Path:
    """``x.json`` for any variant of it; other names unchanged."""
    p = Path(path)
    stem = json_stem(p)
    return p if stem is None else stem.with_name(stem.name + ".json")


def json_variants(stem: str | Path) -> list[Path]:
    """The existing ``<stem>.json*`` variants, in reader precedence."""
    return existing_variants(Path(stem), JSON_VARIANT_SUFFIXES)


def resolve_json_path(path: str | Path) -> Path:
    """The JSON file to read for *path*.

    *path* when it exists, else the first existing variant of the same
    stem (``x.json`` named, ``x.json.zst`` stored).  Non-JSON names and
    names with no existing variant come back unchanged, so the caller's
    open reports the missing file under the name it asked for.
    """
    return resolve_variant(path, JSON_VARIANT_SUFFIXES, "JSON", logger)


def find_json_file(path: str | Path) -> Path | None:
    """The existing JSON file for *path*, or ``None``.

    Like :func:`resolve_json_path`, and a name without a JSON suffix
    (``case``) is also tried as ``case.json`` (and its variants), the way
    ``gtopt case`` resolves a bare stem.
    """
    p = Path(path)
    if p.is_file():
        return p
    if json_stem(p) is None:
        p = p.with_name(p.name + ".json")
    resolved = resolve_json_path(p)
    return resolved if resolved.is_file() else None


def json_files_in(directory: str | Path, pattern: str = "*") -> list[Path]:
    """One file per logical JSON document matching ``<pattern>.json``.

    ``directory.glob(pattern + ".json")`` extended to the compressed
    variants: for each stem the plain file wins over ``.json.gz`` and
    ``.json.zst``.  Sorted by the logical ``.json`` name.
    """
    d = Path(directory)
    stems: dict[Path, None] = {}
    for suffix in JSON_VARIANT_SUFFIXES:
        for cand in d.glob(pattern + suffix):
            stem = json_stem(cand)
            if stem is not None and cand.is_file():
                stems.setdefault(stem, None)
    out = []
    for stem in stems:
        out.append(resolve_json_path(stem.with_name(stem.name + ".json")))
    return sorted(out, key=logical_json_path)


def _open_zst(path: Path) -> IO[bytes]:
    import zstandard  # pylint: disable=import-outside-toplevel

    fh = open(path, "rb")  # noqa: SIM115  # pylint: disable=consider-using-with
    return zstandard.ZstdDecompressor().stream_reader(fh, closefd=True)


def open_json_binary(path: str | Path) -> IO[bytes]:
    """Open the resolved JSON file for binary reading, decompressed.

    A compressed file is capped at the decompressed-size limit
    (:func:`gtopt_shared.input_limits.limit_stream`).
    """
    resolved = resolve_json_path(path)
    name = resolved.name
    if name.endswith(".json.gz"):
        return limit_stream(cast(IO[bytes], gzip.open(resolved, "rb")), str(resolved))
    if name.endswith(".json.zst"):
        return limit_stream(_open_zst(resolved), str(resolved))
    return open(resolved, "rb")  # noqa: SIM115  # pylint: disable=consider-using-with


def open_json_text(path: str | Path, encoding: str = "utf-8") -> IO[str]:
    """Open the resolved JSON file for text reading (strict decoding)."""
    resolved = resolve_json_path(path)
    if not is_compressed_json_name(resolved):
        return open(resolved, encoding=encoding)  # noqa: SIM115
    return io.TextIOWrapper(open_json_binary(resolved), encoding=encoding)


def read_json_bytes(path: str | Path, max_bytes: int | None = None) -> bytes:
    """The whole decompressed content of the resolved JSON file.

    With *max_bytes* the DECOMPRESSED content is capped: a larger file
    raises :class:`ValueError` (a small ``.json.zst`` cannot bypass a
    size limit).  Without it a compressed file is still capped at the
    global limit (:class:`~gtopt_shared.input_limits.DecompressedSizeError`).

    A corrupt ``.json.zst`` raises :class:`json.JSONDecodeError` (a
    :class:`ValueError`, so the handlers of malformed JSON catch it); a
    corrupt ``.json.gz`` raises ``gzip.BadGzipFile`` (an :class:`OSError`).
    """
    with open_json_binary(path) as fh:
        try:
            if max_bytes is None:
                return fh.read()
            data = fh.read(max_bytes + 1)
        except (OSError, DecompressedSizeError):
            raise
        except Exception as exc:  # zstandard.ZstdError
            raise json.JSONDecodeError(
                f"{path}: cannot decompress: {exc}", "", 0
            ) from exc
    if len(data) > max_bytes:
        raise ValueError(f"{path}: content exceeds {max_bytes} bytes")
    return data


def read_json_text(
    path: str | Path, encoding: str = "utf-8", max_bytes: int | None = None
) -> str:
    """The whole decompressed text of the resolved JSON file."""
    return read_json_bytes(path, max_bytes).decode(encoding)


def load_json(path: str | Path, max_bytes: int | None = None, **kwargs: Any) -> Any:
    """``json.loads`` of the resolved, decompressed JSON file.

    *max_bytes* caps the decompressed size (see :func:`read_json_bytes`);
    *kwargs* go to :func:`json.loads` (``object_pairs_hook``, ...).
    """
    return json.loads(read_json_bytes(path, max_bytes), **kwargs)
