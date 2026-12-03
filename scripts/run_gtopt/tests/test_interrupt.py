# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for run_gtopt._interrupt (Ctrl-C escalation) and its wiring."""

from __future__ import annotations

import functools
import io
import os
import signal
import threading
import time
from collections.abc import Callable, Iterator
from pathlib import Path

import pytest

from run_gtopt import _runner
from run_gtopt._interrupt import InterruptController
from run_gtopt._process import SolverProcess


class _Proc:
    def __init__(self) -> None:
        self.signals: list[int] = []
        self.alive = True

    def send_signal(self, sig: int) -> None:
        self.signals.append(sig)

    def poll(self) -> int | None:
        return None if self.alive else 0


class _Clock:
    def __init__(self) -> None:
        self.now = 0.0

    def __call__(self) -> float:
        return self.now


def _ctl(stop_ok: bool = True) -> tuple[InterruptController, _Proc, list[str], _Clock]:
    proc = _Proc()
    msgs: list[str] = []
    clock = _Clock()
    ctl = InterruptController(
        proc, lambda: stop_ok, msgs.append, grace_s=10.0, clock=clock
    )
    return ctl, proc, msgs, clock


def test_escalation_stop_term_kill() -> None:
    ctl, proc, msgs, _clock = _ctl()
    ctl.on_interrupt()
    assert ctl.stop_requested and not proc.signals
    assert "graceful stop requested" in msgs[-1]
    ctl.on_interrupt()
    assert proc.signals == [signal.SIGTERM] and ctl.forced == "terminated"
    assert "stopping…" in msgs[-1]
    ctl.on_interrupt()
    assert proc.signals[-1] == signal.SIGKILL and ctl.forced == "killed"
    ctl.on_interrupt()  # 4th+ keeps killing
    assert proc.signals[-1] == signal.SIGKILL


def test_stop_request_failure_is_reported() -> None:
    ctl, _proc, msgs, _clock = _ctl(stop_ok=False)
    ctl.on_interrupt()
    assert not ctl.stop_requested
    assert "could not write the stop request" in msgs[-1]


def test_sigterm_grace_then_sigkill() -> None:
    ctl, proc, msgs, clock = _ctl()
    ctl.tick()  # nothing armed
    ctl.terminate("q (quit)")
    ctl.terminate("again")  # idempotent
    assert proc.signals == [signal.SIGTERM]
    clock.now = 9.9
    ctl.tick()
    assert proc.signals == [signal.SIGTERM]
    clock.now = 10.0
    ctl.tick()
    assert proc.signals == [signal.SIGTERM, signal.SIGKILL]
    assert "still running 10 s after SIGTERM" in msgs[-1]


def test_no_sigkill_when_already_exited() -> None:
    ctl, proc, _msgs, clock = _ctl()
    ctl.terminate("x")
    proc.alive = False
    clock.now = 100.0
    ctl.tick()
    assert proc.signals == [signal.SIGTERM]


def test_installed_routes_signals_and_restores() -> None:
    ctl, proc, _msgs, _clock = _ctl()
    before_int = signal.getsignal(signal.SIGINT)
    before_term = signal.getsignal(signal.SIGTERM)
    with ctl.installed():
        os.kill(os.getpid(), signal.SIGINT)
        os.kill(os.getpid(), signal.SIGTERM)
        time.sleep(0.05)
    assert ctl.stop_requested
    assert proc.signals == [signal.SIGTERM]
    assert signal.getsignal(signal.SIGINT) is before_int
    assert signal.getsignal(signal.SIGTERM) is before_term


def test_installed_off_main_thread_is_noop() -> None:
    ctl, _proc, _msgs, _clock = _ctl()
    seen: list[object] = []

    def _worker() -> None:
        with ctl.installed() as c:
            seen.append(c)

    t = threading.Thread(target=_worker)
    t.start()
    t.join()
    assert seen == [ctl]


