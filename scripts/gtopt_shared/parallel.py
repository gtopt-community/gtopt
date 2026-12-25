# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Bounded, deterministic worker pools for the gtopt check tools.

One helper for gtopt_check_output, gtopt_check_lp and run_gtopt:

* :func:`detected_cores` -- the core count gtopt itself sizes its work
  pools with (``physical_concurrency()`` in ``source/hardware_info.cpp``:
  the distinct ``(physical_package_id, core_id)`` pairs of the
  ``/sys/devices/system/cpu`` topology, else the logical CPU count),
  restricted to the CPUs of the process affinity mask
  (``os.sched_getaffinity``), so ``taskset`` narrows it; on an
  unrestricted process it is exactly gtopt's count.  gtopt does not
  read a cgroup ``cpu.max`` quota, so neither does this;
* :func:`apply_cpu_quota` -- gtopt's ``--cpu-quota PCT``
  (``ceil(cores x PCT / 100)``, at least 1, only for 0 < PCT < 100);
* :func:`resolve_workers` -- ``--workers N|auto`` / ``$GTOPT_CHECK_WORKERS``
  -> an int (``auto`` = :func:`detected_cores`);
* :func:`run_ordered` -- run named tasks on a thread or process pool and
  return their results in TASK order (never completion order), so a
  parallel run reports exactly what the serial one does.  The first
  failing task in task order re-raises its own exception (type kept),
  with a note naming the task.  There is no timeout.

