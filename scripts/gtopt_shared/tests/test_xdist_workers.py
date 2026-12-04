# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``-n auto`` worker cap (gtopt_shared.testing.xdist_workers)."""

from __future__ import annotations

import os

import pytest

from gtopt_shared.testing import xdist_workers as xw


@pytest.mark.parametrize(
    ("env", "cpus", "expected"),
    [
        (None, 40, xw.AUTO_WORKER_CAP),
        ("", 40, xw.AUTO_WORKER_CAP),
        ("  ", 8, 8),
        (None, 4, 4),
        (None, 0, 1),
        ("all", 40, 40),
        (" ALL ", 0, 1),
        ("24", 40, 24),
        ("3", 2, 3),
    ],
)
def test_auto_num_workers(env: str | None, cpus: int, expected: int) -> None:
    assert xw.auto_num_workers(env, cpus) == expected


@pytest.mark.parametrize("env", ["many", "1.5", "0", "-2"])
def test_auto_num_workers_rejects_bad_values(env: str) -> None:
    with pytest.raises(xw.WorkerCountError, match=xw.WORKERS_ENV):
        xw.auto_num_workers(env, 8)


def test_cpu_count_uses_affinity(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(os, "sched_getaffinity", lambda _pid: {0, 1, 2}, raising=False)
    assert xw.cpu_count() == 3


def test_cpu_count_without_affinity(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.delattr(os, "sched_getaffinity", raising=False)
    monkeypatch.setattr(os, "cpu_count", lambda: None)
    assert xw.cpu_count() == 1
    monkeypatch.setattr(os, "cpu_count", lambda: 6)
    assert xw.cpu_count() == 6
