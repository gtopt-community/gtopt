# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for run_gtopt._interrupt (Ctrl-C escalation) and its wiring."""

from __future__ import annotations

import functools
import io
import os
import signal
import sys
import threading
import time
from collections.abc import Callable, Iterator
from pathlib import Path
from typing import Any

import pytest

from run_gtopt import _interrupt, _runner
from run_gtopt._interrupt import (
    STOP_FAST,
    STOP_GRACEFUL,
    STOP_IMMEDIATE,
    InterruptController,
)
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


def _ctl(
    **kwargs: Any,
) -> tuple[InterruptController, _Proc, list[str], _Clock]:
    proc = _Proc()
    msgs: list[str] = []
    clock = _Clock()
    ctl = InterruptController(proc, msgs.append, grace_s=10.0, clock=clock, **kwargs)
    return ctl, proc, msgs, clock


def test_escalation_one_sigterm_per_ctrl_c_then_kill() -> None:
    ctl, proc, msgs, _clock = _ctl()
    ctl.on_interrupt()
    assert proc.signals == [signal.SIGTERM]
    assert ctl.stop_requested and ctl.stop_level == STOP_GRACEFUL
    assert ctl.forced is None
    assert "graceful stop" in msgs[-1] and "Ctrl-C again for a fast stop" in msgs[-1]
    ctl.on_interrupt()
    assert proc.signals == [signal.SIGTERM] * 2 and ctl.stop_level == STOP_FAST
    assert "fast stop" in msgs[-1] and "to exit immediately" in msgs[-1]
    ctl.on_interrupt()
    assert proc.signals == [signal.SIGTERM] * 3
    assert ctl.stop_level == STOP_IMMEDIATE
    assert "immediate exit" in msgs[-1] and "SIGKILL in 10 s" in msgs[-1]
    ctl.on_interrupt()
    assert proc.signals[-1] == signal.SIGKILL and ctl.forced == "killed"
    assert "sent SIGKILL" in msgs[-1]
    ctl.on_interrupt()  # nothing more once killed
    assert proc.signals.count(signal.SIGKILL) == 1
    assert ctl.interrupts == 5


def test_no_timeout_before_the_immediate_level() -> None:
    """A graceful / fast stop may take as long as it needs."""
    ctl, proc, _msgs, clock = _ctl()
    ctl.terminate("q (quit)")
    ctl.terminate("q (quit)")
    clock.now = 1e9
    ctl.tick()
    assert proc.signals == [signal.SIGTERM, signal.SIGTERM]
    assert ctl.forced is None


def test_immediate_level_grace_then_sigkill() -> None:
    ctl, proc, msgs, clock = _ctl()
    ctl.tick()  # nothing armed
    for _ in range(3):
        ctl.request_stop("run_gtopt got SIGTERM", "Send SIGTERM again")
    assert "Send SIGTERM again to kill gtopt" in msgs[-1]
    clock.now = 9.9
    ctl.tick()
    assert proc.signals == [signal.SIGTERM] * 3
    clock.now = 10.0
    ctl.tick()
    assert proc.signals[-1] == signal.SIGKILL
    assert "still running 10 s after the immediate-exit request" in msgs[-1]


def test_nothing_sent_once_gtopt_exited() -> None:
    ctl, proc, msgs, clock = _ctl()
    for _ in range(3):
        ctl.terminate("x")
    proc.alive = False
    clock.now = 100.0
    ctl.tick()
    ctl.on_interrupt()
    ctl.kill("late")
    ctl.suspend()
    assert proc.signals == [signal.SIGTERM] * 3
    assert len(msgs) == 3


def test_forward_usr_signals() -> None:
    ctl, proc, msgs, _clock = _ctl()
    ctl.forward(signal.SIGUSR1)
    assert "checkpoint requested" in msgs[-1]
    ctl.forward(signal.SIGUSR2)
    assert "status line requested" in msgs[-1]
    ctl.forward(signal.SIGWINCH)
    assert msgs[-1] == "SIGWINCH: forwarded to gtopt"
    assert proc.signals == [signal.SIGUSR1, signal.SIGUSR2, signal.SIGWINCH]
    assert not ctl.stop_requested


