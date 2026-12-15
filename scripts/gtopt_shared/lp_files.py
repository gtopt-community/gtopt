# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Names and contents of the LP / MPS model files gtopt writes.

gtopt compresses every model file it writes by default (option
``lp_compression``): ``<stem>.lp.zst`` (zstd, the default),
``<stem>.lp.gz`` (gzip), or a plain ``<stem>.lp`` only with
``lp_compression=none``; the same for ``.mps`` (``.mps.zst`` /
``.mps.gz``).  This covers ``--lp-file`` / ``--lp-only`` outputs, the
``lp_debug`` dumps, the SDDP ``error_*.lp`` dumps and the dumps under
``<log_directory>/aperture_failures/`` and
``<log_directory>/infeasibility_loops/``.

Every Python consumer that globs for, names or reads those files uses
this module, so all of them accept the plain and the compressed names:

- :func:`split_model_name` / :func:`model_stem` -- ``error_0.lp.zst`` ->
  ``("error_0", ".lp", ".zst")`` / ``"error_0"``;
- :func:`glob_model_files` -- ``<dir>/<pattern>.lp`` plus every
  compressed variant, sorted and without duplicates;
- :func:`open_model_text` / :func:`read_model_text` -- text of a plain or
  compressed model file, size-capped like every other decompressed input
  (:func:`gtopt_shared.input_limits.limit_stream`).

zstd decoding uses the ``zstandard`` package, a runtime dependency of
``scripts/pyproject.toml``.
"""

from __future__ import annotations

import gzip
import io
from pathlib import Path
from typing import IO, Iterable, cast

from gtopt_shared.input_limits import limit_stream

#: Model-file formats gtopt writes.
MODEL_SUFFIXES: tuple[str, ...] = (".lp", ".mps")

#: Codec suffix -> codec name.  ``.gzip`` is a legacy spelling of gzip.
CODEC_SUFFIXES: dict[str, str] = {".zst": "zstd", ".gz": "gzip", ".gzip": "gzip"}


def split_model_name(
    path: Path | str, kinds: Iterable[str] = MODEL_SUFFIXES
) -> tuple[str, str, str] | None:
    """Split a model-file name into ``(stem, kind, codec_suffix)``.

    ``error_0.lp.zst`` -> ``("error_0", ".lp", ".zst")``,
    ``model.mps`` -> ``("model", ".mps", "")``.  Suffix matching ignores
    case.  Returns ``None`` when the name is not ``<stem><kind>[<codec>]``
    for one of *kinds* (default ``.lp`` and ``.mps``).
    """
    name = Path(path).name
    lower = name.lower()
    codec = ""
    for suffix in CODEC_SUFFIXES:
        if lower.endswith(suffix):
            codec = name[len(name) - len(suffix) :]
            name = name[: len(name) - len(suffix)]
            lower = name.lower()
            break
    for kind in kinds:
        if lower.endswith(kind) and len(name) > len(kind):
            return name[: len(name) - len(kind)], name[len(name) - len(kind) :], codec
    return None


def is_model_file(path: Path | str, kinds: Iterable[str] = MODEL_SUFFIXES) -> bool:
    """True when *path* is named ``<stem>.lp`` / ``.mps`` (+ optional codec)."""
    return split_model_name(path, kinds) is not None


def model_stem(path: Path | str) -> str:
    """Stem of a model file with both suffixes stripped.

    ``error_0.lp.zst`` -> ``error_0``.  A name that is not a model file
    falls back to :attr:`pathlib.Path.stem`.
    """
    parts = split_model_name(path)
    return parts[0] if parts is not None else Path(path).stem


def model_codec(path: Path | str) -> str:
    """Codec of *path*: ``"zstd"``, ``"gzip"`` or ``""`` (plain)."""
    name = Path(path).name.lower()
    for suffix, codec in CODEC_SUFFIXES.items():
        if name.endswith(suffix):
            return codec
    return ""


def glob_model_files(
    directory: Path, pattern: str = "*", kinds: Iterable[str] = (".lp",)
) -> list[Path]:
    """Model files ``<directory>/<pattern><kind>[<codec>]``, sorted.

    *pattern* is a glob for the stem (``"error*"``, ``"model*"``).  Plain
    and compressed names are both returned; a missing directory yields
    ``[]``.
    """
    if not directory.is_dir():
        return []
    found: set[Path] = set()
    for kind in kinds:
        for codec in ("", *CODEC_SUFFIXES):
            found.update(directory.glob(f"{pattern}{kind}{codec}"))
    return sorted(found)


def open_model_text(path: Path, errors: str = "replace") -> IO[str]:
    """Open a plain or compressed model file for UTF-8 text reading."""
    codec = model_codec(path)
    if codec == "zstd":
        import zstandard  # noqa: PLC0415  (runtime dependency, loaded lazily)

        fh = open(path, "rb")  # noqa: SIM115  # pylint: disable=consider-using-with
        raw: IO[bytes] = cast(
            IO[bytes], zstandard.ZstdDecompressor().stream_reader(fh, closefd=True)
        )
    elif codec == "gzip":
        raw = cast(IO[bytes], gzip.open(path, "rb"))
    else:
        return open(path, encoding="utf-8", errors=errors)  # noqa: SIM115
    return io.TextIOWrapper(
        limit_stream(raw, str(path)), encoding="utf-8", errors=errors
    )


def read_model_text(path: Path, errors: str = "replace") -> str:
    """Whole text of a plain or compressed model file."""
    with open_model_text(path, errors=errors) as fh:
        return fh.read()
