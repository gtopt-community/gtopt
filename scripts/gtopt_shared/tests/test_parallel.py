# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_shared.parallel: core detection, worker resolution, ordered pools."""

from __future__ import annotations

import argparse
import os
import threading
from pathlib import Path

import pytest

from gtopt_shared import parallel as par


def _topology(root: Path, cpus: dict[int, tuple[int, int]]) -> Path:
    for cpu, (pkg, core) in cpus.items():
        topo = root / f"cpu{cpu}" / "topology"
        topo.mkdir(parents=True)
        (topo / "physical_package_id").write_text(f"{pkg}\n", encoding="ascii")
        (topo / "core_id").write_text(f"{core}\n", encoding="ascii")
    (root / "cpufreq").mkdir()  # not a cpuN entry
    (root / "cpu9").mkdir()  # no topology: skipped
    return root


# 2 packages x 2 cores x 2 SMT threads = 8 logical, 4 physical.
_SMT = {
    0: (0, 0),
    1: (0, 1),
    2: (1, 0),
    3: (1, 1),
    4: (0, 0),
    5: (0, 1),
    6: (1, 0),
    7: (1, 1),
}


def test_physical_cores_counts_distinct_package_core(tmp_path: Path) -> None:
    root = _topology(tmp_path / "cpu", _SMT)
    assert par.physical_cores(None, root) == 4
    assert par.physical_cores({0, 4}, root) == 1  # SMT siblings
    assert par.physical_cores({0, 1}, root) == 2
    assert par.physical_cores(None, tmp_path / "missing") == 0


def test_physical_cores_ignores_bad_values(tmp_path: Path) -> None:
    root = _topology(tmp_path / "cpu", {0: (0, 0)})
    (root / "cpu0" / "topology" / "core_id").write_text("x", encoding="ascii")
    assert par.physical_cores(None, root) == 0


