# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Parallel barrier in the CPLEX script (``--threads``, MIP root
``startalgorithm``) and the ``threads`` mapping to highspy.  Every solver
is mocked.
"""

from __future__ import annotations

import sys
import types
from pathlib import Path
from typing import Any

import pytest

from gtopt_check_lp import _solvers as sv
from gtopt_check_lp import gtopt_check_lp as m
from gtopt_check_lp._cli import _build_parser


def _lines(script: str) -> list[str]:
    """Command lines of a solver script (the LP path never leaks in)."""
    return [ln.strip() for ln in script.splitlines()]


def _has_cmd(script: str, prefix: str) -> bool:
    return any(ln.startswith(prefix) for ln in _lines(script))


def _cmd_index(script: str, prefix: str) -> int:
    return next(i for i, ln in enumerate(_lines(script)) if ln.startswith(prefix))


_LP = "Minimize\n obj: x\nSubject To\n c1: x >= 1\nBounds\n x <= 0\nEnd\n"


@pytest.fixture(name="lp")
def _lp(tmp_path: Path) -> Path:
    path = tmp_path / "error_0.lp"
    path.write_text(_LP, encoding="utf-8")
    return path


def test_default_script_is_parallel_barrier(lp: Path) -> None:
    script = sv._cplex_script(lp)  # noqa: SLF001
    lines = _lines(script)
    assert "set threads 0" in lines
    assert "set lpmethod 4" in lines
    assert "set mip strategy startalgorithm 4" in lines
    # All settings precede the solve.
    for cmd in ("set threads", "set lpmethod", "set mip strategy startalgorithm"):
        assert _cmd_index(script, cmd) < _cmd_index(script, "optimize")


def test_script_threads_value(lp: Path) -> None:
    assert "set threads 8" in _lines(sv._cplex_script(lp, threads=8))  # noqa: SLF001
    assert "set threads 0" in _lines(sv._cplex_script(lp, threads=-3))  # noqa: SLF001


@pytest.mark.parametrize(
    ("algo", "method", "start"),
    [
        ("primal", "set lpmethod 1", "set mip strategy startalgorithm 1"),
        ("dual", "set lpmethod 2", "set mip strategy startalgorithm 2"),
        ("barrier", "set lpmethod 4", "set mip strategy startalgorithm 4"),
        ("automatic", "set lpmethod 0", "set mip strategy startalgorithm 0"),
    ],
)
def test_explicit_algo_overrides(lp: Path, algo: str, method: str, start: str) -> None:
    script = sv._cplex_script(lp, algo=algo)  # noqa: SLF001
    lines = _lines(script)
    assert method in lines
    assert start in lines
    assert sum(ln.startswith("set lpmethod") for ln in lines) == 1
    assert sum(ln.startswith("set mip strategy startalgorithm") for ln in lines) == 1


def test_algo_default_lets_cplex_choose(lp: Path) -> None:
    script = sv._cplex_script(lp, algo="default")  # noqa: SLF001
    assert not _has_cmd(script, "set lpmethod")
    assert not _has_cmd(script, "set mip strategy startalgorithm")
    assert "set threads 0" in _lines(script)


def test_run_local_cplex_forwards_threads(
    lp: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    scripts: list[str] = []

    class _Done:
        stdout = "out"
        stderr = ""

    def _run(cmd: list[str], **_k: Any) -> _Done:
        scripts.append(Path(cmd[2]).read_text(encoding="utf-8"))
        return _Done()

    monkeypatch.setattr(sv, "find_cplex_binary", lambda: "/x/cplex")
    monkeypatch.setattr(sv.subprocess, "run", _run)
    ok, _out = sv.run_local_cplex(lp, threads=6)
    assert ok
    assert "set threads 6" in _lines(scripts[0])


@pytest.mark.parametrize(("threads", "expected"), [(0, None), (4, 4)])
def test_highspy_threads(
    lp: Path, monkeypatch: pytest.MonkeyPatch, threads: int, expected: int | None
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
    sv.run_local_highs_python(lp, threads=threads)
    assert options.get("threads") == expected


@pytest.mark.parametrize("solver", ["all", "auto", "cplex", "highs"])
def test_dispatch_forwards_threads(
    lp: Path, monkeypatch: pytest.MonkeyPatch, solver: str
) -> None:
    seen: list[int] = []

    def _runner(*_a: Any, threads: int = 0, **_k: Any) -> tuple[bool, str]:
        seen.append(threads)
        return True, "out"

    monkeypatch.setitem(sys.modules, "highspy", types.ModuleType("highspy"))
    monkeypatch.setattr(sv, "run_local_cplex", _runner)
    monkeypatch.setattr(sv, "run_local_highs_python", _runner)
    monkeypatch.setattr(sv, "run_local_coinor", lambda *_a, **_k: (True, "cbc"))
    monkeypatch.setattr(sv.shutil, "which", lambda n: f"/x/{n}")
    monkeypatch.setattr(sv, "find_cplex_binary", lambda: "/x/cplex")
    sv.run_iis(lp, solver=solver, threads=12)
    assert seen
    assert all(t == 12 for t in seen)


def test_parser_threads() -> None:
    parser = _build_parser()
    assert parser.parse_args(["x.lp"]).threads == 0
    assert parser.parse_args(["x.lp", "--threads", "16"]).threads == 16
    for bad in ("-1", "many"):
        with pytest.raises(SystemExit):
            parser.parse_args(["x.lp", "--threads", bad])


def test_main_forwards_threads(
    lp: Path, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    conf = tmp_path / "g.conf"
    conf.write_text("[global]\ncolor = never\nai_enabled = false\n")
    seen: dict[str, Any] = {}

    def _iis(_p: Path, **kw: Any) -> tuple[bool, str, str]:
        seen.update(kw)
        return True, "CPLEX", "ok"

    monkeypatch.setattr(m, "detect_local_solvers", lambda: ["cplex"])
    monkeypatch.setattr(m, "run_iis", _iis)
    argv = ["--config", str(conf), "--solver", "cplex", "--threads", "8", str(lp)]
    assert m.main(argv) == 0
    assert seen["threads"] == 8
