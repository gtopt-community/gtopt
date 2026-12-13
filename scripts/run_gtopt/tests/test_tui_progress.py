# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The run_gtopt dashboard shows the generic ``"progress"`` block."""

from __future__ import annotations

import dataclasses
import io
import re
from typing import Any

from run_gtopt.tui.frame import render_frame
from run_gtopt.tui.model import layout_for
from run_gtopt.tui.panels import build_generic_progress

from ._tui_states import SCENARIOS, monolithic_running, progress_running, sddp_running

_SGR_RE = re.compile(r"\x1b\[([0-9;]*)m")

PROGRESS = {
    "kind": "dae",
    "label": "fault bus 7",
    "unit": "s",
    "t": 2.5,
    "t_end": 10.0,
    "steps": 1500,
    "rejected": 12,
    "eta_s": 126.0,
}


def _text(renderable: Any, width: int = 120) -> str:
    from rich.console import Console  # pylint: disable=import-outside-toplevel

    console = Console(width=width, file=io.StringIO(), record=True, color_system=None)
    console.print(renderable)
    return _SGR_RE.sub("", console.export_text())


def test_no_panel_without_block() -> None:
    assert build_generic_progress({"status": "running", "iteration": 3}) is None
    assert build_generic_progress({"progress": {"t": 1.0}}) is None
    assert build_generic_progress({}) is None


def test_panel_running() -> None:
    panel = build_generic_progress({"status": "running", "progress": PROGRESS})
    assert panel is not None
    text = _text(panel)
    assert "Progress" in text
    assert "dae fault bus 7" in text
    assert "t=2.5/10 s" in text
    assert "25.0%" in text
    assert "steps 1500" in text and "rejected 12" in text
    assert "ETA 2m06s" in text


def test_panel_discrete_without_counters() -> None:
    panel = build_generic_progress(
        {"status": "running", "progress": {"kind": "sweep", "done": 3, "total": 4}}
    )
    text = _text(panel)
    assert "sweep" in text and "3/4" in text and "75.0%" in text
    assert "ETA" not in text


def test_panel_done_is_full_and_has_no_eta() -> None:
    panel = build_generic_progress(
        {"status": "done", "progress": {**PROGRESS, "t": 7.0}}
    )
    text = _text(panel)
    assert "100.0%" in text
    assert "[done]" in text
    assert "ETA" not in text


def test_panel_stopped_keeps_the_fraction() -> None:
    panel = build_generic_progress({"status": "stopped", "progress": PROGRESS})
    text = _text(panel)
    assert "25.0%" in text and "[stopped]" in text


def test_panel_without_position() -> None:
    text = _text(build_generic_progress({"progress": {"kind": "warmup"}}))
    assert "warmup" in text and "%" not in text


def test_progress_only_frame() -> None:
    text = _text(render_frame(progress_running(), layout_for(120, 60)))
    assert "Progress" in text and "t=2.5/10 s" in text
    # No SDDP / monolithic panels for a progress-only document.
    assert "Iteration" not in text and "Solver Statistics" not in text
    # compact layout keeps the progress panel, drops the resources
    compact = _text(render_frame(progress_running(), layout_for(80, 30)), 80)
    assert "t=2.5/10 s" in compact and "CPU" not in compact


def test_sddp_and_monolithic_frames_add_the_panel() -> None:
    for build in (sddp_running, monolithic_running):
        state = build()
        before = _text(render_frame(state, layout_for(120, 60)))
        assert "Progress" not in before
        status = {**dict(state.status), "progress": PROGRESS}
        with_block = dataclasses.replace(state, status=status)
        after = _text(render_frame(with_block, layout_for(120, 60)))
        assert "t=2.5/10 s" in after
        # everything that was there stays
        for line in ("Iteration", "scenes"):
            assert (line in before) == (line in after)


def test_existing_scenarios_have_no_progress_panel() -> None:
    for name, build in SCENARIOS.items():
        if name == "progress_running":
            continue
        assert "Progress" not in _text(render_frame(build(), layout_for(120, 60)))