def test_detected_cores_affinity_and_fallbacks(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    root = _topology(tmp_path / "cpu", _SMT)
    monkeypatch.setattr(par, "_affinity", lambda: {0, 1, 4, 5})
    assert par.detected_cores(root) == 2
    # No topology: the affinity size, then os.cpu_count().
    assert par.detected_cores(tmp_path / "none") == 4
    monkeypatch.setattr(par, "_affinity", lambda: None)
    monkeypatch.setattr(os, "cpu_count", lambda: 6)
    assert par.detected_cores(tmp_path / "none") == 6
    monkeypatch.setattr(os, "cpu_count", lambda: None)
    assert par.detected_cores(tmp_path / "none") == 1


def test_affinity_probe(monkeypatch: pytest.MonkeyPatch) -> None:
    if hasattr(os, "sched_getaffinity"):
        assert par._affinity() == set(os.sched_getaffinity(0))  # noqa: SLF001

        def fail(_pid: int) -> set[int]:
            raise OSError("no")

        monkeypatch.setattr(os, "sched_getaffinity", fail)
        assert par._affinity() is None  # noqa: SLF001
    monkeypatch.delattr(os, "sched_getaffinity", raising=False)
    assert par._affinity() is None  # noqa: SLF001
    assert par.detected_cores() >= 1


@pytest.mark.parametrize(
    ("cores", "pct", "want"),
    [(9, 30.0, 3), (9, None, 9), (9, 0.0, 9), (9, 100.0, 9), (4, 1.0, 1)],
)
def test_apply_cpu_quota(cores: int, pct: float | None, want: int) -> None:
    assert par.apply_cpu_quota(cores, pct) == want


def test_parse_workers() -> None:
    assert par.parse_workers(None) is None
    assert par.parse_workers("auto") is None
    assert par.parse_workers(" AUTO ") is None
    assert par.parse_workers("") is None
    assert par.parse_workers("3") == 3
    assert par.parse_workers(2) == 2
    for bad in ("0", "-2", "x"):
        with pytest.raises(ValueError):
            par.parse_workers(bad)


def test_resolve_workers_precedence(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(par, "detected_cores", lambda: 12)
    monkeypatch.delenv(par.WORKERS_ENV, raising=False)
    assert par.resolve_workers() == 12
    assert par.resolve_workers("auto") == 12
    assert par.resolve_workers(None, default=5) == 5
    assert par.resolve_workers(None, default=0) == 12
    monkeypatch.setenv(par.WORKERS_ENV, "3")
    assert par.resolve_workers(None, default=5) == 3
    assert par.resolve_workers("2") == 2
    monkeypatch.setenv(par.WORKERS_ENV, "auto")
    assert par.resolve_workers() == 12


def test_workers_arg() -> None:
    assert par.workers_arg("auto") == "auto"
    assert par.workers_arg("4") == "4"
    with pytest.raises(argparse.ArgumentTypeError):
        par.workers_arg("0")


def _square(x: int) -> int:
    return x * x


def _fail_on(x: int, bad: int) -> int:
    if x == bad:
        raise KeyError(f"bad {x}")
    return x


def test_run_ordered_serial_is_inline() -> None:
    seen: list[int] = []
    me = threading.get_ident()

    def rec(x: int) -> int:
        assert threading.get_ident() == me
        seen.append(x)
        return x

    tasks = [par.Task(f"t{i}", rec, (i,)) for i in range(5)]
    assert par.run_ordered(tasks, 1) == [0, 1, 2, 3, 4]
    assert seen == [0, 1, 2, 3, 4]
    assert not par.run_ordered([], 4)


def test_run_ordered_serial_stops_at_first_failure() -> None:
    seen: list[int] = []

    def rec(x: int) -> int:
        seen.append(x)
        return _fail_on(x, 1)

    with pytest.raises(KeyError) as exc:
        par.run_ordered([par.Task(f"t{i}", rec, (i,)) for i in range(4)], 1)
    assert seen == [0, 1]
    assert "in task 't1'" in exc.value.__notes__


def test_run_ordered_threads_keep_task_order() -> None:
    """Completion order is reversed by a barrier chain; results are not."""
    n = 4
    events = [threading.Event() for _ in range(n)]
    events[n - 1].set()

    def step(i: int) -> int:
        events[i].wait()  # task i waits for task i + 1 to finish
        if i > 0:
            events[i - 1].set()
        return i

    tasks = [par.Task(f"t{i}", step, (i,)) for i in range(n)]
    assert par.run_ordered(tasks, n, "thread") == list(range(n))


def test_run_ordered_threads_overlap() -> None:
    barrier = threading.Barrier(3)

    def meet(i: int) -> int:
        barrier.wait()  # deadlocks unless all three run at once
        return i

    tasks = [par.Task(f"t{i}", meet, (i,)) for i in range(3)]
    assert par.run_ordered(tasks, 3, "thread") == [0, 1, 2]


def test_run_ordered_first_failure_in_task_order() -> None:
    tasks = [
        par.Task("a", _fail_on, (0, 9)),
        par.Task("b", _fail_on, (1, 1)),
        par.Task("c", _fail_on, (2, 2)),
    ]
    with pytest.raises(KeyError, match="bad 1") as exc:
        par.run_ordered(tasks, 3, "thread")
    assert exc.value.__notes__ == ["in task 'b'"]


def test_run_ordered_processes() -> None:
    tasks = [par.Task(f"sq{i}", _square, (i,)) for i in range(6)]
    assert par.run_ordered(tasks, 3, "process") == [0, 1, 4, 9, 16, 25]
    with pytest.raises(KeyError) as exc:
        par.run_ordered(
            [par.Task("x", _fail_on, (0, 9)), par.Task("y", _fail_on, (5, 5))],
            2,
            "process",
        )
    assert "in task 'y'" in exc.value.__notes__


def test_run_ordered_unknown_kind() -> None:
    with pytest.raises(ValueError, match="pool kind"):
        par.run_ordered([par.Task("a", _square, (1,))] * 2, 2, "gpu")


def test_note_without_add_note() -> None:
    class Plain:  # pylint: disable=too-few-public-methods
        pass

    obj = Plain()
    assert par._note(obj, "t") is obj  # type: ignore[arg-type]  # noqa: SLF001


@pytest.mark.parametrize(
    ("n", "k", "want"),
    [
        (5, 2, [[0, 1, 2], [3, 4]]),
        (3, 8, [[0], [1], [2]]),
        (0, 3, []),
        (4, 0, [[0, 1, 2, 3]]),
    ],
)
def test_chunks(n: int, k: int, want: list[list[int]]) -> None:
    assert par.chunks(list(range(n)), k) == want
