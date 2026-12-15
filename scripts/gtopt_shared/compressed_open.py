"""Transparent reading of optionally compressed and/or split files.

Shared by every converter (plp2gtopt, sddp2gtopt, psse2gtopt) so they
all read .xz/.gz/.zst/.lz4 inputs transparently, with variant + split
probing.

When a requested file does not exist, this module probes for compressed
variants (e.g. ``foo.dat.gz``, ``foo.dat.xz``) and opens them with the
appropriate decompression.  It also supports **split files**: if
``foo.dat.1.xz``, ``foo.dat.2.xz``, … exist they are decompressed in
parallel and concatenated transparently.

Supported compression formats:

- ``.gz``  -- gzip  (stdlib)
- ``.bz2`` -- bzip2 (stdlib)
- ``.xz``  -- lzma  (stdlib, parallel decompression via threads)
- ``.zst`` -- zstandard (optional, requires ``zstandard`` package)
- ``.lz4`` -- lz4   (optional, requires ``lz4`` package)

Every decompressed stream is capped by
:func:`gtopt_shared.input_limits.limit_stream`
(``$GTOPT_MAX_INPUT_FILE_SIZE``, default 16 GiB): a decompression bomb
raises :class:`~gtopt_shared.input_limits.DecompressedSizeError` while it
is read, before it exhausts memory.  The parts of a split file share one
budget, so the limit applies to the concatenated content.
"""

import bz2
import glob
import gzip
import io
import lzma
import re
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from typing import IO, cast

from gtopt_shared.input_limits import SizeBudget, limit_stream, max_input_file_size

# Probe order: most common first.
_EXTENSIONS = (".xz", ".gz", ".zst", ".lz4", ".bz2")

# Split-part suffix after ``<name>.``: part number + optional codec ext.
_SPLIT_SUFFIX_RE = re.compile(r"(\d+)((?:\.[A-Za-z0-9]+)?)")

# Number of threads for parallel decompression of split files.
_DECOMPRESS_THREADS = 4


# ── Single-file openers ─────────────────────────────────────────────────


def _open_gz(path: Path) -> IO[bytes]:
    return cast(IO[bytes], gzip.open(path, "rb"))


def _open_bz2(path: Path) -> IO[bytes]:
    return bz2.open(path, "rb")


def _open_xz(path: Path) -> IO[bytes]:
    return lzma.open(path, "rb")


def _open_zst(path: Path) -> IO[bytes]:
    try:
        import zstandard
    except ImportError as exc:
        raise ImportError(
            f"zstandard package required to read {path}; "
            "install with: pip install zstandard"
        ) from exc
    dctx = zstandard.ZstdDecompressor()
    fh = open(path, "rb")  # noqa: SIM115  # pylint: disable=consider-using-with
    return dctx.stream_reader(fh, closefd=True)


def _open_lz4(path: Path) -> IO[bytes]:
    try:
        import lz4.frame
    except ImportError as exc:
        raise ImportError(
            f"lz4 package required to read {path}; install with: pip install lz4"
        ) from exc
    return lz4.frame.open(path, "rb")


_OPENER = {
    ".gz": _open_gz,
    ".bz2": _open_bz2,
    ".xz": _open_xz,
    ".zst": _open_zst,
    ".lz4": _open_lz4,
}


# ── Split-file support ──────────────────────────────────────────────────


def _find_split_parts(path: Path) -> list[Path] | None:
    """Find numbered split parts for *path*.

    Looks for ``path.1``, ``path.2``, … (plain) and ``path.1.xz``,
    ``path.2.gz``, … (compressed, any supported codec).  Plain and
    compressed parts may coexist: each part number is resolved
    independently, preferring the plain file and then the codecs in
    ``_EXTENSIONS`` probe order.  Names that are not exactly
    ``<name>.<N>`` or ``<name>.<N><ext>`` are ignored.  Returns the parts
    sorted by part number, or ``None`` if there is no part ``1``.
    """
    parent = path.parent
    name = path.name
    rank = {"": 0} | {ext: i + 1 for i, ext in enumerate(_EXTENSIONS)}
    best: dict[int, tuple[int, Path]] = {}
    for p in parent.glob(f"{glob.escape(name)}.[0-9]*"):
        m = _SPLIT_SUFFIX_RE.fullmatch(p.name[len(name) + 1 :])
        if m is None or m.group(2) not in rank:
            continue
        num, r = int(m.group(1)), rank[m.group(2)]
        if num not in best or r < best[num][0]:
            best[num] = (r, p)
    if 1 not in best:
        return None
    return [best[n][1] for n in sorted(best)]


def _open_limited(path: Path, budget: SizeBudget | None = None) -> IO[bytes] | None:
    """Decompressing, size-capped binary stream of *path*; ``None`` if plain."""
    opener = _OPENER.get(path.suffix.lower())
    if opener is None:
        return None
    return limit_stream(opener(path), str(path), budget=budget)


def _decompress_part(path: Path, budget: SizeBudget | None = None) -> bytes:
    """Decompress a single file part, returning raw bytes.

    A compressed part charges its decompressed bytes to *budget* (default:
    its own budget of :func:`max_input_file_size`).
    """
    stream = _open_limited(path, budget)
    if stream is not None:
        with stream as fh:
            return fh.read()
    return path.read_bytes()


