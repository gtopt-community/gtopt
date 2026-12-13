# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Graceful signal handling: stop exit codes 4/5/6 and the dashboard's
Ctrl-Z pause / resume (the forwarding itself: ``test_interrupt``)."""

from __future__ import annotations

import io
import logging
import os
import sys
import threading
import time
from collections.abc import Callable
from pathlib import Path
from typing import Any

import pytest

from run_gtopt import _checks, _tui
from run_gtopt._outcome import FAILED, KILLED, STOPPED, classify
from run_gtopt._process import (
    EXIT_OUTPUT_FAILURE,
    EXIT_STOPPED,
    EXIT_STOPPED_IMMEDIATE,
    EXIT_STOPPED_INCOMPLETE,
    GTOPT_EXIT_CODES,
    RunResult,
    describe_exit,
    stop_message,
)
from run_gtopt._tui import SolverDisplay
from run_gtopt.tui.term import is_foreground

_SDDP = {"status": "stopped", "iteration": 7, "max_iterations": 50, "gap": 0.02}

# -- exit codes 4 / 5 / 6 ---------------------------------------------------


@pytest.mark.parametrize(
    ("rc", "text"),
    [
        (EXIT_STOPPED, "stopped on request: outputs complete"),
        (EXIT_STOPPED_INCOMPLETE, "stopped on request: outputs incomplete"),
        (EXIT_STOPPED_IMMEDIATE, "immediate exit on request: outputs incomplete"),
    ],
)
def test_stop_exit_codes_have_messages(rc: int, text: str) -> None:
    assert stop_message(rc) == text
    assert describe_exit(rc) == f"exit code {rc} ({text})"


@pytest.mark.parametrize("rc", [None, 0, 1, 2, 3, 7, -15, 143])
def test_other_exit_codes_are_not_stops(rc: int | None) -> None:
    assert stop_message(rc) is None


def test_exit_7_is_an_output_failure() -> None:
    """: exit 7 = the solve ran, result files are missing."""
    assert EXIT_OUTPUT_FAILURE == 7
    assert describe_exit(7) == (
        "exit code 7 (output failure: some result files were not written)"
    )
    out = classify(EXIT_OUTPUT_FAILURE, {}, {"status": 0})
    assert out.kind == FAILED
    assert out.title == "Failed — result files not written"
    assert out.lines[0] == f"gtopt {describe_exit(7)}"
    assert "solution status: optimal" in out.lines
    assert any("NOT written" in line for line in out.lines)
    assert not out.ok


def test_every_documented_exit_code_has_a_meaning() -> None:
    """The table follows gtopt::ExitCode 0..7 (8 is reserved)."""
    assert set(range(8)) <= set(GTOPT_EXIT_CODES)


def test_exit_4_is_a_clean_stop_not_a_crash() -> None:
    out = classify(EXIT_STOPPED, _SDDP, {"status": 0})
    assert out.kind == STOPPED
    assert out.title == "Stopped on request — outputs complete"
    assert out.lines[0] == "gtopt exit code 4 (stopped on request: outputs complete)"
    assert "last progress: iteration 7/50, gap 2%" in out.lines
    assert "solution status: optimal" in out.lines
    assert not out.ok


def test_exit_4_without_progress_or_solution() -> None:
    out = classify(EXIT_STOPPED)
    assert out.kind == STOPPED
    assert out.lines == ["gtopt exit code 4 (stopped on request: outputs complete)"]


def test_exit_5_outputs_incomplete() -> None:
    out = classify(EXIT_STOPPED_INCOMPLETE, _SDDP)
    assert out.kind == STOPPED
    assert out.title == "Stopped on request — outputs incomplete"
    assert out.lines[-1] == (
        "cuts and status were saved; optional outputs were skipped"
    )


def test_exit_6_immediate_exit() -> None:
    out = classify(EXIT_STOPPED_IMMEDIATE, {})
    assert out.kind == KILLED
    assert out.title == "Interrupted — gtopt exited immediately on request"
    assert out.lines[-1] == "results of this run are incomplete"


def test_sigkill_after_stop_wins_over_exit_code() -> None:
    out = RunResult(returncode=-9, forced="killed", stop_requested=True).outcome()
    assert out.kind == KILLED
    assert out.title == "Interrupted — gtopt was killed"


def test_check_output_logs_a_stop_as_info(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    results = tmp_path / "results"
    results.mkdir()
    planning = tmp_path / "planning.json"
    planning.write_text("{}", encoding="utf-8")
    with caplog.at_level(logging.INFO, logger=_checks.log.name):
        _checks.post_check_output(
            results, planning, gtopt_rc=EXIT_STOPPED, stdout=io.StringIO()
        )
    rec = [r for r in caplog.records if "checking the output it wrote" in r.message]
    assert rec and rec[0].levelno == logging.INFO
    assert "stopped on request: outputs complete (exit 4)" in rec[0].message


# -- is_foreground ----------------------------------------------------------


class _Fd:
    def __init__(self, fd: int | None) -> None:
        self._fd = fd

    def fileno(self) -> int:
        if self._fd is None:
            raise ValueError("no fd")
        return self._fd


def test_is_foreground_without_a_terminal_is_true(tmp_path: Path) -> None:
    with open(tmp_path / "f", "w", encoding="utf-8") as fh:
        assert is_foreground(fh) is True  # not a tty: OSError
    assert is_foreground(_Fd(None)) is True
    assert is_foreground(object()) is True


def test_is_foreground_compares_process_groups(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(os, "tcgetpgrp", lambda _fd: os.getpgrp())
    assert is_foreground(_Fd(0)) is True
    monkeypatch.setattr(os, "tcgetpgrp", lambda _fd: os.getpgrp() + 1)
    assert is_foreground(_Fd(0)) is False


def test_is_foreground_defaults_to_stdin(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(sys, "stdin", _Fd(None))
    assert is_foreground() is True


# -- dashboard pause / resume (Ctrl-Z) --------------------------------------


class _FakeLive:
    """Stands in for ``rich.live.Live``: counts starts / stops."""

    starts = 0
    stops = 0

    def __init__(self, *_args: Any, **_kwargs: Any) -> None:
        pass

    def __enter__(self) -> _FakeLive:
        type(self).starts += 1
        return self

    def __exit__(self, *_exc: object) -> None:
        type(self).stops += 1

    def update(self, _renderable: Any) -> None:
        pass


def _wait(cond: Callable[[], bool], timeout: float = 30.0) -> bool:
    deadline = time.monotonic() + timeout
    while not cond():
        if time.monotonic() > deadline:
            return False
        time.sleep(0.005)
    return True


@pytest.fixture(name="live_display")
def _live_display(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> tuple[SolverDisplay, list[Any], list[bool]]:
    import rich.live  # pylint: disable=import-outside-toplevel

    _FakeLive.starts = _FakeLive.stops = 0
    monkeypatch.setattr(rich.live, "Live", _FakeLive)
    cbreak: list[Any] = []
    monkeypatch.setattr(_tui, "_enter_cbreak", lambda: cbreak.append("enter") or "OLD")
    monkeypatch.setattr(_tui, "_exit_cbreak", lambda old: cbreak.append(("exit", old)))
    monkeypatch.setattr(_tui, "_poll_key", lambda _active: None)
    foreground = [True]
    monkeypatch.setattr(_tui, "is_foreground", lambda: foreground[0])
    monkeypatch.setattr(_tui, "_KEY_INTERVAL", 0.005)
    case = tmp_path / "case"
    case.mkdir()
    disp = SolverDisplay(case_name="c", case_dir=case, poll_interval=60.0)
    disp._console = _tui.make_console(width=120, height=50, file=io.StringIO())  # pylint: disable=protected-access
    return disp, cbreak, foreground


def test_pause_releases_terminal_and_resume_redraws(
    live_display: tuple[SolverDisplay, list[Any], list[bool]],
) -> None:
    disp, cbreak, _fg = live_display
    disp.start()
    try:
        assert _wait(lambda: _FakeLive.starts == 1)
        disp.pause()
        # Live stopped (cursor restored) and cbreak left before we return.
        assert _FakeLive.stops == 1
        assert cbreak == ["enter", ("exit", "OLD")]
        disp.resume()
        assert _wait(lambda: _FakeLive.starts == 2)
        assert cbreak[-1] == "enter"
    finally:
        disp.stop()
    assert _FakeLive.stops == 2
    assert cbreak[-1] == ("exit", "OLD")
    assert disp._log_lines[-1] == ">>> resumed"  # pylint: disable=protected-access


def test_resume_waits_for_the_foreground(
    live_display: tuple[SolverDisplay, list[Any], list[bool]],
) -> None:
    """After ``bg`` the dashboard stays off the terminal until ``fg``."""
    disp, _cbreak, foreground = live_display
    disp.start()
    try:
        assert _wait(lambda: _FakeLive.starts == 1)
        disp.pause()
        foreground[0] = False
        disp.resume()
        time.sleep(0.1)
        assert _FakeLive.starts == 1
        foreground[0] = True
        assert _wait(lambda: _FakeLive.starts == 2)
    finally:
        disp.stop()


def test_stop_while_paused_ends_the_thread(
    live_display: tuple[SolverDisplay, list[Any], list[bool]],
) -> None:
    disp, _cbreak, _fg = live_display
    disp.start()
    assert _wait(lambda: _FakeLive.starts == 1)
    disp.pause()
    disp.stop()
    assert disp._thread is not None and not disp._thread.is_alive()  # pylint: disable=protected-access
    assert _FakeLive.starts == 1


def test_pause_without_render_thread_returns_at_once(tmp_path: Path) -> None:
    disp = SolverDisplay(case_name="c", case_dir=tmp_path)
    start = time.monotonic()
    disp.pause(timeout=5.0)
    disp.plain_fallback = True
    disp._thread = threading.current_thread()  # pylint: disable=protected-access
    disp.pause(timeout=5.0)
    assert time.monotonic() - start < 1.0
    disp.resume()
    assert disp._log_lines[-1] == ">>> resumed"  # pylint: disable=protected-access
