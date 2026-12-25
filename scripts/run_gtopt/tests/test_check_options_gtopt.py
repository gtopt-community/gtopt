# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""run_gtopt --check-options: the solver, the arguments after ``--`` and
the output-check argument detection (1.5.0 review, [regresión])."""

from __future__ import annotations

import json
import stat
from pathlib import Path

import pytest

from run_gtopt import main as rg
from run_gtopt.main import (
    FULL_WRITE_OUT_ARGS,
    LEVEL_OUTPUT_ARGS,
    output_check_extra_args,
)

_CASCADE = {"options": {"method": "cascade", "cascade_options": {}}}


def _check(
    argv: list[str], capsys: pytest.CaptureFixture[str]
) -> tuple[int, dict, str]:
    with pytest.raises(SystemExit) as exc:
        rg.main(argv)
    out = capsys.readouterr()
    code = int(exc.value.code or 0)
    return code, (json.loads(out.out)["options"] if code == 0 else {}), out.err


def test_effective_solver_and_gtopt_args(
    monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    """GTOPT_SOLVER was not reflected (``solver: null``)."""
    monkeypatch.setattr(rg, "find_gtopt_binary", lambda: None)
    monkeypatch.setenv("GTOPT_SOLVER", "highs")
    code, opts, _ = _check(["c.json", "--check-options"], capsys)
    assert code == 0 and opts["effective_solver"] == "highs"
    assert opts["gtopt_args"] == []
    code, opts, _ = _check(["c.json", "--solver", "clp", "--check-options"], capsys)
    assert opts["effective_solver"] == "clp"
    code, opts, _ = _check(
        ["c.json", "--check-options", "--", "--solver", "cplex", "-t", "2"], capsys
    )
    assert opts["effective_solver"] == "cplex"
    assert opts["gtopt_args"] == ["--solver", "cplex", "-t", "2"]
    monkeypatch.delenv("GTOPT_SOLVER")
    code, opts, _ = _check(["c.json", "--check-options"], capsys)
    assert opts["effective_solver"] == "auto"


def _fake_gtopt(tmp_path: Path, script: str) -> str:
    path = tmp_path / "gtopt"
    path.write_text("#!/bin/sh\n" + script, encoding="utf-8")
    path.chmod(path.stat().st_mode | stat.S_IXUSR)
    return str(path)


def test_args_after_separator_validated_by_gtopt(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    """The arguments after ``--`` were never validated: rc 0 for any."""
    fake = _fake_gtopt(
        tmp_path,
        'for a in "$@"; do\n'
        '  if [ "$a" = "--bogus" ]; then\n'
        "    echo \"ERROR: unrecognised option '--bogus'\" >&2; exit 2\n"
        "  fi\n"
        "done\necho '{}'\n",
    )
    monkeypatch.setattr(rg, "find_gtopt_binary", lambda: fake)
    code, _, err = _check(["c.json", "--check-options", "--", "--bogus"], capsys)
    assert code == 2
    assert "gtopt arguments after --" in err and "--bogus" in err
    code, opts, _ = _check(["c.json", "--check-options", "--", "-t", "2"], capsys)
    assert code == 0 and opts["gtopt_args"] == ["-t", "2"]


def test_gtopt_without_check_options_does_not_refuse(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    """A gtopt that fails the check even without arguments (an older
    binary, no --check-options) leaves them unchecked, not refused."""
    fake = _fake_gtopt(
        tmp_path, "echo \"ERROR: unrecognised option '--check-options'\" >&2\nexit 2\n"
    )
    monkeypatch.setattr(rg, "find_gtopt_binary", lambda: fake)
    code, _, _ = _check(["c.json", "--check-options", "--", "-t", "2"], capsys)
    assert code == 0


def test_output_check_args_parse_keys_not_substrings() -> None:
    """``"write_out" in " ".join(args)`` matched a path, so the full tier
    lost its extras; a ``--set`` key or the flag itself still counts."""
    paths = ["--output-directory", "/data/write_out_tests/write_level_outputs"]
    assert (
        output_check_extra_args("full", paths, _CASCADE)
        == LEVEL_OUTPUT_ARGS + FULL_WRITE_OUT_ARGS
    )
    assert not output_check_extra_args(
        "full",
        ["--set=cascade_options.write_level_outputs=false", "--write-out=sol"],
        _CASCADE,
    )
    assert not output_check_extra_args(
        "full",
        [
            "--set",
            "options.write_out=sol",
            "--set",
            "cascade_options.write_level_outputs=1",
        ],
        _CASCADE,
    )
