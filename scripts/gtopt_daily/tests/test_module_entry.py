# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``python -m gtopt_daily``: the ``__main__`` shim runs the CLI in-process."""

from __future__ import annotations

import runpy
import sys

import pytest


def test_module_entry_point_help(
    monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    monkeypatch.setattr(sys, "argv", ["gtopt_daily", "--help"])
    with pytest.raises(SystemExit) as exc:
        runpy.run_module("gtopt_daily", run_name="__main__")
    assert exc.value.code == 0
    out = capsys.readouterr().out
    assert out.startswith("usage:") and "compare" in out


def test_module_entry_point_bad_option(
    monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    monkeypatch.setattr(sys, "argv", ["gtopt_daily", "--no-such-option-xyz"])
    with pytest.raises(SystemExit) as exc:
        runpy.run_module("gtopt_daily", run_name="__main__")
    assert exc.value.code == 2
    assert "error:" in capsys.readouterr().err