def test_suspend_releases_terminal_stops_and_resumes_child() -> None:
    order: list[str] = []
    proc_ref: list[_Proc] = []

    def _stop_self() -> None:
        order.append(f"stop_self {proc_ref[0].signals}")
        clock.now += 42.0

    ctl, proc, msgs, clock = _ctl(
        on_suspend=lambda: order.append("pause"),
        on_resume=lambda: order.append(f"resume {proc.signals}"),
        stop_self=_stop_self,
    )
    proc_ref.append(proc)
    ctl.suspend()
    assert order == [
        "pause",
        f"stop_self {[signal.SIGSTOP]}",
        f"resume {[signal.SIGSTOP, signal.SIGCONT]}",
    ]
    assert msgs[-1] == "resumed after 42 s suspended"
    assert ctl.suspended_s == pytest.approx(42.0)
    assert not ctl.stop_requested


def test_suspend_resumes_child_even_if_stop_self_fails() -> None:
    def _boom() -> None:
        raise OSError("no job control")

    ctl, proc, _msgs, _clock = _ctl(stop_self=_boom)
    with pytest.raises(OSError):
        ctl.suspend()
    assert proc.signals == [signal.SIGSTOP, signal.SIGCONT]


def test_info_messages_go_to_their_own_callback() -> None:
    proc = _Proc()
    notes: list[str] = []
    infos: list[str] = []
    ctl = InterruptController(
        proc, notes.append, info=infos.append, stop_self=lambda: None
    )
    ctl.forward(signal.SIGUSR1)
    ctl.suspend()
    ctl.on_interrupt()
    assert infos[0].startswith("SIGUSR1: checkpoint")
    assert infos[1].startswith("resumed after")
    assert len(notes) == 1 and "graceful stop" in notes[0]


def test_notify_errors_are_swallowed() -> None:
    proc = _Proc()

    def _closed(_msg: str) -> None:
        raise OSError("terminal gone (SIGHUP)")

    ctl = InterruptController(proc, _closed)
    ctl.on_interrupt()
    assert proc.signals == [signal.SIGTERM]


def test_default_stop_self_stops_with_sig_dfl(monkeypatch: pytest.MonkeyPatch) -> None:
    """_stop_self: SIG_DFL while the SIGTSTP is sent, handler restored."""
    sentinel = object()
    seen: list[Any] = []
    current: list[Any] = [sentinel]

    def _signal(sig: int, handler: Any) -> Any:
        assert sig == signal.SIGTSTP
        old = current[0]
        current[0] = handler
        return old

    def _kill(pid: int, sig: int) -> None:
        seen.append((pid, sig, current[0]))

    monkeypatch.setattr(_interrupt.signal, "signal", _signal)
    monkeypatch.setattr(_interrupt.os, "kill", _kill)
    _interrupt._stop_self()  # pylint: disable=protected-access
    assert seen == [(os.getpid(), signal.SIGTSTP, signal.SIG_DFL)]
    assert current[0] is sentinel


def test_installed_routes_signals_and_restores() -> None:
    stops: list[int] = []
    ctl, proc, msgs, _clock = _ctl(stop_self=lambda: stops.append(1))
    sigs = (
        signal.SIGINT,
        signal.SIGTERM,
        signal.SIGHUP,
        signal.SIGTSTP,
        signal.SIGUSR1,
        signal.SIGUSR2,
    )
    # Keep the test process safe from stray deliveries after the block.
    saved = {s: signal.signal(s, lambda _s, _f: None) for s in sigs}
    try:
        before = {s: signal.getsignal(s) for s in sigs}
        with ctl.installed():
            for s in sigs:
                os.kill(os.getpid(), s)
                time.sleep(0.02)
        after = {s: signal.getsignal(s) for s in sigs}
    finally:
        for s, h in saved.items():
            signal.signal(s, h)
    assert after == before
    assert proc.signals == [
        signal.SIGTERM,  # SIGINT
        signal.SIGTERM,  # SIGTERM
        signal.SIGTERM,  # SIGHUP
        signal.SIGSTOP,  # SIGTSTP ...
        signal.SIGCONT,  # ... and resume
        signal.SIGUSR1,
        signal.SIGUSR2,
    ]
    assert stops == [1]
    assert ctl.stop_level == STOP_IMMEDIATE
    assert any("SIGHUP (terminal closed)" in m for m in msgs)