# -- end-to-end: real child, real SIGINT --------------------------------
#
# These tests deliver real SIGINTs to the test process (the pytest-xdist
# worker) and start a real child that may ignore SIGTERM.  To stay
# xdist-safe:
#
# * ``_safe_harness`` installs a recording SIGINT handler for the whole
#   test, so a SIGINT that lands while run_gtopt's handler is not
#   installed is counted, never raised as KeyboardInterrupt in the worker;
# * each Ctrl-C is sent only once run_gtopt's handler is installed and
#   has consumed the previous one (two pending SIGINTs would coalesce);
# * the child leads its own session (``SolverProcess``), and teardown
#   SIGKILLs that group -- only it, never pid 0 or the worker's group --
#   while the child is still unreaped, so its pid cannot be recycled;
# * the fake gtopt also exits by itself once its parent is gone, so
#   nothing outlives a worker that dies anyway.

#: Generous bound for the harness waits (never reached unless broken).
_HARNESS_WAIT_S = 120.0

#: sh prelude: ``parent_alive`` is false once the launching process is
#: gone (reparented); reads /proc without forking, ``kill -0`` elsewhere.
_PARENT_CHECK = """parent=$PPID
parent_alive() {
  if [ -r /proc/$$/stat ]; then
    read -r _pid _comm _state ppid _rest < /proc/$$/stat
    [ "$ppid" = "$parent" ]
  else
    kill -0 "$parent" 2>/dev/null
  fi
}
"""


def _fake_gtopt(tmp_path: Path, body: str) -> str:
    script = tmp_path / "fake_gtopt"
    script.write_text("#!/bin/sh\n" + _PARENT_CHECK + body + "\n", encoding="utf-8")
    script.chmod(0o755)
    return str(script)


