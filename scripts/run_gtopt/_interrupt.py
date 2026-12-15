# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Signal forwarding for a running gtopt: graceful stop, escalation, Ctrl-Z.

gtopt handles its own signals (``signal_handling: graceful``): each
SIGTERM raises its stop level by one --

1. graceful "save and stop": SDDP finishes / abandons the pass, saves
   cuts and writes its outputs; a MIP returns its incumbent (exit 4, or
   5 when outputs are incomplete);
2. fast stop: optional outputs (simulation pass, solution files) are
   skipped, cuts and status are still saved (exit 5);
3. immediate exit (exit 6).

SIGUSR1 asks for a checkpoint (cuts + status, the run goes on), SIGUSR2
for one status line in the log.

**Process groups -- why gtopt gets its own session.**  The alternative,
gtopt in run_gtopt's foreground process group, means a Ctrl-C from the
terminal reaches *both* processes, so run_gtopt must not forward it
(forwarding would count as gtopt's *second* SIGINT, an immediate exit);
but a SIGINT / SIGTERM sent to run_gtopt alone (``kill``, a CI cancel,
an IDE stop button) must be forwarded.  Telling those apart from inside
a signal handler is not reliable (``tcgetpgrp`` says who owns the
terminal, not who sent the signal).  So :class:`SolverProcess` starts
gtopt in its own session (``start_new_session``): no terminal signal
(SIGINT, SIGTSTP, SIGHUP on hang-up) ever reaches gtopt directly, and
run_gtopt is the *only* sender.  Every stop request run_gtopt receives
-- Ctrl-C, SIGTERM, SIGHUP, ``q`` in the dashboard -- is forwarded as
exactly one SIGTERM, so gtopt's count matches the user's count.  SIGTERM
(not SIGINT) is used throughout because gtopt gives repeated SIGTERMs
three levels (graceful / fast / immediate) while a second SIGINT means
"immediate" at once.  Nothing is ever timed out before the third level:
a graceful stop may legitimately take minutes (saving cuts, writing a
large output).  Only after the third ("immediate exit") request is a
SIGKILL armed, :data:`KILL_GRACE_S` seconds later, or at once on a
fourth request.  (A sender that signals gtopt *and* run_gtopt at the
same time -- systemd ``KillMode=control-group`` -- makes gtopt count two
requests: use ``KillMode=mixed`` for run_gtopt services.)

**Ctrl-Z.**  The terminal's SIGTSTP reaches run_gtopt only.  run_gtopt
then (1) lets the dashboard release the terminal (stop the Live display,
leave cbreak mode, restore the cursor), (2) stops gtopt's process group
with SIGSTOP -- not SIGTSTP: gtopt's group lives in another session, so
the kernel treats it as an *orphaned* process group and silently discards
SIGTSTP for it -- and (3) stops itself with the default SIGTSTP action,
so the shell sees a stopped job.  On ``fg`` / ``bg`` (SIGCONT) run_gtopt
continues right there, sends SIGCONT to gtopt's group (gtopt logs
"resumed after N s suspended") and lets the dashboard take the terminal
back (once run_gtopt is in the foreground again).

