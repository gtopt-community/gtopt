# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Parallel map over the (scene, phase) partitions of a streaming check.

The streaming checks (negative-dual attribution, loss thermal cost exposure,
battery simultaneity) read one (scene, phase) partition at a time and
fold it into a running state.  :func:`map_chunks` cuts the ordered
partition keys into contiguous chunks, runs ``fn(chunk, *args)`` for
every chunk on a pool and returns the results in CHUNK order; the caller
folds them in that order with the same code as the serial loop, so the
result is identical to ``workers = 1``.

Pool type:

* **processes** when the analysis has no decrypt key -- the per-partition
  work is pandas merges / groupbys that hold the GIL.  Each process gets
  the reader context WITHOUT a key (:meth:`._sealed.SealedContext.without_key`)
  and the parent's working directory;
* **threads** when a key is loaded: the key bytes never leave this
  process (never pickled, never logged), and sealed streams are
  decrypted in memory as in the serial run.

The workers' sealed-output records (streams sealed without a key,
omitted, decrypted) are folded back into the caller's context in chunk
order (:meth:`._sealed.SealedContext.merge_child`).
"""

from __future__ import annotations

import os
from collections.abc import Callable, Sequence
from typing import Any

from gtopt_shared.parallel import Task, chunks, run_ordered

from . import _sealed

#: Chunks per process worker (balances dense and empty partitions).
CHUNKS_PER_WORKER = 4


def uses_threads() -> bool:
    """True when the chunks run on threads (a decrypt key is loaded)."""
    return _sealed.current().key is not None


def _run_chunk(
    fn: Callable[..., Any],
    keys: list[Any],
    args: tuple,
    ctx: _sealed.SealedContext,
    cwd: str | None,
) -> tuple[Any, _sealed.SealedContext]:
    """Worker: ``fn(keys, *args)`` under *ctx* (in *cwd* for processes)."""
    if cwd is not None:
        os.chdir(cwd)
    with _sealed.using(ctx):
        return fn(keys, *args), ctx


def map_chunks(
    label: str,
    fn: Callable[..., Any],
    keys: Sequence[Any],
    workers: int,
    *args: Any,
) -> list[Any]:
    """``[fn(chunk, *args) for chunk in chunks(keys)]`` on a pool, in
    chunk order (module doc).  *fn* must be a module-level function and
    *args* picklable (process pool) -- never the key."""
    parent = _sealed.current()
    threads = parent.key is not None
    n_chunks = workers if threads else workers * CHUNKS_PER_WORKER
    cwd = None if threads else os.getcwd()
    tasks = []
    for i, part in enumerate(chunks(list(keys), n_chunks)):
        ctx = parent.child(parent.step) if threads else parent.without_key()
        tasks.append(Task(f"{label} chunk {i}", _run_chunk, (fn, part, args, ctx, cwd)))
    out = []
    for result, ctx in run_ordered(tasks, workers, "thread" if threads else "process"):
        parent.merge_child(ctx)
        out.append(result)
    return out
