"""Scratch / cache locations of plexos2gtopt: ``~/tmp/gtopt``, never ``/tmp``.

Issue #1084: converter code paths extracted PLEXOS artefacts (``.accdb``
solution databases, log files, stitched comparison cases, LP output)
into bare ``tempfile.mkdtemp`` dirs that were never removed.  On hosts
where ``/tmp`` is a tmpfs every byte there is charged to the user's
memory cgroup; the leaked dirs (~270 MB per CEN RES bundle) filled
32 GiB and starved the host.

Every scratch or cache file of the converter therefore lives under
``~/tmp/gtopt/<sub>`` (each created component mode 0o700), never under
:func:`tempfile.gettempdir`:

* :func:`scratch_dir` -- a fresh process-lifetime dir under
  ``~/tmp/gtopt/plexos2gtopt`` removed by an ``atexit`` hook (also on an
  unhandled exception).  A ``SIGKILL`` still leaks it, but on disk, not
  in tmpfs.  ``GTOPT_KEEP_SCRATCH=1`` keeps the dirs for debugging.
* :func:`scratch_root` -- the parent for ``TemporaryDirectory(dir=...)``
  users and for the per-bundle RES extraction cache
  (``~/tmp/gtopt/plexos_layout``, see
  :func:`plexos_block_layout.materialize_res_accdb`).
"""

from __future__ import annotations

import atexit
import os
import shutil
import tempfile
from pathlib import Path

#: Root of every plexos2gtopt scratch / cache dir, relative to ``$HOME``.
SCRATCH_SUBDIR = Path("tmp") / "gtopt"
#: Sub-dir of :data:`SCRATCH_SUBDIR` for process-lifetime scratch dirs.
SCRATCH_SUB = "plexos2gtopt"

_KEEP_ENV = "GTOPT_KEEP_SCRATCH"
_KEEP_VALUES = {"1", "true", "yes", "on"}


def make_private_dirs(path: Path) -> Path:
    """``mkdir -p path`` creating every missing component with mode 0o700."""
    missing: list[Path] = []
    cur = path
    while not cur.exists():
        missing.append(cur)
        cur = cur.parent
    for comp in reversed(missing):
        comp.mkdir(mode=0o700, exist_ok=True)
    return path


def scratch_path(sub: str) -> Path:
    """``~/tmp/gtopt/<sub>`` (not created)."""
    return Path.home() / SCRATCH_SUBDIR / sub


def scratch_root(sub: str = SCRATCH_SUB) -> Path:
    """``~/tmp/gtopt/<sub>``, created (0o700) if missing."""
    return make_private_dirs(scratch_path(sub))


def keep_scratch() -> bool:
    """True when ``GTOPT_KEEP_SCRATCH`` requests preserved scratch dirs."""
    return os.environ.get(_KEEP_ENV, "").strip().lower() in _KEEP_VALUES


def scratch_dir(prefix: str) -> Path:
    """A fresh ``~/tmp/gtopt/plexos2gtopt/<prefix>*`` dir removed at exit.

    The ``atexit`` hook removes it recursively (errors ignored) unless
    :func:`keep_scratch` is enabled; the caller then owns the cleanup.
    """
    d = Path(tempfile.mkdtemp(prefix=prefix, dir=scratch_root()))
    if not keep_scratch():
        atexit.register(shutil.rmtree, d, ignore_errors=True)
    return d
