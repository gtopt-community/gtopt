# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Cap on the DECOMPRESSED size of one compressed input file.

The Python twin of gtopt's ``resource_limits.max_input_file_size``
(``include/gtopt/resource_limits.hpp``): a small ``.zst`` / ``.gz`` /
``.xz`` / ``.bz2`` / ``.lz4`` file can expand to far more than the
memory of the host (a "decompression bomb").  Every Python reader of
compressed input (:mod:`gtopt_shared.compressed_open`,
:mod:`gtopt_shared.committed_csv`, :mod:`gtopt_shared.json_input`)
wraps the decompressed stream in :func:`limit_stream`, which counts the
bytes AS THEY ARE READ and raises :class:`DecompressedSizeError` as soon
as the running total passes the limit -- a bomb is never decompressed
fully first.

The limit is ``$GTOPT_MAX_INPUT_FILE_SIZE`` (bytes, an integer or a
float such as ``2e9``; ``0`` or a negative value = unlimited, like the
C++ option), default :data:`DEFAULT_MAX_INPUT_FILE_SIZE`
(16 GiB: far above any real case file, far below what one process can
hold).  The C++ option has no default (unset = unlimited); Python needs
one because its readers hold the whole decompressed file in memory.
Plain (uncompressed) files are not capped here: their size is what the
disk shows.
"""

from __future__ import annotations

import io
import math
import os
import threading
from collections.abc import Mapping
from typing import IO

#: Default decompressed-size ceiling of one input file (16 GiB).
DEFAULT_MAX_INPUT_FILE_SIZE = 16 * 1024**3

#: Environment variable overriding the ceiling (bytes; <= 0 = unlimited).
ENV_MAX_INPUT_FILE_SIZE = "GTOPT_MAX_INPUT_FILE_SIZE"

#: Read granularity of :meth:`LimitedReader.readall` and of the buffer of
#: :func:`limit_stream` (bounds the overshoot past the limit).
_CHUNK = 1 << 20

#: A decompressing binary stream (``gzip.GzipFile``, ``lzma.LZMAFile``,
#: zstandard / lz4 readers, ...).
_Raw = IO[bytes] | io.BufferedIOBase


class DecompressedSizeError(ValueError):
    """A compressed input file expands past the decompressed-size limit."""

    def __init__(self, what: str, limit: int) -> None:
        super().__init__(
            f"{what}: decompressed data exceeds the limit of {limit} bytes "
            f"(set ${ENV_MAX_INPUT_FILE_SIZE}=<bytes>, 0 = unlimited, to "
            "raise it if the input is trusted; the C++ twin is "
            "resource_limits.max_input_file_size)"
        )
        self.what = what
        self.limit = limit


def max_input_file_size(environ: Mapping[str, str] | None = None) -> int | None:
    """The decompressed-size limit in bytes, ``None`` when unlimited.

    Reads ``$GTOPT_MAX_INPUT_FILE_SIZE`` (an integer or a float such as
    ``2e9``); an empty / unset variable gives the default, a value that
    does not parse raises :class:`ValueError` (a typo must not silently
    disable the guard).
    """
    env = os.environ if environ is None else environ
    raw = env.get(ENV_MAX_INPUT_FILE_SIZE, "").strip()
    if not raw:
        return DEFAULT_MAX_INPUT_FILE_SIZE
    try:
        value = float(raw)
    except ValueError as exc:
        raise ValueError(
            f"${ENV_MAX_INPUT_FILE_SIZE}={raw!r} is not a number of bytes"
        ) from exc
    if math.isnan(value) or value <= 0 or value >= 1.8e19:  # beyond uint64
        return None
    return int(value)


class SizeBudget:
    """Thread-safe running total of decompressed bytes against one limit.

    Shared by the parts of a split file (decompressed in parallel), so the
    limit applies to the concatenated content.
    """

    def __init__(self, limit: int | None, what: str) -> None:
        self.limit = limit
        self.what = what
        self.total = 0
        self._lock = threading.Lock()

    def consume(self, n: int) -> None:
        """Add *n* bytes; raise once the total passes the limit."""
        if n <= 0:
            return
        with self._lock:
            self.total += n
            if self.limit is not None and self.total > self.limit:
                raise DecompressedSizeError(self.what, self.limit)


class LimitedReader(io.RawIOBase):
    """Raw binary reader that charges every decompressed byte to a budget.

    Reads are bounded by the caller's buffer (or :data:`_CHUNK` for
    :meth:`readall`), so at most one chunk is decompressed past the limit.
    Seeking is delegated; a forward seek charges the bytes skipped (the
    codec decompresses them), a backward seek re-reads for free.
    """

    def __init__(self, raw: _Raw, budget: SizeBudget) -> None:
        super().__init__()
        self._raw = raw
        self._budget = budget
        self._pos = 0
        self._high = 0

    def _advance(self, pos: int) -> None:
        self._pos = pos
        if pos > self._high:
            delta = pos - self._high
            self._high = pos
            self._budget.consume(delta)

    def readable(self) -> bool:
        return True

    def seekable(self) -> bool:
        return bool(self._raw.seekable())

    def readinto(self, buffer: memoryview | bytearray) -> int:  # type: ignore[override]
        view = memoryview(buffer).cast("B")
        data = self._raw.read(len(view))
        n = len(data)
        view[:n] = data
        self._advance(self._pos + n)
        return n

    def readall(self) -> bytes:
        out = bytearray()
        while chunk := self._raw.read(_CHUNK):
            out += chunk
            self._advance(self._pos + len(chunk))
        return bytes(out)

    def seek(self, offset: int, whence: int = io.SEEK_SET) -> int:
        self._advance(self._raw.seek(offset, whence))
        return self._pos

    def tell(self) -> int:
        return self._pos

    def close(self) -> None:
        if not self.closed:
            try:
                self._raw.close()
            finally:
                super().close()


def limit_stream(
    raw: _Raw,
    what: str,
    *,
    limit: int | None = None,
    budget: SizeBudget | None = None,
) -> io.BufferedReader:
    """*raw* (a decompressing binary stream) capped at the size limit.

    *limit* defaults to :func:`max_input_file_size`; pass *budget* to share
    one total between several streams (split parts).  The result owns
    *raw* (closing it closes *raw*).
    """
    if budget is None:
        budget = SizeBudget(max_input_file_size() if limit is None else limit, what)
    return io.BufferedReader(LimitedReader(raw, budget), buffer_size=_CHUNK)


__all__ = [
    "DEFAULT_MAX_INPUT_FILE_SIZE",
    "ENV_MAX_INPUT_FILE_SIZE",
    "DecompressedSizeError",
    "LimitedReader",
    "SizeBudget",
    "limit_stream",
    "max_input_file_size",
]
