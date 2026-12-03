# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Presolve ON by default; ``--no-presolve`` restores the old presolve-off
commands in every solver path (CPLEX script, NEOS XML, HiGHS binary and
highspy, CLP/CBC).  Every solver is mocked.
"""

from __future__ import annotations

import sys
import types
from pathlib import Path
from typing import Any

import pytest

from gtopt_check_lp import _neos as nm
from gtopt_check_lp import _solvers as sv
from gtopt_check_lp import gtopt_check_lp as m
from gtopt_check_lp._cli import _build_parser

_LP = "Minimize\n obj: x\nSubject To\n c1: x >= 1\nBounds\n x <= 0\nEnd\n"
_OFF = "set preprocessing presolve n"


def _lines(script: str) -> list[str]:
    """Command lines of a solver script (the LP path never leaks in)."""
    return [ln.strip() for ln in script.splitlines()]


def _has_cmd(script: str, prefix: str) -> bool:
    return any(ln.startswith(prefix) for ln in _lines(script))


def _cmd_index(script: str, prefix: str) -> int:
    return next(i for i, ln in enumerate(_lines(script)) if ln.startswith(prefix))


@pytest.fixture(name="lp")
def _lp(tmp_path: Path) -> Path:
    path = tmp_path / "error_0.lp"
    path.write_text(_LP, encoding="utf-8")
    return path


class _Done:
    stdout = "out"
    stderr = ""


def test_cplex_script_presolve_default_on(lp: Path) -> None:
    script = sv._cplex_script(lp)  # noqa: SLF001
    assert not _has_cmd(script, "set preprocessing presolve")
    lines = _lines(script)
    assert lines[lines.index("optimize") + 1] == "tools conflict"


def test_cplex_script_no_presolve(lp: Path) -> None:
    script = sv._cplex_script(lp, presolve=False)  # noqa: SLF001
    assert _OFF in _lines(script)
    assert _cmd_index(script, _OFF) < _cmd_index(script, "optimize")


@pytest.mark.parametrize("presolve", [True, False])
def test_run_local_cplex_forwards_presolve(
    lp: Path, monkeypatch: pytest.MonkeyPatch, presolve: bool
) -> None:
    scripts: list[str] = []

    def _run(cmd: list[str], **_k: Any) -> _Done:
        scripts.append(Path(cmd[2]).read_text(encoding="utf-8"))
        return _Done()

    monkeypatch.setattr(sv, "find_cplex_binary", lambda: "/x/cplex")
    monkeypatch.setattr(sv.subprocess, "run", _run)
    ok, _out = sv.run_local_cplex(lp, presolve=presolve)
    assert ok
    assert _has_cmd(scripts[0], "set preprocessing presolve") is (not presolve)


@pytest.mark.parametrize(("presolve", "value"), [(True, "on"), (False, "off")])
def test_highs_binary_presolve(
    lp: Path, monkeypatch: pytest.MonkeyPatch, presolve: bool, value: str
) -> None:
    cmds: list[list[str]] = []

    def _run(cmd: list[str], **_k: Any) -> _Done:
        cmds.append(cmd)
        return _Done()

    monkeypatch.setattr(sv.shutil, "which", lambda _n: "/x/highs")
    monkeypatch.setattr(sv.subprocess, "run", _run)
    sv.run_local_highs_binary(lp, presolve=presolve)
    idx = cmds[0].index("--presolve")
    assert cmds[0][idx + 1] == value


@pytest.mark.parametrize(("presolve", "value"), [(True, "on"), (False, "off")])
def test_highspy_presolve(
    lp: Path, monkeypatch: pytest.MonkeyPatch, presolve: bool, value: str
) -> None:
    options: dict[str, object] = {}

    class _H:
        def silent(self) -> None:
            pass

        def readModel(self, _p: str) -> None:  # noqa: N802
            pass

        def setOptionValue(self, name: str, val: object) -> None:  # noqa: N802
            options[name] = val

        def run(self) -> None:
            pass

        def getModelStatus(self) -> str:  # noqa: N802
            return "HighsModelStatus.kOptimal"

    mod = types.ModuleType("highspy")
    mod.Highs = _H  # type: ignore[attr-defined]
    monkeypatch.setitem(sys.modules, "highspy", mod)
    ok, _out = sv.run_local_highs_python(lp, presolve=presolve)
    assert ok
    assert options["presolve"] == value


@pytest.mark.parametrize("presolve", [True, False])
def test_coinor_presolve(
    lp: Path, monkeypatch: pytest.MonkeyPatch, presolve: bool
) -> None:
    cmds: list[list[str]] = []

    def _run(cmd: list[str], **_k: Any) -> _Done:
        cmds.append(cmd)
        return _Done()

    monkeypatch.setattr(sv.shutil, "which", lambda n: f"/x/{n}")
    monkeypatch.setattr(sv.subprocess, "run", _run)
    sv.run_local_coinor(lp, presolve=presolve)
    has_off = any(a == "presolve" and b == "off" for a, b in zip(cmds[0], cmds[0][1:]))
    assert has_off is (not presolve)


@pytest.mark.parametrize("presolve", [True, False])
def test_neos_xml_presolve(
    lp: Path, monkeypatch: pytest.MonkeyPatch, presolve: bool
) -> None:
    sent: list[str] = []

    class _Proxy:
        def submitJob(self, xml: str) -> tuple[int, str]:  # noqa: N802
            sent.append(xml)
            return 1, "pw"

    client = nm.NeosClient(timeout=5)
    monkeypatch.setattr(client, "_get_proxy", _Proxy)
    assert client.submit_lp(lp, "a@b", presolve=presolve) == (1, "pw")
    assert _has_cmd(sent[0], "set preprocessing presolve") is (not presolve)
    lines = _lines(sent[0])
    assert lines[lines.index("optimize") + 1] == "tools conflict"


@pytest.mark.parametrize("solver", ["all", "auto", "cplex", "highs", "coinor", "neos"])
def test_dispatch_forwards_presolve(
    lp: Path, monkeypatch: pytest.MonkeyPatch, solver: str
) -> None:
    seen: list[bool] = []

    def _runner(*_a: Any, presolve: bool = True, **_k: Any) -> tuple[bool, str]:
        seen.append(presolve)
        return True, "out"

    class _Neos:
        def __init__(self, **_k: Any) -> None:
            pass

        def submit_and_wait(
            self, *_a: Any, presolve: bool = True, **_k: Any
        ) -> tuple[bool, str]:
            seen.append(presolve)
            return True, "neos"

    mod = types.ModuleType("highspy")
    monkeypatch.setitem(sys.modules, "highspy", mod)
    for name in (
        "run_local_cplex",
        "run_local_highs_python",
        "run_local_highs_binary",
        "run_local_coinor",
    ):
        monkeypatch.setattr(sv, name, _runner)
    monkeypatch.setattr(sv, "NeosClient", _Neos)
    monkeypatch.setattr(sv.shutil, "which", lambda n: f"/x/{n}")
    monkeypatch.setattr(sv, "find_cplex_binary", lambda: None)
    sv.run_iis(lp, solver=solver, email="a@b", presolve=False)
    assert seen
    assert not any(seen)


@pytest.mark.parametrize(("argv", "expected"), [([], True), (["--no-presolve"], False)])
def test_main_presolve_flag(
    lp: Path,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    argv: list[str],
    expected: bool,
) -> None:
    conf = tmp_path / "g.conf"
    conf.write_text("[global]\ncolor = never\nai_enabled = false\n")
    seen: dict[str, Any] = {}

    def _iis(_p: Path, **kw: Any) -> tuple[bool, str, str]:
        seen.update(kw)
        return True, "CPLEX", "ok"

    monkeypatch.setattr(m, "detect_local_solvers", lambda: ["cplex"])
    monkeypatch.setattr(m, "run_iis", _iis)
    rc = m.main(["--config", str(conf), "--solver", "cplex", *argv, str(lp)])
    assert rc == 0
    assert seen["presolve"] is expected


def test_parser_no_presolve_default_off() -> None:
    assert _build_parser().parse_args(["x.lp"]).no_presolve is False
    assert "--no-presolve" in _build_parser().format_help()