def _open_split_parts(parts: list[Path]) -> IO[bytes]:
    """Decompress split parts in parallel and return a concatenated stream.

    All parts charge one shared budget: the cap applies to the whole file.
    """
    budget = SizeBudget(
        max_input_file_size(), f"{parts[0]} (split file, {len(parts)} parts)"
    )
    if len(parts) == 1:
        data = _decompress_part(parts[0], budget)
    else:
        with ThreadPoolExecutor(max_workers=_DECOMPRESS_THREADS) as pool:
            chunks = list(pool.map(lambda p: _decompress_part(p, budget), parts))
        data = b"".join(chunks)
    return io.BytesIO(data)


# ── Path resolution ─────────────────────────────────────────────────────


def resolve_compressed_path(path: Path) -> Path:
    """Return *path* if it exists, otherwise try compressed variants.

    Also checks for split files (``path.1.xz``, etc.).
    Raises ``FileNotFoundError`` if nothing is found.
    """
    if path.exists():
        return path
    for ext in _EXTENSIONS:
        candidate = path.with_name(path.name + ext)
        if candidate.exists():
            return candidate
    # Check for split parts
    parts = _find_split_parts(path)
    if parts:
        return parts[0]  # Return first part as sentinel
    raise FileNotFoundError(
        f"File not found: {path} "
        f"(also tried {', '.join(path.name + e for e in _EXTENSIONS)} "
        f"and split parts {path.name}.1[.xz|.gz|…])"
    )


def find_compressed_path(path: Path) -> Path | None:
    """Return *path* if it exists, or a compressed variant, or ``None``."""
    if path.exists():
        return path
    for ext in _EXTENSIONS:
        candidate = path.with_name(path.name + ext)
        if candidate.exists():
            return candidate
    # Check for split parts
    parts = _find_split_parts(path)
    if parts:
        return parts[0]
    return None


# ── Main entry point ────────────────────────────────────────────────────


def compressed_open(
    path: Path,
    encoding: str = "ascii",
    errors: str = "ignore",
) -> IO[str]:
    """Open a file for text reading, decompressing transparently if needed.

    Handles three cases:

    1. **Single file** (plain or compressed): opened directly.
    2. **Split files** (``path.1.xz``, ``path.2.xz``, …): decompressed
       in parallel (up to 4 threads) and concatenated.

    Args:
        path: Path to the file (possibly compressed or split).
        encoding: Text encoding (default ``ascii``).
        errors: Encoding error handling (default ``ignore``).

    Returns:
        A text-mode file-like object.
    """
    # Check if this is a split-file sentinel (path ends with .N or .N.ext)
    # by looking for sibling parts from the base name.
    base_path = _split_base_path(path)
    if base_path is not None:
        parts = _find_split_parts(base_path)
        if parts and len(parts) > 1:
            binary_stream = _open_split_parts(parts)
            return io.TextIOWrapper(binary_stream, encoding=encoding, errors=errors)

    # Single file — check suffix for compression
    limited = _open_limited(path)
    if limited is not None:
        return io.TextIOWrapper(limited, encoding=encoding, errors=errors)
    return open(path, "r", encoding=encoding, errors=errors)  # noqa: SIM115


def _split_base_path(path: Path) -> Path | None:
    """Extract the base path from a split-file sentinel.

    Given ``foo.dat.1.xz`` returns ``foo.dat``.
    Given ``foo.dat.1`` returns ``foo.dat``.
    Given ``foo.dat.xz`` returns ``None`` (not a split file).
    """
    name = path.name

    # Try: name.N.ext (e.g. foo.dat.1.xz)
    for ext in _EXTENSIONS:
        if name.endswith(ext):
            stem = name.removesuffix(ext)
            # stem should end with .N
            dot = stem.rfind(".")
            if dot >= 0 and stem[dot + 1 :].isdigit():
                return path.parent / stem[:dot]

    # Try: name.N (e.g. foo.dat.1)
    dot = name.rfind(".")
    if dot >= 0 and name[dot + 1 :].isdigit():
        return path.parent / name[:dot]

    return None


def open_binary(path: Path) -> IO[bytes]:
    """Resolve + open a (possibly compressed) file for **binary** reading.

    For Excel ``.xls``/``.xlsx`` stored as ``.xls.xz``: resolves the
    compressed variant and returns a decompressed binary stream the
    caller hands to pandas/openpyxl.  The decompressed stream is capped
    (:func:`gtopt_shared.input_limits.limit_stream`).
    """
    resolved = resolve_compressed_path(Path(path))
    limited = _open_limited(resolved)
    if limited is not None:
        return limited
    return open(resolved, "rb")  # noqa: SIM115  # pylint: disable=consider-using-with


def read_text(path: Path, encoding: str = "utf-8", errors: str = "strict") -> str:
    """Resolve + read a (possibly compressed) text file fully into a str."""
    resolved = resolve_compressed_path(Path(path))
    with compressed_open(resolved, encoding=encoding, errors=errors) as fh:
        return fh.read()