class _Harness:
    """Children and controllers created by ``_run_batch`` in one test."""

    def __init__(self, base_handler: Callable[[int, object], None]) -> None:
        self.base_handler = base_handler
        self.procs: list[SolverProcess] = []
        self.ctls: list[InterruptController] = []
        #: SIGINTs that arrived while run_gtopt's handler was not installed
        self.stray: list[int] = []
        self.done = threading.Event()

    def _wait_for(self, cond: Callable[[], bool]) -> bool:
        deadline = time.monotonic() + _HARNESS_WAIT_S
        while not cond():
            if self.done.is_set() or time.monotonic() > deadline:
                return False
            time.sleep(0.01)
        return True

    def _ready_for(self, k: int) -> bool:
        """run_gtopt's handler is installed and consumed *k* Ctrl-Cs."""
        return (
            bool(self.ctls)
            and self.ctls[0].interrupts == k
            and signal.getsignal(signal.SIGINT) is not self.base_handler
        )

    def ctrl_c(self, times: int) -> threading.Thread:
        """Send *times* Ctrl-Cs, each once run_gtopt is ready for it."""

        def _run() -> None:
            for k in range(times):
                if not self._wait_for(functools.partial(self._ready_for, k)):
                    return
                os.kill(os.getpid(), signal.SIGINT)

        t = threading.Thread(target=_run, daemon=True, name="fake-ctrl-c")
        t.start()
        return t

    def reap(self) -> None:
        """SIGKILL every child group still unreaped, then reap it."""
        self.done.set()
        for sp in self.procs:
            popen = sp.proc
            if popen is None:
                continue
            # Unreaped (returncode None): the pid -- the group id, since
            # the child leads its own session -- cannot be recycled yet.
            if popen.returncode is None and popen.pid > 1 and popen.pid != os.getpgrp():
                try:
                    os.killpg(popen.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
            popen.wait()


@pytest.fixture(name="harness")
def _safe_harness(monkeypatch: pytest.MonkeyPatch) -> Iterator[_Harness]:
    def _record(sig: int, _frame: object) -> None:
        h.stray.append(sig)

    h = _Harness(_record)
    old_int = signal.signal(signal.SIGINT, _record)

    class _TrackedProcess(SolverProcess):
        def start(self) -> None:
            h.procs.append(self)
            super().start()

    class _TrackedController(InterruptController):
        def __init__(self, *args: object, **kwargs: object) -> None:
            super().__init__(*args, **kwargs)  # type: ignore[arg-type]
            h.ctls.append(self)

    monkeypatch.setattr(_runner, "SolverProcess", _TrackedProcess)
    monkeypatch.setattr(_runner, "InterruptController", _TrackedController)
    try:
        yield h
    finally:
        h.reap()
        signal.signal(signal.SIGINT, old_int)


def test_batch_first_ctrl_c_is_graceful_stop(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, harness: _Harness
) -> None:
    """Fake SDDP loop: exits 0 once the stop-request file appears."""
    out = tmp_path / "output"
    out.mkdir()
    err = io.StringIO()
    monkeypatch.setattr(_runner.sys, "stderr", err)
    monkeypatch.setattr(_runner.sys, "stdout", io.StringIO())
    gtopt = _fake_gtopt(
        tmp_path,
        f"while [ ! -f {out}/sddp_stop_request.json ] && parent_alive;"
        " do sleep 0.05; done;"
        f' echo \'{{"status": "stopped", "iteration": 2}}\''
        f" > {out}/solver_status.json; exit 0",
    )
    t = harness.ctrl_c(1)
    rc = _runner._run_batch([gtopt], {}, tmp_path, out)  # pylint: disable=protected-access
    harness.done.set()
    t.join()
    assert rc == 0
    text = err.getvalue()
    assert "graceful stop requested" in text
    assert "[||] Stopped on request" in text


def test_batch_ctrl_c_escalates_to_kill(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, harness: _Harness
) -> None:
    """A gtopt that ignores the stop file and SIGTERM ends with SIGKILL."""
    err = io.StringIO()
    monkeypatch.setattr(_runner.sys, "stderr", err)
    monkeypatch.setattr(_runner.sys, "stdout", io.StringIO())
    gtopt = _fake_gtopt(
        tmp_path, "trap '' TERM; while parent_alive; do sleep 0.05; done"
    )
    t = harness.ctrl_c(3)
    rc = _runner._run_batch([gtopt], {}, tmp_path, tmp_path / "out")  # pylint: disable=protected-access
    harness.done.set()
    t.join()
    assert rc == 128 + signal.SIGKILL
    text = err.getvalue()
    assert "sent SIGTERM" in text and "sent SIGKILL" in text
    assert "Interrupted — gtopt was killed" in text


def test_batch_stop_request_without_output_dir(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, harness: _Harness
) -> None:
    monkeypatch.setattr(_runner, "_resolve_log_dir_candidates", lambda _c, _o=None: [])
    err = io.StringIO()
    monkeypatch.setattr(_runner.sys, "stderr", err)
    gtopt = _fake_gtopt(tmp_path, "while parent_alive; do sleep 0.05; done")
    t = harness.ctrl_c(2)
    rc = _runner._run_batch([gtopt], {}, tmp_path)  # pylint: disable=protected-access
    harness.done.set()
    t.join()
    assert rc == 128 + signal.SIGTERM
    assert "could not write the stop request" in err.getvalue()


def test_send_signal_hits_only_the_child_group(harness: _Harness) -> None:
    """SolverProcess signals its own group: grandchildren die, we live."""
    sp = _runner.SolverProcess(
        ["/bin/sh", "-c", "sleep 300 & echo $!; wait"], {}, capture_dir=None
    )
    sp.start()
    assert sp.proc is not None
    child = sp.proc.pid
    assert os.getpgid(child) == child != os.getpgrp()
    assert harness._wait_for(lambda: bool(sp.tail))  # pylint: disable=protected-access
    grandchild = int(sp.tail[0])
    assert os.getpgid(grandchild) == child
    sp.send_signal(signal.SIGKILL)
    assert sp.wait() == -signal.SIGKILL
    # The grandchild was in the group: it is gone (or a zombie of init).
    assert harness._wait_for(  # pylint: disable=protected-access
        lambda: _gone_or_zombie(grandchild, child)
    )


def _gone_or_zombie(pid: int, pgid: int) -> bool:
    """*pid* left group *pgid*: exited, recycled, or an unreaped zombie."""
    try:
        if os.getpgid(pid) != pgid:
            return True
        stat = Path(f"/proc/{pid}/stat").read_text(encoding="utf-8")
    except OSError:
        return True
    return stat.rsplit(")", 1)[-1].split()[0] == "Z"
