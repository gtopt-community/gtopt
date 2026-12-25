# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``tool_version``: the git describe of the scripts checkout."""

from __future__ import annotations

import subprocess
from typing import Any

import pytest

from gtopt_shared import case_credential as CC


def test_tool_version_takes_no_git_lock(monkeypatch: pytest.MonkeyPatch) -> None:
    """A describe killed by its timeout must not leave an index.lock."""
    seen: list[list[str]] = []

    def run(cmd: list[str], **_kw: Any) -> subprocess.CompletedProcess[str]:
        seen.append(cmd)
        return subprocess.CompletedProcess(cmd, 0, stdout="v1-3-gabc\n", stderr="")

    monkeypatch.setattr(CC.subprocess, "run", run)
    assert CC.tool_version("9.9") == "9.9+v1-3-gabc"
    assert seen[0][1:3] == ["--no-optional-locks", "describe"]


def test_tool_version_without_describe(monkeypatch: pytest.MonkeyPatch) -> None:
    """A timeout only drops the suffix."""

    def run(cmd: list[str], **_kw: Any) -> None:
        raise subprocess.TimeoutExpired(cmd, 5)

    monkeypatch.setattr(CC.subprocess, "run", run)
    assert CC.tool_version("9.9") == "9.9"