def test_installed_leaves_ignored_sighup_alone() -> None:
    """nohup: SIGHUP stays ignored, the run is not stopped."""
    ctl, proc, _msgs, _clock = _ctl()
    old = signal.signal(signal.SIGHUP, signal.SIG_IGN)
    try:
        with ctl.installed():
            assert signal.getsignal(signal.SIGHUP) == signal.SIG_IGN
            os.kill(os.getpid(), signal.SIGHUP)
            time.sleep(0.02)
    finally:
        signal.signal(signal.SIGHUP, old)
    assert not proc.signals


def test_installed_skips_signals_the_platform_lacks(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    ctl, _proc, _msgs, _clock = _ctl()
    before = signal.getsignal(signal.SIGUSR2)
    monkeypatch.delattr(signal, "SIGUSR2")
    with ctl.installed():
        assert signal.getsignal(signal.SIGUSR1) is not None
    monkeypatch.undo()
    assert signal.getsignal(signal.SIGUSR2) is before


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


# -- end-to-end: real child, real SIGINT / SIGTSTP -----------------------
#
# These tests deliver real SIGINTs / SIGTSTPs to the test process (the
# pytest-xdist worker) and start a real child.  To stay xdist-safe:
#
# * ``_safe_harness`` installs recording SIGINT / SIGTSTP handlers for the
#   whole test, so a signal that lands while run_gtopt's handler is not
#   installed is counted, never raised as KeyboardInterrupt (nor stops
#   the worker);
# * each signal is sent only once run_gtopt's handler is installed, has
#   consumed the previous one and the child has seen the previous SIGTERM
#   (two pending signals would coalesce);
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

#: A fake gtopt with gtopt's graceful signal handling: it records every
#: signal it gets in ``argv[1]`` (one name per line, "ready" first) and
#: exits ``argv[3]`` once it has seen ``argv[2]`` SIGTERMs.  An optional
#: ``argv[4]`` is written as ``solver_status.json`` into ``argv[5]``.
_PY_GTOPT = """
import os, signal, sys, time
log, need, rc = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
parent = os.getppid()
terms = 0
def note(text):
    with open(log, "a", encoding="utf-8") as fh:
        fh.write(text + "\\n")
def rec(sig, _frame):
    global terms
    terms += sig == signal.SIGTERM
    note(signal.Signals(sig).name)
for s in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP, signal.SIGCONT,
          signal.SIGUSR1, signal.SIGUSR2):
    signal.signal(s, rec)
note("ready")
while os.getppid() == parent:
    if terms >= need:
        if len(sys.argv) > 5:
            with open(os.path.join(sys.argv[5], "solver_status.json"), "w") as fh:
                fh.write(sys.argv[4])
        sys.exit(rc)
    time.sleep(0.02)
"""


def _fake_gtopt(tmp_path: Path, body: str) -> str:
    script = tmp_path / "fake_gtopt"
    script.write_text("#!/bin/sh\n" + _PARENT_CHECK + body + "\n", encoding="utf-8")
    script.chmod(0o755)
    return str(script)


def _py_gtopt(
    tmp_path: Path, need: int, rc: int, *extra: str
) -> tuple[list[str], Path]:
    """Command of the Python fake gtopt and the file it records into."""
    script = tmp_path / "fake_gtopt.py"
    script.write_text(_PY_GTOPT, encoding="utf-8")
    log = tmp_path / "child_signals.log"
    return [sys.executable, str(script), str(log), str(need), str(rc), *extra], log


def _child_lines(log: Path) -> list[str]:
    try:
        return log.read_text(encoding="utf-8").split()
    except OSError:
        return []


class _Harness:
    """Children and controllers created by ``_run_batch`` in one test."""

    def __init__(self, base_handler: Callable[[int, object], None]) -> None:
        self.base_handler = base_handler
        self.procs: list[SolverProcess] = []
        self.ctls: list[InterruptController] = []
        #: signals that arrived while run_gtopt's handler was not installed
        self.stray: list[int] = []
        self.done = threading.Event()
        #: replaces the controllers' ``stop_self`` (Ctrl-Z) when set
        self.stop_self: Callable[[], None] | None = None
        #: the fake gtopt's signal log (``_py_gtopt``), when used
        self.child_log: Path | None = None
        #: file that a shell ``_fake_gtopt`` writes once its trap is set
        self.child_ready: Path | None = None

    def _wait_for(self, cond: Callable[[], bool]) -> bool:
        deadline = time.monotonic() + _HARNESS_WAIT_S
        while not cond():
            if self.done.is_set() or time.monotonic() > deadline:
                return False
            time.sleep(0.01)
        return True

    def _child_saw(self, k: int) -> bool:
        if self.child_log is None:
            return True
        lines = _child_lines(self.child_log)
        return "ready" in lines and lines.count("SIGTERM") >= k

    def _ready_for(self, k: int) -> bool:
        """run_gtopt's handler is installed and consumed *k* Ctrl-Cs."""
        return (
            bool(self.ctls)
            and self.ctls[0].interrupts == k
            and signal.getsignal(signal.SIGINT) is not self.base_handler
            and self._child_saw(k)
            and (self.child_ready is None or self.child_ready.is_file())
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
    old_tstp = signal.signal(signal.SIGTSTP, _record)

    class _TrackedProcess(SolverProcess):
        def start(self) -> None:
            h.procs.append(self)
            super().start()

    class _TrackedController(InterruptController):
        def __init__(self, *args: Any, **kwargs: Any) -> None:
            if h.stop_self is not None:
                kwargs["stop_self"] = h.stop_self
            super().__init__(*args, **kwargs)
            h.ctls.append(self)

    monkeypatch.setattr(_runner, "SolverProcess", _TrackedProcess)
    monkeypatch.setattr(_runner, "InterruptController", _TrackedController)
    try:
        yield h
    finally:
        h.reap()
        signal.signal(signal.SIGINT, old_int)
        signal.signal(signal.SIGTSTP, old_tstp)


def test_batch_first_ctrl_c_is_one_graceful_sigterm(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, harness: _Harness
) -> None:
    """1st Ctrl-C: gtopt gets exactly one SIGTERM (never a SIGINT from
    the terminal too) and its "stopped, outputs complete" exit 4 is a
    clean stop, not a crash."""
    out = tmp_path / "output"
    out.mkdir()
    err = io.StringIO()
    monkeypatch.setattr(_runner.sys, "stderr", err)
    monkeypatch.setattr(_runner.sys, "stdout", io.StringIO())
    cmd, child_log = _py_gtopt(
        tmp_path, 1, 4, '{"status": "stopped", "iteration": 2}', str(out)
    )
    harness.child_log = child_log
    t = harness.ctrl_c(1)
    rc = _runner._run_batch(cmd, {}, tmp_path, out)  # pylint: disable=protected-access
    harness.done.set()
    t.join()
    assert rc == 4
    assert _child_lines(child_log) == ["ready", "SIGTERM"]
    text = err.getvalue()
    assert "Ctrl-C: graceful stop" in text
    assert "[||] Stopped on request — outputs complete" in text
    assert "stopped on request: outputs complete" in text
    assert not harness.stray


def test_batch_three_ctrl_c_three_sigterms_exit_6(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, harness: _Harness
) -> None:
    """No double delivery: three Ctrl-Cs are exactly three SIGTERMs."""
    err = io.StringIO()
    monkeypatch.setattr(_runner.sys, "stderr", err)
    monkeypatch.setattr(_runner.sys, "stdout", io.StringIO())
    cmd, child_log = _py_gtopt(tmp_path, 3, 6)
    harness.child_log = child_log
    t = harness.ctrl_c(3)
    rc = _runner._run_batch(cmd, {}, tmp_path, tmp_path / "out")  # pylint: disable=protected-access
    harness.done.set()
    t.join()
    assert rc == 6
    assert _child_lines(child_log) == ["ready"] + ["SIGTERM"] * 3
    text = err.getvalue()
    assert "fast stop" in text and "immediate exit" in text
    assert "Interrupted — gtopt exited immediately on request" in text
    assert "sent SIGKILL" not in text


def test_batch_ctrl_z_suspends_and_resumes_child(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, harness: _Harness
) -> None:
    """Ctrl-Z: gtopt is stopped (state T) while run_gtopt is, then gets
    SIGCONT; a later Ctrl-C still stops it gracefully."""
    err = io.StringIO()
    monkeypatch.setattr(_runner.sys, "stderr", err)
    monkeypatch.setattr(_runner.sys, "stdout", io.StringIO())
    cmd, child_log = _py_gtopt(tmp_path, 1, 4)
    harness.child_log = child_log
    states: list[str] = []

    def _stop_self() -> None:
        pid = harness.procs[0].proc.pid  # type: ignore[union-attr]
        harness._wait_for(lambda: _proc_state(pid) == "T")  # pylint: disable=protected-access
        states.append(_proc_state(pid))

    harness.stop_self = _stop_self

    def _drive() -> None:
        if not harness._wait_for(  # pylint: disable=protected-access
            lambda: (
                bool(harness.ctls)
                and signal.getsignal(signal.SIGTSTP) is not harness.base_handler
                and harness._child_saw(0)
            )  # pylint: disable=protected-access
        ):
            return
        os.kill(os.getpid(), signal.SIGTSTP)
        if harness._wait_for(  # pylint: disable=protected-access
            lambda: "SIGCONT" in _child_lines(child_log)
        ):
            os.kill(os.getpid(), signal.SIGINT)

    t = threading.Thread(target=_drive, daemon=True)
    t.start()
    rc = _runner._run_batch(cmd, {}, tmp_path, tmp_path / "out")  # pylint: disable=protected-access
    harness.done.set()
    t.join()
    assert states == ["T"]
    assert rc == 4
    assert _child_lines(child_log) == ["ready", "SIGCONT", "SIGTERM"]
    assert "resumed after" in err.getvalue()
    assert not harness.stray


def _proc_state(pid: int) -> str:
    try:
        stat = Path(f"/proc/{pid}/stat").read_text(encoding="utf-8")
    except OSError:
        return "?"
    return stat.rsplit(")", 1)[-1].split()[0]


def test_batch_ctrl_c_escalates_to_kill(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, harness: _Harness
) -> None:
    """A gtopt that ignores SIGTERM ends with SIGKILL on the 4th Ctrl-C."""
    err = io.StringIO()
    monkeypatch.setattr(_runner.sys, "stderr", err)
    monkeypatch.setattr(_runner.sys, "stdout", io.StringIO())
    ready = tmp_path / "ready"
    gtopt = _fake_gtopt(
        tmp_path,
        f"trap '' TERM; echo ready > '{ready}'\n"
        "while parent_alive; do sleep 0.05; done",
    )
    # No Ctrl-C before the trap is set: SIGTERM would end the shell.
    harness.child_ready = ready
    t = harness.ctrl_c(4)
    rc = _runner._run_batch([gtopt], {}, tmp_path, tmp_path / "out")  # pylint: disable=protected-access
    harness.done.set()
    t.join()
    assert rc == 128 + signal.SIGKILL
    text = err.getvalue()
    assert "graceful stop" in text and "sent SIGKILL" in text
    assert "Interrupted — gtopt was killed" in text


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
