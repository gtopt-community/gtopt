# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Background gtopt runs (``run_case`` / ``job_status`` / ``job_log``).

Each job runs gtopt through :class:`run_gtopt._process.SolverProcess`
(captured stdout+stderr, own session, killed with the server on Linux)
on a worker thread.  At most ``max_jobs`` run at a time; further jobs
wait in a queue.  There is deliberately **no timeout**: a solve runs
until it ends or the client calls ``cancel_job``.
"""

from __future__ import annotations

import signal
import threading
import time
import uuid
from collections import deque
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from run_gtopt._process import SolverProcess, describe_exit

from gtopt_mcp._policy import PolicyError

#: Most lines ``job_log`` returns.
MAX_TAIL_LINES = 2000
#: Bytes read from the end of the log for a tail.
MAX_TAIL_BYTES = 1024 * 1024
#: Finished jobs remembered (oldest dropped first).
MAX_FINISHED_JOBS = 100

QUEUED, RUNNING, FINISHED, FAILED, CANCELLED = (
    "queued",
    "running",
    "finished",
    "failed",
    "cancelled",
)
_DONE = (FINISHED, FAILED, CANCELLED)


@dataclass
class Job:
    """One gtopt run."""

    job_id: str
    case_json: Path
    output_dir: Path
    command: list[str]
    env: dict[str, str]
    state: str = QUEUED
    created: float = field(default_factory=time.time)
    started: float | None = None
    ended: float | None = None
    returncode: int | None = None
    error: str | None = None
    cancel_requested: bool = False
    process: SolverProcess | None = None
    done: threading.Event = field(default_factory=threading.Event)

    def summary(self) -> dict[str, Any]:
        """JSON view of the job (no solution parsing)."""
        now = time.time()
        end = self.ended if self.ended is not None else now
        return {
            "job_id": self.job_id,
            "state": self.state,
            "case_json": str(self.case_json),
            "output_dir": str(self.output_dir),
            "command": self.command,
            "returncode": self.returncode,
            "exit": describe_exit(self.returncode) if self.state in _DONE else None,
            "error": self.error,
            "elapsed_s": round(end - self.started, 3) if self.started else 0.0,
            "log_path": str(self.log_path) if self.log_path else None,
        }

    @property
    def log_path(self) -> Path | None:
        """The captured gtopt stdout+stderr, once gtopt printed something."""
        return None if self.process is None else self.process.capture_path

    def tail(self, lines: int) -> list[str]:
        """Last *lines* lines of the captured output."""
        lines = max(1, min(int(lines), MAX_TAIL_LINES))
        path = self.log_path
        if path is not None and path.is_file():
            with path.open("rb") as fh:
                size = fh.seek(0, 2)
                fh.seek(max(0, size - MAX_TAIL_BYTES))
                text = fh.read().decode("utf-8", errors="replace")
            return list(deque(text.splitlines(), maxlen=lines))
        if self.process is not None:
            return list(self.process.tail)[-lines:]
        return []


class JobManager:
    """Runs jobs on worker threads, ``max_jobs`` at a time."""

    def __init__(self, max_jobs: int = 1) -> None:
        self._slots = threading.BoundedSemaphore(max(1, max_jobs))
        self._lock = threading.Lock()
        self._jobs: dict[str, Job] = {}

    def submit(
        self, case_json: Path, output_dir: Path, command: list[str], env: dict[str, str]
    ) -> Job:
        """Queue a run of *command* in the case directory; return the job."""
        job = Job(
            job_id=uuid.uuid4().hex[:12],
            case_json=case_json,
            output_dir=output_dir,
            command=command,
            env=env,
        )
        with self._lock:
            self._forget_old()
            self._jobs[job.job_id] = job
        threading.Thread(
            target=self._run, args=(job,), daemon=True, name=f"gtopt-job-{job.job_id}"
        ).start()
        return job

    def _forget_old(self) -> None:
        done = [j for j in self._jobs.values() if j.state in _DONE]
        for job in sorted(done, key=lambda j: j.created)[
            : max(0, len(done) - MAX_FINISHED_JOBS + 1)
        ]:
            del self._jobs[job.job_id]

    def _run(self, job: Job) -> None:
        try:
            with self._slots:
                with self._lock:
                    if job.cancel_requested:
                        return
                    job.state = RUNNING
                    job.started = time.time()
                    job.output_dir.mkdir(parents=True, exist_ok=True)
                    proc = SolverProcess(
                        job.command,
                        job.env,
                        capture_dir=job.output_dir,
                        cwd=job.case_json.parent,
                    )
                    job.process = proc
                    proc.start()
                rc = proc.wait()
                job.returncode = rc
                if job.cancel_requested:
                    job.state = CANCELLED
                else:
                    job.state = FINISHED if rc == 0 else FAILED
        except OSError as exc:
            job.state = FAILED
            job.error = str(exc)
        finally:
            job.ended = time.time()
            job.done.set()

    def get(self, job_id: str) -> Job:
        """The job with *job_id* (refused when unknown)."""
        with self._lock:
            job = self._jobs.get(job_id)
        if job is None:
            raise PolicyError(f"unknown job_id {job_id!r}")
        return job

    def jobs(self) -> list[Job]:
        """All remembered jobs, oldest first."""
        with self._lock:
            return sorted(self._jobs.values(), key=lambda j: j.created)

    def cancel(self, job_id: str) -> Job:
        """Stop a queued or running job (SIGTERM; gtopt exits cleanly)."""
        job = self.get(job_id)
        with self._lock:
            if job.state in _DONE:
                return job
            job.cancel_requested = True
            if job.state == QUEUED:
                job.state = CANCELLED
                job.ended = time.time()
            elif job.process is not None:
                job.process.send_signal(signal.SIGTERM)
        return job

    def shutdown(self) -> None:
        """Terminate every running gtopt (server exit)."""
        for job in self.jobs():
            if job.state == RUNNING and job.process is not None:
                job.cancel_requested = True
                job.process.send_signal(signal.SIGTERM)

    def running(self) -> int:
        """Jobs running now."""
        return sum(1 for j in self.jobs() if j.state == RUNNING)