``workers <= 1`` runs the tasks inline, one after the other, in the
caller's thread: the serial code path.
"""

from __future__ import annotations

import logging
import math
import multiprocessing
import os
from collections.abc import Callable, Sequence
import importlib
from concurrent.futures import Executor, ThreadPoolExecutor
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

#: Environment variable overriding the ``auto`` worker count.
WORKERS_ENV = "GTOPT_CHECK_WORKERS"
AUTO = "auto"

_log = logging.getLogger(__name__)

_SYS_CPU = Path("/sys/devices/system/cpu")


def _affinity() -> set[int] | None:
    getter = getattr(os, "sched_getaffinity", None)
    if getter is None:
        return None
    try:
        return set(getter(0))
    except OSError:
        return None


def _read_int(path: Path) -> int:
    try:
        return int(path.read_text(encoding="ascii").strip())
    except (OSError, ValueError):
        return -1


def physical_cores(cpus: set[int] | None = None, sys_cpu: Path = _SYS_CPU) -> int:
    """Distinct physical cores among *cpus* (all CPUs when ``None``) from
    the sysfs topology, as gtopt's ``physical_concurrency()``; 0 when the
    topology cannot be read."""
    cores: set[tuple[int, int]] = set()
    try:
        entries = list(sys_cpu.iterdir())
    except OSError:
        return 0
    for entry in entries:
        name = entry.name
        if not (name.startswith("cpu") and name[3:].isdigit()):
            continue
        if cpus is not None and int(name[3:]) not in cpus:
            continue
        pkg = _read_int(entry / "topology" / "physical_package_id")
        core = _read_int(entry / "topology" / "core_id")
        if pkg >= 0 and core >= 0:
            cores.add((pkg, core))
    return len(cores)


def detected_cores(sys_cpu: Path = _SYS_CPU) -> int:
    """Cores gtopt would use (see the module doc), at least 1."""
    cpus = _affinity()
    phys = physical_cores(cpus, sys_cpu)
    if phys > 0:
        return phys
    if cpus:
        return len(cpus)
    return os.cpu_count() or 1


def apply_cpu_quota(cores: int, pct: float | None) -> int:
    """gtopt's ``--cpu-quota``: ``ceil(cores x pct / 100)`` for
    0 < pct < 100 (at least 1), else *cores* unchanged."""
    if pct is None or not 0.0 < pct < 100.0:
        return cores
    return max(1, math.ceil(cores * pct / 100.0))


def parse_workers(value: str | int | None) -> int | None:
    """``N`` (>= 1) -> N, ``auto`` / empty / ``None`` -> ``None``.

    Raises ``ValueError`` on anything else (0, negative, junk)."""
    if value is None:
        return None
    text = str(value).strip().lower()
    if text in ("", AUTO):
        return None
    try:
        count = int(text)
    except ValueError:
        raise ValueError(
            f"worker count must be an integer >= 1 or 'auto', got {value!r}"
        ) from None
    if count < 1:
        raise ValueError(f"worker count must be >= 1 or 'auto', got {value!r}")
    return count


def resolve_workers(
    value: str | int | None = None,
    *,
    default: int | None = None,
    env: str = WORKERS_ENV,
) -> int:
    """Worker count: explicit *value*, else ``$GTOPT_CHECK_WORKERS``,
    else *default* (a caller-known core count), else
    :func:`detected_cores`.  ``auto`` at any level falls through."""
    explicit = parse_workers(value)
    if explicit is not None:
        return explicit
    try:
        from_env = parse_workers(os.environ.get(env))
    except ValueError as exc:
        # A bad environment value must not kill a run (possibly after
        # gtopt has finished): report it, name the variable, ignore it.
        _log.warning("$%s ignored: %s", env, exc)
        from_env = None
    if from_env is not None:
        return from_env
    if default is not None and default >= 1:
        return default
    return detected_cores()


def workers_arg(value: str) -> str:
    """argparse ``type=`` of ``--workers``: ``auto`` or an int >= 1."""
    try:
        parse_workers(value)
    except ValueError as exc:
        import argparse  # noqa: PLC0415

        raise argparse.ArgumentTypeError(str(exc)) from None
    return value


@dataclass
class Task:
    """One named unit of work: ``fn(*args, **kwargs)``."""

    name: str
    fn: Callable[..., Any]
    args: Sequence[Any] = ()
    kwargs: dict[str, Any] = field(default_factory=dict)


def _note(exc: BaseException, name: str) -> BaseException:
    adder = getattr(exc, "add_note", None)
    if adder is not None:
        adder(f"in task {name!r}")
    return exc


def _executor(kind: str, workers: int) -> Executor:
    if kind == "process":
        # forkserver: never fork() a parent that already runs threads
        # (Arrow's pool, a thread pool of checks).
        # The executor class is looked up in sys.modules at call time: its
        # worker function is pickled by reference, so a class from a stale
        # module object (a tool that re-imported the stdlib) cannot start.
        process = importlib.import_module("concurrent.futures.process")
        ctx = multiprocessing.get_context("forkserver")
        return process.ProcessPoolExecutor(max_workers=workers, mp_context=ctx)
    if kind == "thread":
        return ThreadPoolExecutor(max_workers=workers)
    raise ValueError(f"unknown pool kind {kind!r}")


def run_ordered(tasks: Sequence[Task], workers: int, kind: str = "thread") -> list:
    """Results of *tasks* in task order.

    ``workers <= 1`` or a single task: inline, serially (an exception
    stops the run at once, as a plain loop would).  Otherwise a pool of
    ``min(workers, len(tasks))`` threads or processes (``kind``); every
    task runs to completion (no timeout), then the first failure in task
    order is re-raised with a note naming the task."""
    if workers <= 1 or len(tasks) <= 1:
        out = []
        for task in tasks:
            try:
                out.append(task.fn(*task.args, **task.kwargs))
            except Exception as exc:
                _note(exc, task.name)
                raise
        return out
    with _executor(kind, min(workers, len(tasks))) as pool:
        futures = [pool.submit(t.fn, *t.args, **t.kwargs) for t in tasks]
        results: list[Any] = []
        failure: BaseException | None = None
        for task, fut in zip(tasks, futures):
            err = fut.exception()
            if err is not None:
                if failure is None:
                    failure = _note(err, task.name)
                results.append(None)
            else:
                results.append(fut.result())
    if failure is not None:
        raise failure
    return results


def chunks(items: Sequence[Any], n_chunks: int) -> list[list[Any]]:
    """*items* cut into at most *n_chunks* contiguous, order-keeping
    slices of near-equal length (no empty slice)."""
    n_chunks = max(1, min(n_chunks, len(items)))
    size, extra = divmod(len(items), n_chunks)
    out: list[list[Any]] = []
    start = 0
    for i in range(n_chunks):
        stop = start + size + (1 if i < extra else 0)
        out.append(list(items[start:stop]))
        start = stop
    return [c for c in out if c]
