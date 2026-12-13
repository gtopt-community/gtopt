"""Atomic file replacement for the gtopt Python tools.

The one "write a temporary, then rename it" helper of ``scripts/`` (the
C++ side has ``include/gtopt/atomic_file.hpp``).  Built on the standard
library only: :func:`tempfile.NamedTemporaryFile` in the target's own
directory (unique name, exclusive creation), ``flush`` + :func:`os.fsync`,
then :func:`os.replace` over the target.  On any failure the temporary is
removed and the target is left untouched, so a reader never sees an empty
or half-written file and two concurrent writers never share a temporary.

Temporaries are named ``.<name>.<random>.tmp``: hidden, and with the
``.tmp`` suffix that the output-certificate walk skips.

``tools/check_atomic_writes.py`` refuses new hand-rolled ``".tmp"`` /
``".part"`` temporary names in the Python packages.
"""

from __future__ import annotations

import contextlib
import os
import tempfile
from collections.abc import Iterator
from pathlib import Path
from typing import IO, Any

__all__ = [
    "atomic_path",
    "atomic_writer",
    "write_bytes_atomic",
    "write_text_atomic",
]

_DEFAULT_UMASK = 0o022


def _current_umask() -> int:
    """The process umask, read without changing it (Linux ``/proc``)."""
    try:
        with open("/proc/self/status", encoding="ascii") as f:
            for line in f:
                if line.startswith("Umask:"):
                    return int(line.split()[1], 8)
    except (OSError, ValueError, IndexError):
        pass
    return _DEFAULT_UMASK


def _target_mode(mode: int | None) -> int:
    """*mode*, or what a plain ``open()`` would give (``0o666 & ~umask``)."""
    return mode if mode is not None else 0o666 & ~_current_umask()


def _remove_quietly(path: Path) -> None:
    with contextlib.suppress(FileNotFoundError):
        path.unlink()


def _new_temp(path: Path, binary: bool, encoding: str | None) -> IO[Any]:
    path.parent.mkdir(parents=True, exist_ok=True)
    return tempfile.NamedTemporaryFile(  # pylint: disable=consider-using-with
        mode="wb" if binary else "w",
        encoding=None if binary else encoding,
        dir=path.parent,
        prefix=f".{path.name}.",
        suffix=".tmp",
        delete=False,
    )


@contextlib.contextmanager
def atomic_writer(
    path: str | os.PathLike[str],
    *,
    binary: bool = False,
    encoding: str = "utf-8",
    mode: int | None = None,
) -> Iterator[IO[Any]]:
    """Yield an open temporary file; on clean exit it replaces *path*.

    *mode* sets the final permission bits (default: ``0o666 & ~umask``,
    like a plain ``open()``).  An exception inside the block removes the
    temporary and leaves *path* untouched.
    """
    target = Path(path)
    tmp = _new_temp(target, binary, encoding)
    tmp_path = Path(tmp.name)
    try:
        with tmp:
            yield tmp
            tmp.flush()
            os.fsync(tmp.fileno())
        os.chmod(tmp_path, _target_mode(mode))
        os.replace(tmp_path, target)
    except BaseException:
        _remove_quietly(tmp_path)
        raise


@contextlib.contextmanager
def atomic_path(
    path: str | os.PathLike[str], *, mode: int | None = None
) -> Iterator[Path]:
    """Yield a temporary *path* for writers that only take a file name.

    For ``pyarrow.parquet.write_table`` / ``DataFrame.to_parquet``: the
    writer fills the yielded path (in place), which is then fsync'ed and
    renamed over *path*.  An exception removes it.
    """
    target = Path(path)
    tmp = _new_temp(target, binary=True, encoding=None)
    tmp.close()
    tmp_path = Path(tmp.name)
    try:
        yield tmp_path
        with open(tmp_path, "rb") as f:
            os.fsync(f.fileno())
        os.chmod(tmp_path, _target_mode(mode))
        os.replace(tmp_path, target)
    except BaseException:
        _remove_quietly(tmp_path)
        raise


def write_bytes_atomic(
    path: str | os.PathLike[str], data: bytes, *, mode: int | None = None
) -> Path:
    """Atomically replace *path* with *data*; returns the path."""
    with atomic_writer(path, binary=True, mode=mode) as f:
        f.write(data)
    return Path(path)


def write_text_atomic(
    path: str | os.PathLike[str],
    text: str,
    *,
    encoding: str = "utf-8",
    mode: int | None = None,
) -> Path:
    """Atomically replace *path* with *text*; returns the path."""
    with atomic_writer(path, encoding=encoding, mode=mode) as f:
        f.write(text)
    return Path(path)