A killed run_gtopt (SIGKILL) cannot forward anything; gtopt then gets
SIGTERM from ``PR_SET_PDEATHSIG`` (Linux), i.e. a graceful stop.
"""

from __future__ import annotations

import contextlib
import os
import signal
import threading
import time
from collections.abc import Callable, Iterator
from typing import Any

#: Seconds gtopt gets to exit after the 3rd SIGTERM ("immediate exit")
#: before it is SIGKILLed.  Never applied to the 1st / 2nd request.
KILL_GRACE_S = 10.0

#: gtopt's stop levels, one per SIGTERM.
STOP_GRACEFUL = 1
STOP_FAST = 2
STOP_IMMEDIATE = 3

_LEVEL_TEXT = {
    STOP_GRACEFUL: (
        "graceful stop — gtopt finishes the current step, saves cuts and "
        "writes its outputs (this may take a while)"
    ),
    STOP_FAST: (
        "fast stop — gtopt skips optional outputs (simulation pass, "
        "solution files); cuts and status are still saved"
    ),
    STOP_IMMEDIATE: "immediate exit requested — outputs will be incomplete",
}
_NEXT_TEXT = {
    STOP_GRACEFUL: "for a fast stop",
    STOP_FAST: "to exit immediately",
    STOP_IMMEDIATE: "to kill gtopt (SIGKILL)",
}

#: Signals forwarded to gtopt unchanged (checkpoint / status line).
_FORWARDED = {
    "SIGUSR1": "checkpoint requested (cuts + status at the next safe point)",
    "SIGUSR2": "status line requested (see the gtopt log)",
}


def _stop_self() -> None:
    """Stop this process with the default SIGTSTP action (job control).

    Returns when the process is continued (SIGCONT).  If our own process
    group is orphaned the kernel discards the SIGTSTP and this returns at
    once -- the caller then simply resumes gtopt again.
    """
    old = signal.signal(signal.SIGTSTP, signal.SIG_DFL)
    try:
        os.kill(os.getpid(), signal.SIGTSTP)
    finally:
        signal.signal(signal.SIGTSTP, old)


class InterruptController:
    """Forward stop / suspend requests to gtopt (see module docstring).

    *proc* needs ``send_signal(sig)`` and ``poll()`` (a
    :class:`~run_gtopt._process.SolverProcess`).  *on_suspend* /
    *on_resume* let a display release and retake the terminal around a
    Ctrl-Z; *stop_self* stops run_gtopt itself (tests replace it).
    *info* receives the purely informative messages (resumed, forwarded
    SIGUSR1 / SIGUSR2; default: *notify*), *notify* the stop progress.
    """

    def __init__(
        self,
        proc: Any,
        notify: Callable[[str], None],
        *,
        info: Callable[[str], None] | None = None,
        on_suspend: Callable[[], None] | None = None,
        on_resume: Callable[[], None] | None = None,
        stop_self: Callable[[], None] = _stop_self,
        grace_s: float = KILL_GRACE_S,
        clock: Callable[[], float] = time.monotonic,
    ) -> None:
        self._proc = proc
        self._notify_cb = notify
        self._info_cb = info or notify
        self._on_suspend = on_suspend
        self._on_resume = on_resume
        self._stop_self = stop_self
        self._grace_s = grace_s
        self._clock = clock
        #: Ctrl-Cs received (SIGINT).
        self.interrupts = 0
        #: SIGTERMs sent to gtopt (its stop level, 0..3).
        self.stop_level = 0
        #: ``"killed"`` once run_gtopt had to SIGKILL gtopt.
        self.forced: str | None = None
        #: Total seconds spent suspended (Ctrl-Z).
        self.suspended_s = 0.0
        self._kill_deadline: float | None = None

    @property
    def stop_requested(self) -> bool:
        """True once gtopt was asked to stop."""
        return self.stop_level > 0

    def _notify(self, msg: str, *, info: bool = False) -> None:
        # Never let a closed terminal (SIGHUP) turn into an exception
        # inside a signal handler.
        with contextlib.suppress(OSError, ValueError):
            (self._info_cb if info else self._notify_cb)(msg)

    # -- stop escalation ---------------------------------------------------

    def request_stop(self, reason: str, again: str = "Repeat") -> None:
        """Raise gtopt's stop level by one (one SIGTERM), or SIGKILL.

        *again* names how the user escalates further ("Ctrl-C again").
        """
        if self.forced is not None or self._proc.poll() is not None:
            return
        if self.stop_level >= STOP_IMMEDIATE:
            self.kill(reason)
            return
        self.stop_level += 1
        self._proc.send_signal(signal.SIGTERM)
        level = self.stop_level
        text = f"{reason}: {_LEVEL_TEXT[level]}.  {again} {_NEXT_TEXT[level]}."
        if level == STOP_IMMEDIATE:
            self._kill_deadline = self._clock() + self._grace_s
            text += f"  (SIGKILL in {self._grace_s:.0f} s if gtopt is still running)"
        self._notify(text)

    def on_interrupt(self) -> None:
        """Handle one Ctrl-C (SIGINT)."""
        self.interrupts += 1
        self.request_stop("Ctrl-C", "Ctrl-C again")

    def terminate(self, reason: str) -> None:
        """One stop request from a non-keyboard source (SIGTERM, ``q``)."""
        self.request_stop(reason)

    def kill(self, reason: str) -> None:
        """Send SIGKILL (last resort)."""
        if self._proc.poll() is not None:
            return
        self._proc.send_signal(signal.SIGKILL)
        self.forced = "killed"
        self._kill_deadline = None
        self._notify(f"{reason}: sent SIGKILL to gtopt")

    def tick(self) -> None:
        """SIGKILL gtopt when it outlived an immediate-exit request."""
        if (
            self._kill_deadline is not None
            and self._clock() >= self._kill_deadline
            and self._proc.poll() is None
        ):
            self.kill(
                f"gtopt still running {self._grace_s:.0f} s after the "
                "immediate-exit request"
            )

    # -- other signals -----------------------------------------------------

    def forward(self, sig: int) -> None:
        """Pass SIGUSR1 / SIGUSR2 on to gtopt."""
        name = signal.Signals(sig).name
        self._proc.send_signal(sig)
        self._notify(f"{name}: {_FORWARDED.get(name, 'forwarded to gtopt')}", info=True)

    def suspend(self) -> None:
        """Ctrl-Z: release the terminal, stop gtopt and run_gtopt; resume
        both on SIGCONT (see module docstring)."""
        if self._proc.poll() is not None:
            return
        if self._on_suspend is not None:
            self._on_suspend()
        self._proc.send_signal(signal.SIGSTOP)
        start = self._clock()
        try:
            self._stop_self()
        finally:
            self._proc.send_signal(signal.SIGCONT)
            paused = self._clock() - start
            self.suspended_s += paused
            if self._on_resume is not None:
                self._on_resume()
            self._notify(f"resumed after {paused:.0f} s suspended", info=True)

    @contextlib.contextmanager
    def installed(self) -> Iterator[InterruptController]:
        """Route SIGINT / SIGTERM / SIGHUP / SIGTSTP / SIGUSR1 / SIGUSR2
        to this controller while active.

        SIGHUP is left alone when it is ignored (``nohup``).  Signal
        handlers can only be installed from the main thread; from any
        other thread this is a no-op (the previous handlers stay).
        """
        if threading.current_thread() is not threading.main_thread():
            yield self
            return
        handlers: dict[str, Callable[[int, Any], None]] = {
            "SIGINT": lambda _s, _f: self.on_interrupt(),
            "SIGTERM": lambda _s, _f: self.request_stop(
                "run_gtopt got SIGTERM", "Send SIGTERM again"
            ),
            "SIGHUP": lambda _s, _f: self.request_stop(
                "run_gtopt got SIGHUP (terminal closed)", "Send SIGTERM"
            ),
            "SIGTSTP": lambda _s, _f: self.suspend(),
            "SIGUSR1": lambda s, _f: self.forward(s),
            "SIGUSR2": lambda s, _f: self.forward(s),
        }
        old: dict[int, Any] = {}
        for name, handler in handlers.items():
            sig = getattr(signal, name, None)
            if sig is None:  # not on this platform
                continue
            if name == "SIGHUP" and signal.getsignal(sig) == signal.SIG_IGN:
                continue
            old[sig] = signal.signal(sig, handler)
        try:
            yield self
        finally:
            for sig, handler in old.items():
                signal.signal(sig, handler)
