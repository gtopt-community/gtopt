# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Background job queue (run_case / job_status / job_log / cancel_job)."""

from __future__ import annotations

import os
import time
from pathlib import Path

import pytest

from gtopt_mcp import _jobs
from gtopt_mcp._jobs import JobManager
from gtopt_mcp._policy import PolicyError

#: Generous bound for tiny fake runs (tests only; product runs never time out).
WAIT = 60.0


def _case(tmp_path: Path) -> Path:
    case = tmp_path / "case"
    case.mkdir(exist_ok=True)
    js = case / "case.json"
    js.write_text("{}")
    return js


def _env(**extra: str) -> dict[str, str]:
    env = os.environ.copy()
    env.update(extra)
    return env


def _cmd(fake: str, out: Path) -> list[str]:
    return [fake, "case.json", "--set", f"output_directory={out}"]


def test_job_runs_and_logs(tmp_path: Path, fake_gtopt: str) -> None:
    mgr = JobManager(1)
    js = _case(tmp_path)
    out = tmp_path / "out"
    job = mgr.submit(js, out, _cmd(fake_gtopt, out), _env())
    assert job.done.wait(WAIT)
    assert job.state == "finished" and job.returncode == 0
    assert (out / "solution.csv").is_file()
    summary = job.summary()
    assert summary["exit"].startswith("exit code 0")
    assert summary["elapsed_s"] >= 0.0
    assert job.log_path is not None and job.log_path.parent == out
    assert job.tail(2) == ["line 1", "line 2"]
    assert job.tail(0) == ["line 2"]  # clamped to >= 1
    assert mgr.get(job.job_id) is job
    assert mgr.jobs() == [job]
    assert mgr.running() == 0
    # cancelling a finished job is a no-op
    assert mgr.cancel(job.job_id).state == "finished"


def test_tail_without_log_file(tmp_path: Path, fake_gtopt: str) -> None:
    mgr = JobManager(1)
    js = _case(tmp_path)
    out = tmp_path / "out"
    job = mgr.submit(js, out, _cmd(fake_gtopt, out), _env())
    assert job.done.wait(WAIT)
    assert job.log_path is not None
    job.log_path.unlink()
    assert job.tail(1) == ["line 2"]  # from the in-memory tail
    job.process = None
    assert job.tail(5) == []
    assert job.summary()["log_path"] is None


def test_failed_job(tmp_path: Path, fake_gtopt: str) -> None:
    mgr = JobManager(1)
    js = _case(tmp_path)
    out = tmp_path / "out"
    job = mgr.submit(js, out, _cmd(fake_gtopt, out), _env(FAKE_GTOPT_RC="2"))
    assert job.done.wait(WAIT)
    assert job.state == "failed" and job.returncode == 2
    assert "input error" in job.summary()["exit"]


def test_missing_binary_fails_cleanly(tmp_path: Path) -> None:
    mgr = JobManager(1)
    js = _case(tmp_path)
    job = mgr.submit(js, tmp_path / "o", [str(tmp_path / "nope")], _env())
    assert job.done.wait(WAIT)
    assert job.state == "failed" and job.error


def test_queue_and_cancel(tmp_path: Path, fake_gtopt: str) -> None:
    mgr = JobManager(1)
    js = _case(tmp_path)
    slow = _env(FAKE_GTOPT_SLEEP="30")
    first = mgr.submit(js, tmp_path / "o1", _cmd(fake_gtopt, tmp_path / "o1"), slow)
    second = mgr.submit(js, tmp_path / "o2", _cmd(fake_gtopt, tmp_path / "o2"), slow)
    deadline = time.monotonic() + WAIT
    while first.state != "running" or not first.tail(1):
        assert time.monotonic() < deadline
        time.sleep(0.05)
    assert second.state == "queued"
    assert mgr.running() == 1
    assert mgr.cancel(second.job_id).state == "cancelled"
    mgr.cancel(first.job_id)
    assert first.done.wait(WAIT)
    assert first.state == "cancelled"
    assert second.done.wait(WAIT)
    assert second.state == "cancelled"
    assert not (tmp_path / "o2").exists()


def test_shutdown_terminates_running(tmp_path: Path, fake_gtopt: str) -> None:
    mgr = JobManager(2)
    js = _case(tmp_path)
    job = mgr.submit(
        js,
        tmp_path / "o",
        _cmd(fake_gtopt, tmp_path / "o"),
        _env(FAKE_GTOPT_SLEEP="30"),
    )
    deadline = time.monotonic() + WAIT
    while job.state != "running" or job.process is None:
        assert time.monotonic() < deadline
        time.sleep(0.05)
    mgr.shutdown()
    assert job.done.wait(WAIT)
    assert job.state == "cancelled"


def test_unknown_job_and_forgetting(
    tmp_path: Path, fake_gtopt: str, monkeypatch: pytest.MonkeyPatch
) -> None:
    mgr = JobManager(1)
    with pytest.raises(PolicyError, match="unknown job_id"):
        mgr.get("nope")
    monkeypatch.setattr(_jobs, "MAX_FINISHED_JOBS", 2)
    js = _case(tmp_path)
    ids = []
    for i in range(4):
        out = tmp_path / f"o{i}"
        job = mgr.submit(js, out, _cmd(fake_gtopt, out), _env())
        assert job.done.wait(WAIT)
        ids.append(job.job_id)
    kept = [j.job_id for j in mgr.jobs()]
    assert ids[-1] in kept and ids[0] not in kept
    assert len(kept) <= 2
