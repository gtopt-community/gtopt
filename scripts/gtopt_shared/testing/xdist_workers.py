# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Worker count for ``pytest -n auto`` (pytest-xdist).

``scripts/pyproject.toml`` puts ``-n auto`` in ``addopts``; xdist
resolves ``auto`` to one worker per CPU, i.e. 40 workers on the 40-core
nsv hosts.  The suite does not scale that far: many tests spawn gtopt or
another Python of their own, so 40 workers oversubscribe the box and
the run gets slower, not faster.  The ``scripts/conftest.py`` hook
``pytest_xdist_auto_num_workers`` calls :func:`auto_num_workers`, which
caps ``auto`` at :data:`AUTO_WORKER_CAP` workers.

``GTOPT_PYTEST_WORKERS`` overrides the ``auto`` count: a positive
integer sets it, ``all`` restores one worker per CPU (the old
behaviour).  An explicit ``-n N`` never reaches the hook.
"""

from __future__ import annotations

import os

WORKERS_ENV = "GTOPT_PYTEST_WORKERS"
AUTO_WORKER_CAP = 16


class WorkerCountError(ValueError):
    """``GTOPT_PYTEST_WORKERS`` holds an unusable value."""


def cpu_count() -> int:
    """CPUs this process may run on (affinity-aware where available)."""
    getaffinity = getattr(os, "sched_getaffinity", None)
    if getaffinity is not None:
        return max(1, len(getaffinity(0)))
    return max(1, os.cpu_count() or 1)


def auto_num_workers(env_value: str | None, cpus: int) -> int:
    """Workers for ``-n auto``: ``min(cpus, AUTO_WORKER_CAP)`` by default.

    *env_value* is ``$GTOPT_PYTEST_WORKERS``: a positive integer sets the
    count, ``all`` uses every CPU, empty or unset keeps the cap.
    """
    raw = (env_value or "").strip().lower()
    if raw == "all":
        return max(1, cpus)
    if not raw:
        return max(1, min(cpus, AUTO_WORKER_CAP))
    try:
        value = int(raw)
    except ValueError as exc:
        raise WorkerCountError(
            f"{WORKERS_ENV}={env_value!r}: expected a positive integer or 'all'"
        ) from exc
    if value < 1:
        raise WorkerCountError(f"{WORKERS_ENV}={env_value!r}: must be >= 1")
    return value
