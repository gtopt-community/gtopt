# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_monitor shows the generic ``"progress"`` block of solver_status.json."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from gtopt_monitor.gtopt_monitor import print_status, run_gui, run_text

from .test_gtopt_monitor import _make_mock_plt, _patch_matplotlib

PROGRESS = {
    "kind": "dae",
    "unit": "s",
    "t": 2.5,
    "t_end": 10.0,
    "steps": 1500,
    "iterations": 4200,
    "eta_s": 126.0,
}

SDDP = {
    "status": "running",
    "elapsed_s": 12.5,
    "iteration": 5,
    "lower_bound": 100.0,
    "upper_bound": 110.0,
    "gap": 0.0123,
}


def test_sddp_line_unchanged_without_progress(capsys: pytest.CaptureFixture) -> None:
    """A document without the block prints exactly the former one line."""
    print_status(SDDP)
    assert capsys.readouterr().out == (
        "  [   12.5s]  iter=   5  LB=      100.0000  UB=      110.0000  "
        "gap=0.012300  [running]\n"
    )


def test_progress_only_document(capsys: pytest.CaptureFixture) -> None:
    print_status({"status": "running", "elapsed_s": 3.0, "progress": PROGRESS})
    out = capsys.readouterr().out
    assert out == (
        "  [    3.0s]  dae  t=2.5/10 s  25.0%  steps=1500  iters=4200  "
        "ETA 2m06s  [running]\n"
    )
    assert "LB=" not in out


def test_sddp_plus_progress_adds_one_line(capsys: pytest.CaptureFixture) -> None:
    print_status({**SDDP, "progress": {"kind": "sddp", "done": 5, "total": 50}})
    lines = capsys.readouterr().out.splitlines()
    assert len(lines) == 2
    assert "iter=   5" in lines[0]
    assert lines[1].strip() == "sddp  5/50  10.0%"


def test_malformed_progress_is_ignored(capsys: pytest.CaptureFixture) -> None:
    print_status({**SDDP, "progress": {"t": 1.0}})
    assert len(capsys.readouterr().out.splitlines()) == 1


def test_run_text_stops_on_done(capsys: pytest.CaptureFixture, tmp_path: Path) -> None:
    fpath = tmp_path / "solver_status.json"
    fpath.write_text(
        json.dumps(
            {
                "status": "done",
                "elapsed_s": 9.0,
                "progress": {**PROGRESS, "t": 10.0},
            }
        ),
        encoding="utf-8",
    )
    run_text(fpath, poll_interval=0.0)
    out = capsys.readouterr().out
    assert "dae  t=10/10 s  100.0%" in out
    assert "Solver finished (done)." in out


def test_gui_titles_the_progress(tmp_path: Path) -> None:
    fpath = tmp_path / "solver_status.json"
    fpath.write_text(
        json.dumps({"status": "running", "elapsed_s": 1.0, "progress": PROGRESS}),
        encoding="utf-8",
    )
    mock_plt, mock_ticker, fig1, _fig2 = _make_mock_plt()
    mock_plt.fignum_exists.side_effect = [True, True, False]
    with _patch_matplotlib(mock_plt, mock_ticker):
        run_gui(fpath, poll_interval=0.0)
    titles = [c.args[0] for c in fig1.suptitle.call_args_list]
    assert any("dae  t=2.5/10 s  25.0%" in t for t in titles)


def test_gui_without_progress_keeps_title(tmp_path: Path) -> None:
    fpath = tmp_path / "solver_status.json"
    fpath.write_text(json.dumps(SDDP), encoding="utf-8")
    mock_plt, mock_ticker, fig1, _fig2 = _make_mock_plt()
    mock_plt.fignum_exists.side_effect = [True, True, False]
    with _patch_matplotlib(mock_plt, mock_ticker):
        run_gui(fpath, poll_interval=0.0)
    titles = [c.args[0] for c in fig1.suptitle.call_args_list]
    assert titles == ["SDDP Monitor — Real-time Workpool"]
