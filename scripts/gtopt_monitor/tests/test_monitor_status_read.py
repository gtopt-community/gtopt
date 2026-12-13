# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_monitor reads solver_status.json through the hardened shared reader."""

from __future__ import annotations

import json
import os
from pathlib import Path

import pytest

from gtopt_monitor.gtopt_monitor import load_status
from gtopt_shared import status as st


def test_load_status_regular(tmp_path: Path) -> None:
    p = tmp_path / "solver_status.json"
    p.write_text(json.dumps({"status": "running", "iteration": 1}), encoding="utf-8")
    assert load_status(p) == {"status": "running", "iteration": 1}


def test_load_status_oversized(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    p = tmp_path / "solver_status.json"
    p.write_text(json.dumps({"status": "running", "pad": "y" * 500}), encoding="utf-8")
    monkeypatch.setattr(st, "MAX_STATUS_BYTES", 100)
    assert load_status(p) is None


@pytest.mark.skipif(not hasattr(os, "mkfifo"), reason="POSIX FIFOs")
def test_load_status_fifo_does_not_block(tmp_path: Path) -> None:
    p = tmp_path / "solver_status.json"
    os.mkfifo(p)
    assert load_status(p) is None


@pytest.mark.parametrize("raw", ["", "{", "[]", "null", '"text"'])
def test_load_status_malformed(tmp_path: Path, raw: str) -> None:
    p = tmp_path / "solver_status.json"
    p.write_text(raw, encoding="utf-8")
    assert load_status(p) is None
